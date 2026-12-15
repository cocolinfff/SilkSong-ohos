# M2 device layout — MateBook Pro S (HarmonyOS PC)

**Worker:** 12 (m2-device-content-prep)
**Target:** `<DEVICE_IP>:<PORT>` — HUAWEI MateBook Pro S (`MOR-M1`), HarmonyOS
`7.0.0.130(SP9C00E101R10P1)`, API 26, `arm64-v8a`, `/data` ≈ 353 GB free.
**App:** `com.silksong.neon` — debug-signed HAP, app uid `20020198`, SELinux
data context `u:object_r:debug_hap_data_file:s0` (the process runs as
`u:r:debug_hap:s0`).
**Script:** [scripts/m2_push_assets.py](../scripts/m2_push_assets.py)

This document records the **verified** on-device layout, the exact hdc
behaviour on this PC, the contents of the lightweight `data.apk`, the exact
catalog patch, the FakeJNI settings the M2 boot host must use, and the status
of the 9.07 GiB bundle push.

---

## 1. TL;DR — final device layout

Everything for M2 lives under `/data/storage/el2/base/files/silksong/` in the
**app-process view**. `hdc shell` sees the same directory through the host
view `/data/app/el2/100/base/com.silksong.neon/files/silksong/`.

| Purpose | App-process view (Unity / FakeJNI) | `hdc shell` view (host) | Size / status |
| --- | --- | --- | --- |
| Player image ZIP | `/data/storage/el2/base/files/silksong/data.apk` | `/data/app/el2/100/base/com.silksong.neon/files/silksong/data.apk` | 67,878,546 B — built, pushed |
| Addressables content root | `/data/storage/el2/base/files/silksong/aa` | `/data/app/el2/100/base/com.silksong.neon/files/silksong/aa` | 40-byte catalog content root |
| Retargeted bundles | `/data/storage/el2/base/files/silksong/aa/StandaloneLinux64/` | `/data/app/el2/100/base/com.silksong.neon/files/silksong/aa/StandaloneLinux64/` | 2,226 files, 9,741,573,082 B — pushed |
| `libil2cpp.so` | `/data/storage/el1/bundle/libs/arm64/libil2cpp.so` (inside HAP) | same HAP path | **must be packaged in HAP** (see §5) |

Directory tree under `.../silksong/aa/StandaloneLinux64/` (16 directories,
18 remote dirs created in total including `silksong`, `aa`):

```text
StandaloneLinux64/
├── 1210 top-level *.bundle                       4,555,364,656 B
├── atlases_assets_assets/            283 *.bundle 1,890,296,100 B
├── cinematics_assets_assets/          29 *.bundle   274,754,239 B
├── dataassets_assets_assets/          41 *.bundle    20,695,059 B
├── scenes_assets_scenes/               1 *.bundle         4,504 B
└── scenes_scenes_scenes/             662 *.bundle 3,000,458,524 B
                                          total: 2,226 files / 9,741,573,082 B
```

The directory name `StandaloneLinux64` is **not** renamed: the catalog embeds
that token, and `settings.json` has `m_buildTarget: "StandaloneLinux64"`.

---

## 2. hdc access rules on this device (measured)

| Operation | Result |
| --- | --- |
| `hdc -t T file send <local> /data/app/el2/100/base/com.silksong.neon/files/...` (no `-b`) | ❌ `[Fail]Error opening file: permission denied` |
| `hdc -t T shell "touch /data/app/el2/100/base/com.silksong.neon/files/x"` | ❌ `Permission denied` (SELinux) |
| `hdc -t T shell -b com.silksong.neon "ls"` (cwd `/mnt/debug/100/debug_hap/com.silksong.neon`) | ❌ `Permission denied` (debug shell is still uid 2000) |
| `hdc -t T file send -b com.silksong.neon <win-local-file> /data/storage/el2/base/files/silksong/aa/StandaloneLinux64/x.bundle` | ✅ works; file owned by app uid `20020198`, mode `0660`, context `debug_hap_data_file` |
| `hdc -t T file send -b com.silksong.neon <win-local-dir> /data/storage/el2/base/files/silksong/aa/StandaloneLinux64/<subdir>` | ✅ recursive tree transfer (creates subdirectories) |
| `hdc file send -b` to a path whose **parent does not exist** | ❌ `[Fail] ... no such file or directory` |
| `hdc file send -b` of an **empty** local directory | ❌ `[Fail] ... the source folder is empty` |
| `hdc -t T shell "find /data/app/el2/100/base/com.silksong.neon/files/... -type f -printf '%s %P\n'"` | ✅ read/list works from normal shell |
| `hdc -t T shell "rm -f /data/app/el2/100/base/com.silksong.neon/files/..."` | ✅ unlink works from normal shell (used only for `.keep` sentinels) |
| `hdc -t T file send <local> /data/local/tmp/x` | ✅ writable (shell uid) |
| `hdc -t T file send <local> /storage/media/100/local/files/Docs/Download/x` | ✅ writable (owner `file_manager`, mode `0660`) |
| `hdc file send` failure exit code | ⚠️ **always 0** even when it prints `[Fail]`; parse `FileTransfer finish` and verify remote sizes |

