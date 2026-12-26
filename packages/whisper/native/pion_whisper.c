#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601 // Windows 7
#endif
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "pion_whisper.h"
#include "pion_whisper_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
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
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sched.h>
#endif
#endif

#include "pion_whisper_sha256.h"

#include "pion_whisper_model.h"

#include "pion_whisper_zh.h"

extern void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)); // of Pion's runtime

// ---------------------------------------------------------------------------------------------
// Locks, conditions, threads, clock
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
typedef SRWLOCK pw_lock_t;
typedef CONDITION_VARIABLE pw_cond_t;
#define PW_LOCK_INIT SRWLOCK_INIT
#define PW_COND_INIT CONDITION_VARIABLE_INIT
static void pw_lock(pw_lock_t *l) { AcquireSRWLockExclusive(l); }
static void pw_unlock(pw_lock_t *l) { ReleaseSRWLockExclusive(l); }
static int pw_lock_new(pw_lock_t *l) {
    InitializeSRWLock(l);
    return 1;
}
static int pw_cond_new(pw_cond_t *c) {
    InitializeConditionVariable(c);
    return 1;
}
static void pw_lock_free(pw_lock_t *l) { (void)l; }
static void pw_cond_free(pw_cond_t *c) { (void)c; }
static void pw_wake(pw_cond_t *c) { WakeAllConditionVariable(c); }
static int64_t pw_now_ms(void) { return (int64_t)GetTickCount64(); }
static void pw_wait(pw_cond_t *c, pw_lock_t *l, int64_t until_ms) {
    if (until_ms < 0) {
        SleepConditionVariableSRW(c, l, INFINITE, 0);
        return;
    }
    const int64_t left = until_ms - pw_now_ms();
    if (left > 0) {
        SleepConditionVariableSRW(c, l, (DWORD)(left < 1000000 ? left : 1000000), 0);
    }
}
#else
typedef pthread_mutex_t pw_lock_t;
typedef pthread_cond_t pw_cond_t;
#define PW_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PW_COND_INIT PTHREAD_COND_INITIALIZER
static void pw_lock(pw_lock_t *l) { pthread_mutex_lock(l); }
static void pw_unlock(pw_lock_t *l) { pthread_mutex_unlock(l); }
static int pw_lock_new(pw_lock_t *l) { return pthread_mutex_init(l, NULL) == 0; }
static int pw_cond_new(pw_cond_t *c) {
#if defined(__APPLE__)
    return pthread_cond_init(c, NULL) == 0;
#else
    pthread_condattr_t a;
    if (pthread_condattr_init(&a) != 0) {
        return 0;
    }
    const int ok = pthread_condattr_setclock(&a, CLOCK_MONOTONIC) == 0 && pthread_cond_init(c, &a) == 0;
    pthread_condattr_destroy(&a);
    return ok;
#endif
}
static void pw_lock_free(pw_lock_t *l) { pthread_mutex_destroy(l); }
static void pw_cond_free(pw_cond_t *c) { pthread_cond_destroy(c); }
static void pw_wake(pw_cond_t *c) { pthread_cond_broadcast(c); }
static int64_t pw_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
// Until a time of pw_now_ms, or until woken (-1).
static void pw_wait(pw_cond_t *c, pw_lock_t *l, int64_t until_ms) {
    if (until_ms < 0) {
        pthread_cond_wait(c, l);
        return;
    }
#if defined(__APPLE__)
    int64_t left = until_ms - pw_now_ms();
    if (left > 0) {
        struct timespec t = {(time_t)(left / 1000), (long)(left % 1000) * 1000000};
        pthread_cond_timedwait_relative_np(c, l, &t);
    }
#else
    struct timespec t = {(time_t)(until_ms / 1000), (long)(until_ms % 1000) * 1000000};
    pthread_cond_timedwait(c, l, &t);
#endif
}
#endif

static int64_t until(int32_t timeout_ms) { return timeout_ms < 0 ? -1 : pw_now_ms() + timeout_ms; }
static int is_over(int64_t until_ms) { return until_ms >= 0 && pw_now_ms() >= until_ms; }

// ---------------------------------------------------------------------------------------------
// Models and jobs
// ---------------------------------------------------------------------------------------------

#define SLOTS 64 // each job has a thread and 12 MB
#define GEN_MAX ((1ull << 47) - 1)

