// Cross-platform C11 bridge to generic Windows OS primitives (see pion_win_ops.h): Authenticode
// verification with the verified signer's identity, UAC-elevated runs with exit codes, and the
// portable pieces they rest on (strict UTF-8 <-> UTF-16, SHA-1 / SHA-256, `CommandLineToArgvW`
// quoting, the signer record); v0.2.0 adds administrator checks, Known Folders, named mutexes,
// single-handle path security checks, `MoveFileExW`, basic registry access, association change
// notification and waiting for a process by id; v0.3.0 adds the raw command line, `CreateProcessW`
// with a verbatim command line, `.lnk` shortcuts (COM, balanced STA), `ShellExecuteW` open, error
// message boxes, the DLL search order and the system directory. Every buffer is owned by exactly one call; the
// global handle tables cover named mutexes and one SCM session (`g_table_lock`, Windows and C test
// builds only).

#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601 // Windows 7
#endif

#include "pion_win_ops.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <sddl.h>
#include <aclapi.h>
_Static_assert(sizeof(wchar_t) == sizeof(uint16_t), "UTF-16 wchar_t");
#elif defined(PION_WIN_OPS_TESTING)
#include <pthread.h> // the named mutex table, exercised by the C tests off Windows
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

uint8_t *pion_win_ops_decode_reg_sz(const uint8_t *raw, size_t cb, int64_t *out_len, int32_t *out_kind) {
    *out_len = 0;
    *out_kind = 0;
    if (cb > PION_WIN_OPS_MAX_REG_BYTES) {
        *out_kind = PION_WIN_OPS_BAD_TOO_LONG;
        return NULL;
    }
    if ((cb & 1u) != 0 || (raw == NULL && cb > 0)) {
        *out_kind = PION_WIN_OPS_BAD_FORMAT; // an odd byte count is never truncated
        return NULL;
    }
    size_t units = cb / 2;
    // Little-endian code units read byte by byte (no alignment assumed); trailing NULs dropped.
    while (units > 0 && raw[2 * units - 2] == 0 && raw[2 * units - 1] == 0) {
        units--;
    }
    if (units > PION_WIN_OPS_MAX_REG_BYTES / 2 - 1) {
        *out_kind = PION_WIN_OPS_BAD_TOO_LONG; // no room left for the terminator
        return NULL;
    }
    uint16_t *w = malloc((units > 0 ? units : 1) * sizeof(uint16_t));
    if (w == NULL) {
        return NULL; // kind 0
    }
    for (size_t i = 0; i < units; i++) {
        w[i] = (uint16_t)(raw[2 * i] | (uint16_t)raw[2 * i + 1] << 8);
    }
    uint8_t *r = pion_win_ops_utf16_to_utf8(w, (int64_t)units, out_len, out_kind);
    free(w);
    return r;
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
                                  const int64_t units[5], int32_t timestamped, const uint8_t *issuer_cert,
                                  size_t issuer_cert_len, int64_t *out_len, int32_t *out_status, int64_t *out_reason) {
    *out_len = 0;
    *out_reason = 0;
    *out_status = PION_WIN_OPS_E_INVALID_INPUT;
    if ((cert == NULL && cert_len > 0) || (issuer_cert == NULL && issuer_cert_len > 0)) {
        *out_reason = PION_WIN_OPS_FIELD_RECORD * 16 + PION_WIN_OPS_BAD_FORMAT;
        return NULL;
    }
    int has_issuer = issuer_cert != NULL && issuer_cert_len > 0;
    uint8_t *text[5] = {NULL, NULL, NULL, NULL, NULL};
    int64_t text_len[5] = {0, 0, 0, 0, 0};
    uint8_t *result = NULL;
    size_t total = (5 + 40) + (5 + 64) + (5 + 1) + (5 + (has_issuer ? 64 : 0));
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
    if (has_issuer) {
        uint8_t di[32];
        char hi[64];
        pion_win_ops_sha256(issuer_cert, issuer_cert_len, di);
        to_hex(di, 32, hi);
        rec_put(&r, PION_WIN_OPS_TAG_ISSUER_SHA256, hi, 64);
    } else {
        rec_put(&r, PION_WIN_OPS_TAG_ISSUER_SHA256, NULL, 0);
    }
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

// `WaitForSingleObject` for `timeout_ms` (< 0: INFINITE). Waits past 0xFFFFFFFE ms go in slices:
// 0xFFFFFFFF would mean INFINITE.
static DWORD wait_sliced(HANDLE h, int64_t timeout_ms) {
    if (timeout_ms < 0) {
        return WaitForSingleObject(h, INFINITE);
    }
    int64_t remaining = timeout_ms;
    for (;;) {
        DWORD slice = remaining > 0xFFFFFFFELL ? 0xFFFFFFFEu : (DWORD)remaining;
        DWORD wr = WaitForSingleObject(h, slice);
        remaining -= (int64_t)slice;
        if (wr != WAIT_TIMEOUT || remaining <= 0) {
            return wr;
        }
    }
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
    // The issuer: chain element 1 of the same verified state. A chain of one has none (tag 9
    // empty); a longer chain whose element 1 cannot be read is an error, never an empty digest.
    const uint8_t *issuer = NULL;
    size_t issuer_len = 0;
    if (sg->csCertChain >= 2) {
        CRYPT_PROVIDER_CERT *ic = WTHelperGetProvCertFromChain(sg, 1);
        if (ic == NULL || ic->pCert == NULL || ic->pCert->pbCertEncoded == NULL || ic->pCert->cbCertEncoded == 0) {
            DWORD le = GetLastError();
            *out_status = PION_WIN_OPS_E_OS;
            out[0] = le != 0 ? (int64_t)le : ERROR_INVALID_DATA;
            out[1] = PION_WIN_OPS_STAGE_PROVIDER;
            return NULL;
        }
        issuer = ic->pCert->pbCertEncoded;
        issuer_len = ic->pCert->cbCertEncoded;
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
        rec = pion_win_ops_pack_signer(cert->pbCertEncoded, cert->cbCertEncoded, cf, units, timestamped, issuer,
                                       issuer_len, out_len, out_status, &reason);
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

// The shared body of `run_elevated` / `run_elevated_raw`, called once `exe`, the parameters and
// `dir` are valid: `params` is the parameter string (UTF-8). An empty one is passed as an empty
// string when `empty_params_null` is 0 (`run_elevated`, as before) and as NULL otherwise. Off
// Windows: UNSUPPORTED, no side effect.
static int32_t run_elevated_core(const uint8_t *exe, int64_t exe_len, const uint8_t *params, int64_t params_len,
                                 int empty_params_null, const uint8_t *dir, int64_t dir_len, int64_t timeout_ms,
                                 int32_t show_window, int64_t *out) {
#if !defined(_WIN32)
    (void)exe;
    (void)exe_len;
    (void)params;
    (void)params_len;
    (void)empty_params_null;
    (void)dir;
    (void)dir_len;
    (void)timeout_ms;
    (void)show_window;
    (void)out;
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    int params_null = empty_params_null && params_len == 0;
    wchar_t *w_exe = wide(exe, exe_len);
    wchar_t *w_params = params_null ? NULL : wide(params, params_len);
    wchar_t *w_dir = dir_len > 0 ? wide(dir, dir_len) : NULL;
    int32_t status = PION_WIN_OPS_OK;
    if (w_exe == NULL || (!params_null && w_params == NULL) || (dir_len > 0 && w_dir == NULL)) {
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
    DWORD wr = wait_sliced(sei.hProcess, timeout_ms);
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
    int32_t status = run_elevated_core(exe, exe_len, params, (int64_t)params_len, 0, dir, dir_len, timeout_ms,
                                       show_window, out);
    free(params);
    return status;
}

// =============================================================================================
// v0.3.1
// =============================================================================================

int32_t pion_win_ops_run_elevated_raw(const uint8_t *exe, int64_t exe_len, const uint8_t *params,
                                      int64_t params_len, const uint8_t *dir, int64_t dir_len, int64_t timeout_ms,
                                      int32_t show_window, int64_t *out) {
    out[0] = 0;
    out[1] = 0;
    int32_t kind = pion_win_ops_check_text(exe, exe_len, 1, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        out[0] = PION_WIN_OPS_FIELD_EXE * 16 + kind;
        return PION_WIN_OPS_E_INVALID_INPUT;
    }
    kind = pion_win_ops_check_text(params, params_len, 0, PION_WIN_OPS_MAX_CMDLINE);
    if (kind != 0) {
        out[0] = PION_WIN_OPS_FIELD_PARAMETERS * 16 + kind;
        return PION_WIN_OPS_E_INVALID_INPUT;
    }
    kind = pion_win_ops_check_text(dir, dir_len, 0, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        out[0] = PION_WIN_OPS_FIELD_DIR * 16 + kind;
        return PION_WIN_OPS_E_INVALID_INPUT;
    }
    return run_elevated_core(exe, exe_len, params, params_len, 1, dir, dir_len, timeout_ms, show_window, out);
}

// =============================================================================================
// v0.2.0
// =============================================================================================

static int32_t refuse(int64_t *out, int32_t field, int32_t kind) {
    out[0] = (int64_t)field * 16 + kind;
    out[1] = 0;
    return PION_WIN_OPS_E_INVALID_INPUT;
}

static void clear_out(int64_t *out) {
    out[0] = 0;
    out[1] = 0;
}

// ---------------------------------------------------------------------------------------------
// Pure checks: final paths, DOS devices, SIDs and ACL policies
// ---------------------------------------------------------------------------------------------

static int ascii_upper(int c) {
    return (c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c;
}

static int ascii_letter(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Case-insensitive (ASCII) prefix test.
static int has_prefix_ci(const uint8_t *s, size_t n, const char *prefix) {
    size_t k = strlen(prefix);
    if (n < k) {
        return 0;
    }
    for (size_t i = 0; i < k; i++) {
        if (ascii_upper(s[i]) != ascii_upper((unsigned char)prefix[i])) {
            return 0;
        }
    }
    return 1;
}

int32_t pion_win_ops_is_local_final_path(const uint8_t *final_utf8, int64_t len, char out_drive[4]) {
    if (out_drive != NULL) {
        out_drive[0] = 0;
    }
    if (final_utf8 == NULL || len < 7) {
        return 0;
    }
    const uint8_t *p = final_utf8;
    // \\?\X:\ (7 bytes); `\\?\UNC\` and `\\?\Volume{...}` fail the letter / colon test.
    if (p[0] != '\\' || p[1] != '\\' || p[2] != '?' || p[3] != '\\' || !ascii_letter(p[4]) || p[5] != ':' ||
        p[6] != '\\') {
        return 0;
    }
    for (int64_t i = 0; i < len; i++) {
        if (p[i] == 0) {
            return 0;
        }
    }
    if (out_drive != NULL) {
        out_drive[0] = (char)ascii_upper(p[4]);
        out_drive[1] = ':';
        out_drive[2] = '\\';
        out_drive[3] = 0;
    }
    return 1;
}

int32_t pion_win_ops_is_network_dos_device(const uint8_t *dos_utf8, int64_t len) {
    if (dos_utf8 == NULL || len <= 0) {
        return 0;
    }
    // The first string of a multi-sz result.
    size_t n = 0;
    while (n < (size_t)len && dos_utf8[n] != 0) {
        n++;
    }
    static const char *const prefixes[] = {"\\Device\\Mup", "\\Device\\LanmanRedirector", "\\Device\\WebDavRedirector",
                                           "\\??\\UNC\\"};
    for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
        size_t k = strlen(prefixes[i]);
        // `\Device\Mup` must end there or continue with a separator (not `\Device\MupX`).
        if (has_prefix_ci(dos_utf8, n, prefixes[i]) &&
            (prefixes[i][k - 1] == '\\' || n == k || dos_utf8[k] == '\\' || dos_utf8[k] == ';')) {
            return 1;
        }
    }
    return 0;
}

static int hex_digit(uint8_t c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int32_t pion_win_ops_extract_volume_guid_root(const uint8_t *guid_utf8, int64_t len, char out_root[64]) {
    static const char prefix[] = "\\\\?\\Volume{"; // \\?\Volume{ (11 bytes)
    if (out_root != NULL) {
        out_root[0] = 0;
    }
    if (guid_utf8 == NULL || len < PION_WIN_OPS_VOLUME_GUID_ROOT_LEN) {
        return 0;
    }
    for (int64_t i = 0; i < len; i++) {
        if (guid_utf8[i] == 0) {
            return 0;
        }
    }
    const uint8_t *p = guid_utf8;
    if (memcmp(p, prefix, 11) != 0) {
        return 0;
    }
    // 8-4-4-4-12 hex digits at offsets 11..46, hyphens at 19, 24, 29, 34.
    for (int i = 11; i < 47; i++) {
        int hyphen = i == 19 || i == 24 || i == 29 || i == 34;
        if (hyphen ? p[i] != '-' : !hex_digit(p[i])) {
            return 0;
        }
    }
    if (p[47] != '}' || p[48] != '\\') {
        return 0;
    }
    if (out_root != NULL) {
        memcpy(out_root, p, PION_WIN_OPS_VOLUME_GUID_ROOT_LEN);
        out_root[PION_WIN_OPS_VOLUME_GUID_ROOT_LEN] = 0;
    }
    return 1;
}

static int str_eq_ci(const char *a, const char *b) {
    for (;; a++, b++) {
        if (ascii_upper((unsigned char)*a) != ascii_upper((unsigned char)*b)) {
            return 0;
        }
        if (*a == 0) {
            return 1;
        }
    }
}

#define SID_SYSTEM "S-1-5-18"
#define SID_ADMINISTRATORS "S-1-5-32-544"
#define SID_TRUSTED_INSTALLER "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464"
#define SID_CREATOR_OWNER "S-1-3-0"

int32_t pion_win_ops_is_admin_sid(const char *sid) {
    if (sid == NULL) {
        return 0;
    }
    return str_eq_ci(sid, SID_SYSTEM) || str_eq_ci(sid, SID_ADMINISTRATORS) || str_eq_ci(sid, SID_TRUSTED_INSTALLER);
}

int32_t pion_win_ops_check_acl_policy(const char *owner_sid, const pion_win_ops_ace_info_t *aces, size_t count,
                                      int32_t policy) {
    uint32_t allowed;
    if (policy == PION_WIN_OPS_POLICY_ADMIN_ONLY) {
        allowed = 0;
    } else if (policy == PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC) {
        allowed = PION_WIN_OPS_MASK_NON_ADMIN_READ_EXEC;
    } else if (policy == PION_WIN_OPS_POLICY_MANAGED_PARENT) {
        allowed = PION_WIN_OPS_MASK_MANAGED_PARENT;
    } else {
        return PION_WIN_OPS_ACL_MALFORMED;
    }
    if (!pion_win_ops_is_admin_sid(owner_sid)) {
        return PION_WIN_OPS_ACL_OWNER;
    }
    if (aces == NULL && count > 0) {
        return PION_WIN_OPS_ACL_MALFORMED;
    }
    for (size_t i = 0; i < count; i++) {
        const pion_win_ops_ace_info_t *a = &aces[i];
        if (a->type == PION_WIN_OPS_ACE_DENIED) {
            continue; // a deny ACE only takes access away
        }
        if (a->type != PION_WIN_OPS_ACE_ALLOWED) {
            return PION_WIN_OPS_ACL_ACE_TYPE; // object, callback, compound or unknown ACEs
        }
        if (policy == PION_WIN_OPS_POLICY_MANAGED_PARENT && (a->flags & PION_WIN_OPS_ACE_INHERIT_ONLY) != 0) {
            continue; // applies to children only
        }
        if (a->sid == NULL) {
            return PION_WIN_OPS_ACL_MALFORMED;
        }
        if (pion_win_ops_is_admin_sid(a->sid)) {
            continue;
        }
        if (policy == PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC && str_eq_ci(a->sid, SID_CREATOR_OWNER)) {
            if ((a->flags & PION_WIN_OPS_ACE_INHERIT_ONLY) != 0) {
                continue;
            }
            return PION_WIN_OPS_ACL_CREATOR_OWNER;
        }
        if ((a->mask & ~allowed) != 0) {
            return PION_WIN_OPS_ACL_NON_ADMIN_MASK;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Named mutex handle table (Windows, and C test builds on every platform)
// ---------------------------------------------------------------------------------------------
//
// Handles are `generation << 16 | (slot + 1)`; each slot carries one atomic word
// `generation << 17 | closing << 16 | inflight` (the fs_ops model). Each slot also holds the
// owning thread's id and a `SYNCHRONIZE` handle to that thread (`OpenThread`), signalled exactly
// when the thread has ended. `release` first uses that retained handle to tell whether the owner
// has exited and compares thread ids only while it is still alive (a thread id is unique while
// the thread runs). `release` checks the handle under `g_table_lock`; when the owner has ended the slot
// is reclaimed (closing, drained, both OS handles closed outside every lock with no
// `ReleaseMutex`: the kernel already abandoned the mutex) and the call is BAD_HANDLE; another live
// thread is WRONG_THREAD; otherwise it sets `closing`, waits on `g_table_cond` until `inflight`
// drains, detaches the OS handles, then releases / closes them outside every lock and finally
// frees the slot (retired once its generation is exhausted, never wrapped). `mx_register`
// reclaims every dead-owner slot the same way when it finds the table full, so threads that end
// without releasing never exhaust it.

#if defined(_WIN32) || defined(PION_WIN_OPS_TESTING)

#if defined(__GNUC__) || defined(__clang__)
#define MX_MAYBE_UNUSED __attribute__((unused))
#else
#define MX_MAYBE_UNUSED
#endif

#if defined(_WIN32)
typedef SRWLOCK mx_lock_t;
typedef CONDITION_VARIABLE mx_cond_t;
#define MX_LOCK_INIT SRWLOCK_INIT
#define MX_COND_INIT CONDITION_VARIABLE_INIT
static void mx_lock(mx_lock_t *l) { AcquireSRWLockExclusive(l); }
static void mx_unlock(mx_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void mx_cond_wait(mx_cond_t *c, mx_lock_t *l) { SleepConditionVariableSRW(c, l, INFINITE, 0); }
MX_MAYBE_UNUSED static void mx_cond_broadcast(mx_cond_t *c) { WakeAllConditionVariable(c); }
#else
typedef pthread_mutex_t mx_lock_t;
typedef pthread_cond_t mx_cond_t;
#define MX_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define MX_COND_INIT PTHREAD_COND_INITIALIZER
static void mx_lock(mx_lock_t *l) { pthread_mutex_lock(l); }
static void mx_unlock(mx_lock_t *l) { pthread_mutex_unlock(l); }
static void mx_cond_wait(mx_cond_t *c, mx_lock_t *l) { pthread_cond_wait(c, l); }
MX_MAYBE_UNUSED static void mx_cond_broadcast(mx_cond_t *c) { pthread_cond_broadcast(c); }
#endif

#if defined(_MSC_VER) && !defined(__clang__)
static uint64_t mx_load(volatile uint64_t *p) { return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0); }
static void mx_store(volatile uint64_t *p, uint64_t v) { InterlockedExchange64((volatile LONG64 *)p, (LONG64)v); }
static int mx_cas(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    LONG64 prev = InterlockedCompareExchange64((volatile LONG64 *)p, (LONG64)desired, (LONG64)*expected);
    if ((uint64_t)prev == *expected) {
        return 1;
    }
    *expected = (uint64_t)prev;
    return 0;
}
MX_MAYBE_UNUSED static uint64_t mx_fetch_sub(volatile uint64_t *p, uint64_t v) {
    return (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)p, -(LONG64)v);
}
#else
static uint64_t mx_load(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void mx_store(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int mx_cas(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    return __atomic_compare_exchange_n(p, expected, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
MX_MAYBE_UNUSED static uint64_t mx_fetch_sub(volatile uint64_t *p, uint64_t v) { return __atomic_fetch_sub(p, v, __ATOMIC_ACQ_REL); }
#endif

#define MX_SLOTS 1024u
#define MX_MAX_GEN (((uint64_t)1u << 47) - 1u)
#define MX_CLOSING ((uint64_t)1u << 16)
#define MX_INFLIGHT ((uint64_t)0xFFFFu)
#define MX_GEN_SHIFT 17

typedef struct {
    volatile uint64_t state; // generation << 17 | closing << 16 | inflight
    uintptr_t os;            // the OS mutex handle (g_table_lock)
    uintptr_t owner_thread;  // SYNCHRONIZE handle to the acquiring thread (g_table_lock)
    uint64_t owner_tid;      // the acquiring thread (fixed while the generation lives)
    uint64_t gen;            // last generation handed out (g_table_lock)
    uint8_t in_use;          // g_table_lock
    uint8_t retired;         // g_table_lock
    uint8_t fake;            // test registration: fake OS handles (PION_WIN_OPS_TESTING only)
} mx_slot_t;

static mx_lock_t g_table_lock = MX_LOCK_INIT;
static mx_cond_t g_table_cond = MX_COND_INIT;
static mx_slot_t g_mx[MX_SLOTS];
static uint32_t g_mx_hint = 0;

// OS operations on a slot's handles. Test registrations (`fake`) never reach the OS: thread
// liveness comes from a test-controlled table and every release / close is counted instead.
#ifdef PION_WIN_OPS_TESTING
#define MX_FAKE_THREADS 4096u
static volatile uint8_t g_fake_dead[MX_FAKE_THREADS];
static volatile uint64_t g_fake_releases, g_fake_os_closes, g_fake_thread_closes;
static void mx_count(volatile uint64_t *c) { __atomic_add_fetch(c, 1u, __ATOMIC_SEQ_CST); }
#endif

static int mx_owner_dead(int fake, uintptr_t thread) {
    (void)fake;
#ifdef PION_WIN_OPS_TESTING
    if (fake) {
        return thread < MX_FAKE_THREADS && __atomic_load_n(&g_fake_dead[thread], __ATOMIC_SEQ_CST) != 0;
    }
#endif
#if defined(_WIN32)
    return WaitForSingleObject((HANDLE)thread, 0) == WAIT_OBJECT_0;
#else
    (void)thread;
    return 0;
#endif
}

// ReleaseMutex: 0 or the Win32 error.
static uint32_t mx_os_release(int fake, uintptr_t os) {
    (void)fake;
#ifdef PION_WIN_OPS_TESTING
    if (fake) {
        mx_count(&g_fake_releases);
        return 0;
    }
#endif
#if defined(_WIN32)
    return ReleaseMutex((HANDLE)os) ? 0u : (uint32_t)GetLastError();
#else
    (void)os;
    return 0;
#endif
}

static void mx_os_close(int fake, uintptr_t os, uintptr_t thread) {
    (void)fake;
#ifdef PION_WIN_OPS_TESTING
    if (fake) {
        mx_count(&g_fake_os_closes);
        mx_count(&g_fake_thread_closes);
        return;
    }
#endif
#if defined(_WIN32)
    CloseHandle((HANDLE)os);
    CloseHandle((HANDLE)thread);
#else
    (void)os;
    (void)thread;
#endif
}

static int mx_decode(int64_t h, uint32_t *slot, uint64_t *gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t raw = (uint32_t)(u & 0xFFFFu);
    uint64_t g = u >> 16;
    if (raw == 0 || raw > MX_SLOTS || g == 0 || g > MX_MAX_GEN) {
        return 0;
    }
    *slot = raw - 1u;
    *gen = g;
    return 1;
}

static void mx_finish(uint32_t idx);

// Takes a free slot (g_table_lock held); 0 when there is none.
static int64_t mx_take(uintptr_t os, uintptr_t owner_thread, uint64_t owner_tid, int fake) {
    for (uint32_t n = 0; n < MX_SLOTS; n++) {
        uint32_t i = (g_mx_hint + n) % MX_SLOTS;
        mx_slot_t *s = &g_mx[i];
        if (s->in_use || s->retired) {
            continue;
        }
        uint64_t gen = s->gen + 1u;
        s->gen = gen;
        s->os = os;
        s->owner_thread = owner_thread;
        s->owner_tid = owner_tid;
        s->fake = (uint8_t)(fake != 0);
        s->in_use = 1;
        mx_store(&s->state, gen << MX_GEN_SHIFT);
        g_mx_hint = (i + 1u) % MX_SLOTS;
        return (int64_t)((gen << 16) | (uint64_t)(i + 1u));
    }
    return 0;
}

// Reclaims every slot whose owner thread has ended (g_table_lock held on entry and on return):
// marks them closing under the lock (only idle ones: no pin in flight), detaches both OS handles,
// closes them outside the lock with no ReleaseMutex (the kernel abandoned the mutex when its
// owner ended), then frees the slots. Returns how many were reclaimed.
static uint32_t mx_reclaim_dead_locked(void) {
    uint32_t idx[64];
    uintptr_t os[64], thr[64];
    uint8_t fake[64];
    uint32_t total = 0;
    for (;;) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < MX_SLOTS && n < 64u; i++) {
            mx_slot_t *s = &g_mx[i];
            if (!s->in_use) {
                continue;
            }
            uint64_t st = mx_load(&s->state);
            if ((st & MX_CLOSING) != 0 || (st & MX_INFLIGHT) != 0 || !mx_owner_dead(s->fake, s->owner_thread)) {
                continue;
            }
            if (!mx_cas(&s->state, &st, st | MX_CLOSING)) {
                continue; // a pin raced in: leave it for the next pass
            }
            idx[n] = i;
            os[n] = s->os;
            thr[n] = s->owner_thread;
            fake[n] = s->fake;
            s->os = 0;
            s->owner_thread = 0;
            n++;
        }
        if (n == 0) {
            return total;
        }
        mx_unlock(&g_table_lock);
        for (uint32_t k = 0; k < n; k++) {
            mx_os_close(fake[k], os[k], thr[k]);
        }
        for (uint32_t k = 0; k < n; k++) {
            mx_finish(idx[k]);
        }
        total += n;
        mx_lock(&g_table_lock);
    }
}

// Publishes an acquired OS mutex and a SYNCHRONIZE handle to its owner thread; 0 when the table
// is full even after reclaiming dead owners' slots (the caller releases and closes both).
static int64_t mx_register(uintptr_t os, uintptr_t owner_thread, uint64_t owner_tid, int fake) {
    mx_lock(&g_table_lock);
    int64_t handle = mx_take(os, owner_thread, owner_tid, fake);
    if (handle == 0 && mx_reclaim_dead_locked() > 0) {
        handle = mx_take(os, owner_thread, owner_tid, fake);
    }
    mx_unlock(&g_table_lock);
    return handle;
}

// A release: validates the handle; reclaims the slot (BAD_HANDLE, no ReleaseMutex) when the
// owner thread has ended; refuses another live thread (WRONG_THREAD, nothing changes); otherwise
// marks it closing, drains pins, detaches the OS handles and releases / closes them outside every
// lock before freeing the slot. `*out_os` = the mutex handle released (0 unless OK); `*out_err` =
// the ReleaseMutex error (0 when it succeeded).
static int32_t mx_release(int64_t h, uint64_t tid, uintptr_t *out_os, uint32_t *out_err) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    *out_os = 0;
    *out_err = 0;
    if (!mx_decode(h, &idx, &gen)) {
        return PION_WIN_OPS_E_BAD_HANDLE;
    }
    mx_slot_t *s = &g_mx[idx];
    mx_lock(&g_table_lock);
    uint64_t st = mx_load(&s->state);
    int dead = 0;
    for (;;) {
        if (!s->in_use || (st >> MX_GEN_SHIFT) != gen || (st & MX_CLOSING) != 0) {
            mx_unlock(&g_table_lock);
            return PION_WIN_OPS_E_BAD_HANDLE;
        }
        // The retained thread handle says whether the owner has exited; only while it is alive is
        // its id compared (a thread id is unique while the thread runs).
        dead = mx_owner_dead(s->fake, s->owner_thread);
        if (!dead && s->owner_tid != tid) {
            // Never marked closing: the owner can still release it.
            mx_unlock(&g_table_lock);
            return PION_WIN_OPS_E_WRONG_THREAD;
        }
        if (mx_cas(&s->state, &st, st | MX_CLOSING)) {
            break;
        }
    }
    while ((mx_load(&s->state) & MX_INFLIGHT) != 0) {
        mx_cond_wait(&g_table_cond, &g_table_lock);
    }
    uintptr_t os = s->os, thr = s->owner_thread;
    int fake = s->fake;
    s->os = 0;
    s->owner_thread = 0;
    mx_unlock(&g_table_lock);
    // Outside every lock.
    if (!dead) {
        *out_err = mx_os_release(fake, os);
        *out_os = os;
    }
    mx_os_close(fake, os, thr);
    mx_finish(idx);
    return dead ? PION_WIN_OPS_E_BAD_HANDLE : PION_WIN_OPS_OK;
}

static void mx_finish(uint32_t idx) {
    mx_slot_t *s = &g_mx[idx];
    mx_lock(&g_table_lock);
    s->in_use = 0;
    if (s->gen >= MX_MAX_GEN) {
        s->retired = 1;
    } else if (idx < g_mx_hint) {
        g_mx_hint = idx;
    }
    mx_unlock(&g_table_lock);
}

// Pins a live handle (one CAS), as an operation in flight on the mutex does; `release` drains
// every pin before it releases the OS handle. Only the C test hooks pin today.
MX_MAYBE_UNUSED static mx_slot_t *mx_pin(int64_t h) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!mx_decode(h, &idx, &gen)) {
        return NULL;
    }
    mx_slot_t *s = &g_mx[idx];
    uint64_t st = mx_load(&s->state);
    for (;;) {
        if ((st >> MX_GEN_SHIFT) != gen || (st & MX_CLOSING) != 0 || (st & MX_INFLIGHT) == MX_INFLIGHT) {
            return NULL;
        }
        if (mx_cas(&s->state, &st, st + 1u)) {
            return s;
        }
    }
}

MX_MAYBE_UNUSED static void mx_unpin(mx_slot_t *s) {
    uint64_t prev = mx_fetch_sub(&s->state, 1u);
    if ((prev & MX_CLOSING) != 0 && (prev & MX_INFLIGHT) == 1u) {
        // The releaser re-reads `inflight` under g_table_lock before waiting.
        mx_lock(&g_table_lock);
        mx_cond_broadcast(&g_table_cond);
        mx_unlock(&g_table_lock);
    }
}

#ifdef PION_WIN_OPS_TESTING
int64_t pion_win_ops_test_mutex_register(uintptr_t os_handle, uint64_t owner_tid) {
    // The fake thread token is the thread id itself (see pion_win_ops_test_mutex_set_thread_dead).
    return mx_register(os_handle, (uintptr_t)owner_tid, owner_tid, 1);
}

int32_t pion_win_ops_test_mutex_set_thread_dead(uint64_t tid, int32_t dead) {
    if (tid >= MX_FAKE_THREADS) {
        return -1;
    }
    __atomic_store_n(&g_fake_dead[tid], (uint8_t)(dead != 0), __ATOMIC_SEQ_CST);
    return 0;
}

void pion_win_ops_test_mutex_counters(uint64_t out[3]) {
    out[0] = __atomic_load_n(&g_fake_releases, __ATOMIC_SEQ_CST);
    out[1] = __atomic_load_n(&g_fake_os_closes, __ATOMIC_SEQ_CST);
    out[2] = __atomic_load_n(&g_fake_thread_closes, __ATOMIC_SEQ_CST);
}

int32_t pion_win_ops_test_mutex_pin(int64_t handle) {
    return mx_pin(handle) != NULL ? PION_WIN_OPS_OK : PION_WIN_OPS_E_BAD_HANDLE;
}

void pion_win_ops_test_mutex_unpin(int64_t handle) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (mx_decode(handle, &idx, &gen)) {
        mx_unpin(&g_mx[idx]);
    }
}

int32_t pion_win_ops_test_mutex_release(int64_t handle, uint64_t tid, uintptr_t *out_os) {
    uint32_t err = 0;
    return mx_release(handle, tid, out_os, &err);
}

int32_t pion_win_ops_test_mutex_set_slot_gen(uint32_t slot, uint64_t gen) {
    if (slot >= MX_SLOTS || gen >= MX_MAX_GEN) {
        return -1;
    }
    mx_lock(&g_table_lock);
    int32_t rc = -1;
    if (!g_mx[slot].in_use) {
        g_mx[slot].gen = gen;
        g_mx[slot].retired = 0;
        rc = 0;
    }
    mx_unlock(&g_table_lock);
    return rc;
}
#endif // PION_WIN_OPS_TESTING

#endif // _WIN32 || PION_WIN_OPS_TESTING

// ---------------------------------------------------------------------------------------------
// Windows helpers
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)

static int32_t os_fail(int64_t *out, DWORD err, int32_t stage) {
    out[0] = (int64_t)err;
    out[1] = stage;
    if (err == ERROR_NOT_ENOUGH_MEMORY || err == ERROR_OUTOFMEMORY) {
        return PION_WIN_OPS_E_NOMEM;
    }
    return win32_missing(err) ? PION_WIN_OPS_E_NOT_FOUND : PION_WIN_OPS_E_OS;
}

// Strict UTF-16 -> UTF-8 of `n` units; NULL with `*status` set (OS ERROR_INVALID_DATA for text
// the bridge refuses: lone surrogates, NUL).
static uint8_t *narrow(const wchar_t *w, size_t n, int64_t *out_len, int32_t *status, int64_t *out, int32_t stage) {
    int32_t kind = 0;
    uint8_t *s = pion_win_ops_utf16_to_utf8((const uint16_t *)w, (int64_t)n, out_len, &kind);
    if (s == NULL) {
        if (kind == 0) {
            *status = PION_WIN_OPS_E_NOMEM;
        } else {
            *status = PION_WIN_OPS_E_OS;
            out[0] = ERROR_INVALID_DATA;
            out[1] = stage;
        }
    }
    return s;
}

static HKEY hive_root(int32_t hive) {
    return hive == PION_WIN_OPS_HIVE_LOCAL_MACHINE ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
}

#endif // _WIN32

// ---------------------------------------------------------------------------------------------
// is_admin, known_folder
// ---------------------------------------------------------------------------------------------

int32_t pion_win_ops_is_admin(int64_t *out) {
    clear_out(out);
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    out[0] = IsUserAnAdmin() ? 1 : 0;
    return PION_WIN_OPS_OK;
#endif
}

#if defined(_WIN32)
// Local copies of the Known Folder IDs (no `uuid` import library), in PION_WIN_OPS_FOLDER_* order.
static const GUID PION_WIN_OPS_FOLDER_IDS[PION_WIN_OPS_FOLDER_COUNT] = {
    {0x905E63B6, 0xC1BF, 0x494E, {0xB2, 0x9C, 0x65, 0xB7, 0x32, 0xD3, 0xD2, 0x1A}}, // ProgramFiles
    {0x6D809377, 0x6AF0, 0x444B, {0x89, 0x57, 0xA3, 0x77, 0x3F, 0x02, 0x20, 0x0E}}, // ProgramFilesX64
    {0x62AB5D82, 0xFDC1, 0x4DC3, {0xA9, 0xDD, 0x07, 0x0D, 0x1D, 0x49, 0x5D, 0x97}}, // ProgramData
    {0xF1B32785, 0x6FBA, 0x4FCF, {0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91}}, // LocalAppData
    {0x5E6C858F, 0x0E22, 0x4760, {0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71, 0x73}}, // Profile
    {0xB4BFCC3A, 0xDB2C, 0x424C, {0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41}}, // Desktop
    {0xA77F5D77, 0x2E2B, 0x44C3, {0xA6, 0xA2, 0xAB, 0xA6, 0x01, 0x05, 0x4A, 0x51}}, // Programs
    {0x0139D44E, 0x6AFE, 0x49F2, {0x86, 0x90, 0x3D, 0xAF, 0xCA, 0xE6, 0xFF, 0xB8}}, // CommonPrograms
    {0xC4AA340D, 0xF20F, 0x4863, {0xAF, 0xEF, 0xF8, 0x7E, 0xF2, 0xE6, 0xBA, 0x25}}, // PublicDesktop
};
#endif

uint8_t *pion_win_ops_known_folder(int32_t folder, int64_t *out_len, int32_t *out_status, int64_t *out) {
    *out_len = 0;
    clear_out(out);
    if (folder < 0 || folder >= PION_WIN_OPS_FOLDER_COUNT) {
        *out_status = refuse(out, PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE);
        return NULL;
    }
#if !defined(_WIN32)
    *out_status = PION_WIN_OPS_E_UNSUPPORTED;
    return NULL;
#else
    PWSTR w = NULL;
    HRESULT hr = SHGetKnownFolderPath(&PION_WIN_OPS_FOLDER_IDS[folder], 0, NULL, &w);
    uint8_t *s = NULL;
    if (FAILED(hr) || w == NULL) {
        uint32_t code = (uint32_t)hr;
        out[0] = sext32(code);
        out[1] = PION_WIN_OPS_STAGE_KNOWN_FOLDER;
        *out_status = win32_missing(code) ? PION_WIN_OPS_E_NOT_FOUND : PION_WIN_OPS_E_OS;
    } else {
        *out_status = PION_WIN_OPS_OK;
        s = narrow(w, wcslen(w), out_len, out_status, out, PION_WIN_OPS_STAGE_KNOWN_FOLDER);
    }
    if (w != NULL) {
        CoTaskMemFree(w);
    }
    return s;
#endif
}

// ---------------------------------------------------------------------------------------------
// Named mutexes
// ---------------------------------------------------------------------------------------------

int32_t pion_win_ops_mutex_try_acquire(const uint8_t *name, int64_t name_len, int64_t *out) {
    clear_out(out);
    int32_t kind = pion_win_ops_check_text(name, name_len, 1, PION_WIN_OPS_MAX_MUTEX_NAME);
    if (kind != 0) {
        return refuse(out, PION_WIN_OPS_FIELD_NAME, kind);
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w = wide(name, name_len);
    if (w == NULL) {
        return PION_WIN_OPS_E_NOMEM;
    }
    HANDLE h = CreateMutexW(NULL, FALSE, w);
    DWORD err = GetLastError();
    free(w);
    if (h == NULL) {
        return os_fail(out, err, PION_WIN_OPS_STAGE_CREATE_MUTEX);
    }
    DWORD wr = WaitForSingleObject(h, 0);
    if (wr == WAIT_TIMEOUT) {
        CloseHandle(h);
        return PION_WIN_OPS_OK; // out[0] = 0: held by another owner
    }
    if (wr != WAIT_OBJECT_0 && wr != WAIT_ABANDONED) {
        err = wr == WAIT_FAILED ? GetLastError() : wr;
        CloseHandle(h);
        return os_fail(out, err, PION_WIN_OPS_STAGE_WAIT_MUTEX);
    }
    // A SYNCHRONIZE handle to this thread, signalled exactly when it has ended: `release` checks it
    // first and compares thread ids only while the owner is alive (an id is unique while its
    // thread runs); once it has ended the slot can be reclaimed.
    DWORD tid = GetCurrentThreadId();
    HANDLE thr = OpenThread(SYNCHRONIZE, FALSE, tid);
    if (thr == NULL) {
        err = GetLastError();
        ReleaseMutex(h);
        CloseHandle(h);
        return os_fail(out, err, PION_WIN_OPS_STAGE_OPEN_THREAD);
    }
    int64_t handle = mx_register((uintptr_t)h, (uintptr_t)thr, (uint64_t)tid, 0);
    if (handle == 0) {
        ReleaseMutex(h);
        CloseHandle(h);
        CloseHandle(thr);
        out[0] = ERROR_TOO_MANY_OPEN_FILES;
        out[1] = PION_WIN_OPS_STAGE_TABLE_FULL;
        return PION_WIN_OPS_E_OS;
    }
    out[0] = handle;
    return PION_WIN_OPS_OK;
#endif
}

int32_t pion_win_ops_mutex_release(int64_t handle, int64_t *out) {
    clear_out(out);
#if !defined(_WIN32)
    (void)handle;
    return PION_WIN_OPS_E_BAD_HANDLE; // no handle is ever issued off Windows
#else
    uintptr_t os = 0;
    uint32_t err = 0;
    int32_t st = mx_release(handle, (uint64_t)GetCurrentThreadId(), &os, &err);
    if (st == PION_WIN_OPS_E_WRONG_THREAD) {
        out[0] = ERROR_NOT_OWNER;
        out[1] = PION_WIN_OPS_STAGE_RELEASE_MUTEX;
        return st;
    }
    if (st != PION_WIN_OPS_OK) {
        return st;
    }
    if (err != 0) {
        return os_fail(out, (DWORD)err, PION_WIN_OPS_STAGE_RELEASE_MUTEX);
    }
    return PION_WIN_OPS_OK;
#endif
}

// ---------------------------------------------------------------------------------------------
// Path security
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)

// A SID as a malloc'd ASCII string (`ConvertSidToStringSidW`, LocalFree'd). 0 or a Win32 error.
static DWORD sid_string(PSID sid, char **out) {
    *out = NULL;
    LPWSTR w = NULL;
    if (!ConvertSidToStringSidW(sid, &w)) {
        return GetLastError();
    }
    size_t n = wcslen(w);
    char *s = malloc(n + 1);
    DWORD err = 0;
    if (s == NULL) {
        err = ERROR_NOT_ENOUGH_MEMORY;
    } else {
        for (size_t i = 0; i < n; i++) {
            if (w[i] == 0 || w[i] > 0x7F) {
                err = ERROR_INVALID_DATA;
                break;
            }
            s[i] = (char)w[i];
        }
        s[n] = 0;
    }
    LocalFree(w);
    if (err != 0) {
        free(s);
        return err;
    }
    *out = s;
    return 0;
}

static int32_t unsafe(int64_t *out, int32_t reason, int32_t stage) {
    out[0] = reason;
    out[1] = stage;
    return PION_WIN_OPS_E_UNSAFE_ACL;
}

// Owner + DACL of the open handle against `policy`.
static int32_t check_handle_acl(HANDLE h, int32_t policy, int64_t *out) {
    PSID owner = NULL;
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD err = GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner,
                                NULL, &dacl, NULL, &sd);
    if (err != ERROR_SUCCESS) {
        if (sd != NULL) {
            LocalFree(sd);
        }
        if (err == ERROR_ACCESS_DENIED) {
            return unsafe(out, PION_WIN_OPS_ACL_ACCESS_DENIED, PION_WIN_OPS_STAGE_SECURITY_INFO);
        }
        return os_fail(out, err, PION_WIN_OPS_STAGE_SECURITY_INFO);
    }
    int32_t st = PION_WIN_OPS_OK;
    char *owner_s = NULL;
    pion_win_ops_ace_info_t *aces = NULL;
    DWORD count = 0;
    if (owner == NULL) {
        st = unsafe(out, PION_WIN_OPS_ACL_OWNER, PION_WIN_OPS_STAGE_ACL);
        goto done;
    }
    if (dacl == NULL) {
        st = unsafe(out, PION_WIN_OPS_ACL_NO_DACL, PION_WIN_OPS_STAGE_ACL);
        goto done;
    }
    err = sid_string(owner, &owner_s);
    if (err != 0) {
        st = os_fail(out, err, PION_WIN_OPS_STAGE_ACL);
        goto done;
    }
    ACL_SIZE_INFORMATION asi;
    memset(&asi, 0, sizeof asi);
    if (!GetAclInformation(dacl, &asi, sizeof asi, AclSizeInformation)) {
        st = os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_ACL);
        goto done;
    }
    if (asi.AceCount > 0) {
        aces = calloc(asi.AceCount, sizeof *aces);
        if (aces == NULL) {
            st = PION_WIN_OPS_E_NOMEM;
            goto done;
        }
    }
    for (DWORD i = 0; i < asi.AceCount; i++) {
        void *p = NULL;
        if (!GetAce(dacl, i, &p) || p == NULL) {
            st = unsafe(out, PION_WIN_OPS_ACL_MALFORMED, PION_WIN_OPS_STAGE_ACL);
            goto done;
        }
        const ACE_HEADER *hd = (const ACE_HEADER *)p;
        if (hd->AceSize < sizeof(ACE_HEADER)) {
            st = unsafe(out, PION_WIN_OPS_ACL_MALFORMED, PION_WIN_OPS_STAGE_ACL);
            goto done;
        }
        pion_win_ops_ace_info_t *a = &aces[count++];
        a->type = hd->AceType;
        a->flags = hd->AceFlags;
        if (hd->AceType == ACCESS_ALLOWED_ACE_TYPE || hd->AceType == ACCESS_DENIED_ACE_TYPE) {
            // ACCESS_ALLOWED_ACE and ACCESS_DENIED_ACE share the layout: header, mask, SID.
            size_t sid_off = offsetof(ACCESS_ALLOWED_ACE, SidStart);
            if ((size_t)hd->AceSize < sid_off + 8) {
                st = unsafe(out, PION_WIN_OPS_ACL_MALFORMED, PION_WIN_OPS_STAGE_ACL);
                goto done;
            }
            const ACCESS_ALLOWED_ACE *ace = (const ACCESS_ALLOWED_ACE *)p;
            a->mask = ace->Mask;
            if (hd->AceType == ACCESS_ALLOWED_ACE_TYPE) {
                PSID sid = (PSID)&((ACCESS_ALLOWED_ACE *)p)->SidStart;
                if (!IsValidSid(sid) || GetLengthSid(sid) > (DWORD)hd->AceSize - (DWORD)sid_off) {
                    st = unsafe(out, PION_WIN_OPS_ACL_MALFORMED, PION_WIN_OPS_STAGE_ACL);
                    goto done;
                }
                char *s = NULL;
                err = sid_string(sid, &s);
                if (err != 0) {
                    st = os_fail(out, err, PION_WIN_OPS_STAGE_ACL);
                    goto done;
                }
                a->sid = s;
            }
        }
    }
    int32_t reason = pion_win_ops_check_acl_policy(owner_s, aces, count, policy);
    if (reason != 0) {
        st = unsafe(out, reason, PION_WIN_OPS_STAGE_ACL);
    }
done:
    for (DWORD i = 0; i < count; i++) {
        free((void *)aces[i].sid);
    }
    free(aces);
    free(owner_s);
    LocalFree(sd);
    return st;
}

// `GetFinalPathNameByHandleW(FILE_NAME_NORMALIZED | volume)` (`VOLUME_NAME_DOS` or
// `VOLUME_NAME_GUID`) grown until it fits, as UTF-8. NULL with `*status` set (`stage`).
static uint8_t *final_path(HANDLE h, DWORD volume, int32_t stage, int64_t *len, int32_t *status, int64_t *out) {
    DWORD cap = MAX_PATH + 1;
    for (int attempt = 0; attempt < 8; attempt++) {
        wchar_t *buf = malloc((size_t)cap * sizeof(wchar_t));
        if (buf == NULL) {
            *status = PION_WIN_OPS_E_NOMEM;
            return NULL;
        }
        DWORD n = GetFinalPathNameByHandleW(h, buf, cap, FILE_NAME_NORMALIZED | volume);
        if (n == 0) {
            DWORD err = GetLastError();
            free(buf);
            *status = os_fail(out, err, stage);
            return NULL;
        }
        if (n < cap) {
            uint8_t *s = narrow(buf, n, len, status, out, stage);
            free(buf);
            return s;
        }
        free(buf);
        cap = n + 1; // n is the size needed, terminator included; +1 guards a racing rename
    }
    *status = os_fail(out, ERROR_INSUFFICIENT_BUFFER, stage);
    return NULL;
}

// The first string `QueryDosDeviceW("X:")` maps the drive to, as UTF-8 (grown until it fits).
static uint8_t *dos_device(const char drive[4], int64_t *len, int32_t *status, int64_t *out) {
    wchar_t dev[3] = {(wchar_t)drive[0], L':', 0};
    DWORD cap = 512;
    for (;;) {
        wchar_t *buf = malloc((size_t)cap * sizeof(wchar_t));
        if (buf == NULL) {
            *status = PION_WIN_OPS_E_NOMEM;
            return NULL;
        }
        DWORD n = QueryDosDeviceW(dev, buf, cap);
        if (n == 0) {
            DWORD err = GetLastError();
            free(buf);
            if (err == ERROR_INSUFFICIENT_BUFFER && cap < 65536) {
                cap *= 2;
                continue;
            }
            *status = os_fail(out, err, PION_WIN_OPS_STAGE_QUERY_DOS_DEVICE);
            return NULL;
        }
        size_t first = 0;
        while (first < n && buf[first] != 0) {
            first++;
        }
        uint8_t *s = narrow(buf, first, len, status, out, PION_WIN_OPS_STAGE_QUERY_DOS_DEVICE);
        free(buf);
        return s;
    }
}

static int32_t path_security(const wchar_t *w, int32_t require_dir, int32_t policy, int64_t *out) {
    // One handle for every check. FILE_READ_ATTRIBUTES is what GetFileInformationByHandle needs
    // besides READ_CONTROL for the security descriptor.
    HANDLE h = CreateFileW(w, READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) {
            return unsafe(out, PION_WIN_OPS_ACL_ACCESS_DENIED, PION_WIN_OPS_STAGE_OPEN_PATH);
        }
        return os_fail(out, err, PION_WIN_OPS_STAGE_OPEN_PATH);
    }
    int32_t st = PION_WIN_OPS_OK;
    uint8_t *fin = NULL, *dev = NULL, *vol = NULL;
    BY_HANDLE_FILE_INFORMATION info;
    memset(&info, 0, sizeof info);
    if (!GetFileInformationByHandle(h, &info)) {
        st = os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_FILE_INFO);
        goto done;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        out[0] = PION_WIN_OPS_REPARSE_LINK;
        st = PION_WIN_OPS_E_REPARSE_POINT;
        goto done;
    }
    if (require_dir && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        out[0] = PION_WIN_OPS_REPARSE_NOT_DIRECTORY;
        st = PION_WIN_OPS_E_REPARSE_POINT;
        goto done;
    }
    int64_t fin_len = 0, dev_len = 0;
    fin = final_path(h, VOLUME_NAME_DOS, PION_WIN_OPS_STAGE_FINAL_PATH, &fin_len, &st, out);
    if (fin == NULL) {
        goto done;
    }
    char drive[4];
    if (!pion_win_ops_is_local_final_path(fin, fin_len, drive)) {
        out[0] = PION_WIN_OPS_NONLOCAL_PATH;
        st = PION_WIN_OPS_E_NON_LOCAL;
        goto done;
    }
    wchar_t root[4] = {(wchar_t)drive[0], L':', L'\\', 0};
    UINT type = GetDriveTypeW(root);
    if (type != DRIVE_FIXED) {
        out[0] = PION_WIN_OPS_NONLOCAL_DRIVE_TYPE;
        out[1] = (int64_t)type;
        st = PION_WIN_OPS_E_NON_LOCAL;
        goto done;
    }
    dev = dos_device(drive, &dev_len, &st, out);
    if (dev == NULL) {
        goto done;
    }
    if (pion_win_ops_is_network_dos_device(dev, dev_len)) {
        out[0] = PION_WIN_OPS_NONLOCAL_REDIRECTOR;
        st = PION_WIN_OPS_E_NON_LOCAL;
        goto done;
    }
    // The drive letter checks above read a mapping that can change; the volume GUID path of the
    // same handle names the volume itself, so its drive type cannot be swapped under us.
    int64_t vol_len = 0;
    vol = final_path(h, VOLUME_NAME_GUID, PION_WIN_OPS_STAGE_VOLUME_PATH, &vol_len, &st, out);
    if (vol == NULL) {
        goto done;
    }
    char groot[64];
    if (!pion_win_ops_extract_volume_guid_root(vol, vol_len, groot)) {
        out[0] = PION_WIN_OPS_NONLOCAL_PATH;
        st = PION_WIN_OPS_E_NON_LOCAL;
        goto done;
    }
    wchar_t wroot[PION_WIN_OPS_VOLUME_GUID_ROOT_LEN + 1];
    for (int i = 0; i <= PION_WIN_OPS_VOLUME_GUID_ROOT_LEN; i++) {
        wroot[i] = (wchar_t)(unsigned char)groot[i]; // ASCII, NUL included
    }
    type = GetDriveTypeW(wroot);
    if (type != DRIVE_FIXED) {
        out[0] = PION_WIN_OPS_NONLOCAL_DRIVE_TYPE;
        out[1] = (int64_t)type;
        st = PION_WIN_OPS_E_NON_LOCAL;
        goto done;
    }
    st = check_handle_acl(h, policy, out);
done:
    free(fin);
    free(dev);
    free(vol);
    CloseHandle(h);
    return st;
}

#endif // _WIN32

static int32_t check_policy_code(int32_t policy) {
    return policy == PION_WIN_OPS_POLICY_ADMIN_ONLY || policy == PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC ||
           policy == PION_WIN_OPS_POLICY_MANAGED_PARENT;
}

int32_t pion_win_ops_verify_path_security(const uint8_t *path, int64_t path_len, int32_t require_dir,
                                          int32_t policy, int64_t *out) {
    clear_out(out);
    int32_t kind = pion_win_ops_check_text(path, path_len, 1, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        return refuse(out, PION_WIN_OPS_FIELD_PATH, kind);
    }
    if (!check_policy_code(policy)) {
        return refuse(out, PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE);
    }
#if !defined(_WIN32)
    (void)require_dir;
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w = wide(path, path_len);
    if (w == NULL) {
        return PION_WIN_OPS_E_NOMEM;
    }
    int32_t st = path_security(w, require_dir != 0, policy, out);
    free(w);
    return st;
#endif
}

static int32_t ensure_dir_with_sddl(const uint8_t *path, int64_t path_len, const wchar_t *sddl,
                                    int32_t policy, int64_t *out) {
    clear_out(out);
    int32_t kind = pion_win_ops_check_text(path, path_len, 1, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        return refuse(out, PION_WIN_OPS_FIELD_PATH, kind);
    }
#if !defined(_WIN32)
    (void)sddl;
    (void)policy;
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w = wide(path, path_len);
    if (w == NULL) {
        return PION_WIN_OPS_E_NOMEM;
    }
    PSECURITY_DESCRIPTOR sd = NULL;
    int32_t st = PION_WIN_OPS_OK;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL)) {
        st = os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_SECURITY_DESCRIPTOR);
        goto done;
    }
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    if (!CreateDirectoryW(w, &sa)) {
        DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) {
            st = os_fail(out, err, PION_WIN_OPS_STAGE_CREATE_DIRECTORY);
            goto done;
        }
    }
    // Created or already there: never trusted without checking the selected policy.
    st = path_security(w, 1, policy, out);
