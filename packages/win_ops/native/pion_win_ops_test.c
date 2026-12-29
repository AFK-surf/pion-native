// Standalone C11 test for the win_ops bridge, on every platform: strict UTF-8 <-> UTF-16
// (supplementary planes, overlong forms, surrogates, truncation, NUL), FIPS 180-4 / RFC 3174
// SHA-256 / SHA-1 vectors (block boundaries included), `CommandLineToArgvW` quoting checked
// against a reference splitter of the Microsoft C runtime rules (fixed cases + 20,000 random
// argument lists), the signer record encoder (issuer digest included) and TLV walker, the
// `WinVerifyTrust` status classifier and the timestamp countersigner predicate, the v0.2.0 pure
// checks (final paths, volume GUID roots, DOS devices, raw REG_SZ decoding and its size limits,
// administrator SIDs, every ACL policy bit by bit), argument validation of every OS entry point
// (calls that pass validation are compiled only off Windows, where they answer UNSUPPORTED, so the
// test has no side effect on a Windows host), the named mutex handle table through its test hooks
// (forged / stale / double / cross-thread releases, pin drain, slot reuse and retirement, a full
// table, owners that end without releasing: reclaimed without ReleaseMutex, never exhausting the
// table; 8 owners racing with sweeps), the v0.3.0 pure pieces (missing-file HRESULTs, every
// `ShellExecuteW` result class, the shortcut record round trip and its refusals) and validation of
// the v0.3.0 entry points (again only off Windows past validation: no process, shortcut or message
// box), and 8 threads running the pure functions at once against single-threaded results (TSan).
//
//   cc -std=c11 -O2 -Wall -Wextra -Werror -DPION_WIN_OPS_TESTING pion_win_ops.c pion_win_ops_test.c -lpthread

#include "pion_win_ops.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond)                                                                                     \
    do {                                                                                                \
        g_checks++;                                                                                     \
        if (!(cond)) {                                                                                  \
            g_failed++;                                                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                   \
        }                                                                                               \
    } while (0)

#define CHECK_EQ(a, b)                                                                                  \
    do {                                                                                                \
        long long va_ = (long long)(a), vb_ = (long long)(b);                                           \
        g_checks++;                                                                                     \
        if (va_ != vb_) {                                                                               \
            g_failed++;                                                                                 \
            fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = %lld, %s = %lld\n", __FILE__, __LINE__, #a, va_, \
                    #b, vb_);                                                                           \
        }                                                                                               \
    } while (0)

#define REASON(field, kind) ((field) * 16 + (kind))

// A generation no test ever reaches: a handle that was never issued.
#define MX_TEST_UNISSUED_GEN ((uint64_t)1 << 40)

static void hex(const uint8_t *d, size_t n, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[d[i] >> 4];
        out[2 * i + 1] = digits[d[i] & 15];
    }
    out[2 * n] = 0;
}

static int sha1_is(const void *data, size_t len, const char *want) {
    uint8_t d[20];
    char h[41];
    pion_win_ops_sha1((const uint8_t *)data, len, d);
    hex(d, 20, h);
    return strcmp(h, want) == 0;
}

static int sha256_is(const void *data, size_t len, const char *want) {
    uint8_t d[32];
    char h[65];
    pion_win_ops_sha256((const uint8_t *)data, len, d);
    hex(d, 32, h);
    return strcmp(h, want) == 0;
}

// ---------------------------------------------------------------------------------------------
// SHA
// ---------------------------------------------------------------------------------------------

static void test_sha(void) {
    const char *abc = "abc";
    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK(sha1_is("", 0, "da39a3ee5e6b4b0d3255bfef95601890afd80709"));
    CHECK(sha1_is(abc, 3, "a9993e364706816aba3e25717850c26c9cd0d89d"));
    CHECK(sha1_is(two, strlen(two), "84983e441c3bd26ebaae4aa1f95129e5e54670f1"));
    CHECK(sha256_is("", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK(sha256_is(abc, 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK(sha256_is(two, strlen(two), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    size_t million = 1000000;
    char *a = malloc(million);
    CHECK(a != NULL);
    if (a != NULL) {
        memset(a, 'a', million);
        CHECK(sha1_is(a, million, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"));
        CHECK(sha256_is(a, million, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
        free(a);
    }
    // Padding boundaries: 55 / 56 bytes (length field fits / spills), 63 / 64 / 65, 119, 128.
    static const struct {
        size_t n;
        const char *sha1;
        const char *sha256;
    } cases[] = {
        {55, "ddf57317ef34bfee3b6df83d359098930eb278bc", "e7313d333c272e639f790978283f9eb392e843d0f29b7016828bb1daa4aac70b"},
        {56, "a0d492bb0fc889d0eca3bc137066ab6f4f74f369", "4324d65f3c103567f5589c710bc08f8523f929a9272e3af36fc968e52abc6c27"},
        {63, "c55856749bef509bdfe6bfebfc7bf4e793e82132", "81c80242132f230c3bd41b3e63bbcff16107339549214a99614ff26664625055"},
        {64, "bede92be29c3874e1b54ddc77988d606fc857a8e", "39e3d7b6b5d075d37d053ad89b24b41bef4f3c29760c84447cab3f3be1882241"},
        {65, "b05a80522b053d6dc7e0a517d0e70212c7dad11f", "aacca6ff74fdbb296d165a45cecfa04e5127bc008770fbbdd48006f2d2fae95e"},
        {119, "504e27376a6e0f0dba8295b85cb25dc4dfa17d23", "9ce7368e4daf32341631b492e80359dc9f594b48453cd0dd5bf0b19279cc177e"},
        {128, "a09133e6730ffe899efb70204cb5646cd5dc24ee", "d2742f1f4ac6bb7ca2b239ee18402ba8b3f9f8e652d2a72973c2b9ba11c08cf6"},
    };
    uint8_t buf[128];
    for (size_t i = 0; i < sizeof buf; i++) {
        buf[i] = (uint8_t)(i * 7 + 3);
    }
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        CHECK(sha1_is(buf, cases[i].n, cases[i].sha1));
        CHECK(sha256_is(buf, cases[i].n, cases[i].sha256));
    }
}

// ---------------------------------------------------------------------------------------------
// UTF-8 <-> UTF-16
// ---------------------------------------------------------------------------------------------

static int to16_is(const char *s, size_t n, const uint16_t *want, int64_t want_units) {
    int64_t units = -1;
    int32_t kind = -1;
    uint16_t *w = pion_win_ops_utf8_to_utf16((const uint8_t *)s, (int64_t)n, &units, &kind);
    int ok = w != NULL && units == want_units && w[units] == 0 &&
             memcmp(w, want, (size_t)want_units * sizeof(uint16_t)) == 0;
    pion_win_ops_free(w);
    return ok;
}

static int32_t to16_kind(const char *s, size_t n) {
    int64_t units = -1;
    int32_t kind = -1;
    uint16_t *w = pion_win_ops_utf8_to_utf16((const uint8_t *)s, (int64_t)n, &units, &kind);
    if (w != NULL) {
        pion_win_ops_free(w);
        return 0;
    }
    return kind;
}

static int to8_is(const uint16_t *w, int64_t units, const char *want, size_t want_len) {
    int64_t n = -1;
    int32_t kind = -1;
    uint8_t *s = pion_win_ops_utf16_to_utf8(w, units, &n, &kind);
    int ok = s != NULL && n == (int64_t)want_len && s[n] == 0 && memcmp(s, want, want_len) == 0;
    pion_win_ops_free(s);
    return ok;
}

static int32_t to8_kind(const uint16_t *w, int64_t units) {
    int64_t n = -1;
    int32_t kind = -1;
    uint8_t *s = pion_win_ops_utf16_to_utf8(w, units, &n, &kind);
    if (s != NULL) {
        pion_win_ops_free(s);
        return 0;
    }
    return kind;
}

static void test_utf(void) {
    static const uint16_t w_a[] = {0x61};
    static const uint16_t w_mix[] = {0x61, 0xE9, 0x20AC, 0xD83D, 0xDE00, 0xDBFF, 0xDFFF, 0x7FF, 0x800, 0xFFFD};
    const char *mix = "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80\xF4\x8F\xBF\xBF\xDF\xBF\xE0\xA0\x80\xEF\xBF\xBD";
    CHECK(to16_is("", 0, w_a, 0));
    CHECK(to16_is("a", 1, w_a, 1));
    CHECK(to16_is(mix, strlen(mix), w_mix, 10));
    CHECK(to8_is(w_mix, 10, mix, strlen(mix)));
    CHECK(to8_is(w_a, 0, "", 0));

    // Invalid UTF-8.
    CHECK_EQ(to16_kind("a\0b", 3), PION_WIN_OPS_BAD_NUL);
    CHECK_EQ(to16_kind("\xC0\x80", 2), PION_WIN_OPS_BAD_UTF8);         // overlong NUL
    CHECK_EQ(to16_kind("\xC1\xBF", 2), PION_WIN_OPS_BAD_UTF8);         // overlong
    CHECK_EQ(to16_kind("\xE0\x80\x80", 3), PION_WIN_OPS_BAD_UTF8);     // overlong
    CHECK_EQ(to16_kind("\xE0\x9F\xBF", 3), PION_WIN_OPS_BAD_UTF8);     // overlong U+07FF
    CHECK_EQ(to16_kind("\xF0\x8F\xBF\xBF", 4), PION_WIN_OPS_BAD_UTF8); // overlong U+FFFF
    CHECK_EQ(to16_kind("\xED\xA0\x80", 3), PION_WIN_OPS_BAD_UTF8);     // U+D800
    CHECK_EQ(to16_kind("\xED\xBF\xBF", 3), PION_WIN_OPS_BAD_UTF8);     // U+DFFF
    CHECK_EQ(to16_kind("\xF4\x90\x80\x80", 4), PION_WIN_OPS_BAD_UTF8); // U+110000
    CHECK_EQ(to16_kind("\xF5\x80\x80\x80", 4), PION_WIN_OPS_BAD_UTF8);
    CHECK_EQ(to16_kind("\xF8\x88\x80\x80\x80", 5), PION_WIN_OPS_BAD_UTF8);
    CHECK_EQ(to16_kind("\xFF", 1), PION_WIN_OPS_BAD_UTF8);
    CHECK_EQ(to16_kind("\x80", 1), PION_WIN_OPS_BAD_UTF8); // lone continuation
    CHECK_EQ(to16_kind("a\xE2\x82", 3), PION_WIN_OPS_BAD_UTF8); // truncated
    CHECK_EQ(to16_kind("\xF0\x9F\x98", 3), PION_WIN_OPS_BAD_UTF8);
    CHECK_EQ(to16_kind("\xE2\x28\xAC", 3), PION_WIN_OPS_BAD_UTF8); // bad continuation
    CHECK_EQ(to16_kind("\xC3", 1), PION_WIN_OPS_BAD_UTF8);

    // Invalid UTF-16.
    static const uint16_t lone_hi[] = {0x61, 0xD83D};
    static const uint16_t lone_lo[] = {0xDE00, 0x61};
    static const uint16_t hi_then_a[] = {0xD83D, 0x41};
    static const uint16_t hi_hi[] = {0xD83D, 0xD83D, 0xDE00};
    static const uint16_t nul[] = {0x61, 0, 0x62};
    CHECK_EQ(to8_kind(lone_hi, 2), PION_WIN_OPS_BAD_UTF8); // truncated pair
    CHECK_EQ(to8_kind(lone_lo, 2), PION_WIN_OPS_BAD_UTF8);
    CHECK_EQ(to8_kind(hi_then_a, 2), PION_WIN_OPS_BAD_UTF8);
    CHECK_EQ(to8_kind(hi_hi, 3), PION_WIN_OPS_BAD_UTF8);
    CHECK_EQ(to8_kind(nul, 3), PION_WIN_OPS_BAD_NUL);

    // NULL with a length, negative lengths.
    int64_t units = 0;
    int32_t kind = 0;
    CHECK(pion_win_ops_utf8_to_utf16(NULL, 2, &units, &kind) == NULL && kind == PION_WIN_OPS_BAD_FORMAT);
    CHECK(pion_win_ops_utf8_to_utf16((const uint8_t *)"a", -1, &units, &kind) == NULL &&
          kind == PION_WIN_OPS_BAD_FORMAT);
    CHECK(pion_win_ops_utf16_to_utf8(NULL, 1, &units, &kind) == NULL && kind == PION_WIN_OPS_BAD_FORMAT);

    // Every scalar value round-trips (both directions agree with each other).
    int bad = 0;
    for (uint32_t cp = 1; cp <= 0x10FFFF; cp++) {
        if (cp >= 0xD800 && cp <= 0xDFFF) {
            continue;
        }
        if (cp > 0xFFFF && (cp & 0xFF) != 0x5A) {
            continue; // sample the supplementary planes (1 in 256) to keep the test fast under TSan
        }
        uint16_t w[2];
        int64_t wn = 1;
        if (cp > 0xFFFF) {
            w[0] = (uint16_t)(0xD800 + ((cp - 0x10000) >> 10));
            w[1] = (uint16_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
            wn = 2;
        } else {
            w[0] = (uint16_t)cp;
        }
        int64_t n8 = 0;
        int32_t k = 0;
        uint8_t *s = pion_win_ops_utf16_to_utf8(w, wn, &n8, &k);
        if (s == NULL) {
            bad++;
            continue;
        }
        int64_t n16 = 0;
        uint16_t *back = pion_win_ops_utf8_to_utf16(s, n8, &n16, &k);
        if (back == NULL || n16 != wn || memcmp(back, w, (size_t)wn * 2) != 0 ||
            n8 != (cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4)) {
            bad++;
        }
        pion_win_ops_free(back);
        pion_win_ops_free(s);
    }
    CHECK_EQ(bad, 0);

    // check_text: required, length in UTF-16 units (a supplementary character counts 2).
    CHECK_EQ(pion_win_ops_check_text((const uint8_t *)"", 0, 1, 10), PION_WIN_OPS_BAD_EMPTY);
    CHECK_EQ(pion_win_ops_check_text((const uint8_t *)"", 0, 0, 10), 0);
    CHECK_EQ(pion_win_ops_check_text((const uint8_t *)"abc", 3, 1, 3), 0);
    CHECK_EQ(pion_win_ops_check_text((const uint8_t *)"abcd", 4, 1, 3), PION_WIN_OPS_BAD_TOO_LONG);
    CHECK_EQ(pion_win_ops_check_text((const uint8_t *)"a\xF0\x9F\x98\x80", 5, 1, 3), 0);
    CHECK_EQ(pion_win_ops_check_text((const uint8_t *)"ab\xF0\x9F\x98\x80", 6, 1, 3), PION_WIN_OPS_BAD_TOO_LONG);
    CHECK_EQ(pion_win_ops_check_text((const uint8_t *)"a\0", 2, 1, 3), PION_WIN_OPS_BAD_NUL);
    CHECK_EQ(pion_win_ops_check_text((const uint8_t *)"\xC0\x80", 2, 1, 3), PION_WIN_OPS_BAD_UTF8);
    CHECK_EQ(pion_win_ops_check_text(NULL, 1, 1, 3), PION_WIN_OPS_BAD_FORMAT);
}

// ---------------------------------------------------------------------------------------------
// Argument lists and quoting
// ---------------------------------------------------------------------------------------------

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} buf_t;

static void buf_put(buf_t *b, const void *p, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 64;
        while (cap < b->len + n) {
            cap *= 2;
        }
        uint8_t *d = realloc(b->data, cap);
        if (d == NULL) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
        b->data = d;
        b->cap = cap;
    }
    if (n > 0) {
        memcpy(b->data + b->len, p, n);
    }
    b->len += n;
}

static void list_add(buf_t *b, const char *s, size_t n) {
    uint8_t h[4] = {(uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24)};
    buf_put(b, h, 4);
    buf_put(b, s, n);
}

// Quotes a list of C strings; returns a malloc'ed copy of the result or NULL (status in *st).
static char *quote(const char *const *args, size_t n, int32_t *st, int64_t *reason) {
    buf_t b = {0};
    for (size_t i = 0; i < n; i++) {
        list_add(&b, args[i], strlen(args[i]));
    }
    int64_t len = -1;
    *st = 99;
    *reason = -1;
    uint8_t *q = pion_win_ops_quote_args(b.data, (int64_t)b.len, &len, st, reason);
    free(b.data);
    if (q == NULL) {
        return NULL;
    }
    char *out = malloc((size_t)len + 1);
    if (out != NULL) {
        memcpy(out, q, (size_t)len + 1);
        if ((int64_t)strlen(out) != len) {
            free(out);
            out = NULL;
        }
    }
    pion_win_ops_free(q);
    return out;
}

static int quote_is(const char *const *args, size_t n, const char *want) {
    int32_t st;
    int64_t reason;
    char *q = quote(args, n, &st, &reason);
    int ok = q != NULL && st == 0 && strcmp(q, want) == 0;
    if (!ok) {
        fprintf(stderr, "quote: got [%s], want [%s]\n", q ? q : "(null)", want);
    }
    free(q);
    return ok;
}

// Reference splitter: the Microsoft C runtime (2008+) / CommandLineToArgvW rules for every
// argument after the program name. Returns the number of arguments; fills `out` (NUL-separated).
static int split(const char *s, char out[][256], int max) {
    int argc = 0;
    size_t i = 0, n = strlen(s);
    for (;;) {
        while (i < n && (s[i] == ' ' || s[i] == '\t')) {
            i++;
        }
        if (i >= n) {
            return argc;
        }
        if (argc >= max) {
            return -1;
        }
        size_t o = 0;
        int inq = 0;
        while (i < n) {
            if (!inq && (s[i] == ' ' || s[i] == '\t')) {
                break;
            }
            if (s[i] == '\\') {
                size_t bs = 0;
                while (i < n && s[i] == '\\') {
                    bs++;
                    i++;
                }
                if (i < n && s[i] == '"') {
                    for (size_t k = 0; k < bs / 2; k++) {
                        out[argc][o++] = '\\';
                    }
                    if (bs % 2 == 1) {
                        out[argc][o++] = '"';
                        i++;
                    }
                } else {
                    for (size_t k = 0; k < bs; k++) {
                        out[argc][o++] = '\\';
                    }
                }
                continue;
            }
            if (s[i] == '"') {
                if (inq && i + 1 < n && s[i + 1] == '"') {
                    out[argc][o++] = '"'; // "" inside quotes: a literal quote, still quoted
                    i += 2;
                    continue;
                }
                inq = !inq;
                i++;
                continue;
            }
            out[argc][o++] = s[i++];
        }
        out[argc][o] = 0;
        argc++;
    }
}

static void test_quote(void) {
    {
        const char *a[] = {"a"};
        CHECK(quote_is(a, 0, ""));
        CHECK(quote_is(a, 1, "a"));
    }
    {
        const char *a[] = {""};
        CHECK(quote_is(a, 1, "\"\""));
    }
    {
        const char *a[] = {"a b"};
        CHECK(quote_is(a, 1, "\"a b\""));
    }
    {
        const char *a[] = {"a\tb", "c\nd", "e\vf"};
        CHECK(quote_is(a, 3, "\"a\tb\" \"c\nd\" \"e\vf\""));
    }
    {
        const char *a[] = {"a\"b"};
        CHECK(quote_is(a, 1, "\"a\\\"b\""));
    }
    {
        const char *a[] = {"a\\b", "a\\", "C:\\Program Files\\x\\"};
        CHECK(quote_is(a, 3, "a\\b a\\ \"C:\\Program Files\\x\\\\\""));
    }
    {
        const char *a[] = {"a\\\"b"}; // a\"b: one backslash before a quote -> three
        CHECK(quote_is(a, 1, "\"a\\\\\\\"b\""));
    }
    {
        const char *a[] = {"\\\\server\\share dir\\\\"};
        CHECK(quote_is(a, 1, "\"\\\\server\\share dir\\\\\\\\\""));
    }
    {
        const char *a[] = {"x", "y z", "", "\"", "\\"};
        CHECK(quote_is(a, 5, "x \"y z\" \"\" \"\\\"\" \\"));
    }
    {
        const char *a[] = {"\xC3\xA9t\xC3\xA9 \xF0\x9F\x98\x80"};
        CHECK(quote_is(a, 1, "\"\xC3\xA9t\xC3\xA9 \xF0\x9F\x98\x80\""));
    }

    // Refusals.
    int32_t st;
    int64_t reason;
    {
        buf_t b = {0};
        list_add(&b, "ok", 2);
        list_add(&b, "a\0b", 3);
        int64_t len;
        CHECK(pion_win_ops_quote_args(b.data, (int64_t)b.len, &len, &st, &reason) == NULL);
        CHECK_EQ(st, PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_NUL));
        free(b.data);
    }
    {
        const char *a[] = {"\xED\xA0\x80"};
        CHECK(quote(a, 1, &st, &reason) == NULL);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_UTF8));
    }
    {
        // Truncated list: a header promising more than there is, and a partial header.
        static const uint8_t trunc1[] = {5, 0, 0, 0, 'a', 'b'};
        static const uint8_t trunc2[] = {1, 0, 0, 0, 'a', 1, 0};
        int64_t len;
        CHECK(pion_win_ops_quote_args(trunc1, sizeof trunc1, &len, &st, &reason) == NULL);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_FORMAT));
        CHECK(pion_win_ops_quote_args(trunc2, sizeof trunc2, &len, &st, &reason) == NULL);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_FORMAT));
        CHECK(pion_win_ops_quote_args(NULL, 4, &len, &st, &reason) == NULL);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_FORMAT));
        uint8_t *empty = pion_win_ops_quote_args(NULL, 0, &len, &st, &reason);
        CHECK(empty != NULL && st == 0 && len == 0 && empty[0] == 0);
        pion_win_ops_free(empty);
    }
    {
        // The quoted string is bounded by PION_WIN_OPS_MAX_UTF16 code units.
        size_t n = PION_WIN_OPS_MAX_UTF16;
        char *big = malloc(n + 2);
        if (big != NULL) {
            memset(big, 'x', n);
            big[n] = 0;
            const char *a[] = {big};
            char *q = quote(a, 1, &st, &reason);
            CHECK(q != NULL && strlen(q) == n);
            free(q);
            big[n] = 'x';
            big[n + 1] = 0;
            CHECK(quote(a, 1, &st, &reason) == NULL);
            CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_TOO_LONG));
            big[n - 1] = ' '; // quotes push an otherwise fitting argument over the limit
            big[n] = 0;
            CHECK(quote(a, 1, &st, &reason) == NULL);
            CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_TOO_LONG));
            free(big);
        }
    }

    {
        // Refused before any allocation: more arguments than can fit (each quotes to at least one
        // code unit, plus a separator), or more content bytes than 3 per code unit.
        buf_t b = {0};
        for (int i = 0; i < 16384; i++) {
            list_add(&b, "a", 1);
        }
        int64_t len = 0;
        uint8_t *q = pion_win_ops_quote_args(b.data, (int64_t)b.len, &len, &st, &reason);
        CHECK(q != NULL && len == 32767);
        pion_win_ops_free(q);
        list_add(&b, "a", 1);
        CHECK(pion_win_ops_quote_args(b.data, (int64_t)b.len, &len, &st, &reason) == NULL);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_TOO_LONG));
        b.len = 0;
        for (int i = 0; i < 40000; i++) {
            list_add(&b, "", 0);
        }
        CHECK(pion_win_ops_quote_args(b.data, (int64_t)b.len, &len, &st, &reason) == NULL);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_TOO_LONG));
        // 32767 three-byte characters (98301 bytes) fit exactly; one more byte of content does not.
        size_t eur = 32767;
        char *e = malloc(eur * 3 + 1);
        if (e != NULL) {
            for (size_t i = 0; i < eur; i++) {
                memcpy(e + 3 * i, "\xE2\x82\xAC", 3);
            }
            b.len = 0;
            list_add(&b, e, eur * 3);
            q = pion_win_ops_quote_args(b.data, (int64_t)b.len, &len, &st, &reason);
            CHECK(q != NULL && len == (int64_t)(eur * 3));
            pion_win_ops_free(q);
            list_add(&b, "", 0);
            CHECK(pion_win_ops_quote_args(b.data, (int64_t)b.len, &len, &st, &reason) == NULL);
            CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_TOO_LONG));
            b.len = 0;
            list_add(&b, e, eur * 3);
            list_add(&b, "x", 1);
            CHECK(pion_win_ops_quote_args(b.data, (int64_t)b.len, &len, &st, &reason) == NULL);
            CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_TOO_LONG));
            free(e);
        }
        free(b.data);
    }

    // Random lists over the characters that matter, split back by the reference splitter.
    static const char alphabet[] = {'a', ' ', '\t', '"', '\\', 'z', '\\', '"'};
    uint32_t seed = 12345;
    int mismatches = 0;
    for (int iter = 0; iter < 20000; iter++) {
        char args[6][32];
        const char *ptrs[6];
        seed = seed * 1103515245u + 12345u;
        size_t nargs = (seed >> 16) % 6 + 1;
        for (size_t k = 0; k < nargs; k++) {
            seed = seed * 1103515245u + 12345u;
            size_t len = (seed >> 16) % 12;
            for (size_t j = 0; j < len; j++) {
                seed = seed * 1103515245u + 12345u;
                args[k][j] = alphabet[(seed >> 16) % sizeof alphabet];
            }
            args[k][len] = 0;
            ptrs[k] = args[k];
        }
        char *q = quote(ptrs, nargs, &st, &reason);
        char back[8][256];
        int argc = q != NULL ? split(q, back, 8) : -1;
        int same = argc == (int)nargs;
        for (size_t k = 0; same && k < nargs; k++) {
            same = strcmp(back[k], args[k]) == 0;
        }
        if (!same) {
            if (mismatches++ < 5) {
                fprintf(stderr, "round trip failed for [%s]\n", q ? q : "(null)");
            }
        }
        free(q);
    }
    CHECK_EQ(mismatches, 0);
}

