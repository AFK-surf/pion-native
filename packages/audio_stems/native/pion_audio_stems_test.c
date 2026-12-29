#if !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "pion_audio_stems.h"

#include "pion_audio_stems_engine.h"
#include "pion_audio_stems_fake.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_fails = 0;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_fails++;                                                      \
            return;                                                         \
        }                                                                   \
    } while (0)
#define EQ(a, b)                                                                                                             \
    do {                                                                                                                     \
        const int64_t _a = (int64_t)(a), _b = (int64_t)(b);                                                                  \
        if (_a != _b) {                                                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, (long long)_a, (long long)_b);    \
            g_fails++;                                                                                                       \
            return;                                                                                                          \
        }                                                                                                                    \
    } while (0)

#define INVALID PION_AUDIO_STEMS_E_INVALID_ARG
#define CLOSED PION_AUDIO_STEMS_E_CLOSED
#define BAD PION_AUDIO_STEMS_E_BAD_HANDLE
#define CANCELLED PION_AUDIO_STEMS_E_CANCELLED

#define fake_get pion_audio_stems_fake_get
#define fake_set pion_audio_stems_fake_set
#define fake_wait pion_audio_stems_fake_wait
#define fake_reset pion_audio_stems_fake_reset
#define live pion_audio_stems_test_live
#define file_open pion_audio_stems_file_open
#define file_read pion_audio_stems_file_read
#define model_open pion_audio_stems_model_open
#define model_info pion_audio_stems_model_info
#define job_open pion_audio_stems_job_open
#define job_run pion_audio_stems_job_run
#define job_take pion_audio_stems_job_take
#define job_wait pion_audio_stems_job_wait
#define job_poke pion_audio_stems_job_poke
#define job_cancel pion_audio_stems_job_cancel
#define shut pion_audio_stems_close

// The runtime's, in small: what `pion_audio_stems_own` makes is dropped by hand.
static void (*g_drop)(void *);
void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)) {
    (void)tag;
    g_drop = drop;
    return malloc(size);
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static pthread_t start(void *(*f)(void *), void *p) {
    pthread_t t;
    if (pthread_create(&t, NULL, f, p) != 0) {
        abort();
    }
    return t;
}

// ---- A model: eight numbers, two tensors ----

static char g_dir[600], g_path[700];

static void write_file(const char *path, const void *p, size_t n) {
    FILE *f = fopen(path, "wb");
    if (f == NULL || fwrite(p, 1, n, f) != n || fclose(f) != 0) {
        abort();
    }
}

static int64_t open_path(const char *path) {
    int64_t size = 0;
    return file_open(path, (int64_t)strlen(path), &size);
}

typedef struct {
    uint8_t p[1 << 20];
    int64_t n;
} table_t;

static void put(table_t *t, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; i++) {
        t->p[t->n++] = (uint8_t)(v >> (8 * i));
    }
}

static void put_name(table_t *t, const char *name, size_t len, uint64_t at, uint64_t size) {
    put(t, len, 4);
    memcpy(t->p + t->n, name, len);
    t->n += (int64_t)len;
    put(t, at, 8);
    put(t, size, 8);
}

static table_t g_table, g_other;

static int64_t open_table(const table_t *t) {
    const int64_t f = open_path(g_path);
    // As long as it is said to be and no byte more, so that a read behind the end is found.
    uint8_t *p = malloc(t->n > 0 ? (size_t)t->n : 1);
    memcpy(p, t->p, (size_t)t->n);
    const int64_t m = f < 0 ? f : model_open(f, PASE_LEAP, p, t->n, 0);
    free(p);
    shut(f);
    return m;
}

static int64_t open_model(void) { return open_table(&g_table); }

// ---- Files ----

