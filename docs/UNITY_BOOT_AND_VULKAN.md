# Unity 6000.0.61f1 boot protocol and Vulkan surface path

**Scope:** what `libmain.so` and `libunity.so` actually do between `dlopen` and
the first Vulkan frame, and the exact sequence a Java-free HarmonyOS PC host
must reproduce for the M1 probe.

**Binaries analysed**

| File | Size | Path |
| :--- | ---: | :--- |
| `libmain.so` | 6,696 B | `cache/android-player-6000.0.61f1/Variations/il2cpp/Release/Libs/arm64-v8a/libmain.so` |
| `libunity.so` | 26,926,696 B | same directory |

Built by Unity `6000.0.61f1_74a0adb02c31` with LLD 18.0.3 (Android r27c
toolchain). Both are stripped AArch64 shared objects with `BIND_NOW`.

**Deliverables**

- `native/host/fake_jni.{h,c}` — Java-free `JavaVM` + full `JNIEnv` table.
- `native/host/vulkan_ohos_shim.c` — `vkCreateAndroidSurfaceKHR` →
  `vkCreateSurfaceOHOS` interposer.
- This document.

**TL;DR**

1. `libmain.so` is optional for us. It only registers `NativeLoader.load`,
   which `dlopen`s `libunity.so` and then `libil2cpp.so` from one directory.
2. `libunity.so` exports `JNI_OnLoad`/`JNI_OnUnload` and registers **12
   classes / 63 native methods** (full tables in Appendix B). It returns
   `JNI_VERSION_1_6` (`0x00010006`).
3. It does **not** look for `libil2cpp.so` on disk by name. It asks Java:
   `UnityPlayer.class.getClassLoader()` → `ClassLoader.findLibrary("il2cpp")`
   → `dlopen(<returned path>)`. Our fake JNI must answer `findLibrary`.
4. Vulkan is **not** in `DT_NEEDED`. `libunity.so` does
   `dlopen("libvulkan.so", RTLD_NOW)`, resolves `vkGetInstanceProcAddr`
   (with a writable override slot at `libunity+0x1a6a880` checked *first*),
   then resolves `vkCreateAndroidSurfaceKHR` through it.
5. Surface creation passes a `VkAndroidSurfaceCreateInfoKHR` with
   `sType=1000008000`, flags `0`, and the `ANativeWindow*` at offset 24.
   The shim turns that into `VkSurfaceCreateInfoOHOS{sType=…, window=
   OHNativeWindow*}` and calls the driver's `vkCreateSurfaceOHOS`.

---

## 1. Environment used

| Tool | Path |
| :--- | :--- |
| `clang` / `ld.lld` | `C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native\llvm\bin` |
| sysroot | `…\native\sysroot` (`aarch64-linux-ohos`, musl) |
| Vulkan headers | `sysroot/usr/include/vulkan/{vulkan.h,vulkan_ohos.h}` — **`VK_OHOS_surface` is present** |
| Native window header | `sysroot/usr/include/native_window/external_window.h` |
| `jni.h` | **absent** — `fake_jni.h` is self-contained |

Compile/link check (both sources, zero warnings):

```sh
clang --target=aarch64-linux-ohos --sysroot=<ndk>/sysroot -D__MUSL__ \
      -std=c11 -Wall -Wextra -Werror -O2 -fPIC \
      -shared -Wl,--no-undefined fake_jni.c -o libfake_jni.so
clang ... -shared -Wl,--no-undefined vulkan_ohos_shim.c -ldl -lpthread \
      -o libvulkan.so
```

---

## 2. Layer 1 — `libmain.so`

Small loader, 0xB7 bytes of `.dynstr`, imports only
`dlopen/dlsym/dlclose/dlerror/malloc/free/memcpy/snprintf/__stack_chk_fail`.
`DT_NEEDED`: `liblog.so libm.so libdl.so libc.so`.

### 2.1 Exports

```text
T JNI_OnLoad          @ 0x4a80
```

### 2.2 `JNI_OnLoad` (0x4a80)

```c
jint JNI_OnLoad(JavaVM* vm) {
    vm->AttachCurrentThread(&env, NULL);               // [vm]+32
    c   = env->FindClass("com/unity3d/player/NativeLoader");
    static const JNINativeMethod m[2] = {
        { "load",   "(Ljava/lang/String;)Z", load_impl   /* 0x4b0c */ },
        { "unload", "()Z",                   unload_impl /* 0x4be8 */ },
    };
    if (env->RegisterNatives(c, m, 2) < 0)              // [env]+1720
        env->FatalError("Unable to load library: %s [%s]");  // [env]+144
    return JNI_VERSION_1_6;                             // 0x00010006
}
```

