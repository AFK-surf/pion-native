// Standalone C11 unit, adversarial and concurrency test for pion_opus.c and the vendored libopus
// (POSIX and Windows). `scripts/c-suite.sh opus` builds it with -Wall -Wextra -Werror under -O2,
// ASan+UBSan and TSan, the three libopus units instrumented too:
//
//   I="-Ivendor/include -Ivendor/celt -Ivendor/silk -Ivendor/silk/float"
//   cc -std=c11 -O2 $I -c pion_opus_celt.c pion_opus_silk.c pion_opus_opus.c
//   cc -std=c11 -O2 -Wall -Wextra -Werror -DPION_OPUS_BUNDLED pion_opus.c pion_opus_test.c
//      pion_opus_celt.o pion_opus_silk.o pion_opus_opus.o -lm -lpthread
//
// The first argument, if any, replaces the version string expected of the linked libopus ("" for
// any version).

#include "pion_opus.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef struct {
    HANDLE handle;
    void *(*run)(void *);
    void *arg;
} thread_t;
static DWORD WINAPI thread_entry(LPVOID p) {
    thread_t *t = p;
    t->run(t->arg);
    return 0;
}
static int thread_start(thread_t *t, void *(*run)(void *), void *arg) {
    t->run = run;
    t->arg = arg;
    t->handle = CreateThread(NULL, 0, thread_entry, t, 0, NULL);
    return t->handle != NULL;
}
static void thread_join(thread_t *t) {
    WaitForSingleObject(t->handle, INFINITE);
    CloseHandle(t->handle);
}
#else
#include <pthread.h>
typedef pthread_t thread_t;
static int thread_start(thread_t *t, void *(*run)(void *), void *arg) { return pthread_create(t, NULL, run, arg) == 0; }
static void thread_join(thread_t *t) { pthread_join(*t, NULL); }
#endif

// TSan slows the codec 20 times over: it gets the same tests with fewer repetitions, and only the
// 20 ms round trips.
#if defined(__SANITIZE_THREAD__)
#define UNDER_TSAN 1
#elif defined(__SANITIZE_ADDRESS__)
#define UNDER_ASAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define UNDER_TSAN 1
#elif __has_feature(address_sanitizer)
#define UNDER_ASAN 1
#endif
#endif
// Loops of the thread tests: under ASan too the interleavings matter, not how often a decode repeats.
#if defined(UNDER_TSAN) || defined(UNDER_ASAN)
#define THREAD_REPEAT(n)    ((n) / 10)
#else
#define THREAD_REPEAT(n)    (n)
#endif
#if defined(UNDER_TSAN)
#define REPEAT(n)           ((n) / 10)
#define ROUND_TRIP(tenth_ms) ((tenth_ms) == 200)
#else
#define REPEAT(n)           (n)
#define ROUND_TRIP(tenth_ms) 1
#endif

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
        }                                                                                          \
    } while (0)

// The first 80 ms of a tone (440 Hz and 1250 Hz on the left, 660 Hz on the right, 0.3 and 0.1 of
// full scale) as AudioToolbox encodes it (48 kHz stereo, 64 kbit/s): one CELT packet each 20 ms.
static const char *const TONE_OPUS[4] = {
    "fc7efcfac83adf72422eb70639fd4e7994094ff81dca24140fcda72ab2837dafcb307757fd6f158807f14e5e02ba87d1"
    "08d7bd98511d4749ba09a54029f42122017d75bb3f223221c5fca7b5cd5d7ea2a96148eb32fcc8e81946df99d205a49c"
    "d119fd285e189d81b698fe1eb8a4cea59aa6b594d60479250ecd7fcc39e8231dde329ac910ad059cc974b3dc9f2151d6"
    "05aa2169f84ff7e1dbc00263e2c45f6243d8dad8ff115909f7c119fc6f003690930e4f7b70a549bf3fb41999da21cfa2"
    "21cfa7445c5eea9f2dea8d6e4752a3a16abe4752a77619af9e3f8443068d0e8f4b3b67e429ea271c65f49d1280a1f826"
    "b8a6e4235d037e42f70b1b3def726cd85c5675900040f45954157bb1fed63d34848eb0c9061d95fa530354ab8f281430"
    "570d47f20f2e1ce4b8379de776c5758efa3b17e75eb7df13019e2eb8127e",
    "fcf01f552abac40cb85b1b9c453ab1c5c0efde6ee2a4abc433f8c758944a04de36245ed4673c74936b45224cd6674e8e"
    "979829b7673b8ee8d5faae9dfb85461dc85db4fcfe1ca13bf53a8e7d455427f10b9283f4e3969eaca97907055f74b4f3"
    "c68af224684fcea74a70759c10ce055a78da40cfe736edb1f06af2e1516d9c9b0596688961e12b253da1eb5255a67bb0"
    "7d1b5bd61e2b25abbaab1cc4eed48e12cce89ccbf893d75f050cbf06e645c0d5cc8e",
    "fcf0533d61b4ccf9c20a05dd48d2b7a632b6b587bf7509d2330cbf4df6837f3fff1a8f72494cb696db3b4f99658c1997"
    "d9a4ad792c6ad90573eb04a8ba81ea16e73fe342e66946a731490469fd67f67cb28038aab73f603d03c51d9eba899826"
    "c31d1240e44aeb48a68649472d543c2b233cdd6908a1968506aaaa461321ac70e71855735019314fde063951e507e1f3"
    "3e5883ba01f68ff0e094dde1ec8e",
    "fced3cd57d7aa6a3555bbe8628998d7798b5f24ff8b642112c57c81112f8b2b55d3d49112fd2e45042ae08e20c311cc5"
    "d634041eb70f9edee772340f4c0c4b37067ffc0378b1e7934408b5f67f1c18a2704671798a125eadce7ee7f637212681"
    "3aa7441d008cf744241e40631cbed650ac8ed66b3172863ef769665807743a9e63409d45846a5361e3926ce68773ceb4"
    "a34ff103e65fda8b9c924ae4d77c8e",
};

typedef struct {
    uint8_t data[1275];
    int32_t len;
} packet_t;

static packet_t g_tone[4];

static int hexval(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    return c - 'a' + 10;
}

static void unhex(const char *s, packet_t *p) {
    size_t n = strlen(s) / 2;
    for (size_t i = 0; i < n; i++) {
        p->data[i] = (uint8_t)(hexval(s[2 * i]) * 16 + hexval(s[2 * i + 1]));
    }
    p->len = (int32_t)n;
}

