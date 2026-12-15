/*
 * android_shim.c -> libandroid_shim.so
 *
 * OpenHarmony implementation of the Android NDK libandroid.so surface
 * imported by Unity 6000.0.61f1 ARM64 libunity.so:
 *
 *   ANativeWindow_*   (7)  -> wrapped around OHNativeWindow
 *   ALooper_*         (8)  -> implemented with epoll(2) + eventfd(2)
 *   AChoreographer_*  (3)  -> frame callbacks driven at the OH_NativeVSync
 *                            period (timer fallback, see notes below)
 *   ASensor*          (15) -> clean stubs (no sensor hardware exposure)
 *
 * Link: -lnative_window -lnative_vsync
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <native_buffer/buffer_common.h>
#include <native_vsync/native_vsync.h>
#include <native_window/external_window.h>

#include "android_compat.h"

/* ================================================================== */
/* Render scale (M3: 0.5x buffer geometry)                            */
/* ================================================================== */

/*
 * Unity sizes its Vulkan swapchain from ANativeWindow_getWidth/getHeight.
 * Setting the window's buffer geometry to a smaller, 16-pixel aligned size
 * makes the engine render fewer pixels while HarmonyOS' composer upscales
 * the buffer to the full XComponent surface.  The scale factor is read from
 * /data/storage/el2/base/files/silksong/render_scale.txt (default 0.5,
 * clamped to [0.25, 1.0]); the result is capped at 1280x720.
 */
#define SILKSONG_RENDER_SCALE_PATH \
    "/data/storage/el2/base/files/silksong/render_scale.txt"

static pthread_mutex_t g_render_scale_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_render_scale_loaded = 0;
static float g_render_scale = 0.5f;
static int g_scale_active = 0;
static int32_t g_win_w = 0;
static int32_t g_win_h = 0;
static int32_t g_scaled_w = 0;
static int32_t g_scaled_h = 0;

static void render_scale_load_locked(void)
{
    if (g_render_scale_loaded) {
        return;
    }
    g_render_scale_loaded = 1;
    g_render_scale = 0.5f;
    int fd = open(SILKSONG_RENDER_SCALE_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    char buf[64];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return;
    }
    buf[n] = '\0';
    char *end = NULL;
    float v = (float)strtod(buf, &end);
    if (end == buf || !(v == v) || v <= 0.0f) {
        return;
    }
    if (v < 0.25f) v = 0.25f;
    if (v > 1.0f) v = 1.0f;
    g_render_scale = v;
}

static void render_scale_compute(int32_t ww, int32_t wh, float scale,
                                 int32_t *ow, int32_t *oh)
{
    double w = (double)ww * (double)scale;
    double h = (double)wh * (double)scale;
    if (w < 1.0) w = 1.0;
    if (h < 1.0) h = 1.0;
    double f = 1.0;
    if (w > 1280.0) f = 1280.0 / w;
    if (h > 720.0) {
        double fh = 720.0 / h;
        if (fh < f) f = fh;
    }
    w *= f;
    h *= f;
    int32_t sw = (int32_t)w;
    int32_t sh = (int32_t)h;
    sw = sw > 16 ? (sw / 16) * 16 : 16;
    sh = sh > 16 ? (sh / 16) * 16 : 16;
    *ow = sw;
    *oh = sh;
}

/* Apply render scaling to an OHNativeWindow.  Exported for libentry.so. */
int32_t silksong_apply_render_scale(void *window, int32_t window_w,
                                    int32_t window_h, int32_t *out_w,
                                    int32_t *out_h)
{
    if (window == NULL || window_w <= 0 || window_h <= 0) {
        return -1;
    }
    pthread_mutex_lock(&g_render_scale_lock);
    render_scale_load_locked();
    int32_t sw = 0, sh = 0;
    render_scale_compute(window_w, window_h, g_render_scale, &sw, &sh);
    int32_t rc = OH_NativeWindow_NativeWindowHandleOpt(
        (OHNativeWindow *)window, SET_BUFFER_GEOMETRY, sw, sh);
    if (rc == 0) {
        g_win_w = window_w;
        g_win_h = window_h;
        g_scaled_w = sw;
        g_scaled_h = sh;
        g_scale_active = 1;
    } else {
        g_scale_active = 0;
        g_scaled_w = 0;
        g_scaled_h = 0;
    }
    if (out_w != NULL) *out_w = sw;
    if (out_h != NULL) *out_h = sh;
    pthread_mutex_unlock(&g_render_scale_lock);
    return rc;
}

