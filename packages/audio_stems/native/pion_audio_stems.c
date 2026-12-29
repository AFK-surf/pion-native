#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "pion_audio_stems.h"

#include <string.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

// There is an engine for Macs with Apple's processors. On Linux a program can do without: every model is refused there, but
// tests bring an engine of their own. Elsewhere there is nothing but the names.
#if (defined(__APPLE__) && defined(__aarch64__) && TARGET_OS_OSX) || (defined(__linux__) && !defined(__ANDROID__))

#include "pion_audio_stems_engine.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#define HAS_ENGINE 1
#else
#pragma weak pase_abi
#pragma weak pase_model_open
#pragma weak pase_model_close
#pragma weak pase_model_frames
#pragma weak pase_model_stems
#pragma weak pase_model_run
#define HAS_ENGINE (pase_abi != NULL)
#endif

extern void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)); // of Pion's runtime

// ---------------------------------------------------------------------------------------------
// One lock and one condition for all
// ---------------------------------------------------------------------------------------------

// What is guarded here changes a few times a second. What takes long is done without the lock, by the one thread that a
// state or a pin has given the right to: reading files, copying samples, and the engine's work.
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void init(void) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
#if !defined(__APPLE__)
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&g_cond, &a);
    pthread_condattr_destroy(&a);
}

static void lock(void) {
    pthread_once(&g_once, init);
    pthread_mutex_lock(&g_lock);
}
static void unlock(void) { pthread_mutex_unlock(&g_lock); }
static void wake(void) { pthread_cond_broadcast(&g_cond); }

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// Until something is woken, or a time of now_ms (-1: without a limit).
static void wait_until(int64_t end) {
    if (end < 0) {
        pthread_cond_wait(&g_cond, &g_lock);
        return;
    }
#if defined(__APPLE__)
    const int64_t left = end - now_ms();
    if (left > 0) {
        const struct timespec t = {(time_t)(left / 1000), (long)(left % 1000) * 1000000};
        pthread_cond_timedwait_relative_np(&g_cond, &g_lock, &t);
    }
#else
    const struct timespec t = {(time_t)(end / 1000), (long)(end % 1000) * 1000000};
    pthread_cond_timedwait(&g_cond, &g_lock, &t);
#endif
}

// ---------------------------------------------------------------------------------------------
// Handles
// ---------------------------------------------------------------------------------------------

#define SLOTS 64
#define GEN_MAX ((1ull << 47) - 1)

enum { FREE, A_FILE, MODEL, JOB };

typedef struct {
    int fd;
    int64_t size;
} file_t;

typedef struct {
    int64_t users; // its handle, and each job
    pase_model *engine;
} model_t;

enum { IDLE, MINE, GIVEN, DONE }; // MINE: a call copies samples to or from the job

typedef struct {
    model_t *model;
    pthread_t thread;
    int64_t in_bytes, out_bytes;
    float *in, *out; // the thread's while GIVEN, else of the call that made it MINE
    int state, cancelled, leaves;
    int32_t rc; // of the block that is DONE
    int64_t news;
} job_t;

typedef struct {
    uint64_t gen;
    int kind, closing;
    int64_t pins;
    void *p;
} slot_t;

static slot_t g_slots[SLOTS];
static int64_t g_live;
static int g_is_working; // one block at a time in the whole process: there is one graphics processor

static void count_live(int64_t by) {
    lock();
    g_live += by;
    unlock();
}

static int64_t slot_new(int kind, void *p) {
    int64_t h = PION_AUDIO_STEMS_E_TABLE_FULL;
    lock();
    for (int i = 0; i < SLOTS && h < 0; i++) {
        slot_t *s = &g_slots[i];
        if (s->kind == FREE && s->gen < GEN_MAX) {
            *s = (slot_t){.gen = s->gen + 1, .kind = kind, .p = p};
            h = (int64_t)(s->gen << 16 | (uint64_t)(i + 1));
        }
    }
    unlock();
    return h;
}

