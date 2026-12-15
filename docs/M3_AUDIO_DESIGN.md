# M3 Audio Design — `libaaudio.so` Shim over HarmonyOS OHAudio

- **Status**: implemented and verified at build time (ready to package into the HAP `libs/arm64-v8a/`)
- **Owner**: Worker 16 (`m3-ohaudio-shim`)
- **Files**:
  - `native/shim/aaudio_shim.c` — C implementation (69 exported symbols)
  - `native/shim/build_aaudio.ps1` — build + symbol/SONAME/DT_NEEDED verification
  - `native/shim/out/arm64-v8a/libaaudio.so` — built artifact (36 KB)
  - `native/shim/out/arm64-v8a/aaudio_symbol_coverage.txt` — generated coverage report

## 1. Problem

`libunity.so` (Unity 6000.0.61f1, Android ARM64) contains FMOD's Android
AAudio output backend (`../android/src/fmod_output_aaudio.cpp`, string
vaddr `0x15384b`, label `"Android AAudio audio output"` at `0x18f851`).
At runtime FMOD tries to bring up audio with:

```text
dlopen("libOpenSLES.so")   // Lazy; absent on HarmonyOS
dlopen("libaaudio.so")     // Lazy; absent on HarmonyOS
```

On HarmonyOS neither Android audio library exists, so FMOD reports
`FMOD failed to initialize the output device (60)` and Silksong runs silent.
HarmonyOS instead exposes **OHAudio** (`libohaudio.so`:
`OH_AudioStreamBuilder` + `OH_AudioRenderer`).  This shim supplies
`libaaudio.so` as a normal packaged ELF in the HAP's `libs/arm64-v8a/`,
which the system linker loads via `dlopen`, and translates every AAudio
call onto OHAudio.  Because the library is a regular file loaded by the
system dynamic linker (not anonymous JIT/CFI-shadow memory), there is no
CFI shadow issue.

## 2. Symbol audit — `libunity.so` → `libaaudio.so`

### 2.1 Method

```bash
strings -a cache/android-player-6000.0.61f1/Variations/il2cpp/Release/Libs/arm64-v8a/libunity.so \
  | grep -oE '\bAAudio[A-Za-z0-9_]+\b' | sort -u
```

The `dlopen("libaaudio.so")` call is at `0x18c4530` through the FMOD
library wrapper `0x18c1340` (flags = `1` = `RTLD_LAZY`); the returned handle
is passed to `dlsym` via the wrapper at `0x18c1388`, which loops over the
name table and stores each resolved function pointer.

### 2.2 Result: **27** `AAudio*` symbols required (all unique)

| Group | Count | Symbols |
| :--- | ---: | :--- |
| Builder create/open/delete | 3 | `AAudio_createStreamBuilder`, `AAudioStreamBuilder_openStream`, `AAudioStreamBuilder_delete` |
| Builder setters | 12 | `AAudioStreamBuilder_setBufferCapacityInFrames`, `AAudioStreamBuilder_setChannelCount`, `AAudioStreamBuilder_setDataCallback`, `AAudioStreamBuilder_setDeviceId`, `AAudioStreamBuilder_setDirection`, `AAudioStreamBuilder_setErrorCallback`, `AAudioStreamBuilder_setFormat`, `AAudioStreamBuilder_setFramesPerDataCallback`, `AAudioStreamBuilder_setPerformanceMode`, `AAudioStreamBuilder_setSampleRate`, `AAudioStreamBuilder_setSessionId`, `AAudioStreamBuilder_setSharingMode` |
| Stream lifecycle | 4 | `AAudioStream_requestStart`, `AAudioStream_requestStop`, `AAudioStream_waitForStateChange`, `AAudioStream_close` |
| Stream queries / buffer control | 8 | `AAudioStream_getBufferCapacityInFrames`, `AAudioStream_getBufferSizeInFrames`, `AAudioStream_setBufferSizeInFrames`, `AAudioStream_getDeviceId`, `AAudioStream_getFramesPerBurst`, `AAudioStream_getSessionId`, `AAudioStream_getXRunCount`, `AAudioStream_isMMapUsed` |
| **Total** | **27** | |

Notably, FMOD does **not** resolve `setUsage`, `setContentType`,
`requestPause`, `requestFlush`, `getState`, `getSampleRate`,
`getChannelCount`, `getFormat`, `getTimestamp`, `getFramesWritten`, or
`AAudio_convertResultToText`.  The shim still implements the full public
AAudio surface as a defensive superset: **69** symbols are exported total
(the 27 required + 42 extras such as pause/flush/state/getters/convert
helpers).  The extra symbols are harmless and make the shim usable by other
AAudio clients or future FMOD paths.

