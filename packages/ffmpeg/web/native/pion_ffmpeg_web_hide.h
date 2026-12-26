// What nobody is to recognise in a film: its covers (`covers` in web/src/cover.js), painted into each picture as it comes out of the
// file, before anything else is done to it; included once by pion_ffmpeg_web.c. web/src/hider.js does the same on the graphics card.
//
// They are painted in the numbers of the file, of any shape and depth, each component by itself and as large as it is there: made
// into another format first, a picture would not be the same around them. `paintOf` says what is painted where.

#define HIDE_CELLS 18         // of each cover, ahead of where its blocks meet: see pion_ffmpeg_web_job_hide
#define HIDE_BEYOND 2         // pixels that the radii of a round one have more, as `BEYOND` in cover.js
#define HIDE_LONG_US 100000   // how long a picture is taken to be on screen where nothing says it, as `LONG_US` in cover.js

typedef struct hidden {
    int64_t from_us, until_us; // in its file
    int input;
    int look; // PION_FFMPEG_HIDE_*
    int is_round;
    int width, height; // of the pictures for which all of the following is
    double colour[3];  // red, green and blue as sRGB has them, 0 to 1
    int columns, rows; // of the whole picture when it is small and out of focus
    double x, y, a, b; // the middle of the ellipse and its radii
    int n_xs, n_ys;    // where the blocks meet, the first and the last where the cover ends
    int *xs, *ys;      // in one piece of memory
} hidden_t;

typedef struct hider {
    hidden_t *all; // the last one on top
    int n;
    float *room; // for what a blur goes by
    unsigned room_size;
    uint32_t *row; // one line of what is painted, how much of each pixel, and the sums of the blocks
    unsigned row_size;
} hider_t;

static void hider_free(hider_t *h) {
    for (int i = 0; i < h->n; i++) {
        free(h->all[i].xs);
    }
    free(h->all);
    av_free(h->room);
    av_free(h->row);
    *h = (hider_t){.n = 0};
}

static int is_whole(double v, double least, double most) { return v >= least && v <= most && v == floor(v); }

// Reads one out of the `n` numbers at `v`: how many of them it has, 0 where they cannot be, or no memory.
static int hidden_read(hidden_t *c, const double *v, int n, int n_inputs) {
    const double far = (double)(INT64_C(1) << 53);
    if (n < HIDE_CELLS || !is_whole(v[0], 0, n_inputs - 1) || !is_whole(v[1], -far, far) || !is_whole(v[2], -far, far) || v[2] <= v[1] ||
        !is_whole(v[3], PION_FFMPEG_HIDE_BLOCKS, PION_FFMPEG_HIDE_PLAIN) || !is_whole(v[4], 0, 1) || !is_whole(v[5], 1, PION_FFMPEG_MAX_SIDE) ||
        !is_whole(v[6], 1, PION_FFMPEG_MAX_SIDE) || !is_whole(v[10], 2, BEHIND_MOST) || !is_whole(v[11], 2, BEHIND_MOST) ||
        !is_whole(v[16], 2, v[5] + 1) || !is_whole(v[17], 2, v[6] + 1) || v[16] + v[17] > n - HIDE_CELLS) {
        return 0;
    }
    for (int i = 7; i < 10; i++) {
        if (!(v[i] >= 0 && v[i] <= 1)) {
            return 0;
        }
    }
    if (!(fabs(v[12]) <= PION_FFMPEG_MAX_SIDE && fabs(v[13]) <= PION_FFMPEG_MAX_SIDE && v[14] >= HIDE_BEYOND && v[15] >= HIDE_BEYOND &&
          v[14] <= 2 * PION_FFMPEG_MAX_SIDE && v[15] <= 2 * PION_FFMPEG_MAX_SIDE)) {
        return 0;
    }
    *c = (hidden_t){.input = (int)v[0], .from_us = (int64_t)v[1], .until_us = (int64_t)v[2], .look = (int)v[3], .is_round = v[4] != 0,
                    .width = (int)v[5], .height = (int)v[6], .colour = {v[7], v[8], v[9]}, .columns = (int)v[10], .rows = (int)v[11],
                    .x = v[12], .y = v[13], .a = v[14], .b = v[15], .n_xs = (int)v[16], .n_ys = (int)v[17]};
    const int count = c->n_xs + c->n_ys;
    for (int i = 0; i < count; i++) {
        const int is_first = i == 0 || i == c->n_xs;
        if (!is_whole(v[HIDE_CELLS + i], is_first ? 0 : v[HIDE_CELLS + i - 1] + 1, i < c->n_xs ? c->width : c->height)) {
            return 0;
        }
    }
    c->xs = malloc((size_t)count * sizeof(*c->xs));
    if (c->xs == NULL) {
        return AVERROR(ENOMEM);
    }
    c->ys = c->xs + c->n_xs;
    for (int i = 0; i < count; i++) {
        c->xs[i] = (int)v[HIDE_CELLS + i];
    }
    return HIDE_CELLS + count;
}

