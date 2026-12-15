/*
 * vulkan_ohos_shim.c — Vulkan interposer for Android-built libunity.so on
 * HarmonyOS PC.
 * ---------------------------------------------------------------------------
 * SilkSong-Neon (Hollow Knight: Silksong, Unity 6000.0.61f1, ARM64 / Vulkan).
 *
 * What libunity.so does (verified against the binary; see
 * docs/UNITY_BOOT_AND_VULKAN.md §5):
 *
 *   1. dlopen("libvulkan.so", RTLD_NOW)                     @0x1105f00
 *      (the DT_NEEDED list does NOT contain libvulkan.so)
 *   2. resolve vkGetInstanceProcAddr through a global override slot, else
 *      dlsym(handle, "vkGetInstanceProcAddr")               @0x1105f68
 *   3. resolve every Vulkan entry point by name through it, including
 *      "vkCreateAndroidSurfaceKHR"                          @0x1106f48
 *   4. at surface creation time (nativeRecreateGfxState ->
 *      ANativeWindow_fromSurface -> render system) call
 *      vkCreateAndroidSurfaceKHR(instance, &VkAndroidSurfaceCreateInfoKHR{
 *          .sType = 1000008000, .window = ANativeWindow* }, NULL, &surface)
 *                                                           @0x1111eb4
 *
 * On HarmonyOS there is no VK_KHR_android_surface.  HarmonyOS Vulkan exposes
 * VK_OHOS_surface and vkCreateSurfaceOHOS(instance,
 * &VkSurfaceCreateInfoOHOS{ .window = OHNativeWindow* }, ...).
 *
 * This shim is meant to be installed under the name libvulkan.so in the HAP's
 * lib directory (see §7 of the doc for the SONAME trick).  It:
 *
 *   - loads the real driver from /system/lib64/libvulkan.so (never itself),
 *   - forwards vkGetInstanceProcAddr for every name except the hooks below,
 *   - rewrites vkCreateInstance's extension list to enable VK_OHOS_surface
 *     (replacing VK_KHR_android_surface when present),
 *   - translates vkCreateAndroidSurfaceKHR -> vkCreateSurfaceOHOS by passing
 *     the ANativeWindow* through as OHNativeWindow*.
 *
 * The ANativeWindow to OHNativeWindow passthrough is intentional: both are
 * opaque pointers to the platform's producer/consumer window object.  The
 * host must ensure that the pointer Unity receives from
 * ANativeWindow_fromSurface() is in fact the OHNativeWindow it created
 * (fake_jni.c exports silksong_anative_window_from_surface() for exactly
 * that; native/shim/android_shim.c should return it).
 *
 * Build:
 *   clang --target=aarch64-linux-ohos --sysroot=<ndk>/sysroot \
 *         -shared -fPIC -O2 vulkan_ohos_shim.c -o libvulkan.so -ldl -lpthread
 */

#define _GNU_SOURCE 1

#if !defined(VK_USE_PLATFORM_OHOS)
#define VK_USE_PLATFORM_OHOS 1
#endif

#include <vulkan/vulkan.h>
#include <vulkan/vulkan_ohos.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SHIM_LOG_PATH "/data/storage/el2/base/files/vkshim.log"

/* ------------------------------------------------------------------------- */
/* Logging                                                                   */
/* ------------------------------------------------------------------------- */

/* liblog is shimmed by native/shim/log_shim.c; use it when present so log
 * lines land in HiLog even when stderr is not connected.  The host loads
 * liblog.so with RTLD_GLOBAL but this DSO is RTLD_LOCAL, so a weak undefined
 * reference is not reliably bound here; resolve through dlsym(RTLD_DEFAULT)
 * on first use instead. */
typedef int (*android_log_print_fn)(int prio, const char* tag, const char* fmt, ...);

static android_log_print_fn resolve_android_log(void)
{
    static android_log_print_fn fn;
    static int tried;
    if (!tried) {
        tried = 1;
        fn = (android_log_print_fn)dlsym(RTLD_DEFAULT, "__android_log_print");
    }
    return fn;
}

#define SHIM_TAG "SSVkShim"
#define LOGI(...) shim_log(4, __VA_ARGS__)
#define LOGW(...) shim_log(5, __VA_ARGS__)
#define LOGE(...) shim_log(6, __VA_ARGS__)

