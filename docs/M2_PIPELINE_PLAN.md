# M2 Pipeline Plan — native `libil2cpp.so` + Linux depot on HarmonyOS PC

**Status:** M2 preparation (Worker 7)
**Scope:** design only. This document and `tools/m2_prep/` are the only files
this worker owns. It does not modify `hap/`, `native/`, `scripts/stage_m1a.py`
or `D:\HSL\`.

**Starting point:** M1-A passed on the MateBook Pro S. `dlopen("libunity.so",
RTLD_NOW)` succeeded natively on HarmonyOS PC with the `libbionic_shim.so`
transitive closure. M2 is the next step: produce the real game's
`libil2cpp.so` + `global-metadata.dat` and retarget the Steam Linux depot
(1030303) so the Android engine has data it accepts.

**TL;DR:** compile against the **OpenHarmony NDK** (`--target=aarch64-linux-ohos`,
musl), not the Android bionic sysroot. The premise "Option A needs zero shim"
is false by exactly **three symbols**, two of which `libbionic_shim.so` already
exports and the third of which is a 12-line compatibility TU. The resulting
`libil2cpp.so` links with `--no-undefined` and depends only on
`libbionic_shim.so` + `libc.so`. Keep Option B as a bounded fallback.

---

## 1. What M1-A established, and what M2 adds

| Layer | M1-A | M2 |
| --- | --- | --- |
| `libmain.so` | `dlopen` ok | unchanged |
| `libunity.so` | `dlopen(RTLD_NOW)` ok, 118/118 shim symbols | unchanged |
| `libil2cpp.so` | not built | **new**: IL2CPP C++ → native ARM64 |
| `global-metadata.dat` | not built | **new**: from the depot's assemblies |
| Game data | not staged | **new**: Linux depot, retargeted to Android/Vulkan |
| Input / audio / save | not exercised | first managed code runs |

The engine finds IL2CPP through the module manager: it asks
`ClassLoader.findLibrary("il2cpp")`, gets an absolute path from fake JNI, and
`dlopen`s it (`docs/UNITY_BOOT_AND_VULKAN.md` §4). So the artifact must be a
shared object with `DT_SONAME = libil2cpp.so`, loaded **after** `libunity.so`.

---

## 2. Option A vs Option B

### 2.1 The two options

| | Option A — OHOS NDK / musl | Option B — Android NDK / bionic |
| --- | --- | --- |
| Compiler | DevEco OpenHarmony NDK, LLVM 15.0.4, already installed | Google NDK r27 (not installed) |
| Target | `--target=aarch64-linux-ohos --sysroot=<ohos>/sysroot` | `--target=aarch64-linux-android33 --sysroot=<ndk>/sysroot` |
| libc at link time | musl (OHOS sysroot) | bionic (NDK sysroot) |
| libc at run time | musl (`libc.so`) | musl (`libc.so` — **bionic is not present on OHOS**) |
| libc++ | OHOS `libc++_static` (namespace `__n1`) | NDK `libc++_static` (namespace `__ndk1`) |
| `libbionic_shim.so` | needed for 2 baselib symbols | still needed: the shim supplies bionic surface musl lacks |
| Proven in this project | link of `baselib.a` (this document) | `libunity.so` compile/link path (SilksongAndroid) |

The important asymmetry is the last two rows. Option B does **not** remove the
shim: the shim exists because musl does not export bionic-only symbols such as
`__errno`, `__gnu_strerror_r`, `__sF`, `__system_property_*`. Compiling
`libil2cpp` against bionic headers does not change what the OHOS loader can
resolve at run time. It only changes *which ABI the compiled code was written
for* — and makes that bionic ABI span the entire ~293 MB library instead of a
single 887 KB prebuilt static archive.

### 2.2 `baselib.a` evidence (the decisive measurement)

`baselib.a` is Unity's **prebuilt Android ARM64** static library, shipped at:

```
cache/android-player-6000.0.61f1/Variations/il2cpp/Release/StaticLibs/arm64-v8a/baselib.a
887,846 bytes, ELF64 AArch64 relocatable, 3 objects
```

`llvm-nm -u` (OHOS LLVM 15.0.4) reports **112 distinct undefined names**. The
overwhelming majority are ordinary POSIX (`pthread_*`, `sem_*`, `mmap`,
`socket`, `dlopen`, `malloc`, …) and C++ (`_Znwm`, `_ZdlPv`, `__cxa_guard_*`),
which OHOS provides. The exceptions are:

| Undefined symbol in `baselib.a` | Origin | OHOS provider | Action |
| --- | --- | --- | --- |
| `__errno` | bionic libc function (`int *__errno(void)`) | musl exports `__errno_location`, not `__errno` | **already in `libbionic_shim.so`** (`bionic_shim.c:54`) |
| `__gnu_strerror_r` | bionic GNU `strerror_r` | musl exports only XSI `strerror_r` | **already in `libbionic_shim.so`** (`bionic_shim.c:118`) |
| `_ZNSt6__ndk111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILl1ELl1000000000EEEEE` | Android libc++ ABI namespace **`__ndk1`** | OHOS libc++ uses **`__n1`** (`llvm/include/libcxx-ohos/include/c++/v1/__config_site:13`; confirmed by compiling `std::this_thread::sleep_for`, which emits `_ZNSt4__n1...`) | **new 12-line compat TU** |

The remaining 16 `__aarch64_*` outline atomics (`__aarch64_cas*`,
`__aarch64_ldadd*`, `__aarch64_swp*`, `__aarch64_ldset*`) are supplied by
OHOS compiler-rt, verified in
`llvm/lib/clang/15.0.4/lib/aarch64-linux-ohos/libclang_rt.builtins.a`.
`stderr`, `FILE` I/O, sockets and `dl*` resolve against musl. No `__sF`
reference appears in `baselib.a` at all.

**Link probe (reproduced, Appendix A).** Whole-archive `baselib.a` against the
OHOS sysroot with `-Wl,--no-undefined` fails with exactly those three names.
Adding the existing `libbionic_shim.so` plus a 12-line
`sleep_for` compatibility object:

```
exit=0, size=1,961,744
SONAME   libil2cpp.so
NEEDED   libbionic_shim.so
NEEDED   libc.so
```

No `libm.so`, no `libdl.so`, no `liblog.so`, no `libc++_shared.so`. The
`-nostdlib++ -lc++_static -lc++abi -lunwind` link keeps libc++ static.

**ABI surface.** The only bionic-compiled code crossing into musl is this
small archive. Its libc interaction is through opaque objects it hands to
musl functions. The sizes were read from the prebuilt objects, not assumed:

| Type | OHOS NDK | bionic arm64 | Evidence / risk |
| --- | ---: | ---: | --- |
| `pthread_attr_t` | 56 | 56 | `Baselib_Thread_Create` reserves 144 bytes of frame and places the attr at `sp+16`; the next saved slot is `sp+72`, i.e. exactly 56 bytes. Baselib only calls musl `pthread_attr_init/setstacksize/create`, never touches the fields. Safe. |
| `sem_t` | 32 | **16** | `Baselib_SystemSemaphore_Create` does `malloc(16)` then `sem_init` (disassembly). musl's `sem_init/post/wait/timedwait` use only the first 8 bytes (`__val[0]`, `__val[1]`), so the 16-byte allocation is sufficient **in current musl**. This is the one place to re-check on device; the fallback is a one-instruction patch `malloc(16)` → `malloc(32)` in `baselib.a`, or a `sem_*` shim. |
| `struct stat` | 128 | 128 | arm64 uses the generic 64-bit layout; `fstat`/`stat` fill it in place. Safe. |

`pthread_mutex_t` and `pthread_cond_t` do not appear in `baselib.a`'s
undefined list at all, so their layouts are not a baselib concern.

This is the entire bionic/musl boundary for Option A. It is auditable.
Option B's boundary is the whole IL2CPP runtime — and it hits the **same**
`sem_t` situation, because `baselib.a` is bionic-compiled either way and
`sem_init` still resolves to musl at run time. Option B does not remove this
risk; it multiplies the surface that has it.

### 2.3 Why Option B is the fallback, not the default

Option B's one genuine advantage is compile-time fidelity: Unity's own build
graph targets `aarch64-linux-android`, and 1,500+ translation units are
guaranteed to compile against bionic headers. But:

1. It needs an Android NDK r27 install (~1.5 GB) that is not present.
2. At run time on OHOS, `DT_NEEDED libc.so` still binds to **musl**. Every
   bionic-ABI struct that crosses the boundary — `FILE`, `DIR`, `stat`,
   `pthread_*`, `sem_*`, `sockaddr`, `termios`, `sigaction` — becomes a
   compatibility question across the whole library, not one archive.
3. The shim is still required, so it does not simplify the loader story.

### 2.4 Recommendation and abort rule

**Recommend Option A.** It has a proven link, an enumerated 3-symbol shim
delta, a verified ABI boundary, and uses the already-installed toolchain.

The one thing not yet proven is that Unity's IL2CPP sources **compile**
against OHOS/musl headers. That is a 30-minute spike, not a design decision:

1. Stage the IL2CPP sources (§4.2).
2. Compile six representative TUs against OHOS:
   `libil2cpp/pch/pch-cpp.hpp` consumers (one generated `.cpp`), one generated
   `.c`, `libil2cpp/os/Posix/Thread.cpp`, `libil2cpp/os/Posix/MemoryMappedFile.cpp`,
   `external/bdwgc/extra/gc.c`, and one brotli `.c`.
3. **Stay on A** if the failures are a handful of platform guards or missing
   declarations with obvious fixes.
4. **Switch to B** if more than ~10 TUs fail for systemic platform reasons
   (Android-only headers/APIs pulled in by `-DANDROID`, incompatible libc
   declarations that cannot be scoped). Do not spend a day patching Unity's
   runtime to be portable; B is the intended escape hatch.

Keep `-DANDROID` in the first attempt (baselib headers and bdwgc expect it),
but note that `--target=aarch64-linux-ohos` does **not** define `__ANDROID__`:
`clang -dM -E` on this target shows `__OHOS__`, `__linux__`, `__unix__` and no
`__ANDROID__`, so `il2cpp-config.h` should take its generic Linux/POSIX path.
If a TU under `-DANDROID` includes `<android/log.h>` or `AAssetManager`, scope
the define to the baselib/bdwgc TUs rather than dropping it globally.

---

## 3. The M2 build graph

The pipeline is the proven Android `tools/ondevice-il2cpp/build-il2cpp.sh`
re-hosted on the PC. The phases and their reasons are unchanged; only the
toolchain target and the link line differ.

### 3.0 Work layout

```
D:\SilkSong-Neon\
├── depot\1030303\                  user's Steam Linux depot (not in git)
├── cache\
│   ├── android-player-6000.0.61f1\ already fetched (M0)
│   ├── unity-6000.0.61f1\editor\   new: il2cpp + unityaot-linux (~155 MB)
│   └── inputsystem-1.14.2\         new: package source (~10 MB)
├── work\m2\                        scratch: staged assemblies, cpp, obj, data
└── build\m2\                       outputs: libil2cpp.so, global-metadata.dat, aa\
```

Use a short `work\m2` path: the `--assembly` argument list for ~185 DLLs is
~20 KB, under Windows' 32 KB command-line limit but not by a wide margin.

### 3.1 Stage the assemblies

Copy, first-wins, in this order (mirrors `Il2cppConverter.stageAssemblies`):

1. `unityaot-linux\*.dll` — the class library. **Do not** use the depot's
   `Managed\mscorlib.dll`; that is the Mono BCL and fails inside
   `BuildSharedEnumTypes`.
2. `android-player-...\Variations\il2cpp\Managed\*.dll` — the Android engine
   assemblies.
3. `<depot>\Hollow Knight Silksong_Data\Managed\*.dll` — the game.
4. Rebuilt/added assemblies last, overwriting: `Unity.InputSystem.dll`
   (Android backend, §4.3), `SilksongPatches.dll`, `SilksongIo.dll`.

Expect ~185 assemblies. The class library and the Android engine must win
over the depot's desktop copies of the same names.

### 3.2 IL → C++

`il2cpp.dll` is portable IL. On Windows, delete the Linux private runtime
(`System.Private.CoreLib.dll`, `libcoreclr.so`, the `il2cpp` apphost,
`*.deps.json`) and write `il2cpp.runtimeconfig.json` requesting
`Microsoft.NETCore.App 8.0.0` with `rollForward: latestMajor` — the same
preparation the launcher does on device.

```bat
dotnet work\m2\tools\il2cpp.dll --convert-to-cpp ^
  --assembly=<each staged DLL> ^
  --generatedcppdir=work\m2\cpp ^
  --data-folder=work\m2\data ^
  --dotnetprofile=unityaot-linux ^
  --emit-null-checks --enable-array-bounds-check --static-lib-il2-cpp