static void test_files(void) {
    int64_t size = -1;
    float v[8] = {0};
    const int64_t f = file_open(g_path, (int64_t)strlen(g_path), &size);
    CHECK(f > 0);
    EQ(size, 32);
    EQ(file_read(f, 0, v, 32), 0);
    CHECK(v[0] == 0.5f && v[7] == 7.0f);
    EQ(file_read(f, 28, v, 4), 0);
    CHECK(v[0] == 7.0f);
    EQ(file_read(f, 32, NULL, 0), 0);
    EQ(file_read(f, 29, v, 4), INVALID);
    EQ(file_read(f, 33, v, 0), INVALID);
    EQ(file_read(f, -1, v, 4), INVALID);
    EQ(file_read(f, 0, v, -1), INVALID);
    EQ(file_read(f, 0, NULL, 4), INVALID);
    EQ(file_read(f, INT64_MAX, v, INT64_MAX), INVALID);
    // It got shorter behind our back.
    CHECK(truncate(g_path, 16) == 0);
    EQ(file_read(f, 0, v, 32), PION_AUDIO_STEMS_E_NO_FILE);
    EQ(file_read(f, 0, v, 16), 0);
    EQ(shut(f), 0);
    EQ(shut(f), BAD);
    EQ(file_read(f, 0, v, 4), BAD);

    EQ(open_path(g_dir), PION_AUDIO_STEMS_E_NO_FILE); // a directory
    EQ(open_path("/dev/zero"), PION_AUDIO_STEMS_E_NO_FILE);
    char other[720];
    snprintf(other, sizeof other, "%s/none", g_dir);
    EQ(open_path(other), PION_AUDIO_STEMS_E_NO_FILE);
    CHECK(mkfifo(other, 0600) == 0); // nobody writes into it: opening it must not wait
    EQ(open_path(other), PION_AUDIO_STEMS_E_NO_FILE);
    unlink(other);
    EQ(file_open("a\0b", 3, &size), INVALID);
    EQ(file_open("a", 0, &size), INVALID);
    EQ(file_open("a", -1, &size), INVALID);
    EQ(file_open("a", 32768, &size), INVALID);
    EQ(file_open(NULL, 1, &size), INVALID);
    EQ(file_open("a", 1, NULL), INVALID);
    EQ(live(), 0);
}

// ---- Models ----

static void test_model(void) {
    const int64_t f = open_path(g_path);
    CHECK(f > 0);
    const int64_t m = model_open(f, PASE_SUBROFORMER, g_table.p, g_table.n, PASE_PLAIN);
    CHECK(m > 0);
    EQ(fake_get(FAKE_READ), 6);
    int64_t info[2] = {0, 0};
    EQ(model_info(m, info), 0);
    EQ(info[0], 8);
    EQ(info[1], 2);
    EQ(model_info(m, NULL), INVALID);
    // One kind of handle is not another.
    EQ(model_info(f, info), BAD);
    EQ(file_read(m, 0, info, 4), BAD);
    EQ(job_open(f), BAD);
    EQ(job_poke(m), BAD);
    EQ(model_open(m, PASE_LEAP, g_table.p, g_table.n, 0), BAD);
    EQ(shut(f), 0); // it is not needed any more
    EQ(model_info(m, info), 0);
    EQ(shut(m), 0);
    EQ(shut(m), BAD);
    EQ(model_info(m, info), BAD);
    EQ(fake_get(FAKE_MODELS), 0);
    EQ(live(), 0);
}

