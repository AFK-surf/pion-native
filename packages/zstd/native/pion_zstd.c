// Cross-platform C11 FFI bridge over the system `libzstd` (RFC 8878), stable API only.
//
// One-shot calls borrow a `ZSTD_CCtx` / `ZSTD_DCtx` from a small pool under `g_pool_lock`
// (a pooled context is owned by exactly one call at a time and keeps its workspace between
// calls), so they are thread-safe and allocation-light.
//
// Streaming handles are `generation << 16 | (slot + 1)`; each slot carries one atomic word
// `generation << 17 | closing << 16 | inflight`, so an operation validates and pins its handle
// with a single compare-and-swap and then serializes on the slot's `conn_lock`. `close` sets
// `closing` under `g_table_lock`, waits on the table condition variable until `inflight`
// drains, then frees the libzstd context outside every lock. `conn_lock` is never held while
// taking `g_table_lock`; `g_pool_lock` is never held while taking any other lock.
//
// Decompression never trusts a frame header to size an allocation: a recorded content size is
// checked against the caller's `max_output` and against the most any input of that length can
// decode to (one RLE block of 4 bytes yields at most 128 KiB), every output buffer is capped at
// `max_output`, and libzstd checks the capacity before writing each block. Frames that do not
// record their size decode either straight into a capped buffer (when their window is not
// smaller than the limit, so no window buffer is allocated) or through a streaming context whose
// window is below the limit, growing the output geometrically up to the limit. Allocation
// failures return `PION_ZSTD_E_NOMEM`; nothing aborts.

#include "pion_zstd.h"

