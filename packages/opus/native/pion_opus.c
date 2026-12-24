// Cross-platform C11 FFI bridge over `libopus` (RFC 6716): the vendored copy that
// `pion_opus_{celt,silk,opus}.c` compile, or the host's own (`-DPION_OPUS_EXTERNAL`).
//
// Handle safety: handles are `generation << 16 | (slot + 1)`; each slot carries one atomic word
// `generation << 17 | closing << 16 | inflight`, so an operation validates and pins its handle
// with a single compare-and-swap and then serializes on the slot's `conn_lock` (a libopus
// decoder or encoder is a mutable state object). `close` sets `closing` under `g_table_lock`,
// waits on the table condition variable until `inflight` drains, then destroys the libopus
// object outside every lock. `conn_lock` is never held while taking `g_table_lock`.
//
// Every argument is validated before libopus sees it: packet lengths (`0 <= len <= 1275 * 48`,
// no NULL data with a length), frame sizes (positive, at most 120 ms, and exactly one of the
// RFC 6716 frame durations when encoding or concealing), buffer capacities and alignment, and
// the packet's own duration against the caller's frame size. Allocation failures return
// `PION_OPUS_E_NOMEM`; nothing aborts.

#include "pion_opus.h"

#if defined(PION_OPUS_BUNDLED)
// The vendored libopus (every `[link.<target>]`): never a header found on the system.
#include "vendor/include/opus.h"
#elif defined(__has_include)
#if __has_include(<opus/opus.h>)
#include <opus/opus.h>
#else
#include <opus.h>
#endif
#else
#include <opus.h>
#endif

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#error "pion_opus exposes little-endian PCM bytes and supports little-endian targets only"
#endif

