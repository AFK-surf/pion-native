// Standalone C11 test of `pion_audio_loopback.c`, built three ways by `scripts/c-suite.sh`
// (-O2 -Werror, ASan+UBSan, TSan). Everything runs on synthetic streams, so it needs no audio
// hardware, never opens a system device and never triggers a permission prompt; the real
// backend is exercised only with `PION_AUDIO_LOOPBACK_SYSTEM_PROBE=1`.
//
// Covers: argument and handle validation (forged, stale, double close), exact passthrough,
// i16 quantization (rounding, saturation, NaN, infinities), partial blocks, drop-oldest
// overflow accounting, ring wrap-around, channel mixing, linear resampling (2x up, 3x down,
// 44.1 -> 48 kHz block count), the synthetic tone, timeouts and wake-ups, a blocked reader
// released by close, torn-block detection under a racing producer, 8-thread read / stats /
// feed / close races on paced streams, open/close churn, the table limit and native error
// mappings.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "pion_audio_loopback.h"

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define E_INVALID   PION_AUDIO_LOOPBACK_E_INVALID_ARG
#define E_SMALL     PION_AUDIO_LOOPBACK_E_BUFFER_TOO_SMALL
#define E_BLOCK     PION_AUDIO_LOOPBACK_E_WOULD_BLOCK
#define E_CLOSED    PION_AUDIO_LOOPBACK_E_CLOSED
#define E_BAD       PION_AUDIO_LOOPBACK_E_BAD_HANDLE
#define E_FULL      PION_AUDIO_LOOPBACK_E_TABLE_FULL

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        __atomic_fetch_add(&g_checks, 1, __ATOMIC_RELAXED);                                        \
        if (!(cond)) {                                                                             \
            __atomic_fetch_add(&g_failures, 1, __ATOMIC_RELAXED);                                  \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);              \
        }                                                                                          \
    } while (0)

#define CHECK_EQ(a, b)                                                                             \
    do {                                                                                           \
        long long va_ = (long long)(a);                                                            \
        long long vb_ = (long long)(b);                                                            \
        __atomic_fetch_add(&g_checks, 1, __ATOMIC_RELAXED);                                        \
        if (va_ != vb_) {                                                                          \
            __atomic_fetch_add(&g_failures, 1, __ATOMIC_RELAXED);                                  \
            fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = %lld, %s = %lld\n", __FILE__, __LINE__, #a, va_, #b, \
                    vb_);                                                                          \
        }                                                                                          \
    } while (0)

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) != 0) {
    }
}

// A fed (speed 0) synthetic stream.
static int64_t open_fed(int rate, int ch, int frame_ms, int ring_ms, int src_rate, int src_ch) {
    return pion_audio_loopback_open_synthetic(rate, ch, frame_ms, ring_ms, src_rate, src_ch, 440, 0);
}

static int inject(int64_t h, const float *v, int frames, int src_ch) {
    return pion_audio_loopback_inject_f32(h, (const uint8_t *)v, (int64_t)frames * src_ch * 4, frames);
}

// Injects `frames` mono-or-wider frames whose every sample is `value`.
static int inject_const(int64_t h, float value, int frames, int src_ch) {
    float *v = (float *)malloc((size_t)frames * (size_t)src_ch * sizeof(float));
    for (int i = 0; i < frames * src_ch; i++) {
        v[i] = value;
    }
    int rc = inject(h, v, frames, src_ch);
    free(v);
    return rc;
}

static float f32_at(const uint8_t *b, int i) {
    float f;
    memcpy(&f, b + (size_t)i * 4, 4);
    return f;
}

static int16_t i16_at(const uint8_t *b, int i) {
    int16_t v;
    memcpy(&v, b + (size_t)i * 2, 2);
    return v;
}

static void stats(int64_t h, int64_t *out) { CHECK_EQ(pion_audio_loopback_stats(h, out), 0); }

// ---------------------------------------------------------------------------------------------

static void test_args_and_handles(void) {
    // Output format and ring.
    CHECK_EQ(open_fed(44100, 2, 20, 400, 48000, 2), E_INVALID);
    CHECK_EQ(open_fed(48000, 0, 20, 400, 48000, 2), E_INVALID);
    CHECK_EQ(open_fed(48000, 3, 20, 400, 48000, 2), E_INVALID);
    CHECK_EQ(open_fed(48000, 2, 15, 400, 48000, 2), E_INVALID);
    CHECK_EQ(open_fed(48000, 2, 20, 19, 48000, 2), E_INVALID);
    CHECK_EQ(open_fed(48000, 2, 20, 5001, 48000, 2), E_INVALID);
    // Synthetic source.
    CHECK_EQ(open_fed(48000, 2, 20, 400, 7999, 2), E_INVALID);
    CHECK_EQ(open_fed(48000, 2, 20, 400, 384001, 2), E_INVALID);
    CHECK_EQ(open_fed(48000, 2, 20, 400, 48000, 0), E_INVALID);
    CHECK_EQ(open_fed(48000, 2, 20, 400, 48000, 65), E_INVALID);
    CHECK_EQ(pion_audio_loopback_open_synthetic(48000, 2, 20, 400, 48000, 2, 0, 0), E_INVALID);
    CHECK_EQ(pion_audio_loopback_open_synthetic(48000, 2, 20, 400, 48000, 2, 440, -1), E_INVALID);
    // The system open validates before touching any device.
    CHECK_EQ(pion_audio_loopback_open(44100, 2, 20, 400, 1), E_INVALID);
    CHECK_EQ(pion_audio_loopback_open(48000, 2, 20, 400, 2), E_INVALID);

    int64_t h = open_fed(48000, 2, 20, 400, 48000, 2);
    CHECK(h > 0);
    uint8_t buf[960 * 2 * 4];
    int64_t st[PION_AUDIO_LOOPBACK_STATS_LEN];
    CHECK_EQ(pion_audio_loopback_read_f32(h, NULL, 100, 0), E_INVALID);
    CHECK_EQ(pion_audio_loopback_read_f32(h, buf, -1, 0), E_INVALID);
    CHECK_EQ(pion_audio_loopback_read_f32(h, buf, sizeof buf - 1, 0), E_SMALL);
    CHECK_EQ(pion_audio_loopback_read_i16(h, buf, 960 * 2 * 2 - 1, 0), E_SMALL);
    CHECK_EQ(pion_audio_loopback_read_f32(h, buf, sizeof buf, -2), E_INVALID);
    CHECK_EQ(pion_audio_loopback_read_f32(h, buf, sizeof buf, PION_AUDIO_LOOPBACK_MAX_TIMEOUT_MS + 1), E_INVALID);
    CHECK_EQ(pion_audio_loopback_read_f32(h, buf, sizeof buf, 0), E_BLOCK);
    CHECK_EQ(pion_audio_loopback_read_i16(h, buf, sizeof buf, 0), E_BLOCK);
    CHECK_EQ(pion_audio_loopback_stats(h, NULL), E_INVALID);
    CHECK_EQ(pion_audio_loopback_synthetic_feed(h, 0), E_INVALID);
    CHECK_EQ(pion_audio_loopback_synthetic_feed(h, 48000 * 10 + 1), E_INVALID);
    CHECK_EQ(pion_audio_loopback_inject_f32(h, NULL, 0, 1), E_INVALID);
    CHECK_EQ(pion_audio_loopback_inject_f32(h, buf, 7, 1), E_INVALID); // 1 stereo frame = 8 bytes
    stats(h, st);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_SAMPLE_RATE], 48000);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_CHANNELS], 2);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_FRAME_SAMPLES], 960);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_SOURCE_RATE], 48000);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_EXCLUDES_SELF], 0);

    // Forged handles: non-positive, slot out of range, a generation never handed out.
    int64_t forged[] = {0, -1, INT64_MIN, (int64_t)300, h + ((int64_t)1 << 16), (h & 0xFFFF) | ((int64_t)1 << 62)};
    for (size_t i = 0; i < sizeof forged / sizeof forged[0]; i++) {
        CHECK_EQ(pion_audio_loopback_read_f32(forged[i], buf, sizeof buf, 0), E_BAD);
        CHECK_EQ(pion_audio_loopback_stats(forged[i], st), E_BAD);
        CHECK_EQ(pion_audio_loopback_synthetic_feed(forged[i], 10), E_BAD);
        CHECK_EQ(pion_audio_loopback_close(forged[i]), E_BAD);
    }
    // A threaded synthetic stream cannot be fed.
    int64_t t = pion_audio_loopback_open_synthetic(16000, 1, 10, 40, 16000, 1, 440, 100);
    CHECK(t > 0);
    CHECK_EQ(pion_audio_loopback_synthetic_feed(t, 10), E_INVALID);
    CHECK_EQ(pion_audio_loopback_inject_f32(t, buf, 4, 1), E_INVALID);
    CHECK_EQ(pion_audio_loopback_close(t), 0);

    // Close is idempotent; every later use is a bad handle, also after the slot is reused.
    CHECK_EQ(pion_audio_loopback_close(h), 0);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
    CHECK_EQ(pion_audio_loopback_read_f32(h, buf, sizeof buf, 0), E_BAD);
    CHECK_EQ(pion_audio_loopback_stats(h, st), E_BAD);
    CHECK_EQ(pion_audio_loopback_synthetic_feed(h, 10), E_BAD);
    int64_t h2 = open_fed(48000, 2, 20, 400, 48000, 2);
    CHECK(h2 > 0 && h2 != h);
    CHECK_EQ(pion_audio_loopback_read_f32(h, buf, sizeof buf, 0), E_BAD);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
    CHECK_EQ(pion_audio_loopback_read_f32(h2, buf, sizeof buf, 0), E_BLOCK); // h2 untouched
    CHECK_EQ(pion_audio_loopback_close(h2), 0);
}

