// Standalone C11 test of `pion_ffmpeg.c` with encoders every FFmpeg build has (ffv1, mpeg4, mpeg2video,
// aac, mp2, pcm_s16le). It makes its own media in a fresh temporary directory and removes it.
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE // mkdtemp under -std=c11
#endif

#include "pion_ffmpeg.h"

#include <errno.h>
#include <libavfilter/avfilter.h>
#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/opt.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

static int near(int a, int b, int by) { return abs(a - b) <= by; }

// An encoder that not every machine has: skipped where it cannot be opened.
static void test_encoder(const char *encoder, const char *format) {
    enum { DW = 320, DH = 240 };
    char path[512], names[128];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, DW, DH, FPS, 1, 2000000, 0, 0, 0, 0, 1};
    if (!pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1)) {
        return;
    }
    int len = snprintf(names, sizeof(names), "%c%s%c%s%c%c%c", 0, encoder, 0, format, 0, 0, 0);
    int64_t w = writer(at(path, "d.mp4"), names, len + 1, cfg);
    if (w < 0) {
        char why[128];
        pion_ffmpeg_strerror((int32_t)w, why, sizeof(why));
        printf("skipped: %s cannot run here (%s)\n", encoder, why);
        FILE *f = fopen(path, "rb");
        CHECK(f == NULL);
        return;
    }
    static uint8_t rgba[DW * DH * 4];
    for (int i = 0; i < FRAMES; i++) {
        memset(rgba, 20 + i * 4, sizeof(rgba));
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    int64_t r = reader(path, 1, 0);
    CHECK(r > 0);
    int n = 0;
    int64_t info[14], got = 0;
    uint8_t *out = NULL;
    for (; (got = pion_ffmpeg_reader_next(r, &out, info)) > 0; n++) {
        EQ(got, sizeof(rgba));
        EQ(info[1], n * 40000);
        CHECK(near(out[(DH / 2 * DW + DW / 2) * 4 + 1], 20 + n * 4, 8));
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(n, FRAMES);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(path) == 0);
    printf("ok %s %s\n", encoder, format);
}