// Takes all of `n` numbers in the place of what it had.
static int hider_read(hider_t *h, const double *v, int n, int n_inputs) {
    hider_t made = {.n = 0};
    for (int at = 0, size = 0; at < n;) {
        if (made.n == size) {
            hidden_t *more = realloc(made.all, (size_t)(size = size == 0 ? 4 : 2 * size) * sizeof(*more));
            if (more == NULL) {
                hider_free(&made);
                return PION_FFMPEG_E_NOMEM;
            }
            made.all = more;
        }
        const int took = hidden_read(&made.all[made.n], v + at, n - at, n_inputs);
        if (took <= 0) {
            hider_free(&made);
            return took < 0 ? PION_FFMPEG_E_NOMEM : PION_FFMPEG_E_BAD_ARG;
        }
        made.n++;
        at += took;
    }
    hider_free(h);
    *h = made;
    return 0;
}

// One component of a picture.
typedef struct layer {
    uint8_t *data;
    ptrdiff_t line;
    int step;    // from one number to the next
    int is_deep; // two bytes, the lower one first, of which `shift` bits are not its own
    int shift, most;
    int width, height;
    int across, down; // how often it is halved
} layer_t;

static inline int layer_at(const layer_t *l, const uint8_t *p) { return l->is_deep ? (AV_RL16(p) >> l->shift) & l->most : *p; }

static uint8_t *layer_row(const layer_t *l, int x, int y) { return l->data + y * l->line + (ptrdiff_t)x * l->step; }

// Adds `count` numbers of a line, each `much` times.
static void layer_add(const layer_t *l, int x, int y, int count, float much, float *sums) {
    const uint8_t *from = layer_row(l, x, y);
    if (!l->is_deep && l->step == 1) {
        for (int i = 0; i < count; i++) {
            sums[i] += much * (float)from[i];
        }
        return;
    }
    for (int i = 0; i < count; i++) {
        sums[i] += much * (float)layer_at(l, from + (ptrdiff_t)i * l->step);
    }
}

// Their sum.
static uint32_t layer_sum(const layer_t *l, int x, int y, int count) {
    const uint8_t *from = layer_row(l, x, y);
    uint32_t sum = 0;
    if (!l->is_deep && l->step == 1) {
        for (int i = 0; i < count; i++) {
            sum += from[i];
        }
        return sum;
    }
    for (int i = 0; i < count; i++) {
        sum += (uint32_t)layer_at(l, from + (ptrdiff_t)i * l->step);
    }
    return sum;
}

// Paints `row` over a line, of each number as `much` of 256 says, or all.
static void layer_put(const layer_t *l, int x, int y, int count, const uint32_t *row, const uint32_t *much) {
    uint8_t *to = layer_row(l, x, y);
    if (much == NULL && !l->is_deep && l->step == 1) {
        for (int i = 0; i < count; i++) {
            to[i] = (uint8_t)row[i];
        }
        return;
    }
    for (int i = 0; i < count; i++, to += l->step) {
        uint32_t value = row[i];
        if (much != NULL) {
            value = (value * much[i] + (uint32_t)layer_at(l, to) * (256 - much[i]) + 128) >> 8;
        }
        if (l->is_deep) {
            AV_WL16(to, (AV_RL16(to) & ~(l->most << l->shift)) | (int)value << l->shift);
        } else {
            *to = (uint8_t)value;
        }
    }
}

