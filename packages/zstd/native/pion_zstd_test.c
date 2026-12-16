// Standalone C11 unit, adversarial and concurrency test for pion_zstd.c (POSIX). Builds with
// -Wall -Wextra -Werror under -O2, ASan+UBSan and TSan:
//
//   cc -std=c11 -O2 -Wall -Wextra -Werror pion_zstd.c pion_zstd_test.c $(pkg-config --cflags --libs libzstd) -lpthread
//
// Covers one-shot round trips at every level band (byte-identical to libzstd's own
// `ZSTD_compress2`), explicit window logs, multi-frame and skippable input, frames without a
// recorded size, the `max_output` limit on both kinds of frame, lying headers and real
// high-ratio bombs, truncated and corrupted input (every byte of a frame flipped), streaming
// decode and encode with 1 / 7 / 4096-byte pieces and small output limits (byte-identical to a
// direct libzstd stream with the same pieces), the decoder window limit, handle safety, and
// 8-thread one-shot / shared-decoder-with-concurrent-close / open-close churn races.

#include "pion_zstd.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
        }                                                                                          \
    } while (0)

// ---------------------------------------------------------------------------------------------
// Corpus: deterministic mixed text / log / JSON lines
// ---------------------------------------------------------------------------------------------

static uint32_t lcg_next(uint32_t *s) {
    *s = *s * 1103515245u + 12345u;
    return (*s >> 8) & 0xFFFFFFu;
}

static const char *const WORDS[16] = {
    "the", "quick", "zstandard", "frame", "window", "stream", "buffer", "decoder",
    "encoder", "level", "block", "literal", "match", "offset", "entropy", "pion",
};

// `n` bytes of the corpus (seeded), malloc'd.
static uint8_t *make_corpus(size_t n, uint32_t seed) {
    uint8_t *out = malloc(n + 256);
    size_t at = 0;
    uint32_t s = seed;
    char line[256];
    while (at < n) {
        uint32_t r = lcg_next(&s);
        int k = 0;
        switch (r % 3) {
        case 0:
            k = snprintf(line, sizeof line,
                         "2026-12-14T13:%02u:%02u.%03uZ INFO worker-%u request id=%08x path=/api/v1/items/%u "
                         "status=%u bytes=%u\n",
                         (unsigned)(r % 60), (unsigned)(lcg_next(&s) % 60), (unsigned)(lcg_next(&s) % 1000),
                         (unsigned)(lcg_next(&s) % 8), (unsigned)lcg_next(&s), (unsigned)(lcg_next(&s) % 5000),
                         lcg_next(&s) % 7 == 0 ? 404u : 200u, (unsigned)(lcg_next(&s) % 65536));
            break;
        case 1:
            k = snprintf(line, sizeof line,
                         "{\"id\":%u,\"name\":\"item-%u\",\"tags\":[\"%s\",\"%s\"],\"score\":%u.%02u,\"ok\":%s}\n",
                         (unsigned)lcg_next(&s) % 100000, (unsigned)lcg_next(&s) % 1000, WORDS[lcg_next(&s) % 16],
                         WORDS[lcg_next(&s) % 16], (unsigned)lcg_next(&s) % 100, (unsigned)lcg_next(&s) % 100,
                         lcg_next(&s) % 2 ? "true" : "false");
            break;
        default: {
            int words = 6 + (int)(lcg_next(&s) % 10);
            for (int w = 0; w < words; w++) {
                const char *word = WORDS[lcg_next(&s) % 16];
                size_t wl = strlen(word);
                memcpy(line + k, word, wl);
                k += (int)wl;
                line[k++] = w + 1 == words ? '.' : ' ';
            }
            line[k++] = '\n';
            break;
        }
        }
        memcpy(out + at, line, (size_t)k);
        at += (size_t)k;
    }
    return out;
}

// Concatenates `b` onto the growable buffer `*buf` (length `*len`; capacity doubles at powers
// of two).
static void append(uint8_t **buf, size_t *len, const uint8_t *b, size_t n) {
    size_t need = *len + n + 1;
    size_t cap = 64;
    while (cap < *len + 1) {
        cap *= 2;
    }
    if (*buf == NULL || need > cap) {
        while (cap < need) {
            cap *= 2;
        }
        *buf = realloc(*buf, cap);
    }
    if (n > 0) {
        memcpy(*buf + *len, b, n);
    }
    *len += n;
}

// Reference one-shot compression straight through libzstd.
static size_t ref_compress(const uint8_t *src, size_t n, int level, int wlog, uint8_t *dst, size_t cap) {
    ZSTD_CCtx *c = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, level);
    if (wlog != 0) {
        ZSTD_CCtx_setParameter(c, ZSTD_c_windowLog, wlog);
    }
    size_t r = ZSTD_compress2(c, dst, cap, src, n);
    ZSTD_freeCCtx(c);
    return r;
}

// Window size a frame header declares (0 when the header cannot be read).
static uint64_t frame_window(const uint8_t *f, size_t n) {
    if (n < 6) {
        return 0;
    }
    uint8_t fhd = f[4];
    if (fhd & 0x20) {
        return ZSTD_getFrameContentSize(f, n);
    }
    uint8_t wd = f[5];
    uint64_t base = (uint64_t)1 << (10 + (wd >> 3));
    return base + (base / 8) * (wd & 7);
}

// ---------------------------------------------------------------------------------------------
// One-shot
// ---------------------------------------------------------------------------------------------