### 2.3 Coverage verification

`build_aaudio.ps1` compares `llvm-nm -D --defined-only libaaudio.so` against
the 27-symbol list above and fails on any miss:

```text
SONAME:                libaaudio.so (OK)
DT_NEEDED:             libohaudio.so, libhilog_ndk.z.so, libc.so
Exported symbols:      69
Unity AAudio required: 27
Covered:               27
Missing:               0
```

`libc.so` provides the pthread implementation on OHOS/musl, so `-lpthread`
does not add a separate `DT_NEEDED` entry.  Result: **27 / 27 required
symbols, 0 compilation warnings, 0 link errors** (`--no-undefined`).

## 3. AAudio → OHAudio mapping

### 3.1 Builder and stream creation

`AAudioStreamBuilder_*` setters record their values into a heap-allocated
`AAudioStreamBuilder`; no OHAudio object is created until
`AAudioStreamBuilder_openStream()` runs. `openStream` replays the recorded
configuration onto a fresh `OH_AudioStreamBuilder`:

| AAudio builder configuration | OHAudio call / behaviour |
| :--- | :--- |
| `AAudio_createStreamBuilder` | heap `AAudioStreamBuilder` with AAudio defaults (output, 2 ch, 48000 Hz, FLOAT, SHARED, NONE, MEDIA/MUSIC, session NONE) |
| `setSampleRate` | `OH_AudioStreamBuilder_SetSamplingRate` (default **48000** if unspecified) |
| `setChannelCount` | `OH_AudioStreamBuilder_SetChannelCount` (default **2** if unspecified) |
| `setFormat` | `OH_AudioStreamBuilder_SetSampleFormat`: `PCM_I16(1)`→`S16LE` (2 B), `PCM_FLOAT(2)`→`F32LE` (4 B), `PCM_I24_PACKED(3)`→`S24LE` (3 B), `PCM_I32(4)`→`S32LE` (4 B); `UNSPECIFIED(0)` defaults to `PCM_FLOAT`; `INVALID(-1)`/`IEC61937` → `AAUDIO_ERROR_INVALID_FORMAT` |
| `setPerformanceMode` | `OH_AudioStreamBuilder_SetLatencyMode`: `POWER_SAVING(11)`→`NORMAL`; `NONE(10)`/`LOW_LATENCY(12)`→`FAST`. If the builder rejects `FAST` (setter or `GenerateRenderer` returns non-success), `openStream` destroys the partial builder and **retries once with `AUDIOSTREAM_LATENCY_MODE_NORMAL`** |
| `setDataCallback` | `OH_AudioStreamBuilder_SetRendererWriteDataCallback(bridge, stream)` |
| `setErrorCallback` | `OH_AudioStreamBuilder_SetRendererErrorCallback(bridge, stream)` (API 20; device runs API 26) |
| `setFramesPerDataCallback` | best-effort `OH_AudioStreamBuilder_SetFrameSizeInCallback` when > 0; rejection is logged, not fatal |
| `setBufferCapacityInFrames` | no OHAudio equivalent; stored and reported via `getBufferCapacityInFrames`, clamped to ≥ 2×framesPerBurst |
| `setDirection` | `OUTPUT(0)` only. `INPUT(1)` returns `AAUDIO_ERROR_UNIMPLEMENTED` |
| `setUsage` | `OH_AudioStreamBuilder_SetRendererInfo`: MEDIA→`MUSIC`, GAME→`GAME`, ALARM, NOTIFICATION, RINGTONE, VOICE_COMMUNICATION, NAVIGATION, ACCESSIBILITY, ASSISTANT mapped; default `MUSIC` |
| `setDeviceId` / `setSessionId` / `setSharingMode` | recorded and echoed by getters; no native routing/session/effects applied. `AAUDIO_SESSION_ID_ALLOCATE(0)` gets a synthetic positive ID; unset stays `NONE(-1)` |
| — | `OH_AudioStreamBuilder_SetEncodingType(RAW)` |
| `AAudioStreamBuilder_openStream` | `OH_AudioStreamBuilder_GenerateRenderer`, then `OH_AudioStreamBuilder_Destroy`. Read-back uses `OH_AudioRenderer_GetSamplingRate`, `GetChannelCount`, `GetSampleFormat`, `GetFrameSizeInCallback` |
| `AAudioStreamBuilder_delete` | frees the AAudio builder |

State after `openStream`: `AAUDIO_STREAM_STATE_OPEN` (OHAudio renderer is
`PREPARED`).  Native `GenerateRenderer` failure returns the mapped negative
AAudio error.

### 3.2 Data callback and frame conversion

AAudio is pull-model with a frame count; OHAudio's
`OH_AudioRenderer_OnWriteDataCallback` receives a byte size:

