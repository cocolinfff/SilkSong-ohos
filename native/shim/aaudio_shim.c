/*
 * aaudio_shim.c -> libaaudio.so
 *
 * HarmonyOS / OpenHarmony implementation of the Android AAudio NDK surface
 * on top of OHAudio (libohaudio.so: OH_AudioStreamBuilder + OH_AudioRenderer).
 *
 * Unity 6000.0.61f1's libunity.so ships FMOD's Android AAudio output
 * (../android/src/fmod_output_aaudio.cpp).  The FMOD backend dlopen()s
 * "libaaudio.so" and dlsym()s 27 AAudio entry points (see the symbol audit in
 * docs/M3_AUDIO_DESIGN.md).  HarmonyOS does not ship libaaudio.so, so this
 * shim provides those 27 symbols (plus the rest of the public AAudio API as
 * a defensive superset) and bridges them to OHAudio.
 *
 * Key translations:
 *   - AAudio builder setters are recorded in a heap object and replayed onto
 *     an OH_AudioStreamBuilder when AAudioStreamBuilder_openStream() runs.
 *   - AAudio's pull model (AAudioStream_dataCallback returning CONTINUE/STOP)
 *     maps onto OH_AudioRenderer_OnWriteDataCallback.  OHAudio passes a byte
 *     count, AAudio passes a frame count:
 *         numFrames = audioDataSize / (channelCount * bytesPerSample)
 *     and the FMOD callback's return value maps back to
 *     AUDIO_DATA_CALLBACK_RESULT_VALID / INVALID.
 *   - AAudio's performance mode LOW_LATENCY maps to
 *     AUDIOSTREAM_LATENCY_MODE_FAST with a transparent retry in NORMAL mode
 *     if the OHOS builder rejects FAST.
 *   - AAudio state machine states are tracked in software, driven by our
 *     request* calls and the OHAudio callbacks, with a condition variable for
 *     AAudioStream_waitForStateChange().
 *
 * Build with native/shim/build_aaudio.ps1 (OpenHarmony clang,
 * --target=aarch64-linux-ohos, -Wl,--no-undefined -lohaudio -lhilog_ndk.z
 * -lpthread).
 */

#define _GNU_SOURCE

#include <errno.h>
#include <hilog/log.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <ohaudio/native_audiostreambuilder.h>
#include <ohaudio/native_audiorenderer.h>
#include <ohaudio/native_audiostream_base.h>
#include <ohaudio/native_audio_common.h>

/* ------------------------------------------------------------------ */
/* Logging (HiLog, same convention as log_shim.c)                     */
/* ------------------------------------------------------------------ */

#ifndef SHIM_LOG_DOMAIN
#define SHIM_LOG_DOMAIN 0x0000u
#endif

#define SHIM_LOG_TAG "AAudioShim"

static void shim_log(LogLevel level, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    (void)OH_LOG_Print(LOG_APP, level, SHIM_LOG_DOMAIN, SHIM_LOG_TAG,
                       "%{public}s", buf);
}

/* ------------------------------------------------------------------ */
/* AAudio public types / constants (reproduced from Android NDK       */
/* <aaudio/AAudio.h>; the OHOS NDK does not ship that header)         */
/* ------------------------------------------------------------------ */

typedef struct AAudioStreamBuilder AAudioStreamBuilder;
typedef struct AAudioStream AAudioStream;

typedef int32_t aaudio_result_t;
typedef int32_t aaudio_stream_state_t;
typedef int32_t aaudio_format_t;
typedef int32_t aaudio_direction_t;
typedef int32_t aaudio_sharing_mode_t;
typedef int32_t aaudio_performance_mode_t;
typedef int32_t aaudio_usage_t;
typedef int32_t aaudio_content_type_t;
typedef int32_t aaudio_session_id_t;
typedef int32_t aaudio_data_callback_result_t;
typedef int32_t aaudio_input_preset_t;
typedef int32_t aaudio_allowed_capture_policy_t;
typedef int32_t aaudio_spatialization_behavior_t;
typedef uint32_t aaudio_channel_mask_t;

enum {
    AAUDIO_UNSPECIFIED = 0,
};

enum {
    AAUDIO_DIRECTION_OUTPUT = 0,
    AAUDIO_DIRECTION_INPUT = 1,
};

enum {
    AAUDIO_FORMAT_INVALID = -1,
    AAUDIO_FORMAT_UNSPECIFIED = 0,
    AAUDIO_FORMAT_PCM_I16 = 1,
    AAUDIO_FORMAT_PCM_FLOAT = 2,
    AAUDIO_FORMAT_PCM_I24_PACKED = 3,
    AAUDIO_FORMAT_PCM_I32 = 4,
    AAUDIO_FORMAT_IEC61937 = 5,
};

enum {
    AAUDIO_OK = 0,
    AAUDIO_ERROR_BASE = -900,
    AAUDIO_ERROR_DISCONNECTED = -899,
    AAUDIO_ERROR_ILLEGAL_ARGUMENT = -898,
    AAUDIO_ERROR_INTERNAL = -896,
    AAUDIO_ERROR_INVALID_STATE = -895,
    AAUDIO_ERROR_INVALID_HANDLE = -892,
    AAUDIO_ERROR_UNIMPLEMENTED = -890,
    AAUDIO_ERROR_UNAVAILABLE = -889,
    AAUDIO_ERROR_NO_FREE_HANDLES = -888,
    AAUDIO_ERROR_NO_MEMORY = -887,
    AAUDIO_ERROR_NULL = -886,
    AAUDIO_ERROR_TIMEOUT = -885,
    AAUDIO_ERROR_WOULD_BLOCK = -884,
    AAUDIO_ERROR_INVALID_FORMAT = -883,
    AAUDIO_ERROR_OUT_OF_RANGE = -882,
    AAUDIO_ERROR_NO_SERVICE = -881,
    AAUDIO_ERROR_INVALID_RATE = -880,
};

enum {
    AAUDIO_STREAM_STATE_UNINITIALIZED = 0,
    AAUDIO_STREAM_STATE_UNKNOWN = 1,
    AAUDIO_STREAM_STATE_OPEN = 2,
    AAUDIO_STREAM_STATE_STARTING = 3,
    AAUDIO_STREAM_STATE_STARTED = 4,
    AAUDIO_STREAM_STATE_PAUSING = 5,
    AAUDIO_STREAM_STATE_PAUSED = 6,
    AAUDIO_STREAM_STATE_FLUSHING = 7,
    AAUDIO_STREAM_STATE_FLUSHED = 8,
    AAUDIO_STREAM_STATE_STOPPING = 9,
    AAUDIO_STREAM_STATE_STOPPED = 10,
    AAUDIO_STREAM_STATE_CLOSING = 11,
    AAUDIO_STREAM_STATE_CLOSED = 12,
    AAUDIO_STREAM_STATE_DISCONNECTED = 13,
};

enum {
    AAUDIO_SHARING_MODE_EXCLUSIVE = 0,
    AAUDIO_SHARING_MODE_SHARED = 1,
};

enum {
    AAUDIO_PERFORMANCE_MODE_NONE = 10,
    AAUDIO_PERFORMANCE_MODE_POWER_SAVING = 11,
    AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12,
};