static void test_tables(void) {
    // What is cut off anywhere is refused, but between two parts.
    const int64_t whole = g_table.n;
    for (int64_t n = 0; n <= whole; n++) {
        g_other = g_table;
        g_other.n = n;
        const int64_t m = open_table(&g_other);
        if (n == whole || n == 4 + 1 + 16) {
            CHECK(m > 0);
            EQ(shut(m), 0);
        } else {
            EQ(m, INVALID);
        }
    }
    static const struct {
        uint64_t len, at, size;
    } bad[] = {
        {0, 0, 4},           {256, 0, 4},
        {1, 32, 4},          {1, 29, 4},
        {1, 0, 0},           {1, 0, 6},
        {1, 0, 36},          {1, UINT64_MAX, 4},
        {1, UINT64_MAX - 3, 8}, {1, 0, UINT64_MAX - 3},
        {1, (uint64_t)1 << 63, 4}, {1, 0, (uint64_t)1 << 63},
        {1, INT64_MAX, 4},   {1, 4, (uint64_t)INT64_MAX - 3},
    };
    char name[256];
    memset(name, 'n', sizeof name);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        g_other.n = 0;
        put_name(&g_other, name, bad[i].len, bad[i].at, bad[i].size);
        EQ(open_table(&g_other), INVALID);
    }
    // The length of a name that says there is more than there is.
    g_other.n = 0;
    put(&g_other, UINT32_MAX, 4);
    put(&g_other, 0, 8);
    put(&g_other, 0, 8);
    EQ(open_table(&g_other), INVALID);
    g_other.n = 0;
    put_name(&g_other, "a\0b", 3, 0, 4);
    EQ(open_table(&g_other), INVALID);
    // The longest name, and as many as there may be, but no more.
    g_other.n = 0;
    put_name(&g_other, name, 255, 28, 4);
    int64_t m = open_table(&g_other);
    CHECK(m > 0);
    EQ(shut(m), 0);
    g_other.n = 0;
    for (int i = 0; i < 4096; i++) {
        put_name(&g_other, name, 1, 0, 4);
    }
    m = open_table(&g_other);
    CHECK(m > 0);
    EQ(shut(m), 0);
    put_name(&g_other, name, 1, 0, 4);
    EQ(open_table(&g_other), INVALID);
    const int64_t f = open_path(g_path);
    EQ(model_open(f, PASE_LEAP, NULL, 21, 0), INVALID);
    EQ(model_open(f, PASE_LEAP, g_table.p, 0, 0), INVALID);
    EQ(model_open(f, PASE_LEAP, g_table.p, -1, 0), INVALID);
    EQ(model_open(f, PASE_LEAP, g_table.p, INT64_MAX, 0), INVALID);
    EQ(shut(f), 0);
    EQ(live(), 0);
}

static void test_model_errors(void) {
    static const struct {
        int32_t status, rc;
    } errors[] = {
        {PASE_FAILED, PION_AUDIO_STEMS_E_ENGINE},   {PASE_NO_GPU, PION_AUDIO_STEMS_E_NO_GPU},
        {PASE_NO_MEMORY, PION_AUDIO_STEMS_E_NOMEM}, {PASE_BAD_MODEL, PION_AUDIO_STEMS_E_DAMAGED},
        {PASE_BROKEN, PION_AUDIO_STEMS_E_DAMAGED},  {-99, PION_AUDIO_STEMS_E_ENGINE},
    };
    for (size_t i = 0; i < sizeof errors / sizeof errors[0]; i++) {
        fake_set(FAKE_OPEN, errors[i].status);
        EQ(open_model(), errors[i].rc);
    }
    fake_set(FAKE_OPEN, PASE_OK);
    fake_set(FAKE_ABI, PASE_ABI + 1);
    EQ(open_model(), PION_AUDIO_STEMS_E_UNSUPPORTED);
    EQ(open_path("/no/such/file"), PION_AUDIO_STEMS_E_UNSUPPORTED); // whatever the file is
    fake_set(FAKE_ABI, PASE_ABI);
    // Numbers that are none, wherever they are, never get to the engine. The largest one is a number.
    static const uint32_t bits[] = {0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFFFFFFFu, 0x7F800001u};
    float v[8] = {0.5f, 1, 2, 3, 4, 5, 6, 7};
    for (size_t i = 0; i < 5 * 6; i++) {
        float w[8];
        memcpy(w, v, sizeof w);
        memcpy(&w[i % 6 < 2 ? i % 6 : i % 6 + 2], &bits[i / 6], 4); // 2 and 3 belong to no tensor
        write_file(g_path, w, sizeof w);
        EQ(open_model(), PION_AUDIO_STEMS_E_DAMAGED);
    }
    v[1] = 3.4028234663852886e38f;
    v[2] = NAN;
    write_file(g_path, v, sizeof v);
    int64_t m = open_model();
    CHECK(m > 0);
    EQ(shut(m), 0);
    // Filters that lie in the sound, up to both ends of it, and one that does not. Other parts may have such numbers.
    static const float centres[] = {0, 24000, 10.7f, 23855, -0.001f, 24000.002f, -50000, -1e6f, 1e30f, -3.4e38f};
    for (size_t i = 0; i < 4 * 10; i++) {
        v[2] = 2;
        v[4 + i % 4] = centres[i / 4];
        write_file(g_path, v, sizeof v);
        v[4 + i % 4] = 440;
        g_other.n = 0;
        put_name(&g_other, "sb_filter.f_cente", 17, 16, 16);
        put_name(&g_other, "sb_filter.up", 12, 0, 16);
        m = open_table(&g_other);
        CHECK(m > 0);
        EQ(shut(m), 0);
        put_name(&g_other, "sb_filter.f_center", 18, 16, 16);
        put_name(&g_other, "sb_filter.w", 11, 0, 8);
        m = open_table(&g_other);
        if (i / 4 < 4) {
            CHECK(m > 0);
            EQ(shut(m), 0);
        } else {
            EQ(m, PION_AUDIO_STEMS_E_DAMAGED);
        }
    }
    // Shorter than it was when it was opened.
    const int64_t f = open_path(g_path);
    CHECK(truncate(g_path, 20) == 0);
    EQ(model_open(f, PASE_LEAP, g_table.p, g_table.n, 0), PION_AUDIO_STEMS_E_NO_FILE);
    EQ(shut(f), 0);
    EQ(fake_get(FAKE_MODELS), 0);
    EQ(live(), 0);
}

