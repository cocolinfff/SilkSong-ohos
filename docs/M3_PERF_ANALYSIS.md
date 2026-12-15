# M3 Performance Analysis — 12–18 fps → 60 fps

**Worker:** 17 (`m3-o2-il2cpp-perf`)
**Date:** 2026-12-15
**Device / build under audit:** MateBook Pro S (HUAWEI MOR-M1, HarmonyOS PC, 14 cores:
10 big `0x3ff0` + 4 little `0xf`), Silksong language-select scene running on the M2
boot path (`com.silksong.neon`, Unity 6000.0.61f1 `libunity.so`, `-O1` `libil2cpp.so`).

**Inputs read (read-only):**
- `build/m2-boot/m2_final_boot.log` (2,552 lines: 78 hilog lines + 2,398 `m1_probe.log` lines)
- `build/m2-boot/vkshim_final.log` (1,956 lines, accumulated over prior runs)
- `hap/entry/src/main/cpp/entry_probe.cpp`
- `native/host/fake_jni.c`
- `native/host/vulkan_ohos_shim.c`
- `scripts/m2_build_il2cpp.py` (build flags / caching)

**Owned by this worker (only files written):**
- `build/m2-il2cpp/` (rebuilt `-O2` artifact, logs, summaries)
- `docs/M3_PERF_ANALYSIS.md` (this file)

**No source file was modified.** The fixes below are specified for the M3 integrator.

---

## 0. TL;DR — Top 3 bottlenecks to reach 60 fps

