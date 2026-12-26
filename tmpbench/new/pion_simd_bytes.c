/*
 * On-demand Native SIMD byte / substring search runtime
 * (`pion_simd_bytes.o` member inside `libpionrt_simd.a`).
 *
 * Compiled as a separate archive member so programs that do not call
 * `simd_find_byte_{bytes,str}` / `simd_find_any{2,3,4}_{bytes,str}` /
 * `simd_find_ascii_special2_{bytes,str}` / `simd_find_{bytes,str}` /
 * `simd_find_range_bytes` / `simd_{mismatch,cmp}_bytes` /
 * `simd_count_chars_bytes` / `simd_count_ones_u64` (including every other SIMD caller) link +0 B of
 * this code.
 *
 * Contract (SPEC.md §4.2), identical on every backend (this file, the Native
 * QBE scalar fallback and the Wasm32 `+simd128` kernels in
 * `compiler/src/core/simd_bytes.pion`):
 *   - before any access: a null object, `start < 0 || start > len` or
 *     `end < start || end > len` calls `pion_panic_oob` (null: `(start, 0)`;
 *     bad `start`: `(start, len)`; bad `end`: `(end, len)`);
 *   - byte arguments use their low 8 bits;
 *   - `find_byte` / `find_any{2,3,4}` / `find_ascii_special2` return the
 *     leftmost matching index in `[start, end)`, else -1;
 *     `find_ascii_special2` matches `(uint8_t)c < 0x20 || (uint8_t)c >= 0x80 ||
 *     c == (b0 & 0xFF) || c == (b1 & 0xFF)` (i.e. `(int8_t)c < 32 || c == c0 || c == c1`);
 *   - `find` returns the leftmost `i` in `[start, end - m]` with
 *     `hay[i .. i + m) == needle`: `start` for an empty needle, -1 when
 *     `m > end - start` or no match. `m == 1` is `find_byte`; `m >= 2` runs a
 *     first/last-byte SIMD prefilter with an exact check of each candidate,
 *     and once the candidate checks cost more than `4 * scanned + 256` bytes
 *     it finishes the rest with the linear Two-Way algorithm (Crochemore and
 *     Perrin), so the worst case stays O(n + m) with O(1) extra memory;
 *     `find_range` takes the needle as a range too, checked after the haystack;
 *   - `mismatch` / `cmp` compare `a[a_start .. a_end)` with
 *     `b[b_start .. b_end)`, checking the range of `a` first and then that of
 *     `b`: the length of the common prefix, and -1 / 0 / 1 for the unsigned
 *     lexicographic order (a proper prefix is smaller);
 *   - `count_chars` is the number of bytes outside `0x80 .. 0xBF` in
 *     `[start, end)`, whatever the bytes are;
 *   - `count_ones_u64` is the number of set bits in the elements `[start, end)`
 *     of a `FixedArray[UInt64]`, as 64 bits.
 */
#include "pion_rt.h"

#include <stdint.h>
#include <string.h>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define PION_SB_NEON 1
#elif defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#define PION_SB_SSE2 1
#if (defined(__GNUC__) || defined(__clang__)) && !(defined(_WIN32) && !defined(__clang__))
#include <immintrin.h>
#define PION_SB_AVX2_RUNTIME 1
#endif
#endif

/* Paths that only adversarial or tiny inputs reach: optimized for size. */
#if defined(__GNUC__) || defined(__clang__)
#define PION_SB_COLD __attribute__((cold, noinline))
#define PION_SB_NOINLINE __attribute__((noinline))
#else
#define PION_SB_COLD
#define PION_SB_NOINLINE
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static inline uint32_t pion_sb_ctz32(uint32_t x) {
    unsigned long r;
    _BitScanForward(&r, x);
    return (uint32_t)r;
}
static inline uint32_t pion_sb_ctz64(uint64_t x) {
    unsigned long r;
    _BitScanForward64(&r, x);
    return (uint32_t)r;
}
#define pion_sb_bswap32(x) _byteswap_ulong(x)
#define pion_sb_bswap64(x) _byteswap_uint64(x)
#else
#define pion_sb_bswap32(x) __builtin_bswap32(x)
#define pion_sb_bswap64(x) __builtin_bswap64(x)
#define pion_sb_ctz32(x) ((uint32_t)__builtin_ctz(x))
#define pion_sb_ctz64(x) ((uint32_t)__builtin_ctzll(x))
#endif

/*
 * Vector level used by the kernels: -1 = detect on first call, 0 = scalar,
 * 1 = 16-byte SSE2 / NEON, 2 = 32-byte AVX2 (x86_64 with AVX2 only; every such
 * CPU has `popcnt` too).
 * `runtime/test_simd.c` lowers it to run every path on one machine.
 */
#if defined(PION_SB_AVX2_RUNTIME)
int32_t pion_simd_bytes_level = -1;

