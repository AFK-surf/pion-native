// Self-contained differential test harness for `packages/ffmpeg/e2e/containers/compare.sh`.
// Builds against any `packages/ffmpeg/native/pion_ffmpeg.{h,c}` without `PION_FFMPEG_TESTING`
// and uses only built-in LGPL FFmpeg encoders (`mpeg4`, `mpeg2video`, `rawvideo`, `aac`, `mp2`,
// `ac3`, `pcm_s16le`, `xsub`).
//
// Subcommands:
//   harness avi  <from> <count> [include_extras]   AVI: GAB2 text, XSUB, corrupt index, palette, feed bytes
//   harness mp4  <from> <count> [include_extras]   MP4/MOV: B-frame elst, long audio tail, held order, stop
//   harness ts   <from> <count> [include_extras]   MPEG-TS: high bitrate, multi-program, bad tail, spliced
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/crc.h>
#include <libavutil/dict.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>

#include "pion_ffmpeg.h"

#define U PION_FFMPEG_UNKNOWN
#define CHECK(cond)                                                                                           \
    do {                                                                                                      \
        if (!(cond)) {                                                                                        \
            fprintf(stderr, "harness: check failed at %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
            exit(2);                                                                                          \
        }                                                                                                     \
    } while (0)

// ---------------------------------------------------------------------------------------------
// Common helpers: PRNG, buffers, files, CRC, feed server, writer/remux/transcode wrappers
// ---------------------------------------------------------------------------------------------

static char g_dir[384];
static uint64_t g_rng;

static void rng_seed(uint64_t s) {
    g_rng = s * 0x9E3779B97F4A7C15ULL + 0xBF58476D1CE4E5B9ULL;
    for (int i = 0; i < 4; i++) {
        g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL;
    }
}

static uint32_t rng_u32(void) {
    g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)(g_rng >> 32);
}

static int rng_below(int n) { return (int)(rng_u32() % (uint32_t)n); }
#define PICK(...) ((const int[]){__VA_ARGS__})[rng_below((int)(sizeof((const int[]){__VA_ARGS__}) / sizeof(int)))]

static const char *tmp_path(char *buf, size_t cap, const char *name) {
    int n = snprintf(buf, cap, "%s/%s", g_dir, name);
    CHECK(n > 0 && (size_t)n < cap);
    return buf;
}

typedef struct {
    uint8_t *data;
    int64_t n, cap;
} buf_t;

static void buf_put(buf_t *b, const void *src, int64_t len) {
    if (len <= 0) return;
    if (b->n + len > b->cap) {
        int64_t ncap = b->cap ? b->cap * 2 : 4096;
        while (ncap < b->n + len) ncap *= 2;
        b->data = realloc(b->data, (size_t)ncap);
        CHECK(b->data != NULL);
        b->cap = ncap;
    }
    memcpy(b->data + b->n, src, (size_t)len);
    b->n += len;
}

static void buf_le32(buf_t *b, uint32_t v) {
    uint8_t t[4];
    AV_WL32(t, v);
    buf_put(b, t, 4);
}

static void buf_be(buf_t *b, int64_t v, int sz) {
    for (int i = sz - 1; i >= 0; i--) {
        uint8_t c = (uint8_t)(v >> (8 * i));
        buf_put(b, &c, 1);
    }
}

static void buf_printf(buf_t *b, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    CHECK(n >= 0 && (size_t)n < sizeof(tmp));
    buf_put(b, tmp, n);
}

static uint8_t *slurp_file(const char *path, int64_t *len_out) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL && fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    CHECK(sz >= 0 && fseek(f, 0, SEEK_SET) == 0);
    uint8_t *d = malloc((size_t)sz + 1);
    CHECK(d != NULL && (sz == 0 || fread(d, 1, (size_t)sz, f) == (size_t)sz));
    d[sz] = 0;
    fclose(f);
    *len_out = sz;
    return d;
}

static void write_file(const char *path, const uint8_t *data, int64_t len) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && (len == 0 || fwrite(data, 1, (size_t)len, f) == (size_t)len) && fclose(f) == 0);
}

static uint32_t crc_add(uint32_t crc, const void *p, size_t n) {
    return av_crc(av_crc_get_table(AV_CRC_32_IEEE), crc, (const uint8_t *)p, n);
}

static void set_ch_layout(AVCodecContext *c, int ch) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 24, 100)
    av_channel_layout_default(&c->ch_layout, ch);
#else
    c->channels = ch;
    c->channel_layout = (uint64_t)av_get_default_channel_layout(ch);
#endif
}

static void copy_ch_layout_frame(AVFrame *f, const AVCodecContext *c) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 24, 100)
    CHECK(av_channel_layout_copy(&f->ch_layout, &c->ch_layout) == 0);
#else
    f->channels = c->channels;
    f->channel_layout = c->channel_layout;
#endif
}

static int64_t open_reader(const char *path, int video, int audio) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {video, audio, 0, 0, 0, 0, 1};
    return pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
}

// Deterministic counting seekable feed server (gives exact requested ranges in 32 KiB chunks).
typedef struct {
    int64_t feed;
    const uint8_t *data;
    int64_t len, sent;
} feed_srv_t;

static void *feed_srv_fn(void *arg) {
    feed_srv_t *s = (feed_srv_t *)arg;
    int64_t range[2] = {0, 0};
    while (pion_ffmpeg_feed_next(s->feed, range) == 1) {
        int64_t off = range[0], left = range[1];
        if (off < 0 || off >= s->len) {
            pion_ffmpeg_feed_fail(s->feed);
            break;
        }
        if (off + left > s->len) left = s->len - off;
        if (left > 0) {
            int32_t rc = pion_ffmpeg_feed_give(s->feed, off, s->data + off, left);
            if (rc == 1) s->sent += left;
        }
    }
    return NULL;
}

static int64_t open_by_feed(const uint8_t *data, int64_t len, int video, int audio, int64_t *sent_out,
                            int64_t *dur_out, int64_t *v_out, int64_t *a_out) {
    feed_srv_t sv = {.feed = pion_ffmpeg_feed_new(len, 60000), .data = data, .len = len, .sent = 0};
    CHECK(sv.feed > 0);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, feed_srv_fn, &sv) == 0);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {video, audio, 0, 0, 0, 0, 1};
    int64_t r = pion_ffmpeg_reader_open_feed(sv.feed, cfg);
    if (r > 0) {
        int64_t info[4] = {0};
        char fmt[PION_FFMPEG_NAME_CAP] = "";
        int n = pion_ffmpeg_reader_info(r, info, fmt);
        if (dur_out) *dur_out = info[0];
        if (v_out) *v_out = info[2];
        if (a_out) *a_out = info[3];
        pion_ffmpeg_reader_close(r);
        r = n;
    }
    pion_ffmpeg_feed_close(sv.feed);
    pthread_join(th, NULL);
    *sent_out = sv.sent;
    return r;
}

static void paint_frame(uint8_t *rgba, int w, int h, int idx) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t *p = rgba + (size_t)(y * w + x) * 4;
            int bar = (x + idx * 5) % w;
            p[0] = (uint8_t)((30 + idx * 17 + bar * 3) & 255);
            p[1] = (uint8_t)((50 + y * 4 + idx * 9) & 255);
            p[2] = (uint8_t)((90 + ((x ^ y) + idx * 13) * 2) & 255);
            p[3] = 255;
        }
    }
}

static void fill_pcm(int16_t *pcm, int start_sample, int frames, int ch) {
    for (int i = 0; i < frames; i++) {
        double v = 0.25 * sin((double)(start_sample + i) * 0.055);
        int16_t s = (int16_t)(v * 30000.0);
        for (int c = 0; c < ch; c++) pcm[i * ch + c] = c == 0 ? s : (int16_t)(s / 2);
    }
}

// Writes a small video (+ optional stereo audio) file via `pion_ffmpeg_writer_open`.
static void write_av_film(const char *path, const char *fmt, const char *venc, const char *vopts,
                          const char *aenc, int w, int h, int fps_num, int fps_den, int frames,
                          int audio_ms) {
    int has_a = aenc != NULL && aenc[0] != 0 && audio_ms > 0;
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS];
    memset(cfg, 0, sizeof(cfg));
    cfg[PION_FFMPEG_WCFG_VIDEO] = 1;
    cfg[PION_FFMPEG_WCFG_WIDTH] = w;
    cfg[PION_FFMPEG_WCFG_HEIGHT] = h;
    cfg[PION_FFMPEG_WCFG_FPS_NUM] = fps_num;
    cfg[PION_FFMPEG_WCFG_FPS_DEN] = fps_den;
    cfg[PION_FFMPEG_WCFG_VBITRATE] = 800000;
    cfg[PION_FFMPEG_WCFG_THREADS] = 1;
    cfg[PION_FFMPEG_WCFG_TRACKS] = has_a ? 1 : 0;
    if (has_a) {
        cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_RATE] = 48000;
        cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CHANNELS] = 2;
        cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_BITRATE] = 0;
    }
    buf_t names = {0};
    buf_put(&names, fmt, (int64_t)strlen(fmt) + 1);
    buf_put(&names, "", 1); // container options
    buf_put(&names, venc, (int64_t)strlen(venc) + 1);
    buf_put(&names, "", 1); // pix_fmt
    buf_put(&names, vopts, (int64_t)strlen(vopts) + 1);
    if (has_a) {
        buf_put(&names, aenc, (int64_t)strlen(aenc) + 1);
        buf_put(&names, "", 1); // audio encoder options
    }
    int64_t mcfg[PION_FFMPEG_MCFG_CELLS] = {0, 0};
    int64_t hnd = pion_ffmpeg_writer_open(path, (int64_t)strlen(path), (const char *)names.data,
                                          names.n, cfg, NULL, 0, mcfg, NULL, 0);
    CHECK(hnd > 0);
    free(names.data);
    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4);
    CHECK(rgba != NULL);
    for (int i = 0; i < frames; i++) {
        paint_frame(rgba, w, h, i);
        CHECK(pion_ffmpeg_writer_video(hnd, rgba, (int64_t)w * h * 4, -1) == 1);
    }
    free(rgba);
    if (has_a) {
        enum { PER = 1152 };
        int16_t pcm[PER * 2];
        int chunks = (int)((int64_t)audio_ms * 48000 / (1000 * PER)) + 1;
        for (int i = 0; i < chunks; i++) {
            fill_pcm(pcm, i * PER, PER, 2);
            CHECK(pion_ffmpeg_writer_audio(hnd, 0, (const uint8_t *)pcm, (int64_t)sizeof(pcm)) == 0);
        }
    }
    CHECK(pion_ffmpeg_writer_finish(hnd) == 0);
    CHECK(pion_ffmpeg_writer_close(hnd) == 0);
}

static int32_t run_remux_clips(const char *out, int32_t which, const char *const *paths,
                               const int64_t *starts, const int64_t *ends, int n_clips) {
    int64_t h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, which, NULL, 0, 0);
    if (h <= 0) return (int32_t)h;
    int32_t rc = 0;
    for (int i = 0; i < n_clips && rc == 0; i++) {
        int64_t actual = 0;
        rc = pion_ffmpeg_remux_add(h, paths[i], (int64_t)strlen(paths[i]), NULL, 0,
                                   starts[i], ends[i], 0, &actual);
    }
    if (rc == 0) rc = pion_ffmpeg_remux_start(h);
    int64_t info[3] = {0};
    if (rc == 0) {
        do {
            rc = pion_ffmpeg_remux_step(h, 40, info);
        } while (rc == 1);
    }
    pion_ffmpeg_remux_close(h);
    return rc;
}

static int32_t add_tc_output(int64_t h, const char *path, const char *venc, const char *aenc,
                             const char *const *maps, int n_maps) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS];
    memset(cfg, 0, sizeof(cfg));
    cfg[PION_FFMPEG_WCFG_VIDEO] = (venc != NULL && venc[0] != 0) ? 1 : 0;
    cfg[PION_FFMPEG_WCFG_THREADS] = 1;
    cfg[PION_FFMPEG_WCFG_TRACKS] = (aenc != NULL && aenc[0] != 0) ? 1 : 0;
    buf_t names = {0}, m = {0};
    buf_put(&names, "", 1); // format from ext
    buf_put(&names, "", 1); // container options
    const char *ve = (venc != NULL) ? venc : "";
    buf_put(&names, ve, (int64_t)strlen(ve) + 1);
    buf_put(&names, "", 1); // pix_fmt
    buf_put(&names, "", 1); // vopts
    if (aenc != NULL && aenc[0] != 0) {
        buf_put(&names, aenc, (int64_t)strlen(aenc) + 1);
        buf_put(&names, "", 1); // aopts
    }
    buf_put(&m, "", 1); // video filter
    buf_put(&m, "", 1); // audio filter
    for (int i = 0; i < n_maps; i++) {
        buf_put(&m, maps[i], (int64_t)strlen(maps[i]) + 1);
    }
    int64_t mcfg[PION_FFMPEG_MCFG_CELLS] = {0, 0};
    int32_t rc = pion_ffmpeg_transcode_output(NULL, h, path, (int64_t)strlen(path), 0,
                                              (const char *)names.data, names.n, cfg,
                                              (const char *)m.data, m.n, NULL, 0, mcfg, NULL, 0, 0);
    free(names.data);
    free(m.data);
    return rc;
}

static int32_t run_tc_one(const char *in_path, int64_t from_us, int64_t to_us, const char *out_path,
                          const char *venc, const char *aenc) {
    int64_t h = pion_ffmpeg_transcode_open(1);
    if (h <= 0) return (int32_t)h;
    int32_t rc = add_tc_output(h, out_path, venc, aenc, NULL, 0);
    if (rc == 0) {
        rc = pion_ffmpeg_transcode_input(h, in_path, (int64_t)strlen(in_path), NULL, 0,
                                         from_us, to_us, 0, NULL, 0);
    }
    if (rc == 0) rc = pion_ffmpeg_transcode_start(h, "", 1, 0);
    int64_t info[4] = {0};
    if (rc == 0) {
        do {
            rc = pion_ffmpeg_transcode_step(h, 40, info);
        } while (rc == 1);
    }
    pion_ffmpeg_transcode_close(h);
    return rc;
}

// ---------------------------------------------------------------------------------------------
// PART 1: AVI (GAB2 text subtitles, XSUB, corrupt index rewind, 8-bit BottomUp palette, feed bytes)
// ---------------------------------------------------------------------------------------------

typedef struct { uint8_t *p; uint32_t n; int key, stream; } avi_chunk_t;
typedef struct { uint8_t strh[56], *strf; uint32_t n_strf; char two[3]; } avi_stream_t;
typedef struct { avi_stream_t s[4]; int n_s; avi_chunk_t *c; int n; } avi_base_t;

enum { AVI_BASES = 4, AVI_XSUB_BASE = AVI_BASES };
static avi_base_t g_avi_base[AVI_BASES + 1];
static const char *AVI_BASE_NAMES[AVI_BASES] = {
    "mpeg4+pcm", "mpeg4bf+mp2", "mpeg2bf+mp2", "mpeg4_longgop+pcm",
};