**Chosen path: the app sandbox via `-b com.silksong.neon`.** It is the only
path the app reads with zero extra permissions, and `-b` routes through the
debug-app data channel so hdc writes as the app uid with the correct SELinux
label. The plain host view `/data/app/el2/...` is denied for writes because
`hdcd` runs as `uid=2000(shell)`, not the app uid.

Alternatives considered and **not** used:

- `/data/local/tmp`: writable by hdc, but the app process reading it is not
  verified (SELinux app→`data_local_tmp` access is not established, and it
  would still need an app-side copy into the sandbox).
- Public Download (`/storage/media/100/local/files/Docs/Download` ↔ app view
  `/storage/Users/currentUser/Download`): shell-writable, and proven as a
  zero-copy path in `D:\HSL`, but the current `com.silksong.neon` HAP does
  not request `ohos.permission.READ_WRITE_DOWNLOAD_DIRECTORY` (user_grant), so
  it is not readable by the app today. The sandbox path avoids that entirely.

How `-b` creates missing directories: hdc rejects empty dirs and does not
create missing parents, so the script sends a one-file sentinel directory
(`.keep`) to each missing target path in shallow-first order and then unlinks
the `.keep` through the normal `hdc shell` host view. This created all 18
directories cleanly.

---

## 3. Lightweight `data.apk`

Built by `scripts/m2_push_assets.py build-apk` (mirrors SilksongAndroid's
`PlayerImage.kt`), output:

```text
D:\SilkSong-Neon\build\m2-device\data.apk
  size   67,878,546 bytes (67.9 MB)
  sha256 3d080284c7fb57fe309e4d1e8bf8499f5ab62951900a5057d95a541795da668f
  stored ZIP (all entries STORED / compression 0, flag bits 0, CRC+size in the
  local file header, no data descriptors), 29 file entries, no directory entries,
  no AndroidManifest/resources.arsc/META-INF (it is never installed; it is only
  opened by Unity as jar:file://<path>!/...)
  manifest: build/m2-device/data_apk_manifest.json
```

Unity reads the player image with `getPackageCodePath()` → it builds
`jar:file:///data/storage/el2/base/files/silksong/data.apk!/assets/bin/Data`
and reads `assets/aa/{settings.json,catalog.bin}` through the same jar URL
(see `docs/UNITY_BOOT_AND_VULKAN.md` §6.1 and SilksongAndroid `PlayerImage.kt`).

### 3.1 Exact entries

All paths are inside the ZIP:

`assets/bin/Data/` (27 files):

| Entry | Bytes | Notes |
| --- | ---: | --- |
| `Managed/Metadata/global-metadata.dat` | 35,908,720 | from `build/m2-il2cpp/data/Metadata/` (Worker 11 conversion), magic `0xFAB11BAF`, version 31, sha256 `51f9b0d071b7fb569c9fc20272a9d7898737e588e3cc6aa1e0ae4dde731befeb` |
| `Managed/Resources/*.dat` (12 files) | 1,236,865 total | `I18N.CJK`, `Mono.Data.Sqlite`, `mscorlib`, `Newtonsoft.Json`, `System.ComponentModel.Composition`, `System.Data`, `System.Data.Services.Client`, `System.Drawing`, `System.IO.Hashing`, `System.ServiceModel`, `System.Web`, `System.Web.Services` — from `build/m2-il2cpp/data/Resources/` |
| `Resources/unity default resources` | 3,743,124 | **AndroidPlayer** built-in (`build/m2-staging/unity-android/Data/Resources/unity default resources`), NOT the 5,858,500 B Linux depot copy |
| `Resources/unity_builtin_extra` | 672,952 | game's copy from depot, normalised to `6000.0.61f1` / platform 13 |
| `globalgamemanagers` | 328,580 | `set-unity-version 6000.0.61f1`, `set-graphics-apis 21` (Vulkan only), `set-build-version 6000.0.61f1`, TargetPlatform 13 |
| `globalgamemanagers.assets` | 874,940 | `extract-vulkan-android`: 9 shaders stripped to Vulkan slice, TargetPlatform 13 |
| `globalgamemanagers.assets.resS` | 2,796,240 | streamed data |
| `resources.assets` | 18,157,476 | `extract-vulkan-android`: 15 shaders stripped, TargetPlatform 13 |
| `resources.assets.resS` | 1,454,096 | streamed data |
| `sharedassets0.assets` | 4,176 | `extract-vulkan-android` (0 shaders), TargetPlatform 13 |
| `level0` | 1,672 | TargetPlatform 13 |
| `boot.config` | 162 | staging boot.config plus `scripting-backend=il2cpp` |
| `app.info` | 34 | copy from staging |
| `RuntimeInitializeOnLoads.json` | 6,062 | copy from staging (no patch assemblies registered in M2) |
| `ScriptingAssemblies.json` | 4,073 | copy from staging |
| `unity_app_guid` | 36 | `7b739d7f-c44a-00f7-604e-9b658371bc66` = MD5(SHA256(global-metadata.dat) hex string) formatted as UUID, same algorithm as `PlayerImage.guidFromMetadata` |