// The number of a component for `share` of all it can be: of light from 0 to 1, of a colour from -0.5 to 0.5.
static uint32_t layer_value(const layer_t *l, double share, int is_colour, int is_limited) {
    const double all = l->most + 1, whole = is_limited ? all * (is_colour ? 224 : 219) / 256 : l->most;
    const double least = is_colour ? all / 2 : is_limited ? all / 16 : 0;
    return (uint32_t)av_clip((int)lrint(least + share * whole), 0, l->most);
}

// Where a cover lies in one component.
typedef struct {
    int *xs, *ys;                 // where its blocks meet
    int left, top, right, bottom; // the first and the last of these
    double x, y, a, b;            // its ellipse, in pixels of the picture
    uint32_t *much;               // NULL: all of it is covered
} place_t;

// How much of the cover is at a place: all within the ellipse, and beyond it for one pixel less and less, as the shader has it.
// A number that stands for several pixels is covered once one of them is: `reach` is how far their middles are from its own.
static uint32_t ellipse_at(const place_t *p, double x, double y, double reach) {
    const double u = (x - p->x) / p->a, v = (y - p->y) / p->b, far = sqrt(u * u + v * v);
    if (far <= 1) {
        return 256;
    }
    const double beyond = (far - 1) * far / sqrt(u * u / (p->a * p->a) + v * v / (p->b * p->b)) - reach;
    return (uint32_t)lrint(256 * av_clipd(1 - beyond, 0, 1));
}

// The same for a line: outwards from what is all covered, as far as there is any.
static void ellipse_line(const place_t *p, const layer_t *l, int y) {
    const double across = 1 << l->across, down = 1 << l->down, reach = hypot((across - 1) / 2, (down - 1) / 2);
    const double at = (y + 0.5) * down, v = (at - p->y) / p->b, half = v * v < 1 ? p->a * sqrt(1 - v * v) : -1;
    int from = av_clip((int)floor(p->x / across), p->left, p->right), until = from;
    if (half >= 0) {
        from = av_clip((int)ceil((p->x - half) / across - 0.5), p->left, p->right);
        until = av_clip((int)floor((p->x + half) / across - 0.5) + 1, from, p->right);
    }
    memset(p->much, 0, (size_t)(p->right - p->left) * sizeof(*p->much));
    for (int x = from; x < until; x++) {
        p->much[x - p->left] = 256;
    }
    for (int x = until; x < p->right && (p->much[x - p->left] = ellipse_at(p, (x + 0.5) * across, at, reach)) > 0; x++) {
    }
    for (int x = from - 1; x >= p->left && (p->much[x - p->left] = ellipse_at(p, (x + 0.5) * across, at, reach)) > 0; x--) {
    }
}

static void place_put(const place_t *p, const layer_t *l, int y, const uint32_t *row) {
    if (p->much != NULL) {
        ellipse_line(p, l, y);
    }
    layer_put(l, p->left, y, p->right - p->left, row, p->much);
}

// Where edge `i` of the blocks is in a component that is `halved` so often, of a picture of `side` pixels: `at` is for one of
// `of`. If that is not the same, the first and the last take in all that they did.
static int edge_at(const int *at, int count, int i, int of, int side, int halved) {
    int64_t edge = at[i];
    if (of != side) {
        const double moved = (double)edge * side / of;
        edge = i == 0 ? 2 * (int64_t)floor(moved / 2) - 2 : i == count - 1 ? 2 * (int64_t)ceil(moved / 2) + 2 : 2 * (int64_t)lrint(moved / 2);
        edge = av_clip64(edge, 0, side);
    }
    return (int)(i == count - 1 ? AV_CEIL_RSHIFT(edge, halved) : edge >> halved);
}

