#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601
#endif
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "pion_ocr.h"
#include "pion_ocr_engine.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#if defined(__linux__)
#include <sched.h>
#endif
#endif

#include "pion_ocr_pack.h"
#include "pion_ocr_sha256.h"

extern void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)); // of Pion's runtime

// ---------------------------------------------------------------------------------------------
// Locks and conditions
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
typedef SRWLOCK po_lock_t;
typedef CONDITION_VARIABLE po_cond_t;
#define PO_LOCK_INIT SRWLOCK_INIT
#define PO_COND_INIT CONDITION_VARIABLE_INIT
static void po_lock(po_lock_t *l) { AcquireSRWLockExclusive(l); }
static void po_unlock(po_lock_t *l) { ReleaseSRWLockExclusive(l); }
static int po_lock_new(po_lock_t *l) {
    InitializeSRWLock(l);
    return 1;
}
static void po_lock_free(po_lock_t *l) { (void)l; }
static void po_wake(po_cond_t *c) { WakeAllConditionVariable(c); }
static void po_wait(po_cond_t *c, po_lock_t *l) { SleepConditionVariableSRW(c, l, INFINITE, 0); }
#else
typedef pthread_mutex_t po_lock_t;
typedef pthread_cond_t po_cond_t;
#define PO_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PO_COND_INIT PTHREAD_COND_INITIALIZER
static void po_lock(po_lock_t *l) { pthread_mutex_lock(l); }
static void po_unlock(po_lock_t *l) { pthread_mutex_unlock(l); }
static int po_lock_new(po_lock_t *l) { return pthread_mutex_init(l, NULL) == 0; }
static void po_lock_free(po_lock_t *l) { pthread_mutex_destroy(l); }
static void po_wake(po_cond_t *c) { pthread_cond_broadcast(c); }
static void po_wait(po_cond_t *c, po_lock_t *l) { pthread_cond_wait(c, l); }
#endif

// ---------------------------------------------------------------------------------------------
// Generation-checked handle table (16-bit slot + 47-bit generation, retired without wrapping)
// Lock ordering: g_table_lock is NEVER acquired while holding an engine's conn_lock.
// ---------------------------------------------------------------------------------------------

#define PO_SLOTS 64
#define PO_GEN_MAX ((1ull << 47) - 1)

typedef struct {
    po_lock_t conn_lock;
    poe_engine *engine;
    atomic_int cancelled;
} ocr_inst_t;

typedef struct {
    uint64_t gen;
    int active;
    int closing;
    int64_t pins;
    ocr_inst_t *inst;
} slot_t;

static po_lock_t g_table_lock = PO_LOCK_INIT;
static po_cond_t g_table_cond = PO_COND_INIT;
static slot_t g_slots[PO_SLOTS];
static int64_t g_live = 0;

static int64_t slot_new(ocr_inst_t *inst) {
    int64_t h = PION_OCR_E_TABLE_FULL;
    po_lock(&g_table_lock);
    for (int i = 0; i < PO_SLOTS && h < 0; i++) {
        slot_t *s = &g_slots[i];
        if (!s->active && s->gen < PO_GEN_MAX) {
            s->gen += 1;
            s->active = 1;
            s->closing = 0;
            s->pins = 0;
            s->inst = inst;
            g_live += 1;
            h = (int64_t)((s->gen << 16) | (uint64_t)(i + 1));
        }
    }
    po_unlock(&g_table_lock);
    return h;
}

// Under g_table_lock.
static int32_t slot_at(int64_t h, slot_t **out) {
    const uint64_t i = (uint64_t)h & 0xFFFFu;
    if (h <= 0 || i == 0 || i > PO_SLOTS || !g_slots[i - 1].active ||
        g_slots[i - 1].gen != ((uint64_t)h >> 16)) {
        return PION_OCR_E_BAD_HANDLE;
    }
    *out = &g_slots[i - 1];
    return (*out)->closing ? PION_OCR_E_CLOSED : 0;
}

static int32_t pin_inst(int64_t h, slot_t **out_slot, ocr_inst_t **out_inst) {
    po_lock(&g_table_lock);
    slot_t *s = NULL;
    const int32_t rc = slot_at(h, &s);
    if (rc == 0) {
        s->pins++;
        *out_slot = s;
        *out_inst = s->inst;
    }
    po_unlock(&g_table_lock);
    return rc;
}

static void unpin_inst(slot_t *s) {
    po_lock(&g_table_lock);
    if (--s->pins == 0 && s->closing) {
        po_wake(&g_table_cond);
    }
    po_unlock(&g_table_lock);
}

// Marks slot closing and wakes waiters. A second concurrent closer waits for the first.
static int32_t slot_begin_close(int64_t h, slot_t **out_slot, ocr_inst_t **out_inst) {
    po_lock(&g_table_lock);
    slot_t *s = NULL;
    const int32_t rc = slot_at(h, &s);
    if (rc == PION_OCR_E_CLOSED) {
        const uint64_t gen = (uint64_t)h >> 16;
        while (s->active && s->gen == gen) {
            po_wait(&g_table_cond, &g_table_lock);
        }
    } else if (rc == 0) {
        s->closing = 1;
        *out_slot = s;
        *out_inst = s->inst;
        atomic_store_explicit(&s->inst->cancelled, 1, memory_order_release);
    }
    po_unlock(&g_table_lock);
    return rc;
}

static void slot_drain_and_free(slot_t *s) {
    po_lock(&g_table_lock);
    while (s->pins > 0) {
        po_wait(&g_table_cond, &g_table_lock);
    }
    s->active = 0;
    s->closing = 0;
    s->inst = NULL;
    g_live -= 1;
    po_wake(&g_table_cond);
    po_unlock(&g_table_lock);
}

// ---------------------------------------------------------------------------------------------
// Thread count and file I/O helpers
// ---------------------------------------------------------------------------------------------

int32_t pion_ocr_default_threads(void) {
    long n = 2;
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    n = (long)si.dwNumberOfProcessors;
#else
    n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (n <= 1) {
        return 1;
    }
    long half = n / 2;
    if (half < 1) half = 1;
    if (half > 4) half = 4;
    return (int32_t)half;
}

static int32_t check_path(const char *path, int64_t len) {
    return (path != NULL && len > 0 && len < 32768 && memchr(path, 0, (size_t)len) == NULL)
               ? 0
               : PION_OCR_E_INVALID_ARG;
}