static void test_passthrough(void) {
    int64_t h = open_fed(48000, 2, 20, 400, 48000, 2);
    float in[960 * 2];
    for (int i = 0; i < 960 * 2; i++) {
        in[i] = (float)(i - 960) / 2048.0f;
    }
    CHECK_EQ(inject(h, in, 960, 2), 960);
    uint8_t out[960 * 2 * 4];
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 960);
    int same = 1;
    for (int i = 0; i < 960 * 2; i++) {
        same &= f32_at(out, i) == in[i];
    }
    CHECK(same);
    CHECK_EQ(inject(h, in, 960, 2), 960);
    CHECK_EQ(pion_audio_loopback_read_i16(h, out, sizeof out, 0), 960);
    same = 1;
    for (int i = 0; i < 960 * 2; i++) {
        same &= i16_at(out, i) == (int16_t)((i - 960) * 16); // exact: x * 32768
    }
    CHECK(same);
    int64_t st[PION_AUDIO_LOOPBACK_STATS_LEN];
    stats(h, st);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_CAPTURED], 1920);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_READ], 1920);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_DROPPED], 0);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
}

static void test_i16_quantization(void) {
    int64_t h = open_fed(16000, 1, 10, 100, 16000, 1); // 160-sample blocks
    float in[160];
    int16_t want[160];
    memset(in, 0, sizeof in);
    memset(want, 0, sizeof want);
    float cases[][2] = {
        {0.5f, 16384},           {-0.5f, -16384},      {1.0f, 32767},          {-1.0f, -32768},
        {2.0f, 32767},           {-2.0f, -32768},      {1.0f / 65536.0f, 0},   {3.0f / 65536.0f, 2},
        {-1.0f / 65536.0f, 0},   {-3.0f / 65536.0f, -2}, {32766.5f / 32768.0f, 32766}, {32767.5f / 32768.0f, 32767},
        {-32767.5f / 32768.0f, -32768}, {1e-9f, 0}, {INFINITY, 32767}, {-INFINITY, -32768},
    };
    int n = (int)(sizeof cases / sizeof cases[0]);
    for (int i = 0; i < n; i++) {
        in[i] = cases[i][0];
        want[i] = (int16_t)cases[i][1];
    }
    in[n] = NAN;
    want[n] = 0;
    CHECK_EQ(inject(h, in, 160, 1), 160);
    uint8_t out[160 * 2];
    CHECK_EQ(pion_audio_loopback_read_i16(h, out, sizeof out, 0), 160);
    for (int i = 0; i <= n; i++) {
        if (i16_at(out, i) != want[i]) {
            fprintf(stderr, "i16 case %d: %g -> %d, want %d\n", i, (double)in[i], i16_at(out, i), want[i]);
        }
        CHECK_EQ(i16_at(out, i), want[i]);
    }
    CHECK_EQ(pion_audio_loopback_close(h), 0);
}

static void test_partial_and_overflow(void) {
    // Partial blocks are not readable.
    int64_t h = open_fed(48000, 1, 20, 100, 48000, 1); // 5 blocks of 960
    uint8_t out[960 * 4];
    CHECK_EQ(inject_const(h, 0.25f, 500, 1), 500);
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), E_BLOCK);
    CHECK_EQ(inject_const(h, 0.25f, 460, 1), 460);
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 960);
    CHECK(f32_at(out, 0) == 0.25f && f32_at(out, 959) == 0.25f);

    // Eight blocks into a five-block ring: the oldest three are overwritten.
    for (int k = 0; k < 8; k++) {
        CHECK_EQ(inject_const(h, (float)k, 960, 1), 960);
    }
    for (int k = 3; k < 8; k++) {
        CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 960);
        CHECK(f32_at(out, 0) == (float)k && f32_at(out, 959) == (float)k);
    }
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), E_BLOCK);
    int64_t st[PION_AUDIO_LOOPBACK_STATS_LEN];
    stats(h, st);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_CAPTURED], 9 * 960);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_READ], 6 * 960);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_DROPPED], 3 * 960);
    CHECK_EQ(pion_audio_loopback_close(h), 0);

    // Wrap-around over many laps of a 2-block ring, with occasional double blocks.
    h = open_fed(16000, 1, 20, 40, 16000, 1); // 2 blocks of 320
    uint8_t small[320 * 4];
    int ok = 1;
    float next = 0.0f;
    for (int k = 0; k < 600; k++) {
        int burst = k % 7 == 0 ? 2 : 1;
        for (int b = 0; b < burst; b++) {
            inject_const(h, next + (float)b, 320, 1);
        }
        for (int b = 0; b < burst; b++) {
            ok &= pion_audio_loopback_read_f32(h, small, sizeof small, 0) == 320;
            ok &= f32_at(small, 0) == next && f32_at(small, 319) == next;
            next += 1.0f;
        }
    }
    CHECK(ok);
    stats(h, st);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_DROPPED], 0);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_CAPTURED], st[PION_AUDIO_LOOPBACK_STAT_READ]);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
}

