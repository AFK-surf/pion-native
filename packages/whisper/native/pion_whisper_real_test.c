// The bridge with the real engine, a real model and a real voice; `pion_whisper_test.c` has everything else.
//
//   sh engine/fetch.sh linux-x86_64 libs && sh engine/fetch.sh test voice
//   cc -std=c11 native/pion_whisper.c native/pion_whisper_real_test.c -Llibs/lib -lwhisper_engine -lpthread -o real
//   ./real voice/ggml-tiny-q5_1.bin voice/jfk.wav

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_whisper.h"
#include "pion_whisper_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
static double now(void) {
    LARGE_INTEGER t, second;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&second);
    return (double)t.QuadPart / (double)second.QuadPart;
}
#else
#include <time.h>
static double now(void) {
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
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

// Hears `times` times the voice; the text of all sentences, and how many there are. The result of the last `next`.
static int32_t hear(int64_t model, const char *language, int times, int32_t flags, char *all, size_t cap, int *count) {
    const int64_t h = pion_whisper_job_open(model, language, (int64_t)strlen(language), "", 0, 0, flags);
    int64_t out[3], end = 0;
    char *text;
    int32_t rc;
    all[0] = 0;
    *count = 0;
    if (h < 0) {
        return (int32_t)h;
    }
    for (int i = 0; i < times; i++) {
        pion_whisper_job_send(h, g_pcm, g_samples, -1);
    }
    pion_whisper_job_end(h);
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
    CHECK(hear(m, "", 1, 0, all, sizeof all, &n) == PION_WHISPER_END);
    printf("11 s of sound in %.2f s: %s\n", now() - t, all);
    CHECK(count_of(all, "what your country can do for you") == 1 && count_of(all, "what you can do for your country") == 1);
    // Longer than what the engine hears at once: every time is there, each once.
    t = now();
    CHECK(hear(m, "en", 13, 0, all, sizeof all, &n) == PION_WHISPER_END);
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
    const int32_t rc = hear(m, "", 1, 0, all, sizeof all, &n);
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
    test_damage();
    test_random();
    test_nonsense();
    remove(g_bad);
    free(g_model);
    leave_open(argc > 3 ? 0 : PION_WHISPER_NO_GPU);
    printf("whisper with its engine: %d failed\n", g_fails);
    return g_fails != 0;
}