// Interleaved pcm16 buffers are int16_t arrays handed to the bridge as bytes.
static uint8_t *b(int16_t *p) { return (uint8_t *)(void *)p; }
static uint8_t *bf(float *p) { return (uint8_t *)(void *)p; }

static double rms(const int16_t *pcm, int frames, int channels, int ch) {
    double s = 0;
    for (int i = 0; i < frames; i++) {
        double v = pcm[i * channels + ch] / 32768.0;
        s += v * v;
    }
    return sqrt(s / frames);
}

// ---------------------------------------------------------------------------------------------

static void test_version_and_args(const char *version) {
    const char *v = pion_opus_version();
    CHECK(v != NULL && strstr(v, "libopus") != NULL, "version string: %s", v ? v : "(null)");
    CHECK(v != NULL && (version[0] == 0 || strcmp(v, version) == 0), "version %s, expected %s", v ? v : "(null)",
          version);

    const int32_t bad_rates[] = {0, -1, 44100, 96000, 7999, 22050};
    for (size_t i = 0; i < sizeof(bad_rates) / sizeof(bad_rates[0]); i++) {
        CHECK(pion_opus_decoder_new(bad_rates[i], 2) == PION_OPUS_E_BAD_ARG, "rate %d", bad_rates[i]);
        CHECK(pion_opus_encoder_new(bad_rates[i], 2, PION_OPUS_APP_AUDIO) == PION_OPUS_E_BAD_ARG, "enc rate %d",
              bad_rates[i]);
    }
    CHECK(pion_opus_decoder_new(48000, 0) == PION_OPUS_E_BAD_ARG, "channels 0");
    CHECK(pion_opus_decoder_new(48000, 3) == PION_OPUS_E_BAD_ARG, "channels 3");
    CHECK(pion_opus_encoder_new(48000, 2, 3) == PION_OPUS_E_BAD_ARG, "application 3");
    CHECK(pion_opus_encoder_new(48000, 2, -1) == PION_OPUS_E_BAD_ARG, "application -1");

    const int32_t rates[] = {8000, 12000, 16000, 24000, 48000};
    for (size_t i = 0; i < 5; i++) {
        for (int32_t ch = 1; ch <= 2; ch++) {
            int64_t d = pion_opus_decoder_new(rates[i], ch);
            CHECK(d > 0, "decoder %d/%d: %lld", rates[i], ch, (long long)d);
            CHECK(pion_opus_decoder_close(d) == 0, "close decoder");
            for (int32_t app = 0; app <= 2; app++) {
                int64_t e = pion_opus_encoder_new(rates[i], ch, app);
                CHECK(e > 0, "encoder %d/%d/%d", rates[i], ch, app);
                CHECK(pion_opus_encoder_close(e) == 0, "close encoder");
            }
        }
    }
}

// Port of the tapped-screen audio test: four AudioToolbox packets decode to 20 ms each, the
// tone's level is right past the decoder's start, a broken packet is an error and the decoder,
// reset, goes on decoding.
static void test_tone_vectors(void) {
    int64_t d = pion_opus_decoder_new(48000, 2);
    CHECK(d > 0, "decoder");
    int16_t pcm[4][1920];
    for (int k = 0; k < 4; k++) {
        CHECK(pion_opus_packet_nb_samples(g_tone[k].data, g_tone[k].len, 48000) == 960, "nb_samples %d", k);
        CHECK(pion_opus_packet_nb_channels(g_tone[k].data, g_tone[k].len) == 2, "nb_channels %d", k);
        CHECK(pion_opus_packet_nb_frames(g_tone[k].data, g_tone[k].len) == 1, "nb_frames %d", k);
        CHECK(pion_opus_packet_bandwidth(g_tone[k].data, g_tone[k].len) == 1105, "bandwidth %d", k);
        int32_t n = pion_opus_decode_pcm16(d, g_tone[k].data, g_tone[k].len, b(pcm[k]), sizeof(pcm[k]), 960, 0);
        CHECK(n == 960, "packet %d decoded %d", k, n);
    }
    double left = rms(pcm[3], 960, 2, 0);
    double right = rms(pcm[3], 960, 2, 1);
    CHECK(left >= 0.19 && left < 0.26 && right >= 0.18 && right < 0.25, "rms %f %f", left, right);
    int64_t dur = 0;
    CHECK(pion_opus_decoder_last_packet_duration(d, &dur) == 0 && dur == 960, "last duration %lld", (long long)dur);

    const uint8_t broken[3] = {0xff, 0xff, 0xff};
    int16_t out[1920];
    CHECK(pion_opus_decode_pcm16(d, broken, 3, b(out), sizeof(out), 960, 0) == PION_OPUS_E_INVALID_PACKET,
          "broken packet");
    CHECK(pion_opus_decoder_reset(d) == 0, "reset");
    CHECK(pion_opus_decode_pcm16(d, g_tone[1].data, g_tone[1].len, b(out), sizeof(out), 960, 0) == 960,
          "decode after reset");

    // A fresh decoder fed the same packet from reset decodes identically: reset is a full restart.
    int64_t d2 = pion_opus_decoder_new(48000, 2);
    int16_t fresh[1920];
    CHECK(pion_opus_decode_pcm16(d2, g_tone[1].data, g_tone[1].len, b(fresh), sizeof(fresh), 960, 0) == 960,
          "fresh decode");
    CHECK(memcmp(fresh, out, sizeof(out)) == 0, "reset == fresh decoder");

    // Float output matches pcm16 within rounding.
    float f[1920];
    CHECK(pion_opus_decoder_reset(d2) == 0, "reset 2");
    CHECK(pion_opus_decode_float(d2, g_tone[1].data, g_tone[1].len, bf(f), sizeof(f), 960, 0) == 960, "float");
    int max_diff = 0;
    for (int i = 0; i < 1920; i++) {
        double v = f[i] * 32768.0;
        v = v > 32767 ? 32767 : (v < -32768 ? -32768 : v);
        int diff = abs((int)lrint(v) - fresh[i]);
        if (diff > max_diff) {
            max_diff = diff;
        }
    }
    CHECK(max_diff <= 1, "float vs pcm16 max diff %d", max_diff);
    pion_opus_decoder_close(d2);
    pion_opus_decoder_close(d);
}

// ---------------------------------------------------------------------------------------------
// Encoder round trips across modes, rates, channel counts and frame durations.

#define PI 3.14159265358979323846