`NativeLoader.load(String dir)` (0x4b0c → helper 0x4ce4):

```c
// helper(env, dir, soname, &handle):
snprintf(buf, 2047, "%s/%s", dir, soname);
h = dlopen(buf, RTLD_LAZY /* 1 */);
if (!h) h = dlopen(soname, RTLD_LAZY);          // bare-name fallback
fn = dlsym(h, "JNI_OnLoad");
if (fn && fn(vm) >= 0x00010007) FatalError("Unsupported VM version");
*handle = h;
```

`load` calls it **twice, in this order**:

1. `("libunity.so",  &g_unity_handle)` — then calls its `JNI_OnLoad`.
2. `("libil2cpp.so", &g_il2cpp_handle)` — `libil2cpp.so` has no
   `JNI_OnLoad`, so only the handle is kept.

Both loads are `RTLD_LAZY` and **local** scope (no `RTLD_GLOBAL`), so this is
not how `libunity.so` resolves `il2cpp_*` symbols — see §4.

`unload()` (0x4be8) calls `JNI_OnUnload` on the stored `libunity` handle and
`dlclose`s both handles.

**Implication for us:** `libmain.so` does not need to be shipped. Our host can
`dlopen` the staged `libunity.so` itself (`RTLD_NOW | RTLD_GLOBAL` is safe)
and call `JNI_OnLoad` directly; the engine then opens `libil2cpp.so` itself
through `findLibrary("il2cpp")`, preserving the same load order.

---

## 3. Layer 2 — `libunity.so`

### 3.1 ELF facts

| Item | Value |
| :--- | :--- |
| `.text` | `0x67bb30`, size `0x12a7af8` |
| `.rodata` | `0x13d100`, size `0x210d5c` |
| `.data.rel.ro` | `0x1929b20`, size `0x6a458` |
| `.data` | `0x199d270`, size `0x1c0c8` |
| `.init_array` | **459 entries** — every one runs on `dlopen` |
| Defined dynamic symbols | 520 (FreeType, `JNI_OnLoad/Unload`, `UnityInitialize`, `UnitySendMessage`, `UnityShutdown`, `UNITY_TT_*`, `UnitySwappy_*`) |
| Undefined dynamic symbols | 428 (310 satisfied by OHOS, 118 need shims — see `SYMBOL_GAP_REPORT.md`) |

`DT_NEEDED`:

```text
libandroid.so liblog.so libz.so libEGL.so libmediandk.so libm.so libdl.so libc.so
```

Note what is **absent**: `libvulkan.so`, `libil2cpp.so`, `libGLESv2.so`,
`libOpenSLES.so`, `libaaudio.so`. All are `dlopen`ed at runtime.

### 3.2 `JNI_OnLoad` (0xa5a1f0)

```c
jint JNI_OnLoad(JavaVM* vm) {
    vm->AttachCurrentThread(&env, NULL);                // [vm]+32
    /* three direct RegisterNatives calls: */
    register(env, "com/unity3d/player/UnityPlayer",                  table_0x19a2be8,  9);
    register(env, "com/unity3d/player/UnityPlayerForActivityOrService", table_0x19a2cc0, 20);
    register(env, "com/unity3d/player/UnityPlayerForGameActivity",   table_0x19a2ea0,  2);
    /* then nine init routines register the remaining classes: */
    init(0xa2ea0c); init(0xa500a4); init(0xa33a24); init(0xa55b60);
    init(0xb69e30); init(0xa33138); init(0xa31ad4); init(0xa657b8);
    init(0xa52ac4);
    return JNI_VERSION_1_6;                              // 0x00010006
}
```

The three `RegisterNatives` calls are at `0xa5a358` (count 9), `0xa5a448`
(count 20), `0xa5a534` (count 2). Each one is preceded by
`FindClass(<name>)` (`[env]+48`) and followed by `FatalError` (`[env]+144`)
on failure — so a fake `RegisterNatives` **must return `JNI_OK` (0)**, or
`JNI_OnLoad` aborts the process.

The complete set recovered from `.data` (JNINativeMethod =
`{char* name, char* signature, void* fn}`) is in **Appendix B**.

### 3.3 How the engine re-acquires `JNIEnv`

`JNI_OnLoad` does not rely on the env passed around; it hands the `JavaVM` to
an internal setter at `0xa5a224` (`0x1841ff8`), which stores it at
**`libunity+0x1a78818`**. Every later JNI helper (e.g. `0x1842284`) then does:

```c
vm = *(JavaVM**)(libunity + 0x1a78818);
if (vm && vm->GetEnv(&env, JNI_VERSION_1_6) == JNI_OK) return env;  // [vm]+48
if (vm) vm->AttachCurrentThread(&env, &args);                       // [vm]+32
```

