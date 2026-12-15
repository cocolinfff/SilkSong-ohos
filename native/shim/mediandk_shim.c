/*
 * mediandk_shim.c -> libmediandk_shim.so
 *
 * OpenHarmony does not ship a libmediandk.so.  Unity's libunity.so imports
 * 67 symbols from it (52 functions + 15 AMEDIAFORMAT_KEY_* globals).
 *
 * This shim implements the executed subset (AMediaDataSource, AMediaFormat,
 * AMediaExtractor, AMediaCodec in CPU ByteBuffer/NV12 mode) on top of the
 * OpenHarmony AVCodec APIs:
 *
 *   OH_AVSource / OH_AVDemuxer  <- AMediaExtractor
 *   OH_VideoDecoder             <- AMediaCodec (async callbacks bridged to
 *                                  synchronous index queues)
 *
 * AImageReader_*, AImage_* and AHardwareBuffer_* stay as safe stubs: Unity under
 * Vulkan (no VK_ANDROID_external_memory_android_hardware_buffer) always uses
 * mode 1 CPU buffer output and never creates an AImageReader.
 *
 * See docs/M4_VIDEO_DESIGN.md for the reverse-engineered call contract.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <hilog/log.h>
#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#include <multimedia/player_framework/native_avdemuxer.h>
#include <multimedia/player_framework/native_avformat.h>
#include <multimedia/player_framework/native_avsource.h>

#include "android_compat.h"

/* ------------------------------------------------------------------ */
/* Logging (HiLog, tag MediaNdkShim)                                  */
/* ------------------------------------------------------------------ */

#ifndef SHIM_LOG_DOMAIN
#define SHIM_LOG_DOMAIN 0x0000u
#endif

#define SHIM_LOG_TAG "MediaNdkShim"

static void shim_log(LogLevel level, const char *fmt, ...)
{
    char buf[900];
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

#define LOGI(...) shim_log(LOG_INFO, __VA_ARGS__)
#define LOGW(...) shim_log(LOG_WARN, __VA_ARGS__)
#define LOGE(...) shim_log(LOG_ERROR, __VA_ARGS__)

/* ------------------------------------------------------------------ */
/* media_status_t                                                     */
/* ------------------------------------------------------------------ */

typedef enum {
    AMEDIA_OK = 0,
    AMEDIA_ERROR_BASE = -10000,
    AMEDIA_ERROR_UNKNOWN = AMEDIA_ERROR_BASE,
    AMEDIA_ERROR_MALFORMED,
    AMEDIA_ERROR_UNSUPPORTED,
    AMEDIA_ERROR_INVALID_OBJECT,
    AMEDIA_ERROR_INVALID_PARAMETER,
    AMEDIA_ERROR_INVALID_OPERATION,
    AMEDIA_ERROR_END_OF_STREAM,
    AMEDIA_ERROR_IO,
    AMEDIA_ERROR_WOULD_BLOCK,
} media_status_t;

/* ------------------------------------------------------------------ */
/* opaque types                                                       */
/* ------------------------------------------------------------------ */

typedef struct AMediaCodec AMediaCodec;
typedef struct AMediaCrypto AMediaCrypto;
typedef struct AMediaExtractor AMediaExtractor;
typedef struct AMediaFormat AMediaFormat;
typedef struct AMediaDataSource AMediaDataSource;
typedef struct AImageReader AImageReader;
typedef struct AImage AImage;
typedef struct AHardwareBuffer AHardwareBuffer;

/* ------------------------------------------------------------------ */
/* typedefs / POD structs                                             */
/* ------------------------------------------------------------------ */

typedef struct AMediaCodecBufferInfo {
    int32_t offset;
    int32_t size;
    int64_t presentationTimeUs;
    uint32_t flags;
} AMediaCodecBufferInfo;

typedef struct AHardwareBuffer_Desc {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t format;
    uint64_t usage;
    uint32_t stride;
    uint32_t rfu0;
    uint64_t rfu1;
} AHardwareBuffer_Desc;

typedef struct AImageReader_ImageListener {
    void *context;
    void (*onImageAvailable)(void *context, AImageReader *reader);
} AImageReader_ImageListener;

typedef struct AImageReader_BufferRemovedListener {
    void *context;
    void (*onBufferRemoved)(void *context, AImageReader *reader,
                            AHardwareBuffer *buffer);
} AImageReader_BufferRemovedListener;

typedef ssize_t (*AMediaDataSource_readAt)(void *userdata, off64_t offset,
                                           void *buffer, size_t size);
typedef ssize_t (*AMediaDataSource_getSize)(void *userdata);
typedef void (*AMediaDataSource_close)(void *userdata);

typedef enum {
    AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC = 0,
    AMEDIAEXTRACTOR_SEEK_NEXT_SYNC = 1,
    AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC = 2,
    AMEDIAEXTRACTOR_SEEK_CLOSEST = 3,
} AMediaExtractor_seekMode;

/* Android buffer flags (NdkMediaCodec.h). */
enum {
    AMEDIACODEC_BUFFER_FLAG_KEY_FRAME = 1,
    AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG = 2,
    AMEDIACODEC_BUFFER_FLAG_EOS = 4,
    AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED = -2,
    AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED = -3,
    AMEDIACODEC_INFO_TRY_AGAIN_LATER = -1,
};

/* ------------------------------------------------------------------ */
/* AMEDIAFORMAT_KEY_* data globals                                    */
/* ------------------------------------------------------------------ */

const char *AMEDIAFORMAT_KEY_CHANNEL_COUNT = "channel-count";
const char *AMEDIAFORMAT_KEY_COLOR_FORMAT = "color-format";
const char *AMEDIAFORMAT_KEY_COLOR_RANGE = "color-range";
const char *AMEDIAFORMAT_KEY_COLOR_STANDARD = "color-standard";
const char *AMEDIAFORMAT_KEY_DURATION = "durationUs";
const char *AMEDIAFORMAT_KEY_ENCODER_DELAY = "encoder-delay";
const char *AMEDIAFORMAT_KEY_FRAME_RATE = "frame-rate";
const char *AMEDIAFORMAT_KEY_HEIGHT = "height";
const char *AMEDIAFORMAT_KEY_LANGUAGE = "language";
const char *AMEDIAFORMAT_KEY_MIME = "mime";
const char *AMEDIAFORMAT_KEY_ROTATION = "rotation-degrees";
const char *AMEDIAFORMAT_KEY_SAMPLE_RATE = "sample-rate";
const char *AMEDIAFORMAT_KEY_SLICE_HEIGHT = "slice-height";
const char *AMEDIAFORMAT_KEY_STRIDE = "stride";
const char *AMEDIAFORMAT_KEY_WIDTH = "width";

/* ------------------------------------------------------------------ */
/* AMediaFormat: simple string-keyed value bag                        */
/* ------------------------------------------------------------------ */

typedef enum {
    MF_INT,
    MF_LONG,
    MF_FLOAT,
    MF_STR,
} MfKind;

typedef struct MfEntry {
    char *key;
    MfKind kind;
    int64_t i;
    double f;
    char *s;
} MfEntry;

#define MF_MAX_ENTRIES 48

struct AMediaFormat {
    MfEntry entries[MF_MAX_ENTRIES];
    int count;
};

static char *dup_str(const char *s)
{
    if (!s) {
        return NULL;
    }
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) {
        memcpy(p, s, n);
    }
    return p;
}

static AMediaFormat *mf_new(void)
{
    AMediaFormat *f = (AMediaFormat *)calloc(1, sizeof(*f));
    return f;
}

static void mf_free(AMediaFormat *f)
{
    if (!f) {
        return;
    }
    for (int k = 0; k < f->count; ++k) {
        free(f->entries[k].key);
        free(f->entries[k].s);
    }
    free(f);
}

static const MfEntry *mf_find(const AMediaFormat *f, const char *key)
{
    if (!f || !key) {
        return NULL;
    }
    for (int k = 0; k < f->count; ++k) {
        if (f->entries[k].key && strcmp(f->entries[k].key, key) == 0) {
            return &f->entries[k];
        }
    }
    return NULL;
}

static MfEntry *mf_put_slot(AMediaFormat *f, const char *key)
{
    if (!f || !key) {
        return NULL;
    }
    for (int k = 0; k < f->count; ++k) {
        if (f->entries[k].key && strcmp(f->entries[k].key, key) == 0) {
            free(f->entries[k].s);
            f->entries[k].s = NULL;
            return &f->entries[k];
        }
    }
    if (f->count >= MF_MAX_ENTRIES) {
        return NULL;
    }
    MfEntry *e = &f->entries[f->count];
    memset(e, 0, sizeof(*e));
    e->key = dup_str(key);
    if (!e->key) {
        return NULL;
    }
    f->count++;
    return e;
}

static void mf_put_int(AMediaFormat *f, const char *key, int64_t v)
{
    MfEntry *e = mf_put_slot(f, key);
    if (e) {
        e->kind = MF_INT;
        e->i = v;
    }
}

static void mf_put_long(AMediaFormat *f, const char *key, int64_t v)
{
    MfEntry *e = mf_put_slot(f, key);
    if (e) {
        e->kind = MF_LONG;
        e->i = v;
    }
}

static void mf_put_float(AMediaFormat *f, const char *key, double v)
{
    MfEntry *e = mf_put_slot(f, key);
    if (e) {
        e->kind = MF_FLOAT;
        e->f = v;
    }
}

static void mf_put_string(AMediaFormat *f, const char *key, const char *v)
{
    if (!v) {
        return;
    }
    MfEntry *e = mf_put_slot(f, key);
    if (e) {
        e->kind = MF_STR;
        e->s = dup_str(v);
    }
}

static bool mf_get_int(const AMediaFormat *f, const char *key, int64_t *out)
{
    const MfEntry *e = mf_find(f, key);
    if (!e) {
        return false;
    }
    if (e->kind == MF_INT || e->kind == MF_LONG) {
        if (out) {
            *out = e->i;
        }
        return true;
    }
    if (e->kind == MF_FLOAT) {
        if (out) {
            *out = (int64_t)e->f;
        }
        return true;
    }
    return false;
}

