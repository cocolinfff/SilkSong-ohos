# M4 Video Design — Real `libmediandk.so` over HarmonyOS AVCodec

- **Status**: research complete, implementation blueprint (no source changed yet)
- **Owner**: Worker 22 (`m4-video-research`)
- **Scope**: replace the stub `native/shim/mediandk_shim.c` with a real
  AVSource/AVDemuxer/VideoDecoder implementation so Silksong cutscenes
  (WebM/VP8) render instead of a black screen on HarmonyOS (device API 26,
  OpenHarmony 7.0.0.130, Vulkan through `vkshim`).
- **Key files**:
  - `native/shim/mediandk_shim.c` — 52 functions + 15 `AMEDIAFORMAT_KEY_*`
    data globals, loaded as `libmediandk.so` (DT_NEEDED of `libunity.so`).
  - `native/shim/build_shims.ps1` — needs new `ExtraLibs` for the mediandk shim.
  - `native/host/input_bridge.c` / `native/host/fake_jni.c` — needs the
    MediaCodec `COLOR_Format*` static-int constants (hard blocker, see §2.6).

---

## 1. Silksong video assets

Scanned all 29 bundles in
`build/m2-staging/game_data/StreamingAssets/aa/StandaloneLinux64/cinematics_assets_assets/cinematics/data/*.asset.bundle`
(UnityFS, Unity 6000.0.61f1, stripped version) with UnityPy + manual EBML walk.

| Property | Finding |
| :--- | :--- |
| Container | **WebM** (EBML `1a45dfa3`, DocType `webm`) |
| Video codec | **VP8** (`V_VP8`), every bundle |
| Video resolution / fps | **1920x1080, 30 fps** in all 29 bundles |
| Video duration / size | e.g. `intro_cinematic`: 2388 frames, 79.6 s, 22,983,174 bytes |
| Embedded audio track | **Vorbis** (`A_VORBIS`, 2 ch, 48 kHz) only in `intro_cinematic.asset.bundle` and `lace_battle.asset.bundle` |
| Separate AudioClip | Every bundle ships a Vorbis `AudioClip` (44.1 kHz stereo, streamed resource after the WebM in the same `.resource`) |
| Storage | `VideoClip` external `.resource` stream inside the AssetBundle (`m_Format=4`), not a standalone `.webm` file |

Game code (`build/m2-il2cpp/cpp/TeamCherry.Cinematics.cpp`) uses
`VideoPlayer` with `VideoSource.VideoClip` (embedded) or `Url` (streaming),
render mode `RenderTexture` (2) or `MaterialOverride` (3), and
`VideoAudioOutputMode.None` (0) whenever the separate `AudioClip` exists
(all cutscenes with dialogue music use the AudioSource). `Direct` (2) +
`SetTargetAudioSource` is only used if no `AudioClip` is present.

**Consequence for the shim**: phase 1 only needs the **video track decoders
for WebM/VP8 producing NV12 raw frames**; audio decode through `mediandk` is
effectively unused by cutscenes (optional `OH_AudioCodec` passthrough can come
later, §6).

---

## 2. Unity 6000.0.61f1 VideoPlayer pipeline (from `build/m2-boot/libunity.dis`)

All addresses are file offsets in the disassembly of
`Variations/il2cpp/Release/Libs/arm64-v8a/libunity.so`.

### 2.1 Data source passed to `AMediaExtractor` — answer (a)

`OpenExtractor` (`~0xf0d4d4..0xf0e108`) supports **all three** Android data
source forms and chooses by platform/API:

| Branch | Call sequence | When |
| :--- | :--- | :--- |
| **Custom (primary on our API 34)** | `AMediaDataSource_new()` → `setUserdata(this)` → `setReadAt` → `setGetSize` → `setClose` → `AMediaExtractor_setDataSourceCustom(extractor, ds)` at `0xf0dfa0` | API > 27 (`0xf0d734` calls `0xa46610` = `android_get_device_api_level`, `cmp #27; cset gt`), i.e. **always on our device** |
| FD | `open(path)` → `AMediaExtractor_setDataSourceFd(fd, offset, size)` at `0xf0db74` → `close(fd)` immediately | older API / fallback branch |
| Path / URL | `AMediaExtractor_setDataSource(pathOrUrl)` at `0xf0e04c` | failure fallback / URL streaming |

So the **custom `AMediaDataSource` path is the one actually used for
Silksong's embedded bundles on our API-34 spoof**. The shim must implement it
correctly (and keep FD + path for robustness). Notes:
- The custom `AMediaDataSource` callbacks are Unity's stream adapter:
  `readAt(userdata, off64_t offset, void *buffer, size_t size) -> ssize_t`,
  `getSize(userdata) -> ssize_t`, `close(userdata) -> void`. Unity allocates
  three reusable 1 MiB read blocks when size > 5 MiB (`0xf0df10..0xf0df58`),
  so `readAt` may be called with offsets/lengths up to 1 MiB from any thread.
- `AMediaExtractor_setDataSourceCustom` returning 0 means success.
- After `setDataSourceCustom`, Unity calls `selectTrack`, `getTrackCount`,
  `getTrackFormat`, then the pump in §2.4.

### 2.2 Decoder output mode under Vulkan — answer (b)

**CPU ByteBuffer mode (mode 1) — NOT AImageReader/AHardwareBuffer.**

- Decoder ctor `0xf085ac(this, format, mode, ...)` stores `mode` at
  `[this+268]`; only `mode == 2` allocates the ImageReader helper
  (`[this+280]`).
