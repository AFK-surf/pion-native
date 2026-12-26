// The bridge with the real engine, a real model and a real voice; `pion_whisper_test.c` has everything else.
//
//   sh engine/fetch.sh linux-x86_64 libs && sh engine/fetch.sh test voice
//   cc -std=c11 native/pion_whisper.c native/pion_whisper_real_test.c -Llibs/lib -lwhisper_engine -lpthread -o real
//   ./real voice/ggml-tiny-q5_1.bin voice/jfk.wav

#if defined(__linux__)
#define _GNU_SOURCE 1 // RTLD_NEXT
#elif !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_whisper.h"
#include "pion_whisper_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// now: seconds. cpu: what the program used of the processors, in seconds. end_after: who still waits then waits for ever,
// so the program ends; 0 calls that off.
#if defined(_WIN32)
#include <windows.h>
static double now(void) {
    LARGE_INTEGER t, second;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&second);
    return (double)t.QuadPart / (double)second.QuadPart;
}
static double cpu(void) {
    FILETIME t[4];
    GetProcessTimes(GetCurrentProcess(), &t[0], &t[1], &t[2], &t[3]);
    return ((double)t[2].dwHighDateTime + t[3].dwHighDateTime) * 429.4967296 + ((double)t[2].dwLowDateTime + t[3].dwLowDateTime) * 1e-7;
}
static HANDLE g_done;
static DWORD WINAPI end_main(void *seconds) {
    if (WaitForSingleObject(g_done, 1000 * (DWORD)(size_t)seconds) == WAIT_TIMEOUT) {
        fprintf(stderr, "FAIL: not done in time\n");
        ExitProcess(1);
    }
    return 0;
}
static void end_after(unsigned seconds) {
    if (seconds == 0) {
        SetEvent(g_done);
        return;
    }
    g_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    CloseHandle(CreateThread(NULL, 0, end_main, (void *)(size_t)seconds, 0, NULL));
}
#else
#include <time.h>
#include <unistd.h>
static double now(void) {
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static double cpu(void) { return (double)clock() / CLOCKS_PER_SEC; }
static void end_after(unsigned seconds) { alarm(seconds); }
#endif

static int g_fails = 0;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_fails++;                                                      \
            return;                                                         \
        }                                                                   \
    } while (0)

void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)) {
    (void)tag, (void)drop;
    return malloc(size);
}

static const char *g_path;
static const char *g_bad = "pion-whisper-bad.bin";
static uint8_t *g_model;
static size_t g_size;
static int16_t *g_pcm; // the voice, 11 s
static int64_t g_samples;

static void *read_all(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (f == NULL || fseek(f, 0, SEEK_END) != 0) {
        perror(path);
        exit(1);
    }
    *size = (size_t)ftell(f);
    rewind(f);
    void *p = malloc(*size);
    if (p == NULL || fread(p, 1, *size, f) != *size) {
        exit(1);
    }
    fclose(f);
    return p;
}
static int64_t open_model(const char *path, int32_t flags) { return pion_whisper_model_open(path, (int64_t)strlen(path), flags); }

static int64_t begin(int64_t model, const char *language, int times, int32_t threads, int32_t flags) {
    const int64_t h = pion_whisper_job_open(model, language, (int64_t)strlen(language), "", 0, threads, flags);
    for (int i = 0; i < times && h > 0; i++) {
        pion_whisper_job_send(h, g_pcm, g_samples, -1);
    }
    pion_whisper_job_end(h);
    return h;
}

// Hears `times` times the voice; the text of all sentences, and how many there are. The result of the last `next`.
static int32_t hear(int64_t h, int times, char *all, size_t cap, int *count) {
    int64_t out[3], end = 0;
    char *text;
    int32_t rc;
    all[0] = 0;
    *count = 0;
    if (h < 0) {
        return (int32_t)h;
    }
    while ((rc = pion_whisper_job_next(h, -1, out, &text)) == PION_WHISPER_SENTENCE) {
        if (out[0] < end || out[1] < out[0] || out[1] > g_samples * times * 125 / 2) {
            fprintf(stderr, "FAIL: a sentence from %lld to %lld after one until %lld\n", (long long)out[0], (long long)out[1], (long long)end);
            g_fails++;
        }
        end = out[1];
        if (strlen(all) + strlen(text) + 2 < cap) {
            strcat(strcat(all, text), " ");
        }
        ++*count;
        pion_whisper_free(text);
    }
    pion_whisper_job_close(h);
    return rc;
}