static void test_mixing(void) {
    uint8_t out[960 * 2 * 4];
    // Stereo -> mono: (L + R) * 0.5.
    int64_t h = open_fed(48000, 1, 20, 100, 48000, 2);
    float lr[960 * 2];
    for (int i = 0; i < 960; i++) {
        lr[2 * i] = 0.25f;
        lr[2 * i + 1] = (float)i / 1024.0f;
    }
    CHECK_EQ(inject(h, lr, 960, 2), 960);
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 960);
    int ok = 1;
    for (int i = 0; i < 960; i++) {
        ok &= f32_at(out, i) == (0.25f + (float)i / 1024.0f) * 0.5f;
    }
    CHECK(ok);
    CHECK_EQ(pion_audio_loopback_close(h), 0);

    // Mono -> stereo: duplicated.
    h = open_fed(48000, 2, 20, 100, 48000, 1);
    float mono[960];
    for (int i = 0; i < 960; i++) {
        mono[i] = (float)(i - 480) / 512.0f;
    }
    CHECK_EQ(inject(h, mono, 960, 1), 960);
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 960);
    ok = 1;
    for (int i = 0; i < 960; i++) {
        ok &= f32_at(out, 2 * i) == mono[i] && f32_at(out, 2 * i + 1) == mono[i];
    }
    CHECK(ok);
    CHECK_EQ(pion_audio_loopback_close(h), 0);

    // 6 channels -> mono (average) and -> stereo (first two).
    static float six[960 * 6];
    for (int i = 0; i < 960; i++) {
        for (int c = 0; c < 6; c++) {
            six[i * 6 + c] = (float)c * 0.1f;
        }
    }
    float avg = 0.0f;
    for (int c = 0; c < 6; c++) {
        avg += (float)c * 0.1f;
    }
    avg = avg * (1.0f / 6.0f);
    h = open_fed(48000, 1, 20, 100, 48000, 6);
    CHECK_EQ(inject(h, six, 960, 6), 960);
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 960);
    CHECK(f32_at(out, 0) == avg && f32_at(out, 959) == avg);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
    h = open_fed(48000, 2, 20, 100, 48000, 6);
    CHECK_EQ(inject(h, six, 960, 6), 960);
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 960);
    CHECK(f32_at(out, 0) == 0.0f && f32_at(out, 1) == 0.1f && f32_at(out, 1918) == 0.0f && f32_at(out, 1919) == 0.1f);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
}

static void test_resampling(void) {
    uint8_t out[960 * 4];
    // 24 kHz -> 48 kHz: x0, (x0 + x1) / 2, x1, (x1 + x2) / 2, ...
    int64_t h = open_fed(48000, 1, 20, 100, 24000, 1);
    float ramp[481];
    for (int i = 0; i < 481; i++) {
        ramp[i] = (float)i / 1024.0f;
    }
    CHECK_EQ(inject(h, ramp, 481, 1), 481); // 961 outputs: one block
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 960);
    int ok = 1;
    for (int k = 0; k < 480; k++) {
        ok &= f32_at(out, 2 * k) == ramp[k];
        ok &= f32_at(out, 2 * k + 1) == (ramp[k] + ramp[k + 1]) * 0.5f;
    }
    CHECK(ok);
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), E_BLOCK);
    int64_t st[PION_AUDIO_LOOPBACK_STATS_LEN];
    stats(h, st);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_SOURCE_RATE], 24000);
    CHECK_EQ(pion_audio_loopback_close(h), 0);

    // 48 kHz -> 16 kHz: every third input frame.
    h = open_fed(16000, 1, 20, 100, 48000, 1);
    static float in48[960];
    for (int i = 0; i < 960; i++) {
        in48[i] = (float)(i % 97) / 128.0f;
    }
    CHECK_EQ(inject(h, in48, 960, 1), 960); // 320 outputs
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 320);
    ok = 1;
    for (int k = 0; k < 320; k++) {
        ok &= f32_at(out, k) == in48[3 * k];
    }
    CHECK(ok);
    CHECK_EQ(pion_audio_loopback_close(h), 0);

    // 44.1 kHz -> 48 kHz: one second of input yields 47,999 frames, i.e. 49 whole blocks.
    h = open_fed(48000, 1, 20, 1000, 44100, 1);
    CHECK_EQ(inject_const(h, 0.125f, 44100, 1), 44100);
    int blocks = 0;
    while (pion_audio_loopback_read_f32(h, out, sizeof out, 0) == 960) {
        blocks++;
        CHECK(f32_at(out, 0) == 0.125f);
    }
    CHECK_EQ(blocks, 49);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
}

static void test_synthetic_tone(void) {
    int64_t h = pion_audio_loopback_open_synthetic(48000, 2, 20, 400, 48000, 2, 1000, 0);
    CHECK(h > 0);
    CHECK_EQ(pion_audio_loopback_synthetic_feed(h, 960), 960);
    uint8_t out[960 * 2 * 4];
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), 960);
    CHECK(f32_at(out, 0) == -0.5f); // left starts at the trough
    CHECK(f32_at(out, 1) == 0.0f);  // right is a quarter period behind
    int ok = 1;
    for (int i = 0; i < 960 * 2; i++) {
        float v = f32_at(out, i);
        ok &= v >= -0.5f && v <= 0.5f;
    }
    for (int i = 0; i + 48 < 960; i++) {
        ok &= fabsf(f32_at(out, 2 * (i + 48)) - f32_at(out, 2 * i)) < 1e-4f; // 1 kHz period
    }
    CHECK(ok);
    CHECK_EQ(pion_audio_loopback_close(h), 0);

    // A paced thread at 10x real time, 44.1 kHz stereo source, 48 kHz mono output.
    h = pion_audio_loopback_open_synthetic(48000, 1, 20, 400, 44100, 2, 440, 1000);
    CHECK(h > 0);
    for (int i = 0; i < 10; i++) {
        CHECK_EQ(pion_audio_loopback_read_i16(h, out, sizeof out, 1000), 960);
    }
    int64_t st[PION_AUDIO_LOOPBACK_STATS_LEN];
    stats(h, st);
    CHECK(st[PION_AUDIO_LOOPBACK_STAT_READ] == 9600);
    CHECK(st[PION_AUDIO_LOOPBACK_STAT_CAPTURED] >= 9600);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_SOURCE_RATE], 44100);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
}

typedef struct {
    int64_t h;
    int delay_ms;
    int rc;
} waker_t;

static void *late_inject(void *p) {
    waker_t *w = (waker_t *)p;
    sleep_ms(w->delay_ms);
    w->rc = inject_const(w->h, 0.5f, 160, 1);
    return NULL;
}