- Mode selection `0xf08184`: reads graphics device type `[ctx+7756]`; if
  `== 21` (`GraphicsDeviceType.Vulkan`) calls `0xa40e48()` (cached wrapper
  around `0xa41068`):
  - `0xa41068` checks API level ≥ 28 (`0xa46610`, true: fake JNI reports 34),
    device type == 21, and **three Vulkan extension bits** including
    `vkGetAndroidHardwareBufferPropertiesANDROID` and
    `vkGetMemoryAndroidHardwareBufferANDROID`.
  - Device log `build/m2-boot/vkshim_final.log` proves both procs resolve to
    **0**, and the real `/system/lib64/libvulkan.so` lacks
    `VK_ANDROID_external_memory_android_hardware_buffer`.
  - ⇒ capability check **false** → **mode 1 = CPU ByteBuffer fallback**.
- Mode 1 consequences in `libunity.so`:
  - Virtual slot 2 (`0xf0a3c4`, GetOutputSurface) returns **NULL** and does
    not create `AImageReader`.
  - Virtual slot 3 (`0xf0a5fc`, CPU-fallback allowed) returns **true**.
  - `SetupTrack` (`0xf0b514`): `selectTrack` → `getTrackFormat` →
    `AMediaCodec_createDecoderByType(mime)` → surface = NULL + fallback ok →
    **`AMediaCodec_configure(codec, format, NULL, NULL, 0)`** (window/enc/session
    all NULL) → `AMediaCodec_start`.
  - Output is pulled as raw frames through `GetNextVideoFrameRaw` (`0xf11098`).
  - `0xf0e66c` (`ConsumeOutputBuffers`, `releaseOutputBuffer(..., true)`) and
    all `AImageReader_*` / `AImage_*` / `AHardwareBuffer_*` / surface paths
    are **not reached**. Keep them as safe stubs (constructors NULL, ops error).

### 2.3 Exact `libmediandk.so` symbols imported by `libunity.so`

`libunity.so` has `DT_NEEDED libmediandk.so` (loaded at process start from the
app `libs/arm64-v8a/`). The shim currently exports 67 symbols (52 functions +
15 `AMEDIAFORMAT_KEY_*` globals); **keep every export**. Subset actually
executed in mode 1:

**Extractor** (13): `AMediaExtractor_new`, `_delete`, `_setDataSourceCustom`,
`_setDataSourceFd`, `_setDataSource`, `_selectTrack`, `_getTrackCount`,
`_getTrackFormat`, `_getSampleTrackIndex`, `_readSampleData`, `_getSampleTime`,
`_advance`, `_seekTo`.

**Codec** (14): `AMediaCodec_createDecoderByType`, `_configure`, `_start`,
`_stop`, `_flush`, `_delete`, `_dequeueInputBuffer`, `_getInputBuffer`,
`_queueInputBuffer`, `_dequeueOutputBuffer`, `_getOutputBuffer`,
`_getOutputFormat`, `_releaseOutputBuffer`, `_setOutputSurface`.

**Format** (6): `AMediaFormat_setInt32`, `_getInt32`, `_getInt64`, `_getFloat`,
`_getString`, `_delete`. (Note: `AMediaFormat_new` is **not** imported by
libunity; formats only come from `getTrackFormat` / `getOutputFormat`.)

**DataSource** (6): `AMediaDataSource_new`, `_delete`, `_setUserdata`,
`_setReadAt`, `_setGetSize`, `_setClose`.

The 15 data globals are already defined with the correct Android NDK strings
(`"mime"`, `"width"`, `"height"`, `"stride"`, `"slice-height"`,
`"color-format"`, `"frame-rate"`, `"durationUs"`, `"rotation-degrees"`,
`"sample-rate"`, `"channel-count"`, `"color-standard"`, `"color-range"`,
`"language"`, `"encoder-delay"`). GOT slot → key mapping was verified at
`0x1997218..0x1997290`; do not change their values.

### 2.4 Input feeding loop (`0xf0be30` pump + `0xf0c9a0` feed)

```
loop each tick (called by video player update, non-blocking):
  idx = AMediaExtractor_getSampleTrackIndex(extractor)      // -1 => EOS
  if idx == -1:
      eos = true;  // next input buffer gets BUFFER_FLAG_EOS(4), no readSampleData
  else if idx is the selected video track:
      inIdx = AMediaCodec_dequeueInputBuffer(codec, 0)     // -1 try later
      if inIdx >= 0:
          ptr = AMediaCodec_getInputBuffer(codec, inIdx, &capacity)
          size = AMediaExtractor_readSampleData(extractor, ptr, capacity)  // <0 => error/EOS
          pts  = AMediaExtractor_getSampleTime(extractor)   // microseconds
          AMediaCodec_queueInputBuffer(codec, inIdx, 0, size, pts, flags)
              // flags = eos ? 4 (BUFFER_FLAG_EOS) : 0
          if !eos: AMediaExtractor_advance(extractor)       // only after success
```

So `dequeueInputBuffer`/`dequeueOutputBuffer` are called with **`timeoutUs = 0`**
(non-blocking), and the shim must return negative promptly when nothing is
ready. `getSampleTrackIndex` returns `-1` at end-of-stream. Sample data return
`-1`/negative at EOS. Timestamps are in microseconds and passed through as
`presentationTimeUs`.

### 2.5 Output consumption — `GetNextVideoFrameRaw` (`0xf11098`) + converter (`0xf1134c`)

```
idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 0)
if idx >= 0:
    ptr = AMediaCodec_getOutputBuffer(codec, idx, &size)   // data at ptr + info.offset
    fmt = new format via AMediaCodec_getOutputFormat(codec) // caller deletes it!
    read fmt: "width", "height", "stride", "slice-height", "color-format"
    convert raw frame:
      color-format == COLOR_FormatYUV420SemiPlanar  (21)
          or COLOR_QCOM_FormatYUV420SemiPlanar (0x7FA30C00) -> semi-planar branch
          slice-height defaults to height if 0; UV plane at base + sliceHeight*stride
      color-format == COLOR_FormatYUV420Planar (19) -> planar branch
      otherwise: log "AndroidVideoMedia: Error while trying to convert the video
                  player's output format from %x" -> frame dropped
    AMediaFormat_delete(fmt)
    AMediaCodec_releaseOutputBuffer(codec, idx, false /*render*/)
elif idx == -2 (INFO_OUTPUT_FORMAT_CHANGED):
    UpdateResolution (`0xf0ebe8`): fmt = AMediaCodec_getOutputFormat(codec);
        read "width"/"height"; AMediaFormat_delete(fmt)
elif idx == -3 (INFO_OUTPUT_BUFFERS_CHANGED): ignore
elif idx == -1 (INFO_TRY_AGAIN_LATER): try again next tick
```

