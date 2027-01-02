// Cross-platform C11 FFI bridge over the system FFmpeg libraries (5.1 or later): demuxing and
// decoding to RGBA / PCM16 (`reader`), encoding and muxing from them (`writer`), filter graphs between
// the two (`filter`).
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

#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE // realpath, dladdr, dlinfo
#endif
#endif

#include "pion_ffmpeg.h"

// Said before the compiler's own "No such file", which does not tell what to install. In two steps, since a
// compiler that does not know `__has_include` fails on a line that uses it.
#if defined(__has_include)
#if !__has_include(<libavcodec/avcodec.h>) || !__has_include(<libavfilter/avfilter.h>) || \
    !__has_include(<libavformat/avformat.h>) || !__has_include(<libavutil/avutil.h>) || \
    !__has_include(<libswresample/swresample.h>) || !__has_include(<libswscale/swscale.h>)
#if defined(__ANDROID__)
#error "FFmpeg's headers are missing. Android has no FFmpeg: bring one with the program, see 'Installing and licence' in the README.md of the ffmpeg package"
#elif defined(__linux__)
#error "FFmpeg's headers are missing. Debian, Ubuntu: apt install libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev. Alpine: apk add ffmpeg-dev"
#elif defined(__APPLE__)
#error "FFmpeg's headers are missing. macOS: brew install ffmpeg. iOS has none: bring one with the program, see 'Installing and licence' in the README.md of the ffmpeg package"
#elif defined(_WIN32)
#error "FFmpeg's headers are missing. In MSYS2: pacman -S mingw-w64-ucrt-x86_64-ffmpeg. Or bring one with the program: see 'Installing and licence' in the README.md of the ffmpeg package"
#else
#error "FFmpeg's headers are missing. See 'Installing and licence' in the README.md of the ffmpeg package"
#endif
#endif
#endif

#include "pion_ffmpeg_build.h"

#include <libavcodec/ac3_parser.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/avstring.h>
#include <libavutil/bprint.h>
#include <libavutil/channel_layout.h>
#include <libavutil/cpu.h>
#include <libavutil/display.h>
#include <libavutil/downmix_info.h>
#include <libavutil/eval.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/parseutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/stereo3d.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(__APPLE__)
#include <dlfcn.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#include <link.h>
#include <unistd.h>
#endif

#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(57, 28, 100)
#error "pion_ffmpeg needs FFmpeg 5.1 or later (AVChannelLayout)"
#endif

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#error "pion_ffmpeg exposes little-endian PCM bytes and supports little-endian targets only"
#endif

#include "pion_ffmpeg_threads.h"

// ---------------------------------------------------------------------------------------------
// Handle table
// ---------------------------------------------------------------------------------------------

#define PION_FFMPEG_MAX_HANDLES  1024u
#define PION_FFMPEG_MAX_GEN      (((uint64_t)1u << 47) - 1u)
#define PION_FFMPEG_ST_CLOSING   ((uint64_t)1u << 16)
#define PION_FFMPEG_ST_INFLIGHT  ((uint64_t)0xFFFFu)
#define PION_FFMPEG_ST_GEN_SHIFT 17

#define PION_FFMPEG_SLOT_READER  1u
#define PION_FFMPEG_SLOT_WRITER  2u
#define PION_FFMPEG_SLOT_FILTER  3u
#define PION_FFMPEG_SLOT_REMUX   4u
#define PION_FFMPEG_SLOT_FEED    5u
#define PION_FFMPEG_SLOT_BELL    6u
#define PION_FFMPEG_SLOT_PARTS   7u
// 8u and 13u: packages/ffmpeg/web
#define PION_FFMPEG_SLOT_INSPECT 9u
#define PION_FFMPEG_SLOT_CANCEL  10u

typedef struct pion_ffmpeg_slot {
    volatile uint64_t state;      // generation << 17 | closing << 16 | inflight
    pion_ffmpeg_lock_t conn_lock; // serializes every FFmpeg call on this object
    void *obj;                    // reader_t * / writer_t * / filter_t * / .. (immutable while published)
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

static void unpin(pion_ffmpeg_slot_t *s) {
    uint64_t prev = a_fetch_sub64(&s->state, 1u);
    if ((prev & PION_FFMPEG_ST_CLOSING) != 0 && (prev & PION_FFMPEG_ST_INFLIGHT) == 1u) {
        // The closer re-reads `inflight` under g_table_lock before waiting, so broadcasting under
        // the same lock after the decrement cannot lose the wakeup.
        pion_ffmpeg_lock(&g_table_lock);
        pion_ffmpeg_cond_broadcast(&g_table_cond);
        pion_ffmpeg_unlock(&g_table_lock);
    }
}

// Pins a live handle of `kind` (one CAS), without its `conn_lock`. Returns NULL for forged, stale, closing,
// wrong-kind or saturated handles.
static pion_ffmpeg_slot_t *pin(int64_t h, uint32_t kind) {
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
        unpin(s); // a writer's handle where a reader's belongs
        return NULL;
    }
    return s;
}

// Pins the handle, then takes its `conn_lock`.
static void forget_why(void);

static pion_ffmpeg_slot_t *acquire(int64_t h, uint32_t kind) {
    pion_ffmpeg_slot_t *s = pin(h, kind);
    if (s != NULL) {
        pion_ffmpeg_lock(&s->conn_lock);
        forget_why();
    }
    return s;
}

static void release(pion_ffmpeg_slot_t *s) {
    pion_ffmpeg_unlock(&s->conn_lock);
    unpin(s);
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

// 0: nobody chose a log level yet. FFmpeg's own default prints a lot to the program's stderr. Nothing is lost without:
// what went wrong is in the status, and in `t_why`.
static volatile uint64_t g_log_chosen = 0;
static volatile uint64_t g_log_heard = 0; // `hear_log` was put in place

static void listen_to_log(int once);

static void default_log_level(void) {
    uint64_t expected = 0;
    if (a_load64(&g_log_chosen) == 0 && a_cas64(&g_log_chosen, &expected, 1u)) {
        av_log_set_level(AV_LOG_QUIET);
    }
    if (a_load64(&g_log_heard) == 0) {
        listen_to_log(1);
    }
}

// Why the last call of this thread failed, where its status alone does not say it: a sentence of our own, or the first
// error that FFmpeg logged meanwhile, which stands behind what the status means. Forgotten with the next call.
typedef struct why {
    int32_t code; // 0: nothing
    int own;
    int listens;  // `hear_log` writes down what comes
    int whole;    // the line is over; FFmpeg may log one in pieces
    char text[512]; // with what `elsewhere` says
} why_t;

static _Thread_local why_t t_why;

static void forget_bsf(int32_t code); // pion_ffmpeg_bsf.h

static void why_begin(void) {
    t_why.code = t_why.own = t_why.whole = 0;
    t_why.text[0] = 0;
    t_why.listens = 1;
}

// `code`: what the call answers, if not `rc`.
static int why_end(int rc, int32_t code) {
    t_why.listens = 0;
    if (!t_why.own) {
        t_why.code = rc < 0 && t_why.text[0] != 0 ? code : 0;
        forget_bsf(t_why.code);
    }
    return rc;
}

static int32_t status_of(int err) { return err == AVERROR(ENOMEM) ? PION_FFMPEG_E_NOMEM : err; }

static int why_ended(int rc) { return why_end(rc, status_of(rc)); }

// The value of `call`, one of FFmpeg's.
#define WHY(call) (why_begin(), why_ended(call))

static void forget_why(void) { t_why.code = 0; }

static int32_t why_says(int32_t code, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(t_why.text, sizeof(t_why.text), format, args);
    va_end(args);
    t_why.code = code;
    t_why.own = 1;
    forget_bsf(code);
    return code;
}

// The same reason for the status that the bridge gives in place of FFmpeg's.
static int32_t why_is(int32_t code) {
    t_why.code = t_why.text[0] != 0 ? code : 0;
    forget_bsf(t_why.code);
    return code;
}

// The beginning of `s`, whole characters only.
typedef struct bsf_name {
    char s[52];
} bsf_name_t;

static bsf_name_t bsf_name(const char *s) {
    bsf_name_t n;
    size_t len = strlen(s), most = sizeof(n.s) - 4;
    int cut = len > most;
    if (cut) {
        for (len = most; len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80; len--) {
        }
    }
    memcpy(n.s, s, len);
    memcpy(n.s + len, "...", 4);
    n.s[cut ? len + 3 : len] = 0;
    return n;
}

// The end of a path, whole characters only: there the name of the file stands.
typedef struct path_end {
    char s[164];
} path_end_t;

static path_end_t path_end(const char *path) {
    path_end_t e;
    size_t len = strlen(path), most = sizeof(e.s) - 4;
    const char *from = len > most ? path + len - most : path;
    while (from > path && ((unsigned char)*from & 0xC0) == 0x80) {
        from++;
    }
    snprintf(e.s, sizeof(e.s), "%s%s", from > path ? "..." : "", from);
    return e;
}

// BAD_OPTION for what is left in `dict`, which `of` did not take.
static int32_t unknown_option(const char *of, const AVDictionary *dict) {
    return why_says(PION_FFMPEG_E_BAD_OPTION, "%s has no option '%s'", of,
                    bsf_name(av_dict_get(dict, "", NULL, AV_DICT_IGNORE_SUFFIX)->key).s);
}

// Whether that is the name of one of the encoders on cards of NVIDIA: h264_nvenc, hevc_nvenc, av1_nvenc.
static int is_nvenc(const char *name) {
    const char *kind = strrchr(name, '_');
    return kind != NULL && strcmp(kind, "_nvenc") == 0;
}

// Whether a warning tells what a card of NVIDIA lacks. The error behind it says only that none will do.
static int is_lack(const char *who, const char *format) {
    return is_nvenc(who) && (strstr(format, "not supported") != NULL || strstr(format, " exceed") != NULL) &&
           strstr(format, "disabling") == NULL; // it goes on without
}

// Takes one line of the log, or a piece of one.
static void why_hear(void *from, int level, const char *format, va_list args) {
    if (!t_why.listens || t_why.own || t_why.whole || (level & 0xff) > AV_LOG_WARNING) {
        return;
    }
    const AVClass *class = from != NULL ? *(const AVClass *const *)from : NULL;
    const char *who = class != NULL && class->item_name != NULL ? class->item_name(from) : "";
    if ((level & 0xff) > AV_LOG_ERROR && !is_lack(who, format)) {
        return;
    }
    size_t n = strlen(t_why.text);
    if (n == 0 && who[0] != 0) {
        snprintf(t_why.text, sizeof(t_why.text), "%s: ", who);
        n = strlen(t_why.text);
    }
    va_list again;
    va_copy(again, args);
    vsnprintf(t_why.text + n, sizeof(t_why.text) - n, format, again);
    va_end(again);
    char *end = strchr(t_why.text + n, '\n');
    if (end != NULL) {
        *end = 0;
        t_why.whole = 1;
    }
}

static int why(int32_t code, const char *means, char *buf, size_t cap) {
    if (code == 0 || t_why.code != code) {
        return 0;
    }
    char other[128];
    if (t_why.own) {
        av_strlcpy(buf, t_why.text, cap);
    } else {
        if (means == NULL) {
            av_strerror(code, other, sizeof(other));
            means = other;
        }
        snprintf(buf, cap, "%s: %s", means, t_why.text);
    }
    // A file's own bytes may stand in there, and the end may be cut off.
    for (const uint8_t *p = (const uint8_t *)buf, *end = p + strlen(buf); p < end;) {
        const uint8_t *from = p;
        int32_t c;
        if (av_utf8_decode(&c, &p, end, 0) < 0) {
            p = p > from ? p : from + 1;
            memset(buf + (from - (const uint8_t *)buf), '?', (size_t)(p - from));
        }
    }
    return 1;
}

// A program can end up with other libraries than the ones its headers belong to: some dependency's search path
// came first. Structs then have other layouts, so nothing may be opened.
#if defined(__EMSCRIPTEN__) // linked statically from one build
static int wrong_library(void) { return -1; }
static void describe_library(int i, char *buf, size_t cap) { (void)i, av_strlcpy(buf, "wrong FFmpeg libraries", cap); }
#else
static const struct {
    const char *name;
    unsigned compiled;
    unsigned (*running)(void);
} LIBRARIES[] = {
    {"libavutil", LIBAVUTIL_VERSION_MAJOR, avutil_version},
    {"libswresample", LIBSWRESAMPLE_VERSION_MAJOR, swresample_version},
    {"libswscale", LIBSWSCALE_VERSION_MAJOR, swscale_version},
    {"libavcodec", LIBAVCODEC_VERSION_MAJOR, avcodec_version},
    {"libavformat", LIBAVFORMAT_VERSION_MAJOR, avformat_version},
    {"libavfilter", LIBAVFILTER_VERSION_MAJOR, avfilter_version},
};
enum { N_LIBRARIES = sizeof(LIBRARIES) / sizeof(LIBRARIES[0]) };

// The index of the first library whose major version is not that of its headers, or -1. Looked up once.
static int wrong_library(void) {
    static volatile uint64_t found = 0; // 0: not looked yet; else the index + 1, past the end when all are right
    uint64_t i = a_load64(&found);
    if (i == 0) {
        while (i < N_LIBRARIES && LIBRARIES[i].running() >> 16 == LIBRARIES[i].compiled) {
            i++;
        }
        a_store64(&found, ++i);
    }
    return i > N_LIBRARIES ? -1 : (int)i - 1;
}

static void describe_library(int i, char *buf, size_t cap) {
    snprintf(buf, cap, "built with the headers of %s %u, but running with %s %u", LIBRARIES[i].name,
             LIBRARIES[i].compiled, LIBRARIES[i].name, LIBRARIES[i].running() >> 16);
}
#endif

// Before anything is opened: 0, or PION_FFMPEG_E_VERSION.
static int32_t begin(void) {
    if (wrong_library() >= 0) {
        return PION_FFMPEG_E_VERSION;
    }
    default_log_level();
    t_why.code = 0;
    return 0;
}

void pion_ffmpeg_set_log_level(int32_t level) {
    a_store64(&g_log_chosen, 1u);
    av_log_set_level(level);
}

const char *pion_ffmpeg_version(void) { return av_version_info(); }
const char *pion_ffmpeg_license(void) { return avformat_license(); }
void pion_ffmpeg_free(void *p) { free(p); }

static int bsf_why(int32_t code, char *buf, size_t cap); // pion_ffmpeg_bsf.h
static int32_t no_decoder(enum AVCodecID id);
static int32_t no_encoder(const char *name, enum AVCodecID id);

// Where an encoder or a filter can be had that this build has not got, as the end of a sentence.
static const char *elsewhere(const char *name) {
    static const char *const WITH_TEXT[] = {PION_FFMPEG_TEXT_HAS}, *const WITH_GPL[] = {PION_FFMPEG_GPL_HAS};
    for (size_t i = 0; i < FF_ARRAY_ELEMS(WITH_TEXT); i++) {
        if (strcmp(WITH_TEXT[i], name) == 0) {
            return PION_FFMPEG_WITH_TEXT;
        }
    }
    for (size_t i = 0; i < FF_ARRAY_ELEMS(WITH_GPL); i++) {
        if (strcmp(WITH_GPL[i], name) == 0) {
            return PION_FFMPEG_WITH_GPL;
        }
    }
    return PION_FFMPEG_ELSEWHERE;
}

// Makes the context of an output: of the container `format`, or if that is empty of the one that the ending of `path` says.
// A small build lacks some, and FFmpeg answers a bare EINVAL. What it logs has the path, which may be an address with a key.
static int32_t output_new(AVFormatContext **fmt, const char *format, const char *path) {
    int rc = avformat_alloc_output_context2(fmt, NULL, format[0] != 0 ? format : NULL, path);
    if (rc != AVERROR(EINVAL)) {
        return rc < 0 ? status_of(rc) : 0;
    }
    return format[0] != 0
               ? why_says(rc, "this FFmpeg build writes no container '%s'%s", bsf_name(format).s, PION_FFMPEG_ELSEWHERE)
               : why_says(rc, "this FFmpeg build writes no container for a file with that ending: name one%s", PION_FFMPEG_ELSEWHERE);
}

#if !defined(__EMSCRIPTEN__)
static void describe_refusal(int32_t code, char *buf, size_t cap);

static _Thread_local char t_output[448]; // what the last failure of an output of `tee` in this thread was
#endif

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
    case PION_FFMPEG_E_BAD_OPTION: own = "unknown encoder option, or a value it cannot have"; break;
    case PION_FFMPEG_E_FILTER_REFUSED: own = "a filter or filter option that is not allowed"; break;
    case PION_FFMPEG_E_NO_FILTER: own = "this FFmpeg build has no such filter"; break;
    case PION_FFMPEG_E_FILTER_OPTION: own = "unknown filter option"; break;
    case PION_FFMPEG_E_COMMAND_TARGET: own = "no filter of the graph has that name, or several have"; break;
    case PION_FFMPEG_E_COMMAND_VALUE: own = "the option cannot have that value, or not while the filter runs"; break;
    case PION_FFMPEG_E_NO_FONT: own = "there is no font to draw the subtitles with"; break;
    case PION_FFMPEG_E_OUTPUT_FULL: own = "too much waits in the filter's other outputs"; break;
    case PION_FFMPEG_E_BAD_GRAPH: own = "malformed filter graph, or inputs and outputs left open"; break;
    case PION_FFMPEG_E_VERSION: own = "an FFmpeg library of another major version than its headers"; break;
    case PION_FFMPEG_E_BAD_COVER: own = "the cover is no JPEG or PNG picture"; break;
    case PION_FFMPEG_E_NO_DEPTH: own = "HDR needs an encoder and a pixel format with 10 bits a colour"; break;
    case PION_FFMPEG_E_NO_BITMAPS: own = "these subtitles are text, not pictures"; break;
    case PION_FFMPEG_E_NO_CANVAS: own = "nothing in the input says how large the picture under these subtitles is"; break;
    case PION_FFMPEG_E_NO_CAPTIONS: own = "no closed captions in these pictures, or none in the channel asked for"; break;
    case PION_FFMPEG_E_CAPTIONS_708: own = "closed captions, but only in the form of CEA-708, which FFmpeg does not read"; break;
    case PION_FFMPEG_E_NO_TEXT: own = "these subtitles cannot be read as text"; break;
    case PION_FFMPEG_E_NOMEM: own = "memory allocation failed"; break;
    case PION_FFMPEG_E_FEED_TIMEOUT: own = "the feed gave nothing for too long"; break;
    case PION_FFMPEG_E_FEED_FAILED: own = "the feed failed"; break;
    case PION_FFMPEG_E_FEED_CLOSED: own = "the feed was closed while its reader needed more"; break;
    case PION_FFMPEG_E_DASH:
        own = "a DASH manifest: FFmpeg before 8.0 may connect to whatever it names; play it with ffmpeg_stream, or, if you trust "
              "it, open it by open_url with \"file\", \"http\", \"https\", \"tls\" and \"tcp\" allowed and tls_verify=0";
        break;
    case PION_FFMPEG_E_SCRIPT: own = "an AviSynth script: to open it is to run it"; break;
    case PION_FFMPEG_E_INDEX_LAST:
        own = "this MP4 has its index at the end, and the input cannot go back from there (a server that gives no ranges, a "
              "pipe): download it first, or have the index put in front (index_first, or -movflags +faststart)";
        break;
    case PION_FFMPEG_E_NO_DEVICES: own = "this FFmpeg has no such kind of device, or ffmpeg_devices did not open it"; break;
    case PION_FFMPEG_E_DEVICE_MODE: own = "the device does not give that size, rate or number of channels"; break;
    case PION_FFMPEG_E_DEVICE_SILENT: own = "the device gave nothing for too long"; break;
    case PION_FFMPEG_E_DEVICE_GONE: own = "the device was unplugged, or ended by itself"; break;
    case PION_FFMPEG_E_NO_CAPTURE: own = "cameras, microphones and screens cannot be read on this system (under Wayland, no screen)"; break;
    case PION_FFMPEG_E_NO_ACCESS:
#if defined(_WIN32)
        own = "the system does not allow it: Settings > Privacy & security > Camera or Microphone, also for desktop apps";
#elif defined(__APPLE__)
        own = "the system does not allow it: System Settings > Privacy & Security > Camera, Microphone or Screen Recording, for "
              "this app or the terminal it runs in, which then has to start anew; if nobody was asked yet, "
              "ffmpeg_devices::ask_access does";
#else
        own = "the system does not allow it: a camera needs the group \"video\", which counts from the next login on";
#endif
        break;
    case PION_FFMPEG_E_NO_PURPOSE: own = "the app's Info.plist lacks NSCameraUsageDescription or NSMicrophoneUsageDescription"; break;
    case PION_FFMPEG_E_SURFACES_HELD: own = "as many pictures are held in the video hardware's memory as `surfaces` allows: close one"; break;
    case PION_FFMPEG_E_MP4_ONLY: own = "only MP4 and MOV can hide a beginning or have their index first"; break;
    case PION_FFMPEG_E_HIDE_LATER: own = "only the first clip can hide its beginning"; break;
    case PION_FFMPEG_E_COPY_EDITS: own = "the input's edit list hides pictures inside the copy that only re-encoding can leave out"; break;
    case PION_FFMPEG_E_COPY_KEY: own = "a video shows pictures in the clip, but has no keyframe there to begin with"; break;
    case PION_FFMPEG_E_BSF_REFUSED: own = "a bitstream filter that is not allowed"; break;
    case PION_FFMPEG_E_BSF_MISSING: own = "this FFmpeg build has no such bitstream filter"; break;
    case PION_FFMPEG_E_BSF_OPTION: own = "unknown option of a bitstream filter, or a value it cannot have"; break;
    case PION_FFMPEG_E_BSF_STREAM: own = "a bitstream filter without a stream it can work on"; break;
    case PION_FFMPEG_E_BSF_FAILED: own = "a bitstream filter failed"; break;
    case PION_FFMPEG_E_MARK: own = "no disposition, or one that nobody can give"; break;
    case PION_FFMPEG_E_MARK_STREAM: own = "dispositions for a stream that is not in the new file"; break;
    case PION_FFMPEG_E_MARK_FORMAT: own = "a disposition that the output container does not keep"; break;
    case PION_FFMPEG_E_ATTACHED: own = "an attachment without a name, data or MIME type, or for a container that holds none"; break;
    case PION_FFMPEG_E_ATTACHED_LIMIT: own = "attachments too large, or too many"; break;
    case PION_FFMPEG_E_INPUT_REFUSED: own = "an input format or option that is not allowed"; break;
    case PION_FFMPEG_E_INPUT_OPTION: own = "an input option that the format does not have, a value it cannot be, or one that is missing"; break;
    case PION_FFMPEG_E_INPUT_FORMAT: own = "this FFmpeg build has no such input format, or not for this source"; break;
    case PION_FFMPEG_E_INPUT_CUT: own = "the input breaks off before its end, or is empty"; break;
    case PION_FFMPEG_E_CONTAINER: own = "the output container cannot hold a chosen stream"; break;
    case PION_FFMPEG_E_EMPTY: own = "nothing to write: no packet lies in the range, or no subtitle shows any text"; break;
    case PION_FFMPEG_E_NO_TIMES: own = "the input's packets lack the times a copy needs"; break;
    case PION_FFMPEG_E_JOIN_STREAM: own = "an input lacks a stream the first one has"; break;
    case PION_FFMPEG_E_JOIN_CODEC: own = "an input's codec or profile differs from the first one's"; break;
    case PION_FFMPEG_E_JOIN_VIDEO: own = "an input's picture size or format differs from the first one's"; break;
    case PION_FFMPEG_E_JOIN_COLOR: own = "an input's colour tags differ from the first one's"; break;
    case PION_FFMPEG_E_JOIN_TURN: own = "an input's rotation or mirroring differs from the first one's"; break;
    case PION_FFMPEG_E_JOIN_AUDIO: own = "an input's sample rate, channels or format differ from the first one's"; break;
    case PION_FFMPEG_E_JOIN_HEADER: own = "an input's codec headers differ from the first one's"; break;
    case PION_FFMPEG_E_JOIN_OPEN: own = "a later clip starts at an open GOP's keyframe, no clean break"; break;
    case PION_FFMPEG_E_OUTLET_FULL: own = "nobody took the output for too long, and no more of it may wait"; break;
    case PION_FFMPEG_E_OUTLET_CLOSED: own = "the outlet was closed while its writer went on"; break;
    case PION_FFMPEG_E_OUTLET_BROKEN: own = "the writer failed or was closed before its end"; break;
    case PION_FFMPEG_E_OUTLET_EMPTY: own = "no output yet"; break;
    case PION_FFMPEG_E_NET_TIMEOUT: own = "the other side did not answer in time"; break;
    case PION_FFMPEG_E_NET_CANCELLED: own = "opening was cancelled"; break;
    default: break;
    }
    if (why(code, own, buf, (size_t)cap) || bsf_why(code, buf, (size_t)cap)) {
        return;
    }
#if !defined(__EMSCRIPTEN__)
    if (code == PION_FFMPEG_E_OUTPUT) {
        av_strlcpy(buf, t_output[0] != 0 ? t_output : "an output of tee failed", (size_t)cap);
        return;
    }
    if (code == PION_FFMPEG_E_NET_NO_PROTOCOL || code == PION_FFMPEG_E_NET_NOT_ALLOWED ||
        code == PION_FFMPEG_E_NET_UNVERIFIED || code == PION_FFMPEG_E_NET_UNGUARDED) {
        describe_refusal(code, buf, (size_t)cap);
        return;
    }
#endif
    if (code == PION_FFMPEG_E_VERSION && wrong_library() >= 0) {
        describe_library(wrong_library(), buf, (size_t)cap);
    } else if (own != NULL) {
        av_strlcpy(buf, own, (size_t)cap);
    } else {
        av_strerror(code, buf, (size_t)cap); // always fills `buf`
    }
}

// Whether `s` is a C string of exactly `len` bytes.
static int is_text(const char *s, int64_t len) {
    return s != NULL && len >= 0 && len <= INT32_MAX && memchr(s, 0, (size_t)len + 1u) == s + len;
}

void PION_FFMPEG_SAME_BUILD(void) {} // pion_ffmpeg_build.h

#include "pion_ffmpeg_nvidia.h"

int32_t pion_ffmpeg_has_codec(const char *name, int64_t len, int32_t encoder) {
    if (!is_text(name, len)) {
        return 0;
    }
    const AVCodec *codec = encoder ? avcodec_find_encoder_by_name(name) : avcodec_find_decoder_by_name(name);
    if (IS_OURS && encoder && codec != NULL && is_nvenc(codec->name)) {
        return nvenc_works(codec);
    }
    return codec != NULL;
}

#if defined(__linux__) && !defined(__ANDROID__)
// The function `name` when `lib` itself has it: a lookup goes on into the libraries `lib` needs.
static void *own_symbol(void *lib, const char *name) {
    struct link_map *map = NULL;
    Dl_info at;
    void *f = dlsym(lib, name);
    if (f == NULL || dlinfo(lib, RTLD_DI_LINKMAP, &map) != 0 || dladdr(f, &at) == 0 || at.dli_fname == NULL ||
        strcmp(at.dli_fname, map->l_name) != 0) {
        return NULL;
    }
    return f;
}

// Whether `lib` is an OpenH264 of the version that `bundled/` has the headers of.
static int is_openh264(void *lib) {
    unsigned version[4] = {0, 0, 0, 0}; // OpenH264Version
    void (*get)(unsigned *);
    *(void **)&get = own_symbol(lib, "WelsGetCodecVersionEx");
    if (get == NULL || own_symbol(lib, "WelsCreateSVCEncoder") == NULL ||
        own_symbol(lib, "WelsDestroySVCEncoder") == NULL) {
        return 0;
    }
    get(version);
    return version[0] == 2 && version[1] == 7;
}

int32_t pion_ffmpeg_load_openh264(const char *path, int64_t len) {
    if (!is_text(path, len) || path[0] != '/') {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (wrong_library() >= 0) {
        return PION_FFMPEG_E_VERSION;
    }
    const AVCodec *codec = avcodec_find_encoder_by_name("libopenh264");
    if (codec == NULL) {
        return no_encoder("libopenh264", AV_CODEC_ID_NONE);
    }
    if (access(path, R_OK) != 0) {
        return AVERROR(errno);
    }
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (lib == NULL) {
        return AVERROR_INVALIDDATA;
    }
    // Only a checked one goes where the encoder looks, which takes the first it finds there.
    if (!is_openh264(lib)) {
        dlclose(lib);
        return AVERROR_INVALIDDATA;
    }
    void *shared = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (shared != NULL) {
        dlclose(shared); // the same library: `lib` keeps it
    }
    if (shared != lib || dlsym(RTLD_DEFAULT, "WelsCreateSVCEncoder") != dlsym(lib, "WelsCreateSVCEncoder")) {
        dlclose(lib);
        return shared != lib ? AVERROR_INVALIDDATA : AVERROR(EEXIST);
    }
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (c == NULL) {
        dlclose(lib);
        return PION_FFMPEG_E_NOMEM;
    }
    c->width = c->height = 64;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->time_base = (AVRational){1, 25};
    int rc = avcodec_open2(c, codec, NULL);
    avcodec_free_context(&c);
    if (rc < 0) {
        dlclose(lib);
        return AVERROR_INVALIDDATA;
    }
    return 0;
}
#else
int32_t pion_ffmpeg_load_openh264(const char *path, int64_t len) {
    return is_text(path, len) ? AVERROR(ENOSYS) : PION_FFMPEG_E_BAD_ARG;
}
#endif

// "file:<path>", so that FFmpeg never reads a protocol out of the path itself. NULL without memory.
static int is_cover(const AVStream *st) { return (st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0; }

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

#include "pion_ffmpeg_rgba.h"

// Whether a matrix of video made its numbers.
static int is_yuv(enum AVPixelFormat f) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f);
    return d != NULL && (d->flags & AV_PIX_FMT_FLAG_RGB) == 0 && d->nb_components >= 3 && !is_xyz(f);
}

static int is_hdr(enum AVColorTransferCharacteristic t) { return t == AVCOL_TRC_SMPTE2084 || t == AVCOL_TRC_ARIB_STD_B67; }

// Whether `c` names no matrix of video.
static int no_matrix(enum AVColorSpace c) {
    return c == AVCOL_SPC_UNSPECIFIED || c == AVCOL_SPC_RESERVED || c == AVCOL_SPC_RGB;
}

// The matrix of untagged video: BT.709 from 720 lines up, BT.601 below, as players assume.
static enum AVColorSpace matrix_or_default(enum AVColorSpace c, int height) {
    if (no_matrix(c)) {
        return height >= 720 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    }
    return c;
}

// Where a frame keeps its duration, in ticks of its time base (0 = unknown).
static int64_t *frame_ticks(AVFrame *f) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 30, 100)
    return &f->duration;
#else
    return &f->pkt_duration;
#endif
}

// The layouts are not const: FFmpeg 5.1 takes them so.
// The two sample formats a caller may choose from.
static enum AVSampleFormat format_of(int is_float) { return is_float ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_S16; }
static int bytes_of(int is_float) { return is_float ? 4 : 2; }

// Pictures as the caller sees them.
static enum AVPixelFormat rgba_of(int deep) { return deep ? AV_PIX_FMT_RGBA64 : AV_PIX_FMT_RGBA; }
static int pixel_of(int deep) { return deep ? 8 : 4; } // bytes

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

// Of sound beside pictures (pion_ffmpeg_sound.h). All but `ends_us` and `lag_us` are places on the one line of the film.
typedef struct quiet {
    int of;           // the recording of its last packet, one of `joined`
    int hushed;       // silence was given since the last sound
    int64_t ends_us;  // where that packet ends by its own clock; UNKNOWN = none came
    int64_t lag_us;   // so far behind the pictures of its time the file had it
    int64_t came_us;  // the film was here when sound last came, in time or late
    int64_t heard_us; // up to here there was sound, or silence in its place
    int64_t owed_us;  // silence up to here comes before anything else; 0 = none
} quiet_t;

typedef struct { // Rejected packets from the middle of a frame of sound, before the first whole one.
    int64_t shift; // by how much FFmpeg advanced the clock for a piece of AC-3, in stream ticks
    int rate;      // before the jump: a few bytes in the first packet can look like another rate
    int count;     // -1 once a whole frame or one to be played has gone through
    int needed;    // some would have been heard: an error if no whole one follows
} sound_rest_t;

// Audio frames that arrived without a timestamp since open or flush (e.g. WMA Pro superframe priming), held until the
// first dated frame lets us count backward from its timestamp by their sample counts (or EOF / cap releases them as-is).
#define UNDATED_MAX 128

typedef struct {
    AVFrame **at;
    int n, cap, head;
    int dated; // 1 once a dated frame, EOF, or cap ended initial buffering
    int ready; // 1 while draining buffered frames in `at[head..n)`
    int eof;   // 1 if EOF was seen while buffered frames waited
#if defined(PION_FFMPEG_TESTING)
    int test_init, test_left;
#endif
} undated_t;

#if defined(PION_FFMPEG_TESTING)
static volatile uint64_t g_undated_test_drop = 0;
void pion_ffmpeg_test_drop_audio_ts(int n) { a_store64(&g_undated_test_drop, n > 0 ? (uint64_t)n : 0); }
#endif

static void undated_reset(undated_t *u) {
    for (int i = u->head; i < u->n; i++) {
        av_frame_free(&u->at[i]);
    }
    u->n = u->head = u->dated = u->ready = u->eof = 0;
#if defined(PION_FFMPEG_TESTING)
    u->test_init = u->test_left = 0;
#endif
}

static void undated_free(undated_t *u) {
    undated_reset(u);
    free(u->at);
    u->at = NULL;
    u->cap = 0;
}

static int undated_push(undated_t *u, AVFrame *f) {
    if (u->n == u->cap) {
        int cap = u->cap == 0 ? 16 : u->cap * 2;
        AVFrame **p = realloc(u->at, (size_t)cap * sizeof(*p));
        if (p == NULL) {
            return AVERROR(ENOMEM);
        }
        u->at = p;
        u->cap = cap;
    }
    AVFrame *slot = av_frame_alloc();
    if (slot == NULL) {
        return AVERROR(ENOMEM);
    }
    av_frame_move_ref(slot, f);
    u->at[u->n++] = slot;
    return 0;
}

static void undated_pop(undated_t *u, AVFrame *f) {
    av_frame_move_ref(f, u->at[u->head]);
    av_frame_free(&u->at[u->head++]);
    if (u->head == u->n) {
        u->head = u->n = u->ready = 0;
    }
}

// Bit-reservoir WMAv1/WMAv2 (`flags2 & 0x0002`) stamps its first decoded superframe after open or
// flush with a fixed +2-block offset even when 1 block (at open) or 3 blocks (after seek into a
// partial frame) were actually dropped; the second superframe's PTS is accurate.
static int wma_reservoir(const AVCodecContext *ctx) {
    if (ctx == NULL || ctx->extradata == NULL) {
        return 0;
    }
    if (ctx->codec_id == AV_CODEC_ID_WMAV1 && ctx->extradata_size >= 4) {
        return (AV_RL16(ctx->extradata + 2) & 2) != 0;
    }
    if (ctx->codec_id == AV_CODEC_ID_WMAV2 && ctx->extradata_size >= 6) {
        return (AV_RL16(ctx->extradata + 4) & 2) != 0;
    }
    return 0;
}

static void undated_backdate(undated_t *u, int from, AVRational tb, int64_t anchor) {
    if (tb.num <= 0 || tb.den <= 0) {
        return;
    }
    int64_t base = anchor;
    int64_t samples = 0;
    int rate = 0;
    for (int i = u->n - 1; i >= from; i--) {
        AVFrame *h = u->at[i];
        if (h->sample_rate <= 0 || h->nb_samples <= 0) {
            break;
        }
        if (rate != 0 && h->sample_rate != rate) {
            base = u->at[i + 1]->best_effort_timestamp;
            samples = 0;
        }
        if (samples > INT64_MAX - h->nb_samples) {
            break;
        }
        rate = h->sample_rate;
        samples += h->nb_samples;
        int64_t delta = av_rescale_q(samples, (AVRational){1, rate}, tb);
        if (delta < 0) {
            break;
        }
        int64_t t = av_sat_sub64(base, delta);
        h->best_effort_timestamp = t;
        h->pts = t;
    }
}

static int undated_receive(AVCodecContext *ctx, AVRational tb, int hold, undated_t *u, AVFrame *f) {
    av_frame_unref(f);
    for (;;) {
        if (u->ready) {
            undated_pop(u, f);
            return 0;
        }
        if (u->eof) {
            return AVERROR_EOF;
        }
        int rc = avcodec_receive_frame(ctx, f);
        if (rc == AVERROR_EOF) {
            if (u->n > u->head) {
                u->dated = 1;
                u->ready = 1;
                u->eof = 1;
                continue;
            }
            return AVERROR_EOF;
        }
        if (rc < 0) {
            return rc;
        }
#if defined(PION_FFMPEG_TESTING)
        if (!u->test_init) {
            u->test_init = 1;
            u->test_left = (int)a_load64(&g_undated_test_drop);
        }
        if (u->test_left > 0) {
            u->test_left--;
            f->pts = AV_NOPTS_VALUE;
            f->best_effort_timestamp = AV_NOPTS_VALUE;
        }
#endif
        if (u->dated || !hold) {
            u->dated = 1;
            return 0;
        }
        int64_t ts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp : f->pts;
        if (ts != AV_NOPTS_VALUE) {
            if (u->n == u->head) {
                if (wma_reservoir(ctx) && f->sample_rate > 0 && f->nb_samples > 0) {
                    rc = undated_push(u, f);
                    if (rc < 0) {
                        av_frame_unref(f);
                        return rc;
                    }
                    continue;
                }
                u->dated = 1;
                return 0;
            }
            u->dated = 1;
            int from = u->head;
            AVFrame *h = u->at[u->head];
            int64_t ts0 = h->best_effort_timestamp != AV_NOPTS_VALUE ? h->best_effort_timestamp : h->pts;
            if (ts0 != AV_NOPTS_VALUE) {
                int shift = 0;
                if (u->n == u->head + 1 && tb.num > 0 && tb.den > 0 && h->sample_rate > 0 && h->nb_samples > 0) {
                    int64_t dur = av_rescale_q(h->nb_samples, (AVRational){1, h->sample_rate}, tb);
                    int64_t want = av_sat_sub64(ts, dur);
                    int64_t diff = av_sat_sub64(near_us(want, tb), near_us(ts0, tb));
                    if (diff < 0) {
                        diff = diff == INT64_MIN ? INT64_MAX : -diff;
                    }
                    int64_t cap = av_clip64(av_rescale_q(4096, (AVRational){1, h->sample_rate}, AV_TIME_BASE_Q) + 100000, 100000, 600000);
                    shift = dur >= 0 && diff <= cap;
                }
                if (!shift) {
                    from = u->head + 1;
                }
            }
            if (from < u->n) {
                undated_backdate(u, from, tb, ts);
            }
            rc = undated_push(u, f);
            if (rc < 0) {
                av_frame_unref(f);
                return rc;
            }
            u->ready = 1;
            continue;
        }
        if (f->sample_rate <= 0 || f->nb_samples <= 0) {
            u->dated = 1;
            if (u->n == u->head) {
                return 0;
            }
            rc = undated_push(u, f);
            if (rc < 0) {
                av_frame_unref(f);
                return rc;
            }
            u->ready = 1;
            continue;
        }
        rc = undated_push(u, f);
        if (rc < 0) {
            av_frame_unref(f);
            return rc;
        }
        if (u->n - u->head >= UNDATED_MAX) {
            u->dated = 1;
            u->ready = 1;
        }
    }
}

typedef struct {
    int delay; // of sound: the samples that its encoder put before the beginning, which the first packet says (`send_sound`)
    int met;   // that packet came by: `first_packet` knows it again by these two
    int64_t pos, pts;
} first_sound_t;
typedef struct decoder {
    int index; // stream, -1 = not selected
    int done;  // every frame was given
    int gave;  // whether any frame has been given or skipped since open or seek
    first_sound_t first;
    // Whether its decoder was told to leave samples out and has given none since, and if they lie where the reader was before.
    enum { OWES_NOTHING, OWES_HERE, OWES_ELSEWHERE } owes;
    sound_rest_t rest;
    undated_t undated;
    AVCodecContext *ctx;
    int64_t next_us; // where the next frame starts if it does not say
    int64_t from_us; // frames that end by then were given before the demuxer had to go back; UNKNOWN = none
    int came;        // a frame came since the last seek, ...
    int past;        // ... and one of another recording, for which the time sought means nothing
    AVRational rate; // cached video frame rate for frames without a duration
    quiet_t quiet;

    // Of sound: into the caller's samples.
    SwrContext *swr;
    AVChannelLayout swr_in;
    enum AVSampleFormat swr_format;
    int swr_rate, out_rate, out_channels;
#if !defined(__EMSCRIPTEN__)
    // Of a device's sound, which is kept on time (`sound_on_time`):
    int paced;       // it has begun, at second 0: from there on the samples given count, not the times of packets
    int64_t given;   // samples given
    int64_t hush;    // samples of silence to be given first
    double ratio;    // by how much what comes now is made longer
#endif
} decoder_t;

// ---------------------------------------------------------------------------------------------
// Feeds: an input that the caller fetches
// ---------------------------------------------------------------------------------------------
//
// One range is wanted at a time, `want_len` bytes from `want` on; `want` moves on as they come. They land in blocks
// that are filled from their beginning, so the bytes of a block are always one piece. The reader asks for a small
// range where it goes and for more and more where it goes on, and for the next one before it runs out, so that a
// connection is kept busy, but a jump costs little.

typedef struct feed feed_t;

#if !defined(__EMSCRIPTEN__)
#define FEED_BLOCK  65536
#if defined(PION_FFMPEG_TESTING)
#define FEED_BLOCKS 96 // 6 MiB: with no more than 2 * FEED_MOST what came ahead would be the oldest there is, and go unread
#else
#define FEED_BLOCKS 256 // 16 MiB, so that a file with its sound far from its pictures is not fetched twice
#endif
#define FEED_LEAST  ((int64_t)128 << 10)
#define FEED_MOST   ((int64_t)2 << 20)

typedef struct feed_block {
    int64_t at; // a multiple of FEED_BLOCK
    int64_t have;
    uint64_t used;
    uint8_t *data;
} feed_block_t;

// Held by its handle and by its reader. `lock` is a leaf: nothing else is taken under it.
struct feed {
    pion_ffmpeg_lock_t lock;
    pion_ffmpeg_cond_t cond; // both sides wait on it
    int refs;
    int taken;      // it has or had its reader
    int32_t status; // why it is over; 0 = it is not
    int64_t size;
    int32_t timeout_ms;
    int64_t want, want_len;
    int64_t ahead;  // length of the last range asked for
    uint64_t given; // counts what came and was wanted
    uint64_t clock;
    int n_blocks;
    feed_block_t blocks[FEED_BLOCKS];
};

static void feed_drop(feed_t *f) {
    pion_ffmpeg_lock(&f->lock);
    int refs = --f->refs;
    pion_ffmpeg_unlock(&f->lock);
    if (refs > 0) {
        return;
    }
    for (int i = 0; i < f->n_blocks; i++) {
        free(f->blocks[i].data);
    }
    pion_ffmpeg_cond_free(&f->cond);
    pion_ffmpeg_lock_free(&f->lock);
    free(f);
}

// The first reason stays.
static void feed_over(feed_t *f, int32_t status) {
    if (f->status == 0) {
        f->status = status;
        f->want_len = 0;
        pion_ffmpeg_cond_broadcast(&f->cond);
    }
}

static void feed_stop(feed_t *f, int32_t status) {
    pion_ffmpeg_lock(&f->lock);
    feed_over(f, status);
    pion_ffmpeg_unlock(&f->lock);
}

static int32_t feed_take(feed_t *f) {
    pion_ffmpeg_lock(&f->lock);
    int32_t st = f->taken ? PION_FFMPEG_E_BAD_ARG : f->status;
    if (st == 0) {
        f->taken = 1;
        f->refs++;
    }
    pion_ffmpeg_unlock(&f->lock);
    return st;
}

static feed_block_t *feed_block(feed_t *f, int64_t pos) {
    int64_t at = pos - pos % FEED_BLOCK;
    for (int i = 0; i < f->n_blocks; i++) {
        if (f->blocks[i].at == at) {
            return &f->blocks[i];
        }
    }
    return NULL;
}

// The first byte at or behind `pos` that is not here, `end` when there is none before it. Of a block that is not
// here at all, that is its first byte.
static int64_t feed_gap(feed_t *f, int64_t pos, int64_t end) {
    while (pos < end) {
        int64_t at = pos - pos % FEED_BLOCK;
        const feed_block_t *b = feed_block(f, pos);
        int64_t have = b == NULL ? 0 : b->have;
        if (have < FEED_BLOCK) {
            return FFMIN(at + have, end);
        }
        pos = at + FEED_BLOCK;
    }
    return end;
}

static void feed_want(feed_t *f, int64_t from) {
    int goes_on = from > 0 && feed_block(f, from - 1) != NULL;
    f->ahead = goes_on ? FFMIN(f->ahead * 2, FEED_MOST) : FEED_LEAST;
    int64_t end = f->size - from < f->ahead ? f->size : from + f->ahead;
    // Up to the next piece that is here.
    for (int64_t at = from - from % FEED_BLOCK + FEED_BLOCK; at < end; at += FEED_BLOCK) {
        if (feed_block(f, at) != NULL) {
            end = at;
        }
    }
    f->want = from;
    f->want_len = end - from;
    pion_ffmpeg_cond_broadcast(&f->cond);
}

// Asks for what lies from `from` on, unless it is about to come.
static void feed_ask(feed_t *f, int64_t from) {
    if (f->want_len == 0 || from < f->want || from - f->want >= FFMIN(f->want_len, FEED_LEAST)) {
        feed_want(f, from);
    }
}

// Bytes from `pos` (inside the input) on, at least one, or why there are none. Waits for them.
static int32_t feed_get(feed_t *f, int64_t pos, uint8_t *buf, int size) {
    pion_ffmpeg_lock(&f->lock);
    int64_t since = now_us();
    uint64_t given = f->given;
    int32_t n = 0;
    for (;;) {
        feed_block_t *b = feed_block(f, pos);
        int64_t in = pos % FEED_BLOCK;
        if (b != NULL && b->have > in) {
            n = (int32_t)FFMIN(b->have - in, size);
            memcpy(buf, b->data + in, (size_t)n);
            b->used = ++f->clock;
            break;
        }
        if (f->status != 0) {
            n = f->status;
            break;
        }
        feed_ask(f, b == NULL ? pos - in : b->at + b->have);
        int64_t now = now_us();
        if (f->given != given) {
            given = f->given;
            since = now;
        }
        int64_t left = f->timeout_ms - (now - since) / 1000;
        if (left <= 0) {
            feed_over(f, PION_FFMPEG_E_FEED_TIMEOUT);
            continue;
        }
        pion_ffmpeg_cond_wait_for(&f->cond, &f->lock, (int32_t)left);
    }
    if (n > 0 && f->status == 0 && f->want_len == 0 && f->ahead > FEED_LEAST) {
        int64_t half = pos + f->ahead / 2;
        int64_t gap = feed_gap(f, pos + n, half < f->size ? half : f->size);
        if (gap < half && gap < f->size) {
            feed_want(f, gap);
        }
    }
    pion_ffmpeg_unlock(&f->lock);
    return n;
}

// A block for `at`, in place of the one that was not used for longest once there are enough. NULL without memory.
static feed_block_t *feed_new_block(feed_t *f, int64_t at) {
    feed_block_t *b = &f->blocks[0];
    if (f->n_blocks < FEED_BLOCKS) {
        b = &f->blocks[f->n_blocks];
        b->data = malloc(FEED_BLOCK);
        if (b->data == NULL) {
            return NULL;
        }
        f->n_blocks++;
    } else {
        for (int i = 1; i < f->n_blocks; i++) {
            b = f->blocks[i].used < b->used ? &f->blocks[i] : b;
        }
    }
    b->at = at;
    b->have = 0;
    return b;
}

int64_t pion_ffmpeg_feed_new(int64_t size, int32_t timeout_ms) {
    if (size <= 0 || size > INT64_MAX - FEED_MOST || timeout_ms <= 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    feed_t *f = calloc(1, sizeof(*f));
    if (f == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    f->refs = 1;
    f->size = size;
    f->timeout_ms = timeout_ms;
    f->ahead = FEED_LEAST;
    if (!pion_ffmpeg_lock_init(&f->lock)) {
        free(f);
        return PION_FFMPEG_E_NOMEM;
    }
    if (!pion_ffmpeg_cond_init(&f->cond)) {
        pion_ffmpeg_lock_free(&f->lock);
        free(f);
        return PION_FFMPEG_E_NOMEM;
    }
    int64_t h = publish(f, PION_FFMPEG_SLOT_FEED);
    if (h <= 0) {
        feed_drop(f);
    }
    return h;
}

int32_t pion_ffmpeg_feed_next(int64_t h, int64_t *range) {
    if (range == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_FEED);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    feed_t *f = s->obj;
    pion_ffmpeg_lock(&f->lock);
    while (f->status == 0 && f->want_len == 0) {
        pion_ffmpeg_cond_wait(&f->cond, &f->lock);
    }
    range[0] = f->want;
    range[1] = f->want_len;
    int32_t wanted = f->status == 0;
    pion_ffmpeg_unlock(&f->lock);
    unpin(s);
    return wanted;
}

int32_t pion_ffmpeg_feed_give(int64_t h, int64_t offset, const uint8_t *data, int64_t len) {
    if (offset < 0 || len < 0 || (data == NULL && len > 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_FEED);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    feed_t *f = s->obj;
    int32_t taken = 0;
    pion_ffmpeg_lock(&f->lock);
    if (offset > f->size || len > f->size - offset) {
        taken = PION_FFMPEG_E_BAD_ARG;
    } else if (f->want_len > 0 && offset <= f->want && len > f->want - offset) {
        data += f->want - offset;
        len = FFMIN(len - (f->want - offset), f->want_len);
        while (len > 0) {
            int64_t in = f->want % FEED_BLOCK;
            feed_block_t *b = feed_block(f, f->want);
            if (b == NULL && in == 0) {
                b = feed_new_block(f, f->want);
            }
            if (b == NULL) {
                feed_over(f, PION_FFMPEG_E_NOMEM);
                break;
            }
            int64_t n = FFMIN(FEED_BLOCK - in, len);
            memcpy(b->data + in, data, (size_t)n);
            b->have = in + n;
            b->used = ++f->clock;
            data += n;
            len -= n;
            f->want += n;
            f->want_len -= n;
            taken = 1;
        }
        f->given++;
        pion_ffmpeg_cond_broadcast(&f->cond);
    }
    pion_ffmpeg_unlock(&f->lock);
    unpin(s);
    return taken;
}

int32_t pion_ffmpeg_feed_fail(int64_t h) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_FEED);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    feed_stop(s->obj, PION_FFMPEG_E_FEED_FAILED);
    unpin(s);
    return 0;
}

int32_t pion_ffmpeg_feed_close(int64_t h) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_FEED);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    feed_stop(s->obj, PION_FFMPEG_E_FEED_CLOSED); // ends the calls that unpublish waits for
    unpin(s);
    int32_t rc = 0;
    feed_t *f = unpublish(h, PION_FFMPEG_SLOT_FEED, &rc);
    if (f != NULL) {
        feed_drop(f);
    }
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Parts: an input that comes in pieces, one behind the other
// ---------------------------------------------------------------------------------------------
//
// Nothing is asked for and nothing goes back. Whoever hands out the work waits on a bell, which rings when a reader has
// used up a piece: one bell for all parts of a program that belong together, and its lock is theirs too (a leaf).

typedef struct bell {
    pion_ffmpeg_lock_t lock;
    pion_ffmpeg_cond_t cond;
    int refs;
    int over;
    int64_t rings;
} bell_t;

typedef struct piece {
    struct piece *next;
    int64_t len;
    uint8_t data[];
} piece_t;

typedef struct parts {
    bell_t *bell;
    int refs; // its handle and its reader
    int taken;
    int32_t end;    // what the reader gets behind the last piece: 1 the end, negative a failure; 0 = more may come
    int32_t status; // why it is over; 0 = it is not
    int32_t timeout_ms;
    const AVInputFormat *format;
    piece_t *first, *last;
    int64_t used; // of `first`
    int64_t pieces, bytes; // that wait
    uint64_t given;
} parts_t;

static void bell_ring(bell_t *b) {
    b->rings++;
    pion_ffmpeg_cond_broadcast(&b->cond);
}

static void bell_drop(bell_t *b) {
    pion_ffmpeg_lock(&b->lock);
    int refs = --b->refs;
    pion_ffmpeg_unlock(&b->lock);
    if (refs == 0) {
        pion_ffmpeg_cond_free(&b->cond);
        pion_ffmpeg_lock_free(&b->lock);
        free(b);
    }
}

static void parts_pop(parts_t *p) {
    piece_t *one = p->first;
    p->first = one->next;
    p->last = p->first == NULL ? NULL : p->last;
    p->pieces--;
    p->bytes -= one->len - p->used;
    p->used = 0;
    free(one);
}

// The first reason stays. What waits is of no use to anyone then.
static void parts_over(parts_t *p, int32_t status) {
    if (p->status == 0) {
        p->status = status;
        while (p->first != NULL) {
            parts_pop(p);
        }
        bell_ring(p->bell);
    }
}

static void parts_stop(parts_t *p, int32_t status) {
    pion_ffmpeg_lock(&p->bell->lock);
    parts_over(p, status);
    pion_ffmpeg_unlock(&p->bell->lock);
}

static void parts_drop(parts_t *p) {
    bell_t *b = p->bell;
    pion_ffmpeg_lock(&b->lock);
    int refs = --p->refs;
    pion_ffmpeg_unlock(&b->lock);
    if (refs > 0) {
        return;
    }
    while (p->first != NULL) {
        parts_pop(p);
    }
    free(p);
    bell_drop(b);
}

// The next bytes, at least one; 0 at the end; or why there are none. Waits for them.
static int32_t parts_get(parts_t *p, uint8_t *buf, int size) {
    bell_t *b = p->bell;
    pion_ffmpeg_lock(&b->lock);
    int64_t since = now_us();
    uint64_t given = p->given;
    while (p->status == 0 && p->first == NULL && p->end == 0) {
        int64_t now = now_us();
        if (p->given != given) {
            given = p->given;
            since = now;
        }
        int64_t left = p->timeout_ms - (now - since) / 1000;
        if (left <= 0) {
            parts_over(p, PION_FFMPEG_E_FEED_TIMEOUT);
        } else {
            pion_ffmpeg_cond_wait_for(&b->cond, &b->lock, (int32_t)left);
        }
    }
    int32_t n = p->status != 0 ? p->status : FFMIN(p->end, 0);
    if (p->status == 0 && p->first != NULL) {
        n = (int32_t)FFMIN(p->first->len - p->used, size);
        memcpy(buf, p->first->data + p->used, (size_t)n);
        p->used += n;
        p->bytes -= n;
        if (p->used == p->first->len) {
            parts_pop(p);
            bell_ring(b);
        }
    }
    pion_ffmpeg_unlock(&b->lock);
    return n;
}

int64_t pion_ffmpeg_now_ms(void) { return now_us() / 1000; }

int64_t pion_ffmpeg_bell_new(void) {
    bell_t *b = calloc(1, sizeof(*b));
    if (b == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    b->refs = 1;
    if (!pion_ffmpeg_lock_init(&b->lock)) {
        free(b);
        return PION_FFMPEG_E_NOMEM;
    }
    if (!pion_ffmpeg_cond_init(&b->cond)) {
        pion_ffmpeg_lock_free(&b->lock);
        free(b);
        return PION_FFMPEG_E_NOMEM;
    }
    int64_t h = publish(b, PION_FFMPEG_SLOT_BELL);
    if (h <= 0) {
        bell_drop(b);
    }
    return h;
}

int32_t pion_ffmpeg_bell_ring(int64_t h) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_BELL);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    bell_t *b = s->obj;
    pion_ffmpeg_lock(&b->lock);
    bell_ring(b);
    pion_ffmpeg_unlock(&b->lock);
    unpin(s);
    return 0;
}

int64_t pion_ffmpeg_bell_wait(int64_t h, int64_t heard, int64_t timeout_ms) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_BELL);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    bell_t *b = s->obj;
    int64_t since = now_us();
    pion_ffmpeg_lock(&b->lock);
    while (!b->over && b->rings == heard) {
        int64_t left = timeout_ms < 0 ? INT32_MAX : timeout_ms - (now_us() - since) / 1000;
        if (left <= 0) {
            break;
        }
        pion_ffmpeg_cond_wait_for(&b->cond, &b->lock, (int32_t)FFMIN(left, INT32_MAX));
    }
    int64_t rings = b->over ? PION_FFMPEG_E_BAD_HANDLE : b->rings;
    pion_ffmpeg_unlock(&b->lock);
    unpin(s);
    return rings;
}

int32_t pion_ffmpeg_bell_close(int64_t h) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_BELL);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    bell_t *b = s->obj;
    pion_ffmpeg_lock(&b->lock);
    b->over = 1; // ends the calls that unpublish waits for
    bell_ring(b);
    pion_ffmpeg_unlock(&b->lock);
    unpin(s);
    int32_t rc = 0;
    b = unpublish(h, PION_FFMPEG_SLOT_BELL, &rc);
    if (b != NULL) {
        bell_drop(b);
    }
    return rc;
}

static int input_is_pcm(const AVInputFormat *f); // pion_ffmpeg_input.h
static int input_is_video(const AVInputFormat *f);

int64_t pion_ffmpeg_parts_new(int64_t bell, const char *format, int64_t format_len, int32_t timeout_ms) {
    static const char *const FORMATS[] = {"mpegts", "mov", "aac", "mp3"}; // that can be read without going back
    if (!is_text(format, format_len) || timeout_ms <= 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    const AVInputFormat *found = NULL;
    for (int i = 0; i < (int)FF_ARRAY_ELEMS(FORMATS); i++) {
        if (strcmp(format, FORMATS[i]) == 0) {
            found = av_find_input_format(format);
            if (found == NULL) {
                return AVERROR_DEMUXER_NOT_FOUND;
            }
        }
    }
    if (found == NULL) {
        found = av_find_input_format(format);
        if (found == NULL || !(input_is_video(found) || input_is_pcm(found))) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    parts_t *p = calloc(1, sizeof(*p));
    if (p == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    pion_ffmpeg_slot_t *s = pin(bell, PION_FFMPEG_SLOT_BELL);
    if (s == NULL) {
        free(p);
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    p->bell = s->obj;
    pion_ffmpeg_lock(&p->bell->lock);
    p->bell->refs++;
    pion_ffmpeg_unlock(&p->bell->lock);
    unpin(s);
    p->refs = 1;
    p->timeout_ms = timeout_ms;
    p->format = found;
    int64_t h = publish(p, PION_FFMPEG_SLOT_PARTS);
    if (h <= 0) {
        parts_drop(p);
    }
    return h;
}

int32_t pion_ffmpeg_parts_give(int64_t h, const uint8_t *data, int64_t len) {
    if (len < 0 || (data == NULL && len > 0) || (uint64_t)len > SIZE_MAX - sizeof(piece_t)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_PARTS);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    parts_t *p = s->obj;
    piece_t *one = len == 0 ? NULL : malloc(sizeof(*one) + (size_t)len);
    int32_t rc = len > 0 && one == NULL ? PION_FFMPEG_E_NOMEM : 1;
    if (one != NULL) {
        one->next = NULL;
        one->len = len;
        memcpy(one->data, data, (size_t)len);
    }
    pion_ffmpeg_lock(&p->bell->lock);
    if (rc == 1 && p->end != 0) {
        rc = p->end > 0 ? PION_FFMPEG_E_BAD_ARG : 0;
    } else if (rc == 1 && p->status != 0) {
        rc = 0;
    } else if (rc == 1 && one == NULL) {
        p->given++; // still on its way
        pion_ffmpeg_cond_broadcast(&p->bell->cond);
    } else if (one != NULL) {
        if (p->last == NULL) {
            p->first = one;
        } else {
            p->last->next = one;
        }
        p->last = one;
        p->pieces++;
        p->bytes += len;
        p->given++;
        one = NULL;
        pion_ffmpeg_cond_broadcast(&p->bell->cond);
    }
    pion_ffmpeg_unlock(&p->bell->lock);
    free(one);
    unpin(s);
    return rc;
}

int32_t pion_ffmpeg_parts_waiting(int64_t h, int64_t *out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_PARTS);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const parts_t *p = s->obj;
    pion_ffmpeg_lock(&p->bell->lock);
    out[0] = p->pieces;
    out[1] = p->bytes;
    pion_ffmpeg_unlock(&p->bell->lock);
    unpin(s);
    return 0;
}

static int32_t parts_finish(int64_t h, int32_t end) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_PARTS);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    parts_t *p = s->obj;
    pion_ffmpeg_lock(&p->bell->lock);
    p->end = p->end == 0 ? end : p->end;
    pion_ffmpeg_cond_broadcast(&p->bell->cond);
    pion_ffmpeg_unlock(&p->bell->lock);
    unpin(s);
    return 0;
}

int32_t pion_ffmpeg_parts_end(int64_t h) { return parts_finish(h, 1); }

int32_t pion_ffmpeg_parts_fail(int64_t h) { return parts_finish(h, PION_FFMPEG_E_FEED_FAILED); }

int32_t pion_ffmpeg_parts_close(int64_t h) {
    int32_t rc = 0;
    parts_t *p = unpublish(h, PION_FFMPEG_SLOT_PARTS, &rc);
    if (p != NULL) {
        parts_stop(p, PION_FFMPEG_E_FEED_CLOSED);
        parts_drop(p);
    }
    return rc;
}
#endif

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

static int is_segment(const AVOutputFormat *of) {
    return av_match_name("segment", of->name) || av_match_name("stream_segment", of->name);
}

// The last decoding time in an ASF packet must be no earlier than the first. With audio_preload, FFmpeg can put sound
// before a picture that should come first and abort the process in flush_packet (asfenc.c).
static int32_t check_preload(const AVOutputFormat *of, int ahead) {
    return ahead && of != NULL && av_match_name(of->name, "asf,asf_stream")
               ? why_says(PION_FFMPEG_E_BAD_OPTION, "ASF needs packets in time order. Omit audio_preload or set it to 0")
               : 0;
}

// ---------------------------------------------------------------------------------------------
// Connections
// ---------------------------------------------------------------------------------------------
//
// FFmpeg connects by itself only for `reader_open_url` and `writer_open_url`, and only with the protocols of one list,
// which holds wherever a playlist, a redirect or `tee` leads. FFmpeg's own `protocol_whitelist` is a part of that, but it
// says nothing of formats ("rtsp" is one), is not handed on by every format (`tee`), and lets HTTPS go on as HTTP before
// 8.1. So every address a format opens comes through `net_open`, and where one was led to is looked at once more.

// FFmpeg 9 hands the list and the check of certificates on to whatever its formats open.
#define HANDS_ON (LIBAVFORMAT_VERSION_MAJOR >= 63)
// Before 8.0 not every release asks the list for what a DASH manifest names (7.1.0, 6.1.2 and 5.1.6 do not), and its
// version does not tell: a manifest on the disk or in memory would make it connect.
#define DASH_ASKS (LIBAVFORMAT_VERSION_MAJOR >= 62)

#if !defined(__EMSCRIPTEN__)
// Formats that would reach past the list. `avisynth` runs a script, which can open anything.
enum { WITHOUT_DASH = 1, WITHOUT_CONCAT = 2 };

static int is_kept_out(const char *format, int without) {
    return strcmp(format, "avisynth") == 0 || ((without & WITHOUT_DASH) != 0 && strcmp(format, "dash") == 0) ||
           ((without & WITHOUT_CONCAT) != 0 && strcmp(format, "concat") == 0);
}

// Why a local file of that format is not opened, or 0.
static int32_t why_kept_out(const AVInputFormat *f) {
    return !is_kept_out(f->name, DASH_ASKS ? 0 : WITHOUT_DASH) ? 0 : strcmp(f->name, "dash") == 0 ? PION_FFMPEG_E_DASH : PION_FFMPEG_E_SCRIPT;
}

// The formats that a reader may take a file for, as a list for `format_whitelist`, which FFmpeg hands on to the files that
// a file names. The caller frees it.
static char *safe_formats(int without) {
    AVBPrint b;
    av_bprint_init(&b, 0, INT32_MAX);
    void *at = NULL;
    for (const AVInputFormat *f; (f = av_demuxer_iterate(&at)) != NULL;) {
        if (!is_kept_out(f->name, without)) {
            av_bprintf(&b, "%s%s", b.len == 0 ? "" : ",", f->name);
        }
    }
    char *list = NULL;
    if (!av_bprint_is_complete(&b)) {
        av_bprint_finalize(&b, NULL);
        return NULL;
    }
    return av_bprint_finalize(&b, &list) < 0 ? NULL : list;
}

typedef struct scheme {
    const char *name;
    const char *needs;  // the list when the caller gives none; NULL: no address by itself, "" : never on a list
    const char *format; // what a writer sends when the caller does not say
    int tls;
} scheme_t;

// The protocols a program may allow. The others are only here to be named when something asks for them: they reach the
// machine's own files, or wrap another address in ways that nobody asked for.
static const scheme_t SCHEMES[] = {
    {"another", "", NULL, 0},
    {"http", "http,tcp", NULL, 0},
    {"https", "https,tls,tcp", NULL, 1}, // without "http": a redirect must not leave out the encryption
    {"rtmp", "rtmp,tcp", "flv", 0},
    {"rtmps", "rtmps,tls,tcp", "flv", 1},
    {"rtsp", "rtsp,rtp,udp,tcp", "rtsp", 0},
    {"rtsps", "rtsps,rtp,udp,tls,tcp", "rtsp", 1},
    {"srt", "srt", "mpegts", 0},
    {"rist", "rist", "mpegts", 0},
    {"udp", "udp", "mpegts", 0},
    {"rtp", "rtp,udp", "rtp_mpegts", 0},
    {"tcp", "tcp", "mpegts", 0},
    {"tls", "tls,tcp", "mpegts", 1},
    {"ftp", "ftp,tcp", NULL, 0},
    {"icecast", "icecast,http,tcp", NULL, 0},
    {"httpproxy", NULL, NULL, 0},
    {"crypto", NULL, NULL, 0}, // decrypts what comes from an address, which is asked for by the same list
    {"file", NULL, NULL, 0}, // only where the program itself names a file (`settle_protocols`)
    {"pipe", "", NULL, 0},
    {"fd", "", NULL, 0},
    {"unix", "", NULL, 0},
    {"data", "", NULL, 0},
    {"cache", "", NULL, 0},
    {"async", "", NULL, 0},
    {"concat", "", NULL, 0},
    {"concatf", "", NULL, 0},
    {"subfile", "", NULL, 0},
    {"dtls", "", NULL, 0},
    {"srtp", "", NULL, 0},
    {"rtmpt", "", NULL, 0},
    {"rtmpe", "", NULL, 0},
    {"rtmpts", "", NULL, 0},
    {"rtmpte", "", NULL, 0},
    {"gopher", "", NULL, 0},
    {"gophers", "", NULL, 0},
    {"mmsh", "", NULL, 0},
    {"mmst", "", NULL, 0},
    {"sctp", "", NULL, 0},
    {"sftp", "", NULL, 0},
    {"smb", "", NULL, 0},
    {"ipfs", "", NULL, 0},
    {"ipns", "", NULL, 0},
    {"bluray", "", NULL, 0},
};

static uint32_t scheme_named(const char *name, size_t len) {
    for (uint32_t i = 1; i < FF_ARRAY_ELEMS(SCHEMES); i++) {
        if (strlen(SCHEMES[i].name) == len && memcmp(SCHEMES[i].name, name, len) == 0) {
            return i;
        }
    }
    return 0;
}

static int may_be_listed(uint32_t id) { return SCHEMES[id].needs == NULL || SCHEMES[id].needs[0] != 0; }

// The protocol FFmpeg takes for `url`: without one it is a file.
static uint32_t scheme_of(const char *url) {
    size_t n = strspn(url, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-.");
    if (n != 0 && url[n] == ',' && strchr(url + n, ':') != NULL) {
        return scheme_named(url, n); // with options: "subfile,,start,0,end,0,,:x"
    }
    if (url[n] != ':' || n == 0) {
        return scheme_named("file", 4);
    }
#if defined(_WIN32)
    if (n == 1) {
        return scheme_named("file", 4); // a drive
    }
#endif
    uint32_t id = scheme_named(url, strcspn(url, "+:")); // "crypto+https:" is one of "crypto"
    return id;
}

typedef struct cancel {
    volatile uint64_t over;
    int refs; // g_cancel_lock
} cancel_t;

static pion_ffmpeg_lock_t g_cancel_lock = PION_FFMPEG_LOCK_INIT;

static void cancel_drop(cancel_t *c) {
    pion_ffmpeg_lock(&g_cancel_lock);
    int last = c != NULL && --c->refs == 0;
    pion_ffmpeg_unlock(&g_cancel_lock);
    if (last) {
        free(c);
    }
}

// Why TLS is refused.
enum { NO_NAMES = 1, NO_ROOTS, NO_RTSPS };

typedef struct net {
    char *protocols;     // FFmpeg's list
    AVDictionary *tls;   // what is said to every protocol that may need it
    AVDictionary *extra; // the caller's options, until something takes them
    int64_t limit_us;    // 0 = none
    volatile uint64_t until_us; // when the call that runs now has to be over; 0 = never
    volatile uint64_t over;     // `close` was called
    volatile uint64_t status;   // why nothing goes on any more: an index into SCHEMES, or a reason, << 32 | the code
    cancel_t *cancel;    // only while it opens
    int32_t *lost;       // of the reader
    int remote;          // 0: a writer's local file
    int astray;          // why the last seek of an input failed: nothing more comes then, which looks like the end
    char **outputs;      // of `tee`: what an error calls each; NULL = it was given up, as the caller allows
    int n_outputs;
    int failed;          // the number of the output that ended it all, from 1
    volatile uint64_t *stop;  // of a remuxer: not 0 ends the wait, and that is no failure
    volatile uint64_t *state; // its slot
    volatile uint64_t *gone;  // of its outlet: not 0 ends the wait too, which `live_read` then says
} net_t;

static _Thread_local net_t *t_net;    // what this thread's call is about, for `hear_log`
static _Thread_local uint32_t t_told; // what the last such failure in this thread was about, for `strerror`

static void net_free(net_t *n) {
    if (n != NULL) {
        t_net = NULL; // of `net_farewell`
        if (n->cancel != NULL) {
            cancel_drop(n->cancel);
        }
        av_dict_free(&n->tls);
        av_dict_free(&n->extra);
        for (int i = 0; i < n->n_outputs; i++) {
            av_free(n->outputs[i]);
        }
        av_free(n->outputs);
        av_free(n->protocols);
        free(n);
    }
}

// Only the first failure counts: the others follow from it.
static void net_fail(net_t *n, uint32_t about, int32_t code) {
    uint64_t none = 0;
    a_cas64(&n->status, &none, (uint64_t)about << 32 | (uint32_t)code);
    if (n->lost != NULL && *n->lost == 0) {
        *n->lost = (int32_t)(uint32_t)a_load64(&n->status);
    }
}

// FFmpeg asks this at least every 100 ms while it waits, but not while it looks up a name.
static int net_is_over(void *arg) {
    net_t *n = arg;
    if (a_load64(&n->status) != 0) {
        return 1;
    }
    int is_closing = n->state != NULL && (a_load64(n->state) & PION_FFMPEG_ST_CLOSING) != 0;
    if (!is_closing && ((n->stop != NULL && a_load64(n->stop) != 0) || (n->gone != NULL && a_load64(n->gone) != 0))) {
        return 1;
    }
    uint64_t until = a_load64(&n->until_us);
    int32_t code = a_load64(&n->over) != 0 || is_closing                           ? PION_FFMPEG_E_BAD_HANDLE
                   : n->cancel != NULL && a_load64(&n->cancel->over) != 0          ? PION_FFMPEG_E_NET_CANCELLED
                   : until != 0 && (uint64_t)now_us() >= until ? PION_FFMPEG_E_NET_TIMEOUT
                                                                                   : 0;
    if (code != 0) {
        net_fail(n, 0, code);
    }
    return code != 0;
}

static void net_wind(net_t *n) {
    if (n != NULL && n->limit_us != 0) {
        a_store64(&n->until_us, (uint64_t)(now_us() + n->limit_us));
    }
}

// Around every call that may read or write. The second gives the status of the call.
static void net_enter(net_t *n) {
    t_net = n;
    net_wind(n);
}

static int64_t net_leave(net_t *n, int64_t rc) {
    t_net = NULL;
    uint64_t status = n == NULL ? 0 : a_load64(&n->status);
    if (status != 0) {
        t_told = (uint32_t)(status >> 32);
        rc = (int32_t)(uint32_t)status;
    }
    if (rc < 0 && n != NULL && n->failed != 0 && (status == 0 || rc == PION_FFMPEG_E_NET_TIMEOUT) &&
        rc != AVERROR(ENOMEM) && rc != PION_FFMPEG_E_NOMEM) {
        char why[128];
        pion_ffmpeg_strerror((int32_t)rc, why, sizeof(why));
        snprintf(t_output, sizeof(t_output), "output %d of %d (%s) failed: %s", n->failed, n->n_outputs,
                 n->outputs[n->failed - 1], why);
        return PION_FFMPEG_E_OUTPUT;
    }
    return rc;
}

// How many bytes at `url`, behind "://", say whom to ask. A name and a password in front of that go to `*secret`.
static size_t host_in(const char *url, size_t len, size_t *secret) {
    size_t n = 0;
    *secret = 0;
    for (; n < len && strchr("/?#", url[n]) == NULL; n++) {
        *secret = url[n] == '@' ? n + 1 : *secret;
    }
    // A password with a slash in it: better no host than half of that.
    return memchr(url + n, '@', len - n) != NULL ? *secret : n;
}

// What an error calls an address: without the name, the password and the key of a stream. A path is given whole.
static char *name_output(const char *url) {
    enum { MOST = 200 };
    if (scheme_of(url) == scheme_named("file", 4)) {
        size_t n = strlen(url), at = n > MOST ? n - MOST : 0;
        while (at != 0 && ((uint8_t)url[at] & 0xC0) == 0x80) { // within a character
            at++;
        }
        return av_asprintf("%s%s", at != 0 ? "..." : "", url + at);
    }
    size_t to = strcspn(url, ":") + 1, secret = 0;
    if (strncmp(url + to, "//", 2) != 0) {
        return av_asprintf("%.*s...", (int)to, url);
    }
    const char *whom = url + to + 2;
    size_t n = host_in(whom, strlen(whom), &secret);
    if (n - secret > MOST) {
        return av_asprintf("%.*s//...", (int)to, url);
    }
    return av_asprintf("%.*s//%.*s%s", (int)to, url, (int)(n - secret), whom + secret, whom[n] != 0 ? "/..." : "");
}

// What is said at the end (RTSP's TEARDOWN, RTMP's) gets a second, unless the other side has not answered already.
static void net_farewell(net_t *n) {
    if (n != NULL && n->remote) {
        t_net = n;
        a_store64(&n->over, 0);
        int32_t why = (int32_t)(uint32_t)a_load64(&n->status);
        // An output of `tee` that got stuck is closed: that is not the others' fault.
        if (why == PION_FFMPEG_E_BAD_HANDLE || (why == PION_FFMPEG_E_NET_TIMEOUT && n->failed != 0)) {
            a_store64(&n->status, 0);
        }
        a_store64(&n->until_us, (uint64_t)(now_us() + (n->limit_us == 0 ? 1000000 : FFMIN(n->limit_us, 1000000))));
    }
}

// Which of its outputs failed `tee` says only in its log, in the same words since 5.1.
static void hear_tee(net_t *n, const char *format, va_list args) {
    va_list again;
    va_copy(again, args);
    if (strncmp(format, "Slave muxer #%u failed", 22) == 0) {
        unsigned i = va_arg(again, unsigned);
        if (i < (unsigned)n->n_outputs && n->outputs[i] != NULL) {
            if (strstr(format, "continuing") == NULL) {
                n->failed = n->failed != 0 ? n->failed : (int)i + 1;
            } else {
                av_freep(&n->outputs[i]);
                // It was the slow one: the others have their own time.
                if ((int32_t)(uint32_t)a_load64(&n->status) == PION_FFMPEG_E_NET_TIMEOUT) {
                    a_store64(&n->status, 0);
                    net_wind(n);
                }
            }
        }
    } else if (strncmp(format, "All tee outputs failed", 22) == 0) { // the last one that was left
        for (int i = 0; i < n->n_outputs && n->failed == 0; i++) {
            n->failed = n->outputs[i] != NULL ? i + 1 : 0;
        }
    }
    va_end(again);
}

static int may_open(const net_t *n, uint32_t id);
static int knows_protocol(const char *name);

// Where FFmpeg refuses by itself it says why only in its log.
static void hear_refusal(const char *format, va_list args) {
    if (strncmp(format, "Protocol '%s' not on whitelist", 30) == 0) {
        va_list again;
        va_copy(again, args);
        const char *name = va_arg(again, const char *);
        va_end(again);
        net_fail(t_net, scheme_named(name, strlen(name)), PION_FFMPEG_E_NET_NOT_ALLOWED);
    } else if (strncmp(format, "Error when loading first segment '%s'", 37) == 0) {
        // HLS never comes to the list with a protocol that this build has not got.
        va_list again;
        va_copy(again, args);
        uint32_t id = scheme_of(va_arg(again, const char *));
        va_end(again);
        if (id != 0 && !knows_protocol(SCHEMES[id].name)) {
            net_fail(t_net, id, may_open(t_net, id) ? PION_FFMPEG_E_NET_NO_PROTOCOL : PION_FFMPEG_E_NET_NOT_ALLOWED);
        }
    } else if (strncmp(format, "Format not on whitelist", 23) == 0) {
        net_fail(t_net, 0, PION_FFMPEG_E_NET_UNGUARDED);
    } else if (t_net->n_outputs != 0) {
        hear_tee(t_net, format, args);
    }
}

// How far an address goes that starts before `s`. Nobody can tell for sure, since any character may be part of a password
// or a key: until FFmpeg's own words go on, as they do behind a quote, a colon or a comma, and at least behind the last
// `@` of the line. Rather a word too few than half a secret.
static size_t address_in(const char *s) {
    size_t line = strcspn(s, "\r\n"), n = line;
    while (n != 0 && s[n - 1] != '@') {
        n--;
    }
    for (; n < line; n++) {
        if (strchr("'\"`:,;)>]", s[n]) != NULL && (n + 1 == line || s[n + 1] == ' ' || (s[n] != ':' && s[n + 1] == ':'))) {
            break;
        }
    }
    return n;
}

// Without the secrets of the addresses in it.
static void mask_line(const char *line, AVBPrint *b) {
    for (const char *p; (p = strstr(line, "://")) != NULL;) {
        size_t n = address_in(p + 3), secret = 0, host = host_in(p + 3, n, &secret);
        av_bprintf(b, "%.*s", (int)(p + 3 - line), line);
        if (p - line >= 4 && memcmp(p - 4, "file", 4) == 0 && memchr(p + 3, '@', n) == NULL && strstr(p + 3, "://") == NULL) {
            av_bprintf(b, "%.*s", (int)n, p + 3);
        } else {
            av_bprintf(b, "%.*s%s", (int)(host - secret), p + 3 + secret, host < n ? "/..." : "");
        }
        line = p + 3 + n;
    }
    av_bprintf(b, "%s", line);
}

static int may_open(const net_t *n, uint32_t id) {
    return id != 0 && av_match_list(SCHEMES[id].name, n->protocols, ',') > 0;
}

// HTTP may be sent on with each request, also one after a seek. Before FFmpeg 8.1 it goes from HTTPS to HTTP without
// asking the list, so where it ended is looked at. The request has been sent by then.
static int is_astray(net_t *n, AVIOContext *pb) {
    uint8_t *led_to = NULL;
    int rc = av_opt_get(pb, "location", AV_OPT_SEARCH_CHILDREN, &led_to);
    uint32_t id = rc >= 0 && led_to != NULL && led_to[0] != 0 ? scheme_of((const char *)led_to) : 0;
    int astray = rc >= 0 && led_to != NULL && led_to[0] != 0 && !may_open(n, id);
    av_free(led_to);
    if (astray) {
        net_fail(n, id, PION_FFMPEG_E_NET_NOT_ALLOWED);
    }
    return astray;
}

typedef int64_t (*seek_t)(void *opaque, int64_t offset, int whence);
static volatile uint64_t g_seek; // FFmpeg's own, the same for every connection

// A seek asks the server again. Demuxers pass over it when that fails, and what they read next is the end.
static int64_t net_seek(void *opaque, int64_t offset, int whence) {
    int64_t at = ((seek_t)(uintptr_t)a_load64(&g_seek))(opaque, offset, whence);
    if (t_net != NULL && (whence & AVSEEK_SIZE) == 0) {
        // The others are the server's or FFmpeg's answer to a place that is none.
        int broke = at == AVERROR(EIO) || at == AVERROR(ECONNREFUSED) || at == AVERROR(ECONNRESET) || at == AVERROR(EPIPE) ||
                    at == AVERROR(ETIMEDOUT) || at == AVERROR(ENETUNREACH) || at == AVERROR(EHOSTUNREACH);
        t_net->astray = broke ? (int)at : at < 0 ? t_net->astray : 0;
    }
    return at;
}

// `io_open` of every context, and of those that a format makes for itself: they take over the interrupt callback.
static int net_open(AVFormatContext *s, AVIOContext **pb, const char *url, int flags, AVDictionary **options) {
    net_t *n = s->interrupt_callback.opaque;
    uint32_t id = scheme_of(url);
    if (!may_open(n, id)) {
        net_fail(n, id, PION_FFMPEG_E_NET_NOT_ALLOWED);
        return AVERROR(EPERM);
    }
    AVDictionary *none = NULL, **opts = options != NULL ? options : &none;
    int rc = av_dict_set(opts, "protocol_whitelist", n->protocols, 0);
    if (rc >= 0) {
        rc = av_dict_copy(opts, n->tls, 0);
    }
    if (rc >= 0) {
        rc = avio_open2(pb, url, flags, &s->interrupt_callback, opts);
    }
    for (const AVDictionaryEntry *e = NULL; (e = av_dict_get(n->tls, "", e, AV_DICT_IGNORE_SUFFIX)) != NULL;) {
        av_dict_set(opts, e->key, NULL, 0); // no protocol that it would be for
    }
    av_dict_set(opts, "protocol_whitelist", NULL, 0);
    av_dict_free(&none);
    if (rc >= 0 && n->remote && is_astray(n, *pb)) {
        avio_closep(pb);
        rc = AVERROR(EPERM);
    }
    if (rc >= 0 && n->remote && (flags & AVIO_FLAG_WRITE) == 0 && (*pb)->seek != NULL) {
        a_store64(&g_seek, (uint64_t)(uintptr_t)(*pb)->seek);
        (*pb)->seek = net_seek;
    }
    return rc;
}

static int32_t net_attach(net_t *n, AVFormatContext *fmt) {
    fmt->interrupt_callback = (AVIOInterruptCB){net_is_over, n};
    fmt->io_open = net_open;
    av_freep(&fmt->protocol_whitelist);
    fmt->protocol_whitelist = av_strdup(n->protocols);
    return fmt->protocol_whitelist == NULL ? PION_FFMPEG_E_NOMEM : 0;
}

// For the files of a writer: what it opens beside the one it was given (`tee`, HLS) has to be a file too.
static net_t *net_local(void) {
    net_t *n = calloc(1, sizeof(*n));
    if (n != NULL && (n->protocols = av_strdup("file,crypto")) == NULL) {
        free(n);
        n = NULL;
    }
    return n;
}

static int may_use(const net_t *n, const char *name) { return av_match_list(name, n->protocols, ',') > 0; }

// `dash` and `concat` open what they name with contexts of their own. Before FFmpeg 9 those are not told to check
// certificates, and nobody sees where HTTPS is led to.
static int left_out(const net_t *n) {
    if (n == NULL) {
        return DASH_ASKS ? 0 : WITHOUT_DASH;
    }
    const AVDictionaryEntry *verify = av_dict_get(n->tls, "tls_verify", NULL, 0);
    if (HANDS_ON || (verify != NULL && (strcmp(verify->value, "0") != 0 || !may_use(n, "http")))) {
        return HANDS_ON ? 0 : WITHOUT_DASH | WITHOUT_CONCAT;
    }
    // Where nobody may ask the list, all that `dash` can open has to be on it.
    int all = may_use(n, "file") && may_use(n, "http") && may_use(n, "https") && may_use(n, "tls") && may_use(n, "tcp");
    return DASH_ASKS || all ? 0 : WITHOUT_DASH;
}

static int has_transport(const char *name, int writes) {
    void *at = NULL;
    for (const char *p; (p = avio_enum_protocols(&at, writes)) != NULL;) {
        if (strcmp(p, name) == 0) {
            return 1;
        }
    }
    return 0;
}

// RTSP is a format to FFmpeg. RTMP is a protocol, but what passes over it is always FLV.
// A small build may have the protocol alone, or only one way to use it.
static int speaks(const char *name, int writes) {
    if ((strcmp(name, "rtsps") == 0 || strcmp(name, "rtmps") == 0) && !has_transport("tls", writes)) {
        return 0;
    }
    if (strcmp(name, "rtsp") == 0 || strcmp(name, "rtsps") == 0) {
        return writes ? av_guess_format("rtsp", NULL, NULL) != NULL : av_find_input_format("rtsp") != NULL;
    }
    if (strcmp(name, "rtmp") == 0 || strcmp(name, "rtmps") == 0) {
        if (writes ? av_guess_format("flv", NULL, NULL) == NULL : av_find_input_format("flv") == NULL) {
            return 0;
        }
    }
    return has_transport(name, writes);
}

static int knows_protocol(const char *name) { return speaks(name, 0) || speaks(name, 1); }

int32_t pion_ffmpeg_has_protocol(const char *name, int64_t len) {
    if (!is_text(name, len)) {
        return 0;
    }
    uint32_t id = scheme_named(name, (size_t)len);
    return id != 0 && may_be_listed(id) && wrong_library() < 0 && knows_protocol(name);
}

// The outputs that `url` names for the format `tee`, as FFmpeg reads them (`tee.c`, `tee_common.c`).
// 1: `*one` is the next one, `*file` its address (both to be freed) and `*opts` its options. 0: that was all.
static int32_t next_address(const char **at, char **one, char **file, AVDictionary **opts) {
    if (**at == 0) {
        return 0;
    }
    *one = av_get_token(at, "|");
    if (*one == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    *at += strspn(*at, "|");
    const char *p = *one;
    while (*p == '[' || (p != *one && *p == ':')) {
        char *key = NULL, *value = NULL;
        if (*++p == ']') {
            break;
        }
        int rc = av_opt_get_key_value(&p, "=", ":]", 0, &key, &value);
        if (rc >= 0) {
            rc = av_dict_set(opts, key, value, AV_DICT_DONT_STRDUP_KEY | AV_DICT_DONT_STRDUP_VAL);
        }
        if (rc < 0) {
            return rc == AVERROR(ENOMEM) ? PION_FFMPEG_E_NOMEM : PION_FFMPEG_E_BAD_ARG;
        }
    }
    *file = av_strdup(p + (*p == ']'));
    return *file == NULL ? PION_FFMPEG_E_NOMEM : 1;
}

// Formats that make outputs of their own, all through `io_open`. The others open them past it.
static int opens_by_asking(const AVOutputFormat *of) {
    static const char *const names[] = {"hls", "segment", "stream_segment,ssegment", "image2", "dash", "null"};
    if ((of->flags & AVFMT_NOFILE) == 0) {
        return 1;
    }
    for (size_t i = 0; i < FF_ARRAY_ELEMS(names); i++) {
        if (strcmp(of->name, names[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

// A writer's local file may be one of these too, which ask the list themselves where they do not go through `io_open`.
// Nothing else that opens outputs past it, `fifo` above all: it would start `tee` or RTSP without anybody looking.
static int stays_local(const AVOutputFormat *of) {
    static const char *const names[] = {"smoothstreaming", "hds", "webm_chunk"};
    for (size_t i = 0; i < FF_ARRAY_ELEMS(names); i++) {
        if (strcmp(of->name, names[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

// What else `dash` does past `io_open`: a single file, and TLS before FFmpeg 9.
static int32_t check_dash(const net_t *n, const AVOutputFormat *of, int single) {
    if (!n->remote || strcmp(of->name, "dash") != 0) {
        return 0;
    }
    return single ? PION_FFMPEG_E_BAD_ARG : !HANDS_ON && av_dict_count(n->tls) != 0 ? PION_FFMPEG_E_NET_UNGUARDED : 0;
}

// Options that tee or segment will read for itself later. Require a literal 0 there, since FFmpeg can evaluate an
// expression differently each time it opens an output.
static int asks_preload(const AVDictionary *opts) {
    const AVDictionaryEntry *e = av_dict_get(opts, "audio_preload", NULL, 0);
    return e != NULL && strcmp(e->value, "0") != 0;
}

// segment may write the packets as they come or interleave them again (reset_timestamps, for one), so look at
// audio_preload both here and on the pieces. For an output of tee, only its options are known yet.
static int32_t check_pieces(const AVFormatContext *fmt, const AVOutputFormat *of, const char *path, const AVDictionary *opts) {
    int ahead = fmt->audio_preload != 0 || asks_preload(opts);
    if (!is_segment(of)) {
        return check_preload(of, ahead);
    }
    AVDictionary *each = NULL;
    uint8_t *name = NULL;
    const char *format = NULL;
    int rc = 0;
    if (fmt->oformat == of) {
        rc = av_opt_get(fmt->priv_data, "segment_format", AV_OPT_ALLOW_NULL, &name);
        format = (const char *)name;
        rc = rc < 0 ? rc : av_opt_get_dict_val(fmt->priv_data, "segment_format_options", 0, &each);
    } else {
        const AVDictionaryEntry *f = av_dict_get(opts, "segment_format", NULL, 0);
        const AVDictionaryEntry *inner = av_dict_get(opts, "segment_format_options", NULL, 0);
        format = f != NULL ? f->value : NULL;
        rc = inner != NULL ? av_dict_parse_string(&each, inner->value, "=", ":", 0) : 0;
    }
    int32_t st = rc < 0 ? status_of(rc) : check_preload(av_guess_format(format, path, NULL), ahead || asks_preload(each));
    av_dict_free(&each);
    av_free(name);
    return st;
}

// `tee` hands neither list on, so each output it names is looked at before it opens any. Before 8.1 it forgets that
// one that fails is a failure unless told otherwise, and goes on without it: `*told` is `url` with that said.
static int32_t check_outputs(net_t *n, const AVFormatContext *fmt, const char *url, char **told) {
    AVBPrint all;
    av_bprint_init(&all, 0, AV_BPRINT_SIZE_UNLIMITED);
    int32_t st = 1;
    while (st == 1) {
        char *one = NULL, *file = NULL;
        AVDictionary *opts = NULL;
        st = next_address(&url, &one, &file, &opts);
        if (st == 1) {
            const AVDictionaryEntry *e = av_dict_get(opts, "f", NULL, 0);
            const AVDictionaryEntry *single = av_dict_get(opts, "single_file", NULL, 0);
            const AVOutputFormat *of = av_guess_format(e == NULL ? NULL : e->value, file, NULL);
            uint32_t id = scheme_of(file);
            if (!may_open(n, id)) {
                net_fail(n, id, PION_FFMPEG_E_NET_NOT_ALLOWED);
                st = PION_FFMPEG_E_NET_NOT_ALLOWED;
            } else if (!speaks(SCHEMES[id].name, 1)) {
                net_fail(n, id, PION_FFMPEG_E_NET_NO_PROTOCOL);
                st = PION_FFMPEG_E_NET_NO_PROTOCOL;
            } else if ((of != NULL && !opens_by_asking(of)) || av_dict_get(opts, "use_fifo", NULL, 0) != NULL ||
                       av_dict_get(opts, "fifo_options", NULL, 0) != NULL) {
                st = PION_FFMPEG_E_BAD_ARG;
            } else if (of != NULL) {
                int32_t why = check_dash(n, of, single != NULL && strcmp(single->value, "0") != 0);
                why = why == 0 ? check_pieces(fmt, of, file, opts) : why;
                st = why == 0 ? st : why;
            }
        }
        if (st == 1) {
            int says = av_dict_get(opts, "onfail", NULL, 0) != NULL, has = one[0] == '[';
            av_bprintf(&all, "%s%s", all.len == 0 ? "" : "|", says ? "" : has ? "[onfail=abort:" : "[onfail=abort]");
            av_bprint_escape(&all, one + (!says && has), "|", AV_ESCAPE_MODE_BACKSLASH, 0);
            char *name = name_output(file);
            if (name == NULL || av_dynarray_add_nofree(&n->outputs, &n->n_outputs, name) < 0) {
                av_free(name);
                st = PION_FFMPEG_E_NOMEM;
            }
        }
        av_dict_free(&opts);
        av_free(file);
        av_free(one);
    }
    int whole = av_bprint_is_complete(&all);
    int rc = av_bprint_finalize(&all, st == 0 && whole ? told : NULL);
    return st == 0 && (!whole || rc < 0) ? PION_FFMPEG_E_NOMEM : st;
}

// Adds what `id` needs to the list. A file, or what only wraps another address, has to be allowed by name.
static int32_t add_needs(AVBPrint *b, uint32_t id) {
    if (!may_be_listed(id)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (SCHEMES[id].needs == NULL) {
        t_told = id;
        return PION_FFMPEG_E_NET_NOT_ALLOWED;
    }
    av_bprintf(b, "%s%s", b->len == 0 ? "" : ",", SCHEMES[id].needs);
    return 0;
}

// Whether the linked FFmpeg can tell a server's certificate from anybody's: 0, or why not.
static int unverified(const char *protocols, int has_roots) {
    const char *built = avformat_configuration();
    int old = LIBAVFORMAT_VERSION_MAJOR < 62; // before 8.0
    if (old && av_match_list("rtsps", protocols, ',') > 0) {
        return NO_RTSPS; // it cannot be told to check anything
    }
    if (old && strstr(built, "--enable-openssl") != NULL) {
        return NO_NAMES; // any certificate would do that anybody got from an authority, for whatever name
    }
    return strstr(built, "--enable-mbedtls") != NULL && !has_roots ? NO_ROOTS : 0;
}

// Takes the options that are for TLS out of the caller's, and settles that certificates are checked.
static int32_t settle_tls(net_t *n) {
    static const char *const names[] = {"tls_verify", "ca_file", "cafile", "cert_file", "key_file", "verifyhost"};
    int tls = 0;
    for (uint32_t i = 1; i < FF_ARRAY_ELEMS(SCHEMES); i++) {
        tls |= SCHEMES[i].tls && may_open(n, i);
    }
    if (!tls) {
        return 0; // such an option is then one too many
    }
    int rc = av_dict_set(&n->tls, "tls_verify", "1", 0);
    for (size_t i = 0; i < FF_ARRAY_ELEMS(names) && rc >= 0; i++) {
        const AVDictionaryEntry *e = av_dict_get(n->extra, names[i], NULL, AV_DICT_MATCH_CASE);
        if (e != NULL) {
            if (i == 0 && strcmp(e->value, "0") != 0 && strcmp(e->value, "1") != 0) {
                return PION_FFMPEG_E_BAD_ARG;
            }
            rc = av_dict_set(&n->tls, names[i], e->value, 0);
            av_dict_set(&n->extra, names[i], NULL, 0);
        }
    }
    if (rc < 0) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (strcmp(av_dict_get(n->tls, "tls_verify", NULL, 0)->value, "0") != 0) {
        int why = unverified(n->protocols, av_dict_get(n->tls, "ca", NULL, AV_DICT_IGNORE_SUFFIX) != NULL);
        if (why != 0) {
            t_told = (uint32_t)why;
            return PION_FFMPEG_E_NET_UNVERIFIED;
        }
    }
    return 0;
}

// `protocols` has commas between the names; empty: what the address needs. Touches no network.
static int32_t settle_protocols(net_t *n, const char *url, const char *protocols, const char *output) {
    int tee = output != NULL && strcmp(output, "tee") == 0;
    uint32_t address = tee ? 0 : scheme_of(url);
    AVBPrint b;
    av_bprint_init(&b, 0, INT32_MAX);
    int32_t st = 0;
    if (protocols[0] == 0 && !tee) {
        st = add_needs(&b, address);
    }
    for (int32_t more = 1; protocols[0] == 0 && tee && more == 1 && st == 0;) {
        char *one = NULL, *file = NULL;
        AVDictionary *opts = NULL;
        more = next_address(&url, &one, &file, &opts);
        st = more < 0 ? more : more == 1 ? add_needs(&b, scheme_of(file)) : 0;
        av_dict_free(&opts);
        av_free(one);
        av_free(file);
    }
    av_bprintf(&b, "%s", protocols);
    int whole = av_bprint_is_complete(&b);
    if (av_bprint_finalize(&b, &n->protocols) < 0 || !whole) {
        return PION_FFMPEG_E_NOMEM;
    }
    for (const char *p = n->protocols; st == 0; p++) {
        size_t len = strcspn(p, ",");
        uint32_t id = scheme_named(p, len);
        // Files are for what the program itself names, or a server could have them read.
        const char *name = SCHEMES[id].name;
        int stray = strcmp(name, "file") == 0 && !tee && address != id;
        if (id == 0 || !may_be_listed(id) || stray) {
            st = PION_FFMPEG_E_BAD_ARG;
        } else if (!(id == address ? speaks(name, output != NULL) : knows_protocol(name))) {
            // A list may also name a protocol that is never used. For tee, check each actual address in check_outputs.
            t_told = id;
            st = PION_FFMPEG_E_NET_NO_PROTOCOL;
        }
        p += len;
        if (*p == 0) {
            break;
        }
    }
    if (st == 0 && !tee && !may_open(n, address)) {
        t_told = address;
        st = PION_FFMPEG_E_NET_NOT_ALLOWED;
    }
    return st;
}

// The failure is the last one of this thread.
static void describe_refusal(int32_t code, char *buf, size_t cap) {
    static const char *const why[] = {
        "certificates cannot be checked here",
        "this FFmpeg (before 8.0, with OpenSSL) does not check whom a certificate is for: take 8.0 or later or one with "
        "GnuTLS, or say tls_verify=0 for a server that you trust all the same",
        "this FFmpeg (with mbedTLS) knows no authorities: name a file of them with ca_file",
        "FFmpeg before 8.0 checks no certificate for rtsps: take a later one, or say tls_verify=0 for a server that you "
        "trust all the same",
    };
    const char *name = SCHEMES[t_told < FF_ARRAY_ELEMS(SCHEMES) ? t_told : 0].name;
    if (code == PION_FFMPEG_E_NET_UNVERIFIED) {
        av_strlcpy(buf, why[t_told < FF_ARRAY_ELEMS(why) ? t_told : 0], cap);
    } else if (code == PION_FFMPEG_E_NET_UNGUARDED) {
        av_strlcpy(buf,
                   "this FFmpeg does not hold what this kind of playlist names to the list of protocols, nor to checking "
                   "certificates: for a manifest that you trust allow \"file\", \"http\", \"https\", \"tls\" and \"tcp\" with "
                   "tls_verify=0, or play it with ffmpeg_stream",
                   cap);
    } else if (code == PION_FFMPEG_E_NET_NO_PROTOCOL) {
        const char *need = "";
        if (strcmp(name, "rtmp") == 0 || strcmp(name, "rtmps") == 0) {
            need = strcmp(name, "rtmp") == 0 ? " (RTMP needs FLV)" : " (RTMPS needs FLV and TLS)";
        } else if (strcmp(name, "rtsps") == 0) {
            need = " (RTSPS needs RTSP and TLS)";
        }
        snprintf(buf, cap, "this FFmpeg build has no protocol \"%s\" for this request%s%s", name, need, PION_FFMPEG_ELSEWHERE);
    } else {
        int has = t_told == 0 || knows_protocol(name);
        snprintf(buf, cap, "the protocol \"%s\" is not on the list of those allowed%s%s", name,
                 has ? "" : ", and this FFmpeg build has not got it", has ? "" : PION_FFMPEG_ELSEWHERE);
    }
}

// `text` holds two strings: the protocols and the options. `output` names the format (possibly ""), NULL for input.
static int32_t net_new(const char *url, int64_t url_len, const char *text, int64_t text_len, int32_t timeout_ms,
                       int64_t cancel, const char *output, net_t **out) {
    if (!is_text(url, url_len) || url_len == 0 || text == NULL || text_len < 2 || text[text_len - 1] != 0 ||
        timeout_ms < 0 || cancel < 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    const char *options = text + strlen(text) + 1;
    if (options + strlen(options) + 1 != text + text_len) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    net_t *n = *out = calloc(1, sizeof(*n));
    if (n == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    n->remote = 1;
    n->limit_us = (int64_t)timeout_ms * 1000;
    if (cancel != 0) {
        pion_ffmpeg_slot_t *s = pin(cancel, PION_FFMPEG_SLOT_CANCEL);
        if (s == NULL) {
            return PION_FFMPEG_E_BAD_HANDLE;
        }
        pion_ffmpeg_lock(&g_cancel_lock);
        n->cancel = s->obj;
        n->cancel->refs++;
        pion_ffmpeg_unlock(&g_cancel_lock);
        unpin(s);
    }
    int32_t st = parse_options(options, &n->extra);
    for (const AVDictionaryEntry *e = NULL; st == 0 && (e = av_dict_get(n->extra, "", e, AV_DICT_IGNORE_SUFFIX)) != NULL;) {
        if (strstr(e->key, "_whitelist") != NULL || strstr(e->key, "_blacklist") != NULL) {
            st = PION_FFMPEG_E_BAD_ARG; // the list is given in one place
        }
    }
    st = st == 0 ? settle_protocols(n, url, text, output) : st;
    st = st == 0 ? settle_tls(n) : st;
    if (st == 0) {
        listen_to_log(0);
    }
    return st;
}

int64_t pion_ffmpeg_cancel_new(void) {
    cancel_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    c->refs = 1;
    int64_t h = publish(c, PION_FFMPEG_SLOT_CANCEL);
    if (h <= 0) {
        free(c);
    }
    return h;
}

int32_t pion_ffmpeg_cancel(int64_t h) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_CANCEL);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    a_store64(&((cancel_t *)s->obj)->over, 1);
    unpin(s);
    return 0;
}

// What is being opened with it goes on.
int32_t pion_ffmpeg_cancel_close(int64_t h) {
    int32_t rc = 0;
    cancel_t *c = unpublish(h, PION_FFMPEG_SLOT_CANCEL, &rc);
    if (c != NULL) {
        cancel_drop(c);
    }
    return rc;
}
#endif

#if !defined(__EMSCRIPTEN__)
#include "pion_ffmpeg_device.h"
#endif

#if defined(__EMSCRIPTEN__)
#define NET_ENTER(x) (void)(x)
#define NET_LEAVE(x, rc) (rc)
#define NET_LOOK(r) (void)(r)
#define NET_WIND(x) (void)(x)
#else
#define NET_ENTER(x) net_enter((x)->net)
#define NET_LEAVE(x, rc) net_leave((x)->net, rc)
#define NET_LOOK(r) (void)((r)->net != NULL && (r)->fmt->pb != NULL && is_astray((r)->net, (r)->fmt->pb))
#define NET_WIND(x) net_wind((x)->net)
#endif

// The most that a reader keeps of a film a device decodes: more than a minute at 8 Mbit/s.
#define KEPT_BYTES (INT64_C(64) << 20)

typedef struct kept {
    AVPacket *pkt; // NULL once the software decoder has it
    int shown;     // how many pictures of this packet the device has shown
} kept_t;

// While a device decodes: the video packets from the last keyframe that it has shown, for falling back to software.
// Shared between `reader_t` and `tc_stream_t` so both handle replay, 1-based numbering, and FFmpeg 5.1 opaque identically.
typedef struct hw_keep {
    kept_t *at;
    int n, cap;
    int64_t bytes;
    int gap;       // there were too many: a picture still to come may lack its packets
    int catching;  // the software decoder gets `at` from `next` on, before anything new
    int next;
    int64_t sent;  // the number of the last video packet: they count from 1
    int64_t first; // that of `at[0]`; the others follow without a gap
} hw_keep_t;

#define COPY_HELD_EACH 1024 // counted for each packet besides its data
#define DECODES_MOST   2048 // more packets no decoder has at a time: one for each thread, of 1024, and those not shown yet

typedef struct packets { // that wait
    AVPacket **at;
    int n, cap;
    int64_t bytes;
} packets_t;

// Puts `pkt` behind the others, who have it from then on. 0, or no memory.
static int put_last(packets_t *q, AVPacket *pkt) {
    if (q->n == q->cap) {
        int cap = q->cap == 0 ? 16 : q->cap * 2;
        AVPacket **at = realloc(q->at, (size_t)cap * sizeof(*at));
        if (at == NULL) {
            return AVERROR(ENOMEM);
        }
        q->at = at;
        q->cap = cap;
    }
    AVPacket *own = av_packet_alloc();
    if (own == NULL) {
        return AVERROR(ENOMEM);
    }
    av_packet_move_ref(own, pkt);
    q->at[q->n++] = own;
    return 0;
}

// The same behind those that wait from `*next` on: room for more is where the taken ones were.
static int put_behind(packets_t *q, int *next, AVPacket *pkt) {
    if (q->n == q->cap && *next > q->n / 2) {
        q->n -= *next;
        memmove(q->at, q->at + *next, (size_t)q->n * sizeof(*q->at));
        *next = 0;
    }
    return put_last(q, pkt);
}

// Takes the one at `*next` into `pkt`. 0 = none waits.
static int take_first(packets_t *q, int *next, AVPacket *pkt) {
    if (*next == q->n) {
        return 0;
    }
    av_packet_move_ref(pkt, q->at[*next]);
    av_packet_free(&q->at[(*next)++]);
    if (*next == q->n) {
        *next = q->n = 0;
    }
    return 1;
}

typedef struct input input_t; // pion_ffmpeg_input.h
struct reader;
struct bitmaps;
static void bitmaps_free(struct bitmaps *b);
static int32_t seek_bitmaps(struct reader *r, const struct pion_ffmpeg_slot *slot, int64_t pos_us);

typedef struct reader {
    AVFormatContext *fmt;
    AVIOContext *io; // from memory, a feed or parts only
    feed_t *feed;    // instead of `mem`; immutable while published
    struct parts *parts; // likewise
    int32_t lost;    // why the feed or the connection gave no more when something was needed: later calls say it again
    struct net *net; // a connection of FFmpeg's own; NULL = none
    struct capture *capture; // devices in place of a demuxer: `fmt` then only says what they give
    const uint8_t *mem;
    int64_t mem_len;
    int64_t mem_pos;
    void (*let_go)(void *); // called with `keeper` once the reader is over; NULL: `mem` is somebody's who outlives it
    void *keeper;
    input_t *input;       // what the caller says of the input, or NULL
    enum AVCodecID *orig_codecs; // original container codec_id per stream when `input->decoders` overrode it
    unsigned n_orig_codecs;
    int64_t unit;         // bytes of each picture (or sample of all channels) when the input has nothing else; 0: it has
    int64_t cut;          // how many are left behind the last whole one
    int units;            // there was a whole one
    int half;             // a packet that is cut short was left out (pion_ffmpeg_cut.h); `half_us` is its time
    int64_t half_us;
    int half_of; // and its stream
    int lacks;            // the index was seen to know of packets behind the end: no need to look again before a seek
    struct place {        // of a packet in the input, for the first 64 streams each
        int64_t pos, size;
    } given[64], last[64]; // the last whole one that came, and the last whole one that is there (`is_all_given`)
    int64_t last_size;    // how long the input was when `last` was looked up; 0: not yet
    int64_t reach;        // an MP4 that cannot be gone back in: what lies before this went by before its index was known
    uint64_t unread;      // a bit for each of the first 64 streams whose packets a copy passes over
    uint64_t cued;        // the same of those that the index of a Matroska file has, once `load_index` asked for it
    uint8_t head[256];    // the first bytes, as far as they were seen
    int n_head;
    // What `go_to` saw behind the place it went to, `find_key` found or `look_ahead` read: `read_on` gives that first, so that
    // nobody reads it twice.
    packets_t seen;
    int seen_next;
    int seen_err;
    int32_t seen_lost;
    int ahead;   // so many pictures among them `film_on` knows already
#if !defined(__EMSCRIPTEN__)
    int no_wait; // 1 while `reader_next_sound(..., wait=0)` reads: `fix_vob_ac3` must not block on `feed`/`parts`
#else
    int fast_video_probe; // 1 when caller already probed video metadata and wants `skip_frame=all` on MPEG-TS
    int fast_video_used;  // 1 when `mpegts_find_stream_info` actually skipped video decoding on this open
    int io_buf_size;      // > 0 sets `file:` protocol `pkt_size` (AVIO read buffer) for sequential copy jobs
#endif
    // Where it went back for the sound the pictures of the stream `key_of` are left out until the keyframe that it chose:
    int passes;
    int key_of;
    int64_t key_ts, key_pos;
    // FFmpeg seeks by one stream: how far ahead of that this file has its other sounds (`learn_ahead`), and so whether some may
    // have gone by where none comes:
    int goes_by;      // that stream, the pictures or else a sound; -1 = there is none, NOT_ASKED
    int alone;        // the pictures are looked for by themselves, no farther than the other streams show that there are none; 2 = these
                      // show nothing of the kind, so to the end of the file, and from its beginning
    int far_back;     // sound is looked for as far back as it lies, not only `LOOK_FAR_US`
    int64_t base_us;  // its last packet since the last jump is of this time, ...
    int64_t sound_us; // ... and the last of the others of this one; UNKNOWN = none came
    int64_t lead_us;  // so long before a packet of its time in `goes_by` some came since then, at most; UNKNOWN = none came before one
    int64_t ahead_us; // the same of all that was read since the file was opened
    // Of each of the first 64 streams: heard from here on none came, nor was there any farther back. INT64_MAX = nowhere,
    // INT64_MIN = it is announced and has no packet (`is_empty`):
    int64_t vain_us[64];
    int64_t soon_us;     // the same of one that begins only so much later than it is heard from, or later still
    uint8_t vains[64];   // so often each was looked for in vain
    AVPacket *pkt;
    AVPacket *edit_pkt; // video keyframe held while draining the decoder across a MOV edit-list jump
    AVFrame *frame;
    AVFrame *fetched; // a picture out of a device's memory; NULL = decoded in software only
    int from_corner;  // it begins at the corner of the coded picture, whatever the stream cuts off there
    int unfit;        // and so it is not for what comes now (`begins_inside`)
    int by_device;    // the last picture was decoded by one
    // Pictures that stay in its memory (pion_ffmpeg_surface.h):
    int surfaces;      // so many at once; 0 = none
    AVBufferRef *held; // one reference is the reader's, and one is of each of them, since they may outlive it
    int waits;         // there was no room for the one in `frame`
    // While a device decodes: the video packets from the last keyframe that it has shown, for `leave_device`.
    hw_keep_t keep;
    decoder_t video;
    decoder_t audio[PION_FFMPEG_MAX_TRACKS]; // the first is -1 when no sound is decoded
    int n_audio;
    struct inspect *inspecting; // only during the first seek of a FrameReader: it has its own decoders
    int eof;          // the demuxer ended and the decoders were told
    int64_t start_us; // the container's start time: 0 in the caller's time
    int64_t skip_us;  // after a seek, frames that end by then are dropped; UNKNOWN = none
    int64_t video_skip_us; // video frames ending by then skip fetch/convert; UNKNOWN = none
    int64_t video_skipped; // count of video frames skipped via video_skip_us since last take
    int64_t jumped_us; // min_pts_us of the last successful seek_keyframe_after; UNKNOWN = none
    int64_t n_opened;    // the packets of all streams that the index had when the file was opened (`count_indexed`)
    int in_order;        // the index has the whole film in order (`is_in_order`), ...
    int n_indexed;       // ... as long as it has so many entries
    int64_t last_key_us; // then its last keyframe is shown at this time; UNKNOWN = nobody read on from that one to the end yet
    enum { WENT_NOWHERE, WENT_BACK, WENT_ELSEWHERE } went; // the last seek: nothing was passed over but by the third
    int seek_fresh; // awaiting the first video keyframe after a seek/flush
    int seek_dropped; // video packets dropped while waiting for the first keyframe after a seek
    int vt_dirty; // at least one video packet has been sent since the decoder was opened/reopened
    int64_t seek_key_pts; // pts of that keyframe when open-GOP; leading packets with pts < seek_key_pts are dropped
    int video_draining; // 1 while draining `video.ctx` before flushing for `edit_pkt`
    int avi_next; // index of the next picture during a straight read
    int64_t avi_first; // position of the picture FFmpeg dated at zero on opening
    int64_t avi_gap[64]; // of each of the first 64 streams: empty picture chunks counted a second time after a seek
    int avi_jumped; // what FFmpeg gives only once may be behind the reader, which did not see it
    struct avi_colours *avi_colours[64]; // of each of the first 64 streams, for `avi_colour`; NULL = it asked for none yet
    struct avi_order *avi; // packets that wait until it is known when their pictures are shown (pion_ffmpeg_avi.h); NULL = none ever did
    int avi_from_key; // 1 once `find_start` ran: record raised AVI reorder delay at its leading keyframe (`l->since`)
    int mov_rewind; // 0: usual seek, -1: note the first packet, >0: its stream index plus one
    int video_multi_edit; // 1 = MOV/MP4 video track has >=2 non-empty `elst` entries, 0 = single-piece, -1 = unknown
    int64_t video_pkt_dts; // dts of the last video packet sent to `video.ctx`; AV_NOPTS_VALUE = none
    int64_t video_pkt_pos; // byte pos of the last video packet sent to `video.ctx`; -1 = none
    int video_pkt_kd; // 1 when the last video packet sent to `video.ctx` was a discarded keyframe (`KD`)
#if defined(PION_FFMPEG_TESTING)
    int video_edit_flushes; // count of `is_video_edit_jump` drain+flushes triggered on this reader
#endif
    enum AVDiscard video_discard; // active video decoder skip_frame mode
    AVFrame *last_skipped; // most recently skipped video frame, emitted at EOF so playback ends on the final frame
    int has_last_skipped;
    int64_t last_skipped_pts;
    int64_t last_skipped_dur;

    // Packets of pictures that `reader_next_sound` came by: `reader_next` takes these before it reads on.
    packets_t aside;
    int aside_next;  // the first that is still there
    int ended;       // and behind them the input has no more
    int64_t largest; // bytes of the largest of their packets so far
    int hushes;      // the caller asks for the sound alone, and so for silence where there is none
    // The film on one line, whatever clock each of the recordings has that were joined into it: from the first picture since the
    // last seek, which is place 0, by when the pictures are decoded.
    struct {
        int64_t at_us;   // the place of the first picture of a recording, ...
        int64_t by_us;   // ... when that is shown by its own clock, ...
        int64_t pos;     // ... where it lies in an MPEG-TS or MPEG-PS; -1 = in another file, ...
        int64_t end_pos; // ... and the furthest picture of this recording so far
    } joined[16];
    int n_joined;
    int64_t n_left;  // so many were there before these
    int64_t film_us; // the last picture that was read, by its own clock, ...
    int64_t gone_us; // ... its place, ...
    int64_t last_us; // ... and how long it stays
    int64_t recording; // of what was given last, counted from the last seek (`pion_ffmpeg_reader_recording`)
    int32_t recordings[DECODES_MOST]; // of the packets that the decoder of the pictures has, by their numbers in `keep`

    int may_stay; // the caller of this call takes a surface too
    int in_steps; // and hears of each picture before `skip_us`
    AVFrame *passed; // the last of those, as it was decoded, until the next picture is given; empty: none
    int64_t passed_pts, passed_dur;
    int want_w, want_h, want_rate, want_channels, want_float, threads, upright, to_sdr, hardware, deep;
    int by_command; // opens an MPEG-TS as the `ffmpeg` command does, which looks for the streams of every programme
    int uncut; // the decoders leave the edge that the codec wants cut off to the caller

    struct SwsContext *sws;
    apart_t apart; // before `sws`
    AVBufferPool *blocks; // memory for what `sws` makes (`scale_picture`)
    size_t block;         // the size of each
    rgba_t *rgba; // in its place, for all that `rgba_can`; one of the two is NULL
    int64_t rgba_made; // counts the changes of `rgba` and `sws`: one lent to a `late_t` comes back only if there was none
    int sws_src_w, sws_src_h, sws_w, sws_h, sws_full;
    enum AVPixelFormat sws_format, sws_out;
    enum AVColorSpace sws_matrix;
    turn_t turn; // of the pictures that come out of `sws`
    tone_t *tone; // for HDR as SDR, once there is some
    int lit;      // the cells below are filled: by the container, then by each picture that says something itself
    int64_t light[PION_FFMPEG_LIGHT_CELLS];
    struct bitmaps *bitmaps; // it reads subtitles that are pictures, and nothing else
} reader_t;

// pion_ffmpeg_bsf.h
static int begins_inside(const AVCodecParameters *par, const AVPacket *pkt);
static int waits_by_header(const AVCodecParameters *par);
// pion_ffmpeg_cut.h
static void cut_learn(reader_t *r, int64_t at, const uint8_t *p, int n);
static int read_any(reader_t *r, AVPacket *pkt);
static int read_whole(reader_t *r, AVPacket *pkt);
static int is_half(const reader_t *r, const AVPacket *pkt);
static void forget_end(reader_t *r);
static int64_t avi_begins_us(AVStream *st);
static int is_unread(const reader_t *r, int index);
static uint64_t stream_bit(int index) { return index < 64 ? UINT64_C(1) << index : 0; }
static void learn_reach(reader_t *r);
static int went_by(const reader_t *r);
#if !defined(__EMSCRIPTEN__) // where the end of the bytes is still the end of the film
static int breaks_off(reader_t *r, int64_t end_us);
static int lacks_all(const reader_t *r, int stream, int64_t end_us);
#endif
static int32_t cut_says(reader_t *r, const char *copied);
// pion_ffmpeg_surface.h
#if !defined(__EMSCRIPTEN__)
static int stays(const reader_t *r, const AVFrame *f);
static int is_full(const reader_t *r);
static int64_t give_surface(reader_t *r, int64_t pts, int64_t dur, uint8_t **out, int64_t *info);
static int64_t surface_out(uint8_t **out, int64_t *info);
static void surface_drop(uint8_t *out);
#else
static int stays(const reader_t *r, const AVFrame *f) { return (void)r, (void)f, 0; }
static int is_full(const reader_t *r) { return (void)r, 0; }
static int64_t give_surface(reader_t *r, int64_t pts, int64_t dur, uint8_t **out, int64_t *info) {
    return (void)r, (void)pts, (void)dur, (void)out, (void)info, PION_FFMPEG_E_BAD_ARG;
}
static int64_t surface_out(uint8_t **out, int64_t *info) { return (void)out, (void)info, PION_FFMPEG_E_BAD_ARG; }
static void surface_drop(uint8_t *out) { (void)out; }
#endif
#define CUT_KEEP "; with `keep_cut` the copy keeps what can be read of it"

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
    cut_learn(r, r->mem_pos, buf, (int)n);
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
    // Behind the end there is nothing to read, but it can be gone to, as in a file: where it cannot, the MP4 demuxer asks for
    // the same packet again and again.
    if (offset < -base || offset > INT64_MAX - base) {
        return AVERROR(EINVAL);
    }
    r->mem_pos = base + offset;
    return r->mem_pos;
}

#if !defined(__EMSCRIPTEN__)
static int feed_read(void *opaque, uint8_t *buf, int size) {
    reader_t *r = opaque;
    if (r->lost != 0) {
        return AVERROR(EIO); // of a file that lacks a piece nothing behind it is worth having
    }
    if (r->mem_pos >= r->mem_len) {
        return AVERROR_EOF;
    }
    int n = feed_get(r->feed, r->mem_pos, buf, size);
    if (n < 0) {
        r->lost = n;
        return AVERROR(EIO);
    }
    cut_learn(r, r->mem_pos, buf, n);
    r->mem_pos += n;
    return n;
}

static int parts_read(void *opaque, uint8_t *buf, int size) {
    reader_t *r = opaque;
    int n = r->lost != 0 ? r->lost : parts_get(r->parts, buf, size);
    r->lost = n < 0 ? n : 0;
    cut_learn(r, r->n_head, buf, n); // they come in order
    return n < 0 ? AVERROR(EIO) : n == 0 ? AVERROR_EOF : n;
}
#endif

// What a kept packet counts towards KEPT_BYTES: an empty one takes memory too, and a file may have any number of those.
static int64_t kept_size(const AVPacket *pkt) {
    int64_t n = (int64_t)pkt->size + 512;
    for (int i = 0; i < pkt->side_data_elems; i++) {
        n += (int64_t)pkt->side_data[i].size;
    }
    return n;
}

static void hw_keep_free_pkt(hw_keep_t *h, kept_t *k) {
    if (k->pkt != NULL) {
        h->bytes -= kept_size(k->pkt);
        av_packet_free(&k->pkt);
    }
}

// Lets go of the first `n` packets of `h->at`.
static void hw_keep_forget(hw_keep_t *h, int n) {
    for (int i = 0; i < n; i++) {
        hw_keep_free_pkt(h, &h->at[i]);
    }
    h->n -= n;
    h->first += n;
    if (n > 0 && h->n > 0) {
        memmove(h->at, h->at + n, (size_t)h->n * sizeof(*h->at));
    }
}

static void hw_keep_reset(hw_keep_t *h) {
    hw_keep_forget(h, h->n);
    h->gap = h->catching = 0;
}

static void hw_keep_destroy(hw_keep_t *h) {
    hw_keep_forget(h, h->n);
    free(h->at);
    h->at = NULL;
    h->cap = 0;
}

// pion_ffmpeg_sound.h
static void film_on(reader_t *r, AVPacket *pkt);
static int settle(reader_t *r, decoder_t *d, AVPacket *pkt, int wait);
static int is_late(const reader_t *r, decoder_t *d, int64_t pts, int64_t dur);
static int take_aside(reader_t *r, AVPacket *pkt);
static void forget_aside(reader_t *r);
static void pass_over(reader_t *r, int64_t to_us);
static int64_t poll_sound(reader_t *r, decoder_t *d, uint8_t **out, int64_t *info);

static void forget_seen(reader_t *r) {
    forget_aside(r);
    for (int i = 0; i < r->seen.n; i++) {
        av_packet_free(&r->seen.at[i]);
    }
    r->seen.n = r->seen_next = 0;
    r->seen.bytes = 0;
    r->seen_err = 0;
    r->seen_lost = 0;
    r->passes = 0;
}

static int is_avi(const reader_t *r) {
    return r->fmt->iformat != NULL && r->fmt->iformat->name != NULL && strcmp(r->fmt->iformat->name, "avi") == 0;
}

// Whether this is a picture before the keyframe that `go_to` chose, which only comes because the sound lies before that.
static int is_left_out(reader_t *r, const AVPacket *pkt) {
    if (!r->passes || pkt->stream_index != r->key_of) {
        return 0;
    }
    if (r->key_pos >= 0 && is_avi(r)) { // behind empty chunks that keyframe may come without its flag this time
        r->passes = pkt->pos >= 0 && pkt->pos < r->key_pos;
        return r->passes;
    }
    int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    int there = (ts != AV_NOPTS_VALUE && ts >= r->key_ts) || (r->key_pos >= 0 && pkt->pos >= r->key_pos);
    r->passes = !there || (pkt->flags & AV_PKT_FLAG_KEY) == 0;
    return r->passes;
}

#define LOOK_FAR_US 10000000 // the streams of a file lie at most this far apart (FFmpeg's own limit)
#define NOT_ASKED   (-2)

// Takes down how much sound lies before that by which FFmpeg goes, of the same time, from the packets as the file has them.
static void learn_ahead(reader_t *r, const AVPacket *pkt) {
    const AVStream *st = r->fmt->streams[pkt->stream_index];
    int64_t ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
    int64_t now = ts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : near_us(ts, st->time_base);
    if (now == PION_FFMPEG_UNKNOWN) {
        return;
    }
    r->goes_by = r->goes_by == NOT_ASKED ? av_find_default_stream_index(r->fmt) : r->goes_by;
    if (pkt->stream_index == r->goes_by) {
        r->lead_us = r->sound_us == PION_FFMPEG_UNKNOWN || r->sound_us > now + LOOK_FAR_US ? r->lead_us : FFMAX(r->lead_us, r->sound_us - now);
        r->ahead_us = FFMAX(r->ahead_us, r->lead_us);
        r->base_us = now;
    } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        r->sound_us = r->sound_us > now + LOOK_FAR_US ? now : FFMAX(r->sound_us, now); // the clock may be set back
    }
}

#if defined(PION_FFMPEG_TESTING)
static _Thread_local int t_read; // so many packets came out of a demuxer
int pion_ffmpeg_test_read(void) { return t_read; }
#define COUNT_READ() t_read++
#else
#define COUNT_READ() (void)0
#endif

// AVI dates MPEG streams with B pictures by when they are decoded. A reference
// picture without a PTS is displayed at the DTS of the next reference picture.
static int avi_reorders(const reader_t *r, const AVStream *st) {
    enum AVCodecID codec = st->codecpar->codec_id;
    return (codec == AV_CODEC_ID_MPEG4 || codec == AV_CODEC_ID_MPEG2VIDEO || codec == AV_CODEC_ID_MPEG1VIDEO) &&
           st->codecpar->video_delay > 0 && is_avi(r);
}

// Of H.264 and HEVC with B pictures an AVI gives no PTS at all. There FFmpeg dates a picture by the packet that brings it out of
// the decoder, which comes so many pictures later.
static int avi_delay(const reader_t *r, const AVStream *st) {
    enum AVCodecID codec = st->codecpar->codec_id;
    return (codec == AV_CODEC_ID_H264 || codec == AV_CODEC_ID_HEVC) && is_avi(r) ? st->codecpar->video_delay : 0;
}

// An AVI jump begins at the earliest chunk of any stream. With interleaved sound that may be before
// some empty picture chunks which the video index already counted. Find the extra ticks once at the
// first indexed picture. The AVI index points to the eight-byte header, the packet to its contents.
static void avi_time(reader_t *r, AVPacket *pkt) {
    int64_t *gap = &r->avi_gap[pkt->stream_index];
    if (*gap == AV_NOPTS_VALUE) {
        AVStream *st = r->fmt->streams[pkt->stream_index];
        int lo = 0, hi = avformat_index_get_entries_count(st);
        *gap = 0;
        while (lo < hi && pkt->pos >= 8) {
            int mid = lo + (hi - lo) / 2;
            const AVIndexEntry *e = avformat_index_get_entry(st, mid);
            if (e->pos < pkt->pos - 8) {
                lo = mid + 1;
            } else if (e->pos > pkt->pos - 8) {
                hi = mid;
            } else {
                if (e->size == pkt->size && e->timestamp >= 0 && e->timestamp < pkt->dts) {
                    *gap = pkt->dts - e->timestamp;
                }
                break;
            }
        }
    }
    pkt->dts -= *gap;
    // For MPEG-1 a first read may give this picture time zero where a
    // rewind gives no PTS. Keep its place on the original clock.
    if (pkt->dts == 0 && pkt->pos > 0 && pkt->pts == AV_NOPTS_VALUE && pkt->pos == r->avi_first) {
        pkt->pts = 0;
    } else if (pkt->pts != AV_NOPTS_VALUE) {
        pkt->pts = av_sat_sub64(pkt->pts, *gap);
    }
}

#include "pion_ffmpeg_avi_once.h"

// The next packet, as the demuxer gives it.
static int read_raw(reader_t *r, AVPacket *pkt) {
    COUNT_READ();
    int rc = av_read_frame(r->fmt, pkt);
    while (rc >= 0 && avi_is_text(r, pkt)) {
        av_packet_unref(pkt);
        COUNT_READ();
        rc = av_read_frame(r->fmt, pkt);
    }
    if (rc >= 0) {
        rc = avi_colour(r, pkt);
        if (rc < 0) {
            av_packet_unref(pkt);
            return rc;
        }
        if (r->mov_rewind < 0 && r->went == WENT_NOWHERE && !is_cover(r->fmt->streams[pkt->stream_index])) {
            r->mov_rewind = pkt->stream_index + 1;
        }
        if (pkt->stream_index < 64 && r->avi_gap[pkt->stream_index] != 0 && pkt->dts >= 0) {
            avi_time(r, pkt);
        }
        if (pkt->dts == 0 && pkt->pts == 0 && r->went == WENT_NOWHERE && pkt->stream_index == r->video.index && is_avi(r)) {
            r->avi_first = pkt->pos;
        }
    }
    return rc;
}

#if !defined(__EMSCRIPTEN__)
static int can_peek_now(const reader_t *r); // pion_ffmpeg_sound.h
#endif
static int is_clean_break(const AVCodecParameters *par, const AVPacket *pkt);
static int h264_pictures(const AVCodecParameters *par, const AVPacket *pkt);
#include "pion_ffmpeg_avi.h"

// The demuxer's next packet.
static int read_next(reader_t *r, AVPacket *pkt) {
    int rc = avi_read(r, pkt);
    if (rc >= 0) {
        learn_ahead(r, pkt);
    }
    return rc;
}

// The same for who goes elsewhere right behind it: nothing is read for when it is shown.
static int read_bare(reader_t *r, AVPacket *pkt) {
    int rc = 0;
    rc = avi_take(r, pkt, &rc) ? rc : read_raw(r, pkt);
    if (rc >= 0) {
        learn_ahead(r, pkt);
    }
    return rc;
}

// The demuxer's next one that is wanted.
static int read_wanted(reader_t *r, AVPacket *pkt) {
    int rc = read_next(r, pkt);
    while (rc >= 0 && is_left_out(r, pkt)) {
        av_packet_unref(pkt);
        rc = read_next(r, pkt);
    }
    return rc;
}

static int program_stream(const reader_t *r) {
    return r->fmt->iformat != NULL && r->fmt->iformat->name != NULL && !strcmp(r->fmt->iformat->name, "mpeg");
}

static int put_seen(reader_t *r, AVPacket *pkt) {
    int64_t bytes = (int64_t)pkt->size + COPY_HELD_EACH;
    int rc = put_behind(&r->seen, &r->seen_next, pkt);
    r->seen.bytes += rc < 0 ? 0 : bytes;
    return rc;
}

#if !defined(__EMSCRIPTEN__)
static int put_seen_front(reader_t *r, AVPacket *pkt) {
    packets_t *q = &r->seen;
    int64_t bytes = (int64_t)pkt->size + COPY_HELD_EACH;
    if (r->seen_next > 0) {
        AVPacket *slot = av_packet_alloc();
        if (slot == NULL) {
            return AVERROR(ENOMEM);
        }
        av_packet_move_ref(slot, pkt);
        q->at[--r->seen_next] = slot;
        q->bytes += bytes;
        return 0;
    }
    int rc = put_seen(r, pkt);
    if (rc == 0 && q->n > 1) {
        AVPacket *one = q->at[q->n - 1];
        memmove(q->at + 1, q->at, (size_t)(q->n - 1) * sizeof(*q->at));
        q->at[0] = one;
    }
    return rc;
}
#endif

// Returns frame duration (> 0) if `pkt` is a complete AC-3 frame in an MPEG-PS stream that may need
// `fix_vob_ac3` duplicate checking, else 0.
static int64_t vob_ac3_dur(const reader_t *r, const AVPacket *pkt) {
    if (!program_stream(r) || pkt->stream_index < 0 || (unsigned)pkt->stream_index >= r->fmt->nb_streams ||
        pkt->pos < 0 || pkt->pts == AV_NOPTS_VALUE || pkt->pts != pkt->dts || pkt->size < 7) {
        return 0;
    }
    const AVStream *st = r->fmt->streams[pkt->stream_index];
    enum AVCodecID cid = st->codecpar->codec_id;
    if (cid != AV_CODEC_ID_AC3 && cid != AV_CODEC_ID_EAC3) {
        return 0;
    }
    uint8_t bsid = 0;
    uint16_t frame_sz = 0;
    if (av_ac3_parse_header(pkt->data, pkt->size, &bsid, &frame_sz) < 0 || bsid > 10 || frame_sz != pkt->size) {
        return 0;
    }
    int64_t dur = pkt->duration;
    if (dur <= 0 && st->codecpar->sample_rate > 0 && st->time_base.num > 0 && st->time_base.den > 0) {
        dur = av_rescale_q(1536, (AVRational){1, st->codecpar->sample_rate}, st->time_base);
    }
    return dur > 0 && pkt->pts > INT64_MIN + dur ? dur : 0;
}

#if !defined(__EMSCRIPTEN__)
// Whether popping `r->seen.at[r->seen_next]` still needs `fix_vob_ac3` to read more from the demuxer.
static int seen_needs_peek(const reader_t *r) {
    if (r->seen_next >= r->seen.n || r->seen_err < 0 || r->seen_lost != 0) {
        return 0;
    }
    const AVPacket *pkt = r->seen.at[r->seen_next];
    if (vob_ac3_dur(r, pkt) <= 0) {
        return 0;
    }
    for (int i = r->seen_next + 1; i < r->seen.n; i++) {
        if (r->seen.at[i]->stream_index == pkt->stream_index) {
            return 0;
        }
    }
    return 1;
}
#endif

// In a VOB (MPEG-PS), when the 7-byte header of an AC-3 frame is split across two PES packs (1-6 bytes at
// the end of the previous pack), FFmpeg's parser completes the frame in the next pack and stamps it with
// that pack's pos and PTS — the same pos and PTS as the following AC-3 frame, one frame too late.
// Peek ahead to the next packet of the same AC-3 stream and step this frame back by its duration when both
// carry the same pack pos and timestamp.
static int fix_vob_ac3(reader_t *r, AVPacket *pkt) {
    int64_t dur = vob_ac3_dur(r, pkt);
    if (dur <= 0) {
        return 0;
    }
    for (int i = r->seen_next; i < r->seen.n; i++) {
        const AVPacket *q = r->seen.at[i];
        if (q->stream_index == pkt->stream_index) {
            if (q->pos == pkt->pos && q->pts == pkt->pts && q->dts == pkt->dts) {
                pkt->pts -= dur;
                pkt->dts = pkt->pts;
            }
            return 0;
        }
    }
    if (r->seen_err < 0 || r->seen_lost != 0) {
        return 0;
    }
    AVPacket *peek = av_packet_alloc();
    if (peek == NULL) {
        return AVERROR(ENOMEM);
    }
    int rc = 0;
    int32_t had_lost = r->lost;
    for (int n = 0; n < 64 && r->seen.bytes < (INT64_C(4) << 20); n++) {
#if !defined(__EMSCRIPTEN__)
        if (r->no_wait && !can_peek_now(r)) {
            rc = put_seen_front(r, pkt);
            av_packet_free(&peek);
            return rc < 0 ? rc : AVERROR(EAGAIN);
        }
#endif
        int rd = read_next(r, peek);
        while (rd >= 0 && is_left_out(r, peek)) {
            av_packet_unref(peek);
#if !defined(__EMSCRIPTEN__)
            if (r->no_wait && !can_peek_now(r)) {
                rc = put_seen_front(r, pkt);
                av_packet_free(&peek);
                return rc < 0 ? rc : AVERROR(EAGAIN);
            }
#endif
            rd = read_next(r, peek);
        }
        if (rd < 0) {
            r->seen_err = rd;
            break;
        }
        rc = put_seen(r, peek);
        if (rc < 0) {
            av_packet_unref(peek);
            break;
        }
        const AVPacket *q = r->seen.at[r->seen.n - 1];
        if (q->stream_index == pkt->stream_index) {
            if (q->pos == pkt->pos && q->pts == pkt->pts && q->dts == pkt->dts) {
                pkt->pts -= dur;
                pkt->dts = pkt->pts;
            }
            break;
        }
    }
    if (had_lost == 0 && r->lost != 0) {
        r->seen_lost = r->lost;
        r->lost = 0;
    }
    av_packet_free(&peek);
    return rc;
}

// The next packet, for all who read behind `go_to`: never `av_read_frame`, which knows nothing of those that it saw.
static int read_on(reader_t *r, AVPacket *pkt) {
    int rc = 0;
    if (r->seen_next < r->seen.n) {
        av_packet_move_ref(pkt, r->seen.at[r->seen_next]);
        av_packet_free(&r->seen.at[r->seen_next++]);
        int64_t bytes = (int64_t)pkt->size + COPY_HELD_EACH;
        r->seen.bytes = r->seen.bytes > bytes ? r->seen.bytes - bytes : 0;
        if (r->seen_next == r->seen.n) {
            r->seen.n = r->seen_next = 0;
            r->seen.bytes = 0;
        }
    } else if (r->seen_err < 0 || r->seen_lost != 0) {
        rc = r->seen_err < 0 ? r->seen_err : AVERROR(EIO);
        r->seen_err = 0;
        if (r->lost == 0 && r->seen_lost != 0) {
            r->lost = r->seen_lost;
        }
        r->seen_lost = 0;
        return rc;
    } else {
        rc = read_wanted(r, pkt);
        if (rc < 0) {
            return rc;
        }
    }
    rc = fix_vob_ac3(r, pkt);
    if (rc < 0) {
        av_packet_unref(pkt);
        return rc;
    }
    return 0;
}

#if !defined(__EMSCRIPTEN__) // pion_ffmpeg_input.h
static int32_t input_learn(const char *text, int64_t len, input_t **out);
static input_t *input_keep(input_t *in);
static void input_drop(input_t **in);
static void input_copied(input_t *in, int keep_cut);
static int32_t input_choose(const reader_t *r, const char *url, const AVInputFormat **format);
static const char *input_given(const input_t *in, const char *name);
static int input_options(const reader_t *r, AVDictionary **opts);
static int32_t input_opened(reader_t *r, const AVDictionary *left);
static int32_t input_of_network(const net_t *n);
static int input_read(reader_t *r, AVPacket *pkt);
static int32_t input_apply_decoders(reader_t *r, int final);
static const AVCodec *input_decoder_for(const reader_t *r, const AVStream *st);
static int32_t input_decode_err(const reader_t *r, const AVStream *st, const AVCodec *codec, int32_t status);
#else
static int input_read(reader_t *r, AVPacket *pkt) { return read_on(r, pkt); }
static void input_drop(input_t **in) { *in = NULL; }
static int32_t input_cut(const reader_t *r, int64_t rest) { return (void)r, (void)rest, PION_FFMPEG_E_INPUT_CUT; }
static void input_copied(input_t *in, int keep_cut) { (void)in, (void)keep_cut; }
static int32_t input_apply_decoders(reader_t *r, int final) { return (void)r, (void)final, 0; }
static const AVCodec *input_decoder_for(const reader_t *r, const AVStream *st) {
    return (void)r, avcodec_find_decoder(st->codecpar->codec_id);
}
static int32_t input_decode_err(const reader_t *r, const AVStream *st, const AVCodec *codec, int32_t status) {
    return (void)r, (void)st, (void)codec, status;
}
#endif

static void reader_free(reader_t *r) {
    if (r == NULL) {
        return;
    }
#if !defined(__EMSCRIPTEN__)
    if (r->feed != NULL) {
        feed_stop(r->feed, PION_FFMPEG_E_FEED_CLOSED);
        feed_drop(r->feed);
    }
    if (r->parts != NULL) {
        parts_stop(r->parts, PION_FFMPEG_E_FEED_CLOSED);
        parts_drop(r->parts);
    }
    input_drop(&r->input);
    free(r->orig_codecs);
    r->orig_codecs = NULL;
    r->n_orig_codecs = 0;
    net_farewell(r->net);
    if (r->capture != NULL) {
        capture_free(r->capture);
        avformat_free_context(r->fmt); // nobody opened it, so it cannot be closed
        r->fmt = NULL;
    }
#endif
    bitmaps_free(r->bitmaps);
    hw_keep_destroy(&r->keep);
    avcodec_free_context(&r->video.ctx);
    for (int i = 0; i < r->n_audio; i++) {
        avcodec_free_context(&r->audio[i].ctx);
        undated_free(&r->audio[i].undated);
        swr_free(&r->audio[i].swr);
        av_channel_layout_uninit(&r->audio[i].swr_in);
    }
    avformat_close_input(&r->fmt);
    if (r->io != NULL) {
        av_freep(&r->io->buffer);
        avio_context_free(&r->io);
    }
#if !defined(__EMSCRIPTEN__)
    net_free(r->net);
#endif
    forget_seen(r);
    avi_free(r);
    for (int i = 0; i < 64; i++) {
        av_free(r->avi_colours[i]);
    }
    free(r->seen.at);
    free(r->aside.at);
    av_packet_free(&r->pkt);
    av_packet_free(&r->edit_pkt);
    av_frame_free(&r->frame);
    av_frame_free(&r->last_skipped);
    av_frame_free(&r->passed);
    av_frame_free(&r->fetched);
    if (r->has_last_skipped) {
        av_frame_unref(r->last_skipped);
        r->has_last_skipped = 0;
    }
    av_buffer_unref(&r->held);
    tone_drop(&r->tone);
    sws_freeContext(r->sws);
    apart_free(&r->apart);
    av_buffer_pool_uninit(&r->blocks); // a picture that the caller still has keeps its own
    rgba_free(&r->rgba);
    if (r->let_go != NULL) {
        r->let_go(r->keeper);
    }
    free(r);
}

#if defined(PION_FFMPEG_TESTING)
// A device that fails, with or without a real one: at that picture or packet from now on (-1 = never).
static _Thread_local int t_fail_picture = -1, t_fail_packet = -1;
static _Thread_local int64_t t_kept_bytes = KEPT_BYTES;
void pion_ffmpeg_test_device_fails(int picture, int packet, int64_t kept_bytes) {
    t_fail_picture = picture;
    t_fail_packet = packet;
    t_kept_bytes = kept_bytes > 0 ? kept_bytes : KEPT_BYTES;
}
static int test_fails(const reader_t *r, int *at) { return r->fetched != NULL && *at >= 0 && (*at)-- == 0; }
static _Thread_local int t_no_scaler; // swscale cannot do what it is asked for
void pion_ffmpeg_test_no_scaler(int fails) { t_no_scaler = fails; }
static _Thread_local int t_uncut; // readers opened from now on leave the edge on, as the transcoder's do
void pion_ffmpeg_test_uncut(int on) { t_uncut = on; }
static _Thread_local int t_seeks; // so often a demuxer was sent elsewhere
int pion_ffmpeg_test_seeks(void) { return t_seeks; }

static int g_rgba_threads; // so many make each picture, however small; 0: as ever
void pion_ffmpeg_test_rgba_threads(int n) { __atomic_store_n(&g_rgba_threads, n, __ATOMIC_RELEASE); }
#define NO_SCALER t_no_scaler
#define UNCUT t_uncut
#define FAILS_AT_PICTURE(r) test_fails(r, &t_fail_picture)
#define FAILS_AT_PACKET(r) test_fails(r, &t_fail_packet)
#define PRETEND_DEVICE (t_fail_picture >= 0 || t_fail_packet >= 0)
#define ANY_DEVICE 1
#define KEPT_MAX t_kept_bytes
#define COUNT_SEEK() t_seeks++
#else
#define NO_SCALER 0
#define UNCUT 0
#define FAILS_AT_PICTURE(r) 0
#define FAILS_AT_PACKET(r) 0
#define PRETEND_DEVICE 0
#define ANY_DEVICE 0
#define KEPT_MAX KEPT_BYTES
#define COUNT_SEEK() (void)0
#endif

// Gives `c` the system's default device of the first kind that can decode for `codec`. FFmpeg then takes it for
// every stream it can do, and its own decoder for the others. Without a device nothing changes.
// `inside` (`begins_inside`): such a film is not for VideoToolbox, which gives pictures of the right size, but from the
// corner of the coded ones, and FFmpeg then says no more that something was to be cut off there.
static int32_t offer_device_with(reader_t *r, AVCodecContext *c, const AVCodec *codec, int inside,
                                 AVBufferRef *(*get_dev)(void *, enum AVHWDeviceType), void *opaque) {
    if (get_dev == NULL && r->video.ctx != NULL && r->video.ctx->hw_device_ctx != NULL) {
        c->hw_device_ctx = av_buffer_ref(r->video.ctx->hw_device_ctx);
        return c->hw_device_ctx == NULL ? PION_FFMPEG_E_NOMEM : 0;
    }
    const AVCodecHWConfig *hw;
    for (int i = 0; (hw = nth_device(codec, i)) != NULL; i++) {
        int known = (hw->device_type == AV_HWDEVICE_TYPE_VIDEOTOOLBOX && !inside) ||
                    hw->device_type == AV_HWDEVICE_TYPE_VAAPI || hw->device_type == AV_HWDEVICE_TYPE_D3D11VA ||
                    (hw->device_type == AV_HWDEVICE_TYPE_CUDA && c->height % 2 == 0 && has_nvidia()); // see `copy_from_cuda`
        if (!known || (hw->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) == 0) {
            continue;
        }
        AVBufferRef *dev = NULL;
        if (get_dev != NULL) {
            dev = get_dev(opaque, hw->device_type);
        } else if (av_hwdevice_ctx_create(&dev, hw->device_type, NULL, NULL, 0) < 0) {
            dev = NULL;
        }
        if (dev != NULL) {
            c->hw_device_ctx = dev;
            if (get_dev == NULL) {
                r->from_corner = hw->device_type == AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
                r->fetched = av_frame_alloc();
                return r->fetched == NULL ? PION_FFMPEG_E_NOMEM : 0;
            }
            return 0;
        }
    }
    if (get_dev == NULL && PRETEND_DEVICE && !inside) {
        r->from_corner = 1;
        if (r->fetched == NULL) {
            r->fetched = av_frame_alloc();
            return r->fetched == NULL ? PION_FFMPEG_E_NOMEM : 0;
        }
    }
    return 0;
}

// Bytes at the start of the first and of the last line of each plane that no picture has there by chance.
static const uint8_t MARK[16] = {0x5a, 0x01, 0xc3, 0xfe, 0x18, 0x90, 0x6b, 0xe7, 0x2d, 0xb4, 0x00, 0xff, 0x71, 0x3e, 0xa9, 0x46};

static int marks(AVFrame *f, int set) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
    for (int i = 0; d != NULL && i < 4 && f->data[i] != NULL; i++) {
        int lines = i == 1 || i == 2 ? f->height >> d->log2_chroma_h : f->height;
        for (int last = 0; last < 2 && lines > 0 && f->linesize[i] >= (int)sizeof(MARK); last++) {
            uint8_t *line = f->data[i] + (last ? (ptrdiff_t)(lines - 1) * f->linesize[i] : 0);
            if (set) {
                memcpy(line, MARK, sizeof(MARK));
            } else if (memcmp(line, MARK, sizeof(MARK)) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

// FFmpeg before 9 says that all went well when a card of NVIDIA fails in the copy, and leaves whatever was in the
// memory: marks that are still there after it tell. A picture that really has them costs no more than the device.
// `c` decoded it. FFmpeg gives the pictures of an odd width as they lie on the card, one column larger; of those of an
// odd height it takes the colours one line too high, so that they are no use: such a film is not offered the card, but
// its size may change on the way.
static int copy_from_cuda_flags(AVFrame *to, const AVFrame *from, int odd_h, int trim_w) {
    const AVHWFramesContext *in = (const void *)from->hw_frames_ctx->data;
    if (odd_h || from->height % 2 != 0) {
        return AVERROR(ENOSYS);
    }
    if (from->width <= 0 || from->height <= 0 || from->width > in->width || from->height > in->height) {
        return AVERROR_INVALIDDATA;
    }
    to->format = in->sw_format;
    to->width = in->width;
    to->height = in->height;
    int rc = av_frame_get_buffer(to, 0);
    if (rc < 0) {
        return rc;
    }
    to->width = from->width;
    to->height = from->height;
    marks(to, 1);
    rc = av_hwframe_transfer_data(to, from, 0);
    if (rc >= 0 && marks(to, 0)) {
        return AVERROR_EXTERNAL;
    }
    to->width -= trim_w ? 1 : 0;
    return rc;
}

static int copy_from_cuda(AVFrame *to, const AVFrame *from, const AVCodecContext *c) {
    int odd_h = c->height % 2 != 0;
    int trim_w = c->width % 2 != 0 && from->width == c->width + (int)from->crop_left + 1;
    return copy_from_cuda_flags(to, from, odd_h, trim_w);
}

#if defined(PION_FFMPEG_TESTING)
static _Atomic int g_chip_lacks; // a codec that the chip seems not to know, 0 = none

void pion_ffmpeg_test_chip_lacks(int codec_id) { g_chip_lacks = codec_id; }

#define seems_lacking(id) ((int)(id) == g_chip_lacks)
#else
#define seems_lacking(id) 0
#endif

// Whether a chip decodes for `c` what comes as pictures of a device. FFmpeg has VideoToolbox take the chip or fail, but not for
// HEVC, nor from 9.1 on for ProRes and ProRes RAW: what the chip does not know of these, Apple's software decodes, as in a virtual
// machine. Who it is, the system says for all films of a codec alike (20 us), since macOS 10.13 and iOS 11.
static int chip_decodes(const AVCodecContext *c) {
    if (seems_lacking(c->codec_id)) {
        return 0;
    }
#if defined(__APPLE__)
    int is_prores = strncmp(avcodec_get_name(c->codec_id), "prores", 6) == 0;
    if (c->codec_id != AV_CODEC_ID_HEVC && !is_prores) {
        return 1;
    }
    unsigned char (*has)(uint32_t) = NULL;
    *(void **)&has = dlsym(RTLD_DEFAULT, "VTIsHardwareDecodeSupported"); // FFmpeg's libraries have VideoToolbox loaded
    return has == NULL || has(is_prores ? av_bswap32(c->codec_tag) : MKBETAG('h', 'v', 'c', '1')) != 0;
#else
    (void)c;
    return 1;
#endif
}

// Brings the picture in `r->frame` out of the device's memory, if it lies there.
static int fetch(reader_t *r) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(r->frame->format);
    r->by_device = r->fetched != NULL && d != NULL && (d->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0;
    if (!r->by_device) {
        return 0;
    }
    int cuda = r->frame->format == AV_PIX_FMT_CUDA && r->frame->hw_frames_ctx != NULL;
    int rc = cuda ? copy_from_cuda(r->fetched, r->frame, r->video.ctx) : av_hwframe_transfer_data(r->fetched, r->frame, 0);
    rc = rc < 0 ? rc : av_frame_copy_props(r->fetched, r->frame);
    // Of a picture in a device's memory FFmpeg cuts off the right and the bottom only, and leaves the rest to the caller.
    rc = rc < 0 || r->uncut ? rc : av_frame_apply_cropping(r->fetched, AV_FRAME_CROP_UNALIGNED);
    av_frame_unref(r->frame);
    if (rc < 0) {
        av_frame_unref(r->fetched);
        return rc;
    }
    av_frame_move_ref(r->frame, r->fetched);
    return 0;
}

static int is_container(const reader_t *r, const char *name) { // devices are none
    return r->fmt->iformat != NULL && r->fmt->iformat->name != NULL && strstr(r->fmt->iformat->name, name) != NULL;
}

// A decoder leaves out as many samples as the encoder put before the beginning, of Opus always and of all sound with FFmpeg
// 8.1 and 9.0: of whatever it gets first, also behind a seek, and nothing can tell it not to. So it does not learn of
// them. The number, which is returned, goes with the first packet of the stream and with no other (`send_sound`).
static int take_delay(const reader_t *r, const AVStream *st, AVCodecContext *c) {
    int delay = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(62, 23, 103) // 8.1
    delay = c->delay;
    c->delay = 0;
#endif
    if (c->codec_id == AV_CODEC_ID_OPUS && c->extradata_size >= 19 && memcmp(c->extradata, "OpusHead", 8) == 0) {
        delay = AV_RL16(c->extradata + 10);
        AV_WL16(c->extradata + 10, 0);
    }
    // From 8.1 on the Matroska demuxer says so many by itself, but no longer once it was sent elsewhere.
    if (LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(62, 8, 102) && st->codecpar->initial_padding > 0 && is_container(r, "matroska")) {
        delay = st->codecpar->initial_padding;
    }
    return delay;
}

// Tells the decoder of `pkt` to leave out `samples` from there on, unless the demuxer said how many.
static int give_delay(AVPacket *pkt, int samples) {
    size_t size = 0;
    uint8_t *skip = av_packet_get_side_data(pkt, AV_PKT_DATA_SKIP_SAMPLES, &size);
    if (samples <= 0 || (skip != NULL && (size < 10 || AV_RL32(skip) != 0))) {
        return 0;
    }
    if (skip == NULL) { // else it tells only what to leave out at the end
        skip = av_packet_new_side_data(pkt, AV_PKT_DATA_SKIP_SAMPLES, 10);
        if (skip == NULL) {
            return AVERROR(ENOMEM);
        }
        memset(skip, 0, 10);
    }
    AV_WL32(skip, (uint32_t)samples);
    return 0;
}

// A decoder for `st` into `*out`, which the caller frees whatever comes back. `device`: offer it one. `*delay`: see
// `take_delay`; NULL leaves it to the decoder, as the `ffmpeg` command does.
static int32_t new_decoder_with(reader_t *r, const AVStream *st, int device, AVBufferRef *(*get_dev)(void *, enum AVHWDeviceType),
                                void *opaque, AVCodecContext **out, int *delay) {
    const AVCodec *codec = input_decoder_for(r, st);
    if (codec == NULL) {
        return no_decoder(st->codecpar->codec_id);
    }
    AVCodecContext *c = *out = avcodec_alloc_context3(codec);
    if (c == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = avcodec_parameters_to_context(c, st->codecpar);
    if (rc < 0) {
        return status_of(rc);
    }
    c->pkt_timebase = st->time_base;
    c->thread_count = r->threads;
    // Each other thread would keep a picture back, or a packet of sound, of which `settle` has to know when it is heard.
    if (r->capture != NULL || (r->video.index >= 0 && st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)) {
        c->thread_type = FF_THREAD_SLICE;
    }
    c->max_pixels = PION_FFMPEG_MAX_PIXELS;
    r->uncut |= UNCUT;
    c->apply_cropping = !r->uncut;
    c->flags |= AV_CODEC_FLAG_UNALIGNED; // or up to 62 pixels stay at the left that are to be cut off
#if LIBAVCODEC_VERSION_MAJOR >= 60
    c->flags |= AV_CODEC_FLAG_COPY_OPAQUE; // for `packet_of`
#endif
    int32_t offered = device ? offer_device_with(r, c, codec, begins_inside(st->codecpar, NULL), get_dev, opaque) : 0;
    if (offered != 0) {
        return offered;
    }
    if (delay != NULL) {
        *delay = st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO ? take_delay(r, st, c) : 0;
    }
    rc = WHY(avcodec_open2(c, codec, NULL));
    return rc < 0 ? input_decode_err(r, st, codec, status_of(rc)) : 0;
}

static int32_t new_decoder(reader_t *r, const AVStream *st, int device, AVCodecContext **out, int *delay) {
    return new_decoder_with(r, st, device, NULL, NULL, out, delay);
}

// Gives the video decoder the packet with the number `n`, which its pictures then carry (`hw_keep_packet_of`). Times
// would not tell one picture from another: two may have the same, a clock may be set back, and AVI has none for B-frames.
static int hw_keep_send(AVCodecContext *c, AVPacket *pkt, int64_t n) {
#if LIBAVCODEC_VERSION_MAJOR >= 60
    if (pkt != NULL) {
        pkt->opaque = (void *)(intptr_t)n;
    }
#else
    c->reordered_opaque = n;
#endif
    return avcodec_send_packet(c, pkt);
}

// The number of the packet that the picture `f` came with; below 1 = its decoder does not say.
static int64_t packet_of(const AVFrame *f) {
#if LIBAVCODEC_VERSION_MAJOR >= 60
    return (intptr_t)f->opaque;
#else
    return f->reordered_opaque;
#endif
}

// That packet, if it is kept; NULL = it is not.
static kept_t *hw_keep_packet_of(const hw_keep_t *h, const AVFrame *f) {
    int64_t n = packet_of(f);
    return n > 0 && n >= h->first && n - h->first < h->n ? &h->at[n - h->first] : NULL;
}

// Keeps the video packet that a device is about to get as number `n`. Past KEPT_BYTES all are let go, and it starts
// anew with the next keyframe.
static int32_t hw_keep_add(hw_keep_t *h, const AVPacket *pkt, int64_t n) {
    int64_t size = kept_size(pkt);
    if (h->bytes + size > KEPT_MAX) {
        hw_keep_forget(h, h->n);
        h->gap = 1;
    }
    if (size > KEPT_MAX || (h->gap && h->n == 0 && (pkt->flags & AV_PKT_FLAG_KEY) == 0)) {
        return 0;
    }
    if (h->n == h->cap) {
        int cap = h->cap == 0 ? 64 : h->cap * 2; // KEPT_BYTES bounds it
        kept_t *more = realloc(h->at, (size_t)cap * sizeof(*more));
        if (more == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        h->at = more;
        h->cap = cap;
    }
    AVPacket *copy = av_packet_clone(pkt); // the same bytes, not a second time
    if (copy == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    h->first = h->n == 0 ? n : h->first;
    h->at[h->n++] = (kept_t){copy, 0};
    h->bytes += size;
    return 0;
}

// The device gave a picture of `k`: all that come later can be decoded from the last keyframe shown by then.
static void hw_keep_shown(hw_keep_t *h, kept_t *k) {
    if (k == NULL) {
        return; // of a packet let go since
    }
    k->shown++;
    int i = (int)(k - h->at);
    if ((k->pkt->flags & AV_PKT_FLAG_KEY) != 0 && (i > 0 || h->gap)) {
        hw_keep_forget(h, i);
        h->gap = 0;
    }
}

// After leaving a hardware device, returns 1 if `f` was already shown by the device and should be skipped.
static int hw_keep_skip(const hw_keep_t *h, const AVFrame *f) {
    kept_t *k = hw_keep_packet_of(h, f);
    if (k != NULL && k->shown > 0) {
        k->shown--;
        return 1;
    }
    return 0;
}

static void hw_keep_start_replay(hw_keep_t *h) {
    h->catching = 1;
    h->next = 0;
}

// The device failed in the middle of the film, or is not for what comes now. Puts FFmpeg's own decoder in its place, for
// good: `reader_next` gives it the packets kept, and `poll_decoder` leaves out as many pictures of each as the device has
// shown. 0 = that cannot be done, or it was no device that failed.
static int leave_device(reader_t *r) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(r->video.ctx->pix_fmt);
    int device = r->unfit || ANY_DEVICE || (d != NULL && (d->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0);
    if (r->fetched == NULL || !device || r->keep.gap || r->keep.n == 0) {
        return 0;
    }
    AVCodecContext *c = NULL;
    if (new_decoder(r, r->fmt->streams[r->video.index], 0, &c, NULL) != 0) {
        avcodec_free_context(&c);
        return 0;
    }
    avcodec_free_context(&r->video.ctx);
    r->video.ctx = c;
    r->video.ctx->skip_frame = r->video_discard;
    av_frame_free(&r->fetched);
    av_frame_free(&r->passed);
    if (r->has_last_skipped) {
        av_frame_unref(r->last_skipped);
        r->has_last_skipped = 0;
    }
    r->by_device = r->from_corner = r->unfit = 0;
    hw_keep_start_replay(&r->keep);
    return 1;
}

#define SEEK_KEY_WAIT_MAX 300

static int uses_videotoolbox(const reader_t *r) {
    if (r->fetched == NULL || r->video.ctx == NULL) {
        return 0;
    }
    if (r->video.ctx->hw_device_ctx != NULL) {
        const AVHWDeviceContext *dev = (const AVHWDeviceContext *)r->video.ctx->hw_device_ctx->data;
        return dev != NULL && dev->type == AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
    }
    return PRETEND_DEVICE && r->from_corner;
}

// Reopens a VideoToolbox hardware decoder with a fresh session (reusing the existing hw_device_ctx)
// so stale DPB state from before a seek cannot corrupt an open-GOP non-IDR H.264 recovery.
// If reopening fails (e.g. hardware decoder session limit), falls back to software rather than
// keeping the stale hardware decoder.
static void reopen_hw_video(reader_t *r) {
    if (!uses_videotoolbox(r)) {
        return;
    }
    AVStream *st = r->fmt->streams[r->video.index];
    AVCodecContext *c = NULL;
    int32_t rc = FAILS_AT_PACKET(r) ? status_of(AVERROR_EXTERNAL) : new_decoder(r, st, 1, &c, NULL);
    if (rc == 0) {
        avcodec_free_context(&r->video.ctx);
        r->video.ctx = c;
        r->video.ctx->skip_frame = r->video_discard;
        r->vt_dirty = 0;
        return;
    }
    avcodec_free_context(&c);
    if (new_decoder(r, st, 0, &c, NULL) == 0) {
        avcodec_free_context(&r->video.ctx);
        r->video.ctx = c;
        r->video.ctx->skip_frame = r->video_discard;
        av_frame_free(&r->fetched);
        if (r->has_last_skipped) {
            av_frame_unref(r->last_skipped);
            r->has_last_skipped = 0;
        }
        r->by_device = r->from_corner = r->unfit = 0;
        r->vt_dirty = 0;
        hw_keep_reset(&r->keep);
    } else {
        avcodec_free_context(&c);
    }
}

// When the first keyframe of a stream of Matroska comes, or INT64_MAX as long as none is known. `start_time` does not
// tell: it is the start of the file for a stream that FFmpeg has not met yet, and from 8.1 on it leaves out what the
// encoder put before the sound.
static int64_t first_key_us(AVStream *st) {
    const AVIndexEntry *first = avformat_index_get_entry(st, 0);
    return first == NULL ? INT64_MAX : near_us(first->timestamp, st->time_base);
}

// Of so many packets, of all streams, FFmpeg's index knows by now where they are.
static int64_t count_indexed(const reader_t *r) {
    int64_t n = 0;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        n += avformat_index_get_entries_count(r->fmt->streams[i]);
    }
    return n;
}

// Whether the index of an MP4 or MOV has the whole of `st` in order, each picture decoded later than the one before. That of a
// fragmented one has only what was read of it, maybe with a gap in between, and one that an edit list puts together may go back in
// time or in file position, or hide a later piece's preroll keyframe behind already-visible pictures. `nb_frames` is what the header
// has: the first fragment may be all of that, and then the film lasts longer than those.
static int is_in_order(const reader_t *r, AVStream *st) {
    int n = avformat_index_get_entries_count(st);
    if (!is_container(r, "mov") || n < 1 || st->nb_frames < n || st->duration == AV_NOPTS_VALUE) {
        return 0;
    }
    int64_t first = avformat_index_get_entry(st, 0)->timestamp, last = first, longest = 0, last_pos = -1;
    int saw_visible = 0, saw_hidden_key = 0;
    for (int i = 0; i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        int64_t ts = e->timestamp;
        if (i > 0) {
            if (ts <= last) {
                return 0;
            }
            longest = FFMAX(longest, av_sat_sub64(ts, last));
            last = ts;
        }
        if (e->pos >= 0) {
            if (last_pos >= 0 && (e->pos < last_pos || (e->pos == last_pos && e->size > 0))) {
                return 0;
            }
            last_pos = e->pos;
        }
        if ((e->flags & AVINDEX_DISCARD_FRAME) == 0) {
            if (saw_hidden_key) {
                return 0;
            }
            saw_visible = 1;
        } else if ((e->flags & AVINDEX_KEYFRAME) != 0 && saw_visible) {
            saw_hidden_key = 1;
        }
    }
    int64_t rest = av_sat_sub64(st->duration, av_sat_sub64(last, first)); // the last picture, which may last as long as any other
    return near_us(av_sat_sub64(rest, longest), st->time_base) <= 1000000; // that much more does no harm: `indexed_key` reads on to the end
}

static int has_order(reader_t *r, AVStream *st) {
    if (st->index != r->video.index) {
        return is_in_order(r, st);
    }
    int n = avformat_index_get_entries_count(st);
    if (n != r->n_indexed) {
        r->n_indexed = n;
        r->in_order = is_in_order(r, st);
        r->last_key_us = PION_FFMPEG_UNKNOWN;
    }
    return r->in_order;
}

// Flushes `ctx` and drains any already-produced output frame that FFmpeg's single-threaded HEVC
// decoder can retain across `avcodec_flush_buffers`.
static void flush_decoder(AVCodecContext *ctx, AVFrame *scratch) {
    avcodec_flush_buffers(ctx);
    if (scratch == NULL) {
        return;
    }
    av_frame_unref(scratch);
    int drained = 0;
    while (avcodec_receive_frame(ctx, scratch) >= 0) {
        av_frame_unref(scratch);
        drained = 1;
    }
    if (drained) {
        // Receiving the old picture also sets the last timestamps used to
        // choose between PTS and DTS. Begin the new edit without them.
        avcodec_flush_buffers(ctx);
    }
}

static void reset_video_edit_jump(reader_t *r) {
    r->video_pkt_dts = AV_NOPTS_VALUE;
    r->video_pkt_pos = -1;
    r->video_pkt_kd = 0;
}

static void note_video_edit_pkt(reader_t *r, const AVPacket *pkt) {
    if (pkt->dts != AV_NOPTS_VALUE) {
        r->video_pkt_dts = pkt->dts;
    }
    if (pkt->pos >= 0) {
        r->video_pkt_pos = pkt->pos;
    }
    r->video_pkt_kd = (pkt->flags & (AV_PKT_FLAG_KEY | AV_PKT_FLAG_DISCARD)) ==
                      (AV_PKT_FLAG_KEY | AV_PKT_FLAG_DISCARD);
}

typedef struct {
    const uint8_t *mem;
    AVIOContext *pb;
    int64_t size;
} mp4_io_t;

static int mp4_read_at(const mp4_io_t *io, int64_t pos, uint8_t *buf, int n) {
    if (pos < 0 || n < 0 || pos > io->size - n) {
        return 0;
    }
    if (io->mem != NULL) {
        memcpy(buf, io->mem + pos, (size_t)n);
        return 1;
    }
    if (avio_seek(io->pb, pos, SEEK_SET) != pos) {
        return 0;
    }
    return avio_read(io->pb, buf, n) == n;
}

static int mp4_read_box(const mp4_io_t *io, int64_t pos, int64_t limit, uint32_t *type, int64_t *body, int64_t *end) {
    if (pos < 0 || pos > limit - 8) {
        return 0;
    }
    uint8_t hdr[16];
    if (!mp4_read_at(io, pos, hdr, 8)) {
        return 0;
    }
    uint64_t size = AV_RB32(hdr);
    uint32_t tag = AV_RB32(hdr + 4);
    int64_t hdr_len = 8;
    if (size == 1) {
        if (pos > limit - 16 || !mp4_read_at(io, pos + 8, hdr + 8, 8)) {
            return 0;
        }
        size = AV_RB64(hdr + 8);
        hdr_len = 16;
        if (size < 16) {
            return 0;
        }
    } else if (size == 0) {
        size = (uint64_t)(limit - pos);
    } else if (size < 8) {
        return 0;
    }
    if (size > (uint64_t)(limit - pos)) {
        return 0;
    }
    *type = tag;
    *body = pos + hdr_len;
    *end = pos + (int64_t)size;
    return 1;
}

static int32_t check_file(const char *path, char *is_dir);

// Opens what `r` reads once more, for a look at the boxes of an MP4/MOV: a separate read-only AVIO handle for local files, so
// `r->fmt->pb` (buffer, position, and `eof_reached`) stays untouched. The caller closes `io->pb`. 0 = that cannot be done.
static int mp4_open(const reader_t *r, mp4_io_t *io) {
    *io = (mp4_io_t){.mem = r->mem, .size = r->mem_len};
    if (!is_container(r, "mov") || r->net != NULL || r->feed != NULL || r->parts != NULL || r->capture != NULL) {
        return 0;
    }
    if (r->mem != NULL) {
        return io->size >= 8;
    }
    const char *url = r->fmt->url;
    char is_dir = 0;
    AVDictionary *opts = NULL;
    if (r->io != NULL || r->fmt->pb == NULL || (r->fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) == 0 ||
        url == NULL || strncmp(url, "file:", 5) != 0 || check_file(url + 5, &is_dir) != 0 || is_dir) {
        return 0;
    }
    if (av_dict_set(&opts, "protocol_whitelist", "file", 0) < 0 || avio_open2(&io->pb, url, AVIO_FLAG_READ, NULL, &opts) < 0) {
        av_dict_free(&opts);
        return 0;
    }
    av_dict_free(&opts);
    io->size = avio_size(io->pb);
    if (io->size < 8) {
        avio_closep(&io->pb);
        return 0;
    }
    return 1;
}

// Whether the header of an MP4/MOV lists all of its packets: no fragments follow it.
static int mov_lists_all(const reader_t *r) {
    mp4_io_t io;
    int64_t pos = 0, body = 0, end = 0;
    uint32_t tag = 0;
    int all = mp4_open(r, &io);
    for (int n = 0; all && n < 4096 && mp4_read_box(&io, pos, io.size, &tag, &body, &end); n++) {
        all = tag != MKBETAG('m', 'v', 'e', 'x') && tag != MKBETAG('m', 'o', 'o', 'f') && tag != MKBETAG('c', 'm', 'o', 'v');
        pos = tag == MKBETAG('m', 'o', 'o', 'v') ? body : end; // its boxes come next
    }
    avio_closep(&io.pb);
    return all && pos == io.size;
}

typedef struct {
    int64_t begins, ends;
} span_t;

// Inspects the MP4/MOV `moov -> trak (tkhd.track_id == st->id) -> edts -> elst` box using only
// public AVIO / memory access (`mp4_open`) so single-piece files with reordered chunks do not trigger
// edit-list decoder flushes. Returns 1 when `elst` has at least two
// non-empty (`media_time >= 0`) entries, 0 when the matching track has 0 or 1 non-empty entries,
// and -1 when unknown (network/feed/parts, non-seekable, compressed `cmov`, or unreadable).
// `spans` (NULL: not wanted) takes when these `n` play, in ticks of `st`, for the caller to free.
static int mov_edits(const reader_t *r, const AVStream *st, span_t **spans, int *n) {
    mp4_io_t io;
    if (st == NULL || st->id <= 0 || !mp4_open(r, &io)) {
        return -1;
    }

    int result = -1;
    uint32_t want_id = (uint32_t)st->id, movie_scale = 0;
    int64_t pos = 0;
    for (int top_n = 0; top_n < 4096 && pos < io.size; top_n++) {
        uint32_t tag = 0;
        int64_t body = 0, end = 0;
        if (!mp4_read_box(&io, pos, io.size, &tag, &body, &end)) {
            break;
        }
        pos = end;
        if (tag != MKBETAG('m', 'o', 'o', 'v')) {
            continue;
        }
        int64_t mpos = body;
        for (int moov_n = 0; moov_n < 1024 && mpos < end; moov_n++) {
            uint32_t mtag = 0;
            int64_t mbody = 0, mend = 0;
            if (!mp4_read_box(&io, mpos, end, &mtag, &mbody, &mend)) {
                break;
            }
            mpos = mend;
            if (mtag == MKBETAG('c', 'm', 'o', 'v')) {
                result = -1;
                goto done;
            }
            uint8_t hd[24];
            if (mtag == MKBETAG('m', 'v', 'h', 'd') && mend - mbody >= 24 && mp4_read_at(&io, mbody, hd, 24)) {
                movie_scale = AV_RB32(hd + (hd[0] == 1 ? 20 : 12));
            }
            if (mtag != MKBETAG('t', 'r', 'a', 'k')) {
                continue;
            }
            int has_tkhd = 0, edts_count = 0, trak_ok = 1;
            uint32_t track_id = 0;
            int64_t edts_body = 0, edts_end = 0;
            int64_t tpos = mbody;
            for (int trak_n = 0; trak_n < 256 && tpos < mend; trak_n++) {
                uint32_t ttag = 0;
                int64_t tbody = 0, tend = 0;
                if (!mp4_read_box(&io, tpos, mend, &ttag, &tbody, &tend)) {
                    trak_ok = 0;
                    break;
                }
                tpos = tend;
                if (ttag == MKBETAG('t', 'k', 'h', 'd')) {
                    uint8_t tb[24];
                    if (tend - tbody >= 16 && mp4_read_at(&io, tbody, tb, 16)) {
                        if (tb[0] == 0) {
                            track_id = AV_RB32(tb + 12);
                            has_tkhd = 1;
                        } else if (tb[0] == 1 && tend - tbody >= 24 && mp4_read_at(&io, tbody + 16, tb + 16, 8)) {
                            track_id = AV_RB32(tb + 20);
                            has_tkhd = 1;
                        }
                    }
                } else if (ttag == MKBETAG('e', 'd', 't', 's')) {
                    edts_count++;
                    edts_body = tbody;
                    edts_end = tend;
                }
            }
            if (!has_tkhd || track_id != want_id) {
                continue;
            }
            // Only conclude single-edit (`0`) when the entire `trak` was scanned without error or box-limit truncation.
            if (!trak_ok || tpos != mend || edts_count > 1) {
                result = -1;
                goto done;
            }
            if (edts_count == 0) {
                result = 0;
                goto done;
            }
            int elst_count = 0, non_empty = 0, edts_ok = 1;
            int64_t epos = edts_body;
            for (int edts_n = 0; edts_n < 64 && epos < edts_end; edts_n++) {
                uint32_t etag = 0;
                int64_t ebody = 0, eend = 0;
                if (!mp4_read_box(&io, epos, edts_end, &etag, &ebody, &eend)) {
                    edts_ok = 0;
                    break;
                }
                epos = eend;
                if (etag != MKBETAG('e', 'l', 's', 't')) {
                    continue;
                }
                if (++elst_count > 1) {
                    result = -1;
                    goto done;
                }
                uint8_t eh[8];
                if (eend - ebody < 8 || !mp4_read_at(&io, ebody, eh, 8)) {
                    result = -1;
                    goto done;
                }
                uint8_t ver = eh[0];
                if (ver != 0 && ver != 1) {
                    result = -1;
                    goto done;
                }
                int ent_size = ver == 0 ? 12 : 20;
                uint32_t count = AV_RB32(eh + 4);
                int64_t avail = (eend - (ebody + 8)) / ent_size;
                if (count > 4096 || (uint64_t)count > (uint64_t)avail) {
                    result = -1;
                    goto done;
                }
                span_t *list = spans != NULL && count > 0 && movie_scale > 0 ? malloc(count * sizeof(*list)) : NULL;
                if (list != NULL) {
                    *spans = list;
                }
                int64_t begins = 0;
                for (uint32_t i = 0; i < count; i++) {
                    uint8_t ent[20];
                    int64_t eoff = ebody + 8 + (int64_t)i * ent_size;
                    if (!mp4_read_at(&io, eoff, ent, ent_size)) {
                        result = -1;
                        goto done;
                    }
                    int64_t media_time = ver == 0 ? (int64_t)(int32_t)AV_RB32(ent + 4) : (int64_t)AV_RB64(ent + 8);
                    non_empty += media_time >= 0;
                    if (non_empty >= 2 && list == NULL) {
                        result = 1;
                        goto done;
                    }
                    if (list != NULL) {
                        const int64_t lasts = ver == 0 ? (int64_t)AV_RB32(ent) : FFMAX((int64_t)AV_RB64(ent), 0);
                        const int64_t ticks = av_rescale(lasts, st->time_base.den, movie_scale); // INT64_MIN: more than fits
                        const int64_t ends = ticks == INT64_MIN ? INT64_MAX : av_sat_add64(begins, ticks);
                        if (media_time >= 0) {
                            list[(*n)++] = (span_t){begins, ends};
                        }
                        begins = ends;
                    }
                }
            }
            // Only conclude single-edit (`0`) when the entire `edts` box was scanned cleanly.
            if (edts_ok && epos == edts_end) {
                result = non_empty >= 2;
            }
            goto done;
        }
        break;
    }

done:
    avio_closep(&io.pb);
    return result;
}

static int mov_has_multi_edit(const reader_t *r, const AVStream *st) { return mov_edits(r, st, NULL, NULL); }

// Whether `pkt` starts a new video edit piece in a MOV/MP4 after a discontinuity in decode time, file position, or a
// piece-closing discarded keyframe (`mov_fix_index` closes each trimmed edit piece with a `KD` packet before starting
// the next piece's keyframe, even when a forward jump with an empty edit keeps both `dts` and `pos` strictly increasing).
// Draining and flushing `r->video.ctx` before feeding `pkt` clears stale DPB/POC state (e.g. open-GOP HEVC CRA across
// edits) without discarding buffered frames from the preceding edit piece.
static int is_video_edit_jump(const reader_t *r, const AVPacket *pkt) {
    if (!is_container(r, "mov") || r->video_multi_edit == 0 || (pkt->flags & AV_PKT_FLAG_KEY) == 0) {
        return 0;
    }
    int dts_back = r->video_pkt_dts != AV_NOPTS_VALUE && pkt->dts != AV_NOPTS_VALUE && pkt->dts <= r->video_pkt_dts;
    int pos_back = r->video_pkt_pos >= 0 && pkt->pos >= 0 &&
                   (pkt->pos < r->video_pkt_pos || (pkt->pos == r->video_pkt_pos && pkt->size > 0));
    return dts_back || pos_back || r->video_pkt_kd;
}

// The next keyframe in the index from entry `i` on, forwards or backwards (`step`), -1 = none. Those that an edit list hides are none.
static int key_at(AVStream *st, int i, int step) {
    const AVIndexEntry *e = avformat_index_get_entry(st, i);
    while (e != NULL && (e->flags & (AVINDEX_KEYFRAME | AVINDEX_DISCARD_FRAME)) != AVINDEX_KEYFRAME) {
        e = avformat_index_get_entry(st, i += step);
    }
    return e != NULL ? i : -1;
}

// So much later than it is decoded the first picture of an MP4 or MOV is shown, in ticks of `st`. Most of the others are as late.
static int64_t shown_late(AVStream *st) {
    const AVIndexEntry *first = avformat_index_get_entry(st, 0);
    return first == NULL || st->start_time == AV_NOPTS_VALUE ? 0 : FFMAX(av_sat_sub64(st->start_time, first->timestamp), 0);
}

// Opens the decoder of stream `wanted`, or with -1 of the best one of `type`. That there is no best one is no
// error, but a wanted one has to be there.
static int32_t open_decoder(reader_t *r, enum AVMediaType type, int64_t wanted, decoder_t *d) {
    int index = (int)wanted;
    if (wanted >= r->fmt->nb_streams || (wanted >= 0 && r->fmt->streams[wanted]->codecpar->codec_type != type)) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    if (wanted < 0) {
        index = av_find_best_stream(r->fmt, type, -1, -1, NULL, 0);
        if (index == AVERROR_STREAM_NOT_FOUND) {
            return 0;
        }
        if (index < 0) {
            return status_of(index);
        }
    }
    AVStream *st = r->fmt->streams[index];
    if ((st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
        return wanted < 0 ? 0 : PION_FFMPEG_E_NO_STREAM; // a cover, the best only when there is no real video
    }
    int32_t rc = new_decoder(r, st, r->hardware && type == AVMEDIA_TYPE_VIDEO, &d->ctx, &d->first.delay);
    d->index = rc == 0 ? index : d->index;
    return rc;
}

// What decodes stream `index`; NULL = nothing does.
static decoder_t *decoder_of(reader_t *r, int index) {
    if (index == r->video.index) {
        return &r->video;
    }
    for (int i = 0; i < r->n_audio; i++) {
        if (index == r->audio[i].index) {
            return &r->audio[i];
        }
    }
    return NULL;
}

static int32_t check_reader_cfg(const int64_t *cfg) {
    if (cfg == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int64_t w = cfg[PION_FFMPEG_RCFG_WIDTH];
    int64_t h = cfg[PION_FFMPEG_RCFG_HEIGHT];
    if (w < 0 || h < 0 || cfg[PION_FFMPEG_RCFG_RATE] < 0 || cfg[PION_FFMPEG_RCFG_CHANNELS] < 0 ||
        cfg[PION_FFMPEG_RCFG_RATE] > PION_FFMPEG_MAX_RATE || cfg[PION_FFMPEG_RCFG_CHANNELS] > PION_FFMPEG_MAX_CHANNELS ||
        cfg[PION_FFMPEG_RCFG_THREADS] < 0 || cfg[PION_FFMPEG_RCFG_THREADS] > 1024 ||
        cfg[PION_FFMPEG_RCFG_VIDEO] < 0 || cfg[PION_FFMPEG_RCFG_AUDIO] < 0 || cfg[PION_FFMPEG_RCFG_TRACKS] < 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int64_t surfaces = cfg[PION_FFMPEG_RCFG_SURFACES];
    int rgba_only = w != 0 || h != 0 || cfg[PION_FFMPEG_RCFG_DEEP] != 0;
    if (surfaces < 0 || surfaces > PION_FFMPEG_MAX_SURFACES ||
        (surfaces > 0 && (rgba_only || cfg[PION_FFMPEG_RCFG_HARDWARE] == 0))) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    const int64_t *track = cfg + PION_FFMPEG_RCFG_CELLS;
    if (cfg[PION_FFMPEG_RCFG_TRACKS] > PION_FFMPEG_MAX_TRACKS) {
        return PION_FFMPEG_E_LIMIT;
    }
    for (int64_t i = 0; i < cfg[PION_FFMPEG_RCFG_TRACKS]; i++) {
        for (int64_t k = 0; k < i; k++) {
            if (track[k] == track[i]) {
                return PION_FFMPEG_E_BAD_ARG;
            }
        }
        if (track[i] < 0) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    if (!size_ok(w == 0 ? 1 : w, h == 0 ? 1 : h)) {
        return PION_FFMPEG_E_LIMIT;
    }
    return 0;
}

#if !defined(__EMSCRIPTEN__)
// What to say when FFmpeg answered EINVAL, as it does for a format that is not on the list and for much else: looks once
// more what the input is.
static int32_t explain_refusal(const reader_t *r, const char *url) {
    AVIOContext *own = NULL, *pb = r->io;
    if (url != NULL) {
        char is_dir = 0;
        AVDictionary *opts = NULL;
        // Not a pipe, which would block.
        if (check_file(url + strlen("file:"), &is_dir) == 0 && !is_dir &&
            av_dict_set(&opts, "protocol_whitelist", "file", 0) >= 0 &&
            avio_open2(&own, url, AVIO_FLAG_READ, NULL, &opts) >= 0) {
            pb = own;
        }
        av_dict_free(&opts);
    }
    const AVInputFormat *format = NULL;
    int32_t why = 0;
    if (pb != NULL && avio_seek(pb, 0, SEEK_SET) == 0 && av_probe_input_buffer(pb, &format, url, NULL, 0, 0) >= 0) {
        why = why_kept_out(format);
    }
    avio_closep(&own);
    return why != 0 ? why : AVERROR(EINVAL);
}
#endif

// A playlist in memory names files of whoever made it: "none" matches no protocol.
static int only_files(const char *url, AVDictionary **opts) {
    return av_dict_set(opts, "protocol_whitelist", url == NULL ? "none" : "file", 0);
}

// `without`: the formats that are kept out, as of `left_out`. A failure frees and clears *fmt.
static int open_format(AVFormatContext **fmt, const char *url, const AVInputFormat *format, int without, AVDictionary **opts) {
#if !defined(__EMSCRIPTEN__)
    char *formats = safe_formats(without);
    int rc = formats == NULL ? AVERROR(ENOMEM) : av_dict_set(opts, "format_whitelist", formats, 0);
    av_free(formats);
    if (rc < 0) {
        avformat_free_context(*fmt);
        *fmt = NULL;
        return rc;
    }
#else
    (void)without;
#endif
    return avformat_open_input(fmt, url, format, opts);
}

// What `cfg` says, and what every reader needs.
static int32_t reader_setup(reader_t *r, const int64_t *cfg) {
    r->video.index = -1;
    r->audio[0].index = -1;
    r->skip_us = PION_FFMPEG_UNKNOWN;
    r->video.from_us = PION_FFMPEG_UNKNOWN;
    r->video.gave = 0;
    for (size_t i = 0; i < sizeof(r->audio) / sizeof(*r->audio); i++) {
        r->audio[i].from_us = PION_FFMPEG_UNKNOWN;
        r->audio[i].quiet.ends_us = PION_FFMPEG_UNKNOWN;
        r->audio[i].gave = 0;
    }
    r->video_skip_us = PION_FFMPEG_UNKNOWN;
    r->jumped_us = PION_FFMPEG_UNKNOWN;
    r->in_order = r->n_indexed = 0;
    r->last_key_us = PION_FFMPEG_UNKNOWN;
    r->goes_by = NOT_ASKED;
    r->base_us = r->sound_us = r->lead_us = r->ahead_us = PION_FFMPEG_UNKNOWN;
    r->soon_us = LOOK_FAR_US;
    for (int i = 0; i < 64; i++) {
        r->vain_us[i] = INT64_MAX;
    }
    r->seek_fresh = 0;
    r->seek_dropped = 0;
    r->seek_key_pts = AV_NOPTS_VALUE;
    r->video_draining = 0;
    r->avi_next = 0;
    r->avi_first = 0;
    memset(r->avi_gap, 0, sizeof(r->avi_gap));
    r->avi_jumped = 0;
    r->mov_rewind = 0;
    r->video_multi_edit = -1;
    reset_video_edit_jump(r);
    if (r->has_last_skipped) {
        av_frame_unref(r->last_skipped);
        r->has_last_skipped = 0;
    }
    r->video_skipped = 0;
    r->video_discard = AVDISCARD_DEFAULT;
    r->want_w = (int)cfg[PION_FFMPEG_RCFG_WIDTH];
    r->want_h = (int)cfg[PION_FFMPEG_RCFG_HEIGHT];
    r->want_rate = (int)cfg[PION_FFMPEG_RCFG_RATE];
    r->want_channels = (int)cfg[PION_FFMPEG_RCFG_CHANNELS];
    r->want_float = cfg[PION_FFMPEG_RCFG_FLOAT] != 0;
    r->threads = (int)cfg[PION_FFMPEG_RCFG_THREADS];
    r->upright = cfg[PION_FFMPEG_RCFG_UPRIGHT] != 0;
    r->to_sdr = cfg[PION_FFMPEG_RCFG_TO_SDR] != 0;
    r->deep = cfg[PION_FFMPEG_RCFG_DEEP] != 0;
    r->hardware = cfg[PION_FFMPEG_RCFG_HARDWARE] != 0;
    r->surfaces = (int)cfg[PION_FFMPEG_RCFG_SURFACES];
    r->held = r->surfaces > 0 ? av_buffer_allocz(1) : NULL;
    r->pkt = av_packet_alloc();
    r->edit_pkt = av_packet_alloc();
    r->frame = av_frame_alloc();
    r->fmt = avformat_alloc_context();
    if (r->pkt == NULL || r->edit_pkt == NULL || r->frame == NULL || r->fmt == NULL || (r->surfaces > 0 && r->held == NULL)) {
        return PION_FFMPEG_E_NOMEM;
    }
    return 0;
}

#if !defined(__EMSCRIPTEN__)
static AVStream *first_in_time(reader_t *r, AVStream *base);

// MOV sends each stream to the time of the first packet of `lead`. At a later edit the
// hidden packets needed to decode it may date even earlier, so this can skip an edit.
static int skips_edit(AVStream *lead, AVStream *st) {
    const AVIndexEntry *first = avformat_index_get_entry(lead, 0);
    if (st == lead || first == NULL) {
        return 0;
    }
    int64_t at = av_rescale_q(first->timestamp, lead->time_base, st->time_base);
    return av_index_search_timestamp(st, at, AVSEEK_FLAG_BACKWARD) > 0;
}

static int skips_first_edit(reader_t *r, AVStream *video) {
    if (r->n_audio == 0 || r->video_multi_edit == 0 || !is_container(r, "mov") || has_order(r, video)) {
        return 0;
    }
    return skips_edit(first_in_time(r, video), video);
}

// The same for all that is read.
static int skips_edits(reader_t *r, AVStream *lead) {
    int skips = 0;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        skips |= st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !is_unread(r, (int)i) && skips_edit(lead, st);
    }
    return skips;
}
#endif

// Opens the decoders of the streams that `cfg` chooses from `r->fmt`.
static int32_t reader_choose(reader_t *r, const int64_t *cfg) {
    int want_video = cfg[PION_FFMPEG_RCFG_VIDEO] != 0;
    int want_audio = cfg[PION_FFMPEG_RCFG_AUDIO] != 0;
    int32_t st = want_video ? open_decoder(r, AVMEDIA_TYPE_VIDEO, cfg[PION_FFMPEG_RCFG_VIDEO] - 2, &r->video) : 0;
    int tracks = !want_audio ? 0 : FFMAX((int)cfg[PION_FFMPEG_RCFG_TRACKS], 1);
    for (int i = 0; i < tracks && st == 0; i++) {
        int64_t wanted = cfg[PION_FFMPEG_RCFG_TRACKS] == 0 ? -1 : cfg[PION_FFMPEG_RCFG_CELLS + i];
        r->audio[i].index = -1;
        r->n_audio = i + 1;
        st = open_decoder(r, AVMEDIA_TYPE_AUDIO, wanted, &r->audio[i]);
    }
    if (st != 0) {
        return st;
    }
    if (want_video || want_audio) {
        if (r->video.index < 0 && r->audio[0].index < 0) {
            return PION_FFMPEG_E_NO_STREAM;
        }
        for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
            r->fmt->streams[i]->discard = decoder_of(r, (int)i) == NULL ? AVDISCARD_ALL : AVDISCARD_DEFAULT;
        }
    }
#if !defined(__EMSCRIPTEN__)
    if (r->video.index >= 0) {
        AVStream *video = r->fmt->streams[r->video.index];
        r->video_multi_edit = mov_has_multi_edit(r, video);
        r->mov_rewind = skips_first_edit(r, video) ? -1 : 0;
    }
#endif
    return 0;
}

#include "pion_ffmpeg_mpegts.h"

// Opens `url`, or `r->feed`, `r->parts` or `r->mem` when it is NULL.
static int32_t reader_start(reader_t *r, const char *url, const int64_t *cfg) {
    int32_t ready = reader_setup(r, cfg);
    if (ready != 0) {
        return ready;
    }
    const AVInputFormat *format = NULL;
    if (url == NULL) {
        uint8_t *buffer = av_malloc(32768);
        if (buffer == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        int (*from)(void *, uint8_t *, int) = mem_read;
        int64_t (*seek)(void *, int64_t, int) = mem_seek;
#if !defined(__EMSCRIPTEN__)
        from = r->parts != NULL ? parts_read : r->feed != NULL ? feed_read : from;
        seek = r->parts != NULL ? NULL : seek;
        format = r->parts != NULL ? r->parts->format : format;
#endif
        r->io = avio_alloc_context(buffer, 32768, 0, r, from, NULL, seek);
        if (r->io == NULL) {
            av_free(buffer);
            return PION_FFMPEG_E_NOMEM;
        }
#if !defined(__EMSCRIPTEN__)
        // FFmpeg goes back a little within its buffer, also where the input itself cannot. By this it puts small pieces
        // one behind the other there, in place of each over the last one.
        r->io->max_packet_size = r->parts != NULL ? 1024 : 0;
#endif
        r->fmt->pb = r->io;
        r->fmt->flags |= AVFMT_FLAG_CUSTOM_IO; // `avformat_close_input` leaves it alone, also when nothing was opened
    }
#if !defined(__EMSCRIPTEN__)
    int32_t said = cfg[PION_FFMPEG_RCFG_INPUT] == 0
                       ? 0
                       : input_learn((const char *)(cfg + PION_FFMPEG_RCFG_CELLS + cfg[PION_FFMPEG_RCFG_TRACKS]),
                                     cfg[PION_FFMPEG_RCFG_INPUT], &r->input);
    said = said == 0 && r->net != NULL ? input_of_network(r->net) : said;
    said = said == 0 ? input_choose(r, url, &format) : said;
    if (said != 0) {
        return said;
    }
#endif
    AVDictionary *opts = NULL;
    int rc = 0, without = 0;
#if !defined(__EMSCRIPTEN__)
    without = left_out(r->net);
    if (r->net != NULL) {
        FFSWAP(AVDictionary *, opts, r->net->extra);
        if (net_attach(r->net, r->fmt) != 0) {
            rc = AVERROR(ENOMEM);
        } else if (strncmp(url, "rtsps:", 6) == 0 && LIBAVFORMAT_VERSION_MAJOR >= 62) {
            rc = av_dict_copy(&opts, r->net->tls, 0); // it opens TLS itself, by options of the format
        }
        // FFmpeg 9 refuses its own "no limit" for one who waits to be called: the most it takes, 24 days.
        const AVDictionaryEntry *flags = av_dict_get(opts, "rtsp_flags", NULL, 0);
        if (rc >= 0 && flags != NULL && strstr(flags->value, "listen") != NULL) {
            rc = av_dict_set(&opts, "listen_timeout", "2147483", AV_DICT_DONT_OVERWRITE);
        }
    } else
#endif
    {
        rc = only_files(url, &opts);
#if defined(__EMSCRIPTEN__)
        if (rc >= 0 && url != NULL && r->io_buf_size > 0) {
            rc = av_dict_set_int(&opts, "pkt_size", r->io_buf_size, 0);
        }
#endif
    }
#if !defined(__EMSCRIPTEN__)
    rc = rc >= 0 ? input_options(r, &opts) : rc;
    int scans = rc >= 0 && r->by_command && av_dict_get(opts, "scan_all_pmts", NULL, 0) == NULL;
    rc = scans ? av_dict_set(&opts, "scan_all_pmts", "1", 0) : rc;
#endif
    if (rc >= 0) {
        rc = WHY(open_format(&r->fmt, url, format, without, &opts));
    }
#if !defined(__EMSCRIPTEN__)
    if (scans) {
        av_dict_set(&opts, "scan_all_pmts", NULL, 0); // left over by every other format
    }
    said = rc >= 0 ? input_opened(r, opts) : 0;
    int left = av_dict_count(opts);
#endif
    av_dict_free(&opts);
#if !defined(__EMSCRIPTEN__)
    if (said != 0) {
        return said;
    }
    if (rc == AVERROR(EINVAL) && r->net == NULL && format == NULL) {
        return explain_refusal(r, url);
    }
    if (rc >= 0 && r->net != NULL) {
        uint32_t led_to = scheme_of(r->fmt->url); // RTSP puts there where it was sent on to
        if (!may_open(r->net, led_to)) {
            net_fail(r->net, led_to, PION_FFMPEG_E_NET_NOT_ALLOWED);
            return PION_FFMPEG_E_NET_NOT_ALLOWED;
        }
        if (left != 0) {
            return PION_FFMPEG_E_BAD_OPTION;
        }
    }
#endif
    if (rc >= 0) {
        learn_reach(r);
        int32_t dec_st = input_apply_decoders(r, 0);
        if (dec_st != 0) {
            return dec_st;
        }
        // How far the pictures of many a codec are out of order FFmpeg learns from the first ones. Those of a slow or a late
        // video lie long behind the beginning of a Matroska file (`lag_t`), where it does not look any more, and then most
        // would be decoded at the wrong time.
        for (unsigned i = 0; is_container(r, "matroska") && i < r->fmt->nb_streams; i++) {
            AVCodecParameters *par = r->fmt->streams[i]->codecpar;
            par->video_delay = FFMAX(par->video_delay, waits_by_header(par));
        }
        rc = WHY(avi_meet_text(r));
#if defined(__EMSCRIPTEN__)
        rc = rc < 0 ? rc : WHY(mpegts_find_stream_info(r, NULL, r->fast_video_probe));
#else
        rc = rc < 0 ? rc : WHY(mpegts_find_stream_info(r, NULL, 0));
#endif
        if (rc >= 0) {
            int32_t ts_st = mpegts_reopen(r, url, without);
            if (ts_st != 0) {
                return ts_st;
            }
        }
        NET_LOOK(r); // it may have gone to the end of the file and back
    }
    if (rc < 0) {
        return status_of(rc);
    }
    {
        int32_t dec_st = input_apply_decoders(r, 1);
        if (dec_st != 0) {
            return dec_st;
        }
    }
    r->n_opened = count_indexed(r);
    avi_lasts(r);
    r->start_us = r->fmt->start_time == AV_NOPTS_VALUE ? 0 : r->fmt->start_time;
    // Of H.264 that does not say how far its pictures are out of order FFmpeg looks at seven before it knows when they
    // start. With one a second it gives up earlier, and takes the start of the subtitles for theirs and the file's. The
    // index of a Matroska file has the right one: it says when a picture is shown, unlike those of other formats.
    for (unsigned i = 0; strncmp(r->fmt->iformat->name, "matroska", 8) == 0 && i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        const AVIndexEntry *first = st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && st->start_time != AV_NOPTS_VALUE
                                        ? avformat_index_get_entry(st, 0)
                                        : NULL;
        if (first != NULL && first->timestamp != AV_NOPTS_VALUE && first->timestamp < st->start_time) {
            st->start_time = first->timestamp;
            r->start_us = FFMIN(r->start_us, near_us(first->timestamp, st->time_base));
        }
    }
    if (clamp_us(r->start_us) != r->start_us) {
        return AVERROR_INVALIDDATA;
    }
    return reader_choose(r, cfg);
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
    st = begin();
    if (st != 0) {
        return st;
    }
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

static int32_t check_bytes(const uint8_t *data, int64_t len, const int64_t *cfg) {
    int32_t st = check_reader_cfg(cfg);
    if (st == 0 && (data == NULL || len <= 0 || (uint64_t)len > SIZE_MAX)) {
        st = PION_FFMPEG_E_BAD_ARG;
    }
    return st != 0 ? st : begin();
}

int64_t pion_ffmpeg_reader_open_kept(const uint8_t *data, int64_t len, const int64_t *cfg, void (*let_go)(void *),
                                     void *keeper) {
    int32_t st = check_bytes(data, len, cfg);
    reader_t *r = st == 0 ? calloc(1, sizeof(*r)) : NULL;
    if (r == NULL) {
        if (let_go != NULL) {
            let_go(keeper);
        }
        return st != 0 ? st : PION_FFMPEG_E_NOMEM;
    }
    r->mem = data;
    r->mem_len = len;
    r->let_go = let_go;
    r->keeper = keeper;
    return publish_reader(r, reader_start(r, NULL, cfg));
}

// What `r` reads becomes a copy of `data`, its own.
static int32_t read_copy(reader_t *r, const uint8_t *data, int64_t len) {
    uint8_t *copy = malloc((size_t)len);
    if (copy == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    memcpy(copy, data, (size_t)len);
    r->mem = copy;
    r->mem_len = len;
    r->let_go = free;
    r->keeper = copy;
    return 0;
}

int64_t pion_ffmpeg_reader_open_bytes(const uint8_t *data, int64_t len, const int64_t *cfg) {
    int32_t st = check_bytes(data, len, cfg);
    reader_t *r = st == 0 ? calloc(1, sizeof(*r)) : NULL;
    if (r == NULL) {
        return st != 0 ? st : PION_FFMPEG_E_NOMEM;
    }
    st = read_copy(r, data, len);
    return publish_reader(r, st == 0 ? reader_start(r, NULL, cfg) : st);
}

#if !defined(__EMSCRIPTEN__)
int64_t pion_ffmpeg_reader_open_url(const char *url, int64_t url_len, const char *text, int64_t text_len,
                                    int32_t timeout_ms, int64_t cancel, const int64_t *cfg) {
    int32_t st = check_reader_cfg(cfg);
    if (st == 0) {
        st = begin();
    }
    if (st != 0) {
        return st;
    }
    net_t *n = NULL;
    st = net_new(url, url_len, text, text_len, timeout_ms, cancel, NULL, &n);
    reader_t *r = st == 0 ? calloc(1, sizeof(*r)) : NULL;
    if (r == NULL) {
        net_free(n);
        return st != 0 ? st : PION_FFMPEG_E_NOMEM;
    }
    r->net = n;
    n->lost = &r->lost;
    net_enter(n);
    st = reader_start(r, url, cfg);
    st = (int32_t)net_leave(n, st);
    if (n->cancel != NULL) {
        cancel_drop(n->cancel);
        n->cancel = NULL;
    }
    return publish_reader(r, st);
}

int64_t pion_ffmpeg_reader_open_feed(int64_t feed, const int64_t *cfg) {
    int32_t st = check_reader_cfg(cfg);
    if (st == 0) {
        st = begin();
    }
    if (st != 0) {
        return st;
    }
    reader_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    pion_ffmpeg_slot_t *s = pin(feed, PION_FFMPEG_SLOT_FEED);
    st = s == NULL ? PION_FFMPEG_E_BAD_HANDLE : feed_take(s->obj);
    if (st == 0) {
        r->feed = s->obj;
        r->mem_len = r->feed->size;
    }
    if (s != NULL) {
        unpin(s); // the reader holds the feed by itself: closing its handle must not wait for the reader
    }
    if (st != 0) {
        free(r);
        return st;
    }
    st = reader_start(r, NULL, cfg);
    return publish_reader(r, r->lost != 0 ? r->lost : st); // demuxers take a lost piece for the end
}

int64_t pion_ffmpeg_reader_open_parts(int64_t parts, const int64_t *cfg) {
    int32_t st = check_reader_cfg(cfg);
    if (st == 0) {
        st = begin();
    }
    if (st != 0) {
        return st;
    }
    reader_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    pion_ffmpeg_slot_t *s = pin(parts, PION_FFMPEG_SLOT_PARTS);
    if (s == NULL) {
        free(r);
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    parts_t *p = s->obj;
    pion_ffmpeg_lock(&p->bell->lock);
    st = p->taken ? PION_FFMPEG_E_BAD_ARG : p->status;
    if (st == 0) {
        p->taken = 1;
        p->refs++;
        r->parts = p;
    }
    pion_ffmpeg_unlock(&p->bell->lock);
    unpin(s);
    if (st != 0) {
        free(r);
        return st;
    }
    st = reader_start(r, NULL, cfg);
    return publish_reader(r, r->lost != 0 ? r->lost : st);
}
#endif

#if !defined(__EMSCRIPTEN__)
int64_t pion_ffmpeg_reader_open_devices(const char *text, int64_t text_len, const int64_t *cells, int32_t n,
                                        const int64_t *cfg) {
    int32_t st = check_reader_cfg(cfg);
    if (st == 0) {
        st = begin();
    }
    if (st != 0) {
        return st;
    }
    reader_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    st = capture_new(text, text_len, cells, n, &r->capture);
    st = st == 0 ? reader_setup(r, cfg) : st;
    st = st == 0 ? capture_start(r->capture) : st;
    st = st == 0 ? capture_streams(r->capture, r->fmt) : st;
    r->hardware = 0;
    return publish_reader(r, st == 0 ? reader_choose(r, cfg) : st);
}

int32_t pion_ffmpeg_reader_capture(int64_t h, int64_t *cells) {
    if (cells == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    // Only pinned: a read of the same reader may be waiting.
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    capture_t *c = ((const reader_t *)s->obj)->capture;
    if (c != NULL) {
        pion_ffmpeg_lock(&c->lock);
        memcpy(cells, c->stats, sizeof(c->stats));
        for (int i = 0; i < c->n; i++) {
            cells[c->grabs[i].is_sound ? PION_FFMPEG_CAPTURE_SOUND_STATUS : PION_FFMPEG_CAPTURE_PICTURE_STATUS] = FFMIN(c->grabs[i].status, 0);
        }
        pion_ffmpeg_unlock(&c->lock);
    }
    unpin(s);
    return c != NULL ? 0 : PION_FFMPEG_E_BAD_ARG;
}

int32_t pion_ffmpeg_reader_capture_end(int64_t h) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_READER); // only that, as above
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    capture_t *c = ((const reader_t *)s->obj)->capture;
    if (c != NULL) {
        pion_ffmpeg_lock(&c->lock);
        capture_end(c);
        pion_ffmpeg_unlock(&c->lock);
    }
    unpin(s);
    return c != NULL ? 0 : PION_FFMPEG_E_BAD_ARG;
}
#endif

int32_t pion_ffmpeg_reader_close(int64_t h) {
#if !defined(__EMSCRIPTEN__)
    // A read that waits for its feed or parts ends now, not after the feed's timeout.
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_READER);
    if (s != NULL) {
        reader_t *r = s->obj;
        if (r->feed != NULL) {
            feed_stop(r->feed, PION_FFMPEG_E_BAD_HANDLE);
        }
        if (r->parts != NULL) {
            parts_stop(r->parts, PION_FFMPEG_E_BAD_HANDLE);
        }
        if (r->net != NULL) {
            a_store64(&r->net->over, 1);
        }
        if (r->capture != NULL) {
            capture_stop(r->capture);
        }
        unpin(s);
    }
#endif
    int32_t rc = 0;
    reader_free(unpublish(h, PION_FFMPEG_SLOT_READER, &rc));
    return rc;
}

int32_t pion_ffmpeg_reader_clock(int64_t h, int64_t *start_us) {
    if (start_us == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    *start_us = ((const reader_t *)s->obj)->start_us;
    release(s);
    return 0;
}

static int32_t reader_info_of(const reader_t *r, int64_t *info, char *format) {
    info[0] = r->fmt->duration > 0 ? r->fmt->duration : PION_FFMPEG_UNKNOWN;
    info[1] = r->fmt->bit_rate > 0 ? r->fmt->bit_rate : 0;
    info[2] = r->video.index;
    info[3] = r->audio[0].index;
#if defined(__EMSCRIPTEN__) // which has no devices
    const char *name = r->fmt->iformat->name;
#else
    // Devices that FFmpeg does not read have no format of its own.
    const char *name = r->fmt->iformat != NULL ? r->fmt->iformat->name : r->capture->grabs[0].format;
#endif
    av_strlcpy(format, name, PION_FFMPEG_NAME_CAP);
    return (int32_t)r->fmt->nb_streams;
}

int32_t pion_ffmpeg_reader_info(int64_t h, int64_t *info, char *format) {
    if (info == NULL || format == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t n = reader_info_of(s->obj, info, format);
    release(s);
    return n;
}

// What the container says of a stream besides its parameters: at least `least` bytes, or NULL.
static const void *stream_data(const AVStream *st, enum AVPacketSideDataType type, size_t least) {
    const uint8_t *data = NULL;
    size_t size = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
    const AVPacketSideData *sd =
        av_packet_side_data_get(st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data, type);
    if (sd != NULL) {
        data = sd->data;
        size = sd->size;
    }
#else
    data = av_stream_get_side_data(st, type, &size);
#endif
    return size < least ? NULL : data;
}

// `q` in steps of 1/`steps`, 0 when it is none from 0 to `most`: what a file says may be nonsense.
static int64_t in_steps(AVRational q, int steps, int64_t most) {
    int64_t n = q.den > 0 && q.num > 0 ? av_rescale(q.num, steps, q.den) : 0;
    return n <= most ? n : 0;
}

#define COLOR_STEPS 50000
#define LIGHT_STEPS 10000
#define LIGHT_MOST  ((int64_t)10000 * LIGHT_STEPS) // PQ knows nothing brighter

static AVRational *color_of(AVMasteringDisplayMetadata *display, int i) {
    return i < 6 ? &display->display_primaries[i / 2][i % 2] : &display->white_point[i - 6];
}

// Puts what the two (each NULL or of FFmpeg) say of the light into the LIGHT cells, and leaves the others alone, also
// where it cannot be: what a reader gives is what a writer takes (`check_light`).
static void put_light(const AVContentLightMetadata *level, const AVMasteringDisplayMetadata *display, int64_t *light) {
    if (level != NULL && level->MaxCLL <= UINT16_MAX && level->MaxFALL <= UINT16_MAX && (level->MaxCLL | level->MaxFALL) != 0) {
        light[PION_FFMPEG_LIGHT_MOST] = level->MaxCLL;
        light[PION_FFMPEG_LIGHT_AVERAGE] = level->MaxFALL;
    }
    if (display != NULL && display->has_luminance) {
        int64_t max = in_steps(display->max_luminance, LIGHT_STEPS, LIGHT_MOST);
        int64_t min = in_steps(display->min_luminance, LIGHT_STEPS, LIGHT_MOST);
        if (min < max) {
            light[PION_FFMPEG_LIGHT_MAX] = max;
            light[PION_FFMPEG_LIGHT_MIN] = min;
        }
    }
    if (display != NULL && display->has_primaries) {
        AVMasteringDisplayMetadata copy = *display;
        int64_t colors[8];
        int real = 1;
        for (int i = 0; i < 8; i++) {
            colors[i] = in_steps(*color_of(&copy, i), COLOR_STEPS, COLOR_STEPS);
            real &= i % 2 == 0 || colors[i] > 0;
        }
        if (real) {
            memcpy(light + PION_FFMPEG_LIGHT_COLORS, colors, sizeof(colors));
        }
    }
}

static void stream_light(const AVStream *st, int64_t *light) {
    put_light(stream_data(st, AV_PKT_DATA_CONTENT_LIGHT_LEVEL, sizeof(AVContentLightMetadata)),
              stream_data(st, AV_PKT_DATA_MASTERING_DISPLAY_METADATA, sizeof(AVMasteringDisplayMetadata)), light);
}

static void frame_light(const AVFrame *f, int64_t *light) {
    const AVFrameSideData *level = av_frame_get_side_data(f, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
    const AVFrameSideData *display = av_frame_get_side_data(f, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
    put_light(level != NULL && level->size >= sizeof(AVContentLightMetadata) ? (const void *)level->data : NULL,
              display != NULL && display->size >= sizeof(AVMasteringDisplayMetadata) ? (const void *)display->data : NULL,
              light);
}

// The display matrix of a stream; 0 = it has none.
static int stream_matrix(const AVStream *st, int32_t *matrix) {
    const void *data = stream_data(st, AV_PKT_DATA_DISPLAYMATRIX, 9 * sizeof(int32_t));
    if (data == NULL) {
        return 0;
    }
    memcpy(matrix, data, 9 * sizeof(int32_t));
    return 1;
}

// The turn that a display matrix asks for; 0 = it is none by quarters, mirrored or not. The matrix takes the
// point (x, y) to (a x + c y, b x + d y) and is stored as a, b, u, c, d, v, ...
static int matrix_turn(const int32_t *m, turn_t *turn) {
    int64_t a = m[0], b = m[1], c = m[3], d = m[4];
    int64_t straight = FFMIN(llabs(a), llabs(d)), across = FFMIN(llabs(b), llabs(c));
    turn->swap = across > straight;
    turn->flip_x = (turn->swap ? c : a) < 0;
    turn->flip_y = (turn->swap ? b : d) < 0;
    int64_t rest = turn->swap ? FFMAX(llabs(a), llabs(d)) : FFMAX(llabs(b), llabs(c));
    if (rest * 100 <= FFMAX(straight, across) && straight != across) {
        return 1;
    }
    memset(turn, 0, sizeof(*turn));
    return 0;
}

// Clockwise degrees (0..359) and horizontal mirroring (0/1, applied before rotation) to show the picture upright.
static void stream_orientation(const AVStream *st, int64_t *rot, int64_t *mir) {
    *rot = 0;
    *mir = 0;
    int32_t matrix[9];
    if (!stream_matrix(st, matrix)) {
        return;
    }
    turn_t turn;
    if (matrix_turn(matrix, &turn)) {
        *rot = turn.swap ? (turn.flip_x ? 90 : 270) : (turn.flip_y ? 180 : 0);
        *mir = (turn.swap ^ turn.flip_x ^ turn.flip_y) ? 1 : 0;
        return;
    }
    double ccw = av_display_rotation_get(matrix);
    if (!isnan(ccw)) {
        long deg = lround(-ccw) % 360;
        *rot = deg < 0 ? deg + 360 : deg;
    }
}

// The size `*w` x `*h` pictures of a stream are shown with, and how to turn them for that. `f` is the picture, if there is
// one yet: it may say more than the stream. 0 = it lies at an angle that is left to the caller.
static int shown_as(reader_t *r, AVStream *st, AVFrame *f, int64_t *w, int64_t *h, turn_t *turn) {
    memset(turn, 0, sizeof(*turn));
    AVRational sar = av_guess_sample_aspect_ratio(r->fmt, st, f);
    if (sar.num > 0 && sar.den > 0) { // the side that is too short gets longer, as `uprightSize` in web/src/edit.js does it
        int64_t *side = sar.num < sar.den ? h : w, *other = side == h ? w : h;
        int64_t most = FFMAX(sar.num, sar.den), least = FFMIN(sar.num, sar.den);
        int64_t longer = av_rescale(*side, most, least), shorter = av_rescale(*other, least, most);
        if (size_ok(longer, *other)) {
            *side = longer;
        } else if (size_ok(*side, shorter)) { // too large that way
            *other = shorter;
        } // else the shape is nonsense
    }
    int32_t matrix[9];
    const AVFrameSideData *own = f == NULL ? NULL : av_frame_get_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
    if (own != NULL && own->size >= sizeof(matrix)) {
        memcpy(matrix, own->data, sizeof(matrix));
    } else if (!stream_matrix(st, matrix)) {
        return 1;
    }
    int done = matrix_turn(matrix, turn);
    if (turn->swap) {
        FFSWAP(int64_t, *w, *h);
    }
    return done;
}

static int32_t reader_light_of(const reader_t *r, int32_t index, int64_t *light) {
    int32_t st = PION_FFMPEG_E_BAD_ARG;
    memset(light, 0, PION_FFMPEG_LIGHT_CELLS * sizeof(*light));
    if (index >= 0 && (unsigned)index < r->fmt->nb_streams) {
        if (index == r->video.index && r->lit) {
            memcpy(light, r->light, sizeof(r->light));
        } else {
            stream_light(r->fmt->streams[index], light);
        }
        st = 0;
        for (int i = 0; i < PION_FFMPEG_LIGHT_CELLS; i++) {
            st |= light[i] != 0;
        }
    }
    return st;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

// `av_guess_frame_rate` picks the greatest common divisor of packet intervals, so a few uneven
// intervals at splice seams turn a 30 fps indexed stream into 60, 120 or 240 fps. When the
// guessed rate exceeds `avg_frame_rate` by more than 25% on a stream with a complete packet index
// and at least 90% of sampled intervals lie within +/-10% of the median, report the inverse of
// those in-band intervals' mean (if it differs from the guess by at least 5%), snapping to a
// standard rate when within 0.05% so millisecond-quantized streams report clean rationals.
// Genuine VFR streams (<90% in band) and incomplete indexes (Matroska Cues, fragmented MP4)
// stay unchanged.
static AVRational stream_frame_rate(AVFormatContext *fmt, AVStream *st) {
    AVRational rate = av_guess_frame_rate(fmt, st, NULL);
    if (rate.num <= 0 || rate.den <= 0 || st->avg_frame_rate.num <= 0 || st->avg_frame_rate.den <= 0) {
        return rate;
    }
    double guessed = av_q2d(rate);
    double avg = av_q2d(st->avg_frame_rate);
    if (guessed <= avg * 1.25 || st->time_base.num <= 0 || st->time_base.den <= 0 || st->nb_frames <= 0) {
        return rate;
    }
    int n = avformat_index_get_entries_count(st);
    if (n < 3 || (int64_t)n < st->nb_frames) {
        return rate;
    }
    int pairs = n - 1;
    int samples = pairs > 4096 ? 4096 : pairs;
    int64_t *deltas = malloc((size_t)samples * sizeof(*deltas));
    if (deltas == NULL) {
        return rate;
    }
    int m = 0;
    for (int k = 0; k < samples; k++) {
        int i = samples == pairs ? k : (int)(((int64_t)k * pairs) / samples);
        const AVIndexEntry *e0 = avformat_index_get_entry(st, i);
        const AVIndexEntry *e1 = avformat_index_get_entry(st, i + 1);
        if (e0 != NULL && e1 != NULL && e0->timestamp != AV_NOPTS_VALUE && e1->timestamp != AV_NOPTS_VALUE) {
            int64_t dt = e1->timestamp - e0->timestamp;
            if (dt > 0) {
                deltas[m++] = dt;
            }
        }
    }
    if (m == 0 || (int64_t)m * 10 < (int64_t)samples * 9) {
        free(deltas);
        return rate;
    }
    qsort(deltas, (size_t)m, sizeof(*deltas), cmp_i64);
    double med = (m & 1) != 0 ? (double)deltas[m / 2] : 0.5 * ((double)deltas[m / 2 - 1] + (double)deltas[m / 2]);
    double lo = med * 0.9, hi = med * 1.1;
    int in_band = 0;
    int64_t sum = 0;
    int sum_ok = 1;
    double sum_d = 0;
    for (int i = 0; i < m; i++) {
        double v = (double)deltas[i];
        if (v >= lo && v <= hi) {
            in_band++;
            sum_d += v;
            if (sum_ok && deltas[i] <= INT64_MAX - sum) {
                sum += deltas[i];
            } else {
                sum_ok = 0;
            }
        }
    }
    free(deltas);
    if (in_band <= 0 || (int64_t)in_band * 10 < (int64_t)samples * 9 || sum_d <= 0) {
        return rate;
    }
    AVRational out = {0, 1};
    if (sum_ok && sum > 0 && sum <= INT64_MAX / st->time_base.num) {
        av_reduce(&out.num, &out.den, (int64_t)in_band * (int64_t)st->time_base.den,
                  sum * (int64_t)st->time_base.num, 1000000);
    } else {
        out = av_d2q(((double)in_band * (double)st->time_base.den) / (sum_d * (double)st->time_base.num), 1000000);
    }
    if (out.num <= 0 || out.den <= 0) {
        return rate;
    }
    double est = av_q2d(out);
    if (fabs(est - guessed) / guessed < 0.05) {
        return rate;
    }
    static const AVRational STD_RATES[] = {
        {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {48, 1},
        {50, 1}, {60000, 1001}, {60, 1}, {120000, 1001}, {120, 1}, {240, 1},
    };
    double best_rel = 0.0005;
    AVRational snapped = out;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(STD_RATES); i++) {
        double std_fps = av_q2d(STD_RATES[i]);
        double rel = fabs(est - std_fps) / std_fps;
        if (rel < best_rel) {
            best_rel = rel;
            snapped = STD_RATES[i];
        }
    }
    return snapped;
}

int32_t pion_ffmpeg_reader_light(int64_t h, int32_t index, int64_t *light) {
    if (light == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t st = reader_light_of(s->obj, index, light);
    release(s);
    return st;
}

static const char *clean_color_name(const char *name) {
    if (name == NULL || strcmp(name, "unknown") == 0 || strcmp(name, "reserved") == 0) {
        return "";
    }
    return name;
}

static const char *clean_profile_name(enum AVCodecID id, int profile) {
    if (profile < 0) {
        return "";
    }
    const char *name = avcodec_profile_name(id, profile);
    if (name == NULL || strcmp(name, "unknown") == 0) {
        return "";
    }
    return name;
}

static int32_t reader_stream_of(reader_t *r, int32_t index, int64_t *info, char *codec, char *pixel_format) {
    if (index < 0 || (unsigned)index >= r->fmt->nb_streams) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    AVStream *st = r->fmt->streams[index];
    const AVCodecParameters *par = st->codecpar;
    memset(info, 0, 16 * sizeof(*info));
    pixel_format[0] = 0;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
        AVRational rate = stream_frame_rate(r->fmt, st);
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
        stream_orientation(st, &info[7], &info[15]);
        if (r->upright) {
            turn_t turn;
            if (shown_as(r, st, NULL, &info[1], &info[2], &turn)) {
                info[7] = 0;
                info[15] = 0;
            }
            info[5] = info[6] = 1;
        }
        info[14] = par->color_trc == AVCOL_TRC_SMPTE2084      ? PION_FFMPEG_TRANSFER_PQ
                   : par->color_trc == AVCOL_TRC_ARIB_STD_B67 ? PION_FFMPEG_TRANSFER_HLG
                                                              : PION_FFMPEG_TRANSFER_SDR;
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
    return 0;
}

int32_t pion_ffmpeg_reader_stream(int64_t h, int32_t index, int64_t *info, char *codec, char *pixel_format) {
    if (info == NULL || codec == NULL || pixel_format == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t rc = reader_stream_of(s->obj, index, info, codec, pixel_format);
    release(s);
    return rc;
}

static int32_t reader_stream_detail_of(const reader_t *r, int32_t index, int64_t *level, char *names) {
    if (index < 0 || (unsigned)index >= r->fmt->nb_streams) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    const AVCodecParameters *par = r->fmt->streams[index]->codecpar;
    *level = par->level < 0 ? PION_FFMPEG_UNKNOWN : (int64_t)par->level;
    memset(names, 0, 5 * PION_FFMPEG_NAME_CAP);
    av_strlcpy(names, clean_profile_name(par->codec_id, par->profile), PION_FFMPEG_NAME_CAP);
    if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
        if (par->color_primaries != AVCOL_PRI_UNSPECIFIED) {
            av_strlcpy(names + PION_FFMPEG_NAME_CAP, clean_color_name(av_color_primaries_name(par->color_primaries)),
                       PION_FFMPEG_NAME_CAP);
        }
        if (par->color_trc != AVCOL_TRC_UNSPECIFIED) {
            av_strlcpy(names + 2 * PION_FFMPEG_NAME_CAP, clean_color_name(av_color_transfer_name(par->color_trc)),
                       PION_FFMPEG_NAME_CAP);
        }
        if (par->color_space != AVCOL_SPC_UNSPECIFIED) {
            av_strlcpy(names + 3 * PION_FFMPEG_NAME_CAP, clean_color_name(av_color_space_name(par->color_space)),
                       PION_FFMPEG_NAME_CAP);
        }
        if (par->color_range != AVCOL_RANGE_UNSPECIFIED) {
            av_strlcpy(names + 4 * PION_FFMPEG_NAME_CAP, clean_color_name(av_color_range_name(par->color_range)),
                       PION_FFMPEG_NAME_CAP);
        }
    }
    return 0;
}

int32_t pion_ffmpeg_reader_stream_detail(int64_t h, int32_t index, int64_t *level, char *names) {
    if (level == NULL || names == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t rc = reader_stream_detail_of(s->obj, index, level, names);
    release(s);
    return rc;
}

// `text` with its NUL; what is no UTF-8 becomes U+FFFD, since files hold anything.
static void put_text(AVBPrint *to, const char *text) {
    const uint8_t *p = (const uint8_t *)text, *end = p + strlen(text);
    while (p < end) {
        const uint8_t *from = p;
        int32_t code = 0;
        if (av_utf8_decode(&code, &p, end, AV_UTF8_FLAG_ACCEPT_NON_CHARACTERS) < 0) {
            av_bprintf(to, "\xEF\xBF\xBD");
        } else {
            av_bprint_append_data(to, (const char *)from, (unsigned)(p - from));
        }
    }
    av_bprint_append_data(to, "", 1);
}

// Ends `text` and gives what is in it in a new `*out`: how long it is, or an error.
static int64_t give_text(AVBPrint *text, uint8_t **out) {
    int64_t n = text->len;
    *out = av_bprint_is_complete(text) ? malloc((size_t)n + 1) : NULL;
    if (*out == NULL) {
        n = PION_FFMPEG_E_NOMEM;
    } else {
        memcpy(*out, text->str, (size_t)n);
    }
    av_bprint_finalize(text, NULL);
    return n;
}

// Names and values in turn, each with its NUL, as give_text does.
static int64_t give_dict(const AVDictionary *from, uint8_t **out) {
    const AVDictionaryEntry *tag = NULL;
    AVBPrint text;
    av_bprint_init(&text, 0, INT32_MAX);
    while ((tag = av_dict_get(from, "", tag, AV_DICT_IGNORE_SUFFIX)) != NULL) {
        put_text(&text, tag->key);
        put_text(&text, tag->value);
    }
    return give_text(&text, out);
}

static int64_t reader_tags_of(const reader_t *r, int32_t index, uint8_t **out) {
    if (index < -1 || (index >= 0 && (unsigned)index >= r->fmt->nb_streams)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    return give_dict(index < 0 ? r->fmt->metadata : r->fmt->streams[index]->metadata, out);
}

int64_t pion_ffmpeg_reader_tags(int64_t h, int32_t index, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = reader_tags_of(s->obj, index, out);
    release(s);
    return n;
}

static int64_t reader_chapters_of(const reader_t *r, uint8_t **out) {
    int64_t n = r->fmt->nb_chapters;
    AVBPrint text;
    av_bprint_init(&text, 0, INT32_MAX);
    for (int64_t i = 0; i < n; i++) {
        const AVDictionaryEntry *title = av_dict_get(r->fmt->chapters[i]->metadata, "title", NULL, 0);
        put_text(&text, title == NULL ? "" : title->value);
    }
    size_t times = (size_t)n * 2 * sizeof(int64_t);
    *out = av_bprint_is_complete(&text) ? malloc(times + text.len + 1) : NULL;
    if (*out == NULL) {
        n = PION_FFMPEG_E_NOMEM;
    } else {
        for (int64_t i = 0; i < n; i++) {
            const AVChapter *c = r->fmt->chapters[i];
            int64_t at[2] = {near_us(c->start, c->time_base) - r->start_us, near_us(c->end, c->time_base) - r->start_us};
            at[0] = at[0] < 0 ? 0 : at[0];
            at[1] = at[1] < at[0] ? at[0] : at[1];
            memcpy(*out + (size_t)i * sizeof(at), at, sizeof(at));
        }
        memcpy(*out + times, text.str, text.len);
    }
    av_bprint_finalize(&text, NULL);
    return n;
}

int64_t pion_ffmpeg_reader_chapters(int64_t h, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = reader_chapters_of(s->obj, out);
    release(s);
    return n;
}

static int64_t reader_programs_of(const reader_t *r, uint8_t **out) {
    int64_t n = r->fmt->nb_programs;
    if (n == 0) {
        return 0;
    }
    size_t n_ints = 0;
    AVBPrint text;
    av_bprint_init(&text, 0, INT32_MAX);
    for (int64_t i = 0; i < n; i++) {
        const AVProgram *p = r->fmt->programs[i];
        size_t add = 4u + (size_t)p->nb_stream_indexes;
        if (add > SIZE_MAX / sizeof(int64_t) - 1u - n_ints) {
            av_bprint_finalize(&text, NULL);
            return PION_FFMPEG_E_NOMEM;
        }
        n_ints += add;
        const AVDictionaryEntry *tag = NULL;
        while ((tag = av_dict_get(p->metadata, "", tag, AV_DICT_IGNORE_SUFFIX)) != NULL) {
            put_text(&text, tag->key);
            put_text(&text, tag->value);
        }
    }
    size_t head = (1u + n_ints) * sizeof(int64_t);
    *out = av_bprint_is_complete(&text) && head <= SIZE_MAX - text.len - 1u ? malloc(head + text.len + 1u) : NULL;
    if (*out == NULL) {
        av_bprint_finalize(&text, NULL);
        return PION_FFMPEG_E_NOMEM;
    }
    int64_t *cells = (int64_t *)(void *)*out;
    size_t at = 0;
    cells[at++] = (int64_t)n_ints;
    for (int64_t i = 0; i < n; i++) {
        const AVProgram *p = r->fmt->programs[i];
        cells[at++] = p->id;
        cells[at++] = p->program_num;
        cells[at++] = p->nb_stream_indexes;
        for (unsigned k = 0; k < p->nb_stream_indexes; k++) {
            cells[at++] = p->stream_index[k];
        }
        int64_t n_tags = 0;
        const AVDictionaryEntry *tag = NULL;
        while ((tag = av_dict_get(p->metadata, "", tag, AV_DICT_IGNORE_SUFFIX)) != NULL) {
            n_tags++;
        }
        cells[at++] = n_tags;
    }
    memcpy(*out + head, text.str, text.len);
    av_bprint_finalize(&text, NULL);
    return n;
}

int64_t pion_ffmpeg_reader_programs(int64_t h, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = reader_programs_of(s->obj, out);
    release(s);
    return n;
}

int64_t pion_ffmpeg_reader_cover(int64_t h, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    int64_t n = 0;
    for (unsigned i = 0; i < r->fmt->nb_streams && n == 0; i++) {
        const AVPacket *picture = &r->fmt->streams[i]->attached_pic;
        if (is_cover(r->fmt->streams[i]) && picture->data != NULL && picture->size > 0) {
            *out = malloc((size_t)picture->size);
            n = *out == NULL ? PION_FFMPEG_E_NOMEM : picture->size;
            if (*out != NULL) {
                memcpy(*out, picture->data, (size_t)picture->size);
            }
        }
    }
    release(s);
    return n;
}

// An empty AVI chunk holds the preceding picture. FFmpeg may give that picture
// one tick during probing and a whole frame after a jump. Use the next nonempty
// chunk where the pictures are shown on the clock of the index, but none that has
// only the first field of a picture: the next one is shown with its second.
// Behind the last chunk come those that waited to be shown (`avi_end`).
static int64_t avi_duration(reader_t *r, AVStream *st, int64_t at, int64_t otherwise) {
    const int waited = avi_delay(r, st) > 0;
    if (st->codecpar->video_delay != 0 && !avi_reorders(r, st) && !waited) {
        return otherwise;
    }
    int i = r->avi_next;
    const AVIndexEntry *e = avformat_index_get_entry(st, i);
    if (e == NULL || e->timestamp != at) {
        i = av_index_search_timestamp(st, at, AVSEEK_FLAG_ANY);
        e = i < 0 ? NULL : avformat_index_get_entry(st, i);
        if (e == NULL ? !waited : e->timestamp != at) {
            return otherwise;
        }
    }
    const AVIndexEntry *next = NULL;
    if (e != NULL) {
        do {
            next = avformat_index_get_entry(st, ++i);
        } while (next != NULL && avi_is_half(r, st, next->timestamp));
        r->avi_next = i;
    }
    int64_t until = next != NULL ? next->timestamp : waited ? av_sat_add64(at, avi_step(r, st, at)) : at;
    return until > at ? near_us(until, st->time_base) - near_us(at, st->time_base) : otherwise;
}

// Start and duration (0 = unknown) of the decoded frame, in the caller's microseconds.
static void frame_times(reader_t *r, decoder_t *d, int64_t *pts, int64_t *dur) {
    AVStream *st = r->fmt->streams[d->index];
    const AVFrame *f = r->frame;
    *pts = d->next_us;
    if (f->best_effort_timestamp != AV_NOPTS_VALUE) {
        *pts = clamp_us(near_us(f->best_effort_timestamp, st->time_base) - r->start_us);
    }
    if (d != &r->video) {
        *dur = f->sample_rate > 0 ? av_rescale(f->nb_samples, 1000000, f->sample_rate) : 0;
    } else {
        int64_t ticks = *frame_ticks(r->frame);
        *dur = ticks > 0 ? near_us(ticks, st->time_base) : 0;
        if (*dur == 0) {
            if (d->rate.num == 0 && d->rate.den == 0) {
                d->rate = stream_frame_rate(r->fmt, st);
            }
            if (d->rate.num > 0 && d->rate.den > 0) {
                *dur = av_rescale(1000000, d->rate.den, d->rate.num);
            }
        }
        if (f->best_effort_timestamp >= 0 && is_avi(r)) {
            *dur = avi_duration(r, st, f->best_effort_timestamp, *dur);
        }
    }
    d->next_us = clamp_us(*pts + *dur);
    d->owes = OWES_NOTHING;
}

// The brightest light in the video, cd/m2; 0 = nothing tells.
static double told_peak(const reader_t *r) {
    int64_t most = r->light[PION_FFMPEG_LIGHT_MOST];
    if (most > 0 && most <= 10000) {
        return (double)most;
    }
    double peak = (double)r->light[PION_FFMPEG_LIGHT_MAX] / LIGHT_STEPS;
    return peak >= 1 ? peak : 0;
}

// How the colours of a frame are to be read, which it says itself or its stream does.
static enum AVColorTransferCharacteristic transfer_of(const reader_t *r) {
    enum AVColorTransferCharacteristic own = r->frame->color_trc;
    return own != AVCOL_TRC_UNSPECIFIED ? own : r->fmt->streams[r->video.index]->codecpar->color_trc;
}

static enum AVColorPrimaries gamut_of(const reader_t *r) {
    enum AVColorPrimaries own = r->frame->color_primaries;
    return own != AVCOL_PRI_UNSPECIFIED ? own : r->fmt->streams[r->video.index]->codecpar->color_primaries;
}

static enum AVColorSpace matrix_of(const reader_t *r) {
    enum AVColorSpace own = r->frame->colorspace;
    return !no_matrix(own) ? own : r->fmt->streams[r->video.index]->codecpar->color_space;
}

// Takes into `r->light` what the container and the frame say of it.
static void learn_light(reader_t *r) {
    if (!r->lit) {
        stream_light(r->fmt->streams[r->video.index], r->light);
        r->lit = 1;
    }
    frame_light(r->frame, r->light);
}

// Makes `r->tone` right for the frame, an HDR one. Our own loops share it, else it is for what swscale made.
static int32_t setup_tone(reader_t *r, enum AVColorTransferCharacteristic transfer) {
    double peak = transfer == AVCOL_TRC_SMPTE2084 ? told_peak(r) : 0;
    if (!tone_ready(&r->tone, transfer, gamut_of(r), peak == 0 ? HDR_PEAK : peak)) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (r->rgba != NULL) {
        rgba_tone(r->rgba, r->tone);
    }
    return 0;
}

// The step of light from 0 to 1 (`LAST_HALVING`).
static int step_of(float light) {
    uint32_t bits;
    memcpy(&bits, &light, sizeof(bits));
    return av_clip((int)(bits >> 15) - LAST_HALVING, 0, TONE_STEPS);
}

// `n` pixels of RGBA with 16 bits, in place: to SDR with 8 bits, or `deep` with 16.
static void to_sdr(const tone_t *t, uint8_t *rgba, int64_t n, int deep) {
    const float *m = t->to_709;
    int hlg = t->transfer == AVCOL_TRC_ARIB_STD_B67;
    for (int64_t i = 0; i < n; i++) {
        uint16_t px[4];
        memcpy(px, rgba + i * 8, sizeof(px));
        int ri = (px[0] + 8) >> 4, gi = (px[1] + 8) >> 4, bi = (px[2] + 8) >> 4;
        float r = t->light[ri], g = t->light[gi], b = t->light[bi], gain;
        if (hlg) {
            float shown = t->shown[step_of(0.2627f * r + 0.6780f * g + 0.0593f * b)];
            gain = shown * t->gain[step_of(FFMAX3(r, g, b) * shown * t->below_peak)];
        } else {
            gain = t->gain[FFMAX3(ri, gi, bi)];
        }
        // One gain for the three, by the brightest of them, so that no colour turns into another.
        r *= gain;
        g *= gain;
        b *= gain;
        float c[3] = {m[0] * r + m[1] * g + m[2] * b, m[3] * r + m[4] * g + m[5] * b, m[6] * r + m[7] * g + m[8] * b};
        float lo = FFMIN3(c[0], c[1], c[2]), hi = FFMAX3(c[0], c[1], c[2]);
        if (lo < 0 || hi > 1) { // more colourful than BT.709 goes: paler, as far as it must
            float y = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
            y = av_clipf(y, 0, 1);
            float keep = lo < 0 ? y / (y - lo) : 1;
            keep = hi > 1 ? FFMIN(keep, (1 - y) / (hi - y)) : keep;
            for (int k = 0; k < 3; k++) {
                c[k] = av_clipf(y + keep * (c[k] - y), 0, 1);
            }
        }
        if (deep) {
            for (int k = 0; k < 3; k++) {
                float at = c[k] * DEEP_STEPS;
                int step = FFMIN((int)at, DEEP_STEPS - 1);
                px[k] = (uint16_t)(t->deep[step] + (t->deep[step + 1] - t->deep[step]) * (at - (float)step) + 0.5f);
            }
            memcpy(rgba + i * 8, px, sizeof(px));
            continue;
        }
        for (int k = 0; k < 3; k++) {
            rgba[i * 4 + k] = t->code[(int)(c[k] * CODE_STEPS + 0.5f)];
        }
        rgba[i * 4 + 3] = (uint8_t)(px[3] >> 8);
    }
}

// In 16 bits, swscale moves the bits of a number up and leaves those below empty: white comes out as this, not as
// 65535. Limited range counts there as 8 bits, whatever the format has. RGB in planes of more than 8 bits is right,
// unless it is `scaled`.
static int white_of(enum AVPixelFormat format, int full, int scaled) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
    int bits = d == NULL ? 8 : av_clip(d->comp[0].depth, 8, 16);
    if (d != NULL && (d->flags & AV_PIX_FMT_FLAG_RGB) != 0 && (d->flags & AV_PIX_FMT_FLAG_PLANAR) != 0 && bits > 8 && !scaled) {
        return 65535;
    }
    return (is_yuv(format) || is_grey(format)) && !full ? 255 << 8 : ((1 << bits) - 1) << (16 - bits);
}

// The same for what nothing shows through. It has no limited range, and in the 8 bits of a packed format other gaps.
static int opaque_of(enum AVPixelFormat format, int scaled) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
    int packed = d != NULL && (d->flags & AV_PIX_FMT_FLAG_RGB) != 0 && (d->flags & AV_PIX_FMT_FLAG_PLANAR) == 0;
    return packed && d->comp[0].depth == 8 ? 65532 : white_of(format, 1, scaled);
}

// `n` pixels of 16 bits, in place: from 0 to `white`, and to `opaque`, they come to be from 0 to 65535.
static void stretch(uint8_t *data, int64_t n, int white, int opaque) {
    uint16_t *v = (uint16_t *)(void *)data;
    uint32_t more[4];
    for (int k = 0; k < 4; k++) {
        uint64_t top = (uint64_t)(k == 3 ? opaque : white);
        more[k] = (uint32_t)(((65535 - top) * 65536 + top / 2) / top);
    }
    for (int64_t i = 0; (more[0] | more[3]) != 0 && i < n * 4; i++) {
        uint32_t x = v[i] + ((v[i] * more[i % 4] + 32768) >> 16);
        v[i] = (uint16_t)FFMIN(x, 65535);
    }
}

static int32_t setup_sws(reader_t *r) {
    const AVFrame *f = r->frame;
    enum AVColorTransferCharacteristic transfer = transfer_of(r);
    int full = f->color_range == AVCOL_RANGE_JPEG, tone = r->to_sdr && is_hdr(transfer);
    enum AVPixelFormat format = plain_format(f->format, &full);
    int grey = is_grey(format);
    full = full || (grey && f->color_range != AVCOL_RANGE_MPEG);
    int ours = !r->deep && rgba_can(format); // the rest is swscale's
    enum AVPixelFormat out = rgba_of(r->deep || (tone && !ours));
    enum AVColorSpace matrix = matrix_or_default(matrix_of(r), f->height);
    learn_light(r);
    if ((r->deep || tone) && is_hdr(transfer) && no_matrix(matrix_of(r))) {
        matrix = AVCOL_SPC_BT2020_NCL;
    }
    int64_t w = r->want_w;
    int64_t h = r->want_h;
    if (!size_ok(f->width, f->height)) {
        return PION_FFMPEG_E_LIMIT;
    }
    int64_t own_w = f->width, own_h = f->height;
    memset(&r->turn, 0, sizeof(r->turn));
    if (r->upright) {
        shown_as(r, r->fmt->streams[r->video.index], r->frame, &own_w, &own_h, &r->turn);
    }
    if (w == 0 && h == 0) {
        w = own_w;
        h = own_h;
    } else if (w == 0) {
        w = av_rescale(h, own_w, own_h);
        w = w < 1 ? 1 : w;
    } else if (h == 0) {
        h = av_rescale(w, own_h, own_w);
        h = h < 1 ? 1 : h;
    }
    if (!size_ok(w, h)) {
        return PION_FFMPEG_E_LIMIT;
    }
    if (r->turn.swap) { // scaled first, then turned
        FFSWAP(int64_t, w, h);
    }
    int is_there = r->sws != NULL || (r->rgba != NULL && r->rgba->hdr == tone);
    if (is_there && r->sws_src_w == f->width && r->sws_src_h == f->height && r->sws_format == format &&
        r->sws_out == out && r->sws_matrix == matrix && r->sws_full == full && r->sws_w == w && r->sws_h == h) {
        return tone ? setup_tone(r, transfer) : 0;
    }
    sws_freeContext(r->sws);
    r->sws = NULL;
    apart_free(&r->apart);
    rgba_free(&r->rgba);
    r->rgba_made++; // whatever comes now, also a failure: one that is lent is of no use any more
    if (ours) {
        int threads = rgba_threads((int)w, (int)h, tone, r->threads, av_cpu_count());
#if defined(PION_FFMPEG_TESTING)
        const int wished = __atomic_load_n(&g_rgba_threads, __ATOMIC_ACQUIRE);
        threads = wished != 0 ? wished : threads;
#endif
        r->rgba = rgba_open(format, f->width, f->height, (int)w, (int)h, sws_getCoefficients(matrix), full, tone, threads);
        if (r->rgba == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
    } else {
        r->sws = NO_SCALER ? NULL
                           : apart_open(&r->apart, format, f->width, f->height, (int)w, (int)h, out,
                                        SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT);
        if (r->sws == NULL && !sws_isSupportedInput(apart_format(format))) {
            const char *name = av_get_pix_fmt_name(format);
            return why_says(AVERROR(ENOSYS),
                            "FFmpeg %s cannot convert pictures of the pixel format %s: use a newer FFmpeg, which may, or a file "
                            "with another pixel format, such as yuv420p",
                            av_version_info(), name != NULL ? name : "?");
        }
        if (r->sws == NULL) {
            return AVERROR(ENOSYS);
        }
        if (is_yuv(format) || (grey && !full)) {
            sws_setColorspaceDetails(r->sws, sws_getCoefficients(matrix), full, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0,
                                     1 << 16, 1 << 16);
        }
    }
    r->sws_src_w = f->width;
    r->sws_src_h = f->height;
    r->sws_format = format;
    r->sws_out = out;
    r->sws_matrix = matrix;
    r->sws_full = full;
    r->sws_w = (int)w;
    r->sws_h = (int)h;
    return tone ? setup_tone(r, transfer) : 0;
}

// `from`, `w` x `h` pixels, turned into `to`. In squares, so that few rows are in use at a time.
static inline void turn_pixels(const uint8_t *from, int w, int h, turn_t turn, uint8_t *to, size_t pixel) {
    int64_t row = turn.swap ? h : w, rows = turn.swap ? w : h;
    int64_t right = turn.flip_x ? -1 : 1, down = turn.flip_y ? -row : row; // where the next pixel is, and the next row
    int64_t start = (turn.flip_x ? row - 1 : 0) + (turn.flip_y ? (rows - 1) * row : 0);
    int64_t by_x = turn.swap ? down : right, by_y = turn.swap ? right : down;
    for (int top = 0; top < h; top += 16) {
        for (int left = 0; left < w; left += 16) {
            for (int y = top; y < h && y < top + 16; y++) {
                for (int x = left; x < w && x < left + 16; x++) {
                    memcpy(to + (start + y * by_y + x * by_x) * (int64_t)pixel, from + ((int64_t)y * w + x) * (int64_t)pixel,
                           pixel);
                }
            }
        }
    }
}

static void turn_picture(const uint8_t *from, int w, int h, turn_t turn, uint8_t *to, int deep) {
    if (deep) { // each with a size the compiler knows
        turn_pixels(from, w, h, turn, to, 8);
    } else {
        turn_pixels(from, w, h, turn, to, 4);
    }
}

// A picture or a block of sound on its way right into the memory of the caller. It has all it needs for that, so another
// thread may go on with the reader or the graph meanwhile, or close it.
typedef struct {
    AVFrame *frame; // sound or RGBA; with `rgba` a picture as it was decoded, or as a graph gives it
    rgba_t *rgba;   // lent by the reader; of a graph's picture its own
    turn_t turn;
    int playback_threads; // for this picture alone, zero for the usual conversion
    int64_t size;  // of what the caller gets
    int64_t owner; // the handle of the reader
    int64_t made;
} late_t;

static void late_free(late_t *l) {
    if (l != NULL) {
        av_frame_free(&l->frame);
        rgba_free(&l->rgba);
        free(l);
    }
}

static late_t *late_new(int64_t size) {
    late_t *l = calloc(1, sizeof(*l));
    AVFrame *frame = l == NULL ? NULL : av_frame_alloc();
    if (frame == NULL) {
        free(l);
        return NULL;
    }
    l->frame = frame;
    l->size = size;
    return l;
}

static int is_turned(turn_t turn) {
    return turn.swap || turn.flip_x || turn.flip_y;
}

static void yuva_convert(const rgba_t *c, const AVFrame *f, uint8_t *to);

static int late_give(const late_t *l, uint8_t *to, int64_t len) {
    const AVFrame *f = l->frame;
    if (to == NULL || len != l->size) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    // Asking for large pages on every recycled playback buffer can stall a frame under memory pressure.
    if (l->playback_threads == 0) {
        ask_for_large_pages(to, (size_t)len);
    }
    if (l->rgba != NULL && (av_pix_fmt_desc_get(f->format)->flags & AV_PIX_FMT_FLAG_ALPHA) != 0) {
        yuva_convert(l->rgba, f, to);
        return 0;
    }
    if (l->rgba != NULL) {
        const int threads = l->playback_threads ? l->playback_threads : l->rgba->threads;
        return rgba_convert(l->rgba, (const uint8_t *const *)f->data, f->linesize, f->height, l->turn, to, threads);
    }
    int deep = f->format == AV_PIX_FMT_RGBA64, row = f->width * pixel_of(deep);
    if (row == 0) {
        memcpy(to, f->data[0], (size_t)len);
    } else if (is_turned(l->turn)) {
        turn_picture(f->data[0], f->width, f->height, l->turn, to, deep);
    } else {
        av_image_copy_plane(to, row, f->data[0], f->linesize[0], row, f->height);
    }
    return 0;
}

const uint8_t *pion_ffmpeg_late_bytes(const uint8_t *late) {
    const late_t *l = (const late_t *)late;
    if (l == NULL || l->rgba != NULL || is_turned(l->turn) || l->size > (int64_t)RGBA_KEPT) {
        return NULL;
    }
    int has_gaps = l->frame->height > 1 && (int64_t)l->frame->linesize[0] * l->frame->height != l->size;
    return has_gaps ? NULL : l->frame->data[0];
}

// Has swscale make RGBA of the picture. The memory for it stays with the reader, for the next picture: the system clears each
// block that it gives, page by page, which may cost more than all that is done with the picture.
static int32_t scale_picture(reader_t *r, AVFrame *to) {
    int wide = r->sws_out == AV_PIX_FMT_RGBA64, row = r->sws_w * pixel_of(wide);
    size_t block = (size_t)row * (size_t)r->sws_h + 64u; // swscale's SIMD may write a little past a row
    if (r->blocks == NULL || r->block != block) {
        av_buffer_pool_uninit(&r->blocks);
        r->blocks = av_buffer_pool_init(block, NULL);
        r->block = block;
    }
    to->buf[0] = r->blocks == NULL ? NULL : av_buffer_pool_get(r->blocks);
    if (to->buf[0] == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    to->width = r->sws_w;
    to->height = r->sws_h;
    to->format = rgba_of(r->deep);
    to->data[0] = to->buf[0]->data;
    to->linesize[0] = r->sws_w * pixel_of(r->deep);
    uint8_t *planes[4] = {to->data[0], NULL, NULL, NULL};
    int strides[4] = {row, 0, 0, 0};
    int rc = apart_scale(&r->apart, r->sws, (const uint8_t *const *)r->frame->data, r->frame->linesize, r->frame->height,
                         planes, strides);
    if (rc != r->sws_h) {
        return status_of(rc < 0 ? rc : AVERROR_EXTERNAL);
    }
    int64_t n = (int64_t)r->sws_w * r->sws_h;
    if (wide) {
        int scaled = r->sws_w != r->sws_src_w || r->sws_h != r->sws_src_h;
        stretch(to->data[0], n, white_of(r->sws_format, r->sws_full, scaled), opaque_of(r->sws_format, scaled));
    }
    if (r->to_sdr && is_hdr(transfer_of(r))) {
        to_sdr(r->tone, to->data[0], n, r->deep);
    }
    return 0;
}

static int64_t give_video(reader_t *r, int64_t pts, int64_t dur, uint8_t **out, int64_t *info) {
    int32_t st = setup_sws(r);
    if (st != 0) {
        return st;
    }
    int64_t size = (int64_t)r->sws_w * r->sws_h * pixel_of(r->deep);
    if (size > INT32_MAX) {
        return PION_FFMPEG_E_LIMIT;
    }
    info[0] = PION_FFMPEG_KIND_VIDEO;
    info[1] = pts;
    info[2] = dur;
    info[3] = r->turn.swap ? r->sws_h : r->sws_w;
    info[4] = r->turn.swap ? r->sws_w : r->sws_h;
    late_t *l = late_new(size);
    if (l == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    st = r->sws != NULL ? scale_picture(r, l->frame) : status_of(av_frame_ref(l->frame, r->frame));
    if (st != 0) {
        late_free(l);
        return st;
    }
    FFSWAP(rgba_t *, l->rgba, r->rgba);
#if defined(__linux__) && defined(__x86_64__)
    l->playback_threads = rgba_playback_threads(l->rgba, pts, dur, r->video_skip_us);
#endif
    l->turn = r->turn;
    l->made = r->rgba_made;
    *out = (uint8_t *)l;
    return size;
}

// Converts `f` (NULL: what the resampler still holds). 0 = nothing came out yet.
static int64_t give_audio(reader_t *r, decoder_t *d, const AVFrame *f, int64_t pts, uint8_t **out, int64_t *info) {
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
        if (rc >= 0 && (d->swr == NULL || d->swr_rate != f->sample_rate || d->swr_format != f->format ||
                        av_channel_layout_compare(&in, &d->swr_in) != 0)) {
            AVChannelLayout to = {0};
            d->out_rate = r->want_rate != 0 ? r->want_rate : f->sample_rate;
            d->out_channels = r->want_channels != 0 ? r->want_channels : in.nb_channels;
            if (d->out_channels == in.nb_channels) {
                rc = av_channel_layout_copy(&to, &in);
            } else {
                av_channel_layout_default(&to, d->out_channels);
            }
            if (rc >= 0) {
                rc = new_swr(&d->swr, &to, format_of(r->want_float), d->out_rate, &in, f->format, f->sample_rate);
            }
            av_channel_layout_uninit(&to);
            av_channel_layout_uninit(&d->swr_in);
            if (rc >= 0) {
                rc = av_channel_layout_copy(&d->swr_in, &in);
            }
            d->swr_format = f->format;
            d->swr_rate = f->sample_rate;
        }
        av_channel_layout_uninit(&in);
        if (rc < 0) {
            return status_of(rc);
        }
    }
    if (d->swr == NULL) {
        return 0;
    }
    pts -= swr_get_delay(d->swr, 1000000);
#if !defined(__EMSCRIPTEN__)
    if (d->paced) {
        pts = av_rescale(d->given, 1000000, d->out_rate);
        // For the next 10 s, or until the next packet says something else.
        int over = d->out_rate * 10;
        int rc = swr_set_compensation(d->swr, (int)lrint(d->ratio * over), over);
        if (rc < 0) {
            return status_of(rc);
        }
    }
#endif
    int cap = swr_get_out_samples(d->swr, f == NULL ? 0 : f->nb_samples);
    if (cap <= 0) {
        return status_of(cap);
    }
    int64_t width = (int64_t)d->out_channels * bytes_of(r->want_float);
    if (cap * width > INT32_MAX) {
        return PION_FFMPEG_E_LIMIT;
    }
    uint8_t *pcm = malloc((size_t)(cap * width));
    if (pcm == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int n = swr_convert(d->swr, &pcm, cap, f == NULL ? NULL : (const uint8_t **)f->extended_data,
                        f == NULL ? 0 : f->nb_samples);
    if (n <= 0) {
        free(pcm);
        return status_of(n);
    }
    *out = pcm;
    info[0] = PION_FFMPEG_KIND_AUDIO;
    info[1] = pts;
    info[2] = av_rescale(n, 1000000, d->out_rate);
    info[5] = d->out_rate;
    info[6] = d->out_channels;
    info[7] = n;
    r->recording = r->n_left + d->quiet.of;
#if !defined(__EMSCRIPTEN__)
    d->given += n;
#endif
    return n * width;
}

#if !defined(__EMSCRIPTEN__)
// `n` samples of silence, which begin at `pts`.
static int64_t give_silence(const reader_t *r, const decoder_t *d, int64_t n, int64_t pts, uint8_t **out, int64_t *info) {
    int64_t size = n * d->out_channels * bytes_of(r->want_float);
    *out = calloc(1, (size_t)size);
    if (*out == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    info[0] = PION_FFMPEG_KIND_AUDIO;
    info[1] = pts;
    info[2] = av_rescale(n, 1000000, d->out_rate);
    info[5] = d->out_rate;
    info[6] = d->out_channels;
    info[7] = n;
    info[8] = d->index;
    return size;
}

// Silence where sound of a device is missing, at most a second at a time.
static int64_t give_hush(const reader_t *r, decoder_t *d, uint8_t **out, int64_t *info) {
    int64_t n = FFMIN(d->hush, d->out_rate);
    int64_t size = give_silence(r, d, n, av_rescale(d->given, 1000000, d->out_rate), out, info);
    if (size > 0) {
        d->given += n;
        d->hush -= n;
    }
    return size;
}

// The next packet of the devices into `r->pkt`, or why there is none.
static int32_t capture_next(reader_t *r) {
    for (;;) {
        int index = -1;
        int32_t st = 0;
        grabbed_t *p = capture_take(r->capture, &index, &st);
        if (p == NULL) {
            return st;
        }
        decoder_t *d = decoder_of(r, index);
        const grab_t *g = &r->capture->grabs[index];
        int channels = g->is_sound && r->want_channels == 0 ? g->par->ch_layout.nb_channels : r->want_channels;
        int rate = g->is_sound && r->want_rate == 0 ? g->par->sample_rate : r->want_rate;
        if (d == NULL || (g->is_sound && !sound_on_time(r->capture, d, g, p, rate, channels))) {
            grabbed_free(p);
            continue;
        }
        av_packet_move_ref(r->pkt, p->pkt);
        r->pkt->stream_index = index;
        r->pkt->pts = r->pkt->dts = p->at_us - r->capture->zero_us;
        r->pkt->duration = p->dur_us;
        grabbed_free(p);
        return 0;
    }
}
#endif

// Gives the picture in `r->frame`, which `fetch` has had unless it stays where it is.
static int64_t give_picture(reader_t *r, int stay, int64_t pts, int64_t dur, uint8_t **out, int64_t *info) {
    int64_t packet = packet_of(r->frame);
    int64_t recording = r->recordings[(packet > 0 ? packet : r->keep.sent) % DECODES_MOST];
    int64_t n = stay ? give_surface(r, pts, dur, out, info) : give_video(r, pts, dur, out, info);
    r->recording = n > 0 ? recording : r->recording;
    return n;
}

// The picture in `r->frame` lies before the place that was asked for, and the caller wants to hear of it. It is kept, so that he
// can have it.
static int64_t pass(reader_t *r, int64_t pts, int64_t dur, int64_t *info) {
    av_frame_free(&r->passed);
    r->passed = av_frame_alloc();
    if (r->passed == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    av_frame_move_ref(r->passed, r->frame);
    r->passed_pts = pts;
    r->passed_dur = dur;
    info[0] = PION_FFMPEG_KIND_PASSED;
    info[1] = pts;
    info[2] = dur;
    info[8] = r->video.index;
    return 1;
}

// Gives the picture that was passed last, as often as he asks before the next one is given.
static int64_t give_passed(reader_t *r, uint8_t **out, int64_t *info) {
    if (r->passed == NULL) {
        return 0;
    }
    int stay = stays(r, r->passed);
    if (stay && is_full(r)) {
        return PION_FFMPEG_E_SURFACES_HELD;
    }
    int rc = av_frame_ref(r->frame, r->passed); // empty: none waits there as long as one was passed
    if (rc < 0) {
        return status_of(rc);
    }
    info[8] = r->video.index;
    rc = stay ? 0 : fetch(r);
    int64_t n = rc >= 0           ? give_picture(r, stay, r->passed_pts, r->passed_dur, out, info)
                : leave_device(r) ? 0
                                  : status_of(rc);
    av_frame_unref(r->frame);
    return n;
}

static int can_hold_undated(const reader_t *r) {
    if (r->fmt == NULL || r->fmt->iformat == NULL || (r->fmt->iformat->flags & AVFMT_NOTIMESTAMPS) != 0) {
        return 0;
    }
#if !defined(__EMSCRIPTEN__)
    if (r->capture != NULL) {
        return 0;
    }
#endif
    return 1;
}

static int receive_frame(const reader_t *r, decoder_t *d, AVFrame *f) {
    if (d == &r->video) {
        int rc = avcodec_receive_frame(d->ctx, f);
        if (rc == 0) {
            avi_best_effort(r, d->index, f);
        }
        return rc;
    }
    return undated_receive(d->ctx, r->fmt->streams[d->index]->time_base, can_hold_undated(r), &d->undated, f);
}

// One frame of `d` if its decoder has one: its length, 0 when it needs input or is done.
static int64_t poll_decoder(reader_t *r, decoder_t *d, uint8_t **out, int64_t *info) {
    while (d->index >= 0 && !d->done) {
#if !defined(__EMSCRIPTEN__)
        if (d->hush > 0) {
            return give_hush(r, d, out, info);
        }
#endif
        int waited = d == &r->video && r->waits; // it is in `r->frame` already
        int rc = waited ? 0 : receive_frame(r, d, r->frame);
        if (rc == AVERROR(EAGAIN)) {
            return 0;
        }
        if (rc == AVERROR_EOF) {
            if (d == &r->video && !r->video_draining && r->has_last_skipped && stays(r, r->last_skipped) && is_full(r)) {
                return PION_FFMPEG_E_SURFACES_HELD; // the decoder says once more that this is its end
            }
            d->done = 1;
            info[8] = d->index;
            if (d != &r->video) {
                // Both reader_next and reader_next_sound drain here.
                if (d->rest.needed) {
                    return input_decode_err(r, r->fmt->streams[d->index], d->ctx->codec, status_of(AVERROR_INVALIDDATA));
                }
                return give_audio(r, d, NULL, d->next_us, out, info);
            }
            if (!r->video_draining && r->has_last_skipped) {
                r->has_last_skipped = 0;
                av_frame_move_ref(r->frame, r->last_skipped);
                int stay = stays(r, r->frame);
                int f_rc = stay ? 0 : fetch(r);
                int64_t n = f_rc != 0 ? 0 : give_picture(r, stay, r->last_skipped_pts, r->last_skipped_dur, out, info);
                av_frame_unref(r->frame);
                if (n > 0) {
                    if (r->video_skipped > 0) {
                        r->video_skipped--;
                    }
                    return n;
                }
            }
            return 0;
        }
        if (rc >= 0 && d == &r->video && !waited && FAILS_AT_PICTURE(r)) {
            av_frame_unref(r->frame);
            rc = AVERROR_EXTERNAL;
        }
        if (rc < 0) {
            return d == &r->video && leave_device(r) ? 0
                                                     : input_decode_err(r, r->fmt->streams[d->index], d->ctx->codec, status_of(rc));
        }
        if (d != &r->video) {
            d->rest.needed = 0;
        }
        r->waits = 0;
        if (d == &r->video && r->fetched == NULL && hw_keep_skip(&r->keep, r->frame)) {
            av_frame_unref(r->frame); // the device gave it before it failed
            continue;
        }
        kept_t *k = d == &r->video && r->fetched != NULL ? hw_keep_packet_of(&r->keep, r->frame) : NULL;
        int64_t pts = 0;
        int64_t dur = 0;
        int64_t n = 0;
        int64_t next_us = d->next_us;
        frame_times(r, d, &pts, &dur);
        // Of sound beside pictures `settle` knows it.
        d->past |= d->came && pts < next_us - 1000000 && (d == &r->video ? r->n_joined > 1 : r->video.index < 0);
        d->came = 1;
        int skip_seek = !d->past && r->skip_us != PION_FFMPEG_UNKNOWN && pts < r->skip_us && pts + dur <= r->skip_us;
        int is_step = skip_seek && r->in_steps && d == &r->video;
        if (d == &r->video && !is_step) {
            av_frame_free(&r->passed);
        }
        if (!skip_seek && d->from_us != PION_FFMPEG_UNKNOWN) {
            if (pts < d->from_us && pts + dur <= d->from_us) {
                skip_seek = 1;
                d->next_us = d->from_us;
            } else {
                d->from_us = PION_FFMPEG_UNKNOWN;
            }
        }
        // A packet skipped on the way to a seek must not make silence due from its end before the target.
        if (!skip_seek && d != &r->video && is_late(r, d, pts, dur)) {
            skip_seek = 1;
        }
        // Joined recordings (e.g. a feed or concatenated MPEG-TS) each start their clock at zero.
        // The old threshold expires here, before a single read can pass over the entire next recording.
        if ((r->feed != NULL || r->n_joined > 1) && d == &r->video && d->gave && pts < next_us - 1000000) {
            r->video_skip_us = PION_FFMPEG_UNKNOWN;
        }
        int skip_late = (!skip_seek && d == &r->video && r->video_skip_us != PION_FFMPEG_UNKNOWN &&
                         pts < r->video_skip_us && pts + dur <= r->video_skip_us);
        if (skip_late) {
            d->gave = 1;
            r->video_skipped++;
            if (r->last_skipped == NULL) {
                r->last_skipped = av_frame_alloc();
            }
            if (r->last_skipped != NULL) {
                av_frame_unref(r->last_skipped);
                av_frame_move_ref(r->last_skipped, r->frame);
                r->has_last_skipped = 1;
                r->last_skipped_pts = pts;
                r->last_skipped_dur = dur;
            }
        } else if (!skip_seek) {
            if (d == &r->video && r->has_last_skipped) {
                av_frame_unref(r->last_skipped);
                r->has_last_skipped = 0;
            }
            info[8] = d->index;
            int stay = d == &r->video && stays(r, r->frame);
            if (stay && is_full(r)) {
                d->next_us = next_us;
                r->waits = 1; // and with it all that comes behind: nothing asks for more before it is given
                return PION_FFMPEG_E_SURFACES_HELD;
            }
            rc = d != &r->video || stay ? 0 : fetch(r);
            if (rc < 0 && leave_device(r)) {
                d->next_us = next_us; // the picture comes once more
                return 0;
            }
            n = rc < 0             ? status_of(rc)
                : d != &r->video ? give_audio(r, d, r->frame, pts, out, info)
                                   : give_picture(r, stay, pts, dur, out, info);
            if (n > 0) {
                d->gave = 1;
            }
        }
        if (is_step) {
            n = pass(r, pts, dur, info);
        }
        av_frame_unref(r->frame);
        if (n >= 0 && r->fetched != NULL) {
            hw_keep_shown(&r->keep, k);
        }
        if (n != 0) {
            return n;
        }
    }
    return 0;
}

// Why there is no more behind a read that answered `rc`, whatever the demuxer makes of it: an end, or a packet that is
// cut short. 0 = nothing is wrong.
static int32_t lost_in(reader_t *r, int rc) {
#if !defined(__EMSCRIPTEN__)
    if (r->lost == 0 && rc == AVERROR_EOF && r->net != NULL) {
        if (r->fmt->pb != NULL && r->fmt->pb->error < 0 && r->fmt->pb->error != AVERROR_EOF) {
            r->lost = status_of(r->fmt->pb->error); // the connection broke, which many demuxers take for the end
        } else if (r->net->astray != 0) {
            r->lost = status_of(r->net->astray);
        }
    }
#endif
    (void)rc;
    return r->lost;
}

// Whether `pkt` is the very first one of the stream of `d`. That is the first to come by, unless a seek may have passed over it.
// From then on it is known by its place in the file and its time together, both as the demuxer gives them: a page of Ogg is one
// place for all its packets, and with HLS the places begin anew behind each seek. When it comes is not asked: a beginning may
// be as long as a packet, and then the second one starts where the sound does.
static int first_packet(const reader_t *r, first_sound_t *d, const AVPacket *pkt) {
    if (!d->met && r->went != WENT_ELSEWHERE) {
        d->met = 1;
        if (r->mov_rewind && r->went == WENT_NOWHERE) {
            // MOV reports this delay only on a seek by the individual tracks.
            size_t n = 0;
            const uint8_t *skip = av_packet_get_side_data(pkt, AV_PKT_DATA_SKIP_SAMPLES, &n);
            if (skip != NULL && n >= 10 && AV_RL32(skip) > 0 && AV_RL32(skip) <= INT_MAX) {
                d->delay = (int)AV_RL32(skip);
            }
        }
        d->pos = pkt->pos;
        d->pts = pkt->pts;
        return 1;
    }
    return d->met && pkt->pts != AV_NOPTS_VALUE && pkt->pts == d->pts && pkt->pos == d->pos;
}

static int is_first(const reader_t *r, decoder_t *d, const AVPacket *pkt) {
    return first_packet(r, &d->first, pkt);
}

#include "pion_ffmpeg_rest.h"

// Back at the first packet there is no earlier one to decode. A flush
// can leave overlap or noise from the last cut, even here at the start.
static int avi_restart_sound(const reader_t *r, const AVCodecContext *ctx) {
    if ((ctx->codec_id != AV_CODEC_ID_AAC && ctx->codec_id != AV_CODEC_ID_AC3) || !is_avi(r)) {
        return 0;
    }
#if LIBAVCODEC_VERSION_MAJOR >= 60
    return ctx->frame_num > 0;
#else
    return ctx->frame_number > 0;
#endif
}

// Gives a packet of sound to its decoder. The first one of the stream says what an encoder put before the beginning, which is
// no sound of the film: FFmpeg's demuxers mostly say it only when they read the file for the first time, or not at all.
// Whoever reads by itself, as the browser's engine, has to come by here.
static int send_sound(reader_t *r, decoder_t *d, AVPacket *pkt) {
    int first = is_first(r, d, pkt);
    int rc = first ? give_delay(pkt, d->first.delay) : 0;
    size_t size = 0;
    const uint8_t *skip = av_packet_get_side_data(pkt, AV_PKT_DATA_SKIP_SAMPLES, &size);
    if (skip != NULL && size >= 10 && AV_RL32(skip) != 0) {
        d->owes = OWES_HERE; // and nothing of what it owed before
    } else if (d->owes == OWES_ELSEWHERE || (first && avi_restart_sound(r, d->ctx))) {
        // A skip count can be longer than a packet: a flush keeps what is left of it.
        AVCodecContext *c = NULL;
        if (new_decoder(r, r->fmt->streams[d->index], 0, &c, &d->first.delay) != 0) {
            avcodec_free_context(&c);
            return AVERROR(ENOMEM); // it did open before
        }
        avcodec_free_context(&d->ctx);
        undated_reset(&d->undated);
        d->ctx = c;
        d->owes = OWES_NOTHING;
    }
    if (rc < 0) {
        return rc;
    }
    shift_piece(pkt, &d->rest);
    rc = send_piece(r, d->ctx, pkt, &d->rest, d->past ? PION_FFMPEG_UNKNOWN : r->skip_us);
    return rc > 0 ? 0 : rc;
}

static int64_t reader_next(reader_t *r, uint8_t **out, int64_t *info) {
    if (r->video.index < 0 && r->audio[0].index < 0) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    for (;;) {
        int64_t n = poll_decoder(r, &r->video, out, info);
        int over = r->video.index < 0 || r->video.done;
        for (int i = 0; i < r->n_audio && n == 0; i++) {
            n = poll_sound(r, &r->audio[i], out, info);
            over = over && (r->audio[i].index < 0 || r->audio[i].done);
        }
        if (n != 0) {
            return n;
        }
        if (r->keep.catching) {
            int more = r->keep.next < r->keep.n;
            int rc = 0;
            if (more) {
                kept_t *k = &r->keep.at[r->keep.next];
                rc = hw_keep_send(r->video.ctx, k->pkt, r->keep.first + r->keep.next++);
                hw_keep_free_pkt(&r->keep, k); // but what it has shown is still to be left out
            } else {
                rc = r->eof || r->video_draining ? avcodec_send_packet(r->video.ctx, NULL) : 0;
                r->keep.catching = 0;
            }
            if (rc < 0) {
                return status_of(rc);
            }
            continue;
        }
        int waited = 0, rc = 0;
        if (r->video_draining) {
            if (!r->video.done) {
                return AVERROR_BUG;
            }
            flush_decoder(r->video.ctx, r->frame);
            hw_keep_reset(&r->keep);
            r->video.done = 0;
            r->video_draining = 0;
            reset_video_edit_jump(r);
            r->seek_fresh = 1;
            r->seek_dropped = 0;
            r->seek_key_pts = AV_NOPTS_VALUE;
            av_packet_move_ref(r->pkt, r->edit_pkt);
            waited = 1; // `film_on` already ran when this packet was first read
        } else {
            if (r->eof) {
                // Told to drain, a decoder only ever has a frame or its end.
#if !defined(__EMSCRIPTEN__)
                if (over && breaks_off(r, PION_FFMPEG_UNKNOWN)) {
                    return cut_says(r, NULL);
                }
#endif
                return over ? 0 : AVERROR_BUG;
            }
            waited = take_aside(r, r->pkt);
#if !defined(__EMSCRIPTEN__)
            if (r->capture != NULL) {
                rc = r->lost == 0 ? capture_next(r) : 0;
                if (rc != 0 && rc != AVERROR_EOF) { // which is that of `capture_end`
                    r->lost = rc;
                }
            } else
#endif
            if (!waited) {
                rc = r->ended ? AVERROR_EOF : read_whole(r, r->pkt);
            }
            if (!waited && lost_in(r, rc) != 0) { // what waited came before that
                av_packet_unref(r->pkt);
                return r->lost;
            }
            if (rc == AVERROR_EOF) {
                r->eof = 1;
                for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
                    decoder_t *d = decoder_of(r, (int)i);
                    if (d != NULL && avcodec_send_packet(d->ctx, NULL) < 0 && d == &r->video) {
                        leave_device(r); // else the decoder says itself what is wrong, once asked for a picture
                    }
                }
                continue;
            }
            if (rc < 0) {
                return status_of(rc);
            }
        }
        decoder_t *d = decoder_of(r, r->pkt->stream_index);
        int32_t kept = 0;
        if (d == &r->video && !waited) {
            film_on(r, r->pkt);
        }
        if (d == &r->video && is_video_edit_jump(r, r->pkt)) {
#if defined(PION_FFMPEG_TESTING)
            r->video_edit_flushes++;
#endif
            rc = avcodec_send_packet(r->video.ctx, NULL);
            if (rc < 0 && !leave_device(r)) {
                av_packet_unref(r->pkt);
                return input_decode_err(r, r->fmt->streams[d->index], d->ctx->codec, status_of(rc));
            }
            av_packet_move_ref(r->edit_pkt, r->pkt);
            r->video_draining = 1;
            continue;
        }
        if (d == &r->video && r->seek_fresh) {
            const AVCodecParameters *par = r->fmt->streams[r->video.index]->codecpar;
            if ((r->pkt->flags & AV_PKT_FLAG_KEY) != 0) {
                r->seek_fresh = 0;
                r->seek_dropped = 0;
                // A B-picture before the keyframe lacks its earlier reference. If it comes last, some MPEG-4
                // decoders give the keyframe once more with the time of that B-picture (FFmpeg 6 and 7).
                if (par->codec_id == AV_CODEC_ID_MPEG4) {
                    r->seek_key_pts = r->pkt->pts;
                } else if (uses_videotoolbox(r) && par->codec_id == AV_CODEC_ID_H264 && !is_clean_break(par, r->pkt)) {
                    r->seek_key_pts = r->pkt->pts;
                    if (r->vt_dirty) {
                        reopen_hw_video(r);
                    }
                }
            } else if (uses_videotoolbox(r) && par->codec_id == AV_CODEC_ID_H264) {
                if (r->seek_dropped < SEEK_KEY_WAIT_MAX) {
                    r->seek_dropped++;
                    av_packet_unref(r->pkt);
                    continue;
                }
                r->seek_fresh = 0;
                r->seek_dropped = 0;
            }
        } else if (d == &r->video && r->seek_key_pts != AV_NOPTS_VALUE) {
            if ((r->pkt->flags & AV_PKT_FLAG_KEY) != 0) {
                r->seek_key_pts = AV_NOPTS_VALUE;
            } else if (r->pkt->pts != AV_NOPTS_VALUE && r->pkt->pts < r->seek_key_pts) {
                av_packet_unref(r->pkt);
                continue;
            }
        }
        if (d == &r->video) {
            note_video_edit_pkt(r, r->pkt);
            r->keep.sent++;
            r->recordings[r->keep.sent % DECODES_MOST] = (int32_t)(intptr_t)r->pkt->opaque;
            r->vt_dirty = 1;
            r->unfit = r->unfit || (r->from_corner && begins_inside(r->fmt->streams[d->index]->codecpar, r->pkt));
            kept = r->fetched != NULL ? hw_keep_add(&r->keep, r->pkt, r->keep.sent) : 0;
            rc = kept == 0 && r->unfit && leave_device(r) ? 0 : hw_keep_send(r->video.ctx, r->pkt, r->keep.sent);
        } else if (d != NULL) {
            rc = settle(r, d, r->pkt, 1);
            rc = rc < 0 ? rc : send_sound(r, d, r->pkt);
        }
        av_packet_unref(r->pkt);
        if (d == &r->video && FAILS_AT_PACKET(r)) {
            rc = AVERROR_EXTERNAL;
        }
        if (kept != 0 || (rc < 0 && !(d == &r->video && leave_device(r)))) {
            return kept != 0 ? kept
                             : input_decode_err(r, d != NULL ? r->fmt->streams[d->index] : NULL,
                                                d != NULL && d->ctx != NULL ? d->ctx->codec : NULL, status_of(rc));
        }
    }
}

// What the caller takes: every picture as RGBA; one that stayed where it is too; the same, and word of each that is passed on
// the way to a place; the last of those.
enum { AS_RGBA, AS_IT_LIES, IN_STEPS, THE_PASSED };

static int64_t reader_next_as(int64_t h, uint8_t **out, int64_t *info, int how) {
    if (out == NULL || info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    memset(info, 0, (how == AS_RGBA ? 9 : 11) * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    NET_ENTER(r);
    r->may_stay = how != AS_RGBA;
    r->in_steps = how == IN_STEPS;
    int64_t n = how == THE_PASSED ? give_passed(r, out, info) : reader_next(r, out, info);
    int is_picture = n > 0 && info[0] == PION_FFMPEG_KIND_VIDEO, stayed = is_picture && info[5] == 1;
    if (is_picture && !stayed) {
        ((late_t *)*out)->owner = h;
    }
    NET_LOOK(r);
    int64_t st = NET_LEAVE(r, n);
    release(s);
    if (n > 0 && st < 0) { // out of a place where this reader may not read
        if (stayed) {
            surface_drop(*out);
        } else if (is_picture) {
            late_free((late_t *)*out);
        } else {
            free(*out);
        }
        *out = NULL;
        return st;
    }
    return stayed ? surface_out(out, info) : st; // that takes the lock of the table, so not before `release`
}

int64_t pion_ffmpeg_reader_next_late(int64_t h, uint8_t **out, int64_t *info) {
    return reader_next_as(h, out, info, AS_RGBA);
}

int32_t pion_ffmpeg_reader_picture(int64_t h, uint8_t *picture, uint8_t *to, int64_t len) {
    late_t *l = (late_t *)picture;
    if (l == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int rc = late_give(l, to, len);
    av_frame_free(&l->frame); // the decoder may use its memory again
    // Only a converter goes back to the reader. Without one nobody waits here for another thread that reads on.
    pion_ffmpeg_slot_t *s = l->rgba == NULL ? NULL : acquire(h, PION_FFMPEG_SLOT_READER);
    if (s != NULL) {
        reader_t *r = s->obj;
        if (l->owner == h && r->rgba_made == l->made && r->rgba == NULL && r->sws == NULL) {
            FFSWAP(rgba_t *, r->rgba, l->rgba);
        }
        release(s);
    }
    late_free(l);
    return status_of(rc);
}

// What is on its way in `*out`, `n` bytes, into a block of its own.
static int64_t late_now(int64_t h, uint8_t **out, int64_t n) {
    uint8_t *late = *out;
    *out = malloc((size_t)n);
    int32_t st = pion_ffmpeg_reader_picture(h, late, *out, n);
    if (*out != NULL && st == 0) {
        return n;
    }
    st = *out == NULL ? PION_FFMPEG_E_NOMEM : st;
    free(*out);
    *out = NULL;
    return st;
}

int64_t pion_ffmpeg_reader_next(int64_t h, uint8_t **out, int64_t *info) {
    int64_t n = pion_ffmpeg_reader_next_late(h, out, info);
    return n > 0 && info[0] == PION_FFMPEG_KIND_VIDEO ? late_now(h, out, n) : n;
}

int32_t pion_ffmpeg_reader_hardware(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    int by_chip = r->by_device && (r->video.ctx == NULL || chip_decodes(r->video.ctx));
    release(s);
    return by_chip;
}

#if defined(PION_FFMPEG_TESTING)
int64_t pion_ffmpeg_test_sent(int64_t h) { // how many packets of pictures the decoder has got
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    int64_t n = s != NULL ? ((const reader_t *)s->obj)->keep.sent : 0;
    if (s != NULL) {
        release(s);
    }
    return n;
}

int pion_ffmpeg_test_has_device(int64_t h) { // 2 = one that says where a picture begins
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    const reader_t *r = s != NULL ? s->obj : NULL;
    int has = r == NULL || r->fetched == NULL ? 0 : r->from_corner ? 1 : 2;
    if (s != NULL) {
        release(s);
    }
    return has;
}

int pion_ffmpeg_test_in_order(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return -1;
    }
    reader_t *r = s->obj;
    int in = r->video.index >= 0 ? has_order(r, r->fmt->streams[r->video.index]) : 0;
    release(s);
    return in;
}

int pion_ffmpeg_test_edit_flushes(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return -1;
    }
    reader_t *r = s->obj;
    int n = r->video_edit_flushes;
    release(s);
    return n;
}
#endif

#define WMA_LOSES_US  150000              // for so long the decoders of WMA give nothing behind a jump: up to three frames
#define LOOK_US       1000000             // sound is waited for until the pictures have gone on by this much, ...
#define LOOK_LESS_US  400000              // ... or only by this, where it cannot have gone by: some have it in blocks as long
#define LOOK_USUAL_US 300000              // so far ahead lies the sound of many a film, which has several of its packets in one block
#define LOOK_TIMES    4                   // so often it is looked for farther back
#define LOOK_VAINLY   3                   // and so often in vain, by one reader
#define LOOK_PICTURES 256                 // so many an encoder may keep, and give out one behind the other once the film is over
#define LOOK_IN_VAIN  (INT64_C(8) << 20)  // so much may be read for sound that is sought far back, and is not there
#define LOOK_BYTES    (INT64_C(32) << 20) // what is kept of the packets seen, all together

#if defined(PION_FFMPEG_TESTING)
static _Thread_local int64_t t_look_bytes = LOOK_BYTES;
void pion_ffmpeg_test_look_bytes(int64_t n) { t_look_bytes = n > 0 ? n : LOOK_BYTES; }
#define LOOK_MAX t_look_bytes
#else
#define LOOK_MAX LOOK_BYTES
#endif

// The reader goes elsewhere: what it kept for the place where it was is of no use any more.
static void forget_place(reader_t *r) {
    hw_keep_reset(&r->keep);
    forget_aside(r);
    if (r->edit_pkt != NULL) {
        av_packet_unref(r->edit_pkt);
    }
    r->video_draining = 0;
    reset_video_edit_jump(r);
    av_frame_free(&r->passed);
    if (r->waits) {
        av_frame_unref(r->frame);
        r->waits = 0;
    }
}

// Whether sound of this stream is read, by a decoder or for a copy.
static int reads_sound(const reader_t *r, int index) {
    return r->fmt->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && !is_unread(r, index);
}

// Whether something is lost of this stream where FFmpeg goes by another one: sound, or a further video that a copy reads.
static int goes_along(const reader_t *r, int index) {
    const AVStream *st = r->fmt->streams[index];
    return reads_sound(r, index) || (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !is_cover(st) && !is_unread(r, index));
}

// Whether FLAC is read out of an Ogg. Behind a jump FFmpeg gives all of its first page the time that it was asked for, and goes by
// such times later on. So nothing can be told from what comes, and whatever else is read or tried leads the next jumps to other
// places: there a jump goes as it always did.
static int is_mistimed(const reader_t *r) {
    int is = 0;
    for (unsigned i = 0; is_container(r, "ogg") && i < r->fmt->nb_streams; i++) {
        is |= r->fmt->streams[i]->codecpar->codec_id == AV_CODEC_ID_FLAC && reads_sound(r, (int)i);
    }
    return is;
}

static int inspect_needs_first(const struct inspect *in, uint64_t sounds);
static void inspect_meet_first(struct inspect *in, const AVPacket *pkt);

// Comes before every seek of a reader. That throws away what FFmpeg read when it opened the input, and with it the first
// packets of the sound, which nobody would know again behind it: so they are looked for there, and no further. As long as
// FFmpeg has some left, `pb` stays where it is; that of HLS always does. They tell as well how the file has its sound.
static void before_seek(reader_t *r) {
    forget_seen(r);
    int64_t at = r->fmt->pb != NULL ? avio_tell(r->fmt->pb) : 0;
    for (int n = 0; r->went == WENT_NOWHERE && n < 1000; n++) {
        int unmet = r->mov_rewind < 0 || (r->fmt->pb != NULL && !is_container(r, "mov") && !is_mistimed(r));
        for (int i = 0; i < r->n_audio; i++) {
            unmet |= r->audio[i].index >= 0 && (r->audio[i].first.delay > 0 || r->mov_rewind) && !r->audio[i].first.met;
        }
        if (!unmet && r->inspecting != NULL) {
            unmet = inspect_needs_first(r->inspecting, UINT64_MAX);
        }
        if (!unmet || (r->fmt->pb != NULL && avio_tell(r->fmt->pb) != at) || read_bare(r, r->pkt) < 0) {
            break;
        }
        if (r->inspecting != NULL) {
            inspect_meet_first(r->inspecting, r->pkt);
        } else {
            decoder_t *d = decoder_of(r, r->pkt->stream_index);
            if (d != NULL) {
                is_first(r, d, r->pkt);
            }
        }
        av_packet_unref(r->pkt);
    }
    if (r->went == WENT_NOWHERE && r->ahead_us == PION_FFMPEG_UNKNOWN && r->sound_us > FFMAX(r->base_us, r->start_us) + LOOK_US) {
        r->ahead_us = LOOK_FAR_US; // sound alone, for all that came of the file: who knows how much more
    }
    for (int i = 0; i < r->n_audio; i++) {
        r->audio[i].owes = r->audio[i].owes == OWES_NOTHING ? OWES_NOTHING : OWES_ELSEWHERE;
        int rate = r->audio[i].rest.count < 0 || r->audio[i].rest.rate == 0
                       ? (r->audio[i].ctx != NULL ? r->audio[i].ctx->sample_rate : 0)
                       : r->audio[i].rest.rate;
        r->audio[i].rest = (sound_rest_t){.rate = rate};
    }
    r->went = WENT_ELSEWHERE;
}

// Goes by the stream that FFmpeg chooses for that, or by another one where `go_to` found that to be over.
static int demux_seek(reader_t *r, int64_t ts) {
    int own = r->goes_by < 0 || r->goes_by == av_find_default_stream_index(r->fmt);
    ts = own ? ts : av_rescale_q(ts, AV_TIME_BASE_Q, r->fmt->streams[r->goes_by]->time_base);
    forget_end(r);
    COUNT_SEEK();
    return avformat_seek_file(r->fmt, own ? -1 : r->goes_by, INT64_MIN, ts, ts, 0);
}

// Matroska seeks by one stream, `base` (that of the pictures, or else the first sound): for any time before its first
// keyframe to that one, and it passes over what the file has before it. So the stream whose first keyframe lies there first
// has to lead the way to the beginning, and of those in one cluster the one that begins first: then nothing is passed over. The
// index may know nothing of a sound that lies before that one. So a stream that nobody reads leads, if it lies there earlier
// still and begins no later than any of the others.
static AVStream *first_in_file(reader_t *r, AVStream *base) {
    AVStream *lead = base;
    int64_t first_us = first_key_us(base);
    for (int n = 0; n < 2; n++) {
        for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
            AVStream *st = r->fmt->streams[i];
            const AVIndexEntry *its = avformat_index_get_entry(st, 0), *best = avformat_index_get_entry(lead, 0);
            const int is_read = goes_along(r, (int)i);
            if (its == NULL || (n == 0 && !is_read) || (n == 1 && (is_read || first_key_us(st) > first_us))) {
                continue;
            }
            if (best == NULL || its->pos < best->pos || (its->pos == best->pos && first_key_us(st) < first_key_us(lead))) {
                lead = st;
            }
            first_us = FFMIN(first_us, first_key_us(st));
        }
    }
    return lead;
}

// MP4 and MOV seek by one stream too, and send each other one to the time of the packet that this one goes to: what it has
// before that is passed over. So here the stream leads whose index starts first, as the demuxer compares them.
static AVStream *first_in_time(reader_t *r, AVStream *base) {
    AVStream *lead = base;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        const AVIndexEntry *its = goes_along(r, (int)i) ? avformat_index_get_entry(st, 0) : NULL, *best = avformat_index_get_entry(lead, 0);
        if (its != NULL && (best == NULL || av_compare_ts(its->timestamp, st->time_base, best->timestamp, lead->time_base) < 0)) {
            lead = st;
        }
    }
    return lead;
}

// Matroska Cues record raw block timestamps without subtracting CodecDelay, while packets from `matroska_parse_block`
// have it subtracted. For an audio track with CodecDelay first met through Cues, seeking by its own first index entry
// sets `skip_to_timecode` to the raw cue timestamp and skips its first block. Seeking via another stream's nearest
// keyframe index entry strictly before `e0->timestamp - pad_us` at or before that cluster avoids skipping `lead`'s
// first block across all FFmpeg versions (including 5.1, where `skip_to_timecode` also filters other streams).
static int matroska_before(reader_t *r, AVStream *lead) {
    const AVIndexEntry *e0 = avformat_index_get_entry(lead, 0);
    if (e0 == NULL || e0->pos < 0 || e0->timestamp == AV_NOPTS_VALUE || lead->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
        return -1;
    }
    int64_t pad = lead->codecpar->initial_padding;
    if (pad <= 0 && lead->codecpar->codec_id == AV_CODEC_ID_OPUS) {
        pad = 3840; // worst-case Opus pre-skip (80 ms at 48 kHz) if initial_padding is unset
    }
    if (pad <= 0) {
        return -1;
    }
    int rate = lead->codecpar->sample_rate > 0 ? lead->codecpar->sample_rate : 48000;
    int64_t ticks = lead->time_base.num > 0 && lead->time_base.den > 0
                        ? av_rescale_q_rnd(pad, (AVRational){1, rate}, lead->time_base, AV_ROUND_UP) + 1
                        : 0;
    int64_t pad_us = av_clip64(ticks > 0 ? near_us(ticks, lead->time_base)
                                         : av_rescale_q_rnd(pad, (AVRational){1, rate}, AV_TIME_BASE_Q, AV_ROUND_UP),
                               0, LOOK_FAR_US);
    int64_t limit_us = av_sat_sub64(near_us(e0->timestamp, lead->time_base), pad_us);
    int best_s = -1;
    int64_t best_pos = -1, best_ts = 0;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        if ((int)i == lead->index) {
            continue;
        }
        AVStream *st = r->fmt->streams[i];
        int n = avformat_index_get_entries_count(st);
        for (int k = 0; k < n; k++) {
            const AVIndexEntry *e = avformat_index_get_entry(st, k);
            if (e->pos >= 0 && e->pos <= e0->pos && e->pos > best_pos &&
                (e->flags & AVINDEX_KEYFRAME) != 0 && e->timestamp != AV_NOPTS_VALUE &&
                near_us(e->timestamp, st->time_base) < limit_us) {
                best_pos = e->pos;
                best_s = (int)i;
                best_ts = e->timestamp;
            }
        }
    }
    return best_s < 0 ? -1 : avformat_seek_file(r->fmt, best_s, INT64_MIN, best_ts, best_ts, AVSEEK_FLAG_ANY);
}

#if !defined(__EMSCRIPTEN__)
// The ordinary seek set the sound clocks. Reset those of the pictures too, then go
// to the first packet in demux order. MOV can move all packet cursors together
// there without searching each track for a possibly ambiguous timestamp. But of
// the clocks it then resets only that of the stream it goes by: so go by each video once.
static int rewind_edits(reader_t *r) {
    void *opts = r->fmt->priv_data;
    int64_t saved;
    if (opts == NULL || av_opt_get_int(opts, "seek_streams_individually", 0, &saved) < 0 ||
        av_opt_set_int(opts, "seek_streams_individually", 0, 0) < 0) {
        return 0;
    }
    int rc = 0, first = r->mov_rewind - 1;
    for (int i = 0; rc >= 0 && i < (int)r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        if (i != first && st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !is_unread(r, i) && avformat_index_get_entry(st, 0) != NULL) {
            rc = avformat_seek_file(r->fmt, i, INT64_MIN, INT64_MIN / 2, INT64_MIN / 2, 0);
        }
    }
    rc = rc < 0 ? rc : avformat_seek_file(r->fmt, first, INT64_MIN, INT64_MIN / 2, INT64_MIN / 2, 0);
    av_opt_set_int(opts, "seek_streams_individually", saved, 0);
    return rc;
}
#endif

// Goes by the index of a sound to what an AVI has at `us`. <0: none has begun by then. One without a packet is not asked: FFmpeg
// would read the whole file for it.
static int avi_by_sound(reader_t *r, int64_t us) {
    int rc = -1;
    for (unsigned i = 0; rc < 0 && r->lost == 0 && i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        if (!reads_sound(r, (int)i) || avformat_index_get_entry(st, 0) == NULL) {
            continue;
        }
        int64_t tick = av_rescale_q_rnd(us, AV_TIME_BASE_Q, st->time_base, AV_ROUND_DOWN);
        COUNT_SEEK();
        rc = avformat_seek_file(r->fmt, (int)i, INT64_MIN, tick, tick, AVSEEK_FLAG_ANY);
    }
    return rc;
}

// When the first chunk of a stream of an AVI comes. The index counts the bytes of a sound whose header says how large a sample is,
// which is then the block of its codec, as in PCM.
static int64_t avi_begins_us(AVStream *st) {
    const AVIndexEntry *first = avformat_index_get_entry(st, 0), *next = avformat_index_get_entry(st, 1);
    int block = next != NULL && next->timestamp - first->timestamp == first->size ? FFMAX(st->codecpar->block_align, 1) : 1;
    return near_us(first->timestamp / block, st->time_base);
}

// The beginning of an AVI whose default stream begins later than that, or behind empty chunks, or has no keyframe first. Its
// index leads to nothing before the first keyframe, and behind a jump to a byte the demuxer counts on from where it was. So go
// by whatever begins first, to its first chunk. <0: the usual way leads to the beginning.
static int avi_beginning(reader_t *r, AVStream *base) {
    const AVIndexEntry *first = avformat_index_get_entry(base, 0);
    if (first == NULL || ((first->flags & AVINDEX_KEYFRAME) != 0 && avi_begins_us(base) <= r->start_us)) {
        return -1;
    }
    AVStream *lead = base;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        if (reads_sound(r, (int)i) && avformat_index_get_entry(st, 0) != NULL && avi_begins_us(st) < avi_begins_us(lead)) {
            lead = st;
        }
    }
    COUNT_SEEK();
    return avformat_seek_file(r->fmt, lead->index, 0, 0, INT64_MAX, AVSEEK_FLAG_ANY);
}

// Goes back to where the reader was when it was opened, so that all comes again that came then: sound may begin long before
// the pictures, by which most demuxers go. `base` is the stream that FFmpeg goes by. <0 = no way there is known, or nothing
// is lost by the usual one, as nothing else is read. In ASF and AVI no other way is right even then: behind a jump to a byte
// its demuxer goes on as if it were still within the packet where it was. In an MP4 or MOV of several edits that one may lead
// into a later edit.
static int to_beginning(reader_t *r, AVStream *base) {
    int matroska = is_container(r, "matroska"), mov = is_container(r, "mov"), asf = is_container(r, "asf"), avi = is_avi(r);
    int rc = -1, any = asf || avi;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        any |= goes_along(r, (int)i) && (reads_sound(r, (int)i) || base == NULL || (int)i != base->index);
    }
    if (base == NULL || (!any && !mov)) {
        return rc;
    }
    forget_end(r);
    if (matroska || mov) { // a time before all of its index is that of its first entry
        AVStream *lead = matroska ? first_in_file(r, base) : first_in_time(r, base);
        rc = matroska ? matroska_before(r, lead) : -1;
        if (rc < 0 && avformat_index_get_entry(lead, 0) != NULL) {
            rc = avformat_seek_file(r->fmt, lead->index, INT64_MIN, INT64_MIN / 2, INT64_MIN / 2, 0);
#if !defined(__EMSCRIPTEN__)
            if (rc >= 0 && r->mov_rewind > 0 && skips_edits(r, lead)) {
                rc = rewind_edits(r);
            }
#endif
        }
    } else if (asf) { // its 0 is the first byte behind the header, whatever the stream
        rc = avformat_seek_file(r->fmt, base->index, INT64_MIN, 0, 0, 0);
    } else if (avi && (base->index == r->video.index || r->video.index < 0)) {
        rc = avi_beginning(r, base);
    } else if ((is_container(r, "mpeg") || is_container(r, "nut") || (is_container(r, "ogg") && !is_mistimed(r))) && r->fmt->pb != NULL &&
               (r->fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0 && avio_size(r->fmt->pb) > 0) { // else FFmpeg stays, and says nothing
        rc = avformat_seek_file(r->fmt, -1, 0, 0, 0, AVSEEK_FLAG_BYTE);
    }
    r->went = rc < 0 ? WENT_ELSEWHERE : WENT_BACK;
    return rc;
}

// Whether `ts` is no later than the beginning of `base`. Of a stream that FFmpeg did not meet when it opened the file,
// `start_time` is that of the file, and only an index tells: where the file has one, for elsewhere FFmpeg keeps what it came by.
// In an MP4 or MOV with edits a later group can need references dated before the first one.
// Seeking by video before its first packet can skip all the sound up to that packet.
static int is_early(reader_t *r, AVStream *base, int64_t ts) {
    if (is_container(r, "mov") && !has_order(r, base)) {
        if (first_in_time(r, base) == base) {
            return 0;
        }
        const AVIndexEntry *first = avformat_index_get_entry(base, 0);
        if (first != NULL && first->timestamp != AV_NOPTS_VALUE) {
            return ts < near_us(first->timestamp, base->time_base);
        }
        return base->start_time != AV_NOPTS_VALUE && ts < near_us(base->start_time, base->time_base);
    }
    int64_t first = is_container(r, "matroska") || is_container(r, "mov") ? first_key_us(base) : INT64_MAX;
    return (base->start_time != AV_NOPTS_VALUE && ts <= near_us(base->start_time, base->time_base)) || (first != INT64_MAX && ts <= first);
}

typedef struct { // what there is from a place in the file on
    int whole;       // `seen` has all of it that was read: nobody has to go there again
    int64_t pos;     // where the first packet of all lies. <0 = none came, or none says so
    int64_t at_us;   // when the first packet comes of the stream that FFmpeg goes by. UNKNOWN = none did
    int64_t key_ts;  // the first keyframe of the pictures, in their ticks (AV_NOPTS_VALUE = none, or it has no time), ...
    int64_t key_dts; // ... when it is decoded, ...
    int64_t key_pos; // ... and its place in the file
    uint64_t late;   // the sounds of which some is missing, ...
    uint64_t left;   // ... those among them of which none came at all, or none that is heard, ...
    uint64_t sought; // ... and those whose missing part may lie before this place:
    int lacks;       // that is more than usual, so that it is worth to go back
    int64_t late_us; // so much is it, of all together, ...
    int64_t back_us; // ... and so far before this place lies the farthest
    int none;        // nothing at all came of the pictures (only where they are looked for by themselves)
    int ended;       // the file is over before all came that was looked for
    int64_t bytes;   // so much was read
} sight_t;

static int is_wma(enum AVCodecID id) {
    return id == AV_CODEC_ID_WMAV1 || id == AV_CODEC_ID_WMAV2 || id == AV_CODEC_ID_WMAPRO || id == AV_CODEC_ID_WMAVOICE || id == AV_CODEC_ID_WMALOSSLESS;
}

static int64_t lasts_us(const AVPacket *pkt, const AVStream *st) {
    return pkt->duration > 0 ? near_us(pkt->duration, st->time_base) : 100000; // FLAC has the longest of the usual ones
}

// How much is missing before `pkt`, the first that comes of a stream of sound, of what is heard from `heard` on. Of WMA, where a
// packet may last for most of a second, some has to come well before that (`WMA_LOSES_US`). `leads`: FFmpeg went by this one, to
// there.
static int64_t late_by(const reader_t *r, const AVPacket *pkt, int64_t heard, int leads) {
    const AVStream *st = r->fmt->streams[pkt->stream_index];
    int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    int64_t begins = st->start_time == AV_NOPTS_VALUE ? INT64_MIN : near_us(st->start_time, st->time_base);
    int64_t early = !is_wma(st->codecpar->codec_id) ? 0 : leads ? WMA_LOSES_US : FFMAX(lasts_us(pkt, st), WMA_LOSES_US);
    return ts == AV_NOPTS_VALUE ? 0 : FFMAX(near_us(ts, st->time_base) - FFMAX(begins, heard - early), 0);
}

// How long after `heard` this sound begins: what FFmpeg knows of that from the opening. <= 0: it has begun, or nobody knows.
static int64_t begins_in(const AVStream *st, int64_t heard) {
    return st->start_time == AV_NOPTS_VALUE ? 0 : near_us(st->start_time, st->time_base) - heard;
}

// Whether the file was seen to have sound so far ahead that this one, heard from `heard` on, goes by before the pictures of `at_us`.
static int is_ahead(const reader_t *r, const AVStream *st, int64_t at_us, int64_t heard) {
    int64_t due = heard + FFMAX(begins_in(st, heard), is_wma(st->codecpar->codec_id) ? -WMA_LOSES_US : 0);
    return at_us != PION_FFMPEG_UNKNOWN && r->ahead_us > due - at_us + 30000;
}

static int is_in_vain(const reader_t *r, int index, int64_t heard) { return index < 64 && heard >= r->vain_us[index]; }
static int is_empty(const reader_t *r, int index) { return index < 64 && r->vain_us[index] == INT64_MIN; }

// Whether it is worth to look farther back for this sound, of which none came. Not where that was in vain from an earlier time on,
// or for one that begins as soon; and nowhere any more once it was in vain `LOOK_VAINLY` times, or whoever goes backwards through a
// film whose sound ended early would pay for it at each jump.
static int is_sought(const reader_t *r, int index, int64_t heard) {
    int64_t in = begins_in(r->fmt->streams[index], heard);
    return index < 64 && r->vains[index] < LOOK_VAINLY && (in <= 0 ? !is_in_vain(r, index, heard) : in < r->soon_us);
}

// Nobody looks farther back for these sounds any more where they are heard from here on: none is there. That one had not begun
// yet says nothing of what comes behind its beginning, only that the file has its sound less far ahead.
static void give_up(reader_t *r, uint64_t sounds, int64_t heard) {
    for (unsigned i = 0; i < 64 && i < r->fmt->nb_streams; i++) {
        if ((sounds & stream_bit((int)i)) == 0) {
            continue;
        }
        int64_t in = begins_in(r->fmt->streams[i], heard);
        if (in > 0) {
            r->soon_us = FFMIN(r->soon_us, in);
        } else {
            r->vain_us[i] = FFMIN(r->vain_us[i], heard);
        }
    }
}

// Which of these sounds, of which none came where the pictures begin at `at_us`, may have gone by there: those that the file was
// seen to have so far ahead. But that may come to change on the way, so whatever was seen, what has begun by then, or is soon to
// begin, is looked for until that was in vain; behind that place no more. A film whose sound ends early, or pauses, has none
// behind many a jump, and to look for it behind each would cost several times the jump. That one is over is never taken from
// FFmpeg: of a sound that it did not meet at the opening it gives the time at which the file ends, and in an MPEG-TS too early.
static uint64_t may_lie_before(const reader_t *r, uint64_t missing, int64_t at_us, int64_t heard) {
    uint64_t may = 0;
    for (unsigned i = 0; missing != 0 && i < r->fmt->nb_streams; i++) {
        const uint64_t bit = missing & stream_bit((int)i);
        may |= bit != 0 && (is_sought(r, (int)i, heard) || is_ahead(r, r->fmt->streams[i], at_us, heard)) ? bit : 0;
    }
    return may;
}

// Reads from where the demuxer is, and keeps what comes, until `st` (if any) has given a keyframe and each sound that is read has
// begun, if they are to be `heard` from some time on (UNKNOWN: they are not). A `base` of which none comes is over, since FFmpeg
// went by its packets; not so in an FLV, whose index is that of the pictures for the sound too. 0 = that keyframe is not due by
// `limit`. `before`: what was seen from a place farther on, whose missing sounds are looked for here, until it is known as well how
// far before `base` they lie. Of one of which none came there some has to come that is heard, or this is only the last of it.
static int look(reader_t *r, const AVStream *base, const AVStream *st, int64_t limit, int64_t heard, const sight_t *before, sight_t *s) {
    *s = (sight_t){.whole = 1, .pos = -1, .at_us = PION_FFMPEG_UNKNOWN, .key_ts = AV_NOPTS_VALUE, .key_dts = AV_NOPTS_VALUE, .key_pos = -1, .none = 1};
    uint64_t left = 0, met = 0; // MP4 and MOV find each stream its own place
    int is_told = heard != PION_FFMPEG_UNKNOWN && !is_container(r, "mov") && !is_mistimed(r);
    for (unsigned i = 0; is_told && i < r->fmt->nb_streams; i++) {
        int is_read = reads_sound(r, (int)i) && !is_empty(r, (int)i);
        left |= is_read ? (before == NULL ? UINT64_MAX : before->sought) & stream_bit((int)i) : 0;
    }
    int begun = st == NULL, hidden = 0, delayed = 0, over = 0, first = -1, by_sound = reads_sound(r, base->index);
    int64_t from = PION_FFMPEG_UNKNOWN;     // the wait for the sound began here
    int64_t first_us = PION_FFMPEG_UNKNOWN; // of `first`, the stream that came first of all
    int64_t wait_us = before == NULL && is_in_vain(r, base->index, heard) ? LOOK_US : LOOK_FAR_US; // for `base`, if that is sound
    const uint64_t own = stream_bit(base->index);
    uint64_t odd = 0;                       // of these more is missing than usual
    int64_t late[64] = {0}, back[64] = {0}; // so much of each, and so far before what came that lies
    int pictures = 0;                       // of `base`, since the wait for the sound began
    // That is known (`lead_us`) once `base` goes on behind some of them: what was looked for lies so far before it, and only then
    // is it told whether as much as a packet is as usual.
    for (int undated = 0; !over && (!begun || left != 0 || (r->lead_us == PION_FFMPEG_UNKNOWN && ((before == NULL ? s->late & ~odd : before->sought) & ~own) != 0));) {
        AVPacket *pkt = r->pkt;
        if (read_next(r, pkt) < 0) {
            s->whole = 0;
            s->ended = 1;
            break;
        }
        s->pos = s->pos < 0 ? pkt->pos : s->pos;
        s->bytes += pkt->size;
        const AVStream *of = r->fmt->streams[pkt->stream_index];
        int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts, dts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : ts;
        int64_t now = dts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : near_us(dts, of->time_base);
        s->none &= of != st;
        if (r->alone == 1 && !begun && of != st && now > av_sat_add64(limit, LOOK_FAR_US)) {
            av_packet_unref(pkt);
            return 0;
        }
        if (delayed && of == st) {
            // B pictures (PTS = DTS) can precede the keyframe on screen.
            if (now > limit) {
                av_packet_unref(pkt);
                return 0;
            }
            begun = pkt->pts != pkt->dts;
            delayed = !begun;
        } else if (hidden && of == st) { // that keyframe is the right one only if a picture is shown behind it by then
            // An earlier B picture may need the previous group. Keep looking for
            // a picture this group can show before giving up on the hidden key.
            begun = (pkt->flags & AV_PKT_FLAG_DISCARD) == 0 && ts != AV_NOPTS_VALUE && ts >= s->key_ts &&
                    near_us(ts, of->time_base) <= limit;
            if (!begun && now > limit) {
                av_packet_unref(pkt);
                return 0;
            }
            hidden = !begun;
        } else if (!begun && of == st && (pkt->flags & AV_PKT_FLAG_KEY) != 0 && !is_half(r, pkt)) { // one that is cut short is none
            s->key_ts = ts;
            const int is_dated = avi_delay(r, of) > 0;
            s->key_dts = is_dated ? avi_began(r, r->fmt->streams[pkt->stream_index], pkt) : dts;
            s->key_pos = pkt->pos;
            // Nothing is shown before the first picture of an AVI, though that may be later than the film begins.
            const int is_first = s->key_dts <= 0 && is_dated;
            if (ts != AV_NOPTS_VALUE && near_us(ts, of->time_base) > limit && !is_first) {
                av_packet_unref(pkt);
                return 0;
            }
            hidden = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
            delayed = !hidden && pkt->pts == AV_NOPTS_VALUE && dts > 0 && avi_reorders(r, of);
            begun = !hidden && !delayed;
        }
        if (of == base) {
            s->at_us = s->at_us == PION_FFMPEG_UNKNOWN ? now : s->at_us;
            from = begun && from == PION_FFMPEG_UNKNOWN ? now : from;
            pictures += begun;
        }
        const uint64_t bit = left & stream_bit(pkt->stream_index);
        const int64_t lasts = lasts_us(pkt, of);
        if ((bit & ~met) != 0) { // the first of this one
            const int64_t by = late_by(r, pkt, heard, of == base);
            met |= bit;
            late[pkt->stream_index] = by;
            back[pkt->stream_index] = by + 2 * FFMAX(lasts, 100000);
            s->late |= by > 0 ? bit : 0;
            // As much as a packet is usual, as with the `ffmpeg` command: that one began before the keyframe. Not so of WMA.
            odd |= by > (is_wma(of->codecpar->codec_id) ? 0 : av_clip64(lasts, 30000, 100000)) ? bit : 0;
        }
        int is_heard = before == NULL || (bit & before->left) == 0 || ts == AV_NOPTS_VALUE || near_us(ts, of->time_base) + lasts > heard;
        left &= is_heard ? ~bit : UINT64_MAX;
        if (first < 0 && now != PION_FFMPEG_UNKNOWN) {
            first = pkt->stream_index;
            first_us = now;
        }
        undated += begun && now == PION_FFMPEG_UNKNOWN;
        if (by_sound && from == PION_FFMPEG_UNKNOWN) { // that comes with the first ones, if at all
            over = begun && (undated > 1000 || (pkt->stream_index == first && now > first_us + wait_us));
        } else {
            int long_way = before != NULL || from == PION_FFMPEG_UNKNOWN || may_lie_before(r, left, s->at_us, heard) != 0;
            int64_t behind = r->ahead_us == PION_FFMPEG_UNKNOWN ? 0 : av_clip64(-r->ahead_us, 0, LOOK_FAR_US); // all sound lies so far after `base`
            int64_t until = (long_way ? FFMAX(from, heard) + LOOK_US : from + LOOK_LESS_US) + behind;
            over = begun && (undated > 1000 || now > until + (of == base ? 0 : LOOK_FAR_US)) && (!r->far_back || !s->whole || pictures > LOOK_PICTURES);
        }
        if (delayed && !s->whole) {
            av_packet_unref(pkt);
            return 0;
        }
        if (s->whole && !is_left_out(r, pkt)) {
            r->seen.bytes += (int64_t)pkt->size + COPY_HELD_EACH;
            s->whole = r->seen.bytes <= LOOK_MAX && (pkt->flags & AV_PKT_FLAG_CORRUPT) == 0 && put_last(&r->seen, pkt) == 0;
        }
        av_packet_unref(pkt);
    }
    if (!begun) {
        return 0;
    }
    const uint64_t gone = s->at_us == PION_FFMPEG_UNKNOWN && !is_container(r, "flv") ? own : 0;
    give_up(r, by_sound && heard != PION_FFMPEG_UNKNOWN ? gone : 0, heard);
    odd |= r->lead_us > LOOK_USUAL_US ? s->late & ~own : 0; // nor where the file has its sound farther ahead than the usual ones
    s->left = left & ~gone;
    s->late |= s->left;
    s->sought = before != NULL ? s->late : (s->late & ~s->left) | may_lie_before(r, s->left, s->at_us, heard);
    s->lacks = (s->sought & (odd | s->left)) != 0;
    const int64_t reach = r->far_back ? FAR_US : LOOK_FAR_US;
    for (int i = 0; i < 64; i++) {
        const uint64_t bit = s->sought & stream_bit(i);
        if ((bit & s->left) != 0) { // nothing says how far: what was seen of the film so far is no measure for the rest of it
            s->late_us = av_sat_add64(s->late_us, reach + 1); // whatever comes is better
            s->back_us = FFMAX(s->back_us, LOOK_FAR_US);
            if (r->far_back && s->ended && s->at_us != PION_FFMPEG_UNKNOWN && r->fmt->duration > 0) { // the sound before it goes on to the end of the film
                s->back_us = FFMAX(s->back_us, av_sat_sub64(av_sat_add64(r->start_us, r->fmt->duration), s->at_us));
            }
        } else if (bit != 0) {
            s->late_us = av_sat_add64(s->late_us, FFMIN(late[i], reach));
            s->back_us = FFMAX(s->back_us, FFMIN(back[i], reach));
        }
    }
    return 1;
}

// The first place in the file, as near as there is a way. Each tag of an FLV says its time, so there the first byte will do.
static int to_first(reader_t *r, AVStream *base) {
    int rc = to_beginning(r, base);
    if (rc < 0 && is_container(r, "flv")) {
        forget_end(r);
        rc = avformat_seek_file(r->fmt, -1, 0, 0, 0, AVSEEK_FLAG_BYTE);
    }
    return rc >= 0 ? rc : demux_seek(r, r->start_us);
}

// From here on the pictures of `st` are left out until the keyframe that was found first.
static void pass_until(reader_t *r, const AVStream *st, const sight_t *key) {
    r->passes = st != NULL && key->key_ts != AV_NOPTS_VALUE;
    r->key_of = st != NULL ? st->index : -1;
    r->key_ts = key->key_ts;
    r->key_pos = key->key_pos;
}

// Goes to `to` once more, where `s` was seen from; the pictures of `st` (if any) are left out until `key`. In Ogg that time may lead
// to a place farther on by now, since FFmpeg keeps where each packet lay that it has read, by its time, and goes by that. So a page
// that begins before a pause and ends behind it stands there with a time before the pause; but whoever begins with that page gets
// times from behind it, by which FFmpeg passes it over at first. To the time of the packet that `base` had first the way is the same
// as ever. That is for where another packet comes first than did before: the last page of a sound gets the time that was asked for.
static int seek_again(reader_t *r, int64_t to, const AVStream *st, const sight_t *key, const sight_t *s) {
    int rc = demux_seek(r, to);
    pass_until(r, st, key);
    if (rc < 0 || (r->fmt->iformat->flags & AVFMT_GENERIC_INDEX) == 0 || s->at_us == PION_FFMPEG_UNKNOWN || read_next(r, r->pkt) < 0) {
        return rc;
    }
    int same = r->pkt->pos == s->pos;
    int kept = is_left_out(r, r->pkt) || ((r->pkt->flags & AV_PKT_FLAG_CORRUPT) == 0 && put_last(&r->seen, r->pkt) == 0);
    av_packet_unref(r->pkt);
    if (!same || !kept) {
        rc = demux_seek(r, same ? to : FFMIN(to, s->at_us));
        pass_until(r, st, key);
    }
    return rc;
}

// Whether the sound of an AVI has to begin at `sound`, before the keyframe `key` of `st`, which a jump to `to` leads to.
static int avi_is_short(const AVStream *st, int64_t sound, int64_t to, const sight_t *key) {
    return sound < to && key->key_dts != AV_NOPTS_VALUE && near_us(key->key_dts, st->time_base) > sound;
}

// Then goes to `sound`. The index of an AVI has every chunk: go to the picture there, keyframe or not. Those before `key` are left
// out, or a whole group would be decoded for a cut that begins with a keyframe. Before the first picture only the sound knows the
// way. What `look` saw is gone behind the first jump: where none leads back, go to `to` once more.
static int avi_go_back(reader_t *r, AVStream *st, int64_t sound, int64_t to, const sight_t *key) {
    int64_t tick = av_rescale_q(sound, AV_TIME_BASE_Q, st->time_base);
    forget_end(r);
    r->went = WENT_ELSEWHERE;
    COUNT_SEEK();
    int rc = avformat_seek_file(r->fmt, st->index, INT64_MIN, tick, tick, AVSEEK_FLAG_ANY);
    rc = rc < 0 && r->lost == 0 ? avi_by_sound(r, sound) : rc;
    rc = rc < 0 && r->lost == 0 ? to_beginning(r, st) : rc;
    rc = rc < 0 && r->lost == 0 ? demux_seek(r, to) : rc;
    if (rc >= 0) {
        pass_until(r, st, key);
    }
    return rc;
}

// `go_to` found the pictures at `to`, but in the file some of the sound lies before them, in many a WMV by seconds: `s` says
// how much. Goes back until all of that is there, or no more comes. The pictures begin where they did. In an AVI the sound that is
// there may still have to begin at `sound`.
static int go_back(reader_t *r, AVStream *base, AVStream *st, int64_t to, int64_t heard, int64_t sound, sight_t s) {
    const sight_t key = s;
    int64_t best = to, by = s.back_us, bytes = 0;
    int first = 0, here = 1, last = 0; // `best` is the first place in the file; the demuxer is there; nothing lies farther back
    for (int n = 0; n < (r->far_back ? 4 : 1) * LOOK_TIMES && s.late_us > 0 && !last; n++) {
        // An Opus track can begin too late to be known at open. A packet after
        // a pause then looks like its first. Use the whole reach of the last
        // try to let the Matroska index tell of an earlier one.
        if (n + 1 == LOOK_TIMES && r->inspecting != NULL && is_container(r, "matroska") && inspect_needs_first(r->inspecting, s.sought)) {
            by = LOOK_FAR_US;
        }
        int64_t next = (s.at_us == PION_FFMPEG_UNKNOWN ? best : FFMIN(best, s.at_us)) - by;
        int start = next <= r->start_us || is_early(r, base, next);
        here = 0;
        if (!start && demux_seek(r, next) < 0) { // as some do for a time before their first keyframe
            if (next > r->start_us + LOOK_FAR_US) {
                break;
            }
            start = 1;
        }
        if (start && to_first(r, base) < 0) {
            break;
        }
        pass_until(r, st, &key);
        sight_t now;
        look(r, base, NULL, 0, heard, &s, &now);
        bytes += now.bytes;
        const int better = now.late_us < s.late_us || (r->far_back && now.ended);
        last = start || (r->far_back ? !better && bytes > LOOK_IN_VAIN : by == LOOK_FAR_US);
        if (better) {
            s = now;
            best = next;
            by = s.back_us;
            first = start;
            here = 1;
        } else {
            by = FFMIN(by, FAR_US / 4) * 4; // some files have the sound and the pictures in turns, seconds of each
            by = r->far_back ? by : FFMIN(by, LOOK_FAR_US);
        }
    }
    const uint64_t none = key.sought & key.left & s.left; // a gap, or they are over
    give_up(r, none, heard);
    for (int i = 0; i < 64; i++) {
        r->vains[i] += (none & stream_bit(i)) != 0 && r->vains[i] < LOOK_VAINLY;
    }
    if (!first && st != NULL && avi_is_short(st, sound, best, &key)) {
        return avi_go_back(r, st, sound, best, &key);
    }
    int rc = 0;
    if (!here || !s.whole) {
        rc = first ? to_first(r, base) : seek_again(r, best, best != to ? st : NULL, &key, &s);
        if (first) {
            pass_until(r, st, &key);
        }
    }
    r->went = first ? r->went : WENT_ELSEWHERE;
    return rc;
}

// Whether `base`, by which FFmpeg went to `ts`, is over: then it went to the last packet of that, wherever the file has it. In an
// MPEG-TS from FFmpeg that is at the end of the file, or else it may be an hour before `ts`.
static int leads_astray(const sight_t *s, const AVStream *base, int64_t ts) {
    return (s->left & stream_bit(base->index)) == 0 && (s->at_us == PION_FFMPEG_UNKNOWN || s->at_us < ts - LOOK_FAR_US);
}

// Goes to `ts` by one of `sounds`, if possible by none of `left`. NULL = there is no way by any. To learn that one has no packet
// FFmpeg reads the whole file, so that is remembered, unless it only came to an error.
static AVStream *go_by(reader_t *r, uint64_t sounds, uint64_t left, int64_t ts) {
    for (int n = 0; n < 2; n++) {
        const uint64_t these = n == 0 ? sounds & ~left : sounds & left;
        for (int i = 0; i < 64 && i < (int)r->fmt->nb_streams; i++) {
            AVStream *st = r->fmt->streams[i];
            if ((these & stream_bit(i)) == 0) {
                continue;
            }
            r->goes_by = i;
            if (demux_seek(r, ts) >= 0) {
                return st;
            }
            if (avformat_index_get_entries_count(st) == 0 && r->fmt->pb != NULL && r->fmt->pb->error == 0) {
                r->vain_us[i] = INT64_MIN;
            }
        }
    }
    return NULL;
}

// Sends FFmpeg to the keyframe of entry `i` in the index of an MP4. It gets the time of the last picture before the next one: from
// that it takes off what the first picture has between when it is decoded and when it is shown, in some films twice, and in an
// HEVC it passes over a keyframe that is shown later than what is left.
static int to_entry(reader_t *r, AVStream *st, int i) {
    int n = avformat_index_get_entries_count(st);
    while (i + 1 < n && (avformat_index_get_entry(st, i + 1)->flags & AVINDEX_KEYFRAME) == 0) {
        i++;
    }
    int64_t ts = avformat_index_get_entry(st, i)->timestamp;
    forget_end(r);
    COUNT_SEEK();
    return avformat_seek_file(r->fmt, st->index, INT64_MIN, ts, ts, 0);
}

// The index of an MP4 says when each picture is decoded, not when it is shown, and what lies between the two FFmpeg takes from
// the first one, for all. Where a keyframe has less, as in a film that was trimmed and not encoded anew, it goes to the one
// before for a time just behind it, and all from there on is decoded for nothing; where one has more, since pictures shown
// before it refer to it, it goes to that one for their times. So once `s` says what lies where it went, and `due` whether that is
// shown by `limit`, look at the next one, or at the one before. 1 = the demuxer is there, and reading goes on from it.
static int go_nearer(reader_t *r, AVStream *st, int64_t limit, int due, sight_t *s) {
    if (s->key_dts == AV_NOPTS_VALUE || (due && s->key_ts == AV_NOPTS_VALUE)) {
        return 0;
    }
    int64_t by = av_sat_sub64(s->key_dts, 1); // where it is decoded that is looked for, or shortly before
    if (due) {
        by = av_sat_sub64(av_rescale_q(limit, AV_TIME_BASE_Q, st->time_base), av_sat_sub64(s->key_ts, s->key_dts));
    }
    int i = av_index_search_timestamp(st, by, AVSEEK_FLAG_BACKWARD);
    if (i < 0 || (due && avformat_index_get_entry(st, i)->timestamp <= s->key_dts)) {
        return 0;
    }
    s->whole = 0; // the demuxer leaves that place
    sight_t now;
    int there = to_entry(r, st, i) >= 0 && look(r, st, st, limit, PION_FFMPEG_UNKNOWN, NULL, &now);
    return there && (now.whole || to_entry(r, st, i) >= 0);
}

// Some sound decoders need packets from before a jump even when the first packet has the right time.
// MP3 may borrow bytes from a number of preceding frames at low bit rates. Leave time for Opus to
// converge, and for the other codecs to have the overlap or filter history of the preceding frame.
static int audio_preroll_us(const reader_t *r, enum AVCodecID id) {
    switch (id) {
    case AV_CODEC_ID_MP3:
    case AV_CODEC_ID_OPUS:
        return 400000;
    case AV_CODEC_ID_VORBIS:
        // In Ogg, seeking back by one more page can give the last page the wrong time.
        return is_container(r, "matroska") ? 150000 : 0;
    case AV_CODEC_ID_AAC:
    case AV_CODEC_ID_AAC_LATM:
    case AV_CODEC_ID_MP2:
    case AV_CODEC_ID_AC3:
    case AV_CODEC_ID_DTS:
    case AV_CODEC_ID_EAC3:
        return 150000;
    default:
        return 0;
    }
}

// Where the sound of an AVI has to begin for what is `heard`. It picks the sound packet nearest the picture it
// goes to. Allow half a packet for rounding and one before the cut for the overlap or filter history.
// MP2 and AC-3 can lie across the chunks. Then the first packets are pieces of frames, which take room too.
static int64_t avi_seek_us(const reader_t *r, const AVStream *video, int64_t ts, int64_t heard) {
    int64_t before = ts;
    for (int i = 0; i < r->n_audio; i++) {
        AVCodecContext *ctx = r->audio[i].ctx;
        if (ctx == NULL || ctx->sample_rate <= 0 ||
            (ctx->codec_id != AV_CODEC_ID_AAC && ctx->codec_id != AV_CODEC_ID_MP2 && ctx->codec_id != AV_CODEC_ID_AC3 &&
             ctx->codec_id != AV_CODEC_ID_MP3)) {
            continue;
        }
        if (ctx->codec_id == AV_CODEC_ID_MP3) { // a packet can hold on to what up to nine before it have left
            before = FFMIN(before, av_sat_sub64(heard, audio_preroll_us(r, ctx->codec_id)));
            continue;
        }
        int samples = ctx->frame_size;
        if (samples <= 0) {
            samples = ctx->codec_id == AV_CODEC_ID_AAC ? 1024 : av_get_audio_frame_duration(ctx, 0);
        }
        int64_t lead = av_rescale_rnd(samples, 3 * AV_TIME_BASE / 2, ctx->sample_rate, AV_ROUND_UP);
        lead = may_split_sound(r, ctx->codec_id) ? FFMAX(lead, audio_preroll_us(r, ctx->codec_id)) : lead;
        before = FFMIN(before, av_sat_sub64(heard, lead));
    }
    if (before == ts) {
        return ts;
    }
    if (before <= r->start_us) {
        return r->start_us;
    }
    // Otherwise rounding to the nearest video tick can use up the overlap.
    int64_t tick = av_rescale_q_rnd(before, AV_TIME_BASE_Q, video->time_base, AV_ROUND_DOWN);
    return FFMAX(r->start_us, near_us(tick, video->time_base));
}

// Puts the demuxer where all that is shown at `ts` can be decoded, and all that is heard from `heard` on is still to come
// (UNKNOWN: only pictures are wanted). That is the beginning if `ts` is no later than where the stream begins that FFmpeg goes
// by, else a keyframe. The reader then drops what comes too early. Containers without an index (MPEG-TS) seek to some packet
// near `ts`, often past the keyframe: look what comes, and go further back until it fits, at last to the beginning. So it is
// with the sound of ASF, whose index leads to pictures alone, wanted or not. Whoever reads behind this does so by `read_on`.
static int go_to(reader_t *r, int64_t ts, int64_t heard) {
    r->goes_by = NOT_ASKED; // another one may have led the way before
    before_seek(r);
    int index = av_find_default_stream_index(r->fmt), hears = heard != PION_FFMPEG_UNKNOWN;
    r->goes_by = index;
    AVStream *base = index < 0 ? NULL : r->fmt->streams[index];
    // Where FFmpeg goes by sound it may land in a frame of it. Leave room to catch the first whole frame well before
    // `heard`, as for WMA, whose decoder needs several. A program stream can give a whole pack of pieces at once.
    if (hears && base != NULL && reads_sound(r, index)) {
        const decoder_t *bd = decoder_of(r, index);
        enum AVCodecID cid = bd != NULL && bd->ctx != NULL ? bd->ctx->codec_id : base->codecpar->codec_id;
        int lead = is_wma(cid) || may_split_sound(r, cid) ? (program_stream(r) ? LOOK_LESS_US : WMA_LOSES_US) : 0;
        if (r->video.index < 0 && bd != NULL && bd->ctx != NULL && r->inspecting == NULL) {
            // FFmpeg seeks by one stream, but all the selected sounds have to start together.
            for (int i = 0; i < r->n_audio; i++) {
                const AVCodecContext *ctx = r->audio[i].ctx;
                if (ctx != NULL) {
                    lead = FFMAX(lead, audio_preroll_us(r, ctx->codec_id));
                }
            }
        }
        if (lead > 0) {
            ts = FFMAX(ts - lead, FFMIN(ts, r->start_us));
        }
    }
    int64_t limit = ts, sound = INT64_MAX;
    if (hears && base != NULL && index == r->video.index && is_avi(r)) {
        sound = avi_seek_us(r, base, ts, heard);
    }
    int there = base != NULL && is_container(r, "matroska") && first_key_us(base) == INT64_MAX;
    int rc = there ? demux_seek(r, ts) : -1; // reads the file's index, or looks for what was not met yet
    if (hears && base != NULL && is_early(r, base, ts)) {
        int first = to_beginning(r, base);
        if (first >= 0) {
            return first;
        }
        there = 0;
    }
    AVStream *st = r->video.index >= 0 ? r->fmt->streams[r->video.index] : is_container(r, "asf") ? base : NULL;
    sight_t s = {.whole = 1}; // where no jump succeeds nobody looks
    if (st == NULL) {
        rc = there ? rc : demux_seek(r, ts); // never twice to one place: that may read the whole file
        if (rc < 0) {
            return hears && to_beginning(r, base) >= 0 ? 0 : rc;
        }
        if (!hears || base == NULL) {
            return rc;
        }
        look(r, base, NULL, 0, heard, NULL, &s); // FFmpeg went by one sound, or by pictures that nobody wants
        uint64_t others = leads_astray(&s, base, ts) ? s.late & ~stream_bit(index) : 0;
        if (others != 0) {
            give_up(r, stream_bit(index), heard);
            base = go_by(r, others, s.left, ts);
            if (base == NULL) {
                r->goes_by = index;
                return demux_seek(r, ts);
            }
            look(r, base, NULL, 0, heard, NULL, &s);
        }
        return s.lacks ? go_back(r, base, NULL, ts, heard, sound, s) : s.whole ? rc : seek_again(r, ts, NULL, &s, &s);
    }
    if (st->start_time != AV_NOPTS_VALUE) {
        int64_t first = near_us(st->start_time, st->time_base);
        limit = first > limit ? first : limit; // before the first picture, that one is meant
    }
    for (int64_t back = r->alone == 2 ? LOOK_FAR_US : 0;; back = back == 0 ? 1000000 : back * 2) {
        int at_start = back >= ts - r->start_us;
        int64_t to = at_start ? r->start_us : ts - back;
        rc = there && to == ts ? rc : demux_seek(r, to);
        there = 0;
        int due = rc >= 0 && look(r, base, st, limit, heard, NULL, &s);
        if (rc >= 0 && !due && back == 0 && !at_start && r->lost == 0 && s.key_dts > 0 && base == st &&
            (avi_reorders(r, st) || avi_delay(r, st) > 0)) {
            // Ask for the group just before this key, however short the groups are.
            to = FFMAX(r->start_us, near_us(s.key_dts - 1, st->time_base));
            rc = demux_seek(r, to);
            due = rc >= 0 && look(r, base, st, limit, heard, NULL, &s);
        }
        if (rc >= 0 && r->lost == 0 && has_order(r, st) && go_nearer(r, st, limit, due, &s)) { // (and FFmpeg finds the sound its own place)
            r->went = WENT_ELSEWHERE;
            return 0;
        }
        if (r->lost != 0) { // what lies farther back does not come either
            return rc;
        }
        if (due) {
            r->went = WENT_ELSEWHERE;
            if (s.lacks) {
                return go_back(r, base, st, to, heard, sound, s);
            }
            return avi_is_short(st, sound, to, &s) ? avi_go_back(r, st, sound, to, &s) : s.whole ? 0 : seek_again(r, to, NULL, &s, &s);
        }
        if (r->alone && s.none && rc >= 0) { // a video that is over, or not yet there: that is known once this holds for ten seconds
            if (at_start || (back >= LOOK_FAR_US && r->alone == 1)) {
                return AVERROR_EOF;
            }
            back = r->alone == 1 ? LOOK_FAR_US / 2 : FAR_US / 2;
        }
        if (at_start) {
            break;
        }
    }
    rc = hears || is_container(r, "asf") || is_container(r, "mov") || is_avi(r) ? to_beginning(r, base) : -1;
    if (rc < 0 && (r->fmt->iformat->flags & AVFMT_NO_BYTE_SEEK) == 0) {
        if (is_container(r, "matroska")) { // behind a jump to a byte it goes on where it was, unless it has just jumped by itself
            (void)demux_seek(r, r->start_us);
        }
        forget_end(r);
        rc = avformat_seek_file(r->fmt, -1, 0, 0, 0, AVSEEK_FLAG_BYTE);
    }
    return rc >= 0 ? rc : demux_seek(r, r->start_us);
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
    if (r->bitmaps != NULL) {
        int32_t st = seek_bitmaps(r, s, pos_us);
        release(s);
        return st;
    }
    if (r->capture != NULL) {
        release(s);
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (r->parts != NULL) { // these only go on
        pass_over(r, pos_us); // and the packets already read are kept
        r->skip_us = pos_us;
        r->video_skip_us = PION_FFMPEG_UNKNOWN;
        int32_t lost = r->lost;
        release(s);
        return lost;
    }
    NET_ENTER(r);
    int rc = go_to(r, pos_us + r->start_us, pos_us + r->start_us);
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        decoder_t *d = decoder_of(r, (int)i);
        if (d != NULL) {
            flush_decoder(d->ctx, r->frame);
            undated_reset(&d->undated);
            swr_free(&d->swr); // drops the samples it holds
            d->done = 0;
            d->gave = d->came = d->past = 0;
            d->from_us = PION_FFMPEG_UNKNOWN;
            d->next_us = pos_us;
        }
    }
    r->eof = 0;
    forget_place(r);
    r->skip_us = pos_us;
    r->jumped_us = PION_FFMPEG_UNKNOWN;
    r->seek_fresh = 1;
    r->seek_dropped = 0;
    r->seek_key_pts = AV_NOPTS_VALUE;
    r->video_skip_us = PION_FFMPEG_UNKNOWN;
    if (r->has_last_skipped) {
        av_frame_unref(r->last_skipped);
        r->has_last_skipped = 0;
    }
    r->video_discard = AVDISCARD_DEFAULT;
    if (r->video.ctx != NULL) {
        r->video.ctx->skip_frame = AVDISCARD_DEFAULT;
    }
    NET_LOOK(r);
    rc = (int)NET_LEAVE(r, r->lost != 0 ? r->lost : rc);
    release(s);
    return rc < 0 ? status_of(rc) : 0;
}

int32_t pion_ffmpeg_reader_skip_video(int64_t h, int64_t min_pts_us) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    r->video_skip_us = min_pts_us;
    release(s);
    return 0;
}

int64_t pion_ffmpeg_reader_take_skipped_video(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    int64_t n = r->video_skipped;
    r->video_skipped = 0;
    release(s);
    return n;
}

int32_t pion_ffmpeg_reader_video_discard(int64_t h, int32_t mode) {
    enum AVDiscard d;
    if (mode == PION_FFMPEG_DISCARD_DEFAULT) {
        d = AVDISCARD_DEFAULT;
    } else if (mode == PION_FFMPEG_DISCARD_NONREF) {
        d = AVDISCARD_NONREF;
    } else {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    r->video_discard = d;
    if (r->video.ctx != NULL) {
        r->video.ctx->skip_frame = d;
    }
    release(s);
    return 0;
}

typedef struct {
    int64_t ts; // when the last keyframe that was read is shown, in ticks of its stream
    int before; // one was read that is shown too early
} keyframe_t;

// Reads on to the first keyframe that is shown at `limit` or later. That one is the next to come then, behind the sound that the
// file has before it and that is not over when it is decoded. Nobody jumps to it: by now the demuxer knows more of the file, and
// the way may lead elsewhere, as in a fragmented MP4, or in an FLV that ends with a keyframe. 0 = it is none of those that are
// decoded up to `till`, <0 = no more came.
static int find_key(reader_t *r, int64_t limit, int64_t till, keyframe_t *key) {
    const AVStream *st = r->fmt->streams[r->video.index];
    AVPacket *pkt = r->pkt;
    packets_t sound = {0};
    int rc = 0, found = 0, over = 0, first = 0; // of `sound` those from `first` on are still there
    for (; !over && (rc = read_on(r, pkt)) >= 0; over |= rc < 0) {
        int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts, dts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : ts;
        // An edit list may hide a keyframe, and that may have the time of another one. One that is cut short is none.
        int shown = (pkt->flags & (AV_PKT_FLAG_KEY | AV_PKT_FLAG_DISCARD)) == AV_PKT_FLAG_KEY && ts != AV_NOPTS_VALUE && !is_half(r, pkt);
        if (pkt->stream_index == st->index && shown) {
            found = near_us(ts, st->time_base) >= limit - 1;
            over = found || dts >= till;
            *key = (keyframe_t){ts, key->before || !found};
        } else if (pkt->stream_index != st->index && decoder_of(r, pkt->stream_index) != NULL) {
            sound.bytes += (int64_t)pkt->size + COPY_HELD_EACH;
            rc = put_last(&sound, pkt);
            for (; sound.bytes > LOOK_BYTES && first < sound.n; av_packet_free(&sound.at[first++])) {
                sound.bytes -= (int64_t)sound.at[first]->size + COPY_HELD_EACH;
            }
        }
        if (found) {
            // `fix_vob_ac3` may have already peeked packets behind `pkt` into `seen`: keep them after the keyframe and its sound.
            int waits = r->seen.n - r->seen_next;
            for (int i = first; i < sound.n && rc == 0; i++) {
                const AVStream *of = r->fmt->streams[sound.at[i]->stream_index];
                int64_t from = sound.at[i]->pts != AV_NOPTS_VALUE ? sound.at[i]->pts : sound.at[i]->dts;
                if (from == AV_NOPTS_VALUE || near_us(from, of->time_base) + lasts_us(sound.at[i], of) > near_us(dts, st->time_base)) {
                    rc = put_seen(r, sound.at[i]);
                }
            }
            rc = rc == 0 ? put_seen(r, pkt) : rc;
            for (; rc == 0 && waits > 0; waits--) {
                AVPacket *one = r->seen.at[r->seen_next];
                memmove(r->seen.at + r->seen_next, r->seen.at + r->seen_next + 1,
                        (size_t)(r->seen.n - r->seen_next - 1) * sizeof(*r->seen.at));
                r->seen.at[r->seen.n - 1] = one;
            }
        }
        av_packet_unref(pkt);
    }
    for (int i = first; i < sound.n; i++) {
        av_packet_free(&sound.at[i]);
    }
    free(sound.at);
    return rc < 0 ? rc : found;
}

// Puts an MP4 on the last keyframe that is decoded by `at`, which is the next to come then. With a `sidx` for the whole file FFmpeg
// reads the fragments only as they are needed, and such a jump goes wrong in two ways. What it reads once it has found the keyframe
// gives that one, and all behind it, the times of other pictures: so the same jump again, until nothing is read any more. And it
// goes to the last keyframe that it knows of, but reads on behind the fragment that is shown at `at`: what lies between the two, and
// was never read, is passed over. So then to where the keyframe that came is shown, behind which only pictures are missed that are
// shown before it.
static int land(reader_t *r, const AVStream *st, int64_t at) {
    for (;;) {
        int64_t n = count_indexed(r), ts = AV_NOPTS_VALUE;
        forget_end(r);
        COUNT_SEEK();
        int rc = avformat_seek_file(r->fmt, st->index, INT64_MIN, at, at, 0);
        while (rc >= 0 && ts == AV_NOPTS_VALUE && (rc = read_next(r, r->pkt)) >= 0) {
            if (r->pkt->stream_index == st->index) {
                ts = r->pkt->pts != AV_NOPTS_VALUE ? r->pkt->pts : r->pkt->dts;
            }
            rc = put_last(&r->seen, r->pkt);
            av_packet_unref(r->pkt);
        }
        int64_t now = count_indexed(r);
        if (rc < 0 || now == r->n_opened || (now == n && ts >= at)) {
            return rc;
        }
        at = now == n ? ts : at;
    }
}

// Goes to a keyframe that is shown before `limit`, or else to the beginning, and reads on from there. That is right whatever the
// file has for an index: a fragmented MP4 only what was read of it, Matroska maybe not every keyframe, and many a container none.
// In an MP4 one that an edit list hides does not count: some of the piece before may be shown later, and it stands behind those.
static int timed_key(reader_t *r, int64_t limit) {
    AVStream *st = r->fmt->streams[r->video.index];
    if (!is_container(r, "mov")) {
        keyframe_t key = {0};
        int rc = go_to(r, FFMAX(limit - 2, r->start_us), PION_FFMPEG_UNKNOWN); // which looks at what comes, and goes farther back
        return rc >= 0 && find_key(r, limit, INT64_MAX, &key) > 0;
    }
    for (int64_t back = 2;; back = back > INT64_MAX / 2 ? INT64_MAX : FFMAX(2 * back, 1000000)) {
        // An MP4 may have some that are decoded before its start: for a time before all of them FFmpeg takes the first.
        int64_t want = av_sat_sub64(limit, back);
        int first = want <= r->start_us;
        int64_t ts = first ? 0 : av_rescale_q_rnd(want, AV_TIME_BASE_Q, st->time_base, AV_ROUND_DOWN);
        int64_t at = first ? INT64_MIN / 2 : ts == INT64_MIN ? INT64_MAX : av_sat_sub64(ts, shown_late(st));
        keyframe_t key = {0};
        int rc = land(r, st, at);
        rc = rc < 0 ? rc : find_key(r, limit, INT64_MAX, &key);
        if (key.before || first || lost_in(r, rc) != 0) {
            return rc > 0;
        }
    }
}

// The same with an index in order, which says when each keyframe is decoded, but not how much later it is shown: that may change in
// the middle of a film. So look only at those near `limit`, back until one is shown before it, and then on until one is not. A file
// that is cut short lacks some that its index has, and then the other way finds what is left.
static int indexed_key(reader_t *r, AVStream *st, int64_t limit) {
    int64_t ts = av_rescale_q_rnd(limit - 2, AV_TIME_BASE_Q, st->time_base, AV_ROUND_DOWN); // INT64_MIN: does not fit
    int i = av_index_search_timestamp(st, ts == INT64_MIN ? INT64_MAX : av_sat_sub64(ts, shown_late(st)), AVSEEK_FLAG_BACKWARD);
    int from = FFMAX(i, 0);
    i = key_at(st, from, 1);
    i = i < 0 ? key_at(st, from, -1) : i;
    int rc = 0;
    for (int before = 0; i >= 0;) {
        int64_t at = avformat_index_get_entry(st, i)->timestamp;
        int next = key_at(st, i + 1, 1), last = key_at(st, i - 1, -1);
        keyframe_t key = {0};
        forget_end(r);
        COUNT_SEEK();
        rc = avformat_seek_file(r->fmt, st->index, at, at, INT64_MAX, 0);
        rc = rc < 0 ? rc : find_key(r, limit, next < 0 ? INT64_MAX : at, &key);
        if (next < 0 && key.before && rc == AVERROR_EOF && lost_in(r, rc) == 0) {
            r->last_key_us = near_us(key.ts, st->time_base);
            return 0;
        }
        if (rc < 0) {
            break;
        }
        before |= key.before;
        if (rc > 0 && (before || last < 0)) {
            return 1;
        }
        i = rc > 0 ? last : next;
    }
    return lost_in(r, rc) == 0 && timed_key(r, limit);
}

// Puts the reader on the first keyframe that is shown at `limit` or later. 0 = none comes, and it is somewhere else now.
static int to_key_from(reader_t *r, int64_t limit) {
    AVStream *st = r->fmt->streams[r->video.index];
    return has_order(r, st) ? indexed_key(r, st, limit) : timed_key(r, limit);
}

int32_t pion_ffmpeg_reader_seek_keyframe(int64_t h, int64_t min_pts_us) {
    if (min_pts_us < 0 || min_pts_us > FAR_US) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    if (r->bitmaps != NULL || r->capture != NULL) {
        release(s);
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (r->parts != NULL || r->video.index < 0 || r->fmt->pb == NULL ||
        (r->fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) == 0) {
        int32_t lost = r->lost;
        release(s);
        return lost != 0 ? lost : 0;
    }
    int64_t target_us = min_pts_us + r->start_us;
    // The edits of an MP4 can last longer than its header says.
    if ((!is_container(r, "mov") && r->fmt->duration != AV_NOPTS_VALUE && r->fmt->duration > 0 && min_pts_us - 1 > r->fmt->duration) ||
        (r->last_key_us != PION_FFMPEG_UNKNOWN && target_us - 1 > r->last_key_us)) {
        int32_t lost = r->lost;
        release(s);
        return lost;
    }
    const int was_eof = r->eof, half = r->half, lacks = r->lacks;
    const int64_t cut = r->cut;
    NET_ENTER(r);
    before_seek(r);
    if (!to_key_from(r, target_us)) {
        if (was_eof) { // nothing changes there
            r->eof = 1;
            r->cut = cut;
            r->half = half;
            r->lacks = lacks;
            NET_LOOK(r);
            int32_t err = (int32_t)NET_LEAVE(r, r->lost);
            release(s);
            return err < 0 ? status_of(err) : 0;
        }
        // The search has moved the demuxer, often to the end: back to where the caller was, leaving out what it has.
        int64_t from = r->video.next_us;
        int any_not_gave = 0;
        for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
            decoder_t *d = decoder_of(r, (int)i);
            if (d != NULL) {
                from = d->next_us < from ? d->next_us : from;
                if (d->gave) {
                    d->from_us = d->next_us;
                } else {
                    d->from_us = PION_FFMPEG_UNKNOWN;
                    any_not_gave = 1;
                }
                flush_decoder(d->ctx, r->frame);
                undated_reset(&d->undated);
                swr_free(&d->swr);
                d->done = 0;
            }
        }
        r->eof = 0;
        forget_place(r);
        r->seek_fresh = 1;
        r->seek_dropped = 0;
        r->seek_key_pts = AV_NOPTS_VALUE;
        // Once the input is lost there is no way back: nothing comes there either.
        int again = r->lost == 0 && r->jumped_us != PION_FFMPEG_UNKNOWN && any_not_gave && to_key_from(r, r->jumped_us + r->start_us);
        int rc = again || r->lost != 0 ? 0 : go_to(r, from + r->start_us, from + r->start_us);
        NET_LOOK(r);
        rc = (int)NET_LEAVE(r, r->lost != 0 ? r->lost : rc);
        release(s);
        return rc < 0 ? status_of(rc) : 0;
    }
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        decoder_t *d = decoder_of(r, (int)i);
        if (d != NULL) {
            flush_decoder(d->ctx, r->frame);
            undated_reset(&d->undated);
            swr_free(&d->swr);
            d->done = 0;
            d->gave = d->came = d->past = 0;
            d->from_us = PION_FFMPEG_UNKNOWN;
            d->next_us = min_pts_us;
        }
    }
    r->eof = 0;
    forget_place(r);
    r->jumped_us = min_pts_us;
    r->seek_fresh = 1;
    r->seek_dropped = 0;
    r->seek_key_pts = AV_NOPTS_VALUE;
    r->skip_us = PION_FFMPEG_UNKNOWN;
    r->video_skip_us = PION_FFMPEG_UNKNOWN;
    if (r->has_last_skipped) {
        av_frame_unref(r->last_skipped);
        r->has_last_skipped = 0;
    }
    NET_LOOK(r);
    int32_t err = (int32_t)NET_LEAVE(r, r->lost);
    release(s);
    return err < 0 ? status_of(err) : 1;
}

// ---------------------------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------------------------

// ---------------------------------------------------------------------------------------------
// Text of subtitles
// ---------------------------------------------------------------------------------------------
//
// FFmpeg's decoders and encoders of text subtitles speak ASS to each other: `\\N` is a new line, `{\\i1}` a code. Other
// braces are plain text to them, although not in a script, where `{..}` is a comment: script_text and put_line make the
// difference. A U+2060 (it shows nothing) keeps a backslash or brace of the text from becoming a code.

#define CUE_OPEN_US 5000000 // how long a last cue is shown of which the file does not say it
#define KEEP_APART "\xE2\x81\xA0"

static const char *behind_apart(const char *p) {
    while (strncmp(p, KEEP_APART, 3) == 0) {
        p += 3;
    }
    return p;
}

// Adds a backslash or brace of the text, before `next`.
static void put_apart(AVBPrint *to, char c, char next) {
    int code = c == '\\' ? next == 'N' || next == 'n' || next == 'h' : c == '{' && next == '\\';
    av_bprintf(to, code ? "%c" KEEP_APART : "%c", c);
}

// The end of the block of codes at `p`, behind its brace; NULL when there is none.
static const char *codes_end(const char *p) {
    const char *end = p[0] == '{' && p[1] == '\\' ? strchr(p, '}') : NULL;
    return end == NULL ? NULL : end + 1;
}

// What a line shows, without codes and drawings.
static void put_plain(AVBPrint *to, const char *p) {
    int drawing = 0;
    while (*p != 0) {
        const char *end = codes_end(p);
        if (end != NULL) {
            for (; p < end; p++) {
                if (p[0] == '\\' && p[1] == 'p' && av_isdigit(p[2])) {
                    const char *digit = p + 2 + strspn(p + 2, "0"); // the number may be of any length
                    drawing = av_isdigit(*digit);
                }
            }
            continue;
        }
        char c = *p++;
        if (c == '\\' && (*p == 'N' || *p == 'n' || *p == 'h')) {
            c = *p++ == 'h' ? ' ' : '\n';
        } else if (c == '\\' || c == '{') {
            p = behind_apart(p);
        }
        if (!drawing) {
            av_bprint_chars(to, c, 1);
        }
    }
}

// The other way round, for text without codes.
static void put_escaped(AVBPrint *to, const char *p) {
    for (; *p != 0; p++) {
        if (*p == '\r') {
            if (p[1] != '\n') {
                av_bprintf(to, "\\N");
            }
        } else if (*p == '\n') {
            av_bprintf(to, "\\N");
        } else {
            put_apart(to, *p, p[1]);
        }
    }
}

// A line of an ASS script as FFmpeg's other codecs have it: without comments, and `\\{` is a brace.
static void script_text(AVBPrint *to, const char *p) {
    while (*p != 0) {
        const char *end = *p == '{' ? strchr(p, '}') : NULL;
        if (end != NULL) {
            const char *code = memchr(p, '\\', (size_t)(end - p));
            if (code != NULL) {
                av_bprint_chars(to, '{', 1);
                av_bprint_append_data(to, code, (unsigned)(end + 1 - code));
            }
            p = end + 1;
            continue;
        }
        p += p[0] == '\\' && (p[1] == '{' || p[1] == '}');
        if (*p == '{') {
            put_apart(to, *p, p[1]);
        } else {
            av_bprint_chars(to, *p, 1);
        }
        p++;
    }
}

// A line of any other decoder. That of WebVTT writes a brace as `\{{}` and has a U+2060 behind every backslash;
// that of FFmpeg 6.1 and older writes `\{` and `\}`, and backslashes as they are.
static void decoded_text(AVBPrint *to, const char *p, int web) {
    while (*p != 0) {
        const char *end = codes_end(p);
        const char *next = p[0] == '\\' ? behind_apart(p + 1) : p + 1;
        if (end != NULL) {
            av_bprint_append_data(to, p, (unsigned)(end - p));
            p = end;
        } else if (strncmp(p, "\\{{}", 4) == 0) {
            put_apart(to, '{', p[4]);
            p += 4;
        } else if (web && p[0] == '\\' && (p[1] == '{' || p[1] == '}')) {
            put_apart(to, p[1], p[2]);
            p += 2;
        } else if (next > p + 1) {
            put_apart(to, '\\', *next);
            p = next;
        } else {
            av_bprint_chars(to, *p++, 1);
        }
    }
}

static int has_codes(const char *p) {
    while (*p != 0 && codes_end(p) == NULL) {
        p++;
    }
    return *p != 0;
}

// Codes for the look that SCRIPT_HEAD gives a cue.
#define USUAL_LOOK "\\b0\\i0\\u0\\c&HFFFFFF&\\alpha&H0&\\fnArial\\fs16"

// Adds the block of codes from `p` to `end`. FFmpeg's encoder for MP4 does not end a style at `\\r` (back to the usual
// look), so that one is spelt out for it.
static void put_codes(AVBPrint *to, const char *p, const char *end, enum AVCodecID id) {
    while (p < end) {
        const char *next = p + 1;
        while (next < end - 1 && *next != '\\') {
            next++;
        }
        next = next >= end - 1 ? end : next;
        if (id == AV_CODEC_ID_MOV_TEXT && p[0] == '\\' && p[1] == 'r') { // and the name of a style
            av_bprintf(to, next == end ? USUAL_LOOK "}" : USUAL_LOOK);
        } else {
            av_bprint_append_data(to, p, (unsigned)(next - p));
        }
        p = next;
    }
}

// Whether the line up to the next break shows nothing but spaces.
static int is_blank(const char *p) {
    while (*p == ' ' || *p == '\t' || codes_end(p) != NULL) {
        p = *p == '{' ? codes_end(p) : p + 1;
    }
    return *p == 0 || (p[0] == '\\' && (p[1] == 'N' || p[1] == 'n'));
}

// A line as the encoder of `id` needs it: SubRip and WebVTT end a cue at an empty line, SubRip at one of spaces too;
// WebVTT and scripts have characters of their own. SubRip has no way to write a `<b>` that is text.
static void put_line(AVBPrint *to, const char *p, enum AVCodecID id) {
    int web = id == AV_CODEC_ID_WEBVTT, no_gaps = web || id == AV_CODEC_ID_SUBRIP, fresh = 1, breaks = 0;
    int blank = id == AV_CODEC_ID_SUBRIP && is_blank(p);
    while (*p != 0) {
        const char *end = codes_end(p);
        if (end != NULL) {
            put_codes(to, p, end, id);
            p = end;
            continue;
        }
        if (no_gaps && p[0] == '\\' && (p[1] == 'N' || p[1] == 'n')) {
            breaks = 1;
            p += 2;
            blank = id == AV_CODEC_ID_SUBRIP && is_blank(p);
            continue;
        }
        if (blank) {
            p++;
            continue;
        }
        if (breaks && !fresh) {
            av_bprintf(to, "\\N");
        }
        breaks = fresh = 0;
        if (id != AV_CODEC_ID_ASS && p[0] == '\\' && p[1] == 'h') { // no other format knows it
            av_bprintf(to, "\xC2\xA0");
            p += 2;
            continue;
        }
        if (web && (*p == '&' || *p == '<' || *p == '>')) {
            av_bprintf(to, *p == '&' ? "&amp;" : *p == '<' ? "&lt;" : "&gt;");
        } else if (id == AV_CODEC_ID_ASS && p[0] == '\\' && p[1] == '}') { // in a script that is a brace alone
            av_bprintf(to, "\\" KEEP_APART);
        } else {
            av_bprintf(to, id == AV_CODEC_ID_ASS && *p == '{' ? "\\%c" : "%c", *p);
        }
        p++;
    }
}

typedef struct cue {
    int64_t start, end; // us
    int64_t order;      // as given
    char *line;
} cue_t;

static int by_start(const void *a, const void *b) {
    const cue_t *x = a, *y = b;
    return x->start != y->start ? (x->start > y->start) - (x->start < y->start) : (x->order > y->order) - (x->order < y->order);
}

static void free_cues(cue_t *cues, int64_t n) {
    for (int64_t i = 0; cues != NULL && i < n; i++) {
        av_free(cues[i].line);
    }
    free(cues);
}

static int by_time(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

// MP4 shows one cue at a time: makes of those that overlap one for each time in which the same ones are shown.
static int32_t one_at_a_time(cue_t **cues, int64_t *n) {
    cue_t *in = *cues;
    int64_t i = 1, latest = *n > 0 ? in[0].end : 0;
    for (; i < *n && in[i].start >= latest; i++) {
        latest = in[i].end;
    }
    if (i >= *n) {
        return 0;
    }
    int64_t *times = malloc((size_t)*n * 2 * sizeof(*times));
    int64_t *shown = malloc((size_t)*n * sizeof(*shown));
    cue_t *made = calloc((size_t)*n * 2, sizeof(*made));
    int32_t st = times == NULL || shown == NULL || made == NULL ? PION_FFMPEG_E_NOMEM : 0;
    int64_t count = 0, active = 0, next = 0, bytes = 0;
    for (i = 0; st == 0 && i < *n; i++) {
        times[2 * i] = in[i].start;
        times[2 * i + 1] = in[i].end;
    }
    if (st == 0) {
        qsort(times, (size_t)*n * 2, sizeof(*times), by_time);
    }
    for (i = 0; st == 0 && i + 1 < *n * 2; i++) {
        if (times[i] == times[i + 1]) {
            continue;
        }
        int64_t still = 0;
        for (int64_t k = 0; k < active; k++) {
            if (in[shown[k]].end > times[i]) {
                shown[still++] = shown[k];
            }
        }
        for (active = still; next < *n && in[next].start <= times[i]; next++) {
            shown[active++] = next;
        }
        if (active == 0) {
            continue;
        }
        AVBPrint text;
        av_bprint_init(&text, 0, INT32_MAX);
        for (int64_t k = 0; k < active; k++) {
            // With `{\r}` the codes of the one before end.
            const char *before = k == 0 ? "" : has_codes(in[shown[k - 1]].line) ? "{\\r}\\N" : "\\N";
            av_bprintf(&text, "%s%s", before, in[shown[k]].line);
        }
        bytes += text.len;
        int rc = av_bprint_finalize(&text, &made[count].line);
        made[count].start = times[i];
        made[count++].end = times[i + 1];
        st = rc < 0 ? PION_FFMPEG_E_NOMEM : bytes > PION_FFMPEG_MAX_CUE_TEXT ? PION_FFMPEG_E_LIMIT : 0;
    }
    free(times);
    free(shown);
    if (st != 0) {
        free_cues(made, count);
        return st;
    }
    free_cues(in, *n);
    *cues = made;
    *n = count;
    return 0;
}

#define MOST_STATS (1 << 30) // bytes of statistics of a first pass; they take about 100 to 400 a picture

enum { TIMES = 256 }; // more than an encoder holds back: 16 pictures for the order, 128 in its threads

struct kf_spec;
struct kf_state;
static void kf_spec_free(struct kf_spec **kf);
static void kf_free(struct kf_state **kf);
static int kf_has_spec(const void *extras);
static int32_t kf_init_state(struct kf_state **out, const void *extras, const AVCodec *codec, int allow_source);
static int32_t kf_prepare_encoder(struct kf_state *kf, const AVCodec *codec, const char *options, AVDictionary **more);
static int32_t kf_mark_frame(struct kf_state *kf, AVFrame *frame, int64_t pts, int64_t pts_us, int src_key, int verify);
static int32_t kf_check_packet(struct kf_state *kf, const AVCodec *codec, AVRational clock, const AVPacket *pkt);

typedef struct encoder {
    AVCodecContext *ctx; // NULL = no such stream
    AVStream *st;
    AVFrame *frame;
    AVRational clock; // what the times here count in, `ctx->time_base` but for an encoder that gets numbers
    int64_t next_pts; // where a picture without a time goes, or the next samples
    int is_fed;       // it got a picture, or samples
    int is_either;    // `takes_either`
    int is_usual;     // nobody said how good the pictures get: `set_usual_rate`

    // Of pictures.
    int64_t shown;     // how long one of the configured rate is
    int64_t last_tick; // of the container, or of `clock` where that one is coarser: the last picture's
    int64_t *times;    // NULL: the encoder gets the times. Else it gets numbers from 0 on, and these are their times
    int64_t count;
    struct kf_state *kf;

    // Of sound: from the caller's samples.
    SwrContext *swr;
    AVAudioFifo *fifo;
    uint8_t **conv; // resampled samples, `conv_cap` per channel
    int conv_cap;
    int in_rate, in_channels, in_float;
} encoder_t;

// A subtitle stream. Its cues are encoded before the file is created, and wait here with their times in us.
typedef struct subtitles {
    AVStream *st;
    AVPacket **cues;
    int64_t n, next;
} subtitles_t;

typedef struct writer {
    AVFormatContext *fmt;
    AVPacket *pkt;
    encoder_t video;
    encoder_t audio[PION_FFMPEG_MAX_TRACKS];
    int n_audio;
    subtitles_t subtitles[PION_FFMPEG_MAX_TRACKS];
    int n_subtitles;
    AVFrame *surface; // the picture in the device's memory, for encoders that take no other
    struct SwsContext *sws;
    int deep; // the caller's pictures have 16 bits a colour
    uint16_t *squeezed; // such a picture with the white that swscale has for limited range (`white_of`); NULL: not needed
    AVFilterGraph *palette; // of GIF: gives each picture its own 256 colours, from `colours` to `indexed`
    AVFilterContext *colours, *indexed;
    char *measured;     // first of two passes: the file for the statistics, and packets go nowhere
    AVIOContext *stats; // that file, unless the encoder writes it itself
    AVPacket *cover; // until it is written, behind the header
    int in_memory;   // there is no file: the output collects in `fmt->pb`, and is in `data` once it is finished
    uint8_t *data;
    int size;
    int over; // finished or failed: nothing more can be written
    int header_open; // `avformat_write_header` succeeded and no trailer was written yet
    int tee_open; // `tee` closes its outputs in its trailer and nowhere else
    struct net *net; // what the output may open; NULL = there is no file
    int lost; // the first error of a file that the muxer opened itself (`watch_pieces`), or 0
    int (*open_piece)(struct AVFormatContext *f, AVIOContext **pb, const char *url, int flags, AVDictionary **options); // FFmpeg's
    struct renamed *pieces; // those that get their names once they are whole
    int n_pieces;
    struct outlet *outlet; // the output goes there while it is made (pion_ffmpeg_outlet.h); immutable while published
    const void *tag_extras; // borrowed during `writer_start` so encoders see caller `-tag` before `avcodec_open2`
} writer_t;

// Files that the muxer opens itself: pion_ffmpeg_pieces.h, at the end.
static void watch_pieces(writer_t *w);
static void pieces_forget(writer_t *w);
static int or_lost(writer_t *w, int rc, int last);

static int32_t outlet_prepare(AVFormatContext *fmt);
static int outlet_pb(struct outlet *o, AVFormatContext *fmt, int has_video);
static int32_t outlet_room(struct outlet *o);
static int outlet_flush(AVFormatContext *fmt);
static void outlet_over(struct outlet *o, int32_t end, int32_t over);
static void outlet_drop(struct outlet *o);
static int outlet_is_full(struct outlet *o);

static int is_svt(const AVCodec *codec) { return strcmp(codec->name, "libsvtav1") == 0; }

// SVT-AV1 1.4 (Debian 12) never comes back from its end when it did not get a single picture, as when the file cannot be
// created. So it gets one. An end sent to it before, as one would think of first, makes it and 1.7 hang where they do not now.
static void feed_svt(AVCodecContext *c) {
    AVFrame *f = av_frame_alloc();
    if (f != NULL) {
        f->format = c->pix_fmt;
        f->width = c->width;
        f->height = c->height;
        f->pts = 0;
        if (av_frame_get_buffer(f, 0) >= 0) {
            for (int i = 0; i < AV_NUM_DATA_POINTERS && f->buf[i] != NULL; i++) {
                memset(f->buf[i]->data, 0, f->buf[i]->size);
            }
            (void)avcodec_send_frame(c, f);
        }
    }
    av_frame_free(&f);
}

static void close_encoder(encoder_t *e) {
    if (e->ctx != NULL) {
        if (!e->is_fed && avcodec_is_open(e->ctx) && is_svt(e->ctx->codec)) {
            feed_svt(e->ctx);
        }
        av_freep(&e->ctx->stats_in); // the caller's, says FFmpeg
    }
    avcodec_free_context(&e->ctx);
}

static void encoder_free(encoder_t *e) {
    close_encoder(e);
    kf_free(&e->kf);
    av_frame_free(&e->frame);
    free(e->times);
    swr_free(&e->swr);
    if (e->fifo != NULL) {
        av_audio_fifo_free(e->fifo);
    }
    if (e->conv != NULL) {
        av_freep(&e->conv[0]);
        av_freep(&e->conv);
    }
}

// FFmpeg's GIF muxer keeps its last packet in `prev_pkt` and has no `deinit`: it is freed only in `write_trailer`.
// What was written until then stays. Marking `pb` failed after that keeps `av_write_trailer` from writing a byte more.
static void drop_unfinished_muxer(AVFormatContext *fmt, int *header_open) {
    if (!*header_open) {
        return;
    }
    *header_open = 0;
    if (fmt == NULL || fmt->oformat == NULL || fmt->pb == NULL || strcmp(fmt->oformat->name, "gif") != 0) {
        return;
    }
    avio_flush(fmt->pb);
    fmt->pb->error = AVERROR_EXIT;
    (void)av_write_trailer(fmt);
}

// Closes the file, or puts what there is instead of one into `data`. Here a full disk shows at the latest.
static int end_output(writer_t *w) {
    drop_unfinished_muxer(w->fmt, &w->header_open);
    if (w->fmt->pb == NULL || (w->fmt->oformat->flags & AVFMT_NOFILE) != 0) {
        return 0;
    }
    if (w->outlet != NULL) {
        return outlet_flush(w->fmt);
    }
    if (!w->in_memory) {
        return avio_closep(&w->fmt->pb);
    }
    avio_flush(w->fmt->pb);
    int rc = w->fmt->pb->error;
    // Closing puts some zeros behind the place where the last write went. For a format that goes back at the end to
    // fill in its header (FLV) that is not the end.
    uint8_t *so_far;
    avio_seek(w->fmt->pb, avio_get_dyn_buf(w->fmt->pb, &so_far), SEEK_SET);
    w->size = avio_close_dyn_buf(w->fmt->pb, &w->data);
    w->fmt->pb = NULL;
    return rc;
}

static void writer_free(writer_t *w) {
    if (w == NULL) {
        return;
    }
    encoder_free(&w->video);
    for (int i = 0; i < w->n_audio; i++) {
        encoder_free(&w->audio[i]);
    }
    for (int i = 0; i < w->n_subtitles; i++) {
        subtitles_t *s = &w->subtitles[i];
        for (int64_t k = 0; k < s->n; k++) {
            av_packet_free(&s->cues[k]);
        }
        free(s->cues);
    }
    av_frame_free(&w->surface);
    av_packet_free(&w->pkt);
    av_packet_free(&w->cover);
    sws_freeContext(w->sws);
    free(w->squeezed);
    av_free(w->measured);
    avio_closep(&w->stats);
    avfilter_graph_free(&w->palette);
#if !defined(__EMSCRIPTEN__)
    net_farewell(w->net);
#endif
    if (w->tee_open) { // those that did not fail end as they should
        w->header_open = 0;
        av_write_trailer(w->fmt);
    }
    outlet_over(w->outlet, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_STATE); // so that nothing waits for room
    if (w->fmt != NULL) {
        end_output(w);
        avformat_free_context(w->fmt);
    }
    pieces_forget(w);
    outlet_drop(w->outlet);
    av_free(w->data);
#if !defined(__EMSCRIPTEN__)
    net_free(w->net);
#endif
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

// Three colours or more, the least of them with 10 bits.
static int is_deep(enum AVPixelFormat f) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f);
    return d != NULL && d->nb_components >= 3 && d->comp[0].depth >= 10 && d->comp[1].depth >= 10 && d->comp[2].depth >= 10;
}

// The format `name`; without one the usual 4:2:0, for `deep` pictures with 10 bits if the encoder can.
static int32_t pick_pixel_format(const AVCodecContext *ctx, const AVCodec *codec, const char *name, int deep,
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
        *out = want != AV_PIX_FMT_NONE ? want : deep ? AV_PIX_FMT_YUV420P10 : AV_PIX_FMT_YUV420P;
        return sws_isSupportedOutput(*out) ? 0 : PION_FFMPEG_E_BAD_ARG;
    }
    if (deep && want == AV_PIX_FMT_NONE && !is_shallow(codec)) {
        int best = 0;
        for (const enum AVPixelFormat *f = list; *f != AV_PIX_FMT_NONE; f++) {
            int rank = *f == AV_PIX_FMT_YUV420P10 ? 3 : *f == AV_PIX_FMT_P010 ? 2 : is_deep(*f);
            if (rank > best && sws_isSupportedOutput(*f)) {
                best = rank;
                *out = *f;
            }
        }
        if (best > 0) {
            return 0;
        }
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

// How to give `codec` pictures in a device's memory: as the format `name`, or as any when it is empty.
static const AVCodecHWConfig *device_config(const AVCodec *codec, const char *name) {
    const AVCodecHWConfig *hw = NULL;
    for (int i = 0; (hw = avcodec_get_hw_config(codec, i)) != NULL; i++) {
        if ((hw->methods & AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX) != 0 &&
            (name[0] == 0 || av_get_pix_fmt(name) == hw->pix_fmt)) {
            return hw;
        }
    }
    return NULL;
}

// Opens the system's default device of that kind and makes `c` take its surfaces, filled from pictures in
// the format `c` has so far.
static int32_t use_device(writer_t *w, AVCodecContext *c, const AVCodecHWConfig *hw) {
    AVBufferRef *device = NULL;
    int rc = WHY(av_hwdevice_ctx_create(&device, hw->device_type, NULL, NULL, 0));
    if (rc < 0) { // that there is no card at all, FFmpeg logs as a mere remark
        return t_why.code != 0 ? status_of(rc)
                               : why_says(status_of(rc), "%s encodes on a graphics card, and there is none here that %s can use",
                                          c->codec->name, av_hwdevice_get_type_name(hw->device_type));
    }
    c->hw_frames_ctx = av_hwframe_ctx_alloc(device);
    av_buffer_unref(&device);
    w->surface = av_frame_alloc();
    if (c->hw_frames_ctx == NULL || w->surface == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    AVHWFramesContext *frames = (AVHWFramesContext *)(void *)c->hw_frames_ctx->data;
    frames->format = hw->pix_fmt;
    frames->sw_format = c->pix_fmt;
    frames->width = c->width;
    frames->height = c->height;
    c->pix_fmt = hw->pix_fmt;
    rc = WHY(av_hwframe_ctx_init(c->hw_frames_ctx));
    return rc < 0 ? status_of(rc) : 0;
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

// What of an encoder's formats keeps most of samples given as floats: those beyond full scale too, else 24 bits.
static int float_rank(enum AVSampleFormat format) {
    switch (av_get_packed_sample_fmt(format)) {
    case AV_SAMPLE_FMT_FLT: return 4;
    case AV_SAMPLE_FMT_DBL: return 3;
    case AV_SAMPLE_FMT_S32:
    case AV_SAMPLE_FMT_S64: return 2;
    case AV_SAMPLE_FMT_S16: return 1;
    default: return 0;
    }
}

static enum AVSampleFormat pick_sample_format(const AVCodecContext *ctx, const AVCodec *codec, int is_float) {
    const enum AVSampleFormat *list = SUPPORTED(ctx, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, sample_fmts);
    if (list == NULL || *list == AV_SAMPLE_FMT_NONE) {
        return AV_SAMPLE_FMT_S16;
    }
    if (is_float) {
        enum AVSampleFormat best = *list;
        for (const enum AVSampleFormat *f = list; *f != AV_SAMPLE_FMT_NONE; f++) {
            best = float_rank(*f) > float_rank(best) ? *f : best;
        }
        return best;
    }
    for (const enum AVSampleFormat *f = list; *f != AV_SAMPLE_FMT_NONE; f++) {
        if (*f == AV_SAMPLE_FMT_S16 || *f == AV_SAMPLE_FMT_S16P) {
            return *f;
        }
    }
    return *list;
}

// FFmpeg makes H.264 the usual codec of these only when it is built with x264, else MPEG-4 of 1999, which browsers do not
// play. A build of ours without x264 has other encoders for H.264. The system's stays as its `ffmpeg` command has it.
static enum AVCodecID or_h264(const AVOutputFormat *of, enum AVCodecID id) {
#if defined(PION_FFMPEG_BUILD)
    if (id == AV_CODEC_ID_MPEG4 && av_match_name(of->name, "mov,mp4,psp,matroska") && avcodec_find_encoder(AV_CODEC_ID_H264) != NULL) {
        return AV_CODEC_ID_H264;
    }
#else
    (void)of;
#endif
    return id;
}

// The usual sound of Matroska is AC-3 without libvorbis, and a small build of ours encodes neither. Where the usual codec
// has no encoder but the container takes AAC, it is AAC. The system's stays as its `ffmpeg` command has it.
static enum AVCodecID or_aac(const AVOutputFormat *of, enum AVCodecID id) {
#if defined(PION_FFMPEG_BUILD)
    if (id != AV_CODEC_ID_NONE && avcodec_find_encoder(id) == NULL && avcodec_find_encoder(AV_CODEC_ID_AAC) != NULL &&
        avformat_query_codec(of, AV_CODEC_ID_AAC, FF_COMPLIANCE_NORMAL) == 1) {
        return AV_CODEC_ID_AAC;
    }
#else
    (void)of;
#endif
    return id;
}

// The codec a container usually holds. `segment` has none of its own: it is that of its pieces.
static enum AVCodecID usual_codec(const AVFormatContext *fmt, enum AVMediaType type) {
    const AVOutputFormat *of = fmt->oformat;
    if (is_segment(of)) {
        uint8_t *named = NULL;
        const AVOutputFormat *piece = av_opt_get(fmt->priv_data, "segment_format", 0, &named) >= 0 && named != NULL
                                          ? av_guess_format((const char *)named, NULL, NULL) : NULL;
        av_free(named);
        enum AVCodecID id = av_guess_codec(piece != NULL ? piece : of, NULL, piece != NULL ? NULL : fmt->url, NULL, type);
        piece = piece != NULL ? piece : av_guess_format(NULL, fmt->url, NULL);
        piece = piece != NULL ? piece : of;
        return type == AVMEDIA_TYPE_VIDEO ? or_h264(piece, id) : or_aac(piece, id);
    }
    return type == AVMEDIA_TYPE_VIDEO ? or_h264(of, of->video_codec) : or_aac(of, of->audio_codec);
}

#if defined(PION_FFMPEG_BUILD) && defined(_WIN32)
// Whether Media Foundation encodes H.264 here. Windows Server and the N editions come without that, and only opening it
// tells. Asked once, since it takes a while; two threads that ask at the same time hear the same.
static int has_h264_mf(const AVCodec *codec) {
    static _Atomic int known; // 0: not asked yet, 1: no, 2: yes
    int now = known;
    if (now == 0) {
        now = known = opens_small(codec, AV_PIX_FMT_NV12) ? 2 : 1;
    }
    return now == 2;
}
#endif

// The encoder for a codec when nobody names one: the first that FFmpeg has. In a build of ours never one of NVIDIA's, which it has
// on every machine.
static const AVCodec *usual_encoder(enum AVCodecID id) {
    const AVCodec *codec = avcodec_find_encoder(id);
    void *at = NULL;
    while (IS_OURS && codec != NULL && (codec->id != id || !av_codec_is_encoder(codec) || is_nvenc(codec->name))) {
        codec = av_codec_iterate(&at);
    }
#if defined(PION_FFMPEG_BUILD) && defined(_WIN32)
    // Our build has OpenH264 for a Windows without an encoder of its own, and there FFmpeg would always take it.
    const AVCodec *own = codec != NULL && strcmp(codec->name, "libopenh264") == 0 ? avcodec_find_encoder_by_name("h264_mf") : NULL;
    codec = own != NULL && has_h264_mf(own) ? own : codec;
#endif
    return codec;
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
        codec = lacks_card(codec) ? NULL : codec;
    } else if (fallback != AV_CODEC_ID_NONE) {
        codec = usual_encoder(fallback);
    }
    if (codec == NULL) {
        return no_encoder(name, fallback);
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

// FFmpeg only warns of an entry in `svtav1-params` that SVT-AV1 does not know, and encodes as if it was not there: with
// `lp=2` misspelt that is twice the memory. This makes it an error. It goes behind the caller's own `err_detect`, which
// would take a flag set on the context back; this encoder reads nothing else of it.
static int32_t strict_svt(AVDictionary **options) {
    int rc = av_dict_set(options, "err_detect", "+explode", AV_DICT_APPEND | AV_DICT_MATCH_CASE);
    return rc < 0 ? status_of(rc) : 0;
}

// SVT-AV1 refused to open, by the one code FFmpeg has for all its reasons. Was it `svtav1-params`? Then it opens without.
static int is_list_wrong(const AVCodecContext *c, const AVCodec *codec, AVDictionary **options) {
    if (av_dict_get(*options, "svtav1-params", NULL, AV_DICT_MATCH_CASE) == NULL) {
        return 0;
    }
    AVCodecParameters *par = avcodec_parameters_alloc();
    AVCodecContext *again = avcodec_alloc_context3(codec);
    int rc = par == NULL || again == NULL ? AVERROR(ENOMEM) : avcodec_parameters_from_context(par, c);
    rc = rc < 0 ? rc : avcodec_parameters_to_context(again, par);
    rc = rc < 0 ? rc : av_dict_set(options, "svtav1-params", NULL, AV_DICT_MATCH_CASE);
    if (rc >= 0) {
        again->time_base = c->time_base;
        again->framerate = c->framerate;
        again->flags = c->flags;
        rc = avcodec_open2(again, codec, options);
    }
    if (rc >= 0) {
        feed_svt(again);
    }
    avcodec_free_context(&again);
    avcodec_parameters_free(&par);
    return rc >= 0;
}

// What encodes H.264 of any size, for those who picked an encoder that does not.
static const char *or_x264(void) {
    return avcodec_find_encoder_by_name("libx264") != NULL ? ", or name libx264, which takes them" : PION_FFMPEG_OR_X264;
}

// Sizes that an encoder does not refuse itself. SVT-AV1 4 has 3 bytes for 8 pixels to write the header of a picture into,
// and does not look: it writes on behind. Those before take nothing below 64 x 64. OpenH264 fails with the first picture.
static int32_t check_size(const AVCodec *codec, int width, int height) {
    if (is_svt(codec) && (int64_t)width * height < 64 * 64) {
        return why_says(PION_FFMPEG_E_BAD_ARG, "libsvtav1 takes no fewer pixels than 64x64 has, and these pictures are %dx%d. Make them larger",
                        width, height);
    }
    if (strcmp(codec->name, "libopenh264") == 0 && (width < 16 || height < 16)) {
        return why_says(PION_FFMPEG_E_BAD_ARG, "libopenh264 takes nothing below 16x16, and these pictures are %dx%d. Make them larger%s", width,
                        height, or_x264());
    }
    return 0;
}

// Who was asked to encode on a Mac: the chip alone, Apple's software since the chip did not take the pictures, or that alone.
enum { BY_CHIP, AFTER_CHIP, BY_SOFTWARE };

// Whether Apple's software alone is to encode with `c`: the caller said so, or the chip had no room (`open_either`).
static int is_apples_software(const AVCodecContext *c, const AVCodec *codec) {
    int64_t said = 0;
    return strstr(codec->name, "_videotoolbox") != NULL && av_opt_get_int(c->priv_data, "require_sw", 0, &said) >= 0 && said != 0;
}

// What a Mac says when its chip does not take the pictures: it has no room or they are too large (kVTInvalidSessionErr), there
// is no chip (kVTCouldNotFindVideoEncoderErr), or it is not to be had now (kVTVideoEncoderNotAvailableNowErr).
static const char *const NO_CHIP[] = {"compression session: -12903", "compression session: -12908", "compression session: -12915"};

static int is_chip_lacking(void) {
    for (size_t i = 0; i < sizeof(NO_CHIP) / sizeof(NO_CHIP[0]); i++) {
        if (strstr(t_why.text, NO_CHIP[i]) != NULL) {
            return 1;
        }
    }
    return 0;
}

// Why an encoder did not open. OpenH264 and Windows' own leave out what to do about pictures of a size they do not take, if
// they say anything of it, and those of a Mac say a number.
static int32_t refused(const AVCodecContext *c, const AVCodec *codec, int rc, int who) {
    if (is_nvenc(codec->name)) {
        return refused_by_card(codec, rc);
    }
    const char *av1 = avcodec_find_encoder_by_name("libsvtav1") != NULL ? ", such as libsvtav1" : "";
    int is_large = (int64_t)FFALIGN(c->width, 16) * FFALIGN(c->height, 16) > 4096 * 2304; // H.264 counts in blocks
    if (strcmp(codec->name, "libopenh264") == 0 && is_large) {
        return why_says(PION_FFMPEG_E_BAD_ARG, "libopenh264 takes at most as many pixels as 4096x2304 has, and these pictures are %dx%d. Make "
                        "them smaller, or name another encoder%s%s", c->width, c->height, av1, or_x264());
    }
    if (strcmp(codec->name, "h264_mf") == 0 && strstr(t_why.text, "output type") != NULL) { // what it says to a size
        if (c->width <= 32 || c->height <= 32) {
            return why_says(PION_FFMPEG_E_BAD_ARG, "h264_mf, the encoder of Windows, takes nothing of 32 pixels or fewer either way, and these "
                            "pictures are %dx%d. Make them larger%s", c->width, c->height,
                            avcodec_find_encoder_by_name("libopenh264") != NULL ? ", or name libopenh264" : "");
        }
        if (is_large || c->width > 4096 || c->height > 4096) {
            return why_says(PION_FFMPEG_E_BAD_ARG, "h264_mf, the encoder of Windows, takes at most 8192x4320, an older Windows less, and these "
                            "pictures are %dx%d. Make them smaller, or name another encoder%s%s", c->width, c->height, av1, or_x264());
        }
    }
    int is_h264 = strcmp(codec->name, "h264_videotoolbox") == 0;
    if (is_h264 || strcmp(codec->name, "hevc_videotoolbox") == 0) {
        int by_quality = strstr(t_why.text, "-12900") != NULL && ((c->flags & AV_CODEC_FLAG_QSCALE) != 0 || c->global_quality > 0);
        const char *kind = is_h264 ? "H.264" : "HEVC";
        const char *since = is_h264 && (c->width > 4096 || c->height > 4096)
                                ? "it takes at most 4096 pixels either way"
                                : "it has room for some 30 films at once, of all programs together, and a virtual machine may have no chip";
        if (by_quality && who == BY_SOFTWARE) {
            return why_says(PION_FFMPEG_E_BAD_ARG, "Apple's software, which require_sw asks for, knows no quality: say a bit_rate instead");
        }
        if (by_quality && who == AFTER_CHIP) {
            return why_says(PION_FFMPEG_E_BAD_ARG, "the chip of this Mac did not take %s of %dx%d (%s), and Apple's software, which does it "
                            "then, knows no quality: say a bit_rate instead", kind, c->width, c->height, since);
        }
        if (who == BY_CHIP && is_chip_lacking()) {
            return why_says(status_of(rc), "the chip of this Mac did not take %s of %dx%d (%s). With the option allow_sw=1 Apple's software "
                            "does it then", kind, c->width, c->height, since);
        }
    }
    return status_of(rc);
}

#if defined(PION_FFMPEG_TESTING)
static _Atomic int g_full; // how many more encoders the chip of a Mac refuses, as when it has no room

// Answers how many it still had to refuse. Each one that it was asked for counts, so it is less than 0 once it refused no more.
int pion_ffmpeg_test_chip_is_full(int n) {
    int left = g_full;
    g_full = n;
    return left;
}

// Whether that is so, said in FFmpeg's own words, and with each number of the system's in turn.
static int seems_full(AVCodecContext *c, const AVCodec *codec, int who) {
    if (who != BY_CHIP || strstr(codec->name, "_videotoolbox") == NULL) {
        return 0;
    }
    int left = g_full--;
    if (left <= 0) {
        return 0;
    }
    av_log(c, AV_LOG_ERROR, "Cannot create %s\n", NO_CHIP[left % 3]);
    return 1;
}
#else
#define seems_full(c, codec, who) 0
#endif

// `more` goes over the caller's `options`, but in x265's list of its own, where it goes behind.
static int32_t open_context(AVCodecContext *c, const AVCodec *codec, const char *options, const AVDictionary *more) {
    AVDictionary *dict = NULL;
    int32_t st = parse_options(options, &dict);
    for (const AVDictionaryEntry *one = NULL; st == 0 && (one = av_dict_get(more, "", one, AV_DICT_IGNORE_SUFFIX)) != NULL;) {
        int join = strcmp(one->key, "x265-params") == 0;
        if (join && av_dict_get(dict, one->key, NULL, AV_DICT_MATCH_CASE) != NULL) {
            int rc = av_dict_set(&dict, one->key, ":", AV_DICT_MATCH_CASE | AV_DICT_APPEND);
            st = rc < 0 ? status_of(rc) : 0;
        }
        if (st == 0) { // FFmpeg knows no option in other letters, and says so if it is still there
            int rc = av_dict_set(&dict, one->key, one->value, AV_DICT_MATCH_CASE | (join ? AV_DICT_APPEND : 0));
            st = rc < 0 ? status_of(rc) : 0;
        }
    }
    AVDictionary *all = NULL; // what an encoder takes goes out of `dict`
    if (st == 0 && is_svt(codec)) {
        st = strict_svt(&dict);
        int rc = av_dict_copy(&all, dict, 0);
        st = st == 0 && rc < 0 ? status_of(rc) : st;
    }
    if (st == 0) {
        // Read here: an encoder that did not open has lost its options.
        int who = is_apples_software(c, codec) ? BY_SOFTWARE : av_dict_get(more, "require_sw", NULL, 0) != NULL ? AFTER_CHIP : BY_CHIP;
        int rc = WHY(seems_full(c, codec, who) ? AVERROR_EXTERNAL : avcodec_open2(c, codec, &dict));
        if (rc >= 0 && av_dict_count(dict) != 0) {
            st = unknown_option(codec->name, dict);
        } else if (rc == AVERROR_OPTION_NOT_FOUND || (rc == AVERROR(EINVAL) && is_svt(codec) && is_list_wrong(c, codec, &all))) {
            st = why_is(PION_FFMPEG_E_BAD_OPTION);
        } else if (rc < 0) {
            st = refused(c, codec, rc, who);
        }
    }
    av_dict_free(&all);
    av_dict_free(&dict);
    return st;
}

// FFmpeg learns a MediaCodec encoder's global header from a picture it encodes, ends the stream with and
// flushes. Android's own H.264 encoder stays at that end, so another one of the same settings does the work.
// That one is left without AV_CODEC_FLAG_GLOBAL_HEADER on purpose: it would do the same again. The stream
// already has the header; the first packet repeats it, which decoders accept.
// Only for video: FFmpeg has no MediaCodec encoder for audio.
static int32_t reopen_mediacodec(encoder_t *e, const AVCodec *codec, const char *options) {
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (c == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = avcodec_parameters_to_context(c, e->st->codecpar);
    av_freep(&c->extradata);
    c->extradata_size = 0;
    c->time_base = e->ctx->time_base;
    c->framerate = e->ctx->framerate;
    c->thread_count = e->ctx->thread_count;
    avcodec_free_context(&e->ctx); // first: a device may run only a few at a time
    e->ctx = c;
    return rc < 0 ? status_of(rc) : open_context(c, codec, options, NULL);
}

// Whether the header of an HEVC stream, in either form, holds all of VPS, SPS and PPS (types 32 to 34).
static int has_hevc_sets(const uint8_t *p, int64_t n) {
    int seen = 0;
    if (n > 23 && p[0] == 1) { // hvcC: lists by type
        int64_t at = 23;
        int lists = p[22];
        for (; lists > 0 && at + 3 <= n; lists--) {
            int type = p[at] & 0x3F, count = AV_RB16(p + at + 1);
            for (at += 3; count > 0 && at + 2 < n && AV_RB16(p + at) > 0 && at + 2 + AV_RB16(p + at) <= n; count--) {
                seen |= type >= 32 && type <= 34 ? 1 << (type - 32) : 0;
                at += 2 + AV_RB16(p + at);
            }
            if (count > 0) {
                return 0;
            }
        }
        return seen == 7 && lists == 0;
    }
    for (int64_t at = 0; at + 4 < n; at++) { // Annex B: behind start codes
        int type = p[at + 3] >> 1 & 0x3F;
        if (AV_RB24(p + at) == 1 && type >= 32 && type <= 34) {
            seen |= 1 << (type - 32);
        }
    }
    return seen == 7;
}

// Apple's players refuse `hev1`, which FFmpeg writes into MP4 and MOV unless told otherwise. `hvc1` promises that
// the parameter sets are in the header, so a stream that has them only among its pictures stays `hev1`.
static void tag_hevc(const AVOutputFormat *of, AVCodecParameters *par) {
    const unsigned int tag = MKTAG('h', 'v', 'c', '1');
    // These hand the tag on to the files they write, or drop it where those have another one.
    int takes = of->codec_tag != NULL ? av_codec_get_id(of->codec_tag, tag) == AV_CODEC_ID_HEVC
                                      : av_match_name(of->name, "hls,dash,segment") || av_match_name("stream_segment", of->name);
    if (par->codec_id == AV_CODEC_ID_HEVC && par->codec_tag == 0 && takes && has_hevc_sets(par->extradata, par->extradata_size)) {
        par->codec_tag = tag;
    }
}

#if defined(PION_FFMPEG_TESTING)
// The tag that a stream with this header gets in the container, 0 where FFmpeg is left to choose.
int64_t pion_ffmpeg_test_hevc_tag(const char *format, const uint8_t *header, int64_t len) {
    AVCodecParameters *par = avcodec_parameters_alloc();
    const AVOutputFormat *of = av_guess_format(format, NULL, NULL);
    if (par == NULL || of == NULL) {
        avcodec_parameters_free(&par);
        return -1;
    }
    par->codec_id = AV_CODEC_ID_HEVC;
    par->extradata = (uint8_t *)header;
    par->extradata_size = (int)len;
    tag_hevc(of, par);
    int64_t tag = par->codec_tag;
    par->extradata = NULL;
    avcodec_parameters_free(&par);
    return tag;
}
#endif

static int32_t tag_for_encoder(const void *extras, enum AVMediaType type, int nth, int index, unsigned int *out);

// FFmpeg 6.1 to 7.0 opens two encoders of Apple's, one for the header of the file and then one for the pictures, and forgets in
// between what the colours are. HEVC with HDR then has pictures that do not fit the header, whose red and green come out wrong,
// and ProRes says in each picture that nobody knows, so that HDR is taken for none.
#if defined(__APPLE__) && LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 100) && LIBAVCODEC_VERSION_INT < AV_VERSION_INT(61, 19, 100)
#define FORGETS_COLORS 1
#else
#define FORGETS_COLORS 0
#endif

#if FORGETS_COLORS || (defined(__APPLE__) && TARGET_OS_OSX)
// Another encoder with the settings of `c`, which is not open yet: FFmpeg opens none again that failed. NULL: no memory.
static AVCodecContext *same_again(const AVCodecContext *c, const AVCodec *codec) {
    AVCodecParameters *par = avcodec_parameters_alloc();
    AVCodecContext *t = avcodec_alloc_context3(codec);
    int rc = par == NULL || t == NULL ? AVERROR(ENOMEM) : avcodec_parameters_from_context(par, c);
    rc = rc < 0 ? rc : avcodec_parameters_to_context(t, par);
    rc = rc < 0 ? rc : av_opt_copy(t, c);
    rc = rc < 0 ? rc : av_opt_copy(t->priv_data, c->priv_data);
    if (rc >= 0) {
        t->time_base = c->time_base;
        t->framerate = c->framerate;
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(60, 12, 100)
        t->ticks_per_frame = c->ticks_per_frame;
#endif
        t->hw_device_ctx = c->hw_device_ctx != NULL ? av_buffer_ref(c->hw_device_ctx) : NULL;
        t->hw_frames_ctx = c->hw_frames_ctx != NULL ? av_buffer_ref(c->hw_frames_ctx) : NULL;
        int lacks = (c->hw_device_ctx != NULL && t->hw_device_ctx == NULL) || (c->hw_frames_ctx != NULL && t->hw_frames_ctx == NULL);
        rc = lacks ? AVERROR(ENOMEM) : 0;
    }
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 19, 100)
    for (int i = 0; rc >= 0 && i < c->nb_decoded_side_data; i++) {
        rc = av_frame_side_data_clone(&t->decoded_side_data, &t->nb_decoded_side_data, c->decoded_side_data[i], 0);
    }
#endif
    avcodec_parameters_free(&par);
    if (rc < 0) {
        avcodec_free_context(&t);
    }
    return t;
}
#endif

#if FORGETS_COLORS
// The pictures from an encoder that is asked for no header, so that it is the first one and knows the colours: `again`, which has
// the settings of `e->ctx`. That one is open and has made the header. Its flags go over those of the caller's options, which may
// ask for a header too.
static int32_t reopen_colored(encoder_t *e, AVCodecContext *again, const AVCodec *codec, const char *options,
                              const AVDictionary *more) {
    int size = e->ctx->extradata_size;
    unsigned int flags = (unsigned int)e->ctx->flags & ~(unsigned int)AV_CODEC_FLAG_GLOBAL_HEADER;
    uint8_t *header = av_mallocz((size_t)size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (header != NULL) {
        memcpy(header, e->ctx->extradata, (size_t)size);
    }
    avcodec_free_context(&e->ctx); // first: a chip has room for some 30
    e->ctx = again;
    AVDictionary *bare = NULL;
    int rc = header == NULL ? AVERROR(ENOMEM) : av_dict_copy(&bare, more, 0);
    rc = rc < 0 ? rc : av_dict_set_int(&bare, "flags", flags, 0);
    int32_t st = rc < 0 ? PION_FFMPEG_E_NOMEM : open_context(again, codec, options, bare);
    av_dict_free(&bare);
    if (st != 0) {
        av_free(header);
        return st;
    }
    again->extradata = header;
    again->extradata_size = size;
    again->flags |= AV_CODEC_FLAG_GLOBAL_HEADER; // or each keyframe would say it again, which `hvc1` promises not to
    return 0;
}
#endif

// Opens the encoder with the caller's options and gives its parameters to the stream.
static int32_t open_encoder(const AVOutputFormat *of, encoder_t *e, const AVCodec *codec, const char *options,
                            const AVDictionary *more) {
    if (e->ctx->codec_tag == 0 && e->st->codecpar->codec_tag != 0) {
        e->ctx->codec_tag = e->st->codecpar->codec_tag;
    }
#if FORGETS_COLORS
    int forgets = strstr(codec->name, "_videotoolbox") != NULL && codec->id != AV_CODEC_ID_H264;
    AVCodecContext *again = forgets ? same_again(e->ctx, codec) : NULL;
    if (forgets && again == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
#endif
    int32_t st = open_context(e->ctx, codec, options, more);
    if (st == 0) {
        e->st->time_base = e->times != NULL ? e->clock : e->ctx->time_base;
        st = status_of(avcodec_parameters_from_context(e->st->codecpar, e->ctx));
    }
    if (st >= 0 && (e->ctx->flags & AV_CODEC_FLAG_GLOBAL_HEADER) != 0 && strstr(codec->name, "_mediacodec") != NULL) {
        st = reopen_mediacodec(e, codec, options);
    }
#if FORGETS_COLORS
    if (st >= 0 && forgets && (e->ctx->flags & AV_CODEC_FLAG_GLOBAL_HEADER) != 0) { // known now: the options may say it too
        st = reopen_colored(e, again, codec, options, more);
    } else {
        avcodec_free_context(&again);
    }
#endif
    tag_hevc(of, e->st->codecpar);
    return st < 0 ? st : 0;
}

// Who keeps the statistics between two passes.
enum { NO_PASSES, IN_TEXT, X264, X265 }; // IN_TEXT: FFmpeg hands them over, and here they become a file

// Only encoders that were tried: others take the flag without a word and encode as ever.
static int passes_of(const AVCodec *codec) {
    static const char *const TEXT[] = {"mpeg4", "mpeg2video", "mpeg1video", "libvpx", "libvpx-vp9", "libaom-av1"};
    for (size_t i = 0; i < sizeof(TEXT) / sizeof(TEXT[0]); i++) {
        if (strcmp(codec->name, TEXT[i]) == 0) {
            return IN_TEXT;
        }
    }
    return strcmp(codec->name, "libx264") == 0 ? X264 : strcmp(codec->name, "libx265") == 0 ? X265 : NO_PASSES;
}

// A whole file as text, in `*out` from av_malloc.
static int read_text(const char *path, char **out) {
    char *url = file_url(path);
    AVIOContext *in = NULL;
    AVBPrint text;
    int rc = url == NULL ? AVERROR(ENOMEM) : avio_open(&in, url, AVIO_FLAG_READ);
    av_free(url);
    if (rc < 0) {
        return rc;
    }
    av_bprint_init(&text, 0, MOST_STATS);
    rc = avio_read_to_bprint(in, &text, MOST_STATS);
    if (rc >= 0 && !av_bprint_is_complete(&text)) {
        rc = text.len >= MOST_STATS ? AVERROR(EFBIG) : AVERROR(ENOMEM);
    }
    avio_closep(&in);
    int made = av_bprint_finalize(&text, rc < 0 ? NULL : out);
    return rc < 0 ? rc : made;
}

// Prepares pass `pass` of two, before the encoder opens. x264 and x265 get the file as one more option, in `*more`.
static int32_t set_pass(encoder_t *e, const AVCodec *codec, int pass, const char *path, AVDictionary **more) {
    int kind = passes_of(codec), rc = 0;
    if (kind == NO_PASSES) {
        return PION_FFMPEG_E_NO_PASSES;
    }
    e->ctx->flags |= pass == 1 ? AV_CODEC_FLAG_PASS1 : AV_CODEC_FLAG_PASS2;
    if (pass == 2) { // for all, since x264 and x265 do not say why they fail
        rc = read_text(path, &e->ctx->stats_in);
        if (rc >= 0 && kind != IN_TEXT) {
            av_freep(&e->ctx->stats_in);
        }
    }
    if (rc >= 0 && kind == X264) {
        rc = av_dict_set(more, "stats", path, 0);
    } else if (rc >= 0 && kind == X265) {
        char *escaped = NULL;
        rc = av_escape(&escaped, path, ":", AV_ESCAPE_MODE_BACKSLASH, 0);
        const AVDictionaryEntry *own = av_dict_get(*more, "x265-params", NULL, AV_DICT_MATCH_CASE);
        const char *before = own != NULL ? own->value : "";
        char *params = rc < 0 ? NULL : av_asprintf("%s%spass=%d:stats=%s", before, before[0] != 0 ? ":" : "", pass, escaped);
        av_free(escaped);
        rc = rc < 0 ? rc : params == NULL ? AVERROR(ENOMEM) : av_dict_set(more, "x265-params", params, AV_DICT_DONT_STRDUP_VAL);
    }
    return rc < 0 ? status_of(rc) : 0;
}

// A GIF has 256 colours a picture. `swscale` takes the same for all pictures; these filters look for the best ones.
static int open_palette(writer_t *w, const AVCodecContext *c) {
    static const char *const CHAIN[][2] = {{"buffer", NULL},
                                           {"split", NULL},
                                           {"palettegen", "stats_mode=single"},
                                           {"paletteuse", "new=1"},
                                           {"buffersink", NULL}};
    static const int LINKS[][4] = {{0, 0, 1, 0}, {1, 0, 2, 0}, {1, 1, 3, 0}, {2, 0, 3, 1}, {3, 0, 4, 0}};
    AVFilterContext *made[5] = {NULL};
    char source[128];
    snprintf(source, sizeof(source), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d", c->width, c->height, AV_PIX_FMT_RGBA,
             c->time_base.num, c->time_base.den);
    w->palette = avfilter_graph_alloc();
    if (w->palette == NULL) {
        return AVERROR(ENOMEM);
    }
    w->palette->nb_threads = c->thread_count;
    int rc = 0;
    for (int i = 0; i < 5 && rc >= 0; i++) {
        const AVFilter *filter = avfilter_get_by_name(CHAIN[i][0]);
        rc = filter == NULL ? AVERROR_FILTER_NOT_FOUND
                            : avfilter_graph_create_filter(&made[i], filter, NULL, i == 0 ? source : CHAIN[i][1], NULL,
                                                           w->palette);
    }
    for (int i = 0; i < 5 && rc >= 0; i++) {
        rc = avfilter_link(made[LINKS[i][0]], (unsigned)LINKS[i][1], made[LINKS[i][2]], (unsigned)LINKS[i][3]);
    }
    w->colours = made[0];
    w->indexed = made[4];
    return rc < 0 ? rc : avfilter_graph_config(w->palette, NULL);
}

// The clock of an encoder whose pictures keep their times. It holds the pictures of the rate `rate` exactly and any
// other time to 16 us or so. Finer would be of no use: MPEG-4 counts at most 65535 a second.
static AVRational fine_clock(AVRational rate) {
    enum { MOST = 65535 };
    av_reduce(&rate.num, &rate.den, rate.num, rate.den, INT32_MAX);
    return (AVRational){1, rate.num > MOST ? 60000 : MOST / rate.num * rate.num};
}

// Of an encoder with a clock finer than the rate: before 6.1, those of VP9 and AV1 take a tick for how long a
// picture is shown.
static void tell_ticks(AVCodecContext *c, int64_t ticks) {
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(60, 12, 100)
    c->ticks_per_frame = (int)FFMIN(ticks, INT32_MAX);
#else
    (void)c;
    (void)ticks; // they look at the rate
#endif
}

// FFmpeg's own MPEG encoders take a time for the number of the picture when they spend the bits (`ratecontrol.c`):
// by a fine clock they would soon believe to have millions to spare. H.261 to MPEG-4 also write the times into the
// stream, some only as multiples of a few rates.
static int counts_pictures(enum AVCodecID id) {
    static const enum AVCodecID THOSE[] = {AV_CODEC_ID_MPEG1VIDEO, AV_CODEC_ID_MPEG2VIDEO, AV_CODEC_ID_MPEG4,
                                           AV_CODEC_ID_MSMPEG4V2,  AV_CODEC_ID_MSMPEG4V3,  AV_CODEC_ID_WMV1,
                                           AV_CODEC_ID_WMV2,       AV_CODEC_ID_FLV1,       AV_CODEC_ID_H261,
                                           AV_CODEC_ID_H263,       AV_CODEC_ID_H263P,      AV_CODEC_ID_RV10,
                                           AV_CODEC_ID_RV20,       AV_CODEC_ID_SNOW,       AV_CODEC_ID_MJPEG,
                                           AV_CODEC_ID_AMV,        AV_CODEC_ID_SPEEDHQ};
    for (size_t i = 0; i < sizeof(THOSE) / sizeof(THOSE[0]); i++) {
        if (THOSE[i] == id) {
            return 1;
        }
    }
    return 0;
}

// One muxer writes MP4, MOV and their relatives. It has 32 bits for how long a picture stays, and past that only warns
// and writes a wrong time.
static int is_mov(const AVOutputFormat *format) {
    static const char *const SAME[] = {"mp4", "mov", "ipod", "3gp", "3g2", "psp", "ismv", "f4v"};
    for (size_t i = 0; i < sizeof(SAME) / sizeof(SAME[0]); i++) {
        if (strcmp(format->name, SAME[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

// Whether a container shows each picture at a time of its own. That muxer says so in some versions only (not in 5.1
// and 6.1), and then only of MP4 and MOV.
static int keeps_times(const AVOutputFormat *format) {
    return is_mov(format) || (format->flags & AVFMT_VARIABLE_FPS) != 0;
}

// The LIGHT cells of a writer: 0 when they can be written.
static int32_t check_light(const int64_t *light) {
    const int64_t *display = light + PION_FFMPEG_LIGHT_COLORS;
    int64_t most[PION_FFMPEG_LIGHT_CELLS] = {UINT16_MAX, UINT16_MAX};
    int named = 0;
    for (int i = 0; i < PION_FFMPEG_LIGHT_CELLS; i++) {
        most[i] = i >= PION_FFMPEG_LIGHT_MAX ? LIGHT_MOST : i >= PION_FFMPEG_LIGHT_COLORS ? COLOR_STEPS : most[i];
        if (light[i] < 0 || light[i] > most[i]) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    for (int i = 0; i < 4; i++) { // each colour has a y, or none of them is given
        named += display[2 * i + 1] > 0;
        if (display[2 * i + 1] == 0 && display[2 * i] != 0) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    int64_t max = light[PION_FFMPEG_LIGHT_MAX], min = light[PION_FFMPEG_LIGHT_MIN];
    return (named != 0 && named != 4) || (max > 0 ? min >= max : min > 0) ? PION_FFMPEG_E_BAD_ARG : 0;
}

static int has_light(const int64_t *cells, int from, int to) {
    for (int i = from; i < to; i++) {
        if (cells[i] != 0) {
            return 1;
        }
    }
    return 0;
}

// Says something of the stream in its container and, where the encoder asks for it, in the pictures.
static int say(AVCodecContext *c, AVStream *st, int in_pictures, const void *data, size_t size) {
    static const struct {
        enum AVPacketSideDataType in_stream;
        enum AVFrameSideDataType in_frame;
    } LIGHT[2] = {{AV_PKT_DATA_CONTENT_LIGHT_LEVEL, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL},
                  {AV_PKT_DATA_MASTERING_DISPLAY_METADATA, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA}};
    int which = size != sizeof(AVContentLightMetadata);
    uint8_t *to = NULL;
    if (in_pictures) {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 19, 100) // 7.1; before, only the container has it
        AVFrameSideData *sd = av_frame_side_data_new(&c->decoded_side_data, &c->nb_decoded_side_data,
                                                     LIGHT[which].in_frame, size, AV_FRAME_SIDE_DATA_FLAG_UNIQUE);
        to = sd == NULL ? NULL : sd->data;
#else
        (void)c;
        return 0;
#endif
    } else {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
        AVPacketSideData *sd = av_packet_side_data_new(&st->codecpar->coded_side_data, &st->codecpar->nb_coded_side_data,
                                                       LIGHT[which].in_stream, size, 0);
        to = sd == NULL ? NULL : sd->data;
#else
        to = av_stream_new_side_data(st, LIGHT[which].in_stream, size);
#endif
    }
    if (to == NULL) {
        return AVERROR(ENOMEM);
    }
    memcpy(to, data, size);
    return 0;
}

static int32_t say_light(encoder_t *e, const int64_t *light, int in_pictures) {
    int rc = 0;
    if (has_light(light, PION_FFMPEG_LIGHT_MOST, PION_FFMPEG_LIGHT_COLORS)) {
        const AVContentLightMetadata level = {.MaxCLL = (unsigned)light[PION_FFMPEG_LIGHT_MOST],
                                              .MaxFALL = (unsigned)light[PION_FFMPEG_LIGHT_AVERAGE]};
        rc = say(e->ctx, e->st, in_pictures, &level, sizeof(level));
    }
    if (rc >= 0 && has_light(light, PION_FFMPEG_LIGHT_COLORS, PION_FFMPEG_LIGHT_CELLS)) {
        AVMasteringDisplayMetadata *display = av_mastering_display_metadata_alloc();
        if (display == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        display->has_primaries = light[PION_FFMPEG_LIGHT_COLORS + 1] > 0;
        display->has_luminance = light[PION_FFMPEG_LIGHT_MAX] > 0;
        for (int i = 0; i < 8; i++) {
            *color_of(display, i) = (AVRational){(int)light[PION_FFMPEG_LIGHT_COLORS + i], COLOR_STEPS};
        }
        display->max_luminance = (AVRational){(int)light[PION_FFMPEG_LIGHT_MAX], LIGHT_STEPS};
        display->min_luminance = (AVRational){(int)light[PION_FFMPEG_LIGHT_MIN], LIGHT_STEPS};
        rc = say(e->ctx, e->st, in_pictures, display, sizeof(*display));
        av_free(display);
    }
    return status_of(rc);
}

// How many bits a second a picture of that size and rate deserves, for encoders whose own default is one number for all
// of them.
static int64_t usual_bits(const AVCodec *codec, int width, int height, AVRational rate) {
    const AVCodecDescriptor *d = avcodec_descriptor_get(codec->id);
    double fps = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 25;
    double much = pow((double)width * height / (1920.0 * 1080.0), 0.75) * pow(fps / 30, 0.75);
    double each = d != NULL && (d->props & AV_CODEC_PROP_INTRA_ONLY) != 0 ? 60e6
                  : strcmp(codec->name, "libopenh264") == 0 || strcmp(codec->name, "h264_mf") == 0 ? 20e6
                  : strcmp(codec->name, "h264_videotoolbox") == 0         ? 14e6
                  : codec->id == AV_CODEC_ID_H264                         ? 8e6
                  : codec->id == AV_CODEC_ID_HEVC || codec->id == AV_CODEC_ID_AV1 || codec->id == AV_CODEC_ID_VP9 ? 5e6
                                                                          : 14e6;
    return (int64_t)FFMIN(FFMAX(each * much, 200e3), 1e9);
}

// The same as a setting. OpenH264 needs more bits than others for a film with much going on, so it may take them, and is
// held back where a film needs few: no finer than this, which is about where x264's defaults end up there.
static void set_usual_rate(AVCodecContext *c, const AVCodec *codec, int width, int height, AVRational rate) {
    c->bit_rate = usual_bits(codec, width, height, rate);
    if (strcmp(codec->name, "libopenh264") == 0) {
        c->qmin = 24;
    } else if (strcmp(codec->name, "h264_mf") == 0) {
        // Whatever rate it is told it fills, with easy films too, and hard ones need more. So by how good it looks; the
        // rate is for an encoder of the graphics card that knows no such thing.
        (void)av_opt_set(c->priv_data, "rate_control", "quality", 0);
        (void)av_opt_set_int(c->priv_data, "quality", 65, 0);
    } else if (is_nvenc(codec->name)) {
        // The same here; FFmpeg then tells the card no rate at all. AV1 counts up to 63, the others up to 51.
        double worst = codec->id == AV_CODEC_ID_H264 ? 26 : codec->id == AV_CODEC_ID_HEVC ? 28 : 32;
        (void)av_opt_set_double(c->priv_data, "cq", worst, 0);
#if defined(__APPLE__) && TARGET_OS_OSX && defined(__aarch64__)
    } else if (strcmp(codec->name, "h264_videotoolbox") == 0 || strcmp(codec->name, "hevc_videotoolbox") == 0) {
        // The same here. Only Macs with Apple's own processor can, says FFmpeg; the others get the rate.
        c->flags |= AV_CODEC_FLAG_QSCALE;
        c->global_quality = 65 * FF_QP2LAMBDA;
#endif
    }
}

// OpenH264 and those of NVIDIA take 2 Mbit/s for every size when nobody says anything, and the encoders of Windows and macOS get
// 200 kbit/s from FFmpeg.
static int is_blind(const AVCodec *codec) {
    static const char *const BLIND[] = {"libopenh264", "h264_mf", "hevc_mf", "h264_videotoolbox", "hevc_videotoolbox"};
    for (size_t i = 0; i < sizeof(BLIND) / sizeof(BLIND[0]); i++) {
        if (strcmp(codec->name, BLIND[i]) == 0) {
            return 1;
        }
    }
    return is_nvenc(codec->name);
}

// By itself OpenH264 makes one keyframe for a film without cuts, so that no player can go to a place in it, and codes the
// numbers in the way for the simplest decoders, which takes a tenth more. As x264 does it: at least every 250 pictures,
// and High.
static void set_openh264(AVCodecContext *c, const AVDictionary *said) {
    c->gop_size = av_dict_get(said, "g", NULL, 0) == NULL ? 250 : c->gop_size;
    if (av_dict_get(said, "profile", NULL, 0) == NULL && av_dict_get(said, "coder", NULL, 0) == NULL) {
        c->profile = 100; // FFmpeg renamed the constant in 6.1
    }
}

// Whether the caller, or the encoder's own default, already says how good the pictures get.
static int is_quality_said(const AVCodec *codec, const AVCodecContext *c, const AVDictionary *options) {
    static const char *const SAY[] = {"b", "q", "qscale", "global_quality", "crf", "cq", "qp", "cqp", "rc", "qmin", "qmax", "quality",
                                      "rc_mode", "x264-params", "x265-params", "svtav1-params", "aom-params", "constant_bit_rate",
                                      "rate_control"};
    const AVCodecDescriptor *d = avcodec_descriptor_get(codec->id);
    int constant = c->bit_rate == 200000 || is_blind(codec);
    if (!constant || d == NULL || (d->props & AV_CODEC_PROP_LOSSY) == 0) {
        return 1;
    }
    for (size_t i = 0; i < sizeof(SAY) / sizeof(SAY[0]); i++) {
        if (av_dict_get(options, SAY[i], NULL, 0) != NULL) {
            return 1;
        }
    }
    return 0;
}

// Who encodes on a Mac: its chip or Apple's software, whichever the system takes, or the software alone.
static const char *const SOFTWARE[] = {"allow_sw", "require_sw"};

// Whether the chip of a Mac is to encode, and Apple's software where that does not take the pictures: the caller lets both, or
// says nothing and it is H.264. Not HEVC: there the software makes 10 bits of `yuv420p`, a little brighter.
static int takes_either(AVCodecContext *c, const AVCodec *codec, const AVDictionary *said) {
    int64_t is[] = {0, 0};
    int n = 0;
    for (int i = 0; i < 2; i++) {
        const AVDictionaryEntry *one = av_dict_get(said, SOFTWARE[i], NULL, AV_DICT_MATCH_CASE);
        if (one != NULL && (av_opt_set(c->priv_data, SOFTWARE[i], one->value, 0) < 0 ||
                            av_opt_get_int(c->priv_data, SOFTWARE[i], 0, &is[i]) < 0)) {
            return 0; // a value that it cannot have, which is refused when the encoder opens
        }
        n += one != NULL;
    }
    return is[1] == 0 && (is[0] != 0 || (n == 0 && strcmp(codec->name, "h264_videotoolbox") == 0));
}

#if defined(__APPLE__) && TARGET_OS_OSX
// Apple's software knows no quality, only a rate. One that the caller says stays, and is refused.
static void keep_to_rate(encoder_t *e) {
    if (e->is_usual && (e->ctx->flags & AV_CODEC_FLAG_QSCALE) != 0) {
        e->ctx->flags &= ~AV_CODEC_FLAG_QSCALE;
        e->ctx->global_quality = 0;
    }
}

// The chip of a Mac, or Apple's software where that does not take the pictures. Only trying tells: it takes H.264 of at most
// 4096 pixels either way, it has room for some 30 encoders, of all programs together, and a virtual machine may have none.
// Each is asked for alone, never with `allow_sw`, where the system chooses: it does so twice, since FFmpeg opens one encoder
// for the header and then one for the pictures, and nothing can play a film with the header of the chip and the pictures of the
// software. The chip is asked twice, as room comes and goes: an encoder that does not open costs 1 to 3 ms. FFmpeg says
// AVERROR_EXTERNAL when the system refuses. With any other error, of an option that there is not for one, nobody else is asked.
static int32_t open_either(const AVOutputFormat *of, encoder_t *e, const AVCodec *codec, const char *options,
                           const AVDictionary *more) {
    for (int turn = 0;; turn++) {
        int in_software = turn == 2;
        AVCodecContext *again = in_software ? NULL : same_again(e->ctx, codec);
        AVDictionary *who = NULL;
        int rc = av_dict_copy(&who, more, 0);
        rc = rc < 0 ? rc : av_dict_set(&who, SOFTWARE[in_software], in_software ? "1" : "0", 0);
        int32_t st = rc < 0 || (!in_software && again == NULL) ? PION_FFMPEG_E_NOMEM : 0;
        if (in_software) {
            keep_to_rate(e);
        }
        int is_over = st != 0 || in_software;
        st = st == 0 ? open_encoder(of, e, codec, options, who) : st;
        av_dict_free(&who);
        if (st != AVERROR_EXTERNAL || is_over) {
            avcodec_free_context(&again);
            return st;
        }
        avcodec_free_context(&e->ctx);
        e->ctx = again;
    }
}
#endif

// `open_encoder` for pictures.
static int32_t open_pictures(const AVOutputFormat *of, encoder_t *e, const AVCodec *codec, const char *options,
                             const AVDictionary *more) {
#if defined(__APPLE__) && TARGET_OS_OSX
    if (e->is_either) {
        return open_either(of, e, codec, options, more);
    }
    if (is_apples_software(e->ctx, codec)) {
        keep_to_rate(e);
    }
#endif
    return open_encoder(of, e, codec, options, more);
}

#if defined(PION_FFMPEG_TESTING)
// What an open writer's encoder of pictures was told of how good they get: bits a second, a quality in units of
// FF_QP2LAMBDA (0 = none), and the finest `qmin`. Then the value of an option of its own (`option`, NULL = none), -1 where
// it has none of that name.
void pion_ffmpeg_test_told(int64_t h, const char *option, int64_t told[4]) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_WRITER);
    const AVCodecContext *c = s != NULL ? ((const writer_t *)s->obj)->video.ctx : NULL;
    memset(told, 0xff, 4 * sizeof(*told));
    if (c != NULL) {
        told[0] = c->bit_rate;
        told[1] = (c->flags & AV_CODEC_FLAG_QSCALE) != 0 ? c->global_quality : 0;
        told[2] = c->qmin;
        if (option != NULL) {
            (void)av_opt_get_int(c->priv_data, option, 0, &told[3]);
        }
    }
    if (s != NULL) {
        release(s);
    }
}
#endif

// `stats`: the file of the statistics, with two passes.
static int32_t open_video(writer_t *w, const int64_t *cfg, const char *name, const char *pixel_format,
                          const char *options, const char *stats) {
    const AVCodec *codec = NULL;
    encoder_t *e = &w->video;
    int variable = cfg[PION_FFMPEG_WCFG_VARIABLE] != 0;
    int hdr = cfg[PION_FFMPEG_WCFG_TRANSFER] != PION_FFMPEG_TRANSFER_SDR;
    w->deep = cfg[PION_FFMPEG_WCFG_DEEP] != 0;
    if (variable && !keeps_times(w->fmt->oformat)) {
        return PION_FFMPEG_E_CONTAINER; // AVI, for one, would fill every tick with an empty picture
    }
    int32_t st = new_encoder(w, e, AVMEDIA_TYPE_VIDEO, name, usual_codec(w->fmt, AVMEDIA_TYPE_VIDEO), &codec);
    if (st != 0) {
        return st;
    }
    AVCodecContext *c = e->ctx;
    const AVCodecHWConfig *hw = NULL;
    int palette = codec->id == AV_CODEC_ID_GIF && (pixel_format[0] == 0 || strcmp(pixel_format, "pal8") == 0) &&
                  avfilter_get_by_name("palettegen") != NULL && avfilter_get_by_name("paletteuse") != NULL;
    if (palette) {
        c->pix_fmt = AV_PIX_FMT_PAL8;
    } else {
        st = pick_pixel_format(c, codec, pixel_format, w->deep || hdr, &c->pix_fmt);
    }
    if (st != 0) {
        hw = device_config(codec, pixel_format);
        if (hw == NULL) {
            return st;
        }
        c->pix_fmt = hdr ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12; // what every video device takes
    }
    if (hdr && !is_deep(c->pix_fmt)) {
        return PION_FFMPEG_E_NO_DEPTH; // BT.2100 knows no less, and with 8 bits skies have steps
    }
    enum AVPixelFormat format = c->pix_fmt;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(format);
    c->width = (int)cfg[PION_FFMPEG_WCFG_WIDTH];
    c->height = (int)cfg[PION_FFMPEG_WCFG_HEIGHT];
    if (desc == NULL || (c->width & ((1 << desc->log2_chroma_w) - 1)) != 0 ||
        (c->height & ((1 << desc->log2_chroma_h) - 1)) != 0) {
        return PION_FFMPEG_E_BAD_ARG; // 4:2:0 has no odd sizes
    }
    st = check_size(codec, c->width, c->height);
    if (st != 0) {
        return st;
    }
    c->framerate = (AVRational){(int)cfg[PION_FFMPEG_WCFG_FPS_NUM], (int)cfg[PION_FFMPEG_WCFG_FPS_DEN]};
    c->time_base = av_inv_q(c->framerate);
    e->clock = variable ? fine_clock(c->framerate) : c->time_base;
    e->last_tick = -1;
    e->shown = variable ? FFMAX(av_rescale_q(1, c->time_base, e->clock), 1) : 1;
    if (variable && counts_pictures(codec->id)) {
        e->times = calloc(TIMES, sizeof(*e->times));
        if (e->times == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
    } else if (variable) {
        c->time_base = e->clock;
        tell_ticks(c, e->shown);
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(61, 19, 100)
        // Before 7.1 those of NVIDIA take a B-frame to be a tick of the clock late, and no container accepts the times.
        c->max_b_frames = is_nvenc(codec->name) ? 0 : c->max_b_frames;
#endif
    }
    c->sample_aspect_ratio = (AVRational){1, 1};
    c->thread_count = (int)cfg[PION_FFMPEG_WCFG_THREADS];
    AVDictionary *said = NULL;
    st = parse_options(options, &said);
    if (st != 0) {
        av_dict_free(&said);
        return st;
    }
    e->is_usual = cfg[PION_FFMPEG_WCFG_VBITRATE] <= 0 && is_blind(codec) && !is_quality_said(codec, c, said);
    if (cfg[PION_FFMPEG_WCFG_VBITRATE] > 0) {
        c->bit_rate = cfg[PION_FFMPEG_WCFG_VBITRATE];
    } else if (e->is_usual) {
        set_usual_rate(c, codec, c->width, c->height, c->framerate);
    }
    if (strcmp(codec->name, "libopenh264") == 0) {
        set_openh264(c, said);
    }
    e->is_either = takes_either(c, codec, said);
    av_dict_free(&said);
    int full = 0;
    enum AVPixelFormat plain = plain_format(format, &full);
    enum AVColorSpace matrix = matrix_or_default(AVCOL_SPC_UNSPECIFIED, c->height);
    if (codec->id == AV_CODEC_ID_MJPEG || codec->id == AV_CODEC_ID_WEBP) {
        matrix = AVCOL_SPC_SMPTE170M; // whatever the size: these formats know no other
    }
    if (hdr) {
        matrix = AVCOL_SPC_BT2020_NCL;
    }
    if (is_yuv(plain)) {
        c->colorspace = matrix;
        c->color_range = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        c->color_primaries = matrix == AVCOL_SPC_BT709 ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M;
        c->color_trc = matrix == AVCOL_SPC_BT709 ? AVCOL_TRC_BT709 : AVCOL_TRC_SMPTE170M;
    } else if (is_grey(plain)) {
        c->color_range = AVCOL_RANGE_JPEG; // as swscale makes it: a film that does not say so counts as limited
    }
    if (hdr) {
        c->color_primaries = AVCOL_PRI_BT2020;
        c->color_trc = cfg[PION_FFMPEG_WCFG_TRANSFER] == PION_FFMPEG_TRANSFER_PQ ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_ARIB_STD_B67;
    }
    const int64_t *light = cfg + PION_FFMPEG_WCFG_LIGHT;
    st = hw != NULL ? use_device(w, c, hw) : 0;
    st = st == 0 ? say_light(e, light, 1) : st;
    if (st == 0 && w->tag_extras != NULL) {
        st = tag_for_encoder(w->tag_extras, AVMEDIA_TYPE_VIDEO, 0, e->st->index, &c->codec_tag);
        st = st == 0 ? kf_init_state(&e->kf, w->tag_extras, codec, 0) : st;
    }
    if (st == 0) {
        AVDictionary *more = NULL;
        st = stats != NULL ? set_pass(e, codec, (int)cfg[PION_FFMPEG_WCFG_PASS], stats, &more) : 0;
        st = st == 0 && e->kf != NULL ? kf_prepare_encoder(e->kf, codec, options, &more) : st;
        st = st == 0 ? open_pictures(w->fmt->oformat, e, codec, options, more) : st;
        av_dict_free(&more);
        c = e->ctx;
    }
    st = st == 0 ? say_light(e, light, 0) : st;
    if (st != 0) {
        return st;
    }
    if (!variable) {
        e->st->avg_frame_rate = c->framerate;
    }
    if (palette) {
        format = plain = AV_PIX_FMT_RGBA; // the graph does the rest
        int made = open_palette(w, c);
        if (made < 0) {
            return status_of(made);
        }
    }
    e->frame->format = format;
    e->frame->width = c->width;
    e->frame->height = c->height;
    e->frame->colorspace = c->colorspace;
    e->frame->color_range = c->color_range;
    e->frame->color_primaries = c->color_primaries;
    e->frame->color_trc = c->color_trc;
    int rc = av_frame_get_buffer(e->frame, 0);
    if (rc < 0) {
        return status_of(rc);
    }
    w->sws = sws_getContext(c->width, c->height, rgba_of(w->deep), c->width, c->height, plain,
                            SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INP, NULL, NULL, NULL);
    if (w->sws == NULL) {
        return AVERROR(ENOSYS);
    }
    if (w->deep && is_yuv(plain) && !full) {
        w->squeezed = malloc((size_t)c->width * (size_t)c->height * 8u);
        if (w->squeezed == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
    }
    if (is_yuv(plain)) {
        sws_setColorspaceDetails(w->sws, sws_getCoefficients(SWS_CS_DEFAULT), 1, sws_getCoefficients(matrix), full, 0,
                                 1 << 16, 1 << 16);
    }
    return 0;
}

// `cfg`: the ACFG cells of the track.
static int32_t open_audio(writer_t *w, encoder_t *e, const int64_t *cfg, int threads, const char *name,
                          const char *options) {
    const AVCodec *codec = NULL;
    int32_t st = new_encoder(w, e, AVMEDIA_TYPE_AUDIO, name, usual_codec(w->fmt, AVMEDIA_TYPE_AUDIO), &codec);
    if (st != 0) {
        return st;
    }
    AVCodecContext *c = e->ctx;
    e->in_rate = (int)cfg[PION_FFMPEG_ACFG_RATE];
    e->in_channels = (int)cfg[PION_FFMPEG_ACFG_CHANNELS];
    e->in_float = cfg[PION_FFMPEG_ACFG_FLOAT] != 0;
    c->sample_rate = pick_rate(c, codec, e->in_rate);
    c->sample_fmt = pick_sample_format(c, codec, e->in_float);
    c->time_base = e->clock = (AVRational){1, c->sample_rate};
    c->thread_count = threads;
    av_channel_layout_default(&c->ch_layout, e->in_channels);
    if (cfg[PION_FFMPEG_ACFG_BITRATE] > 0) {
        c->bit_rate = cfg[PION_FFMPEG_ACFG_BITRATE];
    }
    if (w->tag_extras != NULL) {
        int track_idx = (int)(e - w->audio);
        st = tag_for_encoder(w->tag_extras, AVMEDIA_TYPE_AUDIO, track_idx, e->st->index, &c->codec_tag);
        if (st != 0) {
            return st;
        }
    }
    st = open_encoder(w->fmt->oformat, e, codec, options, NULL);
    c = e->ctx;
    if (st != 0) {
        return st;
    }
    int rc = new_swr(&e->swr, &c->ch_layout, c->sample_fmt, c->sample_rate, &c->ch_layout,
                     format_of(e->in_float), e->in_rate);
    if (rc < 0) {
        return status_of(rc);
    }
    e->fifo = av_audio_fifo_alloc(c->sample_fmt, e->in_channels, 1024);
    return e->fifo == NULL ? PION_FFMPEG_E_NOMEM : 0;
}

static int32_t check_writer_cfg(const int64_t *cfg) {
    if (cfg == NULL || cfg[PION_FFMPEG_WCFG_THREADS] < 0 || cfg[PION_FFMPEG_WCFG_THREADS] > 1024 ||
        cfg[PION_FFMPEG_WCFG_TRACKS] < 0 || cfg[PION_FFMPEG_WCFG_SUBTITLES] < 0 ||
        (cfg[PION_FFMPEG_WCFG_VIDEO] == 0 && cfg[PION_FFMPEG_WCFG_TRACKS] == 0 && cfg[PION_FFMPEG_WCFG_SUBTITLES] == 0) ||
        cfg[PION_FFMPEG_WCFG_TRANSFER] < PION_FFMPEG_TRANSFER_SDR || cfg[PION_FFMPEG_WCFG_TRANSFER] > PION_FFMPEG_TRANSFER_HLG ||
        cfg[PION_FFMPEG_WCFG_VTAGS] < 0 || (cfg[PION_FFMPEG_WCFG_VIDEO] == 0 && cfg[PION_FFMPEG_WCFG_VARIABLE] != 0) ||
        check_light(cfg + PION_FFMPEG_WCFG_LIGHT) != 0 ||
        (cfg[PION_FFMPEG_WCFG_TRANSFER] == PION_FFMPEG_TRANSFER_SDR && has_light(cfg, PION_FFMPEG_WCFG_LIGHT, PION_FFMPEG_WCFG_PASS)) ||
        cfg[PION_FFMPEG_WCFG_PASS] < 0 || cfg[PION_FFMPEG_WCFG_PASS] > 2 ||
        (cfg[PION_FFMPEG_WCFG_PASS] != 0 && (cfg[PION_FFMPEG_WCFG_VIDEO] == 0 || cfg[PION_FFMPEG_WCFG_VBITRATE] <= 0)) ||
        (cfg[PION_FFMPEG_WCFG_PASS] == 1 && (cfg[PION_FFMPEG_WCFG_TRACKS] != 0 || cfg[PION_FFMPEG_WCFG_SUBTITLES] != 0))) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (cfg[PION_FFMPEG_WCFG_TRACKS] > PION_FFMPEG_MAX_TRACKS ||
        cfg[PION_FFMPEG_WCFG_SUBTITLES] > PION_FFMPEG_MAX_TRACKS || cfg[PION_FFMPEG_WCFG_VTAGS] > PION_FFMPEG_MAX_TAGS) {
        return PION_FFMPEG_E_LIMIT;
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
    const int64_t *track = cfg + PION_FFMPEG_WCFG_CELLS;
    for (int64_t i = 0; i < cfg[PION_FFMPEG_WCFG_TRACKS]; i++, track += PION_FFMPEG_ACFG_CELLS) {
        if (track[PION_FFMPEG_ACFG_RATE] <= 0 || track[PION_FFMPEG_ACFG_RATE] > PION_FFMPEG_MAX_RATE ||
            track[PION_FFMPEG_ACFG_CHANNELS] <= 0 || track[PION_FFMPEG_ACFG_CHANNELS] > PION_FFMPEG_MAX_CHANNELS ||
            track[PION_FFMPEG_ACFG_BITRATE] < 0 || track[PION_FFMPEG_ACFG_TAGS] < 0) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        if (track[PION_FFMPEG_ACFG_TAGS] > PION_FFMPEG_MAX_TAGS) {
            return PION_FFMPEG_E_LIMIT;
        }
    }
    for (int64_t i = 0, cues = 0; i < cfg[PION_FFMPEG_WCFG_SUBTITLES]; i++) {
        int64_t n = track[PION_FFMPEG_SCFG_CUES];
        if (n < 0 || track[PION_FFMPEG_SCFG_TAGS] < 0) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        if (n > PION_FFMPEG_MAX_CUES - cues || track[PION_FFMPEG_SCFG_TAGS] > PION_FFMPEG_MAX_TAGS) {
            return PION_FFMPEG_E_LIMIT;
        }
        cues += n;
        track += PION_FFMPEG_SCFG_CELLS;
        for (int64_t k = 0; k < n; k++, track += 2) {
            if (track[0] < 0 || track[1] <= track[0] || track[1] > FAR_US / 2) {
                return PION_FFMPEG_E_BAD_ARG;
            }
        }
    }
    return 0;
}

// How many strings the configuration needs in `names`.
static int64_t count_names(const int64_t *cfg) {
    int64_t n = 5 + (cfg[PION_FFMPEG_WCFG_PASS] != 0) + 2 * cfg[PION_FFMPEG_WCFG_VTAGS];
    const int64_t *track = cfg + PION_FFMPEG_WCFG_CELLS;
    for (int64_t i = 0; i < cfg[PION_FFMPEG_WCFG_TRACKS]; i++, track += PION_FFMPEG_ACFG_CELLS) {
        n += 2 + 2 * track[PION_FFMPEG_ACFG_TAGS];
    }
    for (int64_t i = 0; i < cfg[PION_FFMPEG_WCFG_SUBTITLES]; i++) {
        n += 1 + 2 * (track[PION_FFMPEG_SCFG_TAGS] + track[PION_FFMPEG_SCFG_CUES]);
        track += PION_FFMPEG_SCFG_CELLS + 2 * track[PION_FFMPEG_SCFG_CUES];
    }
    return n;
}

static const char *next_name(const char **names) {
    const char *name = *names;
    *names += strlen(name) + 1;
    return name;
}

static int32_t next_tags(const char **names, int64_t n, AVDictionary **to) {
    for (; n > 0; n--) {
        const char *key = next_name(names);
        const char *value = next_name(names);
        if (key[0] == 0) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        int rc = av_dict_set(to, key, value, 0);
        if (rc < 0) {
            return status_of(rc);
        }
    }
    return 0;
}

// What a file says of itself besides its streams, as the caller gave it.
typedef struct about {
    const char *text; // name and value of each tag, then the title of each chapter
    int64_t text_len;
    const int64_t *cells;
    const uint8_t *cover;
    int64_t cover_len;
    struct extras *extras; // or NULL
} about_t;

// Dispositions, attachments and timecodes: pion_ffmpeg_streams.h, at the end.
typedef struct extras extras_t;
static int32_t extras_put(AVFormatContext *out, extras_t *x);
static int display_has_spec(const extras_t *x);
static int32_t bsf_says(int32_t rc, const char *fmt, ...);

static int32_t check_about(const about_t *a) {
    const int64_t *c = a->cells;
    if (c == NULL || c[PION_FFMPEG_MCFG_TAGS] < 0 || c[PION_FFMPEG_MCFG_CHAPTERS] < 0 || a->text_len < 0 ||
        a->cover_len < 0 || (a->text_len > 0 && (a->text == NULL || a->text[a->text_len - 1] != 0)) ||
        (a->cover == NULL && a->cover_len != 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (c[PION_FFMPEG_MCFG_TAGS] > PION_FFMPEG_MAX_TAGS || c[PION_FFMPEG_MCFG_CHAPTERS] > PION_FFMPEG_MAX_CHAPTERS ||
        a->cover_len > PION_FFMPEG_MAX_COVER) {
        return PION_FFMPEG_E_LIMIT;
    }
    int64_t given = 0;
    for (int64_t i = 0; i < a->text_len; i++) {
        given += a->text[i] == 0;
    }
    if (given != 2 * c[PION_FFMPEG_MCFG_TAGS] + c[PION_FFMPEG_MCFG_CHAPTERS]) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    const int64_t *at = c + PION_FFMPEG_MCFG_CELLS;
    for (int64_t i = 0; i < c[PION_FFMPEG_MCFG_CHAPTERS]; i++, at += 2) {
        if (at[0] < 0 || at[1] <= at[0] || at[1] > FAR_US / 2 || (i > 0 && at[0] <= at[-2])) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    return 0;
}

// Some tags tell what wrote the file they were read from.
static int drop_container_tags(AVDictionary **tags) {
    static const char *const of_container[] = {"major_brand", "minor_version", "compatible_brands", "encoder"};
    int rc = 0;
    for (int i = 0; rc >= 0 && i < 4; i++) {
        rc = av_dict_set(tags, of_container[i], NULL, 0);
    }
    return rc;
}

// Appends a chapter (us), without a title so far; NULL without memory.
static AVChapter *add_chapter(AVFormatContext *out, int64_t start, int64_t end) {
    AVChapter **list = av_realloc_array(out->chapters, out->nb_chapters + 1u, sizeof(*list));
    if (list == NULL) {
        return NULL;
    }
    out->chapters = list;
    AVChapter *c = av_mallocz(sizeof(*c));
    if (c != NULL) {
        list[out->nb_chapters++] = c;
        c->id = (int64_t)out->nb_chapters;
        c->time_base = US;
        c->start = start;
        c->end = end;
    }
    return c;
}

static int big16(const uint8_t *p) { return p[0] << 8 | p[1]; }

// The kind and size of a JPEG or PNG picture; AV_CODEC_ID_NONE when it is neither.
static enum AVCodecID picture_of(const uint8_t *data, int64_t len, int *width, int *height) {
    static const uint8_t png[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    enum AVCodecID id = AV_CODEC_ID_NONE;
    *width = *height = 0;
    if (len >= 33 && memcmp(data, png, sizeof(png)) == 0) {
        id = big16(data + 16) != 0 || big16(data + 20) != 0 ? AV_CODEC_ID_NONE : AV_CODEC_ID_PNG; // 65535 at most
        *width = big16(data + 18);
        *height = big16(data + 22);
    } else if (len >= 4 && big16(data) == 0xffd8) {
        for (int64_t at = 2; at + 9 <= len && data[at] == 0xff;) {
            int marker = data[at + 1];
            if (marker == 0xff) { // filling
                at++;
                continue;
            }
            if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
                id = AV_CODEC_ID_MJPEG;
                *height = big16(data + at + 5);
                *width = big16(data + at + 7);
                break;
            }
            if (marker == 0xda || marker == 0xd9) { // pixels, or the end
                break;
            }
            if (marker == 0x01) { // stands alone, without a length
                at += 2;
                continue;
            }
            at += 2 + big16(data + at + 2);
        }
    }
    return *width > 0 && *height > 0 ? id : AV_CODEC_ID_NONE;
}

// How a container holds a cover.
enum { COVER_NONE, COVER_PACKET, COVER_ATTACHMENT };

static int cover_place(const AVOutputFormat *of) { // FFmpeg takes one for MOV too, but does not write it
    if (av_match_name(of->name, "mp4,ipod") || av_match_name("mp3", of->name) || av_match_name("flac", of->name)) {
        return COVER_PACKET;
    }
    return av_match_name("matroska", of->name) ? COVER_ATTACHMENT : COVER_NONE;
}

// Turns `st` into Matroska's kind of cover: a file inside, which goes out with the header.
static int attach_cover(AVStream *st, const uint8_t *data, int size, enum AVCodecID id) {
    AVCodecParameters *par = st->codecpar;
    uint8_t *copy = av_mallocz((size_t)size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (copy == NULL) {
        return AVERROR(ENOMEM);
    }
    memcpy(copy, data, (size_t)size);
    av_freep(&par->extradata);
    par->extradata = copy;
    par->extradata_size = size;
    par->codec_type = AVMEDIA_TYPE_ATTACHMENT;
    par->codec_id = id;
    par->codec_tag = 0;
    st->disposition = 0;
    // Players look for this name.
    int rc = av_dict_set(&st->metadata, "filename", id == AV_CODEC_ID_PNG ? "cover.png" : "cover.jpg", 0);
    return rc < 0 ? rc : av_dict_set(&st->metadata, "mimetype", id == AV_CODEC_ID_PNG ? "image/png" : "image/jpeg", 0);
}

// Writes a cover's only packet, right behind the header.
static int write_cover(AVFormatContext *fmt, int index, AVPacket *pkt) {
    pkt->stream_index = index;
    pkt->pts = pkt->dts = 0;
    pkt->duration = 0;
    pkt->pos = -1;
    return WHY(av_interleaved_write_frame(fmt, pkt));
}

// Puts tags and chapters into the output's description, before its header, and the picture into `*cover`, for
// add_cover to go on with.
static int32_t describe(AVFormatContext *out, const about_t *a, AVPacket **cover) {
    const char *text = a->text;
    int32_t st = next_tags(&text, a->cells[PION_FFMPEG_MCFG_TAGS], &out->metadata);
    int rc = st == 0 ? drop_container_tags(&out->metadata) : 0;
    const int64_t *at = a->cells + PION_FFMPEG_MCFG_CELLS;
    int64_t n = a->cells[PION_FFMPEG_MCFG_CHAPTERS];
    for (int64_t i = 0; st == 0 && rc >= 0 && i < n; i++) {
        int64_t end = i + 1 < n && at[2 * i + 1] > at[2 * i + 2] ? at[2 * i + 2] : at[2 * i + 1];
        AVChapter *c = add_chapter(out, at[2 * i], end);
        rc = c == NULL ? AVERROR(ENOMEM) : av_dict_set(&c->metadata, "title", next_name(&text), 0);
    }
    if (st == 0 && rc >= 0 && a->cover != NULL) {
        int width, height;
        if (picture_of(a->cover, a->cover_len, &width, &height) == AV_CODEC_ID_NONE) {
            return PION_FFMPEG_E_BAD_COVER;
        }
        if (cover_place(out->oformat) == COVER_NONE) {
            return PION_FFMPEG_E_CONTAINER;
        }
        *cover = av_packet_alloc();
        rc = *cover == NULL ? AVERROR(ENOMEM) : av_new_packet(*cover, (int)a->cover_len);
        if (rc >= 0) {
            memcpy((*cover)->data, a->cover, (size_t)a->cover_len);
            (*cover)->flags |= AV_PKT_FLAG_KEY;
        }
    }
    return st != 0 ? st : rc < 0 ? status_of(rc) : 0;
}

// Makes the stream of `*cover`, the last one of the output. The packet stays for write_cover, or goes where the
// header holds the picture.
static int add_cover(AVFormatContext *out, AVPacket **cover) {
    if (*cover == NULL) {
        return 0;
    }
    AVStream *to = avformat_new_stream(out, NULL);
    if (to == NULL) {
        return AVERROR(ENOMEM);
    }
    AVCodecParameters *par = to->codecpar;
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id = picture_of((*cover)->data, (*cover)->size, &par->width, &par->height);
    to->disposition = AV_DISPOSITION_ATTACHED_PIC;
    int rc = 0;
    if (cover_place(out->oformat) == COVER_ATTACHMENT) {
        rc = attach_cover(to, (*cover)->data, (*cover)->size, par->codec_id);
        av_packet_free(cover);
    }
    return rc;
}

static int is_mp4(const AVOutputFormat *of) {
    return av_match_name(of->name, "mp4,mov,ipod,3gp,3g2") != 0;
}

// Sets the container's options now, before the file is touched, and not with the header.
static int32_t set_container(AVFormatContext *fmt, const char *options, int index_first, int in_memory) {
    if (index_first && !is_mp4(fmt->oformat)) {
        return PION_FFMPEG_E_MP4_ONLY;
    }
    AVDictionary *dict = NULL;
    int32_t st = parse_options(options, &dict);
    if (st == 0) {
        int rc = WHY(av_opt_set_dict2(fmt, &dict, AV_OPT_SEARCH_CHILDREN));
        if (rc >= 0 && index_first) {
            rc = av_opt_set(fmt->priv_data, "movflags", "+faststart", 0);
        }
        st = rc < 0 ? status_of(rc) : av_dict_count(dict) != 0 ? unknown_option(fmt->oformat->name, dict) : 0;
    }
    if (st == 0) {
        st = check_preload(fmt->oformat, fmt->audio_preload);
    }
    if (st == 0 && in_memory && is_mov(fmt->oformat) && strcmp(fmt->oformat->name, "ismv") != 0 &&
        av_opt_flag_is_set(fmt->priv_data, "movflags", "faststart")) {
        st = PION_FFMPEG_E_BAD_ARG; // it reads the file again to move the index; ISMV has none and ignores the flag
    }
    av_dict_free(&dict);
    return st;
}

// The text subtitles a container has by itself.
static enum AVCodecID cue_codec(const AVOutputFormat *of) {
    enum AVCodecID id = is_mp4(of) ? AV_CODEC_ID_MOV_TEXT
                        : av_match_name("matroska", of->name) ? AV_CODEC_ID_SUBRIP // its own is ASS
                                                              : of->subtitle_codec;
    return id == AV_CODEC_ID_MOV_TEXT || id == AV_CODEC_ID_SUBRIP || id == AV_CODEC_ID_ASS || id == AV_CODEC_ID_WEBVTT
               ? id
               : AV_CODEC_ID_NONE;
}

// How cues look that say nothing of it, as FFmpeg itself has it.
static const char SCRIPT_HEAD[] =
    "[Script Info]\r\nScriptType: v4.00+\r\nPlayResX: 384\r\nPlayResY: 288\r\nScaledBorderAndShadow: yes\r\n"
    "YCbCr Matrix: None\r\n\r\n[V4+ Styles]\r\n"
    "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, "
    "StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, "
    "Encoding\r\nStyle: Default,Arial,16,&Hffffff,&Hffffff,&H0,&H0,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\r\n\r\n"
    "[Events]\r\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\r\n";

static int32_t open_cue_encoder(const char *name, enum AVCodecID id, AVCodecContext **out) {
    const AVCodec *codec = name[0] != 0 ? avcodec_find_encoder_by_name(name) : avcodec_find_encoder(id);
    if (codec == NULL) {
        return no_encoder(name, id);
    }
    if (codec->id != AV_CODEC_ID_MOV_TEXT && codec->id != AV_CODEC_ID_SUBRIP && codec->id != AV_CODEC_ID_ASS &&
        codec->id != AV_CODEC_ID_WEBVTT) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    AVCodecContext *c = *out = avcodec_alloc_context3(codec);
    if (c == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    c->time_base = US;
    c->subtitle_header = (uint8_t *)av_strdup(SCRIPT_HEAD);
    c->subtitle_header_size = (int)strlen(SCRIPT_HEAD);
    int rc = c->subtitle_header == NULL ? AVERROR(ENOMEM) : avcodec_open2(c, codec, NULL);
    return rc < 0 ? status_of(rc) : 0;
}

static int32_t encode_cue(AVCodecContext *c, const cue_t *cue, int64_t order, AVPacket **out) {
    AVBPrint line;
    av_bprint_init(&line, 0, INT32_MAX);
    av_bprintf(&line, "%" PRId64 ",0,Default,,0,0,0,,", order);
    put_line(&line, cue->line, c->codec_id);
    // Codes grow: `{\c&HFF&}` is `<font color="#ff0000">` in SubRip.
    int64_t cap = (int64_t)line.len * 8 + 4096;
    uint8_t *buf = cap > INT32_MAX / 2 ? NULL : av_malloc((size_t)cap);
    AVPacket *pkt = *out = av_packet_alloc();
    int failed = pkt == NULL || buf == NULL || !av_bprint_is_complete(&line);
    int rc = cap > INT32_MAX / 2 ? PION_FFMPEG_E_LIMIT : failed ? AVERROR(ENOMEM) : 0;
    if (rc >= 0) {
        AVSubtitleRect rect = {0}, *rects[1] = {&rect};
        AVSubtitle sub = {0};
        rect.type = SUBTITLE_ASS;
        rect.ass = line.str;
        sub.format = 1;
        sub.num_rects = 1;
        sub.rects = rects;
        sub.pts = cue->start;
        sub.end_display_time = (uint32_t)FFMIN((cue->end - cue->start) / 1000, UINT32_MAX - 1);
        int size = rc = avcodec_encode_subtitle(c, buf, (int)cap, &sub);
        rc = rc < 0 ? rc : av_new_packet(pkt, size);
        if (rc >= 0) {
            memcpy(pkt->data, buf, (size_t)size);
            pkt->pts = pkt->dts = cue->start;
            pkt->duration = cue->end - cue->start;
            pkt->flags |= AV_PKT_FLAG_KEY;
        }
    }
    av_free(buf);
    av_bprint_finalize(&line, NULL);
    return rc < 0 ? status_of(rc) : 0;
}

// `at` has start and end of each cue, `*names` its text and the styled one.
static int32_t read_cues(const char **names, const int64_t *at, int64_t *n, cue_t *cues) {
    int64_t given = *n;
    *n = 0;
    for (int64_t i = 0; i < given; i++) {
        const char *text = next_name(names), *styled = next_name(names);
        AVBPrint plain, line;
        av_bprint_init(&plain, 0, INT32_MAX);
        av_bprint_init(&line, 0, INT32_MAX);
        put_escaped(&line, text);
        put_plain(&plain, styled);
        AVBPrint same;
        av_bprint_init(&same, 0, INT32_MAX);
        put_plain(&same, line.str); // as the text is, but for its line ends
        int complete = av_bprint_is_complete(&plain) && av_bprint_is_complete(&line) && av_bprint_is_complete(&same);
        if (complete && styled[0] != 0 && strcmp(plain.str, same.str) == 0) {
            av_bprint_clear(&line);
            for (; *styled != 0; styled++) {
                if (*styled == '\n') {
                    av_bprintf(&line, "\\N");
                } else if (*styled != '\r') {
                    av_bprint_chars(&line, *styled, 1);
                }
            }
        }
        complete &= av_bprint_is_complete(&line);
        int shows = same.str[strspn(same.str, " \n\t")] != 0;
        av_bprint_finalize(&plain, NULL);
        av_bprint_finalize(&same, NULL);
        cue_t *c = &cues[*n];
        int rc = av_bprint_finalize(&line, complete && shows ? &c->line : NULL);
        if (!complete || rc < 0) {
            return PION_FFMPEG_E_NOMEM;
        }
        if (shows) {
            c->start = at[2 * i];
            c->end = at[2 * i + 1];
            c->order = (*n)++;
        }
    }
    return 0;
}

static int32_t open_subtitles(writer_t *w, subtitles_t *s, const int64_t *cfg, const char **names) {
    const char *name = next_name(names);
    enum AVCodecID id = cue_codec(w->fmt->oformat);
    if (name[0] == 0 && id == AV_CODEC_ID_NONE) {
        return PION_FFMPEG_E_CONTAINER;
    }
    s->st = avformat_new_stream(w->fmt, NULL);
    if (s->st == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int32_t st = next_tags(names, cfg[PION_FFMPEG_SCFG_TAGS], &s->st->metadata);
    AVCodecContext *c = NULL;
    st = st == 0 ? open_cue_encoder(name, id, &c) : st;
    if (st == 0 && avformat_query_codec(w->fmt->oformat, c->codec_id, FF_COMPLIANCE_NORMAL) == 0) {
        st = PION_FFMPEG_E_CONTAINER;
    }
    int64_t n = cfg[PION_FFMPEG_SCFG_CUES];
    cue_t *cues = calloc((size_t)n + 1, sizeof(*cues));
    st = st == 0 && cues == NULL ? PION_FFMPEG_E_NOMEM : st;
    if (st == 0) {
        st = read_cues(names, cfg + PION_FFMPEG_SCFG_CELLS, &n, cues);
    }
    if (st == 0) {
        qsort(cues, (size_t)n, sizeof(*cues), by_start);
        st = c->codec_id == AV_CODEC_ID_MOV_TEXT ? one_at_a_time(&cues, &n) : 0;
    }
    if (st == 0) {
        s->cues = calloc((size_t)n + 1, sizeof(*s->cues));
        st = s->cues == NULL ? PION_FFMPEG_E_NOMEM : 0;
    }
    while (st == 0 && s->n < n) {
        st = encode_cue(c, &cues[s->n], s->n, &s->cues[s->n]);
        s->n++;
    }
    free_cues(cues, cues == NULL ? 0 : n);
    if (st == 0) {
        int rc = avcodec_parameters_from_context(s->st->codecpar, c);
        s->st->time_base = US;
        st = rc < 0 ? status_of(rc) : 0;
    }
    avcodec_free_context(&c);
    return st;
}

// Writes the cues that start by `until_us`, among the packets they belong to.
static int write_cues(writer_t *w, int64_t until_us) {
    int rc = 0;
    for (int i = 0; i < w->n_subtitles; i++) {
        subtitles_t *s = &w->subtitles[i];
        while (rc >= 0 && s->next < s->n && s->cues[s->next]->pts <= until_us) {
            AVPacket *pkt = s->cues[s->next++];
            int64_t end = av_rescale_q(pkt->pts + pkt->duration, US, s->st->time_base);
            pkt->pts = pkt->dts = av_rescale_q(pkt->pts, US, s->st->time_base);
            pkt->duration = FFMAX(end - pkt->pts, 1);
            pkt->stream_index = s->st->index;
            rc = or_lost(w, WHY(av_interleaved_write_frame(w->fmt, pkt)), 0);
        }
    }
    return rc;
}

#if !defined(__EMSCRIPTEN__)
// Everything the format opens goes through the list, and what goes past it is refused.
static int32_t prepare_output(writer_t *w, const char *url) {
    const AVOutputFormat *of = w->fmt->oformat;
    int tee = strcmp(of->name, "tee") == 0;
    int32_t st = net_attach(w->net, w->fmt);
    if (st == 0 && !tee && !opens_by_asking(of) && (w->net->remote ? strcmp(of->name, "rtsp") != 0 : !stays_local(of))) {
        st = PION_FFMPEG_E_BAD_ARG;
    }
    if (st == 0 && (of->flags & AVFMT_NOFILE) != 0 && w->net->remote) { // there is no protocol to take the options
        int rc = 0;
        if (strncmp(url, "rtsps:", 6) == 0 && LIBAVFORMAT_VERSION_MAJOR >= 62) {
            rc = av_dict_copy(&w->net->extra, w->net->tls, 0);
        }
        rc = rc < 0 ? rc : av_opt_set_dict2(w->fmt, &w->net->extra, AV_OPT_SEARCH_CHILDREN);
        st = rc < 0 ? status_of(rc) : av_dict_count(w->net->extra) != 0 ? PION_FFMPEG_E_BAD_OPTION : 0;
    }
    // Now that all options are set, check what it will open in turn, before the first file is touched.
    if (st == 0 && tee) {
        char *told = NULL;
        st = check_outputs(w->net, w->fmt, url, &told);
        listen_to_log(0);
        if (st == 0) {
            av_free(w->fmt->url);
            w->fmt->url = told;
        }
    } else if (st == 0 && is_segment(of)) {
        st = check_pieces(w->fmt, of, url, NULL);
    }
    int64_t flag = 0;
    if (st == 0 && strcmp(of->name, "dash") == 0) {
        st = check_dash(w->net, of, av_opt_get_int(w->fmt->priv_data, "single_file", 0, &flag) < 0 || flag != 0);
    }
    // Its outputs would be opened and written by threads of FFmpeg's own, behind one more reading of the address: what
    // `check_outputs` saw would not hold, and nobody there knows of this writer, its secrets and its `Cancel`.
    if (st == 0 && tee && (av_opt_get_int(w->fmt->priv_data, "use_fifo", 0, &flag) < 0 || flag != 0)) {
        st = PION_FFMPEG_E_BAD_ARG;
    }
    return st;
}
#endif

// The encoders are opened before the file is, so that a refused configuration leaves no file behind
// and truncates none. `names` holds count_names() strings, `about` was checked.
static int32_t writer_start(writer_t *w, const char *url, const char *names, const int64_t *cfg, const about_t *about) {
    w->pkt = av_packet_alloc();
    if (w->pkt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    const char *format = next_name(&names);
    w->in_memory = url == NULL;
#if !defined(__EMSCRIPTEN__)
    int remote = w->net != NULL && w->net->remote;
    if (remote && cfg[PION_FFMPEG_WCFG_INDEX_FIRST] != 0) {
        return PION_FFMPEG_E_BAD_ARG; // it is written twice
    }
    if (remote && format[0] == 0 && SCHEMES[scheme_of(url)].format != NULL) {
        format = SCHEMES[scheme_of(url)].format;
    }
#endif
    int32_t rc = output_new(&w->fmt, format, url);
    if (rc < 0) {
        return rc;
    }
    if (w->in_memory && ((w->fmt->oformat->flags & AVFMT_NOFILE) != 0 || cfg[PION_FFMPEG_WCFG_INDEX_FIRST] != 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int32_t st = set_container(w->fmt, next_name(&names), cfg[PION_FFMPEG_WCFG_INDEX_FIRST] != 0, w->in_memory);
    if (st == 0 && w->outlet != NULL) {
        st = outlet_prepare(w->fmt);
    }
#if !defined(__EMSCRIPTEN__)
    if (st == 0 && w->net != NULL) {
        st = prepare_output(w, url);
    }
#endif
    const char *encoder = next_name(&names), *pixel_format = next_name(&names), *options = next_name(&names);
    const char *stats = cfg[PION_FFMPEG_WCFG_PASS] != 0 ? next_name(&names) : NULL;
    if (stats != NULL && stats[0] == 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (st == 0 && cfg[PION_FFMPEG_WCFG_VIDEO] == 0 && kf_has_spec(about->extras)) {
        st = PION_FFMPEG_E_BAD_ARG;
    }
    w->tag_extras = about->extras;
    if (st == 0 && cfg[PION_FFMPEG_WCFG_VIDEO] != 0) {
        st = open_video(w, cfg, encoder, pixel_format, options, stats);
        if (st == 0) {
            st = next_tags(&names, cfg[PION_FFMPEG_WCFG_VTAGS], &w->video.st->metadata);
        }
    }
    const int64_t *track = cfg + PION_FFMPEG_WCFG_CELLS;
    for (int i = 0; i < (int)cfg[PION_FFMPEG_WCFG_TRACKS] && st == 0; i++, track += PION_FFMPEG_ACFG_CELLS) {
        encoder_t *e = &w->audio[i];
        w->n_audio = i + 1;
        encoder = next_name(&names);
        options = next_name(&names);
        st = open_audio(w, e, track, (int)cfg[PION_FFMPEG_WCFG_THREADS], encoder, options);
        if (st == 0) {
            st = next_tags(&names, track[PION_FFMPEG_ACFG_TAGS], &e->st->metadata);
        }
    }
    w->tag_extras = NULL;
    int64_t cues = 0;
    for (int i = 0; i < (int)cfg[PION_FFMPEG_WCFG_SUBTITLES] && st == 0; i++) {
        w->n_subtitles = i + 1;
        st = open_subtitles(w, &w->subtitles[i], track, &names);
        track += PION_FFMPEG_SCFG_CELLS + 2 * track[PION_FFMPEG_SCFG_CUES];
        cues += w->subtitles[i].n;
    }
    // Without a single packet FFmpeg writes a Matroska file that nothing can read, and an empty .srt is no SubRip.
    if (st == 0 && w->n_subtitles > 0 && cues == 0 && w->video.ctx == NULL && w->n_audio == 0) {
        st = PION_FFMPEG_E_EMPTY;
    }
    if (st == 0) {
        st = describe(w->fmt, about, &w->cover);
    }
    if (st == 0 && display_has_spec(about->extras)) {
        st = bsf_says(PION_FFMPEG_E_BAD_ARG,
                      "rotation and mirrored are only for stream copy; use a filter or ReadOptions.upright when encoding");
    }
    if (st == 0) {
        rc = add_cover(w->fmt, &w->cover);
        st = rc < 0 ? status_of(rc) : extras_put(w->fmt, about->extras);
    }
    // A file of subtitles is one stream of them.
    const AVOutputFormat *of = w->fmt->oformat;
    if (st == 0 && w->n_subtitles > 0 && of->video_codec == AV_CODEC_ID_NONE && of->audio_codec == AV_CODEC_ID_NONE &&
        w->fmt->nb_streams > 1) {
        st = PION_FFMPEG_E_CONTAINER;
    }
    if (st == 0 && cfg[PION_FFMPEG_WCFG_PASS] == 1) { // no output but the statistics
        w->measured = file_url(stats);
        if (w->measured == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        rc = passes_of(w->video.ctx->codec) == IN_TEXT ? avio_open(&w->stats, w->measured, AVIO_FLAG_WRITE) : 0;
        return rc < 0 ? status_of(rc) : 0;
    }
    if (st != 0) {
        return st;
    }
    if (w->outlet != NULL) {
        rc = outlet_pb(w->outlet, w->fmt, w->video.ctx != NULL);
    } else if ((of->flags & AVFMT_NOFILE) == 0) {
#if defined(__EMSCRIPTEN__)
        rc = w->in_memory ? avio_open_dyn_buf(&w->fmt->pb) : avio_open(&w->fmt->pb, url, AVIO_FLAG_WRITE);
#else
        rc = w->in_memory ? avio_open_dyn_buf(&w->fmt->pb)
                          : net_open(w->fmt, &w->fmt->pb, url, AVIO_FLAG_WRITE, &w->net->extra);
        if (rc >= 0 && !w->in_memory && av_dict_count(w->net->extra) != 0) {
            return PION_FFMPEG_E_BAD_OPTION;
        }
#endif
    } else {
        watch_pieces(w);
    }
    if (rc >= 0) {
        rc = or_lost(w, WHY(avformat_write_header(w->fmt, NULL)), 0);
        w->header_open = rc >= 0;
        w->tee_open = rc >= 0 && strcmp(of->name, "tee") == 0;
    }
    if (rc >= 0 && w->cover != NULL) {
        rc = write_cover(w->fmt, (int)w->fmt->nb_streams - 1, w->cover);
        av_packet_free(&w->cover);
    }
    return rc < 0 ? status_of(rc) : 0;
}

// What can be told of the arguments before anything is opened.
static int32_t check_writer(const char *path, int64_t path_len, const char *names, int64_t names_len,
                            const int64_t *cfg, const about_t *about) {
    int32_t st = check_writer_cfg(cfg);
    if (st == 0) {
        st = check_about(about);
    }
    if (st != 0) {
        return st;
    }
    if ((path != NULL ? !is_text(path, path_len) || path_len == 0 : path_len != 0) || names == NULL || names_len <= 0 ||
        names[names_len - 1] != 0 || (path == NULL && names[0] == 0) ||
        (path != NULL && cfg[PION_FFMPEG_WCFG_PASS] == 1)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int64_t given = 0;
    for (int64_t i = 0; i < names_len; i++) {
        given += names[i] == 0;
    }
    if (given != count_names(cfg) || (cfg[PION_FFMPEG_WCFG_VIDEO] == 0 && cfg[PION_FFMPEG_WCFG_VTAGS] != 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    return begin();
}

// `n` is what a URL may do, NULL for a file or for none.
static int64_t open_writer(const char *path, struct net *n, const char *names, const int64_t *cfg,
                           const about_t *about) {
    writer_t *w = calloc(1, sizeof(*w));
    if (w == NULL) {
#if !defined(__EMSCRIPTEN__)
        net_free(n);
#endif
        return PION_FFMPEG_E_NOMEM;
    }
    w->net = n;
    char *url = NULL;
    int32_t st = 0;
#if !defined(__EMSCRIPTEN__)
    if (path != NULL && n == NULL && (w->net = net_local()) == NULL) {
        st = PION_FFMPEG_E_NOMEM;
    }
#endif
    if (st == 0 && path != NULL && (url = n == NULL ? file_url(path) : av_strdup(path)) == NULL) {
        st = PION_FFMPEG_E_NOMEM;
    }
    NET_ENTER(w);
    st = st == 0 ? writer_start(w, url, names, cfg, about) : st;
    st = (int32_t)NET_LEAVE(w, st);
    av_free(url);
#if !defined(__EMSCRIPTEN__)
    if (n != NULL && n->cancel != NULL) {
        cancel_drop(n->cancel);
        n->cancel = NULL;
    }
#endif
    int64_t h = st == 0 ? publish(w, PION_FFMPEG_SLOT_WRITER) : st;
    if (h <= 0) {
        writer_free(w);
    }
    return h;
}

int64_t pion_ffmpeg_writer_open(const char *path, int64_t path_len, const char *names, int64_t names_len,
                                const int64_t *cfg, const char *text, int64_t text_len, const int64_t *cells,
                                const uint8_t *cover, int64_t cover_len) {
    return pion_ffmpeg_writer_open_with(NULL, path, path_len, NULL, 0, 0, 0, names, names_len, cfg, text, text_len, cells, cover,
                                        cover_len);
}

#if !defined(__EMSCRIPTEN__)
int64_t pion_ffmpeg_writer_open_url(const char *url, int64_t url_len, const char *net, int64_t net_len, int32_t timeout_ms,
                                    int64_t cancel, const char *names, int64_t names_len, const int64_t *cfg,
                                    const char *text, int64_t text_len, const int64_t *cells, const uint8_t *cover,
                                    int64_t cover_len) {
    return net == NULL ? PION_FFMPEG_E_BAD_ARG
                       : pion_ffmpeg_writer_open_with(NULL, url, url_len, net, net_len, timeout_ms, cancel, names, names_len, cfg, text,
                                                      text_len, cells, cover, cover_len);
}
#endif

// The time of picture `n`. An encoder that changes the order starts to decode before the first one.
static int64_t time_of(const encoder_t *e, int64_t n) {
    return n == AV_NOPTS_VALUE ? n : n < 0 ? e->times[0] + n * e->shown : e->times[n % TIMES];
}

// Sends `frame` (NULL: the end) and writes every packet that comes out.
static int encode(writer_t *w, encoder_t *e, const AVFrame *frame) {
    if (frame == NULL && !e->is_fed && is_svt(e->ctx->codec)) {
        return 0; // nothing to come, and it may wait for that (`feed_svt`)
    }
    int rc = avcodec_send_frame(e->ctx, frame);
    e->is_fed |= frame != NULL && rc >= 0;
    while (rc >= 0) {
        rc = avcodec_receive_packet(e->ctx, w->pkt);
        if (w->stats != NULL && e->ctx->stats_out != NULL && (rc >= 0 || rc == AVERROR_EOF)) {
            avio_write(w->stats, (const unsigned char *)e->ctx->stats_out, (int)strlen(e->ctx->stats_out));
            e->ctx->stats_out[0] = 0; // some give all at the end, others leave there what was taken before
            if (w->stats->error < 0) { // a full disk: not only after an hour of work
                return w->stats->error;
            }
        }
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            return 0;
        }
        if (rc < 0) {
            break;
        }
        if (w->measured != NULL) {
            av_packet_unref(w->pkt);
            continue;
        }
        if (e->times != NULL) {
            w->pkt->pts = time_of(e, w->pkt->pts);
            w->pkt->dts = time_of(e, w->pkt->dts);
            w->pkt->duration = 0;
        }
        rc = kf_check_packet(e->kf, e->ctx->codec, e->clock, w->pkt);
        if (rc < 0) {
            av_packet_unref(w->pkt);
            w->over = 1;
            outlet_over(w->outlet, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_STATE);
            break;
        }
        if (w->pkt->duration == 0 && e == &w->video) {
            w->pkt->duration = e->shown; // else the last picture lasts no time
        }
        w->pkt->stream_index = e->st->index;
        av_packet_rescale_ts(w->pkt, e->clock, e->st->time_base);
        if (e == &w->video && is_mov(w->fmt->oformat) && w->pkt->pts != AV_NOPTS_VALUE &&
            w->pkt->dts != AV_NOPTS_VALUE && w->pkt->pts - w->pkt->dts > INT32_MAX) {
            av_packet_unref(w->pkt); // decoded so long before it is shown: pictures out of order, hours apart
            return PION_FFMPEG_E_CONTAINER;
        }
        rc = write_cues(w, near_us(w->pkt->dts, e->st->time_base));
        if (rc < 0) {
            av_packet_unref(w->pkt);
            break;
        }
        NET_WIND(w);
        rc = or_lost(w, WHY(av_interleaved_write_frame(w->fmt, w->pkt)), 0); // takes the packet, also when it fails
    }
    return rc;
}

// Turns the caller's picture into what the encoder takes, in its frame.
static int convert_picture(writer_t *w, const uint8_t *rgba) {
    encoder_t *e = &w->video;
    if (w->squeezed != NULL) { // 65535 to 65280; else white comes out as 943 of 940
        for (int64_t i = 0; i < (int64_t)e->ctx->width * e->ctx->height * 4; i++) {
            uint16_t v;
            memcpy(&v, rgba + i * 2, sizeof(v));
            w->squeezed[i] = i % 4 == 3 ? v : (uint16_t)(v - ((v * 255u + 32768) >> 16));
        }
        rgba = (const uint8_t *)w->squeezed;
    }
    const uint8_t *planes[4] = {rgba, NULL, NULL, NULL};
    int strides[4] = {e->ctx->width * pixel_of(w->deep), 0, 0, 0};
    int rc = av_frame_make_writable(e->frame);
    return rc < 0 ? rc : sws_scale(w->sws, planes, strides, 0, e->ctx->height, e->frame->data, e->frame->linesize);
}

// Encodes the pictures that have their colours. The last one comes only behind the end, `frame` = NULL.
static int encode_indexed(writer_t *w, AVFrame *frame) {
    AVFrame *out = av_frame_alloc();
    int rc = out == NULL ? AVERROR(ENOMEM) : av_buffersrc_add_frame_flags(w->colours, frame, AV_BUFFERSRC_FLAG_KEEP_REF);
    while (rc >= 0) {
        rc = av_buffersink_get_frame(w->indexed, out);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            rc = 0;
            break;
        }
        if (rc >= 0) {
            out->pts = av_rescale_q(out->pts, av_buffersink_get_time_base(w->indexed), w->video.ctx->time_base);
            rc = encode(w, &w->video, out);
            av_frame_unref(out);
        }
    }
    av_frame_free(&out);
    return rc;
}

static int32_t write_video(writer_t *w, const uint8_t *rgba, int64_t len, int64_t pts_us) {
    encoder_t *e = &w->video;
    if (e->ctx == NULL) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    if (rgba == NULL || len != (int64_t)e->ctx->width * e->ctx->height * pixel_of(w->deep) || pts_us > FAR_US) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int64_t pts = pts_us < 0 ? e->next_pts : av_rescale_q(pts_us, US, e->clock);
    // Two pictures at one time are none that a container takes, and MKV counts milliseconds.
    int64_t tick = pts;
    if (e->shown > 1) { // a variable rate
        tick = FFMIN(pts, av_rescale_q(pts, e->clock, e->st->time_base));
    }
    if (tick <= e->last_tick) {
        if (pts_us >= 0) {
            return 0;
        }
        // One frame of the rate is less than the container can tell apart: the next time that it can.
        tick = e->last_tick + 1;
        pts = FFMAX(tick, av_rescale_q_rnd(tick, e->st->time_base, e->clock, AV_ROUND_UP));
    }
    if (e->shown > 1 && e->last_tick >= 0 && is_mov(w->fmt->oformat)) {
        int64_t stays = av_rescale_q(pts - (e->next_pts - e->shown), e->clock, e->st->time_base); // the last one
        if (stays < 0 || stays >= INT32_MAX) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    int rc = outlet_room(w->outlet); // behind every refusal: one neither waits nor ends anything
    if (rc >= 0) {
        rc = convert_picture(w, rgba);
    }
    if (rc < 0) {
        return status_of(rc);
    }
    e->frame->pts = pts;
    int32_t kf_st = kf_mark_frame(e->kf, e->frame, pts, av_rescale_q(pts, e->clock, US), 0, w->measured == NULL);
    if (kf_st != 0) {
        return kf_st;
    }
    if (e->times != NULL) {
        e->times[e->count % TIMES] = pts;
        e->frame->pts = e->count++;
    }
    e->next_pts = pts + e->shown;
    e->last_tick = tick;
    if (w->palette != NULL) {
        rc = encode_indexed(w, e->frame);
    } else if (w->surface == NULL) {
        rc = encode(w, e, e->frame);
    } else {
        rc = av_hwframe_get_buffer(e->ctx->hw_frames_ctx, w->surface, 0);
        if (rc >= 0) {
            rc = av_hwframe_transfer_data(w->surface, e->frame, 0);
        }
        if (rc >= 0) {
            rc = av_frame_copy_props(w->surface, e->frame);
        }
        if (rc >= 0) {
            rc = encode(w, e, w->surface);
        }
        av_frame_unref(w->surface); // the encoder holds what it still needs
    }
    return rc < 0 ? status_of(rc) : 1;
}

int32_t pion_ffmpeg_writer_video(int64_t h, const uint8_t *rgba, int64_t len, int64_t pts_us) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_WRITER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    writer_t *w = s->obj;
    int32_t rc = PION_FFMPEG_E_STATE;
    if (!w->over) {
        NET_ENTER(w);
        rc = (int32_t)NET_LEAVE(w, write_video(w, rgba, len, pts_us));
    }
    if (rc < 0 && rc != PION_FFMPEG_E_BAD_ARG && rc != PION_FFMPEG_E_NO_STREAM) {
        w->over = 1;
        outlet_over(w->outlet, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_STATE);
    }
    release(s);
    return rc;
}

// Encodes whole frames from the queue; with `all`, also the shorter rest.
static int drain_fifo(writer_t *w, encoder_t *e, int all) {
    AVCodecContext *c = e->ctx;
    int size = c->frame_size > 0 ? c->frame_size : 1024;
    for (;;) {
        int n = av_audio_fifo_size(e->fifo);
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
            rc = av_audio_fifo_read(e->fifo, (void **)e->frame->extended_data, n);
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
static int resample(encoder_t *e, const uint8_t *pcm, int n) {
    AVCodecContext *c = e->ctx;
    int cap = swr_get_out_samples(e->swr, n);
    if (cap <= 0) {
        return cap;
    }
    if (cap > e->conv_cap) {
        if (e->conv != NULL) {
            av_freep(&e->conv[0]);
            av_freep(&e->conv);
        }
        e->conv_cap = 0;
        int rc = av_samples_alloc_array_and_samples(&e->conv, NULL, c->ch_layout.nb_channels, cap, c->sample_fmt, 0);
        if (rc < 0) {
            return rc;
        }
        e->conv_cap = cap;
    }
    int got = swr_convert(e->swr, e->conv, cap, pcm == NULL ? NULL : &pcm, n);
    if (got <= 0) {
        return got;
    }
    int put = av_audio_fifo_write(e->fifo, (void **)e->conv, got);
    return put < 0 ? put : put < got ? AVERROR(ENOMEM) : 0;
}

static int32_t write_audio(writer_t *w, int32_t track, const uint8_t *pcm, int64_t len) {
    if (track < 0 || track >= w->n_audio) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    encoder_t *e = &w->audio[track];
    int64_t width = (int64_t)e->in_channels * bytes_of(e->in_float);
    if (len < 0 || (pcm == NULL && len > 0) || len % width != 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int32_t room = len > 0 ? outlet_room(w->outlet) : 0; // behind every refusal, as for pictures
    if (room < 0) {
        return room;
    }
    // In pieces, so that no length overflows a sample count.
    while (len > 0) {
        int n = len / width > 65536 ? 65536 : (int)(len / width);
        int rc = resample(e, pcm, n);
        if (rc >= 0) {
            rc = drain_fifo(w, e, 0);
        }
        if (rc < 0) {
            return status_of(rc);
        }
        pcm += n * width;
        len -= n * width;
    }
    return 0;
}

int32_t pion_ffmpeg_writer_audio(int64_t h, int32_t track, const uint8_t *pcm, int64_t len) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_WRITER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    writer_t *w = s->obj;
    int32_t rc = PION_FFMPEG_E_STATE;
    if (!w->over) {
        NET_ENTER(w);
        rc = (int32_t)NET_LEAVE(w, write_audio(w, track, pcm, len));
    }
    if (rc < 0 && rc != PION_FFMPEG_E_BAD_ARG && rc != PION_FFMPEG_E_NO_STREAM) {
        w->over = 1;
        outlet_over(w->outlet, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_STATE);
    }
    release(s);
    return rc;
}

// The statistics of a first pass are complete. x264 and x265 give theirs its name when they are closed.
static int end_measuring(writer_t *w) {
    if (w->stats != NULL) {
        return avio_closep(&w->stats);
    }
    close_encoder(&w->video);
    int rc = avio_check(w->measured, AVIO_FLAG_READ);
    return rc < 0 ? rc : 0;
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
        NET_ENTER(w);
        rc = outlet_room(w->outlet);
        if (rc >= 0 && w->palette != NULL) {
            rc = encode_indexed(w, NULL);
        }
        if (rc >= 0 && w->video.ctx != NULL) {
            rc = encode(w, &w->video, NULL);
        }
        for (int i = 0; i < w->n_audio && rc >= 0; i++) {
            encoder_t *e = &w->audio[i];
            rc = resample(e, NULL, 0);
            if (rc >= 0) {
                rc = drain_fifo(w, e, 1);
            }
            if (rc >= 0) {
                rc = encode(w, e, NULL);
            }
        }
        if (rc >= 0) {
            rc = write_cues(w, INT64_MAX);
        }
        if (rc >= 0 && w->measured != NULL) {
            rc = end_measuring(w);
        } else if (rc >= 0) {
            NET_WIND(w);
            w->tee_open = 0;
            w->header_open = 0;
            rc = or_lost(w, WHY(av_write_trailer(w->fmt)), 1);
        }
        int closed = end_output(w);
        rc = (int)NET_LEAVE(w, rc < 0 ? rc : closed);
        outlet_over(w->outlet, rc < 0 ? PION_FFMPEG_E_OUTLET_BROKEN : 1, PION_FFMPEG_E_STATE);
        if (rc < 0) {
            av_freep(&w->data);
        }
    }
    release(s);
    return rc < 0 ? status_of(rc) : 0;
}

// `n` bytes in a new `*out`, or an error.
static int64_t give_bytes(const uint8_t *from, int64_t n, uint8_t **out) {
    *out = malloc((size_t)n + 1);
    if (*out == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    memcpy(*out, from, (size_t)n);
    return n;
}

int64_t pion_ffmpeg_writer_take(int64_t h, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_WRITER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    writer_t *w = s->obj;
    int64_t n = w->data != NULL ? give_bytes(w->data, w->size, out) : PION_FFMPEG_E_STATE;
    if (n >= 0) {
        av_freep(&w->data);
    }
    release(s);
    return n;
}

int32_t pion_ffmpeg_writer_close(int64_t h) {
    int32_t rc = 0;
#if !defined(__EMSCRIPTEN__)
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_WRITER);
    if (s != NULL) { // a write that waits for the other side ends now
        net_t *n = ((writer_t *)s->obj)->net;
        if (n != NULL && n->remote) {
            a_store64(&n->over, 1);
        }
        outlet_over(((writer_t *)s->obj)->outlet, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_BAD_HANDLE);
        unpin(s);
    }
#endif
    writer_free(unpublish(h, PION_FFMPEG_SLOT_WRITER, &rc));
    return rc;
}

// Quality 1 to 100, about as other programs count it, as the encoder's step (1 is the finest, 31 the coarsest).
static int jpeg_step(int quality) {
    int step = quality < 50 ? 400 / quality : (412 - 4 * quality) / 25;
    return step < 1 ? 1 : step > 31 ? 31 : step;
}

int64_t pion_ffmpeg_encode_image(const uint8_t *rgba, int64_t len, int32_t width, int32_t height, const char *format,
                                 int64_t format_len, int32_t quality, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {0};
    cfg[PION_FFMPEG_WCFG_VIDEO] = cfg[PION_FFMPEG_WCFG_FPS_DEN] = cfg[PION_FFMPEG_WCFG_THREADS] = 1;
    cfg[PION_FFMPEG_WCFG_FPS_NUM] = 25;
    cfg[PION_FFMPEG_WCFG_WIDTH] = width;
    cfg[PION_FFMPEG_WCFG_HEIGHT] = height;
    int32_t st = check_writer_cfg(cfg);
    if (st != 0) {
        return st;
    }
    int deep = len == (int64_t)width * height * pixel_of(1);
    cfg[PION_FFMPEG_WCFG_DEEP] = deep;
    if (rgba == NULL || (len != (int64_t)width * height * 4 && !deep) || quality < 1 || quality > 100 || !is_text(format, format_len)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    char options[64] = "";
    const char *encoder = NULL, *pixels = deep ? "rgba64be" : "rgba"; // PNG's own
    if (strcmp(format, "jpeg") == 0) {
        encoder = "mjpeg";
        pixels = "yuvj444p"; // takes odd sizes too, and keeps red text sharp
        snprintf(options, sizeof(options), "qmin=%d\nqmax=%d\n", jpeg_step(quality), jpeg_step(quality));
    } else if (strcmp(format, "png") == 0) {
        encoder = "png";
    } else if (strcmp(format, "webp") == 0) {
        encoder = "libwebp";
        pixels = "bgra";
        snprintf(options, sizeof(options), "quality=%d\n", quality);
    } else {
        return PION_FFMPEG_E_BAD_ARG;
    }
    st = begin();
    if (st != 0) {
        return st;
    }
    writer_t *w = calloc(1, sizeof(*w));
    if (w == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    // What the encoder gives is the file: no container writes anything.
    w->pkt = av_packet_alloc();
    int rc = w->pkt == NULL ? AVERROR(ENOMEM) : avformat_alloc_output_context2(&w->fmt, NULL, "null", NULL);
    st = rc < 0 ? status_of(rc) : open_video(w, cfg, encoder, pixels, options, NULL);
    if (st == 0) {
        AVCodecContext *c = w->video.ctx;
        rc = convert_picture(w, rgba);
        w->video.frame->pts = 0;
        rc = rc < 0 ? rc : avcodec_send_frame(c, w->video.frame);
        rc = rc < 0 ? rc : avcodec_send_frame(c, NULL);
        rc = rc < 0 ? rc : avcodec_receive_packet(c, w->pkt);
        st = rc < 0 ? status_of(rc) : 0;
    }
    int64_t n = st == 0 ? give_bytes(w->pkt->data, w->pkt->size, out) : st;
    writer_free(w);
    return n;
}

// ---------------------------------------------------------------------------------------------
// Filter: which filters a graph may have
// ---------------------------------------------------------------------------------------------
//
// libavfilter itself knows no protocol whitelist: a filter that opens a file, a device or a library
// does so in its own init. So a graph is built here filter by filter (never by avfilter_graph_parse*,
// which runs each init as it reads), and the lists below are asked about the name FFmpeg found and
// the options as FFmpeg would read them, before that init. A filter that is on no list is refused:
// one that a later FFmpeg adds, too.
//
// The caller may list files that a graph may read. An option that names one of them gets the path as
// the caller listed it, never as the description has it: FFmpeg opens nothing but listed paths, and
// what else a link in the description comes to point to does not matter.
//
// Not on the list, from reading libavfilter 5.1, 7.1 and 9.1:
// - open files or URLs as their purpose: removelogo, find_rect, cover_rect, fieldhint, nnedi, fsync, signature, vidstab*, libvmaf, lensfun, ocio, ocr, ocv, dnn_*, sr, derain, whisper,
//   asr, sofalizer, libplacebo (shaders);
// - change the options of other filters while the graph runs: sendcmd, asendcmd, zmq, azmq (a socket);
// - load code: frei0r, frei0r_src, ladspa, lv2, coreimage, lcevc, flite;
// - see the screen or need a device: gfxcapture, ddagrab, amf_capture, and all of the *_vulkan, *_opencl,
//   *_cuda, *_vaapi, *_qsv ... family with hwupload, hwdownload and hwmap;
// - sleep inside the call: realtime, arealtime, cue, acue;
// - only make sense in a loop, which `check_loops` refuses: feedback;
// - buffer, abuffer, buffersink, abuffersink, which only the bridge makes.

static const char *const ALLOWED[] = {
    "a3dscope", "aap", "abench", "abitscope", "acompressor", "acontrast", "acopy", "acrossfade", "acrossover",
    "acrusher", "addroi", "adeclick", "adeclip", "adecorrelate", "adelay", "adenorm", "aderivative",
    "adrawgraph", "adrc", "adynamicequalizer", "adynamicsmooth", "aecho", "aemphasis", "aeval", "aevalsrc",
    "aexciter", "afade", "afdelaysrc", "afftdn", "afftfilt", "afifo", "afir", "afireqsrc", "afirsrc", "aformat",
    "afreqshift", "afwtdn", "agate", "agraphmonitor", "ahistogram", "aiir", "aintegral", "ainterleave", "alatency",
    "alimiter", "allpass", "allrgb", "allyuv", "aloop", "alphaextract", "alphamerge", "amerge", "ametadata", "amix",
    "amplify", "amultiply", "anequalizer", "anlmdn", "anlmf", "anlms", "anoisesrc", "anull", "anullsink", "anullsrc",
    "apad", "aperms", "aphasemeter", "aphaser", "aphaseshift", "apsnr", "apsyclip", "apulsator", "aresample",
    "areverse", "arls", "asdr", "asegment", "aselect", "asetnsamples", "asetpts", "asetrate", "asettb", "ashowinfo",
    "asidedata", "asisdr", "asoftclip", "aspectralstats", "asplit", "astats", "astreamselect", "asubboost", "asubcut",
    "asupercut", "asuperpass", "asuperstop", "atadenoise", "atempo", "atilt", "atrim", "avectorscope", "avgblur",
    "avsynctest", "axcorrelate", "backgroundkey", "bandpass", "bandreject", "bass", "bbox", "bench", "bilateral",
    "biquad", "bitplanenoise", "blackdetect", "blackframe", "blend", "blockdetect", "blurdetect", "bm3d", "boxblur",
    "bs2b", "bwdif", "cas", "ccrepack", "cellauto", "channelmap", "channelsplit", "chorus", "chromahold", "chromakey",
    "chromanr", "chromashift", "ciescope", "codecview", "color", "colorbalance", "colorchannelmixer", "colorchart",
    "colorcontrast", "colorcorrect", "colordetect", "colorhold", "colorize", "colorkey", "colorlevels", "colormap",
    "colormatrix", "colorspace", "colorspectrum", "colortemperature", "compand", "compensationdelay", "concat",
    "convolution", "convolve", "copy", "corr", "crop", "cropdetect", "crossfeed", "crystalizer", "curves",
    "datascope", "dblur", "dcshift", "dctdnoiz", "deband", "deblock", "decimate", "deconvolve", "dedot", "deesser",
    "deflate", "deflicker", "dejudder", "delogo", "deshake", "despill", "detelecine", "dialoguenhance", "dilation",
    "displace", "doubleweave", "drawbox", "drawgraph", "drawgrid", "drawtext", "drawvg", "drmeter", "dynaudnorm",
    "earwax", "ebur128", "edgedetect", "elbg", "entropy", "epx", "eq", "equalizer", "erosion", "estdif", "exposure",
    "extractplanes", "extrastereo", "fade", "fftdnoiz", "fftfilt", "field", "fieldmatch", "fieldorder",
    "fifo", "fillborders", "firequalizer", "flanger", "floodfill", "format", "fps", "framepack", "framerate",
    "framestep", "freezedetect", "freezeframes", "fspp", "gainmap", "gblur", "geq", "gradfun", "gradients",
    "graphmonitor", "grayworld", "greyedge", "guided", "haas", "haldclut", "haldclutsrc", "hdcd", "headphone",
    "hflip", "highpass", "highshelf", "hilbert", "histeq", "histogram", "hqdn3d", "hqx", "hstack", "hsvhold",
    "hsvkey", "hue", "huesaturation", "hysteresis", "iccdetect", "iccgen", "identity", "idet", "il", "inflate",
    "interlace", "interleave", "join", "kerndeint", "kirsch", "lagfun", "latency", "latticepal", "lenscorrection",
    "life", "limitdiff", "limiter", "loop", "loudnorm", "lowpass", "lowshelf", "lumakey", "lut", "lut2", "lutrgb",
    "lutyuv", "mandelbrot", "maskedclamp", "maskedmax", "maskedmerge", "maskedmin", "maskedthreshold", "maskfun",
    "mcdeint", "mcompand", "median", "mergeplanes", "mestimate", "metadata", "midequalizer", "minterpolate", "mix",
    "monochrome", "morpho", "mpdecimate", "mptestsrc", "msad", "multiply", "negate", "nlmeans", "noformat", "noise",
    "normalize", "null", "nullsink", "nullsrc", "oscilloscope", "overlay", "owdenoise", "pad", "pal100bars",
    "pal75bars", "palettegen", "paletteuse", "pan", "perlin", "perms", "perspective", "phase", "photosensitivity",
    "pixdesctest", "pixelize", "pixscope", "pp", "pp7", "premultiply", "premultiply_dynamic", "prewitt",
    "pseudocolor", "psnr", "pullup", "qp", "qrencode", "qrencodesrc", "quirc", "random", "readeia608", "readvitc",
    "remap", "removegrain", "repeatfields", "replaygain", "reverse", "rgbashift", "rgbtestsrc", "roberts", "rotate",
    "rubberband", "sab", "scale", "scale2ref", "scdet", "scharr", "scroll", "segment", "select", "selectivecolor",
    "separatefields", "setdar", "setfield", "setparams", "setpts", "setrange", "setsar", "settb", "shear", "showcqt",
    "showcwt", "showfreqs", "showinfo", "showpalette", "showspatial", "showspectrum", "showspectrumpic", "showvolume",
    "showwaves", "showwavespic", "shuffleframes", "shufflepixels", "shuffleplanes", "sidechaincompress",
    "sidechaingate", "sidedata", "sierpinski", "signalstats", "silencedetect", "silenceremove", "sinc", "sine",
    "siti", "smartblur", "smptebars", "smptehdbars", "sobel", "spectrumsynth", "speechnorm", "split", "spp", "ssim",
    "ssim360", "stereo3d", "stereotools", "stereowiden", "streamselect", "super2xsai", "superequalizer", "surround",
    "swaprect", "swapuv", "tblend", "telecine", "testsrc", "testsrc2", "thistogram", "threshold", "thumbnail", "tile",
    "tiltandshift", "tiltshelf", "tinterlace", "tlut2", "tmedian", "tmidequalizer", "tmix", "tonemap", "tpad",
    "transpose", "treble", "tremolo", "trim", "unpremultiply", "unsharp", "untile", "uspp", "v360", "vaguedenoiser",
    "varblur", "vectorscope", "vflip", "vfrdet", "vibrance", "vibrato", "vif", "vignette", "virtualbass",
    "vmafmotion", "volume", "volumedetect", "vstack", "w3fdif", "waveform", "weave", "xbr", "xcorrelate", "xfade",
    "xmedian", "xpsnr", "xstack", "yadif", "yaepblur", "yuvtestsrc", "zoneplate", "zoompan", "zscale",
};

// Filters that are there to read a file: allowed only when the caller lists files.
static const char *const READERS[] = {"amovie", "arnndn", "ass", "lut1d", "lut3d", "movie", "subtitles"};

// Options that reach files, or pick a codec by its name (which may be one of a device): refused, or for a
// listed file, for DIR a listed folder, only. MEDIA ones are opened with libavformat, so the file must also
// be of a format that names no others (`SINGLE_FILE_FORMATS`). MODEL ones are checked by `check_model`.
enum { USE_FREE, USE_NEVER, USE_READ, USE_DIR, USE_MEDIA, USE_MODEL };
static const struct {
    const char *filter;
    const char *option;
    int use;
} FILE_OPTIONS[] = {
    {"ametadata", "file", USE_NEVER},
    {"amovie", "f", USE_NEVER}, // `lavfi` is a graph in the graph, others are devices
    {"amovie", "filename", USE_MEDIA},
    {"amovie", "format_name", USE_NEVER},
    {"amovie", "format_opts", USE_NEVER},
    {"arnndn", "m", USE_MODEL},
    {"arnndn", "model", USE_MODEL},
    {"ass", "f", USE_READ},
    {"ass", "filename", USE_READ},
    {"ass", "fontsdir", USE_DIR},
    {"cellauto", "f", USE_READ},
    {"cellauto", "filename", USE_READ},
    {"curves", "plot", USE_NEVER},
    {"curves", "psfile", USE_READ},
    {"deshake", "filename", USE_NEVER},
    {"drawtext", "fontfile", USE_READ},
    {"drawtext", "textfile", USE_READ},
    {"drawvg", "file", USE_READ},
    {"firequalizer", "dumpfile", USE_NEVER},
    {"life", "f", USE_READ},
    {"life", "filename", USE_READ},
    {"loudnorm", "stats_file", USE_NEVER},
    {"lut1d", "file", USE_READ},
    {"lut3d", "file", USE_READ},
    {"metadata", "file", USE_NEVER},
    {"movie", "f", USE_NEVER},
    {"movie", "filename", USE_MEDIA},
    {"movie", "format_name", USE_NEVER},
    {"movie", "format_opts", USE_NEVER},
    {"paletteuse", "debug_kdtree", USE_NEVER},
    {"psnr", "f", USE_NEVER},
    {"psnr", "stats_file", USE_NEVER},
    {"qrencode", "textfile", USE_READ},
    {"qrencodesrc", "textfile", USE_READ},
    {"selectivecolor", "psfile", USE_READ},
    {"showcqt", "axisfile", USE_NEVER}, // opened with libavformat, of any format and protocol
    {"showcqt", "fontfile", USE_READ},
    {"ssim", "f", USE_NEVER},
    {"ssim", "stats_file", USE_NEVER},
    {"ssim360", "f", USE_NEVER},
    {"ssim360", "stats_file", USE_NEVER},
    {"subtitles", "f", USE_MEDIA},
    {"subtitles", "filename", USE_MEDIA},
    {"subtitles", "fontsdir", USE_DIR},
    {"uspp", "codec", USE_NEVER},
    {"vmafmotion", "stats_file", USE_NEVER},
    {"xpsnr", "f", USE_NEVER},
    {"xpsnr", "stats_file", USE_NEVER},
};

// Not here: what opens further files or URLs (hls, dash, concat, imf, sdp, image2 with its patterns, vobsub,
// ...), runs scripts (avisynth, vapoursynth) or is a graph (lavfi).
#define SINGLE_FILE_FORMATS                                                                                        \
    "mov,matroska,avi,flv,mpegts,mpeg,mpegvideo,m4v,h264,hevc,av1,obu,ivf,asf,mxf,nut,dv,yuv4mpegpipe,"            \
    "wav,w64,aiff,caf,au,mp3,aac,ac3,eac3,flac,ogg,amr,ape,wv,tta,gif,apng,png_pipe,jpeg_pipe,webp_pipe,"          \
    "bmp_pipe,tiff_pipe,jpegxl_pipe,srt,ass,webvtt,sami,subviewer,microdvd,mpl2,lrc"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

// The files a graph may read: as the caller names them, what FFmpeg gets for each, and where those names lead.
typedef struct allowed_files {
    int n;
    const char **path;
    char **full;
    char **real;
    char *is_dir;
} allowed_files_t;

static int is_listed(const char *const *list, size_t n, const char *name) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(list[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int filter_allowed(const char *name, const allowed_files_t *files) {
#ifdef PION_FFMPEG_OWN_FILTER // the browser build has one that is not FFmpeg's
    if (strcmp(name, PION_FFMPEG_OWN_FILTER) == 0) {
        return 1;
    }
#endif
    return is_listed(ALLOWED, COUNT(ALLOWED), name) || (files->n > 0 && is_listed(READERS, COUNT(READERS), name));
}

static int option_use(const char *filter, const char *option) {
    for (size_t i = 0; i < COUNT(FILE_OPTIONS); i++) {
        if (strcmp(FILE_OPTIONS[i].filter, filter) == 0 && strcmp(FILE_OPTIONS[i].option, option) == 0) {
            return FILE_OPTIONS[i].use;
        }
    }
    return USE_FREE;
}

static int is_absolute(const char *path) {
#if defined(_WIN32)
    int drive = (path[0] | 32) >= 'a' && (path[0] | 32) <= 'z' && path[1] == ':';
    return (drive && (path[2] == '\\' || path[2] == '/')) || (path[0] == '\\' && path[1] == '\\');
#else
    return path[0] == '/';
#endif
}

#if defined(_WIN32)
// free() it.
static wchar_t *to_wide(const char *utf8) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
    wchar_t *out = n > 0 ? malloc((size_t)n * sizeof(*out)) : NULL;
    if (out != NULL) {
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, out, n);
    }
    return out;
}

// Whether a full path starts with `\\.\`, or with `\\?\` and is not just another way to write a file's.
static int is_device_path(const char *path) {
    if (path[0] != '\\' || path[1] != '\\' || (path[2] != '.' && path[2] != '?') || path[3] != '\\') {
        return 0;
    }
    int drive = (path[4] | 32) >= 'a' && (path[4] | 32) <= 'z' && path[5] == ':' && path[6] == '\\';
    return path[2] == '.' || !(drive || _strnicmp(path + 4, "UNC\\", 4) == 0);
}
#endif

// Without `.`, `..` and links; free() it. On Windows links stay, so one to a listed file is not that file.
static char *real_path(const char *path) {
#if defined(_WIN32)
    wchar_t *wide = to_wide(path);
    wchar_t *full = wide != NULL ? _wfullpath(NULL, wide, 0) : NULL;
    int n = full != NULL ? WideCharToMultiByte(CP_UTF8, 0, full, -1, NULL, 0, NULL, NULL) : 0;
    char *out = n > 0 ? malloc((size_t)n) : NULL;
    if (out != NULL) {
        WideCharToMultiByte(CP_UTF8, 0, full, -1, out, n, NULL, NULL);
    }
    free(full);
    free(wide);
    return out;
#else
    return realpath(path, NULL);
#endif
}

// An absolute path as it is; a relative one starts where the program is now, and keeps its last name: some filters go by how
// that ends, and a link may lead to a file of another name. free() it.
static char *full_path(const char *path) {
    int relative = !is_absolute(path);
#if defined(_WIN32)
    char *here = NULL;
    if (relative) { // to a drive or its root as well: `c:a.cube`, `\\a.cube`
        return real_path(path);
    }
#else
    char *here = relative ? realpath(".", NULL) : NULL;
    if (relative && here == NULL) {
        return NULL;
    }
#endif
    const char *folder = !relative || strcmp(here, "/") == 0 ? "" : here;
    size_t len = strlen(folder) + strlen(path) + 2;
    char *out = malloc(len);
    if (out != NULL) {
        snprintf(out, len, "%s%s%s", folder, relative ? "/" : "", path);
    }
    free(here);
    return out;
}

// Whether the file at `path`, which `real_path` gave, is a folder. E_BAD_ARG when it is neither that nor a
// regular file: a pipe that nobody writes to would block whoever opens it, a device never ends.
static int32_t check_file(const char *path, char *is_dir) {
#if defined(_WIN32)
    if (is_device_path(path)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    wchar_t *wide = to_wide(path);
    if (wide == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    // No access asked for, so one that another program has open will do. BACKUP_SEMANTICS opens folders too.
    HANDLE f = CreateFileW(wide, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    DWORD err = GetLastError();
    free(wide);
    if (f == INVALID_HANDLE_VALUE) {
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? AVERROR(ENOENT)
               : err == ERROR_ACCESS_DENIED                               ? AVERROR(EACCES)
                                                                          : AVERROR(EIO);
    }
    BY_HANDLE_FILE_INFORMATION info;
    int ok = GetFileType(f) == FILE_TYPE_DISK && GetFileInformationByHandle(f, &info);
    CloseHandle(f);
    *is_dir = ok && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return ok ? 0 : PION_FFMPEG_E_BAD_ARG;
#else
    struct stat st;
    if (stat(path, &st) != 0) {
        return AVERROR(errno);
    }
    *is_dir = S_ISDIR(st.st_mode) != 0;
    return *is_dir || S_ISREG(st.st_mode) ? 0 : PION_FFMPEG_E_BAD_ARG;
#endif
}

static int same_path(const char *a, const char *b) {
#if defined(_WIN32)
    return _stricmp(a, b) == 0;
#else
    return strcmp(a, b) == 0;
#endif
}

// What FFmpeg gets for the listed file, or folder, that `path` is, or NULL.
static const char *listed_file(const allowed_files_t *files, const char *path, int is_dir) {
    // A path that is in the list means what it did there: a transcoder builds its graphs later, when the program may be in
    // another folder. And of several names for one file it is the one that counts, for some filters go by how it ends.
    int own = 0;
    while (own < files->n && strcmp(files->path[own], path) != 0) {
        own++;
    }
    char *real = files->n > 0 ? real_path(own < files->n ? files->full[own] : path) : NULL;
    const char *found = NULL;
    for (int i = 0; real != NULL && i < files->n; i++) {
        if ((found == NULL || i == own) && files->is_dir[i] == is_dir && same_path(files->real[i], real)) {
            found = files->full[i];
        }
    }
    free(real);
    return found;
}

static void free_files(allowed_files_t *files) {
    for (int i = 0; i < files->n; i++) {
        free(files->full[i]);
        free(files->real[i]);
    }
    free(files->full);
    free(files->real);
    free(files->path);
    free(files->is_dir);
}

// Says which path of the list cannot be used and why, and for a relative one where it leads.
static int32_t refuse_file(int32_t st, const char *path, const char *full) {
    char what[AV_ERROR_MAX_STRING_SIZE + 32] = ", which is no file and no folder";
    if (st == AVERROR(ENOENT)) {
        snprintf(what, sizeof(what), ", which is not there");
    } else if (st != PION_FFMPEG_E_BAD_ARG) {
        char why[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(st, why, sizeof(why)); // always fills `why`
        snprintf(what, sizeof(what), ", which cannot be used: %s", why);
    }
    return full == NULL || is_absolute(path)
               ? why_says(st, "`files` lists '%s'%s", path_end(path).s, what)
               : why_says(st, "`files` lists '%s', here '%s'%s", path_end(path).s, path_end(full).s, what);
}

// `paths`: `n` strings one after another.
static int32_t read_files(allowed_files_t *files, const char *paths, int n) {
    if (n == 0) {
        return 0;
    }
    files->path = calloc((size_t)n, sizeof(*files->path));
    files->full = calloc((size_t)n, sizeof(*files->full));
    files->real = calloc((size_t)n, sizeof(*files->real));
    files->is_dir = calloc((size_t)n, sizeof(*files->is_dir));
    if (files->path == NULL || files->full == NULL || files->real == NULL || files->is_dir == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    files->n = n;
    for (int i = 0; i < n; i++, paths += strlen(paths) + 1) {
        files->path[i] = paths;
        int32_t st = PION_FFMPEG_E_BAD_ARG;
        errno = 0;
        if (paths[0] != 0 && (files->full[i] = full_path(paths)) != NULL) {
            files->real[i] = real_path(files->full[i]);
        }
        if (files->real[i] != NULL) {
            st = check_file(files->real[i], &files->is_dir[i]);
        } else if (errno != 0) {
            st = AVERROR(errno);
        }
        if (st != 0) {
            return refuse_file(st, paths, files->full[i]);
        }
    }
    return 0;
}

// Whether libavformat, let loose on `path`, stays in that file. `subtitles` cannot be told to.
static int32_t check_media(const char *path) {
    AVFormatContext *fmt = NULL;
    AVDictionary *opts = NULL;
    int rc = av_dict_set(&opts, "protocol_whitelist", "file", 0);
    if (rc >= 0) {
        rc = av_dict_set(&opts, "format_whitelist", SINGLE_FILE_FORMATS, 0);
    }
    if (rc >= 0) {
        rc = avformat_open_input(&fmt, path, NULL, &opts);
    }
    av_dict_free(&opts);
    avformat_close_input(&fmt);
    return rc == AVERROR(EINVAL) ? PION_FFMPEG_E_FILTER_REFUSED : rc < 0 ? status_of(rc) : 0;
}

// A text file, read as `arnndn` does with fscanf; `c` is the character that comes next, -1 at the end.
typedef struct model_text {
    AVIOContext *io;
    int c;
} model_text_t;

static void model_next(model_text_t *t) {
    int c = avio_r8(t->io);
    t->c = c == 0 && avio_feof(t->io) ? -1 : c;
}

// Reads `n` numbers and keeps the last one. 0 when there are not as many.
static int model_numbers(model_text_t *t, int n, int *last) {
    for (int i = 0; i < n; i++) {
        while (t->c == ' ' || (t->c >= '\t' && t->c <= '\r')) {
            model_next(t);
        }
        int minus = t->c == '-';
        if (minus || t->c == '+') {
            model_next(t);
        }
        int digits = 0;
        int value = 0;
        for (; t->c >= '0' && t->c <= '9'; digits++, model_next(t)) {
            if (digits == 9) {
                return 0; // weights are -128..127
            }
            value = value * 10 + (t->c - '0');
        }
        if (digits == 0) {
            return 0;
        }
        *last = minus ? -value : value;
    }
    return 1;
}

static void model_line(model_text_t *t) {
    while (t->c != '\n' && t->c != -1) {
        model_next(t);
    }
}

// One layer: its size, then `gates` times the weights of the inputs, of the layer itself (only with three
// gates) and the biases, each on a line of its own. Gives how many values come out, 0 when it is wrong.
static int model_layer(model_text_t *t, int inputs, int gates) {
    int in = 0;
    int n = 0;
    int x = 0;
    if (!model_numbers(t, 1, &in) || in != inputs || !model_numbers(t, 1, &n) || n < 1 || n > 128 ||
        !model_numbers(t, 1, &x)) {
        return 0;
    }
    model_line(t);
    if (!model_numbers(t, in * n * gates, &x)) {
        return 0;
    }
    model_line(t);
    if (gates > 1) {
        if (!model_numbers(t, n * n * gates, &x)) {
            return 0;
        }
        model_line(t);
    }
    if (!model_numbers(t, n * gates, &x)) {
        return 0;
    }
    model_line(t);
    return n;
}

// Whether `path` is a whole model for `arnndn`, each layer taking just what those before it give. Before
// 9.1 FFmpeg does not look, and reads and writes past its arrays when they do not fit.
static int32_t check_model(const char *path) {
    static const char head[] = "rnnoise-nu model file version 1";
    char *url = file_url(path);
    AVDictionary *opts = NULL;
    model_text_t t = {0};
    int rc = url == NULL ? AVERROR(ENOMEM) : av_dict_set(&opts, "protocol_whitelist", "file", 0);
    if (rc >= 0) {
        rc = avio_open2(&t.io, url, AVIO_FLAG_READ, NULL, &opts);
    }
    av_dict_free(&opts);
    av_free(url);
    if (rc < 0) {
        return status_of(rc);
    }
    model_next(&t);
    int ok = 1;
    for (const char *p = head; ok && *p != 0; p++) {
        ok = t.c == *p;
        model_next(&t);
    }
    ok = ok && (t.c == '\n' || t.c == '\r');
    int input = ok ? model_layer(&t, 42, 1) : 0; // 42 features of a block of sound
    int vad = input > 0 ? model_layer(&t, input, 3) : 0;
    int noise = vad > 0 ? model_layer(&t, input + vad + 42, 3) : 0;
    int denoise = noise > 0 ? model_layer(&t, vad + noise + 42, 3) : 0;
    ok = denoise > 0 && model_layer(&t, denoise, 1) == 22 && model_layer(&t, vad, 1) == 1; // 22 bands, 1 "is voice"
    avio_closep(&t.io);
    return ok ? 0 : AVERROR_INVALIDDATA;
}

// ---------------------------------------------------------------------------------------------
// Filter: from the description to a graph
// ---------------------------------------------------------------------------------------------

// Says why the option `key` may not name `value`, which is the listed `path` or, without one, not listed.
static int32_t refuse_option(int32_t st, const char *filter, const char *key, const char *value, int use, const char *path,
                             const allowed_files_t *files) {
    if (use == USE_NEVER) {
        return why_says(st, "the option %s of the filter %s is not allowed", bsf_name(key).s, filter);
    }
    // A path put into a graph as it is ends at its first `:`, so what is left of it says most.
    return why_says(st, "the option %s of the filter %s names '%s', %s", bsf_name(key).s, filter, path_end(value).s,
                    path != NULL                                         ? "which cannot be used"
                    : listed_file(files, value, use != USE_DIR) != NULL ? use == USE_DIR ? "which is no folder" : "which is a folder"
                    : "which `files` does not list (`filter_path` writes a path into a graph)");
}

// Reads `args` ("value:key=value:...") as avfilter_init_str does, values without a key taking the
// filter's options in order, and lets those that name a file only name one of `files`.
static int32_t parse_filter_options(const AVFilter *filter, const char *args, const allowed_files_t *files,
                                    AVDictionary **dict) {
    const AVClass *class = filter->priv_class;
    const AVOption *o = NULL;
    int offset = -1;
    while (*args != 0) {
        const char *next = NULL; // the option a value without a key is for
        if (class != NULL && (o = av_opt_next(&class, o)) != NULL) {
            if (o->type == AV_OPT_TYPE_CONST || o->offset == offset) {
                continue;
            }
            offset = o->offset;
            next = o->name;
        }
        char *key = NULL;
        char *value = NULL;
        int rc = av_opt_get_key_value(&args, "=", ":", next != NULL ? AV_OPT_FLAG_IMPLICIT_KEY : 0, &key, &value);
        if (rc < 0) {
            return rc == AVERROR(EINVAL) ? PION_FFMPEG_E_BAD_GRAPH : status_of(rc);
        }
        args += *args != 0;
        if (key != NULL) {
            class = NULL; // from here on every value needs its key
        } else if ((key = av_strdup(next)) == NULL) {
            av_free(value);
            return PION_FFMPEG_E_NOMEM;
        }
        int use = option_use(filter->name, key);
        if (use != USE_FREE) {
            const char *path = use != USE_NEVER ? listed_file(files, value, use == USE_DIR) : NULL;
            int32_t st = path == NULL ? PION_FFMPEG_E_FILTER_REFUSED
                         : use == USE_MEDIA ? check_media(path)
                         : use == USE_MODEL ? check_model(path)
                                            : 0;
            char *copy = st == 0 ? av_strdup(path) : NULL;
            if (copy == NULL) {
                st = st == 0 ? PION_FFMPEG_E_NOMEM : refuse_option(st, filter->name, key, value, use, path, files);
                av_free(key);
                av_free(value);
                return st;
            }
            av_free(value);
            value = copy;
        }
        rc = av_dict_set(dict, key, value, AV_DICT_DONT_STRDUP_KEY | AV_DICT_DONT_STRDUP_VAL | AV_DICT_MULTIKEY);
        if (rc < 0) {
            return status_of(rc);
        }
    }
    return 0;
}

// Adds the filter `name` ("scale" or "scale@id") with its options to the graph.
static int32_t new_filter(AVFilterGraph *graph, char *name, const char *args, const allowed_files_t *files,
                          AVFilterContext **out) {
    char *at = strchr(name, '@');
    if (at != NULL) {
        *at = 0;
    }
    if (name[0] == 0) {
        return PION_FFMPEG_E_BAD_GRAPH;
    }
    const AVFilter *filter = avfilter_get_by_name(name);
    int reads = is_listed(READERS, COUNT(READERS), filter != NULL ? filter->name : name);
    if (!filter_allowed(filter != NULL ? filter->name : name, files) && (filter != NULL || !reads)) {
        return filter == NULL ? why_says(PION_FFMPEG_E_NO_FILTER, "no filter has the name '%s'", bsf_name(name).s)
               : reads ? why_says(PION_FFMPEG_E_FILTER_REFUSED, "the filter %s reads files, and `files` lists none", bsf_name(name).s)
                       : why_says(PION_FFMPEG_E_FILTER_REFUSED, "the filter %s is not allowed", bsf_name(name).s);
    }
    if (filter == NULL) {
        return why_says(PION_FFMPEG_E_NO_FILTER, "this FFmpeg build has no filter %s%s", bsf_name(name).s, elsewhere(name));
    }
    AVDictionary *dict = NULL;
    int32_t st = parse_filter_options(filter, args, files, &dict);
    if (st == 0 && (strcmp(filter->name, "movie") == 0 || strcmp(filter->name, "amovie") == 0)) {
        // Of what `check_media` found it to be, also if it is another file by now.
        st = status_of(av_dict_set(&dict, "format_opts",
                                   "protocol_whitelist=file:format_whitelist=" SINGLE_FILE_FORMATS, 0));
    }
    if (st == 0) {
        *out = avfilter_graph_alloc_filter(graph, filter, at != NULL && at[1] != 0 ? at + 1 : name);
        st = *out == NULL ? PION_FFMPEG_E_NOMEM : status_of(WHY(avfilter_init_dict(*out, &dict)));
        if (st >= 0 && av_dict_count(dict) != 0) {
            st = why_says(PION_FFMPEG_E_FILTER_OPTION, "the filter %s has no option '%s'", filter->name,
                          bsf_name(av_dict_get(dict, "", NULL, AV_DICT_IGNORE_SUFFIX)->key).s);
        } else if (st == AVERROR_OPTION_NOT_FOUND) {
            st = why_is(PION_FFMPEG_E_FILTER_OPTION);
        }
    }
    av_dict_free(&dict);
    return st < 0 ? st : 0;
}

// The first end in `list` with that label (NULL: the very first), taken out of it.
static AVFilterInOut *take_end(AVFilterInOut **list, const char *label) {
    while (*list != NULL && label != NULL && ((*list)->name == NULL || strcmp((*list)->name, label) != 0)) {
        list = &(*list)->next;
    }
    AVFilterInOut *end = *list;
    if (end != NULL) {
        *list = end->next;
        end->next = NULL;
    }
    return end;
}

static void append_ends(AVFilterInOut **list, AVFilterInOut *more) {
    while (*list != NULL) {
        list = &(*list)->next;
    }
    *list = more;
}

// Appends the end `pad` of `ctx` (NULL: only a label so far). Takes `label`, also when it fails.
static int32_t add_end(AVFilterInOut **list, char *label, AVFilterContext *ctx, int pad) {
    AVFilterInOut *end = avfilter_inout_alloc();
    if (end == NULL) {
        av_free(label);
        return PION_FFMPEG_E_NOMEM;
    }
    end->name = label;
    end->filter_ctx = ctx;
    end->pad_idx = pad;
    end->next = NULL;
    append_ends(list, end);
    return 0;
}

static void skip_space(const char **p) { *p += strspn(*p, " \n\t\r"); }

// "[label]" at `*p`: 1 with `*label`, 0 when there is none.
static int32_t read_label(const char **p, char **label) {
    skip_space(p);
    if (**p != '[') {
        return 0;
    }
    (*p)++;
    *label = av_get_token(p, "]");
    if (*label == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    if ((*label)[0] == 0 || **p != ']') {
        av_freep(label);
        return PION_FFMPEG_E_BAD_GRAPH;
    }
    (*p)++;
    return 1;
}

// One "[in]... name=options [out]...". `chain` holds what the filter before it in the chain gives,
// and then what this one gives; `ins` and `outs` are the ends open so far.
static int32_t parse_filter(AVFilterGraph *graph, const char **p, const allowed_files_t *files,
                            AVFilterInOut **chain, AVFilterInOut **ins, AVFilterInOut **outs) {
    AVFilterInOut *from = NULL; // what goes into the filter, pad by pad
    AVFilterContext *ctx = NULL;
    char *label = NULL;
    char *name = NULL;
    char *args = NULL;
    int32_t st;
    while ((st = read_label(p, &label)) > 0) {
        AVFilterInOut *end = take_end(outs, label);
        if (end != NULL) {
            av_free(label);
            append_ends(&from, end);
        } else if ((st = add_end(&from, label, NULL, 0)) < 0) {
            break;
        }
    }
    append_ends(&from, *chain);
    *chain = NULL;
    if (st == 0) {
        name = av_get_token(p, "=,;[");
        if (name != NULL && **p == '=') {
            (*p)++;
            args = av_get_token(p, "[],;");
        } else {
            args = av_strdup("");
        }
        st = name == NULL || args == NULL ? PION_FFMPEG_E_NOMEM : new_filter(graph, name, args, files, &ctx);
    }
    av_free(name);
    av_free(args);
    for (unsigned i = 0; st == 0 && i < ctx->nb_inputs; i++) {
        AVFilterInOut *end = take_end(&from, NULL);
        if (end != NULL && end->filter_ctx != NULL) {
            st = avfilter_link(end->filter_ctx, (unsigned)end->pad_idx, ctx, i) != 0 ? PION_FFMPEG_E_BAD_GRAPH : 0;
        } else {
            label = NULL;
            if (end != NULL) {
                label = end->name;
                end->name = NULL;
            }
            st = add_end(ins, label, ctx, (int)i);
        }
        avfilter_inout_free(&end);
    }
    if (st == 0 && from != NULL) {
        st = PION_FFMPEG_E_BAD_GRAPH; // more than the filter takes
    }
    avfilter_inout_free(&from);
    for (unsigned i = 0; st == 0 && i < ctx->nb_outputs; i++) {
        st = add_end(chain, NULL, ctx, (int)i);
    }
    while (st == 0 && (st = read_label(p, &label)) > 0) {
        AVFilterInOut *end = take_end(chain, NULL);
        AVFilterInOut *to = take_end(ins, label);
        if (end == NULL) {
            st = PION_FFMPEG_E_BAD_GRAPH;
        } else if (to != NULL) {
            st = avfilter_link(end->filter_ctx, (unsigned)end->pad_idx, to->filter_ctx, (unsigned)to->pad_idx) != 0
                     ? PION_FFMPEG_E_BAD_GRAPH
                     : 0;
        } else {
            end->name = label;
            label = NULL;
            append_ends(outs, end);
            end = NULL;
            st = 0;
        }
        av_freep(&label);
        avfilter_inout_free(&end);
        avfilter_inout_free(&to);
    }
    return st;
}

// FFmpeg's description language, without the `sws_flags=...;` prefix (give `flags` to `scale`).
static int32_t parse_graph(AVFilterGraph *graph, const char *text, const allowed_files_t *files, AVFilterInOut **ins,
                           AVFilterInOut **outs) {
    AVFilterInOut *chain = NULL;
    int32_t st = 0;
    char sep = ',';
    while (st == 0 && (sep == ',' || sep == ';')) {
        st = parse_filter(graph, &text, files, &chain, ins, outs);
        if (st == 0 && graph->nb_filters > PION_FFMPEG_MAX_FILTERS) {
            st = PION_FFMPEG_E_LIMIT; // FFmpeg calls itself from filter to filter, on the caller's stack
        }
        skip_space(&text);
        sep = *text;
        if (st == 0 && sep != ',') {
            append_ends(outs, chain);
            chain = NULL;
        }
        text += sep != 0;
    }
    avfilter_inout_free(&chain);
    return st != 0 ? st : sep != 0 ? PION_FFMPEG_E_BAD_GRAPH : 0;
}

// ---------------------------------------------------------------------------------------------
// Text that a font has no shapes for
// ---------------------------------------------------------------------------------------------
//
// FFmpeg draws such text as boxes, or not at all, and calls it a success. Of `subtitles` and `ass` only the log of
// libass tells, also which fonts it took, so whoever runs a graph listens to it; `drawtext` says nothing, so its text is
// looked up in the font here.

#define LOST_MOST  4096 // characters, and no more fonts than LOST_FONTS
#define LOST_FONTS 256
#define LOST_ALL   0    // in the place of a character: no font at all, so the lines that use it are missing
#define LOST_KNOWS -1   // what the font has cannot be told

typedef struct lost_text {
    pion_ffmpeg_lock_t *lock; // for whoever asks while another thread draws, which alone writes here, or NULL
    int draws;                // libass does, in this graph
    int apart;                // and it draws an accent apart from its letter, even where a font has both in one
    int n, cap, n_fonts, no_memory;
    int looked; // of `at`, those that `lost_letters` has gone through
    struct {
        int32_t code;
        int font;
        int chosen; // a `drawtext` writes it, whose font the caller has named
    } *at;
    char *fonts[LOST_FONTS];
    int none; // text is not drawn, since there was no font at all; `fonts[none - 1]` is what it asks for
    int n_used;
    char *used[LOST_FONTS]; // the name that was asked for, that of the font it got, its file: each with its NUL
    // What libass is doing: it looks for another font for `code`, wanted by `wants`, or has just found one.
    int seeks, found, added;
    int32_t code;
    char wants[512];
} lost_text_t;

static void lost_clear(lost_text_t *l) {
    for (int i = 0; i < LOST_FONTS; i++) {
        free(l->fonts[i]);
        free(l->used[i]);
    }
    free(l->at);
}

static void lost_lock(const lost_text_t *l) {
    if (l->lock != NULL) {
        pion_ffmpeg_lock(l->lock);
    }
}

static void lost_unlock(const lost_text_t *l) {
    if (l->lock != NULL) {
        pion_ffmpeg_unlock(l->lock);
    }
}

// Characters that show nothing, or that fonts need not have to be drawn right.
static int is_unseen(int32_t c) {
    return c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0xAD || c == 0x34F || c == 0x61C || c == 0x115F || c == 0x1160 ||
           c == 0x17B4 || c == 0x17B5 || (c >= 0x180B && c <= 0x180F) || (c >= 0x200B && c <= 0x200F) ||
           (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0x3164 || (c >= 0xFE00 && c <= 0xFE0F) ||
           c == 0xFEFF || c == 0xFFA0 || (c >= 0xE0000 && c <= 0xE0FFF);
}

// Notes that `code`, or one of LOST_*, is missing in the font with that name (`len` bytes). 1 if that is new.
static int lose(lost_text_t *l, int32_t code, const char *font, size_t len) {
    int f = 0;
    if (code > 0 && is_unseen(code)) {
        return 0;
    }
    while (f < l->n_fonts && (strncmp(l->fonts[f], font, len) != 0 || l->fonts[f][len] != 0)) {
        f++;
    }
    for (int i = 0; i < l->n; i++) {
        if (l->at[i].code == code && l->at[i].font == f) {
            return 0;
        }
    }
    if (l->n == LOST_MOST || f == LOST_FONTS) {
        return 0;
    }
    if (l->n == l->cap) {
        int cap = l->cap == 0 ? 64 : 2 * l->cap;
        void *more = realloc(l->at, (size_t)cap * sizeof(*l->at));
        if (more == NULL) {
            l->no_memory = 1;
            return 0;
        }
        l->at = more;
        l->cap = cap;
    }
    if (f == l->n_fonts) {
        char *name = malloc(len + 1);
        if (name == NULL) {
            l->no_memory = 1;
            return 0;
        }
        memcpy(name, font, len);
        name[len] = 0;
        l->fonts[l->n_fonts++] = name;
    }
    l->at[l->n].code = code;
    l->at[l->n].chosen = 0;
    l->at[l->n++].font = f;
    if (code == LOST_ALL && l->none == 0) {
        l->none = f + 1;
    }
    return 1;
}

static size_t used_length(const char *used) {
    size_t n = 0;
    for (int i = 0; i < 3; i++) {
        n += strlen(used + n) + 1;
    }
    return n;
}

// Notes what `asked` (`len` bytes) got: "FILE, 0, NAME", with the name once more in place of a file where there is none.
static void use_font(lost_text_t *l, const char *asked, size_t len, char *got) {
    char *name = strrchr(got, ','), *index = NULL;
    if (name != NULL) {
        *name++ = 0;
        name += strspn(name, " ");
        index = strrchr(got, ',');
    }
    if (index == NULL) {
        return; // cut short
    }
    *index = 0;
    const char *file = is_absolute(got) ? got : "";
    if (name[0] == 0 || strcmp(name, "(none)") == 0) {
        name = (char *)av_basename(got);
    }
    size_t named = strlen(name) + 1, all = len + 1 + named + strlen(file) + 1;
    char *one = malloc(all);
    if (one == NULL) {
        l->no_memory = 1;
        return;
    }
    memcpy(one, asked, len);
    one[len] = 0;
    memcpy(one + len + 1, name, named);
    memcpy(one + len + 1 + named, file, strlen(file) + 1);
    for (int i = 0; i < l->n_used; i++) {
        if (used_length(l->used[i]) == all && memcmp(l->used[i], one, all) == 0) {
            free(one);
            return;
        }
    }
    if (l->n_used == LOST_FONTS) {
        free(one);
        return;
    }
    l->used[l->n_used++] = one;
}

// The length of the name in "NAME, 400, 0)", as libass writes a font with its weight and slant.
static size_t name_length(const char *text) {
    const char *end = text + strlen(text);
    for (int commas = 0; end > text && commas < 2;) {
        end--;
        if (*end == ',') {
            commas++;
        } else if (strchr("0123456789- )", *end) == NULL) {
            return strlen(text); // cut short
        }
    }
    return end > text || *text == ',' ? (size_t)(end - text) : strlen(text);
}

static const char *after(const char *line, const char *start) {
    size_t n = strlen(start);
    return strncmp(line, start, n) == 0 ? line + n : NULL;
}

static int is_libass(const char *filter) { return strcmp(filter, "subtitles") == 0 || strcmp(filter, "ass") == 0; }

// Before the graph with `f` runs. libass leaves it to HarfBuzz to join accents and letters, unless it is told to shape simply;
// and so `subtitles` always does before FFmpeg 9, where it has no option for that.
static void will_draw(lost_text_t *l, const AVFilterContext *f) {
    int64_t full = 0;
    if (is_libass(f->filter->name)) {
        l->draws = 1;
        l->apart |= av_opt_get_int(f->priv, "shaping", 0, &full) < 0 || full == 0;
    }
}

// One line of libass's log. It looks in the fonts it has for this name first, then says "selecting one more", and
// then how that went; of a font that could not be opened it says no more than that, and no character.
static void hear_ass(lost_text_t *l, char *line) {
    static const char GLYPH[] = "Glyph 0x", NONE[] = "fontselect: failed to find any fallback with glyph 0x";
    const char *p;
    line[strcspn(line, "\r\n")] = 0;
    if ((p = after(line, GLYPH)) != NULL || (p = after(line, NONE)) != NULL) {
        int none = line[0] == 'f';
        char *rest;
        int32_t code = (int32_t)FFMIN(strtoul(p, &rest, 16), 0x10FFFF);
        const char *font = strchr(rest, '(');
        if (font == NULL) {
            return; // "broken font? Trying all charmaps": how that went comes next
        }
        font++;
        size_t len = name_length(font);
        int added = lose(l, code, font, len); // LOST_ALL is what libass asks with for the first font of a name
        if (!none && strstr(rest, "selecting one more") != NULL) {
            l->seeks = 1;
            l->added = added;
            l->code = code;
            av_strlcpy(l->wants, font, sizeof(l->wants));
        } else {
            l->seeks = 0;
        }
        l->found = 0;
    } else if ((p = after(line, "fontselect: ")) != NULL) { // "(NAME, 400, 0) -> ", or first which default one it takes
        char *end = strstr(line, ") -> ");
        p = strchr(p, '(');
        if (end == NULL || p == NULL || p++ > end) {
            return;
        }
        end[1] = 0;
        if (after(line, "fontselect: (") != NULL) {
            use_font(l, p, name_length(p), end + strlen(") -> "));
        }
        if (l->seeks && strcmp(l->wants, p) == 0) {
            l->n -= l->added; // it is there after all: the last one noted
        } else {
            l->code = LOST_ALL;
            av_strlcpy(l->wants, p, sizeof(l->wants));
        }
        l->seeks = 0;
        l->found = 1;
    } else if (l->found && (after(line, "Error opening font") != NULL || after(line, "Error opening memory font") != NULL)) {
        lose(l, l->code, l->wants, name_length(l->wants));
        l->found = 0;
    }
}

// What is heard of the graph that this thread runs. libass draws in the thread that asks for a picture.
static _Thread_local lost_text_t *t_lost;

static const char HEARD[] = " "; // as the format of a line: is `hear_log` still the one that gets them?
static _Thread_local int t_heard;

// This thread does something that may fail without harm: what FFmpeg logs of it is only for who wants to see everything. All of
// that, or only that a graph's formats could not be settled.
enum { TRIES = 1, TRIES_TO_SETTLE };
static _Thread_local int t_tries;

#if !defined(__EMSCRIPTEN__)
static void log_as(void *from, int level, const char *format, ...) {
    va_list args;
    va_start(args, format);
    av_log_default_callback(from, level, format, args);
    va_end(args);
}

static void log_masked(void *from, int level, const char *format, va_list args) {
    AVBPrint line, masked;
    va_list again;
    av_bprint_init(&line, 0, AV_BPRINT_SIZE_AUTOMATIC);
    av_bprint_init(&masked, 0, AV_BPRINT_SIZE_AUTOMATIC);
    va_copy(again, args);
    av_vbprintf(&line, format, again);
    va_end(again);
    mask_line(line.str, &masked);
    log_as(from, level, "%s", masked.str);
}
#endif

#if defined(PION_FFMPEG_TESTING)
static volatile uint64_t g_log_taken = 0;
// From now on another part of the program sets a log callback of its own in the middle of a picture: once libass has said a line
// (1), or that it looks for a character in one more font (2). 0: no more.
void pion_ffmpeg_test_take_log(int when) { a_store64(&g_log_taken, (uint64_t)when); }
#endif

static void hear_log(void *from, int level, const char *format, va_list args) {
    if (format == HEARD) {
        t_heard = 1;
        return;
    }
#if !defined(__EMSCRIPTEN__)
    if (t_net != NULL) {
        hear_refusal(format, args);
        if (t_net->remote) {
            if ((level & 0xff) <= av_log_get_level()) {
                log_masked(from, level, format, args);
            }
            return; // whatever the level is by now
        }
    }
#endif
    why_hear(from, level, format, args);
    if (t_lost != NULL && from != NULL) {
        int filter = *(const AVClass *const *)from == avfilter_get_class();
        if (filter && is_libass(((const AVFilterContext *)from)->filter->name)) {
            char line[2048];
            va_list again;
            va_copy(again, args);
            vsnprintf(line, sizeof(line), format, again);
            va_end(again);
            lost_lock(t_lost);
            hear_ass(t_lost, line);
            lost_unlock(t_lost);
#if defined(PION_FFMPEG_TESTING)
            uint64_t taken = a_load64(&g_log_taken);
            if (taken == 1 || (taken == 2 && t_lost->seeks)) {
                av_log_set_callback(av_log_default_callback);
            }
#endif
        }
    }
    const int tries = t_tries == TRIES || (t_tries == TRIES_TO_SETTLE && strstr(format, "could not choose their formats") != NULL);
    av_log_default_callback(from, tries && (level & 0xff) < AV_LOG_VERBOSE ? AV_LOG_VERBOSE : level, format, args);
}

static int is_heard(void) {
    t_heard = 0;
    av_log(NULL, AV_LOG_TRACE, HEARD);
    return t_heard;
}

// FFmpeg keeps its one callback in a plain variable, which other threads may read just now: so it is written only when
// there is another one in it. `once`: not again after the first time, so that a program that sets a callback of its own
// afterwards keeps it.
static void listen_to_log(int once) {
    static pion_ffmpeg_lock_t lock = PION_FFMPEG_LOCK_INIT;
    pion_ffmpeg_lock(&lock);
    if ((!once || a_load64(&g_log_heard) == 0) && !is_heard()) {
        av_log_set_callback(hear_log);
    }
    a_store64(&g_log_heard, 1u);
    pion_ffmpeg_unlock(&lock);
}

static void hear_text(lost_text_t *l) {
    t_lost = l;
    l->seeks = l->found = 0;
    if (l->draws && !is_heard()) {
        listen_to_log(0);
    }
}

static int text_heard(lost_text_t *l, int rc) {
    t_lost = NULL;
    if (l->draws && !is_heard()) { // another thread has set one just now: nobody knows what libass said
        lost_lock(l);
        if (l->seeks) { // nor whether it found the last one after all
            l->n -= l->added;
            l->seeks = 0;
        }
        lose(l, LOST_KNOWS, "", 0);
        lost_unlock(l);
    }
    return rc;
}

// Around every call that makes a graph run, for there libass draws, and that it has no font at all it says in the log alone.
// So `hear_log` takes its place again each time, also from a callback that the program has set meanwhile.
#define HEAR(l, call) (hear_text(l), text_heard(l, call))

typedef struct cmap {
    uint8_t *data;
    int64_t n;
    int64_t at; // of the table for Unicode
} cmap_t;

static uint32_t cmap_u16(const cmap_t *m, int64_t at) { return at >= 0 && at + 2 <= m->n ? AV_RB16(m->data + at) : 0; }
static uint32_t cmap_u32(const cmap_t *m, int64_t at) { return at >= 0 && at + 4 <= m->n ? AV_RB32(m->data + at) : 0; }

// Whether the table for characters at `t` is one of a known format and all there, by the rules of FreeType, which passes
// over any other.
static int is_cmap_whole(const cmap_t *m, int64_t t) {
    int64_t left = m->n - t, format = cmap_u16(m, t), length = format < 8 ? cmap_u16(m, t + 2) : cmap_u32(m, t + 4);
    if (t < 4 || left < 10) {
        return 0;
    }
    switch (format) {
    case 4: {
        int64_t twice = cmap_u16(m, t + 6) & ~1u;
        if (FFMIN(length, left) < 16 + 4 * twice) { // a length that is too large is common: it has only 16 bits
            return 0;
        }
        for (int64_t i = 0; i < twice; i += 2) {
            int64_t start = cmap_u16(m, t + 16 + twice + i), end = cmap_u16(m, t + 14 + i), at = t + 16 + 3 * twice + i;
            int64_t offset = cmap_u16(m, at);
            if (i == twice - 2 && start == 0xFFFF && end == 0xFFFF) {
                continue; // no character; what it says is wrong in many fonts
            }
            if (start > end || (offset != 0 && offset != 0xFFFF && at + offset + 2 * (end - start + 1) > m->n)) {
                return 0;
            }
        }
        return 1;
    }
    case 6:
        return length <= left && length >= 10 + 2 * (int64_t)cmap_u16(m, t + 8);
    case 10:
        return length <= left && length >= 20 && length >= 20 + 2 * (int64_t)cmap_u32(m, t + 16);
    case 12:
    case 13: {
        int64_t n = cmap_u32(m, t + 12), last = -1;
        if (length > left || length < 16 + 12 * n) {
            return 0;
        }
        for (int64_t at = t + 16; n > 0; n--, at += 12) {
            int64_t start = cmap_u32(m, at), end = cmap_u32(m, at + 4);
            if (start <= last || end < start) {
                return 0;
            }
            last = end;
        }
        return 1;
    }
    default:
        return 0;
    }
}

// Reads the table of characters of the first font in `path` and picks the part FreeType would. Negative: no such font,
// or one of another kind.
static int32_t read_cmap(const char *path, cmap_t *m) {
    uint8_t head[16] = {0};
    AVIOContext *io = NULL;
    AVDictionary *opts = NULL;
    char *url = file_url(path);
    int rc = url == NULL ? AVERROR(ENOMEM) : av_dict_set(&opts, "protocol_whitelist", "file", 0);
    rc = rc < 0 ? rc : avio_open2(&io, url, AVIO_FLAG_READ, NULL, &opts);
    av_dict_free(&opts);
    av_free(url);
    if (rc < 0) {
        return rc;
    }
    rc = AVERROR_INVALIDDATA;
    int64_t first = 0;
    int whole = avio_read(io, head, 16) == 16;
    if (whole && AV_RB32(head) == MKBETAG('t', 't', 'c', 'f')) {
        first = AV_RB32(head + 12);
        whole = AV_RB32(head + 8) > 0;
    }
    whole = whole && avio_seek(io, first, SEEK_SET) == first && avio_read(io, head, 12) == 12;
    uint32_t kind = AV_RB32(head), n = 0;
    if (!whole) {
        n = 0;
    } else if (kind == 0x00010000 || kind == MKBETAG('O', 'T', 'T', 'O') || kind == MKBETAG('t', 'r', 'u', 'e')) {
        n = AV_RB16(head + 4);
    }
    for (uint32_t i = 0; i < n && avio_read(io, head, 16) == 16; i++) {
        int64_t at = AV_RB32(head + 8), size = AV_RB32(head + 12);
        if (AV_RB32(head) != MKBETAG('c', 'm', 'a', 'p')) {
            continue;
        }
        if (size < 4 || size > 1 << 24 || avio_seek(io, at, SEEK_SET) != at) {
            break;
        }
        m->data = malloc((size_t)size);
        m->n = size;
        rc = m->data == NULL ? AVERROR(ENOMEM) : avio_read(io, m->data, (int)size) == size ? 0 : AVERROR_INVALIDDATA;
        break;
    }
    avio_closep(&io);
    m->at = -1;
    if (rc == 0 && cmap_u16(m, 0) != 0) {
        rc = AVERROR_INVALIDDATA; // no version but 0 is known
    }
    for (int all = 1; rc == 0 && m->at < 0 && all >= 0; all--) { // first one with more than 65536 characters
        for (int64_t i = (int64_t)cmap_u16(m, 2) - 1; m->at < 0 && i >= 0; i--) {
            uint32_t platform = cmap_u16(m, 4 + 8 * i), encoding = cmap_u16(m, 6 + 8 * i);
            int64_t at = cmap_u32(m, 8 + 8 * i);
            int unicode = platform == 0 ? encoding != 5 : platform == 3 && (encoding == 1 || encoding == 10);
            int big = platform == 0 ? encoding == 4 : encoding == 10;
            if (unicode && (big || !all) && is_cmap_whole(m, at)) {
                m->at = at;
            }
        }
    }
    return rc != 0 ? rc : m->at < 0 ? AVERROR_INVALIDDATA : 0;
}

static int cmap_has(const cmap_t *m, uint32_t c) {
    int64_t t = m->at;
    switch (cmap_u16(m, t)) {
    case 4: {
        int64_t twice = cmap_u16(m, t + 6) & ~1u;
        for (int64_t i = 0; c <= 0xFFFF && i < twice; i += 2) {
            int64_t offset_at = t + 16 + 3 * twice + i;
            uint32_t start = cmap_u16(m, t + 16 + twice + i), delta = cmap_u16(m, t + 16 + 2 * twice + i);
            if (c < start || c > cmap_u16(m, t + 14 + i)) {
                continue;
            }
            uint32_t offset = cmap_u16(m, offset_at), glyph = c;
            if (offset == 0xFFFF) {
                return 0;
            }
            if (offset != 0 && (glyph = cmap_u16(m, offset_at + offset + 2 * (int64_t)(c - start))) == 0) {
                return 0;
            }
            return ((glyph + delta) & 0xFFFF) != 0;
        }
        return 0;
    }
    case 6: {
        uint32_t first = cmap_u16(m, t + 6);
        return c >= first && c - first < cmap_u16(m, t + 8) && cmap_u16(m, t + 10 + 2 * (int64_t)(c - first)) != 0;
    }
    case 10: {
        uint32_t first = cmap_u32(m, t + 12);
        return c >= first && c - first < cmap_u32(m, t + 16) && cmap_u16(m, t + 20 + 2 * (int64_t)(c - first)) != 0;
    }
    default: { // 12 and 13: ranges of characters
        int same = cmap_u16(m, t) == 13;
        for (int64_t low = 0, high = cmap_u32(m, t + 12); low < high;) {
            int64_t mid = (low + high) / 2, at = t + 16 + 12 * mid;
            uint32_t start = cmap_u32(m, at);
            if (c < start) {
                high = mid;
            } else if (c > cmap_u32(m, at + 4)) {
                low = mid + 1;
            } else {
                return cmap_u32(m, at + 8) + (same ? 0 : c - start) != 0;
            }
        }
        return 0;
    }
    }
}

// Looks up what a `drawtext` writes now. Not what `%{...}` or a part of the date stands for, which is known only while it
// draws.
static int32_t look_up(lost_text_t *l, AVFilterContext *ctx) {
    enum { AS_IS, EXPANDED, DATED };
    char *text = NULL, *font = NULL, *family = NULL, *source = NULL, *clock = NULL;
    int64_t way = EXPANDED;
    cmap_t map = {0};
    av_opt_get(ctx->priv, "text", 0, (uint8_t **)&text);
    av_opt_get(ctx->priv, "fontfile", 0, (uint8_t **)&font);
    av_opt_get(ctx->priv, "font", 0, (uint8_t **)&family); // only where fontconfig looks for the file
    av_opt_get(ctx->priv, "text_source", 0, (uint8_t **)&source); // it writes what another filter found in the picture
    av_opt_get(ctx->priv, "timecode", 0, (uint8_t **)&clock); // stands behind the text, which is then written as it is
    av_opt_get_int(ctx->priv, "expansion", 0, &way);
    int named = font != NULL && font[0] != 0, timed = clock != NULL && clock[0] != 0;
    const char *name = named ? font : family != NULL ? family : "";
    int32_t st = named && (source == NULL || source[0] == 0) ? read_cmap(font, &map) : AVERROR_INVALIDDATA;
    if (timed && st == 0) {
        char *all = av_asprintf("%s0123456789:%s", text != NULL ? text : "", strpbrk(clock, ";.") != NULL ? ";" : "");
        av_free(text);
        text = all;
        way = AS_IS;
        st = all == NULL ? AVERROR(ENOMEM) : 0;
    }
    int known = st == 0;
    lost_lock(l);
    if (!known && st != AVERROR(ENOMEM)) {
        lose(l, LOST_KNOWS, name, strlen(name));
        st = 0;
    }
    const uint8_t *p = (const uint8_t *)(text != NULL ? text : "");
    const uint8_t *end = p + strlen((const char *)p);
    while (known && st == 0 && p < end) {
        int32_t code = 0;
        if (*p == '%' && way == EXPANDED) {
            if (*++p == '{') {
                const char *stop = (const char *)p;
                char *inside = av_get_token(&stop, "}");
                av_free(inside);
                p = (const uint8_t *)stop + (inside != NULL && *stop == '}');
                if (inside == NULL) {
                    st = AVERROR(ENOMEM);
                }
            }
            continue;
        }
        if (*p == '%' && way == DATED) {
            p++;
            p += strspn((const char *)p, "-_0^#123456789EO"); // as in "%-d" and "%Ey"
            if (*p != '%') {
                p += p < end;
                continue;
            } // "%%" writes one
        }
        if (*p == '\\' && way == EXPANDED && p + 1 < end) {
            p++;
        }
        if (av_utf8_decode(&code, &p, end, AV_UTF8_FLAG_ACCEPT_NON_CHARACTERS) >= 0 && !cmap_has(&map, (uint32_t)code) &&
            lose(l, code, name, strlen(name))) {
            l->at[l->n - 1].chosen = 1;
        }
    }
    lost_unlock(l);
    free(map.data);
    av_free(text);
    av_free(font);
    av_free(family);
    av_free(source);
    av_free(clock);
    return st != 0 ? status_of(st) : 0;
}

// Each font, and behind it "a" (nothing written in it is there), "u" (unknown) or "c" with the missing characters.
static int64_t give_lost(const lost_text_t *l, uint8_t **out) {
    AVBPrint text;
    av_bprint_init(&text, 0, INT32_MAX);
    for (int f = 0; f < l->n_fonts; f++) {
        int some = 0;
        for (int i = 0; i < l->n; i++) {
            if (l->at[i].font == f && l->at[i].code <= 0) {
                put_text(&text, l->fonts[f]);
                put_text(&text, l->at[i].code == LOST_ALL ? "a" : "u");
            }
        }
        for (int i = 0; i < l->n; i++) {
            if (l->at[i].font == f && l->at[i].code > 0) {
                uint8_t bytes[8], *to = bytes;
                if (!some) {
                    put_text(&text, l->fonts[f]);
                    av_bprintf(&text, "c");
                    some = 1;
                }
                uint32_t code = (uint32_t)l->at[i].code;
                code = code >= 0xD800 && code < 0xE000 ? 0xFFFD : code;
                PUT_UTF8(code, uint8_t byte, *to++ = byte;)
                av_bprint_append_data(&text, (const char *)bytes, (unsigned)(to - bytes));
            }
        }
        if (some) {
            av_bprint_append_data(&text, "", 1);
        }
    }
    return l->no_memory ? PION_FFMPEG_E_NOMEM : give_text(&text, out);
}

static int64_t give_used(const lost_text_t *l, uint8_t **out) {
    AVBPrint text;
    av_bprint_init(&text, 0, INT32_MAX);
    for (int i = 0; i < l->n_used; i++) {
        av_bprint_append_data(&text, l->used[i], (unsigned)used_length(l->used[i]));
    }
    return l->no_memory ? PION_FFMPEG_E_NOMEM : give_text(&text, out);
}

// An error that says how to get a font, on Linux with `install`.
static int32_t say_no_font(const char *what, const char *install) {
#if defined(__linux__) && !defined(__ANDROID__)
    const char *or = ", or ";
#else
    const char *or = install = "";
#endif
    return why_says(PION_FFMPEG_E_NO_FONT, "%s: %s%sput a folder with fonts into `files` and name it with the option fontsdir of the filter", what,
                    install, or);
}

static int32_t no_font(const lost_text_t *l) {
    const char *asked = l->fonts[l->none - 1];
    char what[256];
    snprintf(what, sizeof(what), "there is no font to draw the subtitles with, neither %s nor another", asked[0] != 0 ? bsf_name(asked).s : "the one they ask for");
    return say_no_font(what, "install one, as with `apt install fonts-noto-cjk`, which has Latin, Chinese, Japanese and Korean");
}

// ---------------------------------------------------------------------------------------------
// Filter
// ---------------------------------------------------------------------------------------------

typedef struct filter_input {
    AVFilterContext *src;
    int kind, w, h, rate, channels, is_float, deep;
    AVRational tick; // of the times given to the graph
    AVRational step; // one picture / one sample
    int64_t base;    // when the last picture or block whose time was given starts, in ticks
    int64_t count;   // pictures / samples from there on
    int over;        // ended by the caller, or the graph takes no more
    int64_t clear_us; // when the subtitle given last is over; UNKNOWN = nothing to clear
    int lasts;       // that subtitle has no end
    AVBufferPool *pool; // of its pictures (`picture_memory`)
    int row;            // bytes from one row of them to the next
} filter_input_t;

// A frame that came out and was not taken yet.
typedef struct held_frame {
    AVFrame *frame;
    int64_t size;
    struct held_frame *next;
} held_frame_t;

typedef struct filter_output {
    AVFilterContext *sink;
    int kind;        // of what comes out
    int format;      // of its pictures or its sound
    int in_yuv;      // these pictures become RGBA only behind the graph (`pion_ffmpeg_yuv.h`)
    int64_t next_us; // where the next frame starts if it does not say
    uint64_t feeds;  // the inputs it is made of, a bit for each
    uint64_t shares; // the other outputs that share a filter upstream with it, a bit for each
    // Only where `queued`:
    held_frame_t *first, *last;
    int64_t at_us;   // how far it has come: the time of its last frame, or of its inputs once all they had is used up
    int ahead;       // frames beyond its inputs since one of them got something
    int dry;         // gives nothing more until an input gets something
    int over;        // FFmpeg has no more for it
    int told;        // and the caller of `next_of` for any output knows
    int closed;      // the caller wants no more
} filter_output_t;

struct filter;
static int32_t send_clear(struct filter *f, filter_input_t *in, int64_t next_us);

typedef struct filter {
    AVFilterGraph *graph;
    unsigned described; // so many of its filters are those of the description, and the inputs
    unsigned linked;    // and so many with the ends; the others FFmpeg put between them
    AVFrame *frame;
    int is_float;    // sound that comes out does
    int deep;        // pictures that do have 16 bits a colour
    AVDictionary *notes; // what the filters wrote on the last frame that came out
    lost_text_t *lost;   // text that is not in the pictures, and the fonts of what is
    int checks;          // the caller asks for that text himself
    int n;
    filter_input_t in[PION_FFMPEG_MAX_INPUTS];
    int queued;      // what comes out goes through `held`: the outputs were named, or the caller asked for any
    int64_t held;    // bytes of the frames that wait in them
    int32_t failed;  // what the graph failed with: what waits still comes, then this
    int broken;      // a filter is left without a value it needs (`change_option`): the graph never runs again
    int n_out;
    filter_output_t out[PION_FFMPEG_MAX_OUTPUTS];
} filter_t;

// The first frame that waits in `o`, which the caller has to free, or NULL.
static AVFrame *take_held(filter_t *f, filter_output_t *o) {
    held_frame_t *first = o->first;
    if (first == NULL) {
        return NULL;
    }
    AVFrame *frame = first->frame;
    o->first = first->next;
    o->last = o->first == NULL ? NULL : o->last;
    f->held -= first->size;
    free(first);
    return frame;
}

static void drop_waiting(filter_t *f, filter_output_t *o) {
    while (o->first != NULL) {
        AVFrame *frame = take_held(f, o);
        av_frame_free(&frame);
    }
}

// One with nothing in it yet, to be opened as `cfg` says, or NULL: no memory.
static filter_t *filter_new(const int64_t *cfg) {
    filter_t *f = calloc(1, sizeof(*f));
    lost_text_t *lost = calloc(1, sizeof(*lost));
    if (f == NULL || lost == NULL) {
        free(f);
        free(lost);
        return NULL;
    }
    f->lost = lost;
    f->checks = (cfg[PION_FFMPEG_FCFG_WIDE] & PION_FFMPEG_CHECK_TEXT) != 0;
    return f;
}

static void filter_free(filter_t *f) {
    if (f != NULL) {
        for (int i = 0; i < f->n_out; i++) {
            drop_waiting(f, &f->out[i]);
        }
        avfilter_graph_free(&f->graph);
        av_frame_free(&f->frame);
        for (int i = 0; i < f->n; i++) {
            av_buffer_pool_uninit(&f->in[i].pool); // a picture that the caller still has keeps it
        }
        av_dict_free(&f->notes);
        lost_clear(f->lost);
        free(f->lost);
        free(f);
    }
}

#include "pion_ffmpeg_aids.h"
#include "pion_ffmpeg_scopes.h"
#include "pion_ffmpeg_yuv.h"

static int32_t check_filter_cfg(const int64_t *cfg) {
    if (cfg == NULL || cfg[PION_FFMPEG_FCFG_INPUTS] < 0 || cfg[PION_FFMPEG_FCFG_INPUTS] > PION_FFMPEG_MAX_INPUTS ||
        cfg[PION_FFMPEG_FCFG_THREADS] < 0 || cfg[PION_FFMPEG_FCFG_THREADS] > 1024 ||
        cfg[PION_FFMPEG_FCFG_FILES] < 0 || cfg[PION_FFMPEG_FCFG_FILES] > PION_FFMPEG_MAX_FILES) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    const int64_t *in = cfg + PION_FFMPEG_FCFG_CELLS;
    for (int64_t i = 0; i < cfg[PION_FFMPEG_FCFG_INPUTS]; i++, in += PION_FFMPEG_FIN_CELLS) {
        if (in[PION_FFMPEG_FIN_KIND] == PION_FFMPEG_KIND_VIDEO) {
            int64_t num = in[PION_FFMPEG_FIN_FPS_NUM];
            int64_t den = in[PION_FFMPEG_FIN_FPS_DEN];
            if (in[PION_FFMPEG_FIN_WIDTH] <= 0 || in[PION_FFMPEG_FIN_HEIGHT] <= 0 || num <= 0 || den <= 0 ||
                num > INT32_MAX || den > INT32_MAX || num / den > 1000) {
                return PION_FFMPEG_E_BAD_ARG;
            }
            if (!size_ok(in[PION_FFMPEG_FIN_WIDTH], in[PION_FFMPEG_FIN_HEIGHT])) {
                return PION_FFMPEG_E_LIMIT;
            }
        } else if (in[PION_FFMPEG_FIN_KIND] != PION_FFMPEG_KIND_AUDIO || in[PION_FFMPEG_FIN_RATE] <= 0 ||
                   in[PION_FFMPEG_FIN_RATE] > PION_FFMPEG_MAX_RATE || in[PION_FFMPEG_FIN_CHANNELS] <= 0 ||
                   in[PION_FFMPEG_FIN_CHANNELS] > PION_FFMPEG_MAX_CHANNELS) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    return 0;
}

// Makes the source of one input and links it to the graph's open end `to`.
static int32_t open_input(filter_t *f, filter_input_t *in, const int64_t *cfg, const AVFilterInOut *to) {
    char args[256];
    in->kind = (int)cfg[PION_FFMPEG_FIN_KIND];
    in->clear_us = PION_FFMPEG_UNKNOWN;
    in->w = (int)cfg[PION_FFMPEG_FIN_WIDTH];
    in->h = (int)cfg[PION_FFMPEG_FIN_HEIGHT];
    in->rate = (int)cfg[PION_FFMPEG_FIN_RATE];
    in->channels = (int)cfg[PION_FFMPEG_FIN_CHANNELS];
    int video = in->kind == PION_FFMPEG_KIND_VIDEO;
    in->deep = video && cfg[PION_FFMPEG_FIN_WIDE] != 0;
    in->is_float = !video && cfg[PION_FFMPEG_FIN_WIDE] != 0;
    if (video) {
        int num = (int)cfg[PION_FFMPEG_FIN_FPS_NUM];
        int den = (int)cfg[PION_FFMPEG_FIN_FPS_DEN];
        in->tick = US;
        in->step = (AVRational){den, num};
        snprintf(args, sizeof(args), "video_size=%dx%d:pix_fmt=%s:time_base=1/1000000:pixel_aspect=1/1:frame_rate=%d/%d",
                 in->w, in->h, av_get_pix_fmt_name(rgba_of(in->deep)), num, den);
    } else {
        char layout[128];
        AVChannelLayout channels = {0};
        av_channel_layout_default(&channels, in->channels);
        int rc = av_channel_layout_describe(&channels, layout, sizeof(layout));
        av_channel_layout_uninit(&channels);
        if (rc < 0) {
            return status_of(rc);
        }
        in->tick = in->step = (AVRational){1, in->rate};
        snprintf(args, sizeof(args), "time_base=1/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s", in->rate, in->rate,
                 av_get_sample_fmt_name(format_of(in->is_float)), layout);
    }
    int rc = avfilter_graph_create_filter(&in->src, avfilter_get_by_name(video ? "buffer" : "abuffer"), "input", args,
                                          NULL, f->graph);
    if (rc < 0) {
        return status_of(rc);
    }
    return avfilter_link(in->src, 0, to->filter_ctx, (unsigned)to->pad_idx) != 0 ? PION_FFMPEG_E_BAD_GRAPH : 0;
}

// Links every input to the end its label names, then the others to the ends without one, in order.
static int32_t open_inputs(filter_t *f, const char *labels, const int64_t *cfg, AVFilterInOut **ins) {
    for (int named = 1; named >= 0; named--) {
        const char *label = labels;
        for (int i = 0; i < f->n; i++, label += strlen(label) + 1) {
            if (f->in[i].src != NULL) {
                continue;
            }
            AVFilterInOut *to = take_end(ins, named ? label : NULL);
            if (to == NULL || (!named && to->name != NULL)) {
                avfilter_inout_free(&to);
                if (named) {
                    continue;
                }
                return PION_FFMPEG_E_BAD_GRAPH;
            }
            int32_t st = open_input(f, &f->in[i], cfg + PION_FFMPEG_FCFG_CELLS + i * PION_FFMPEG_FIN_CELLS, to);
            avfilter_inout_free(&to);
            if (st != 0) {
                return st;
            }
        }
    }
    return *ins != NULL ? PION_FFMPEG_E_BAD_GRAPH : 0;
}

// One output, as RGBA (or YUV, where `end_in_yuv` says so) or samples of the format asked for.
static int32_t open_output(filter_t *f, filter_output_t *o, const AVFilterInOut *out) {
    int video = avfilter_pad_get_type(out->filter_ctx->output_pads, out->pad_idx) == AVMEDIA_TYPE_VIDEO;
    AVFilterContext *format = NULL;
    o->kind = video ? PION_FFMPEG_KIND_VIDEO : PION_FFMPEG_KIND_AUDIO;
    if (!o->in_yuv) {
        o->format = video ? (int)rgba_of(f->deep) : (int)format_of(f->is_float);
    }
    char want[64];
    snprintf(want, sizeof(want), video ? "pix_fmts=%s" : "sample_fmts=%s",
             video ? av_get_pix_fmt_name(o->format) : av_get_sample_fmt_name(o->format));
    int rc = avfilter_graph_create_filter(&format, avfilter_get_by_name(video ? "format" : "aformat"), "convert", want, NULL,
                                          f->graph);
    if (rc >= 0) {
        rc = avfilter_graph_create_filter(&o->sink, avfilter_get_by_name(video ? "buffersink" : "abuffersink"), "output",
                                          NULL, NULL, f->graph);
    }
    if (rc >= 0) {
        rc = avfilter_link(out->filter_ctx, (unsigned)out->pad_idx, format, 0);
    }
    if (rc >= 0 && o->in_yuv) {
        rc = put_yuv_end(f->graph, o->format, &format);
    }
    if (rc >= 0) {
        rc = avfilter_link(format, 0, o->sink, 0);
    }
    return rc < 0 ? status_of(rc) : 0;
}

// Links the outputs: the one end that is open, or those with the `names`, in that order. None may be left.
static int32_t open_outputs(filter_t *f, const char *names, int n, AVFilterInOut **outs) {
    f->queued = n > 0;
    int32_t st = 0;
    for (int i = 0; st == 0 && i < (n > 0 ? n : 1); i++) {
        AVFilterInOut *out = take_end(outs, n > 0 ? names : NULL);
        if (out == NULL) {
            return PION_FFMPEG_E_BAD_GRAPH;
        }
        f->out[i].at_us = INT64_MIN;
        f->n_out = i + 1;
        st = open_output(f, &f->out[i], out);
        avfilter_inout_free(&out);
        names = n > 0 ? names + strlen(names) + 1 : names;
    }
    return st == 0 && *outs != NULL ? PION_FFMPEG_E_BAD_GRAPH : st;
}

// Finds which inputs each output is made of, and which other outputs share a filter upstream with it.
static int32_t find_feeds(filter_t *f) {
    unsigned n = f->graph->nb_filters;
    AVFilterContext *const *all = f->graph->filters;
    unsigned *next = calloc(n, 2 * sizeof(*next)); // the filters to look at, and which were put there
    uint64_t *owners = calloc(n, sizeof(*owners));
    if (next == NULL || owners == NULL) {
        free(next);
        free(owners);
        return PION_FFMPEG_E_NOMEM;
    }
    unsigned *seen = next + n;
    for (int i = 0; i < f->n_out; i++) {
        unsigned count = 0;
        memset(seen, 0, n * sizeof(*seen));
        for (unsigned k = 0; k < n; k++) {
            if (all[k] == f->out[i].sink) {
                seen[k] = 1;
                next[count++] = k;
            }
        }
        for (unsigned at = 0; at < count; at++) {
            unsigned idx = next[at];
            const AVFilterContext *ctx = all[idx];
            owners[idx] |= (uint64_t)1 << i;
            for (int k = 0; k < f->n; k++) {
                f->out[i].feeds |= f->in[k].src == ctx ? (uint64_t)1 << k : 0;
            }
            for (unsigned k = 0; k < ctx->nb_inputs; k++) {
                unsigned from = 0;
                while (from < n && all[from] != ctx->inputs[k]->src) {
                    from++;
                }
                if (from < n && !seen[from]) {
                    seen[from] = 1;
                    next[count++] = from;
                }
            }
        }
    }
    for (unsigned k = 0; k < n; k++) {
        uint64_t m = owners[k];
        for (int i = 0; i < f->n_out; i++) {
            if ((m >> i & 1) != 0) {
                f->out[i].shares |= m & ~((uint64_t)1 << i);
            }
        }
    }
    free(owners);
    free(next);
    return 0;
}

// Refuses a graph in which something comes back to a filter it went through: FFmpeg opens some of them
// and then waits for ever for a frame or takes ever more memory. What can be put in order, each filter after
// all that feed it, has no loop.
static int32_t check_loops(const AVFilterGraph *graph) {
    unsigned n = graph->nb_filters;
    unsigned *waits = calloc(n, 2 * sizeof(*waits)); // of each filter, the inputs whose source has no place yet
    if (waits == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    unsigned *order = waits + n;
    unsigned placed = 0;
    for (unsigned i = 0; i < n; i++) {
        waits[i] = graph->filters[i]->nb_inputs;
        if (waits[i] == 0) {
            order[placed++] = i;
        }
    }
    for (unsigned at = 0; at < placed; at++) {
        const AVFilterContext *ctx = graph->filters[order[at]];
        for (unsigned k = 0; k < ctx->nb_outputs; k++) {
            unsigned to = 0;
            while (to < n && graph->filters[to] != ctx->outputs[k]->dst) {
                to++;
            }
            if (to < n && --waits[to] == 0) {
                order[placed++] = to;
            }
        }
    }
    free(waits);
    if (placed < n) {
        return why_says(PION_FFMPEG_E_BAD_GRAPH, "the filter graph has a loop");
    }
    return 0;
}

#include "pion_ffmpeg_faults.h"

// Makes a graph whose ends are all linked ready to run, and looks at the sizes it came to. GRAPH_AGAIN: make it anew and come here
// once more, with `settled` as it is now. Whoever opens a graph begins with an empty one and frees it.
static int32_t configure_graph(AVFilterGraph *graph, settled_t *settled) {
    const unsigned n = settled->aids.own = graph->nb_filters;
    AVFilterContext **own = av_memdup(graph->filters, n * sizeof(own[0]));
    int32_t st = own == NULL ? PION_FFMPEG_E_NOMEM : check_loops(graph);
    st = st == 0 ? put_aids(graph, own, &settled->aids) : st;
    st = st == 0 ? config_graph(graph, settled) : st;
    if (own != NULL) {
        own_first(graph, own, n);
    }
    av_free(own);
    for (unsigned i = 0; st == 0 && i < graph->nb_filters; i++) {
        const AVFilterContext *ctx = graph->filters[i];
        for (unsigned k = 0; k < ctx->nb_inputs; k++) {
            const AVFilterLink *link = ctx->inputs[k];
            if (link->type == AVMEDIA_TYPE_VIDEO && !size_ok(link->w, link->h)) {
                st = PION_FFMPEG_E_LIMIT;
            }
        }
    }
    int asks = 0;
    for (unsigned i = 0; st == 0 && i < n; i++) {
        st = check_made(graph->filters[i], i, &settled->aids);
        asks |= st == GRAPH_AGAIN;
        st = st == GRAPH_AGAIN ? 0 : st;
    }
    if (st == 0 && asks) {
        settled_anew(settled);
        st = GRAPH_AGAIN;
    }
    return st;
}

// GRAPH_AGAIN as with `configure_graph`: free `f` and start with a new one.
static int32_t filter_start(filter_t *f, const char *names, const int64_t *cfg, int outputs, settled_t *settled) {
    AVFilterInOut *ins = NULL;
    AVFilterInOut *outs = NULL;
    f->n = (int)cfg[PION_FFMPEG_FCFG_INPUTS];
    f->is_float = (cfg[PION_FFMPEG_FCFG_WIDE] & PION_FFMPEG_WIDE_SOUND) != 0;
    f->deep = (cfg[PION_FFMPEG_FCFG_WIDE] & PION_FFMPEG_WIDE_PICTURES) != 0;
    f->frame = av_frame_alloc();
    f->graph = avfilter_graph_alloc();
    if (f->frame == NULL || f->graph == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    f->graph->nb_threads = (int)cfg[PION_FFMPEG_FCFG_THREADS];
    // For the conversions FFmpeg puts between filters, as the reader and the writer convert.
    f->graph->scale_sws_opts = av_strdup(SCALE_OPTIONS);
    if (f->graph->scale_sws_opts == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    const char *labels = names + strlen(names) + 1;
    const char *paths = labels;
    for (int i = 0; i < f->n; i++) {
        paths += strlen(paths) + 1;
    }
    const char *out_names = paths;
    for (int64_t i = 0; i < cfg[PION_FFMPEG_FCFG_FILES]; i++) {
        out_names += strlen(out_names) + 1;
    }
    allowed_files_t files = {0};
    int32_t st = read_files(&files, paths, (int)cfg[PION_FFMPEG_FCFG_FILES]);
    if (st == 0) {
        st = parse_graph(f->graph, names, &files, &ins, &outs);
    }
    free_files(&files);
    if (st == 0) {
        st = open_inputs(f, labels, cfg, &ins);
    }
    f->described = f->graph->nb_filters;
    if (st == 0) {
        st = open_outputs(f, out_names, outputs, &outs);
    }
    f->linked = f->graph->nb_filters;
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    for (unsigned i = 0; st == 0 && i < f->graph->nb_filters; i++) {
        will_draw(f->lost, f->graph->filters[i]);
    }
    st = st == 0 ? configure_graph(f->graph, settled) : st;
    return st == 0 ? find_feeds(f) : st;
}

int64_t pion_ffmpeg_filter_open(const char *names, int64_t names_len, const int64_t *cfg) {
    return pion_ffmpeg_filter_open_outputs(names, names_len, cfg, 0);
}

int64_t pion_ffmpeg_filter_open_outputs(const char *names, int64_t names_len, const int64_t *cfg, int32_t outputs) {
    int32_t st = outputs < 0 || outputs > PION_FFMPEG_MAX_OUTPUTS ? PION_FFMPEG_E_BAD_ARG : check_filter_cfg(cfg);
    if (st != 0) {
        return st;
    }
    if (names == NULL || names_len <= 0 || names_len > INT32_MAX) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    const char *p = names;
    const char *end = names + names_len;
    for (int64_t i = 0; i <= cfg[PION_FFMPEG_FCFG_INPUTS] + cfg[PION_FFMPEG_FCFG_FILES] + outputs; i++) {
        const char *nul = p < end ? memchr(p, 0, (size_t)(end - p)) : NULL;
        if (nul == NULL || nul == p || (i == 0 && nul - p > PION_FFMPEG_MAX_GRAPH)) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        p = nul + 1;
    }
    if (p != end) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    st = begin();
    if (st != 0) {
        return st;
    }
    filter_t *f = NULL;
    settled_t settled = {0};
    do {
        filter_free(f);
        f = filter_new(cfg);
        st = f != NULL ? filter_start(f, names, cfg, outputs, &settled) : PION_FFMPEG_E_NOMEM;
    } while (st == GRAPH_AGAIN);
    f = st == 0 ? end_in_yuv(f, names, cfg, outputs, &settled) : f;
    settled_free(&settled);
    int64_t h = st == 0 ? publish(f, PION_FFMPEG_SLOT_FILTER) : st;
    if (h <= 0) {
        filter_free(f);
    }
    return h;
}

int64_t pion_ffmpeg_filter_notes(int64_t h, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = give_dict(((filter_t *)s->obj)->notes, out);
    release(s);
    return n;
}

int64_t pion_ffmpeg_filter_missing(int64_t h, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    filter_t *f = s->obj;
    int64_t n = f->checks ? 0 : PION_FFMPEG_E_BAD_ARG;
    for (unsigned i = 0; n == 0 && i < f->graph->nb_filters; i++) {
        if (strcmp(f->graph->filters[i]->filter->name, "drawtext") == 0) {
            n = look_up(f->lost, f->graph->filters[i]);
        }
    }
    n = n == 0 ? give_lost(f->lost, out) : n;
    release(s);
    return n;
}

int64_t pion_ffmpeg_filter_fonts(int64_t h, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = give_used(((filter_t *)s->obj)->lost, out);
    release(s);
    return n;
}

// Whether a picture lacks text for want of any font, and the caller does not look for himself.
static int is_fontless(const filter_t *f) { return f->lost->none != 0 && !f->checks; }

int32_t pion_ffmpeg_filter_close(int64_t h) {
    int32_t rc = 0;
    filter_free(unpublish(h, PION_FFMPEG_SLOT_FILTER, &rc));
    return rc;
}

int32_t pion_ffmpeg_filter_output(int64_t h, int64_t *info) { return pion_ffmpeg_filter_output_at(h, 0, info); }

int32_t pion_ffmpeg_filter_output_at(int64_t h, int32_t index, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const filter_t *f = s->obj;
    if (index < 0 || index >= f->n_out) {
        release(s);
        return PION_FFMPEG_E_BAD_ARG;
    }
    const filter_output_t *o = &f->out[index];
    memset(info, 0, 7 * sizeof(*info));
    info[0] = o->kind;
    if (o->kind == PION_FFMPEG_KIND_VIDEO) {
        AVRational rate = av_buffersink_get_frame_rate(o->sink);
        info[1] = av_buffersink_get_w(o->sink);
        info[2] = av_buffersink_get_h(o->sink);
        if (rate.num > 0 && rate.den > 0) {
            info[3] = rate.num;
            info[4] = rate.den;
        }
    } else {
        info[5] = av_buffersink_get_sample_rate(o->sink);
        info[6] = av_buffersink_get_channels(o->sink);
    }
    release(s);
    return 0;
}

// Where what follows the last picture or block starts, in ticks.
static int64_t input_next(const filter_input_t *in) {
    int64_t t = av_rescale_q(in->count, in->step, in->tick);
    return clamp_us(in->base + (t < 0 ? FAR_US : clamp_us(t))); // negative: does not fit
}

// An input got something, or its end: every output may have more.
static void refresh(filter_t *f) {
    for (int i = 0; i < f->n_out; i++) {
        f->out[i].dry = f->out[i].ahead = 0;
    }
}

// Memory for the picture that `frame` describes. The system clears each block it gives, page by page, which costs more than
// many a filter does; so the graph gives a block back to the input, never to the system. As between FFmpeg's own filters, the
// input has as many as the graph once held at a time, until it is closed. The first one is as FFmpeg makes it, and tells how
// large the others are and how far apart their rows lie.
static int picture_memory(filter_input_t *in, AVFrame *frame) {
    if (in->pool == NULL) {
        int rc = av_frame_get_buffer(frame, 0);
        if (rc >= 0) {
            in->row = frame->linesize[0];
            in->pool = av_buffer_pool_init(frame->buf[0]->size, NULL); // without memory for it the next one is a first one too
        }
        return rc;
    }
    frame->buf[0] = av_buffer_pool_get(in->pool);
    if (frame->buf[0] == NULL) {
        return AVERROR(ENOMEM);
    }
    frame->data[0] = frame->buf[0]->data;
    frame->linesize[0] = in->row;
    return 0;
}

// Gives `n` pictures (1) or samples to the graph.
static int32_t filter_send(filter_t *f, filter_input_t *in, const uint8_t *data, int n, int64_t pts_us) {
    AVFrame *frame = f->frame;
    int video = in->kind == PION_FFMPEG_KIND_VIDEO;
    int64_t pts = input_next(in);
    if (f->broken) {
        return f->failed;
    }
    if (pts_us != PION_FFMPEG_UNKNOWN) {
        if (clamp_us(pts_us) != pts_us) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        int64_t given = av_rescale_q(pts_us, US, in->tick);
        // Microseconds do not name a sample exactly: what is that close follows on.
        if (video || in->count == 0 || given < pts - 2 || given > pts + 2) {
            in->base = pts = given;
            in->count = 0;
        }
    }
    int rc = 0;
    if (video) {
        frame->format = rgba_of(in->deep);
        frame->width = in->w;
        frame->height = in->h;
        frame->sample_aspect_ratio = (AVRational){1, 1};
    } else {
        frame->format = format_of(in->is_float);
        frame->sample_rate = in->rate;
        frame->nb_samples = n;
        av_channel_layout_default(&frame->ch_layout, in->channels);
    }
    rc = video ? picture_memory(in, frame) : av_frame_get_buffer(frame, 0);
    if (rc >= 0) {
        if (video) {
            int row = in->w * pixel_of(in->deep);
            av_image_copy_plane(frame->data[0], frame->linesize[0], data, row, row, in->h);
        } else {
            memcpy(frame->data[0], data, (size_t)n * (size_t)in->channels * (size_t)bytes_of(in->is_float));
        }
        in->count += n;
        frame->pts = pts;
        *frame_ticks(frame) = input_next(in) - pts;
        rc = av_buffersrc_add_frame_flags(in->src, frame, 0); // takes the frame's data
    }
    av_frame_unref(frame);
    refresh(f);
    if (rc == AVERROR_EOF) {
        in->over = 1; // a `trim` that has all it wants
        return 0;
    }
    return rc < 0 ? status_of(rc) : 1;
}

// The input `index` of `kind` (0: of any) of a pinned filter, or NULL.
static filter_input_t *input_at(filter_t *f, int32_t index, int kind) {
    return index >= 0 && index < f->n && (kind == 0 || f->in[index].kind == kind) ? &f->in[index] : NULL;
}

int32_t pion_ffmpeg_filter_video(int64_t h, int32_t index, const uint8_t *rgba, int64_t len, int32_t width,
                                 int32_t height, int64_t pts_us) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    filter_input_t *in = input_at(s->obj, index, PION_FFMPEG_KIND_VIDEO);
    int32_t rc = PION_FFMPEG_E_BAD_ARG;
    if (in != NULL && rgba != NULL && width == in->w && height == in->h &&
        len == (int64_t)width * height * pixel_of(in->deep)) {
        in->clear_us = PION_FFMPEG_UNKNOWN;
        in->lasts = 0;
        rc = in->over ? 0 : filter_send(s->obj, in, rgba, 1, pts_us);
    }
    release(s);
    return rc;
}

int32_t pion_ffmpeg_filter_audio(int64_t h, int32_t index, const uint8_t *pcm, int64_t len, int32_t samples, int32_t rate,
                                 int32_t channels, int64_t pts_us) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    filter_input_t *in = input_at(s->obj, index, PION_FFMPEG_KIND_AUDIO);
    int32_t rc = PION_FFMPEG_E_BAD_ARG;
    if (in != NULL && rate == in->rate && channels == in->channels && len >= 0 && len <= INT32_MAX / 2 &&
        (pcm != NULL || len == 0) && len % (channels * bytes_of(in->is_float)) == 0 &&
        (samples == 0 || len == (int64_t)samples * channels * bytes_of(in->is_float))) {
        int n = (int)(len / (channels * bytes_of(in->is_float)));
        rc = in->over ? 0 : n == 0 ? 1 : filter_send(s->obj, in, pcm, n, pts_us);
    }
    release(s);
    return rc;
}

int32_t pion_ffmpeg_filter_end(int64_t h, int32_t index) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const filter_t *f = s->obj;
    filter_input_t *in = input_at(s->obj, index, 0);
    int rc = in == NULL ? PION_FFMPEG_E_BAD_ARG : f->broken ? f->failed : 0;
    if (rc == 0 && !in->over) {
        refresh(s->obj);
        int32_t cleared = send_clear(s->obj, in, PION_FFMPEG_UNKNOWN);
        in->over = 1;
        rc = av_buffersrc_close(in->src, input_next(in), 0);
        rc = cleared < 0 ? cleared : rc == AVERROR_EOF ? 0 : rc;
    }
    release(s);
    return rc < 0 ? status_of(rc) : 0;
}

// The input of those in `feeds` that the graph waits for most, or -1.
static int needed_input(const filter_t *f, uint64_t feeds) {
    int best = -1;
    unsigned most = 0;
    for (int i = 0; i < f->n; i++) {
        if (!f->in[i].over && (feeds >> i & 1) != 0) {
            unsigned failed = av_buffersrc_get_nb_failed_requests(f->in[i].src);
            if (best < 0 || failed > most) {
                best = i;
                most = failed;
            }
        }
    }
    return best;
}

// Tells of the picture or block in `frame`, and hands it over as it is.
static int64_t give_filtered(const filter_t *f, filter_output_t *o, AVFrame *frame, uint8_t **out, int64_t *info) {
    AVRational tb = av_buffersink_get_time_base(o->sink);
    int64_t size = 0;
    info[0] = o->kind;
    info[1] = frame->pts == AV_NOPTS_VALUE ? o->next_us : near_us(frame->pts, tb);
    if (o->kind == PION_FFMPEG_KIND_VIDEO) {
        if (frame->format != o->format) {
            return AVERROR_EXTERNAL;
        }
        if (!size_ok(frame->width, frame->height)) {
            return PION_FFMPEG_E_LIMIT;
        }
        AVRational rate = av_buffersink_get_frame_rate(o->sink);
        info[2] = *frame_ticks(frame) > 0 ? near_us(*frame_ticks(frame), tb) : 0;
        if (info[2] == 0 && rate.num > 0 && rate.den > 0) {
            info[2] = av_rescale(1000000, rate.den, rate.num);
        }
        info[3] = frame->width;
        info[4] = frame->height;
        size = (int64_t)frame->width * frame->height * pixel_of(f->deep);
    } else {
        int channels = frame->ch_layout.nb_channels;
        if (frame->format != o->format || channels <= 0 || frame->sample_rate <= 0 || frame->nb_samples <= 0) {
            return AVERROR_EXTERNAL;
        }
        info[2] = av_rescale(frame->nb_samples, 1000000, frame->sample_rate);
        info[5] = frame->sample_rate;
        info[6] = channels;
        info[7] = frame->nb_samples;
        size = (int64_t)frame->nb_samples * channels * bytes_of(f->is_float);
    }
    if (size > INT32_MAX) {
        return PION_FFMPEG_E_LIMIT;
    }
    late_t *l = late_new(size);
    if (l != NULL && o->in_yuv && (l->rgba = yuv_loops(frame)) == NULL) {
        late_free(l);
        l = NULL;
    }
    if (l == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    av_frame_move_ref(l->frame, frame);
    *out = (uint8_t *)l;
    o->next_us = clamp_us(info[1] + info[2]);
    return size;
}

// Several outputs
//
// FFmpeg runs the whole graph for one frame of one output, and what comes out of the others meanwhile it keeps
// without a limit. So everything is taken from it at once and waits here (`held_frame_t`), where it is counted:
// a caller that takes from one output only is stopped (`E_OUTPUT_FULL`), one that takes from any never has it
// wait. Some filters (`loudnorm`) take only a little each time a frame is asked for, and the rest piles up before
// them without a limit, so before an input is asked for, all outputs are, until they are `dry`. An output made of nothing the caller
// sends (`amovie`) has frames for ever: it only goes as far as the inputs are.

#define AHEAD_MOST 64 // frames of an output later than its inputs, for each thing sent: `loop` never runs dry

// Asks FFmpeg for one frame of `o`; with AV_BUFFERSINK_FLAG_NO_REQUEST only for one that is there. 1 = it waits in
// `o` (or was dropped), 0 = there is none, or an error.
static int fetch_output(filter_t *f, filter_output_t *o, int flags) {
    if (o->over) {
        return 0;
    }
    held_frame_t *held = calloc(1, sizeof(*held));
    AVFrame *frame = av_frame_alloc();
    int rc = held == NULL || frame == NULL ? AVERROR(ENOMEM) : av_buffersink_get_frame_flags(o->sink, frame, flags);
    if (rc >= 0) {
        o->at_us = frame->pts == AV_NOPTS_VALUE ? o->at_us : near_us(frame->pts, av_buffersink_get_time_base(o->sink));
    }
    if (rc < 0 || o->closed || is_fontless(f)) { // the last: this picture may be the one without its text
        av_frame_free(&frame);
        free(held);
        o->over |= rc == AVERROR_EOF;
        return rc >= 0 ? 1 : rc == AVERROR_EOF || rc == AVERROR(EAGAIN) ? 0 : rc;
    }
    held->frame = frame;
    held->size = (int64_t)sizeof(*held) + (int64_t)sizeof(*frame);
    for (int i = 0; i < AV_NUM_DATA_POINTERS && frame->buf[i] != NULL; i++) {
        held->size += (int64_t)frame->buf[i]->size;
    }
    *(o->last == NULL ? &o->first : &o->last->next) = held;
    o->last = held;
    f->held += held->size;
    return 1;
}

// Whether the output wants no more: its end, or the caller's.
static int is_done(const filter_output_t *o) { return o->over || o->closed; }

// Ends the inputs that no output needs any more, since all they lead to is done. FFmpeg is told as well: a filter
// on such a way may wait for this input, and meanwhile collect what comes from another.
static void end_inputs(filter_t *f) {
    uint64_t needed = 0, known = 0;
    int done = 1;
    for (int i = 0; i < f->n_out; i++) {
        known |= f->out[i].feeds;
        needed |= is_done(&f->out[i]) ? 0 : f->out[i].feeds;
        done &= is_done(&f->out[i]);
    }
    for (int i = 0; i < f->n; i++) {
        filter_input_t *in = &f->in[i];
        if (!in->over && (done || ((known & ~needed) >> i & 1) != 0)) {
            in->over = 1;
            av_buffersrc_close(in->src, input_next(in), 0); // what it answers is of no use: nobody looks there
            refresh(f);
        }
    }
}

// How far the inputs in `feeds` have come that did not end; INT64_MAX = all did.
static int64_t inputs_at(const filter_t *f, uint64_t feeds) {
    int64_t at = INT64_MAX;
    for (int i = 0; i < f->n; i++) {
        if (!f->in[i].over && (feeds >> i & 1) != 0) {
            at = FFMIN(at, near_us(input_next(&f->in[i]), f->in[i].tick));
        }
    }
    return at;
}

// Runs the graph for one frame of `o`, and takes all that came out of any. Marks `o` where it gives nothing.
static int run_output(filter_t *f, filter_output_t *o) {
    int64_t before = o->at_us;
    int rc = HEAR(f->lost, fetch_output(f, o, 0));
    for (int i = 0; i < f->n_out; i++) {
        while (fetch_output(f, &f->out[i], AV_BUFFERSINK_FLAG_NO_REQUEST) > 0) {
        }
    }
    int64_t sent = inputs_at(f, o->feeds);
    if (rc == 0 && !o->over) {
        o->dry = 1;
        o->at_us = sent != INT64_MAX ? FFMAX(o->at_us, sent) : o->at_us;
    }
    sent = inputs_at(f, UINT64_MAX);
    o->ahead += rc > 0 && (o->at_us > sent || o->at_us <= before || o->feeds == 0);
    end_inputs(f);
    return FFMIN(rc, 0);
}

// The output that is behind all others of those that may have more, or NULL. Open outputs go first; closed ones
// that share a filter upstream with an open one still run afterwards so filters like `loudnorm` do not pile up.
static filter_output_t *next_output(filter_t *f) {
    int64_t sent = inputs_at(f, UINT64_MAX);
    uint64_t open = 0;
    for (int i = 0; i < f->n_out; i++) {
        open |= is_done(&f->out[i]) ? 0 : (uint64_t)1 << i;
    }
    filter_output_t *best = NULL;
    for (int i = 0; i < f->n_out; i++) {
        filter_output_t *o = &f->out[i];
        if (o->over || o->dry || o->ahead >= AHEAD_MOST || (o->feeds == 0 && o->at_us > sent)) {
            continue;
        }
        if (o->closed && (o->shares & open) == 0) {
            continue;
        }
        if (best == NULL || o->closed < best->closed || (o->closed == best->closed && o->at_us < best->at_us)) {
            best = o;
        }
    }
    return best;
}

// Starts a new turn once no input is left and every open output hit `AHEAD_MOST`.
static int reset_ahead(filter_t *f) {
    int any = 0;
    for (int i = 0; i < f->n_out; i++) {
        any |= !is_done(&f->out[i]) && f->out[i].ahead > 0;
        f->out[i].ahead = 0;
    }
    return any;
}

// An output in which a frame waits, or NULL.
static filter_output_t *first_held(filter_t *f) {
    for (int i = 0; i < f->n_out; i++) {
        if (f->out[i].first != NULL) {
            return &f->out[i];
        }
    }
    return NULL;
}

// Which input is needed: for `one`, or for the output that is furthest behind.
static int64_t need_input(const filter_t *f, const filter_output_t *one) {
    int best = one == NULL ? -1 : needed_input(f, one->feeds);
    int64_t at = 0;
    for (int i = 0; one == NULL && i < f->n_out; i++) {
        const filter_output_t *o = &f->out[i];
        int in = is_done(o) ? -1 : needed_input(f, o->feeds);
        if (in >= 0 && (best < 0 || o->at_us < at)) {
            best = in;
            at = o->at_us;
        }
    }
    return best >= 0 ? best : needed_input(f, UINT64_MAX);
}

// The next frame of `one`, or of any (NULL), as pion_ffmpeg_filter_next_of tells.
static int64_t find_next(filter_t *f, filter_output_t *one, uint8_t **out, int64_t *info) {
    for (;;) {
        filter_output_t *o = one == NULL ? first_held(f) : one;
        AVFrame *frame = o == NULL ? NULL : take_held(f, o);
        if (frame != NULL) {
            FFSWAP(AVDictionary *, f->notes, frame->metadata);
            info[PION_FFMPEG_FILTER_INFO_OUTPUT] = o - f->out;
            int64_t n = give_filtered(f, o, frame, out, info);
            av_frame_free(&frame);
            return n;
        }
        if (is_fontless(f)) { // before the end is told, which may have come along with the picture that lacks its text
            return no_font(f->lost);
        }
        if (one != NULL && is_done(one)) {
            info[PION_FFMPEG_FILTER_INFO_OUTPUT] = one - f->out;
            one->told = 1;
            return 0;
        }
        int done = 1;
        for (int i = 0; one == NULL && i < f->n_out; i++) {
            o = &f->out[i];
            if (o->over && !o->told && !o->closed) {
                o->told = 1;
                info[0] = -2;
                info[PION_FFMPEG_FILTER_INFO_OUTPUT] = i;
                return 0;
            }
            done &= is_done(o);
        }
        if (one == NULL && done) {
            return 0;
        }
        if (f->failed != 0) {
            return f->failed;
        }
        int full = f->held > PION_FFMPEG_FILTER_HELD_BYTES;
        if (one != NULL && !one->dry && full) {
            return PION_FFMPEG_E_OUTPUT_FULL;
        }
        o = one != NULL && !one->dry ? one : full ? NULL : next_output(f);
        if (o == NULL) {
            int64_t in = need_input(f, one);
            if (in >= 0) {
                info[0] = -1;
                info[1] = in;
                return 0;
            }
            if (!full && reset_ahead(f)) {
                continue;
            }
            return AVERROR_BUG;
        }
        int rc = run_output(f, o);
        f->failed = rc < 0 ? status_of(rc) : 0;
    }
}

// The next frame of a graph with one output that has no name, straight from FFmpeg.
static int64_t next_of_one(filter_t *f, uint8_t **out, int64_t *info) {
    int64_t n = HEAR(f->lost, av_buffersink_get_frame(f->out[0].sink, f->frame));
    if (is_fontless(f)) {
        av_frame_unref(f->frame);
        return no_font(f->lost);
    }
    if (n >= 0) {
        FFSWAP(AVDictionary *, f->notes, f->frame->metadata);
        n = give_filtered(f, &f->out[0], f->frame, out, info);
        av_frame_unref(f->frame);
    } else if (n == AVERROR_EOF) {
        n = 0;
        for (int i = 0; i < f->n; i++) {
            f->in[i].over = 1; // FFmpeg 5.1 does not say so when it is given more
        }
    } else if (n == AVERROR(EAGAIN)) {
        info[0] = -1;
        info[1] = needed_input(f, UINT64_MAX);
        n = info[1] < 0 ? AVERROR_BUG : 0;
    } else {
        n = status_of((int)n);
    }
    return n;
}

int64_t pion_ffmpeg_filter_next_late(int64_t h, int32_t index, uint8_t **out, int64_t *info) {
    if (out == NULL || info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    memset(info, 0, PION_FFMPEG_FILTER_INFO_CELLS * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    filter_t *f = s->obj;
    int64_t n = PION_FFMPEG_E_BAD_ARG;
    if (index >= -1 && index < f->n_out) {
        av_dict_free(&f->notes);
        f->queued |= index < 0;
        n = f->queued ? find_next(f, index < 0 ? NULL : &f->out[index], out, info) : next_of_one(f, out, info);
    }
    release(s);
    return n;
}

int64_t pion_ffmpeg_filter_next_of(int64_t h, int32_t index, uint8_t **out, int64_t *info) {
    int64_t n = pion_ffmpeg_filter_next_late(h, index, out, info);
    return n > 0 ? late_now(0, out, n) : n;
}

int32_t pion_ffmpeg_filter_close_output(int64_t h, int32_t index) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    filter_t *f = s->obj;
    int32_t st = index < 0 || index >= f->n_out ? PION_FFMPEG_E_BAD_ARG : 0;
    if (st == 0) {
        drop_waiting(f, &f->out[index]);
        f->out[index].closed = 1;
        f->queued = 1;
        if (!f->broken) {
            end_inputs(f);
        }
    }
    release(s);
    return st;
}

int64_t pion_ffmpeg_filter_next(int64_t h, uint8_t **out, int64_t *info) {
    int64_t all[PION_FFMPEG_FILTER_INFO_CELLS] = {0};
    int64_t n = pion_ffmpeg_filter_next_of(h, 0, out, info == NULL ? NULL : all);
    if (info != NULL) {
        memcpy(info, all, 8 * sizeof(*info));
    }
    return n;
}

// ---------------------------------------------------------------------------------------------
// Remuxer: copies packets, never decodes
// ---------------------------------------------------------------------------------------------
//
// Times: `rel` is the caller's (microseconds from the input's start, as the reader gives them). Every
// clip has one offset per stream, in ticks of the output stream, so rounding never moves two packets
// of a clip against each other.
//
// Video starts at a keyframe, without the packets after it that are shown before it (an open GOP's:
// they need the GOP that was cut off). At the end, packets shown past it are held back and written
// only when one shown before the end comes after them, since that one may refer to them. The clip then
// ends with the last of those, so that no picture is missing before it.

#include <libavutil/random_seed.h>

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#define COPY_MARGIN_US  1000000  // read from this far before a start: audio may lie before its video
#define COPY_WHOLE_US   200000   // and ask for the sound from this far before it, or a packet may be missing (`late_by`)
#define COPY_STEP_US    40000    // at most this lies between two decode times made up here
#define COPY_SLACK_US   10000000 // streams of a file lie at most this far apart (FFmpeg's own limit)
#define COPY_JOIN_US    50000    // audio may outlast the video by this much without moving the next clip
#define COPY_BRIEF_US   100000   // a picture that is on for no longer than this is given up where only that saves the next ones
#define COPY_LONG_US    (INT64_C(1) << 50) // 35 years: no output is longer
#define COPY_HELD_BYTES (INT64_C(64) << 20) // packets held back, all together
#define COPY_FAR_BYTES  (INT64_C(64) << 20) // so far behind all else sound is waited for that may be over
#define COPY_MAX_STREAMS 256
#define FLAC_INFO       34       // bytes of a FLAC STREAMINFO

typedef struct bsf_chain bsf_chain_t;
typedef struct bsf_rules bsf_rules_t;

// Sorted list of file positions visible in at least one edit of a MOV video stream,
// built lazily on the first discarded packet so long multi-edit films stay O(n log n) once.
typedef struct {
    int64_t *pos;
    int n;
    int built; // 0 = not yet built, 1 = ready, -1 = OOM fallback
} vis_pos_t;

// The keyframe with which a video of a clip begins, in input ticks. Two pieces of an edit list may each have one that is
// shown and decoded at the same time as the other's, so its place in the file belongs to it.
typedef struct {
    int64_t ts, dts, pos;
    int hidden; // by the edit list
    int is;     // 0: none was asked for, and it begins with the first one that will do
} opening_t;

// Where the packets of a video that come one after the other lie in the index of a MOV.
typedef struct {
    int at, next; // the packet that came last, -1 = none yet, and the next one that is shown
    int64_t due;  // but not before that, in ticks
} edit_t;
#define NO_EDIT ((edit_t){.at = -1, .next = -1})

// How far a video of a Matroska file came, in its ticks. The other streams do not say so there, as they do elsewhere: an
// encoder that waits for more pictures gives those that last for long to the file only long after their time, and the last ones
// at its very end.
typedef struct {
    int64_t came; // what came of it is over then, or it was before the clip begins
    int64_t over; // all of it is, as its writer noted; INT64_MAX = nobody did, INT64_MIN = no more of it is waited for
    int64_t pos;  // nor is any of it behind the packet that lies there, ...
    int64_t within; // ... or so many bytes behind the first packet with which all else is over
} lag_t;

// What a look at such a video found, and need not be read again: that it shows nothing in the clip, or that behind the packet
// that lies at `pos` none comes that is decoded before `until`. 0 = nothing.
typedef struct {
    int none;
    int64_t pos, until;
} rest_t;

// Second sample descriptions on mid-stream size changes: pion_ffmpeg_stsd.h, at the end.
typedef struct stsd_lane {
    int64_t w, h;       // currently active shown size; 0 = not seen yet
    uint64_t descs[64]; // hashes of distinct emitted AV_PKT_DATA_NEW_EXTRADATA records
    int n_descs;        // number of entries in `descs` (capped at 64)
    int active;         // 1 if H.264/HEVC into MP4/MOV
    int multi;          // 1 if any packet carried or emitted AV_PKT_DATA_NEW_EXTRADATA
    int frag;           // 1 if output is fragmented (moov written before packets; no second stsd)
} stsd_lane_t;

// One output stream, and where the current clip is in it.
typedef struct lane {
    int out;         // stream of the output
    int beside;      // of a track_t: it says nothing about how long the output is
    int source;      // stream of the first input
    int type_nth;    // the how manieth of its type there
    int in;          // stream of the current input
    int cover;       // an attached picture: one packet, `held.at[0]`, written first, or none (attach_cover)
    int64_t last_dts; // ticks of the output, UNKNOWN = none yet
    int64_t end;      // where its last packet ends, ticks of the output
    int64_t end_us;   // where its last packet ends, microseconds (kept exact for CFR video on coarse timebases)
    AVRational cfr_rate;   // constant frame rate tracked across whole clips, num <= 0 = none
    int64_t cfr_origin_us; // where the current CFR run started, microseconds
    int64_t cfr_frames;    // video frames seen in the current CFR run
    int cfr_ok;            // 1 while every packet fits cfr_rate without reordering or VFR drift
    int64_t off;      // clip: subtracted from its times, in ticks of the output
    int64_t key_pts;  // clip, video: the keyframe it started with, input ticks; UNKNOWN = not yet
    int64_t last_key; // clip, video: the latest one, input ticks
    int64_t reach;    // clip, video: when the last picture given so far is shown, rel
    int64_t edit_reach; // clip, video: like `reach`, reset on a MOV edit boundary
    int64_t clip_dts; // clip: the latest dts so far as the input has it, ticks of the output; UNKNOWN = none yet
    int64_t clip_max_pts; // clip, video: highest pts written so far, ticks of the output; UNKNOWN = none yet
    int64_t clip_max_dur; // clip, video: duration of clip_max_pts packet, ticks of the output
    int64_t last_step_us; // clip, video: latest positive packet duration or step, microseconds
    int started, done;
    int is_seen;      // clip, video: one of its pictures is shown in the clip
    int crossed, seen_vis, out_vis, in_new_edit, tail_lost; // clip, video: MOV edit state; `out_vis`: seen, and not before the output's 0
    int64_t tail_dts, perm_pts, clip_pos; // clip, video: latest dts in `tail`, earliest exposed perm-hidden pts, max input pos
    int64_t vis0_ts, in_dts, in_pos; // clip, video: MOV first visible index ts, latest raw input dts and max pos in `take`
    int64_t read_us;  // clip: when its last packet is decoded, rel (see `is_past`)
    vis_pos_t vis;     // clip, video: lazy visible-position table for MOV edit checks
    opening_t opening; // clip, video: of one that is `apart`, ...
    int64_t on, left;  // ... and the picture that the output shows at its 0 though it began before that, or a little later (see `part_t`)
    edit_t edit;       // clip, video
    lag_t lag;         // clip, video, ...
    rest_t rest;       // ... and what is known of it in one that is `apart`
    packets_t held;    // past the end, so far
    packets_t tail;    // trailing MOV AV_PKT_FLAG_DISCARD packets held until needed by a visible picture
    packets_t ends;    // what comes from one that was needed on, until it is known how the piece ends (`awaits_end`)
    packets_t undated; // no dts yet
    bsf_chain_t *bsf;  // what its packets go through at the very end, or NULL
    int turn;          // how they are, and have to be turned for the file (`sets_stay`)
    stsd_lane_t stsd;  // mid-stream size changes into MP4/MOV (`pion_ffmpeg_stsd.h`)
} lane_t;

typedef struct clip {
    char *url;     // NULL: `mem`
    uint8_t *mem;
    int64_t mem_len;
    input_t *input;   // what the caller says of it, or NULL
    int64_t asked_us; // rel, where the caller wants it to start
    int64_t start_us; // rel, where it really starts
    int64_t end_us;   // rel, UNKNOWN = the input's end
    int64_t seek_us;  // rel, where reading starts
    int64_t zero_us;  // rel time that lands on the clip's place in the output
    int64_t dur_us;   // estimate
    int64_t stop_us;  // rel, where its subtitles end when a clip follows; UNKNOWN = not known
    int64_t over_us;  // rel, where its picture and sound end, as `find_stop` read it; UNKNOWN = not yet
    int whole_start;  // from the first packet on
    int hide;         // shown from `zero_us` on, though it starts at the keyframe before
    opening_t key;    // the one to begin with (when skipping an earlier edit's dead tail)
    int hidden_start; // the one that `find_start` found has AV_PKT_FLAG_DISCARD
    int skip_video;   // cut falls wholly inside permanently-hidden leading pictures; keep sound only
    int apart;        // all that is said of the primary video: each other one has an `opening` of its own
    uint64_t later;   // of a Matroska file from its first packet on: these streams (`stream_bit`) begin behind the clip's end
} clip_t;

// A stream of another file that goes along with all the clips, up to where they end.
typedef struct track {
    lane_t lane;
    reader_t *in; // open from the start to the end
    uint8_t *mem;
    AVPacket *pkt; // the next one, in input ticks, when `ready`
    int ready, over;
    int64_t at_us; // where it lies in the output
    int64_t offset_us;
    int64_t wrote;
    int cut;        // it broke off, at `end_us`
    int64_t end_us; // of the last one
} track_t;

typedef struct remux {
    AVFormatContext *fmt;
    AVFormatContext *like; // the streams as the first input has them: muxers change their own
    pion_ffmpeg_slot_t *slot; // of the running call
    int ending;               // writing the trailer
    int index_first;
    char *path; // UTF-8, without protocol
    char *temp;
    int temp_made;
    int which;
    int64_t only[COPY_MAX_STREAMS];
    int n_only;
    lane_t *lanes; // the output's first streams
    int n_lanes;
    track_t *tracks; // the next ones
    int n_tracks;
    clip_t *clips;
    int n_clips;
    int header, header_open, over, complete;
    int keep_cut;     // an input that breaks off is copied as far as it goes
    int copy_unknown; // with COPY_ALL, also copy data/unknown streams the container accepts
    int was_cut;      // there was one
    int own;         // the caller says what the file says of itself, not the inputs
    bsf_rules_t *bsf;
    extras_t *extras; // what goes in behind the tracks
    int given;        // the caller gave its own
    input_t *input;  // for the next one that is added
    AVPacket *cover; // the caller's, until it is written
    AVPacket *pkt;

    reader_t *in; // the current input
    int clip;
    int primary;      // lane that decides where a clip starts
    int64_t base_us;  // where the current clip lies in the output
    int64_t wrote;    // packets of the current clip
    int64_t held_bytes; // in all lanes
    int unsure;       // how long a clip so far is, so that nobody knows where the next one starts
    int64_t total_us;
    int64_t shown_us;
    int64_t bytes;

    struct outlet *outlet; // the output goes there instead of a file; immutable while published
    int tuned;             // `options` was called
    int has_options;       // and there were some
    volatile uint64_t stopped; // the output ends with what is there
    int ended;             // nothing more is read
    int live;              // the one input is an address (pion_ffmpeg_live.h)
    int begun;             // it is known where that starts
    int passed;            // pictures of it went by before
    int32_t lost;          // why it gives no more: what came before can still be a whole file
    packets_t early;       // what came until then, and how much of it is taken
    int fed;
} remux_t;

// An address as the input: pion_ffmpeg_live.h, at the end.
static int live_next(remux_t *m, AVPacket *pkt);
static int32_t live_lost(remux_t *m);
#if !defined(__EMSCRIPTEN__)
static int32_t live_cut(remux_t *m);
#endif
static void live_close(remux_t *m);

// Bitstream filters: pion_ffmpeg_bsf.h, at the end.
static void bsf_free(bsf_chain_t **chain);
static void bsf_forget(bsf_rules_t **rules);
static int32_t bsf_for(const remux_t *m, const AVStream *from, bsf_chain_t **chain);
static enum AVCodecID bsf_codec(const bsf_chain_t *chain, const AVStream *from);
static int bsf_describe(const bsf_chain_t *chain, AVStream *to);
static int bsf_takes_sets(const bsf_chain_t *chain);
static int32_t bsf_check(const remux_t *m);
static int bsf_put(remux_t *m, lane_t *lane, AVPacket *pkt);
static int bsf_finish(remux_t *m);
static void extras_free(extras_t **extras);
static int32_t files_take(const AVOutputFormat *of, extras_t **extras, const AVStream *st, int source);
static int32_t files_from(remux_t *m, const reader_t *r, int first);
static int files_source(const extras_t *x, int index);
static int clocks_move(remux_t *m, const reader_t *r, int64_t at_us);

// Headers of HEVC on the way: pion_ffmpeg_sets.h, at the end.
static int sets_stay(const AVOutputFormat *of, AVStream *st, int taken);
static int sets_turn(const AVOutputFormat *of, AVStream *st, int *turn, AVPacket *pkt);
// Second sample descriptions on mid-stream size changes: pion_ffmpeg_stsd.h, behind it.
static void stsd_init(AVFormatContext *fmt, const AVStream *st, int has_outlet, stsd_lane_t *s);
static int stsd_packet(const AVOutputFormat *of, const AVStream *st, int turn, stsd_lane_t *s, AVPacket *pkt);
static void stsd_before_trailer(const AVOutputFormat *of, AVStream *st, const stsd_lane_t *s);
static int stsd_fix_file(const char *path);

#if defined(_WIN32)
static wchar_t *wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc((size_t)n * sizeof(*w)) : NULL;
    if (w != NULL) {
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n);
    }
    return w;
}
// Creates a file that was not there. 0 or an AVERROR.
static int file_create(const char *path) {
    wchar_t *w = wide(path);
    HANDLE f = w == NULL ? INVALID_HANDLE_VALUE : CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD e = w == NULL ? ERROR_INVALID_NAME : GetLastError();
    free(w);
    if (f != INVALID_HANDLE_VALUE) {
        CloseHandle(f);
        return 0;
    }
    return e == ERROR_FILE_EXISTS ? AVERROR(EEXIST)
           : e == ERROR_PATH_NOT_FOUND || e == ERROR_FILE_NOT_FOUND ? AVERROR(ENOENT)
           : e == ERROR_ACCESS_DENIED ? AVERROR(EACCES) : AVERROR(EIO);
}
static void file_remove(const char *path) {
    wchar_t *w = wide(path);
    if (w != NULL) {
        DeleteFileW(w);
    }
    free(w);
}
static int file_replace(const char *from, const char *to) {
    wchar_t *a = wide(from);
    wchar_t *b = wide(to);
    int ok = a != NULL && b != NULL && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
    DWORD e = ok ? 0 : GetLastError();
    free(a);
    free(b);
    return ok ? 0 : e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION ? AVERROR(EACCES) : AVERROR(EIO);
}
// Whether something other than a plain file is there, which a rename must not replace.
static int file_special(const char *path) {
    wchar_t *w = wide(path);
    DWORD a = w == NULL ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(w);
    free(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) != 0;
}
#else
static int file_create(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) {
        return AVERROR(errno);
    }
    close(fd);
    return 0;
}
static void file_remove(const char *path) { unlink(path); }
static int file_replace(const char *from, const char *to) { return rename(from, to) == 0 ? 0 : AVERROR(errno); }
static int file_special(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && !S_ISREG(st.st_mode);
}
#endif

// Opens the empty file that `file_create` made. FFmpeg would cut it to nothing once more, and Btrfs and ext4 take a file
// that was cut to nothing for one that is written anew: they send all of it to the disk as it is closed, which waits.
static int open_fresh(AVIOContext **pb, const char *url, const AVIOInterruptCB *asks) {
    AVDictionary *opts = NULL;
    int rc = av_dict_set(&opts, "truncate", "0", 0);
    rc = rc < 0 ? rc : avio_open2(pb, url, AVIO_FLAG_WRITE, asks, &opts);
    av_dict_free(&opts);
    return rc;
}

// Whether it is only there to be decoded.
static int is_hidden(const AVPacket *pkt) { return (pkt->flags & AV_PKT_FLAG_DISCARD) != 0; }

// When the first of those in `q` would be shown that are hidden.
static int64_t first_hidden(const packets_t *q) {
    int64_t at = INT64_MAX;
    for (int i = 0; i < q->n; i++) {
        at = is_hidden(q->at[i]) ? FFMIN(at, q->at[i]->pts) : at;
    }
    return at;
}

static int hold(remux_t *m, packets_t *q, AVPacket *pkt) {
    int64_t bytes = (int64_t)pkt->size + COPY_HELD_EACH;
    if (m->held_bytes + bytes > COPY_HELD_BYTES) {
        return PION_FFMPEG_E_LIMIT; // the file may be sound, its streams only lie far apart
    }
    int rc = put_last(q, pkt);
    if (rc >= 0) {
        q->bytes += bytes;
        m->held_bytes += bytes;
    }
    return rc;
}

static void drop_held(remux_t *m, packets_t *q) {
    for (int i = 0; i < q->n; i++) {
        av_packet_free(&q->at[i]);
    }
    q->n = 0;
    m->held_bytes -= q->bytes;
    q->bytes = 0;
}

// Closes the output and, unless it is complete, removes it.
static int close_output(remux_t *m) {
    if (m->outlet != NULL) {
        outlet_over(m->outlet, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_STATE); // so that nothing waits for room
        drop_unfinished_muxer(m->fmt, &m->header_open);
        return m->fmt != NULL && m->fmt->pb != NULL ? outlet_flush(m->fmt) : 0;
    }
    drop_unfinished_muxer(m->fmt, &m->header_open);
    int rc = m->fmt != NULL && m->fmt->pb != NULL ? avio_closep(&m->fmt->pb) : 0;
    if (m->temp_made && !m->complete) {
        file_remove(m->temp);
        m->temp_made = 0;
    }
    return rc;
}

static void close_source(reader_t **r) {
    reader_free(*r);
    *r = NULL;
}

static void close_input(remux_t *m) {
    live_close(m);
    close_source(&m->in);
}

static void track_free(track_t *t) {
    close_source(&t->in);
    bsf_free(&t->lane.bsf);
    free(t->mem);
    av_packet_free(&t->pkt);
}

static void remux_free(remux_t *m) {
    if (m == NULL) {
        return;
    }
    close_output(m);
    close_input(m);
    avformat_free_context(m->fmt);
    avformat_free_context(m->like);
    outlet_drop(m->outlet);
    drop_held(m, &m->early);
    free(m->early.at);
    for (int i = 0; i < m->n_lanes; i++) {
        drop_held(m, &m->lanes[i].held);
        drop_held(m, &m->lanes[i].tail);
        drop_held(m, &m->lanes[i].ends);
        drop_held(m, &m->lanes[i].undated);
        free(m->lanes[i].held.at);
        free(m->lanes[i].tail.at);
        free(m->lanes[i].ends.at);
        free(m->lanes[i].undated.at);
        free(m->lanes[i].vis.pos);
        bsf_free(&m->lanes[i].bsf);
    }
    for (int i = 0; i < m->n_clips; i++) {
        av_free(m->clips[i].url);
        free(m->clips[i].mem);
        input_drop(&m->clips[i].input);
    }
    for (int i = 0; i < m->n_tracks; i++) {
        track_free(&m->tracks[i]);
    }
    free(m->tracks);
    free(m->lanes);
    free(m->clips);
    bsf_forget(&m->bsf);
    extras_free(&m->extras);
    input_drop(&m->input);
    av_free(m->path);
    av_free(m->temp);
    av_packet_free(&m->cover);
    av_packet_free(&m->pkt);
    free(m);
}

static int is_far(int64_t v) { return v <= -FAR_US || v >= FAR_US; }

// An input that decodes nothing.
static int32_t start_source(reader_t *r, const char *url) {
    static const int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0, 0, 0, 0, 0, 0, 1};
    int32_t st = reader_start(r, url, cfg);
    if (st == 0 && (is_far(r->start_us) || (r->fmt->duration != AV_NOPTS_VALUE && is_far(r->fmt->duration)))) {
        st = AVERROR_INVALIDDATA;
    }
#if !defined(__EMSCRIPTEN__)
    r->mov_rewind = st == 0 && is_container(r, "mov") ? -1 : 0;
#endif
    return st;
}

// `mem` stays the caller's, who frees it after the reader. `input`: what the caller says of it, or NULL.
static int32_t open_source_as(const char *url, const uint8_t *mem, int64_t mem_len, input_t *input, int by_command, reader_t **out) {
    reader_t *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    r->mem = mem;
    r->mem_len = mem_len;
    r->by_command = by_command;
#if !defined(__EMSCRIPTEN__)
    r->input = input_keep(input);
#else
    (void)input;
#endif
    int32_t st = start_source(r, url);
    if (st != 0) {
        reader_free(r);
        return st;
    }
    *out = r;
    return 0;
}

static int32_t open_source(const char *url, const uint8_t *mem, int64_t mem_len, input_t *input, reader_t **out) {
    return open_source_as(url, mem, mem_len, input, 0, out);
}

// The demuxer reports a failed read as the end of the file.
static int failed_read(const reader_t *r, int rc) {
    const AVIOContext *pb = r->fmt->pb;
    return rc == AVERROR_EOF && pb != NULL && pb->error < 0 && pb->error != AVERROR_EOF ? pb->error : rc;
}

static int next_packet(reader_t *r, AVPacket *pkt) { return failed_read(r, read_any(r, pkt)); }

// Has the demuxer pass over all but `stream`: an MP4 is then read only where that one lies.
// AVI keeps its other streams when reading subtitles so `avidec.c` keeps advancing interleaved `GAB2` text.
static void read_only(reader_t *r, int stream) {
    const int keep = is_avi(r) && stream >= 0 && (unsigned)stream < r->fmt->nb_streams &&
                     r->fmt->streams[stream]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        r->fmt->streams[i]->discard = (int)i == stream || keep ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    }
}

// The same without a packet that is cut short: for whoever copies or decodes them, see pion_ffmpeg_cut.h.
static int next_whole(reader_t *r, AVPacket *pkt) { return failed_read(r, read_whole(r, pkt)); }

// Whether a time of `st` is beyond what this can calculate with.
static int is_far_ts(int64_t ts, const AVStream *st) {
    return ts != AV_NOPTS_VALUE && (is_far(ts) || is_far(near_us(ts, st->time_base)));
}

static int64_t rel_us(const reader_t *r, const AVStream *st, int64_t ts) { return near_us(ts, st->time_base) - r->start_us; }

static int64_t ticks_at(const reader_t *r, const AVStream *st, int64_t us) {
    return av_rescale_q(clamp_us(av_sat_add64(us, r->start_us)), US, st->time_base);
}

static int64_t shown_at(const AVPacket *p) { return p->pts != AV_NOPTS_VALUE ? p->pts : p->dts; }

// Matroska does not say when a picture is decoded. Of the first one behind a jump FFmpeg takes the time jumped to for that, where at
// most one picture is out of order (MPEG-4, MPEG-2): that may lie seconds before the picture, or behind the next one.
static void forget_guess(const reader_t *r, const AVStream *st, AVPacket *pkt) {
    if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && st->codecpar->video_delay == 1 && pkt->pts != AV_NOPTS_VALUE &&
        pkt->dts != AV_NOPTS_VALUE && is_container(r, "matroska")) {
        const int64_t off = av_sat_sub64(av_sat_sub64(pkt->pts, pkt->dts), pkt->duration);
        pkt->dts = off < -1 || off > 1 ? AV_NOPTS_VALUE : pkt->dts;
    }
}

// How many samples of `*rate` a packet of sound decodes to; 0 = cannot be told. FFmpeg's function knows the
// length of one frame of the first codecs, or the usual one, while MP4 and MOV put several into a packet; of
// the last it knows none. Of ALAC and Vorbis this is the most a packet can hold.
static int packet_samples(const AVCodecParameters *par, const AVPacket *pkt, int *rate) {
    static const uint8_t amr_nb[16] = {13, 14, 16, 18, 20, 21, 27, 32, 6, 1, 1, 1, 1, 1, 1, 1};
    static const uint8_t amr_wb[16] = {18, 24, 33, 37, 41, 47, 51, 59, 61, 6, 1, 1, 1, 1, 1, 1};
    const uint8_t *p = pkt->data;
    int size = p != NULL ? pkt->size : 0;
    int channels = par->ch_layout.nb_channels;
    *rate = par->sample_rate;
    switch (par->codec_id) {
    case AV_CODEC_ID_OPUS: { // RFC 6716, 3.1: the first byte says how long a frame is and how many there are
        *rate = 48000;
        int frames = size == 0 ? 0 : (p[0] & 3) == 0 ? 1 : (p[0] & 3) < 3 ? 2 : size > 1 ? p[1] & 63 : 0;
        int mode = size == 0 ? 0 : p[0] >> 3;
        int step = mode & 3;
        int frame = mode >= 16 ? 120 << step : mode >= 12 ? 480 << (step & 1) : step == 3 ? 2880 : 480 << step;
        return frames * frame > 5760 ? 5760 : frames * frame; // 120 ms at most
    }
    case AV_CODEC_ID_AMR_NB:
    case AV_CODEC_ID_AMR_WB: {
        int wide = par->codec_id == AV_CODEC_ID_AMR_WB;
        int64_t samples = 0;
        for (int at = 0; at < size; at += (wide ? amr_wb : amr_nb)[(p[at] >> 3) & 15]) {
            samples += wide ? 320 : 160;
        }
        return samples > INT_MAX ? 0 : (int)samples;
    }
    case AV_CODEC_ID_ADPCM_IMA_QT:
        return channels > 0 && channels < 1024 && size < INT_MAX / 2 ? size / (34 * channels) * 64 : 0;
    case AV_CODEC_ID_QCELP:
    case AV_CODEC_ID_EVRC:
        return 0;
    case AV_CODEC_ID_FLAC: { // RFC 9639, 9.1: a code, or the number itself behind the frame's own (1 to 7 bytes)
        // A frame of silence may take as little as 10 bytes.
        if (size < 10 || p[0] != 0xFF || (p[1] & 0xFE) != 0xF8) {
            return 0;
        }
        int code = p[2] >> 4;
        int at = 5;
        for (int lead = p[4]; lead >= 0xC0 && (lead & 0x40) != 0; lead = (lead << 1) & 0xFF) {
            at++;
        }
        if (at + 2 > size) {
            return 0;
        }
        return code == 0 ? 0 : code == 1 ? 192 : code < 6 ? 576 << (code - 2) : code == 6 ? p[at] + 1
             : code == 7 ? (p[at] << 8 | p[at + 1]) + 1 : 256 << (code - 8);
    }
    case AV_CODEC_ID_DTS: { // ETSI TS 102 114, 5.3.1: blocks of 32 samples; only with a core, stored as most do
        static const int rates[16] = {0, 8000, 16000, 32000, 0, 0, 11025, 22050, 44100, 0, 0, 12000, 24000, 48000, 96000, 192000};
        if (size < 9 || p[0] != 0x7F || p[1] != 0xFE || p[2] != 0x80 || p[3] != 0x01) {
            return 0;
        }
        *rate = rates[(p[8] >> 2) & 15];
        return (((p[4] & 1) << 6 | p[5] >> 2) + 1) * 32;
    }
    case AV_CODEC_ID_ALAC: { // the length of all packets but the last
        const uint8_t *e = par->extradata;
        return par->extradata_size < 36 || e[12] != 0 || e[13] != 0 ? 0 : e[14] << 8 | e[15];
    }
    case AV_CODEC_ID_VORBIS: // the longer of the two block sizes in the first header; half of it is new
        for (int i = 0; i + 30 <= par->extradata_size && i < 1024; i++) {
            if (memcmp(par->extradata + i, "\x01vorbis", 7) == 0) {
                int log2 = par->extradata[i + 28] >> 4;
                return log2 < 6 || log2 > 13 ? 0 : 1 << (log2 - 1);
            }
        }
        return 0;
    default:
        return av_get_audio_frame_duration2((AVCodecParameters *)(uintptr_t)par, pkt->size);
    }
}

// A duration that is none counts as unknown: a picture then lasts as long as most do, and what a packet
// of sound decodes to says its own. So it does when the duration is far beyond that: MP4 counts a gap in the
// sound as part of the packet before it. Twice as long is not: HE-AAC may state half its sample rate.
// Before 8.0 FFmpeg does not read how long the pictures of an MP4 last where there are B-pictures. With ticks longer than a thousandth
// of a second, as QuickTime has 600 in one, it says one tick for each.
static void fix_duration(const AVStream *st, AVPacket *pkt) {
    const AVCodecParameters *par = st->codecpar;
    const int guessed = LIBAVFORMAT_VERSION_MAJOR < 62 && par->video_delay > 0 && st->time_base.num > 0 && st->time_base.den > 0 &&
                        st->time_base.num * INT64_C(1000) > st->time_base.den;
    pkt->duration = pkt->duration > 0 ? pkt->duration : 0;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO && pkt->duration <= guessed && st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) {
        pkt->duration = FFMAX(av_rescale_q(1, av_inv_q(st->avg_frame_rate), st->time_base), pkt->duration); // else the last has none
    } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
        int rate = 0;
        int samples = packet_samples(par, pkt, &rate);
        if (samples > 0 && rate > 0) {
            int64_t own = av_rescale_q(samples, (AVRational){1, rate}, st->time_base);
            if (pkt->duration == 0) {
                int at_most = par->codec_id == AV_CODEC_ID_ALAC || par->codec_id == AV_CODEC_ID_VORBIS;
                pkt->duration = at_most ? 0 : own;
            } else if ((pkt->duration - 1) / 2 > own) { // a tick is rounding
                pkt->duration = own > 0 ? own : 1;
            }
        }
    }
}

// How many bytes of length are before each unit of H.264 or HEVC, 0 = there are start codes (Annex B). FFmpeg's own way
// to tell: `avcC` starts with 1, and `hvcC` with 0 in old Matroska files.
static int unit_prefix(const AVCodecParameters *par) {
    const uint8_t *p = par->extradata;
    int hevc = par->codec_id == AV_CODEC_ID_HEVC, size_at = hevc ? 21 : 4;
    if (par->extradata_size <= size_at || !(hevc ? p[0] != 0 || p[1] != 0 || p[2] > 1 : p[0] == 1)) {
        return 0;
    }
    return (p[size_at] & 3) + 1;
}

// Where the next start code of H.264 or HEVC begins (00 00 01), `end` = there is none. Few bytes are 1, and `memchr` passes the
// others much faster than a loop does.
static const uint8_t *start_code(const uint8_t *p, const uint8_t *end) {
    while (end - p > 2) {
        const uint8_t *one = memchr(p + 2, 1, (size_t)(end - p - 2));
        if (one == NULL) {
            break;
        }
        if (one[-1] == 0 && one[-2] == 0) {
            return one - 2;
        }
        p = one - 1;
    }
    return end;
}

// The next NAL unit of H.264 or HEVC behind `*p`, with so many bytes of length before each (`unit_prefix`); NULL = there is none. Then
// `*p` is behind it as well, or right behind its start code, as the next one alone says where it ends.
static const uint8_t *next_unit(int len_size, const uint8_t **p, const uint8_t *end) {
    const uint8_t *at = *p;
    int64_t len = 0;
    if (len_size > 0) {
        if (end - at <= len_size) {
            return NULL;
        }
        for (int i = 0; i < len_size; i++) {
            len = len << 8 | *at++;
        }
    } else {
        at = start_code(at, end);
        if (end - at <= 3) { // also one with nothing behind it
            return NULL;
        }
        at += 3;
    }
    *p = len > end - at ? end : at + len;
    return at;
}

// The NAL unit type of the first slice in a packet of H.264 or HEVC, -1 = there is none.
static int slice_type(const AVCodecParameters *par, const AVPacket *pkt) {
    const int hevc = par->codec_id == AV_CODEC_ID_HEVC, len_size = unit_prefix(par);
    const uint8_t *p = pkt->data, *end = p + pkt->size;
    for (const uint8_t *unit; (unit = next_unit(len_size, &p, end)) != NULL;) {
        int type = hevc ? (*unit >> 1) & 63 : *unit & 31;
        if (hevc ? type < 32 : type >= 1 && type <= 5) {
            return type;
        }
    }
    return -1;
}

// How many pictures of H.264 begin in a packet: both fields of one count.
static int h264_pictures(const AVCodecParameters *par, const AVPacket *pkt) {
    const int len_size = unit_prefix(par);
    const uint8_t *p = pkt->data, *end = p + pkt->size;
    int n = 0;
    for (const uint8_t *unit; (unit = next_unit(len_size, &p, end)) != NULL;) {
        int type = *unit & 31;
        n += (type == 1 || type == 5) && end - unit > 1 && (unit[1] & 128) != 0; // `first_mb_in_slice` is 0
    }
    return n;
}

// Whether the decoder forgets every earlier picture at this keyframe, so that it can follow another
// clip. H.264 and HEVC mark pictures as keyframes that do not (recovery points, CRA): decoding may start
// there, but behind other pictures those are taken for references and shown in the wrong order.
static int is_clean_break(const AVCodecParameters *par, const AVPacket *pkt) {
    if (par->codec_id == AV_CODEC_ID_HEVC) {
        int type = slice_type(par, pkt);
        return type >= 16 && type <= 20;
    }
    return par->codec_id != AV_CODEC_ID_H264 || slice_type(par, pkt) == 5;
}

// Goes to where `stream` can be read from `to_us` (rel) on, or from its beginning, and with it the sound that is heard from
// `heard_us` on (UNKNOWN: nobody asks for any).
static int go_near(reader_t *r, int stream, int64_t to_us, int64_t heard_us) {
    int video = r->fmt->streams[stream]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    r->video.index = video ? stream : -1; // for go_to; no decoder is open
    r->far_back = is_container(r, "matroska"); // where a slow video may lie a minute behind the sound of its time
    int64_t heard = heard_us == PION_FFMPEG_UNKNOWN ? heard_us : (heard_us > 0 ? heard_us : 0) + r->start_us;
    int rc = go_to(r, (to_us > 0 ? to_us : 0) + r->start_us, heard);
    r->far_back = 0;
    r->video.index = -1;
    return rc;
}

// The same where other videos are copied along with `stream`. FFmpeg goes to an MP4 by one stream, and sends each other one
// to the time of the packet that it found there. That is too late for them where the one begins later than `to_us`, as it may
// if a later edit has its hidden beginning before all that is shown: then each is read from its first packet on. In a Matroska
// file it passes over what the others have before the first keyframe of that one.
static int go_along(reader_t *r, int stream, int64_t to_us, int64_t heard_us) {
    int index = is_container(r, "mov") || is_container(r, "matroska") ? av_find_default_stream_index(r->fmt) : -1;
    AVStream *base = index < 0 ? NULL : r->fmt->streams[index];
    const AVIndexEntry *first = base == NULL ? NULL : avformat_index_get_entry(base, 0);
    if (first != NULL && rel_us(r, base, first->timestamp) > to_us) {
        before_seek(r);
        int rc = to_beginning(r, base);
        if (rc >= 0) {
            return rc;
        }
    }
    return go_near(r, stream, to_us, heard_us);
}

// Finds the last keyframe of `stream` shown by `at_us` (rel), or the first one after it. For audio, the
// packet that is heard then. With `any` the picture shown then, keyframe or not. 1, 2 = a picture that the
// edit list of a MOV hides, 0 = there is none, or an error. `*clean`: see is_clean_break.
static int find_start(reader_t *r, AVPacket *pkt, int stream, int64_t at_us, int any, int64_t *found, int *clean) {
    AVStream *st = r->fmt->streams[stream];
    int video = st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    int got = 0;
    if (video) {
        r->avi_from_key = 1;
    }
    st->discard = AVDISCARD_DEFAULT;
    int rc = video ? go_near(r, stream, at_us, PION_FFMPEG_UNKNOWN) : go_near(r, stream, at_us - COPY_MARGIN_US, at_us - COPY_WHOLE_US);
    if (rc < 0) {
        return rc;
    }
    while ((rc = next_whole(r, pkt)) >= 0) {
        int64_t ts = shown_at(pkt);
        int64_t t = ts == AV_NOPTS_VALUE ? 0 : rel_us(r, st, ts);
        // A picture without a dts says nothing about those that follow: B-frames before it may.
        int past = pkt->dts != AV_NOPTS_VALUE ? rel_us(r, st, pkt->dts) > at_us : t > at_us + COPY_SLACK_US;
        fix_duration(st, pkt);
        int64_t end = t + (video ? 0 : near_us(pkt->duration, st->time_base));
        int usable = pkt->stream_index == stream && ts != AV_NOPTS_VALUE && (any || (pkt->flags & AV_PKT_FLAG_KEY) != 0);
        int ours = pkt->stream_index == stream;
        int hidden = video && (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
        int breaks = usable && video ? is_clean_break(st->codecpar, pkt) : 1;
        av_packet_unref(pkt);
        if (!ours) {
            continue;
        }
        int better = !got || (t <= at_us && (t > *found || *found > at_us));
        if (usable && (video ? better : end > at_us || t >= at_us)) {
            *found = t;
            *clean = breaks;
            got = hidden ? 2 : 1;
        }
        if (got && (!video || past)) {
            return got;
        }
    }
    return rc == AVERROR_EOF ? got : rc;
}

// In an MP4 a negative composition offset can put a picture before its decode time. At an edit
// neither a hidden reference nor the B-pictures shown before it rule out an earlier keyframe in
// the next piece. Pass NULL when looking only for a picture in the current piece.
static int64_t key_bound(const AVPacket *pkt, int64_t *discarded) {
    int64_t t = shown_at(pkt);
    if (discarded != NULL) {
        if (pkt->flags & AV_PKT_FLAG_DISCARD) {
            *discarded = t;
            return AV_NOPTS_VALUE;
        }
        if (!(pkt->flags & AV_PKT_FLAG_KEY) && t < *discarded) {
            return AV_NOPTS_VALUE;
        }
        *discarded = AV_NOPTS_VALUE;
    }
    return pkt->dts == AV_NOPTS_VALUE ? t : FFMIN(t, pkt->dts);
}

// Finds the keyframe needed to decode the picture at `at_us` (rel), or the first picture if
// none is shown yet. Returns 1, 0 if there is none, or an error.
static int find_keyframe_before(reader_t *r, AVPacket *pkt, int stream, int64_t at_us, int64_t *found) {
    AVStream *st = r->fmt->streams[stream];
    int got = 0;
    int64_t discarded = AV_NOPTS_VALUE, on = INT64_MIN, next = INT64_MAX;
    int64_t last = AV_NOPTS_VALUE, previous = AV_NOPTS_VALUE;
    st->discard = AVDISCARD_DEFAULT;
    int rc = go_near(r, stream, at_us, PION_FFMPEG_UNKNOWN);
    if (rc < 0) {
        return rc;
    }
    while ((rc = next_whole(r, pkt)) >= 0) {
        int64_t ts = shown_at(pkt);
        if (pkt->stream_index != stream || ts == AV_NOPTS_VALUE) {
            av_packet_unref(pkt);
            continue;
        }
        int64_t t = rel_us(r, st, ts);
        int is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        int64_t bound = key_bound(pkt, &discarded);
        int64_t slack = pkt->dts == AV_NOPTS_VALUE ? COPY_SLACK_US : 0;
        int hidden = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
        if (is_key) {
            previous = last;
            last = t;
        }
        av_packet_unref(pkt);
        if (!hidden && last != AV_NOPTS_VALUE) {
            // A leading B-picture of an open GOP still needs the keyframe before this one.
            // Where two edits overlap, prefer the new key once the earlier edit is over.
            int64_t start = t < last && previous != AV_NOPTS_VALUE ? previous : last;
            int nearer = is_key && next == INT64_MAX && got && t > *found;
            if (t <= at_us ? t >= on || nearer : on == INT64_MIN && t < next) {
                *found = start;
                got = 1;
                if (t <= at_us) {
                    on = t;
                }
            }
            if (t > at_us && t < next) {
                next = t;
            }
        }
        // Before the first picture a B-picture read later may be shown first.
        int64_t until = got && on == INT64_MIN ? next : at_us;
        if (got && bound != AV_NOPTS_VALUE && rel_us(r, st, bound) > until + slack) {
            return 1;
        }
    }
    return rc == AVERROR_EOF ? got : rc;
}

int64_t pion_ffmpeg_keyframes(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                              int64_t from_us, int64_t to_us, int32_t before, int64_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    if ((path == NULL ? data == NULL || data_len <= 0 : !is_text(path, path_len) || path_len == 0) || from_us < 0 ||
        from_us > FAR_US / 2 || (to_us != PION_FFMPEG_UNKNOWN && to_us <= from_us)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int32_t st = begin();
    if (st != 0) {
        return st;
    }
    char *url = path == NULL ? NULL : file_url(path);
    AVPacket *pkt = av_packet_alloc();
    reader_t *r = NULL;
    int64_t *list = NULL;
    int64_t n = 0, cap = 0;
    // The bytes are only read, and not after this call.
    st = pkt == NULL || (path != NULL && url == NULL)
                     ? PION_FFMPEG_E_NOMEM
                     : open_source(url, (uint8_t *)(uintptr_t)data, data_len, NULL, &r);
    av_free(url);
    int stream = st == 0 ? av_find_best_stream(r->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0) : 0;
    if (st == 0 && (stream < 0 || is_cover(r->fmt->streams[stream]))) {
        st = PION_FFMPEG_E_NO_STREAM;
    }
    int rc = 0;
    if (st == 0 && before != 0) {
        int64_t key = 0;
        rc = find_keyframe_before(r, pkt, stream, from_us, &key);
        if (rc > 0) {
            list = malloc(sizeof(*list));
            if (list == NULL) {
                rc = AVERROR(ENOMEM);
            } else {
                list[n++] = key;
            }
        }
    } else if (st == 0) {
        AVStream *s = r->fmt->streams[stream];
        int64_t discarded = AV_NOPTS_VALUE;
        int unordered = 0;
        // A repeated sample in the MOV index can put the seek in the preroll of a later edit.
        // Leave the same margin as a cut. Read all pictures to get their times right.
        int repeated = is_container(r, "mov") && avformat_index_get_entries_count(s) > s->nb_frames;
        s->discard = AVDISCARD_DEFAULT;
        rc = go_near(r, stream, repeated ? from_us - COPY_MARGIN_US : from_us, PION_FFMPEG_UNKNOWN);
        while (rc >= 0 && (rc = next_packet(r, pkt)) >= 0) {
            if (pkt->stream_index != stream) {
                av_packet_unref(pkt);
                continue;
            }
            int64_t ts = shown_at(pkt), bound = key_bound(pkt, &discarded);
            int dated = pkt->dts != AV_NOPTS_VALUE;
            int is_key = (pkt->flags & (AV_PKT_FLAG_KEY | AV_PKT_FLAG_DISCARD)) == AV_PKT_FLAG_KEY;
            av_packet_unref(pkt);
            if (to_us != PION_FFMPEG_UNKNOWN && dated && bound != AV_NOPTS_VALUE && rel_us(r, s, bound) >= to_us) {
                break;
            }
            int64_t t = ts == AV_NOPTS_VALUE ? -1 : rel_us(r, s, ts);
            if (!is_key || t < from_us || (to_us != PION_FFMPEG_UNKNOWN && t >= to_us) || (n > 0 && t == list[n - 1])) {
                continue;
            }
            if (n == cap) {
                cap = cap == 0 ? 64 : cap * 2;
                int64_t *more = realloc(list, (size_t)cap * sizeof(*list));
                if (more == NULL) {
                    rc = AVERROR(ENOMEM);
                    break;
                }
                list = more;
            }
            unordered |= n > 0 && t < list[n - 1];
            list[n++] = t;
        }
        // Edits can put a later keyframe before the one that ends the preceding range.
        if (unordered) {
            qsort(list, (size_t)n, sizeof(*list), cmp_i64);
            int64_t count = 1;
            for (int64_t i = 1; i < n; i++) {
                if (list[i] != list[count - 1]) {
                    list[count++] = list[i];
                }
            }
            n = count;
        }
        rc = rc == AVERROR_EOF ? 0 : rc;
    }
    close_source(&r);
    av_packet_free(&pkt);
    if (st != 0 || rc < 0) {
        free(list);
        return st != 0 ? st : status_of(rc);
    }
    *out = list;
    return n;
}

// The decoder of a stream whose cues are text, else a status.
static int32_t open_cue_decoder(const reader_t *r, const AVStream *st, AVCodecContext **out) {
    const AVCodec *codec = input_decoder_for(r, st);
    const AVCodecDescriptor *d = avcodec_descriptor_get(codec != NULL ? codec->id : st->codecpar->codec_id);
    // The last two time their text themselves, or need a library.
    if (d == NULL || (d->props & AV_CODEC_PROP_TEXT_SUB) == 0 || d->id == AV_CODEC_ID_EIA_608 ||
        d->id == AV_CODEC_ID_DVB_TELETEXT) {
        return PION_FFMPEG_E_NO_TEXT;
    }
    if (codec == NULL) {
        return no_decoder(d->id);
    }
    *out = avcodec_alloc_context3(codec);
    int rc = *out == NULL ? AVERROR(ENOMEM) : avcodec_parameters_to_context(*out, st->codecpar);
    if (rc >= 0) {
        (*out)->pkt_timebase = st->time_base;
        rc = avcodec_open2(*out, codec, NULL);
    }
    return rc < 0 ? input_decode_err(r, st, codec, status_of(rc)) : 0;
}

static int32_t choose_cues(const reader_t *r, int32_t stream, int *found, AVCodecContext **out) {
    const AVFormatContext *in = r->fmt;
    int32_t st = PION_FFMPEG_E_NO_STREAM;
    for (int need = AV_DISPOSITION_DEFAULT;; need = 0) {
        for (int i = 0; i < (int)in->nb_streams; i++) {
            const AVStream *s = in->streams[i];
            if (s->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE || (stream < 0 ? (s->disposition & need) != need : i != stream)) {
                continue;
            }
            avcodec_free_context(out);
            st = open_cue_decoder(r, s, out);
            *found = i;
            if (st == 0 || stream >= 0) {
                return st;
            }
        }
        if (need == 0) {
            return st;
        }
    }
}

// The lines of a decoded cue, one text in FFmpeg's own form.
static void cue_text(const AVSubtitle *sub, enum AVCodecID id, AVBPrint *line) {
    for (unsigned i = 0; i < sub->num_rects; i++) {
        const char *text = sub->rects[i]->ass;
        for (int field = 0; text != NULL && field < 8; field++) { // the event's other fields
            text = strchr(text, ',');
            text = text == NULL ? NULL : text + 1;
        }
        if (text != NULL) {
            av_bprintf(line, line->len == 0 ? "" : "\\N");
            if (id == AV_CODEC_ID_ASS || id == AV_CODEC_ID_SSA) {
                script_text(line, text);
            } else {
                decoded_text(line, text, id == AV_CODEC_ID_WEBVTT);
            }
        }
    }
}

// Adds what a decoded cue says to `texts`: 1, or 0 when it shows no text.
static int add_cue(const AVSubtitle *sub, enum AVCodecID id, AVBPrint *texts) {
    AVBPrint line, plain;
    av_bprint_init(&line, 0, INT32_MAX);
    av_bprint_init(&plain, 0, INT32_MAX);
    cue_text(sub, id, &line);
    put_plain(&plain, line.str);
    int shows = plain.str[strspn(plain.str, " \n\t")] != 0;
    if (shows) {
        put_text(texts, plain.str);
        put_text(texts, has_codes(line.str) ? line.str : "");
    }
    int complete = av_bprint_is_complete(&line) && av_bprint_is_complete(&plain);
    av_bprint_finalize(&line, NULL);
    av_bprint_finalize(&plain, NULL);
    return complete ? shows : AVERROR(ENOMEM);
}

// Gives the cues their final times: one of which the file did not say how long it is shown (its end is UNKNOWN) stays
// until one that starts after it. What was over before the file starts is left out, with its two strings in `texts`,
// and so is what lies beyond FAR_US. Answers how many are left.
static int64_t settle_cues(int64_t *times, int64_t n, char *texts, unsigned *len) {
    int64_t after = PION_FFMPEG_UNKNOWN, kept = 0;
    for (int64_t i = n - 1; i >= 0; i--) {
        int64_t start = times[2 * i];
        if (i + 1 < n && times[2 * i + 2] > start) {
            after = times[2 * i + 2];
        } else if (after <= start) {
            after = PION_FFMPEG_UNKNOWN;
        }
        if (times[2 * i + 1] == PION_FFMPEG_UNKNOWN) {
            times[2 * i + 1] = after != PION_FFMPEG_UNKNOWN ? after : clamp_us(start + CUE_OPEN_US);
        }
    }
    char *to = texts;
    const char *from = texts;
    for (int64_t i = 0; i < n; i++) {
        size_t size = strlen(from) + 1;
        size += strlen(from + size) + 1;
        int64_t start = FFMAX(times[2 * i], 0), end = times[2 * i + 1];
        if (end > start) {
            times[2 * kept] = start;
            times[2 * kept++ + 1] = end;
            memmove(to, from, size);
            to += size;
        }
        from += size;
    }
    *len = (unsigned)(to - texts);
    return kept;
}

// The times of settled cues and behind them their texts, as the caller gets them; NULL = no memory.
static uint8_t *pack_cues(const int64_t *times, int64_t n, const AVBPrint *texts) {
    size_t head = (size_t)n * 2 * sizeof(*times);
    uint8_t *out = malloc(head + texts->len + 1);
    if (out != NULL) {
        if (n > 0) {
            memcpy(out, times, head);
        }
        memcpy(out + head, texts->str, texts->len);
    }
    return out;
}

int64_t pion_ffmpeg_subtitles(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len, int32_t stream,
                              uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    if ((path == NULL ? data == NULL || data_len <= 0 : !is_text(path, path_len) || path_len == 0) || stream < -1) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int32_t st = begin();
    if (st != 0) {
        return st;
    }
    char *url = path == NULL ? NULL : file_url(path);
    AVPacket *pkt = av_packet_alloc();
    reader_t *r = NULL;
    AVCodecContext *c = NULL;
    AVBPrint texts;
    av_bprint_init(&texts, 0, INT32_MAX);
    int64_t *times = NULL, n = 0, cap = 0;
    int rc = 0, from = -1;
    // The bytes are only read, and not after this call.
    st = pkt == NULL || (path != NULL && url == NULL)
                     ? PION_FFMPEG_E_NOMEM
                     : open_source(url, (uint8_t *)(uintptr_t)data, data_len, NULL, &r);
    av_free(url);
    st = st == 0 ? choose_cues(r, stream, &from, &c) : st;
    if (st == 0) {
        read_only(r, from);
    }
    while (st == 0 && (rc = next_packet(r, pkt)) >= 0) {
        const AVStream *s = r->fmt->streams[from];
        int64_t ts = shown_at(pkt);
        AVSubtitle sub = {0};
        int got = 0;
        if (pkt->stream_index == from && pkt->size > 0) {
            rc = avcodec_decode_subtitle2(c, &sub, &got, pkt);
        }
        if (rc >= 0 && got && ts != AV_NOPTS_VALUE) {
            if (n == cap) {
                cap = cap == 0 ? 256 : cap * 2;
                int64_t *more = realloc(times, (size_t)cap * 2 * sizeof(*times));
                rc = more == NULL ? AVERROR(ENOMEM) : 0;
                times = more == NULL ? times : more;
            }
            rc = rc < 0 ? rc : add_cue(&sub, c->codec_id, &texts);
        } else {
            rc = FFMIN(rc, 0);
        }
        if (rc > 0) {
            int64_t start = clamp_us(rel_us(r, s, ts)), dur = FFMAX(near_us(pkt->duration, s->time_base), 1);
            times[2 * n] = start;
            times[2 * n++ + 1] = pkt->duration > 0 ? clamp_us(start + dur) : PION_FFMPEG_UNKNOWN;
        }
        if (got) {
            avsubtitle_free(&sub);
        }
        av_packet_unref(pkt);
        if (rc < 0) {
            st = status_of(rc);
        } else if (n > PION_FFMPEG_MAX_CUES || texts.len > PION_FFMPEG_MAX_CUE_TEXT) {
            st = PION_FFMPEG_E_LIMIT;
        }
    }
    if (st == 0 && rc != AVERROR_EOF) {
        st = status_of(rc);
    }
    if (st == 0) {
        int complete = av_bprint_is_complete(&texts);
        n = complete ? settle_cues(times, n, texts.str, &texts.len) : 0;
        *out = complete ? pack_cues(times, n, &texts) : NULL;
        st = *out == NULL ? PION_FFMPEG_E_NOMEM : 0;
    }
    free(times);
    av_bprint_finalize(&texts, NULL);
    avcodec_free_context(&c);
    close_source(&r);
    av_packet_free(&pkt);
    return st != 0 ? st : n;
}

static int is_closing(void *arg) { return (a_load64(&((remux_t *)arg)->slot->state) & PION_FFMPEG_ST_CLOSING) != 0; }

// FFmpeg asks this while it writes. Only the trailer may take long: a step looks after every packet.
static int is_cancelled(void *arg) { return ((remux_t *)arg)->ending && is_closing(arg); }

// Into the file at `path`, or into `o`, which is the remuxer's from here on, also when this fails.
static int64_t remux_new(const char *path, struct outlet *o, const char *format, int64_t format_len, int32_t which,
                         const int64_t *only, int64_t n_only, int32_t flags) {
    remux_t *m = calloc(1, sizeof(*m));
    if (m == NULL) {
        outlet_over(o, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_STATE);
        outlet_drop(o);
        return PION_FFMPEG_E_NOMEM;
    }
    m->outlet = o;
    int32_t st = !is_text(format, format_len) || which < PION_FFMPEG_COPY_ALL || which > PION_FFMPEG_COPY_ONLY ||
                         (flags & ~PION_FFMPEG_INDEX_FIRST) != 0 ||
                         (which == PION_FFMPEG_COPY_ONLY && (only == NULL || n_only <= 0 || n_only > COPY_MAX_STREAMS)) ||
                         (path != NULL ? file_special(path) : format_len == 0)
                     ? PION_FFMPEG_E_BAD_ARG
                     : begin();
    if (st != 0) {
        remux_free(m);
        return st;
    }
    m->which = which;
    m->primary = -1;
    for (int64_t i = 0; which == PION_FFMPEG_COPY_ONLY && i < n_only; i++) {
        m->only[m->n_only++] = only[i];
    }
    if (path != NULL) {
        m->path = av_strdup(path);
        m->temp = av_asprintf("%s.%08x%08x.part", path, (unsigned)av_get_random_seed(), (unsigned)av_get_random_seed());
    }
    m->pkt = av_packet_alloc();
    int64_t h = PION_FFMPEG_E_NOMEM;
    m->like = avformat_alloc_context();
    if ((path == NULL || (m->path != NULL && m->temp != NULL)) && m->pkt != NULL && m->like != NULL) {
        int32_t rc = output_new(&m->fmt, format_len != 0 ? format : "", path);
        if (rc < 0) {
            h = rc;
        } else if ((m->fmt->oformat->flags & AVFMT_NOFILE) != 0) {
            h = PION_FFMPEG_E_BAD_ARG; // it makes files of its own, or none
        } else if ((flags & PION_FFMPEG_INDEX_FIRST) != 0 && !is_mp4(m->fmt->oformat)) {
            h = PION_FFMPEG_E_MP4_ONLY;
        } else {
            m->index_first = (flags & PION_FFMPEG_INDEX_FIRST) != 0;
            m->fmt->interrupt_callback = (AVIOInterruptCB){is_cancelled, m};
            st = o != NULL ? outlet_prepare(m->fmt) : 0;
            h = st != 0 ? st : publish(m, PION_FFMPEG_SLOT_REMUX);
        }
    }
    if (h <= 0) {
        remux_free(m);
    }
    return h;
}

int64_t pion_ffmpeg_remux_open(const char *path, int64_t path_len, const char *format, int64_t format_len,
                               int32_t which, const int64_t *only, int64_t n_only, int32_t flags) {
    return !is_text(path, path_len) || path_len == 0 ? PION_FFMPEG_E_BAD_ARG
                                                     : remux_new(path, NULL, format, format_len, which, only, n_only, flags);
}

int32_t pion_ffmpeg_remux_copy_unknown(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    int32_t st = m->over || m->header || m->n_clips > 0 || m->lanes != NULL ? PION_FFMPEG_E_STATE : 0;
    m->copy_unknown |= st == 0;
    release(s);
    return st;
}

int32_t pion_ffmpeg_remux_options(int64_t h, const char *text, int64_t text_len) {
    if (!is_text(text, text_len)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    int32_t st = m->over || m->tuned || m->lanes != NULL ? PION_FFMPEG_E_STATE : 0;
    if (st == 0) {
        m->tuned = 1;
        m->has_options = text_len > 0;
        st = set_container(m->fmt, text, 0, m->outlet != NULL);
        st = st == 0 && m->outlet != NULL ? outlet_prepare(m->fmt) : st;
        m->over = st != 0;
    }
    release(s);
    return st;
}

int32_t pion_ffmpeg_remux_describe(int64_t h, const char *text, int64_t text_len, const int64_t *cells,
                                   const uint8_t *cover, int64_t cover_len) {
    about_t about = {text, text_len, cells, cover, cover_len, NULL};
    int32_t st = check_about(&about);
    if (st != 0) {
        return st;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    st = m->over || m->own || m->lanes != NULL ? PION_FFMPEG_E_STATE : 0;
    if (st == 0) {
        m->own = 1;
        st = describe(m->fmt, &about, &m->cover);
        m->over = st != 0; // half of it may be in the output's description
    }
    release(s);
    return st;
}

static int copy_params(AVStream *to, const AVStream *from) {
    int rc = avcodec_parameters_copy(to->codecpar, from->codecpar);
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(60, 31, 0)
    for (int i = 0; rc >= 0 && i < from->nb_side_data; i++) { // later part of the codec parameters
        const AVPacketSideData *sd = &from->side_data[i];
        uint8_t *data = av_stream_new_side_data(to, sd->type, sd->size);
        if (data == NULL) {
            rc = AVERROR(ENOMEM);
        } else {
            memcpy(data, sd->data, sd->size);
        }
    }
#endif
    // Muxers look here, some demuxers write only there.
    AVRational shape = from->sample_aspect_ratio.num != 0 ? from->sample_aspect_ratio : from->codecpar->sample_aspect_ratio;
    to->sample_aspect_ratio = to->codecpar->sample_aspect_ratio = shape;
    return rc;
}

// Makes a stream of the output that takes the packets of `from`, or what the filters make of them. A cover comes without
// its picture.
static int add_stream(AVFormatContext *out, const AVStream *from, const bsf_chain_t *bsf, AVStream **made) {
    AVStream *to = *made = avformat_new_stream(out, NULL);
    if (to == NULL) {
        return AVERROR(ENOMEM);
    }
    int rc = copy_params(to, from);
    to->time_base = from->time_base;
    if (rc >= 0 && bsf != NULL) {
        rc = bsf_describe(bsf, to);
    }
    if (rc >= 0) {
        rc = av_dict_copy(&to->metadata, from->metadata, 0);
    }
    // Matroska names no speakers; PCM in MP4 needs them. The usual ones for that many channels.
    if (rc >= 0 && to->codecpar->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC && to->codecpar->ch_layout.nb_channels > 0) {
        av_channel_layout_default(&to->codecpar->ch_layout, to->codecpar->ch_layout.nb_channels);
    }
    // The input container's tag, unless the output's has another one for this codec.
    const struct AVCodecTag *const *tags = out->oformat->codec_tag;
    enum AVCodecID id = to->codecpar->codec_id;
    unsigned int other = 0;
    if (tags != NULL && av_codec_get_id(tags, to->codecpar->codec_tag) != id && av_codec_get_tag2(tags, id, &other)) {
        to->codecpar->codec_tag = 0;
    }
    tag_hevc(out->oformat, to->codecpar);
    to->avg_frame_rate = from->avg_frame_rate;
    to->r_frame_rate = from->r_frame_rate;
    to->disposition = from->disposition;
    return rc;
}

static void lane_init(lane_t *lane, const AVStream *out, int source) {
    lane->out = out->index;
    lane->source = lane->in = source;
    lane->last_dts = lane->key_pts = lane->reach = lane->edit_reach = lane->clip_dts = PION_FFMPEG_UNKNOWN;
    lane->vis0_ts = lane->in_dts = AV_NOPTS_VALUE;
    lane->clip_pos = lane->in_pos = -1;
}

static int32_t add_lane(remux_t *m, const reader_t *r, int index, bsf_chain_t **bsf) {
    const AVStream *from = r->fmt->streams[index];
    AVStream *to = NULL;
    AVStream *like = avformat_new_stream(m->like, NULL);
    if (like == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = add_stream(m->fmt, from, *bsf, &to);
    if (rc >= 0) {
        rc = copy_params(like, from);
    }
    if (rc < 0) {
        return status_of(rc);
    }
    lane_t *lane = &m->lanes[m->n_lanes++];
    lane_init(lane, to, index);
    lane->bsf = *bsf;
    *bsf = NULL;
    lane->cover = is_cover(from);
    for (int i = 0; i < index; i++) {
        const AVStream *st = r->fmt->streams[i];
        lane->type_nth += st->codecpar->codec_type == from->codecpar->codec_type && !is_cover(st);
    }
    if (lane->cover && cover_place(m->fmt->oformat) == COVER_ATTACHMENT) {
        rc = attach_cover(to, from->attached_pic.data, from->attached_pic.size, from->codecpar->codec_id);
    } else if (lane->cover) {
        rc = av_packet_ref(m->pkt, &from->attached_pic);
        if (rc >= 0) {
            rc = hold(m, &lane->held, m->pkt);
        }
        av_packet_unref(m->pkt);
    }
    return rc < 0 ? status_of(rc) : 0;
}

static int is_data_type(enum AVMediaType type) {
    return type == AVMEDIA_TYPE_DATA || type == AVMEDIA_TYPE_UNKNOWN;
}

static int is_fourcc(unsigned int tag) {
    for (int i = 0; i < 4; i++) {
        unsigned int c = (tag >> (8 * i)) & 0xFFu;
        if (c < 0x20u || c > 0x7Eu) {
            return 0;
        }
    }
    return 1;
}

// Whether a container takes a data or unknown stream of this codec and tag: 1, 0.
static int takes_data(const AVOutputFormat *of, const AVStream *st, enum AVCodecID id) {
    if (av_match_name("mpegts", of->name)) {
        return 1;
    }
    if (st->codecpar->codec_type == AVMEDIA_TYPE_UNKNOWN) {
        return 0;
    }
    int takes = avformat_query_codec(of, id, FF_COMPLIANCE_NORMAL);
    if (av_match_name("mp4", of->name)) {
        return takes > 0 || id == AV_CODEC_ID_BIN_DATA || id == AV_CODEC_ID_TIMED_ID3;
    }
    if (av_match_name("mov", of->name)) {
        if (takes > 0 || id == AV_CODEC_ID_TIMED_ID3) {
            return 1;
        }
        unsigned int tag = st->codecpar->codec_tag;
        if (id == AV_CODEC_ID_BIN_DATA) {
            return is_fourcc(tag);
        }
        return id == AV_CODEC_ID_NONE && tag == MKTAG('t', 'm', 'c', 'd');
    }
    if (av_match_name("nut", of->name)) {
        return is_fourcc(st->codecpar->codec_tag);
    }
    return takes > 0;
}

// Whether a container takes pictures, sound or subtitles of this codec: 1, 0.
static int takes_codec(const AVOutputFormat *of, enum AVMediaType type, enum AVCodecID id) {
    int takes = avformat_query_codec(of, id, FF_COMPLIANCE_NORMAL); // below 0: it does not know
    if (type != AVMEDIA_TYPE_SUBTITLE) {
        // Matroska writes PNG video streams via VFW tags though normal query_codec reports 0.
        return takes != 0 ||
               (type == AVMEDIA_TYPE_VIDEO && id == AV_CODEC_ID_PNG && av_match_name("matroska", of->name));
    }
    // MPEG-TS writes any subtitles, but as private data that nothing reads, except for its own.
    return takes > 0 || (av_match_name("mpegts", of->name) && (id == AV_CODEC_ID_DVB_SUBTITLE || id == AV_CODEC_ID_DVB_TELETEXT));
}

// Whether the output container takes the stream, or what the filters make of it: 1, 0.
static int container_takes(const remux_t *m, const AVStream *st, const bsf_chain_t *bsf) {
    const AVOutputFormat *of = m->fmt->oformat;
    if (is_cover(st)) {
        int place = m->outlet != NULL && is_mov(of) ? COVER_NONE : cover_place(of);
        enum AVCodecID id = st->codecpar->codec_id;
        return st->attached_pic.size > 0 && st->codecpar->width > 0 && st->codecpar->height > 0 &&
               (place == COVER_PACKET ||
                (place == COVER_ATTACHMENT && (id == AV_CODEC_ID_MJPEG || id == AV_CODEC_ID_PNG)));
    }
    if (is_data_type(st->codecpar->codec_type)) {
        return takes_data(of, st, bsf_codec(bsf, st));
    }
    return takes_codec(of, st->codecpar->codec_type, bsf_codec(bsf, st));
}

// Makes the output's streams from the first input's.
static int32_t choose_streams(remux_t *m, const reader_t *r) {
    int n = (int)r->fmt->nb_streams;
    m->lanes = calloc((size_t)n + 1u, sizeof(*m->lanes));
    if (m->lanes == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    for (int i = 0; i < m->n_only; i++) {
        if (m->only[i] < 0 || m->only[i] >= n) {
            return PION_FFMPEG_E_NO_STREAM;
        }
    }
    int media = 0;
    for (int i = 0; i < n; i++) {
        const AVStream *st = r->fmt->streams[i];
        enum AVMediaType type = st->codecpar->codec_type;
        int main_type = type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO;
        int data_type = is_data_type(type);
        int must = main_type && !is_cover(st);
        int want = 0;
        for (int k = 0; k < m->n_only; k++) {
            want |= m->only[k] == i;
        }
        switch (m->which) {
        case PION_FFMPEG_COPY_ONLY: must = want; break;
        case PION_FFMPEG_COPY_VIDEO: want = type == AVMEDIA_TYPE_VIDEO; break;
        case PION_FFMPEG_COPY_AUDIO: want = type == AVMEDIA_TYPE_AUDIO || is_cover(st); break;
        default: want = main_type || type == AVMEDIA_TYPE_SUBTITLE || (m->copy_unknown && data_type); break;
        }
        if (!want || (m->own && is_cover(st) && m->which != PION_FFMPEG_COPY_ONLY)) {
            continue;
        }
        if (type == AVMEDIA_TYPE_ATTACHMENT) { // named by its number
            int32_t rc = files_take(m->fmt->oformat, &m->extras, st, i);
            if (rc != 0) {
                return rc < 0 ? rc : PION_FFMPEG_E_CONTAINER;
            }
            continue;
        }
        bsf_chain_t *bsf = NULL;
        int32_t rc = main_type || type == AVMEDIA_TYPE_SUBTITLE || data_type ? bsf_for(m, st, &bsf) : PION_FFMPEG_E_CONTAINER;
        if (rc == 0) {
            rc = container_takes(m, st, bsf) ? add_lane(m, r, i, &bsf) : PION_FFMPEG_E_CONTAINER;
        }
        bsf_free(&bsf);
        if (rc == PION_FFMPEG_E_CONTAINER && !must) {
            continue;
        }
        if (rc != 0) {
            return rc;
        }
        media += !is_cover(st);
    }
    if (media == 0) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    static const enum AVMediaType order[] = {
        AVMEDIA_TYPE_VIDEO, AVMEDIA_TYPE_AUDIO, AVMEDIA_TYPE_SUBTITLE, AVMEDIA_TYPE_DATA, AVMEDIA_TYPE_UNKNOWN,
    };
    for (int k = 0; k < 5 && m->primary < 0; k++) {
        for (int i = 0; i < m->n_lanes && m->primary < 0; i++) {
            if (!m->lanes[i].cover && m->fmt->streams[i]->codecpar->codec_type == order[k]) {
                m->primary = i;
            }
        }
    }
    if (m->own) {
        return 0;
    }
    int rc = av_dict_copy(&m->fmt->metadata, r->fmt->metadata, 0);
    if (rc >= 0) {
        rc = drop_container_tags(&m->fmt->metadata);
    }
    return rc < 0 ? status_of(rc) : 0;
}

static int differ(int a, int b, int unknown) { return a != b && a != unknown && b != unknown; }

// Whether packets of `b` can follow those of `a` behind one set of headers.
static int32_t check_join(const AVStream *a, const AVStream *b) {
    const AVCodecParameters *p = a->codecpar;
    const AVCodecParameters *q = b->codecpar;
    if (p->codec_id != q->codec_id || p->profile != q->profile) {
        return PION_FFMPEG_E_JOIN_CODEC;
    }
    if (p->codec_type == AVMEDIA_TYPE_VIDEO) {
        AVRational s = a->sample_aspect_ratio.num > 0 ? a->sample_aspect_ratio : p->sample_aspect_ratio;
        AVRational t = b->sample_aspect_ratio.num > 0 ? b->sample_aspect_ratio : q->sample_aspect_ratio;
        s = s.num > 0 ? s : (AVRational){1, 1};
        t = t.num > 0 ? t : (AVRational){1, 1};
        if (p->width != q->width || p->height != q->height || p->format != q->format || av_cmp_q(s, t) != 0) {
            return PION_FFMPEG_E_JOIN_VIDEO;
        }
        if (differ(p->color_range, q->color_range, AVCOL_RANGE_UNSPECIFIED) ||
            differ(p->color_space, q->color_space, AVCOL_SPC_UNSPECIFIED) ||
            differ(p->color_trc, q->color_trc, AVCOL_TRC_UNSPECIFIED) ||
            differ(p->color_primaries, q->color_primaries, AVCOL_PRI_UNSPECIFIED)) {
            return PION_FFMPEG_E_JOIN_COLOR;
        }
        int64_t rot_a = 0, mir_a = 0, rot_b = 0, mir_b = 0;
        stream_orientation(a, &rot_a, &mir_a);
        stream_orientation(b, &rot_b, &mir_b);
        if (rot_a != rot_b || mir_a != mir_b) {
            return PION_FFMPEG_E_JOIN_TURN;
        }
    } else if (p->codec_type == AVMEDIA_TYPE_AUDIO) {
        if (p->sample_rate != q->sample_rate || p->format != q->format ||
            p->ch_layout.nb_channels != q->ch_layout.nb_channels ||
            (p->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC && q->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC &&
             av_channel_layout_compare(&p->ch_layout, &q->ch_layout) != 0)) {
            return PION_FFMPEG_E_JOIN_AUDIO;
        }
    } else if (is_data_type(p->codec_type)) {
        if (p->codec_tag != q->codec_tag) {
            return PION_FFMPEG_E_JOIN_CODEC;
        }
    }
    if (p->codec_id == AV_CODEC_ID_FLAC && p->extradata_size >= FLAC_INFO && q->extradata_size >= FLAC_INFO) {
        // The rest describes one file: its length, checksum and largest frame.
        return p->bits_per_raw_sample == q->bits_per_raw_sample && memcmp(p->extradata + 2, q->extradata + 2, 2) == 0
                   ? 0
                   : PION_FFMPEG_E_JOIN_HEADER;
    }
    if (p->extradata_size != q->extradata_size ||
        (p->extradata_size > 0 && memcmp(p->extradata, q->extradata, (size_t)p->extradata_size) != 0)) {
        return PION_FFMPEG_E_JOIN_HEADER;
    }
    return 0;
}

// Points every lane at its stream of `r`, and leaves all others unread.
static int32_t map_streams(remux_t *m, reader_t *r) {
    for (int i = 0; i < m->n_lanes; i++) {
        m->lanes[i].in = -1;
    }
    for (int i = 0; i < m->n_lanes; i++) {
        lane_t *lane = &m->lanes[i];
        const AVStream *out = m->like->streams[i];
        if (lane->cover) {
            continue;
        }
        int nth = 0;
        for (unsigned k = 0; k < r->fmt->nb_streams && lane->in < 0; k++) {
            const AVStream *st = r->fmt->streams[k];
            if (st->codecpar->codec_type == out->codecpar->codec_type && !is_cover(st) && nth++ == lane->type_nth) {
                lane->in = (int)k;
            }
        }
        if (lane->in < 0) {
            return PION_FFMPEG_E_JOIN_STREAM;
        }
        int32_t rc = check_join(out, r->fmt->streams[lane->in]);
        if (rc != 0) {
            return rc;
        }
    }
    r->unread = UINT64_MAX;
    for (int i = 0; i < m->n_lanes; i++) {
        if (m->lanes[i].in >= 0) {
            r->fmt->streams[m->lanes[i].in]->discard = AVDISCARD_DEFAULT;
            r->unread &= ~stream_bit(m->lanes[i].in);
        }
    }
    return 0;
}

// Leaves out the chapters from `end_us` on, and ends there the one that goes on.
static void cut_chapters(AVFormatContext *fmt, int64_t end_us) {
    unsigned n = 0;
    for (unsigned i = 0; i < fmt->nb_chapters; i++) {
        AVChapter *c = fmt->chapters[i];
        if (near_us(c->start, c->time_base) >= end_us) {
            av_dict_free(&c->metadata);
            av_free(c);
            continue;
        }
        if (near_us(c->end, c->time_base) > end_us) {
            c->end = av_rescale_q(end_us, US, c->time_base);
        }
        fmt->chapters[n++] = c;
    }
    fmt->nb_chapters = n;
}

// The chapters of a clip up to `stop_us` (rel), moved to the clip's place.
static int add_chapters(remux_t *m, const reader_t *r, const clip_t *c, int64_t stop_us) {
    for (unsigned i = 0; i < r->fmt->nb_chapters; i++) {
        const AVChapter *from = r->fmt->chapters[i];
        int64_t a = near_us(from->start, from->time_base) - r->start_us;
        int64_t b = near_us(from->end, from->time_base) - r->start_us;
        a = a < c->zero_us ? c->zero_us : a;
        b = b > stop_us ? stop_us : b;
        if (b <= a) {
            continue;
        }
        AVChapter *to = add_chapter(m->fmt, a - c->zero_us + m->total_us, b - c->zero_us + m->total_us);
        int rc = to == NULL ? AVERROR(ENOMEM) : av_dict_copy(&to->metadata, from->metadata, 0);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

// Whether a discarded MOV video packet is hidden in every edit of the source (never shown anywhere).
static int is_perm_hidden(AVStream *in, vis_pos_t *vis, const AVPacket *pkt) {
    if (!(pkt->flags & AV_PKT_FLAG_DISCARD)) {
        return 0;
    }
    int n = avformat_index_get_entries_count(in);
    if (pkt->pos < 0 || n <= 0) {
        return 1;
    }
    if (vis->built == 0) {
        vis->pos = malloc((size_t)n * sizeof(*vis->pos));
        if (vis->pos == NULL) {
            vis->built = -1;
        } else {
            int k = 0, sorted = 1;
            for (int i = 0; i < n; i++) {
                const AVIndexEntry *e = avformat_index_get_entry(in, i);
                if (e != NULL && !(e->flags & AVINDEX_DISCARD_FRAME)) {
                    if (k > 0 && e->pos < vis->pos[k - 1]) {
                        sorted = 0;
                    }
                    vis->pos[k++] = e->pos;
                }
            }
            if (!sorted) {
                qsort(vis->pos, (size_t)k, sizeof(*vis->pos), cmp_i64);
            }
            vis->n = k;
            vis->built = 1;
        }
    }
    if (vis->built > 0) {
        int lo = 0, hi = vis->n;
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (vis->pos[mid] < pkt->pos) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return !(lo < vis->n && vis->pos[lo] == pkt->pos);
    }
    for (int i = 0; i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(in, i);
        if (e != NULL && e->pos == pkt->pos && !(e->flags & AVINDEX_DISCARD_FRAME)) {
            return 0;
        }
    }
    return 1;
}

// Timestamp of the first index entry in index order that is not discarded, or AV_NOPTS_VALUE.
// In MOV files, every edit's first non-discarded packet in decode order has
// `st->start_time + dts - vis0_ts` equal to that edit's start on the stream timeline.
static int64_t first_vis_index_ts(AVStream *st) {
    int n = avformat_index_get_entries_count(st);
    for (int i = 0; i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (e != NULL && !(e->flags & AVINDEX_DISCARD_FRAME)) {
            return e->timestamp;
        }
    }
    return AV_NOPTS_VALUE;
}

// Whether FFmpeg's index reaches to the end of the film, as far as it is known. Where the file has none it grows as that is
// read.
static int is_indexed(const reader_t *r) {
    int64_t last_us = 0;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        const AVIndexEntry *last = avformat_index_get_entry(st, avformat_index_get_entries_count(st) - 1);
        last_us = last != NULL ? FFMAX(last_us, rel_us(r, st, last->timestamp)) : last_us;
    }
    return r->fmt->duration > 0 && last_us > 0 && av_sat_add64(last_us, COPY_SLACK_US) >= r->fmt->duration;
}

// Finds the packet that came in the index of an MP4, which has them in the order they are read, one piece behind the other.
// Behind a jump it is the first one that fits; if none does, nobody asks this index any more.
static void find_entry(edit_t *p, AVStream *st, const AVPacket *pkt) {
    const int hidden = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0, n = avformat_index_get_entries_count(st);
    int i = p->at + 1;
    for (; i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (e->timestamp == pkt->dts && e->pos == pkt->pos && ((e->flags & AVINDEX_DISCARD_FRAME) != 0) == hidden) {
            break;
        }
    }
    p->at = FFMIN(i, n);
}

// Whether a video of an MP4 shows more before `end_us` (rel) than what came of it. A piece of an edit list ends with hidden
// pictures up to the next keyframe of the film, which may be decoded long behind `end_us`, and only then the next piece comes.
// But that is shown later than the one before, and no picture before it is decoded: so the next one that is shown tells.
static int is_due(const reader_t *r, AVStream *st, edit_t *p, int64_t vis0_ts, int64_t end_us) {
    const int n = avformat_index_get_entries_count(st);
    if (p->at < 0 || p->at >= n) {
        return 0;
    }
    if (p->next <= p->at) {
        int64_t before = INT64_MIN;
        int another = 0; // piece: a hidden keyframe is behind the end of one, or before the beginning
        for (int i = p->at; i < n && p->next <= p->at; i++) {
            const AVIndexEntry *e = avformat_index_get_entry(st, i);
            another |= e->timestamp <= before || (e->flags & (AVINDEX_KEYFRAME | AVINDEX_DISCARD_FRAME)) == (AVINDEX_KEYFRAME | AVINDEX_DISCARD_FRAME);
            before = e->timestamp;
            p->next = i > p->at && (e->flags & AVINDEX_DISCARD_FRAME) == 0 ? i : p->next;
        }
        p->due = another && st->start_time != AV_NOPTS_VALUE ? av_sat_add64(st->start_time, av_sat_sub64(before, vis0_ts)) : before;
    }
    return p->next > p->at && rel_us(r, st, p->due) < end_us - 1000;
}

// Whether a hidden keyframe that came of an MP4 is no use: behind it the video shows nothing before `end_us` (rel, UNKNOWN =
// the input's end).
static int leads_nowhere(const reader_t *r, AVStream *st, edit_t *p, int64_t vis0_ts, int64_t end_us) {
    return p->at >= 0 && p->at < avformat_index_get_entries_count(st) && is_indexed(r) &&
           !is_due(r, st, p, vis0_ts, end_us == PION_FFMPEG_UNKNOWN ? INT64_MAX : end_us);
}

// Whether a stream was read up to `end_us` when its next packet comes, which is decoded at `at_us`. That one does not tell: the
// next picture of a film of slides is written as soon as it is known, where the other streams are not nearly as far.
static int is_past(int64_t *read_us, int64_t at_us, int64_t end_us) {
    int past = *read_us != PION_FFMPEG_UNKNOWN && *read_us >= end_us;
    *read_us = FFMAX(*read_us, at_us);
    return past;
}

static opening_t opening_of(const AVPacket *pkt) {
    return (opening_t){.ts = shown_at(pkt), .dts = pkt->dts, .pos = pkt->pos, .hidden = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0, .is = 1};
}

static int is_same_key(const opening_t *a, const opening_t *b, int64_t by) { // whose times were moved by that
    return a->is && b->hidden == a->hidden && b->pos == a->pos && b->ts == av_sat_add64(a->ts, by);
}

static int is_opening(const opening_t *o, const AVPacket *pkt, int64_t by) {
    const opening_t at = opening_of(pkt);
    return (pkt->flags & AV_PKT_FLAG_KEY) != 0 && is_same_key(o, &at, by);
}

// Whether a video of a clip can start at this packet, which is shown at `t`. Where one edit of a MOV file follows
// another, a later keyframe can come first, as the end of the edit before that is not shown; that end may have the keyframe
// of `start_us` too, hidden, before the one that is shown.
static int may_start(const clip_t *c, const AVPacket *pkt, int64_t t) {
    int hidden = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
    return (pkt->flags & AV_PKT_FLAG_KEY) != 0 &&
           (c->whole_start || (t >= c->start_us && !hidden) || (t == c->start_us && c->hidden_start));
}

// The same for the primary one, of which the very keyframe may be known.
static int starts_clip(const clip_t *c, const AVPacket *pkt, int64_t t) {
    return c->key.is ? is_opening(&c->key, pkt, 0) : may_start(c, pkt, t);
}

// The same for a `Transcoder`, whose times are rounded: `at` is how long behind the start the keyframe is shown.
static int starts_near(int64_t at, int hidden, int hidden_start) { return at >= -1000 && (!hidden || (at <= 1000 && hidden_start)); }

// The same for any video of a clip.
static int starts_lane(const remux_t *m, const clip_t *c, const lane_t *lane, const AVPacket *pkt, int64_t t) {
    if (lane == &m->lanes[m->primary]) {
        return starts_clip(c, pkt, t);
    }
    if (!c->apart) {
        return may_start(c, pkt, t);
    }
    return is_opening(&lane->opening, pkt, 0) ||
           (t >= c->zero_us && (pkt->flags & (AV_PKT_FLAG_KEY | AV_PKT_FLAG_DISCARD)) == AV_PKT_FLAG_KEY);
}

// From when on (rel) an MP4 has to be read for the entry `at` of a stream's index to come. FFmpeg goes to a stream by when its
// packets are decoded, and what lies behind may be decoded no later than the pictures are shown that somebody asks for: the
// next keyframe of a film with B-pictures, or the hidden beginning of a later piece.
static int64_t read_entry(const reader_t *r, AVStream *st, int at) {
    int64_t least = INT64_MAX, from = INT64_MAX;
    for (int i = avformat_index_get_entries_count(st) - 1; i > at; i--) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        least = FFMIN(least, e->timestamp);
        from = (e->flags & AVINDEX_KEYFRAME) != 0 ? least : from;
    }
    return from == INT64_MAX ? from : rel_us(r, st, from) - 1;
}

static int is_cued(const reader_t *r, const AVStream *st) { return (r->cued & stream_bit(st->index)) != 0; }

// The same for a keyframe of a Matroska file, which lies at `pos` and is shown at `at_us` (rel). The packets of a slow video
// lie elsewhere than those of their time: before them if it has B-pictures, as they are written in the order they are decoded,
// and far behind them if the encoder waited for more pictures. FFmpeg goes to where a keyframe of one stream lies, and passes
// over all that is shown before that one.
static int64_t read_place(const reader_t *r, int64_t pos, int64_t at_us) {
    const int index = av_find_default_stream_index(r->fmt);
    AVStream *base = index < 0 ? NULL : r->fmt->streams[index];
    const int n = base == NULL ? 0 : avformat_index_get_entries_count(base);
    for (int i = n - 1; i >= 0; i--) {
        const AVIndexEntry *e = avformat_index_get_entry(base, i);
        if (e->pos <= pos && rel_us(r, base, e->timestamp) <= at_us) {
            return rel_us(r, base, e->timestamp);
        }
    }
    return n == 0 ? at_us : -FAR_US;
}

// The same for all that a video shows of what is decoded from `from_us` (rel) on.
static int64_t read_shown(const reader_t *r, AVStream *st, int64_t from_us) {
    int64_t from = av_rescale_q(clamp_us(av_sat_add64(from_us, r->start_us)), US, st->time_base);
    int n = is_container(r, "mov") ? avformat_index_get_entries_count(st) : 0;
    const AVIndexEntry *key = is_cued(r, st) ? avformat_index_get_entry(st, av_index_search_timestamp(st, from, 0)) : NULL;
    if (key != NULL) {
        return FFMIN(from_us, read_place(r, key->pos, rel_us(r, st, key->timestamp)));
    }
    for (int i = 0; i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (e->timestamp >= from && (e->flags & AVINDEX_DISCARD_FRAME) == 0) {
            return FFMIN(from_us, read_entry(r, st, i));
        }
    }
    return from_us;
}

// Whether the output's stream `i` is a video of the clips beside the primary one.
static int is_other(const remux_t *m, int i) {
    return i != m->primary && !m->lanes[i].cover && m->lanes[i].in >= 0 &&
           m->like->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
}

// FFmpeg only loads the index of a Matroska file, or makes one up to `at_us` (rel), where it jumps. It has done so too if the
// jump fails, since the index has nothing of the stream by which it goes. Later on it adds the keyframes that it reads,
// wherever that is: they say nothing of a stream that the index does not name. So this comes before all other jumps.
static void load_index(reader_t *r, int64_t at_us) {
    r->goes_by = NOT_ASKED;
    before_seek(r);
    r->goes_by = av_find_default_stream_index(r->fmt);
    (void)demux_seek(r, FFMAX(at_us, 0) + r->start_us);
    for (unsigned i = 0, asked = r->cued != 0; !asked && i < r->fmt->nb_streams; i++) {
        r->cued |= avformat_index_get_entries_count(r->fmt->streams[i]) > 0 ? stream_bit((int)i) : 0;
    }
}

// Whether nothing of a video came yet when its Matroska file was opened. A clip from the very beginning on would be read until
// it comes, though it may begin behind the end of that, or have begun before all else, by which FFmpeg says when the film does.
static int is_unmet(const reader_t *r, AVStream *st) { return is_container(r, "matroska") && avformat_index_get_entries_count(st) == 0; }

// The streams (`stream_bit`) that by the index begin behind the end of a clip, and those that begin before the film. To ask
// that the reader has to leave its place.
static uint64_t begin_later(reader_t *r, int64_t end_us, uint64_t *early) {
    uint64_t later = 0;
    load_index(r, 0);
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        const uint64_t bit = is_cued(r, st) ? stream_bit((int)i) : 0;
        const int64_t first = bit != 0 ? avformat_index_get_entry(st, 0)->timestamp : 0;
        later |= end_us != PION_FFMPEG_UNKNOWN && first >= ticks_at(r, st, end_us) ? bit : 0;
        *early |= first < ticks_at(r, st, 0) ? bit : 0;
    }
    return later;
}

// Goes to where all can be read that a clip has, and all that is heard from `heard` on.
static int go_to_clip(const remux_t *m, reader_t *r, const clip_t *c, int64_t heard) {
    int64_t from = c->whole_start ? -FAR_US : c->seek_us;
    int others = 0;
    for (int i = 0; i < m->n_lanes; i++) {
        if (is_other(m, i)) {
            if (!others && is_container(r, "matroska") && !c->whole_start) {
                load_index(r, c->seek_us);
            }
            from = FFMIN(from, read_shown(r, r->fmt->streams[m->lanes[i].in], c->seek_us));
            others = 1;
        }
    }
    return others ? go_along(r, m->lanes[m->primary].in, from, heard) : go_near(r, m->lanes[m->primary].in, from, heard);
}

static int go_to_all(const remux_t *m, reader_t *r, const clip_t *c) {
    return go_to_clip(m, r, c, (c->zero_us > c->start_us ? c->zero_us : c->start_us) - COPY_WHOLE_US);
}

// For the sake of the others a MOV is read from farther back than `stream` asks for, and there an earlier piece of its edit
// list may have a keyframe that would do as well. So the one that comes first behind a jump to `seek_us` is written down.
static int know_key(reader_t *r, AVPacket *pkt, int stream, const clip_t *c, opening_t *key) {
    AVStream *st = r->fmt->streams[stream];
    if (!is_container(r, "mov")) {
        return 0;
    }
    st->discard = AVDISCARD_DEFAULT;
    int rc = go_near(r, stream, c->seek_us, PION_FFMPEG_UNKNOWN);
    while (rc >= 0 && !key->is && (rc = next_whole(r, pkt)) >= 0) {
        int64_t ts = shown_at(pkt);
        if (pkt->stream_index == stream && ts != AV_NOPTS_VALUE && may_start(c, pkt, rel_us(r, st, ts))) {
            *key = opening_of(pkt);
        }
        av_packet_unref(pkt);
    }
    return rc == AVERROR_EOF ? 0 : rc;
}

static int64_t stream_tag_duration_us(const AVStream *st);

// When a stream of a Matroska file is over, as its writer noted, in ticks: FFmpeg notes the end, and mkvmerge how long it
// lasts. AV_NOPTS_VALUE = there is no such note, or the index has a later keyframe.
static int64_t noted_end(AVStream *st) {
    const int64_t noted = av_rescale_q(stream_tag_duration_us(st), US, st->time_base);
    const int n = avformat_index_get_entries_count(st), lasts = av_dict_get(st->metadata, "_STATISTICS_WRITING_APP", NULL, AV_DICT_IGNORE_SUFFIX) != NULL;
    const int64_t first = !lasts ? 0 : st->start_time != AV_NOPTS_VALUE ? st->start_time : n > 0 ? avformat_index_get_entry(st, 0)->timestamp : AV_NOPTS_VALUE;
    const int64_t end = av_sat_add64(first, noted);
    return noted == 0 || first == AV_NOPTS_VALUE || (n > 0 && avformat_index_get_entry(st, n - 1)->timestamp >= end) ? AV_NOPTS_VALUE : end;
}

// `end`: of the clip, in its ticks. `rest`: what is known of a video, or NULL. Of sound that nobody noted the end of it is not
// known whether there is any more, and to look for that up to the end of the file behind each clip would be too much.
static lag_t lag_of(const reader_t *r, AVStream *st, int64_t from_us, int64_t end, const rest_t *rest) {
    const int sound = st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO, video = st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !is_cover(st);
    const int asks = is_container(r, "matroska") && (sound || video) && (rest == NULL || !rest->none) &&
                     r->fmt->pb != NULL && (r->fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0; // else it may never end
    const int begins = asks && (!video || !is_cued(r, st) || avformat_index_get_entry(st, 0)->timestamp < end);
    const int64_t noted = begins ? noted_end(st) : 0;
    const int64_t about = av_rescale_q(sound ? COPY_BRIEF_US : 2000, US, st->time_base); // it is rounded, and may count what the encoder put before the sound
    return (lag_t){.came = ticks_at(r, st, from_us),
                   .over = !begins ? INT64_MIN : noted == AV_NOPTS_VALUE ? INT64_MAX : noted - about,
                   .pos = rest != NULL && rest->pos > 0 && rest->until >= end ? rest->pos : INT64_MAX,
                   .within = sound && noted == AV_NOPTS_VALUE ? COPY_FAR_BYTES : INT64_MAX};
}

// The end of a clip in the ticks of a stream; INT64_MAX = it goes on to that of the film.
static int64_t end_at(const reader_t *r, const AVStream *st, int64_t end_us) {
    return end_us == PION_FFMPEG_UNKNOWN ? INT64_MAX : ticks_at(r, st, end_us);
}

// How long its last picture is on nobody knows, and FFmpeg may take that for too long.
static void lag_less(lag_t *l, const AVStream *st, const AVPacket *pkt) {
    const int64_t ts = shown_at(pkt), brief = av_rescale_q(COPY_BRIEF_US, US, st->time_base);
    l->came = ts == AV_NOPTS_VALUE ? l->came : FFMAX(l->came, av_sat_add64(ts, av_clip64(pkt->duration, 0, brief)));
}

// Whether more of it may come behind the packet that lies at `pos`, where all else is over.
static int lags(lag_t *l, int64_t pos) {
    l->pos = FFMIN(l->pos, av_sat_add64(pos, l->within));
    return l->came < l->over && pos < l->pos;
}

// Before a clip is read, from wherever that is.
static void read_anew(const remux_t *m, const reader_t *r, const clip_t *c) {
    for (int i = 0; i < m->n_lanes; i++) {
        lane_t *lane = &m->lanes[i];
        int mov_video = !lane->cover && lane->in >= 0 && m->like->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                        is_container(r, "mov");
        lane->done = lane->cover;
        lane->edit = NO_EDIT;
        lane->read_us = PION_FFMPEG_UNKNOWN;
        lane->lag = (lag_t){0};
        if (lane->in >= 0) {
            AVStream *st = r->fmt->streams[lane->in];
            lane->rest = c->apart ? lane->rest : (rest_t){.none = (c->later & stream_bit(lane->in)) != 0};
            lane->lag = lag_of(r, st, c->zero_us, end_at(r, st, c->end_us), &lane->rest);
        }
        lane->vis0_ts = mov_video ? first_vis_index_ts(r->fmt->streams[lane->in]) : AV_NOPTS_VALUE;
    }
}

// Whether a packet lies so far behind the end of the clip that nothing of that can follow, whatever stream may have ended long
// before or have little in it: 2, or 1 where there still is some, behind what an edit list hides or a Matroska file has first.
static int past_end(const remux_t *m, const reader_t *r, const clip_t *c, const AVPacket *pkt) {
    AVStream *in = r->fmt->streams[pkt->stream_index];
    int64_t ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
    int hidden = in->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && (pkt->flags & AV_PKT_FLAG_DISCARD) != 0 && is_container(r, "mov");
    int past = 0;
    for (int i = 0; i < m->n_lanes; i++) {
        lane_t *lane = &m->lanes[i];
        if (lane->in == pkt->stream_index) {
            if (lane->vis0_ts != AV_NOPTS_VALUE) {
                find_entry(&lane->edit, in, pkt);
            }
            lag_less(&lane->lag, in, pkt);
            if (c->end_us != PION_FFMPEG_UNKNOWN && pkt->dts != AV_NOPTS_VALUE && rel_us(r, in, pkt->dts) >= c->end_us) {
                lane->lag.over = INT64_MIN;
            }
            past = c->end_us != PION_FFMPEG_UNKNOWN && ts != AV_NOPTS_VALUE && !hidden && is_past(&lane->read_us, rel_us(r, in, ts), c->end_us + COPY_SLACK_US) ? 2 : 0;
        }
    }
    for (int i = 0; i < m->n_lanes && past == 2; i++) {
        lane_t *lane = &m->lanes[i];
        const int due = lane->vis0_ts != AV_NOPTS_VALUE && is_due(r, r->fmt->streams[lane->in], &lane->edit, lane->vis0_ts, c->end_us);
        past = !lane->done && (due || lags(&lane->lag, pkt->pos)) ? 1 : past;
    }
    return past;
}

// Whether each video beside the primary one can follow the clip before: it starts at its own first
// keyframe from the clip's start on. 1, 0 or an error.
static int others_break(remux_t *m, reader_t *r, const clip_t *c) {
    int left = 0;
    for (int i = 0; i < m->n_lanes; i++) {
        lane_t *lane = &m->lanes[i]; // `started`: nothing to look for, until begin_clip
        lane->started = i == m->primary || lane->cover || m->like->streams[i]->codecpar->codec_type != AVMEDIA_TYPE_VIDEO;
        left += !lane->started;
    }
    if (left == 0) {
        return 1;
    }
    // Where the primary one shows nothing, FFmpeg would go to where that begins, and the others may begin before.
    int rc = go_to_clip(m, r, c, c->skip_video ? c->start_us : PION_FFMPEG_UNKNOWN);
    read_anew(m, r, c);
    while (rc >= 0 && left > 0 && (rc = next_packet(r, m->pkt)) >= 0) {
        const AVStream *in = r->fmt->streams[m->pkt->stream_index];
        int64_t ts = shown_at(m->pkt);
        int64_t t = ts == AV_NOPTS_VALUE ? 0 : rel_us(r, in, ts);
        int over = past_end(m, r, c, m->pkt) == 2, clean = 1;
        for (int i = 0; i < m->n_lanes; i++) {
            lane_t *lane = &m->lanes[i];
            if (lane->in == m->pkt->stream_index && !lane->started && ts != AV_NOPTS_VALUE &&
                may_start(c, m->pkt, t)) {
                lane->started = 1;
                left--;
                clean = (c->end_us != PION_FFMPEG_UNKNOWN && t >= c->end_us) || is_clean_break(in->codecpar, m->pkt);
            }
        }
        av_packet_unref(m->pkt);
        if (!clean) {
            return 0;
        }
        if (over) {
            break;
        }
    }
    return rc < 0 && rc != AVERROR_EOF ? rc : 1;
}

// Finds the exact edit keyframe needed to decode a visible picture at `at_us` (rel) no earlier
// than `min_us` when `find_start` landed inside an earlier edit's discarded tail. Never moves
// `c->zero_us` backward below `min_us`, except to include a visible picture already on screen at
// `at_us` within the chosen edit when `c->hide` is set.
static int find_edit_front_key(reader_t *r, AVPacket *pkt, int stream, vis_pos_t *vis,
                               int64_t at_us, int64_t min_us, clip_t *c) {
    AVStream *st = r->fmt->streams[stream];
    st->discard = AVDISCARD_DEFAULT;
    int rc = go_near(r, stream, at_us, PION_FFMPEG_UNKNOWN);
    if (rc < 0) {
        return rc;
    }
    opening_t last = {0}, previous = last, chosen = last, cover_key = last;
    int got = 0, cover_has = 0, cover_perm = 0, edit_id = 0, cover_edit = -1, chosen_edit = -1;
    int64_t discarded = AV_NOPTS_VALUE, on = INT64_MIN, next = INT64_MAX, prev_dts = AV_NOPTS_VALUE;
    int64_t pic_us = AV_NOPTS_VALUE, pic_ts = AV_NOPTS_VALUE;
    int64_t cover_us = AV_NOPTS_VALUE, cover_ts = AV_NOPTS_VALUE;
    while ((rc = next_whole(r, pkt)) >= 0) {
        int64_t ts = shown_at(pkt);
        if (pkt->stream_index != stream || ts == AV_NOPTS_VALUE) {
            av_packet_unref(pkt);
            continue;
        }
        int64_t t = rel_us(r, st, ts);
        int64_t dts = pkt->dts;
        int is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        int hidden = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
        int perm = hidden && is_perm_hidden(st, vis, pkt);
        int64_t bound = key_bound(pkt, &discarded);
        int64_t slack = pkt->dts == AV_NOPTS_VALUE ? COPY_SLACK_US : 0;
        if (dts != AV_NOPTS_VALUE && prev_dts != AV_NOPTS_VALUE && dts <= prev_dts) {
            edit_id++;
        }
        if (dts != AV_NOPTS_VALUE) {
            prev_dts = dts;
        }
        if (is_key) {
            previous = last;
            last = opening_of(pkt);
        }
        av_packet_unref(pkt);
        if (perm && cover_has && edit_id == cover_edit && t > cover_us && t <= at_us) {
            cover_perm = 1;
        }
        if (!hidden && last.is) {
            opening_t start = ts < last.ts && previous.is ? previous : last;
            if (c->hide && t < min_us && t <= at_us) {
                if (!cover_has || edit_id != cover_edit || t > cover_us) {
                    cover_key = start;
                    cover_edit = edit_id;
                    cover_us = t;
                    cover_ts = ts;
                    cover_has = 1;
                    cover_perm = 0;
                }
            }
            if (t >= min_us) {
                int nearer = is_key && next == INT64_MAX && got && ts > chosen.ts;
                if (t <= at_us ? t >= on || nearer : on == INT64_MIN && t < next) {
                    chosen = start;
                    chosen_edit = edit_id;
                    pic_us = t;
                    pic_ts = ts;
                    got = 1;
                    if (t <= at_us) {
                        on = t;
                    }
                }
                if (t > at_us && t < next) {
                    next = t;
                }
            }
        }
        int64_t until = got && on == INT64_MIN ? next : at_us;
        if (got && bound != AV_NOPTS_VALUE && rel_us(r, st, bound) > av_sat_add64(until, slack)) {
            break;
        }
    }
    if (rc < 0 && rc != AVERROR_EOF) {
        return rc;
    }
    if (!got || (c->end_us != PION_FFMPEG_UNKNOWN && pic_us >= c->end_us)) {
        return 0;
    }
    if (c->hide && cover_has && !cover_perm && cover_edit == chosen_edit &&
        cover_us < pic_us && pic_us - cover_us <= 100000) {
        chosen = cover_key;
        pic_us = cover_us;
        pic_ts = cover_ts;
    }
    c->whole_start = 0;
    c->start_us = rel_us(r, st, chosen.ts);
    c->seek_us = av_sat_sub64(c->start_us, COPY_MARGIN_US);
    c->key = chosen;
    if (c->hide) {
        int64_t z = pic_us;
        if (av_rescale_q(clamp_us(av_sat_add64(z, r->start_us)), US, st->time_base) < pic_ts && z < FAR_US / 2) {
            z++;
        }
        c->zero_us = z > c->start_us ? z : c->start_us;
    } else {
        c->zero_us = c->start_us;
    }
    return 1;
}

// A picture of a video as its file has it, in input ticks.
typedef struct {
    int64_t ts, dts, pos;
    int64_t lasts;  // as FFmpeg says: no measure in an MP4 with B-pictures, whose versions differ on that
    int64_t begins; // when its piece of the edit list does, or the first one of that which came; AV_NOPTS_VALUE = not known
    int is_key, hidden;
    int piece; // the how manieth of those that came
    int needs; // the keyframe that it is decoded with, by its place among the pictures; -1 = that did not come
} picture_t;

// The pictures of a video around the beginning of a clip, in the order they are decoded.
typedef struct {
    picture_t *at;
    int n, cap;
    int key, key_before; // the last keyframe, and the one before it in its piece; -1 = none
    int64_t known;       // all came that are shown up to then
    int64_t over;        // the video is over then, if its file says so, ...
    int64_t pause;       // ... or so much earlier: FFmpeg's length of an MP4 has the wait before the first piece, or it has not
    int more;            // it goes on behind these
    int mov, reorders;   // in an MP4; and there some are shown in another order than they are decoded
    int pieces;          // its edit list may put several together, ...
    int64_t apart;       // ... each of which begins so long before its first shown picture is decoded
    span_t *list;        // and these are they,
    int n_list;          // if that is known
    int64_t begins;      // the last one that came does then; AV_NOPTS_VALUE = it showed nothing yet
    int64_t first;       // the earliest picture that it showed so far; INT64_MAX = none
    int64_t tail;        // the first hidden picture behind those that it showed; INT64_MAX = none yet, INT64_MIN = it showed none
    int64_t after;       // another one begins then, behind all these; INT64_MAX = none that is known
} pictures_t;

// What is asked of them, in the same ticks.
typedef struct {
    int64_t from, zero, end; // of the clip: where the caller cut it, where it begins, where it ends
    int64_t least, brief, slack; // how long 1 ms, COPY_BRIEF_US and COPY_SLACK_US are
} marks_t;

// How a video of a clip begins where the output hides all that lies before the clip's beginning.
typedef struct {
    opening_t key; // with this one, if any will do
    int64_t on;    // the picture that is on at the beginning since before, or comes a little later though something lies before that, ...
    int64_t left;  // ... and how long it is from there on; 0 = there is none
    int shows;     // whether the video shows anything in the clip; 2 = it does, but none of its pictures comes there
    rest_t rest;   // what was read for that need not be read again
} part_t;

// A piece of an edit list begins with a keyframe that is decoded, or lies, no later than the end of the piece before. Or else
// behind that one's hidden pictures: it shows none itself that comes later than those.
static int add_picture(pictures_t *s, const AVPacket *pkt) {
    if (s->n == s->cap) {
        int cap = s->cap == 0 ? 256 : s->cap * 2;
        picture_t *more = s->cap > INT_MAX / 2 ? NULL : realloc(s->at, (size_t)cap * sizeof(*more));
        if (more == NULL) {
            return AVERROR(ENOMEM);
        }
        s->at = more;
        s->cap = cap;
    }
    const picture_t *last = s->n > 0 ? &s->at[s->n - 1] : NULL;
    picture_t *p = &s->at[s->n];
    *p = (picture_t){.ts = shown_at(pkt), .dts = pkt->dts, .pos = pkt->pos, .lasts = FFMAX(pkt->duration, 0), .begins = AV_NOPTS_VALUE,
                     .is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0, .hidden = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0,
                     .piece = last == NULL ? 0 : last->piece};
    const int asks = s->pieces && last != NULL && p->dts != AV_NOPTS_VALUE && last->dts != AV_NOPTS_VALUE;
    const int back = asks && p->is_key && (p->dts < last->dts || p->pos <= last->pos || (p->dts == last->dts && p->hidden && s->tail != INT64_MIN));
    const int behind = asks && !back && !p->hidden && p->ts > s->tail && s->tail != INT64_MIN;
    if (p->is_key) {
        s->key_before = s->key;
        s->key = s->n;
    }
    if (back || behind) { // it began with the last keyframe, or with this picture if none came yet
        for (int i = s->key < 0 ? s->n : s->key; i <= s->n; i++) {
            s->at[i].piece++;
        }
        s->key_before = -1;
        s->begins = AV_NOPTS_VALUE;
        s->first = INT64_MAX;
        s->tail = INT64_MIN;
    }
    if (p->hidden) {
        s->tail = s->tail == INT64_MIN || p->ts < s->first ? s->tail : FFMIN(s->tail, p->ts); // else it still belongs to the beginning
    } else {
        s->first = FFMIN(s->first, p->ts);
        s->tail = s->tail == INT64_MIN ? INT64_MAX : s->tail;
        s->begins = s->begins == AV_NOPTS_VALUE && s->apart != AV_NOPTS_VALUE ? av_sat_sub64(p->dts, s->apart) : s->begins;
        p->begins = s->begins;
    }
    p->needs = s->key >= 0 && p->ts < s->at[s->key].ts ? s->key_before : s->key; // a B-picture needs the keyframe before
    s->reorders |= s->mov && p->dts != AV_NOPTS_VALUE && p->dts != p->ts;
    s->n++;
    return 0;
}

// When the picture `on` is over: it is on until the next one is shown. In an MP4 its piece of the edit list may end before
// that. Where pictures are reordered FFmpeg goes on then, with hidden ones, to the second keyframe that lasts until that end or
// longer, or the film itself ends with it. Those shown before the second one, but decoded behind it, are missing, so the first
// one tells. Where none are reordered the packet says how long its picture lasts: before FFmpeg 8.0 through a pause too, since
// then beyond the piece's end. Where there are no pieces nothing but the next picture tells: how long the packet lasts is what
// the writer of the file put there.
static int64_t over_at(const pictures_t *s, int on) {
    const picture_t *p = &s->at[on];
    const int64_t lasts = p->lasts > 0 ? av_sat_add64(p->ts, p->lasts) : INT64_MAX;
    int64_t next = INT64_MAX, after = s->after; // when the next one of its piece is shown, and when another piece begins
    const int start = FFMAX(p->needs, 0);
    int last = start, key = start; // of its piece: the last picture that came, and the last keyframe before that
    for (int i = start; i < s->n; i++) {
        const picture_t *q = &s->at[i];
        if (q->piece == p->piece) {
            key = s->at[last].is_key ? last : key;
            last = i;
        }
        if (q->ts > p->ts && q->piece == p->piece && (!q->hidden || s->reorders || !s->pieces)) {
            next = FFMIN(next, q->ts);
        } else if (q->ts > p->ts && q->piece != p->piece && !q->hidden) { // whose first picture may be shown a little later
            after = FFMIN(after, q->begins == AV_NOPTS_VALUE ? q->ts : av_clip64(q->begins, p->ts, q->ts));
        }
    }
    if (s->reorders && last > key && s->at[last].is_key && s->at[last].hidden) {
        const int64_t end = av_sat_add64(s->at[key].ts, av_sat_sub64(s->at[key + 1].dts, s->at[key].dts));
        next = end > p->ts ? FFMIN(next, end) : next;
    }
    int64_t over = FFMIN(next, after);
    for (int i = 0; i < s->n_list; i++) {
        over = p->begins >= s->list[i].begins - 1 && p->begins < s->list[i].ends - 1 ? FFMIN(over, s->list[i].ends) : over;
    }
    if (s->pieces && (s->reorders ? next == INT64_MAX && after != INT64_MAX : LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(62, 0, 0) || over == INT64_MAX)) {
        over = FFMIN(over, lasts);
    }
    if (s->mov && !s->reorders && !s->more && s->over > p->ts) {
        over = FFMIN(over, s->over);
    }
    const int64_t end = s->over == AV_NOPTS_VALUE || av_sat_sub64(s->over, s->pause) <= p->ts ? s->over : s->over - s->pause;
    return over != INT64_MAX || s->more ? over : FFMAX(lasts == INT64_MAX ? p->ts : lasts, end);
}

// Whether a copy that begins with the keyframe `key` shows from the clip's beginning on what the film shows there, or from
// later on if there is no picture `on`. What is shown before `cut` may not lie in the file. -1 = that is not known yet.
// `first`: the one that is shown first then. It has to come at once if anything lies before the beginning, as FFmpeg takes it,
// and all behind it, for that early.
static int opens(const pictures_t *s, int key, int on, int64_t cut, const marks_t *w, int all, int *first) {
    int64_t seen = INT64_MAX, bare = INT64_MAX, tail = INT64_MAX; // the first one that is shown there, and the first hidden one
    *first = -1;
    for (int i = key; i < s->n; i++) {
        const picture_t *p = &s->at[i];
        tail = p->piece != s->at[FFMAX(i - 1, key)].piece ? INT64_MAX : tail; // a copy leaves out how a piece ends
        if (p->needs < key) {
            continue; // as well as what it cannot decode
        }
        if (p->hidden) {
            tail = p->ts >= w->zero ? FFMIN(tail, p->ts) : tail;
            continue;
        }
        if (p->ts < cut) {
            return 0;
        }
        bare = FFMIN(bare, tail);
        if (p->ts >= w->zero && p->ts < seen) {
            seen = p->ts;
            *first = i;
        }
    }
    if (on >= 0 && s->at[on].needs >= key) {
        *first = on;
        return 1;
    }
    const int soon = s->at[key].ts >= w->zero || seen <= av_sat_add64(w->zero, w->brief);
    return all || seen <= s->known ? soon && seen < bare && seen < w->end : -1;
}

// Finds out from the pictures that came how the clip begins. With `all` no more come; else 0 = that is not known yet.
static int tell_part(const pictures_t *s, const marks_t *w, int all, part_t *out) {
    int on = -1, next = -1, piece = INT_MAX; // that plays when the clip begins: what a later one shows as early FFmpeg only takes for that
    int64_t cut = INT64_MIN, left = 0;       // what is shown before that is over where the caller cut
    // Nobody sees what comes before the first keyframe. But an MP4 may not name each picture that is one: where it names none up to
    // the end, all counts.
    int first_key = -1;
    *out = (part_t){0};
    for (int i = 0; i < s->n && first_key < 0; i++) {
        first_key = s->at[i].is_key && (!s->mov || s->at[i].ts < w->end) ? 0 : -1;
    }
    for (int i = 0; i < s->n; i++) {
        const picture_t *p = &s->at[i];
        const int seen = !p->hidden && p->needs >= first_key;
        piece = seen && p->ts >= av_sat_add64(w->zero, w->brief) && p->ts < w->end ? FFMIN(piece, p->piece) : piece;
        cut = !p->hidden && p->ts <= w->from ? FFMAX(cut, p->ts) : cut;
    }
    for (int i = 0; i < s->n; i++) {
        const picture_t *p = &s->at[i];
        if (!p->hidden && p->needs >= first_key && p->piece <= piece && p->ts >= w->zero && p->ts < w->end) {
            next = next < 0 || p->ts < s->at[next].ts ? i : next;
        }
    }
    if (!all && s->known < (next < 0 ? w->end : s->at[next].ts)) {
        return 0;
    }
    for (int i = 0, last = -1; i < s->n; i++) { // the last one of a piece that is shown before the clip begins may be on then
        const picture_t *p = &s->at[i];
        last = !p->hidden && p->needs >= first_key && p->ts < w->zero && (last < 0 || p->ts >= s->at[last].ts) ? i : last;
        if (last >= 0 && (i == s->n - 1 || s->at[i + 1].piece != p->piece)) {
            const picture_t *q = &s->at[last];
            const int64_t over = over_at(s, last);
            const int64_t its = over == INT64_MAX && w->end == INT64_MAX ? FFMAX(av_sat_sub64(av_sat_add64(q->ts, q->lasts), w->zero), w->least + 1)
                                                                        : av_sat_sub64(FFMIN(over, w->end), w->zero);
            cut += cut == q->ts && over <= w->from;
            if (its > w->least && q->piece <= piece && (on < 0 || q->ts >= s->at[on].ts)) {
                on = last;
                left = its;
            }
            last = -1;
        }
    }
    out->shows = on >= 0 || next >= 0;
    if (!out->shows || first_key < 0) {
        return !out->shows;
    }
    int key = s->at[on >= 0 ? on : next].needs, then = next < 0 ? -1 : s->at[next].needs, first = -1;
    // What another piece shows behind that picture cannot follow it where that one begins hidden: FFmpeg goes to the last
    // keyframe before the beginning, and that is the hidden one then.
    if (on >= 0 && next >= 0 && s->at[next].piece != s->at[on].piece && s->at[then].hidden && s->at[then].ts < w->zero) {
        on = -1;
        key = then;
    }
    for (; key < s->n; key++) {
        const picture_t *p = &s->at[key];
        int does = p->is_key ? opens(s, key, on, cut, w, all, &first) : 0;
        if (does != 0) {
            out->key = (opening_t){.ts = p->ts, .dts = p->dts, .pos = p->pos, .hidden = p->hidden, .is = does > 0};
            if (does > 0 && p->ts < w->zero) {
                out->on = s->at[first].ts;
                out->left = first == on ? left : av_sat_sub64(av_sat_add64(out->on, s->at[first].lasts), w->zero);
            }
            return does > 0;
        }
    }
    return 0;
}

// Another stream, while a video is read by itself.
typedef struct {
    enum AVDiscard was;
    int64_t read_us; // see `is_past`
} side_t;

// All that were known before. Some files name a stream only once its first packet comes: the others are none of these.
typedef struct {
    side_t *at;
    int n;
} sides_t;

// Reads on until it is known how `st` begins, or no more of it can tell.
static int read_part(reader_t *r, AVPacket *pkt, AVStream *st, const marks_t *w, int64_t zero_us, const sides_t *sides,
                     int (*is_over)(void *), void *of, pictures_t *s, part_t *out) {
    int64_t far_us = av_sat_add64(zero_us, COPY_SLACK_US), seen = INT64_MAX;
    lag_t lag = lag_of(r, st, zero_us, w->end, NULL);
    rest_t rest = {0};
    int rc = 0, settled = 0;
    s->n = s->more = s->reorders = 0;
    s->key = s->key_before = -1;
    s->known = s->tail = INT64_MIN;
    s->begins = AV_NOPTS_VALUE;
    s->first = INT64_MAX;
    s->after = INT64_MAX;
    for (int over = 0; !settled && !over;) {
        rc = is_over != NULL && is_over(of) ? AVERROR_EXIT : next_whole(r, pkt);
        if (rc < 0) {
            break;
        }
        const AVStream *its = r->fmt->streams[pkt->stream_index];
        const int64_t ts = shown_at(pkt), dts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : ts;
        const int hidden = its->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
        if (its != st) { // where that goes on, the next one of `st` is far or there is none
            over = its->index < sides->n && dts != AV_NOPTS_VALUE && !hidden &&
                   is_past(&sides->at[its->index].read_us, rel_us(r, its, dts), far_us) && !lags(&lag, pkt->pos);
            const AVIndexEntry *last = over && s->n > 0 ? avformat_index_get_entry(st, avformat_index_get_entries_count(st) - 1) : NULL;
            s->more = last != NULL && last->timestamp > s->at[s->n - 1].ts;
        } else if (ts != AV_NOPTS_VALUE) {
            fix_duration(st, pkt);
            lag_less(&lag, st, pkt);
            far_us = s->n == 0 ? FFMAX(far_us, rel_us(r, st, ts) + COPY_SLACK_US) : far_us;
            rest = s->n > 0 && pkt->dts != AV_NOPTS_VALUE ? (rest_t){.pos = s->at[s->n - 1].pos, .until = pkt->dts} : rest;
            const int key = s->key;
            rc = add_picture(s, pkt);
            if (rc >= 0 && s->begins != AV_NOPTS_VALUE && s->begins >= w->end) { // FFmpeg shows some up to three pictures before they are due
                s->after = s->begins;
                s->n--;
                s->key = key;
                over = 1;
            } else if (rc >= 0 && !hidden) {
                s->known = FFMAX(s->known, pkt->dts == AV_NOPTS_VALUE ? av_sat_sub64(ts, w->slack) : FFMIN(ts, dts));
                seen = ts >= w->zero ? FFMIN(seen, ts) : seen;
                settled = s->known >= w->zero && tell_part(s, w, 0, out);
                over = seen != INT64_MAX && s->known > av_sat_add64(seen, w->slack); // so long no keyframe came with which it could begin
            }
            s->more = over;
        }
        av_packet_unref(pkt);
        if (rc < 0) {
            break;
        }
    }
    if (!settled && (rc >= 0 || rc == AVERROR_EOF)) {
        tell_part(s, w, 1, out);
    }
    int ends = 0;
#if !defined(__EMSCRIPTEN__) // where a film that breaks off is not told from one that is over
    ends = rc == AVERROR_EOF && !breaks_off(r, PION_FFMPEG_UNKNOWN);
#endif
    rest = ends && s->n > 0 ? (rest_t){.pos = s->at[s->n - 1].pos, .until = INT64_MAX} : rest;
    rest.none = !out->shows && (rc >= 0 || ends);
    out->rest = rest;
    return rc == AVERROR_EOF ? 0 : rc;
}

// Goes to the last keyframe of `st` that a Matroska file shows by `at_us` (rel), or to its first one. A jump to the last entry
// of a stream has FFmpeg read on to the end of the file, so another stream has to lead the way there. 1, 0 = the index has
// nothing of it, or an error.
static int go_by_index(reader_t *r, AVStream *st, int64_t at_us) {
    load_index(r, at_us);
    const int n = is_cued(r, st) ? avformat_index_get_entries_count(st) : 0;
    if (n == 0) {
        return 0;
    }
    const int i = FFMAX(av_index_search_timestamp(st, ticks_at(r, st, at_us), AVSEEK_FLAG_BACKWARD), 0);
    const AVIndexEntry its = *avformat_index_get_entry(st, i);
    AVStream *lead = st;
    int64_t to = its.timestamp, pos = -1;
    for (unsigned k = 0; i == n - 1 && k < r->fmt->nb_streams; k++) {
        AVStream *other = r->fmt->streams[k];
        for (int j = avformat_index_get_entries_count(other) - 2;
             other->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE && !is_data_type(other->codecpar->codec_type) && j >= 0;
             j--) {
            const AVIndexEntry *e = avformat_index_get_entry(other, j);
            if (e->pos <= its.pos && av_compare_ts(e->timestamp, other->time_base, its.timestamp, st->time_base) <= 0) {
                lead = e->pos > pos ? other : lead;
                to = e->pos > pos ? e->timestamp : to;
                pos = FFMAX(pos, e->pos);
                break;
            }
        }
    }
    forget_end(r);
    COUNT_SEEK();
    const int rc = avformat_seek_file(r->fmt, lead->index, INT64_MIN, to, to, 0);
    return rc < 0 ? rc : 1;
}

// The keyframe before the entry `at` of an index, or its first entry.
static int key_before(const AVStream *st, int at) {
    for (at--; at > 0 && (avformat_index_get_entry((AVStream *)(uintptr_t)st, at)->flags & AVINDEX_KEYFRAME) == 0; at--) {}
    return FFMAX(at, 0);
}

// The entry of an MP4's index, a keyframe, from which on a video has to be read for what it shows from `zero` on. Where its
// edit list puts several pieces together their times go back and forth, so all are looked at, and the end of the one before may
// still be shown.
static int part_entry(AVStream *st, int64_t zero, int pieces) {
    int at = pieces ? 0 : av_index_search_timestamp(st, zero, AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY);
    for (int i = 0, n = pieces ? avformat_index_get_entries_count(st) : 0; i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        at = (e->flags & AVINDEX_DISCARD_FRAME) == 0 ? i : at;
        if (at == i && e->timestamp >= zero) {
            break;
        }
    }
    at = key_before(st, FFMAX(at, 0) + 1);
    return pieces ? key_before(st, at) : at;
}

// Goes to that entry, or to somewhat before it. FFmpeg looks for it by time, and so only finds it with one that all behind it
// are later than.
static int go_to_entry(reader_t *r, AVStream *st, int at, int pieces) {
    const int n = avformat_index_get_entries_count(st);
    int64_t least = INT64_MAX / 2, to = least;
    for (int i = pieces ? n - 1 : at + 1; pieces ? i > at : i < n && to == INT64_MAX / 2; i += pieces ? -1 : 1) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        least = FFMIN(least, e->timestamp);
        to = (e->flags & AVINDEX_KEYFRAME) != 0 ? least - 1 : to;
    }
    r->goes_by = NOT_ASKED;
    before_seek(r);
    r->goes_by = av_find_default_stream_index(r->fmt);
    forget_end(r);
    COUNT_SEEK();
    to = at == 0 ? INT64_MIN / 2 : to;
    return avformat_seek_file(r->fmt, st->index, INT64_MIN, to, to, 0);
}

// Whether the packets of an MP4 have the times of its edit list: FFmpeg leaves out a piece in which no picture begins, and all
// the others are earlier then. A piece begins with the first one that is shown behind a hidden keyframe, or where the times go
// back.
static int is_timed_by(AVStream *st, const span_t *list, int n, int64_t apart) {
    int64_t before = INT64_MIN;
    int k = 0, begun = 0, another = 1;
    for (int i = 0, all = n > 0 ? avformat_index_get_entries_count(st) : 0; i < all; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        const int hides = (e->flags & AVINDEX_DISCARD_FRAME) != 0;
        if (!hides && (another || e->timestamp <= before)) {
            const int64_t begins = av_sat_sub64(e->timestamp, apart);
            while (k < n && list[k].begins < av_sat_sub64(begins, 1)) {
                k++;
            }
            if (k == n || list[k].begins > av_sat_add64(begins, 1)) {
                return 0;
            }
            begun++;
        }
        another = hides && (another || (e->flags & AVINDEX_KEYFRAME) != 0);
        before = e->timestamp;
    }
    return begun > (n > 1);
}

// Whether by the edit list some piece plays in a clip for longer than a moment. One may name more than the video has: players
// hold the nearest picture there.
static int list_plays(const span_t *list, int n, const marks_t *w) {
    const int64_t all_of_it = av_sat_sub64(av_sat_sub64(w->end, w->zero), w->least);
    const int64_t brief = FFMAX(FFMIN(w->brief, all_of_it), 0);
    int does = 0;
    for (int i = 0; i < n; i++) {
        does |= FFMIN(list[i].ends, w->end) > av_sat_add64(FFMAX(list[i].begins, w->zero), brief);
    }
    return does;
}

// Whether something of an MP4's video is on in a clip though none of its pictures came. By FFmpeg one that was shown before
// stays on until it shows another one, wherever its times put that; and by the edit list, from which those can be far off, a
// piece plays there. They need not mean the same picture: rather an error than nothing.
static int is_missed(AVStream *st, const span_t *list, int n, const marks_t *w) {
    int before = 0;
    for (int i = 0, all = n > 0 ? avformat_index_get_entries_count(st) : 0; i < all && !before; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        before = (e->flags & AVINDEX_DISCARD_FRAME) == 0 && e->timestamp < w->zero;
    }
    return before && list_plays(list, n, w);
}

// Finds how a video of a clip begins from `zero_us` (rel) on, and whether it shows anything there up to `end_us`. What comes
// before lies in the file, though nobody sees it: so nothing may that is over by `from_us`, where the caller cut (UNKNOWN: all
// may stay). The video is read by itself for that, and the reader has to go elsewhere afterwards.
static int find_part(reader_t *r, AVPacket *pkt, int stream, int64_t from_us, int64_t zero_us, int64_t end_us, int (*is_over)(void *),
                     void *of, part_t *out) {
    AVStream *st = r->fmt->streams[stream];
    pictures_t s = {.mov = is_container(r, "mov"), .over = AV_NOPTS_VALUE};
    const int listed = avformat_index_get_entries_count(st);
    *out = (part_t){.rest.none = s.mov && listed == 0 && mov_lists_all(r)};
    if (out->rest.none) { // not one picture in the whole film
        return 0;
    }
    const sides_t sides = {.at = malloc(r->fmt->nb_streams * sizeof(*sides.at)), .n = (int)r->fmt->nb_streams};
    if (sides.at == NULL) {
        return AVERROR(ENOMEM);
    }
    const marks_t w = {.from = from_us == PION_FFMPEG_UNKNOWN ? INT64_MIN : ticks_at(r, st, FFMIN(from_us, zero_us)),
                       .zero = ticks_at(r, st, zero_us),
                       .end = end_us == PION_FFMPEG_UNKNOWN ? INT64_MAX : ticks_at(r, st, end_us - 1000), // both may be rounded
                       .least = av_rescale_q(1000, US, st->time_base),
                       .brief = av_rescale_q(COPY_BRIEF_US, US, st->time_base),
                       .slack = av_rescale_q(COPY_SLACK_US, US, st->time_base)};
    if (s.mov && st->start_time != AV_NOPTS_VALUE && st->duration > 0) {
        s.over = av_sat_add64(st->start_time, st->duration);
        s.pause = FFMAX(st->start_time, 0);
    }
    // Whether the others need not tell how far it was read. Where nothing is listed yet they have to: a short film in fragments
    // looks as whole.
    const int whole = s.mov && is_indexed(r) && listed > 0;
    int n_list = 0;
    const int many = s.mov ? mov_edits(r, st, &s.list, &n_list) : 0;
    const int64_t vis0_ts = s.mov ? first_vis_index_ts(st) : AV_NOPTS_VALUE;
    s.pieces = many > 0 || (many < 0 && whole); // of a fragmented one FFmpeg knows none
    s.apart = vis0_ts == AV_NOPTS_VALUE || st->start_time == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : av_sat_sub64(vis0_ts, st->start_time);
    s.n_list = whole && s.apart != AV_NOPTS_VALUE && is_timed_by(st, s.list, n_list, s.apart) ? n_list : 0;
    for (int i = 0; i < sides.n; i++) {
        sides.at[i].was = r->fmt->streams[i]->discard;
        r->fmt->streams[i]->discard = whole ? AVDISCARD_ALL : sides.at[i].was;
    }
    st->discard = AVDISCARD_DEFAULT;
    const int cues = is_container(r, "matroska");
    int rc = 0, at = whole ? part_entry(st, w.zero, s.pieces) : 0;
    // FFmpeg goes to an MP4 by when pictures are decoded, which may be long before they are shown.
    for (int64_t back = 0;; back = back == 0 ? COPY_MARGIN_US : FFMIN(back, FAR_US / 4) * 4) {
        const int64_t at_us = av_sat_sub64(zero_us, back);
        s.n = 0;
        for (int i = 0; i < sides.n; i++) {
            sides.at[i].read_us = PION_FFMPEG_UNKNOWN;
        }
        rc = cues ? go_by_index(r, st, at_us) : whole ? go_to_entry(r, st, at, s.pieces) : 0;
        s.over = cues && rc >= 0 ? noted_end(st) : s.over;
        if (cues && rc >= 0 && s.over != AV_NOPTS_VALUE && s.over <= w.zero) {
            rc = 0;
            break;
        }
        if (rc == 0 && !whole) {
            const lag_t lag = lag_of(r, st, zero_us, w.end, NULL);
            r->alone = lag.came < lag.over ? 2 : 1; // of a Matroska file without an index
            rc = go_near(r, stream, at_us, PION_FFMPEG_UNKNOWN);
            r->alone = 0;
#if !defined(__EMSCRIPTEN__)
            out->rest.none = rc == AVERROR_EOF && !breaks_off(r, PION_FFMPEG_UNKNOWN); // as in `read_part`
#endif
        }
        rc = rc < 0 ? rc : read_part(r, pkt, st, &w, zero_us, &sides, is_over, of, &s, out);
        int before = 0; // whether it came what is on at the beginning, or that nothing can be
        for (int i = 0; i < s.n && !before; i++) {
            before = !s.at[i].hidden && s.at[i].needs >= 0 && s.at[i].ts <= w.zero;
        }
        const AVIndexEntry *first = avformat_index_get_entry(st, 0);
        before |= s.n > 0 && first != NULL && first->pos == s.at[0].pos && first->timestamp == s.at[0].dts;
        if (rc < 0 || !s.mov || before || (whole ? at == 0 : at_us <= 0)) {
            break;
        }
        at = key_before(st, at);
    }
    for (int i = 0; i < sides.n; i++) {
        r->fmt->streams[i]->discard = sides.at[i].was;
    }
    out->shows = out->shows == 0 && whole && is_missed(st, s.list, n_list, &w) ? 2 : out->shows;
    free(sides.at);
    free(s.list);
    free(s.at);
    out->rest.none &= !out->shows;
    return rc == AVERROR_EOF ? 0 : rc;
}

// The same as `read_entry` for the keyframe with which a video begins, in any film.
static int64_t read_from(const reader_t *r, AVStream *st, const opening_t *o) {
    if (!is_container(r, "mov")) {
        const int64_t at_us = rel_us(r, st, o->ts);
        return FFMIN(at_us - COPY_MARGIN_US, is_container(r, "matroska") && o->pos >= 0 ? read_place(r, o->pos, at_us) : at_us);
    }
    int i = avformat_index_get_entries_count(st) - 1;
    for (; i >= 0; i--) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (e->pos == o->pos && e->timestamp == o->dts) {
            break;
        }
    }
    return read_entry(r, st, i);
}

// When an MP4/MOV cut would show permanently-hidden frames at the very beginning of an MP4/MOV
// output (either because the opening keyframe itself is hidden by the source's edit list, or
// because `c->zero_us` landed inside an earlier edit's discarded tail, or because a following
// edit's keyframe supersedes the opening edit at `c->zero_us`), adjusts the start/zero so the
// output MP4's edit list hides them cleanly.
// `tc_mode`: 0 = Remuxer, 1 = Transcoder plain, 2 = Transcoder hide_before_start.
static int hide_front_edit(reader_t *r, AVPacket *pkt, int stream, int64_t req_us, int tc_mode, int has_sound, clip_t *c) {
    if (!is_container(r, "mov")) {
        return 0;
    }
    AVStream *st = r->fmt->streams[stream];
    vis_pos_t vis = {0};
    int tried_find = 0, checking_sup = 0, had_cover = 0, took_over = 0, ret = 0;
    int64_t vis0_ts = first_vis_index_ts(st);
    clip_t sup_saved = *c;
    int64_t floor_us = c->zero_us;
    for (int pass = 0; pass < 4; pass++) {
        st->discard = AVDISCARD_DEFAULT;
        int64_t seek = tc_mode && !c->key.is ? (tc_mode == 2 ? req_us : c->start_us) : c->seek_us;
        int rc = go_near(r, stream, seek, PION_FFMPEG_UNKNOWN);
        if (rc < 0) {
            ret = rc;
            goto out;
        }
        int begun = 0, front_perm = 0, got_vis = 0, got_shown = 0, crossed = 0;
        int sup_perm = 0;
        opening_t key = {0}, sup = {0};
        edit_t edit = NO_EDIT;
        int64_t prev_dts = AV_NOPTS_VALUE;
        int64_t min_vis_ts = INT64_MAX, min_vis_us = INT64_MAX;
        int64_t min_shown_ts = INT64_MAX, min_perm_ts = INT64_MAX;
        int64_t cover_vis_us = AV_NOPTS_VALUE;
        int64_t zero_ts = av_rescale_q(clamp_us(av_sat_add64(c->zero_us, r->start_us)), US, st->time_base);
        while ((rc = next_whole(r, pkt)) >= 0) {
            if (pkt->stream_index != stream) {
                av_packet_unref(pkt);
                continue;
            }
            int64_t ts = shown_at(pkt);
            int64_t dts = pkt->dts;
            int64_t t = ts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : rel_us(r, st, ts);
            int64_t dts_us = dts == AV_NOPTS_VALUE ? t : rel_us(r, st, dts);
            int is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            int hidden = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
            int perm = hidden && is_perm_hidden(st, &vis, pkt);
            fix_duration(st, pkt);
            int64_t end_t = t == PION_FFMPEG_UNKNOWN ? PION_FFMPEG_UNKNOWN : av_sat_add64(t, near_us(pkt->duration, st->time_base));
            int starts = !begun && ts != AV_NOPTS_VALUE &&
                         (tc_mode && !c->key.is
                              ? is_key && (tc_mode == 2 || c->whole_start || starts_near(av_sat_sub64(t, c->start_us), hidden, c->hidden_start))
                              : starts_clip(c, pkt, t));
            const opening_t came = opening_of(pkt);
            find_entry(&edit, st, pkt);
            av_packet_unref(pkt);
            if (!begun) {
                // In Transcoder plain mode, `copy_packet` ends video once `dts >= end_us`, so a keyframe
                // past `end_us` emits no video at all (no hidden frames in front). Hidden packets do not end it:
                // they may be the end of one edit, and the next one begins in the clip.
                if (tc_mode == 1 && !c->key.is && c->end_us != PION_FFMPEG_UNKNOWN && !hidden &&
                    dts_us != PION_FFMPEG_UNKNOWN && dts_us >= c->end_us) {
                    break;
                }
                if (!starts) {
                    continue;
                }
                begun = 1;
                key = came;
                prev_dts = dts;
                if (tc_mode == 1 && !c->whole_start && hidden) {
                    c->key = came; // the copy begins with this very one, hidden, and shows from the first picture on that needs it
                }
                if (ts >= zero_ts) {
                    if (perm) {
                        front_perm = 1;
                        min_perm_ts = FFMIN(min_perm_ts, ts);
                    } else {
                        got_shown = 1;
                        min_shown_ts = ts;
                        if (!hidden) {
                            min_vis_ts = ts;
                            min_vis_us = t;
                            got_vis = 1;
                        }
                    }
                } else if (!hidden && end_t != PION_FFMPEG_UNKNOWN && end_t > c->zero_us) {
                    cover_vis_us = t;
                }
                continue;
            }
            // Non-increasing dts marks the start of the next edit in the MOV index.
            if (dts != AV_NOPTS_VALUE && prev_dts != AV_NOPTS_VALUE && dts <= prev_dts) {
                crossed = 1;
                if (is_key && ts != AV_NOPTS_VALUE && ts <= zero_ts && prev_dts < zero_ts) {
                    sup = came;
                    sup_perm = perm;
                }
                // When the opening edit began at a discarded keyframe shown past `zero_ts`, check
                // if a later edit emits a permanently-hidden frame earlier in PTS than `min_shown_ts`
                // (mirroring Transcoder plain's `s->passed` filter so dropped pre-key packets are skipped).
                if (key.hidden && got_shown && !got_vis && !front_perm && min_shown_ts > zero_ts) {
                    int passed = tc_mode != 1;
                    if (ts != AV_NOPTS_VALUE && ts > key.ts) {
                        passed = 1;
                    }
                    if (perm && ts != AV_NOPTS_VALUE && ts >= zero_ts && ts < min_shown_ts &&
                        (passed || ts >= key.ts)) {
                        front_perm = 1;
                        min_perm_ts = FFMIN(min_perm_ts, ts);
                        break;
                    }
                    int64_t scan_end = c->end_us != PION_FFMPEG_UNKNOWN ? av_sat_add64(c->end_us, COPY_SLACK_US) : PION_FFMPEG_UNKNOWN;
                    while ((rc = next_whole(r, pkt)) >= 0) {
                        if (pkt->stream_index != stream) {
                            av_packet_unref(pkt);
                            continue;
                        }
                        int64_t sts = shown_at(pkt);
                        int64_t sdts = pkt->dts;
                        int sperm = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0 && is_perm_hidden(st, &vis, pkt);
                        find_entry(&edit, st, pkt);
                        av_packet_unref(pkt);
                        if (sts != AV_NOPTS_VALUE && sts > key.ts) {
                            passed = 1;
                        }
                        if (sperm && sts != AV_NOPTS_VALUE && sts >= zero_ts && sts < min_shown_ts &&
                            (passed || sts >= key.ts)) {
                            front_perm = 1;
                            min_perm_ts = FFMIN(min_perm_ts, sts);
                            break;
                        }
                        if (scan_end != PION_FFMPEG_UNKNOWN && sdts != AV_NOPTS_VALUE && rel_us(r, st, sdts) >= scan_end &&
                            sts != AV_NOPTS_VALUE && sts >= min_shown_ts && !is_due(r, st, &edit, vis0_ts, c->end_us)) {
                            break;
                        }
                    }
                }
                break;
            }
            if (dts != AV_NOPTS_VALUE) {
                prev_dts = dts;
            }
            if (ts == AV_NOPTS_VALUE || ts < key.ts) {
                continue;
            }
            if (ts >= zero_ts) {
                if (perm) {
                    min_perm_ts = FFMIN(min_perm_ts, ts);
                    if (!got_shown || ts < min_shown_ts) {
                        front_perm = 1;
                    }
                } else {
                    got_shown = 1;
                    if (ts < min_shown_ts) {
                        min_shown_ts = ts;
                    }
                    if (!hidden && ts < min_vis_ts) {
                        min_vis_ts = ts;
                        min_vis_us = t;
                        got_vis = 1;
                    }
                }
            } else if (!hidden && end_t != PION_FFMPEG_UNKNOWN && end_t > c->zero_us &&
                       (cover_vis_us == AV_NOPTS_VALUE || t > cover_vis_us)) {
                cover_vis_us = t;
            }
            if (!front_perm && got_shown && (got_vis || !c->key.is || !key.hidden) && dts_us != PION_FFMPEG_UNKNOWN &&
                dts_us > rel_us(r, st, min_shown_ts)) {
                break;
            }
            if (front_perm && got_vis && dts_us != PION_FFMPEG_UNKNOWN && dts_us > min_vis_us) {
                break;
            }
            if (c->end_us != PION_FFMPEG_UNKNOWN && dts_us != PION_FFMPEG_UNKNOWN &&
                dts_us >= av_sat_add64(c->end_us, COPY_SLACK_US) && !is_due(r, st, &edit, vis0_ts, c->end_us)) {
                break;
            }
        }
        if (rc < 0 && rc != AVERROR_EOF) {
            ret = rc;
            goto out;
        }
        if (pass == 0 && !front_perm && !got_shown && crossed && cover_vis_us != AV_NOPTS_VALUE &&
            cover_vis_us < c->zero_us) {
            had_cover = 1;
        }
        // If we speculatively checked a superseding keyframe whose edit actually has no hidden
        // front prefix, keep the original clip untouched so non-front-hidden cuts do not change.
        if (checking_sup) {
            checking_sup = 0;
            if (!front_perm && (!crossed || got_shown)) {
                *c = sup_saved;
                goto out;
            }
        }
        // If a later edit's keyframe supersedes the opening edit at `zero_ts` (its clamped dts
        // stays below `zero_ts`, so `mov_fix_index` will skip the opening edit and begin there),
        // switch cleanly to that edit's keyframe and re-check its front prefix.
        int sup_active = !got_shown || front_perm || (sup_perm && (min_shown_ts > zero_ts || c->hide));
        if (sup.is && sup_active) {
            if (!is_same_key(&c->key, &sup, 0)) {
                int speculative = got_shown && !front_perm && !(sup.ts < key.ts && min_shown_ts > zero_ts);
                if (speculative) {
                    sup_saved = *c;
                    checking_sup = 1;
                }
                c->whole_start = 0;
                c->start_us = rel_us(r, st, sup.ts);
                c->seek_us = av_sat_sub64(c->start_us, COPY_MARGIN_US);
                c->key = sup;
                took_over = 1;
                c->zero_us = FFMAX(c->zero_us, c->start_us);
                continue;
            }
        }
        int dead_tail = key.hidden && !got_vis && crossed == (tc_mode != 1);
        // The unseen keyframe of a plain cut stays unseen where that costs nothing of what was asked for.
        int unseen = took_over || (c->key.is && min_vis_us <= req_us);
        int clean_front = (!crossed || got_shown) && !dead_tail &&
                          (!front_perm || (got_shown && min_shown_ts < min_perm_ts)) &&
                          !(unseen && key.hidden && got_vis && min_vis_ts > zero_ts);
        if (clean_front) {
            goto out;
        }
        // Opening edit has no shown picture at `zero_ts` before the edit boundary, or exposes
        // permanently-hidden frames ahead of its visible frames: switch to the edit that actually
        // shows `req_us` (never moving `zero_us` earlier than `floor_us` except to include a
        // visible picture already on screen at `req_us` in the chosen edit in hide mode) and re-check.
        // A keyframe that superseded another one was looked at only to the end of its own edit: where
        // that shows nothing, a later one still may.
        int vis_past_end = got_vis && c->end_us != PION_FFMPEG_UNKNOWN && min_vis_us >= c->end_us;
        if (!tried_find && (!took_over || !got_vis) &&
            ((crossed && !got_shown) || !got_vis || vis_past_end || min_perm_ts == min_vis_ts ||
             (c->hide && min_vis_us > av_sat_add64(req_us, COPY_SLACK_US)) ||
             (has_sound && !c->hide && front_perm && min_vis_us > av_sat_add64(req_us, 50000)))) {
            tried_find = 1;
            int moved = find_edit_front_key(r, pkt, stream, &vis, req_us, floor_us, c);
            if (moved < 0) {
                ret = moved;
                goto out;
            }
            if (moved > 0) {
                took_over = 1;
                continue;
            }
        }
        if (got_vis && (c->end_us == PION_FFMPEG_UNKNOWN || min_vis_us < c->end_us)) {
            if (tc_mode == 2 && has_sound && had_cover && front_perm && min_vis_us > av_sat_add64(req_us, 100000)) {
                ret = PION_FFMPEG_E_EMPTY;
                goto out;
            }
            int64_t ticks = av_rescale_q(clamp_us(av_sat_add64(min_vis_us, r->start_us)), US, st->time_base);
            if (ticks > min_vis_ts && min_vis_us > -FAR_US / 2) {
                min_vis_us--;
            } else if (ticks < min_vis_ts && min_vis_us < FAR_US / 2 &&
                       av_rescale_q(clamp_us(av_sat_add64(min_vis_us + 1, r->start_us)), US, st->time_base) == min_vis_ts) {
                min_vis_us++;
            }
            if (min_vis_us > c->zero_us) {
                c->whole_start = 0;
                c->zero_us = min_vis_us;
                if (!c->key.is && key.is) {
                    c->start_us = rel_us(r, st, key.ts);
                    c->seek_us = av_sat_sub64(c->start_us, COPY_MARGIN_US);
                    c->key = key;
                }
            }
        } else if (front_perm) {
            c->skip_video = tc_mode != 2 || cover_vis_us == AV_NOPTS_VALUE; // else one from before is on, and the copy leaves out the rest
        } else if (dead_tail && !crossed) {
            c->key.is = 0; // it shows nothing, but its place is where the sound and the other videos begin
        }
        goto out;
    }
out:
    free(vis.pos);
    return ret;
}

// Where the next clip starts: where the picture of this one ends, or its sound when that goes on much longer.
static int64_t next_start(int64_t lead_us, int64_t last_us) { return last_us > lead_us + COPY_JOIN_US ? last_us : lead_us; }

// Reads on from where `r` is and finds where picture and sound of the clip end, from the packets `take` will
// copy: those shown before `end_us`, and what a B-frame among them needs. 1, 0 = none came, or an error.
static int read_stop(remux_t *m, reader_t *r, const clip_t *c, int64_t *stop) {
    int primary = m->lanes[m->primary].in;
    int video = r->fmt->streams[primary]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    int bounded = c->end_us != PION_FFMPEG_UNKNOWN;
    int begun = !video, beyond = 0, rc = 0;
    int64_t lead = PION_FFMPEG_UNKNOWN, last = PION_FFMPEG_UNKNOWN;
    read_anew(m, r, c);
    for (int over = 0; !over;) {
        if (is_closing(m)) {
            return AVERROR_EXIT;
        }
        rc = next_whole(r, m->pkt);
        if (rc < 0) {
            break;
        }
        int index = m->pkt->stream_index;
        const AVStream *in = r->fmt->streams[index];
        int64_t ts = shown_at(m->pkt);
        int64_t t = ts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : rel_us(r, in, ts);
        over = past_end(m, r, c, m->pkt) == 2; // where the copy stops as well
        int ours = 0;
        for (int i = 0; i < m->n_lanes; i++) {
            ours |= m->lanes[i].in == index;
        }
        if (index == primary && !begun) {
            begun = !c->skip_video && starts_clip(c, m->pkt, t);
        }
        if (is_hidden(m->pkt) && in->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && is_container(r, "mov")) {
            ours = 0; // nobody sees it
        }
        if (ours && ts != AV_NOPTS_VALUE && in->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE &&
            !is_data_type(in->codecpar->codec_type) && (index != primary || begun)) {
            if (bounded && t >= c->end_us) {
                beyond |= video && index == primary;
            } else {
                fix_duration(in, m->pkt);
                int64_t end = t + near_us(m->pkt->duration, in->time_base);
                last = end > last ? end : last;
                if (index == primary) {
                    lead = beyond ? c->end_us : end > lead ? end : lead; // `beyond`: it needs one shown later
                }
            }
        }
        av_packet_unref(m->pkt);
        over |= bounded && lead >= c->end_us;
    }
    if (rc < 0 && rc != AVERROR_EOF) {
        return rc;
    }
    int64_t end = lead == PION_FFMPEG_UNKNOWN ? last : next_start(lead, last);
    *stop = bounded && end > c->end_us ? c->end_us : end;
    return lead != PION_FFMPEG_UNKNOWN;
}

// Finds where the subtitles of a clip end that another one follows (`stop_us`), and those of other files
// (`beside`): at the clip's end, or where its picture and sound are over before that. The file's length does
// not tell, since subtitles that go on longer count in it: only its last packets do, or all of them where those
// cannot be found. Reads the clip once at most: a stream may have been announced and never come.
static int32_t find_stop(remux_t *m, clip_t *c, int beside) {
    int rides_any = beside;
    for (int i = 0; i < m->n_lanes; i++) {
        enum AVMediaType t = m->like->streams[i]->codecpar->codec_type;
        rides_any |= !m->lanes[i].cover && (t == AVMEDIA_TYPE_SUBTITLE || is_data_type(t));
    }
    enum AVMediaType pt = m->like->streams[m->primary]->codecpar->codec_type;
    if (!rides_any || c->over_us != PION_FFMPEG_UNKNOWN || pt == AVMEDIA_TYPE_SUBTITLE || is_data_type(pt)) {
        return 0;
    }
    int found = 0;
    for (int whole = 0; whole < 2 && found == 0; whole++) {
        reader_t *r = NULL;
        int32_t st = open_source(c->url, c->mem, c->mem_len, c->input, &r);
        st = st == 0 ? map_streams(m, r) : st;
        if (st != 0) {
            close_source(&r);
            return st == PION_FFMPEG_E_NOMEM ? st : 0; // what cannot be read is reported when it is copied
        }
        int64_t until = c->end_us != PION_FFMPEG_UNKNOWN ? c->end_us : r->fmt->duration;
        int64_t stop = PION_FFMPEG_UNKNOWN;
        if (whole) {
            found = c->whole_start ? 0 : go_to_all(m, r, c);
            found = found < 0 ? found : read_stop(m, r, c, &stop);
        } else if (until > COPY_MARGIN_US) { // not by `go_near`, which would look for a keyframe up to the end of the file
            int64_t from = until - COPY_MARGIN_US + r->start_us;
            found = go_to(r, from, from) < 0 ? 0 : read_stop(m, r, c, &stop);
        }
        close_source(&r);
        if (found > 0 || (whole && found == 0 && stop != PION_FFMPEG_UNKNOWN)) { // sound alone goes on without a picture
            c->stop_us = c->over_us = stop;
        }
    }
    return found == AVERROR_EXIT ? PION_FFMPEG_E_BAD_HANDLE : found == AVERROR(ENOMEM) ? PION_FFMPEG_E_NOMEM : 0;
}

// Whether the output can begin with pictures that players are told to skip.
static int can_hide(const remux_t *m) { return m->outlet == NULL && is_mp4(m->fmt->oformat); }

#if !defined(__EMSCRIPTEN__)
static int cut_found(remux_t *m, reader_t *r, const char *what, int index);
#endif

// Finds where each video beside the primary one begins, so that nothing of it is lost by what holds for that one.
static int open_others(remux_t *m, reader_t *r, clip_t *c, int64_t from_us) {
    int rc = 0;
    c->apart = 1;
    for (int i = 0; i < m->n_lanes && rc >= 0; i++) {
        lane_t *lane = &m->lanes[i];
        if (!is_other(m, i)) {
            continue;
        }
        part_t part;
        rc = find_part(r, m->pkt, lane->in, from_us, c->zero_us, c->end_us, NULL, NULL, &part);
        lane->opening = part.key;
        lane->on = part.on;
        lane->left = part.left;
        lane->rest = part.rest;
        if (rc >= 0 && part.key.is) {
            c->seek_us = FFMIN(c->seek_us, read_from(r, r->fmt->streams[lane->in], &part.key));
        }
    }
    return rc;
}

// Finds which picture is on where the film begins, of the videos that begin before that (`early`).
static int open_early(remux_t *m, reader_t *r, const clip_t *c, uint64_t early) {
    int rc = 0;
    for (int i = 0; i < m->n_lanes && rc >= 0; i++) {
        lane_t *lane = &m->lanes[i];
        part_t part;
        if ((i == m->primary || is_other(m, i)) && (early & stream_bit(lane->in)) != 0) {
            rc = find_part(r, m->pkt, lane->in, PION_FFMPEG_UNKNOWN, 0, c->end_us, NULL, NULL, &part);
            lane->on = part.on;
            lane->left = part.left;
        }
    }
    return rc;
}

static int32_t remux_add(remux_t *m, clip_t *c, int64_t start_us) {
    reader_t *r = NULL;
    int32_t st = open_source(c->url, c->mem, c->mem_len, c->input, &r);
    if (st != 0) {
        return st;
    }
    int first = m->n_clips == 0;
    if (first) {
        st = choose_streams(m, r);
    }
    int32_t join = st == 0 ? map_streams(m, r) : 0;
    st = st == 0 ? join : st;
    if (st == 0) {
        st = files_from(m, r, first);
    }
    int64_t whole = r->fmt->duration > 0 ? r->fmt->duration : 0;
    int sure = whole > 0 && r->fmt->duration_estimation_method != AVFMT_DURATION_FROM_BITRATE;
    int rc = 0;
    int clean = 1;
    int video = st == 0 && m->fmt->streams[m->primary]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    int sound = 0;
    for (int i = 0; st == 0 && i < m->n_lanes; i++) {
        sound |= !m->lanes[i].beside && m->lanes[i].in >= 0 && m->fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
    }
    if (st == 0 && sure && start_us >= whole) {
        st = PION_FFMPEG_E_EMPTY;
    }
    c->whole_start = start_us <= 0;
    c->asked_us = start_us;
    int others = 0, unmet = 0;
    for (int i = 0; i < m->n_lanes && st == 0 && video; i++) {
        const int is = is_other(m, i);
        others |= is;
        unmet |= (is || i == m->primary) && is_unmet(r, r->fmt->streams[m->lanes[i].in]);
    }
    if (others && !c->whole_start && is_container(r, "matroska")) {
        load_index(r, start_us);
    }
    uint64_t early = 0;
    const int shows = first && can_hide(m); // a picture from before the film, from its beginning on
    c->later = unmet && c->whole_start && (shows || c->end_us != PION_FFMPEG_UNKNOWN) ? begin_later(r, c->end_us, &early) : 0;
#if !defined(__EMSCRIPTEN__)
    // Without its first packet a stream is not known well enough for a header, nor to tell whether it fits the other clips.
    for (int i = 0; i < m->n_lanes && st == join; i++) {
        if (m->lanes[i].in >= 0 && lacks_all(r, m->lanes[i].in, c->end_us)) {
            int cut = cut_found(m, r, "clip", m->n_clips);
            st = cut < 0 ? cut : i == m->primary ? PION_FFMPEG_E_EMPTY : st;
        }
    }
    if (join != 0 && st == join) { // Matroska has no index that says so
        if (next_whole(r, m->pkt) == AVERROR_EOF && breaks_off(r, PION_FFMPEG_UNKNOWN)) {
            int cut = cut_found(m, r, "clip", m->n_clips);
            st = cut < 0 ? cut : PION_FFMPEG_E_EMPTY;
        }
        av_packet_unref(m->pkt);
    }
#endif
    if (st == 0 && !c->whole_start) {
        rc = find_start(r, m->pkt, m->lanes[m->primary].in, start_us, 0, &c->start_us, &clean);
        if (rc == 0 || (rc == 1 && c->end_us != PION_FFMPEG_UNKNOWN && c->start_us >= c->end_us)) {
            st = PION_FFMPEG_E_EMPTY;
        }
#if !defined(__EMSCRIPTEN__)
        if (rc == 0 && breaks_off(r, c->end_us)) {
            int cut = cut_found(m, r, "clip", m->n_clips);
            st = cut < 0 ? cut : st;
        }
#endif
        c->hidden_start = rc == 2;
        c->zero_us = c->start_us;
        if (rc > 0 && st == 0 && c->hide && start_us > c->start_us) {
            c->zero_us = start_us;
            if (video) { // the picture that is on then, from its beginning: players differ on half of one
                int any = 1;
                rc = find_start(r, m->pkt, m->lanes[m->primary].in, start_us, 1, &c->zero_us, &any);
            }
        }
        // From a little earlier: audio that belongs to the keyframe may lie before it. Without video
        // exactly as find_start did, since uncompressed sound is cut into packets from there on.
        c->seek_us = (video ? c->start_us : start_us) - COPY_MARGIN_US;
        if (rc > 0 && st == 0 && video && first && can_hide(m)) {
            int fvis = hide_front_edit(r, m->pkt, m->lanes[m->primary].in, start_us, 0, sound, c);
            rc = fvis < 0 ? fvis : rc;
        }
    } else if (st == 0 && video && first && can_hide(m) && is_container(r, "mov")) {
        // First clip from 0 into MP4/MOV: still hide permanently-hidden opening pictures (e.g. behind an empty edit).
        c->seek_us = -COPY_MARGIN_US;
        rc = hide_front_edit(r, m->pkt, m->lanes[m->primary].in, 0, 0, sound, c);
        if (rc >= 0 && c->whole_start) {
            c->seek_us = 0;
        }
    } else if (st == 0 && video && (!first || (!can_hide(m) && av_match_name("mov", r->fmt->iformat->name)))) {
        // Pictures that an edit list hides before the beginning can only be hidden at the output's own, and
        // only in MP4 and MOV. Elsewhere the clip starts with them.
        if (first) {
            int vs = m->lanes[m->primary].in;
            AVStream *vst = r->fmt->streams[vs];
            vst->discard = AVDISCARD_DEFAULT;
            int got = 0;
            while ((rc = next_whole(r, m->pkt)) >= 0) {
                if (m->pkt->stream_index == vs && (m->pkt->flags & AV_PKT_FLAG_KEY) != 0) {
                    int64_t ts = shown_at(m->pkt);
                    if (ts != AV_NOPTS_VALUE) {
                        c->start_us = rel_us(r, vst, ts);
                        clean = is_clean_break(vst->codecpar, m->pkt);
                        got = 1;
                    }
                    av_packet_unref(m->pkt);
                    break;
                }
                av_packet_unref(m->pkt);
            }
            rc = rc == AVERROR_EOF ? got : rc < 0 ? rc : got;
            if (rc > 0 && c->start_us < 0) {
                c->zero_us = c->start_us;
            } else {
                c->start_us = 0;
            }
        } else {
            rc = find_start(r, m->pkt, m->lanes[m->primary].in, 0, 0, &c->start_us, &clean);
            c->hidden_start = rc == 2;
            if (rc > 0 && c->start_us < 0) {
                c->whole_start = 0;
                c->zero_us = c->start_us;
            } else {
                // Sound that begins a little before the picture would leave a gap behind the last one.
                c->zero_us = rc > 0 && c->start_us <= COPY_JOIN_US ? c->start_us : 0;
                c->start_us = 0;
            }
        }
    }
    // Only the beginning of the output can hide pictures. Of a later clip in which its film shows none, the sound is copied.
    int64_t from = start_us > 0 ? start_us : 0;
    if (st == 0 && rc == 2 && !first) {
        clip_t shown = *c;
        rc = hide_front_edit(r, m->pkt, m->lanes[m->primary].in, from, 0, sound, &shown);
        c->skip_video = shown.skip_video;
    }
    if (st == 0 && rc >= 0 && c->skip_video) {
        c->start_us = c->zero_us = from; // whatever keyframe was found on the way there
        c->key.is = 0;
        c->seek_us = from - COPY_MARGIN_US;
        clean = 1; // no picture of it follows those before
        st = sound ? 0 : PION_FFMPEG_E_EMPTY;
    } else if (st == 0 && rc >= 0 && c->end_us != PION_FFMPEG_UNKNOWN && c->start_us >= c->end_us) {
        st = PION_FFMPEG_E_EMPTY;
    }
    if (st == 0 && rc >= 0 && others) {
        rc = c->whole_start || c->skip_video || c->key.is ? 0 : know_key(r, m->pkt, m->lanes[m->primary].in, c, &c->key);
        // A film is read from its beginning on for what it shows there. But of several pieces FFmpeg may take the first one for
        // too short.
        int asks = !c->whole_start || c->skip_video;
        for (int i = 0; i < m->n_lanes; i++) {
            asks |= is_other(m, i) && mov_has_multi_edit(r, r->fmt->streams[m->lanes[i].in]) > 0;
        }
        if (rc >= 0 && first && can_hide(m) && (c->hide || is_container(r, "matroska") || is_container(r, "mov")) && asks) {
            rc = open_others(m, r, c, c->hide ? PION_FFMPEG_UNKNOWN : start_us);
        }
    }
    if (st == 0 && rc >= 0 && early != 0 && shows) {
        rc = open_early(m, r, c, early);
    }
    if (st == 0 && rc >= 0 && first && c->zero_us != 0) {
        rc = clocks_move(m, r, c->zero_us);
    }
    if (st == 0 && rc >= 0 && !first && clean) {
        clean = rc = others_break(m, r, c);
    }
    if (st == 0 && rc >= 0 && !first && !clean) {
        st = PION_FFMPEG_E_JOIN_OPEN;
    }
    if (st == 0 && rc >= 0) {
        int64_t end = c->end_us == PION_FFMPEG_UNKNOWN || (sure && c->end_us > whole) ? whole : c->end_us;
        c->dur_us = end > c->zero_us ? end - c->zero_us : 0;
        if (!m->unsure && !m->own) { // else the chapters would land somewhere
            rc = add_chapters(m, r, c, sure || c->end_us != PION_FFMPEG_UNKNOWN ? end : FAR_US);
        }
        m->unsure |= !sure;
        m->total_us += c->dur_us;
        rc = rc >= 0 && is_far(m->total_us) ? AVERROR_INVALIDDATA : rc;
    }
    close_source(&r);
    st = st != 0 ? st : rc < 0 ? status_of(rc) : 0;
    c->stop_us = c->end_us;
    c->over_us = PION_FFMPEG_UNKNOWN;
    return st != 0 || first ? st : find_stop(m, &m->clips[m->n_clips - 1], 0); // now that one follows it
}

int32_t pion_ffmpeg_remux_add(int64_t h, const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                              int64_t start_us, int64_t end_us, int32_t flags, int64_t *actual_us) {
    int bad = actual_us == NULL || (flags & ~PION_FFMPEG_CLIP_HIDE) != 0 || start_us > FAR_US / 2 ||
        (end_us != PION_FFMPEG_UNKNOWN && (end_us <= 0 || end_us <= start_us || end_us > FAR_US / 2)) ||
        (path == NULL ? data == NULL || data_len <= 0 || (uint64_t)data_len > SIZE_MAX
                      : !is_text(path, path_len) || path_len == 0);
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return bad ? PION_FFMPEG_E_BAD_ARG : PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    m->slot = s;
    int32_t st = bad ? PION_FFMPEG_E_BAD_ARG : m->over || m->header ? PION_FFMPEG_E_STATE : m->live ? PION_FFMPEG_E_BAD_ARG : 0;
    if (st == 0 && (flags & PION_FFMPEG_CLIP_HIDE) != 0) {
        st = m->n_clips > 0 ? PION_FFMPEG_E_HIDE_LATER : !can_hide(m) ? PION_FFMPEG_E_MP4_ONLY : 0;
    }
    if (st == 0) {
        clip_t c = {0};
        c.end_us = end_us;
        input_copied(m->input, m->keep_cut);
        c.input = m->input; // its own from here on
        m->input = NULL;
        c.hide = (flags & PION_FFMPEG_CLIP_HIDE) != 0;
        clip_t *more = realloc(m->clips, ((size_t)m->n_clips + 1u) * sizeof(*more));
        if (more != NULL) {
            m->clips = more;
        }
        if (path != NULL) {
            c.url = file_url(path);
        } else {
            c.mem = malloc((size_t)data_len);
            c.mem_len = data_len;
            if (c.mem != NULL) {
                memcpy(c.mem, data, (size_t)data_len);
            }
        }
        st = more == NULL || (c.url == NULL && c.mem == NULL) ? PION_FFMPEG_E_NOMEM : remux_add(m, &c, start_us);
        if (st == 0) {
            *actual_us = c.hide || (m->n_clips == 0 && c.zero_us > c.start_us) ? c.zero_us : c.start_us;
            m->clips[m->n_clips++] = c;
        } else {
            m->over = 1; // half an input may be in the output's description
            av_free(c.url);
            free(c.mem);
            input_drop(&c.input);
        }
    }
    input_drop(&m->input); // what was said of this one is not true of the next
    release(s);
    return st;
}

static int32_t track_open(remux_t *m, track_t *t, const char *url, int64_t mem_len, int32_t stream) {
    t->pkt = av_packet_alloc();
    if (t->pkt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    input_copied(m->input, m->keep_cut);
    int32_t st = open_source(url, t->mem, mem_len, m->input, &t->in);
    if (st != 0) {
        return st;
    }
    AVFormatContext *in = t->in->fmt;
    int asked = stream >= 0;
    if (stream < 0) {
        stream = av_find_best_stream(in, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
        stream = stream < 0 ? av_find_best_stream(in, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0) : stream;
    }
    if (stream < 0 || (unsigned)stream >= in->nb_streams) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    AVStream *from = in->streams[stream], *to = NULL;
    enum AVMediaType type = from->codecpar->codec_type;
    if (type != AVMEDIA_TYPE_AUDIO && type != AVMEDIA_TYPE_SUBTITLE && !(asked && is_data_type(type))) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    st = bsf_for(m, from, &t->lane.bsf);
    if (st != 0) {
        return st;
    }
    if (!container_takes(m, from, t->lane.bsf)) {
        return PION_FFMPEG_E_CONTAINER;
    }
    from->discard = AVDISCARD_DEFAULT;
    int rc = add_stream(m->fmt, from, t->lane.bsf, &to);
    if (rc < 0) {
        return status_of(rc);
    }
    // Players start with the first of its kind.
    to->disposition &= ~AV_DISPOSITION_DEFAULT;
    int first = 1;
    for (int i = 0; i < to->index; i++) {
        first &= m->fmt->streams[i]->codecpar->codec_type != type;
    }
    to->disposition |= first ? AV_DISPOSITION_DEFAULT : 0;
    lane_init(&t->lane, to, stream);
    t->lane.beside = 1;
    if (t->offset_us < 0 && type == AVMEDIA_TYPE_AUDIO) { // a subtitle that is on then may have begun any time before
        t->in->unread = ~stream_bit(stream);
        rc = go_near(t->in, stream, -t->offset_us - COPY_MARGIN_US, -t->offset_us - COPY_WHOLE_US);
    }
    return rc < 0 ? status_of(rc) : files_from(m, t->in, 0);
}

int32_t pion_ffmpeg_remux_track(int64_t h, const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                                int32_t stream, int64_t offset_us, const char *tags, int64_t tags_len, int64_t n_tags) {
    const about_t about = {tags, tags_len, (int64_t[PION_FFMPEG_MCFG_CELLS]){n_tags}, NULL, 0, NULL};
    int32_t st = check_about(&about);
    if (st == 0 && (stream < -1 || offset_us > FAR_US / 2 || offset_us < -FAR_US / 2 ||
                    (path == NULL ? data == NULL || data_len <= 0 || (uint64_t)data_len > SIZE_MAX
                                  : !is_text(path, path_len) || path_len == 0))) {
        st = PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return st != 0 ? st : PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    st = st != 0 ? st : m->over || m->header || m->n_clips == 0 ? PION_FFMPEG_E_STATE : m->live ? PION_FFMPEG_E_BAD_ARG : 0;
    track_t *more = st == 0 ? realloc(m->tracks, ((size_t)m->n_tracks + 1u) * sizeof(*more)) : NULL;
    if (st == 0 && more == NULL) {
        st = PION_FFMPEG_E_NOMEM;
    }
    if (st == 0) {
        m->tracks = more;
        track_t *t = &m->tracks[m->n_tracks++];
        memset(t, 0, sizeof(*t));
        t->offset_us = offset_us;
        char *url = path == NULL ? NULL : file_url(path);
        t->mem = path == NULL ? malloc((size_t)data_len) : NULL;
        if (t->mem != NULL) {
            memcpy(t->mem, data, (size_t)data_len);
        }
        st = url == NULL && t->mem == NULL ? PION_FFMPEG_E_NOMEM : track_open(m, t, url, data_len, stream);
        av_free(url);
        if (st == 0 && n_tags > 0) {
            AVDictionary **own = &m->fmt->streams[t->lane.out]->metadata;
            av_dict_free(own);
            st = next_tags(&tags, n_tags, own);
        }
        m->over = st != 0; // half of it may be in the output's description
    }
    input_drop(&m->input);
    release(s);
    return st;
}

// A FLAC header says how long the whole input is, and its checksum: 0 is unknown. Its frames are
// numbered too, which other containers ignore but FLAC's own does not.
static void forget_flac_length(AVCodecParameters *par) {
    if (par->codec_id == AV_CODEC_ID_FLAC && par->extradata_size >= FLAC_INFO) {
        memset(par->extradata + 4, 0, 6);
        par->extradata[13] &= 0xF0;
        memset(par->extradata + 14, 0, 20);
    }
}

static int32_t forget_length(remux_t *m) {
    for (int i = 0; i < m->n_tracks; i++) {
        forget_flac_length(m->fmt->streams[m->tracks[i].lane.out]->codecpar); // they end with the clips
    }
    const clip_t *c = &m->clips[0];
    if (m->n_clips == 1 && c->whole_start && c->end_us == PION_FFMPEG_UNKNOWN) {
        return 0;
    }
    for (int i = 0; i < m->n_lanes; i++) {
        AVCodecParameters *par = m->fmt->streams[i]->codecpar;
        if (!m->live && par->codec_id == AV_CODEC_ID_FLAC && av_match_name("flac", m->fmt->oformat->name)) {
            return PION_FFMPEG_E_CONTAINER;
        }
        forget_flac_length(par);
    }
    return 0;
}

// The parameters of these lie in the container's header alone. A server may leave them out, and FFmpeg writes that.
static int lacks_header(const remux_t *m) {
    for (unsigned i = 0; i < m->fmt->nb_streams && strcmp(m->fmt->oformat->name, "mpegts") != 0; i++) {
        const AVCodecParameters *par = m->fmt->streams[i]->codecpar;
        if (par->extradata_size == 0 && (par->codec_id == AV_CODEC_ID_H264 || par->codec_id == AV_CODEC_ID_HEVC)) {
            return 1;
        }
    }
    return 0;
}

// Of some pictures (MPEG-4 Part 2, H.263) an MP4 does not say how large they are, only a packet does.
static int lacks_size(const remux_t *m) {
    for (unsigned i = 0; i < m->fmt->nb_streams; i++) {
        const AVCodecParameters *par = m->fmt->streams[i]->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO && par->width == 0) {
            return 1;
        }
    }
    return 0;
}

// Creates the output, once its streams are there.
static int create_output(remux_t *m) {
    if (m->live && m->fmt->max_interleave_delta == 10000000) { // FFmpeg's own: so long it would wait for a silent stream
        m->fmt->max_interleave_delta = 1000000;
    }
    if (m->outlet != NULL) {
        return outlet_pb(m->outlet, m->fmt, m->fmt->streams[m->primary]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO);
    }
    int rc = file_create(m->temp);
    if (rc < 0) {
        return rc;
    }
    m->temp_made = 1;
    char *url = file_url(m->temp);
    if (url == NULL) {
        return AVERROR(ENOMEM);
    }
    av_free(m->fmt->url);
    m->fmt->url = url; // to move the index FFmpeg reads the file again, by this name
    return open_fresh(&m->fmt->pb, url, &m->fmt->interrupt_callback);
}

static int32_t remux_start(remux_t *m) {
    int32_t st = forget_length(m);
    st = st == 0 && (m->live || m->outlet != NULL) && lacks_header(m) ? AVERROR_INVALIDDATA : st;
    st = st == 0 ? bsf_check(m) : st;
    for (int i = 0; i < m->n_tracks; i++) {
        const track_t *t = &m->tracks[i];
        int words = t->in->fmt->streams[t->lane.in]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE;
        for (int k = 0; words && st == 0 && k < m->n_clips; k++) {
            st = find_stop(m, &m->clips[k], 1);
        }
    }
    if (st != 0) {
        return st;
    }
    st = extras_put(m->fmt, m->extras); // behind the lanes, which are the first streams
    if (st != 0) {
        return st;
    }
    int rc = add_cover(m->fmt, &m->cover);
    if (rc >= 0) {
        rc = create_output(m);
    }
    AVDictionary *opts = NULL;
    if (rc >= 0 && m->index_first) {
        rc = av_dict_set(&opts, "movflags", "+faststart", 0);
    }
    // Without fragments MP4 has its chapters in a stream, which is as long as they are: written with the end of the file
    // they are those of a copy that `stop` ended early. With options there may be fragments.
    unsigned n_chapters = m->fmt->nb_chapters;
    int is_later = is_mov(m->fmt->oformat) && m->outlet == NULL && !m->has_options;
    m->fmt->nb_chapters = is_later ? 0 : n_chapters;
    for (int i = 0; rc >= 0 && i < m->n_lanes; i++) {
        rc = m->lanes[i].turn = sets_stay(m->fmt->oformat, m->fmt->streams[i], bsf_takes_sets(m->lanes[i].bsf));
    }
    if (rc >= 0) {
        rc = WHY(avformat_write_header(m->fmt, &opts));
        rc = rc < 0 && m->live && lacks_size(m) && went_by(m->in) ? PION_FFMPEG_E_INDEX_LAST : rc;
    }
    m->fmt->nb_chapters = n_chapters;
    av_dict_free(&opts);
    m->header = rc >= 0; // without it there is no trailer to write
    m->header_open = m->header;
    for (int i = 0; rc >= 0 && i < m->n_lanes; i++) {
        stsd_init(m->fmt, m->fmt->streams[m->lanes[i].out], m->outlet != NULL, &m->lanes[i].stsd);
    }
    for (int i = 0; rc >= 0 && i < m->n_tracks; i++) {
        track_t *t = &m->tracks[i]; // the muxer has just chosen the ticks
        t->lane.off = av_rescale_q(t->in->start_us - t->offset_us, US, m->fmt->streams[t->lane.out]->time_base);
        rc = is_far(t->lane.off) ? AVERROR_INVALIDDATA : rc;
    }
    for (int i = 0; rc >= 0 && i < m->n_lanes; i++) {
        lane_t *lane = &m->lanes[i];
        if (lane->cover && lane->held.n > 0) {
            rc = write_cover(m->fmt, i, lane->held.at[0]);
            drop_held(m, &lane->held);
        }
    }
    if (rc >= 0 && m->cover != NULL) {
        rc = write_cover(m->fmt, (int)m->fmt->nb_streams - 1, m->cover);
        av_packet_free(&m->cover);
    }
    return rc < 0 ? status_of(rc) : 0;
}

// Gives up: the file goes, the handle stays until closed.
static void remux_fail(remux_t *m) {
    m->over = 1;
    close_input(m);
    for (int i = 0; i < m->n_tracks; i++) {
        close_source(&m->tracks[i].in);
    }
    close_output(m);
}

int32_t pion_ffmpeg_remux_start(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    int32_t st = m->over || m->header ? PION_FFMPEG_E_STATE : m->n_clips == 0 ? PION_FFMPEG_E_BAD_ARG : 0;
    if (st == 0) {
        st = remux_start(m);
        if (st != 0) {
            remux_fail(m);
        }
    }
    release(s);
    return st;
}

static AVRational remux_cfr_rate(const AVStream *st) {
    if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) {
        return st->avg_frame_rate;
    }
    if (st->r_frame_rate.num > 0 && st->r_frame_rate.den > 0) {
        return st->r_frame_rate;
    }
    return (AVRational){0, 1};
}

// Sets out from where the clip starts to its place in the output.
static int place_lanes(remux_t *m, const clip_t *c) {
    read_anew(m, m->in, c);
    for (int i = 0; i < m->n_lanes; i++) {
        lane_t *lane = &m->lanes[i];
        const AVStream *out = m->fmt->streams[lane->out];
        AVRational tb = out->time_base;
        lane->started = 0;
        lane->left = m->clip == 0 ? lane->left : 0;
        lane->is_seen = lane->crossed = lane->seen_vis = lane->out_vis = lane->in_new_edit = lane->tail_lost = 0;
        drop_held(m, &lane->tail);
        drop_held(m, &lane->ends);
        free(lane->vis.pos);
        lane->vis = (vis_pos_t){0};
        lane->key_pts = lane->reach = lane->edit_reach = lane->clip_dts = lane->clip_max_pts = PION_FFMPEG_UNKNOWN;
        lane->tail_dts = lane->perm_pts = PION_FFMPEG_UNKNOWN;
        lane->clip_pos = lane->in_pos = -1;
        lane->in_dts = AV_NOPTS_VALUE;
        lane->clip_max_dur = 0;
        lane->last_step_us = 0;
        int64_t tick_us = tb.num > 0 && tb.den > 0 ? near_us(1, tb) : 0;
        if (!lane->cover && out->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && tick_us >= 500 &&
            tick_us <= COPY_LONG_US / 4 && c->whole_start && c->end_us == PION_FFMPEG_UNKNOWN &&
            c->zero_us == 0 && m->in->start_us == 0 && lane->in >= 0) {
            AVRational rate = remux_cfr_rate(m->in->fmt->streams[lane->in]);
            int valid = rate.num > 0 && rate.den > 0;
            int cont = 0;
            if (valid && lane->cfr_ok && lane->cfr_rate.num > 0 && av_cmp_q(rate, lane->cfr_rate) == 0) {
                int64_t off_us = near_us(lane->cfr_frames, (AVRational){rate.den, rate.num});
                int64_t exp_base_us = clamp_us(lane->cfr_origin_us + off_us);
                cont = !is_far(off_us) && llabs(m->base_us - exp_base_us) <= 1;
            }
            if (!cont) {
                lane->cfr_origin_us = m->base_us;
                lane->cfr_frames = 0;
                lane->cfr_rate = valid ? rate : (AVRational){0, 1};
                lane->cfr_ok = valid;
            }
        } else {
            lane->cfr_origin_us = 0;
            lane->cfr_frames = 0;
            lane->cfr_rate = (AVRational){0, 1};
            lane->cfr_ok = 0;
        }
        int64_t from = av_rescale_q_rnd(c->zero_us + m->in->start_us, US, tb,
                                        AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
        int64_t to = av_rescale_q_rnd(m->base_us, US, tb, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
        if (is_far(from) || is_far(to)) {
            return AVERROR_INVALIDDATA;
        }
        lane->off = from - to;
    }
    m->wrote = 0;
    return 0;
}

// Opens the next clip's input before its first packet. The file may have changed since it was added.
static int32_t begin_clip(remux_t *m) {
    clip_t *c = &m->clips[m->clip];
    int32_t st = open_source(c->url, c->mem, c->mem_len, c->input, &m->in);
    if (st == 0) {
        st = map_streams(m, m->in);
    }
    if (st != 0) {
        return st;
    }
    int rc = c->whole_start ? 0 : go_to_all(m, m->in, c);
    rc = rc < 0 ? rc : place_lanes(m, c);
    return rc < 0 ? status_of(rc) : 0;
}

// MPEG streams have no place for codec headers but the packets. FFmpeg puts H.264's, HEVC's and AAC's
// there by itself, but not those of MPEG-4 Part 2.
static int headers_in_band(const AVOutputFormat *of, const AVStream *out, AVPacket *pkt) {
    const AVCodecParameters *par = out->codecpar;
    if (par->codec_id != AV_CODEC_ID_MPEG4 || (pkt->flags & AV_PKT_FLAG_KEY) == 0 || par->extradata_size <= 0 ||
        !(av_match_name("mpegts", of->name) || av_match_name("m4v", of->name)) ||
        (pkt->size >= par->extradata_size && memcmp(pkt->data, par->extradata, (size_t)par->extradata_size) == 0)) {
        return 0;
    }
    if (pkt->size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE - par->extradata_size) {
        return AVERROR_INVALIDDATA;
    }
    AVPacket *whole = av_packet_alloc();
    int rc = whole == NULL ? AVERROR(ENOMEM) : av_new_packet(whole, par->extradata_size + pkt->size);
    if (rc >= 0) {
        rc = av_packet_copy_props(whole, pkt);
    }
    if (rc >= 0) {
        memcpy(whole->data, par->extradata, (size_t)par->extradata_size);
        memcpy(whole->data + par->extradata_size, pkt->data, (size_t)pkt->size);
        av_packet_unref(pkt);
        av_packet_move_ref(pkt, whole);
    }
    av_packet_free(&whole);
    return rc;
}

// Subtitles and data beside pictures or sound: they last as long as those, and say nothing about the length.
static int rides(const remux_t *m, const lane_t *lane) {
    enum AVMediaType type = m->fmt->streams[lane->out]->codecpar->codec_type;
    return lane != &m->lanes[m->primary] && (type == AVMEDIA_TYPE_SUBTITLE || is_data_type(type));
}

// FFmpeg gives a picture without a length that of the frame rate. A hidden one has none, and the film would last as much longer.
static int write_next(AVFormatContext *fmt, AVStream *st, AVPacket *pkt) {
    const AVRational rate = st->avg_frame_rate;
    if (is_hidden(pkt) && pkt->duration == 0) {
        st->avg_frame_rate = (AVRational){0, 1};
    }
    int rc = av_interleaved_write_frame(fmt, pkt); // takes the packet, also when it fails
    st->avg_frame_rate = rate;
    return rc;
}

static int write_packet(remux_t *m, lane_t *lane, AVPacket *pkt) {
    pkt->stream_index = lane->out;
    pkt->pos = -1;
    int rc = headers_in_band(m->fmt->oformat, m->fmt->streams[lane->out], pkt);
    rc = rc < 0 ? rc : stsd_packet(m->fmt->oformat, m->fmt->streams[lane->out], lane->turn, &lane->stsd, pkt);
    rc = rc < 0 ? rc : sets_turn(m->fmt->oformat, m->fmt->streams[lane->out], &lane->turn, pkt);
    if (rc >= 0) {
        rc = WHY(write_next(m->fmt, m->fmt->streams[lane->out], pkt));
    }
    if (rc >= 0 && m->fmt->pb->error < 0) {
        rc = m->fmt->pb->error;
    }
    return rc;
}

static int pass_on(remux_t *m, lane_t *lane, AVPacket *pkt) {
    return lane->bsf != NULL ? bsf_put(m, lane, pkt) : write_packet(m, lane, pkt);
}

// The output shows or plays `pkt` for `dur`. `cfr_end_us`: where that ends by a constant frame rate, or UNKNOWN.
static void add_shown(remux_t *m, lane_t *lane, const AVPacket *pkt, int64_t dur, int cfr_set, int64_t cfr_end_us) {
    const AVStream *out = m->fmt->streams[lane->out];
    const int first = lane->last_dts == PION_FFMPEG_UNKNOWN;
    if (first || pkt->pts + dur > lane->end) {
        lane->end = pkt->pts + dur;
    }
    int64_t pkt_end_us = near_us(lane->end, out->time_base);
    int64_t end_us = pkt_end_us;
    if (cfr_set && cfr_end_us != PION_FFMPEG_UNKNOWN && llabs(cfr_end_us - pkt_end_us) <= near_us(1, out->time_base) * 2) {
        end_us = cfr_end_us;
    }
    if (cfr_set || first || end_us > lane->end_us) {
        lane->end_us = end_us;
    }
    if (out->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
        int64_t dur_us = dur > 0 ? near_us(dur, out->time_base) : 0;
        if (dur_us > 0) {
            lane->last_step_us = dur_us;
        } else if (lane->clip_max_pts != PION_FFMPEG_UNKNOWN && pkt->pts > lane->clip_max_pts) {
            int64_t step_us = near_us(pkt->pts - lane->clip_max_pts, out->time_base);
            if (step_us > 0) {
                lane->last_step_us = step_us;
            }
        }
        if (lane->clip_max_pts == PION_FFMPEG_UNKNOWN || pkt->pts > lane->clip_max_pts) {
            lane->clip_max_pts = pkt->pts;
            lane->clip_max_dur = dur;
        } else if (pkt->pts == lane->clip_max_pts && dur > lane->clip_max_dur) {
            lane->clip_max_dur = dur;
        }
    }
    int64_t shown = lane->end_us;
    if (shown > m->shown_us && !lane->beside && !rides(m, lane)) {
        m->shown_us = shown;
    }
}

// Where an edit list ends among B-pictures, the last of them need one that it hides: that comes before them, and would be shown
// behind them. A copy has it as well, and gives it another time (`move_behind`). Which one it is shows only as the piece ends, so
// such a picture waits until then, and what needs it with it.
static int awaits_end(const packets_t *q, const AVPacket *pkt, int unseen) {
    enum { MOST = 256 }; // no decoder holds so many back
    return q->n < MOST && (unseen || (q->n > 0 && (pkt->flags & AV_PKT_FLAG_KEY) == 0 && pkt->pts < first_hidden(q)));
}

// The piece ends at `at`. What is hidden in `q` comes behind that and takes no time, or with `step` it is on for the last ticks of
// the piece, one for each.
static void move_behind(packets_t *q, int64_t at, int step) {
    const int64_t behind = first_hidden(q);
    AVPacket *last = NULL;
    int n = 0;
    for (int i = 0; i < q->n; i++) {
        AVPacket *pkt = q->at[i];
        if (!is_hidden(pkt)) {
            last = last == NULL || pkt->pts > last->pts ? pkt : last;
            continue;
        }
        n++;
        pkt->duration = 0; // for now, how many come before it
        for (int k = 0; k < q->n; k++) {
            pkt->duration += is_hidden(q->at[k]) && (q->at[k]->pts < pkt->pts || (q->at[k]->pts == pkt->pts && k < i));
        }
    }
    if (last != NULL && last->duration <= 0) { // FFmpeg would guess how long it is on
        at = at > last->pts ? at : FFMAX(behind, last->pts + 1);
        last->duration = at - last->pts;
    }
    at = !step ? at : last == NULL ? at - n : FFMAX(at - n, last->pts + 1);
    for (int i = 0; i < q->n; i++) {
        AVPacket *pkt = q->at[i];
        if (is_hidden(pkt)) {
            pkt->pts = av_sat_add64(at, pkt->duration * step);
            if (pkt->dts != AV_NOPTS_VALUE && pkt->pts < pkt->dts) {
                pkt->pts = pkt->dts;
            }
            pkt->duration = step;
            pkt->flags &= ~AV_PKT_FLAG_KEY; // nobody begins with it, and FFmpeg ends an edit at the second keyframe behind it
        }
    }
}

// An MP4 says in ticks of the whole film how long a stream is shown, by default in thousandths of a second and rounded up. It hides
// what comes right behind that only where those are ticks of the stream as well.
static void end_exactly(AVFormatContext *fmt, const AVStream *st) {
    int64_t ticks = 0;
    if (st->time_base.num == 1 && st->time_base.den > 0 &&
        av_opt_get_int(fmt->priv_data, "movie_timescale", 0, &ticks) >= 0 && ticks > 0 && ticks % st->time_base.den != 0) {
        if (ticks == 1000 && st->time_base.den >= 1000) {
            ticks = st->time_base.den;
        } else {
            int64_t g = av_gcd(ticks, st->time_base.den);
            if (ticks / g > INT_MAX / st->time_base.den) {
                return;
            }
            ticks = (ticks / g) * st->time_base.den;
        }
        if (ticks <= INT_MAX) {
            av_opt_set_int(fmt->priv_data, "movie_timescale", ticks, 0);
        }
    }
}

// Whether a later clip has pictures for `lane`.
static int shows_more(const remux_t *m, const lane_t *lane) {
    int more = 0;
    for (int i = m->clip + 1; i < m->n_clips && !m->ended; i++) {
        more |= !m->clips[i].skip_video || lane != &m->lanes[m->primary];
    }
    return more;
}

// Writes what waits for the end of a piece: that has come and is at `m->base_us`, or (`!over`) pictures follow that are shown later.
static int put_ends(remux_t *m, lane_t *lane, int over) {
    const AVStream *out = m->fmt->streams[lane->out];
    packets_t *q = &lane->ends;
    if (over && q->n > 0 && can_hide(m) && !shows_more(m, lane)) {
        end_exactly(m->fmt, out);
        move_behind(q, lane->end, 0);
    } else if (over && q->n > 0) {
        move_behind(q, av_rescale_q_rnd(m->base_us, US, out->time_base, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX), 1);
    }
    int rc = 0;
    for (int i = 0; i < q->n && rc >= 0; i++) {
        AVPacket *pkt = q->at[i];
        if (!over && is_hidden(pkt)) {
            add_shown(m, lane, pkt, pkt->duration, 0, PION_FFMPEG_UNKNOWN);
        }
        rc = pass_on(m, lane, pkt);
    }
    drop_held(m, q);
    return rc;
}

// Writes `pkt` (output ticks, complete times) and leaves it empty.
static int put_raw(remux_t *m, lane_t *lane, AVPacket *pkt) {
    const AVStream *out = m->fmt->streams[lane->out];
    enum AVMediaType type = out->codecpar->codec_type;
    if (!lane->started) {
        // The first packet of a clip: sound goes on where the last clip's ended when that is less than
        // half a packet away, and what the last clip already covers is left out.
        lane->started = 1;
        if (type == AVMEDIA_TYPE_AUDIO && lane->last_dts != PION_FFMPEG_UNKNOWN) {
            int64_t gap = pkt->pts - lane->end;
            if (gap < 0 && -gap > pkt->duration / 2) {
                lane->started = 0;
                av_packet_unref(pkt);
                return 0;
            }
            if (gap < 0 || gap <= pkt->duration / 2) {
                lane->off += gap;
                pkt->pts -= gap;
                pkt->dts -= gap;
            }
        }
    }
    int mov_video = type == AVMEDIA_TYPE_VIDEO && !lane->beside && !lane->cover && m->in != NULL && lane->in >= 0 &&
                    is_container(m->in, "mov");
    // Within a clip the decode times tell whether the input's clock was set back.
    if (lane->clip_dts != PION_FFMPEG_UNKNOWN && pkt->dts < lane->clip_dts &&
        near_us(lane->clip_dts - pkt->dts, out->time_base) > 1000000) {
        return mov_video ? PION_FFMPEG_E_COPY_EDITS : AVERROR_INVALIDDATA;
    }
    if (mov_video) {
        if ((pkt->flags & AV_PKT_FLAG_KEY) != 0 && lane->clip_dts != PION_FFMPEG_UNKNOWN &&
            (pkt->dts < lane->clip_dts ||
             (pkt->dts == lane->clip_dts &&
              ((pkt->flags & AV_PKT_FLAG_DISCARD) != 0 ||
               (pkt->pos >= 0 && lane->clip_pos >= 0 && pkt->pos <= lane->clip_pos))))) {
            lane->crossed = 1;
        }
        if (pkt->pos >= 0 && pkt->pos > lane->clip_pos) {
            lane->clip_pos = pkt->pos;
        }
    }
    if (lane->clip_dts == PION_FFMPEG_UNKNOWN || pkt->dts > lane->clip_dts) {
        lane->clip_dts = pkt->dts; // before it is moved below
    }
    int first = lane->last_dts == PION_FFMPEG_UNKNOWN;
    int64_t in_pts = pkt->pts, in_dts = pkt->dts;
    int64_t least = first ? 0 : lane->last_dts + ((m->fmt->oformat->flags & AVFMT_TS_NONSTRICT) == 0);
    if (!first) {
        if (pkt->dts < least) {
            // Behind the last clip only the time shown tells: the first pictures of a clip are decoded as many
            // pictures early as are reordered, and those may be seconds apart.
            if (least > pkt->pts && near_us(least - pkt->pts, out->time_base) > 1000000) {
                return mov_video ? PION_FFMPEG_E_COPY_EDITS : AVERROR_INVALIDDATA;
            }
            pkt->dts = least; // rounding, or the reordering of two clips
        }
        if (pkt->pts < pkt->dts) {
            pkt->pts = pkt->dts;
        }
    }
    if (mov_video) {
        int hidden_ok = m->clip == 0 && can_hide(m) && pkt->pts < 0;
        if (lane->crossed && !first && pkt->pts > in_pts && !hidden_ok) {
            return PION_FFMPEG_E_COPY_EDITS;
        }
        if ((pkt->flags & AV_PKT_FLAG_DISCARD) != 0) {
            if (is_perm_hidden(m->in->fmt->streams[lane->in], &lane->vis, pkt)) {
                int unhidden_front = m->clip == 0 && !can_hide(m) && !lane->crossed &&
                                     m->clips[0].zero_us < 0 &&
                                     near_us(av_sat_add64(pkt->pts, lane->off), out->time_base) < m->in->start_us;
                if (!hidden_ok && !unhidden_front &&
                    (lane->perm_pts == PION_FFMPEG_UNKNOWN || pkt->pts < lane->perm_pts)) {
                    lane->perm_pts = pkt->pts;
                }
            }
        } else {
            lane->seen_vis = 1;
            lane->out_vis |= !hidden_ok;
            if (lane->perm_pts != PION_FFMPEG_UNKNOWN &&
                (pkt->pts >= lane->perm_pts || lane->crossed || (pkt->flags & AV_PKT_FLAG_KEY) != 0)) {
                return PION_FFMPEG_E_COPY_EDITS;
            }
        }
    }
    int64_t dur = pkt->duration;
    if (type == AVMEDIA_TYPE_AUDIO && out->codecpar->frame_size > 0 && out->codecpar->sample_rate > 0) {
        // A file's last packet may count as shorter than what it decodes to.
        int64_t full = av_rescale_q(out->codecpar->frame_size, (AVRational){1, out->codecpar->sample_rate}, out->time_base);
        dur = full > dur ? full : dur;
    }
    int cfr_set = 0;
    int64_t cfr_end_us = PION_FFMPEG_UNKNOWN;
    if (type == AVMEDIA_TYPE_VIDEO && lane->cfr_ok) {
        int64_t tick_us = near_us(1, out->time_base);
        AVRational inv = {lane->cfr_rate.den, lane->cfr_rate.num};
        int64_t frame_us = near_us(1, inv);
        int64_t off_us = near_us(lane->cfr_frames, inv);
        int64_t exp_us = clamp_us(lane->cfr_origin_us + off_us);
        int64_t exp_pts = lane->cfr_origin_us == 0
                              ? av_rescale_q_rnd(lane->cfr_frames, inv, out->time_base,
                                                 AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX)
                              : av_rescale_q_rnd(exp_us, US, out->time_base,
                                                 AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
        int64_t dur_us = dur > 0 ? near_us(dur, out->time_base) : 0;
        if (in_pts != in_dts || pkt->pts != pkt->dts || is_far(exp_pts) || tick_us <= 0 ||
            tick_us > COPY_LONG_US / 4 || frame_us <= 0 || is_far(off_us) ||
            llabs(pkt->pts - exp_pts) > 2 ||
            (dur > 0 && llabs(dur_us - frame_us) > tick_us * 2) || (!first && exp_pts < least)) {
            lane->cfr_ok = 0;
        } else {
            pkt->pts = exp_pts;
            pkt->dts = exp_pts;
            lane->cfr_frames++;
            int64_t next_off_us = near_us(lane->cfr_frames, inv);
            if (!is_far(next_off_us)) {
                cfr_end_us = clamp_us(lane->cfr_origin_us + next_off_us);
            }
            cfr_set = 1;
        }
    }
    const int unseen = mov_video && lane->seen_vis && is_hidden(pkt);
    if (!unseen) {
        add_shown(m, lane, pkt, dur, cfr_set, cfr_end_us);
    }
    lane->last_dts = pkt->dts;
    m->wrote += !lane->beside;
    int rc = awaits_end(&lane->ends, pkt, unseen) ? hold(m, &lane->ends, pkt) : PION_FFMPEG_E_LIMIT;
    // The last picture that the film shows does not wait for the end of a longer sound. Never ask that of the clip: one that
    // begins less than 1 ms before its end is no longer due, but still comes; and while `give_held` is still draining `held`,
    // `lane->edit` is already past those packets, so wait until `held` is empty and the packet behind it asks again.
    if (rc >= 0 && !unseen && lane->held.n == 0 && can_hide(m) && !shows_more(m, lane) &&
        leads_nowhere(m->in, m->in->fmt->streams[lane->in], &lane->edit, lane->vis0_ts, PION_FFMPEG_UNKNOWN)) {
        return put_ends(m, lane, 1);
    }
    if (rc != PION_FFMPEG_E_LIMIT) {
        return rc;
    }
    rc = put_ends(m, lane, 0);
    if (unseen) {
        add_shown(m, lane, pkt, dur, 0, PION_FFMPEG_UNKNOWN);
    }
    return rc < 0 ? rc : pass_on(m, lane, pkt);
}

// Whether no picture from this one on needs any that an edit list hides before it.
static int needs_none(const AVStream *in, const AVPacket *pkt) {
    return (pkt->flags & (AV_PKT_FLAG_KEY | AV_PKT_FLAG_DISCARD)) == AV_PKT_FLAG_KEY && pkt->pts == pkt->dts && in->codecpar->video_delay == 0;
}

// Holds trailing MOV AV_PKT_FLAG_DISCARD video packets after the first visible picture:
// releases them if a later visible picture in the same edit needs them to decode, or drops
// them when decode time stops advancing (next edit) or the clip ends.
static int put(remux_t *m, lane_t *lane, AVPacket *pkt) {
    const AVStream *out = m->fmt->streams[lane->out];
    if (out->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !lane->beside && !lane->cover &&
        m->in != NULL && lane->in >= 0 && is_container(m->in, "mov")) {
        if ((lane->tail.n > 0 || lane->tail_lost) && lane->tail_dts != PION_FFMPEG_UNKNOWN &&
            (pkt->dts <= lane->tail_dts || needs_none(m->in->fmt->streams[lane->in], pkt))) {
            drop_held(m, &lane->tail);
            lane->tail_dts = PION_FFMPEG_UNKNOWN;
            lane->tail_lost = 0;
        }
        if (lane->seen_vis && (pkt->flags & AV_PKT_FLAG_DISCARD) != 0) {
            if (lane->tail_dts == PION_FFMPEG_UNKNOWN || pkt->dts > lane->tail_dts) {
                lane->tail_dts = pkt->dts;
            }
            if (lane->tail_lost) {
                av_packet_unref(pkt);
                return 0;
            }
            int rc = hold(m, &lane->tail, pkt);
            if (rc == PION_FFMPEG_E_LIMIT) {
                drop_held(m, &lane->tail);
                lane->tail_lost = 1;
                av_packet_unref(pkt);
                return 0;
            }
            return rc;
        }
        if (lane->tail_lost) {
            av_packet_unref(pkt);
            return PION_FFMPEG_E_COPY_EDITS;
        }
        if (lane->tail.n > 0) {
            int rc = 0;
            for (int i = 0; i < lane->tail.n && rc >= 0; i++) {
                rc = put_raw(m, lane, lane->tail.at[i]);
            }
            drop_held(m, &lane->tail);
            lane->tail_dts = PION_FFMPEG_UNKNOWN;
            if (rc < 0) {
                av_packet_unref(pkt);
                return rc;
            }
        }
    }
    return put_raw(m, lane, pkt);
}

// Writes the packets a demuxer gave no dts, as Matroska's does after a seek, in the order they came.
// From the last one back, each is decoded no later than it is shown and a step before the one after it;
// the last one before `next` (UNKNOWN: nothing follows). A long picture among them moves none away.
static int put_undated(remux_t *m, lane_t *lane, int64_t next) {
    packets_t *q = &lane->undated;
    if (q->n == 0) {
        return 0;
    }
    int64_t step = av_rescale_q(COPY_STEP_US, US, m->fmt->streams[lane->out]->time_base);
    for (int i = 0; i < q->n; i++) {
        int64_t dur = q->at[i]->duration;
        step = dur > 0 && dur < step ? dur : step;
    }
    step = step > 0 ? step : 1;
    for (int i = q->n - 1; i >= 0; i--) {
        int64_t at = q->at[i]->pts;
        at = next != PION_FFMPEG_UNKNOWN && next - step < at ? next - step : at;
        q->at[i]->dts = next = at;
    }
    int rc = 0;
    for (int i = 0; i < q->n && rc >= 0; i++) {
        rc = put(m, lane, q->at[i]);
    }
    drop_held(m, q);
    return rc;
}

// A time of the current clip in the output's ticks; far when it does not fit.
static int64_t placed(const lane_t *lane, int64_t ts, AVRational from, AVRational to) {
    int64_t t = av_rescale_q(ts, from, to);
    return is_far(t) ? FAR_US : t - lane->off;
}

// Takes a packet of `r`, in input ticks.
static int give(remux_t *m, const reader_t *r, lane_t *lane, AVPacket *pkt) {
    const AVStream *in = r->fmt->streams[lane->in];
    const AVStream *out = m->fmt->streams[lane->out];
    if (pkt->pts == AV_NOPTS_VALUE) {
        if (pkt->dts == AV_NOPTS_VALUE || in->codecpar->video_delay > 0) {
            return PION_FFMPEG_E_NO_TIMES;
        }
        pkt->pts = pkt->dts;
    }
    const int is_on = lane->left > 0 && pkt->pts == lane->on && (pkt->flags & AV_PKT_FLAG_DISCARD) == 0;
    pkt->pts = placed(lane, pkt->pts, in->time_base, out->time_base);
    if (is_on) { // players leave out what begins before 0, and show the rest of the video too early then
        pkt->pts = 0;
        pkt->duration = lane->left;
    }
    pkt->duration = av_rescale_q(pkt->duration, in->time_base, out->time_base);
    // Muxers do not all expect the times of a file of decades.
    if (is_far(pkt->pts) || is_far(pkt->duration) || llabs(near_us(pkt->pts, out->time_base)) > COPY_LONG_US ||
        near_us(pkt->duration, out->time_base) > COPY_LONG_US) {
        return AVERROR_INVALIDDATA;
    }
    if (pkt->dts == AV_NOPTS_VALUE) {
        if (out->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            return hold(m, &lane->undated, pkt);
        }
        pkt->dts = pkt->pts;
    } else {
        pkt->dts = placed(lane, pkt->dts, in->time_base, out->time_base);
        if (is_far(pkt->dts) || llabs(near_us(pkt->dts, out->time_base)) > COPY_LONG_US) {
            return AVERROR_INVALIDDATA;
        }
        pkt->dts = pkt->dts > pkt->pts ? pkt->pts : pkt->dts;
    }
    int rc = put_undated(m, lane, pkt->dts);
    return rc < 0 ? rc : put(m, lane, pkt);
}

static int give_held(remux_t *m, lane_t *lane, int64_t before_us) {
    const AVStream *in = m->in->fmt->streams[lane->in];
    int rc = 0;
    for (int i = 0; i < lane->held.n && rc >= 0; i++) {
        AVPacket *pkt = lane->held.at[i];
        int64_t t = rel_us(m->in, in, shown_at(pkt));
        if (before_us == PION_FFMPEG_UNKNOWN || t < before_us) {
            lane->reach = t > lane->reach ? t : lane->reach;
            lane->edit_reach = t > lane->edit_reach ? t : lane->edit_reach;
            rc = give(m, m->in, lane, pkt);
        }
    }
    drop_held(m, &lane->held);
    return rc;
}

// Ends a subtitle at `until_us` (rel).
static int cut_subtitle(const reader_t *r, const AVStream *in, AVPacket *pkt, int64_t until_us) {
    int64_t until = av_rescale_q(until_us + r->start_us, US, in->time_base);
    if (is_far(until)) {
        return AVERROR_INVALIDDATA;
    }
    int64_t left = until - shown_at(pkt);
    pkt->duration = left > 0 ? left : 0;
    return 0;
}

// Where the primary stream has come to, rel.
static int64_t reached(const remux_t *m) {
    const lane_t *lane = &m->lanes[m->primary];
    return near_us(lane->end + lane->off, m->fmt->streams[m->primary]->time_base) - m->in->start_us;
}

// Where the other streams end: with the last picture, when that is shown past the clip's end.
static int64_t last_shown(const remux_t *m, const clip_t *c) {
    if (c->skip_video) {
        return c->end_us;
    }
    int64_t end = reached(m);
    return m->wrote > 0 && end > c->end_us ? end : c->end_us;
}

// Before each edit FFmpeg reads up to a second of hidden sound, for the decoder to settle. Behind the start of a clip
// the sound of the piece before does that, and these packets only go back in time.
static int read_again(const remux_t *m, const lane_t *lane, const AVPacket *pkt) {
    if (!(pkt->flags & AV_PKT_FLAG_DISCARD) || lane->clip_dts == PION_FFMPEG_UNKNOWN || pkt->dts == AV_NOPTS_VALUE ||
        !is_container(m->in, "mov")) {
        return 0;
    }
    AVRational tb = m->fmt->streams[lane->out]->time_base;
    int64_t dts = placed(lane, pkt->dts, m->in->fmt->streams[lane->in]->time_base, tb);
    return !is_far(dts) && dts <= lane->clip_dts;
}

// Whether the input's clock was set back before this packet: 1 when by up to a second, which `put` lets pass.
// Only where a format knows of such clocks: in a MOV file the decode times also go back where one edit follows another.
static int set_back(const remux_t *m, const lane_t *lane, const AVPacket *pkt) {
    if (lane->clip_dts == PION_FFMPEG_UNKNOWN || pkt->dts == AV_NOPTS_VALUE) {
        return 0;
    }
    AVRational tb = m->fmt->streams[lane->out]->time_base;
    int64_t dts = placed(lane, pkt->dts, m->in->fmt->streams[lane->in]->time_base, tb);
    if (is_far(dts) || dts >= lane->clip_dts) {
        return 0;
    }
    if (near_us(lane->clip_dts - dts, tb) > 1000000) {
        if (m->fmt->streams[lane->out]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !lane->beside && !lane->cover &&
            is_container(m->in, "mov")) {
            return 0;
        }
        return AVERROR_INVALIDDATA;
    }
    return m->live || (m->in->fmt->iformat->flags & AVFMT_TS_DISCONT) != 0; // a server sets its clock right as it goes
}

// Sorts one packet of the current clip into its lane.
static int take(remux_t *m, clip_t *c, lane_t *lane, AVPacket *pkt) {
    const AVStream *in = m->in->fmt->streams[lane->in];
    enum AVMediaType type = in->codecpar->codec_type;
    int64_t ts = shown_at(pkt);
    int bounded = c->end_us != PION_FFMPEG_UNKNOWN;
    if (ts == AV_NOPTS_VALUE) {
        return lane->started || type != AVMEDIA_TYPE_VIDEO || (pkt->flags & AV_PKT_FLAG_KEY) != 0
                   ? PION_FFMPEG_E_NO_TIMES
                   : 0;
    }
    fix_duration(in, pkt); // before the limits: a negative one only means that it is not known
    if (is_far_ts(pkt->pts, in) || is_far_ts(pkt->dts, in) || is_far_ts(pkt->duration, in)) {
        return AVERROR_INVALIDDATA;
    }
    if (type == AVMEDIA_TYPE_AUDIO && read_again(m, lane, pkt)) {
        return 0;
    }
    // Before anything is left out for lying before the clip: behind a clock that was set back, that is no reason.
    int back = type == AVMEDIA_TYPE_SUBTITLE || is_data_type(type) ? 0 : set_back(m, lane, pkt);
    if (back < 0) {
        return back;
    }
    int64_t t = rel_us(m->in, in, ts);
    if (type == AVMEDIA_TYPE_VIDEO) {
        if (bounded && m->clip + 1 < m->n_clips && t < c->end_us &&
            av_sat_add64(t, near_us(pkt->duration, in->time_base)) > av_sat_add64(c->end_us, COPY_BRIEF_US)) {
            pkt->duration = av_sat_sub64(ticks_at(m->in, in, c->end_us), ts); // a slide: the next clip does not wait until its time is over
        }
        if (c->skip_video && lane == &m->lanes[m->primary]) { // another video may show some there
            lane->done = 1;
            return 0;
        }
        if (lane->key_pts == PION_FFMPEG_UNKNOWN) {
            int hidden = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
            int late = bounded && t >= c->end_us - 1000; // both may be rounded
            const int sure = can_hide(m) && lane == &m->lanes[m->primary] && c->key.is && c->zero_us > FFMAX(c->asked_us, 0); // the clip begins with what it shows
            if (late || !starts_lane(m, c, lane, pkt, t) ||
                (hidden && !sure && leads_nowhere(m->in, m->in->fmt->streams[lane->in], &lane->edit, lane->vis0_ts, c->end_us))) {
                // None is shown before it is decoded; but one that is hidden may lie behind those of a later edit.
                lane->done = bounded && !hidden && pkt->dts != AV_NOPTS_VALUE && rel_us(m->in, in, pkt->dts) >= c->end_us;
                return 0;
            }
            if (m->clip > 0 && !is_clean_break(in->codecpar, pkt)) {
                return PION_FFMPEG_E_JOIN_OPEN;
            }
            lane->key_pts = ts;
            forget_guess(m->in, in, pkt);
        }
        int mov_video = is_container(m->in, "mov");
        int disc = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
        int key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        lane->last_key = key ? ts : lane->last_key;
        if (mov_video) {
            if (lane->seen_vis && pkt->dts != AV_NOPTS_VALUE && lane->in_dts != AV_NOPTS_VALUE &&
                (pkt->dts < lane->in_dts ||
                 (pkt->dts == lane->in_dts && key &&
                  (disc || lane->tail.n > 0 || lane->tail_lost ||
                   (pkt->pos >= 0 && lane->in_pos >= 0 && pkt->pos <= lane->in_pos))))) {
                lane->in_new_edit = 1;
                drop_held(m, &lane->held);
                drop_held(m, &lane->tail);
                lane->tail_dts = PION_FFMPEG_UNKNOWN;
                lane->tail_lost = 0;
                lane->edit_reach = PION_FFMPEG_UNKNOWN;
            }
            if (pkt->dts != AV_NOPTS_VALUE) {
                lane->in_dts = pkt->dts;
            }
            if (pkt->pos >= 0 && pkt->pos > lane->in_pos) {
                lane->in_pos = pkt->pos;
            }
            if (lane->in_new_edit && !disc) {
                lane->in_new_edit = 0;
                if (bounded && in->start_time != AV_NOPTS_VALUE && lane->vis0_ts != AV_NOPTS_VALUE &&
                    pkt->dts != AV_NOPTS_VALUE) {
                    int64_t edit_ts = av_sat_add64(in->start_time, av_sat_sub64(pkt->dts, lane->vis0_ts));
                    if (rel_us(m->in, in, edit_ts) >= c->end_us - 1000) {
                        drop_held(m, &lane->held);
                        drop_held(m, &lane->tail);
                        lane->tail_dts = PION_FFMPEG_UNKNOWN;
                        lane->tail_lost = 0;
                        lane->done = 1;
                        return 0;
                    }
                }
            }
        }
        if (ts < lane->key_pts) {
            if (disc && lane->last_key >= lane->key_pts) {
                return 0; // a B-picture that a later edit begins with, as this one did: nothing that is copied needs it
            }
            if (mov_video && lane->seen_vis && disc &&
                (lane->in_new_edit || lane->reach > rel_us(m->in, in, lane->key_pts))) {
                // Discarded pre-roll of a later edit: let `put` hold it in `tail` so it is dropped if
                // that edit has no visible picture before `end_us`, or refused if one arrives.
            } else if (key && mov_video) {
                return PION_FFMPEG_E_COPY_EDITS;
            } else {
                // Right behind the keyframe it is a picture of the GOP before, even if the keyframe's own dts is late.
                if (!back || (!key && lane->reach <= rel_us(m->in, in, lane->key_pts))) {
                    return 0;
                }
                lane->key_pts = key ? ts : lane->key_pts;
            }
        }
        int64_t end = lane->edit_reach > c->end_us ? lane->edit_reach : c->end_us;
        if (bounded && t >= end) {
            int64_t dts = pkt->dts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : rel_us(m->in, in, pkt->dts);
            if (dts >= end) { // nothing shown before the end can follow
                if (disc && mov_video) {
                    drop_held(m, &lane->held);
                    drop_held(m, &lane->tail);
                    lane->tail_dts = PION_FFMPEG_UNKNOWN;
                    lane->tail_lost = 0;
                    return 0;
                }
                lane->done = 1;
                drop_held(m, &lane->held);
                return 0;
            }
            if (disc && mov_video && lane->seen_vis) {
                return give(m, m->in, lane, pkt);
            }
            return hold(m, &lane->held, pkt);
        }
        if (mov_video && lane->seen_vis && disc) {
            if (lane->held.n > 0) {
                const AVPacket *last_held = lane->held.at[lane->held.n - 1];
                if (pkt->dts != AV_NOPTS_VALUE && last_held->dts != AV_NOPTS_VALUE && pkt->dts <= last_held->dts) {
                    drop_held(m, &lane->held);
                } else {
                    return hold(m, &lane->held, pkt);
                }
            }
            return give(m, m->in, lane, pkt);
        }
        if (lane->held.n > 0 && mov_video && pkt->dts != AV_NOPTS_VALUE) {
            const AVPacket *last_held = lane->held.at[lane->held.n - 1];
            if (last_held->dts != AV_NOPTS_VALUE && pkt->dts <= last_held->dts) {
                drop_held(m, &lane->held);
            }
        }
        const int is_on = t > c->zero_us - 1000 || (lane->left > 0 && ts == lane->on); // both may be rounded
        lane->is_seen |= is_on && !disc && (!bounded || t < c->end_us);
        int rc = give_held(m, lane, PION_FFMPEG_UNKNOWN);
        lane->reach = t > lane->reach ? t : lane->reach;
        lane->edit_reach = t > lane->edit_reach ? t : lane->edit_reach;
        return rc < 0 ? rc : give(m, m->in, lane, pkt);
    }
    int64_t dur = near_us(pkt->duration, in->time_base);
    // Behind a hidden start one more packet of sound: the first one a decoder gets is not whole.
    int hiding = c->hide || (m->clip == 0 && c->zero_us > c->start_us);
    int64_t start = !hiding ? c->start_us : type == AVMEDIA_TYPE_AUDIO ? c->zero_us - dur : c->zero_us;
    if (!c->whole_start && !back && t < start && (is_data_type(type) || t + dur <= start)) {
        return 0;
    }
    if (!c->whole_start && type == AVMEDIA_TYPE_SUBTITLE && t < start) {
        int64_t from = av_rescale_q(start + m->in->start_us, US, in->time_base);
        if (is_far(from)) {
            return AVERROR_INVALIDDATA;
        }
        pkt->duration = pkt->duration > from - ts ? pkt->duration - (from - ts) : 0;
        pkt->pts = pkt->dts = from; // it was on already
        t = start;
        dur = near_us(pkt->duration, in->time_base);
    }
    if (type == AVMEDIA_TYPE_SUBTITLE || is_data_type(type)) { // never held back: they have to lie among the pictures they belong to
        int64_t stop = m->clip + 1 < m->n_clips ? c->stop_us : c->end_us;
        if (stop != PION_FFMPEG_UNKNOWN && t >= stop) {
            return 0;
        }
        int rc = type == AVMEDIA_TYPE_SUBTITLE && stop != PION_FFMPEG_UNKNOWN && t + dur > stop
                     ? cut_subtitle(m->in, in, pkt, stop)
                     : 0;
        return rc < 0 ? rc : give(m, m->in, lane, pkt);
    }
    if (bounded && t >= c->end_us) {
        const lane_t *lead = &m->lanes[m->primary];
        int video = m->fmt->streams[m->primary]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
        if (video && !lead->done) {
            return hold(m, &lane->held, pkt);
        }
        // The others go on for as long as the last packet of the primary one does. Where that is the sound itself, each packet would
        // make place for the next one: rounded to another clock, it may begin just before the one before it is over.
        int rc = give_held(m, lane, last_shown(m, c));
        if (rc < 0 || lane == lead || t >= last_shown(m, c)) {
            lane->done = 1;
            return rc;
        }
    }
    return give(m, m->in, lane, pkt);
}

static int64_t stream_tag_duration_us(const AVStream *st) {
    const AVDictionaryEntry *e = av_dict_get(st->metadata, "DURATION", NULL, 0);
    if (e == NULL) {
        for (const AVDictionaryEntry *d = NULL;
             (d = av_dict_get(st->metadata, "DURATION", d, AV_DICT_IGNORE_SUFFIX)) != NULL;) {
            if (d->key[8] == '-') {
                e = d;
                break;
            }
        }
    }
    if (e == NULL || e->value == NULL) {
        return 0;
    }
    const char *p = e->value;
    int64_t parts[3] = {0, 0, 0};
    for (int i = 0; i < 3; i++) {
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            int d = *p++ - '0';
            if ((i == 0 && parts[0] > (FAR_US / INT64_C(3600000000) - d) / 10) || (i > 0 && digits >= 2)) {
                return 0;
            }
            parts[i] = parts[i] * 10 + d;
            digits++;
        }
        if (digits == 0 || (i > 0 && (digits != 2 || parts[i] >= 60)) || (i < 2 && *p++ != ':')) {
            return 0;
        }
    }
    int64_t frac_ns = 0;
    if (*p == '.') {
        p++;
        int ndig = 0;
        int64_t scale = 100000000;
        while (*p >= '0' && *p <= '9') {
            if (ndig >= 9) {
                return 0;
            }
            frac_ns += (int64_t)(*p++ - '0') * scale;
            scale /= 10;
            ndig++;
        }
        if (ndig == 0) {
            return 0;
        }
    }
    int64_t sec = parts[0] * 3600 + parts[1] * 60 + parts[2];
    if (*p != '\0' || sec >= FAR_US / 1000000) {
        return 0;
    }
    int64_t us = sec * 1000000 + (frac_ns + 500) / 1000;
    return us > 0 && !is_far(us) ? us : 0;
}

// A copy would lose a video without a word: `stream` of the clip shows pictures there, and none that others can follow.
static int32_t lacks_key(int clip, int stream) {
    return bsf_says(PION_FFMPEG_E_COPY_KEY,
                    "clip %d: stream %d shows pictures there, but has no keyframe to begin with. Start or end the clip elsewhere, "
                    "use `hide_before_start` (the first clip of an MP4 or MOV), leave the stream out, or encode it",
                    clip + 1, stream);
}

static int end_clip(remux_t *m, clip_t *c) {
    int rc = 0;
    for (int i = 0; i < m->n_lanes && rc >= 0; i++) {
        lane_t *lane = &m->lanes[i];
        if (lane->cover) {
            continue;
        }
        if (i != m->primary && c->end_us != PION_FFMPEG_UNKNOWN) {
            rc = give_held(m, lane, last_shown(m, c));
        }
        drop_held(m, &lane->held);
        if (rc >= 0) {
            rc = put_undated(m, lane, PION_FFMPEG_UNKNOWN);
        }
        drop_held(m, &lane->tail);
        lane->tail_dts = PION_FFMPEG_UNKNOWN;
        lane->tail_lost = lane->in_new_edit = 0;
        if (rc >= 0 && lane->perm_pts != PION_FFMPEG_UNKNOWN && !lane->out_vis) {
            rc = PION_FFMPEG_E_COPY_EDITS;
        }
        // Not where the copy keeps whatever there is: of an address, of a file that breaks off, behind a `stop`.
        if (rc >= 0 && !lane->is_seen && lane->in >= 0 && !m->live && !m->was_cut && a_load64(&m->stopped) == 0 &&
            m->like->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !lane->rest.none) {
            part_t part;
            rc = find_part(m->in, m->pkt, lane->in, PION_FFMPEG_UNKNOWN, FFMAX(c->zero_us, c->asked_us), c->end_us, is_closing, m, &part);
            rc = rc >= 0 && part.shows ? lacks_key(m->clip, lane->in) : rc;
        }
    }
    if (rc >= 0 && m->wrote == 0) {
        return PION_FFMPEG_E_EMPTY;
    }
    if (rc >= 0 && c->whole_start && c->end_us == PION_FFMPEG_UNKNOWN && c->zero_us == 0 && m->in->start_us == 0) {
        for (int i = 0; i < m->n_lanes; i++) {
            lane_t *lane = &m->lanes[i];
            const AVStream *out = m->fmt->streams[lane->out];
            if (lane->cover || lane->cfr_ok || lane->in < 0 ||
                out->codecpar->codec_type != AVMEDIA_TYPE_VIDEO ||
                lane->clip_max_pts == PION_FFMPEG_UNKNOWN || lane->clip_max_dur > 0) {
                continue;
            }
            int64_t max_pts_us = near_us(lane->clip_max_pts, out->time_base);
            if (lane->end_us > max_pts_us) {
                continue;
            }
            int64_t tick_us = near_us(1, out->time_base);
            const AVStream *in = m->in->fmt->streams[lane->in];
            int64_t clip_dur_us = 0;
            if (in->duration != AV_NOPTS_VALUE && in->duration > 0) {
                clip_dur_us = near_us(in->duration, in->time_base);
            } else {
                clip_dur_us = stream_tag_duration_us(in);
                if (clip_dur_us == 0 && m->in->fmt->nb_streams == 1 &&
                    m->in->fmt->duration != AV_NOPTS_VALUE && m->in->fmt->duration > 0) {
                    clip_dur_us = clamp_us(m->in->fmt->duration);
                }
            }
            int64_t new_end_us = PION_FFMPEG_UNKNOWN;
            if (clip_dur_us > 0 && !is_far(clip_dur_us)) {
                int64_t decl_end_us = clamp_us(m->base_us + clip_dur_us);
                if (decl_end_us > lane->end_us && decl_end_us - lane->end_us <= 10000000 &&
                    (tick_us <= 0 || decl_end_us - lane->end_us >= tick_us)) {
                    new_end_us = decl_end_us;
                }
            }
            if (new_end_us == PION_FFMPEG_UNKNOWN) {
                int64_t step_us = 0;
                if (lane->last_step_us > 0 && lane->last_step_us <= 10000000) {
                    step_us = lane->last_step_us;
                } else {
                    AVRational rate = remux_cfr_rate(in);
                    if (rate.num > 0 && rate.den > 0) {
                        step_us = near_us(1, (AVRational){rate.den, rate.num});
                    }
                }
                if (step_us <= 0 || step_us > 10000000) {
                    step_us = tick_us > 0 ? tick_us : 1;
                } else if (tick_us > 0 && step_us < tick_us) {
                    step_us = tick_us;
                }
                new_end_us = clamp_us(lane->end_us + step_us);
            }
            if (new_end_us > lane->end_us) {
                lane->end_us = new_end_us;
                int64_t new_end = av_rescale_q_rnd(new_end_us, US, out->time_base,
                                                   AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
                if (!is_far(new_end) && new_end > lane->end) {
                    lane->end = new_end;
                }
                if (new_end_us > m->shown_us && !lane->beside && !rides(m, lane)) {
                    m->shown_us = new_end_us;
                }
            }
        }
    }
    m->base_us = c->skip_video ? m->shown_us : next_start(m->lanes[m->primary].end_us, m->shown_us);
    rc = rc >= 0 && is_far(m->base_us) ? AVERROR_INVALIDDATA : rc;
    for (int i = 0; i < m->n_lanes && rc >= 0; i++) {
        rc = put_ends(m, &m->lanes[i], 1);
    }
    close_input(m);
    m->clip++;
    return rc;
}

// Reads the next packet of a track, and drops what lies before the output's beginning.
static int track_read(track_t *t) {
    const AVStream *in = t->in->fmt->streams[t->lane.in];
    t->in->unread = ~stream_bit(t->lane.in);
    int rc = next_whole(t->in, t->pkt);
    if (rc < 0) {
        t->over = 1;
#if !defined(__EMSCRIPTEN__)
        t->cut = rc == AVERROR_EOF && breaks_off(t->in, PION_FFMPEG_UNKNOWN);
#endif
        return rc == AVERROR_EOF ? 0 : rc;
    }
    if (t->pkt->stream_index != t->lane.in) {
        av_packet_unref(t->pkt);
        return 0;
    }
    int64_t ts = shown_at(t->pkt);
    if (ts == AV_NOPTS_VALUE) {
        return PION_FFMPEG_E_NO_TIMES;
    }
    fix_duration(in, t->pkt);
    if (is_far_ts(t->pkt->pts, in) || is_far_ts(t->pkt->dts, in) || is_far_ts(t->pkt->duration, in)) {
        return AVERROR_INVALIDDATA;
    }
    t->at_us = rel_us(t->in, in, ts) + t->offset_us;
    int64_t end = t->at_us + near_us(t->pkt->duration, in->time_base);
    t->end_us = end;
    int words = in->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE;
    int data_track = is_data_type(in->codecpar->codec_type);
    if (t->at_us < 0 && (data_track || (end <= 0 && (words || t->offset_us < 0)))) { // a decoder needs the sound before a file's start
        av_packet_unref(t->pkt);
        return 0;
    }
    if (t->at_us < 0 && words) { // it was on already
        int64_t from = av_rescale_q(t->in->start_us - t->offset_us, US, in->time_base);
        if (is_far(from)) {
            return AVERROR_INVALIDDATA;
        }
        t->pkt->duration = t->pkt->duration > from - ts ? t->pkt->duration - (from - ts) : 0;
        t->pkt->pts = t->pkt->dts = from;
        t->at_us = 0;
    }
    t->ready = 1;
    return 0;
}

// Where the last clip ends in the output, as far as that can be told now.
static int64_t output_end(const remux_t *m) {
    int64_t end = m->base_us;
    for (int i = m->clip; i < m->n_clips; i++) {
        const clip_t *c = &m->clips[i];
        if (c->over_us == PION_FFMPEG_UNKNOWN) {
            return m->unsure ? PION_FFMPEG_UNKNOWN : m->total_us;
        }
        end = clamp_us(end + (c->over_us > c->zero_us ? c->over_us - c->zero_us : 0));
    }
    return end;
}

// Takes one packet of a track on, if one is behind the clips. 1 = there was one, 0 or an error. What the clips
// show so far is all there is to lie beside: it also ends the tracks where the last clip ends.
#if !defined(__EMSCRIPTEN__)
// An input of the copy breaks off: this ends the copy, or with `keep_cut` is only told once it is done.
static int cut_found(remux_t *m, reader_t *r, const char *what, int index) {
    char name[32];
    snprintf(name, sizeof(name), "%s %d", what, index + 1);
    m->was_cut = 1;
    return m->keep_cut ? 0 : cut_says(r, name);
}
#endif

static int track_one(remux_t *m) {
    for (int i = 0; i < m->n_tracks; i++) {
        track_t *t = &m->tracks[i];
#if !defined(__EMSCRIPTEN__)
        if (t->cut && t->end_us < m->shown_us) { // the film goes on where it breaks off
            t->cut = 0;
            int rc = cut_found(m, t->in, "track", i);
            if (rc < 0) {
                return rc;
            }
        }
#endif
        if (t->over) {
            continue;
        }
        if (!t->ready) {
            int rc = track_read(t);
            return rc < 0 ? rc : 1;
        }
        if (t->at_us >= m->shown_us) {
            continue;
        }
        const AVStream *in = t->in->fmt->streams[t->lane.in];
        if (in->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
            int64_t end = output_end(m);
            int64_t left = end > t->at_us ? end - t->at_us : 0;
            if (end != PION_FFMPEG_UNKNOWN && near_us(t->pkt->duration, in->time_base) > left) {
                t->pkt->duration = av_rescale_q(left, US, in->time_base);
            }
        }
        t->ready = 0;
        t->wrote++;
        int rc = give(m, t->in, &t->lane, t->pkt);
        return rc < 0 ? rc : 1;
    }
    return 0;
}

// `stop` was called: the output ends with what it has.
static int stop_here(remux_t *m) {
    m->ended = 1;
    int is_open = m->in != NULL && (!m->live || m->begun);
    int rc = is_open ? end_clip(m, &m->clips[m->clip]) : 0;
    close_input(m);
    int any = m->lanes[m->primary].last_dts != PION_FFMPEG_UNKNOWN; // sound that came first is no film without its pictures
    if (!any || (rc < 0 && rc != PION_FFMPEG_E_EMPTY)) { // it is the clip that may be empty
        return any ? rc : PION_FFMPEG_E_EMPTY;
    }
    m->clip = m->n_clips;
    cut_chapters(m->fmt, m->shown_us);
    return 1;
}

static int finish_file(remux_t *m) {
    m->ended = 1;
    for (int i = 0; i < m->n_tracks; i++) {
        close_source(&m->tracks[i].in); // it may be the file that the output replaces
        if (m->tracks[i].wrote == 0 && a_load64(&m->stopped) == 0) {
            return PION_FFMPEG_E_EMPTY;
        }
    }
    int rc = bsf_finish(m);
    if (rc < 0) {
        return rc;
    }
    if (m->was_cut) {
        cut_chapters(m->fmt, m->shown_us);
    }
    for (int i = 0; i < m->n_lanes; i++) {
        stsd_before_trailer(m->fmt->oformat, m->fmt->streams[m->lanes[i].out], &m->lanes[i].stsd);
    }
    m->ending = 1;
    m->header_open = 0;
    rc = WHY(av_write_trailer(m->fmt));
    if (m->outlet != NULL) {
        m->bytes = avio_tell(m->fmt->pb);
        int last = outlet_flush(m->fmt);
        rc = rc < 0 ? rc : last;
        if (rc >= 0) {
            outlet_over(m->outlet, 1, PION_FFMPEG_E_STATE);
            m->complete = m->over = 1;
        }
        return rc;
    }
    rc = rc >= 0 && is_cancelled(m) ? AVERROR_EXIT : rc; // moving the index stops without a word
    int64_t size = avio_size(m->fmt->pb);
    m->bytes = size > 0 ? size : 0;
    int closed = avio_closep(&m->fmt->pb); // where a full disk shows at the latest
    rc = rc < 0 ? rc : closed;
    if (rc >= 0 && is_mov(m->fmt->oformat)) {
        int multi = 0;
        for (int i = 0; i < m->n_lanes; i++) {
            multi |= m->lanes[i].stsd.multi;
        }
        if (multi) {
            rc = stsd_fix_file(m->temp);
        }
    }
    if (rc >= 0) {
        rc = file_special(m->path) ? AVERROR(EEXIST) : file_replace(m->temp, m->path);
    }
    if (rc >= 0) {
        m->complete = m->over = 1;
    }
    return rc;
}

// One packet on. 1 = more, 0 = complete.
static int remux_one(remux_t *m) {
    int rc = track_one(m);
    if (rc != 0) {
        return rc;
    }
    if (m->clip < m->n_clips && a_load64(&m->stopped) != 0) {
        return stop_here(m);
    }
    if (m->clip == m->n_clips) {
        rc = finish_file(m);
        return rc < 0 ? rc : 0;
    }
    rc = m->in == NULL ? begin_clip(m) : 0;
    if (rc < 0) {
        return rc;
    }
    clip_t *c = &m->clips[m->clip];
    rc = m->live ? live_next(m, m->pkt) : next_whole(m->in, m->pkt);
    if (m->live && rc == AVERROR(EAGAIN)) {
        return 1;
    }
    int over = rc == AVERROR_EOF;
    if (rc < 0 && !over) {
        return rc;
    }
    rc = 0;
    if (!over) {
        int video = m->in->fmt->streams[m->pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
        int past = past_end(m, m->in, c, m->pkt);
        over = past == 2;
        for (int i = 0; i < m->n_lanes && !over; i++) {
            lane_t *lane = &m->lanes[i];
            if (lane->in == m->pkt->stream_index && !lane->done) {
                rc = past && !video ? 0 : take(m, c, lane, m->pkt); // sound would only be held back
                break;
            }
        }
        av_packet_unref(m->pkt);
    }
#if !defined(__EMSCRIPTEN__)
    // Also where one stream went on past the end of the clip while another is missing.
    if (over && breaks_off(m->in, c->end_us) && (rc = m->live ? live_cut(m) : cut_found(m, m->in, "clip", m->clip)) < 0) {
        return rc;
    }
#endif
    int done = 1;
    for (int i = 0; i < m->n_lanes; i++) {
        // Subtitles and data are rare: they do not keep a clip open.
        enum AVMediaType t = m->fmt->streams[i]->codecpar->codec_type;
        done &= m->lanes[i].done || t == AVMEDIA_TYPE_SUBTITLE || is_data_type(t);
    }
    done &= m->lanes[m->primary].done;
    if (rc >= 0 && (over || done)) {
        rc = end_clip(m, c);
    }
    return rc < 0 ? rc : 1;
}

int32_t pion_ffmpeg_remux_step(int64_t h, int32_t budget_ms, int64_t *info) {
    if (info == NULL || budget_ms < 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    memset(info, 0, 3 * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    m->slot = s;
    int rc = m->complete ? 0 : m->over || !m->header ? PION_FFMPEG_E_STATE : 1;
    if (rc == 1 && m->lost != 0 && a_load64(&m->stopped) == 0) {
        rc = live_lost(m);
    } else if (rc == 1) {
        int32_t room = outlet_room(m->outlet);
        int64_t until = now_us() + (int64_t)budget_ms * 1000;
        rc = room < 0 ? room : 1;
        while (rc == 1) {
            rc = remux_one(m);
            if ((a_load64(&s->state) & PION_FFMPEG_ST_CLOSING) != 0 || outlet_is_full(m->outlet) || now_us() >= until) {
                break;
            }
        }
        if (rc < 0 && rc != PION_FFMPEG_E_OUTLET_CLOSED && room == 0 && m->live && !m->ended && m->fmt->pb->error >= 0) {
            m->lost = status_of(rc); // the input's fault: `stop` can still make a whole file of what came
        } else if (rc < 0) {
            remux_fail(m);
        }
    }
    info[0] = m->shown_us;
    info[1] = m->complete || m->total_us < m->shown_us ? m->shown_us : m->total_us;
    int64_t at = m->fmt->pb != NULL ? avio_tell(m->fmt->pb) : m->bytes;
    info[2] = at > 0 ? at : 0;
    // A `close` ended this step, between two packets (also those that filters made of one) or in the trailer.
    int closed = (rc == 1 || rc == AVERROR_EXIT || (rc < 0 && m->ending)) && (a_load64(&s->state) & PION_FFMPEG_ST_CLOSING) != 0;
    release(s);
    return closed ? PION_FFMPEG_E_BAD_HANDLE : rc < 0 ? status_of(rc) : rc;
}

int32_t pion_ffmpeg_remux_stream(int64_t h, int32_t index) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const remux_t *m = s->obj;
    int32_t source = index < 0 ? -1 : index < m->n_lanes ? m->lanes[index].source : files_source(m->extras, index - m->n_lanes);
    release(s);
    return source < 0 ? PION_FFMPEG_E_BAD_ARG : source;
}

// Only pins it, since a step may wait for the server meanwhile.
int32_t pion_ffmpeg_remux_stop(int64_t h) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    a_store64(&((remux_t *)s->obj)->stopped, 1);
    unpin(s);
    return 0;
}

int32_t pion_ffmpeg_remux_close(int64_t h) {
    int32_t rc = 0;
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_REMUX);
    if (s != NULL) { // a step that waits for room ends now; one that waits for a server looks at the slot
        outlet_over(((remux_t *)s->obj)->outlet, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_BAD_HANDLE);
        unpin(s);
    }
    remux_free(unpublish(h, PION_FFMPEG_SLOT_REMUX, &rc));
    return rc;
}

#include "pion_ffmpeg_bsf.h"
#include "pion_ffmpeg_sets.h" // headers of HEVC on the way
#include "pion_ffmpeg_stsd.h" // second sample descriptions on mid-stream size changes
#include "pion_ffmpeg_captions.h"
#include "pion_ffmpeg_command.h"
#include "pion_ffmpeg_pieces.h"
#include "pion_ffmpeg_streams.h"
#if !defined(__EMSCRIPTEN__)
#include "pion_ffmpeg_input.h"
#endif
#include "pion_ffmpeg_cut.h"
#include "pion_ffmpeg_subs.h" // subtitles that are pictures
#include "pion_ffmpeg_outlet.h"
#include "pion_ffmpeg_live.h"
#include "pion_ffmpeg_packets.h"
#include "pion_ffmpeg_tag.h"
#include "pion_ffmpeg_keyframes.h"
#include "pion_ffmpeg_display.h"
#include "pion_ffmpeg_transcode.h"
#include "pion_ffmpeg_sound.h"
#if !defined(__EMSCRIPTEN__)
#include "pion_ffmpeg_surface.h"
#endif
#include "pion_ffmpeg_list.h"