static int32_t check_threads(int32_t threads, int32_t *out) {
    if (threads < 0 || threads > 256) {
        return PION_OCR_E_INVALID_ARG;
    }
    *out = (threads == 0) ? pion_ocr_default_threads() : threads;
    return 0;
}

// Opens a regular file without blocking on pipes/FIFOs.
static FILE *open_regular_file(const char *path, int64_t len, uint64_t *out_size, int32_t *out_err) {
    char *copy = (char *)malloc((size_t)len + 1);
    if (copy == NULL) {
        *out_err = PION_OCR_E_NOMEM;
        return NULL;
    }
    memcpy(copy, path, (size_t)len);
    copy[len] = '\0';

    FILE *f = NULL;
#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, copy, (int)len, NULL, 0);
    if (wlen <= 0) {
        free(copy);
        *out_err = PION_OCR_E_NO_FILE;
        return NULL;
    }
    wchar_t *wpath = (wchar_t *)malloc((size_t)(wlen + 1) * sizeof(wchar_t));
    if (wpath == NULL) {
        free(copy);
        *out_err = PION_OCR_E_NOMEM;
        return NULL;
    }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, copy, (int)len, wpath, wlen);
    wpath[wlen] = 0;
    free(copy);
    int fd = _wopen(wpath, _O_RDONLY | _O_BINARY);
    free(wpath);
    if (fd < 0) {
        *out_err = PION_OCR_E_NO_FILE;
        return NULL;
    }
    struct _stat64 st;
    if (_fstat64(fd, &st) != 0 || (st.st_mode & _S_IFMT) != _S_IFREG || st.st_size < 0) {
        _close(fd);
        *out_err = PION_OCR_E_NO_FILE;
        return NULL;
    }
    f = _fdopen(fd, "rb");
    if (f == NULL) {
        _close(fd);
        *out_err = PION_OCR_E_NOMEM;
        return NULL;
    }
    *out_size = (uint64_t)st.st_size;
#else
    int fd = open(copy, O_RDONLY | O_NONBLOCK);
    free(copy);
    if (fd < 0) {
        *out_err = PION_OCR_E_NO_FILE;
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        *out_err = PION_OCR_E_NO_FILE;
        return NULL;
    }
    f = fdopen(fd, "rb");
    if (f == NULL) {
        close(fd);
        *out_err = PION_OCR_E_NOMEM;
        return NULL;
    }
    *out_size = (uint64_t)st.st_size;
#endif
    *out_err = 0;
    return f;
}

static int32_t read_entire_file(const char *path, int64_t len, uint64_t max_bytes,
                                uint8_t **out_buf, size_t *out_len) {
    if (check_path(path, len) != 0) {
        return PION_OCR_E_INVALID_ARG;
    }
    uint64_t size = 0;
    int32_t err = 0;
    FILE *f = open_regular_file(path, len, &size, &err);
    if (f == NULL) {
        return err;
    }
    if (size == 0 || size > max_bytes) {
        fclose(f);
        return PION_OCR_E_DAMAGED;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)size);
    if (buf == NULL) {
        fclose(f);
        return PION_OCR_E_NOMEM;
    }
    size_t got = fread(buf, 1, (size_t)size, f);
    int extra = fgetc(f);
    fclose(f);
    if (got != (size_t)size || extra != EOF) {
        free(buf);
        return PION_OCR_E_DAMAGED;
    }
    *out_buf = buf;
    *out_len = (size_t)size;
    return 0;
}

static int32_t check_hex64(const char *s, int64_t len) {
    if (s == NULL || len != 64) {
        return 0;
    }
    for (int64_t i = 0; i < 64; i++) {
        const char c = s[i];
        const int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) {
            return 0;
        }
    }
    return 1;
}

int32_t pion_ocr_check_file_sha256(const char *path, int64_t len,
                                   const char *expected_sha256, int64_t expected_sha256_len,
                                   int64_t expected_bytes) {
    if (check_path(path, len) != 0 || expected_bytes < 0) {
        return PION_OCR_E_INVALID_ARG;
    }
    if (!check_hex64(expected_sha256, expected_sha256_len)) {
        return PION_OCR_E_INVALID_ARG;
    }
    uint64_t size = 0;
    int32_t err = 0;
    FILE *f = open_regular_file(path, len, &size, &err);
    if (f == NULL) {
        return err;
    }
    if (expected_bytes > 0 && size != (uint64_t)expected_bytes) {
        fclose(f);
        return PION_OCR_E_DAMAGED;
    }
    po_sha_t sha;
    po_sha_init(&sha);
    uint8_t chunk[65536];
    uint64_t read_total = 0;
    for (;;) {
        size_t n = fread(chunk, 1, sizeof(chunk), f);
        if (n > 0) {
            po_sha_update(&sha, chunk, n);
            read_total += (uint64_t)n;
        }
        if (n < sizeof(chunk)) {
            if (ferror(f)) {
                fclose(f);
                return PION_OCR_E_NO_FILE;
            }
            break;
        }
    }
    fclose(f);
    if (read_total != size) {
        return PION_OCR_E_DAMAGED;
    }
    char actual[65];
    po_sha_hex(&sha, actual);
    return memcmp(actual, expected_sha256, 64) == 0 ? 0 : PION_OCR_E_DAMAGED;
}

