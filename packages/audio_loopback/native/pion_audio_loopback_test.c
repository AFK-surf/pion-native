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
    system_probe();
    if (g_failures != 0) {
        printf("audio_loopback C test: %d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("audio_loopback C test: %d checks ok\n", g_checks);
    return 0;
}
