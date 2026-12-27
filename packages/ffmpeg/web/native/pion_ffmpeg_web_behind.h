// What lies behind a picture of another shape than the result: a filter of our own, `behind`, included once by
// pion_ffmpeg_web.c. It paints over the bars that `pad` made. FFmpeg can do the same with `split`, `scale` and `overlay`,
// but swscale enlarges without SIMD here and `overlay` mixes each pixel, which took as long as all the rest of an export.
//
// The picture is made small and large again by a cubic B-spline, which is close to a Gaussian; what `x` to `light` are,
// says `behindOf` in web/src/edit.js, and web/src/card.js does the same on the graphics card. Of a frame of which only a
// piece is seen, `view` made the picture (pion_ffmpeg_web_view.h, where `seen_t` is).

#define BEHIND_MOST 4096 // columns and rows, as `most` of `BEHIND` in edit.js
#define BEHIND_BEFORE 4  // by whole pixels to so many times the small size first, as `BEFORE_SMALL` in edit.js

// Where something of the result comes from: the first of four small pixels, which may lie outside, and their weights.
typedef struct taps {
    int first;
    float weight[4];
} taps_t;

typedef struct behind {
    const AVClass *class;
    int x, y, w, h; // of the picture in the frame, which stays as it is
    int columns, rows;
    double left, top, across, down; // which piece of the small picture the frame shows, in shares of its sides
    double light;    // 0: nothing but black lies there
    seen_t seen;
    int own;         // the picture is that in the frame, not the second input
    int beyond;      // the picture goes on beyond its edges, as `view` says; else there is black
    AVFrame *got[2]; // that wait for each other
    float *small;    // columns * rows of Y, then of U and of V
    float *before;   // so many times as wide and as high
    float *tmp;      // columns * rows * BEHIND_BEFORE
    uint32_t *sums;  // as wide as the picture
    int sums_width;
    int16_t *lines; // rows, each as wide as the frame, in 1/128
    taps_t *along;  // for each pixel of a line
    int16_t *much;  // how much of it the picture covers, of 256, and then so of each line
    uint8_t *mixed; // one line
} behind_t;

static float spline_at(float x) {
    x = fabsf(x);
    if (x < 1) {
        return (4 + x * x * (3 * x - 6)) / 6;
    }
    return x < 2 ? (2 - x) * (2 - x) * (2 - x) / 6 : 0;
}

static taps_t taps_of(double at) {
    taps_t f = {.first = (int)floor(at) - 1};
    for (int i = 0; i < 4; i++) {
        f.weight[i] = spline_at((float)(at - f.first - i));
    }
    return f;
}

// Which of `from` pixels lie in number `i` of `to`, and how much of the first and of the last.
typedef struct cell {
    int first, last;
    float of_first, of_last;
} cell_t;

static cell_t cell_of(int i, int from, int to) {
    const double each = (double)from / to;
    cell_t c = {.first = av_clip((int)floor(i * each), 0, from - 1)};
    c.last = av_clip((int)ceil((i + 1) * each) - 1, c.first, from - 1);
    c.of_first = (float)(c.first + 1 - i * each);
    c.of_last = c.last == c.first ? 0 : (float)((i + 1) * each - c.last);
    if (c.last == c.first) {
        c.of_first = 1;
    }
    return c;
}

// Number `i` of `to` out of `from` values that lie `step` apart, by the spline; so for `count` rows of values that begin
// `next` apart, as the results do by `put`.
static void spline_down(float *out, int put, const float *v, int step, int next, int count, int i, int from, int to) {
    const float pixels = FFMAX(1, (float)from / (float)to);
    const float centre = ((float)i + 0.5f) * (float)from / (float)to - 0.5f;
    int at[4 * BEHIND_BEFORE + 2];
    float weight[4 * BEHIND_BEFORE + 2];
    float all = 0;
    int n = 0;
    for (int k = (int)floorf(centre - 2 * pixels) + 1; (float)k < centre + 2 * pixels && n < (int)FF_ARRAY_ELEMS(at); k++, n++) {
        at[n] = av_clip(k, 0, from - 1) * step;
        weight[n] = spline_at(((float)k - centre) / pixels);
        all += weight[n];
    }
    for (int r = 0; r < count; r++) {
        const float *line = v + (ptrdiff_t)r * next;
        float sum = 0;
        for (int k = 0; k < n; k++) {
            sum += weight[k] * line[at[k]];
        }
        out[(ptrdiff_t)r * put] = sum / all;
    }
}