static double tone(int ch, long n, int sr) {
    double t = (double)n / sr;
    if (ch == 0) {
        return 0.3 * sin(2 * PI * 440 * t) + 0.1 * sin(2 * PI * 1250 * t);
    }
    return 0.25 * sin(2 * PI * 660 * t);
}

typedef struct {
    int32_t rate;
    int32_t channels;
    int32_t app;
    int32_t frame_x10; // frame duration in 0.1 ms
    int32_t bitrate;
    int32_t bandwidth; // 0 = auto
    int32_t signal;    // 0 = auto
    int32_t mode;      // expected TOC mode: 0 SILK, 1 Hybrid, 2 CELT
    double min_snr_db;
} rt_case_t;

static int toc_mode(uint8_t toc) {
    int cfg = toc >> 3;
    return cfg < 12 ? 0 : (cfg < 16 ? 1 : 2);
}

static void run_round_trip(const rt_case_t *c) {
    int64_t e = pion_opus_encoder_new(c->rate, c->channels, c->app);
    int64_t d = pion_opus_decoder_new(c->rate, c->channels);
    CHECK(e > 0 && d > 0, "create");
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_BITRATE, c->bitrate) == 0, "bitrate");
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_COMPLEXITY, 10) == 0, "complexity");
    if (c->bandwidth) {
        CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_BANDWIDTH, c->bandwidth) == 0, "bandwidth");
    }
    if (c->signal) {
        CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_SIGNAL, c->signal) == 0, "signal");
    }
    int64_t lookahead = 0;
    CHECK(pion_opus_encoder_get(e, PION_OPUS_ENC_LOOKAHEAD, &lookahead) == 0, "lookahead");
    int32_t fs = (int32_t)((int64_t)c->rate * c->frame_x10 / 10000);
    int32_t total = c->rate; // 1 s
    int32_t nframes = total / fs;
    total = nframes * fs;
    int16_t *in = calloc((size_t)total * c->channels, 2);
    int16_t *out = calloc((size_t)total * c->channels, 2);
    for (long i = 0; i < total; i++) {
        for (int ch = 0; ch < c->channels; ch++) {
            in[i * c->channels + ch] = (int16_t)lrint(32767 * tone(ch, i, c->rate));
        }
    }
    uint8_t pkt[1500];
    int in_mode = 0, judged = 0, range_ok = 1;
    for (int f = 0; f < nframes; f++) {
        int32_t n = pion_opus_encode_pcm16(e, b(in + (size_t)f * fs * c->channels),
                                           (int64_t)fs * c->channels * 2, fs, pkt, sizeof(pkt));
        CHECK(n > 0, "encode frame %d: %d", f, n);
        if (n <= 0) {
            break;
        }
        if (f > 5) {
            judged++;
            in_mode += toc_mode(pkt[0]) == c->mode;
        }
        int32_t m = pion_opus_decode_pcm16(d, pkt, n, b(out + (size_t)f * fs * c->channels),
                                           (int64_t)fs * c->channels * 2, fs, 0);
        CHECK(m == fs, "decode frame %d: %d", f, m);
        int64_t r1 = -1, r2 = -2;
        pion_opus_encoder_get(e, PION_OPUS_ENC_FINAL_RANGE, &r1);
        pion_opus_decoder_final_range(d, &r2);
        if (r1 != r2) {
            range_ok = 0;
        }
    }
    // The encoder picks the mode itself (and libopus versions move its thresholds): past the
    // start, at least 75 % of the packets must be in the mode the settings ask for.
    CHECK(in_mode * 4 >= judged * 3, "rate %d ch %d frame %.1f ms: %d of %d packets in mode %d", c->rate,
          c->channels, c->frame_x10 / 10.0, in_mode, judged, c->mode);
    CHECK(range_ok, "rate %d ch %d frame %.1f ms: encoder/decoder final range differ", c->rate, c->channels,
          c->frame_x10 / 10.0);
    // SNR over the second half (past the codec's start), best delay near the lookahead.
    double best = -1e9;
    for (long dl = lookahead - 48; dl <= lookahead + 48; dl++) {
        if (dl < 0) {
            continue;
        }
        double s = 0, nn = 0;
        for (long i = total / 2; i < total; i++) {
            for (int ch = 0; ch < c->channels; ch++) {
                double x = in[(i - dl) * c->channels + ch], y = out[i * c->channels + ch];
                s += x * x;
                nn += (x - y) * (x - y);
            }
        }
        double snr = nn == 0 ? 200 : 10 * log10(s / nn);
        if (snr > best) {
            best = snr;
        }
    }
    CHECK(best >= c->min_snr_db, "rate %d ch %d app %d frame %.1f ms mode %d: SNR %.2f dB < %.1f", c->rate,
          c->channels, c->app, c->frame_x10 / 10.0, c->mode, best, c->min_snr_db);
    printf("  round trip %5d Hz %d ch %4.1f ms %-6s %6d bit/s: SNR %6.2f dB\n", c->rate, c->channels,
           c->frame_x10 / 10.0, c->mode == 0 ? "SILK" : (c->mode == 1 ? "Hybrid" : "CELT"), c->bitrate, best);
    free(in);
    free(out);
    pion_opus_encoder_close(e);
    pion_opus_decoder_close(d);
}

static void test_round_trips(void) {
    const int32_t celt_frames[] = {25, 50, 100, 200, 400, 600};
    const int32_t silk_frames[] = {100, 200, 400, 600};
    for (int i = 0; i < 6; i++) {
        if (!ROUND_TRIP(celt_frames[i])) {
            continue;
        }
        rt_case_t a = {48000, 2, PION_OPUS_APP_AUDIO, celt_frames[i], 256000, 0, 0, 2, 30.0};
        run_round_trip(&a);
        rt_case_t l = {48000, 1, PION_OPUS_APP_RESTRICTED_LOWDELAY, celt_frames[i], 128000, 0, 0, 2, 30.0};
        run_round_trip(&l);
        rt_case_t w = {16000, 1, PION_OPUS_APP_AUDIO, celt_frames[i], 128000, 0, 0, 2, 30.0};
        run_round_trip(&w);
    }
    for (int i = 0; i < 4; i++) {
        if (!ROUND_TRIP(silk_frames[i])) {
            continue;
        }
        // SILK and Hybrid are not waveform coders (LPC + noise shaping): their waveform SNR on a
        // tone sits near 15-20 dB at any bitrate, so they are held to 10 dB plus bit-exact range
        // coder agreement on every packet.
        rt_case_t nb = {8000, 1, PION_OPUS_APP_VOIP, silk_frames[i], 40000, 1101, 3001, 0, 10.0};
        run_round_trip(&nb);
        rt_case_t wb = {16000, 2, PION_OPUS_APP_VOIP, silk_frames[i], 40000, 1103, 3001, 0, 10.0};
        run_round_trip(&wb);
        rt_case_t swb = {24000, 1, PION_OPUS_APP_VOIP, silk_frames[i], 40000, 1104, 3001, 1, 10.0};
        run_round_trip(&swb);
        rt_case_t fb = {48000, 2, PION_OPUS_APP_VOIP, silk_frames[i], 56000, 1105, 3001, 1, 10.0};
        run_round_trip(&fb);
    }
}