PION_SB_COLD static int32_t pion_sb_probe_avx2(void) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    if (eax < 7u) return 0;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    /* Require OSXSAVE (bit 27) and AVX (bit 28). */
    if ((ecx & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) return 0;
    uint32_t xcr0_lo = 0, xcr0_hi = 0;
    /* xgetbv (0F 01 D0) with ecx=0, encoded raw so baseline -O2 needs no -mxsave. */
    __asm__ __volatile__(".byte 0x0f, 0x01, 0xd0" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
    (void)xcr0_hi;
    if ((xcr0_lo & 0x6u) != 0x6u) return 0;
    __asm__ __volatile__("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
    return (ebx & (1u << 5)) != 0u;
}

static inline int32_t pion_sb_level(void) {
    int32_t v = __atomic_load_n(&pion_simd_bytes_level, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        v = pion_sb_probe_avx2() ? 2 : 1;
        __atomic_store_n(&pion_simd_bytes_level, v, __ATOMIC_RELAXED);
    }
    return v;
}
#elif defined(PION_SB_SSE2) || defined(PION_SB_NEON)
int32_t pion_simd_bytes_level = -1;
static inline int32_t pion_sb_level(void) {
    int32_t v = pion_simd_bytes_level;
    return v < 0 ? 1 : (v > 1 ? 1 : v);
}
#else
int32_t pion_simd_bytes_level = -1;
static inline int32_t pion_sb_level(void) {
    return 0;
}
#endif

/* ---- argument checks ------------------------------------------------------ */

static inline const uint8_t *pion_sb_range(const uint8_t *data, int64_t len, int32_t start, int32_t end) {
    if (start < 0 || (int64_t)start > len) pion_panic_oob((int64_t)start, len);
    if (end < start || (int64_t)end > len) pion_panic_oob((int64_t)end, len);
    return data;
}

static inline const uint8_t *pion_sb_bytes(void *obj, int32_t start, int32_t end) {
    if (__builtin_expect(!obj, 0)) pion_panic_oob((int64_t)start, 0);
    const PionBytes *b = (const PionBytes *)obj;
    return pion_sb_range(b->data, b->len, start, end);
}

static inline const uint8_t *pion_sb_str(void *obj, int32_t start, int32_t end) {
    if (__builtin_expect(!obj, 0)) pion_panic_oob((int64_t)start, 0);
    const PionString *s = (const PionString *)obj;
    return pion_sb_range((const uint8_t *)s->data, s->len, start, end);
}

/* ---- single byte / either of two bytes ----------------------------------- */

#if defined(PION_SB_AVX2_RUNTIME)
__attribute__((target("avx2")))
static int64_t pion_sb_find1_avx2(const uint8_t *p, int64_t n, uint8_t c) {
    __m256i vc = _mm256_set1_epi8((char)c);
    int64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint32_t m = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(p + i)), vc));
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if (p[i] == c) return i;
    }
    return -1;
}

__attribute__((target("avx2")))
static int64_t pion_sb_find2_avx2(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    __m256i v0 = _mm256_set1_epi8((char)c0);
    __m256i v1 = _mm256_set1_epi8((char)c1);
    int64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(p + i));
        uint32_t m = (uint32_t)_mm256_movemask_epi8(_mm256_or_si256(_mm256_cmpeq_epi8(v, v0), _mm256_cmpeq_epi8(v, v1)));
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if (p[i] == c0 || p[i] == c1) return i;
    }
    return -1;
}

__attribute__((target("avx2")))
static int64_t pion_sb_find3_avx2(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2) {
    __m256i v0 = _mm256_set1_epi8((char)c0);
    __m256i v1 = _mm256_set1_epi8((char)c1);
    __m256i v2 = _mm256_set1_epi8((char)c2);
    int64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(p + i));
        __m256i eq = _mm256_or_si256(_mm256_or_si256(_mm256_cmpeq_epi8(v, v0), _mm256_cmpeq_epi8(v, v1)),
                                     _mm256_cmpeq_epi8(v, v2));
        uint32_t m = (uint32_t)_mm256_movemask_epi8(eq);
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if (p[i] == c0 || p[i] == c1 || p[i] == c2) return i;
    }
    return -1;
}

__attribute__((target("avx2")))
static int64_t pion_sb_find4_avx2(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) {
    __m256i v0 = _mm256_set1_epi8((char)c0);
    __m256i v1 = _mm256_set1_epi8((char)c1);
    __m256i v2 = _mm256_set1_epi8((char)c2);
    __m256i v3 = _mm256_set1_epi8((char)c3);
    int64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(p + i));
        __m256i eq01 = _mm256_or_si256(_mm256_cmpeq_epi8(v, v0), _mm256_cmpeq_epi8(v, v1));
        __m256i eq23 = _mm256_or_si256(_mm256_cmpeq_epi8(v, v2), _mm256_cmpeq_epi8(v, v3));
        uint32_t m = (uint32_t)_mm256_movemask_epi8(_mm256_or_si256(eq01, eq23));
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if (p[i] == c0 || p[i] == c1 || p[i] == c2 || p[i] == c3) return i;
    }
    return -1;
}

__attribute__((target("avx2")))
static int64_t pion_sb_find_as2_avx2(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    __m256i v32 = _mm256_set1_epi8(32);
    __m256i v0 = _mm256_set1_epi8((char)c0);
    __m256i v1 = _mm256_set1_epi8((char)c1);
    int64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(p + i));
        __m256i eq = _mm256_or_si256(_mm256_cmpgt_epi8(v32, v),
                                     _mm256_or_si256(_mm256_cmpeq_epi8(v, v0), _mm256_cmpeq_epi8(v, v1)));
        uint32_t m = (uint32_t)_mm256_movemask_epi8(eq);
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if ((int8_t)p[i] < 32 || p[i] == c0 || p[i] == c1) return i;
    }
    return -1;
}
#endif

#if defined(PION_SB_SSE2)
static int64_t pion_sb_find1_v16(const uint8_t *p, int64_t n, uint8_t c) {
    __m128i vc = _mm_set1_epi8((char)c);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint32_t m = (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(p + i)), vc));
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if (p[i] == c) return i;
    }
    return -1;
}

static int64_t pion_sb_find2_v16(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    __m128i v0 = _mm_set1_epi8((char)c0);
    __m128i v1 = _mm_set1_epi8((char)c1);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128((const __m128i *)(p + i));
        uint32_t m = (uint32_t)_mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi8(v, v0), _mm_cmpeq_epi8(v, v1)));
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if (p[i] == c0 || p[i] == c1) return i;
    }
    return -1;
}

static int64_t pion_sb_find3_v16(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2) {
    __m128i v0 = _mm_set1_epi8((char)c0);
    __m128i v1 = _mm_set1_epi8((char)c1);
    __m128i v2 = _mm_set1_epi8((char)c2);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128((const __m128i *)(p + i));
        __m128i eq = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, v0), _mm_cmpeq_epi8(v, v1)),
                                  _mm_cmpeq_epi8(v, v2));
        uint32_t m = (uint32_t)_mm_movemask_epi8(eq);
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if (p[i] == c0 || p[i] == c1 || p[i] == c2) return i;
    }
    return -1;
}

static int64_t pion_sb_find4_v16(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) {
    __m128i v0 = _mm_set1_epi8((char)c0);
    __m128i v1 = _mm_set1_epi8((char)c1);
    __m128i v2 = _mm_set1_epi8((char)c2);
    __m128i v3 = _mm_set1_epi8((char)c3);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128((const __m128i *)(p + i));
        __m128i eq01 = _mm_or_si128(_mm_cmpeq_epi8(v, v0), _mm_cmpeq_epi8(v, v1));
        __m128i eq23 = _mm_or_si128(_mm_cmpeq_epi8(v, v2), _mm_cmpeq_epi8(v, v3));
        uint32_t m = (uint32_t)_mm_movemask_epi8(_mm_or_si128(eq01, eq23));
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if (p[i] == c0 || p[i] == c1 || p[i] == c2 || p[i] == c3) return i;
    }
    return -1;
}

