#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601 // Windows 7
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#endif

#include "pion_whisper.h"
#include "pion_whisper_fake.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#include <windows.h>
typedef HANDLE th_t;
#define TH_RET DWORD WINAPI
static th_t th_start(LPTHREAD_START_ROUTINE f, void *p) { return CreateThread(NULL, 0, f, p, 0, NULL); }
static void th_join(th_t t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
static void sleep_ms(uint32_t ms) { Sleep(ms); }
static int64_t now_ms(void) { return (int64_t)GetTickCount64(); }
#else
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
typedef pthread_t th_t;
#define TH_RET void *
static th_t th_start(void *(*f)(void *), void *p) {
    pthread_t t;
    if (pthread_create(&t, NULL, f, p) != 0) {
        abort();
    }
    return t;
}
static void th_join(th_t t) { pthread_join(t, NULL); }
static void sleep_ms(uint32_t ms) {
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    nanosleep(&ts, NULL);
}
static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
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
#define EQ(a, b)                                                                          \
    do {                                                                                  \
        int64_t _a = (int64_t)(a), _b = (int64_t)(b);                                     \
        if (_a != _b) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, \
                    (long long)_a, (long long)_b);                                        \
            g_fails++;                                                                    \
            return;                                                                       \
        }                                                                                 \
    } while (0)

#include "pion_whisper_wait_test.h"
#include "pion_whisper_share.h"

// The runtime's, in small: what `pion_whisper_own` makes is dropped by hand.
static void (*g_drop)(void *);
void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)) {
    (void)tag;
    g_drop = drop;
    return malloc(size);
}

// ---- A model of the smallest size, with empty weights ----

#define TINY 32152673 // the size of the known `tiny-q5_1`

static char g_dir[600], g_model[700], g_bad[700], g_english[700];
static uint8_t *g_bytes;
static size_t g_size;

static void put(const void *p, size_t n) {
    memcpy(g_bytes + g_size, p, n);
    g_size += n;
}
static void put_i32(int32_t v) {
    const uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    put(b, 4);
}
#define AT_TENSOR 3
static size_t g_tensor[AT_TENSOR]; // where the first ones begin
static int g_tensors;
static void put_tensor(const char *name, int type, int dims, int a, int b, int c) {
    const int ne[3] = {a, b, c};
    if (g_tensors < AT_TENSOR) {
        g_tensor[g_tensors] = g_size;
    }
    g_tensors++;
    put_i32(dims);
    put_i32((int32_t)strlen(name));
    put_i32(type);
    for (int i = 0; i < dims; i++) {
        put_i32(ne[i]);
    }
    put(name, strlen(name));
    const size_t n = (size_t)a * (size_t)b * (size_t)c;
    g_size += type == 0 ? n * 4 : type == 1 ? n * 2 : n / 32 * 24; // zeros
}
static void put_blocks(const char *side, int is_decoder) {
    static const char *const VECTORS[] = {"attn_ln.weight",  "attn_ln.bias", "attn.query.bias", "attn.value.bias", "attn.out.bias",
                                          "mlp_ln.weight",   "mlp_ln.bias",  "mlp.2.bias"};
    static const char *const SQUARES[] = {"attn.query.weight", "attn.key.weight", "attn.value.weight", "attn.out.weight"};
    char name[80];
    for (int block = 0; block < 4; block++) {
        for (int cross = 0; cross <= is_decoder; cross++) {
            for (int i = 0; i < (cross ? 5 : 8); i++) {
                snprintf(name, sizeof name, "%s.blocks.%d.%s%s", side, block, cross ? "cross_" : "", VECTORS[i]);
                put_tensor(name, 0, 1, 384, 1, 1);
            }
            for (int i = 0; i < 4; i++) {
                snprintf(name, sizeof name, "%s.blocks.%d.%s%s", side, block, cross ? "cross_" : "", SQUARES[i]);
                put_tensor(name, 7, 2, 384, 384, 1);
            }
        }
        snprintf(name, sizeof name, "%s.blocks.%d.mlp.0.weight", side, block);
        put_tensor(name, 7, 2, 384, 1536, 1);
        snprintf(name, sizeof name, "%s.blocks.%d.mlp.0.bias", side, block);
        put_tensor(name, 0, 1, 1536, 1, 1);
        snprintf(name, sizeof name, "%s.blocks.%d.mlp.2.weight", side, block);
        put_tensor(name, 7, 2, 1536, 384, 1);
    }
}