// Makes one plane as small as `small`.
static void behind_shrink(behind_t *s, float *small, const uint8_t *src, ptrdiff_t stride, int width, int height) {
    const int columns = FFMIN(width, s->columns * BEHIND_BEFORE);
    const int rows = FFMIN(height, s->rows * BEHIND_BEFORE);
    for (int r = 0; r < rows; r++) {
        const cell_t down = cell_of(r, height, rows);
        memset(s->sums, 0, (size_t)width * sizeof(*s->sums));
        uint32_t all = 0;
        for (int y = down.first; y <= down.last; y++) {
            const uint8_t *from = src + y * stride;
            const uint32_t much = (uint32_t)lrintf(256 * (y == down.first ? down.of_first : y == down.last ? down.of_last : 1));
            for (int x = 0; x < width; x++) {
                s->sums[x] += from[x] * much;
            }
            all += much;
        }
        float *line = s->before + (size_t)r * columns;
        for (int c = 0; c < columns; c++) {
            const cell_t across = cell_of(c, width, columns);
            uint64_t sum = 0;
            for (int x = across.first + 1; x < across.last; x++) {
                sum += s->sums[x];
            }
            const float inner = (float)FFMAX(0, across.last - across.first - 1);
            line[c] = ((float)sum + across.of_first * (float)s->sums[across.first] + across.of_last * (float)s->sums[across.last]) /
                      ((float)all * (inner + across.of_first + across.of_last));
        }
    }
    for (int c = 0; c < s->columns; c++) {
        spline_down(s->tmp + c, s->columns, s->before, 1, columns, rows, c, columns, s->columns);
    }
    for (int r = 0; r < s->rows; r++) {
        spline_down(small + (size_t)r * s->columns, 1, s->tmp, s->columns, 1, s->columns, r, rows, s->rows);
    }
}

// Pixels `from` to `until` of one line of the result, out of four of `lines`; `w` is in 1/32768.
static void behind_mix(uint8_t *out, const int16_t *const l[4], const int16_t w[4], int from, int until) {
    int x = from;
#ifdef __wasm_simd128__
    const v128_t w0 = wasm_i16x8_splat(w[0]), w1 = wasm_i16x8_splat(w[1]), w2 = wasm_i16x8_splat(w[2]), w3 = wasm_i16x8_splat(w[3]);
    const v128_t half = wasm_i16x8_splat(64);
#define EIGHT(at)                                                                                                              \
    wasm_i16x8_shr(                                                                                                            \
        wasm_i16x8_add_sat(half, wasm_i16x8_add_sat(wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(wasm_v128_load(l[0] + (at)), w0),  \
                                                                       wasm_i16x8_q15mulr_sat(wasm_v128_load(l[1] + (at)), w1)), \
                                                    wasm_i16x8_add_sat(wasm_i16x8_q15mulr_sat(wasm_v128_load(l[2] + (at)), w2),  \
                                                                       wasm_i16x8_q15mulr_sat(wasm_v128_load(l[3] + (at)), w3)))), \
        7)
    for (; x + 16 <= until; x += 16) {
        wasm_v128_store(out + x, wasm_u8x16_narrow_i16x8(EIGHT(x), EIGHT(x + 8)));
    }
#undef EIGHT
#endif
    for (; x < until; x++) {
        int sum = 64;
        for (int i = 0; i < 4; i++) {
            sum += (l[i][x] * w[i] + (1 << 14)) >> 15;
        }
        out[x] = av_clip_uint8(FFMIN(sum, INT16_MAX) >> 7);
    }
}

// Cuts off what is no colour, as a screen does and so the graphics card, before the light is taken: a red of 274 of 255 with
// four fifths of its light would else be as bright as one of 219, and not of 204. Many a file has such, whose matrix is
// another one than it says.
static void behind_cut(behind_t *s, enum AVColorSpace matrix) {
    const AVLumaCoefficients *of = av_csp_luma_coeffs_from_avcsp(matrix);
    if (of == NULL) {
        return;
    }
    const float kr = (float)av_q2d(of->cr), kg = (float)av_q2d(of->cg), kb = (float)av_q2d(of->cb);
    const int count = s->columns * s->rows;
    float *y = s->small, *u = y + count, *v = u + count;
    for (int i = 0; i < count; i++) {
        const float light = (y[i] - 16) / 219;
        const float red = light + 2 * (1 - kr) * (v[i] - 128) / 224, blue = light + 2 * (1 - kb) * (u[i] - 128) / 224;
        const float green = (light - kr * red - kb * blue) / kg;
        const float r = av_clipf(red, 0, 1), g = av_clipf(green, 0, 1), b = av_clipf(blue, 0, 1);
        if (r != red || g != green || b != blue) {
            const float is = kr * r + kg * g + kb * b;
            y[i] = 16 + 219 * is;
            u[i] = 128 + 224 * (b - is) / (2 * (1 - kb));
            v[i] = 128 + 224 * (r - is) / (2 * (1 - kr));
        }
    }
}

