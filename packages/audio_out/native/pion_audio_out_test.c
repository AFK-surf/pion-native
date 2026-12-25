#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_audio_out.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
typedef HANDLE th_t;
static void sleep_ms(uint32_t ms) { Sleep(ms); }
#else
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
typedef pthread_t th_t;
static void sleep_ms(uint32_t ms) {
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    nanosleep(&ts, NULL);
}
#endif

static int g_fails = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            g_fails++;                                                           \
            return;                                                              \
        }                                                                        \
    } while (0)
#define EQ(a, b)                                                                                       \
    do {                                                                                               \
        int64_t _a = (int64_t)(a), _b = (int64_t)(b);                                                  \
        if (_a != _b) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a,              \
                    (long long)_a, (long long)_b);                                                     \
            g_fails++;                                                                                 \
            return;                                                                                    \
        }                                                                                              \
    } while (0)

static void test_validation(void) {
    CHECK(pion_audio_out_backend() != NULL && strlen(pion_audio_out_backend()) > 0);
    CHECK(pion_audio_out_mono_us() >= 0);

    EQ(pion_audio_out_open(4000, 2, 40, 1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_open(384000, 2, 40, 1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_open(48000, 0, 40, 1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_open(48000, 9, 40, 1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_open(48000, 2, 5, 1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_open(48000, 2, 3000, 1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_open(48000, 2, 40, 3), PION_AUDIO_OUT_E_INVALID_ARG);

    EQ(pion_audio_out_close(0), PION_AUDIO_OUT_E_BAD_HANDLE);
    EQ(pion_audio_out_close(-1), PION_AUDIO_OUT_E_BAD_HANDLE);
    EQ(pion_audio_out_close(0x123456789LL), PION_AUDIO_OUT_E_BAD_HANDLE);

    int64_t h = pion_audio_out_open(48000, 2, 40, 1);
    CHECK(h > 0);
    EQ(pion_audio_out_write_f32(h, NULL, 10, 0), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_write_f32(h, NULL, -1, 0), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_write_f32(h, NULL, 0, -1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_pause(h, 2), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_set_volume(h, -0.1f), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_set_volume(h, 2.1f), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_set_volume(h, NAN), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_write_i16(h, NULL, 10, 0), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_drain(h, -1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_drain(h, 0), 1); // nothing written, nothing to wait for
    EQ(pion_audio_out_fake_sleep(h, -1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_clock(h, NULL), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_fake_advance(h, 0, NULL, 0), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_fake_set_latency(h, -1), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_fake_set_no_device(h, 2), PION_AUDIO_OUT_E_INVALID_ARG);
    EQ(pion_audio_out_close(h), 0);
    EQ(pion_audio_out_close(h), PION_AUDIO_OUT_E_BAD_HANDLE);
    EQ(pion_audio_out_pause(h, 1), PION_AUDIO_OUT_E_BAD_HANDLE);
}

static int64_t clk[PION_AUDIO_OUT_CLOCK_LEN];
#define POS clk[PION_AUDIO_OUT_CLK_POSITION_FRAMES]
#define START clk[PION_AUDIO_OUT_CLK_START_FRAMES]
#define LIMIT clk[PION_AUDIO_OUT_CLK_LIMIT_FRAMES]
#define ADVANCING clk[PION_AUDIO_OUT_CLK_ADVANCING]
#define BUFFERED clk[PION_AUDIO_OUT_CLK_BUFFERED_FRAMES]
#define UNDERRUNS clk[PION_AUDIO_OUT_CLK_UNDERRUNS]
#define WRITTEN clk[PION_AUDIO_OUT_CLK_WRITTEN_FRAMES]
#define CLOCK(h) EQ(pion_audio_out_clock(h, clk), 0)
#define PLAY(h, n) EQ(pion_audio_out_fake_advance(h, n, NULL, 0), n)

static float zeros[9600 * 2];

// The fake device holds 600 frames at all times.
static void test_clock_latency_and_end(void) {
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_FAKE);
    CHECK(h > 0);
    CLOCK(h);
    EQ(POS, 0);
    EQ(ADVANCING, 0);
    EQ(pion_audio_out_fake_set_latency(h, 12500), 0);
    EQ(pion_audio_out_write_f32(h, zeros, 1000, 0), 1000);
    PLAY(h, 400);
    CLOCK(h);
    EQ(POS, 0); // taken, but nothing of it heard
    EQ(ADVANCING, 0);
    EQ(BUFFERED, 600);
    EQ(clk[PION_AUDIO_OUT_CLK_LATENCY_US], 12500);
    PLAY(h, 400);
    CLOCK(h);
    EQ(POS, 200);
    EQ(ADVANCING, 1);
    EQ(START, 0);
    EQ(LIMIT, 1000);
    PLAY(h, 200);
    CLOCK(h);
    EQ(POS, 400);
    EQ(BUFFERED, 0);
    EQ(pion_audio_out_drain(h, 0), 0);
    PLAY(h, 599); // the device's silence pushes the rest out
    CLOCK(h);
    EQ(POS, 999);
    EQ(LIMIT, 1000);
    EQ(pion_audio_out_drain(h, 0), 0);
    PLAY(h, 1);
    CLOCK(h);
    EQ(POS, 1000);
    EQ(WRITTEN, 1000);
    EQ(ADVANCING, 0);
    EQ(pion_audio_out_drain(h, 0), 1);
    PLAY(h, 4800);
    CLOCK(h);
    EQ(POS, 1000);
    EQ(UNDERRUNS, 1); // one end, however long it lasts
    EQ(pion_audio_out_close(h), 0);
}

static void test_clock_pause_and_gap(void) {
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_FAKE);
    CHECK(h > 0);
    EQ(pion_audio_out_fake_set_latency(h, 10000), 0); // 480 frames
    EQ(pion_audio_out_write_f32(h, zeros, 2000, 0), 2000);
    PLAY(h, 960);
    EQ(pion_audio_out_pause(h, 1), 0);
    CLOCK(h);
    EQ(POS, 480);
    EQ(ADVANCING, 1); // what the device has is still heard
    EQ(LIMIT, 960);
    EQ(clk[PION_AUDIO_OUT_CLK_PAUSED], 1);
    PLAY(h, 480);
    CLOCK(h);
    EQ(POS, 960);
    EQ(ADVANCING, 0);
    PLAY(h, 9600);
    CLOCK(h);
    EQ(POS, 960);
    EQ(LIMIT, 960);
    EQ(BUFFERED, 1040);
    EQ(UNDERRUNS, 0);
    EQ(pion_audio_out_drain(h, 30), 0);
    EQ(pion_audio_out_pause(h, 0), 0);
    PLAY(h, 480);
    CLOCK(h);
    EQ(POS, 960); // behind the silence
    PLAY(h, 240);
    CLOCK(h);
    EQ(POS, 1200);
    EQ(START, 960);
    EQ(LIMIT, 2000);
    PLAY(h, 480); // 160 more than there are
    CLOCK(h);
    EQ(UNDERRUNS, 1);
    EQ(pion_audio_out_write_f32(h, zeros, 1000, 0), 1000);
    PLAY(h, 400);
    CLOCK(h);
    EQ(POS, 2000);
    EQ(ADVANCING, 0); // in the gap
    PLAY(h, 180);
    CLOCK(h);
    EQ(POS, 2100);
    EQ(START, 2000);

    // Far more gaps than the device can hold.
    for (int i = 0; i < 3000; i++) {
        EQ(pion_audio_out_write_f32(h, zeros, 10, 0), 10);
        PLAY(h, 960);
    }
    PLAY(h, 480);
    CLOCK(h);
    EQ(POS, 33000);
    EQ(WRITTEN, 33000);
    EQ(pion_audio_out_close(h), 0);
}

static void test_clock_flush(void) {
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_FAKE);
    CHECK(h > 0);
    EQ(pion_audio_out_fake_set_latency(h, 10000), 0);
    EQ(pion_audio_out_write_f32(h, zeros, 5000, 0), 5000);
    PLAY(h, 960);
    EQ(pion_audio_out_flush(h), 0);
    CLOCK(h);
    EQ(POS, 480);
    EQ(BUFFERED, 0);
    EQ(WRITTEN, 5000); // the base of what comes next
    EQ(LIMIT, 960);
    EQ(pion_audio_out_write_f32(h, zeros, 1000, 0), 1000);
    PLAY(h, 240);
    CLOCK(h);
    EQ(POS, 720); // the old sound is still heard
    EQ(LIMIT, 960);
    PLAY(h, 241);
    CLOCK(h);
    EQ(POS, 5001);
    EQ(START, 5000);
    EQ(LIMIT, 6000);
    EQ(UNDERRUNS, 0);
    // To the end: `flush` with nothing behind it finishes too.
    EQ(pion_audio_out_flush(h), 0);
    PLAY(h, 960);
    CLOCK(h);
    EQ(POS, 6000);
    EQ(pion_audio_out_drain(h, 0), 1);
    // Seeking to and fro while the device asks for nothing.
    for (int i = 0; i < 200; i++) {
        EQ(pion_audio_out_flush(h), 0);
        EQ(pion_audio_out_write_f32(h, zeros, 4096, 0), 4096);
    }
    EQ(pion_audio_out_close(h), 0);
}

// Once the sound behind a flush was heard, a device that is a little later leads to nothing from before it.
static void test_clock_flush_jitter(void) {
    for (int64_t lost = 0; lost <= 40; lost += 40) {
        int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_FAKE);
        CHECK(h > 0);
        EQ(pion_audio_out_fake_set_latency(h, 10000), 0);
        EQ(pion_audio_out_write_f32(h, zeros, (int32_t)(960 + lost), 0), 960 + lost);
        PLAY(h, 960);
        EQ(pion_audio_out_flush(h), 0);
        EQ(pion_audio_out_write_f32(h, zeros, 1000, 0), 1000);
        PLAY(h, 500);
        CLOCK(h);
        int64_t pos = POS;
        EQ(pos, 960 + lost + 20);
        EQ(START, 960 + lost);
        EQ(ADVANCING, 1);
        EQ(pion_audio_out_fake_set_latency(h, 11000), 0);
        PLAY(h, 1);
        CLOCK(h);
        EQ(POS, pos);
        EQ(START, pos);
        EQ(ADVANCING, 0);
        EQ(LIMIT, pos);
        PLAY(h, 100);
        CLOCK(h);
        EQ(START, 960 + lost);
        EQ(ADVANCING, 1);
        EQ(pion_audio_out_close(h), 0);
    }
}

// The position stands still: then nothing says that it moves, or where the sound before began.
static void test_clock_stands(void) {
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_FAKE);
    CHECK(h > 0);
    EQ(pion_audio_out_fake_set_latency(h, 10000), 0);
    EQ(pion_audio_out_write_f32(h, zeros, 9600, 0), 9600);
    PLAY(h, 2400);
    CLOCK(h);
    EQ(POS, 1920);
    EQ(ADVANCING, 1);
    EQ(pion_audio_out_fake_set_latency(h, 30000), 0); // 20 ms later, still within the same sound
    PLAY(h, 1);
    CLOCK(h);
    EQ(POS, 1920);
    EQ(ADVANCING, 0);
    EQ(START, 1920);
    EQ(LIMIT, 1920);
    // A seek with nothing behind it yet is no underrun.
    EQ(pion_audio_out_flush(h), 0);
    PLAY(h, 4800);
    CLOCK(h);
    EQ(UNDERRUNS, 0);
    EQ(POS, 9600);
    EQ(ADVANCING, 0);
    EQ(START, 9600);
    EQ(pion_audio_out_close(h), 0);
}

static void test_clock_never_back(void) {
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_FAKE);
    CHECK(h > 0);
    EQ(pion_audio_out_fake_set_latency(h, 10000), 0);
    EQ(pion_audio_out_write_f32(h, zeros, 9600, 0), 9600);
    PLAY(h, 1480);
    CLOCK(h);
    EQ(POS, 1000);
    EQ(pion_audio_out_fake_set_latency(h, 50000), 0); // a headset: 2400 frames
    PLAY(h, 480);
    CLOCK(h);
    EQ(POS, 1000);
    EQ(ADVANCING, 0);
    EQ(LIMIT, 1000);
    PLAY(h, 1440);
    CLOCK(h);
    EQ(POS, 1000);
    EQ(ADVANCING, 1);
    PLAY(h, 100);
    CLOCK(h);
    EQ(POS, 1100);
    EQ(pion_audio_out_fake_set_latency(h, 10000), 0); // and back: goes on from what is heard
    PLAY(h, 480);
    CLOCK(h);
    EQ(POS, 3500);
    EQ(pion_audio_out_close(h), 0);
}

// The lid is closed for five minutes: the clock ran, the device did not.
static void test_clock_sleep(void) {
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_FAKE);
    CHECK(h > 0);
    EQ(pion_audio_out_fake_set_latency(h, 40000), 0); // 1920 frames
    EQ(pion_audio_out_write_f32(h, zeros, 9600, 0), 9600);
    PLAY(h, 2920);
    CLOCK(h);
    EQ(POS, 1000);
    int64_t before = clk[PION_AUDIO_OUT_CLK_AT_MONO_US];
    EQ(pion_audio_out_fake_sleep(h, 300LL * 1000000LL), 0);
    CLOCK(h);
    EQ(clk[PION_AUDIO_OUT_CLK_AT_MONO_US] - before, 300LL * 1000000LL);
    EQ(POS, 1000);
    EQ(ADVANCING, 0);
    EQ(LIMIT, 1000);
    PLAY(h, 480); // goes on at once
    CLOCK(h);
    EQ(POS, 1480);
    EQ(ADVANCING, 1);
    // Short of what the device holds: not told from time that passed, so at most that much ahead.
    EQ(pion_audio_out_fake_sleep(h, 100000), 0);
    CLOCK(h);
    EQ(POS, 3400);
    PLAY(h, 1920);
    CLOCK(h);
    EQ(POS, 3400);
    PLAY(h, 480);
    CLOCK(h);
    EQ(POS, 3880);
    EQ(pion_audio_out_close(h), 0);
}

static void test_samples(void) {
    // Three channels in odd pieces, several times round the ring, floats and 16-bit by turns.
    int64_t h = pion_audio_out_open(40960, 3, 10, PION_AUDIO_OUT_FAKE);
    CHECK(h > 0);
    float f[997 * 3], got[1024 * 3];
    int16_t w[997 * 3];
    uint32_t in = 0, out = 0;
    for (int i = 0; i < 200; i++) {
        for (int k = 0; k < 997 * 3; k++) {
            w[k] = (int16_t)((in + (uint32_t)k) * 7u % 65536u - 32768u);
            f[k] = (float)w[k] / 32768.0f;
        }
        int32_t n = (i & 1) != 0 ? pion_audio_out_write_i16(h, w, 997, 0) : pion_audio_out_write_f32(h, f, 997, 0);
        EQ(n, 997);
        in += 997 * 3;
        while (in - out >= 331 * 3) {
            EQ(pion_audio_out_fake_advance(h, 331, got, 1024 * 3), 331);
            for (int k = 0; k < 331 * 3; k++) {
                CHECK(got[k] == (float)(int16_t)((out + (uint32_t)k) * 7u % 65536u - 32768u) / 32768.0f);
            }
            out += 331 * 3;
        }
    }
    EQ(pion_audio_out_close(h), 0);

    // Paused: silence, then on from the same frame.
    h = pion_audio_out_open(48000, 1, 40, PION_AUDIO_OUT_FAKE);
    CHECK(h > 0);
    for (int k = 0; k < 1000; k++) f[k] = (float)(k + 1) / 1024.0f;
    EQ(pion_audio_out_write_f32(h, f, 1000, 0), 1000);
    EQ(pion_audio_out_fake_advance(h, 300, got, 1024), 300);
    EQ(pion_audio_out_pause(h, 1), 0);
    EQ(pion_audio_out_fake_advance(h, 300, got, 1024), 300);
    for (int k = 0; k < 300; k++) CHECK(got[k] == 0.0f);
    EQ(pion_audio_out_pause(h, 0), 0);
    EQ(pion_audio_out_fake_advance(h, 800, got, 1024), 800);
    for (int k = 0; k < 800; k++) CHECK(got[k] == (k < 700 ? f[300 + k] : 0.0f));

    // No sample that is not a number reaches the device, whatever the volume.
    float bad[4] = {NAN, INFINITY, -INFINITY, 0.25f};
    EQ(pion_audio_out_write_f32(h, bad, 4, 0), 4);
    EQ(pion_audio_out_fake_advance(h, 4, got, 1024), 4);
    CHECK(got[0] == 0.0f && got[1] == 0.0f && got[2] == 0.0f && got[3] == 0.25f);
    EQ(pion_audio_out_close(h), 0);
}

static void test_volume(void) {
    const int32_t blocks[3] = {1, 64, 480};
    for (int b = 0; b < 3; b++) {
        int64_t h = pion_audio_out_open(48000, 1, 40, PION_AUDIO_OUT_FAKE);
        CHECK(h > 0);
        float one[1200], got[1440];
        for (int i = 0; i < 1200; i++) one[i] = 1.0f;
        EQ(pion_audio_out_write_f32(h, one, 1200, 0), 1200);
        EQ(pion_audio_out_fake_advance(h, 100, got, 1440), 100);
        CHECK(got[0] == 1.0f && got[99] == 1.0f);
        EQ(pion_audio_out_set_volume(h, 0.0), 0);
        for (int32_t at = 0; at < 960; at += blocks[b]) {
            EQ(pion_audio_out_fake_advance(h, blocks[b], &got[at], 480), blocks[b]);
        }
        for (int i = 0; i < 960; i++) {
            float want = i >= 255 ? 0.0f : 1.0f - (float)(i + 1) / 256.0f;
            CHECK(fabsf(got[i] - want) < 1e-4f && (i < 255 || got[i] == 0.0f));
        }
        EQ(pion_audio_out_close(h), 0);
    }
}

#if defined(_WIN32)
#define THREAD(name) static DWORD WINAPI name(LPVOID p)
#define THREAD_END return 0
static int start(th_t *t, LPTHREAD_START_ROUTINE fn, void *arg) { return (*t = CreateThread(NULL, 0, fn, arg, 0, NULL)) != NULL; }
static void join(th_t t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
#else
#define THREAD(name) static void *name(void *p)
#define THREAD_END return NULL
static int start(th_t *t, void *(*fn)(void *), void *arg) { return pthread_create(t, NULL, fn, arg) == 0; }
static void join(th_t t) { pthread_join(t, NULL); }
#endif

typedef struct {
    int64_t h;
    int32_t rc;
    int64_t took_us;
} call_t;

THREAD(blocked_write) {
    call_t *c = (call_t *)p;
    int64_t t0 = pion_audio_out_mono_us();
    c->rc = pion_audio_out_write_f32(c->h, zeros, 100, 60000);
    c->took_us = pion_audio_out_mono_us() - t0;
    THREAD_END;
}
THREAD(blocked_drain) {
    call_t *c = (call_t *)p;
    c->rc = pion_audio_out_drain(c->h, 60000);
    THREAD_END;
}
THREAD(long_call) {
    call_t *c = (call_t *)p;
    c->rc = pion_audio_out_test_pin(c->h, 400);
    THREAD_END;
}
THREAD(second_close) {
    call_t *c = (call_t *)p;
    c->rc = pion_audio_out_close(c->h);
    THREAD_END;
}

// The silent device takes real time, neither less nor much more, and the clock says so.
static void test_silent_device(void) {
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_SILENT);
    if (strcmp(pion_audio_out_backend(), "none") == 0) {
        EQ(h, PION_AUDIO_OUT_E_UNSUPPORTED);
        return;
    }
    CHECK(h > 0);
    int64_t t0 = pion_audio_out_mono_us();
    CLOCK(h);
    int64_t t1 = pion_audio_out_mono_us();
    EQ(clk[PION_AUDIO_OUT_CLK_NO_DEVICE], 1);
    EQ(clk[PION_AUDIO_OUT_CLK_DEVICE_CHANGES], 0);
    CHECK(clk[PION_AUDIO_OUT_CLK_AT_MONO_US] >= t0 && clk[PION_AUDIO_OUT_CLK_AT_MONO_US] <= t1);
    // 400 ms of sound.
    int64_t left = 19200, last = 0;
    t0 = pion_audio_out_mono_us();
    while (left > 0) {
        int32_t n = pion_audio_out_write_f32(h, zeros, left < 480 ? left : 480, 5000);
        CHECK(n > 0);
        left -= n;
        CLOCK(h);
        CHECK(POS >= last);
        last = POS;
        // Heard is at most what time has passed for.
        CHECK(POS <= (clk[PION_AUDIO_OUT_CLK_AT_MONO_US] - t0) * 48 / 1000 + 1);
    }
    CHECK(last > 0);
    EQ(pion_audio_out_drain(h, 30000), 1);
    t1 = pion_audio_out_mono_us();
    CHECK(t1 - t0 >= 399000 && t1 - t0 < 10000000);
    CLOCK(h);
    EQ(POS, 19200);

    // Its thread gets no time for a second: no leap, and on from there.
    EQ(pion_audio_out_write_f32(h, zeros, 9600, 0), 9600);
    sleep_ms(50);
    EQ(pion_audio_out_test_hold(h, 1), 0);
    CLOCK(h);
    last = POS;
    sleep_ms(1000);
    CLOCK(h);
    CHECK(POS <= last + 9600 && ADVANCING == 0);
    CHECK(POS < WRITTEN);
    EQ(pion_audio_out_test_hold(h, 0), 0);
    EQ(pion_audio_out_drain(h, 30000), 1);
    EQ(pion_audio_out_close(h), 0);
}

// While `close` waits for a call that is still in there, no other gets in.
static void test_closed_while_closing(void) {
    int closed = 0;
    for (int tries = 0; tries < 10 && !closed; tries++) { // a slow machine may miss it
        call_t in = {pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_FAKE), 0, 0}, close = in;
        th_t a, b;
        CHECK(in.h > 0);
        CHECK(start(&a, long_call, &in));
        sleep_ms(50);
        CHECK(start(&b, second_close, &close));
        int32_t rc = 0;
        while (rc == 0) {
            rc = pion_audio_out_pause(in.h, 0);
        }
        closed = rc == PION_AUDIO_OUT_E_CLOSED;
        CHECK(closed || rc == PION_AUDIO_OUT_E_BAD_HANDLE);
        join(a);
        join(b);
        EQ(close.rc, 0);
    }
    CHECK(closed);
}

static void test_ring_room_and_waits(void) {
    if (strcmp(pion_audio_out_backend(), "none") == 0) return;
    // 200 ms are 8192 frames, a power of two: nothing is there by rounding up.
    int64_t h = pion_audio_out_open(40960, 2, 40, PION_AUDIO_OUT_SILENT);
    CHECK(h > 0);
    EQ(pion_audio_out_test_hold(h, 1), 0);
    sleep_ms(300); // past the step it may be in
    EQ(pion_audio_out_write_f32(h, zeros, 9600, 0), 8192);
    int64_t t0 = pion_audio_out_mono_us();
    EQ(pion_audio_out_write_f32(h, zeros, 100, 80), 0);
    int64_t took = pion_audio_out_mono_us() - t0;
    CHECK(took >= 79000 && took < 5000000);
    // After a flush there is room at once, once: a callback may still read the old part.
    EQ(pion_audio_out_flush(h), 0);
    EQ(pion_audio_out_write_f32(h, zeros, 9600, 0), 8192);
    EQ(pion_audio_out_flush(h), 0);
    EQ(pion_audio_out_write_f32(h, zeros, 9600, 0), 0);
    EQ(pion_audio_out_test_hold(h, 0), 0);
    CHECK(pion_audio_out_write_f32(h, zeros, 100, 5000) > 0);

    // `close` ends what waits, and frees nothing that is in use.
    EQ(pion_audio_out_pause(h, 1), 0);
    EQ(pion_audio_out_flush(h), 0);
    sleep_ms(100);
    CHECK(pion_audio_out_write_f32(h, zeros, 9600, 5000) == 8192);
    call_t w = {h, 1, 0}, d = {h, 1, 0}, c = {h, 1, 0}, l = {h, 1, 0};
    th_t t[4];
    CHECK(start(&t[0], blocked_write, &w) && start(&t[1], blocked_drain, &d) && start(&t[3], long_call, &l));
    sleep_ms(100);
    t0 = pion_audio_out_mono_us();
    CHECK(start(&t[2], second_close, &c));
    int32_t rc = pion_audio_out_close(h);
    CHECK(pion_audio_out_mono_us() - t0 < 5000000);
    for (int i = 0; i < 4; i++) join(t[i]);
    CHECK((rc == 0 || rc == PION_AUDIO_OUT_E_BAD_HANDLE) && (c.rc == 0 || c.rc == PION_AUDIO_OUT_E_BAD_HANDLE));
    CHECK(rc == 0 || c.rc == 0);
    CHECK(w.rc == PION_AUDIO_OUT_E_CLOSED && w.took_us < 10000000);
    EQ(d.rc, PION_AUDIO_OUT_E_CLOSED);
    EQ(l.rc, 0);
    EQ(pion_audio_out_test_freed_in_use(), 0);
}

#if defined(__linux__) && !defined(__ANDROID__)
// A sound server that takes the call and never says a word: the silent device plays meanwhile.
static void test_mute_server(void) {
    char dir[] = "/tmp/pion_audio_out_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s/native", dir);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(fd, 4) == 0);
    char server[160];
    snprintf(server, sizeof(server), "unix:%s", a.sun_path);
    setenv("PULSE_SERVER", server, 1);
    int64_t t0 = pion_audio_out_mono_us();
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_DEVICE);
    int64_t took = pion_audio_out_mono_us() - t0;
    unsetenv("PULSE_SERVER");
    EQ(unlink(a.sun_path), 0);
    EQ(rmdir(dir), 0);
    CHECK(h > 0 && took < 3000000);
    EQ(pion_audio_out_write_f32(h, zeros, 4800, 0), 4800);
    EQ(pion_audio_out_drain(h, 20000), 1);
    CLOCK(h);
    EQ(POS, 4800);
    t0 = pion_audio_out_mono_us();
    EQ(pion_audio_out_close(h), 0);
    CHECK(pion_audio_out_mono_us() - t0 < 3000000);
    close(fd);
}