#include <zstd.h>
#include <zstd_errors.h>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------------------------
// Platform layer: locks and atomics
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef SRWLOCK pion_zstd_lock_t;
typedef CONDITION_VARIABLE pion_zstd_cond_t;
#define PION_ZSTD_LOCK_INIT SRWLOCK_INIT
#define PION_ZSTD_COND_INIT CONDITION_VARIABLE_INIT
static int pion_zstd_lock_init(pion_zstd_lock_t *l) {
    InitializeSRWLock(l);
    return 1;
}
static void pion_zstd_lock(pion_zstd_lock_t *l) { AcquireSRWLockExclusive(l); }
static void pion_zstd_unlock(pion_zstd_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void pion_zstd_cond_wait(pion_zstd_cond_t *c, pion_zstd_lock_t *l) {
    SleepConditionVariableSRW(c, l, INFINITE, 0);
}
static void pion_zstd_cond_broadcast(pion_zstd_cond_t *c) { WakeAllConditionVariable(c); }
#else
#include <pthread.h>

typedef pthread_mutex_t pion_zstd_lock_t;
typedef pthread_cond_t pion_zstd_cond_t;
#define PION_ZSTD_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PION_ZSTD_COND_INIT PTHREAD_COND_INITIALIZER
static int pion_zstd_lock_init(pion_zstd_lock_t *l) { return pthread_mutex_init(l, NULL) == 0; }
static void pion_zstd_lock(pion_zstd_lock_t *l) { pthread_mutex_lock(l); }
static void pion_zstd_unlock(pion_zstd_lock_t *l) { pthread_mutex_unlock(l); }
static void pion_zstd_cond_wait(pion_zstd_cond_t *c, pion_zstd_lock_t *l) { pthread_cond_wait(c, l); }
static void pion_zstd_cond_broadcast(pion_zstd_cond_t *c) { pthread_cond_broadcast(c); }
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
// Limits and error mapping
// ---------------------------------------------------------------------------------------------

#define PION_ZSTD_MAGIC          0xFD2FB528u
#define PION_ZSTD_SKIPPABLE_MASK 0xFFFFFFF0u
#define PION_ZSTD_SKIPPABLE      0x184D2A50u
// Streaming windows used for one-shot decoding of frames without a recorded size stay at or
// below libzstd's own default decoder limit.
#define PION_ZSTD_ONESHOT_WINDOW_LOG 27
// The most one input byte can decode to: an RLE block (3-byte header + 1 byte) yields at most
// one 128 KiB block, so `len` bytes decode to at most `len / 4 * 128 KiB`.
#define PION_ZSTD_MAX_RATIO ((int64_t)32768)

static int32_t status_of(size_t r) {
    switch (ZSTD_getErrorCode(r)) {
    case ZSTD_error_memory_allocation:
        return PION_ZSTD_E_NOMEM;
    case ZSTD_error_dstSize_tooSmall:
        return PION_ZSTD_E_OUTPUT_LIMIT;
    case ZSTD_error_srcSize_wrong:
        return PION_ZSTD_E_TRUNCATED;
    case ZSTD_error_frameParameter_windowTooLarge:
        return PION_ZSTD_E_WINDOW_TOO_LARGE;
    case ZSTD_error_parameter_unsupported:
    case ZSTD_error_parameter_outOfBound:
        return PION_ZSTD_E_BAD_ARG;
    case ZSTD_error_prefix_unknown:
    case ZSTD_error_version_unsupported:
    case ZSTD_error_frameParameter_unsupported:
    case ZSTD_error_corruption_detected:
    case ZSTD_error_checksum_wrong:
    case ZSTD_error_literals_headerWrong:
    case ZSTD_error_dictionary_corrupted:
    case ZSTD_error_dictionary_wrong:
        return PION_ZSTD_E_CORRUPT;
    default:
        return PION_ZSTD_E_INTERNAL;
    }
}

static int valid_buf(const void *p, int64_t len) {
    return len >= 0 && len <= PION_ZSTD_MAX_LEN && !(p == NULL && len > 0);
}

static int32_t min_level(void) { return ZSTD_minCLevel(); }

static int valid_level(int32_t level) { return level >= min_level() && level <= ZSTD_maxCLevel(); }

static int valid_window(int32_t wlog) {
    ZSTD_bounds b = ZSTD_cParam_getBounds(ZSTD_c_windowLog);
    return wlog == 0 || (!ZSTD_isError(b.error) && wlog >= b.lowerBound && wlog <= b.upperBound);
}

static int64_t max_possible_output(int64_t len) {
    return (len / 4 + 1) * PION_ZSTD_MAX_RATIO * 4;
}

const char *pion_zstd_version(void) { return ZSTD_versionString(); }
int32_t pion_zstd_min_level(void) { return min_level(); }
int32_t pion_zstd_max_level(void) { return ZSTD_maxCLevel(); }
int32_t pion_zstd_min_window_log(void) {
    ZSTD_bounds b = ZSTD_cParam_getBounds(ZSTD_c_windowLog);
    return ZSTD_isError(b.error) ? 10 : b.lowerBound;
}
int32_t pion_zstd_max_window_log(void) {
    ZSTD_bounds b = ZSTD_cParam_getBounds(ZSTD_c_windowLog);
    return ZSTD_isError(b.error) ? 27 : b.upperBound;
}

int64_t pion_zstd_compress_bound(int64_t len) {
    if (len < 0 || len > PION_ZSTD_MAX_LEN) {
        return PION_ZSTD_E_BAD_ARG;
    }
    size_t bound = ZSTD_compressBound((size_t)len);
    // Past PION_ZSTD_MAX_LEN the bound no longer fits a Pion `Int` (and no frame that long is
    // handed over).
    return bound > (size_t)PION_ZSTD_MAX_LEN ? PION_ZSTD_E_BAD_ARG : (int64_t)bound;
}

void pion_zstd_free(void *p) { free(p); }

// ---------------------------------------------------------------------------------------------
// One-shot context pool
// ---------------------------------------------------------------------------------------------

#define PION_ZSTD_POOL 8
// Largest output buffer a pooled compression context keeps between calls.
#define PION_ZSTD_POOL_KEEP ((size_t)8 << 20)

static pion_zstd_lock_t g_pool_lock = PION_ZSTD_LOCK_INIT;
// A pooled compression context with the output buffer its last frame was written to: reusing
// both keeps the hash tables and the output pages warm and keeps large blocks out of the
// allocator's grow / trim cycle.
typedef struct pion_zstd_centry {
    ZSTD_CCtx *cctx;
    uint8_t *buf;
    size_t cap;
} pion_zstd_centry_t;

static pion_zstd_centry_t *g_cpool[PION_ZSTD_POOL];
static int g_cpool_n = 0;
static ZSTD_DCtx *g_dpool[PION_ZSTD_POOL];
static int g_dpool_n = 0;

static void centry_free(pion_zstd_centry_t *e) {
    if (e != NULL) {
        ZSTD_freeCCtx(e->cctx);
        free(e->buf);
        free(e);
    }
}

static pion_zstd_centry_t *cctx_take(void) {
    pion_zstd_centry_t *e = NULL;
    pion_zstd_lock(&g_pool_lock);
    if (g_cpool_n > 0) {
        e = g_cpool[--g_cpool_n];
    }
    pion_zstd_unlock(&g_pool_lock);
    if (e != NULL) {
        return e;
    }
    e = calloc(1, sizeof *e);
    if (e != NULL) {
        e->cctx = ZSTD_createCCtx();
        if (e->cctx == NULL) {
            free(e);
            e = NULL;
        }
    }
    return e;
}

static void cctx_give(pion_zstd_centry_t *e) {
    // Parameters go back to the defaults; the workspace and buffer stay for the next call, unless
    // the buffer is larger than the pool keeps around.
    ZSTD_CCtx_reset(e->cctx, ZSTD_reset_session_and_parameters);
    if (e->cap > PION_ZSTD_POOL_KEEP) {
        free(e->buf);
        e->buf = NULL;
        e->cap = 0;
    }
    pion_zstd_lock(&g_pool_lock);
    if (g_cpool_n < PION_ZSTD_POOL) {
        g_cpool[g_cpool_n++] = e;
        e = NULL;
    }
    pion_zstd_unlock(&g_pool_lock);
    centry_free(e);
}

static ZSTD_DCtx *dctx_take(void) {
    ZSTD_DCtx *d = NULL;
    pion_zstd_lock(&g_pool_lock);
    if (g_dpool_n > 0) {
        d = g_dpool[--g_dpool_n];
    }
    pion_zstd_unlock(&g_pool_lock);
    return d != NULL ? d : ZSTD_createDCtx();
}

static void dctx_give(ZSTD_DCtx *d) {
    ZSTD_DCtx_reset(d, ZSTD_reset_session_and_parameters);
    pion_zstd_lock(&g_pool_lock);
    if (g_dpool_n < PION_ZSTD_POOL) {
        g_dpool[g_dpool_n++] = d;
        d = NULL;
    }
    pion_zstd_unlock(&g_pool_lock);
    ZSTD_freeDCtx(d);
}

// ---------------------------------------------------------------------------------------------
// One-shot compression
// ---------------------------------------------------------------------------------------------

static size_t set_cparams(ZSTD_CCtx *c, int32_t level, int32_t window_log) {
    size_t r = ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, level);
    if (!ZSTD_isError(r) && window_log != 0) {
        r = ZSTD_CCtx_setParameter(c, ZSTD_c_windowLog, window_log);
    }
    return r;
}

