/*
 * SilkSong-Neon M1-B probe — libentry.so
 *
 * M1-A proved the device linker could dlopen() stock Unity 6000.0.61f1
 * libunity.so and resolve JNI_OnLoad.  M1-B goes further and drives the
 * Java-free engine boot the way docs/UNITY_BOOT_AND_VULKAN.md §6 describes:
 *
 *   B1  dlopen the compatibility shims + libfake_jni.so + libvulkan_shim.so,
 *       create the fake JavaVM/JNIEnv, then dlopen libunity.so and resolve
 *       JNI_OnLoad.
 *   B2  call JNI_OnLoad(fake_vm, NULL) and report the JNI version plus the
 *       number of RegisterNatives classes/methods captured by the fake JNI.
 *   B3  install libvulkan_shim.so's vkGetInstanceProcAddr into libunity's
 *       writable override slot (libunity+0x1a6a880, checked before dlsym),
 *       then call the engine's initJni(Context, 0) entry point (looked up by
 *       name from the RegisterNatives capture, not a hard-coded offset).
 *   B4  hand the XComponent's OHNativeWindow* to the fake JNI surface bridge
 *       and call nativeRecreateGfxState(0, fake_surface), which makes libunity
 *       call ANativeWindow_fromSurface() -> vkCreateAndroidSurfaceKHR() ->
 *       our shim's vkCreateSurfaceOHOS().
 *
 * Every Unity call is bracketed by a log line *before* and *after* it, and
 * probe_log() opens/writes/closes the file each time, so the log on the device
 * shows exactly how far execution got even if the next call faults.
 *
 * A SIGSEGV/SIGBUS/SIGILL/SIGABRT/SIGFPE handler logs the faulting PC (and
 * pc - libunity base) before re-raising with the default disposition.
 *
 * The XComponent(id="silksong_surface", type=SURFACE, libraryname="entry")
 * loads this module and calls us back with the OHNativeWindow.  ArkTS never
 * imports libentry.so: ArkUI must be the one to load it.
 */

#define _GNU_SOURCE 1

#include <ace/xcomponent/native_interface_xcomponent.h>
#include <hilog/log.h>
#include <napi/native_api.h>
#include <native_window/external_window.h>

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

#if !defined(SYS_process_vm_readv)
#define SYS_process_vm_readv 270 /* arm64 */
#endif
#if !defined(SYS_process_vm_writev)
#define SYS_process_vm_writev 271 /* arm64 */
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Types + opaque handles for the Worker-3 fake JNI runtime.  We only take the
// function pointers out of libfake_jni.so with dlsym(), so libentry.so has no
// link-time dependency on it (the HAP stages it next to this module).
#include "fake_jni.h"
#include "input_bridge.h"

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0x3301
#define LOG_TAG "SilkSongM1"

namespace {

constexpr const char *kDefaultLogPath = "/data/storage/el2/base/files/m1_probe.log";
// Inside a stage-mode HAP this is where ArkUI maps libs/arm64-v8a/.
constexpr const char *kDefaultLibDir = "/data/storage/el1/bundle/libs/arm64";

// libunity.so's Vulkan resolver checks these writable slots before dlsym()
// (docs/UNITY_BOOT_AND_VULKAN.md §5.2).  The first one wins.
constexpr uintptr_t kUnityVkGipaSlot = 0x1a6a880;

std::atomic<bool> g_m1b_started{false};
std::mutex g_mutex;
std::string g_log_path = kDefaultLogPath;
OHNativeWindow *g_window = nullptr;
uint64_t g_surface_id = 0;
uint64_t g_width = 0;
uint64_t g_height = 0;
int32_t g_scaled_w = 0;
int32_t g_scaled_h = 0;
std::string g_status = "surface not created";

void *g_unity_base = nullptr;   // for pc - base in the signal handler
int g_sig_log_fd = -1;          // persistent append fd, async-signal-safe sink
int g_log_fd = -1;              // same persistent fd for probe_log()
bool g_parent_dirs_done = false;

// Input bridge entry points resolved from libfake_jni.so (input_bridge.c is
// compiled into it).  UI-thread callbacks only enqueue; the render thread
// drains before each nativeRender().
bool (*g_ib_push_key)(int32_t, int32_t, int64_t, int32_t) = nullptr;
bool (*g_ib_push_mouse)(const input_bridge_mouse_input *) = nullptr;
size_t (*g_ib_drain)(input_bridge_event_callback, void *) = nullptr;
void (*g_ib_reset)(void) = nullptr;

// Render-loop progress, used by the stall watchdog.  Unity's nativeRender()
// normally returns once per frame; if it blocks inside the engine we still
// want the blocked stack, not just a silent process.
std::atomic<long long> g_render_frames{0};
std::atomic<long> g_render_tid{0};
std::atomic<unsigned long> g_render_pthread{0};
std::atomic<bool> g_render_thread_started{false};
std::atomic<int> g_stack_dumps{0};

void ensure_parent_dirs(const std::string &path) {
    size_t pos = 0;
    while ((pos = path.find('/', pos + 1)) != std::string::npos) {
        const std::string dir = path.substr(0, pos);
        if (!dir.empty()) {
            mkdir(dir.c_str(), 0755);  // EEXIST is expected and harmless
        }
    }
}

// Logs one line to hilog and appends it (with an epoch timestamp) to the
// diagnostic file using one persistent O_APPEND fd (no per-line open/close or
// mkdir). A failed file write must never take the app down.
void probe_log(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    OH_LOG_INFO(LOG_APP, "%{public}s", msg);

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_log_fd < 0) {
        if (!g_parent_dirs_done) {
            ensure_parent_dirs(g_log_path);
            g_parent_dirs_done = true;
        }
        g_log_fd = open(g_log_path.c_str(),
                        O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (g_log_fd < 0) {
            return;
        }
        g_sig_log_fd = g_log_fd;
    }
    char line[1200];
    int prefix = snprintf(line, sizeof(line), "[%lld] ",
                          static_cast<long long>(static_cast<int64_t>(time(nullptr))));
    if (prefix < 0) prefix = 0;
    size_t msg_len = strlen(msg);
    if (static_cast<size_t>(prefix) + msg_len + 2 > sizeof(line)) {
        msg_len = sizeof(line) - static_cast<size_t>(prefix) - 2;
    }
    memcpy(line + prefix, msg, msg_len);
    line[prefix + msg_len] = '\n';
    ssize_t ignored = write(g_log_fd, line, static_cast<size_t>(prefix) + msg_len + 1);
    (void)ignored;
}

// ------------------------------------------------------------- signal log ---
// The handler must not take g_mutex or call into std::string/std::mutex.
char *sig_puts(char *p, const char *s) {
    while (s != nullptr && *s != '\0') *p++ = *s++;
    return p;
}

char *sig_hex(char *p, uintptr_t v) {
    static const char digits[] = "0123456789abcdef";
    *p++ = '0';
    *p++ = 'x';
    char tmp[16];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v != 0) {
        tmp[n++] = digits[v & 0xf];
        v >>= 4;
    }
    while (n > 0) *p++ = tmp[--n];
    return p;
}

