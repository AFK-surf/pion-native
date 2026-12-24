// Standalone C11 test of `pion_ffmpeg.c` with encoders every FFmpeg build has (ffv1, mpeg4, mpeg2video,
// aac, mp2, pcm_s16le). It makes its own media in a fresh temporary directory and removes it.
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE // mkdtemp under -std=c11
#endif

#include "pion_ffmpeg.h"

#include <libavformat/avformat.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(_WIN32)
#include <direct.h>
#define rmdir _rmdir
static int make_dir(char *path) { return _mkdir(path); }
#else
static int make_dir(char *path) { return mkdtemp(path) != NULL ? 0 : -1; }
#endif

static void sleep_ms(int ms) {
    struct timespec t = {0, ms * 1000000L};
    nanosleep(&t, NULL);
}

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                                                    \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)
#define EQ(got, want)                                                                                                  \
    do {                                                                                                               \
        long long g_ = (long long)(got), w_ = (long long)(want);                                                       \
        if (g_ != w_) {                                                                                                \
            char why_[128];                                                                                            \
            pion_ffmpeg_strerror((int32_t)g_, why_, sizeof(why_));                                                     \
            fprintf(stderr, "%s:%d: %s = %lld (%s), want %lld\n", __FILE__, __LINE__, #got, g_, why_, w_);             \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

enum { W = 64, H = 48, FPS = 25, FRAMES = 50, RATE = 48000, PER = RATE / FPS };

static char g_dir[256];

static const char *at(char *buf, const char *name) {
    snprintf(buf, 512, "%s/%s", g_dir, name);
    return buf;
}

static int64_t writer(const char *path, const char *names, int64_t names_len, const int64_t *cfg) {
    return pion_ffmpeg_writer_open(path, (int64_t)strlen(path), names, names_len, cfg);
}
#define NAMES(s) s, (int64_t)sizeof(s) // the literal's own NUL is the last one

static int64_t reader(const char *path, int video, int audio) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {video, audio, 0, 0, 0, 0, 1};
    return pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
}

// A picture that says which frame it is (its grey), with a red corner.
static void paint(uint8_t *p, int frame) {
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++, p += 4) {
            int corner = x < W / 4 && y < H / 4;
            p[0] = corner ? 200 : (uint8_t)(20 + frame * 4);
            p[1] = p[2] = corner ? 30 : (uint8_t)(20 + frame * 4);
            p[3] = 255;
        }
    }
}

static int16_t sample(int i, int ch) { return (int16_t)((i * (ch ? 37 : 91)) % 20000 - 10000); }

static void sound(int16_t *p, int first, int n) {
    for (int i = 0; i < n; i++) {
        p[2 * i] = sample(first + i, 0);
        p[2 * i + 1] = sample(first + i, 1);
    }
}