// The words are as long as it takes for `size`, if that is not 0.
static void make_bytes(int vocab, size_t size) {
    size_t more = 0;
    if (size > 0) {
        make_bytes(vocab, 0);
        more = size - g_size;
    }
    const int32_t head[12] = {0x67676d6c, vocab, 1500, 384, 6, 4, 448, 384, 6, 4, 80, 1009};
    memset(g_bytes, 0, 34 << 20);
    g_size = 0;
    g_tensors = 0;
    for (int i = 0; i < 12; i++) {
        put_i32(head[i]);
    }
    put_i32(80);
    put_i32(201);
    g_size += 80 * 201 * 4;
    put_i32(50257);
    for (int i = 0; i < 50257; i++) {
        const size_t n = 3 + more / 50257 + ((size_t)i < more % 50257);
        put_i32((int32_t)n);
        put("abcdefghijklmnop", n);
    }
    put_tensor("decoder.positional_embedding", 0, 2, 384, 448, 1);
    put_tensor("encoder.positional_embedding", 0, 2, 384, 1500, 1);
    put_tensor("decoder.token_embedding.weight", 7, 2, 384, vocab, 1);
    put_blocks("decoder", 1);
    put_tensor("decoder.ln.weight", 0, 1, 384, 1, 1);
    put_tensor("decoder.ln.bias", 0, 1, 384, 1, 1);
    put_tensor("encoder.conv1.weight", 1, 3, 3, 80, 384);
    put_tensor("encoder.conv1.bias", 0, 2, 1, 384, 1);
    put_tensor("encoder.conv2.weight", 1, 3, 3, 384, 384);
    put_tensor("encoder.conv2.bias", 0, 2, 1, 384, 1);
    put_blocks("encoder", 0);
    put_tensor("encoder.ln_post.weight", 0, 1, 384, 1, 1);
    put_tensor("encoder.ln_post.bias", 0, 1, 384, 1, 1);
}

static void save(const char *path, const void *p, size_t n) {
    FILE *f = fopen(path, "wb");
    if (f == NULL || fwrite(p, 1, n, f) != n || fclose(f) != 0) {
        perror(path);
        abort();
    }
}

static int32_t check(const char *path, int32_t flags) { return pion_whisper_model_check(path, (int64_t)strlen(path), flags); }
static int64_t open_model(const char *path, int32_t flags) { return pion_whisper_model_open(path, (int64_t)strlen(path), flags); }
// Changes some bytes of the file at g_bad, and closes it: Windows opens no model that somebody else may write.
static void patch(size_t at, const void *p, size_t n) {
    FILE *f = fopen(g_bad, "r+b");
    if (f == NULL || fseek(f, (long)at, SEEK_SET) != 0 || fwrite(p, 1, n, f) != n || fclose(f) != 0) {
        perror(g_bad);
        abort();
    }
}
// The answer for that file, which holds g_bytes, with some bytes changed; then puts them back.
static int32_t check_patch(size_t at, const void *p, size_t n) {
    patch(at, p, n);
    const int32_t rc = check(g_bad, PION_WHISPER_OTHER);
    patch(at, g_bytes + at, n);
    return rc;
}
static int32_t check_bytes(size_t n) {
    save(g_bad, g_bytes, n);
    return check(g_bad, PION_WHISPER_OTHER);
}

// ---- Models ----

static void test_model(void) {
    int64_t out[2];
    const char *name = NULL;
    EQ(check(g_english, 0), PION_WHISPER_E_UNKNOWN_MODEL);
    EQ(open_model(g_english, 0), PION_WHISPER_E_UNKNOWN_MODEL);
    EQ(check(g_model, 0), PION_WHISPER_E_DAMAGED); // as long as a known one, but another
    EQ(check(g_model, PION_WHISPER_OTHER), 0);
    int64_t h = open_model(g_model, PION_WHISPER_OTHER);
    CHECK(h > 0);
    EQ(pion_whisper_model_info(h, out, &name), 0);
    EQ(out[0], 1);
    EQ(out[1], 0);
    CHECK(name[0] == 0);
    EQ(pion_whisper_model_info(h, NULL, &name), PION_WHISPER_E_INVALID_ARG);
    EQ(pion_whisper_job_close(h), PION_WHISPER_E_BAD_HANDLE);
    EQ(pion_whisper_model_close(h), 0);
    EQ(pion_whisper_model_close(h), PION_WHISPER_E_BAD_HANDLE);
    EQ(pion_whisper_model_info(h, out, &name), PION_WHISPER_E_BAD_HANDLE);
    EQ(pion_whisper_job_open(h, "", 0, "", 0, 0, 0), PION_WHISPER_E_BAD_HANDLE);

    h = open_model(g_english, PION_WHISPER_OTHER);
    CHECK(h > 0);
    EQ(pion_whisper_model_info(h, out, &name), 0);
    EQ(out[0], 0);
    EQ(pion_whisper_job_open(h, "zh", 2, "", 0, 0, 0), PION_WHISPER_E_LANGUAGE);
    EQ(pion_whisper_job_open(h, "", 0, "", 0, 0, PION_WHISPER_TRANSLATE), PION_WHISPER_E_LANGUAGE);
    const int64_t job = pion_whisper_job_open(h, "en", 2, "", 0, 0, 0);
    CHECK(job > 0);
    EQ(pion_whisper_job_close(job), 0);
    EQ(pion_whisper_model_close(h), 0);
    EQ(fake_models(), 0);
    EQ(pion_whisper_test_live(), 0);
}