`assets/aa/` (2 files):

| Entry | Bytes | Notes |
| --- | ---: | --- |
| `catalog.bin` | 2,660,296 | patched content root (see §3.2); size unchanged |
| `settings.json` | 864 | copy from staging (`m_buildTarget: "StandaloneLinux64"`, `m_InternalId` = `{UnityEngine.AddressableAssets.Addressables.RuntimePath}/catalog.bin`) |

Deliberately **not** in the ZIP: all `*.bundle` files (on-device content tree),
`StreamingAssets/aa/catalog.hash`, `AddressablesLink/`, `Managed/*.dll`,
`MonoBleedingEdge/`, `Plugins/`, the Linux `Resources/unity default resources`,
the pre-patch Linux `*.assets`, and the `globalgamemanagers.m2-orig` backup.

### 3.2 Exact catalog patch

The staging catalog still contains the unpatched token
`{UnityEngine.AddressableAssets.Addressables.RuntimePath}` (56 bytes, one
occurrence; `m2_surgery_report.json` shows `runtimePathTokenCount: 1`). The
builder copies `catalog.bin` to `build/m2-device/aa/catalog.bin` and runs:

```bat
D:\SilkSong-Neon\build\m2-staging\tools\bundle-surgery\BundleSurgery.exe ^
  patch-catalog-path ^
  D:\SilkSong-Neon\build\m2-device\aa\catalog.bin ^
  D:\SilkSong-Neon\build\m2-device\aa\catalog.bin ^
  /data/storage/el2/base/files/silksong/aa
```

Output captured:

```text
  ✓ content root → /data/storage/el2/base/files/silksong/aa
    1 occurrence(s), 40 bytes + 16 padding, file size unchanged (2660296 bytes)
```

Verified afterwards: the RuntimePath token is gone, the 40-byte root string is
present, and the file length is still 2,660,296 bytes. The padded 16 `/`
separators collapse under POSIX path handling before the catalog's own
`/StandaloneLinux64/...` suffix, so bundle paths resolve to
`/data/storage/el2/base/files/silksong/aa/StandaloneLinux64/<rel>.bundle`.

---

## 4. FakeJNI / engine path settings required for M2 boot

`FakeJniConfig` in the M2 host must point at the paths above. The current M1-B
probe (`hap/entry/src/main/cpp/entry_probe.cpp`, line ~445) uses
`std::string p_apk = dir + "/data.apk";`, which points into the read-only HAP
libs directory and has no file; the M2 boot host must change it.

| `FakeJniConfig` field | Value | Why |
| --- | --- | --- |
| `data_apk_path` | `/data/storage/el2/base/files/silksong/data.apk` | returned by `Context.getPackageCodePath()` / `getPackageResourcePath()`; Unity opens `jar:file://<path>!/assets/...` |
| `source_dir` | `/data/storage/el2/base/files/silksong/data.apk` | returned for `ApplicationInfo.sourceDir` / `publicSourceDir` |
| `files_dir` | `/data/storage/el2/base/files` | `Context.getFilesDir()` / `getDataDir()` |
| `cache_dir` | `/data/storage/el2/base/cache` | `Context.getCacheDir()` |
| `external_files_dir` | `/data/storage/el2/base/files` | `Context.getExternalFilesDir()` |
| `obb_dir` | `/data/storage/el2/base/files/obb` | `Context.getObbDir()` |
| `package_name` | `com.silksong.neon` | `Context.getPackageName()` |
| `native_library_dir` | `/data/storage/el1/bundle/libs/arm64` | HAP libs dir (the `dladdr(module_dir())` value from M1-B) |
| `il2cpp_path` | `/data/storage/el1/bundle/libs/arm64/libil2cpp.so` | must live in HAP `libs/` — `dlopen()` from `/data/storage/el2/base/files/...` fails on this OS (`D:\HSL\docs\ohos-quirks.md` §1) |

