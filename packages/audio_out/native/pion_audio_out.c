#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "pion_audio_out.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach_time.h>
#endif

#if defined(__APPLE__) && (!defined(TARGET_OS_IPHONE) || !TARGET_OS_IPHONE)
#define AO_MACOS 1
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#elif defined(_WIN32)
#define AO_WINDOWS 1
#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <windows.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#define AO_LINUX 1
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/time.h>
#include <time.h>
#else
#define AO_UNSUPPORTED 1
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#endif

// ---------------------------------------------------------------------------------------------
// Platform primitives: locks, condvars, atomics, monotonic clock, sleep
// ---------------------------------------------------------------------------------------------

#if defined(AO_WINDOWS)
typedef SRWLOCK ao_lock_t;
typedef CONDITION_VARIABLE ao_cond_t;
static void ao_lock_init(ao_lock_t *l) { InitializeSRWLock(l); }
static void ao_lock_free(ao_lock_t *l) { (void)l; }
static void ao_lock(ao_lock_t *l) { AcquireSRWLockExclusive(l); }
static void ao_unlock(ao_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void ao_cond_init(ao_cond_t *c) { InitializeConditionVariable(c); }
static void ao_cond_free(ao_cond_t *c) { (void)c; }
static void ao_cond_wait(ao_cond_t *c, ao_lock_t *l) { SleepConditionVariableSRW(c, l, INFINITE, 0); }
static void ao_cond_wait_ms(ao_cond_t *c, ao_lock_t *l, uint32_t ms) { SleepConditionVariableSRW(c, l, ms, 0); }
static void ao_cond_broadcast(ao_cond_t *c) { WakeAllConditionVariable(c); }
static void ao_sleep_ms(uint32_t ms) { Sleep(ms); }

typedef volatile LONG64 ao_a64_t;
typedef volatile LONG ao_a32_t;
static uint64_t a64_load(ao_a64_t *p) { return (uint64_t)InterlockedCompareExchange64(p, 0, 0); }
static void a64_store(ao_a64_t *p, uint64_t v) { InterlockedExchange64(p, (LONG64)v); }
static int a64_cas(ao_a64_t *p, uint64_t *exp, uint64_t des) {
    LONG64 got = InterlockedCompareExchange64(p, (LONG64)des, (LONG64)*exp);
    if ((uint64_t)got == *exp) {
        return 1;
    }
    *exp = (uint64_t)got;
    return 0;
}
static uint64_t a64_add(ao_a64_t *p, uint64_t v) { return (uint64_t)InterlockedExchangeAdd64(p, (LONG64)v); }
static uint64_t a64_sub(ao_a64_t *p, uint64_t v) { return (uint64_t)InterlockedExchangeAdd64(p, -(LONG64)v); }
static int32_t a32_load(ao_a32_t *p) { return (int32_t)InterlockedCompareExchange(p, 0, 0); }
static void a32_store(ao_a32_t *p, int32_t v) { InterlockedExchange(p, (LONG)v); }

static SRWLOCK g_table_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_table_cond = CONDITION_VARIABLE_INIT;
static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static LARGE_INTEGER g_qpc_freq;
static BOOL CALLBACK init_qpc_freq(PINIT_ONCE o, PVOID p, PVOID *c) {
    (void)o; (void)p; (void)c;
    QueryPerformanceFrequency(&g_qpc_freq);
    return TRUE;
}
int64_t pion_audio_out_mono_us(void) {
    InitOnceExecuteOnce(&g_qpc_once, init_qpc_freq, NULL, NULL);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_qpc_freq.QuadPart <= 0) {
        return 0;
    }
    int64_t sec = now.QuadPart / g_qpc_freq.QuadPart;
    int64_t rem = now.QuadPart % g_qpc_freq.QuadPart;
    return sec * 1000000LL + (rem * 1000000LL) / g_qpc_freq.QuadPart;
}
#else
typedef pthread_mutex_t ao_lock_t;
typedef pthread_cond_t ao_cond_t;
static void ao_lock_init(ao_lock_t *l) { pthread_mutex_init(l, NULL); }
static void ao_lock_free(ao_lock_t *l) { pthread_mutex_destroy(l); }
static void ao_lock(ao_lock_t *l) { pthread_mutex_lock(l); }
static void ao_unlock(ao_lock_t *l) { pthread_mutex_unlock(l); }
static void ao_cond_init(ao_cond_t *c) {
#if defined(__APPLE__)
    pthread_cond_init(c, NULL);
#else
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
#endif
}
static void ao_cond_free(ao_cond_t *c) { pthread_cond_destroy(c); }
static void ao_cond_wait(ao_cond_t *c, ao_lock_t *l) { pthread_cond_wait(c, l); }
static void ao_cond_wait_ms(ao_cond_t *c, ao_lock_t *l, uint32_t ms) {
#if defined(__APPLE__)
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    pthread_cond_timedwait_relative_np(c, l, &ts);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += (time_t)(ms / 1000u);
    ts.tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(c, l, &ts);
#endif
}
static void ao_cond_broadcast(ao_cond_t *c) { pthread_cond_broadcast(c); }
static void ao_sleep_ms(uint32_t ms) {
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    nanosleep(&ts, NULL);
}

typedef _Atomic uint64_t ao_a64_t;
typedef _Atomic int32_t ao_a32_t;
static uint64_t a64_load(ao_a64_t *p) { return atomic_load_explicit(p, memory_order_acquire); }
static void a64_store(ao_a64_t *p, uint64_t v) { atomic_store_explicit(p, v, memory_order_release); }
static int a64_cas(ao_a64_t *p, uint64_t *exp, uint64_t des) {
    return atomic_compare_exchange_strong_explicit(p, exp, des, memory_order_acq_rel, memory_order_acquire);
}
static uint64_t a64_add(ao_a64_t *p, uint64_t v) { return atomic_fetch_add_explicit(p, v, memory_order_acq_rel); }
static uint64_t a64_sub(ao_a64_t *p, uint64_t v) { return atomic_fetch_sub_explicit(p, v, memory_order_acq_rel); }
static int32_t a32_load(ao_a32_t *p) { return atomic_load_explicit(p, memory_order_acquire); }
static void a32_store(ao_a32_t *p, int32_t v) { atomic_store_explicit(p, v, memory_order_release); }

static pthread_mutex_t g_table_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_table_cond = PTHREAD_COND_INITIALIZER;

#if defined(__APPLE__)
static pthread_once_t g_tb_once = PTHREAD_ONCE_INIT;
static mach_timebase_info_data_t g_tb;
static void init_tb(void) { mach_timebase_info(&g_tb); }
static int64_t host_ticks_to_us(uint64_t ticks) {
    pthread_once(&g_tb_once, init_tb);
    if (g_tb.denom == 0) {
        return 0;
    }
    __uint128_t ns = ((__uint128_t)ticks * (__uint128_t)g_tb.numer) / (__uint128_t)g_tb.denom;
    return (int64_t)(ns / 1000u);
}
int64_t pion_audio_out_mono_us(void) { return host_ticks_to_us(mach_absolute_time()); }
#else
int64_t pion_audio_out_mono_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)(ts.tv_nsec / 1000L);
}
#endif
#endif

static uint32_t float_to_bits(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    return u;
}
static float bits_to_float(uint32_t u) {
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

// ---------------------------------------------------------------------------------------------
// Stream structure
// ---------------------------------------------------------------------------------------------

#define AO_MAX_SLOTS    256
#define AO_GEN_MAX      (((uint64_t)1 << 46) - 1u)
#define AO_CLOSING_BIT  ((uint64_t)1 << 16)
#define AO_INFLIGHT_MSK ((uint64_t)0xFFFFu)
#define AO_RAMP_FRAMES  256
#define AO_RUNS         512u     // power of two
#define AO_OPEN_WAIT_US 500000LL // `open` waits this long for the system's answer
#define AO_RETRY_US     1000000LL
#define AO_LOST_US      500000LL // a device that says nothing for this long is gone

typedef struct ao_stream ao_stream_t;

// Every frame handed to the device, silence too, has a number (`dev`). A run says which of them carry
// sound: device frames `dev .. dev + len` are the written frames `pos .. pos + len`. A flush leaves an
// empty run: from there on everything before `pos` is over.
typedef struct {
    ao_a64_t dev;
    ao_a64_t pos;
    ao_a64_t len;
} ao_run_t;

#if defined(AO_LINUX)
// Minimal ABI declarations for dlopen("libpulse.so.0") and dlopen("libasound.so.2").
typedef struct pa_threaded_mainloop pa_threaded_mainloop;
typedef struct pa_mainloop_api pa_mainloop_api;
typedef struct pa_context pa_context;
typedef struct pa_stream pa_stream;
typedef struct pa_operation pa_operation;
typedef struct pa_channel_map {
    uint8_t channels;
    int map[32];
} pa_channel_map;
typedef struct pa_sample_spec {
    int format;
    uint32_t rate;
    uint8_t channels;
} pa_sample_spec;
typedef struct pa_buffer_attr {
    uint32_t maxlength;
    uint32_t tlength;
    uint32_t prebuf;
    uint32_t minreq;
    uint32_t fragsize;
} pa_buffer_attr;
typedef struct pa_timing_info { // <pulse/def.h>; later versions only add to its end
    struct timeval timestamp;   // when the server read the rest, by the time of day
    int synchronized_clocks;
    uint64_t sink_usec;
    uint64_t source_usec;
    uint64_t transport_usec;
    int playing;
    int write_index_corrupt;
    int64_t write_index; // with what was written since the question
    int read_index_corrupt;
    int64_t read_index;
} pa_timing_info;
#define PA_SAMPLE_FLOAT32LE 5
#define PA_CONTEXT_NOAUTOSPAWN 1
#define PA_CONTEXT_READY 4
#define PA_CONTEXT_FAILED 5
#define PA_CONTEXT_TERMINATED 6
#define PA_STREAM_UNCONNECTED 0
#define PA_STREAM_READY 2
#define PA_STREAM_FAILED 3
#define PA_STREAM_TERMINATED 4
#define PA_STREAM_AUTO_TIMING_UPDATE 0x0008
#define PA_STREAM_ADJUST_LATENCY 0x2000
#define PA_SEEK_RELATIVE 0

typedef struct snd_pcm snd_pcm_t;
typedef unsigned long snd_pcm_uframes_t;
typedef long snd_pcm_sframes_t;
#define SND_PCM_STREAM_PLAYBACK 0
#define SND_PCM_NONBLOCK 1
#define SND_PCM_FORMAT_FLOAT_LE 14
#define SND_PCM_ACCESS_RW_INTERLEAVED 3

typedef struct ao_alsa ao_alsa_t;
#endif

struct ao_stream {
    int32_t sample_rate;
    int32_t channels;
    int32_t buffer_ms;
    int32_t kind; // PION_AUDIO_OUT_DEVICE / _FAKE / _SILENT

    // Double-sized power-of-two ring: logical capacity max_buffered, physical ring_cap >= 2 * max_buffered.
    float *ring;
    uint64_t ring_cap;
    uint64_t ring_mask;
    uint64_t max_buffered;
    ao_a64_t write_pos;
    ao_a64_t read_pos;
    ao_a64_t flush_to;

    // Writers, `flush` and `drain`. Never taken by what feeds a device.
    ao_lock_t write_lock;
    ao_cond_t space_cond;

    // Control atomics.
    ao_a32_t stop;
    ao_a32_t paused;
    ao_a32_t target_vol_bits;
    ao_a32_t no_device;
    ao_a32_t ready; // a device plays, or the silent one does
    ao_a64_t device_changes;
#if defined(PION_AUDIO_OUT_TESTING)
    ao_a32_t held; // the silent device stands still
#endif

    // Private to whoever feeds the device; there is always exactly one, and it changes only with a
    // hand-over that orders memory (a mainloop lock, a lease, a joined or not yet started callback).
    float vol;
    float vol_to;
    float vol_step;
    uint32_t vol_left;
    int started;
    int dry;
    int tail; // the last device frame carried sound, so the last run may go on
    uint64_t dev_total;
    uint64_t flush_done;
    uint64_t underruns;
    int64_t last_heard_us; // when the frame after the last one handed over is heard
    int64_t v_start_us;    // silent device: when its frame `v_frames == 0` is heard
    uint64_t v_frames;
    uint64_t fake_frames; // fake device: what it has played, and how long the machine slept
    int64_t fake_slept_us;
    int64_t fake_latency_us;

    // What `clock` reads: a sequence lock whose fields are all atomics.
    ao_a64_t clk_seq;
    ao_a64_t clk_dev0;
    ao_a64_t clk_heard;
    ao_a64_t clk_dev_end;
    ao_a64_t clk_underruns;
    ao_a64_t clk_now;
    ao_a64_t clk_runs; // runs written so far
    ao_run_t runs[AO_RUNS];
    ao_a64_t last_pos; // the greatest position given out

    // The thread that opens, watches and reopens devices, and plays the silent one between them.
    int had_device;
    int64_t retry_us; // until it tries again
    int64_t quiet_us; // since the device last said something
#if defined(AO_WINDOWS)
    HANDLE thread;
    HANDLE wake;
    void *win; // ao_win_t
#else
    int has_thread;
    pthread_t thread;
#endif

#if defined(AO_MACOS)
    AudioUnit unit;
    AudioDeviceID device;
    int listening;
    int heard_from; // the unit has asked for frames
    int64_t refresh_us;
    uint64_t seen_calls;
    ao_a32_t default_changed;
    ao_a32_t cb_active;
    ao_a64_t cb_calls;
    ao_a64_t unit_latency_us;
#elif defined(AO_LINUX)
    pa_threaded_mainloop *pa_ml;
    pa_context *pa_ctx;
    pa_stream *pa_st;
    int64_t pa_written; // bytes, as the server counts them
    int pa_on; // under the mainloop's lock: the stream takes frames, the silent device does not
    ao_a32_t pa_dead;
    ao_a32_t pa_seen; // the server answered, so what fails is not for want of one
    ao_a64_t pa_calls;
    ao_a64_t pa_answers;
    uint64_t seen_calls;
    uint64_t seen_answers;
    int64_t probe_us;
    int64_t waited_us;
    int64_t unanswered_us;
    ao_alsa_t *alsa;
    int alsa_on;
#endif
};

// ---------------------------------------------------------------------------------------------
// Handle table (16-bit slot + 47-bit generation packed atomic word)
// ---------------------------------------------------------------------------------------------

typedef struct {
    ao_a64_t state;
    uint64_t next_gen;
    ao_stream_t *stream;
} ao_slot_t;

static ao_slot_t g_slots[AO_MAX_SLOTS];

static int64_t make_handle(uint32_t idx, uint64_t gen) {
    return (int64_t)((gen << 16) | (uint64_t)(idx + 1u));
}

static int parse_handle(int64_t h, uint32_t *idx, uint64_t *gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t slot = (uint32_t)(u & 0xFFFFu);
    uint64_t g = u >> 16;
    if (slot == 0 || slot > AO_MAX_SLOTS || g == 0 || g > AO_GEN_MAX) {
        return 0;
    }
    *idx = slot - 1u;
    *gen = g;
    return 1;
}

static int32_t pin_handle(int64_t h, ao_slot_t **out_slot, ao_stream_t **out_stream) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!parse_handle(h, &idx, &gen)) {
        return PION_AUDIO_OUT_E_BAD_HANDLE;
    }
    ao_slot_t *sl = &g_slots[idx];
    uint64_t cur = a64_load(&sl->state);
    for (;;) {
        if ((cur >> 17) != gen) {
            return PION_AUDIO_OUT_E_BAD_HANDLE;
        }
        if ((cur & AO_CLOSING_BIT) != 0) {
            return PION_AUDIO_OUT_E_CLOSED;
        }
        if ((cur & AO_INFLIGHT_MSK) == AO_INFLIGHT_MSK) {
            return PION_AUDIO_OUT_E_INTERNAL;
        }
        if (a64_cas(&sl->state, &cur, cur + 1u)) {
            *out_slot = sl;
            *out_stream = sl->stream;
            return 0;
        }
    }
}