static void avi_load_base(avi_base_t *b, const char *path) {
    int64_t len = 0;
    uint8_t *d = slurp_file(path, &len);
    memset(b, 0, sizeof(*b));
    b->c = calloc(4096, sizeof(*b->c));
    CHECK(b->c != NULL && len > 12 && memcmp(d, "RIFF", 4) == 0);
    for (int64_t at = 12; at + 8 <= len;) {
        uint32_t n = AV_RL32(d + at + 4);
        if (memcmp(d + at, "LIST", 4) == 0) {
            at += 12;
            continue;
        }
        if (memcmp(d + at, "strh", 4) == 0) {
            CHECK(b->n_s < 4);
            memcpy(b->s[b->n_s].strh, d + at + 8, 56);
        } else if (memcmp(d + at, "strf", 4) == 0) {
            avi_stream_t *s = &b->s[b->n_s++];
            s->n_strf = n;
            s->strf = malloc(n + 1);
            CHECK(s->strf != NULL);
            memcpy(s->strf, d + at + 8, n);
        } else if (d[at] == '0' && d[at + 1] >= '0' && d[at + 1] < '4') {
            CHECK(b->n < 4096);
            avi_chunk_t *c = &b->c[b->n++];
            c->stream = d[at + 1] - '0';
            memcpy(b->s[c->stream].two, d + at + 2, 2);
            c->n = n;
            c->p = malloc(n + 8);
            CHECK(c->p != NULL);
            memcpy(c->p, d + at + 8, n);
        } else if (memcmp(d + at, "idx1", 4) == 0) {
            for (uint32_t i = 0; i < n / 16 && i < (uint32_t)b->n; i++) {
                b->c[i].key = (d[at + 8 + 16 * i + 4] & 0x10) != 0;
            }
        }
        at += 8 + n + (n & 1);
    }
    CHECK(b->n_s > 0 && b->n > 0);
    free(d);
}

static void put_xsub_pkt(buf_t *b, int64_t at_ms, int64_t end_ms, int x, int y, int w, int h) {
    char times[32];
    CHECK(snprintf(times, sizeof(times), "[%02d:%02d:%02d.%03d-%02d:%02d:%02d.%03d]",
                   (int)(at_ms / 3600000), (int)(at_ms / 60000 % 60), (int)(at_ms / 1000 % 60), (int)(at_ms % 1000),
                   (int)(end_ms / 3600000), (int)(end_ms / 60000 % 60), (int)(end_ms / 1000 % 60), (int)(end_ms % 1000)) == 27);
    buf_put(b, times, 27);
    int top_rows = (h + 1) / 2;
    int nums[7] = {w, h, x, y, x + w - 1, y + h - 1, top_rows * 2};
    for (int i = 0; i < 7; i++) {
        uint8_t le[2] = {(uint8_t)nums[i], (uint8_t)(nums[i] >> 8)};
        buf_put(b, le, 2);
    }
    static const uint32_t PAL[4] = {0x00000000u, 0xFFFFFFFFu, 0xFFFF2020u, 0xFF20FF20u};
    for (int i = 0; i < 4; i++) buf_be(b, PAL[i] & 0xFFFFFFu, 3);
    for (int i = 0; i < 4; i++) buf_be(b, PAL[i] >> 24, 1);
    for (int k = 0; k < h; k++) {
        buf_be(b, ((int64_t)w << 2) | 1, 2);
    }
}

static void avi_make_bases(void) {
    char path[512];
    tmp_path(path, sizeof(path), "avi_base.avi");
    write_av_film(path, "avi", "mpeg4", "g=12\nsc_threshold=1000000000", "pcm_s16le", 64, 48, 25, 1, 50, 2000);
    avi_load_base(&g_avi_base[0], path);
    write_av_film(path, "avi", "mpeg4", "g=12\nbf=2\nsc_threshold=1000000000", "mp2", 64, 48, 25, 1, 50, 2000);
    avi_load_base(&g_avi_base[1], path);
    write_av_film(path, "avi", "mpeg2video", "g=12\nbf=2\nsc_threshold=1000000000", "mp2", 64, 48, 25, 1, 40, 1600);
    avi_load_base(&g_avi_base[2], path);
    write_av_film(path, "avi", "mpeg4", "g=120\nsc_threshold=1000000000", "pcm_s16le", 64, 48, 25, 1, 60, 2400);
    avi_load_base(&g_avi_base[3], path);
    unlink(path);

    // Build 1-frame AVI with XSUB stream so FFmpeg writes canonical XSUB strh/strf.
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, "avi", path) >= 0);
    AVStream *vs = avformat_new_stream(out, NULL), *xs = avformat_new_stream(out, NULL);
    CHECK(vs != NULL && xs != NULL);
    vs->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vs->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    vs->codecpar->format = AV_PIX_FMT_BGR24;
    vs->codecpar->bits_per_coded_sample = 24;
    vs->codecpar->width = 64;
    vs->codecpar->height = 48;
    vs->time_base = (AVRational){1, 25};
    xs->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
    xs->codecpar->codec_id = AV_CODEC_ID_XSUB;
    xs->codecpar->codec_tag = MKTAG('D', 'X', 'S', 'A');
    xs->codecpar->width = 64;
    xs->codecpar->height = 48;
    xs->time_base = (AVRational){1, 1000};
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    CHECK(av_new_packet(pkt, 64 * 48 * 3) == 0);
    memset(pkt->data, 0x40, (size_t)pkt->size);
    pkt->stream_index = 0;
    pkt->pts = pkt->dts = 0;
    pkt->flags = AV_PKT_FLAG_KEY;
    CHECK(av_write_frame(out, pkt) >= 0);
    av_packet_unref(pkt);
    buf_t xb = {0};
    put_xsub_pkt(&xb, 0, 300, 4, 2, 8, 4);
    CHECK(av_new_packet(pkt, (int)xb.n) == 0);
    memcpy(pkt->data, xb.data, (size_t)xb.n);
    free(xb.data);
    pkt->stream_index = 1;
    pkt->pts = pkt->dts = 0;
    pkt->flags = AV_PKT_FLAG_KEY;
    CHECK(av_write_frame(out, pkt) >= 0);
    av_packet_unref(pkt);
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
    avi_load_base(&g_avi_base[AVI_XSUB_BASE], path);
    CHECK(g_avi_base[AVI_XSUB_BASE].n_s == 2);
    unlink(path);
}

typedef struct {
    int ass, at, cues, first_ms, step_ms, start_tick, rate;
} avi_text_t;
typedef struct { int at_ms, end_ms, x; } avi_xcue_t;
enum { AVI_MAX_T = 2, AVI_MAX_X = 8 };
enum { AVI_IDX_WHOLE, AVI_IDX_NONE, AVI_IDX_LACKS_X, AVI_IDX_HALF, AVI_IDX_X0_GONE, AVI_IDX_X_SWAP, AVI_IDX_X_PLACE };

typedef struct {
    int base, sound, texts, x_n, x_unmarked, order, idx_mode, abs_idx, empty_vid, junk_pad, big_mb;
    int late[2];
    avi_text_t t[AVI_MAX_T];
    avi_xcue_t x[AVI_MAX_X];
} avi_film_t;

static buf_t make_gab2(const avi_text_t *t, uint32_t *truth_crc_out) {
    buf_t w = {0}, b = {0};
    if (t->ass) {
        const char *hdr = "[Script Info]\nScriptType: v4.00+\n\n[V4+ Styles]\n"
                          "Format: Name, Fontname, Fontsize\nStyle: Default,Arial,16\n\n[Events]\n"
                          "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";
        buf_put(&w, hdr, (int64_t)strlen(hdr));
    }
    uint32_t tcrc = 0;
    for (int i = 0; i < t->cues; i++) {
        int a = t->first_ms + i * t->step_ms, e = a + t->step_ms / 2;
        if (t->ass) {
            a = (a / 10) * 10;
            e = (e / 10) * 10;
            buf_printf(&w, "Dialogue: 0,%d:%02d:%02d.%02d,%d:%02d:%02d.%02d,Default,,0,0,0,,Line %d\n",
                       a / 3600000, a / 60000 % 60, a / 1000 % 60, a % 1000 / 10,
                       e / 3600000, e / 60000 % 60, e / 1000 % 60, e % 1000 / 10, i);
        } else {
            buf_printf(&w, "%d\n%02d:%02d:%02d,%03d --> %02d:%02d:%02d,%03d\nLine %d\n\n", i + 1,
                       a / 3600000, a / 60000 % 60, a / 1000 % 60, a % 1000,
                       e / 3600000, e / 60000 % 60, e / 1000 % 60, e % 1000, i);
        }
        int64_t times[2] = {(int64_t)a * 1000, (int64_t)e * 1000};
        char txt[32];
        int tn = snprintf(txt, sizeof(txt), "Line %d", i);
        tcrc = crc_add(tcrc, times, sizeof(times));
        tcrc = crc_add(tcrc, txt, (size_t)tn + 1);
    }
    if (truth_crc_out) *truth_crc_out = tcrc;
    buf_put(&b, "GAB2\0", 5);
    buf_put(&b, (uint8_t[2]){2, 0}, 2);
    buf_le32(&b, 8);
    buf_put(&b, "e\0n\0g\0\0", 8);
    buf_put(&b, (uint8_t[2]){4, 0}, 2);
    buf_le32(&b, (uint32_t)w.n);
    buf_put(&b, w.data, w.n);
    free(w.data);
    return b;
}

static void avi_patch_list(buf_t *d, int64_t at) { AV_WL32(d->data + at + 4, (uint32_t)(d->n - at - 8)); }

static char g_avi_kinds[16];
static int g_avi_vidx, g_avi_aidx, g_avi_xidx;

static uint8_t *avi_build_bytes(const avi_film_t *f, int plain, int64_t *len_out) {
    typedef struct { const uint8_t *p; uint32_t n; int stream, key, is_junk; uint8_t *own; } out_t;
    out_t *out = calloc(4096, sizeof(*out));
    CHECK(out != NULL);
    const avi_base_t *b = &g_avi_base[f->base], *xb = &g_avi_base[AVI_XSUB_BASE];
    int n_out = 0, n_s = 0, place[8], vid = -1, aud = -1, xs = -1, ts[AVI_MAX_T] = {-1, -1};
    char kinds[8];
    int n_k = 0;
    kinds[n_k++] = 'v';
    if (f->sound && b->n_s > 1) kinds[n_k++] = 'a';
    if (f->x_n > 0) kinds[n_k++] = 'x';
    for (int i = 0; i < f->texts; i++) kinds[n_k++] = (char)('0' + i);
    unsigned o = (unsigned)f->order;
    for (int i = n_k - 1; i > 0; i--) {
        int j = (int)(o % (unsigned)(i + 1));
        o /= (unsigned)(i + 1);
        char c = kinds[i];
        kinds[i] = kinds[j];
        kinds[j] = c;
    }
    memset(g_avi_kinds, 0, sizeof(g_avi_kinds));
    for (int i = 0; i < n_k; i++) {
        char k = kinds[i];
        if (k >= '0' && k <= '9' && plain) continue;
        if (k == 'v') vid = n_s;
        else if (k == 'a') aud = n_s;
        else if (k == 'x') xs = n_s;
        else ts[k - '0'] = n_s;
        g_avi_kinds[n_s] = k;
        place[n_s++] = k;
    }
    g_avi_vidx = vid;
    g_avi_aidx = aud;
    g_avi_xidx = xs;

    static uint8_t *big_frame = NULL;
    if (f->big_mb && big_frame == NULL) {
        big_frame = malloc(320 * 240 * 3);
        CHECK(big_frame != NULL);
        for (int i = 0; i < 320 * 240 * 3; i++) big_frame[i] = (uint8_t)((i * 3) & 255);
    }
    static const uint8_t junk_bytes[32] = {0};

    int pics = 0, x = 0;
    int count = b->n;
    if (f->big_mb) {
        int seen = 0;
        for (int i = 0; i < b->n; i++) {
            seen += b->c[i].stream == 0;
            if (seen > 40) { count = i; break; }
        }
    }
    for (int i = 0; i <= count; i++) {
        for (int k = 0; k < f->texts && !plain; k++) {
            if (f->t[k].at == i || (i == count && f->t[k].at > i)) {
                buf_t w = make_gab2(&f->t[k], NULL);
                out[n_out++] = (out_t){w.data, (uint32_t)w.n, ts[k], 1, 0, w.data};
            }
        }
        if (i == count) break;
        int is_v = b->c[i].stream == 0;
        while (is_v && x < f->x_n && f->x[x].at_ms <= pics * 40) {
            buf_t w = {0};
            put_xsub_pkt(&w, f->x[x].at_ms, f->x[x].end_ms, f->x[x].x, 2, 8, 4);
            out[n_out++] = (out_t){w.data, (uint32_t)w.n, xs, !(f->x_unmarked && x == 0), 0, w.data};
            x++;
        }
        if (is_v && f->empty_vid && pics > 2 && pics % 9 == 0) {
            out[n_out++] = (out_t){junk_bytes, 0, vid, 0, 0, NULL}; // dropped empty 00dc chunk
        }
        if (is_v && f->junk_pad && pics == 4) {
            out[n_out++] = (out_t){junk_bytes, sizeof(junk_bytes), 0, 0, 1, NULL};
        }
        if (f->big_mb && is_v) {
            out[n_out++] = (out_t){big_frame, 320 * 240 * 3, vid, 1, 0, NULL};
        } else if (is_v || aud >= 0) {
            out[n_out++] = (out_t){b->c[i].p, b->c[i].n, is_v ? vid : aud, is_v ? b->c[i].key : 1, 0, NULL};
        }
        pics += is_v;
    }
    for (; x < f->x_n; x++) {
        buf_t w = {0};
        put_xsub_pkt(&w, f->x[x].at_ms, f->x[x].end_ms, f->x[x].x, 2, 8, 4);
        out[n_out++] = (out_t){w.data, (uint32_t)w.n, xs, 1, 0, w.data};
    }

    buf_t d = {0};
    buf_put(&d, "RIFF\0\0\0\0AVI ", 12);
    int64_t hdrl = d.n;
    buf_put(&d, "LIST\0\0\0\0hdrl", 12);
    buf_put(&d, "avih", 4);
    buf_le32(&d, 56);
    uint32_t avih[14] = {40000, 1000000, 0, f->idx_mode == AVI_IDX_NONE ? 0u : 0x110u, (uint32_t)pics,
                         0, (uint32_t)n_s, 1u << 20, f->big_mb ? 320u : 64u, f->big_mb ? 240u : 48u, 0, 0, 0, 0};
    for (int i = 0; i < 14; i++) buf_le32(&d, avih[i]);

    for (int i = 0; i < n_s; i++) {
        int64_t strl = d.n;
        buf_put(&d, "LIST\0\0\0\0strl", 12);
        int k = place[i];
        uint8_t sh[56] = {0};
        const uint8_t *sf = NULL;
        uint32_t n_sf = 0;
        uint8_t raw_bmp[40] = {0};
        if (k == 'v' && f->big_mb) {
            memcpy(sh, "vidsDIB ", 8);
            AV_WL32(sh + 20, 1);
            AV_WL32(sh + 24, 25);
            AV_WL32(sh + 32, (uint32_t)pics);
            AV_WL32(raw_bmp, 40);
            AV_WL32(raw_bmp + 4, 320);
            AV_WL32(raw_bmp + 8, 240);
            AV_WL16(raw_bmp + 12, 1);
            AV_WL16(raw_bmp + 14, 24);
            AV_WL32(raw_bmp + 20, 320 * 240 * 3);
            sf = raw_bmp;
            n_sf = 40;
        } else if (k == 'v' || k == 'a') {
            const avi_stream_t *src = &b->s[k == 'a'];
            memcpy(sh, src->strh, 56);
            uint32_t sc = AV_RL32(sh + 20), rt = AV_RL32(sh + 24);
            if (sc > 0 && f->late[k == 'a'] > 0) {
                AV_WL32(sh + 28, (uint32_t)((int64_t)f->late[k == 'a'] * rt / (1000 * sc)));
            }
            sf = src->strf;
            n_sf = src->n_strf;
        } else if (k == 'x') {
            memcpy(sh, xb->s[1].strh, 56);
            sf = xb->s[1].strf;
            n_sf = xb->s[1].n_strf;
        } else {
            const avi_text_t *t = &f->t[k - '0'];
            memcpy(sh, "txts\0\0\0\0", 8);
            AV_WL32(sh + 20, 1);
            AV_WL32(sh + 24, (uint32_t)t->rate);
            AV_WL32(sh + 28, (uint32_t)t->start_tick);
            AV_WL32(sh + 32, 1);
        }
        buf_put(&d, "strh", 4);
        buf_le32(&d, 56);
        buf_put(&d, sh, 56);
        buf_put(&d, "strf", 4);
        buf_le32(&d, n_sf);
        buf_put(&d, sf, n_sf);
        if (n_sf & 1) buf_put(&d, "", 1);
        avi_patch_list(&d, strl);
    }
    avi_patch_list(&d, hdrl);

    int64_t movi = d.n;
    buf_put(&d, "LIST\0\0\0\0movi", 12);
    typedef struct { char id[5]; uint32_t flags, off, sz; int stream; } idx_t;
    idx_t *idx = calloc((size_t)n_out + 1, sizeof(*idx));
    CHECK(idx != NULL);
    int n_idx = 0;
    for (int i = 0; i < n_out; i++) {
        if (out[i].is_junk) {
            buf_put(&d, "JUNK", 4);
            buf_le32(&d, out[i].n);
            buf_put(&d, out[i].p, out[i].n);
            if (out[i].n & 1) buf_put(&d, "", 1);
            continue;
        }
        int s = out[i].stream, k = place[s];
        const char *two = k == 'v' ? (f->big_mb ? "db" : b->s[0].two) : k == 'a' ? b->s[1].two : k == 'x' ? "sb" : "tx";
        char id[8];
        snprintf(id, sizeof(id), "%02d%s", s, two);
        uint32_t off = (uint32_t)(f->abs_idx ? d.n : d.n - (movi + 8));
        buf_put(&d, id, 4);
        buf_le32(&d, out[i].n);
        buf_put(&d, out[i].p, out[i].n);
        if (out[i].n & 1) buf_put(&d, "", 1);
        memcpy(idx[n_idx].id, id, 5);
        idx[n_idx].flags = out[i].key ? 0x10u : 0u;
        idx[n_idx].off = off;
        idx[n_idx].sz = out[i].n;
        idx[n_idx].stream = s;
        n_idx++;
        free(out[i].own);
    }
    avi_patch_list(&d, movi);

    if (f->idx_mode != AVI_IDX_NONE) {
        int m = n_idx;
        if (f->idx_mode == AVI_IDX_HALF) m = n_idx / 2;
        if (f->idx_mode == AVI_IDX_X_SWAP && xs >= 0) {
            int first = -1, second = -1;
            for (int i = 0; i < m; i++) {
                if (idx[i].stream == xs) {
                    if (first < 0) first = i;
                    else { second = i; break; }
                }
            }
            if (first >= 0 && second >= 0) {
                idx_t tmp = idx[first];
                idx[first] = idx[second];
                idx[second] = tmp;
            }
        }
        int64_t iat = d.n;
        buf_put(&d, "idx1\0\0\0\0", 8);
        int seen_x = 0;
        for (int i = 0; i < m; i++) {
            if (f->idx_mode == AVI_IDX_LACKS_X && idx[i].stream == xs) continue;
            if (f->idx_mode == AVI_IDX_X0_GONE && idx[i].stream == xs && seen_x++ == 0) continue;
            uint32_t off = idx[i].off;
            if (f->idx_mode == AVI_IDX_X_PLACE && idx[i].stream == xs && seen_x++ == 1) off += 4;
            buf_put(&d, idx[i].id, 4);
            buf_le32(&d, idx[i].flags);
            buf_le32(&d, off);
            buf_le32(&d, idx[i].sz);
        }
        avi_patch_list(&d, iat);
    }
    avi_patch_list(&d, 0);
    free(idx);
    free(out);
    *len_out = d.n;
    return d.data;
}

