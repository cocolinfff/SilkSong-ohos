/*
 * log_shim.c -> liblog_shim.so
 *
 * Implements the four liblog entry points imported by Android libunity.so
 * on top of OpenHarmony HiLog (libhilog_ndk.z.so).
 *
 * Android log priorities map onto OpenHarmony LogLevel as follows:
 *
 *   ANDROID_LOG_VERBOSE (2) -> LOG_DEBUG (3)
 *   ANDROID_LOG_DEBUG   (3) -> LOG_DEBUG (3)
 *   ANDROID_LOG_INFO    (4) -> LOG_INFO  (4)
 *   ANDROID_LOG_WARN    (5) -> LOG_WARN  (5)
 *   ANDROID_LOG_ERROR   (6) -> LOG_ERROR (6)
 *   ANDROID_LOG_FATAL   (7) -> LOG_FATAL (7)
 *
 * Messages are first formatted with vsnprintf and then emitted through
 * "%{public}s" so that Unity-controlled format strings can never be
 * interpreted as HiLog privacy markers.
 */

#define _GNU_SOURCE

#include <hilog/log.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "android_compat.h"

#ifndef SHIM_LOG_DOMAIN
#define SHIM_LOG_DOMAIN 0x0000u
#endif

#define SHIM_LOG_TAG_DEFAULT "Unity"
#define SHIM_LOG_BUF_MAX 2048

static LogLevel shim_map_priority(int prio)
{
    switch (prio) {
        case ANDROID_LOG_VERBOSE:
        case ANDROID_LOG_DEBUG:
            return LOG_DEBUG;
        case ANDROID_LOG_INFO:
            return LOG_INFO;
        case ANDROID_LOG_WARN:
            return LOG_WARN;
        case ANDROID_LOG_ERROR:
            return LOG_ERROR;
        case ANDROID_LOG_FATAL:
            return LOG_FATAL;
        default:
            return LOG_INFO;
    }
}

static int shim_log_v(int prio, const char *tag, const char *fmt, va_list ap)
{
    char buf[SHIM_LOG_BUF_MAX];
    int n = vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    if (n < 0) {
        return -1;
    }
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;

    (void)OH_LOG_Print(LOG_APP, shim_map_priority(prio), SHIM_LOG_DOMAIN,
                       tag ? tag : SHIM_LOG_TAG_DEFAULT, "%{public}s", buf);
    return (int)len;
}

static int shim_log_text(int prio, const char *tag, const char *text)
{
    (void)OH_LOG_Print(LOG_APP, shim_map_priority(prio), SHIM_LOG_DOMAIN,
                       tag ? tag : SHIM_LOG_TAG_DEFAULT, "%{public}s",
                       text ? text : "");
    return text ? (int)strlen(text) : 0;
}

int __android_log_print(int prio, const char *tag, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int rc = shim_log_v(prio, tag, fmt, ap);
    va_end(ap);
    return rc;
}

int __android_log_vprint(int prio, const char *tag, const char *fmt,
                         va_list ap)
{
    return shim_log_v(prio, tag, fmt, ap);
}

int __android_log_write(int prio, const char *tag, const char *text)
{
    return shim_log_text(prio, tag, text);
}

int __android_log_buf_write(int bufID, int prio, const char *tag,
                            const char *text)
{
    (void)bufID; /* All buffers are funnelled into the app HiLog domain. */
    return shim_log_text(prio, tag, text);
}
