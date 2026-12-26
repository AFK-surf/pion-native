// An engine for the tests of the bridge, in place of the library. It reads a model without looking at it, and "hears"
// words made of samples: a stretch of one value is a word, the value its number, 0 is silence. A word that the piece it
// is given cuts is heard cut, like a real one. From SAY_ on the value says what goes wrong.

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "pion_whisper_fake.h"
#include "pion_whisper_engine.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static void nap(void) { Sleep(1); }
#else
#include <time.h>
static void nap(void) { nanosleep(&(struct timespec){0, 1000000}, NULL); }
#endif

struct pwe_model {
    int multilingual;
};
struct pwe_job {
    pwe_model *m;
};

static atomic_int g_models, g_jobs, g_threads, g_processors;
static atomic_llong g_heard;
int fake_models(void) { return g_models; }
int fake_jobs(void) { return g_jobs; }
int fake_threads(void) { return g_threads; }
int fake_processors(void) { return g_processors; }
long long fake_heard_samples(void) { return g_heard; }

int32_t pwe_abi(void) { return PWE_ABI; }
const char *pwe_cpu(void) { return "fake"; }
int32_t pwe_language(const char *c) { return strcmp(c, "en") == 0 || strcmp(c, "zh") == 0 || strcmp(c, "ja") == 0; }

pwe_model *pwe_model_open(pwe_read_fn read, pwe_end_fn end, void *ctx, int32_t gpu) {
    char buf[4096];
    int32_t vocab = 0;
    (void)gpu;
    read(ctx, buf, 48);
    memcpy(&vocab, buf + 4, 4);
    read(ctx, buf, 4); // hardly the whole file: the time is for the tests
    if (end(ctx)) {
        return NULL;
    }
    pwe_model *m = malloc(sizeof *m);
    if (m != NULL) {
        m->multilingual = vocab >= 51865;
        g_models++;
    }
    return m;
}
void pwe_model_close(pwe_model *m) {
    if (m != NULL) {
        free(m);
        g_models--;
    }
}
int32_t pwe_model_multilingual(const pwe_model *m) { return m->multilingual; }
int32_t pwe_model_on_gpu(const pwe_model *m) { return m == NULL; }

pwe_job *pwe_job_open(pwe_model *m) {
    pwe_job *j = malloc(sizeof *j);
    if (j != NULL) {
        j->m = m;
        g_jobs++;
    }
    return j;
}
void pwe_job_close(pwe_job *j) {
    if (j != NULL) {
        free(j);
        g_jobs--;
    }
}

int32_t pwe_job_run(pwe_job *j, pwe_run *r) {
    char text[4200];
    int percent = -1;
    (void)j;
    g_threads = r->threads;
    g_processors = r->processors;
    g_heard += r->samples;
    strcpy(r->found, r->language[0] != 0 ? r->language : "zh");
    for (int32_t i = 0; i < r->samples;) {
        const int value = (int)(r->pcm[i] * 32768.0f);
        int32_t end = i;
        while (end < r->samples && r->pcm[end] == r->pcm[i]) {
            end++;
        }
        if (value == SAY_BROKEN || value == SAY_FAILED) {
            return value == SAY_BROKEN ? PWE_BROKEN : PWE_FAILED;
        }
        while (value == SAY_WAIT && !r->stop(r->ctx)) {
            nap(); // `stop` takes the job's lock: without a rest nobody else may get it
        }
        if (r->stop(r->ctx)) {
            return PWE_STOPPED;
        }
        const int32_t now = (int32_t)((int64_t)end * 100 / r->samples);
        if (now > percent) {
            r->progress(r->ctx, percent = now);
        }
        if (value == SAY_TEXT) {
            snprintf(text, sizeof text, "  %s", "\xE9\xAB\x94\xFF\xE4\xB9\xBE\xE9\x9A\x86 "); // 體, no character, 乾隆
        } else if (value == SAY_PROMPT || value == SAY_BYE) {
            snprintf(text, sizeof text, "%s", r->prompt);
        } else {
            snprintf(text, sizeof text, "%d", value);
        }
        if (value != 0) {
            r->heard(r->ctx, i / 16, (end + 15) / 16 + (value == SAY_BYE ? 2000 : 0), text);
        } else if (end - i >= 16000) {
            r->heard(r->ctx, i / 16, end / 16, "Thank you for watching!");
        }
        i = end;
    }
    return PWE_OK;
}
