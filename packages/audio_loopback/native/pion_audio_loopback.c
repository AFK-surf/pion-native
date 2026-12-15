// Cross-platform C11 FFI bridge capturing the system's audio output (loopback). See
// `pion_audio_loopback.h` for the contract; this file is laid out as:
//   1. platform layer (locks, threads, semaphores, clocks, atomics)
//   2. the producer pipeline (channel mix -> linear resampler -> sequence-locked block ring)
//   3. the consumer (block reads, f32 / i16 conversion, timeouts)
//   4. the handle table (pin / release / publish / close-drain)
//   5. backends: synthetic, macOS process tap, Windows WASAPI loopback, Linux Pulse monitor
//   6. the public entry points
//
// Real-time rule: everything the producer runs (`al_feed` and below, the IOProc, the capture
// threads' inner loops) uses only memory allocated at `open`, never takes a lock and never
// blocks; it publishes with atomics and wakes a waiting reader with one semaphore post.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "pion_audio_loopback.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(_WIN32)
#define AL_WIN 1
#elif defined(__APPLE__) && TARGET_OS_OSX
#define AL_MACOS 1
#elif defined(__linux__) && !defined(__ANDROID__)
#define AL_LINUX 1
#endif

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#error "pion_audio_loopback exposes little-endian PCM bytes and supports little-endian targets only"
#endif
#if !defined(__GNUC__) && !defined(__clang__)
#error "pion_audio_loopback needs GCC / Clang atomic builtins (use clang, zig cc or MinGW GCC)"
#endif

// Results must not depend on the compiler fusing multiplies and adds (benchmarks compare the
// PCM bit for bit with other implementations).
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

// ---------------------------------------------------------------------------------------------
// 1. Platform layer
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef SRWLOCK al_lock_t;
typedef CONDITION_VARIABLE al_cond_t;
#define AL_LOCK_INIT SRWLOCK_INIT
#define AL_COND_INIT CONDITION_VARIABLE_INIT
static int al_lock_init(al_lock_t *l) {
    InitializeSRWLock(l);
    return 1;
}
static void al_lock_destroy(al_lock_t *l) { (void)l; }
static void al_lock(al_lock_t *l) { AcquireSRWLockExclusive(l); }
static void al_unlock(al_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void al_cond_wait(al_cond_t *c, al_lock_t *l) { SleepConditionVariableSRW(c, l, INFINITE, 0); }
static void al_cond_broadcast(al_cond_t *c) { WakeAllConditionVariable(c); }

typedef struct al_thread {
    HANDLE h;
    void (*fn)(void *);
    void *arg;
} al_thread_t;
static DWORD WINAPI al_thread_tramp(LPVOID p) {
    al_thread_t *t = (al_thread_t *)p;
    t->fn(t->arg);
    return 0;
}
static int al_thread_start(al_thread_t *t, void (*fn)(void *), void *arg) {
    t->fn = fn;
    t->arg = arg;
    t->h = CreateThread(NULL, 0, al_thread_tramp, t, 0, NULL);
    return t->h != NULL;
}
static void al_thread_join(al_thread_t *t) {
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
    t->h = NULL;
}

typedef struct al_sem {
    HANDLE h;
} al_sem_t;
static int al_sem_init(al_sem_t *s) {
    s->h = CreateSemaphoreW(NULL, 0, 0x7FFFFFFF, NULL);
    return s->h != NULL;
}
static void al_sem_destroy(al_sem_t *s) { CloseHandle(s->h); }
static void al_sem_post(al_sem_t *s) { ReleaseSemaphore(s->h, 1, NULL); }
static void al_sem_wait_ms(al_sem_t *s, int32_t ms) { WaitForSingleObject(s->h, (DWORD)ms); }

static int64_t al_now_ms(void) { return (int64_t)GetTickCount64(); }
static void al_sleep_us(int64_t us) { Sleep((DWORD)((us + 999) / 1000)); }
#else
#include <pthread.h>
#include <time.h>

typedef pthread_mutex_t al_lock_t;
typedef pthread_cond_t al_cond_t;
#define AL_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define AL_COND_INIT PTHREAD_COND_INITIALIZER
static int al_lock_init(al_lock_t *l) { return pthread_mutex_init(l, NULL) == 0; }
static void al_lock_destroy(al_lock_t *l) { pthread_mutex_destroy(l); }
static void al_lock(al_lock_t *l) { pthread_mutex_lock(l); }
static void al_unlock(al_lock_t *l) { pthread_mutex_unlock(l); }
static void al_cond_wait(al_cond_t *c, al_lock_t *l) { pthread_cond_wait(c, l); }
static void al_cond_broadcast(al_cond_t *c) { pthread_cond_broadcast(c); }

typedef struct al_thread {
    pthread_t t;
    void (*fn)(void *);
    void *arg;
} al_thread_t;
static void *al_thread_tramp(void *p) {
    al_thread_t *t = (al_thread_t *)p;
    t->fn(t->arg);
    return NULL;
}
static int al_thread_start(al_thread_t *t, void (*fn)(void *), void *arg) {
    t->fn = fn;
    t->arg = arg;
    return pthread_create(&t->t, NULL, al_thread_tramp, t) == 0;
}
static void al_thread_join(al_thread_t *t) { pthread_join(t->t, NULL); }

static int64_t al_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static void al_sleep_us(int64_t us) {
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000);
    ts.tv_nsec = (long)(us % 1000000) * 1000;
    while (nanosleep(&ts, &ts) != 0) {
    }
}

#if defined(__APPLE__)
#include <dispatch/dispatch.h>
// libdispatch semaphores: signalling is lock-free unless a waiter is parked, so it is fit for
// the Core Audio IOProc (unnamed POSIX semaphores do not exist on Darwin).
typedef struct al_sem {
    dispatch_semaphore_t s;
} al_sem_t;
static int al_sem_init(al_sem_t *s) {
    s->s = dispatch_semaphore_create(0);
    return s->s != NULL;
}
static void al_sem_destroy(al_sem_t *s) { dispatch_release(s->s); }
static void al_sem_post(al_sem_t *s) { dispatch_semaphore_signal(s->s); }
static void al_sem_wait_ms(al_sem_t *s, int32_t ms) {
    dispatch_semaphore_wait(s->s, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * 1000000));
}
#else
#include <errno.h>
#include <semaphore.h>
typedef struct al_sem {
    sem_t s;
} al_sem_t;
static int al_sem_init(al_sem_t *s) { return sem_init(&s->s, 0, 0) == 0; }
static void al_sem_destroy(al_sem_t *s) { sem_destroy(&s->s); }
static void al_sem_post(al_sem_t *s) { sem_post(&s->s); }
static void al_sem_wait_ms(al_sem_t *s, int32_t ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000;
    }
    while (sem_timedwait(&s->s, &ts) != 0 && errno == EINTR) {
    }
}
#endif
#endif

// Atomics (GCC / Clang builtins; `pion_opus` keeps an MSVC path, this bridge needs clang or
// GCC because the ring's sample words are themselves atomics).
#define A_LOAD(p, mo) __atomic_load_n((p), (mo))
#define A_STORE(p, v, mo) __atomic_store_n((p), (v), (mo))
#define A_ADD(p, v, mo) __atomic_fetch_add((p), (v), (mo))
#define A_SUB(p, v, mo) __atomic_fetch_sub((p), (v), (mo))
#define A_CAS(p, e, d) __atomic_compare_exchange_n((p), (e), (d), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
#define RLX __ATOMIC_RELAXED
#define ACQ __ATOMIC_ACQUIRE
#define REL __ATOMIC_RELEASE
#define SEQ __ATOMIC_SEQ_CST

// ---------------------------------------------------------------------------------------------
// Stream
// ---------------------------------------------------------------------------------------------

#define AL_BACKEND_SYNTH_FED    1
#define AL_BACKEND_SYNTH_THREAD 2
#define AL_BACKEND_SYSTEM       3

#define AL_FMT_F32 1 // PION_AUDIO_LOOPBACK_PCM_F32
#define AL_FMT_I16 2 // PION_AUDIO_LOOPBACK_PCM_I16
#define AL_FMT_I32 3 // PION_AUDIO_LOOPBACK_PCM_I32 (source only)

#define AL_WAIT_SLICE_MS 50

typedef struct al_stream al_stream_t;

#if AL_MACOS
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
typedef struct al_sys {
    AudioObjectID tap;
    AudioObjectID agg;
    AudioDeviceIOProcID proc;
    uint32_t cb_active; // IOProc invocations running (atomic)
    uint32_t cb_seen;   // set by the first IOProc invocation (atomic)
    int fmt;            // AL_FMT_* of the input the IOProc receives (set before it starts)
} al_sys_t;
#elif AL_WIN
typedef struct al_sys {
    al_thread_t thread;
    HANDLE stop_event;
    HANDLE init_event;
    int32_t init_status;
} al_sys_t;
#elif AL_LINUX
typedef struct al_sys {
    void *ml;      // pa_threaded_mainloop *
    void *ctx;     // pa_context *
    void *stream;  // pa_stream *
    int started;   // the mainloop thread runs
    // `open` waits on `wake` (posted by the state callbacks, which also record the states) in
    // slices, so it can give up at its deadline or on cancel without the mainloop lock held.
    al_sem_t wake;
    int wake_inited;
    int32_t ctx_state; // atomic
    int32_t s_state;   // atomic
} al_sys_t;
#else
typedef struct al_sys {
    int unused;
} al_sys_t;
#endif

struct al_stream {
    // Configuration (immutable after open).
    int32_t rate;
    int32_t channels;
    uint32_t block_frames;  // sample frames per block
    uint32_t block_samples; // block_frames * channels
    uint32_t nblocks;
    int32_t backend;
    int32_t excludes_self;

    // Ring: `nblocks` blocks of `block_samples` float bit patterns, each with a sequence word
    // (`2 * n + 1` while block number n is written, `2 * n + 2` once complete).
    uint64_t *seq;
    uint32_t *data;
    uint64_t head; // next block number to complete (producer stores, readers load)

    // Producer state (only the producer touches it; `open` sets it up before starting it).
    int32_t src_rate;  // rate the producer is fed at (0 until known), atomic for stats
    uint32_t rel;      // resampler: next output position past `prev`, in 1/rate units
    float prev[2];     // resampler: last mixed input frame
    uint32_t fill;     // sample frames already written into block `head`
    uint32_t wslot;    // ring slot of block `head` (valid while `fill` > 0)
    uint32_t *wp;      // next sample word to write in it
    uint64_t captured; // atomic: sample frames completed

    // Consumer state (`read_lock`).
    al_lock_t read_lock;
    uint64_t next;          // next block number to read
    uint64_t frames_read;   // atomic
    uint64_t frames_dropped;// atomic

    // Wake-ups and shutdown.
    al_sem_t sem;
    uint32_t waiters;    // atomic: readers about to wait on `sem`
    int32_t stop;        // atomic: set by close before the producer is stopped
    int32_t backend_err; // atomic: the producer's terminal failure (negative status) or 0

    // Synthetic source.
    al_lock_t feed_lock; // serializes fed (speed 0) producers
    int32_t src_channels;
    uint32_t phase;
    uint32_t phase_inc;
    float *synth_buf;     // 10 ms of source frames
    uint32_t synth_frames;
    int64_t pace_us;      // thread mode: sleep per 10 ms chunk
    al_thread_t synth_thread;

    // `open` only: how long the backend may take to become ready, and its cancel token.
    int32_t open_timeout_ms; // -1: no limit
    int64_t open_cancel;     // 0: none

    al_sys_t sys;
    int locks_inited;
    int sem_inited;
};

static float al_bits_f(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}
static uint32_t al_f_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

// ---------------------------------------------------------------------------------------------
// 2. Producer pipeline
// ---------------------------------------------------------------------------------------------

// The per-frame steps are inlined into each feed loop.
#define AL_INLINE static inline __attribute__((always_inline))