Notes:

- Paths must be absolute, with no spaces, and must be the **app-process** view
  (`/data/storage/el2/base/files/...`), never the `hdc shell` host view
  (`/data/app/el2/100/base/...`). Passing the host view to the app produces
  "no such file".
- `getPackageCodePath()` returning `.../silksong/data.apk` is sufficient for
  Unity's data reads: `libunity.so` builds the `jar:file://` URL itself
  (`UNITY_BOOT_AND_VULKAN.md` §6.1). `Context.getAssets()` remains the
  policy-less fake `AssetManager` object; if M2 logs unhandled
  `AssetManager.open/list` calls, implement them over the same ZIP, but
  SilksongAndroid's `PlayerImage.kt` comment confirms the engine does not use
  AssetManager to find `assets/bin/Data`.
- Load order is unchanged: `libunity.so` (`RTLD_GLOBAL`) first, then the
  module manager's `findLibrary("il2cpp")` `dlopen`s `libil2cpp.so`.
  `libbionic_shim.so` is a `DT_NEEDED` of `libil2cpp.so` and is already
  staged in the HAP `libs/arm64-v8a/` directory alongside `libunity.so`,
  `libfake_jni.so`, `libvulkan_shim.so`, `libandroid.so`, `liblog.so`,
  `libmediandk.so`.

---

## 5. Exact M2 assembly instructions for the final boot worker

What exists right now (produced/verified by this worker):

- Device bundles: `/data/storage/el2/base/files/silksong/aa/StandaloneLinux64/`
  — 2,226 files, 9,741,573,082 bytes, verified by size (§6).
- Device `data.apk`: `/data/storage/el2/base/files/silksong/data.apk`
  — built from `build/m2-device/data.apk`, verified by size (§6).
- Host build artifacts:
  - `build/m2-device/data.apk` (67,878,546 B, sha256 `3d080284…`)
  - `build/m2-device/data_apk_manifest.json`

What the boot worker must do (owned by `hap/`, `native/`, Worker 11):