Contract details:
- `AMediaCodec_getOutputFormat` returns a **fresh caller-owned** `AMediaFormat`
  each call — Unity deletes it right after reading. Same rule for
  `AMediaExtractor_getTrackFormat` (return fresh copy each call; Android NDK
  specifies caller ownership).
- `AMediaCodec_getOutputBuffer` must return a stable pointer to the decoded
  frame (at least `info.offset=0`) valid until `releaseOutputBuffer`.
- Output format keys required by the converter: **`stride`** and
  **`slice-height`** must be real decoder values (NV12 UV plane offset is
  computed from them), **`width`**, **`height`**, and **`color-format`**.

### 2.6 Hard blocker in host JNI: `MediaCodecInfo$CodecCapabilities` constants

The converter `0xf1134c` loads its three comparison constants via JNI
`GetStaticIntField` on class `android/media/MediaCodecInfo$CodecCapabilities`:
`COLOR_FormatYUV420Planar`, `COLOR_FormatYUV420SemiPlanar`,
`COLOR_QCOM_FormatYUV420SemiPlanar` (three static-int field IDs cached at
`0x1830390` / `0x18304b4` / `0x18305d8`).

`jni_GetStaticIntField` (`native/host/fake_jni.c:1217`) delegates to
`input_bridge_get_static_int_field` (`native/host/input_bridge.c:1841`), which
currently handles only `android/view/KeyEvent` and returns **0** for
everything else. **All three color-format constants will read as 0**, so the
converter will reject a real OHOS NV12 frame (`color-format=21`) with the
"Error while trying to convert" log and the screen stays black even if decode
works.

Required patch (not owned by Worker 22 — hand to the implementation worker):

```c
// input_bridge.c, inside input_bridge_get_static_int_field()
if (class_name_eq(owner, "android/media/MediaCodecInfo$CodecCapabilities")) {
    if (method_name_eq(name, "COLOR_FormatYUV420Planar"))       { *out = 19;         return true; }
    if (method_name_eq(name, "COLOR_FormatYUV420SemiPlanar"))   { *out = 21;         return true; }
    if (method_name_eq(name, "COLOR_QCOM_FormatYUV420SemiPlanar")) { *out = 0x7FA30C00; return true; }
}
```

(Verify the exact owner-string matching helper `class_name_eq` normalizes
`/` vs `.`; `jni_GetStaticFieldID` stores the dotted class name that Unity
passed to `FindClass`/`GetFieldID` — check one logged `GetStaticIntField`
line in `fake_jni.log` before shipping.)

---

## 3. `Hidden/VideoDecodeAndroid` — answer (c)

- `unity_builtin_extra` in the Linux-built player
  (`build/m2-device/image/Resources/unity_builtin_extra`) contains
  `Hidden/VideoDecode` and `Hidden/VideoComposite` (plus PS4/Switch video
  variants) but **no `Hidden/VideoDecodeAndroid`**.
- `libunity.so` builds its video material variant table at init:
  - `0xf082fc` builds the 5 `Hidden/VideoDecode` variants (keywords
    `YCbCr_To_RGB1`, `YCbCrA_To_RGBAFull`, `YCbCrA_To_RGBA`,
    `Flip_RGBA_To_RGBA`, `Flip_RGBASplit_To_RGBA`) **plus**
    `Flip_NV12_To_RGB1` and `Flip_NV12_To_RGBA` (strings at `0x2055ec`,
    `0x1fb1d7`).
  - `0xf0840c` builds `Hidden/VideoDecodeAndroid` only for GLES3(11) /
    OpenGLCore(17) with `RGBAExternal_To_RGBA` / `RGBASplitExternal_To_RGBA`
    keywords. Missing material only produces the benign start-up log
    ("Could not find material Hidden/VideoDecodeAndroid...") already seen in
    `build/m3-playtest/m35_ingame_report.txt:137`.
- **Resolution**: no shader work is needed. Mode 1 CPU buffer mode decodes to
  NV12 in memory and Unity feeds it through the **existing
  `Hidden/VideoDecode`** shader with `Flip_NV12_To_RGB1` / `Flip_NV12_To_RGBA`
  variants. `Hidden/VideoDecodeAndroid` is only an external-texture GLES path
  we never take. Ignore the start-up error log; measure success by the frame
  converter no longer logging an error and pixels appearing in the
  `RenderTexture` / material override.

---

## 4. HarmonyOS NDK mapping