char *sig_dec(char *p, long v) {
    if (v < 0) {
        *p++ = '-';
        v = -v;
    }
    char tmp[20];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v != 0) {
        tmp[n++] = static_cast<char>('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) *p++ = tmp[--n];
    return p;
}

volatile sig_atomic_t g_fatal_logged = 0;

void fatal_signal_handler(int sig, siginfo_t *info, void *ucv) {
    if (g_fatal_logged) {
        // Re-entered (handler itself faulted, or a second delivery): let the
        // kernel terminate us instead of spinning.
        _exit(128 + sig);
    }
    g_fatal_logged = 1;

    char buf[320];
    char *p = buf;
    p = sig_puts(p, "M1B FATAL signal=");
    p = sig_dec(p, sig);
    p = sig_puts(p, " pc=");

    uintptr_t pc = 0;
    uintptr_t sp = 0;
    uintptr_t lr = 0;
    uintptr_t fp = 0;
    uintptr_t x0 = 0, x1 = 0;
    if (ucv != nullptr) {
        const ucontext_t *uc = static_cast<const ucontext_t *>(ucv);
        pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
        sp = static_cast<uintptr_t>(uc->uc_mcontext.sp);
        lr = static_cast<uintptr_t>(uc->uc_mcontext.regs[30]);
        fp = static_cast<uintptr_t>(uc->uc_mcontext.regs[29]);
        x0 = static_cast<uintptr_t>(uc->uc_mcontext.regs[0]);
        x1 = static_cast<uintptr_t>(uc->uc_mcontext.regs[1]);
    }
    p = sig_hex(p, pc);
    if (info != nullptr) {
        p = sig_puts(p, " addr=");
        p = sig_hex(p, reinterpret_cast<uintptr_t>(info->si_addr));
    }
    p = sig_puts(p, " sp=");
    p = sig_hex(p, sp);
    p = sig_puts(p, " lr=");
    p = sig_hex(p, lr);
    p = sig_puts(p, " fp=");
    p = sig_hex(p, fp);
    p = sig_puts(p, " x0=");
    p = sig_hex(p, x0);
    p = sig_puts(p, " x1=");
    p = sig_hex(p, x1);
    p = sig_puts(p, " tid=");
    p = sig_dec(p, static_cast<long>(syscall(SYS_gettid)));
    p = sig_puts(p, "\n");

    const size_t len = static_cast<size_t>(p - buf);
    // Write the raw PC first, before anything that could fault or deadlock
    // (dladdr takes the dynamic-linker lock), so the PC is never lost.
    if (g_sig_log_fd >= 0) {
        ssize_t ignored = write(g_sig_log_fd, buf, len);
        (void)ignored;
    }
    // Also append via a fresh fd so the crash survives even if g_sig_log_fd
    // was closed/reopened by the engine.
    char crash_path[256];
    if (g_log_path.size() < sizeof(crash_path) - 5) {
        memcpy(crash_path, g_log_path.c_str(), g_log_path.size());
        memcpy(crash_path + g_log_path.size(), ".crash", 7);
        int cfd = open(crash_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (cfd >= 0) {
            ssize_t ignored2 = write(cfd, buf, len);
            (void)ignored2;
            close(cfd);
        }
    }
    ssize_t ignored = write(STDERR_FILENO, buf, len);
    (void)ignored;

    // Best effort: resolve containing module + offset.  If this faults or
    // hangs, the raw line above is already in the log.
    char buf2[200];
    char *q = buf2;
    q = sig_puts(q, "M1B FATAL module=");
    Dl_info dli{};
    if (pc != 0 && dladdr(reinterpret_cast<void *>(pc), &dli) != 0 &&
        dli.dli_fname != nullptr) {
        const char *base = dli.dli_fname;
        for (const char *r = dli.dli_fname; *r != '\0'; ++r) {
            if (*r == '/') base = r + 1;
        }
        int n = 0;
        while (base[n] != '\0' && n < 40) {
            *q++ = base[n++];
        }
        q = sig_puts(q, "+");
        q = sig_hex(q, pc - reinterpret_cast<uintptr_t>(dli.dli_fbase));
    } else if (g_unity_base != nullptr &&
               pc >= reinterpret_cast<uintptr_t>(g_unity_base)) {
        q = sig_puts(q, "libunity.so+");
        q = sig_hex(q, pc - reinterpret_cast<uintptr_t>(g_unity_base));
    } else {
        q = sig_puts(q, "?");
    }
    q = sig_puts(q, "\n");
    const size_t len2 = static_cast<size_t>(q - buf2);
    if (g_sig_log_fd >= 0) {
        ssize_t ignored3 = write(g_sig_log_fd, buf2, len2);
        (void)ignored3;
    }
    if (g_log_path.size() < sizeof(crash_path) - 5) {
        int cfd = open(crash_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (cfd >= 0) {
            ssize_t ignored3 = write(cfd, buf2, len2);
            (void)ignored3;
            close(cfd);
        }
    }
    ssize_t ignored3 = write(STDERR_FILENO, buf2, len2);
    (void)ignored3;

    // Return so OHOS's signal chain (DFX crash handler) can collect the dump
    // and terminate the process.  SA_RESETHAND makes a second delivery fatal.
}

// SIGUSR1 backtrace: the watchdog delivers this to the UnityMain thread when
// nativeRender() has not returned for several seconds.  Walking the
// frame-pointer chain is async-signal-safe, and libunity.so is built with
// frame pointers (fp is non-zero in every fatal line so far).  Raw addresses
// are written; the module map in the same log attributes them.
void stack_dump_write(const char *text, size_t len) {
    if (g_sig_log_fd >= 0) {
        ssize_t ignored = write(g_sig_log_fd, text, len);
        (void)ignored;
    }
    if (g_log_path.size() < 240) {
        char path[256];
        memcpy(path, g_log_path.c_str(), g_log_path.size());
        memcpy(path + g_log_path.size(), ".crash", 7);
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd >= 0) {
            ssize_t ignored = write(fd, text, len);
            (void)ignored;
            close(fd);
        }
    }
}

// Read another address in this process without risking a fault inside the
// signal handler (process_vm_readv returns -EFAULT instead of raising SIGSEGV).
uintptr_t strip_ptr_tag(uintptr_t v) {
    // AArch64 PAC / top-byte tags: the low 48 bits are the real address.
    return v & 0x0000ffffffffffffULL;
}

int safe_read_word(uintptr_t addr, uintptr_t *out) {
    struct iovec local{};
    local.iov_base = out;
    local.iov_len = sizeof(*out);
    struct iovec remote{};
    remote.iov_base = reinterpret_cast<void *>(addr);
    remote.iov_len = sizeof(*out);
    const long n = syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0);
    return n == static_cast<long>(sizeof(*out));
}

void stack_dump_handler(int sig, siginfo_t *info, void *ucv) {
    (void)info;
    uintptr_t pc = 0, sp = 0, lr = 0, fp = 0;
    if (ucv != nullptr) {
        const ucontext_t *uc = static_cast<const ucontext_t *>(ucv);
        pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
        sp = static_cast<uintptr_t>(uc->uc_mcontext.sp);
        lr = static_cast<uintptr_t>(uc->uc_mcontext.regs[30]);
        fp = static_cast<uintptr_t>(uc->uc_mcontext.regs[29]);
    }
    char buf[256];
    char *p = buf;
    p = sig_puts(p, "M1B STACKDUMP signal=");
    p = sig_dec(p, sig);
    p = sig_puts(p, " pc=");
    p = sig_hex(p, pc);
    p = sig_puts(p, " sp=");
    p = sig_hex(p, sp);
    p = sig_puts(p, " lr=");
    p = sig_hex(p, lr);
    p = sig_puts(p, " fp=");
    p = sig_hex(p, fp);
    p = sig_puts(p, " tid=");
    p = sig_dec(p, static_cast<long>(syscall(SYS_gettid)));
    p = sig_puts(p, "\n");
    stack_dump_write(buf, static_cast<size_t>(p - buf));

    const uintptr_t sp_top = sp + (16u << 20);
    uintptr_t cursor = fp;
    for (int i = 0; i < 40 && cursor >= sp && cursor < sp_top && (cursor & 7) == 0;
         ++i) {
        uintptr_t next = 0;
        uintptr_t ret = 0;
        if (!safe_read_word(cursor, &next) ||
            !safe_read_word(cursor + 8, &ret)) {
            break;
        }
        next = strip_ptr_tag(next);
        ret = strip_ptr_tag(ret);
        if (ret < 0x1000) break;
        char line[128];
        char *q = line;
        q = sig_puts(q, "M1B STACK[");
        q = sig_dec(q, i);
        q = sig_puts(q, "] ");
        q = sig_hex(q, ret);
        q = sig_puts(q, " fp=");
        q = sig_hex(q, cursor);
        q = sig_puts(q, "\n");
        stack_dump_write(line, static_cast<size_t>(q - line));
        if (next <= cursor || next >= sp_top) break;
        cursor = next;
    }

    // Frame pointers can be omitted in hand-written libc assembly, so also
    // scan the live stack for return addresses into libunity.so.  This is a
    // heuristic, but it reliably shows the engine call chain that led to a
    // blocking syscall.
    const uintptr_t ub = reinterpret_cast<uintptr_t>(g_unity_base);
    if (ub >= 0x1000) {
        const uintptr_t uend = ub + 0x1b00000;
        int hits = 0;
        for (uintptr_t q = sp; q < sp + (256u << 10) && hits < 32; q += 8) {
            uintptr_t w = 0;
            if (!safe_read_word(q, &w)) break;
            w = strip_ptr_tag(w);
            if (w < ub || w >= uend) continue;
            char line[128];
            char *p2 = line;
            p2 = sig_puts(p2, "M1B SCAN[");
            p2 = sig_dec(p2, hits);
            p2 = sig_puts(p2, "] libunity+0x");
            p2 = sig_hex(p2, w - ub);
            p2 = sig_puts(p2, "\n");
            stack_dump_write(line, static_cast<size_t>(p2 - line));
            ++hits;
        }
    }
}

void *current_signal_handler(int sig) {
    struct sigaction old{};
    if (sigaction(sig, nullptr, &old) != 0) {
        return reinterpret_cast<void *>(static_cast<intptr_t>(-1));
    }
    return reinterpret_cast<void *>(old.sa_sigaction);
}

void install_fatal_signal_handlers() {
    static char alt_stack[64 * 1024];
    stack_t ss{};
    ss.ss_sp = alt_stack;
    ss.ss_size = sizeof(alt_stack);
    ss.ss_flags = 0;
    (void)sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    sa.sa_sigaction = fatal_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);

    const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE};
    for (int sig : signals) {
        errno = 0;
        int rc = sigaction(sig, &sa, nullptr);
        if (sig == SIGSEGV) {
            probe_log("B0: sigaction(SIGSEGV) rc=%d errno=%d handler=%p cur=%p",
                      rc, errno, reinterpret_cast<void *>(fatal_signal_handler),
                      current_signal_handler(SIGSEGV));
        }
    }

    struct sigaction sa_usr{};
    sa_usr.sa_sigaction = stack_dump_handler;
    sa_usr.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa_usr.sa_mask);
    (void)sigaction(SIGUSR1, &sa_usr, nullptr);
}

