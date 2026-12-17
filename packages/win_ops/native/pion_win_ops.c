// Cross-platform C11 bridge to generic Windows OS primitives (see pion_win_ops.h): Authenticode
// verification with the verified signer's identity, UAC-elevated runs with exit codes, and the
// portable pieces they rest on (strict UTF-8 <-> UTF-16, SHA-1 / SHA-256, `CommandLineToArgvW`
// quoting, the signer record). Stateless: no global mutable state, no locks, every buffer is
// owned by exactly one call.

#include "pion_win_ops.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <shellapi.h>
_Static_assert(sizeof(wchar_t) == sizeof(uint16_t), "UTF-16 wchar_t");
#endif

int32_t pion_win_ops_supported(void) {
#if defined(_WIN32)
    return 1;
#else
    return 0;
#endif
}

void pion_win_ops_free(void *p) {
    free(p);
}

// ---------------------------------------------------------------------------------------------
// UTF-8 / UTF-16
// ---------------------------------------------------------------------------------------------

// Decodes one scalar value at s[*i] (strict: no overlong forms, surrogates or values above
// U+10FFFF, complete sequences only). Returns 0 or PION_WIN_OPS_BAD_UTF8.
static int32_t utf8_next(const uint8_t *s, size_t n, size_t *i, uint32_t *cp) {
    uint32_t c = s[*i];
    if (c < 0x80) {
        *cp = c;
        *i += 1;
        return 0;
    }
    size_t need;
    uint32_t v, min;
    if (c >= 0xC2 && c <= 0xDF) {
        need = 1;
        v = c & 0x1F;
        min = 0x80;
    } else if (c >= 0xE0 && c <= 0xEF) {
        need = 2;
        v = c & 0x0F;
        min = 0x800;
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 3;
        v = c & 0x07;
        min = 0x10000;
    } else {
        return PION_WIN_OPS_BAD_UTF8;
    }
    if (n - *i <= need) {
        return PION_WIN_OPS_BAD_UTF8;
    }
    for (size_t k = 1; k <= need; k++) {
        uint32_t t = s[*i + k];
        if ((t & 0xC0) != 0x80) {
            return PION_WIN_OPS_BAD_UTF8;
        }
        v = (v << 6) | (t & 0x3F);
    }
    if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
        return PION_WIN_OPS_BAD_UTF8;
    }
    *cp = v;
    *i += need + 1;
    return 0;
}

// Validates and counts UTF-16 code units (capped by max_utf16).
static int32_t utf8_scan(const uint8_t *s, int64_t len, int32_t required, int64_t max_utf16, int64_t *units) {
    *units = 0;
    if (len < 0 || (s == NULL && len > 0) || (uint64_t)len > (uint64_t)SIZE_MAX) {
        return PION_WIN_OPS_BAD_FORMAT;
    }
    if (len == 0) {
        return required ? PION_WIN_OPS_BAD_EMPTY : 0;
    }
    size_t n = (size_t)len, i = 0;
    int64_t u = 0;
    while (i < n) {
        uint32_t cp = 0;
        if (utf8_next(s, n, &i, &cp) != 0) {
            return PION_WIN_OPS_BAD_UTF8;
        }
        if (cp == 0) {
            return PION_WIN_OPS_BAD_NUL;
        }
        u += cp > 0xFFFF ? 2 : 1;
        if (u > max_utf16) {
            return PION_WIN_OPS_BAD_TOO_LONG;
        }
    }
    *units = u;
    return 0;
}

int32_t pion_win_ops_check_text(const uint8_t *s, int64_t len, int32_t required, int64_t max_utf16) {
    int64_t units;
    return utf8_scan(s, len, required, max_utf16, &units);
}

