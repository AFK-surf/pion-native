#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE // clock_gettime, nanosleep
#endif

// Cameras, microphones and screens, made by the test itself (pion_ffmpeg_fake.h): what is on the sound and in the
// pictures says when it happened, and so whether both come out together, whatever the clocks of the devices did.
#include "pion_ffmpeg.h"
#include "pion_ffmpeg_fake.h"
#include "pion_ffmpeg_system.h"

#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
            char why_[256];                                                                                            \
            pion_ffmpeg_strerror((int32_t)g_, why_, sizeof(why_));                                                     \
            fprintf(stderr, "%s:%d: %s = %lld (%s), want %lld\n", __FILE__, __LINE__, #got, g_, why_, w_);             \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)
// `h` is a handle, or the test ends with the error it is.
#define OPEN(h)                                                                                                        \
    do {                                                                                                               \
        if ((h) <= 0) {                                                                                                \
            EQ(h, 1);                                                                                                  \
        }                                                                                                              \
    } while (0)

enum { W = 8, H = 4, RATE = 16000, PER = RATE / 50 }; // 20 ms in a packet, as from PulseAudio

#define BASE INT64_C(5000000000)      // our clock when all begins
#define DAY INT64_C(1790000000000000) // the time of day then

// ---------------------------------------------------------------------------------------------
// The devices
// ---------------------------------------------------------------------------------------------

typedef enum clock_kind { MONO, REAL, SMOOTH, OWN } clock_kind_t;

typedef struct world {
    double ppm;      // by how much the clock of the sound card is fast
    double jitter;   // by how much times are off, us
    double step;     // somebody sets the time of day, us. The same as a machine that sleeps, while our clock stands still ..
    double step_at;  // .. then
    double late;     // the sound starts that much after the pictures, us
    double hole;     // the sound card gives nothing for so long, us; below 0: it gives that much once more ..
    double hole_at;  // .. then
    int burst;       // so many packets of sound come at one moment
    double seconds;  // then both have nothing more to give ..
    int gone_then;   // .. and are gone, which nobody has to wait for
    int fps;
    int skip_from, skip;    // pictures that never come
    int damaged_every;      // pictures that come damaged
    int end_frames;         // after so many the camera is gone; 0 = never
    int fail;               // what opening the camera answers
    int64_t sleep_at;       // the machine sleeps for a moment before that packet of sound
    clock_kind_t clock;     // by the name of the format
} world_t;

static world_t g_w;
static atomic_int g_stuck; // 1: the camera, 2: the microphone never returns from a read, until this is cleared
static atomic_int g_opened, g_closed, g_pictures;
static atomic_int g_done[2];
static _Atomic int64_t g_clock; // the latest that a device has seen

typedef struct state {
    int64_t n; // packets given
    int64_t samples;
    uint32_t seed;
    double burst_us, came_us; // when the packets came that come together; the last one
    double cycle, period;     // of FFmpeg's average
    int64_t averaged;
} state_t;
static state_t g_s[2]; // each of one thread

static double noise(state_t *s) {
    s->seed = s->seed * 1664525u + 1013904223u;
    return s->seed / 4294967296.0 * 2 - 1;
}

static int fake_open(int sound, AVCodecParameters *par, AVRational *rate) {
    if (!sound && g_w.fail != 0) {
        return g_w.fail;
    }
    g_s[sound] = (state_t){.seed = 7u + (uint32_t)sound};
    if (sound) {
        par->codec_type = AVMEDIA_TYPE_AUDIO;
        par->codec_id = AV_CODEC_ID_PCM_S16LE;
        par->sample_rate = RATE;
        av_channel_layout_default(&par->ch_layout, 2);
    } else {
        par->codec_type = AVMEDIA_TYPE_VIDEO;
        par->codec_id = AV_CODEC_ID_RAWVIDEO;
        par->format = AV_PIX_FMT_RGBA;
        par->width = W;
        par->height = H;
        *rate = av_make_q(g_w.fps, 1);
    }
    atomic_fetch_add(&g_opened, 1);
    return 0;
}

static void fake_close(int sound) {
    (void)sound;
    atomic_fetch_add(&g_closed, 1);
}

// What the time of day shows when our clock shows `now`.
static double day(double now) { return (double)DAY + now + (now > g_w.step_at ? g_w.step : 0); }

// What FFmpeg makes of the times of `pulse` and `alsa` (libavdevice/timefilter.c, for 1000 samples of 48 kHz).
static double averaged(state_t *s, double said) {
    static const double O = 2 * 3.14159265358979 * 1.5e-6 * 1e6 / 48;
    double two = 1 - 1 / (1 + 1.41421356 * O * (1 + 1.41421356 * O / 2 * (1 + 1.41421356 * O / 3)));
    double three = (1 - 1 / (1 + O * O * (1 + O * O / 2 * (1 + O * O / 3)))) / (RATE / 48.0);
    if (s->averaged++ == 0) {
        s->period = 1e6 / RATE;
        return s->cycle = said;
    }
    s->cycle += s->period * PER;
    double off = said - s->cycle;
    s->cycle += fmax(two, 1.0 / (double)s->averaged) * off;
    s->period += three * off;
    return s->cycle;
}

enum { TONE = 20000 };
static int16_t g_tone[TONE + 1];

// 1 kHz on the left, and on the right 5 ms of noise as each second begins.
static void sound_at(double us, int16_t *to) {
    int64_t whole = (int64_t)us;
    to[0] = g_tone[(int)(((double)(whole % 1000) + (us - (double)whole)) * TONE / 1000)];
    to[1] = whole % 1000000 < 5000 ? 20000 : 0;
}

static int fake_read(int sound, AVPacket *pkt, int64_t *now, int64_t *real) {
    state_t *s = &g_s[sound];
    double at, came;
    if (atomic_load(&g_stuck) & (sound + 1)) {
        while (atomic_load(&g_stuck) & (sound + 1)) {
            nanosleep(&(struct timespec){0, 1000000}, NULL);
        }
        return AVERROR(EIO);
    }
    if (sound) {
        double from = g_w.late + 1700, each = 1e6 / (RATE * (1 + g_w.ppm * 1e-6));
        at = from + (double)s->samples * each;
        if (g_w.hole != 0 && at > g_w.hole_at) {
            from += g_w.hole;
            at += g_w.hole;
        }
        if (at > g_w.seconds * 1e6) {
            atomic_store(&g_done[1], 1);
            return g_w.gone_then ? AVERROR(EIO) : AVERROR(EAGAIN);
        }
        if (g_w.sleep_at > 0 && s->samples == g_w.sleep_at * PER) {
            nanosleep(&(struct timespec){0, 300000000}, NULL);
        }
        if (av_new_packet(pkt, PER * 4) < 0) {
            return AVERROR(ENOMEM);
        }
        int16_t *to = (int16_t *)pkt->data;
        for (int i = 0; i < PER; i++) {
            sound_at(at + i * each, to + 2 * i);
        }
        came = at + PER * each + 15000 + 5000 * (noise(s) + 1);
        if (g_w.burst > 0) {
            int left = g_w.burst - 1 - (int)(s->samples / PER % g_w.burst);
            s->burst_us = left == g_w.burst - 1 ? came + left * PER * each : s->burst_us;
            came = s->burst_us;
        }
        came = s->came_us = fmax(came, s->came_us);
        s->samples += PER;
    } else {
        if (s->n == g_w.skip_from && g_w.skip > 0) {
            s->n += g_w.skip;
        }
        at = (double)s->n * 1e6 / g_w.fps;
        if (g_w.end_frames > 0 && s->n == g_w.end_frames) {
            return AVERROR(EIO);
        }
        if (at > g_w.seconds * 1e6) {
            atomic_store(&g_done[0], 1);
            return g_w.gone_then ? AVERROR(EIO) : AVERROR(EAGAIN);
        }
        s->n++;
        came = at + 3000 + 2000 * (noise(s) + 1);
        if (g_w.damaged_every > 0 && s->n % g_w.damaged_every == 0) {
            *now = BASE + (int64_t)came;
            *real = (int64_t)day(came);
            return 0;
        }
        if (av_new_packet(pkt, W * H * 4) < 0) {
            return AVERROR(ENOMEM);
        }
        memset(pkt->data, 255, W * H * 4);
        for (int i = 0; i < 8; i++) { // when it was taken, a byte in the red of each pixel
            pkt->data[4 * i] = (uint8_t)((uint64_t)at >> (8 * i));
        }
        pkt->flags |= AV_PKT_FLAG_KEY;
        atomic_fetch_add(&g_pictures, 1);
    }
    *now = BASE + (int64_t)came;
    *real = (int64_t)day(came);
    for (int64_t was = atomic_load(&g_clock); was < *now && !atomic_compare_exchange_weak(&g_clock, &was, *now);) {
    }
    double off = g_w.jitter * noise(s), said = at + off;
    if (g_w.clock == MONO) {
        said += (double)BASE;
    } else if (g_w.clock == OWN) {
        said *= sound ? 1 + g_w.ppm * 1e-6 : 1;
    } else if (g_w.clock == REAL || !sound) {
        said = day(at) + off;
    } else { // FFmpeg asks for the time once the packet is here. At first PulseAudio does not know its delay well.
        double t = (at - g_w.late) / 1e6;
        said = averaged(s, day(came) - (came - at) + off) - 165000 * exp(-t * 8) * cos(t * 9);
    }
    pkt->pts = pkt->dts = (int64_t)said;
    return 0;
}

static _Atomic int64_t g_end; // when the bridge asked, which it does once: where the recording ends
static int64_t fake_clock(void) {
    atomic_store(&g_end, atomic_load(&g_clock));
    return atomic_load(&g_end);
}

// Runs ahead of any reader, but only once the reader is open: nothing counts as lost before that.
static atomic_int g_go;
static int fake_read_hasty(int sound, AVPacket *pkt, int64_t *now, int64_t *real) {
    const state_t *s = &g_s[sound];
    return !atomic_load(&g_go) && (s->n > 3 || s->samples > PER * 10) ? AVERROR(EAGAIN) : fake_read(sound, pkt, now, real);
}

static const pion_ffmpeg_fake_t FAKE = {fake_open, fake_read, fake_close, fake_clock, 1};
static const pion_ffmpeg_fake_t GATED = {fake_open, fake_read_hasty, fake_close, fake_clock, 1};
static const pion_ffmpeg_fake_t HASTY = {fake_open, fake_read_hasty, fake_close, fake_clock, 0};

// ---------------------------------------------------------------------------------------------
// Opening
// ---------------------------------------------------------------------------------------------

typedef struct wish {
    const char *format;
    int video, audio, width, fps, rate;
    int64_t silent_us;
    int card_rate, card_channels;
    int64_t sound_silent_us, delay_us;
} wish_t;

static int64_t open_devices(const wish_t *w) {
    char text[256] = {0};
    static const char *const CLOCKS[] = {"fake-mono", "fake-real", "fake-smooth", "fake-own"};
    for (int i = 0; i < 4; i++) {
        g_w.clock = strcmp(w->format, CLOCKS[i]) == 0 ? (clock_kind_t)i : g_w.clock;
    }
    int64_t cells[2 * PION_FFMPEG_DCFG_CELLS] = {0}, cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    int n = 0;
    size_t len = 0;
    for (int sound = 0; sound < 2; sound++) {
        if (sound ? !w->audio : !w->video) {
            continue;
        }
        int64_t *d = cells + (ptrdiff_t)n++ * PION_FFMPEG_DCFG_CELLS;
        d[PION_FFMPEG_DCFG_SOUND] = sound;
        d[PION_FFMPEG_DCFG_WIDTH] = w->width;
        d[PION_FFMPEG_DCFG_HEIGHT] = w->width == 0 ? 0 : H;
        d[PION_FFMPEG_DCFG_FPS] = w->fps;
        d[PION_FFMPEG_DCFG_FPS_DEN] = 1;
        d[PION_FFMPEG_DCFG_SILENT_US] = sound && w->sound_silent_us != 0 ? w->sound_silent_us : w->silent_us == 0 ? 5000000 : w->silent_us;
        d[PION_FFMPEG_DCFG_RATE] = w->card_rate;
        d[PION_FFMPEG_DCFG_CHANNELS] = w->card_channels;
        d[PION_FFMPEG_DCFG_DELAY_US] = w->delay_us;
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s", w->format) + 1;
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s", sound ? "mic" : "cam") + 1;
    }
    cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    cfg[PION_FFMPEG_RCFG_AUDIO] = 1;
    cfg[PION_FFMPEG_RCFG_RATE] = w->rate;
    atomic_store(&g_opened, 0);
    atomic_store(&g_closed, 0);
    atomic_store(&g_pictures, 0);
    atomic_store(&g_done[0], 0);
    atomic_store(&g_done[1], 0);
    atomic_store(&g_clock, 0);
    return pion_ffmpeg_reader_open_devices(text, (int64_t)len, cells, n, cfg);
}

static double mono(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

// ---------------------------------------------------------------------------------------------
// Together
// ---------------------------------------------------------------------------------------------

typedef struct found {
    int pictures, clicks, holes;
    int64_t samples;
    double early, late;  // sound against pictures, ms: the least and the most, but for a second from `hole_at`
    double after;        // the most either way in the ten seconds behind that
    double off;          // of the tone, the most in a second, as a share
    int64_t stats[PION_FFMPEG_CAPTURE_CELLS];
} found_t;

static double g_click[4096], g_shift[4096]; // by the second: where its click came out; how far pictures are off there

// Reads until both devices have nothing more to give, or the reader fails with `end`.
static void take_all(int64_t h, int rate, int32_t end, found_t *f) {
    memset(f, 0, sizeof(*f));
    EQ(pion_ffmpeg_reader_capture(h, f->stats), 0);
    int64_t zero = f->stats[PION_FFMPEG_CAPTURE_STARTED_US] - BASE;
    for (int i = 0; i < 4096; i++) {
        g_click[i] = g_shift[i] = NAN;
    }
    double quiet = 1, crossed = -1, window = -1;
    int cycles = 0, last = 0, broken = 0;
    int64_t last_pts = -1;
    for (;;) {
        uint8_t *b = NULL;
        int64_t in[9];
        int64_t n = pion_ffmpeg_reader_next(h, &b, in);
        if (n <= 0) {
            EQ(n, end);
            break;
        }
        if (in[0] == PION_FFMPEG_KIND_VIDEO) {
            int64_t taken = 0;
            for (int i = 0; i < 8; i++) {
                taken |= (int64_t)b[4 * i] << (8 * i);
            }
            CHECK(in[3] == W && in[4] == H && in[1] > last_pts);
            last_pts = in[1];
            f->pictures++;
            double off = (double)(in[1] - (taken - zero));
            int64_t second = (taken + 500000) / 1000000;
            // The mean of those around the full second, since the times of single ones may be off.
            if (llabs(taken - second * 1000000) < 200000 && second < 4096) {
                g_shift[second] = isnan(g_shift[second]) ? off : g_shift[second] + (off - g_shift[second]) / 5;
            }
        } else {
            CHECK(in[5] == rate && in[6] == 2);
            EQ(in[1], av_rescale(f->samples, 1000000, rate)); // without a gap, from 0
            const int16_t *p = (const int16_t *)b;
            for (int64_t i = 0; i < in[7]; i++) {
                double at = (double)(f->samples + i) / rate;
                if (p[2 * i + 1] > 10000) {
                    if (quiet > 0.3) {
                        int64_t second = llround(at + (double)zero * 1e-6);
                        CHECK(second >= 0 && second < 4096);
                        g_click[second] = at * 1e6 - ((double)second * 1e6 - (double)zero);
                        f->clicks++;
                    }
                    quiet = 0;
                } else {
                    quiet += 1.0 / rate;
                }
                int v = p[2 * i];
                if (last < 0 && v >= 0) {
                    double x = at - (double)v / (v - last) / rate;
                    if (crossed >= 0 && x - crossed > 0.0015) {
                        broken = 1; // silence that was put in, or a cut
                        f->holes++;
                    }
                    crossed = x;
                    if (window < 0 || broken) {
                        window = x;
                        cycles = broken = 0;
                    } else if (++cycles == 1000) {
                        double off = fabs((x - window) - 1);
                        f->off = off > f->off ? off : f->off;
                        window = x;
                        cycles = 0;
                    }
                }
                last = v;
            }
            f->samples += in[7];
        }
        pion_ffmpeg_free(b);
    }
    f->early = 1e9;
    f->late = -1e9;
    for (int i = 0; i < 4096; i++) {
        if (!isnan(g_click[i]) && !isnan(g_shift[i])) {
            double d = (g_click[i] - g_shift[i]) / 1000;
            double since = g_w.hole == 0 ? -1 : i - g_w.hole_at / 1e6 - fmax(g_w.hole, 0) / 1e6;
            f->after = since >= 1 && since < 11 ? fmax(f->after, fabs(d)) : f->after;
            if (since < 0 || since >= 1) {
                f->early = fmin(f->early, d);
                f->late = fmax(f->late, d);
            }
        }
    }
    EQ(pion_ffmpeg_reader_capture(h, f->stats), 0);
}

#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__) || defined(PION_FFMPEG_SHORT) || defined(_WIN32)
#define SLOW 1 // a tenth of the speed: some cases, and not a minute of them
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
#define SLOW 1
#endif
#endif
#if !defined(SLOW)
#define SLOW 0
#endif
#define HOUR 3600e6
#define S 1e6

typedef struct together {
    const char *name, *format;
    int minutes;
    double ppm, jitter, step, step_at, late, hole, hole_at;
    int burst, rate;
} together_t;

// How much of a case is run: 40 s of it; three minutes; with PION_FFMPEG_DEVICES_LONG=1 all of its ten, for a change to
// the clocks. What happens in the middle then happens at `at` at the latest.
typedef struct span {
    int seconds;
    double at;
} span_t;
#define SHORT_SPAN ((span_t){40, 20 * S})
#define USUAL_SPAN ((span_t){180, 150 * S})
#define LONG_SPAN ((span_t){600, 600 * S})

// Everything that clocks do. What was found is in `*f`, and has been held against what every case has to keep.
static void try_together(const together_t *t, span_t span, found_t *f) {
    int seconds = t->minutes * 60 < span.seconds ? t->minutes * 60 : span.seconds;
    g_w = (world_t){.ppm = t->ppm, .jitter = t->jitter, .step = t->step, .step_at = fmin(t->step_at, span.at / 2),
                    .late = t->late, .hole = t->hole, .hole_at = fmin(t->hole_at, span.at + 0.4 * S), .burst = t->burst,
                    .seconds = seconds, .gone_then = 1, .fps = 25};
    pion_ffmpeg_test_fake(&FAKE);
    int64_t h = open_devices(&(wish_t){.format = t->format, .video = 1, .audio = 1, .rate = t->rate});
    OPEN(h);
    int rate = t->rate == 0 ? RATE : t->rate;
    take_all(h, rate, PION_FFMPEG_E_DEVICE_GONE, f);
    EQ(pion_ffmpeg_reader_close(h), 0);
    int64_t missing = f->stats[PION_FFMPEG_CAPTURE_MISSING_SAMPLES], surplus = f->stats[PION_FFMPEG_CAPTURE_SURPLUS_SAMPLES];
    printf("  %-58s sound %+6.1f to %+5.1f ms, tone off by %.3f %%, missing %.1f, too much %.1f ms\n", t->name, f->early, f->late,
           f->off * 100, (double)missing * 1e3 / rate, (double)surplus * 1e3 / rate);
    CHECK(f->clicks >= seconds - 4 && f->pictures >= seconds * 25 - 60);
    CHECK(f->early > -40 && f->late < 40);
    // Until a clock's error is known the sound is as wrong as that, and then stretched by a little more for a while.
    CHECK(f->off < (fabs(t->ppm) > 200 || t->hole < 0 ? 0.002 : 0.001));
    EQ(f->stats[PION_FFMPEG_CAPTURE_DROPPED_FRAMES], 0);
    EQ(f->stats[PION_FFMPEG_CAPTURE_DROPPED_SAMPLES], 0);
    EQ(f->stats[PION_FFMPEG_CAPTURE_MISSING_FRAMES], 0);
    CHECK(fabs((double)missing * 1e6 / rate - fmax(t->hole, 0)) <= (t->hole > 0 ? 10000 : 0));
    CHECK(fabs((double)surplus * 1e6 / rate - fmax(-t->hole, 0)) <= (t->hole < 0 ? 10000 : 0));
    CHECK(t->hole == 0 ? f->holes == 0 : t->hole > 0 ? f->holes == 1 : f->holes <= 1);
    CHECK(f->after <= 20);
}

static void test_together(void) {
    static const together_t CASES[] = {
        {"nothing special", "fake-mono", 10, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {"a sound card 200 ppm fast", "fake-mono", 10, 200, 0, 0, 0, 0, 0, 0, 0, 0},
        {"200 ppm slow, times off by 10 ms, other rate", "fake-mono", 10, -200, 10000, 0, 0, 0, 0, 0, 0, 48000},
        {"200 ppm fast, times off by 10 ms, sound 0.7 s late", "fake-mono", 10, 200, 10000, 0, 0, 700000, 0, 0, 0, 0},
        {"the time of day moved by an hour", "fake-real", 10, 200, 10000, HOUR, 200 * S, 0, 0, 0, 0, 0},
        {"the time of day moved back, times averaged", "fake-smooth", 10, 200, 1000, -HOUR, 200 * S, 0, 0, 0, 0, 0},
        {"clocks of their own", "fake-own", 10, 200, 5000, 0, 0, 700000, 0, 0, 0, 0},
        {"a hole of 0.7 s", "fake-mono", 10, 200, 10000, 0, 0, 0, 700000, 300.4 * S, 0, 0},
        {"1000 ppm fast", "fake-mono", 10, 1000, 10000, 0, 0, 0, 0, 0, 0, 0},
        {"1000 ppm slow", "fake-mono", 10, -1000, 10000, 0, 0, 0, 0, 0, 0, 0},
        {"1000 ppm fast, clocks of their own", "fake-own", 5, 1000, 5000, 0, 0, 0, 0, 0, 0, 0},
        {"1000 ppm slow, clocks of their own", "fake-own", 5, -1000, 5000, 0, 0, 0, 0, 0, 0, 0},
        {"1000 ppm fast, a hole of 80 ms", "fake-mono", 5, 1000, 10000, 0, 0, 0, 80000, 200.4 * S, 0, 0},
        {"1000 ppm slow, a hole of 80 ms", "fake-mono", 5, -1000, 10000, 0, 0, 0, 80000, 200.4 * S, 0, 0},
        {"averaged, moved by an hour after 0.2 s", "fake-smooth", 3, 200, 1000, HOUR, 0.2 * S, 0, 0, 0, 0, 0},
        {"averaged, moved back after 0.2 s", "fake-smooth", 3, 200, 1000, -HOUR, 0.2 * S, 0, 0, 0, 0, 0},
        {"averaged, moved by an hour after 0.05 s", "fake-smooth", 3, 200, 1000, HOUR, 0.05 * S, 0, 0, 0, 0, 0},
        {"averaged, moved by an hour after 0.9 s", "fake-smooth", 3, 200, 1000, HOUR, 0.9 * S, 0, 0, 0, 0, 0},
        {"averaged, moved by an hour after 1.5 s", "fake-smooth", 3, 200, 1000, HOUR, 1.5 * S, 0, 0, 0, 0, 0},
        {"averaged, moved by an hour late", "fake-smooth", 5, 200, 1000, HOUR, 200 * S, 0, 0, 0, 0, 0},
        {"averaged, the machine slept for a minute", "fake-smooth", 5, 200, 1000, 60 * S, 100 * S, 0, 0, 0, 0, 0},
        {"five packets at once, a clock of its own", "fake-own", 5, 200, 0, 0, 0, 0, 0, 0, 5, 0},
        {"five packets at once, 1000 ppm slow", "fake-own", 5, -1000, 0, 0, 0, 0, 0, 0, 5, 0},
    };
    found_t f;
#if SLOW
    // Those that go through every branch.
    static const int SHORT[] = {4, 6, 7, 16, 20};
    for (size_t i = 0; i < sizeof(SHORT) / sizeof(SHORT[0]); i++) {
        try_together(&CASES[SHORT[i]], SHORT_SPAN, &f);
    }
#else
    const char *all = getenv("PION_FFMPEG_DEVICES_LONG");
    span_t span = all != NULL && strcmp(all, "1") == 0 ? LONG_SPAN : USUAL_SPAN;
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        try_together(&CASES[i], span, &f);
    }
    static const double HOLES[] = {45, 60, 80, 95, 150};
    for (int i = 0; i < 10; i++) {
        double hole = HOLES[i / 2] * (i % 2 == 0 ? 1000 : -1000);
        char name[64];
        snprintf(name, sizeof(name), "%.0f ms of sound %s, times off by 10 ms", fabs(hole) / 1000, hole > 0 ? "missing" : "twice");
        try_together(&(together_t){name, "fake-mono", 1, 0, 10000, 0, 0, 0, hole, 30.4 * S, 0, 0}, span, &f);
    }
#endif
}

// ---------------------------------------------------------------------------------------------
// What gets lost
// ---------------------------------------------------------------------------------------------

static void wait_done(void) {
    double from = mono();
    while (!atomic_load(&g_done[0]) || !atomic_load(&g_done[1])) {
        nanosleep(&(struct timespec){0, 2000000}, NULL);
        CHECK(mono() - from < 30);
    }
}

// The program does nothing for eight seconds: what was let go is counted, and the rest is where it belongs.
static void test_slow_reader(void) {
    g_w = (world_t){.seconds = 8, .fps = 25};
    pion_ffmpeg_test_fake(&HASTY);
    atomic_store(&g_go, 0);
    int64_t h = open_devices(&(wish_t){.format = "fake-mono", .video = 1, .audio = 1, .silent_us = 2000000});
    OPEN(h);
    atomic_store(&g_go, 1);
    wait_done();
    found_t f;
    take_all(h, RATE, PION_FFMPEG_E_DEVICE_SILENT, &f);
    EQ(pion_ffmpeg_reader_close(h), 0);
    int64_t frames = f.stats[PION_FFMPEG_CAPTURE_DROPPED_FRAMES], samples = f.stats[PION_FFMPEG_CAPTURE_DROPPED_SAMPLES];
    CHECK(f.pictures >= 12 && f.pictures <= 14);
    EQ(frames + f.pictures, atomic_load(&g_pictures) - 1); // the first was there before any sound, so it is no loss
    CHECK(samples > RATE * 5 / 2 && samples < RATE * 7 / 2);
    CHECK(f.samples >= RATE * 79 / 10 && f.samples <= RATE * 81 / 10);
    EQ(f.stats[PION_FFMPEG_CAPTURE_MISSING_SAMPLES], 0);
    EQ(f.stats[PION_FFMPEG_CAPTURE_MISSING_FRAMES], 0);
    CHECK(f.clicks >= 4 && fabs(f.early) < 5 && fabs(f.late) < 5);
}

static void test_lost_pictures(void) {
    g_w = (world_t){.seconds = 4, .fps = 25, .skip_from = 30, .skip = 7};
    pion_ffmpeg_test_fake(&GATED);
    atomic_store(&g_go, 0);
    int64_t h = open_devices(&(wish_t){.format = "fake-mono", .video = 1, .silent_us = 300000});
    OPEN(h);
    atomic_store(&g_go, 1);
    found_t f;
    take_all(h, RATE, PION_FFMPEG_E_DEVICE_SILENT, &f);
    EQ(pion_ffmpeg_reader_close(h), 0);
    EQ(f.stats[PION_FFMPEG_CAPTURE_MISSING_FRAMES], 7);
    EQ(f.pictures, 101 - 7);

    g_w = (world_t){.seconds = 4, .fps = 25, .damaged_every = 10};
    atomic_store(&g_go, 0);
    h = open_devices(&(wish_t){.format = "fake-mono", .video = 1, .silent_us = 300000});
    OPEN(h);
    atomic_store(&g_go, 1);
    take_all(h, RATE, PION_FFMPEG_E_DEVICE_SILENT, &f);
    EQ(pion_ffmpeg_reader_close(h), 0);
    EQ(f.stats[PION_FFMPEG_CAPTURE_DAMAGED_FRAMES], 10);
    EQ(f.pictures, 91);
}

// ---------------------------------------------------------------------------------------------
// Ends
// ---------------------------------------------------------------------------------------------

// Until the end asked for, sound and pictures go to the same moment, whichever of them the system gives later. Then the
// reader ends as one of a file does.
static void test_end(void) {
    static const double LATE[] = {0, 300000, 0};
    for (int i = 0; i < 3; i++) {
        // On a busy machine one device may run a minute ahead of the other, and must still have something to give.
        g_w = (world_t){.seconds = 4000, .fps = 25, .late = LATE[i]};
        if (i == 2) { // then the picture that comes next lies far behind the end
            g_w.skip_from = 280;
            g_w.skip = 200;
        }
        pion_ffmpeg_test_fake(&FAKE);
        int64_t h = open_devices(&(wish_t){.format = i != 1 ? "fake-mono" : "fake-smooth", .video = 1, .audio = 1});
        OPEN(h);
        int64_t in[9], n, sound = 0, pictures = 0, last = 0, zero = 0, cells[PION_FFMPEG_CAPTURE_CELLS];
        uint8_t *b = NULL;
        while ((n = pion_ffmpeg_reader_next(h, &b, in)) > 0) {
            pion_ffmpeg_free(b);
            int64_t *to = in[0] == PION_FFMPEG_KIND_VIDEO ? &pictures : &sound;
            *to = FFMAX(*to, in[1] + in[2]);
            last = in[0] == PION_FFMPEG_KIND_VIDEO ? in[1] : last;
            if (zero == 0 && pictures > 10000000) {
                EQ(pion_ffmpeg_reader_capture_end(h), 0);
                EQ(pion_ffmpeg_reader_capture(h, cells), 0);
                zero = cells[PION_FFMPEG_CAPTURE_STARTED_US];
            }
        }
        EQ(n, 0);
        EQ(pion_ffmpeg_reader_next(h, &b, in), 0);
        EQ(pion_ffmpeg_reader_capture(h, cells), 0);
        CHECK(cells[PION_FFMPEG_CAPTURE_PICTURE_STATUS] == 0 && cells[PION_FFMPEG_CAPTURE_SOUND_STATUS] == 0);
        EQ(atomic_load(&g_closed), 2); // before the reader is
        EQ(pion_ffmpeg_reader_close(h), 0);
        int64_t end = atomic_load(&g_end) - zero;
        CHECK(llabs(end - sound) < 1500);
        CHECK(last < end && (last >= end - 40000 || i == 2)); // all pictures from before the end, and none from after it
    }
    EQ(pion_ffmpeg_reader_capture_end(1), PION_FFMPEG_E_BAD_HANDLE);
}

// The one that is gone is named, and the other one, which still works, does not keep the recording going.
static void test_one_gone(void) {
    g_w = (world_t){.seconds = 4000, .fps = 25, .end_frames = 100};
    pion_ffmpeg_test_fake(&FAKE);
    int64_t h = open_devices(&(wish_t){.format = "fake-mono", .video = 1, .audio = 1});
    OPEN(h);
    found_t f;
    take_all(h, RATE, PION_FFMPEG_E_DEVICE_GONE, &f);
    EQ(f.pictures, 99); // the first was taken before the microphone gave anything
    EQ(f.stats[PION_FFMPEG_CAPTURE_PICTURE_STATUS], PION_FFMPEG_E_DEVICE_GONE);
    EQ(f.stats[PION_FFMPEG_CAPTURE_SOUND_STATUS], 0);
    CHECK(f.samples > RATE * 38 / 10 && f.samples < RATE * INT64_C(2000)); // these two do not wait for each other
    EQ(pion_ffmpeg_reader_close(h), 0);
}

// What came before a camera was unplugged is given, then the error, again and again.
static void test_unplugged(void) {
    g_w = (world_t){.seconds = 2, .fps = 25, .end_frames = 20};
    pion_ffmpeg_test_fake(&FAKE);
    int64_t h = open_devices(&(wish_t){.format = "fake-mono", .video = 1});
    OPEN(h);
    found_t f;
    take_all(h, RATE, PION_FFMPEG_E_DEVICE_GONE, &f);
    EQ(f.pictures, 20);
    uint8_t *b = NULL;
    int64_t in[9];
    EQ(pion_ffmpeg_reader_next(h, &b, in), PION_FFMPEG_E_DEVICE_GONE);
    EQ(atomic_load(&g_closed), 1); // before the reader is
    EQ(pion_ffmpeg_reader_close(h), 0);
}

static void *close_later(void *arg) {
    nanosleep(&(struct timespec){0, 200000000}, NULL);
    int64_t cells[PION_FFMPEG_CAPTURE_CELLS];
    EQ(pion_ffmpeg_reader_capture(*(int64_t *)arg, cells), 0); // does not wait for the read
    EQ(pion_ffmpeg_reader_close(*(int64_t *)arg), 0);
    EQ(atomic_load(&g_closed), atomic_load(&g_opened)); // the devices are free
    return NULL;
}

static void test_close(void) {
    g_w = (world_t){.seconds = 0.5, .fps = 25};
    pion_ffmpeg_test_fake(&FAKE);
    for (int i = 0; i < 3; i++) { // at once again
        int64_t h = open_devices(&(wish_t){.format = "fake-mono", .video = 1, .audio = 1, .silent_us = 20000000});
        OPEN(h);
        pthread_t t;
        double from = mono();
        CHECK(pthread_create(&t, NULL, close_later, &h) == 0);
        found_t f = {0};
        uint8_t *b = NULL;
        int64_t in[9], n;
        while ((n = pion_ffmpeg_reader_next(h, &b, in)) > 0) {
            pion_ffmpeg_free(b);
            f.pictures++;
        }
        EQ(n, PION_FFMPEG_E_BAD_HANDLE);
        CHECK(mono() - from < 3); // not after the 20 s
        CHECK(pthread_join(t, NULL) == 0);
    }
    // Without a read.
    int64_t h = open_devices(&(wish_t){.format = "fake-mono", .video = 1, .audio = 1});
    OPEN(h);
    EQ(pion_ffmpeg_reader_close(h), 0);
    EQ(atomic_load(&g_closed), 2);
}

// A device that hangs in its driver holds up `close` for a while, not for ever, and is let go once it comes back.
static void test_stuck(void) {
    g_w = (world_t){.seconds = 100, .fps = 25};
    pion_ffmpeg_test_fake(&FAKE);
    int64_t h = open_devices(&(wish_t){.format = "fake-mono", .audio = 1, .silent_us = 200000});
    OPEN(h);
    atomic_store(&g_stuck, 2);
    uint8_t *b = NULL;
    int64_t in[9], n;
    double from = mono();
    while ((n = pion_ffmpeg_reader_next(h, &b, in)) > 0) {
        pion_ffmpeg_free(b);
    }
    EQ(n, PION_FFMPEG_E_DEVICE_SILENT);
    EQ(pion_ffmpeg_reader_close(h), 0);
    CHECK(mono() - from < 10);
    EQ(atomic_load(&g_closed), 0);
    atomic_store(&g_stuck, 0);
    from = mono();
    while (atomic_load(&g_closed) == 0) {
        nanosleep(&(struct timespec){0, 1000000}, NULL);
        CHECK(mono() - from < 10);
    }
}

// The other one still works, and its own limit is another: the one that hangs is named, and the recording ends.
static void test_one_stuck(void) {
    for (int stuck = 1; stuck <= 2; stuck++) {
        g_w = (world_t){.seconds = 100000, .fps = 25};
        pion_ffmpeg_test_fake(&FAKE);
        wish_t w = {.format = "fake-mono", .video = 1, .audio = 1, .silent_us = stuck == 1 ? 200000 : 8000000,
                    .sound_silent_us = stuck == 2 ? 200000 : 8000000};
        int64_t h = open_devices(&w);
        OPEN(h);
        atomic_store(&g_stuck, stuck);
        uint8_t *b = NULL;
        int64_t in[9], n, cells[PION_FFMPEG_CAPTURE_CELLS];
        double from = mono();
        while ((n = pion_ffmpeg_reader_next(h, &b, in)) > 0) {
            pion_ffmpeg_free(b);
            nanosleep(&(struct timespec){0, 1000000}, NULL); // the other one has something at any time
        }
        EQ(n, PION_FFMPEG_E_DEVICE_SILENT);
        CHECK(mono() - from < 5);
        EQ(pion_ffmpeg_reader_capture(h, cells), 0);
        EQ(cells[PION_FFMPEG_CAPTURE_PICTURE_STATUS], stuck == 1 ? PION_FFMPEG_E_DEVICE_SILENT : 0);
        EQ(cells[PION_FFMPEG_CAPTURE_SOUND_STATUS], stuck == 2 ? PION_FFMPEG_E_DEVICE_SILENT : 0);
        atomic_store(&g_stuck, 0);
        EQ(pion_ffmpeg_reader_close(h), 0);
    }
}

// Nobody looks while the machine sleeps, for longer than the limit, and then the device goes on: it was not silent.
static void test_slept(void) {
    g_w = (world_t){.seconds = 2, .fps = 25, .gone_then = 1, .sleep_at = 10};
    pion_ffmpeg_test_fake(&FAKE);
    int64_t h = open_devices(&(wish_t){.format = "fake-mono", .audio = 1, .silent_us = 190000});
    OPEN(h);
    nanosleep(&(struct timespec){0, 500000000}, NULL);
    found_t f;
    take_all(h, RATE, PION_FFMPEG_E_DEVICE_GONE, &f);
    EQ(pion_ffmpeg_reader_close(h), 0);
}

static void test_refused(void) {
    pion_ffmpeg_test_fake(&FAKE);
    g_w = (world_t){.seconds = 1, .fps = 25, .fail = AVERROR(EBUSY)};
    EQ(open_devices(&(wish_t){.format = "fake-mono", .video = 1, .audio = 1}), AVERROR(EBUSY));
    EQ(atomic_load(&g_closed), 1); // the microphone, which did open
    g_w = (world_t){.seconds = -1, .fps = 25};
    EQ(open_devices(&(wish_t){.format = "fake-mono", .video = 1, .audio = 1, .silent_us = 200000}), PION_FFMPEG_E_DEVICE_SILENT);
    EQ(atomic_load(&g_closed), 2);
    g_w = (world_t){.seconds = 1, .fps = 25};
    EQ(open_devices(&(wish_t){.format = "fake-mono", .video = 1, .width = W * 2}), PION_FFMPEG_E_DEVICE_MODE);
    EQ(open_devices(&(wish_t){.format = "fake-mono", .video = 1, .width = W, .fps = 30}), PION_FFMPEG_E_DEVICE_MODE);
    EQ(open_devices(&(wish_t){.format = "fake-mono", .audio = 1, .card_rate = RATE * 2}), PION_FFMPEG_E_DEVICE_MODE);
    EQ(open_devices(&(wish_t){.format = "fake-mono", .audio = 1, .card_rate = RATE, .card_channels = 1}), PION_FFMPEG_E_DEVICE_MODE);
    static const int64_t DELAYS[] = {INT64_MIN, INT64_MAX, -10000001, 10000001};
    for (int i = 0; i < 4; i++) {
        EQ(open_devices(&(wish_t){.format = "fake-mono", .audio = 1, .delay_us = DELAYS[i]}), PION_FFMPEG_E_BAD_ARG);
    }
    EQ(atomic_load(&g_opened), 0);
    int64_t h = open_devices(&(wish_t){.format = "fake-mono", .audio = 1, .card_rate = RATE, .card_channels = 2, .delay_us = -10000000});
    OPEN(h);
    EQ(pion_ffmpeg_reader_close(h), 0);
    h = open_devices(&(wish_t){.format = "fake-mono", .video = 1, .width = W, .fps = 25});
    OPEN(h);
    EQ(pion_ffmpeg_reader_seek(h, 0), PION_FFMPEG_E_BAD_ARG);
    int64_t info[9];
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_reader_next_sound(h, 1 << 20, 0, &out, info), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(h), 0);
    int64_t cells[PION_FFMPEG_CAPTURE_CELLS];
    EQ(pion_ffmpeg_reader_capture(h, cells), PION_FFMPEG_E_BAD_HANDLE);

    // Only devices, and only by names that are neither a path nor an address.
    static const char *const BAD[][2] = {
        {"mov", "/etc/passwd"}, {"concat", "a"}, {"", ""}, {"fake-mono", ""}, {"x11grab", "host:0"}, {"x11grab", ":"},
        {"x11grab", ":0+1,1"}, {"x11grab", ":0."}, {"x11grab", "/tmp/x"}, {"v4l2", "/dev/null"}, {"v4l2", "/etc/passwd"},
        {"v4l2", "/dev/video"}, {"v4l2", "/dev/video0/../../etc/passwd"}, {"v4l2", "http://a"}, {"gdigrab", "title=x"},
        {"alsa", "file:/tmp/x"}, {"alsa", "/tmp/x"}, {"alsa", "hw:0 /x"}, {"pulse\x7f", "a"},
        {"pulse", "source\nnewline"}, {"pulse", "a\x7f"}, {"dshow", "FakeCam:audio=RealMic"}, {"dshow", "FakeMic:video=RealCam"},
        {"dshow", "a\x1b"}, {"avfoundation", "0"}, {"mac-screen", "x"}, {"mac-screen", "1:2"}, {"mac-camera", ""},
    };
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        char text[128];
        size_t a = strlen(BAD[i][0]) + 1, b = strlen(BAD[i][1]) + 1;
        memcpy(text, BAD[i][0], a);
        memcpy(text + a, BAD[i][1], b);
        for (int sound = 0; sound < 2; sound++) {
            int64_t d[PION_FFMPEG_DCFG_CELLS] = {0}, cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1};
            d[PION_FFMPEG_DCFG_SOUND] = sound;
            d[PION_FFMPEG_DCFG_WIDTH] = d[PION_FFMPEG_DCFG_HEIGHT] = 64;
            d[PION_FFMPEG_DCFG_FPS_DEN] = 1;
            d[PION_FFMPEG_DCFG_SILENT_US] = 1000000;
            EQ(pion_ffmpeg_reader_open_devices(text, (int64_t)(a + b), d, 1, cfg), PION_FFMPEG_E_BAD_ARG);
            EQ(pion_ffmpeg_reader_open_devices(text, (int64_t)(a + b) - 1, d, 1, cfg), PION_FFMPEG_E_BAD_ARG);
        }
    }
    // A device of the list that nobody registered: libavdevice is not linked here.
    int64_t d[PION_FFMPEG_DCFG_CELLS] = {0}, cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1};
    d[PION_FFMPEG_DCFG_FPS_DEN] = 1;
    d[PION_FFMPEG_DCFG_SILENT_US] = 1000000;
    EQ(pion_ffmpeg_reader_open_devices("x11grab\0:0", 11, d, 1, cfg), PION_FFMPEG_E_BAD_ARG); // of what size?
    d[PION_FFMPEG_DCFG_WIDTH] = d[PION_FFMPEG_DCFG_HEIGHT] = 64;
    EQ(pion_ffmpeg_reader_open_devices("x11grab\0:0", 11, d, 1, cfg), PION_FFMPEG_E_NO_DEVICES);
}