enum {
    AAUDIO_USAGE_MEDIA = 1,
    AAUDIO_USAGE_VOICE_COMMUNICATION = 2,
    AAUDIO_USAGE_VOICE_COMMUNICATION_SIGNALLING = 3,
    AAUDIO_USAGE_ALARM = 4,
    AAUDIO_USAGE_NOTIFICATION = 5,
    AAUDIO_USAGE_NOTIFICATION_RINGTONE = 6,
    AAUDIO_USAGE_NOTIFICATION_EVENT = 10,
    AAUDIO_USAGE_ASSISTANCE_ACCESSIBILITY = 11,
    AAUDIO_USAGE_ASSISTANCE_NAVIGATION_GUIDANCE = 12,
    AAUDIO_USAGE_ASSISTANCE_SONIFICATION = 13,
    AAUDIO_USAGE_GAME = 14,
    AAUDIO_USAGE_ASSISTANT = 16,
    AAUDIO_SYSTEM_USAGE_EMERGENCY = 1000,
};

enum {
    AAUDIO_CONTENT_TYPE_SPEECH = 1,
    AAUDIO_CONTENT_TYPE_MUSIC = 2,
    AAUDIO_CONTENT_TYPE_MOVIE = 3,
    AAUDIO_CONTENT_TYPE_SONIFICATION = 4,
};

enum {
    AAUDIO_CALLBACK_RESULT_CONTINUE = 0,
    AAUDIO_CALLBACK_RESULT_STOP = 1,
};

enum {
    AAUDIO_SESSION_ID_NONE = -1,
    AAUDIO_SESSION_ID_ALLOCATE = 0,
};

enum {
    AAUDIO_INPUT_PRESET_GENERIC = 1,
    AAUDIO_INPUT_PRESET_CAMCORDER = 5,
    AAUDIO_INPUT_PRESET_VOICE_RECOGNITION = 6,
    AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION = 7,
    AAUDIO_INPUT_PRESET_UNPROCESSED = 9,
    AAUDIO_INPUT_PRESET_VOICE_PERFORMANCE = 10,
};

enum {
    AAUDIO_ALLOW_CAPTURE_BY_ALL = 1,
    AAUDIO_ALLOW_CAPTURE_BY_SYSTEM = 2,
    AAUDIO_ALLOW_CAPTURE_BY_NONE = 3,
};

enum {
    AAUDIO_SPATIALIZATION_BEHAVIOR_AUTO = 1,
    AAUDIO_SPATIALIZATION_BEHAVIOR_NEVER = 2,
};

typedef aaudio_data_callback_result_t (*AAudioStream_dataCallback)(
    AAudioStream *stream, void *userData, void *audioData, int32_t numFrames);

typedef void (*AAudioStream_errorCallback)(
    AAudioStream *stream, void *userData, aaudio_result_t error);

/* ------------------------------------------------------------------ */
/* Internal objects                                                   */
/* ------------------------------------------------------------------ */

struct AAudioStreamBuilder {
    int32_t deviceId;
    int32_t sampleRate;
    int32_t channelCount;
    int32_t format;
    int32_t sharingMode;
    int32_t direction;
    int32_t performanceMode;
    int32_t usage;
    int32_t contentType;
    int32_t sessionId;
    int32_t bufferCapacityInFrames;
    int32_t framesPerDataCallback;
    aaudio_channel_mask_t channelMask;
    int32_t inputPreset;
    int32_t allowedCapturePolicy;
    int32_t spatializationBehavior;
    bool isContentSpatialized;
    bool privacySensitive;
    AAudioStream_dataCallback dataCallback;
    void *dataCallbackUserData;
    AAudioStream_errorCallback errorCallback;
    void *errorCallbackUserData;
    char *packageName;
    char *attributionTag;
};

struct AAudioStream {
    /* Synchronises state transitions and waitForStateChange().  Never hold
     * this mutex while calling into OHAudio: a write callback may briefly
     * take it to publish a STOP result and we must not deadlock with
     * OH_AudioRenderer_Stop()/Release(). */
    pthread_mutex_t lock;
    pthread_cond_t cond;

    OH_AudioRenderer *renderer;

    /* Mutable, guarded by lock. */
    int32_t state;
    int32_t bufferSizeInFrames;
    bool nativeStarted; /* OH_AudioRenderer has been started and not stopped */

    /* Immutable after openStream(). */
    int32_t sampleRate;
    int32_t hardwareSampleRate;
    int32_t channelCount;
    int32_t hardwareChannelCount;
    int32_t format;
    int32_t bytesPerFrame;
    int32_t deviceId;
    int32_t sessionId;
    int32_t sharingMode;
    int32_t performanceMode;
    int32_t direction;
    int32_t usage;
    int32_t contentType;
    int32_t inputPreset;
    int32_t allowedCapturePolicy;
    int32_t spatializationBehavior;
    bool isContentSpatialized;
    bool privacySensitive;
    aaudio_channel_mask_t channelMask;
    int32_t bufferCapacityInFrames;
    int32_t framesPerBurst;
    int32_t framesPerDataCallback;
    OH_AudioStream_LatencyMode latencyMode;

    /* Called from the OHAudio real-time write thread. */
    AAudioStream_dataCallback dataCallback;
    void *dataCallbackUserData;
    AAudioStream_errorCallback errorCallback;
    void *errorCallbackUserData;

    int64_t callbackFrames; /* accessed via __atomic_* builtins */
};

/* Monotonic source of fake session IDs for AAUDIO_SESSION_ID_ALLOCATE. */
static int32_t g_next_session_id = 1;

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static int32_t shim_map_oh_result(OH_AudioStream_Result res)
{
    switch (res) {
        case AUDIOSTREAM_SUCCESS:
            return AAUDIO_OK;
        case AUDIOSTREAM_ERROR_INVALID_PARAM:
            return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
        case AUDIOSTREAM_ERROR_ILLEGAL_STATE:
            return AAUDIO_ERROR_INVALID_STATE;
        case AUDIOSTREAM_ERROR_UNSUPPORTED_FORMAT:
            return AAUDIO_ERROR_INVALID_FORMAT;
        case AUDIOSTREAM_ERROR_UNSUPPORTED_ABILITY:
            return AAUDIO_ERROR_UNIMPLEMENTED;
        case AUDIOSTREAM_ERROR_SERVICE_DIED:
            return AAUDIO_ERROR_DISCONNECTED;
        case AUDIOSTREAM_ERROR_SYSTEM:
        default:
            return AAUDIO_ERROR_INTERNAL;
    }
}

static bool shim_format_to_oh(int32_t format, OH_AudioStream_SampleFormat *ohFormat,
                              int32_t *bytesPerSample)
{
    switch (format) {
        case AAUDIO_FORMAT_PCM_I16:
            *ohFormat = AUDIOSTREAM_SAMPLE_S16LE;
            *bytesPerSample = 2;
            return true;
        case AAUDIO_FORMAT_PCM_FLOAT:
            *ohFormat = AUDIOSTREAM_SAMPLE_F32LE;
            *bytesPerSample = 4;
            return true;
        case AAUDIO_FORMAT_PCM_I24_PACKED:
            *ohFormat = AUDIOSTREAM_SAMPLE_S24LE;
            *bytesPerSample = 3;
            return true;
        case AAUDIO_FORMAT_PCM_I32:
            *ohFormat = AUDIOSTREAM_SAMPLE_S32LE;
            *bytesPerSample = 4;
            return true;
        default:
            return false;
    }
}

static int32_t shim_oh_format_to_aaudio(OH_AudioStream_SampleFormat format)
{
    switch (format) {
        case AUDIOSTREAM_SAMPLE_S16LE:
            return AAUDIO_FORMAT_PCM_I16;
        case AUDIOSTREAM_SAMPLE_F32LE:
            return AAUDIO_FORMAT_PCM_FLOAT;
        case AUDIOSTREAM_SAMPLE_S24LE:
            return AAUDIO_FORMAT_PCM_I24_PACKED;
        case AUDIOSTREAM_SAMPLE_S32LE:
            return AAUDIO_FORMAT_PCM_I32;
        default:
            return AAUDIO_FORMAT_INVALID;
    }
}