/* Scaled surface dimensions for DisplayMetrics / callers. Returns 0 on ok. */
int32_t silksong_get_scaled_dims(int32_t *out_w, int32_t *out_h)
{
    int32_t rc = -1;
    pthread_mutex_lock(&g_render_scale_lock);
    if (g_scale_active && g_scaled_w > 0 && g_scaled_h > 0) {
        if (out_w != NULL) *out_w = g_scaled_w;
        if (out_h != NULL) *out_h = g_scaled_h;
        rc = 0;
    }
    pthread_mutex_unlock(&g_render_scale_lock);
    return rc;
}

float silksong_get_render_scale(void)
{
    pthread_mutex_lock(&g_render_scale_lock);
    render_scale_load_locked();
    float v = g_render_scale;
    pthread_mutex_unlock(&g_render_scale_lock);
    return v;
}

/* ================================================================== */
/* ANativeWindow                                                      */
/* ================================================================== */

/*
 * An ANativeWindow* handed back by these shims is an OHNativeWindow*.
 * Unity treats the type as opaque and only ever routes it through the
 * functions below, so the pointer identity is preserved end to end.
 */

void ANativeWindow_acquire(ANativeWindow *window)
{
    if (window != NULL) {
        (void)OH_NativeWindow_NativeObjectReference((void *)window);
    }
}

void ANativeWindow_release(ANativeWindow *window)
{
    if (window != NULL) {
        (void)OH_NativeWindow_NativeObjectUnreference((void *)window);
    }
}

int32_t ANativeWindow_getWidth(ANativeWindow *window)
{
    if (window == NULL) {
        return -1;
    }
    pthread_mutex_lock(&g_render_scale_lock);
    if (g_scale_active && g_scaled_w > 0) {
        int32_t sw = g_scaled_w;
        pthread_mutex_unlock(&g_render_scale_lock);
        return sw;
    }
    pthread_mutex_unlock(&g_render_scale_lock);
    /* GET_BUFFER_GEOMETRY writes height then width (see external_window.h). */
    int32_t height = 0;
    int32_t width = 0;
    int32_t rc = OH_NativeWindow_NativeWindowHandleOpt(
        (OHNativeWindow *)window, GET_BUFFER_GEOMETRY, &height, &width);
    return rc == 0 ? width : -1;
}

int32_t ANativeWindow_getHeight(ANativeWindow *window)
{
    if (window == NULL) {
        return -1;
    }
    pthread_mutex_lock(&g_render_scale_lock);
    if (g_scale_active && g_scaled_h > 0) {
        int32_t sh = g_scaled_h;
        pthread_mutex_unlock(&g_render_scale_lock);
        return sh;
    }
    pthread_mutex_unlock(&g_render_scale_lock);
    int32_t height = 0;
    int32_t width = 0;
    int32_t rc = OH_NativeWindow_NativeWindowHandleOpt(
        (OHNativeWindow *)window, GET_BUFFER_GEOMETRY, &height, &width);
    return rc == 0 ? height : -1;
}

/* Android WINDOW_FORMAT_* -> OHOS OH_NativeBuffer_Format. */
static int32_t shim_map_pixel_format(int32_t android_format)
{
    switch (android_format) {
        case WINDOW_FORMAT_RGBA_8888:
            return NATIVEBUFFER_PIXEL_FMT_RGBA_8888;
        case WINDOW_FORMAT_RGBX_8888:
            return NATIVEBUFFER_PIXEL_FMT_RGBX_8888;
        case WINDOW_FORMAT_RGB_565:
            return NATIVEBUFFER_PIXEL_FMT_RGB_565;
        case 3: /* WINDOW_FORMAT_RGB_888 */
            return NATIVEBUFFER_PIXEL_FMT_RGB_888;
        default:
            return -1;
    }
}

