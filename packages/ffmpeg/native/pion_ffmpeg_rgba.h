// Decoded pictures of YUV as RGBA with 8 bits, a part of `pion_ffmpeg.c`.
//
// swscale has no SIMD for its last step when that is to be exact (colours between the pixels interpolated, sums
// rounded), so that step is here: 4:2:0, 4:2:2 and 4:4:4 of 8 to 16 bits, in planes or with U and V in one. To another
// size swscale brings a picture, as 4:4:4 of 16 bits, and the colours are again made here.
//
// A row goes through four loops, each over a whole row in memory that stays in the first cache:
//   fetch   numbers of any depth, as signed numbers around the middle: 256 for a step of 8 bits
//   blend   four rows of colour become the one between them, 160 for a step
//   widen   the same along the row, two pixels for each colour
//   colour  the matrix, and out as R, G, B, 255
// The colour of 4:2:0 lies in the middle of its four pixels, as for swscale, and what is between is a cubic curve with
// swscale's own numbers (-0.6), so that a picture looks the same whichever of the two made it.
//
// Why 160: the curve goes beyond the colours it runs through, by half at most, so that 170 would be too much for 16
// bits; with less than 139 the largest factor of a matrix would not fit; and 160 makes no error with 8 to 13 bits.
//
// Each loop adds whole products of 32 bits and rounds once, so all versions of a loop give the same bits. They are one
// text: this file includes itself once for each kind of processor. Grey has a colour of 0, which stays 0 all the way.

#ifndef RGBA_LOOPS
#ifndef PION_FFMPEG_RGBA_H
#define PION_FFMPEG_RGBA_H

#include <libavutil/intreadwrite.h>

#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

typedef struct {
    void (*fetch8)(const uint8_t *from, int16_t *to, int n);
    void (*fetch8_pairs)(const uint8_t *from, int16_t *u, int16_t *v, int n);
    void (*fetch16)(const uint8_t *from, int shift, int16_t *to, int n);
    void (*fetch16_pairs)(const uint8_t *from, int shift, int16_t *u, int16_t *v, int n);
    void (*blend)(int16_t *const rows[4], const int16_t factors[4], int16_t *to, int n);
    void (*widen)(const int16_t *from, int16_t *to, int n); // reads two before `from` and two behind `n`
    void (*colour)(const int16_t *y, const int16_t *u, const int16_t *v, const int16_t *m, uint8_t *to, int n);
} rgba_loops_t;

enum { M_Y, M_START, M_RV, M_GU, M_GV, M_BU, M_COUNT };

#define RGBA_SPARE 64 // numbers before and behind each row: what is read past its ends, and written by whole vectors

// A place where U and V, which lie in one plane, get a plane each, for an swscale that does not take them otherwise.
typedef struct {
    uint8_t *memory; // NULL: swscale takes the picture as it is
    int w, h, bytes; // of a plane of colour, and of a number
    int stride;
} apart_t;

typedef struct {
    const rgba_loops_t *loops;
    int w, h, cw, ch, wide, tall; // the picture, its planes of colour, and whether these are half as wide, half as tall
    int depth, shift, pairs;      // bits; how far a number of 16 bits goes up; 1: U and V in one plane, 2: V first
    int16_t m[M_COUNT];
    int held[4]; // which row of colour is in each of `u` and `v`; -1: none
    int16_t *y, *u[4], *v[4], *one_u, *one_v, *full_u, *full_v;
    int16_t *memory;
    struct SwsContext *sws; // to another size; NULL: as it is
    apart_t apart;          // before `sws`
    uint8_t *sized[4];
    int sized_stride[4];
} rgba_t;

// How a cubic curve weighs its four neighbours a quarter away from the second one, of 32768: all of it along a row, and
// 160 / 256 of it between rows.
static const int16_t RGBA_ALONG[4] = {-2765, 28570, 7885, -922}, RGBA_LOWER[4] = {-1728, 17856, 4928, -576},
                     RGBA_UPPER[4] = {-576, 4928, 17856, -1728}, RGBA_AS_IT_IS[4] = {20480, 0, 0, 0};

#if defined(__linux__) && defined(MADV_HUGEPAGE)
// Pion's runtime keeps blocks of up to 16 MiB for the next one of that size; a larger one is new for every picture.
#define RGBA_KEPT ((size_t)16 << 20)

// The whole pages of `page` bytes within the `len` bytes at `*at`: their length, and `*at` moves to the first.
static inline size_t whole_pages(uintptr_t *at, size_t len, size_t page) {
    size_t skip = (size_t)(0 - *at) & (page - 1);
    if (len < skip) {
        return 0;
    }
    *at += skip;
    return (len - skip) & ~(page - 1);
}