static OH_AudioStream_Usage shim_map_usage(int32_t usage)
{
    switch (usage) {
        case AAUDIO_USAGE_MEDIA:
            return AUDIOSTREAM_USAGE_MUSIC;
        case AAUDIO_USAGE_GAME:
            return AUDIOSTREAM_USAGE_GAME;
        case AAUDIO_USAGE_ALARM:
            return AUDIOSTREAM_USAGE_ALARM;
        case AAUDIO_USAGE_NOTIFICATION:
        case AAUDIO_USAGE_NOTIFICATION_EVENT:
            return AUDIOSTREAM_USAGE_NOTIFICATION;
        case AAUDIO_USAGE_NOTIFICATION_RINGTONE:
            return AUDIOSTREAM_USAGE_RINGTONE;
        case AAUDIO_USAGE_VOICE_COMMUNICATION:
        case AAUDIO_USAGE_VOICE_COMMUNICATION_SIGNALLING:
            return AUDIOSTREAM_USAGE_VOICE_COMMUNICATION;
        case AAUDIO_USAGE_ASSISTANCE_NAVIGATION_GUIDANCE:
            return AUDIOSTREAM_USAGE_NAVIGATION;
        case AAUDIO_USAGE_ASSISTANCE_ACCESSIBILITY:
            return AUDIOSTREAM_USAGE_ACCESSIBILITY;
        case AAUDIO_USAGE_ASSISTANT:
            return AUDIOSTREAM_USAGE_VOICE_ASSISTANT;
        default:
            return AUDIOSTREAM_USAGE_MUSIC;
    }
}

static OH_AudioStream_LatencyMode shim_latency_for_perf(int32_t performanceMode)
{
    if (performanceMode == AAUDIO_PERFORMANCE_MODE_POWER_SAVING) {
        return AUDIOSTREAM_LATENCY_MODE_NORMAL;
    }
    return AUDIOSTREAM_LATENCY_MODE_FAST;
}

static int32_t shim_estimate_frames_per_burst(int32_t sampleRate,
                                              OH_AudioStream_LatencyMode latency)
{
    int32_t ms = (latency == AUDIOSTREAM_LATENCY_MODE_FAST) ? 5 : 20;
    int32_t frames = (sampleRate * ms) / 1000;
    if (frames < 16) {
        frames = 16;
    }
    return frames;
}

/* ------------------------------------------------------------------ */
/* OHAudio callbacks                                                  */
/* ------------------------------------------------------------------ */

/*
 * OHAudio invokes this on its audio thread to fill `audioData` with
 * `audioDataSize` bytes.  FMOD's AAudio callback expects a *frame* count, so
 * convert bytes -> frames using the immutable bytes-per-frame value recorded
 * at openStream().
 */
static OH_AudioData_Callback_Result shim_oh_write_cb(
    OH_AudioRenderer *renderer, void *userData, void *audioData,
    int32_t audioDataSize)
{
    AAudioStream *stream = (AAudioStream *)userData;

    if (stream == NULL || audioData == NULL || audioDataSize <= 0) {
        return AUDIO_DATA_CALLBACK_RESULT_VALID;
    }

    int32_t bytesPerFrame = stream->bytesPerFrame;
    if (bytesPerFrame <= 0) {
        memset(audioData, 0, (size_t)audioDataSize);
        return AUDIO_DATA_CALLBACK_RESULT_VALID;
    }

    int32_t numFrames = audioDataSize / bytesPerFrame;

    /* Pre-zero so a partial fill or an absent callback produces silence
     * instead of uninitialised memory. */
    memset(audioData, 0, (size_t)audioDataSize);

    AAudioStream_dataCallback cb = stream->dataCallback;
    if (cb != NULL && numFrames > 0) {
        aaudio_data_callback_result_t result =
            cb(stream, stream->dataCallbackUserData, audioData, numFrames);
        __atomic_fetch_add(&stream->callbackFrames, (int64_t)numFrames,
                           __ATOMIC_RELAXED);

        if (result == AAUDIO_CALLBACK_RESULT_STOP) {
            /* The client asked to stop.  Do not call OH_AudioRenderer_Stop()
             * from inside the audio callback (potential deadlock); publish
             * the STOPPED state so waitForStateChange() wakes up, and play
             * this callback's buffer as silence.  FMOD follows up with
             * requestStop()/close(), which stops the native renderer. */
            memset(audioData, 0, (size_t)audioDataSize);
            pthread_mutex_lock(&stream->lock);
            if (stream->state == AAUDIO_STREAM_STATE_STARTED ||
                stream->state == AAUDIO_STREAM_STATE_STARTING) {
                stream->state = AAUDIO_STREAM_STATE_STOPPED;
            }
            pthread_cond_broadcast(&stream->cond);
            pthread_mutex_unlock(&stream->lock);
        }
    } else if (numFrames > 0) {
        /* No data callback registered: emit silence. */
        __atomic_fetch_add(&stream->callbackFrames, (int64_t)numFrames,
                           __ATOMIC_RELAXED);
    }

    return AUDIO_DATA_CALLBACK_RESULT_VALID;
}

static void shim_oh_error_cb(OH_AudioRenderer *renderer, void *userData,
                             OH_AudioStream_Result error)
{
    AAudioStream *stream = (AAudioStream *)userData;
    if (stream == NULL) {
        return;
    }

    int32_t mapped = shim_map_oh_result(error);
    bool notify = false;
    AAudioStream_errorCallback ecb = stream->errorCallback;
    void *ecbUserData = stream->errorCallbackUserData;

    pthread_mutex_lock(&stream->lock);
    if (stream->state != AAUDIO_STREAM_STATE_CLOSING &&
        stream->state != AAUDIO_STREAM_STATE_CLOSED) {
        stream->state = AAUDIO_STREAM_STATE_DISCONNECTED;
        notify = (ecb != NULL);
    }
    pthread_cond_broadcast(&stream->cond);
    pthread_mutex_unlock(&stream->lock);

    shim_log(LOG_ERROR, "OHAudio error %d -> AAudio error %d",
             (int)error, (int)mapped);

    if (notify) {
        ecb(stream, ecbUserData, mapped);
    }
}

/* ------------------------------------------------------------------ */
/* Renderer construction with FAST -> NORMAL latency fallback         */
/* ------------------------------------------------------------------ */

