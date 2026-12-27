// A frame of which only a piece is seen, as large as all of it: a filter of our own, `view`, included once by
// pion_ffmpeg_web.c. It makes that piece straight from the picture of the file, whose pixels it takes where they fall.
// FFmpeg's `crop` and `pad` cut and place by whole pixels, two at once where there are colours, so that a slow zoom goes in
// steps; its `perspective` knows what lies between them, and takes thirty times as long. For the same reason it makes the frames
// of a picture in the picture that is on its way, which lies wherever it has to in them (`on`).
//
// What `w` to `tent` are, says `shapeFilters` in web/src/edit.js; web/src/card.js does the same on the graphics card.

#include <math.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

#include "libavfilter/filters.h"
#include "libavfilter/formats.h"
#include "libavfilter/video.h"

#define VIEW_ONE (1 << 14) // what the weights of a pixel come to
#define VIEW_LEAST 0.05    // of the frame, at the least
#define VIEW_AROUND 8      // pixels: see `view_way`

// The piece of the frame, as `viewAt` in web/src/zoom.js says it. A tilted part is made as a larger box, which `rotate` turns
// by `angle` afterwards, and out of whose middle it cuts the frame of `framew` x `frameh`.
typedef struct seen {
    double x, y, width;
    double angle;
    int framew, frameh;
} seen_t;

#define OWN_OPTION(of, name, field, type, kind, value, least, most)                                                             \
    { name, NULL, offsetof(of, field), type, {.kind = value}, least, most, AV_OPT_FLAG_FILTERING_PARAM | AV_OPT_FLAG_VIDEO_PARAM, NULL }
#define SEEN_OPTIONS(of)                                                                                                        \
    OWN_OPTION(of, "seenx", seen.x, AV_OPT_TYPE_DOUBLE, dbl, 0, 0, 1),                                                          \
        OWN_OPTION(of, "seeny", seen.y, AV_OPT_TYPE_DOUBLE, dbl, 0, 0, 1),                                                      \
        OWN_OPTION(of, "seen", seen.width, AV_OPT_TYPE_DOUBLE, dbl, 1, VIEW_LEAST, 1),                                          \
        OWN_OPTION(of, "angle", seen.angle, AV_OPT_TYPE_DOUBLE, dbl, 0, -7, 7),                                                 \
        OWN_OPTION(of, "framew", seen.framew, AV_OPT_TYPE_INT, i64, 0, 0, 65536),                                               \
        OWN_OPTION(of, "frameh", seen.frameh, AV_OPT_TYPE_INT, i64, 0, 0, 65536)

#define RECT_OPTIONS(of, name, field)                                                                                           \
    OWN_OPTION(of, name "x", field.x, AV_OPT_TYPE_DOUBLE, dbl, 0, -1e9, 1e9),                                                   \
        OWN_OPTION(of, name "y", field.y, AV_OPT_TYPE_DOUBLE, dbl, 0, -1e9, 1e9),                                               \
        OWN_OPTION(of, name "w", field.width, AV_OPT_TYPE_DOUBLE, dbl, 0, 0, 1e9),                                              \
        OWN_OPTION(of, name "h", field.height, AV_OPT_TYPE_DOUBLE, dbl, 0, 0, 1e9)

// Where in the box of `w` x `h` pixels the piece begins, in shares of that; so it is as wide and as high in there.
static void seen_from(const seen_t *s, int w, int h, double *x, double *y) {
    *x = s->x;
    *y = s->y;
    if (s->angle != 0) {
        // Its middle is where `rotate` takes that of the frame from.
        const double across = (s->x + s->width / 2 - 0.5) * s->framew, down = (s->y + s->width / 2 - 0.5) * s->frameh;
        *x = 0.5 + (cos(s->angle) * across + sin(s->angle) * down) / w - s->width / 2;
        *y = 0.5 + (cos(s->angle) * down - sin(s->angle) * across) / h - s->width / 2;
    }
}

// How much of each of `count` pixels lies between `from` and `until`, of 256.
static void seen_cover(int16_t *much, int count, double from, double until) {
    for (int i = 0; i < count; i++) {
        much[i] = (int16_t)lrint(256 * av_clipd(FFMIN(i + 1, until) - FFMAX(i, from), 0, 1));
    }
}