static void shim_log(int prio, const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void shim_log(int prio, const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    android_log_print_fn log_fn = resolve_android_log();
    if (log_fn) {
        log_fn(prio, SHIM_TAG, "%s", buf);
    } else {
        fprintf(stderr, "[" SHIM_TAG "] %s\n", buf);
    }

    /* Durable copy for M2 boot diagnostics (hilog ring can rotate). */
    int fd = open(SHIM_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) {
        ssize_t ig = write(fd, buf, strlen(buf));
        ig = write(fd, "\n", 1);
        (void)ig;
        close(fd);
    }
}

/* ------------------------------------------------------------------------- */
/* Android surface struct (not shipped by the OHOS Vulkan headers)            */
/* ------------------------------------------------------------------------- */

#define VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR_ \
    ((VkStructureType)1000008000)

typedef struct VkAndroidSurfaceCreateInfoKHR_ {
    VkStructureType sType;
    const void*     pNext;
    VkFlags         flags;
    void*           window; /* ANativeWindow* */
} VkAndroidSurfaceCreateInfoKHR_;

/* ------------------------------------------------------------------------- */
/* Real driver discovery                                                     */
/* ------------------------------------------------------------------------- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_resolved;
static void* g_real_lib;
static PFN_vkGetInstanceProcAddr g_real_gipa;
static PFN_vkCreateSurfaceOHOS g_real_create_surface;

static void* self_base(void)
{
    static void* base;
    if (!base) {
        Dl_info info;
        if (dladdr((void*)vkGetInstanceProcAddr, &info)) base = info.dli_fbase;
    }
    return base;
}

static int is_self(void* fn)
{
    Dl_info info;
    if (!fn || !dladdr(fn, &info)) return 0;
    return info.dli_fbase == self_base();
}

static void resolve_real_locked(void)
{
    if (g_resolved) return;
    g_resolved = 1;

    /* Absolute paths first: a bare "libvulkan.so" would resolve to this shim
     * (it is installed under that name), so it is only a last resort. */
    static const char* candidates[] = {
        "/system/lib64/libvulkan.so",
        "/vendor/lib64/libvulkan.so",
        "/system/lib64/libvulkan.so.1",
        "/vendor/lib64/libvulkan.so.1",
        "libvulkan.so.1",
        "libvulkan.so",
    };

    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        void* h = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (!h) continue;
        PFN_vkGetInstanceProcAddr g =
            (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
        if (!g || is_self((void*)g)) {
            dlclose(h);
            continue;
        }
        g_real_lib = h;
        g_real_gipa = g;
        LOGI("real Vulkan driver: %s", candidates[i]);
        return;
    }
    LOGE("no real libvulkan.so found (tried /system/lib64, /vendor/lib64, "
         "libvulkan.so.1) — Vulkan calls will fail");
}

static void resolve_real(void)
{
    pthread_mutex_lock(&g_lock);
    resolve_real_locked();
    pthread_mutex_unlock(&g_lock);
}

static PFN_vkCreateSurfaceOHOS real_create_surface(VkInstance instance)
{
    pthread_mutex_lock(&g_lock);
    resolve_real_locked();
    if (!g_real_create_surface) {
        if (g_real_gipa)
            g_real_create_surface = (PFN_vkCreateSurfaceOHOS)
                g_real_gipa(instance, "vkCreateSurfaceOHOS");
        if (!g_real_create_surface && g_real_lib)
            g_real_create_surface =
                (PFN_vkCreateSurfaceOHOS)dlsym(g_real_lib, "vkCreateSurfaceOHOS");
        if (g_real_create_surface)
            LOGI("resolved real vkCreateSurfaceOHOS=%p", (void*)g_real_create_surface);
    }
    PFN_vkCreateSurfaceOHOS fn = g_real_create_surface;
    pthread_mutex_unlock(&g_lock);
    return fn;
}

/* ------------------------------------------------------------------------- */
/* Hooks                                                                     */
/* ------------------------------------------------------------------------- */

/*
 * Add VK_OHOS_surface to an instance create-info, replacing
 * VK_KHR_android_surface when the Android build asked for it.  Returns a
 * malloc'ed name array to free after the real vkCreateInstance call, or NULL
 * when no rewrite is needed.
 */