// Linux gives new memory in pages of 4 KiB, each when it is first written to: over 8000 times for a picture in 4K, which
// costs more than to decode it. Pages of 2 MiB are only a wish: where there are none, all is as without it.
static inline void ask_for_large_pages(uint8_t *to, size_t len) {
    if (len <= RGBA_KEPT) {
        return;
    }
    long page = sysconf(_SC_PAGESIZE);
    uintptr_t at = (uintptr_t)to;
    if (page > 0 && (len = whole_pages(&at, len, (size_t)page)) != 0) {
        (void)madvise((void *)at, len, MADV_HUGEPAGE);
    }
}
#else
static inline void ask_for_large_pages(uint8_t *to, size_t len) {
    (void)to;
    (void)len;
}
#endif

#define RGBA_LOOPS
#define RGBA_JOIN2(a, b) a##b
#define RGBA_JOIN(a, b) RGBA_JOIN2(a, b)
#define FN(name) RGBA_JOIN(name, SUFFIX)

#if defined(__SSE2__)
#define RGBA_SSE2
#if !defined(__MINGW32__) || defined(__clang__) // GCC for Windows puts such vectors on a stack that is not aligned for them
#define RGBA_AVX2
#endif
#elif defined(__ARM_NEON) && defined(__aarch64__) && !defined(__AARCH64EB__)
#define RGBA_NEON
#endif

#if defined(RGBA_PLAIN) || !(defined(RGBA_SSE2) || defined(RGBA_NEON))
// One number at a time, for any processor; what the others are tested against.
typedef struct {
    int first, second;
} rgba_pair_t;
#define SUFFIX _plain
#define TARGET
#define N 1
#define V int
#define LOAD(p) (*(p))
#define STORE(p, x) (*(p) = (int16_t)(x))
#define HALF(a) ((a) >> 1)
#define W int
#define PAIR(a, b) ((rgba_pair_t){a, b})
#define DOT(a, b, f) ((a) * (f).first + (b) * (f).second)
#define MORE(sum, a, b, f) ((sum) + DOT(a, b, f))
#define MORE_SECOND(sum, a, b, f) ((sum) + (b) * (f).second)
#define ALL(x) (x)
#define ADDS(a, b) av_clip_int16((a) + (b))
#define ROUND(x) (((x) + (1 << 14)) >> 15)
#define F rgba_pair_t
#define GET8(p) ((*(p) - 128) * 256)
#define GET8_PAIRS(p, u, v) ((u) = GET8(p), (v) = GET8((p) + 1))
#define SHIFT int
#define SHIFT_OF(n) (n)
#define GET16(p, s) (int)(((uint32_t)AV_RL16(p) << (s) & 0xffff) - 32768)
#define GET16_PAIRS(p, s, u, v) ((u) = GET16(p, s), (v) = GET16((p) + 2, s))
#define ZIP(p, a, b) ((p)[0] = (int16_t)(a), (p)[1] = (int16_t)(b))
#define PUT(p, r, g, b)                                                                                                        \
    ((p)[0] = av_clip_uint8((r) >> 21), (p)[1] = av_clip_uint8((g) >> 21), (p)[2] = av_clip_uint8((b) >> 21), (p)[3] = 255)
#include "pion_ffmpeg_rgba.h"
#endif

#if defined(RGBA_SSE2)
#include <immintrin.h>
#define SUFFIX _sse2
#define TARGET
#define N 8
#define V __m128i
#define LOAD(p) _mm_loadu_si128((const __m128i *)(const void *)(p))
#define STORE(p, x) _mm_storeu_si128((__m128i *)(void *)(p), x)
#define HALF(a) _mm_srai_epi16(a, 1)
#define W rgba_sse2_wide_t
#define PAIR(a, b) _mm_set1_epi32((int)((uint32_t)(uint16_t)(a) | (uint32_t)(b) << 16))
#define DOT(a, b, f) rgba_sse2_dot(a, b, f)
#define MORE(sum, a, b, f) rgba_sse2_plus(sum, DOT(a, b, f))
#define MORE_SECOND(sum, a, b, f) MORE(sum, a, b, f) // the first factor is 0, and the pairs are there already
#define ALL(x) _mm_set1_epi16(x)
#define ADDS(a, b) _mm_adds_epi16(a, b)
#define NARROW(x, n) _mm_packs_epi32(_mm_srai_epi32((x).low, n), _mm_srai_epi32((x).high, n))
#define ROUND(x) rgba_sse2_round(x)
#define F V
typedef struct {
    V low, high;
} W;
TARGET static inline W rgba_sse2_dot(V a, V b, V f) {
    return (W){_mm_madd_epi16(_mm_unpacklo_epi16(a, b), f), _mm_madd_epi16(_mm_unpackhi_epi16(a, b), f)};
}
TARGET static inline W rgba_sse2_plus(W a, W b) {
    return (W){_mm_add_epi32(a.low, b.low), _mm_add_epi32(a.high, b.high)};
}
TARGET static inline V rgba_sse2_round(W x) {
    V half = _mm_set1_epi32(1 << 14);
    x = rgba_sse2_plus(x, (W){half, half});
    return NARROW(x, 15);
}
#define SIGNED(x) _mm_xor_si128(x, _mm_set1_epi16(-32768))
#define GET8(p) SIGNED(_mm_unpacklo_epi8(_mm_setzero_si128(), _mm_loadl_epi64((const __m128i *)(const void *)(p))))
#define GET8_PAIRS(p, u, v)                                                                                                    \
    do {                                                                                                                       \
        V both = LOAD(p);                                                                                                      \
        (u) = SIGNED(_mm_slli_epi16(both, 8));                                                                                 \
        (v) = SIGNED(_mm_and_si128(both, _mm_set1_epi16(-256)));                                                               \
    } while (0)
