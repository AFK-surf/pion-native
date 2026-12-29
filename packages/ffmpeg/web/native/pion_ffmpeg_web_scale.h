// FFmpeg's scaler with SIMD, included once by pion_ffmpeg_web.c. FFmpeg has such functions for the processors that it knows, and
// for WebAssembly only those in C, which took four fifths of the time of each picture of an HDR film. These make the same
// pictures to the last bit: how FFmpeg's C rounds, clips and overflows is the rule for each of them.
//
// They take the numbers of a row 4, 8 or 16 at once. The last ones begin so far before its end that they end with it, so some
// come out twice, each time the same, and nothing is read or written behind a row. That is why FFmpeg keeps the shortest rows.
// `test/scale.test.mjs` holds them against FFmpeg's.

#ifdef __wasm_simd128__
#include <wasm_simd128.h>

#define SCALE_LEAST 16 // numbers in a row

// Where the next `n` numbers of a row of `w` begin, once those from `i` on are made.
static av_always_inline int scale_next(int i, int n, int w) {
    i += n;
    return i >= w || i + n <= w ? i : w - n;
}

// The sums of two neighbours each: those of `a`, then those of `b`.
static av_always_inline v128_t scale_pairs(v128_t a, v128_t b) {
    return wasm_i32x4_add(wasm_i32x4_shuffle(a, b, 0, 2, 4, 6), wasm_i32x4_shuffle(a, b, 1, 3, 5, 7));
}

// The low halves of eight numbers, as C stores them.
static av_always_inline v128_t scale_halves(v128_t a, v128_t b) {
    return wasm_i16x8_shuffle(a, b, 0, 2, 4, 6, 8, 10, 12, 14);
}

// RGB taken in: a number is made of the three parts of a pixel, by a weight for each. The sums wrap where FFmpeg's do.

typedef struct scale_parts {
    v128_t of[3]; // the first, second and third part of four pixels, in 32 bits each
} scale_parts_t;

// Eight pixels of 8 bits a part and `step` bytes.
static av_always_inline void scale_pixels(const uint8_t *src, int step, v128_t to[2]) {
    if (step == 4) {
        to[0] = wasm_v128_load(src);
        to[1] = wasm_v128_load(src + 16);
        return;
    }
    const v128_t none = wasm_i32x4_const_splat(0);
    to[0] = wasm_i8x16_shuffle(wasm_v128_load(src), none, 0, 1, 2, 16, 3, 4, 5, 16, 6, 7, 8, 16, 9, 10, 11, 16);
    to[1] = wasm_i8x16_shuffle(wasm_v128_load(src + 8), none, 4, 5, 6, 16, 7, 8, 9, 16, 10, 11, 12, 16, 13, 14, 15, 16);
}

// Eight pixels, or with `half` the sums of eight pairs of them.
static av_always_inline void scale_parts_8(const uint8_t *src, int step, int half, scale_parts_t to[2]) {
    const v128_t low = wasm_i32x4_const_splat(0x00ff00ff), least = wasm_i32x4_const_splat(0xffff);
    v128_t all[4];
    scale_pixels(src, step, all);
    if (half) {
        scale_pixels(src + 8 * step, step, all + 2);
    }
    for (int k = 0; k < 2; k++) {
        const v128_t a = all[half ? 2 * k : k];
        v128_t outer = wasm_v128_and(a, low), inner = wasm_v128_and(wasm_u32x4_shr(a, 8), low);
        if (half) {
            const v128_t b = all[2 * k + 1];
            outer = scale_pairs(outer, wasm_v128_and(b, low));
            inner = scale_pairs(inner, wasm_v128_and(wasm_u32x4_shr(b, 8), low));
        }
        to[k].of[0] = wasm_v128_and(outer, least);
        to[k].of[1] = wasm_v128_and(inner, least);
        to[k].of[2] = wasm_u32x4_shr(outer, 16);
    }
}

// The same of RGBA with 16 bits a part, where a pair counts with its mean.
static av_always_inline void scale_parts_16(const uint8_t *src, int half, scale_parts_t to[2]) {
    const v128_t least = wasm_i32x4_const_splat(0xffff);
    for (int k = 0; k < 2; k++, src += half ? 64 : 32) {
        v128_t a = wasm_v128_load(src), b = wasm_v128_load(src + 16);
        if (half) {
            const v128_t c = wasm_v128_load(src + 32), d = wasm_v128_load(src + 48);
            a = wasm_u16x8_avgr(wasm_i64x2_shuffle(a, b, 0, 2), wasm_i64x2_shuffle(a, b, 1, 3));
            b = wasm_u16x8_avgr(wasm_i64x2_shuffle(c, d, 0, 2), wasm_i64x2_shuffle(c, d, 1, 3));
        }
        const v128_t two = wasm_i32x4_shuffle(a, b, 0, 2, 4, 6);
        to[k].of[0] = wasm_v128_and(two, least);
        to[k].of[1] = wasm_u32x4_shr(two, 16);
        to[k].of[2] = wasm_v128_and(wasm_i32x4_shuffle(a, b, 1, 3, 5, 7), least);
    }
}

static av_always_inline v128_t scale_weigh(const scale_parts_t *p, const v128_t by[3], v128_t more, int shift) {
    const v128_t two = wasm_i32x4_add(wasm_i32x4_mul(p->of[0], by[0]), wasm_i32x4_mul(p->of[1], by[1]));
    return wasm_u32x4_shr(wasm_i32x4_add(two, wasm_i32x4_add(wasm_i32x4_mul(p->of[2], by[2]), more)), shift);
}