static void *blocked_reader(void *p) {
    waker_t *w = (waker_t *)p;
    uint8_t out[160 * 4];
    w->rc = pion_audio_loopback_read_f32(w->h, out, sizeof out, -1);
    return NULL;
}

static void test_timeouts_and_wakeups(void) {
    int64_t h = open_fed(16000, 1, 10, 100, 16000, 1);
    uint8_t out[160 * 4];
    int64_t t0 = now_ms();
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 40), E_BLOCK);
    int64_t waited = now_ms() - t0;
    CHECK(waited >= 35 && waited < 1000);

    // A blocked reader wakes as soon as a block is published.
    waker_t w = {h, 30, 0};
    pthread_t th;
    pthread_create(&th, NULL, late_inject, &w);
    t0 = now_ms();
    CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 5000), 160);
    CHECK(now_ms() - t0 < 2000);
    pthread_join(th, NULL);
    CHECK_EQ(w.rc, 160);

    // A reader blocked without a timeout is released by close.
    waker_t r = {h, 0, 0};
    pthread_create(&th, NULL, blocked_reader, &r);
    sleep_ms(20);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
    pthread_join(th, NULL);
    CHECK(r.rc == E_CLOSED || r.rc == E_BAD);
}

// A producer thread injects blocks whose samples all equal the block number into a 2-block
// ring as fast as it can, while the reader pauses a varying while between reads: the producer
// keeps overwriting the very block the reader is about to copy (or is copying). Every block the
// reader gets must be uniform (not torn) and newer than the last (not replayed), and every
// block is accounted for as read or dropped.
typedef struct {
    int64_t h;
    int blocks;
    int stop;
} tear_t;

static void *tear_producer(void *p) {
    tear_t *t = (tear_t *)p;
    float v[480];
    for (int k = 1; k <= t->blocks; k++) {
        for (int i = 0; i < 480; i++) {
            v[i] = (float)k;
        }
        if (inject(t->h, v, 480, 1) != 480) {
            break;
        }
    }
    __atomic_store_n(&t->stop, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void test_torn_blocks(void) {
    tear_t t = {open_fed(48000, 1, 10, 20, 48000, 1), 5000, 0};
    pthread_t th;
    pthread_create(&th, NULL, tear_producer, &t);
    uint8_t out[480 * 4];
    float last = 0.0f;
    int got = 0;
    int torn = 0;
    int replayed = 0;
    int other = 0;
    unsigned spin = 1;
    for (;;) {
        int rc = pion_audio_loopback_read_f32(t.h, out, sizeof out, 0);
        if (rc == 480) {
            float k = f32_at(out, 0);
            int uniform = 1;
            for (int i = 1; i < 480; i++) {
                uniform &= f32_at(out, i) == k;
            }
            torn += !uniform;
            replayed += !(k > last);
            last = k;
            got++;
            // Pause 0..~2 block times so the producer laps the reader now and then; every 16th
            // block, wait until the producer is 3 blocks ahead, so it laps the 2-block ring
            // whatever the relative speed of the two threads (sanitizers, loaded hosts).
            spin = spin * 1103515245u + 12345u;
            for (volatile unsigned j = 0; j < (spin >> 20) % 3000u; j++) {
            }
            if (got % 16 == 1) {
                int64_t s2[PION_AUDIO_LOOPBACK_STATS_LEN];
                while (!__atomic_load_n(&t.stop, __ATOMIC_ACQUIRE) &&
                       pion_audio_loopback_stats(t.h, s2) == 0 &&
                       s2[PION_AUDIO_LOOPBACK_STAT_CAPTURED] / 480 < (int64_t)k + 3) {
                }
            }
        } else {
            other += rc != E_BLOCK;
            if (__atomic_load_n(&t.stop, __ATOMIC_ACQUIRE) &&
                pion_audio_loopback_read_f32(t.h, out, sizeof out, 0) == E_BLOCK) {
                break;
            }
        }
    }
    pthread_join(th, NULL);
    if (torn != 0 || replayed != 0) {
        fprintf(stderr, "torn blocks: %d torn, %d replayed of %d\n", torn, replayed, got);
    }
    CHECK_EQ(torn, 0);
    CHECK_EQ(replayed, 0);
    CHECK_EQ(other, 0);
    CHECK(got > 0);
    int64_t st[PION_AUDIO_LOOPBACK_STATS_LEN];
    stats(t.h, st);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_CAPTURED], 5000 * 480);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_READ] + st[PION_AUDIO_LOOPBACK_STAT_DROPPED], 5000 * 480);
    CHECK(st[PION_AUDIO_LOOPBACK_STAT_DROPPED] > 0); // the producer did lap the reader
    CHECK_EQ(pion_audio_loopback_close(t.h), 0);
}

// 8 threads race reads (f32 / i16, with and without timeouts), stats, feeds and a second close
// against close on a fast paced stream (and a fed one), round after round.
#define RACE_THREADS 8
#define RACE_ROUNDS  24

typedef struct {
    int64_t h;
    int fed;
    int idx;
    int bad;
    int started;
} race_arg_t;

static int g_race_started;

static void *race_worker(void *p) {
    race_arg_t *a = (race_arg_t *)p;
    uint8_t out[960 * 2 * 4];
    int64_t st[PION_AUDIO_LOOPBACK_STATS_LEN];
    __atomic_fetch_add(&g_race_started, 1, __ATOMIC_ACQ_REL);
    for (int i = 0; i < 200; i++) {
        int rc;
        switch ((a->idx + i) % 5) {
        case 0:
            rc = pion_audio_loopback_read_f32(a->h, out, sizeof out, i % 3 == 0 ? 5 : 0);
            if (rc == 960) {
                for (int k = 0; k < 960 * 2; k += 97) {
                    float v = f32_at(out, k);
                    a->bad += !(v >= -0.5f && v <= 0.5f);
                }
            } else {
                a->bad += rc != E_BLOCK && rc != E_CLOSED && rc != E_BAD;
            }
            break;
        case 1:
            rc = pion_audio_loopback_read_i16(a->h, out, sizeof out, 2);
            if (rc == 960) {
                for (int k = 0; k < 960 * 2; k += 89) {
                    int16_t v = i16_at(out, k);
                    a->bad += v < -16384 || v > 16384;
                }
            } else {
                a->bad += rc != E_BLOCK && rc != E_CLOSED && rc != E_BAD;
            }
            break;
        case 2:
            rc = pion_audio_loopback_stats(a->h, st);
            if (rc == 0) {
                a->bad += st[PION_AUDIO_LOOPBACK_STAT_CHANNELS] != 2;
            } else {
                a->bad += rc != E_CLOSED && rc != E_BAD;
            }
            break;
        case 3:
            if (a->fed) {
                rc = pion_audio_loopback_synthetic_feed(a->h, 441);
                a->bad += rc != 441 && rc != E_CLOSED && rc != E_BAD;
            }
            break;
        default:
            if (a->idx == RACE_THREADS - 1 && i == 150) {
                a->bad += pion_audio_loopback_close(a->h) != 0;
            }
            break;
        }
    }
    return NULL;
}