int32_t ANativeWindow_setBuffersGeometry(ANativeWindow *window, int32_t width,
                                         int32_t height, int32_t format)
{
    if (window == NULL) {
        return -1;
    }
    pthread_mutex_lock(&g_render_scale_lock);
    if (g_scale_active && width == g_win_w && height == g_win_h) {
        width = g_scaled_w;
        height = g_scaled_h;
    }
    pthread_mutex_unlock(&g_render_scale_lock);
    int32_t rc = OH_NativeWindow_NativeWindowHandleOpt(
        (OHNativeWindow *)window, SET_BUFFER_GEOMETRY, width, height);
    if (rc == 0) {
        int32_t oh_format = shim_map_pixel_format(format);
        if (oh_format >= 0) {
            (void)OH_NativeWindow_NativeWindowHandleOpt(
                (OHNativeWindow *)window, SET_FORMAT, oh_format);
        }
    }
    return rc;
}

/*
 * Java Surface bridge (M1-B).
 *
 * libunity's nativeRecreateGfxState(displayId, Surface) calls
 * ANativeWindow_fromSurface(env, java_surface) and hands the result to its
 * render system (docs/UNITY_BOOT_AND_VULKAN.md §5.3).  There is no Java
 * Surface on OpenHarmony, so the host registers the real XComponent
 * OHNativeWindow* with libfake_jni.so (fake_jni_set_surface) and that library
 * exports silksong_anative_window_from_surface().  We resolve it through a
 * weak reference (or dlsym(RTLD_DEFAULT) when libfake_jni.so is merely
 * RTLD_GLOBAL) and return the OHNativeWindow passthrough.
 *
 * Unity releases this reference right after the render system stores the
 * window (libunity+0xa55db8), so take a reference here to balance it; the
 * XComponent/ArkUI keeps its own reference for the surface's lifetime.
 */
typedef void *(*silksong_from_surface_fn)(void *env, void *surface);

extern void *silksong_anative_window_from_surface(void *env, void *surface)
    __attribute__((weak));

static silksong_from_surface_fn resolve_from_surface(void)
{
    if (silksong_anative_window_from_surface != NULL) {
        return silksong_anative_window_from_surface;
    }
    static silksong_from_surface_fn cached;
    static int resolved;
    if (!resolved) {
        resolved = 1;
        cached = (silksong_from_surface_fn)dlsym(
            RTLD_DEFAULT, "silksong_anative_window_from_surface");
    }
    return cached;
}

ANativeWindow *ANativeWindow_fromSurface(void *env, void *surface)
{
    if (surface == NULL) {
        return NULL;
    }
    silksong_from_surface_fn fn = resolve_from_surface();
    if (fn == NULL) {
        return NULL;
    }
    ANativeWindow *window = (ANativeWindow *)fn(env, surface);
    if (window != NULL) {
        (void)OH_NativeWindow_NativeObjectReference((void *)window);
    }
    return window;
}

void *ANativeWindow_toSurface(void *env, ANativeWindow *window)
{
    (void)env;
    (void)window;
    return NULL;
}

/* ================================================================== */
/* ALooper                                                            */
/* ================================================================== */

struct fd_entry {
    struct fd_entry *next;
    int fd;
    int ident;
    int events;
    ALooper_callbackFunc callback;
    void *data;
};

struct ALooper {
    int epfd;
    int wakefd;
    int refcount;
    pthread_mutex_t lock;
    struct fd_entry *entries;
};

/* One looper per thread, mirroring android/looper.h semantics. */
static __thread ALooper *tls_looper;