static void unpin_handle(ao_slot_t *sl) {
    uint64_t prev = a64_sub(&sl->state, 1u);
    if ((prev & AO_CLOSING_BIT) != 0 && (prev & AO_INFLIGHT_MSK) == 1u) {
        ao_lock(&g_table_lock);
        ao_cond_broadcast(&g_table_cond);
        ao_unlock(&g_table_lock);
    }
}

static int64_t publish_stream(ao_stream_t *s) {
    ao_lock(&g_table_lock);
    int64_t h = PION_AUDIO_OUT_E_TABLE_FULL;
    for (uint32_t i = 0; i < AO_MAX_SLOTS; i++) {
        ao_slot_t *sl = &g_slots[i];
        if (a64_load(&sl->state) == 0 && sl->next_gen < AO_GEN_MAX) {
            uint64_t g = ++sl->next_gen;
            sl->stream = s;
            a64_store(&sl->state, g << 17);
            h = make_handle(i, g);
            break;
        }
    }
    ao_unlock(&g_table_lock);
    return h;
}

// ---------------------------------------------------------------------------------------------
// Feeding a device: ring -> frames, volume, pause, underruns, and what is heard when
// ---------------------------------------------------------------------------------------------

static int64_t frames_to_us(const ao_stream_t *s, uint64_t frames) {
    uint64_t rate = (uint64_t)s->sample_rate;
    return (int64_t)(frames / rate * 1000000u + frames % rate * 1000000u / rate);
}

static int64_t fake_now_us(const ao_stream_t *s) { return frames_to_us(s, s->fake_frames) + s->fake_slept_us; }

static void push_run(ao_stream_t *s, uint64_t dev, uint64_t pos, uint64_t len) {
    uint64_t n = a64_load(&s->clk_runs);
    ao_run_t *r = &s->runs[n & (AO_RUNS - 1u)];
    a64_store(&r->dev, dev);
    a64_store(&r->pos, pos);
    a64_store(&r->len, len);
    a64_store(&s->clk_runs, n + 1u);
}

// Hands the next `frames` frames to a device, which plays the first of them at `heard_us`. This is the
// only way out of the ring, for every backend. No lock, no allocation, no system call.
static void ao_pull_frames(ao_stream_t *s, float *dst, uint32_t frames, int64_t heard_us) {
    uint32_t ch = (uint32_t)s->channels;
    uint64_t r = a64_load(&s->read_pos);
    uint64_t flushed = a64_load(&s->flush_to);
    int skipped = flushed != s->flush_done;
    if (skipped) {
        s->flush_done = flushed;
        r = r < flushed ? flushed : r;
        s->dry = 1; // a gap after a flush is the caller's wish, no underrun
    }
    int paused = a32_load(&s->paused) != 0;
    uint64_t w = a64_load(&s->write_pos);
    uint64_t avail = paused || w <= r ? 0 : w - r;
    uint32_t take = avail < (uint64_t)frames ? (uint32_t)avail : frames;

    float target = bits_to_float((uint32_t)a32_load(&s->target_vol_bits));
    if (!s->started) {
        s->vol = s->vol_to = target;
        s->vol_left = 0;
    } else if (target != s->vol_to) {
        s->vol_to = target;
        s->vol_step = (target - s->vol) / (float)AO_RAMP_FRAMES;
        s->vol_left = AO_RAMP_FRAMES;
    }
    for (uint32_t i = 0; i < take; i++) {
        if (s->vol_left > 0) {
            s->vol_left--;
            s->vol = s->vol_left == 0 ? s->vol_to : s->vol + s->vol_step;
        } else if (dst == NULL) {
            break;
        }
        if (dst != NULL) {
            const float *src = &s->ring[((r + i) & s->ring_mask) * ch];
            float *out = &dst[(size_t)i * ch];
            for (uint32_t c = 0; c < ch; c++) {
                // A sample that is no number would be a bang, or silence the mixer for good.
                out[c] = isfinite(src[c]) ? src[c] * s->vol : 0.0f;
            }
        }
    }
    if (dst != NULL && take < frames) {
        memset(&dst[(size_t)take * ch], 0, (size_t)(frames - take) * ch * sizeof(float));
    }
    if (take > 0) {
        s->started = 1;
        s->dry = 0;
    }
    if (take < frames && s->started && !paused && !s->dry) {
        s->dry = 1;
        s->underruns++;
    }

    uint64_t dev = s->dev_total;
    uint64_t seq = a64_load(&s->clk_seq);
    a64_store(&s->clk_seq, seq + 1u); // odd: being written
    if (skipped) {
        push_run(s, dev, r, 0);
        s->tail = 1;
    }
    if (take > 0) {
        if (s->tail) { // the run before ends exactly here, in both counts
            ao_run_t *last = &s->runs[(a64_load(&s->clk_runs) - 1u) & (AO_RUNS - 1u)];
            a64_store(&last->len, a64_load(&last->len) + take);
        } else {
            push_run(s, dev, r, take);
        }
    }
    s->tail = take == frames && (take > 0 || s->tail);
    s->dev_total = dev + frames;
    s->last_heard_us = heard_us + frames_to_us(s, frames);
    a64_store(&s->clk_dev0, dev);
    a64_store(&s->clk_heard, (uint64_t)heard_us);
    a64_store(&s->clk_dev_end, s->dev_total);
    a64_store(&s->clk_underruns, s->underruns);
    a64_store(&s->clk_now, (uint64_t)fake_now_us(s));
    a64_store(&s->clk_seq, seq + 2u);
    a64_store(&s->read_pos, r + take);
}

#if defined(AO_LINUX)
// The device says anew when the next frame it gets will be heard. Only for whoever pulls.
static void ao_next_heard(ao_stream_t *s, int64_t heard_us) {
    uint64_t seq = a64_load(&s->clk_seq);
    a64_store(&s->clk_seq, seq + 1u);
    s->last_heard_us = heard_us;
    a64_store(&s->clk_dev0, s->dev_total);
    a64_store(&s->clk_heard, (uint64_t)heard_us);
    a64_store(&s->clk_seq, seq + 2u);
}
#endif

typedef struct {
    uint64_t pos;
    uint64_t start; // the sound heard now began here: no moment before gives less
    uint64_t limit;
    uint64_t written;
    uint64_t buffered;
    uint64_t underruns;
    int64_t now_us;
    int64_t latency_us;
    int advancing;
} ao_heard_t;