typedef struct rect {
    double x, y, width, height;
} rect_t;

// What the pixels of the result are made of along one of its sides: each out of `taps` of the picture from `first` on, some of
// which may lie outside, by its `weight`s; and `much` of it is the picture, of 256.
typedef struct line {
    int count;
    int taps, most;
    int *first;
    int16_t *weight;
    int16_t *much;
    int from, until; // those that have anything of the picture; of the others nothing is known
} line_t;

typedef struct view {
    const AVClass *class;
    int w, h;
    int left, top, across, down; // where the picture is in the frame when all of that is seen
    int tent;
    int beyond; // `behind` cuts it off at its edges, once its colours are those of the result: see `view_around`
    seen_t seen;
    rect_t on;   // if not empty: the frame is that of a picture in the picture, and only these pixels of it are needed
    rect_t from; // and all of it shows this of the picture, in shares of that, of which `across` x `down` is then the least size
    int depth, into;          // bits
    line_t lines[2][2];       // of the light and of the colours, across and down
    const uint8_t **rows;     // of the picture, that go into one of the result
    int16_t *room, *tmp[3];   // one row of each plane once its height is that of the result; the first also for two at once
    int margin;               // so much of each lies before the picture, and behind it
} view_t;

// How much a pixel counts that lies `x` away, by the curve of `cubic`, two numbers, or by a tent.
static double view_curve(const double *cubic, double x) {
    x = fabs(x);
    if (cubic == NULL) {
        return FFMAX(0, 1 - x);
    }
    const double b = cubic[0], c = cubic[1];
    if (x < 1) {
        return (6 - 2 * b + x * x * (12 * b + 6 * c - 18 + x * (12 - 9 * b - 6 * c))) / 6;
    }
    return x < 2 ? (8 * b + 24 * c + x * (-12 * b - 48 * c + x * (6 * b + 30 * c - x * (b + 6 * c)))) / 6 : 0;
}

// How many pixels go into one of the result, when each of that is `wide` of them.
static int view_taps(double wide, int tent, int is_across) {
    const int n = (int)ceil((tent ? 2 : 4) * FFMAX(1, wide));
    return !is_across ? FFALIGN(n, 2) : n <= 4 ? 4 : FFALIGN(n, 8); // as they are taken at once
}

// The pixels of `l` that have anything of the picture, as `much` says, from those of its `size` that lie around `at`, for each one
// further `step` more. `cubic`: see `view_curve`.
static void view_weigh(line_t *l, const double *cubic, int is_across, int size, double at, double step) {
    const int reach = cubic == NULL ? 1 : 2; // how far the curve goes, to either side
    // No further than there is memory for, should a piece be larger than what was said before.
    const double wide = av_clipd(step, 1, l->most / (2. * reach)), beyond = reach * wide + 1;
    for (l->from = 0; l->from < l->count && l->much[l->from] == 0; l->from++) {
    }
    for (l->until = l->count; l->until > l->from && l->much[l->until - 1] == 0; l->until--) {
    }
    l->taps = view_taps(wide, cubic == NULL, is_across);
    for (int i = l->from; i < l->until; i++) {
        const double middle = av_clipd(at + step * i, -beyond, size + beyond); // further out all are the outermost one
        int16_t *weight = l->weight + (ptrdiff_t)i * l->taps;
        const int first = (int)floor(middle - reach * wide) + 1;
        double all = 0;
        for (int k = 0; k < l->taps; k++) {
            all += view_curve(cubic, (first + k - middle) / wide);
        }
        int rest = VIEW_ONE, largest = 0;
        for (int k = 0; k < l->taps; k++) {
            weight[k] = (int16_t)lrint(view_curve(cubic, (first + k - middle) / wide) / all * VIEW_ONE);
            rest -= weight[k];
            largest = weight[k] > weight[largest] ? k : largest;
        }
        weight[largest] = (int16_t)(weight[largest] + rest); // together they are one, or a plain colour would change
        l->first[i] = av_clip(first, -l->taps, size);
    }
}