// ---------------------------------------------------------------------------------------------
// Loss concealment and FEC.

static void test_plc_and_fec(void) {
    // 16 kHz mono speech-band VoIP, 20 ms frames, in-band FEC on.
    const int32_t rate = 16000, fs = 320, nframes = 50;
    int64_t e = pion_opus_encoder_new(rate, 1, PION_OPUS_APP_VOIP);
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_BITRATE, 32000) == 0, "bitrate");
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_INBAND_FEC, 1) == 0, "fec");
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_PACKET_LOSS_PERC, 20) == 0, "loss");
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_SIGNAL, 3001) == 0, "signal");
    int64_t v = 0;
    CHECK(pion_opus_encoder_get(e, PION_OPUS_ENC_INBAND_FEC, &v) == 0 && v == 1, "fec get");
    CHECK(pion_opus_encoder_get(e, PION_OPUS_ENC_BITRATE, &v) == 0 && v == 32000, "bitrate get");
    CHECK(pion_opus_encoder_set(e, 999, 1) == PION_OPUS_E_BAD_ARG, "unknown key");
    CHECK(pion_opus_encoder_get(e, 999, &v) == PION_OPUS_E_BAD_ARG, "unknown get key");
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_COMPLEXITY, 11) == PION_OPUS_E_BAD_ARG, "complexity 11");

    int16_t in[320];
    uint8_t pkts[50][400];
    int32_t lens[50];
    for (int f = 0; f < nframes; f++) {
        for (int i = 0; i < fs; i++) {
            in[i] = (int16_t)lrint(32767 * tone(0, (long)f * fs + i, rate));
        }
        lens[f] = pion_opus_encode_pcm16(e, b(in), sizeof(in), fs, pkts[f], sizeof(pkts[f]));
        CHECK(lens[f] > 0, "encode %d", f);
    }
    pion_opus_encoder_close(e);

    // Lose frame 30: FEC from frame 31 recovers it closer to the original than concealment.
    int64_t dp = pion_opus_decoder_new(rate, 1);
    int64_t df = pion_opus_decoder_new(rate, 1);
    int64_t dff = pion_opus_decoder_new(rate, 1); // as df, in float
    int16_t out_p[320], out_f[320], ref[320];
    float ff[640];
    for (int f = 0; f < 30; f++) {
        CHECK(pion_opus_decode_pcm16(dp, pkts[f], lens[f], b(out_p), sizeof(out_p), fs, 0) == fs, "dp %d", f);
        CHECK(pion_opus_decode_pcm16(df, pkts[f], lens[f], b(out_f), sizeof(out_f), fs, 0) == fs, "df %d", f);
        CHECK(pion_opus_decode_float(dff, pkts[f], lens[f], bf(ff), sizeof(ff), fs, 0) == fs, "dff %d", f);
    }
    CHECK(pion_opus_decode_plc_pcm16(dp, b(out_p), sizeof(out_p), fs) == fs, "plc");
    CHECK(pion_opus_decode_pcm16(df, pkts[31], lens[31], b(out_f), sizeof(out_f), fs, 1) == fs, "fec decode");
    CHECK(pion_opus_decode_float(dff, pkts[31], lens[31], bf(ff), sizeof(ff), fs, 1) == fs, "float fec decode");
    int64_t ref_dec = pion_opus_decoder_new(rate, 1);
    for (int f = 0; f <= 30; f++) {
        pion_opus_decode_pcm16(ref_dec, pkts[f], lens[f], b(ref), sizeof(ref), fs, 0);
    }
    double ep = 0, ef = 0, eff = 0;
    for (int i = 0; i < fs; i++) {
        ep += (double)(out_p[i] - ref[i]) * (out_p[i] - ref[i]);
        ef += (double)(out_f[i] - ref[i]) * (out_f[i] - ref[i]);
        eff += (32768.0 * ff[i] - ref[i]) * (32768.0 * ff[i] - ref[i]);
    }
    CHECK(ef < ep, "FEC error %.0f not below PLC error %.0f", ef, ep);
    CHECK(eff < ep, "float FEC error %.0f not below PLC error %.0f", eff, ep);
    // Both streams go on with frame 31 decoded normally.
    CHECK(pion_opus_decode_pcm16(dp, pkts[31], lens[31], b(out_p), sizeof(out_p), fs, 0) == fs, "after plc");
    CHECK(pion_opus_decode_pcm16(df, pkts[31], lens[31], b(out_f), sizeof(out_f), fs, 0) == fs, "after fec");

    // Concealment needs a multiple of 2.5 ms; float concealment works too.
    CHECK(pion_opus_decode_plc_pcm16(dp, b(out_p), sizeof(out_p), 100) == PION_OPUS_E_BAD_ARG, "plc 100");
    CHECK(pion_opus_decode_plc_float(dp, bf(ff), sizeof(ff), 320) == 320, "plc float");
    CHECK(pion_opus_decode_plc_float(dp, bf(ff), 4 * 100, 320) == PION_OPUS_E_BUFFER_TOO_SMALL, "plc small");
    CHECK(pion_opus_decode_pcm16(df, pkts[31], lens[31], b(out_f), sizeof(out_f), 100, 1) ==
              PION_OPUS_E_BUFFER_TOO_SMALL,
          "fec capacity below the lost frame");
    // FEC with a larger capacity recovers exactly one frame.
    int16_t wide[960];
    CHECK(pion_opus_decode_pcm16(df, pkts[33], lens[33], b(wide), sizeof(wide), 960, 1) == fs, "fec capacity 60 ms");
    pion_opus_decoder_close(ref_dec);
    pion_opus_decoder_close(dp);
    pion_opus_decoder_close(df);
    pion_opus_decoder_close(dff);
}