Headers: `C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native\sysroot\usr\include\multimedia\player_framework\`.

| Android NDK (shim API) | OpenHarmony AVCodec equivalent |
| :--- | :--- |
| `AMediaExtractor_new` / fd / custom / path | `OH_AVSource_CreateWithFD(fd, offset, size)`, `OH_AVSource_CreateWithDataSourceExt(&OH_AVDataSourceExt{size, readAt}, userData)` (API 20; device 26), `OH_AVSource_CreateWithURI(url)`; local path → `open` + `fstat` + `CreateWithFD` |
| `AMediaExtractor_*` tracks/samples | `OH_AVSource_GetSourceFormat` (`OH_MD_KEY_TRACK_COUNT`), `OH_AVSource_GetTrackFormat(src, idx)`, `OH_AVDemuxer_CreateWithSource`, `OH_AVDemuxer_SelectTrackByID`, `OH_AVDemuxer_ReadSampleBuffer(demuxer, track, OH_AVBuffer*)`, `OH_AVDemuxer_SeekToTime(demuxer, ms, OH_AVSeekMode)` |
| `AMediaFormat` | own key/value store; populate from `OH_AVFormat_Get*Value` (`OH_AVFormat_Destroy` after copy) |
| `AMediaCodec_createDecoderByType` | `OH_VideoDecoder_CreateByMime(ohMime)` |
| `AMediaCodec_configure` | `OH_VideoDecoder_Configure(codec, ohFmt)` after `OH_VideoDecoder_RegisterCallback(codec, OH_AVCodecCallback, this)` (register before Prepare) |
| `AMediaCodec_start/stop/flush/delete` | `OH_VideoDecoder_Start` / `_Stop` / `_Flush` / `_Destroy` (+ `_Prepare` in configure, `_Reset` optional) |
| `dequeueInputBuffer` / `getInputBuffer` / `queueInputBuffer` | async `onNeedInputBuffer(codec, index, OH_AVBuffer*, userData)` → shim queue; `OH_VideoDecoder_GetInputBuffer(codec, idx)`, `OH_AVBuffer_GetAddr/GetCapacity`, `OH_AVBuffer_SetBufferAttr`, `OH_VideoDecoder_PushInputBuffer(codec, idx)` |
| `dequeueOutputBuffer` / `getOutputBuffer` / `releaseOutputBuffer` | async `onNewOutputBuffer(codec, index, OH_AVBuffer*, userData)` → shim queue; `OH_VideoDecoder_GetOutputBuffer(codec, idx)`, `OH_AVBuffer_GetAddr`, `OH_VideoDecoder_FreeOutputBuffer(codec, idx)` |
| output format | `OH_VideoDecoder_GetOutputDescription(codec)` → OH_AVFormat with `OH_MD_KEY_WIDTH`, `OH_MD_KEY_HEIGHT`, `OH_MD_KEY_VIDEO_STRIDE`, `OH_MD_KEY_VIDEO_SLICE_HEIGHT`, `OH_MD_KEY_PIXEL_FORMAT` (map NV12=2 → Android `color-format=21`) |
| input/output format keys | `OH_MD_KEY_CODEC_MIME`, `OH_MD_KEY_WIDTH`, `OH_MD_KEY_HEIGHT`, `OH_MD_KEY_FRAME_RATE`, `OH_MD_KEY_PIXEL_FORMAT`, `OH_MD_KEY_TRACK_COUNT`, `OH_MD_KEY_DURATION`, `OH_MD_KEY_VIDEO_CROP_*`, `OH_MD_KEY_ROTATION`, `OH_MD_KEY_SAMPLE_RATE`, `OH_MD_KEY_AUD_CHANNEL_COUNT` |

MIME: Android and OHOS strings are identical, so pass-through works:
`video/x-vnd.on2.vp8` (`OH_AVCODEC_MIMETYPE_VIDEO_VP8`, API 23+, device API 26;
constant exported by `libnative_media_codecbase.so`), `video/x-vnd.on2.vp9`,
`video/avc`, `audio/vorbis`, `audio/mp4a-latm`. Keep a small translation
helper so unknown/alias MIME strings can be normalized later.

### 4.1 Libraries to link into `libmediandk_shim.so`

All exist as NDK stubs in
`...\native\sysroot\usr\lib\aarch64-linux-ohos\` (verified):

| Library | Exports used |
| :--- | :--- |
| `libnative_media_avsource.so` | `OH_AVSource_*` (`CreateWithFD`, `CreateWithDataSourceExt`, `CreateWithURI`, `Destroy`, `GetSourceFormat`, `GetTrackFormat`) |
| `libnative_media_avdemuxer.so` | `OH_AVDemuxer_*` (`CreateWithSource`, `Destroy`, `SelectTrackByID`, `UnselectTrackByID`, `ReadSampleBuffer`, `SeekToTime`) |
| `libnative_media_vdec.so` | `OH_VideoDecoder_*` (`CreateByMime`, `RegisterCallback`, `Configure`, `Prepare`, `Start`, `Stop`, `Flush`, `Reset`, `Destroy`, `GetInputBuffer`, `PushInputBuffer`, `GetOutputBuffer`, `FreeOutputBuffer`, `GetOutputDescription`, `IsValid`) |
| `libnative_media_core.so` | `OH_AVBuffer_*`, `OH_AVFormat_*` |
| `libnative_media_codecbase.so` | `OH_AVCODEC_MIMETYPE_*`, `OH_MD_KEY_*` constants |
| `libnative_media_acodec.so` | optional phase 2 (`OH_AudioCodec_*`) |

Build wiring: in `native/shim/build_shims.ps1`, change the mediandk entry to

```powershell
[pscustomobject]@{ Name = 'libmediandk_shim.so'; Source = 'mediandk_shim.c';
    ExtraLibs = @('-lnative_media_vdec', '-lnative_media_avdemuxer',
                  '-lnative_media_avsource', '-lnative_media_core',
                  '-lnative_media_codecbase') }
```

(`-L $LibDir` and `--sysroot` are already in `$CommonFlags`; add
`-lnative_media_acodec` only when audio decoding is implemented.) The staged
file remains `libmediandk.so` (DT_NEEDED name), loaded by the system linker at
process start; the OHOS media libs are public NDK libraries available to app
processes.

---

## 5. Implementation design for `native/shim/mediandk_shim.c`

Keep the file's existing public types/signatures (they match the NDK ABI the
stub already exposes, including `AMediaCodecBufferInfo`, `media_status_t`
values, `AMediaDataSource_*` callback typedefs, `AMediaExtractor_seekMode`).
Replace bodies of the executed subset; leave `AImageReader_*`, `AImage_*`,
`AHardwareBuffer_*`, `ANativeWindow` bridge untouched as safe stubs.

### 5.1 Internal types

```c
// AMediaFormat: simple string-keyed value bag (own copies of strings)
typedef struct { enum {FMT_INT, FMT_LONG, FMT_FLOAT, FMT_STR} kind;
                 int64_t i; double f; char *s; } FmtVal;