int32_t pion_ocr_check_pack(const char *path, int64_t len,
                            const char *expected_sha256, int64_t expected_sha256_len,
                            int64_t expected_bytes) {
    if (check_path(path, len) != 0 || expected_bytes < 0) {
        return PION_OCR_E_INVALID_ARG;
    }
    if (expected_sha256_len != 0 && !check_hex64(expected_sha256, expected_sha256_len)) {
        return PION_OCR_E_INVALID_ARG;
    }
    uint64_t size = 0;
    int32_t err = 0;
    FILE *f = open_regular_file(path, len, &size, &err);
    if (f == NULL) {
        return err;
    }
    if (expected_bytes > 0 && size != (uint64_t)expected_bytes) {
        fclose(f);
        return PION_OCR_E_DAMAGED;
    }
    uint8_t hdr[PION_OCR_PACK_HEADER_SIZE];
    if (size < PION_OCR_PACK_HEADER_SIZE || fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        return PION_OCR_E_NOT_A_MODEL;
    }
    po_pack_header_t ph;
    const int32_t hrc = po_pack_parse_header(hdr, size, &ph);
    if (hrc != 0) {
        fclose(f);
        return hrc;
    }
    if (expected_sha256_len == 64) {
        po_sha_t sha;
        po_sha_init(&sha);
        po_sha_update(&sha, hdr, sizeof(hdr));
        uint8_t chunk[65536];
        uint64_t read_total = sizeof(hdr);
        for (;;) {
            size_t n = fread(chunk, 1, sizeof(chunk), f);
            if (n > 0) {
                po_sha_update(&sha, chunk, n);
                read_total += (uint64_t)n;
            }
            if (n < sizeof(chunk)) {
                if (ferror(f)) {
                    fclose(f);
                    return PION_OCR_E_NO_FILE;
                }
                break;
            }
        }
        fclose(f);
        if (read_total != size) {
            return PION_OCR_E_DAMAGED;
        }
        char actual[65];
        po_sha_hex(&sha, actual);
        if (memcmp(actual, expected_sha256, 64) != 0) {
            return PION_OCR_E_DAMAGED;
        }
        return 0;
    }
    fclose(f);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Open / Close / Cancel
// ---------------------------------------------------------------------------------------------

static int64_t open_from_buffers(const uint8_t *det_param, size_t det_param_len,
                                 const uint8_t *det_bin, size_t det_bin_len,
                                 const uint8_t *rec_param, size_t rec_param_len,
                                 const uint8_t *rec_bin, size_t rec_bin_len,
                                 const uint8_t *dict, size_t dict_len,
                                 int32_t threads) {
    if (poe_abi() != POE_ABI) {
        return PION_OCR_E_UNSUPPORTED;
    }
    ocr_inst_t *inst = (ocr_inst_t *)calloc(1, sizeof(*inst));
    if (inst == NULL) {
        return PION_OCR_E_NOMEM;
    }
    if (!po_lock_new(&inst->conn_lock)) {
        free(inst);
        return PION_OCR_E_INTERNAL;
    }
    atomic_init(&inst->cancelled, 0);
    inst->engine = poe_open_memory(det_param, det_param_len, det_bin, det_bin_len,
                                   rec_param, rec_param_len, rec_bin, rec_bin_len,
                                   dict, dict_len, threads);
    if (inst->engine == NULL) {
        po_lock_free(&inst->conn_lock);
        free(inst);
        return PION_OCR_E_ENGINE;
    }
    const int64_t h = slot_new(inst);
    if (h < 0) {
        poe_close(inst->engine);
        po_lock_free(&inst->conn_lock);
        free(inst);
        return h;
    }
    return h;
}

int64_t pion_ocr_open_pack(const char *path, int64_t len, int32_t threads) {
    int32_t nthreads = 0;
    if (check_path(path, len) != 0 || check_threads(threads, &nthreads) != 0) {
        return PION_OCR_E_INVALID_ARG;
    }
    if (poe_abi() != POE_ABI) {
        return PION_OCR_E_UNSUPPORTED;
    }
    uint64_t size = 0;
    int32_t err = 0;
    FILE *f = open_regular_file(path, len, &size, &err);
    if (f == NULL) {
        return err;
    }
    uint8_t hdr[PION_OCR_PACK_HEADER_SIZE];
    if (size < PION_OCR_PACK_HEADER_SIZE || fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        return PION_OCR_E_NOT_A_MODEL;
    }
    po_pack_header_t ph;
    const int32_t hrc = po_pack_parse_header(hdr, size, &ph);
    if (hrc != 0) {
        fclose(f);
        return hrc;
    }
    const size_t payload_size = (size_t)(size - PION_OCR_PACK_HEADER_SIZE);
    uint8_t *payload = (uint8_t *)malloc(payload_size);
    if (payload == NULL) {
        fclose(f);
        return PION_OCR_E_NOMEM;
    }
    size_t got = fread(payload, 1, payload_size, f);
    int extra = fgetc(f);
    fclose(f);
    if (got != payload_size || extra != EOF) {
        free(payload);
        return PION_OCR_E_DAMAGED;
    }
    const uint8_t *p = payload;
    const uint8_t *det_param = p; p += ph.det_param_len;
    const uint8_t *det_bin = p;   p += ph.det_bin_len;
    const uint8_t *rec_param = p; p += ph.rec_param_len;
    const uint8_t *rec_bin = p;   p += ph.rec_bin_len;
    const uint8_t *dict = p;

    const int64_t h = open_from_buffers(det_param, (size_t)ph.det_param_len,
                                        det_bin, (size_t)ph.det_bin_len,
                                        rec_param, (size_t)ph.rec_param_len,
                                        rec_bin, (size_t)ph.rec_bin_len,
                                        dict, (size_t)ph.dict_len,
                                        nthreads);
    free(payload);
    return h;
}

int64_t pion_ocr_open_files(const char *det_param, int64_t det_param_len,
                            const char *det_bin, int64_t det_bin_len,
                            const char *rec_param, int64_t rec_param_len,
                            const char *rec_bin, int64_t rec_bin_len,
                            const char *dict, int64_t dict_len,
                            int32_t threads) {
    int32_t nthreads = 0;
    if (check_threads(threads, &nthreads) != 0) {
        return PION_OCR_E_INVALID_ARG;
    }
    if (poe_abi() != POE_ABI) {
        return PION_OCR_E_UNSUPPORTED;
    }
    uint8_t *dp = NULL, *db = NULL, *rp = NULL, *rb = NULL, *dc = NULL;
    size_t dpl = 0, dbl = 0, rpl = 0, rbl = 0, dcl = 0;
    int64_t rc = 0;

    if ((rc = read_entire_file(det_param, det_param_len, PION_OCR_PACK_MAX_PARAM_BYTES, &dp, &dpl)) != 0 ||
        (rc = read_entire_file(det_bin, det_bin_len, PION_OCR_PACK_MAX_BIN_BYTES, &db, &dbl)) != 0 ||
        (rc = read_entire_file(rec_param, rec_param_len, PION_OCR_PACK_MAX_PARAM_BYTES, &rp, &rpl)) != 0 ||
        (rc = read_entire_file(rec_bin, rec_bin_len, PION_OCR_PACK_MAX_BIN_BYTES, &rb, &rbl)) != 0 ||
        (rc = read_entire_file(dict, dict_len, PION_OCR_PACK_MAX_DICT_BYTES, &dc, &dcl)) != 0) {
        goto cleanup;
    }
    rc = open_from_buffers(dp, dpl, db, dbl, rp, rpl, rb, rbl, dc, dcl, nthreads);

cleanup:
    free(dp);
    free(db);
    free(rp);
    free(rb);
    free(dc);
    return rc;
}

int32_t pion_ocr_cancel(int64_t h) {
    slot_t *s = NULL;
    ocr_inst_t *inst = NULL;
    const int32_t rc = pin_inst(h, &s, &inst);
    if (rc == 0) {
        atomic_store_explicit(&inst->cancelled, 1, memory_order_release);
        unpin_inst(s);
    }
    return rc;
}

int32_t pion_ocr_reset_cancel(int64_t h) {
    slot_t *s = NULL;
    ocr_inst_t *inst = NULL;
    const int32_t rc = pin_inst(h, &s, &inst);
    if (rc == 0) {
        atomic_store_explicit(&inst->cancelled, 0, memory_order_release);
        unpin_inst(s);
    }
    return rc;
}

int32_t pion_ocr_close(int64_t h) {
    slot_t *s = NULL;
    ocr_inst_t *inst = NULL;
    const int32_t rc = slot_begin_close(h, &s, &inst);
    if (rc == 0) {
        slot_drain_and_free(s);
        poe_close(inst->engine);
        po_lock_free(&inst->conn_lock);
        free(inst);
        return 0;
    }
    return rc == PION_OCR_E_CLOSED ? 0 : rc;
}

// ---------------------------------------------------------------------------------------------
// Image validation, reading-order sort, vertical rotation, and <= 1600 px slicing
// ---------------------------------------------------------------------------------------------

static int32_t validate_image(const uint8_t *pixels, int64_t pixels_len,
                              int32_t width, int32_t height, int32_t channels) {
    if (pixels == NULL || width <= 0 || height <= 0 || (channels != 3 && channels != 4)) {
        return PION_OCR_E_INVALID_ARG;
    }
    const int64_t npixels = (int64_t)width * (int64_t)height;
    if (npixels > PION_OCR_MAX_PIXELS) {
        return PION_OCR_E_IMAGE_TOO_LARGE;
    }
    if (width > PION_OCR_MAX_DIM || height > PION_OCR_MAX_DIM) {
        return PION_OCR_E_IMAGE_TOO_LARGE;
    }
    const int64_t needed = npixels * (int64_t)channels;
    if (pixels_len < needed) {
        return PION_OCR_E_INVALID_ARG;
    }
    return 0;
}

typedef struct {
    ocr_inst_t *inst;
    pion_ocr_stop_fn user_stop;
    void *user_ctx;
} stop_proxy_t;

static int32_t stop_proxy_check(void *ctx) {
    stop_proxy_t *p = (stop_proxy_t *)ctx;
    if (atomic_load_explicit(&p->inst->cancelled, memory_order_acquire) != 0) {
        return 1;
    }
    if (p->user_stop != NULL && p->user_stop(p->user_ctx) != 0) {
        return 1;
    }
    return 0;
}

static int32_t map_poe_error(int32_t rc) {
    switch (rc) {
        case POE_OK: return 0;
        case POE_STOPPED: return PION_OCR_E_CANCELLED;
        case POE_NOMEM: return PION_OCR_E_NOMEM;
        case POE_INVALID: return PION_OCR_E_INVALID_ARG;
        default: return PION_OCR_E_ENGINE;
    }
}

static int is_vertical_dims(int32_t w, int32_t h) {
    return (int64_t)h * PION_OCR_VERTICAL_DEN >= (int64_t)w * PION_OCR_VERTICAL_NUM;
}

// Deterministic two-stage reading-order sort (strict weak ordering guaranteed):
// Stage 1: pre-sort horizontal boxes by pure geometric key (cy, y0, x0, y1, x1) and vertical boxes
//          by (-cx, -x1, y0, -x0, y1), independent of input permutation; group consecutive boxes
//          into rows/columns using a fixed, non-drifting anchor from the first box of each group.
// Stage 2: sort by strict lexicographic key (is_vertical, group_id, primary, secondary, ...).
typedef struct {
    pion_ocr_box_t box;
    int32_t cx;
    int32_t cy;
    int32_t w;
    int32_t h;
    int32_t group_id;
} sort_box_t;

static int cmp_i32(int32_t a, int32_t b) { return (a > b) - (a < b); }

static int cmp_presort_box(const void *va, const void *vb) {
    const sort_box_t *a = (const sort_box_t *)va;
    const sort_box_t *b = (const sort_box_t *)vb;
    int d = cmp_i32(a->box.is_vertical, b->box.is_vertical);
    if (d != 0) return d;
    if (!a->box.is_vertical) {
        if ((d = cmp_i32(a->cy, b->cy)) != 0) return d;
        if ((d = cmp_i32(a->box.y0, b->box.y0)) != 0) return d;
        if ((d = cmp_i32(a->box.x0, b->box.x0)) != 0) return d;
        if ((d = cmp_i32(a->box.y1, b->box.y1)) != 0) return d;
        return cmp_i32(a->box.x1, b->box.x1);
    }
    // Vertical: right-to-left columns (-cx, -x1), then top-to-bottom.
    if ((d = cmp_i32(b->cx, a->cx)) != 0) return d;
    if ((d = cmp_i32(b->box.x1, a->box.x1)) != 0) return d;
    if ((d = cmp_i32(a->box.y0, b->box.y0)) != 0) return d;
    if ((d = cmp_i32(b->box.x0, a->box.x0)) != 0) return d;
    return cmp_i32(a->box.y1, b->box.y1);
}

static int cmp_final_box(const void *va, const void *vb) {
    const sort_box_t *a = (const sort_box_t *)va;
    const sort_box_t *b = (const sort_box_t *)vb;
    int d = cmp_i32(a->box.is_vertical, b->box.is_vertical);
    if (d != 0) return d;
    if ((d = cmp_i32(a->group_id, b->group_id)) != 0) return d;
    if (!a->box.is_vertical) {
        if ((d = cmp_i32(a->box.x0, b->box.x0)) != 0) return d;
        if ((d = cmp_i32(a->box.y0, b->box.y0)) != 0) return d;
        if ((d = cmp_i32(a->box.x1, b->box.x1)) != 0) return d;
        return cmp_i32(a->box.y1, b->box.y1);
    }
    if ((d = cmp_i32(a->box.y0, b->box.y0)) != 0) return d;
    if ((d = cmp_i32(b->box.x0, a->box.x0)) != 0) return d;
    if ((d = cmp_i32(a->box.y1, b->box.y1)) != 0) return d;
    return cmp_i32(b->box.x1, a->box.x1);
}

static int32_t sort_boxes_reading_order(pion_ocr_box_t *boxes, int32_t n) {
    if (n <= 1) {
        return 0;
    }
    sort_box_t *tmp = (sort_box_t *)malloc((size_t)n * sizeof(sort_box_t));
    if (tmp == NULL) {
        return PION_OCR_E_NOMEM;
    }
    for (int32_t i = 0; i < n; i++) {
        const int32_t w = boxes[i].x1 - boxes[i].x0;
        const int32_t h = boxes[i].y1 - boxes[i].y0;
        tmp[i].box = boxes[i];
        tmp[i].w = w;
        tmp[i].h = h;
        tmp[i].cx = boxes[i].x0 + w / 2;
        tmp[i].cy = boxes[i].y0 + h / 2;
        tmp[i].group_id = 0;
    }
    qsort(tmp, (size_t)n, sizeof(sort_box_t), cmp_presort_box);

    // Assign deterministic group_id using fixed anchor of each row/column.
    int32_t gid = 0;
    int32_t anchor_vert = tmp[0].box.is_vertical;
    int32_t anchor_pos = anchor_vert ? tmp[0].cx : tmp[0].cy;
    int32_t anchor_span = anchor_vert ? tmp[0].w : tmp[0].h;
    tmp[0].group_id = gid;
    for (int32_t i = 1; i < n; i++) {
        const int32_t v = tmp[i].box.is_vertical;
        const int32_t pos = v ? tmp[i].cx : tmp[i].cy;
        const int32_t span = v ? tmp[i].w : tmp[i].h;
        const int32_t diff = pos >= anchor_pos ? (pos - anchor_pos) : (anchor_pos - pos);
        if (v != anchor_vert || diff > anchor_span / 2) {
            gid++;
            anchor_vert = v;
            anchor_pos = pos;
            anchor_span = span;
        }
        tmp[i].group_id = gid;
    }
    qsort(tmp, (size_t)n, sizeof(sort_box_t), cmp_final_box);
    for (int32_t i = 0; i < n; i++) {
        boxes[i] = tmp[i].box;
    }
    free(tmp);
    return 0;
}

int32_t pion_ocr_run_det(int64_t h, const uint8_t *pixels, int64_t pixels_len,
                         int32_t width, int32_t height, int32_t channels,
                         int32_t max_side_len,
                         pion_ocr_stop_fn should_stop, void *stop_ctx,
                         pion_ocr_box_t **out_boxes, int32_t *out_count) {
    if (out_boxes == NULL || out_count == NULL) {
        return PION_OCR_E_INVALID_ARG;
    }
    *out_boxes = NULL;
    *out_count = 0;

    const int32_t img_rc = validate_image(pixels, pixels_len, width, height, channels);
    if (img_rc != 0) {
        return img_rc;
    }
    if (max_side_len <= 0) {
        max_side_len = 960;
    }

    slot_t *s = NULL;
    ocr_inst_t *inst = NULL;
    const int32_t prc = pin_inst(h, &s, &inst);
    if (prc != 0) {
        return prc;
    }

    stop_proxy_t proxy = {.inst = inst, .user_stop = should_stop, .user_ctx = stop_ctx};
    if (stop_proxy_check(&proxy)) {
        unpin_inst(s);
        return PION_OCR_E_CANCELLED;
    }

    poe_box_t *raw_boxes = NULL;
    int32_t raw_count = 0;
    po_lock(&inst->conn_lock);
    const int32_t erc = poe_run_det(inst->engine, pixels, width, height, width * channels, channels,
                                    max_side_len, stop_proxy_check, &proxy, &raw_boxes, &raw_count);
    po_unlock(&inst->conn_lock);
    unpin_inst(s);

    if (erc != POE_OK) {
        poe_free(raw_boxes);
        return map_poe_error(erc);
    }
    if (raw_count <= 0 || raw_boxes == NULL) {
        poe_free(raw_boxes);
        return 0;
    }

    pion_ocr_box_t *res = (pion_ocr_box_t *)malloc((size_t)raw_count * sizeof(pion_ocr_box_t));
    if (res == NULL) {
        poe_free(raw_boxes);
        return PION_OCR_E_NOMEM;
    }
    int32_t valid = 0;
    for (int32_t i = 0; i < raw_count; i++) {
        int32_t x0 = raw_boxes[i].x0 < 0 ? 0 : raw_boxes[i].x0;
        int32_t y0 = raw_boxes[i].y0 < 0 ? 0 : raw_boxes[i].y0;
        int32_t x1 = raw_boxes[i].x1 > width ? width : raw_boxes[i].x1;
        int32_t y1 = raw_boxes[i].y1 > height ? height : raw_boxes[i].y1;
        if (x1 <= x0 || y1 <= y0) {
            continue;
        }
        res[valid].x0 = x0;
        res[valid].y0 = y0;
        res[valid].x1 = x1;
        res[valid].y1 = y1;
        res[valid].score = raw_boxes[i].score;
        res[valid].is_vertical = is_vertical_dims(x1 - x0, y1 - y0) ? 1 : 0;
        valid++;
    }
    poe_free(raw_boxes);

    if (valid == 0) {
        free(res);
        return 0;
    }
    const int32_t src = sort_boxes_reading_order(res, valid);
    if (src != 0) {
        free(res);
        return src;
    }
    *out_boxes = res;
    *out_count = valid;
    return 0;
}

// Extracts a single horizontal slice [slice_x, slice_x + slice_w) of the logical text line directly
// from the source image into `dst` (size slice_w * line_h * channels) without ever allocating or
// rotating the full line buffer.
// When rotate_ccw_90 == 0: line_w = cw, line_h = ch, dst(rx, ry) = src(x0 + slice_x + rx, y0 + ry).
// When rotate_ccw_90 != 0: line_w = ch, line_h = cw, dst(rx, ry) = src(x0 + cw - 1 - ry, y0 + slice_x + rx).
static void extract_line_slice(const uint8_t *pixels, int32_t src_w, int32_t channels,
                               int32_t x0, int32_t y0, int32_t cw, int32_t ch,
                               int rotate_ccw_90, int32_t slice_x, int32_t slice_w,
                               uint8_t *dst) {
    const size_t src_stride = (size_t)src_w * (size_t)channels;
    if (!rotate_ccw_90) {
        const size_t row_bytes = (size_t)slice_w * (size_t)channels;
        for (int32_t ry = 0; ry < ch; ry++) {
            const uint8_t *sp = pixels + (size_t)(y0 + ry) * src_stride +
                                (size_t)(x0 + slice_x) * (size_t)channels;
            memcpy(dst + (size_t)ry * row_bytes, sp, row_bytes);
        }
    } else {
        const int32_t line_h = cw;
        for (int32_t ry = 0; ry < line_h; ry++) {
            const int32_t sx = x0 + (cw - 1 - ry);
            for (int32_t rx = 0; rx < slice_w; rx++) {
                const int32_t sy = y0 + slice_x + rx;
                const uint8_t *sp = pixels + (size_t)sy * src_stride + (size_t)sx * (size_t)channels;
                uint8_t *dp = dst + ((size_t)ry * (size_t)slice_w + (size_t)rx) * (size_t)channels;
                for (int32_t c = 0; c < channels; c++) {
                    dp[c] = sp[c];
                }
            }
        }
    }
}

static int seam_tok_equal(const pion_ocr_seam_tok_t *a, const pion_ocr_seam_tok_t *b) {
    return a->byte_len == b->byte_len &&
           (a->byte_len == 0 || memcmp(a->utf8, b->utf8, (size_t)a->byte_len) == 0);
}

static float fabsf_c(float x) { return x < 0.0f ? -x : x; }

// Production monotonic 1-to-1 position-aligned seam merger for adjacent overlapping slices.
// - Tokens strictly outside [overlap_start - tol, overlap_end + tol] pass through directly.
// - Inside the overlap band, monotonic 1-to-1 DP maximizes same-character matches with
//   |gx_L - gx_R| <= tol (breaking ties by minimum total distance). Matched pairs merge into 1
//   token (preferring whichever is farther from its own slice cut edge).
// - Unmatched left tokens are kept iff global_x < cut; unmatched right tokens iff global_x >= cut.
int32_t pion_ocr_merge_seam(const pion_ocr_seam_tok_t *left, int32_t left_n,
                            const pion_ocr_seam_tok_t *right, int32_t right_n,
                            float overlap_start, float overlap_end, float tol,
                            pion_ocr_seam_tok_t **out_merged, int32_t *out_count) {
    if (out_merged == NULL || out_count == NULL || left_n < 0 || right_n < 0 ||
        (left_n > 0 && left == NULL) || (right_n > 0 && right == NULL) || tol < 0.0f) {
        return PION_OCR_E_INVALID_ARG;
    }
    *out_merged = NULL;
    *out_count = 0;

    const int32_t max_out = left_n + right_n;
    if (max_out == 0) {
        return 0;
    }
    pion_ocr_seam_tok_t *res = (pion_ocr_seam_tok_t *)malloc((size_t)max_out * sizeof(pion_ocr_seam_tok_t));
    if (res == NULL) {
        return PION_OCR_E_NOMEM;
    }
    int32_t out_n = 0;
    const float cut = (overlap_start + overlap_end) * 0.5f;

    // Partition left into strictly-before-overlap and overlap candidates.
    int32_t l_ov_start = 0;
    while (l_ov_start < left_n && left[l_ov_start].global_x < overlap_start - tol) {
        res[out_n++] = left[l_ov_start++];
    }
    const pion_ocr_seam_tok_t *lov = left + l_ov_start;
    const int32_t N = left_n - l_ov_start;

    // Partition right into overlap candidates and strictly-after-overlap.
    int32_t r_ov_end = 0;
    while (r_ov_end < right_n && right[r_ov_end].global_x <= overlap_end + tol) {
        r_ov_end++;
    }
    const pion_ocr_seam_tok_t *rov = right;
    const int32_t M = r_ov_end;

    if (N > 0 && M > 0 && (int64_t)(N + 1) * (int64_t)(M + 1) <= 65536) {
        const size_t cells = (size_t)(N + 1) * (size_t)(M + 1);
        int32_t *dp_cnt = (int32_t *)calloc(cells, sizeof(int32_t));
        float *dp_dist = (float *)calloc(cells, sizeof(float));
        uint8_t *choice = (uint8_t *)calloc(cells, sizeof(uint8_t));
        if (dp_cnt == NULL || dp_dist == NULL || choice == NULL) {
            free(dp_cnt);
            free(dp_dist);
            free(choice);
            free(res);
            return PION_OCR_E_NOMEM;
        }
        const int32_t stride = M + 1;
        for (int32_t i = N; i >= 0; i--) {
            for (int32_t j = M; j >= 0; j--) {
                if (i == N && j == M) continue;
                int32_t best_c = -1;
                float best_d = 1e30f;
                uint8_t best_ch = 0;

                if (i < N) {
                    const int32_t c = dp_cnt[(i + 1) * stride + j];
                    const float d = dp_dist[(i + 1) * stride + j];
                    if (c > best_c || (c == best_c && d < best_d)) {
                        best_c = c;
                        best_d = d;
                        best_ch = 0;
                    }
                }
                if (j < M) {
                    const int32_t c = dp_cnt[i * stride + (j + 1)];
                    const float d = dp_dist[i * stride + (j + 1)];
                    if (c > best_c || (c == best_c && d < best_d)) {
                        best_c = c;
                        best_d = d;
                        best_ch = 1;
                    }
                }
                if (i < N && j < M && seam_tok_equal(&lov[i], &rov[j])) {
                    const float dx = fabsf_c(lov[i].global_x - rov[j].global_x);
                    if (dx <= tol) {
                        const int32_t c = 1 + dp_cnt[(i + 1) * stride + (j + 1)];
                        const float d = dx + dp_dist[(i + 1) * stride + (j + 1)];
                        if (c > best_c || (c == best_c && d < best_d)) {
                            best_c = c;
                            best_d = d;
                            best_ch = 2;
                        }
                    }
                }
                dp_cnt[i * stride + j] = best_c;
                dp_dist[i * stride + j] = best_d;
                choice[i * stride + j] = best_ch;
            }
        }
        int32_t i = 0, j = 0;
        int32_t prev_matched_l = -2, prev_matched_r = -2;
        while (i < N || j < M) {
            const uint8_t ch = choice[i * stride + j];
            if (ch == 2 && i < N && j < M) {
                // Keep the copy farther from its slice cut edge (overlap_end for left, overlap_start for right).
                const float margin_l = overlap_end - lov[i].global_x;
                const float margin_r = rov[j].global_x - overlap_start;
                res[out_n++] = (margin_l >= margin_r) ? lov[i] : rov[j];
                prev_matched_l = i;
                prev_matched_r = j;
                i++;
                j++;
            } else if (ch == 0 && i < N) {
                const int adj_dup =
                    (i > 0 && prev_matched_l == i - 1 && seam_tok_equal(&lov[i - 1], &lov[i])) ||
                    (i + 1 < N && choice[(i + 1) * stride + j] == 2 && seam_tok_equal(&lov[i], &lov[i + 1]));
                if (lov[i].global_x < cut || adj_dup) {
                    res[out_n++] = lov[i];
                }
                i++;
            } else if (j < M) {
                const int adj_dup =
                    (j > 0 && prev_matched_r == j - 1 && seam_tok_equal(&rov[j - 1], &rov[j])) ||
                    (j + 1 < M && choice[i * stride + (j + 1)] == 2 && seam_tok_equal(&rov[j], &rov[j + 1]));
                if (rov[j].global_x >= cut || adj_dup) {
                    res[out_n++] = rov[j];
                }
                j++;
            } else {
                break;
            }
        }
        free(dp_cnt);
        free(dp_dist);
        free(choice);
    } else {
        for (int32_t i = 0; i < N; i++) {
            if (lov[i].global_x < cut) {
                res[out_n++] = lov[i];
            }
        }
        for (int32_t j = 0; j < M; j++) {
            if (rov[j].global_x >= cut) {
                res[out_n++] = rov[j];
            }
        }
    }

    for (int32_t j = r_ov_end; j < right_n; j++) {
        res[out_n++] = right[j];
    }

    *out_merged = res;
    *out_count = out_n;
    return 0;
}

int32_t pion_ocr_run_rec_argmax(int64_t h, const uint8_t *pixels, int64_t pixels_len,
                                int32_t width, int32_t height, int32_t channels,
                                int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                int32_t vertical_mode,
                                pion_ocr_stop_fn should_stop, void *stop_ctx,
                                char **out_text, int64_t *out_len, float *out_score) {
    if (out_text == NULL || out_len == NULL || out_score == NULL) {
        return PION_OCR_E_INVALID_ARG;
    }
    *out_text = NULL;
    *out_len = 0;
    *out_score = 0.0f;

    const int32_t img_rc = validate_image(pixels, pixels_len, width, height, channels);
    if (img_rc != 0) {
        return img_rc;
    }
    if (vertical_mode < PION_OCR_ORIENT_AUTO || vertical_mode > PION_OCR_ORIENT_VERTICAL) {
        return PION_OCR_E_INVALID_ARG;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > width) x1 = width;
    if (y1 > height) y1 = height;
    if (x1 <= x0 || y1 <= y0) {
        return PION_OCR_E_INVALID_ARG;
    }

    const int32_t cw = x1 - x0;
    const int32_t ch = y1 - y0;
    const int rotate = (vertical_mode == PION_OCR_ORIENT_VERTICAL) ||
                       (vertical_mode == PION_OCR_ORIENT_AUTO && is_vertical_dims(cw, ch));
    const int32_t line_w = rotate ? ch : cw;
    const int32_t line_h = rotate ? cw : ch;

    slot_t *s = NULL;
    ocr_inst_t *inst = NULL;
    const int32_t prc = pin_inst(h, &s, &inst);
    if (prc != 0) {
        return prc;
    }

    stop_proxy_t proxy = {.inst = inst, .user_stop = should_stop, .user_ctx = stop_ctx};
    if (stop_proxy_check(&proxy)) {
        unpin_inst(s);
        return PION_OCR_E_CANCELLED;
    }

    // Allocate ONLY a single slice buffer (width <= 1600 px) to strictly bound peak memory.
    const int32_t max_sw = line_w < PION_OCR_MAX_LINE_WIDTH ? line_w : PION_OCR_MAX_LINE_WIDTH;
    uint8_t *slice_buf = (uint8_t *)malloc((size_t)max_sw * (size_t)line_h * (size_t)channels);
    if (slice_buf == NULL) {
        unpin_inst(s);
        return PION_OCR_E_NOMEM;
    }

    // Single-slice fast path (no seam merge needed).
    if (line_w <= PION_OCR_MAX_LINE_WIDTH) {
        extract_line_slice(pixels, width, channels, x0, y0, cw, ch, rotate, 0, line_w, slice_buf);
        char *part_text = NULL;
        int64_t part_len = 0;
        float part_score = 0.0f;
        po_lock(&inst->conn_lock);
        const int32_t erc = poe_run_rec_argmax(inst->engine, slice_buf, line_w, line_h,
                                               line_w * channels, channels,
                                               stop_proxy_check, &proxy,
                                               &part_text, &part_len, &part_score,
                                               NULL, NULL);
        po_unlock(&inst->conn_lock);
        free(slice_buf);
        unpin_inst(s);
        if (erc != POE_OK) {
            poe_free(part_text);
            return map_poe_error(erc);
        }
        if (part_len < 0 || (part_len > 0 && (part_text == NULL || memchr(part_text, 0, (size_t)part_len) != NULL))) {
            poe_free(part_text);
            return PION_OCR_E_ENGINE;
        }
        char *copy = (char *)malloc((size_t)part_len + 1);
        if (copy == NULL) {
            poe_free(part_text);
            return PION_OCR_E_NOMEM;
        }
        if (part_len > 0) {
            memcpy(copy, part_text, (size_t)part_len);
        }
        copy[part_len] = '\0';
        poe_free(part_text);
        *out_text = copy;
        *out_len = part_len;
        *out_score = part_score;
        return 0;
    }

    // Multi-slice path with monotonic 1-to-1 position-aligned seam merging.
    const int32_t step = PION_OCR_MAX_LINE_WIDTH - PION_OCR_SLICE_OVERLAP;
    const float seam_tol = (float)PION_OCR_SLICE_OVERLAP * 0.5f;

    char **kept_texts = NULL;
    int32_t kept_count = 0, kept_cap = 0;
    pion_ocr_seam_tok_t *merged = NULL;
    int32_t merged_n = 0;
    int32_t prev_end = 0;
    int32_t rc = 0;

    for (int32_t sx = 0; sx < line_w;) {
        if (stop_proxy_check(&proxy)) {
            rc = PION_OCR_E_CANCELLED;
            break;
        }
        int32_t sw = line_w - sx;
        if (sw > PION_OCR_MAX_LINE_WIDTH) {
            sw = PION_OCR_MAX_LINE_WIDTH;
        }
        const int is_last = (sx + sw >= line_w);
        extract_line_slice(pixels, width, channels, x0, y0, cw, ch, rotate, sx, sw, slice_buf);

        char *part_text = NULL;
        int64_t part_len = 0;
        float part_score = 0.0f;
        poe_token_t *part_toks = NULL;
        int32_t part_tok_n = 0;
        po_lock(&inst->conn_lock);
        const int32_t erc = poe_run_rec_argmax(inst->engine, slice_buf, sw, line_h,
                                               sw * channels, channels,
                                               stop_proxy_check, &proxy,
                                               &part_text, &part_len, &part_score,
                                               &part_toks, &part_tok_n);
        po_unlock(&inst->conn_lock);
        if (erc != POE_OK) {
            poe_free(part_text);
            poe_free(part_toks);
            rc = map_poe_error(erc);
            break;
        }
        if (part_len < 0 || (part_len > 0 && (part_text == NULL || memchr(part_text, 0, (size_t)part_len) != NULL))) {
            poe_free(part_text);
            poe_free(part_toks);
            rc = PION_OCR_E_ENGINE;
            break;
        }

        // Retain part_text until final string assembly so seam tokens can borrow pointers safely.
        if (kept_count == kept_cap) {
            int32_t ncap = kept_cap == 0 ? 8 : kept_cap * 2;
            char **nk = (char **)realloc(kept_texts, (size_t)ncap * sizeof(char *));
            if (nk == NULL) {
                poe_free(part_text);
                poe_free(part_toks);
                rc = PION_OCR_E_NOMEM;
                break;
            }
            kept_texts = nk;
            kept_cap = ncap;
        }
        kept_texts[kept_count++] = part_text;

        pion_ocr_seam_tok_t *cur = NULL;
        int32_t cur_n = 0;
        if (part_tok_n > 0 && part_toks != NULL) {
            cur = (pion_ocr_seam_tok_t *)malloc((size_t)part_tok_n * sizeof(pion_ocr_seam_tok_t));
            if (cur == NULL) {
                poe_free(part_toks);
                rc = PION_OCR_E_NOMEM;
                break;
            }
            for (int32_t i = 0; i < part_tok_n; i++) {
                if (part_toks[i].byte_off < 0 || part_toks[i].byte_len < 0 ||
                    (int64_t)part_toks[i].byte_off + (int64_t)part_toks[i].byte_len > part_len) {
                    rc = PION_OCR_E_ENGINE;
                    break;
                }
                cur[cur_n].utf8 = part_text + part_toks[i].byte_off;
                cur[cur_n].byte_len = part_toks[i].byte_len;
                cur[cur_n].global_x = (float)sx + part_toks[i].center_x;
                cur[cur_n].score = part_toks[i].score;
                cur_n++;
            }
            poe_free(part_toks);
            if (rc != 0) {
                free(cur);
                break;
            }
        } else {
            poe_free(part_toks);
            if (part_len > 0) {
                cur = (pion_ocr_seam_tok_t *)malloc(sizeof(pion_ocr_seam_tok_t));
                if (cur == NULL) {
                    rc = PION_OCR_E_NOMEM;
                    break;
                }
                cur[0].utf8 = part_text;
                cur[0].byte_len = (int32_t)part_len;
                cur[0].global_x = (float)sx + (float)sw * 0.5f;
                cur[0].score = part_score;
                cur_n = 1;
            }
        }

        if (sx == 0) {
            merged = cur;
            merged_n = cur_n;
        } else {
            pion_ocr_seam_tok_t *next_merged = NULL;
            int32_t next_n = 0;
            rc = pion_ocr_merge_seam(merged, merged_n, cur, cur_n,
                                     (float)sx, (float)prev_end, seam_tol,
                                     &next_merged, &next_n);
            free(merged);
            free(cur);
            merged = next_merged;
            merged_n = next_n;
            if (rc != 0) break;
        }

        prev_end = sx + sw;
        if (is_last) {
            break;
        }
        sx += step;
    }

    free(slice_buf);
    unpin_inst(s);

    char *acc = NULL;
    size_t acc_len = 0;
    double score_weighted = 0.0;
    double score_weight = 0.0;

    if (rc == 0) {
        for (int32_t i = 0; i < merged_n; i++) {
            acc_len += (size_t)merged[i].byte_len;
        }
        acc = (char *)malloc(acc_len + 1);
        if (acc == NULL) {
            rc = PION_OCR_E_NOMEM;
        } else {
            size_t pos = 0;
            for (int32_t i = 0; i < merged_n; i++) {
                if (merged[i].byte_len > 0) {
                    memcpy(acc + pos, merged[i].utf8, (size_t)merged[i].byte_len);
                    pos += (size_t)merged[i].byte_len;
                    score_weighted += (double)merged[i].score * (double)merged[i].byte_len;
                    score_weight += (double)merged[i].byte_len;
                }
            }
            acc[pos] = '\0';
        }
    }

    free(merged);
    for (int32_t i = 0; i < kept_count; i++) {
        poe_free(kept_texts[i]);
    }
    free(kept_texts);

    if (rc != 0) {
        free(acc);
        return rc;
    }
    *out_text = acc;
    *out_len = (int64_t)acc_len;
    *out_score = score_weight > 0.0 ? (float)(score_weighted / score_weight) : 0.0f;
    return 0;
}

void pion_ocr_free(void *p) { free(p); }

static void let_go(void *object) {
    int64_t h = 0;
    memcpy(&h, object, sizeof(h));
    (void)pion_ocr_close(h);
}

void pion_ocr_own(int64_t h, void *out) {
    void *o = pion_alloc(sizeof(h), 4, let_go);
    memcpy(o, &h, sizeof(h));
    memcpy(out, &o, sizeof(o));
}

#if defined(PION_OCR_TESTING)
int64_t pion_ocr_test_live(void) {
    po_lock(&g_table_lock);
    const int64_t n = g_live;
    po_unlock(&g_table_lock);
    return n;
}

void pion_ocr_test_sha256(const void *p, int64_t n, char *hex65) {
    po_sha_t s;
    po_sha_init(&s);
    if (n > 0) {
        po_sha_update(&s, p, (size_t)n);
    }
    po_sha_hex(&s, hex65);
}
#endif