So the fake runtime only has to implement `GetEnv` and
`AttachCurrentThread` (both return the shared fake env) and Unity will find it
from any thread. `fake_jni.c` does exactly this; no host-side priming is
needed.

### 3.4 `JNI_OnUnload` (0xa5a578)

Attaches the thread, then tears down the same subsystems in reverse and calls
`JNI_OnUnload`-style cleanup. Not needed for M1; call it only after
`nativeDone()` returns.

---

## 4. How the engine finds IL2CPP (no `dlopen("libil2cpp.so")`!)

This is the single most important discovery for a Java-free host. The string
`libil2cpp.so` is **not** in `libunity.so`'s `.rodata`. Instead:

1. `initJni(Context, int)` (registered fn `0xa59040`, body `0xa58b54`):
   - `NewGlobalRef(<UnityPlayer jclass>)`
   - `GetObjectClass(jclass)` → `java.lang.Class`
   - `Class.getClassLoader()` → the app's `PathClassLoader` (global ref)
   - `Class.forName(name, true, loader)` for the helper classes, cached as
     global refs / method IDs
2. The module manager (`0x9bfa90`) opens a module named **`"il2cpp"`**
   (string at `0x19574e`). Lookup path:
   - module registry hit (`0x94cf7c`), otherwise
   - generic dynamic-library open (`0xaddc00`) → `dlopen("il2cpp", …)`.
   - If that fails: `Failed to load Il2CPP.` (`0xa56bf4`).
3. The path handed to that call comes from Java:
   `ClassLoader.findLibrary("il2cpp")` (cached method ID at
   `libunity+0x1a37998`, classloader global at `+0x1a37990`).

On Android the shell's `GameActivity.java` documents the same thing: the
engine asks `getClassLoader().findLibrary("il2cpp")` and `dlopen`s the
result; the shell extends `DexPathList.nativeLibraryPathElements` so the
lookup returns the staged `libil2cpp.so`.

**Our answer:** fake JNI always returns the absolute path of the staged
`libil2cpp.so` from `findLibrary("il2cpp")`. `dlopen(absolute_path)` then
succeeds and `il2cpp_*` symbols are resolved on that handle by the module
manager (`0x94d1a4`).

Load order matters: `NativeLoader` opens `libunity.so` **first**, then
`libil2cpp.so` — do not preload il2cpp ahead of unity, or its references to
engine symbols cannot resolve. Loading `libunity.so` with `RTLD_GLOBAL` is
harmless and helps generated il2cpp code that references engine symbols; the
module manager also has a `dlopen(NULL, RTLD_LAZY)` lookup path
(`0x1473da4`) for global-scope symbols.

### 4.1 Java callbacks seen in the binary

| Java API | Where | Answered by `fake_jni.c` |
| :--- | :--- | :--- |
| `Class.getClassLoader()` | `0xa58c50` | fake ClassLoader singleton |
| `ClassLoader.findLibrary(String)` | `0x183f004` | configured staged path |
| `Class.forName(String,boolean,ClassLoader)` | `0xa58cb4` | interned class token |
| `Context.getPackageCodePath()` | `0x18240cc` | `data_apk_path` |
| `Context.getApplicationInfo()` | `0x182392c` | fake `ApplicationInfo` |
| `ApplicationInfo.nativeLibraryDir` | field | `native_library_dir` |
| `Context.getAssets()` | `0x1823a00` | fake `AssetManager` (M2: implement) |
| `Context.getFilesDir()/getCacheDir()` | `0x1823e4c` | fake `File` |
| `Context.getExternalFilesDir()` | `0x1823d74` | fake `File` |
| `Context.getObbDir()/getObbDirs()` | `0x1823ff4` | fake `File` / NULL |
| `Context.getPackageName()` | `0x1824278` | configured string |

Further Java calls will appear only on device; the fake table logs every one,
so the M1 log is the specification for what to implement next.

---

## 5. The Vulkan path in detail

### 5.1 `dlopen` map (all strings verified in `.rodata`)

| Target | String vaddr | Call site | Flags |
| :--- | ---: | ---: | :--- |
| `libvulkan.so` | `0x16f8a9` | `0x1105f00` | `2` = `RTLD_NOW` |
| `libGLESv2.so` | `0x20fff0` | `0x10c23d0` | `2` = `RTLD_NOW` |
| `libOpenSLES.so` | `0x25655e` | `0x18c1af0`, `0x18c3274` | via wrapper `0x18c1340` (LAZY) |
| `libaaudio.so` | `0x18f86d` | `0x18c4530` | via wrapper `0x18c1340` |
| `"il2cpp"` (module) | `0x19574e` | `0xa56be4` → `0x9bfa90` | module manager |
| generic path | caller string | `0xaddc00` | `RTLD_LAZY`/`NOW` per caller |
| `NULL` (global scope) | — | `0x1473da4` | `RTLD_LAZY` |