static int64_t pion_sb_find_as2_v16(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    __m128i v32 = _mm_set1_epi8(32);
    __m128i v0 = _mm_set1_epi8((char)c0);
    __m128i v1 = _mm_set1_epi8((char)c1);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128((const __m128i *)(p + i));
        __m128i eq = _mm_or_si128(_mm_cmpgt_epi8(v32, v),
                                  _mm_or_si128(_mm_cmpeq_epi8(v, v0), _mm_cmpeq_epi8(v, v1)));
        uint32_t m = (uint32_t)_mm_movemask_epi8(eq);
        if (m) return i + pion_sb_ctz32(m);
    }
    for (; i < n; i++) {
        if ((int8_t)p[i] < 32 || p[i] == c0 || p[i] == c1) return i;
    }
    return -1;
}
#elif defined(PION_SB_NEON)
/* 4 mask bits per byte lane (`shrn` narrowing), so `ctz >> 2` is the lane. */
static inline uint64_t pion_sb_neon_mask(uint8x16_t eq) {
    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
}

static int64_t pion_sb_find1_v16(const uint8_t *p, int64_t n, uint8_t c) {
    uint8x16_t vc = vdupq_n_u8(c);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint64_t m = pion_sb_neon_mask(vceqq_u8(vld1q_u8(p + i), vc));
        if (m) return i + (pion_sb_ctz64(m) >> 2);
    }
    for (; i < n; i++) {
        if (p[i] == c) return i;
    }
    return -1;
}

static int64_t pion_sb_find2_v16(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    uint8x16_t v0 = vdupq_n_u8(c0);
    uint8x16_t v1 = vdupq_n_u8(c1);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(p + i);
        uint64_t m = pion_sb_neon_mask(vorrq_u8(vceqq_u8(v, v0), vceqq_u8(v, v1)));
        if (m) return i + (pion_sb_ctz64(m) >> 2);
    }
    for (; i < n; i++) {
        if (p[i] == c0 || p[i] == c1) return i;
    }
    return -1;
}

static int64_t pion_sb_find3_v16(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2) {
    uint8x16_t v0 = vdupq_n_u8(c0);
    uint8x16_t v1 = vdupq_n_u8(c1);
    uint8x16_t v2 = vdupq_n_u8(c2);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(p + i);
        uint8x16_t eq = vorrq_u8(vorrq_u8(vceqq_u8(v, v0), vceqq_u8(v, v1)), vceqq_u8(v, v2));
        uint64_t m = pion_sb_neon_mask(eq);
        if (m) return i + (pion_sb_ctz64(m) >> 2);
    }
    for (; i < n; i++) {
        if (p[i] == c0 || p[i] == c1 || p[i] == c2) return i;
    }
    return -1;
}

static int64_t pion_sb_find4_v16(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) {
    uint8x16_t v0 = vdupq_n_u8(c0);
    uint8x16_t v1 = vdupq_n_u8(c1);
    uint8x16_t v2 = vdupq_n_u8(c2);
    uint8x16_t v3 = vdupq_n_u8(c3);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(p + i);
        uint8x16_t eq01 = vorrq_u8(vceqq_u8(v, v0), vceqq_u8(v, v1));
        uint8x16_t eq23 = vorrq_u8(vceqq_u8(v, v2), vceqq_u8(v, v3));
        uint64_t m = pion_sb_neon_mask(vorrq_u8(eq01, eq23));
        if (m) return i + (pion_sb_ctz64(m) >> 2);
    }
    for (; i < n; i++) {
        if (p[i] == c0 || p[i] == c1 || p[i] == c2 || p[i] == c3) return i;
    }
    return -1;
}

static int64_t pion_sb_find_as2_v16(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    int8x16_t v32 = vdupq_n_s8(32);
    uint8x16_t v0 = vdupq_n_u8(c0);
    uint8x16_t v1 = vdupq_n_u8(c1);
    int64_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(p + i);
        uint8x16_t lt = vcltq_s8(vreinterpretq_s8_u8(v), v32);
        uint8x16_t eq = vorrq_u8(lt, vorrq_u8(vceqq_u8(v, v0), vceqq_u8(v, v1)));
        uint64_t m = pion_sb_neon_mask(eq);
        if (m) return i + (pion_sb_ctz64(m) >> 2);
    }
    for (; i < n; i++) {
        if ((int8_t)p[i] < 32 || p[i] == c0 || p[i] == c1) return i;
    }
    return -1;
}
#endif

static int64_t pion_sb_find1_scalar(const uint8_t *p, int64_t n, uint8_t c) {
    for (int64_t i = 0; i < n; i++) {
        if (p[i] == c) return i;
    }
    return -1;
}

static int64_t pion_sb_find2_scalar(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    for (int64_t i = 0; i < n; i++) {
        if (p[i] == c0 || p[i] == c1) return i;
    }
    return -1;
}

static int64_t pion_sb_find3_scalar(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2) {
    for (int64_t i = 0; i < n; i++) {
        if (p[i] == c0 || p[i] == c1 || p[i] == c2) return i;
    }
    return -1;
}

static int64_t pion_sb_find4_scalar(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) {
    for (int64_t i = 0; i < n; i++) {
        if (p[i] == c0 || p[i] == c1 || p[i] == c2 || p[i] == c3) return i;
    }
    return -1;
}

static int64_t pion_sb_find_as2_scalar(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    for (int64_t i = 0; i < n; i++) {
        if ((int8_t)p[i] < 32 || p[i] == c0 || p[i] == c1) return i;
    }
    return -1;
}

static int64_t pion_sb_find1(const uint8_t *p, int64_t n, uint8_t c) {
    int32_t lv = pion_sb_level();
#if defined(PION_SB_AVX2_RUNTIME)
    if (lv >= 2) return pion_sb_find1_avx2(p, n, c);
#endif
#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
    if (lv >= 1) return pion_sb_find1_v16(p, n, c);
#endif
    (void)lv;
    return pion_sb_find1_scalar(p, n, c);
}