static OH_AudioStream_Result shim_create_oh_renderer(
    const AAudioStreamBuilder *b, AAudioStream *stream, int32_t sampleRate,
    int32_t channelCount, OH_AudioStream_SampleFormat format,
    OH_AudioStream_LatencyMode latency, OH_AudioRenderer **outRenderer)
{
    OH_AudioStreamBuilder *ohb = NULL;
    OH_AudioStream_Result res = AUDIOSTREAM_ERROR_SYSTEM;

    *outRenderer = NULL;

    res = OH_AudioStreamBuilder_Create(&ohb, AUDIOSTREAM_TYPE_RENDERER);
    if (res != AUDIOSTREAM_SUCCESS || ohb == NULL) {
        shim_log(LOG_ERROR, "OH_AudioStreamBuilder_Create failed: %d",
                 (int)res);
        return (res != AUDIOSTREAM_SUCCESS) ? res : AUDIOSTREAM_ERROR_SYSTEM;
    }

    res = OH_AudioStreamBuilder_SetEncodingType(ohb,
                                                AUDIOSTREAM_ENCODING_TYPE_RAW);
    if (res == AUDIOSTREAM_SUCCESS) {
        res = OH_AudioStreamBuilder_SetSamplingRate(ohb, sampleRate);
    }
    if (res == AUDIOSTREAM_SUCCESS) {
        res = OH_AudioStreamBuilder_SetChannelCount(ohb, channelCount);
    }
    if (res == AUDIOSTREAM_SUCCESS) {
        res = OH_AudioStreamBuilder_SetSampleFormat(ohb, format);
    }
    if (res == AUDIOSTREAM_SUCCESS) {
        res = OH_AudioStreamBuilder_SetRendererInfo(ohb,
                                                    shim_map_usage(stream->usage));
    }
    if (res == AUDIOSTREAM_SUCCESS) {
        OH_AudioStream_Result lres =
            OH_AudioStreamBuilder_SetLatencyMode(ohb, latency);
        if (lres != AUDIOSTREAM_SUCCESS) {
            shim_log(LOG_WARN, "SetLatencyMode(%d) rejected: %d",
                     (int)latency, (int)lres);
            /* If FAST is rejected here, report failure so openStream()
             * retries with NORMAL.  If NORMAL itself is rejected, continue
             * with the system default. */
            if (latency == AUDIOSTREAM_LATENCY_MODE_FAST) {
                res = lres;
            }
        }
    }
    if (res == AUDIOSTREAM_SUCCESS && b->framesPerDataCallback > 0) {
        OH_AudioStream_Result fres = OH_AudioStreamBuilder_SetFrameSizeInCallback(
            ohb, b->framesPerDataCallback);
        if (fres != AUDIOSTREAM_SUCCESS) {
            shim_log(LOG_WARN,
                     "SetFrameSizeInCallback(%d) rejected: %d (continuing)",
                     (int)b->framesPerDataCallback, (int)fres);
        }
    }
    if (res == AUDIOSTREAM_SUCCESS) {
        res = OH_AudioStreamBuilder_SetRendererWriteDataCallback(
            ohb, shim_oh_write_cb, stream);
    }
    if (res == AUDIOSTREAM_SUCCESS) {
        OH_AudioStream_Result eres =
            OH_AudioStreamBuilder_SetRendererErrorCallback(
                ohb, shim_oh_error_cb, stream);
        if (eres != AUDIOSTREAM_SUCCESS) {
            shim_log(LOG_WARN, "SetRendererErrorCallback failed: %d "
                     "(continuing without async errors)", (int)eres);
        }
    }
    if (res == AUDIOSTREAM_SUCCESS) {
        OH_AudioRenderer *r = NULL;
        res = OH_AudioStreamBuilder_GenerateRenderer(ohb, &r);
        if (res == AUDIOSTREAM_SUCCESS && r != NULL) {
            *outRenderer = r;
        } else if (res == AUDIOSTREAM_SUCCESS) {
            res = AUDIOSTREAM_ERROR_SYSTEM;
        }
    }

    (void)OH_AudioStreamBuilder_Destroy(ohb);
    return res;
}

/* ------------------------------------------------------------------ */
/* Builder API                                                        */
/* ------------------------------------------------------------------ */

aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder **builder)
{
    if (builder == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    *builder = NULL;

    AAudioStreamBuilder *b = (AAudioStreamBuilder *)calloc(1, sizeof(*b));
    if (b == NULL) {
        return AAUDIO_ERROR_NO_MEMORY;
    }

    b->deviceId = AAUDIO_UNSPECIFIED;
    b->sampleRate = AAUDIO_UNSPECIFIED;
    b->channelCount = AAUDIO_UNSPECIFIED;
    b->format = AAUDIO_FORMAT_UNSPECIFIED;
    b->sharingMode = AAUDIO_SHARING_MODE_SHARED;
    b->direction = AAUDIO_DIRECTION_OUTPUT;
    b->performanceMode = AAUDIO_PERFORMANCE_MODE_NONE;
    b->usage = AAUDIO_USAGE_MEDIA;
    b->contentType = AAUDIO_CONTENT_TYPE_MUSIC;
    b->sessionId = AAUDIO_SESSION_ID_NONE;
    b->bufferCapacityInFrames = 0;
    b->framesPerDataCallback = 0;
    b->channelMask = 0;
    b->inputPreset = AAUDIO_INPUT_PRESET_GENERIC;
    b->allowedCapturePolicy = AAUDIO_ALLOW_CAPTURE_BY_ALL;
    b->spatializationBehavior = AAUDIO_SPATIALIZATION_BEHAVIOR_AUTO;
    b->isContentSpatialized = false;
    b->privacySensitive = false;

    *builder = b;
    return AAUDIO_OK;
}

aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *builder)
{
    if (builder == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    free(builder->packageName);
    free(builder->attributionTag);
    free(builder);
    return AAUDIO_OK;
}

void AAudioStreamBuilder_setDeviceId(AAudioStreamBuilder *builder,
                                     int32_t deviceId)
{
    if (builder != NULL) {
        builder->deviceId = deviceId;
    }
}

void AAudioStreamBuilder_setPackageName(AAudioStreamBuilder *builder,
                                        const char *packageName)
{
    if (builder == NULL) {
        return;
    }
    free(builder->packageName);
    builder->packageName = packageName ? strdup(packageName) : NULL;
}

void AAudioStreamBuilder_setAttributionTag(AAudioStreamBuilder *builder,
                                           const char *attributionTag)
{
    if (builder == NULL) {
        return;
    }
    free(builder->attributionTag);
    builder->attributionTag = attributionTag ? strdup(attributionTag) : NULL;
}

void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder *builder,
                                       int32_t sampleRate)
{
    if (builder != NULL) {
        builder->sampleRate = sampleRate;
    }
}

void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder *builder,
                                         int32_t channelCount)
{
    if (builder != NULL) {
        builder->channelCount = channelCount;
    }
}

void AAudioStreamBuilder_setSamplesPerFrame(AAudioStreamBuilder *builder,
                                            int32_t samplesPerFrame)
{
    AAudioStreamBuilder_setChannelCount(builder, samplesPerFrame);
}

void AAudioStreamBuilder_setFormat(AAudioStreamBuilder *builder, int32_t format)
{
    if (builder != NULL) {
        builder->format = format;
    }
}

void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder *builder,
                                        int32_t sharingMode)
{
    if (builder != NULL) {
        builder->sharingMode = sharingMode;
    }
}

void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *builder,
                                      int32_t direction)
{
    if (builder != NULL) {
        builder->direction = direction;
    }
}

void AAudioStreamBuilder_setBufferCapacityInFrames(AAudioStreamBuilder *builder,
                                                   int32_t numFrames)
{
    if (builder != NULL) {
        builder->bufferCapacityInFrames = numFrames;
    }
}

void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder *builder,
                                            int32_t mode)
{
    if (builder != NULL) {
        builder->performanceMode = mode;
    }
}

void AAudioStreamBuilder_setUsage(AAudioStreamBuilder *builder, int32_t usage)
{
    if (builder != NULL) {
        builder->usage = usage;
    }
}

void AAudioStreamBuilder_setContentType(AAudioStreamBuilder *builder,
                                        int32_t contentType)
{
    if (builder != NULL) {
        builder->contentType = contentType;
    }
}

void AAudioStreamBuilder_setSpatializationBehavior(
    AAudioStreamBuilder *builder, int32_t spatializationBehavior)
{
    if (builder != NULL) {
        builder->spatializationBehavior = spatializationBehavior;
    }
}

void AAudioStreamBuilder_setIsContentSpatialized(AAudioStreamBuilder *builder,
                                                 bool isSpatialized)
{
    if (builder != NULL) {
        builder->isContentSpatialized = isSpatialized;
    }
}

void AAudioStreamBuilder_setInputPreset(AAudioStreamBuilder *builder,
                                        int32_t inputPreset)
{
    if (builder != NULL) {
        builder->inputPreset = inputPreset;
    }
}