static int count_of(const char *all, const char *what) {
    int n = 0;
    while ((all = strstr(all, what)) != NULL) {
        n++;
        all += strlen(what);
    }
    return n;
}

static void test_voice(int flags) {
    static char all[20000];
    int64_t out[2];
    const char *name;
    int n;
    double t = now();
    const int64_t m = open_model(g_path, flags);
    CHECK(m > 0);
    CHECK(pion_whisper_model_info(m, out, &name) == 0);
    printf("%s on the %s (%s code), opened in %.2f s\n", name, out[1] ? "graphics card" : "processor", pwe_cpu(), now() - t);
    CHECK(strcmp(name, "tiny-q5_1") == 0 && out[0] == 1);
    t = now();
    CHECK(hear(begin(m, "", 1, 0, 0), 1, all, sizeof all, &n) == PION_WHISPER_END);
    printf("11 s of sound in %.2f s: %s\n", now() - t, all);
    CHECK(count_of(all, "what your country can do for you") == 1 && count_of(all, "what you can do for your country") == 1);
    // Longer than what the engine hears at once: every time is there, each once.
    t = now();
    CHECK(hear(begin(m, "en", 13, 0, 0), 13, all, sizeof all, &n) == PION_WHISPER_END);
    printf("143 s of sound in %.2f s: %d sentences\n", now() - t, n);
    const int seen = count_of(all, "country can do for you");
    if (seen < 12 || seen > 13) {
        fprintf(stderr, "%d times: %s\n", seen, all);
    }
    CHECK(seen >= 12 && seen <= 13);
    CHECK(pion_whisper_model_close(m) == 0);
}

// `close` in the middle of the work.
static void test_close(void) {
    const int64_t m = open_model(g_path, 0);
    const int64_t h = pion_whisper_job_open(m, "en", 2, "", 0, 0, 0);
    CHECK(h > 0);
    for (int i = 0; i < 11; i++) {
        CHECK(pion_whisper_job_send(h, g_pcm, g_samples, 0) == g_samples || i == 10);
    }
    int64_t out[3];
    char *text = NULL;
    pion_whisper_job_next(h, 300, out, &text);
    pion_whisper_free(text);
    const double t = now();
    CHECK(pion_whisper_job_close(h) == 0);
    printf("closed at work in %.0f ms\n", (now() - t) * 1000);
    CHECK(now() - t < 5);
    CHECK(pion_whisper_model_close(m) == 0);
}

// Several at once: called off in the middle, then to the end, both with more threads than there are processors and another
// number of them for each, then sharing the processors. ggml alone lets the threads turn until the last one is there
// (`pion_whisper_wait.h`), and then this takes a hundred times as long.
static void test_crowd(void) {
    enum { JOBS = 4 };
    static const int32_t THREADS[3][JOBS] = {{16, 3, 32, 7}, {4, 9, 2, 16}, {0, 0, 0, 0}};
    static char alone[2000], all[2000];
    int64_t h[JOBS], out[3];
    char *text;
    int n;
    const int64_t m = open_model(g_path, PION_WHISPER_NO_GPU);
    end_after(100);
    double t = cpu();
    CHECK(hear(begin(m, "en", 1, 1, 0), 1, alone, sizeof alone, &n) == PION_WHISPER_END);
    const double one = cpu() - t;
    for (int i = 0; i < JOBS; i++) {
        h[i] = begin(m, "en", 1, THREADS[0][i], 0);
    }
    for (int i = 0; i < JOBS; i++) {
        text = NULL;
        CHECK(pion_whisper_job_next(h[i], 100, out, &text) >= 0);
        pion_whisper_free(text);
        CHECK(pion_whisper_job_close(h[i]) == 0);
    }
    for (int k = 1; k < 3; k++) {
        t = cpu();
        const double from = now();
        for (int i = 0; i < JOBS; i++) {
            h[i] = begin(m, "en", 1, THREADS[k][i], 0);
        }
        for (int i = 0; i < JOBS; i++) {
            CHECK(hear(h[i], 1, all, sizeof all, &n) == PION_WHISPER_END);
            CHECK(strcmp(all, alone) == 0);
        }
        const double each = (cpu() - t) / JOBS;
        printf("one with one thread took %.2f s of the processors, each of %d %s %.2f, all of them %.2f s\n", one, JOBS, k == 1 ? "with 2 to 16 threads" : "that share them", each, now() - from);
        CHECK(each < 3 * one);
    }
    CHECK(pion_whisper_model_close(m) == 0);
    end_after(0);
}

#if defined(__linux__)
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>

