// Decoded pictures of YUV as RGBA with 8 bits, a part of `pion_ffmpeg.c`.
//
// swscale has no SIMD for its last step when that is to be exact (colours between the pixels interpolated, sums
// rounded), so that step is here: 4:2:0, 4:2:2 and 4:4:4 of 8 to 16 bits, in planes or with U and V in one, and grey of 8
// bits, which swscale takes for full range at its own size, whatever it is told. To another size swscale brings a picture,
// as 4:4:4 or grey of 16 bits, and the colours are again made here.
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
//
// A picture that is shown turned goes out in strips of a few rows, each turned while it is in the cache, so that no whole
// picture lies in memory twice (`rgba_run`).
//
// A large picture is made by several threads, which take it in pieces of a few rows (`rgba_piece`): how many, and why not
// more, says `rgba_threads`, and how they come together `pion_ffmpeg_crew.h`.

#ifndef RGBA_LOOPS
#ifndef PION_FFMPEG_RGBA_H
#define PION_FFMPEG_RGBA_H

#include <libavutil/cpu.h>
#include <libavutil/intreadwrite.h>

#include "pion_ffmpeg_crew.h"

#if defined(__linux__)
#include <sys/mman.h>
#include <unistd.h>
#endif

// HDR to SDR. Light is counted from 0 to 1 = SDR's white, and looked up by the signal in steps of 1/4096.
#define TONE_STEPS 4096
#define CODE_STEPS 32752 // a little less than 16 bits hold with a sign, so that what is above can be told
#define DEEP_STEPS 16384

typedef struct tone { // never changed once it is filled: pictures that wait for their colours share it
    int users;
    enum AVColorTransferCharacteristic transfer; // PQ or HLG
    enum AVColorPrimaries primaries;
    double peak; // of the source, cd/m2
    float light[TONE_STEPS + 1]; // by the signal of a colour
    float gain[TONE_STEPS + 1];  // what the tone curve makes of it: PQ by the signal, HLG by `step_of` the light
    float shown[TONE_STEPS + 1]; // HLG: what a display makes of a scene, by `step_of` its luminance
    float below_peak;            // SDR's white, for a peak of 1
    float to_709[9];
    uint8_t code[CODE_STEPS + 1]; // sRGB, by the light
    float deep[DEEP_STEPS + 1];   // the same with 16 bits, for what lies between two steps
} tone_t;

// A step for light from 0 to 1, without a root or a logarithm: 256 for every halving, from the bits of the number.
#define LAST_HALVING ((127 - TONE_STEPS / 256) << 8)

// Pixels on their way from HDR to SDR, so few that they stay in the first cache.
#define RGBA_BLOCK 256
#define RGBA_WHOLE 16 // they go through all loops in so many at once, a multiple of every vector's
typedef struct {
    int16_t step[4][RGBA_BLOCK]; // R, G, B: of the signal, then of the light in the end; and what the gain goes by
    float light[4][RGBA_BLOCK];  // R, G, B, and what all three are multiplied by
} rgba_block_t;

typedef struct {
    void (*fetch8)(const uint8_t *from, int16_t *to, int n);
    void (*fetch8_pairs)(const uint8_t *from, int16_t *u, int16_t *v, int n);
    void (*fetch16)(const uint8_t *from, int shift, int16_t *to, int n);
    void (*fetch16_pairs)(const uint8_t *from, int shift, int16_t *u, int16_t *v, int n);
    void (*blend)(int16_t *const rows[4], const int16_t factors[4], int16_t *to, int n);
    void (*widen)(const int16_t *from, int16_t *to, int n); // reads two before `from` and two behind `n`
    void (*colour)(const int16_t *y, const int16_t *u, const int16_t *v, const int16_t *m, uint8_t *to, int n);
    // HDR to SDR, at most RGBA_BLOCK pixels (`rgba_to_sdr`)
    void (*signal)(const int16_t *y, const int16_t *u, const int16_t *v, const int16_t *m, rgba_block_t *b, int n);
    void (*scene)(rgba_block_t *b, int n);
    void (*shown)(const tone_t *t, rgba_block_t *b, int n);
    void (*tone)(const tone_t *t, rgba_block_t *b, int n);
} rgba_loops_t;

enum { M_Y, M_START, M_RV, M_GU, M_GV, M_BU, M_COUNT };

#define RGBA_SPARE 64 // numbers before and behind each row: what is read past its ends, and written by whole vectors

// How a picture as it is stored becomes one as it is shown: rows become columns first, then it is mirrored.
typedef struct turn {
    int swap, flip_x, flip_y;
} turn_t;

#define RGBA_STRIP 16 // so many rows are made and then turned at once: they are one line of the cache in each row that comes out
#define RGBA_PIECE 32 // so many rows a thread takes at a time, whole strips
#define RGBA_LARGE (1 << 22) // pixels that are worth more than one thread: less than 5 ms of work are not
#define RGBA_HDR 4           // so many times as long takes one that becomes SDR

// A place where U and V, which lie in one plane, get a plane each, for an swscale that does not take them otherwise.
typedef struct {
    uint8_t *memory; // NULL: swscale takes the picture as it is
    int w, h, bytes; // of a plane of colour, and of a number
    int stride;
} apart_t;

typedef struct {
    const rgba_loops_t *loops;
    int w, h, cw, ch, wide, tall; // the picture, its planes of colour, and whether these are half as wide, half as tall
    int grey;                     // no planes of colour
    int depth, shift, pairs;      // bits; how far a number of 16 bits goes up; 1: U and V in one plane, 2: V first
    int16_t m[M_COUNT];
    int hdr;      // the numbers in `m` are for `tone`
    tone_t *tone; // HDR to SDR, by `rgba_tone`; NULL: as it is
    int threads;  // at one picture, this one among them
    crew_t *crew; // the others
    int16_t *memory;        // for each thread the rows of a `draft_t`
    uint8_t *strips;        // and the rows that it turns next, once there was such a picture
    struct SwsContext *sws; // to another size; NULL: as it is
    apart_t apart;          // before `sws`
    uint8_t *sized[4];
    int sized_stride[4];
} rgba_t;