void AAudioStreamBuilder_setAllowedCapturePolicy(
    AAudioStreamBuilder *builder, int32_t capturePolicy)
{
    if (builder != NULL) {
        builder->allowedCapturePolicy = capturePolicy;
    }
}

void AAudioStreamBuilder_setSessionId(AAudioStreamBuilder *builder,
                                      int32_t sessionId)
{
    if (builder != NULL) {
        builder->sessionId = sessionId;
    }
}

void AAudioStreamBuilder_setPrivacySensitive(AAudioStreamBuilder *builder,
                                             bool privacySensitive)
{
    if (builder != NULL) {
        builder->privacySensitive = privacySensitive;
    }
}

void AAudioStreamBuilder_setChannelMask(AAudioStreamBuilder *builder,
                                        aaudio_channel_mask_t channelMask)
{
    if (builder != NULL) {
        builder->channelMask = channelMask;
    }
}

void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *builder,
                                         AAudioStream_dataCallback callback,
                                         void *userData)
{
    if (builder != NULL) {
        builder->dataCallback = callback;
        builder->dataCallbackUserData = userData;
    }
}

void AAudioStreamBuilder_setFramesPerDataCallback(AAudioStreamBuilder *builder,
                                                  int32_t numFrames)
{
    if (builder != NULL) {
        builder->framesPerDataCallback = numFrames;
    }
}

void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *builder,
                                          AAudioStream_errorCallback callback,
                                          void *userData)
{
    if (builder != NULL) {
        builder->errorCallback = callback;
        builder->errorCallbackUserData = userData;
    }
}

aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder *builder,
                                               AAudioStream **streamOut)
{
    if (builder == NULL || streamOut == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    *streamOut = NULL;

    if (builder->direction == AAUDIO_DIRECTION_INPUT) {
        shim_log(LOG_ERROR, "input streams are not supported by this shim");
        return AAUDIO_ERROR_UNIMPLEMENTED;
    }
    if (builder->direction != AAUDIO_DIRECTION_OUTPUT) {
        return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    }

    int32_t sampleRate = (builder->sampleRate > 0) ? builder->sampleRate : 48000;
    int32_t channelCount =
        (builder->channelCount > 0) ? builder->channelCount : 2;
    int32_t format = builder->format;
    if (format == AAUDIO_FORMAT_UNSPECIFIED) {
        format = AAUDIO_FORMAT_PCM_FLOAT;
    }

    OH_AudioStream_SampleFormat ohFormat;
    int32_t bytesPerSample = 0;
    if (format == AAUDIO_FORMAT_INVALID ||
        !shim_format_to_oh(format, &ohFormat, &bytesPerSample)) {
        shim_log(LOG_ERROR, "unsupported AAudio format %d", (int)format);
        return AAUDIO_ERROR_INVALID_FORMAT;
    }
    if (channelCount < 1 || channelCount > 8) {
        return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    }
    if (sampleRate < 8000 || sampleRate > 192000) {
        return AAUDIO_ERROR_INVALID_RATE;
    }

    AAudioStream *s = (AAudioStream *)calloc(1, sizeof(*s));
    if (s == NULL) {
        return AAUDIO_ERROR_NO_MEMORY;
    }

    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    int prc = pthread_cond_init(&s->cond, &cattr);
    pthread_condattr_destroy(&cattr);
    if (prc != 0) {
        free(s);
        return AAUDIO_ERROR_INTERNAL;
    }
    pthread_mutex_init(&s->lock, NULL);

    s->state = AAUDIO_STREAM_STATE_OPEN;
    s->bufferSizeInFrames = 0;
    s->nativeStarted = false;
    s->sampleRate = sampleRate;
    s->hardwareSampleRate = sampleRate;
    s->channelCount = channelCount;
    s->hardwareChannelCount = channelCount;
    s->format = format;
    s->bytesPerFrame = channelCount * bytesPerSample;
    s->deviceId = builder->deviceId;
    s->sharingMode = builder->sharingMode;
    s->performanceMode = builder->performanceMode;
    s->direction = builder->direction;
    s->usage = builder->usage;
    s->contentType = builder->contentType;
    s->inputPreset = builder->inputPreset;
    s->allowedCapturePolicy = builder->allowedCapturePolicy;
    s->spatializationBehavior = builder->spatializationBehavior;
    s->isContentSpatialized = builder->isContentSpatialized;
    s->privacySensitive = builder->privacySensitive;
    s->channelMask = builder->channelMask;
    s->dataCallback = builder->dataCallback;
    s->dataCallbackUserData = builder->dataCallbackUserData;
    s->errorCallback = builder->errorCallback;
    s->errorCallbackUserData = builder->errorCallbackUserData;
    s->callbackFrames = 0;

    if (builder->sessionId == AAUDIO_SESSION_ID_ALLOCATE) {
        int32_t id = __atomic_fetch_add(&g_next_session_id, 1, __ATOMIC_RELAXED);
        if (id <= 0) {
            id = 1;
            __atomic_store_n(&g_next_session_id, 2, __ATOMIC_RELAXED);
        }
        s->sessionId = id;
    } else {
        s->sessionId = builder->sessionId;
    }

    OH_AudioStream_LatencyMode latency =
        shim_latency_for_perf(builder->performanceMode);
    OH_AudioRenderer *renderer = NULL;
    OH_AudioStream_Result res = shim_create_oh_renderer(
        builder, s, sampleRate, channelCount, ohFormat, latency, &renderer);

    if (res != AUDIOSTREAM_SUCCESS && latency == AUDIOSTREAM_LATENCY_MODE_FAST) {
        shim_log(LOG_WARN,
                 "fast latency path rejected (%d), retrying NORMAL", (int)res);
        latency = AUDIOSTREAM_LATENCY_MODE_NORMAL;
        renderer = NULL;
        res = shim_create_oh_renderer(builder, s, sampleRate, channelCount,
                                      ohFormat, latency, &renderer);
    }

    if (res != AUDIOSTREAM_SUCCESS || renderer == NULL) {
        int32_t mapped = shim_map_oh_result(res);
        shim_log(LOG_ERROR,
                 "OH renderer creation failed (rate=%d ch=%d fmt=%d): %d -> %d",
                 (int)sampleRate, (int)channelCount, (int)format, (int)res,
                 (int)mapped);
        pthread_mutex_destroy(&s->lock);
        pthread_cond_destroy(&s->cond);
        free(s);
        return mapped;
    }

    s->renderer = renderer;
    s->latencyMode = latency;

    /* Read back negotiated parameters from OHAudio where available. */
    int32_t actual = 0;
    if (OH_AudioRenderer_GetSamplingRate(renderer, &actual) ==
            AUDIOSTREAM_SUCCESS && actual > 0) {
        s->sampleRate = actual;
        s->hardwareSampleRate = actual;
    }
    actual = 0;
    if (OH_AudioRenderer_GetChannelCount(renderer, &actual) ==
            AUDIOSTREAM_SUCCESS && actual > 0) {
        s->hardwareChannelCount = actual;
        if (actual != channelCount) {
            shim_log(LOG_WARN,
                     "channel count mismatch: requested %d, native %d "
                     "(keeping requested frame layout)",
                     (int)channelCount, (int)actual);
        }
    }
    OH_AudioStream_SampleFormat actualFmt = AUDIOSTREAM_SAMPLE_F32LE;
    if (OH_AudioRenderer_GetSampleFormat(renderer, &actualFmt) ==
        AUDIOSTREAM_SUCCESS) {
        int32_t mappedFmt = shim_oh_format_to_aaudio(actualFmt);
        if (mappedFmt != AAUDIO_FORMAT_INVALID && mappedFmt != format) {
            shim_log(LOG_WARN,
                     "sample format mismatch: requested %d, native %d "
                     "(keeping requested frame layout)",
                     (int)format, (int)mappedFmt);
        }
    }

    int32_t nativeCbFrames = 0;
    bool haveCbFrames = false;
    if (OH_AudioRenderer_GetFrameSizeInCallback(renderer, &nativeCbFrames) ==
            AUDIOSTREAM_SUCCESS && nativeCbFrames > 0) {
        haveCbFrames = true;
    }

    if (builder->framesPerDataCallback > 0) {
        s->framesPerDataCallback = builder->framesPerDataCallback;
        s->framesPerBurst =
            haveCbFrames && nativeCbFrames <= builder->framesPerDataCallback
                ? nativeCbFrames
                : shim_estimate_frames_per_burst(s->sampleRate, latency);
    } else {
        s->framesPerBurst =
            haveCbFrames ? nativeCbFrames
                         : shim_estimate_frames_per_burst(s->sampleRate, latency);
        s->framesPerDataCallback = s->framesPerBurst;
    }
    if (s->framesPerBurst < 1) {
        s->framesPerBurst = 1;
    }

    int32_t capacity = builder->bufferCapacityInFrames;
    int32_t minCapacity = s->framesPerBurst * 2;
    if (capacity < minCapacity) {
        capacity = minCapacity;
    }
    s->bufferCapacityInFrames = capacity;
    s->bufferSizeInFrames = capacity;

    *streamOut = s;

    shim_log(LOG_INFO,
             "opened stream %p: %d Hz, %d ch, fmt %d (%d B/frame), "
             "latency %s, burst %d, cap %d, callback %d frames",
             (void *)s, (int)s->sampleRate, (int)s->channelCount,
             (int)s->format, (int)s->bytesPerFrame,
             latency == AUDIOSTREAM_LATENCY_MODE_FAST ? "FAST" : "NORMAL",
             (int)s->framesPerBurst, (int)s->bufferCapacityInFrames,
             (int)s->framesPerDataCallback);

    return AAUDIO_OK;
}

/* ------------------------------------------------------------------ */
/* Stream lifecycle                                                   */
/* ------------------------------------------------------------------ */

aaudio_result_t AAudioStream_close(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }

    pthread_mutex_lock(&stream->lock);
    int32_t prevState = stream->state;
    if (prevState == AAUDIO_STREAM_STATE_CLOSING ||
        prevState == AAUDIO_STREAM_STATE_CLOSED) {
        pthread_mutex_unlock(&stream->lock);
        return AAUDIO_ERROR_INVALID_STATE;
    }
    bool wasStarted = stream->nativeStarted;
    stream->nativeStarted = false;
    stream->state = AAUDIO_STREAM_STATE_CLOSING;
    pthread_cond_broadcast(&stream->cond);
    OH_AudioRenderer *renderer = stream->renderer;
    pthread_mutex_unlock(&stream->lock);

    if (renderer != NULL) {
        if (wasStarted) {
            OH_AudioStream_Result sres = OH_AudioRenderer_Stop(renderer);
            if (sres != AUDIOSTREAM_SUCCESS &&
                sres != AUDIOSTREAM_ERROR_ILLEGAL_STATE) {
                shim_log(LOG_WARN, "OH_AudioRenderer_Stop on close: %d",
                         (int)sres);
            }
        }
        OH_AudioStream_Result rres = OH_AudioRenderer_Release(renderer);
        if (rres != AUDIOSTREAM_SUCCESS) {
            shim_log(LOG_WARN, "OH_AudioRenderer_Release: %d", (int)rres);
        }
        stream->renderer = NULL;
    }

    pthread_mutex_lock(&stream->lock);
    stream->state = AAUDIO_STREAM_STATE_CLOSED;
    pthread_cond_broadcast(&stream->cond);
    pthread_mutex_unlock(&stream->lock);

    pthread_cond_destroy(&stream->cond);
    pthread_mutex_destroy(&stream->lock);
    shim_log(LOG_INFO, "closed stream %p", (void *)stream);
    free(stream);
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_requestStart(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }

    pthread_mutex_lock(&stream->lock);
    int32_t state = stream->state;
    if (state == AAUDIO_STREAM_STATE_STARTED ||
        state == AAUDIO_STREAM_STATE_STARTING) {
        pthread_mutex_unlock(&stream->lock);
        return AAUDIO_OK;
    }
    if (state != AAUDIO_STREAM_STATE_OPEN &&
        state != AAUDIO_STREAM_STATE_PAUSED &&
        state != AAUDIO_STREAM_STATE_STOPPED &&
        state != AAUDIO_STREAM_STATE_FLUSHED) {
        pthread_mutex_unlock(&stream->lock);
        return AAUDIO_ERROR_INVALID_STATE;
    }
    stream->state = AAUDIO_STREAM_STATE_STARTING;
    pthread_cond_broadcast(&stream->cond);
    OH_AudioRenderer *renderer = stream->renderer;
    pthread_mutex_unlock(&stream->lock);

    OH_AudioStream_Result res = AUDIOSTREAM_ERROR_SYSTEM;
    if (renderer != NULL) {
        res = OH_AudioRenderer_Start(renderer);
    }

    pthread_mutex_lock(&stream->lock);
    if (res == AUDIOSTREAM_SUCCESS) {
        stream->nativeStarted = true;
        if (stream->state == AAUDIO_STREAM_STATE_STARTING) {
            stream->state = AAUDIO_STREAM_STATE_STARTED;
        }
    } else if (stream->state == AAUDIO_STREAM_STATE_STARTING) {
        stream->state = AAUDIO_STREAM_STATE_OPEN;
    }
    pthread_cond_broadcast(&stream->cond);
    pthread_mutex_unlock(&stream->lock);

    if (res != AUDIOSTREAM_SUCCESS) {
        shim_log(LOG_ERROR, "OH_AudioRenderer_Start failed: %d", (int)res);
        return shim_map_oh_result(res);
    }
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_requestStop(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }

    pthread_mutex_lock(&stream->lock);
    int32_t state = stream->state;
    if (state == AAUDIO_STREAM_STATE_CLOSING ||
        state == AAUDIO_STREAM_STATE_CLOSED ||
        state == AAUDIO_STREAM_STATE_DISCONNECTED) {
        pthread_mutex_unlock(&stream->lock);
        return AAUDIO_ERROR_INVALID_STATE;
    }
    if (!stream->nativeStarted) {
        /* Never started (or already stopped natively): nothing to stop. */
        stream->state = AAUDIO_STREAM_STATE_STOPPED;
        pthread_cond_broadcast(&stream->cond);
        pthread_mutex_unlock(&stream->lock);
        return AAUDIO_OK;
    }
    stream->state = AAUDIO_STREAM_STATE_STOPPING;
    pthread_cond_broadcast(&stream->cond);
    OH_AudioRenderer *renderer = stream->renderer;
    pthread_mutex_unlock(&stream->lock);

    OH_AudioStream_Result res = AUDIOSTREAM_ERROR_SYSTEM;
    if (renderer != NULL) {
        res = OH_AudioRenderer_Stop(renderer);
    }

    pthread_mutex_lock(&stream->lock);
    stream->nativeStarted = false;
    stream->state = AAUDIO_STREAM_STATE_STOPPED;
    pthread_cond_broadcast(&stream->cond);
    pthread_mutex_unlock(&stream->lock);

    if (res != AUDIOSTREAM_SUCCESS &&
        res != AUDIOSTREAM_ERROR_ILLEGAL_STATE) {
        shim_log(LOG_WARN, "OH_AudioRenderer_Stop failed: %d", (int)res);
        return shim_map_oh_result(res);
    }
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_requestPause(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }

    pthread_mutex_lock(&stream->lock);
    int32_t state = stream->state;
    if (state == AAUDIO_STREAM_STATE_PAUSED) {
        pthread_mutex_unlock(&stream->lock);
        return AAUDIO_OK;
    }
    if (state == AAUDIO_STREAM_STATE_CLOSING ||
        state == AAUDIO_STREAM_STATE_CLOSED ||
        state == AAUDIO_STREAM_STATE_DISCONNECTED) {
        pthread_mutex_unlock(&stream->lock);
        return AAUDIO_ERROR_INVALID_STATE;
    }
    stream->state = AAUDIO_STREAM_STATE_PAUSING;
    pthread_cond_broadcast(&stream->cond);
    OH_AudioRenderer *renderer = stream->renderer;
    pthread_mutex_unlock(&stream->lock);

    OH_AudioStream_Result res = AUDIOSTREAM_ERROR_SYSTEM;
    if (renderer != NULL) {
        res = OH_AudioRenderer_Pause(renderer);
    }

    pthread_mutex_lock(&stream->lock);
    if (res == AUDIOSTREAM_SUCCESS) {
        stream->state = AAUDIO_STREAM_STATE_PAUSED;
    } else if (stream->state == AAUDIO_STREAM_STATE_PAUSING) {
        stream->state = AAUDIO_STREAM_STATE_STARTED;
    }
    pthread_cond_broadcast(&stream->cond);
    pthread_mutex_unlock(&stream->lock);

    if (res != AUDIOSTREAM_SUCCESS) {
        shim_log(LOG_WARN, "OH_AudioRenderer_Pause failed: %d", (int)res);
        return shim_map_oh_result(res);
    }
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_requestFlush(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }

    pthread_mutex_lock(&stream->lock);
    int32_t state = stream->state;
    if (state == AAUDIO_STREAM_STATE_CLOSING ||
        state == AAUDIO_STREAM_STATE_CLOSED ||
        state == AAUDIO_STREAM_STATE_DISCONNECTED) {
        pthread_mutex_unlock(&stream->lock);
        return AAUDIO_ERROR_INVALID_STATE;
    }
    stream->state = AAUDIO_STREAM_STATE_FLUSHING;
    pthread_cond_broadcast(&stream->cond);
    OH_AudioRenderer *renderer = stream->renderer;
    pthread_mutex_unlock(&stream->lock);

    OH_AudioStream_Result res = AUDIOSTREAM_ERROR_SYSTEM;
    if (renderer != NULL) {
        res = OH_AudioRenderer_Flush(renderer);
    }

    pthread_mutex_lock(&stream->lock);
    if (res == AUDIOSTREAM_SUCCESS) {
        stream->state = AAUDIO_STREAM_STATE_FLUSHED;
    } else if (stream->state == AAUDIO_STREAM_STATE_FLUSHING) {
        stream->state = AAUDIO_STREAM_STATE_PAUSED;
    }
    pthread_cond_broadcast(&stream->cond);
    pthread_mutex_unlock(&stream->lock);

    if (res != AUDIOSTREAM_SUCCESS) {
        shim_log(LOG_WARN, "OH_AudioRenderer_Flush failed: %d", (int)res);
        return shim_map_oh_result(res);
    }
    return AAUDIO_OK;
}