// AMediaExtractor
struct AMediaExtractor {
    OH_AVSource *source;
    OH_AVDemuxer *demuxer;
    int dup_fd;                 // -1 unless FD source (close on delete)
    AMediaDataSource *custom;   // retained until delete; close() called on delete
    OH_AVDataSourceExt oh_ds;   // {size, .readAt = trampoline}
    int track_count;
    bool selected[MAX_TRACKS];
    // current-sample cursor:
    bool has_sample;            // sample is loaded and unread
    int  sample_track;
    uint8_t *sample_data; size_t sample_size;
    int64_t sample_pts;
    bool track_eos[MAX_TRACKS];
    OH_AVBuffer *scratch;       // demuxer read buffer (grown on AV_ERR_NO_MEMORY)
    int32_t scratch_cap;
    bool has_seeked;
};
```

`AMediaExtractor` pump design: OH_AVDemuxer reads from a *specified* track, so
keep one look-ahead sample per selected track and return the one with the
smallest PTS (interleaved order as Android's extractor presents it). For the
Silksong cutscenes only the video track is selected, so this reduces to a
single-track read. `OH_AVDemuxer_ReadSampleBuffer` fills the `OH_AVBuffer`
attr `{pts, size, offset, flags}`; `AVCODEC_BUFFER_FLAGS_EOS (1<<0)` marks
end of stream, `AVCODEC_BUFFER_FLAGS_SYNC_FRAME (1<<1)` marks keyframe — map
to Android flags if exposing sample flags (not imported by libunity, but keep
in format/sample model).

- `ensure_sample()`: if `has_sample` return. Pick selected track; call
  `ReadSampleBuffer`; if `AV_ERR_NO_MEMORY` double `scratch_cap` (start 4 MiB,
  cap 64 MiB) via `OH_AVBuffer_Create` and retry. If buffer attr has EOS flag:
  if `size == 0` mark `track_eos[t]=true`, continue with other tracks; else
  deliver it as the last sample and mark eos after. Copy `size` bytes from
  `OH_AVBuffer_GetAddr(scratch)+offset` (attr.offset) into cached
  `sample_data` (or just keep a pointer + hold the OH_AVBuffer until
  `advance()`; copying into an owned buffer is simpler and safe because Unity
  reads synchronously after `getSampleTrackIndex`). Store `sample_pts`.
- `getSampleTrackIndex`: `ensure_sample()`; return `sample_track` or `-1`.
- `readSampleData(ext, buf, offset)`: require `has_sample` (else call
  `ensure_sample()`? Unity calls getSampleTrackIndex first; still call
  ensure_sample for robustness); copy from `sample_data` into
  `(uint8_t*)buf + offset`; return `sample_size` (if none → `-1`).
- `getSampleTime`: return `has_sample ? sample_pts : -1`.
- `advance`: discard current sample (`has_sample = false`); return `AMEDIA_OK`.
- `selectTrack(idx)`: bounds check, `OH_AVDemuxer_SelectTrackByID(demuxer, idx)`,
  set `selected[idx]=true`; clear lookahead for that track.
- `getTrackCount`: from source format `OH_MD_KEY_TRACK_COUNT`; cache.
- `getTrackFormat(idx)`: `OH_AVSource_GetTrackFormat(source, idx)` → build a
  fresh `AMediaFormat` with Android keys: `mime`, `width`, `height`
  (`OH_MD_KEY_WIDTH/HEIGHT` or `OH_MD_KEY_VIDEO_PIC_WIDTH/HEIGHT`),
  `frame-rate`, `durationUs`, `rotation-degrees`, `color-standard`?
  (optional), `sample-rate`, `channel-count`; `OH_AVFormat_Destroy` the OH
  format. Caller deletes the returned `AMediaFormat`.
- `seekTo(timeUs, mode)`: map Android mode → OH:
  `PREVIOUS_SYNC(0)→SEEK_MODE_PREVIOUS_SYNC(1)`,
  `NEXT_SYNC(1)→SEEK_MODE_NEXT_SYNC(0)`, `CLOSEST_SYNC(2/3)→SEEK_MODE_CLOSEST_SYNC(2)`;
  call `OH_AVDemuxer_SeekToTime(demuxer, timeUs / 1000, ohMode)`; clear
  sample/lookahead state. Return `AMEDIA_OK` on `AV_ERR_OK`.

Data-source creation (`setDataSource*`):
- `setDataSourceCustom(ext, ds)`: store `custom = ds`; fill
  `oh_ds.size = ds->getSize(ds->userdata)`; `oh_ds.readAt = ds_trampoline`
  where `OH_AVBuffer *data` → `OH_AVBuffer_GetAddr(data)` / capacity `length`,
  calls `ds->readAt(ds->userdata, pos, addr, length)`, returns bytes read (or
  `-1`/0 on error per Unity's expectations; ssize_t → int32). Create
  `source = OH_AVSource_CreateWithDataSourceExt(&ext->oh_ds, ds)` (API 20 on
  device API 26; fallback to `OH_AVDataSource`/`CreateWithDataSource` only if
  the Ext symbol is unavailable). `OH_AVDataSourceExt` holds `int64_t size`
  and `OH_AVDataSourceReadAtExt readAt`.
- `setDataSourceFd(ext, fd, offset, length)`: `dup(fd)` first (Unity closes
  `fd` right after the call at `0xf0db7c`) → `OH_AVSource_CreateWithFD(dupfd,
  offset, length)`; keep `dup_fd` to close on delete.
- `setDataSource(ext, path)`: if it looks like a local path (`/` or
  `file://`), open `O_RDONLY`, `fstat` size, `CreateWithFD(fd, 0, size)`
  (keep fd); otherwise `OH_AVSource_CreateWithURI(path)`.