// Writes one output frame (already mixed to `channels` and resampled) into the ring. The
// block being written and its position are cached in `wp` / `wslot` when the block starts.
AL_INLINE void al_push_frame(al_stream_t *st, float a, float b) {
    if (st->fill == 0) {
        uint64_t n = A_LOAD(&st->head, RLX);
        uint32_t slot = (uint32_t)(n % st->nblocks);
        // Reserve the block: readers that still find the block it replaces now see an odd
        // sequence and count that block as dropped. The sample stores below are releases, so a
        // reader that observes any new sample also observes this odd sequence afterwards (no
        // standalone fence: GCC's ThreadSanitizer does not support them).
        A_STORE(&st->seq[slot], 2u * n + 1u, RLX);
        st->wslot = slot;
        st->wp = st->data + (size_t)slot * st->block_samples;
    }
    A_STORE(&st->wp[0], al_f_bits(a), REL);
    if (st->channels == 2) {
        A_STORE(&st->wp[1], al_f_bits(b), REL);
    }
    st->wp += st->channels;
    st->fill++;
    if (st->fill == st->block_frames) {
        uint64_t n = A_LOAD(&st->head, RLX);
        st->fill = 0;
        A_STORE(&st->seq[st->wslot], 2u * n + 2u, REL);
        A_STORE(&st->head, n + 1u, SEQ);
        A_ADD(&st->captured, (uint64_t)st->block_frames, RLX);
        if (A_LOAD(&st->waiters, SEQ) != 0) {
            al_sem_post(&st->sem);
        }
    }
}

// Resamples one mixed input frame (linear interpolation between consecutive input frames).
// `rel` is the position of the next output frame past `prev`, in units of 1/rate input frames;
// it advances by `src_rate` per output frame. Equal rates pass through untouched.
AL_INLINE void al_push_input(al_stream_t *st, int32_t src_rate, float a, float b) {
    uint32_t out_rate = (uint32_t)st->rate;
    if ((uint32_t)src_rate == out_rate) {
        al_push_frame(st, a, b);
        return;
    }
    while (st->rel <= out_rate) {
        if (st->rel == out_rate) {
            al_push_frame(st, a, b);
        } else {
            float t = (float)st->rel / (float)out_rate;
            float oa = st->prev[0] + (a - st->prev[0]) * t;
            float ob = st->prev[1] + (b - st->prev[1]) * t;
            al_push_frame(st, oa, ob);
        }
        st->rel += (uint32_t)src_rate;
    }
    st->rel -= out_rate;
    st->prev[0] = a;
    st->prev[1] = b;
}

static size_t al_fmt_width(int fmt) { return fmt == AL_FMT_I16 ? 2u : 4u; }

static float al_sample(const void *plane, int fmt, size_t idx) {
    if (fmt == AL_FMT_F32) {
        float v;
        memcpy(&v, (const uint8_t *)plane + idx * 4u, 4);
        return v;
    }
    if (fmt == AL_FMT_I32) {
        int32_t w;
        memcpy(&w, (const uint8_t *)plane + idx * 4u, 4);
        return (float)w * (1.0f / 2147483648.0f);
    }
    int16_t v;
    memcpy(&v, (const uint8_t *)plane + idx * 2u, 2);
    return (float)v * (1.0f / 32768.0f);
}

// Feeds `frames` source frames of `nplanes` channels at `src_rate`. Channel `c` of frame `i` is
// sample `i * strides[c]` of `planes[c]` (NULL `planes` feeds silence). Mixing: mono output
// averages every input channel ((L + R) * 0.5 for stereo); stereo output duplicates a mono
// input and keeps the first two channels of a wider one.
static void al_feed(al_stream_t *st, int32_t src_rate, const void *const *planes, const uint32_t *strides,
                    uint32_t nplanes, int fmt, uint32_t frames) {
    if (src_rate <= 0 || nplanes == 0) {
        return;
    }
    if (A_LOAD(&st->src_rate, RLX) != src_rate) {
        A_STORE(&st->src_rate, src_rate, RLX);
    }
    float inv = 1.0f / (float)nplanes;
    for (uint32_t i = 0; i < frames; i++) {
        float a = 0.0f;
        float b = 0.0f;
        if (planes != NULL) {
            float x0 = al_sample(planes[0], fmt, (size_t)i * strides[0]);
            if (st->channels == 2) {
                a = x0;
                b = nplanes >= 2 ? al_sample(planes[1], fmt, (size_t)i * strides[1]) : x0;
            } else if (nplanes == 1) {
                a = x0;
            } else if (nplanes == 2) {
                a = (x0 + al_sample(planes[1], fmt, (size_t)i * strides[1])) * 0.5f;
            } else {
                float s = x0;
                for (uint32_t c = 1; c < nplanes; c++) {
                    s += al_sample(planes[c], fmt, (size_t)i * strides[c]);
                }
                a = s * inv;
            }
        }
        al_push_input(st, src_rate, a, b);
    }
}

// `al_feed` for aligned interleaved `float` frames (the synthetic source, WASAPI and Pulse
// float buffers, single-buffer process taps): the same mixing, read straight from the buffer.
static void al_feed_f32(al_stream_t *st, int32_t src_rate, const float *src, uint32_t nch, uint32_t frames) {
    if (A_LOAD(&st->src_rate, RLX) != src_rate) {
        A_STORE(&st->src_rate, src_rate, RLX);
    }
    float inv = 1.0f / (float)nch;
    for (uint32_t i = 0; i < frames; i++, src += nch) {
        float x0 = src[0];
        float a;
        float b = 0.0f;
        if (st->channels == 2) {
            a = x0;
            b = nch >= 2 ? src[1] : x0;
        } else if (nch == 1) {
            a = x0;
        } else if (nch == 2) {
            a = (x0 + src[1]) * 0.5f;
        } else {
            float sum = x0;
            for (uint32_t c = 1; c < nch; c++) {
                sum += src[c];
            }
            a = sum * inv;
        }
        al_push_input(st, src_rate, a, b);
    }
}

// Feeds interleaved frames (`channels` values per frame).
static void al_feed_interleaved(al_stream_t *st, int32_t src_rate, const void *data, uint32_t channels, int fmt,
                                uint32_t frames) {
    if (data != NULL && fmt == AL_FMT_F32 && ((uintptr_t)data % _Alignof(float)) == 0 && channels > 0 &&
        src_rate > 0) {
        al_feed_f32(st, src_rate, (const float *)data, channels, frames);
        return;
    }
    const void *planes[PION_AUDIO_LOOPBACK_MAX_SOURCE_CH];
    uint32_t strides[PION_AUDIO_LOOPBACK_MAX_SOURCE_CH];
    size_t width = al_fmt_width(fmt);
    if (channels == 0 || channels > PION_AUDIO_LOOPBACK_MAX_SOURCE_CH) {
        return;
    }
    for (uint32_t c = 0; c < channels; c++) {
        planes[c] = data == NULL ? NULL : (const uint8_t *)data + c * width;
        strides[c] = channels;
    }
    al_feed(st, src_rate, data == NULL ? NULL : planes, strides, channels, fmt, frames);
}

// Feeds a set of buffers as Core Audio delivers them (`AudioBufferList`): buffer `b` holds
// `nch[b]` interleaved channels of `fmt` in `bytes[b]` bytes; one buffer of every channel is
// interleaved, one buffer per channel non-interleaved, anything between works too. The source
// channels are those of all buffers in order (empty or NULL buffers skipped); frames are the
// fewest any buffer holds. Returns the frames fed.
static uint32_t al_feed_buffers(al_stream_t *st, int32_t src_rate, int fmt, uint32_t nbuf, const void *const *data,
                                const uint32_t *nch, const uint32_t *bytes) {
    const void *planes[PION_AUDIO_LOOPBACK_MAX_SOURCE_CH];
    uint32_t strides[PION_AUDIO_LOOPBACK_MAX_SOURCE_CH];
    uint32_t nplanes = 0;
    uint32_t frames = UINT32_MAX;
    size_t width = al_fmt_width(fmt);
    for (uint32_t b = 0; b < nbuf; b++) {
        uint32_t c_n = nch[b];
        if (c_n == 0 || data[b] == NULL) {
            continue;
        }
        uint32_t f = (uint32_t)(bytes[b] / (width * c_n));
        if (f < frames) {
            frames = f;
        }
        for (uint32_t c = 0; c < c_n && nplanes < PION_AUDIO_LOOPBACK_MAX_SOURCE_CH; c++) {
            planes[nplanes] = (const uint8_t *)data[b] + (size_t)c * width;
            strides[nplanes] = c_n;
            nplanes++;
        }
    }
    if (nplanes == 0 || frames == UINT32_MAX || frames == 0) {
        return 0;
    }
    if (nbuf == 1) {
        al_feed_interleaved(st, src_rate, data[0], nplanes, fmt, frames);
    } else {
        al_feed(st, src_rate, planes, strides, nplanes, fmt, frames);
    }
    return frames;
}

// Deterministic triangle wave: amplitude 0.5, channel c a quarter period behind channel c - 1.
static float al_triangle(uint32_t phase) {
    int32_t u = (int32_t)(phase >> 8); // 0 .. 2^24 - 1
    int32_t tri = u < (1 << 23) ? u * 2 - (1 << 23) : (3 << 23) - u * 2;
    return (float)tri * (0.5f / 8388608.0f);
}

static void al_synth_produce(al_stream_t *st, uint32_t frames) {
    uint32_t ch = (uint32_t)st->src_channels;
    while (frames > 0) {
        uint32_t n = frames < st->synth_frames ? frames : st->synth_frames;
        for (uint32_t i = 0; i < n; i++) {
            for (uint32_t c = 0; c < ch; c++) {
                st->synth_buf[(size_t)i * ch + c] = al_triangle(st->phase - c * 0x40000000u);
            }
            st->phase += st->phase_inc;
        }
        al_feed_interleaved(st, st->src_rate, st->synth_buf, ch, AL_FMT_F32, n);
        frames -= n;
    }
}

// ---------------------------------------------------------------------------------------------
// 3. Consumer
// ---------------------------------------------------------------------------------------------

static int16_t al_to_i16(float x) {
    if (!(x == x)) {
        return 0;
    }
    float s = x * 32768.0f;
    if (s >= 32767.0f) {
        return 32767;
    }
    if (s <= -32768.0f) {
        return -32768;
    }
    return (int16_t)lrintf(s);
}

// Copies block `n` (in `slot`) into `out`. Returns 1 when the copy is a complete, untorn block.
static int al_copy_block(al_stream_t *st, uint64_t n, uint8_t *out, int fmt) {
    uint32_t slot = (uint32_t)(n % st->nblocks);
    uint64_t want = 2u * n + 2u;
    if (A_LOAD(&st->seq[slot], ACQ) != want) {
        return 0;
    }
    const uint32_t *src = st->data + (size_t)slot * st->block_samples;
    uint32_t count = st->block_samples;
    if (fmt == AL_FMT_F32) {
        for (uint32_t i = 0; i < count; i++) {
            uint32_t u = A_LOAD(&src[i], ACQ);
            memcpy(out + (size_t)i * 4u, &u, 4);
        }
    } else {
        for (uint32_t i = 0; i < count; i++) {
            int16_t v = al_to_i16(al_bits_f(A_LOAD(&src[i], ACQ)));
            memcpy(out + (size_t)i * 2u, &v, 2);
        }
    }
    // The sample loads are acquires, so this re-read cannot move before them: an overwrite that
    // started while we copied shows up as a changed sequence.
    return A_LOAD(&st->seq[slot], RLX) == want;
}