// PION_FFMPEG_TEST_OPENH264: Cisco's library, for an FFmpeg that takes it.
static void test_openh264(void) {
    const char *lib = getenv("PION_FFMPEG_TEST_OPENH264");
    EQ(pion_ffmpeg_load_openh264("libopenh264.so", 3), PION_FFMPEG_E_BAD_ARG);
    CHECK(pion_ffmpeg_load_openh264("/nonexistent/libopenh264.so", 27) < 0);
    if (lib != NULL && *lib != 0) {
        EQ(pion_ffmpeg_load_openh264("/bin/sh", 7), -1094995529);
        EQ(pion_ffmpeg_load_openh264(lib, (int64_t)strlen(lib)), 0);
        test_encoder("libopenh264", "");
    }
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
        if (nut && av_guess_format("nut", NULL, NULL) == NULL) {
            continue; // a slim build
        }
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

static const int64_t ONE_VIDEO[] = {1, 1, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0};

static int64_t graph(const char *text, const char *labels, int64_t labels_len, const int64_t *cfg) {
    static char names[4096];
    size_t n = strlen(text) + 1;
    CHECK(n + (size_t)labels_len <= sizeof(names));
    memcpy(names, text, n);
    memcpy(names + n, labels, (size_t)labels_len);
    return pion_ffmpeg_filter_open(names, (int64_t)n + labels_len, cfg);
}

static int64_t graph1(const char *text) { return graph(text, NAMES("in"), ONE_VIDEO); }

// PION_FFMPEG_TEST_ENCODER: an H.264 encoder that has to work here. A file is decoded, filtered and encoded
// with it into an MP4, which is then read back; where that cannot be done the test fails, it never skips.
static void test_transcode(void) {
    enum { DW = 320, DH = 240 };
    const char *encoder = getenv("PION_FFMPEG_TEST_ENCODER");
    if (encoder == NULL || *encoder == 0) {
        return;
    }
    char from[512], to[512], names[256], codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, DW, DH, FPS, 1, 2000000, 0, 0, 0, 0, 1};
    const char *options = strcmp(encoder, "h264_mf") == 0 ? "hw_encoding=0" : "";
    if (!pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1)) {
        fprintf(stderr, "this FFmpeg has no encoder %s\n", encoder);
        exit(1);
    }
    make(at(from, "a.mkv"), NAMES("matroska\0ffv1\0bgr0\0pcm_s16le\0\0"), 0);
    int64_t r = reader(from, 1, 0);
    CHECK(r > 0);
    int64_t f = graph1("hflip,scale=320:240");
    CHECK(f > 0);
    int len = snprintf(names, sizeof(names), "mp4%c%s%c%c%c%s%c", 0, encoder, 0, 0, 0, options, 0);
    pion_ffmpeg_set_log_level(40); // names the system's encoder in the output
    int64_t w = writer(at(to, "h.mp4"), names, len + 1, cfg);
    pion_ffmpeg_set_log_level(-8);
    if (w <= 0) {
        EQ(w, 1);
    }
    int64_t info[14], got = 0;
    uint8_t *out = NULL;
    int sent = 0, ended = 0;
    for (;;) {
        got = pion_ffmpeg_filter_next(f, &out, info);
        if (got > 0) {
            EQ(got, DW * DH * 4);
            EQ(pion_ffmpeg_writer_video(w, out, got, info[1]), 1);
            pion_ffmpeg_free(out);
            sent++;
            continue;
        }
        EQ(got, 0);
        if (info[0] == 0) {
            break;
        }
        CHECK(!ended);
        got = pion_ffmpeg_reader_next(r, &out, info);
        if (got == 0) {
            EQ(pion_ffmpeg_filter_end(f, 0), 0);
            ended = 1;
            continue;
        }
        EQ(got, W * H * 4);
        EQ(pion_ffmpeg_filter_video(f, 0, out, got, W, H, info[1]), 1);
        pion_ffmpeg_free(out);
    }
    EQ(sent, FRAMES);
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);

    r = reader(to, 1, 0);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_info(r, info, codec), 1);
    int64_t duration = info[0];
    CHECK(near((int)duration, 2000000, 40000));
    EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
    CHECK(strcmp(codec, "h264") == 0);
    EQ(info[1], DW);
    EQ(info[2], DH);
    int n = 0;
    for (; (got = pion_ffmpeg_reader_next(r, &out, info)) > 0; n++) {
        EQ(got, DW * DH * 4);
        EQ(info[1], n * 40000);
        CHECK(near(out[(DH / 2 * DW + DW / 2) * 4 + 1], 20 + n * 4, 8));
        const uint8_t *corner = out + (10 * DW + DW - 10) * 4; // the red one, mirrored
        CHECK(corner[0] > 150 && corner[1] < 80);
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(n, FRAMES);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(to) == 0);
    printf("ok decode, filter, %s, MP4 and back: %d frames of %dx%d, %.2f s, %s\n", encoder, n, DW, DH,
           (double)duration / 1e6, codec);
}

