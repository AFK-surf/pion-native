// Images that lie on the video for a while, and come, go and move on it: a part of pion_ffmpeg_web.c, included once by it.
//
// One that rests lies on whole pixels of the frame, each of its own on one of those. So what it does to a frame is worked out
// once, for all frames in which it lies there. On its way it lies between them, and is another size in every frame: so there it is
// taken from the image each time. Where it lies when, says `overlayLayout` in web/src/edit.js.

// Where an image lies from frame `number` on, in pixels of the output, and how much of it is seen, up to 1.
typedef struct pose {
    int number;
    float share;
    float x, y, width, height;
} pose_t;
#define POSE_CELLS 6 // as the caller gives them: numbers in this order

// More pixels than any canvas has, in all and on one side, and further away than any picture is wide.
#define OVERLAY_MOST (1 << 26)
#define OVERLAY_SIDE (1 << 16)
#define OVERLAY_FAR 1e7

// What it does to a frame, laid on yuv420p: of each pixel, and of the colours of each four, how much of what is below stays, and
// what comes on top of that, times 255.
typedef struct overlay {
    int64_t from_us, until_us; // in the output
    int given_width, given_height;
    uint8_t *packed;         // the image as it was given, by `pack`; NULL once nothing is made of it any more
    uint8_t *mixed;          // while it is on its way: its alpha, then its light and both colours times that, each by itself; else NULL
    const pose_t *made;      // the one for which all that follows was made, NULL for none
    int x, y, width, height; // all even; without a width nothing of it lies on the frame
    int stride;              // from one row of the light to the next, twice that of the colours
    uint8_t *stays[2];       // of the light and of the colours
    uint16_t *adds[3];
    int nth;              // of all that were given: it lies on those before it
    struct overlay *next; // in the list that it is in
    int n_poses, at;      // `at`: that of the last frame
    pose_t poses[];
} overlay_t;

static void overlay_free(overlay_t *o) {
    free(o->adds[0]); // and what the others point to
    free(o->mixed);
    free(o->packed);
    free(o);
}

static void overlays_free(overlay_t *o) {
    while (o != NULL) {
        overlay_t *next = o->next;
        overlay_free(o);
        o = next;
    }
}

// `n` pixels, those that are alike one after the other as one. An image of words is nearly all of them, and a video can
// have thousands: each piece is a number and that many pixels, or, with the highest bit set, one that is there so many times.
static uint8_t *pack(const uint8_t *rgba, size_t n) {
    size_t size = 0;
    uint8_t *out = NULL;
    for (int writes = 0; writes < 2; writes++) {
        size_t to = 0;
        for (size_t i = 0; i < n;) {
            size_t same = 1;
            while (i + same < n && same < 128 && memcmp(rgba + i * 4, rgba + (i + same) * 4, 4) == 0) {
                same++;
            }
            size_t others = 0;
            while (same < 2 && i + others < n && others < 128 &&
                   (i + others + 1 == n || memcmp(rgba + (i + others) * 4, rgba + (i + others + 1) * 4, 4) != 0)) {
                others++;
            }
            const size_t bytes = same < 2 ? others * 4 : 4;
            if (writes) {
                out[to] = (uint8_t)(same < 2 ? others - 1 : 128 + same - 1);
                memcpy(out + to + 1, rgba + i * 4, bytes);
            }
            to += 1 + bytes;
            i += same < 2 ? others : same;
        }
        size = to;
        if (!writes && (out = malloc(size)) == NULL) {
            return NULL;
        }
    }
    return out;
}

static void unpack(const uint8_t *packed, uint8_t *rgba, size_t n) {
    for (size_t i = 0; i < n;) {
        const size_t many = (size_t)(*packed & 127) + 1;
        if (*packed++ & 128) {
            for (size_t k = 0; k < many; k++) {
                memcpy(rgba + (i + k) * 4, packed, 4);
            }
            packed += 4;
        } else {
            memcpy(rgba + i * 4, packed, many * 4);
            packed += many * 4;
        }
        i += many;
    }
}

static int is_same_place(const pose_t *a, const pose_t *b) {
    return a->x == b->x && a->y == b->y && a->width == b->width && a->height == b->height;
}