int64_t pion_zstd_compress_leased(const uint8_t *src, int64_t len, int32_t level, int32_t window_log, void **lease,
                                  const uint8_t **data) {
    if (lease == NULL || data == NULL) {
        return PION_ZSTD_E_BAD_ARG;
    }
    *lease = NULL;
    *data = NULL;
    if (!valid_buf(src, len) || !valid_level(level) || !valid_window(window_log)) {
        return PION_ZSTD_E_BAD_ARG;
    }
    size_t cap = ZSTD_compressBound((size_t)len);
    pion_zstd_centry_t *e = cctx_take();
    if (e == NULL) {
        return PION_ZSTD_E_NOMEM;
    }
    if (e->cap < cap) {
        free(e->buf);
        e->buf = malloc(cap);
        e->cap = e->buf == NULL ? 0 : cap;
        if (e->buf == NULL) {
            cctx_give(e);
            return PION_ZSTD_E_NOMEM;
        }
    }
    size_t r = set_cparams(e->cctx, level, window_log);
    if (!ZSTD_isError(r)) {
        r = ZSTD_compress2(e->cctx, e->buf, cap, len > 0 ? src : (const uint8_t *)"", (size_t)len);
    }
    if (ZSTD_isError(r)) {
        cctx_give(e);
        return status_of(r);
    }
    if (r > (size_t)PION_ZSTD_MAX_LEN) {
        cctx_give(e); // a frame no Pion `Bytes` can hold
        return PION_ZSTD_E_OUTPUT_LIMIT;
    }
    *lease = e;
    *data = e->buf;
    return (int64_t)r;
}

void pion_zstd_lease_release(void *lease) {
    if (lease != NULL) {
        cctx_give((pion_zstd_centry_t *)lease);
    }
}

int64_t pion_zstd_compress(const uint8_t *src, int64_t len, int32_t level, int32_t window_log, uint8_t **out) {
    if (out == NULL) {
        return PION_ZSTD_E_BAD_ARG;
    }
    *out = NULL;
    void *lease = NULL;
    const uint8_t *data = NULL;
    int64_t n = pion_zstd_compress_leased(src, len, level, window_log, &lease, &data);
    if (n > 0) {
        uint8_t *copy = malloc((size_t)n);
        if (copy == NULL) {
            n = PION_ZSTD_E_NOMEM;
        } else {
            memcpy(copy, data, (size_t)n);
            *out = copy;
        }
    }
    pion_zstd_lease_release(lease);
    return n;
}

// ---------------------------------------------------------------------------------------------
// One-shot decompression
// ---------------------------------------------------------------------------------------------

typedef struct {
    int64_t total;      // sum of recorded content sizes (saturating at INT64_MAX)
    int all_known;      // every frame records its content size
    uint64_t max_window; // largest window any frame declares
} frames_t;

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Walks every frame header in `src` (headers and block headers only, no decoding). Returns 0 or
// a negative status.
static int32_t walk_frames(const uint8_t *src, size_t len, frames_t *f) {
    f->total = 0;
    f->all_known = 1;
    f->max_window = 0;
    if (len == 0) {
        return PION_ZSTD_E_TRUNCATED;
    }
    size_t at = 0;
    while (at < len) {
        const uint8_t *p = src + at;
        size_t rem = len - at;
        if (rem < 4) {
            return PION_ZSTD_E_TRUNCATED;
        }
        uint32_t magic = le32(p);
        int skippable = (magic & PION_ZSTD_SKIPPABLE_MASK) == PION_ZSTD_SKIPPABLE;
        if (!skippable && magic != PION_ZSTD_MAGIC) {
            return PION_ZSTD_E_CORRUPT;
        }
        size_t fsz = ZSTD_findFrameCompressedSize(p, rem);
        if (ZSTD_isError(fsz) || fsz == 0 || fsz > rem) {
            return ZSTD_isError(fsz) ? status_of(fsz) : PION_ZSTD_E_CORRUPT;
        }
        if (!skippable) {
            unsigned long long cs = ZSTD_getFrameContentSize(p, rem);
            if (cs == ZSTD_CONTENTSIZE_ERROR) {
                return PION_ZSTD_E_CORRUPT;
            }
            // Frame header descriptor: single segment (bit 5) means window == content size;
            // otherwise the window descriptor byte follows.
            uint64_t window = 0;
            if ((p[4] & 0x20) != 0) {
                window = cs == ZSTD_CONTENTSIZE_UNKNOWN ? UINT64_MAX : (uint64_t)cs;
            } else {
                uint8_t wd = p[5]; // fsz > 5: findFrameCompressedSize read the whole header
                uint64_t base = (uint64_t)1 << (10 + (wd >> 3));
                window = base + (base / 8) * (wd & 7u);
            }
            if (window > f->max_window) {
                f->max_window = window;
            }
            if (cs == ZSTD_CONTENTSIZE_UNKNOWN) {
                f->all_known = 0;
            } else if (cs > (unsigned long long)(INT64_MAX - f->total)) {
                f->total = INT64_MAX;
            } else {
                f->total += (int64_t)cs;
            }
        }
        at += fsz;
    }
    return 0;
}