static bool mf_get_float(const AMediaFormat *f, const char *key, double *out)
{
    const MfEntry *e = mf_find(f, key);
    if (!e) {
        return false;
    }
    if (e->kind == MF_FLOAT) {
        if (out) {
            *out = e->f;
        }
        return true;
    }
    if (e->kind == MF_INT || e->kind == MF_LONG) {
        if (out) {
            *out = (double)e->i;
        }
        return true;
    }
    return false;
}

static const char *mf_get_str(const AMediaFormat *f, const char *key)
{
    const MfEntry *e = mf_find(f, key);
    if (e && e->kind == MF_STR) {
        return e->s;
    }
    return NULL;
}

static AMediaFormat *mf_clone(const AMediaFormat *src)
{
    AMediaFormat *dst = mf_new();
    if (!dst || !src) {
        return dst;
    }
    for (int k = 0; k < src->count; ++k) {
        const MfEntry *e = &src->entries[k];
        switch (e->kind) {
        case MF_INT:
            mf_put_int(dst, e->key, e->i);
            break;
        case MF_LONG:
            mf_put_long(dst, e->key, e->i);
            break;
        case MF_FLOAT:
            mf_put_float(dst, e->key, e->f);
            break;
        case MF_STR:
            mf_put_string(dst, e->key, e->s);
            break;
        }
    }
    return dst;
}

/* Public AMediaFormat API */

void AMediaFormat_delete(AMediaFormat *format)
{
    mf_free(format);
}

bool AMediaFormat_getFloat(AMediaFormat *format, const char *name, float *out)
{
    double v = 0.0;
    if (!format || !name || !out) {
        return false;
    }
    if (!mf_get_float(format, name, &v)) {
        *out = 0.0f;
        return false;
    }
    *out = (float)v;
    return true;
}

bool AMediaFormat_getInt32(AMediaFormat *format, const char *name, int32_t *out)
{
    int64_t v = 0;
    if (!format || !name || !out) {
        return false;
    }
    if (!mf_get_int(format, name, &v)) {
        *out = 0;
        return false;
    }
    *out = (int32_t)v;
    return true;
}

bool AMediaFormat_getInt64(AMediaFormat *format, const char *name, int64_t *out)
{
    int64_t v = 0;
    if (!format || !name || !out) {
        return false;
    }
    if (!mf_get_int(format, name, &v)) {
        *out = 0;
        return false;
    }
    *out = v;
    return true;
}

bool AMediaFormat_getString(AMediaFormat *format, const char *name,
                            const char **out)
{
    const char *s;
    if (!format || !name || !out) {
        return false;
    }
    s = mf_get_str(format, name);
    if (!s) {
        *out = NULL;
        return false;
    }
    *out = s;
    return true;
}

void AMediaFormat_setInt32(AMediaFormat *format, const char *name, int32_t value)
{
    if (format && name) {
        mf_put_int(format, name, value);
    }
}

/* ------------------------------------------------------------------ */
/* AMediaDataSource                                                   */
/* ------------------------------------------------------------------ */

struct AMediaDataSource {
    void *userdata;
    AMediaDataSource_readAt readAt;
    AMediaDataSource_getSize getSize;
    AMediaDataSource_close close;
    int32_t refs;          /* atomic; starts at 1 (caller's ref) */
    int closed;            /* atomic; close callback runs exactly once */
    pthread_mutex_t mu;    /* serializes readAt calls into Unity */
    bool mu_init;
    bool log_read_err;
    bool read_note;
};

static void ds_ref(AMediaDataSource *ds)
{
    if (ds) {
        __atomic_add_fetch(&ds->refs, 1, __ATOMIC_SEQ_CST);
    }
}

static void ds_unref(AMediaDataSource *ds)
{
    if (!ds) {
        return;
    }
    if (__atomic_sub_fetch(&ds->refs, 1, __ATOMIC_SEQ_CST) == 0) {
        if (ds->mu_init) {
            pthread_mutex_destroy(&ds->mu);
        }
        free(ds);
    }
}

static void ds_close_once(AMediaDataSource *ds)
{
    if (!ds) {
        return;
    }
    if (__atomic_exchange_n(&ds->closed, 1, __ATOMIC_SEQ_CST) == 0) {
        if (ds->close) {
            ds->close(ds->userdata);
        }
    }
}

static int32_t ds_read_trampoline(OH_AVBuffer *data, int32_t length,
                                  int64_t pos, void *userData)
{
    AMediaDataSource *ds = (AMediaDataSource *)userData;
    if (!ds || !ds->readAt || !data || length <= 0 || pos < 0) {
        return -1;
    }
    if (ds->mu_init) {
        pthread_mutex_lock(&ds->mu);
    }
    uint8_t *addr = OH_AVBuffer_GetAddr(data);
    int32_t cap = OH_AVBuffer_GetCapacity(data);
    int32_t want = length;
    if (cap > 0 && want > cap) {
        want = cap;
    }
    ssize_t got = -1;
    if (addr && want > 0) {
        got = ds->readAt(ds->userdata, (off64_t)pos, addr, (size_t)want);
    }
    if (ds->mu_init) {
        pthread_mutex_unlock(&ds->mu);
    }
    if (got < 0) {
        if (!ds->log_read_err) {
            ds->log_read_err = true;
            LOGE("dataSource.readAt pos=%lld len=%d -> %zd", (long long)pos,
                 (int)want, got);
        }
        return -1;
    }
    if (got > want) {
        got = want;
    }
    if (!ds->read_note) {
        ds->read_note = true;
        LOGI("dataSource.readAt first read pos=%lld want=%d got=%zd",
             (long long)pos, (int)want, got);
    }
    return (int32_t)got;
}

AMediaDataSource *AMediaDataSource_new(void)
{
    AMediaDataSource *ds = (AMediaDataSource *)calloc(1, sizeof(*ds));
    if (!ds) {
        return NULL;
    }
    ds->refs = 1;
    if (pthread_mutex_init(&ds->mu, NULL) == 0) {
        ds->mu_init = true;
    }
    return ds;
}

void AMediaDataSource_delete(AMediaDataSource *source)
{
    if (!source) {
        return;
    }
    /* No-op close on a plain delete: on Android the close callback is issued
     * by the extractor when it releases its reference. */
    ds_unref(source);
}

void AMediaDataSource_setUserdata(AMediaDataSource *source, void *userdata)
{
    if (source) {
        source->userdata = userdata;
    }
}

void AMediaDataSource_setReadAt(AMediaDataSource *source,
                                AMediaDataSource_readAt readAt)
{
    if (source) {
        source->readAt = readAt;
    }
}

void AMediaDataSource_setGetSize(AMediaDataSource *source,
                                 AMediaDataSource_getSize getSize)
{
    if (source) {
        source->getSize = getSize;
    }
}

void AMediaDataSource_setClose(AMediaDataSource *source,
                               AMediaDataSource_close close)
{
    if (source) {
        source->close = close;
    }
}

/* ------------------------------------------------------------------ */
/* MIME helpers                                                       */
/* ------------------------------------------------------------------ */

static const char *normalize_mime(const char *mime)
{
    if (!mime || !*mime) {
        return "video/x-vnd.on2.vp8";
    }
    if (strstr(mime, "vp8") || strstr(mime, "VP8")) {
        return "video/x-vnd.on2.vp8";
    }
    if (strstr(mime, "vp9") || strstr(mime, "VP9")) {
        return "video/x-vnd.on2.vp9";
    }
    if (strstr(mime, "avc") || strstr(mime, "AVC") ||
        strstr(mime, "h264") || strstr(mime, "H264")) {
        return "video/avc";
    }
    if (strstr(mime, "hevc") || strstr(mime, "HEVC")) {
        return "video/hevc";
    }
    if (strstr(mime, "vorbis")) {
        return "audio/vorbis";
    }
    if (strstr(mime, "mp4a") || strstr(mime, "aac")) {
        return "audio/mp4a-latm";
    }
    return mime;
}

/* OHOS AVCodec registers decoders under "video/vp8" / "video/vp9" rather
 * than Android's "video/x-vnd.on2.vp8" / "...vp9" (verified on MateBook Pro S
 * API 26: CreateByMime("video/x-vnd.on2.vp8") fails while "video/vp8" works). */
static const char *oh_decoder_mime(const char *android_mime)
{
    if (!android_mime) {
        return "video/vp8";
    }
    if (strstr(android_mime, "vp8") || strstr(android_mime, "VP8")) {
        return "video/vp8";
    }
    if (strstr(android_mime, "vp9") || strstr(android_mime, "VP9")) {
        return "video/vp9";
    }
    return normalize_mime(android_mime);
}

/* ------------------------------------------------------------------ */
/* AMediaExtractor                                                    */
/* ------------------------------------------------------------------ */

#define EXT_MAX_TRACKS 16
#define EXT_SCRATCH_INIT (4 * 1024 * 1024)
#define EXT_SCRATCH_MAX (64 * 1024 * 1024)

typedef struct ExtTrack {
    OH_AVBuffer *buf;      /* owned read buffer (also holds the sample) */
    int32_t cap;
    bool valid;            /* sample loaded, unread */
    bool eos;              /* no more samples on this track */
    bool eos_after;        /* current sample is the last one */
    int32_t size;
    int32_t offset;
    int64_t pts;
    uint32_t oh_flags;
} ExtTrack;

struct AMediaExtractor {
    OH_AVSource *source;
    OH_AVDemuxer *demuxer;
    int dup_fd;                 /* owned descriptor, -1 unless FD/path source */
    AMediaDataSource *custom;   /* extractor holds one reference */
    OH_AVDataSourceExt oh_ds;
    bool track_count_valid;
    int track_count;            /* visible (video-only) track count */
    int oh_index[EXT_MAX_TRACKS]; /* visible index -> OH demuxer track id */
    int64_t duration_us;        /* from source format, 0 if unknown */
    bool selected[EXT_MAX_TRACKS];
    ExtTrack tracks[EXT_MAX_TRACKS];
    bool has_cur;
    int cur_track;
    bool logged_track_fmt[EXT_MAX_TRACKS];
    bool logged_read_eos;
    bool logged_seek;
};