// Puts what is `mixed` in pixels `from` to `until` of a line, of which the picture covers only a part, in the place of the black
// that `view` left there, or of what goes on there `beyond` its edge.
static void behind_edge(uint8_t *out, const uint8_t *mixed, const int16_t *much, int of_line, int from, int until, int beyond, int black) {
    for (int x = from; x < until; x++) {
        out[x] = av_clip_uint8(out[x] + ((((1 << 16) - much[x] * of_line) * (mixed[x] - (beyond ? out[x] : black)) + (1 << 15)) >> 16));
    }
}

// Paints one plane of the frame, `sub` times smaller than it (as a shift), out of the same one of the picture. The frame shows
// the piece of it that begins at `at_x` and `at_y`, in shares of it.
static void behind_plane(behind_t *s, const float *plane, uint8_t *dst, ptrdiff_t stride, int width, int height, int sub, double at_x,
                         double at_y, int black) {
    const double seen = s->seen.width, left = s->left + s->across * at_x, top = s->top + s->down * at_y;
    const double across = s->across * seen, down = s->down * seen;
    int16_t *much = s->much, *of_lines = s->much + width;
    seen_cover(much, width, ((s->x >> sub) - at_x * width) / seen, (((s->x + s->w) >> sub) - at_x * width) / seen);
    seen_cover(of_lines, height, ((s->y >> sub) - at_y * height) / seen, (((s->y + s->h) >> sub) - at_y * height) / seen);
    int from = 0, until = width; // what has anything of the picture
    for (; from < until && much[from] == 0; from++) {
    }
    for (; until > from && much[until - 1] == 0; until--) {
    }
    for (int x = 0; x < width; x++) {
        s->along[x] = taps_of((left + across * (x + 0.5) / width) * s->columns - 0.5);
    }
    for (int r = 0; r < s->rows; r++) {
        const float *small = plane + (size_t)r * s->columns;
        int16_t *line = s->lines + (size_t)r * width;
        for (int x = 0; x < width; x++) {
            const taps_t *f = &s->along[x];
            float sum = 0;
            for (int i = 0; i < 4; i++) {
                sum += f->weight[i] * small[av_clip(f->first + i, 0, s->columns - 1)];
            }
            line[x] = (int16_t)lrintf(128 * ((float)black + (sum - (float)black) * (float)s->light));
        }
    }
    for (int y = 0; y < height; y++) {
        const int of_line = of_lines[y];
        if (of_line == 256 && from == 0 && until == width && much[0] == 256 && much[width - 1] == 256) {
            continue;
        }
        const taps_t f = taps_of((top + down * (y + 0.5) / height) * s->rows - 0.5);
        const int16_t *l[4];
        int16_t w[4];
        for (int i = 0; i < 4; i++) {
            l[i] = s->lines + (size_t)av_clip(f.first + i, 0, s->rows - 1) * width;
            w[i] = (int16_t)lrintf(f.weight[i] * 32768);
        }
        uint8_t *line = dst + y * stride;
        behind_mix(line, l, w, 0, of_line > 0 ? from : width);
        if (of_line > 0) {
            behind_mix(line, l, w, until, width);
            // Its edge lies within one pixel at each end, and in the first and the last line within all.
            const int near = of_line < 256 ? until : FFMIN(from + 1, until), far = FFMAX(near, until - 1);
            behind_mix(s->mixed, l, w, from, near);
            behind_edge(line, s->mixed, much, of_line, from, near, s->beyond, black);
            behind_mix(s->mixed, l, w, far, until);
            behind_edge(line, s->mixed, much, of_line, far, until, s->beyond, black);
        }
    }
}

