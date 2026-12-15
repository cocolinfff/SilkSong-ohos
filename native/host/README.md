# `native/host` — Java-free JNI + Vulkan interposer for `libunity.so`

Part of the SilkSong-Neon M1 probe.  Companion document:
[`docs/UNITY_BOOT_AND_VULKAN.md`](../../docs/UNITY_BOOT_AND_VULKAN.md).

| File | Purpose |
| :--- | :--- |
| `fake_jni.h` / `fake_jni.c` | Minimal `JavaVM` + complete `JNIEnv` table. Logs every `FindClass` / `GetMethodID` / `RegisterNatives` / `Call*Method`, and answers the Java callbacks the engine needs to boot (`ClassLoader.findLibrary("il2cpp")`, `Class.forName`, `getPackageCodePath`, `ApplicationInfo.nativeLibraryDir`, `getFilesDir`, …). |
| `vulkan_ohos_shim.c` | Interposes `vkGetInstanceProcAddr` / `vkCreateAndroidSurfaceKHR` and translates the Android surface to HarmonyOS `VK_OHOS_surface` / `vkCreateSurfaceOHOS`. |

## Build

```sh
NDK="C:/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/native"

# fake JNI runtime
"$NDK/llvm/bin/clang.exe" --target=aarch64-linux-ohos --sysroot="$NDK/sysroot" \
    -D__MUSL__ -std=c11 -Wall -Wextra -Werror -O2 -fPIC \
    -shared -Wl,--no-undefined fake_jni.c -o libfake_jni.so

# Vulkan interposer (installed under the name libvulkan.so in the HAP)
"$NDK/llvm/bin/clang.exe" --target=aarch64-linux-ohos --sysroot="$NDK/sysroot" \
    -D__MUSL__ -std=c11 -Wall -Wextra -Werror -O2 -fPIC \
    -shared -Wl,--no-undefined -Wl,-soname,libvulkan_shim.so \
    vulkan_ohos_shim.c -ldl -lpthread -o libvulkan.so
```

`-Wl,-soname,libvulkan_shim.so` is important when the file is named
`libvulkan.so`: it keeps the shim's SONAME distinct from the system driver's,
so `dlopen("/system/lib64/libvulkan.so")` loads the real driver instead of
being deduplicated against the shim.

Current status: both files compile with **0 warnings** and link with
`--no-undefined`; ABI offsets are locked with `_Static_assert` against the
offsets observed in `libunity.so`.

## Boot sketch

```c
/* bionic compat symbols have no DT_NEEDED name -> load global first */
dlopen("libbionic_shim.so", RTLD_NOW|RTLD_GLOBAL);
/* libandroid.so / liblog.so / libmediandk.so shims must be installed under
 * those DT_NEEDED names (see native/shim/README.md). */

FakeJniConfig cfg = { .il2cpp_path = "<stage>/libil2cpp.so", ... };
JavaVM vm; JNIEnv env;
fake_jni_create(&cfg, &vm, &env);

/* unity first; it opens il2cpp itself via findLibrary("il2cpp") */
void* unity = dlopen("<stage>/libunity.so", RTLD_NOW | RTLD_GLOBAL);
*(void**)((char*)unity + 0x1a6a880) = (void*)shim_vkGetInstanceProcAddr;

((jint(*)(JavaVM*))dlsym(unity, "JNI_OnLoad"))(vm);   /* 12 x RegisterNatives */
/* call initJni / nativeRecreateGfxState / nativeResume / nativeRender ... */
```

See §6 of the companion document for the ordered call list, the surface
bridge and log checkpoints.

## Required integration in `native/shim`

`native/shim/android_shim.c` currently returns `NULL` from
`ANativeWindow_fromSurface`, so `nativeRecreateGfxState` has no window to
hand to Vulkan.  Change it to:

```c
extern void* silksong_anative_window_from_surface(void* env, void* surface)
    __attribute__((weak));

ANativeWindow* ANativeWindow_fromSurface(JNIEnv* env, jobject surface)
{
    if (silksong_anative_window_from_surface)
        return (ANativeWindow*)silksong_anative_window_from_surface(env, surface);
    return NULL;
}
```

`libfake_jni.so` exports that symbol.  The host registers the real
`OHNativeWindow` with `fake_jni_set_surface(surface_token, ohnativewindow)`
before calling `nativeRecreateGfxState`.

`ANativeWindow_acquire` / `release` must not destroy the host-owned window;
make them no-ops or refcount the wrapper.

## Threading / lifetime

The fake runtime is intentionally single-threaded: `fake_jni_create()` and
all allocations happen on the boot thread. `AttachCurrentThread` may be
called from any thread (it just returns the shared env), but Java calls from
the engine's worker threads need a mutex before this is more than a probe.