/* Release demuxer/source/fd/custom; leaves the extractor reusable. */
static void ext_reset_source(AMediaExtractor *e)
{
    if (!e) {
        return;
    }
    for (int t = 0; t < EXT_MAX_TRACKS; ++t) {
        if (e->tracks[t].buf) {
            OH_AVBuffer_Destroy(e->tracks[t].buf);
            e->tracks[t].buf = NULL;
        }
        memset(&e->tracks[t], 0, sizeof(e->tracks[t]));
        e->selected[t] = false;
        e->logged_track_fmt[t] = false;
    }
    e->has_cur = false;
    e->cur_track = -1;
    if (e->demuxer) {
        OH_AVDemuxer_Destroy(e->demuxer);
        e->demuxer = NULL;
    }
    if (e->source) {
        OH_AVSource_Destroy(e->source);
        e->source = NULL;
    }
    if (e->dup_fd >= 0) {
        close(e->dup_fd);
        e->dup_fd = -1;
    }
    if (e->custom) {
        AMediaDataSource *ds = e->custom;
        e->custom = NULL;
        ds_close_once(ds);
        ds_unref(ds);
    }
    e->track_count_valid = false;
    e->track_count = 0;
    e->duration_us = 0;
    for (int t = 0; t < EXT_MAX_TRACKS; ++t) {
        e->oh_index[t] = -1;
    }
    e->logged_read_eos = false;
    e->logged_seek = false;
    memset(&e->oh_ds, 0, sizeof(e->oh_ds));
}

static int ext_query_track_count(AMediaExtractor *e)
{
    if (!e) {
        return 0;
    }
    if (e->track_count_valid) {
        return e->track_count;
    }
    if (!e->source) {
        return 0;
    }
    OH_AVFormat *sf = OH_AVSource_GetSourceFormat(e->source);
    if (!sf) {
        LOGE("OH_AVSource_GetSourceFormat failed");
        e->track_count_valid = true;
        e->track_count = 0;
        return 0;
    }
    int32_t raw_count = 0;
    bool has = OH_AVFormat_GetIntValue(sf, OH_MD_KEY_TRACK_COUNT, &raw_count);
    int64_t dur = 0;
    if (OH_AVFormat_GetLongValue(sf, OH_MD_KEY_DURATION, &dur)) {
        e->duration_us = dur;
    } else {
        int32_t di = 0;
        if (OH_AVFormat_GetIntValue(sf, OH_MD_KEY_DURATION, &di)) {
            e->duration_us = di;
        }
    }
    const char *dump = OH_AVFormat_DumpInfo(sf);
    LOGI("source format: trackCount=%d (has=%d) durationUs=%lld dump=%s",
         (int)raw_count, (int)has, (long long)e->duration_us,
         dump ? dump : "(null)");
    OH_AVFormat_Destroy(sf);
    if (!has || raw_count < 0) {
        raw_count = 0;
    }
    if (raw_count > EXT_MAX_TRACKS) {
        raw_count = EXT_MAX_TRACKS;
    }

    /* Phase 1: expose only video tracks to Unity. The WebM's embedded
     * Vorbis audio track cannot be decoded by our video-only codec shim and
     * Unity's track setup fails the whole source if any exposed track's
     * decoder cannot be created. Cutscene audio comes from a separate Unity
     * AudioClip, so hiding embedded audio tracks is safe. */
    int vis = 0;
    for (int oh = 0; oh < raw_count; ++oh) {
        OH_AVFormat *tf = OH_AVSource_GetTrackFormat(e->source, (uint32_t)oh);
        bool is_video = false;
        if (tf) {
            int32_t ttype = -1;
            const char *m = NULL;
            OH_AVFormat_GetIntValue(tf, OH_MD_KEY_TRACK_TYPE, &ttype);
            OH_AVFormat_GetStringValue(tf, OH_MD_KEY_CODEC_MIME, &m);
            is_video = (ttype == 1) || (m && !strncmp(m, "video/", 6));
            LOGI("raw track %d: type=%d mime=%s -> %s", oh, (int)ttype,
                 m ? m : "(none)", is_video ? "video" : "hidden");
            OH_AVFormat_Destroy(tf);
        }
        if (is_video && vis < EXT_MAX_TRACKS) {
            e->oh_index[vis++] = oh;
        }
    }
    if (vis == 0) {
        /* No recognizable video track: expose raw tracks as-is. */
        for (int oh = 0; oh < raw_count && oh < EXT_MAX_TRACKS; ++oh) {
            e->oh_index[vis++] = oh;
        }
    }
    e->track_count_valid = true;
    e->track_count = vis;
    LOGI("visible tracks=%d (raw=%d)", vis, raw_count);
    return vis;
}

static media_status_t ext_finish_source(AMediaExtractor *e, OH_AVSource *src,
                                        const char *kind, int64_t size)
{
    if (!src) {
        LOGE("OH_AVSource create failed (%s)", kind);
        return AMEDIA_ERROR_UNKNOWN;
    }
    e->source = src;
    e->demuxer = OH_AVDemuxer_CreateWithSource(src);
    if (!e->demuxer) {
        LOGE("OH_AVDemuxer_CreateWithSource failed (%s)", kind);
        OH_AVSource_Destroy(src);
        e->source = NULL;
        return AMEDIA_ERROR_UNKNOWN;
    }
    int tc = ext_query_track_count(e);
    LOGI("extractor opened (%s, size=%lld) tracks=%d", kind,
         (long long)size, tc);
    return AMEDIA_OK;
}

AMediaExtractor *AMediaExtractor_new(void)
{
    AMediaExtractor *e = (AMediaExtractor *)calloc(1, sizeof(*e));
    if (!e) {
        return NULL;
    }
    e->dup_fd = -1;
    e->cur_track = -1;
    return e;
}

void AMediaExtractor_delete(AMediaExtractor *extractor)
{
    if (!extractor) {
        return;
    }
    ext_reset_source(extractor);
    free(extractor);
}

media_status_t AMediaExtractor_setDataSource(AMediaExtractor *extractor,
                                             const char *location)
{
    if (!extractor || !location || !*location) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    ext_reset_source(extractor);

    if (!strncmp(location, "http://", 7) || !strncmp(location, "https://", 8) ||
        !strncmp(location, "fd://", 5)) {
        char *uri = dup_str(location);
        if (!uri) {
            return AMEDIA_ERROR_UNKNOWN;
        }
        OH_AVSource *src = OH_AVSource_CreateWithURI(uri);
        free(uri);
        return ext_finish_source(extractor, src, "uri", -1);
    }

    const char *path = location;
    if (!strncmp(path, "file://", 7)) {
        path += 7;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        LOGE("setDataSource open('%s') failed errno=%d", path, errno);
        return AMEDIA_ERROR_IO;
    }
    int64_t size = -1;
    struct stat st;
    if (fstat(fd, &st) == 0) {
        size = (int64_t)st.st_size;
    }
    OH_AVSource *src = OH_AVSource_CreateWithFD(fd, 0, size);
    if (!src) {
        close(fd);
        return ext_finish_source(extractor, NULL, "path", size);
    }
    extractor->dup_fd = fd;
    return ext_finish_source(extractor, src, "path", size);
}

media_status_t AMediaExtractor_setDataSourceFd(AMediaExtractor *extractor,
                                               int fd, off64_t offset,
                                               off64_t length)
{
    if (!extractor || fd < 0) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    ext_reset_source(extractor);

    int d = dup(fd);
    if (d < 0) {
        LOGE("setDataSourceFd dup failed errno=%d", errno);
        return AMEDIA_ERROR_IO;
    }
    int64_t size = (int64_t)length;
    if (size <= 0) {
        struct stat st;
        if (fstat(d, &st) == 0 && (int64_t)st.st_size > offset) {
            size = (int64_t)st.st_size - (int64_t)offset;
        } else {
            size = -1;
        }
    }
    OH_AVSource *src = OH_AVSource_CreateWithFD(d, (int64_t)offset, size);
    if (!src) {
        close(d);
        return ext_finish_source(extractor, NULL, "fd", size);
    }
    extractor->dup_fd = d;
    return ext_finish_source(extractor, src, "fd", size);
}

media_status_t AMediaExtractor_setDataSourceCustom(AMediaExtractor *extractor,
                                                   AMediaDataSource *src)
{
    if (!extractor || !src || !src->readAt) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    ext_reset_source(extractor);

    int64_t size = -1;
    if (src->getSize) {
        size = (int64_t)src->getSize(src->userdata);
    }
    extractor->oh_ds.size = size;
    extractor->oh_ds.readAt = ds_read_trampoline;
    ds_ref(src);                  /* extractor's reference */
    extractor->custom = src;

    LOGI("setDataSourceCustom size=%lld", (long long)size);
    OH_AVSource *oh_src = OH_AVSource_CreateWithDataSourceExt(&extractor->oh_ds,
                                                              src);
    if (!oh_src) {
        LOGE("OH_AVSource_CreateWithDataSourceExt failed (size=%lld)",
             (long long)size);
        extractor->custom = NULL;
        ds_close_once(src);
        ds_unref(src);
        return AMEDIA_ERROR_UNKNOWN;
    }
    media_status_t st = ext_finish_source(extractor, oh_src, "custom", size);
    if (st != AMEDIA_OK) {
        extractor->custom = NULL;
        ds_close_once(src);
        ds_unref(src);
    }
    return st;
}

size_t AMediaExtractor_getTrackCount(AMediaExtractor *extractor)
{
    int tc = ext_query_track_count(extractor);
    return tc > 0 ? (size_t)tc : 0;
}