| # | Bottleneck | Why it caps frame rate | Fix (in priority order) |
| --- | --- | --- | --- |
| 1 | **Steady-state 45.5 ms/frame spent *inside* `nativeRender()` / engine wait, with no attribution** — probe only shows milestones; pacing ticker runs on a relative `sleep_for(16667 µs)` and render/ticker threads have no big-core affinity or priority (Unity's 64 `Process.setThreadPriority` calls are silently ignored by `fake_jni.c`) | The log proves the ~45 ms is *not* logging (<0.1% of frame). It is render-thread CPU work, GPU/present at the native **3120×2080** surface, or ticker-cadence lag. Without timing split none can be fixed. Pacing/scheduling is a hard upper bound on 60 fps and is cheap to fix correctly. | Instrument `nativeRender` entry/exit + ticker period; fix ticker to absolute `clock_nanosleep(TIMER_ABSTIME)`; pin render+ticker to big cores (`sched_setaffinity` mask `0x3ff0`); implement `Process.setThreadPriority` (or raise priority in `entry_probe.cpp`). Then measure the 45 ms split (CPU vs wait vs present) to pick the next lever (expected: GPU fill at 3.0× 1080p or `-O2` IL2CPP). |
| 2 | **`libil2cpp.so` compiled at `-O1`** (all 1,578 TUs: 967 generated `.cpp`, 363 runtime `.cpp`, 203 generated `.c`, GC/zlib/brotli/compat) | Generated IL2CPP game code + runtime are the render thread's CPU work; `-O1` leaves vectorization/inlining on the table. | **Done in this task:** rebuilt at `-O2` (see §4). Next options if still CPU-bound: `-flto=thin`, drop `-fstack-protector` for generated TUs, evaluate `--emit-null-checks`/`--enable-array-bounds-check` (requires reconversion, higher risk). |
| 3 | **Synchronous per-call logging on the JNI/hot path** — `fake_jni.c` formats and emits a log for *every* JNI call (including `DEBUG`), routed through `entry_probe.cpp::probe_log()` which does `OH_LOG_INFO` + mutex + `mkdir`×5 + `open/write×3/close` **per line**; `vulkan_ohos_shim.c::shim_log()` does `open/write×2/close` per line. | Measured steady-state cost is small (≈1.08 lines/frame, ≤47 µs/line → <0.1% of 45.5 ms), so it is **not** the 22 fps steady-state cause. It *is* a real startup/loading hitch source (749 probe lines inside frame #1, 728 of them `fake_jni`; 64 inside the 3 ms frame #3) and serializes all threads on `g_mutex` + hilog. | Add a log-level threshold checked *before* `vsnprintf`; default `WARN`/off in M3; hoist `ensure_parent_dirs()` to startup and reuse a single append fd (or buffered/async writer) in `probe_log()`; same for `shim_log()`; disable the startup `/proc/self/maps` watcher + milestone logs. |

> **Honest scope of the evidence:** the only fps numbers in the log are milestone
> frames (#1–#10, #60, #120, #600), so the steady-state 45.5 ms/frame is known, but
> its internal split (IL2CPP CPU vs engine wait vs Vulkan present/GPU at 3120×2080)
> is **not** observable from the current instrumentation. Fix #1 includes the
> exact instrumentation needed to answer that before spending effort on #2/#3.
> The 3120×2080 native resolution (~6.5 MP, 3.0× 1080p) is a first-order GPU
> fill-rate hypothesis, not a proven bottleneck.

---

## 1. Measured baseline from `build/m2-boot/m2_final_boot.log`

Frame markers come from `entry_probe.cpp` lines 1081–1096 (hilog millisecond
timestamps on render thread tid 32233).

| Interval | Hilog span | ms / frame | fps |
| --- | --- | ---: | ---: |
| Frame #1 (engine init + 749 probe lines, 728 from `fake_jni`) | 01:03:24.119 → 24.612 | 493 (one-off) | — |
| Frame #2 (scene load, 77 probe lines) | 24.612 → 24.901 | 289 (one-off) | — |
| Frame #3 (64 probe lines, engine work included) | 24.901 → 24.904 | 3 | — |
| Frame #4 / #5 / #6 / #7 / #8 / #9 / #10 | 24.904 → 25.092 | 15 / 9 / 76 / 0 / 19 / 34 / 33 | — |
| #10 → #60 (50 frames, asset/language load) | 25.092 → 29.480 | 87.8 | 11.4 |
| #60 → #120 (60 frames, "UIManager not found" burst) | 29.480 → 37.126 | 127.4 | 7.8 |
| **#120 → #600 (480 frames, steady-state language screen)** | 37.126 → 58.980 | **45.5** | **22.0** |
| Overall #1 → #600 (599 frames) | 24.119 → 58.980 | 58.2 | 17.2 |

Log-line accounting (`m1_probe.log` copy, 2,398 lines; 2,433 timestamped lines incl. header):
- **95% (2,312 / 2,433) of all timestamped probe lines are `fake_jni` messages.**
- Frame #1: 749 lines (728 `fake_jni`), Frame #2: 77, Frame #3: 64.
- Steady state #120→#600: **479** `CallVoidMethod(java/lang/Class#executeMainThreadJobs()V)`
  (≈1.0/frame) + **20** `InputDevice.getDeviceIds` pairs (`CallStaticObjectMethod` +
  unresolvable-policy WARN, ≈1 poll every 24 frames) = **519 lines / 480 frames ≈ 1.08 lines/frame**.
- Per-line cost bound: frame #3 processed 64 log lines + engine work in 3 ms ⇒ **≤47 µs per
  `probe_log` line** (≈ 47 µs × 1.08 ≈ 50 µs/frame ≈ **0.11% of the 45.5 ms steady-state frame**).
- `vkshim_final.log`: 1,956 lines / 185,984 B, **appended across runs** (17 shim loads,
  18 `vkCreateInstance`, 9 `seeded Unity gipa`). In the final run the shim logs only during
  init; after the 400-call cap on `gipa` logging (line 410–423) it is silent in steady state.
  The shim only interposes `vkGetInstanceProcAddr`, `vkCreateInstance`,
  `vkCreateSurfaceOHOS`, `vkCreateAndroidSurfaceKHR`; all draw/present entry points are
  returned directly from the real driver, so **the Vulkan shim performs no per-frame work**.

### Unity thread-priority signal in the log
`CallStaticVoidMethod(android.os.Process#setThreadPriority(II)V)` appears **64 times**
during boot. `fake_jni.c` has **no dispatch at all** for `CallStaticVoidMethod*`
(lines 1075–1091 only log), so every priority request from the engine is dropped.
Combined with `SystemInfo ARM big.LITTLE configuration: 10 big (mask: 0x3ff0),
4 little (mask: 0xf)`, the render thread and ticker run at default nice and inherit
whatever affinity mask the OHOS XComponent/UI thread had when `std::thread` was created.

---

## 2. Detailed bottleneck audit (by file)

### 2.1 `hap/entry/src/main/cpp/entry_probe.cpp`

| ID | Location | Finding | Impact | Fix |
| --- | --- | --- | --- | --- |
| E1 | `start_frame_ticker()` lines 735–752 (sleep at 749) | Tick loop is `tick(now); sleep_for(16667 µs);` — a **relative** sleep *after* the tick call. Effective period = `tick_work + 16.667 ms + nanosleep oversleep`, so the ticker drifts and can never hold 60 Hz; `now` (lines 744–748) is sampled *before* `tick()`, adding phase lag. No deadline catch-up. | Hard upper bound on frame cadence below 60 Hz with jitter; ping-pongs with the engine's frame-pacing condvar (`libunity+0xa26e54 -> a4625c`). | Use an absolute deadline: `struct timespec next; clock_gettime(CLOCK_MONOTONIC,&next); next += step;` then `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL)`; advance `next` by a fixed `16666667 ns` (optionally clamp/skip if >1 period behind so it doesn't burst). Sample the timestamp immediately before calling `tick()`. |
| E2 | Render thread lines 1066–1103 | `std::thread(...).detach()` calling `nativeRender` has **no priority or CPU affinity**. Same for ticker (line 740). | On 10 big (0x3ff0) + 4 little (0xf), the perf-critical render and ticker threads can land on / inherit a little-core or single-core mask and get preempted by the UI thread; compounds E1. | Before the render loop: `cpu_set_t set; CPU_ZERO(&set); for (int i=4;i<14;++i) CPU_SET(i,&set); sched_setaffinity(0,sizeof(set),&set);` (or parse big mask from `/sys/devices/system/cpu/cpu*/cpufreq` / hardcode 0x3ff0 with fallback to no-op on failure), plus `setpriority(PRIO_PROCESS, 0, -16)` (or pthread `sched_setscheduler` SCHED_FIFO only if permitted; log errno on failure). Do the same in the ticker thread before its loop. |
| E3 | `probe_log()` lines 126–150, `ensure_parent_dirs()` lines 112–120 | Every line: `OH_LOG_INFO` + `std::lock_guard(g_mutex)` + `ensure_parent_dirs()` (**`mkdir()` on every path prefix, 5 syscalls for `/data/storage/el2/base/files`**) + `open(O_CREAT|O_APPEND)` + 3 `write()` + `close()`. Called synchronously from the render thread (via `fake_jni_log_cb`) and from all threads. | Startup hitch (frame #1 logged 728 JNI lines; ~11 syscalls + hilog socket write each), cross-thread mutex contention, and ~50 µs/frame steady-state overhead. | Call `ensure_parent_dirs(g_log_path)` once in `run_m1b_probe()`. Keep one `O_APPEND` fd (reuse `g_sig_log_fd`; it is already opened at line 809) instead of open/3×write/close per line — or buffer in memory and flush on a timer/at milestone frames. Combine prefix+msg into a single `writev`/buffer. In M3, make logging asynchronous or disabled by default (see E4). |
| E4 | `fake_jni_log_cb()` lines 523–533; milestone logging lines 1081–1096 | Callback funnels **all** levels (including `DEBUG`) through `probe_log` a second time (double `vsnprintf`: once in `fake_jni_log`, once in `probe_log`), plus `OH_LOG_INFO`. Milestone frames `<=10`, `60`, `120`, every 600 log before/after `nativeRender` on the render thread. | Second format pass + hilog + file I/O inside the JNI caller thread. Small per frame, significant during loading. | Honor a runtime log level (default `WARN` or off in M3; opt-in via marker file/env for debugging). Drop `DEBUG`/`INFO` in the callback. Gate milestone logging behind the same flag; keep the watchdog but make it timer-based (it already is, 2 s sleep). |
| E5 | Diagnostic watcher lines 1133–1185 | 25 iterations × 120 ms: re-reads `/proc/self/maps` (`snapshot_maps`, fopen/parse/sort), checks/re-arms SIGSEGV handler, reads libunity slots, logs map changes. | Startup only (first ~3 s, overlaps frames #1–#60); competes with loading. | Compile out or guard behind a debug flag for M3 release. |
| E6 | Render loop lines 1078–1102 | Tight `for(;;)` with no sleep — **this is correct** (engine paces via `nativeRender`); do not add a sleep here. However `g_render_frames.store()` and milestone `probe_log` are on the render thread. | None from pacing; minor logging only. | Keep no-sleep loop; add timing accumulation (see §3). |
| E7 | `silk_song_cond_wait` lines 698–721 | Interposes `pthread_cond_wait` for all of `libunity`; non-matching callers pay one return-address compare + indirect call. The Unity frame-pacer wait (`a4625c`) if it uses `pthread_cond_wait` is forwarded to real cond wait. | Negligible. | No change needed. |
| E8 | `run_m1b_probe()` thread handoff lines 1058–1066 | `initJni`/`nativeResume` run on the OHOS UI/XComponent thread (tid 31980) but `nativeRender` runs on a new std::thread (tid 32233). Works, but Unity's thread-local "main thread" state and affinity expectations may not match. | Correctness/affinity risk; engine may schedule differently. | If the XComponent callback thread can safely host the loop (or an OHOS worker with explicit affinity), consider calling `nativeRender` on the thread that ran `initJni`; otherwise keep the dedicated thread and set E2 affinity/priority explicitly. |

### 2.2 `native/host/fake_jni.c`

| ID | Location | Finding | Impact | Fix |
| --- | --- | --- | --- | --- |
| J1 | `fake_jni_log()` lines 39–52; `log_call()` lines 244–252; call sites in every `jni_*` wrapper (FindClass 489, NewGlobalRef 567, NewObject 591, CallObjectMethodV 662, prim macro 688–711, CallBoolean 733–760, CallVoid 770–786, static calls 1016–1091, GetFieldID/GetStaticFieldID 871–886, GetObjectField 904–918, GetStaticObjectField 959–985, NewStringUTF 1128–1133, IsInstanceOf 617–623, etc.) | **Every JNI call logs unconditionally**, including `DEBUG` lines, and always pays `vsnprintf` into a 1024-byte stack buffer before invoking the logger. No level filter, no enable flag. In steady state Unity calls `Class.executeMainThreadJobs()V` once per frame (every frame logs) and polls `InputDevice.getDeviceIds` every ~24 frames (2 log lines per poll). | ~1.08 lines/frame steady state (see §1); 728 lines during frame #1; each line costs the full E3 path (hilog + 5 mkdir + open/3×write/close). | Add `fake_jni_set_log_level(int)` checked at the top of `fake_jni_log()` **before** `vsnprintf`; default to `WARN` in M3 (env/marker opt-in to `INFO`/`DEBUG`). Suppress `log_call` on the hot paths unless level permits. Move `log_call` formatting behind the level check inside `log_call` too. |
| J2 | `jni_CallStaticVoidMethod*` lines 1075–1091 (and non-virtual/static variants around 850–867, 786–821) | Static void calls only log; arguments are discarded and **no policy dispatch exists**. `android.os.Process.setThreadPriority(II)` (64 calls during boot) is a no-op, as are `setRequestedOrientation` etc. | Drops Unity's own request to boost render/audio/worker thread priorities. | Add a `dispatch_static_void_call(owner, name, ...)` consulted in `CallStaticVoidMethodV`/`A` using the method signature to pull args. For `android.os.Process.setThreadPriority`: read `int tid, int pri`; map Android priority to nice (`URGENT_AUDIO -19→-19`, `AUDIO -16→-16`, `URGENT_DISPLAY -8→-8`, `DISPLAY -4→-4`, `FOREGROUND -2→-2`, `DEFAULT 0→0`, `BG 10→10`, `LOWEST 19→19`) and call `setpriority(PRIO_PROCESS, tid, nice)`; log failure once if `EPERM`. For `setRequestedOrientation` keep no-op. |
| J3 | `dispatch_object_call()` lines 266–411 (`getResources` 316, `getConfiguration` 319, `getDisplayMetrics` 322, `getDisplay` 325, `getLooper` 331, `obtainMessage/obtain` 334, `newInterfaceProxy` 337, `getPackageInfo` 369) via `object_ref()` lines 201–208 | Each call `calloc`s a fresh `FakeRef` that is **never freed** (`fake_jni_destroy` doesn't free refs; comment lines 128–129). Also `NewGlobalRef` returns the same pointer; no tracking needed. | Unbounded heap growth on polled paths (`getResources`/`getConfiguration` logged 24× in one run; could be per-frame in gameplay); allocator churn. | Intern/cache singleton `FakeRef` objects per class name (e.g., a small static array of pre-made `Resources`, `Configuration`, `DisplayMetrics`, `Display`, `Looper`, `Message`, `JNIBridge$Proxy`, `PackageInfo`). |
| J4 | `intern()` 134–152, `method_ref()` 166–182, `field_ref()` 184–199 | Linear linked-list scans over all interned classes/strings/methods/fields on every `FindClass`/`string_ref`/`GetMethodID`/`GetFieldID`. | Startup/init dominant; could matter if engine calls `GetMethodID`/`GetFieldID` frequently (normally only at init). | Replace with small open-addressing hash table or keep a last-hit cache. Low priority. |
| J5 | `dispatch_object_call` missing policy for `android.view.InputDevice.getDeviceIds()` (logged 47× as WARN), `java.util.Locale.getDefault` (2×), `Context.getSystemService` (9×), `checkCallingOrSelfPermission` (3×) | Returns NULL + emits two log lines per `getDeviceIds` poll every ~24 frames (CallStaticObjectMethod INFO + WARN). | Minor log churn; input polling retries. | Add policy returning an empty `int[]` for `getDeviceIds` (or a 1-element array), a constant `Locale` object, and permission `0` (GRANTED=0? check Unity expectation — currently `dispatch_int_call` default logs unhandled and returns 0; add explicit policy to silence). |
| J6 | `jni_GetStringChars()` 1112–1123 | `malloc`s a `jchar` copy per call; caller must call `ReleaseStringChars` (which frees). | Allocation churn if called per frame on strings. | Cache a mutable jchar buffer per interned string, or at least keep as-is if rarely called (not in the logged hot set). |
| J7 | Comment lines 19–21 vs actual usage | Runtime is explicitly not thread-safe (`g_ctx` lists mutated unsynchronized) but Unity calls JNI from multiple threads (`AttachCurrentThread` etc.). | Potential list corruption / crash under multithreaded gameplay, not fps. | Add a mutex around interning/allocation paths in M3 hardening. |

### 2.3 `native/host/vulkan_ohos_shim.c`

| ID | Location | Finding | Impact | Fix |
| --- | --- | --- | --- | --- |
| V1 | `shim_log()` lines 98–121 | Per line: `vsnprintf` + hilog `__android_log_print` (or `fprintf(stderr)`) + `open(SHIM_LOG_PATH, O_CREAT|O_APPEND)` + 2×`write` + `close`. No level filter, no size cap; file appends across runs forever (185,984 B / 1,956 lines accumulated over ~17 shim loads). | Init-time only (~400 `gipa` log lines + creation logs); each line costs open/write/close. Not per-frame. | Keep one fd, write `vsnprintf` buffer with a single `write`, or disable file logging in M3 via a level/flag; truncate `SHIM_LOG_PATH` once in `shim_ctor()` (O_TRUNC) so it doesn't grow across runs. |
| V2 | `vkGetInstanceProcAddr()` lines 384–425 | Logs the first 400 resolutions with `dladdr()` + `snprintf` + `shim_log` (lines 410–423); afterwards still does an atomic increment. `resolve_real()` takes `g_lock` on every forwarded lookup (line 405) even though resolved. | Init-only hot loop (~400 lookups, each with `dladdr` + open/write/close). Steady-state Vulkan draw/present calls bypass the shim entirely. | Cache resolved fn pointer for `g_real_gipa` with a relaxed atomic checked before locking; gate the 400-call logging behind a debug flag. |
| V3 | `vkCreateAndroidSurfaceKHR` / `vkCreateSurfaceOHOS` lines 297–334; `rewrite_extensions` 234–266; `vkCreateInstance` 268–295 | `LOGI` calls during surface/instance creation only (2 surfaces created in final run). | Negligible. | No change needed beyond V1. |

### 2.4 `scripts/m2_build_il2cpp.py` (compiler/runtime flags — for M3 integrator, script not owned here)

| ID | Location | Finding | Impact | Fix / note |
| --- | --- | --- | --- | --- |
| B1 | `--opt` default `-O1` (line 1320); `cxxflags` lines 647–669; C/zlib/brotli/gc flags 750–845 | Whole `libil2cpp.so` built at `-O1` (`-march=armv8-a`). | Game logic + runtime CPU time. | **Rebuilt at `-O2`** in this task (§4). Flags signature changes wipe `obj/`, forcing a full 1,578-TU recompile (~10 min). |
| B2 | `convert_to_cpp()` lines 450–461 | `--emit-null-checks --enable-array-bounds-check` are enabled in IL2CPP conversion; every generated method carries explicit null/bounds checks. | Per-access branches in all game code. | Requires `--reconvert` + full rebuild + re-verification of device behavior (removing null checks changes behavior on fake-JNI NULL returns — risky). Evaluate only after instrumentation shows IL2CPP CPU-bound; keep `-O2` metadata identical for A/B. |
| B3 | `cxxflags` line 659, 656, etc. | `-fstack-protector` on all generated TUs; `-fno-strict-overflow`; no LTO/ThinLTO; `-fexceptions` on generated C++. | Small-to-moderate codegen overhead / missed optimization. | Later options: `-flto=thin` at link (very slow link on 357 MB `.so`), drop `-fstack-protector` for generated `cpp/` TUs, `-march=armv8-a+crc` (broadly safe on ARMv8 SoCs; verify target device). Do not drop `-fexceptions` from runtime without checking `libil2cpp` uses; generated code may allow `-fno-exceptions`. |
| B4 | GC defines lines 727–748 | `ALL_INTERIOR_POINTERS=1`, `USE_MUNMAP=1`, `GC_THREADS=1`, `IL2CPP_INCREMENTAL_TIME_SLICE=3`. Runtime already calls `GC_enable_incremental()` + `GC_set_time_limit(3)` (`libil2cpp/gc/BoehmGC.cpp:121–123`), so GC is incremental with 3 ms slices (good). `USE_MUNMAP=1` adds `munmap`/`mmap` churn + TLB shootdowns on big.LITTLE during collection. | Possible periodic frame spikes, not steady-state average. | If instrumentation shows GC pauses (`GC_set_on_collection_event` hook / timestamps), test compiling `gc.c` with `-DUSE_MUNMAP=0`. Keep incremental mode. |

---

## 3. Prioritized M3 implementation plan & verification

### P0 — required before chasing steady-state fps (all in `entry_probe.cpp` / `fake_jni.c`)

1. **Instrument frame time split** (no behavior change, debug-gated):
   - In the render loop around `nativeRender()`: `clock_gettime(CLOCK_MONOTONIC)` before/after; accumulate `render_ns`, `wait_ns` is not directly visible, so also count how many ticker ticks elapsed during the call (`g_tick_count` atomic incremented in `tick()`).
   - In the ticker: record tick interval histogram (min/max/avg over 600 ticks).
   - Every 600th frame log one line: `avg frame ms, avg nativeRender ms, avg ticks/frame, tick period ms`.
   - This immediately distinguishes: (a) render loop blocking on ticker/wait (ticks/frame ≈ 2–3 and nativeRender short), (b) CPU-bound in `nativeRender` (`nativeRender ms ≈ 45`, ticks/frame ≈ 3), (c) GPU/present-bound (CPU work short but `nativeRender` includes swapchain wait — add a `vkQueuePresentKHR` timing hook or GPU timer query if needed).
2. **Fix ticker pacing** (E1): absolute `clock_nanosleep(TIMER_ABSTIME)` with 16,666,667 ns cadence, timestamp sampled after wake immediately before `tick()`; keep ticking at fixed cadence without cumulative drift.
3. **Thread scheduling** (E2 + J2): big-core affinity mask (`0x3ff0` / CPUs 4–13) + raised priority for render thread and ticker; implement `android.os.Process.setThreadPriority(II)` dispatch in `fake_jni.c` so Unity's own 64 calls take effect; log actual `errno` if `setpriority`/`sched_setaffinity` fails so we know device permissions.
4. **Kill synchronous logging on hot paths** (E3, E4, J1, V1, V2): log-level filter checked before formatting (default `WARN`/off); `probe_log` reuses one fd + hoisted `mkdir`, no `OH_LOG_INFO` for suppressed lines; disable watcher thread (E5) and milestone logs unless debug marker present; truncate/limit `vkshim.log`.
5. **Run the `-O2` artifact** (`build/m2-il2cpp/out/arm64-v8a/libil2cpp.so`, §4; metadata unchanged so existing `data.apk` works) and compare steady-state ms.

### P1 — if instrumentation shows the ~45 ms is still inside `nativeRender`

6. **Resolution / fill-rate experiment** (hypothesis, not yet proven): surface is 3120×2080 (from XComponent size; `SystemInfo`/log don't print swapchain extent). Test rendering at 0.5×–0.75× (e.g., 1560×1040 / 1920×1280) via `OH_NativeXComponent` / `OH_NativeWindow` geometry or enable Unity dynamic resolution/`Screen.SetResolution` equivalent; compare steady-state ms. If fps scales ~inversely with pixels → GPU fill-bound and 60 fps requires resolution scaling or quality reduction (separate from CPU optimizations).
7. **IL2CPP further tuning** (B2/B3): only if `nativeRender` CPU time is dominant and `-O2` insufficient. Try `-flto=thin` or targeted `-O3` for generated TUs; test disabling `--enable-array-bounds-check`/`--emit-null-checks` behind a metadata hash change (requires re-staging `data.apk`).
8. **GC tuning** (B4): if per-frame profile shows GC spikes, rebuild `gc.c` with `-DUSE_MUNMAP=0`; keep 3 ms incremental slice; optionally raise heap growth factor via `GC_expand_hp` at init to reduce collection frequency.
9. **fake_jni cleanup** (J3–J7): singleton `FakeRef` cache, hashed intern tables, `getDeviceIds` policy returning empty array, thread-safety mutex.

### P2 — nice-to-have housekeeping

10. `vkshim`: cache resolved `g_real_gipa` without mutex, truncate log per run, gate gipa trace.
11. Keep render loop without sleep (E6); verify `nativeRender` returns true and engine pacing still works after ticker change.

### Verification checklist for M3 integrator
- Rebuild HAP with patched `entry_probe.cpp` / `fake_jni.c` / `vulkan_ohos_shim.c`; push with existing `-O2 libil2cpp.so` (only library changed; `global-metadata.dat` SHA-256 identical).
- Run 60 s on language screen; capture the new 600-frame timing summary line.
- Confirm ticker period ≈ 16.67 ms (p99 < 18 ms), render/ticker `SCHED_OTHER` nice and affinity mask = `0x3ff0`, and `setThreadPriority` calls return success (or report errno).
- Compare steady-state fps before/after each P0 item; only then apply P1 items one at a time.

---

## 4. `-O2` `libil2cpp.so` rebuild results

**Command:** `python -I D:\SilkSong-Neon\scripts\m2_build_il2cpp.py --opt=-O2`
**Log:** `build/m2-il2cpp/build_optO2.log`
**Summary:** `build/m2-il2cpp/build_summary.json`

| Item | Value |
| --- | --- |
| Result | **PASS** (`verify: PASS`, `ok: true`, exit 0) |
| Wall/build time | **331.9 s** (5 min 32 s) script total; **298.0 s** compile (1,578/1,578 rebuilt, 0 failed), **5.1 s** link; wall-clock 332 s |
| `libil2cpp.so` size | **351,991,080 B** (−5,158,816 B / −1.44% vs `-O1`) |
| `-O2` `libil2cpp.so` SHA-256 | `1b798ee517bca722e596eff9b4caf392c8b2aadccb2f4ebaba3038f14dedb424` |
| Previous `-O1` size | 357,149,896 B (SHA-256 `cadd92ae079cc3b92a72dc1c8bbf6743840ad316ffd0ca3750bb0f8e954fd9e5`) |
| `global-metadata.dat` size | 35,908,720 B (unchanged) |
| `global-metadata.dat` SHA-256 | `51f9b0d071b7fb569c9fc20272a9d7898737e588e3cc6aa1e0ae4dde731befeb` |
| Metadata unchanged? | **YES — byte-identical SHA-256 match**; conversion stage was cached (`conversion.json` sig unchanged), so **`data.apk` does not need rebuilding** — only swap `libil2cpp.so` |
| SONAME / NEEDED | `SONAME = [libil2cpp.so]`; `NEEDED = [libbionic_shim.so, libc.so]` (no disallowed deps) |
| `il2cpp_*` exports | **241** dynamic exports; 9/9 required symbols present (`il2cpp_init` etc., no missing) |
| Metadata header | magic `0xfab11baf`, version 31, size 35,908,720 B — PASS |
| PCHs rebuilt | `pch-cpp.pch` 9,680,664 B, `pch-c.pch` 793,248 B |

Notes:
- Changing `--opt` changes `compile_flags_signature()` (flag hash), which causes the
  script to wipe `build/m2-il2cpp/obj/` and recompile all 1,578 TUs (A=967, B=203, C=363,
  C2=1, C3=14, C4=29, X=1) plus rebuild both PCHs, then relink. Conversion
  (`convert_to_cpp`) is cached and does **not** rerun, so `global-metadata.dat` and
  `cpp/` should be byte-identical to the `-O1` run unless staging changed.
- Because the IL2CPP conversion stage is untouched, `data.apk` does **not** need rebuilding
  if the metadata SHA-256 matches the baseline above — only `libil2cpp.so` swaps into the HAP.