#define SHIFT __m128i
#define SHIFT_OF(n) _mm_cvtsi32_si128(n)
#define GET16(p, s) SIGNED(_mm_sll_epi16(LOAD(p), s))
#define GET16_PAIRS(p, s, u, v)                                                                                                \
    do {                                                                                                                       \
        V a = GET16(p, s), b = GET16((p) + 16, s);                                                                             \
        (u) = _mm_packs_epi32(_mm_srai_epi32(_mm_slli_epi32(a, 16), 16), _mm_srai_epi32(_mm_slli_epi32(b, 16), 16));           \
        (v) = _mm_packs_epi32(_mm_srai_epi32(a, 16), _mm_srai_epi32(b, 16));                                                   \
    } while (0)
#define ZIP(p, a, b)                                                                                                           \
    do {                                                                                                                       \
        V even = a, odd = b;                                                                                                   \
        STORE(p, _mm_unpacklo_epi16(even, odd));                                                                               \
        STORE((p) + 8, _mm_unpackhi_epi16(even, odd));                                                                         \
    } while (0)
#define PUT(p, r, g, b)                                                                                                        \
    do {                                                                                                                       \
        V rg = _mm_packus_epi16(NARROW(r, 21), NARROW(g, 21));                                                   \
        V ba = _mm_packus_epi16(NARROW(b, 21), _mm_set1_epi16(255));                                                    \
        V rb = _mm_unpacklo_epi8(rg, ba), ga = _mm_unpackhi_epi8(rg, ba);                                                      \
        STORE(p, _mm_unpacklo_epi8(rb, ga));                                                                                   \
        STORE((p) + 16, _mm_unpackhi_epi8(rb, ga));                                                                            \
    } while (0)
#include "pion_ffmpeg_rgba.h"
#undef SIGNED
#undef NARROW
#endif

#if defined(RGBA_AVX2)
#define SUFFIX _avx2
#define TARGET __attribute__((target("avx2")))
#define N 16
#define V __m256i
#define LOAD(p) _mm256_loadu_si256((const __m256i *)(const void *)(p))
#define STORE(p, x) _mm256_storeu_si256((__m256i *)(void *)(p), x)
#define HALF(a) _mm256_srai_epi16(a, 1)
#define W rgba_avx2_wide_t
#define PAIR(a, b) _mm256_set1_epi32((int)((uint32_t)(uint16_t)(a) | (uint32_t)(b) << 16))
#define DOT(a, b, f) rgba_avx2_dot(a, b, f)
#define MORE(sum, a, b, f) rgba_avx2_plus(sum, DOT(a, b, f))
#define MORE_SECOND(sum, a, b, f) MORE(sum, a, b, f)
#define ALL(x) _mm256_set1_epi16(x)
#define ADDS(a, b) _mm256_adds_epi16(a, b)
#define NARROW(x, n) _mm256_packs_epi32(_mm256_srai_epi32((x).low, n), _mm256_srai_epi32((x).high, n))
#define ROUND(x) rgba_avx2_round(x)
#define F V
typedef struct {
    V low, high;
} W;
TARGET static inline W rgba_avx2_dot(V a, V b, V f) {
    return (W){_mm256_madd_epi16(_mm256_unpacklo_epi16(a, b), f), _mm256_madd_epi16(_mm256_unpackhi_epi16(a, b), f)};
}
TARGET static inline W rgba_avx2_plus(W a, W b) {
    return (W){_mm256_add_epi32(a.low, b.low), _mm256_add_epi32(a.high, b.high)};
}
TARGET static inline V rgba_avx2_round(W x) {
    V half = _mm256_set1_epi32(1 << 14);
    x = rgba_avx2_plus(x, (W){half, half});
    return NARROW(x, 15);
}
#define SIGNED(x) _mm256_xor_si256(x, _mm256_set1_epi16(-32768))
#define GET8(p) SIGNED(_mm256_slli_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(const void *)(p))), 8))
#define GET8_PAIRS(p, u, v)                                                                                                    \
    do {                                                                                                                       \
        V both = LOAD(p);                                                                                                      \
        (u) = SIGNED(_mm256_slli_epi16(both, 8));                                                                              \
        (v) = SIGNED(_mm256_and_si256(both, _mm256_set1_epi16(-256)));                                                         \
    } while (0)
