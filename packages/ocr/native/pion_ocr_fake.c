// Deterministic fake OCR engine for CI and model-free unit/e2e tests (zero weight downloads).
// Implements pion_ocr_engine.h (POE_ABI == 2): supports injected boxes, UTF-8-safe fixed text,
// pixel-driven CTC run midpoint tokens for seam alignment, det gate for concurrency tests, and
// crop dimension/pixel inspection.
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_ocr_fake.h"
#include "pion_ocr_engine.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef SRWLOCK fake_lock_t;
#define FAKE_LOCK_INIT SRWLOCK_INIT
static void fake_lock(fake_lock_t *l) { AcquireSRWLockExclusive(l); }
static void fake_unlock(fake_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void fake_yield(void) { SwitchToThread(); }
#else
#include <pthread.h>
#include <sched.h>
typedef pthread_mutex_t fake_lock_t;
#define FAKE_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
static void fake_lock(fake_lock_t *l) { pthread_mutex_lock(l); }
static void fake_unlock(fake_lock_t *l) { pthread_mutex_unlock(l); }
static void fake_yield(void) { sched_yield(); }
#endif

struct poe_engine {
    int32_t threads;
};

#define FAKE_MAX_BOXES 64
#define FAKE_MAX_TEXT 512
#define FAKE_MAX_TOKENS 32
#define FAKE_MAX_TOK_LEN 16

static fake_lock_t g_fake_lock = FAKE_LOCK_INIT;
static poe_box_t g_fake_boxes[FAKE_MAX_BOXES];
static int32_t g_fake_box_count = 0;
static int32_t g_fake_has_custom_boxes = 0;
static char g_fake_rec_text[FAKE_MAX_TEXT];
static int32_t g_fake_has_custom_text = 0;
static char g_fake_tokens[FAKE_MAX_TOKENS][FAKE_MAX_TOK_LEN];
static int32_t g_fake_token_count = 0;
static int32_t g_fake_pixel_mode = 0;
static float g_fake_rec_score = 0.98f;
static int32_t g_fake_det_rc = POE_OK;
static int32_t g_fake_rec_rc = POE_OK;
static atomic_int *g_det_gate_entered = NULL;
static atomic_int *g_det_gate_release = NULL;
static atomic_int g_fake_abi = POE_ABI;
static atomic_int g_fake_live = 0;
static atomic_int g_fake_det_calls = 0;
static atomic_int g_fake_rec_calls = 0;
static atomic_int g_fake_last_rec_w = 0;
static atomic_int g_fake_last_rec_h = 0;
static atomic_int g_fake_max_rec_w = 0;

static size_t utf8_truncate_len(const char *s, size_t max_bytes) {
    size_t len = strlen(s);
    if (len <= max_bytes) {
        return len;
    }
    size_t end = max_bytes;
    while (end > 0 && (((unsigned char)s[end] & 0xC0u) == 0x80u)) {
        end--;
    }
    if (end > 0) {
        size_t start = end;
        while (start > 0 && (((unsigned char)s[start - 1] & 0xC0u) == 0x80u)) {
            start--;
        }
        if (start > 0) {
            const unsigned char lead = (unsigned char)s[start - 1];
            size_t seq_len = 1;
            if ((lead & 0xE0u) == 0xC0u) seq_len = 2;
            else if ((lead & 0xF0u) == 0xE0u) seq_len = 3;
            else if ((lead & 0xF8u) == 0xF0u) seq_len = 4;
            if ((start - 1) + seq_len > max_bytes) {
                end = start - 1;
            }
        }
    }
    return end;
}

void pion_ocr_fake_reset(void) {
    fake_lock(&g_fake_lock);
    g_fake_box_count = 0;
    g_fake_has_custom_boxes = 0;
    g_fake_rec_text[0] = '\0';
    g_fake_has_custom_text = 0;
    g_fake_token_count = 0;
    g_fake_pixel_mode = 0;
    g_fake_rec_score = 0.98f;
    g_fake_det_rc = POE_OK;
    g_fake_rec_rc = POE_OK;
    g_det_gate_entered = NULL;
    g_det_gate_release = NULL;
    fake_unlock(&g_fake_lock);
    atomic_store(&g_fake_abi, POE_ABI);
    atomic_store(&g_fake_det_calls, 0);
    atomic_store(&g_fake_rec_calls, 0);
    atomic_store(&g_fake_last_rec_w, 0);
    atomic_store(&g_fake_last_rec_h, 0);
    atomic_store(&g_fake_max_rec_w, 0);
}

void pion_ocr_fake_set_boxes(const poe_box_t *boxes, int32_t count) {
    fake_lock(&g_fake_lock);
    if (boxes == NULL || count < 0) {
        g_fake_has_custom_boxes = 0;
        g_fake_box_count = 0;
    } else {
        if (count > FAKE_MAX_BOXES) count = FAKE_MAX_BOXES;
        if (count > 0) memcpy(g_fake_boxes, boxes, (size_t)count * sizeof(poe_box_t));
        g_fake_box_count = count;
        g_fake_has_custom_boxes = 1;
    }
    fake_unlock(&g_fake_lock);
}

void pion_ocr_fake_set_rec_text(const char *text, float score) {
    fake_lock(&g_fake_lock);
    g_fake_pixel_mode = 0;
    if (text == NULL || text[0] == '\0') {
        g_fake_rec_text[0] = '\0';
        g_fake_has_custom_text = 0;
    } else {
        const size_t n = utf8_truncate_len(text, FAKE_MAX_TEXT - 1);
        memcpy(g_fake_rec_text, text, n);
        g_fake_rec_text[n] = '\0';
        g_fake_has_custom_text = 1;
    }
    g_fake_rec_score = score;
    fake_unlock(&g_fake_lock);
}

void pion_ocr_fake_set_rec_pixel_tokens(const char *const *tokens, int32_t count, float score) {
    fake_lock(&g_fake_lock);
    g_fake_has_custom_text = 0;
    if (tokens == NULL || count <= 0) {
        g_fake_pixel_mode = 0;
        g_fake_token_count = 0;
    } else {
        if (count > FAKE_MAX_TOKENS) count = FAKE_MAX_TOKENS;
        for (int32_t i = 0; i < count; i++) {
            const char *t = tokens[i] != NULL ? tokens[i] : "";
            const size_t n = utf8_truncate_len(t, FAKE_MAX_TOK_LEN - 1);
            memcpy(g_fake_tokens[i], t, n);
            g_fake_tokens[i][n] = '\0';
        }
        g_fake_token_count = count;
        g_fake_pixel_mode = 1;
    }
    g_fake_rec_score = score;
    fake_unlock(&g_fake_lock);
}

void pion_ocr_fake_set_error(int32_t det_rc, int32_t rec_rc) {
    fake_lock(&g_fake_lock);
    g_fake_det_rc = det_rc;
    g_fake_rec_rc = rec_rc;
    fake_unlock(&g_fake_lock);
}

void pion_ocr_fake_set_abi(int32_t abi) { atomic_store(&g_fake_abi, abi); }

void pion_ocr_fake_set_det_gate(void *entered_atomic_int, void *release_atomic_int) {
    fake_lock(&g_fake_lock);
    g_det_gate_entered = (atomic_int *)entered_atomic_int;
    g_det_gate_release = (atomic_int *)release_atomic_int;
    fake_unlock(&g_fake_lock);
}

int32_t pion_ocr_fake_live_engines(void) { return atomic_load(&g_fake_live); }
int32_t pion_ocr_fake_det_calls(void) { return atomic_load(&g_fake_det_calls); }
int32_t pion_ocr_fake_rec_calls(void) { return atomic_load(&g_fake_rec_calls); }
int32_t pion_ocr_fake_last_rec_width(void) { return atomic_load(&g_fake_last_rec_w); }
int32_t pion_ocr_fake_last_rec_height(void) { return atomic_load(&g_fake_last_rec_h); }
int32_t pion_ocr_fake_max_rec_width(void) { return atomic_load(&g_fake_max_rec_w); }

int32_t poe_abi(void) { return atomic_load(&g_fake_abi); }

poe_engine *poe_open_memory(const uint8_t *det_param, size_t det_param_len,
                            const uint8_t *det_bin, size_t det_bin_len,
                            const uint8_t *rec_param, size_t rec_param_len,
                            const uint8_t *rec_bin, size_t rec_bin_len,
                            const uint8_t *dict, size_t dict_len,
                            int32_t threads) {
    if (det_param == NULL || det_param_len == 0 || det_bin == NULL || det_bin_len == 0 ||
        rec_param == NULL || rec_param_len == 0 || rec_bin == NULL || rec_bin_len == 0 ||
        dict == NULL || dict_len == 0) {
        return NULL;
    }
    poe_engine *e = (poe_engine *)malloc(sizeof(*e));
    if (e == NULL) return NULL;
    e->threads = threads;
    atomic_fetch_add(&g_fake_live, 1);
    return e;
}

void poe_close(poe_engine *e) {
    if (e != NULL) {
        free(e);
        atomic_fetch_sub(&g_fake_live, 1);
    }
}

int32_t poe_run_det(poe_engine *e, const uint8_t *pixels, int32_t width, int32_t height,
                    int32_t stride, int32_t channels, int32_t max_side_len,
                    poe_stop_fn should_stop, void *stop_ctx,
                    poe_box_t **out_boxes, int32_t *out_count) {
    (void)e;
    (void)stride;
    (void)channels;
    (void)max_side_len;
    if (pixels == NULL || width <= 0 || height <= 0 || out_boxes == NULL || out_count == NULL) {
        return POE_INVALID;
    }
    atomic_fetch_add(&g_fake_det_calls, 1);
    fake_lock(&g_fake_lock);
    atomic_int *gate_entered = g_det_gate_entered;
    atomic_int *gate_release = g_det_gate_release;
    const int32_t err = g_fake_det_rc;
    const int32_t has_custom = g_fake_has_custom_boxes;
    int32_t n = g_fake_box_count;
    poe_box_t local[FAKE_MAX_BOXES];
    if (has_custom && n > 0) {
        memcpy(local, g_fake_boxes, (size_t)n * sizeof(poe_box_t));
    }
    fake_unlock(&g_fake_lock);

    if (gate_entered != NULL && gate_release != NULL) {
        atomic_fetch_add(gate_entered, 1);
        while (atomic_load(gate_release) == 0) {
            fake_yield();
        }
    }
    if (should_stop != NULL && should_stop(stop_ctx) != 0) {
        return POE_STOPPED;
    }
    if (err != POE_OK) {
        return err;
    }
    if (!has_custom) {
        n = 1;
        local[0].x0 = width / 10;
        local[0].y0 = height / 10;
        local[0].x1 = width - width / 10;
        local[0].y1 = height - height / 10;
        if (local[0].x1 <= local[0].x0) local[0].x1 = width;
        if (local[0].y1 <= local[0].y0) local[0].y1 = height;
        local[0].score = 0.95f;
    }
    if (n == 0) {
        *out_boxes = NULL;
        *out_count = 0;
        return POE_OK;
    }
    poe_box_t *res = (poe_box_t *)malloc((size_t)n * sizeof(poe_box_t));
    if (res == NULL) return POE_NOMEM;
    memcpy(res, local, (size_t)n * sizeof(poe_box_t));
    *out_boxes = res;
    *out_count = n;
    return POE_OK;
}

int32_t poe_run_rec_argmax(poe_engine *e, const uint8_t *pixels, int32_t width, int32_t height,
                           int32_t stride, int32_t channels,
                           poe_stop_fn should_stop, void *stop_ctx,
                           char **out_text, int64_t *out_len, float *out_score,
                           poe_token_t **out_tokens, int32_t *out_token_count) {
    (void)e;
    if (pixels == NULL || width <= 0 || height <= 0 || stride < width * channels ||
        (channels != 3 && channels != 4) || out_text == NULL || out_len == NULL || out_score == NULL) {
        return POE_INVALID;
    }
    if (out_tokens != NULL) *out_tokens = NULL;
    if (out_token_count != NULL) *out_token_count = 0;

    atomic_fetch_add(&g_fake_rec_calls, 1);
    atomic_store(&g_fake_last_rec_w, width);
    atomic_store(&g_fake_last_rec_h, height);
    int32_t prev_max = atomic_load(&g_fake_max_rec_w);
    while (width > prev_max && !atomic_compare_exchange_weak(&g_fake_max_rec_w, &prev_max, width)) {
    }
    if (should_stop != NULL && should_stop(stop_ctx) != 0) {
        return POE_STOPPED;
    }

    fake_lock(&g_fake_lock);
    const int32_t err = g_fake_rec_rc;
    const int32_t has_custom = g_fake_has_custom_text;
    const int32_t pixel_mode = g_fake_pixel_mode;
    const int32_t tok_count = g_fake_token_count;
    char custom[FAKE_MAX_TEXT];
    char tokens[FAKE_MAX_TOKENS][FAKE_MAX_TOK_LEN];
    if (has_custom) memcpy(custom, g_fake_rec_text, sizeof(custom));
    if (pixel_mode && tok_count > 0) memcpy(tokens, g_fake_tokens, (size_t)tok_count * sizeof(tokens[0]));
    const float score = g_fake_rec_score;
    fake_unlock(&g_fake_lock);

    if (err != POE_OK) {
        return err;
    }

    if (pixel_mode && tok_count > 0) {
        char *acc = NULL;
        size_t acc_len = 0, acc_cap = 0;
        poe_token_t *tarr = NULL;
        int32_t tn = 0, tcap = 0;

        int32_t x = 0;
        while (x < width) {
            const int32_t id = (int32_t)pixels[(size_t)x * (size_t)channels];
            int32_t x_end = x + 1;
            while (x_end < width && (int32_t)pixels[(size_t)x_end * (size_t)channels] == id) {
                x_end++;
            }
            if (id > 0 && id <= tok_count) {
                const char *tok = tokens[id - 1];
                const size_t tlen = strlen(tok);
                const int32_t off = (int32_t)acc_len;
                if (acc_len + tlen + 1 > acc_cap) {
                    size_t ncap = acc_cap == 0 ? 64 : acc_cap * 2;
                    while (ncap < acc_len + tlen + 1) ncap *= 2;
                    char *nb = (char *)realloc(acc, ncap);
                    if (nb == NULL) {
                        free(acc);
                        free(tarr);
                        return POE_NOMEM;
                    }
                    acc = nb;
                    acc_cap = ncap;
                }
                memcpy(acc + acc_len, tok, tlen);
                acc_len += tlen;
                acc[acc_len] = '\0';

                if (out_tokens != NULL && out_token_count != NULL) {
                    if (tn == tcap) {
                        int32_t ncap = tcap == 0 ? 32 : tcap * 2;
                        poe_token_t *nt = (poe_token_t *)realloc(tarr, (size_t)ncap * sizeof(poe_token_t));
                        if (nt == NULL) {
                            free(acc);
                            free(tarr);
                            return POE_NOMEM;
                        }
                        tarr = nt;
                        tcap = ncap;
                    }
                    tarr[tn].byte_off = off;
                    tarr[tn].byte_len = (int32_t)tlen;
                    tarr[tn].center_x = ((float)x + (float)x_end) * 0.5f;
                    tarr[tn].score = score;
                    tn++;
                }
            }
            x = x_end;
        }
        if (acc == NULL) {
            acc = (char *)malloc(1);
            if (acc == NULL) {
                free(tarr);
                return POE_NOMEM;
            }
            acc[0] = '\0';
        }
        *out_text = acc;
        *out_len = (int64_t)acc_len;
        *out_score = acc_len > 0 ? score : 0.0f;
        if (out_tokens != NULL && out_token_count != NULL) {
            *out_tokens = tarr;
            *out_token_count = tn;
        } else {
            free(tarr);
        }
        return POE_OK;
    }

    char buf[FAKE_MAX_TEXT];
    int n = has_custom
                ? snprintf(buf, sizeof(buf), "%s", custom)
                : snprintf(buf, sizeof(buf), "w=%d,h=%d,p0=%u,%u,%u",
                           width, height, (unsigned)pixels[0], (unsigned)pixels[1], (unsigned)pixels[2]);
    if (n < 0) return POE_FAILED;
    size_t len = (size_t)n;
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    char *copy = (char *)malloc(len + 1);
    if (copy == NULL) return POE_NOMEM;
    memcpy(copy, buf, len);
    copy[len] = '\0';
    poe_token_t *tarr = NULL;
    int32_t tn = 0;
    if (out_tokens != NULL && out_token_count != NULL && len > 0) {
        tarr = (poe_token_t *)malloc(sizeof(poe_token_t));
        if (tarr == NULL) {
            free(copy);
            return POE_NOMEM;
        }
        tarr[0].byte_off = 0;
        tarr[0].byte_len = (int32_t)len;
        tarr[0].center_x = (float)width * 0.5f;
        tarr[0].score = score;
        tn = 1;
    }
    *out_text = copy;
    *out_len = (int64_t)len;
    *out_score = score;
    if (out_tokens != NULL && out_token_count != NULL) {
        *out_tokens = tarr;
        *out_token_count = tn;
    }
    return POE_OK;
}

void poe_free(void *p) { free(p); }