static int64_t pion_sb_find2(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    int32_t lv = pion_sb_level();
#if defined(PION_SB_AVX2_RUNTIME)
    if (lv >= 2) return pion_sb_find2_avx2(p, n, c0, c1);
#endif
#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
    if (lv >= 1) return pion_sb_find2_v16(p, n, c0, c1);
#endif
    (void)lv;
    return pion_sb_find2_scalar(p, n, c0, c1);
}

static int64_t pion_sb_find3(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2) {
    int32_t lv = pion_sb_level();
#if defined(PION_SB_AVX2_RUNTIME)
    if (lv >= 2) return pion_sb_find3_avx2(p, n, c0, c1, c2);
#endif
#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
    if (lv >= 1) return pion_sb_find3_v16(p, n, c0, c1, c2);
#endif
    (void)lv;
    return pion_sb_find3_scalar(p, n, c0, c1, c2);
}

static int64_t pion_sb_find4(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) {
    int32_t lv = pion_sb_level();
#if defined(PION_SB_AVX2_RUNTIME)
    if (lv >= 2) return pion_sb_find4_avx2(p, n, c0, c1, c2, c3);
#endif
#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
    if (lv >= 1) return pion_sb_find4_v16(p, n, c0, c1, c2, c3);
#endif
    (void)lv;
    return pion_sb_find4_scalar(p, n, c0, c1, c2, c3);
}

static int64_t pion_sb_find_as2(const uint8_t *p, int64_t n, uint8_t c0, uint8_t c1) {
    int32_t lv = pion_sb_level();
#if defined(PION_SB_AVX2_RUNTIME)
    if (lv >= 2) return pion_sb_find_as2_avx2(p, n, c0, c1);
#endif
#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
    if (lv >= 1) return pion_sb_find_as2_v16(p, n, c0, c1);
#endif
    (void)lv;
    return pion_sb_find_as2_scalar(p, n, c0, c1);
}

/* ---- substring: Two-Way fallback ---------------------------------------- */

/*
 * Critical factorization of `nd[0 .. m)` (m >= 2): returns the split `ell`
 * (the start of the right half) and its period `*per`, from the maximal
 * suffixes under `<` and `>` (Crochemore-Perrin 1991, as in glibc
 * `critical_factorization`).
 */
PION_SB_COLD static int64_t pion_sb_crit(const uint8_t *nd, int64_t m, int64_t *per) {
    int64_t ms = -1, j = 0, k = 1, p = 1;
    while (j + k < m) {
        uint8_t a = nd[j + k], b = nd[ms + k];
        if (a < b) {
            j += k;
            k = 1;
            p = j - ms;
        } else if (a == b) {
            if (k != p) {
                k++;
            } else {
                j += p;
                k = 1;
            }
        } else {
            ms = j++;
            k = p = 1;
        }
    }
    int64_t ms1 = ms, p1 = p;
    ms = -1;
    j = 0;
    k = p = 1;
    while (j + k < m) {
        uint8_t a = nd[j + k], b = nd[ms + k];
        if (b < a) {
            j += k;
            k = 1;
            p = j - ms;
        } else if (a == b) {
            if (k != p) {
                k++;
            } else {
                j += p;
                k = 1;
            }
        } else {
            ms = j++;
            k = p = 1;
        }
    }
    if (ms1 > ms) {
        *per = p1;
        return ms1 + 1;
    }
    *per = p;
    return ms + 1;
}

/* Leftmost match of `nd[0 .. m)` (2 <= m <= n) in `h[0 .. n)`, or -1. */
PION_SB_COLD static int64_t pion_sb_two_way(const uint8_t *h, int64_t n, const uint8_t *nd, int64_t m) {
    int64_t per = 1;
    int64_t ell = pion_sb_crit(nd, m, &per);
    int64_t j = 0;
    if (ell + per <= m && memcmp(nd, nd + per, (size_t)ell) == 0) {
        /* Periodic needle: remember the matched prefix of the period. */
        int64_t mem = 0;
        while (j <= n - m) {
            int64_t i = ell > mem ? ell : mem;
            while (i < m && nd[i] == h[i + j]) i++;
            if (i >= m) {
                i = ell - 1;
                while (i >= mem && nd[i] == h[i + j]) i--;
                if (i < mem) return j;
                j += per;
                mem = m - per;
            } else {
                j += i - ell + 1;
                mem = 0;
            }
        }
    } else {
        int64_t shift = (ell > m - ell ? ell : m - ell) + 1;
        while (j <= n - m) {
            int64_t i = ell;
            while (i < m && nd[i] == h[i + j]) i++;
            if (i >= m) {
                i = ell - 1;
                while (i >= 0 && nd[i] == h[i + j]) i--;
                if (i < 0) return j;
                j += shift;
            } else {
                j += i - ell + 1;
            }
        }
    }
    return -1;
}

/* ---- substring: first/last-byte prefilter ------------------------------- */

/* Candidate check budget before Two-Way takes over at offset `pos`. */
static inline int pion_sb_over_budget(int64_t cost, int64_t pos) {
    return cost > 4 * pos + 256;
}

static inline int pion_sb_mid_eq(const uint8_t *h, const uint8_t *nd, int64_t m) {
    return m <= 2 || memcmp(h + 1, nd + 1, (size_t)(m - 2)) == 0;
}

#if defined(PION_SB_AVX2_RUNTIME)
/* Returns the match, -1, or -2 - pos to hand `[pos, n)` to Two-Way. `*done`
 * receives the first offset not covered by vector blocks. */
__attribute__((target("avx2")))
static int64_t pion_sb_sub_avx2(const uint8_t *h, int64_t n, const uint8_t *nd, int64_t m, int64_t *done) {
    __m256i vf = _mm256_set1_epi8((char)nd[0]);
    __m256i vl = _mm256_set1_epi8((char)nd[m - 1]);
    int64_t last = n - m; /* last valid start */
    int64_t i = 0, cost = 0;
    for (; i + 32 <= last + 1; i += 32) {
        __m256i a = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(h + i)), vf);
        __m256i b = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(h + i + m - 1)), vl);
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(_mm256_and_si256(a, b));
        while (mask) {
            int64_t pos = i + pion_sb_ctz32(mask);
            if (pion_sb_mid_eq(h + pos, nd, m)) return pos;
            cost += m;
            if (pion_sb_over_budget(cost, pos)) return -2 - (pos + 1);
            mask &= mask - 1;
        }
    }
    *done = i;
    return -1;
}
#endif