uint16_t *pion_win_ops_utf8_to_utf16(const uint8_t *s, int64_t len, int64_t *out_units, int32_t *out_kind) {
    int64_t units = 0;
    *out_units = 0;
    *out_kind = utf8_scan(s, len, 0, INT64_MAX, &units);
    if (*out_kind != 0) {
        return NULL;
    }
    if ((uint64_t)units >= SIZE_MAX / sizeof(uint16_t) - 1) {
        return NULL; // kind 0: cannot allocate
    }
    uint16_t *w = malloc(((size_t)units + 1) * sizeof(uint16_t));
    if (w == NULL) {
        return NULL;
    }
    size_t i = 0, o = 0, n = (size_t)len;
    while (i < n) {
        uint32_t cp = 0;
        (void)utf8_next(s, n, &i, &cp); // validated above
        if (cp > 0xFFFF) {
            cp -= 0x10000;
            w[o++] = (uint16_t)(0xD800 + (cp >> 10));
            w[o++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else {
            w[o++] = (uint16_t)cp;
        }
    }
    w[o] = 0;
    *out_units = (int64_t)o;
    return w;
}

uint8_t *pion_win_ops_utf16_to_utf8(const uint16_t *s, int64_t units, int64_t *out_len, int32_t *out_kind) {
    *out_len = 0;
    *out_kind = 0;
    if (units < 0 || (s == NULL && units > 0)) {
        *out_kind = PION_WIN_OPS_BAD_FORMAT;
        return NULL;
    }
    if ((uint64_t)units > (uint64_t)(SIZE_MAX / 4 - 1)) {
        return NULL; // kind 0: cannot allocate (at most 4 bytes per unit, plus the terminator)
    }
    size_t n = (size_t)units, bytes = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = s[i];
        if (c == 0) {
            *out_kind = PION_WIN_OPS_BAD_NUL;
            return NULL;
        }
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 1 >= n || s[i + 1] < 0xDC00 || s[i + 1] > 0xDFFF) {
                *out_kind = PION_WIN_OPS_BAD_UTF8;
                return NULL;
            }
            i++;
            bytes += 4;
        } else if (c >= 0xDC00 && c <= 0xDFFF) {
            *out_kind = PION_WIN_OPS_BAD_UTF8;
            return NULL;
        } else {
            bytes += c < 0x80 ? 1 : c < 0x800 ? 2 : 3;
        }
    }
    uint8_t *out = malloc(bytes + 1);
    if (out == NULL) {
        return NULL;
    }
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (uint32_t)(s[++i] - 0xDC00);
        }
        if (c < 0x80) {
            out[o++] = (uint8_t)c;
        } else if (c < 0x800) {
            out[o++] = (uint8_t)(0xC0 | (c >> 6));
            out[o++] = (uint8_t)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out[o++] = (uint8_t)(0xE0 | (c >> 12));
            out[o++] = (uint8_t)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (uint8_t)(0x80 | (c & 0x3F));
        } else {
            out[o++] = (uint8_t)(0xF0 | (c >> 18));
            out[o++] = (uint8_t)(0x80 | ((c >> 12) & 0x3F));
            out[o++] = (uint8_t)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (uint8_t)(0x80 | (c & 0x3F));
        }
    }
    out[o] = 0;
    *out_len = (int64_t)o;
    return out;
}

// ---------------------------------------------------------------------------------------------
// SHA-256 (FIPS 180-4) and SHA-1 (RFC 3174)
// ---------------------------------------------------------------------------------------------

static uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}

static uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32 - n));
}

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static void sha256_block(uint32_t h[8], const uint8_t *p) {
    uint32_t w[64];
    for (int t = 0; t < 16; t++) {
        w[t] = be32(p + 4 * t);
    }
    for (int t = 16; t < 64; t++) {
        uint32_t s0 = rotr32(w[t - 15], 7) ^ rotr32(w[t - 15], 18) ^ (w[t - 15] >> 3);
        uint32_t s1 = rotr32(w[t - 2], 17) ^ rotr32(w[t - 2], 19) ^ (w[t - 2] >> 10);
        w[t] = w[t - 16] + s0 + w[t - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int t = 0; t < 64; t++) {
        uint32_t t1 = k + (rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25)) + ((e & f) ^ (~e & g)) + K256[t] + w[t];
        uint32_t t2 = (rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += k;
}

static void sha1_block(uint32_t h[5], const uint8_t *p) {
    uint32_t w[80];
    for (int t = 0; t < 16; t++) {
        w[t] = be32(p + 4 * t);
    }
    for (int t = 16; t < 80; t++) {
        w[t] = rotl32(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16], 1);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int t = 0; t < 80; t++) {
        uint32_t f, k;
        if (t < 20) {
            f = (b & c) | (~b & d);
            k = 0x5A827999;
        } else if (t < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1;
        } else if (t < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDC;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6;
        }
        uint32_t tmp = rotl32(a, 5) + f + e + k + w[t];
        e = d;
        d = c;
        c = rotl32(b, 30);
        b = a;
        a = tmp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

// Merkle-Damgard over 64-byte blocks with the shared padding (0x80, zeros, 64-bit bit length).
static void md_run(const uint8_t *data, size_t len, uint32_t *h, void (*block)(uint32_t *, const uint8_t *)) {
    size_t full = len / 64;
    for (size_t i = 0; i < full; i++) {
        block(h, data + 64 * i);
    }
    uint8_t tail[128];
    size_t rest = len - 64 * full;
    memset(tail, 0, sizeof tail);
    if (rest > 0) {
        memcpy(tail, data + 64 * full, rest);
    }
    tail[rest] = 0x80;
    size_t tail_len = rest + 1 + 8 <= 64 ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8;
    for (int k = 0; k < 8; k++) {
        tail[tail_len - 1 - (size_t)k] = (uint8_t)(bits >> (8 * k));
    }
    block(h, tail);
    if (tail_len == 128) {
        block(h, tail + 64);
    }
}

static void sha256_block_cb(uint32_t *h, const uint8_t *p) {
    sha256_block(h, p);
}

static void sha1_block_cb(uint32_t *h, const uint8_t *p) {
    sha1_block(h, p);
}

void pion_win_ops_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    md_run(data, data == NULL ? 0 : len, h, sha256_block_cb);
    for (int i = 0; i < 8; i++) {
        put_be32(out + 4 * i, h[i]);
    }
}

void pion_win_ops_sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    md_run(data, data == NULL ? 0 : len, h, sha1_block_cb);
    for (int i = 0; i < 5; i++) {
        put_be32(out + 4 * i, h[i]);
    }
}

// ---------------------------------------------------------------------------------------------
// Argument lists and quoting
// ---------------------------------------------------------------------------------------------

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// (n + (n - 1) <= PION_WIN_OPS_MAX_UTF16)
#define QUOTE_MAX_ARGS ((PION_WIN_OPS_MAX_UTF16 + 1) / 2)

static int needs_quotes(const uint8_t *a, size_t n) {
    if (n == 0) {
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        if (a[i] == ' ' || a[i] == '\t' || a[i] == '\n' || a[i] == '\v' || a[i] == '"') {
            return 1;
        }
    }
    return 0;
}

// Quotes the list; returns 0 (`*out` owned by the caller, `*out_len` bytes + NUL), a
// PION_WIN_OPS_BAD_* kind, or -1 for out of memory.
static int32_t quote_list(const uint8_t *args, int64_t args_len, uint8_t **out, size_t *out_len) {
    *out = NULL;
    *out_len = 0;
    if (args_len < 0 || (args == NULL && args_len > 0) || (uint64_t)args_len > (uint64_t)SIZE_MAX) {
        return PION_WIN_OPS_BAD_FORMAT;
    }
    // Pass 1: validate every entry and bound the output (each argument grows to at most 2n + 2
    // bytes, plus one separator). Lists that cannot fit are refused before any allocation: every
    // argument quotes to at least one code unit and is separated by one space (so at most
    // QUOTE_MAX_ARGS of them fit), and a UTF-16 code unit is at most 3 UTF-8 bytes (so more than
    // 3 * MAX_UTF16 content bytes cannot fit either).
    size_t n = (size_t)args_len, pos = 0, bound = 1, count = 0, content = 0;
    while (pos < n) {
        if (n - pos < 4) {
            return PION_WIN_OPS_BAD_FORMAT;
        }
        uint32_t len = le32(args + pos);
        pos += 4;
        if (len > n - pos) {
            return PION_WIN_OPS_BAD_FORMAT;
        }
        count++;
        content += len;
        if (count > QUOTE_MAX_ARGS || content > 3u * PION_WIN_OPS_MAX_UTF16) {
            return PION_WIN_OPS_BAD_TOO_LONG;
        }
        int32_t kind = pion_win_ops_check_text(args + pos, (int64_t)len, 0, PION_WIN_OPS_MAX_UTF16);
        if (kind != 0) {
            return kind;
        }
        bound += 2 * (size_t)len + 3;
        pos += len;
    }
    uint8_t *q = malloc(bound);
    if (q == NULL) {
        return -1;
    }
    // Pass 2: write (the CommandLineToArgvW / C runtime inverse).
    size_t o = 0;
    pos = 0;
    int first = 1;
    while (pos < n) {
        size_t len = le32(args + pos);
        const uint8_t *a = args + pos + 4;
        pos += 4 + len;
        if (!first) {
            q[o++] = ' ';
        }
        first = 0;
        if (!needs_quotes(a, len)) {
            memcpy(q + o, a, len);
            o += len;
            continue;
        }
        q[o++] = '"';
        size_t i = 0;
        for (;;) {
            size_t bs = 0;
            while (i < len && a[i] == '\\') {
                bs++;
                i++;
            }
            if (i == len) {
                memset(q + o, '\\', 2 * bs); // doubled before the closing quote
                o += 2 * bs;
                break;
            }
            if (a[i] == '"') {
                memset(q + o, '\\', 2 * bs + 1);
                o += 2 * bs + 1;
            } else {
                memset(q + o, '\\', bs);
                o += bs;
            }
            q[o++] = a[i++];
        }
        q[o++] = '"';
    }
    q[o] = 0;
    int32_t kind = pion_win_ops_check_text(q, (int64_t)o, 0, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        free(q);
        return kind;
    }
    *out = q;
    *out_len = o;
    return 0;
}

uint8_t *pion_win_ops_quote_args(const uint8_t *args, int64_t args_len, int64_t *out_len, int32_t *out_status,
                                 int64_t *out_reason) {
    uint8_t *q = NULL;
    size_t len = 0;
    *out_len = 0;
    *out_reason = 0;
    int32_t kind = quote_list(args, args_len, &q, &len);
    if (kind == -1) {
        *out_status = PION_WIN_OPS_E_NOMEM;
        return NULL;
    }
    if (kind != 0) {
        *out_status = PION_WIN_OPS_E_INVALID_INPUT;
        *out_reason = PION_WIN_OPS_FIELD_ARGS * 16 + kind;
        return NULL;
    }
    *out_status = PION_WIN_OPS_OK;
    *out_len = (int64_t)len;
    return q;
}

// ---------------------------------------------------------------------------------------------
// Signer records
// ---------------------------------------------------------------------------------------------

typedef struct {
    uint8_t *data;
    size_t len;
} rec_t;

static void rec_put(rec_t *r, uint8_t tag, const void *v, size_t n) {
    r->data[r->len] = tag;
    r->data[r->len + 1] = (uint8_t)n;
    r->data[r->len + 2] = (uint8_t)(n >> 8);
    r->data[r->len + 3] = (uint8_t)(n >> 16);
    r->data[r->len + 4] = (uint8_t)(n >> 24);
    if (n > 0) {
        memcpy(r->data + r->len + 5, v, n);
    }
    r->len += 5 + n;
}

static void to_hex(const uint8_t *d, size_t n, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[d[i] >> 4];
        out[2 * i + 1] = digits[d[i] & 15];
    }
}