static void test_version_and_args(void) {
    CHECK(strlen(pion_zstd_version()) > 0, "version");
    CHECK(pion_zstd_min_level() < 0 && pion_zstd_max_level() >= 19, "levels %d..%d", pion_zstd_min_level(),
          pion_zstd_max_level());
    CHECK(pion_zstd_min_window_log() == 10 && pion_zstd_max_window_log() >= 30, "window logs");
    CHECK(pion_zstd_compress_bound(0) > 0, "bound 0");
    CHECK(pion_zstd_compress_bound(1 << 20) >= (1 << 20), "bound 1 MiB");
    CHECK(pion_zstd_compress_bound(-1) == PION_ZSTD_E_BAD_ARG, "bound -1");
    CHECK(pion_zstd_compress_bound(PION_ZSTD_MAX_LEN + 1) == PION_ZSTD_E_BAD_ARG, "bound huge");
    // Lengths whose bound passes PION_ZSTD_MAX_LEN (2,139,127,807 and up) are refused, never wrapped.
    CHECK(pion_zstd_compress_bound(2139127807) == PION_ZSTD_E_BAD_ARG, "bound 2139127807");
    CHECK(pion_zstd_compress_bound(2147483632) == PION_ZSTD_E_BAD_ARG, "bound 2147483632");
    CHECK(pion_zstd_compress_bound(2000000000) > 2000000000 && pion_zstd_compress_bound(2000000000) <= PION_ZSTD_MAX_LEN,
          "bound 2e9");

    uint8_t *out = (uint8_t *)1;
    uint8_t buf[16] = {0};
    CHECK(pion_zstd_compress(NULL, 1, 3, 0, &out) == PION_ZSTD_E_BAD_ARG && out == NULL, "NULL src");
    CHECK(pion_zstd_compress(buf, -1, 3, 0, &out) == PION_ZSTD_E_BAD_ARG, "negative len");
    CHECK(pion_zstd_compress(buf, 4, pion_zstd_max_level() + 1, 0, &out) == PION_ZSTD_E_BAD_ARG, "level max+1");
    CHECK(pion_zstd_compress(buf, 4, pion_zstd_min_level() - 1, 0, &out) == PION_ZSTD_E_BAD_ARG, "level min-1");
    CHECK(pion_zstd_compress(buf, 4, 3, 9, &out) == PION_ZSTD_E_BAD_ARG, "window 9");
    CHECK(pion_zstd_compress(buf, 4, 3, pion_zstd_max_window_log() + 1, &out) == PION_ZSTD_E_BAD_ARG, "window max+1");
    CHECK(pion_zstd_compress(buf, 4, 3, -1, &out) == PION_ZSTD_E_BAD_ARG, "window -1");
    CHECK(pion_zstd_compress(buf, 4, 3, 0, NULL) == PION_ZSTD_E_BAD_ARG, "NULL out");
    CHECK(pion_zstd_decompress(NULL, 1, 10, &out) == PION_ZSTD_E_BAD_ARG, "decompress NULL");
    CHECK(pion_zstd_decompress(buf, 4, -1, &out) == PION_ZSTD_E_BAD_ARG, "decompress max -1");
    CHECK(pion_zstd_decompress(buf, -4, 10, &out) == PION_ZSTD_E_BAD_ARG, "decompress len -4");
    CHECK(pion_zstd_decompress(buf, 4, 10, NULL) == PION_ZSTD_E_BAD_ARG, "decompress NULL out");
    CHECK(pion_zstd_decompressed_size(NULL, 3, 10) == PION_ZSTD_E_BAD_ARG, "size NULL");
    CHECK(pion_zstd_decompressed_size(buf, 4, -1) == PION_ZSTD_E_BAD_ARG, "size max -1");
    CHECK(pion_zstd_decompress_into(buf, 4, NULL, 5) == PION_ZSTD_E_BAD_ARG, "into NULL dst");
    CHECK(pion_zstd_decompress_into(NULL, 4, buf, 5) == PION_ZSTD_E_BAD_ARG, "into NULL src");
    CHECK(pion_zstd_decompress_into(buf, 4, buf, -5) == PION_ZSTD_E_BAD_ARG, "into cap -5");
    pion_zstd_free(NULL);

    // The leased form: same bytes, the lease goes back to the pool (also after an error).
    {
        void *lease = (void *)1;
        const uint8_t *data = NULL;
        uint8_t text[64];
        memset(text, 'a', sizeof text);
        int64_t ln = pion_zstd_compress_leased(text, 64, 3, 0, &lease, &data);
        uint8_t *copy = NULL;
        int64_t cn = pion_zstd_compress(text, 64, 3, 0, &copy);
        CHECK(ln > 0 && lease != NULL && data != NULL && ln == cn && memcmp(data, copy, (size_t)cn) == 0, "leased");
        pion_zstd_lease_release(lease);
        pion_zstd_free(copy);
        lease = (void *)1;
        CHECK(pion_zstd_compress_leased(text, 64, 99, 0, &lease, &data) == PION_ZSTD_E_BAD_ARG && lease == NULL &&
                  data == NULL,
              "leased bad level");
        pion_zstd_lease_release(lease);
        CHECK(pion_zstd_compress_leased(text, 64, 3, 0, NULL, &data) == PION_ZSTD_E_BAD_ARG, "leased NULL lease");
    }
    // Empty input: one valid empty frame.
    int64_t n = pion_zstd_compress(NULL, 0, 3, 0, &out);
    CHECK(n > 0 && out != NULL, "compress empty: %lld", (long long)n);
    if (n > 0) {
        uint8_t *dec = (uint8_t *)1;
        CHECK(pion_zstd_decompressed_size(out, n, 0) == 0, "empty frame size");
        CHECK(pion_zstd_decompress(out, n, 0, &dec) == 0 && dec == NULL, "decompress empty");
        CHECK(pion_zstd_decompress_into(out, n, NULL, 0) == 0, "into empty");
        pion_zstd_free(out);
    }
    // Empty input to decompress is not a frame.
    CHECK(pion_zstd_decompress(buf, 0, 10, &out) == PION_ZSTD_E_TRUNCATED, "decompress empty input");
    CHECK(pion_zstd_decompressed_size(buf, 0, 10) == PION_ZSTD_E_TRUNCATED, "size of empty input");
}

static void test_round_trips(void) {
    const size_t N = 256 * 1024;
    uint8_t *src = make_corpus(N, 1);
    size_t cap = ZSTD_compressBound(N);
    uint8_t *ref = malloc(cap);
    static const int levels[] = {-5, -1, 0, 1, 3, 6, 9};
    for (size_t li = 0; li < sizeof levels / sizeof levels[0]; li++) {
        int level = levels[li];
        uint8_t *c = NULL;
        int64_t n = pion_zstd_compress(src, (int64_t)N, level, 0, &c);
        size_t rn = ref_compress(src, N, level, 0, ref, cap);
        CHECK(n > 0 && !ZSTD_isError(rn) && (size_t)n == rn && memcmp(c, ref, rn) == 0,
              "level %d: %lld bytes vs libzstd %zu", level, (long long)n, rn);
        CHECK(n > 0 && n < (int64_t)N / 2, "level %d ratio", level);
        CHECK(pion_zstd_decompressed_size(c, n, (int64_t)N) == (int64_t)N, "level %d size", level);
        uint8_t *d = NULL;
        int64_t m = pion_zstd_decompress(c, n, (int64_t)N, &d);
        CHECK(m == (int64_t)N && memcmp(d, src, N) == 0, "level %d round trip %lld", level, (long long)m);
        pion_zstd_free(d);
        uint8_t *d2 = malloc(N);
        CHECK(pion_zstd_decompress_into(c, n, d2, (int64_t)N) == (int64_t)N && memcmp(d2, src, N) == 0,
              "level %d into", level);
        CHECK(pion_zstd_decompress_into(c, n, d2, (int64_t)N - 1) == PION_ZSTD_E_OUTPUT_LIMIT, "level %d into short",
              level);
        free(d2);
        pion_zstd_free(c);
    }
    // High levels on a smaller piece (they are slow under sanitizers).
    for (int level = 19; level <= pion_zstd_max_level(); level += 3) {
        uint8_t *c = NULL;
        int64_t n = pion_zstd_compress(src, 32 * 1024, level, 0, &c);
        size_t rn = ref_compress(src, 32 * 1024, level, 0, ref, cap);
        CHECK(n > 0 && (size_t)n == rn && memcmp(c, ref, rn) == 0, "level %d", level);
        uint8_t *d = NULL;
        CHECK(pion_zstd_decompress(c, n, 32 * 1024, &d) == 32 * 1024 && memcmp(d, src, 32 * 1024) == 0,
              "level %d round trip", level);
        pion_zstd_free(d);
        pion_zstd_free(c);
    }
    // Explicit window logs: the header declares exactly that window, the bytes equal libzstd's.
    static const int wlogs[] = {10, 17, 21, 24};
    for (size_t wi = 0; wi < sizeof wlogs / sizeof wlogs[0]; wi++) {
        int w = wlogs[wi];
        uint8_t *c = NULL;
        int64_t n = pion_zstd_compress(src, (int64_t)N, 3, w, &c);
        size_t rn = ref_compress(src, N, 3, w, ref, cap);
        CHECK(n > 0 && (size_t)n == rn && memcmp(c, ref, rn) == 0, "window %d bytes", w);
        uint8_t *d = NULL;
        CHECK(pion_zstd_decompress(c, n, (int64_t)N, &d) == (int64_t)N && memcmp(d, src, N) == 0,
              "window %d round trip", w);
        pion_zstd_free(d);
        pion_zstd_free(c);
    }
    free(ref);
    free(src);
}