typedef struct { int n; uint32_t crc; } sum_t;

static void avi_read_reader(int64_t r, int max_n, sum_t s[2], int32_t *err_out) {
    *err_out = 0;
    for (int i = 0; i < max_n; i++) {
        int64_t info[9] = {0};
        uint8_t *out = NULL;
        int64_t n = pion_ffmpeg_reader_next(r, &out, info);
        if (n <= 0) {
            *err_out = (int32_t)n;
            break;
        }
        int k = info[0] == PION_FFMPEG_KIND_AUDIO;
        s[k].n++;
        info[8] = 0; // normalize stream index between W and P
        s[k].crc = crc_add(s[k].crc, info, sizeof(info));
        s[k].crc = crc_add(s[k].crc, out, (size_t)n);
        pion_ffmpeg_free(out);
    }
}

static void avi_inspect_fp(const char *path, int decode, int stream, int64_t from_us,
                           char *out_buf, size_t cap) {
    int64_t h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, decode, stream, from_us, U, 1);
    if (h <= 0) {
        snprintf(out_buf, cap, "rc=%" PRId64, h);
        return;
    }
    sum_t s[2] = {{0}, {0}}; // video, audio (exclude text subtitles so W == P invariant holds)
    int32_t rc = 0;
    for (int i = 0; i < 4000; i++) {
        int64_t info[11] = {0};
        uint8_t *data = NULL;
        char names[5 * PION_FFMPEG_NAME_CAP] = "";
        rc = decode ? pion_ffmpeg_inspect_next_frame(h, info, names)
                    : pion_ffmpeg_inspect_next_packet_data(h, info, &data, NULL, NULL);
        if (rc <= 0) break;
        if (info[1] == PION_FFMPEG_KIND_VIDEO || info[1] == PION_FFMPEG_KIND_AUDIO) {
            int k = info[1] == PION_FFMPEG_KIND_AUDIO;
            s[k].n++;
            info[0] = 0; // normalize stream index
            if (!decode) info[6] = 0; // normalize file pos (differs when GAB2 chunk is present)
            s[k].crc = crc_add(s[k].crc, info, sizeof(info));
            if (data != NULL) s[k].crc = crc_add(s[k].crc, data, (size_t)info[5]);
        }
        pion_ffmpeg_free(data);
    }
    pion_ffmpeg_inspect_close(h);
    snprintf(out_buf, cap, "rc=%d v=%d:%08x a=%d:%08x", rc, s[0].n, s[0].crc, s[1].n, s[1].crc);
}

static void avi_xsub_seq(int64_t r, char *out, size_t cap, int limit) {
    size_t pos = 0;
    out[0] = 0;
    for (int i = 0; i < limit; i++) {
        uint8_t *data = NULL;
        int64_t info[5] = {0};
        int64_t sz = pion_ffmpeg_reader_bitmap(r, &data, info);
        if (sz <= 0) {
            pos += (size_t)snprintf(out + pos, cap - pos, "%s", sz == 0 ? "." : "!");
            if (sz == 0 || i > 32) return;
            continue;
        }
        int64_t x = 0;
        if (info[4] > 0 && sz >= 40) memcpy(&x, data, 8);
        pos += (size_t)snprintf(out + pos, cap - pos, "%" PRId64 ",", x);
        pion_ffmpeg_free(data);
        if (pos + 16 > cap) return;
    }
}

static void avi_check_xsub(const char *case_id, const char *subcat, const char *path,
                           int x_idx, const avi_film_t *f, int thorough) {
    if (f->x_n <= 0 || x_idx < 0) return;
    int64_t r = open_reader(path, 0, 0);
    if (r <= 0) {
        printf("REC\tavi\t%s\t%s\txsub_open\tBAD\trc=%" PRId64 "\n", subcat, case_id, r);
        return;
    }
    int32_t rc = pion_ffmpeg_reader_bitmaps(r, x_idx, PION_FFMPEG_TRANSFER_SDR);
    if (rc != 0) {
        printf("REC\tavi\t%s\t%s\txsub_init\tBAD\trc=%d\n", subcat, case_id, rc);
        pion_ffmpeg_reader_close(r);
        return;
    }
    char got[512], want[512];
    avi_xsub_seq(r, got, sizeof(got), 64);
    size_t wp = 0;
    for (int i = 0; i < f->x_n; i++) wp += (size_t)snprintf(want + wp, sizeof(want) - wp, "%d,", f->x[i].x);
    snprintf(want + wp, sizeof(want) - wp, ".");
    int ok = strcmp(got, want) == 0;
    printf("REC\tavi\t%s\t%s\txsub_straight\t%s\t%s\n", subcat, case_id, ok ? "OK" : "BAD", got);

    static const int TO[] = {0, 250, 900, 0, 500, 1400};
    int nj = thorough ? 6 : 3;
    for (int j = 0; j < nj; j++) {
        int to_ms = TO[j];
        int32_t src = pion_ffmpeg_reader_seek(r, (int64_t)to_ms * 1000);
        avi_xsub_seq(r, got, sizeof(got), 64);
        wp = 0;
        for (int i = 0; i < f->x_n; i++) {
            if (f->x[i].end_ms > to_ms) wp += (size_t)snprintf(want + wp, sizeof(want) - wp, "%d,", f->x[i].x);
        }
        snprintf(want + wp, sizeof(want) - wp, ".");
        int jok = src == 0 && strcmp(got, want) == 0;
        printf("REC\tavi\t%s\t%s\txsub_seek_%d_%dms\t%s\trc=%d seq=%s\n", subcat, case_id, j, to_ms,
               jok ? "OK" : "BAD", src, got);
    }
    pion_ffmpeg_reader_close(r);
}

static avi_film_t avi_make_case(int seed) {
    rng_seed((uint64_t)seed + 101500ULL);
    avi_film_t f;
    memset(&f, 0, sizeof(f));
    if (seed == 0) {
        // Double GAB2 (SRT + ASS), interleaved + trailing, whole index.
        f.base = 1; f.sound = 1; f.texts = 2; f.idx_mode = AVI_IDX_WHOLE;
        f.t[0] = (avi_text_t){0, 8, 4, 200, 350, 0, 1000};
        f.t[1] = (avi_text_t){1, 9999, 3, 400, 400, 500, 1000};
    } else if (seed == 1) {
        // Non-zero starting clock + dropped empty 00dc chunks + JUNK + long GOP.
        f.base = 3; f.sound = 1; f.texts = 1; f.empty_vid = 1; f.junk_pad = 1; f.idx_mode = AVI_IDX_WHOLE;
        f.t[0] = (avi_text_t){0, 14, 5, 100, 300, 90000, 90000};
    } else if (seed == 2) {
        // XSUB + GAB2 interleaved.
        f.base = 0; f.sound = 1; f.texts = 1; f.x_n = 5; f.x_unmarked = 1; f.idx_mode = AVI_IDX_WHOLE;
        f.t[0] = (avi_text_t){1, 6, 4, 150, 350, 25, 25};
        for (int i = 0; i < 5; i++) f.x[i] = (avi_xcue_t){100 + i * 320, 260 + i * 320, 2 + i * 4};
    } else if (seed == 3) {
        // >5 MB seekable-feed film (26 x 230 KB raw frames ≈ 6 MB) with trailing GAB2.
        f.base = 0; f.sound = 1; f.texts = 1; f.big_mb = 1; f.idx_mode = AVI_IDX_WHOLE;
        f.t[0] = (avi_text_t){0, 9999, 3, 200, 250, 0, 1000};
    } else {
        f.base = rng_below(AVI_BASES);
        f.sound = rng_below(5) != 0;
        f.texts = 1 + rng_below(2);
        f.x_n = rng_below(3) == 0 ? 3 + rng_below(4) : 0;
        f.x_unmarked = rng_below(2);
        f.order = rng_below(120);
        f.empty_vid = rng_below(3) == 0;
        f.junk_pad = rng_below(3) == 0;
        f.abs_idx = rng_below(4) == 0;
        f.late[0] = PICK(0, 0, 0, 400);
        f.late[1] = PICK(0, 0, 0, 400);
        f.idx_mode = rng_below(5) == 0 ? AVI_IDX_NONE : AVI_IDX_WHOLE;
        for (int i = 0; i < f.texts; i++) {
            static const int RATES[] = {1000, 25, 90000, 100};
            int r = RATES[rng_below(4)];
            f.t[i] = (avi_text_t){
                .ass = rng_below(2),
                .at = PICK(0, 4, 15, 30, 9999),
                .cues = 2 + rng_below(5),
                .first_ms = PICK(0, 120, 350),
                .step_ms = PICK(200, 350, 500),
                .start_tick = rng_below(2) ? 0 : r * PICK(1, 2) / 2,
                .rate = r,
            };
        }
        int at_ms = 80;
        for (int i = 0; i < f.x_n; i++) {
            int dur = 120 + rng_below(180);
            f.x[i] = (avi_xcue_t){at_ms, at_ms + dur, 2 + i * 4};
            at_ms += dur + 40 + rng_below(120);
        }
    }
    return f;
}