uint8_t *pion_win_ops_pack_signer(const uint8_t *cert, size_t cert_len, const uint16_t *const fields[5],
                                  const int64_t units[5], int32_t timestamped, int64_t *out_len, int32_t *out_status,
                                  int64_t *out_reason) {
    *out_len = 0;
    *out_reason = 0;
    *out_status = PION_WIN_OPS_E_INVALID_INPUT;
    if (cert == NULL && cert_len > 0) {
        *out_reason = PION_WIN_OPS_FIELD_RECORD * 16 + PION_WIN_OPS_BAD_FORMAT;
        return NULL;
    }
    uint8_t *text[5] = {NULL, NULL, NULL, NULL, NULL};
    int64_t text_len[5] = {0, 0, 0, 0, 0};
    uint8_t *result = NULL;
    size_t total = (5 + 40) + (5 + 64) + (5 + 1);
    for (int i = 0; i < 5; i++) {
        int32_t kind = 0;
        if (units[i] > PION_WIN_OPS_MAX_FIELD) {
            // Every code unit is at least one UTF-8 byte: over the limit before converting.
            *out_reason = PION_WIN_OPS_FIELD_RECORD * 16 + PION_WIN_OPS_BAD_TOO_LONG;
            goto done;
        }
        text[i] = pion_win_ops_utf16_to_utf8(fields[i], units[i], &text_len[i], &kind);
        if (text[i] == NULL) {
            if (kind == 0) {
                *out_status = PION_WIN_OPS_E_NOMEM;
            } else {
                *out_reason = PION_WIN_OPS_FIELD_RECORD * 16 + kind;
            }
            goto done;
        }
        if (text_len[i] > PION_WIN_OPS_MAX_FIELD) {
            *out_reason = PION_WIN_OPS_FIELD_RECORD * 16 + PION_WIN_OPS_BAD_TOO_LONG;
            goto done;
        }
        total += 5 + (size_t)text_len[i];
    }
    rec_t r = {malloc(total), 0};
    if (r.data == NULL) {
        *out_status = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    uint8_t d1[20], d256[32];
    char h1[40], h256[64];
    pion_win_ops_sha1(cert, cert_len, d1);
    pion_win_ops_sha256(cert, cert_len, d256);
    to_hex(d1, 20, h1);
    to_hex(d256, 32, h256);
    rec_put(&r, PION_WIN_OPS_TAG_SHA1, h1, 40);
    rec_put(&r, PION_WIN_OPS_TAG_SHA256, h256, 64);
    for (int i = 0; i < 5; i++) {
        rec_put(&r, (uint8_t)(PION_WIN_OPS_TAG_COMMON_NAME + i), text[i], (size_t)text_len[i]);
    }
    uint8_t stamp = timestamped ? 1 : 0;
    rec_put(&r, PION_WIN_OPS_TAG_TIMESTAMPED, &stamp, 1);
    result = r.data;
    *out_len = (int64_t)r.len;
    *out_status = PION_WIN_OPS_OK;
done:
    for (int i = 0; i < 5; i++) {
        free(text[i]);
    }
    return result;
}

int32_t pion_win_ops_tlv_next(const uint8_t *buf, int64_t len, int64_t *pos, int32_t *tag, const uint8_t **val,
                              int64_t *val_len) {
    if (len < 0 || *pos < 0 || *pos > len || (buf == NULL && len > 0)) {
        return -1;
    }
    if (*pos == len) {
        return 0;
    }
    if (len - *pos < 5) {
        return -1;
    }
    const uint8_t *p = buf + *pos;
    uint32_t n = le32(p + 1);
    if ((int64_t)n > len - *pos - 5) {
        return -1;
    }
    *tag = p[0];
    *val = p + 5;
    *val_len = (int64_t)n;
    *pos += 5 + (int64_t)n;
    return 1;
}

// ---------------------------------------------------------------------------------------------
// Authenticode
// ---------------------------------------------------------------------------------------------

#define WVT_TRUST_E_NOSIGNATURE 0x800B0100u
#define WVT_TRUST_E_SUBJECT_FORM_UNKNOWN 0x800B0003u
#define WVT_TRUST_E_PROVIDER_UNKNOWN 0x800B0001u
#define WVT_CRYPT_E_FILE_ERROR 0x80092003u

#if defined(_WIN32)
_Static_assert((uint32_t)TRUST_E_NOSIGNATURE == WVT_TRUST_E_NOSIGNATURE, "TRUST_E_NOSIGNATURE");
_Static_assert((uint32_t)TRUST_E_SUBJECT_FORM_UNKNOWN == WVT_TRUST_E_SUBJECT_FORM_UNKNOWN, "TRUST_E_SUBJECT_FORM_UNKNOWN");
_Static_assert((uint32_t)TRUST_E_PROVIDER_UNKNOWN == WVT_TRUST_E_PROVIDER_UNKNOWN, "TRUST_E_PROVIDER_UNKNOWN");
_Static_assert((uint32_t)CRYPT_E_FILE_ERROR == WVT_CRYPT_E_FILE_ERROR, "CRYPT_E_FILE_ERROR");
_Static_assert(SGNR_TYPE_TIMESTAMP == PION_WIN_OPS_SGNR_TYPE_TIMESTAMP, "SGNR_TYPE_TIMESTAMP");
#endif

int32_t pion_win_ops_is_verified_timestamp(uint32_t signer_type, uint32_t error, uint32_t chain_len,
                                           int32_t has_chain) {
    return signer_type == PION_WIN_OPS_SGNR_TYPE_TIMESTAMP && error == 0 && chain_len > 0 && has_chain != 0;
}

// The Win32 error a code carries: a raw code (1..0xFFFF) or HRESULT_FROM_WIN32 (0x8007xxxx); 0 if none.
static uint32_t win32_of(uint32_t v) {
    if (v != 0 && v <= 0xFFFFu) {
        return v;
    }
    if ((v & 0xFFFF0000u) == 0x80070000u) {
        return v & 0xFFFFu;
    }
    return 0;
}

static int win32_missing(uint32_t v) {
    uint32_t w = win32_of(v);
    return w == 2 || w == 3; // ERROR_FILE_NOT_FOUND / ERROR_PATH_NOT_FOUND
}

static int64_t sext32(uint32_t v) {
    return (int64_t)(int32_t)v;
}

void pion_win_ops_classify_wvt(int64_t st, uint32_t le, int32_t *out_status, int64_t *out_code, int64_t *out_stage) {
    uint32_t s = (uint32_t)st;
    *out_code = sext32(s);
    *out_stage = 0;
    if (s == 0) {
        *out_status = PION_WIN_OPS_OK;
        return;
    }
    if (s == WVT_TRUST_E_NOSIGNATURE) {
        if (le == WVT_TRUST_E_NOSIGNATURE || le == WVT_TRUST_E_SUBJECT_FORM_UNKNOWN ||
            le == WVT_TRUST_E_PROVIDER_UNKNOWN) {
            *out_status = PION_WIN_OPS_E_NOT_SIGNED;
            return;
        }
        *out_stage = PION_WIN_OPS_STAGE_VERIFY;
        if (le != 0) {
            *out_code = sext32(le);
        }
        *out_status = win32_missing(le) ? PION_WIN_OPS_E_NOT_FOUND : PION_WIN_OPS_E_OS;
        return;
    }
    if (win32_of(s) != 0) {
        *out_stage = PION_WIN_OPS_STAGE_VERIFY;
        *out_status = win32_missing(s) ? PION_WIN_OPS_E_NOT_FOUND : PION_WIN_OPS_E_OS;
        return;
    }
    if (s == WVT_CRYPT_E_FILE_ERROR) {
        *out_stage = PION_WIN_OPS_STAGE_VERIFY;
        if (win32_missing(le)) {
            *out_code = sext32(le);
            *out_status = PION_WIN_OPS_E_NOT_FOUND;
        } else {
            *out_status = PION_WIN_OPS_E_OS;
        }
        return;
    }
    *out_status = PION_WIN_OPS_E_UNTRUSTED;
}

#if defined(_WIN32)

static wchar_t *wide(const uint8_t *s, int64_t len) {
    int64_t units;
    int32_t kind;
    return (wchar_t *)pion_win_ops_utf8_to_utf16(s, len, &units, &kind);
}

// One subject attribute (`CertGetNameStringW(CERT_NAME_ATTR_TYPE)`), "" when absent: two calls,
// the first sizing the buffer, so nothing is ever truncated. 0, or a Win32 error.
static DWORD cert_attr(PCCERT_CONTEXT cert, const char *oid, uint16_t **out, int64_t *units) {
    *out = NULL;
    *units = 0;
    DWORD n = CertGetNameStringW(cert, CERT_NAME_ATTR_TYPE, 0, (void *)oid, NULL, 0);
    if (n == 0) {
        return ERROR_INVALID_DATA;
    }
    wchar_t *w = malloc((size_t)n * sizeof(wchar_t));
    if (w == NULL) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    DWORD got = CertGetNameStringW(cert, CERT_NAME_ATTR_TYPE, 0, (void *)oid, w, n);
    if (got == 0 || got > n) {
        free(w);
        return ERROR_INVALID_DATA;
    }
    *out = (uint16_t *)w;
    *units = (int64_t)got - 1;
    return 0;
}

static DWORD cert_subject(PCCERT_CONTEXT cert, uint16_t **out, int64_t *units) {
    *out = NULL;
    *units = 0;
    DWORD n = CertNameToStrW(X509_ASN_ENCODING, &cert->pCertInfo->Subject, CERT_X500_NAME_STR, NULL, 0);
    if (n == 0) {
        return ERROR_INVALID_DATA;
    }
    wchar_t *w = malloc((size_t)n * sizeof(wchar_t));
    if (w == NULL) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    DWORD got = CertNameToStrW(X509_ASN_ENCODING, &cert->pCertInfo->Subject, CERT_X500_NAME_STR, w, n);
    if (got == 0 || got > n) {
        free(w);
        return ERROR_INVALID_DATA;
    }
    *out = (uint16_t *)w;
    *units = (int64_t)got - 1;
    return 0;
}

// The signer record of the verified state: leaf certificate of the first signer, whether a
// verified countersignature (timestamp) exists. Runs before WTD_STATEACTION_CLOSE.
static uint8_t *signer_from_state(HANDLE state, int64_t *out_len, int32_t *out_status, int64_t *out) {
    CRYPT_PROVIDER_DATA *pd = WTHelperProvDataFromStateData(state);
    CRYPT_PROVIDER_SGNR *sg = pd != NULL ? WTHelperGetProvSignerFromChain(pd, 0, FALSE, 0) : NULL;
    CRYPT_PROVIDER_CERT *pc = sg != NULL ? WTHelperGetProvCertFromChain(sg, 0) : NULL;
    PCCERT_CONTEXT cert = pc != NULL ? pc->pCert : NULL;
    if (cert == NULL || cert->pbCertEncoded == NULL || cert->pCertInfo == NULL) {
        DWORD le = GetLastError();
        *out_status = PION_WIN_OPS_E_OS;
        out[0] = le != 0 ? (int64_t)le : ERROR_INVALID_DATA;
        out[1] = PION_WIN_OPS_STAGE_PROVIDER;
        return NULL;
    }
    int timestamped = 0;
    for (DWORD i = 0; sg->pasCounterSigners != NULL && i < sg->csCounterSigners; i++) {
        const CRYPT_PROVIDER_SGNR *cs = &sg->pasCounterSigners[i];
        if (pion_win_ops_is_verified_timestamp(cs->dwSignerType, cs->dwError, cs->csCertChain,
                                               cs->pasCertChain != NULL)) {
            timestamped = 1;
        }
    }
    static const char *const oids[4] = {szOID_COMMON_NAME, szOID_ORGANIZATION_NAME, szOID_LOCALITY_NAME,
                                        szOID_COUNTRY_NAME};
    uint16_t *fields[5] = {NULL, NULL, NULL, NULL, NULL};
    int64_t units[5] = {0, 0, 0, 0, 0};
    DWORD err = 0;
    for (int i = 0; i < 4 && err == 0; i++) {
        err = cert_attr(cert, oids[i], &fields[i], &units[i]);
    }
    if (err == 0) {
        err = cert_subject(cert, &fields[4], &units[4]);
    }
    uint8_t *rec = NULL;
    if (err == ERROR_NOT_ENOUGH_MEMORY) {
        *out_status = PION_WIN_OPS_E_NOMEM;
    } else if (err != 0) {
        *out_status = PION_WIN_OPS_E_OS;
        out[0] = (int64_t)err;
        out[1] = PION_WIN_OPS_STAGE_CERT_NAME;
    } else {
        const uint16_t *const cf[5] = {fields[0], fields[1], fields[2], fields[3], fields[4]};
        int64_t reason = 0;
        rec = pion_win_ops_pack_signer(cert->pbCertEncoded, cert->cbCertEncoded, cf, units, timestamped, out_len,
                                       out_status, &reason);
        if (rec == NULL && *out_status == PION_WIN_OPS_E_INVALID_INPUT) {
            out[0] = reason; // FIELD_RECORD: a name the bridge refuses to pass on
            out[1] = PION_WIN_OPS_STAGE_CERT_TEXT;
        }
    }
    for (int i = 0; i < 5; i++) {
        free(fields[i]);
    }
    return rec;
}

#endif // _WIN32

uint8_t *pion_win_ops_verify_authenticode(const uint8_t *path, int64_t path_len, int32_t check_revocation,
                                          int32_t allow_network, int64_t *out_len, int32_t *out_status,
                                          int64_t *out) {
    *out_len = 0;
    out[0] = 0;
    out[1] = 0;
    int32_t kind = pion_win_ops_check_text(path, path_len, 1, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        *out_status = PION_WIN_OPS_E_INVALID_INPUT;
        out[0] = PION_WIN_OPS_FIELD_PATH * 16 + kind;
        return NULL;
    }
#if !defined(_WIN32)
    (void)check_revocation;
    (void)allow_network;
    *out_status = PION_WIN_OPS_E_UNSUPPORTED;
    return NULL;
#else
    wchar_t *w = wide(path, path_len);
    if (w == NULL) {
        *out_status = PION_WIN_OPS_E_NOMEM;
        return NULL;
    }
    WINTRUST_FILE_INFO fi;
    memset(&fi, 0, sizeof fi);
    fi.cbStruct = sizeof fi;
    fi.pcwszFilePath = w;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA wtd;
    memset(&wtd, 0, sizeof wtd);
    wtd.cbStruct = sizeof wtd;
    wtd.dwUIChoice = WTD_UI_NONE;
    wtd.fdwRevocationChecks = check_revocation ? WTD_REVOKE_WHOLECHAIN : WTD_REVOKE_NONE;
    wtd.dwUnionChoice = WTD_CHOICE_FILE;
    wtd.pFile = &fi;
    wtd.dwStateAction = WTD_STATEACTION_VERIFY;
    wtd.dwProvFlags = (check_revocation ? WTD_REVOCATION_CHECK_CHAIN : WTD_REVOCATION_CHECK_NONE) |
                      (allow_network ? 0 : WTD_CACHE_ONLY_URL_RETRIEVAL);
    SetLastError(0);
    LONG st = WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wtd);
    DWORD le = GetLastError();
    uint8_t *rec = NULL;
    pion_win_ops_classify_wvt((int64_t)st, (uint32_t)le, out_status, &out[0], &out[1]);
    if (*out_status == PION_WIN_OPS_OK) {
        out[0] = 0;
        rec = signer_from_state(wtd.hWVTStateData, out_len, out_status, out);
    }
    // Release the verification state on every path.
    wtd.dwStateAction = WTD_STATEACTION_CLOSE;
    (void)WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wtd);
    free(w);
    return rec;