// `table`: FFmpeg's weights of red, green and blue for the light, then for each colour. `turned`: a pixel begins with blue.
static av_always_inline void scale_take(uint8_t *light, uint8_t *const colour[2], const uint8_t *src, int w, const uint32_t *table, int step, int turned, int half) {
    const int deep = step == 8, up = step == 4 ? 8 : 0; // FFmpeg has 8 bits more of these sums
    const int shift = deep ? 15 : 9 + up + half;
    v128_t by[2][3], more;
    for (int k = 0; k < 2; k++) {
        const uint32_t *t = table + (light != NULL ? RY_IDX : k == 0 ? RU_IDX : RV_IDX);
        by[k][0] = wasm_i32x4_splat((int32_t)(t[turned ? 2 : 0] << up));
        by[k][1] = wasm_i32x4_splat((int32_t)(t[1] << up));
        by[k][2] = wasm_i32x4_splat((int32_t)(t[turned ? 0 : 2] << up));
    }
    if (deep) {
        more = wasm_i32x4_splat((light != NULL ? 0x2001 : 0x10001) << 14);
    } else {
        more = wasm_i32x4_splat((int32_t)(((light != NULL ? 32u : 256u) << 14 | 1u << 8) << (up + half)));
    }
    for (int i = 0; i < w; i = scale_next(i, 8, w)) {
        const uint8_t *from = src + ((ptrdiff_t)i * step << half);
        scale_parts_t p[2];
        if (deep) {
            scale_parts_16(from, half, p);
        } else {
            scale_parts_8(from, step, half, p);
        }
        for (int k = 0; k < (light != NULL ? 1 : 2); k++) {
            uint8_t *to = (light != NULL ? light : colour[k]) + 2 * (ptrdiff_t)i;
            wasm_v128_store(to, scale_halves(scale_weigh(&p[0], by[k], more, shift), scale_weigh(&p[1], by[k], more, shift)));
        }
    }
}

#define SCALE_TAKE(name, step, turned)                                                                                                                                                       \
    static void scale_light_##name(uint8_t *to, const uint8_t *src, const uint8_t *a, const uint8_t *b, int w, uint32_t *table, void *of) {                                                  \
        (void)a, (void)b, (void)of;                                                                                                                                                          \
        scale_take(to, NULL, src, w, table, step, turned, 0);                                                                                                                                \
    }                                                                                                                                                                                        \
    static void scale_both_##name(uint8_t *u, uint8_t *v, const uint8_t *a, const uint8_t *src, const uint8_t *b, int w, uint32_t *table, void *of) {                                        \
        (void)a, (void)b, (void)of;                                                                                                                                                          \
        scale_take(NULL, (uint8_t *const[2]){u, v}, src, w, table, step, turned, 0);                                                                                                         \
    }                                                                                                                                                                                        \
    static void scale_both_half_##name(uint8_t *u, uint8_t *v, const uint8_t *a, const uint8_t *src, const uint8_t *b, int w, uint32_t *table, void *of) {                                   \
        (void)a, (void)b, (void)of;                                                                                                                                                          \
        scale_take(NULL, (uint8_t *const[2]){u, v}, src, w, table, step, turned, 1);                                                                                                         \
    }
SCALE_TAKE(rgb24, 3, 0)
SCALE_TAKE(bgr24, 3, 1)
SCALE_TAKE(rgba, 4, 0)
SCALE_TAKE(bgra, 4, 1)
SCALE_TAKE(rgba64, 8, 0)
SCALE_TAKE(bgra64, 8, 1)

// Along a row: each number is made of `taps` of `src` from `at` on by its weights `by`, which are 1 << 14 together.

// `n` numbers of `src`, 4 or 8. Those of 16 bits (`deep`) come as 32768 less, since SIMD multiplies signed ones only.
static av_always_inline v128_t scale_load(const uint8_t *src, int n, int deep) {
    if (deep) {
        return wasm_v128_xor(n == 8 ? wasm_v128_load(src) : wasm_v128_load64_zero(src), wasm_i16x8_const_splat(-32768));
    }
    return n == 8 ? wasm_u16x8_load8x8(src) : wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(src));
}

// Four sums. `taps`: 2 or a multiple of 4.
static av_always_inline v128_t scale_four(const uint8_t *src, const int16_t *by, const int32_t *at, int taps, int deep) {
    const v128_t less = wasm_i16x8_const_splat(-32768);
    if (taps == 2 && deep) {
        const uint16_t *s = (const uint16_t *)src;
        v128_t v = wasm_v128_load32_zero(s + at[0]);
        v = wasm_v128_load32_lane(s + at[1], v, 1);
        v = wasm_v128_load32_lane(s + at[2], v, 2);
        v = wasm_v128_load32_lane(s + at[3], v, 3);
        return wasm_i32x4_dot_i16x8(wasm_v128_xor(v, less), wasm_v128_load(by));
    }
    if (taps == 2) {
        v128_t v = wasm_v128_load16_lane(src + at[0], wasm_i32x4_const_splat(0), 0);
        v = wasm_v128_load16_lane(src + at[1], v, 1);
        v = wasm_v128_load16_lane(src + at[2], v, 2);
        v = wasm_v128_load16_lane(src + at[3], v, 3);
        return wasm_i32x4_dot_i16x8(wasm_u16x8_extend_low_u8x16(v), wasm_v128_load(by));
    }
    if (taps == 4) {
        v128_t a, b;
        if (deep) {
            const uint16_t *s = (const uint16_t *)src;
            a = wasm_v128_xor(wasm_v128_load64_lane(s + at[1], wasm_v128_load64_zero(s + at[0]), 1), less);
            b = wasm_v128_xor(wasm_v128_load64_lane(s + at[3], wasm_v128_load64_zero(s + at[2]), 1), less);
        } else {
            v128_t v = wasm_v128_load32_zero(src + at[0]);
            v = wasm_v128_load32_lane(src + at[1], v, 1);
            v = wasm_v128_load32_lane(src + at[2], v, 2);
            v = wasm_v128_load32_lane(src + at[3], v, 3);
            a = wasm_u16x8_extend_low_u8x16(v);
            b = wasm_u16x8_extend_high_u8x16(v);
        }
        return scale_pairs(wasm_i32x4_dot_i16x8(a, wasm_v128_load(by)), wasm_i32x4_dot_i16x8(b, wasm_v128_load(by + 8)));
    }
    v128_t sum[4];
    for (int k = 0; k < 4; k++, by += taps) {
        const uint8_t *s = src + ((size_t)at[k] << deep);
        sum[k] = wasm_i32x4_const_splat(0);
        int j = 0;
        for (; j + 8 <= taps; j += 8) {
            sum[k] = wasm_i32x4_add(sum[k], wasm_i32x4_dot_i16x8(scale_load(s + (j << deep), 8, deep), wasm_v128_load(by + j)));
        }
        if (j < taps) {
            sum[k] = wasm_i32x4_add(sum[k], wasm_i32x4_dot_i16x8(scale_load(s + (j << deep), 4, deep), wasm_v128_load64_zero(by + j)));
        }
    }
    return scale_pairs(scale_pairs(sum[0], sum[1]), scale_pairs(sum[2], sum[3]));
}

