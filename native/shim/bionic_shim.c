/*
 * bionic_shim.c -> libbionic_shim.so
 *
 * Provides the 13 bionic/libc symbols that Android ARM64 libunity.so
 * imports but the OpenHarmony musl-based libc.so does not export, plus
 * the C++ TLS-init weak stub `_ZTH15gDeferredAction`.
 *
 * These are the symbols bionic exports as part of its *public* libc
 * surface (fortify helpers, property service, atfork registration, the
 * bionic stdio FILE array, etc.).
 */

#define _GNU_SOURCE

#include <errno.h>
#include <locale.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/types.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* small helpers                                                      */
/* ------------------------------------------------------------------ */

static void shim_write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
                continue;
            }
            return;
        }
        buf += (size_t)n;
        len -= (size_t)n;
    }
}

/* ------------------------------------------------------------------ */
/* __errno                                                            */
/* ------------------------------------------------------------------ */

/* bionic exports `int* __errno(void)`; the `errno` macro dereferences it.
 * OpenHarmony musl only exports `__errno_location()`. */
int *__errno(void)
{
    return __errno_location();
}

/* ------------------------------------------------------------------ */
/* __assert2                                                          */
/* ------------------------------------------------------------------ */

__attribute__((noreturn)) void __assert2(const char *file, int line,
                                         const char *function,
                                         const char *failed_expression)
{
    char msg[512];
    int n = snprintf(msg, sizeof(msg),
                     "Assertion failed: %s (%s:%d in %s)\n",
                     failed_expression ? failed_expression : "?",
                     file ? file : "?", line,
                     function ? function : "?");
    if (n > 0) {
        shim_write_all(STDERR_FILENO, msg, (size_t)n < sizeof(msg) ? (size_t)n
                                                                  : sizeof(msg) - 1);
    }
    abort();
}

/* ------------------------------------------------------------------ */
/* __FD_SET_chk / __FD_ISSET_chk  (bionic fortify helpers)            */
/* ------------------------------------------------------------------ */

#define SHIM_FD_BITS_PER_LONG (8 * sizeof(unsigned long))

void __FD_SET_chk(int fd, fd_set *set, size_t set_size)
{
    if (set == NULL) {
        return;
    }
    /* set_size is the byte size of the fd_set as seen by the caller. */
    if (fd < 0 || (size_t)fd >= set_size * 8) {
        return;
    }
    set->fds_bits[(size_t)fd / SHIM_FD_BITS_PER_LONG] |=
        1UL << ((size_t)fd % SHIM_FD_BITS_PER_LONG);
}

int __FD_ISSET_chk(int fd, const fd_set *set, size_t set_size)
{
    if (set == NULL) {
        return 0;
    }
    if (fd < 0 || (size_t)fd >= set_size * 8) {
        return 0;
    }
    return (set->fds_bits[(size_t)fd / SHIM_FD_BITS_PER_LONG] &
            (1UL << ((size_t)fd % SHIM_FD_BITS_PER_LONG)))
               ? 1
               : 0;
}

/* ------------------------------------------------------------------ */
/* __gnu_strerror_r                                                   */
/* ------------------------------------------------------------------ */

/* The GNU variant returns char* (the supplied buffer) rather than int. */
char *__gnu_strerror_r(int errnum, char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return buf;
    }
    int rc = strerror_r(errnum, buf, len);
    if (rc != 0) {
        /* strerror_r may return an errno instead of filling buf. */
        if (buf[0] == '\0') {
            snprintf(buf, len, "Unknown error %d", errnum);
        }
    }
    return buf;
}

/* ------------------------------------------------------------------ */
/* __register_atfork                                                  */
/* ------------------------------------------------------------------ */

int __register_atfork(void (*prepare)(void), void (*parent)(void),
                      void (*child)(void), void *dso_handle)
{
    (void)dso_handle;
    return pthread_atfork(prepare, parent, child);
}

/* ------------------------------------------------------------------ */
/* __sF  -- bionic's stdio FILE array                                 */
/* ------------------------------------------------------------------ */

/*
 * bionic declares `extern FILE __sF[]` and defines stdout as (&__sF[1]),
 * stdin as (&__sF[0]) and stderr as (&__sF[2]).  Code compiled against
 * bionic headers therefore embeds direct references to this array.
 *
 * The layout below mirrors bionic's `struct __sFILE` (64-bit) so that
 * direct field accesses (e.g. reading the fd / flags) stay in bounds.
 *
 * ABI CAVEAT: OpenHarmony's libc is musl-based and its own FILE objects
 * are laid out differently.  A pointer into this array must never be
 * handed to a musl stdio function (fprintf/fwrite/...) because musl will
 * interpret the bionic layout as its own.  The port should route console
 * output through __android_log_* (liblog_shim.so) instead.  See
 * README.md for the full discussion.
 */
struct bionic_sbuf {
    unsigned char *_base;
    int _size;
};

struct bionic_FILE {
    unsigned char *_p;
    int _r;
    int _w;
    short _flags;
    short _file;
    struct bionic_sbuf _bf;
    int _lbfsize;
    void *_cookie;
    int (*_close)(void *);
    int (*_read)(void *, char *, int);
    long long (*_seek)(void *, long long, int);
    int (*_write)(void *, const char *, int);
    struct bionic_sbuf _ub;
    unsigned char *_up;
    int _ur;
    unsigned char _ubuf[3];
    unsigned char _nbuf[1];
    struct bionic_sbuf _lb;
    int _blksize;
    long long _offset;
    /* libunity indexes this array with bionic's compile-time
     * sizeof(struct __sFILE) (160 bytes on arm64).  This headroom keeps
     * every slot, including &__sF[2]'s full extent, inside our storage
     * even if the bionic layout grows.  See README.md. */
    unsigned char _reserve[64];
};