// ---------------------------------------------------------------------------------------------
// Signer records
// ---------------------------------------------------------------------------------------------

static const uint16_t W_CN[] = {'T', 'e', 's', 't', ' ', 0xD83D, 0xDE00};
static const uint16_t W_O[] = {'E', 'x', 'a', 'm', 'p', 'l', 'e', ' ', 'L', 't', 'd', '.'};
static const uint16_t W_C[] = {'U', 'S'};
static const uint16_t W_SUBJ[] = {'C', 'N', '=', 'T', 'e', 's', 't', ',', ' ', 'O', '=', 0xE9};

#define ISSUER_DER "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"

static const char *const WANT_FIELDS[9] = {
    "a9993e364706816aba3e25717850c26c9cd0d89d",
    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
    "Test \xF0\x9F\x98\x80",
    "Example Ltd.",
    "",
    "US",
    "CN=Test, O=\xC3\xA9",
    "\x01",
    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", // SHA-256 of ISSUER_DER
};

// Packs the fixed record; returns 1 when it decodes back to WANT_FIELDS.
static int signer_round_trip(void) {
    const uint16_t *fields[5] = {W_CN, W_O, NULL, W_C, W_SUBJ};
    const int64_t units[5] = {7, 12, 0, 2, 12};
    int64_t len = -1, reason = -1;
    int32_t st = 99;
    uint8_t *rec = pion_win_ops_pack_signer((const uint8_t *)"abc", 3, fields, units, 1, (const uint8_t *)ISSUER_DER,
                                            strlen(ISSUER_DER), &len, &st, &reason);
    if (rec == NULL || st != 0) {
        return 0;
    }
    int64_t pos = 0;
    int ok = 1;
    for (int32_t want_tag = 1; want_tag <= PION_WIN_OPS_TAG_COUNT; want_tag++) {
        int32_t tag = 0;
        const uint8_t *val = NULL;
        int64_t vlen = -1;
        if (pion_win_ops_tlv_next(rec, len, &pos, &tag, &val, &vlen) != 1 || tag != want_tag ||
            vlen != (int64_t)strlen(WANT_FIELDS[want_tag - 1]) || memcmp(val, WANT_FIELDS[want_tag - 1], (size_t)vlen) != 0) {
            ok = 0;
        }
    }
    int32_t tag;
    const uint8_t *val;
    int64_t vlen;
    if (pion_win_ops_tlv_next(rec, len, &pos, &tag, &val, &vlen) != 0) {
        ok = 0;
    }
    pion_win_ops_free(rec);
    return ok;
}

static void test_signer(void) {
    CHECK(signer_round_trip());

    // Not timestamped: tag 8 holds 0.
    const uint16_t *fields[5] = {NULL, NULL, NULL, NULL, NULL};
    const int64_t zero[5] = {0, 0, 0, 0, 0};
    int64_t len, reason;
    int32_t st;
    uint8_t *rec = pion_win_ops_pack_signer((const uint8_t *)"", 0, fields, zero, 0, NULL, 0, &len, &st, &reason);
    CHECK(rec != NULL);
    if (rec != NULL) {
        int64_t pos = 0;
        int32_t tag;
        const uint8_t *val;
        int64_t vlen;
        int entries = 0;
        while (pion_win_ops_tlv_next(rec, len, &pos, &tag, &val, &vlen) == 1) {
            entries++;
            if (tag == PION_WIN_OPS_TAG_SHA1) {
                CHECK(vlen == 40 && memcmp(val, "da39a3ee5e6b4b0d3255bfef95601890afd80709", 40) == 0);
            }
            if (tag == PION_WIN_OPS_TAG_TIMESTAMPED) {
                CHECK(vlen == 1 && val[0] == 0);
            }
            if (tag == PION_WIN_OPS_TAG_ISSUER_SHA256) {
                CHECK_EQ(vlen, 0); // a chain of one: no issuer
            }
        }
        CHECK_EQ(entries, PION_WIN_OPS_TAG_COUNT);
        pion_win_ops_free(rec);
    }
    // A one-byte issuer certificate still hashes (64 hex digits); NULL with a length is refused.
    rec = pion_win_ops_pack_signer((const uint8_t *)"x", 1, fields, zero, 0, (const uint8_t *)"abc", 3, &len, &st, &reason);
    CHECK(rec != NULL);
    if (rec != NULL) {
        int64_t pos = 0;
        int32_t tag = 0;
        const uint8_t *val = NULL;
        int64_t vlen = 0;
        while (pion_win_ops_tlv_next(rec, len, &pos, &tag, &val, &vlen) == 1 && tag != PION_WIN_OPS_TAG_ISSUER_SHA256) {
        }
        CHECK_EQ(tag, PION_WIN_OPS_TAG_ISSUER_SHA256);
        CHECK(vlen == 64 && memcmp(val, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 64) == 0);
        CHECK_EQ(pos, len);
        pion_win_ops_free(rec);
    }
    CHECK(pion_win_ops_pack_signer((const uint8_t *)"x", 1, fields, zero, 0, NULL, 5, &len, &st, &reason) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_FORMAT));

    // A field with a lone surrogate or a NUL is refused.
    static const uint16_t lone[] = {'a', 0xDC00};
    static const uint16_t nul[] = {'a', 0};
    const uint16_t *f2[5] = {lone, NULL, NULL, NULL, NULL};
    const int64_t u2[5] = {2, 0, 0, 0, 0};
    CHECK(pion_win_ops_pack_signer((const uint8_t *)"x", 1, f2, u2, 0, NULL, 0, &len, &st, &reason) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_UTF8));
    f2[0] = NULL;
    f2[4] = nul;
    const int64_t u3[5] = {0, 0, 0, 0, 2};
    CHECK(pion_win_ops_pack_signer((const uint8_t *)"x", 1, f2, u3, 0, NULL, 0, &len, &st, &reason) == NULL);
    CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_NUL));
    // Over PION_WIN_OPS_MAX_FIELD bytes once converted (3-byte characters).
    int64_t big_units = PION_WIN_OPS_MAX_FIELD / 3 + 1;
    uint16_t *big = malloc((size_t)big_units * sizeof(uint16_t));
    if (big != NULL) {
        for (int64_t i = 0; i < big_units; i++) {
            big[i] = 0x20AC;
        }
        const uint16_t *f4[5] = {NULL, big, NULL, NULL, NULL};
        const int64_t u4[5] = {0, big_units, 0, 0, 0};
        CHECK(pion_win_ops_pack_signer((const uint8_t *)"x", 1, f4, u4, 0, NULL, 0, &len, &st, &reason) == NULL);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_TOO_LONG));
        const int64_t u5[5] = {0, big_units - 1, 0, 0, 0};
        rec = pion_win_ops_pack_signer((const uint8_t *)"x", 1, f4, u5, 0, NULL, 0, &len, &st, &reason);
        CHECK(rec != NULL);
        pion_win_ops_free(rec);
        free(big);
    }

    {
        // Over PION_WIN_OPS_MAX_FIELD code units is refused before any conversion (no buffer read).
        static const uint16_t one[] = {'a'};
        const uint16_t *f6[5] = {NULL, NULL, one, NULL, NULL};
        const int64_t u6[5] = {0, 0, (int64_t)PION_WIN_OPS_MAX_FIELD + 1, 0, 0};
        CHECK(pion_win_ops_pack_signer((const uint8_t *)"x", 1, f6, u6, 0, NULL, 0, &len, &st, &reason) == NULL);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_TOO_LONG));
        const int64_t u7[5] = {0, 0, INT64_MAX, 0, 0};
        CHECK(pion_win_ops_pack_signer((const uint8_t *)"x", 1, f6, u7, 0, NULL, 0, &len, &st, &reason) == NULL);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_TOO_LONG));
    }

    // TLV walker bounds.
    static const uint8_t ok1[] = {3, 2, 0, 0, 0, 'h', 'i'};
    static const uint8_t short_hdr[] = {3, 2, 0, 0};
    static const uint8_t over[] = {3, 3, 0, 0, 0, 'h', 'i'};
    static const uint8_t huge[] = {3, 0xFF, 0xFF, 0xFF, 0xFF, 'h'};
    int64_t pos = 0;
    int32_t tag;
    const uint8_t *val;
    int64_t vlen;
    CHECK_EQ(pion_win_ops_tlv_next(ok1, sizeof ok1, &pos, &tag, &val, &vlen), 1);
    CHECK(tag == 3 && vlen == 2 && val == ok1 + 5 && pos == 7);
    CHECK_EQ(pion_win_ops_tlv_next(ok1, sizeof ok1, &pos, &tag, &val, &vlen), 0);
    pos = 0;
    CHECK_EQ(pion_win_ops_tlv_next(short_hdr, sizeof short_hdr, &pos, &tag, &val, &vlen), -1);
    pos = 0;
    CHECK_EQ(pion_win_ops_tlv_next(over, sizeof over, &pos, &tag, &val, &vlen), -1);
    pos = 0;
    CHECK_EQ(pion_win_ops_tlv_next(huge, sizeof huge, &pos, &tag, &val, &vlen), -1);
    pos = 9;
    CHECK_EQ(pion_win_ops_tlv_next(ok1, sizeof ok1, &pos, &tag, &val, &vlen), -1);
    pos = -1;
    CHECK_EQ(pion_win_ops_tlv_next(ok1, sizeof ok1, &pos, &tag, &val, &vlen), -1);
}