// Directory this .so was loaded from: <app>/libs/arm64-v8a inside the HAP.
std::string module_dir() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void *>(&g_status), &info) == 0 || info.dli_fname == nullptr) {
        return {};
    }
    std::string path(info.dli_fname);
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

// Where the staged payload lives. dladdr() is authoritative (it is the
// directory the loader actually used); the constant is the stage-mode HAP
// path from the task spec and only a fallback.
std::string lib_dir() {
    const std::string dir = module_dir();
    return dir.empty() ? std::string(kDefaultLibDir) : dir;
}

void log_lib_dir_listing(const std::string &dir) {
    std::vector<std::string> names;
    DIR *d = opendir(dir.c_str());
    if (d == nullptr) {
        probe_log("libs: opendir(%s) failed: %s", dir.c_str(), strerror(errno));
        return;
    }
    for (dirent *e = readdir(d); e != nullptr; e = readdir(d)) {
        std::string name(e->d_name);
        if (name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0) {
            names.push_back(name);
        }
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    std::string report = "libs in " + dir + ":";
    for (const auto &n : names) {
        report += " " + n;
    }
    probe_log("%s", report.c_str());
}

void *dlopen_step(const std::string &path, int flags, const char *label) {
    dlerror();
    void *handle = dlopen(path.c_str(), flags);
    if (handle == nullptr) {
        const char *err = dlerror();
        probe_log("%s: dlopen FAILED %s: %s", label, path.c_str(),
                  err != nullptr ? err : "(no dlerror)");
        return nullptr;
    }
    probe_log("%s: dlopen OK %s handle=%p", label, path.c_str(), handle);
    return handle;
}

// Routes libfake_jni.so's log lines into the probe log / hilog.
void fake_jni_log_cb(FakeJniLogLevel level, const char *message) {
    const char *kind = "info";
    switch (level) {
        case FAKE_JNI_LOG_DEBUG: kind = "debug"; break;
        case FAKE_JNI_LOG_INFO:  kind = "info";  break;
        case FAKE_JNI_LOG_WARN:  kind = "warn";  break;
        case FAKE_JNI_LOG_ERROR: kind = "error"; break;
        case FAKE_JNI_LOG_FATAL: kind = "fatal"; break;
    }
    probe_log("[fake_jni/%s] %s", kind, message != nullptr ? message : "(null)");
}

// Minimal Vulkan ABI (VkExtensionProperties is a 256-byte name + u32 version)
// so the probe can ask the device driver what it supports without pulling in
// the Vulkan headers.  This answers open risk #1 in
// docs/UNITY_BOOT_AND_VULKAN.md §9 (is VK_OHOS_surface present at runtime?).
struct VkExtensionPropertiesAbi {
    char extensionName[256];
    uint32_t specVersion;
};
using PfnGetInstanceProcAddrAbi = void *(*)(void *instance, const char *name);
using PfnEnumerateInstanceExtensionsAbi =
    int32_t (*)(const char *layer, uint32_t *count, VkExtensionPropertiesAbi *props);

void probe_vulkan_driver() {
    const char *candidates[] = {"/system/lib64/libvulkan.so",
                                "/vendor/lib64/libvulkan.so"};
    void *lib = nullptr;
    const char *used = nullptr;
    for (const char *candidate : candidates) {
        dlerror();
        lib = dlopen(candidate, RTLD_NOW | RTLD_LOCAL);
        if (lib != nullptr) {
            used = candidate;
            break;
        }
    }
    if (lib == nullptr) {
        const char *err = dlerror();
        probe_log("B1.vkprobe: no system libvulkan.so reachable: %s",
                  err != nullptr ? err : "(no dlerror)");
        return;
    }
    auto gipa = reinterpret_cast<PfnGetInstanceProcAddrAbi>(
        dlsym(lib, "vkGetInstanceProcAddr"));
    probe_log("B1.vkprobe: %s gipa=%p", used, reinterpret_cast<void *>(gipa));
    if (gipa == nullptr) return;

    void *enumerate = gipa(nullptr, "vkEnumerateInstanceExtensionProperties");
    void *create_surface_via_gipa = gipa(nullptr, "vkCreateSurfaceOHOS");
    void *create_surface_via_dlsym = dlsym(lib, "vkCreateSurfaceOHOS");
    probe_log("B1.vkprobe: enumerate=%p vkCreateSurfaceOHOS(gipa)=%p (dlsym)=%p",
              enumerate, create_surface_via_gipa, create_surface_via_dlsym);
    if (enumerate == nullptr) return;

    auto enum_fn = reinterpret_cast<PfnEnumerateInstanceExtensionsAbi>(enumerate);
    uint32_t count = 0;
    int32_t rc = enum_fn(nullptr, &count, nullptr);
    probe_log("B1.vkprobe: enumerate(count) rc=%d count=%u", static_cast<int>(rc),
              count);
    if (rc != 0 || count == 0 || count > 4096) return;

    std::vector<VkExtensionPropertiesAbi> props(count);
    rc = enum_fn(nullptr, &count, props.data());
    if (rc != 0) {
        probe_log("B1.vkprobe: enumerate(list) failed rc=%d", static_cast<int>(rc));
        return;
    }
    bool have_ohos = false;
    std::string list;
    for (uint32_t i = 0; i < count; ++i) {
        std::string name(props[i].extensionName);
        if (name == "VK_OHOS_surface") have_ohos = true;
        if (list.size() < 900) {
            list += " ";
            list += name;
        }
    }
    probe_log("B1.vkprobe: %u instance extensions:%s", count, list.c_str());
    probe_log("B1.vkprobe: VK_OHOS_surface %s",
              have_ohos ? "PRESENT" : "ABSENT");
}

jclass env_find_class(JNIEnv env, const char *name) {
    if (env == nullptr || env->functions == nullptr) return nullptr;
    return env->functions->FindClass(env, name);
}

jobject env_alloc_object(JNIEnv env, const char *class_name) {
    jclass cls = env_find_class(env, class_name);
    if (cls == nullptr) return nullptr;
    return env->functions->AllocObject(env, cls);
}

// Diagnostic: list each relevant mapped .so with its lowest mapping start.
std::vector<std::string> snapshot_maps() {
    std::vector<std::string> out;
    FILE *f = fopen("/proc/self/maps", "r");
    if (f == nullptr) {
        out.push_back(std::string("maps: fopen failed: ") + strerror(errno));
        return out;
    }
    struct Mod { std::string name; unsigned long base; };
    std::vector<Mod> mods;
    char line[512];
    while (fgets(line, sizeof(line), f) != nullptr) {
        if (strstr(line, ".so") == nullptr) continue;
        // The HAP payload plus the libc/libvulkan bases the stack dump needs.
        const bool wanted =
            strstr(line, "/data/storage/") != nullptr ||
            strstr(line, "libvulkan.so") != nullptr ||
            strstr(line, "libc.so") != nullptr ||
            strstr(line, "ld-musl") != nullptr ||
            strstr(line, "libdl.so") != nullptr;
        if (!wanted) continue;
        unsigned long start = 0, end = 0, offset = 0;
        char perms[8] = {};
        char name[256] = {};
        if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %255s",
                   &start, &end, perms, &offset, name) < 5) {
            continue;
        }
        unsigned long base = start - offset;
        bool found = false;
        for (auto &m : mods) {
            if (m.name == name) {
                if (base < m.base) m.base = base;
                found = true;
                break;
            }
        }
        if (!found) mods.push_back({name, base});
    }
    fclose(f);
    std::sort(mods.begin(), mods.end(),
              [](const Mod &a, const Mod &b) { return a.name < b.name; });
    for (const auto &m : mods) {
        char entry[400];
        snprintf(entry, sizeof(entry), "maps: base=0x%lx %s", m.base,
                 m.name.c_str());
        out.push_back(entry);
    }
    return out;
}