static void test_filter(void) {
    static uint8_t rgba[W * H * 4];
    static const int64_t two[] = {2, 1, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0,
                                  PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0};
    int64_t info[8];
    uint8_t *out = NULL;
    int64_t f = graph("[b][a]hstack,vflip", NAMES("a\0b"), two);
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_output(f, info), 0);
    EQ(info[0], PION_FFMPEG_KIND_VIDEO);
    EQ(info[1], 2 * W);
    EQ(info[2], H);
    EQ(info[3], FPS * info[4]);
    int sent[2] = {0, 0}, got = 0;
    for (;;) {
        int64_t n = pion_ffmpeg_filter_next(f, &out, info);
        if (n == 0 && info[0] == 0) {
            break;
        }
        if (n == 0) {
            EQ(info[0], -1);
            int i = (int)info[1];
            CHECK(i == 0 || i == 1);
            if (sent[i] == 5) {
                EQ(pion_ffmpeg_filter_end(f, i), 0);
                continue;
            }
            paint(rgba, sent[i]++ + i * 20);
            EQ(pion_ffmpeg_filter_video(f, i, rgba, sizeof(rgba), W, H, PION_FFMPEG_UNKNOWN), 1);
            continue;
        }
        EQ(n, 2 * W * H * 4);
        EQ(info[1], got * 40000);
        EQ(info[2], 40000);
        // Upside down, `b` on the left: its corner is now at the bottom.
        EQ(out[0], 20 + (20 + got) * 4);
        EQ(out[(W + 1) * 4], 20 + got * 4);
        EQ(out[(H - 1) * 2 * W * 4], 200);
        got++;
        pion_ffmpeg_free(out);
    }
    EQ(got, 5);
    EQ(sent[0], 5);
    EQ(sent[1], 5);
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, 0), 0); // ended
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), H, W, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba) - 1, W, H, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_video(f, 2, rgba, sizeof(rgba), W, H, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_video(f, -1, rgba, sizeof(rgba), W, H, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_audio(f, 0, rgba, 4, RATE, 2, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_end(f, 2), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_next(f, &out, info), PION_FFMPEG_E_BAD_HANDLE); // a filter is no reader
    EQ(pion_ffmpeg_writer_close(f), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_filter_close(f), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_filter_next(f, &out, info), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_filter_output(f, info), PION_FFMPEG_E_BAD_HANDLE);

    // Sound whose times are microseconds, as a reader gives them, stays without gaps.
    static const int64_t audio[] = {1, 1, 0, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, 44100, 2};
    static int16_t pcm[1024 * 2];
    f = graph("anull", NAMES("in"), audio);
    CHECK(f > 0);
    int64_t samples = 0;
    for (int i = 0; i < 40; i++) {
        sound(pcm, i * 1024, 1024);
        EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, sizeof(pcm), 44100, 2, (int64_t)i * 1024 * 1000000 / 44100), 1);
        EQ(pion_ffmpeg_filter_next(f, &out, info), (int64_t)sizeof(pcm));
        CHECK(memcmp(out, pcm, sizeof(pcm)) == 0);
        EQ(info[1], (samples * 1000000 + 22050) / 44100);
        EQ(info[7], 1024);
        samples += info[7];
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_filter_audio(f, 0, NULL, 0, 44100, 2, 0), 1);
    EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, 6, 44100, 2, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, 4, 48000, 2, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_close(f), 0); // with nothing ended

    int64_t cfg[10];
    memcpy(cfg, ONE_VIDEO, sizeof(cfg));
    EQ(pion_ffmpeg_filter_open(NAMES("null"), cfg), PION_FFMPEG_E_BAD_ARG); // no label
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in\0x"), cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_open(NULL, 5, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in"), NULL), PION_FFMPEG_E_BAD_ARG);
    cfg[2] = 1;
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in"), cfg), PION_FFMPEG_E_BAD_ARG); // no path
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in\0relative"), cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in\0/no/such/file"), cfg), AVERROR(ENOENT));
    cfg[2] = PION_FFMPEG_MAX_FILES + 1;
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in"), cfg), PION_FFMPEG_E_BAD_ARG);
    cfg[2] = 0;
    cfg[0] = PION_FFMPEG_MAX_INPUTS + 1;
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in"), cfg), PION_FFMPEG_E_BAD_ARG);
}

// Every option of every filter this FFmpeg has that seems to name a file is refused, by its filter or
// by itself. A filter that a later FFmpeg adds is on no list; an option it adds to an allowed one shows here.
static int says(const char *text, const char *word) {
    size_t n = strlen(word);
    for (; text != NULL && *text != 0; text++) {
        if (av_strncasecmp(text, word, n) == 0) {
            return 1;
        }
    }
    return 0;
}

// Whether the option may name something outside the graph: a file, a codec, a device, a library, or, being
// a dictionary, options for something else.
static int reaches_out(const char *filter, const AVOption *o) {
    static const char *const words[] = {"file",   "path",    "dir",     "model", "codec",   "coder",    "device",
                                        "driver", "backend", "hwaccel", "url",   "uri",     "protocol", "socket",
                                        "host",   "command", "librar",  "plugin"};
    // The data itself.
    static const char *const data[][2] = {{"ass", "script"}, {"ssim360", "heatmap_str"}};
    int type = o->type;
#if LIBAVUTIL_VERSION_MAJOR >= 59
    type &= ~AV_OPT_TYPE_FLAG_ARRAY;
#endif
    if (type == AV_OPT_TYPE_DICT || type == AV_OPT_TYPE_BINARY) {
        return 1;
    }
    for (size_t i = 0; i < sizeof(data) / sizeof(data[0]); i++) {
        if (strcmp(filter, data[i][0]) == 0 && strcmp(o->name, data[i][1]) == 0) {
            return 0;
        }
    }
    for (size_t i = 0; type == AV_OPT_TYPE_STRING && i < sizeof(words) / sizeof(words[0]); i++) {
        if (says(o->name, words[i]) || says(o->help, words[i])) {
            return 1;
        }
    }
    return 0;
}