static void test_known(void) {
    const char *name = NULL;
    int n = 0;
    int has_tiny = 0;
    int64_t size;
    while ((size = pion_whisper_known(n, &name)) != 0) {
        CHECK(size > 30 << 20);
        has_tiny |= strcmp(name, "tiny-q5_1") == 0 && size == TINY;
        n++;
    }
    CHECK(has_tiny);
    EQ(n, 33);
    EQ(pion_whisper_known(-1, &name), 0);
    CHECK(pion_whisper_known(0, NULL) > 0);
#define IS(path, name) pion_whisper_model_is(path, (int64_t)strlen(path), name, (int64_t)strlen(name))
    EQ(IS(g_model, "tiny"), PION_WHISPER_E_DAMAGED);
    EQ(IS(g_english, "tiny.en"), PION_WHISPER_E_UNKNOWN_MODEL);
    EQ(IS("/no/such/file", "tiny"), PION_WHISPER_E_NO_FILE);
#undef IS
    EQ(pion_whisper_model_is(g_english, (int64_t)strlen(g_english), NULL, 0), PION_WHISPER_E_INVALID_ARG);
    EQ(pion_whisper_model_is(g_english, (int64_t)strlen(g_english), "tiny", -1), PION_WHISPER_E_INVALID_ARG);
}

static void test_no_file(void) {
    EQ(check("", 0), PION_WHISPER_E_INVALID_ARG);
    EQ(pion_whisper_model_check("a\0b", 3, 0), PION_WHISPER_E_INVALID_ARG);
    EQ(pion_whisper_model_check(NULL, 3, 0), PION_WHISPER_E_INVALID_ARG);
    EQ(check("/no/such/file", 0), PION_WHISPER_E_NO_FILE);
    EQ(open_model("/no/such/file", 0), PION_WHISPER_E_NO_FILE);
    EQ(check(g_dir, 0), PION_WHISPER_E_NO_FILE);
#if !defined(_WIN32)
    EQ(check("/dev/zero", 0), PION_WHISPER_E_NO_FILE);
    char pipe_path[700];
    snprintf(pipe_path, sizeof pipe_path, "%s/pipe", g_dir);
    EQ(mkfifo(pipe_path, 0600), 0);
    const int32_t rc = check(pipe_path, 0); // would block for ever
    unlink(pipe_path);
    EQ(rc, PION_WHISPER_E_NO_FILE);
#endif
}

// What once ended the process or passed without a word (whisper.cpp 1.9.6), and what is next to it.
static void test_model_damage(void) {
    static const struct {
        int at; // of the twelve numbers at the start
        int32_t to;
    } HEAD[] = {{0, 0},      {1, 103730}, {1, 0x7FFFFFFF}, {1, 0},  {1, -1}, {1, 51867}, {2, 1},      {2, 3000}, {3, 0},       {3, 0x7FFFFFFF},
                {3, 512},    {4, 0},      {4, -1},         {4, 7},  {5, 0},  {5, 5},     {5, -1},     {6, 0},    {6, 1000000}, {7, 512},
                {8, 0},      {8, 1},      {9, 1},          {9, 0},  {9, 5},  {10, 1},    {10, 128},   {11, 7},   {11, 999},    {11, -1},
                {11, 9009},  {11, 3009},  {11, 1007},      {11, 1}};
    make_bytes(51865, TINY);
    const size_t whole = g_size;
    EQ(check_bytes(whole), 0);
    for (size_t i = 0; i < sizeof HEAD / sizeof *HEAD; i++) {
        const uint32_t v = (uint32_t)HEAD[i].to;
        const uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
        const int32_t rc = check_patch((size_t)HEAD[i].at * 4, b, 4);
        if (rc != PION_WHISPER_E_NOT_A_MODEL && rc != PION_WHISPER_E_DAMAGED) {
            fprintf(stderr, "number %d is %d\n", HEAD[i].at, (int)HEAD[i].to);
        }
        CHECK(rc == PION_WHISPER_E_NOT_A_MODEL || rc == PION_WHISPER_E_DAMAGED);
    }
    // A tensor twice, of another type, of another shape, of a name that nobody knows.
    const size_t t = g_tensor[0];
    const struct {
        size_t at;
        uint8_t to;
    } BYTES[] = {{t, 3}, {t, 0}, {t, 200}, {t + 3, 0x80}, {t + 4, 27}, {t + 7, 0x7F}, {t + 8, 1}, {t + 8, 7}, {t + 11, 0xFF}, {t + 13, 2}, {t + 15, 0x80},
                 {t + 20, 'e'}, {t + 20, 0}, {t + 30, 'x'}};
    for (size_t i = 0; i < sizeof BYTES / sizeof *BYTES; i++) {
        EQ(check_patch(BYTES[i].at, &BYTES[i].to, 1), PION_WHISPER_E_DAMAGED);
    }
    // Numbers that are none: a float of the first tensor, the scale of a block of the third.
    const size_t f = t + 20 + strlen("decoder.positional_embedding") + 400;
    EQ(check_patch(f, "\0\0\xC0\x7F", 4), PION_WHISPER_E_DAMAGED);
    EQ(check_patch(f, "\0\0\x80\xFF", 4), PION_WHISPER_E_DAMAGED);
    EQ(check_patch(f, "\xFF\xFF\x7F\x7F", 4), 0); // the largest there is
    const size_t block = g_tensor[2] + 20 + strlen("decoder.token_embedding.weight") + 24 * 1000;
    EQ(check_patch(block, "\0\x7C", 2), PION_WHISPER_E_DAMAGED);
    EQ(check_patch(block, "\0\0\xFF\xFF", 4), PION_WHISPER_E_DAMAGED);
    EQ(check_patch(block, "\0\0\0\0\xFF\xFF", 6), 0); // any bits are a number there
    const size_t words = 48 + 8 + 80 * 201 * 4;
    EQ(check_patch(words + 7, "\x80", 1), PION_WHISPER_E_DAMAGED);
    EQ(check_patch(words, "\x52", 1), PION_WHISPER_E_DAMAGED);
    // Cut short anywhere, and with more behind it.
    EQ(check_bytes(0), PION_WHISPER_E_NOT_A_MODEL);
    EQ(check_bytes(3), PION_WHISPER_E_NOT_A_MODEL);
    EQ(check_bytes(48), PION_WHISPER_E_DAMAGED);
    EQ(check_bytes(whole / 2), PION_WHISPER_E_DAMAGED);
    EQ(check_bytes(whole - 1000), PION_WHISPER_E_DAMAGED);
    EQ(check_bytes(whole - 1), PION_WHISPER_E_DAMAGED);
    EQ(check_bytes(g_tensor[1]), PION_WHISPER_E_DAMAGED); // between two tensors
    EQ(check_bytes(whole + 1), PION_WHISPER_E_DAMAGED);
    // Other files.
    save(g_bad, "RIFF\0\0\0\0WAVEfmt this is a sound and no model at all, of some length", 66);
    EQ(check(g_bad, PION_WHISPER_OTHER), PION_WHISPER_E_NOT_A_MODEL);
}