1. **Use Worker 11's `libil2cpp.so`.**
   It is now present at `D:\SilkSong-Neon\build\m2-il2cpp\out\arm64-v8a\libil2cpp.so`
   (357,149,896 B, built 23:23 local; Worker 11's `verify: PASS`). The
   conversion metadata it was built against is
   `build/m2-il2cpp/data/Metadata/global-metadata.dat` (35,908,720 B, sha256
   `51f9b0d0…`, matching the metadata packed into `data.apk`). **If Worker 11
   later re-runs the IL2CPP conversion and `global-metadata.dat` changes,
   rebuild and re-push the APK first** so its metadata and `unity_app_guid`
   match the library:
   ```bat
   python -I D:\SilkSong-Neon\scripts\m2_push_assets.py build-apk --push
   ```
2. **Package `libil2cpp.so` into the HAP** at
   `D:\SilkSong-Neon\hap\entry\libs\arm64-v8a\libil2cpp.so` (the HAP maps it to
   `/data/storage/el1/bundle/libs/arm64/libil2cpp.so`). It cannot be loaded
   from the sandbox (`dlopen` sandbox files → `EACCES`/`ENOENT` on OHOS).
   `libbionic_shim.so` must stay in the same libs dir (it is already there).
3. **Point the native host at the device `data.apk`.** In the M2 host's
   `FakeJniConfig` (`entry_probe.cpp` or its replacement), change
   `data_apk_path` and `source_dir` to
   `/data/storage/el2/base/files/silksong/data.apk`; keep `files_dir`,
   `cache_dir`, etc. as in §4. The rest of the M1-B boot sequence is
   unchanged (`JNI_OnLoad` → `initJni` → surface → `nativeRender` loop).
4. **Build, sign, install, launch the HAP** as in
   `docs/DEVICE_AND_SIGNING.md` / `scripts/build_m1_hap.py` (not touched here).
5. On boot, expect:
   - `ClassLoader.findLibrary("il2cpp")` → HAP path, `dlopen` succeeds;
   - Unity opens `jar:file:///data/storage/el2/base/files/silksong/data.apk!/assets/bin/Data/...`;
   - Addressables reads `assets/aa/settings.json` and the patched
     `assets/aa/catalog.bin`, then opens bundles at
     `/data/storage/el2/base/files/silksong/aa/StandaloneLinux64/...`.
6. If you need to re-verify the device content at any time:
   ```bat
   python -I D:\SilkSong-Neon\scripts\m2_push_assets.py status
   python -I D:\SilkSong-Neon\scripts\m2_push_assets.py push --verify
   ```

---

## 6. Bundle push: script usage, measured speed, completion status

### 6.1 Script commands

```bat
:: compare local tree with device (lists sizes, missing/mismatched)
python -I D:\SilkSong-Neon\scripts\m2_push_assets.py status

:: incremental push: skips files whose remote size already matches;
:: sends the rest with 4 concurrent `hdc file send -b` workers, retries once,
:: then verifies every file's size on device
python -I D:\SilkSong-Neon\scripts\m2_push_assets.py push --jobs 4
python -I D:\SilkSong-Neon\scripts\m2_push_assets.py push --dry-run

:: fresh-tree bulk mode: one directory transfer (hdc -b recurse), then
:: size-verify and repair any mismatch individually
python -I D:\SilkSong-Neon\scripts\m2_push_assets.py push --bulk

:: build (and optionally push) the lightweight data.apk
python -I D:\SilkSong-Neon\scripts\m2_push_assets.py build-apk
python -I D:\SilkSong-Neon\scripts\m2_push_assets.py build-apk --push
```

Incremental matching is by **size** (as specified): if the connection drops or
the process is killed, rerun `push` — complete files are skipped, truncated
ones (smaller size) are re-sent. The script always finishes with a full remote
size comparison and exits non-zero on any mismatch.

### 6.2 Measured transfer speed

| Test | Payload | Time | Result |
| --- | ---: | ---: | ---: |
| `hdc file send -b` single file (to app sandbox) | 125,858,576 B | 6.795 s | **18.5 MB/s** (18,522 kB/s) |
| 3 parallel single-file sends (to `/data/local/tmp`) | 377,575,728 B total | 17.6 s wall | ~21.4 MB/s aggregate (bandwidth shared, no scaling) |
| 41-file directory tree transfer (20.7 MB) | 20,695,059 B | 5.067 s | ~4.1 MB/s — directory send pays ~96 ms/file ack overhead |
| **Actual incremental push (4 workers, 2,226 files)** | **9,741,573,082 B** | **see below** | **~20–21 MB/s sustained** |

Because a single directory transfer serialises ~2,226 file acks at ~96 ms
each, the script defaults to concurrent per-file sends (`--jobs 4`), which
overlaps the per-file latency with data transfer and sustains ~21 MB/s.

### 6.3 Completion status

- **Push started:** 2026-12-14 ~23:20:45 local (UTC+8)
- **Push finished:** 2026-12-14 ~23:28:25 local — **7.7 min**, **21.17 MB/s**
  over 4 concurrent `hdc file send -b` workers.
- **Result:** all **2,226 files / 9,741,573,082 B (9.742 GB)** pushed from
  `D:\SilkSong-Neon\build\m2-staging\game_data\StreamingAssets\aa\StandaloneLinux64\`
  to `/data/storage/el2/base/files/silksong/aa/StandaloneLinux64/`
  (host view `/data/app/el2/100/base/com.silksong.neon/files/silksong/aa/StandaloneLinux64/`).
- **Final remote verification:** `[verify] OK: all 2226 files present with
  matching size (9.742 GB) on <DEVICE_IP>:<PORT>`; `PUSH_EXIT=0`.
  Re-running `status` reports 2,226/2,226 matching by size, 0 mismatched,
  0 missing, 0 to transfer; a second `push` skips everything and verifies in
  ~4.1 s.
- **`data.apk` push:** built and pushed with
  `build-apk --push`; on-device
  `/data/app/el2/100/base/com.silksong.neon/files/silksong/data.apk` is
  67,878,546 bytes; on-device `sha256sum` =
  `3d080284c7fb57fe309e4d1e8bf8499f5ab62951900a5057d95a541795da668f`
  (matches local), owned by app uid
  `20020198`, mode `0660`, context `debug_hap_data_file`.
- **Device state:** all probe files/directories used during path testing were
  removed; `.../files/` contains only the pre-existing `m1_probe.log` and
  `silksong/{data.apk,aa/...}`. `/data/local/tmp` and Download probes were
  also removed.

Log of the push: `D:\SilkSong-Neon\build\m2-device\push.log`.