// The engine hears a stretch of the sound at a time and forgets the rest: an hour of it as numbers is 230 MB, and as
// what the engine makes of it 115 MB more. A sentence that is not over by the end of a stretch is heard again, from
// its start, in the next (`take_stretch`), so the seam never shows.
#define STRETCH (120 * PION_WHISPER_RATE)
#define WINDOW (30 * PION_WHISPER_RATE) // what the model hears at once
#define NEAR_END (2 * PION_WHISPER_RATE)

typedef struct {
    int64_t refs; // under g_table_lock: one of the handle, one of each job
    pwe_model *engine;
    const pw_known_t *known;
} model_t;

typedef struct sentence {
    struct sentence *next;
    int64_t start_us, end_us, len;
    char text[];
} sentence_t;

#if defined(_WIN32)
typedef HANDLE pw_thread_t;
#else
typedef pthread_t pw_thread_t;
#endif

typedef struct {
    model_t *model;
    pw_thread_t thread;
    int synced; // how many of lock, room, news and work there are
    int32_t threads, flags;
    char language[16];
    char *prompt;

    pw_lock_t lock; // guards what follows; a leaf
    pw_cond_t room; // for `send`
    pw_cond_t news; // for `next`
    pw_cond_t work; // for the thread
    int16_t *ring;  // STRETCH samples
    int64_t head, count;
    int64_t sent;    // samples taken, ever
    int64_t done_us;
    int ended, cancelled;
    int over;        // the thread will say no more
    int32_t rc;      // why, when not because all was heard
    sentence_t *first, **last;
    char found[16];

    // The thread's own.
    pwe_run run;
    float *pcm;      // STRETCH samples, from the sample `at` on
    int64_t at, n;
    sentence_t *held; // the last one heard in this stretch: is it whole?
    int64_t cut_us;   // where what was given so far ends
} job_t;

typedef struct {
    uint64_t gen;
    int kind; // 0: free
    int closing;
    int64_t pins;
    void *p;
} slot_t;

enum { FREE, MODEL, JOB };

static pw_lock_t g_table_lock = PW_LOCK_INIT;
static pw_cond_t g_table_cond = PW_COND_INIT;
static slot_t g_slots[SLOTS];
static int64_t g_live;

static int64_t slot_new(int kind, void *p) {
    int64_t h = PION_WHISPER_E_TABLE_FULL;
    pw_lock(&g_table_lock);
    for (int i = 0; i < SLOTS && h < 0; i++) {
        slot_t *s = &g_slots[i];
        if (s->kind == FREE && s->gen < GEN_MAX) {
            *s = (slot_t){.gen = s->gen + 1, .kind = kind, .p = p};
            h = (int64_t)(s->gen << 16 | (uint64_t)(i + 1));
        }
    }
    pw_unlock(&g_table_lock);
    return h;
}

// Under g_table_lock.
static int32_t slot_at(int64_t h, int kind, slot_t **out) {
    const uint64_t i = (uint64_t)h & 0xFFFF;
    if (h <= 0 || i == 0 || i > SLOTS || g_slots[i - 1].gen != (uint64_t)h >> 16 || g_slots[i - 1].kind != kind) {
        return PION_WHISPER_E_BAD_HANDLE;
    }
    *out = &g_slots[i - 1];
    return (*out)->closing ? PION_WHISPER_E_CLOSED : 0;
}

static int32_t pin(int64_t h, int kind, slot_t **out) {
    pw_lock(&g_table_lock);
    int32_t rc = slot_at(h, kind, out);
    if (rc == 0) {
        (*out)->pins++;
    }
    pw_unlock(&g_table_lock);
    return rc;
}

static void unpin(slot_t *s) {
    pw_lock(&g_table_lock);
    if (--s->pins == 0 && s->closing) {
        pw_wake(&g_table_cond);
    }
    pw_unlock(&g_table_lock);
}

// Marks the handle; whoever got a pointer has to go on to slot_free. A second closer waits for the first.
static int32_t slot_close(int64_t h, int kind, slot_t **out) {
    pw_lock(&g_table_lock);
    int32_t rc = slot_at(h, kind, out);
    if (rc == PION_WHISPER_E_CLOSED) {
        while ((*out)->gen == (uint64_t)h >> 16 && (*out)->kind != FREE) {
            pw_wait(&g_table_cond, &g_table_lock, -1);
        }
    } else if (rc == 0) {
        (*out)->closing = 1;
    }
    pw_unlock(&g_table_lock);
    return rc;
}

static void slot_free(slot_t *s) {
    pw_lock(&g_table_lock);
    while (s->pins > 0) {
        pw_wait(&g_table_cond, &g_table_lock, -1);
    }
    s->kind = FREE;
    s->p = NULL;
    pw_wake(&g_table_cond);
    pw_unlock(&g_table_lock);
}