### 5.2 `vkGetInstanceProcAddr` resolution (0x1105f0c–0x1105fc4)

```c
// Two writable override slots are checked BEFORE dlsym:
//   libunity+0x1a6a880  (checked first,  loaded at 0x1105f10)
//   libunity+0x1a6a280  (checked second, loaded at 0x1105f3c)
PFN_vkGetInstanceProcAddr gipa = *(void**)(libunity_base + 0x1a6a880);
if (!gipa) gipa = *(void**)(libunity_base + 0x1a6a280);
if (!gipa) gipa = dlsym(vulkan_handle, "vkGetInstanceProcAddr");   // 0x1105f68
```

The override slot is the cleanest injection point on HarmonyOS: write our
shim's `vkGetInstanceProcAddr` into `libunity_base + 0x1a6a880` right after
`dlopen`, before any engine init. Then Unity calls **our** resolver with
`instance == NULL`, caches the result and uses it for every Vulkan entry
point. No linker-search-order games required.

### 5.3 Function-table resolution and the Android surface hook

The renderer then resolves ~40 entry points by name through `gipa`, storing
them in a struct at `libunity+0x1a6a000` (e.g. `vkCreateAndroidSurfaceKHR`
at `+1888`, `vkDestroySurfaceKHR` at `+1744`,
`vkGetPhysicalDeviceSurfaceSupportKHR` at `+1760`).
`vkCreateAndroidSurfaceKHR` is resolved at `0x1106f48`; if `gipa` returns
NULL, it falls back to `dlsym(vulkan_handle, "vkCreateAndroidSurfaceKHR")`
at `0x1106f9c`.

Actual surface creation happens at **`0x1111eb4`**:

```c
ANativeWindow_setBuffersGeometry(window, width, height, WINDOW_FORMAT_RGBA_8888);
VkAndroidSurfaceCreateInfoKHR info = {0};
info.sType  = 1000008000;   // VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR
info.pNext  = NULL;
info.flags  = 0;
info.window = window;       // offset 24 in the struct
vkCreateAndroidSurfaceKHR(instance, &info, NULL, &surface);   // table[+1888]
```

`window` came from `ANativeWindow_fromSurface(env, java_surface)` at
**`0xa55d94`**, inside the real implementation of
`nativeRecreateGfxState` (`0xa5930c` → `0xa55d7c`). The flow is therefore:

```text
nativeRecreateGfxState(displayId, Surface)
  └─ ANativeWindow_fromSurface(env, Surface)        [libandroid shim]
       └─ render system stores the window
            └─ Vulkan device init / swapchain recreation
                 └─ vkCreateAndroidSurfaceKHR(instance, {window}, …)
                      └─ vkCreateSurfaceOHOS(instance, {OHNativeWindow}, …)
```

The engine calls `ANativeWindow_release` right after handing the window to
the render system (`0xa55db8`), so the libandroid shim must keep the window
alive (refcount or no-op) — `native/shim/android_shim.c` currently returns
NULL from `ANativeWindow_fromSurface`, which must be changed for M1.

### 5.4 The shim

`native/host/vulkan_ohos_shim.c`:

- `vkGetInstanceProcAddr` forwards everything to the real
  `/system/lib64/libvulkan.so` (falls back to `/vendor/lib64`, then
  `libvulkan.so.1`), except `vkCreateAndroidSurfaceKHR`,
  `vkCreateSurfaceOHOS`, `vkCreateInstance`, `vkGetInstanceProcAddr`.
- `vkCreateAndroidSurfaceKHR` builds
  `VkSurfaceCreateInfoOHOS{sType=VK_STRUCTURE_TYPE_SURFACE_CREATE_INFO_OHOS,
  pNext=NULL, flags=0, window=(OHNativeWindow*)android_window}` and calls
  the driver's `vkCreateSurfaceOHOS`.
- `vkCreateInstance` rewrites the requested extension list:
  `VK_KHR_android_surface` → `VK_OHOS_surface` (in place), or appends
  `VK_OHOS_surface` when neither is present. Without this, the driver will
  reject `vkCreateSurfaceOHOS` because the extension was never enabled.
- Self-recursion guard: `dladdr()` is used to reject a "real" library whose
  `vkGetInstanceProcAddr` is our own (i.e. when the shim itself is installed
  as `libvulkan.so`).

---