static void test_races(void) {
    int bad = 0;
    for (int round = 0; round < RACE_ROUNDS; round++) {
        int fed = round % 2;
        int64_t h = fed ? open_fed(48000, 2, 20, 60, 44100, 2)
                        : pion_audio_loopback_open_synthetic(48000, 2, 20, 60, 44100, 2, 440, 5000);
        CHECK(h > 0);
        pthread_t th[RACE_THREADS];
        race_arg_t args[RACE_THREADS];
        __atomic_store_n(&g_race_started, 0, __ATOMIC_RELEASE);
        for (int t = 0; t < RACE_THREADS; t++) {
            args[t] = (race_arg_t){h, fed, t, 0, 0};
            pthread_create(&th[t], NULL, race_worker, &args[t]);
        }
        while (__atomic_load_n(&g_race_started, __ATOMIC_ACQUIRE) < RACE_THREADS) {
        }
        // Close at a different moment each round.
        sleep_ms(round % 4);
        CHECK_EQ(pion_audio_loopback_close(h), 0);
        for (int t = 0; t < RACE_THREADS; t++) {
            pthread_join(th[t], NULL);
            bad += args[t].bad;
        }
        CHECK_EQ(pion_audio_loopback_close(h), 0);
        uint8_t out[960 * 2 * 4];
        CHECK_EQ(pion_audio_loopback_read_f32(h, out, sizeof out, 0), E_BAD);
    }
    CHECK_EQ(bad, 0);
}

static void *churn_worker(void *p) {
    int *bad = (int *)p;
    for (int i = 0; i < 60; i++) {
        int64_t h = i % 10 == 0 ? pion_audio_loopback_open_synthetic(16000, 1, 10, 20, 16000, 1, 440, 10000)
                                : open_fed(16000, 1, 10, 20, 16000, 1);
        if (h <= 0) {
            (*bad)++;
            continue;
        }
        if (i % 3 == 0 && h > 0 && i % 10 != 0) {
            *bad += pion_audio_loopback_synthetic_feed(h, 160) != 160;
        }
        *bad += pion_audio_loopback_close(h) != 0;
    }
    return NULL;
}

static void test_churn_and_table(void) {
    pthread_t th[RACE_THREADS];
    int bad[RACE_THREADS] = {0};
    for (int t = 0; t < RACE_THREADS; t++) {
        pthread_create(&th[t], NULL, churn_worker, &bad[t]);
    }
    int total = 0;
    for (int t = 0; t < RACE_THREADS; t++) {
        pthread_join(th[t], NULL);
        total += bad[t];
    }
    CHECK_EQ(total, 0);

    // 256 streams fill the table.
    static int64_t hs[256];
    int opened = 0;
    for (int i = 0; i < 256; i++) {
        hs[i] = open_fed(16000, 1, 10, 20, 16000, 1);
        opened += hs[i] > 0;
    }
    CHECK_EQ(opened, 256);
    CHECK_EQ(open_fed(16000, 1, 10, 20, 16000, 1), E_FULL);
    for (int i = 0; i < 256; i++) {
        CHECK_EQ(pion_audio_loopback_close(hs[i]), 0);
    }
    int64_t h = open_fed(16000, 1, 10, 20, 16000, 1);
    CHECK(h > 0);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
}

static void test_error_maps(void) {
    CHECK_EQ(pion_audio_loopback_map_osstatus(0), 0);
    CHECK_EQ(pion_audio_loopback_map_osstatus(0x21686F67), PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED); // '!hog'
    CHECK_EQ(pion_audio_loopback_map_osstatus(0x21646576), PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE); // '!dev'
    CHECK_EQ(pion_audio_loopback_map_osstatus(0x77686F3F), PION_AUDIO_LOOPBACK_E_UNSUPPORTED); // 'who?'
    CHECK_EQ(pion_audio_loopback_map_osstatus(-108), PION_AUDIO_LOOPBACK_E_NOMEM);
    CHECK_EQ(pion_audio_loopback_map_osstatus(0x77686174), PION_AUDIO_LOOPBACK_E_INTERNAL); // 'what'
    CHECK_EQ(pion_audio_loopback_map_hresult(0), 0);
    CHECK_EQ(pion_audio_loopback_map_hresult(1), 0); // S_FALSE
    CHECK_EQ(pion_audio_loopback_map_hresult((int32_t)0x80070005u), PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED);
    CHECK_EQ(pion_audio_loopback_map_hresult((int32_t)0x88890004u), PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE);
    CHECK_EQ(pion_audio_loopback_map_hresult((int32_t)0x80070490u), PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE);
    CHECK_EQ(pion_audio_loopback_map_hresult((int32_t)0x88890008u), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);
    CHECK_EQ(pion_audio_loopback_map_hresult((int32_t)0x8007000Eu), PION_AUDIO_LOOPBACK_E_NOMEM);
    CHECK_EQ(pion_audio_loopback_map_hresult((int32_t)0x80004005u), PION_AUDIO_LOOPBACK_E_INTERNAL);
    CHECK_EQ(pion_audio_loopback_map_pa_error(0), 0);
    CHECK_EQ(pion_audio_loopback_map_pa_error(1), PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED);
    CHECK_EQ(pion_audio_loopback_map_pa_error(6), PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE);
    CHECK_EQ(pion_audio_loopback_map_pa_error(5), PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE);
    CHECK_EQ(pion_audio_loopback_map_pa_error(19), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);
    CHECK_EQ(pion_audio_loopback_map_pa_error(10), PION_AUDIO_LOOPBACK_E_INTERNAL);
}

static void test_backend_probe(void) {
    const char *b = pion_audio_loopback_backend();
    CHECK(b != NULL);
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
    CHECK(strcmp(b, "coreaudio-process-tap") == 0);
#endif
#elif defined(__linux__) && !defined(__ANDROID__)
    CHECK(strcmp(b, "pulse-monitor") == 0);
#endif
    int32_t p = pion_audio_loopback_probe();
    CHECK(p == 0 || p == PION_AUDIO_LOOPBACK_E_UNSUPPORTED);
    int32_t x = pion_audio_loopback_can_exclude_self();
    CHECK(x == 0 || x == 1);
}

// Opt-in: opens the real backend (may prompt for a permission on macOS).
static void system_probe(void) {
    const char *env = getenv("PION_AUDIO_LOOPBACK_SYSTEM_PROBE");
    if (env == NULL || strcmp(env, "1") != 0) {
        return;
    }
    int64_t t_open = now_ms();
    int64_t h = pion_audio_loopback_open(48000, 2, 20, 400, 1);
    printf("system probe: backend %s, probe %d, open -> %lld in %lld ms\n", pion_audio_loopback_backend(),
           (int)pion_audio_loopback_probe(), (long long)h, (long long)(now_ms() - t_open));
    if (h <= 0) {
        CHECK(h == PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED || h == PION_AUDIO_LOOPBACK_E_UNSUPPORTED ||
              h == PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE);
        return;
    }
    static uint8_t out[960 * 2 * 4];
    int got = 0;
    double peak = 0.0;
    for (int i = 0; i < 25; i++) {
        int rc = pion_audio_loopback_read_f32(h, out, sizeof out, 500);
        if (rc == 960) {
            got++;
            for (int k = 0; k < 1920; k++) {
                double v = fabs((double)f32_at(out, k));
                peak = v > peak ? v : peak;
            }
        } else {
            if (rc != E_BLOCK) {
                fprintf(stderr, "system probe: read %d -> %d\n", i, rc);
            }
            CHECK(rc == E_BLOCK);
        }
    }
    int64_t st[PION_AUDIO_LOOPBACK_STATS_LEN];
    stats(h, st);
    printf("system probe: %d blocks, peak %.4f, captured %lld, dropped %lld, source rate %lld, excludes self %lld\n",
           got, peak, (long long)st[0], (long long)st[2], (long long)st[7], (long long)st[6]);
    int64_t t_close = now_ms();
    CHECK_EQ(pion_audio_loopback_close(h), 0);
    printf("system probe: close in %lld ms\n", (long long)(now_ms() - t_close));
}