// `fine`: the results have 19 bits, in 32, else 15.
static av_always_inline void scale_across_by(int16_t *dst, int w, const uint8_t *src, const int16_t *by, const int32_t *at, int taps, int shift, int deep, int fine) {
    const v128_t most = wasm_i32x4_splat((1 << (fine ? 19 : 15)) - 1);
    for (int i = 0; i < w; i = scale_next(i, 8, w)) {
        v128_t a = scale_four(src, by + (ptrdiff_t)i * taps, at + i, taps, deep), b = scale_four(src, by + (ptrdiff_t)(i + 4) * taps, at + i + 4, taps, deep);
        if (deep) { // what the 32768 less come to
            a = wasm_i32x4_add(a, wasm_i32x4_const_splat(1 << 29));
            b = wasm_i32x4_add(b, wasm_i32x4_const_splat(1 << 29));
        }
        a = wasm_i32x4_min(wasm_i32x4_shr(a, shift), most);
        b = wasm_i32x4_min(wasm_i32x4_shr(b, shift), most);
        if (fine) {
            wasm_v128_store((int32_t *)dst + i, a);
            wasm_v128_store((int32_t *)dst + i + 4, b);
        } else {
            wasm_v128_store(dst + i, scale_halves(a, b));
        }
    }
}

// One number each, from its own place.
static av_always_inline void scale_across_one(int16_t *dst, int w, const uint8_t *src, int shift, int deep, int fine) {
    const v128_t most = wasm_i32x4_splat((1 << (fine ? 19 : 15)) - 1);
    for (int i = 0; i < w; i = scale_next(i, 8, w)) {
        const v128_t v = deep ? wasm_v128_load((const uint16_t *)src + i) : wasm_u16x8_load8x8(src + i);
        const v128_t a = wasm_i32x4_min(wasm_i32x4_shr(wasm_i32x4_shl(wasm_u32x4_extend_low_u16x8(v), 14), shift), most);
        const v128_t b = wasm_i32x4_min(wasm_i32x4_shr(wasm_i32x4_shl(wasm_u32x4_extend_high_u16x8(v), 14), shift), most);
        if (fine) {
            wasm_v128_store((int32_t *)dst + i, a);
            wasm_v128_store((int32_t *)dst + i + 4, b);
        } else {
            wasm_v128_store(dst + i, scale_halves(a, b));
        }
    }
}

static av_always_inline void scale_across(const SwsInternal *c, int16_t *dst, int w, const uint8_t *src, const int16_t *by, const int32_t *at, int taps, int deep, int fine) {
    int shift = 7;
    if (deep) {
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(c->opts.src_format);
        const int depth = d->comp[0].depth;
        shift = depth >= 16 ? 15 : isAnyRGB(c->opts.src_format) || c->opts.src_format == AV_PIX_FMT_PAL8 ? 13 : depth - 1;
    }
    shift -= fine ? 4 : 0;
    switch (taps) {
    case 1:
        scale_across_one(dst, w, src, shift, deep, fine);
        break;
    case 2:
        scale_across_by(dst, w, src, by, at, 2, shift, deep, fine);
        break;
    case 4:
        scale_across_by(dst, w, src, by, at, 4, shift, deep, fine);
        break;
    default:
        scale_across_by(dst, w, src, by, at, taps, shift, deep, fine);
    }
}

#define SCALE_ACROSS(name, deep, fine)                                                                                          \
    static void name(SwsInternal *c, int16_t *dst, int w, const uint8_t *src, const int16_t *by, const int32_t *at, int taps) { \
        scale_across(c, dst, w, src, by, at, taps, deep, fine);                                                                 \
    }
SCALE_ACROSS(scale_across_8to15, 0, 0)
SCALE_ACROSS(scale_across_8to19, 0, 1)
SCALE_ACROSS(scale_across_16to15, 1, 0)
SCALE_ACROSS(scale_across_16to19, 1, 1)

// Whether the functions above take these weights: puts more of 0 beside them where they are no multiple of 4.
static int scale_fits_across(int16_t **by, int32_t *at, int *taps, int w, int from) {
    const int had = *taps, need = had <= 2 ? had : FFALIGN(had, 4);
    if (need > from) {
        return 0;
    }
    int is_same = 1;
    for (int i = 0; i < w; i++) {
        int sum = 0;
        for (int j = 0; j < had; j++) {
            sum += (*by)[(ptrdiff_t)i * had + j];
        }
        if (sum != 1 << 14 || at[i] < 0 || at[i] + had > from) {
            return 0;
        }
        is_same &= at[i] == i;
    }
    if (need == had) {
        return had > 1 || is_same;
    }
    // As many behind the last ones as FFmpeg has there.
    int16_t *more = av_calloc(w + 3, need * sizeof(*more));
    if (more == NULL) {
        return 0;
    }
    for (int i = 0; i < w; i++) {
        const int back = FFMAX(at[i] + need - from, 0); // so that nothing is read behind the row
        at[i] -= back;
        memcpy(more + (ptrdiff_t)i * need + back, *by + (ptrdiff_t)i * had, had * sizeof(*more));
    }
    av_free(*by);
    *by = more;
    *taps = need;
    return 1;
}

// Down the columns: each number is made of those at its place in `rows` rows by the weight of each, 1 << 12 together.