done:
    if (sd != NULL) {
        LocalFree(sd);
    }
    free(w);
    return st;
#endif
}

int32_t pion_win_ops_ensure_admin_only_dir(const uint8_t *path, int64_t path_len, int64_t *out) {
    return ensure_dir_with_sddl(path, path_len, L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)",
                                PION_WIN_OPS_POLICY_ADMIN_ONLY, out);
}

int32_t pion_win_ops_ensure_managed_parent_dir(const uint8_t *path, int64_t path_len, int64_t *out) {
    return ensure_dir_with_sddl(path, path_len, L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;0x1200af;;;AU)(A;OICIIO;FA;;;CO)",
                                PION_WIN_OPS_POLICY_MANAGED_PARENT, out);
}

#if defined(_WIN32)
// `GetFinalPathNameByHandleW(FILE_NAME_NORMALIZED | VOLUME_NAME_DOS)` grown until it fits, as
// NUL-terminated UTF-16 (`\\?\X:\...`). Caller frees the result.
static wchar_t *final_path_wide(HANDLE h, int32_t *status, int64_t *out) {
    DWORD cap = MAX_PATH + 1;
    for (int attempt = 0; attempt < 8; attempt++) {
        wchar_t *buf = malloc((size_t)cap * sizeof(wchar_t));
        if (buf == NULL) {
            *status = PION_WIN_OPS_E_NOMEM;
            return NULL;
        }
        DWORD n = GetFinalPathNameByHandleW(h, buf, cap, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0) {
            DWORD err = GetLastError();
            free(buf);
            *status = os_fail(out, err, PION_WIN_OPS_STAGE_FINAL_PATH);
            return NULL;
        }
        if (n < cap) {
            buf[n] = 0;
            return buf;
        }
        free(buf);
        cap = n + 1;
    }
    *status = os_fail(out, ERROR_INSUFFICIENT_BUFFER, PION_WIN_OPS_STAGE_FINAL_PATH);
    return NULL;
}