aaudio_stream_state_t AAudioStream_getState(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    pthread_mutex_lock(&stream->lock);
    int32_t state = stream->state;
    pthread_mutex_unlock(&stream->lock);
    return state;
}

aaudio_result_t AAudioStream_waitForStateChange(
    AAudioStream *stream, aaudio_stream_state_t inputState,
    aaudio_stream_state_t *nextState, int64_t timeoutNanoseconds)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }

    int32_t current = 0;

    if (timeoutNanoseconds < 0) {
        pthread_mutex_lock(&stream->lock);
        while (stream->state == inputState) {
            pthread_cond_wait(&stream->cond, &stream->lock);
        }
        current = stream->state;
        pthread_mutex_unlock(&stream->lock);
        if (nextState != NULL) {
            *nextState = current;
        }
        return AAUDIO_OK;
    }

    if (timeoutNanoseconds == 0) {
        pthread_mutex_lock(&stream->lock);
        current = stream->state;
        pthread_mutex_unlock(&stream->lock);
        if (nextState != NULL) {
            *nextState = current;
        }
        return (current != inputState) ? AAUDIO_OK : AAUDIO_ERROR_TIMEOUT;
    }

    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    int64_t addSec = timeoutNanoseconds / 1000000000LL;
    int64_t addNsec = timeoutNanoseconds % 1000000000LL;
    int64_t totalNsec = (int64_t)deadline.tv_nsec + addNsec;
    addSec += totalNsec / 1000000000LL;
    totalNsec %= 1000000000LL;
    int64_t totalSec = (int64_t)deadline.tv_sec + addSec;
    if (totalSec > (int64_t)INT32_MAX) {
        totalSec = (int64_t)INT32_MAX;
    }
    deadline.tv_sec = (time_t)totalSec;
    deadline.tv_nsec = (long)totalNsec;

    pthread_mutex_lock(&stream->lock);
    while (stream->state == inputState) {
        int rc = pthread_cond_timedwait(&stream->cond, &stream->lock,
                                        &deadline);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    current = stream->state;
    pthread_mutex_unlock(&stream->lock);

    if (nextState != NULL) {
        *nextState = current;
    }
    return (current != inputState) ? AAUDIO_OK : AAUDIO_ERROR_TIMEOUT;
}

/* ------------------------------------------------------------------ */
/* Stream configuration queries                                       */
/* ------------------------------------------------------------------ */

aaudio_result_t AAudioStream_setBufferSizeInFrames(AAudioStream *stream,
                                                   int32_t numFrames)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    if (numFrames < 0) {
        return AAUDIO_ERROR_OUT_OF_RANGE;
    }
    pthread_mutex_lock(&stream->lock);
    int32_t capacity = stream->bufferCapacityInFrames;
    int32_t minFrames = stream->framesPerBurst > 0 ? stream->framesPerBurst : 1;
    if (numFrames > capacity) {
        numFrames = capacity;
    }
    if (numFrames < minFrames) {
        numFrames = minFrames;
    }
    if (numFrames > capacity) {
        numFrames = capacity;
    }
    stream->bufferSizeInFrames = numFrames;
    pthread_mutex_unlock(&stream->lock);
    return numFrames;
}

int32_t AAudioStream_getBufferSizeInFrames(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    pthread_mutex_lock(&stream->lock);
    int32_t value = stream->bufferSizeInFrames;
    pthread_mutex_unlock(&stream->lock);
    return value;
}

int32_t AAudioStream_getBufferCapacityInFrames(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->bufferCapacityInFrames;
}

int32_t AAudioStream_getFramesPerBurst(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->framesPerBurst;
}

int32_t AAudioStream_getFramesPerDataCallback(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->framesPerDataCallback;
}

int32_t AAudioStream_getXRunCount(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    OH_AudioRenderer *renderer = stream->renderer;
    if (renderer != NULL) {
        uint32_t underflows = 0;
        if (OH_AudioRenderer_GetUnderflowCount(renderer, &underflows) ==
            AUDIOSTREAM_SUCCESS) {
            return underflows > (uint32_t)INT32_MAX ? INT32_MAX
                                                    : (int32_t)underflows;
        }
    }
    return 0;
}

int32_t AAudioStream_getSampleRate(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->sampleRate;
}

int32_t AAudioStream_getHardwareSampleRate(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->hardwareSampleRate;
}

int32_t AAudioStream_getChannelCount(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->channelCount;
}

int32_t AAudioStream_getHardwareChannelCount(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->hardwareChannelCount;
}

