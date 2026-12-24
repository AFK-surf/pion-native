// Cross-platform C11 FFI bridge over the system FFmpeg libraries (5.1 or later): demuxing and
// decoding to RGBA / PCM16 (`reader`), encoding and muxing from them (`writer`).
//
// Handle safety: handles are `generation << 16 | (slot + 1)`; each slot carries one atomic word
// `generation << 17 | closing << 16 | inflight`, so an operation validates and pins its handle
// with a single compare-and-swap and then serializes on the slot's `conn_lock`. `close` sets
// `closing` under `g_table_lock`, waits on the table condition variable until `inflight` drains,
// then frees the FFmpeg contexts outside every lock. `conn_lock` is never held while taking
// `g_table_lock`.
//
// Inputs are untrusted: a reader only ever opens local files (from memory: nothing at all), picture
// sizes are capped before anything is allocated for them, and every decoded frame's own size and
// format, not the container's claim, sizes its output.

#include "pion_ffmpeg.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/avstring.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(57, 28, 100)
#error "pion_ffmpeg needs FFmpeg 5.1 or later (AVChannelLayout)"
#endif

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#error "pion_ffmpeg exposes little-endian PCM bytes and supports little-endian targets only"
#endif

// ---------------------------------------------------------------------------------------------
// Platform layer: locks and atomics
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef SRWLOCK pion_ffmpeg_lock_t;
typedef CONDITION_VARIABLE pion_ffmpeg_cond_t;
#define PION_FFMPEG_LOCK_INIT SRWLOCK_INIT
#define PION_FFMPEG_COND_INIT CONDITION_VARIABLE_INIT
static int pion_ffmpeg_lock_init(pion_ffmpeg_lock_t *l) {
    InitializeSRWLock(l);
    return 1;
}
static void pion_ffmpeg_lock(pion_ffmpeg_lock_t *l) { AcquireSRWLockExclusive(l); }
static void pion_ffmpeg_unlock(pion_ffmpeg_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void pion_ffmpeg_cond_wait(pion_ffmpeg_cond_t *c, pion_ffmpeg_lock_t *l) {
    SleepConditionVariableSRW(c, l, INFINITE, 0);
}
static void pion_ffmpeg_cond_broadcast(pion_ffmpeg_cond_t *c) { WakeAllConditionVariable(c); }
#else
#include <pthread.h>

typedef pthread_mutex_t pion_ffmpeg_lock_t;
typedef pthread_cond_t pion_ffmpeg_cond_t;
#define PION_FFMPEG_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PION_FFMPEG_COND_INIT PTHREAD_COND_INITIALIZER
static int pion_ffmpeg_lock_init(pion_ffmpeg_lock_t *l) { return pthread_mutex_init(l, NULL) == 0; }
static void pion_ffmpeg_lock(pion_ffmpeg_lock_t *l) { pthread_mutex_lock(l); }
static void pion_ffmpeg_unlock(pion_ffmpeg_lock_t *l) { pthread_mutex_unlock(l); }
static void pion_ffmpeg_cond_wait(pion_ffmpeg_cond_t *c, pion_ffmpeg_lock_t *l) { pthread_cond_wait(c, l); }
static void pion_ffmpeg_cond_broadcast(pion_ffmpeg_cond_t *c) { pthread_cond_broadcast(c); }
#endif

#if defined(_MSC_VER) && !defined(__clang__)
static uint64_t a_load64(volatile uint64_t *p) {
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
}
static void a_store64(volatile uint64_t *p, uint64_t v) {
    InterlockedExchange64((volatile LONG64 *)p, (LONG64)v);
}
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    LONG64 prev = InterlockedCompareExchange64((volatile LONG64 *)p, (LONG64)desired, (LONG64)*expected);
    if ((uint64_t)prev == *expected) {
        return 1;
    }
    *expected = (uint64_t)prev;
    return 0;
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)p, -(LONG64)v);
}
#else
static uint64_t a_load64(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void a_store64(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    return __atomic_compare_exchange_n(p, expected, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return __atomic_fetch_sub(p, v, __ATOMIC_ACQ_REL);
}
#endif

// ---------------------------------------------------------------------------------------------
// Handle table
// ---------------------------------------------------------------------------------------------

#define PION_FFMPEG_MAX_HANDLES  1024u
#define PION_FFMPEG_MAX_GEN      (((uint64_t)1u << 47) - 1u)
#define PION_FFMPEG_ST_CLOSING   ((uint64_t)1u << 16)
#define PION_FFMPEG_ST_INFLIGHT  ((uint64_t)0xFFFFu)
#define PION_FFMPEG_ST_GEN_SHIFT 17

#define PION_FFMPEG_SLOT_READER 1u
#define PION_FFMPEG_SLOT_WRITER 2u

typedef struct pion_ffmpeg_slot {
    volatile uint64_t state;      // generation << 17 | closing << 16 | inflight
    pion_ffmpeg_lock_t conn_lock; // serializes every FFmpeg call on this object
    void *obj;                    // reader_t * / writer_t * (immutable while published)
    uint32_t kind;                // PION_FFMPEG_SLOT_* (immutable while published)
    uint64_t gen;                 // last generation handed out (g_table_lock)
    uint8_t in_use;               // g_table_lock
    uint8_t retired;              // g_table_lock
    uint8_t lock_inited;          // g_table_lock
} pion_ffmpeg_slot_t;

static pion_ffmpeg_lock_t g_table_lock = PION_FFMPEG_LOCK_INIT;
static pion_ffmpeg_cond_t g_table_cond = PION_FFMPEG_COND_INIT;
static pion_ffmpeg_slot_t g_slots[PION_FFMPEG_MAX_HANDLES];

static int64_t encode_handle(uint32_t slot, uint64_t gen) {
    return (int64_t)((gen << 16) | (uint64_t)(slot + 1u));
}

static int decode_handle(int64_t h, uint32_t *out_slot, uint64_t *out_gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t raw_slot = (uint32_t)(u & 0xFFFFu);
    uint64_t gen = u >> 16;
    if (raw_slot == 0 || raw_slot > PION_FFMPEG_MAX_HANDLES || gen == 0 || gen > PION_FFMPEG_MAX_GEN) {
        return 0;
    }
    *out_slot = raw_slot - 1u;
    *out_gen = gen;
    return 1;
}

// Pins a live handle of `kind` (one CAS), then takes its `conn_lock`. Returns NULL for forged,
// stale, closing, wrong-kind or saturated handles.
static pion_ffmpeg_slot_t *acquire(int64_t h, uint32_t kind) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    pion_ffmpeg_slot_t *s = &g_slots[idx];
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if ((st >> PION_FFMPEG_ST_GEN_SHIFT) != gen ||
            (st & PION_FFMPEG_ST_CLOSING) != 0 ||
            (st & PION_FFMPEG_ST_INFLIGHT) == PION_FFMPEG_ST_INFLIGHT) {
            return NULL;
        }
        if (a_cas64(&s->state, &st, st + 1u)) {
            break;
        }
    }
    if (s->kind != kind) {
        // Pinned but the wrong kind (a writer handle passed as a reader): unpin.
        uint64_t prev = a_fetch_sub64(&s->state, 1u);
        if ((prev & PION_FFMPEG_ST_CLOSING) != 0 && (prev & PION_FFMPEG_ST_INFLIGHT) == 1u) {
            pion_ffmpeg_lock(&g_table_lock);
            pion_ffmpeg_cond_broadcast(&g_table_cond);
            pion_ffmpeg_unlock(&g_table_lock);
        }
        return NULL;
    }
    pion_ffmpeg_lock(&s->conn_lock);
    return s;
}

static void release(pion_ffmpeg_slot_t *s) {
    pion_ffmpeg_unlock(&s->conn_lock);
    uint64_t prev = a_fetch_sub64(&s->state, 1u);
    if ((prev & PION_FFMPEG_ST_CLOSING) != 0 && (prev & PION_FFMPEG_ST_INFLIGHT) == 1u) {
        // The closer re-reads `inflight` under g_table_lock before waiting, so broadcasting under
        // the same lock after the decrement cannot lose the wakeup.
        pion_ffmpeg_lock(&g_table_lock);
        pion_ffmpeg_cond_broadcast(&g_table_cond);
        pion_ffmpeg_unlock(&g_table_lock);
    }
}