// Verdict on a recorded total: past the caller's limit first, then past what `len` input
// bytes can possibly decode to (a lying header), then past what one buffer may hold.
static int32_t size_verdict(int64_t total, int64_t len, int64_t max_output) {
    if (total > max_possible_output(len)) {
        return total > max_output ? PION_ZSTD_E_OUTPUT_LIMIT : PION_ZSTD_E_CORRUPT;
    }
    if (total > max_output || total > PION_ZSTD_MAX_LEN) {
        return PION_ZSTD_E_OUTPUT_LIMIT;
    }
    return 0;
}

int64_t pion_zstd_decompressed_size(const uint8_t *src, int64_t len, int64_t max_output) {
    if (!valid_buf(src, len) || max_output < 0) {
        return PION_ZSTD_E_BAD_ARG;
    }
    frames_t f;
    int32_t rc = walk_frames(src, (size_t)len, &f);
    if (rc == 0) {
        rc = size_verdict(f.total, len, max_output);
    }
    if (rc != 0) {
        return rc;
    }
    return f.all_known ? f.total : PION_ZSTD_SIZE_UNKNOWN;
}

int64_t pion_zstd_decompress_into(const uint8_t *src, int64_t len, uint8_t *dst, int64_t cap) {
    if (!valid_buf(src, len) || !valid_buf(dst, cap)) {
        return PION_ZSTD_E_BAD_ARG;
    }
    if (len == 0) {
        return PION_ZSTD_E_TRUNCATED;
    }
    ZSTD_DCtx *d = dctx_take();
    if (d == NULL) {
        return PION_ZSTD_E_NOMEM;
    }
    uint8_t one = 0;
    size_t r = ZSTD_decompressDCtx(d, cap > 0 ? dst : &one, (size_t)cap, src, (size_t)len);
    dctx_give(d);
    return ZSTD_isError(r) ? status_of(r) : (int64_t)r;
}

// Streams every frame of `src` through `d` into a buffer that grows geometrically up to `limit`.
// At the limit, one more byte of output (decoded into a 1-byte probe) means OUTPUT_LIMIT.
static int64_t decompress_growing(ZSTD_DCtx *d, const uint8_t *src, size_t len, int64_t limit, uint8_t **out) {
    size_t cap = len < ((size_t)1 << 14) ? ((size_t)1 << 16) : len * 4;
    if ((int64_t)cap > limit) {
        cap = (size_t)limit;
    }
    uint8_t *buf = malloc(cap > 0 ? cap : 1);
    if (buf == NULL) {
        return PION_ZSTD_E_NOMEM;
    }
    ZSTD_inBuffer in = {src, len, 0};
    ZSTD_outBuffer ob = {buf, cap, 0};
    int64_t result = 0;
    for (;;) {
        if (ob.pos == ob.size && (int64_t)ob.size < limit) {
            size_t ncap = ob.size * 2 > ob.size + 1 ? ob.size * 2 : ob.size + 1;
            if ((int64_t)ncap > limit) {
                ncap = (size_t)limit;
            }
            uint8_t *nb = realloc(buf, ncap);
            if (nb == NULL) {
                result = PION_ZSTD_E_NOMEM;
                break;
            }
            buf = nb;
            ob.dst = buf;
            ob.size = ncap;
        }
        size_t in0 = in.pos;
        size_t out0 = ob.pos;
        int probed = ob.pos == ob.size; // at the limit: decode into a 1-byte probe
        size_t r = 0;
        if (probed) {
            uint8_t spare = 0;
            ZSTD_outBuffer probe = {&spare, 1, 0};
            r = ZSTD_decompressStream(d, &probe, &in);
            if (!ZSTD_isError(r) && probe.pos > 0) {
                result = PION_ZSTD_E_OUTPUT_LIMIT;
                break;
            }
        } else {
            r = ZSTD_decompressStream(d, &ob, &in);
        }
        if (ZSTD_isError(r)) {
            result = status_of(r);
            break;
        }
        if (in.pos == in.size && r == 0) {
            result = (int64_t)ob.pos; // every frame decoded and flushed
            break;
        }
        if (in.pos == in.size && ob.pos < ob.size) {
            result = PION_ZSTD_E_TRUNCATED; // input ended inside a frame
            break;
        }
        // Progress is consumed input or produced output: a call that only flushes buffered output
        // into `ob` (filling it to the limit) consumes nothing and is still progress. Only a probe
        // that neither consumed nor produced, or a plain call that did neither, has stalled.
        if (in.pos == in0 && (probed || ob.pos == out0)) {
            result = in.pos == in.size ? PION_ZSTD_E_TRUNCATED : PION_ZSTD_E_CORRUPT;
            break;
        }
    }
    if (result <= 0) {
        free(buf);
        return result;
    }
    *out = buf;
    return result;
}