static void count_live(int64_t by) {
    pw_lock(&g_table_lock);
    g_live += by;
    pw_unlock(&g_table_lock);
}

static void model_drop(model_t *m) {
    pw_lock(&g_table_lock);
    const int is_last = --m->refs == 0;
    pw_unlock(&g_table_lock);
    if (is_last) {
        pwe_model_close(m->engine);
        free(m);
        count_live(-1);
    }
}

// ---------------------------------------------------------------------------------------------
// The model's file
// ---------------------------------------------------------------------------------------------

static int32_t check_path(const char *path, int64_t len) {
    return path != NULL && len > 0 && len < 32768 && memchr(path, 0, (size_t)len) == NULL ? 0 : PION_WHISPER_E_INVALID_ARG;
}

// A regular file and nothing else: a pipe would block, a device never ends.
static FILE *open_file(const char *path, int64_t len, int64_t *size) {
    FILE *f = NULL;
#if defined(_WIN32)
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, (int)len, NULL, 0);
    wchar_t *w = n > 0 ? calloc((size_t)n + 1, sizeof *w) : NULL;
    if (w == NULL) {
        return NULL;
    }
    MultiByteToWideChar(CP_UTF8, 0, path, (int)len, w, n);
    // Not while somebody writes it: what was checked is what the engine reads.
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    free(w);
    LARGE_INTEGER bytes;
    if (h == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileSizeEx(h, &bytes)) {
        CloseHandle(h);
        return NULL;
    }
    *size = bytes.QuadPart;
    int fd = _open_osfhandle((intptr_t)h, _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(h);
        return NULL;
    }
    f = _fdopen(fd, "rb");
    if (f == NULL) {
        _close(fd);
    }
#else
    char *p = malloc((size_t)len + 1);
    if (p == NULL) {
        return NULL;
    }
    memcpy(p, path, (size_t)len);
    p[len] = 0;
    int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    free(p);
    struct stat st;
    if (fd < 0) {
        return NULL;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (f = fdopen(fd, "rb")) == NULL) {
        close(fd);
        return NULL;
    }
    *size = (int64_t)st.st_size;
#endif
    return f;
}

typedef struct {
    FILE *f;
    int64_t left;
    int ended, failed;
} source_t;

// The engine asks for one more record behind the last to find the end; anything else that is missing means that the
// file changed since it was checked.
static void source_read(void *p, void *to, size_t n) {
    source_t *s = p;
    const size_t have = s->left < (int64_t)n ? (size_t)s->left : n;
    const size_t got = have > 0 ? fread(to, 1, have, s->f) : 0;
    memset((uint8_t *)to + got, 0, n - got);
    s->left -= (int64_t)got;
    s->failed |= got != have || (have > 0 && have < n);
    s->ended |= have < n;
}

static int source_end(void *p) { return ((source_t *)p)->ended; }

static int32_t check_file(const char *path, int64_t len, int32_t flags, const pw_known_t **known) {
    int32_t rc = check_path(path, len);
    int64_t size = 0;
    if (rc != 0) {
        return rc;
    }
    FILE *f = open_file(path, len, &size);
    if (f == NULL) {
        return PION_WHISPER_E_NO_FILE;
    }
    rc = check_model(f, size, flags, known);
    fclose(f);
    return rc;
}

int32_t pion_whisper_model_check(const char *path, int64_t len, int32_t flags) {
    const pw_known_t *known;
    return check_file(path, len, flags, &known);
}

int32_t pion_whisper_model_is(const char *path, int64_t len, const char *name, int64_t name_len) {
    const pw_known_t *known;
    if (name == NULL || name_len <= 0) {
        return PION_WHISPER_E_INVALID_ARG;
    }
    const int32_t rc = check_file(path, len, 0, &known);
    if (rc != 0) {
        return rc;
    }
    const int same = (int64_t)strlen(known->name) == name_len && memcmp(known->name, name, (size_t)name_len) == 0;
    return same ? 0 : PION_WHISPER_E_UNKNOWN_MODEL;
}

int64_t pion_whisper_known(int32_t at, const char **name) {
    if (at < 0 || (size_t)at >= sizeof PW_KNOWN / sizeof *PW_KNOWN) {
        return 0;
    }
    if (name != NULL) {
        *name = PW_KNOWN[at].name;
    }
    return PW_KNOWN[at].size;
}