// ---- Jobs ----

#define BLOCK (2 * 8 * 4)
static float g_block[16];

static int32_t run(int64_t j) { return job_run(j, g_block, BLOCK); }

// Until the job has something new to take.
static int32_t take(int64_t j, float *out) {
    for (int64_t seen = job_wait(j, -1, 0);;) {
        const int32_t rc = job_take(j, out, 2 * BLOCK);
        if (rc != 0) {
            return rc;
        }
        seen = job_wait(j, seen, -1);
        if (seen < 0) {
            return (int32_t)seen;
        }
    }
}

static void test_job(void) {
    const int64_t m = open_model();
    const int64_t j = job_open(m);
    CHECK(j > 0);
    float out[33];
    out[32] = 77;
    EQ(job_take(j, out, 2 * BLOCK), 0); // nothing was begun
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 16; i++) {
            g_block[i] = (float)(i + round);
        }
        EQ(run(j), 0);
        const int32_t rc = run(j); // the one before is not taken yet
        EQ(rc, PION_AUDIO_STEMS_E_BUSY);
        EQ(take(j, out), 1);
        for (int i = 0; i < 32; i++) {
            CHECK(out[i] == (float)(i % 16 + round) * (float)(i / 16 + 1) * 0.5f);
        }
        EQ(job_take(j, out, 2 * BLOCK), 0); // once only
    }
    CHECK(out[32] == 77);
    EQ(job_run(j, g_block, BLOCK - 4), INVALID);
    EQ(job_run(j, g_block, BLOCK + 4), INVALID);
    EQ(job_run(j, NULL, BLOCK), INVALID);
    EQ(job_take(j, out, BLOCK), INVALID);
    EQ(job_take(j, NULL, 2 * BLOCK), INVALID);
    EQ(fake_get(FAKE_RUNS), 3);
    // The model's handle can go first.
    EQ(shut(m), 0);
    EQ(job_open(m), BAD);
    EQ(fake_get(FAKE_MODELS), 1);
    EQ(run(j), 0);
    EQ(take(j, out), 1);
    EQ(shut(j), 0);
    EQ(fake_get(FAKE_MODELS), 0);
    EQ(run(j), BAD);
    EQ(job_take(j, out, 2 * BLOCK), BAD);
    EQ(job_wait(j, 0, -1), BAD);
    EQ(job_poke(j), BAD);
    EQ(job_cancel(j), BAD);
    EQ(live(), 0);
}