// ---------------------------------------------------------------------------------------------
// Platform layer: locks and atomics
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef SRWLOCK pion_opus_lock_t;
typedef CONDITION_VARIABLE pion_opus_cond_t;
#define PION_OPUS_LOCK_INIT SRWLOCK_INIT
#define PION_OPUS_COND_INIT CONDITION_VARIABLE_INIT
static int pion_opus_lock_init(pion_opus_lock_t *l) {
    InitializeSRWLock(l);
    return 1;
}
static void pion_opus_lock(pion_opus_lock_t *l) { AcquireSRWLockExclusive(l); }
static void pion_opus_unlock(pion_opus_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void pion_opus_cond_wait(pion_opus_cond_t *c, pion_opus_lock_t *l) {
    SleepConditionVariableSRW(c, l, INFINITE, 0);
}
static void pion_opus_cond_broadcast(pion_opus_cond_t *c) { WakeAllConditionVariable(c); }
#else
#include <pthread.h>

typedef pthread_mutex_t pion_opus_lock_t;
typedef pthread_cond_t pion_opus_cond_t;
#define PION_OPUS_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PION_OPUS_COND_INIT PTHREAD_COND_INITIALIZER
static int pion_opus_lock_init(pion_opus_lock_t *l) { return pthread_mutex_init(l, NULL) == 0; }
static void pion_opus_lock(pion_opus_lock_t *l) { pthread_mutex_lock(l); }
static void pion_opus_unlock(pion_opus_lock_t *l) { pthread_mutex_unlock(l); }
static void pion_opus_cond_wait(pion_opus_cond_t *c, pion_opus_lock_t *l) { pthread_cond_wait(c, l); }
static void pion_opus_cond_broadcast(pion_opus_cond_t *c) { pthread_cond_broadcast(c); }
#endif

#if defined(_MSC_VER) && !defined(__clang__)
static uint64_t a_load64(volatile uint64_t *p) {
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
}
static void a_store64(volatile uint64_t *p, uint64_t v) {
    InterlockedExchange64((volatile LONG64 *)p, (LONG64)v);
}
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    LONG64 prev = InterlockedCompareExchange64((volatile LONG64 *)p, (LONG64)desired, (LONG64)*expected);
    if ((uint64_t)prev == *expected) {
        return 1;
    }
    *expected = (uint64_t)prev;
    return 0;
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)p, -(LONG64)v);
}
#else
static uint64_t a_load64(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void a_store64(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    return __atomic_compare_exchange_n(p, expected, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return __atomic_fetch_sub(p, v, __ATOMIC_ACQ_REL);
}
#endif

// ---------------------------------------------------------------------------------------------
// Handle table
// ---------------------------------------------------------------------------------------------

#define PION_OPUS_MAX_HANDLES  4096u
#define PION_OPUS_MAX_GEN      (((uint64_t)1u << 47) - 1u)
#define PION_OPUS_ST_CLOSING   ((uint64_t)1u << 16)
#define PION_OPUS_ST_INFLIGHT  ((uint64_t)0xFFFFu)
#define PION_OPUS_ST_GEN_SHIFT 17

#define PION_OPUS_KIND_DECODER 1u
#define PION_OPUS_KIND_ENCODER 2u

typedef struct pion_opus_slot {
    volatile uint64_t state;    // generation << 17 | closing << 16 | inflight
    pion_opus_lock_t conn_lock; // serializes every libopus call on this object
    void *obj;                  // OpusDecoder * / OpusEncoder * (immutable while published)
    uint32_t kind;              // PION_OPUS_KIND_* (immutable while published)
    int32_t sample_rate;        // immutable while published
    int32_t channels;           // immutable while published
    uint64_t gen;               // last generation handed out (g_table_lock)
    uint8_t in_use;             // g_table_lock
    uint8_t retired;            // g_table_lock
    uint8_t lock_inited;        // g_table_lock
} pion_opus_slot_t;

static pion_opus_lock_t g_table_lock = PION_OPUS_LOCK_INIT;
static pion_opus_cond_t g_table_cond = PION_OPUS_COND_INIT;
static pion_opus_slot_t g_slots[PION_OPUS_MAX_HANDLES];

static int64_t encode_handle(uint32_t slot, uint64_t gen) {
    return (int64_t)((gen << 16) | (uint64_t)(slot + 1u));
}

static int decode_handle(int64_t h, uint32_t *out_slot, uint64_t *out_gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t raw_slot = (uint32_t)(u & 0xFFFFu);
    uint64_t gen = u >> 16;
    if (raw_slot == 0 || raw_slot > PION_OPUS_MAX_HANDLES || gen == 0 || gen > PION_OPUS_MAX_GEN) {
        return 0;
    }
    *out_slot = raw_slot - 1u;
    *out_gen = gen;
    return 1;
}

// Pins a live handle of `kind` (one CAS), then takes its `conn_lock`. Returns NULL for forged,
// stale, closing, wrong-kind or saturated handles.
static pion_opus_slot_t *acquire(int64_t h, uint32_t kind) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    pion_opus_slot_t *s = &g_slots[idx];
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if ((st >> PION_OPUS_ST_GEN_SHIFT) != gen ||
            (st & PION_OPUS_ST_CLOSING) != 0 ||
            (st & PION_OPUS_ST_INFLIGHT) == PION_OPUS_ST_INFLIGHT) {
            return NULL;
        }
        if (a_cas64(&s->state, &st, st + 1u)) {
            break;
        }
    }
    if (s->kind != kind) {
        // Pinned but the wrong kind (an encoder handle passed as a decoder): unpin.
        uint64_t prev = a_fetch_sub64(&s->state, 1u);
        if ((prev & PION_OPUS_ST_CLOSING) != 0 && (prev & PION_OPUS_ST_INFLIGHT) == 1u) {
            pion_opus_lock(&g_table_lock);
            pion_opus_cond_broadcast(&g_table_cond);
            pion_opus_unlock(&g_table_lock);
        }
        return NULL;
    }
    pion_opus_lock(&s->conn_lock);
    return s;
}

static void release(pion_opus_slot_t *s) {
    pion_opus_unlock(&s->conn_lock);
    uint64_t prev = a_fetch_sub64(&s->state, 1u);
    if ((prev & PION_OPUS_ST_CLOSING) != 0 && (prev & PION_OPUS_ST_INFLIGHT) == 1u) {
        // The closer re-reads `inflight` under g_table_lock before waiting, so broadcasting under
        // the same lock after the decrement cannot lose the wakeup.
        pion_opus_lock(&g_table_lock);
        pion_opus_cond_broadcast(&g_table_cond);
        pion_opus_unlock(&g_table_lock);
    }
}