int64_t pion_whisper_model_open(const char *path, int64_t len, int32_t flags) {
    int32_t rc = check_path(path, len);
    if (rc != 0) {
        return rc;
    }
    if (pwe_abi() != PWE_ABI) {
        return PION_WHISPER_E_UNSUPPORTED;
    }
    model_t *m = calloc(1, sizeof *m);
    if (m == NULL) {
        return PION_WHISPER_E_NOMEM;
    }
    source_t s = {0};
    s.f = open_file(path, len, &s.left);
    if (s.f == NULL) {
        free(m);
        return PION_WHISPER_E_NO_FILE;
    }
    rc = check_model(s.f, s.left, flags, &m->known);
    if (rc == 0 && fseek(s.f, 0, SEEK_SET) != 0) {
        rc = PION_WHISPER_E_NO_FILE;
    }
    if (rc == 0) {
        m->engine = pwe_model_open(source_read, source_end, &s, (flags & PION_WHISPER_NO_GPU) == 0);
        rc = m->engine == NULL || s.failed ? PION_WHISPER_E_ENGINE : 0;
    }
    fclose(s.f);
    if (rc != 0) {
        pwe_model_close(m->engine);
        free(m);
        return rc;
    }
    m->refs = 1;
    count_live(1);
    const int64_t h = slot_new(MODEL, m);
    if (h < 0) {
        model_drop(m);
    }
    return h;
}

int32_t pion_whisper_model_info(int64_t h, int64_t *out, const char **name) {
    slot_t *s;
    int32_t rc = out != NULL && name != NULL ? pin(h, MODEL, &s) : PION_WHISPER_E_INVALID_ARG;
    if (rc == 0) {
        const model_t *m = s->p;
        out[0] = pwe_model_multilingual(m->engine);
        out[1] = pwe_model_on_gpu(m->engine);
        *name = m->known != NULL ? m->known->name : "";
        unpin(s);
    }
    return rc;
}

int32_t pion_whisper_model_close(int64_t h) {
    slot_t *s;
    int32_t rc = slot_close(h, MODEL, &s);
    if (rc == 0) {
        model_t *m = s->p;
        slot_free(s);
        model_drop(m); // jobs that still run keep it
    }
    return rc == PION_WHISPER_E_CLOSED ? 0 : rc;
}

// ---------------------------------------------------------------------------------------------
// A job's thread
// ---------------------------------------------------------------------------------------------

// Once its thread is over, or before there is one.
static void job_free(job_t *j) {
    while (j->first != NULL) {
        sentence_t *s = j->first;
        j->first = s->next;
        free(s);
    }
    free(j->held);
    free(j->ring);
    free(j->pcm);
    free(j->prompt);
    pw_cond_t *conds[3] = {&j->room, &j->news, &j->work};
    for (int i = 1; i < j->synced; i++) {
        pw_cond_free(conds[i - 1]);
    }
    if (j->synced > 0) {
        pw_lock_free(&j->lock);
    }
    if (j->model != NULL) {
        model_drop(j->model);
    }
    free(j);
    count_live(-1);
}

static int job_stops(void *p) {
    job_t *j = p;
    pw_lock(&j->lock);
    const int stops = j->cancelled;
    pw_unlock(&j->lock);
    return stops;
}

static void give(job_t *j, sentence_t *s) {
    if (s == NULL) {
        return;
    }
    j->cut_us = s->end_us;
    s->next = NULL;
    pw_lock(&j->lock);
    memcpy(j->found, j->run.found, sizeof j->found);
    *j->last = s;
    j->last = &s->next;
    pw_wake(&j->news);
    pw_unlock(&j->lock);
}

static int64_t us_of(int64_t samples) { return samples * 1000000 / PION_WHISPER_RATE; }

// In silence the model makes up sentences that it often saw at the end of films. Below -60 dB nobody speaks.
static int is_silent(const job_t *j, int64_t from, int64_t to) {
    for (int64_t i = from; i < to; i++) {
        if (j->pcm[i] > 0.001f || j->pcm[i] < -0.001f) {
            return 0;
        }
    }
    return 1;
}

// The last piece of the sound, shorter than a second, as if it went on: there it makes them up too. Nobody says more
// than 40 bytes of any script in a second.
static int is_too_fast(int64_t samples, size_t bytes) {
    return samples < PION_WHISPER_RATE && (int64_t)bytes * PION_WHISPER_RATE > 40 * samples;
}