int64_t pion_zstd_decompress(const uint8_t *src, int64_t len, int64_t max_output, uint8_t **out) {
    if (out == NULL) {
        return PION_ZSTD_E_BAD_ARG;
    }
    *out = NULL;
    if (!valid_buf(src, len) || max_output < 0) {
        return PION_ZSTD_E_BAD_ARG;
    }
    frames_t f;
    int32_t rc = walk_frames(src, (size_t)len, &f);
    if (rc == 0) {
        rc = size_verdict(f.total, len, max_output);
    }
    if (rc != 0) {
        return rc;
    }
    if (max_output > PION_ZSTD_MAX_LEN) {
        max_output = PION_ZSTD_MAX_LEN;
    }
    int64_t possible = max_possible_output(len);
    ZSTD_DCtx *d = dctx_take();
    if (d == NULL) {
        return PION_ZSTD_E_NOMEM;
    }
    int64_t result = 0;
    if (f.all_known || f.max_window >= (uint64_t)max_output ||
        f.max_window > ((uint64_t)1 << PION_ZSTD_ONESHOT_WINDOW_LOG)) {
        // Straight into one buffer (no window buffer): exactly the recorded size, or the limit
        // (and what the input can decode to) when a size is missing.
        int64_t cap = f.all_known ? f.total : (max_output < possible ? max_output : possible);
        uint8_t *buf = malloc(cap > 0 ? (size_t)cap : 1);
        if (buf == NULL) {
            result = PION_ZSTD_E_NOMEM;
        } else {
            size_t r = ZSTD_decompressDCtx(d, buf, (size_t)cap, src, (size_t)len);
            if (ZSTD_isError(r)) {
                free(buf);
                result = status_of(r);
                if (result == PION_ZSTD_E_OUTPUT_LIMIT && (f.all_known || cap < max_output)) {
                    // More than the headers recorded, or than the input can decode to.
                    result = PION_ZSTD_E_CORRUPT;
                }
            } else if (f.all_known && (int64_t)r != f.total) {
                free(buf);
                result = PION_ZSTD_E_CORRUPT;
            } else if (r == 0) {
                free(buf);
                result = 0;
            } else {
                *out = buf;
                result = (int64_t)r;
            }
        }
    } else {
        // Window below the limit: stream it, growing the output up to the limit.
        size_t r = ZSTD_DCtx_setParameter(d, ZSTD_d_windowLogMax, PION_ZSTD_ONESHOT_WINDOW_LOG);
        result = ZSTD_isError(r) ? status_of(r) : decompress_growing(d, src, (size_t)len, max_output, out);
    }
    dctx_give(d);
    return result;
}

// ---------------------------------------------------------------------------------------------
// Handle table
// ---------------------------------------------------------------------------------------------

#define PION_ZSTD_MAX_HANDLES  4096u
#define PION_ZSTD_MAX_GEN      (((uint64_t)1u << 47) - 1u)
#define PION_ZSTD_ST_CLOSING   ((uint64_t)1u << 16)
#define PION_ZSTD_ST_INFLIGHT  ((uint64_t)0xFFFFu)
#define PION_ZSTD_ST_GEN_SHIFT 17

#define PION_ZSTD_KIND_DECODER 1u
#define PION_ZSTD_KIND_ENCODER 2u

typedef struct pion_zstd_slot {
    volatile uint64_t state;    // generation << 17 | closing << 16 | inflight
    pion_zstd_lock_t conn_lock; // serializes every libzstd call on this context
    void *obj;                  // ZSTD_DCtx * / ZSTD_CCtx * (immutable while published)
    uint32_t kind;              // PION_ZSTD_KIND_* (immutable while published)
    uint64_t gen;               // last generation handed out (g_table_lock)
    uint8_t in_use;             // g_table_lock
    uint8_t retired;            // g_table_lock
    uint8_t lock_inited;        // g_table_lock
    uint8_t *scratch;           // reusable output buffer (conn_lock; freed after the drain)
    size_t scratch_cap;         // conn_lock
} pion_zstd_slot_t;

static pion_zstd_lock_t g_table_lock = PION_ZSTD_LOCK_INIT;
static pion_zstd_cond_t g_table_cond = PION_ZSTD_COND_INIT;
static pion_zstd_slot_t g_slots[PION_ZSTD_MAX_HANDLES];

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
    if (raw_slot == 0 || raw_slot > PION_ZSTD_MAX_HANDLES || gen == 0 || gen > PION_ZSTD_MAX_GEN) {
        return 0;
    }
    *out_slot = raw_slot - 1u;
    *out_gen = gen;
    return 1;
}

static void unpin(pion_zstd_slot_t *s) {
    uint64_t prev = a_fetch_sub64(&s->state, 1u);
    if ((prev & PION_ZSTD_ST_CLOSING) != 0 && (prev & PION_ZSTD_ST_INFLIGHT) == 1u) {
        // The closer re-reads `inflight` under g_table_lock before waiting, so broadcasting under
        // the same lock after the decrement cannot lose the wakeup.
        pion_zstd_lock(&g_table_lock);
        pion_zstd_cond_broadcast(&g_table_cond);
        pion_zstd_unlock(&g_table_lock);
    }
}

// Pins a live handle of `kind` (one CAS), then takes its `conn_lock`. Returns NULL for forged,
// stale, closing, wrong-kind or saturated handles.
static pion_zstd_slot_t *acquire(int64_t h, uint32_t kind) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    pion_zstd_slot_t *s = &g_slots[idx];
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if ((st >> PION_ZSTD_ST_GEN_SHIFT) != gen || (st & PION_ZSTD_ST_CLOSING) != 0 ||
            (st & PION_ZSTD_ST_INFLIGHT) == PION_ZSTD_ST_INFLIGHT) {
            return NULL;
        }
        if (a_cas64(&s->state, &st, st + 1u)) {
            break;
        }
    }
    if (s->kind != kind) {
        unpin(s);
        return NULL;
    }
    pion_zstd_lock(&s->conn_lock);
    return s;
}