static void ext_fill_track_format(AMediaFormat *dst, OH_AVFormat *oh,
                                  uint32_t idx)
{
    const char *oh_mime = NULL;
    bool has_w = false, has_h = false;
    int32_t w = 0, h = 0;
    double fps = 0.0;
    bool has_fps = false;
    int64_t dur = 0;
    bool has_dur = false;
    int32_t iv = 0;

    if (OH_AVFormat_GetStringValue(oh, OH_MD_KEY_CODEC_MIME, &oh_mime) && oh_mime) {
        mf_put_string(dst, "mime", normalize_mime(oh_mime));
    } else {
        /* Unity's track scan needs "mime" to be present (it strlen()s the
         * returned string unconditionally). */
        LOGW("trackFormat[%u]: OH format has no codec mime, defaulting to VP8",
             idx);
        mf_put_string(dst, "mime", normalize_mime(NULL));
    }
    has_w = OH_AVFormat_GetIntValue(oh, OH_MD_KEY_WIDTH, &w);
    if (!has_w || w <= 0) {
        has_w = OH_AVFormat_GetIntValue(oh, OH_MD_KEY_VIDEO_PIC_WIDTH, &w);
    }
    has_h = OH_AVFormat_GetIntValue(oh, OH_MD_KEY_HEIGHT, &h);
    if (!has_h || h <= 0) {
        has_h = OH_AVFormat_GetIntValue(oh, OH_MD_KEY_VIDEO_PIC_HEIGHT, &h);
    }
    if (has_w && w > 0) {
        mf_put_int(dst, "width", w);
    }
    if (has_h && h > 0) {
        mf_put_int(dst, "height", h);
    }
    if (OH_AVFormat_GetDoubleValue(oh, OH_MD_KEY_FRAME_RATE, &fps)) {
        has_fps = true;
    } else {
        float ff = 0.0f;
        if (OH_AVFormat_GetFloatValue(oh, OH_MD_KEY_FRAME_RATE, &ff)) {
            fps = (double)ff;
            has_fps = true;
        } else if (OH_AVFormat_GetIntValue(oh, OH_MD_KEY_FRAME_RATE, &iv)) {
            fps = (double)iv;
            has_fps = true;
        }
    }
    if (has_fps && fps > 0.0) {
        mf_put_float(dst, "frame-rate", fps);
    }
    if (OH_AVFormat_GetLongValue(oh, OH_MD_KEY_DURATION, &dur)) {
        has_dur = true;
    } else if (OH_AVFormat_GetIntValue(oh, OH_MD_KEY_DURATION, &iv)) {
        dur = iv;
        has_dur = true;
    }
    if (has_dur && dur > 0) {
        mf_put_long(dst, "durationUs", dur);
    }
    if (OH_AVFormat_GetIntValue(oh, OH_MD_KEY_ROTATION, &iv)) {
        mf_put_int(dst, "rotation-degrees", iv);
    }
    if (OH_AVFormat_GetIntValue(oh, OH_MD_KEY_AUD_SAMPLE_RATE, &iv)) {
        mf_put_int(dst, "sample-rate", iv);
    }
    if (OH_AVFormat_GetIntValue(oh, OH_MD_KEY_AUD_CHANNEL_COUNT, &iv)) {
        mf_put_int(dst, "channel-count", iv);
    }
    mf_put_int(dst, "color-range", 1); /* COLOR_RANGE_LIMITED */
    (void)idx;
}

/* NOTE: ABI matches the real Android NDK (and libunity):
 *   AMediaFormat *AMediaExtractor_getTrackFormat(AMediaExtractor*, size_t idx);
 * The returned format is caller-owned (AMediaFormat_delete). */
AMediaFormat *AMediaExtractor_getTrackFormat(AMediaExtractor *extractor,
                                             size_t idx)
{
    if (!extractor || !extractor->source) {
        return NULL;
    }
    int tc = ext_query_track_count(extractor);
    if ((int)idx < 0 || (int)idx >= tc) {
        return NULL;
    }
    if ((int)idx < EXT_MAX_TRACKS && !extractor->logged_track_fmt[idx]) {
        LOGI("getTrackFormat(%zu) enter (tracks=%d -> oh %d)", idx, tc,
             extractor->oh_index[idx]);
    }
    OH_AVFormat *oh = OH_AVSource_GetTrackFormat(extractor->source,
                                                 (uint32_t)extractor->oh_index[idx]);
    if (!oh) {
        LOGE("OH_AVSource_GetTrackFormat(%zu/oh%d) failed", idx,
             extractor->oh_index[idx]);
        return NULL;
    }
    AMediaFormat *fmt = mf_new();
    if (!fmt) {
        OH_AVFormat_Destroy(oh);
        return NULL;
    }
    ext_fill_track_format(fmt, oh, (uint32_t)idx);
    /* Track format from FFmpeg WebM carries no duration; Unity requires
     * "durationUs" (Android always includes it) or warns and fails setup. */
    int64_t have_dur = 0;
    if (!mf_get_int(fmt, "durationUs", &have_dur) &&
        extractor->duration_us > 0) {
        mf_put_long(fmt, "durationUs", extractor->duration_us);
    }

    if ((int)idx < EXT_MAX_TRACKS && !extractor->logged_track_fmt[idx]) {
        extractor->logged_track_fmt[idx] = true;
        int64_t w = 0, h = 0;
        double fps = 0.0;
        mf_get_int(fmt, "width", &w);
        mf_get_int(fmt, "height", &h);
        mf_get_float(fmt, "frame-rate", &fps);
        const char *mime = mf_get_str(fmt, "mime");
        const char *dump = OH_AVFormat_DumpInfo(oh);
        LOGI("trackFormat[%zu]: mime=%s %lldx%lld fps=%.2f dump=%s", idx,
             mime ? mime : "(none)", (long long)w, (long long)h, fps,
             dump ? dump : "(null)");
    }
    OH_AVFormat_Destroy(oh);
    return fmt;
}

media_status_t AMediaExtractor_selectTrack(AMediaExtractor *extractor,
                                           size_t idx)
{
    if (!extractor || !extractor->demuxer) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    int tc = ext_query_track_count(extractor);
    if ((int)idx < 0 || (int)idx >= tc || (int)idx >= EXT_MAX_TRACKS) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    LOGI("selectTrack(%zu -> oh %d) enter", idx, extractor->oh_index[idx]);
    OH_AVErrCode err = OH_AVDemuxer_SelectTrackByID(
        extractor->demuxer, (uint32_t)extractor->oh_index[idx]);
    if (err != AV_ERR_OK) {
        LOGE("OH_AVDemuxer_SelectTrackByID(%zu) err=%d", idx, (int)err);
        return AMEDIA_ERROR_UNKNOWN;
    }
    extractor->selected[idx] = true;
    /* Drop any stale lookahead for this track (re-select resets it). */
    if (extractor->has_cur && extractor->cur_track == (int)idx) {
        extractor->has_cur = false;
    }
    extractor->tracks[idx].valid = false;
    extractor->tracks[idx].eos = false;
    extractor->tracks[idx].eos_after = false;
    LOGI("selectTrack(%zu)", idx);
    return AMEDIA_OK;
}

/* Reads one sample from track t into its owned OH_AVBuffer. */
static void ext_read_track(AMediaExtractor *e, int t)
{
    ExtTrack *ts = &e->tracks[t];
    if (!e->demuxer || !e->selected[t] || ts->eos || ts->valid) {
        return;
    }
    if (!ts->buf) {
        ts->cap = EXT_SCRATCH_INIT;
        ts->buf = OH_AVBuffer_Create(ts->cap);
        if (!ts->buf) {
            LOGE("OH_AVBuffer_Create(%d) failed for track %d", ts->cap, t);
            ts->eos = true;
            return;
        }
    }

    for (int attempt = 0; attempt < 8; ++attempt) {
        OH_AVErrCode err = OH_AVDemuxer_ReadSampleBuffer(
            e->demuxer, (uint32_t)e->oh_index[t], ts->buf);
        if (err == AV_ERR_NO_MEMORY && ts->cap < EXT_SCRATCH_MAX) {
            int32_t newcap = ts->cap * 2;
            if (newcap > EXT_SCRATCH_MAX) {
                newcap = EXT_SCRATCH_MAX;
            }
            LOGW("track %d sample > %d bytes, growing scratch to %d", t,
                 ts->cap, newcap);
            OH_AVBuffer_Destroy(ts->buf);
            ts->buf = OH_AVBuffer_Create(newcap);
            if (!ts->buf) {
                LOGE("OH_AVBuffer_Create(%d) growth failed", newcap);
                ts->cap = 0;
                ts->eos = true;
                return;
            }
            ts->cap = newcap;
            continue;
        }
        if (err != AV_ERR_OK) {
            if (!e->logged_read_eos) {
                e->logged_read_eos = true;
                LOGI("ReadSampleBuffer(track=%d) end/err=%d -> EOS", t,
                     (int)err);
            }
            ts->eos = true;
            return;
        }
        OH_AVCodecBufferAttr attr;
        memset(&attr, 0, sizeof(attr));
        if (OH_AVBuffer_GetBufferAttr(ts->buf, &attr) != AV_ERR_OK) {
            LOGE("OH_AVBuffer_GetBufferAttr failed (track=%d)", t);
            ts->eos = true;
            return;
        }
        bool eos_flag = (attr.flags & AVCODEC_BUFFER_FLAGS_EOS) != 0;
        if (attr.size < 0 || attr.offset < 0 ||
            attr.offset + attr.size > ts->cap) {
            LOGE("track %d bad attr off=%d size=%d cap=%d flags=%u", t,
                 attr.offset, attr.size, ts->cap, attr.flags);
            ts->eos = true;
            return;
        }
        if (attr.size == 0) {
            if (eos_flag) {
                ts->eos = true;
                return;
            }
            /* Skip empty non-EOS packets (some demuxers emit them). */
            continue;
        }
        ts->valid = true;
        ts->size = attr.size;
        ts->offset = attr.offset;
        ts->pts = attr.pts;
        ts->oh_flags = attr.flags;
        ts->eos_after = eos_flag;
        return;
    }
    LOGE("track %d sample read failed after growth attempts", t);
    ts->eos = true;
}