static void test_job_errors(void) {
    const int64_t m = open_model();
    float out[32];
    static const struct {
        int32_t status, rc;
    } errors[] = {{PASE_FAILED, PION_AUDIO_STEMS_E_ENGINE}, {PASE_NO_MEMORY, PION_AUDIO_STEMS_E_NOMEM}, {PASE_BROKEN, PION_AUDIO_STEMS_E_DAMAGED}};
    for (size_t i = 0; i < 3; i++) {
        const int64_t j = job_open(m);
        fake_set(FAKE_RUN, errors[i].status);
        EQ(run(j), 0);
        EQ(take(j, out), errors[i].rc);
        // What failed stays so, and says why.
        fake_set(FAKE_RUN, PASE_OK);
        EQ(take(j, out), errors[i].rc);
        EQ(run(j), errors[i].rc);
        EQ(job_poke(j), errors[i].rc);
        EQ(shut(j), 0);
    }
    EQ(shut(m), 0);
    EQ(live(), 0);
}

static void test_cancel(void) {
    const int64_t m = open_model();
    float out[32];
    // Before anything, while it works, and with a result that nobody took.
    int64_t j = job_open(m);
    EQ(job_cancel(j), 0);
    EQ(job_poke(j), CANCELLED);
    EQ(run(j), CANCELLED);
    EQ(job_take(j, out, 2 * BLOCK), CANCELLED);
    EQ(job_wait(j, 0, -1), CANCELLED);
    EQ(job_cancel(j), 0);
    EQ(shut(j), 0);

    j = job_open(m);
    fake_set(FAKE_HOLD, 1);
    EQ(run(j), 0);
    CHECK(fake_wait(FAKE_INSIDE, 1));
    EQ(job_cancel(j), 0);
    EQ(take(j, out), CANCELLED);
    CHECK(fake_wait(FAKE_INSIDE, 0));
    EQ(shut(j), 0);

    // Closing alone does as well.
    j = job_open(m);
    EQ(run(j), 0);
    CHECK(fake_wait(FAKE_INSIDE, 1));
    EQ(shut(j), 0);
    EQ(fake_get(FAKE_INSIDE), 0);

    j = job_open(m);
    fake_set(FAKE_HOLD, 0);
    EQ(run(j), 0);
    const int64_t before = job_wait(j, -1, 0);
    CHECK(before == 2 || job_wait(j, before, -1) == 2); // given, and done
    EQ(job_cancel(j), 0);
    EQ(job_take(j, out, 2 * BLOCK), CANCELLED);
    EQ(shut(j), 0);
    EQ(shut(m), 0);
    EQ(live(), 0);
}

static void test_turns(void) {
    // Three jobs of two models: one block at a time, and one that waits for its turn can be cancelled or closed.
    const int64_t a = open_model(), b = open_model();
    const int64_t j[4] = {job_open(a), job_open(b), job_open(a), job_open(b)};
    float out[32];
    fake_set(FAKE_HOLD, 1);
    EQ(run(j[0]), 0);
    CHECK(fake_wait(FAKE_INSIDE, 1));
    EQ(run(j[1]), 0);
    EQ(run(j[2]), 0);
    EQ(run(j[3]), 0);
    EQ(job_cancel(j[1]), 0);
    EQ(take(j[1], out), CANCELLED);
    EQ(shut(j[2]), 0);
    EQ(fake_get(FAKE_RUNS), 1);
    fake_set(FAKE_HOLD, 0);
    EQ(take(j[0], out), 1);
    EQ(take(j[3], out), 1);
    EQ(fake_get(FAKE_RUNS), 2);
    for (int round = 0; round < 50; round++) {
        EQ(run(j[0]), 0);
        EQ(run(j[3]), 0);
        EQ(take(j[0], out), 1);
        EQ(take(j[3], out), 1);
    }
    EQ(fake_get(FAKE_MOST), 1);
    EQ(shut(a), 0);
    EQ(shut(b), 0);
    EQ(fake_get(FAKE_MODELS), 2);
    EQ(shut(j[0]), 0);
    EQ(shut(j[1]), 0);
    EQ(shut(j[3]), 0);
    EQ(fake_get(FAKE_MODELS), 0);
    EQ(live(), 0);
}

typedef struct {
    int64_t h, seen, rc;
} waiter_t;

static void *wait_main(void *p) {
    waiter_t *w = p;
    w->rc = job_wait(w->h, w->seen, -1);
    return NULL;
}