// --------------------------------------------------- Java Choreographer wait ---
// libunity 6000.0.61f1, arm64, il2cpp Release.
//
// With initJni(..., contextType=0) the engine builds its Java Choreographer
// object (libunity+0xa4be9c, "Using Java Choreographer.") and then blocks the
// caller in an unbounded pthread_cond_wait (libunity+0xa4bfe8) until a frame
// callback arrives from Java.  This runtime is Java-free: fake_jni can answer
// the reflection calls but cannot execute Java, so that wait never completes.
// Instructions in libunity's file-backed text mapping cannot be rewritten on
// this OHOS build (mprotect(RW) works but restoring PROT_EXEC fails with
// EPERM, and process_vm_writev//proc/self/mem are denied), so the wait is
// neutralised through the pthread_cond_wait GOT slot instead.

// ---------------------------------------------- pthread_cond_wait interposer ---
// Text rewriting is not possible on this OHOS build, but libunity's PLT calls
// pthread_cond_wait through a GOT slot in the RELRO data segment, which can be
// made writable.  Point that one slot at a wrapper that emulates the Java
// frame callback for the single wait in the Java-Choreographer constructor
// (return address libunity+0xa4bfec) and forwards everything else to the real
// libc function.
//
// The wait's arguments are (&obj+52, &obj+12), so obj = mutex - 12.  obj+232
// holds a 16-byte "state" object whose first word the callback would publish;
// writing a monotonic timestamp there is exactly what the waiter polls for.
constexpr uintptr_t kUnityCondWaitGot = 0x1998418; // PLT 0x1923e70 -> [0x1998000+1048]
constexpr uintptr_t kUnityJavaChoreoWaitCallRet = 0xa4bfec;

typedef int (*CondWaitFn)(void *, void *);
static CondWaitFn g_real_cond_wait = nullptr;

extern "C" __attribute__((noinline)) int silk_song_cond_wait(void *cond,
                                                            void *mutex) {
    void *ra = __builtin_return_address(0);
    if (g_unity_base != nullptr &&
        reinterpret_cast<uintptr_t>(ra) ==
            reinterpret_cast<uintptr_t>(g_unity_base) +
                kUnityJavaChoreoWaitCallRet) {
        const uintptr_t obj = reinterpret_cast<uintptr_t>(mutex) - 12;
        uintptr_t holder = 0;
        memcpy(&holder, reinterpret_cast<void *>(obj + 232), sizeof(holder));
        if (holder >= 0x1000) {
            struct timespec ts {};
            (void)clock_gettime(CLOCK_MONOTONIC, &ts);
            const uint64_t ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
                                static_cast<uint64_t>(ts.tv_nsec);
            memcpy(reinterpret_cast<void *>(holder), &ns, sizeof(ns));
        }
        return 0;
    }
    if (g_real_cond_wait != nullptr) {
        return g_real_cond_wait(cond, mutex);
    }
    return 0;
}

// --------------------------------------------------------- vsync tick source ---
// Unity's frame pacer (libunity+0xa26e54 -> a4625c) waits on a condition
// variable until a global *frame counter* (libunity+0x1a36058) reaches the
// next target.  On Android that counter is advanced by the Choreographer
// frame callback (a462bc).  Java Choreographer mode expects a Java
// HandlerThread to deliver it; NDK mode expects AChoreographer.  Neither
// exists in a Java-free runtime, so run the engine's own frame-tick entry
// from a small timer thread at ~60 Hz.  This is exactly the "vsync arrived"
// signal the engine is waiting for.
constexpr uintptr_t kUnityFrameTickFn = 0xa462bc;

// Unity 6000.0.61f1's display-refresh-rate discovery (libunity+0x86d498,
// reached from the frame pacer at a26d30 when Swappy/Java display info is
// unavailable) reads this cached int32 fps.  It is initialised to -1, and
// when <= 0 the engine falls back to a hardcoded 30.0 fps (fmov s8,#30.0)
// and then waits round(60/30)=2 vsync ticks per frame.  On the Java-free
// OHOS runtime Swappy is not loaded and no Java Display exists, so the cache
// stayed -1; seeding it with the real 60 Hz ticker rate unlocks 60 fps.
constexpr uintptr_t kUnityRefreshRateCache = 0x199fb54;
std::atomic<bool> g_frame_ticker_started{false};
std::atomic<int> g_refresh_reassert_logs{0};

int32_t read_refresh_rate_cache() {
    if (g_unity_base == nullptr) return 0;
    auto *slot = reinterpret_cast<int32_t *>(
        reinterpret_cast<char *>(g_unity_base) + kUnityRefreshRateCache);
    return __atomic_load_n(slot, __ATOMIC_RELAXED);
}

void ensure_refresh_rate_cache(const char *where) {
    if (g_unity_base == nullptr) return;
    auto *slot = reinterpret_cast<int32_t *>(
        reinterpret_cast<char *>(g_unity_base) + kUnityRefreshRateCache);
    int32_t before = __atomic_load_n(slot, __ATOMIC_RELAXED);
    if (before <= 0) {
        __atomic_store_n(slot, 60, __ATOMIC_RELEASE);
        probe_log("B5: refresh-rate cache %s: %d -> %d (unlocks 60 fps pacer)",
                  where, static_cast<int>(before),
                  static_cast<int>(__atomic_load_n(slot, __ATOMIC_RELAXED)));
    }
}

uint64_t mono_ns() {
    struct timespec ts {};
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

// Pin the calling thread to the 10 big cores (mask 0x3ff0 = CPUs 4..13 on the
// MateBook Pro S) and try to raise its scheduling priority.
void pin_thread_to_big_cores(const char *who) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    cpu_set_t set;
    CPU_ZERO(&set);
    if (ncpu >= 14) {
        for (int c = 4; c < 14; ++c) CPU_SET(c, &set);
    } else {
        for (int c = 0; c < (ncpu > 0 ? ncpu : 1); ++c) CPU_SET(c, &set);
    }
    errno = 0;
    int aff_rc = sched_setaffinity(0, sizeof(set), &set);
    int aff_err = errno;
    errno = 0;
    int prio_rc = setpriority(PRIO_PROCESS, 0, -8);
    int prio_err = errno;
    probe_log("sched: %s affinity rc=%d errno=%d nice(-8) rc=%d errno=%d",
              who, aff_rc, aff_err, prio_rc, prio_err);
}

void start_frame_ticker() {
    if (g_frame_ticker_started.exchange(true)) return;
    if (g_unity_base == nullptr) return;
    auto tick = reinterpret_cast<void (*)(uint64_t)>(
        reinterpret_cast<char *>(g_unity_base) + kUnityFrameTickFn);
    std::thread([tick]() {
        pin_thread_to_big_cores("ticker");
        probe_log("B5: frame ticker started (60 Hz absolute -> libunity+0x%lx)",
                  static_cast<unsigned long>(kUnityFrameTickFn));
        ensure_refresh_rate_cache("startup");
        const int64_t step_ns = 16666667LL;
        struct timespec next {};
        (void)clock_gettime(CLOCK_MONOTONIC, &next);
        for (;;) {
            int64_t next_ns = static_cast<int64_t>(next.tv_sec) * 1000000000LL +
                              static_cast<int64_t>(next.tv_nsec) + step_ns;
            next.tv_sec = static_cast<time_t>(next_ns / 1000000000LL);
            next.tv_nsec = static_cast<long>(next_ns % 1000000000LL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, nullptr) ==
                   EINTR) {
            }
            const uint64_t now = mono_ns();
            tick(now);
            // Re-assert only if something reset the cache to an invalid value.
            if (read_refresh_rate_cache() <= 0) {
                ensure_refresh_rate_cache("reassert");
            }
            // If we fell more than two periods behind (e.g. after a stall),
            // resync the deadline instead of firing a burst of ticks.
            const int64_t now_s = static_cast<int64_t>(now);
            if (now_s > next_ns + 2 * step_ns) {
                (void)clock_gettime(CLOCK_MONOTONIC, &next);
            }
        }
    }).detach();
}