// Each block becomes the mean of what is in it.
static void hide_blocks(const hidden_t *c, const layer_t *l, const place_t *p, uint32_t *row, uint64_t *sums) {
    const int *xs = p->xs, *ys = p->ys, columns = c->n_xs - 1;
    for (int r = 0; r + 1 < c->n_ys; r++) {
        memset(sums, 0, (size_t)columns * sizeof(*sums));
        for (int y = ys[r]; y < ys[r + 1]; y++) {
            for (int i = 0; i < columns; i++) {
                sums[i] += layer_sum(l, xs[i], y, xs[i + 1] - xs[i]);
            }
        }
        for (int i = 0; i < columns; i++) {
            const uint64_t count = FFMAX(1, (uint64_t)(xs[i + 1] - xs[i]) * (uint64_t)(ys[r + 1] - ys[r]));
            const uint32_t mean = (uint32_t)((sums[i] + count / 2) / count);
            for (int x = xs[i]; x < xs[i + 1]; x++) {
                row[x - p->left] = mean;
            }
        }
        for (int y = ys[r]; y < ys[r + 1]; y++) {
            place_put(p, l, y, row);
        }
    }
}

// Which of the numbers of a small side go into those from `from` to `until` of `side` when it gets large again, and which of
// `before`, from which it was made, go into those.
typedef struct needed {
    int first, last;
    int before_first, before_last;
} needed_t;

static needed_t needed_of(int from, int until, int side, int small, int before) {
    needed_t n = {.first = av_clip(taps_of((from + 0.5) / side * small - 0.5).first, 0, small - 1),
                  .last = av_clip(taps_of((until - 0.5) / side * small - 0.5).first + 3, 0, small - 1)};
    const double each = (double)before / small, reach = 2 * FFMAX(1, each) + 1;
    n.before_first = av_clip((int)floor((n.first + 0.5) * each - 0.5 - reach), 0, before - 1);
    n.before_last = av_clip((int)ceil((n.last + 0.5) * each - 0.5 + reach), 0, before - 1);
    return n;
}

// Out of focus: made small and large again by a cubic B-spline, as `behind` does it. Only what goes into the cover is worked out.
static int hide_blur(hider_t *h, const hidden_t *c, const layer_t *l, const place_t *p, uint32_t *row) {
    const int columns = c->columns, rows = c->rows;
    const int wide = FFMIN(l->width, columns * BEHIND_BEFORE), high = FFMIN(l->height, rows * BEHIND_BEFORE);
    const needed_t along = needed_of(p->left, p->right, l->width, columns, wide), down = needed_of(p->top, p->bottom, l->height, rows, high);
    const int span = p->right - p->left, lines = down.last - down.first + 1;
    const size_t of_before = (size_t)wide * high, of_half = (size_t)columns * high, of_small = (size_t)columns * rows;
    av_fast_malloc(&h->room, &h->room_size, (of_before + of_half + of_small + (size_t)lines * span + l->width) * sizeof(float));
    if (h->room == NULL) {
        return AVERROR(ENOMEM);
    }
    float *before = h->room, *half = before + of_before, *small = half + of_half, *large = small + of_small, *sums = large + (size_t)lines * span;
    const int left = cell_of(along.before_first, l->width, wide).first, right = cell_of(along.before_last, l->width, wide).last + 1;
    for (int r = down.before_first; r <= down.before_last; r++) {
        const cell_t of_row = cell_of(r, l->height, high);
        memset(sums + left, 0, (size_t)(right - left) * sizeof(*sums));
        for (int y = of_row.first; y <= of_row.last; y++) {
            layer_add(l, left, y, right - left, y == of_row.first ? of_row.of_first : y == of_row.last ? of_row.of_last : 1, sums + left);
        }
        const float each = (float)wide / (float)l->width * ((float)high / (float)l->height);
        for (int i = along.before_first; i <= along.before_last; i++) {
            const cell_t of_column = cell_of(i, l->width, wide);
            float sum = of_column.of_first * sums[of_column.first] + of_column.of_last * sums[of_column.last];
            for (int x = of_column.first + 1; x < of_column.last; x++) {
                sum += sums[x];
            }
            before[(size_t)r * wide + i] = sum * each;
        }
    }
    for (int i = along.first; i <= along.last; i++) {
        const size_t at = (size_t)down.before_first;
        spline_down(half + at * columns + i, columns, before + at * wide, 1, wide, down.before_last - down.before_first + 1, i, wide, columns);
    }
    for (int r = down.first; r <= down.last; r++) {
        spline_down(small + (size_t)r * columns + along.first, 1, half + along.first, columns, 1, along.last - along.first + 1, r, high, rows);
    }
    for (int x = p->left; x < p->right; x++) {
        const taps_t t = taps_of((x + 0.5) / l->width * columns - 0.5);
        for (int r = 0; r < lines; r++) {
            const float *from = small + (size_t)(down.first + r) * columns;
            float sum = 0;
            for (int i = 0; i < 4; i++) {
                sum += t.weight[i] * from[av_clip(t.first + i, 0, columns - 1)];
            }
            large[(size_t)r * span + (x - p->left)] = sum;
        }
    }
    for (int y = p->top; y < p->bottom; y++) {
        const taps_t t = taps_of((y + 0.5) / l->height * rows - 0.5);
        const float *of[4];
        for (int i = 0; i < 4; i++) {
            of[i] = large + (size_t)(av_clip(t.first + i, 0, rows - 1) - down.first) * span;
        }
        for (int x = 0; x < span; x++) {
            const float value = t.weight[0] * of[0][x] + t.weight[1] * of[1][x] + t.weight[2] * of[2][x] + t.weight[3] * of[3][x];
            row[x] = (uint32_t)av_clip((int)(value + 0.5f), 0, l->most);
        }
        place_put(p, l, y, row);
    }
    return 0;
}