// A 48 kHz mono voice call, as a real-time client runs it: 20 ms VoIP frames with in-band FEC, one
// frame in five lost and recovered by turns from the next packet's FEC data and by concealment.
// Owns its encoder and decoder. Returns a checksum of every packet and PCM frame (0 on failure).

#define CALL_FRAMES 60
#define CALL_FS     960

static uint64_t mix(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 1099511628211ull;
    }
    return h;
}

typedef struct {
    double fec_error;   // summed squared error of the frames recovered from FEC
    double plc_error;   // the same frames concealed instead
    double plc_energy;  // energy of those concealed frames
    double lost_energy; // energy of the same frames decoded without loss
    int fec_frames;
} call_stats_t;

static uint64_t voice_call(call_stats_t *stats) {
    static const int32_t settings[][2] = {{PION_OPUS_ENC_BITRATE, 32000},    {PION_OPUS_ENC_SIGNAL, 3001},
                                          {PION_OPUS_ENC_INBAND_FEC, 1},     {PION_OPUS_ENC_PACKET_LOSS_PERC, 20},
                                          {PION_OPUS_ENC_COMPLEXITY, 5}};
    int64_t e = pion_opus_encoder_new(48000, 1, PION_OPUS_APP_VOIP);
    int64_t whole = pion_opus_decoder_new(48000, 1); // hears every packet
    int64_t d = pion_opus_decoder_new(48000, 1);     // loses some
    int64_t concealing = pion_opus_decoder_new(48000, 1);
    int ok = e > 0 && whole > 0 && d > 0 && concealing > 0;
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
        ok = ok && pion_opus_encoder_set(e, settings[i][0], settings[i][1]) == 0;
    }
    uint64_t sum = 1469598103934665603ull;
    int16_t in[CALL_FS], ref[CALL_FS], lost_ref[CALL_FS], out[CALL_FS], hidden[CALL_FS];
    uint8_t pkt[1500];
    int lost = 0;
    for (int f = 0; ok && f < CALL_FRAMES; f++) {
        for (int i = 0; i < CALL_FS; i++) {
            in[i] = (int16_t)lrint(32767 * tone(0, (long)f * CALL_FS + i, 48000));
        }
        int32_t n = pion_opus_encode_pcm16(e, b(in), sizeof(in), CALL_FS, pkt, sizeof(pkt));
        ok = n > 0 && pion_opus_decode_pcm16(whole, pkt, n, b(ref), sizeof(ref), CALL_FS, 0) == CALL_FS;
        if (!ok) {
            break;
        }
        sum = mix(sum, pkt, (size_t)n);
        if (f % 5 == 4) {
            lost = 1;
            memcpy(lost_ref, ref, sizeof(ref));
            continue;
        }
        if (lost) {
            lost = 0;
            int fec = f % 10 == 5;
            int32_t m = fec ? pion_opus_decode_pcm16(d, pkt, n, b(out), sizeof(out), CALL_FS, 1)
                            : pion_opus_decode_plc_pcm16(d, b(out), sizeof(out), CALL_FS);
            ok = m == CALL_FS && pion_opus_decode_plc_pcm16(concealing, b(hidden), sizeof(hidden), CALL_FS) == CALL_FS;
            sum = mix(sum, out, sizeof(out));
            for (int i = 0; stats != NULL && fec && i < CALL_FS; i++) {
                double x = lost_ref[i];
                stats->fec_error += (out[i] - x) * (out[i] - x);
                stats->plc_error += (hidden[i] - x) * (hidden[i] - x);
                stats->plc_energy += (double)hidden[i] * hidden[i];
                stats->lost_energy += x * x;
            }
            if (stats != NULL) {
                stats->fec_frames += fec;
            }
        }
        ok = ok && pion_opus_decode_pcm16(d, pkt, n, b(out), sizeof(out), CALL_FS, 0) == CALL_FS &&
             pion_opus_decode_pcm16(concealing, pkt, n, b(hidden), sizeof(hidden), CALL_FS, 0) == CALL_FS;
        sum = mix(sum, out, sizeof(out));
    }
    ok = pion_opus_encoder_close(e) == 0 && ok;
    ok = pion_opus_decoder_close(whole) == 0 && ok;
    ok = pion_opus_decoder_close(d) == 0 && ok;
    ok = pion_opus_decoder_close(concealing) == 0 && ok;
    return ok ? sum : 0;
}

static void test_voice_call(void) {
    call_stats_t s = {0, 0, 0, 0, 0};
    CHECK(voice_call(&s) != 0, "48 kHz mono voice call");
    printf("  voice call: %d lost frames, of their energy: FEC error %.3f, concealment error %.3f, energy %.3f\n",
           s.fec_frames, s.fec_error / s.lost_energy, s.plc_error / s.lost_energy, s.plc_energy / s.lost_energy);
    CHECK(s.fec_frames >= 5, "%d frames recovered from FEC", s.fec_frames);
    CHECK(s.fec_error < 0.5 * s.plc_error, "FEC error %.0f, concealment %.0f", s.fec_error, s.plc_error);
    // Concealment carries the tone on (its phase drifts, so only the level is compared).
    CHECK(s.plc_energy > 0.25 * s.lost_energy && s.plc_energy < 2 * s.lost_energy, "concealed energy %.0f of %.0f",
          s.plc_energy, s.lost_energy);
}

// Discontinuous transmission: with DTX on, silence shrinks to packets of at most 2 bytes that need
// not be sent; speech afterwards is coded again.
static void test_dtx(void) {
    for (int dtx = 0; dtx <= 1; dtx++) {
        int64_t e = pion_opus_encoder_new(48000, 1, PION_OPUS_APP_VOIP);
        int64_t d = pion_opus_decoder_new(48000, 1);
        CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_DTX, dtx) == 0, "dtx");
        CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_SIGNAL, 3001) == 0, "signal");
        CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_BITRATE, 24000) == 0, "bitrate");
        int64_t v = -1;
        CHECK(pion_opus_encoder_get(e, PION_OPUS_ENC_DTX, &v) == 0 && v == dtx, "dtx get");
        int16_t in[CALL_FS], out[CALL_FS];
        uint8_t pkt[1500];
        int skipped = 0, last = 0;
        for (int f = 0; f < 80; f++) {
            int speech = f < 20 || f >= 70;
            for (int i = 0; i < CALL_FS; i++) {
                in[i] = speech ? (int16_t)lrint(32767 * tone(0, (long)f * CALL_FS + i, 48000)) : 0;
            }
            last = pion_opus_encode_pcm16(e, b(in), sizeof(in), CALL_FS, pkt, sizeof(pkt));
            CHECK(last > 0, "encode %d: %d", f, last);
            CHECK(pion_opus_decode_pcm16(d, pkt, last, b(out), sizeof(out), CALL_FS, 0) == CALL_FS, "decode %d", f);
            skipped += last <= 2;
        }
        CHECK(dtx ? skipped >= 25 : skipped == 0, "dtx %d: %d packets of at most 2 bytes", dtx, skipped);
        CHECK(last > 20, "speech after silence: %d bytes", last);
        pion_opus_encoder_close(e);
        pion_opus_decoder_close(d);
    }
}