void patch_cond_wait_import() {
    if (g_unity_base == nullptr) return;
    uintptr_t slot = reinterpret_cast<uintptr_t>(g_unity_base) + kUnityCondWaitGot;
    uintptr_t orig = 0;
    memcpy(&orig, reinterpret_cast<void *>(slot), sizeof(orig));

    CondWaitFn real = reinterpret_cast<CondWaitFn>(orig);
    Dl_info dli{};
    const bool orig_is_libc =
        orig != 0 && dladdr(reinterpret_cast<void *>(orig), &dli) != 0 &&
        dli.dli_fname != nullptr && strstr(dli.dli_fname, "libunity") == nullptr;
    if (!orig_is_libc) {
        real = reinterpret_cast<CondWaitFn>(dlsym(RTLD_DEFAULT, "pthread_cond_wait"));
        probe_log("PATCH2: GOT slot held %p (%s) — using dlsym %p", (void *)orig,
                  orig_is_libc ? "libc" : "not libc", (void *)real);
    }
    g_real_cond_wait = real;

    const uintptr_t page = slot & ~static_cast<uintptr_t>(0xfff);
    if (mprotect(reinterpret_cast<void *>(page), 0x1000, PROT_READ | PROT_WRITE) != 0) {
        probe_log("PATCH2: mprotect(%p, RW) failed errno=%d", (void *)page, errno);
        return;
    }
    uintptr_t hook = reinterpret_cast<uintptr_t>(&silk_song_cond_wait);
    memcpy(reinterpret_cast<void *>(slot), &hook, sizeof(hook));
    __builtin___clear_cache(reinterpret_cast<char *>(page),
                            reinterpret_cast<char *>(page + 0x1000));
    const int restore = mprotect(reinterpret_cast<void *>(page), 0x1000, PROT_READ);
    uintptr_t verify = 0;
    memcpy(&verify, reinterpret_cast<void *>(slot), sizeof(verify));
    probe_log("PATCH2: pthread_cond_wait GOT @libunity+0x%lx: %p -> %p "
              "(real=%p restore rc=%d errno=%d now=%p %s)",
              static_cast<unsigned long>(kUnityCondWaitGot), (void *)orig,
              (void *)hook, (void *)real, restore, errno, (void *)verify,
              verify == hook ? "active" : "INACTIVE");
}