// Publishes `obj` in a free slot. Returns the handle or a negative status (the caller destroys
// `obj` on failure).
static int64_t publish(void *obj, uint32_t kind, int32_t sample_rate, int32_t channels) {
    int64_t handle = PION_OPUS_E_TABLE_FULL;
    pion_opus_lock(&g_table_lock);
    for (uint32_t i = 0; i < PION_OPUS_MAX_HANDLES; i++) {
        pion_opus_slot_t *s = &g_slots[i];
        if (s->in_use || s->retired) {
            continue;
        }
        if (!s->lock_inited) {
            if (!pion_opus_lock_init(&s->conn_lock)) {
                handle = PION_OPUS_E_NOMEM;
                break;
            }
            s->lock_inited = 1;
        }
        uint64_t gen = s->gen + 1u;
        s->gen = gen;
        s->obj = obj;
        s->kind = kind;
        s->sample_rate = sample_rate;
        s->channels = channels;
        s->in_use = 1;
        // Publishing the generation (release) makes the fields above visible to acquire().
        a_store64(&s->state, gen << PION_OPUS_ST_GEN_SHIFT);
        handle = encode_handle(i, gen);
        break;
    }
    pion_opus_unlock(&g_table_lock);
    return handle;
}

// Marks the handle closing, drains in-flight operations and unpublishes it. Returns the object
// to destroy (NULL with `*rc` set when the handle is not a live handle of `kind`).
static void *unpublish(int64_t h, uint32_t kind, int32_t *rc) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    *rc = PION_OPUS_E_BAD_HANDLE;
    if (!decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    pion_opus_slot_t *s = &g_slots[idx];
    pion_opus_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if (!s->in_use || s->kind != kind || (st >> PION_OPUS_ST_GEN_SHIFT) != gen ||
            (st & PION_OPUS_ST_CLOSING) != 0) {
            pion_opus_unlock(&g_table_lock);
            return NULL;
        }
        if (a_cas64(&s->state, &st, st | PION_OPUS_ST_CLOSING)) {
            break;
        }
    }
    while ((a_load64(&s->state) & PION_OPUS_ST_INFLIGHT) != 0) {
        pion_opus_cond_wait(&g_table_cond, &g_table_lock);
    }
    void *obj = s->obj;
    s->obj = NULL;
    s->kind = 0;
    s->in_use = 0;
    if (gen >= PION_OPUS_MAX_GEN) {
        s->retired = 1;
    }
    pion_opus_unlock(&g_table_lock);
    *rc = 0;
    return obj;
}

// ---------------------------------------------------------------------------------------------
// Validation helpers
// ---------------------------------------------------------------------------------------------

static int valid_rate(int32_t sr) {
    return sr == 8000 || sr == 12000 || sr == 16000 || sr == 24000 || sr == 48000;
}

static int valid_channels(int32_t ch) { return ch == 1 || ch == 2; }

static int aligned(const void *p, size_t a) { return ((uintptr_t)p % a) == 0; }

// 0 when the packet arguments are acceptable, otherwise the status to return.
static int32_t check_packet(const uint8_t *packet, int64_t len) {
    if (len < 0 || len > PION_OPUS_MAX_PACKET || (packet == NULL && len > 0)) {
        return PION_OPUS_E_BAD_ARG;
    }
    return 0;
}

// Whether `frame_size` samples at `sr` is one of the RFC 6716 frame durations
// (2.5/5/10/20/40/60/80/100/120 ms).
static int valid_frame_duration(int32_t sr, int32_t frame_size) {
    int32_t unit = sr / 400; // 2.5 ms
    if (frame_size <= 0 || frame_size % unit != 0) {
        return 0;
    }
    int32_t n = frame_size / unit;
    return n == 1 || n == 2 || n == 4 || n == 8 || n == 16 || n == 24 || n == 32 || n == 40 || n == 48;
}