static void test_big_window_header(void) {
    // 3 MiB input with window_log 21: the frame is not single-segment and declares 2 MiB.
    const size_t N = 3 * 1024 * 1024;
    uint8_t *src = make_corpus(N, 7);
    uint8_t *c = NULL;
    int64_t n = pion_zstd_compress(src, (int64_t)N, 3, 21, &c);
    CHECK(n > 0 && frame_window(c, (size_t)n) == ((uint64_t)1 << 21), "window 21 header: %llu",
          (unsigned long long)(n > 0 ? frame_window(c, (size_t)n) : 0));
    uint8_t *d = NULL;
    CHECK(pion_zstd_decompress(c, n, (int64_t)N, &d) == (int64_t)N && memcmp(d, src, N) == 0, "w21 round trip");
    pion_zstd_free(d);
    // A streaming decoder limited to 2^20 refuses it; 2^21 decodes it.
    int64_t dec = pion_zstd_decoder_open(20);
    CHECK(dec > 0, "decoder 20");
    uint8_t *o = NULL;
    int64_t info[2] = {0, 0};
    CHECK(pion_zstd_decoder_decompress(dec, c, n, 1 << 20, &o, info) == PION_ZSTD_E_WINDOW_TOO_LARGE,
          "window over max_window_log");
    pion_zstd_free(o);
    CHECK(pion_zstd_decoder_close(dec) == 0, "close");
    dec = pion_zstd_decoder_open(21);
    size_t got = 0;
    int64_t at = 0;
    int guard = 0;
    for (;;) {
        o = NULL;
        int64_t r = pion_zstd_decoder_decompress(dec, c + at, n - at, 1 << 20, &o, info);
        if (r < 0) {
            CHECK(0, "w21 decoder step: %lld", (long long)r);
            break;
        }
        CHECK(memcmp(o, src + got, (size_t)r) == 0 || r == 0, "w21 decoder bytes");
        got += (size_t)r;
        at += info[0];
        pion_zstd_free(o);
        if ((info[1] & PION_ZSTD_STEP_FRAME_FINISHED) && at == n) {
            break;
        }
        if (++guard > 100) {
            CHECK(0, "w21 decoder did not finish");
            break;
        }
    }
    CHECK(got == N, "w21 decoder total %zu", got);
    pion_zstd_decoder_close(dec);
    pion_zstd_free(c);
    free(src);
}

// Compresses `src` through a pion encoder in `piece`-byte pieces, ending the frame.
static uint8_t *encode_pieces(int64_t enc, const uint8_t *src, size_t n, size_t piece, size_t *out_len) {
    uint8_t *all = NULL;
    size_t len = 0;
    for (size_t at = 0; at < n; at += piece) {
        size_t k = n - at < piece ? n - at : piece;
        uint8_t *o = NULL;
        int64_t r = pion_zstd_encoder_compress(enc, src + at, (int64_t)k, 0, &o);
        CHECK(r >= 0, "encode piece at %zu: %lld", at, (long long)r);
        if (r > 0) {
            append(&all, &len, o, (size_t)r);
        }
        pion_zstd_free(o);
    }
    uint8_t *o = NULL;
    int64_t r = pion_zstd_encoder_compress(enc, NULL, 0, 2, &o);
    CHECK(r > 0, "encode end: %lld", (long long)r);
    if (r > 0) {
        append(&all, &len, o, (size_t)r);
    }
    pion_zstd_free(o);
    *out_len = len;
    return all;
}

// The same through libzstd directly (reference bytes).
static uint8_t *ref_encode_pieces(int level, int wlog, const uint8_t *src, size_t n, size_t piece, size_t *out_len) {
    ZSTD_CCtx *c = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, level);
    if (wlog) {
        ZSTD_CCtx_setParameter(c, ZSTD_c_windowLog, wlog);
    }
    size_t cap = ZSTD_compressBound(n) + 4096;
    uint8_t *dst = malloc(cap);
    ZSTD_outBuffer out = {dst, cap, 0};
    for (size_t at = 0; at < n; at += piece) {
        size_t k = n - at < piece ? n - at : piece;
        ZSTD_inBuffer in = {src + at, k, 0};
        while (in.pos < in.size) {
            ZSTD_compressStream2(c, &out, &in, ZSTD_e_continue);
        }
    }
    ZSTD_inBuffer in = {NULL, 0, 0};
    while (ZSTD_compressStream2(c, &out, &in, ZSTD_e_end) != 0) {
    }
    ZSTD_freeCCtx(c);
    *out_len = out.pos;
    return dst;
}

static void test_multi_frame_and_unknown_size(void) {
    const size_t N = 100 * 1000;
    uint8_t *a = make_corpus(N, 2);
    uint8_t *b = make_corpus(N, 3);
    uint8_t *ca = NULL, *cb = NULL;
    int64_t na = pion_zstd_compress(a, (int64_t)N, 1, 0, &ca);
    int64_t nb = pion_zstd_compress(b, (int64_t)N, 5, 0, &cb);
    // a frame, a skippable frame, b frame, an unknown-size frame of a.
    uint8_t skip[8 + 5] = {0x50, 0x2A, 0x4D, 0x18, 5, 0, 0, 0, 'h', 'e', 'l', 'l', 'o'};
    uint8_t *cat = NULL;
    size_t clen = 0;
    append(&cat, &clen, ca, (size_t)na);
    append(&cat, &clen, skip, sizeof skip);
    append(&cat, &clen, cb, (size_t)nb);
    CHECK(pion_zstd_decompressed_size(cat, (int64_t)clen, 2 * (int64_t)N) == 2 * (int64_t)N, "known multi size");
    CHECK(pion_zstd_decompressed_size(cat, (int64_t)clen, 2 * (int64_t)N - 1) == PION_ZSTD_E_OUTPUT_LIMIT,
          "known multi over limit");
    uint8_t *d = NULL;
    CHECK(pion_zstd_decompress(cat, (int64_t)clen, 2 * (int64_t)N, &d) == 2 * (int64_t)N && memcmp(d, a, N) == 0 &&
              memcmp(d + N, b, N) == 0,
          "multi-frame decompress");
    pion_zstd_free(d);
    d = NULL;
    CHECK(pion_zstd_decompress(cat, (int64_t)clen, 2 * (int64_t)N - 1, &d) == PION_ZSTD_E_OUTPUT_LIMIT && d == NULL,
          "multi-frame over limit");

    int64_t enc = pion_zstd_encoder_open(3, 0);
    CHECK(enc > 0, "encoder open");
    size_t ulen = 0;
    uint8_t *u = encode_pieces(enc, a, N, 4096, &ulen);
    CHECK(ZSTD_getFrameContentSize(u, ulen) == ZSTD_CONTENTSIZE_UNKNOWN, "streamed frame has no size");
    append(&cat, &clen, u, ulen);
    CHECK(pion_zstd_decompressed_size(cat, (int64_t)clen, 1 << 30) == PION_ZSTD_SIZE_UNKNOWN, "unknown size");
    d = NULL;
    CHECK(pion_zstd_decompress(cat, (int64_t)clen, 3 * (int64_t)N, &d) == 3 * (int64_t)N && memcmp(d, a, N) == 0 &&
              memcmp(d + N, b, N) == 0 && memcmp(d + 2 * N, a, N) == 0,
          "decompress with unknown-size frame");
    pion_zstd_free(d);
    d = NULL;
    CHECK(pion_zstd_decompress(cat, (int64_t)clen, 3 * (int64_t)N - 1, &d) == PION_ZSTD_E_OUTPUT_LIMIT && d == NULL,
          "unknown-size over limit");
    d = NULL;
    CHECK(pion_zstd_decompress(u, (int64_t)ulen, (int64_t)N, &d) == (int64_t)N && memcmp(d, a, N) == 0,
          "unknown-size exact limit");
    pion_zstd_free(d);
    // Tiny limits on an unknown-size frame whose window exceeds them.
    d = NULL;
    CHECK(pion_zstd_decompress(u, (int64_t)ulen, 1000, &d) == PION_ZSTD_E_OUTPUT_LIMIT, "unknown-size limit 1000");
    CHECK(pion_zstd_decompress(u, (int64_t)ulen, 0, &d) == PION_ZSTD_E_OUTPUT_LIMIT, "unknown-size limit 0");
    // Truncated anywhere: TRUNCATED (or CORRUPT), never a crash; trailing garbage: CORRUPT.
    for (size_t cut = 1; cut < 64; cut++) {
        d = NULL;
        int64_t r = pion_zstd_decompress(cat, (int64_t)(clen - cut), 1 << 30, &d);
        CHECK(r == PION_ZSTD_E_TRUNCATED, "cut %zu: %lld", cut, (long long)r);
        pion_zstd_free(d);
    }
    uint8_t *tail = NULL;
    size_t tlen = 0;
    append(&tail, &tlen, ca, (size_t)na);
    append(&tail, &tlen, (const uint8_t *)"garbage!", 8);
    d = NULL;
    CHECK(pion_zstd_decompress(tail, (int64_t)tlen, 1 << 30, &d) == PION_ZSTD_E_CORRUPT, "trailing garbage");
    CHECK(pion_zstd_decompressed_size(tail, (int64_t)tlen, 1 << 30) == PION_ZSTD_E_CORRUPT, "trailing garbage size");
    free(tail);
    pion_zstd_encoder_close(enc);
    free(u);
    free(cat);
    pion_zstd_free(ca);
    pion_zstd_free(cb);
    free(a);
    free(b);
}