// Adds eight sums to `lo` and `hi`.
static av_always_inline void scale_down(const int16_t *by, int rows, const int16_t *const *src, int i, v128_t *lo, v128_t *hi) {
    int j = 0;
    for (; j + 2 <= rows; j += 2) {
        const v128_t a = wasm_v128_load(src[j] + i), b = wasm_v128_load(src[j + 1] + i), two = wasm_v128_load32_splat(by + j);
        *lo = wasm_i32x4_add(*lo, wasm_i32x4_dot_i16x8(wasm_i16x8_shuffle(a, b, 0, 8, 1, 9, 2, 10, 3, 11), two));
        *hi = wasm_i32x4_add(*hi, wasm_i32x4_dot_i16x8(wasm_i16x8_shuffle(a, b, 4, 12, 5, 13, 6, 14, 7, 15), two));
    }
    if (j < rows) {
        const v128_t a = wasm_v128_load(src[j] + i), one = wasm_v128_load16_splat(by + j);
        *lo = wasm_i32x4_add(*lo, wasm_i32x4_extmul_low_i16x8(a, one));
        *hi = wasm_i32x4_add(*hi, wasm_i32x4_extmul_high_i16x8(a, one));
    }
}

// Eight of 8 bits, as numbers of 16. `dither`: what is added to those from `i` on before the last bits go.
static av_always_inline v128_t scale_down_8(const int16_t *by, int rows, const int16_t *const *src, int i, v128_t dither) {
    v128_t lo = wasm_i32x4_shl(wasm_u32x4_extend_low_u16x8(dither), 12), hi = wasm_i32x4_shl(wasm_u32x4_extend_high_u16x8(dither), 12);
    scale_down(by, rows, src, i, &lo, &hi);
    return wasm_i16x8_narrow_i32x4(wasm_i32x4_shr(lo, 19), wasm_i32x4_shr(hi, 19));
}

// FFmpeg's row of eight for `dither` goes on and on. This has it twice, to be read from anywhere in the first.
typedef struct scale_dither {
    uint8_t of[16];
} scale_dither_t;

static av_always_inline scale_dither_t scale_dither(const uint8_t *dither) {
    scale_dither_t d;
    memcpy(d.of, dither, 8);
    memcpy(d.of + 8, dither, 8);
    return d;
}

static av_always_inline v128_t scale_dither_at(const scale_dither_t *d, int i) {
    return wasm_u16x8_load8x8(d->of + (i & 7));
}

static void scale_plane_8(const int16_t *by, int rows, const int16_t **src, uint8_t *dst, int w, const uint8_t *dither, int offset) {
    const scale_dither_t d = scale_dither(dither);
    for (int i = 0; i < w; i = scale_next(i, 16, w)) {
        const v128_t now = scale_dither_at(&d, i + offset);
        wasm_v128_store(dst + i, wasm_u8x16_narrow_i16x8(scale_down_8(by, rows, src, i, now), scale_down_8(by, rows, src, i + 8, now)));
    }
}

static void scale_plane1_8(const int16_t *src, uint8_t *dst, int w, const uint8_t *dither, int offset) {
    const scale_dither_t d = scale_dither(dither);
    for (int i = 0; i < w; i = scale_next(i, 16, w)) {
        const v128_t now = scale_dither_at(&d, i + offset);
        const v128_t a = wasm_i16x8_shr(wasm_i16x8_add_sat(wasm_v128_load(src + i), now), 7), b = wasm_i16x8_shr(wasm_i16x8_add_sat(wasm_v128_load(src + i + 8), now), 7);
        wasm_v128_store(dst + i, wasm_u8x16_narrow_i16x8(a, b));
    }
}

static void scale_colours_8(enum AVPixelFormat format, const uint8_t *dither, const int16_t *by, int rows, const int16_t **u, const int16_t **v, uint8_t *dst, int w) {
    const scale_dither_t d = scale_dither(dither);
    const int turned = isSwappedChroma(format);
    for (int i = 0; i < w; i = scale_next(i, 8, w)) {
        const v128_t a = scale_down_8(by, rows, u, i, scale_dither_at(&d, i)), b = scale_down_8(by, rows, v, i, scale_dither_at(&d, i + 3));
        const v128_t all = turned ? wasm_u8x16_narrow_i16x8(b, a) : wasm_u8x16_narrow_i16x8(a, b);
        wasm_v128_store(dst + 2 * i, wasm_i8x16_shuffle(all, all, 0, 8, 1, 9, 2, 10, 3, 11, 4, 12, 5, 13, 6, 14, 7, 15));
    }
}

// Eight of `bits` bits, `up` bits further up in their 16.
static av_always_inline v128_t scale_down_deep(const int16_t *by, int rows, const int16_t *const *src, int i, int bits, int up) {
    const int shift = 27 - bits;
    v128_t lo = wasm_i32x4_splat(1 << (shift - 1)), hi = lo;
    scale_down(by, rows, src, i, &lo, &hi);
    const v128_t all = wasm_u16x8_narrow_i32x4(wasm_i32x4_shr(lo, shift), wasm_i32x4_shr(hi, shift));
    return wasm_i16x8_shl(wasm_u16x8_min(all, wasm_i16x8_splat((1 << bits) - 1)), up);
}

#define SCALE_DEEP(name, bits, up)                                                                                                             \
    static void scale_plane_##name(const int16_t *by, int rows, const int16_t **src, uint8_t *dst, int w, const uint8_t *dither, int offset) { \
        (void)dither;                                                                                                                          \
        (void)offset;                                                                                                                          \
        for (int i = 0; i < w; i = scale_next(i, 8, w)) {                                                                                      \
            wasm_v128_store((uint16_t *)dst + i, scale_down_deep(by, rows, src, i, bits, up));                                                 \
        }                                                                                                                                      \
    }                                                                                                                                          \
    static void scale_plane1_##name(const int16_t *src, uint8_t *dst, int w, const uint8_t *dither, int offset) {                              \
        (void)dither;                                                                                                                          \
        (void)offset;                                                                                                                          \
        for (int i = 0; i < w; i = scale_next(i, 8, w)) {                                                                                      \
            const v128_t v = wasm_i16x8_shr(wasm_i16x8_add_sat(wasm_v128_load(src + i), wasm_i16x8_splat(1 << (14 - bits))), 15 - bits);       \
            wasm_v128_store((uint16_t *)dst + i, wasm_i16x8_shl(wasm_i16x8_max(v, wasm_i32x4_const_splat(0)), up));                            \
        }                                                                                                                                      \
    }
SCALE_DEEP(9, 9, 0)
SCALE_DEEP(10, 10, 0)
SCALE_DEEP(12, 12, 0)
SCALE_DEEP(14, 14, 0)
SCALE_DEEP(p010, 10, 6)
SCALE_DEEP(p012, 12, 4)