// ---------------------------------------------------------------------------------------------
// Boundary validation and malformed input.

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 11);
}

static void test_boundaries(void) {
    int64_t d = pion_opus_decoder_new(48000, 2);
    int16_t out[5760 * 2 + 8];
    const packet_t *p = &g_tone[0];
    CHECK(pion_opus_decode_pcm16(d, p->data, 0, b(out), sizeof(out), 960, 0) == PION_OPUS_E_EMPTY_PACKET, "empty");
    CHECK(pion_opus_decode_pcm16(d, NULL, 0, b(out), sizeof(out), 960, 0) == PION_OPUS_E_EMPTY_PACKET, "null empty");
    CHECK(pion_opus_decode_pcm16(d, NULL, 10, b(out), sizeof(out), 960, 0) == PION_OPUS_E_BAD_ARG, "null data");
    CHECK(pion_opus_decode_pcm16(d, p->data, -1, b(out), sizeof(out), 960, 0) == PION_OPUS_E_BAD_ARG, "negative");
    CHECK(pion_opus_decode_pcm16(d, p->data, 1275 * 48 + 1, b(out), sizeof(out), 960, 0) == PION_OPUS_E_BAD_ARG,
          "oversize");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 0, 0) == PION_OPUS_E_BAD_ARG, "frame 0");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), -960, 0) == PION_OPUS_E_BAD_ARG, "frame <0");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 5761, 0) == PION_OPUS_E_BAD_ARG,
          "frame > 120 ms");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 480, 0) == PION_OPUS_E_BUFFER_TOO_SMALL,
          "frame_size below packet duration");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), 960 * 4 - 1, 960, 0) == PION_OPUS_E_BUFFER_TOO_SMALL,
          "pcm16 buffer short");
    CHECK(pion_opus_decode_float(d, p->data, p->len, b(out), 960 * 8 - 1, 960, 0) == PION_OPUS_E_BUFFER_TOO_SMALL,
          "float buffer short");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, NULL, 0, 960, 0) == PION_OPUS_E_BAD_ARG, "null out");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out) + 1, 960 * 4, 960, 0) == PION_OPUS_E_BAD_ARG,
          "misaligned pcm16");
    CHECK(pion_opus_decode_float(d, p->data, p->len, b(out) + 2, 960 * 8, 960, 0) == PION_OPUS_E_BAD_ARG,
          "misaligned float");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 960, 2) == PION_OPUS_E_BAD_ARG, "fec 2");
    // A larger frame_size than the packet holds is fine: the packet's own duration comes back.
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 5760, 0) == 960, "frame 120 ms");

    // Code 3 packet asking for 63 frames of 20 ms (beyond 120 ms).
    const uint8_t too_long[3] = {0xff, 0xff, 0xff};
    CHECK(pion_opus_packet_nb_samples(too_long, 3, 48000) == PION_OPUS_E_INVALID_PACKET, "nb_samples > 120 ms");
    CHECK(pion_opus_packet_nb_frames(too_long, 3) == 63, "nb_frames 63");
    const uint8_t code3_no_count[1] = {0xfb};
    CHECK(pion_opus_packet_nb_frames(code3_no_count, 1) == PION_OPUS_E_INVALID_PACKET, "code 3 without count");
    CHECK(pion_opus_packet_nb_frames(NULL, 0) == PION_OPUS_E_EMPTY_PACKET, "inspect empty");
    CHECK(pion_opus_packet_bandwidth(NULL, 4) == PION_OPUS_E_BAD_ARG, "inspect null");
    CHECK(pion_opus_packet_nb_channels(p->data, -3) == PION_OPUS_E_BAD_ARG, "inspect negative");
    CHECK(pion_opus_packet_nb_samples(p->data, p->len, 44100) == PION_OPUS_E_BAD_ARG, "inspect bad rate");
    CHECK(pion_opus_packet_nb_samples(p->data, p->len, 24000) == 480, "nb_samples at 24 kHz");
    // Code 1 (two equal frames) with an odd payload is malformed.
    const uint8_t code1_odd[4] = {0xfd, 1, 2, 3};
    CHECK(pion_opus_decode_pcm16(d, code1_odd, 4, b(out), sizeof(out), 5760, 0) == PION_OPUS_E_INVALID_PACKET,
          "code 1 odd");

    // Every truncation of every vector: an error or a full frame, never a crash.
    int16_t big[5760 * 2];
    for (int k = 0; k < 4; k++) {
        for (int32_t len = 1; len < g_tone[k].len; len++) {
            int32_t n = pion_opus_decode_pcm16(d, g_tone[k].data, len, b(big), sizeof(big), 5760, 0);
            CHECK(n == 960 || n < 0, "truncated %d/%d -> %d", k, len, n);
        }
    }
    // Random packets through a decoder (ASan/UBSan watch libopus and the bridge).
    uint8_t junk[1500];
    for (int i = 0; i < REPEAT(20000); i++) {
        int32_t len = (int32_t)(rnd() % 1400) + 1;
        for (int32_t j = 0; j < len; j++) {
            junk[j] = (uint8_t)rnd();
        }
        int32_t n = (i & 1) ? pion_opus_decode_float(d, junk, len, b(big), sizeof(big), 5760, 0)
                            : pion_opus_decode_pcm16(d, junk, len, b(big), sizeof(big), 5760, 0);
        CHECK(n < 0 || (n > 0 && n <= 5760 && n % 120 == 0), "random packet -> %d", n);
        if (i % 97 == 0) {
            pion_opus_decode_pcm16(d, junk, len, b(big), sizeof(big), 5760, 1);
        }
    }
    CHECK(pion_opus_decoder_reset(d) == 0, "reset after junk");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 960, 0) == 960, "decode after junk");
    pion_opus_decoder_close(d);

    // Encoder boundaries.
    int64_t e = pion_opus_encoder_new(48000, 2, PION_OPUS_APP_AUDIO);
    int16_t pcm[5760 * 2];
    memset(pcm, 0, sizeof(pcm));
    uint8_t pkt[4000];
    CHECK(pion_opus_encode_pcm16(e, b(pcm), sizeof(pcm), 100, pkt, sizeof(pkt)) == PION_OPUS_E_BAD_ARG, "frame 100");
    CHECK(pion_opus_encode_pcm16(e, b(pcm), sizeof(pcm), 0, pkt, sizeof(pkt)) == PION_OPUS_E_BAD_ARG, "frame 0");
    CHECK(pion_opus_encode_pcm16(e, b(pcm), sizeof(pcm), 5760 + 120, pkt, sizeof(pkt)) == PION_OPUS_E_BAD_ARG,
          "frame > 120 ms");
    CHECK(pion_opus_encode_pcm16(e, b(pcm), 960 * 4 - 2, 960, pkt, sizeof(pkt)) == PION_OPUS_E_BUFFER_TOO_SMALL,
          "pcm short");
    CHECK(pion_opus_encode_pcm16(e, b(pcm) + 1, 960 * 4, 960, pkt, sizeof(pkt)) == PION_OPUS_E_BAD_ARG, "misaligned");
    CHECK(pion_opus_encode_pcm16(e, NULL, 0, 960, pkt, sizeof(pkt)) == PION_OPUS_E_BAD_ARG, "null pcm");
    CHECK(pion_opus_encode_pcm16(e, b(pcm), sizeof(pcm), 960, NULL, 10) == PION_OPUS_E_BAD_ARG, "null out");
    CHECK(pion_opus_encode_pcm16(e, b(pcm), sizeof(pcm), 960, pkt, 0) == PION_OPUS_E_BAD_ARG, "out 0");
    int32_t tiny = pion_opus_encode_pcm16(e, b(pcm), sizeof(pcm), 960, pkt, 1);
    CHECK(tiny == PION_OPUS_E_BUFFER_TOO_SMALL || tiny == 1, "out 1 -> %d", tiny);
    const int32_t frames[] = {120, 240, 480, 960, 1920, 2880, 3840, 4800, 5760};
    for (int i = 0; i < 9; i++) {
        int32_t n = pion_opus_encode_pcm16(e, b(pcm), sizeof(pcm), frames[i], pkt, sizeof(pkt));
        CHECK(n > 0, "encode %d samples -> %d", frames[i], n);
        CHECK(pion_opus_packet_nb_samples(pkt, n, 48000) == frames[i], "duration of %d", frames[i]);
    }
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_BITRATE, -1000) == 0, "auto bitrate");
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_BITRATE, -1) == 0, "max bitrate");
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_BITRATE, 0) == PION_OPUS_E_BAD_ARG, "bitrate 0");
    CHECK(pion_opus_encoder_reset(e) == 0, "encoder reset");
    pion_opus_encoder_close(e);
}