static uint32_t shim_to_epoll(int events)
{
    uint32_t e = 0;
    if (events & ALOOPER_EVENT_INPUT) {
        e |= EPOLLIN;
    }
    if (events & ALOOPER_EVENT_OUTPUT) {
        e |= EPOLLOUT;
    }
    return e;
}

static int shim_from_epoll(uint32_t events)
{
    int e = 0;
    if (events & (EPOLLIN | EPOLLPRI)) {
        e |= ALOOPER_EVENT_INPUT;
    }
    if (events & EPOLLOUT) {
        e |= ALOOPER_EVENT_OUTPUT;
    }
    if (events & EPOLLERR) {
        e |= ALOOPER_EVENT_ERROR;
    }
    if (events & (EPOLLHUP | EPOLLRDHUP)) {
        e |= ALOOPER_EVENT_HANGUP;
    }
    return e;
}

int ALooper_removeFd(ALooper *looper, int fd);

static struct fd_entry *shim_find_entry(ALooper *looper, int fd)
{
    for (struct fd_entry *e = looper->entries; e != NULL; e = e->next) {
        if (e->fd == fd) {
            return e;
        }
    }
    return NULL;
}

static void shim_looper_destroy(ALooper *looper)
{
    struct fd_entry *e = looper->entries;
    while (e != NULL) {
        struct fd_entry *next = e->next;
        free(e);
        e = next;
    }
    if (looper->epfd >= 0) {
        close(looper->epfd);
    }
    if (looper->wakefd >= 0) {
        close(looper->wakefd);
    }
    pthread_mutex_destroy(&looper->lock);
    free(looper);
}

ALooper *ALooper_prepare(int opts)
{
    (void)opts;
    if (tls_looper != NULL) {
        __atomic_add_fetch(&tls_looper->refcount, 1, __ATOMIC_RELAXED);
        return tls_looper;
    }

    ALooper *looper = (ALooper *)calloc(1, sizeof(*looper));
    if (looper == NULL) {
        return NULL;
    }
    looper->epfd = epoll_create1(EPOLL_CLOEXEC);
    looper->wakefd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (looper->epfd < 0 || looper->wakefd < 0) {
        if (looper->epfd >= 0) {
            close(looper->epfd);
        }
        if (looper->wakefd >= 0) {
            close(looper->wakefd);
        }
        free(looper);
        return NULL;
    }
    pthread_mutex_init(&looper->lock, NULL);
    looper->refcount = 1;

    /* The wake eventfd is registered with data.ptr == NULL as a marker. */
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = NULL;
    (void)epoll_ctl(looper->epfd, EPOLL_CTL_ADD, looper->wakefd, &ev);

    tls_looper = looper;
    return looper;
}

ALooper *ALooper_forThread(void)
{
    /* On Android every UI thread has gone through ALooper_prepare() inside
     * the framework (ActivityThread), so ALooper_forThread() never returns
     * NULL there.  Unity's player relies on that: libunity+0xa52ac4 calls
     * ALooper_forThread() once, caches the result in a global, and logs
     * "Couldn't retrieve native ALooper for UI thread." when it is NULL.
     * The cached pointer is then dereferenced unconditionally later
     * (libunity+0xa52874, fault addr 0xe8) on the nativeRender thread.
     *
     * The host drives nativeRender() from a thread it created itself, and
     * nothing in the engine calls ALooper_prepare() first, so lazily create
     * the per-thread looper here to match Android.  ALooper_prepare() only
     * allocates when TLS is empty, so this does not disturb Unity's own
     * prepare/acquire bookkeeping. */
    if (tls_looper == NULL) {
        (void)ALooper_prepare(0);
    }
    return tls_looper;
}

void ALooper_acquire(ALooper *looper)
{
    if (looper != NULL) {
        __atomic_add_fetch(&looper->refcount, 1, __ATOMIC_RELAXED);
    }
}

void ALooper_release(ALooper *looper)
{
    if (looper == NULL) {
        return;
    }
    int prev = __atomic_sub_fetch(&looper->refcount, 1, __ATOMIC_ACQ_REL);
    if (prev == 0) {
        if (tls_looper == looper) {
            tls_looper = NULL;
        }
        shim_looper_destroy(looper);
    }
}