```

Expected: ~946 `.cpp` + ~196 `.c`, `data\Managed\Metadata\global-metadata.dat`
(~35.5 MB). The conversion is whole-program and not incremental; it is ~30 s
on a PC.

### 3.3 Native compile (Option A)

Source roots:

```
LIBIL2CPP = cache\unity-6000.0.61f1\editor\Editor\Data\il2cpp\libil2cpp
EXTERNAL  = cache\unity-6000.0.61f1\editor\Editor\Data\il2cpp\external
CPPDIR    = work\m2\cpp
BASELIB   = cache\android-player-6000.0.61f1\...\StaticLibs\arm64-v8a\baselib.a
OHOS      = C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native
```

Flags (Unity's, recovered from its Bee graph, with the target swapped):

```sh
TGT="--target=aarch64-linux-ohos --sysroot=$OHOS/sysroot"

INC="-I$CPPDIR -I$LIBIL2CPP -I$LIBIL2CPP/pch
     -I$EXTERNAL/baselib/Include
     -I$EXTERNAL/baselib/Platforms/Android/Include
     -I$EXTERNAL/bdwgc/include
     -I$LIBIL2CPP/os/ClassLibraryPAL/brotli/include"

DEF="-DANDROID -DHAVE_INTTYPES_H -DNDEBUG -DTARGET_ARM64 -DGC_NOT_DLL
     -DBASELIB_INLINE_NAMESPACE=il2cpp_baselib
     -DIL2CPP_MONO_DEBUGGER_DISABLED -DRUNTIME_IL2CPP
     -DIL2CPP_ENABLE_WRITE_BARRIERS=1 -DIL2CPP_INCREMENTAL_TIME_SLICE=3
     -DIL2CPP_DEFAULT_DATA_DIR_PATH=Data"