```c
OH_AudioData_Callback_Result shim_oh_write_cb(
    OH_AudioRenderer *renderer, void *userData, void *audioData,
    int32_t audioDataSize)
{
    AAudioStream *stream = userData;
    int32_t numFrames = audioDataSize / stream->bytesPerFrame;
        /* bytesPerFrame = channelCount * bytesPerSample (format-dependent) */
    memset(audioData, 0, audioDataSize);   /* silence on partial/absent fill */
    result = stream->dataCallback(stream, stream->dataCallbackUserData,
                                  audioData, numFrames);
    ...
}
```

- `AAUDIO_CALLBACK_RESULT_CONTINUE (0)` → return
  `AUDIO_DATA_CALLBACK_RESULT_VALID (0)`.
- `AAUDIO_CALLBACK_RESULT_STOP (1)` → zero-fill the buffer, publish
  `AAUDIO_STREAM_STATE_STOPPED` + condition broadcast, return `VALID` so
  silence plays; `OH_AudioRenderer_Stop` is **not** called from the audio
  thread (avoids deadlock).  The stream's `nativeStarted` flag stays true,
  so the subsequent `requestStop()`/`close()` stops the native renderer.
- No data callback registered → silence and frame counter still advances.
- `stream->bytesPerFrame` stays tied to FMOD's requested channel count and
  format (if OHAudio negotiated a different channel count/format, a warning
  is logged and the requested layout is kept, with byte division bounding the
  write to the actual buffer size).

OHAudio error callback (`OH_AudioRenderer_OnErrorCallback`) maps the
`OH_AudioStream_Result` to the equivalent negative AAudio code, moves the
stream to `AAUDIO_STREAM_STATE_DISCONNECTED` (unless closing/closed), wakes
waiters, and invokes FMOD's error callback with its own `userData`.

### 3.3 Lifecycle and state machine

Software state is protected by a per-stream `pthread_mutex_t`/
`pthread_cond_t` (`CLOCK_MONOTONIC`).  **No OHAudio call is ever made while
holding the mutex**, so the audio thread can safely publish state changes
(e.g. callback STOP) without deadlocking against `Stop`/`Release`.

| AAudio operation | Transition | OHAudio call |
| :--- | :--- | :--- |
| `requestStart` | `OPEN/PAUSED/STOPPED/FLUSHED` → `STARTING` → `STARTED` (failure reverts to `OPEN`) | `OH_AudioRenderer_Start` (marked `nativeStarted = true` on success) |
| `requestStop` | `*` → `STOPPING` → `STOPPED` (no-op if never started natively) | `OH_AudioRenderer_Stop` |
| `requestPause` (extra) | `*` → `PAUSING` → `PAUSED` (failure reverts to `STARTED`) | `OH_AudioRenderer_Pause` |
| `requestFlush` (extra) | `*` → `FLUSHING` → `FLUSHED` (failure reverts to `PAUSED`) | `OH_AudioRenderer_Flush` |
| `close` | → `CLOSING` → `CLOSED`, then object freed | if `nativeStarted`: `Stop`; then `OH_AudioRenderer_Release`; destroy cond/mutex; free |
| `waitForStateChange` | blocks until `state != inputState` | `pthread_cond_timedwait`: timeout `< 0` waits forever, `0` polls, `> 0` relative timeout; returns `AAUDIO_ERROR_TIMEOUT` on expiry |
| `getState` | returns tracked state | — |

OHAudio states (`PREPARED/RUNNING/STOPPED/PAUSED/RELEASED`) are not exposed
directly; the tracked AAudio state is the source of truth and `getState` /
`waitForStateChange` operate on it.

### 3.4 Getters and buffer tuning

| AAudio getter | Implementation |
| :--- | :--- |
| `getSampleRate` | native `OH_AudioRenderer_GetSamplingRate` read-back stored at open (fallback requested rate) |
| `getChannelCount` | requested channel count (native read-back stored separately as hardware count) |
| `getFormat` | requested AAudio format |
| `getFramesPerBurst` | `OH_AudioRenderer_GetFrameSizeInCallback` if available; otherwise estimate (5 ms of frames in FAST, 20 ms in NORMAL, min 16).  When `framesPerDataCallback` was explicitly set, native callback size ≤ that value is used, else the estimate |
| `getFramesPerDataCallback` | `OH_AudioStreamBuilder_SetFrameSizeInCallback` request or native callback frame size |
| `getBufferCapacityInFrames` | stored capacity (requested or ≥ 2×framesPerBurst) |
| `getBufferSizeInFrames` / `setBufferSizeInFrames` | software value clamped to `[framesPerBurst, capacity]`; OHAudio has no public setter, so the return value is the clamped frame count (negative on error) |
| `getFramesWritten` | `OH_AudioRenderer_GetFramesWritten`, falling back to an atomic callback-frame counter |
| `getFramesRead` | same as `getFramesWritten` for output (OHAudio exposes no separate consumption counter) |
| `getXRunCount` | `OH_AudioRenderer_GetUnderflowCount` (saturated to `int32_t`), 0 if unavailable |
| `getTimestamp` | `OH_AudioRenderer_GetTimestamp(renderer, clockid, &framePos, &timeNs)` |
| `getDeviceId` / `getSessionId` | recorded builder values |
| `isMMapUsed` | `false` (no AAudio MMap transport) |
| `getState` | tracked state |
| `getUsage` / `getContentType` / `getSharingMode` / `getPerformanceMode` / `getDirection` / `getHardware*` / `getChannelMask` / privacy / spatialization getters | recorded / read-back values |

