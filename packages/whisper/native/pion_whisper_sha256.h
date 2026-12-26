// SHA-256 (FIPS 180-4), a part of pion_whisper.c. A model is up to 3 GB, so it uses the processor's own steps where
// there are any.
typedef struct {
    uint32_t h[8];
    uint8_t part[64];
    size_t in_part;
    uint64_t total;
    int plain; // tests compare both ways
} pw_sha_t;

static const uint32_t PW_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static uint32_t pw_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void pw_sha_plain(uint32_t h[8], const uint8_t *p, size_t blocks) {
    for (; blocks > 0; blocks--, p += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
        }
        for (int i = 16; i < 64; i++) {
            uint32_t a = w[i - 15], b = w[i - 2];
            w[i] = w[i - 16] + w[i - 7] + (pw_ror(a, 7) ^ pw_ror(a, 18) ^ (a >> 3)) + (pw_ror(b, 17) ^ pw_ror(b, 19) ^ (b >> 10));
        }
        uint32_t s[8];
        memcpy(s, h, sizeof s);
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = s[7] + (pw_ror(s[4], 6) ^ pw_ror(s[4], 11) ^ pw_ror(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + PW_K[i] + w[i];
            uint32_t t2 = (pw_ror(s[0], 2) ^ pw_ror(s[0], 13) ^ pw_ror(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            memmove(s + 1, s, 7 * sizeof s[0]);
            s[4] += t1;
            s[0] = t1 + t2;
        }
        for (int i = 0; i < 8; i++) {
            h[i] += s[i];
        }
    }
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <immintrin.h>
#define PW_SHA_FAST 1
static int pw_sha_has_fast(void) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!__get_cpuid(1, &a, &b, &c, &d) || (c & (1u << 19)) == 0) { // SSE4.1
        return 0;
    }
    return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & (1u << 29)) != 0;
}
__attribute__((target("sha,sse4.1,ssse3"))) static void pw_sha_fast(uint32_t h[8], const uint8_t *p, size_t blocks) {
#if defined(__AVX__)
    // The SHA steps have only the old encoding; the compiler may write what is around them in that of AVX. While upper halves
    // of registers are in use (below -O2, GCC leaves them so), a Xeon 8573C stalls at each change between the two: a block
    // takes 7 us then, not 0.05.
    _mm256_zeroupper();
#endif
    const __m128i swap = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
    __m128i t = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)(const void *)h), 0xB1);
    __m128i s1 = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)(const void *)(h + 4)), 0x1B);
    __m128i s0 = _mm_alignr_epi8(t, s1, 8); // ABEF
    s1 = _mm_blend_epi16(s1, t, 0xF0);      // CDGH
    for (; blocks > 0; blocks--, p += 64) {
        __m128i was0 = s0, was1 = s1, w[4];
        for (int i = 0; i < 16; i++) {
            __m128i m;
            if (i < 4) {
                m = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(const void *)(p + i * 16)), swap);
            } else {
                __m128i x = _mm_sha256msg1_epu32(w[i & 3], w[(i + 1) & 3]);
                x = _mm_add_epi32(x, _mm_alignr_epi8(w[(i + 3) & 3], w[(i + 2) & 3], 4));
                m = _mm_sha256msg2_epu32(x, w[(i + 3) & 3]);
            }
            w[i & 3] = m;
            __m128i k = _mm_add_epi32(m, _mm_loadu_si128((const __m128i *)(const void *)(PW_K + i * 4)));
            s1 = _mm_sha256rnds2_epu32(s1, s0, k);
            s0 = _mm_sha256rnds2_epu32(s0, s1, _mm_shuffle_epi32(k, 0x0E));
        }
        s0 = _mm_add_epi32(s0, was0);
        s1 = _mm_add_epi32(s1, was1);
    }
    t = _mm_shuffle_epi32(s0, 0x1B);
    s1 = _mm_shuffle_epi32(s1, 0xB1);
    _mm_storeu_si128((__m128i *)(void *)h, _mm_blend_epi16(t, s1, 0xF0));
    _mm_storeu_si128((__m128i *)(void *)(h + 4), _mm_alignr_epi8(s1, t, 8));
}
#elif defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
#include <arm_neon.h>
#define PW_SHA_FAST 1
#if defined(__APPLE__)
static int pw_sha_has_fast(void) { return 1; }
#else
#include <sys/auxv.h>
static int pw_sha_has_fast(void) { return (getauxval(AT_HWCAP) & (1ul << 6)) != 0; } // HWCAP_SHA2
#endif
#if defined(__clang__)
__attribute__((target("sha2")))
#else
__attribute__((target("+crypto")))
#endif
static void pw_sha_fast(uint32_t h[8], const uint8_t *p, size_t blocks) {
    uint32x4_t s0 = vld1q_u32(h), s1 = vld1q_u32(h + 4);
    for (; blocks > 0; blocks--, p += 64) {
        uint32x4_t was0 = s0, was1 = s1, w[4];
        for (int i = 0; i < 16; i++) {
            if (i < 4) {
                w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + i * 16)));
            } else {
                w[i & 3] = vsha256su1q_u32(vsha256su0q_u32(w[i & 3], w[(i + 1) & 3]), w[(i + 2) & 3], w[(i + 3) & 3]);
            }
            uint32x4_t k = vaddq_u32(w[i & 3], vld1q_u32(PW_K + i * 4)), t = s0;
            s0 = vsha256hq_u32(s0, s1, k);
            s1 = vsha256h2q_u32(s1, t, k);
        }
        s0 = vaddq_u32(s0, was0);
        s1 = vaddq_u32(s1, was1);
    }
    vst1q_u32(h, s0);
    vst1q_u32(h + 4, s1);
}
#endif