// Requires a refusal of every such option of `class`. `path` is not listed. Gives how many there were.
static int walk_options(const char *filter, const AVClass *class, const char *path, const char *listed,
                        int64_t listed_len) {
    // "in", then a file that is there and that no option names.
    static const int64_t one_file[] = {1, 1, 1, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0};
    char text[1024];
    int seen = 0;
    const AVOption *o = NULL;
    while (class != NULL && (o = av_opt_next(&class, o)) != NULL) {
        if (!reaches_out(filter, o)) {
            continue;
        }
        snprintf(text, sizeof(text), "%s=%s=%s", filter, o->name, path);
        int64_t f = graph1(text);
        if (f == PION_FFMPEG_E_FILTER_REFUSED) {
            f = graph(text, listed, listed_len, one_file); // nor does another listed file change that
        }
        if (f != PION_FFMPEG_E_FILTER_REFUSED) {
            fprintf(stderr, "%s: %lld\n", text, (long long)f);
            exit(1);
        }
        seen++;
    }
    return seen;
}

static void test_filter_files(void) {
    char text[1024], path[512];
    void *it = NULL;
    const AVFilter *filter;
    int seen = 0;
    static const int64_t one_file[] = {1, 1, 1, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0};
    char listed[600] = "in";
    at(listed + 3, "listed.cube");
    int64_t listed_len = 3 + (int64_t)strlen(listed + 3) + 1;
    FILE *made = fopen(listed + 3, "w");
    CHECK(made != NULL && fputs("LUT_3D_SIZE 2\n1 1 1\n0 1 1\n1 0 1\n0 0 1\n1 1 0\n0 1 0\n1 0 0\n0 0 0\n", made) >= 0);
    CHECK(fclose(made) == 0);
    at(path, "touched");
    while ((filter = av_filter_iterate(&it)) != NULL) {
        // A filter takes from the same text its own options, those of what it works with (libswscale's for
        // `scale`), and those that all filters have.
        const AVClass *child;
        void *children = NULL;
        seen += walk_options(filter->name, filter->priv_class, path, listed, listed_len);
        while (filter->priv_class != NULL &&
               (child = av_opt_child_class_iterate(filter->priv_class, &children)) != NULL) {
            seen += walk_options(filter->name, child, path, listed, listed_len);
        }
        seen += walk_options(filter->name, avfilter_get_class(), path, listed, listed_len);
    }
    CHECK(seen > 10);
    CHECK(access(path, F_OK) != 0);
    // The listed file itself opens, where it is what the filter takes.
    snprintf(text, sizeof(text), "lut3d=%s", listed + 3);
    int64_t f = graph(text, listed, listed_len, one_file);
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_close(f), 0);
    snprintf(text, sizeof(text), "movie=%s[m];[in][m]overlay", listed + 3);
    CHECK(graph(text, listed, listed_len, one_file) < 0);
    CHECK(remove(listed + 3) == 0);
    static const char *const never[] = {"movie", "amovie", "sendcmd", "asendcmd", "zmq", "azmq", "subtitles", "ass",
                                        "frei0r", "ladspa", "lv2", "buffer", "abuffer", "buffersink", "hwupload",
                                        // These sleep.
                                        "cue", "acue", "realtime", "arealtime"};
    for (size_t i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
        int64_t want = avfilter_get_by_name(never[i]) != NULL ? PION_FFMPEG_E_FILTER_REFUSED : PION_FFMPEG_E_NO_FILTER;
        EQ(graph1(never[i]), want);
        snprintf(text, sizeof(text), "null,%s@null", never[i]);
        EQ(graph1(text), want);
    }
}