static void make(const char *path, const char *names, int64_t names_len, int64_t bit_rate) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, bit_rate, 1, RATE, 2, 0, 1};
    static uint8_t rgba[W * H * 4];
    static int16_t pcm[PER * 2];
    int64_t w = writer(path, names, names_len, cfg);
    if (w <= 0) {
        EQ(w, 1);
    }
    for (int i = 0; i < FRAMES; i++) {
        paint(rgba, i);
        sound(pcm, i * PER, PER);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        EQ(pion_ffmpeg_writer_audio(w, (uint8_t *)pcm, sizeof(pcm)), 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_finish(w), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_writer_audio(w, (uint8_t *)pcm, sizeof(pcm)), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(pion_ffmpeg_writer_close(w), PION_FFMPEG_E_BAD_HANDLE);
}

static void test_lossless(void) {
    char path[512];
    make(at(path, "a.mkv"), NAMES("matroska\0ffv1\0bgr0\0pcm_s16le\0\0"), 0);
    int64_t r = reader(path, 1, 1);
    CHECK(r > 0);
    int64_t info[14];
    char codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    EQ(pion_ffmpeg_reader_info(r, info, codec), 2);
    CHECK(strstr(codec, "matroska") != NULL);
    CHECK(info[0] > 1900000 && info[0] < 2100000);
    EQ(info[2], 0);
    EQ(info[3], 1);
    EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
    CHECK(strcmp(codec, "ffv1") == 0 && strcmp(pix, "bgr0") == 0);
    EQ(info[0], PION_FFMPEG_KIND_VIDEO);
    EQ(info[1], W);
    EQ(info[2], H);
    EQ(info[3], FPS * info[4]);
    EQ(info[7], 0);
    EQ(pion_ffmpeg_reader_stream(r, 1, info, codec, pix), 0);
    EQ(info[0], PION_FFMPEG_KIND_AUDIO);
    EQ(info[8], RATE);
    EQ(info[9], 2);
    EQ(pion_ffmpeg_reader_stream(r, 2, info, codec, pix), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_stream(r, -1, info, codec, pix), PION_FFMPEG_E_BAD_ARG);

    static uint8_t want[W * H * 4];
    int frames = 0, samples = 0;
    for (;;) {
        uint8_t *out = NULL;
        int64_t n = pion_ffmpeg_reader_next(r, &out, info);
        if (n == 0) {
            CHECK(out == NULL);
            break;
        }
        CHECK(n > 0);
        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
            EQ(n, sizeof(want));
            EQ(info[1], frames * 40000);
            EQ(info[2], 40000);
            paint(want, frames++);
            CHECK(memcmp(out, want, sizeof(want)) == 0);
        } else {
            EQ(info[0], PION_FFMPEG_KIND_AUDIO);
            EQ(n, info[7] * 4);
            const int16_t *pcm = (const int16_t *)(const void *)out;
            for (int i = 0; i < info[7]; i++, samples++) {
                EQ(pcm[2 * i], sample(samples, 0));
                EQ(pcm[2 * i + 1], sample(samples, 1));
            }
        }
        pion_ffmpeg_free(out);
    }
    EQ(frames, FRAMES);
    EQ(samples, FRAMES * PER);
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_reader_next(r, &out, info), 0); // the end stays the end
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_reader_next(r, &out, info), PION_FFMPEG_E_BAD_HANDLE);
}

static uint8_t *slurp(const char *path, int64_t *len) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL && fseek(f, 0, SEEK_END) == 0);
    *len = ftell(f);
    rewind(f);
    uint8_t *data = malloc((size_t)*len);
    CHECK(data != NULL && fread(data, 1, (size_t)*len, f) == (size_t)*len);
    fclose(f);
    return data;
}

static int near(int a, int b, int by) { return abs(a - b) <= by; }

// The next picture; 0 at the end. `grey` is taken from its middle, `red` from its corner.
static int picture(int64_t r, int64_t *info, int *grey, uint8_t red[4]) {
    uint8_t *out = NULL;
    int64_t n = pion_ffmpeg_reader_next(r, &out, info);
    if (n == 0) {
        return 0;
    }
    if (n < 0) {
        EQ(n, 1);
    }
    EQ(info[0], PION_FFMPEG_KIND_VIDEO);
    EQ(n, info[3] * info[4] * 4);
    const uint8_t *mid = out + (info[4] * 3 / 4 * info[3] + info[3] * 3 / 4) * 4;
    *grey = mid[1];
    EQ(mid[3], 255);
    memcpy(red, out + (info[4] / 10 * info[3] + info[3] / 10) * 4, 4);
    pion_ffmpeg_free(out);
    return 1;
}

