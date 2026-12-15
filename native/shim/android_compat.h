/*
 * android_compat.h
 *
 * Minimal, self-contained re-declarations of the Android NDK (API 23 - 34)
 * public types and constants that Unity 6000.0.61f1 ARM64 libunity.so
 * imports but that the OpenHarmony NDK (aarch64-linux-ohos) does not ship.
 *
 * The OpenHarmony NDK deliberately omits the <android/...> and
 * <media/NdkMedia...> header families, so the shim libraries declare the
 * exact ABI surface here.
 * Only the layout/semantics that the shim itself needs is reproduced; the
 * structs are ABI-compatible with the NDK headers for the fields Unity
 * may touch.
 */

#ifndef SILKSONG_ANDROID_COMPAT_H
#define SILKSONG_ANDROID_COMPAT_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* android/native_window.h                                            */
/* ------------------------------------------------------------------ */

struct ANativeWindow;
typedef struct ANativeWindow ANativeWindow;

/* ------------------------------------------------------------------ */
/* android/looper.h                                                   */
/* ------------------------------------------------------------------ */

struct ALooper;
typedef struct ALooper ALooper;

/* Opaque file-descriptor watcher callback.  Returns non-zero to have the
 * fd removed from the looper, matching Android semantics. */
typedef int (*ALooper_callbackFunc)(int fd, int events, void *data);

/* ALooper_prepare flags. */
enum {
    ALOOPER_PREPARE_ALLOW_NON_CALLBACKS = 1 << 0,
};

/* ALooper_pollOnce() result codes. */
enum {
    ALOOPER_POLL_WAKE = -1,
    ALOOPER_POLL_CALLBACK = -2,
    ALOOPER_POLL_TIMEOUT = -3,
    ALOOPER_POLL_ERROR = -4,
};

/* ALooper_addFd() / removeFd() event bits. */
enum {
    ALOOPER_EVENT_INPUT = 1 << 0,
    ALOOPER_EVENT_OUTPUT = 1 << 1,
    ALOOPER_EVENT_ERROR = 1 << 2,
    ALOOPER_EVENT_HANGUP = 1 << 3,
    ALOOPER_EVENT_INVALID = 1 << 4,
};

/* ------------------------------------------------------------------ */
/* android/choreographer.h                                            */
/* ------------------------------------------------------------------ */

struct AChoreographer;
typedef struct AChoreographer AChoreographer;

typedef void (*AChoreographer_frameCallback)(long frameTimeNanos, void *data);
typedef void (*AChoreographer_frameCallback64)(int64_t frameTimeNanos, void *data);

/* ------------------------------------------------------------------ */
/* android/sensor.h                                                   */
/* ------------------------------------------------------------------ */

struct ASensor;
typedef struct ASensor ASensor;
struct ASensorManager;
typedef struct ASensorManager ASensorManager;
struct ASensorEventQueue;
typedef struct ASensorEventQueue ASensorEventQueue;

typedef ASensor const *ASensorRef;
typedef ASensorRef const *ASensorList;

typedef struct ASensorVector {
    union {
        float v[3];
        struct {
            float x;
            float y;
            float z;
        };
        struct {
            float azimuth;
            float pitch;
            float roll;
        };
    };
    union {
        int8_t status;
        uint8_t reserved[3];
    };
} ASensorVector;

typedef struct ASensorEvent {
    int32_t version;
    int32_t sensor;
    int32_t type;
    int32_t reserved0;
    int64_t timestamp;
    union {
        float data[16];
        ASensorVector vector;
        ASensorVector acceleration;
        ASensorVector magnetic;
        ASensorVector gyroscope;
        ASensorVector orientation;
        ASensorVector rotationVector;
        ASensorVector magneticUncalibrated;
        ASensorVector gyroscopeUncalibrated;
        ASensorVector gameRotationVector;
        ASensorVector geomagneticRotationVector;
        float temperature;
        float distance;
        float light;
        float pressure;
        float relativeHumidity;
        float ambientTemperature;
        uint64_t heartRate;
        uint64_t steps;
    };
    uint32_t flags;
    int32_t reserved1[3];
} ASensorEvent;

/* ------------------------------------------------------------------ */
/* android/native_window.h pixel formats (subset)                     */
/* ------------------------------------------------------------------ */

enum {
    WINDOW_FORMAT_RGBA_8888 = 1,
    WINDOW_FORMAT_RGBX_8888 = 2,
    WINDOW_FORMAT_RGB_565 = 4,
};

/* ------------------------------------------------------------------ */
/* android/log.h priorities                                           */
/* ------------------------------------------------------------------ */

enum android_LogPriority {
    ANDROID_LOG_UNKNOWN = 0,
    ANDROID_LOG_DEFAULT = 1,
    ANDROID_LOG_VERBOSE = 2,
    ANDROID_LOG_DEBUG = 3,
    ANDROID_LOG_INFO = 4,
    ANDROID_LOG_WARN = 5,
    ANDROID_LOG_ERROR = 6,
    ANDROID_LOG_FATAL = 7,
    ANDROID_LOG_SILENT = 8,
};

#ifdef __cplusplus
}
#endif

#endif /* SILKSONG_ANDROID_COMPAT_H */