- Common finish: `OH_AVDemuxer_CreateWithSource(source)`; return
  `AMEDIA_OK`/error code.

### 5.2 `AMediaCodec` (video, buffer mode)

```c
struct AMediaCodec {
    OH_AVCodec *oh;
    char mime[64];
    AMediaFormat *config_fmt;     // copy of the format passed to configure
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    uint32_t in_free[32]; int n_in_free;    // indices offered by onNeedInputBuffer
    uint32_t out_q[32];   int out_head, out_tail; // indices offered by onNewOutputBuffer
    // per-index metadata for buffers currently held by the client:
    OH_AVBuffer *in_buf[32];
    uint32_t out_index_map[32];
    AMediaFormat *out_fmt;        // master output format (copied on each getOutputFormat)
    bool fmt_changed;             // -2 pending
    bool started, eos_seen, error;
};
```

`AMediaCodec_createDecoderByType(mime)`: allocate; `mime` copy;
`oh = OH_VideoDecoder_CreateByMime(mime)`. On NULL, hilog the mime and return
NULL (Unity handles NULL as unsupported; check `0xf0b514` path). Registering
the callback happens in `configure` (must be before `Prepare`):

```c
OH_AVCodecCallback cb = {
  .onError = on_error,               // set codec->error = true; broadcast cv
  .onStreamChanged = on_stream,      // refresh out_fmt snapshot; fmt_changed = true
  .onNeedInputBuffer = on_need_in,   // push index to in_free; broadcast cv
  .onNewOutputBuffer = on_new_out,   // OH_AVBuffer_GetBufferAttr -> pts/flags;
                                     // map idx into out_q; on first output refresh
                                     // out_fmt from OH_VideoDecoder_GetOutputDescription
                                     // (width/height/stride/slice-height/pixel-format);
                                     // fmt_changed=true; broadcast cv
};
```

`AMediaCodec_configure(codec, fmt, window, crypto, flags)`:
- Mode 1 always passes `window == NULL`; if non-NULL (not expected) store it
  but still return `AMEDIA_ERROR_UNSUPPORTED` if surface mode requested? Safer:
  ignore window and proceed buffer-mode (the shim never implements surface
  output). Return `AMEDIA_ERROR_UNSUPPORTED` only if OH configure fails.
- Build `OH_AVFormat *ohf = OH_AVFormat_Create()`; copy keys from `fmt`:
  `mime` → `OH_MD_KEY_CODEC_MIME`, `width`/`height` → `OH_MD_KEY_WIDTH/HEIGHT`
  (fall back to OH_MD_KEY_VIDEO_PIC_WIDTH/HEIGHT), `frame-rate` →
  `OH_MD_KEY_FRAME_RATE`. **Set `OH_MD_KEY_PIXEL_FORMAT =
  AV_PIXEL_FORMAT_NV12`** so the decoder outputs raw NV12 buffers instead of
  graphic/surface buffers.
- `OH_VideoDecoder_RegisterCallback(codec->oh, cb, codec)` →
  `OH_VideoDecoder_Configure(codec->oh, ohf)` → `OH_AVFormat_Destroy(ohf)` (or
  keep until destroy) → `OH_VideoDecoder_Prepare(codec->oh)`. Do **not** start
  here; `start` calls `OH_VideoDecoder_Start`.
- Keep a copy of `fmt` in `config_fmt` to synthesize the output format (e.g.
  mime, frame-rate) even before first output.

Callback threading rules: OH invokes callbacks on its own codec threads;
protect queues with `codec->mu`, never call back into OH while holding the
lock. `onNeedInputBuffer(codec, index, buffer, userData)`:
`OH_VideoDecoder_GetInputBuffer(codec->oh, index)` can be cached here or
fetched lazily in `getInputBuffer`; push index into `in_free`.

`AMediaCodec_start`: `OH_VideoDecoder_Start(oh)` → started=true.
`stop`: `OH_VideoDecoder_Stop(oh)`; drain in_free/out_q (free held indexes via
`FreeOutputBuffer` only if started); started=false.
`flush`: `OH_VideoDecoder_Flush(oh)`; clear in_free/out_q/fmt_changed/eos;
compensate for OH re-delivering buffer indices via callbacks after flush
(queues repopulate from `onNeedInputBuffer`/`onNewOutputBuffer`).
`delete`: if started `Stop`; `OH_VideoDecoder_Destroy(oh)`; free formats,
buffers, cond/mutex.

`AMediaCodec_dequeueInputBuffer(codec, timeoutUs)` (returns `ssize_t` index or
negative): lock; while `n_in_free == 0 && !error && started`: if `timeoutUs ==
0` return `-1` (or `AMEDIA_ERROR_WOULD_BLOCK`? Android returns
`AMEDIACODEC_INFO_TRY_AGAIN_LATER = -1`); else wait on `cv` with timeout
(timeoutUs<0 infinite). Pop index from `in_free`. Note Unity's pump passes 0
and retries each tick.

`AMediaCodec_getInputBuffer(codec, idx, &out_size)`: lock/validate;
`OH_AVBuffer *b = OH_VideoDecoder_GetInputBuffer(oh, idx)`; `out_size =
OH_AVBuffer_GetCapacity(b)`; return `OH_AVBuffer_GetAddr(b)`.