static bool ext_ensure_sample(AMediaExtractor *e)
{
    if (!e) {
        return false;
    }
    if (e->has_cur) {
        return true;
    }
    if (!e->demuxer) {
        return false;
    }
    for (int t = 0; t < e->track_count && t < EXT_MAX_TRACKS; ++t) {
        if (e->selected[t] && !e->tracks[t].valid && !e->tracks[t].eos) {
            ext_read_track(e, t);
        }
    }
    int best = -1;
    int64_t best_pts = 0;
    for (int t = 0; t < e->track_count && t < EXT_MAX_TRACKS; ++t) {
        if (!e->selected[t] || !e->tracks[t].valid) {
            continue;
        }
        if (best < 0 || e->tracks[t].pts < best_pts) {
            best = t;
            best_pts = e->tracks[t].pts;
        }
    }
    if (best < 0) {
        return false;
    }
    e->has_cur = true;
    e->cur_track = best;
    return true;
}

ssize_t AMediaExtractor_readSampleData(AMediaExtractor *extractor,
                                       uint8_t *buffer, size_t capacity)
{
    if (!extractor || !buffer) {
        return -1;
    }
    if (!ext_ensure_sample(extractor)) {
        return -1;
    }
    ExtTrack *ts = &extractor->tracks[extractor->cur_track];
    uint8_t *addr = OH_AVBuffer_GetAddr(ts->buf);
    if (!addr) {
        LOGE("readSampleData: OH_AVBuffer_GetAddr NULL");
        return -1;
    }
    size_t n = (size_t)ts->size;
    if (n > capacity) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOGE("readSampleData sample %zu > input capacity %zu; truncated",
                 n, capacity);
        }
        n = capacity;
    }
    memcpy(buffer, addr + ts->offset, n);
    return (ssize_t)n;
}

media_status_t AMediaExtractor_advance(AMediaExtractor *extractor)
{
    if (!extractor) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    if (extractor->has_cur && extractor->cur_track >= 0 &&
        extractor->cur_track < EXT_MAX_TRACKS) {
        ExtTrack *ts = &extractor->tracks[extractor->cur_track];
        ts->valid = false;
        if (ts->eos_after) {
            ts->eos = true;
            ts->eos_after = false;
        }
    }
    extractor->has_cur = false;
    return AMEDIA_OK;
}

int32_t AMediaExtractor_getSampleTrackIndex(AMediaExtractor *extractor)
{
    if (!ext_ensure_sample(extractor)) {
        return -1;
    }
    return extractor->cur_track;
}

int64_t AMediaExtractor_getSampleTime(AMediaExtractor *extractor)
{
    if (!extractor) {
        return -1;
    }
    if (!ext_ensure_sample(extractor)) {
        return -1;
    }
    return extractor->tracks[extractor->cur_track].pts;
}

media_status_t AMediaExtractor_seekTo(AMediaExtractor *extractor,
                                      int64_t timeUs,
                                      AMediaExtractor_seekMode mode)
{
    if (!extractor || !extractor->demuxer) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    OH_AVSeekMode oh_mode;
    switch (mode) {
    case AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC:
        oh_mode = SEEK_MODE_PREVIOUS_SYNC;
        break;
    case AMEDIAEXTRACTOR_SEEK_NEXT_SYNC:
        oh_mode = SEEK_MODE_NEXT_SYNC;
        break;
    case AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC:
    case AMEDIAEXTRACTOR_SEEK_CLOSEST:
    default:
        oh_mode = SEEK_MODE_CLOSEST_SYNC;
        break;
    }
    if (timeUs < 0) {
        timeUs = 0;
    }
    OH_AVErrCode err = OH_AVDemuxer_SeekToTime(extractor->demuxer,
                                               timeUs / 1000, oh_mode);
    for (int t = 0; t < EXT_MAX_TRACKS; ++t) {
        extractor->tracks[t].valid = false;
        extractor->tracks[t].eos = false;
        extractor->tracks[t].eos_after = false;
    }
    extractor->has_cur = false;
    if (!extractor->logged_seek) {
        extractor->logged_seek = true;
        LOGI("seekTo(%lld us, mode=%d -> oh=%d) err=%d", (long long)timeUs,
             (int)mode, (int)oh_mode, (int)err);
    }
    if (err != AV_ERR_OK) {
        return AMEDIA_ERROR_UNKNOWN;
    }
    return AMEDIA_OK;
}

/* ------------------------------------------------------------------ */
/* AMediaCodec (video, CPU buffer / NV12 mode)                        */
/* ------------------------------------------------------------------ */

#define CODEC_MAX_BUFS 64

struct AMediaCodec {
    OH_AVCodec *oh;
    char mime[64];
    char oh_mime[64];
    AMediaFormat *config_fmt;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool sync_init;

    /* input buffers offered by onNeedInputBuffer */
    uint32_t in_free[CODEC_MAX_BUFS];
    int in_head;
    int in_tail;
    int in_count;
    OH_AVBuffer *in_oh[CODEC_MAX_BUFS];

    /* output buffers offered by onNewOutputBuffer */
    uint32_t out_q[CODEC_MAX_BUFS];
    int out_head;
    int out_tail;
    int out_count;
    OH_AVBuffer *out_oh[CODEC_MAX_BUFS];
    OH_AVCodecBufferAttr out_attr[CODEC_MAX_BUFS];
    bool out_in_use[CODEC_MAX_BUFS];

    AMediaFormat *out_fmt;
    bool fmt_changed;
    bool need_fmt_refresh;
    bool fmt_valid;
    bool refreshing;

    bool started;
    bool error;
    int32_t error_code;
    bool logged_error;
    bool logged_first_out;
    bool logged_fmt_fail;
    uint64_t out_total;
};

static media_status_t map_av_err(OH_AVErrCode err)
{
    switch (err) {
    case AV_ERR_OK:
        return AMEDIA_OK;
    case AV_ERR_NO_MEMORY:
        return AMEDIA_ERROR_UNKNOWN;
    case AV_ERR_INVALID_VAL:
        return AMEDIA_ERROR_INVALID_PARAMETER;
    case AV_ERR_OPERATE_NOT_PERMIT:
        return AMEDIA_ERROR_INVALID_OPERATION;
    default:
        return AMEDIA_ERROR_UNKNOWN;
    }
}

static uint32_t map_flags_to_oh(uint32_t flags)
{
    uint32_t oh = 0;
    if (flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) {
        oh |= AVCODEC_BUFFER_FLAGS_SYNC_FRAME;
    }
    if (flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
        oh |= AVCODEC_BUFFER_FLAGS_CODEC_DATA;
    }
    if (flags & AMEDIACODEC_BUFFER_FLAG_EOS) {
        oh |= AVCODEC_BUFFER_FLAGS_EOS;
    }
    return oh;
}

static uint32_t map_flags_from_oh(uint32_t oh)
{
    uint32_t flags = 0;
    if (oh & AVCODEC_BUFFER_FLAGS_SYNC_FRAME) {
        flags |= AMEDIACODEC_BUFFER_FLAG_KEY_FRAME;
    }
    if (oh & AVCODEC_BUFFER_FLAGS_CODEC_DATA) {
        flags |= AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG;
    }
    if (oh & AVCODEC_BUFFER_FLAGS_EOS) {
        flags |= AMEDIACODEC_BUFFER_FLAG_EOS;
    }
    return flags;
}

static void codec_cb_on_error(OH_AVCodec *oh, int32_t errorCode, void *userData)
{
    (void)oh;
    AMediaCodec *mc = (AMediaCodec *)userData;
    if (!mc) {
        return;
    }
    if (mc->sync_init) {
        pthread_mutex_lock(&mc->mu);
    }
    mc->error = true;
    mc->error_code = errorCode;
    if (!mc->logged_error) {
        mc->logged_error = true;
        LOGE("OH_VideoDecoder onError code=%d mime=%s", (int)errorCode,
             mc->mime);
    }
    if (mc->sync_init) {
        pthread_cond_broadcast(&mc->cv);
        pthread_mutex_unlock(&mc->mu);
    }
}

static void codec_cb_on_stream_changed(OH_AVCodec *oh, OH_AVFormat *format,
                                       void *userData)
{
    (void)oh;
    AMediaCodec *mc = (AMediaCodec *)userData;
    if (!mc) {
        return;
    }
    int32_t w = 0, h = 0;
    if (format) {
        if (!OH_AVFormat_GetIntValue(format, OH_MD_KEY_VIDEO_PIC_WIDTH, &w)) {
            (void)OH_AVFormat_GetIntValue(format, OH_MD_KEY_WIDTH, &w);
        }
        if (!OH_AVFormat_GetIntValue(format, OH_MD_KEY_VIDEO_PIC_HEIGHT, &h)) {
            (void)OH_AVFormat_GetIntValue(format, OH_MD_KEY_HEIGHT, &h);
        }
    }
    LOGI("OH_VideoDecoder onStreamChanged w=%d h=%d mime=%s", (int)w, (int)h,
         mc->mime);
    if (mc->sync_init) {
        pthread_mutex_lock(&mc->mu);
    }
    mc->need_fmt_refresh = true;
    mc->fmt_changed = true;
    if (mc->sync_init) {
        pthread_cond_broadcast(&mc->cv);
        pthread_mutex_unlock(&mc->mu);
    }
}

static void codec_cb_on_need_input(OH_AVCodec *oh, uint32_t index,
                                   OH_AVBuffer *buffer, void *userData)
{
    (void)oh;
    AMediaCodec *mc = (AMediaCodec *)userData;
    if (!mc) {
        return;
    }
    if (mc->sync_init) {
        pthread_mutex_lock(&mc->mu);
    }
    if (index < CODEC_MAX_BUFS) {
        mc->in_oh[index] = buffer;
        if (mc->in_count < CODEC_MAX_BUFS) {
            mc->in_free[mc->in_tail] = index;
            mc->in_tail = (mc->in_tail + 1) % CODEC_MAX_BUFS;
            mc->in_count++;
        }
    } else {
        LOGE("onNeedInputBuffer index=%u out of range", (unsigned)index);
    }
    if (mc->sync_init) {
        pthread_cond_broadcast(&mc->cv);
        pthread_mutex_unlock(&mc->mu);
    }
}