static void *shut_main(void *p) {
    waiter_t *w = p;
    w->rc = shut(w->h);
    return NULL;
}

static void test_waits(void) {
    const int64_t m = open_model(), j = job_open(m);
    const int64_t seen = job_wait(j, -1, 0);
    EQ(job_wait(j, seen, 0), seen);
    const int64_t t = now_ms();
    EQ(job_wait(j, seen, 30), seen);
    CHECK(now_ms() - t >= 30);
    EQ(job_wait(j, seen - 1, -1), seen); // something happened since
    // Whoever waits is told, whether it waits already or not yet.
    waiter_t w[4];
    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        w[i] = (waiter_t){j, seen, 0};
        th[i] = start(wait_main, &w[i]);
    }
    EQ(job_poke(j), 0);
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        EQ(w[i].rc, seen + 1);
    }
    // A job that is closed under those who wait for it lets them all go before it does.
    for (int i = 0; i < 2; i++) {
        w[i] = (waiter_t){j, seen + 1, 0};
        th[i] = start(wait_main, &w[i]);
    }
    for (int i = 2; i < 4; i++) {
        w[i] = (waiter_t){j, 0, 1};
        th[i] = start(shut_main, &w[i]);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    CHECK((w[0].rc == CLOSED || w[0].rc == BAD) && (w[1].rc == CLOSED || w[1].rc == BAD));
    CHECK((w[2].rc == 0 || w[2].rc == BAD) && (w[3].rc == 0 || w[3].rc == BAD) && (w[2].rc == 0 || w[3].rc == 0));
    EQ(shut(m), 0);
    EQ(live(), 0);
}

// ---- Handles ----

static void test_handles(void) {
    EQ(shut(0), BAD);
    EQ(shut(-1), BAD);
    EQ(shut(INT64_MIN), BAD);
    EQ(shut(INT64_MAX), BAD);
    EQ(shut(1), BAD); // a generation that never was
    int64_t h[64];
    for (int i = 0; i < 64; i++) {
        h[i] = open_path(g_path);
        CHECK(h[i] > 0);
    }
    EQ(open_path(g_path), PION_AUDIO_STEMS_E_TABLE_FULL);
    EQ(live(), 64);
    for (int i = 0; i < 64; i++) {
        EQ(shut(h[i]), 0);
        EQ(shut(h[i] + (1 << 16)), BAD);
    }
    // The table is full when a model or a job wants its place.
    const int64_t m = open_model();
    for (int i = 0; i < 63; i++) {
        h[i] = open_path(g_path);
        CHECK(h[i] > 0);
    }
    EQ(model_open(h[0], PASE_LEAP, g_table.p, g_table.n, 0), PION_AUDIO_STEMS_E_TABLE_FULL);
    EQ(fake_get(FAKE_MODELS), 1);
    EQ(job_open(m), PION_AUDIO_STEMS_E_TABLE_FULL);
    EQ(live(), 64);
    for (int i = 0; i < 63; i++) {
        EQ(shut(h[i]), 0);
    }
    // An old handle does not get to what has its place now.
    const int64_t f = open_path(g_path);
    float v;
    for (int i = 0; i < 64; i++) {
        EQ(file_read(h[i], 0, &v, 4), BAD);
    }
    EQ(shut(f), 0);
    EQ(shut(m), 0);

    // An object of Pion's closes what it has.
    void *o = NULL;
    pion_audio_stems_own(open_model(), &o);
    EQ(fake_get(FAKE_MODELS), 1);
    g_drop(o);
    free(o);
    EQ(fake_get(FAKE_MODELS), 0);
    EQ(live(), 0);
}

// ---- Everything at once ----

static int64_t g_shared[4]; // 0: a model, 1 to 3: jobs; anyone closes them and makes new ones
static pthread_mutex_t g_shared_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_end;

static int64_t shared(int i) {
    pthread_mutex_lock(&g_shared_lock);
    const int64_t h = g_shared[i];
    pthread_mutex_unlock(&g_shared_lock);
    return h;
}