// --------------------------------------------------------------- M1-B run ---
void run_m1b_probe() {
    if (g_m1b_started.exchange(true)) {
        return;
    }

    const std::string dir = lib_dir();
    ensure_parent_dirs(g_log_path);
    // Start each app run with a clean file and one persistent append fd.
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_parent_dirs_done = true;
        if (g_log_fd >= 0) close(g_log_fd);
        g_log_fd = open(g_log_path.c_str(),
                        O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
        g_sig_log_fd = g_log_fd;
    }
    probe_log("==== M1-B begin: lib dir = %s ====", dir.c_str());
    probe_log("OnSurfaceCreated window=%p size=%llux%llu",
              static_cast<void *>(g_window),
              static_cast<unsigned long long>(g_width),
              static_cast<unsigned long long>(g_height));
    log_lib_dir_listing(dir);

    install_fatal_signal_handlers();
    probe_log("B0: fatal-signal logging armed (SIGSEGV/SIGBUS/SIGILL/SIGABRT/SIGFPE)");

    // ---------------------------------------------------------------- B1 ---
    probe_log("B1: load compatibility shims + libfake_jni.so + libvulkan_shim.so");
    const int gl = RTLD_NOW | RTLD_GLOBAL;
    void *h_bionic  = dlopen_step(dir + "/libbionic_shim.so", gl, "B1.bionic");
    void *h_log     = dlopen_step(dir + "/liblog.so", gl, "B1.log");
    void *h_android = dlopen_step(dir + "/libandroid.so", gl, "B1.android");
    void *h_media   = dlopen_step(dir + "/libmediandk.so", gl, "B1.mediandk");
    void *h_fake    = dlopen_step(dir + "/libfake_jni.so", gl, "B1.fake_jni");
    void *h_vk      = dlopen_step(dir + "/libvulkan.so", RTLD_NOW | RTLD_LOCAL,
                                  "B1.vulkan_shim");
    if (h_bionic == nullptr || h_log == nullptr || h_android == nullptr ||
        h_media == nullptr || h_fake == nullptr || h_vk == nullptr) {
        probe_log("M1B RESULT: FAIL at B1 (a shim did not load)");
        return;
    }

    auto fn_create = reinterpret_cast<FakeJniContext *(*)(const FakeJniConfig *,
                                                          JavaVM *, JNIEnv *)>(
        dlsym(h_fake, "fake_jni_create"));
    auto fn_set_surface = reinterpret_cast<void (*)(jobject, void *)>(
        dlsym(h_fake, "fake_jni_set_surface"));
    auto fn_lookup = reinterpret_cast<void *(*)(const char *, const char *,
                                                const char *)>(
        dlsym(h_fake, "fake_jni_lookup_native"));
    auto fn_stats = reinterpret_cast<void (*)(int *, int *)>(
        dlsym(h_fake, "fake_jni_stats"));
    g_ib_push_key = reinterpret_cast<bool (*)(int32_t, int32_t, int64_t, int32_t)>(
        dlsym(h_fake, "input_bridge_push_key"));
    g_ib_push_mouse = reinterpret_cast<bool (*)(const input_bridge_mouse_input *)>(
        dlsym(h_fake, "input_bridge_push_mouse"));
    g_ib_drain = reinterpret_cast<size_t (*)(input_bridge_event_callback, void *)>(
        dlsym(h_fake, "input_bridge_drain"));
    g_ib_reset = reinterpret_cast<void (*)(void)>(dlsym(h_fake, "input_bridge_reset"));
    probe_log("B1: input_bridge push_key=%p push_mouse=%p drain=%p reset=%p",
              reinterpret_cast<void *>(g_ib_push_key),
              reinterpret_cast<void *>(g_ib_push_mouse),
              reinterpret_cast<void *>(g_ib_drain),
              reinterpret_cast<void *>(g_ib_reset));
    void *shim_gipa = dlsym(h_vk, "vkGetInstanceProcAddr");
    probe_log("B1: fake_jni_create=%p set_surface=%p lookup=%p stats=%p",
              reinterpret_cast<void *>(fn_create),
              reinterpret_cast<void *>(fn_set_surface),
              reinterpret_cast<void *>(fn_lookup),
              reinterpret_cast<void *>(fn_stats));
    probe_log("B1: vkGetInstanceProcAddr(shim)=%p", shim_gipa);
    if (fn_create == nullptr || fn_set_surface == nullptr || fn_lookup == nullptr ||
        fn_stats == nullptr) {
        probe_log("M1B RESULT: FAIL at B1 (libfake_jni.so API missing)");
        return;
    }
    // NOTE: do not dlopen the system libvulkan.so here.  That loads the
    // system library's SONAME "libvulkan.so" into the process before Unity
    // calls dlopen("libvulkan.so"), so Unity would bind to the system loader
    // instead of our shim installed as the HAP's libvulkan.so.

    // Paths handed back to Java, strictly per docs/M2_DEVICE_LAYOUT.md §4.
    // Named locals: fake_jni_create() dupstr()s them, but the pointers must
    // outlive the struct fill-in below.
    const std::string kFilesDir = "/data/storage/el2/base/files";
    const std::string kBundleLibDir = "/data/storage/el1/bundle/libs/arm64";
    std::string p_il2cpp = kBundleLibDir + "/libil2cpp.so";
    std::string p_unity = dir + "/libunity.so";
    std::string p_main = dir + "/libmain.so";
    std::string p_apk = kFilesDir + "/silksong/data.apk";
    std::string p_files = kFilesDir;
    std::string p_cache = "/data/storage/el2/base/cache";
    std::string p_ext = kFilesDir;
    std::string p_obb = kFilesDir + "/obb";
    std::string p_pkg = "com.silksong.ohos";

    FakeJniConfig cfg{};
    cfg.il2cpp_path = p_il2cpp.c_str();
    cfg.unity_path = p_unity.c_str();
    cfg.main_path = p_main.c_str();
    cfg.data_apk_path = p_apk.c_str();
    cfg.native_library_dir = kBundleLibDir.c_str();
    cfg.source_dir = p_apk.c_str();
    cfg.files_dir = p_files.c_str();
    cfg.cache_dir = p_cache.c_str();
    cfg.external_files_dir = p_ext.c_str();
    cfg.obb_dir = p_obb.c_str();
    cfg.package_name = p_pkg.c_str();
    cfg.logger = fake_jni_log_cb;
    probe_log("B1: FakeJniConfig apk=%s il2cpp=%s nativeLibDir=%s",
              cfg.data_apk_path, cfg.il2cpp_path, cfg.native_library_dir);

    JavaVM vm = nullptr;
    JNIEnv env = nullptr;
    FakeJniContext *jni = fn_create(&cfg, &vm, &env);
    if (jni == nullptr || vm == nullptr || env == nullptr) {
        probe_log("M1B RESULT: FAIL at B1 (fake_jni_create returned null)");
        return;
    }
    probe_log("B1: fake JNI ready vm=%p env=%p", reinterpret_cast<void *>(vm),
              reinterpret_cast<void *>(env));

    probe_log("B1: >>> dlopen(libunity.so)");
    void *unity = dlopen_step(p_unity, RTLD_NOW | RTLD_GLOBAL, "B1.unity");
    probe_log("B1: <<< dlopen(libunity.so) returned %p", unity);
    if (unity == nullptr) {
        probe_log("M1B RESULT: FAIL at B1 (libunity.so did not load)");
        return;
    }

    dlerror();
    void *jni_on_load = dlsym(unity, "JNI_OnLoad");
    if (jni_on_load == nullptr) {
        const char *err = dlerror();
        probe_log("B1: dlsym(JNI_OnLoad) FAILED: %s",
                  err != nullptr ? err : "(no dlerror)");
        probe_log("M1B RESULT: FAIL at B1 (JNI_OnLoad not exported)");
        return;
    }
    Dl_info unity_info{};
    if (dladdr(jni_on_load, &unity_info) != 0) {
        g_unity_base = unity_info.dli_fbase;
    }
    probe_log("B1 PASS: libunity base=%p JNI_OnLoad=%p", g_unity_base, jni_on_load);
    patch_cond_wait_import();

    // ---------------------------------------------------------------- B2 ---
    probe_log("B2: >>> JNI_OnLoad(vm=%p, NULL)", reinterpret_cast<void *>(vm));
    const jint version =
        reinterpret_cast<jint (*)(JavaVM)>(jni_on_load)(vm);
    probe_log("B2: <<< JNI_OnLoad returned 0x%08x (%d)", static_cast<unsigned>(version),
              static_cast<int>(version));

    int n_classes = 0;
    int n_methods = 0;
    fn_stats(&n_classes, &n_methods);
    probe_log("B2: RegisterNatives captured %d classes / %d methods", n_classes,
              n_methods);
    if (version == JNI_VERSION_1_6) {
        probe_log("B2 PASS: JNI_OnLoad -> 0x%08x, %d classes / %d methods",
                  static_cast<unsigned>(version), n_classes, n_methods);
    } else {
        probe_log("B2: unexpected JNI version 0x%08x", static_cast<unsigned>(version));
    }

    // ---------------------------------------------------------------- B3 ---
    probe_log("B3: install Vulkan override + initJni");
    if (shim_gipa != nullptr && g_unity_base != nullptr) {
        void **slot = reinterpret_cast<void **>(
            reinterpret_cast<char *>(g_unity_base) + kUnityVkGipaSlot);
        void *previous = *slot;
        *slot = shim_gipa;
        probe_log("B3: libunity+0x%lx vkGetInstanceProcAddr slot: %p -> %p",
                  static_cast<unsigned long>(kUnityVkGipaSlot), previous, shim_gipa);
        {
            // Inspect libunity's gipa hook-list container at +0x1a2c8c0.
            uintptr_t obj_addr = reinterpret_cast<uintptr_t>(g_unity_base) + 0x1a2c8c0;
            void *obj = nullptr;
            memcpy(&obj, reinterpret_cast<void *>(obj_addr), sizeof(void *));
            probe_log("B3: hooklist container ptr=%p", obj);
            if (reinterpret_cast<uintptr_t>(obj) > 0x10000) {
                uintptr_t fields[6] = {};
                memcpy(fields, obj, sizeof(fields));
                probe_log("B3: hooklist fields: %lx %lx %lx %lx %lx %lx",
                          fields[0], fields[1], fields[2], fields[3], fields[4],
                          fields[5]);
                if (fields[2] > 0 && fields[2] < 16 && fields[0] > 0x10000) {
                    for (unsigned long k = 0; k < fields[2]; ++k) {
                        uintptr_t e[3] = {};
                        memcpy(e, reinterpret_cast<void *>(fields[0] + k * 24),
                               sizeof(e));
                        probe_log("B3: hooklist[%lu] = %lx %lx %lx", k, e[0], e[1],
                                  e[2]);
                    }
                }
            }
        }
    } else {
        probe_log("B3: cannot install Vulkan override (shim gipa=%p base=%p)",
                  shim_gipa, g_unity_base);
    }

    void *init_jni = fn_lookup("com/unity3d/player/UnityPlayer", "initJni",
                               "(Landroid/content/Context;I)V");
    if (init_jni == nullptr) {
        init_jni = fn_lookup(nullptr, "initJni", "(Landroid/content/Context;I)V");
    }
    probe_log("B3: initJni fn=%p", init_jni);
    if (init_jni == nullptr) {
        probe_log("B3: SKIP initJni (not present in RegisterNatives capture)");
    } else {
        jclass unity_player = env_find_class(env, "com/unity3d/player/UnityPlayer");
        jobject context = env_alloc_object(env, "android/app/Activity");
        // The last initJni argument is Unity's "context type":
        //   0 = ActivityOrService, 1 = GameActivity.
        // Type 0 is the boot path this probe has always used.  Type 1 makes
        // libunity consult the GameActivity native provider installed by the
        // exported UnityInitialize(), which the androidx GameActivity glue
        // normally supplies; without it a46698 faults on a NULL provider.
        // We stay on type 0 and neutralise the one Java-only wait it
        // introduces through the pthread_cond_wait GOT interposer above.
        constexpr jint kContextTypeActivityOrService = 0;
        probe_log("B3: >>> initJni(env=%p, UnityPlayer=%p, Context=%p, %d [ActivityOrService])",
                  reinterpret_cast<void *>(env), reinterpret_cast<void *>(unity_player),
                  reinterpret_cast<void *>(context), static_cast<int>(kContextTypeActivityOrService));
        reinterpret_cast<void (*)(JNIEnv, jclass, jobject, jint)>(init_jni)(
            env, unity_player, context, kContextTypeActivityOrService);
        probe_log("B3: <<< initJni returned");
    }

    // ---------------------------------------------------------------- B4 ---
    probe_log("B4: nativeRecreateGfxState(0, fake_surface)");
    void *recreate = fn_lookup("com/unity3d/player/UnityPlayerForActivityOrService",
                               "nativeRecreateGfxState", "(ILandroid/view/Surface;)V");
    if (recreate == nullptr) {
        recreate = fn_lookup(nullptr, "nativeRecreateGfxState",
                             "(ILandroid/view/Surface;)V");
    }
    OHNativeWindow *window = nullptr;
    uint64_t surface_w = 0, surface_h = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        window = g_window;
        surface_w = g_width;
        surface_h = g_height;
    }
    probe_log("B4: nativeRecreateGfxState fn=%p OHNativeWindow=%p", recreate,
              static_cast<void *>(window));
    if (recreate == nullptr || window == nullptr) {
        probe_log("B4: SKIP (fn=%p window=%p)", recreate, static_cast<void *>(window));
    } else {
        // M3: 0.5x render scale.  Set the window's buffer geometry before
        // Unity queries ANativeWindow_getWidth/getHeight and creates its
        // swapchain; the composer upscales the smaller buffer to the window.
        auto fn_apply_scale = reinterpret_cast<int32_t (*)(void *, int32_t, int32_t,
                                                           int32_t *, int32_t *)>(
            dlsym(h_android, "silksong_apply_render_scale"));
        if (fn_apply_scale != nullptr && surface_w > 0 && surface_h > 0) {
            int32_t sw = 0, sh = 0;
            int32_t rc = fn_apply_scale(window, static_cast<int32_t>(surface_w),
                                        static_cast<int32_t>(surface_h), &sw, &sh);
            if (rc == 0) {
                g_scaled_w = sw;
                g_scaled_h = sh;
            }
            auto fn_get_scale = reinterpret_cast<float (*)(void)>(
                dlsym(h_android, "silksong_get_render_scale"));
            const float scale_v = fn_get_scale != nullptr ? fn_get_scale() : -1.0f;
            probe_log("B4: render_scale=%.2f window=%llux%llu buffer=%dx%d rc=%d",
                      static_cast<double>(scale_v),
                      static_cast<unsigned long long>(surface_w),
                      static_cast<unsigned long long>(surface_h), sw, sh, rc);
        } else {
            probe_log("B4: render scale skipped (fn=%p size=%llux%llu)",
                      reinterpret_cast<void *>(fn_apply_scale),
                      static_cast<unsigned long long>(surface_w),
                      static_cast<unsigned long long>(surface_h));
        }
        jobject surface = env_alloc_object(env, "android/view/Surface");
        probe_log("B4: registering surface token %p -> OHNativeWindow %p",
                  reinterpret_cast<void *>(surface), static_cast<void *>(window));
        fn_set_surface(surface, window);
        probe_log("B4: >>> nativeRecreateGfxState(env=%p, thiz=NULL, displayId=0, "
                  "surface=%p)", reinterpret_cast<void *>(env),
                  reinterpret_cast<void *>(surface));
        reinterpret_cast<void (*)(JNIEnv, jobject, jint, jobject)>(recreate)(
            env, nullptr, 0, surface);
        probe_log("B4: <<< nativeRecreateGfxState returned");
    }

    // ---------------------------------------------------------------- B5 ---
    // Best-effort: drive the player loop the way PlayerActivity does.  With no
    // libil2cpp.so / data.apk staged yet, the expected outcome is either a
    // graceful stop ("Failed to load Il2CPP.") or a logged fault; this locates
    // the exact next blocker and gives the renderer a chance to init Vulkan.
    probe_log("B5: drive player loop (best effort)");
    void *focus = fn_lookup(nullptr, "nativeFocusChanged", "(Z)V");
    void *resume = fn_lookup(nullptr, "nativeResume", "()V");
    void *render = fn_lookup(nullptr, "nativeRender", "()Z");
    void *inject_event = fn_lookup("com/unity3d/player/UnityPlayer",
                                   "nativeInjectEvent",
                                   "(Landroid/view/InputEvent;)Z");
    if (inject_event == nullptr) {
        inject_event = fn_lookup(nullptr, "nativeInjectEvent",
                                 "(Landroid/view/InputEvent;)Z");
    }
    probe_log("B5: nativeFocusChanged=%p nativeResume=%p nativeRender=%p "
              "nativeInjectEvent=%p", focus, resume, render, inject_event);
    if (focus != nullptr) {
        probe_log("B5: >>> nativeFocusChanged(true)");
        reinterpret_cast<void (*)(JNIEnv, jobject, jboolean)>(focus)(
            env, nullptr, JNI_TRUE);
        probe_log("B5: <<< nativeFocusChanged returned");
    }
    if (resume != nullptr) {
        probe_log("B5: >>> nativeResume()");
        reinterpret_cast<void (*)(JNIEnv, jobject)>(resume)(env, nullptr);
        probe_log("B5: <<< nativeResume returned");
    }
    if (render != nullptr) {
        // Dedicated render thread: continuously pump nativeRender() like
        // PlayerActivity's main loop does.  Input events are drained from the
        // input_bridge queue immediately before each nativeRender() call.
        JNIEnv render_env = env;
        void *render_fn = render;
        void *inject_fn = inject_event;
        ensure_refresh_rate_cache("pre-ticker");
        start_frame_ticker();
        probe_log("B5: starting dedicated nativeRender thread");
        std::thread([render_env, render_fn, inject_fn]() mutable {
            static char alt_stack[64 * 1024];
            stack_t ss{};
            ss.ss_sp = alt_stack;
            ss.ss_size = sizeof(alt_stack);
            (void)sigaltstack(&ss, nullptr);
            pin_thread_to_big_cores("render");
            g_render_tid.store(static_cast<long>(syscall(SYS_gettid)));
            g_render_pthread.store(
                static_cast<unsigned long>(pthread_self()));
            g_render_thread_started.store(true);
            probe_log("B5: render thread started tid=%ld",
                      static_cast<long>(syscall(SYS_gettid)));
            struct InputDrainCtx {
                JNIEnv *env;
                void *fn;
            };
            InputDrainCtx drain_ctx{&render_env, inject_fn};
            auto inject_cb = [](void *user, void *event_jobject) {
                auto *c = static_cast<InputDrainCtx *>(user);
                if (c->fn == nullptr || c->env == nullptr) return;
                reinterpret_cast<jboolean (*)(JNIEnv, jobject, jobject)>(c->fn)(
                    *c->env, nullptr, static_cast<jobject>(event_jobject));
            };
            uint64_t frame = 0;
            const uint64_t start_ns = mono_ns();
            uint64_t report_ns = start_ns;
            uint64_t render_ns_acc = 0;
            uint64_t report_frames = 0;
            for (;;) {
                ++frame;
                if (inject_fn != nullptr && g_ib_drain != nullptr) {
                    g_ib_drain(inject_cb, &drain_ctx);
                }
                const uint64_t r0 = mono_ns();
                const jboolean keep =
                    reinterpret_cast<jboolean (*)(JNIEnv, jobject)>(render_fn)(
                        render_env, nullptr);
                const uint64_t r1 = mono_ns();
                g_render_frames.store(static_cast<long long>(frame));
                render_ns_acc += r1 - r0;
                ++report_frames;
                if (report_frames >= 120 || frame == 1) {
                    const uint64_t now_ns = mono_ns();
                    const double elapsed_ms =
                        static_cast<double>(now_ns - report_ns) / 1e6;
                    const double avg_render_ms =
                        static_cast<double>(render_ns_acc) /
                        (1e6 * static_cast<double>(report_frames));
                    const double fps =
                        elapsed_ms > 0.0
                            ? 1000.0 * static_cast<double>(report_frames) / elapsed_ms
                            : 0.0;
                    const double up_s =
                        static_cast<double>(now_ns - start_ns) / 1e9;
                    probe_log("B5: frame #%llu t=%.1fs fps=%.1f "
                              "avg_render=%.2fms avg_frame=%.2fms",
                              static_cast<unsigned long long>(frame), up_s, fps,
                              avg_render_ms,
                              elapsed_ms / static_cast<double>(report_frames));
                    report_ns = now_ns;
                    render_ns_acc = 0;
                    report_frames = 0;
                }
                if (!keep) {
                    probe_log("B5: nativeRender returned false at frame #%llu",
                              static_cast<unsigned long long>(frame));
                    break;
                }
            }
        }).detach();
        // Stall watchdog: if nativeRender() does not return for ~6 s, ask the
        // UnityMain thread (SIGUSR1) to dump its frame-pointer backtrace.  A
        // blocked frame otherwise looks identical to a dead app in the log.
        std::thread([]() {
            long long last = -1;
            int stalls = 0;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(2));
                if (!g_render_thread_started.load()) continue;
                const long long now = g_render_frames.load();
                if (now != last) {
                    last = now;
                    stalls = 0;
                    continue;
                }
                if (++stalls != 3) continue;
                if (g_stack_dumps.fetch_add(1) < 4) {
                    const long tid = g_render_tid.load();
                    probe_log("B5: WATCHDOG no frame progress for ~6s "
                              "(completed=%lld, tid=%ld) — dumping stack",
                              now, tid);
                    pthread_kill(
                        reinterpret_cast<pthread_t>(g_render_pthread.load()),
                        SIGUSR1);
                }
            }
        }).detach();
        // Diagnostic startup watcher: opt-in via a marker file only, so the
        // release path does not re-read /proc/self/maps every 120 ms.
        if (access("/data/storage/el2/base/files/silksong/debug_watchdog",
                   F_OK) == 0) {
        std::thread([]() {
            std::vector<std::string> last;
            for (int i = 0; i < 25; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
                void *cur = current_signal_handler(SIGSEGV);
                if (cur != reinterpret_cast<void *>(fatal_signal_handler)) {
                    probe_log("B5: SIGSEGV handler now %p (ours %p), re-arming",
                              cur, reinterpret_cast<void *>(fatal_signal_handler));
                    install_fatal_signal_handlers();
                }
                std::vector<std::string> snap = snapshot_maps();
                if (snap != last) {
                    probe_log("B5: module map update #%d (%zu modules)", i,
                              snap.size());
                    for (const auto &line : snap) {
                        probe_log("%s", line.c_str());
                    }
                    last = snap;
                }
            }
        }).detach();
        }
    } else {
        probe_log("B5: nativeRender not registered");
    }

    probe_log("M1B RESULT: COMPLETE through B5 (JNI_OnLoad=0x%08x, %d classes/%d methods)",
              static_cast<unsigned>(version), n_classes, n_methods);
}