// We read Pulse's own structure without its header. With a server there, it has to count the bytes we wrote.
static void test_pulse_counts(void) {
    int64_t wrong = 0, before = pion_audio_out_test_pulse(&wrong), answers = before;
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_DEVICE);
    CHECK(h > 0);
    for (int i = 0; i < 100 && answers < before + 20; i++) {
        CLOCK(h);
        if (i > 20 && answers == before) {
            break; // no server here
        }
        CHECK(pion_audio_out_write_f32(h, zeros, 960, 100) >= 0);
        answers = pion_audio_out_test_pulse(&wrong);
    }
    EQ(pion_audio_out_close(h), 0);
    if (answers == before) {
        printf("skipped: no PulseAudio server to count with\n");
    }
    EQ(wrong, 0);
}
#endif

THREAD(play_on) {
    call_t *c = (call_t *)p;
    for (int i = 0; i < 100000 && c->rc == 1; i++) {
        (void)pion_audio_out_write_f32(c->h, zeros, 1 + i % 97, 0);
        if (pion_audio_out_fake_advance(c->h, 1 + i % 89, NULL, 0) < 0) c->rc = 0;
    }
    THREAD_END;
}

// The fake device is always equally late, so a reading put together from two moments shows.
static void test_clock_in_one_piece(void) {
    int64_t h = pion_audio_out_open(48000, 2, 40, PION_AUDIO_OUT_FAKE);
    CHECK(h > 0);
    EQ(pion_audio_out_fake_set_latency(h, 1000000), 0);
    PLAY(h, 1);
    call_t c = {h, 1, 0};
    th_t t;
    CHECK(start(&t, play_on, &c));
    int64_t last = 0, off = 0, back = 0;
    for (int i = 0; i < 300000; i++) {
        if (pion_audio_out_clock(h, clk) != 0) break;
        int64_t d = clk[PION_AUDIO_OUT_CLK_LATENCY_US] - 1000000;
        off += d < -2 || d > 2;
        back += POS < last;
        last = POS;
    }
    join(t);
    EQ(c.rc, 1);
    EQ(off, 0);
    EQ(back, 0);
    EQ(pion_audio_out_close(h), 0);
}