// Publishes `obj` in a free slot. Returns the handle or a negative status (the caller destroys
// `obj` on failure).
static int64_t publish(void *obj, uint32_t kind) {
    int64_t handle = PION_FFMPEG_E_TABLE_FULL;
    pion_ffmpeg_lock(&g_table_lock);
    for (uint32_t i = 0; i < PION_FFMPEG_MAX_HANDLES; i++) {
        pion_ffmpeg_slot_t *s = &g_slots[i];
        if (s->in_use || s->retired) {
            continue;
        }
        if (!s->lock_inited) {
            if (!pion_ffmpeg_lock_init(&s->conn_lock)) {
                handle = PION_FFMPEG_E_NOMEM;
                break;
            }
            s->lock_inited = 1;
        }
        uint64_t gen = s->gen + 1u;
        s->gen = gen;
        s->obj = obj;
        s->kind = kind;
        s->in_use = 1;
        // Publishing the generation (release) makes the fields above visible to acquire().
        a_store64(&s->state, gen << PION_FFMPEG_ST_GEN_SHIFT);
        handle = encode_handle(i, gen);
        break;
    }
    pion_ffmpeg_unlock(&g_table_lock);
    return handle;
}

// Marks the handle closing, drains in-flight operations and unpublishes it. Returns the object
// to destroy (NULL with `*rc` set when the handle is not a live handle of `kind`).
static void *unpublish(int64_t h, uint32_t kind, int32_t *rc) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    *rc = PION_FFMPEG_E_BAD_HANDLE;
    if (!decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    pion_ffmpeg_slot_t *s = &g_slots[idx];
    pion_ffmpeg_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if (!s->in_use || s->kind != kind || (st >> PION_FFMPEG_ST_GEN_SHIFT) != gen ||
            (st & PION_FFMPEG_ST_CLOSING) != 0) {
            pion_ffmpeg_unlock(&g_table_lock);
            return NULL;
        }
        if (a_cas64(&s->state, &st, st | PION_FFMPEG_ST_CLOSING)) {
            break;
        }
    }
    while ((a_load64(&s->state) & PION_FFMPEG_ST_INFLIGHT) != 0) {
        pion_ffmpeg_cond_wait(&g_table_cond, &g_table_lock);
    }
    void *obj = s->obj;
    s->obj = NULL;
    s->kind = 0;
    s->in_use = 0;
    if (gen >= PION_FFMPEG_MAX_GEN) {
        s->retired = 1;
    }
    pion_ffmpeg_unlock(&g_table_lock);
    *rc = 0;
    return obj;
}

// ---------------------------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------------------------

static const AVRational US = {1, 1000000};

// A damaged file can name any time. Beyond this (36,000 years) none is told apart, so that sums of a few
// of them never overflow.
#define FAR_US (INT64_C(1) << 60)

static int64_t clamp_us(int64_t t) { return t < -FAR_US ? -FAR_US : t > FAR_US ? FAR_US : t; }

static int64_t near_us(int64_t ts, AVRational tb) {
    int64_t t = av_rescale_q(ts, tb, US);
    return t == INT64_MIN ? (ts < 0 ? -FAR_US : FAR_US) : clamp_us(t); // INT64_MIN: does not fit
}

// 0: nobody chose a log level yet. FFmpeg's own default prints encoder statistics to stderr.
static volatile uint64_t g_log_chosen = 0;

static void default_log_level(void) {
    uint64_t expected = 0;
    if (a_load64(&g_log_chosen) == 0 && a_cas64(&g_log_chosen, &expected, 1u)) {
        av_log_set_level(AV_LOG_ERROR);
    }
}

void pion_ffmpeg_set_log_level(int32_t level) {
    a_store64(&g_log_chosen, 1u);
    av_log_set_level(level);
}

const char *pion_ffmpeg_version(void) { return av_version_info(); }
const char *pion_ffmpeg_license(void) { return avformat_license(); }
void pion_ffmpeg_free(void *p) { free(p); }

void pion_ffmpeg_strerror(int32_t code, char *buf, int64_t cap) {
    const char *own = NULL;
    if (buf == NULL || cap <= 0) {
        return;
    }
    switch (code) {
    case PION_FFMPEG_E_BAD_HANDLE: own = "closed or invalid ffmpeg handle"; break;
    case PION_FFMPEG_E_TABLE_FULL: own = "too many open ffmpeg readers and writers"; break;
    case PION_FFMPEG_E_BAD_ARG: own = "invalid argument"; break;
    case PION_FFMPEG_E_NO_STREAM: own = "no such stream in the input"; break;
    case PION_FFMPEG_E_NO_CODEC: own = "this FFmpeg build has no such decoder or encoder"; break;
    case PION_FFMPEG_E_LIMIT: own = "picture or buffer too large"; break;
    case PION_FFMPEG_E_STATE: own = "the writer is finished or failed before"; break;
    case PION_FFMPEG_E_BAD_OPTION: own = "unknown encoder option"; break;
    case PION_FFMPEG_E_NOMEM: own = "memory allocation failed"; break;
    default: break;
    }
    if (own != NULL) {
        av_strlcpy(buf, own, (size_t)cap);
    } else {
        av_strerror(code, buf, (size_t)cap); // always fills `buf`
    }
}

static int32_t status_of(int err) { return err == AVERROR(ENOMEM) ? PION_FFMPEG_E_NOMEM : err; }

// Whether `s` is a C string of exactly `len` bytes.
static int is_text(const char *s, int64_t len) {
    return s != NULL && len >= 0 && len <= INT32_MAX && memchr(s, 0, (size_t)len + 1u) == s + len;
}

int32_t pion_ffmpeg_has_codec(const char *name, int64_t len, int32_t encoder) {
    if (!is_text(name, len)) {
        return 0;
    }
    return (encoder ? avcodec_find_encoder_by_name(name) : avcodec_find_decoder_by_name(name)) != NULL;
}

// "file:<path>", so that FFmpeg never reads a protocol out of the path itself. NULL without memory.
static char *file_url(const char *path) { return av_asprintf("file:%s", path); }

static int size_ok(int64_t w, int64_t h) {
    return w > 0 && h > 0 && w <= PION_FFMPEG_MAX_SIDE && h <= PION_FFMPEG_MAX_SIDE && w * h <= PION_FFMPEG_MAX_PIXELS;
}

// The deprecated full-range "yuvj" formats as their plain twins; `*full` is set for them.
static enum AVPixelFormat plain_format(enum AVPixelFormat f, int *full) {
    enum AVPixelFormat plain = f;
    switch (f) {
    case AV_PIX_FMT_YUVJ420P: plain = AV_PIX_FMT_YUV420P; break;
    case AV_PIX_FMT_YUVJ422P: plain = AV_PIX_FMT_YUV422P; break;
    case AV_PIX_FMT_YUVJ444P: plain = AV_PIX_FMT_YUV444P; break;
    case AV_PIX_FMT_YUVJ440P: plain = AV_PIX_FMT_YUV440P; break;
    case AV_PIX_FMT_YUVJ411P: plain = AV_PIX_FMT_YUV411P; break;
    default: return f;
    }
    *full = 1;
    return plain;
}

static int is_yuv(enum AVPixelFormat f) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f);
    return d != NULL && (d->flags & AV_PIX_FMT_FLAG_RGB) == 0 && d->nb_components >= 3;
}

// The matrix of untagged video: BT.709 from 720 lines up, BT.601 below, as players assume.
static enum AVColorSpace matrix_or_default(enum AVColorSpace c, int height) {
    if (c == AVCOL_SPC_UNSPECIFIED || c == AVCOL_SPC_RESERVED || c == AVCOL_SPC_RGB) {
        return height >= 720 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    }
    return c;
}