static void release(pion_zstd_slot_t *s) {
    pion_zstd_unlock(&s->conn_lock);
    unpin(s);
}

// Publishes `obj` in a free slot. Returns the handle or a negative status (the caller frees
// `obj` on failure).
static int64_t publish(void *obj, uint32_t kind) {
    int64_t handle = PION_ZSTD_E_TABLE_FULL;
    pion_zstd_lock(&g_table_lock);
    for (uint32_t i = 0; i < PION_ZSTD_MAX_HANDLES; i++) {
        pion_zstd_slot_t *s = &g_slots[i];
        if (s->in_use || s->retired) {
            continue;
        }
        if (!s->lock_inited) {
            if (!pion_zstd_lock_init(&s->conn_lock)) {
                handle = PION_ZSTD_E_NOMEM;
                break;
            }
            s->lock_inited = 1;
        }
        uint64_t gen = s->gen + 1u;
        s->gen = gen;
        s->obj = obj;
        s->kind = kind;
        s->in_use = 1;
        // Publishing the generation (release) makes the fields above visible to acquire().
        a_store64(&s->state, gen << PION_ZSTD_ST_GEN_SHIFT);
        handle = encode_handle(i, gen);
        break;
    }
    pion_zstd_unlock(&g_table_lock);
    return handle;
}

// Marks the handle closing, drains in-flight operations and unpublishes it. Returns the object
// to free (NULL with `*rc` set when the handle is not a live handle of `kind`).
static void *unpublish(int64_t h, uint32_t kind, int32_t *rc) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    *rc = PION_ZSTD_E_BAD_HANDLE;
    if (!decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    pion_zstd_slot_t *s = &g_slots[idx];
    pion_zstd_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if (!s->in_use || s->kind != kind || (st >> PION_ZSTD_ST_GEN_SHIFT) != gen ||
            (st & PION_ZSTD_ST_CLOSING) != 0) {
            pion_zstd_unlock(&g_table_lock);
            return NULL;
        }
        if (a_cas64(&s->state, &st, st | PION_ZSTD_ST_CLOSING)) {
            break;
        }
    }
    while ((a_load64(&s->state) & PION_ZSTD_ST_INFLIGHT) != 0) {
        pion_zstd_cond_wait(&g_table_cond, &g_table_lock);
    }
    void *obj = s->obj;
    s->obj = NULL;
    s->kind = 0;
    s->in_use = 0;
    // Drained: nobody holds conn_lock or can pin the slot until it is published again.
    free(s->scratch);
    s->scratch = NULL;
    s->scratch_cap = 0;
    if (gen >= PION_ZSTD_MAX_GEN) {
        s->retired = 1;
    }
    pion_zstd_unlock(&g_table_lock);
    *rc = 0;
    return obj;
}

// A buffer of at least `cap` bytes for the slot's next output (under conn_lock): the slot keeps
// it for empty steps and small encoder results, otherwise transferring it via take_scratch.
static uint8_t *slot_scratch(pion_zstd_slot_t *s, size_t cap) {
    if (s->scratch == NULL || s->scratch_cap < cap) {
        free(s->scratch);
        s->scratch = malloc(cap > 0 ? cap : 1);
        s->scratch_cap = s->scratch == NULL ? 0 : cap;
    }
    return s->scratch;
}

static uint8_t *take_scratch(pion_zstd_slot_t *s) {
    uint8_t *b = s->scratch;
    s->scratch = NULL;
    s->scratch_cap = 0;
    return b;
}

// ---------------------------------------------------------------------------------------------
// Streaming decoder
// ---------------------------------------------------------------------------------------------

int64_t pion_zstd_decoder_open(int32_t max_window_log) {
    ZSTD_bounds b = ZSTD_dParam_getBounds(ZSTD_d_windowLogMax);
    if (ZSTD_isError(b.error) || max_window_log < b.lowerBound ||
        max_window_log > b.upperBound) {
        return PION_ZSTD_E_BAD_ARG;
    }
    ZSTD_DCtx *d = ZSTD_createDCtx();
    if (d == NULL) {
        return PION_ZSTD_E_NOMEM;
    }
    size_t r = ZSTD_DCtx_setParameter(d, ZSTD_d_windowLogMax, max_window_log);
    if (ZSTD_isError(r)) {
        ZSTD_freeDCtx(d);
        return status_of(r);
    }
    int64_t h = publish(d, PION_ZSTD_KIND_DECODER);
    if (h <= 0) {
        ZSTD_freeDCtx(d);
    }
    return h;
}

int32_t pion_zstd_decoder_close(int64_t dec) {
    int32_t rc = 0;
    void *obj = unpublish(dec, PION_ZSTD_KIND_DECODER, &rc);
    if (obj != NULL) {
        ZSTD_freeDCtx((ZSTD_DCtx *)obj);
    }
    return rc;
}