#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
static int64_t pion_sb_sub_v16(const uint8_t *h, int64_t n, const uint8_t *nd, int64_t m, int64_t *done) {
    int64_t last = n - m;
    int64_t i = 0, cost = 0;
#if defined(PION_SB_SSE2)
    __m128i vf = _mm_set1_epi8((char)nd[0]);
    __m128i vl = _mm_set1_epi8((char)nd[m - 1]);
    for (; i + 16 <= last + 1; i += 16) {
        __m128i a = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(h + i)), vf);
        __m128i b = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(h + i + m - 1)), vl);
        uint32_t mask = (uint32_t)_mm_movemask_epi8(_mm_and_si128(a, b));
        while (mask) {
            int64_t pos = i + pion_sb_ctz32(mask);
            if (pion_sb_mid_eq(h + pos, nd, m)) return pos;
            cost += m;
            if (pion_sb_over_budget(cost, pos)) return -2 - (pos + 1);
            mask &= mask - 1;
        }
    }
#else
    uint8x16_t vf = vdupq_n_u8(nd[0]);
    uint8x16_t vl = vdupq_n_u8(nd[m - 1]);
    for (; i + 16 <= last + 1; i += 16) {
        uint8x16_t a = vceqq_u8(vld1q_u8(h + i), vf);
        uint8x16_t b = vceqq_u8(vld1q_u8(h + i + m - 1), vl);
        uint64_t mask = pion_sb_neon_mask(vandq_u8(a, b)) & 0x1111111111111111ull;
        while (mask) {
            int64_t pos = i + (pion_sb_ctz64(mask) >> 2);
            if (pion_sb_mid_eq(h + pos, nd, m)) return pos;
            cost += m;
            if (pion_sb_over_budget(cost, pos)) return -2 - (pos + 1);
            mask &= mask - 1;
        }
    }
#endif
    *done = i;
    return -1;
}
#endif

/* Scalar prefilter over starts `[from, n - m]`, jumping between first bytes. */
PION_SB_COLD static int64_t pion_sb_sub_scalar(const uint8_t *h, int64_t n, const uint8_t *nd, int64_t m, int64_t from) {
    int64_t last = n - m;
    int64_t i = from, cost = 0;
    uint8_t f = nd[0], l = nd[m - 1];
    while (i <= last) {
        if (h[i] == f && h[i + m - 1] == l) {
            if (pion_sb_mid_eq(h + i, nd, m)) return i;
            cost += m;
            if (pion_sb_over_budget(cost, i)) {
                int64_t r = pion_sb_two_way(h + i + 1, n - i - 1, nd, m);
                return r < 0 ? -1 : i + 1 + r;
            }
        }
        i++;
    }
    return -1;
}

/* Leftmost match of `nd[0 .. m)` in `h[0 .. n)` (any m, n >= 0), or -1. */
static int64_t pion_sb_find_sub(const uint8_t *h, int64_t n, const uint8_t *nd, int64_t m) {
    if (m == 0) return 0;
    if (m > n) return -1;
    if (m == 1) return pion_sb_find1(h, n, nd[0]);
    int64_t done = 0;
    int64_t r = -1;
    int32_t lv = pion_sb_level();
#if defined(PION_SB_AVX2_RUNTIME)
    if (lv >= 2) {
        r = pion_sb_sub_avx2(h, n, nd, m, &done);
    } else
#endif
#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
    if (lv >= 1) {
        r = pion_sb_sub_v16(h, n, nd, m, &done);
    } else
#endif
    {
        (void)lv;
        return pion_sb_sub_scalar(h, n, nd, m, 0);
    }
    if (r >= 0) return r;
    if (r <= -2) {
        int64_t from = -2 - r;
        int64_t t = pion_sb_two_way(h + from, n - from, nd, m);
        return t < 0 ? -1 : from + t;
    }
    return pion_sb_sub_scalar(h, n, nd, m, done);
}

/* ---- common prefix / lexicographic order ---------------------------------- */

static inline uint32_t pion_sb_le32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline uint64_t pion_sb_le64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

/*
 * The vector kernels take `n >= 16` (`n >= 32` for AVX2) and finish on one
 * block that ends at `n` and overlaps the previous one, so no byte loop.
 */
#if defined(PION_SB_AVX2_RUNTIME)
__attribute__((target("avx2")))
static int64_t pion_sb_mismatch_avx2(const uint8_t *p, const uint8_t *q, int64_t n) {
    int64_t i = 0;
    for (;;) {
        __m256i eq = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(p + i)),
                                       _mm256_loadu_si256((const __m256i *)(q + i)));
        uint32_t m = ~(uint32_t)_mm256_movemask_epi8(eq);
        if (m) return i + pion_sb_ctz32(m);
        i += 32;
        if (i == n) return n;
        if (i > n - 32) i = n - 32;
    }
}
#endif

#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
static int64_t pion_sb_mismatch_v16(const uint8_t *p, const uint8_t *q, int64_t n) {
    int64_t i = 0;
    for (;;) {
#if defined(PION_SB_SSE2)
        __m128i eq = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(p + i)), _mm_loadu_si128((const __m128i *)(q + i)));
        uint32_t m = 0xFFFFu ^ (uint32_t)_mm_movemask_epi8(eq);
        if (m) return i + pion_sb_ctz32(m);
#else
        uint64_t m = ~pion_sb_neon_mask(vceqq_u8(vld1q_u8(p + i), vld1q_u8(q + i)));
        if (m) return i + (pion_sb_ctz64(m) >> 2);
#endif
        i += 16;
        if (i == n) return n;
        if (i > n - 16) i = n - 16;
    }
}
#endif