`AMediaCodec_queueInputBuffer(codec, idx, offset, size, timeUs, flags)`:
- If `offset != 0`, `memmove(addr, addr+offset, size)` on the OH input buffer.
- `OH_AVCodecBufferAttr attr = { .pts = timeUs, .size = size, .offset = 0,
   .flags = map(flags) }`, where Android `BUFFER_FLAG_KEY_FRAME(1)` →
  `AVCODEC_BUFFER_FLAGS_SYNC_FRAME(2)`, `BUFFER_FLAG_CODEC_CONFIG(2)` →
  `AVCODEC_BUFFER_FLAGS_CODEC_DATA(8)`, `BUFFER_FLAG_EOS(4)` →
  `AVCODEC_BUFFER_FLAGS_EOS(1)` (translate bit-by-bit, not numerically).
  `OH_AVBuffer_SetBufferAttr(b, &attr)`; `OH_VideoDecoder_PushInputBuffer(oh,
  idx)`. Do not return idx to `in_free` — OH will requeue via
  `onNeedInputBuffer` after consuming it.

`AMediaCodec_dequeueOutputBuffer(codec, info, timeoutUs)`:
- lock; if `error` return `-1`.
- If `fmt_changed` and the client has not yet been told: clear flag, fill
  `info` with zeros (`offset=0,size=0,presentationTimeUs=0,flags=0`), return
  **`-2` (`AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED`)**. Unity then calls
  `getOutputFormat` and `UpdateResolution`.
- Wait while `out_head == out_tail` (same timeout semantics as input;
  timeoutUs==0 ⇒ immediate `-1`).
- Pop index; `OH_AVBuffer *b = OH_VideoDecoder_GetOutputBuffer(oh, idx)`;
  `OH_AVBuffer_GetBufferAttr(b, &attr)`; fill `info`: `offset=0` (if attr.offset
  !=0 we can either pass attr.offset in `info.offset` since Unity reads
  `ptr + info.offset`, or normalize by returning `ptr + attr.offset` from
  `getOutputBuffer`; simplest: return `addr + attr.offset` from
  `getOutputBuffer` with `info.offset = 0`), `size = attr.size`,
  `presentationTimeUs = attr.pts`, `flags = map_back(attr.flags)` (EOS →
  `BUFFER_FLAG_EOS=4`). Return index.
- Never return `-3` (buffers changed) in buffer mode; ignore.

`AMediaCodec_getOutputBuffer(codec, idx, &size)`: returns the OH buffer addr
(+attr.offset if not normalized) and sets `*size = attr.size`. Keep a small
map idx→OH_AVBuffer* so `releaseOutputBuffer` can free it.

`AMediaCodec_getOutputFormat(codec, &fmt)`: return a **newly allocated deep
copy** of `out_fmt` (or config-derived defaults if no output yet):
`mime`, `width`, `height`, `stride`, `slice-height`, `color-format`, optional
`frame-rate`, `durationUs`, `rotation-degrees`. Mapping from OH output
description (`OH_VideoDecoder_GetOutputDescription` → `OH_AVFormat *d`):
- `width` = `OH_MD_KEY_WIDTH` (or `OH_MD_KEY_VIDEO_PIC_WIDTH`)
- `height` = `OH_MD_KEY_HEIGHT` (or `OH_MD_KEY_VIDEO_PIC_HEIGHT`)
- `stride` = `OH_MD_KEY_VIDEO_STRIDE` if present, else `width`
- `slice-height` = `OH_MD_KEY_VIDEO_SLICE_HEIGHT` if present, else `height`
- `pixel` = `OH_MD_KEY_PIXEL_FORMAT`; **`color-format` = 21**
  (`COLOR_FormatYUV420SemiPlanar`) for `AV_PIXEL_FORMAT_NV12(2)` — this is the
  value Unity's converter compares against
  `MediaCodecInfo$CodecCapabilities.COLOR_FormatYUV420SemiPlanar` (§2.6). If
  OH returns `NV21(3)` or `YUVI420(1)`, still report the matching Android
  constant only if you know the converter layout matches; otherwise map NV12
  only and log the actual OH pixel format for diagnostics.
- Destroy the OH description format with `OH_AVFormat_Destroy`.
- Note OH decoders may report stride aligned (e.g. 1920 or 2048) and
  slice-height aligned (e.g. 1088); pass the exact OH numbers — the converter
  uses them to find the interleaved UV plane, and the Vulkan upload uses
  stride/slice-height for the NV12 shader.

`AMediaCodec_releaseOutputBuffer(codec, idx, render)`: lock; find/remove idx
from held list; `OH_VideoDecoder_FreeOutputBuffer(oh, idx)`; broadcast.
(`render` must be ignored/false; mode 1 never renders to a surface.)

`AMediaCodec_setOutputSurface(codec, window)`: store/ignore; return
`AMEDIA_OK` (not on mode-1 path).

### 5.3 `AMediaFormat`

Replace stubs with a small map (`char *key` + typed value, dynamic array up to
~32 entries). `setInt32` stores as int64; `getInt32` casts and returns true if
present; `getInt64` returns true for int/long; `getFloat` returns true for
float/int; `getString` returns an owned string valid until delete (store a
`char*` copy; return it). `delete` frees keys/values and the struct.

### 5.4 Error / log strings

Prefix diagnostics with `MEDIANDK_SHIM` via `hilog` / `__android_log_print`
(the shim can call `OH_LOG_Print` from `hilog/log.h` or use the project's
logging helper used by other shims; `liblog_shim.so` already exists but a
direct `hilog` dependency is fine). Log at least:
- `AMediaExtractor` source kind (custom/fd/path), track count, mime, seek;
- `createDecoderByType(mime) -> %p`; `configure`/`Prepare`/`Start` return codes;
- first and periodic output format (`width x height stride slice color=pixel`)
  and first decoded frame PTS;
- `onError` status code; `readSampleData` failures; `AV_ERR_NO_MEMORY` growth.

### 5.5 Threading & lifecycle pitfalls

- OH callbacks can fire synchronously inside `Configure`/`Start`/`Flush`;
  never hold `mu` across OH calls that may invoke callbacks (or use a
  separate "callback lock" ordering). Simplest: callbacks take `mu` briefly;
  API calls are made outside `mu` except queue pops/pushes.