int32_t pion_zstd_decoder_reset(int64_t dec) {
    pion_zstd_slot_t *s = acquire(dec, PION_ZSTD_KIND_DECODER);
    if (s == NULL) {
        return PION_ZSTD_E_BAD_HANDLE;
    }
    size_t r = ZSTD_DCtx_reset((ZSTD_DCtx *)s->obj, ZSTD_reset_session_only);
    release(s);
    return ZSTD_isError(r) ? status_of(r) : 0;
}

// One decoder step into `buf[0, cap)` (under the slot's conn_lock). Returns the bytes produced
// or a negative status; `*consumed` / `*flags` describe the step.
static int64_t decode_step(ZSTD_DCtx *d, const uint8_t *src, int64_t len, uint8_t *buf, int64_t cap,
                           int64_t *consumed, int64_t *flags) {
    ZSTD_inBuffer in = {len > 0 ? src : NULL, (size_t)len, 0};
    ZSTD_outBuffer ob = {buf, (size_t)cap, 0};
    *consumed = 0;
    *flags = 0;
    if (cap == 0) {
        return 0;
    }
    for (;;) {
        size_t in0 = in.pos;
        size_t out0 = ob.pos;
        size_t r = ZSTD_decompressStream(d, &ob, &in);
        if (ZSTD_isError(r)) {
            return status_of(r);
        }
        if (r == 0) {
            // A frame ended and is fully flushed: stop at the boundary so `consumed` marks
            // exactly where the next frame starts.
            *flags = PION_ZSTD_STEP_FRAME_FINISHED;
            break;
        }
        if (ob.pos == ob.size) {
            *flags = PION_ZSTD_STEP_HAS_MORE;
            break;
        }
        if (in.pos == in.size || (in.pos == in0 && ob.pos == out0)) {
            break;
        }
    }
    *consumed = (int64_t)in.pos;
    return (int64_t)ob.pos;
}

int64_t pion_zstd_decoder_decompress(int64_t dec, const uint8_t *src, int64_t len, int64_t max_output,
                                     uint8_t **out, int64_t *info) {
    if (out == NULL || info == NULL) {
        return PION_ZSTD_E_BAD_ARG;
    }
    *out = NULL;
    info[0] = 0;
    info[1] = 0;
    if (!valid_buf(src, len) || max_output < 0) {
        return PION_ZSTD_E_BAD_ARG;
    }
    pion_zstd_slot_t *s = acquire(dec, PION_ZSTD_KIND_DECODER);
    if (s == NULL) {
        return PION_ZSTD_E_BAD_HANDLE;
    }
    int64_t cap = max_output < PION_ZSTD_STEP_MAX ? max_output : PION_ZSTD_STEP_MAX;
    uint8_t *buf = NULL;
    if (cap > 0) {
        buf = slot_scratch(s, (size_t)cap);
        if (buf == NULL) {
            release(s);
            return PION_ZSTD_E_NOMEM;
        }
    }
    int64_t consumed = 0;
    int64_t flags = 0;
    int64_t result = decode_step((ZSTD_DCtx *)s->obj, src, len, buf, cap, &consumed, &flags);
    if (result > 0) {
        *out = take_scratch(s);
    }
    release(s);
    if (result >= 0) {
        info[0] = consumed;
        info[1] = flags;
    }
    return result;
}

int64_t pion_zstd_decoder_decompress_into(int64_t dec, const uint8_t *src, int64_t len, uint8_t *dst, int64_t cap,
                                          int64_t *info) {
    if (info == NULL) {
        return PION_ZSTD_E_BAD_ARG;
    }
    info[0] = 0;
    info[1] = 0;
    if (!valid_buf(src, len) || !valid_buf(dst, cap)) {
        return PION_ZSTD_E_BAD_ARG;
    }
    pion_zstd_slot_t *s = acquire(dec, PION_ZSTD_KIND_DECODER);
    if (s == NULL) {
        return PION_ZSTD_E_BAD_HANDLE;
    }
    int64_t consumed = 0;
    int64_t flags = 0;
    int64_t result = decode_step((ZSTD_DCtx *)s->obj, src, len, dst, cap, &consumed, &flags);
    release(s);
    if (result >= 0) {
        info[0] = consumed;
        info[1] = flags;
    }
    return result;
}

// ---------------------------------------------------------------------------------------------
// Streaming encoder
// ---------------------------------------------------------------------------------------------

int64_t pion_zstd_encoder_open(int32_t level, int32_t window_log) {
    if (!valid_level(level) || !valid_window(window_log)) {
        return PION_ZSTD_E_BAD_ARG;
    }
    ZSTD_CCtx *c = ZSTD_createCCtx();
    if (c == NULL) {
        return PION_ZSTD_E_NOMEM;
    }
    size_t r = set_cparams(c, level, window_log);
    if (ZSTD_isError(r)) {
        ZSTD_freeCCtx(c);
        return status_of(r);
    }
    int64_t h = publish(c, PION_ZSTD_KIND_ENCODER);
    if (h <= 0) {
        ZSTD_freeCCtx(c);
    }
    return h;
}

int32_t pion_zstd_encoder_close(int64_t enc) {
    int32_t rc = 0;
    void *obj = unpublish(enc, PION_ZSTD_KIND_ENCODER, &rc);
    if (obj != NULL) {
        ZSTD_freeCCtx((ZSTD_CCtx *)obj);
    }
    return rc;
}