// Devices that the package beside this one reads itself: each function is called when and with what its header says.
static atomic_int g_system_open, g_system_gone;
static int g_system_given;
static int32_t system_open(const char *format, const char *id, const int64_t *cells, int (*is_over)(void *), void *opaque,
                           pion_ffmpeg_raw_t *raw, void **device) {
    CHECK(strcmp(format, "mac-screen") == 0 && strcmp(id, "7") == 0 && cells[PION_FFMPEG_DCFG_X] == 2);
    CHECK(!is_over(opaque));
    *raw = (pion_ffmpeg_raw_t){.kind = PION_FFMPEG_RAW_BGR0, .width = 4, .height = 2, .rate_num = 50, .rate_den = 2};
    *device = &g_system_given;
    g_system_given = 0;
    atomic_fetch_add(&g_system_open, 1);
    return 0;
}
static int32_t system_read(void *device, pion_ffmpeg_piece_t *p) {
    CHECK(device == &g_system_given);
    if (g_system_given == 3) { // it goes away once the test says so: before `open` returns that would be its error
        return atomic_load(&g_system_gone) ? PION_FFMPEG_RAW_GONE : PION_FFMPEG_RAW_LATER;
    }
    p->data = calloc(1, 32 + PION_FFMPEG_RAW_MORE);
    CHECK(p->data != NULL);
    p->size = 32;
    memset(p->data, 50 * ++g_system_given, 32);
    p->pts_us = INT64_C(5000000000) + g_system_given * 40000; // on our clock, whatever that shows
    p->now_us = p->pts_us + 1000;
    return 0;
}
static void system_close(void *device) {
    CHECK(device == &g_system_given);
    atomic_fetch_sub(&g_system_open, 1);
}