/* Length of the common prefix of `p[0 .. n)` and `q[0 .. n)`. */
static inline int64_t pion_sb_mismatch(const uint8_t *p, const uint8_t *q, int64_t n) {
    int64_t i = 0;
    if (n >= 8) {
        uint64_t x = pion_sb_le64(p) ^ pion_sb_le64(q);
        if (x) return pion_sb_ctz64(x) >> 3;
        if (n > 16) {
            int32_t lv = pion_sb_level();
#if defined(PION_SB_AVX2_RUNTIME)
            if (lv >= 2 && n >= 32) return pion_sb_mismatch_avx2(p, q, n);
#endif
#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
            if (lv >= 1) return pion_sb_mismatch_v16(p, q, n);
#endif
            (void)lv;
            for (i = 8; i < n - 8; i += 8) {
                x = pion_sb_le64(p + i) ^ pion_sb_le64(q + i);
                if (x) return i + (pion_sb_ctz64(x) >> 3);
            }
        }
        x = pion_sb_le64(p + n - 8) ^ pion_sb_le64(q + n - 8);
        return x ? n - 8 + (pion_sb_ctz64(x) >> 3) : n;
    }
    if (n >= 4) {
        uint64_t x = (pion_sb_le32(p) | (uint64_t)pion_sb_le32(p + n - 4) << 32) ^
                     (pion_sb_le32(q) | (uint64_t)pion_sb_le32(q + n - 4) << 32);
        if (!x) return n;
        i = pion_sb_ctz64(x) >> 3;
        return i < 4 ? i : i + n - 8;
    }
    while (i < n && p[i] == q[i]) i++;
    return i;
}

/*
 * Order of `p[0 .. n)` and `q[0 .. n)`: negative, 0 or positive. Up to 16
 * bytes (the usual index key) it is decided on big-endian words; longer ranges
 * whose first 8 bytes agree go to `memcmp`, which no kernel here beats.
 */
static inline int32_t pion_sb_order(const uint8_t *p, const uint8_t *q, int64_t n) {
    uint64_t x, y;
    if (n >= 8) {
        x = pion_sb_bswap64(pion_sb_le64(p));
        y = pion_sb_bswap64(pion_sb_le64(q));
        if (x == y) {
            if (n > 16) return memcmp(p + 8, q + 8, (size_t)(n - 8));
            x = pion_sb_bswap64(pion_sb_le64(p + n - 8));
            y = pion_sb_bswap64(pion_sb_le64(q + n - 8));
        }
    } else if (n >= 4) {
        x = (uint64_t)pion_sb_bswap32(pion_sb_le32(p)) << 32 | pion_sb_bswap32(pion_sb_le32(p + n - 4));
        y = (uint64_t)pion_sb_bswap32(pion_sb_le32(q)) << 32 | pion_sb_bswap32(pion_sb_le32(q + n - 4));
    } else if (n > 0) {
        /* 1: b0 b0 b0, 2: b0 b1 b1, 3: b0 b1 b2. */
        x = (uint64_t)p[0] << 16 | (uint64_t)p[n >> 1] << 8 | p[n - 1];
        y = (uint64_t)q[0] << 16 | (uint64_t)q[n >> 1] << 8 | q[n - 1];
    } else {
        return 0;
    }
    return (x > y) - (x < y);
}

/*
 * Continuation bytes (`0x80 .. 0xBF`) in `x`. The masked bits are one per
 * byte, so a multiply sums them: baseline x86-64 has no `popcnt`.
 */
static inline int64_t pion_sb_cont8(uint64_t x) {
    const uint64_t ones = 0x0101010101010101ull;
    return (int64_t)((((x >> 7) & ~(x >> 6) & ones) * ones) >> 56);
}

/*
 * Up to 16 bytes, on one or two words. The second load may overlap the first:
 * shifting it past the overlap leaves zero bytes, which are not counted.
 */
static inline int64_t pion_sb_chars_short(const uint8_t *p, int64_t n) {
    if (n >= 8) {
        int64_t c = n - pion_sb_cont8(pion_sb_le64(p));
        return n == 8 ? c : c - pion_sb_cont8(pion_sb_le64(p + n - 8) >> (8 * (16 - n)));
    }
    if (n >= 4) {
        uint64_t hi = (uint64_t)pion_sb_le32(p + n - 4) >> (8 * (8 - n));
        return n - pion_sb_cont8(pion_sb_le32(p) | hi << 32);
    }
    int64_t c = 0;
    for (int64_t i = 0; i < n; i++) c += (int8_t)p[i] > -65;
    return c;
}

/* As signed bytes, `0x80 .. 0xBF` are the ones up to -65. A lane holds 255 blocks. */
#if defined(PION_SB_AVX2_RUNTIME)
__attribute__((target("avx2")))
static int64_t pion_sb_chars_avx2(const uint8_t *p, int64_t n) {
    const __m256i zero = _mm256_setzero_si256(), last = _mm256_set1_epi8(-65);
    __m256i sum = zero;
    const uint8_t *e = p + n;
    while (e - p >= 32) {
        int64_t k = (e - p) >> 5;
        __m256i a = zero;
        if (k > 255) k = 255;
        do {
            a = _mm256_sub_epi8(a, _mm256_cmpgt_epi8(_mm256_loadu_si256((const __m256i *)p), last));
            p += 32;
        } while (--k);
        sum = _mm256_add_epi64(sum, _mm256_sad_epu8(a, zero));
    }
    __m128i s = _mm_add_epi64(_mm256_castsi256_si128(sum), _mm256_extracti128_si256(sum, 1));
    if (e - p >= 16) {
        __m128i a = _mm_cmpgt_epi8(_mm_loadu_si128((const __m128i *)p), _mm256_castsi256_si128(last));
        s = _mm_add_epi64(s, _mm_sad_epu8(_mm_sub_epi8(_mm_setzero_si128(), a), _mm_setzero_si128()));
        p += 16;
    }
    int64_t c = _mm_cvtsi128_si64(_mm_add_epi64(s, _mm_unpackhi_epi64(s, s)));
    return c + pion_sb_chars_short(p, e - p);
}
#endif