static uint32_t g_seed = 1;
static uint32_t rnd(void) {
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed;
}

// Nothing here has a second thread, and ThreadSanitizer takes 15 seconds for all of it.
#if defined(__SANITIZE_THREAD__)
#define ROUNDS 30
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define ROUNDS 30
#endif
#endif
#ifndef ROUNDS
#define ROUNDS 600
#endif

// Bytes changed at random in the numbers at the start and in those before the first tensors: refused, or a model.
static void test_model_random(void) {
    make_bytes(51865, TINY);
    const size_t whole = g_size;
    const size_t places[5][2] = {{0, 48}, {48, 8}, {48 + 8 + 80 * 201 * 4, 40}, {g_tensor[0], 48}, {g_tensor[1], 48}};
    save(g_bad, g_bytes, whole);
    for (int i = 0; i < ROUNDS; i++) {
        const size_t *p = places[rnd() % 5];
        const uint32_t seed = g_seed;
        const size_t at = p[0] + rnd() % p[1];
        const size_t n = 1 + rnd() % 4;
        uint8_t was[4], now[4];
        memcpy(was, g_bytes + at, 4);
        memcpy(now, was, 4);
        for (size_t k = 0; k < n; k++) {
            now[k] = rnd() % 3 == 0 ? 0xFF : (uint8_t)rnd();
        }
        const int32_t rc = check_patch(at, now, 4);
        const int is_text = rc == 0 && at >= places[2][0]; // the letters of a word may be any
        if (rc != PION_WHISPER_E_NOT_A_MODEL && rc != PION_WHISPER_E_DAMAGED && !is_text && memcmp(was, now, 4) != 0) {
            fprintf(stderr, "seed %u: %d bytes at %d: %d\n", seed, (int)n, (int)at, (int)rc);
            CHECK(0);
        }
    }
    EQ(check(g_bad, PION_WHISPER_OTHER), 0);
}

static void test_sha256(void) {
    char hex[65];
    uint8_t *p = malloc(1000);
    CHECK(p != NULL);
    for (int plain = 0; plain < 2; plain++) {
        pion_whisper_test_sha256("abc", 3, plain, hex);
        CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
        pion_whisper_test_sha256("", 0, plain, hex);
        CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    }
    for (int n = 0; n < 1000; n++) {
        char other[65];
        p[n] = (uint8_t)rnd();
        pion_whisper_test_sha256(p, n, 0, hex);
        pion_whisper_test_sha256(p, n, 1, other);
        CHECK(strcmp(hex, other) == 0);
    }
    free(p);
}

static void test_text(void) {
    static const char *const PAIRS[][2] = {
        {"", ""},
        {"  \n ", ""},
        {" plain text. ", "plain text."},
        {"這個軟體", "这个软体"},
        {"乾隆皇帝乾了", "乾隆皇帝干了"},
        {"為甚麼不瞭解", "为甚么不了解"},
        {"简体字不变", "简体字不变"},
        {"\xFF\xE9\xAB", "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"},
        {"\xED\xA0\x80!", "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD!"}, // half of a pair
        {"\xF0\x9F\x8E\xB5\xC0\x80", "\xF0\x9F\x8E\xB5\xEF\xBF\xBD\xEF\xBF\xBD"},
    };
    char out[200];
    for (size_t i = 0; i < sizeof PAIRS / sizeof *PAIRS; i++) {
        pion_whisper_test_simplify(PAIRS[i][0], out, sizeof out);
        if (strcmp(out, PAIRS[i][1]) != 0) {
            fprintf(stderr, "'%s' became '%s'\n", PAIRS[i][0], out);
        }
        CHECK(strcmp(out, PAIRS[i][1]) == 0);
    }
}

// ---- Jobs ----

// ---- The threads of a piece ----