// From red, green and blue in their light to those of BT.709, for the primaries that films have beside these; else NULL. The same
// numbers as in `TO_709` of web/src/card.js.
static const float *light_to_709(enum AVColorPrimaries primaries) {
    static const float p3[9] = {1.22494f, -0.22494f, 0, -0.042057f, 1.042057f, 0, -0.019638f, -0.078636f, 1.098274f};
    static const float bt2020[9] = {1.660491f, -0.587641f, -0.07285f, -0.12455f, 1.1329f, -0.008349f, -0.018151f, -0.100579f, 1.11873f};
    static const float europe[9] = {1.044043f, -0.044043f, 0, 0, 1, 0, 0, 0.011793f, 0.988207f};
    return primaries == AVCOL_PRI_SMPTE431 || primaries == AVCOL_PRI_SMPTE432 ? p3
           : primaries == AVCOL_PRI_BT2020                                    ? bt2020
           : primaries == AVCOL_PRI_BT470BG                                   ? europe
                                                                              : NULL;
}

// The three numbers that `m` turns into `to`.
static void solve_light(const float *m, const double to[3], double out[3]) {
    double all = 0;
    for (int column = -1; column < 3; column++) { // of the matrix itself first, then with `to` in the place of one column
        double w[9];
        for (int k = 0; k < 9; k++) {
            w[k] = k % 3 == column ? to[k / 3] : m[k];
        }
        const double whole = w[0] * (w[4] * w[8] - w[5] * w[7]) - w[1] * (w[3] * w[8] - w[5] * w[6]) + w[2] * (w[3] * w[7] - w[4] * w[6]);
        if (column < 0) {
            all = whole;
        } else {
            out[column] = FFMAX(0, whole / all);
        }
    }
}