static void pw_sha_blocks(pw_sha_t *s, const uint8_t *p, size_t blocks) {
#if defined(PW_SHA_FAST)
    if (!s->plain) {
        pw_sha_fast(s->h, p, blocks);
        return;
    }
#endif
    pw_sha_plain(s->h, p, blocks);
}

static void pw_sha_start(pw_sha_t *s, int plain) {
    static const uint32_t H[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memset(s, 0, sizeof *s);
    memcpy(s->h, H, sizeof H);
#if defined(PW_SHA_FAST)
    s->plain = plain || !pw_sha_has_fast();
#else
    s->plain = 1;
    (void)plain;
#endif
}

static void pw_sha_add(pw_sha_t *s, const void *data, size_t n) {
    const uint8_t *p = data;
    s->total += n;
    if (s->in_part > 0) {
        size_t k = 64 - s->in_part < n ? 64 - s->in_part : n;
        memcpy(s->part + s->in_part, p, k);
        s->in_part += k;
        p += k;
        n -= k;
        if (s->in_part < 64) {
            return;
        }
        pw_sha_blocks(s, s->part, 1);
        s->in_part = 0;
    }
    pw_sha_blocks(s, p, n / 64);
    memcpy(s->part, p + n / 64 * 64, n % 64);
    s->in_part = n % 64;
}

static void pw_sha_hex(pw_sha_t *s, char hex[65]) {
    uint64_t bits = s->total * 8;
    uint8_t end[72] = {0x80};
    size_t pad = (s->in_part < 56 ? 56 : 120) - s->in_part;
    for (int i = 0; i < 8; i++) {
        end[pad + (size_t)i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    pw_sha_add(s, end, pad + 8);
    for (int i = 0; i < 32; i++) {
        uint32_t b = s->h[i / 4] >> (24 - 8 * (i % 4)) & 255;
        hex[i * 2] = "0123456789abcdef"[b >> 4];
        hex[i * 2 + 1] = "0123456789abcdef"[b & 15];
    }
    hex[64] = 0;
}