static int behind_paint(behind_t *s, AVFrame *f, const AVFrame *picture) {
    const int width = picture == NULL ? s->w : picture->width;
    if (width > s->sums_width) {
        av_freep(&s->sums);
        s->sums = av_malloc_array((size_t)width, sizeof(*s->sums));
        s->sums_width = s->sums == NULL ? 0 : width;
        if (s->sums == NULL) {
            return AVERROR(ENOMEM);
        }
    }
    const size_t count = (size_t)s->columns * s->rows;
    for (int p = 0; p < 3; p++) {
        const int sub = p > 0;
        if (s->light == 0) {
            for (size_t i = 0; i < count; i++) {
                s->small[p * count + i] = sub ? 128 : 16;
            }
        } else if (picture == NULL) {
            behind_shrink(s, s->small + p * count, f->data[p] + (s->y >> sub) * (ptrdiff_t)f->linesize[p] + (s->x >> sub), f->linesize[p], s->w >> sub, s->h >> sub);
        } else {
            behind_shrink(s, s->small + p * count, picture->data[p], picture->linesize[p], AV_CEIL_RSHIFT(width, sub), AV_CEIL_RSHIFT(picture->height, sub));
        }
    }
    behind_cut(s, f->colorspace);
    double x, y;
    seen_from(&s->seen, f->width, f->height, &x, &y);
    for (int p = 0; p < 3; p++) {
        const int sub = p > 0;
        behind_plane(s, s->small + p * count, f->data[p], f->linesize[p], f->width >> sub, f->height >> sub, sub, x, y, sub ? 128 : 16);
    }
    return 0;
}

static int behind_activate(AVFilterContext *ctx) {
    behind_t *s = ctx->priv;
    AVFilterLink *out = ctx->outputs[0];
    FF_FILTER_FORWARD_STATUS_BACK_ALL(out, ctx);
    int all = 1;
    for (unsigned i = 0; i < ctx->nb_inputs; i++) {
        if (s->got[i] == NULL) {
            int rc = ff_inlink_consume_frame(ctx->inputs[i], &s->got[i]);
            if (rc < 0) {
                return rc;
            }
        }
        all &= s->got[i] != NULL;
    }
    if (all) {
        AVFrame *f = s->got[0];
        s->got[0] = NULL;
        int rc = ff_inlink_make_frame_writable(ctx->inputs[0], &f);
        if (rc >= 0) {
            rc = behind_paint(s, f, s->got[1]);
        }
        av_frame_free(&s->got[1]);
        if (rc < 0) {
            av_frame_free(&f);
            return rc;
        }
        return ff_filter_frame(out, f);
    }
    for (unsigned i = 0; i < ctx->nb_inputs; i++) {
        int status;
        int64_t pts;
        if (s->got[i] == NULL && ff_inlink_acknowledge_status(ctx->inputs[i], &status, &pts)) {
            ff_outlink_set_status(out, status, pts);
            return 0;
        }
    }
    if (ff_outlink_frame_wanted(out)) {
        for (unsigned i = 0; i < ctx->nb_inputs; i++) {
            if (s->got[i] == NULL) {
                ff_inlink_request_frame(ctx->inputs[i]);
            }
        }
        return 0;
    }
    return FFERROR_NOT_READY;
}

static int behind_config(AVFilterLink *out) {
    AVFilterContext *ctx = out->src;
    behind_t *s = ctx->priv;
    const AVFilterLink *in = ctx->inputs[0];
    if (in->w % 2 != 0 || in->h % 2 != 0 || (s->x | s->y | s->w | s->h) % 2 != 0 || s->w > in->w - s->x || s->h > in->h - s->y ||
        (s->own && (s->w == 0 || s->h == 0))) {
        return AVERROR(EINVAL);
    }
    out->w = in->w;
    out->h = in->h;
    out->sample_aspect_ratio = in->sample_aspect_ratio;
    out->time_base = in->time_base;
    s->small = av_malloc_array((size_t)s->columns * s->rows, 3 * sizeof(*s->small));
    s->before = av_malloc_array((size_t)s->columns * s->rows * BEHIND_BEFORE * BEHIND_BEFORE, sizeof(*s->before));
    s->tmp = av_malloc_array((size_t)s->columns * s->rows * BEHIND_BEFORE, sizeof(*s->tmp));
    s->lines = av_malloc_array((size_t)s->rows * in->w, sizeof(*s->lines));
    s->along = av_malloc_array((size_t)in->w, sizeof(*s->along));
    s->much = av_malloc_array((size_t)in->w + (size_t)in->h, sizeof(*s->much));
    s->mixed = av_malloc((size_t)in->w);
    const int has_all = s->small != NULL && s->before != NULL && s->tmp != NULL && s->lines != NULL && s->along != NULL && s->much != NULL && s->mixed != NULL;
    return has_all ? 0 : AVERROR(ENOMEM);
}