// The layouts are not const: FFmpeg 5.1 takes them so.
static int new_swr(SwrContext **swr, AVChannelLayout *out_layout, enum AVSampleFormat out_format, int out_rate,
                   AVChannelLayout *in_layout, enum AVSampleFormat in_format, int in_rate) {
    swr_free(swr);
    int rc = swr_alloc_set_opts2(swr, out_layout, out_format, out_rate, in_layout, in_format, in_rate, 0, NULL);
    if (rc >= 0) {
        rc = swr_init(*swr);
    }
    if (rc < 0) {
        swr_free(swr);
    }
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Reader
// ---------------------------------------------------------------------------------------------

typedef struct decoder {
    int index; // stream, -1 = not selected
    int done;  // every frame was given
    AVCodecContext *ctx;
    int64_t next_us; // where the next frame starts if it does not say
} decoder_t;

typedef struct reader {
    AVFormatContext *fmt;
    AVIOContext *io; // from memory only
    uint8_t *mem;
    int64_t mem_len;
    int64_t mem_pos;
    AVPacket *pkt;
    AVFrame *frame;
    decoder_t video;
    decoder_t audio;
    int eof;          // the demuxer ended and the decoders were told
    int64_t start_us; // the container's start time: 0 in the caller's time
    int64_t skip_us;  // after a seek, frames that end by then are dropped; UNKNOWN = none

    int want_w, want_h, want_rate, want_channels, threads;

    struct SwsContext *sws;
    int sws_src_w, sws_src_h, sws_w, sws_h, sws_full;
    enum AVPixelFormat sws_format;
    enum AVColorSpace sws_matrix;

    SwrContext *swr;
    AVChannelLayout swr_in;
    enum AVSampleFormat swr_format;
    int swr_rate, out_rate, out_channels;
} reader_t;

static int mem_read(void *opaque, uint8_t *buf, int size) {
    reader_t *r = opaque;
    int64_t n = r->mem_len - r->mem_pos;
    if (n <= 0) {
        return AVERROR_EOF;
    }
    if (n > size) {
        n = size;
    }
    memcpy(buf, r->mem + r->mem_pos, (size_t)n);
    r->mem_pos += n;
    return (int)n;
}

static int64_t mem_seek(void *opaque, int64_t offset, int whence) {
    reader_t *r = opaque;
    int64_t base = 0;
    switch (whence & ~AVSEEK_FORCE) {
    case AVSEEK_SIZE: return r->mem_len;
    case SEEK_SET: break;
    case SEEK_CUR: base = r->mem_pos; break;
    case SEEK_END: base = r->mem_len; break;
    default: return AVERROR(EINVAL);
    }
    if (offset < -base || offset > r->mem_len - base) {
        return AVERROR(EINVAL);
    }
    r->mem_pos = base + offset;
    return r->mem_pos;
}

static void reader_free(reader_t *r) {
    if (r == NULL) {
        return;
    }
    avcodec_free_context(&r->video.ctx);
    avcodec_free_context(&r->audio.ctx);
    avformat_close_input(&r->fmt);
    if (r->io != NULL) {
        av_freep(&r->io->buffer);
        avio_context_free(&r->io);
    }
    free(r->mem);
    av_packet_free(&r->pkt);
    av_frame_free(&r->frame);
    sws_freeContext(r->sws);
    swr_free(&r->swr);
    av_channel_layout_uninit(&r->swr_in);
    free(r);
}

// Selects the best stream of `type` and opens its decoder. A stream that is not there is no error.
static int32_t open_decoder(reader_t *r, enum AVMediaType type, decoder_t *d) {
    int index = av_find_best_stream(r->fmt, type, -1, -1, NULL, 0);
    if (index == AVERROR_STREAM_NOT_FOUND) {
        return 0;
    }
    if (index < 0) {
        return status_of(index);
    }
    AVStream *st = r->fmt->streams[index];
    if ((st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
        return 0; // a cover, chosen only when there is no real video
    }
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (codec == NULL) {
        return PION_FFMPEG_E_NO_CODEC;
    }
    d->ctx = avcodec_alloc_context3(codec);
    if (d->ctx == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = avcodec_parameters_to_context(d->ctx, st->codecpar);
    if (rc < 0) {
        return status_of(rc);
    }
    d->ctx->pkt_timebase = st->time_base;
    d->ctx->thread_count = r->threads;
    d->ctx->max_pixels = PION_FFMPEG_MAX_PIXELS;
    rc = avcodec_open2(d->ctx, codec, NULL);
    if (rc < 0) {
        return status_of(rc);
    }
    d->index = index;
    return 0;
}

static int32_t check_reader_cfg(const int64_t *cfg) {
    if (cfg == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int64_t w = cfg[PION_FFMPEG_RCFG_WIDTH];
    int64_t h = cfg[PION_FFMPEG_RCFG_HEIGHT];
    if (w < 0 || h < 0 || cfg[PION_FFMPEG_RCFG_RATE] < 0 || cfg[PION_FFMPEG_RCFG_CHANNELS] < 0 ||
        cfg[PION_FFMPEG_RCFG_RATE] > PION_FFMPEG_MAX_RATE || cfg[PION_FFMPEG_RCFG_CHANNELS] > PION_FFMPEG_MAX_CHANNELS ||
        cfg[PION_FFMPEG_RCFG_THREADS] < 0 || cfg[PION_FFMPEG_RCFG_THREADS] > 1024) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (!size_ok(w == 0 ? 1 : w, h == 0 ? 1 : h)) {
        return PION_FFMPEG_E_LIMIT;
    }
    return 0;
}

// Opens `url`, or `r->mem` when it is NULL.
static int32_t reader_start(reader_t *r, const char *url, const int64_t *cfg) {
    r->video.index = -1;
    r->audio.index = -1;
    r->skip_us = PION_FFMPEG_UNKNOWN;
    r->want_w = (int)cfg[PION_FFMPEG_RCFG_WIDTH];
    r->want_h = (int)cfg[PION_FFMPEG_RCFG_HEIGHT];
    r->want_rate = (int)cfg[PION_FFMPEG_RCFG_RATE];
    r->want_channels = (int)cfg[PION_FFMPEG_RCFG_CHANNELS];
    r->threads = (int)cfg[PION_FFMPEG_RCFG_THREADS];
    r->pkt = av_packet_alloc();
    r->frame = av_frame_alloc();
    r->fmt = avformat_alloc_context();
    if (r->pkt == NULL || r->frame == NULL || r->fmt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (url == NULL) {
        uint8_t *buffer = av_malloc(32768);
        if (buffer == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        r->io = avio_alloc_context(buffer, 32768, 0, r, mem_read, NULL, mem_seek);
        if (r->io == NULL) {
            av_free(buffer);
            return PION_FFMPEG_E_NOMEM;
        }
        r->fmt->pb = r->io;
    }
    AVDictionary *opts = NULL;
    // A playlist in memory names files of whoever made it: "none" matches no protocol.
    int rc = av_dict_set(&opts, "protocol_whitelist", url == NULL ? "none" : "file", 0);
    if (rc >= 0) {
        rc = avformat_open_input(&r->fmt, url, NULL, &opts); // frees and clears r->fmt on failure
    }
    av_dict_free(&opts);
    if (rc >= 0) {
        rc = avformat_find_stream_info(r->fmt, NULL);
    }
    if (rc < 0) {
        return status_of(rc);
    }
    r->start_us = r->fmt->start_time == AV_NOPTS_VALUE ? 0 : r->fmt->start_time;
    if (clamp_us(r->start_us) != r->start_us) {
        return AVERROR_INVALIDDATA;
    }

    int want_video = cfg[PION_FFMPEG_RCFG_VIDEO] != 0;
    int want_audio = cfg[PION_FFMPEG_RCFG_AUDIO] != 0;
    int32_t st = want_video ? open_decoder(r, AVMEDIA_TYPE_VIDEO, &r->video) : 0;
    if (st == 0 && want_audio) {
        st = open_decoder(r, AVMEDIA_TYPE_AUDIO, &r->audio);
    }
    if (st != 0) {
        return st;
    }
    if ((want_video || want_audio) && r->video.index < 0 && r->audio.index < 0) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        if ((int)i != r->video.index && (int)i != r->audio.index) {
            r->fmt->streams[i]->discard = AVDISCARD_ALL;
        }
    }
    return 0;
}

static int64_t publish_reader(reader_t *r, int32_t st) {
    int64_t h = st == 0 ? publish(r, PION_FFMPEG_SLOT_READER) : st;
    if (h <= 0) {
        reader_free(r);
    }
    return h;
}

int64_t pion_ffmpeg_reader_open(const char *path, int64_t path_len, const int64_t *cfg) {
    int32_t st = check_reader_cfg(cfg);
    if (st != 0) {
        return st;
    }
    if (!is_text(path, path_len) || path_len == 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    default_log_level();
    char *url = file_url(path);
    reader_t *r = calloc(1, sizeof(*r));
    if (url == NULL || r == NULL) {
        av_free(url);
        free(r);
        return PION_FFMPEG_E_NOMEM;
    }
    st = reader_start(r, url, cfg);
    av_free(url);
    return publish_reader(r, st);
}

int64_t pion_ffmpeg_reader_open_bytes(const uint8_t *data, int64_t len, const int64_t *cfg) {
    int32_t st = check_reader_cfg(cfg);
    if (st != 0) {
        return st;
    }
    if (data == NULL || len <= 0 || (uint64_t)len > SIZE_MAX) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    default_log_level();
    reader_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    r->mem = malloc((size_t)len);
    if (r->mem == NULL) {
        free(r);
        return PION_FFMPEG_E_NOMEM;
    }
    memcpy(r->mem, data, (size_t)len);
    r->mem_len = len;
    return publish_reader(r, reader_start(r, NULL, cfg));
}

int32_t pion_ffmpeg_reader_close(int64_t h) {
    int32_t rc = 0;
    reader_free(unpublish(h, PION_FFMPEG_SLOT_READER, &rc));
    return rc;
}

int32_t pion_ffmpeg_reader_info(int64_t h, int64_t *info, char *format) {
    if (info == NULL || format == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    info[0] = r->fmt->duration > 0 ? r->fmt->duration : PION_FFMPEG_UNKNOWN;
    info[1] = r->fmt->bit_rate > 0 ? r->fmt->bit_rate : 0;
    info[2] = r->video.index;
    info[3] = r->audio.index;
    av_strlcpy(format, r->fmt->iformat->name, PION_FFMPEG_NAME_CAP);
    int32_t n = (int32_t)r->fmt->nb_streams;
    release(s);
    return n;
}

// Clockwise degrees that show the picture upright, from the stream's display matrix.
static int64_t stream_rotation(const AVStream *st) {
    const uint8_t *data = NULL;
    size_t size = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
    const AVPacketSideData *sd = av_packet_side_data_get(st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data,
                                                         AV_PKT_DATA_DISPLAYMATRIX);
    if (sd != NULL) {
        data = sd->data;
        size = sd->size;
    }
#else
    data = av_stream_get_side_data(st, AV_PKT_DATA_DISPLAYMATRIX, &size);
#endif
    if (data == NULL || size < 9 * sizeof(int32_t)) {
        return 0;
    }
    int32_t matrix[9];
    memcpy(matrix, data, sizeof(matrix));
    double ccw = av_display_rotation_get(matrix);
    if (isnan(ccw)) {
        return 0;
    }
    long deg = lround(-ccw) % 360;
    return deg < 0 ? deg + 360 : deg;
}

int32_t pion_ffmpeg_reader_stream(int64_t h, int32_t index, int64_t *info, char *codec, char *pixel_format) {
    if (info == NULL || codec == NULL || pixel_format == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    if (index < 0 || (unsigned)index >= r->fmt->nb_streams) {
        release(s);
        return PION_FFMPEG_E_BAD_ARG;
    }
    AVStream *st = r->fmt->streams[index];
    const AVCodecParameters *par = st->codecpar;
    memset(info, 0, 14 * sizeof(*info));
    pixel_format[0] = 0;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
        AVRational rate = av_guess_frame_rate(r->fmt, st, NULL);
        AVRational sar = av_guess_sample_aspect_ratio(r->fmt, st, NULL);
        info[0] = PION_FFMPEG_KIND_VIDEO;
        info[1] = par->width;
        info[2] = par->height;
        if (rate.num > 0 && rate.den > 0) {
            info[3] = rate.num;
            info[4] = rate.den;
        }
        if (sar.num > 0 && sar.den > 0) {
            info[5] = sar.num;
            info[6] = sar.den;
        }
        info[7] = stream_rotation(st);
        const char *name = av_get_pix_fmt_name(par->format);
        av_strlcpy(pixel_format, name == NULL ? "" : name, PION_FFMPEG_NAME_CAP);
    } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
        info[0] = PION_FFMPEG_KIND_AUDIO;
        info[8] = par->sample_rate;
        info[9] = par->ch_layout.nb_channels;
    } else if (par->codec_type == AVMEDIA_TYPE_SUBTITLE) {
        info[0] = PION_FFMPEG_KIND_SUBTITLE;
    }
    info[10] = st->duration == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : av_rescale_q(st->duration, st->time_base, US);
    info[11] = par->bit_rate > 0 ? par->bit_rate : 0;
    info[12] = (st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
    info[13] = (st->disposition & AV_DISPOSITION_DEFAULT) != 0;
    av_strlcpy(codec, avcodec_get_name(par->codec_id), PION_FFMPEG_NAME_CAP);
    release(s);
    return 0;
}

// Start and duration (0 = unknown) of the decoded frame, in the caller's microseconds.
static void frame_times(reader_t *r, decoder_t *d, int64_t *pts, int64_t *dur) {
    AVStream *st = r->fmt->streams[d->index];
    const AVFrame *f = r->frame;
    *pts = d->next_us;
    if (f->best_effort_timestamp != AV_NOPTS_VALUE) {
        *pts = clamp_us(near_us(f->best_effort_timestamp, st->time_base) - r->start_us);
    }
    if (d == &r->audio) {
        *dur = f->sample_rate > 0 ? av_rescale(f->nb_samples, 1000000, f->sample_rate) : 0;
    } else {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 30, 100)
        int64_t ticks = f->duration;
#else
        int64_t ticks = f->pkt_duration;
#endif
        *dur = ticks > 0 ? near_us(ticks, st->time_base) : 0;
        if (*dur == 0) {
            AVRational rate = av_guess_frame_rate(r->fmt, st, NULL);
            if (rate.num > 0 && rate.den > 0) {
                *dur = av_rescale(1000000, rate.den, rate.num);
            }
        }
    }
    d->next_us = clamp_us(*pts + *dur);
}

// Points `r->sws` at the frame's size, format, matrix and range, and at the output size.
static int32_t setup_sws(reader_t *r) {
    const AVFrame *f = r->frame;
    int full = f->color_range == AVCOL_RANGE_JPEG;
    enum AVPixelFormat format = plain_format(f->format, &full);
    enum AVColorSpace matrix = matrix_or_default(f->colorspace, f->height);
    int64_t w = r->want_w;
    int64_t h = r->want_h;
    if (!size_ok(f->width, f->height)) {
        return PION_FFMPEG_E_LIMIT;
    }
    if (w == 0 && h == 0) {
        w = f->width;
        h = f->height;
    } else if (w == 0) {
        w = av_rescale(h, f->width, f->height);
        w = w < 1 ? 1 : w;
    } else if (h == 0) {
        h = av_rescale(w, f->height, f->width);
        h = h < 1 ? 1 : h;
    }
    if (!size_ok(w, h)) {
        return PION_FFMPEG_E_LIMIT;
    }
    if (r->sws != NULL && r->sws_src_w == f->width && r->sws_src_h == f->height && r->sws_format == format &&
        r->sws_matrix == matrix && r->sws_full == full && r->sws_w == w && r->sws_h == h) {
        return 0;
    }
    sws_freeContext(r->sws);
    r->sws = sws_getContext(f->width, f->height, format, (int)w, (int)h, AV_PIX_FMT_RGBA,
                            SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, NULL, NULL, NULL);
    if (r->sws == NULL) {
        return AVERROR(ENOSYS);
    }
    if (is_yuv(format)) {
        sws_setColorspaceDetails(r->sws, sws_getCoefficients(matrix), full, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0,
                                 1 << 16, 1 << 16);
    }
    r->sws_src_w = f->width;
    r->sws_src_h = f->height;
    r->sws_format = format;
    r->sws_matrix = matrix;
    r->sws_full = full;
    r->sws_w = (int)w;
    r->sws_h = (int)h;
    return 0;
}

static int64_t give_video(reader_t *r, int64_t pts, int64_t dur, uint8_t **out, int64_t *info) {
    int32_t st = setup_sws(r);
    if (st != 0) {
        return st;
    }
    int64_t size = (int64_t)r->sws_w * r->sws_h * 4;
    uint8_t *rgba = malloc((size_t)size + 64u); // swscale's SIMD may write a little past a row
    if (rgba == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    uint8_t *planes[4] = {rgba, NULL, NULL, NULL};
    int strides[4] = {r->sws_w * 4, 0, 0, 0};
    int rc = sws_scale(r->sws, (const uint8_t *const *)r->frame->data, r->frame->linesize, 0, r->frame->height, planes,
                       strides);
    if (rc != r->sws_h) {
        free(rgba);
        return rc < 0 ? status_of(rc) : AVERROR_EXTERNAL;
    }
    *out = rgba;
    info[0] = PION_FFMPEG_KIND_VIDEO;
    info[1] = pts;
    info[2] = dur;
    info[3] = r->sws_w;
    info[4] = r->sws_h;
    return size;
}

// Converts `f` (NULL: what the resampler still holds). 0 = nothing came out yet.
static int64_t give_audio(reader_t *r, const AVFrame *f, int64_t pts, uint8_t **out, int64_t *info) {
    if (f != NULL) {
        AVChannelLayout in = {0};
        int rc = 0;
        if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
            av_channel_layout_default(&in, f->ch_layout.nb_channels);
        } else {
            rc = av_channel_layout_copy(&in, &f->ch_layout);
        }
        if (rc >= 0 && (in.nb_channels <= 0 || in.nb_channels > PION_FFMPEG_MAX_CHANNELS || f->sample_rate <= 0)) {
            rc = PION_FFMPEG_E_LIMIT;
        }
        if (rc >= 0 && (r->swr == NULL || r->swr_rate != f->sample_rate || r->swr_format != f->format ||
                        av_channel_layout_compare(&in, &r->swr_in) != 0)) {
            AVChannelLayout to = {0};
            r->out_rate = r->want_rate != 0 ? r->want_rate : f->sample_rate;
            r->out_channels = r->want_channels != 0 ? r->want_channels : in.nb_channels;
            if (r->out_channels == in.nb_channels) {
                rc = av_channel_layout_copy(&to, &in);
            } else {
                av_channel_layout_default(&to, r->out_channels);
            }
            if (rc >= 0) {
                rc = new_swr(&r->swr, &to, AV_SAMPLE_FMT_S16, r->out_rate, &in, f->format, f->sample_rate);
            }
            av_channel_layout_uninit(&to);
            av_channel_layout_uninit(&r->swr_in);
            if (rc >= 0) {
                rc = av_channel_layout_copy(&r->swr_in, &in);
            }
            r->swr_format = f->format;
            r->swr_rate = f->sample_rate;
        }
        av_channel_layout_uninit(&in);
        if (rc < 0) {
            return status_of(rc);
        }
    }
    if (r->swr == NULL) {
        return 0;
    }
    pts -= swr_get_delay(r->swr, 1000000);
    int cap = swr_get_out_samples(r->swr, f == NULL ? 0 : f->nb_samples);
    if (cap <= 0) {
        return status_of(cap);
    }
    int64_t width = (int64_t)r->out_channels * 2;
    if (cap * width > INT32_MAX) {
        return PION_FFMPEG_E_LIMIT;
    }
    uint8_t *pcm = malloc((size_t)(cap * width));
    if (pcm == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int n = swr_convert(r->swr, &pcm, cap, f == NULL ? NULL : (const uint8_t **)f->extended_data,
                        f == NULL ? 0 : f->nb_samples);
    if (n <= 0) {
        free(pcm);
        return status_of(n);
    }
    *out = pcm;
    info[0] = PION_FFMPEG_KIND_AUDIO;
    info[1] = pts;
    info[2] = av_rescale(n, 1000000, r->out_rate);
    info[5] = r->out_rate;
    info[6] = r->out_channels;
    info[7] = n;
    return n * width;
}

// One frame of `d` if its decoder has one: its length, 0 when it needs input or is done.
static int64_t poll_decoder(reader_t *r, decoder_t *d, uint8_t **out, int64_t *info) {
    while (d->index >= 0 && !d->done) {
        int rc = avcodec_receive_frame(d->ctx, r->frame);
        if (rc == AVERROR(EAGAIN)) {
            return 0;
        }
        if (rc == AVERROR_EOF) {
            d->done = 1;
            return d == &r->audio ? give_audio(r, NULL, d->next_us, out, info) : 0;
        }
        if (rc < 0) {
            return status_of(rc);
        }
        int64_t pts = 0;
        int64_t dur = 0;
        int64_t n = 0;
        frame_times(r, d, &pts, &dur);
        if (r->skip_us == PION_FFMPEG_UNKNOWN || pts >= r->skip_us || pts + dur > r->skip_us) {
            n = d == &r->audio ? give_audio(r, r->frame, pts, out, info) : give_video(r, pts, dur, out, info);
        }
        av_frame_unref(r->frame);
        if (n != 0) {
            return n;
        }
    }
    return 0;
}

static int64_t reader_next(reader_t *r, uint8_t **out, int64_t *info) {
    if (r->video.index < 0 && r->audio.index < 0) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    for (;;) {
        int64_t n = poll_decoder(r, &r->video, out, info);
        if (n == 0) {
            n = poll_decoder(r, &r->audio, out, info);
        }
        if (n != 0) {
            return n;
        }
        if (r->eof) {
            // Told to drain, a decoder only ever has a frame or its end.
            return (r->video.index < 0 || r->video.done) && (r->audio.index < 0 || r->audio.done) ? 0 : AVERROR_BUG;
        }
        int rc = av_read_frame(r->fmt, r->pkt);
        if (rc == AVERROR_EOF) {
            r->eof = 1;
            if (r->video.index >= 0) {
                avcodec_send_packet(r->video.ctx, NULL);
            }
            if (r->audio.index >= 0) {
                avcodec_send_packet(r->audio.ctx, NULL);
            }
            continue;
        }
        if (rc < 0) {
            return status_of(rc);
        }
        if (r->pkt->stream_index == r->video.index) {
            rc = avcodec_send_packet(r->video.ctx, r->pkt);
        } else if (r->pkt->stream_index == r->audio.index) {
            rc = avcodec_send_packet(r->audio.ctx, r->pkt);
        }
        av_packet_unref(r->pkt);
        if (rc < 0) {
            return status_of(rc);
        }
    }
}

int64_t pion_ffmpeg_reader_next(int64_t h, uint8_t **out, int64_t *info) {
    if (out == NULL || info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    memset(info, 0, 8 * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = reader_next(s->obj, out, info);
    release(s);
    return n;
}

// Whether the video from here on starts with a keyframe shown by `limit`. Consumes packets.
static int starts_by(reader_t *r, int64_t limit) {
    const AVStream *st = r->fmt->streams[r->video.index];
    while (av_read_frame(r->fmt, r->pkt) >= 0) {
        int key = r->pkt->stream_index == r->video.index && (r->pkt->flags & AV_PKT_FLAG_KEY) != 0;
        int64_t t = r->pkt->pts != AV_NOPTS_VALUE ? r->pkt->pts : r->pkt->dts;
        av_packet_unref(r->pkt);
        if (key) {
            return t == AV_NOPTS_VALUE || near_us(t, st->time_base) <= limit;
        }
    }
    return 0;
}

static int demux_seek(reader_t *r, int64_t ts) { return avformat_seek_file(r->fmt, -1, INT64_MIN, ts, ts, 0); }

// Puts the demuxer at a keyframe from which the picture shown at `ts` can be decoded. Containers
// without an index (MPEG-TS) seek to some packet near `ts`, often past the keyframe: look what comes,
// and go further back until it fits, at last to the first byte.
static int go_to(reader_t *r, int64_t ts) {
    if (r->video.index < 0) {
        return demux_seek(r, ts);
    }
    const AVStream *st = r->fmt->streams[r->video.index];
    int64_t limit = ts;
    if (st->start_time != AV_NOPTS_VALUE) {
        int64_t first = near_us(st->start_time, st->time_base);
        limit = first > limit ? first : limit; // before the first picture, that one is meant
    }
    for (int64_t back = 0;; back = back == 0 ? 1000000 : back * 2) {
        int at_start = back >= ts - r->start_us;
        int64_t to = at_start ? r->start_us : ts - back;
        if (demux_seek(r, to) >= 0 && starts_by(r, limit)) {
            return demux_seek(r, to);
        }
        if (at_start) {
            break;
        }
    }
    if ((r->fmt->iformat->flags & AVFMT_NO_BYTE_SEEK) == 0) {
        int rc = avformat_seek_file(r->fmt, -1, 0, 0, 0, AVSEEK_FLAG_BYTE);
        if (rc >= 0) {
            return rc;
        }
    }
    return demux_seek(r, r->start_us);
}

int32_t pion_ffmpeg_reader_seek(int64_t h, int64_t pos_us) {
    if (pos_us < 0 || pos_us > FAR_US) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    int rc = go_to(r, pos_us + r->start_us);
    decoder_t *all[2] = {&r->video, &r->audio};
    for (int i = 0; i < 2; i++) {
        if (all[i]->index >= 0) {
            avcodec_flush_buffers(all[i]->ctx);
        }
        all[i]->done = 0;
        all[i]->next_us = pos_us;
    }
    swr_free(&r->swr); // drops the samples it holds
    r->eof = 0;
    r->skip_us = pos_us;
    release(s);
    return rc < 0 ? status_of(rc) : 0;
}

// ---------------------------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------------------------

typedef struct encoder {
    AVCodecContext *ctx; // NULL = no such stream
    AVStream *st;
    AVFrame *frame;
    int64_t next_pts; // in ctx->time_base
} encoder_t;

typedef struct writer {
    AVFormatContext *fmt;
    AVPacket *pkt;
    encoder_t video;
    encoder_t audio;
    struct SwsContext *sws;
    SwrContext *swr;
    AVAudioFifo *fifo;
    uint8_t **conv; // resampled samples, `conv_cap` per channel
    int conv_cap;
    int in_rate, in_channels;
    int over; // finished or failed: nothing more can be written
} writer_t;

static void writer_free(writer_t *w) {
    if (w == NULL) {
        return;
    }
    avcodec_free_context(&w->video.ctx);
    avcodec_free_context(&w->audio.ctx);
    av_frame_free(&w->video.frame);
    av_frame_free(&w->audio.frame);
    av_packet_free(&w->pkt);
    sws_freeContext(w->sws);
    swr_free(&w->swr);
    if (w->fifo != NULL) {
        av_audio_fifo_free(w->fifo);
    }
    if (w->conv != NULL) {
        av_freep(&w->conv[0]);
        av_freep(&w->conv);
    }
    if (w->fmt != NULL) {
        if ((w->fmt->oformat->flags & AVFMT_NOFILE) == 0) {
            avio_closep(&w->fmt->pb);
        }
        avformat_free_context(w->fmt);
    }
    free(w);
}

// What an encoder supports, as a terminated list; NULL = anything.
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
static const void *supported(const AVCodecContext *ctx, const AVCodec *codec, enum AVCodecConfig what) {
    const void *list = NULL;
    int n = 0;
    return avcodec_get_supported_config(ctx, codec, what, 0, &list, &n) < 0 ? NULL : list;
}
#define SUPPORTED(ctx, codec, what, field) supported(ctx, codec, what)
#else
#define SUPPORTED(ctx, codec, what, field) ((void)(ctx), (codec)->field)
#endif

static int32_t pick_pixel_format(const AVCodecContext *ctx, const AVCodec *codec, const char *name,
                                 enum AVPixelFormat *out) {
    const enum AVPixelFormat *list = SUPPORTED(ctx, codec, AV_CODEC_CONFIG_PIX_FORMAT, pix_fmts);
    enum AVPixelFormat want = AV_PIX_FMT_NONE;
    if (name[0] != 0) {
        want = av_get_pix_fmt(name);
        if (want == AV_PIX_FMT_NONE) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    if (list == NULL) {
        *out = want != AV_PIX_FMT_NONE ? want : AV_PIX_FMT_YUV420P;
        return sws_isSupportedOutput(*out) ? 0 : PION_FFMPEG_E_BAD_ARG;
    }
    enum AVPixelFormat first = AV_PIX_FMT_NONE;
    enum AVPixelFormat nv12 = AV_PIX_FMT_NONE;
    for (; *list != AV_PIX_FMT_NONE; list++) {
        if (!sws_isSupportedOutput(*list)) {
            continue; // a hardware surface
        }
        if (want != AV_PIX_FMT_NONE ? *list == want : *list == AV_PIX_FMT_YUV420P || *list == AV_PIX_FMT_YUVJ420P) {
            *out = *list;
            return 0;
        }
        if (first == AV_PIX_FMT_NONE) {
            first = *list;
        }
        if (*list == AV_PIX_FMT_NV12) {
            nv12 = *list;
        }
    }
    *out = nv12 != AV_PIX_FMT_NONE ? nv12 : first;
    return want == AV_PIX_FMT_NONE && *out != AV_PIX_FMT_NONE ? 0 : PION_FFMPEG_E_BAD_ARG;
}

// The encoder's rate for `rate`: itself, else the next higher, else the highest.
static int pick_rate(const AVCodecContext *ctx, const AVCodec *codec, int rate) {
    const int *list = SUPPORTED(ctx, codec, AV_CODEC_CONFIG_SAMPLE_RATE, supported_samplerates);
    int above = 0;
    int highest = 0;
    if (list == NULL) {
        return rate;
    }
    for (; *list != 0; list++) {
        if (*list >= rate && (above == 0 || *list < above)) {
            above = *list;
        }
        if (*list > highest) {
            highest = *list;
        }
    }
    return above != 0 ? above : highest;
}

static enum AVSampleFormat pick_sample_format(const AVCodecContext *ctx, const AVCodec *codec) {
    const enum AVSampleFormat *list = SUPPORTED(ctx, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, sample_fmts);
    if (list == NULL || *list == AV_SAMPLE_FMT_NONE) {
        return AV_SAMPLE_FMT_S16;
    }
    for (const enum AVSampleFormat *f = list; *f != AV_SAMPLE_FMT_NONE; f++) {
        if (*f == AV_SAMPLE_FMT_S16 || *f == AV_SAMPLE_FMT_S16P) {
            return *f;
        }
    }
    return *list;
}

// `key=value` lines into a dictionary.
static int32_t parse_options(const char *text, AVDictionary **dict) {
    while (*text != 0) {
        size_t line = strcspn(text, "\n");
        const char *eq = memchr(text, '=', line);
        if (eq == NULL || eq == text) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        char *key = av_strndup(text, (size_t)(eq - text));
        char *value = av_strndup(eq + 1, line - (size_t)(eq + 1 - text));
        if (key == NULL || value == NULL) {
            av_free(key);
            av_free(value);
            return PION_FFMPEG_E_NOMEM;
        }
        int rc = av_dict_set(dict, key, value, AV_DICT_DONT_STRDUP_KEY | AV_DICT_DONT_STRDUP_VAL);
        if (rc < 0) {
            return status_of(rc);
        }
        text += line;
        text += *text == '\n';
    }
    return 0;
}

// Allocates the context of the named encoder, or of the container's own choice.
static int32_t new_encoder(writer_t *w, encoder_t *e, enum AVMediaType type, const char *name, enum AVCodecID fallback,
                           const AVCodec **out) {
    const AVCodec *codec = NULL;
    if (name[0] != 0) {
        codec = avcodec_find_encoder_by_name(name);
        if (codec != NULL && codec->type != type) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    } else if (fallback != AV_CODEC_ID_NONE) {
        codec = avcodec_find_encoder(fallback);
    }
    if (codec == NULL) {
        return PION_FFMPEG_E_NO_CODEC;
    }
    e->ctx = avcodec_alloc_context3(codec);
    e->st = avformat_new_stream(w->fmt, NULL);
    e->frame = av_frame_alloc();
    if (e->ctx == NULL || e->st == NULL || e->frame == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    if ((w->fmt->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        e->ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    *out = codec;
    return 0;
}

// Opens the encoder with the caller's options and gives its parameters to the stream.
static int32_t open_encoder(encoder_t *e, const AVCodec *codec, const char *options) {
    AVDictionary *dict = NULL;
    int32_t st = parse_options(options, &dict);
    if (st == 0) {
        int rc = avcodec_open2(e->ctx, codec, &dict);
        if (rc == AVERROR_OPTION_NOT_FOUND || (rc >= 0 && av_dict_count(dict) != 0)) {
            st = PION_FFMPEG_E_BAD_OPTION;
        } else if (rc < 0) {
            st = status_of(rc);
        }
    }
    av_dict_free(&dict);
    if (st == 0) {
        e->st->time_base = e->ctx->time_base;
        st = status_of(avcodec_parameters_from_context(e->st->codecpar, e->ctx));
    }
    return st < 0 ? st : 0;
}

static int32_t open_video(writer_t *w, const int64_t *cfg, const char *name, const char *pixel_format,
                          const char *options) {
    const AVCodec *codec = NULL;
    encoder_t *e = &w->video;
    int32_t st = new_encoder(w, e, AVMEDIA_TYPE_VIDEO, name, w->fmt->oformat->video_codec, &codec);
    if (st != 0) {
        return st;
    }
    AVCodecContext *c = e->ctx;
    st = pick_pixel_format(c, codec, pixel_format, &c->pix_fmt);
    if (st != 0) {
        return st;
    }
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(c->pix_fmt);
    c->width = (int)cfg[PION_FFMPEG_WCFG_WIDTH];
    c->height = (int)cfg[PION_FFMPEG_WCFG_HEIGHT];
    if (desc == NULL || (c->width & ((1 << desc->log2_chroma_w) - 1)) != 0 ||
        (c->height & ((1 << desc->log2_chroma_h) - 1)) != 0) {
        return PION_FFMPEG_E_BAD_ARG; // 4:2:0 has no odd sizes
    }
    c->framerate = (AVRational){(int)cfg[PION_FFMPEG_WCFG_FPS_NUM], (int)cfg[PION_FFMPEG_WCFG_FPS_DEN]};
    c->time_base = av_inv_q(c->framerate);
    c->sample_aspect_ratio = (AVRational){1, 1};
    c->thread_count = (int)cfg[PION_FFMPEG_WCFG_THREADS];
    if (cfg[PION_FFMPEG_WCFG_VBITRATE] > 0) {
        c->bit_rate = cfg[PION_FFMPEG_WCFG_VBITRATE];
    }
    int full = 0;
    enum AVPixelFormat plain = plain_format(c->pix_fmt, &full);
    enum AVColorSpace matrix = matrix_or_default(AVCOL_SPC_UNSPECIFIED, c->height);
    if (is_yuv(plain)) {
        c->colorspace = matrix;
        c->color_range = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        c->color_primaries = matrix == AVCOL_SPC_BT709 ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M;
        c->color_trc = matrix == AVCOL_SPC_BT709 ? AVCOL_TRC_BT709 : AVCOL_TRC_SMPTE170M;
    }
    st = open_encoder(e, codec, options);
    if (st != 0) {
        return st;
    }
    e->st->avg_frame_rate = c->framerate;
    e->frame->format = c->pix_fmt;
    e->frame->width = c->width;
    e->frame->height = c->height;
    e->frame->colorspace = c->colorspace;
    e->frame->color_range = c->color_range;
    int rc = av_frame_get_buffer(e->frame, 0);
    if (rc < 0) {
        return status_of(rc);
    }
    w->sws = sws_getContext(c->width, c->height, AV_PIX_FMT_RGBA, c->width, c->height, plain,
                            SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INP, NULL, NULL, NULL);
    if (w->sws == NULL) {
        return AVERROR(ENOSYS);
    }
    if (is_yuv(plain)) {
        sws_setColorspaceDetails(w->sws, sws_getCoefficients(SWS_CS_DEFAULT), 1, sws_getCoefficients(matrix), full, 0,
                                 1 << 16, 1 << 16);
    }
    return 0;
}

static int32_t open_audio(writer_t *w, const int64_t *cfg, const char *name, const char *options) {
    const AVCodec *codec = NULL;
    encoder_t *e = &w->audio;
    int32_t st = new_encoder(w, e, AVMEDIA_TYPE_AUDIO, name, w->fmt->oformat->audio_codec, &codec);
    if (st != 0) {
        return st;
    }
    AVCodecContext *c = e->ctx;
    w->in_rate = (int)cfg[PION_FFMPEG_WCFG_RATE];
    w->in_channels = (int)cfg[PION_FFMPEG_WCFG_CHANNELS];
    c->sample_rate = pick_rate(c, codec, w->in_rate);
    c->sample_fmt = pick_sample_format(c, codec);
    c->time_base = (AVRational){1, c->sample_rate};
    c->thread_count = (int)cfg[PION_FFMPEG_WCFG_THREADS];
    av_channel_layout_default(&c->ch_layout, w->in_channels);
    if (cfg[PION_FFMPEG_WCFG_ABITRATE] > 0) {
        c->bit_rate = cfg[PION_FFMPEG_WCFG_ABITRATE];
    }
    st = open_encoder(e, codec, options);
    if (st != 0) {
        return st;
    }
    int rc = new_swr(&w->swr, &c->ch_layout, c->sample_fmt, c->sample_rate, &c->ch_layout, AV_SAMPLE_FMT_S16,
                     w->in_rate);
    if (rc < 0) {
        return status_of(rc);
    }
    w->fifo = av_audio_fifo_alloc(c->sample_fmt, w->in_channels, 1024);
    return w->fifo == NULL ? PION_FFMPEG_E_NOMEM : 0;
}

static int32_t check_writer_cfg(const int64_t *cfg) {
    if (cfg == NULL || cfg[PION_FFMPEG_WCFG_THREADS] < 0 || cfg[PION_FFMPEG_WCFG_THREADS] > 1024 ||
        (cfg[PION_FFMPEG_WCFG_VIDEO] == 0 && cfg[PION_FFMPEG_WCFG_AUDIO] == 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (cfg[PION_FFMPEG_WCFG_VIDEO] != 0) {
        int64_t num = cfg[PION_FFMPEG_WCFG_FPS_NUM];
        int64_t den = cfg[PION_FFMPEG_WCFG_FPS_DEN];
        if (cfg[PION_FFMPEG_WCFG_WIDTH] <= 0 || cfg[PION_FFMPEG_WCFG_HEIGHT] <= 0 || num <= 0 || den <= 0 ||
            num > INT32_MAX || den > INT32_MAX || num / den > 1000 || cfg[PION_FFMPEG_WCFG_VBITRATE] < 0) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        if (!size_ok(cfg[PION_FFMPEG_WCFG_WIDTH], cfg[PION_FFMPEG_WCFG_HEIGHT])) {
            return PION_FFMPEG_E_LIMIT;
        }
    }
    if (cfg[PION_FFMPEG_WCFG_AUDIO] != 0 &&
        (cfg[PION_FFMPEG_WCFG_RATE] <= 0 || cfg[PION_FFMPEG_WCFG_RATE] > PION_FFMPEG_MAX_RATE ||
         cfg[PION_FFMPEG_WCFG_CHANNELS] <= 0 || cfg[PION_FFMPEG_WCFG_CHANNELS] > PION_FFMPEG_MAX_CHANNELS ||
         cfg[PION_FFMPEG_WCFG_ABITRATE] < 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    return 0;
}

// The encoders are opened before the file is, so that a refused configuration leaves no file behind
// and truncates none.
static int32_t writer_start(writer_t *w, const char *url, const char *const *names, const int64_t *cfg) {
    w->pkt = av_packet_alloc();
    if (w->pkt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = avformat_alloc_output_context2(&w->fmt, NULL, names[0][0] != 0 ? names[0] : NULL, url);
    if (rc < 0) {
        return status_of(rc);
    }
    int32_t st = 0;
    if (cfg[PION_FFMPEG_WCFG_VIDEO] != 0) {
        st = open_video(w, cfg, names[1], names[2], names[4]);
    }
    if (st == 0 && cfg[PION_FFMPEG_WCFG_AUDIO] != 0) {
        st = open_audio(w, cfg, names[3], names[5]);
    }
    if (st != 0) {
        return st;
    }
    if ((w->fmt->oformat->flags & AVFMT_NOFILE) == 0) {
        rc = avio_open(&w->fmt->pb, url, AVIO_FLAG_WRITE);
    }
    if (rc >= 0) {
        rc = avformat_write_header(w->fmt, NULL);
    }
    return rc < 0 ? status_of(rc) : 0;
}

int64_t pion_ffmpeg_writer_open(const char *path, int64_t path_len, const char *names, int64_t names_len,
                                const int64_t *cfg) {
    int32_t st = check_writer_cfg(cfg);
    if (st != 0) {
        return st;
    }
    if (!is_text(path, path_len) || path_len == 0 || names == NULL || names_len <= 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    const char *name[6];
    const char *p = names;
    const char *end = names + names_len;
    for (int i = 0; i < 6; i++) {
        const char *nul = p < end ? memchr(p, 0, (size_t)(end - p)) : NULL;
        if (nul == NULL) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        name[i] = p;
        p = nul + 1;
    }
    if (p != end) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    default_log_level();
    char *url = file_url(path);
    writer_t *w = calloc(1, sizeof(*w));
    if (url == NULL || w == NULL) {
        av_free(url);
        free(w);
        return PION_FFMPEG_E_NOMEM;
    }
    st = writer_start(w, url, name, cfg);
    av_free(url);
    int64_t h = st == 0 ? publish(w, PION_FFMPEG_SLOT_WRITER) : st;
    if (h <= 0) {
        writer_free(w);
    }
    return h;
}

// Sends `frame` (NULL: the end) and writes every packet that comes out.
static int encode(writer_t *w, encoder_t *e, const AVFrame *frame) {
    int rc = avcodec_send_frame(e->ctx, frame);
    while (rc >= 0) {
        rc = avcodec_receive_packet(e->ctx, w->pkt);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            return 0;
        }
        if (rc < 0) {
            break;
        }
        if (w->pkt->duration == 0 && e == &w->video) {
            w->pkt->duration = 1; // else the last picture lasts no time
        }
        w->pkt->stream_index = e->st->index;
        av_packet_rescale_ts(w->pkt, e->ctx->time_base, e->st->time_base);
        rc = av_interleaved_write_frame(w->fmt, w->pkt); // takes the packet, also when it fails
    }
    return rc;
}

static int32_t write_video(writer_t *w, const uint8_t *rgba, int64_t len, int64_t pts_us) {
    encoder_t *e = &w->video;
    if (e->ctx == NULL) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    if (rgba == NULL || len != (int64_t)e->ctx->width * e->ctx->height * 4 || pts_us > FAR_US) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int64_t pts = pts_us < 0 ? e->next_pts : av_rescale_q(pts_us, US, e->ctx->time_base);
    if (pts < e->next_pts) {
        return 0;
    }
    int rc = av_frame_make_writable(e->frame);
    if (rc < 0) {
        return status_of(rc);
    }
    const uint8_t *planes[4] = {rgba, NULL, NULL, NULL};
    int strides[4] = {e->ctx->width * 4, 0, 0, 0};
    rc = sws_scale(w->sws, planes, strides, 0, e->ctx->height, e->frame->data, e->frame->linesize);
    if (rc < 0) {
        return status_of(rc);
    }
    e->frame->pts = pts;
    e->next_pts = pts + 1;
    rc = encode(w, e, e->frame);
    return rc < 0 ? status_of(rc) : 1;
}

int32_t pion_ffmpeg_writer_video(int64_t h, const uint8_t *rgba, int64_t len, int64_t pts_us) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_WRITER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    writer_t *w = s->obj;
    int32_t rc = w->over ? PION_FFMPEG_E_STATE : write_video(w, rgba, len, pts_us);
    if (rc < 0 && rc != PION_FFMPEG_E_BAD_ARG && rc != PION_FFMPEG_E_NO_STREAM) {
        w->over = 1;
    }
    release(s);
    return rc;
}

// Encodes whole frames from the queue; with `all`, also the shorter rest.
static int drain_fifo(writer_t *w, int all) {
    encoder_t *e = &w->audio;
    AVCodecContext *c = e->ctx;
    int size = c->frame_size > 0 ? c->frame_size : 1024;
    for (;;) {
        int n = av_audio_fifo_size(w->fifo);
        if (n == 0 || (n < size && !all)) {
            return 0;
        }
        n = n < size ? n : size;
        av_frame_unref(e->frame);
        e->frame->format = c->sample_fmt;
        e->frame->sample_rate = c->sample_rate;
        e->frame->nb_samples = n;
        int rc = av_channel_layout_copy(&e->frame->ch_layout, &c->ch_layout);
        if (rc >= 0) {
            rc = av_frame_get_buffer(e->frame, 0);
        }
        if (rc >= 0) {
            rc = av_audio_fifo_read(w->fifo, (void **)e->frame->extended_data, n);
        }
        if (rc >= 0) {
            e->frame->pts = e->next_pts;
            e->next_pts += n;
            rc = encode(w, e, e->frame);
        }
        if (rc < 0) {
            return rc;
        }
    }
}

// Queues `n` samples per channel (NULL, 0: what the resampler still holds) in the encoder's format.
static int resample(writer_t *w, const uint8_t *pcm, int n) {
    AVCodecContext *c = w->audio.ctx;
    int cap = swr_get_out_samples(w->swr, n);
    if (cap <= 0) {
        return cap;
    }
    if (cap > w->conv_cap) {
        if (w->conv != NULL) {
            av_freep(&w->conv[0]);
            av_freep(&w->conv);
        }
        w->conv_cap = 0;
        int rc = av_samples_alloc_array_and_samples(&w->conv, NULL, c->ch_layout.nb_channels, cap, c->sample_fmt, 0);
        if (rc < 0) {
            return rc;
        }
        w->conv_cap = cap;
    }
    int got = swr_convert(w->swr, w->conv, cap, pcm == NULL ? NULL : &pcm, n);
    if (got <= 0) {
        return got;
    }
    int put = av_audio_fifo_write(w->fifo, (void **)w->conv, got);
    return put < 0 ? put : put < got ? AVERROR(ENOMEM) : 0;
}

static int32_t write_audio(writer_t *w, const uint8_t *pcm, int64_t len) {
    if (w->audio.ctx == NULL) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    int64_t width = (int64_t)w->in_channels * 2;
    if (len < 0 || (pcm == NULL && len > 0) || len % width != 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    // In pieces, so that no length overflows a sample count.
    while (len > 0) {
        int n = len / width > 65536 ? 65536 : (int)(len / width);
        int rc = resample(w, pcm, n);
        if (rc >= 0) {
            rc = drain_fifo(w, 0);
        }
        if (rc < 0) {
            return status_of(rc);
        }
        pcm += n * width;
        len -= n * width;
    }
    return 0;
}

int32_t pion_ffmpeg_writer_audio(int64_t h, const uint8_t *pcm, int64_t len) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_WRITER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    writer_t *w = s->obj;
    int32_t rc = w->over ? PION_FFMPEG_E_STATE : write_audio(w, pcm, len);
    if (rc < 0 && rc != PION_FFMPEG_E_BAD_ARG && rc != PION_FFMPEG_E_NO_STREAM) {
        w->over = 1;
    }
    release(s);
    return rc;
}

int32_t pion_ffmpeg_writer_finish(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_WRITER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    writer_t *w = s->obj;
    int rc = PION_FFMPEG_E_STATE;
    if (!w->over) {
        w->over = 1;
        rc = w->video.ctx != NULL ? encode(w, &w->video, NULL) : 0;
        if (rc >= 0 && w->audio.ctx != NULL) {
            rc = resample(w, NULL, 0);
            if (rc >= 0) {
                rc = drain_fifo(w, 1);
            }
            if (rc >= 0) {
                rc = encode(w, &w->audio, NULL);
            }
        }
        if (rc >= 0) {
            rc = av_write_trailer(w->fmt);
        }
        if ((w->fmt->oformat->flags & AVFMT_NOFILE) == 0) {
            int closed = avio_closep(&w->fmt->pb); // where a full disk shows at the latest
            rc = rc < 0 ? rc : closed;
        }
    }
    release(s);
    return rc < 0 ? status_of(rc) : 0;
}

int32_t pion_ffmpeg_writer_close(int64_t h) {
    int32_t rc = 0;
    writer_free(unpublish(h, PION_FFMPEG_SLOT_WRITER, &rc));
    return rc;
}