// All of the pixels that have anything of what lies between `from` and `until`, and of some around them, of which nobody sees
// anything: what changes the colours of HDR and of other primaries behind this looks that far around each pixel, and black
// there would stain the edge. `sub`: how many pixels of the output each is.
static void view_around(line_t *l, double from, double until, int sub) {
    for (int i = 0; i < l->count; i++) {
        l->much[i] = (i + 1) * sub > from * sub - VIEW_AROUND && i * sub < until * sub + VIEW_AROUND ? 256 : 0;
    }
}

// `size` pixels of the picture lie on `across` of the `l->count` of the frame, from `left` on, all in those of one plane, which
// are `sub` of the output each; `begins`: the piece, in shares of the frame. `site`: how far into its pixel the middle of a value is.
static void view_line(line_t *l, const view_t *s, const double *cubic, int is_across, double begins, int size, double left, double across,
                      double site, int sub) {
    const double seen = s->seen.width;
    const double each = size / across;
    const double from = (left - begins * l->count) / seen, until = (left + across - begins * l->count) / seen;
    if (s->beyond) {
        view_around(l, from, until, sub);
    } else {
        seen_cover(l->much, l->count, from, until);
    }
    // FFmpeg's scaler takes each value for the middle of its pixel. For the colours, which lie further left, that is a little
    // off, and stays as little here, or they would be off by as many times more as all is larger.
    view_weigh(l, cubic, is_across, size, (begins * l->count - left) * each + seen * (each / 2 - 0.5 + site) - site, each * seen);
}

// The same for a picture in the picture: the frame shows `width` of the `size` pixels, all in shares of these, from `x` on. Of its own
// pixels, `sub` of the output each, those from `on` up to `until` are needed.
static void view_way(line_t *l, const double *cubic, int is_across, int size, double x, double width, double on, double until, int sub) {
    view_around(l, on / sub, until / sub, sub);
    const double step = width * size / l->count;
    view_weigh(l, cubic, is_across, size, x * size + step / 2 - 0.5, step); // the middle of each value as in FFmpeg's scaler
}