static void job_heard(void *p, int64_t start_ms, int64_t end_ms, const char *text) {
    job_t *j = p;
    const int64_t per_ms = PION_WHISPER_RATE / 1000;
    int64_t from = start_ms < 0 ? 0 : start_ms * per_ms, to = end_ms * per_ms;
    const int goes_on = to > j->n;
    to = goes_on ? j->n : to; // the model hears the last piece as if it went on for 30 s
    if (from >= to || is_silent(j, from, to)) {
        return;
    }
    const int is_chinese = strcmp(j->run.found, "zh") == 0 || strcmp(j->run.found, "yue") == 0;
    char *clean = clean_text(text, is_chinese && (j->flags & PION_WHISPER_SIMPLIFIED) != 0);
    const size_t n = clean != NULL ? strlen(clean) : 0;
    if (goes_on && is_too_fast(to - from, n)) {
        free(clean);
        return;
    }
    sentence_t *s = n > 0 ? malloc(sizeof *s + n + 1) : NULL;
    if (s != NULL) {
        memcpy(s->text, clean, n + 1);
        s->len = (int64_t)n;
        s->start_us = us_of(j->at + from);
        s->end_us = us_of(j->at + to);
        sentence_t *before = j->held;
        j->held = NULL;
        give(j, before);
        s->start_us = s->start_us < j->cut_us ? j->cut_us : s->start_us;
        s->end_us = s->end_us < s->start_us ? s->start_us : s->end_us;
        j->held = s;
    } else if (clean == NULL || n > 0) {
        pw_lock(&j->lock);
        j->rc = PION_WHISPER_E_NOMEM;
        j->cancelled = 1;
        pw_unlock(&j->lock);
    }
    free(clean);
}

static void job_progress(void *p, int32_t percent) {
    job_t *j = p;
    pw_lock(&j->lock);
    const int64_t us = us_of(j->at + j->n * (percent < 0 ? 0 : percent > 100 ? 100 : percent) / 100);
    j->done_us = us > j->done_us ? us : j->done_us;
    pw_unlock(&j->lock);
}

// Fills the stretch up from what was sent. 1: ready; 0: nothing will come any more, or the job is cancelled.
static int fill_stretch(job_t *j, int *is_end) {
    pw_lock(&j->lock);
    while (!j->cancelled) {
        int64_t n = STRETCH - j->head;
        n = n < j->count ? n : j->count;
        n = n < STRETCH - j->n ? n : STRETCH - j->n;
        if (n > 0) {
            // Nobody else moves `head` or writes to these samples, so the others need not wait meanwhile.
            const int16_t *from = j->ring + j->head;
            float *to = j->pcm + j->n;
            pw_unlock(&j->lock);
            for (int64_t i = 0; i < n; i++) {
                to[i] = (float)from[i] / 32768.0f;
            }
            pw_lock(&j->lock);
            j->n += n;
            j->head = (j->head + n) % STRETCH;
            j->count -= n;
            pw_wake(&j->room);
        } else if (j->n == STRETCH || j->ended) {
            break;
        } else {
            pw_wait(&j->work, &j->lock, -1);
        }
    }
    *is_end = j->ended && j->count == 0;
    const int ready = !j->cancelled && j->n > 0;
    pw_unlock(&j->lock);
    return ready;
}

// After a stretch that is not the last: gives the last sentence if it is over, and keeps the sound from where the
// next stretch has to begin.
static void take_stretch(job_t *j) {
    int64_t from = STRETCH - WINDOW; // never hears more than the last window again
    sentence_t *s = j->held;
    j->held = NULL;
    if (s != NULL) {
        const int64_t start = s->start_us * PION_WHISPER_RATE / 1000000 - j->at, end = s->end_us * PION_WHISPER_RATE / 1000000 - j->at;
        if (end <= STRETCH - NEAR_END || start <= from) {
            from = end > from ? end : from;
            give(j, s);
        } else {
            from = start;
            free(s);
        }
    }
    memmove(j->pcm, j->pcm + from, (size_t)(j->n - from) * sizeof *j->pcm);
    j->n -= from;
    j->at += from;
}