// The colour as a film has it, red, green and blue as its signal, so that it looks as sRGB says once the film is shown.
static void colour_in(const AVFrame *f, const double colour[3], double out[3]) {
    const int hdr = is_hdr(f->color_trc);
    const float *m = light_to_709(hdr && f->color_primaries != AVCOL_PRI_BT709 ? AVCOL_PRI_BT2020 : f->color_primaries);
    memcpy(out, colour, 3 * sizeof(*out));
    if (m == NULL && !hdr) {
        return;
    }
    double light[3];
    for (int i = 0; i < 3; i++) {
        out[i] = colour[i] <= 0.04045 ? colour[i] / 12.92 : pow((colour[i] + 0.055) / 1.055, 2.4);
    }
    memcpy(light, out, sizeof(light));
    if (m != NULL) {
        solve_light(m, light, out);
    }
    if (!hdr) {
        for (int i = 0; i < 3; i++) {
            out[i] = srgb_signal(FFMIN(out[i], 1));
        }
        return;
    }
    // Back through `hdr_shown`, whose gain is that of the brightest of the three.
    const double most = FFMAX3(out[0], out[1], out[2]), shown = FFMIN(most, 1);
    const double bright = shown <= HALF_WHITE ? shown / HALF_WHITE * SDR_WHITE
                                              : SDR_WHITE * pow(HDR_PEAK / SDR_WHITE, (shown - HALF_WHITE) / (1 - HALF_WHITE));
    for (int i = 0; i < 3; i++) {
        light[i] = most > 0 ? out[i] / most * bright : 0;
    }
    // HLG says how light the scene is, of which a screen of `HDR_PEAK` makes this (BT.2100, gamma 1.2).
    const double all = (0.2627 * light[0] + 0.6780 * light[1] + 0.0593 * light[2]) / HDR_PEAK;
    const double scene = all > 0 ? pow(all, -0.2 / 1.2) / HDR_PEAK : 0;
    for (int i = 0; i < 3; i++) {
        const double e = light[i] * scene;
        out[i] = f->color_trc == AVCOL_TRC_SMPTE2084 ? pq_signal(light[i])
                 : e <= 1.0 / 12                     ? sqrt(3 * e)
                                                     : 0.17883277 * log(12 * e - 0.28466892) + 0.55991073;
        out[i] = av_clipd(out[i], 0, 1);
    }
}

// Whether its components can be read and written one by one here.
static int is_open(const AVPixFmtDescriptor *d) {
    const uint64_t odd = AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BITSTREAM | AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_BAYER |
                         AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_XYZ;
    if (d == NULL || (d->flags & odd) != 0 || d->nb_components < 3) {
        return 0;
    }
    for (int i = 0; i < d->nb_components; i++) {
        const AVComponentDescriptor *of = &d->comp[i];
        if (of->depth != 8 || of->shift != 0) {
            if (of->depth <= 8 || of->shift + of->depth > 16) {
                return 0;
            }
        }
    }
    return 1;
}

// Has a picture that nobody else uses, of a format that `is_open`.
static int hide_ready(AVFrame *f) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
    if (f->format != AV_PIX_FMT_UYYVYY411 && is_open(d)) { // whose Y are not all as far apart as it says
        return av_frame_make_writable(f);
    }
    if (d == NULL || !sws_isSupportedInput(f->format)) {
        return AVERROR(ENOSYS);
    }
    const int is_deep = d->comp[0].depth > 8;
    AVFrame *made = av_frame_alloc();
    SwsContext *sws = sws_alloc_context();
    int rc = made == NULL || sws == NULL ? AVERROR(ENOMEM) : av_frame_copy_props(made, f);
    if (rc >= 0) {
        made->format = is_yuv(f->format) ? (is_deep ? AV_PIX_FMT_YUV444P16LE : AV_PIX_FMT_YUV444P) : is_deep ? AV_PIX_FMT_RGB48LE : AV_PIX_FMT_RGB24;
        made->width = f->width;
        made->height = f->height;
        sws->flags = SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT;
        rc = sws_scale_frame(sws, made, f);
    }
    if (rc >= 0) {
        av_frame_unref(f);
        av_frame_move_ref(f, made);
    }
    sws_free_context(&sws);
    av_frame_free(&made);
    return rc < 0 ? rc : av_frame_make_writable(f);
}