static void test_lossy(void) {
    char path[512];
    int64_t info[14];
    int grey = 0;
    uint8_t red[4];
    make(at(path, "b.mp4"), NAMES("\0mpeg4\0\0aac\0g=12\nqmax=4\0"), 4000000);
    int64_t r = reader(path, 1, 0);
    CHECK(r > 0);
    int n = 0;
    for (; picture(r, info, &grey, red); n++) {
        EQ(info[1], n * 40000);
        CHECK(near(grey, 20 + n * 4, 6));
        CHECK(near(red[0], 200, 16) && near(red[1], 30, 16) && near(red[2], 30, 16));
    }
    EQ(n, FRAMES);
    // Any position, also back from the end: the picture shown then, whatever the keyframes are.
    static const int to[] = {31, 0, 49, 12, 13, 11};
    for (int i = 0; i < 6; i++) {
        EQ(pion_ffmpeg_reader_seek(r, to[i] * 40000 + 15000), 0);
        CHECK(picture(r, info, &grey, red));
        EQ(info[1], to[i] * 40000);
        CHECK(near(grey, 20 + to[i] * 4, 6));
    }
    EQ(pion_ffmpeg_reader_seek(r, 60000000), 0);
    EQ(picture(r, info, &grey, red), 0);
    EQ(pion_ffmpeg_reader_seek(r, -1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // From memory, scaled by width alone, audio resampled to mono.
    int64_t len = 0;
    uint8_t *data = slurp(path, &len);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 32, 0, 0, 0, 1};
    r = pion_ffmpeg_reader_open_bytes(data, len, cfg);
    CHECK(r > 0);
    CHECK(picture(r, info, &grey, red));
    EQ(info[3], 32);
    EQ(info[4], 24);
    CHECK(near(red[0], 200, 16));
    EQ(pion_ffmpeg_reader_close(r), 0);
    int64_t mono[PION_FFMPEG_RCFG_CELLS] = {0, 1, 0, 0, 16000, 1, 1};
    r = pion_ffmpeg_reader_open_bytes(data, len, mono);
    CHECK(r > 0);
    int64_t samples = 0, end = 0;
    uint8_t *out = NULL;
    while ((len = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        EQ(info[0], PION_FFMPEG_KIND_AUDIO);
        EQ(info[5], 16000);
        EQ(info[6], 1);
        EQ(len, info[7] * 2);
        CHECK(near((int)info[1], (int)end, 1000));
        end = info[1] + info[2];
        samples += info[7];
        pion_ffmpeg_free(out);
    }
    EQ(len, 0);
    CHECK(near((int)samples, 32000, 1100)); // 2 s and at most the encoder's padding
    EQ(pion_ffmpeg_reader_close(r), 0);
    free(data);
}

// MPEG-TS has no index, and B-frames come out of order: still the very picture, for every one.
static void test_no_index(void) {
    char path[512];
    int64_t info[14];
    int grey = 0;
    uint8_t red[4];
    make(at(path, "c.ts"), NAMES("mpegts\0mpeg2video\0\0mp2\0g=20\nbf=2\nqmax=4\0"), 4000000);
    int64_t r = reader(path, 1, 1);
    CHECK(r > 0);
    int64_t first = -1;
    for (int i = 0; i < FRAMES + 1; i++) {
        int n = i == 0 ? 0 : (i * 23) % FRAMES;
        uint8_t *out = NULL;
        EQ(pion_ffmpeg_reader_seek(r, n == 0 ? 0 : first + n * 40000 + 15000), 0);
        do { // past the sound
            pion_ffmpeg_free(out);
            CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
        } while (info[0] != PION_FFMPEG_KIND_VIDEO);
        first = first < 0 ? info[1] : first;
        CHECK(near((int)info[1], (int)first + n * 40000, 20));
        CHECK(near(out[(H * 3 / 4 * W + W * 3 / 4) * 4], 20 + n * 4, 6));
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    r = reader(path, 1, 0);
    EQ(pion_ffmpeg_reader_seek(r, 60000000), 0);
    EQ(picture(r, info, &grey, red), 0);
    EQ(pion_ffmpeg_reader_seek(r, 0), 0);
    CHECK(picture(r, info, &grey, red) && near(grey, 20, 6));
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// Truncated and damaged input ends or fails, whatever it is; never a crash or an endless loop.
static void test_damaged(void) {
    char path[512];
    int64_t len = 0;
    uint8_t *data = slurp(at(path, "b.mp4"), &len);
    uint8_t *bad = malloc((size_t)len);
    CHECK(bad != NULL);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    uint32_t seed = 7;
    for (int round = 0; round < 24; round++) {
        memcpy(bad, data, (size_t)len);
        int64_t n = round % 4 == 0 ? len * (round + 1) / 25 : len;
        for (int i = 0; i < round * 4; i++) {
            seed = seed * 1103515245u + 12345u;
            bad[(seed >> 8) % (uint32_t)n] = (uint8_t)(seed >> 3);
        }
        int64_t r = pion_ffmpeg_reader_open_bytes(bad, n, cfg);
        CHECK(r != 0);
        if (r < 0) {
            continue;
        }
        int errors = 0;
        for (int i = 0; i < 2000 && errors < 50; i++) {
            int64_t info[8];
            uint8_t *out = NULL;
            int64_t got = pion_ffmpeg_reader_next(r, &out, info);
            if (got == 0) {
                break;
            }
            CHECK((got > 0) == (out != NULL));
            errors += got < 0;
            pion_ffmpeg_free(out);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    free(bad);
    free(data);
}

static void test_refusals(void) {
    char path[512], other[1200];
    int64_t info[14];
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    CHECK(reader("/nonexistent/x.mp4", 1, 1) == -2); // ENOENT
    // A path, never a URL: no such file, or on Windows no valid name.
#if defined(_WIN32)
    EQ(reader("http://127.0.0.1:9/x.mp4", 1, 1), -22);
#else
    EQ(reader("http://127.0.0.1:9/x.mp4", 1, 1), -2);
#endif
    EQ(pion_ffmpeg_reader_open("a\0b", 3, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_open("", 0, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_open(NULL, 0, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_open_bytes(NULL, 5, cfg), PION_FFMPEG_E_BAD_ARG);
    CHECK(pion_ffmpeg_reader_open_bytes((const uint8_t *)"not a video at all", 18, cfg) < 0);
    cfg[PION_FFMPEG_RCFG_WIDTH] = 60000;
    cfg[PION_FFMPEG_RCFG_HEIGHT] = 60000;
    EQ(pion_ffmpeg_reader_open("x", 1, cfg), PION_FFMPEG_E_LIMIT);
    cfg[PION_FFMPEG_RCFG_WIDTH] = -1;
    EQ(pion_ffmpeg_reader_open("x", 1, cfg), PION_FFMPEG_E_BAD_ARG);

    // A playlist in memory cannot make the process read a file.
    cfg[PION_FFMPEG_RCFG_WIDTH] = cfg[PION_FFMPEG_RCFG_HEIGHT] = 0;
    snprintf(other, sizeof(other), "ffconcat version 1.0\nfile '%s'\n", at(path, "b.mp4"));
    int64_t r = pion_ffmpeg_reader_open_bytes((const uint8_t *)other, (int64_t)strlen(other), cfg);
    CHECK(r < 0);
    snprintf(other, sizeof(other), "#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:2,\nfile:%s\n#EXT-X-ENDLIST\n", path);
    r = pion_ffmpeg_reader_open_bytes((const uint8_t *)other, (int64_t)strlen(other), cfg);
    CHECK(r < 0);

    // Only looking: no decoder, no frames.
    r = reader(path, 0, 0);
    CHECK(r > 0);
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_reader_next(r, &out, info), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_writer_finish(r), PION_FFMPEG_E_BAD_HANDLE); // a reader is no writer
    EQ(pion_ffmpeg_writer_close(r), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_close(r), 0);
    static const int64_t forged[] = {0, -1, 1, 65536, INT64_MAX};
    for (int i = 0; i < 5; i++) {
        EQ(pion_ffmpeg_reader_seek(forged[i], 0), PION_FFMPEG_E_BAD_HANDLE);
        EQ(pion_ffmpeg_reader_close(forged[i]), PION_FFMPEG_E_BAD_HANDLE);
    }

    int64_t w[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 0, 0, 0, 0, 1};
    at(path, "refused.mp4");
    EQ(writer(path, NAMES("\0no_such_encoder\0\0\0\0"), w), PION_FFMPEG_E_NO_CODEC);
    EQ(writer(path, NAMES("\0aac\0\0\0\0"), w), PION_FFMPEG_E_BAD_ARG);
    EQ(writer(path, NAMES("\0mpeg4\0rgb24\0\0\0"), w), PION_FFMPEG_E_BAD_ARG);
    EQ(writer(path, NAMES("\0mpeg4\0\0\0no_such_option=1\0"), w), PION_FFMPEG_E_BAD_OPTION);
    EQ(writer(path, NAMES("\0mpeg4\0\0\0g\0"), w), PION_FFMPEG_E_BAD_ARG);
    EQ(writer(path, NAMES("\0mpeg4\0\0\0"), w), PION_FFMPEG_E_BAD_ARG); // five names
    CHECK(writer(path, NAMES("no_such_format\0mpeg4\0\0\0\0"), w) < 0);
    w[PION_FFMPEG_WCFG_WIDTH] = W + 1;
    EQ(writer(path, NAMES("\0mpeg4\0\0\0\0"), w), PION_FFMPEG_E_BAD_ARG); // odd with 4:2:0
    w[PION_FFMPEG_WCFG_WIDTH] = 0;
    EQ(writer(path, NAMES("\0mpeg4\0\0\0\0"), w), PION_FFMPEG_E_BAD_ARG);
    w[PION_FFMPEG_WCFG_VIDEO] = 0;
    EQ(writer(path, NAMES("\0mpeg4\0\0\0\0"), w), PION_FFMPEG_E_BAD_ARG); // nothing to write
    CHECK(access(path, F_OK) != 0);                                     // and no file came of it
    CHECK(pion_ffmpeg_has_codec("mpeg4", 5, 1) == 1 && pion_ffmpeg_has_codec("no_such", 7, 0) == 0);
}

// Explicit times go to frame slots; a taken slot drops the picture. No sound here.
static void test_times(void) {
    char path[512];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 0, 0, 0, 0, 1};
    static uint8_t rgba[W * H * 4];
    static const int64_t give[] = {0, 45000, 50000, 200000, 190000, -1};
    static const int taken[] = {1, 1, 0, 1, 0, 1};
    static const int64_t back[] = {0, 40000, 200000, 240000};
    int64_t w = writer(at(path, "t.mkv"), NAMES("\0ffv1\0\0\0\0"), cfg);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_audio(w, rgba, 4), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_writer_video(w, rgba, 4, -1), PION_FFMPEG_E_BAD_ARG); // refused, and still usable
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), INT64_MAX), PION_FFMPEG_E_BAD_ARG);
    for (int i = 0; i < 6; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), give[i]), taken[i]);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    int64_t r = reader(path, 1, 1);
    int64_t info[14];
    int grey = 0;
    uint8_t red[4];
    for (int i = 0; i < 4; i++) {
        CHECK(picture(r, info, &grey, red));
        EQ(info[1], back[i]);
    }
    EQ(picture(r, info, &grey, red), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // 44.1 kHz mono into an encoder that is given the rate it takes.
    int64_t only[PION_FFMPEG_WCFG_CELLS] = {0, 0, 0, 0, 0, 0, 1, 44100, 1, 0, 1};
    w = writer(at(path, "s.wav"), NAMES("\0\0\0\0\0"), only);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_audio(w, rgba, 3), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_writer_audio(w, NULL, 0), 0);
    EQ(pion_ffmpeg_writer_audio(w, rgba, sizeof(rgba)), 0);
    EQ(pion_ffmpeg_writer_close(w), 0); // not finished: freed all the same
}

// Copies `from` packet by packet; from packet `first` on, all are `by` ticks later.
static void shift(const char *from, const char *to, const char *format, int first, int64_t by) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    EQ(avformat_open_input(&in, from, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, format, to) >= 0);
    for (unsigned i = 0; i < in->nb_streams; i++) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[i]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = in->streams[i]->time_base;
    }
    out->avoid_negative_ts = 0;
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    int rc = 0;
    for (int i = 0; rc >= 0 && av_read_frame(in, pkt) >= 0; i++) {
        int s = pkt->stream_index;
        av_packet_rescale_ts(pkt, in->streams[s]->time_base, out->streams[s]->time_base);
        pkt->pts += i >= first ? by : 0;
        pkt->dts += i >= first ? by : 0;
        pkt->pos = -1;
        rc = av_write_frame(out, pkt); // may refuse the time: then the file ends here
        av_packet_unref(pkt);
    }
    av_write_trailer(out);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
}