`AAudio_convertResultToText` and `AAudio_convertStreamStateToText` return
static diagnostic strings.

## 4. Build and verification

```powershell
powershell -ExecutionPolicy Bypass -File D:\SilkSong-Neon\native\shim\build_aaudio.ps1
```

The script compiles with DevEco's OpenHarmony clang:

```text
clang --target=aarch64-linux-ohos --sysroot=<ndk>\sysroot \
  -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -shared -fvisibility=default \
  -I <sysroot>\usr\include -L <sysroot>\usr\lib\aarch64-linux-ohos \
  -Wl,-soname,libaaudio.so -Wl,--no-undefined -Wl,--build-id=sha1 \
  -o out\arm64-v8a\libaaudio.so aaudio_shim.c \
  -lohaudio -lhilog_ndk.z -lpthread
```

Verified output:

- **0 compiler warnings, 0 errors** (`-Wall -Wextra`, `-Wno-unused-parameter`)
- **`--no-undefined`** link passes against OHOS sysroot `libohaudio.so`,
  `libhilog_ndk.z.so`, `libc.so`
- `llvm-nm -D --defined-only`: **69** symbols, **27 / 27** required AAudio
  symbols present, 0 missing
- `llvm-readelf -d`:
  - `DT_SONAME = libaaudio.so`
  - `DT_NEEDED = libohaudio.so, libhilog_ndk.z.so, libc.so`
  - no `RPATH`/`RUNPATH`

## 5. Packaging notes (next step, outside this worker's ownership)

1. Copy `native/shim/out/arm64-v8a/libaaudio.so` into the HAP payload at
   `hap/entry/libs/arm64-v8a/libaaudio.so`.  Unlike `liblog_shim.so` etc.,
   **no rename is needed**: the file name and `DT_SONAME` are already
   `libaaudio.so`, matching FMOD's `dlopen("libaaudio.so")`.
2. No extra dependencies need staging: `libohaudio.so` and
   `libhilog_ndk.z.so` are HarmonyOS system libraries resolved by the
   dynamic linker; `pthread` comes from libc.
3. On device, HiLog tag `AAudioShim` logs `opened stream ...`, `closed
   stream ...`, FAST→NORMAL fallback, and OHAudio errors on failure, which
   makes the first audio bring-up easy to verify via `hdc shell hilog`.
4. App-level playback does not require a microphone permission; no OHAudio
   capturer is used.

## 6. Known limitations

- **Input/capturer streams are unsupported** (`AAUDIO_DIRECTION_INPUT`
  returns `AAUDIO_ERROR_UNIMPLEMENTED`).  FMOD output only needs playback;
  the record thread is not used for game audio.
- **Blocking `AAudioStream_read` / `AAudioStream_write` return
  `AAUDIO_ERROR_UNIMPLEMENTED`**; FMOD uses the callback path.
- **`setBufferSizeInFrames` / buffer capacity are software-level**: OHAudio
  does not expose an equivalent buffer-capacity setter, so the value is
  clamped to the reported range without changing hardware buffering.
- **`getFramesRead` mirrors `getFramesWritten`** for output streams.
- **`isMMapUsed` is always `false`**; the shim does not use AAudio's MMap
  transport.
- **Device routing, sessions, effects and channel masks are recorded only**
  (no OHAudio routing/session-manager calls).
- **Latency**: `LOW_LATENCY`/`NONE` performance modes request
  `AUDIOSTREAM_LATENCY_MODE_FAST`; HarmonyOS may transparently negotiate
  normal latency, in which case the shim retries once with `NORMAL` rather
  than failing stream creation.
- `framesPerBurst` is derived from OHAudio's callback frame size, falling
  back to a time-based estimate (5 ms FAST / 20 ms NORMAL) if the native
  query fails.