// ---- v0.2.0: source formats, self exclusion, cancel tokens, bounded Pulse open ----------------

#define E_CANCELLED PION_AUDIO_LOOPBACK_E_CANCELLED
#define E_TIMED_OUT PION_AUDIO_LOOPBACK_E_TIMED_OUT
#define E_SELF      PION_AUDIO_LOOPBACK_E_SELF_UNAVAILABLE
#define PCM_F32     PION_AUDIO_LOOPBACK_PCM_F32
#define PCM_I16     PION_AUDIO_LOOPBACK_PCM_I16
#define PCM_I32     PION_AUDIO_LOOPBACK_PCM_I32
#define PCM_NI      PION_AUDIO_LOOPBACK_PCM_NONINTERLEAVED

static int inject_bufs(int64_t h, int fmt, int nbuf, const void *const *data, const uint32_t *ch, const uint32_t *bytes) {
    return pion_audio_loopback_inject_buffers(h, fmt, nbuf, data, ch, bytes);
}

// Reads one 960-frame stereo f32 block and compares it with `want` (exact).
static int read_block_eq(int64_t h, const float *want, int samples) {
    static uint8_t out[960 * 2 * 4];
    if (pion_audio_loopback_read_f32(h, out, sizeof out, 0) != samples / 2) {
        return 0;
    }
    for (int i = 0; i < samples; i++) {
        if (f32_at(out, i) != want[i]) {
            fprintf(stderr, "sample %d: %.9g != %.9g\n", i, (double)f32_at(out, i), (double)want[i]);
            return 0;
        }
    }
    return 1;
}

static void test_source_formats(void) {
    enum { N = 960 };
    static int16_t i16[N * 2], i16l[N], i16r[N];
    static int32_t i32[N * 2], i32l[N], i32r[N];
    static float f32l[N], f32r[N], want16[N * 2], want32[N * 2], wantf[N * 2];
    for (int i = 0; i < N; i++) {
        int16_t l = (int16_t)((i - 480) * 64), r = (int16_t)(32767 - i * 3);
        int32_t L = (int32_t)(i - 480) * (1 << 20), R = (int32_t)(-i) * (1 << 21);
        i16[2 * i] = i16l[i] = l;
        i16[2 * i + 1] = i16r[i] = r;
        i32[2 * i] = i32l[i] = L;
        i32[2 * i + 1] = i32r[i] = R;
        want16[2 * i] = (float)l / 32768.0f;
        want16[2 * i + 1] = (float)r / 32768.0f;
        want32[2 * i] = (float)L / 2147483648.0f;
        want32[2 * i + 1] = (float)R / 2147483648.0f;
        f32l[i] = wantf[2 * i] = (float)(i - 480) / 1024.0f;
        f32r[i] = wantf[2 * i + 1] = (float)i / -2048.0f;
    }
    int16_t edge[4] = {-32768, 32767, 0, -1};
    int32_t edge32[4] = {INT32_MIN, INT32_MAX, 0, -1};
    int64_t h = open_fed(48000, 2, 20, 400, 48000, 2);

    // Interleaved int16 and int32: one buffer of both channels.
    const void *d1[1] = {i16};
    uint32_t c2[1] = {2};
    uint32_t b1[1] = {sizeof i16};
    CHECK_EQ(inject_bufs(h, PCM_I16, 1, d1, c2, b1), N);
    CHECK(read_block_eq(h, want16, N * 2));
    d1[0] = i32;
    b1[0] = sizeof i32;
    CHECK_EQ(inject_bufs(h, PCM_I32, 1, d1, c2, b1), N);
    CHECK(read_block_eq(h, want32, N * 2));
    // Non-interleaved float32, int16, int32: one buffer per channel.
    const void *d2[2] = {f32l, f32r};
    uint32_t c11[2] = {1, 1};
    uint32_t b2[2] = {sizeof f32l, sizeof f32r};
    CHECK_EQ(inject_bufs(h, PCM_F32, 2, d2, c11, b2), N);
    CHECK(read_block_eq(h, wantf, N * 2));
    d2[0] = i16l;
    d2[1] = i16r;
    b2[0] = b2[1] = sizeof i16l;
    CHECK_EQ(inject_bufs(h, PCM_I16, 2, d2, c11, b2), N);
    CHECK(read_block_eq(h, want16, N * 2));
    d2[0] = i32l;
    d2[1] = i32r;
    b2[0] = b2[1] = sizeof i32l;
    CHECK_EQ(inject_bufs(h, PCM_I32, 2, d2, c11, b2), N);
    CHECK(read_block_eq(h, want32, N * 2));
    // Full-scale edges: -32768 / INT32_MIN map to exactly -1.0, the maxima just under 1.0.
    {
        static int16_t e16[N * 2];
        static int32_t e32[N * 2];
        static float we16[N * 2], we32[N * 2];
        for (int i = 0; i < N * 2; i++) {
            e16[i] = edge[i % 4];
            e32[i] = edge32[i % 4];
            we16[i] = (float)edge[i % 4] / 32768.0f;
            we32[i] = (float)edge32[i % 4] * (1.0f / 2147483648.0f);
        }
        CHECK(we16[0] == -1.0f && we32[0] == -1.0f && we16[1] < 1.0f && we32[1] <= 1.0f);
        d1[0] = e16;
        b1[0] = sizeof e16;
        CHECK_EQ(inject_bufs(h, PCM_I16, 1, d1, c2, b1), N);
        CHECK(read_block_eq(h, we16, N * 2));
        d1[0] = e32;
        b1[0] = sizeof e32;
        CHECK_EQ(inject_bufs(h, PCM_I32, 1, d1, c2, b1), N);
        CHECK(read_block_eq(h, we32, N * 2));
    }
    // Unequal buffers: the fewest frames win (non-interleaved, right channel 10 frames short)
    // only when the byte counts are whole frames; a ragged count is refused.
    d2[0] = f32l;
    d2[1] = f32r;
    b2[0] = sizeof f32l;
    b2[1] = sizeof f32r - 3;
    CHECK_EQ(inject_bufs(h, PCM_F32, 2, d2, c11, b2), E_INVALID);
    // Channel totals must match the source; formats and counts are checked.
    uint32_t c1[1] = {1};
    CHECK_EQ(inject_bufs(h, PCM_F32, 1, d2, c1, b2), E_INVALID);
    CHECK_EQ(inject_bufs(h, 4, 2, d2, c11, b2), E_INVALID);
    CHECK_EQ(inject_bufs(h, PCM_F32, 0, d2, c11, b2), E_INVALID);
    CHECK_EQ(inject_bufs(h, PCM_F32, 2, NULL, c11, b2), E_INVALID);
    const void *dn[2] = {f32l, NULL};
    b2[1] = sizeof f32r;
    CHECK_EQ(inject_bufs(h, PCM_F32, 2, dn, c11, b2), E_INVALID);
    int64_t st[PION_AUDIO_LOOPBACK_STATS_LEN];
    stats(h, st);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_CAPTURED], 7 * N);
    CHECK_EQ(st[PION_AUDIO_LOOPBACK_STAT_DROPPED], 0);
    CHECK_EQ(pion_audio_loopback_close(h), 0);
    CHECK_EQ(inject_bufs(h, PCM_F32, 2, d2, c11, b2), E_BAD);

    // Six non-interleaved int32 channels mixed to mono equal the same samples fed as f32.
    {
        static int32_t planes[6][N];
        static float inter[N * 6];
        const void *dp[6];
        uint32_t cp[6], bp[6];
        for (int c = 0; c < 6; c++) {
            for (int i = 0; i < N; i++) {
                planes[c][i] = (int32_t)((c + 1) * (i - 480)) * (1 << 18);
                inter[i * 6 + c] = (float)planes[c][i] * (1.0f / 2147483648.0f);
            }
            dp[c] = planes[c];
            cp[c] = 1;
            bp[c] = sizeof planes[c];
        }
        int64_t a = open_fed(48000, 1, 20, 100, 48000, 6);
        int64_t b = open_fed(48000, 1, 20, 100, 48000, 6);
        CHECK_EQ(inject_bufs(a, PCM_I32, 6, dp, cp, bp), N);
        CHECK_EQ(inject(b, inter, N, 6), N);
        static uint8_t oa[N * 4], ob[N * 4];
        CHECK_EQ(pion_audio_loopback_read_f32(a, oa, sizeof oa, 0), N);
        CHECK_EQ(pion_audio_loopback_read_f32(b, ob, sizeof ob, 0), N);
        CHECK(memcmp(oa, ob, sizeof oa) == 0);
        CHECK_EQ(pion_audio_loopback_close(a), 0);
        CHECK_EQ(pion_audio_loopback_close(b), 0);
    }
    // Only fed synthetic streams take buffers.
    int64_t paced = pion_audio_loopback_open_synthetic(48000, 2, 20, 400, 48000, 2, 440, 100);
    CHECK(paced > 0);
    d2[0] = f32l;
    d2[1] = f32r;
    b2[0] = b2[1] = sizeof f32l;
    CHECK_EQ(inject_bufs(paced, PCM_F32, 2, d2, c11, b2), E_INVALID);
    CHECK_EQ(pion_audio_loopback_close(paced), 0);

    // Stream descriptions (AudioStreamBasicDescription flags: float 1, big-endian 2, signed 4,
    // packed 8, non-interleaved 0x20).
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x9, 32, 8, 2), PCM_F32);
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x29, 32, 4, 2), PCM_F32 | PCM_NI);
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0xC, 16, 4, 2), PCM_I16);
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x2C, 16, 2, 2), PCM_I16 | PCM_NI);
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0xC, 32, 8, 2), PCM_I32);
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x2C, 32, 4, 6), PCM_I32 | PCM_NI);
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x9, 32, 4, 1), PCM_F32);
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0xB, 32, 8, 2), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);  // big-endian
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x9, 64, 16, 2), PION_AUDIO_LOOPBACK_E_UNSUPPORTED); // float64
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0xC, 24, 6, 2), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);  // 24-bit
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0xC, 24, 8, 2), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);  // 24 in 32
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x8, 16, 4, 2), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);  // unsigned
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0xC, 8, 2, 2), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);   // 8-bit
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x9, 32, 4, 2), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);  // frame too short
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x29, 32, 8, 2), PION_AUDIO_LOOPBACK_E_UNSUPPORTED); // NI frame of 2
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x9, 32, 0, 0), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);
    CHECK_EQ(pion_audio_loopback_classify_lpcm(0x29, 32, 4, 65), PION_AUDIO_LOOPBACK_E_UNSUPPORTED);
}