void OnSurfaceCreated(OH_NativeXComponent *component, void *window) {
    uint64_t width = 0;
    uint64_t height = 0;
    const int32_t size_rc = OH_NativeXComponent_GetXComponentSize(component, window, &width, &height);

    char id[OH_XCOMPONENT_ID_LEN_MAX + 1] = {};
    uint64_t id_len = OH_XCOMPONENT_ID_LEN_MAX + 1;
    const int32_t id_rc = OH_NativeXComponent_GetXComponentId(component, id, &id_len);

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_window = static_cast<OHNativeWindow *>(window);
        g_width = width;
        g_height = height;
        char status[256];
        snprintf(status, sizeof(status), "surface created id=%s window=%p %llux%llu",
                 id, static_cast<void *>(window),
                 static_cast<unsigned long long>(width),
                 static_cast<unsigned long long>(height));
        g_status = status;
    }

    probe_log("OnSurfaceCreated id=%s id_rc=%d component=%p window=%p size=%llux%llu size_rc=%d",
              id, id_rc, static_cast<void *>(component), window,
              static_cast<unsigned long long>(width),
              static_cast<unsigned long long>(height), size_rc);
    run_m1b_probe();
}

void OnSurfaceChanged(OH_NativeXComponent *component, void *window) {
    uint64_t width = 0;
    uint64_t height = 0;
    OH_NativeXComponent_GetXComponentSize(component, window, &width, &height);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_window = static_cast<OHNativeWindow *>(window);
        g_width = width;
        g_height = height;
        char status[256];
        snprintf(status, sizeof(status), "surface changed window=%p %llux%llu",
                 static_cast<void *>(window),
                 static_cast<unsigned long long>(width),
                 static_cast<unsigned long long>(height));
        g_status = status;
    }
    probe_log("OnSurfaceChanged window=%p size=%llux%llu",
              window, static_cast<unsigned long long>(width),
              static_cast<unsigned long long>(height));
}