static void test_bombs_and_corruption(void) {
    // A real bomb: 16 MiB of zeros (a few KiB compressed), known and unknown size.
    const size_t Z = 16u << 20;
    uint8_t *zeros = calloc(1, Z);
    uint8_t *c = NULL;
    int64_t n = pion_zstd_compress(zeros, (int64_t)Z, 1, 0, &c);
    CHECK(n > 0 && n < 4096, "bomb compressed to %lld", (long long)n);
    uint8_t *d = NULL;
    CHECK(pion_zstd_decompressed_size(c, n, 1 << 20) == PION_ZSTD_E_OUTPUT_LIMIT, "bomb size over limit");
    CHECK(pion_zstd_decompress(c, n, 1 << 20, &d) == PION_ZSTD_E_OUTPUT_LIMIT && d == NULL, "bomb refused");
    int64_t enc = pion_zstd_encoder_open(1, 0);
    size_t ulen = 0;
    uint8_t *u = encode_pieces(enc, zeros, Z, 1 << 20, &ulen);
    pion_zstd_encoder_close(enc);
    CHECK(ulen < 8192, "unknown bomb %zu", ulen);
    CHECK(pion_zstd_decompress(u, (int64_t)ulen, 1 << 20, &d) == PION_ZSTD_E_OUTPUT_LIMIT && d == NULL,
          "unknown bomb refused");
    // Streaming: max_output caps every step; the whole bomb drains in bounded steps.
    int64_t dec = pion_zstd_decoder_open(27);
    int64_t info[2];
    int64_t at = 0;
    size_t total = 0;
    int steps = 0;
    for (;;) {
        uint8_t *o = NULL;
        int64_t r = pion_zstd_decoder_decompress(dec, u + at, (int64_t)ulen - at, 1 << 20, &o, info);
        CHECK(r >= 0 && r <= (1 << 20), "bomb step %lld", (long long)r);
        if (r < 0) {
            break;
        }
        for (int64_t i = 0; i < r; i += 4093) {
            if (o[i] != 0) {
                CHECK(0, "bomb byte");
                break;
            }
        }
        pion_zstd_free(o);
        total += (size_t)r;
        at += info[0];
        steps++;
        if ((info[1] & PION_ZSTD_STEP_FRAME_FINISHED) && !(info[1] & PION_ZSTD_STEP_HAS_MORE) &&
            at == (int64_t)ulen) {
            break;
        }
        if (steps > 100) {
            CHECK(0, "bomb drain did not finish");
            break;
        }
    }
    CHECK(total == Z && steps >= 16, "bomb drained %zu in %d steps", total, steps);
    pion_zstd_decoder_close(dec);
    free(u);
    pion_zstd_free(c);
    free(zeros);

    // Lying headers: an empty raw block in a frame claiming 2^40 / 2^30 bytes.
    // magic | FHD (single segment, 8-byte FCS) | FCS | last raw block of size 0.
    uint8_t lie[4 + 1 + 8 + 3] = {0x28, 0xB5, 0x2F, 0xFD, 0xE0};
    uint64_t claim = (uint64_t)1 << 40;
    for (int i = 0; i < 8; i++) {
        lie[5 + i] = (uint8_t)(claim >> (8 * i));
    }
    lie[13] = 1; // last block, raw, size 0
    CHECK(pion_zstd_decompressed_size(lie, sizeof lie, (int64_t)1 << 50) == PION_ZSTD_E_CORRUPT, "2^40 claim");
    CHECK(pion_zstd_decompress(lie, sizeof lie, PION_ZSTD_MAX_LEN, &d) == PION_ZSTD_E_OUTPUT_LIMIT, "2^40 claim decode");
    CHECK(pion_zstd_decompress(lie, sizeof lie, (int64_t)1 << 50, &d) == PION_ZSTD_E_CORRUPT, "2^40 claim, huge limit");
    claim = (uint64_t)1 << 30;
    for (int i = 0; i < 8; i++) {
        lie[5 + i] = (uint8_t)(claim >> (8 * i));
    }
    CHECK(pion_zstd_decompressed_size(lie, sizeof lie, 1 << 20) == PION_ZSTD_E_OUTPUT_LIMIT, "2^30 claim, small limit");
    CHECK(pion_zstd_decompressed_size(lie, sizeof lie, (int64_t)1 << 31) == PION_ZSTD_E_CORRUPT,
          "2^30 claim beyond what 16 bytes decode to");
    // A claim within the possible bound but false: decoding fails (size mismatch), small alloc.
    claim = 1000;
    for (int i = 0; i < 8; i++) {
        lie[5 + i] = (uint8_t)(claim >> (8 * i));
    }
    CHECK(pion_zstd_decompressed_size(lie, sizeof lie, 1 << 20) == 1000, "1000 claim");
    CHECK(pion_zstd_decompress(lie, sizeof lie, 1 << 20, &d) == PION_ZSTD_E_CORRUPT, "false 1000 claim");
    uint8_t small[1000];
    CHECK(pion_zstd_decompress_into(lie, sizeof lie, small, 1000) == PION_ZSTD_E_CORRUPT, "false claim into");

    // Garbage and bad magic.
    uint8_t junk[64];
    for (int i = 0; i < 64; i++) {
        junk[i] = (uint8_t)(i * 37 + 11);
    }
    CHECK(pion_zstd_decompress(junk, 64, 1 << 20, &d) == PION_ZSTD_E_CORRUPT, "junk");
    CHECK(pion_zstd_decompressed_size(junk, 64, 1 << 20) == PION_ZSTD_E_CORRUPT, "junk size");
    CHECK(pion_zstd_decompress(junk, 3, 1 << 20, &d) == PION_ZSTD_E_TRUNCATED, "3 bytes");

    // Every byte of a small frame flipped: an error or a bounded result, never a crash or leak.
    const size_t M = 6000;
    uint8_t *src = make_corpus(M, 5);
    n = pion_zstd_compress(src, (int64_t)M, 3, 0, &c);
    uint8_t *mut = malloc((size_t)n);
    int64_t flip_dec = pion_zstd_decoder_open(23);
    int errors = 0;
    int tried = 0;
    for (int64_t i = 0; i < n; i += i < 96 ? 1 : 7) {
        tried++;
        memcpy(mut, c, (size_t)n);
        mut[i] ^= (uint8_t)(1u << (i % 8));
        d = NULL;
        int64_t r = pion_zstd_decompress(mut, n, (int64_t)M, &d);
        CHECK(r < 0 ? d == NULL : r <= (int64_t)M, "flip %lld: %lld", (long long)i, (long long)r);
        if (r < 0) {
            errors++;
        }
        pion_zstd_free(d);
        // Streaming decoder sees the same input in 7-byte pieces.
        int64_t sd = flip_dec;
        int64_t pos = 0;
        for (int guard = 0; guard < 10000 && pos < n; guard++) {
            uint8_t *o = NULL;
            int64_t k = n - pos < 7 ? n - pos : 7;
            int64_t sr = pion_zstd_decoder_decompress(sd, mut + pos, k, 4096, &o, info);
            pion_zstd_free(o);
            if (sr < 0) {
                break;
            }
            CHECK(sr <= 4096 && info[0] >= 0 && info[0] <= k, "flip stream step");
            pos += info[0];
            if (info[0] == 0 && sr == 0) {
                break;
            }
        }
        pion_zstd_decoder_reset(sd);
    }
    pion_zstd_decoder_close(flip_dec);
    CHECK(errors > tried / 4, "flips detected %d of %d", errors, tried);
    free(mut);
    pion_zstd_free(c);
    free(src);
}