static void test_self_exclusion_never_falls_back(void) {
    // A missing process object (kAudioObjectUnknown) or a failed lookup refuses the capture;
    // there is no path that quietly opens a tap including this process.
    CHECK_EQ(pion_audio_loopback_map_self_process(0, 0), E_SELF);
    CHECK_EQ(pion_audio_loopback_map_self_process(0x77686F3F /* 'who?' */, 0), E_SELF);
    CHECK_EQ(pion_audio_loopback_map_self_process(0x77686F3F, 42), E_SELF);
    CHECK_EQ(pion_audio_loopback_map_self_process(-1, 42), E_SELF);
    CHECK_EQ(pion_audio_loopback_map_self_process(0, 42), 0);
    CHECK(E_SELF != PION_AUDIO_LOOPBACK_E_UNSUPPORTED && E_SELF != PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED);
}

static void *cancel_spinner(void *arg) {
    int64_t tok = *(int64_t *)arg;
    for (int i = 0; i < 2000; i++) {
        (void)pion_audio_loopback_cancel(tok);
        (void)pion_audio_loopback_cancel_state(tok);
    }
    return NULL;
}

static void test_cancel_tokens(void) {
    int64_t t = pion_audio_loopback_cancel_new();
    CHECK(t > 0);
    CHECK_EQ(pion_audio_loopback_cancel_state(t), 0);
    CHECK_EQ(pion_audio_loopback_cancel(t), 0);
    CHECK_EQ(pion_audio_loopback_cancel_state(t), 1);
    CHECK_EQ(pion_audio_loopback_cancel(t), 0); // idempotent
    // A cancelled token stops an open before any backend is touched (every platform).
    CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 1, 500, t), E_CANCELLED);
    CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 1, -1, t), E_CANCELLED);
    CHECK_EQ(pion_audio_loopback_cancel_free(t), 0);
    CHECK_EQ(pion_audio_loopback_cancel_state(t), E_BAD);
    CHECK_EQ(pion_audio_loopback_cancel(t), E_BAD);
    CHECK_EQ(pion_audio_loopback_cancel_free(t), E_BAD);
    CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 1, 500, t), E_BAD);
    // Forged and out-of-range tokens.
    CHECK_EQ(pion_audio_loopback_cancel(0), E_BAD);
    CHECK_EQ(pion_audio_loopback_cancel(-5), E_BAD);
    CHECK_EQ(pion_audio_loopback_cancel_state(0x10000 | 300), E_BAD);
    CHECK_EQ(pion_audio_loopback_cancel_state(((int64_t)99 << 16) | 1), E_BAD);
    CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 1, 500, -3), E_INVALID);
    // Argument checks come first.
    CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 1, 0, 0), E_INVALID);
    CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 1, -2, 0), E_INVALID);
    CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 1, PION_AUDIO_LOOPBACK_MAX_TIMEOUT_MS + 1, 0), E_INVALID);
    CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 2, 500, 0), E_INVALID);
    // The table: MAX_CANCEL tokens, then TABLE_FULL; freed slots come back with a new generation.
    static int64_t all[PION_AUDIO_LOOPBACK_MAX_CANCEL];
    int n = 0;
    for (; n < PION_AUDIO_LOOPBACK_MAX_CANCEL; n++) {
        all[n] = pion_audio_loopback_cancel_new();
        if (all[n] <= 0) {
            break;
        }
    }
    CHECK_EQ(n, PION_AUDIO_LOOPBACK_MAX_CANCEL);
    CHECK_EQ(pion_audio_loopback_cancel_new(), E_FULL);
    for (int i = 0; i < n; i++) {
        CHECK_EQ(pion_audio_loopback_cancel_free(all[i]), 0);
    }
    int64_t again = pion_audio_loopback_cancel_new();
    CHECK(again > 0);
    for (int i = 0; i < n; i++) {
        CHECK(all[i] != again);
    }
    // Concurrent cancel / state on one token (TSan).
    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(pthread_create(&th[i], NULL, cancel_spinner, &again), 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    CHECK_EQ(pion_audio_loopback_cancel_state(again), 1);
    CHECK_EQ(pion_audio_loopback_cancel_free(again), 0);
}