// The engine calls this one, which counts and lets the system do the work.
static atomic_int g_made;
int pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*run)(void *), void *arg) {
    int (*make)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
    *(void **)&make = dlsym(RTLD_NEXT, "pthread_create");
    atomic_fetch_add(&g_made, 1);
    return make(t, a, run, arg);
}

static void read_file(void *f, void *to, size_t n) {
    if (fread(to, 1, n, f) != n) {
        memset(to, 0, n);
    }
}
static int end_of_file(void *f) { return ungetc(fgetc(f), f) == EOF; }
static int goes_on(void *p) { return p != NULL; }
static void ignore_sentence(void *p, int64_t from, int64_t to, const char *text) { (void)p, (void)from, (void)to, (void)text; }
static void ignore_percent(void *p, int32_t percent) { (void)p, (void)percent; }

// How many threads the engine makes while it hears the voice.
static int made_for(pwe_model *m, int32_t threads, int32_t processors) {
    static float pcm[PION_WHISPER_RATE * 11];
    const int32_t n = g_samples < PION_WHISPER_RATE * 11 ? (int32_t)g_samples : PION_WHISPER_RATE * 11;
    for (int32_t i = 0; i < n; i++) {
        pcm[i] = (float)g_pcm[i] / 32768.0f;
    }
    pwe_run r = {.pcm = pcm, .samples = n, .threads = threads, .processors = processors, .language = "en", .prompt = "", .stop = goes_on, .heard = ignore_sentence, .progress = ignore_percent};
    pwe_job *j = pwe_job_open(m);
    g_made = 0;
    const int32_t rc = j != NULL ? pwe_job_run(j, &r) : PWE_FAILED;
    pwe_job_close(j);
    return rc == PWE_OK ? g_made : -1;
}

// `engine/share.patch` is in this engine: each piece of the work gets its share of the processors and gives it back when it
// is over, or there would be less for the next one. The work consists of the same pieces with any number of threads, since
// every number in it is the same. What `made_for(m, 4, 1)` counts are threads for other things. How the processors are
// shared is in `pion_whisper_test.c`.
static void test_share(void) {
    FILE *f = fopen(g_path, "rb");
    pwe_model *m = pwe_model_open(read_file, end_of_file, f, 0);
    CHECK(m != NULL);
    fclose(f);
    const int one = made_for(m, 4, 1), two = made_for(m, 4, 2), again = made_for(m, 4, 2), four = made_for(m, 4, 4), named = made_for(m, 4, 0);
    printf("threads made for the voice, with 4 at most: %d on 1 processor, %d on 2, %d on 4, %d with a number of one's own\n", one, two, four, named);
    CHECK(one >= 0 && two - one > 20 && again == two);
    CHECK(four - one == 3 * (two - one) && named == four);
    pwe_model_close(m);
}
#endif

static void save(size_t n) {
    FILE *f = fopen(g_bad, "wb");
    if (f == NULL || fwrite(g_model, 1, n, f) != n || fclose(f) != 0) {
        exit(1);
    }
}
static void patch(size_t at, const void *p, size_t n) {
    FILE *f = fopen(g_bad, "r+b");
    if (f == NULL || fseek(f, (long)at, SEEK_SET) != 0 || fwrite(p, 1, n, f) != n || fclose(f) != 0) {
        exit(1);
    }
}

// Whatever comes out, the process has to live on.
static int32_t try_bad(void) {
    static char all[20000];
    int n;
    const int64_t m = open_model(g_bad, PION_WHISPER_OTHER | PION_WHISPER_NO_GPU);
    if (m < 0) {
        return (int32_t)m;
    }
    const int32_t rc = hear(begin(m, "", 1, 0, 0), 1, all, sizeof all, &n);
    pion_whisper_model_close(m);
    return rc;
}

// What ended the process with whisper.cpp 1.9.6 alone, or went by without a word.
static void test_damage(void) {
    static const int32_t HEAD[][2] = {{1, 103730}, {1, 0x7FFFFFFF}, {2, 0}, {2, 0x7FFFFFFF}, {3, 0}, {3, -1}, {5, 1}, {8, 1}, {9, 1}};
    save(g_size);
    for (size_t i = 0; i < sizeof HEAD / sizeof *HEAD; i++) {
        const size_t at = (size_t)HEAD[i][0] * 4;
        patch(at, &HEAD[i][1], 4);
        CHECK(open_model(g_bad, 0) < 0);
        CHECK(try_bad() < 0);
        patch(at, g_model + at, 4);
    }
    save(g_size - 1000);
    CHECK(try_bad() == PION_WHISPER_E_DAMAGED);
    save(g_size / 2);
    CHECK(try_bad() == PION_WHISPER_E_DAMAGED);
    CHECK(pion_whisper_model_is(g_path, (int64_t)strlen(g_path), "tiny-q5_1", 9) == 0);
    CHECK(pion_whisper_model_is(g_path, (int64_t)strlen(g_path), "tiny", 4) == PION_WHISPER_E_UNKNOWN_MODEL);
    CHECK(pion_whisper_model_check("no whisper file at all", 22, 0) == PION_WHISPER_E_NO_FILE);
}