// ---------------------------------------------------------------------------------------------
// Handle safety.

static void test_handles(void) {
    int16_t out[1920];
    const packet_t *p = &g_tone[0];
    int64_t d = pion_opus_decoder_new(48000, 2);
    int64_t e = pion_opus_encoder_new(48000, 2, PION_OPUS_APP_AUDIO);
    // Kinds are checked: an encoder handle is never a decoder.
    CHECK(pion_opus_decode_pcm16(e, p->data, p->len, b(out), sizeof(out), 960, 0) == PION_OPUS_E_BAD_HANDLE,
          "encoder as decoder");
    CHECK(pion_opus_decoder_close(e) == PION_OPUS_E_BAD_HANDLE, "decoder_close(encoder)");
    CHECK(pion_opus_encoder_close(d) == PION_OPUS_E_BAD_HANDLE, "encoder_close(decoder)");
    CHECK(pion_opus_encoder_reset(d) == PION_OPUS_E_BAD_HANDLE, "encoder_reset(decoder)");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 960, 0) == 960, "decoder still live");
    int64_t v = 0;
    CHECK(pion_opus_encoder_get(e, PION_OPUS_ENC_LOOKAHEAD, &v) == 0 && v > 0, "encoder still live");

    // Forged handles.
    const int64_t forged[] = {0, -1, INT64_MIN, 1, (int64_t)1 << 16, ((int64_t)1 << 16) | 4097,
                              (int64_t)(((uint64_t)1 << 47) << 16) | 1, d + ((int64_t)1 << 16), d ^ 1};
    for (size_t i = 0; i < sizeof(forged) / sizeof(forged[0]); i++) {
        CHECK(pion_opus_decode_pcm16(forged[i], p->data, p->len, b(out), sizeof(out), 960, 0) ==
                  PION_OPUS_E_BAD_HANDLE,
              "forged %zu", i);
        CHECK(pion_opus_decoder_close(forged[i]) == PION_OPUS_E_BAD_HANDLE, "close forged %zu", i);
    }

    // Close twice; use after close.
    CHECK(pion_opus_decoder_close(d) == 0, "close");
    CHECK(pion_opus_decoder_close(d) == PION_OPUS_E_BAD_HANDLE, "double close");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 960, 0) == PION_OPUS_E_BAD_HANDLE,
          "decode after close");
    CHECK(pion_opus_decode_plc_pcm16(d, b(out), sizeof(out), 960) == PION_OPUS_E_BAD_HANDLE, "plc after close");
    CHECK(pion_opus_decoder_reset(d) == PION_OPUS_E_BAD_HANDLE, "reset after close");
    CHECK(pion_opus_decoder_final_range(d, &v) == PION_OPUS_E_BAD_HANDLE, "range after close");
    CHECK(pion_opus_encoder_close(e) == 0, "close encoder");
    CHECK(pion_opus_encoder_close(e) == PION_OPUS_E_BAD_HANDLE, "double close encoder");
    CHECK(pion_opus_encoder_set(e, PION_OPUS_ENC_BITRATE, 64000) == PION_OPUS_E_BAD_HANDLE, "set after close");

    // A reused slot gets a new generation: the old handle stays dead.
    int64_t d2 = pion_opus_decoder_new(48000, 2);
    CHECK(d2 > 0 && d2 != d, "new handle differs");
    CHECK(pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 960, 0) == PION_OPUS_E_BAD_HANDLE,
          "stale after reuse");
    for (int i = 0; i < 1000; i++) {
        int64_t t = pion_opus_decoder_new(8000, 1);
        CHECK(t > 0, "churn");
        CHECK(pion_opus_decoder_close(t) == 0, "churn close");
        CHECK(pion_opus_decoder_close(t) == PION_OPUS_E_BAD_HANDLE, "churn double close");
    }
    pion_opus_decoder_close(d2);
}