// Whether each pixel of the image lies on one of the frame.
static int is_whole_place(const overlay_t *o, const pose_t *p) {
    return p->width == o->given_width && p->height == o->given_height && p->x == floorf(p->x) && p->y == floorf(p->y);
}

// An image with `n` poses of POSE_CELLS numbers each, of which a copy is kept.
static int overlay_new(overlay_t **out, const uint8_t *rgba, int width, int height, const double *poses, int n, int64_t from_us, int64_t until_us) {
    if (rgba == NULL || poses == NULL || n <= 0 || n > INT32_MAX / (int)sizeof(pose_t) || width <= 0 || height <= 0 || width > OVERLAY_SIDE ||
        height > OVERLAY_SIDE || (int64_t)width * height > OVERLAY_MOST || from_us < 0 || until_us <= from_us) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    overlay_t *o = calloc(1, sizeof(*o) + (size_t)n * sizeof(pose_t));
    if (o == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    *o = (overlay_t){.from_us = from_us, .until_us = until_us, .given_width = width, .given_height = height, .n_poses = n};
    int is_ok = 1;
    double before = -1;
    for (int i = 0; i < n && is_ok; i++, poses += POSE_CELLS) {
        const double number = poses[0], share = poses[1], x = poses[2], y = poses[3], w = poses[4], h = poses[5];
        // (none of these is true of what is no number)
        is_ok = number > before && number <= INT32_MAX && number == floor(number) && share >= 0 && share <= 1 && fabs(x) <= OVERLAY_FAR &&
                fabs(y) <= OVERLAY_FAR && w > 0 && w <= OVERLAY_FAR && h > 0 && h <= OVERLAY_FAR;
        before = number;
        if (is_ok) {
            o->poses[i] = (pose_t){(int)number, (float)share, (float)x, (float)y, (float)w, (float)h};
        }
    }
    o->packed = is_ok ? pack(rgba, (size_t)width * (size_t)height) : NULL;
    if (o->packed == NULL) {
        free(o);
        return is_ok ? PION_FFMPEG_E_NOMEM : PION_FFMPEG_E_BAD_ARG;
    }
    *out = o;
    return 0;
}

// How much of it is seen in frame `number`, of 256; they only go on.
static int overlay_share(overlay_t *o, int64_t number) {
    while (o->at + 1 < o->n_poses && o->poses[o->at + 1].number <= number) {
        o->at++;
    }
    return (int)lrintf(o->poses[o->at].share * 256);
}

// The image as it was given, to be freed.
static uint8_t *overlay_unpacked(const overlay_t *o) {
    const size_t n = (size_t)o->given_width * (size_t)o->given_height;
    uint8_t *rgba = malloc(n * 4);
    if (rgba != NULL) {
        unpack(o->packed, rgba, n);
    }
    return rgba;
}

// What a pixel is in studio range, its light and both colours, where `k` says how much light each of its own three gives.
static void overlay_colour(double out[3], const uint8_t *p, const double k[3]) {
    const double light = k[0] * p[0] + k[1] * p[1] + k[2] * p[2];
    out[0] = 16 + light * 219 / 255;
    out[1] = 128 + (p[2] - light) / (2 * (1 - k[2])) * 224 / 255;
    out[2] = 128 + (p[0] - light) / (2 * (1 - k[0])) * 224 / 255;
}

// Makes the place ready in which something of the image can lie between `x` and `right`, `y` and `bottom` of the frame: of all
// that is there everything stays yet.
static int overlay_place(overlay_t *o, int width, int height, double x, double y, double right, double bottom) {
    free(o->adds[0]);
    o->adds[0] = NULL;
    o->made = NULL;
    o->x = (int)floor(av_clipd(x, 0, width) / 2) * 2;
    o->y = (int)floor(av_clipd(y, 0, height) / 2) * 2;
    o->width = (int)ceil(av_clipd(right, 0, width) / 2) * 2 - o->x;
    o->height = (int)ceil(av_clipd(bottom, 0, height) / 2) * 2 - o->y;
    if (o->width <= 0 || o->height <= 0) {
        o->width = o->height = 0;
        return 0;
    }
    o->stride = FFALIGN(o->width, 8); // what is made four at once, colours too, goes on up to there
    const size_t n = (size_t)o->stride * (size_t)o->height;
    uint16_t *adds = calloc(1, n * 2 + n / 4 * 2 * 2 + n + n / 4);
    if (adds == NULL) {
        o->width = o->height = 0;
        return AVERROR(ENOMEM);
    }
    o->adds[0] = adds;
    o->adds[1] = o->adds[0] + n;
    o->adds[2] = o->adds[1] + n / 4;
    o->stays[0] = (uint8_t *)(o->adds[2] + n / 4);
    o->stays[1] = o->stays[0] + n;
    memset(o->stays[0], 255, n + n / 4);
    return 0;
}

// Makes ready what an image does to a frame that lies on whole pixels.
static int overlay_rest(overlay_t *o, const pose_t *p, int width, int height, const double k[3]) {
    const int x = (int)p->x, y = (int)p->y;
    int rc = overlay_place(o, width, height, x, y, (double)x + o->given_width, (double)y + o->given_height);
    if (rc < 0 || o->width == 0) {
        return rc;
    }
    uint8_t *rgba = overlay_unpacked(o);
    if (rgba == NULL) {
        return AVERROR(ENOMEM);
    }
    for (int row = 0; row < o->height; row += 2) {
        for (int col = 0; col < o->width; col += 2) {
            int all = 0;
            double u = 0, v = 0;
            for (int i = 0; i < 4; i++) {
                const int to_x = col + (i & 1), to_y = row + (i >> 1);
                const int at_x = o->x + to_x - x, at_y = o->y + to_y - y;
                if (at_x < 0 || at_y < 0 || at_x >= o->given_width || at_y >= o->given_height) {
                    continue;
                }
                const uint8_t *from = rgba + ((size_t)at_y * (size_t)o->given_width + (size_t)at_x) * 4;
                double of[3];
                overlay_colour(of, from, k);
                const size_t to = (size_t)to_y * (size_t)o->stride + (size_t)to_x;
                o->stays[0][to] = (uint8_t)(255 - from[3]);
                o->adds[0][to] = (uint16_t)lrint(of[0] * from[3]);
                all += from[3];
                u += of[1] * from[3];
                v += of[2] * from[3];
            }
            // The colours of the four are one: that of all of them, each by how much of it is there. As much as goes away comes
            // back, else what is below would get a tint.
            const size_t to = (size_t)(row / 2) * (size_t)(o->stride / 2) + (size_t)(col / 2);
            const int mean = (all + 2) / 4;
            o->stays[1][to] = (uint8_t)(255 - mean);
            o->adds[1][to] = (uint16_t)(all == 0 ? 0 : lrint(u / all * mean));
            o->adds[2][to] = (uint16_t)(all == 0 ? 0 : lrint(v / all * mean));
        }
    }
    free(rgba);
    return 0;
}

// The image as it is taken while it is on its way. All in there is times the alpha: so what lies between two pixels gets nothing
// of the colour that the transparent one of them has.
static uint8_t *overlay_mixed(const overlay_t *o, const double k[3]) {
    const size_t n = (size_t)o->given_width * (size_t)o->given_height;
    uint8_t *mixed = malloc(n * 4);
    const uint8_t *from = o->packed;
    for (size_t i = 0; i < n && mixed != NULL;) {
        const size_t until = i + (*from & 127) + 1, same = *from & 128 ? until - i : 1; // see `pack`
        for (from++; i < until; i += same, from += 4) {
            double of[3];
            overlay_colour(of, from, k);
            memset(mixed + i, from[3], same);
            for (size_t c = 0; c < 3; c++) {
                memset(mixed + (1 + c) * n + i, (int)lrint(of[c] * from[3] / 255), same);
            }
        }
    }
    return mixed;
}

// How much of a pixel lies before a place that is `x` of its widths behind its middle. One within the pixel parts it. One beside
// it, up to a whole pixel away, makes it a little more than all or less than nothing: without that whatever is as fine as words
// would get softer each time that it comes between two pixels. It is as much on either side, and what is more than all or less
// than nothing is cut off in the end: so an edge is seen where it is, however large the image is, and never goes in steps.
#define OVERLAY_SHARP 0.4
static double overlay_until(double x) {
    const double beyond = fabs(x) - 0.5;
    if (beyond <= 0) {
        return 0.5 + x;
    }
    const double all = beyond < 1 ? 1 + OVERLAY_SHARP * beyond * (1 - beyond) : 1;
    return x > 0 ? all : 1 - all;
}

// Of which pixels of the image, `given` of them side by side, each of `count` pixels of the frame is made that begin at number
// `begins`, when all the image lies on `length` of these from `from` on. One of the frame is as wide as `each` of the image, and
// takes just that, so that nothing is lost between two of them and an edge stays where it is at every size. When that is less than
// one, it takes it in two places, which are one apart from end to end, or pixels as large as that would be seen.
static int overlay_line(line_t *l, int is_across, int begins, int count, double from, double length, int given) {
    const double each = given / length, apart = FFMAX(0, 1 - each) / 2;
    l->count = count;
    l->taps = view_taps(each, 0, is_across);
    l->first = malloc((size_t)count * sizeof(*l->first));
    l->weight = malloc((size_t)count * (size_t)l->taps * sizeof(*l->weight));
    if (l->first == NULL || l->weight == NULL) {
        return AVERROR(ENOMEM);
    }
    for (int i = 0; i < count; i++) {
        const double middle = (begins + i + 0.5 - from) * each;
        const int first = (int)floor(middle - 1.5 * FFMAX(1, each));
        int16_t *weight = l->weight + (ptrdiff_t)i * l->taps;
        int rest = VIEW_ONE, largest = 0;
        double before = 0;
        for (int k = 0; k < l->taps; k++) {
            const double x = first + k + 1 - middle;
            const double until = (overlay_until((x - apart) / each) + overlay_until((x + apart) / each)) / 2;
            weight[k] = (int16_t)lrint((until - before) * VIEW_ONE);
            before = until;
            rest -= weight[k];
            largest = weight[k] > weight[largest] ? k : largest;
        }
        weight[largest] = (int16_t)(weight[largest] + rest);
        l->first[i] = av_clip(first, -l->taps, given); // all that lies beside it is as transparent
    }
    return 0;
}

// Four pixels of the result from number `i` on, not yet divided: 255 is that times 1 << 20.
static four_t overlay_sums(const line_t *l, const int16_t *tmp, int i) {
#ifdef __wasm_simd128__
    const which_t sum = (which_t)view_four(l, tmp, i);
#else
    which_t sum = {0};
    for (int k = 0; k < 4 * l->taps; k++) {
        sum[k / l->taps] += l->weight[(ptrdiff_t)i * l->taps + k] * tmp[l->first[i + k / l->taps] + k % l->taps];
    }
#endif
    return __builtin_convertvector(sum, four_t);
}

// Rounded, where nothing is below 0.
static which_t overlay_whole(four_t x) {
    return __builtin_convertvector(x + 0.5f, which_t);
}

static void overlay_put(uint8_t *stays, which_t is) {
    typedef uint8_t bytes_t __attribute__((vector_size(4)));
    const bytes_t bytes = __builtin_convertvector(255 - is, bytes_t);
    memcpy(stays, &bytes, sizeof(bytes));
}

static void overlay_add(uint16_t *adds, four_t x) {
    typedef uint16_t shorts_t __attribute__((vector_size(8)));
    const shorts_t shorts = __builtin_convertvector(overlay_whole(x), shorts_t);
    memcpy(adds, &shorts, sizeof(shorts));
}

// A row of what is done to a frame, out of rows of all that is in `mixed` as high as those of the result. To `shared` it adds how
// much of each pixel is there, and both colours times that.
static void overlay_across(uint8_t *stays, uint16_t *adds, four_t *const shared[3], const line_t *l, int16_t *const tmp[4]) {
    for (int i = 0; i < l->count; i += 4) {
        const four_t alpha = overlay_sums(l, tmp[0], i);
        const which_t any = alpha > four(1 << 19); // half a step of 255
        if (!(any[0] | any[1] | any[2] | any[3])) {
            continue;
        }
        const which_t whole = overlay_whole(between(alpha * (1.f / (1 << 20)), 0, 255));
        const four_t is = __builtin_convertvector(whole, four_t);
        // The colour is worked out by itself: with what was cut off of the alpha it would get a tint at each edge.
        const four_t by = 255 / between(alpha, 1 << 19, 1 << 30);
        overlay_put(stays + i, whole);
        overlay_add(adds + i, between(overlay_sums(l, tmp[1], i) * by, 16, 235) * is);
        shared[0][i / 4] += is;
        shared[1][i / 4] += between(overlay_sums(l, tmp[2], i) * by, 16, 240) * is;
        shared[2][i / 4] += between(overlay_sums(l, tmp[3], i) * by, 16, 240) * is;
    }
}

// Eight numbers, each with the one beside it.
static four_t overlay_pairs(const four_t *x) {
    return __builtin_shufflevector(x[0], x[1], 0, 2, 4, 6) + __builtin_shufflevector(x[0], x[1], 1, 3, 5, 7);
}

// A row of what is done to the colours, each of which four pixels share, by the rule of `overlay_rest`.
static void overlay_colours(uint8_t *stays, uint16_t *u, uint16_t *v, four_t *const shared[3], int count) {
    for (int i = 0; i < count; i += 4) {
        const four_t all = overlay_pairs(shared[0] + i / 2);
        const which_t mean = (overlay_whole(all) + 2) >> 2;
        const four_t by = __builtin_convertvector(mean, four_t) / between(all, 1, 4 * 255);
        overlay_put(stays + i, mean);
        overlay_add(u + i, overlay_pairs(shared[1] + i / 2) * by);
        overlay_add(v + i, overlay_pairs(shared[2] + i / 2) * by);
    }
}

// Makes ready what an image on its way does to a frame, by `across` and `down`.
static int overlay_paint(overlay_t *o, const line_t *across, const line_t *down) {
    const int columns = o->given_width, half = o->stride / 2;
    const size_t n = (size_t)columns * (size_t)o->given_height, long_row = (size_t)columns + 2 * (size_t)across->taps, fours = (size_t)o->stride / 4;
    // Four rows once their height is that of the result, with nothing before them and behind them; and one of the image without anything.
    int16_t *room = calloc(4 * long_row, sizeof(*room));
    uint8_t *empty = calloc((size_t)columns, 1);
    const uint8_t **rows = malloc((size_t)down->taps * sizeof(*rows));
    four_t *shares = av_malloc_array(3 * fours, sizeof(*shares));
    const int is_ok = room != NULL && empty != NULL && rows != NULL && shares != NULL;
    const int from = av_clip(across->first[0], 0, columns), until = av_clip(across->first[across->count - 1] + across->taps, from, columns);
    for (int y = 0; y < down->count && is_ok; y++) {
        int16_t *tmp[4];
        four_t *const shared[3] = {shares, shares + fours, shares + 2 * fours};
        if (y % 2 == 0) {
            memset(shares, 0, 3 * fours * sizeof(*shares));
        }
        const int first = down->first[y];
        if (first < o->given_height && first + down->taps > 0) {
            for (size_t c = 0; c < 4; c++) {
                for (int k = 0; k < down->taps; k++) {
                    const int row = first + k;
                    rows[k] = row >= 0 && row < o->given_height ? o->mixed + c * n + (size_t)row * (size_t)columns : empty;
                }
                tmp[c] = room + c * long_row + across->taps;
                view_down(tmp[c], rows, down->weight + (ptrdiff_t)y * down->taps, down->taps, from, until, 8);
            }
            const size_t to = (size_t)y * (size_t)o->stride;
            overlay_across(o->stays[0] + to, o->adds[0] + to, shared, across, tmp);
        }
        if (y % 2 == 1) {
            const size_t to = (size_t)(y / 2) * (size_t)half;
            overlay_colours(o->stays[1] + to, o->adds[1] + to, o->adds[2] + to, shared, half);
        }
    }
    av_free(shares);
    free(rows);
    free(empty);
    free(room);
    return is_ok ? 0 : AVERROR(ENOMEM);
}

// Makes ready what an image does to a frame that lies between its pixels, or is another size.
static int overlay_move(overlay_t *o, const pose_t *p, int width, int height, const double k[3]) {
    // An edge reaches a pixel and a half far, and as many times further as all is larger than it was given.
    const double beside = 1.5 * FFMAX(1, p->width / o->given_width) + 0.5, above = 1.5 * FFMAX(1, p->height / o->given_height) + 0.5;
    // (smaller than half a pixel it is not seen, and what goes into one of the frame knows an end)
    const int is_seen = p->width >= 0.5f && p->height >= 0.5f;
    int rc = overlay_place(o, is_seen ? width : 0, height, p->x - beside, p->y - above, p->x + p->width + beside, p->y + p->height + above);
    if (rc < 0 || o->width == 0) {
        return rc;
    }
    if (o->mixed == NULL && (o->mixed = overlay_mixed(o, k)) == NULL) {
        return AVERROR(ENOMEM);
    }
    line_t across = {0}, down = {0};
    rc = overlay_line(&across, 1, o->x, o->stride, p->x, p->width, o->given_width);
    if (rc >= 0) {
        rc = overlay_line(&down, 0, o->y, o->height, p->y, p->height, o->given_height);
    }
    if (rc >= 0) {
        rc = overlay_paint(o, &across, &down);
    }
    free(across.first);
    free(across.weight);
    free(down.first);
    free(down.weight);
    return rc;
}

// Makes ready what the image does to frame `number`, of `width` x `height`, where `overlay_share` found its pose.
static int overlay_ready(overlay_t *o, int64_t number, int width, int height, int bt709) {
    const pose_t *p = &o->poses[o->at];
    if (o->made != NULL && is_same_place(o->made, p)) {
        return 0;
    }
    // Light and colours in studio range, in the matrix of the output.
    const AVLumaCoefficients *luma = av_csp_luma_coeffs_from_avcsp(bt709 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M);
    const double k[3] = {av_q2d(luma->cr), av_q2d(luma->cg), av_q2d(luma->cb)};
    int rc = is_whole_place(o, p) ? overlay_rest(o, p, width, height, k) : overlay_move(o, p, width, height, k);
    if (rc < 0) {
        return rc;
    }
    o->made = p;
    int next = o->at + 1; // which lies in another place
    while (next < o->n_poses && is_same_place(p, &o->poses[next])) {
        next++;
    }
    if (next == o->n_poses || o->poses[next].number > number + 1) { // it stays for a while
        free(o->mixed);
        o->mixed = NULL;
    }
    if (next == o->n_poses) {
        free(o->packed);
        o->packed = NULL;
    }
    return 0;
}

// `below` with what lies on it. The sum, at most 65535, is divided by 255 and rounded without a division.
static void lay_row(uint8_t *below, const uint8_t *stays, const uint16_t *adds, int n) {
    for (int i = 0; i < n; i++) {
        const uint16_t v = (uint16_t)(below[i] * stays[i] + adds[i] + 128);
        below[i] = (uint8_t)((uint16_t)(v + (v >> 8)) >> 8);
    }
}

// The same with `share` of 256 of what lies on it.
static void lay_part(uint8_t *below, const uint8_t *stays, const uint16_t *adds, int n, uint32_t share) {
    for (int i = 0; i < n; i++) {
        const uint32_t is = 255 * 256 - (uint32_t)(255 - stays[i]) * share;
        const uint32_t v = (below[i] * is + adds[i] * share + 255 * 128) >> 8;
        below[i] = (uint8_t)((v + 1 + (v >> 8)) >> 8);
    }
}

// Lays what was made ready on a frame, `share` of 256 of it.
static void overlay_lay(const overlay_t *o, AVFrame *f, int share) {
    for (int plane = 0; plane < 3; plane++) {
        const int half = plane > 0;
        const int w = o->width >> half, h = o->height >> half;
        for (int y = 0; y < h; y++) {
            const size_t row = (size_t)y * (size_t)(o->stride >> half);
            uint8_t *below = f->data[plane] + (ptrdiff_t)((o->y >> half) + y) * f->linesize[plane] + (o->x >> half);
            if (share == 256) {
                lay_row(below, o->stays[half] + row, o->adds[plane] + row, w);
            } else {
                lay_part(below, o->stays[half] + row, o->adds[plane] + row, w, (uint32_t)share);
            }
        }
    }
}