## 6. M1 boot sequence for a Java-free host

`native/host/fake_jni.c` implements steps 1–3; the HAP's native entry
implements 0, 2, and 4–8.

```c
/* 0. Compatibility libraries must be installable under the DT_NEEDED names
 *    (libandroid.so -> libandroid_shim.so, etc.; see native/shim/README.md).
 *    The bionic shim has no DT_NEEDED name, so load it global first. */
dlopen("libbionic_shim.so", RTLD_NOW | RTLD_GLOBAL);   // __errno/__sF/...

/* 1. Fake Java runtime. */
FakeJniConfig cfg = {
    .il2cpp_path        = "<stage>/libil2cpp.so",
    .data_apk_path      = "<stage>/data.apk",
    .native_library_dir = "<stage>",
    .source_dir         = "<stage>/data.apk",
    .files_dir          = "<app files>",
    .cache_dir          = "<app cache>",
    .external_files_dir = "<app external files>",
    .obb_dir            = "<app obb>",
    .package_name       = "dev.silksong.neon",
    .logger             = my_hilog_logger,
};
JavaVM vm; JNIEnv env;
FakeJniContext* jni = fake_jni_create(&cfg, &vm, &env);

/* 2. Engine first. 459 static initialisers run here. RTLD_GLOBAL is
 *    optional but harmless; il2cpp is loaded afterwards (see §4). */
void* unity = dlopen("<stage>/libunity.so", RTLD_NOW | RTLD_GLOBAL);

/* 2a. OPTIONAL, recommended: point Unity's Vulkan resolver at our shim
 *     (dlsym it from the shim library first, or link the shim in). */
*(void**)((char*)unity + 0x1a6a880) = (void*)shim_vkGetInstanceProcAddr;

/* 3. JNI_OnLoad -> 12 x RegisterNatives, returns 0x00010006. */
jint (*JNI_OnLoad)(JavaVM*) = dlsym(unity, "JNI_OnLoad");
jint ver = JNI_OnLoad(vm);                  // expect 0x10006

/* 4. initJni(Context, flags), registered on UnityPlayer.
 *    Call the pointer logged by RegisterNatives ("initJni",
 *    "(Landroid/content/Context;I)V") with the fake class + context. */
void (*initJni)(JNIEnv, jobject, jobject, jint) = <fn from RegisterNatives log>;
initJni(env, unity_player_class, fake_activity, 0);
/* This is where findLibrary("il2cpp") is answered and the module is opened.
 * Expect the fake-JNI log to show forName(...) and findLibrary("il2cpp"). */

/* 5. Surface: create the OHNativeWindow from the ArkUI XComponent, hand it
 *    to the fake runtime, then tell the engine. */
fake_jni_set_surface(fake_surface, ohnativewindow);
nativeRecreateGfxState(0 /*displayId*/, fake_surface);

/* 6. Lifecycle. */
nativeFocusChanged(true);
nativeResume();

/* 7. Frame pump.  Unity's Java player normally posts nativeRender() from the
 *    UI thread; the host is that thread now. Render returns a bool. */
while (running && nativeRender()) { /* pace via AChoreographer/OH_NativeVSync */ }

/* 8. Teardown. */
nativePause();
nativeDone();
JNI_OnUnload(vm);
```

Function pointers for steps 4–7 are exactly the `fnPt` values logged by
`jni_RegisterNatives`; the important ones are:

| Method | Address |
| :--- | ---: |
| `initJni(Landroid/content/Context;I)V` | `0xa59040` |
| `nativeRecreateGfxState(ILandroid/view/Surface;)V` | `0xa5930c` |
| `nativeFocusChanged(Z)V` | `0xa592a8` |
| `nativeResume()V` | `0xa591f8` |
| `nativeRender()Z` | `0xa595e0` |
| `nativePause()Z` | `0xa59194` |
| `nativeDone()Z` | `0xa590b4` |

`nativeRecreateGfxState`, `nativeResume`, `nativeRender`, `nativePause` and
`nativeDone` are thin wrappers: they take the engine lock, `setjmp` a guard
frame, then dispatch into the engine. The engine's own main/worker threads
are created natively during `initJni`, so the host loop only needs to drive
`nativeRender()` and surface events.

### 6.1 Data, not assets

Unity does not use `AAssetManager` symbols (they are absent from the import
list). It asks Java for `getPackageCodePath()` and then reads
`jar:file://<path>!/assets/bin/Data` itself. Pointing
`getPackageCodePath()` at the staged `data.apk` is therefore enough for the
engine to find its data — the same trick the Android shell uses with
`mAppDir`/`base.apk`.

---

## 7. Packaging and interposition