#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
static int64_t pion_sb_chars_v16(const uint8_t *p, int64_t n) {
    const uint8_t *e = p + n;
    int64_t c = 0;
    while (e - p >= 16) {
        int64_t k = (e - p) >> 4;
        if (k > 255) k = 255;
#if defined(PION_SB_SSE2)
        const __m128i last = _mm_set1_epi8(-65);
        __m128i a = _mm_setzero_si128();
        do {
            a = _mm_sub_epi8(a, _mm_cmpgt_epi8(_mm_loadu_si128((const __m128i *)p), last));
            p += 16;
        } while (--k);
        a = _mm_sad_epu8(a, _mm_setzero_si128());
        c += _mm_cvtsi128_si64(_mm_add_epi64(a, _mm_unpackhi_epi64(a, a)));
#else
        const int8x16_t last = vdupq_n_s8(-65);
        uint8x16_t a = vdupq_n_u8(0);
        do {
            a = vsubq_u8(a, vcgtq_s8(vreinterpretq_s8_u8(vld1q_u8(p)), last));
            p += 16;
        } while (--k);
        c += vaddlvq_u8(a);
#endif
    }
    return c + pion_sb_chars_short(p, e - p);
}
#endif

/* More than 16 bytes; out of line so that short ranges need no stack frame. */
PION_SB_NOINLINE static int64_t pion_sb_chars_long(const uint8_t *p, int64_t n) {
    int32_t lv = pion_sb_level();
#if defined(PION_SB_AVX2_RUNTIME)
    if (lv >= 2 && n >= 64) return pion_sb_chars_avx2(p, n);
#endif
#if defined(PION_SB_SSE2) || defined(PION_SB_NEON)
    if (lv >= 1) return pion_sb_chars_v16(p, n);
#endif
    (void)lv;
    int64_t c = 0;
    for (; n > 16; p += 8, n -= 8) c += 8 - pion_sb_cont8(pion_sb_le64(p));
    return c + pion_sb_chars_short(p, n);
}

/* ---- set bits of 64-bit words --------------------------------------------- */

#if defined(PION_SB_AVX2_RUNTIME)
__attribute__((target("popcnt"))) static int64_t pion_sb_ones_popcnt(const uint64_t *p, int64_t n) {
    int64_t c = 0;
    for (; n >= 4; p += 4, n -= 4) {
        c += __builtin_popcountll(p[0]) + __builtin_popcountll(p[1]) + __builtin_popcountll(p[2]) + __builtin_popcountll(p[3]);
    }
    for (; n > 0; p++, n--) c += __builtin_popcountll(*p);
    return c;
}
#endif

int64_t pion_simd_count_ones_u64(void *words, int32_t start, int32_t end) {
    const PionArray *a = (const PionArray *)words;
    if (__builtin_expect(!a, 0)) pion_panic_oob(start, 0);
    if (__builtin_expect(start < 0 || start > a->len, 0)) pion_panic_oob(start, a->len);
    if (__builtin_expect(end < start || end > a->len, 0)) pion_panic_oob(end, a->len);
    if (start == end) return 0;
    const uint64_t *p = (const uint64_t *)a->data + start;
    int64_t n = (int64_t)end - start, c = 0;
    int32_t lv = pion_sb_level();
#if defined(PION_SB_AVX2_RUNTIME)
    if (lv >= 2) return pion_sb_ones_popcnt(p, n);
#endif
    /* A byte of the sum gains at most 8 per block: 31 blocks fit. */
#if defined(PION_SB_SSE2)
    const __m128i m1 = _mm_set1_epi8(0x55), m2 = _mm_set1_epi8(0x33), m4 = _mm_set1_epi8(0x0F);
    while (lv >= 1 && n >= 2) {
        int64_t k = n >> 1;
        if (k > 31) k = 31;
        n -= k * 2;
        __m128i s = _mm_setzero_si128();
        do {
            __m128i v = _mm_loadu_si128((const __m128i *)p);
            v = _mm_sub_epi8(v, _mm_and_si128(_mm_srli_epi16(v, 1), m1));
            v = _mm_add_epi8(_mm_and_si128(v, m2), _mm_and_si128(_mm_srli_epi16(v, 2), m2));
            s = _mm_add_epi8(s, _mm_and_si128(_mm_add_epi8(v, _mm_srli_epi16(v, 4)), m4));
            p += 2;
        } while (--k);
        s = _mm_sad_epu8(s, _mm_setzero_si128());
        c += _mm_cvtsi128_si64(_mm_add_epi64(s, _mm_unpackhi_epi64(s, s)));
    }
#elif defined(PION_SB_NEON)
    while (lv >= 1 && n >= 2) {
        int64_t k = n >> 1;
        if (k > 31) k = 31;
        n -= k * 2;
        uint8x16_t s = vdupq_n_u8(0);
        do {
            s = vaddq_u8(s, vcntq_u8(vreinterpretq_u8_u64(vld1q_u64(p))));
            p += 2;
        } while (--k);
        c += vaddlvq_u8(s);
    }
#endif
    (void)lv;
    for (; n > 0; p++, n--) {
        uint64_t x = *p;
        x -= (x >> 1) & 0x5555555555555555ull;
        x = (x & 0x3333333333333333ull) + ((x >> 2) & 0x3333333333333333ull);
        x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0Full;
        c += (int64_t)((x * 0x0101010101010101ull) >> 56);
    }
    return c;
}

/* ---- entry points ------------------------------------------------------- */

static inline int32_t pion_sb_ret(int64_t r, int32_t start) {
    return r < 0 ? -1 : (int32_t)(start + r);
}

int32_t pion_simd_find_byte_bytes(void *b, int32_t start, int32_t end, int32_t byte) {
    const uint8_t *p = pion_sb_bytes(b, start, end);
    if (start == end) return -1;
    return pion_sb_ret(pion_sb_find1(p + start, (int64_t)end - start, (uint8_t)byte), start);
}

int32_t pion_simd_find_byte_str(void *s, int32_t start, int32_t end, int32_t byte) {
    const uint8_t *p = pion_sb_str(s, start, end);
    if (start == end) return -1;
    return pion_sb_ret(pion_sb_find1(p + start, (int64_t)end - start, (uint8_t)byte), start);
}

int32_t pion_simd_find_any2_bytes(void *b, int32_t start, int32_t end, int32_t b0, int32_t b1) {
    const uint8_t *p = pion_sb_bytes(b, start, end);
    if (start == end) return -1;
    return pion_sb_ret(pion_sb_find2(p + start, (int64_t)end - start, (uint8_t)b0, (uint8_t)b1), start);
}