// ---------------------------------------------------------------------------------------------
// OS entry points: validation (and UNSUPPORTED off Windows)
// ---------------------------------------------------------------------------------------------

static int32_t verify(const char *p, size_t n, int64_t *code) {
    int64_t len = -1;
    int32_t st = 99;
    int64_t out[2] = {-1, -1};
    uint8_t *rec = pion_win_ops_verify_authenticode((const uint8_t *)p, (int64_t)n, 1, 1, &len, &st, out);
    *code = out[0];
    if (rec != NULL) {
        pion_win_ops_free(rec);
        return st == 0 ? 0 : 99;
    }
    return st;
}

static int32_t elevate(const char *exe, const buf_t *args, const char *dir, int64_t timeout, int64_t *code) {
    int64_t out[2] = {-1, -1};
    int32_t st = pion_win_ops_run_elevated((const uint8_t *)exe, (int64_t)strlen(exe), args ? args->data : NULL,
                                           args ? (int64_t)args->len : 0, (const uint8_t *)dir,
                                           (int64_t)strlen(dir), timeout, 0, out);
    *code = out[0];
    return st;
}

// Only refusals made before any OS call run everywhere. Every call that passes validation (and so
// would really verify, elevate, write the registry, move files, ... on Windows) is compiled only off
// Windows, where it answers UNSUPPORTED: this test never has a side effect on a Windows host.
static void test_entry_points(void) {
    int64_t code;
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_supported(), 0);
#else
    CHECK_EQ(pion_win_ops_supported(), 1);
#endif

    CHECK_EQ(verify("", 0, &code), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_PATH, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(verify("a\0b", 3, &code), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_PATH, PION_WIN_OPS_BAD_NUL));
    CHECK_EQ(verify("C:\\\xFF.exe", 8, &code), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_PATH, PION_WIN_OPS_BAD_UTF8));
    CHECK_EQ(verify(NULL, 3, &code), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_PATH, PION_WIN_OPS_BAD_FORMAT));
    char *long_path = malloc(PION_WIN_OPS_MAX_UTF16 + 1);
    if (long_path != NULL) {
        memset(long_path, 'p', PION_WIN_OPS_MAX_UTF16 + 1);
        CHECK_EQ(verify(long_path, PION_WIN_OPS_MAX_UTF16 + 1, &code), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_PATH, PION_WIN_OPS_BAD_TOO_LONG));
#if !defined(_WIN32)
        CHECK_EQ(verify(long_path, PION_WIN_OPS_MAX_UTF16, &code), PION_WIN_OPS_E_UNSUPPORTED);
#endif
        free(long_path);
    }
#if !defined(_WIN32)
    CHECK_EQ(verify("C:\\Windows\\notepad.exe", 22, &code), PION_WIN_OPS_E_UNSUPPORTED);
#endif

    buf_t args = {0};
    list_add(&args, "/quiet", 6);
    list_add(&args, "with space", 10);
    CHECK_EQ(elevate("", &args, "", -1, &code), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_EXE, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(elevate("\xC0\x80", &args, "", -1, &code), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_EXE, PION_WIN_OPS_BAD_UTF8));
    CHECK_EQ(elevate("setup.exe", &args, "\xED\xA0\x80", -1, &code), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_DIR, PION_WIN_OPS_BAD_UTF8));
#if !defined(_WIN32)
    CHECK_EQ(elevate("setup.exe", &args, "", -1, &code), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(elevate("setup.exe", &args, "C:\\Temp", 0, &code), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(elevate("setup.exe", NULL, "", 0x1FFFFFFFFLL, &code), PION_WIN_OPS_E_UNSUPPORTED);
#endif
    list_add(&args, "bad\0", 4);
    CHECK_EQ(elevate("setup.exe", &args, "", -1, &code), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_NUL));
    args.len -= 2; // cut into the last entry: a malformed list
    CHECK_EQ(elevate("setup.exe", &args, "", -1, &code), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(code, REASON(PION_WIN_OPS_FIELD_ARGS, PION_WIN_OPS_BAD_FORMAT));
    free(args.data);
    {
        int64_t out[2];
        CHECK_EQ(pion_win_ops_run_elevated((const uint8_t *)"a", 1, NULL, 0, NULL, 1, -1, 0, out),
                 PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_DIR, PION_WIN_OPS_BAD_FORMAT));
    }
}

// ---------------------------------------------------------------------------------------------
// WinVerifyTrust classification and timestamp countersigners (pure, every platform)
// ---------------------------------------------------------------------------------------------

#define SX(v) ((int64_t)(int32_t)(uint32_t)(v))

static int classify_is(int64_t st, uint32_t le, int32_t want_status, int64_t want_code, int64_t want_stage) {
    int32_t status = 99;
    int64_t code = -1, stage = -1;
    pion_win_ops_classify_wvt(st, le, &status, &code, &stage);
    if (status != want_status || code != want_code || stage != want_stage) {
        fprintf(stderr, "classify(0x%08x, 0x%08x): status %d code %lld stage %lld\n", (unsigned)(uint32_t)st,
                (unsigned)le, status, (long long)code, (long long)stage);
        return 0;
    }
    return 1;
}

static void test_classify(void) {
    const uint32_t NOSIG = 0x800B0100u, FORM = 0x800B0003u, PROV = 0x800B0001u, FILE_ERR = 0x80092003u;
    const int V = PION_WIN_OPS_STAGE_VERIFY;
    CHECK(classify_is(0, 0, PION_WIN_OPS_OK, 0, 0));
    CHECK(classify_is(0, 2, PION_WIN_OPS_OK, 0, 0));
    // Unsigned: only the three TRUST_E_* reasons, the status given either sign-extended or not.
    CHECK(classify_is(SX(NOSIG), NOSIG, PION_WIN_OPS_E_NOT_SIGNED, SX(NOSIG), 0));
    CHECK(classify_is((int64_t)NOSIG, FORM, PION_WIN_OPS_E_NOT_SIGNED, SX(NOSIG), 0));
    CHECK(classify_is(SX(NOSIG), PROV, PION_WIN_OPS_E_NOT_SIGNED, SX(NOSIG), 0));
    // TRUST_E_NOSIGNATURE with a missing file (raw / HRESULT), other I/O errors, 0, unknown codes.
    CHECK(classify_is(SX(NOSIG), 2, PION_WIN_OPS_E_NOT_FOUND, 2, V));
    CHECK(classify_is(SX(NOSIG), 3, PION_WIN_OPS_E_NOT_FOUND, 3, V));
    CHECK(classify_is(SX(NOSIG), 0x80070002u, PION_WIN_OPS_E_NOT_FOUND, SX(0x80070002u), V));
    CHECK(classify_is(SX(NOSIG), 0x80070003u, PION_WIN_OPS_E_NOT_FOUND, SX(0x80070003u), V));
    CHECK(classify_is(SX(NOSIG), 5, PION_WIN_OPS_E_OS, 5, V));
    CHECK(classify_is(SX(NOSIG), 0x80070005u, PION_WIN_OPS_E_OS, SX(0x80070005u), V));
    CHECK(classify_is(SX(NOSIG), 0, PION_WIN_OPS_E_OS, SX(NOSIG), V));
    CHECK(classify_is(SX(NOSIG), 0x800B0111u, PION_WIN_OPS_E_OS, SX(0x800B0111u), V));
    CHECK(classify_is(SX(NOSIG), FILE_ERR, PION_WIN_OPS_E_OS, SX(FILE_ERR), V));
    // The status itself a Win32 error (HRESULT_FROM_WIN32 or raw).
    CHECK(classify_is(SX(0x80070002u), 0, PION_WIN_OPS_E_NOT_FOUND, SX(0x80070002u), V));
    CHECK(classify_is(SX(0x80070003u), 5, PION_WIN_OPS_E_NOT_FOUND, SX(0x80070003u), V));
    CHECK(classify_is(SX(0x80070005u), 0, PION_WIN_OPS_E_OS, SX(0x80070005u), V));
    CHECK(classify_is(SX(0x80070020u), 0, PION_WIN_OPS_E_OS, SX(0x80070020u), V)); // sharing violation
    CHECK(classify_is(2, 0, PION_WIN_OPS_E_NOT_FOUND, 2, V));
    CHECK(classify_is(5, 0, PION_WIN_OPS_E_OS, 5, V));
    // CRYPT_E_FILE_ERROR: missing (raw / HRESULT) vs any other reason.
    CHECK(classify_is(SX(FILE_ERR), 2, PION_WIN_OPS_E_NOT_FOUND, 2, V));
    CHECK(classify_is(SX(FILE_ERR), 0x80070003u, PION_WIN_OPS_E_NOT_FOUND, SX(0x80070003u), V));
    CHECK(classify_is(SX(FILE_ERR), 5, PION_WIN_OPS_E_OS, SX(FILE_ERR), V));
    CHECK(classify_is(SX(FILE_ERR), 0, PION_WIN_OPS_E_OS, SX(FILE_ERR), V));
    // Trust failures keep their exact status, whatever the last error says.
    CHECK(classify_is(SX(0x800B0111u), 0, PION_WIN_OPS_E_UNTRUSTED, SX(0x800B0111u), 0)); // explicit distrust
    CHECK(classify_is(SX(0x800B0101u), 2, PION_WIN_OPS_E_UNTRUSTED, SX(0x800B0101u), 0)); // expired
    CHECK(classify_is(SX(0x80096010u), 0, PION_WIN_OPS_E_UNTRUSTED, SX(0x80096010u), 0)); // bad digest
    CHECK(classify_is(SX(0x800B010Cu), 0, PION_WIN_OPS_E_UNTRUSTED, SX(0x800B010Cu), 0)); // revoked
    CHECK(classify_is(SX(0x80092013u), 0, PION_WIN_OPS_E_UNTRUSTED, SX(0x80092013u), 0)); // revocation offline
    CHECK(classify_is(SX(FORM), FORM, PION_WIN_OPS_E_UNTRUSTED, SX(FORM), 0)); // not NOSIGNATURE itself

    // Timestamp countersigners.
    const uint32_t TS = PION_WIN_OPS_SGNR_TYPE_TIMESTAMP;
    CHECK_EQ(TS, 0x10);
    CHECK_EQ(pion_win_ops_is_verified_timestamp(TS, 0, 1, 1), 1);
    CHECK_EQ(pion_win_ops_is_verified_timestamp(TS, 0, 3, 1), 1);
    CHECK_EQ(pion_win_ops_is_verified_timestamp(0, 0, 1, 1), 0);          // unknown type 0
    CHECK_EQ(pion_win_ops_is_verified_timestamp(TS | 1, 0, 1, 1), 0);     // other type bits
    CHECK_EQ(pion_win_ops_is_verified_timestamp(TS, 0x800B0101u, 1, 1), 0); // failed countersignature
    CHECK_EQ(pion_win_ops_is_verified_timestamp(TS, 0, 0, 1), 0);         // empty chain
    CHECK_EQ(pion_win_ops_is_verified_timestamp(TS, 0, 1, 0), 0);         // no chain array
}

// ---------------------------------------------------------------------------------------------
// v0.2.0: final paths, DOS devices, ACL policies (pure, every platform)
// ---------------------------------------------------------------------------------------------

static int local_is(const char *p, const char *want_drive) {
    char drive[4] = {'?', '?', '?', '?'};
    int32_t r = pion_win_ops_is_local_final_path((const uint8_t *)p, (int64_t)strlen(p), drive);
    if (want_drive == NULL) {
        return r == 0 && drive[0] == 0;
    }
    return r == 1 && strcmp(drive, want_drive) == 0;
}

static int net_is(const char *p, size_t n) {
    return pion_win_ops_is_network_dos_device((const uint8_t *)p, (int64_t)n);
}

#define NET(lit) net_is(lit, sizeof(lit) - 1)

static void test_paths(void) {
    CHECK(local_is("\\\\?\\C:\\Program Files\\x", "C:\\"));
    CHECK(local_is("\\\\?\\d:\\", "D:\\"));
    CHECK(local_is("\\\\?\\z:\\a\\b", "Z:\\"));
    CHECK(local_is("\\\\?\\UNC\\server\\share\\x", NULL));
    CHECK(local_is("\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdef}\\x", NULL));
    CHECK(local_is("\\\\?\\GLOBALROOT\\Device\\HarddiskVolume1\\x", NULL));
    CHECK(local_is("\\\\.\\C:\\x", NULL));
    CHECK(local_is("C:\\x", NULL));
    CHECK(local_is("\\\\?\\C:", NULL));      // no root separator
    CHECK(local_is("\\\\?\\1:\\x", NULL));   // not a letter
    CHECK(local_is("\\\\?\\\xC3\x89:\\x", NULL));
    CHECK(local_is("", NULL));
    CHECK(pion_win_ops_is_local_final_path((const uint8_t *)"\\\\?\\C:\\a\0b", 10, NULL) == 0); // inner NUL
    CHECK(pion_win_ops_is_local_final_path(NULL, 8, NULL) == 0);

    CHECK(NET("\\Device\\Mup\\;Z:000\\server\\share"));
    CHECK(NET("\\device\\mup"));
    CHECK(NET("\\Device\\LanmanRedirector\\;Y:0000000000012345\\srv\\s"));
    CHECK(NET("\\DEVICE\\WEBDAVREDIRECTOR\\;W:0\\host"));
    CHECK(NET("\\??\\UNC\\server\\share"));
    CHECK(NET("\\??\\unc\\server\\share"));
    CHECK(!NET("\\Device\\HarddiskVolume3"));
    CHECK(!NET("\\??\\C:\\subst")); // SUBST onto a local drive
    CHECK(!NET("\\Device\\MupX"));
    CHECK(!NET("\\Device\\Mu"));
    CHECK(!NET(""));
    // Multi-sz: only the first string counts.
    static const char multi[] = "\\Device\\HarddiskVolume3\0\\Device\\Mup\0";
    CHECK(!net_is(multi, sizeof multi - 1));
    static const char multi2[] = "\\Device\\Mup\\;Q:0\\s\\t\0\\Device\\HarddiskVolume3\0";
    CHECK(net_is(multi2, sizeof multi2 - 1));
}