#define SCALE_COLOURS_DEEP(name, bits, up)                                                                                                                                                      \
    static void scale_colours_##name(enum AVPixelFormat format, const uint8_t *dither, const int16_t *by, int rows, const int16_t **u, const int16_t **v, uint8_t *dst, int w) {                \
        (void)format;                                                                                                                                                                           \
        (void)dither;                                                                                                                                                                           \
        for (int i = 0; i < w; i = scale_next(i, 8, w)) {                                                                                                                                       \
            const v128_t a = scale_down_deep(by, rows, u, i, bits, up), b = scale_down_deep(by, rows, v, i, bits, up);                                                                          \
            wasm_v128_store((uint16_t *)dst + 2 * i, wasm_i16x8_shuffle(a, b, 0, 8, 1, 9, 2, 10, 3, 11));                                                                                       \
            wasm_v128_store((uint16_t *)dst + 2 * i + 8, wasm_i16x8_shuffle(a, b, 4, 12, 5, 13, 6, 14, 7, 15));                                                                                 \
        }                                                                                                                                                                                       \
    }
SCALE_COLOURS_DEEP(p010, 10, 6)
SCALE_COLOURS_DEEP(p012, 12, 4)

// RGB given out: rows of light and of the two colours, `by` weights that are 1 << 12 together, become pixels.

typedef struct scale_rows {
    const int16_t *by, *by_colour; // NULL: it is one row, for sums of 19 bits only
    int rows, colour_rows;
    const int16_t *const *light, *const *u, *const *v, *const *alpha; // `alpha` may be NULL; what has 19 bits lies in 32
    int first;                                                        // what FFmpeg begins the sums of the light with
} scale_rows_t;

typedef struct scale_mix { // what light and the two colours count in the first, the second and the third part of a pixel
    v128_t less, light, more, outer[2], inner[2];
} scale_mix_t;

// `turned`: blue comes first, for which the two colours change places as well.
static av_always_inline scale_mix_t scale_mix(const SwsInternal *c, int turned, int less, int more) {
    const v128_t v = wasm_i32x4_splat(c->yuv2rgb_v2r_coeff), v_inner = wasm_i32x4_splat(c->yuv2rgb_v2g_coeff);
    const v128_t u = wasm_i32x4_splat(c->yuv2rgb_u2b_coeff), u_inner = wasm_i32x4_splat(c->yuv2rgb_u2g_coeff);
    scale_mix_t m;
    m.less = wasm_i32x4_splat(c->yuv2rgb_y_offset + less);
    m.light = wasm_i32x4_splat(c->yuv2rgb_y_coeff);
    m.more = wasm_i32x4_splat(more);
    m.outer[0] = turned ? u : v;
    m.outer[1] = turned ? v : u;
    m.inner[0] = turned ? u_inner : v_inner;
    m.inner[1] = turned ? v_inner : u_inner;
    return m;
}

// Eight pixels, `to` for each of their parts, still with the bits that FFmpeg cuts off in the end.
static av_always_inline void scale_mix_eight(const scale_mix_t *m, const v128_t light[2], const v128_t first[2], const v128_t last[2], v128_t to[3][2]) {
    for (int k = 0; k < 2; k++) {
        const v128_t l = wasm_i32x4_add(wasm_i32x4_mul(wasm_i32x4_sub(light[k], m->less), m->light), m->more);
        to[0][k] = wasm_i32x4_add(l, wasm_i32x4_mul(first[k], m->outer[0]));
        to[1][k] = wasm_i32x4_add(l, wasm_i32x4_add(wasm_i32x4_mul(first[k], m->inner[0]), wasm_i32x4_mul(last[k], m->inner[1])));
        to[2][k] = wasm_i32x4_add(l, wasm_i32x4_mul(last[k], m->outer[1]));
    }
}

static av_always_inline v128_t scale_cut(const v128_t of[2], int shift) {
    return wasm_i16x8_narrow_i32x4(wasm_i32x4_shr(of[0], shift), wasm_i32x4_shr(of[1], shift));
}

static av_always_inline void scale_down_15(const int16_t *by, int rows, const int16_t *const *src, int i, int first, v128_t to[2]) {
    v128_t lo = wasm_i32x4_splat(first), hi = lo;
    scale_down(by, rows, src, i, &lo, &hi);
    to[0] = wasm_i32x4_shr(lo, 10);
    to[1] = wasm_i32x4_shr(hi, 10);
}

static void scale_give_8(const SwsInternal *c, const scale_rows_t *r, uint8_t *dst, int w) {
    const enum AVPixelFormat format = c->opts.dst_format;
    const int turned = format == AV_PIX_FMT_BGR24 || format == AV_PIX_FMT_BGRA, step = format == AV_PIX_FMT_RGB24 || format == AV_PIX_FMT_BGR24 ? 3 : 4;
    const scale_mix_t m = scale_mix(c, turned, 0, 1 << 21);
    for (int i = 0; i < w; i = scale_next(i, 8, w)) {
        v128_t light[2], first[2], last[2], to[3][2], alpha = wasm_i16x8_const_splat(255);
        scale_down_15(r->by, r->rows, r->light, i, r->first, light);
        scale_down_15(r->by_colour, r->colour_rows, turned ? r->u : r->v, i, r->first - (128 << 19), first);
        scale_down_15(r->by_colour, r->colour_rows, turned ? r->v : r->u, i, r->first - (128 << 19), last);
        scale_mix_eight(&m, light, first, last, to);
        if (r->alpha != NULL) {
            v128_t sum[2] = {wasm_i32x4_const_splat(1 << 18), wasm_i32x4_const_splat(1 << 18)};
            scale_down(r->by, r->rows, r->alpha, i, &sum[0], &sum[1]);
            const v128_t all = scale_cut(sum, 19); // FFmpeg takes only those with this bit for too much or too little
            const v128_t fits = wasm_i16x8_eq(wasm_v128_and(all, wasm_i16x8_const_splat(256)), wasm_i16x8_const_splat(0));
            alpha = wasm_v128_bitselect(wasm_v128_and(all, alpha), all, fits);
        }
        const v128_t a = wasm_u8x16_narrow_i16x8(scale_cut(to[0], 22), scale_cut(to[1], 22)), b = wasm_u8x16_narrow_i16x8(scale_cut(to[2], 22), alpha);
        uint8_t *at = dst + (ptrdiff_t)i * step;
        if (step == 4) {
            wasm_v128_store(at, wasm_i8x16_shuffle(a, b, 0, 8, 16, 24, 1, 9, 17, 25, 2, 10, 18, 26, 3, 11, 19, 27));
            wasm_v128_store(at + 16, wasm_i8x16_shuffle(a, b, 4, 12, 20, 28, 5, 13, 21, 29, 6, 14, 22, 30, 7, 15, 23, 31));
        } else {
            wasm_v128_store(at, wasm_i8x16_shuffle(a, b, 0, 8, 16, 1, 9, 17, 2, 10, 18, 3, 11, 19, 4, 12, 20, 5));
            wasm_v128_store64_lane(at + 16, wasm_i8x16_shuffle(a, b, 13, 21, 6, 14, 22, 7, 15, 23, 0, 0, 0, 0, 0, 0, 0, 0), 0);
        }
    }
}