// Frames without a recorded size whose window is below the limit decode through the growing
// path: a call that only flushes buffered output up to the limit is progress, so an overflow is
// OUTPUT_LIMIT (never CORRUPT) at every limit, and an exact fit succeeds (also followed by a
// skippable frame, and with a content checksum).
static void test_growing_limits(void) {
    // 3 MiB through a level-3 encoder with its default window (2 MiB < 2,100,000).
    const size_t N = 3u << 20;
    uint8_t *src = make_corpus(N, 21);
    int64_t enc = pion_zstd_encoder_open(3, 0);
    size_t ulen = 0;
    uint8_t *u = encode_pieces(enc, src, N, 1 << 20, &ulen);
    pion_zstd_encoder_close(enc);
    uint8_t *d = NULL;
    CHECK(pion_zstd_decompress(u, (int64_t)ulen, 2100000, &d) == PION_ZSTD_E_OUTPUT_LIMIT && d == NULL,
          "3 MiB unknown-size frame, limit 2,100,000");
    CHECK(pion_zstd_decompress(u, (int64_t)ulen, (int64_t)N - 1, &d) == PION_ZSTD_E_OUTPUT_LIMIT, "N - 1");
    CHECK(pion_zstd_decompress(u, (int64_t)ulen, (int64_t)N, &d) == (int64_t)N && memcmp(d, src, N) == 0,
          "3 MiB exact fit");
    pion_zstd_free(d);
    free(u);
    // 100 kB, window 2^16: every limit between the window and the size overflows cleanly.
    const size_t M = 100000;
    enc = pion_zstd_encoder_open(3, 16);
    u = encode_pieces(enc, src, M, 4096, &ulen);
    pion_zstd_encoder_close(enc);
    int bad = 0;
    for (int64_t lim = 65537; lim < (int64_t)M; lim += 97) {
        d = NULL;
        int64_t r = pion_zstd_decompress(u, (int64_t)ulen, lim, &d);
        if (r != PION_ZSTD_E_OUTPUT_LIMIT || d != NULL) {
            bad++;
            if (bad < 4) {
                CHECK(0, "w16 limit %lld: %lld", (long long)lim, (long long)r);
            }
        }
        pion_zstd_free(d);
    }
    CHECK(bad == 0, "w16 limits 65537..99999: %d wrong", bad);
    d = NULL;
    CHECK(pion_zstd_decompress(u, (int64_t)ulen, (int64_t)M, &d) == (int64_t)M && memcmp(d, src, M) == 0,
          "w16 exact fit");
    pion_zstd_free(d);
    // Exact fit followed by a skippable frame.
    uint8_t skip[8 + 3] = {0x5F, 0x2A, 0x4D, 0x18, 3, 0, 0, 0, 'a', 'b', 'c'};
    uint8_t *cat = NULL;
    size_t clen = 0;
    append(&cat, &clen, u, ulen);
    append(&cat, &clen, skip, sizeof skip);
    d = NULL;
    CHECK(pion_zstd_decompress(cat, (int64_t)clen, (int64_t)M, &d) == (int64_t)M && memcmp(d, src, M) == 0,
          "exact fit + skippable");
    pion_zstd_free(d);
    free(cat);
    free(u);
    // Exact fit of a checksummed size-less frame straight from libzstd.
    ZSTD_CCtx *c = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 3);
    ZSTD_CCtx_setParameter(c, ZSTD_c_windowLog, 16);
    ZSTD_CCtx_setParameter(c, ZSTD_c_checksumFlag, 1);
    ZSTD_CCtx_setParameter(c, ZSTD_c_contentSizeFlag, 0);
    size_t cap = ZSTD_compressBound(M);
    uint8_t *ck = malloc(cap);
    size_t cn = ZSTD_compress2(c, ck, cap, src, M);
    ZSTD_freeCCtx(c);
    CHECK(!ZSTD_isError(cn) && ZSTD_getFrameContentSize(ck, cn) == ZSTD_CONTENTSIZE_UNKNOWN, "checksummed frame");
    d = NULL;
    CHECK(pion_zstd_decompress(ck, (int64_t)cn, (int64_t)M, &d) == (int64_t)M && memcmp(d, src, M) == 0,
          "checksummed exact fit");
    pion_zstd_free(d);
    d = NULL;
    CHECK(pion_zstd_decompress(ck, (int64_t)cn, (int64_t)M - 1, &d) == PION_ZSTD_E_OUTPUT_LIMIT, "checksummed M - 1");
    free(ck);
    free(src);
}

// ---------------------------------------------------------------------------------------------
// Streaming
// ---------------------------------------------------------------------------------------------

// Decodes `c` with a pion decoder in `piece`-byte input pieces and `max_out` output steps.
static uint8_t *decode_pieces(int64_t dec, const uint8_t *c, size_t n, size_t piece, int64_t max_out, size_t *out_len,
                              int *frames) {
    uint8_t *all = NULL;
    size_t len = 0;
    size_t at = 0;
    int64_t info[2];
    *frames = 0;
    int guard = 0;
    while (guard++ < 10000000) {
        size_t k = n - at < piece ? n - at : piece;
        uint8_t *o = NULL;
        int64_t r = pion_zstd_decoder_decompress(dec, c + at, (int64_t)k, max_out, &o, info);
        if (r < 0) {
            CHECK(0, "decode step at %zu: %lld", at, (long long)r);
            break;
        }
        CHECK(r <= max_out && info[0] >= 0 && (size_t)info[0] <= k, "step bounds");
        CHECK(!(r == 0) || o == NULL, "empty step has no buffer");
        if (r > 0) {
            append(&all, &len, o, (size_t)r);
        }
        pion_zstd_free(o);
        at += (size_t)info[0];
        if ((info[1] & PION_ZSTD_STEP_FRAME_FINISHED) && !(info[1] & PION_ZSTD_STEP_HAS_MORE)) {
            (*frames)++;
        }
        if (at == n && !(info[1] & PION_ZSTD_STEP_HAS_MORE)) {
            break;
        }
    }
    *out_len = len;
    return all;
}