// Volume GUID roots (`GetFinalPathNameByHandleW(VOLUME_NAME_GUID)`), pure.
static int vol_is(const char *p, size_t n, const char *want_root) {
    char root[64];
    memset(root, '?', sizeof root);
    int32_t r = pion_win_ops_extract_volume_guid_root((const uint8_t *)p, (int64_t)n, root);
    if (want_root == NULL) {
        return r == 0 && root[0] == 0;
    }
    return r == 1 && strlen(root) == PION_WIN_OPS_VOLUME_GUID_ROOT_LEN && strcmp(root, want_root) == 0;
}

#define VOL(lit, want) vol_is(lit, sizeof(lit) - 1, want)
#define GUID_ROOT "\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdef}\\"

static void test_volume_guid(void) {
    CHECK_EQ(sizeof(GUID_ROOT) - 1, PION_WIN_OPS_VOLUME_GUID_ROOT_LEN);
    CHECK(VOL(GUID_ROOT, GUID_ROOT));
    CHECK(VOL(GUID_ROOT "Program Files\\x.exe", GUID_ROOT));
    CHECK(VOL("\\\\?\\Volume{ABCDEF01-2345-6789-ABCD-EF0123456789}\\a", "\\\\?\\Volume{ABCDEF01-2345-6789-ABCD-EF0123456789}\\"));
    CHECK(VOL("\\\\?\\UNC\\server\\share\\x", NULL));
    CHECK(VOL("\\\\?\\C:\\Program Files\\x", NULL));
    CHECK(VOL("\\\\.\\Volume{01234567-89ab-cdef-0123-456789abcdef}\\", NULL));
    CHECK(VOL("\\\\?\\volume{01234567-89ab-cdef-0123-456789abcdef}\\", NULL)); // exact prefix
    CHECK(VOL("\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdef}", NULL));   // no root separator
    CHECK(VOL("\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdef}x", NULL));
    CHECK(VOL("\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdeg}\\", NULL)); // not hex
    CHECK(VOL("\\\\?\\Volume{0123456-789ab-cdef-0123-456789abcdef}\\", NULL)); // hyphen moved
    CHECK(VOL("\\\\?\\Volume{01234567-89ab-cdef-0123_456789abcdef}\\", NULL));
    CHECK(VOL("\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdef0}\\", NULL)); // too long
    CHECK(VOL("\\\\?\\Volume(01234567-89ab-cdef-0123-456789abcdef)\\", NULL));
    CHECK(VOL("\\\\?\\Volume{01234567-89ab-cdef-0123-456789abc\xC3\xA9}\\", NULL));
    CHECK(VOL("", NULL));
    static const char nul_inside[] = GUID_ROOT "a\0b";
    CHECK(vol_is(nul_inside, sizeof nul_inside - 1, NULL));
    static const char nul_root[] = "\\\\?\\Volume{01234567-89ab-cdef-0123-4567\0" "9abcdef}\\";
    CHECK(vol_is(nul_root, sizeof nul_root - 1, NULL));
    CHECK(pion_win_ops_extract_volume_guid_root(NULL, 60, NULL) == 0);
    CHECK(pion_win_ops_extract_volume_guid_root((const uint8_t *)GUID_ROOT, PION_WIN_OPS_VOLUME_GUID_ROOT_LEN, NULL) == 1);
    CHECK(pion_win_ops_extract_volume_guid_root((const uint8_t *)GUID_ROOT, -1, NULL) == 0);
    // Every single-byte corruption of the root is refused.
    for (size_t i = 0; i < PION_WIN_OPS_VOLUME_GUID_ROOT_LEN; i++) {
        char b[PION_WIN_OPS_VOLUME_GUID_ROOT_LEN];
        memcpy(b, GUID_ROOT, sizeof b);
        b[i] = 'z';
        CHECK(vol_is(b, sizeof b, NULL));
    }
}

// Raw REG_SZ data (pure).
static uint8_t *reg_bytes(const uint16_t *w, size_t units, size_t extra_nuls, size_t *cb) {
    *cb = (units + extra_nuls) * 2;
    uint8_t *b = calloc(*cb + 2, 1); // + 1 byte offset for the unaligned copy
    if (b == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < units; i++) {
        b[1 + 2 * i] = (uint8_t)(w[i] & 0xFF);
        b[2 + 2 * i] = (uint8_t)(w[i] >> 8);
    }
    return b;
}

static int reg_sz_is(const uint16_t *w, size_t units, size_t extra_nuls, const char *want, int32_t want_kind) {
    size_t cb = 0;
    uint8_t *b = reg_bytes(w, units, extra_nuls, &cb);
    if (b == NULL) {
        return 0;
    }
    int64_t len = -1;
    int32_t kind = 99;
    uint8_t *r = pion_win_ops_decode_reg_sz(b + 1, cb, &len, &kind); // odd address: unaligned
    free(b);
    if (want == NULL) {
        pion_win_ops_free(r);
        return r == NULL && kind == want_kind && len == 0;
    }
    int ok = r != NULL && kind == 0 && len == (int64_t)strlen(want) && memcmp(r, want, (size_t)len) == 0 && r[len] == 0;
    pion_win_ops_free(r);
    return ok;
}

static void test_decode_reg_sz(void) {
    static const uint16_t ab[] = {'a', 'b'};
    static const uint16_t inner[] = {'a', 0, 'b'};
    static const uint16_t lone[] = {'a', 0xD800, 'b'};
    static const uint16_t lone_end[] = {'a', 0xDC00};
    static const uint16_t pair[] = {0xD83D, 0xDE00, 0xE9};
    CHECK(reg_sz_is(NULL, 0, 0, "", 0));      // empty
    CHECK(reg_sz_is(NULL, 0, 1, "", 0));      // just the terminator
    CHECK(reg_sz_is(ab, 2, 1, "ab", 0));      // NUL-terminated
    CHECK(reg_sz_is(ab, 2, 0, "ab", 0));      // no terminator
    CHECK(reg_sz_is(ab, 2, 3, "ab", 0));      // several trailing NULs
    CHECK(reg_sz_is(pair, 3, 1, "\xF0\x9F\x98\x80\xC3\xA9", 0));
    CHECK(reg_sz_is(inner, 3, 1, NULL, PION_WIN_OPS_BAD_NUL));
    CHECK(reg_sz_is(lone, 3, 1, NULL, PION_WIN_OPS_BAD_UTF8));
    CHECK(reg_sz_is(lone_end, 2, 0, NULL, PION_WIN_OPS_BAD_UTF8));

    int64_t len = -1;
    int32_t kind = 99;
    static const uint8_t odd[] = {'a', 0, 'b', 0, 0};
    CHECK(pion_win_ops_decode_reg_sz(odd, sizeof odd, &len, &kind) == NULL);
    CHECK_EQ(kind, PION_WIN_OPS_BAD_FORMAT);
    static const uint8_t odd1[] = {'a'};
    CHECK(pion_win_ops_decode_reg_sz(odd1, 1, &len, &kind) == NULL);
    CHECK_EQ(kind, PION_WIN_OPS_BAD_FORMAT);
    CHECK(pion_win_ops_decode_reg_sz(NULL, 2, &len, &kind) == NULL);
    CHECK_EQ(kind, PION_WIN_OPS_BAD_FORMAT);
    uint8_t *e = pion_win_ops_decode_reg_sz(NULL, 0, &len, &kind);
    CHECK(e != NULL && len == 0 && kind == 0);
    pion_win_ops_free(e);

    // Size limits: at most MAX_REG_BYTES bytes, at most MAX_REG_BYTES / 2 - 1 units of text.
    const size_t max_units = PION_WIN_OPS_MAX_REG_BYTES / 2 - 1; // 524287
    CHECK_EQ(max_units, 524287);
    uint8_t *big = malloc(PION_WIN_OPS_MAX_REG_BYTES + 4);
    if (big != NULL) {
        for (size_t i = 0; i < (PION_WIN_OPS_MAX_REG_BYTES + 4) / 2; i++) {
            big[2 * i] = 'r';
            big[2 * i + 1] = 0;
        }
        // 524287 units + NUL = exactly 1 MiB: accepted.
        big[2 * max_units] = 0;
        big[2 * max_units + 1] = 0;
        uint8_t *r = pion_win_ops_decode_reg_sz(big, PION_WIN_OPS_MAX_REG_BYTES, &len, &kind);
        CHECK(r != NULL && len == (int64_t)max_units && kind == 0);
        pion_win_ops_free(r);
        // 524287 units, no NUL: accepted.
        r = pion_win_ops_decode_reg_sz(big, PION_WIN_OPS_MAX_REG_BYTES - 2, &len, &kind);
        CHECK(r != NULL && len == (int64_t)max_units && kind == 0);
        pion_win_ops_free(r);
        // 524288 units, no NUL (1 MiB): refused.
        big[2 * max_units] = 'r';
        r = pion_win_ops_decode_reg_sz(big, PION_WIN_OPS_MAX_REG_BYTES, &len, &kind);
        CHECK(r == NULL && kind == PION_WIN_OPS_BAD_TOO_LONG && len == 0);
        // More than 1 MiB: refused, even when only NULs follow.
        big[2 * max_units] = 0;
        r = pion_win_ops_decode_reg_sz(big, PION_WIN_OPS_MAX_REG_BYTES + 2, &len, &kind);
        CHECK(r == NULL && kind == PION_WIN_OPS_BAD_TOO_LONG);
        r = pion_win_ops_decode_reg_sz(big, PION_WIN_OPS_MAX_REG_BYTES + 1, &len, &kind);
        CHECK(r == NULL && kind == PION_WIN_OPS_BAD_TOO_LONG);
        free(big);
    }
}

#define TI "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464"
#define USERS "S-1-5-32-545"
#define AUTH_USERS "S-1-5-11"
#define EVERYONE "S-1-1-0"
#define CREATOR "S-1-3-0"
#define OI_CI 0x03u
#define IO 0x08u

static int32_t acl(const char *owner, const pion_win_ops_ace_info_t *aces, size_t n, int32_t policy) {
    return pion_win_ops_check_acl_policy(owner, aces, n, policy);
}

static void test_acl(void) {
    CHECK(pion_win_ops_is_admin_sid("S-1-5-18"));
    CHECK(pion_win_ops_is_admin_sid("s-1-5-32-544"));
    CHECK(pion_win_ops_is_admin_sid(TI));
    CHECK(!pion_win_ops_is_admin_sid(USERS));
    CHECK(!pion_win_ops_is_admin_sid("S-1-5-32-5440"));
    CHECK(!pion_win_ops_is_admin_sid("S-1-5-1"));
    CHECK(!pion_win_ops_is_admin_sid(""));
    CHECK(!pion_win_ops_is_admin_sid(NULL));

    const int32_t ADMIN = PION_WIN_OPS_POLICY_ADMIN_ONLY;
    const int32_t READ = PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC;
    const int32_t MANAGED = PION_WIN_OPS_POLICY_MANAGED_PARENT;
    const int32_t policies[3] = {ADMIN, READ, MANAGED};

    pion_win_ops_ace_info_t parent[] = {
        {"S-1-5-18", PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1F01FF},
        {"S-1-5-32-544", PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1F01FF},
        {AUTH_USERS, PION_WIN_OPS_ACE_ALLOWED, 0, 0x1200af},
        {CREATOR, PION_WIN_OPS_ACE_ALLOWED, OI_CI | IO, 0x1F01FF},
    };
    CHECK_EQ(acl("S-1-5-32-544", parent, 4, MANAGED), 0);
    parent[2].mask = 0x1200af | 0x40; // FILE_DELETE_CHILD
    CHECK_EQ(acl("S-1-5-32-544", parent, 4, MANAGED), PION_WIN_OPS_ACL_NON_ADMIN_MASK);
    parent[2].mask = 0x1200af | 0x10000; // DELETE
    CHECK_EQ(acl("S-1-5-32-544", parent, 4, MANAGED), PION_WIN_OPS_ACL_NON_ADMIN_MASK);

    // What `ensure_admin_only_dir` creates passes every policy.
    const pion_win_ops_ace_info_t admin_only[] = {
        {"S-1-5-18", PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1F01FF},
        {"S-1-5-32-544", PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1F01FF},
        {TI, PION_WIN_OPS_ACE_ALLOWED, 0, 0x1F01FF},
    };
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(acl("S-1-5-32-544", admin_only, 3, policies[i]), 0);
        CHECK_EQ(acl("S-1-5-18", admin_only, 3, policies[i]), 0);
        CHECK_EQ(acl(TI, admin_only, 3, policies[i]), 0);
        CHECK_EQ(acl("S-1-5-32-544", NULL, 0, policies[i]), 0); // an empty DACL grants nothing
        // Owner checks come first.
        CHECK_EQ(acl(USERS, admin_only, 3, policies[i]), PION_WIN_OPS_ACL_OWNER);
        CHECK_EQ(acl("S-1-5-21-1-2-3-1001", admin_only, 3, policies[i]), PION_WIN_OPS_ACL_OWNER);
        CHECK_EQ(acl(NULL, admin_only, 3, policies[i]), PION_WIN_OPS_ACL_OWNER);
        CHECK_EQ(acl("S-1-5-18", NULL, 2, policies[i]), PION_WIN_OPS_ACL_MALFORMED);
    }
    CHECK_EQ(acl("S-1-5-18", admin_only, 3, 3), PION_WIN_OPS_ACL_MALFORMED);
    CHECK_EQ(acl("S-1-5-18", admin_only, 3, -1), PION_WIN_OPS_ACL_MALFORMED);

    // Users: read & execute.
    const pion_win_ops_ace_info_t users_rx[] = {
        {"S-1-5-18", PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1F01FF},
        {USERS, PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1200A9},
    };
    CHECK_EQ(acl("S-1-5-32-544", users_rx, 2, ADMIN), PION_WIN_OPS_ACL_NON_ADMIN_MASK);
    CHECK_EQ(acl("S-1-5-32-544", users_rx, 2, READ), 0);
    CHECK_EQ(acl("S-1-5-32-544", users_rx, 2, MANAGED), 0);
    // Generic read / execute bits are inside both masks.
    const pion_win_ops_ace_info_t generic_rx[] = {{AUTH_USERS, PION_WIN_OPS_ACE_ALLOWED, OI_CI | IO, 0xA0000000u}};
    CHECK_EQ(acl("S-1-5-18", generic_rx, 1, READ), 0);
    CHECK_EQ(acl("S-1-5-18", generic_rx, 1, ADMIN), PION_WIN_OPS_ACL_NON_ADMIN_MASK); // inherit-only is not ignored
    CHECK_EQ(acl("S-1-5-18", generic_rx, 1, MANAGED), 0);
    // A zero mask grants nothing: allowed even with AdminOnly.
    const pion_win_ops_ace_info_t zero_mask[] = {{EVERYONE, PION_WIN_OPS_ACE_ALLOWED, 0, 0}};
    CHECK_EQ(acl("S-1-5-18", zero_mask, 1, ADMIN), 0);

    // Users with the standard ProgramData rights: create files / folders, write attributes.
    const pion_win_ops_ace_info_t program_data[] = {
        {"S-1-5-18", PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1F01FF},
        {"S-1-5-32-544", PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1F01FF},
        {CREATOR, PION_WIN_OPS_ACE_ALLOWED, OI_CI | IO, 0x10000000},
        {USERS, PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1200A9},
        {USERS, PION_WIN_OPS_ACE_ALLOWED, 0x02u, 0x100116}, // CI: add file / subdir, write EA / attrs
    };
    CHECK_EQ(acl("S-1-5-18", program_data, 5, MANAGED), 0);
    CHECK_EQ(acl("S-1-5-18", program_data, 5, READ), PION_WIN_OPS_ACL_NON_ADMIN_MASK);
    CHECK_EQ(acl("S-1-5-18", program_data, 5, ADMIN), PION_WIN_OPS_ACL_NON_ADMIN_MASK);

    // Every right ManagedParent must refuse, one at a time.
    static const uint32_t forbidden[] = {0x10000u /* DELETE */, 0x40u /* FILE_DELETE_CHILD */,
                                         0x40000u /* WRITE_DAC */, 0x80000u /* WRITE_OWNER */,
                                         0x40000000u /* GENERIC_WRITE */, 0x10000000u /* GENERIC_ALL */,
                                         0x1000000u /* ACCESS_SYSTEM_SECURITY */, 0x2000000u /* MAXIMUM_ALLOWED */};
    for (size_t i = 0; i < sizeof forbidden / sizeof forbidden[0]; i++) {
        pion_win_ops_ace_info_t one = {USERS, PION_WIN_OPS_ACE_ALLOWED, OI_CI, 0x1200A9u | forbidden[i]};
        CHECK_EQ(acl("S-1-5-18", &one, 1, MANAGED), PION_WIN_OPS_ACL_NON_ADMIN_MASK);
        CHECK_EQ(acl("S-1-5-18", &one, 1, READ), PION_WIN_OPS_ACL_NON_ADMIN_MASK);
        // Inherit-only: children only, so ManagedParent skips it (the others do not).
        one.flags = OI_CI | IO;
        CHECK_EQ(acl("S-1-5-18", &one, 1, MANAGED), 0);
        CHECK_EQ(acl("S-1-5-18", &one, 1, ADMIN), PION_WIN_OPS_ACL_NON_ADMIN_MASK);
    }
    // Every right outside the read & execute mask is refused by NonAdminReadExec.
    for (uint32_t bit = 0; bit < 32; bit++) {
        uint32_t m = 1u << bit;
        pion_win_ops_ace_info_t one = {EVERYONE, PION_WIN_OPS_ACE_ALLOWED, 0, m};
        CHECK_EQ(acl("S-1-5-18", &one, 1, READ), (m & PION_WIN_OPS_MASK_NON_ADMIN_READ_EXEC) ? 0 : PION_WIN_OPS_ACL_NON_ADMIN_MASK);
        CHECK_EQ(acl("S-1-5-18", &one, 1, MANAGED), (m & PION_WIN_OPS_MASK_MANAGED_PARENT) ? 0 : PION_WIN_OPS_ACL_NON_ADMIN_MASK);
        CHECK_EQ(acl("S-1-5-18", &one, 1, ADMIN), PION_WIN_OPS_ACL_NON_ADMIN_MASK);
    }

    // CREATOR OWNER under NonAdminReadExec: inherit-only only.
    pion_win_ops_ace_info_t co = {CREATOR, PION_WIN_OPS_ACE_ALLOWED, OI_CI | IO, 0x1F01FF};
    CHECK_EQ(acl("S-1-5-18", &co, 1, READ), 0);
    co.flags = OI_CI;
    CHECK_EQ(acl("S-1-5-18", &co, 1, READ), PION_WIN_OPS_ACL_CREATOR_OWNER);
    co.mask = 0x1200A9;
    CHECK_EQ(acl("S-1-5-18", &co, 1, READ), PION_WIN_OPS_ACL_CREATOR_OWNER);
    CHECK_EQ(acl("S-1-5-18", &co, 1, MANAGED), 0);  // an ordinary SID there, within the mask
    co.mask = 0x1F01FF;
    CHECK_EQ(acl("S-1-5-18", &co, 1, MANAGED), PION_WIN_OPS_ACL_NON_ADMIN_MASK);

    // Deny ACEs are skipped (even without a SID); other ACE types are refused.
    const pion_win_ops_ace_info_t deny[] = {
        {NULL, PION_WIN_OPS_ACE_DENIED, 0, 0xFFFFFFFFu},
        {EVERYONE, PION_WIN_OPS_ACE_DENIED, 0, 0x1F01FF},
        {"S-1-5-18", PION_WIN_OPS_ACE_ALLOWED, 0, 0x1F01FF},
    };
    CHECK_EQ(acl("S-1-5-18", deny, 3, ADMIN), 0);
    static const uint32_t bad_types[] = {2, 3, 4, 5, 6, 9, 11, 0x11, 0xFF};
    for (size_t i = 0; i < sizeof bad_types / sizeof bad_types[0]; i++) {
        pion_win_ops_ace_info_t one = {"S-1-5-18", bad_types[i], 0, 0};
        for (int k = 0; k < 3; k++) {
            CHECK_EQ(acl("S-1-5-18", &one, 1, policies[k]), PION_WIN_OPS_ACL_ACE_TYPE);
        }
    }
    // An allow ACE without a SID is malformed; a later bad ACE is still found.
    pion_win_ops_ace_info_t nosid = {NULL, PION_WIN_OPS_ACE_ALLOWED, 0, 0x1};
    CHECK_EQ(acl("S-1-5-18", &nosid, 1, ADMIN), PION_WIN_OPS_ACL_MALFORMED);
    const pion_win_ops_ace_info_t later[] = {
        {"S-1-5-18", PION_WIN_OPS_ACE_ALLOWED, 0, 0x1F01FF},
        {USERS, PION_WIN_OPS_ACE_ALLOWED, 0, 0x1200A9},
        {USERS, PION_WIN_OPS_ACE_ALLOWED, 0, 0x2},
    };
    CHECK_EQ(acl("S-1-5-18", later, 3, READ), PION_WIN_OPS_ACL_NON_ADMIN_MASK);
    CHECK_EQ(acl("S-1-5-18", later, 2, READ), 0);
}