// What is heard right now. Reads only atomics; tries again when a pull came in between.
static void ao_heard(ao_stream_t *s, ao_heard_t *h) {
    const int64_t rate = (int64_t)s->sample_rate;
    uint64_t end = 0;
    int last = 0;
    for (uint32_t tries = 1;; tries++) {
        if (tries % 256u == 0) {
            ao_sleep_ms(1); // whoever feeds the device was put aside in the middle of it
        }
        uint64_t seq = a64_load(&s->clk_seq);
        if ((seq & 1u) != 0) {
            continue;
        }
        uint64_t dev0 = a64_load(&s->clk_dev0);
        uint64_t dev_end = a64_load(&s->clk_dev_end);
        uint64_t runs = a64_load(&s->clk_runs);
        int64_t heard_us = (int64_t)a64_load(&s->clk_heard);
        h->underruns = a64_load(&s->clk_underruns);
        h->now_us = s->kind == PION_AUDIO_OUT_FAKE ? (int64_t)a64_load(&s->clk_now) : pion_audio_out_mono_us();
        h->latency_us = heard_us + frames_to_us(s, dev_end - dev0) - h->now_us;

        const int64_t far_us = 3600LL * 1000000LL;
        int64_t dt = h->now_us - heard_us;
        dt = dt > far_us ? far_us : dt < -far_us ? -far_us : dt;
        int64_t ahead = dt * rate + 500000;
        ahead = ahead >= 0 ? ahead / 1000000 : -((-ahead + 999999) / 1000000);
        int64_t dev = (int64_t)dev0 + ahead;
        dev = dev > (int64_t)dev_end ? (int64_t)dev_end : dev;

        h->pos = h->start = end = 0;
        h->advancing = last = 0;
        // Everything was over long ago and the device asked for nothing since: the machine slept, or
        // the device died. How far it got is not known, so the position stays where it was.
        int stale = h->latency_us < -AO_LOST_US;
        uint64_t oldest = runs > AO_RUNS ? runs - AO_RUNS : 0;
        for (uint64_t i = runs; i > oldest && dev >= 0 && !stale; i--) {
            ao_run_t *r = &s->runs[(i - 1u) & (AO_RUNS - 1u)];
            uint64_t rdev = a64_load(&r->dev);
            if (rdev > (uint64_t)dev) {
                continue;
            }
            uint64_t rpos = a64_load(&r->pos), rlen = a64_load(&r->len);
            uint64_t off = (uint64_t)dev - rdev;
            h->advancing = off < rlen;
            end = rpos + rlen;
            h->pos = h->advancing ? rpos + off : end;
            h->start = rpos;
            last = i == runs && rdev + rlen == dev_end;
            break;
        }
        if (a64_load(&s->clk_seq) == seq) {
            break;
        }
    }
    uint64_t flushed = a64_load(&s->flush_to);
    uint64_t r = a64_load(&s->read_pos);
    h->written = a64_load(&s->write_pos);
    r = r > flushed ? r : flushed;
    h->buffered = h->written > r ? h->written - r : 0;
    h->latency_us = h->latency_us < 0 ? 0 : h->latency_us;
    h->limit = last && flushed <= end && a32_load(&s->paused) == 0 ? h->written : end;

    // Never back: latencies are measured, and the next device may lie further behind.
    uint64_t top = a64_load(&s->last_pos);
    while (h->pos > top && !a64_cas(&s->last_pos, &top, h->pos)) {
    }
    if (h->pos < top) {
        if (top - h->pos > (uint64_t)rate / 200u || top >= end) {
            h->advancing = 0; // more than jitter, or before a jump: stands still until the sound is there
        }
        h->pos = top;
    }
    if (!h->advancing) {
        h->start = h->pos;
    }
    if (!h->advancing || h->limit < h->pos) {
        h->limit = h->pos;
    }
}

#if !defined(AO_UNSUPPORTED)
// ---------------------------------------------------------------------------------------------
// The silent device: takes frames in real time, `buffer_ms` ahead, like one that can be heard
// ---------------------------------------------------------------------------------------------

// Goes on where the last device stopped: what that one had taken is over at its time, heard or not.
static void silent_begin(ao_stream_t *s) {
    int64_t now = pion_audio_out_mono_us();
    s->v_start_us = s->last_heard_us > now && s->last_heard_us < now + 10000000LL ? s->last_heard_us : now;
    s->v_frames = 0;
}

static void silent_tick(ao_stream_t *s) {
#if defined(PION_AUDIO_OUT_TESTING)
    if (a32_load(&s->held) != 0) {
        return;
    }
#endif
    int64_t now = pion_audio_out_mono_us();
    int64_t ahead = (int64_t)(s->buffer_ms < 20 ? 20 : s->buffer_ms) * 1000LL;
    int64_t heard = s->v_start_us + frames_to_us(s, s->v_frames);
    if (heard < now) {
        s->v_start_us = heard = now;
        s->v_frames = 0;
    }
    int64_t frames = (now + ahead - heard) * (int64_t)s->sample_rate / 1000000LL;
    if (frames > 0) {
        ao_pull_frames(s, NULL, (uint32_t)frames, heard);
        s->v_frames += (uint64_t)frames;
    }
}

static void device_lost(ao_stream_t *s) {
    a32_store(&s->no_device, 1);
    silent_begin(s);
}

#if defined(AO_WINDOWS) || defined(AO_MACOS)
// Which speaker each channel is for, in the bit order that Windows and Core Audio share.
static uint32_t speaker_mask(int32_t channels) {
    static const uint32_t masks[8] = {0x4, 0x3, 0x7, 0x33, 0x37, 0x3F, 0x70F, 0x63F};
    return masks[channels - 1];
}
#endif

// Each system has these two. `device_step` goes one step further with opening, or looks after what
// plays, and says how it stands; `step_us` is the time since the last call, but never much, so that a
// machine that slept does not take its device for dead. Only while it plays does it wait, briefly.
#define AO_NONE    (-1) // no device for now
#define AO_TRYING  0
#define AO_PLAYING 1    // the device has asked for frames, or may at any moment
static int device_step(ao_stream_t *s, int64_t step_us);
static void device_close(ao_stream_t *s);