// A file may name any time: none makes a sum overflow (UBSan looks), and those given are within 2^60.
static void test_far_times(void) {
    static const int64_t far[] = {INT64_MAX - (INT64_C(1) << 40), INT64_MIN + (INT64_C(1) << 40), INT64_C(1) << 61,
                                  -(INT64_C(1) << 61), INT64_C(9300000000000000), INT64_C(1) << 53, INT64_C(1) << 50,
                                  -(INT64_C(1) << 50)};
    static const int64_t to[] = {-1, 0, 1000000, INT64_C(1) << 58, INT64_C(1) << 60};
    const int64_t limit = INT64_C(1) << 60;
    char from[512], path[512];
    int opened = 0, refused = 0;
    at(from, "b.mp4");
    at(path, "far.bin");
    for (int k = 0; k < 8 * 2 * 2; k++) {
        int nut = k / 2 % 2; // whose muxer aborts on more than a quarter
        shift(from, path, nut ? "nut" : "matroska", k % 2 * 40, far[k / 4] / (nut ? 4 : 1));
        int64_t r = reader(path, 1, 1);
        if (r < 0) {
            refused++;
            continue;
        }
        opened++;
        for (int i = 0; i < 5; i++) {
            if (to[i] >= 0) {
                pion_ffmpeg_reader_seek(r, to[i]); // whether it can is the container's matter
            }
            for (int n = 0; n < 400; n++) {
                int64_t info[8];
                uint8_t *out = NULL;
                if (pion_ffmpeg_reader_next(r, &out, info) <= 0) {
                    break;
                }
                pion_ffmpeg_free(out);
                CHECK(info[1] >= -limit - 1000000 && info[1] <= limit && info[2] >= 0 && info[2] <= limit);
            }
        }
        EQ(pion_ffmpeg_reader_seek(r, limit + 1), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    CHECK(opened > 0 && refused > 0);
}

typedef struct race {
    int64_t handle;
    int bad;
} race_t;

static void *race_read(void *arg) {
    race_t *x = arg;
    for (int i = 0; i < 100000; i++) {
        int64_t info[8];
        uint8_t *out = NULL;
        int64_t n = pion_ffmpeg_reader_next(x->handle, &out, info);
        if (n == PION_FFMPEG_E_BAD_HANDLE) {
            return NULL;
        }
        if (n < 0 || (n == 0 && pion_ffmpeg_reader_seek(x->handle, 0) != 0 &&
                      pion_ffmpeg_reader_seek(x->handle, 0) != PION_FFMPEG_E_BAD_HANDLE)) {
            __atomic_store_n(&x->bad, 1, __ATOMIC_SEQ_CST);
        }
        pion_ffmpeg_free(out);
    }
    return NULL;
}

static void test_race(void) {
    char path[512];
    at(path, "a.mkv");
    for (int round = 0; round < 8; round++) {
        race_t x = {reader(path, 1, 1), 0};
        CHECK(x.handle > 0);
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            CHECK(pthread_create(&t[i], NULL, race_read, &x) == 0);
        }
        sleep_ms(round);
        EQ(pion_ffmpeg_reader_close(x.handle), 0);
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
        EQ(x.bad, 0);
    }
}

int main(void) {
#if defined(_WIN32)
    snprintf(g_dir, sizeof(g_dir), "%s\\pion-ffmpeg.%d", getenv("TEMP"), (int)getpid());
#else
    const char *tmp = getenv("TMPDIR");
    snprintf(g_dir, sizeof(g_dir), "%s/pion-ffmpeg.XXXXXX", tmp != NULL && *tmp != 0 ? tmp : "/tmp");
#endif
    CHECK(make_dir(g_dir) == 0);
    pion_ffmpeg_set_log_level(-8);
    test_lossless();
    test_lossy();
    test_no_index();
    test_damaged();
    test_refusals();
    test_times();
    test_far_times();
    test_race();
    static const char *const made[] = {"a.mkv", "b.mp4", "c.ts", "t.mkv", "s.wav", "far.bin"};
    char path[512];
    for (int i = 0; i < 6; i++) {
        unlink(at(path, made[i]));
    }
    CHECK(rmdir(g_dir) == 0);
    printf("pion_ffmpeg: all tests passed (FFmpeg %s)\n", pion_ffmpeg_version());
    return 0;
}