void OnSurfaceDestroyed(OH_NativeXComponent *component, void *window) {
    (void)component;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_window = nullptr;
        g_status = "surface destroyed";
    }
    probe_log("OnSurfaceDestroyed window=%p", window);
}

// ---------------------------------------------------------- input bridge ---
// XComponent callbacks run on the UI thread and only enqueue into
// input_bridge (thread-safe); the render thread drains the queue and calls
// UnityPlayer.nativeInjectEvent before each nativeRender().
void OnMouseEvent(OH_NativeXComponent *component, void *window) {
    if (g_ib_push_mouse == nullptr) return;
    OH_NativeXComponent_MouseEvent me{};
    if (OH_NativeXComponent_GetMouseEvent(component, window, &me) !=
        OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return;
    }
    input_bridge_mouse_input ev{};
    float sx = 1.0f;
    float sy = 1.0f;
    if (g_scaled_w > 0 && g_scaled_h > 0 && g_width > 0 && g_height > 0) {
        sx = static_cast<float>(g_scaled_w) / static_cast<float>(g_width);
        sy = static_cast<float>(g_scaled_h) / static_cast<float>(g_height);
    }
    ev.x = me.x * sx;
    ev.y = me.y * sy;
    ev.button = static_cast<int32_t>(me.button);
    ev.timestamp_ns = me.timestamp;
    switch (me.action) {
        case OH_NATIVEXCOMPONENT_MOUSE_PRESS:
            ev.action = INPUT_BRIDGE_MOUSE_DOWN;
            break;
        case OH_NATIVEXCOMPONENT_MOUSE_RELEASE:
            ev.action = INPUT_BRIDGE_MOUSE_UP;
            break;
        case OH_NATIVEXCOMPONENT_MOUSE_MOVE:
            ev.action = INPUT_BRIDGE_MOUSE_MOVE;
            break;
        case OH_NATIVEXCOMPONENT_MOUSE_CANCEL:
            ev.action = INPUT_BRIDGE_MOUSE_CANCEL;
            break;
        default:
            return;
    }
    const bool pushed = g_ib_push_mouse(&ev);
    if (ev.action != INPUT_BRIDGE_MOUSE_MOVE) {
        probe_log("input: mouse action=%d x=%.1f y=%.1f button=%d pushed=%d",
                  static_cast<int>(ev.action), static_cast<double>(ev.x),
                  static_cast<double>(ev.y), ev.button, pushed ? 1 : 0);
    }
}

void OnHoverEvent(OH_NativeXComponent *component, bool isHover) {
    (void)component;
    (void)isHover;
}

void OnKeyEvent(OH_NativeXComponent *component, void *window) {
    (void)window;
    OH_NativeXComponent_KeyEvent *ke = nullptr;
    if (OH_NativeXComponent_GetKeyEvent(component, &ke) !=
            OH_NATIVEXCOMPONENT_RESULT_SUCCESS ||
        ke == nullptr) {
        return;
    }
    OH_NativeXComponent_KeyAction action = OH_NATIVEXCOMPONENT_KEY_ACTION_UNKNOWN;
    OH_NativeXComponent_KeyCode code =
        static_cast<OH_NativeXComponent_KeyCode>(0);
    OH_NativeXComponent_EventSourceType source =
        OH_NATIVEXCOMPONENT_SOURCE_TYPE_UNKNOWN;
    int64_t timestamp_ns = 0;
    OH_NativeXComponent_GetKeyEventAction(ke, &action);
    OH_NativeXComponent_GetKeyEventCode(ke, &code);
    OH_NativeXComponent_GetKeyEventSourceType(ke, &source);
    OH_NativeXComponent_GetKeyEventTimestamp(ke, &timestamp_ns);
    if (action != OH_NATIVEXCOMPONENT_KEY_ACTION_DOWN &&
        action != OH_NATIVEXCOMPONENT_KEY_ACTION_UP) {
        return;
    }
    const bool pushed =
        g_ib_push_key != nullptr
            ? g_ib_push_key(static_cast<int32_t>(code),
                            static_cast<int32_t>(action), timestamp_ns,
                            static_cast<int32_t>(source))
            : false;
    probe_log("input: key code=%d action=%d src=%d pushed=%d",
              static_cast<int>(code), static_cast<int>(action),
              static_cast<int>(source), pushed ? 1 : 0);
}

void OnBlurEvent(OH_NativeXComponent *component, void *window) {
    (void)component;
    (void)window;
    if (g_ib_reset != nullptr) {
        g_ib_reset();
        probe_log("input: blur -> input_bridge_reset");
    }
}

OH_NativeXComponent_Callback g_callbacks;
OH_NativeXComponent_MouseEvent_Callback g_mouse_callbacks;

napi_value Init(napi_env env, napi_value exports) {
    g_callbacks.OnSurfaceCreated = OnSurfaceCreated;
    g_callbacks.OnSurfaceChanged = OnSurfaceChanged;
    g_callbacks.OnSurfaceDestroyed = OnSurfaceDestroyed;
    g_mouse_callbacks.DispatchMouseEvent = OnMouseEvent;
    g_mouse_callbacks.DispatchHoverEvent = OnHoverEvent;

    napi_value xcomponent_obj = nullptr;
    if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &xcomponent_obj) != napi_ok ||
        xcomponent_obj == nullptr) {
        probe_log("Init: exports has no %s (module was imported by ArkTS before "
                  "the XComponent loaded it?)", OH_NATIVE_XCOMPONENT_OBJ);
        return exports;
    }

    void *native = nullptr;
    if (napi_unwrap(env, xcomponent_obj, &native) != napi_ok || native == nullptr) {
        probe_log("Init: napi_unwrap of %s failed", OH_NATIVE_XCOMPONENT_OBJ);
        return exports;
    }

    auto *component = static_cast<OH_NativeXComponent *>(native);
    char id[OH_XCOMPONENT_ID_LEN_MAX + 1] = {};
    uint64_t id_len = OH_XCOMPONENT_ID_LEN_MAX + 1;
    OH_NativeXComponent_GetXComponentId(component, id, &id_len);
    const int32_t rc = OH_NativeXComponent_RegisterCallback(component, &g_callbacks);
    const int32_t mouse_rc =
        OH_NativeXComponent_RegisterMouseEventCallback(component, &g_mouse_callbacks);
    const int32_t key_rc =
        OH_NativeXComponent_RegisterKeyEventCallback(component, OnKeyEvent);
    const int32_t blur_rc =
        OH_NativeXComponent_RegisterBlurEventCallback(component, OnBlurEvent);
    probe_log("Init: XComponent id=%s register_callback_rc=%d mouse_rc=%d "
              "key_rc=%d blur_rc=%d", id, rc, mouse_rc, key_rc, blur_rc);
    return exports;
}

napi_module g_entry_module = {
    1,          // nm_version
    0,          // nm_flags
    nullptr,    // nm_filename
    Init,       // nm_register_func
    "entry",    // nm_modname
    nullptr,    // nm_priv
    {nullptr, nullptr, nullptr, nullptr},
};

}  // namespace

// ArkUI loads libentry.so when it creates the XComponent that names it.
extern "C" __attribute__((constructor)) void RegisterEntryModule(void) {
    napi_module_register(&g_entry_module);
}