// Reads one block (the caller pinned the handle). See `pion_audio_loopback_read_f32`.
static int32_t al_read(al_stream_t *st, uint8_t *out, int fmt, int32_t timeout_ms) {
    int64_t deadline = timeout_ms > 0 ? al_now_ms() + timeout_ms : 0;
    int32_t rc = 0;
    al_lock(&st->read_lock);
    for (;;) {
        if (A_LOAD(&st->stop, ACQ)) {
            rc = PION_AUDIO_LOOPBACK_E_CLOSED;
            break;
        }
        uint64_t h = A_LOAD(&st->head, SEQ);
        if (st->next + st->nblocks < h) {
            // The producer lapped us: those blocks were overwritten.
            uint64_t lost = h - st->nblocks - st->next;
            A_ADD(&st->frames_dropped, lost * st->block_frames, RLX);
            st->next = h - st->nblocks;
        }
        if (st->next < h) {
            uint64_t n = st->next++;
            if (al_copy_block(st, n, out, fmt)) {
                A_ADD(&st->frames_read, (uint64_t)st->block_frames, RLX);
                rc = (int32_t)st->block_frames;
                break;
            }
            A_ADD(&st->frames_dropped, (uint64_t)st->block_frames, RLX);
            continue;
        }
        int32_t err = A_LOAD(&st->backend_err, ACQ);
        if (err != 0) {
            rc = err;
            break;
        }
        int32_t slice = AL_WAIT_SLICE_MS;
        if (timeout_ms == 0) {
            rc = PION_AUDIO_LOOPBACK_E_WOULD_BLOCK;
            break;
        }
        if (timeout_ms > 0) {
            int64_t left = deadline - al_now_ms();
            if (left <= 0) {
                rc = PION_AUDIO_LOOPBACK_E_WOULD_BLOCK;
                break;
            }
            if (left < slice) {
                slice = (int32_t)left;
            }
        }
        // Announce the wait, then re-check (the producer publishes `head` before it reads
        // `waiters`, both sequentially consistent, so one of us sees the other).
        A_ADD(&st->waiters, 1u, SEQ);
        if (A_LOAD(&st->head, SEQ) == st->next && !A_LOAD(&st->stop, SEQ) && A_LOAD(&st->backend_err, SEQ) == 0) {
            al_sem_wait_ms(&st->sem, slice);
        }
        A_SUB(&st->waiters, 1u, SEQ);
    }
    al_unlock(&st->read_lock);
    return rc;
}

// Producer-side terminal failure (device lost): readers drain the ring, then get `err`.
__attribute__((unused)) static void al_fail(al_stream_t *st, int32_t err) {
    int32_t zero = 0;
    __atomic_compare_exchange_n(&st->backend_err, &zero, err, 0, SEQ, SEQ);
    al_sem_post(&st->sem);
}

// ---------------------------------------------------------------------------------------------
// 4. Handle table
// ---------------------------------------------------------------------------------------------

#define AL_MAX_HANDLES 256u
#define AL_MAX_GEN     (((uint64_t)1u << 47) - 1u)
#define AL_ST_CLOSING  ((uint64_t)1u << 16)
#define AL_ST_INFLIGHT ((uint64_t)0xFFFFu)
#define AL_ST_GEN_SHIFT 17

typedef struct al_slot {
    uint64_t state;     // atomic: generation << 17 | closing << 16 | inflight
    al_stream_t *obj;   // immutable while published
    uint64_t gen;       // last generation handed out (g_table_lock)
    uint8_t in_use;     // g_table_lock
    uint8_t retired;    // g_table_lock
} al_slot_t;

static al_lock_t g_table_lock = AL_LOCK_INIT;
static al_cond_t g_table_cond = AL_COND_INIT;
static al_slot_t g_slots[AL_MAX_HANDLES];

static int64_t al_encode_handle(uint32_t slot, uint64_t gen) { return (int64_t)((gen << 16) | (uint64_t)(slot + 1u)); }

static int al_decode_handle(int64_t h, uint32_t *out_slot, uint64_t *out_gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t raw = (uint32_t)(u & 0xFFFFu);
    uint64_t gen = u >> 16;
    if (raw == 0 || raw > AL_MAX_HANDLES || gen == 0 || gen > AL_MAX_GEN) {
        return 0;
    }
    *out_slot = raw - 1u;
    *out_gen = gen;
    return 1;
}

// Pins a live handle with one CAS. Returns the slot, or NULL with `*rc` set (`E_CLOSED` while
// its close runs, `E_BAD_HANDLE` otherwise).
static al_slot_t *al_pin(int64_t h, int32_t *rc) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    *rc = PION_AUDIO_LOOPBACK_E_BAD_HANDLE;
    if (!al_decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    al_slot_t *s = &g_slots[idx];
    uint64_t st = A_LOAD(&s->state, ACQ);
    for (;;) {
        if ((st >> AL_ST_GEN_SHIFT) != gen || (st & AL_ST_INFLIGHT) == AL_ST_INFLIGHT) {
            return NULL;
        }
        if ((st & AL_ST_CLOSING) != 0) {
            // Same generation, closing: closed (or closing) by its owner.
            *rc = PION_AUDIO_LOOPBACK_E_CLOSED;
            return NULL;
        }
        if (A_CAS(&s->state, &st, st + 1u)) {
            return s;
        }
    }
}

static void al_unpin(al_slot_t *s) {
    uint64_t prev = A_SUB(&s->state, 1u, __ATOMIC_ACQ_REL);
    if ((prev & AL_ST_CLOSING) != 0 && (prev & AL_ST_INFLIGHT) == 1u) {
        // The closer re-reads `inflight` under g_table_lock before waiting, so broadcasting
        // under the same lock after the decrement cannot lose the wakeup.
        al_lock(&g_table_lock);
        al_cond_broadcast(&g_table_cond);
        al_unlock(&g_table_lock);
    }
}

static int64_t al_publish(al_stream_t *st) {
    int64_t handle = PION_AUDIO_LOOPBACK_E_TABLE_FULL;
    al_lock(&g_table_lock);
    for (uint32_t i = 0; i < AL_MAX_HANDLES; i++) {
        al_slot_t *s = &g_slots[i];
        if (s->in_use || s->retired) {
            continue;
        }
        uint64_t gen = s->gen + 1u;
        s->gen = gen;
        s->obj = st;
        s->in_use = 1;
        A_STORE(&s->state, gen << AL_ST_GEN_SHIFT, REL);
        handle = al_encode_handle(i, gen);
        break;
    }
    al_unlock(&g_table_lock);
    return handle;
}

// ---------------------------------------------------------------------------------------------
// 4b. Open cancel tokens (v0.2.0)
// ---------------------------------------------------------------------------------------------

// Each slot's word is `generation << 1 | cancelled` (0: free), in static storage that is never
// freed: a token is validated by comparing generations, so one used after `cancel_free` or
// forged is `E_BAD_HANDLE`, and an open reading a freed slot just sees "not cancelled".
static uint64_t g_cancel_state[PION_AUDIO_LOOPBACK_MAX_CANCEL];
static uint64_t g_cancel_gen[PION_AUDIO_LOOPBACK_MAX_CANCEL]; // last generation (g_table_lock)
static uint8_t g_cancel_retired[PION_AUDIO_LOOPBACK_MAX_CANCEL]; // g_table_lock

static int al_decode_cancel(int64_t token, uint32_t *slot, uint64_t *gen) {
    if (token <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)token;
    uint32_t raw = (uint32_t)(u & 0xFFFFu);
    uint64_t g = u >> 16;
    if (raw == 0 || raw > PION_AUDIO_LOOPBACK_MAX_CANCEL || g == 0 || g > AL_MAX_GEN) {
        return 0;
    }
    *slot = raw - 1u;
    *gen = g;
    return 1;
}

int64_t pion_audio_loopback_cancel_new(void) {
    int64_t token = PION_AUDIO_LOOPBACK_E_TABLE_FULL;
    al_lock(&g_table_lock);
    for (uint32_t i = 0; i < PION_AUDIO_LOOPBACK_MAX_CANCEL; i++) {
        if (A_LOAD(&g_cancel_state[i], ACQ) != 0 || g_cancel_retired[i]) {
            continue;
        }
        uint64_t gen = g_cancel_gen[i] + 1u;
        g_cancel_gen[i] = gen;
        if (gen >= AL_MAX_GEN) {
            g_cancel_retired[i] = 1; // its last generation: never reused once freed
        }
        A_STORE(&g_cancel_state[i], gen << 1, REL);
        token = (int64_t)((gen << 16) | (uint64_t)(i + 1u));
        break;
    }
    al_unlock(&g_table_lock);
    return token;
}

int32_t pion_audio_loopback_cancel(int64_t token) {
    uint32_t i = 0;
    uint64_t gen = 0;
    if (!al_decode_cancel(token, &i, &gen)) {
        return PION_AUDIO_LOOPBACK_E_BAD_HANDLE;
    }
    uint64_t want = gen << 1;
    if (A_CAS(&g_cancel_state[i], &want, want | 1u) || want == ((gen << 1) | 1u)) {
        return 0;
    }
    return PION_AUDIO_LOOPBACK_E_BAD_HANDLE;
}

int32_t pion_audio_loopback_cancel_state(int64_t token) {
    uint32_t i = 0;
    uint64_t gen = 0;
    if (!al_decode_cancel(token, &i, &gen)) {
        return PION_AUDIO_LOOPBACK_E_BAD_HANDLE;
    }
    uint64_t v = A_LOAD(&g_cancel_state[i], ACQ);
    if ((v >> 1) != gen) {
        return PION_AUDIO_LOOPBACK_E_BAD_HANDLE;
    }
    return (int32_t)(v & 1u);
}

int32_t pion_audio_loopback_cancel_free(int64_t token) {
    uint32_t i = 0;
    uint64_t gen = 0;
    if (!al_decode_cancel(token, &i, &gen)) {
        return PION_AUDIO_LOOPBACK_E_BAD_HANDLE;
    }
    int32_t rc = PION_AUDIO_LOOPBACK_E_BAD_HANDLE;
    al_lock(&g_table_lock);
    uint64_t v = A_LOAD(&g_cancel_state[i], ACQ);
    if (v != 0 && (v >> 1) == gen) {
        A_STORE(&g_cancel_state[i], 0, REL);
        rc = 0;
    }
    al_unlock(&g_table_lock);
    return rc;
}

static int al_cancel_requested(int64_t token) { return token > 0 && pion_audio_loopback_cancel_state(token) == 1; }

// Waiting during `open`: 0 while the attempt may go on, else why it must stop. `deadline_ms` < 0
// means no limit.
__attribute__((unused)) static int32_t al_open_expired(const al_stream_t *st, int64_t deadline_ms) {
    if (al_cancel_requested(st->open_cancel)) {
        return PION_AUDIO_LOOPBACK_E_CANCELLED;
    }
    if (deadline_ms >= 0 && al_now_ms() >= deadline_ms) {
        return PION_AUDIO_LOOPBACK_E_TIMED_OUT;
    }
    return 0;
}

// Longest single wait while opening, so a cancel is seen within one slice.
#define AL_OPEN_SLICE_MS 10

// The next wait slice before `deadline_ms` (< 0: none), at least 1 ms.
__attribute__((unused)) static int32_t al_open_slice(int64_t deadline_ms) {
    if (deadline_ms < 0) {
        return AL_OPEN_SLICE_MS;
    }
    int64_t left = deadline_ms - al_now_ms();
    if (left > AL_OPEN_SLICE_MS) {
        return AL_OPEN_SLICE_MS;
    }
    return left < 1 ? 1 : (int32_t)left;
}

// ---------------------------------------------------------------------------------------------
// 4c. Pure format and self-exclusion decisions (v0.2.0; every platform, used by Core Audio)
// ---------------------------------------------------------------------------------------------

#define AL_CA_FLAG_FLOAT          0x1u  // kAudioFormatFlagIsFloat
#define AL_CA_FLAG_BIG_ENDIAN     0x2u  // kAudioFormatFlagIsBigEndian
#define AL_CA_FLAG_SIGNED_INTEGER 0x4u  // kAudioFormatFlagIsSignedInteger
#define AL_CA_FLAG_NONINTERLEAVED 0x20u // kAudioFormatFlagIsNonInterleaved