static void avi_run_film(int seed) {
    avi_film_t f = avi_make_case(seed);
    char cid[32];
    snprintf(cid, sizeof(cid), "avi_%d", seed);
    printf("DESC\tavi\t%s\tbase=%s texts=%d xsub=%d empty=%d big=%d idx=%d\n",
           cid, AVI_BASE_NAMES[f.base], f.texts, f.x_n, f.empty_vid, f.big_mb, f.idx_mode);

    char wp[512], pp[512];
    tmp_path(wp, sizeof(wp), "avi_w.avi");
    tmp_path(pp, sizeof(pp), "avi_p.avi");
    int64_t wlen = 0, plen = 0;
    uint8_t *wbytes = avi_build_bytes(&f, 0, &wlen);
    char w_kinds[16];
    int w_vidx = g_avi_vidx, w_aidx = g_avi_aidx, w_xidx = g_avi_xidx;
    memcpy(w_kinds, g_avi_kinds, sizeof(w_kinds));
    uint8_t *pbytes = avi_build_bytes(&f, 1, &plen);
    int p_vidx = g_avi_vidx, p_aidx = g_avi_aidx;
    write_file(wp, wbytes, wlen);
    write_file(pp, pbytes, plen);

    // 1. Seekable feed open read bytes (W and P).
    int64_t wsent = 0, psent = 0;
    int64_t wrc = open_by_feed(wbytes, wlen, 1, f.sound, &wsent, NULL, NULL, NULL);
    int64_t prc = open_by_feed(pbytes, plen, 1, f.sound, &psent, NULL, NULL, NULL);
    printf("BYTES\tavi\t%s\tfeed_W\t%" PRId64 "\t%" PRId64 "\n", cid, wsent, wlen);
    printf("BYTES\tavi\t%s\tfeed_P\t%" PRId64 "\t%" PRId64 "\n", cid, psent, plen);
    printf("REC\tavi\ttext\t%s\tfeed_open\t%s\tw=%" PRId64 " p=%" PRId64 "\n", cid,
           (wrc > 0 && prc > 0) ? "OK" : "BAD", wrc > 0 ? 1 : wrc, prc > 0 ? 1 : prc);

    // 2. Reader straight + seeks (W vs P).
    static const int64_t JUMPS[] = {0, 700000, 40000, 1200000, 0};
    int64_t rw = open_reader(wp, 1, f.sound), rp = open_reader(pp, 1, f.sound);
    if (rw > 0 && rp > 0) {
        sum_t sw[2] = {{0}, {0}}, sp[2] = {{0}, {0}};
        int32_t ew = 0, ep = 0;
        avi_read_reader(rw, 4000, sw, &ew);
        avi_read_reader(rp, 4000, sp, &ep);
        char ws[128], ps[128];
        snprintf(ws, sizeof(ws), "rc=%d v=%d:%08x a=%d:%08x", ew, sw[0].n, sw[0].crc, sw[1].n, sw[1].crc);
        snprintf(ps, sizeof(ps), "rc=%d v=%d:%08x a=%d:%08x", ep, sp[0].n, sp[0].crc, sp[1].n, sp[1].crc);
        printf("WP\t%s\treader_straight\t%s\t%s\n", cid, ws, ps);
        for (size_t j = 0; j < sizeof(JUMPS) / sizeof(JUMPS[0]); j++) {
            int32_t jrw = pion_ffmpeg_reader_seek(rw, JUMPS[j]);
            int32_t jrp = pion_ffmpeg_reader_seek(rp, JUMPS[j]);
            sum_t jw[2] = {{0}, {0}}, jp[2] = {{0}, {0}};
            int32_t jew = 0, jep = 0;
            if (jrw == 0) avi_read_reader(rw, 4000, jw, &jew);
            if (jrp == 0) avi_read_reader(rp, 4000, jp, &jep);
            char sub[32];
            snprintf(sub, sizeof(sub), "reader_seek_%zu", j);
            snprintf(ws, sizeof(ws), "s=%d rc=%d v=%d:%08x a=%d:%08x", jrw, jew, jw[0].n, jw[0].crc, jw[1].n, jw[1].crc);
            snprintf(ps, sizeof(ps), "s=%d rc=%d v=%d:%08x a=%d:%08x", jrp, jep, jp[0].n, jp[0].crc, jp[1].n, jp[1].crc);
            printf("WP\t%s\t%s\t%s\t%s\n", cid, sub, ws, ps);
        }
    } else {
        printf("REC\tavi\ttext\t%s\treader_open\tBAD\tw=%" PRId64 " p=%" PRId64 "\n", cid, rw, rp);
    }
    if (rw > 0) pion_ffmpeg_reader_close(rw);
    if (rp > 0) pion_ffmpeg_reader_close(rp);

    // 3. PacketReader (all streams, mid-file 700ms, single-stream video/audio start) + FrameReader.
    char ws[128], ps[128];
    avi_inspect_fp(wp, 0, -1, U, ws, sizeof(ws));
    avi_inspect_fp(pp, 0, -1, U, ps, sizeof(ps));
    printf("WP\t%s\tpkt_all\t%s\t%s\n", cid, ws, ps);

    avi_inspect_fp(wp, 0, -1, 700000, ws, sizeof(ws));
    avi_inspect_fp(pp, 0, -1, 700000, ps, sizeof(ps));
    printf("WP\t%s\tpkt_700ms\t%s\t%s\n", cid, ws, ps);

    avi_inspect_fp(wp, 0, w_vidx, 700000, ws, sizeof(ws));
    avi_inspect_fp(pp, 0, p_vidx, 700000, ps, sizeof(ps));
    printf("WP\t%s\tpkt_single_v\t%s\t%s\n", cid, ws, ps);
    if (f.sound && w_aidx >= 0 && p_aidx >= 0) {
        avi_inspect_fp(wp, 0, w_aidx, 700000, ws, sizeof(ws));
        avi_inspect_fp(pp, 0, p_aidx, 700000, ps, sizeof(ps));
        printf("WP\t%s\tpkt_single_a\t%s\t%s\n", cid, ws, ps);
    }

    avi_inspect_fp(wp, 1, -1, U, ws, sizeof(ws));
    avi_inspect_fp(pp, 1, -1, U, ps, sizeof(ps));
    printf("WP\t%s\tfrm_all\t%s\t%s\n", cid, ws, ps);

    // 4. `read_subtitles` cue-by-cue vs ground truth for every GAB2 text stream.
    for (int i = 0; w_kinds[i] != 0; i++) {
        if (w_kinds[i] < '0' || w_kinds[i] > '9') continue;
        int ti = w_kinds[i] - '0';
        uint32_t want_crc = 0;
        buf_t dummy = make_gab2(&f.t[ti], &want_crc);
        free(dummy.data);
        uint8_t *data = NULL;
        int64_t n = pion_ffmpeg_subtitles(wp, (int64_t)strlen(wp), NULL, 0, i, &data);
        uint32_t got_crc = 0;
        if (n > 0 && data != NULL) {
            const char *txt = (const char *)data + n * 16;
            for (int64_t c = 0; c < n; c++) {
                got_crc = crc_add(got_crc, data + c * 16, 16);
                got_crc = crc_add(got_crc, txt, strlen(txt) + 1);
                txt += strlen(txt) + 1; // plain
                txt += strlen(txt) + 1; // styled
            }
        }
        pion_ffmpeg_free(data);
        int ok = (n == f.t[ti].cues && got_crc == want_crc);
        printf("REC\tavi\tsubtitles\t%s\tcues_%d\t%s\tn=%" PRId64 "/%d crc=%08x/%08x\n",
               cid, ti, ok ? "OK" : "BAD", n, f.t[ti].cues, got_crc, want_crc);
    }

    // 5. XSUB bitmaps on W (when present).
    if (f.x_n > 0) avi_check_xsub(cid, "xsub", wp, w_xidx, &f, 0);

    // 6. Remuxer copy of plain AVI (video + audio) into MKV and decoded frame-by-frame CRC check.
    {
        char cp[512];
        tmp_path(cp, sizeof(cp), "avi_copy.mkv");
        const char *p1[1] = {pp};
        int64_t s1[1] = {0}, e1[1] = {U};
        int32_t rc = run_remux_clips(cp, PION_FFMPEG_COPY_ALL, p1, s1, e1, 1);
        sum_t cs[2] = {{0}, {0}};
        int32_t cerr = 0;
        int64_t rcp = (rc == 0) ? open_reader(cp, 1, f.sound) : -1;
        if (rcp > 0) {
            avi_read_reader(rcp, 4000, cs, &cerr);
            pion_ffmpeg_reader_close(rcp);
        }
        int cok = (rc == 0 && rcp > 0 && cerr == 0 && cs[0].n > 0 && (!f.sound || cs[1].n > 0));
        printf("REC\tavi\tremux\t%s\tremux_copy\t%s\trc=%d rd=%d v=%d:%08x a=%d:%08x\n",
               cid, cok ? "OK" : "BAD", rc, rcp > 0 ? cerr : (int32_t)rcp,
               cs[0].n, cs[0].crc, cs[1].n, cs[1].crc);
        unlink(cp);
    }

    unlink(wp);
    unlink(pp);
    free(wbytes);
    free(pbytes);
}

static void avi_run_corrupt_index(void) {
    static const struct { const char *name; int idx_mode; int with_text; } MODES[] = {
        {"idx_none", AVI_IDX_NONE, 0},
        {"idx_none_text", AVI_IDX_NONE, 1},
        {"idx_lacks_x", AVI_IDX_LACKS_X, 0},
        {"idx_x0_gone", AVI_IDX_X0_GONE, 1},
        {"idx_x_swap", AVI_IDX_X_SWAP, 0},
        {"idx_half", AVI_IDX_HALF, 1},
    };
    char path[512];
    tmp_path(path, sizeof(path), "avi_dmg.avi");
    for (size_t i = 0; i < sizeof(MODES) / sizeof(MODES[0]); i++) {
        avi_film_t f;
        memset(&f, 0, sizeof(f));
        f.base = 0;
        f.sound = 1;
        f.texts = MODES[i].with_text;
        f.x_n = 5;
        f.idx_mode = MODES[i].idx_mode;
        f.t[0] = (avi_text_t){0, 12, 3, 150, 350, 0, 1000};
        for (int k = 0; k < 5; k++) f.x[k] = (avi_xcue_t){100 + k * 280, 240 + k * 280, 2 + k * 4};
        int64_t len = 0;
        uint8_t *bytes = avi_build_bytes(&f, 0, &len);
        int x_idx = g_avi_xidx;
        write_file(path, bytes, len);
        printf("DESC\tavi\t%s\tcorrupt index mode=%d with_text=%d\n", MODES[i].name, f.idx_mode, f.texts);
        avi_check_xsub(MODES[i].name, "corrupt_idx", path, x_idx, &f, 1);
        unlink(path);
        free(bytes);
    }
}

static int avi_read_grey(int64_t r) {
    uint8_t *out = NULL;
    int64_t info[9] = {0};
    while (1) {
        int64_t n = pion_ffmpeg_reader_next(r, &out, info);
        if (n <= 0) return -1;
        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
            int g = out[0];
            pion_ffmpeg_free(out);
            return g;
        }
        pion_ffmpeg_free(out);
    }
}

static void avi_run_palette_one(int bits, int up, int in_file, int pad, int whole_size, int entries, const char *cid) {
    enum { N = 12, ANEW = 6 };
    const int greys[2][3] = {{40, 100, 160}, {60, 120, 180}};
    uint32_t fsz = (uint32_t)(16 * 16 * bits / 8);
    buf_t d = {0}, strf = {0};
    uint8_t bmp[40] = {0};
    AV_WL32(bmp + 4, 16);
    AV_WL32(bmp + 8, (uint32_t)(up ? 16 : -16));
    AV_WL16(bmp + 12, 1);
    AV_WL16(bmp + 14, (uint16_t)bits);
    AV_WL32(bmp + 20, fsz);
    AV_WL32(bmp + 32, (uint32_t)entries);
    buf_put(&strf, bmp, 40);
    for (int i = 0; i < entries; i++) {
        uint32_t g = (i >= 1 && i <= 3) ? (uint32_t)greys[0][i - 1] * 0x010101u : (i == 0 && bits == 1 ? 0x282828u : 0u);
        buf_le32(&strf, (bits == 1 && i == 1) ? 0x646464u : g);
    }
    for (int i = 0; i < in_file; i++) {
        buf_put(&strf, "BottomUp", 9);
        for (int k = 0; k < pad; k++) buf_put(&strf, "", 1);
    }
    uint32_t n = (uint32_t)strf.n;
    AV_WL32(strf.data, whole_size ? n : 40u);

    buf_put(&d, "RIFF\0\0\0\0AVI LIST\0\0\0\0hdrl", 24);
    buf_put(&d, "avih", 4);
    buf_le32(&d, 56);
    uint32_t avih[14] = {40000, 1000000, 0, 0x110, N, 0, 1, 1u << 20, 16, 16, 0, 0, 0, 0};
    for (int i = 0; i < 14; i++) buf_le32(&d, avih[i]);
    int64_t strl = d.n;
    buf_put(&d, "LIST\0\0\0\0strl", 12);
    uint8_t sh[56] = {0};
    memcpy(sh, "vids", 4);
    AV_WL32(sh + 20, 1);
    AV_WL32(sh + 24, 25);
    AV_WL32(sh + 32, N);
    buf_put(&d, "strh", 4);
    buf_le32(&d, 56);
    buf_put(&d, sh, 56);
    buf_put(&d, "strf", 4);
    buf_le32(&d, n + (whole_size && (n & 1) ? 1u : 0u));
    buf_put(&d, strf.data, n);
    if (n & 1) buf_put(&d, "", 1);
    avi_patch_list(&d, strl);
    avi_patch_list(&d, 12);

    int64_t movi = d.n;
    buf_put(&d, "LIST\0\0\0\0movi", 12);
    struct { char id[5]; uint32_t at, sz, key; } idx[N + 2];
    int ni = 0, shown = bits == 1 ? 2 : 3;
    for (int i = 0; i < N; i++) {
        if (i == ANEW && bits > 1) {
            memcpy(idx[ni].id, "00pc", 5);
            idx[ni].at = (uint32_t)(d.n - movi - 8);
            idx[ni].sz = 16;
            idx[ni++].key = 0x100u;
            buf_put(&d, "00pc", 4);
            buf_le32(&d, 16);
            buf_put(&d, "\1\3\0\0", 4);
            for (int c = 0; c < 3; c++) buf_le32(&d, (uint32_t)greys[1][c] * 0x010101u);
        }
        memcpy(idx[ni].id, "00db", 5);
        idx[ni].at = (uint32_t)(d.n - movi - 8);
        idx[ni].sz = fsz;
        idx[ni++].key = 0x10u;
        buf_put(&d, "00db", 4);
        buf_le32(&d, fsz);
        int pix = bits == 1 ? i % 2 : 1 + i % shown;
        uint8_t v = (uint8_t)(bits == 8 ? pix : bits == 4 ? pix * 0x11 : pix ? 0xFF : 0);
        for (uint32_t b = 0; b < fsz; b++) buf_put(&d, &v, 1);
    }
    avi_patch_list(&d, movi);
    int64_t iat = d.n;
    buf_put(&d, "idx1\0\0\0\0", 8);
    for (int i = 0; i < ni; i++) {
        buf_put(&d, idx[i].id, 4);
        buf_le32(&d, idx[i].key);
        buf_le32(&d, idx[i].at);
        buf_le32(&d, idx[i].sz);
    }
    avi_patch_list(&d, iat);
    avi_patch_list(&d, 0);

    char path[512];
    tmp_path(path, sizeof(path), "avi_pal.avi");
    write_file(path, d.data, d.n);
    printf("DESC\tavi\t%s\t%dbit up=%d suffix=%d pad=%d whole=%d entries=%d\n",
           cid, bits, up, in_file, pad, whole_size, entries);

    int want[N];
    for (int i = 0; i < N; i++) want[i] = bits == 1 ? (i % 2 ? 100 : 40) : greys[i >= ANEW][i % shown];
    static const char *WAYS[3] = {"straight", "jump_back", "jump_first"};
    for (int way = 0; way < 3; way++) {
        int got[N];
        for (int i = 0; i < N; i++) got[i] = -1;
        if (way < 2) {
            int64_t r = open_reader(path, 1, 0);
            if (r > 0) {
                for (int i = 0; i < N; i++) got[i] = avi_read_grey(r);
                if (way == 1) {
                    for (int i = N - 1; i >= 0; i--) {
                        got[i] = pion_ffmpeg_reader_seek(r, (int64_t)i * 40000) == 0 ? avi_read_grey(r) : -1;
                    }
                }
                pion_ffmpeg_reader_close(r);
            }
        } else {
            for (int i = 0; i < ANEW; i++) {
                int64_t r = open_reader(path, 1, 0);
                if (r > 0) {
                    got[i] = pion_ffmpeg_reader_seek(r, (int64_t)i * 40000) == 0 ? avi_read_grey(r) : -1;
                    pion_ffmpeg_reader_close(r);
                }
            }
        }
        int lim = way == 2 ? ANEW : N, wrong = 0;
        for (int i = 0; i < lim; i++) wrong += abs(got[i] - want[i]) > 1;
        printf("REC\tavi\tpalette\t%s\t%s\t%s\twrong=%d [%d,%d,%d,%d,%d,%d,%d]\n",
               cid, WAYS[way], wrong == 0 ? "OK" : "BAD", wrong,
               got[0], got[1], got[2], got[3], got[4], got[5], got[6]);
    }
    unlink(path);
    free(d.data);
    free(strf.data);
}

static void avi_run_palettes(void) {
    avi_run_palette_one(8, 1, 0, 0, 0, 256, "pal_8_up_plain");
    avi_run_palette_one(8, 0, 0, 0, 0, 256, "pal_8_down_plain");
    avi_run_palette_one(8, 1, 1, 0, 1, 256, "pal_8_up_word_whole");
    avi_run_palette_one(8, 1, 1, 0, 0, 256, "pal_8_up_word_40");
    avi_run_palette_one(8, 1, 1, 1, 0, 256, "pal_8_up_word_pad");
    avi_run_palette_one(8, 1, 2, 0, 1, 256, "pal_8_up_2words_whole");
    avi_run_palette_one(8, 0, 1, 1, 0, 256, "pal_8_down_word_pad");
    avi_run_palette_one(8, 1, 1, 0, 1, 16,  "pal_8_16c_word");
    avi_run_palette_one(8, 1, 1, 1, 0, 254, "pal_8_254c_word_pad");
    avi_run_palette_one(4, 1, 1, 0, 1, 16,  "pal_4_up_word");
    avi_run_palette_one(1, 1, 1, 0, 1, 2,   "pal_1_up_word");
}

static void cmd_avi(int from, int count, int extras) {
    avi_make_bases();
    for (int s = from; s < from + count; s++) avi_run_film(s);
    if (extras) {
        avi_run_corrupt_index();
        avi_run_palettes();
    }
}

// ---------------------------------------------------------------------------------------------
// PART 2: MP4 / MOV (B-frame edit lists, long audio tail lag, out-of-order held, Transcoder::stop)
// ---------------------------------------------------------------------------------------------

typedef struct {
    int n;
    int64_t pts[128];
    uint32_t crc[128];
    int a_n;
    uint32_t a_crc;
} shown_t;