/* Initialised so that field reads are defined.  The `_file` field is
 * pre-set to the conventional fd so accidental use is at least diagnosable. */
struct bionic_FILE __sF[3] = {
    [0] = {._file = 0},
    [1] = {._file = 1},
    [2] = {._file = 2},
};

/* ------------------------------------------------------------------ */
/* system property service                                           */
/* ------------------------------------------------------------------ */

#define SHIM_PROP_VALUE_MAX 92

struct prop_info {
    const char *name;
    const char *value;
};

static const struct prop_info g_props[] = {
    {"ro.build.version.sdk", "34"},
    {"ro.build.version.sdk_int", "34"},
    {"ro.build.version.release", "14"},
    {"ro.build.version.codename", "REL"},
    {"ro.build.version.incremental", "0"},
    {"ro.build.version.security_patch", "2024-01-01"},
    {"ro.build.version.preview_sdk", "0"},
    {"ro.build.type", "user"},
    {"ro.build.tags", "release-keys"},
    {"ro.build.characteristics", "default"},
    {"ro.product.cpu.abi", "arm64-v8a"},
    {"ro.product.cpu.abilist", "arm64-v8a"},
    {"ro.product.cpu.abilist32", ""},
    {"ro.product.cpu.abilist64", "arm64-v8a"},
    {"ro.product.model", "SilkSong"},
    {"ro.product.manufacturer", "Huawei"},
    {"ro.product.brand", "HarmonyOS"},
    {"ro.product.name", "silk"},
    {"ro.product.device", "silk"},
    {"ro.product.board", "silk"},
    {"ro.hardware", "silk"},
    {"ro.hardware.egl", "mali"},
    {"ro.hardware.vulkan", "mali"},
    {"ro.board.platform", "silk"},
    {"ro.arch", "arm64"},
    {"ro.zygote", "zygote64"},
    {"ro.opengles.version", "196610"},
    {"ro.secure", "1"},
    {"ro.debuggable", "0"},
    {"ro.kernel.qemu", "0"},
    {"ro.allow.mock.location", "0"},
    {"ro.sf.lcd_density", "320"},
    {"persist.sys.locale", "en-US"},
    {"persist.sys.language", "en"},
    {"persist.sys.country", "US"},
};

static const struct prop_info *shim_prop_lookup(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    const size_t count = sizeof(g_props) / sizeof(g_props[0]);
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(g_props[i].name, name) == 0) {
            return &g_props[i];
        }
    }
    return NULL;
}

const struct prop_info *__system_property_find(const char *name)
{
    return shim_prop_lookup(name);
}

int __system_property_get(const char *name, char *value)
{
    if (value == NULL) {
        return 0;
    }
    const struct prop_info *pi = shim_prop_lookup(name);
    if (pi == NULL) {
        value[0] = '\0';
        return 0;
    }
    size_t len = strlen(pi->value);
    if (len > SHIM_PROP_VALUE_MAX) {
        len = SHIM_PROP_VALUE_MAX;
    }
    memcpy(value, pi->value, len);
    value[len] = '\0';
    return (int)len;
}

int __system_property_read(const struct prop_info *pi, char *name, char *value)
{
    if (pi == NULL) {
        if (name != NULL) {
            name[0] = '\0';
        }
        if (value != NULL) {
            value[0] = '\0';
        }
        return 0;
    }
    if (name != NULL) {
        size_t nlen = strlen(pi->name);
        if (nlen > 32) {
            nlen = 32;
        }
        memcpy(name, pi->name, nlen);
        name[nlen] = '\0';
    }
    if (value != NULL) {
        size_t vlen = strlen(pi->value);
        if (vlen > SHIM_PROP_VALUE_MAX) {
            vlen = SHIM_PROP_VALUE_MAX;
        }
        memcpy(value, pi->value, vlen);
        value[vlen] = '\0';
    }
    return (int)strlen(pi->value);
}

/* ------------------------------------------------------------------ */
/* android_set_abort_message                                          */
/* ------------------------------------------------------------------ */

static char g_abort_message[512];

void android_set_abort_message(const char *msg)
{
    if (msg == NULL) {
        g_abort_message[0] = '\0';
        return;
    }
    size_t len = strlen(msg);
    if (len >= sizeof(g_abort_message)) {
        len = sizeof(g_abort_message) - 1;
    }
    memcpy(g_abort_message, msg, len);
    g_abort_message[len] = '\0';

    shim_write_all(STDERR_FILENO, "abort message: ", 15);
    shim_write_all(STDERR_FILENO, g_abort_message, len);
    shim_write_all(STDERR_FILENO, "\n", 1);
}

/* ------------------------------------------------------------------ */
/* strtoll_l / strtoull_l                                             */
/* ------------------------------------------------------------------ */

long long strtoll_l(const char *nptr, char **endptr, int base, locale_t locale)
{
    (void)locale;
    return strtoll(nptr, endptr, base);
}

unsigned long long strtoull_l(const char *nptr, char **endptr, int base,
                              locale_t locale)
{
    (void)locale;
    return strtoull(nptr, endptr, base);
}

/* ------------------------------------------------------------------ */
/* _ZTH15gDeferredAction  (C++ thread-safe-local-init guard)          */
/* ------------------------------------------------------------------ */

/*
 * Unity's IL2CPP runtime references the TLS initialisation routine for a
 * thread_local `gDeferredAction`.  This weak, no-op definition satisfies
 * the dynamic linker; the underlying TLS slot is zero-initialised, which
 * is the correct "empty deferred queue" state.
 */
__attribute__((weak)) void _ZTH15gDeferredAction(void)
{
}