#define SHIFT __m128i
#define SHIFT_OF(n) _mm_cvtsi32_si128(n)
#define GET16(p, s) SIGNED(_mm256_sll_epi16(LOAD(p), s))
#define GET16_PAIRS(p, s, u, v)                                                                                                \
    do {                                                                                                                       \
        V a = GET16(p, s), b = GET16((p) + 32, s);                                                                             \
        (u) = _mm256_permute4x64_epi64(_mm256_packs_epi32(_mm256_srai_epi32(_mm256_slli_epi32(a, 16), 16),                     \
                                                          _mm256_srai_epi32(_mm256_slli_epi32(b, 16), 16)),                    \
                                       0xd8);                                                                                  \
        (v) = _mm256_permute4x64_epi64(_mm256_packs_epi32(_mm256_srai_epi32(a, 16), _mm256_srai_epi32(b, 16)), 0xd8);          \
    } while (0)
#define PUT_LANES(p, lo, hi)                                                                                                   \
    do {                                                                                                                       \
        V low = lo, high = hi;                                                                                                 \
        STORE(p, _mm256_permute2x128_si256(low, high, 0x20));                                                                  \
        STORE((p) + 32 / sizeof(*(p)), _mm256_permute2x128_si256(low, high, 0x31));                                            \
    } while (0)
#define ZIP(p, a, b)                                                                                                           \
    do {                                                                                                                       \
        V even = a, odd = b;                                                                                                   \
        PUT_LANES(p, _mm256_unpacklo_epi16(even, odd), _mm256_unpackhi_epi16(even, odd));                                      \
    } while (0)
#define PUT(p, r, g, b)                                                                                                        \
    do {                                                                                                                       \
        V rg = _mm256_packus_epi16(NARROW(r, 21), NARROW(g, 21));                                          \
        V ba = _mm256_packus_epi16(NARROW(b, 21), _mm256_set1_epi16(255));                                           \
        V rb = _mm256_unpacklo_epi8(rg, ba), ga = _mm256_unpackhi_epi8(rg, ba);                                                \
        PUT_LANES(p, _mm256_unpacklo_epi8(rb, ga), _mm256_unpackhi_epi8(rb, ga));                                              \
    } while (0)
#include "pion_ffmpeg_rgba.h"
#undef SIGNED
#undef NARROW
#undef PUT_LANES
#endif

#if defined(RGBA_NEON)
#include <arm_neon.h>
#define SUFFIX _neon
#define TARGET
#define N 8
#define V int16x8_t
#define LOAD(p) vld1q_s16(p)
#define STORE(p, x) vst1q_s16(p, x)
#define HALF(a) vshrq_n_s16(a, 1)
#define W int32x4x2_t
#define PAIR(a, b) vset_lane_s16((int16_t)(b), vdup_n_s16((int16_t)(a)), 1)
#define DOT(a, b, f) rgba_neon_dot(a, b, f)
#define MORE(sum, a, b, f) rgba_neon_more(sum, a, b, f)
#define MORE_SECOND(sum, a, b, f) rgba_neon_second(sum, b, f)
#define ALL(x) vdupq_n_s16(x)
#define ADDS(a, b) vqaddq_s16(a, b)
#define ROUND(x) rgba_neon_round(x)
#define F int16x4_t
static inline W rgba_neon_dot(V a, V b, F f) {
    return (W){{vmlal_lane_s16(vmull_lane_s16(vget_low_s16(a), f, 0), vget_low_s16(b), f, 1),
                vmlal_high_lane_s16(vmull_high_lane_s16(a, f, 0), b, f, 1)}};
}
static inline W rgba_neon_second(W sum, V b, F f) {
    return (W){{vmlal_lane_s16(sum.val[0], vget_low_s16(b), f, 1), vmlal_high_lane_s16(sum.val[1], b, f, 1)}};
}
static inline W rgba_neon_more(W sum, V a, V b, F f) {
    sum = (W){{vmlal_lane_s16(sum.val[0], vget_low_s16(a), f, 0), vmlal_high_lane_s16(sum.val[1], a, f, 0)}};
    return rgba_neon_second(sum, b, f);
}
static inline V rgba_neon_round(W x) { return vqrshrn_high_n_s32(vqrshrn_n_s32(x.val[0], 15), x.val[1], 15); }
#define SIGNED(x) vreinterpretq_s16_u16(veorq_u16(x, vdupq_n_u16(0x8000)))
#define GET8(p) SIGNED(vshll_n_u8(vld1_u8(p), 8))
#define GET8_PAIRS(p, u, v)                                                                                                    \
    do {                                                                                                                       \
        uint16x8_t both = vreinterpretq_u16_u8(vld1q_u8(p));                                                                   \
        (u) = SIGNED(vshlq_n_u16(both, 8));                                                                                    \
        (v) = SIGNED(vandq_u16(both, vdupq_n_u16(0xff00)));                                                                    \
    } while (0)