static void codec_cb_on_new_output(OH_AVCodec *oh, uint32_t index,
                                   OH_AVBuffer *buffer, void *userData)
{
    (void)oh;
    AMediaCodec *mc = (AMediaCodec *)userData;
    if (!mc) {
        return;
    }
    OH_AVCodecBufferAttr attr;
    memset(&attr, 0, sizeof(attr));
    if (buffer) {
        (void)OH_AVBuffer_GetBufferAttr(buffer, &attr);
    }
    if (mc->sync_init) {
        pthread_mutex_lock(&mc->mu);
    }
    if (index < CODEC_MAX_BUFS) {
        mc->out_oh[index] = buffer;
        mc->out_attr[index] = attr;
        if (mc->out_count < CODEC_MAX_BUFS) {
            mc->out_q[mc->out_tail] = index;
            mc->out_tail = (mc->out_tail + 1) % CODEC_MAX_BUFS;
            mc->out_count++;
        } else {
            LOGE("output queue full, dropping index=%u", (unsigned)index);
        }
        mc->out_total++;
        if (!mc->logged_first_out) {
            mc->logged_first_out = true;
            LOGI("first output buffer idx=%u size=%d off=%d pts=%lld flags=%u",
                 (unsigned)index, attr.size, attr.offset, (long long)attr.pts,
                 attr.flags);
        }
        if (!mc->fmt_valid && !mc->need_fmt_refresh) {
            mc->need_fmt_refresh = true;
            mc->fmt_changed = true;
        }
    } else {
        LOGE("onNewOutputBuffer index=%u out of range", (unsigned)index);
    }
    if (mc->sync_init) {
        pthread_cond_broadcast(&mc->cv);
        pthread_mutex_unlock(&mc->mu);
    }
}

static void timespec_after_ms(struct timespec *ts, int64_t ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += (time_t)(ms / 1000);
    ts->tv_nsec += (long)((ms % 1000) * 1000000L);
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

/* Wait on cv; returns 0 when woken, ETIMEDOUT on timeout. Caller holds mu. */
static int cond_wait_us(AMediaCodec *mc, int64_t timeoutUs)
{
    if (timeoutUs < 0) {
        return pthread_cond_wait(&mc->cv, &mc->mu);
    }
    int64_t ms = (timeoutUs + 999) / 1000;
    if (ms <= 0) {
        ms = 1;
    }
    struct timespec ts;
    timespec_after_ms(&ts, ms);
    return pthread_cond_timedwait(&mc->cv, &mc->mu, &ts);
}

/* Pulls the OH output description into mc->out_fmt. No lock held on entry. */
static void codec_refresh_output_format(AMediaCodec *mc)
{
    if (!mc || !mc->oh) {
        return;
    }
    if (mc->sync_init) {
        pthread_mutex_lock(&mc->mu);
    }
    if (mc->refreshing) {
        if (mc->sync_init) {
            pthread_mutex_unlock(&mc->mu);
        }
        return;
    }
    mc->refreshing = true;
    mc->need_fmt_refresh = false;
    if (mc->sync_init) {
        pthread_mutex_unlock(&mc->mu);
    }

    OH_AVFormat *d = OH_VideoDecoder_GetOutputDescription(mc->oh);
    if (!d) {
        if (!mc->logged_fmt_fail) {
            mc->logged_fmt_fail = true;
            LOGW("OH_VideoDecoder_GetOutputDescription returned NULL");
        }
        if (mc->sync_init) {
            pthread_mutex_lock(&mc->mu);
        }
        mc->refreshing = false;
        if (mc->sync_init) {
            pthread_mutex_unlock(&mc->mu);
        }
        return;
    }

    int32_t w = 0, h = 0, stride = 0, slice = 0, pixel = -1;
    bool has_w = OH_AVFormat_GetIntValue(d, OH_MD_KEY_VIDEO_PIC_WIDTH, &w);
    if (!has_w || w <= 0) {
        has_w = OH_AVFormat_GetIntValue(d, OH_MD_KEY_WIDTH, &w);
    }
    bool has_h = OH_AVFormat_GetIntValue(d, OH_MD_KEY_VIDEO_PIC_HEIGHT, &h);
    if (!has_h || h <= 0) {
        has_h = OH_AVFormat_GetIntValue(d, OH_MD_KEY_HEIGHT, &h);
    }
    bool has_stride = OH_AVFormat_GetIntValue(d, OH_MD_KEY_VIDEO_STRIDE,
                                              &stride);
    bool has_slice = OH_AVFormat_GetIntValue(d, OH_MD_KEY_VIDEO_SLICE_HEIGHT,
                                             &slice);
    bool has_pixel = OH_AVFormat_GetIntValue(d, OH_MD_KEY_PIXEL_FORMAT, &pixel);

    if (w <= 0) {
        int64_t cw = 0;
        if (mc->config_fmt && mf_get_int(mc->config_fmt, "width", &cw)) {
            w = (int32_t)cw;
        }
    }
    if (h <= 0) {
        int64_t ch = 0;
        if (mc->config_fmt && mf_get_int(mc->config_fmt, "height", &ch)) {
            h = (int32_t)ch;
        }
    }
    if (!has_stride || stride <= 0) {
        stride = w;
    }
    if (!has_slice || slice <= 0) {
        slice = h;
    }

    int32_t color_format = 21; /* COLOR_FormatYUV420SemiPlanar */
    if (has_pixel) {
        if (pixel == AV_PIXEL_FORMAT_NV12) {
            color_format = 21;
        } else if (pixel == AV_PIXEL_FORMAT_YUVI420) {
            color_format = 19;
        } else if (pixel == AV_PIXEL_FORMAT_NV21) {
            color_format = 21;
            LOGW("OH output pixel format is NV21, reporting semi-planar 21 "
                 "(chroma order may be swapped)");
        } else {
            LOGW("OH output pixel format %d not NV12, reporting 21 anyway",
                 (int)pixel);
            color_format = 21;
        }
    }

    AMediaFormat *nf = mf_new();
    if (nf) {
        const char *mime = (mc->mime[0] ? mc->mime : "video/x-vnd.on2.vp8");
        mf_put_string(nf, "mime", mime);
        mf_put_int(nf, "width", w);
        mf_put_int(nf, "height", h);
        mf_put_int(nf, "stride", stride);
        mf_put_int(nf, "slice-height", slice);
        mf_put_int(nf, "color-format", color_format);
        mf_put_int(nf, "color-range", 1); /* COLOR_RANGE_LIMITED */
        double fps = 0.0;
        int64_t dur = 0;
        if (mc->config_fmt &&
            mf_get_float(mc->config_fmt, "frame-rate", &fps)) {
            mf_put_float(nf, "frame-rate", fps);
        }
        if (mc->config_fmt &&
            mf_get_int(mc->config_fmt, "durationUs", &dur)) {
            mf_put_long(nf, "durationUs", dur);
        }
    }

    if (mc->sync_init) {
        pthread_mutex_lock(&mc->mu);
    }
    mf_free(mc->out_fmt);
    mc->out_fmt = nf;
    mc->fmt_valid = (nf != NULL);
    mc->refreshing = false;
    if (mc->sync_init) {
        pthread_cond_broadcast(&mc->cv);
        pthread_mutex_unlock(&mc->mu);
    }

    const char *dump = OH_AVFormat_DumpInfo(d);
    LOGI("output format: %dx%d stride=%d slice=%d ohPixel=%d(have=%d) "
         "color-format=%d wKey=%d hKey=%d dump=%s",
         (int)w, (int)h, (int)stride, (int)slice, (int)pixel, (int)has_pixel,
         (int)color_format, (int)has_w, (int)has_h, dump ? dump : "(null)");
    OH_AVFormat_Destroy(d);
}

AMediaCodec *AMediaCodec_createDecoderByType(const char *mime)
{
    if (!mime || !*mime) {
        return NULL;
    }
    const char *norm = normalize_mime(mime);
    AMediaCodec *mc = (AMediaCodec *)calloc(1, sizeof(*mc));
    if (!mc) {
        return NULL;
    }
    snprintf(mc->mime, sizeof(mc->mime), "%s", norm);
    if (pthread_mutex_init(&mc->mu, NULL) == 0 &&
        pthread_cond_init(&mc->cv, NULL) == 0) {
        mc->sync_init = true;
    }
    /* Audio decoding is phase 2 (cutscenes use a separate AudioSource). */
    if (!strncmp(mc->mime, "audio/", 6)) {
        LOGW("createDecoderByType(%s) -> unsupported (audio decode phase 2)",
             mc->mime);
        if (mc->sync_init) {
            pthread_cond_destroy(&mc->cv);
            pthread_mutex_destroy(&mc->mu);
        }
        free(mc);
        return NULL;
    }
    snprintf(mc->oh_mime, sizeof(mc->oh_mime), "%s", oh_decoder_mime(mc->mime));
    mc->oh = OH_VideoDecoder_CreateByMime(mc->oh_mime);
    LOGI("createDecoderByType(android=%s, oh=%s) -> oh=%p", mc->mime,
         mc->oh_mime, (void *)mc->oh);
    if (!mc->oh) {
        LOGE("OH_VideoDecoder_CreateByMime(%s) failed (NULL)", mc->oh_mime);
        if (mc->sync_init) {
            pthread_cond_destroy(&mc->cv);
            pthread_mutex_destroy(&mc->mu);
        }
        free(mc);
        return NULL;
    }
    return mc;
}

media_status_t AMediaCodec_configure(AMediaCodec *codec,
                                     const AMediaFormat *format,
                                     ANativeWindow *surface,
                                     AMediaCrypto *crypto, uint32_t flags)
{
    (void)surface;
    (void)crypto;
    (void)flags;
    if (!codec || !codec->oh || !format) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }

    mf_free(codec->config_fmt);
    codec->config_fmt = mf_clone(format);

    const char *mime = mf_get_str(format, "mime");
    if (mime && *mime) {
        snprintf(codec->mime, sizeof(codec->mime), "%s", normalize_mime(mime));
        snprintf(codec->oh_mime, sizeof(codec->oh_mime), "%s",
                 oh_decoder_mime(codec->mime));
    }
    int64_t w = 0, h = 0;
    bool has_w = mf_get_int(format, "width", &w);
    bool has_h = mf_get_int(format, "height", &h);
    double fps = 0.0;
    bool has_fps = mf_get_float(format, "frame-rate", &fps);

    /* Output format baseline; refreshed from OH once stream/output is ready. */
    AMediaFormat *of = mf_clone(format);
    if (of) {
        mf_put_string(of, "mime", codec->mime);
        if (has_w) {
            mf_put_int(of, "width", w);
        }
        if (has_h) {
            mf_put_int(of, "height", h);
        }
        mf_put_int(of, "stride", has_w ? w : 0);
        mf_put_int(of, "slice-height", has_h ? h : 0);
        mf_put_int(of, "color-format", 21);
        if (codec->sync_init) {
            pthread_mutex_lock(&codec->mu);
        }
        mf_free(codec->out_fmt);
        codec->out_fmt = of;
        codec->fmt_valid = false;
        if (codec->sync_init) {
            pthread_mutex_unlock(&codec->mu);
        }
    }

    OH_AVFormat *ohf = OH_AVFormat_Create();
    if (!ohf) {
        LOGE("OH_AVFormat_Create failed");
        return AMEDIA_ERROR_UNKNOWN;
    }
    if (codec->oh_mime[0]) {
        OH_AVFormat_SetStringValue(ohf, OH_MD_KEY_CODEC_MIME, codec->oh_mime);
    }
    if (has_w && w > 0) {
        OH_AVFormat_SetIntValue(ohf, OH_MD_KEY_WIDTH, (int32_t)w);
    }
    if (has_h && h > 0) {
        OH_AVFormat_SetIntValue(ohf, OH_MD_KEY_HEIGHT, (int32_t)h);
    }
    if (has_fps && fps > 0.0) {
        OH_AVFormat_SetDoubleValue(ohf, OH_MD_KEY_FRAME_RATE, fps);
    }
    int64_t rot = 0;
    if (mf_get_int(format, "rotation-degrees", &rot)) {
        OH_AVFormat_SetIntValue(ohf, OH_MD_KEY_ROTATION, (int32_t)rot);
    }
    OH_AVFormat_SetIntValue(ohf, OH_MD_KEY_PIXEL_FORMAT, AV_PIXEL_FORMAT_NV12);

    LOGI("configure: mime=%s width=%lld(%d) height=%lld(%d) fps=%.2f(%d) "
         "surface=%p -> buffer NV12 mode",
         codec->mime, (long long)w, (int)has_w, (long long)h, (int)has_h, fps,
         (int)has_fps, (void *)surface);

    OH_AVCodecCallback cb;
    cb.onError = codec_cb_on_error;
    cb.onStreamChanged = codec_cb_on_stream_changed;
    cb.onNeedInputBuffer = codec_cb_on_need_input;
    cb.onNewOutputBuffer = codec_cb_on_new_output;
    OH_AVErrCode err = OH_VideoDecoder_RegisterCallback(codec->oh, cb, codec);
    LOGI("OH_VideoDecoder_RegisterCallback -> %d", (int)err);
    if (err != AV_ERR_OK) {
        OH_AVFormat_Destroy(ohf);
        return map_av_err(err);
    }
    err = OH_VideoDecoder_Configure(codec->oh, ohf);
    OH_AVFormat_Destroy(ohf);
    LOGI("OH_VideoDecoder_Configure -> %d", (int)err);
    if (err != AV_ERR_OK) {
        return map_av_err(err);
    }
    err = OH_VideoDecoder_Prepare(codec->oh);
    LOGI("OH_VideoDecoder_Prepare -> %d", (int)err);
    if (err != AV_ERR_OK) {
        return map_av_err(err);
    }
    return AMEDIA_OK;
}