static int hide_one(hider_t *h, const hidden_t *c, AVFrame *f) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
    const double wider = (double)f->width / c->width, higher = (double)f->height / c->height;
    const int is_plain = c->look == PION_FFMPEG_HIDE_PLAIN, of_yuv = is_yuv(f->format);
    double share[4] = {0, 0, 0, 1};
    if (is_plain) {
        colour_in(f, c->colour, share);
        const AVLumaCoefficients *of = of_yuv ? av_csp_luma_coeffs_from_avcsp(f->colorspace) : NULL;
        if (of != NULL) {
            const double kr = av_q2d(of->cr), kb = av_q2d(of->cb), red = share[0], blue = share[2];
            share[0] = kr * red + (1 - kr - kb) * share[1] + kb * blue;
            share[1] = (blue - share[0]) / (2 * (1 - kb));
            share[2] = (red - share[0]) / (2 * (1 - kr));
        }
    }
    const int edges = c->n_xs + c->n_ys;
    av_fast_malloc(&h->row, &h->row_size, (size_t)c->n_xs * sizeof(uint64_t) + (2 * (size_t)f->width + (size_t)edges) * sizeof(*h->row));
    if (h->row == NULL) {
        return AVERROR(ENOMEM);
    }
    uint64_t *sums = (uint64_t *)h->row; // the first, since they have to lie on 8 bytes
    uint32_t *row = (uint32_t *)(sums + c->n_xs), *much = row + f->width;
    int *xs = (int *)(much + f->width), *ys = xs + c->n_xs;
    for (int i = 0; i < d->nb_components; i++) {
        const AVComponentDescriptor *of = &d->comp[i];
        const int is_colour = of_yuv && (i == 1 || i == 2), is_alpha = i == 3;
        const int across = is_colour ? d->log2_chroma_w : 0, down = is_colour ? d->log2_chroma_h : 0;
        const layer_t l = {.data = f->data[of->plane] + of->offset, .line = f->linesize[of->plane], .step = of->step, .is_deep = of->depth > 8,
                           .shift = of->shift, .most = (1 << of->depth) - 1, .width = AV_CEIL_RSHIFT(f->width, across),
                           .height = AV_CEIL_RSHIFT(f->height, down), .across = across, .down = down};
        for (int k = 0; k < edges; k++) {
            xs[k] = k < c->n_xs ? edge_at(c->xs, c->n_xs, k, c->width, f->width, across)
                                : edge_at(c->ys, c->n_ys, k - c->n_xs, c->height, f->height, down);
        }
        const place_t p = {.xs = xs, .ys = ys, .left = xs[0], .right = xs[c->n_xs - 1], .top = ys[0], .bottom = ys[c->n_ys - 1],
                           .x = c->x * wider, .y = c->y * higher, .a = (c->a - HIDE_BEYOND) * wider + HIDE_BEYOND,
                           .b = (c->b - HIDE_BEYOND) * higher + HIDE_BEYOND, .much = c->is_round ? much : NULL};
        if (is_plain || is_alpha) {
            const uint32_t value = layer_value(&l, share[i], is_colour, f->color_range == AVCOL_RANGE_MPEG && !is_alpha);
            for (int x = 0; x < p.right - p.left; x++) {
                row[x] = value;
            }
            for (int y = p.top; y < p.bottom; y++) {
                place_put(&p, &l, y, row);
            }
        } else if (c->look == PION_FFMPEG_HIDE_BLOCKS) {
            hide_blocks(c, &l, &p, row, sums);
        } else {
            const int rc = hide_blur(h, c, &l, &p, row);
            if (rc < 0) {
                return rc;
            }
        }
    }
    return 0;
}

// Paints all that lies on a picture of file `input` that is on screen there from `from_us` until `until_us`.
static int hide(hider_t *h, AVFrame *f, int input, int64_t from_us, int64_t until_us) {
    int rc = 0;
    for (int i = 0, is_ready = 0; i < h->n && rc >= 0; i++) {
        const hidden_t *c = &h->all[i];
        if (c->input != input || c->from_us >= until_us || c->until_us <= from_us) {
            continue;
        }
        if (!is_ready) {
            rc = hide_ready(f);
            is_ready = 1;
        }
        rc = rc < 0 ? rc : hide_one(h, c, f);
    }
    return rc;
}