static const int64_t ONE_AUDIO[] = {1, 1, 0, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 1};

// A model for `arnndn` whose weights are all 0. `sizes`: inputs and outputs of each layer in the file. It
// ends after `lines` lines.
static int64_t with_file(const char *text, const char *path) {
    static const int64_t cfg[] = {1, 1, 1, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0};
    char names[600] = "in";
    snprintf(names + 3, sizeof(names) - 3, "%s", path);
    return graph(text, names, 3 + (int64_t)strlen(path) + 1, cfg);
}

// Only files and folders can be listed: opening a pipe that nobody writes to would wait for ever.
static void test_filter_listed(void) {
    char path[512], text[1024];
    EQ(with_file("null", at(path, "none")), AVERROR(ENOENT));
#if defined(_WIN32)
    EQ(with_file("null", "\\\\.\\NUL"), PION_FFMPEG_E_BAD_ARG);
    EQ(with_file("null", "//./pipe/none"), PION_FFMPEG_E_BAD_ARG);
    EQ(with_file("null", "\\\\?\\GLOBALROOT\\Device\\Null"), PION_FFMPEG_E_BAD_ARG);
#else
    at(path, "pipe.cube");
#if defined(__ANDROID__) // its shell may not make pipes in /data/local/tmp
    int piped = mkfifo(path, 0600) == 0;
    if (!piped) {
        CHECK(errno == EACCES || errno == EPERM);
        puts("skipped: no pipe can be made here");
    }
#else
    int piped = 1;
    CHECK(mkfifo(path, 0600) == 0);
#endif
    const char *const wrong[] = {"/dev/null", "/dev/zero", path};
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]) - !piped; i++) {
        EQ(with_file("null", wrong[i]), PION_FFMPEG_E_BAD_ARG);
        snprintf(text, sizeof(text), "lut3d=%s", wrong[i]);
        EQ(with_file(text, wrong[i]), PION_FFMPEG_E_BAD_ARG);
    }
    CHECK(!piped || remove(path) == 0);
#endif
    // A folder is for `fontsdir` (which `ffmpeg_test.pion` opens), a file for everything else.
    int64_t f = with_file("null", g_dir);
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_close(f), 0);
    static const char *const files[] = {"lut3d=", "movie=", "curves=psfile="};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        snprintf(text, sizeof(text), "%s%s", files[i], g_dir);
        EQ(with_file(text, g_dir), PION_FFMPEG_E_FILTER_REFUSED);
    }
    if (avfilter_get_by_name("subtitles") != NULL) {
        FILE *made = fopen(at(path, "a.srt"), "w");
        CHECK(made != NULL && fputs("1\n00:00:00,000 --> 00:00:01,000\nx\n", made) >= 0 && fclose(made) == 0);
        snprintf(text, sizeof(text), "subtitles=fontsdir=%s", path);
        EQ(with_file(text, path), PION_FFMPEG_E_FILTER_REFUSED);
        CHECK(remove(path) == 0);
    }
}

static void write_model(const char *path, const int sizes[6][2], int lines) {
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    int line = 0;
    if (line++ < lines) {
        fputs("rnnoise-nu model file version 1\n", f);
    }
    for (int i = 0; i < 6; i++) {
        int in = sizes[i][0], n = sizes[i][1], gru = i >= 1 && i <= 3, gates = gru ? 3 : 1;
        if (line++ < lines) {
            fprintf(f, "%d %d 1\n", in, n);
        }
        if (line >= lines) {
            break; // the sizes may be far too large to count with
        }
        int counts[] = {in * n * gates, gru ? n * n * gates : 0, n * gates};
        for (int k = 0; k < 3; k++) {
            if (counts[k] == 0 || line++ >= lines) {
                continue;
            }
            for (int v = 0; v < counts[k]; v++) {
                fputs(v == 0 ? "0" : " 0", f);
            }
            fputc('\n', f);
        }
    }
    CHECK(fclose(f) == 0);
}