// 0 when `out` can take `frame_size` samples per channel of `sample_bytes`-byte samples.
static int32_t check_output(const pion_opus_slot_t *s, const uint8_t *out, int64_t out_len,
                            int32_t frame_size, int64_t sample_bytes) {
    if (frame_size <= 0 || frame_size > s->sample_rate / 1000 * 120 || out == NULL || out_len < 0 ||
        !aligned(out, (size_t)sample_bytes)) {
        return PION_OPUS_E_BAD_ARG;
    }
    if ((int64_t)frame_size * s->channels * sample_bytes > out_len) {
        return PION_OPUS_E_BUFFER_TOO_SMALL;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Decoder
// ---------------------------------------------------------------------------------------------

const char *pion_opus_version(void) { return opus_get_version_string(); }

int64_t pion_opus_decoder_new(int32_t sample_rate, int32_t channels) {
    if (!valid_rate(sample_rate) || !valid_channels(channels)) {
        return PION_OPUS_E_BAD_ARG;
    }
    int err = OPUS_OK;
    OpusDecoder *d = opus_decoder_create(sample_rate, channels, &err);
    if (d == NULL) {
        return err == OPUS_ALLOC_FAIL || err == OPUS_OK ? PION_OPUS_E_NOMEM : err;
    }
    int64_t h = publish(d, PION_OPUS_KIND_DECODER, sample_rate, channels);
    if (h <= 0) {
        opus_decoder_destroy(d);
    }
    return h;
}

int32_t pion_opus_decoder_close(int64_t dec) {
    int32_t rc = 0;
    void *obj = unpublish(dec, PION_OPUS_KIND_DECODER, &rc);
    if (obj != NULL) {
        opus_decoder_destroy((OpusDecoder *)obj);
    }
    return rc;
}

int32_t pion_opus_decoder_reset(int64_t dec) {
    pion_opus_slot_t *s = acquire(dec, PION_OPUS_KIND_DECODER);
    if (s == NULL) {
        return PION_OPUS_E_BAD_HANDLE;
    }
    int rc = opus_decoder_ctl((OpusDecoder *)s->obj, OPUS_RESET_STATE);
    release(s);
    return rc;
}

static int32_t decode_common(int64_t dec, const uint8_t *packet, int64_t packet_len, uint8_t *out,
                             int64_t out_len, int32_t frame_size, int32_t fec, int is_float) {
    int32_t rc = check_packet(packet, packet_len);
    if (rc != 0) {
        return rc;
    }
    if (fec != 0 && fec != 1) {
        return PION_OPUS_E_BAD_ARG;
    }
    pion_opus_slot_t *s = acquire(dec, PION_OPUS_KIND_DECODER);
    if (s == NULL) {
        return PION_OPUS_E_BAD_HANDLE;
    }
    rc = check_output(s, out, out_len, frame_size, is_float ? 4 : 2);
    if (rc == 0 && packet_len == 0) {
        rc = PION_OPUS_E_EMPTY_PACKET;
    }
    if (rc == 0) {
        int n = opus_packet_get_nb_samples(packet, (opus_int32)packet_len, s->sample_rate);
        if (n < 0) {
            rc = n;
        } else if (n > frame_size) {
            rc = PION_OPUS_E_BUFFER_TOO_SMALL;
        } else if (fec != 0) {
            // FEC recovers exactly the lost frame, assumed as long as the packet carrying it.
            frame_size = n;
        }
    }
    if (rc == 0) {
        if (is_float) {
            rc = opus_decode_float((OpusDecoder *)s->obj, packet, (opus_int32)packet_len, (float *)(void *)out,
                                   frame_size, fec);
        } else {
            rc = opus_decode((OpusDecoder *)s->obj, packet, (opus_int32)packet_len, (opus_int16 *)(void *)out,
                             frame_size, fec);
        }
    }
    release(s);
    return rc;
}

int32_t pion_opus_decode_pcm16(int64_t dec, const uint8_t *packet, int64_t packet_len, uint8_t *out,
                               int64_t out_len, int32_t frame_size, int32_t fec) {
    return decode_common(dec, packet, packet_len, out, out_len, frame_size, fec, 0);
}

int32_t pion_opus_decode_float(int64_t dec, const uint8_t *packet, int64_t packet_len, uint8_t *out,
                               int64_t out_len, int32_t frame_size, int32_t fec) {
    return decode_common(dec, packet, packet_len, out, out_len, frame_size, fec, 1);
}

static int32_t plc_common(int64_t dec, uint8_t *out, int64_t out_len, int32_t frame_size, int is_float) {
    pion_opus_slot_t *s = acquire(dec, PION_OPUS_KIND_DECODER);
    if (s == NULL) {
        return PION_OPUS_E_BAD_HANDLE;
    }
    int32_t rc = check_output(s, out, out_len, frame_size, is_float ? 4 : 2);
    if (rc == 0 && frame_size % (s->sample_rate / 400) != 0) {
        rc = PION_OPUS_E_BAD_ARG;
    }
    if (rc == 0) {
        if (is_float) {
            rc = opus_decode_float((OpusDecoder *)s->obj, NULL, 0, (float *)(void *)out, frame_size, 0);
        } else {
            rc = opus_decode((OpusDecoder *)s->obj, NULL, 0, (opus_int16 *)(void *)out, frame_size, 0);
        }
    }
    release(s);
    return rc;
}

int32_t pion_opus_decode_plc_pcm16(int64_t dec, uint8_t *out, int64_t out_len, int32_t frame_size) {
    return plc_common(dec, out, out_len, frame_size, 0);
}

int32_t pion_opus_decode_plc_float(int64_t dec, uint8_t *out, int64_t out_len, int32_t frame_size) {
    return plc_common(dec, out, out_len, frame_size, 1);
}

int32_t pion_opus_decoder_final_range(int64_t dec, int64_t *out) {
    if (out == NULL) {
        return PION_OPUS_E_BAD_ARG;
    }
    pion_opus_slot_t *s = acquire(dec, PION_OPUS_KIND_DECODER);
    if (s == NULL) {
        return PION_OPUS_E_BAD_HANDLE;
    }
    opus_uint32 v = 0;
    int rc = opus_decoder_ctl((OpusDecoder *)s->obj, OPUS_GET_FINAL_RANGE(&v));
    release(s);
    if (rc == OPUS_OK) {
        *out = (int64_t)v;
    }
    return rc;
}

int32_t pion_opus_decoder_last_packet_duration(int64_t dec, int64_t *out) {
    if (out == NULL) {
        return PION_OPUS_E_BAD_ARG;
    }
    pion_opus_slot_t *s = acquire(dec, PION_OPUS_KIND_DECODER);
    if (s == NULL) {
        return PION_OPUS_E_BAD_HANDLE;
    }
    opus_int32 v = 0;
    int rc = opus_decoder_ctl((OpusDecoder *)s->obj, OPUS_GET_LAST_PACKET_DURATION(&v));
    release(s);
    if (rc == OPUS_OK) {
        *out = (int64_t)v;
    }
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Packet inspection
// ---------------------------------------------------------------------------------------------

int32_t pion_opus_packet_bandwidth(const uint8_t *packet, int64_t packet_len) {
    int32_t rc = check_packet(packet, packet_len);
    if (rc != 0) {
        return rc;
    }
    if (packet_len == 0) {
        return PION_OPUS_E_EMPTY_PACKET;
    }
    return opus_packet_get_bandwidth(packet);
}

int32_t pion_opus_packet_nb_channels(const uint8_t *packet, int64_t packet_len) {
    int32_t rc = check_packet(packet, packet_len);
    if (rc != 0) {
        return rc;
    }
    if (packet_len == 0) {
        return PION_OPUS_E_EMPTY_PACKET;
    }
    return opus_packet_get_nb_channels(packet);
}

int32_t pion_opus_packet_nb_frames(const uint8_t *packet, int64_t packet_len) {
    int32_t rc = check_packet(packet, packet_len);
    if (rc != 0) {
        return rc;
    }
    if (packet_len == 0) {
        return PION_OPUS_E_EMPTY_PACKET;
    }
    return opus_packet_get_nb_frames(packet, (opus_int32)packet_len);
}

int32_t pion_opus_packet_nb_samples(const uint8_t *packet, int64_t packet_len, int32_t sample_rate) {
    int32_t rc = check_packet(packet, packet_len);
    if (rc != 0) {
        return rc;
    }
    if (!valid_rate(sample_rate)) {
        return PION_OPUS_E_BAD_ARG;
    }
    if (packet_len == 0) {
        return PION_OPUS_E_EMPTY_PACKET;
    }
    return opus_packet_get_nb_samples(packet, (opus_int32)packet_len, sample_rate);
}

// ---------------------------------------------------------------------------------------------
// Encoder
// ---------------------------------------------------------------------------------------------

int64_t pion_opus_encoder_new(int32_t sample_rate, int32_t channels, int32_t application) {
    int app = 0;
    if (application == PION_OPUS_APP_VOIP) {
        app = OPUS_APPLICATION_VOIP;
    } else if (application == PION_OPUS_APP_AUDIO) {
        app = OPUS_APPLICATION_AUDIO;
    } else if (application == PION_OPUS_APP_RESTRICTED_LOWDELAY) {
        app = OPUS_APPLICATION_RESTRICTED_LOWDELAY;
    } else {
        return PION_OPUS_E_BAD_ARG;
    }
    if (!valid_rate(sample_rate) || !valid_channels(channels)) {
        return PION_OPUS_E_BAD_ARG;
    }
    int err = OPUS_OK;
    OpusEncoder *e = opus_encoder_create(sample_rate, channels, app, &err);
    if (e == NULL) {
        return err == OPUS_ALLOC_FAIL || err == OPUS_OK ? PION_OPUS_E_NOMEM : err;
    }
    int64_t h = publish(e, PION_OPUS_KIND_ENCODER, sample_rate, channels);
    if (h <= 0) {
        opus_encoder_destroy(e);
    }
    return h;
}

int32_t pion_opus_encoder_close(int64_t enc) {
    int32_t rc = 0;
    void *obj = unpublish(enc, PION_OPUS_KIND_ENCODER, &rc);
    if (obj != NULL) {
        opus_encoder_destroy((OpusEncoder *)obj);
    }
    return rc;
}

int32_t pion_opus_encoder_reset(int64_t enc) {
    pion_opus_slot_t *s = acquire(enc, PION_OPUS_KIND_ENCODER);
    if (s == NULL) {
        return PION_OPUS_E_BAD_HANDLE;
    }
    int rc = opus_encoder_ctl((OpusEncoder *)s->obj, OPUS_RESET_STATE);
    release(s);
    return rc;
}

int32_t pion_opus_encode_pcm16(int64_t enc, const uint8_t *pcm, int64_t pcm_len, int32_t frame_size,
                               uint8_t *out, int64_t out_len) {
    if (pcm == NULL || pcm_len < 0 || !aligned(pcm, 2) || out == NULL || out_len <= 0) {
        return PION_OPUS_E_BAD_ARG;
    }
    pion_opus_slot_t *s = acquire(enc, PION_OPUS_KIND_ENCODER);
    if (s == NULL) {
        return PION_OPUS_E_BAD_HANDLE;
    }
    int32_t rc = 0;
    if (!valid_frame_duration(s->sample_rate, frame_size)) {
        rc = PION_OPUS_E_BAD_ARG;
    } else if ((int64_t)frame_size * s->channels * 2 > pcm_len) {
        rc = PION_OPUS_E_BUFFER_TOO_SMALL;
    } else {
        opus_int32 cap = out_len > PION_OPUS_MAX_PACKET ? PION_OPUS_MAX_PACKET : (opus_int32)out_len;
        rc = opus_encode((OpusEncoder *)s->obj, (const opus_int16 *)(const void *)pcm, frame_size, out, cap);
    }
    release(s);
    return rc;
}

int32_t pion_opus_encoder_set(int64_t enc, int32_t key, int32_t value) {
    pion_opus_slot_t *s = acquire(enc, PION_OPUS_KIND_ENCODER);
    if (s == NULL) {
        return PION_OPUS_E_BAD_HANDLE;
    }
    OpusEncoder *e = (OpusEncoder *)s->obj;
    opus_int32 v = value;
    int rc = OPUS_BAD_ARG;
    switch (key) {
    case PION_OPUS_ENC_BITRATE: rc = opus_encoder_ctl(e, OPUS_SET_BITRATE(v)); break;
    case PION_OPUS_ENC_COMPLEXITY: rc = opus_encoder_ctl(e, OPUS_SET_COMPLEXITY(v)); break;
    case PION_OPUS_ENC_BANDWIDTH: rc = opus_encoder_ctl(e, OPUS_SET_BANDWIDTH(v)); break;
    case PION_OPUS_ENC_MAX_BANDWIDTH: rc = opus_encoder_ctl(e, OPUS_SET_MAX_BANDWIDTH(v)); break;
    case PION_OPUS_ENC_INBAND_FEC: rc = opus_encoder_ctl(e, OPUS_SET_INBAND_FEC(v)); break;
    case PION_OPUS_ENC_PACKET_LOSS_PERC: rc = opus_encoder_ctl(e, OPUS_SET_PACKET_LOSS_PERC(v)); break;
    case PION_OPUS_ENC_SIGNAL: rc = opus_encoder_ctl(e, OPUS_SET_SIGNAL(v)); break;
    case PION_OPUS_ENC_VBR: rc = opus_encoder_ctl(e, OPUS_SET_VBR(v)); break;
    case PION_OPUS_ENC_DTX: rc = opus_encoder_ctl(e, OPUS_SET_DTX(v)); break;
    default: break;
    }
    release(s);
    return rc;
}

int32_t pion_opus_encoder_get(int64_t enc, int32_t key, int64_t *out) {
    if (out == NULL) {
        return PION_OPUS_E_BAD_ARG;
    }
    pion_opus_slot_t *s = acquire(enc, PION_OPUS_KIND_ENCODER);
    if (s == NULL) {
        return PION_OPUS_E_BAD_HANDLE;
    }
    OpusEncoder *e = (OpusEncoder *)s->obj;
    opus_int32 v = 0;
    opus_uint32 u = 0;
    int rc = OPUS_BAD_ARG;
    switch (key) {
    case PION_OPUS_ENC_BITRATE: rc = opus_encoder_ctl(e, OPUS_GET_BITRATE(&v)); break;
    case PION_OPUS_ENC_COMPLEXITY: rc = opus_encoder_ctl(e, OPUS_GET_COMPLEXITY(&v)); break;
    case PION_OPUS_ENC_BANDWIDTH: rc = opus_encoder_ctl(e, OPUS_GET_BANDWIDTH(&v)); break;
    case PION_OPUS_ENC_MAX_BANDWIDTH: rc = opus_encoder_ctl(e, OPUS_GET_MAX_BANDWIDTH(&v)); break;
    case PION_OPUS_ENC_INBAND_FEC: rc = opus_encoder_ctl(e, OPUS_GET_INBAND_FEC(&v)); break;
    case PION_OPUS_ENC_PACKET_LOSS_PERC: rc = opus_encoder_ctl(e, OPUS_GET_PACKET_LOSS_PERC(&v)); break;
    case PION_OPUS_ENC_SIGNAL: rc = opus_encoder_ctl(e, OPUS_GET_SIGNAL(&v)); break;
    case PION_OPUS_ENC_VBR: rc = opus_encoder_ctl(e, OPUS_GET_VBR(&v)); break;
    case PION_OPUS_ENC_DTX: rc = opus_encoder_ctl(e, OPUS_GET_DTX(&v)); break;
    case PION_OPUS_ENC_LOOKAHEAD: rc = opus_encoder_ctl(e, OPUS_GET_LOOKAHEAD(&v)); break;
    case PION_OPUS_ENC_FINAL_RANGE:
        rc = opus_encoder_ctl(e, OPUS_GET_FINAL_RANGE(&u));
        v = 0;
        break;
    default: break;
    }
    release(s);
    if (rc == OPUS_OK) {
        *out = key == PION_OPUS_ENC_FINAL_RANGE ? (int64_t)u : (int64_t)v;
    }
    return rc;
}