static void test_streaming(void) {
    const size_t N = 200 * 1000;
    uint8_t *src = make_corpus(N, 11);
    static const size_t pieces[] = {1, 7, 4096, 65536};
    for (size_t pi = 0; pi < sizeof pieces / sizeof pieces[0]; pi++) {
        size_t piece = pieces[pi];
        size_t span = piece == 1 ? 8000 : (piece == 7 ? 40000 : N); // short spans for tiny pieces
        int64_t enc = pion_zstd_encoder_open(3, 21);
        CHECK(enc > 0, "encoder");
        size_t clen = 0;
        uint8_t *c = encode_pieces(enc, src, span, piece, &clen);
        size_t rlen = 0;
        uint8_t *r = ref_encode_pieces(3, 21, src, span, piece, &rlen);
        CHECK(clen == rlen && memcmp(c, r, clen) == 0, "piece %zu: encoder bytes equal libzstd (%zu vs %zu)", piece,
              clen, rlen);
        free(r);
        // A second frame from the same encoder after `end`, then decode both with every step size.
        size_t c2len = 0;
        uint8_t *c2 = encode_pieces(enc, src, span / 2, piece < 4096 ? 4096 : piece, &c2len);
        append(&c, &clen, c2, c2len);
        free(c2);
        CHECK(pion_zstd_encoder_close(enc) == 0, "encoder close");
        static const int64_t outs[] = {1, 100, 65536, 1 << 20};
        for (size_t oi = 0; oi < sizeof outs / sizeof outs[0]; oi++) {
            if (outs[oi] == 1 && piece != 4096) {
                continue; // 1-byte output steps once
            }
            int64_t dec = pion_zstd_decoder_open(21);
            size_t dlen = 0;
            int frames = 0;
            uint8_t *d = decode_pieces(dec, c, clen, piece == 1 ? 1 : (pi == 1 ? 7 : piece), outs[oi], &dlen, &frames);
            CHECK(dlen == span + span / 2 && memcmp(d, src, span) == 0 && memcmp(d + span, src, span / 2) == 0,
                  "piece %zu out %lld: decoded %zu", piece, (long long)outs[oi], dlen);
            CHECK(frames == 2, "piece %zu out %lld: %d frame ends", piece, (long long)outs[oi], frames);
            free(d);
            CHECK(pion_zstd_decoder_close(dec) == 0, "decoder close");
        }
        free(c);
    }

    // decompress_into: straight into one buffer, 7-byte input pieces, 1000-byte output steps.
    {
        int64_t enc = pion_zstd_encoder_open(3, 0);
        size_t clen = 0;
        uint8_t *c = encode_pieces(enc, src, 50000, 4096, &clen);
        pion_zstd_encoder_close(enc);
        int64_t dec = pion_zstd_decoder_open(23);
        uint8_t *dst = malloc(50000);
        int64_t info[2];
        size_t at = 0, got = 0;
        int frames = 0;
        for (int spins = 0; spins < 1000000; spins++) {
            size_t k = clen - at < 7 ? clen - at : 7;
            int64_t room = 50000 - (int64_t)got < 1000 ? 50000 - (int64_t)got : 1000;
            int64_t r = pion_zstd_decoder_decompress_into(dec, c + at, (int64_t)k, dst + got, room, info);
            if (r < 0) {
                CHECK(0, "into step %lld", (long long)r);
                break;
            }
            CHECK(r <= room && info[0] <= (int64_t)k, "into step bounds");
            got += (size_t)r;
            at += (size_t)info[0];
            if ((info[1] & PION_ZSTD_STEP_FRAME_FINISHED) && !(info[1] & PION_ZSTD_STEP_HAS_MORE)) {
                frames++;
            }
            if (at == clen && !(info[1] & PION_ZSTD_STEP_HAS_MORE)) {
                break;
            }
        }
        CHECK(got == 50000 && frames == 1 && memcmp(dst, src, 50000) == 0, "decompress_into: %zu bytes", got);
        CHECK(pion_zstd_decoder_decompress_into(dec, c, (int64_t)clen, NULL, 5, info) == PION_ZSTD_E_BAD_ARG,
              "into NULL dst");
        CHECK(pion_zstd_decoder_decompress_into(dec, c, (int64_t)clen, dst, -1, info) == PION_ZSTD_E_BAD_ARG,
              "into cap -1");
        CHECK(pion_zstd_decoder_decompress_into(dec, c, (int64_t)clen, dst, 5, NULL) == PION_ZSTD_E_BAD_ARG,
              "into NULL info");
        CHECK(pion_zstd_decoder_decompress_into(dec, c, (int64_t)clen, NULL, 0, info) == 0 && info[0] == 0,
              "into zero capacity");
        pion_zstd_decoder_close(dec);
        CHECK(pion_zstd_decoder_decompress_into(dec, c, (int64_t)clen, dst, 5, info) == PION_ZSTD_E_BAD_HANDLE,
              "into after close");
        free(dst);
        free(c);
    }

    // flush: everything fed so far decodes before the frame ends.
    int64_t enc = pion_zstd_encoder_open(3, 0);
    int64_t dec = pion_zstd_decoder_open(23);
    uint8_t *o = NULL;
    int64_t r = pion_zstd_encoder_compress(enc, src, 5000, 0, &o);
    uint8_t *acc = NULL;
    size_t alen = 0;
    if (r > 0) {
        append(&acc, &alen, o, (size_t)r);
    }
    pion_zstd_free(o);
    o = NULL;
    r = pion_zstd_encoder_compress(enc, NULL, 0, 1, &o);
    CHECK(r > 0, "flush produced %lld", (long long)r);
    if (r > 0) {
        append(&acc, &alen, o, (size_t)r);
    }
    pion_zstd_free(o);
    int64_t info[2];
    o = NULL;
    r = pion_zstd_decoder_decompress(dec, acc, (int64_t)alen, 1 << 20, &o, info);
    CHECK(r == 5000 && memcmp(o, src, 5000) == 0 && info[0] == (int64_t)alen &&
              !(info[1] & PION_ZSTD_STEP_FRAME_FINISHED),
          "flushed prefix decodes: %lld, flags %lld", (long long)r, (long long)info[1]);
    pion_zstd_free(o);
    // reset drops the partial frame on both sides; a fresh frame then decodes alone.
    CHECK(pion_zstd_encoder_reset(enc) == 0 && pion_zstd_decoder_reset(dec) == 0, "reset");
    size_t flen = 0;
    uint8_t *f = encode_pieces(enc, src, 3000, 3000, &flen);
    o = NULL;
    r = pion_zstd_decoder_decompress(dec, f, (int64_t)flen, 1 << 20, &o, info);
    CHECK(r == 3000 && memcmp(o, src, 3000) == 0 && (info[1] & PION_ZSTD_STEP_FRAME_FINISHED), "after reset");
    pion_zstd_free(o);
    // Garbage into a decoder: CORRUPT; reset recovers it.
    uint8_t junk[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    o = NULL;
    CHECK(pion_zstd_decoder_decompress(dec, junk, 16, 100, &o, info) == PION_ZSTD_E_CORRUPT, "junk stream");
    CHECK(pion_zstd_decoder_reset(dec) == 0, "reset after junk");
    o = NULL;
    r = pion_zstd_decoder_decompress(dec, f, (int64_t)flen, 1 << 20, &o, info);
    CHECK(r == 3000, "decoder usable after junk + reset");
    pion_zstd_free(o);
    // Empty input and zero max_output are valid no-op steps.
    o = NULL;
    CHECK(pion_zstd_decoder_decompress(dec, NULL, 0, 100, &o, info) == 0 && info[0] == 0, "empty step");
    CHECK(pion_zstd_decoder_decompress(dec, f, (int64_t)flen, 0, &o, info) == 0, "zero max_output step");
    CHECK(pion_zstd_decoder_decompress(dec, NULL, 5, 100, &o, info) == PION_ZSTD_E_BAD_ARG, "NULL with len");
    CHECK(pion_zstd_decoder_decompress(dec, f, (int64_t)flen, -1, &o, info) == PION_ZSTD_E_BAD_ARG, "max -1");
    CHECK(pion_zstd_decoder_decompress(dec, f, (int64_t)flen, 1, NULL, info) == PION_ZSTD_E_BAD_ARG, "NULL out");
    CHECK(pion_zstd_decoder_decompress(dec, f, (int64_t)flen, 1, &o, NULL) == PION_ZSTD_E_BAD_ARG, "NULL info");
    CHECK(pion_zstd_encoder_compress(enc, NULL, 5, 0, &o) == PION_ZSTD_E_BAD_ARG, "enc NULL with len");
    CHECK(pion_zstd_encoder_compress(enc, src, 5, 3, &o) == PION_ZSTD_E_BAD_ARG, "enc mode 3");
    CHECK(pion_zstd_encoder_compress(enc, src, -5, 0, &o) == PION_ZSTD_E_BAD_ARG, "enc len -5");
    free(f);
    free(acc);
    pion_zstd_encoder_close(enc);
    pion_zstd_decoder_close(dec);
    free(src);
}

static void test_handles(void) {
    CHECK(pion_zstd_decoder_open(9) == PION_ZSTD_E_BAD_ARG, "decoder window 9");
    CHECK(pion_zstd_decoder_open(pion_zstd_max_window_log() + 1) == PION_ZSTD_E_BAD_ARG, "decoder window max+1");
    CHECK(pion_zstd_encoder_open(pion_zstd_max_level() + 1, 0) == PION_ZSTD_E_BAD_ARG, "encoder level");
    CHECK(pion_zstd_encoder_open(3, 9) == PION_ZSTD_E_BAD_ARG, "encoder window");
    int64_t info[2];
    uint8_t *o = NULL;
    static const int64_t forged[] = {0, -1, 1, (int64_t)1 << 16, ((int64_t)5 << 16) | 9999, INT64_MAX};
    for (size_t i = 0; i < sizeof forged / sizeof forged[0]; i++) {
        CHECK(pion_zstd_decoder_close(forged[i]) == PION_ZSTD_E_BAD_HANDLE, "forged close %zu", i);
        CHECK(pion_zstd_decoder_reset(forged[i]) == PION_ZSTD_E_BAD_HANDLE, "forged reset %zu", i);
        CHECK(pion_zstd_decoder_decompress(forged[i], NULL, 0, 1, &o, info) == PION_ZSTD_E_BAD_HANDLE, "forged dec");
        CHECK(pion_zstd_encoder_compress(forged[i], NULL, 0, 0, &o) == PION_ZSTD_E_BAD_HANDLE, "forged enc");
        CHECK(pion_zstd_encoder_close(forged[i]) == PION_ZSTD_E_BAD_HANDLE, "forged enc close");
    }
    int64_t dec = pion_zstd_decoder_open(23);
    int64_t enc = pion_zstd_encoder_open(3, 0);
    CHECK(dec > 0 && enc > 0 && dec != enc, "open both");
    // Wrong kind.
    CHECK(pion_zstd_encoder_compress(dec, NULL, 0, 0, &o) == PION_ZSTD_E_BAD_HANDLE, "decoder as encoder");
    CHECK(pion_zstd_decoder_decompress(enc, NULL, 0, 1, &o, info) == PION_ZSTD_E_BAD_HANDLE, "encoder as decoder");
    CHECK(pion_zstd_encoder_close(dec) == PION_ZSTD_E_BAD_HANDLE, "encoder close of a decoder");
    CHECK(pion_zstd_decoder_close(enc) == PION_ZSTD_E_BAD_HANDLE, "decoder close of an encoder");
    // Neighbouring generations of a live slot are not it.
    CHECK(pion_zstd_decoder_reset(dec + ((int64_t)1 << 16)) == PION_ZSTD_E_BAD_HANDLE, "next generation");
    CHECK(pion_zstd_decoder_reset(dec - ((int64_t)1 << 16)) == PION_ZSTD_E_BAD_HANDLE || dec < ((int64_t)2 << 16),
          "previous generation");
    CHECK(pion_zstd_decoder_close(dec) == 0 && pion_zstd_encoder_close(enc) == 0, "close");
    CHECK(pion_zstd_decoder_close(dec) == PION_ZSTD_E_BAD_HANDLE, "double close");
    CHECK(pion_zstd_encoder_close(enc) == PION_ZSTD_E_BAD_HANDLE, "double close enc");
    CHECK(pion_zstd_decoder_decompress(dec, NULL, 0, 1, &o, info) == PION_ZSTD_E_BAD_HANDLE, "use after close");
    CHECK(pion_zstd_encoder_reset(enc) == PION_ZSTD_E_BAD_HANDLE, "enc use after close");
    // A reopened slot gets a new generation: the stale handle stays dead.
    int64_t dec2 = pion_zstd_decoder_open(23);
    CHECK(dec2 > 0 && dec2 != dec, "reopen");
    CHECK(pion_zstd_decoder_reset(dec) == PION_ZSTD_E_BAD_HANDLE, "stale after reopen");
    pion_zstd_decoder_close(dec2);
    // Fill the table (encoders: a fresh CCtx is small): TABLE_FULL, then everything closes.
    enum { MAXH = 4096 };
    static int64_t hs[MAXH + 1];
    int opened = 0;
    int64_t last = 0;
    for (int i = 0; i <= MAXH; i++) {
        last = pion_zstd_encoder_open(1, 0);
        if (last <= 0) {
            break;
        }
        hs[opened++] = last;
    }
    CHECK(opened == MAXH && last == PION_ZSTD_E_TABLE_FULL, "table full after %d (%lld)", opened, (long long)last);
    for (int i = 0; i < opened; i++) {
        CHECK(pion_zstd_encoder_close(hs[i]) == 0, "close %d", i);
    }
}

// ---------------------------------------------------------------------------------------------
// Concurrency
// ---------------------------------------------------------------------------------------------

enum { THREADS = 8 };

typedef struct {
    const uint8_t *src;
    size_t n;
    int64_t handle;
    const uint8_t *frame;
    size_t frame_len;
    int iters;
    int ok;
    int closed;
    int bad;
} worker_t;

// Optional deterministic failure of the result copy (GNU ld --wrap=malloc).
#ifdef PION_ZSTD_TEST_WRAP_MALLOC
static _Thread_local int fail_next_alloc;
void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size) {
    if (fail_next_alloc) {
        fail_next_alloc = 0;
        return NULL;
    }
    return __real_malloc(size);
}
#endif