#define SHIFT int16x8_t
#define SHIFT_OF(n) vdupq_n_s16((int16_t)(n))
#define GET16(p, s) SIGNED(vshlq_u16(vreinterpretq_u16_u8(vld1q_u8(p)), s))
#define GET16_PAIRS(p, s, u, v)                                                                                                \
    do {                                                                                                                       \
        V a = GET16(p, s), b = GET16((p) + 16, s);                                                                             \
        (u) = vuzp1q_s16(a, b);                                                                                                \
        (v) = vuzp2q_s16(a, b);                                                                                                \
    } while (0)
#define ZIP(p, a, b) vst2q_s16(p, ((int16x8x2_t){{a, b}}))
// The upper halves of the sums, then the rest of the 21 bits.
#define NARROW(x) vqshrun_n_s16(vuzp2q_s16(vreinterpretq_s16_s32((x).val[0]), vreinterpretq_s16_s32((x).val[1])), 5)
#define PUT(p, r, g, b) vst4_u8(p, ((uint8x8x4_t){{NARROW(r), NARROW(g), NARROW(b), vdup_n_u8(255)}}))
#include "pion_ffmpeg_rgba.h"
#undef SIGNED
#undef NARROW
#endif
#undef RGBA_LOOPS

// The best loops this processor has.
static const rgba_loops_t *rgba_loops(void) {
#if defined(RGBA_AVX2)
    if (__builtin_cpu_supports("avx2")) {
        return &rgba_loops_avx2;
    }
#endif
#if defined(RGBA_SSE2)
    return &rgba_loops_sse2;
#elif defined(RGBA_NEON)
    return &rgba_loops_neon;
#else
    return &rgba_loops_plain;
#endif
}

// Whether pictures of this format can be made RGBA here. The rest is swscale's.
static int rgba_can(enum AVPixelFormat format) {
#if defined(__EMSCRIPTEN__)
    return 0; // the page takes no RGBA from a reader, so its build does without
#endif
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
    const uint64_t odd = AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_ALPHA | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_HWACCEL |
                         AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_BE;
#if defined(AV_PIX_FMT_FLAG_XYZ)
    if (d != NULL && (d->flags & AV_PIX_FMT_FLAG_XYZ) != 0) { // from FFmpeg 9 on there are such planes too (`xyzp12`)
        return 0;
    }
#endif
    if (d == NULL || d->nb_components != 3 || (d->flags & odd) != 0 || (d->flags & AV_PIX_FMT_FLAG_PLANAR) == 0) {
        return 0;
    }
    const AVComponentDescriptor *y = &d->comp[0], *u = &d->comp[1], *v = &d->comp[2];
    int bytes = y->depth > 8 ? 2 : 1, pairs = u->plane == v->plane;
    int shape = d->log2_chroma_w << 1 | d->log2_chroma_h;
    return shape != 1 && d->log2_chroma_w <= 1 && d->log2_chroma_h <= 1 && y->depth >= 8 && y->depth <= 16 &&
           u->depth == y->depth && v->depth == y->depth && u->shift == y->shift && v->shift == y->shift &&
           y->step == bytes && u->step == bytes * (1 + pairs) && v->step == u->step && y->plane == 0 && y->offset == 0 &&
           u->plane == 1 && v->plane == 2 - pairs && u->offset + v->offset == pairs * bytes;
}

// The format with the same numbers in three planes, where swscale does not read them in pairs: NV16 in FFmpeg 5.1, NV20
// before 8.0. `format` itself where there is no need, or no such format.
static enum AVPixelFormat apart_format(enum AVPixelFormat format) {
    if (sws_isSupportedInput(format)) {
        return format;
    }
    switch (format) {
    case AV_PIX_FMT_NV16: return AV_PIX_FMT_YUV422P;
    case AV_PIX_FMT_NV20LE: return AV_PIX_FMT_YUV422P10LE;
    case AV_PIX_FMT_NV20BE: return AV_PIX_FMT_YUV422P10BE;
    default: return format;
    }
}

static void apart_free(apart_t *a) {
    free(a->memory);
    a->memory = NULL;
}

// swscale for pictures of any format that `apart_format` helps it with; `a` is empty. NULL: no memory, or no such format.
static struct SwsContext *apart_open(apart_t *a, enum AVPixelFormat format, int from_w, int from_h, int w, int h,
                                     enum AVPixelFormat out, int flags) {
    enum AVPixelFormat plain = apart_format(format);
    if (plain != format) {
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(plain);
        a->bytes = d->comp[0].depth > 8 ? 2 : 1;
        a->w = AV_CEIL_RSHIFT(from_w, d->log2_chroma_w);
        a->h = AV_CEIL_RSHIFT(from_h, d->log2_chroma_h);
        a->stride = FFALIGN(a->w * a->bytes, 64);
        a->memory = calloc((size_t)a->h * 2 + 1, (size_t)a->stride); // one row more: swscale's SIMD may read past the last
        if (a->memory == NULL) {
            return NULL;
        }
    }
    struct SwsContext *sws = sws_getContext(from_w, from_h, plain, w, h, out, flags, NULL, NULL, NULL);
    if (sws == NULL) {
        apart_free(a);
    }
    return sws;
}