static void test_system(void) {
    int64_t d[PION_FFMPEG_DCFG_CELLS] = {0}, cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1};
    d[PION_FFMPEG_DCFG_FPS_DEN] = 1;
    d[PION_FFMPEG_DCFG_X] = 2;
    d[PION_FFMPEG_DCFG_SILENT_US] = 1000000;
    EQ(pion_ffmpeg_reader_open_devices("mac-screen\0007", 13, d, 1, cfg), PION_FFMPEG_E_BAD_ARG); // at what rate?
    d[PION_FFMPEG_DCFG_FPS] = 25;
    EQ(pion_ffmpeg_reader_open_devices("mac-screen\0007", 13, d, 1, cfg), PION_FFMPEG_E_NO_DEVICES);
    static const pion_ffmpeg_system_t OTHER = {8, system_open, system_read, system_close, sizeof(pion_ffmpeg_raw_t), sizeof(pion_ffmpeg_piece_t)};
    pion_ffmpeg_use_system(&OTHER);
    EQ(pion_ffmpeg_reader_open_devices("mac-screen\0007", 13, d, 1, cfg), PION_FFMPEG_E_NO_DEVICES);
    static const pion_ffmpeg_system_t SYSTEM = {sizeof(SYSTEM), system_open, system_read, system_close, sizeof(pion_ffmpeg_raw_t), sizeof(pion_ffmpeg_piece_t)};
    pion_ffmpeg_use_system(&SYSTEM);
    d[PION_FFMPEG_DCFG_WIDTH] = 8;
    d[PION_FFMPEG_DCFG_HEIGHT] = 2;
    EQ(pion_ffmpeg_reader_open_devices("mac-screen\0007", 13, d, 1, cfg), PION_FFMPEG_E_DEVICE_MODE);
    d[PION_FFMPEG_DCFG_WIDTH] = 4;
    int64_t h = pion_ffmpeg_reader_open_devices("mac-screen\0007", 13, d, 1, cfg);
    OPEN(h);
    uint8_t *b = NULL;
    int64_t in[9], info[4];
    char name[PION_FFMPEG_NAME_CAP];
    EQ(pion_ffmpeg_reader_info(h, info, name), 1);
    CHECK(strcmp(name, "mac-screen") == 0);
    for (int i = 0; i < 3; i++) {
        CHECK(pion_ffmpeg_reader_next(h, &b, in) == 32 && b[0] == 50 * (i + 1) && in[1] == i * 40000 && in[2] == 40000);
        pion_ffmpeg_free(b);
    }
    atomic_store(&g_system_gone, 1);
    EQ(pion_ffmpeg_reader_next(h, &b, in), PION_FFMPEG_E_DEVICE_GONE);
    EQ(pion_ffmpeg_reader_close(h), 0);
    EQ(atomic_load(&g_system_open), 0);
}

int main(void) {
    for (int i = 0; i <= TONE; i++) {
        g_tone[i] = (int16_t)(12000 * sin(2 * 3.14159265358979 * i / TONE));
    }
    double from = mono();
    test_refused();
    test_slow_reader();
    test_lost_pictures();
    test_end();
    test_one_gone();
    test_unplugged();
    test_close();
    test_stuck();
    test_one_stuck();
    test_slept();
    test_system();
    double clocks = mono();
    test_together();
    printf("pion_ffmpeg devices: all tests passed in %.1f s, %.1f s of it the clocks (FFmpeg %s)\n", mono() - from, mono() - clocks,
           pion_ffmpeg_version());
    return 0;
}