int32_t pion_simd_find_any2_str(void *s, int32_t start, int32_t end, int32_t b0, int32_t b1) {
    const uint8_t *p = pion_sb_str(s, start, end);
    if (start == end) return -1;
    return pion_sb_ret(pion_sb_find2(p + start, (int64_t)end - start, (uint8_t)b0, (uint8_t)b1), start);
}

int32_t pion_simd_find_any3_bytes(void *b, int32_t start, int32_t end, int32_t b0, int32_t b1, int32_t b2) {
    const uint8_t *p = pion_sb_bytes(b, start, end);
    if (start == end) return -1;
    return pion_sb_ret(pion_sb_find3(p + start, (int64_t)end - start, (uint8_t)b0, (uint8_t)b1, (uint8_t)b2), start);
}

int32_t pion_simd_find_any3_str(void *s, int32_t start, int32_t end, int32_t b0, int32_t b1, int32_t b2) {
    const uint8_t *p = pion_sb_str(s, start, end);
    if (start == end) return -1;
    return pion_sb_ret(pion_sb_find3(p + start, (int64_t)end - start, (uint8_t)b0, (uint8_t)b1, (uint8_t)b2), start);
}

int32_t pion_simd_find_any4_bytes(void *b, int32_t start, int32_t end, int32_t b0, int32_t b1, int32_t b2, int32_t b3) {
    const uint8_t *p = pion_sb_bytes(b, start, end);
    if (start == end) return -1;
    return pion_sb_ret(
        pion_sb_find4(p + start, (int64_t)end - start, (uint8_t)b0, (uint8_t)b1, (uint8_t)b2, (uint8_t)b3), start);
}

int32_t pion_simd_find_any4_str(void *s, int32_t start, int32_t end, int32_t b0, int32_t b1, int32_t b2, int32_t b3) {
    const uint8_t *p = pion_sb_str(s, start, end);
    if (start == end) return -1;
    return pion_sb_ret(
        pion_sb_find4(p + start, (int64_t)end - start, (uint8_t)b0, (uint8_t)b1, (uint8_t)b2, (uint8_t)b3), start);
}

int32_t pion_simd_find_ascii_special2_bytes(void *b, int32_t start, int32_t end, int32_t b0, int32_t b1) {
    const uint8_t *p = pion_sb_bytes(b, start, end);
    if (start == end) return -1;
    return pion_sb_ret(pion_sb_find_as2(p + start, (int64_t)end - start, (uint8_t)b0, (uint8_t)b1), start);
}

int32_t pion_simd_find_ascii_special2_str(void *s, int32_t start, int32_t end, int32_t b0, int32_t b1) {
    const uint8_t *p = pion_sb_str(s, start, end);
    if (start == end) return -1;
    return pion_sb_ret(pion_sb_find_as2(p + start, (int64_t)end - start, (uint8_t)b0, (uint8_t)b1), start);
}

int32_t pion_simd_find_bytes(void *hay, int32_t start, int32_t end, void *needle) {
    const uint8_t *p = pion_sb_bytes(hay, start, end);
    if (__builtin_expect(!needle, 0)) pion_panic_oob(0, 0);
    const PionBytes *nb = (const PionBytes *)needle;
    int64_t m = nb->len;
    if (m == 0) return start;
    if (m > (int64_t)end - start) return -1;
    return pion_sb_ret(pion_sb_find_sub(p + start, (int64_t)end - start, nb->data, m), start);
}

int32_t pion_simd_find_str(void *hay, int32_t start, int32_t end, void *needle) {
    const uint8_t *p = pion_sb_str(hay, start, end);
    if (__builtin_expect(!needle, 0)) pion_panic_oob(0, 0);
    const PionString *ns = (const PionString *)needle;
    int64_t m = ns->len;
    if (m == 0) return start;
    if (m > (int64_t)end - start) return -1;
    return pion_sb_ret(pion_sb_find_sub(p + start, (int64_t)end - start, (const uint8_t *)ns->data, m), start);
}

/* Both checks of a range in one branch; `pion_sb_bytes` names the bad bound. */
static inline const uint8_t *pion_sb_operand(void *obj, int32_t start, int32_t end) {
    const PionBytes *b = (const PionBytes *)obj;
    if (__builtin_expect(!b || (uint64_t)(int64_t)start > (uint64_t)(int64_t)end || (uint64_t)(int64_t)end > (uint64_t)b->len, 0)) {
        (void)pion_sb_bytes(obj, start, end);
    }
    return b->data + start;
}

int32_t pion_simd_find_range_bytes(void *hay, int32_t start, int32_t end, void *needle, int32_t needle_start, int32_t needle_end) {
    const uint8_t *p = pion_sb_operand(hay, start, end);
    const uint8_t *nd = pion_sb_operand(needle, needle_start, needle_end);
    int64_t m = (int64_t)needle_end - needle_start;
    if (m == 0) return start;
    if (m > (int64_t)end - start) return -1;
    return pion_sb_ret(pion_sb_find_sub(p, (int64_t)end - start, nd, m), start);
}

int32_t pion_simd_mismatch_bytes(void *a, int32_t a_start, int32_t a_end, void *b, int32_t b_start, int32_t b_end) {
    const uint8_t *p = pion_sb_operand(a, a_start, a_end);
    const uint8_t *q = pion_sb_operand(b, b_start, b_end);
    int64_t an = (int64_t)a_end - a_start, bn = (int64_t)b_end - b_start;
    return (int32_t)pion_sb_mismatch(p, q, an < bn ? an : bn);
}

int32_t pion_simd_cmp_bytes(void *a, int32_t a_start, int32_t a_end, void *b, int32_t b_start, int32_t b_end) {
    const uint8_t *p = pion_sb_operand(a, a_start, a_end);
    const uint8_t *q = pion_sb_operand(b, b_start, b_end);
    int64_t an = (int64_t)a_end - a_start, bn = (int64_t)b_end - b_start;
    int32_t c = pion_sb_order(p, q, an < bn ? an : bn);
    return c ? (c > 0) - (c < 0) : (an > bn) - (an < bn);
}

int32_t pion_simd_count_chars_bytes(void *b, int32_t start, int32_t end) {
    const uint8_t *p = pion_sb_operand(b, start, end);
    int64_t n = (int64_t)end - start;
    return (int32_t)(n <= 16 ? pion_sb_chars_short(p, n) : pion_sb_chars_long(p, n));
}