// As `sws_scale`, for all `from_h` rows.
static int apart_scale(const apart_t *a, struct SwsContext *sws, const uint8_t *const *data, const int *stride, int from_h,
                       uint8_t *const *to, const int *to_stride) {
    if (a->memory == NULL) {
        return sws_scale(sws, data, stride, 0, from_h, to, to_stride);
    }
    uint8_t *u = a->memory, *v = u + (size_t)a->h * (size_t)a->stride;
    for (int y = 0; y < a->h; y++) {
        const uint8_t *from = data[1] + (ptrdiff_t)stride[1] * y;
        uint8_t *to_u = u + (ptrdiff_t)a->stride * y, *to_v = v + (ptrdiff_t)a->stride * y;
        if (a->bytes == 1) {
            for (int x = 0; x < a->w; x++) {
                to_u[x] = from[x * 2];
                to_v[x] = from[x * 2 + 1];
            }
        } else {
            for (int x = 0; x < a->w; x++) {
                memcpy(to_u + x * 2, from + x * 4, 2);
                memcpy(to_v + x * 2, from + x * 4 + 2, 2);
            }
        }
    }
    const uint8_t *const planes[4] = {data[0], u, v, NULL};
    const int strides[4] = {stride[0], a->stride, a->stride, 0};
    return sws_scale(sws, planes, strides, 0, from_h, to, to_stride);
}

static void rgba_free(rgba_t **p) {
    if (*p != NULL) {
        apart_free(&(*p)->apart);
        sws_freeContext((*p)->sws);
        av_freep(&(*p)->sized[0]);
        free((*p)->memory);
    }
    free(*p);
    *p = NULL;
}

// `table` has the matrix as `sws_getCoefficients` gives it. `depth`: of the numbers, if they are not of all the bits
// that `format` has (swscale moves 8 bits up into 10 and leaves the low ones empty). NULL: no memory.
static rgba_t *rgba_new(enum AVPixelFormat format, int w, int h, const int *table, int full, int depth) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
    rgba_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return NULL;
    }
    c->loops = rgba_loops();
    c->w = w;
    c->h = h;
    c->wide = d->log2_chroma_w;
    c->tall = d->log2_chroma_h;
    c->cw = AV_CEIL_RSHIFT(w, c->wide);
    c->ch = AV_CEIL_RSHIFT(h, c->tall);
    c->depth = d->comp[0].depth;
    c->shift = 16 - c->depth - d->comp[0].shift;
    c->pairs = d->comp[1].plane != d->comp[2].plane ? 0 : d->comp[1].offset == 0 ? 1 : 2;
    size_t row = ((size_t)w + 2 * RGBA_SPARE + 63) / 64 * 64;
    c->memory = calloc(row * 13, sizeof(int16_t)); // whole vectors read what no row wrote, though nothing comes of it
    if (c->memory == NULL) {
        rgba_free(&c);
        return NULL;
    }
    int16_t *at = c->memory + RGBA_SPARE;
    int16_t **rows[13] = {&c->y,    &c->full_u, &c->full_v, &c->one_u, &c->one_v, &c->u[0], &c->u[1],
                          &c->u[2], &c->u[3],   &c->v[0],   &c->v[1],  &c->v[2],  &c->v[3]};
    for (int i = 0; i < 13; i++, at += row) {
        *rows[i] = at;
    }
    // Numbers of full range end at 2^depth - 1, which is a little less than 256 steps of 8 bits.
    double top = (double)((1 << depth) - 1) / (1 << (depth - 8));
    double luma = full ? 255 / top : 255 / 219.0, colour = (full ? 224 / top : 1) / 65536.0;
    int black = full ? 0 : 16;
    // All sums are in steps of 2^-21: a number of the luma counts 1/128, one of the colour 1/160.
    c->m[M_Y] = (int16_t)FFMAX(lrint(luma * 16384), 16321); // so that 32767, where the light ends, is still white
    c->m[M_START] = (int16_t)lrint((128 - black + 0.5 / luma) * 128); // the middle, and half a step to round
    c->m[M_RV] = (int16_t)lrint(table[0] * colour * (1 << 21) / 160);
    c->m[M_BU] = (int16_t)lrint(table[1] * colour * (1 << 21) / 160);
    c->m[M_GU] = (int16_t)lrint(-table[2] * colour * (1 << 21) / 160);
    c->m[M_GV] = (int16_t)lrint(-table[3] * colour * (1 << 21) / 160);
    return c;
}

static void rgba_fetch(const rgba_t *c, const uint8_t *from, int16_t *to, int n) {
    if (c->depth == 8) {
        c->loops->fetch8(from, to, n);
    } else {
        c->loops->fetch16(from, c->shift, to, n);
    }
}