#endif
}

// ---------------------------------------------------------------------------------------------
// UAC elevation
// ---------------------------------------------------------------------------------------------

int32_t pion_win_ops_run_elevated(const uint8_t *exe, int64_t exe_len, const uint8_t *args, int64_t args_len,
                                  const uint8_t *dir, int64_t dir_len, int64_t timeout_ms, int32_t show_window,
                                  int64_t *out) {
    out[0] = 0;
    out[1] = 0;
    int32_t kind = pion_win_ops_check_text(exe, exe_len, 1, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        out[0] = PION_WIN_OPS_FIELD_EXE * 16 + kind;
        return PION_WIN_OPS_E_INVALID_INPUT;
    }
    uint8_t *params = NULL;
    size_t params_len = 0;
    kind = quote_list(args, args_len, &params, &params_len);
    if (kind == -1) {
        return PION_WIN_OPS_E_NOMEM;
    }
    if (kind != 0) {
        out[0] = PION_WIN_OPS_FIELD_ARGS * 16 + kind;
        return PION_WIN_OPS_E_INVALID_INPUT;
    }
    kind = pion_win_ops_check_text(dir, dir_len, 0, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        free(params);
        out[0] = PION_WIN_OPS_FIELD_DIR * 16 + kind;
        return PION_WIN_OPS_E_INVALID_INPUT;
    }
#if !defined(_WIN32)
    (void)timeout_ms;
    (void)show_window;
    free(params);
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w_exe = wide(exe, exe_len);
    wchar_t *w_params = wide(params, (int64_t)params_len);
    wchar_t *w_dir = dir_len > 0 ? wide(dir, dir_len) : NULL;
    free(params);
    int32_t status = PION_WIN_OPS_OK;
    if (w_exe == NULL || w_params == NULL || (dir_len > 0 && w_dir == NULL)) {
        status = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    SHELLEXECUTEINFOW sei;
    memset(&sei, 0, sizeof sei);
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC | SEE_MASK_UNICODE;
    sei.lpVerb = L"runas";
    sei.lpFile = w_exe;
    sei.lpParameters = w_params;
    sei.lpDirectory = (w_dir != NULL && w_dir[0] != 0) ? w_dir : NULL;
    sei.nShow = show_window ? SW_SHOWNORMAL : SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        DWORD err = GetLastError();
        if (err == ERROR_CANCELLED) {
            status = PION_WIN_OPS_E_CANCELLED;
        } else {
            status = win32_missing(err) ? PION_WIN_OPS_E_NOT_FOUND : PION_WIN_OPS_E_OS;
            out[0] = (int64_t)err;
            out[1] = PION_WIN_OPS_STAGE_SHELL_EXECUTE;
        }
        goto done;
    }
    if (sei.hProcess == NULL) {
        status = PION_WIN_OPS_E_OS;
        out[0] = ERROR_INVALID_HANDLE;
        out[1] = PION_WIN_OPS_STAGE_NO_PROCESS;
        goto done;
    }
    DWORD wr;
    if (timeout_ms < 0) {
        wr = WaitForSingleObject(sei.hProcess, INFINITE);
    } else {
        // Waits past 0xFFFFFFFE ms go in slices: 0xFFFFFFFF would mean INFINITE.
        int64_t remaining = timeout_ms;
        for (;;) {
            DWORD slice = remaining > 0xFFFFFFFELL ? 0xFFFFFFFEu : (DWORD)remaining;
            wr = WaitForSingleObject(sei.hProcess, slice);
            remaining -= (int64_t)slice;
            if (wr != WAIT_TIMEOUT || remaining <= 0) {
                break;
            }
        }
    }
    if (wr == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (GetExitCodeProcess(sei.hProcess, &code)) {
            out[0] = (int64_t)code;
        } else {
            status = PION_WIN_OPS_E_OS;
            out[0] = (int64_t)GetLastError();
            out[1] = PION_WIN_OPS_STAGE_EXIT_CODE;
        }
    } else if (wr == WAIT_TIMEOUT) {
        status = PION_WIN_OPS_E_TIMEOUT;
    } else {
        status = PION_WIN_OPS_E_OS;
        out[0] = (int64_t)(wr == WAIT_FAILED ? GetLastError() : wr);
        out[1] = PION_WIN_OPS_STAGE_WAIT;
    }
    CloseHandle(sei.hProcess);
done:
    free(w_exe);
    free(w_params);
    free(w_dir);
    return status;
#endif
}