static int32_t grant_app_container_on_handle(HANDLE h, int is_dir, PSID sid_app, PSID sid_restricted, int64_t *out) {
    PACL old_dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD err = GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &old_dacl, NULL, &sd);
    if (err != ERROR_SUCCESS) {
        return os_fail(out, err, PION_WIN_OPS_STAGE_SECURITY_INFO);
    }
    if (old_dacl == NULL) {
        LocalFree(sd);
        return unsafe(out, PION_WIN_OPS_ACL_NO_DACL, PION_WIN_OPS_STAGE_ACL);
    }
    EXPLICIT_ACCESS_W ea[2];
    memset(ea, 0, sizeof ea);
    DWORD access = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    DWORD inherit = is_dir ? (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : NO_INHERITANCE;
    ea[0].grfAccessPermissions = access;
    ea[0].grfAccessMode = GRANT_ACCESS;
    ea[0].grfInheritance = inherit;
    ea[0].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[0].Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea[0].Trustee.ptstrName = (LPWSTR)sid_app;
    ea[1] = ea[0];
    ea[1].Trustee.ptstrName = (LPWSTR)sid_restricted;

    PACL new_dacl = NULL;
    err = SetEntriesInAclW(2, ea, old_dacl, &new_dacl);
    if (err != ERROR_SUCCESS) {
        LocalFree(sd);
        return os_fail(out, err, PION_WIN_OPS_STAGE_SET_ENTRIES_IN_ACL);
    }
    // Pass only DACL_SECURITY_INFORMATION so existing DACL protection (e.g. SE_DACL_PROTECTED
    // from ensure_admin_only_dir) is preserved without unprotecting the object.
    err = SetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, new_dacl, NULL);
    LocalFree(new_dacl);
    LocalFree(sd);
    if (err != ERROR_SUCCESS) {
        return os_fail(out, err, PION_WIN_OPS_STAGE_SET_SECURITY_INFO);
    }
    return PION_WIN_OPS_OK;
}