int32_t pion_audio_loopback_classify_lpcm(uint32_t flags, uint32_t bits, uint32_t bytes_per_frame, uint32_t channels) {
    if (channels == 0 || channels > PION_AUDIO_LOOPBACK_MAX_SOURCE_CH || (flags & AL_CA_FLAG_BIG_ENDIAN) != 0) {
        return PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
    }
    int32_t fmt;
    if ((flags & AL_CA_FLAG_FLOAT) != 0) {
        if (bits != 32) {
            return PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
        }
        fmt = AL_FMT_F32;
    } else if ((flags & AL_CA_FLAG_SIGNED_INTEGER) != 0 && bits == 16) {
        fmt = AL_FMT_I16;
    } else if ((flags & AL_CA_FLAG_SIGNED_INTEGER) != 0 && bits == 32) {
        fmt = AL_FMT_I32;
    } else {
        return PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
    }
    uint32_t width = bits / 8u;
    if ((flags & AL_CA_FLAG_NONINTERLEAVED) != 0) {
        // One buffer per channel: a frame of one buffer is one sample.
        return bytes_per_frame == width ? fmt | PION_AUDIO_LOOPBACK_PCM_NONINTERLEAVED : PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
    }
    return bytes_per_frame == width * channels ? fmt : PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
}

int32_t pion_audio_loopback_map_self_process(int32_t status, uint32_t object_id) {
    // kAudioObjectUnknown is 0.
    return status == 0 && object_id != 0 ? 0 : PION_AUDIO_LOOPBACK_E_SELF_UNAVAILABLE;
}

// ---------------------------------------------------------------------------------------------
// 5. Stream lifetime and backends
// ---------------------------------------------------------------------------------------------

static void al_sys_stop(al_stream_t *st);

static void al_stream_free(al_stream_t *st) {
    if (st == NULL) {
        return;
    }
    if (st->sem_inited) {
        al_sem_destroy(&st->sem);
    }
    if (st->locks_inited) {
        al_lock_destroy(&st->read_lock);
        al_lock_destroy(&st->feed_lock);
    }
    free(st->seq);
    free(st->data);
    free(st->synth_buf);
    free(st);
}

static int al_valid_out(int32_t rate, int32_t channels, int32_t frame_ms, int32_t ring_ms) {
    return (rate == 16000 || rate == 24000 || rate == 48000) && (channels == 1 || channels == 2) &&
           (frame_ms == 10 || frame_ms == 20 || frame_ms == 40 || frame_ms == 60) && ring_ms >= frame_ms &&
           ring_ms <= PION_AUDIO_LOOPBACK_MAX_RING_MS;
}