static int64_t with_model(const char *option, const char *path) {
    static const int64_t cfg[] = {1, 1, 1, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 1};
    char text[1024];
    char listed[600] = "in";
    snprintf(listed + 3, sizeof(listed) - 3, "%s", path);
    snprintf(text, sizeof(text), "arnndn=%s%s", option, path);
    CHECK(graph(text, NAMES("in"), ONE_AUDIO) == PION_FFMPEG_E_FILTER_REFUSED); // it is not listed there
    return graph(text, listed, 3 + (int64_t)strlen(path) + 1, cfg);
}

// Only a model that is whole and whose layers fit gets to FFmpeg, which looks at little of that before 9.1.
static void test_filter_model(void) {
    static const int good[6][2] = {{42, 2}, {2, 3}, {47, 4}, {49, 5}, {5, 22}, {3, 1}};
    static uint8_t pcm[480 * 2];
    char path[512];
    int64_t info[8];
    uint8_t *out = NULL;
    at(path, "a.rnnn");
    write_model(path, good, 100);
    static const char *const options[] = {"", "m=", "model=", "mix=0.5:m="};
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        int64_t f = with_model(options[i], path);
        CHECK(f > 0);
        int64_t got = 0;
        for (int k = 0; k < 20; k++) {
            sound((int16_t *)pcm, k * 240, 240); // stereo there: 480 samples here
            EQ(pion_ffmpeg_filter_audio(f, 0, pcm, sizeof(pcm), RATE, 1, PION_FFMPEG_UNKNOWN), 1);
            int64_t n;
            while ((n = pion_ffmpeg_filter_next(f, &out, info)) > 0) {
                got += n;
                pion_ffmpeg_free(out);
            }
            EQ(n, 0);
        }
        CHECK(got > 0);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    for (int lines = 0; lines < 22; lines++) { // 1 + 3 + 4 + 4 + 4 + 3 + 3 make a whole one
        write_model(path, good, lines);
        EQ(with_model("m=", path), AVERROR_INVALIDDATA);
    }
    static const int wrong[] = {-1, 0, 1, 21, 23, 41, 43, 128, 129, 100000, 2147483647};
    for (int i = 0; i < 12; i++) {
        for (size_t k = 0; k < sizeof(wrong) / sizeof(wrong[0]); k++) {
            int sizes[6][2];
            memcpy(sizes, good, sizeof(sizes));
            if (sizes[i / 2][i % 2] == wrong[k]) {
                continue;
            }
            sizes[i / 2][i % 2] = wrong[k];
            // The numbers of weights go with the size unless that is far off.
            write_model(path, sizes, wrong[k] < 0 || wrong[k] > 129 ? 2 : 100);
            EQ(with_model("m=", path), AVERROR_INVALIDDATA);
        }
    }
    static const char *const texts[] = {
        "", "rnnoise-nu model file version 2\n42 2 1\n", "rnnoise-nu model file version 1", "LUT_3D_SIZE 2\n1 1 1\n",
        "rnnoise-nu model file version 1\n42 2 1\n0 0 x 0\n", "rnnoise-nu model file version 1\n99999999999999999999 2 1\n",
    };
    for (size_t i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
        FILE *f = fopen(path, "w");
        CHECK(f != NULL && fputs(texts[i], f) >= 0 && fclose(f) == 0);
        EQ(with_model("m=", path), AVERROR_INVALIDDATA);
    }
    CHECK(remove(path) == 0);
}