media_status_t AMediaCodec_start(AMediaCodec *codec)
{
    if (!codec || !codec->oh) {
        return AMEDIA_ERROR_INVALID_OBJECT;
    }
    OH_AVErrCode err = OH_VideoDecoder_Start(codec->oh);
    LOGI("OH_VideoDecoder_Start -> %d", (int)err);
    if (err != AV_ERR_OK) {
        return map_av_err(err);
    }
    if (codec->sync_init) {
        pthread_mutex_lock(&codec->mu);
    }
    codec->started = true;
    codec->error = false;
    codec->logged_error = false;
    if (codec->sync_init) {
        pthread_cond_broadcast(&codec->cv);
        pthread_mutex_unlock(&codec->mu);
    }
    return AMEDIA_OK;
}

media_status_t AMediaCodec_stop(AMediaCodec *codec)
{
    if (!codec || !codec->oh) {
        return AMEDIA_ERROR_INVALID_OBJECT;
    }
    if (codec->sync_init) {
        pthread_mutex_lock(&codec->mu);
    }
    bool was_started = codec->started;
    codec->started = false;
    if (codec->sync_init) {
        pthread_mutex_unlock(&codec->mu);
    }
    OH_AVErrCode err = AV_ERR_OK;
    if (was_started) {
        err = OH_VideoDecoder_Stop(codec->oh);
        LOGI("OH_VideoDecoder_Stop -> %d (decoded output frames=%llu)", (int)err,
             (unsigned long long)codec->out_total);
    }
    if (codec->sync_init) {
        pthread_mutex_lock(&codec->mu);
        codec->in_head = codec->in_tail = codec->in_count = 0;
        codec->out_head = codec->out_tail = codec->out_count = 0;
        memset(codec->in_oh, 0, sizeof(codec->in_oh));
        memset(codec->out_oh, 0, sizeof(codec->out_oh));
        memset(codec->out_in_use, 0, sizeof(codec->out_in_use));
        codec->fmt_changed = false;
        pthread_cond_broadcast(&codec->cv);
        pthread_mutex_unlock(&codec->mu);
    }
    return map_av_err(err);
}

media_status_t AMediaCodec_flush(AMediaCodec *codec)
{
    if (!codec || !codec->oh) {
        return AMEDIA_ERROR_INVALID_OBJECT;
    }
    /* Clear client-held bookkeeping before Flush: OH re-issues
     * onNeedInputBuffer / onNewOutputBuffer after a flush, and those
     * callbacks may fire during or right after the Flush call. */
    if (codec->sync_init) {
        pthread_mutex_lock(&codec->mu);
        codec->in_head = codec->in_tail = codec->in_count = 0;
        codec->out_head = codec->out_tail = codec->out_count = 0;
        memset(codec->in_oh, 0, sizeof(codec->in_oh));
        memset(codec->out_oh, 0, sizeof(codec->out_oh));
        memset(codec->out_in_use, 0, sizeof(codec->out_in_use));
        codec->need_fmt_refresh = false;
        codec->fmt_changed = false;
        pthread_mutex_unlock(&codec->mu);
    }
    OH_AVErrCode err = OH_VideoDecoder_Flush(codec->oh);
    LOGI("OH_VideoDecoder_Flush -> %d", (int)err);
    return map_av_err(err);
}

void AMediaCodec_delete(AMediaCodec *codec)
{
    if (!codec) {
        return;
    }
    bool was_started = codec->started;
    codec->started = false;
    if (codec->oh) {
        if (was_started) {
            (void)OH_VideoDecoder_Stop(codec->oh);
        }
        (void)OH_VideoDecoder_Destroy(codec->oh);
        codec->oh = NULL;
    }
    LOGI("AMediaCodec_delete mime=%s total_out=%llu", codec->mime,
         (unsigned long long)codec->out_total);
    mf_free(codec->config_fmt);
    mf_free(codec->out_fmt);
    if (codec->sync_init) {
        pthread_cond_destroy(&codec->cv);
        pthread_mutex_destroy(&codec->mu);
    }
    free(codec);
}

ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec *codec, int64_t timeoutUs)
{
    if (!codec) {
        return -1;
    }
    pthread_mutex_lock(&codec->mu);
    if (timeoutUs == 0) {
        if (codec->in_count == 0 || !codec->started || codec->error) {
            pthread_mutex_unlock(&codec->mu);
            return -1;
        }
    } else {
        while (codec->in_count == 0 && codec->started && !codec->error) {
            int r = cond_wait_us(codec, timeoutUs);
            if (r == ETIMEDOUT) {
                break;
            }
        }
        if (codec->in_count == 0 || !codec->started || codec->error) {
            pthread_mutex_unlock(&codec->mu);
            return -1;
        }
    }
    uint32_t idx = codec->in_free[codec->in_head];
    codec->in_head = (codec->in_head + 1) % CODEC_MAX_BUFS;
    codec->in_count--;
    pthread_mutex_unlock(&codec->mu);
    return (ssize_t)idx;
}

uint8_t *AMediaCodec_getInputBuffer(AMediaCodec *codec, size_t idx,
                                    size_t *out_size)
{
    if (out_size) {
        *out_size = 0;
    }
    if (!codec || !codec->oh) {
        return NULL;
    }
    OH_AVBuffer *b = NULL;
    if (idx < CODEC_MAX_BUFS) {
        pthread_mutex_lock(&codec->mu);
        b = codec->in_oh[idx];
        pthread_mutex_unlock(&codec->mu);
    }
    if (!b) {
        b = OH_VideoDecoder_GetInputBuffer(codec->oh, (uint32_t)idx);
    }
    if (!b) {
        LOGE("getInputBuffer(idx=%zu): NULL OH buffer", idx);
        return NULL;
    }
    uint8_t *addr = OH_AVBuffer_GetAddr(b);
    int32_t cap = OH_AVBuffer_GetCapacity(b);
    if (out_size) {
        *out_size = cap > 0 ? (size_t)cap : 0;
    }
    return addr;
}