static void test_real_open_and_cycles(void) {
    // Real open on desktop must succeed (either real audio hardware or silent software-clock fallback).
    int64_t h = pion_audio_out_open(48000, 2, 40, 0);
    if (strcmp(pion_audio_out_backend(), "none") == 0) {
        EQ(h, PION_AUDIO_OUT_E_UNSUPPORTED);
        return;
    }
    CHECK(h > 0);
    // Fake controls must be refused on real handles.
    EQ(pion_audio_out_fake_advance(h, 10, NULL, 0), PION_AUDIO_OUT_E_INVALID_ARG);
    float silence[480 * 2];
    memset(silence, 0, sizeof(silence));
    CHECK(pion_audio_out_write_f32(h, silence, 480, 100) == 480);
    sleep_ms(30);
    CLOCK(h);
    CHECK(POS >= 0 && POS <= 480);
    EQ(pion_audio_out_drain(h, 20000), 1);
    CLOCK(h);
    EQ(POS, 480);
    EQ(pion_audio_out_close(h), 0);

    // 100 rapid fake open/write/close cycles (slot reuse with distinct handles).
    int64_t prev = 0;
    for (int i = 0; i < 100; i++) {
        int64_t fh = pion_audio_out_open(48000, 2, 20, 1);
        CHECK(fh > 0 && fh != prev);
        prev = fh;
        EQ(pion_audio_out_write_f32(fh, silence, 128, 0), 128);
        EQ(pion_audio_out_fake_advance(fh, 128, NULL, 0), 128);
        EQ(pion_audio_out_close(fh), 0);
    }
}