// Under the lock.
static int32_t slot_at(int64_t h, slot_t **out) {
    const uint64_t i = (uint64_t)h & 0xFFFF;
    if (h <= 0 || i == 0 || i > SLOTS || g_slots[i - 1].gen != (uint64_t)h >> 16 || g_slots[i - 1].kind == FREE) {
        return PION_AUDIO_STEMS_E_BAD_HANDLE;
    }
    *out = &g_slots[i - 1];
    return (*out)->closing ? PION_AUDIO_STEMS_E_CLOSED : 0;
}

// Nothing that is pinned goes away. Under the lock.
static int32_t pin_held(int64_t h, int kind, slot_t **out) {
    int32_t rc = slot_at(h, out);
    if (rc != PION_AUDIO_STEMS_E_BAD_HANDLE && (*out)->kind != kind) {
        rc = PION_AUDIO_STEMS_E_BAD_HANDLE;
    }
    if (rc == 0) {
        (*out)->pins++;
    }
    return rc;
}

static void unpin_held(slot_t *s) {
    if (--s->pins == 0 && s->closing) {
        wake();
    }
}

static int32_t pin(int64_t h, int kind, slot_t **out) {
    lock();
    const int32_t rc = pin_held(h, kind, out);
    unlock();
    return rc;
}

static void unpin(slot_t *s) {
    lock();
    unpin_held(s);
    unlock();
}

// ---------------------------------------------------------------------------------------------
// The model's file
// ---------------------------------------------------------------------------------------------