media_status_t AMediaCodec_queueInputBuffer(AMediaCodec *codec, size_t idx,
                                            off_t offset, size_t size,
                                            uint64_t time, uint32_t flags)
{
    if (!codec || !codec->oh) {
        return AMEDIA_ERROR_INVALID_OBJECT;
    }
    OH_AVBuffer *b = NULL;
    if (idx < CODEC_MAX_BUFS) {
        pthread_mutex_lock(&codec->mu);
        b = codec->in_oh[idx];
        pthread_mutex_unlock(&codec->mu);
    }
    if (!b) {
        b = OH_VideoDecoder_GetInputBuffer(codec->oh, (uint32_t)idx);
    }
    if (!b) {
        LOGE("queueInputBuffer: no OH buffer for idx=%zu", idx);
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    int32_t cap = OH_AVBuffer_GetCapacity(b);
    uint8_t *addr = OH_AVBuffer_GetAddr(b);
    if ((int64_t)offset < 0 || (int64_t)offset + (int64_t)size > (int64_t)cap) {
        LOGE("queueInputBuffer idx=%zu off=%lld size=%zu cap=%d", idx,
             (long long)offset, size, (int)cap);
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    if (offset > 0 && size > 0 && addr) {
        memmove(addr, addr + offset, size);
    }
    OH_AVCodecBufferAttr attr;
    memset(&attr, 0, sizeof(attr));
    attr.pts = (int64_t)time;
    attr.size = (int32_t)size;
    attr.offset = 0;
    attr.flags = map_flags_to_oh(flags);
    OH_AVErrCode err = OH_AVBuffer_SetBufferAttr(b, &attr);
    if (err != AV_ERR_OK) {
        LOGE("OH_AVBuffer_SetBufferAttr -> %d", (int)err);
        return map_av_err(err);
    }
    err = OH_VideoDecoder_PushInputBuffer(codec->oh, (uint32_t)idx);
    if (err != AV_ERR_OK) {
        LOGE("OH_VideoDecoder_PushInputBuffer(idx=%zu size=%zu flags=%u) -> %d",
             idx, size, flags, (int)err);
        return map_av_err(err);
    }
    if (flags & AMEDIACODEC_BUFFER_FLAG_EOS) {
        LOGI("input EOS queued (idx=%zu)", idx);
    }
    return AMEDIA_OK;
}

ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec *codec,
                                        AMediaCodecBufferInfo *info,
                                        int64_t timeoutUs)
{
    if (info) {
        memset(info, 0, sizeof(*info));
    }
    if (!codec || !info) {
        return -1;
    }
    pthread_mutex_lock(&codec->mu);
    if (codec->error) {
        pthread_mutex_unlock(&codec->mu);
        return -1;
    }
    if (!codec->fmt_changed && codec->out_count == 0 && timeoutUs != 0) {
        while (codec->out_count == 0 && !codec->fmt_changed && !codec->error) {
            int r = cond_wait_us(codec, timeoutUs);
            if (r == ETIMEDOUT) {
                break;
            }
        }
    }
    if (codec->error) {
        pthread_mutex_unlock(&codec->mu);
        return -1;
    }
    if (codec->fmt_changed) {
        codec->fmt_changed = false;
        memset(info, 0, sizeof(*info));
        pthread_mutex_unlock(&codec->mu);
        return AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED;
    }
    if (codec->out_count == 0) {
        pthread_mutex_unlock(&codec->mu);
        return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
    }
    uint32_t idx = codec->out_q[codec->out_head];
    codec->out_head = (codec->out_head + 1) % CODEC_MAX_BUFS;
    codec->out_count--;
    if (idx < CODEC_MAX_BUFS) {
        codec->out_in_use[idx] = true;
        OH_AVCodecBufferAttr attr = codec->out_attr[idx];
        info->offset = 0;
        info->size = attr.size;
        info->presentationTimeUs = attr.pts;
        info->flags = map_flags_from_oh(attr.flags);
        if (attr.flags & AVCODEC_BUFFER_FLAGS_EOS) {
            LOGI("output EOS (idx=%u total_out=%llu)", (unsigned)idx,
                 (unsigned long long)codec->out_total);
        }
    }
    pthread_mutex_unlock(&codec->mu);
    return (ssize_t)idx;
}

uint8_t *AMediaCodec_getOutputBuffer(AMediaCodec *codec, size_t idx,
                                     size_t *out_size)
{
    if (out_size) {
        *out_size = 0;
    }
    if (!codec || idx >= CODEC_MAX_BUFS) {
        return NULL;
    }
    pthread_mutex_lock(&codec->mu);
    OH_AVBuffer *b = codec->out_oh[idx];
    OH_AVCodecBufferAttr attr = codec->out_attr[idx];
    bool in_use = codec->out_in_use[idx];
    pthread_mutex_unlock(&codec->mu);
    if (!b || !in_use) {
        LOGE("getOutputBuffer(idx=%zu): not held (buf=%p in_use=%d)", idx,
             (void *)b, (int)in_use);
        return NULL;
    }
    uint8_t *addr = OH_AVBuffer_GetAddr(b);
    if (!addr) {
        return NULL;
    }
    if (attr.offset < 0 || attr.size < 0) {
        return NULL;
    }
    if (out_size) {
        *out_size = (size_t)attr.size;
    }
    return addr + attr.offset;
}

/* NOTE: ABI matches the real Android NDK (and libunity):
 *   AMediaFormat *AMediaCodec_getOutputFormat(AMediaCodec *codec);
 * Caller owns the returned format and deletes it. */
AMediaFormat *AMediaCodec_getOutputFormat(AMediaCodec *codec)
{
    if (!codec) {
        return NULL;
    }
    bool need_refresh;
    pthread_mutex_lock(&codec->mu);
    need_refresh = codec->need_fmt_refresh && !codec->refreshing;
    pthread_mutex_unlock(&codec->mu);
    if (need_refresh) {
        codec_refresh_output_format(codec);
    }
    pthread_mutex_lock(&codec->mu);
    AMediaFormat *copy = mf_clone(codec->out_fmt);
    pthread_mutex_unlock(&codec->mu);
    return copy;
}

media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec *codec, size_t idx,
                                               bool render)
{
    (void)render; /* CPU buffer mode never renders to a surface */
    if (!codec || !codec->oh) {
        return AMEDIA_ERROR_INVALID_OBJECT;
    }
    bool held = false;
    if (idx < CODEC_MAX_BUFS) {
        pthread_mutex_lock(&codec->mu);
        held = codec->out_in_use[idx];
        codec->out_in_use[idx] = false;
        codec->out_oh[idx] = NULL;
        pthread_cond_broadcast(&codec->cv);
        pthread_mutex_unlock(&codec->mu);
    }
    if (!held) {
        return AMEDIA_ERROR_INVALID_PARAMETER;
    }
    OH_AVErrCode err = OH_VideoDecoder_FreeOutputBuffer(codec->oh,
                                                        (uint32_t)idx);
    if (err != AV_ERR_OK) {
        LOGE("OH_VideoDecoder_FreeOutputBuffer(idx=%zu) -> %d", idx, (int)err);
        return map_av_err(err);
    }
    return AMEDIA_OK;
}

media_status_t AMediaCodec_setOutputSurface(AMediaCodec *codec,
                                            ANativeWindow *window)
{
    (void)codec;
    (void)window;
    /* Mode 1 never uses a surface; ignore harmlessly. */
    return AMEDIA_OK;
}

/* ------------------------------------------------------------------ */
/* AImageReader (safe stubs - never reached in Vulkan CPU mode)       */
/* ------------------------------------------------------------------ */

media_status_t AImageReader_newWithUsage(int32_t width, int32_t height,
                                         int32_t format, uint64_t usage,
                                         int32_t maxImages,
                                         AImageReader **reader)
{
    (void)width;
    (void)height;
    (void)format;
    (void)usage;
    (void)maxImages;
    if (reader != NULL) {
        *reader = NULL;
    }
    return AMEDIA_ERROR_UNSUPPORTED;
}

void AImageReader_delete(AImageReader *reader)
{
    (void)reader;
}

media_status_t AImageReader_acquireLatestImage(AImageReader *reader,
                                               AImage **image)
{
    (void)reader;
    if (image != NULL) {
        *image = NULL;
    }
    return AMEDIA_ERROR_UNSUPPORTED;
}

ANativeWindow *AImageReader_getWindow(AImageReader *reader)
{
    (void)reader;
    return NULL;
}

void AImageReader_setImageListener(AImageReader *reader,
                                   AImageReader_ImageListener *listener)
{
    (void)reader;
    (void)listener;
}

void AImageReader_setBufferRemovedListener(
    AImageReader *reader, AImageReader_BufferRemovedListener *listener)
{
    (void)reader;
    (void)listener;
}

/* ------------------------------------------------------------------ */
/* AImage                                                             */
/* ------------------------------------------------------------------ */

void AImage_delete(AImage *image)
{
    (void)image;
}

void AImage_deleteAsync(AImage *image, int releaseFenceFd)
{
    (void)image;
    (void)releaseFenceFd;
}

media_status_t AImage_getHardwareBuffer(const AImage *image,
                                        AHardwareBuffer **buffer)
{
    (void)image;
    if (buffer != NULL) {
        *buffer = NULL;
    }
    return AMEDIA_ERROR_UNSUPPORTED;
}

int32_t AImage_getWidth(const AImage *image, int32_t *width)
{
    (void)image;
    if (width != NULL) {
        *width = 0;
    }
    return -1;
}

int64_t AImage_getTimestamp(const AImage *image, int64_t *timestamp)
{
    (void)image;
    if (timestamp != NULL) {
        *timestamp = 0;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* AHardwareBuffer                                                    */
/* ------------------------------------------------------------------ */

void AHardwareBuffer_describe(const AHardwareBuffer *buffer,
                              AHardwareBuffer_Desc *outDesc)
{
    (void)buffer;
    if (outDesc != NULL) {
        memset(outDesc, 0, sizeof(*outDesc));
    }
}

void AHardwareBuffer_release(AHardwareBuffer *buffer)
{
    (void)buffer;
}