typedef struct grant_item {
    wchar_t *path;
    int is_dir;
} grant_item_t;

static int32_t grant_verify_handle_path(HANDLE h, const wchar_t *expected_path, int64_t *out) {
    int32_t st = PION_WIN_OPS_OK;
    wchar_t *actual = final_path_wide(h, &st, out);
    if (actual == NULL) {
        return st;
    }
    int same = _wcsicmp(actual, expected_path) == 0;
    free(actual);
    if (!same) {
        out[0] = PION_WIN_OPS_REPARSE_LINK;
        return PION_WIN_OPS_E_REPARSE_POINT;
    }
    return PION_WIN_OPS_OK;
}

static int32_t grant_scan_handle(const wchar_t *wpath, const wchar_t *expected_final, int *out_is_dir,
                                 wchar_t **out_final_path, int64_t *out) {
    HANDLE h = CreateFileW(wpath, READ_CONTROL | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_OPEN_PATH);
    }
    BY_HANDLE_FILE_INFORMATION info;
    memset(&info, 0, sizeof info);
    if (!GetFileInformationByHandle(h, &info)) {
        DWORD err = GetLastError();
        CloseHandle(h);
        return os_fail(out, err, PION_WIN_OPS_STAGE_FILE_INFO);
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(h);
        out[0] = PION_WIN_OPS_REPARSE_LINK;
        return PION_WIN_OPS_E_REPARSE_POINT;
    }
    int32_t st = PION_WIN_OPS_OK;
    if (expected_final != NULL) {
        st = grant_verify_handle_path(h, expected_final, out);
        if (st != PION_WIN_OPS_OK) {
            CloseHandle(h);
            return st;
        }
    } else if (out_final_path != NULL) {
        *out_final_path = final_path_wide(h, &st, out);
        if (*out_final_path == NULL) {
            CloseHandle(h);
            return st;
        }
    }
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD err = GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd);
    CloseHandle(h);
    if (err != ERROR_SUCCESS) {
        if (out_final_path != NULL) {
            free(*out_final_path);
            *out_final_path = NULL;
        }
        return os_fail(out, err, PION_WIN_OPS_STAGE_SECURITY_INFO);
    }
    if (dacl == NULL) {
        LocalFree(sd);
        if (out_final_path != NULL) {
            free(*out_final_path);
            *out_final_path = NULL;
        }
        return unsafe(out, PION_WIN_OPS_ACL_NO_DACL, PION_WIN_OPS_STAGE_ACL);
    }
    LocalFree(sd);
    if (out_is_dir != NULL) {
        *out_is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    return PION_WIN_OPS_OK;
}

static int32_t grant_apply_item(const wchar_t *canonical_path, PSID sid_app, PSID sid_restricted, int64_t *out) {
    HANDLE h = CreateFileW(canonical_path, READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_OPEN_PATH);
    }
    BY_HANDLE_FILE_INFORMATION info;
    memset(&info, 0, sizeof info);
    if (!GetFileInformationByHandle(h, &info)) {
        DWORD err = GetLastError();
        CloseHandle(h);
        return os_fail(out, err, PION_WIN_OPS_STAGE_FILE_INFO);
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(h);
        out[0] = PION_WIN_OPS_REPARSE_LINK;
        return PION_WIN_OPS_E_REPARSE_POINT;
    }
    // Re-verify the handle's normalized final path matches the expected canonical path right before
    // writing the DACL, closing any parent-directory junction swap TOCTOU window.
    int32_t st = grant_verify_handle_path(h, canonical_path, out);
    if (st == PION_WIN_OPS_OK) {
        int is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        st = grant_app_container_on_handle(h, is_dir, sid_app, sid_restricted, out);
    }
    CloseHandle(h);
    return st;
}
#endif // _WIN32

int32_t pion_win_ops_grant_app_container_read_exec(const uint8_t *path, int64_t path_len, int64_t *out) {
    clear_out(out);
    int32_t kind = pion_win_ops_check_text(path, path_len, 1, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        return refuse(out, PION_WIN_OPS_FIELD_PATH, kind);
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w = wide(path, path_len);
    if (w == NULL) {
        return PION_WIN_OPS_E_NOMEM;
    }
    PSID sid_app = NULL;
    PSID sid_restricted = NULL;
    grant_item_t *items = NULL;
    size_t items_len = 0;
    size_t items_cap = 0;
    int32_t st = PION_WIN_OPS_OK;

    if (!ConvertStringSidToSidW(L"S-1-15-2-1", &sid_app) ||
        !ConvertStringSidToSidW(L"S-1-15-2-2", &sid_restricted)) {
        st = os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_SID);
        goto done;
    }

    // Pass 1: read-only pre-scan of the entire tree. Rejects any reparse point (root or
    // descendant), parent-directory junction redirection, or NULL DACL before writing any DACL.
    int root_is_dir = 0;
    wchar_t *root_final = NULL;
    st = grant_scan_handle(w, NULL, &root_is_dir, &root_final, out);
    if (st != PION_WIN_OPS_OK) {
        free(root_final);
        goto done;
    }

    items_cap = 64;
    items = malloc(items_cap * sizeof(grant_item_t));
    if (items == NULL) {
        free(root_final);
        st = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    items[items_len].path = root_final;
    items[items_len].is_dir = root_is_dir;
    items_len++;

    for (size_t idx = 0; idx < items_len; idx++) {
        if (!items[idx].is_dir) {
            continue;
        }
        const wchar_t *dir = items[idx].path;
        size_t dir_len = wcslen(dir);
        int need_sep = dir_len > 0 && dir[dir_len - 1] != L'\\';
        if (dir_len > SIZE_MAX / sizeof(wchar_t) - 3) {
            st = PION_WIN_OPS_E_NOMEM;
            goto done;
        }
        wchar_t *pattern = malloc((dir_len + (size_t)need_sep + 2) * sizeof(wchar_t));
        if (pattern == NULL) {
            st = PION_WIN_OPS_E_NOMEM;
            goto done;
        }
        memcpy(pattern, dir, dir_len * sizeof(wchar_t));
        size_t p = dir_len;
        if (need_sep) {
            pattern[p++] = L'\\';
        }
        pattern[p++] = L'*';
        pattern[p] = 0;

        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(pattern, &fd);
        free(pattern);
        if (fh == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND) {
                continue;
            }
            st = os_fail(out, err, PION_WIN_OPS_STAGE_FIND_FILE);
            goto done;
        }

        for (;;) {
            const wchar_t *name = fd.cFileName;
            int is_dot = (name[0] == L'.' && name[1] == 0) ||
                         (name[0] == L'.' && name[1] == L'.' && name[2] == 0);
            if (!is_dot) {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                    out[0] = PION_WIN_OPS_REPARSE_LINK;
                    st = PION_WIN_OPS_E_REPARSE_POINT;
                    break;
                }
                size_t name_len = wcslen(name);
                if (name_len > SIZE_MAX / sizeof(wchar_t) - dir_len - 2) {
                    st = PION_WIN_OPS_E_NOMEM;
                    break;
                }
                wchar_t *child = malloc((dir_len + (size_t)need_sep + name_len + 1) * sizeof(wchar_t));
                if (child == NULL) {
                    st = PION_WIN_OPS_E_NOMEM;
                    break;
                }
                memcpy(child, dir, dir_len * sizeof(wchar_t));
                size_t cp = dir_len;
                if (need_sep) {
                    child[cp++] = L'\\';
                }
                memcpy(child + cp, name, (name_len + 1) * sizeof(wchar_t));

                int child_is_dir = 0;
                st = grant_scan_handle(child, child, &child_is_dir, NULL, out);
                if (st != PION_WIN_OPS_OK) {
                    free(child);
                    break;
                }
                if (items_len == items_cap) {
                    if (items_cap > SIZE_MAX / (2 * sizeof(grant_item_t))) {
                        free(child);
                        st = PION_WIN_OPS_E_NOMEM;
                        break;
                    }
                    size_t next_cap = items_cap * 2;
                    grant_item_t *next = realloc(items, next_cap * sizeof(grant_item_t));
                    if (next == NULL) {
                        free(child);
                        st = PION_WIN_OPS_E_NOMEM;
                        break;
                    }
                    items = next;
                    items_cap = next_cap;
                }
                items[items_len].path = child;
                items[items_len].is_dir = child_is_dir;
                items_len++;
            }
            if (!FindNextFileW(fh, &fd)) {
                DWORD err = GetLastError();
                if (err != ERROR_NO_MORE_FILES) {
                    st = os_fail(out, err, PION_WIN_OPS_STAGE_FIND_FILE);
                }
                break;
            }
        }
        FindClose(fh);
        if (st != PION_WIN_OPS_OK) {
            goto done;
        }
    }

    // Pass 2: apply AppContainer RX grants to every validated item, re-verifying reparse status,
    // normalized final path, and non-NULL DACL on each write handle before calling SetSecurityInfo.
    for (size_t idx = 0; idx < items_len; idx++) {
        st = grant_apply_item(items[idx].path, sid_app, sid_restricted, out);
        if (st != PION_WIN_OPS_OK) {
            goto done;
        }
    }