static void test_share_of(int processors, int most, const char *want) {
    char got[80] = "";
    const int n = (int)strlen(want);
    for (int i = 0; i < n; i++) {
        snprintf(got + i, sizeof got - (size_t)i, "%d", pw_share_take(most, processors));
    }
    for (int i = 0; i < n; i++) {
        pw_share_give();
    }
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "%d processors, at most %d threads: %s, want %s\n", processors, most, got, want);
    }
    CHECK(strcmp(got, want) == 0);
}
static atomic_int g_share_wrong;
static TH_RET share_some(void *p) {
    (void)p;
    for (int i = 0; i < 20000; i++) {
        const int threads = pw_share_take(4, 8);
        if (threads < 1 || threads > 4) {
            atomic_fetch_add(&g_share_wrong, 1);
        }
        pw_share_give();
    }
    return 0;
}
static void test_share(void) {
    th_t t[8];
    for (int i = 0; i < 8; i++) {
        t[i] = th_start(share_some, NULL);
    }
    for (int i = 0; i < 8; i++) {
        th_join(t[i]);
    }
    EQ(g_share_wrong, 0);
    // One piece after the other begins. Each time all are over, as at first.
    test_share_of(8, 4, "4432222111");
    test_share_of(18, 4, "444443332222222221");
    test_share_of(4, 2, "2221111");
    test_share_of(2, 1, "111");
    test_share_of(1, 1, "111");
    test_share_of(16, 1, "111");
    test_share_of(0, 4, "444444444444"); // a number of one's own
}

#define RATE PION_WHISPER_RATE
static int64_t g_m; // a model that is open during the tests of jobs

static int64_t start(const char *language, const char *prompt, int threads, int flags) {
    return pion_whisper_job_open(g_m, language, (int64_t)strlen(language), prompt, (int64_t)strlen(prompt), threads, flags);
}
static void fill(int16_t *p, int64_t from, int64_t to, int16_t value) {
    for (int64_t i = from; i < to; i++) {
        p[i] = value;
    }
}

static void test_job(void) {
    int16_t *pcm = calloc(10 * RATE, 2);
    CHECK(pcm != NULL);
    fill(pcm, RATE, 2 * RATE, 501);
    fill(pcm, 3 * RATE, 5 * RATE, 502);
    fill(pcm, 9 * RATE, 10 * RATE, 503);
    const int64_t h = start("", "", 3, 0);
    CHECK(h > 0);
    int64_t out[3];
    char *text = NULL, language[16];
    EQ(pion_whisper_job_next(h, 0, out, &text), PION_WHISPER_NOTHING);
    EQ(pion_whisper_job_next(h, 20, out, &text), PION_WHISPER_NOTHING);
    EQ(pion_whisper_job_send(h, NULL, 0, 0), 0);
    EQ(pion_whisper_job_send(h, NULL, 1, 0), PION_WHISPER_E_INVALID_ARG);
    EQ(pion_whisper_job_send(h, pcm, -1, 0), PION_WHISPER_E_INVALID_ARG);
    for (int i = 0; i < 100; i++) {
        EQ(pion_whisper_job_send(h, pcm + i * RATE / 10, RATE / 10, 0), RATE / 10);
    }
    EQ(pion_whisper_job_end(h), 0);
    EQ(pion_whisper_job_end(h), 0);
    EQ(pion_whisper_job_send(h, pcm, 1, 0), PION_WHISPER_E_ENDED);
    const int64_t want[3][2] = {{1, 2}, {3, 5}, {9, 10}};
    for (int i = 0; i < 3; i++) {
        EQ(pion_whisper_job_next(h, -1, out, &text), PION_WHISPER_SENTENCE);
        EQ(out[0], want[i][0] * 1000000);
        EQ(out[1], want[i][1] * 1000000);
        EQ(atoi(text), 501 + i);
        EQ(out[2], 3);
        pion_whisper_free(text);
    }
    EQ(pion_whisper_job_next(h, -1, out, &text), PION_WHISPER_END); // and nothing about the silence
    EQ(pion_whisper_job_next(h, 0, out, &text), PION_WHISPER_END);
    EQ(pion_whisper_job_progress(h, out, language), 0);
    EQ(out[0], 10000000);
    EQ(out[1], 10000000);
    CHECK(strcmp(language, "zh") == 0);
    EQ(fake_threads(), 3);
    EQ(fake_processors(), 0); // a number of one's own is not shared
    EQ(pion_whisper_model_info(h, out, (const char **)&text), PION_WHISPER_E_BAD_HANDLE);
    EQ(pion_whisper_job_close(h), 0);
    EQ(pion_whisper_job_close(h), PION_WHISPER_E_BAD_HANDLE);
    EQ(pion_whisper_job_next(h, 0, out, &text), PION_WHISPER_E_BAD_HANDLE);
    const int64_t alone = start("", "", 0, 0);
    EQ(pion_whisper_job_send(alone, pcm, RATE, 0), RATE);
    EQ(pion_whisper_job_end(alone), 0);
    EQ(pion_whisper_job_next(alone, -1, out, &text), PION_WHISPER_END);
    EQ(fake_threads(), pion_whisper_default_threads());
    EQ(fake_processors(), processors());
    EQ(pion_whisper_job_close(alone), 0);
    // Nothing sent at all.
    const int64_t empty = start("zh", "", 0, 0);
    EQ(pion_whisper_job_end(empty), 0);
    EQ(pion_whisper_job_next(empty, -1, out, &text), PION_WHISPER_END);
    EQ(pion_whisper_job_close(empty), 0);
    free(pcm);
}