THREAD(race_worker) {
    int64_t h = *(int64_t *)p;
    float pcm[128 * 2];
    memset(pcm, 0, sizeof(pcm));
    int64_t now[PION_AUDIO_OUT_CLOCK_LEN];
    for (int i = 0; i < 500; i++) {
        int32_t rc = pion_audio_out_write_f32(h, pcm, 128, 5);
        if (rc == PION_AUDIO_OUT_E_CLOSED || rc == PION_AUDIO_OUT_E_BAD_HANDLE) break;
        (void)pion_audio_out_clock(h, now);
        if ((i & 31) == 0) (void)pion_audio_out_drain(h, 1);
        if ((i & 7) == 0) (void)pion_audio_out_pause(h, (i >> 3) & 1);
        if ((i & 15) == 0) (void)pion_audio_out_flush(h);
        (void)pion_audio_out_set_volume(h, 0.5f);
    }
    THREAD_END;
}

static void test_race_close_and_reuse(void) {
    for (int round = 0; round < 8; round++) {
        int64_t h = pion_audio_out_open(48000, 2, 20, 0);
        if (strcmp(pion_audio_out_backend(), "none") == 0) {
            h = pion_audio_out_open(48000, 2, 20, 1);
        }
        CHECK(h > 0);
        th_t t[4];
        for (int i = 0; i < 4; i++) {
            CHECK(start(&t[i], race_worker, &h));
        }
        sleep_ms((uint32_t)(round * 2));
        EQ(pion_audio_out_close(h), 0);
        // Immediately reuse the freed slot while racing threads still hold the stale handle.
        int64_t h2 = pion_audio_out_open(48000, 2, 20, 1);
        CHECK(h2 > 0 && h2 != h);
        for (int i = 0; i < 4; i++) {
            join(t[i]);
        }
        float one[16 * 2];
        memset(one, 0, sizeof(one));
        EQ(pion_audio_out_write_f32(h2, one, 16, 0), 16);
        EQ(pion_audio_out_fake_advance(h2, 16, NULL, 0), 16);
        EQ(pion_audio_out_close(h2), 0);
    }
}

int main(void) {
    test_validation();
    test_clock_latency_and_end();
    test_clock_pause_and_gap();
    test_clock_flush();
    test_clock_flush_jitter();
    test_clock_stands();
    test_clock_never_back();
    test_clock_sleep();
    test_samples();
    test_volume();
    test_silent_device();
    test_closed_while_closing();
    test_ring_room_and_waits();
    test_clock_in_one_piece();
    test_real_open_and_cycles();
    test_race_close_and_reuse();
#if defined(__linux__) && !defined(__ANDROID__)
    test_mute_server();
    test_pulse_counts();
#endif
    if (g_fails != 0) {
        fprintf(stderr, "pion_audio_out_test: %d failure(s)\n", g_fails);
        return 1;
    }
    printf("pion_audio_out: all tests passed (backend=%s)\n", pion_audio_out_backend());
    return 0;
}