// ---------------------------------------------------------------------------------------------
// Concurrency: shared decoder hammered while it is closed; private decoders in parallel stay
// deterministic; open/close churn across threads.

#define THREADS 8

typedef struct {
    int64_t dec;
    int iterations;
    int bad;        // results that were neither 960 nor BAD_HANDLE
    int bad_handle; // BAD_HANDLE results
    uint64_t sum;   // checksum of private-decoder output
} worker_t;

static void *shared_worker(void *arg) {
    worker_t *w = arg;
    int16_t out[1920];
    for (int i = 0; i < w->iterations; i++) {
        const packet_t *p = &g_tone[i & 3];
        int32_t n = pion_opus_decode_pcm16(w->dec, p->data, p->len, b(out), sizeof(out), 960, 0);
        if (n == PION_OPUS_E_BAD_HANDLE) {
            w->bad_handle++;
        } else if (n != 960) {
            w->bad++;
        }
        if ((i & 31) == 0) {
            int32_t r = pion_opus_decoder_reset(w->dec);
            if (r != 0 && r != PION_OPUS_E_BAD_HANDLE) {
                w->bad++;
            }
        }
    }
    return NULL;
}

static void *closer(void *arg) {
    worker_t *w = arg;
    int16_t out[1920];
    // Let the workers get going, then close under them.
    for (int i = 0; i < THREAD_REPEAT(200); i++) {
        pion_opus_decode_pcm16(w->dec, g_tone[0].data, g_tone[0].len, b(out), sizeof(out), 960, 0);
    }
    int32_t rc = pion_opus_decoder_close(w->dec);
    w->bad = rc == 0 ? 0 : 1;
    return NULL;
}

static void *private_worker(void *arg) {
    worker_t *w = arg;
    int16_t out[1920];
    int64_t d = pion_opus_decoder_new(48000, 2);
    uint64_t sum = 1469598103934665603ull;
    for (int i = 0; i < w->iterations; i++) {
        if ((i & 63) == 0) {
            pion_opus_decoder_reset(d);
        }
        const packet_t *p = &g_tone[i & 3];
        int32_t n = pion_opus_decode_pcm16(d, p->data, p->len, b(out), sizeof(out), 960, 0);
        if (n != 960) {
            w->bad++;
        }
        for (int k = 0; k < 1920; k += 7) {
            sum = (sum ^ (uint16_t)out[k]) * 1099511628211ull;
        }
    }
    w->sum = sum;
    if (pion_opus_decoder_close(d) != 0) {
        w->bad++;
    }
    return NULL;
}

static void *churn_worker(void *arg) {
    worker_t *w = arg;
    for (int i = 0; i < w->iterations; i++) {
        int64_t h = (i & 1) ? pion_opus_decoder_new(16000, 1) : pion_opus_encoder_new(16000, 1, PION_OPUS_APP_VOIP);
        if (h <= 0) {
            w->bad++;
            continue;
        }
        int32_t rc = (i & 1) ? pion_opus_decoder_close(h) : pion_opus_encoder_close(h);
        if (rc != 0) {
            w->bad++;
        }
    }
    return NULL;
}

// A whole call per round (encoder, decoders, FEC, concealment) while other threads run theirs.
static void *call_worker(void *arg) {
    worker_t *w = arg;
    w->sum = voice_call(NULL);
    return NULL;
}

static void test_concurrency(void) {
    for (int round = 0; round < 5; round++) {
        int64_t d = pion_opus_decoder_new(48000, 2);
        worker_t ws[THREADS];
        thread_t ts[THREADS];
        worker_t cw = {d, 0, 0, 0, 0};
        thread_t ct;
        for (int i = 0; i < THREADS; i++) {
            ws[i] = (worker_t){d, THREAD_REPEAT(2000), 0, 0, 0};
            CHECK(thread_start(&ts[i], shared_worker, &ws[i]), "thread");
        }
        CHECK(thread_start(&ct, closer, &cw), "thread");
        int bad = 0;
        for (int i = 0; i < THREADS; i++) {
            thread_join(&ts[i]);
            bad += ws[i].bad;
        }
        thread_join(&ct);
        CHECK(bad == 0, "shared decoder: %d unexpected results", bad);
        CHECK(cw.bad == 0, "concurrent close failed");
        CHECK(pion_opus_decoder_close(d) == PION_OPUS_E_BAD_HANDLE, "closed once");
    }

    worker_t ws[THREADS];
    thread_t ts[THREADS];
    for (int i = 0; i < THREADS; i++) {
        ws[i] = (worker_t){0, THREAD_REPEAT(1000), 0, 0, 0};
        CHECK(thread_start(&ts[i], private_worker, &ws[i]), "thread");
    }
    for (int i = 0; i < THREADS; i++) {
        thread_join(&ts[i]);
        CHECK(ws[i].bad == 0, "private worker %d", i);
        CHECK(ws[i].sum == ws[0].sum, "private worker %d output differs", i);
    }

    for (int i = 0; i < THREADS; i++) {
        ws[i] = (worker_t){0, THREAD_REPEAT(300), 0, 0, 0};
        CHECK(thread_start(&ts[i], churn_worker, &ws[i]), "thread");
    }
    for (int i = 0; i < THREADS; i++) {
        thread_join(&ts[i]);
        CHECK(ws[i].bad == 0, "churn worker %d", i);
    }

    uint64_t alone = voice_call(NULL);
    for (int i = 0; i < THREADS; i++) {
        ws[i] = (worker_t){0, 0, 0, 0, 0};
        CHECK(thread_start(&ts[i], call_worker, &ws[i]), "thread");
    }
    for (int i = 0; i < THREADS; i++) {
        thread_join(&ts[i]);
        CHECK(ws[i].sum == alone, "call worker %d: output differs from a call alone", i);
    }
}

int main(int argc, char **argv) {
    for (int k = 0; k < 4; k++) {
        unhex(TONE_OPUS[k], &g_tone[k]);
    }
    printf("pion_opus_test (%s)\n", pion_opus_version());
    test_version_and_args(argc > 1 ? argv[1] : "libopus 1.6.1");
    test_tone_vectors();
    test_round_trips();
    test_plc_and_fec();
    test_voice_call();
    test_dtx();
    test_boundaries();
    test_handles();
    test_concurrency();
    if (g_failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("ok: %d checks passed\n", g_checks);
    return 0;
}