// A regular file and nothing else: a pipe would block, a device never ends.
int64_t pion_audio_stems_file_open(const char *path, int64_t len, int64_t *size) {
    if (!HAS_ENGINE || pase_abi() != PASE_ABI) {
        return PION_AUDIO_STEMS_E_UNSUPPORTED; // before anything is said about the file
    }
    if (path == NULL || size == NULL || len <= 0 || len >= 32768 || memchr(path, 0, (size_t)len) != NULL) {
        return PION_AUDIO_STEMS_E_INVALID_ARG;
    }
    file_t *f = malloc(sizeof *f);
    char *name = malloc((size_t)len + 1);
    if (f == NULL || name == NULL) {
        free(f);
        free(name);
        return PION_AUDIO_STEMS_E_NOMEM;
    }
    memcpy(name, path, (size_t)len);
    name[len] = 0;
    f->fd = open(name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    free(name);
    struct stat st;
    if (f->fd < 0 || fstat(f->fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (f->fd >= 0) {
            close(f->fd);
        }
        free(f);
        return PION_AUDIO_STEMS_E_NO_FILE;
    }
    f->size = *size = (int64_t)st.st_size;
    count_live(1);
    const int64_t h = slot_new(A_FILE, f);
    if (h < 0) {
        close(f->fd);
        free(f);
        count_live(-1);
    }
    return h;
}

static int32_t read_at(const file_t *f, int64_t at, void *to, int64_t n) {
    for (int64_t got = 0; got < n;) {
        const int64_t most = n - got < (1 << 30) ? n - got : 1 << 30; // macOS reads no more than 2 GB at once
        const ssize_t k = pread(f->fd, (char *)to + got, (size_t)most, (off_t)(at + got));
        if (k == 0 || (k < 0 && errno != EINTR)) {
            return PION_AUDIO_STEMS_E_NO_FILE; // shorter than it was, or it cannot be read
        }
        got += k > 0 ? k : 0;
    }
    return 0;
}

int32_t pion_audio_stems_file_read(int64_t file, int64_t at, void *to, int64_t n) {
    slot_t *s;
    int32_t rc = at >= 0 && n >= 0 && (to != NULL || n == 0) ? pin(file, A_FILE, &s) : PION_AUDIO_STEMS_E_INVALID_ARG;
    if (rc == 0) {
        const file_t *f = s->p;
        rc = at <= f->size && n <= f->size - at ? read_at(f, at, to, n) : PION_AUDIO_STEMS_E_INVALID_ARG;
        unpin(s);
    }
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Models
// ---------------------------------------------------------------------------------------------

typedef struct {
    const file_t *f;
    int64_t centres; // where those of SubRoformer's filters begin, or -1
    int32_t rc;
} reader_t;

// Half of its rate: no filter of SubRoformer can lie beyond.
static int is_in_sound(const void *p, size_t n) {
    int is_in = 1;
    for (size_t i = 0; i + 4 <= n; i += 4) {
        float hz;
        memcpy(&hz, (const char *)p + i, 4);
        is_in &= hz >= 0 && hz <= 24000;
    }
    return is_in;
}

// For the engine, which gets no number that is none. Where a filter lies is the one thing in a file that it makes an index of,
// to read and to write, so that is looked at here as well: these are the bytes that it gets, whoever writes to the file.
static int read_floats(void *ctx, int64_t at, void *to, size_t n) {
    reader_t *r = ctx;
    if (at < 0 || at > r->f->size || n > (uint64_t)(r->f->size - at)) {
        r->rc = PION_AUDIO_STEMS_E_DAMAGED;
        return 0;
    }
    r->rc = read_at(r->f, at, to, (int64_t)n);
    uint32_t has_other = 0;
    for (size_t i = 0; r->rc == 0 && i + 4 <= n; i += 4) {
        uint32_t v;
        memcpy(&v, (const char *)to + i, 4);
        has_other |= (v & 0x7F800000u) == 0x7F800000u; // infinite, or no number
    }
    if (r->rc == 0 && (has_other != 0 || (at == r->centres && !is_in_sound(to, n)))) {
        r->rc = PION_AUDIO_STEMS_E_DAMAGED;
    }
    return r->rc == 0;
}

static uint64_t get(const uint8_t *p, int bytes) {
    uint64_t v = 0;
    for (int i = bytes; i-- > 0;) {
        v = v << 8 | p[i];
    }
    return v;
}

#define MOST_TENSORS 4096

// The table as the engine wants it. `names` has as many bytes as the table, which is more than all names with their ends.
static int32_t read_table(const uint8_t *p, int64_t len, int64_t file_size, pase_tensor *out, char *names, int32_t *count) {
    int32_t n = 0;
    for (int64_t i = 0; i < len; n++) {
        const int64_t name = len - i >= 4 ? (int64_t)get(p + i, 4) : 0;
        if (n == MOST_TENSORS || name < 1 || name > 255 || len - i - 4 < name + 16 || memchr(p + i + 4, 0, (size_t)name) != NULL) {
            return PION_AUDIO_STEMS_E_INVALID_ARG;
        }
        const uint64_t at = get(p + i + 4 + name, 8), size = get(p + i + 12 + name, 8);
        if (size == 0 || size % 4 != 0 || at > (uint64_t)file_size || size > (uint64_t)file_size - at) {
            return PION_AUDIO_STEMS_E_INVALID_ARG;
        }
        memcpy(names, p + i + 4, (size_t)name);
        names[name] = 0;
        out[n] = (pase_tensor){names, (int64_t)at, (int64_t)size};
        names += name + 1;
        i += 4 + name + 16;
    }
    *count = n;
    return 0;
}

static int32_t error_of(int32_t engine) {
    switch (engine) {
    case PASE_OK: return 0;
    case PASE_STOPPED: return PION_AUDIO_STEMS_E_CANCELLED;
    case PASE_NO_GPU: return PION_AUDIO_STEMS_E_NO_GPU;
    case PASE_NO_MEMORY: return PION_AUDIO_STEMS_E_NOMEM;
    case PASE_BAD_MODEL:
    case PASE_BROKEN: return PION_AUDIO_STEMS_E_DAMAGED;
    default: return PION_AUDIO_STEMS_E_ENGINE;
    }
}

static void model_drop(model_t *m) {
    lock();
    const int is_last = --m->users == 0;
    unlock();
    if (is_last) {
        pase_model_close(m->engine);
        free(m);
        count_live(-1);
    }
}

static int32_t model_load(model_t *m, const file_t *f, int32_t kind, const void *table, int64_t len, int32_t flags) {
    pase_tensor *t = calloc(MOST_TENSORS, sizeof *t);
    char *names = malloc((size_t)len + 1);
    int32_t count = 0, status = PASE_FAILED;
    int32_t rc = t != NULL && names != NULL ? read_table(table, len, f->size, t, names, &count) : PION_AUDIO_STEMS_E_NOMEM;
    if (rc == 0) {
        reader_t r = {f, -1, 0};
        for (int32_t i = 0; i < count; i++) {
            r.centres = strcmp(t[i].name, "sb_filter.f_center") == 0 ? t[i].at : r.centres;
        }
        m->engine = pase_model_open(kind, t, count, read_floats, &r, flags, &status);
        rc = m->engine != NULL ? 0 : r.rc != 0 ? r.rc : status != PASE_OK ? error_of(status) : PION_AUDIO_STEMS_E_ENGINE;
    }
    free(t);
    free(names);
    return rc;
}

int64_t pion_audio_stems_model_open(int64_t file, int32_t kind, const void *table, int64_t len, int32_t flags) {
    if (table == NULL || len <= 0 || len > 1 << 24) {
        return PION_AUDIO_STEMS_E_INVALID_ARG;
    }
    slot_t *s;
    int32_t rc = pin(file, A_FILE, &s);
    if (rc != 0) {
        return rc;
    }
    model_t *m = calloc(1, sizeof *m);
    rc = m != NULL ? model_load(m, s->p, kind, table, len, flags) : PION_AUDIO_STEMS_E_NOMEM;
    unpin(s);
    if (rc != 0) {
        free(m);
        return rc;
    }
    m->users = 1;
    count_live(1);
    const int64_t h = slot_new(MODEL, m);
    if (h < 0) {
        model_drop(m);
    }
    return h;
}

int32_t pion_audio_stems_model_info(int64_t model, int64_t *out) {
    slot_t *s;
    const int32_t rc = out != NULL ? pin(model, MODEL, &s) : PION_AUDIO_STEMS_E_INVALID_ARG;
    if (rc == 0) {
        const model_t *m = s->p;
        out[0] = pase_model_frames(m->engine);
        out[1] = pase_model_stems(m->engine);
        unpin(s);
    }
    return rc;
}

// ---------------------------------------------------------------------------------------------
// Jobs
// ---------------------------------------------------------------------------------------------

static int stops(void *p) {
    const job_t *j = p;
    lock();
    const int is_over = j->cancelled;
    unlock();
    return is_over;
}

static void *job_main(void *p) {
    job_t *j = p;
    lock();
    while (!j->leaves) {
        if (j->state != GIVEN || (g_is_working && !j->cancelled)) {
            wait_until(-1);
            continue;
        }
        int32_t rc = PION_AUDIO_STEMS_E_CANCELLED;
        if (!j->cancelled) {
            g_is_working = 1;
            unlock();
            rc = error_of(pase_model_run(j->model->engine, j->in, j->out, stops, j));
            lock();
            g_is_working = 0;
        }
        j->state = DONE;
        j->rc = rc;
        j->news++;
        wake();
    }
    unlock();
    return NULL;
}

static int job_start(job_t *j) {
    pthread_attr_t a;
    if (pthread_attr_init(&a) != 0) {
        return 0;
    }
    pthread_attr_setstacksize(&a, 8u << 20); // macOS gives a thread 512 KB
#if defined(__APPLE__)
    pthread_attr_set_qos_class_np(&a, QOS_CLASS_USER_INITIATED, 0);
#endif
    const int ok = pthread_create(&j->thread, &a, job_main, j) == 0;
    pthread_attr_destroy(&a);
    return ok;
}

// Once its thread is over, or before there is one.
static void job_free(job_t *j) {
    free(j->in);
    free(j->out);
    model_drop(j->model);
    free(j);
    count_live(-1);
}

static void job_stop(job_t *j) {
    lock();
    j->cancelled = j->leaves = 1;
    wake();
    unlock();
    pthread_join(j->thread, NULL);
}

int64_t pion_audio_stems_job_open(int64_t model) {
    job_t *j = calloc(1, sizeof *j);
    if (j == NULL) {
        return PION_AUDIO_STEMS_E_NOMEM;
    }
    slot_t *s;
    lock();
    const int32_t rc = pin_held(model, MODEL, &s);
    if (rc == 0) {
        j->model = s->p;
        j->model->users++;
        g_live++;
        unpin_held(s);
    }
    unlock();
    if (rc != 0) {
        free(j);
        return rc;
    }
    const pase_model *m = j->model->engine;
    j->in_bytes = 2 * (int64_t)sizeof(float) * pase_model_frames(m);
    j->out_bytes = j->in_bytes * pase_model_stems(m);
    j->in = malloc((size_t)j->in_bytes);
    j->out = malloc((size_t)j->out_bytes);
    if (j->in == NULL || j->out == NULL || !job_start(j)) {
        job_free(j);
        return PION_AUDIO_STEMS_E_NOMEM;
    }
    const int64_t h = slot_new(JOB, j);
    if (h < 0) {
        job_stop(j);
        job_free(j);
    }
    return h;
}

// Under the lock: why nothing goes on any more, or 0.
static int32_t job_error(const job_t *j) {
    return j->cancelled ? PION_AUDIO_STEMS_E_CANCELLED : j->state == DONE ? j->rc : 0;
}

int32_t pion_audio_stems_job_run(int64_t job, const void *in, int64_t bytes) {
    slot_t *s;
    lock();
    int32_t rc = pin_held(job, JOB, &s);
    if (rc == 0) {
        job_t *j = s->p;
        rc = job_error(j);
        rc = rc != 0 ? rc : j->state != IDLE ? PION_AUDIO_STEMS_E_BUSY : in == NULL || bytes != j->in_bytes ? PION_AUDIO_STEMS_E_INVALID_ARG : 0;
        if (rc == 0) {
            j->state = MINE;
            unlock();
            memcpy(j->in, in, (size_t)bytes);
            lock();
            j->state = GIVEN;
            j->news++;
            wake();
        }
        unpin_held(s);
    }
    unlock();
    return rc;
}

int32_t pion_audio_stems_job_take(int64_t job, void *out, int64_t bytes) {
    slot_t *s;
    lock();
    int32_t rc = pin_held(job, JOB, &s);
    if (rc == 0) {
        job_t *j = s->p;
        rc = job_error(j);
        rc = rc != 0 ? rc : out == NULL || bytes != j->out_bytes ? PION_AUDIO_STEMS_E_INVALID_ARG : 0;
        if (rc == 0 && j->state == DONE) {
            j->state = MINE;
            unlock();
            memcpy(out, j->out, (size_t)bytes);
            lock();
            j->state = IDLE;
            j->news++;
            wake();
            rc = 1;
        }
        unpin_held(s);
    }
    unlock();
    return rc;
}

int64_t pion_audio_stems_job_wait(int64_t job, int64_t seen, int32_t timeout_ms) {
    const int64_t end = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;
    slot_t *s;
    lock();
    int64_t rc = pin_held(job, JOB, &s);
    if (rc == 0) {
        const job_t *j = s->p;
        while (!s->closing && !j->cancelled && j->news == seen && (end < 0 || now_ms() < end)) {
            wait_until(end);
        }
        rc = s->closing ? PION_AUDIO_STEMS_E_CLOSED : j->cancelled ? PION_AUDIO_STEMS_E_CANCELLED : j->news;
        unpin_held(s);
    }
    unlock();
    return rc;
}

static int32_t job_tell(int64_t job, int is_over) {
    slot_t *s;
    lock();
    int32_t rc = pin_held(job, JOB, &s);
    if (rc == 0) {
        job_t *j = s->p;
        j->cancelled |= is_over;
        rc = is_over ? 0 : job_error(j);
        j->news++;
        wake();
        unpin_held(s);
    }
    unlock();
    return rc;
}

int32_t pion_audio_stems_job_poke(int64_t job) { return job_tell(job, 0); }
int32_t pion_audio_stems_job_cancel(int64_t job) { return job_tell(job, 1); }

// ---------------------------------------------------------------------------------------------
// The end
// ---------------------------------------------------------------------------------------------

int32_t pion_audio_stems_close(int64_t h) {
    slot_t *s;
    lock();
    const int32_t rc = slot_at(h, &s);
    if (rc == PION_AUDIO_STEMS_E_CLOSED) { // somebody else is at it: come back when it is done
        while (s->kind != FREE && s->gen == (uint64_t)h >> 16) {
            wait_until(-1);
        }
    }
    if (rc != 0) {
        unlock();
        return rc == PION_AUDIO_STEMS_E_CLOSED ? 0 : rc;
    }
    s->closing = 1;
    wake(); // calls that wait for a job's news come back, the others are short
    while (s->pins > 0) {
        wait_until(-1);
    }
    const int kind = s->kind;
    void *p = s->p;
    unlock();
    if (kind == A_FILE) {
        close(((file_t *)p)->fd);
        free(p);
        count_live(-1);
    } else if (kind == MODEL) {
        model_drop(p);
    } else {
        job_stop(p);
        job_free(p);
    }
    lock();
    s->kind = FREE;
    s->p = NULL;
    wake();
    unlock();
    return 0;
}

// A `Handle` of Pion is an object with the number in it, made here, so that Pion calls `let_go` when the last one who had it
// is gone.
static void let_go(void *object) {
    int64_t h;
    memcpy(&h, object, sizeof h);
    pion_audio_stems_close(h);
}

void pion_audio_stems_own(int64_t h, void *out) {
    void *o = pion_alloc(sizeof h, 4, let_go); // 4: a struct
    memcpy(o, &h, sizeof h);
    memcpy(out, &o, sizeof o);
}

#if defined(PION_AUDIO_STEMS_TESTING)
int64_t pion_audio_stems_test_live(void) {
    lock();
    const int64_t n = g_live;
    unlock();
    return n;
}
#endif

#else

#define NONE PION_AUDIO_STEMS_E_UNSUPPORTED
int64_t pion_audio_stems_file_open(const char *path, int64_t len, int64_t *size) { return (void)path, (void)len, (void)size, NONE; }
int32_t pion_audio_stems_file_read(int64_t file, int64_t at, void *to, int64_t n) { return (void)file, (void)at, (void)to, (void)n, NONE; }
int64_t pion_audio_stems_model_open(int64_t file, int32_t kind, const void *table, int64_t len, int32_t flags) {
    return (void)file, (void)kind, (void)table, (void)len, (void)flags, NONE;
}
int32_t pion_audio_stems_model_info(int64_t model, int64_t *out) { return (void)model, (void)out, NONE; }
int64_t pion_audio_stems_job_open(int64_t model) { return (void)model, NONE; }
int32_t pion_audio_stems_job_run(int64_t job, const void *in, int64_t bytes) { return (void)job, (void)in, (void)bytes, NONE; }
int32_t pion_audio_stems_job_take(int64_t job, void *out, int64_t bytes) { return (void)job, (void)out, (void)bytes, NONE; }
int64_t pion_audio_stems_job_wait(int64_t job, int64_t seen, int32_t timeout_ms) { return (void)job, (void)seen, (void)timeout_ms, NONE; }
int32_t pion_audio_stems_job_poke(int64_t job) { return (void)job, NONE; }
int32_t pion_audio_stems_job_cancel(int64_t job) { return (void)job, NONE; }
int32_t pion_audio_stems_close(int64_t h) { return (void)h, NONE; }
void pion_audio_stems_own(int64_t h, void *out) { (void)h, (void)out; } // never called: there is no handle

#endif