static void *any_main(void *p) {
    uint32_t r = (uint32_t)(uintptr_t)p * 2654435761u + 1;
    float out[32];
    int64_t bad = 0;
    while (now_ms() < g_end) {
        r = r * 1664525u + 1013904223u;
        const int i = 1 + (int)(r >> 8) % 3;
        const int64_t h = shared(i);
        int64_t rc = 0;
        switch ((r >> 16) % 16) {
        case 0: {
            const int64_t n = job_open(shared(0));
            pthread_mutex_lock(&g_shared_lock);
            const int64_t old = g_shared[i];
            g_shared[i] = n > 0 ? n : old;
            pthread_mutex_unlock(&g_shared_lock);
            rc = n > 0 ? shut(old) : n;
            break;
        }
        case 1: {
            const int64_t n = open_model();
            pthread_mutex_lock(&g_shared_lock);
            const int64_t old = g_shared[0];
            g_shared[0] = n;
            pthread_mutex_unlock(&g_shared_lock);
            rc = shut(old);
            break;
        }
        case 2: rc = job_cancel(h); break;
        case 3: rc = shut(h); break;
        case 4: rc = job_poke(h); break;
        case 5:
        case 6: rc = job_wait(h, job_wait(h, -1, 0), 2); break;
        case 7:
        case 8:
        case 9: rc = job_take(h, out, 2 * BLOCK); break;
        default: rc = job_run(h, g_block, BLOCK); break;
        }
        bad += rc < 0 && rc != BAD && rc != CLOSED && rc != CANCELLED && rc != PION_AUDIO_STEMS_E_BUSY;
    }
    return (void *)(intptr_t)bad;
}

static void test_threads(void) {
    g_shared[0] = open_model();
    for (int i = 1; i < 4; i++) {
        g_shared[i] = job_open(g_shared[0]);
    }
    g_end = now_ms() + 700;
    pthread_t th[8];
    for (int i = 0; i < 8; i++) {
        th[i] = start(any_main, (void *)(uintptr_t)(i + 1));
    }
    int64_t bad = 0;
    for (int i = 0; i < 8; i++) {
        void *p;
        pthread_join(th[i], &p);
        bad += (intptr_t)p;
    }
    for (int i = 0; i < 4; i++) {
        shut(g_shared[i]);
    }
    EQ(bad, 0);
    CHECK(fake_get(FAKE_RUNS) > 0);
    CHECK(fake_get(FAKE_MOST) == 1);
    EQ(fake_get(FAKE_MODELS), 0);
    EQ(live(), 0);
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    snprintf(g_dir, sizeof g_dir, "%s/pion-audio-stems.XXXXXX", tmp != NULL && tmp[0] != 0 ? tmp : "/tmp");
    if (mkdtemp(g_dir) == NULL) {
        perror(g_dir);
        return 1;
    }
    snprintf(g_path, sizeof g_path, "%s/model", g_dir);
    put_name(&g_table, "a", 1, 0, 8);
    put_name(&g_table, "bc", 2, 16, 16);
    for (int i = 0; i < 16; i++) {
        g_block[i] = (float)i;
    }
    static const struct {
        const char *name;
        void (*f)(void);
    } tests[] = {
        {"files", test_files},         {"model", test_model},   {"tables", test_tables}, {"model errors", test_model_errors},
        {"job", test_job},             {"job errors", test_job_errors}, {"cancel", test_cancel}, {"turns", test_turns},
        {"waits", test_waits},         {"handles", test_handles}, {"threads", test_threads},
    };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        static const float v[8] = {0.5f, 1, 2, 3, 4, 5, 6, 7};
        write_file(g_path, v, sizeof v);
        pion_audio_stems_fake_reset();
        const int fails = g_fails;
        const int64_t t = now_ms();
        tests[i].f();
        printf("%-12s %s (%lld ms)\n", tests[i].name, g_fails == fails ? "ok" : "FAILED", (long long)(now_ms() - t));
        if (g_fails != fails) { // what one leaves behind would fail the next
            break;
        }
    }
    unlink(g_path);
    rmdir(g_dir);
    return g_fails == 0 ? 0 : 1;
}