- `OH_VideoDecoder_GetOutputDescription`/`GetInputBuffer`/`GetOutputBuffer`
  must be called with valid codec state; free the description format after
  copying.
- OH EOS: push an input buffer with `AVCODEC_BUFFER_FLAGS_EOS` and `size=0`;
  OH emits output with EOS attr; map to Android `BUFFER_FLAG_EOS=4` and let
  Unity see `-1`/EOS at its own pace (do not stop the codec until delete).
- `AV_ERR_NO_MEMORY` on `ReadSampleBuffer` → grow `scratch` and retry.
- After `OH_VideoDecoder_Flush`, OH re-issues `onNeedInputBuffer` for all
  buffers; clear `in_free`/`out_q` before or after flush and let callbacks
  refill. Do not free an OH buffer index that OH still owns.
- When `OH_AVSource_CreateWithDataSourceExt` takes `userData`, Unity's
  `AMediaDataSource_close` callback must run exactly once on extractor
  `delete`/failure, matching Android semantics; Unity uses it to release its
  file/stream handle.

### 5.6 What stays stubbed

`AImageReader_*` (0xf0a3c4 never creates one in mode 1), `AImage_*`,
`AHardwareBuffer_*`, and `ANativeWindow_*` (in `android_shim.c`) remain as
safe stubs. Also keep `AMediaCodec_setOutputSurface` harmless and the
`AImageReader_setImageListener` / `setBufferRemovedListener` no-ops. Do not
remove any export.

### 5.7 Optional phase 2: audio

If a cutscene ever plays with `VideoAudioOutputMode.Direct/APIOnly`, Unity's
`DecodeAudio` (`0xf0bfb4`) reads `channel-count`/`sample-rate`, accepts mime
`"vorbis"`/`"mp4a"`, and uses the same extractor + codec API surface. It can
be implemented with `OH_AudioCodec_CreateByMime` (`libnative_media_acodec.so`)
and the same callback-queue bridge. Silksong cutscenes currently use the
separate `AudioClip` (`VideoAudioOutputMode.None=0`), so **defer**; the stub
returning failure is acceptable for phase 1.

---

## 6. Verification plan

1. **Build**: `native/shim/build_shims.ps1` (with new `ExtraLibs`); confirm
   `libmediandk_shim.so` links with `-lnative_media_*` and all 67 symbols
   still verify (`llvm-nm -D --defined-only`). Staging already maps it to
   `libmediandk.so` (`scripts/stage_m1a.py:109`).
2. **JNI constants** (§2.6): add the 3 `COLOR_Format*` cases in
   `input_bridge.c` and rebuild `libfake_jni.so`; verify `fake_jni.log` shows
   `GetStaticIntField(android/media/MediaCodecInfo$CodecCapabilities#COLOR_FormatYUV420SemiPlanar) -> 21`.
3. **Device run (m3.5 / m4 playtest)** via `hdc.exe` and the existing
   m3.5 harness. Grep hilog for shim logs: `MEDIANDK_SHIM`, `createDecoderByType`,
   `configure`, `Start`, `first output format`, `onError`; and for Unity's
   strings `"AndroidVideoMedia: Error while trying to convert"` (must be
   absent) and `"Could not find material Hidden/VideoDecodeAndroid"` (ignored,
   appears once at start-up).
4. **Visual**: intro cutscene should show WebM frames instead of black; if
   frames appear but colors are swapped (chroma U/V inverted), check OHOS
   `AV_PIXEL_FORMAT_NV12` layout vs Unity semi-planar expectation and report
   the actual `pixel-format` from `GetOutputDescription`.
5. **Fallback probes if VP8 decode fails**: log `OH_VideoDecoder_CreateByMime`
   result for `"video/x-vnd.on2.vp8"`; verify device has a VP8 decoder plugin
   (API 23+ MIME is declared, device API 26; runtime capability was not
   testable from `hdc shell` because `/data/local/tmp` execution is denied by
   SELinux). If unavailable, options: (a) check for `video/x-vnd.on2.vp9`/VP8
   alias, (b) transcode cutscene WebM to H.264 (`video/avc`) at packaging
   time, or (c) decode via another system path.

---

## 7. Reference quick-map (libunity `libunity.dis`)

| Address | Role |
| :--- | :--- |
| `0xf08184` | Mode select: Vulkan(21) → `0xa40e48` capability check; true→mode 2, false→mode 1 |
| `0xa41068` | Vulkan HWB capability check (API≥28, devtype 21, 3 ext procs, HWB props/memory procs) |
| `0xf085ac` | Video decoder ctor: stores mode at `[this+268]`, mode 2 ImageReader at `[this+280]` |
| `0xf0a3c4` | Virtual slot 2 GetOutputSurface: mode1 → NULL |
| `0xf0a5fc` | Virtual slot 3 CPU fallback allowed: mode1 → true |
| `0xf0b514` | SetupTrack: selectTrack, getTrackFormat, createDecoderByType, configure(NULL window) + start |
| `0xf0be30` | Extractor sample pump → `0xf0c9a0` feed → advance |
| `0xf0c9a0` | Feed one sample: dequeueInputBuffer(0), getInputBuffer, readSampleData, getSampleTime, queueInputBuffer(eos?4:0) |
| `0xf0d4d4..0xf0e108` | OpenExtractor: DataSourceCustom (API>27) / FD / path branches |
| `0xf11098` | `GetNextVideoFrameRaw`: dequeueOutputBuffer(0), getOutputBuffer, getOutputFormat, convert, releaseOutputBuffer(false) |
| `0xf1134c` | Raw frame converter: reads width/height/stride/slice-height/color-format; JNI CodecCapabilities constants |
| `0xf0ebe8` | UpdateResolution on `-2` (INFO_OUTPUT_FORMAT_CHANGED) |
| `0xf082fc` / `0xf0840c` | Material variant init: `Hidden/VideoDecode` (+NV12) / `Hidden/VideoDecodeAndroid` |