static void test_job_args(void) {
    char long_text[5000];
    memset(long_text, 'a', sizeof long_text);
    EQ(start("xx", "", 0, 0), PION_WHISPER_E_LANGUAGE);
    EQ(start("sixteen letters.", "", 0, 0), PION_WHISPER_E_INVALID_ARG);
    EQ(pion_whisper_job_open(g_m, "z\0h", 3, "", 0, 0, 0), PION_WHISPER_E_INVALID_ARG);
    EQ(pion_whisper_job_open(g_m, NULL, 2, "", 0, 0, 0), PION_WHISPER_E_INVALID_ARG);
    EQ(pion_whisper_job_open(g_m, "", 0, long_text, 4097, 0, 0), PION_WHISPER_E_INVALID_ARG);
    EQ(start("", "", -1, 0), PION_WHISPER_E_INVALID_ARG);
    EQ(start("", "", 257, 0), PION_WHISPER_E_INVALID_ARG);
    CHECK(pion_whisper_default_threads() >= 1 && pion_whisper_default_threads() <= 4);
    EQ(pion_whisper_test_live(), 1);
}

// Everything that is said is heard once, whole and at its time, wherever the pieces are cut that the engine gets.
static void test_long(void) {
    const int64_t total = 700 * RATE;
    int16_t *pcm = malloc((size_t)total * 2);
    int64_t *at = malloc(4000 * 2 * sizeof *at);
    CHECK(pcm != NULL && at != NULL);
    for (int round = 0; round < 3; round++) {
        memset(pcm, 0, (size_t)total * 2);
        int words = 0;
        for (int64_t i = 0; words < 4000;) {
            const int64_t gap = rnd() % 4 == 0 ? 0 : 16 * (int64_t)(rnd() % (round == 1 ? 60000 : 2000));
            const int64_t n = 16 * (int64_t)(100 + rnd() % (round == 2 ? 25000 : 5000));
            if (i + gap + n > total) {
                break;
            }
            at[words * 2] = i + gap;
            at[words * 2 + 1] = i + gap + n;
            fill(pcm, i + gap, i + gap + n, (int16_t)(1000 + words));
            words++;
            i += gap + n;
        }
        const long long before = fake_heard_samples();
        const int64_t h = start("en", "", 0, 0);
        CHECK(h > 0);
        int64_t sent = 0, out[3];
        int got = 0;
        char *text;
        // Sends and asks in one thread: neither may wait for the other for ever.
        while (sent < total) {
            const int64_t n = total - sent < 100000 ? total - sent : (int64_t)(1 + rnd() % 100000);
            EQ(pion_whisper_job_send(h, pcm + sent, n, -1), n);
            sent += n;
        }
        EQ(pion_whisper_job_end(h), 0);
        int rc;
        while ((rc = pion_whisper_job_next(h, -1, out, &text)) == PION_WHISPER_SENTENCE) {
            CHECK(got < words);
            if (atoi(text) != 1000 + got || out[0] != at[got * 2] * 1000 / 16 || out[1] != at[got * 2 + 1] * 1000 / 16) {
                fprintf(stderr, "round %d, word %d of %d: '%s' %lld to %lld, not %lld to %lld\n", round, got, words, text, (long long)out[0],
                        (long long)out[1], (long long)at[got * 2] * 1000 / 16, (long long)at[got * 2 + 1] * 1000 / 16);
                CHECK(0);
            }
            pion_whisper_free(text);
            got++;
        }
        EQ(rc, PION_WHISPER_END);
        EQ(got, words);
        EQ(pion_whisper_job_close(h), 0);
        CHECK(fake_heard_samples() - before < total + total / 3); // hardly anything twice
    }
    free(at);
    free(pcm);
}

// One long sound without an end is given in pieces, not for ever anew.
static void test_endless_word(void) {
    const int64_t total = 400 * RATE;
    int16_t *pcm = malloc((size_t)total * 2);
    CHECK(pcm != NULL);
    fill(pcm, 0, total, 700);
    const int64_t h = start("en", "", 0, 0);
    EQ(pion_whisper_job_send(h, pcm, total, -1), total);
    EQ(pion_whisper_job_end(h), 0);
    int64_t out[3], end = 0;
    char *text;
    int rc;
    while ((rc = pion_whisper_job_next(h, -1, out, &text)) == PION_WHISPER_SENTENCE) {
        EQ(out[0], end);
        CHECK(out[1] > out[0]);
        end = out[1];
        pion_whisper_free(text);
    }
    EQ(rc, PION_WHISPER_END);
    EQ(end, 400000000);
    EQ(pion_whisper_job_close(h), 0);
    free(pcm);
}

static int32_t say(int64_t h, int16_t value, int64_t *out, char **text) {
    int16_t pcm[1600];
    fill(pcm, 0, 1600, value);
    pion_whisper_job_send(h, pcm, 1600, -1);
    pion_whisper_job_end(h);
    return pion_whisper_job_next(h, -1, out, text);
}