CXXFLAGS="-march=armv8-a -O2 -fPIC -fexceptions -fno-rtti -funwind-tables
     -fvisibility=hidden -fomit-frame-pointer -fno-strict-overflow
     -ffunction-sections -fdata-sections -fstack-protector
     -no-canonical-prefixes -Wno-invalid-offsetof -Wno-missing-declarations
     -Wno-unused-value -Wno-unknown-warning-option
     -Wno-pragma-once-outside-header -Wno-tautological-compare
     -Wno-null-conversion -Wno-undef-prefix"
```

Do **not** force `-resource-dir` at the NDK; let clang use its own (the
`arm_neon.h`/brotli trap documented in `build-il2cpp.sh`). Drop
`-D__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__`: it is a bionic-header
workaround and has no meaning against musl.

Phases (a PC should run C2–C4 concurrently with A–C; they are independent):

| Phase | Units | Notes |
| --- | ---: | --- |
| A | ~947 generated `.cpp` | PCH `pch-cpp.hpp`, c++11 |
| B | ~197 generated `.c` | PCH `pch-c.h`, c11 |
| C | ~360 `libil2cpp` `.cpp` | no PCH |
| C2 | 1 | `external/bdwgc/extra/gc.c` **amalgamated** (non-negotiable; per-file builds die at `dlopen` on `maybe_finalize`) |
| C3 | ~14 | zlib with `-DZ_PREFIX` |
| C4 | ~29 | brotli with `-I$LIBIL2CPP` (its headers include `il2cpp-config.h`) |

PC speed levers, in order of value:

1. **Content-hash incremental build** + a flag signature that wipes `obj/`
   when flags change (copy `build-il2cpp.sh`'s manifest logic). A patch change
   rebuilds ~500 generated TUs; an unchanged rerun relinks only.
2. **PCH** for A and B.
3. **One job pool**, `xargs -P <cores>` (Git Bash has `-P`), largest source
   first.
4. `OPT=-O1` for bring-up; `-O2` for the release artifact. `-O2` is what a
   shipped game uses.

Estimated full build on a 16-core PC: **4–6 minutes** (the same work is 16.7
minutes on an 8-core Snapdragon 8 Gen 2). Link: ~10 s.

UnityLinker stripping is deliberately **not** in M2. The proven Android path
does not use it, it changes the assembly set the converter sees, and it is a
rebuild-time optimisation rather than a correctness step. Revisit it after the
first boot; the on-device notes estimate it would cut both compile time and
library size substantially.

### 3.4 Link (proven)

```sh
"$OHOS/llvm/bin/clang++.exe" $TGT -shared -fPIC -fuse-ld=lld -nostdlib++ \
    -Wl,-soname,libil2cpp.so \
    -Wl,-z,max-page-size=4096 \
    -Wl,--no-undefined \
    -o build/m2/libil2cpp.so \
    work/m2/obj/*.o work/m2/compat/ndk1_sleep_for.o "$BASELIB" \
    -L native/shim/out/arm64-v8a -lbionic_shim \
    -lc++_static -lc++abi -lunwind -lm -ldl -lc
```

`--no-undefined` is not optional. It is what turns a short link (a phase that
compiled nothing) into a build failure instead of a `dlopen` crash minutes
later. `-nostdlib++` keeps libc++ static; without it the OHOS driver adds
`DT_NEEDED libc++_shared.so`.

If the link reports `__android_log_*` (an Android-specific TU survived the
`__ANDROID__`-free preprocessor), add `-L native/shim/out/arm64-v8a
-llog_shim` rather than compiling Android logging into the library. The
existing `liblog_shim.so` already bridges those four symbols to HiLog.

The `ndk1_sleep_for.cpp` compat TU is the entire Option A delta:

```cpp
#include <time.h>
#include <errno.h>
extern "C" void ndk1_sleep_for(const void *d)
    __asm__("_ZNSt6__ndk111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILl1ELl1000000000EEEEE");
extern "C" void ndk1_sleep_for(const void *d) {
    long long ns = *reinterpret_cast<const long long *>(d);   // duration<long long,nano>
    struct timespec ts; ts.tv_sec = (time_t)(ns / 1000000000LL);
    ts.tv_nsec = (long)(ns % 1000000000LL);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}
```

### 3.5 Player image and content retarget

The engine is the **Android** `libunity.so`, so the depot must be stamped as
Android even on HarmonyOS PC. The recipe is the Android one, unchanged:

```sh
# every serialized file the engine opens directly
BundleSurgery set-unity-version  <file> 6000.0.61f1
BundleSurgery set-build-version  globalgamemanagers 6000.0.61f1
BundleSurgery set-graphics-apis  globalgamemanagers 21        # Vulkan only
BundleSurgery retarget-tree      <depot>\StreamingAssets\aa\StandaloneLinux64 \
                                 build\m2\aa\StandaloneLinux64
BundleSurgery patch-catalog-path <depot>\aa\catalog.bin build\m2\aa\catalog.bin <content-root>
BundleSurgery redirect-file-replace Assembly-CSharp.dll SilksongIo.dll
```

- Files: `globalgamemanagers`, `globalgamemanagers.assets`, `resources.assets`,
  `sharedassets*.assets`. If the depot carries the internal
  `6000.0.50f1-uum-...` stamp, `set-unity-version` must rewrite it; the string
  is NUL-terminated and shortening it shifts offsets, so it is a
  re-serialization, not a byte patch.
- Keep the directory name `StandaloneLinux64` end to end. The catalog
  references that token; renaming it breaks every bundle location.
- `retarget-tree` is recursive and idempotent. It strips each shader to its
  Vulkan SPIR-V slice and stamps inner files as Android (13). The Linux depot
  is the right source because its shaders already carry Vulkan SPIR-V
  (GPUPlatform 18); the Windows depot carries DXBC.
- Use the **Android player's** `Resources/unity default resources` (3.57 MB),
  not the depot's Linux copy (5.59 MB), or the engine reports
  `File's Build target is: 5`.

### 3.6 Handoff to the M1 host

M2 produces, into `build/m2/`:

```
libil2cpp.so                 SONAME libil2cpp.so, NEEDED libbionic_shim.so + libc.so
global-metadata.dat          ~35.5 MB
aa/                          retargeted Addressables tree (keep StandaloneLinux64 name)
catalog.bin                  repointed catalog
```

The M1 host must place `libil2cpp.so` where fake JNI's `findLibrary("il2cpp")`
returns its absolute path, keep `libbionic_shim.so` in the same native library
directory (it is now a `DT_NEEDED`, so the linker loads it automatically), and
load `libunity.so` **before** `libil2cpp.so`. The HAP packaging itself is owned
by Worker 6/`hap/`; this document does not touch it.

---

## 4. Exact inputs still needed

### 4.1 Steam Linux depot 1030303 — **missing**

The Linux depot is the only one with Vulkan SPIR-V shaders and the Linux
player layout. Windows (1030301) and macOS (1030302) are rejected.

**Steam console:** open `steam://open/console` (or Steam → Console), then:

```
download_depot 1030300 1030303
```

Wait for `Depot download complete`, then note the printed path.

**DepotDownloader (recommended for a scripted copy):**

```bat
DepotDownloader -app 1030300 -depot 1030303 ^
  -username <account> -password <password> ^
  -dir D:\SilkSong-Neon\depot\1030303
```

(2FA prompts interactively; `-remember-password` avoids retyping.)

Expected layout:

```
1030303\
├── Hollow Knight Silksong.x86_64
├── UnityPlayer.so                  ELF64 x86-64
└── Hollow Knight Silksong_Data\
    ├── Managed\Assembly-CSharp.dll
    ├── Plugins\x86_64\libsteam_api.so
    ├── StreamingAssets\aa\catalog.bin
    ├── StreamingAssets\aa\StandaloneLinux64\*.bundle   (~2000)
    ├── globalgamemanagers          header version 6000.0.61f1
    ├── globalgamemanagers.assets
    └── resources.assets
```

**Validate before building:**

```bat
python -I tools\m2_prep\check_depot.py D:\SilkSong-Neon\depot\1030303
```

Exit 0 means the copy is the Linux depot, complete, and stamped `6000.0.61f1`.
The script also rejects a Windows/macOS depot, reports the bundle count, and
parses the version out of the `globalgamemanagers` SerializedFile header
(big-endian header, NUL-terminated string at offset 48 for serialized version
22). `--json` gives a machine-readable report.

### 4.2 Unity 6000.0.61f1 `Editor/Data/il2cpp` + `unityaot-linux` — **missing**

Unity changeset: `74a0adb02c31`. Only ~155 MB of a 4.29 GB archive is wanted.

**Preferred: stream a prefix of the Linux editor tarball.** Unity packs both
trees near the front, so reading 640 MiB is usually enough; the fetch script
doubles the range if a digest check fails.

```sh
DEST=/d/SilkSong-Neon/cache/unity-6000.0.61f1/editor
mkdir -p "$DEST"
curl -fL --retry 5 -r 0-671088639 \
  "https://download.unity3d.com/download_unity/74a0adb02c31/LinuxEditorInstaller/Unity-6000.0.61f1.tar.xz" \
  | /c/Windows/System32/tar.exe -xf - -C "$DEST" \
      'Editor/Data/il2cpp/*' \
      'Editor/Data/MonoBleedingEdge/lib/mono/unityaot-linux/*'
```

Use **`C:\Windows\System32\tar.exe`** (libarchive/bsdtar), not Git Bash's GNU
`tar`: the stream is `.tar.xz` and bsdtar can stop at the requested members.

Verify the three pinned files (`fetch-unity.sh` uses the same digests):

| File under `editor/` | SHA-256 |
| --- | --- |
| `Editor/Data/il2cpp/build/deploy/il2cpp.dll` | `1dce82179954a6edbeb9c71cc20f05f2de3e22690c31078ee7acaa85aad0a1fe` |
| `Editor/Data/il2cpp/libil2cpp/il2cpp-config.h` | `50c73a112814ed24a9c36c067f5f0bc4fc906657bdb4d185335a15be28e2cd6d` |
| `Editor/Data/MonoBleedingEdge/lib/mono/unityaot-linux/mscorlib.dll` | `ac34797a4113d642776394e192cededc7de5b781761de8fac3725a75aa783e9b` |

If a file is missing, double the `-r` end offset (1.25 GiB → 2.5 GiB → whole
archive) and retry.

**Alternative: an existing Unity 6000.0.61f1 install.** Copy exactly:

```
<Unity>\Editor\Data\il2cpp\
<Unity>\Editor\Data\MonoBleedingEdge\lib\mono\unityaot-linux\
```

**Alternative: Windows installer.** `UnitySetup64-6000.0.61f1.exe` from
`.../74a0adb02c31/Windows64EditorInstaller/`; extract with 7-Zip
(`7z x UnitySetup64-6000.0.61f1.exe -o<dir>`), then take the same two folders.
Do not install the editor if 7-Zip can open the archive.

The private CoreCLR in `il2cpp/build/deploy` is Linux-x64 and unused on
Windows; delete it and write the `runtimeconfig.json` described in §3.2.

### 4.3 `com.unity.inputsystem` 1.14.2 source — **missing**

The depot's `Unity.InputSystem.dll` is the desktop build; the Android backend
is compiled out, so the Android engine cannot see a gamepad. Rebuild the
package for Android (same defines the Android port uses: `UNITY_ANDROID;
ENABLE_INPUT_SYSTEM`, no `UNITY_EDITOR`).

```sh
curl -fL -o /tmp/inputsystem.tgz \
  "https://packages.unity.com/com.unity.inputsystem/-/com.unity.inputsystem-1.14.2.tgz"
# expected SHA-256:
# 875008478396009708fdcd333d8b3108097a575652e36e9f3ecde66e0af21f26
mkdir -p cache/inputsystem-1.14.2
tar -xzf /tmp/inputsystem.tgz -C cache/inputsystem-1.14.2 --strip-components=1
```

Compile `InputSystem/**.cs` (excluding nested `.asmdef` trees such as
`Plugins/InputForUI`) into `Unity.InputSystem.dll`, referencing the unityaot
BCL + Android player assemblies + depot assemblies. The device recipe is
`PackageCompiler.compile` in SilksongAndroid; the defines and reference order
are worth copying verbatim.

### 4.4 Already present (no action)

| Input | Location |
| --- | --- |
| Android player module (baselib.a, libunity.so, libmain.so, Android Managed) | `cache\android-player-6000.0.61f1\` |
| DevEco OpenHarmony NDK (clang 15.0.4, sysroot, compiler-rt, libc++ static) | `C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native` |
| `libbionic_shim.so` (`__errno`, `__gnu_strerror_r`) | `native\shim\out\arm64-v8a\` |
| `bundle-surgery` sources | `refs\SilksongAndroid\tools\bundle-surgery\` |
| `silksong-patches` sources + `silksong-io` | `refs\SilksongAndroid\tools\` |
| .NET SDK 8 | host |
| Disk for work + output | ~5 GB (plus the depot) |

### 4.5 Fetch checklist

- [ ] Depot 1030303 downloaded; `check_depot.py` exits 0.
- [ ] `cache/unity-6000.0.61f1/editor/Editor/Data/il2cpp` present; three
      digests match.
- [ ] `cache/unity-6000.0.61f1/editor/Editor/Data/MonoBleedingEdge/lib/mono/unityaot-linux`
      present.
- [ ] `cache/inputsystem-1.14.2/InputSystem` present; digest matches.
- [ ] ~5 GB free on the work drive (the depot lives elsewhere).

---

## 5. Patch triage for HarmonyOS PC

Most patch sources are guarded by `#if UNITY_ANDROID && !UNITY_EDITOR`. Because
the engine is the Android player, that guard is **true** on HarmonyOS PC. The
two exceptions are `InjectionProbe.cs` and `Settings.cs`, which are
platform-independent and belong in every build. The clean way to skip a patch
is to omit its source from the staged set **and** its entry from
`entrypoints.json`; do not rely on the guard.

| Patch | Verdict | Reason |
| --- | --- | --- |
| `InjectionProbe` | **keep** | proves `SilksongPatches.dll` is live; first M2 checkpoint |
| `Settings` | **keep** | host supplies the file through fake JNI's files dir |
| `IntroSkipper` | **keep** | QoL, no platform dependency |
| `ShaderWarmup` | **keep** | cuts first-encounter hitches on PC too |
| `PerfOverlay`, `ProfilerTopMarkers` | keep (optional) | diagnostics |
| `TrapProbe`, `InputProbe` | keep (optional) | off unless asked for |
| `GamepadCommandAlias` | **keep** | PC pads need pause/inventory aliases |
| `TapLatch`, `TriggerClick`, `PadEventOrder` | **keep** | gamepad correctness, portable |
| `ResolutionConfigurator` | **skip initially** | pins landscape / restores a mobile resolution; the PC window manager owns size. Re-add only if the game picks a bad mode |
| `AspectGate` | **skip initially** | foldable/4:3 letterbox fill; a desktop window can be any aspect |
| `AndroidRumble` | **skip** | talks to Android's `Vibrator`; no such service on OHOS PC. Reimplement over OHOS vibrator later if wanted |
| `InventoryTouchInput` | **skip** | touch only |
| `FrameDeadlineHint` | **skip** | Android choreographer/perf hints; no Android JNI on OHOS |
| `dualscreen/*` | **skip entirely** | Android `Presentation`/second display |
| `Unity.InputSystem` rebuild | **required** | depot DLL is desktop-only; see §4.3 |
| `redirect-file-replace` (`SilksongIo`) | **keep** | atomic saves; cheap insurance, and it is what the Android port ships |

**Steam.** There is no Steam stub in `silksong-patches/`. The depot's
`Plugins/x86_64/libsteam_api.so` is a Linux x86-64 binary and cannot load on
HarmonyOS. The Android port boots without it, so the game tolerates its
absence at least until a Steam call is reached; for M2, either rely on that or
ship a stub `libsteam_api.so` exporting the `SteamAPI_*`/`SteamAPI_ISteam*`
entry points the game's `[DllImport]`s name, returning false/0. Build the stub
from the import list in `Assembly-CSharp.dll` (or let the first `DllNotFound`
exception name the entry point) — a spike item, not a blocker for the first
boot.

---

## 6. Risks and mitigations

| Risk | Likelihood | Mitigation |
| --- | --- | --- |
| IL2CPP sources do not compile against OHOS headers | medium | 30-min six-TU spike (§2.4); abort to Option B at >10 systemic failures |
| `-DANDROID` pulls an Android-only header into il2cpp | medium | scope `-DANDROID` to baselib/bdwgc TUs; `__ANDROID__` is already absent under the OHOS target |
| `std::__ndk1` symbol pulled in by baselib | **confirmed** | `ndk1_sleep_for.cpp` (12 lines) |
| baselib `sem_t` is 16 bytes (bionic), OHOS `sem_t` is 32 | medium | musl's `sem_*` touches only the first 8 bytes, so the allocation is enough; verify on device, else patch `malloc(16)` → `malloc(32)` or add a `sem_*` shim. Same risk exists in Option B. |
| baselib `pthread_attr_t` / `struct stat` layout | low | sizes and access patterns verified from the prebuilt object (56 / 128 bytes) |
| `global-metadata.dat` version mismatch | low | generate it with the same `il2cpp.dll`; never mix versions |
| `Unity.InputSystem.dll` version drift | medium | rebuild from exactly 1.14.2; verify the digest |
| Depot carries the internal `6000.0.50f1-uum-...` stamp | medium | `check_depot.py` flags it; `set-unity-version` re-serializes |
| Short link hides a missing TU | low | `-Wl,--no-undefined` plus the "every unit produced an object" check |
| Steam API missing | low | stub or tolerate; not on the boot path |

---

## 7. M2 exit criteria

1. `check_depot.py` exits 0 on the depot.
2. `libil2cpp.so` links with `--no-undefined`; `DT_SONAME` is `libil2cpp.so`;
   `DT_NEEDED` is only `libbionic_shim.so` and `libc.so`.
3. `llvm-nm -D --defined-only libil2cpp.so` shows ~241 `il2cpp_*` exports.
4. On the MateBook Pro S, `dlopen` of `libil2cpp.so` succeeds after
   `libunity.so`, and the log shows no `Failed to load Il2CPP`.
5. `InjectionProbe` logs, proving managed code is running.
6. The game reaches its first scene from the retargeted
   `StandaloneLinux64` content (no `File's Build target is: 24`).
7. A save is written and reloaded through the redirected save path.

---

## Appendix A — reproduce the `baselib.a` probe

```sh
OHOS="/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/native"
BL="/d/SilkSong-Neon/cache/android-player-6000.0.61f1/Variations/il2cpp/Release/StaticLibs/arm64-v8a/baselib.a"

# 1. the undefined surface
"$OHOS/llvm/bin/llvm-nm.exe" -u "$BL" | awk '{print $NF}' \
  | grep -v '\.o:$' | sort -u | wc -l          # 112

# 2. link it against OHOS and watch the gap
"$OHOS/llvm/bin/clang++.exe" --target=aarch64-linux-ohos \
  --sysroot="$OHOS/sysroot" -shared -fPIC -Wl,--no-undefined \
  -o /tmp/bl_raw.so -Wl,--whole-archive "$BL" -Wl,--no-whole-archive \
  -lc++_static -lc++abi -lm -ldl -lc 2>&1 | grep 'undefined symbol'

# 3. with the existing shim + the 12-line compat TU: links clean
"$OHOS/llvm/bin/clang++.exe" --target=aarch64-linux-ohos \
  --sysroot="$OHOS/sysroot" -shared -fPIC -Wl,--no-undefined \
  -Wl,-soname,libil2cpp.so -nostdlib++ \
  -o /tmp/bl_full.so -Wl,--whole-archive "$BL" -Wl,--no-whole-archive \
  /tmp/sleep_compat.o -L /d/SilkSong-Neon/native/shim/out/arm64-v8a \
  -lbionic_shim -lc++_static -lc++abi -lunwind -lm -ldl -lc
"$OHOS/llvm/bin/llvm-readelf.exe" -d /tmp/bl_full.so | grep -E 'NEEDED|SONAME'
```

## Appendix B — `check_depot.py`

```bat
python -I tools\m2_prep\check_depot.py D:\SilkSong-Neon\depot\1030303
python -I tools\m2_prep\check_depot.py D:\SilkSong-Neon\depot\1030303 --json
```

Exit codes: `0` all required checks pass, `1` a required check failed,
`2` bad path. The script is read-only and standard-library only; run it with
`-I` because the depot is untrusted data.