static int behind_init(AVFilterContext *ctx) {
    const behind_t *s = ctx->priv;
    for (int i = 0; i < (s->own ? 1 : 2); i++) {
        AVFilterPad pad = {.name = i == 0 ? "frame" : "picture", .type = AVMEDIA_TYPE_VIDEO};
        int rc = ff_append_inpad(ctx, &pad);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

static void behind_uninit(AVFilterContext *ctx) {
    behind_t *s = ctx->priv;
    av_frame_free(&s->got[0]);
    av_frame_free(&s->got[1]);
    av_freep(&s->small);
    av_freep(&s->before);
    av_freep(&s->tmp);
    av_freep(&s->sums);
    av_freep(&s->lines);
    av_freep(&s->along);
    av_freep(&s->much);
    av_freep(&s->mixed);
}

#define BEHIND_OPTION(name, type, kind, value, least, most) OWN_OPTION(behind_t, #name, name, type, kind, value, least, most)

static const AVOption BEHIND_OPTIONS[] = {
    BEHIND_OPTION(x, AV_OPT_TYPE_INT, i64, 0, 0, 65536),
    BEHIND_OPTION(y, AV_OPT_TYPE_INT, i64, 0, 0, 65536),
    BEHIND_OPTION(w, AV_OPT_TYPE_INT, i64, 0, 0, 65536),
    BEHIND_OPTION(h, AV_OPT_TYPE_INT, i64, 0, 0, 65536),
    BEHIND_OPTION(columns, AV_OPT_TYPE_INT, i64, 2, 2, BEHIND_MOST),
    BEHIND_OPTION(rows, AV_OPT_TYPE_INT, i64, 2, 2, BEHIND_MOST),
    BEHIND_OPTION(left, AV_OPT_TYPE_DOUBLE, dbl, 0, -16, 16),
    BEHIND_OPTION(top, AV_OPT_TYPE_DOUBLE, dbl, 0, -16, 16),
    BEHIND_OPTION(across, AV_OPT_TYPE_DOUBLE, dbl, 1, 0, 16),
    BEHIND_OPTION(down, AV_OPT_TYPE_DOUBLE, dbl, 1, 0, 16),
    BEHIND_OPTION(light, AV_OPT_TYPE_DOUBLE, dbl, 1, 0, 1),
    BEHIND_OPTION(own, AV_OPT_TYPE_BOOL, i64, 1, 0, 1),
    BEHIND_OPTION(beyond, AV_OPT_TYPE_BOOL, i64, 0, 0, 1),
    SEEN_OPTIONS(behind_t),
    {0},
};
#undef BEHIND_OPTION

static const AVClass BEHIND_CLASS = {.class_name = "behind", .item_name = av_default_item_name, .option = BEHIND_OPTIONS, .version = LIBAVUTIL_VERSION_INT};

static const AVFilterPad BEHIND_OUT[] = {{.name = "default", .type = AVMEDIA_TYPE_VIDEO, .config_props = behind_config}};

static const FFFilter BEHIND = {
    .p.name = "behind",
    .p.priv_class = &BEHIND_CLASS,
    .p.flags = AVFILTER_FLAG_DYNAMIC_INPUTS,
    .priv_size = sizeof(behind_t),
    .init = behind_init,
    .uninit = behind_uninit,
    .activate = behind_activate,
    FILTER_OUTPUTS(BEHIND_OUT),
    FILTER_SINGLE_PIXFMT(AV_PIX_FMT_YUV420P),
};

// FFmpeg has no way to add a filter to its list, so the linker has whoever asks for one by its name come by here (`--wrap`).
const AVFilter *__real_avfilter_get_by_name(const char *name);
const AVFilter *__wrap_avfilter_get_by_name(const char *name);

const AVFilter *__wrap_avfilter_get_by_name(const char *name) {
    const FFFilter *const ours[] = {&VIEW, &BEHIND};
    for (int i = 0; name != NULL && i < (int)FF_ARRAY_ELEMS(ours); i++) {
        if (strcmp(name, ours[i]->p.name) == 0) {
            return &ours[i]->p;
        }
    }
    return __real_avfilter_get_by_name(name);
}
