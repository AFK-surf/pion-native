// An engine for the tests, in place of the library. It separates nothing: stem k of a block is the block times (k + 1) times
// the first number of the model. It has no thread and no clock of its own, and what goes wrong is what a test asks for.
#if !defined(_POSIX_C_SOURCE) && !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_audio_stems_fake.h"

#include "pion_audio_stems_engine.h"

#include <stdlib.h>

#if defined(_WIN32)

// No bridge there that asks for an engine.
int64_t pion_audio_stems_fake_get(int32_t what) { return (void)what, 0; }
void pion_audio_stems_fake_set(int32_t what, int64_t value) { (void)what, (void)value; }
void pion_audio_stems_fake_reset(void) {}
int32_t pion_audio_stems_fake_wait(int32_t what, int64_t value) { return (void)what, (void)value, 0; }

#else

#include <pthread.h>
#include <time.h>

struct pase_model {
    int32_t frames, stems;
    float gain;
};

#define NORMAL {[FAKE_ABI] = PASE_ABI, [FAKE_FRAMES] = 8, [FAKE_STEMS] = 2}

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_values[FAKE_COUNT] = NORMAL;

static void nap(void) { nanosleep(&(struct timespec){0, 1000000}, NULL); }

int64_t pion_audio_stems_fake_get(int32_t what) {
    pthread_mutex_lock(&g_lock);
    const int64_t v = g_values[what];
    pthread_mutex_unlock(&g_lock);
    return v;
}

void pion_audio_stems_fake_set(int32_t what, int64_t value) {
    pthread_mutex_lock(&g_lock);
    g_values[what] = value;
    pthread_mutex_unlock(&g_lock);
}

static int64_t add(int32_t what, int64_t by) {
    pthread_mutex_lock(&g_lock);
    const int64_t v = g_values[what] += by;
    pthread_mutex_unlock(&g_lock);
    return v;
}

void pion_audio_stems_fake_reset(void) {
    static const int64_t normal[FAKE_COUNT] = NORMAL;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < FAKE_COUNT; i++) {
        g_values[i] = i == FAKE_MODELS || i == FAKE_INSIDE ? g_values[i] : normal[i];
    }
    pthread_mutex_unlock(&g_lock);
}

int32_t pion_audio_stems_fake_wait(int32_t what, int64_t value) {
    for (int i = 0; i < 10000; i++) {
        if (pion_audio_stems_fake_get(what) == value) {
            return 1;
        }
        nap();
    }
    return 0;
}

int32_t pase_abi(void) { return (int32_t)pion_audio_stems_fake_get(FAKE_ABI); }

pase_model *pase_model_open(int32_t kind, const pase_tensor *t, int32_t count, pase_read_fn read, void *ctx, int32_t flags, int32_t *status) {
    *status = (int32_t)pion_audio_stems_fake_get(FAKE_OPEN);
    if (*status == PASE_OK && ((kind != PASE_LEAP && kind != PASE_SUBROFORMER) || (flags & ~PASE_PLAIN) != 0 || count < 1)) {
        *status = PASE_BAD_MODEL;
    }
    pase_model *m = *status == PASE_OK ? calloc(1, sizeof *m) : NULL;
    if (m == NULL) {
        return NULL;
    }
    m->frames = (int32_t)pion_audio_stems_fake_get(FAKE_FRAMES);
    m->stems = (int32_t)pion_audio_stems_fake_get(FAKE_STEMS);
    for (int32_t i = 0; i < count && *status == PASE_OK; i++) {
        float *v = malloc((size_t)t[i].size);
        if (v == NULL) {
            *status = PASE_NO_MEMORY;
        } else if (!read(ctx, t[i].at, v, (size_t)t[i].size)) {
            *status = PASE_UNREADABLE;
        } else {
            m->gain = i == 0 ? v[0] : m->gain;
            add(FAKE_READ, t[i].size / 4);
        }
        free(v);
    }
    if (*status != PASE_OK) {
        free(m);
        return NULL;
    }
    add(FAKE_MODELS, 1);
    return m;
}

void pase_model_close(pase_model *m) {
    free(m);
    add(FAKE_MODELS, -1);
}

int32_t pase_model_frames(const pase_model *m) { return m->frames; }
int32_t pase_model_stems(const pase_model *m) { return m->stems; }

int32_t pase_model_run(pase_model *m, const float *in, float *out, int (*stop)(void *), void *ctx) {
    const int64_t inside = add(FAKE_INSIDE, 1);
    pthread_mutex_lock(&g_lock);
    g_values[FAKE_MOST] = g_values[FAKE_MOST] > inside ? g_values[FAKE_MOST] : inside;
    g_values[FAKE_RUNS]++;
    pthread_mutex_unlock(&g_lock);
    int is_over = stop(ctx);
    while (!is_over && pion_audio_stems_fake_get(FAKE_HOLD) != 0) {
        nap();
        is_over = stop(ctx);
    }
    const int32_t status = is_over ? PASE_STOPPED : (int32_t)pion_audio_stems_fake_get(FAKE_RUN);
    for (int32_t k = 0; status == PASE_OK && k < m->stems; k++) {
        for (int32_t i = 0; i < 2 * m->frames; i++) {
            *out++ = in[i] * (float)(k + 1) * m->gain;
        }
    }
    add(FAKE_INSIDE, -1);
    return status;
}

#endif