static void test_words(void) {
    static const struct {
        const char *language, *prompt;
        int flags;
        int16_t say;
        const char *want;
    } ROWS[] = {
        {"zh", "", 0, SAY_TEXT, "體\xEF\xBF\xBD乾隆"},
        {"zh", "", PION_WHISPER_SIMPLIFIED, SAY_TEXT, "体\xEF\xBF\xBD乾隆"},
        {"", "", PION_WHISPER_SIMPLIFIED, SAY_TEXT, "体\xEF\xBF\xBD乾隆"}, // the engine finds Chinese
        {"ja", "", PION_WHISPER_SIMPLIFIED, SAY_TEXT, "體\xEF\xBF\xBD乾隆"},
        {"zh", "Pion", 0, SAY_PROMPT, "Pion"},
        {"zh", "Pion", PION_WHISPER_SIMPLIFIED, SAY_PROMPT, "以下是普通话的句子。Pion"},
        {"en", "Pion", PION_WHISPER_SIMPLIFIED, SAY_PROMPT, "Pion"},
    };
    int64_t out[3];
    char *text;
    for (size_t i = 0; i < sizeof ROWS / sizeof *ROWS; i++) {
        const int64_t h = start(ROWS[i].language, ROWS[i].prompt, 0, ROWS[i].flags);
        CHECK(h > 0);
        EQ(say(h, ROWS[i].say, out, &text), PION_WHISPER_SENTENCE);
        if (strcmp(text, ROWS[i].want) != 0) {
            fprintf(stderr, "row %d: '%s'\n", (int)i, text);
        }
        CHECK(strcmp(text, ROWS[i].want) == 0);
        EQ(out[2], strlen(text));
        pion_whisper_free(text);
        EQ(pion_whisper_job_close(h), 0);
    }
    const struct {
        int16_t say;
        int32_t want;
    } ERRORS[] = {{SAY_BROKEN, PION_WHISPER_E_DAMAGED}, {SAY_FAILED, PION_WHISPER_E_ENGINE}};
    for (int i = 0; i < 2; i++) {
        const int64_t h = start("en", "", 0, 0);
        EQ(say(h, ERRORS[i].say, out, &text), ERRORS[i].want);
        EQ(pion_whisper_job_next(h, 0, out, &text), ERRORS[i].want);
        EQ(pion_whisper_job_send(h, out, 1, 0), ERRORS[i].want);
        EQ(pion_whisper_job_close(h), 0);
    }
}

// What the model makes up behind the end of the sound is left out, a short word there is not.
static void test_made_up_end(void) {
    int64_t out[3];
    char *text;
    int64_t h = start("en", "Thanks for watching, until next time", 0, 0);
    EQ(say(h, SAY_BYE, out, &text), PION_WHISPER_END);
    EQ(pion_whisper_job_close(h), 0);
    h = start("en", "Yes.", 0, 0);
    EQ(say(h, SAY_BYE, out, &text), PION_WHISPER_SENTENCE);
    CHECK(strcmp(text, "Yes.") == 0);
    EQ(out[1], 100000); // no longer than the sound
    pion_whisper_free(text);
    EQ(pion_whisper_job_close(h), 0);
}

// `send` takes what there is room for, and what waits lets go in time.
static void test_full(void) {
    const int64_t much = 300 * RATE;
    int16_t *pcm = malloc((size_t)much * 2);
    CHECK(pcm != NULL);
    fill(pcm, 0, much, SAY_WAIT);
    const int64_t h = start("en", "", 0, 0);
    const int64_t first = pion_whisper_job_send(h, pcm, much, 300);
    CHECK(first >= 120 * RATE && first <= 240 * RATE);
    const int64_t begin = now_ms();
    int64_t more = pion_whisper_job_send(h, pcm, much, 50);
    CHECK(more >= 0 && first + more <= 240 * RATE);
    CHECK(now_ms() - begin >= 45);
    int64_t out[3];
    char *text;
    EQ(pion_whisper_job_next(h, 30, out, &text), PION_WHISPER_NOTHING);
    EQ(pion_whisper_job_cancel(h), 0);
    EQ(pion_whisper_job_cancel(h), 0);
    EQ(pion_whisper_job_next(h, -1, out, &text), PION_WHISPER_E_CANCELLED);
    EQ(pion_whisper_job_send(h, pcm, much, -1), PION_WHISPER_E_CANCELLED);
    EQ(pion_whisper_job_close(h), 0);
    free(pcm);
}

typedef struct {
    int64_t h;
    int kind;
    int32_t rc;
    const int16_t *pcm;
} call_t;

static TH_RET call_main(void *p) {
    call_t *c = p;
    int64_t out[3], k = 0;
    char *text = NULL;
    if (c->kind == 0) {
        while ((k = pion_whisper_job_send(c->h, c->pcm, 300 * RATE, -1)) >= 0) {
        }
    } else if (c->kind == 1) {
        while ((k = pion_whisper_job_next(c->h, -1, out, &text)) == PION_WHISPER_SENTENCE) {
            pion_whisper_free(text);
        }
    } else {
        k = pion_whisper_job_close(c->h);
    }
    c->rc = (int32_t)k;
    return 0;
}