// Row `row` of the colour, or the last one there is, in Q8.
static int rgba_hold(rgba_t *c, const uint8_t *const *data, const int *stride, int row) {
    row = av_clip(row, 0, c->ch - 1);
    int at = row & 3;
    if (c->held[at] == row) {
        return at;
    }
    c->held[at] = row;
    int16_t *u = c->pairs == 2 ? c->v[at] : c->u[at], *v = c->pairs == 2 ? c->u[at] : c->v[at];
    const uint8_t *first = data[1] + (ptrdiff_t)stride[1] * row;
    if (c->pairs == 0) {
        rgba_fetch(c, first, u, c->cw);
        rgba_fetch(c, data[2] + (ptrdiff_t)stride[2] * row, v, c->cw);
    } else if (c->depth == 8) {
        c->loops->fetch8_pairs(first, u, v, c->cw);
    } else {
        c->loops->fetch16_pairs(first, c->shift, u, v, c->cw);
    }
    return at;
}

static const int16_t *rgba_widen(const rgba_t *c, int16_t *row, int16_t *to) {
    if (!c->wide) {
        return row;
    }
    row[-2] = row[-1] = row[0];
    row[c->cw] = row[c->cw + 1] = row[c->cw - 1];
    c->loops->widen(row, to, c->cw);
    return to;
}

// A picture that `rgba_can` do, `from_w` x `from_h`, to one of `w` x `h`. NULL: no memory.
static rgba_t *rgba_open(enum AVPixelFormat format, int from_w, int from_h, int w, int h, const int *table, int full) {
    int depth = av_pix_fmt_desc_get(format)->comp[0].depth;
    if (w == from_w && h == from_h) {
        return rgba_new(format, w, h, table, full, depth);
    }
    const enum AVPixelFormat sized = AV_PIX_FMT_YUV444P16LE;
    rgba_t *c = rgba_new(sized, w, h, table, full, depth);
    if (c == NULL) {
        return NULL;
    }
    c->sws = apart_open(&c->apart, format, from_w, from_h, w, h, sized, SWS_BICUBIC | SWS_ACCURATE_RND);
    if (c->sws == NULL || av_image_alloc(c->sized, c->sized_stride, w, h, sized, 64) < 0) {
        rgba_free(&c);
        return NULL;
    }
    sws_setColorspaceDetails(c->sws, table, full, table, full, 0, 1 << 16, 1 << 16); // the range stays
    return c;
}

// All rows of a picture of the size that comes out; `row` bytes lie between two of `to`.
static void rgba_run(rgba_t *c, const uint8_t *const *data, const int *stride, uint8_t *to, ptrdiff_t row) {
    memset(c->held, -1, sizeof(c->held));
    for (int y = 0; y < c->h; y++) {
        int first = c->tall ? ((y + 1) >> 1) - 2 : y;
        const int16_t *factors = !c->tall ? RGBA_AS_IT_IS : (y & 1) != 0 ? RGBA_LOWER : RGBA_UPPER;
        int16_t *rows_u[4], *rows_v[4];
        for (int i = 0; i < 4; i++) {
            int at = rgba_hold(c, data, stride, c->tall ? first + i : first);
            rows_u[i] = c->u[at];
            rows_v[i] = c->v[at];
        }
        c->loops->blend(rows_u, factors, c->one_u, c->cw);
        c->loops->blend(rows_v, factors, c->one_v, c->cw);
        const int16_t *u = rgba_widen(c, c->one_u, c->full_u), *v = rgba_widen(c, c->one_v, c->full_v);
        rgba_fetch(c, data[0] + (ptrdiff_t)stride[0] * y, c->y, c->w);
        c->loops->colour(c->y, u, v, c->m, to + row * y, c->w);
    }
}

// `from_h` rows to `to`, which has 4 bytes for each pixel and nothing between the rows. Negative: an error of FFmpeg's.
static int rgba_convert(rgba_t *c, const uint8_t *const *data, const int *stride, int from_h, uint8_t *to) {
    if (c->sws != NULL) {
        int rc = apart_scale(&c->apart, c->sws, data, stride, from_h, c->sized, c->sized_stride);
        if (rc != c->h) {
            return rc < 0 ? rc : AVERROR_EXTERNAL;
        }
        data = (const uint8_t *const *)c->sized;
        stride = c->sized_stride;
    }
    rgba_run(c, data, stride, to, (ptrdiff_t)c->w * 4);
    return 0;
}

#endif
#else

// The loops, for vectors `V` of `N` numbers. They write whole vectors into rows of `rgba_t`, which have room for it, but
// read and write a picture only as far as it goes: its last pixels take the way through `last`.

TARGET static void FN(fetch8)(const uint8_t *from, int16_t *to, int n) {
    int i = 0;
    for (; i + N <= n; i += N) {
        STORE(to + i, GET8(from + i));
    }
    if (i < n) {
        uint8_t last[N] = {0};
        memcpy(last, from + i, (size_t)(n - i));
        STORE(to + i, GET8(last));
    }
}