static void job_main(job_t *j) {
    int32_t rc = 0;
    int is_end = 0;
    pwe_job *engine = pwe_job_open(j->model->engine);
    rc = engine == NULL ? PION_WHISPER_E_NOMEM : 0;
    while (rc == 0 && !is_end && fill_stretch(j, &is_end)) {
        j->run = (pwe_run){.pcm = j->pcm,
                     .samples = (int32_t)j->n,
                     .threads = j->threads,
                     .translate = (j->flags & PION_WHISPER_TRANSLATE) != 0,
                     .language = j->language,
                     .prompt = j->prompt,
                     .ctx = j,
                     .stop = job_stops,
                     .heard = job_heard,
                     .progress = job_progress};
        switch (pwe_job_run(engine, &j->run)) {
        case PWE_OK: break;
        case PWE_STOPPED: rc = PION_WHISPER_E_CANCELLED; break;
        case PWE_LANGUAGE: rc = PION_WHISPER_E_LANGUAGE; break;
        case PWE_BROKEN: rc = PION_WHISPER_E_DAMAGED; break;
        default: rc = PION_WHISPER_E_ENGINE; break;
        }
        if (rc == 0 && is_end) {
            sentence_t *s = j->held;
            j->held = NULL;
            give(j, s);
        } else if (rc == 0) {
            take_stretch(j);
        }
    }
    pwe_job_close(engine);
    pw_lock(&j->lock);
    j->rc = j->rc != 0 ? j->rc : rc != 0 ? rc : j->cancelled ? PION_WHISPER_E_CANCELLED : 0;
    j->done_us = j->rc == 0 ? us_of(j->sent) : j->done_us;
    j->over = 1;
    pw_wake(&j->news);
    pw_wake(&j->room);
    pw_unlock(&j->lock);
}

#if defined(_WIN32)
static DWORD WINAPI job_thread(void *p) {
    job_main(p);
    return 0;
}
static int start_thread(job_t *j) {
    HANDLE t = CreateThread(NULL, 8 << 20, job_thread, j, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (t == NULL) {
        return 0;
    }
    j->thread = t;
    return 1;
}
static void join_thread(job_t *j) {
    WaitForSingleObject(j->thread, INFINITE);
    CloseHandle(j->thread);
}
#else
static void *job_thread(void *p) {
    job_main(p);
    return NULL;
}
static int start_thread(job_t *j) {
    pthread_attr_t a;
    if (pthread_attr_init(&a) != 0) {
        return 0;
    }
    pthread_attr_setstacksize(&a, 8u << 20); // macOS gives a thread 512 KB
    const int ok = pthread_create(&j->thread, &a, job_thread, j) == 0;
    pthread_attr_destroy(&a);
    return ok;
}
static void join_thread(job_t *j) { pthread_join(j->thread, NULL); }
#endif

// ---------------------------------------------------------------------------------------------
// Jobs, as the program sees them
// ---------------------------------------------------------------------------------------------

// Half of them, since two that share a core are hardly faster than one, and at most 4: each further one gains less.
int32_t pion_whisper_default_threads(void) {
    int n = 0;
#if defined(_WIN32)
    SYSTEM_INFO i;
    GetSystemInfo(&i);
    n = (int)i.dwNumberOfProcessors;
#else
#if defined(__linux__)
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof set, &set) == 0) {
        n = CPU_COUNT(&set);
    }
#endif
    n = n > 0 ? n : (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
    return n >= 8 ? 4 : n >= 4 ? n / 2 : 1;
}

static int32_t check_text(const char *p, int64_t len, int64_t most) {
    return len >= 0 && len <= most && (len == 0 || (p != NULL && memchr(p, 0, (size_t)len) == NULL)) ? 0 : PION_WHISPER_E_INVALID_ARG;
}

// All but the thread. The model is one that somebody keeps.
static int32_t job_fill(job_t *j, model_t *m, const char *language, int64_t language_len, const char *prompt, int64_t prompt_len) {
    if (language_len > 0) {
        memcpy(j->language, language, (size_t)language_len);
    }
    const int is_multilingual = pwe_model_multilingual(m->engine) != 0;
    if ((language_len > 0 && (!pwe_language(j->language) || (!is_multilingual && strcmp(j->language, "en") != 0))) ||
        ((j->flags & PION_WHISPER_TRANSLATE) != 0 && !is_multilingual)) {
        return PION_WHISPER_E_LANGUAGE;
    }
    // The model goes on as the text before began: with simple characters, and with full stops.
    const char *begin = (j->flags & PION_WHISPER_SIMPLIFIED) != 0 && strcmp(j->language, "zh") == 0 ? "以下是普通话的句子。" : "";
    const size_t n = strlen(begin);
    j->ring = malloc(STRETCH * sizeof *j->ring);
    j->pcm = malloc(STRETCH * sizeof *j->pcm);
    j->prompt = calloc(1, n + (size_t)prompt_len + 1);
    if (j->ring == NULL || j->pcm == NULL || j->prompt == NULL) {
        return PION_WHISPER_E_NOMEM;
    }
    memcpy(j->prompt, begin, n);
    if (prompt_len > 0) {
        memcpy(j->prompt + n, prompt, (size_t)prompt_len);
    }
    j->last = &j->first;
    if (!pw_lock_new(&j->lock)) {
        return PION_WHISPER_E_NOMEM;
    }
    pw_cond_t *conds[3] = {&j->room, &j->news, &j->work};
    j->synced = 1;
    for (int i = 0; i < 3; i++, j->synced++) {
        if (!pw_cond_new(conds[i])) {
            return PION_WHISPER_E_NOMEM;
        }
    }
    pw_lock(&g_table_lock);
    m->refs++;
    pw_unlock(&g_table_lock);
    j->model = m;
    return 0;
}