int32_t pion_zstd_encoder_reset(int64_t enc) {
    pion_zstd_slot_t *s = acquire(enc, PION_ZSTD_KIND_ENCODER);
    if (s == NULL) {
        return PION_ZSTD_E_BAD_HANDLE;
    }
    size_t r = ZSTD_CCtx_reset((ZSTD_CCtx *)s->obj, ZSTD_reset_session_only);
    release(s);
    return ZSTD_isError(r) ? status_of(r) : 0;
}

int64_t pion_zstd_encoder_compress(int64_t enc, const uint8_t *src, int64_t len, int32_t mode, uint8_t **out) {
    if (out == NULL) {
        return PION_ZSTD_E_BAD_ARG;
    }
    *out = NULL;
    if (!valid_buf(src, len) || mode < 0 || mode > 2) {
        return PION_ZSTD_E_BAD_ARG;
    }
    ZSTD_EndDirective directive = mode == 0 ? ZSTD_e_continue : (mode == 1 ? ZSTD_e_flush : ZSTD_e_end);
    pion_zstd_slot_t *s = acquire(enc, PION_ZSTD_KIND_ENCODER);
    if (s == NULL) {
        return PION_ZSTD_E_BAD_HANDLE;
    }
    ZSTD_CCtx *c = (ZSTD_CCtx *)s->obj;
    // Room for the input's worst case plus one buffered block and the frame epilogue; grows if
    // libzstd still has more to emit.
    size_t cap = ZSTD_compressBound((size_t)len) + ZSTD_CStreamOutSize();
    uint8_t *buf = slot_scratch(s, cap);
    if (buf == NULL) {
        release(s);
        return PION_ZSTD_E_NOMEM;
    }
    cap = s->scratch_cap;
    ZSTD_inBuffer in = {len > 0 ? src : NULL, (size_t)len, 0};
    ZSTD_outBuffer ob = {buf, cap, 0};
    int64_t result = 0;
    for (;;) {
        size_t r = ZSTD_compressStream2(c, &ob, &in, directive);
        if (ZSTD_isError(r)) {
            result = status_of(r);
            break;
        }
        int done = directive == ZSTD_e_continue ? in.pos == in.size : r == 0;
        if (done) {
            break;
        }
        if (ob.pos == ob.size) {
            size_t ncap = ob.size * 2;
            uint8_t *nb = ncap > ob.size ? realloc(s->scratch, ncap) : NULL;
            if (nb == NULL) {
                result = PION_ZSTD_E_NOMEM;
                break;
            }
            s->scratch = nb;
            s->scratch_cap = ncap;
            ob.dst = nb;
            ob.size = ncap;
        }
    }
    if (result == 0 && ob.pos > (size_t)PION_ZSTD_MAX_LEN) {
        result = PION_ZSTD_E_OUTPUT_LIMIT; // more than one Pion `Bytes` can hold
    } else if (result == 0 && ob.pos > 0) {
        // Keep the block-sized workspace across small flushes. For large results
        // hand it off directly to avoid a second large allocation and copy.
        if (s->scratch_cap <= PION_ZSTD_POOL_KEEP && ob.pos < 128 * 1024 && ob.pos < s->scratch_cap / 2) {
            *out = malloc(ob.pos);
            if (*out == NULL) {
                release(s);
                return PION_ZSTD_E_NOMEM;
            }
            memcpy(*out, ob.dst, ob.pos);
        } else {
            *out = take_scratch(s);
        }
        result = (int64_t)ob.pos;
    }
    release(s);
    return result;
}

int64_t pion_zstd_encoder_compress_into(int64_t enc, const uint8_t *src, int64_t len, int32_t mode,
                                        uint8_t *dst, int64_t cap, int64_t *info) {
    if (info == NULL) {
        return PION_ZSTD_E_BAD_ARG;
    }
    info[0] = 0;
    info[1] = 0;
    if (!valid_buf(src, len) || !valid_buf(dst, cap) || mode < 0 || mode > 2) {
        return PION_ZSTD_E_BAD_ARG;
    }
    // The safe wrapper may receive two ranges of the same Bytes.
    uintptr_t a = (uintptr_t)src, b = (uintptr_t)dst;
    if (len && cap && (a <= b ? b - a < (uintptr_t)len : a - b < (uintptr_t)cap)) {
        return PION_ZSTD_E_BAD_ARG;
    }
    pion_zstd_slot_t *s = acquire(enc, PION_ZSTD_KIND_ENCODER);
    if (s == NULL) {
        return PION_ZSTD_E_BAD_HANDLE;
    }
    ZSTD_inBuffer in = {len > 0 ? src : NULL, (size_t)len, 0};
    ZSTD_outBuffer ob = {dst, (size_t)cap, 0};
    ZSTD_EndDirective directive = mode == 0 ? ZSTD_e_continue : (mode == 1 ? ZSTD_e_flush : ZSTD_e_end);
    size_t r = cap ? ZSTD_compressStream2((ZSTD_CCtx *)s->obj, &ob, &in, directive) : 1;
    release(s);
    if (ZSTD_isError(r)) {
        return status_of(r);
    }
    info[0] = (int64_t)in.pos;
    info[1] = in.pos < in.size || r != 0 ? PION_ZSTD_STEP_HAS_MORE
              : mode == 2 ? PION_ZSTD_STEP_FRAME_FINISHED : 0;
    return (int64_t)ob.pos;
}