// Times far off, given or made by the graph, are refused or held within 2^60; no sum overflows (UBSan looks).
static void test_filter_times(void) {
    static const uint8_t rgba[W * H * 4];
    static const int64_t given[] = {INT64_MIN + 1, INT64_MAX, -(INT64_C(1) << 60) - 1, (INT64_C(1) << 60) + 1,
                                    -(INT64_C(1) << 60), INT64_C(1) << 60, 0};
    static const char *const graphs[] = {"null", "setpts=PTS+9e18", "setpts=-9e18", "settb=1/1000,setpts=9e18",
                                         "setpts=NAN"};
    const int64_t limit = INT64_C(1) << 60;
    for (size_t g = 0; g < sizeof(graphs) / sizeof(graphs[0]); g++) {
        int64_t f = graph1(graphs[g]);
        CHECK(f > 0);
        for (int i = 0; i < 7; i++) {
            int64_t info[8];
            uint8_t *out = NULL;
            EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, given[i]), i < 4 ? PION_FFMPEG_E_BAD_ARG : 1);
            while (i >= 4 && pion_ffmpeg_filter_next(f, &out, info) > 0) {
                CHECK(info[1] >= -limit && info[1] <= limit && info[2] >= 0 && info[2] <= limit);
                pion_ffmpeg_free(out);
            }
        }
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    // One picture in 68 years: the times that follow on by themselves go far, too.
    static const int64_t slow[] = {1, 1, 0, PION_FFMPEG_KIND_VIDEO, W, H, 1, INT32_MAX, 0, 0};
    int64_t f = graph("null", NAMES("in"), slow);
    CHECK(f > 0);
    int64_t last = 0;
    for (int i = 0; i < 9000; i++) {
        int64_t info[8];
        uint8_t *out = NULL;
        EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, i == 0 ? limit / 2 : PION_FFMPEG_UNKNOWN), 1);
        CHECK(pion_ffmpeg_filter_next(f, &out, info) > 0);
        CHECK(info[1] >= last && info[1] <= limit && info[2] >= 0 && info[2] <= limit);
        last = info[1];
        pion_ffmpeg_free(out);
    }
    EQ(last, limit);
    EQ(pion_ffmpeg_filter_close(f), 0);
}

// Loops are refused before FFmpeg sees them: with some of these it never comes back, or takes all memory.
static void test_filter_loops(void) {
    static const char *const video[] = {
        "[a]scale[a];[in]null[out]",
        "[in]null[out];[a]null[a]",
        "[a]hflip[b];[b]vflip[a];[in]null",
        "[in][b]overlay,split[b][out]",
        "[in]split[x][y];[x][b]overlay[c];[c][y]overlay,split[out][b]",
        "[in][b]concat,split[b][out]",
        "[in][b]interleave,split[b][out]",
    };
    static const char *const audio[] = {
        "[a]anull[a];[in]anull",
        "[in][b]amix,asplit[b][out]",
        "[in][b]acrossfade=d=0.01,asplit[b][out]",
        "[in][b]amerge,asplit[b][out]",
    };
    for (size_t i = 0; i < sizeof(video) / sizeof(video[0]); i++) {
        EQ(graph1(video[i]), PION_FFMPEG_E_BAD_GRAPH);
    }
    for (size_t i = 0; i < sizeof(audio) / sizeof(audio[0]); i++) {
        EQ(graph(audio[i], NAMES("in"), ONE_AUDIO), PION_FFMPEG_E_BAD_GRAPH);
    }
    int64_t want = avfilter_get_by_name("feedback") != NULL ? PION_FFMPEG_E_FILTER_REFUSED : PION_FFMPEG_E_NO_FILTER;
    EQ(graph1("[in][b]feedback[out][a];[a]hflip[b]"), want);
    // Labels used before they are made, and ways that part and meet again, are no loops.
    static const char *const fine[] = {
        "[b]vflip[out];[in]hflip[b]",
        "[a][b]overlay[out];[c]split[a][b];[in]null[c]",
        "[in]split=3[a][b][c];[a][b]overlay[d];[d][c]overlay",
    };
    for (size_t i = 0; i < sizeof(fine) / sizeof(fine[0]); i++) {
        int64_t f = graph1(fine[i]);
        CHECK(f > 0);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
}

// `filters` times `null`, for one picture. FFmpeg goes down the chain by calling itself.
static void *run_chain(void *arg) {
    static const uint8_t rgba[W * H * 4];
    static char names[(PION_FFMPEG_MAX_FILTERS + 1) * 5 + 4];
    int filters = *(int *)arg;
    size_t n = 0;
    for (int i = 1; i < filters; i++, n += 5) {
        memcpy(names + n, "null,", 5);
    }
    memcpy(names + n, "null\0in", 8);
    int64_t f = pion_ffmpeg_filter_open(names, (int64_t)n + 8, ONE_VIDEO);
    if (filters > PION_FFMPEG_MAX_FILTERS) {
        EQ(f, PION_FFMPEG_E_LIMIT);
        return NULL;
    }
    CHECK(f > 0);
    int64_t info[8];
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, 0), 1);
    EQ(pion_ffmpeg_filter_next(f, &out, info), (int64_t)sizeof(rgba));
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_filter_close(f), 0);
    return NULL;
}

