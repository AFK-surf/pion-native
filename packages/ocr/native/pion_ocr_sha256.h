// Portable FIPS 180-4 SHA-256 for packages/ocr (part of pion_ocr.c).
#ifndef PION_OCR_SHA256_H
#define PION_OCR_SHA256_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t h[8];
    uint8_t part[64];
    size_t in_part;
    uint64_t total;
} po_sha_t;

static const uint32_t PO_SHA_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t po_ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void po_sha_blocks(uint32_t h[8], const uint8_t *p, size_t blocks) {
    for (; blocks > 0; blocks--, p += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
                   ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
        }
        for (int i = 16; i < 64; i++) {
            const uint32_t a = w[i - 15], b = w[i - 2];
            w[i] = w[i - 16] + w[i - 7] + (po_ror32(a, 7) ^ po_ror32(a, 18) ^ (a >> 3)) +
                   (po_ror32(b, 17) ^ po_ror32(b, 19) ^ (b >> 10));
        }
        uint32_t s[8];
        memcpy(s, h, sizeof s);
        for (int i = 0; i < 64; i++) {
            const uint32_t t1 = s[7] + (po_ror32(s[4], 6) ^ po_ror32(s[4], 11) ^ po_ror32(s[4], 25)) +
                                ((s[4] & s[5]) ^ (~s[4] & s[6])) + PO_SHA_K[i] + w[i];
            const uint32_t t2 = (po_ror32(s[0], 2) ^ po_ror32(s[0], 13) ^ po_ror32(s[0], 22)) +
                                ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            s[7] = s[6];
            s[6] = s[5];
            s[5] = s[4];
            s[4] = s[3] + t1;
            s[3] = s[2];
            s[2] = s[1];
            s[1] = s[0];
            s[0] = t1 + t2;
        }
        for (int i = 0; i < 8; i++) {
            h[i] += s[i];
        }
    }
}

static void po_sha_init(po_sha_t *s) {
    static const uint32_t iv[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    memcpy(s->h, iv, sizeof iv);
    s->in_part = 0;
    s->total = 0;
}

static void po_sha_update(po_sha_t *s, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    s->total += (uint64_t)n;
    if (s->in_part > 0) {
        const size_t need = 64 - s->in_part;
        const size_t take = n < need ? n : need;
        memcpy(s->part + s->in_part, p, take);
        s->in_part += take;
        p += take;
        n -= take;
        if (s->in_part == 64) {
            po_sha_blocks(s->h, s->part, 1);
            s->in_part = 0;
        }
    }
    if (n >= 64) {
        const size_t blocks = n / 64;
        po_sha_blocks(s->h, p, blocks);
        p += blocks * 64;
        n -= blocks * 64;
    }
    if (n > 0) {
        memcpy(s->part, p, n);
        s->in_part = n;
    }
}

static void po_sha_hex(po_sha_t *s, char out[65]) {
    static const char hex[] = "0123456789abcdef";
    const uint64_t bits = s->total * 8;
    uint8_t pad = 0x80;
    po_sha_update(s, &pad, 1);
    uint8_t zero[64] = {0};
    if (s->in_part > 56) {
        po_sha_update(s, zero, 64 - s->in_part);
    }
    po_sha_update(s, zero, 56 - s->in_part);
    uint8_t len_be[8];
    for (int i = 0; i < 8; i++) {
        len_be[i] = (uint8_t)(bits >> (56 - i * 8));
    }
    po_sha_update(s, len_be, 8);
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            out[i * 8 + j] = hex[(s->h[i] >> (28 - j * 4)) & 0xFu];
        }
    }
    out[64] = '\0';
}

#endif