// Four sums of 19 bits, 14 of their bits less.
static av_always_inline v128_t scale_down_19(const int16_t *by, int rows, const int16_t *const *src, int i, int first) {
    if (by == NULL) {
        return wasm_i32x4_shr(wasm_i32x4_add(wasm_v128_load((const int32_t *)src[0] + i), wasm_i32x4_splat(first / 4096)), 2);
    }
    v128_t sum = wasm_i32x4_splat(first);
    for (int j = 0; j < rows; j++) {
        sum = wasm_i32x4_add(sum, wasm_i32x4_mul(wasm_v128_load((const int32_t *)src[j] + i), wasm_i32x4_splat(by[j])));
    }
    return wasm_i32x4_shr(sum, 14);
}

static void scale_give_16(const SwsInternal *c, const scale_rows_t *r, uint8_t *dst, int w) {
    const int turned = c->opts.dst_format == AV_PIX_FMT_BGRA64LE, full = (c->opts.flags & SWS_FULL_CHR_H_INT) != 0;
    const scale_mix_t m = scale_mix(c, turned, r->first >> 14, (1 << 13) - (1 << 29));
    const int16_t *const *one = turned ? r->u : r->v, *const *other = turned ? r->v : r->u;
    const int n = full ? w : FFALIGN(w, 2); // two pixels with one colour are always made together
    for (int i = 0; i < n; i = scale_next(i, 8, n)) {
        const int at = full ? i : i / 2;
        v128_t light[2], first[2], last[2], to[3][2];
        for (int k = 0; k < 2; k++) {
            light[k] = scale_down_19(r->by, r->rows, r->light, i + 4 * k, r->first);
        }
        for (int k = 0; k <= full; k++) {
            first[k] = scale_down_19(r->by_colour, r->colour_rows, one, at + 4 * k, -(128 << 23));
            last[k] = scale_down_19(r->by_colour, r->colour_rows, other, at + 4 * k, -(128 << 23));
        }
        if (!full) {
            first[1] = wasm_i32x4_shuffle(first[0], first[0], 2, 2, 3, 3);
            first[0] = wasm_i32x4_shuffle(first[0], first[0], 0, 0, 1, 1);
            last[1] = wasm_i32x4_shuffle(last[0], last[0], 2, 2, 3, 3);
            last[0] = wasm_i32x4_shuffle(last[0], last[0], 0, 0, 1, 1);
        }
        scale_mix_eight(&m, light, first, last, to);
        const v128_t less = wasm_i16x8_const_splat(-32768), all = wasm_i32x4_const_splat(-1);
        const v128_t x = wasm_v128_xor(scale_cut(to[0], 14), less), y = wasm_v128_xor(scale_cut(to[1], 14), less), z = wasm_v128_xor(scale_cut(to[2], 14), less);
        const v128_t two = wasm_i16x8_shuffle(x, y, 0, 8, 1, 9, 2, 10, 3, 11), rest = wasm_i16x8_shuffle(z, all, 0, 8, 1, 9, 2, 10, 3, 11);
        const v128_t two_more = wasm_i16x8_shuffle(x, y, 4, 12, 5, 13, 6, 14, 7, 15), rest_more = wasm_i16x8_shuffle(z, all, 4, 12, 5, 13, 6, 14, 7, 15);
        uint8_t *pixel = dst + 8 * (ptrdiff_t)i;
        wasm_v128_store(pixel, wasm_i32x4_shuffle(two, rest, 0, 4, 1, 5));
        wasm_v128_store(pixel + 16, wasm_i32x4_shuffle(two, rest, 2, 6, 3, 7));
        wasm_v128_store(pixel + 32, wasm_i32x4_shuffle(two_more, rest_more, 0, 4, 1, 5));
        wasm_v128_store(pixel + 48, wasm_i32x4_shuffle(two_more, rest_more, 2, 6, 3, 7));
    }
}

// FFmpeg has functions of their own for one row and for two. They leave out the rounding that `first` is there for.
#define SCALE_GIVE(bits, only, of_many)                                                                                                                                                                         \
    static void scale_give_##bits##_1(SwsInternal *c, const int16_t *light, const int16_t *u[2], const int16_t *v[2], const int16_t *alpha, uint8_t *dst, int w, int second, int y) {                           \
        (void)y;                                                                                                                                                                                                \
        const int16_t one = 4096, by[2] = {4096 - second, second};                                                                                                                                              \
        const scale_rows_t r = {only ? &one : NULL, only || second != 0 ? by : NULL, 1, second != 0 ? 2 : 1, &light, u, v, alpha != NULL ? &alpha : NULL, 0};                                                   \
        scale_give_##bits(c, &r, dst, w);                                                                                                                                                                       \
    }                                                                                                                                                                                                           \
    static void scale_give_##bits##_2(SwsInternal *c, const int16_t *light[2], const int16_t *u[2], const int16_t *v[2], const int16_t *alpha[2], uint8_t *dst, int w, int second, int second_colour, int y) {  \
        (void)y;                                                                                                                                                                                                \
        const int16_t by[2] = {4096 - second, second}, by_colour[2] = {4096 - second_colour, second_colour};                                                                                                    \
        const scale_rows_t r = {by, by_colour, 2, 2, light, u, v, alpha, 0};                                                                                                                                    \
        scale_give_##bits(c, &r, dst, w);                                                                                                                                                                       \
    }                                                                                                                                                                                                           \
    static void scale_give_##bits##_x(SwsInternal *c, const int16_t *by, const int16_t **light, int rows, const int16_t *by_colour, const int16_t **u, const int16_t **v, int colour_rows,                      \
                                      const int16_t **alpha, uint8_t *dst, int w, int y) {                                                                                                                      \
        (void)y;                                                                                                                                                                                                \
        const scale_rows_t r = {by, by_colour, rows, colour_rows, light, u, v, alpha, of_many};                                                                                                                 \
        scale_give_##bits(c, &r, dst, w);                                                                                                                                                                       \
    }
