# Native shims for `libunity.so` (Unity 6000.0.61f1, ARM64)

This directory contains four small shared libraries that supply the **118
dynamic symbols** which Android ARM64 `libunity.so` imports but the DevEco
OpenHarmony NDK (`aarch64-linux-ohos`) does not export.  The gap is
enumerated in [`docs/SYMBOL_GAP_REPORT.md`](../../docs/SYMBOL_GAP_REPORT.md).

| Library | Source | Symbols | Backing implementation |
| :--- | :--- | ---: | :--- |
| `libbionic_shim.so` | `bionic_shim.c` | 14 | bionic/libc compatibility layer |
| `liblog_shim.so` | `log_shim.c` | 4 | HiLog (`libhilog_ndk.z.so`) |
| `libandroid_shim.so` | `android_shim.c` | 33 | `libnative_window.so`, `libnative_vsync.so`, epoll/eventfd |
| `libmediandk_shim.so` | `mediandk_shim.c` | 67 | safe stubs (no OHOS `libmediandk`) |
| **Total** | | **118** | |

`android_compat.h` holds the Android NDK type/constant declarations that the
OHOS NDK omits (`ANativeWindow`, `ALooper`, `AChoreographer`, `ASensor*`).

## Build

```powershell
powershell -ExecutionPolicy Bypass -File .\build_shims.ps1
```

The script compiles each source with DevEco's OpenHarmony clang:

```
--target=aarch64-linux-ohos --sysroot=<ndk>\sysroot -shared -fPIC -O2
-Wl,--no-undefined
```

and writes the `.so` files to `out/arm64-v8a/`.  `--no-undefined` guarantees
that every OHOS/`libc` symbol referenced by the shims resolves at link time.

After linking, the script runs `llvm-nm -D --defined-only` on all four
libraries, compares the export set with the 118 symbols from the gap report,
and fails if any are missing.  It also writes `out/arm64-v8a/symbol_coverage.txt`.

Current result: **118 / 118 symbols exported, 0 compilation warnings, 0 link errors.**

## Integration notes

`libunity.so` declares these `DT_NEEDED` entries:

```
libandroid.so liblog.so libz.so libEGL.so libmediandk.so libm.so libdl.so libc.so
```

OpenHarmony has no `libandroid.so`, `liblog.so` or `libmediandk.so`, so at
packaging time the shim files must be made available under those names
(copy, symlink, or set the SONAME accordingly):

| Unity needs | Point it at |
| :--- | :--- |
| `liblog.so` | `liblog_shim.so` |
| `libandroid.so` | `libandroid_shim.so` |
| `libmediandk.so` | `libmediandk_shim.so` |

`libbionic_shim.so` has no corresponding Android `DT_NEEDED` name: its
symbols (`__errno`, `__sF`, `__system_property_*`, …) are the bionic `libc`
surface itself.  It must be loaded with **global** scope before `libunity.so`
is loaded, e.g.:

```c
dlopen("libbionic_shim.so", RTLD_NOW | RTLD_GLOBAL);
```

or by adding it to the app executable's own `DT_NEEDED`.  Otherwise the
bionic symbols remain undefined.

The shims export **unversioned** symbols, while `libunity.so` references e.g.
`__errno@LIBC`.  ELF allows an unversioned definition to satisfy a versioned
reference (the same mechanism `LD_PRELOAD` interposition relies on), so no
`.symver` directives are required.

## ABI caveats

These are intentional trade-offs in the stub/bridge implementations.  They do
not affect symbol coverage or linking, but they constrain what the ported
game can do until replaced with real OHOS integrations.

1. **`__sF` is a bionic-layout placeholder, not a musl `FILE`.**
   bionic defines `stdout`/`stdin`/`stderr` as `&__sF[1]`, `&__sF[0]`,
   `&__sF[2]`; code compiled against bionic headers embeds direct references
   to this array.  The shim exports a correctly-sized, correctly-aligned,
   zero-initialised bionic-layout array (with 64 bytes of headroom per slot so
   `&__sF[2]` cannot read past the object).  **Do not pass a pointer into
   `__sF` to musl stdio functions** (`fprintf`, `fwrite`, …) — musl would
   interpret the bionic layout as its own `_IO_FILE` and crash or corrupt
   memory.  Route console output through `__android_log_*` (HiLog) instead.

2. **`ANativeWindow_fromSurface` / `ANativeWindow_toSurface` return `NULL`.**
   There is no Java `Surface`/`JNIEnv` in a native OpenHarmony application.
   The port must obtain its `OHNativeWindow` through
   `OH_NativeWindow_CreateNativeWindowFromSurfaceId()` and pass it directly.

3. **`AChoreographer` is period-driven, not a true VBlank callback.**
   `OH_NativeVSync_RequestFrame()` delivers through the *calling thread's*
   message loop; the shim instead runs a dedicated dispatcher thread that
   ticks at `OH_NativeVSync_GetPeriod()` (60 Hz fallback) and drains queued
   one-shot callbacks.  This avoids depending on the game thread owning an OH
   event loop, at the cost of up to one frame of phase jitter versus a real
   vsync interrupt.  Timestamps use `CLOCK_MONOTONIC` nanoseconds.

4. **`ALooper` is a real implementation** (epoll + `eventfd` + thread-local
   looper), not a stub.  It honours `ALOOPER_POLL_*`, `ALOOPER_EVENT_*`, the
   "return 0 removes the fd" callback convention, and `ALooper_wake()`.
   `ALooper_prepare` keeps one looper per thread; `ALooper_release` destroys
   it when the reference count reaches zero.

5. **`ASensor*` are stubs.**  No sensor manager, no event queue, no sensor
   data.  Motion/tilt/gyro input is unavailable (all getters return
   `NULL`/`0`/`-ENOSYS`).  Add a bridge over `libohsensor.so` if the game
   needs it.

6. **`libmediandk` symbols are stubs.**  Every `AMediaCodec`,
   `AMediaExtractor`, `AImageReader`, `AImage`, `AHardwareBuffer` function
   returns `NULL` / `AMEDIA_ERROR_UNSUPPORTED` / `-1`, and
   `AMediaFormat_get*` returns `false`.  The 15 `AMEDIAFORMAT_KEY_*` globals
   carry the exact NDK strings.  Video/audio playback must be reimplemented on
   OpenHarmony's `AVPlayer`/`AVDemuxer`/`AVMetadataExtractor`; the stubs only
   keep linkage and the "media unavailable" path well-defined.

7. **`__system_property_*` serve a fixed fake property table.**
   `ro.build.version.sdk` → `34`, `ro.product.cpu.abi` → `arm64-v8a`,
   `ro.product.manufacturer` → `Huawei`, etc.  Unknown properties return an
   empty value.  `__system_property_find` returns a pointer to a shim-private
   `struct prop_info` that is *not* bionic's 128-byte serialized layout; only
   `__system_property_read` on that pointer is safe.

8. **`__android_log_buf_write` ignores its buffer id.**  All buffers are
   funnelled into the `LOG_APP` HiLog domain.  Unity-controlled format strings
   are formatted with `vsnprintf` and emitted as `%{public}s`, so they can
   never be interpreted as HiLog privacy markers.

9. **`__thread` in `libandroid_shim.so` uses emulated TLS** on this target;
   the library exports its own `__emutls_get_address`, so it has no extra
   runtime dependency.  (`_init`/`_fini` are also exported — standard
   toolchain artifacts.)