static int32_t job_end_now(job_t *j) {
    pw_lock(&j->lock);
    j->cancelled = 1;
    pw_wake(&j->room);
    pw_wake(&j->news);
    pw_wake(&j->work);
    pw_unlock(&j->lock);
    return 0;
}

int64_t pion_whisper_job_open(int64_t model, const char *language, int64_t language_len, const char *prompt, int64_t prompt_len,
                              int32_t threads, int32_t flags) {
    if (check_text(language, language_len, 15) != 0 || check_text(prompt, prompt_len, 4096) != 0 || threads < 0 || threads > 256) {
        return PION_WHISPER_E_INVALID_ARG;
    }
    slot_t *s;
    int32_t rc = pin(model, MODEL, &s);
    if (rc != 0) {
        return rc;
    }
    job_t *j = calloc(1, sizeof *j);
    if (j == NULL) {
        unpin(s);
        return PION_WHISPER_E_NOMEM;
    }
    count_live(1);
    j->threads = threads > 0 ? threads : pion_whisper_default_threads();
    j->flags = flags;
    rc = job_fill(j, s->p, language, language_len, prompt, prompt_len);
    unpin(s);
    if (rc == 0 && !start_thread(j)) {
        rc = PION_WHISPER_E_NOMEM;
    }
    if (rc != 0) {
        job_free(j);
        return rc;
    }
    const int64_t h = slot_new(JOB, j);
    if (h < 0) {
        job_end_now(j);
        join_thread(j);
        job_free(j);
    }
    return h;
}

// Under the job's lock: why nothing goes on any more, or 0.
static int32_t job_error(const job_t *j) { return j->rc != 0 ? j->rc : j->cancelled ? PION_WHISPER_E_CANCELLED : 0; }

int64_t pion_whisper_job_send(int64_t h, const void *pcm, int64_t samples, int32_t timeout_ms) {
    slot_t *s;
    if (samples < 0 || (pcm == NULL && samples > 0)) {
        return PION_WHISPER_E_INVALID_ARG;
    }
    int32_t rc = pin(h, JOB, &s);
    if (rc != 0) {
        return rc;
    }
    job_t *j = s->p;
    const int64_t end = until(timeout_ms);
    int64_t taken = 0;
    pw_lock(&j->lock);
    for (;;) {
        rc = job_error(j) != 0 ? job_error(j) : j->ended ? PION_WHISPER_E_ENDED : 0;
        while (rc == 0 && taken < samples && j->count < STRETCH) {
            const int64_t at = (j->head + j->count) % STRETCH;
            int64_t n = at < j->head ? j->head - at : STRETCH - at;
            n = n < samples - taken ? n : samples - taken;
            memcpy(j->ring + at, (const char *)pcm + taken * 2, (size_t)n * 2);
            j->count += n;
            j->sent += n;
            taken += n;
        }
        pw_wake(&j->work);
        if (rc != 0 || taken == samples || is_over(end)) {
            break;
        }
        pw_wait(&j->room, &j->lock, end);
    }
    pw_unlock(&j->lock);
    unpin(s);
    return rc != 0 ? rc : taken;
}

int32_t pion_whisper_job_end(int64_t h) {
    slot_t *s;
    const int32_t rc = pin(h, JOB, &s);
    if (rc == 0) {
        job_t *j = s->p;
        pw_lock(&j->lock);
        j->ended = 1;
        pw_wake(&j->work);
        pw_wake(&j->room);
        pw_unlock(&j->lock);
        unpin(s);
    }
    return rc;
}