static int32_t al_stream_new(int32_t rate, int32_t channels, int32_t frame_ms, int32_t ring_ms, al_stream_t **out) {
    *out = NULL;
    if (!al_valid_out(rate, channels, frame_ms, ring_ms)) {
        return PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    }
    al_stream_t *st = (al_stream_t *)calloc(1, sizeof *st);
    if (st == NULL) {
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    st->rate = rate;
    st->channels = channels;
    st->block_frames = (uint32_t)(rate / 1000 * frame_ms);
    st->block_samples = st->block_frames * (uint32_t)channels;
    st->nblocks = (uint32_t)((ring_ms + frame_ms - 1) / frame_ms);
    if (st->nblocks < 2) {
        st->nblocks = 2;
    }
    st->rel = (uint32_t)rate;
    st->seq = (uint64_t *)calloc(st->nblocks, sizeof *st->seq);
    st->data = (uint32_t *)calloc((size_t)st->nblocks * st->block_samples, sizeof *st->data);
    if (st->seq == NULL || st->data == NULL) {
        al_stream_free(st);
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    if (!al_lock_init(&st->read_lock)) {
        al_stream_free(st);
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    if (!al_lock_init(&st->feed_lock)) {
        al_lock_destroy(&st->read_lock);
        al_stream_free(st);
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    st->locks_inited = 1;
    if (!al_sem_init(&st->sem)) {
        al_stream_free(st);
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    st->sem_inited = 1;
    *out = st;
    return 0;
}

// Synthetic pacing thread: 10 ms chunks at `speed_pct` % of real time until `stop`.
static void al_synth_thread(void *arg) {
    al_stream_t *st = (al_stream_t *)arg;
    while (!A_LOAD(&st->stop, ACQ)) {
        al_synth_produce(st, st->synth_frames);
        if (st->pace_us > 0) {
            al_sleep_us(st->pace_us);
        }
    }
}

// Stops the producer of a stream whose `stop` is set; on return no producer code runs.
static void al_stop_producer(al_stream_t *st) {
    if (st->backend == AL_BACKEND_SYNTH_THREAD) {
        al_thread_join(&st->synth_thread);
    } else if (st->backend == AL_BACKEND_SYSTEM) {
        al_sys_stop(st);
    } else {
        // Fed streams: a feed in progress holds `feed_lock`; once we own it none runs.
        al_lock(&st->feed_lock);
        al_unlock(&st->feed_lock);
    }
}

int32_t pion_audio_loopback_map_osstatus(int32_t status) {
    switch (status) {
    case 0:
        return 0;
    case 0x21686F67: // '!hog' kAudioDevicePermissionsError
        return PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED;
    case 0x21646576: // '!dev' kAudioHardwareBadDeviceError
    case 0x73746F70: // 'stop' kAudioHardwareNotRunningError
    case 0x6E6F7065: // 'nope' kAudioHardwareIllegalOperationError (no output device)
    case 0x21737472: // '!str' kAudioHardwareBadStreamError
        return PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE;
    case 0x756E6F70: // 'unop' kAudioHardwareUnsupportedOperationError
    case 0x77686F3F: // 'who?' kAudioHardwareUnknownPropertyError (no tap support)
        return PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
    case -108: // memFullErr
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    default:
        return PION_AUDIO_LOOPBACK_E_INTERNAL;
    }
}

int32_t pion_audio_loopback_map_hresult(int32_t hr) {
    uint32_t u = (uint32_t)hr;
    if (hr >= 0) {
        return 0;
    }
    switch (u) {
    case 0x80070005u: // E_ACCESSDENIED
        return PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED;
    case 0x8007000Eu: // E_OUTOFMEMORY
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    case 0x80070490u: // HRESULT_FROM_WIN32(ERROR_NOT_FOUND): no default render endpoint
    case 0x88890004u: // AUDCLNT_E_DEVICE_INVALIDATED
    case 0x88890010u: // AUDCLNT_E_SERVICE_NOT_RUNNING
    case 0x8889000Au: // AUDCLNT_E_DEVICE_IN_USE
    case 0x88890026u: // AUDCLNT_E_RESOURCES_INVALIDATED
        return PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE;
    case 0x88890008u: // AUDCLNT_E_UNSUPPORTED_FORMAT
    case 0x80004001u: // E_NOTIMPL
    case 0x80040154u: // REGDB_E_CLASSNOTREG
        return PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
    case 0x80070057u: // E_INVALIDARG
        return PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    default:
        return PION_AUDIO_LOOPBACK_E_INTERNAL;
    }
}

int32_t pion_audio_loopback_map_pa_error(int32_t err) {
    switch (err) {
    case 0:
        return 0;
    case 1: // PA_ERR_ACCESS
    case 9: // PA_ERR_AUTHKEY
        return PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED;
    case 5:  // PA_ERR_NOENTITY (no such source)
    case 6:  // PA_ERR_CONNECTIONREFUSED (no server)
    case 7:  // PA_ERR_PROTOCOL
    case 8:  // PA_ERR_TIMEOUT
    case 11: // PA_ERR_CONNECTIONTERMINATED
    case 12: // PA_ERR_KILLED
    case 13: // PA_ERR_INVALIDSERVER
    case 14: // PA_ERR_MODINITFAILED
    case 15: // PA_ERR_BADSTATE
    case 25: // PA_ERR_IO
    case 26: // PA_ERR_BUSY
        return PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE;
    case 3: // PA_ERR_INVALID
        return PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    case 2:  // PA_ERR_COMMAND
    case 17: // PA_ERR_VERSION
    case 19: // PA_ERR_NOTSUPPORTED
    case 21: // PA_ERR_NOEXTENSION
    case 22: // PA_ERR_OBSOLETE
    case 23: // PA_ERR_NOTIMPLEMENTED
        return PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
    default:
        return PION_AUDIO_LOOPBACK_E_INTERNAL;
    }
}

// --------------------------------------- macOS ------------------------------------------------
#if AL_MACOS
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <unistd.h>

extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);

typedef OSStatus (*al_create_tap_fn)(id description, AudioObjectID *out_tap);
typedef OSStatus (*al_destroy_tap_fn)(AudioObjectID tap);

static al_create_tap_fn al_create_tap(void) {
    return (al_create_tap_fn)dlsym(RTLD_DEFAULT, "AudioHardwareCreateProcessTap");
}
static al_destroy_tap_fn al_destroy_tap(void) {
    return (al_destroy_tap_fn)dlsym(RTLD_DEFAULT, "AudioHardwareDestroyProcessTap");
}

static int al_tap_supported(void) {
    return al_create_tap() != NULL && al_destroy_tap() != NULL && objc_getClass("CATapDescription") != NULL;
}

static id al_msg(id obj, const char *sel) { return ((id(*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel)); }
static id al_msg_id(id obj, const char *sel, id a) {
    return ((id(*)(id, SEL, id))objc_msgSend)(obj, sel_registerName(sel), a);
}
static void al_msg_bool(id obj, const char *sel, BOOL v) {
    ((void (*)(id, SEL, BOOL))objc_msgSend)(obj, sel_registerName(sel), v);
}

static OSStatus al_get_prop(AudioObjectID obj, AudioObjectPropertySelector sel, UInt32 qsize, const void *q,
                            UInt32 size, void *out) {
    AudioObjectPropertyAddress a = {sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    UInt32 sz = size;
    return AudioObjectGetPropertyData(obj, &a, qsize, q, &sz, out);
}

static OSStatus al_ioproc(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in,
                          const AudioTimeStamp *in_time, AudioBufferList *out, const AudioTimeStamp *out_time,
                          void *client) {
    (void)dev;
    (void)now;
    (void)in_time;
    (void)out;
    (void)out_time;
    al_stream_t *st = (al_stream_t *)client;
    A_ADD(&st->sys.cb_active, 1u, SEQ);
    A_STORE(&st->sys.cb_seen, 1u, RLX);
    if (!A_LOAD(&st->stop, SEQ) && in != NULL && in->mNumberBuffers > 0) {
        // Interleaved (one buffer) or non-interleaved (one buffer per channel) int16 / int32 /
        // float32, as classified at open; at most MAX_SOURCE_CH buffers are looked at.
        const void *data[PION_AUDIO_LOOPBACK_MAX_SOURCE_CH];
        uint32_t nch[PION_AUDIO_LOOPBACK_MAX_SOURCE_CH];
        uint32_t bytes[PION_AUDIO_LOOPBACK_MAX_SOURCE_CH];
        uint32_t nbuf = in->mNumberBuffers < PION_AUDIO_LOOPBACK_MAX_SOURCE_CH ? (uint32_t)in->mNumberBuffers
                                                                              : PION_AUDIO_LOOPBACK_MAX_SOURCE_CH;
        for (uint32_t b = 0; b < nbuf; b++) {
            data[b] = in->mBuffers[b].mData;
            nch[b] = in->mBuffers[b].mNumberChannels;
            bytes[b] = in->mBuffers[b].mDataByteSize;
        }
        (void)al_feed_buffers(st, A_LOAD(&st->src_rate, RLX), st->sys.fmt, nbuf, data, nch, bytes);
    }
    A_SUB(&st->sys.cb_active, 1u, SEQ);
    return 0;
}

static CFStringRef al_cfstr(const char *s) { return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8); }

// Builds the process tap, a private tap-only aggregate device and the IOProc; `al_sys_stop`
// undoes it. The aggregate holds the tap and nothing else: no hardware sub-device, so a duplex
// output device (headset, display, USB interface) can never add its microphone to the input.
static int32_t al_sys_open(al_stream_t *st, int exclude_self) {
    al_create_tap_fn create_tap = al_create_tap();
    al_destroy_tap_fn destroy_tap = al_destroy_tap();
    Class cls = objc_getClass("CATapDescription");
    if (create_tap == NULL || destroy_tap == NULL || cls == NULL) {
        return PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
    }
    int32_t rc = 0;
    OSStatus os = 0;
    void *pool = objc_autoreleasePoolPush();
    CFMutableArrayRef excluded = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    CFStringRef tap_uid = NULL;
    CFStringRef agg_uid = NULL;
    CFMutableDictionaryRef agg_desc = NULL;
    id desc = nil;
    st->sys.tap = kAudioObjectUnknown;
    st->sys.agg = kAudioObjectUnknown;
    st->sys.proc = NULL;
    if (excluded == NULL) {
        rc = PION_AUDIO_LOOPBACK_E_NOMEM;
        goto done;
    }
    if (exclude_self) {
        pid_t pid = getpid();
        AudioObjectID self_obj = kAudioObjectUnknown;
        // 'id2p' kAudioHardwarePropertyTranslatePIDToProcessObject (macOS 14). Without this
        // process's object the tap cannot leave it out: refuse (E_SELF_UNAVAILABLE) rather than
        // fall back to a capture that includes this process's own output.
        os = al_get_prop(kAudioObjectSystemObject, 0x69643270, sizeof pid, &pid, sizeof self_obj, &self_obj);
        rc = pion_audio_loopback_map_self_process((int32_t)os, (uint32_t)self_obj);
        if (rc != 0) {
            goto done;
        }
        SInt64 v = (SInt64)self_obj;
        CFNumberRef num = CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
        if (num == NULL) {
            rc = PION_AUDIO_LOOPBACK_E_NOMEM;
            goto done;
        }
        CFArrayAppendValue(excluded, num);
        CFRelease(num);
        // Reported only once this process is really in the exclusion list.
        st->excludes_self = 1;
    }
    // [[CATapDescription alloc] init{Stereo,Mono}GlobalTapButExcludeProcesses:excluded]
    desc = al_msg_id(al_msg((id)cls, "alloc"),
                     st->channels == 2 ? "initStereoGlobalTapButExcludeProcesses:"
                                       : "initMonoGlobalTapButExcludeProcesses:",
                     (id)excluded);
    if (desc == nil) {
        rc = PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
        goto done;
    }
    al_msg_bool(desc, "setPrivate:", YES);
    {
        id uuid = al_msg(desc, "UUID");
        id uuid_str = uuid == nil ? nil : al_msg(uuid, "UUIDString");
        if (uuid_str == nil) {
            rc = PION_AUDIO_LOOPBACK_E_INTERNAL;
            goto done;
        }
        tap_uid = CFStringCreateCopy(NULL, (CFStringRef)uuid_str);
        if (tap_uid == NULL) {
            rc = PION_AUDIO_LOOPBACK_E_NOMEM;
            goto done;
        }
    }
    os = create_tap(desc, &st->sys.tap);
    if (os != 0) {
        st->sys.tap = kAudioObjectUnknown;
        rc = pion_audio_loopback_map_osstatus(os);
        goto done;
    }
    double tap_rate = 0.0;
    {
        AudioStreamBasicDescription fmt;
        memset(&fmt, 0, sizeof fmt);
        // 'tfmt' kAudioTapPropertyFormat
        os = al_get_prop(st->sys.tap, 0x74666D74, 0, NULL, sizeof fmt, &fmt);
        if (os != 0) {
            rc = pion_audio_loopback_map_osstatus(os);
            goto done;
        }
        int32_t cls = fmt.mFormatID == kAudioFormatLinearPCM
                          ? pion_audio_loopback_classify_lpcm(fmt.mFormatFlags, fmt.mBitsPerChannel,
                                                              fmt.mBytesPerFrame, fmt.mChannelsPerFrame)
                          : PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
        if (cls < 0) {
            rc = PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
            goto done;
        }
        st->sys.fmt = cls & 0xFF;
        tap_rate = fmt.mSampleRate;
    }
    {
        char name[96];
        static uint32_t counter = 0;
        uint32_t k = A_ADD(&counter, 1u, RLX);
        snprintf(name, sizeof name, "pion.audio_loopback.%d.%u", (int)getpid(), k);
        agg_uid = al_cfstr(name);
        agg_desc = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFMutableDictionaryRef tap = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                               &kCFTypeDictionaryValueCallBacks);
        int one = 1;
        int zero = 0;
        CFNumberRef n1 = CFNumberCreate(NULL, kCFNumberIntType, &one);
        CFNumberRef n0 = CFNumberCreate(NULL, kCFNumberIntType, &zero);
        CFArrayRef taps = NULL;
        int complete = agg_uid != NULL && agg_desc != NULL && tap != NULL && n1 != NULL && n0 != NULL;
        if (complete) {
            CFDictionarySetValue(tap, CFSTR("uid"), tap_uid);         // kAudioSubTapUIDKey
            CFDictionarySetValue(tap, CFSTR("drift"), kCFBooleanTrue); // kAudioSubTapDriftCompensationKey
            taps = CFArrayCreate(NULL, (const void **)&tap, 1, &kCFTypeArrayCallBacks);
            complete = taps != NULL;
        }
        if (complete) {
            CFDictionarySetValue(agg_desc, CFSTR("name"), agg_uid);
            CFDictionarySetValue(agg_desc, CFSTR("uid"), agg_uid);
            CFDictionarySetValue(agg_desc, CFSTR("private"), n1);
            CFDictionarySetValue(agg_desc, CFSTR("stacked"), n0);
            CFDictionarySetValue(agg_desc, CFSTR("tapautostart"), kCFBooleanTrue);
            CFDictionarySetValue(agg_desc, CFSTR("taps"), taps);
        }
        if (taps != NULL) {
            CFRelease(taps);
        }
        if (n1 != NULL) {
            CFRelease(n1);
        }
        if (n0 != NULL) {
            CFRelease(n0);
        }
        if (tap != NULL) {
            CFRelease(tap);
        }
        if (!complete) {
            rc = PION_AUDIO_LOOPBACK_E_NOMEM;
            goto done;
        }
    }
    os = AudioHardwareCreateAggregateDevice(agg_desc, &st->sys.agg);
    if (os != 0) {
        st->sys.agg = kAudioObjectUnknown;
        rc = pion_audio_loopback_map_osstatus(os);
        goto done;
    }
    {
        // The IOProc runs at the aggregate device's rate; the tap's format is the fallback.
        Float64 agg_rate = 0.0;
        if (al_get_prop(st->sys.agg, kAudioDevicePropertyNominalSampleRate, 0, NULL, sizeof agg_rate, &agg_rate) != 0 ||
            !(agg_rate >= 8000.0 && agg_rate <= 384000.0)) {
            agg_rate = tap_rate;
        }
        if (!(agg_rate >= 8000.0 && agg_rate <= 384000.0)) {
            rc = PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
            goto done;
        }
        A_STORE(&st->src_rate, (int32_t)agg_rate, RLX);
    }
    {
        // The IOProc receives the aggregate device's input stream format: prefer it over the
        // tap's when the HAL reports one ('sfmt' kAudioDevicePropertyStreamFormat, input scope).
        AudioStreamBasicDescription in_fmt;
        memset(&in_fmt, 0, sizeof in_fmt);
        AudioObjectPropertyAddress a = {0x73666D74, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain};
        UInt32 sz = sizeof in_fmt;
        if (AudioObjectGetPropertyData(st->sys.agg, &a, 0, NULL, &sz, &in_fmt) == 0 && sz == sizeof in_fmt) {
            int32_t cls = in_fmt.mFormatID == kAudioFormatLinearPCM
                              ? pion_audio_loopback_classify_lpcm(in_fmt.mFormatFlags, in_fmt.mBitsPerChannel,
                                                                  in_fmt.mBytesPerFrame, in_fmt.mChannelsPerFrame)
                              : PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
            if (cls < 0) {
                rc = PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
                goto done;
            }
            st->sys.fmt = cls & 0xFF;
        }
    }
    os = AudioDeviceCreateIOProcID(st->sys.agg, al_ioproc, st, &st->sys.proc);
    if (os != 0) {
        st->sys.proc = NULL;
        rc = pion_audio_loopback_map_osstatus(os);
        goto done;
    }
    os = AudioDeviceStart(st->sys.agg, st->sys.proc);
    if (os != 0) {
        rc = pion_audio_loopback_map_osstatus(os);
        goto done;
    }
    // Without the System Audio Recording permission (or while its prompt is pending) the HAL
    // accepts the start but never runs the aggregate device: report that instead of a stream
    // that stays silent forever.
    {
        int running = 0;
        for (int i = 0; i < 100 && !running; i++) {
            UInt32 r = 0;
            running = A_LOAD(&st->sys.cb_seen, RLX) != 0 ||
                      (al_get_prop(st->sys.agg, kAudioDevicePropertyDeviceIsRunning, 0, NULL, sizeof r, &r) == 0 &&
                       r != 0);
            if (!running) {
                if (al_cancel_requested(st->open_cancel)) {
                    rc = PION_AUDIO_LOOPBACK_E_CANCELLED;
                    goto done;
                }
                al_sleep_us(AL_OPEN_SLICE_MS * 1000);
            }
        }
        if (!running) {
            rc = PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED;
            goto done;
        }
    }
done:
    if (rc != 0) {
        A_STORE(&st->stop, 1, SEQ);
        if (st->sys.proc != NULL) {
            AudioDeviceStop(st->sys.agg, st->sys.proc);
            AudioDeviceDestroyIOProcID(st->sys.agg, st->sys.proc);
            st->sys.proc = NULL;
        }
        while (A_LOAD(&st->sys.cb_active, SEQ) != 0) {
            al_sleep_us(1000);
        }
        if (st->sys.agg != kAudioObjectUnknown) {
            AudioHardwareDestroyAggregateDevice(st->sys.agg);
            st->sys.agg = kAudioObjectUnknown;
        }
        if (st->sys.tap != kAudioObjectUnknown) {
            destroy_tap(st->sys.tap);
            st->sys.tap = kAudioObjectUnknown;
        }
    }
    if (desc != nil) {
        al_msg(desc, "release");
    }
    if (agg_desc != NULL) {
        CFRelease(agg_desc);
    }
    if (agg_uid != NULL) {
        CFRelease(agg_uid);
    }
    if (tap_uid != NULL) {
        CFRelease(tap_uid);
    }
    if (excluded != NULL) {
        CFRelease(excluded);
    }
    objc_autoreleasePoolPop(pool);
    return rc;
}

static void al_sys_stop(al_stream_t *st) {
    if (st->sys.proc != NULL) {
        AudioDeviceStop(st->sys.agg, st->sys.proc);
        AudioDeviceDestroyIOProcID(st->sys.agg, st->sys.proc);
        st->sys.proc = NULL;
    }
    // The IOProc returns at once once `stop` is set; wait out an invocation already running.
    while (A_LOAD(&st->sys.cb_active, SEQ) != 0) {
        al_sleep_us(1000);
    }
    if (st->sys.agg != kAudioObjectUnknown) {
        AudioHardwareDestroyAggregateDevice(st->sys.agg);
        st->sys.agg = kAudioObjectUnknown;
    }
    if (st->sys.tap != kAudioObjectUnknown) {
        al_destroy_tap_fn destroy_tap = al_destroy_tap();
        if (destroy_tap != NULL) {
            destroy_tap(st->sys.tap);
        }
        st->sys.tap = kAudioObjectUnknown;
    }
}

const char *pion_audio_loopback_backend(void) { return "coreaudio-process-tap"; }
int32_t pion_audio_loopback_probe(void) { return al_tap_supported() ? 0 : PION_AUDIO_LOOPBACK_E_UNSUPPORTED; }
int32_t pion_audio_loopback_can_exclude_self(void) { return al_tap_supported() ? 1 : 0; }

// --------------------------------------- Windows ----------------------------------------------
#elif AL_WIN
#define COBJMACROS
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <objbase.h>

// Local GUID copies, so no `uuid` import library is needed.
static const GUID AL_CLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID AL_IID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID AL_IID_IAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const GUID AL_IID_IAudioCaptureClient = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
static const GUID AL_SUBTYPE_FLOAT = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const GUID AL_SUBTYPE_PCM = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

#define AL_WAVE_FORMAT_PCM        1
#define AL_WAVE_FORMAT_IEEE_FLOAT 3
#define AL_WAVE_FORMAT_EXTENSIBLE 0xFFFE
#define AL_AUDCLNT_BUFFERFLAGS_SILENT 0x2
#define AL_AUDCLNT_S_BUFFER_EMPTY ((HRESULT)0x08890001L)

// Sample format of a mix format: AL_FMT_F32 / AL_FMT_I16, 0 when unsupported.
static int al_wave_fmt(const WAVEFORMATEX *wf) {
    WORD tag = wf->wFormatTag;
    if (tag == AL_WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        GUID sub;
        memcpy(&sub, (const uint8_t *)wf + sizeof(WAVEFORMATEX) + 6, sizeof sub);
        if (memcmp(&sub, &AL_SUBTYPE_FLOAT, sizeof sub) == 0) {
            tag = AL_WAVE_FORMAT_IEEE_FLOAT;
        } else if (memcmp(&sub, &AL_SUBTYPE_PCM, sizeof sub) == 0) {
            tag = AL_WAVE_FORMAT_PCM;
        }
    }
    if (tag == AL_WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) {
        return AL_FMT_F32;
    }
    if (tag == AL_WAVE_FORMAT_PCM && wf->wBitsPerSample == 16) {
        return AL_FMT_I16;
    }
    return 0;
}

static void al_wasapi_thread(void *arg) {
    al_stream_t *st = (al_stream_t *)arg;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int com = SUCCEEDED(hr);
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient *client = NULL;
    IAudioCaptureClient *cap = NULL;
    WAVEFORMATEX *wf = NULL;
    HANDLE ev = NULL;
    int32_t rc = 0;
    int fmt = 0;
    uint32_t nch = 0;
    int started = 0;
    if (!com) {
        rc = pion_audio_loopback_map_hresult((int32_t)hr);
        goto init_done;
    }
    hr = CoCreateInstance(&AL_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &AL_IID_IMMDeviceEnumerator, (void **)&en);
    if (FAILED(hr)) {
        rc = pion_audio_loopback_map_hresult((int32_t)hr);
        goto init_done;
    }
    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
    if (FAILED(hr)) {
        rc = pion_audio_loopback_map_hresult((int32_t)hr);
        goto init_done;
    }
    hr = IMMDevice_Activate(dev, &AL_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    if (FAILED(hr)) {
        rc = pion_audio_loopback_map_hresult((int32_t)hr);
        goto init_done;
    }
    hr = IAudioClient_GetMixFormat(client, &wf);
    if (FAILED(hr)) {
        rc = pion_audio_loopback_map_hresult((int32_t)hr);
        goto init_done;
    }
    fmt = al_wave_fmt(wf);
    nch = wf->nChannels;
    if (fmt == 0 || nch == 0 || nch > PION_AUDIO_LOOPBACK_MAX_SOURCE_CH || wf->nSamplesPerSec < 8000 ||
        wf->nSamplesPerSec > 384000) {
        rc = PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
        goto init_done;
    }
    A_STORE(&st->src_rate, (int32_t)wf->nSamplesPerSec, RLX);
    // 200 ms shared-mode buffer, event driven (the wait below also polls every 100 ms: older
    // Windows releases do not signal loopback events).
    hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 2000000, 0, wf,
                                 NULL);
    if (FAILED(hr)) {
        rc = pion_audio_loopback_map_hresult((int32_t)hr);
        goto init_done;
    }
    ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (ev == NULL) {
        rc = PION_AUDIO_LOOPBACK_E_NOMEM;
        goto init_done;
    }
    hr = IAudioClient_SetEventHandle(client, ev);
    if (FAILED(hr)) {
        rc = pion_audio_loopback_map_hresult((int32_t)hr);
        goto init_done;
    }
    hr = IAudioClient_GetService(client, &AL_IID_IAudioCaptureClient, (void **)&cap);
    if (FAILED(hr)) {
        rc = pion_audio_loopback_map_hresult((int32_t)hr);
        goto init_done;
    }
    hr = IAudioClient_Start(client);
    if (FAILED(hr)) {
        rc = pion_audio_loopback_map_hresult((int32_t)hr);
        goto init_done;
    }
    started = 1;
init_done:
    st->sys.init_status = rc;
    SetEvent(st->sys.init_event);
    if (rc == 0) {
        HANDLE waits[2] = {st->sys.stop_event, ev};
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        int32_t src_rate = (int32_t)wf->nSamplesPerSec;
        for (;;) {
            DWORD w = WaitForMultipleObjects(2, waits, FALSE, 100);
            if (w == WAIT_OBJECT_0 || A_LOAD(&st->stop, ACQ)) {
                break;
            }
            for (;;) {
                UINT32 packet = 0;
                hr = IAudioCaptureClient_GetNextPacketSize(cap, &packet);
                if (FAILED(hr) || packet == 0) {
                    break;
                }
                BYTE *data = NULL;
                UINT32 frames = 0;
                DWORD flags = 0;
                hr = IAudioCaptureClient_GetBuffer(cap, &data, &frames, &flags, NULL, NULL);
                if (FAILED(hr)) {
                    break;
                }
                if (hr == AL_AUDCLNT_S_BUFFER_EMPTY || frames == 0) {
                    // Nothing to read (and nothing to release).
                    hr = S_OK;
                    break;
                }
                al_feed_interleaved(st, src_rate, (flags & AL_AUDCLNT_BUFFERFLAGS_SILENT) ? NULL : data, nch, fmt,
                                    frames);
                IAudioCaptureClient_ReleaseBuffer(cap, frames);
            }
            if (FAILED(hr)) {
                al_fail(st, pion_audio_loopback_map_hresult((int32_t)hr));
                break;
            }
        }
    }
    if (started) {
        IAudioClient_Stop(client);
    }
    if (cap != NULL) {
        IAudioCaptureClient_Release(cap);
    }
    if (client != NULL) {
        IAudioClient_Release(client);
    }
    if (dev != NULL) {
        IMMDevice_Release(dev);
    }
    if (en != NULL) {
        IMMDeviceEnumerator_Release(en);
    }
    if (wf != NULL) {
        CoTaskMemFree(wf);
    }
    if (ev != NULL) {
        CloseHandle(ev);
    }
    if (com) {
        CoUninitialize();
    }
}

static int32_t al_sys_open(al_stream_t *st, int exclude_self) {
    (void)exclude_self; // the default-endpoint loopback carries every process's output
    st->sys.stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    st->sys.init_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (st->sys.stop_event == NULL || st->sys.init_event == NULL) {
        if (st->sys.stop_event != NULL) {
            CloseHandle(st->sys.stop_event);
        }
        if (st->sys.init_event != NULL) {
            CloseHandle(st->sys.init_event);
        }
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    if (!al_thread_start(&st->sys.thread, al_wasapi_thread, st)) {
        CloseHandle(st->sys.stop_event);
        CloseHandle(st->sys.init_event);
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    WaitForSingleObject(st->sys.init_event, INFINITE);
    int32_t rc = st->sys.init_status;
    if (rc != 0) {
        al_thread_join(&st->sys.thread);
        CloseHandle(st->sys.stop_event);
        CloseHandle(st->sys.init_event);
    }
    return rc;
}

static void al_sys_stop(al_stream_t *st) {
    SetEvent(st->sys.stop_event);
    al_thread_join(&st->sys.thread);
    CloseHandle(st->sys.stop_event);
    CloseHandle(st->sys.init_event);
}

const char *pion_audio_loopback_backend(void) { return "wasapi-loopback"; }
int32_t pion_audio_loopback_probe(void) { return 0; }
int32_t pion_audio_loopback_can_exclude_self(void) { return 0; }

// --------------------------------------- Linux ------------------------------------------------
#elif AL_LINUX
#include <dlfcn.h>

// libpulse's asynchronous API, loaded with dlopen (never linked). The stream is driven by a
// `pa_threaded_mainloop`: the read callback (our producer) runs on its thread, and stopping the
// mainloop joins that thread whatever the sink is doing (playing, idle, suspended), so `close`
// never waits on audio.
typedef struct al_pa_sample_spec {
    int format;
    uint32_t rate;
    uint8_t channels;
} al_pa_sample_spec;
typedef struct al_pa_buffer_attr {
    uint32_t maxlength;
    uint32_t tlength;
    uint32_t prebuf;
    uint32_t minreq;
    uint32_t fragsize;
} al_pa_buffer_attr;
#define AL_PA_SAMPLE_FLOAT32LE      5
#define AL_PA_CONTEXT_NOAUTOSPAWN   0x0001
#define AL_PA_CONTEXT_READY         4
#define AL_PA_CONTEXT_FAILED        5
#define AL_PA_CONTEXT_TERMINATED    6
#define AL_PA_STREAM_READY          2
#define AL_PA_STREAM_FAILED         3
#define AL_PA_STREAM_TERMINATED     4
#define AL_PA_STREAM_ADJUST_LATENCY 0x2000

typedef void (*al_pa_ctx_cb)(void *ctx, void *user);
typedef void (*al_pa_stream_cb)(void *s, void *user);
typedef void (*al_pa_read_cb)(void *s, size_t nbytes, void *user);

static struct {
    void *(*ml_new)(void);
    int (*ml_start)(void *);
    void (*ml_stop)(void *);
    void (*ml_free)(void *);
    void (*ml_lock)(void *);
    void (*ml_unlock)(void *);
    void (*ml_wait)(void *);
    void (*ml_signal)(void *, int);
    void *(*ml_get_api)(void *);
    void *(*ctx_new)(void *, const char *);
    void (*ctx_set_state_cb)(void *, al_pa_ctx_cb, void *);
    int (*ctx_connect)(void *, const char *, int, const void *);
    int (*ctx_get_state)(void *);
    int (*ctx_errno)(void *);
    void (*ctx_disconnect)(void *);
    void (*ctx_unref)(void *);
    void *(*s_new)(void *, const char *, const al_pa_sample_spec *, const void *);
    void (*s_set_state_cb)(void *, al_pa_stream_cb, void *);
    void (*s_set_read_cb)(void *, al_pa_read_cb, void *);
    int (*s_connect_record)(void *, const char *, const al_pa_buffer_attr *, int);
    int (*s_get_state)(void *);
    int (*s_peek)(void *, const void **, size_t *);
    int (*s_drop)(void *);
    int (*s_disconnect)(void *);
    void (*s_unref)(void *);
} g_pa;
static al_lock_t g_pa_lock = AL_LOCK_INIT;
static int g_pa_tried;
static int g_pa_ok;

#define AL_PA_SYM(field, name)                                                                     \
    do {                                                                                           \
        void *sym_ = dlsym(lib, name);                                                             \
        if (sym_ == NULL) {                                                                        \
            ok = 0;                                                                                \
        }                                                                                          \
        memcpy(&g_pa.field, &sym_, sizeof sym_);                                                   \
    } while (0)

// Loads libpulse once (kept loaded: no library code may be unmapped under a running thread).
static int al_pa_load(void) {
    al_lock(&g_pa_lock);
    if (!g_pa_tried) {
        g_pa_tried = 1;
        void *lib = dlopen("libpulse.so.0", RTLD_NOW | RTLD_LOCAL);
        if (lib != NULL) {
            int ok = 1;
            AL_PA_SYM(ml_new, "pa_threaded_mainloop_new");
            AL_PA_SYM(ml_start, "pa_threaded_mainloop_start");
            AL_PA_SYM(ml_stop, "pa_threaded_mainloop_stop");
            AL_PA_SYM(ml_free, "pa_threaded_mainloop_free");
            AL_PA_SYM(ml_lock, "pa_threaded_mainloop_lock");
            AL_PA_SYM(ml_unlock, "pa_threaded_mainloop_unlock");
            AL_PA_SYM(ml_wait, "pa_threaded_mainloop_wait");
            AL_PA_SYM(ml_signal, "pa_threaded_mainloop_signal");
            AL_PA_SYM(ml_get_api, "pa_threaded_mainloop_get_api");
            AL_PA_SYM(ctx_new, "pa_context_new");
            AL_PA_SYM(ctx_set_state_cb, "pa_context_set_state_callback");
            AL_PA_SYM(ctx_connect, "pa_context_connect");
            AL_PA_SYM(ctx_get_state, "pa_context_get_state");
            AL_PA_SYM(ctx_errno, "pa_context_errno");
            AL_PA_SYM(ctx_disconnect, "pa_context_disconnect");
            AL_PA_SYM(ctx_unref, "pa_context_unref");
            AL_PA_SYM(s_new, "pa_stream_new");
            AL_PA_SYM(s_set_state_cb, "pa_stream_set_state_callback");
            AL_PA_SYM(s_set_read_cb, "pa_stream_set_read_callback");
            AL_PA_SYM(s_connect_record, "pa_stream_connect_record");
            AL_PA_SYM(s_get_state, "pa_stream_get_state");
            AL_PA_SYM(s_peek, "pa_stream_peek");
            AL_PA_SYM(s_drop, "pa_stream_drop");
            AL_PA_SYM(s_disconnect, "pa_stream_disconnect");
            AL_PA_SYM(s_unref, "pa_stream_unref");
            if (ok) {
                g_pa_ok = 1;
            } else {
                dlclose(lib);
            }
        }
    }
    int ok = g_pa_ok;
    al_unlock(&g_pa_lock);
    return ok;
}

// Mainloop thread: records the state and wakes `open`; fails the stream once it is published
// if the server goes.
static void al_pa_ctx_state(void *ctx, void *user) {
    al_stream_t *st = (al_stream_t *)user;
    int state = g_pa.ctx_get_state(ctx);
    A_STORE(&st->sys.ctx_state, state, SEQ);
    if (state == AL_PA_CONTEXT_FAILED || state == AL_PA_CONTEXT_TERMINATED) {
        if (A_LOAD(&st->src_rate, RLX) != 0) {
            al_fail(st, PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE);
        }
    }
    al_sem_post(&st->sys.wake);
}

static void al_pa_stream_state(void *s, void *user) {
    al_stream_t *st = (al_stream_t *)user;
    int state = g_pa.s_get_state(s);
    A_STORE(&st->sys.s_state, state, SEQ);
    if (state == AL_PA_STREAM_FAILED || state == AL_PA_STREAM_TERMINATED) {
        if (A_LOAD(&st->src_rate, RLX) != 0) {
            al_fail(st, PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE);
        }
    }
    al_sem_post(&st->sys.wake);
}

// Waits (without the mainloop lock) until `*state` is `ready` (0), failed or terminated (the
// server's error), or the open's deadline / cancel token says to stop.
static int32_t al_pa_wait_state(al_stream_t *st, int32_t *state, int ready, int failed, int terminated,
                                int64_t deadline_ms);

// The producer: drains every fragment the server delivered (holes become silence).
static void al_pa_read(void *s, size_t nbytes, void *user) {
    (void)nbytes;
    al_stream_t *st = (al_stream_t *)user;
    size_t frame_bytes = (size_t)st->channels * sizeof(float);
    for (;;) {
        const void *data = NULL;
        size_t n = 0;
        if (g_pa.s_peek(s, &data, &n) < 0 || n == 0) {
            return;
        }
        if (!A_LOAD(&st->stop, ACQ)) {
            uint32_t frames = (uint32_t)(n / frame_bytes);
            al_feed_interleaved(st, st->rate, data, (uint32_t)st->channels, AL_FMT_F32, frames);
        }
        g_pa.s_drop(s);
    }
}

static void al_sys_stop(al_stream_t *st);

static int32_t al_pa_error(al_stream_t *st) {
    int32_t rc = st->sys.ctx != NULL ? pion_audio_loopback_map_pa_error(g_pa.ctx_errno(st->sys.ctx)) : 0;
    return rc != 0 && rc != PION_AUDIO_LOOPBACK_E_INTERNAL ? rc : PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE;
}

static int32_t al_pa_wait_state(al_stream_t *st, int32_t *state, int ready, int failed, int terminated,
                                int64_t deadline_ms) {
    for (;;) {
        int s = A_LOAD(state, SEQ);
        if (s == ready) {
            return 0;
        }
        if (s == failed || s == terminated) {
            g_pa.ml_lock(st->sys.ml);
            int32_t rc = al_pa_error(st);
            g_pa.ml_unlock(st->sys.ml);
            return rc;
        }
        int32_t why = al_open_expired(st, deadline_ms);
        if (why != 0) {
            return why;
        }
        // A state change posts `wake` after storing the state, so it is never missed.
        al_sem_wait_ms(&st->sys.wake, al_open_slice(deadline_ms));
    }
}

static int32_t al_sys_open(al_stream_t *st, int exclude_self) {
    (void)exclude_self; // a sink monitor carries every client's output
    if (!al_pa_load()) {
        return PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
    }
    // The whole handshake (context, then record stream) shares one deadline.
    int64_t deadline = st->open_timeout_ms < 0 ? -1 : al_now_ms() + st->open_timeout_ms;
    int32_t rc = 0;
    if (!al_sem_init(&st->sys.wake)) {
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    st->sys.wake_inited = 1;
    st->sys.ml = g_pa.ml_new();
    if (st->sys.ml == NULL) {
        al_sys_stop(st);
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    st->sys.ctx = g_pa.ctx_new(g_pa.ml_get_api(st->sys.ml), "pion-audio-loopback");
    if (st->sys.ctx == NULL) {
        al_sys_stop(st);
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    g_pa.ctx_set_state_cb(st->sys.ctx, al_pa_ctx_state, st);
    if (g_pa.ctx_connect(st->sys.ctx, NULL, AL_PA_CONTEXT_NOAUTOSPAWN, NULL) < 0) {
        rc = al_pa_error(st);
        al_sys_stop(st);
        return rc;
    }
    if (g_pa.ml_start(st->sys.ml) < 0) {
        al_sys_stop(st);
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    st->sys.started = 1;
    // The state may have changed before the callback could see it recorded: seed it once.
    g_pa.ml_lock(st->sys.ml);
    A_STORE(&st->sys.ctx_state, g_pa.ctx_get_state(st->sys.ctx), SEQ);
    g_pa.ml_unlock(st->sys.ml);
    rc = al_pa_wait_state(st, &st->sys.ctx_state, AL_PA_CONTEXT_READY, AL_PA_CONTEXT_FAILED,
                          AL_PA_CONTEXT_TERMINATED, deadline);
    if (rc == 0) {
        g_pa.ml_lock(st->sys.ml);
        // The server converts to the target rate / channels, so the pipeline passes through.
        al_pa_sample_spec ss = {AL_PA_SAMPLE_FLOAT32LE, (uint32_t)st->rate, (uint8_t)st->channels};
        uint32_t block_bytes = st->block_samples * (uint32_t)sizeof(float);
        al_pa_buffer_attr attr = {(uint32_t)-1, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1, block_bytes};
        st->sys.stream = g_pa.s_new(st->sys.ctx, "loopback", &ss, NULL);
        if (st->sys.stream == NULL) {
            rc = al_pa_error(st);
        } else {
            g_pa.s_set_state_cb(st->sys.stream, al_pa_stream_state, st);
            g_pa.s_set_read_cb(st->sys.stream, al_pa_read, st);
            if (g_pa.s_connect_record(st->sys.stream, "@DEFAULT_MONITOR@", &attr, AL_PA_STREAM_ADJUST_LATENCY) < 0) {
                rc = al_pa_error(st);
            } else {
                A_STORE(&st->sys.s_state, g_pa.s_get_state(st->sys.stream), SEQ);
            }
        }
        g_pa.ml_unlock(st->sys.ml);
    }
    if (rc == 0) {
        rc = al_pa_wait_state(st, &st->sys.s_state, AL_PA_STREAM_READY, AL_PA_STREAM_FAILED, AL_PA_STREAM_TERMINATED,
                              deadline);
    }
    if (rc == 0) {
        // From here on a server failure fails the stream (readers get DEVICE_UNAVAILABLE).
        A_STORE(&st->src_rate, st->rate, RLX);
    }
    if (rc != 0) {
        A_STORE(&st->stop, 1, SEQ);
        al_sys_stop(st);
    }
    return rc;
}

// Detaches the callbacks under the mainloop lock, stops (joins) the mainloop thread, then frees
// the stream, the context and the mainloop: no callback runs after this returns.
static void al_sys_stop(al_stream_t *st) {
    if (st->sys.ml == NULL) {
        if (st->sys.wake_inited) {
            al_sem_destroy(&st->sys.wake);
            st->sys.wake_inited = 0;
        }
        return;
    }
    if (st->sys.started) {
        g_pa.ml_lock(st->sys.ml);
    }
    if (st->sys.stream != NULL) {
        g_pa.s_set_read_cb(st->sys.stream, NULL, NULL);
        g_pa.s_set_state_cb(st->sys.stream, NULL, NULL);
        g_pa.s_disconnect(st->sys.stream);
    }
    if (st->sys.ctx != NULL) {
        g_pa.ctx_set_state_cb(st->sys.ctx, NULL, NULL);
        g_pa.ctx_disconnect(st->sys.ctx);
    }
    if (st->sys.started) {
        g_pa.ml_unlock(st->sys.ml);
        g_pa.ml_stop(st->sys.ml);
        st->sys.started = 0;
    }
    if (st->sys.stream != NULL) {
        g_pa.s_unref(st->sys.stream);
        st->sys.stream = NULL;
    }
    if (st->sys.ctx != NULL) {
        g_pa.ctx_unref(st->sys.ctx);
        st->sys.ctx = NULL;
    }
    g_pa.ml_free(st->sys.ml);
    st->sys.ml = NULL;
    // The mainloop thread is joined: no callback can post `wake` any more.
    if (st->sys.wake_inited) {
        al_sem_destroy(&st->sys.wake);
        st->sys.wake_inited = 0;
    }
}

const char *pion_audio_loopback_backend(void) { return "pulse-monitor"; }
int32_t pion_audio_loopback_probe(void) { return al_pa_load() ? 0 : PION_AUDIO_LOOPBACK_E_UNSUPPORTED; }
int32_t pion_audio_loopback_can_exclude_self(void) { return 0; }

// --------------------------------------- others -----------------------------------------------
#else
static int32_t al_sys_open(al_stream_t *st, int exclude_self) {
    (void)st;
    (void)exclude_self;
    return PION_AUDIO_LOOPBACK_E_UNSUPPORTED;
}
static void al_sys_stop(al_stream_t *st) { (void)st; }

const char *pion_audio_loopback_backend(void) { return "none"; }
int32_t pion_audio_loopback_probe(void) { return PION_AUDIO_LOOPBACK_E_UNSUPPORTED; }
int32_t pion_audio_loopback_can_exclude_self(void) { return 0; }
#endif

// ---------------------------------------------------------------------------------------------
// 6. Public entry points
// ---------------------------------------------------------------------------------------------

int64_t pion_audio_loopback_open(int32_t sample_rate, int32_t channels, int32_t frame_ms, int32_t ring_ms,
                                 int32_t exclude_self) {
    return pion_audio_loopback_open_ex(sample_rate, channels, frame_ms, ring_ms, exclude_self,
                                       PION_AUDIO_LOOPBACK_OPEN_TIMEOUT_MS, 0);
}

int64_t pion_audio_loopback_open_ex(int32_t sample_rate, int32_t channels, int32_t frame_ms, int32_t ring_ms,
                                    int32_t exclude_self, int32_t timeout_ms, int64_t cancel) {
    if ((exclude_self != 0 && exclude_self != 1) || timeout_ms == 0 || timeout_ms < -1 ||
        timeout_ms > PION_AUDIO_LOOPBACK_MAX_TIMEOUT_MS || cancel < 0) {
        return PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    }
    if (cancel != 0) {
        int32_t cs = pion_audio_loopback_cancel_state(cancel);
        if (cs < 0) {
            return cs;
        }
        if (cs == 1) {
            return PION_AUDIO_LOOPBACK_E_CANCELLED;
        }
    }
    al_stream_t *st = NULL;
    int32_t rc = al_stream_new(sample_rate, channels, frame_ms, ring_ms, &st);
    if (rc != 0) {
        return rc;
    }
    st->backend = AL_BACKEND_SYSTEM;
    st->open_timeout_ms = timeout_ms;
    st->open_cancel = cancel;
    rc = al_sys_open(st, exclude_self);
    if (rc != 0) {
        al_stream_free(st);
        return rc;
    }
    int64_t h = al_publish(st);
    if (h <= 0) {
        A_STORE(&st->stop, 1, SEQ);
        al_sys_stop(st);
        al_stream_free(st);
    }
    return h;
}

int64_t pion_audio_loopback_open_synthetic(int32_t sample_rate, int32_t channels, int32_t frame_ms, int32_t ring_ms,
                                           int32_t source_rate, int32_t source_channels, int32_t tone_hz,
                                           int32_t speed_pct) {
    if (source_rate < 8000 || source_rate > 384000 || source_channels < 1 ||
        source_channels > PION_AUDIO_LOOPBACK_MAX_SOURCE_CH || tone_hz < 1 || tone_hz > 20000 || speed_pct < 0 ||
        speed_pct > 100000) {
        return PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    }
    al_stream_t *st = NULL;
    int32_t rc = al_stream_new(sample_rate, channels, frame_ms, ring_ms, &st);
    if (rc != 0) {
        return rc;
    }
    st->src_rate = source_rate;
    st->src_channels = source_channels;
    st->phase_inc = (uint32_t)(((uint64_t)tone_hz << 32) / (uint64_t)source_rate);
    st->synth_frames = (uint32_t)(source_rate / 100);
    st->synth_buf = (float *)malloc((size_t)st->synth_frames * (size_t)source_channels * sizeof(float));
    if (st->synth_buf == NULL) {
        al_stream_free(st);
        return PION_AUDIO_LOOPBACK_E_NOMEM;
    }
    st->backend = speed_pct == 0 ? AL_BACKEND_SYNTH_FED : AL_BACKEND_SYNTH_THREAD;
    if (speed_pct > 0) {
        st->pace_us = (int64_t)10000 * 100 / speed_pct;
        if (!al_thread_start(&st->synth_thread, al_synth_thread, st)) {
            al_stream_free(st);
            return PION_AUDIO_LOOPBACK_E_NOMEM;
        }
    }
    int64_t h = al_publish(st);
    if (h <= 0) {
        A_STORE(&st->stop, 1, SEQ);
        al_stop_producer(st);
        al_stream_free(st);
    }
    return h;
}

// Pins a fed synthetic stream and takes its `feed_lock`.
static al_slot_t *al_pin_fed(int64_t h, int32_t *rc) {
    al_slot_t *s = al_pin(h, rc);
    if (s == NULL) {
        return NULL;
    }
    if (s->obj->backend != AL_BACKEND_SYNTH_FED) {
        al_unpin(s);
        *rc = PION_AUDIO_LOOPBACK_E_INVALID_ARG;
        return NULL;
    }
    al_lock(&s->obj->feed_lock);
    return s;
}

int32_t pion_audio_loopback_synthetic_feed(int64_t h, int32_t frames) {
    int32_t rc = 0;
    al_slot_t *s = al_pin_fed(h, &rc);
    if (s == NULL) {
        return rc;
    }
    al_stream_t *st = s->obj;
    if (frames <= 0 || frames > st->src_rate * 10) {
        rc = PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    } else if (A_LOAD(&st->stop, ACQ)) {
        rc = PION_AUDIO_LOOPBACK_E_CLOSED;
    } else {
        al_synth_produce(st, (uint32_t)frames);
        rc = frames;
    }
    al_unlock(&st->feed_lock);
    al_unpin(s);
    return rc;
}

int32_t pion_audio_loopback_inject_f32(int64_t h, const uint8_t *data, int64_t data_len, int32_t frames) {
    int32_t rc = 0;
    al_slot_t *s = al_pin_fed(h, &rc);
    if (s == NULL) {
        return rc;
    }
    al_stream_t *st = s->obj;
    if (frames <= 0 || frames > st->src_rate * 10 || data == NULL || data_len < 0 ||
        (int64_t)frames * st->src_channels * 4 > data_len) {
        rc = PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    } else if (A_LOAD(&st->stop, ACQ)) {
        rc = PION_AUDIO_LOOPBACK_E_CLOSED;
    } else {
        al_feed_interleaved(st, st->src_rate, data, (uint32_t)st->src_channels, AL_FMT_F32, (uint32_t)frames);
        rc = frames;
    }
    al_unlock(&st->feed_lock);
    al_unpin(s);
    return rc;
}

int32_t pion_audio_loopback_inject_buffers(int64_t h, int32_t fmt, int32_t nbuf, const void *const *data,
                                           const uint32_t *channels, const uint32_t *bytes) {
    if ((fmt != AL_FMT_F32 && fmt != AL_FMT_I16 && fmt != AL_FMT_I32) || nbuf < 1 ||
        nbuf > PION_AUDIO_LOOPBACK_MAX_SOURCE_CH || data == NULL || channels == NULL || bytes == NULL) {
        return PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    }
    int32_t rc = 0;
    al_slot_t *s = al_pin_fed(h, &rc);
    if (s == NULL) {
        return rc;
    }
    al_stream_t *st = s->obj;
    rc = 0; // al_pin leaves its failure status in `rc`
    uint32_t total = 0;
    uint64_t frames = UINT64_MAX;
    size_t width = al_fmt_width(fmt);
    for (int32_t b = 0; b < nbuf && rc == 0; b++) {
        if (channels[b] == 0 || data[b] == NULL || bytes[b] % (width * channels[b]) != 0) {
            rc = PION_AUDIO_LOOPBACK_E_INVALID_ARG;
            break;
        }
        total += channels[b];
        uint64_t f = bytes[b] / (width * channels[b]);
        if (f < frames) {
            frames = f;
        }
    }
    if (rc == 0 && (total != (uint32_t)st->src_channels || frames == 0 || frames > (uint64_t)st->src_rate * 10u)) {
        rc = PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    }
    if (rc == 0) {
        if (A_LOAD(&st->stop, ACQ)) {
            rc = PION_AUDIO_LOOPBACK_E_CLOSED;
        } else {
            rc = (int32_t)al_feed_buffers(st, st->src_rate, fmt, (uint32_t)nbuf, data, channels, bytes);
        }
    }
    al_unlock(&st->feed_lock);
    al_unpin(s);
    return rc;
}

static int32_t al_read_entry(int64_t h, uint8_t *out, int64_t out_len, int32_t timeout_ms, int fmt) {
    if (out == NULL || out_len < 0 || timeout_ms < -1 || timeout_ms > PION_AUDIO_LOOPBACK_MAX_TIMEOUT_MS) {
        return PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    }
    int32_t rc = 0;
    al_slot_t *s = al_pin(h, &rc);
    if (s == NULL) {
        return rc;
    }
    al_stream_t *st = s->obj;
    int64_t need = (int64_t)st->block_samples * (fmt == AL_FMT_F32 ? 4 : 2);
    if (out_len < need) {
        rc = PION_AUDIO_LOOPBACK_E_BUFFER_TOO_SMALL;
    } else {
        rc = al_read(st, out, fmt, timeout_ms);
    }
    al_unpin(s);
    return rc;
}

int32_t pion_audio_loopback_read_f32(int64_t h, uint8_t *out, int64_t out_len, int32_t timeout_ms) {
    return al_read_entry(h, out, out_len, timeout_ms, AL_FMT_F32);
}

int32_t pion_audio_loopback_read_i16(int64_t h, uint8_t *out, int64_t out_len, int32_t timeout_ms) {
    return al_read_entry(h, out, out_len, timeout_ms, AL_FMT_I16);
}

int32_t pion_audio_loopback_stats(int64_t h, int64_t *out) {
    if (out == NULL) {
        return PION_AUDIO_LOOPBACK_E_INVALID_ARG;
    }
    int32_t rc = 0;
    al_slot_t *s = al_pin(h, &rc);
    if (s == NULL) {
        return rc;
    }
    al_stream_t *st = s->obj;
    out[PION_AUDIO_LOOPBACK_STAT_CAPTURED] = (int64_t)A_LOAD(&st->captured, RLX);
    out[PION_AUDIO_LOOPBACK_STAT_READ] = (int64_t)A_LOAD(&st->frames_read, RLX);
    out[PION_AUDIO_LOOPBACK_STAT_DROPPED] = (int64_t)A_LOAD(&st->frames_dropped, RLX);
    out[PION_AUDIO_LOOPBACK_STAT_SAMPLE_RATE] = st->rate;
    out[PION_AUDIO_LOOPBACK_STAT_CHANNELS] = st->channels;
    out[PION_AUDIO_LOOPBACK_STAT_FRAME_SAMPLES] = st->block_frames;
    out[PION_AUDIO_LOOPBACK_STAT_EXCLUDES_SELF] = st->excludes_self;
    out[PION_AUDIO_LOOPBACK_STAT_SOURCE_RATE] = A_LOAD(&st->src_rate, RLX);
    al_unpin(s);
    return 0;
}

int32_t pion_audio_loopback_close(int64_t h) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!al_decode_handle(h, &idx, &gen)) {
        return PION_AUDIO_LOOPBACK_E_BAD_HANDLE;
    }
    al_slot_t *s = &g_slots[idx];
    al_lock(&g_table_lock);
    if (gen > s->gen) {
        // Never handed out: forged.
        al_unlock(&g_table_lock);
        return PION_AUDIO_LOOPBACK_E_BAD_HANDLE;
    }
    uint64_t st = A_LOAD(&s->state, ACQ);
    for (;;) {
        if (!s->in_use || (st >> AL_ST_GEN_SHIFT) != gen) {
            // Already closed (the slot may hold a newer stream now).
            al_unlock(&g_table_lock);
            return 0;
        }
        if ((st & AL_ST_CLOSING) != 0) {
            // Another close of this stream runs: wait until it is gone.
            while (s->in_use && (A_LOAD(&s->state, ACQ) >> AL_ST_GEN_SHIFT) == gen) {
                al_cond_wait(&g_table_cond, &g_table_lock);
            }
            al_unlock(&g_table_lock);
            return 0;
        }
        if (A_CAS(&s->state, &st, st | AL_ST_CLOSING)) {
            break;
        }
    }
    al_stream_t *stream = s->obj;
    al_unlock(&g_table_lock);

    // We own the close: no new pins. Stop the producer, wake blocked readers, then drain.
    A_STORE(&stream->stop, 1, SEQ);
    al_stop_producer(stream);
    uint32_t waiting = A_LOAD(&stream->waiters, SEQ);
    for (uint32_t i = 0; i <= waiting; i++) {
        al_sem_post(&stream->sem);
    }

    al_lock(&g_table_lock);
    while ((A_LOAD(&s->state, ACQ) & AL_ST_INFLIGHT) != 0) {
        al_cond_wait(&g_table_cond, &g_table_lock);
    }
    s->obj = NULL;
    s->in_use = 0;
    // Later pins of this handle see a foreign generation: `E_BAD_HANDLE`.
    A_STORE(&s->state, 0, REL);
    if (gen >= AL_MAX_GEN) {
        s->retired = 1;
    }
    al_cond_broadcast(&g_table_cond);
    al_unlock(&g_table_lock);
    al_stream_free(stream);
    return 0;
}