#if defined(__linux__) && !defined(__ANDROID__)
#include <dirent.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int count_dir(const char *path) {
    DIR *d = opendir(path);
    if (d == NULL) {
        return -1;
    }
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        n += e->d_name[0] != '.';
    }
    closedir(d);
    return n; // /proc/self/fd also lists opendir's own descriptor: the same on both sides
}

typedef struct pending_open {
    int64_t token;
    int32_t timeout_ms;
    int64_t rc;
    int64_t returned_ms;
} pending_open_t;

static void *open_pending(void *arg) {
    pending_open_t *p = (pending_open_t *)arg;
    p->rc = pion_audio_loopback_open_ex(48000, 2, 20, 400, 0, p->timeout_ms, p->token);
    __atomic_store_n(&p->returned_ms, now_ms(), __ATOMIC_SEQ_CST);
    return NULL;
}

// A PulseAudio "server" that accepts the connection into its backlog and never answers: the
// client stays in the authorization handshake. `open` must give up at its deadline or on cancel,
// and leave no thread or descriptor behind.
static void test_pulse_open_bounded(void) {
#if defined(__SANITIZE_THREAD__)
    // libpulse is not instrumented: TSan reports its internal mutex set-up as races. The O2 and
    // ASan+UBSan builds run this test.
    printf("pulse bounded open: skipped under TSan (uninstrumented libpulse)\n");
    return;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
    printf("pulse bounded open: skipped under TSan (uninstrumented libpulse)\n");
    return;
#endif
#endif
    if (pion_audio_loopback_probe() != 0) {
        printf("pulse bounded open: skipped (libpulse.so.0 not loadable)\n");
        return;
    }
    char dir[] = "/tmp/pion_al_pulse_XXXXXX";
    if (mkdtemp(dir) == NULL) {
        CHECK(0);
        return;
    }
    char sock_path[128];
    snprintf(sock_path, sizeof sock_path, "%s/native", dir);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);
    CHECK(srv >= 0 && bind(srv, (struct sockaddr *)&addr, sizeof addr) == 0 && listen(srv, 16) == 0);
    char server[160];
    snprintf(server, sizeof server, "unix:%s", sock_path);
    const char *old = getenv("PULSE_SERVER");
    char *saved = old != NULL ? strdup(old) : NULL;
    setenv("PULSE_SERVER", server, 1);

    // Warm-up: the first attempt loads the library and its one-time state.
    CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 0, 50, 0), E_TIMED_OUT);
    int fds0 = count_dir("/proc/self/fd");
    int threads0 = count_dir("/proc/self/task");

    for (int round = 0; round < 3; round++) {
        int64_t t0 = now_ms();
        CHECK_EQ(pion_audio_loopback_open_ex(48000, 2, 20, 400, 0, 200, 0), E_TIMED_OUT);
        int64_t took = now_ms() - t0;
        CHECK(took >= 200 && took < 5000);
    }
    // The plain `open` is bounded by the default 500 ms.
    int64_t t0 = now_ms();
    CHECK_EQ(pion_audio_loopback_open(48000, 2, 20, 400, 0), E_TIMED_OUT);
    int64_t took = now_ms() - t0;
    CHECK(took >= PION_AUDIO_LOOPBACK_OPEN_TIMEOUT_MS && took < 5000);

    // Cancel an open that has no deadline, from another thread.
    pending_open_t p;
    memset(&p, 0, sizeof p);
    p.token = pion_audio_loopback_cancel_new();
    p.timeout_ms = -1;
    CHECK(p.token > 0);
    pthread_t th;
    CHECK_EQ(pthread_create(&th, NULL, open_pending, &p), 0);
    sleep_ms(30);
    int64_t cancelled_at = now_ms();
    CHECK_EQ(pion_audio_loopback_cancel(p.token), 0);
    pthread_join(th, NULL);
    CHECK_EQ(p.rc, E_CANCELLED);
    CHECK(p.returned_ms - cancelled_at < 2000);
    CHECK_EQ(pion_audio_loopback_cancel_free(p.token), 0);

    // Zero leaks: every mainloop thread joined, every socket / pipe / memfd closed.
    // Never more than before. A joined thread's /proc entry can outlive pthread_join by a
    // moment (the kernel clears the join futex before the task is reaped), so a leak is a
    // count that stays above the baseline for a whole second, not one sample.
    int fds1 = count_dir("/proc/self/fd");
    int threads1 = count_dir("/proc/self/task");
    for (int i = 0; i < 100 && (fds1 > fds0 || threads1 > threads0); i++) {
        sleep_ms(10);
        fds1 = count_dir("/proc/self/fd");
        threads1 = count_dir("/proc/self/task");
    }
    CHECK(fds1 >= 0 && fds1 <= fds0);
    CHECK(threads1 >= 0 && threads1 <= threads0);

    if (saved != NULL) {
        setenv("PULSE_SERVER", saved, 1);
        free(saved);
    } else {
        unsetenv("PULSE_SERVER");
    }
    close(srv);
    unlink(sock_path);
    rmdir(dir);
}
#endif

int main(void) {
    test_args_and_handles();
    test_passthrough();
    test_i16_quantization();
    test_partial_and_overflow();
    test_mixing();
    test_resampling();
    test_synthetic_tone();
    test_timeouts_and_wakeups();
    test_torn_blocks();
    test_races();
    test_churn_and_table();
    test_error_maps();
    test_backend_probe();
    test_source_formats();
    test_self_exclusion_never_falls_back();
    test_cancel_tokens();
#if defined(__linux__) && !defined(__ANDROID__)
    test_pulse_open_bounded();
#endif
    system_probe();
    if (g_failures != 0) {
        printf("audio_loopback C test: %d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("audio_loopback C test: %d checks ok\n", g_checks);
    return 0;
}