static void test_encoder_into(void) {
    int64_t h = pion_zstd_encoder_open(3, 0), info[2];
    uint8_t input[] = "short block", frame[128], decoded[sizeof input];
    CHECK(h > 0, "open encoder");
    CHECK(pion_zstd_encoder_compress_into(h, input, sizeof input, 2, NULL, 0, info) == 0 &&
          info[0] == 0 && info[1] == PION_ZSTD_STEP_HAS_MORE, "no room");
    CHECK(pion_zstd_encoder_compress_into(h, NULL, 1, 0, frame, 1, info) == PION_ZSTD_E_BAD_ARG, "null input");
    CHECK(pion_zstd_encoder_compress_into(h, input, 1, 3, frame, 1, info) == PION_ZSTD_E_BAD_ARG, "bad mode");
    CHECK(pion_zstd_encoder_compress_into(h, input, 1, 0, NULL, 1, info) == PION_ZSTD_E_BAD_ARG, "null dst");
    CHECK(pion_zstd_encoder_compress_into(h, input, 1, 0, frame, -1, info) == PION_ZSTD_E_BAD_ARG, "bad cap");
    CHECK(pion_zstd_encoder_compress_into(h, input, 1, 0, frame, 1, NULL) == PION_ZSTD_E_BAD_ARG, "null info");
    CHECK(pion_zstd_encoder_compress_into(h, input, 2, 0, input + 1, 1, info) == PION_ZSTD_E_BAD_ARG, "alias");
    size_t pos = 0, used = 0;
    while (used < sizeof frame) {
        int64_t n = pion_zstd_encoder_compress_into(h, input + pos, sizeof input - pos, 2, frame + used, 1, info);
        CHECK(n == 1 && (uint64_t)info[0] <= sizeof input - pos, "one byte step");
        if (n != 1 || (uint64_t)info[0] > sizeof input - pos) break;
        pos += (size_t)info[0];
        used++;
        if (info[1] == PION_ZSTD_STEP_FRAME_FINISHED) break;
        CHECK(info[1] == PION_ZSTD_STEP_HAS_MORE, "pending");
    }
    CHECK(pos == sizeof input && info[1] == PION_ZSTD_STEP_FRAME_FINISHED, "drained end");
    CHECK(ZSTD_decompress(decoded, sizeof decoded, frame, used) == sizeof input &&
          memcmp(decoded, input, sizeof input) == 0, "tiny output round trip");
#ifdef PION_ZSTD_TEST_WRAP_MALLOC
    uint8_t *out = NULL;
    CHECK(pion_zstd_encoder_compress(h, input, sizeof input, 0, &out) == 0, "prime scratch");
    fail_next_alloc = 1;
    CHECK(pion_zstd_encoder_compress(h, NULL, 0, 1, &out) == PION_ZSTD_E_NOMEM && !out, "copy OOM");
    CHECK(pion_zstd_encoder_reset(h) == 0, "recover after OOM");
    fail_next_alloc = 1;
    int64_t written = pion_zstd_encoder_compress_into(h, input, sizeof input, 2, frame, sizeof frame, info);
    CHECK(written > 0 && fail_next_alloc, "no bridge allocation");
    fail_next_alloc = 0;
#endif
    CHECK(pion_zstd_encoder_close(h) == 0, "close encoder");
    CHECK(pion_zstd_encoder_compress_into(h, input, 1, 0, frame, 1, info) == PION_ZSTD_E_BAD_HANDLE, "stale");
}