int32_t pion_whisper_job_next(int64_t h, int32_t timeout_ms, int64_t *out, char **text) {
    slot_t *s;
    int32_t rc = out != NULL && text != NULL ? pin(h, JOB, &s) : PION_WHISPER_E_INVALID_ARG;
    if (rc != 0) {
        return rc;
    }
    job_t *j = s->p;
    const int64_t end = until(timeout_ms);
    sentence_t *got = NULL;
    *text = NULL;
    pw_lock(&j->lock);
    for (;;) {
        if (j->cancelled) {
            rc = job_error(j);
        } else if (j->first != NULL) {
            got = j->first;
            j->first = got->next;
            j->last = j->first == NULL ? &j->first : j->last;
        } else if (j->over) {
            rc = j->rc != 0 ? j->rc : PION_WHISPER_END;
        }
        if (rc != 0 || got != NULL || is_over(end)) {
            break;
        }
        pw_wait(&j->news, &j->lock, end);
    }
    pw_unlock(&j->lock);
    unpin(s);
    if (got == NULL) {
        return rc;
    }
    out[0] = got->start_us;
    out[1] = got->end_us;
    out[2] = got->len;
    memmove(got, got->text, (size_t)got->len + 1);
    *text = (char *)got;
    return PION_WHISPER_SENTENCE;
}

int32_t pion_whisper_job_progress(int64_t h, int64_t *out, char *language) {
    slot_t *s;
    const int32_t rc = out != NULL && language != NULL ? pin(h, JOB, &s) : PION_WHISPER_E_INVALID_ARG;
    if (rc == 0) {
        job_t *j = s->p;
        pw_lock(&j->lock);
        out[0] = us_of(j->sent);
        out[1] = j->done_us;
        memcpy(language, j->found, sizeof j->found);
        pw_unlock(&j->lock);
        unpin(s);
    }
    return rc;
}

int32_t pion_whisper_job_cancel(int64_t h) {
    slot_t *s;
    const int32_t rc = pin(h, JOB, &s);
    if (rc == 0) {
        job_end_now(s->p);
        unpin(s);
    }
    return rc;
}

int32_t pion_whisper_job_close(int64_t h) {
    slot_t *s;
    const int32_t rc = slot_close(h, JOB, &s);
    if (rc == 0) {
        job_t *j = s->p;
        job_end_now(j); // ends the calls that wait, and the thread
        join_thread(j);
        slot_free(s);
        job_free(j);
    }
    return rc == PION_WHISPER_E_CLOSED ? 0 : rc;
}

void pion_whisper_free(void *p) { free(p); }

// A `Model` or `Job` of Pion is an object with the handle in it, made here, so that Pion calls `let_go` when the last one
// who had it is gone.
static void let_go(void *object) {
    int64_t h;
    memcpy(&h, object, sizeof h);
    if (pion_whisper_job_close(h) == PION_WHISPER_E_BAD_HANDLE) {
        pion_whisper_model_close(h);
    }
}

void pion_whisper_own(int64_t h, void *out) {
    void *o = pion_alloc(sizeof h, 4, let_go); // 4: a struct
    memcpy(o, &h, sizeof h);
    memcpy(out, &o, sizeof o);
}

#if defined(PION_WHISPER_TESTING)
int64_t pion_whisper_test_live(void) {
    pw_lock(&g_table_lock);
    const int64_t n = g_live;
    pw_unlock(&g_table_lock);
    return n;
}

void pion_whisper_test_sha256(const void *p, int64_t n, int32_t plain, char *hex65) {
    pw_sha_t s;
    pw_sha_start(&s, plain);
    pw_sha_add(&s, p, (size_t)n);
    pw_sha_hex(&s, hex65);
}

int32_t pion_whisper_test_sha256_upper(void) {
#if defined(PW_SHA_FAST) && defined(__AVX__)
#define USE_UPPER() __asm__ volatile("vcmptrueps %%ymm15, %%ymm15, %%ymm15" ::: "xmm15")
#define UPPER_IN_USE() ((int32_t)(_xgetbv(1) >> 2 & 1))
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (pw_sha_has_fast() && __get_cpuid_count(13, 1, &a, &b, &c, &d) && (a & 4) != 0) { // there is _xgetbv(1)
        uint32_t h[8] = {0};
        const uint8_t block[64] = {0};
        USE_UPPER();
        const int32_t used = UPPER_IN_USE();
        _mm256_zeroupper();
        if (used && !UPPER_IN_USE()) { // and it tells one from the other
            USE_UPPER();
            pw_sha_fast(h, block, 1);
            return UPPER_IN_USE();
        }
    }
#endif
    return -1;
}

int64_t pion_whisper_test_simplify(const char *in, char *out, int64_t cap) {
    char *clean = clean_text(in, 1);
    const int64_t n = clean != NULL ? (int64_t)strlen(clean) : -1;
    if (n >= 0 && n < cap) {
        memcpy(out, clean, (size_t)n + 1);
    }
    free(clean);
    return n;
}
#endif