int32_t AAudioStream_getSamplesPerFrame(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->channelCount;
}

int32_t AAudioStream_getDeviceId(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->deviceId;
}

int32_t AAudioStream_getFormat(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->format;
}

int32_t AAudioStream_getHardwareFormat(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->format;
}

int32_t AAudioStream_getSharingMode(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->sharingMode;
}

int32_t AAudioStream_getPerformanceMode(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->performanceMode;
}

int32_t AAudioStream_getDirection(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->direction;
}

int64_t AAudioStream_getFramesWritten(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    OH_AudioRenderer *renderer = stream->renderer;
    if (renderer != NULL) {
        int64_t frames = 0;
        if (OH_AudioRenderer_GetFramesWritten(renderer, &frames) ==
            AUDIOSTREAM_SUCCESS) {
            return frames;
        }
    }
    return __atomic_load_n(&stream->callbackFrames, __ATOMIC_RELAXED);
}

int64_t AAudioStream_getFramesRead(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    /* For an output stream the closest OHAudio counter is the written frame
     * count (OHAudio does not expose a separate consumption counter here). */
    return AAudioStream_getFramesWritten(stream);
}

int32_t AAudioStream_getSessionId(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->sessionId;
}

aaudio_result_t AAudioStream_getTimestamp(AAudioStream *stream, clockid_t clockid,
                                          int64_t *framePosition,
                                          int64_t *timeNanoseconds)
{
    if (stream == NULL || framePosition == NULL || timeNanoseconds == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    OH_AudioRenderer *renderer = stream->renderer;
    if (renderer == NULL) {
        return AAUDIO_ERROR_INVALID_STATE;
    }
    OH_AudioStream_Result res =
        OH_AudioRenderer_GetTimestamp(renderer, clockid, framePosition,
                                      timeNanoseconds);
    return shim_map_oh_result(res);
}

int32_t AAudioStream_getUsage(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->usage;
}

int32_t AAudioStream_getContentType(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->contentType;
}

int32_t AAudioStream_getSpatializationBehavior(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->spatializationBehavior;
}

bool AAudioStream_isContentSpatialized(AAudioStream *stream)
{
    if (stream == NULL) {
        return false;
    }
    return stream->isContentSpatialized;
}

int32_t AAudioStream_getInputPreset(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->inputPreset;
}

int32_t AAudioStream_getAllowedCapturePolicy(AAudioStream *stream)
{
    if (stream == NULL) {
        return AAUDIO_ERROR_NULL;
    }
    return stream->allowedCapturePolicy;
}

bool AAudioStream_isPrivacySensitive(AAudioStream *stream)
{
    if (stream == NULL) {
        return false;
    }
    return stream->privacySensitive;
}

aaudio_channel_mask_t AAudioStream_getChannelMask(AAudioStream *stream)
{
    if (stream == NULL) {
        return 0;
    }
    return stream->channelMask;
}

bool AAudioStream_isMMapUsed(AAudioStream *stream)
{
    (void)stream;
    /* OHAudio's renderer has no AAudio MMap transport; always report false. */
    return false;
}

/* ------------------------------------------------------------------ */
/* Blocking I/O (not used by FMOD's callback-driven output path)      */
/* ------------------------------------------------------------------ */

aaudio_result_t AAudioStream_read(AAudioStream *stream, void *buffer,
                                  int32_t numFrames, int64_t timeoutNanoseconds)
{
    (void)stream;
    (void)buffer;
    (void)numFrames;
    (void)timeoutNanoseconds;
    return AAUDIO_ERROR_UNIMPLEMENTED;
}

aaudio_result_t AAudioStream_write(AAudioStream *stream, const void *buffer,
                                   int32_t numFrames,
                                   int64_t timeoutNanoseconds)
{
    (void)stream;
    (void)buffer;
    (void)numFrames;
    (void)timeoutNanoseconds;
    return AAUDIO_ERROR_UNIMPLEMENTED;
}

/* ------------------------------------------------------------------ */
/* Diagnostics helpers                                                */
/* ------------------------------------------------------------------ */

const char *AAudio_convertResultToText(aaudio_result_t returnCode)
{
    switch (returnCode) {
        case AAUDIO_OK:
            return "AAUDIO_OK";
        case AAUDIO_ERROR_DISCONNECTED:
            return "AAUDIO_ERROR_DISCONNECTED";
        case AAUDIO_ERROR_ILLEGAL_ARGUMENT:
            return "AAUDIO_ERROR_ILLEGAL_ARGUMENT";
        case AAUDIO_ERROR_INTERNAL:
            return "AAUDIO_ERROR_INTERNAL";
        case AAUDIO_ERROR_INVALID_STATE:
            return "AAUDIO_ERROR_INVALID_STATE";
        case AAUDIO_ERROR_INVALID_HANDLE:
            return "AAUDIO_ERROR_INVALID_HANDLE";
        case AAUDIO_ERROR_UNIMPLEMENTED:
            return "AAUDIO_ERROR_UNIMPLEMENTED";
        case AAUDIO_ERROR_UNAVAILABLE:
            return "AAUDIO_ERROR_UNAVAILABLE";
        case AAUDIO_ERROR_NO_FREE_HANDLES:
            return "AAUDIO_ERROR_NO_FREE_HANDLES";
        case AAUDIO_ERROR_NO_MEMORY:
            return "AAUDIO_ERROR_NO_MEMORY";
        case AAUDIO_ERROR_NULL:
            return "AAUDIO_ERROR_NULL";
        case AAUDIO_ERROR_TIMEOUT:
            return "AAUDIO_ERROR_TIMEOUT";
        case AAUDIO_ERROR_WOULD_BLOCK:
            return "AAUDIO_ERROR_WOULD_BLOCK";
        case AAUDIO_ERROR_INVALID_FORMAT:
            return "AAUDIO_ERROR_INVALID_FORMAT";
        case AAUDIO_ERROR_OUT_OF_RANGE:
            return "AAUDIO_ERROR_OUT_OF_RANGE";
        case AAUDIO_ERROR_NO_SERVICE:
            return "AAUDIO_ERROR_NO_SERVICE";
        case AAUDIO_ERROR_INVALID_RATE:
            return "AAUDIO_ERROR_INVALID_RATE";
        default:
            return "AAUDIO_ERROR_UNRECOGNIZED";
    }
}

const char *AAudio_convertStreamStateToText(aaudio_stream_state_t state)
{
    switch (state) {
        case AAUDIO_STREAM_STATE_UNINITIALIZED:
            return "UNINITIALIZED";
        case AAUDIO_STREAM_STATE_UNKNOWN:
            return "UNKNOWN";
        case AAUDIO_STREAM_STATE_OPEN:
            return "OPEN";
        case AAUDIO_STREAM_STATE_STARTING:
            return "STARTING";
        case AAUDIO_STREAM_STATE_STARTED:
            return "STARTED";
        case AAUDIO_STREAM_STATE_PAUSING:
            return "PAUSING";
        case AAUDIO_STREAM_STATE_PAUSED:
            return "PAUSED";
        case AAUDIO_STREAM_STATE_FLUSHING:
            return "FLUSHING";
        case AAUDIO_STREAM_STATE_FLUSHED:
            return "FLUSHED";
        case AAUDIO_STREAM_STATE_STOPPING:
            return "STOPPING";
        case AAUDIO_STREAM_STATE_STOPPED:
            return "STOPPED";
        case AAUDIO_STREAM_STATE_CLOSING:
            return "CLOSING";
        case AAUDIO_STREAM_STATE_CLOSED:
            return "CLOSED";
        case AAUDIO_STREAM_STATE_DISCONNECTED:
            return "DISCONNECTED";
        default:
            return "UNRECOGNIZED";
    }
}