static const char** rewrite_extensions(const VkInstanceCreateInfo* ci, uint32_t* out_count)
{
    uint32_t count = ci->enabledExtensionCount;
    const char* const* names = ci->ppEnabledExtensionNames;
    int have_ohos = 0;
    int android_slot = -1;

    for (uint32_t i = 0; i < count; ++i) {
        if (!names || !names[i]) continue;
        if (!strcmp(names[i], VK_OHOS_SURFACE_EXTENSION_NAME)) have_ohos = 1;
        else if (!strcmp(names[i], "VK_KHR_android_surface")) android_slot = (int)i;
    }

    *out_count = count;
    if (have_ohos) return NULL;

    const char** copy;
    if (android_slot >= 0) {
        copy = (const char**)malloc(sizeof(char*) * (count ? count : 1));
        if (!copy) return NULL;
        for (uint32_t i = 0; i < count; ++i) copy[i] = names[i];
        copy[android_slot] = VK_OHOS_SURFACE_EXTENSION_NAME;
        LOGI("vkCreateInstance: VK_KHR_android_surface -> VK_OHOS_surface");
    } else {
        copy = (const char**)malloc(sizeof(char*) * (count + 1));
        if (!copy) return NULL;
        for (uint32_t i = 0; i < count; ++i) copy[i] = names[i];
        copy[count] = VK_OHOS_SURFACE_EXTENSION_NAME;
        *out_count = count + 1;
        LOGI("vkCreateInstance: appended VK_OHOS_surface");
    }
    return copy;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo,
                                                const VkAllocationCallbacks* pAllocator,
                                                VkInstance* pInstance)
{
    if (!pCreateInfo) return VK_ERROR_INITIALIZATION_FAILED;

    resolve_real();
    PFN_vkCreateInstance real = NULL;
    if (g_real_gipa) real = (PFN_vkCreateInstance)g_real_gipa(NULL, "vkCreateInstance");
    if (!real && g_real_lib) real = (PFN_vkCreateInstance)dlsym(g_real_lib, "vkCreateInstance");
    if (!real) {
        LOGE("vkCreateInstance: no real driver");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkInstanceCreateInfo copy = *pCreateInfo;
    uint32_t new_count = copy.enabledExtensionCount;
    const char** rewritten = rewrite_extensions(pCreateInfo, &new_count);
    if (rewritten) {
        copy.ppEnabledExtensionNames = rewritten;
        copy.enabledExtensionCount = new_count;
    }

    VkResult r = real(&copy, pAllocator, pInstance);
    free((void*)rewritten);
    LOGI("vkCreateInstance -> %d (extensions=%u)", (int)r, copy.enabledExtensionCount);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateSurfaceOHOS(
    VkInstance instance, const VkSurfaceCreateInfoOHOS* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkSurfaceKHR* pSurface)
{
    PFN_vkCreateSurfaceOHOS real = real_create_surface(instance);
    if (!real) {
        LOGE("vkCreateSurfaceOHOS: driver does not export VK_OHOS_surface");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return real(instance, pCreateInfo, pAllocator, pSurface);
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateAndroidSurfaceKHR(
    VkInstance instance, const VkAndroidSurfaceCreateInfoKHR_* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkSurfaceKHR* pSurface)
{
    if (!pCreateInfo || !pSurface) return VK_ERROR_INITIALIZATION_FAILED;

    VkSurfaceCreateInfoOHOS ohos;
    memset(&ohos, 0, sizeof(ohos));
    ohos.sType = VK_STRUCTURE_TYPE_SURFACE_CREATE_INFO_OHOS;
    ohos.pNext = NULL; /* spec: must be NULL for VK_OHOS_surface */
    ohos.flags = 0;
    ohos.window = (OHNativeWindow*)pCreateInfo->window;

    LOGI("vkCreateAndroidSurfaceKHR(instance=%p, ANativeWindow=%p) -> "
         "vkCreateSurfaceOHOS(OHNativeWindow=%p)",
         (void*)instance, pCreateInfo->window, (void*)ohos.window);

    PFN_vkCreateSurfaceOHOS real = real_create_surface(instance);
    if (!real) {
        LOGE("vkCreateAndroidSurfaceKHR: no real vkCreateSurfaceOHOS");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkResult r = real(instance, &ohos, pAllocator, pSurface);
    LOGI("vkCreateSurfaceOHOS -> %d (surface=%p)", (int)r, (void*)(pSurface ? *pSurface : 0));
    return r;
}

/*
 * The single entry point libunity caches after dlopen().  Everything is
 * forwarded to the real driver except the three hooks above.
 */
/*
 * Unity's Vulkan loader passes the vkGetInstanceProcAddr it obtains from us
 * through a hook-list dispatcher (libunity+0x9a58c8) that walks a vector of
 * (fn, userdata) pairs and returns NULL when the vector is empty — which on
 * this build zeroes Unity's override slot and makes it fall back to the
 * system libvulkan.so (losing our surface/extension hooks).  When Unity calls
 * us with (NULL, "vkGetInstanceProcAddr") right before that dispatcher, seed
 * the list with one identity hook so the dispatcher returns our gipa.
 */
static void* shim_gipa_identity_hook(void* gipa, void* userdata)
{
    (void)userdata;
    return gipa;
}

static uintptr_t g_shim_hook_entry[3] = {
    (uintptr_t)&shim_gipa_identity_hook, 0, 0
};

static void seed_unity_gipa_hooklist(void* ra)
{
    Dl_info info;
    if (!ra || !dladdr(ra, &info) || !info.dli_fname) return;
    if (!strstr(info.dli_fname, "libunity")) return;

    /* libunity+0x1a6a880 is the override slot; +0x1a2c8c0 holds the hook-list
     * object pointer; +0x1105f70 is the call into the dispatcher. */
    char* base = (char*)info.dli_fbase;
    void* obj = NULL;
    memcpy(&obj, base + 0x1a2c8c0, sizeof(obj));
    if ((uintptr_t)obj < 0x10000) return;
    uintptr_t count = 0;
    memcpy(&count, (char*)obj + 16, sizeof(count));
    if (count != 0) return;

    uintptr_t entry_addr = (uintptr_t)&g_shim_hook_entry[0];
    uintptr_t one = 1;
    g_shim_hook_entry[1] = 0;
    g_shim_hook_entry[2] = 0;
    memcpy(obj, &entry_addr, sizeof(entry_addr));
    memcpy((char*)obj + 16, &one, sizeof(one));
    LOGI("seeded Unity gipa hook list obj=%p with identity shim hook", obj);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance,
                                                               const char* pName)
{
    if (!pName) return NULL;

    if (instance == NULL && !strcmp(pName, "vkGetInstanceProcAddr")) {
        seed_unity_gipa_hooklist(__builtin_return_address(0));
    }

    static int gipa_calls;
    PFN_vkVoidFunction result = NULL;

    if (!strcmp(pName, "vkGetInstanceProcAddr"))
        result = (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    else if (!strcmp(pName, "vkCreateAndroidSurfaceKHR"))
        result = (PFN_vkVoidFunction)vkCreateAndroidSurfaceKHR;
    else if (!strcmp(pName, "vkCreateSurfaceOHOS"))
        result = (PFN_vkVoidFunction)vkCreateSurfaceOHOS;
    else if (!strcmp(pName, "vkCreateInstance"))
        result = (PFN_vkVoidFunction)vkCreateInstance;
    else {
        resolve_real();
        if (g_real_gipa)
            result = g_real_gipa(instance, pName);
    }

    int n = __atomic_add_fetch(&gipa_calls, 1, __ATOMIC_RELAXED);
    if (n <= 400) {
        Dl_info ra_info;
        const char* mod = "?";
        unsigned long off = 0;
        void* ra = __builtin_return_address(0);
        if (ra && dladdr(ra, &ra_info) && ra_info.dli_fname) {
            const char* slash = strrchr(ra_info.dli_fname, '/');
            mod = slash ? slash + 1 : ra_info.dli_fname;
            off = (unsigned long)((char*)ra - (char*)ra_info.dli_fbase);
        }
        LOGI("gipa(inst=%p, \"%s\") -> %p [caller %s+0x%lx]", (void*)instance,
             pName, (void*)result, mod, off);
    }
    return result;
}

/* ------------------------------------------------------------------------- */
/* Shared-library entry points (optional logging)                            */
/* ------------------------------------------------------------------------- */

__attribute__((constructor)) static void shim_ctor(void)
{
    LOGI("vulkan_ohos_shim loaded (VK_OHOS_surface interposer)");
}