static uint32_t g_seed = 20261225;
static uint32_t rnd(void) {
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed;
}

// The numbers at the start changed at random, up to three at a time.
static void test_random(void) {
    int refused = 0;
    save(g_size);
    for (int i = 0; i < 400; i++) {
        for (int k = 1 + (int)(rnd() % 3); k > 0; k--) {
            const uint32_t v = rnd() % 2 ? rnd() : rnd() % 2000;
            patch(4 * (rnd() % 12), &v, 4);
        }
        refused += try_bad() < 0;
        patch(0, g_model, 48);
    }
    printf("%d of 400 with other numbers at the start refused\n", refused);
    CHECK(refused == 400);
    CHECK(try_bad() == PION_WHISPER_END);
}

// Models that are whole and full of nonsense: noise, and numbers so large that they overflow on the way.
static void test_nonsense(void) {
    static const char *const NAMES[] = {"encoder.positional_embedding", "decoder.positional_embedding"};
    enum { NUMBERS = 384 * 448 };
    static float numbers[NUMBERS];
    for (int i = 0; i < 4; i++) {
        const char *name = NAMES[i % 2];
        size_t at = 0;
        while (memcmp(g_model + at, name, strlen(name)) != 0) {
            at++;
        }
        at += strlen(name);
        for (int k = 0; k < NUMBERS; k++) {
            numbers[k] = i < 2 ? (float)(rnd() % 2000) / 100.0f - 10.0f : 3e38f;
        }
        save(g_size);
        patch(at, numbers, sizeof numbers);
        const double t = now();
        const int32_t rc = try_bad();
        printf("%s in %s: %d after %.2f s\n", i < 2 ? "noise" : "too large numbers", name, (int)rc, now() - t);
        CHECK(rc == (i < 2 ? PION_WHISPER_END : PION_WHISPER_E_DAMAGED));
    }
}

// Whoever closes a window closes no models. The engine must not mind, with a job at work: the caller sees how this ends.
static void leave_open(int32_t flags) {
    static int16_t pcm[PION_WHISPER_RATE * 100];
    for (int64_t i = 0; i < PION_WHISPER_RATE * 100; i++) {
        pcm[i] = g_pcm[i % g_samples];
    }
    int64_t m = pion_whisper_model_open(g_path, (int64_t)strlen(g_path), flags);
    int64_t j = pion_whisper_job_open(m, "en", 2, "", 0, 0, 0);
    CHECK(m > 0 && j > 0);
    CHECK(pion_whisper_job_send(j, pcm, PION_WHISPER_RATE * 100, 0) == PION_WHISPER_RATE * 100);
    CHECK(pion_whisper_job_end(j) == 0);
    int64_t out[3];
    char *text;
    CHECK(pion_whisper_job_next(j, 200, out, &text) >= 0);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: real <ggml-tiny-q5_1.bin> <jfk.wav>\n");
        return 2;
    }
    size_t n;
    g_path = argv[1];
    g_model = read_all(argv[1], &g_size);
    char *wav = read_all(argv[2], &n);
    size_t at = 12;
    while (at + 8 < n && memcmp(wav + at, "data", 4) != 0) {
        at += 8 + *(uint32_t *)(void *)(wav + at + 4);
    }
    g_pcm = (int16_t *)(void *)(wav + at + 8);
    g_samples = (int64_t)(n - at - 8) / 2;
    test_voice(PION_WHISPER_NO_GPU);
    if (argc > 3) {
        test_voice(0);
    }
    test_close();
    test_crowd();
#if defined(__linux__)
    test_share();
#endif
    test_damage();
    test_random();
    test_nonsense();
    remove(g_bad);
    free(g_model);
    leave_open(argc > 3 ? 0 : PION_WHISPER_NO_GPU);
    printf("whisper with its engine: %d failed\n", g_fails);
    return g_fails != 0;
}