SCALE_GIVE(8, 1, 1 << 9)
SCALE_GIVE(16, 0, -0x40000000)

// HDR as plain colours, by FFmpeg's table of what becomes of 65 x 65 x 65 colours. One between them is made of the four corners
// of the tetrahedron around it: the way from the corner before it (all three parts rounded down) to the one behind goes along
// the axis on which the colour is farthest first, and along the one on which it is nearest last.
#define SCALE_R (int)sizeof(v3u16_t) // from an entry to the next one of each axis, in bytes
#define SCALE_G (SCALE_R * INPUT_LUT_SIZE)
#define SCALE_B (SCALE_G * INPUT_LUT_SIZE)
#define SCALE_REST (16 - INPUT_LUT_BITS) // bits of a part that say where it lies between two entries

// `scale_colour` takes eight bytes at each corner, and an entry has six. So behind the last one two more have to be there.
_Static_assert(offsetof(SwsLut3D, input) + sizeof(((SwsLut3D *)0)->input) + 8 - sizeof(v3u16_t) <= sizeof(SwsLut3D), "a colour is read behind the tables");

static av_always_inline v128_t scale_colour(const uint8_t *before, const uint8_t *first, const uint8_t *second, v128_t by, v128_t by_more) {
    const v128_t less = wasm_i16x8_const_splat(-32768); // SIMD multiplies signed numbers only
    const v128_t a = wasm_i16x8_shuffle(wasm_v128_load64_zero(before), wasm_v128_load64_zero(first), 0, 8, 1, 9, 2, 10, 3, 11);
    const v128_t b = wasm_i16x8_shuffle(wasm_v128_load64_zero(second), wasm_v128_load64_zero(before + SCALE_R + SCALE_G + SCALE_B), 0, 8, 1, 9, 2, 10, 3, 11);
    const v128_t sum = wasm_i32x4_add(wasm_i32x4_dot_i16x8(wasm_v128_xor(a, less), by), wasm_i32x4_dot_i16x8(wasm_v128_xor(b, less), by_more));
    return wasm_u32x4_shr(wasm_i32x4_add(sum, wasm_i32x4_const_splat(32768 << SCALE_REST)), SCALE_REST);
}

// Four pixels of RGBA with 16 bits each.
static av_always_inline void scale_colours_four(const uint8_t *table, const uint8_t *in, uint8_t *out) {
    const v128_t a = wasm_v128_load(in), b = wasm_v128_load(in + 16);
    const v128_t rg = wasm_i32x4_shuffle(a, b, 0, 2, 4, 6), ba = wasm_i32x4_shuffle(a, b, 1, 3, 5, 7);
    const v128_t before = wasm_i32x4_add(wasm_i32x4_dot_i16x8(wasm_u16x8_shr(rg, SCALE_REST), wasm_i32x4_const_splat(SCALE_G << 16 | SCALE_R)),
                                         wasm_i32x4_dot_i16x8(wasm_u16x8_shr(ba, SCALE_REST), wasm_i32x4_const_splat(SCALE_B)));
    // How far each part is on its axis, above the step along that, so that they are sorted together.
    const v128_t far = wasm_i32x4_const_splat(((1 << SCALE_REST) - 1) << 16), step = wasm_i32x4_const_splat(0xffff);
    const v128_t r = wasm_v128_or(wasm_v128_and(wasm_i32x4_shl(rg, 16), far), wasm_i32x4_const_splat(SCALE_R));
    const v128_t g = wasm_v128_or(wasm_v128_and(rg, far), wasm_i32x4_const_splat(SCALE_G));
    const v128_t bl = wasm_v128_or(wasm_v128_and(wasm_i32x4_shl(ba, 16), far), wasm_i32x4_const_splat(SCALE_B));
    const v128_t most = wasm_i32x4_max(wasm_i32x4_max(r, g), bl), least = wasm_i32x4_min(wasm_i32x4_min(r, g), bl);
    const v128_t x = wasm_v128_and(most, far), z = wasm_v128_and(least, far);
    const v128_t y = wasm_v128_and(wasm_i32x4_sub(wasm_i32x4_sub(wasm_i32x4_add(wasm_i32x4_add(r, g), bl), most), least), far);
    const v128_t first = wasm_i32x4_add(before, wasm_v128_and(most, step));
    const v128_t second = wasm_i32x4_add(before, wasm_i32x4_sub(wasm_i32x4_const_splat(SCALE_R + SCALE_G + SCALE_B), wasm_v128_and(least, step)));
    const v128_t by = wasm_v128_or(wasm_i32x4_sub(x, y), wasm_i32x4_sub(wasm_i32x4_const_splat(1 << SCALE_REST), wasm_u32x4_shr(x, 16)));
    const v128_t by_more = wasm_v128_or(z, wasm_u32x4_shr(wasm_i32x4_sub(y, z), 16));
#define SCALE_COLOUR(k)                                                                                                                                \
    scale_colour(table + wasm_i32x4_extract_lane(before, k), table + wasm_i32x4_extract_lane(first, k), table + wasm_i32x4_extract_lane(second, k),    \
                 wasm_i32x4_shuffle(by, by, k, k, k, k), wasm_i32x4_shuffle(by_more, by_more, k, k, k, k))
    const v128_t alpha = wasm_i64x2_const_splat((int64_t)0xffff000000000000);
    wasm_v128_store(out, wasm_v128_bitselect(a, wasm_u16x8_narrow_i32x4(SCALE_COLOUR(0), SCALE_COLOUR(1)), alpha));
    wasm_v128_store(out + 16, wasm_v128_bitselect(b, wasm_u16x8_narrow_i32x4(SCALE_COLOUR(2), SCALE_COLOUR(3)), alpha));
#undef SCALE_COLOUR
}