// The rows of numbers that one thread makes rows of pixels with, new for each piece of a picture.
typedef struct {
    int held[4]; // which row of colour is in each of `u` and `v`; -1: none
    int16_t *y, *full_u, *full_v, *one_u, *one_v, *u[4], *v[4];
} draft_t;
#define RGBA_DRAFT 13 // so many rows

// How a cubic curve weighs its four neighbours a quarter away from the second one, of 32768: all of it along a row, and
// 160 / 256 of it between rows.
static const int16_t RGBA_ALONG[4] = {-2765, 28570, 7885, -922}, RGBA_LOWER[4] = {-1728, 17856, 4928, -576},
                     RGBA_UPPER[4] = {-576, 4928, 17856, -1728}, RGBA_AS_IT_IS[4] = {20480, 0, 0, 0};

// Above 16 MiB a picture may still get fresh pages. Pion can now reuse a pair of 4K buffers too.
#define RGBA_KEPT ((size_t)16 << 20)

#if defined(__linux__) && defined(MADV_HUGEPAGE)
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

// A few instructions that belong in their loop, in a build that puts nothing else there too.
#if defined(__GNUC__)
#define RGBA_INLINE static inline __attribute__((always_inline))
#else
#define RGBA_INLINE static inline
#endif

// The tests are built without optimization, which spares the compiler more than it costs them, but for these loops. It is
// asked here, once: the pragma defines `__OPTIMIZE__`, and to take it back does not. GCC 13 and 14 then refuse to put what
// `immintrin.h` has into the loops; Clang calls itself GCC 4.
#if defined(PION_FFMPEG_TESTING) && defined(__GNUC__) && __GNUC__ >= 15 && !defined(__OPTIMIZE__)
#define RGBA_FAST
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
#define STEPS(x) ((x) >> 17)
#define MIN16(a, b) FFMIN(a, b)
#define MAX16(a, b) FFMAX(a, b)
#define MORE16(a, b) ((a) > (b))
#define OR16(a, b) ((a) | (b))
#define ANY16(a) (a)
#define PICK16(mask, a, b) ((mask) ? (a) : (b))
#define X float
#define XN 1
#define LOADX(p) (*(p))
#define STOREX(p, x) (*(p) = (x))
#define ALLX(x) (x)
#define MINX(a, b) ((a) < (b) ? (a) : (b))
#define MAXX(a, b) ((a) > (b) ? (a) : (b))
#define ROUNDX(a, b) av_clip_int16((int)lrintf(a))
#define MASK int
#define BITS16(p, x) (*(p) = (int16_t)av_clip_int16((int)(av_float2int(x) >> 15)))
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
TARGET RGBA_INLINE W rgba_sse2_dot(V a, V b, V f) {
    return (W){_mm_madd_epi16(_mm_unpacklo_epi16(a, b), f), _mm_madd_epi16(_mm_unpackhi_epi16(a, b), f)};
}
TARGET RGBA_INLINE W rgba_sse2_plus(W a, W b) {
    return (W){_mm_add_epi32(a.low, b.low), _mm_add_epi32(a.high, b.high)};
}
TARGET RGBA_INLINE V rgba_sse2_round(W x) {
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
#define STEPS(x) NARROW(x, 17)
#define MIN16(a, b) _mm_min_epi16(a, b)
#define MAX16(a, b) _mm_max_epi16(a, b)
#define MORE16(a, b) _mm_cmpgt_epi16(a, b)
#define OR16(a, b) _mm_or_si128(a, b)
#define ANY16(a) (_mm_movemask_epi8(a) != 0)
#define PICK16(mask, a, b) _mm_or_si128(_mm_and_si128(mask, a), _mm_andnot_si128(mask, b))
#define MASK V
#define X __m128
#define XN 4
#define LOADX(p) _mm_loadu_ps(p)
#define STOREX(p, x) _mm_storeu_ps(p, x)
#define ALLX(x) _mm_set1_ps(x)
#define MINX(a, b) _mm_min_ps(a, b)
#define MAXX(a, b) _mm_max_ps(a, b)
#define ROUNDX(a, b) _mm_packs_epi32(_mm_cvtps_epi32(a), _mm_cvtps_epi32(b))
#define BITS16(p, x)                                                                                                           \
    do {                                                                                                                       \
        V bits = _mm_srli_epi32(_mm_castps_si128(x), 15);                                                                      \
        _mm_storel_epi64((__m128i *)(void *)(p), _mm_packs_epi32(bits, bits));                                                 \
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
TARGET RGBA_INLINE W rgba_avx2_dot(V a, V b, V f) {
    return (W){_mm256_madd_epi16(_mm256_unpacklo_epi16(a, b), f), _mm256_madd_epi16(_mm256_unpackhi_epi16(a, b), f)};
}
TARGET RGBA_INLINE W rgba_avx2_plus(W a, W b) {
    return (W){_mm256_add_epi32(a.low, b.low), _mm256_add_epi32(a.high, b.high)};
}
TARGET RGBA_INLINE V rgba_avx2_round(W x) {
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
#define STEPS(x) NARROW(x, 17)
#define MIN16(a, b) _mm256_min_epi16(a, b)
#define MAX16(a, b) _mm256_max_epi16(a, b)
#define MORE16(a, b) _mm256_cmpgt_epi16(a, b)
#define OR16(a, b) _mm256_or_si256(a, b)
#define ANY16(a) (_mm256_movemask_epi8(a) != 0)
#define PICK16(mask, a, b) _mm256_blendv_epi8(b, a, mask)
#define MASK V
#define X __m256
#define XN 8
#define LOADX(p) _mm256_loadu_ps(p)
#define STOREX(p, x) _mm256_storeu_ps(p, x)
#define ALLX(x) _mm256_set1_ps(x)
#define MINX(a, b) _mm256_min_ps(a, b)
#define MAXX(a, b) _mm256_max_ps(a, b)
#define ROUNDX(a, b) IN_LINE(_mm256_packs_epi32(_mm256_cvtps_epi32(a), _mm256_cvtps_epi32(b)))
#define IN_LINE(x) _mm256_permute4x64_epi64(x, 0xd8) // what was packed from two rows of memory
#define BITS16(p, x)                                                                                                           \
    do {                                                                                                                       \
        V bits = _mm256_srli_epi32(_mm256_castps_si256(x), 15);                                                                \
        _mm_storeu_si128((__m128i *)(void *)(p), _mm256_castsi256_si128(IN_LINE(_mm256_packs_epi32(bits, bits))));             \
    } while (0)
#include "pion_ffmpeg_rgba.h"
#undef SIGNED
#undef NARROW
#undef IN_LINE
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
RGBA_INLINE W rgba_neon_dot(V a, V b, F f) {
    return (W){{vmlal_lane_s16(vmull_lane_s16(vget_low_s16(a), f, 0), vget_low_s16(b), f, 1),
                vmlal_high_lane_s16(vmull_high_lane_s16(a, f, 0), b, f, 1)}};
}
RGBA_INLINE W rgba_neon_second(W sum, V b, F f) {
    return (W){{vmlal_lane_s16(sum.val[0], vget_low_s16(b), f, 1), vmlal_high_lane_s16(sum.val[1], b, f, 1)}};
}
RGBA_INLINE W rgba_neon_more(W sum, V a, V b, F f) {
    sum = (W){{vmlal_lane_s16(sum.val[0], vget_low_s16(a), f, 0), vmlal_high_lane_s16(sum.val[1], a, f, 0)}};
    return rgba_neon_second(sum, b, f);
}
RGBA_INLINE V rgba_neon_round(W x) { return vqrshrn_high_n_s32(vqrshrn_n_s32(x.val[0], 15), x.val[1], 15); }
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
#define STEPS(x) vshrq_n_s16(vuzp2q_s16(vreinterpretq_s16_s32((x).val[0]), vreinterpretq_s16_s32((x).val[1])), 1)
#define MIN16(a, b) vminq_s16(a, b)
#define MAX16(a, b) vmaxq_s16(a, b)
#define MORE16(a, b) vcgtq_s16(a, b)
#define OR16(a, b) vorrq_u16(a, b)
#define ANY16(a) (vmaxvq_u16(a) != 0)
#define PICK16(mask, a, b) vbslq_s16(mask, a, b)
#define MASK uint16x8_t
#define X float32x4_t
#define XN 4
#define LOADX(p) vld1q_f32(p)
#define STOREX(p, x) vst1q_f32(p, x)
#define ALLX(x) vdupq_n_f32(x)
#define MINX(a, b) vminq_f32(a, b)
#define MAXX(a, b) vmaxq_f32(a, b)
#define ROUNDX(a, b) vqmovn_high_s32(vqmovn_s32(vcvtnq_s32_f32(a)), vcvtnq_s32_f32(b))
#define BITS16(p, x) vst1_s16(p, vqmovn_s32(vreinterpretq_s32_u32(vshrq_n_u32(vreinterpretq_u32_f32(x), 15))))
#include "pion_ffmpeg_rgba.h"
#undef SIGNED
#undef NARROW
#endif
#undef RGBA_LOOPS

// The light of SDR's white among that of HDR, cd/m2 (ITU-R BT.2408), and the peak of HDR that names none.
#define SDR_WHITE 203.0
#define HDR_PEAK 1000.0

// PQ (SMPTE ST 2084): cd/m2 to signal and back.
static double pq_signal(double light) {
    double y = pow(light / 10000, 2610.0 / 16384);
    return pow((3424.0 / 4096 + 2413.0 / 128 * y) / (1 + 2392.0 / 128 * y), 2523.0 / 32);
}

static double pq_light(double signal) {
    double e = pow(signal, 32 / 2523.0);
    return 10000 * pow(FFMAX(e - 3424.0 / 4096, 0) / (2413.0 / 128 - 2392.0 / 128 * e), 16384 / 2610.0);
}

// HLG (ARIB STD-B67): signal to the light of the scene, 0 to 1.
static double hlg_light(double signal) {
    return signal <= 0.5 ? signal * signal / 3 : (exp((signal - 0.55991073) / 0.17883277) + 0.28466892) / 12;
}

// The tone curve of ITU-R BT.2390 for a display that ends at `SDR_WHITE`: what is dark stays, highlights are
// squeezed in below white.
static double tone_curve(double light, double peak) {
    if (peak <= SDR_WHITE) {
        return FFMIN(light, SDR_WHITE);
    }
    double top = pq_signal(peak), white = pq_signal(SDR_WHITE) / top, knee = 1.5 * white - 0.5;
    double e = FFMIN(pq_signal(light) / top, 1);
    if (e <= knee) {
        return light;
    }
    double t = (e - knee) / (1 - knee), t2 = t * t, t3 = t2 * t;
    e = (2 * t3 - 3 * t2 + 1) * knee + (t3 - 2 * t2 + t) * (1 - knee) + (3 * t2 - 2 * t3) * white;
    return pq_light(e * top);
}

static double middle_of(int step) {
    uint32_t bits = (uint32_t)(step + LAST_HALVING) << 15 | 1u << 14;
    float light;
    memcpy(&light, &bits, sizeof(light));
    return FFMIN(light, 1);
}

static double srgb_signal(double light) { return light <= 0.0031308 ? 12.92 * light : 1.055 * pow(light, 1 / 2.4) - 0.055; }

static void fill_tone(tone_t *t) {
    static const float from_2020[9] = {1.660491f,  -0.587641f, -0.072850f, -0.124550f, 1.132900f,
                                       -0.008349f, -0.018151f, -0.100579f, 1.118730f};
    static const float from_p3[9] = {1.224940f, -0.224940f, 0, -0.042057f, 1.042057f, 0, -0.019638f, -0.078636f, 1.098274f};
    static const float same[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    memcpy(t->to_709, t->primaries == AVCOL_PRI_BT709 ? same : t->primaries == AVCOL_PRI_SMPTE432 ? from_p3 : from_2020,
           sizeof(same));
    t->below_peak = (float)(SDR_WHITE / t->peak);
    int pq = t->transfer == AVCOL_TRC_SMPTE2084;
    for (int i = 0; i <= TONE_STEPS; i++) {
        double x = (double)i / TONE_STEPS;
        double light = pq ? pq_light(x) : middle_of(i) * t->peak; // the one that `gain` is looked up by
        t->light[i] = (float)(pq ? light / SDR_WHITE : hlg_light(x));
        t->gain[i] = (float)(light > 0 ? tone_curve(light, t->peak) / light : 1);
        t->shown[i] = (float)(pow(middle_of(i), 0.2) * t->peak / SDR_WHITE); // BT.2100, for a display of 1000 cd/m2
    }
    for (int i = 0; i <= CODE_STEPS; i++) {
        t->code[i] = (uint8_t)lround(255 * srgb_signal((double)i / CODE_STEPS));
    }
    for (int i = 0; i <= DEEP_STEPS; i++) {
        t->deep[i] = (float)(65535 * srgb_signal((double)i / DEEP_STEPS));
    }
}

static void tone_drop(tone_t **at) {
    if (*at != NULL && __atomic_sub_fetch(&(*at)->users, 1, __ATOMIC_ACQ_REL) == 0) {
        free(*at);
    }
    *at = NULL;
}

// Makes `*at` the one for such pictures, a new one if it is another. 0: no memory.
static int tone_ready(tone_t **at, enum AVColorTransferCharacteristic transfer, enum AVColorPrimaries primaries, double peak) {
    tone_t *t = *at;
    if (t != NULL && t->transfer == transfer && t->primaries == primaries && t->peak == peak) {
        return 1;
    }
    tone_drop(at);
    *at = t = calloc(1, sizeof(*t));
    if (t == NULL) {
        return 0;
    }
    t->users = 1;
    t->transfer = transfer;
    t->primaries = primaries;
    t->peak = peak;
    fill_tone(t);
    return 1;
}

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

// The colours of digital cinema, which look like YUV to whoever only counts: swscale makes RGB of them by itself.
static int is_xyz(enum AVPixelFormat format) {
#if defined(AV_PIX_FMT_FLAG_XYZ)
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
    if (d != NULL && (d->flags & AV_PIX_FMT_FLAG_XYZ) != 0) { // from FFmpeg 9 on there are planes of them too (`xyzp12`)
        return 1;
    }
#endif
    return format == AV_PIX_FMT_XYZ12LE || format == AV_PIX_FMT_XYZ12BE; // FFmpeg 5.1 has no flag for them
}

// Brightness alone, or with an alpha. FFmpeg takes it for full range unless it is told otherwise, and makes it so.
static int is_grey(enum AVPixelFormat format) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
    const uint64_t odd = AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_BITSTREAM |
                         AV_PIX_FMT_FLAG_FLOAT;
    return d != NULL && (d->nb_components == 1 || d->nb_components == 2) && (d->flags & odd) == 0;
}

// Whether pictures of this format can be made RGBA here. The rest is swscale's.
static int rgba_can(enum AVPixelFormat format) {
#if defined(__EMSCRIPTEN__)
    return 0; // the page takes no RGBA from a reader, so its build does without
#endif
    if (format == AV_PIX_FMT_GRAY8) {
        return 1;
    }
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
    const uint64_t odd = AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_ALPHA | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_HWACCEL |
                         AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_BE;
    if (d == NULL || is_xyz(format) || d->nb_components != 3 || (d->flags & odd) != 0 || (d->flags & AV_PIX_FMT_FLAG_PLANAR) == 0) {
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
        free((*p)->strips);
        free((*p)->memory);
        crew_leave(&(*p)->crew);
        tone_drop(&(*p)->tone);
    }
    free(*p);
    *p = NULL;
}

// From one row of a `draft_t` to the next, for pictures that are `w` wide.
static size_t rgba_apart(int w) { return ((size_t)w + 2 * RGBA_SPARE + 63) / 64 * 64; }

static draft_t rgba_draft(const rgba_t *c, int who) {
    const size_t row = rgba_apart(c->w);
    int16_t *first = c->memory + row * RGBA_DRAFT * (size_t)who + RGBA_SPARE;
    draft_t d = {{-1, -1, -1, -1}, first, first + row, first + row * 2, first + row * 3, first + row * 4, {0}, {0}};
    for (size_t i = 0; i < 4; i++) {
        d.u[i] = first + row * (5 + i);
        d.v[i] = first + row * (9 + i);
    }
    return d;
}

// `table` has the matrix as `sws_getCoefficients` gives it. `depth`: of the numbers, if they are not of all the bits
// that `format` has (swscale moves 8 bits up into 10 and leaves the low ones empty). With `hdr` the caller gives it a tone.
// NULL: no memory.
static rgba_t *rgba_new(enum AVPixelFormat format, int w, int h, const int *table, int full, int depth, int hdr, int threads) {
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
    c->grey = d->nb_components == 1;
    c->depth = d->comp[0].depth;
    c->shift = 16 - c->depth - d->comp[0].shift;
    c->hdr = hdr;
    c->pairs = d->comp[1].plane != d->comp[2].plane ? 0 : d->comp[1].offset == 0 ? 1 : 2;
    c->threads = threads;
    // Whole vectors read what no row wrote, though nothing comes of it.
    c->memory = calloc(rgba_apart(w) * RGBA_DRAFT * (size_t)threads, sizeof(int16_t));
    if (c->memory == NULL) {
        rgba_free(&c);
        return NULL;
    }
    c->crew = crew_join(threads);
    // Numbers of full range end at 2^depth - 1, which is a little less than 256 steps of 8 bits.
    double top = (double)((1 << depth) - 1) / (1 << (depth - 8));
    double luma = full ? 255 / top : 255 / 219.0, colour = (full ? 224 / top : 1) / 65536.0;
    int black = full ? 0 : 16;
    // All sums are in steps of 2^-21: a number of the luma counts 1/128, one of the colour 1/160. For HDR white is not
    // 255 but 256, which is 4096 of the steps of 2^17 that light is looked up by.
    double more = hdr ? 256 / 255.0 : 1, half = hdr ? 0.5 / 16 : 0.5;
    luma *= more;
    colour *= more * (1 << 21) / 160;
    c->m[M_Y] = (int16_t)FFMAX(lrint(luma * 16384), hdr ? 16385 : 16321); // so that 32767, where the light ends, is still white
    c->m[M_START] = (int16_t)lrint((128 - black + half / luma) * 128); // the middle, and half a step to round
    c->m[M_RV] = (int16_t)lrint(table[0] * colour);
    c->m[M_BU] = (int16_t)lrint(table[1] * colour);
    c->m[M_GU] = (int16_t)lrint(-table[2] * colour);
    c->m[M_GV] = (int16_t)lrint(-table[3] * colour);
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
static int rgba_hold(const rgba_t *c, draft_t *d, const uint8_t *const *data, const int *stride, int row) {
    row = av_clip(row, 0, c->ch - 1);
    int at = row & 3;
    if (d->held[at] == row) {
        return at;
    }
    d->held[at] = row;
    int16_t *u = c->pairs == 2 ? d->v[at] : d->u[at], *v = c->pairs == 2 ? d->u[at] : d->v[at];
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

// A picture that `rgba_can` do, `from_w` x `from_h`, to one of `w` x `h`, by so many threads (`rgba_threads`). NULL: no
// memory.
static rgba_t *rgba_open(enum AVPixelFormat format, int from_w, int from_h, int w, int h, const int *table, int full, int hdr,
                         int threads) {
    int depth = av_pix_fmt_desc_get(format)->comp[0].depth;
    if (w == from_w && h == from_h) {
        return rgba_new(format, w, h, table, full, depth, hdr, threads);
    }
    const enum AVPixelFormat sized = format == AV_PIX_FMT_GRAY8 ? AV_PIX_FMT_GRAY16LE : AV_PIX_FMT_YUV444P16LE;
    rgba_t *c = rgba_new(sized, w, h, table, full, depth, hdr, threads);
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

// The tone for the pictures from here on; both keep it.
static void rgba_tone(rgba_t *c, tone_t *t) {
    if (c->tone != t) {
        __atomic_add_fetch(&t->users, 1, __ATOMIC_RELAXED);
        tone_drop(&c->tone);
        c->tone = t;
    }
}

static void rgba_look_up(const float *table, const int16_t *step, float *to, int n) {
    for (int i = 0; i < n; i += 4) { // four at once out of memory, which is a fourth quicker than one by one
        uint64_t four = AV_RL64(step + i);
        to[i] = table[four & 0xffff];
        to[i + 1] = table[four >> 16 & 0xffff];
        to[i + 2] = table[four >> 32 & 0xffff];
        to[i + 3] = table[four >> 48];
    }
}

// A row of HDR as SDR. The table has the light of each colour; one gain for the three, by the brightest of them, so that
// no colour turns into another; what is more colourful than BT.709 goes gets paler, as far as it must. In several passes
// over a few pixels, since looking up is done one by one and all else in vectors.
static void rgba_to_sdr(const rgba_t *c, const int16_t *y, const int16_t *u, const int16_t *v, uint8_t *to) {
    const tone_t *t = c->tone;
    rgba_block_t b;
    for (int x = 0; x < c->w; x += RGBA_BLOCK) {
        int left = FFMIN(c->w - x, RGBA_BLOCK), n = (left + RGBA_WHOLE - 1) / RGBA_WHOLE * RGBA_WHOLE; // the rows go on so far
        c->loops->signal(y + x, u + x, v + x, c->m, &b, n);
        for (int k = 0; k < 3; k++) {
            rgba_look_up(t->light, b.step[k], b.light[k], n);
        }
        if (t->transfer == AVCOL_TRC_ARIB_STD_B67) {
            c->loops->scene(&b, n);
            rgba_look_up(t->shown, b.step[3], b.light[3], n);
            c->loops->shown(t, &b, n);
        }
        rgba_look_up(t->gain, b.step[3], b.light[3], n);
        c->loops->tone(t, &b, n);
        for (int i = 0; i < left; i++) {
            AV_WL32(to + (x + i) * 4, t->code[b.step[0][i]] | (uint32_t)t->code[b.step[1][i]] << 8 |
                                          (uint32_t)t->code[b.step[2][i]] << 16 | 0xff000000);
        }
    }
}

// `n` rows from `y` on of a picture of the size that comes out; `row` bytes lie between two of `to`.
static void rgba_rows(const rgba_t *c, draft_t *d, const uint8_t *const *data, const int *stride, int y, int n, uint8_t *to,
                      ptrdiff_t row) {
    for (int k = 0; k < n; k++, y++) {
        const int16_t *u = d->full_u, *v = d->full_v; // of grey: nothing ever wrote them, so they are 0
        if (!c->grey) {
            int first = c->tall ? ((y + 1) >> 1) - 2 : y;
            const int16_t *factors = !c->tall ? RGBA_AS_IT_IS : (y & 1) != 0 ? RGBA_LOWER : RGBA_UPPER;
            int16_t *rows_u[4], *rows_v[4];
            for (int i = 0; i < 4; i++) {
                int at = rgba_hold(c, d, data, stride, c->tall ? first + i : first);
                rows_u[i] = d->u[at];
                rows_v[i] = d->v[at];
            }
            c->loops->blend(rows_u, factors, d->one_u, c->cw);
            c->loops->blend(rows_v, factors, d->one_v, c->cw);
            u = rgba_widen(c, d->one_u, d->full_u);
            v = rgba_widen(c, d->one_v, d->full_v);
        }
        rgba_fetch(c, data[0] + (ptrdiff_t)stride[0] * y, d->y, c->w);
        if (c->tone != NULL) {
            rgba_to_sdr(c, d->y, u, v, to + row * k);
        } else {
            c->loops->colour(d->y, u, v, c->m, to + row * k, c->w);
        }
    }
}

// Four rows of four pixels, `stride` bytes apart, as four columns; and four pixels that change places with four others, the
// first with the last.
#if defined(RGBA_SSE2)
#define FOUR(p) _mm_loadu_si128((const __m128i *)(const void *)(p))
#define PUT_FOUR(p, x) _mm_storeu_si128((__m128i *)(void *)(p), x)
static inline void rgba_turn4(const uint8_t *from, ptrdiff_t stride, uint8_t *to, ptrdiff_t row) {
    __m128i a = FOUR(from), b = FOUR(from + stride), c = FOUR(from + stride * 2), d = FOUR(from + stride * 3);
    __m128i one = _mm_unpacklo_epi32(a, b), two = _mm_unpacklo_epi32(c, d);
    __m128i three = _mm_unpackhi_epi32(a, b), four = _mm_unpackhi_epi32(c, d);
    PUT_FOUR(to, _mm_unpacklo_epi64(one, two));
    PUT_FOUR(to + row, _mm_unpackhi_epi64(one, two));
    PUT_FOUR(to + row * 2, _mm_unpacklo_epi64(three, four));
    PUT_FOUR(to + row * 3, _mm_unpackhi_epi64(three, four));
}
static inline void rgba_swap4(uint8_t *left, uint8_t *right) {
    __m128i a = _mm_shuffle_epi32(FOUR(left), 0x1b), b = _mm_shuffle_epi32(FOUR(right), 0x1b);
    PUT_FOUR(left, b);
    PUT_FOUR(right, a);
}
#undef FOUR
#undef PUT_FOUR
#elif defined(RGBA_NEON)
#define FOUR(p) vreinterpretq_u32_u8(vld1q_u8(p))
static inline void rgba_turn4(const uint8_t *from, ptrdiff_t stride, uint8_t *to, ptrdiff_t row) {
    uint32x4_t a = FOUR(from), b = FOUR(from + stride), c = FOUR(from + stride * 2), d = FOUR(from + stride * 3);
    uint64x2_t one = vreinterpretq_u64_u32(vzip1q_u32(a, b)), two = vreinterpretq_u64_u32(vzip1q_u32(c, d));
    uint64x2_t three = vreinterpretq_u64_u32(vzip2q_u32(a, b)), four = vreinterpretq_u64_u32(vzip2q_u32(c, d));
    vst1q_u8(to, vreinterpretq_u8_u64(vzip1q_u64(one, two)));
    vst1q_u8(to + row, vreinterpretq_u8_u64(vzip2q_u64(one, two)));
    vst1q_u8(to + row * 2, vreinterpretq_u8_u64(vzip1q_u64(three, four)));
    vst1q_u8(to + row * 3, vreinterpretq_u8_u64(vzip2q_u64(three, four)));
}
static inline void rgba_swap4(uint8_t *left, uint8_t *right) {
    uint32x4_t a = vrev64q_u32(FOUR(left)), b = vrev64q_u32(FOUR(right));
    vst1q_u8(left, vreinterpretq_u8_u32(vextq_u32(b, b, 2)));
    vst1q_u8(right, vreinterpretq_u8_u32(vextq_u32(a, a, 2)));
}
#undef FOUR
#else
static inline void rgba_turn4(const uint8_t *from, ptrdiff_t stride, uint8_t *to, ptrdiff_t row) {
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            memcpy(to + row * x + y * 4, from + stride * y + x * 4, 4);
        }
    }
}
static inline void rgba_swap4(uint8_t *left, uint8_t *right) {
    uint32_t a[4], b[4];
    memcpy(a, left, sizeof(a));
    memcpy(b, right, sizeof(b));
    for (int i = 0; i < 4; i++) {
        memcpy(left + i * 4, b + 3 - i, 4);
        memcpy(right + i * 4, a + 3 - i, 4);
    }
}
#endif

// `n` rows of `w` pixels, `stride` bytes apart, as `w` rows of `n` pixels.
static void rgba_across(const uint8_t *from, ptrdiff_t stride, int w, int n, uint8_t *to, ptrdiff_t row) {
    int x = 0;
    for (; x + 4 <= w; x += 4) {
        const uint8_t *four = from + x * 4;
        uint8_t *place = to + row * x;
        int y = 0;
        for (; y + 4 <= n; y += 4) {
            rgba_turn4(four + stride * y, stride, place + y * 4, row);
        }
        for (; y < n; y++) {
            for (int k = 0; k < 4; k++) {
                memcpy(place + row * k + y * 4, four + stride * y + k * 4, 4);
            }
        }
    }
    for (; x < w; x++) {
        for (int y = 0; y < n; y++) {
            memcpy(to + row * x + y * 4, from + stride * y + x * 4, 4);
        }
    }
}

// The last pixel of a row becomes its first.
static void rgba_mirror(uint8_t *row, int w) {
    int left = 0, end = w;
    for (; end - left >= 8; left += 4, end -= 4) {
        rgba_swap4(row + left * 4, row + end * 4 - 16);
    }
    for (; end - left >= 2; left++, end--) {
        uint32_t one = AV_RN32(row + left * 4), other = AV_RN32(row + end * 4 - 4);
        AV_WN32(row + left * 4, other);
        AV_WN32(row + end * 4 - 4, one);
    }
}

// So many threads make a picture of `w` x `h`; `wanted`: at most, or 0. A film is not read faster by more than decoding,
// which has threads of its own, leaves room for: HDR takes about as long as decoding does, so it gets half of the cores,
// SDR a third of that, so it gets a quarter, and one thread as long as there are not more than five.
static int rgba_threads(int w, int h, int hdr, int wanted, int cores) {
    int most = FFMIN3(CREW_MOST, hdr ? cores / 2 : (cores + 2) / 4, h / RGBA_PIECE);
    if (wanted > 0) {
        most = FFMIN(most, wanted);
    }
    return (int64_t)w * h * (hdr ? RGBA_HDR : 1) < RGBA_LARGE ? 1 : FFMAX(most, 1);
}

// A player gives the time before which pictures may be skipped. When at least three pictures ahead of
// that time we can save the cost of waking helpers. Near it we need all of them. Bound the frame length
// as the player does. Zero leaves other readers, small pictures and tone mapping alone.
static inline int rgba_playback_threads(const rgba_t *c, int64_t pts, int64_t dur, int64_t skip) {
    if (c == NULL || skip == PION_FFMPEG_UNKNOWN || c->hdr || c->depth != 8 || c->threads <= 2) {
        return 0;
    }
    const int64_t pixels = (int64_t)c->w * c->h;
    if (pixels <= (int64_t)RGBA_KEPT / 4 || pixels > (INT64_C(8) << 20)) {
        return 0;
    }
    return av_sat_sub64(pts, skip) >= 3 * av_clip64(dur, 16667, 100000) ? 1 : c->threads;
}

// A picture on its way. Each thread begins in a part of the memory of its own: new memory is cleared by the system page by
// page, at the first write to each, and once more for every other thread that writes there meanwhile.
typedef struct {
    const rgba_t *c;
    const uint8_t *const *data;
    const int *stride;
    turn_t turn;
    uint8_t *to;
    int threads;
    int rows; // in a piece
    int each; // pieces in a part of a picture that stays upright
    int wide; // pixels of a row in a part of one that is turned, where each strip goes through all of the memory
} rgba_job_t;

static int rgba_plan(void *of, int threads) {
    rgba_job_t *j = of;
    j->threads = threads;
    j->rows = threads > 1 ? RGBA_PIECE : j->c->h;
    j->each = ((j->c->h + j->rows - 1) / j->rows + threads - 1) / threads;
    j->wide = FFALIGN((j->c->w + threads - 1) / threads, 4);
    return j->each * threads;
}

static void rgba_piece(void *of, int i, int who) {
    const rgba_job_t *j = of;
    const rgba_t *c = j->c;
    const turn_t turn = j->turn;
    const ptrdiff_t made = (ptrdiff_t)c->w * 4, row = turn.swap ? (ptrdiff_t)c->h * 4 : made;
    uint8_t *strip = turn.swap ? c->strips + made * RGBA_STRIP * who : NULL;
    draft_t d = rgba_draft(c, who);
    i = i % j->threads * j->each + i / j->threads; // may lie behind the last row
    for (int y = i * j->rows, end = FFMIN(y + j->rows, c->h), n; y < end; y += n) {
        n = FFMIN(end - y, RGBA_STRIP);
        if (turn.swap) { // the first rows become the columns on the left, or on the right
            rgba_rows(c, &d, j->data, j->stride, y, n, strip, made);
            const uint8_t *first = turn.flip_x ? strip + made * (n - 1) : strip;
            uint8_t *place = j->to + (ptrdiff_t)(turn.flip_x ? c->h - y - n : y) * 4;
            for (int k = 0; k < j->threads; k++) {
                const int x = (who + k) % j->threads * j->wide;
                if (x < c->w) {
                    rgba_across(first + (ptrdiff_t)x * 4, turn.flip_x ? -made : made, FFMIN(j->wide, c->w - x), n,
                                place + row * (turn.flip_y ? c->w - 1 - x : x), turn.flip_y ? -row : row);
                }
            }
        } else {
            uint8_t *place = j->to + row * (turn.flip_y ? c->h - 1 - y : y);
            const ptrdiff_t next = turn.flip_y ? -row : row;
            rgba_rows(c, &d, j->data, j->stride, y, n, place, next);
            for (int k = 0; turn.flip_x && k < n; k++) { // while they are in the cache
                rgba_mirror(place + next * k, c->w);
            }
        }
    }
}

// A picture of the size that comes out, or gets turned then, to `to`, which has 4 bytes for each pixel and nothing between
// the rows. 0: no memory.
static int rgba_run(rgba_t *c, const uint8_t *const *data, const int *stride, turn_t turn, uint8_t *to, int threads) {
    if (turn.swap && c->strips == NULL &&
        (c->strips = malloc((size_t)c->w * 4 * RGBA_STRIP * (size_t)c->threads)) == NULL) {
        return 0;
    }
    rgba_job_t j = {.c = c, .data = data, .stride = stride, .turn = turn, .to = to};
    crew_share(c->crew, threads, rgba_plan, rgba_piece, &j);
    return 1;
}

// `from_h` rows to `to`, turned. Negative: an error of FFmpeg's.
static int rgba_convert(rgba_t *c, const uint8_t *const *data, const int *stride, int from_h, turn_t turn, uint8_t *to, int threads) {
    if (c->sws != NULL) {
        int rc = apart_scale(&c->apart, c->sws, data, stride, from_h, c->sized, c->sized_stride);
        if (rc != c->h) {
            return rc < 0 ? rc : AVERROR_EXTERNAL;
        }
        data = (const uint8_t *const *)c->sized;
        stride = c->sized_stride;
    }
    return rgba_run(c, data, stride, turn, to, threads) ? 0 : AVERROR(ENOMEM);
}

#endif
#else

#if defined(RGBA_FAST)
#pragma GCC push_options
#pragma GCC optimize("O2")
#endif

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

TARGET static void FN(signal)(const int16_t *y, const int16_t *u, const int16_t *v, const int16_t *m, rgba_block_t *to, int n) {
    F of_red = PAIR(m[M_Y], m[M_RV]), of_blue = PAIR(m[M_Y], m[M_BU]), of_green = PAIR(m[M_Y], m[M_GU]), rest = PAIR(0, m[M_GV]);
    V start = ALL(m[M_START]), none = ALL(0), all = ALL(TONE_STEPS);
    for (int i = 0; i < n; i += N) {
        V light = ADDS(HALF(LOAD(y + i)), start), a = LOAD(u + i), b = LOAD(v + i);
        W red = DOT(light, b, of_red), blue = DOT(light, a, of_blue);
        W green = MORE_SECOND(DOT(light, a, of_green), light, b, rest);
        V r = MIN16(MAX16(STEPS(red), none), all), g = MIN16(MAX16(STEPS(green), none), all);
        V bl = MIN16(MAX16(STEPS(blue), none), all);
        STORE(to->step[0] + i, r);
        STORE(to->step[1] + i, g);
        STORE(to->step[2] + i, bl);
        STORE(to->step[3] + i, MAX16(MAX16(r, g), bl));
    }
}

// `step_of` some light, from its bits.
TARGET static void FN(steps)(int16_t *step, int n) {
    for (int i = 0; i < n; i += N) {
        STORE(step + i, MIN16(MAX16(ADDS(LOAD(step + i), ALL(-LAST_HALVING)), ALL(0)), ALL(TONE_STEPS)));
    }
}

_Static_assert(RGBA_WHOLE % N == 0 && RGBA_BLOCK % RGBA_WHOLE == 0, "a vector would read what no pixel wrote");

// HLG: the step of a pixel's luminance.
TARGET static void FN(scene)(rgba_block_t *b, int n) {
    X red = ALLX(0.2627f), green = ALLX(0.6780f), blue = ALLX(0.0593f);
    for (int i = 0; i < n; i += XN) {
        X y = LOADX(b->light[0] + i) * red, second = LOADX(b->light[1] + i) * green, third = LOADX(b->light[2] + i) * blue;
        y = y + second;
        y = y + third;
        BITS16(b->step[3] + i, y);
    }
    FN(steps)(b->step[3], n);
}

// HLG: the light that a display makes of the scene's, and the step of the brightest.
TARGET static void FN(shown)(const tone_t *t, rgba_block_t *b, int n) {
    X below = ALLX(t->below_peak);
    for (int i = 0; i < n; i += XN) {
        X by = LOADX(b->light[3] + i), red = LOADX(b->light[0] + i) * by, green = LOADX(b->light[1] + i) * by;
        X blue = LOADX(b->light[2] + i) * by, most = MAXX(MAXX(red, green), blue) * below;
        STOREX(b->light[0] + i, red);
        STOREX(b->light[1] + i, green);
        STOREX(b->light[2] + i, blue);
        BITS16(b->step[3] + i, most);
    }
    FN(steps)(b->step[3], n);
}

// XN pixels of light times its gain, in BT.709, as steps of the code.
TARGET RGBA_INLINE void FN(mixed)(const tone_t *t, const rgba_block_t *b, int i, X *out) {
    const float *m = t->to_709;
    X by = LOADX(b->light[3] + i) * ALLX(CODE_STEPS);
    X red = LOADX(b->light[0] + i) * by, green = LOADX(b->light[1] + i) * by, blue = LOADX(b->light[2] + i) * by;
    for (int k = 0; k < 3; k++) {
        X first = ALLX(m[k * 3]) * red, second = ALLX(m[k * 3 + 1]) * green, third = ALLX(m[k * 3 + 2]) * blue;
        first = first + second;
        out[k] = first + third;
    }
}

// The same without what is below 0 or above 1: as near to a grey of the same luminance as that takes.
TARGET RGBA_INLINE void FN(paler)(X *c) {
    X none = ALLX(0), all = ALLX(CODE_STEPS), one = ALLX(1), y = ALLX(0.2126f) * c[0], more = ALLX(0.7152f) * c[1];
    y = y + more;
    more = ALLX(0.0722f) * c[2];
    y = MINX(MAXX(y + more, none), all);
    X low = MINX(MINX(MINX(c[0], c[1]), c[2]), none), high = MAXX(MAXX(MAXX(c[0], c[1]), c[2]), all);
    X keep = MINX(y / MAXX(y - low, one), (all - y) / MAXX(high - y, one));
    for (int k = 0; k < 3; k++) {
        more = keep * (c[k] - y);
        c[k] = y + more;
    }
}

TARGET static void FN(tone)(const tone_t *t, rgba_block_t *b, int n) {
    V none = ALL(0), all = ALL(CODE_STEPS), step[3];
    for (int i = 0; i < n; i += N) {
        X c[2][3];
        for (int half = 0; half < N / XN; half++) {
            FN(mixed)(t, b, i + half * XN, c[half]);
        }
        for (int k = 0; k < 3; k++) {
            step[k] = ROUNDX(c[0][k], c[1][k]);
        }
        V most = MAX16(MAX16(step[0], step[1]), step[2]), least = MIN16(MIN16(step[0], step[1]), step[2]);
        MASK beyond = OR16(MORE16(most, all), MORE16(none, least));
        if (ANY16(beyond)) {
            for (int half = 0; half < N / XN; half++) {
                FN(paler)(c[half]);
            }
            for (int k = 0; k < 3; k++) {
                step[k] = PICK16(beyond, MIN16(MAX16(ROUNDX(c[0][k], c[1][k]), none), all), step[k]);
            }
        }
        for (int k = 0; k < 3; k++) {
            STORE(b->step[k] + i, step[k]);
        }
    }
}

static const rgba_loops_t FN(rgba_loops) = {FN(fetch8), FN(fetch8_pairs), FN(fetch16), FN(fetch16_pairs), FN(blend), FN(widen),
                                            FN(colour), FN(signal),       FN(scene),   FN(shown),         FN(tone)};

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
#undef STEPS
#undef MIN16
#undef MAX16
#undef MORE16
#undef OR16
#undef ANY16
#undef PICK16
#undef MASK
#undef X
#undef XN
#undef LOADX
#undef STOREX
#undef ALLX
#undef MINX
#undef MAXX
#undef ROUNDX
#undef BITS16
#if defined(RGBA_FAST)
#pragma GCC pop_options
#endif
#endif