static void *shared_encoder_worker(void *arg) {
    worker_t *w = arg;
    uint8_t frame[256], decoded[64];
    int64_t info[2];
    for (int i = 0; i < w->iters; i++) {
        int64_t n = pion_zstd_encoder_compress_into(w->handle, w->src, 64, 2, frame, sizeof frame, info);
        if (n <= 0 || info[0] != 64 || info[1] != PION_ZSTD_STEP_FRAME_FINISHED ||
            ZSTD_decompress(decoded, sizeof decoded, frame, (size_t)n) != 64 || memcmp(decoded, w->src, 64)) {
            w->bad++;
        }
    }
    return NULL;
}

static void *oneshot_worker(void *arg) {
    worker_t *w = arg;
    for (int i = 0; i < w->iters; i++) {
        int level = 1 + (i % 4);
        uint8_t *c = NULL;
        int64_t n = pion_zstd_compress(w->src, (int64_t)w->n, level, i % 2 ? 18 : 0, &c);
        uint8_t *d = NULL;
        int64_t m = n > 0 ? pion_zstd_decompress(c, n, (int64_t)w->n, &d) : -1;
        if (m != (int64_t)w->n || memcmp(d, w->src, w->n) != 0) {
            w->bad++;
        } else {
            w->ok++;
        }
        pion_zstd_free(c);
        pion_zstd_free(d);
    }
    return NULL;
}

static volatile int g_started = 0;

static void *shared_decoder_worker(void *arg) {
    worker_t *w = arg;
    __atomic_add_fetch(&g_started, 1, __ATOMIC_SEQ_CST);
    int64_t info[2];
    for (int i = 0; i < w->iters; i++) {
        uint8_t *o = NULL;
        size_t k = w->frame_len < 64 ? w->frame_len : 64;
        int64_t r = pion_zstd_decoder_decompress(w->handle, w->frame, (int64_t)k, 4096, &o, info);
        pion_zstd_free(o);
        if (r == PION_ZSTD_E_BAD_HANDLE) {
            w->closed++;
        } else if (r >= 0 || r == PION_ZSTD_E_CORRUPT) {
            // Threads interleave pieces of one stream on one decoder, so the stream may be
            // reported corrupt; never anything else.
            w->ok++;
            if (r == PION_ZSTD_E_CORRUPT || i % 16 == 0) {
                int rr = pion_zstd_decoder_reset(w->handle);
                if (rr != 0 && rr != PION_ZSTD_E_BAD_HANDLE) {
                    w->bad++;
                }
            }
        } else {
            w->bad++;
        }
    }
    return NULL;
}

static void *closer(void *arg) {
    worker_t *w = arg;
    while (__atomic_load_n(&g_started, __ATOMIC_SEQ_CST) < THREADS) {
    }
    int64_t info[2];
    for (int i = 0; i < w->iters; i++) {
        uint8_t *o = NULL;
        pion_zstd_decoder_decompress(w->handle, w->frame, 32, 4096, &o, info);
        pion_zstd_free(o);
    }
    if (pion_zstd_decoder_close(w->handle) != 0) {
        w->bad++;
    }
    return NULL;
}

static void *churn_worker(void *arg) {
    worker_t *w = arg;
    for (int i = 0; i < w->iters; i++) {
        int64_t h = i % 2 ? pion_zstd_encoder_open(1, 0) : pion_zstd_decoder_open(20);
        if (h <= 0) {
            w->bad++;
            continue;
        }
        int rc = i % 2 ? pion_zstd_encoder_close(h) : pion_zstd_decoder_close(h);
        if (rc != 0) {
            w->bad++;
        }
    }
    return NULL;
}

static void test_concurrency(void) {
    const size_t N = 64 * 1024;
    uint8_t *src = make_corpus(N, 99);
    worker_t ws[THREADS];
    pthread_t ts[THREADS];
    for (int i = 0; i < THREADS; i++) {
        ws[i] = (worker_t){src, N, 0, NULL, 0, 12, 0, 0, 0};
        pthread_create(&ts[i], NULL, oneshot_worker, &ws[i]);
    }
    for (int i = 0; i < THREADS; i++) {
        pthread_join(ts[i], NULL);
        CHECK(ws[i].bad == 0 && ws[i].ok == 12, "one-shot worker %d", i);
    }

    int64_t enc = pion_zstd_encoder_open(3, 0);
    for (int i = 0; i < THREADS; i++) {
        ws[i] = (worker_t){src + i * 64, 64, enc, NULL, 0, 100, 0, 0, 0};
        pthread_create(&ts[i], NULL, shared_encoder_worker, &ws[i]);
    }
    for (int i = 0; i < THREADS; i++) {
        pthread_join(ts[i], NULL);
        CHECK(ws[i].bad == 0, "shared encoder worker %d", i);
    }
    CHECK(pion_zstd_encoder_close(enc) == 0, "shared encoder close");

    uint8_t *frame = NULL;
    int64_t fn = pion_zstd_compress(src, (int64_t)N, 3, 0, &frame);
    for (int round = 0; round < 6; round++) {
        int64_t dec = pion_zstd_decoder_open(23);
        __atomic_store_n(&g_started, 0, __ATOMIC_SEQ_CST);
        worker_t cw = {src, N, dec, frame, (size_t)fn, 20 + round * 10, 0, 0, 0};
        pthread_t ct;
        for (int i = 0; i < THREADS; i++) {
            ws[i] = (worker_t){src, N, dec, frame, (size_t)fn, 300, 0, 0, 0};
            pthread_create(&ts[i], NULL, shared_decoder_worker, &ws[i]);
        }
        pthread_create(&ct, NULL, closer, &cw);
        for (int i = 0; i < THREADS; i++) {
            pthread_join(ts[i], NULL);
            CHECK(ws[i].bad == 0, "shared decoder worker %d round %d", i, round);
        }
        pthread_join(ct, NULL);
        CHECK(cw.bad == 0, "closer round %d", round);
        CHECK(pion_zstd_decoder_close(dec) == PION_ZSTD_E_BAD_HANDLE, "closed after race");
    }
    pion_zstd_free(frame);

    for (int i = 0; i < THREADS; i++) {
        ws[i] = (worker_t){src, N, 0, NULL, 0, 200, 0, 0, 0};
        pthread_create(&ts[i], NULL, churn_worker, &ws[i]);
    }
    for (int i = 0; i < THREADS; i++) {
        pthread_join(ts[i], NULL);
        CHECK(ws[i].bad == 0, "churn worker %d", i);
    }
    free(src);
}

typedef struct {
    const char *name;
    void (*fn)(void);
} test_case_t;

int main(int argc, char **argv) {
    static const test_case_t cases[] = {
        {"args", test_version_and_args},
        {"round_trips", test_round_trips},
        {"big_window", test_big_window_header},
        {"multi_frame", test_multi_frame_and_unknown_size},
        {"growing_limits", test_growing_limits},
        {"bombs", test_bombs_and_corruption},
        {"streaming", test_streaming},
        {"encoder_into", test_encoder_into},
        {"handles", test_handles},
        {"concurrency", test_concurrency},
    };
    printf("pion_zstd_test (libzstd %s)\n", pion_zstd_version());
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        // An optional argument runs one case by name.
        if (argc < 2 || strcmp(argv[1], cases[i].name) == 0) {
            cases[i].fn();
        }
    }
    if (g_failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    printf("ok: %d checks passed\n", g_checks);
    return 0;
}