int ALooper_addFd(ALooper *looper, int fd, int ident, int events,
                  ALooper_callbackFunc callback, void *data)
{
    if (looper == NULL || fd < 0) {
        return -1;
    }
    if (events == 0 || (events & ALOOPER_EVENT_INVALID)) {
        return ALooper_removeFd(looper, fd);
    }

    pthread_mutex_lock(&looper->lock);
    struct fd_entry *e = shim_find_entry(looper, fd);
    if (e != NULL) {
        /* Re-registration: update in place. */
        e->ident = ident;
        e->events = events;
        e->callback = callback;
        e->data = data;
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = shim_to_epoll(events);
        ev.data.ptr = e;
        int rc = epoll_ctl(looper->epfd, EPOLL_CTL_MOD, fd, &ev);
        pthread_mutex_unlock(&looper->lock);
        return rc == 0 ? 1 : -1;
    }

    e = (struct fd_entry *)calloc(1, sizeof(*e));
    if (e == NULL) {
        pthread_mutex_unlock(&looper->lock);
        return -1;
    }
    e->fd = fd;
    e->ident = ident;
    e->events = events;
    e->callback = callback;
    e->data = data;

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = shim_to_epoll(events);
    ev.data.ptr = e;
    if (epoll_ctl(looper->epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
        free(e);
        pthread_mutex_unlock(&looper->lock);
        return -1;
    }
    e->next = looper->entries;
    looper->entries = e;
    pthread_mutex_unlock(&looper->lock);
    return 1;
}

int ALooper_removeFd(ALooper *looper, int fd)
{
    if (looper == NULL || fd < 0) {
        return -1;
    }
    pthread_mutex_lock(&looper->lock);
    struct fd_entry **link = &looper->entries;
    struct fd_entry *found = NULL;
    while (*link != NULL) {
        if ((*link)->fd == fd) {
            found = *link;
            *link = found->next;
            break;
        }
        link = &(*link)->next;
    }
    if (found != NULL) {
        (void)epoll_ctl(looper->epfd, EPOLL_CTL_DEL, fd, NULL);
    }
    pthread_mutex_unlock(&looper->lock);

    if (found == NULL) {
        return -1;
    }
    free(found);
    return 1;
}

void ALooper_wake(ALooper *looper)
{
    if (looper == NULL) {
        return;
    }
    uint64_t one = 1;
    ssize_t n = write(looper->wakefd, &one, sizeof(one));
    (void)n; /* EAGAIN means the counter is already non-zero: already awake. */
}

int ALooper_pollOnce(ALooper *looper, int timeoutMillis, int *outFd,
                     int *outEvents, void **outData)
{
    if (looper == NULL) {
        return ALOOPER_POLL_ERROR;
    }

    struct epoll_event events[16];
    int n;
    do {
        n = epoll_wait(looper->epfd, events, 16, timeoutMillis);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        return ALOOPER_POLL_ERROR;
    }
    if (n == 0) {
        return ALOOPER_POLL_TIMEOUT;
    }

    int sawCallback = 0;
    for (int i = 0; i < n; ++i) {
        if (events[i].data.ptr == NULL) {
            /* Wake event. */
            uint64_t value;
            while (read(looper->wakefd, &value, sizeof(value)) > 0) {
                /* drain the eventfd counter */
            }
            if (outFd != NULL) {
                *outFd = -1;
            }
            if (outEvents != NULL) {
                *outEvents = 0;
            }
            if (outData != NULL) {
                *outData = NULL;
            }
            return ALOOPER_POLL_WAKE;
        }

        struct fd_entry *entry = (struct fd_entry *)events[i].data.ptr;
        int android_events = shim_from_epoll(events[i].events);

        if (entry->callback != NULL) {
            int keep = entry->callback(entry->fd, android_events, entry->data);
            if (keep == 0) {
                /* Returning 0 removes the fd, per android/looper.h. */
                (void)ALooper_removeFd(looper, entry->fd);
            }
            sawCallback = 1;
        } else {
            if (outFd != NULL) {
                *outFd = entry->fd;
            }
            if (outEvents != NULL) {
                *outEvents = android_events;
            }
            if (outData != NULL) {
                *outData = entry->data;
            }
            return entry->ident;
        }
    }

    return sawCallback ? ALOOPER_POLL_CALLBACK : ALOOPER_POLL_TIMEOUT;
}

/* ================================================================== */
/* AChoreographer                                                     */
/* ================================================================== */

/*
 * Unity posts one-shot frame callbacks and expects them to run roughly
 * once per display frame.  OpenHarmony's OH_NativeVSync_RequestFrame()
 * delivers its callback through the calling thread's message loop; the
 * shim therefore runs a dedicated dispatcher thread that ticks at the
 * native VSync period (queried through OH_NativeVSync_GetPeriod, with a
 * 60 Hz fallback) and drains the pending queue.  Functionally this is a
 * "clean timer/vsync fallback": it never depends on the game thread
 * owning an OH event loop, and a missing vsync instance degrades to the
 * fixed 60 Hz period.
 */

typedef struct pending_frame {
    struct pending_frame *next;
    int is64;
    AChoreographer_frameCallback cb32;
    AChoreographer_frameCallback64 cb64;
    void *data;
} pending_frame;

struct AChoreographer {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pending_frame *head;
    pthread_t thread;
    int started;
    int stop;
    long long period_ns;
    OH_NativeVSync *vsync;
};

#define SHIM_DEFAULT_FRAME_PERIOD_NS 16666666LL /* 60 Hz */

static AChoreographer *g_choreographer;
static pthread_once_t g_choreographer_once = PTHREAD_ONCE_INIT;

static void *shim_choreographer_thread(void *arg)
{
    AChoreographer *c = (AChoreographer *)arg;
    long long period = SHIM_DEFAULT_FRAME_PERIOD_NS;

    c->vsync = OH_NativeVSync_Create("silksong-shim", 13);
    if (c->vsync != NULL) {
        long long queried = 0;
        if (OH_NativeVSync_GetPeriod(c->vsync, &queried) == 0 &&
            queried > 0) {
            period = queried;
        }
    }
    c->period_ns = period;

    for (;;) {
        pthread_mutex_lock(&c->lock);
        while (!c->stop && c->head == NULL) {
            pthread_cond_wait(&c->cond, &c->lock);
        }
        if (c->stop) {
            pthread_mutex_unlock(&c->lock);
            break;
        }
        pthread_mutex_unlock(&c->lock);

        struct timespec req;
        req.tv_sec = (time_t)(period / 1000000000LL);
        req.tv_nsec = (long)(period % 1000000000LL);
        while (nanosleep(&req, &req) != 0 && errno == EINTR) {
            /* resume after signal */
        }

        pending_frame *batch;
        pthread_mutex_lock(&c->lock);
        batch = c->head;
        c->head = NULL;
        pthread_mutex_unlock(&c->lock);

        if (batch == NULL) {
            continue;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t nanos =
            (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;

        while (batch != NULL) {
            pending_frame *next = batch->next;
            if (batch->is64) {
                batch->cb64(nanos, batch->data);
            } else {
                batch->cb32((long)nanos, batch->data);
            }
            free(batch);
            batch = next;
        }
    }
    return NULL;
}

static void shim_choreographer_init(void)
{
    AChoreographer *c = (AChoreographer *)calloc(1, sizeof(*c));
    if (c == NULL) {
        return;
    }
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->cond, NULL);
    c->period_ns = SHIM_DEFAULT_FRAME_PERIOD_NS;

    if (pthread_create(&c->thread, NULL, shim_choreographer_thread, c) == 0) {
        pthread_detach(c->thread);
        c->started = 1;
    }
    g_choreographer = c;
}

AChoreographer *AChoreographer_getInstance(void)
{
    pthread_once(&g_choreographer_once, shim_choreographer_init);
    return g_choreographer;
}

static void shim_choreographer_post(AChoreographer *c, int is64, void *callback,
                                    void *data)
{
    if (c == NULL) {
        c = AChoreographer_getInstance();
    }
    if (c == NULL || callback == NULL) {
        return;
    }

    pending_frame *p = (pending_frame *)calloc(1, sizeof(*p));
    if (p == NULL) {
        return;
    }
    p->is64 = is64;
    p->data = data;
    if (is64) {
        p->cb64 = (AChoreographer_frameCallback64)callback;
    } else {
        p->cb32 = (AChoreographer_frameCallback)callback;
    }

    pthread_mutex_lock(&c->lock);
    if (c->head == NULL) {
        c->head = p;
    } else {
        pending_frame *tail = c->head;
        while (tail->next != NULL) {
            tail = tail->next;
        }
        tail->next = p;
    }
    pthread_cond_signal(&c->cond);
    pthread_mutex_unlock(&c->lock);
}

void AChoreographer_postFrameCallback(AChoreographer *choreographer,
                                      AChoreographer_frameCallback callback,
                                      void *data)
{
    shim_choreographer_post(choreographer, 0, (void *)callback, data);
}

void AChoreographer_postFrameCallback64(AChoreographer *choreographer,
                                        AChoreographer_frameCallback64 callback,
                                        void *data)
{
    shim_choreographer_post(choreographer, 1, (void *)callback, data);
}

/* ================================================================== */
/* ASensor*  (clean stubs)                                            */
/* ================================================================== */

ASensorManager *ASensorManager_getInstance(void)
{
    return NULL;
}

const ASensor *ASensorManager_getDefaultSensor(ASensorManager *manager,
                                               int type)
{
    (void)manager;
    (void)type;
    return NULL;
}

int ASensorManager_getSensorList(ASensorManager *manager, ASensorList *list)
{
    (void)manager;
    if (list != NULL) {
        *list = NULL;
    }
    return 0;
}

ASensorEventQueue *ASensorManager_createEventQueue(
    ASensorManager *manager, ALooper *looper, int ident,
    ALooper_callbackFunc callback, void *data)
{
    (void)manager;
    (void)looper;
    (void)ident;
    (void)callback;
    (void)data;
    return NULL;
}

int ASensorManager_destroyEventQueue(ASensorManager *manager,
                                     ASensorEventQueue *queue)
{
    (void)manager;
    (void)queue;
    return -ENOSYS;
}

int ASensorEventQueue_enableSensor(ASensorEventQueue *queue,
                                   const ASensor *sensor)
{
    (void)queue;
    (void)sensor;
    return -ENOSYS;
}

int ASensorEventQueue_disableSensor(ASensorEventQueue *queue,
                                    const ASensor *sensor)
{
    (void)queue;
    (void)sensor;
    return -ENOSYS;
}

int ASensorEventQueue_setEventRate(ASensorEventQueue *queue,
                                   const ASensor *sensor, int32_t usec)
{
    (void)queue;
    (void)sensor;
    (void)usec;
    return -ENOSYS;
}

int ASensorEventQueue_hasEvents(ASensorEventQueue *queue)
{
    (void)queue;
    return 0;
}

ssize_t ASensorEventQueue_getEvents(ASensorEventQueue *queue,
                                    ASensorEvent *events, size_t count)
{
    (void)queue;
    (void)events;
    (void)count;
    return 0;
}

const char *ASensor_getName(const ASensor *sensor)
{
    (void)sensor;
    return NULL;
}

const char *ASensor_getVendor(const ASensor *sensor)
{
    (void)sensor;
    return NULL;
}

int ASensor_getType(const ASensor *sensor)
{
    (void)sensor;
    return 0;
}

float ASensor_getResolution(const ASensor *sensor)
{
    (void)sensor;
    return 0.0f;
}

int ASensor_getMinDelay(const ASensor *sensor)
{
    (void)sensor;
    return 0;
}