done:
    for (size_t i = 0; i < items_len; i++) {
        free(items[i].path);
    }
    free(items);
    if (sid_app != NULL) {
        LocalFree(sid_app);
    }
    if (sid_restricted != NULL) {
        LocalFree(sid_restricted);
    }
    free(w);
    return st;
#endif
}

// ---------------------------------------------------------------------------------------------
// MoveFileExW
// ---------------------------------------------------------------------------------------------

int32_t pion_win_ops_move_file_ex(const uint8_t *src, int64_t src_len, const uint8_t *dst, int64_t dst_len,
                                  int32_t replace_existing, int32_t delay_until_reboot, int64_t *out) {
    clear_out(out);
    int32_t kind = pion_win_ops_check_text(src, src_len, 1, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        return refuse(out, PION_WIN_OPS_FIELD_SRC, kind);
    }
    kind = pion_win_ops_check_text(dst, dst_len, delay_until_reboot ? 0 : 1, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        return refuse(out, PION_WIN_OPS_FIELD_DST, kind);
    }
    if (dst_len == 0 && replace_existing) {
        // Deleting at reboot cannot replace anything.
        return refuse(out, PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE);
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w_src = wide(src, src_len);
    wchar_t *w_dst = dst_len > 0 ? wide(dst, dst_len) : NULL;
    int32_t st = PION_WIN_OPS_OK;
    if (w_src == NULL || (dst_len > 0 && w_dst == NULL)) {
        st = PION_WIN_OPS_E_NOMEM;
    } else {
        DWORD flags = (delay_until_reboot ? MOVEFILE_DELAY_UNTIL_REBOOT : MOVEFILE_WRITE_THROUGH) |
                      (replace_existing ? MOVEFILE_REPLACE_EXISTING : 0);
        if (!MoveFileExW(w_src, w_dst, flags)) {
            st = os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_MOVE_FILE);
        }
    }
    free(w_src);
    free(w_dst);
    return st;
#endif
}

// ---------------------------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------------------------

// Longest registry string written, in UTF-16 code units without the terminator, so that the
// data (terminator included) stays within PION_WIN_OPS_MAX_REG_BYTES.
#define REG_MAX_VALUE_UNITS (PION_WIN_OPS_MAX_REG_BYTES / 2 - 1)

// hive, subkey (required, not only separators when `tree`), value name (optional).
static int32_t reg_check(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                         int64_t name_len, int check_name, int tree, int64_t *out) {
    clear_out(out);
    if (hive != PION_WIN_OPS_HIVE_LOCAL_MACHINE && hive != PION_WIN_OPS_HIVE_CURRENT_USER) {
        return refuse(out, PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE);
    }
    int32_t kind = pion_win_ops_check_text(subkey, subkey_len, 1, PION_WIN_OPS_MAX_UTF16);
    if (kind != 0) {
        return refuse(out, PION_WIN_OPS_FIELD_SUBKEY, kind);
    }
    if (tree) {
        // `RegDeleteTreeW(hive, "\\")` must never reach the hive root.
        int64_t i = 0;
        while (i < subkey_len && subkey[i] == '\\') {
            i++;
        }
        if (i == subkey_len) {
            return refuse(out, PION_WIN_OPS_FIELD_SUBKEY, PION_WIN_OPS_BAD_EMPTY);
        }
    }
    if (check_name) {
        kind = pion_win_ops_check_text(name, name_len, 0, PION_WIN_OPS_MAX_UTF16);
        if (kind != 0) {
            return refuse(out, PION_WIN_OPS_FIELD_VALUE, kind);
        }
    }
    return PION_WIN_OPS_OK;
}

#if defined(_WIN32)
// Opens `subkey` with `access` (KEY_QUERY_VALUE / KEY_SET_VALUE) or creates it (`create`).
static int32_t reg_open(int32_t hive, const wchar_t *wsub, REGSAM access, int create, HKEY *k, int64_t *out) {
    LSTATUS r;
    if (create) {
        r = RegCreateKeyExW(hive_root(hive), wsub, 0, NULL, REG_OPTION_NON_VOLATILE, access, NULL, k, NULL);
    } else {
        r = RegOpenKeyExW(hive_root(hive), wsub, 0, access, k);
    }
    if (r != ERROR_SUCCESS) {
        return os_fail(out, (DWORD)r, PION_WIN_OPS_STAGE_REG_OPEN);
    }
    return PION_WIN_OPS_OK;
}
#endif