### 7.1 Getting the shim used, two options

**A. Pointer injection (recommended for M1).** After `dlopen("libunity.so")`,
write `vkGetInstanceProcAddr` of the shim into `libunity_base + 0x1a6a880`.
`.bss` is zero-initialised and writable, and Unity checks the slot before
`dlsym`. This does not depend on linker search order.

**B. Name interposition.** Install the shim binary in the HAP as
`libvulkan.so`, i.e. in the app's native library directory, which the app's
linker namespace searches before `/system/lib64`. Build it with a distinct
SONAME so the loader does not deduplicate it against the system library:

```sh
clang ... -shared -fPIC vulkan_ohos_shim.c -o libs/arm64-v8a/libvulkan.so \
      -Wl,-soname,libvulkan_shim.so -ldl -lpthread
```

The shim then `dlopen`s `/system/lib64/libvulkan.so` by absolute path and
`dladdr`-checks that it is not itself (it will be, if the absolute path is
not available and the bare name is resolved back to the shim).

### 7.2 Other libraries

| Unity asks for | Provide |
| :--- | :--- |
| `libandroid.so` | `native/shim/libandroid_shim.so` (change `ANativeWindow_fromSurface` to call `silksong_anative_window_from_surface`, exported by `libfake_jni.so`) |
| `liblog.so` | `native/shim/liblog_shim.so` |
| `libmediandk.so` | `native/shim/libmediandk_shim.so` (all stubs — video decode unavailable in M1) |
| `libEGL.so`, `libz.so`, `libc.so`, `libm.so`, `libdl.so` | OHOS system libraries |
| bionic-only symbols | `native/shim/libbionic_shim.so`, global scope |
| `libvulkan.so` | this shim, as in §7.1 |

`libil2cpp.so` and `data.apk` are **not** part of the HAP at M1; they are
staged by the host (same model as the Android shell). The only hard
requirement is that `fake_jni`'s configured `il2cpp_path` is an absolute
path the process may `dlopen`.

---

## 8. Expected log checkpoints

`fake_jni` logs to the supplied `FakeJniLogFn` (wire it to
`__android_log_print`) and falls back to `stderr`. A successful M1 boot
should show, in order:

```text
[fake_jni] fake JNI runtime ready (JNI 1.6)
[fake_jni] RegisterNatives(com/unity3d/player/UnityPlayer, 9 methods)
[fake_jni]   [ 0] initJni          (Landroid/content/Context;I)V      fn=0x...
...
[fake_jni] RegisterNatives(org/fmod/FMODAudioDevice, 3 methods)
[vulkan_ohos_shim] real Vulkan driver: /system/lib64/libvulkan.so
[vulkan_ohos_shim] vkCreateInstance: VK_KHR_android_surface -> VK_OHOS_surface
[fake_jni] GetMethodID(java/lang/Class#getClassLoader ()Ljava/lang/ClassLoader;)
[fake_jni] GetObjectClass(...) ...
[fake_jni] Class.forName("com/unity3d/player/...", init, loader) -> fake class
[fake_jni] ClassLoader.findLibrary("il2cpp") -> "<stage>/libil2cpp.so"
[vulkan_ohos_shim] vkCreateInstance -> 0 (extensions=N)
[vulkan_ohos_shim] vkCreateAndroidSurfaceKHR(instance=..., ANativeWindow=..., ...)
[vulkan_ohos_shim] vkCreateSurfaceOHOS -> 0 (surface=...)
```

Failure signatures:

| Log | Meaning |
| :--- | :--- |
| `Failed to load Il2CPP.` (engine log) | `findLibrary("il2cpp")` returned NULL or the path did not `dlopen` |
| `Unsupported VM version` | only if `libmain`'s `NativeLoader` is used and `JNI_OnLoad` returns ≥ `0x10007` |
| `no real libvulkan.so found` | `/system/lib64/libvulkan.so` not reachable from the app namespace |
| `vkCreateSurfaceOHOS -> -3` (`VK_ERROR_EXTENSION_NOT_PRESENT`) | extension rewrite did not reach `vkCreateInstance` |
| `UNIMPLEMENTED JNI slot` | a Java callback not yet modelled; add a policy case |

---

## 9. Open risks / follow-ups

1. **`VK_OHOS_surface` on PC.** The OHOS headers define it; we must verify
   the PC driver exposes it at runtime. Probe:
   `vkEnumerateInstanceExtensionProperties(NULL, …)` on the target.
2. **Vulkan is chosen at build time.** If the Silksong Android build lists
   GLES first, Unity will never touch the Vulkan path. The presence of the
   Vulkan renderer and `vkCreateAndroidSurfaceKHR` suggests Vulkan is
   compiled in; confirm with the player settings (or `-force-vulkan`).