// `close` and `cancel` end what waits in other threads; who closes second waits for the first.
static void test_close(void) {
    int16_t *pcm = malloc(300 * RATE * 2);
    CHECK(pcm != NULL);
    for (int round = 0; round < 8; round++) {
        fill(pcm, 0, 300 * RATE, round % 2 == 0 ? SAY_WAIT : 40);
        const int64_t m = open_model(g_model, PION_WHISPER_OTHER);
        const int64_t h = pion_whisper_job_open(m, "", 0, "", 0, 0, 0);
        CHECK(h > 0);
        EQ(pion_whisper_model_close(m), 0); // the job keeps it
        EQ(fake_models(), 2);
        call_t c[4] = {{h, 0, 0, pcm}, {h, 1, 0, pcm}, {h, 2, 0, NULL}, {h, 2, 0, NULL}};
        th_t t[4];
        t[0] = th_start(call_main, &c[0]);
        t[1] = th_start(call_main, &c[1]);
        sleep_ms(round < 4 ? 30 : 0);
        t[2] = th_start(call_main, &c[2]);
        t[3] = th_start(call_main, &c[3]);
        for (int i = 0; i < 4; i++) {
            th_join(t[i]);
        }
        for (int i = 0; i < 2; i++) {
            CHECK(c[i].rc == PION_WHISPER_E_CANCELLED || c[i].rc == PION_WHISPER_E_CLOSED || c[i].rc == PION_WHISPER_E_BAD_HANDLE);
            CHECK(c[i + 2].rc == 0 || c[i + 2].rc == PION_WHISPER_E_BAD_HANDLE);
        }
        EQ(fake_models(), 1);
        EQ(fake_jobs(), 0);
    }
    free(pcm);
    EQ(pion_whisper_test_live(), 1);
}

// The object that Pion gets closes the handle when nobody has it any more, and does no harm when it is closed already.
static void test_own(void) {
    void *model = NULL, *job = NULL, *closed = NULL;
    const int64_t m = open_model(g_model, PION_WHISPER_OTHER), h = start("", "", 0, 0), other = start("", "", 0, 0);
    CHECK(m > 0 && h > 0 && other > 0);
    pion_whisper_own(m, &model);
    pion_whisper_own(h, &job);
    pion_whisper_own(other, &closed);
    EQ(pion_whisper_job_close(other), 0);
    EQ(pion_whisper_test_live(), 3);
    g_drop(model);
    g_drop(job);
    g_drop(closed);
    free(model);
    free(job);
    free(closed);
    EQ(pion_whisper_test_live(), 1);
}

static void test_table_full(void) {
    int64_t h[100];
    int n = 0;
    while (n < 100 && (h[n] = start("", "", 0, 0)) > 0) {
        n++;
    }
    EQ(n, 63); // and the model
    EQ(h[n], PION_WHISPER_E_TABLE_FULL);
    while (n > 0) {
        EQ(pion_whisper_job_close(h[--n]), 0);
    }
    EQ(pion_whisper_test_live(), 1);
}

#if defined(_WIN32)
#define MODEL_NAME "%s/model.bin" // fopen takes no UTF-8 there
#else
#define MODEL_NAME "%s/模型.bin"
#endif

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "check") == 0) { // a file of one's own
        printf("%d %d\n", (int)check(argv[2], 0), (int)check(argv[2], PION_WHISPER_OTHER));
        return 0;
    }
#if defined(_WIN32)
    snprintf(g_dir, sizeof g_dir, "%s\\pion-whisper-%lu", getenv("TEMP") != NULL ? getenv("TEMP") : ".", GetCurrentProcessId());
    if (_mkdir(g_dir) != 0) {
        return 1;
    }
#else
    snprintf(g_dir, sizeof g_dir, "%s/pion-whisper-XXXXXX", getenv("TMPDIR") != NULL ? getenv("TMPDIR") : "/tmp");
    if (mkdtemp(g_dir) == NULL) {
        return 1;
    }
#endif
    snprintf(g_model, sizeof g_model, MODEL_NAME, g_dir);
    snprintf(g_english, sizeof g_english, "%s/en.bin", g_dir);
    snprintf(g_bad, sizeof g_bad, "%s/bad.bin", g_dir);
    g_bytes = malloc(34 << 20);
    make_bytes(51864, 0);
    save(g_english, g_bytes, g_size);
    make_bytes(51865, TINY);
    save(g_model, g_bytes, g_size);
    test_wait();
    test_share();
    test_sha256();
    test_text();
    test_model();
    test_known();
    test_no_file();
    test_model_damage();
    test_model_random();
    g_m = open_model(g_model, PION_WHISPER_OTHER);
    test_job();
    test_job_args();
    test_long();
    test_endless_word();
    test_words();
    test_made_up_end();
    test_full();
    test_close();
    test_own();
    test_table_full();
    pion_whisper_model_close(g_m);
    if (pion_whisper_test_live() != 0 || fake_models() != 0 || fake_jobs() != 0) {
        fprintf(stderr, "FAIL: something is still open\n");
        g_fails++;
    }
    remove(g_model);
    remove(g_english);
    remove(g_bad);
#if defined(_WIN32)
    _rmdir(g_dir);
#else
    rmdir(g_dir);
#endif
    free(g_bytes);
    printf("%s: %d failed\n", argv[0] != NULL ? "whisper" : "", g_fails);
    return g_fails != 0;
}