// ---------------------------------------------------------------------------------------------
// v0.2.0 entry points: validation, then UNSUPPORTED off Windows
// ---------------------------------------------------------------------------------------------

#define TXT(s) (const uint8_t *)(s), (int64_t)(sizeof(s) - 1)

// As test_entry_points: calls that pass validation are compiled only off Windows.
static void test_v2_entry_points(void) {
    int64_t out[2] = {-1, -1};
    int64_t len = -1;
    int32_t st = 99;
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_is_admin(out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_shell_notify_assoc_changed(out), PION_WIN_OPS_E_UNSUPPORTED);
    for (int32_t f = 0; f < PION_WIN_OPS_FOLDER_COUNT; f++) {
        CHECK(pion_win_ops_known_folder(f, &len, &st, out) == NULL);
        CHECK_EQ(st, PION_WIN_OPS_E_UNSUPPORTED);
    }
#endif

    // Known folders.
    CHECK(pion_win_ops_known_folder(PION_WIN_OPS_FOLDER_COUNT, &len, &st, out) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE));
    CHECK(pion_win_ops_known_folder(-1, &len, &st, out) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_INVALID_INPUT);

    // Named mutexes: name validation (MAX_PATH UTF-16 code units).
    CHECK_EQ(pion_win_ops_mutex_try_acquire(TXT(""), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_NAME, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(pion_win_ops_mutex_try_acquire(TXT("Global\\a\0b"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_NAME, PION_WIN_OPS_BAD_NUL));
    CHECK_EQ(pion_win_ops_mutex_try_acquire(TXT("Local\\\xFF"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_NAME, PION_WIN_OPS_BAD_UTF8));
    {
        char name[PION_WIN_OPS_MAX_MUTEX_NAME + 1];
        memset(name, 'm', sizeof name);
        CHECK_EQ(pion_win_ops_mutex_try_acquire((const uint8_t *)name, PION_WIN_OPS_MAX_MUTEX_NAME + 1, out),
                 PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_NAME, PION_WIN_OPS_BAD_TOO_LONG));
#if !defined(_WIN32)
        CHECK_EQ(pion_win_ops_mutex_try_acquire((const uint8_t *)name, PION_WIN_OPS_MAX_MUTEX_NAME, out),
                 PION_WIN_OPS_E_UNSUPPORTED);
#endif
    }
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_mutex_try_acquire(TXT("Global\\pion-win-ops-test"), out), PION_WIN_OPS_E_UNSUPPORTED);
#endif
    // Never issued (slot 0 / an unissued generation): refused before any OS call.
    CHECK_EQ(pion_win_ops_mutex_release(1 | ((int64_t)MX_TEST_UNISSUED_GEN << 16), out), PION_WIN_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_win_ops_mutex_release(0, out), PION_WIN_OPS_E_BAD_HANDLE);

    // Path security.
#if !defined(_WIN32)
    for (int32_t p = 0; p < 3; p++) {
        CHECK_EQ(pion_win_ops_verify_path_security(TXT("C:\\ProgramData\\x"), 1, p, out), PION_WIN_OPS_E_UNSUPPORTED);
        CHECK_EQ(pion_win_ops_verify_path_security(TXT("C:\\ProgramData\\x\\f.exe"), 0, p, out), PION_WIN_OPS_E_UNSUPPORTED);
    }
#endif
    CHECK_EQ(pion_win_ops_verify_path_security(TXT(""), 1, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_PATH, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(pion_win_ops_verify_path_security(TXT("C:\\x"), 1, 3, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE));
    CHECK_EQ(pion_win_ops_ensure_admin_only_dir(TXT("C:\\\xED\xA0\x80"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_PATH, PION_WIN_OPS_BAD_UTF8));
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_ensure_admin_only_dir(TXT("C:\\ProgramData\\x"), out), PION_WIN_OPS_E_UNSUPPORTED);
#endif

    // MoveFileExW.
    CHECK_EQ(pion_win_ops_move_file_ex(TXT(""), TXT("b"), 0, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_SRC, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(pion_win_ops_move_file_ex(TXT("a"), TXT(""), 0, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_DST, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(pion_win_ops_move_file_ex(TXT("a"), TXT(""), 1, 1, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE));
    CHECK_EQ(pion_win_ops_move_file_ex(TXT("a"), TXT("b\0"), 0, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_DST, PION_WIN_OPS_BAD_NUL));
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_move_file_ex(TXT("a"), TXT(""), 0, 1, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_move_file_ex(TXT("a"), TXT("b"), 1, 1, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_move_file_ex(TXT("a"), TXT("b"), 1, 0, out), PION_WIN_OPS_E_UNSUPPORTED);
#endif

    // Registry.
    CHECK_EQ(pion_win_ops_reg_delete_tree(0, TXT(""), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_SUBKEY, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(pion_win_ops_reg_delete_tree(1, TXT("\\\\"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_SUBKEY, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(pion_win_ops_reg_delete_tree(2, TXT("Software\\X"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE));
    CHECK_EQ(pion_win_ops_reg_set_dword(0, TXT("Software\\X"), TXT("v"), -1, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_DATA, PION_WIN_OPS_BAD_RANGE));
    CHECK_EQ(pion_win_ops_reg_set_dword(0, TXT("Software\\X"), TXT("v"), 0x100000000LL, out), PION_WIN_OPS_E_INVALID_INPUT);
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_reg_delete_tree(1, TXT("Software\\X"), out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_reg_set_dword(0, TXT("Software\\X"), TXT("v"), 0xFFFFFFFFLL, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_reg_set_dword(0, TXT("Software\\X"), TXT(""), 0, out), PION_WIN_OPS_E_UNSUPPORTED);
#endif
    CHECK_EQ(pion_win_ops_reg_get_dword(1, TXT(""), TXT("v"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_SUBKEY, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(pion_win_ops_reg_get_dword(1, TXT("Software\\X"), TXT("v\0"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_VALUE, PION_WIN_OPS_BAD_NUL));
    CHECK_EQ(pion_win_ops_reg_set_string(1, TXT("Software\\X"), TXT("v"), TXT("\xC0\x80"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_DATA, PION_WIN_OPS_BAD_UTF8));
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_reg_get_dword(1, TXT("Software\\X"), TXT(""), out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_reg_set_string(1, TXT("Software\\X"), TXT("v"), TXT(""), out), PION_WIN_OPS_E_UNSUPPORTED);
#endif
    {
        // Values up to PION_WIN_OPS_MAX_REG_BYTES (terminator included) are written, not more.
        size_t n = PION_WIN_OPS_MAX_REG_BYTES / 2;
        uint8_t *big = malloc(n);
        if (big != NULL) {
            memset(big, 'v', n);
            CHECK_EQ(pion_win_ops_reg_set_string(1, TXT("Software\\X"), TXT("v"), big, (int64_t)n, out),
                     PION_WIN_OPS_E_INVALID_INPUT);
            CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_DATA, PION_WIN_OPS_BAD_TOO_LONG));
#if !defined(_WIN32)
            CHECK_EQ(pion_win_ops_reg_set_string(1, TXT("Software\\X"), TXT("v"), big, (int64_t)n - 1, out),
                     PION_WIN_OPS_E_UNSUPPORTED);
#endif
            free(big);
        }
    }
#if !defined(_WIN32)
    CHECK(pion_win_ops_reg_get_string(0, TXT("Software\\X"), TXT(""), &len, &st, out) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_UNSUPPORTED);
#endif
    CHECK(pion_win_ops_reg_get_string(5, TXT("Software\\X"), TXT(""), &len, &st, out) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_win_ops_reg_delete_value(0, TXT("Software\\X"), TXT("\xFF"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_VALUE, PION_WIN_OPS_BAD_UTF8));
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_reg_delete_value(0, TXT("Software\\X"), TXT(""), out), PION_WIN_OPS_E_UNSUPPORTED);
#endif

    // Waiting for a process.
    CHECK_EQ(pion_win_ops_wait_pid_exit_code(0, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE));
    CHECK_EQ(pion_win_ops_wait_pid_exit_code(-5, -1, out), PION_WIN_OPS_E_INVALID_INPUT);
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_wait_pid_exit_code(4, -1, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_wait_pid_exit_code(INT32_MAX, 0x1FFFFFFFFLL, out), PION_WIN_OPS_E_UNSUPPORTED);
#endif
    (void)len;
    (void)st;
}

// ---------------------------------------------------------------------------------------------
// v0.3.0 pure pieces: missing-file HRESULTs, ShellExecuteW results, the shortcut record
// ---------------------------------------------------------------------------------------------

static void test_missing_hr(void) {
    static const uint32_t yes[] = {2u, 3u, 0x80070002u, 0x80070003u, 0x80030002u, 0x80030003u};
    static const uint32_t no[] = {0u,          1u,          5u,          0x80070005u, 0x80030001u, 0x80030004u,
                                  0x80004005u, 0x00030002u, 0x80020002u, 0x8007000Eu, 0xC0030002u, 0x10002u};
    for (size_t i = 0; i < sizeof yes / sizeof yes[0]; i++) {
        CHECK_EQ(pion_win_ops_is_missing_hr(yes[i]), 1);
    }
    for (size_t i = 0; i < sizeof no / sizeof no[0]; i++) {
        CHECK_EQ(pion_win_ops_is_missing_hr(no[i]), 0);
    }
}

static int prop_is(uint32_t qi, int32_t has_store, uint32_t get, uint32_t vt, int32_t has_str, int32_t want,
                   int64_t want_code) {
    int64_t code = -99;
    return pion_win_ops_classify_prop_store_hr(qi, has_store, get, vt, has_str, &code) == want && code == want_code;
}

static void test_classify_prop_store(void) {
    const uint32_t vt_empty = 0, vt_i4 = 3, vt_bstr = 8, vt_lpstr = 30, vt_lpwstr = 31;
    // QueryInterface: only E_NOINTERFACE means "no property store".
    CHECK(prop_is(0x80004002u, 0, 0, 0, 0, PION_WIN_OPS_PROP_STORE_EMPTY, 0));
    CHECK(prop_is(0x8007000Eu, 0, 0, 0, 0, PION_WIN_OPS_E_NOMEM, (int64_t)(int32_t)0x8007000Eu));
    CHECK(prop_is(0x80004005u, 0, 0, 0, 0, PION_WIN_OPS_E_OS, (int64_t)(int32_t)0x80004005u));
    CHECK(prop_is(0x80070005u, 0, 0, 0, 0, PION_WIN_OPS_E_OS, (int64_t)(int32_t)0x80070005u));
    CHECK(prop_is(0x80004002u, 1, 0, vt_lpwstr, 1, PION_WIN_OPS_PROP_STORE_EMPTY, 0));
    // A success without an interface is E_FAIL; GetValue is never looked at.
    CHECK(prop_is(0, 0, 0, vt_lpwstr, 1, PION_WIN_OPS_E_OS, (int64_t)(int32_t)0x80004005u));
    CHECK(prop_is(1, 0, 0, vt_lpwstr, 1, PION_WIN_OPS_E_OS, (int64_t)(int32_t)0x80004005u));
    // GetValue failures are errors (E_NOINTERFACE included: only the QueryInterface may say "none").
    CHECK(prop_is(0, 1, 0x8007000Eu, vt_lpwstr, 1, PION_WIN_OPS_E_NOMEM, (int64_t)(int32_t)0x8007000Eu));
    CHECK(prop_is(0, 1, 0x80070008u, vt_empty, 0, PION_WIN_OPS_E_NOMEM, (int64_t)(int32_t)0x80070008u));
    CHECK(prop_is(0, 1, 0x80004005u, vt_empty, 0, PION_WIN_OPS_E_OS, (int64_t)(int32_t)0x80004005u));
    CHECK(prop_is(0, 1, 0x80004002u, vt_empty, 0, PION_WIN_OPS_E_OS, (int64_t)(int32_t)0x80004002u));
    CHECK(prop_is(0, 1, 0x80030002u, vt_empty, 0, PION_WIN_OPS_E_NOT_FOUND, (int64_t)(int32_t)0x80030002u));
    // Successful reads: only a VT_LPWSTR with a string is read; VT_EMPTY and other types are "".
    CHECK(prop_is(0, 1, 0, vt_lpwstr, 1, PION_WIN_OPS_PROP_STORE_READ, 0));
    CHECK(prop_is(0, 1, 1, vt_lpwstr, 1, PION_WIN_OPS_PROP_STORE_READ, 0)); // S_FALSE
    CHECK(prop_is(0, 1, 0, vt_lpwstr, 0, PION_WIN_OPS_PROP_STORE_EMPTY, 0));
    CHECK(prop_is(0, 1, 0, vt_empty, 0, PION_WIN_OPS_PROP_STORE_EMPTY, 0));
    CHECK(prop_is(0, 1, 0, vt_empty, 1, PION_WIN_OPS_PROP_STORE_EMPTY, 0));
    CHECK(prop_is(0, 1, 0, vt_i4, 1, PION_WIN_OPS_PROP_STORE_EMPTY, 0));
    CHECK(prop_is(0, 1, 0, vt_bstr, 1, PION_WIN_OPS_PROP_STORE_EMPTY, 0));
    CHECK(prop_is(0, 1, 0, vt_lpstr, 1, PION_WIN_OPS_PROP_STORE_EMPTY, 0));
    CHECK(prop_is(0, 1, 0, vt_lpwstr | 0x1000u, 1, PION_WIN_OPS_PROP_STORE_EMPTY, 0)); // VT_VECTOR
}

static int shell_is(int64_t rc, int32_t want_status, int64_t want_code) {
    int32_t st = 99;
    int64_t code = -99;
    pion_win_ops_classify_shell_execute(rc, &st, &code);
    return st == want_status && code == want_code;
}

static void test_classify_shell_execute(void) {
    CHECK(shell_is(33, PION_WIN_OPS_OK, 0));
    CHECK(shell_is(42, PION_WIN_OPS_OK, 0));
    CHECK(shell_is(INT64_MAX, PION_WIN_OPS_OK, 0));
    CHECK(shell_is(32, PION_WIN_OPS_E_OS, 32));
    CHECK(shell_is(2, PION_WIN_OPS_E_NOT_FOUND, 2));  // SE_ERR_FNF
    CHECK(shell_is(3, PION_WIN_OPS_E_NOT_FOUND, 3));  // SE_ERR_PNF
    CHECK(shell_is(8, PION_WIN_OPS_E_NOMEM, 8));      // SE_ERR_OOM
    CHECK(shell_is(5, PION_WIN_OPS_E_OS, 5));         // SE_ERR_ACCESSDENIED
    CHECK(shell_is(31, PION_WIN_OPS_E_OS, 31));       // SE_ERR_NOASSOC
    CHECK(shell_is(26, PION_WIN_OPS_E_OS, 26));       // SE_ERR_SHARE
    CHECK(shell_is(0, PION_WIN_OPS_E_OS, 0));         // out of resources
    CHECK(shell_is(-1, PION_WIN_OPS_E_OS, -1));
    CHECK(shell_is(INT64_MIN, PION_WIN_OPS_E_OS, INT64_MIN));
}

static const uint16_t L_TARGET[] = {'C', ':', '\\', 'A', 'p', 'p', '\\', 0xE9, '.', 'e', 'x', 'e'};
static const uint16_t L_ARGS[] = {'-', '-', 'x', ' ', '"', 'a', ' ', 'b', '"', ' ', 0xD83D, 0xDE00};
static const uint16_t L_AUMID[] = {'E', 'x', 'a', 'm', 'p', 'l', 'e', '.', 'A', 'p', 'p'};

// Packs, then walks the record with `pion_win_ops_tlv_next` and compares every entry.
static int shortcut_round_trip(int32_t icon) {
    const uint16_t *const f[6] = {L_TARGET, NULL, L_ARGS, L_TARGET, L_AUMID, NULL};
    const int64_t u[6] = {12, 0, 12, 12, 11, 0};
    static const char *const want[7] = {"C:\\App\\\xC3\xA9.exe", "", "--x \"a b\" \xF0\x9F\x98\x80",
                                        "C:\\App\\\xC3\xA9.exe", NULL, "Example.App", ""};
    int64_t len = 0, reason = -1;
    int32_t st = 99;
    uint8_t *rec = pion_win_ops_pack_shortcut(f, u, icon, &len, &st, &reason);
    if (rec == NULL || st != PION_WIN_OPS_OK || reason != 0) {
        free(rec);
        return 0;
    }
    int ok = 1;
    int64_t pos = 0;
    for (int i = 0; i < PION_WIN_OPS_LNK_TAG_COUNT && ok; i++) {
        int32_t tag = 0;
        const uint8_t *val = NULL;
        int64_t vlen = 0;
        ok = pion_win_ops_tlv_next(rec, len, &pos, &tag, &val, &vlen) == 1 && tag == i + 1;
        if (!ok) {
            break;
        }
        if (tag == PION_WIN_OPS_LNK_ICON_INDEX) {
            uint32_t v = (uint32_t)val[0] | (uint32_t)val[1] << 8 | (uint32_t)val[2] << 16 | (uint32_t)val[3] << 24;
            ok = vlen == 4 && (int32_t)v == icon;
        } else {
            ok = vlen == (int64_t)strlen(want[i]) && (vlen == 0 || memcmp(val, want[i], (size_t)vlen) == 0);
        }
    }
    int32_t tag = 0;
    const uint8_t *val = NULL;
    int64_t vlen = 0;
    ok = ok && pion_win_ops_tlv_next(rec, len, &pos, &tag, &val, &vlen) == 0 && pos == len;
    free(rec);
    return ok;
}

static int32_t pack_one_status(int idx, const uint16_t *w, int64_t units, int64_t *reason) {
    const uint16_t *f[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
    int64_t u[6] = {0, 0, 0, 0, 0, 0};
    f[idx] = w;
    u[idx] = units;
    int64_t len = -1;
    int32_t st = 99;
    uint8_t *rec = pion_win_ops_pack_shortcut(f, u, 0, &len, &st, reason);
    if (rec != NULL) {
        free(rec);
    } else {
        CHECK_EQ(len, 0);
    }
    return st;
}

static void test_pack_shortcut(void) {
    CHECK(shortcut_round_trip(0));
    CHECK(shortcut_round_trip(-3));
    CHECK(shortcut_round_trip(INT32_MIN));
    CHECK(shortcut_round_trip(INT32_MAX));
    {
        // All empty: 6 * 5 header bytes + the 9-byte icon entry.
        const uint16_t *const f[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
        const int64_t u[6] = {0, 0, 0, 0, 0, 0};
        int64_t len = 0, reason = 0;
        int32_t st = 99;
        uint8_t *rec = pion_win_ops_pack_shortcut(f, u, 7, &len, &st, &reason);
        CHECK(rec != NULL);
        CHECK_EQ(st, PION_WIN_OPS_OK);
        CHECK_EQ(len, 6 * 5 + 9);
        if (rec != NULL) {
            CHECK_EQ(rec[0], PION_WIN_OPS_LNK_TARGET);
            CHECK_EQ(rec[20], PION_WIN_OPS_LNK_ICON_INDEX);
            CHECK_EQ(rec[21], 4);
            CHECK_EQ(rec[25], 7);
            CHECK_EQ(rec[29], PION_WIN_OPS_LNK_AUMID);
            CHECK_EQ(rec[34], PION_WIN_OPS_LNK_DESCRIPTION);
        }
        free(rec);
    }
    // Refusals name FIELD_RECORD, for every field.
    static const uint16_t lone_hi[] = {'a', 0xD800};
    static const uint16_t lone_lo[] = {0xDC00, 'a'};
    static const uint16_t nul[] = {'a', 0, 'b'};
    for (int i = 0; i < 6; i++) {
        int64_t reason = 0;
        CHECK_EQ(pack_one_status(i, lone_hi, 2, &reason), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_UTF8));
        CHECK_EQ(pack_one_status(i, lone_lo, 2, &reason), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_UTF8));
        CHECK_EQ(pack_one_status(i, nul, 3, &reason), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_NUL));
        CHECK_EQ(pack_one_status(i, nul, -1, &reason), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_FORMAT));
        CHECK_EQ(pack_one_status(i, NULL, 1, &reason), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_FORMAT));
    }
    {
        // PION_WIN_OPS_MAX_UTF16 units of a three-byte character fit; one more unit does not.
        uint16_t *big = malloc((PION_WIN_OPS_MAX_UTF16 + 1) * sizeof(uint16_t));
        if (big != NULL) {
            for (int i = 0; i <= PION_WIN_OPS_MAX_UTF16; i++) {
                big[i] = 0x20AC;
            }
            int64_t reason = 0;
            CHECK_EQ(pack_one_status(2, big, PION_WIN_OPS_MAX_UTF16, &reason), PION_WIN_OPS_OK);
            CHECK_EQ(pack_one_status(2, big, PION_WIN_OPS_MAX_UTF16 + 1, &reason), PION_WIN_OPS_E_INVALID_INPUT);
            CHECK_EQ(reason, REASON(PION_WIN_OPS_FIELD_RECORD, PION_WIN_OPS_BAD_TOO_LONG));
            free(big);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// v0.3.0 entry points: validation, then UNSUPPORTED off Windows. Nothing that passes validation
// is compiled on Windows: no process is started, no shortcut written, no box shown.
// ---------------------------------------------------------------------------------------------

static int32_t mk_lnk(const char *lnk, size_t lnk_n, const char *target, size_t target_n, const char *opt,
                      size_t opt_n, int which, int64_t *out) {
    const uint8_t *e = (const uint8_t *)"";
    const uint8_t *o = (const uint8_t *)opt;
    return pion_win_ops_create_shortcut((const uint8_t *)lnk, (int64_t)lnk_n, (const uint8_t *)target,
                                        (int64_t)target_n, which == 0 ? o : e, which == 0 ? (int64_t)opt_n : 0,
                                        which == 1 ? o : e, which == 1 ? (int64_t)opt_n : 0, which == 2 ? o : e,
                                        which == 2 ? (int64_t)opt_n : 0, 0, which == 3 ? o : e,
                                        which == 3 ? (int64_t)opt_n : 0, which == 4 ? o : e,
                                        which == 4 ? (int64_t)opt_n : 0, out);
}

static void test_v3_entry_points(void) {
    int64_t out[3] = {-1, -1, -1};
    int64_t len = -1;
    int32_t st = 99;
#if !defined(_WIN32)
    CHECK(pion_win_ops_raw_command_line(&len, &st, out) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_UNSUPPORTED);
    CHECK(pion_win_ops_system_directory(&len, &st, out) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_set_default_dll_directories_system32(out), PION_WIN_OPS_E_UNSUPPORTED);
#endif

    // spawn_raw_cmdline: exe required, cmdline optional up to PION_WIN_OPS_MAX_CMDLINE units.
    CHECK_EQ(pion_win_ops_spawn_raw_cmdline(TXT(""), TXT("x"), 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_EXE, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(pion_win_ops_spawn_raw_cmdline(TXT("a\0.exe"), TXT(""), 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_EXE, PION_WIN_OPS_BAD_NUL));
    CHECK_EQ(pion_win_ops_spawn_raw_cmdline(TXT("a.exe"), TXT("a \xFF"), 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_CMDLINE, PION_WIN_OPS_BAD_UTF8));
    CHECK_EQ(pion_win_ops_spawn_raw_cmdline(TXT("a.exe"), TXT("a\0b"), 5, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_CMDLINE, PION_WIN_OPS_BAD_NUL));
    {
        uint8_t *big = malloc(PION_WIN_OPS_MAX_UTF16 + 1);
        if (big != NULL) {
            memset(big, 'c', PION_WIN_OPS_MAX_UTF16 + 1);
            CHECK_EQ(pion_win_ops_spawn_raw_cmdline(TXT("a.exe"), big, PION_WIN_OPS_MAX_CMDLINE + 1, 0, out),
                     PION_WIN_OPS_E_INVALID_INPUT);
            CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_CMDLINE, PION_WIN_OPS_BAD_TOO_LONG));
            CHECK_EQ(pion_win_ops_spawn_raw_cmdline(big, PION_WIN_OPS_MAX_UTF16 + 1, TXT(""), 0, out),
                     PION_WIN_OPS_E_INVALID_INPUT);
            CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_EXE, PION_WIN_OPS_BAD_TOO_LONG));
#if !defined(_WIN32)
            CHECK_EQ(pion_win_ops_spawn_raw_cmdline(TXT("a.exe"), big, PION_WIN_OPS_MAX_CMDLINE, 0, out),
                     PION_WIN_OPS_E_UNSUPPORTED);
            CHECK_EQ(pion_win_ops_spawn_raw_cmdline(big, PION_WIN_OPS_MAX_UTF16, TXT(""), -1, out),
                     PION_WIN_OPS_E_UNSUPPORTED);
#endif
            free(big);
        }
    }
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_spawn_raw_cmdline(TXT("C:\\a.exe"), TXT(""), 0, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_spawn_raw_cmdline(TXT("C:\\a.exe"), TXT("a \"b c\""), INT64_MAX, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_spawn_raw_cmdline(TXT("C:\\a.exe"), TXT("a"), INT64_MIN, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(out[0], 0);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(out[2], 0);
#endif

    // Shortcuts.
    CHECK_EQ(mk_lnk("", 0, "t", 1, "", 0, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_LNK_PATH, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(mk_lnk("a.lnk", 5, "", 0, "", 0, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_TARGET, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(mk_lnk("a\0.lnk", 6, "t", 1, "", 0, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_LNK_PATH, PION_WIN_OPS_BAD_NUL));
    CHECK_EQ(mk_lnk("a.lnk", 5, "t\xC0\x80", 3, "", 0, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_TARGET, PION_WIN_OPS_BAD_UTF8));
    static const int32_t opt_field[5] = {PION_WIN_OPS_FIELD_WORK_DIR, PION_WIN_OPS_FIELD_LNK_ARGS,
                                         PION_WIN_OPS_FIELD_ICON_PATH, PION_WIN_OPS_FIELD_AUMID,
                                         PION_WIN_OPS_FIELD_DESCRIPTION};
    for (int which = 0; which < 5; which++) {
        CHECK_EQ(mk_lnk("a.lnk", 5, "t", 1, "x\0", 2, which, out), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(out[0], REASON(opt_field[which], PION_WIN_OPS_BAD_NUL));
        CHECK_EQ(mk_lnk("a.lnk", 5, "t", 1, "\xED\xA0\x80", 3, which, out), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(out[0], REASON(opt_field[which], PION_WIN_OPS_BAD_UTF8));
#if !defined(_WIN32)
        CHECK_EQ(mk_lnk("C:\\a.lnk", 8, "C:\\t.exe", 8, "x y", 3, which, out), PION_WIN_OPS_E_UNSUPPORTED);
#endif
    }
#if !defined(_WIN32)
    CHECK_EQ(mk_lnk("a.lnk", 5, "t", 1, "", 0, 0, out), PION_WIN_OPS_E_UNSUPPORTED);
#endif
    CHECK(pion_win_ops_read_shortcut(TXT(""), &len, &st, out) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_LNK_PATH, PION_WIN_OPS_BAD_EMPTY));
    CHECK(pion_win_ops_read_shortcut(TXT("a\xF5.lnk"), &len, &st, out) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_LNK_PATH, PION_WIN_OPS_BAD_UTF8));
#if !defined(_WIN32)
    CHECK(pion_win_ops_read_shortcut(TXT("C:\\a.lnk"), &len, &st, out) == NULL);
    CHECK_EQ(st, PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(len, 0);
#endif

    // shell_open, message_box_error.
    CHECK_EQ(pion_win_ops_shell_open(TXT(""), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_TARGET, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(pion_win_ops_shell_open(TXT("https://example.com/\0"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_TARGET, PION_WIN_OPS_BAD_NUL));
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_shell_open(TXT("https://example.com/"), out), PION_WIN_OPS_E_UNSUPPORTED);
#endif
    CHECK_EQ(pion_win_ops_message_box_error(TXT("t\0"), TXT("b"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_TITLE, PION_WIN_OPS_BAD_NUL));
    CHECK_EQ(pion_win_ops_message_box_error(TXT("t"), TXT("\xE2\x82"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_BODY, PION_WIN_OPS_BAD_UTF8));
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_message_box_error(TXT(""), TXT(""), out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_message_box_error(TXT("Error"), TXT("Something failed \xE2\x82\xAC"), out),
             PION_WIN_OPS_E_UNSUPPORTED);
#endif
    (void)len;
    (void)st;
}

// v0.3.1: run_elevated_raw. Refusals (made before any OS call) run everywhere; every call that
// passes validation sits inside `#if !defined(_WIN32)`, so this never shows a UAC prompt.
static int32_t elevate_raw(const char *exe, int64_t exe_len, const char *params, int64_t params_len,
                           const char *dir, int64_t dir_len, int64_t *out) {
    out[0] = -1;
    out[1] = -1;
    return pion_win_ops_run_elevated_raw((const uint8_t *)exe, exe_len, (const uint8_t *)params, params_len,
                                         (const uint8_t *)dir, dir_len, -1, 0, out);
}

#define S(s) (s), (int64_t)(sizeof(s) - 1)

static void test_run_elevated_raw(void) {
    int64_t out[2] = {-1, -1};
    CHECK_EQ(elevate_raw(S(""), S("/S"), S(""), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_EXE, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(out[1], 0);
    CHECK_EQ(elevate_raw(S("set\0up.exe"), S(""), S(""), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_EXE, PION_WIN_OPS_BAD_NUL));
    CHECK_EQ(elevate_raw(S("setup.exe"), S("/S\0/D=x"), S(""), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_PARAMETERS, PION_WIN_OPS_BAD_NUL));
    CHECK_EQ(elevate_raw(S("setup.exe"), S("/S \xC0\x80"), S(""), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_PARAMETERS, PION_WIN_OPS_BAD_UTF8));
    CHECK_EQ(elevate_raw(S("setup.exe"), S("\xED\xA0\x80"), S(""), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_PARAMETERS, PION_WIN_OPS_BAD_UTF8));
    CHECK_EQ(elevate_raw(S("setup.exe"), S("/S"), S("C:\\\0"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_DIR, PION_WIN_OPS_BAD_NUL));
    // Order: exe, then parameters, then dir.
    CHECK_EQ(elevate_raw(S(""), S("\0"), S("\0"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_EXE, PION_WIN_OPS_BAD_EMPTY));
    CHECK_EQ(elevate_raw(S("setup.exe"), S("\0"), S("\0"), out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_PARAMETERS, PION_WIN_OPS_BAD_NUL));
    {
        // 32767 units: ASCII, and 16383 surrogate pairs + 1 (both one unit over MAX_CMDLINE).
        size_t cap = 4 * (size_t)PION_WIN_OPS_MAX_UTF16 + 8;
        char *big = malloc(cap);
        if (big != NULL) {
            memset(big, 'p', PION_WIN_OPS_MAX_UTF16 + 1);
            CHECK_EQ(elevate_raw(S("setup.exe"), big, PION_WIN_OPS_MAX_CMDLINE + 1, S(""), out),
                     PION_WIN_OPS_E_INVALID_INPUT);
            CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_PARAMETERS, PION_WIN_OPS_BAD_TOO_LONG));
            CHECK_EQ(elevate_raw(big, PION_WIN_OPS_MAX_UTF16 + 1, S(""), S(""), out), PION_WIN_OPS_E_INVALID_INPUT);
            CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_EXE, PION_WIN_OPS_BAD_TOO_LONG));
            CHECK_EQ(elevate_raw(S("setup.exe"), S(""), big, PION_WIN_OPS_MAX_UTF16 + 1, out),
                     PION_WIN_OPS_E_INVALID_INPUT);
            CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_DIR, PION_WIN_OPS_BAD_TOO_LONG));
            int64_t n = 0;
            for (int i = 0; i < PION_WIN_OPS_MAX_CMDLINE / 2; i++) {
                memcpy(big + n, "\xF0\x9F\x98\x80", 4); // U+1F600: 2 UTF-16 units
                n += 4;
            }
            big[n] = 'x';
            CHECK_EQ(elevate_raw(S("setup.exe"), big, n + 1, S(""), out), PION_WIN_OPS_E_INVALID_INPUT);
            CHECK_EQ(out[0], REASON(PION_WIN_OPS_FIELD_PARAMETERS, PION_WIN_OPS_BAD_TOO_LONG));
#if !defined(_WIN32)
            // Exactly MAX_CMDLINE units passes validation.
            CHECK_EQ(elevate_raw(S("setup.exe"), big, n, S(""), out), PION_WIN_OPS_E_UNSUPPORTED);
            memset(big, 'p', PION_WIN_OPS_MAX_CMDLINE);
            CHECK_EQ(elevate_raw(S("setup.exe"), big, PION_WIN_OPS_MAX_CMDLINE, S(""), out),
                     PION_WIN_OPS_E_UNSUPPORTED);
            CHECK_EQ(out[0], 0);
            CHECK_EQ(out[1], 0);
#endif
            free(big);
        }
    }
#if !defined(_WIN32)
    CHECK_EQ(elevate_raw(S("setup.exe"), S(""), S(""), out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(out[0], 0);
    CHECK_EQ(out[1], 0);
    CHECK_EQ(elevate_raw(S("C:\\Temp\\setup.exe"),
                         S("/S \"/LOG=C:\\Temp\\install log.txt\" /D=C:\\Program Files\\Example _?=C:\\tmp"),
                         S("C:\\Temp"), out),
             PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_run_elevated_raw((const uint8_t *)"a", 1, NULL, 0, NULL, 0, INT64_MAX, 1, out),
             PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_run_elevated_raw((const uint8_t *)"a", 1, (const uint8_t *)"\"\\\"", 3, NULL, 0, 0, 0, out),
             PION_WIN_OPS_E_UNSUPPORTED);
#endif
}

#undef S

// ---------------------------------------------------------------------------------------------
// Named mutex handle table (PION_WIN_OPS_TESTING hooks: fake OS handles, explicit thread ids)
// ---------------------------------------------------------------------------------------------

#define MX_MAX_GEN_T (((uint64_t)1u << 47) - 1u)

static uint32_t slot_of(int64_t h) {
    return (uint32_t)(((uint64_t)h & 0xFFFFu) - 1u);
}

static uint64_t gen_of(int64_t h) {
    return (uint64_t)h >> 16;
}

typedef struct {
    int64_t handle;
    uint64_t tid;
    volatile int started;
    volatile int done;
    int32_t status;
    uintptr_t os;
} releaser_t;

static void *releaser(void *arg) {
    releaser_t *r = arg;
    __atomic_store_n(&r->started, 1, __ATOMIC_SEQ_CST);
    r->status = pion_win_ops_test_mutex_release(r->handle, r->tid, &r->os);
    __atomic_store_n(&r->done, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

static void test_mutex_table(void) {
    uintptr_t os = 0;
    // Register / wrong thread / release / double release.
    int64_t h = pion_win_ops_test_mutex_register(0x1234, 7);
    CHECK(h > 0);
    CHECK_EQ(pion_win_ops_test_mutex_release(h, 8, &os), PION_WIN_OPS_E_WRONG_THREAD);
    CHECK_EQ(os, 0);
    CHECK_EQ(pion_win_ops_test_mutex_pin(h), PION_WIN_OPS_OK); // still live: not marked closing
    pion_win_ops_test_mutex_unpin(h);
    CHECK_EQ(pion_win_ops_test_mutex_release(h, 7, &os), PION_WIN_OPS_OK);
    CHECK_EQ(os, 0x1234);
    CHECK_EQ(pion_win_ops_test_mutex_release(h, 7, &os), PION_WIN_OPS_E_BAD_HANDLE);
    CHECK_EQ(os, 0);
    CHECK_EQ(pion_win_ops_test_mutex_pin(h), PION_WIN_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_win_ops_test_mutex_release(h, 8, &os), PION_WIN_OPS_E_BAD_HANDLE); // stale beats wrong thread

    // Forged handles.
    int64_t h2 = pion_win_ops_test_mutex_register(0x5678, 1);
    CHECK(h2 > 0);
    const int64_t forged[] = {0, -1, INT64_MIN, (int64_t)(gen_of(h2) << 16), // slot 0 (raw)
                              (int64_t)((gen_of(h2) + 1) << 16 | (slot_of(h2) + 1)),
                              (int64_t)((gen_of(h2) - 1) << 16 | (slot_of(h2) + 1)),
                              (int64_t)(gen_of(h2) << 16 | (PION_WIN_OPS_MUTEX_SLOTS_FOR_TESTS + 1)),
                              (int64_t)(gen_of(h2) << 16 | 0xFFFF), (int64_t)((MX_MAX_GEN_T + 1) << 16 | 1),
                              h2 ^ 0x10000};
    for (size_t i = 0; i < sizeof forged / sizeof forged[0]; i++) {
        CHECK_EQ(pion_win_ops_test_mutex_release(forged[i], 1, &os), PION_WIN_OPS_E_BAD_HANDLE);
        CHECK_EQ(pion_win_ops_test_mutex_pin(forged[i]), PION_WIN_OPS_E_BAD_HANDLE);
    }
    // Slot reuse: the freed slot comes back with the next generation, the old handle stays dead.
    uint32_t s2 = slot_of(h2);
    CHECK_EQ(pion_win_ops_test_mutex_release(h2, 1, &os), PION_WIN_OPS_OK);
    CHECK_EQ(os, 0x5678);
    int64_t h3 = pion_win_ops_test_mutex_register(0x9ABC, 2);
    CHECK_EQ(slot_of(h3), s2);
    CHECK_EQ(gen_of(h3), gen_of(h2) + 1);
    CHECK_EQ(pion_win_ops_test_mutex_release(h2, 1, &os), PION_WIN_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_win_ops_test_mutex_release(h3, 2, &os), PION_WIN_OPS_OK);

    // A release waits for pins to drain; the slot refuses new pins once closing.
    int64_t h4 = pion_win_ops_test_mutex_register(0xDEAD, 42);
    CHECK_EQ(pion_win_ops_test_mutex_pin(h4), PION_WIN_OPS_OK);
    CHECK_EQ(pion_win_ops_test_mutex_pin(h4), PION_WIN_OPS_OK);
    releaser_t r = {h4, 42, 0, 0, 99, 0};
    pthread_t th;
    CHECK_EQ(pthread_create(&th, NULL, releaser, &r), 0);
    // Once `closing` is set no pin succeeds; until both pins are dropped the release cannot finish.
    for (;;) {
        if (pion_win_ops_test_mutex_pin(h4) != PION_WIN_OPS_OK) {
            break;
        }
        pion_win_ops_test_mutex_unpin(h4);
    }
    CHECK_EQ(__atomic_load_n(&r.done, __ATOMIC_SEQ_CST), 0);
    pion_win_ops_test_mutex_unpin(h4);
    CHECK_EQ(__atomic_load_n(&r.done, __ATOMIC_SEQ_CST), 0);
    pion_win_ops_test_mutex_unpin(h4);
    pthread_join(th, NULL);
    CHECK_EQ(r.status, PION_WIN_OPS_OK);
    CHECK_EQ(r.os, 0xDEAD);
    CHECK_EQ(pion_win_ops_test_mutex_release(h4, 42, &os), PION_WIN_OPS_E_BAD_HANDLE);

    // Retirement: a slot whose generation is exhausted is never reused.
    int64_t h5 = pion_win_ops_test_mutex_register(1, 1);
    uint32_t s5 = slot_of(h5);
    CHECK_EQ(pion_win_ops_test_mutex_set_slot_gen(s5, 5), -1); // in use
    CHECK_EQ(pion_win_ops_test_mutex_release(h5, 1, &os), PION_WIN_OPS_OK);
    CHECK_EQ(pion_win_ops_test_mutex_set_slot_gen(s5, MX_MAX_GEN_T - 1), 0);
    CHECK_EQ(pion_win_ops_test_mutex_set_slot_gen(s5, MX_MAX_GEN_T), -1);
    int64_t h6 = pion_win_ops_test_mutex_register(2, 1);
    CHECK_EQ(slot_of(h6), s5);
    CHECK(gen_of(h6) == MX_MAX_GEN_T);
    CHECK(h6 > 0);
    CHECK_EQ(pion_win_ops_test_mutex_release(h6, 1, &os), PION_WIN_OPS_OK);
    int64_t h7 = pion_win_ops_test_mutex_register(3, 1);
    CHECK(h7 > 0 && slot_of(h7) != s5);
    CHECK_EQ(pion_win_ops_test_mutex_release(h6, 1, &os), PION_WIN_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_win_ops_test_mutex_release(h7, 1, &os), PION_WIN_OPS_OK);

    // A full table answers 0, and every handle still releases.
    int64_t *all = calloc(PION_WIN_OPS_MUTEX_SLOTS_FOR_TESTS, sizeof *all);
    if (all != NULL) {
        uint32_t n = 0;
        for (; n < PION_WIN_OPS_MUTEX_SLOTS_FOR_TESTS; n++) {
            all[n] = pion_win_ops_test_mutex_register(100 + n, 9);
            if (all[n] == 0) {
                break;
            }
        }
        CHECK_EQ(n, PION_WIN_OPS_MUTEX_SLOTS_FOR_TESTS - 1); // one slot retired above
        CHECK_EQ(pion_win_ops_test_mutex_register(1, 9), 0);
        for (uint32_t i = 0; i < n; i++) {
            CHECK_EQ(pion_win_ops_test_mutex_release(all[i], 9, &os), PION_WIN_OPS_OK);
            CHECK_EQ(os, 100 + i);
        }
        free(all);
    }
}

// Owner threads that end without releasing (fake thread tokens = thread ids, marked dead).
static void counters(uint64_t c[3]) {
    pion_win_ops_test_mutex_counters(c);
}

static void test_mutex_dead_owner(void) {
    uintptr_t os = 0;
    uint64_t c0[3], c1[3];
    CHECK_EQ(pion_win_ops_test_mutex_set_thread_dead(4096, 1), -1);

    // A live owner releases normally: one ReleaseMutex, both handles closed.
    counters(c0);
    int64_t h = pion_win_ops_test_mutex_register(0xA3, 2003);
    CHECK_EQ(pion_win_ops_test_mutex_release(h, 2003, &os), PION_WIN_OPS_OK);
    CHECK_EQ(os, 0xA3);
    counters(c1);
    CHECK_EQ(c1[0] - c0[0], 1);
    CHECK_EQ(c1[1] - c0[1], 1);
    CHECK_EQ(c1[2] - c0[2], 1);

    // The owner ended: a release from the same thread id is refused, the slot is reclaimed with
    // both handles closed and no ReleaseMutex; nothing is left for a second release.
    counters(c0);
    h = pion_win_ops_test_mutex_register(0xA1, 2000);
    uint32_t s = slot_of(h);
    CHECK_EQ(pion_win_ops_test_mutex_set_thread_dead(2000, 1), 0);
    CHECK_EQ(pion_win_ops_test_mutex_release(h, 2000, &os), PION_WIN_OPS_E_BAD_HANDLE);
    CHECK_EQ(os, 0);
    counters(c1);
    CHECK_EQ(c1[0] - c0[0], 0);
    CHECK_EQ(c1[1] - c0[1], 1);
    CHECK_EQ(c1[2] - c0[2], 1);
    CHECK_EQ(pion_win_ops_test_mutex_release(h, 2000, &os), PION_WIN_OPS_E_BAD_HANDLE);
    CHECK_EQ(pion_win_ops_test_mutex_pin(h), PION_WIN_OPS_E_BAD_HANDLE);
    counters(c0);
    CHECK_EQ(c0[1], c1[1]);
    int64_t again = pion_win_ops_test_mutex_register(0xA4, 2004);
    CHECK_EQ(slot_of(again), s); // the slot is free again, next generation
    CHECK_EQ(gen_of(again), gen_of(h) + 1);
    CHECK_EQ(pion_win_ops_test_mutex_release(again, 2004, &os), PION_WIN_OPS_OK);

    // Another thread is refused while the owner lives, and reclaims (still no release) once it
    // has ended: its id can no longer match anything.
    h = pion_win_ops_test_mutex_register(0xA2, 2001);
    CHECK_EQ(pion_win_ops_test_mutex_release(h, 2002, &os), PION_WIN_OPS_E_WRONG_THREAD);
    CHECK_EQ(pion_win_ops_test_mutex_set_thread_dead(2001, 1), 0);
    counters(c0);
    CHECK_EQ(pion_win_ops_test_mutex_release(h, 2002, &os), PION_WIN_OPS_E_BAD_HANDLE);
    counters(c1);
    CHECK_EQ(c1[0] - c0[0], 0);
    CHECK_EQ(c1[1] - c0[1], 1);
    CHECK_EQ(c1[2] - c0[2], 1);

    // A dead owner's release waits for in-flight pins like any other.
    CHECK_EQ(pion_win_ops_test_mutex_set_thread_dead(2005, 1), 0);
    h = pion_win_ops_test_mutex_register(0xA5, 2005);
    CHECK_EQ(pion_win_ops_test_mutex_pin(h), PION_WIN_OPS_OK);
    releaser_t r = {h, 2005, 0, 0, 99, 0};
    pthread_t th;
    CHECK_EQ(pthread_create(&th, NULL, releaser, &r), 0);
    for (;;) {
        if (pion_win_ops_test_mutex_pin(h) != PION_WIN_OPS_OK) {
            break;
        }
        pion_win_ops_test_mutex_unpin(h);
    }
    CHECK_EQ(__atomic_load_n(&r.done, __ATOMIC_SEQ_CST), 0);
    pion_win_ops_test_mutex_unpin(h);
    pthread_join(th, NULL);
    CHECK_EQ(r.status, PION_WIN_OPS_E_BAD_HANDLE);
    CHECK_EQ(r.os, 0);

    // Far more registrations than slots by threads that end without releasing: a full table is
    // swept, so none fails, and every slot is closed exactly once, never released.
    enum { DEAD_REGS = 3 * 1024 };
    for (uint64_t t = 2100; t < 2200; t++) {
        CHECK_EQ(pion_win_ops_test_mutex_set_thread_dead(t, 1), 0);
    }
    int64_t *hs = calloc(DEAD_REGS, sizeof *hs);
    if (hs != NULL) {
        counters(c0);
        int fails = 0;
        for (int i = 0; i < DEAD_REGS; i++) {
            hs[i] = pion_win_ops_test_mutex_register((uintptr_t)(0x10000 + i), 2100u + (uint64_t)(i % 100));
            fails += hs[i] <= 0;
        }
        CHECK_EQ(fails, 0);
        counters(c1);
        CHECK(c1[1] - c0[1] >= (uint64_t)(DEAD_REGS - PION_WIN_OPS_MUTEX_SLOTS_FOR_TESTS));
        // A live registration also still finds room, and releases normally.
        int64_t live = pion_win_ops_test_mutex_register(0xB0, 2003);
        CHECK(live > 0);
        CHECK_EQ(pion_win_ops_test_mutex_release(live, 2003, &os), PION_WIN_OPS_OK);
        // Releasing every handle: the ones still in the table are reclaimed now, the rest are stale.
        for (int i = 0; i < DEAD_REGS; i++) {
            CHECK_EQ(pion_win_ops_test_mutex_release(hs[i], 2100u + (uint64_t)(i % 100), &os), PION_WIN_OPS_E_BAD_HANDLE);
        }
        counters(c1);
        CHECK_EQ(c1[0] - c0[0], 1); // only the live one
        CHECK_EQ(c1[1] - c0[1], DEAD_REGS + 1);
        CHECK_EQ(c1[2] - c0[2], DEAD_REGS + 1);
        free(hs);
    }
}

// Threads: each owner registers, publishes its handle, pokes the other owners' handles (pin /
// unpin, release as the wrong thread: never OK) and releases its own (always OK, exactly its OS
// handle). Each iteration also abandons one registration made by an ended thread, so full-table
// sweeps race with the other owners.
#define MX_THREADS 8
#define MX_ITERS 2000

static int64_t g_published[MX_THREADS];

static void *mx_worker(void *arg) {
    int id = (int)(intptr_t)arg;
    uint64_t tid = 1000u + (uint64_t)id;
    long failures = 0;
    for (int it = 0; it < MX_ITERS; it++) {
        uintptr_t mine = ((uintptr_t)id << 24) | (uintptr_t)(it + 1);
        int64_t h = pion_win_ops_test_mutex_register(mine, tid);
        if (h <= 0) {
            failures++;
            continue;
        }
        __atomic_store_n(&g_published[id], h, __ATOMIC_SEQ_CST);
        for (int k = 1; k < MX_THREADS; k++) {
            int other = (id + k) % MX_THREADS;
            int64_t oh = __atomic_load_n(&g_published[other], __ATOMIC_SEQ_CST);
            if (oh == 0) {
                continue;
            }
            if (pion_win_ops_test_mutex_pin(oh) == PION_WIN_OPS_OK) {
                pion_win_ops_test_mutex_unpin(oh);
            }
            uintptr_t got = 0;
            int32_t st = pion_win_ops_test_mutex_release(oh, tid, &got);
            if (st != PION_WIN_OPS_E_WRONG_THREAD && st != PION_WIN_OPS_E_BAD_HANDLE) {
                failures++;
            }
        }
        if (pion_win_ops_test_mutex_register((uintptr_t)0xDEAD0000u + (uintptr_t)it, 2300u + (uint64_t)id) <= 0) {
            failures++;
        }
        __atomic_store_n(&g_published[id], 0, __ATOMIC_SEQ_CST);
        uintptr_t got = 0;
        if (pion_win_ops_test_mutex_release(h, tid, &got) != PION_WIN_OPS_OK || got != mine) {
            failures++;
        }
        if (pion_win_ops_test_mutex_release(h, tid, &got) != PION_WIN_OPS_E_BAD_HANDLE) {
            failures++;
        }
    }
    return (void *)(intptr_t)failures;
}

static void test_mutex_threads(void) {
    for (uint64_t t = 2300; t < 2300 + MX_THREADS; t++) {
        CHECK_EQ(pion_win_ops_test_mutex_set_thread_dead(t, 1), 0);
    }
    pthread_t th[MX_THREADS];
    for (int i = 0; i < MX_THREADS; i++) {
        CHECK_EQ(pthread_create(&th[i], NULL, mx_worker, (void *)(intptr_t)i), 0);
    }
    long failures = 0;
    for (int i = 0; i < MX_THREADS; i++) {
        void *r = NULL;
        pthread_join(th[i], &r);
        failures += (long)(intptr_t)r;
    }
    CHECK_EQ(failures, 0);
}

// ---------------------------------------------------------------------------------------------
// Threads: every pure function at once, compared with single-threaded results.
// ---------------------------------------------------------------------------------------------

#define THREADS 8
#define ITERS 300

static void *worker(void *arg) {
    int id = (int)(intptr_t)arg;
    long failures = 0;
    for (int it = 0; it < ITERS; it++) {
        uint8_t data[97];
        for (size_t i = 0; i < sizeof data; i++) {
            data[i] = (uint8_t)(i * 7 + 3);
        }
        if (!sha256_is(data, 64, "39e3d7b6b5d075d37d053ad89b24b41bef4f3c29760c84447cab3f3be1882241") ||
            !sha1_is(data, 64, "bede92be29c3874e1b54ddc77988d606fc857a8e")) {
            failures++;
        }
        if (!signer_round_trip()) {
            failures++;
        }
        if (!shortcut_round_trip(it - id) || !shell_is(2, PION_WIN_OPS_E_NOT_FOUND, 2) ||
            !pion_win_ops_is_missing_hr(0x80030003u)) {
            failures++;
        }
        const char *a[] = {"x", "y z", "a\\\"b", "end\\"};
        if (!quote_is(a, 4, "x \"y z\" \"a\\\\\\\"b\" end\\")) {
            failures++;
        }
        static const uint16_t w_mix[] = {0x61, 0xE9, 0xD83D, 0xDE00};
        if (!to8_is(w_mix, 4, "a\xC3\xA9\xF0\x9F\x98\x80", 7) || to16_kind("\xED\xA0\x80", 3) != PION_WIN_OPS_BAD_UTF8) {
            failures++;
        }
        int64_t code;
#if !defined(_WIN32)
        int valid = (it + id) % 2;
#else
        int valid = 0; // never a real WinVerifyTrust call from this test
        (void)id;
#endif
        if (verify(valid ? "C:\\x.exe" : "", valid ? 8 : 0, &code) == PION_WIN_OPS_OK) {
            failures++;
        }
    }
    return (void *)(intptr_t)failures;
}

static void test_threads(void) {
    pthread_t th[THREADS];
    for (int i = 0; i < THREADS; i++) {
        CHECK_EQ(pthread_create(&th[i], NULL, worker, (void *)(intptr_t)i), 0);
    }
    long failures = 0;
    for (int i = 0; i < THREADS; i++) {
        void *r = NULL;
        pthread_join(th[i], &r);
        failures += (long)(intptr_t)r;
    }
    CHECK_EQ(failures, 0);
}

static void test_service_inputs(void) {
    int64_t out[4];
    const uint8_t n[] = "svc";
    const uint8_t bad[] = "s/x";
    CHECK_EQ(pion_win_ops_check_service_name(n, 3), 0);
    CHECK_EQ(pion_win_ops_check_service_name(NULL, 0), PION_WIN_OPS_BAD_EMPTY);
    CHECK_EQ(pion_win_ops_check_service_name((const uint8_t *)"\\", 1), PION_WIN_OPS_BAD_FORMAT);
    CHECK_EQ(pion_win_ops_service_delete(bad, 3, -1, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_win_ops_service_start_and_wait(bad, 3, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_win_ops_service_query_status(bad, 3, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_win_ops_service_session_start(bad, 3, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_win_ops_service_install_or_update(n, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, 1, out),
             PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_win_ops_ensure_managed_parent_dir(NULL, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(pion_win_ops_grant_app_container_read_exec(NULL, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], PION_WIN_OPS_FIELD_PATH * 16 + PION_WIN_OPS_BAD_EMPTY);
    const uint8_t nul_p[] = {'C', ':', '\\', 0, 'a'};
    CHECK_EQ(pion_win_ops_grant_app_container_read_exec(nul_p, (int64_t)sizeof nul_p, out),
             PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], PION_WIN_OPS_FIELD_PATH * 16 + PION_WIN_OPS_BAD_NUL);
    const uint8_t bad_u8[] = {'C', ':', '\\', 0xFF};
    CHECK_EQ(pion_win_ops_grant_app_container_read_exec(bad_u8, (int64_t)sizeof bad_u8, out),
             PION_WIN_OPS_E_INVALID_INPUT);
    CHECK_EQ(out[0], PION_WIN_OPS_FIELD_PATH * 16 + PION_WIN_OPS_BAD_UTF8);
#if !defined(_WIN32)
    CHECK_EQ(pion_win_ops_service_delete(n, 3, -1, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_service_start_and_wait(n, 3, 0, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_service_query_status(n, 3, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_service_session_start(n, 3, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_service_install_or_update(n, 3, NULL, 0, NULL, 0, n, 3, NULL, 0, 1, out),
             PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_ensure_managed_parent_dir(n, 3, out), PION_WIN_OPS_E_UNSUPPORTED);
    CHECK_EQ(pion_win_ops_grant_app_container_read_exec(n, 3, out), PION_WIN_OPS_E_UNSUPPORTED);
#endif
}

#if defined(PION_WIN_OPS_TESTING) && !defined(_WIN32)
typedef struct {
    int64_t handle;
    int ready, go;
} session_race_t;

static void *session_racer(void *arg) {
    session_race_t *r = arg;
    __atomic_add_fetch(&r->ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&r->go, __ATOMIC_ACQUIRE)) {}
    for (int i = 0; i < 500; ++i) {
        pion_win_ops_service_session_stop_requested(r->handle);
        pion_win_ops_test_service_control(1);
    }
    return NULL;
}

static void test_service_session(void) {
    int64_t out[2], stale = 0;
    CHECK_EQ(pion_win_ops_test_service_start(1063, out), PION_WIN_OPS_E_OS);
    CHECK_EQ(out[0], 1063);
    for (int i = 0; i < 18; ++i) {
        CHECK_EQ(pion_win_ops_test_service_start(0, out), 0);
        int64_t h = out[0];
        CHECK(h > 0 && h != stale);
        CHECK_EQ(pion_win_ops_test_service_start(0, out), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(pion_win_ops_service_session_finish(stale, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK_EQ(pion_win_ops_service_session_finish(h ^ 1, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
        CHECK(!pion_win_ops_service_session_stop_requested(h));
        CHECK_EQ(pion_win_ops_test_service_control(4), 0);
        CHECK_EQ(pion_win_ops_test_service_control(99), 120);
        CHECK(!pion_win_ops_service_session_stop_requested(h));
        if (i < 2) {
            CHECK_EQ(pion_win_ops_test_service_control(i ? 5 : 1), 0);
            CHECK_EQ(pion_win_ops_test_service_control(1), 0);
            CHECK(pion_win_ops_service_session_stop_requested(h));
            CHECK(!pion_win_ops_service_session_stop_requested(stale));
            CHECK_EQ(pion_win_ops_service_session_finish(h, -i, out), 0);
        } else {
            session_race_t r = {h, 0, 0};
            pthread_t threads[2];
            for (int j = 0; j < 2; ++j) {
                CHECK_EQ(pthread_create(&threads[j], NULL, session_racer, &r), 0);
            }
            while (__atomic_load_n(&r.ready, __ATOMIC_ACQUIRE) < 2) {}
            __atomic_store_n(&r.go, 1, __ATOMIC_RELEASE);
            CHECK_EQ(pion_win_ops_service_session_finish(h, -i, out), 0);
            for (int j = 0; j < 2; ++j) {
                CHECK_EQ(pthread_join(threads[j], NULL), 0);
            }
        }
        pion_win_ops_test_service_report_t reports[3];
        int count = pion_win_ops_test_service_reports(reports);
        CHECK(count == 3 || (i >= 2 && count == 2));
        CHECK_EQ(reports[0].state, 4);
        CHECK_EQ(reports[0].accepted, 5);
        // A finish that wins the race can go straight from RUNNING to STOPPED.
        CHECK(count == 2 || (reports[1].state == 3 && reports[1].hint == 15000 &&
                             reports[1].checkpoint == 1 && reports[1].accepted == 0));
        pion_win_ops_test_service_report_t last = reports[count == 2 ? 1 : 2];
        CHECK_EQ(last.state, 1);
        CHECK_EQ(last.accepted, 0);
        CHECK_EQ(last.win32, i ? 1066 : 0);
        CHECK_EQ(last.code, (uint32_t)-i);
        CHECK(!pion_win_ops_service_session_stop_requested(h));
        CHECK_EQ(pion_win_ops_service_session_finish(h, 0, out), PION_WIN_OPS_E_INVALID_INPUT);
        stale = h;
    }
    pion_win_ops_test_service_last_generation();
    CHECK_EQ(pion_win_ops_test_service_start(0, out), 0);
    CHECK_EQ(out[0] >> 16, (INT64_MAX >> 16));
    CHECK_EQ(pion_win_ops_service_session_finish(out[0], 0, out), 0);
    CHECK_EQ(pion_win_ops_test_service_start(0, out), PION_WIN_OPS_E_INVALID_INPUT);
}
#endif

int main(void) {
    test_service_inputs();
#if defined(PION_WIN_OPS_TESTING) && !defined(_WIN32)
    test_service_session();
#endif
    test_sha();
    test_utf();
    test_quote();
    test_signer();
    test_entry_points();
    test_classify();
    test_paths();
    test_volume_guid();
    test_decode_reg_sz();
    test_acl();
    test_v2_entry_points();
    test_missing_hr();
    test_classify_shell_execute();
    test_classify_prop_store();
    test_pack_shortcut();
    test_v3_entry_points();
    test_run_elevated_raw();
    test_mutex_table();
    test_mutex_dead_owner();
    test_mutex_threads();
    test_threads();
    if (g_failed != 0) {
        printf("win_ops: %d of %d checks FAILED\n", g_failed, g_checks);
        return 1;
    }
    printf("win_ops: %d checks passed\n", g_checks);
    return 0;
}