static void test_filter_chain(void) {
    pthread_attr_t small; // what a thread has on macOS
    CHECK(pthread_attr_init(&small) == 0 && pthread_attr_setstacksize(&small, 512 * 1024) == 0);
    for (int filters = PION_FFMPEG_MAX_FILTERS; filters <= PION_FFMPEG_MAX_FILTERS + 1; filters++) {
        pthread_t t;
        CHECK(pthread_create(&t, &small, run_chain, &filters) == 0);
        pthread_join(t, NULL);
    }
    pthread_attr_destroy(&small);
}

// Damaged descriptions open or fail, whatever they are; never a crash or a leak.
static void test_filter_damaged(void) {
    static const char *const seeds[] = {
        "[in]split=2[a][b];[a]hflip[c];[c][b]overlay=x=4:y='min(8,t)'[out]",
        "scale@s=32:24:flags=bicubic,hue=h=20:s=1.2,format=pix_fmts=rgba|rgb24,setpts=PTS/2",
        "[in]crop=w=iw/2:h=ih/2,pad=64:48:1:1:red [x]; [x] drawbox=1:1:8:8:blue@0.5, null [out]",
    };
    static const char bytes[] = "[]=:,;'\\@ |ain0";
    uint32_t seed = 11;
    int opened = 0;
    for (int round = 0; round < 600; round++) {
        char text[256];
        snprintf(text, sizeof(text), "%s", seeds[round % 3]);
        size_t n = strlen(text);
        for (int i = 0; i < round % 5; i++) {
            seed = seed * 1103515245u + 12345u;
            size_t to = (seed >> 8) % n;
            if (seed >> 31) {
                text[to] = bytes[(seed >> 4) % (sizeof(bytes) - 1)];
            } else {
                memmove(text + to, text + to + 1, n - to);
                n--;
            }
        }
        int64_t f = graph1(text);
        CHECK(f != 0);
        if (f > 0) {
            opened++;
            EQ(pion_ffmpeg_filter_close(f), 0);
        }
    }
    CHECK(opened >= 120);
}

static void *race_filter(void *arg) {
    int64_t f = *(int64_t *)arg;
    static const uint8_t rgba[W * H * 4];
    for (int i = 0; i < 100000; i++) {
        int64_t info[8];
        uint8_t *out = NULL;
        int64_t n = i % 2 ? pion_ffmpeg_filter_next(f, &out, info)
                          : pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, PION_FFMPEG_UNKNOWN);
        pion_ffmpeg_free(out);
        if (n == PION_FFMPEG_E_BAD_HANDLE) {
            return NULL;
        }
        CHECK(n >= 0);
    }
    return NULL;
}

static void test_filter_race(void) {
    for (int round = 0; round < 8; round++) {
        int64_t f = graph1("hflip,negate");
        CHECK(f > 0);
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            CHECK(pthread_create(&t[i], NULL, race_filter, &f) == 0);
        }
        usleep((useconds_t)(1000 * round));
        EQ(pion_ffmpeg_filter_close(f), 0);
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
    }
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
    test_encoder("h264_vaapi", ""); // through a device's memory, as the next one
    test_encoder("h264_videotoolbox", "videotoolbox_vld");
    test_encoder("h264_mf", "");
    test_encoder("h264_mediacodec", "");
    test_openh264();
    test_refusals();
    test_times();
    test_far_times();
    test_race();
    test_filter();
    test_transcode();
    test_filter_files();
    test_filter_listed();
    test_filter_model();
    test_filter_times();
    test_filter_loops();
    test_filter_chain();
    test_filter_damaged();
    test_filter_race();
    static const char *const made[] = {"a.mkv", "b.mp4", "c.ts", "t.mkv", "s.wav", "far.bin"};
    char path[512];
    for (int i = 0; i < 6; i++) {
        unlink(at(path, made[i]));
    }
    CHECK(rmdir(g_dir) == 0);
    printf("pion_ffmpeg: all tests passed (FFmpeg %s)\n", pion_ffmpeg_version());
    return 0;
}