static int mp4_play(const char *path, shown_t *s) {
    memset(s, 0, sizeof(*s));
    int64_t r = open_reader(path, 1, 1);
    if (r <= 0) return (int)r;
    int64_t info[9] = {0}, got = 0;
    uint8_t *out = NULL;
    while ((got = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        if (info[0] == PION_FFMPEG_KIND_VIDEO && s->n < 128) {
            s->pts[s->n] = info[1];
            s->crc[s->n] = crc_add(0, out, (size_t)got);
            s->n++;
        } else if (info[0] == PION_FFMPEG_KIND_AUDIO) {
            s->a_n++;
            info[8] = 0;
            s->a_crc = crc_add(s->a_crc, info, sizeof(info));
            s->a_crc = crc_add(s->a_crc, out, (size_t)got);
        }
        pion_ffmpeg_free(out);
    }
    pion_ffmpeg_reader_close(r);
    return (int)got;
}

static uint32_t shown_digest(const shown_t *s, int64_t shift_us) {
    uint32_t c = 0;
    int lim = s->n;
    if (lim < 0) lim = 0;
    if (lim > 128) lim = 128;
    for (int i = 0; i < lim; i++) {
        int64_t p = (s->pts[i] - shift_us) / 1000; // ms granularity for container parity
        c = crc_add(c, &p, sizeof(p));
        c = crc_add(c, &s->crc[i], sizeof(s->crc[i]));
    }
    return c;
}

static uint8_t *mp4_find_box(uint8_t *p, int64_t len, const char *name) {
    for (int64_t i = 0; i + 8 <= len; i++) {
        if (memcmp(p + i + 4, name, 4) == 0) {
            uint32_t sz = AV_RB32(p + i);
            if (sz >= 8 && i + sz <= len) return p + i + 8;
        }
    }
    return NULL;
}

static void mp4_patch_elst_1(const char *path, int64_t shown_frames, int fps_num, int fps_den) {
    int64_t len = 0;
    uint8_t *raw = slurp_file(path, &len);
    uint8_t *elst = mp4_find_box(raw, len, "elst");
    uint8_t *mvhd = mp4_find_box(raw, len, "mvhd");
    CHECK(elst != NULL && mvhd != NULL && elst[0] == 0 && elst[7] == 1 && mvhd[0] == 0);
    uint32_t mvhd_ts = AV_RB32(mvhd + 12);
    int64_t dur = av_rescale_rnd(shown_frames * (int64_t)fps_den, mvhd_ts, fps_num, AV_ROUND_DOWN);
    AV_WB32(elst + 8, (uint32_t)dur);
    write_file(path, raw, len);
    free(raw);
}

static void mp4_set_elst_ms(const char *path, int64_t ms) {
    int64_t len = 0;
    uint8_t *raw = slurp_file(path, &len);
    uint8_t *elst = mp4_find_box(raw, len, "elst");
    uint8_t *mvhd = mp4_find_box(raw, len, "mvhd");
    CHECK(elst != NULL && mvhd != NULL && elst[0] == 0 && elst[7] == 1 && mvhd[0] == 0);
    uint32_t mvhd_ts = AV_RB32(mvhd + 12);
    AV_WB32(elst + 8, (uint32_t)(ms * (int64_t)mvhd_ts / 1000));
    write_file(path, raw, len);
    free(raw);
}

// Measures max audio DTS (us) appearing before the final video packet in `path`.
static int64_t mp4_max_audio_before_last_video(const char *path) {
    AVFormatContext *in = NULL;
    if (avformat_open_input(&in, path, NULL, NULL) < 0 || avformat_find_stream_info(in, NULL) < 0) {
        if (in) avformat_close_input(&in);
        return -1;
    }
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    int64_t max_a = 0, cur_max_a = 0;
    while (av_read_frame(in, pkt) >= 0) {
        AVStream *st = in->streams[pkt->stream_index];
        int64_t dts = pkt->dts != AV_NOPTS_VALUE ? av_rescale_q(pkt->dts, st->time_base, AV_TIME_BASE_Q) : 0;
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            max_a = cur_max_a;
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && dts > cur_max_a) {
            cur_max_a = dts;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&in);
    return max_a;
}

static int mp4_check_frames(const shown_t *got, const shown_t *want, int64_t near_us, int allow_shift) {
    if (got->n != want->n) return 0;
    int64_t shift = (allow_shift && got->n > 0) ? got->pts[0] - want->pts[0] : 0;
    if (allow_shift && (shift < -2000 || shift > 25000)) return 0;
    for (int i = 0; i < want->n; i++) {
        if (got->crc[i] != want->crc[i] || llabs((got->pts[i] - shift) - want->pts[i]) > near_us) return 0;
    }
    return 1;
}

static void mp4_run_seed(int seed) {
    rng_seed((uint64_t)seed + 202000ULL);
    static const struct { int num, den; } RATES[] = {{25, 1}, {30000, 1001}, {24000, 1001}, {60, 1}, {10, 1}};
    int ridx = seed < 4 ? seed : rng_below(5);
    int fps_num = RATES[ridx].num, fps_den = RATES[ridx].den;
    int gop = seed == 3 ? 24 : PICK(6, 12, 12, 24);
    int bf = seed == 3 ? 4 : PICK(2, 2, 3, 4);
    int frames = 36;
    // Pick `shown` landing mid-B-frame group so a hidden reference P precedes visible B-frames.
    int step = bf + 1;
    int shown = seed == 0 ? 14 : seed == 1 ? 26 : seed == 2 ? 20 : seed == 3 ? 14 : (gop + 2 + rng_below(10));
    if (shown % step == 0) shown--;
    if (shown > frames - 4) shown = frames - 4;
    int audio_ms = seed == 0 ? 15000 : seed == 1 ? 2200 : seed == 2 ? 0 : PICK(0, 600, 1400, 2600, 12000);

    char cid[32], src[512], out[512], vopts[128];
    snprintf(cid, sizeof(cid), "mp4_%d", seed);
    printf("DESC\tmp4\t%s\trate=%d/%d gop=%d bf=%d shown=%d audio_ms=%d\n",
           cid, fps_num, fps_den, gop, bf, shown, audio_ms);

    tmp_path(src, sizeof(src), "mp4_src.mp4");
    snprintf(vopts, sizeof(vopts), "g=%d\nbf=%d\nqmax=4\nsc_threshold=1000000000", gop, bf);
    write_av_film(src, "mp4", "mpeg4", vopts, audio_ms > 0 ? "mp2" : "", 48, 32, fps_num, fps_den, frames, audio_ms);
    mp4_patch_elst_1(src, shown, fps_num, fps_den);

    shown_t want = {0}, got = {0};
    int wrc = mp4_play(src, &want);
    {
        int src_ok = (wrc == 0 && want.n == shown && (audio_ms == 0 || want.a_n > 0));
        printf("REC\tmp4\treader\t%s\tsrc_read\t%s\trc=%d v=%d:%08x a=%d:%08x\n",
               cid, src_ok ? "OK" : "BAD", wrc, want.n, shown_digest(&want, 0), want.a_n, want.a_crc);

        // 0. Reader seeks (4 jumps across the shown video duration, checking video + audio CRC).
        int64_t r = open_reader(src, 1, audio_ms > 0);
        int64_t vdur = av_rescale(shown * INT64_C(1000000), fps_den, fps_num);
        int64_t jumps[4] = {vdur / 4, vdur / 2, (vdur * 3) / 4, 0};
        for (int j = 0; j < 4; j++) {
            int32_t jrc = (r > 0) ? pion_ffmpeg_reader_seek(r, jumps[j]) : (int32_t)r;
            sum_t js[2] = {{0}, {0}};
            int32_t jerr = 0;
            if (r > 0 && jrc == 0) avi_read_reader(r, 4000, js, &jerr);
            int jok = (r > 0 && jrc == 0 && jerr == 0 && js[0].n > 0);
            printf("REC\tmp4\tseek\t%s\tseek_%d\t%s\ts=%d rc=%d v=%d:%08x a=%d:%08x\n",
                   cid, j, jok ? "OK" : "BAD", jrc, jerr, js[0].n, js[0].crc, js[1].n, js[1].crc);
        }
        if (r > 0) pion_ffmpeg_reader_close(r);
    }
    int64_t zero = 0, end_u = U;

    // 1. Remuxer single MP4 (+ tail lag check when audio_ms >= 10000).
    tmp_path(out, sizeof(out), "mp4_rmx.mp4");
    const char *p1[1] = {src};
    memset(&got, 0, sizeof(got));
    int32_t rc = run_remux_clips(out, PION_FFMPEG_COPY_ALL, p1, &zero, &end_u, 1);
    int ok = (rc == 0 && mp4_play(out, &got) == 0 && mp4_check_frames(&got, &want, 2, 0) &&
              (audio_ms == 0 || got.a_n > 0));
    printf("REC\tmp4\tremux\t%s\tsingle_mp4\t%s\trc=%d n=%d/%d crc=%08x a=%d:%08x\n",
           cid, ok ? "OK" : "BAD", rc, got.n, want.n, shown_digest(&got, 0), got.a_n, got.a_crc);
    if (rc == 0 && audio_ms >= 10000) {
        int64_t lag = mp4_max_audio_before_last_video(out);
        int64_t expected_end = av_rescale(shown * INT64_C(1000000), fps_den, fps_num);
        int lag_ok = lag >= 0 && lag < expected_end + 800000;
        printf("REC\tmp4\ttail_lag\t%s\tremux_lag\t%s\tmax_a_ms=%" PRId64 "\n",
               cid, lag_ok ? "OK" : "BAD", lag / 1000);
    }
    unlink(out);

    // 2. Remuxer 2-clip join MP4.
    if (seed % 2 == 0) {
        tmp_path(out, sizeof(out), "mp4_join.mp4");
        const char *p2[2] = {src, src};
        int64_t s2[2] = {0, 0}, e2[2] = {U, U};
        memset(&got, 0, sizeof(got));
        rc = run_remux_clips(out, PION_FFMPEG_COPY_ALL, p2, s2, e2, 2);
        int jplay = rc == 0 ? mp4_play(out, &got) : -1;
        // Between clip 0 and clip 1 in MP4, the hidden reference may appear once (2*shown or 2*shown+1).
        int jok = (rc == 0 && jplay == 0 && (got.n == 2 * shown || got.n == 2 * shown + 1) &&
                   (audio_ms == 0 || got.a_n > 0));
        for (int i = 0; jok && i < shown; i++) {
            if (got.crc[i] != want.crc[i]) jok = 0;
        }
        int clip1_off = got.n - shown;
        for (int i = 0; jok && i < shown; i++) {
            if (got.crc[clip1_off + i] != want.crc[i]) jok = 0;
        }
        printf("REC\tmp4\tremux\t%s\tjoin2_mp4\t%s\trc=%d n=%d crc=%08x a=%d:%08x\n",
               cid, jok ? "OK" : "BAD", rc, got.n, shown_digest(&got, 0), got.a_n, got.a_crc);
        unlink(out);
    }

    // 3. Transcoder video copy (+ audio copy or mp2 re-encode) into MP4 and MOV/MKV.
    tmp_path(out, sizeof(out), (seed % 3 == 1) ? "mp4_tc.mov" : "mp4_tc.mp4");
    const char *aenc = audio_ms > 0 ? ((seed % 2 == 0) ? "copy" : "mp2") : "";
    memset(&got, 0, sizeof(got));
    rc = run_tc_one(src, 0, U, out, "copy", aenc);
    ok = (rc == 0 && mp4_play(out, &got) == 0 && mp4_check_frames(&got, &want, 2, 0) &&
          (audio_ms == 0 || got.a_n > 0));
    printf("REC\tmp4\ttranscode\t%s\ttc_copy\t%s\trc=%d n=%d/%d crc=%08x a=%d:%08x\n",
           cid, ok ? "OK" : "BAD", rc, got.n, want.n, shown_digest(&got, 0), got.a_n, got.a_crc);
    if (rc == 0 && audio_ms >= 10000) {
        int64_t lag = mp4_max_audio_before_last_video(out);
        int64_t expected_end = av_rescale(shown * INT64_C(1000000), fps_den, fps_num);
        int lag_ok = lag >= 0 && lag < expected_end + 800000;
        printf("REC\tmp4\ttail_lag\t%s\ttc_lag\t%s\tmax_a_ms=%" PRId64 "\n",
               cid, lag_ok ? "OK" : "BAD", lag / 1000);
    }
    unlink(out);

    // 4. Transcoder video copy into MKV (checks non-MP4 container path too).
    if (seed < 4) {
        tmp_path(out, sizeof(out), "mp4_tc.mkv");
        memset(&got, 0, sizeof(got));
        rc = run_tc_one(src, 0, U, out, "copy", audio_ms > 0 ? "copy" : "");
        int mplay = rc == 0 ? mp4_play(out, &got) : -1;
        int64_t shift = (mplay == 0 && got.n > 0) ? got.pts[0] : 0;
        int mok = (rc == 0 && mplay == 0 && (got.n == shown || got.n == shown + 1) &&
                   shift >= 0 && shift <= 25000 && (audio_ms == 0 || got.a_n > 0));
        for (int i = 0; mok && i < shown; i++) {
            if (got.crc[i] != want.crc[i] || llabs((got.pts[i] - shift) - want.pts[i]) > 2005) mok = 0;
        }
        printf("REC\tmp4\ttranscode\t%s\ttc_mkv\t%s\trc=%d n=%d crc=%08x a=%d:%08x\n",
               cid, mok ? "OK" : "BAD", rc, got.n, shown_digest(&got, shift), got.a_n, got.a_crc);
        unlink(out);
    }
    unlink(src);
}

// Special MP4 cases directly targeting historical regressions:
// 1. Out-of-order B-frame `held` (`[I0, P4, B2, B3, B1]` cut at 60 ms) -> catches missing `lane->held.n == 0`.
// 2. Two out-of-PTS-order hidden packets (`[I0, P3(240), B1(160), B2(80)]`).
// 3. `Transcoder::stop()` behind 2 consecutive hidden packets (`[P4, B3]` before `[B1, B2]`) -> catches `if` vs `while`.
static void mp4_run_specials(void) {
    char raw[512], film[512], out[512];
    tmp_path(raw, sizeof(raw), "mp4_sp_raw.mp4");
    tmp_path(film, sizeof(film), "mp4_sp_film.mp4");
    tmp_path(out, sizeof(out), "mp4_sp_out.mp4");

    // Special 1: Out-of-order B-frame `held`.
    {
        write_av_film(raw, "mp4", "mpeg4", "g=12\nbf=3\nqmax=4\nsc_threshold=1000000000", "", 48, 32, 25, 1, 8, 0);
        AVFormatContext *in = NULL, *oc = NULL;
        AVPacket *pkts[5] = {NULL};
        CHECK(avformat_open_input(&in, raw, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
        for (int n = 0; n < 5;) {
            AVPacket *p = av_packet_alloc();
            CHECK(p != NULL && av_read_frame(in, p) >= 0);
            if (p->stream_index == 0) pkts[n++] = p;
            else av_packet_free(&p);
        }
        CHECK(avformat_alloc_output_context2(&oc, NULL, "mp4", film) >= 0);
        AVStream *st = avformat_new_stream(oc, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = (AVRational){1, 1000};
        AVDictionary *opts = NULL;
        CHECK(av_dict_set(&opts, "video_track_timescale", "1000", 0) >= 0);
        CHECK(avio_open(&oc->pb, film, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(oc, &opts) >= 0);
        av_dict_free(&opts);
        static const int ord[5] = {0, 1, 3, 4, 2};
        static const int64_t dts[5] = {-120, -80, -40, 0, 40};
        static const int64_t pts[5] = {0, 160, 80, 120, 40};
        for (int i = 0; i < 5; i++) {
            AVPacket *p = pkts[ord[i]];
            p->dts = dts[i];
            p->pts = pts[i];
            p->duration = 40;
            p->stream_index = 0;
            p->pos = -1;
            CHECK(av_interleaved_write_frame(oc, p) >= 0);
            av_packet_free(&pkts[ord[i]]);
        }
        CHECK(av_write_trailer(oc) >= 0);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
        avformat_close_input(&in);
        unlink(raw);
        mp4_set_elst_ms(film, 160);

        printf("DESC\tmp4\tmp4_held_order\tout-of-order B-frames [I0,P4,B2,B3,B1] cut at 60ms\n");
        shown_t want = {0}, got = {0};
        int wrc = mp4_play(film, &want);
        const char *p1[1] = {film};
        int64_t s1[1] = {0}, e1[1] = {60000};
        memset(&got, 0, sizeof(got));
        int32_t rc = run_remux_clips(out, PION_FFMPEG_COPY_ALL, p1, s1, e1, 1);
        int ok = (wrc == 0 && want.n == 4 && rc == 0 && mp4_play(out, &got) == 0 && mp4_check_frames(&got, &want, 2, 0));
        printf("REC\tmp4\tspecial\tmp4_held_order\tremux_60ms\t%s\trc=%d n=%d/%d crc=%08x\n",
               ok ? "OK" : "BAD", rc, got.n, want.n, shown_digest(&got, 0));
        unlink(out);
        unlink(film);
    }

    // Special 2: Two out-of-PTS-order hidden packets (`P3=240, B1=160` before visible `B2=80`).
    {
        write_av_film(raw, "mp4", "mpeg4", "g=12\nbf=2\nqmax=4\nsc_threshold=1000000000", "", 48, 32, 25, 1, 8, 0);
        AVFormatContext *in = NULL, *oc = NULL;
        AVPacket *pkt = av_packet_alloc();
        CHECK(pkt != NULL && avformat_open_input(&in, raw, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
        CHECK(avformat_alloc_output_context2(&oc, NULL, "mp4", film) >= 0);
        AVStream *st = avformat_new_stream(oc, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = (AVRational){1, 1000};
        AVDictionary *opts = NULL;
        CHECK(av_dict_set(&opts, "video_track_timescale", "1000", 0) >= 0);
        CHECK(avio_open(&oc->pb, film, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(oc, &opts) >= 0);
        av_dict_free(&opts);
        static const int64_t dts[4] = {-40, 0, 40, 80};
        static const int64_t pts[4] = {0, 240, 160, 80};
        int w = 0;
        while (w < 4 && av_read_frame(in, pkt) >= 0) {
            if (pkt->stream_index == 0) {
                pkt->dts = dts[w];
                pkt->pts = pts[w];
                pkt->duration = 40;
                pkt->stream_index = 0;
                pkt->pos = -1;
                CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                w++;
            }
            av_packet_unref(pkt);
        }
        CHECK(w == 4 && av_write_trailer(oc) >= 0);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
        avformat_close_input(&in);
        av_packet_free(&pkt);
        unlink(raw);
        mp4_set_elst_ms(film, 120);

        printf("DESC\tmp4\tmp4_two_hidden\ttwo out-of-PTS-order hidden packets before visible B2\n");
        shown_t want = {0}, got = {0};
        int wrc = mp4_play(film, &want);
        const char *p1[1] = {film};
        int64_t s1[1] = {0}, e1[1] = {U};
        memset(&got, 0, sizeof(got));
        int32_t rc = run_remux_clips(out, PION_FFMPEG_COPY_ALL, p1, s1, e1, 1);
        int ok = (wrc == 0 && want.n == 2 && rc == 0 && mp4_play(out, &got) == 0 && mp4_check_frames(&got, &want, 2, 0));
        printf("REC\tmp4\tspecial\tmp4_two_hidden\tremux_mp4\t%s\trc=%d n=%d/%d crc=%08x\n",
               ok ? "OK" : "BAD", rc, got.n, want.n, shown_digest(&got, 0));
        unlink(out);
        memset(&got, 0, sizeof(got));
        rc = run_tc_one(film, 0, U, out, "copy", "");
        ok = (wrc == 0 && want.n == 2 && rc == 0 && mp4_play(out, &got) == 0 && mp4_check_frames(&got, &want, 2, 0));
        printf("REC\tmp4\tspecial\tmp4_two_hidden\ttc_mp4\t%s\trc=%d n=%d/%d crc=%08x\n",
               ok ? "OK" : "BAD", rc, got.n, want.n, shown_digest(&got, 0));
        unlink(out);
        unlink(film);
    }

    // Special 3: `Transcoder::stop()` behind 2 consecutive hidden packets (`[P4, B3]` before `[B1, B2]`).
    {
        write_av_film(raw, "mp4", "mpeg4", "g=12\nbf=3\nqmax=4\nsc_threshold=1000000000", "mp2", 48, 32, 5, 1, 12, 8000);
        AVFormatContext *in = NULL, *oc = NULL;
        AVPacket *vpkts[5] = {NULL}, *pkt = av_packet_alloc();
        CHECK(pkt != NULL && avformat_open_input(&in, raw, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
        CHECK(avformat_alloc_output_context2(&oc, NULL, "mp4", film) >= 0);
        for (int s = 0; s < 2; s++) {
            AVStream *st = avformat_new_stream(oc, NULL);
            CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[s]->codecpar) >= 0);
            st->codecpar->codec_tag = 0;
            st->time_base = s == 0 ? (AVRational){1, 1000} : in->streams[s]->time_base;
        }
        AVDictionary *opts = NULL;
        CHECK(av_dict_set(&opts, "video_track_timescale", "1000", 0) >= 0);
        CHECK(avio_open(&oc->pb, film, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(oc, &opts) >= 0);
        av_dict_free(&opts);
        int vn = 0, wrote_v = 0;
        while (av_read_frame(in, pkt) >= 0) {
            if (pkt->stream_index == 0) {
                if (vn < 5) {
                    vpkts[vn++] = av_packet_clone(pkt);
                    if (vn == 5 && !wrote_v) {
                        static const int ord[6] = {0, 0, 1, 4, 2, 3};
                        static const int64_t dts[6] = {-200, 600, 800, 1000, 1200, 1400};
                        static const int64_t pts[6] = {0, 1000, 1800, 1600, 1200, 1400};
                        static const int64_t dur[6] = {800, 200, 200, 200, 200, 200};
                        for (int i = 0; i < 6; i++) {
                            AVPacket *p = av_packet_clone(vpkts[ord[i]]);
                            p->dts = dts[i];
                            p->pts = pts[i];
                            p->duration = dur[i];
                            p->stream_index = 0;
                            p->pos = -1;
                            CHECK(av_interleaved_write_frame(oc, p) >= 0);
                            av_packet_free(&p);
                        }
                        wrote_v = 1;
                    }
                }
            } else if (pkt->stream_index == 1) {
                av_packet_rescale_ts(pkt, in->streams[1]->time_base, oc->streams[1]->time_base);
                pkt->pos = -1;
                CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
            }
            av_packet_unref(pkt);
        }
        for (int i = 0; i < vn; i++) av_packet_free(&vpkts[i]);
        av_packet_free(&pkt);
        CHECK(wrote_v == 1 && av_write_trailer(oc) >= 0);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
        avformat_close_input(&in);
        unlink(raw);
        mp4_set_elst_ms(film, 1600);

        printf("DESC\tmp4\tmp4_stop_two_hidden\tTranscoder::stop behind [P4,B3] hidden pair\n");
        shown_t want = {0}, got = {0};
        int wrc = mp4_play(film, &want);
        char mkv[512];
        tmp_path(mkv, sizeof(mkv), "mp4_stop2.mkv");
        int64_t h = pion_ffmpeg_transcode_open(1), info[4] = {0};
        const char *maps[2] = {"0:1", "0:0"};
        int32_t rc = h > 0 ? add_tc_output(h, mkv, "copy", "mp2", maps, 2) : (int32_t)h;
        if (rc == 0) rc = pion_ffmpeg_transcode_input(h, film, (int64_t)strlen(film), NULL, 0, 0, U, 0, NULL, 0);
        if (rc == 0) rc = pion_ffmpeg_transcode_start(h, "", 1, 0);
        if (rc == 0) {
            rc = 1;
            while (rc == 1 && info[0] < 1060000) rc = pion_ffmpeg_transcode_step(h, 0, info);
            if (rc == 1 && info[0] < 1160000) {
                rc = pion_ffmpeg_transcode_stop(h);
                if (rc == 0) {
                    do { rc = pion_ffmpeg_transcode_step(h, 20, info); } while (rc == 1);
                }
            } else if (rc == 1) {
                rc = -999;
            }
        }
        if (h > 0) pion_ffmpeg_transcode_close(h);
        memset(&got, 0, sizeof(got));
        int ok = (wrc == 0 && want.n == 4 && rc == 0 && mp4_play(mkv, &got) == 0 && got.n == 2 &&
                  got.crc[0] == want.crc[0] && got.crc[1] == want.crc[1] && got.a_n > 0);
        printf("REC\tmp4\tspecial\tmp4_stop_two_hidden\ttc_stop\t%s\trc=%d n=%d/2 crc=%08x a=%d:%08x\n",
               ok ? "OK" : "BAD", rc, got.n, shown_digest(&got, 0), got.a_n, got.a_crc);
        unlink(mkv);
        unlink(film);
    }
}

static void cmd_mp4(int from, int count, int extras) {
    for (int s = from; s < from + count; s++) mp4_run_seed(s);
    if (extras) mp4_run_specials();
}

// ---------------------------------------------------------------------------------------------
// PART 3: MPEG-TS (high bitrate >5MB first audio, multi-program, bad tail timestamps, spliced)
// ---------------------------------------------------------------------------------------------

enum { TS_HZ = 90000, TS_W = 64, TS_H = 48, TS_MAX_F = 180 };
#define TS_WRAP (INT64_C(1) << 33)
#define TS_S(x) ((int64_t)((x) * 90000.0))

typedef struct { uint8_t *p; int n; int64_t pts, dts, dur; int key; } ts_au_t;
typedef struct { ts_au_t *u; int n, cap; } ts_seq_t;

static void ts_add_au(ts_seq_t *s, const uint8_t *head, int nh, const uint8_t *p, int n,
                      int64_t pts, int64_t dts, int64_t dur, int key) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 64;
        s->u = realloc(s->u, (size_t)s->cap * sizeof(s->u[0]));
        CHECK(s->u != NULL);
    }
    uint8_t *q = malloc((size_t)(nh + n));
    CHECK(q != NULL);
    if (nh > 0) memcpy(q, head, (size_t)nh);
    memcpy(q + nh, p, (size_t)n);
    s->u[s->n++] = (ts_au_t){q, nh + n, pts, dts, dur, key};
}

typedef struct { int bf, num, den, gop; ts_seq_t s; } ts_vcache_t;
static ts_vcache_t g_ts_vc[32];
static int g_ts_nvc;

static const ts_seq_t *ts_video_seq(int bf, int num, int den, int gop) {
    for (int i = 0; i < g_ts_nvc; i++) {
        if (g_ts_vc[i].bf == bf && g_ts_vc[i].num == num && g_ts_vc[i].den == den && g_ts_vc[i].gop == gop) {
            return &g_ts_vc[i].s;
        }
    }
    CHECK(g_ts_nvc < 32);
    ts_vcache_t *b = &g_ts_vc[g_ts_nvc++];
    *b = (ts_vcache_t){bf, num, den, gop, {0}};
    const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
    CHECK(c != NULL);
    AVCodecContext *e = avcodec_alloc_context3(c);
    AVFrame *f = av_frame_alloc();
    AVPacket *p = av_packet_alloc();
    CHECK(e && f && p);
    e->width = f->width = TS_W;
    e->height = f->height = TS_H;
    e->pix_fmt = f->format = AV_PIX_FMT_YUV420P;
    e->time_base = (AVRational){den, num};
    e->framerate = (AVRational){num, den};
    e->gop_size = gop;
    e->max_b_frames = bf;
    e->bit_rate = 200000;
    e->thread_count = 1;
    AVDictionary *o = NULL;
    av_dict_set(&o, "sc_threshold", "1000000000", 0);
    CHECK(avcodec_open2(e, c, &o) == 0);
    av_dict_free(&o);
    CHECK(av_frame_get_buffer(f, 0) == 0);
    for (int i = 0; i <= TS_MAX_F; i++) {
        if (i < TS_MAX_F) {
            CHECK(av_frame_make_writable(f) == 0);
            for (int y = 0; y < TS_H; y++)
                for (int x = 0; x < TS_W; x++)
                    f->data[0][y * f->linesize[0] + x] = (uint8_t)(16 + (x * 2 + y * 3 + i * 5) % 200);
            for (int y = 0; y < TS_H / 2; y++) {
                memset(f->data[1] + y * f->linesize[1], 100 + i % 40, TS_W / 2);
                memset(f->data[2] + y * f->linesize[2], 120, TS_W / 2);
            }
            f->pts = i;
        }
        CHECK(avcodec_send_frame(e, i < TS_MAX_F ? f : NULL) >= 0);
        while (avcodec_receive_packet(e, p) >= 0) {
            AVRational to = {1, TS_HZ};
            ts_add_au(&b->s, NULL, 0, p->data, p->size,
                      av_rescale_q(p->pts, e->time_base, to),
                      av_rescale_q(p->dts, e->time_base, to),
                      av_rescale_q(1, e->time_base, to),
                      (p->flags & AV_PKT_FLAG_KEY) != 0);
            av_packet_unref(p);
        }
    }
    avcodec_free_context(&e);
    av_frame_free(&f);
    av_packet_free(&p);
    return &b->s;
}

enum { TS_NO_A = 0, TS_AAC = 1, TS_MP2 = 2, TS_AC3 = 3 };
static ts_seq_t g_ts_ac[4];

static const ts_seq_t *ts_audio_seq(int kind) {
    ts_seq_t *s = &g_ts_ac[kind];
    if (s->n > 0) return s;
    const AVCodec *c = avcodec_find_encoder(kind == TS_AAC ? AV_CODEC_ID_AAC : kind == TS_MP2 ? AV_CODEC_ID_MP2 : AV_CODEC_ID_AC3);
    CHECK(c != NULL);
    AVCodecContext *e = avcodec_alloc_context3(c);
    AVFrame *f = av_frame_alloc();
    AVPacket *p = av_packet_alloc();
    CHECK(e && f && p);
    e->sample_rate = f->sample_rate = 48000;
    e->sample_fmt = kind == TS_MP2 ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_FLTP;
    f->format = e->sample_fmt;
    set_ch_layout(e, 1);
    copy_ch_layout_frame(f, e);
    e->bit_rate = 64000;
    e->thread_count = 1;
    CHECK(avcodec_open2(e, c, NULL) == 0);
    f->nb_samples = e->frame_size;
    CHECK(av_frame_get_buffer(f, 0) == 0);
    int most = 12 * 48000 / e->frame_size;
    for (int i = 0; i <= most; i++) {
        if (i < most) {
            CHECK(av_frame_make_writable(f) == 0);
            for (int k = 0; k < f->nb_samples; k++) {
                double v = 0.2 * sin((double)(i * f->nb_samples + k) * 0.05);
                if (kind == TS_MP2) ((int16_t *)f->data[0])[k] = (int16_t)(v * 32000.0);
                else ((float *)f->data[0])[k] = (float)v;
            }
            f->pts = (int64_t)i * f->nb_samples;
        }
        CHECK(avcodec_send_frame(e, i < most ? f : NULL) >= 0);
        while (avcodec_receive_packet(e, p) >= 0) {
            int64_t dur = (int64_t)e->frame_size * TS_HZ / 48000;
            uint8_t head[7];
            int n = p->size + 7;
            head[0] = 0xff;
            head[1] = 0xf1;
            head[2] = (uint8_t)((1 << 6) | (3 << 2));
            head[3] = (uint8_t)((1 << 6) | (n >> 11));
            head[4] = (uint8_t)(n >> 3);
            head[5] = (uint8_t)(((n & 7) << 5) | 0x1f);
            head[6] = 0xfc;
            ts_add_au(s, head, kind == TS_AAC ? 7 : 0, p->data, p->size, s->n * dur, s->n * dur, dur, 1);
            av_packet_unref(p);
        }
    }
    avcodec_free_context(&e);
    av_frame_free(&f);
    av_packet_free(&p);
    return s;
}

typedef struct {
    int pid, type, sid, audio, n, per_pes, empty;
    ts_au_t *u;
    int *pad;
    int64_t *sent;
    int i, off, size;
    uint8_t *pes;
} ts_st_t;

typedef struct { int pmt_pid, number, n; ts_st_t s[4]; } ts_prog_t;
typedef struct { uint8_t *d; int64_t n, cap; int cc[8192]; int front; } ts_mux_t;

static uint8_t *ts_pkt_new(ts_mux_t *t, int pid, int start) {
    int each = 188 + t->front;
    if (t->n + each > t->cap) {
        t->cap = t->cap ? t->cap * 2 : (1 << 20);
        t->d = realloc(t->d, (size_t)t->cap);
        CHECK(t->d != NULL);
    }
    uint8_t *q = t->d + t->n;
    if (t->front > 0) AV_WB32(q, (uint32_t)(t->n / each * 700) & 0x3fffffffu);
    t->n += each;
    q += t->front;
    q[0] = 0x47;
    q[1] = (uint8_t)((start ? 0x40 : 0) | (pid >> 8));
    q[2] = (uint8_t)pid;
    if (pid == 0x1fff) {
        q[3] = 0x10;
    } else {
        q[3] = (uint8_t)(0x10 | t->cc[pid]);
        t->cc[pid] = (t->cc[pid] + 1) & 15;
    }
    return q;
}

static void ts_put_sec(ts_mux_t *t, int pid, uint8_t *s, int n) {
    uint32_t crc = av_bswap32(av_crc(av_crc_get_table(AV_CRC_32_IEEE), 0xffffffffu, s, (size_t)n));
    AV_WB32(s + n, crc);
    n += 4;
    uint8_t *q = ts_pkt_new(t, pid, 1);
    memset(q + 4, 0xff, 184);
    q[4] = 0;
    CHECK(n <= 183);
    memcpy(q + 5, s, (size_t)n);
}

static void ts_put_tables(ts_mux_t *t, const ts_prog_t *p, int n) {
    uint8_t s[256];
    int k = 8;
    s[0] = 0; s[3] = 0; s[4] = 1; s[5] = 0xc1; s[6] = s[7] = 0;
    for (int i = 0; i < n; i++) {
        AV_WB16(s + k, p[i].number);
        AV_WB16(s + k + 2, 0xe000 | p[i].pmt_pid);
        k += 4;
    }
    AV_WB16(s + 1, 0xb000 | (k + 4 - 3));
    ts_put_sec(t, 0, s, k);
    for (int i = 0; i < n; i++) {
        k = 12;
        s[0] = 2;
        AV_WB16(s + 3, p[i].number);
        s[5] = 0xc1; s[6] = s[7] = 0;
        AV_WB16(s + 8, 0xe000 | (p[i].n > 0 ? p[i].s[0].pid : 0x1fff));
        AV_WB16(s + 10, 0xf000);
        for (int j = 0; j < p[i].n; j++) {
            s[k] = (uint8_t)p[i].s[j].type;
            AV_WB16(s + k + 1, 0xe000 | p[i].s[j].pid);
            AV_WB16(s + k + 3, 0xf000);
            k += 5;
        }
        AV_WB16(s + 1, 0xb000 | (k + 4 - 3));
        ts_put_sec(t, p[i].pmt_pid, s, k);
    }
}

static void ts_put_ts5(uint8_t *p, int four, int64_t ts) {
    ts &= TS_WRAP - 1;
    p[0] = (uint8_t)((four << 4) | ((int)((ts >> 30) & 7) << 1) | 1);
    AV_WB16(p + 1, ((int)((ts >> 15) & 0x7fff) << 1) | 1);
    AV_WB16(p + 3, ((int)(ts & 0x7fff) << 1) | 1);
}

static void ts_next_pes(ts_st_t *s) {
    int n = 0, k = 0;
    for (; k < s->per_pes && s->i + k < s->n; k++) n += s->u[s->i + k].n + s->pad[s->i + k];
    const ts_au_t *u = &s->u[s->i];
    int both = u->dts != u->pts, head = 9 + (both ? 10 : 5);
    s->size = head + n;
    s->pes = realloc(s->pes, (size_t)s->size);
    CHECK(s->pes != NULL);
    uint8_t *p = s->pes;
    AV_WB24(p, 1);
    p[3] = (uint8_t)s->sid;
    AV_WB16(p + 4, (s->size - 6 > 65535 || !s->audio) ? 0 : s->size - 6);
    p[6] = 0x84;
    p[7] = both ? 0xc0 : 0x80;
    p[8] = (uint8_t)(head - 9);
    ts_put_ts5(p + 9, both ? 3 : 2, u->pts);
    if (both) ts_put_ts5(p + 14, 1, u->dts);
    p += head;
    for (int j = 0; j < k; j++) {
        const ts_au_t *v = &s->u[s->i + j];
        memcpy(p, v->p, (size_t)v->n);
        if (s->pad[s->i + j] > 0) memset(p + v->n, 0, (size_t)s->pad[s->i + j]);
        p += v->n + s->pad[s->i + j];
    }
    s->off = 0;
}

static void ts_emit_pkt(ts_mux_t *t, ts_st_t *s, int clock) {
    if (s->off == 0) ts_next_pes(s);
    int first = s->off == 0, left = s->size - s->off;
    uint8_t *q = ts_pkt_new(t, s->pid, first);
    int room = 184, af = first && clock ? 8 : 0;
    if (left < room - af) af = room - left;
    if (af > 0) {
        q[3] |= 0x20;
        q[4] = (uint8_t)(af - 1);
        if (af > 1) {
            q[5] = first && clock ? 0x10 : 0;
            memset(q + 6, 0xff, (size_t)(af - 2));
            if (first && clock) {
                int64_t pcr = (s->u[s->i].dts - TS_HZ / 5) & (TS_WRAP - 1);
                AV_WB32(q + 6, (uint32_t)(pcr >> 1));
                q[10] = (uint8_t)(((pcr & 1) << 7) | 0x7e);
                q[11] = 0;
            }
        }
    }
    room -= af;
    memcpy(q + 4 + af, s->pes + s->off, (size_t)room);
    s->off += room;
    if (s->off >= s->size) {
        s->off = 0;
        s->size = 0;
        s->i += s->per_pes;
    }
}

typedef struct {
    int bf, num, den, gop, n, mbit, big_last, big_bytes;
    int audio, a_from_ms, a_to_ms, empty_pid, front;
    int64_t base;
    int other;
    int64_t other_base;
    int wrong, wrong_dts; // 1: last video, 2: prev video, 3: last audio
    int64_t wrong_by;
    int join_n, back_n;
    int64_t join_base;
} ts_film_t;

typedef struct { int64_t start, end; } ts_span_t;
static ts_span_t ts_span_of(const ts_st_t *s) {
    ts_span_t r = {INT64_MAX, INT64_MIN};
    for (int i = 0; i < s->n && !s->empty; i++) {
        r.start = FFMIN(r.start, s->u[i].pts);
        r.end = FFMAX(r.end, s->u[i].pts + s->u[i].dur);
    }
    return r;
}

static void ts_free_st(ts_st_t *s) {
    free(s->u); free(s->pad); free(s->sent); free(s->pes);
}

static void ts_write_part(ts_mux_t *t, const ts_film_t *f, int n, int64_t base, int joined,
                          ts_span_t *span_out) {
    ts_prog_t p[2] = {{0x1000, 1, 0, {{0}}}, {0x1010, 2, 0, {{0}}}};
    const ts_seq_t *vb = ts_video_seq(f->bf, f->num, f->den, f->gop);
    CHECK(n <= vb->n);
    int64_t fdur = vb->u[0].dur, length = n * fdur;
    double each = (double)f->mbit * 1e6 / 8.0 * (double)fdur / TS_HZ;

    ts_st_t *vs = &p[0].s[p[0].n++];
    *vs = (ts_st_t){.pid = 0x100, .type = 0x02, .sid = 0xe0, .n = n, .per_pes = 1};
    vs->u = calloc((size_t)n, sizeof(ts_au_t));
    vs->pad = calloc((size_t)n, sizeof(int));
    vs->sent = calloc((size_t)n, sizeof(int64_t));
    for (int i = 0; i < n; i++) {
        vs->u[i] = vb->u[i];
        vs->u[i].pts = base + vb->u[i].pts;
        vs->u[i].dts = base + vb->u[i].dts;
        vs->sent[i] = vs->u[i].dts;
        double want = (f->big_last > 0 && i >= n - f->big_last) ? (double)f->big_bytes : each;
        vs->pad[i] = want > vb->u[i].n ? (int)want - vb->u[i].n : 0;
    }
    ts_span_t sp = ts_span_of(vs);

    if (f->audio != TS_NO_A) {
        const ts_seq_t *ab = ts_audio_seq(f->audio);
        ts_st_t *as = &p[0].s[p[0].n++];
        *as = (ts_st_t){.pid = 0x101, .type = f->audio == TS_AAC ? 0x0f : f->audio == TS_MP2 ? 0x03 : 0x81,
                        .sid = f->audio == TS_AC3 ? 0xbd : 0xc0, .audio = 1, .per_pes = 1};
        as->u = calloc((size_t)ab->n, sizeof(ts_au_t));
        as->pad = calloc((size_t)ab->n, sizeof(int));
        as->sent = calloc((size_t)ab->n, sizeof(int64_t));
        int64_t afrom = joined ? 0 : (int64_t)f->a_from_ms * 90;
        int64_t ato = length + (int64_t)f->a_to_ms * 90;
        for (int i = 0; i < ab->n; i++) {
            if (ab->u[i].pts < afrom || ab->u[i].pts + ab->u[i].dur > ato) continue;
            as->u[as->n] = ab->u[i];
            as->u[as->n].pts = as->u[as->n].dts = base + ab->u[i].pts;
            as->sent[as->n] = base + ab->u[i].pts;
            as->n++;
        }
        ts_span_t asp = ts_span_of(as);
        sp.start = FFMIN(sp.start, asp.start);
        sp.end = FFMAX(sp.end, asp.end);
    }
    if (f->empty_pid) {
        ts_st_t *es = &p[0].s[p[0].n++];
        *es = (ts_st_t){.pid = 0x102, .type = 0x81, .sid = 0xbd, .audio = 1, .per_pes = 1, .empty = 1};
    }
    if (f->wrong != 0 && !joined) {
        ts_st_t *ws = (f->wrong == 3 && p[0].n > 1) ? &p[0].s[1] : &p[0].s[0];
        int idx = ws->n - (f->wrong == 2 ? 2 : 1);
        if (idx >= 0 && idx < ws->n) {
            ws->u[idx].pts += f->wrong_by;
            if (f->wrong_dts || ws->audio) ws->u[idx].dts += f->wrong_by;
        }
    }
    if (f->other) {
        int64_t k = f->other_base - base;
        ts_st_t *ov = &p[1].s[0];
        *ov = (ts_st_t){.pid = 0x200, .type = 0x02, .sid = 0xe0, .n = n, .per_pes = 1};
        ov->u = calloc((size_t)n, sizeof(ts_au_t));
        ov->pad = calloc((size_t)n, sizeof(int));
        ov->sent = calloc((size_t)n, sizeof(int64_t));
        for (int i = 0; i < n; i++) {
            ov->u[i] = vb->u[i];
            ov->u[i].pts = base + vb->u[i].pts + k;
            ov->u[i].dts = base + vb->u[i].dts + k;
            ov->sent[i] = base + vb->u[i].dts;
            ov->pad[i] = (int)(each / 4.0) > vb->u[i].n ? (int)(each / 4.0) - vb->u[i].n : 0;
        }
        const ts_seq_t *ab = ts_audio_seq(TS_MP2);
        ts_st_t *oa = &p[1].s[1];
        *oa = (ts_st_t){.pid = 0x201, .type = 0x03, .sid = 0xc0, .audio = 1, .per_pes = 1};
        oa->u = calloc((size_t)ab->n, sizeof(ts_au_t));
        oa->pad = calloc((size_t)ab->n, sizeof(int));
        oa->sent = calloc((size_t)ab->n, sizeof(int64_t));
        for (int i = 0; i < ab->n; i++) {
            if (ab->u[i].pts + ab->u[i].dur > length) break;
            oa->u[oa->n] = ab->u[i];
            oa->u[oa->n].pts = oa->u[oa->n].dts = base + ab->u[i].pts + k;
            oa->sent[oa->n] = base + ab->u[i].pts;
            oa->n++;
        }
        p[1].n = 2;
    }

    int64_t told = INT64_MIN;
    int np = f->other ? 2 : 1;
    for (;;) {
        ts_st_t *next = NULL;
        int clock = 0;
        int64_t due = INT64_MAX;
        for (int i = 0; i < np; i++) {
            for (int j = 0; j < p[i].n; j++) {
                ts_st_t *s = &p[i].s[j];
                if (!s->empty && s->i < s->n && s->sent[s->i] < due) {
                    due = s->sent[s->i];
                    next = s;
                    clock = j == 0;
                }
            }
        }
        if (next == NULL) break;
        if (told == INT64_MIN || due >= told + TS_HZ / 10) {
            ts_put_tables(t, p, np);
            told = due;
        }
        ts_emit_pkt(t, next, clock);
    }
    for (int i = 0; i < np; i++)
        for (int j = 0; j < p[i].n; j++) ts_free_st(&p[i].s[j]);
    if (span_out) *span_out = sp;
}

static uint8_t *ts_build_film(const ts_film_t *f, int64_t *len_out, double *truth_ms_out) {
    ts_mux_t t = {.front = f->front};
    ts_span_t sp1 = {0}, sp2 = {0}, sp3 = {0};
    ts_write_part(&t, f, f->n, f->base, 0, &sp1);
    if (f->join_n > 0) {
        memset(t.cc, 0, sizeof(t.cc));
        ts_write_part(&t, f, f->join_n, f->join_base, 1, &sp2);
        if (f->back_n > 0) {
            int64_t fdur = ts_video_seq(f->bf, f->num, f->den, f->gop)->u[0].dur;
            memset(t.cc, 0, sizeof(t.cc));
            ts_write_part(&t, f, f->back_n, f->base + (f->n + f->join_n) * fdur, 1, &sp3);
            sp1.end = FFMAX(sp1.end, sp3.end);
        }
    }
    *len_out = t.n;
    *truth_ms_out = (double)(sp1.end - sp1.start) / 90.0;
    return t.d;
}

static void ts_run_one(const char *cid, const char *subcat, const ts_film_t *f, int check_copy) {
    int64_t len = 0;
    double truth_ms = 0;
    uint8_t *bytes = ts_build_film(f, &len, &truth_ms);
    printf("DESC\tts\t%s\t%dMbit n=%d a=%d a_from=%d other=%d wrong=%d join=%d/%d sz=%.2fMB\n",
           cid, f->mbit, f->n, f->audio, f->a_from_ms, f->other, f->wrong, f->join_n, f->back_n, (double)len / 1e6);

    char path[512];
    tmp_path(path, sizeof(path), "ts_film.ts");
    write_file(path, bytes, len);

    // 1. Open via path + inspect streams + decode all frames (check tail `lost`).
    int64_t r = open_reader(path, 1, f->audio != TS_NO_A);
    int64_t dur_us = U;
    if (r <= 0) {
        printf("REC\tts\t%s\t%s\tpath_open\tBAD\trc=%" PRId64 "\n", subcat, cid, r);
    } else {
        int64_t info[4] = {0}, clock = 0;
        char fmt[PION_FFMPEG_NAME_CAP] = "";
        int ns = pion_ffmpeg_reader_info(r, info, fmt);
        pion_ffmpeg_reader_clock(r, &clock);
        dur_us = info[0];
        double dur_ms = dur_us == U ? -1.0 : (double)dur_us / 1000.0;
        double frame_ms = 1000.0 * f->den / f->num;
        int dur_ok = 1;
        if (f->join_n == 0) {
            // Non-spliced clip: duration should be within ~1 frame (or <= 60ms) of truth and audio found when present.
            dur_ok = (dur_us != U && fabs(dur_ms - truth_ms) <= FFMAX(frame_ms + 2.0, 45.0));
        }
        int audio_ok = (f->audio == TS_NO_A) || (info[3] >= 0);
        char sdesc[256] = "";
        size_t pos = 0;
        for (int i = 0; i < ns && pos + 32 < sizeof(sdesc); i++) {
            int64_t si[16] = {0};
            char cn[PION_FFMPEG_NAME_CAP] = "", pn[PION_FFMPEG_NAME_CAP] = "";
            pion_ffmpeg_reader_stream(r, i, si, cn, pn);
            pos += (size_t)snprintf(sdesc + pos, sizeof(sdesc) - pos, " %d:%s/%lldx%lld",
                                    i, cn, (long long)(si[1] ? si[1] : si[8]), (long long)(si[2] ? si[2] : si[9]));
        }
        printf("REC\tts\t%s\t%s\tpath_info\t%s\tns=%d dur=%.1f(truth=%.1f) v=%" PRId64 " a=%" PRId64 "%s\n",
               subcat, cid, (dur_ok && audio_ok) ? "OK" : "BAD", ns, dur_ms, truth_ms, info[2], info[3], sdesc);

        // Decode all frames, hash timestamps + decoded pixels/samples, and count tail frames >= dur.
        int nv = 0, na = 0, lost = 0, bad = 0;
        uint32_t v_crc = 0, a_crc = 0;
        int64_t samples = 0, last_v_end = 0;
        for (int i = 0; i < 6000; i++) {
            int64_t fi[9] = {0};
            uint8_t *out = NULL;
            int64_t n = pion_ffmpeg_reader_next(r, &out, fi);
            if (n < 0 && bad < 10) { bad++; continue; }
            if (n <= 0) break;
            if (fi[0] == PION_FFMPEG_KIND_VIDEO) {
                nv++;
                v_crc = crc_add(v_crc, fi, sizeof(fi));
                v_crc = crc_add(v_crc, out, (size_t)n);
                if (fi[1] + fi[2] > last_v_end) last_v_end = fi[1] + fi[2];
                if (dur_us != U && f->join_n == 0 && fi[1] >= dur_us - 500) lost++;
            } else if (fi[0] == PION_FFMPEG_KIND_AUDIO) {
                na++;
                a_crc = crc_add(a_crc, fi, sizeof(fi));
                a_crc = crc_add(a_crc, out, (size_t)n);
                samples += fi[7];
            }
            pion_ffmpeg_free(out);
        }
        int read_ok = (nv > 0 && lost == 0 && (f->audio == TS_NO_A || samples > 0));
        printf("REC\tts\t%s\t%s\tpath_read\t%s\tv=%d:%08x lost=%d a=%d:%08x samp=%" PRId64 " bad=%d\n",
               subcat, cid, (f->join_n == 0 ? (read_ok ? "OK" : "BAD") : "NA"),
               nv, v_crc, lost, na, a_crc, samples, bad);

        // 4 seeks across deterministic targets derived from the generated first part (not reported dur).
        int64_t part1_us = (int64_t)((double)f->n * 1e6 * f->den / f->num);
        int64_t jumps[4] = {part1_us / 4, part1_us / 2, (part1_us * 3) / 4, 0};
        for (int j = 0; j < 4; j++) {
            int32_t jrc = pion_ffmpeg_reader_seek(r, jumps[j]);
            sum_t js[2] = {{0}, {0}};
            int32_t jerr = 0;
            if (jrc == 0) avi_read_reader(r, 4000, js, &jerr);
            int jok = (jrc == 0 && jerr == 0 && js[0].n > 0);
            printf("REC\tts\t%s\t%s\tseek_%d\t%s\ts=%d rc=%d v=%d:%08x a=%d:%08x\n",
                   subcat, cid, j, (f->join_n == 0 ? (jok ? "OK" : "BAD") : "NA"),
                   jrc, jerr, js[0].n, js[0].crc, js[1].n, js[1].crc);
        }
        pion_ffmpeg_reader_close(r);
    }

    // 2. Open via memory bytes (`reader_open_bytes`).
    {
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, f->audio != TS_NO_A, 0, 0, 0, 0, 1};
        int64_t rb = pion_ffmpeg_reader_open_bytes(bytes, len, cfg);
        int64_t info[4] = {0};
        char fmt[PION_FFMPEG_NAME_CAP] = "";
        int ns = rb > 0 ? pion_ffmpeg_reader_info(rb, info, fmt) : (int)rb;
        if (rb > 0) pion_ffmpeg_reader_close(rb);
        double bd = (rb > 0 && info[0] != U) ? (double)info[0] / 1000.0 : -1.0;
        printf("REC\tts\t%s\t%s\tbytes_info\tNA\tns=%d dur=%.1f v=%" PRId64 " a=%" PRId64 "\n",
               subcat, cid, ns, bd, rb > 0 ? info[2] : -1, rb > 0 ? info[3] : -1);
    }

    // 3. Open via counting seekable feed (portable open-read byte metric).
    {
        int64_t sent = 0, fdur = U, fv = -1, fa = -1;
        int64_t fns = open_by_feed(bytes, len, 1, f->audio != TS_NO_A, &sent, &fdur, &fv, &fa);
        printf("BYTES\tts\t%s\tfeed_open\t%" PRId64 "\t%" PRId64 "\n", cid, sent, len);
        printf("REC\tts\t%s\t%s\tfeed_info\tNA\tns=%" PRId64 " dur=%.1f v=%" PRId64 " a=%" PRId64 "\n",
               subcat, cid, fns, fdur == U ? -1.0 : (double)fdur / 1000.0, fv, fa);
    }

    // 4. Remuxer copy up-to-`dur` on named cases (packet + decoded content/timestamp CRC).
    if (check_copy) {
        char out[512];
        tmp_path(out, sizeof(out), "ts_copy.ts");
        const char *p1[1] = {path};
        int64_t s1[1] = {0}, e1[1] = {dur_us != U ? dur_us : U};
        int32_t rc = run_remux_clips(out, PION_FFMPEG_COPY_ALL, p1, s1, e1, 1);
        int nv = 0, na = 0, ns = 0;
        uint32_t vp_crc = 0, ap_crc = 0;
        sum_t ds[2] = {{0}, {0}};
        int32_t derr = 0;
        int64_t rd = -1;
        if (rc == 0) {
            AVFormatContext *in = NULL;
            if (avformat_open_input(&in, out, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0) {
                ns = (int)in->nb_streams;
                AVPacket *p = av_packet_alloc();
                while (av_read_frame(in, p) >= 0) {
                    enum AVMediaType mt = in->streams[p->stream_index]->codecpar->codec_type;
                    int64_t meta[5] = {p->pts, p->dts, p->duration, p->flags, p->size};
                    if (mt == AVMEDIA_TYPE_VIDEO) {
                        nv++;
                        vp_crc = crc_add(vp_crc, meta, sizeof(meta));
                        if (p->size > 0) vp_crc = crc_add(vp_crc, p->data, (size_t)p->size);
                    } else if (mt == AVMEDIA_TYPE_AUDIO) {
                        na++;
                        ap_crc = crc_add(ap_crc, meta, sizeof(meta));
                        if (p->size > 0) ap_crc = crc_add(ap_crc, p->data, (size_t)p->size);
                    }
                    av_packet_unref(p);
                }
                av_packet_free(&p);
            }
            if (in) avformat_close_input(&in);
            rd = open_reader(out, 1, f->audio != TS_NO_A);
            if (rd > 0) {
                avi_read_reader(rd, 4000, ds, &derr);
                pion_ffmpeg_reader_close(rd);
            }
        }
        unlink(out);
        printf("REC\tts\t%s\t%s\tremux_copy\tNA\trc=%d ns=%d vp=%d:%08x ap=%d:%08x rd=%d dv=%d:%08x da=%d:%08x\n",
               subcat, cid, rc, ns, nv, vp_crc, na, ap_crc,
               rd > 0 ? derr : (int32_t)rd, ds[0].n, ds[0].crc, ds[1].n, ds[1].crc);
    }

    unlink(path);
    free(bytes);
}

static void ts_run_named(void) {
    #define TS_DEF .bf = 2, .num = 25, .den = 1, .gop = 25, .audio = TS_AAC
    static const struct { const char *name; ts_film_t f; } CASES[] = {
        {"ts_high_20m",       {TS_DEF, .mbit = 20}},
        // First audio at 650ms in 40 Mbit/s => ~3.25 MB (found with 5 MB probesize, lost if probesize shrinks).
        {"ts_high_40m_3mb",   {TS_DEF, .mbit = 40, .n = 45, .a_from_ms = 650}},
        // First audio at 750ms in 80 Mbit/s => >7.5 MB before first audio packet (>5 MB threshold!).
        {"ts_high_80m_latea", {TS_DEF, .mbit = 80, .n = 40, .a_from_ms = 750}},
        {"ts_high_160m",      {TS_DEF, .mbit = 160, .n = 24}},
        {"ts_big_tail",       {TS_DEF, .mbit = 12, .big_last = 2, .big_bytes = 900000, .a_to_ms = -200}},
        {"ts_audio_ends_7mb", {TS_DEF, .mbit = 24, .n = 80, .a_to_ms = -2500}},
        {"ts_multi_clocks",   {TS_DEF, .mbit = 20, .base = TS_S(7200), .other = 1, .other_base = TS_S(72000)}},
        {"ts_multi_wrap",     {TS_DEF, .mbit = 20, .base = TS_WRAP - TS_S(1), .other = 1, .other_base = TS_S(7200)}},
        {"ts_multi_empty",    {TS_DEF, .mbit = 20, .empty_pid = 1, .base = TS_S(72000), .other = 1, .other_base = TS_S(7200)}},
        {"ts_bad_tail_vpts",  {TS_DEF, .mbit = 20, .wrong = 1, .wrong_by = TS_S(3000)}},
        {"ts_bad_tail_vboth", {TS_DEF, .mbit = 20, .wrong = 1, .wrong_dts = 1, .wrong_by = TS_S(3000)}},
        {"ts_bad_tail_prev",  {TS_DEF, .mbit = 20, .wrong = 2, .wrong_by = TS_S(3000)}},
        {"ts_bad_tail_audio", {TS_DEF, .mbit = 20, .wrong = 3, .wrong_by = TS_S(3000)}},
        {"ts_splice_back",    {TS_DEF, .mbit = 20, .n = 36, .join_n = 24, .join_base = TS_S(5)}},
        {"ts_splice_fwd",     {TS_DEF, .mbit = 20, .n = 36, .join_n = 24, .join_base = TS_S(120)}},
        {"ts_splice_3part",   {TS_DEF, .mbit = 20, .n = 30, .join_n = 12, .join_base = TS_S(50000), .back_n = 24}},
    };
    #undef TS_DEF
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        ts_film_t f = CASES[i].f;
        if (f.n == 0) f.n = 50;
        if (f.base == 0) f.base = TS_S(10);
        ts_run_one(CASES[i].name, "named", &f, i % 3 == 0);
    }
}

static void ts_run_seed(int seed) {
    rng_seed((uint64_t)seed + 301600ULL);
    static const struct { int num, den; } RATES[] = {{25, 1}, {30000, 1001}, {50, 1}};
    int r = rng_below(3);
    ts_film_t f;
    memset(&f, 0, sizeof(f));
    f.bf = PICK(0, 1, 2);
    f.num = RATES[r].num;
    f.den = RATES[r].den;
    f.gop = PICK(12, 25);
    f.mbit = PICK(4, 12, 20, 40, 80);
    int max_n = f.mbit >= 80 ? 30 : f.mbit >= 40 ? 48 : 75;
    f.n = 20 + rng_below(max_n - 19);
    f.audio = PICK(TS_NO_A, TS_AAC, TS_AAC, TS_MP2, TS_AC3);
    int ms = (int)((double)f.n * 1000.0 * f.den / f.num);
    f.a_from_ms = (f.audio != TS_NO_A && rng_below(3) == 0) ? FFMIN(ms / 2, PICK(200, 600, 900)) : 0;
    f.a_to_ms = (f.audio != TS_NO_A && rng_below(3) == 0) ? PICK(-200, -400, 200) : 0;
    f.base = TS_S(PICK(1, 10, 1000, 40000)) + rng_below(TS_HZ);
    if (rng_below(4) == 0) f.base = TS_WRAP - (int64_t)rng_below(ms + 100) * 90;
    if (rng_below(6) == 0) f.front = 4;
    if (rng_below(4) == 0) {
        f.big_last = PICK(1, 2);
        f.big_bytes = PICK(300000, 700000);
    }
    int flavor = seed % 4;
    if (flavor == 1) {
        f.other = 1;
        f.other_base = TS_S(PICK(100, 7200, 72000));
        f.mbit = FFMIN(f.mbit, 24);
    } else if (flavor == 2) {
        f.wrong = f.audio != TS_NO_A ? PICK(1, 2, 3) : PICK(1, 2);
        f.wrong_dts = rng_below(2);
        f.wrong_by = TS_S(PICK(30, 300, 3000)) * PICK(1, -1);
    } else if (flavor == 3) {
        f.join_n = 12 + rng_below(20);
        f.join_base = TS_S(PICK(5, 100, 18000));
        if (rng_below(2) == 0) f.back_n = 12 + rng_below(16);
        f.mbit = FFMIN(f.mbit, 24);
    }
    char cid[32];
    snprintf(cid, sizeof(cid), "ts_%d", seed);
    ts_run_one(cid, "random", &f, 0);
}

static void cmd_ts(int from, int count, int extras) {
    if (extras) ts_run_named();
    for (int s = from; s < from + count; s++) ts_run_seed(s);
}

// ---------------------------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------------------------

static void on_alarm(int sig) {
    (void)sig;
    static const char msg[] = "harness: worker timed out\n";
    ssize_t ignored = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)ignored;
    _exit(124);
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <avi|mp4|ts> <from> <count> [extras=0|1]\n", argv[0]);
        return 2;
    }
    const char *tmo_env = getenv("PION_CONTAINERS_TIMEOUT");
    if (tmo_env && *tmo_env) {
        long secs = strtol(tmo_env, NULL, 10);
        if (secs > 0 && secs <= 86400) {
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = on_alarm;
            sigaction(SIGALRM, &sa, NULL);
            alarm((unsigned int)secs);
        }
    }
    const char *tmp = getenv("TMPDIR");
    snprintf(g_dir, sizeof(g_dir), "%s/pion_cnt.XXXXXX", (tmp && *tmp) ? tmp : "/tmp");
    CHECK(mkdtemp(g_dir) != NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
    av_log_set_level(AV_LOG_QUIET);
    pion_ffmpeg_set_log_level(-8);

    const char *kind = argv[1];
    int from = atoi(argv[2]);
    int count = atoi(argv[3]);
    int extras = argc > 4 ? atoi(argv[4]) : 0;

    if (strcmp(kind, "avi") == 0) cmd_avi(from, count, extras);
    else if (strcmp(kind, "mp4") == 0) cmd_mp4(from, count, extras);
    else if (strcmp(kind, "ts") == 0) cmd_ts(from, count, extras);
    else {
        fprintf(stderr, "unknown kind: %s\n", kind);
        rmdir(g_dir);
        return 2;
    }
    printf("END\t%s\t%d_%d_%d\n", kind, from, count, extras);
    rmdir(g_dir);
    return 0;
}