uint8_t *pion_win_ops_reg_get_string(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                     int64_t name_len, int64_t *out_len, int32_t *out_status, int64_t *out) {
    *out_len = 0;
    *out_status = reg_check(hive, subkey, subkey_len, name, name_len, 1, 0, out);
    if (*out_status != PION_WIN_OPS_OK) {
        return NULL;
    }
#if !defined(_WIN32)
    *out_status = PION_WIN_OPS_E_UNSUPPORTED;
    return NULL;
#else
    wchar_t *wsub = wide(subkey, subkey_len);
    wchar_t *wname = name_len > 0 ? wide(name, name_len) : NULL;
    uint8_t *result = NULL;
    BYTE *buf = NULL;
    HKEY k = NULL;
    if (wsub == NULL || (name_len > 0 && wname == NULL)) {
        *out_status = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    *out_status = reg_open(hive, wsub, KEY_QUERY_VALUE, 0, &k, out);
    if (*out_status != PION_WIN_OPS_OK) {
        goto done;
    }
    // The buffer never exceeds PION_WIN_OPS_MAX_REG_BYTES: a larger value is refused, never
    // truncated.
    DWORD cap = 512, type = 0, cb = 0;
    LSTATUS r = ERROR_MORE_DATA;
    for (int attempt = 0; attempt < 8 && r == ERROR_MORE_DATA; attempt++) {
        free(buf);
        buf = malloc((size_t)cap);
        if (buf == NULL) {
            *out_status = PION_WIN_OPS_E_NOMEM;
            goto done;
        }
        cb = cap;
        r = RegQueryValueExW(k, wname, NULL, &type, buf, &cb);
        if (r == ERROR_MORE_DATA) {
            if (cb > PION_WIN_OPS_MAX_REG_BYTES) {
                break;
            }
            // The value may grow between calls.
            cap = cb <= PION_WIN_OPS_MAX_REG_BYTES - 2 ? cb + 2 : PION_WIN_OPS_MAX_REG_BYTES;
        }
    }
    if (r != ERROR_SUCCESS) {
        *out_status = os_fail(out, (DWORD)r, PION_WIN_OPS_STAGE_REG_QUERY);
        goto done;
    }
    if (cb > cap || cb > PION_WIN_OPS_MAX_REG_BYTES) {
        *out_status = os_fail(out, ERROR_MORE_DATA, PION_WIN_OPS_STAGE_REG_QUERY);
        goto done;
    }
    if (type != REG_SZ && type != REG_EXPAND_SZ) {
        *out_status = os_fail(out, ERROR_INVALID_DATA, PION_WIN_OPS_STAGE_REG_QUERY);
        goto done;
    }
    {
        int32_t kind = 0;
        result = pion_win_ops_decode_reg_sz(buf, (size_t)cb, out_len, &kind);
        if (result == NULL) {
            if (kind == 0) {
                *out_status = PION_WIN_OPS_E_NOMEM;
            } else {
                *out_status = os_fail(out, kind == PION_WIN_OPS_BAD_TOO_LONG ? ERROR_MORE_DATA : ERROR_INVALID_DATA,
                                      PION_WIN_OPS_STAGE_REG_QUERY);
            }
        }
    }
done:
    if (k != NULL) {
        RegCloseKey(k);
    }
    free(buf);
    free(wsub);
    free(wname);
    return result;
#endif
}

int32_t pion_win_ops_reg_set_string(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                    int64_t name_len, const uint8_t *value, int64_t value_len, int64_t *out) {
    int32_t st = reg_check(hive, subkey, subkey_len, name, name_len, 1, 0, out);
    if (st != PION_WIN_OPS_OK) {
        return st;
    }
    int32_t kind = pion_win_ops_check_text(value, value_len, 0, REG_MAX_VALUE_UNITS);
    if (kind != 0) {
        return refuse(out, PION_WIN_OPS_FIELD_DATA, kind);
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    int64_t units = 0;
    int32_t k2 = 0;
    wchar_t *wsub = wide(subkey, subkey_len);
    wchar_t *wname = name_len > 0 ? wide(name, name_len) : NULL;
    wchar_t *wval = (wchar_t *)pion_win_ops_utf8_to_utf16(value, value_len, &units, &k2);
    HKEY k = NULL;
    if (wsub == NULL || (name_len > 0 && wname == NULL) || wval == NULL) {
        st = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    uint64_t bytes = ((uint64_t)units + 1u) * 2u; // terminator included
    if (bytes > 0xFFFFFFFFu) {
        st = refuse(out, PION_WIN_OPS_FIELD_DATA, PION_WIN_OPS_BAD_TOO_LONG);
        goto done;
    }
    st = reg_open(hive, wsub, KEY_SET_VALUE, 1, &k, out);
    if (st != PION_WIN_OPS_OK) {
        goto done;
    }
    LSTATUS r = RegSetValueExW(k, wname, 0, REG_SZ, (const BYTE *)wval, (DWORD)bytes);
    if (r != ERROR_SUCCESS) {
        st = os_fail(out, (DWORD)r, PION_WIN_OPS_STAGE_REG_SET);
    }
done:
    if (k != NULL) {
        RegCloseKey(k);
    }
    free(wsub);
    free(wname);
    free(wval);
    return st;
#endif
}

int32_t pion_win_ops_reg_get_dword(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                   int64_t name_len, int64_t *out) {
    int32_t st = reg_check(hive, subkey, subkey_len, name, name_len, 1, 0, out);
    if (st != PION_WIN_OPS_OK) {
        return st;
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *wsub = wide(subkey, subkey_len);
    wchar_t *wname = name_len > 0 ? wide(name, name_len) : NULL;
    HKEY k = NULL;
    if (wsub == NULL || (name_len > 0 && wname == NULL)) {
        st = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    st = reg_open(hive, wsub, KEY_QUERY_VALUE, 0, &k, out);
    if (st != PION_WIN_OPS_OK) {
        goto done;
    }
    DWORD type = 0, v = 0, cb = sizeof v;
    LSTATUS r = RegQueryValueExW(k, wname, NULL, &type, (BYTE *)&v, &cb);
    if (r == ERROR_MORE_DATA) {
        st = os_fail(out, ERROR_INVALID_DATA, PION_WIN_OPS_STAGE_REG_QUERY); // larger than a DWORD
    } else if (r != ERROR_SUCCESS) {
        st = os_fail(out, (DWORD)r, PION_WIN_OPS_STAGE_REG_QUERY);
    } else if (type != REG_DWORD || cb != 4) {
        st = os_fail(out, ERROR_INVALID_DATA, PION_WIN_OPS_STAGE_REG_QUERY);
    } else {
        out[0] = (int64_t)v;
    }
done:
    if (k != NULL) {
        RegCloseKey(k);
    }
    free(wsub);
    free(wname);
    return st;
#endif
}

int32_t pion_win_ops_reg_set_dword(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                   int64_t name_len, int64_t value, int64_t *out) {
    int32_t st = reg_check(hive, subkey, subkey_len, name, name_len, 1, 0, out);
    if (st != PION_WIN_OPS_OK) {
        return st;
    }
    if (value < 0 || value > 0xFFFFFFFFLL) {
        return refuse(out, PION_WIN_OPS_FIELD_DATA, PION_WIN_OPS_BAD_RANGE);
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *wsub = wide(subkey, subkey_len);
    wchar_t *wname = name_len > 0 ? wide(name, name_len) : NULL;
    HKEY k = NULL;
    if (wsub == NULL || (name_len > 0 && wname == NULL)) {
        st = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    st = reg_open(hive, wsub, KEY_SET_VALUE, 1, &k, out);
    if (st != PION_WIN_OPS_OK) {
        goto done;
    }
    DWORD v = (DWORD)value;
    LSTATUS r = RegSetValueExW(k, wname, 0, REG_DWORD, (const BYTE *)&v, sizeof v);
    if (r != ERROR_SUCCESS) {
        st = os_fail(out, (DWORD)r, PION_WIN_OPS_STAGE_REG_SET);
    }
done:
    if (k != NULL) {
        RegCloseKey(k);
    }
    free(wsub);
    free(wname);
    return st;
#endif
}

int32_t pion_win_ops_reg_delete_value(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                      int64_t name_len, int64_t *out) {
    int32_t st = reg_check(hive, subkey, subkey_len, name, name_len, 1, 0, out);
    if (st != PION_WIN_OPS_OK) {
        return st;
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *wsub = wide(subkey, subkey_len);
    wchar_t *wname = name_len > 0 ? wide(name, name_len) : NULL;
    HKEY k = NULL;
    if (wsub == NULL || (name_len > 0 && wname == NULL)) {
        st = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    st = reg_open(hive, wsub, KEY_SET_VALUE, 0, &k, out);
    if (st != PION_WIN_OPS_OK) {
        goto done;
    }
    LSTATUS r = RegDeleteValueW(k, wname);
    if (r != ERROR_SUCCESS) {
        st = os_fail(out, (DWORD)r, PION_WIN_OPS_STAGE_REG_DELETE);
    }
done:
    if (k != NULL) {
        RegCloseKey(k);
    }
    free(wsub);
    free(wname);
    return st;
#endif
}

int32_t pion_win_ops_reg_delete_tree(int32_t hive, const uint8_t *subkey, int64_t subkey_len, int64_t *out) {
    int32_t st = reg_check(hive, subkey, subkey_len, NULL, 0, 0, 1, out);
    if (st != PION_WIN_OPS_OK) {
        return st;
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *wsub = wide(subkey, subkey_len);
    if (wsub == NULL) {
        return PION_WIN_OPS_E_NOMEM;
    }
    LSTATUS r = RegDeleteTreeW(hive_root(hive), wsub);
    free(wsub);
    if (r != ERROR_SUCCESS) {
        return os_fail(out, (DWORD)r, PION_WIN_OPS_STAGE_REG_DELETE);
    }
    return PION_WIN_OPS_OK;
#endif
}

int32_t pion_win_ops_shell_notify_assoc_changed(int64_t *out) {
    clear_out(out);
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
    return PION_WIN_OPS_OK;
#endif
}

// ---------------------------------------------------------------------------------------------
// Waiting for a process by id
// ---------------------------------------------------------------------------------------------

int32_t pion_win_ops_wait_pid_exit_code(int32_t pid, int64_t timeout_ms, int64_t *out) {
    clear_out(out);
    if (pid <= 0) {
        return refuse(out, PION_WIN_OPS_FIELD_OPTION, PION_WIN_OPS_BAD_RANGE);
    }
#if !defined(_WIN32)
    (void)timeout_ms;
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (h == NULL) {
        DWORD err = GetLastError();
        out[0] = (int64_t)err;
        out[1] = PION_WIN_OPS_STAGE_OPEN_PROCESS;
        return err == ERROR_INVALID_PARAMETER ? PION_WIN_OPS_E_NOT_FOUND : os_fail(out, err, PION_WIN_OPS_STAGE_OPEN_PROCESS);
    }
    int32_t st = PION_WIN_OPS_OK;
    DWORD wr = wait_sliced(h, timeout_ms);
    if (wr == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (GetExitCodeProcess(h, &code)) {
            out[0] = (int64_t)code;
        } else {
            st = os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_EXIT_CODE);
        }
    } else if (wr == WAIT_TIMEOUT) {
        st = PION_WIN_OPS_E_TIMEOUT;
    } else {
        st = os_fail(out, wr == WAIT_FAILED ? GetLastError() : wr, PION_WIN_OPS_STAGE_WAIT);
    }
    CloseHandle(h);
    return st;
#endif
}

// =============================================================================================
// v0.3.0
// =============================================================================================

// Validates one text argument: 0, or INVALID_INPUT with out[0] = field * 16 + kind.
static int32_t check_field(const uint8_t *s, int64_t len, int32_t required, int64_t max_utf16, int32_t field,
                           int64_t *out) {
    int32_t kind = pion_win_ops_check_text(s, len, required, max_utf16);
    return kind != 0 ? refuse(out, field, kind) : PION_WIN_OPS_OK;
}

// ---------------------------------------------------------------------------------------------
// Pure classifiers and the shortcut record
// ---------------------------------------------------------------------------------------------

#define WO_STG_E_FILENOTFOUND 0x80030002u
#define WO_STG_E_PATHNOTFOUND 0x80030003u

#if defined(_WIN32)
_Static_assert((uint32_t)STG_E_FILENOTFOUND == WO_STG_E_FILENOTFOUND, "STG_E_FILENOTFOUND");
_Static_assert((uint32_t)STG_E_PATHNOTFOUND == WO_STG_E_PATHNOTFOUND, "STG_E_PATHNOTFOUND");
#endif

int32_t pion_win_ops_is_missing_hr(uint32_t code) {
    return win32_missing(code) || code == WO_STG_E_FILENOTFOUND || code == WO_STG_E_PATHNOTFOUND;
}

#define WO_E_NOINTERFACE 0x80004002u
#define WO_E_FAIL 0x80004005u
#define WO_VT_LPWSTR 31u

#if defined(_WIN32)
_Static_assert((uint32_t)E_NOINTERFACE == WO_E_NOINTERFACE, "E_NOINTERFACE");
_Static_assert((uint32_t)E_FAIL == WO_E_FAIL, "E_FAIL");
_Static_assert(VT_LPWSTR == WO_VT_LPWSTR, "VT_LPWSTR");
#endif

// The status of a failed HRESULT (or Win32 code): NOMEM for E_OUTOFMEMORY /
// ERROR_NOT_ENOUGH_MEMORY (8) / ERROR_OUTOFMEMORY (14), NOT_FOUND for a missing file or
// directory, otherwise OS.
static int32_t hr_status(uint32_t code) {
    uint32_t w = win32_of(code);
    if (code == 0x8007000Eu || w == 8u || w == 14u) {
        return PION_WIN_OPS_E_NOMEM;
    }
    return pion_win_ops_is_missing_hr(code) ? PION_WIN_OPS_E_NOT_FOUND : PION_WIN_OPS_E_OS;
}

int32_t pion_win_ops_classify_prop_store_hr(uint32_t qi_hr, int32_t has_store, uint32_t get_hr, uint32_t vt,
                                            int32_t has_str, int64_t *out_code) {
    *out_code = 0;
    if ((int32_t)qi_hr < 0) {
        if (qi_hr == WO_E_NOINTERFACE) {
            return PION_WIN_OPS_PROP_STORE_EMPTY; // the link has no property store
        }
        *out_code = sext32(qi_hr);
        return hr_status(qi_hr);
    }
    if (!has_store) {
        *out_code = sext32(WO_E_FAIL); // success without an interface
        return PION_WIN_OPS_E_OS;
    }
    if ((int32_t)get_hr < 0) {
        *out_code = sext32(get_hr);
        return hr_status(get_hr);
    }
    return vt == WO_VT_LPWSTR && has_str ? PION_WIN_OPS_PROP_STORE_READ : PION_WIN_OPS_PROP_STORE_EMPTY;
}

void pion_win_ops_classify_shell_execute(int64_t rc, int32_t *out_status, int64_t *out_code) {
    if (rc > 32) {
        *out_status = PION_WIN_OPS_OK;
        *out_code = 0;
        return;
    }
    *out_code = rc;
    if (rc == 2 || rc == 3) { // SE_ERR_FNF / SE_ERR_PNF
        *out_status = PION_WIN_OPS_E_NOT_FOUND;
    } else if (rc == 8) { // SE_ERR_OOM
        *out_status = PION_WIN_OPS_E_NOMEM;
    } else {
        *out_status = PION_WIN_OPS_E_OS;
    }
}

uint8_t *pion_win_ops_pack_shortcut(const uint16_t *const fields[6], const int64_t units[6], int32_t icon_index,
                                    int64_t *out_len, int32_t *out_status, int64_t *out_reason) {
    static const uint8_t tags[6] = {PION_WIN_OPS_LNK_TARGET,    PION_WIN_OPS_LNK_WORK_DIR, PION_WIN_OPS_LNK_ARGS,
                                    PION_WIN_OPS_LNK_ICON_PATH, PION_WIN_OPS_LNK_AUMID,    PION_WIN_OPS_LNK_DESCRIPTION};
    *out_len = 0;
    *out_reason = 0;
    *out_status = PION_WIN_OPS_E_INVALID_INPUT;
    uint8_t *text[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
    int64_t text_len[6] = {0, 0, 0, 0, 0, 0};
    uint8_t *result = NULL;
    size_t total = 5 + 4; // the icon index
    for (int i = 0; i < 6; i++) {
        int32_t kind = 0;
        if (units[i] < 0 || units[i] > PION_WIN_OPS_MAX_UTF16) {
            *out_reason = PION_WIN_OPS_FIELD_RECORD * 16 + (units[i] < 0 ? PION_WIN_OPS_BAD_FORMAT : PION_WIN_OPS_BAD_TOO_LONG);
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
        total += 5 + (size_t)text_len[i];
    }
    rec_t r = {malloc(total), 0};
    if (r.data == NULL) {
        *out_status = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    for (int i = 0; i < 6; i++) {
        if (tags[i] == PION_WIN_OPS_LNK_AUMID) {
            uint32_t v = (uint32_t)icon_index;
            uint8_t le[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
            rec_put(&r, PION_WIN_OPS_LNK_ICON_INDEX, le, 4);
        }
        rec_put(&r, tags[i], text[i], (size_t)text_len[i]);
    }
    result = r.data;
    *out_len = (int64_t)r.len;
    *out_status = PION_WIN_OPS_OK;
done:
    for (int i = 0; i < 6; i++) {
        free(text[i]);
    }
    return result;
}

// ---------------------------------------------------------------------------------------------
// Windows: COM apartment, HRESULT failures, full paths
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)

// Local copies (no `uuid` / `propsys` import library).
static const CLSID WO_CLSID_ShellLink = {0x00021401, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const IID WO_IID_IShellLinkW = {0x000214F9, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const IID WO_IID_IPersistFile = {0x0000010B, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const IID WO_IID_IPropertyStore = {0x886D8EEB, 0x8CF2, 0x4446, {0x8D, 0x02, 0xCD, 0xBA, 0x1D, 0xBD, 0xCF, 0x99}};
static const PROPERTYKEY WO_PKEY_AppUserModel_ID = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};

#define WO_RPC_E_CHANGED_MODE 0x80010106u
_Static_assert((uint32_t)RPC_E_CHANGED_MODE == WO_RPC_E_CHANGED_MODE, "RPC_E_CHANGED_MODE");

// A failed HRESULT (or Win32 code): NOMEM for E_OUTOFMEMORY / ERROR_(NOT_ENOUGH_MEMORY|OUTOFMEMORY),
// NOT_FOUND for a missing file or directory, otherwise OS. out[0] = the code (sign-extended).
static int32_t hr_fail(int64_t *out, HRESULT hr, int32_t stage) {
    uint32_t code = (uint32_t)hr;
    out[0] = sext32(code);
    out[1] = stage;
    return hr_status(code);
}

// Enters a single-threaded apartment on this thread. `*need_uninit` = 1 when this call must be
// balanced by `CoUninitialize` (S_OK / S_FALSE), 0 when the thread already is in another
// apartment (RPC_E_CHANGED_MODE: used as it is, never uninitialized).
static int32_t com_enter(int *need_uninit, int64_t *out) {
    *need_uninit = 0;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (SUCCEEDED(hr)) {
        *need_uninit = 1;
        return PION_WIN_OPS_OK;
    }
    if ((uint32_t)hr == WO_RPC_E_CHANGED_MODE) {
        return PION_WIN_OPS_OK;
    }
    return hr_fail(out, hr, PION_WIN_OPS_STAGE_COM_INIT);
}

static void com_leave(int need_uninit) {
    if (need_uninit) {
        CoUninitialize();
    }
}

// `GetFullPathNameW` grown until it fits (a few attempts: the current directory may change
// between calls). NULL with the status set.
static wchar_t *full_path(const wchar_t *w, int32_t *status, int64_t *out) {
    DWORD cap = MAX_PATH + 1;
    for (int attempt = 0; attempt < 4; attempt++) {
        wchar_t *buf = malloc((size_t)cap * sizeof(wchar_t));
        if (buf == NULL) {
            *status = PION_WIN_OPS_E_NOMEM;
            return NULL;
        }
        DWORD n = GetFullPathNameW(w, cap, buf, NULL);
        if (n == 0) {
            DWORD err = GetLastError();
            free(buf);
            *status = os_fail(out, err != 0 ? err : ERROR_INVALID_NAME, PION_WIN_OPS_STAGE_FULL_PATH);
            return NULL;
        }
        if (n < cap) {
            return buf;
        }
        free(buf);
        cap = n; // the size needed, terminator included
    }
    *status = os_fail(out, ERROR_INSUFFICIENT_BUFFER, PION_WIN_OPS_STAGE_FULL_PATH);
    return NULL;
}

#endif // _WIN32

// ---------------------------------------------------------------------------------------------
// raw_command_line, spawn_raw_cmdline
// ---------------------------------------------------------------------------------------------

uint8_t *pion_win_ops_raw_command_line(int64_t *out_len, int32_t *out_status, int64_t *out) {
    *out_len = 0;
    clear_out(out);
#if !defined(_WIN32)
    *out_status = PION_WIN_OPS_E_UNSUPPORTED;
    return NULL;
#else
    const wchar_t *w = GetCommandLineW();
    if (w == NULL) {
        w = L"";
    }
    *out_status = PION_WIN_OPS_OK;
    return narrow(w, wcslen(w), out_len, out_status, out, PION_WIN_OPS_STAGE_COMMAND_LINE);
#endif
}

int32_t pion_win_ops_spawn_raw_cmdline(const uint8_t *exe, int64_t exe_len, const uint8_t *cmdline,
                                       int64_t cmdline_len, int64_t wait_ms, int64_t *out) {
    clear_out(out);
    out[2] = 0;
    int32_t st = check_field(exe, exe_len, 1, PION_WIN_OPS_MAX_UTF16, PION_WIN_OPS_FIELD_EXE, out);
    if (st == PION_WIN_OPS_OK) {
        st = check_field(cmdline, cmdline_len, 0, PION_WIN_OPS_MAX_CMDLINE, PION_WIN_OPS_FIELD_CMDLINE, out);
    }
    if (st != PION_WIN_OPS_OK) {
        return st;
    }
#if !defined(_WIN32)
    (void)wait_ms;
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w_exe = wide(exe, exe_len);
    // A non-empty `cmdline` is passed as `lpCommandLine` exactly as given, in a writable heap copy
    // (`CreateProcessW` may write into it); an empty one passes NULL: Windows then uses `exe`.
    wchar_t *w_cmd = cmdline_len > 0 ? wide(cmdline, cmdline_len) : NULL;
    if (w_exe == NULL || (cmdline_len > 0 && w_cmd == NULL)) {
        free(w_exe);
        free(w_cmd);
        return PION_WIN_OPS_E_NOMEM;
    }
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    if (!CreateProcessW(w_exe, w_cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        st = os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_CREATE_PROCESS);
        free(w_exe);
        free(w_cmd);
        return st;
    }
    CloseHandle(pi.hThread);
    int64_t pid = (int64_t)(uint32_t)pi.dwProcessId, has_code = 0, exit_code = 0;
    if (wait_ms > 0) {
        DWORD wr = wait_sliced(pi.hProcess, wait_ms);
        if (wr == WAIT_OBJECT_0) {
            DWORD code = 0;
            if (GetExitCodeProcess(pi.hProcess, &code)) {
                has_code = 1;
                exit_code = (int64_t)code;
            } else {
                st = os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_EXIT_CODE);
            }
        } else if (wr != WAIT_TIMEOUT) {
            st = os_fail(out, wr == WAIT_FAILED ? GetLastError() : wr, PION_WIN_OPS_STAGE_WAIT);
        }
    }
    CloseHandle(pi.hProcess);
    free(w_exe);
    free(w_cmd);
    if (st == PION_WIN_OPS_OK) {
        out[0] = pid;
        out[1] = has_code;
        out[2] = exit_code;
    }
    return st;
#endif
}

// ---------------------------------------------------------------------------------------------
// Shortcuts (.lnk)
// ---------------------------------------------------------------------------------------------

int32_t pion_win_ops_create_shortcut(const uint8_t *lnk_path, int64_t lnk_path_len, const uint8_t *target,
                                     int64_t target_len, const uint8_t *work_dir, int64_t work_dir_len,
                                     const uint8_t *args, int64_t args_len, const uint8_t *icon_path,
                                     int64_t icon_path_len, int32_t icon_index, const uint8_t *aumid,
                                     int64_t aumid_len, const uint8_t *description, int64_t description_len,
                                     int64_t *out) {
    clear_out(out);
    const uint8_t *const txt[7] = {lnk_path, target, work_dir, args, icon_path, aumid, description};
    const int64_t len[7] = {lnk_path_len, target_len, work_dir_len, args_len, icon_path_len, aumid_len, description_len};
    static const int32_t field[7] = {PION_WIN_OPS_FIELD_LNK_PATH,  PION_WIN_OPS_FIELD_TARGET,
                                     PION_WIN_OPS_FIELD_WORK_DIR,  PION_WIN_OPS_FIELD_LNK_ARGS,
                                     PION_WIN_OPS_FIELD_ICON_PATH, PION_WIN_OPS_FIELD_AUMID,
                                     PION_WIN_OPS_FIELD_DESCRIPTION};
    for (int i = 0; i < 7; i++) {
        int32_t st = check_field(txt[i], len[i], i < 2, PION_WIN_OPS_MAX_UTF16, field[i], out);
        if (st != PION_WIN_OPS_OK) {
            return st;
        }
    }
#if !defined(_WIN32)
    (void)icon_index;
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w[7] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    int64_t w_units[7] = {0, 0, 0, 0, 0, 0, 0};
    wchar_t *full = NULL;
    IShellLinkW *sl = NULL;
    IPropertyStore *ps = NULL;
    IPersistFile *pf = NULL;
    int need_uninit = 0, com = 0;
    int32_t st = PION_WIN_OPS_OK;
    for (int i = 0; i < 7; i++) {
        if (len[i] > 0) {
            int32_t kind = 0;
            w[i] = (wchar_t *)pion_win_ops_utf8_to_utf16(txt[i], len[i], &w_units[i], &kind);
            if (w[i] == NULL) {
                st = PION_WIN_OPS_E_NOMEM;
                goto done;
            }
        }
    }
    full = full_path(w[0], &st, out);
    if (full == NULL) {
        goto done;
    }
    st = com_enter(&need_uninit, out);
    if (st != PION_WIN_OPS_OK) {
        goto done;
    }
    com = 1;
    HRESULT hr = CoCreateInstance(&WO_CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &WO_IID_IShellLinkW, (void **)&sl);
    if (FAILED(hr) || sl == NULL) {
        st = hr_fail(out, FAILED(hr) ? hr : E_NOINTERFACE, PION_WIN_OPS_STAGE_SHELL_LINK);
        sl = NULL;
        goto done;
    }
    hr = sl->lpVtbl->SetPath(sl, w[1]);
    if (SUCCEEDED(hr) && w[2] != NULL) {
        hr = sl->lpVtbl->SetWorkingDirectory(sl, w[2]);
    }
    if (SUCCEEDED(hr) && w[3] != NULL) {
        hr = sl->lpVtbl->SetArguments(sl, w[3]);
    }
    if (SUCCEEDED(hr) && w[4] != NULL) {
        hr = sl->lpVtbl->SetIconLocation(sl, w[4], (int)icon_index);
    }
    if (SUCCEEDED(hr) && w[6] != NULL) {
        hr = sl->lpVtbl->SetDescription(sl, w[6]);
    }
    if (FAILED(hr)) {
        st = hr_fail(out, hr, PION_WIN_OPS_STAGE_SHORTCUT_SET);
        goto done;
    }
    if (w[5] != NULL) {
        hr = sl->lpVtbl->QueryInterface(sl, &WO_IID_IPropertyStore, (void **)&ps);
        if (FAILED(hr) || ps == NULL) {
            st = hr_fail(out, FAILED(hr) ? hr : E_NOINTERFACE, PION_WIN_OPS_STAGE_SHELL_LINK);
            ps = NULL;
            goto done;
        }
        // PropVariantClear frees `pwszVal` with CoTaskMemFree: it must come from CoTaskMemAlloc.
        size_t bytes = ((size_t)w_units[5] + 1) * sizeof(wchar_t);
        wchar_t *co = CoTaskMemAlloc(bytes);
        if (co == NULL) {
            st = PION_WIN_OPS_E_NOMEM;
            goto done;
        }
        memcpy(co, w[5], bytes);
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_LPWSTR;
        pv.pwszVal = co;
        hr = ps->lpVtbl->SetValue(ps, &WO_PKEY_AppUserModel_ID, &pv);
        PropVariantClear(&pv);
        if (SUCCEEDED(hr)) {
            hr = ps->lpVtbl->Commit(ps);
        }
        if (FAILED(hr)) {
            st = hr_fail(out, hr, PION_WIN_OPS_STAGE_PROPERTY_STORE);
            goto done;
        }
    }
    hr = sl->lpVtbl->QueryInterface(sl, &WO_IID_IPersistFile, (void **)&pf);
    if (FAILED(hr) || pf == NULL) {
        st = hr_fail(out, FAILED(hr) ? hr : E_NOINTERFACE, PION_WIN_OPS_STAGE_SHELL_LINK);
        pf = NULL;
        goto done;
    }
    hr = pf->lpVtbl->Save(pf, full, TRUE);
    if (hr != S_OK) {
        // S_FALSE means nothing was saved: an error too.
        st = hr_fail(out, FAILED(hr) ? hr : E_FAIL, PION_WIN_OPS_STAGE_SHORTCUT_SAVE);
    }
done:
    if (pf != NULL) {
        pf->lpVtbl->Release(pf);
    }
    if (ps != NULL) {
        ps->lpVtbl->Release(ps);
    }
    if (sl != NULL) {
        sl->lpVtbl->Release(sl);
    }
    if (com) {
        com_leave(need_uninit);
    }
    free(full);
    for (int i = 0; i < 7; i++) {
        free(w[i]);
    }
    return st;
#endif
}

#if defined(_WIN32)
// Getter buffer: 32768 UTF-16 code units for every getter. The bridge imposes no MAX_PATH limit,
// but `IShellLinkW::GetPath` itself is still bounded by the Windows Shell's MAX_PATH.
#define WO_LNK_CAP 32768
#endif

uint8_t *pion_win_ops_read_shortcut(const uint8_t *lnk_path, int64_t lnk_path_len, int64_t *out_len,
                                    int32_t *out_status, int64_t *out) {
    *out_len = 0;
    clear_out(out);
    *out_status = check_field(lnk_path, lnk_path_len, 1, PION_WIN_OPS_MAX_UTF16, PION_WIN_OPS_FIELD_LNK_PATH, out);
    if (*out_status != PION_WIN_OPS_OK) {
        return NULL;
    }
#if !defined(_WIN32)
    *out_status = PION_WIN_OPS_E_UNSUPPORTED;
    return NULL;
#else
    wchar_t *w = wide(lnk_path, lnk_path_len);
    wchar_t *full = NULL;
    wchar_t *field[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
    int64_t units[6] = {0, 0, 0, 0, 0, 0};
    int icon = 0;
    IShellLinkW *sl = NULL;
    IPersistFile *pf = NULL;
    IPropertyStore *ps = NULL;
    int need_uninit = 0, com = 0;
    uint8_t *rec = NULL;
    int32_t st = PION_WIN_OPS_OK;
    if (w == NULL) {
        st = PION_WIN_OPS_E_NOMEM;
        goto done;
    }
    full = full_path(w, &st, out);
    if (full == NULL) {
        goto done;
    }
    st = com_enter(&need_uninit, out);
    if (st != PION_WIN_OPS_OK) {
        goto done;
    }
    com = 1;
    HRESULT hr = CoCreateInstance(&WO_CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &WO_IID_IShellLinkW, (void **)&sl);
    if (FAILED(hr) || sl == NULL) {
        st = hr_fail(out, FAILED(hr) ? hr : E_NOINTERFACE, PION_WIN_OPS_STAGE_SHELL_LINK);
        sl = NULL;
        goto done;
    }
    hr = sl->lpVtbl->QueryInterface(sl, &WO_IID_IPersistFile, (void **)&pf);
    if (FAILED(hr) || pf == NULL) {
        st = hr_fail(out, FAILED(hr) ? hr : E_NOINTERFACE, PION_WIN_OPS_STAGE_SHELL_LINK);
        pf = NULL;
        goto done;
    }
    hr = pf->lpVtbl->Load(pf, full, STGM_READ);
    if (FAILED(hr)) {
        st = hr_fail(out, hr, PION_WIN_OPS_STAGE_SHORTCUT_LOAD);
        goto done;
    }
    // Five getters, each into its own zeroed buffer (NUL-terminated whatever the getter writes).
    for (int i = 0; i < 6; i++) {
        if (i == 4) {
            continue; // the AppUserModelID comes from the property store below
        }
        field[i] = calloc(WO_LNK_CAP, sizeof(wchar_t));
        if (field[i] == NULL) {
            st = PION_WIN_OPS_E_NOMEM;
            goto done;
        }
        switch (i) {
        case 0:
            hr = sl->lpVtbl->GetPath(sl, field[i], WO_LNK_CAP, NULL, SLGP_RAWPATH);
            break;
        case 1:
            hr = sl->lpVtbl->GetWorkingDirectory(sl, field[i], WO_LNK_CAP);
            break;
        case 2:
            hr = sl->lpVtbl->GetArguments(sl, field[i], WO_LNK_CAP);
            break;
        case 3:
            hr = sl->lpVtbl->GetIconLocation(sl, field[i], WO_LNK_CAP, &icon);
            break;
        default:
            hr = sl->lpVtbl->GetDescription(sl, field[i], WO_LNK_CAP);
            break;
        }
        if (FAILED(hr)) {
            st = hr_fail(out, hr, PION_WIN_OPS_STAGE_SHORTCUT_GET);
            goto done;
        }
        if (hr != S_OK) {
            field[i][0] = 0; // S_FALSE (e.g. no path): ""
        }
        field[i][WO_LNK_CAP - 1] = 0;
        units[i] = (int64_t)wcslen(field[i]);
    }
    // Only E_NOINTERFACE means "no property store, no AppUserModelID"; any other failure of the
    // QueryInterface or the GetValue (E_OUTOFMEMORY, ...) is an error, never an empty value.
    hr = sl->lpVtbl->QueryInterface(sl, &WO_IID_IPropertyStore, (void **)&ps);
    int64_t ps_code = 0;
    int32_t ps_st = pion_win_ops_classify_prop_store_hr((uint32_t)hr, ps != NULL, 0, 0, 0, &ps_code);
    if (FAILED(hr) || ps == NULL) {
        ps = NULL;
        if (ps_st < 0) {
            out[0] = ps_code;
            out[1] = PION_WIN_OPS_STAGE_PROPERTY_STORE;
            st = ps_st;
            goto done;
        }
    } else {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        hr = ps->lpVtbl->GetValue(ps, &WO_PKEY_AppUserModel_ID, &pv);
        ps_st = pion_win_ops_classify_prop_store_hr(S_OK, 1, (uint32_t)hr, (uint32_t)pv.vt, pv.pwszVal != NULL,
                                                    &ps_code);
        if (ps_st < 0) {
            PropVariantClear(&pv); // GetValue may leave a partial value behind
            out[0] = ps_code;
            out[1] = PION_WIN_OPS_STAGE_PROPERTY_STORE;
            st = ps_st;
            goto done;
        }
        if (ps_st == PION_WIN_OPS_PROP_STORE_READ) { // VT_LPWSTR with a string; VT_EMPTY / other: ""
            size_t n = wcslen(pv.pwszVal);
            if (n > PION_WIN_OPS_MAX_UTF16) {
                st = os_fail(out, ERROR_INVALID_DATA, PION_WIN_OPS_STAGE_PROPERTY_STORE);
            } else {
                field[4] = malloc((n + 1) * sizeof(wchar_t));
                if (field[4] == NULL) {
                    st = PION_WIN_OPS_E_NOMEM;
                } else {
                    memcpy(field[4], pv.pwszVal, (n + 1) * sizeof(wchar_t));
                    units[4] = (int64_t)n;
                }
            }
        }
        PropVariantClear(&pv);
        if (st != PION_WIN_OPS_OK) {
            goto done;
        }
    }
    {
        const uint16_t *const cf[6] = {(const uint16_t *)field[0], (const uint16_t *)field[1],
                                       (const uint16_t *)field[2], (const uint16_t *)field[3],
                                       (const uint16_t *)field[4], (const uint16_t *)field[5]};
        int64_t reason = 0;
        rec = pion_win_ops_pack_shortcut(cf, units, (int32_t)icon, out_len, &st, &reason);
        if (rec == NULL && st == PION_WIN_OPS_E_INVALID_INPUT) {
            // Text the bridge refuses to pass on (an unpaired surrogate): not the caller's input.
            st = os_fail(out, ERROR_INVALID_DATA, PION_WIN_OPS_STAGE_SHORTCUT_GET);
        }
    }
done:
    if (ps != NULL) {
        ps->lpVtbl->Release(ps);
    }
    if (pf != NULL) {
        pf->lpVtbl->Release(pf);
    }
    if (sl != NULL) {
        sl->lpVtbl->Release(sl);
    }
    if (com) {
        com_leave(need_uninit);
    }
    for (int i = 0; i < 6; i++) {
        free(field[i]);
    }
    free(full);
    free(w);
    if (rec == NULL) {
        *out_len = 0;
    }
    *out_status = st;
    return rec;
#endif
}

// ---------------------------------------------------------------------------------------------
// shell_open, message_box_error
// ---------------------------------------------------------------------------------------------

int32_t pion_win_ops_shell_open(const uint8_t *target, int64_t target_len, int64_t *out) {
    clear_out(out);
    int32_t st = check_field(target, target_len, 1, PION_WIN_OPS_MAX_UTF16, PION_WIN_OPS_FIELD_TARGET, out);
    if (st != PION_WIN_OPS_OK) {
        return st;
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w = wide(target, target_len);
    if (w == NULL) {
        return PION_WIN_OPS_E_NOMEM;
    }
    int need_uninit = 0;
    st = com_enter(&need_uninit, out);
    if (st == PION_WIN_OPS_OK) {
        INT_PTR r = (INT_PTR)ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
        com_leave(need_uninit);
        int64_t code = 0;
        pion_win_ops_classify_shell_execute((int64_t)r, &st, &code);
        if (st != PION_WIN_OPS_OK) {
            out[0] = code;
            out[1] = PION_WIN_OPS_STAGE_SHELL_OPEN;
        }
    }
    free(w);
    return st;
#endif
}

int32_t pion_win_ops_message_box_error(const uint8_t *title, int64_t title_len, const uint8_t *body,
                                       int64_t body_len, int64_t *out) {
    clear_out(out);
    int32_t st = check_field(title, title_len, 0, PION_WIN_OPS_MAX_UTF16, PION_WIN_OPS_FIELD_TITLE, out);
    if (st == PION_WIN_OPS_OK) {
        st = check_field(body, body_len, 0, PION_WIN_OPS_MAX_UTF16, PION_WIN_OPS_FIELD_BODY, out);
    }
    if (st != PION_WIN_OPS_OK) {
        return st;
    }
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *w_title = wide(title, title_len);
    wchar_t *w_body = wide(body, body_len);
    if (w_title == NULL || w_body == NULL) {
        free(w_title);
        free(w_body);
        return PION_WIN_OPS_E_NOMEM;
    }
    if (MessageBoxW(NULL, w_body, w_title, MB_OK | MB_ICONERROR) == 0) {
        st = os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_MESSAGE_BOX);
    }
    free(w_title);
    free(w_body);
    return st;
#endif
}

// ---------------------------------------------------------------------------------------------
// DLL search order, system directory
// ---------------------------------------------------------------------------------------------

int32_t pion_win_ops_set_default_dll_directories_system32(int64_t *out) {
    clear_out(out);
#if !defined(_WIN32)
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    typedef BOOL(WINAPI * set_dirs_fn)(DWORD);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC fp = k32 != NULL ? GetProcAddress(k32, "SetDefaultDllDirectories") : NULL;
    if (fp == NULL) {
        return os_fail(out, ERROR_PROC_NOT_FOUND, PION_WIN_OPS_STAGE_SET_DLL_DIRS);
    }
    set_dirs_fn fn;
    _Static_assert(sizeof fn == sizeof fp, "function pointer size");
    memcpy(&fn, &fp, sizeof fn); // no cast between incompatible function types
    if (!fn(0x00000800u)) {      // LOAD_LIBRARY_SEARCH_SYSTEM32
        return os_fail(out, GetLastError(), PION_WIN_OPS_STAGE_SET_DLL_DIRS);
    }
    return PION_WIN_OPS_OK;
#endif
}

uint8_t *pion_win_ops_system_directory(int64_t *out_len, int32_t *out_status, int64_t *out) {
    *out_len = 0;
    clear_out(out);
#if !defined(_WIN32)
    *out_status = PION_WIN_OPS_E_UNSUPPORTED;
    return NULL;
#else
    UINT cap = MAX_PATH + 1;
    for (int attempt = 0; attempt < 4; attempt++) {
        wchar_t *buf = malloc((size_t)cap * sizeof(wchar_t));
        if (buf == NULL) {
            *out_status = PION_WIN_OPS_E_NOMEM;
            return NULL;
        }
        UINT n = GetSystemDirectoryW(buf, cap);
        if (n == 0) {
            DWORD err = GetLastError();
            free(buf);
            *out_status = os_fail(out, err != 0 ? err : ERROR_INVALID_DATA, PION_WIN_OPS_STAGE_SYSTEM_DIRECTORY);
            return NULL;
        }
        if (n < cap) {
            *out_status = PION_WIN_OPS_OK;
            uint8_t *s = narrow(buf, n, out_len, out_status, out, PION_WIN_OPS_STAGE_SYSTEM_DIRECTORY);
            free(buf);
            return s;
        }
        free(buf);
        cap = n; // the size needed, terminator included
    }
    *out_status = os_fail(out, ERROR_INSUFFICIENT_BUFFER, PION_WIN_OPS_STAGE_SYSTEM_DIRECTORY);
    return NULL;
#endif
}

// Service Control Manager. Complete the portable checks before allocating or entering Win32.
int32_t pion_win_ops_check_service_name(const uint8_t *name, int64_t len) {
    int32_t kind = pion_win_ops_check_text(name, len, 1, PION_WIN_OPS_MAX_SERVICE_NAME);
    if (kind) return kind;
    return memchr(name, '/', (size_t)len) || memchr(name, '\\', (size_t)len) ? PION_WIN_OPS_BAD_FORMAT : 0;
}

static int32_t service_name(const uint8_t *name, int64_t len, int64_t *out) {
    clear_out(out);
    int32_t kind = pion_win_ops_check_service_name(name, len);
    return kind ? refuse(out, PION_WIN_OPS_FIELD_SERVICE_NAME, kind) : 0;
}

#if defined(_WIN32) || defined(PION_WIN_OPS_TESTING)
static int32_t service_error(int64_t *out, uint32_t err, int32_t stage) {
    out[0] = err;
    out[1] = stage;
    return PION_WIN_OPS_E_OS;
}
#endif

int32_t pion_win_ops_service_install_or_update(const uint8_t *name, int64_t len, const uint8_t *display,
                                              int64_t display_len, const uint8_t *description, int64_t desc_len,
                                              const uint8_t *bin, int64_t bin_len, const uint8_t *sddl,
                                              int64_t sddl_len, int32_t demand, int64_t *out) {
    if (service_name(name, len, out) ||
        check_field(display, display_len, 0, PION_WIN_OPS_MAX_SERVICE_NAME, PION_WIN_OPS_FIELD_DISPLAY_NAME, out) ||
        check_field(bin, bin_len, 1, PION_WIN_OPS_MAX_CMDLINE, PION_WIN_OPS_FIELD_BIN_PATH, out) ||
        check_field(description, desc_len, 0, PION_WIN_OPS_MAX_UTF16, PION_WIN_OPS_FIELD_DESCRIPTION, out) ||
        check_field(sddl, sddl_len, 0, PION_WIN_OPS_MAX_UTF16, PION_WIN_OPS_FIELD_DACL_SDDL, out)) {
        return PION_WIN_OPS_E_INVALID_INPUT;
    }
#if !defined(_WIN32)
    (void)demand;
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *n = wide(name, len), *b = wide(bin, bin_len);
    wchar_t *d = display_len ? wide(display, display_len) : NULL;
    wchar_t *acl = sddl_len ? wide(sddl, sddl_len) : NULL;
    SERVICE_DESCRIPTIONW desc = {desc_len ? wide(description, desc_len) : NULL};
    PSECURITY_DESCRIPTOR sd = NULL;
    SC_HANDLE scm = NULL, svc = NULL;
    DWORD start = demand ? SERVICE_DEMAND_START : SERVICE_AUTO_START;
    int created = 0;
    int32_t st = PION_WIN_OPS_E_NOMEM;
    if (!n || !b || (display_len && !d) || (desc_len && !desc.lpDescription) || (sddl_len && !acl)) goto done;
    if (acl) {
        PACL dacl = NULL;
        BOOL present, defaulted;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl, SDDL_REVISION_1, &sd, NULL) ||
            !GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) || !present || !dacl) {
            st = refuse(out, PION_WIN_OPS_FIELD_DACL_SDDL, PION_WIN_OPS_BAD_FORMAT);
            goto done;
        }
    }
    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    if (!scm) goto failed;
    svc = CreateServiceW(scm, n, d, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, start, SERVICE_ERROR_NORMAL,
                         b, NULL, NULL, NULL, NULL, NULL);
    if (svc) {
        created = 1;
        if (sd && !SetServiceObjectSecurity(svc, DACL_SECURITY_INFORMATION, sd)) goto failed;
    } else {
        if (GetLastError() != ERROR_SERVICE_EXISTS) goto failed;
        svc = OpenServiceW(scm, n, SERVICE_CHANGE_CONFIG | (sd ? WRITE_DAC : 0));
        if (!svc || !ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, start, SERVICE_ERROR_NORMAL,
                                           b, NULL, NULL, NULL, L"LocalSystem", L"", d)) goto failed;
    }
    if (desc.lpDescription && !ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc)) goto failed;
    if (!created && sd && !SetServiceObjectSecurity(svc, DACL_SECURITY_INFORMATION, sd)) goto failed;
    st = PION_WIN_OPS_OK;
    goto done;
failed:
    st = service_error(out, GetLastError(), PION_WIN_OPS_STAGE_SCM);
    if (created && !DeleteService(svc)) {
        DWORD err = GetLastError();
        if (err != ERROR_SERVICE_MARKED_FOR_DELETE) st = service_error(out, err, PION_WIN_OPS_STAGE_SCM);
    }
done:
    if (svc) CloseServiceHandle(svc);
    if (scm) CloseServiceHandle(scm);
    if (sd) LocalFree(sd);
    free(n);
    free(d);
    free(b);
    free(acl);
    free(desc.lpDescription);
    return st;
#endif
}

typedef enum { SVC_QUERY, SVC_START, SVC_DELETE } svc_op_t;

#if defined(_WIN32)
static DWORD service_poll(SC_HANDLE svc, svc_op_t op, int64_t timeout, int64_t *out) {
    if (op == SVC_START && !StartServiceW(svc, 0, NULL)) {
        DWORD err = GetLastError();
        if (err != ERROR_SERVICE_ALREADY_RUNNING) return err;
    }
    ULONGLONG begin = GetTickCount64();
    int send_stop = op == SVC_DELETE;
    for (;;) {
        SERVICE_STATUS_PROCESS s;
        DWORD bytes;
        if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (BYTE *)&s, sizeof s, &bytes)) return GetLastError();
        if (op != SVC_DELETE) {
            out[0] = (int32_t)s.dwCurrentState;
            out[1] = (int32_t)s.dwWin32ExitCode;
            out[2] = (int32_t)s.dwServiceSpecificExitCode;
            out[3] = s.dwCurrentState == SERVICE_STOPPED;
        }
        if (s.dwCurrentState == SERVICE_STOPPED || op == SVC_QUERY) break;
        if (send_stop && s.dwCurrentState != SERVICE_STOP_PENDING) {
            SERVICE_STATUS ss;
            if (ControlService(svc, SERVICE_CONTROL_STOP, &ss)) {
                send_stop = 0;
            } else {
                DWORD err = GetLastError();
                if (err == ERROR_SERVICE_NOT_ACTIVE) break;
                if (err != ERROR_SERVICE_CANNOT_ACCEPT_CTRL) return err;
            }
        }
        DWORD slice = 50;
        if (timeout >= 0) {
            ULONGLONG elapsed = GetTickCount64() - begin;
            if (elapsed >= (ULONGLONG)timeout) break;
            ULONGLONG left = (ULONGLONG)timeout - elapsed;
            if (left < slice) slice = (DWORD)left;
        }
        Sleep(slice);
    }
    if (op == SVC_DELETE && !DeleteService(svc)) {
        DWORD err = GetLastError();
        if (err != ERROR_SERVICE_MARKED_FOR_DELETE) return err;
    }
    return 0;
}
#endif

static int32_t service_action(const uint8_t *name, int64_t len, svc_op_t op, int64_t timeout, int64_t *out) {
    int32_t st = service_name(name, len, out);
    if (st) return st;
#if !defined(_WIN32)
    (void)op;
    (void)timeout;
    return PION_WIN_OPS_E_UNSUPPORTED;
#else
    wchar_t *n = wide(name, len);
    if (!n) return PION_WIN_OPS_E_NOMEM;
    DWORD access = SERVICE_QUERY_STATUS;
    if (op == SVC_DELETE) access |= DELETE | SERVICE_STOP;
    if (op == SVC_START) access |= SERVICE_START;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc = scm ? OpenServiceW(scm, n, access) : NULL;
    DWORD err = svc ? service_poll(svc, op, timeout, out) : GetLastError();
    if (svc) CloseServiceHandle(svc);
    if (scm) CloseServiceHandle(scm);
    free(n);
    if (err == ERROR_SERVICE_DOES_NOT_EXIST) return PION_WIN_OPS_E_NOT_FOUND;
    if (op == SVC_DELETE && err == ERROR_SERVICE_MARKED_FOR_DELETE) return 0;
    return err ? service_error(out, err, PION_WIN_OPS_STAGE_SCM) : 0;
#endif
}

int32_t pion_win_ops_service_query_status(const uint8_t *name, int64_t len, int64_t *out) {
    return service_action(name, len, SVC_QUERY, 0, out);
}

int32_t pion_win_ops_service_start_and_wait(const uint8_t *name, int64_t len, int64_t timeout, int64_t *out) {
    return service_action(name, len, SVC_START, timeout, out);
}

int32_t pion_win_ops_service_delete(const uint8_t *name, int64_t len, int64_t timeout, int64_t *out) {
    return service_action(name, len, SVC_DELETE, timeout, out);
}

// One dispatcher per process. Reserve a slot number outside the named mutex range.
// Under g_table_lock, busy covers startup through join. The atomic word is zero until
// startup succeeds, so even a guessed handle cannot finish a half-built session.
#if defined(_WIN32) || defined(PION_WIN_OPS_TESTING)
#define SVC_SLOT 0xffffu
static uint64_t svc_generation;
static int svc_busy;
static volatile uint64_t svc_word, svc_stop;
static mx_lock_t svc_status_lock = MX_LOCK_INIT;

#if defined(_WIN32)
static HANDLE ev_started, ev_done, svc_thread;
static wchar_t *svc_name;
static SERVICE_STATUS_HANDLE svc_status;
#else
enum {
    SERVICE_RUNNING = 4, SERVICE_STOP_PENDING = 3, SERVICE_STOPPED = 1,
    SERVICE_CONTROL_STOP = 1, SERVICE_CONTROL_SHUTDOWN = 5, SERVICE_CONTROL_INTERROGATE = 4,
    SERVICE_ACCEPT_STOP = 1, SERVICE_ACCEPT_SHUTDOWN = 4,
    ERROR_SERVICE_SPECIFIC_ERROR = 1066, ERROR_CALL_NOT_IMPLEMENTED = 120
};
static pthread_t svc_thread;
static mx_cond_t svc_changed = MX_COND_INIT;
static int fake_done, fake_failure, report_count;
static pion_win_ops_test_service_report_t history[3];
#endif
static uint32_t current_state, dispatcher_err, start_err, finish_err, exit_code;
static int started_ok;

// Caller holds svc_status_lock. The fake records exactly the fields sent by ServiceMain.
static uint32_t svc_report(uint32_t state) {
    uint32_t accepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    uint32_t pending = state == SERVICE_STOP_PENDING;
    uint32_t code = state == SERVICE_STOPPED ? exit_code : 0;
    uint32_t win32 = code ? ERROR_SERVICE_SPECIFIC_ERROR : 0;
    current_state = state;
#if defined(_WIN32)
    SERVICE_STATUS status = {SERVICE_WIN32_OWN_PROCESS, state, accepted, win32, code, pending, pending ? 15000 : 0};
    return SetServiceStatus(svc_status, &status) ? 0 : GetLastError();
#else
    if (report_count < 3) {
        history[report_count] = (pion_win_ops_test_service_report_t){
            state, accepted, pending ? 15000u : 0u, pending, win32, code};
    }
    report_count++;
    return 0;
#endif
}

static uint32_t svc_control(uint32_t control) {
    if (control == SERVICE_CONTROL_INTERROGATE) return 0;
    if (control != SERVICE_CONTROL_STOP && control != SERVICE_CONTROL_SHUTDOWN) return ERROR_CALL_NOT_IMPLEMENTED;
    mx_store(&svc_stop, 1);
    mx_lock(&svc_status_lock);
    if (current_state != SERVICE_STOPPED && current_state != SERVICE_STOP_PENDING) {
        svc_report(SERVICE_STOP_PENDING);
    }
    mx_unlock(&svc_status_lock);
    return 0;
}

#if defined(_WIN32)
static DWORD WINAPI ctrl_handler(DWORD control, DWORD type, void *data, void *context) {
    (void)type;
    (void)data;
    (void)context;
    return svc_control(control);
}

static void WINAPI service_main(DWORD argc, LPWSTR *argv) {
    (void)argc;
    (void)argv;
    mx_lock(&svc_status_lock);
    svc_status = RegisterServiceCtrlHandlerExW(svc_name, ctrl_handler, NULL);
    start_err = svc_status ? svc_report(SERVICE_RUNNING) : GetLastError();
    started_ok = start_err == 0;
    if (!started_ok && svc_status) {
        exit_code = start_err;
        svc_report(SERVICE_STOPPED);
    }
    int running = started_ok;
    SetEvent(ev_started);
    mx_unlock(&svc_status_lock);
    if (!running) return;
    WaitForSingleObject(ev_done, INFINITE);
    mx_lock(&svc_status_lock);
    finish_err = svc_report(SERVICE_STOPPED);
    mx_unlock(&svc_status_lock);
}

static DWORD WINAPI svc_dispatch(void *unused) {
    (void)unused;
    SERVICE_TABLE_ENTRYW table[] = {{svc_name, service_main}, {NULL, NULL}};
    if (!StartServiceCtrlDispatcherW(table)) dispatcher_err = GetLastError();
    return 0;
}

static void svc_join(void) {
    if (svc_thread) {
        WaitForSingleObject(svc_thread, INFINITE);
        CloseHandle(svc_thread);
        // STOPPED can release the dispatcher while ServiceMain still holds this lock.
        mx_lock(&svc_status_lock);
        mx_unlock(&svc_status_lock);
    }
    if (ev_started) CloseHandle(ev_started);
    if (ev_done) CloseHandle(ev_done);
    free(svc_name);
    svc_thread = ev_started = ev_done = NULL;
    svc_name = NULL;
}

static uint32_t svc_launch(void) {
    ev_started = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ev_started) return GetLastError();
    ev_done = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ev_done) return GetLastError();
    svc_thread = CreateThread(NULL, 0, svc_dispatch, NULL, 0, NULL);
    if (!svc_thread) return GetLastError();
    HANDLE waiters[] = {ev_started, svc_thread};
    DWORD result = WaitForMultipleObjects(2, waiters, FALSE, INFINITE);
    if (result == WAIT_OBJECT_0) return started_ok ? 0 : start_err;
    if (result == WAIT_OBJECT_0 + 1) return dispatcher_err ? dispatcher_err : ERROR_SERVICE_NOT_ACTIVE;
    DWORD err = GetLastError();
    SetEvent(ev_done);
    return err;
}
#else
static void *svc_dispatch(void *unused) {
    (void)unused;
    mx_lock(&svc_status_lock);
    if (fake_failure) {
        dispatcher_err = (uint32_t)fake_failure;
    } else {
        svc_report(SERVICE_RUNNING);
        started_ok = 1;
    }
    mx_cond_broadcast(&svc_changed);
    if (started_ok) {
        while (!fake_done) mx_cond_wait(&svc_changed, &svc_status_lock);
        finish_err = svc_report(SERVICE_STOPPED);
    }
    mx_unlock(&svc_status_lock);
    return NULL;
}

static uint32_t svc_launch(void) {
    fake_done = report_count = 0;
    int err = pthread_create(&svc_thread, NULL, svc_dispatch, NULL);
    if (err) return (uint32_t)err;
    mx_lock(&svc_status_lock);
    while (!started_ok && !dispatcher_err) mx_cond_wait(&svc_changed, &svc_status_lock);
    mx_unlock(&svc_status_lock);
    if (dispatcher_err) pthread_join(svc_thread, NULL);
    return dispatcher_err;
}

int32_t pion_win_ops_test_service_control(uint32_t control) {
    return (int32_t)svc_control(control);
}

int32_t pion_win_ops_test_service_reports(pion_win_ops_test_service_report_t reports[3]) {
    mx_lock(&svc_status_lock);
    memcpy(reports, history, sizeof history);
    int count = report_count;
    mx_unlock(&svc_status_lock);
    return count;
}

void pion_win_ops_test_service_last_generation(void) {
    mx_lock(&g_table_lock);
    if (!svc_busy) svc_generation = MX_MAX_GEN - 1;
    mx_unlock(&g_table_lock);
}
#endif

static void svc_release(void) {
    mx_lock(&g_table_lock);
    mx_store(&svc_word, 0);
    svc_busy = 0;
    mx_unlock(&g_table_lock);
}

static int32_t svc_begin(const uint8_t *name, int64_t len, int failure, int64_t *out) {
    mx_lock(&g_table_lock);
    if (svc_busy || svc_generation == MX_MAX_GEN) {
        int kind = svc_busy ? PION_WIN_OPS_BAD_RANGE : PION_WIN_OPS_BAD_TOO_LONG;
        mx_unlock(&g_table_lock);
        return refuse(out, PION_WIN_OPS_FIELD_SESSION, kind);
    }
    svc_busy = 1;
    uint64_t gen = ++svc_generation;
    mx_unlock(&g_table_lock);

    mx_store(&svc_stop, 0);
    started_ok = 0;
    dispatcher_err = start_err = finish_err = exit_code = 0;
    current_state = SERVICE_STOPPED;
#if defined(_WIN32)
    (void)failure;
    svc_name = wide(name, len);
    if (!svc_name) {
        svc_release();
        return PION_WIN_OPS_E_NOMEM;
    }
#else
    (void)name;
    (void)len;
    fake_failure = failure;
#endif
    uint32_t err = svc_launch();
    if (err) {
#if defined(_WIN32)
        svc_join();
#endif
        svc_release();
        return service_error(out, err, PION_WIN_OPS_STAGE_SERVICE_DISPATCH);
    }
    out[0] = (int64_t)((gen << 16) | SVC_SLOT);
    mx_store(&svc_word, gen << MX_GEN_SHIFT);
    return 0;
}

#if !defined(_WIN32)
int32_t pion_win_ops_test_service_start(int32_t failure, int64_t *out) {
    clear_out(out);
    return svc_begin(NULL, 0, failure, out);
}
#endif

static int svc_claim(int64_t handle, int closing) {
    uint64_t gen = (uint64_t)handle >> 16;
    if (handle <= 0 || !gen || (handle & 0xffff) != SVC_SLOT) return 0;
    uint64_t word = mx_load(&svc_word);
    while ((word >> MX_GEN_SHIFT) == gen && !(word & MX_CLOSING)) {
        if (!closing && (word & MX_INFLIGHT) == MX_INFLIGHT) return 0;
        if (mx_cas(&svc_word, &word, closing ? word | MX_CLOSING : word + 1)) return 1;
    }
    return 0;
}
#endif

int32_t pion_win_ops_service_session_start(const uint8_t *name, int64_t len, int64_t *out) {
    int32_t st = service_name(name, len, out);
    if (st) return st;
#if defined(_WIN32)
    return svc_begin(name, len, 0, out);
#else
    return PION_WIN_OPS_E_UNSUPPORTED;
#endif
}

int32_t pion_win_ops_service_session_stop_requested(int64_t handle) {
#if defined(_WIN32) || defined(PION_WIN_OPS_TESTING)
    if (!svc_claim(handle, 0)) return 0;
    int requested = (int)mx_load(&svc_stop);
    uint64_t prev = mx_fetch_sub(&svc_word, 1);
    if ((prev & MX_CLOSING) && (prev & MX_INFLIGHT) == 1) {
        mx_lock(&g_table_lock);
        mx_cond_broadcast(&g_table_cond);
        mx_unlock(&g_table_lock);
    }
    return requested;
#else
    (void)handle;
    return 0;
#endif
}

int32_t pion_win_ops_service_session_finish(int64_t handle, int32_t code, int64_t *out) {
    clear_out(out);
#if defined(_WIN32) || defined(PION_WIN_OPS_TESTING)
    mx_lock(&g_table_lock);
    if (!svc_claim(handle, 1)) {
        mx_unlock(&g_table_lock);
        return refuse(out, PION_WIN_OPS_FIELD_SESSION, PION_WIN_OPS_BAD_FORMAT);
    }
    while (mx_load(&svc_word) & MX_INFLIGHT) mx_cond_wait(&g_table_cond, &g_table_lock);
    mx_unlock(&g_table_lock);
    mx_lock(&svc_status_lock);
    exit_code = (uint32_t)code;
#if defined(_WIN32)
    SetEvent(ev_done);
    mx_unlock(&svc_status_lock);
    svc_join();
#else
    fake_done = 1;
    mx_cond_broadcast(&svc_changed);
    mx_unlock(&svc_status_lock);
    pthread_join(svc_thread, NULL);
#endif
    uint32_t err = finish_err ? finish_err : dispatcher_err;
    svc_release();
    return err ? service_error(out, err, PION_WIN_OPS_STAGE_SERVICE_STATUS) : 0;
#else
    (void)handle;
    (void)code;
    return refuse(out, PION_WIN_OPS_FIELD_SESSION, PION_WIN_OPS_BAD_FORMAT);
#endif
}