3. **`AssetManager` and media.** `fake_jni` returns a fake AssetManager
   object; `open/list` are unimplemented and will log. The native engine may
   read the data zip through it. M2 work: implement over the staged zip, or
   redirect `getPackageCodePath()` and see whether the engine reads the zip
   directly (the Android shell suggests it does).
4. **Java `Surface` lifetime.** `ANativeWindow_fromSurface` is called per
   surface recreation; the libandroid shim must not return NULL and must keep
   the window alive across the engine's `ANativeWindow_acquire/release`.
5. **`mUnityPlayer` field lookup.** `PlayerActivity.java` says the engine
   looks up a field by that name on the activity. That string does **not**
   appear in `libunity.so` (nor in `libmain.so`), and `initJni` is static, so
   M1 does not depend on it. If a later probe reveals a
   `GetFieldID(activity, "mUnityPlayer", …)`, fake JNI already logs it.
6. **Threading.** The fake runtime is single-threaded by construction.
   `AttachCurrentThread` is safe to call from any thread; handle/string
   allocation is not. Add a mutex when the engine starts calling Java from
   its worker threads.

---

## Appendix A — reproduction commands

```sh
NDK="C:/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/native"
LIB="$NDK/../.../libunity.so"

# exports / imports
"$NDK/llvm/bin/llvm-nm.exe" -D --defined-only "$LIB"
"$NDK/llvm/bin/llvm-nm.exe" -D -u "$LIB"

# JNI_OnLoad
"$NDK/llvm/bin/llvm-objdump.exe" -d --no-show-raw-insn \
    --start-address=0xa5a1f0 --stop-address=0xa5a5b0 "$LIB"

# surface creation
"$NDK/llvm/bin/llvm-objdump.exe" -d --no-show-raw-insn \
    --start-address=0x1111e70 --stop-address=0x1111f40 "$LIB"

# JNINativeMethod tables: scan .data for {rodata ptr, rodata ptr, text ptr}
# triples (24-byte stride, R_AARCH64_RELATIVE relocations). The scanner used
# for this report is a small self-contained Python ELF/RELA parser.
```

## Appendix B — complete `RegisterNatives` tables

Recovered from `.data` (JNINativeMethod arrays) and the three registrations in
`JNI_OnLoad`. `fn` addresses are file-relative.

### `com/unity3d/player/UnityPlayer` — 9 @ `0x19a2be8`

| name | signature | fn |
| :--- | :--- | ---: |
| `initJni` | `(Landroid/content/Context;I)V` | `0xa59040` |
| `nativeApplicationUnload` | `()V` | `0xa59258` |
| `nativeInjectEvent` | `(Landroid/view/InputEvent;)Z` | `0xa59640` |
| `nativeUnitySendMessage` | `(Ljava/lang/String;Ljava/lang/String;[B)V` | `0xa59c48` |
| `nativeIsAutorotationOn` | `()Z` | `0xa59e14` |
| `nativeMuteMasterAudio` | `(Z)V` | `0xa59e74` |
| `nativeSetLaunchURL` | `(Ljava/lang/String;)V` | `0xa59ed8` |
| `permissionResponseToNative` | `(JZ)V` | `0xa5a010` |
| `nativeHidePreservedContent` | `()V` | `0xa5a094` |

### `com/unity3d/player/UnityPlayerForActivityOrService` — 20 @ `0x19a2cc0`

| name | signature | fn |
| :--- | :--- | ---: |
| `nativeConfigurationChanged` | `(Landroid/content/res/Configuration;)V` | `0xa59550` |
| `nativeRender` | `()Z` | `0xa595e0` |
| `nativePause` | `()Z` | `0xa59194` |
| `nativeResume` | `()V` | `0xa591f8` |
| `nativeDone` | `()Z` | `0xa590b4` |
| `nativeMemoryUsageChanged` | `(I)V` | `0xa59140` |
| `nativeFocusChanged` | `(Z)V` | `0xa592a8` |
| `nativeOrientationChanged` | `(II)V` | `0xa5a0e4` |
| `nativeRecreateGfxState` | `(ILandroid/view/Surface;)V` | `0xa5930c` |
| `nativeSendSurfaceChangedEvent` | `()V` | `0xa59374` |
| `nativeOnApplyWindowInsets` | `(Landroid/view/WindowInsets;)V` | `0xa593c8` |
| `nativeReportKeyboardConfigChanged` | `()V` | `0xa59ba8` |
| `nativeSetInputArea` | `(IIII)V` | `0xa598f8` |
| `nativeSetKeyboardIsVisible` | `(Z)V` | `0xa59980` |
| `nativeSetInputString` | `(Ljava/lang/String;)V` | `0xa599e0` |
| `nativeSetInputSelection` | `(II)V` | `0xa59a88` |
| `nativeSoftInputClosed` | `()V` | `0xa59bf0` |
| `nativeSoftInputCanceled` | `()V` | `0xa59af8` |
| `nativeSoftInputLostFocus` | `()V` | `0xa59b50` |
| `nativeGetNoWindowMode` | `()Z` | `0xa5a198` |