TARGET static void FN(fetch8_pairs)(const uint8_t *from, int16_t *u, int16_t *v, int n) {
    V a, b;
    int i = 0;
    for (; i + N <= n; i += N) {
        GET8_PAIRS(from + i * 2, a, b);
        STORE(u + i, a);
        STORE(v + i, b);
    }
    if (i < n) {
        uint8_t last[N * 2] = {0};
        memcpy(last, from + i * 2, (size_t)(n - i) * 2);
        GET8_PAIRS(last, a, b);
        STORE(u + i, a);
        STORE(v + i, b);
    }
}

TARGET static void FN(fetch16)(const uint8_t *from, int shift, int16_t *to, int n) {
    SHIFT s = SHIFT_OF(shift);
    int i = 0;
    for (; i + N <= n; i += N) {
        STORE(to + i, GET16(from + i * 2, s));
    }
    if (i < n) {
        uint8_t last[N * 2] = {0};
        memcpy(last, from + i * 2, (size_t)(n - i) * 2);
        STORE(to + i, GET16(last, s));
    }
}

TARGET static void FN(fetch16_pairs)(const uint8_t *from, int shift, int16_t *u, int16_t *v, int n) {
    SHIFT s = SHIFT_OF(shift);
    V x, y;
    int i = 0;
    for (; i + N <= n; i += N) {
        GET16_PAIRS(from + i * 4, s, x, y);
        STORE(u + i, x);
        STORE(v + i, y);
    }
    if (i < n) {
        uint8_t last[N * 4] = {0};
        memcpy(last, from + i * 4, (size_t)(n - i) * 4);
        GET16_PAIRS(last, s, x, y);
        STORE(u + i, x);
        STORE(v + i, y);
    }
}

TARGET static void FN(blend)(int16_t *const rows[4], const int16_t factors[4], int16_t *to, int n) {
    F one = PAIR(factors[0], factors[1]), two = PAIR(factors[2], factors[3]);
    for (int i = 0; i < n; i += N) {
        W sum = DOT(LOAD(rows[0] + i), LOAD(rows[1] + i), one);
        STORE(to + i, ROUND(MORE(sum, LOAD(rows[2] + i), LOAD(rows[3] + i), two)));
    }
}

// Between each two colours lie two pixels, which take the same four colours with the factors the other way round. The
// first pair lies before the first colour, and only its second pixel is of the picture.
TARGET static void FN(widen)(const int16_t *from, int16_t *to, int n) {
    const int16_t *k = RGBA_ALONG;
    F near_first = PAIR(k[1], k[2]), far_first = PAIR(k[0], k[3]), near_second = PAIR(k[2], k[1]), far_second = PAIR(k[3], k[0]);
    for (int i = -1; i < n; i += N) {
        V a = LOAD(from + i - 1), b = LOAD(from + i), c = LOAD(from + i + 1), d = LOAD(from + i + 2);
        V first = ROUND(MORE(DOT(b, c, near_first), a, d, far_first));
        V second = ROUND(MORE(DOT(b, c, near_second), a, d, far_second));
        ZIP(to + i * 2 + 1, first, second);
    }
}

TARGET static void FN(colour)(const int16_t *y, const int16_t *u, const int16_t *v, const int16_t *m, uint8_t *to, int n) {
    F of_red = PAIR(m[M_Y], m[M_RV]), of_blue = PAIR(m[M_Y], m[M_BU]), of_green = PAIR(m[M_Y], m[M_GU]), rest = PAIR(0, m[M_GV]);
    V start = ALL(m[M_START]);
    for (int i = 0; i < n; i += N) {
        V light = ADDS(HALF(LOAD(y + i)), start), a = LOAD(u + i), b = LOAD(v + i);
        W red = DOT(light, b, of_red), blue = DOT(light, a, of_blue);
        W green = MORE_SECOND(DOT(light, a, of_green), light, b, rest);
        if (i + N <= n) {
            PUT(to + i * 4, red, green, blue);
        } else {
            uint8_t last[N * 4];
            PUT(last, red, green, blue);
            memcpy(to + i * 4, last, (size_t)(n - i) * 4);
        }
    }
}

static const rgba_loops_t FN(rgba_loops) = {FN(fetch8), FN(fetch8_pairs), FN(fetch16), FN(fetch16_pairs),
                                            FN(blend),        FN(widen),   FN(colour)};

#undef SUFFIX
#undef TARGET
#undef N
#undef V
#undef LOAD
#undef STORE
#undef HALF
#undef W
#undef PAIR
#undef DOT
#undef MORE
#undef MORE_SECOND
#undef ALL
#undef ADDS
#undef ROUND
#undef F
#undef GET8
#undef GET8_PAIRS
#undef SHIFT
#undef SHIFT_OF
#undef GET16
#undef GET16_PAIRS
#undef ZIP
#undef PUT
#endif