// 0: not made, since the table is one for each picture (`dynamic`).
static int scale_colours_quickly(const SwsLut3D *lut, const uint8_t *in, int in_stride, uint8_t *out, int out_stride, int w, int h) {
    if (lut->dynamic) {
        return 0;
    }
    const uint8_t *table = (const uint8_t *)lut->input;
    for (; h > 0; h--, in += in_stride, out += out_stride) {
        int x = 0;
        for (; x + 4 <= w; x += 4) {
            scale_colours_four(table, in + 8 * x, out + 8 * x);
        }
        if (x < w) {
            uint8_t rest[32] = {0};
            memcpy(rest, in + 8 * x, 8 * (w - x));
            scale_colours_four(table, rest, rest);
            memcpy(out + 8 * x, rest, 8 * (w - x));
        }
    }
    return 1;
}

static void scale_planes_quickly(SwsInternal *c) {
    const enum AVPixelFormat to = c->opts.dst_format;
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(to);
    const int bits = d->comp[0].depth, up = isDataInHighBits(to), both = isSemiPlanarYUV(to);
    if (isBE(to) || (d->flags & AV_PIX_FMT_FLAG_FLOAT) || bits >= 16) {
        return;
    }
    if (bits <= 8) {
        c->yuv2planeX = scale_plane_8;
        c->yuv2plane1 = scale_plane1_8;
        c->yuv2nv12cX = both ? scale_colours_8 : c->yuv2nv12cX;
    } else if (up && both) {
        c->yuv2planeX = bits == 10 ? scale_plane_p010 : scale_plane_p012;
        c->yuv2plane1 = bits == 10 ? scale_plane1_p010 : scale_plane1_p012;
        c->yuv2nv12cX = bits == 10 ? scale_colours_p010 : scale_colours_p012;
    } else if (!up) {
        c->yuv2planeX = bits == 9 ? scale_plane_9 : bits == 10 ? scale_plane_10 : bits == 12 ? scale_plane_12 : scale_plane_14;
        c->yuv2plane1 = bits == 9 ? scale_plane1_9 : bits == 10 ? scale_plane1_10 : bits == 12 ? scale_plane1_12 : scale_plane1_14;
    }
}

static void scale_rgb_quickly(SwsInternal *c) {
#define SCALE_TAKEN(name)                                                             \
    c->lumToYV12 = scale_light_##name;                                                \
    c->chrToYV12 = c->chrSrcHSubSample ? scale_both_half_##name : scale_both_##name;  \
    break
    switch (c->opts.src_format) {
    case AV_PIX_FMT_RGB24:
        SCALE_TAKEN(rgb24);
    case AV_PIX_FMT_BGR24:
        SCALE_TAKEN(bgr24);
    case AV_PIX_FMT_RGBA:
        SCALE_TAKEN(rgba);
    case AV_PIX_FMT_BGRA:
        SCALE_TAKEN(bgra);
    case AV_PIX_FMT_RGBA64LE:
        SCALE_TAKEN(rgba64);
    case AV_PIX_FMT_BGRA64LE:
        SCALE_TAKEN(bgra64);
    default:
        break;
    }
#undef SCALE_TAKEN
    switch (c->opts.dst_format) {
    case AV_PIX_FMT_RGB24:
    case AV_PIX_FMT_BGR24:
    case AV_PIX_FMT_RGBA:
    case AV_PIX_FMT_BGRA:
        if (c->opts.flags & SWS_FULL_CHR_H_INT) { // else they come out of tables
            c->yuv2packed1 = scale_give_8_1;
            c->yuv2packed2 = scale_give_8_2;
            c->yuv2packedX = scale_give_8_x;
        }
        break;
    case AV_PIX_FMT_RGBA64LE:
    case AV_PIX_FMT_BGRA64LE:
        if (!c->needAlpha) {
            // With a colour for each pixel, made of two rows, FFmpeg's own loses the sign of the colours (8.1.4), and stays.
            if (!(c->opts.flags & SWS_FULL_CHR_H_INT) || c->vChrFilterSize != 2) {
                c->yuv2packed1 = scale_give_16_1;
            }
            c->yuv2packed2 = scale_give_16_2;
            c->yuv2packedX = scale_give_16_x;
        }
        break;
    default:
        break;
    }
}

// Puts these in the place of FFmpeg's in a scaler that was just made. What has none here stays as it is.
static void scale_quickly(SwsInternal *c) {
    if (FFMIN(c->opts.src_w, c->opts.dst_w) < SCALE_LEAST || FFMIN(c->chrSrcW, c->chrDstW) < SCALE_LEAST) {
        return;
    }
    const int fine = c->dstBpc > 14;
    void (*const across)(SwsInternal *, int16_t *, int, const uint8_t *, const int16_t *, const int32_t *, int) =
        c->srcBpc == 8 ? (fine ? scale_across_8to19 : scale_across_8to15) : (fine ? scale_across_16to19 : scale_across_16to15);
    if (scale_fits_across(&c->hLumFilter, c->hLumFilterPos, &c->hLumFilterSize, c->opts.dst_w, c->opts.src_w)) {
        c->hyScale = across;
    }
    if (scale_fits_across(&c->hChrFilter, c->hChrFilterPos, &c->hChrFilterSize, c->chrDstW, c->chrSrcW)) {
        c->hcScale = across;
    }
    scale_planes_quickly(c);
    scale_rgb_quickly(c);
}
#else
static void scale_quickly(SwsInternal *c) {
    (void)c;
}

static int scale_colours_quickly(const SwsLut3D *lut, const uint8_t *in, int in_stride, uint8_t *out, int out_stride, int w, int h) {
    (void)lut, (void)in, (void)in_stride, (void)out, (void)out_stride, (void)w, (void)h;
    return 0;
}
#endif