### `com/unity3d/player/UnityPlayerForGameActivity` — 2 @ `0x19a2ea0`

| name | signature | fn |
| :--- | :--- | ---: |
| `nativeOrientationChanged` | `(II)V` | `0xa5a0e4` |
| `nativeUnityPlayerSetRunning` | `(Z)V` | `0xa5a144` |

### `com/unity3d/player/AudioVolumeHandler` — 1 @ `0x19a2bd0`

| `onAudioVolumeChanged` | `(I)V` | `0xa55af0` |
| :--- | :--- | ---: |

### `com/unity3d/player/GoogleARCoreApi` — 3 @ `0x19a2930`

| `initializeARCore` | `(Landroid/app/Activity;)V` | `0xa30edc` |
| `pauseARCore` | `()V` | `0xa30f40` |
| `resumeARCore` | `()V` | `0xa30f94` |

### `com/unity3d/player/OrientationLockListener` — 1 @ `0x19a2980`

| `nativeUpdateOrientationLockState` | `(I)V` | `0xa31a70` |
| :--- | :--- | ---: |

### `com/unity3d/player/HFPStatus` — 3 @ `0x19a29b0`

| `nativeStatusQueryResult` | `(Ljava/lang/String;II)V` | `0xa32f9c` |
| `initHFPStatusJni` | `()V` | `0xa339d4` |
| `deinitHFPStatusJni` | `()V` | `0xa33a20` |

### `com/unity3d/player/Camera2Wrapper` — 3 @ `0x19a2b48`

| `initCamera2Jni` | `()V` | `0xa5009c` |
| `nativeFrameReady` | `(Ljava/lang/Object;Ljava/lang/Object;Ljava/lang/Object;III)V` | `0xa41410` |
| `nativeSurfaceTextureReady` | `(Ljava/lang/Object;)V` | `0xa412a8` |

### `com/unity3d/player/SoftInputProvider` — 1 @ `0x19a2ee0`

| `nativeGetSoftInputType` | `()I` | `0xa65754` |
| :--- | :--- | ---: |

### `com/unity3d/player/UnityAccessibilityDelegate` — 13 @ `0x19a3538`

| `getRootNodeIds` | `()[I` | `0xb6844c` |
| `hitTest` | `(FF)I` | `0xb68600` |
| `populateNodeInfo` | `(Landroid/view/accessibility/AccessibilityNodeInfo;ILandroid/view/View;)Z` | `0xb68ea8` |
| `isNodeSelectable` | `(I)Z` | `0xb692d4` |
| `isNodeDismissable` | `(I)Z` | `0xb69504` |
| `onNodeFocusChanged` | `(IZ)V` | `0xb69728` |
| `onNodeSelected` | `(I)Z` | `0xb69824` |
| `onNodeIncremented` | `(I)V` | `0xb69930` |
| `onNodeDecremented` | `(I)V` | `0xb69a18` |
| `onNodeDismissed` | `(I)Z` | `0xb69b00` |
| `sendScreenReaderStatusChangedNotification` | `(Z)V` | `0xb69c0c` |
| `sendFontScaleChangedNotification` | `(F)V` | `0xb69d1c` |
| `sendClosedCaptioningChangedNotification` | `(Z)V` | `0xb69d98` |

### `com/unity3d/player/ReflectionHelper` — 4 @ `0x19a3678`

| `nativeProxyInvoke` | `(JLjava/lang/String;[Ljava/lang/Object;)Ljava/lang/Object;` | `0x6bc2bc` |
| `nativeProxyFinalize` | `(J)V` | `0x6bc3d4` |
| `nativeProxyLogJNIInvokeException` | `(J)V` | `0x6bc414` |
| `nativeProxyJNIFreeGCHandle` | `(J)V` | `0x6bc488` |

### `org/fmod/FMODAudioDevice` — 3 @ `0x19b4a20`

| `fmodGetInfo` | `(I)I` | `0x18c2b70` |
| `fmodProcess` | `(Ljava/nio/ByteBuffer;)I` | `0x18c2c38` |
| `fmodProcessMicData` | `(Ljava/nio/ByteBuffer;I)I` | `0x18c2cc4` |