// Values `from` to `until` of a row in 14 bits, out of `taps` rows of the picture.
static void view_down(int16_t *out, const uint8_t *const *row, const int16_t *weight, int taps, int from, int until, int depth) {
    const int half = 1 << (depth - 1);
    int x = from;
#ifdef __wasm_simd128__
    if (depth == 8) {
        for (; x + 16 <= until; x += 16) {
            v128_t s0 = wasm_i32x4_splat(half), s1 = s0, s2 = s0, s3 = s0;
            for (int k = 0; k < taps; k += 2) {
                const v128_t w = wasm_v128_load32_splat(weight + k);
                const v128_t a = wasm_v128_load(row[k] + x), b = wasm_v128_load(row[k + 1] + x);
                const v128_t low = wasm_i8x16_shuffle(a, b, 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
                const v128_t high = wasm_i8x16_shuffle(a, b, 8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
                s0 = wasm_i32x4_add(s0, wasm_i32x4_dot_i16x8(wasm_u16x8_extend_low_u8x16(low), w));
                s1 = wasm_i32x4_add(s1, wasm_i32x4_dot_i16x8(wasm_u16x8_extend_high_u8x16(low), w));
                s2 = wasm_i32x4_add(s2, wasm_i32x4_dot_i16x8(wasm_u16x8_extend_low_u8x16(high), w));
                s3 = wasm_i32x4_add(s3, wasm_i32x4_dot_i16x8(wasm_u16x8_extend_high_u8x16(high), w));
            }
            wasm_v128_store(out + x, wasm_i16x8_narrow_i32x4(wasm_i32x4_shr(s0, 8), wasm_i32x4_shr(s1, 8)));
            wasm_v128_store(out + x + 8, wasm_i16x8_narrow_i32x4(wasm_i32x4_shr(s2, 8), wasm_i32x4_shr(s3, 8)));
        }
    } else {
        for (; x + 8 <= until; x += 8) {
            v128_t s0 = wasm_i32x4_splat(half), s1 = s0;
            for (int k = 0; k < taps; k += 2) {
                const v128_t w = wasm_v128_load32_splat(weight + k);
                const v128_t a = wasm_v128_load(row[k] + 2 * x), b = wasm_v128_load(row[k + 1] + 2 * x);
                s0 = wasm_i32x4_add(s0, wasm_i32x4_dot_i16x8(wasm_i16x8_shuffle(a, b, 0, 8, 1, 9, 2, 10, 3, 11), w));
                s1 = wasm_i32x4_add(s1, wasm_i32x4_dot_i16x8(wasm_i16x8_shuffle(a, b, 4, 12, 5, 13, 6, 14, 7, 15), w));
            }
            wasm_v128_store(out + x, wasm_i16x8_narrow_i32x4(wasm_i32x4_shr(s0, depth), wasm_i32x4_shr(s1, depth)));
        }
    }
#endif
    for (; x < until; x++) {
        int sum = half;
        for (int k = 0; k < taps; k++) {
            sum += weight[k] * (depth == 8 ? row[k][x] : ((const uint16_t *)(const void *)row[k])[x]);
        }
        out[x] = av_clip_int16(sum >> depth);
    }
}

#ifdef __wasm_simd128__
// The sums of the two halves of `a`, and of those of `b`.
static v128_t view_pairs(v128_t a, v128_t b) {
    return wasm_i32x4_add(wasm_i32x4_shuffle(a, b, 0, 2, 4, 6), wasm_i32x4_shuffle(a, b, 1, 3, 5, 7));
}

// Four pixels of the result from number `i` on, not yet divided.
static v128_t view_four(const line_t *l, const int16_t *tmp, int i) {
    const int16_t *weight = l->weight + (ptrdiff_t)i * l->taps;
    const int *first = l->first + i;
    if (l->taps == 4) {
        const v128_t a = wasm_v128_load64_lane(tmp + first[1], wasm_v128_load64_zero(tmp + first[0]), 1);
        const v128_t b = wasm_v128_load64_lane(tmp + first[3], wasm_v128_load64_zero(tmp + first[2]), 1);
        return view_pairs(wasm_i32x4_dot_i16x8(a, wasm_v128_load(weight)), wasm_i32x4_dot_i16x8(b, wasm_v128_load(weight + 8)));
    }
    v128_t sum[4];
    for (int n = 0; n < 4; n++, weight += l->taps) {
        sum[n] = wasm_i32x4_dot_i16x8(wasm_v128_load(tmp + first[n]), wasm_v128_load(weight));
        for (int k = 8; k < l->taps; k += 8) {
            sum[n] = wasm_i32x4_add(sum[n], wasm_i32x4_dot_i16x8(wasm_v128_load(tmp + first[n] + k), wasm_v128_load(weight + k)));
        }
    }
    return view_pairs(view_pairs(sum[0], sum[1]), view_pairs(sum[2], sum[3]));
}
#endif

// The pixels of a row of the result that have anything of the picture, out of `tmp`, whose pixel 0 is that of the picture.
static void view_across(uint8_t *out, const line_t *l, const int16_t *tmp, int into) {
    const int by = 28 - into, half = 1 << (by - 1), most = (1 << into) - 1;
    uint16_t *deep = (uint16_t *)(void *)out;
    int i = l->from;
#ifdef __wasm_simd128__
    const v128_t halves = wasm_i32x4_splat(half);
    for (; i + 8 <= l->until; i += 8) {
        const v128_t a = wasm_i32x4_shr(wasm_i32x4_add(view_four(l, tmp, i), halves), by);
        const v128_t b = wasm_i32x4_shr(wasm_i32x4_add(view_four(l, tmp, i + 4), halves), by);
        const v128_t eight = wasm_i16x8_narrow_i32x4(a, b);
        if (into == 8) {
            wasm_v128_store64_lane(out + i, wasm_u8x16_narrow_i16x8(eight, eight), 0);
        } else {
            wasm_v128_store(deep + i, wasm_i16x8_min(wasm_i16x8_max(eight, wasm_i16x8_const_splat(0)), wasm_i16x8_splat((int16_t)most)));
        }
    }
#endif
    for (; i < l->until; i++) {
        const int16_t *weight = l->weight + (ptrdiff_t)i * l->taps;
        int sum = half;
        for (int k = 0; k < l->taps; k++) {
            sum += weight[k] * tmp[l->first[i] + k];
        }
        const int v = av_clip(sum >> by, 0, most);
        if (into == 8) {
            out[i] = (uint8_t)v;
        } else {
            deep[i] = (uint16_t)v;
        }
    }
}

// Pixels `from` to `until` of a row where the picture has `much` of them, of 256: the rest is as black as `black`.
static void view_black(uint8_t *out, const int16_t *much, int of_row, int from, int until, int into, int black) {
    uint16_t *deep = (uint16_t *)(void *)out;
    for (int i = from; i < until; i++) {
        const int is = much[i] * of_row; // of 65536
        if (is == 1 << 16) {
            continue;
        }
        const int v = into == 8 ? out[i] : deep[i];
        const int to = is == 0 ? black : black + (int)(((int64_t)(v - black) * is + (1 << 15)) >> 16);
        if (into == 8) {
            out[i] = (uint8_t)to;
        } else {
            deep[i] = (uint16_t)to;
        }
    }
}

static void view_blank(uint8_t *out, int from, int until, int into, int black) {
    if (into == 8) {
        memset(out + from, black, (size_t)(until - from));
        return;
    }
    for (int i = from; i < until; i++) {
        ((uint16_t *)(void *)out)[i] = (uint16_t)black;
    }
}

static void view_paint(view_t *s, AVFrame *out, const AVFrame *in, int colours) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(in->format);
    const line_t *across = &s->lines[colours][0], *down = &s->lines[colours][1];
    const int mixed = colours && av_pix_fmt_count_planes(in->format) == 2; // the two lie side by side
    const int columns = colours ? AV_CEIL_RSHIFT(in->width, desc->log2_chroma_w) : in->width;
    const int height = colours ? AV_CEIL_RSHIFT(in->height, desc->log2_chroma_h) : in->height;
    const int black = colours ? 1 << (s->into - 1) : in->color_range == AVCOL_RANGE_JPEG ? 0 : 16 << (s->into - 8);
    const int is_any = across->from < across->until;
    const int least = is_any ? across->first[across->from] : 0, most = is_any ? across->first[across->until - 1] + across->taps : 1;
    const int from = av_clip(least, 0, columns - 1), until = av_clip(most, from + 1, columns);
    for (int y = 0; y < down->count; y++) {
        const int of_row = is_any ? down->much[y] : 0;
        for (int p = colours; p <= 2 * colours; p++) {
            uint8_t *row = out->data[p] + (ptrdiff_t)y * out->linesize[p];
            if (of_row == 0) {
                view_blank(row, 0, across->count, s->into, black);
                continue;
            }
            if (!mixed || p == 1) {
                for (int k = 0; k < down->taps; k++) {
                    s->rows[k] = in->data[p] + (ptrdiff_t)av_clip(down->first[y] + k, 0, height - 1) * in->linesize[p];
                }
                view_down(s->tmp[mixed ? 0 : p], s->rows, down->weight + (ptrdiff_t)y * down->taps, down->taps, from << mixed, until << mixed, s->depth);
            }
            int16_t *tmp = s->tmp[p];
            for (int x = from; mixed && x < until; x++) {
                tmp[x] = s->tmp[0][2 * x + p - 1];
            }
            for (int x = least; x < from; x++) {
                tmp[x] = tmp[from];
            }
            for (int x = until; x < most; x++) {
                tmp[x] = tmp[until - 1];
            }
            view_across(row, across, tmp, s->into);
            view_blank(row, 0, across->from, s->into, black);
            view_blank(row, across->until, across->count, s->into, black);
            // Of the pixels between, only the first and the last can be less than whole, unless the row is.
            const int last = FFMAX(across->until - 1, across->from + 1);
            view_black(row, across->much, of_row, across->from, of_row == 256 ? across->from + 1 : across->until, s->into, black);
            view_black(row, across->much, of_row, of_row == 256 ? last : across->until, across->until, s->into, black);
        }
    }
}

static int view_frame(AVFilterLink *link, AVFrame *in) {
    AVFilterContext *ctx = link->dst;
    view_t *s = ctx->priv;
    AVFilterLink *outlink = ctx->outputs[0];
    AVFrame *out = ff_get_video_buffer(outlink, outlink->w, outlink->h);
    int rc = out == NULL ? AVERROR(ENOMEM) : av_frame_copy_props(out, in);
    if (rc < 0) {
        av_frame_free(&in);
        av_frame_free(&out);
        return rc;
    }
    out->sample_aspect_ratio = (AVRational){1, 1};
    const int is_way = s->on.width > 0;
    double x, y;
    seen_from(&s->seen, s->w, s->h, &x, &y);
    // Its edges show where bars lie beside it, and the light seam that the curve of `bicubic` leaves along each with them, once
    // that is some pixels wide: see `cubicOf` in edit.js.
    const double pixels = is_way ? sqrt(s->from.width * in->width / s->w * s->from.height * in->height / s->h)
                                 : s->seen.width * FFMAX(1, sqrt((double)in->width / s->across * in->height / s->down));
    const double soft = av_clipd(-log2(pixels), 0, 1);
    const double cubic[2] = {soft / 3, 0.6 + soft * (1. / 3 - 0.6)};
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(in->format);
    for (int c = 0; c < 2; c++) {
        const int halved = c && desc->log2_chroma_w > 0;
        const int width = c ? AV_CEIL_RSHIFT(in->width, desc->log2_chroma_w) : in->width;
        const int height = c ? AV_CEIL_RSHIFT(in->height, desc->log2_chroma_h) : in->height;
        const double *curve = s->tent ? NULL : cubic;
        if (is_way) {
            view_way(&s->lines[c][0], curve, 1, width, s->from.x, s->from.width, s->on.x, s->on.x + s->on.width, 1 + c);
            view_way(&s->lines[c][1], curve, 0, height, s->from.y, s->from.height, s->on.y, s->on.y + s->on.height, 1 + c);
        } else {
            view_line(&s->lines[c][0], s, curve, 1, x, width, s->left >> c, s->across >> c, halved ? 0.25 : 0.5, 1 + c);
            view_line(&s->lines[c][1], s, curve, 0, y, height, s->top >> c, s->down >> c, 0.5, 1 + c);
        }
        view_paint(s, out, in, c);
    }
    av_frame_free(&in);
    return ff_filter_frame(outlink, out);
}

static int view_config(AVFilterLink *out) {
    AVFilterContext *ctx = out->src;
    view_t *s = ctx->priv;
    const AVFilterLink *in = ctx->inputs[0];
    const int is_way = s->on.width > 0, is_within = s->across <= s->w - s->left && s->down <= s->h - s->top;
    if ((s->w | s->h) % 2 != 0 || (!is_way && ((s->left | s->top | s->across | s->down) % 2 != 0 || !is_within))) {
        return AVERROR(EINVAL);
    }
    out->w = s->w;
    out->h = s->h;
    out->sample_aspect_ratio = (AVRational){1, 1};
    s->depth = av_pix_fmt_desc_get(in->format)->comp[0].depth;
    s->into = av_pix_fmt_desc_get(out->format)->comp[0].depth;
    int rows = 0;
    for (int c = 0; c < 2; c++) {
        for (int i = 0; i < 2; i++) {
            line_t *l = &s->lines[c][i];
            // The colours of a picture may be as many as its pixels, and are then twice as many for each of the result.
            const double each = (c + 1) * (i == 0 ? (double)in->w / s->across : (double)in->h / s->down);
            l->count = (i == 0 ? s->w : s->h) >> c;
            l->most = view_taps(each, s->tent, i == 0);
            size_t weights = 0; // may be more than a size_t counts here, which has 32 bits
            l->first = av_malloc_array((size_t)l->count, sizeof(*l->first));
            l->weight = av_size_mult((size_t)l->count, (size_t)l->most, &weights) < 0 ? NULL : av_malloc_array(weights, sizeof(*l->weight));
            l->much = av_malloc_array((size_t)l->count, sizeof(*l->much));
            if (l->first == NULL || l->weight == NULL || l->much == NULL) {
                return AVERROR(ENOMEM);
            }
            rows = i == 0 ? rows : FFMAX(rows, l->most);
            s->margin = i == 0 ? FFMAX(s->margin, l->most + 16) : s->margin;
        }
    }
    const size_t each = (size_t)in->w + 2 + 2 * (size_t)s->margin;
    s->rows = av_malloc_array((size_t)rows, sizeof(*s->rows));
    s->room = av_malloc_array(3 * each, sizeof(*s->room));
    for (int p = 0; p < 3 && s->room != NULL; p++) {
        s->tmp[p] = s->room + (size_t)p * each + s->margin;
    }
    return s->rows == NULL || s->room == NULL ? AVERROR(ENOMEM) : 0;
}

static int view_formats(const AVFilterContext *ctx, AVFilterFormatsConfig **in, AVFilterFormatsConfig **out) {
    static const enum AVPixelFormat TAKES[] = {
        AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV444P, AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV422P10,
        AV_PIX_FMT_YUV444P10, AV_PIX_FMT_YUV420P12, AV_PIX_FMT_YUV422P12, AV_PIX_FMT_YUV444P12, AV_PIX_FMT_NONE,
    };
    static const enum AVPixelFormat GIVES[] = {AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV420P12, AV_PIX_FMT_NONE};
    (void)ctx;
    int rc = ff_formats_ref(ff_make_pixel_format_list(TAKES), &in[0]->formats);
    return rc < 0 ? rc : ff_formats_ref(ff_make_pixel_format_list(GIVES), &out[0]->formats);
}

static void view_uninit(AVFilterContext *ctx) {
    view_t *s = ctx->priv;
    for (int i = 0; i < 4; i++) {
        line_t *l = &s->lines[i / 2][i % 2];
        av_freep(&l->first);
        av_freep(&l->weight);
        av_freep(&l->much);
    }
    av_freep(&s->rows);
    av_freep(&s->room);
}

static const AVOption VIEW_OPTIONS[] = {
    OWN_OPTION(view_t, "w", w, AV_OPT_TYPE_INT, i64, 2, 2, 65536),
    OWN_OPTION(view_t, "h", h, AV_OPT_TYPE_INT, i64, 2, 2, 65536),
    OWN_OPTION(view_t, "left", left, AV_OPT_TYPE_INT, i64, 0, 0, 65536),
    OWN_OPTION(view_t, "top", top, AV_OPT_TYPE_INT, i64, 0, 0, 65536),
    OWN_OPTION(view_t, "across", across, AV_OPT_TYPE_INT, i64, 2, 1, 65536),
    OWN_OPTION(view_t, "down", down, AV_OPT_TYPE_INT, i64, 2, 1, 65536),
    OWN_OPTION(view_t, "tent", tent, AV_OPT_TYPE_BOOL, i64, 0, 0, 1),
    OWN_OPTION(view_t, "beyond", beyond, AV_OPT_TYPE_BOOL, i64, 0, 0, 1),
    SEEN_OPTIONS(view_t),
    RECT_OPTIONS(view_t, "from", from),
    RECT_OPTIONS(view_t, "on", on),
    {0},
};

static const AVClass VIEW_CLASS = {.class_name = "view", .item_name = av_default_item_name, .option = VIEW_OPTIONS, .version = LIBAVUTIL_VERSION_INT};

static const AVFilterPad VIEW_IN[] = {{.name = "default", .type = AVMEDIA_TYPE_VIDEO, .filter_frame = view_frame}};
static const AVFilterPad VIEW_OUT[] = {{.name = "default", .type = AVMEDIA_TYPE_VIDEO, .config_props = view_config}};

static const FFFilter VIEW = {
    .p.name = "view",
    .p.priv_class = &VIEW_CLASS,
    .priv_size = sizeof(view_t),
    .uninit = view_uninit,
    FILTER_INPUTS(VIEW_IN),
    FILTER_OUTPUTS(VIEW_OUT),
    FILTER_QUERY_FUNC2(view_formats),
};