#if defined(AO_WINDOWS)
static DWORD WINAPI out_thread(LPVOID arg) {
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
#else
static void *out_thread(void *arg) {
#endif
    ao_stream_t *s = (ao_stream_t *)arg;
    int64_t last = pion_audio_out_mono_us();
    int64_t opening_us = 0;
    int playing = 0;
    while (a32_load(&s->stop) == 0) {
        int64_t now = pion_audio_out_mono_us();
        int64_t step = now - last;
        last = now;
        step = step < 0 ? 0 : step > 50000 ? 50000 : step;
        int state = s->kind == PION_AUDIO_OUT_SILENT ? AO_NONE : device_step(s, step);
        if (state == AO_PLAYING) {
            if (!playing) {
                playing = 1;
                if (s->had_device) {
                    a64_add(&s->device_changes, 1u);
                }
                s->had_device = 1;
                a32_store(&s->no_device, 0);
                a32_store(&s->ready, 1);
            }
            continue;
        }
        opening_us += step;
        if (playing || (a32_load(&s->ready) == 0 && (state == AO_NONE || opening_us > AO_OPEN_WAIT_US * 4 / 5))) {
            playing = 0;
            device_lost(s);
            a32_store(&s->ready, 1);
        }
        if (a32_load(&s->ready) != 0) {
            silent_tick(s);
        }
        ao_sleep_ms(5);
    }
    device_close(s);
#if defined(AO_WINDOWS)
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
    return 0;
#else
    return NULL;
#endif
}
#endif

// ---------------------------------------------------------------------------------------------
// macOS: the default output unit of Core Audio, which follows the default device by itself
// ---------------------------------------------------------------------------------------------

#if defined(AO_MACOS)
static UInt32 mac_u32(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = {sel, scope, kAudioObjectPropertyElementMain};
    UInt32 v = 0, sz = sizeof(v);
    return AudioObjectGetPropertyData(obj, &a, 0, NULL, &sz, &v) == noErr ? v : 0;
}

static AudioDeviceID mac_default_device(void) {
    return mac_u32(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal);
}

// From the moment a buffer's time stamp names (the hand-over to the hardware, so the safety offset is
// behind it) until it is heard.
static void mac_measure(ao_stream_t *s) {
    double frames = (double)mac_u32(s->device, kAudioDevicePropertyLatency, kAudioDevicePropertyScopeOutput);
    AudioObjectPropertyAddress streams = {kAudioDevicePropertyStreams, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
    AudioStreamID first = kAudioObjectUnknown;
    UInt32 sz = sizeof(first);
    if (AudioObjectGetPropertyData(s->device, &streams, 0, NULL, &sz, &first) == noErr && sz >= sizeof(first)) {
        frames += (double)mac_u32(first, kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal);
    }
    AudioObjectPropertyAddress nominal = {kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    Float64 rate = 0;
    sz = sizeof(rate);
    if (AudioObjectGetPropertyData(s->device, &nominal, 0, NULL, &sz, &rate) != noErr || !(rate > 0)) {
        rate = (Float64)s->sample_rate;
    }
    Float64 unit_s = 0; // resampling
    sz = sizeof(unit_s);
    if (AudioUnitGetProperty(s->unit, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &unit_s, &sz) != noErr ||
        !(unit_s >= 0 && unit_s < 10)) {
        unit_s = 0;
    }
    a64_store(&s->unit_latency_us, (uint64_t)((frames / rate + unit_s) * 1e6));
}

// Runs on a thread of Core Audio's: leaves everything to ours.
static OSStatus mac_default_cb(AudioObjectID obj, UInt32 n, const AudioObjectPropertyAddress *addrs, void *ctx) {
    (void)obj; (void)n; (void)addrs;
    a32_store(&((ao_stream_t *)ctx)->default_changed, 1);
    return noErr;
}

static OSStatus mac_render_cb(void *ctx, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus,
                              UInt32 frames, AudioBufferList *data) {
    (void)flags; (void)bus;
    ao_stream_t *s = (ao_stream_t *)ctx;
    float *dst = data != NULL && data->mNumberBuffers > 0 ? (float *)data->mBuffers[0].mData : NULL;
    uint32_t ch = s->channels == 1 ? 2u : (uint32_t)s->channels;
    a32_store(&s->cb_active, 1);
    if (a32_load(&s->stop) != 0) {
        if (dst != NULL) {
            memset(dst, 0, (size_t)frames * ch * sizeof(float));
        }
    } else {
        int64_t at = pion_audio_out_mono_us();
        if (ts != NULL && (ts->mFlags & kAudioTimeStampHostTimeValid) != 0) {
            int64_t host = host_ticks_to_us(ts->mHostTime);
            at = host > at ? host : at;
        }
        ao_pull_frames(s, dst, frames, at + (int64_t)a64_load(&s->unit_latency_us));
        if (dst != NULL && s->channels == 1) { // on both sides
            for (uint32_t i = frames; i > 0; i--) {
                dst[2u * i - 1u] = dst[2u * i - 2u] = dst[i - 1u];
            }
        }
        a64_add(&s->cb_calls, 1u);
    }
    a32_store(&s->cb_active, 0);
    return noErr;
}

static void mac_unit_close(ao_stream_t *s) {
    if (s->unit == NULL) {
        return;
    }
    AudioOutputUnitStop(s->unit);
    while (a32_load(&s->cb_active) != 0) {
        ao_sleep_ms(1);
    }
    AudioUnitUninitialize(s->unit);
    AudioComponentInstanceDispose(s->unit); // no callback runs after this
    s->unit = NULL;
}

static int mac_unit_open(ao_stream_t *s) {
    s->device = mac_default_device();
    if (s->device == kAudioObjectUnknown) {
        return -1;
    }
    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_DefaultOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (comp == NULL || AudioComponentInstanceNew(comp, &s->unit) != noErr) {
        s->unit = NULL;
        return -1;
    }
    UInt32 ch = s->channels == 1 ? 2u : (UInt32)s->channels;
    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = (Float64)s->sample_rate;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    fmt.mBitsPerChannel = 32;
    fmt.mChannelsPerFrame = ch;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = fmt.mBytesPerPacket = ch * (UInt32)sizeof(float);
    AURenderCallbackStruct cb = {mac_render_cb, s};
    int ok = AudioUnitSetProperty(s->unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof(fmt)) == noErr &&
             AudioUnitSetProperty(s->unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof(cb)) == noErr;
    if (ok && ch > 2) {
        AudioChannelLayout layout;
        memset(&layout, 0, sizeof(layout));
        layout.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelBitmap;
        layout.mChannelBitmap = speaker_mask(s->channels);
        // A device that cannot be told takes the channels in their order.
        (void)AudioUnitSetProperty(s->unit, kAudioUnitProperty_AudioChannelLayout, kAudioUnitScope_Input, 0, &layout, sizeof(layout));
    }
    if (ok && AudioUnitInitialize(s->unit) == noErr) {
        mac_measure(s);
        s->seen_calls = a64_load(&s->cb_calls);
        s->heard_from = 0;
        s->quiet_us = s->refresh_us = 0;
        if (AudioOutputUnitStart(s->unit) == noErr) {
            return 0;
        }
    }
    mac_unit_close(s);
    return -1;
}

static const AudioObjectPropertyAddress MAC_DEFAULT = {
    kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};

static int device_step(ao_stream_t *s, int64_t step_us) {
    if (!s->listening) {
        s->listening = AudioObjectAddPropertyListener(kAudioObjectSystemObject, &MAC_DEFAULT, mac_default_cb, s) == noErr ? 1 : -1;
    }
    int changed = a32_load(&s->default_changed);
    if (changed) {
        a32_store(&s->default_changed, 0);
    }
    if (s->unit == NULL) {
        s->retry_us -= step_us;
        if (s->retry_us > 0 && !changed) {
            return AO_NONE;
        }
        s->retry_us = AO_RETRY_US;
        return mac_unit_open(s) == 0 ? AO_PLAYING : AO_NONE;
    }
    uint64_t calls = a64_load(&s->cb_calls);
    s->quiet_us += step_us;
    if (calls != s->seen_calls) {
        s->seen_calls = calls;
        s->quiet_us = 0;
        s->heard_from = 1;
    }
    int alive = s->quiet_us < (s->heard_from ? AO_LOST_US : 3 * AO_RETRY_US); // a headset takes its time to start
    s->refresh_us += step_us;
    if (alive && (changed || s->refresh_us >= AO_RETRY_US)) {
        s->refresh_us = 0;
        AudioDeviceID dev = mac_default_device();
        if (dev == kAudioObjectUnknown) {
            alive = 0;
        } else {
            if (dev != s->device) {
                s->device = dev;
                a64_add(&s->device_changes, 1u);
            }
            mac_measure(s);
        }
    }
    if (!alive) {
        mac_unit_close(s);
        s->retry_us = AO_RETRY_US;
        return AO_NONE;
    }
    ao_sleep_ms(10);
    return AO_PLAYING;
}

static void device_close(ao_stream_t *s) {
    if (s->listening == 1) { // returns only once no callback of it runs
        AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &MAC_DEFAULT, mac_default_cb, s);
    }
    mac_unit_close(s);
}
#endif

// ---------------------------------------------------------------------------------------------
// Windows: WASAPI, shared mode, driven by events
// ---------------------------------------------------------------------------------------------

#if defined(AO_WINDOWS)
static const CLSID AO_CLSID_MMDeviceEnumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const IID AO_IID_IMMDeviceEnumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const IID AO_IID_IAudioClient = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const IID AO_IID_IAudioRenderClient = {0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
static const IID AO_IID_IMMNotificationClient = {0x7991eec9, 0x7e89, 0x4d85, {0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0}};
static const IID AO_IID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID AO_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000u
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000u
#endif
static const IID AO_IID_IAudioClock = {0xcd63314f, 0x3fba, 0x4a1b, {0x81, 0x2c, 0xef, 0x96, 0x35, 0x87, 0x28, 0xe7}};

// Knows nothing of the stream, since Windows may still call it while it is taken off the list.
typedef struct {
    IMMNotificationClient iface;
    LONG refs;
    ao_a32_t changed;
} ao_notif_t;

typedef struct {
    IMMDeviceEnumerator *en;
    ao_notif_t *notif;
    IAudioClient *client;
    IAudioRenderClient *render;
    IAudioClock *clock;
    UINT64 clock_hz;
    UINT32 size;
    uint64_t given; // frames given to this device
    REFERENCE_TIME latency;
} ao_win_t;

static HRESULT STDMETHODCALLTYPE notif_qi(IMMNotificationClient *self, REFIID riid, void **out) {
    if (out == NULL) return E_POINTER;
    if (IsEqualIID(riid, &AO_IID_IUnknown) || IsEqualIID(riid, &AO_IID_IMMNotificationClient)) {
        *out = self;
        self->lpVtbl->AddRef(self);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE notif_addref(IMMNotificationClient *self) {
    return (ULONG)InterlockedIncrement(&((ao_notif_t *)self)->refs);
}
static ULONG STDMETHODCALLTYPE notif_release(IMMNotificationClient *self) {
    LONG left = InterlockedDecrement(&((ao_notif_t *)self)->refs);
    if (left == 0) free(self);
    return (ULONG)left;
}
static HRESULT STDMETHODCALLTYPE notif_state(IMMNotificationClient *s, LPCWSTR id, DWORD st) { (void)s; (void)id; (void)st; return S_OK; }
static HRESULT STDMETHODCALLTYPE notif_added(IMMNotificationClient *s, LPCWSTR id) { (void)s; (void)id; return S_OK; }
static HRESULT STDMETHODCALLTYPE notif_removed(IMMNotificationClient *s, LPCWSTR id) { (void)s; (void)id; return S_OK; }
static HRESULT STDMETHODCALLTYPE notif_prop(IMMNotificationClient *s, LPCWSTR id, const PROPERTYKEY k) { (void)s; (void)id; (void)k; return S_OK; }
static HRESULT STDMETHODCALLTYPE notif_default(IMMNotificationClient *self, EDataFlow flow, ERole role, LPCWSTR id) {
    (void)id;
    if (flow == eRender && role == eConsole) {
        a32_store(&((ao_notif_t *)self)->changed, 1);
    }
    return S_OK;
}
static IMMNotificationClientVtbl g_notif_vtbl = {
    notif_qi, notif_addref, notif_release, notif_state, notif_added, notif_removed, notif_default, notif_prop
};

static void win_client_close(ao_win_t *w) {
    if (w->client != NULL) IAudioClient_Stop(w->client);
    if (w->clock != NULL) IAudioClock_Release(w->clock);
    if (w->render != NULL) IAudioRenderClient_Release(w->render);
    if (w->client != NULL) IAudioClient_Release(w->client);
    w->clock = NULL;
    w->render = NULL;
    w->client = NULL;
}

static int win_client_open(ao_stream_t *s, ao_win_t *w) {
    if (w->en == NULL) {
        if (FAILED(CoCreateInstance(&AO_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &AO_IID_IMMDeviceEnumerator, (void **)&w->en))) {
            w->en = NULL;
            return -1;
        }
        w->notif = calloc(1, sizeof(*w->notif));
        if (w->notif != NULL) {
            w->notif->iface.lpVtbl = &g_notif_vtbl;
            w->notif->refs = 1;
            if (FAILED(IMMDeviceEnumerator_RegisterEndpointNotificationCallback(w->en, &w->notif->iface))) {
                notif_release(&w->notif->iface);
                w->notif = NULL;
            }
        }
    }
    IMMDevice *dev = NULL;
    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(w->en, eRender, eConsole, &dev);
    if (FAILED(hr)) {
        return -1;
    }
    hr = IMMDevice_Activate(dev, &AO_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&w->client);
    IMMDevice_Release(dev);
    if (FAILED(hr)) {
        w->client = NULL;
        return -1;
    }
    WAVEFORMATEXTENSIBLE wf;
    memset(&wf, 0, sizeof(wf));
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = (WORD)s->channels;
    wf.Format.nSamplesPerSec = (DWORD)s->sample_rate;
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = (WORD)(s->channels * 4);
    wf.Format.nAvgBytesPerSec = wf.Format.nSamplesPerSec * wf.Format.nBlockAlign;
    wf.Format.cbSize = sizeof(wf) - sizeof(wf.Format);
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = speaker_mask(s->channels);
    wf.SubFormat = AO_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    hr = IAudioClient_Initialize(w->client, AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 (REFERENCE_TIME)s->buffer_ms * 10000, 0, &wf.Format, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_SetEventHandle(w->client, s->wake);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetBufferSize(w->client, &w->size);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(w->client, &AO_IID_IAudioRenderClient, (void **)&w->render);
    if (SUCCEEDED(hr)) {
        if (FAILED(IAudioClient_GetService(w->client, &AO_IID_IAudioClock, (void **)&w->clock)) ||
            FAILED(IAudioClock_GetFrequency(w->clock, &w->clock_hz)) || w->clock_hz == 0) {
            w->clock_hz = 0;
        }
        if (FAILED(IAudioClient_GetStreamLatency(w->client, &w->latency)) || w->latency < 0) {
            w->latency = 0;
        }
        w->given = 0;
        hr = IAudioClient_Start(w->client);
    }
    if (FAILED(hr)) {
        win_client_close(w);
        return -1;
    }
    return 0;
}

// When the next frame given to the device is heard, `pad` frames being still before it.
static int64_t win_heard_us(ao_stream_t *s, ao_win_t *w, UINT32 pad) {
    UINT64 pos = 0, qpc = 0;
    if (w->clock_hz != 0 && SUCCEEDED(IAudioClock_GetPosition(w->clock, &pos, &qpc)) && pos != 0) {
        int64_t played_us = (int64_t)(pos / w->clock_hz * 1000000u + pos % w->clock_hz * 1000000u / w->clock_hz);
        return (int64_t)(qpc / 10u) + frames_to_us(s, w->given) - played_us;
    }
    return pion_audio_out_mono_us() + frames_to_us(s, pad) + (int64_t)(w->latency / 10);
}

static int device_step(ao_stream_t *s, int64_t step_us) {
    ao_win_t *w = (ao_win_t *)s->win;
    if (w == NULL) {
        w = calloc(1, sizeof(*w));
        s->win = w;
        if (w == NULL) {
            return AO_NONE;
        }
    }
    int changed = w->notif != NULL && a32_load(&w->notif->changed) != 0;
    if (changed) {
        a32_store(&w->notif->changed, 0);
    }
    if (w->client != NULL && changed) { // over to the new device, with no silence in between
        win_client_close(w);
        s->quiet_us = 0;
        if (win_client_open(s, w) != 0) {
            s->retry_us = 0;
            return AO_NONE;
        }
        a64_add(&s->device_changes, 1u);
    }
    if (w->client == NULL) {
        s->retry_us -= step_us;
        if (s->retry_us > 0 && !changed) {
            return AO_NONE;
        }
        s->retry_us = AO_RETRY_US;
        s->quiet_us = 0;
        if (win_client_open(s, w) != 0) {
            return AO_NONE;
        }
    } else {
        WaitForSingleObject(s->wake, 20);
        if (a32_load(&s->stop) != 0) {
            return AO_PLAYING;
        }
    }
    UINT32 pad = 0;
    HRESULT hr = IAudioClient_GetCurrentPadding(w->client, &pad);
    s->quiet_us += step_us;
    if (SUCCEEDED(hr) && pad < w->size) {
        BYTE *buf = NULL;
        UINT32 room = w->size - pad;
        hr = IAudioRenderClient_GetBuffer(w->render, room, &buf);
        if (SUCCEEDED(hr)) {
            ao_pull_frames(s, (float *)buf, room, win_heard_us(s, w, pad));
            hr = IAudioRenderClient_ReleaseBuffer(w->render, room, 0);
            w->given += room;
            s->quiet_us = 0;
        }
    }
    if (FAILED(hr) || s->quiet_us >= AO_LOST_US + (int64_t)s->buffer_ms * 1000) {
        win_client_close(w);
        s->retry_us = 0;
        return AO_NONE;
    }
    return AO_PLAYING;
}

static void device_close(ao_stream_t *s) {
    ao_win_t *w = (ao_win_t *)s->win;
    if (w == NULL) {
        return;
    }
    win_client_close(w);
    if (w->notif != NULL) {
        IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(w->en, &w->notif->iface);
        notif_release(&w->notif->iface);
    }
    if (w->en != NULL) {
        IMMDeviceEnumerator_Release(w->en);
    }
    free(w);
    s->win = NULL;
}
#endif

// ---------------------------------------------------------------------------------------------
// Linux: libpulse (PulseAudio, PipeWire), else ALSA's `default`; both loaded at run time
// ---------------------------------------------------------------------------------------------

#if defined(AO_LINUX)
typedef struct {
    int loaded;
    int ok;
    pa_threaded_mainloop *(*ml_new)(void);
    void (*ml_free)(pa_threaded_mainloop *);
    int (*ml_start)(pa_threaded_mainloop *);
    void (*ml_stop)(pa_threaded_mainloop *);
    void (*ml_lock)(pa_threaded_mainloop *);
    void (*ml_unlock)(pa_threaded_mainloop *);
    pa_mainloop_api *(*ml_get_api)(pa_threaded_mainloop *);
    pa_context *(*ctx_new)(pa_mainloop_api *, const char *);
    void (*ctx_unref)(pa_context *);
    int (*ctx_connect)(pa_context *, const char *, int, const void *);
    void (*ctx_disconnect)(pa_context *);
    int (*ctx_get_state)(const pa_context *);
    void (*ctx_set_state_cb)(pa_context *, void (*)(pa_context *, void *), void *);
    pa_stream *(*st_new)(pa_context *, const char *, const pa_sample_spec *, const pa_channel_map *);
    void (*st_unref)(pa_stream *);
    int (*st_connect_playback)(pa_stream *, const char *, const pa_buffer_attr *, int, const void *, pa_stream *);
    int (*st_disconnect)(pa_stream *);
    int (*st_get_state)(const pa_stream *);
    void (*st_set_state_cb)(pa_stream *, void (*)(pa_stream *, void *), void *);
    void (*st_set_write_cb)(pa_stream *, void (*)(pa_stream *, size_t, void *), void *);
    void (*st_set_moved_cb)(pa_stream *, void (*)(pa_stream *, void *), void *);
    void (*st_set_started_cb)(pa_stream *, void (*)(pa_stream *, void *), void *);
    int (*st_is_suspended)(const pa_stream *);
    size_t (*st_writable_size)(const pa_stream *);
    int (*st_write)(pa_stream *, const void *, size_t, void (*)(void *), int64_t, int);
    const pa_timing_info *(*st_get_timing_info)(pa_stream *);
    pa_operation *(*st_update_timing)(pa_stream *, void (*)(pa_stream *, int, void *), void *);
    void (*op_unref)(pa_operation *);
} pa_api_t;

typedef struct {
    int loaded;
    int ok;
    int (*pcm_open)(snd_pcm_t **, const char *, int, int);
    int (*pcm_close)(snd_pcm_t *);
    int (*pcm_set_params)(snd_pcm_t *, int, int, unsigned int, unsigned int, int, unsigned int);
    int (*pcm_get_params)(snd_pcm_t *, snd_pcm_uframes_t *, snd_pcm_uframes_t *);
    snd_pcm_sframes_t (*pcm_writei)(snd_pcm_t *, const void *, snd_pcm_uframes_t);
    int (*pcm_recover)(snd_pcm_t *, int, int);
    int (*pcm_delay)(snd_pcm_t *, snd_pcm_sframes_t *);
    int (*pcm_drop)(snd_pcm_t *);
    // May be missing: what ALSA would print goes nowhere, for our own thread only.
    void *(*set_local_errors)(void (*)(const char *, int, const char *, int, const char *, va_list));
} alsa_api_t;

static pthread_mutex_t g_dl_lock = PTHREAD_MUTEX_INITIALIZER;
static pa_api_t g_pa;
static alsa_api_t g_alsa;

typedef struct {
    void **fn;
    const char *name;
} ao_sym_t;

static int load_syms(const char *file, const ao_sym_t *syms, size_t n) {
    void *lib = dlopen(file, RTLD_NOW | RTLD_LOCAL); // stays loaded
    if (lib == NULL) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        *syms[i].fn = dlsym(lib, syms[i].name);
        if (*syms[i].fn == NULL) {
            return 0;
        }
    }
    return 1;
}

#define SYM(field, name) {(void **)&field, name}

static int load_pa(void) {
    const ao_sym_t syms[] = {
        SYM(g_pa.ml_new, "pa_threaded_mainloop_new"),
        SYM(g_pa.ml_free, "pa_threaded_mainloop_free"),
        SYM(g_pa.ml_start, "pa_threaded_mainloop_start"),
        SYM(g_pa.ml_stop, "pa_threaded_mainloop_stop"),
        SYM(g_pa.ml_lock, "pa_threaded_mainloop_lock"),
        SYM(g_pa.ml_unlock, "pa_threaded_mainloop_unlock"),
        SYM(g_pa.ml_get_api, "pa_threaded_mainloop_get_api"),
        SYM(g_pa.ctx_new, "pa_context_new"),
        SYM(g_pa.ctx_unref, "pa_context_unref"),
        SYM(g_pa.ctx_connect, "pa_context_connect"),
        SYM(g_pa.ctx_disconnect, "pa_context_disconnect"),
        SYM(g_pa.ctx_get_state, "pa_context_get_state"),
        SYM(g_pa.ctx_set_state_cb, "pa_context_set_state_callback"),
        SYM(g_pa.st_new, "pa_stream_new"),
        SYM(g_pa.st_unref, "pa_stream_unref"),
        SYM(g_pa.st_connect_playback, "pa_stream_connect_playback"),
        SYM(g_pa.st_disconnect, "pa_stream_disconnect"),
        SYM(g_pa.st_get_state, "pa_stream_get_state"),
        SYM(g_pa.st_set_state_cb, "pa_stream_set_state_callback"),
        SYM(g_pa.st_set_write_cb, "pa_stream_set_write_callback"),
        SYM(g_pa.st_set_moved_cb, "pa_stream_set_moved_callback"),
        SYM(g_pa.st_set_started_cb, "pa_stream_set_started_callback"),
        SYM(g_pa.st_is_suspended, "pa_stream_is_suspended"),
        SYM(g_pa.st_writable_size, "pa_stream_writable_size"),
        SYM(g_pa.st_write, "pa_stream_write"),
        SYM(g_pa.st_get_timing_info, "pa_stream_get_timing_info"),
        SYM(g_pa.st_update_timing, "pa_stream_update_timing_info"),
        SYM(g_pa.op_unref, "pa_operation_unref"),
    };
    pthread_mutex_lock(&g_dl_lock);
    if (!g_pa.loaded) {
        g_pa.loaded = 1;
        g_pa.ok = load_syms("libpulse.so.0", syms, sizeof(syms) / sizeof(syms[0]));
    }
    int ok = g_pa.ok;
    pthread_mutex_unlock(&g_dl_lock);
    return ok;
}

static int load_alsa(void) {
    const ao_sym_t syms[] = {
        SYM(g_alsa.pcm_open, "snd_pcm_open"),
        SYM(g_alsa.pcm_close, "snd_pcm_close"),
        SYM(g_alsa.pcm_set_params, "snd_pcm_set_params"),
        SYM(g_alsa.pcm_get_params, "snd_pcm_get_params"),
        SYM(g_alsa.pcm_writei, "snd_pcm_writei"),
        SYM(g_alsa.pcm_recover, "snd_pcm_recover"),
        SYM(g_alsa.pcm_delay, "snd_pcm_delay"),
        SYM(g_alsa.pcm_drop, "snd_pcm_drop"),
    };
    const ao_sym_t quiet = SYM(g_alsa.set_local_errors, "snd_lib_error_set_local");
    pthread_mutex_lock(&g_dl_lock);
    if (!g_alsa.loaded) {
        g_alsa.loaded = 1;
        g_alsa.ok = load_syms("libasound.so.2", syms, sizeof(syms) / sizeof(syms[0]));
        if (g_alsa.ok) {
            (void)load_syms("libasound.so.2", &quiet, 1);
        }
    }
    int ok = g_alsa.ok;
    pthread_mutex_unlock(&g_dl_lock);
    return ok;
}

// --- PulseAudio. Its callbacks run on the mainloop's thread, with the mainloop's lock held.

#if defined(PION_AUDIO_OUT_TESTING)
static ao_a64_t g_test_pulse_answers;
static ao_a64_t g_test_pulse_miscounts;
#endif

// A server that ran dry says when it plays again (`pulse_started_cb`). Until then nobody knows: the
// position stands still, but not for longer than this.
static int64_t pulse_wait_us(const ao_stream_t *s) { return (s->buffer_ms < 100 ? s->buffer_ms : 100) * 1000LL; }

// When the next frame we write will be heard, by what the server said last: when it looked, what was
// queued before that frame, and how late the device is. `pa_stream_get_latency` would not do. It takes the
// time our question was under way for time in which we were heard, so while the server is held up we would
// seem to be heard at once, and it never takes that back, with or without interpolation.
static int pulse_next_us(ao_stream_t *s, int64_t *us) {
    const pa_timing_info *t = g_pa.st_get_timing_info(s->pa_st);
    if (t == NULL || t->write_index_corrupt || t->read_index_corrupt) {
        return -1;
    }
    struct timespec day;
    clock_gettime(CLOCK_REALTIME, &day);
    int64_t now = pion_audio_out_mono_us();
    int64_t age = ((int64_t)day.tv_sec - (int64_t)t->timestamp.tv_sec) * 1000000LL + day.tv_nsec / 1000 -
                  (int64_t)t->timestamp.tv_usec;
    if (age < 0 || age > 2000000LL) {
        return -1; // somebody set the time of day meanwhile
    }
    int64_t queued = (t->write_index - t->read_index) / (int64_t)((size_t)s->channels * sizeof(float));
    *us = now - age + frames_to_us(s, queued > 0 ? (uint64_t)queued : 0u) + (int64_t)t->sink_usec;
    if (!t->playing && queued > 0) {
        *us += pulse_wait_us(s);
    }
    return 0;
}

static void pulse_timing_cb(pa_stream *st, int ok, void *u) {
    (void)st;
    ao_stream_t *s = (ao_stream_t *)u;
    int64_t next = 0;
    a64_add(&s->pa_answers, 1u);
#if defined(PION_AUDIO_OUT_TESTING)
    const pa_timing_info *t = ok ? g_pa.st_get_timing_info(s->pa_st) : NULL;
    if (t != NULL && !t->write_index_corrupt) {
        a64_add(&g_test_pulse_answers, 1u);
        a64_add(&g_test_pulse_miscounts, t->write_index != s->pa_written ? 1u : 0u);
    }
#endif
    if (ok && s->pa_on && pulse_next_us(s, &next) == 0) {
        int64_t off = next - s->last_heard_us;
        // Small differences are the measuring's own; a large one is a gap, or another device.
        ao_next_heard(s, off > 5000 || off < -5000 ? next : s->last_heard_us + off / 8);
    }
}

static void pulse_ask(ao_stream_t *s) {
    pa_operation *op = g_pa.st_update_timing(s->pa_st, pulse_timing_cb, s);
    if (op != NULL) {
        g_pa.op_unref(op);
    }
}

// What we write is heard behind what we wrote before; the answer to the question at the end corrects that.
static void pulse_feed(ao_stream_t *s, size_t nbytes) {
    float buf[4096];
    size_t frame = (size_t)s->channels * sizeof(float);
    uint32_t most = 4096u / (uint32_t)s->channels;
    uint64_t left = nbytes / frame;
    int64_t now = pion_audio_out_mono_us();
    int64_t heard = s->last_heard_us > now ? s->last_heard_us : now + pulse_wait_us(s);
    uint64_t given = 0;
    while (left > 0 && a32_load(&s->stop) == 0) {
        uint32_t n = left > most ? most : (uint32_t)left;
        ao_pull_frames(s, buf, n, heard + frames_to_us(s, given));
        if (g_pa.st_write(s->pa_st, buf, n * frame, NULL, 0, PA_SEEK_RELATIVE) < 0) {
            a32_store(&s->pa_dead, 1);
            return;
        }
        s->pa_written += (int64_t)(n * frame);
        given += n;
        left -= n;
    }
    pulse_ask(s);
}

static void pulse_write_cb(pa_stream *st, size_t nbytes, void *u) {
    (void)st;
    ao_stream_t *s = (ao_stream_t *)u;
    a64_add(&s->pa_calls, 1u);
    if (s->pa_on && a32_load(&s->pa_dead) == 0) {
        pulse_feed(s, nbytes);
    }
}

static void pulse_started_cb(pa_stream *st, void *u) {
    (void)st;
    ao_stream_t *s = (ao_stream_t *)u;
    if (s->pa_on) {
        pulse_ask(s);
    }
}

static void pulse_moved_cb(pa_stream *st, void *u) {
    (void)st;
    ao_stream_t *s = (ao_stream_t *)u;
    if (s->pa_on) {
        a64_add(&s->device_changes, 1u);
    }
}

static void pulse_stream_cb(pa_stream *st, void *u) {
    int state = g_pa.st_get_state(st);
    if (state == PA_STREAM_FAILED || state == PA_STREAM_TERMINATED) {
        a32_store(&((ao_stream_t *)u)->pa_dead, 1);
    }
}

static int pulse_new_stream(ao_stream_t *s) {
    // PA_CHANNEL_POSITION_*: 0 mono, 1 2 front left right, 3 centre, 4 rear centre, 5 6 rear, 7 LFE, 10 11 side
    static const int8_t maps[8][8] = {
        {0}, {1, 2}, {1, 2, 3}, {1, 2, 5, 6}, {1, 2, 3, 5, 6},
        {1, 2, 3, 7, 5, 6}, {1, 2, 3, 7, 4, 10, 11}, {1, 2, 3, 7, 5, 6, 10, 11},
    };
    pa_channel_map map;
    memset(&map, 0, sizeof(map));
    map.channels = (uint8_t)s->channels;
    for (int32_t i = 0; i < s->channels; i++) {
        map.map[i] = maps[s->channels - 1][i];
    }
    pa_sample_spec spec = {PA_SAMPLE_FLOAT32LE, (uint32_t)s->sample_rate, (uint8_t)s->channels};
    s->pa_written = 0;
    s->pa_st = g_pa.st_new(s->pa_ctx, "playback", &spec, &map);
    if (s->pa_st == NULL) {
        return -1;
    }
    g_pa.st_set_state_cb(s->pa_st, pulse_stream_cb, s);
    g_pa.st_set_write_cb(s->pa_st, pulse_write_cb, s);
    g_pa.st_set_moved_cb(s->pa_st, pulse_moved_cb, s);
    g_pa.st_set_started_cb(s->pa_st, pulse_started_cb, s);
    uint32_t want = (uint32_t)((int64_t)s->sample_rate * s->buffer_ms / 1000) * (uint32_t)s->channels * 4u;
    pa_buffer_attr attr = {(uint32_t)-1, want, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1};
    return g_pa.st_connect_playback(s->pa_st, NULL, &attr,
                                    PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE,
                                    NULL, NULL);
}

static void pulse_context_cb(pa_context *c, void *u) {
    ao_stream_t *s = (ao_stream_t *)u;
    int state = g_pa.ctx_get_state(c);
    if (state == PA_CONTEXT_READY) {
        a32_store(&s->pa_seen, 1);
        if (s->pa_st == NULL && pulse_new_stream(s) < 0) {
            a32_store(&s->pa_dead, 1);
        }
    } else if (state == PA_CONTEXT_FAILED || state == PA_CONTEXT_TERMINATED) {
        a32_store(&s->pa_dead, 1);
    }
}

static void pulse_close(ao_stream_t *s) {
    if (s->pa_ml == NULL) {
        return;
    }
    g_pa.ml_lock(s->pa_ml);
    s->pa_on = 0;
    if (s->pa_st != NULL) {
        g_pa.st_set_state_cb(s->pa_st, NULL, NULL);
        g_pa.st_set_write_cb(s->pa_st, NULL, NULL);
        g_pa.st_set_moved_cb(s->pa_st, NULL, NULL);
        g_pa.st_set_started_cb(s->pa_st, NULL, NULL);
        g_pa.st_disconnect(s->pa_st);
        g_pa.st_unref(s->pa_st);
        s->pa_st = NULL;
    }
    if (s->pa_ctx != NULL) {
        g_pa.ctx_set_state_cb(s->pa_ctx, NULL, NULL);
        g_pa.ctx_disconnect(s->pa_ctx);
        g_pa.ctx_unref(s->pa_ctx);
        s->pa_ctx = NULL;
    }
    g_pa.ml_unlock(s->pa_ml);
    g_pa.ml_stop(s->pa_ml); // joins its thread, which waits for nobody
    g_pa.ml_free(s->pa_ml);
    s->pa_ml = NULL;
}

static int pulse_open(ao_stream_t *s) {
    if (!load_pa() || (s->pa_ml = g_pa.ml_new()) == NULL) {
        return -1;
    }
    a32_store(&s->pa_dead, 0);
    a32_store(&s->pa_seen, 0);
    s->waited_us = 0;
    s->quiet_us = 0;
    s->probe_us = 0;
    s->unanswered_us = 0;
    s->pa_ctx = g_pa.ctx_new(g_pa.ml_get_api(s->pa_ml), "pion_audio_out");
    if (s->pa_ctx != NULL) {
        g_pa.ctx_set_state_cb(s->pa_ctx, pulse_context_cb, s);
        // A server that somebody stopped is not started again by a player.
        if (g_pa.ctx_connect(s->pa_ctx, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) >= 0 && g_pa.ml_start(s->pa_ml) >= 0) {
            return 0;
        }
    }
    pulse_close(s);
    return -1;
}

// Takes over from the silent device once the server has said how late it is.
static int pulse_take_over(ao_stream_t *s) {
    int64_t next = 0;
    g_pa.ml_lock(s->pa_ml);
    if (s->pa_st != NULL && g_pa.st_get_state(s->pa_st) == PA_STREAM_READY && g_pa.st_is_suspended(s->pa_st) == 0 &&
        pulse_next_us(s, &next) == 0) {
        size_t room = g_pa.st_writable_size(s->pa_st);
        s->pa_on = 1;
        s->last_heard_us = next;
        if (room != (size_t)-1) {
            pulse_feed(s, room);
        }
    }
    int on = s->pa_on;
    g_pa.ml_unlock(s->pa_ml);
    s->seen_calls = a64_load(&s->pa_calls);
    s->seen_answers = a64_load(&s->pa_answers);
    return on;
}

// An idle device may ask for nothing for seconds, so a quiet server is asked whether it still lives.
static int pulse_alive(ao_stream_t *s, int64_t step_us) {
    if (a32_load(&s->pa_dead) != 0) {
        return 0;
    }
    uint64_t calls = a64_load(&s->pa_calls), answers = a64_load(&s->pa_answers);
    s->quiet_us += step_us;
    s->probe_us += step_us;
    if (calls != s->seen_calls) {
        s->seen_calls = calls;
        s->quiet_us = s->unanswered_us = 0;
    }
    if (answers != s->seen_answers) {
        s->seen_answers = answers;
        s->unanswered_us = 0;
    } else if (s->quiet_us > 0) {
        s->unanswered_us += step_us;
    }
    if (s->probe_us >= AO_LOST_US / 4) {
        s->probe_us = 0;
        g_pa.ml_lock(s->pa_ml);
        pulse_ask(s);
        g_pa.ml_unlock(s->pa_ml);
    }
    return s->unanswered_us < AO_LOST_US && s->quiet_us < 3000000LL + (int64_t)s->buffer_ms * 1000;
}

// --- ALSA. Any call may block for ever when `default` leads to a server that is frozen, so a thread of
// its own makes them. It touches the stream only while it holds the lease, never during such a call.

#define AO_LEASE_NONE    0 // not yet
#define AO_LEASE_FREE    1
#define AO_LEASE_HELD    2 // the thread is in the stream
#define AO_LEASE_REVOKED 3
#define AO_ALSA_OPENING  0
#define AO_ALSA_OPEN     1
#define AO_ALSA_DEAD     2

struct ao_alsa {
    ao_a32_t lease;
    ao_a32_t state;
    ao_a64_t writes;
    ao_stream_t *s; // only under the lease
    int32_t rate;
    int32_t channels;
    int32_t buffer_ms;
    uint64_t seen;
    int left;      // under g_alsa_lock: nobody waits for the thread any more
    int gone;      // under g_alsa_lock: the thread is through
};

static pthread_mutex_t g_alsa_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_alsa_stuck; // threads left behind; while there is one, no other is started

static void alsa_quiet(const char *file, int line, const char *fn, int err, const char *fmt, va_list ap) {
    (void)file; (void)line; (void)fn; (void)err; (void)fmt; (void)ap;
}

static int lease_cas(ao_alsa_t *a, int32_t from, int32_t to) {
    return atomic_compare_exchange_strong(&a->lease, &from, to);
}

// ALSA's own order has the centre and LFE behind the rear pair. It has none for 7, which go as they are.
static void alsa_order(float *buf, uint32_t frames, int32_t channels) {
    if (channels != 5 && channels != 6 && channels != 8) {
        return;
    }
    for (uint32_t i = 0; i < frames; i++, buf += channels) {
        if (channels == 5) {
            float c = buf[2];
            buf[2] = buf[3];
            buf[3] = buf[4];
            buf[4] = c;
        } else {
            float c = buf[2], lfe = buf[3];
            buf[2] = buf[4];
            buf[3] = buf[5];
            buf[4] = c;
            buf[5] = lfe;
        }
    }
}

static void alsa_play(ao_alsa_t *a, snd_pcm_t *pcm, float *buf, uint32_t chunk) {
    snd_pcm_uframes_t size = 0, period = 0;
    if (g_alsa.pcm_get_params(pcm, &size, &period) < 0) {
        return;
    }
    // A device without a clock of its own (`null`) takes everything at once: never let one run more than
    // a hundredth faster than time, beyond what its buffer holds.
    const double most_us = (double)(size + period + chunk) * 1e6 / a->rate;
    double ahead_us = 0;
    int64_t last = pion_audio_out_mono_us();
    for (;;) {
        snd_pcm_sframes_t delay = 0;
        if (g_alsa.pcm_delay(pcm, &delay) < 0 || delay < 0) {
            delay = 0;
        }
        int64_t now = pion_audio_out_mono_us();
        if (!lease_cas(a, AO_LEASE_FREE, AO_LEASE_HELD)) {
            return;
        }
        ao_pull_frames(a->s, buf, chunk, now + (int64_t)delay * 1000000LL / a->rate);
        a32_store(&a->lease, AO_LEASE_FREE);
        alsa_order(buf, chunk, a->channels);

        uint32_t done = 0;
        for (int fails = 0; done < chunk;) {
            snd_pcm_sframes_t n = g_alsa.pcm_writei(pcm, &buf[(size_t)done * (size_t)a->channels], chunk - done);
            if (n > 0) {
                done += (uint32_t)n;
                fails = 0;
            } else if (++fails > 5 || (n < 0 && g_alsa.pcm_recover(pcm, (int)n, 1) < 0)) {
                return;
            }
            if (a32_load(&a->lease) == AO_LEASE_REVOKED) {
                return;
            }
        }
        a64_add(&a->writes, 1u);
        now = pion_audio_out_mono_us();
        ahead_us -= (double)(now - last) * 1.01;
        last = now;
        ahead_us = (ahead_us < 0 ? 0 : ahead_us) + (double)chunk * 1e6 / a->rate;
        if (ahead_us > most_us) {
            ao_sleep_ms((uint32_t)((ahead_us - most_us) / 1000.0) + 1u);
        }
    }
}

static void *alsa_thread(void *arg) {
    ao_alsa_t *a = (ao_alsa_t *)arg;
    if (g_alsa.set_local_errors != NULL) {
        g_alsa.set_local_errors(alsa_quiet);
    }
    uint32_t chunk = (uint32_t)a->rate / 100u;
    float *buf = malloc((size_t)chunk * (size_t)a->channels * sizeof(float));
    snd_pcm_t *pcm = NULL;
    if (buf != NULL && g_alsa.pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) >= 0) {
        if (g_alsa.pcm_set_params(pcm, SND_PCM_FORMAT_FLOAT_LE, SND_PCM_ACCESS_RW_INTERLEAVED, (unsigned int)a->channels,
                                  (unsigned int)a->rate, 1, (unsigned int)a->buffer_ms * 1000u) >= 0) {
            a32_store(&a->state, AO_ALSA_OPEN);
            while (a32_load(&a->lease) == AO_LEASE_NONE) {
                ao_sleep_ms(2);
            }
            alsa_play(a, pcm, buf, chunk);
        }
        a32_store(&a->state, AO_ALSA_DEAD);
        g_alsa.pcm_drop(pcm);
        g_alsa.pcm_close(pcm);
    }
    a32_store(&a->state, AO_ALSA_DEAD);
    free(buf);
    pthread_mutex_lock(&g_alsa_lock);
    a->gone = 1;
    int left = a->left;
    g_alsa_stuck -= left;
    pthread_mutex_unlock(&g_alsa_lock);
    if (left) {
        free(a);
    }
    return NULL;
}

static int alsa_open(ao_stream_t *s) {
    pthread_mutex_lock(&g_alsa_lock);
    int stuck = g_alsa_stuck;
    pthread_mutex_unlock(&g_alsa_lock);
    if (stuck > 0 || !load_alsa()) {
        return -1;
    }
    ao_alsa_t *a = calloc(1, sizeof(*a));
    if (a == NULL) {
        return -1;
    }
    a->s = s;
    a->rate = s->sample_rate;
    a->channels = s->channels;
    a->buffer_ms = s->buffer_ms;
    pthread_t t;
    if (pthread_create(&t, NULL, alsa_thread, a) != 0) {
        free(a);
        return -1;
    }
    pthread_detach(t);
    s->alsa = a;
    s->alsa_on = 0;
    s->quiet_us = 0;
    return 0;
}

static void alsa_close(ao_stream_t *s) {
    ao_alsa_t *a = s->alsa;
    if (a == NULL) {
        return;
    }
    while (!lease_cas(a, AO_LEASE_NONE, AO_LEASE_REVOKED) && !lease_cas(a, AO_LEASE_FREE, AO_LEASE_REVOKED)) {
        ao_sleep_ms(1); // it is in the stream, which takes no time
    }
    s->alsa = NULL;
    s->alsa_on = 0;
    // Normally the sound ends within a buffer; a thread that is stuck ends whenever ALSA lets it.
    for (int waits = 0;; waits++) {
        pthread_mutex_lock(&g_alsa_lock);
        int gone = a->gone;
        if (!gone && waits >= 250) {
            a->left = 1;
            g_alsa_stuck++;
        }
        pthread_mutex_unlock(&g_alsa_lock);
        if (gone) {
            free(a);
            return;
        }
        if (waits >= 250) {
            return;
        }
        ao_sleep_ms(1);
    }
}

static int device_step(ao_stream_t *s, int64_t step_us) {
    if (s->pa_ml != NULL) {
        if (s->pa_on) {
            if (pulse_alive(s, step_us)) {
                ao_sleep_ms(10);
                return AO_PLAYING;
            }
            pulse_close(s);
            s->retry_us = 0;
            return AO_NONE;
        }
        s->waited_us += step_us;
        if (a32_load(&s->pa_dead) == 0 && s->waited_us < 5 * AO_RETRY_US) {
            return pulse_take_over(s) ? AO_PLAYING : AO_TRYING;
        }
        int refused = a32_load(&s->pa_dead) != 0 && a32_load(&s->pa_seen) == 0;
        pulse_close(s);
        s->retry_us = AO_RETRY_US;
        return refused && alsa_open(s) == 0 ? AO_TRYING : AO_NONE;
    }
    if (s->alsa != NULL) {
        int state = a32_load(&s->alsa->state);
        uint64_t writes = a64_load(&s->alsa->writes);
        s->quiet_us = writes != s->alsa->seen ? 0 : s->quiet_us + step_us;
        s->alsa->seen = writes;
        // An idle device behind `pulse` may take nothing for seconds; one that is gone says so at once.
        int64_t most_us = s->alsa_on ? 3000000LL + (int64_t)s->buffer_ms * 1000 : 5 * AO_RETRY_US;
        if (state == AO_ALSA_DEAD || s->quiet_us > most_us) {
            s->retry_us = s->alsa_on ? 0 : AO_RETRY_US;
            alsa_close(s);
            return AO_NONE;
        }
        if (state == AO_ALSA_OPENING) {
            return AO_TRYING;
        }
        if (!s->alsa_on) {
            s->alsa_on = 1;
            s->quiet_us = 0;
            a32_store(&s->alsa->lease, AO_LEASE_FREE);
        }
        ao_sleep_ms(10);
        return AO_PLAYING;
    }
    s->retry_us -= step_us;
    if (s->retry_us > 0) {
        return AO_NONE;
    }
    s->retry_us = AO_RETRY_US;
    return pulse_open(s) == 0 || alsa_open(s) == 0 ? AO_TRYING : AO_NONE;
}

static void device_close(ao_stream_t *s) {
    pulse_close(s);
    alsa_close(s);
}
#endif

// ---------------------------------------------------------------------------------------------
// Public C API
// ---------------------------------------------------------------------------------------------

const char *pion_audio_out_backend(void) {
#if defined(AO_MACOS)
    return "coreaudio";
#elif defined(AO_WINDOWS)
    return "wasapi";
#elif defined(AO_LINUX)
    return "pulse+alsa";
#else
    return "none";
#endif
}

// Ends the thread first: after this no sound of the stream is on its way.
static void stream_free(ao_stream_t *s) {
    a32_store(&s->stop, 1);
#if defined(AO_WINDOWS)
    if (s->thread != NULL) {
        SetEvent(s->wake);
        WaitForSingleObject(s->thread, INFINITE);
        CloseHandle(s->thread);
    }
    if (s->wake != NULL) {
        CloseHandle(s->wake);
    }
#else
    if (s->has_thread) {
        pthread_join(s->thread, NULL);
    }
#endif
    ao_cond_free(&s->space_cond);
    ao_lock_free(&s->write_lock);
    free(s->ring);
    free(s);
}

static int start_thread(ao_stream_t *s) {
#if defined(AO_UNSUPPORTED)
    (void)s;
    return PION_AUDIO_OUT_E_UNSUPPORTED;
#else
#if defined(AO_WINDOWS)
    s->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    s->thread = s->wake != NULL ? CreateThread(NULL, 0, out_thread, s, 0, NULL) : NULL;
    if (s->thread == NULL) {
        return PION_AUDIO_OUT_E_INTERNAL;
    }
#else
    if (pthread_create(&s->thread, NULL, out_thread, s) != 0) {
        return PION_AUDIO_OUT_E_INTERNAL;
    }
    s->has_thread = 1;
#endif
    int64_t end = pion_audio_out_mono_us() + AO_OPEN_WAIT_US;
    while (a32_load(&s->ready) == 0 && pion_audio_out_mono_us() < end) {
        ao_sleep_ms(2);
    }
    return 0;
#endif
}

int64_t pion_audio_out_open(int32_t sample_rate, int32_t channels, int32_t buffer_ms, int32_t kind) {
    if (sample_rate < PION_AUDIO_OUT_MIN_RATE || sample_rate > PION_AUDIO_OUT_MAX_RATE ||
        channels < 1 || channels > PION_AUDIO_OUT_MAX_CHANNELS ||
        buffer_ms < PION_AUDIO_OUT_MIN_BUFFER_MS || buffer_ms > PION_AUDIO_OUT_MAX_BUFFER_MS ||
        kind < PION_AUDIO_OUT_DEVICE || kind > PION_AUDIO_OUT_SILENT) {
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
#if defined(AO_UNSUPPORTED)
    if (kind != PION_AUDIO_OUT_FAKE) {
        return PION_AUDIO_OUT_E_UNSUPPORTED;
    }
#endif
    ao_stream_t *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return PION_AUDIO_OUT_E_NOMEM;
    }
    s->sample_rate = sample_rate;
    s->channels = channels;
    s->buffer_ms = buffer_ms;
    s->kind = kind;
    a32_store(&s->target_vol_bits, (int32_t)float_to_bits(1.0f));

    // Holds four device buffers, at least 200 ms. The memory is twice that, so that right after a
    // `flush` there is room beside what a callback may still be reading.
    int64_t hold_ms = (int64_t)buffer_ms * 4 < 200 ? 200 : (int64_t)buffer_ms * 4;
    s->max_buffered = (uint64_t)((int64_t)sample_rate * hold_ms / 1000);
    s->ring_cap = 1;
    while (s->ring_cap < s->max_buffered * 2u) {
        s->ring_cap <<= 1;
    }
    s->ring_mask = s->ring_cap - 1u;
    s->ring = calloc((size_t)s->ring_cap * (size_t)channels, sizeof(float));
    if (s->ring == NULL) {
        free(s);
        return PION_AUDIO_OUT_E_NOMEM;
    }
    ao_lock_init(&s->write_lock);
    ao_cond_init(&s->space_cond);
    a64_store(&s->clk_heard, kind == PION_AUDIO_OUT_FAKE ? 0 : (uint64_t)pion_audio_out_mono_us());

    int rc = kind == PION_AUDIO_OUT_FAKE ? 0 : start_thread(s);
    int64_t h = rc < 0 ? rc : publish_stream(s);
    if (h < 0) {
        stream_free(s);
    }
    return h;
}

static uint64_t ring_space(ao_stream_t *s, uint64_t w) {
    uint64_t r = a64_load(&s->read_pos);
    uint64_t flushed = a64_load(&s->flush_to);
    if (flushed > r && s->kind == PION_AUDIO_OUT_FAKE) {
        a64_store(&s->read_pos, flushed); // nothing reads while we hold the lock
        r = flushed;
    }
    uint64_t from = r > flushed ? r : flushed;
    uint64_t held = w > from ? w - from : 0;
    uint64_t space = s->max_buffered > held ? s->max_buffered - held : 0;
    uint64_t behind = s->ring_cap - (w > r ? w - r : 0); // not yet read, or being read
    return space < behind ? space : behind;
}

static void ring_put(ao_stream_t *s, uint64_t at, const float *f32, const int16_t *i16, uint64_t n) {
    size_t ch = (size_t)s->channels;
    uint64_t pos = at & s->ring_mask;
    size_t first = (size_t)(n < s->ring_cap - pos ? n : s->ring_cap - pos) * ch;
    size_t all = (size_t)n * ch;
    if (f32 != NULL) {
        memcpy(&s->ring[pos * ch], f32, first * sizeof(float));
        memcpy(s->ring, &f32[first], (all - first) * sizeof(float));
        return;
    }
    for (size_t i = 0; i < all; i++) {
        float *dst = i < first ? &s->ring[pos * ch + i] : &s->ring[i - first];
        *dst = (float)i16[i] / 32768.0f;
    }
}

// Whoever feeds the device takes no lock and wakes nobody, so those who wait look by themselves.
static int wait_a_little(ao_stream_t *s, int64_t deadline) {
    int64_t left = deadline - pion_audio_out_mono_us();
    if (left <= 0) {
        return 0;
    }
    ao_cond_wait_ms(&s->space_cond, &s->write_lock, left >= 5000 ? 5u : (uint32_t)(left / 1000) + 1u);
    return 1;
}

static int32_t write_pcm(int64_t h, const float *f32, const int16_t *i16, int64_t frames, int32_t timeout_ms) {
    if (frames < 0 || frames > INT32_MAX || (frames > 0 && f32 == NULL && i16 == NULL) ||
        timeout_ms < 0 || timeout_ms > PION_AUDIO_OUT_MAX_TIMEOUT_MS) {
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    int32_t rc = pin_handle(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    int64_t deadline = pion_audio_out_mono_us() + (int64_t)timeout_ms * 1000;
    ao_lock(&s->write_lock);
    while (frames > 0) {
        if ((a64_load(&sl->state) & AO_CLOSING_BIT) != 0) {
            rc = PION_AUDIO_OUT_E_CLOSED;
            break;
        }
        uint64_t w = a64_load(&s->write_pos);
        uint64_t n = ring_space(s, w);
        if (n > 0) {
            n = n < (uint64_t)frames ? n : (uint64_t)frames;
            ring_put(s, w, f32, i16, n);
            a64_store(&s->write_pos, w + n);
            rc = (int32_t)n;
            break;
        }
        if (timeout_ms == 0 || !wait_a_little(s, deadline)) {
            break;
        }
    }
    ao_unlock(&s->write_lock);
    unpin_handle(sl);
    return rc;
}

int32_t pion_audio_out_write_f32(int64_t h, const float *pcm, int64_t frames, int32_t timeout_ms) {
    return write_pcm(h, pcm, NULL, frames, timeout_ms);
}

int32_t pion_audio_out_write_i16(int64_t h, const int16_t *pcm, int64_t frames, int32_t timeout_ms) {
    return write_pcm(h, NULL, pcm, frames, timeout_ms);
}

int32_t pion_audio_out_drain(int64_t h, int32_t timeout_ms) {
    if (timeout_ms < 0 || timeout_ms > PION_AUDIO_OUT_MAX_TIMEOUT_MS) {
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    int32_t rc = pin_handle(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    int64_t deadline = pion_audio_out_mono_us() + (int64_t)timeout_ms * 1000;
    ao_lock(&s->write_lock);
    uint64_t all = a64_load(&s->write_pos);
    for (;;) {
        ao_heard_t now;
        if ((a64_load(&sl->state) & AO_CLOSING_BIT) != 0) {
            rc = PION_AUDIO_OUT_E_CLOSED;
            break;
        }
        ao_heard(s, &now);
        if (now.pos >= all) {
            rc = 1;
            break;
        }
        if (timeout_ms == 0 || !wait_a_little(s, deadline)) {
            break;
        }
    }
    ao_unlock(&s->write_lock);
    unpin_handle(sl);
    return rc;
}

int32_t pion_audio_out_pause(int64_t h, int32_t paused) {
    if (paused != 0 && paused != 1) {
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    int32_t rc = pin_handle(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    a32_store(&s->paused, paused);
    unpin_handle(sl);
    return 0;
}

int32_t pion_audio_out_flush(int64_t h) {
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    int32_t rc = pin_handle(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    ao_lock(&s->write_lock);
    a64_store(&s->flush_to, a64_load(&s->write_pos));
    ao_cond_broadcast(&s->space_cond);
    ao_unlock(&s->write_lock);
    unpin_handle(sl);
    return 0;
}

int32_t pion_audio_out_set_volume(int64_t h, double volume) {
    if (!(volume >= 0.0 && volume <= 2.0)) { // NaN too
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    int32_t rc = pin_handle(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    a32_store(&s->target_vol_bits, (int32_t)float_to_bits((float)volume));
    unpin_handle(sl);
    return 0;
}

int32_t pion_audio_out_clock(int64_t h, int64_t *out) {
    if (out == NULL) {
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    int32_t rc = pin_handle(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    ao_heard_t now;
    ao_heard(s, &now);
    out[PION_AUDIO_OUT_CLK_POSITION_FRAMES] = (int64_t)now.pos;
    out[PION_AUDIO_OUT_CLK_AT_MONO_US] = now.now_us;
    out[PION_AUDIO_OUT_CLK_ADVANCING] = now.advancing;
    out[PION_AUDIO_OUT_CLK_START_FRAMES] = (int64_t)now.start;
    out[PION_AUDIO_OUT_CLK_LIMIT_FRAMES] = (int64_t)now.limit;
    out[PION_AUDIO_OUT_CLK_WRITTEN_FRAMES] = (int64_t)now.written;
    out[PION_AUDIO_OUT_CLK_BUFFERED_FRAMES] = (int64_t)now.buffered;
    out[PION_AUDIO_OUT_CLK_LATENCY_US] = now.latency_us;
    out[PION_AUDIO_OUT_CLK_SAMPLE_RATE] = s->sample_rate;
    out[PION_AUDIO_OUT_CLK_PAUSED] = a32_load(&s->paused);
    out[PION_AUDIO_OUT_CLK_NO_DEVICE] = a32_load(&s->no_device);
    out[PION_AUDIO_OUT_CLK_DEVICE_CHANGES] = (int64_t)a64_load(&s->device_changes);
    out[PION_AUDIO_OUT_CLK_UNDERRUNS] = (int64_t)now.underruns;
    unpin_handle(sl);
    return 0;
}

#if defined(PION_AUDIO_OUT_TESTING)
static ao_a64_t g_test_freed_in_use;
int64_t pion_audio_out_test_freed_in_use(void) { return (int64_t)a64_load(&g_test_freed_in_use); }
int64_t pion_audio_out_test_pulse(int64_t *miscounts) {
#if defined(AO_LINUX)
    *miscounts = (int64_t)a64_load(&g_test_pulse_miscounts);
    return (int64_t)a64_load(&g_test_pulse_answers);
#else
    *miscounts = 0;
    return 0;
#endif
}
int32_t pion_audio_out_test_pin(int64_t h, uint32_t ms) {
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    int32_t rc = pin_handle(h, &sl, &s);
    if (rc == 0) {
        ao_sleep_ms(ms);
        unpin_handle(sl);
    }
    return rc;
}
int32_t pion_audio_out_test_hold(int64_t h, int32_t held) {
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    int32_t rc = pin_handle(h, &sl, &s);
    if (rc == 0) {
        a32_store(&s->held, held);
        unpin_handle(sl);
    }
    return rc;
}
#endif

int32_t pion_audio_out_close(int64_t h) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!parse_handle(h, &idx, &gen)) {
        return PION_AUDIO_OUT_E_BAD_HANDLE;
    }
    ao_slot_t *sl = &g_slots[idx];
    ao_lock(&g_table_lock);
    uint64_t cur = a64_load(&sl->state);
    do {
        if ((cur >> 17) != gen) {
            ao_unlock(&g_table_lock);
            return PION_AUDIO_OUT_E_BAD_HANDLE;
        }
        if ((cur & AO_CLOSING_BIT) != 0) { // another thread closes it: back only once it is over
            while ((a64_load(&sl->state) >> 17) == gen) {
                ao_cond_wait(&g_table_cond, &g_table_lock);
            }
            ao_unlock(&g_table_lock);
            return 0;
        }
    } while (!a64_cas(&sl->state, &cur, cur | AO_CLOSING_BIT));
    ao_stream_t *s = sl->stream;
    ao_unlock(&g_table_lock);

    a32_store(&s->stop, 1);
    ao_lock(&s->write_lock);
    ao_cond_broadcast(&s->space_cond);
    ao_unlock(&s->write_lock);

    ao_lock(&g_table_lock);
    while ((a64_load(&sl->state) & AO_INFLIGHT_MSK) != 0) {
        ao_cond_wait(&g_table_cond, &g_table_lock);
    }
    ao_unlock(&g_table_lock);

#if defined(PION_AUDIO_OUT_TESTING)
    if ((a64_load(&sl->state) & AO_INFLIGHT_MSK) != 0) {
        a64_add(&g_test_freed_in_use, 1u);
    }
#endif
    stream_free(s);

    ao_lock(&g_table_lock);
    sl->stream = NULL;
    a64_store(&sl->state, 0);
    ao_cond_broadcast(&g_table_cond);
    ao_unlock(&g_table_lock);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Fake device: time passes only here
// ---------------------------------------------------------------------------------------------

static int32_t pin_fake(int64_t h, ao_slot_t **sl, ao_stream_t **s) {
    int32_t rc = pin_handle(h, sl, s);
    if (rc == 0 && (*s)->kind != PION_AUDIO_OUT_FAKE) {
        unpin_handle(*sl);
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    return rc;
}

// Like a real one it says first how late it is, then takes the frames, then plays as many: what it
// holds is `latency_us` long at all times, silence included.
int32_t pion_audio_out_fake_advance(int64_t h, int32_t frames, float *captured_out, int64_t captured_cap) {
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    if (frames <= 0) {
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    int32_t rc = pin_fake(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    if (captured_out != NULL && captured_cap < (int64_t)frames * s->channels) {
        unpin_handle(sl);
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    ao_lock(&s->write_lock);
    int64_t heard = fake_now_us(s) + s->fake_latency_us;
    s->fake_frames += (uint64_t)frames;
    ao_pull_frames(s, captured_out, (uint32_t)frames, heard);
    ao_cond_broadcast(&s->space_cond);
    ao_unlock(&s->write_lock);
    unpin_handle(sl);
    return frames;
}

int32_t pion_audio_out_fake_set_latency(int64_t h, int64_t latency_us) {
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    if (latency_us < 0 || latency_us > 10000000LL) {
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    int32_t rc = pin_fake(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    ao_lock(&s->write_lock);
    s->fake_latency_us = latency_us;
    ao_unlock(&s->write_lock);
    unpin_handle(sl);
    return 0;
}

int32_t pion_audio_out_fake_sleep(int64_t h, int64_t us) {
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    if (us < 0 || us > 86400LL * 1000000LL) {
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    int32_t rc = pin_fake(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    ao_lock(&s->write_lock);
    s->fake_slept_us += us;
    a64_store(&s->clk_now, (uint64_t)fake_now_us(s));
    ao_unlock(&s->write_lock);
    unpin_handle(sl);
    return 0;
}

int32_t pion_audio_out_fake_device_change(int64_t h) {
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    int32_t rc = pin_fake(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    a64_add(&s->device_changes, 1u);
    unpin_handle(sl);
    return 0;
}

int32_t pion_audio_out_fake_set_no_device(int64_t h, int32_t no_device) {
    ao_slot_t *sl = NULL;
    ao_stream_t *s = NULL;
    if (no_device != 0 && no_device != 1) {
        return PION_AUDIO_OUT_E_INVALID_ARG;
    }
    int32_t rc = pin_fake(h, &sl, &s);
    if (rc < 0) {
        return rc;
    }
    a32_store(&s->no_device, no_device);
    unpin_handle(sl);
    return 0;
}
