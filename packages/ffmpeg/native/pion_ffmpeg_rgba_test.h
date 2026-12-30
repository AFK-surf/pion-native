// Tests of `pion_ffmpeg_rgba.h`. A part of `pion_ffmpeg_test.c`, included once, behind its helpers. It has loops of its own
// (`static`), so that each kind the processor can run is tested and not only the best one.

#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

// As `crew_share`, but the first pieces wait for each other, so that as many threads as may help really do.
typedef struct {
    crew_plan_t plan;
    crew_piece_t piece;
    void *of;
    int want;
    atomic_int came;
} met_t;
static int plan_met(void *of, int threads) {
    met_t *m = of;
    const int n = m->plan(m->of, threads);
    m->want = FFMIN(threads, n);
    return n;
}
static void piece_met(void *of, int i, int who) {
    met_t *m = of;
    if (i < m->want) {
        atomic_fetch_add(&m->came, 1);
        IN_TIME(&m->came, m->want);
    }
    m->piece(m->of, i, who);
}
static void share_met(crew_t *c, int threads, crew_plan_t plan, crew_piece_t piece, void *of) {
    met_t m = {.plan = plan, .piece = piece, .of = of};
    crew_share(c, threads, plan_met, piece_met, &m);
}

#define RGBA_PLAIN // the plain loops too
#define crew_share share_met
#include "pion_ffmpeg_rgba.h"
#undef crew_share

// ---------------------------------------------------------------------------------------------
// What is exact, in double precision and worked out apart from the code: a cubic curve (-0.6) through the numbers of a
// plane, each of which lies in the middle of what it stands for; made wider for a smaller picture; edges repeated.
// ---------------------------------------------------------------------------------------------

TEST_FAST static double cubic_at(double d) {
    const double a = -0.6;
    d = fabs(d);
    return d < 1 ? (a + 2) * d * d * d - (a + 3) * d * d + 1 : d < 2 ? a * (d * d * d - 5 * d * d + 8 * d - 4) : 0;
}

// `lines` rows of `n` numbers, which stand for `span` pixels, as rows of `m` numbers, turned: row `i` has the numbers `i`.
TEST_FAST static double *resized(double *from, int n, double span, int m, int lines) {
    double *to = malloc(sizeof(double) * (size_t)m * (size_t)lines), wide = FFMAX(1, span / m);
    CHECK(to != NULL);
    for (int i = 0; i < m; i++) {
        double at = (i + 0.5) * span / m - 0.5, all = 0;
        int first = (int)floor(at - 2 * wide), last = (int)ceil(at + 2 * wide);
        for (int k = first; k <= last; k++) {
            all += cubic_at((k - at) / wide);
        }
        for (int l = 0; l < lines; l++) {
            double sum = 0;
            for (int k = first; k <= last; k++) {
                sum += cubic_at((k - at) / wide) / all * from[l * n + av_clip(k, 0, n - 1)];
            }
            to[i * lines + l] = sum;
        }
    }
    free(from);
    return to;
}

typedef struct {
    enum AVPixelFormat format;
    int w, h, full, stride[4];
    const uint8_t *data[4]; // in memory that ends where the last row does
    uint8_t *memory[4];
    const int *table;
} raw_t;

static int raw_number(const raw_t *p, int c, int x, int y) {
    const AVComponentDescriptor *k = &av_pix_fmt_desc_get(p->format)->comp[c];
    const uint8_t *at = p->data[k->plane] + (ptrdiff_t)p->stride[k->plane] * y + x * k->step + k->offset;
    return k->depth > 8 ? AV_RL16(at) >> k->shift : *at;
}

// The colours of `p` at `w` x `h`, not rounded.
static double *exact_rgb(const raw_t *p, int w, int h) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(p->format);
    double *plane[3], *out = malloc(sizeof(double) * 3 * (size_t)w * (size_t)h);
    CHECK(out != NULL);
    for (int c = 0; c < 3; c++) {
        int sx = c ? d->log2_chroma_w : 0, sy = c ? d->log2_chroma_h : 0;
        int pw = AV_CEIL_RSHIFT(p->w, sx), ph = AV_CEIL_RSHIFT(p->h, sy);
        plane[c] = malloc(sizeof(double) * (size_t)pw * (size_t)ph);
        CHECK(plane[c] != NULL);
        for (int i = 0; i < pw * ph; i++) {
            plane[c][i] = c < d->nb_components ? raw_number(p, c, i % pw, i / pw) : 128 << (d->comp[0].depth - 8); // grey
        }
        plane[c] = resized(plane[c], pw, (double)p->w / (1 << sx), w, ph);
        plane[c] = resized(plane[c], ph, (double)p->h / (1 << sy), h, w);
    }
    double step = 1 << (d->comp[0].depth - 8), top = (1 << d->comp[0].depth) - 1; // of 8 bits; the largest number
    double m[4];
    for (int i = 0; i < 4; i++) {
        m[i] = p->table[i] / 65536.0 * (p->full ? 224 / top : 1 / step);
    }
    for (int i = 0; i < w * h; i++) {
        double y = p->full ? plane[0][i] * 255 / top : (plane[0][i] / step - 16) * 255 / 219;
        double u = plane[1][i] - 128 * step, v = plane[2][i] - 128 * step;
        out[i * 3] = y + v * m[0];
        out[i * 3 + 1] = y - u * m[2] - v * m[3];
        out[i * 3 + 2] = y + u * m[1];
    }
    for (int c = 0; c < 3; c++) {
        free(plane[c]);
    }
    return out;
}

// PQ, HLG and the tone curve of BT.2390 as their papers have them, apart from the code and from its tables.
static double exact_pq(double signal) {
    double e = pow(signal, 1 / 78.84375);
    return 10000 * pow(fmax(e - 0.8359375, 0) / (18.8515625 - 18.6875 * e), 1 / 0.1593017578125);
}

static double exact_pq_signal(double light) {
    double y = pow(light / 10000, 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
}

static double exact_hlg(double signal) {
    const double a = 0.17883277, b = 1 - 4 * a, c = 0.5 - a * log(4 * a);
    return signal <= 0.5 ? signal * signal / 3 : (exp((signal - c) / a) + b) / 12;
}

// `rgb`, BT.2020 or that of phones, 0 to 255: from there SDR in sRGB, for a source that ends at `peak` cd/m2.
static void exact_tone(double *rgb, int pixels, int hlg, int p3, double peak) {
    static const double from[2][9] = {{1.660491, -0.587641, -0.072850, -0.124550, 1.132900, -0.008350, -0.018151, -0.100579, 1.118730},
                                      {1.224940, -0.224940, 0, -0.042057, 1.042057, 0, -0.019638, -0.078636, 1.098274}};
    double top = exact_pq_signal(peak), white = exact_pq_signal(203) / top, knee = 1.5 * white - 0.5;
    for (int i = 0; i < pixels; i++) {
        double *c = rgb + i * 3, light[3], out[3], most = 0;
        for (int k = 0; k < 3; k++) {
            double signal = av_clipd(c[k] / 255, 0, 1);
            light[k] = hlg ? exact_hlg(signal) : exact_pq(signal);
        }
        double by = hlg ? peak * pow(0.2627 * light[0] + 0.6780 * light[1] + 0.0593 * light[2], 0.2) : 1;
        for (int k = 0; k < 3; k++) {
            light[k] *= by;
            most = fmax(most, light[k]);
        }
        double e = fmin(exact_pq_signal(most) / top, 1), t = (e - knee) / (1 - knee), now = most;
        if (e > knee) {
            now = exact_pq(top * ((2 * t * t * t - 3 * t * t + 1) * knee + (t * t * t - 2 * t * t + t) * (1 - knee) +
                                  (3 * t * t - 2 * t * t * t) * white));
        }
        for (int k = 0; k < 3; k++) {
            const double *m = from[p3] + k * 3;
            out[k] = most > 0 ? (m[0] * light[0] + m[1] * light[1] + m[2] * light[2]) * now / most / 203 : 0;
        }
        double y = av_clipd(0.2126 * out[0] + 0.7152 * out[1] + 0.0722 * out[2], 0, 1), keep = 1;
        for (int k = 0; k < 3; k++) {
            keep = out[k] < 0 ? fmin(keep, y / (y - out[k])) : out[k] > 1 ? fmin(keep, (1 - y) / (out[k] - y)) : keep;
        }
        for (int k = 0; k < 3; k++) {
            double x = av_clipd(y + keep * (out[k] - y), 0, 1);
            c[k] = 255 * (x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1 / 2.4) - 0.055);
        }
    }
}

typedef struct {
    double mean;
    int most;
} how_far_t;

static how_far_t how_far(const uint8_t *rgba, const double *exact, int pixels) {
    how_far_t a = {0, 0};
    for (int i = 0; i < pixels; i++) {
        EQ(rgba[i * 4 + 3], 255);
        for (int c = 0; c < 3; c++) {
            int off = abs(rgba[i * 4 + c] - av_clip_uint8((int)floor(exact[i * 3 + c] + 0.5)));
            a.mean += off / (3.0 * pixels);
            a.most = FFMAX(a.most, off);
        }
    }
    return a;
}

// ---------------------------------------------------------------------------------------------
// Pictures
// ---------------------------------------------------------------------------------------------

enum { RAW_FILM, RAW_NOISE, RAW_EXTREMES, RAW_KINDS }; // like a film; any number; only the smallest and the largest ones

// Writes number `x`, `y` of component `c`.
static void raw_put(const raw_t *p, int c, int x, int y, int number) {
    const AVComponentDescriptor *k = &av_pix_fmt_desc_get(p->format)->comp[c];
    uint8_t *at = p->memory[k->plane] + (p->data[k->plane] - p->memory[k->plane]);
    at += (ptrdiff_t)p->stride[k->plane] * y + x * k->step + k->offset;
    if (k->depth > 8) {
        AV_WL16(at, number << k->shift);
    } else {
        *at = (uint8_t)number;
    }
}

// Rows lie `gap` bytes further apart than they are long, and upside down in memory with `down`.
static raw_t raw_picture(enum AVPixelFormat format, int w, int h, int full, int matrix, int kind, int gap, int down) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
    raw_t p = {.format = format, .w = w, .h = h, .full = full, .table = sws_getCoefficients(matrix)};
    uint32_t dice = (uint32_t)(w * 31 + h * 7 + kind + 1);
    for (int i = 0; i < av_pix_fmt_count_planes(format); i++) {
        int row = av_image_get_linesize(format, w, i), rows = i ? AV_CEIL_RSHIFT(h, d->log2_chroma_h) : h;
        int pad = d->comp[0].depth > 8;
        size_t size = (size_t)(row + gap) * (size_t)(rows - 1) + (size_t)row;
        p.memory[i] = calloc(1, size + (size_t)pad); // one more, so that numbers of 2 bytes lie at odd addresses
        CHECK(p.memory[i] != NULL);
        p.data[i] = p.memory[i] + pad + (down ? (size_t)(row + gap) * (size_t)(rows - 1) : 0);
        p.stride[i] = down ? -(row + gap) : row + gap;
    }
    for (int c = 0; c < d->nb_components; c++) {
        const AVComponentDescriptor *k = &d->comp[c];
        int pw = c ? AV_CEIL_RSHIFT(w, d->log2_chroma_w) : w, ph = c ? AV_CEIL_RSHIFT(h, d->log2_chroma_h) : h;
        int step = 1 << (k->depth - 8), low = full ? 0 : 16 * step, high = full ? 256 * step - 1 : (c ? 240 : 235) * step;
        for (int i = 0; i < pw * ph; i++) {
            int x = i % pw, y = i / pw;
            dice = dice * 1664525u + 1013904223u;
            double part = (dice >> 8) / 16777216.0;
            if (kind == RAW_FILM) {
                double wave = 0.25 * sin(x * (0.03 + 0.05 * c) + y * 0.04) + 0.2 * sin(y * 0.3 + c) * cos(x * 0.21);
                part = 0.5 + wave + (part - 0.5) * 0.04;
            } else if (kind == RAW_EXTREMES) {
                part = part < 0.5 ? 0 : 1;
            }
            int number = low + (int)(part * (high - low) + 0.5);
            raw_put(&p, c, x, y, number);
        }
    }
    return p;
}

static void raw_free(raw_t *p) {
    for (int i = 0; i < 4; i++) {
        free(p->memory[i]);
    }
}

// By our own loops, `loops` or the best, HDR to SDR as `tone` says if it is not NULL; memory that ends with the picture.
static uint8_t *toned_by_us(const raw_t *p, int w, int h, const rgba_loops_t *loops, const tone_t *tone) {
    uint8_t *out = malloc((size_t)w * (size_t)h * 4);
    rgba_t *c = rgba_open(p->format, p->w, p->h, w, h, p->table, p->full, tone != NULL, 1);
    CHECK(out != NULL && c != NULL);
    tone_t *shared = NULL;
    if (tone != NULL) {
        CHECK(tone_ready(&shared, tone->transfer, tone->primaries, tone->peak));
        rgba_tone(c, shared);
        CHECK(shared->users == 2);
        tone_drop(&shared); // the converter keeps it
    }
    c->loops = loops != NULL ? loops : c->loops;
    memset(out, 1, (size_t)w * (size_t)h * 4);
    for (int i = 0; i < 2; i++) { // the second one with what the first left behind
        EQ(rgba_convert(c, p->data, p->stride, p->h, (turn_t){0}, out, c->threads), 0);
    }
    rgba_free(&c);
    CHECK(c == NULL);
    return out;
}

static uint8_t *by_us(const raw_t *p, int w, int h, const rgba_loops_t *loops) { return toned_by_us(p, w, h, loops, NULL); }

// By swscale alone, as it was done before. NULL: this one does not read the format (NV16 in FFmpeg 5.1).
static uint8_t *by_swscale(const raw_t *p, int w, int h) {
    if (!sws_isSupportedInput(p->format)) {
        return NULL;
    }
    uint8_t *out = malloc((size_t)w * (size_t)h * 4 + 64);
    struct SwsContext *s = sws_getContext(p->w, p->h, p->format, w, h, AV_PIX_FMT_RGBA,
                                          SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, NULL, NULL, NULL);
    CHECK(out != NULL && s != NULL);
    sws_setColorspaceDetails(s, p->table, p->full, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
    uint8_t *planes[4] = {out, NULL, NULL, NULL};
    int strides[4] = {w * 4, 0, 0, 0};
    EQ(sws_scale(s, p->data, p->stride, 0, p->h, planes, strides), h);
    sws_freeContext(s);
    return out;
}

static const enum AVPixelFormat RAW_FORMATS[] = {
    AV_PIX_FMT_YUV420P,     AV_PIX_FMT_YUV422P,     AV_PIX_FMT_YUV444P,     AV_PIX_FMT_NV12,      AV_PIX_FMT_NV21,
    AV_PIX_FMT_NV16,        AV_PIX_FMT_NV24,        AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_YUV422P10LE, AV_PIX_FMT_YUV444P10LE,
    AV_PIX_FMT_P010LE,      AV_PIX_FMT_P210LE,      AV_PIX_FMT_YUV420P12LE, AV_PIX_FMT_YUV420P16LE, AV_PIX_FMT_P016LE,
    AV_PIX_FMT_GRAY8,
};
static const int RAW_MATRICES[] = {SWS_CS_ITU601, SWS_CS_ITU709, SWS_CS_BT2020};

// ---------------------------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------------------------

// Every kind of loop this processor can run, plain C first. Returns how many.
static int all_loops(const rgba_loops_t *kinds[3]) {
    int n = 0;
    kinds[n++] = &rgba_loops_plain;
#if defined(RGBA_SSE2)
    kinds[n++] = &rgba_loops_sse2;
#endif
#if defined(RGBA_AVX2)
    if (__builtin_cpu_supports("avx2")) {
        kinds[n++] = &rgba_loops_avx2;
    }
#endif
#if defined(RGBA_NEON)
    kinds[n++] = &rgba_loops_neon;
#endif
    return n;
}

// The size as it is: no pixel more than one step off, and all processors give the same bytes.
static void test_rgba_exact(void) {
    static const int sizes[][2] = {{1, 1}, {2, 1}, {1, 2}, {3, 5}, {16, 2}, {17, 9}, {31, 13}, {64, 8}, {97, 10}};
    const rgba_loops_t *kinds[3];
    int n = all_loops(kinds);
    for (size_t f = 0; f < FF_ARRAY_ELEMS(RAW_FORMATS); f++) {
        CHECK(rgba_can(RAW_FORMATS[f]));
        for (size_t s = 0; s < FF_ARRAY_ELEMS(sizes); s++) {
            for (int kind = 0; kind < RAW_KINDS * 2; kind++) {
                if (!takes(PLAIN, (int)(f + s) + kind, 5)) { // each size of each format, with some of the pictures
                    continue;
                }
                int w = sizes[s][0], h = sizes[s][1], full = kind % 2, matrix = RAW_MATRICES[(f + s + (size_t)kind) % 3];
                raw_t p = raw_picture(RAW_FORMATS[f], w, h, full, matrix, kind / 2, (int)(s % 3) * 7, (kind + (int)s) % 2);
                double *exact = exact_rgb(&p, w, h);
                uint8_t *first = NULL;
                for (int i = 0; i < n; i++) {
                    uint8_t *got = by_us(&p, w, h, kinds[i]);
                    if (i == 0) {
                        first = got;
                        CHECK(how_far(got, exact, w * h).most <= 1);
                    } else {
                        CHECK(memcmp(got, first, (size_t)w * (size_t)h * 4) == 0);
                        free(got);
                    }
                }
                free(first);
                free(exact);
                raw_free(&p);
            }
        }
    }
    printf("ok rgba exact\n");
}

// No worse than swscale did it alone, at the same size and at others.
static void test_rgba_as_good(void) {
    static const int sizes[][4] = {{96, 54, 96, 54}, {96, 54, 24, 14}, {96, 54, 65, 37}, {48, 28, 96, 56}};
    for (size_t s = 0; s < FF_ARRAY_ELEMS(sizes); s++) {
        double ours = 0, theirs = 0; // of all formats, since one small picture is a matter of chance
        for (size_t f = 0; f < FF_ARRAY_ELEMS(RAW_FORMATS) * 2; f++) {
            if (!takes(PLAIN, (int)(f + s), 7)) {
                continue;
            }
            int full = (int)(f % 2), w = sizes[s][2], h = sizes[s][3];
            raw_t p = raw_picture(RAW_FORMATS[f / 2], sizes[s][0], sizes[s][1], full, RAW_MATRICES[(f + s) % 3], RAW_FILM, 32, 0);
            double *exact = exact_rgb(&p, w, h);
            uint8_t *got = by_us(&p, w, h, NULL), *was = by_swscale(&p, w, h);
            how_far_t a = how_far(got, exact, w * h);
            CHECK(a.most <= (s == 0 ? 1 : 2) && a.mean < 0.06); // the scaling is swscale's
            // That would make it easy: swscale takes the white of 10 bits of full range for 1020, and all grey for full.
            if (!full && was != NULL && !is_grey(p.format)) {
                ours += a.mean;
                theirs += how_far(was, exact, w * h).mean;
            }
            free(got);
            free(was);
            free(exact);
            raw_free(&p);
        }
        if (has_all(PLAIN) && ours > theirs) {
            fprintf(stderr, "%dx%d to %dx%d: %.4f off, swscale %.4f\n", sizes[s][0], sizes[s][1], sizes[s][2], sizes[s][3],
                    ours / FF_ARRAY_ELEMS(RAW_FORMATS), theirs / FF_ARRAY_ELEMS(RAW_FORMATS));
            exit(1);
        }
    }
    printf("ok rgba as good\n");
}

// Whether `got` is `from`, `w` x `h` pixels, turned: rows become columns first, then it is mirrored.
static int is_turned(const uint8_t *got, const uint8_t *from, int w, int h, turn_t turn) {
    const int wide = turn.swap ? h : w, high = turn.swap ? w : h;
    for (int i = 0; i < w * h; i++) {
        int x = turn.swap ? i / w : i % w, y = turn.swap ? i % w : i / w;
        x = turn.flip_x ? wide - 1 - x : x;
        y = turn.flip_y ? high - 1 - y : y;
        if (memcmp(got + (y * wide + x) * 4, from + i * 4, 4) != 0) {
            fprintf(stderr, "%dx%d, turn %d%d%d: pixel %d %d\n", w, h, turn.swap, turn.flip_x, turn.flip_y, i % w, i / w);
            return 0;
        }
    }
    return 1;
}

// A picture that is turned while it is made is the one that is made first, by all eight ways, which one converter does in turn.
static void test_rgba_turned(void) {
    static const int sizes[][2] = {{1, 1},  {1, 37}, {37, 1},  {2, 16},  {3, 17},  {4, 4},
                                   {5, 32}, {16, 2}, {21, 15}, {31, 48}, {64, 33}, {RGBA_BLOCK + 7, 20}};
    static const struct {
        enum AVPixelFormat format;
        int hdr;     // its transfer, 0: SDR
        int smaller; // than the video by this
    } cases[] = {{AV_PIX_FMT_YUV420P, 0, 1},
                 {AV_PIX_FMT_NV12, 0, 1},
                 {AV_PIX_FMT_YUV422P10LE, 0, 1},
                 {AV_PIX_FMT_YUV444P, 0, 1},
                 {AV_PIX_FMT_GRAY8, 0, 1},
                 {AV_PIX_FMT_YUV420P10LE, AVCOL_TRC_ARIB_STD_B67, 1},
                 {AV_PIX_FMT_P010LE, AVCOL_TRC_SMPTE2084, 1},
                 {AV_PIX_FMT_NV12, 0, 2},
                 {AV_PIX_FMT_YUV420P10LE, AVCOL_TRC_ARIB_STD_B67, 2}};
    for (size_t k = 0; k < FF_ARRAY_ELEMS(cases); k++) {
        tone_t *tone = NULL;
        CHECK(cases[k].hdr == 0 || tone_ready(&tone, cases[k].hdr, AVCOL_PRI_BT2020, 1000));
        for (size_t s = 0; s < FF_ARRAY_ELEMS(sizes); s++) {
            const int w = sizes[s][0], h = sizes[s][1], by = cases[k].smaller;
            raw_t p = raw_picture(cases[k].format, w * by, h * by, 0, SWS_CS_BT2020, RAW_FILM, (int)s, 0);
            rgba_t *c = rgba_open(p.format, p.w, p.h, w, h, p.table, p.full, tone != NULL, 1);
            CHECK(c != NULL);
            if (tone != NULL) {
                rgba_tone(c, tone);
            }
            uint8_t *flat = NULL;
            for (int way = 0; way < 8; way++) {
                const turn_t turn = {way >> 2, way >> 1 & 1, way & 1};
                uint8_t *got = malloc((size_t)w * (size_t)h * 4); // it ends with the picture
                CHECK(got != NULL);
                EQ(rgba_convert(c, p.data, p.stride, p.h, turn, got, c->threads), 0);
                if (way == 0) {
                    flat = got;
                    continue;
                }
                CHECK(is_turned(got, flat, w, h, turn));
                free(got);
            }
            free(flat);
            rgba_free(&c);
            raw_free(&p);
        }
        tone_drop(&tone);
    }
    printf("ok rgba turned\n");
}

// How many threads to use at the boundary, and which pictures the change leaves alone.
static void test_rgba_ahead(void) {
    rgba_t movie = {.w = 3840, .h = 2160, .depth = 8, .threads = 4};
    EQ(rgba_playback_threads(&movie, 900000, 33333, PION_FFMPEG_UNKNOWN), 0);
    EQ(rgba_playback_threads(&movie, 900000, 33333, 800002), 4);
    EQ(rgba_playback_threads(&movie, 900000, 33333, 800001), 1);
    EQ(rgba_playback_threads(&movie, 900000, 33333, 900001), 4);
    EQ(rgba_playback_threads(&movie, 900000, 0, 850000), 4);
    EQ(rgba_playback_threads(&movie, 900000, 500000, 600000), 1);
    EQ(rgba_playback_threads(NULL, 900000, 33333, 0), 0);
    EQ(rgba_playback_threads(&movie, INT64_MIN + 1, 33333, 2), 4);
    movie.w = 4096;
    movie.h = 2049;
    EQ(rgba_playback_threads(&movie, 900000, 33333, 0), 0);
    movie.h = 1024;
    EQ(rgba_playback_threads(&movie, 900000, 33333, 0), 0);
    movie.h = 2048;
    EQ(rgba_playback_threads(&movie, 900000, 33333, 0), 1);
    movie.depth = 10;
    EQ(rgba_playback_threads(&movie, 900000, 33333, 0), 0);
    movie.depth = 8;
    movie.hdr = 1;
    EQ(rgba_playback_threads(&movie, 900000, 33333, 0), 0);
    movie.hdr = 0;
    movie.threads = 2;
    EQ(rgba_playback_threads(&movie, 900000, 33333, 0), 0);
}

// A picture that several threads make is the one that a single thread makes, by all eight ways.
static void test_rgba_threads(void) {
    test_rgba_ahead();
    static const int sizes[][2] = {{1, RGBA_PIECE + 1}, {37, RGBA_PIECE * 2}, {64, RGBA_PIECE * 3 + 1}, {RGBA_BLOCK + 7, 200}};
    static const struct {
        enum AVPixelFormat format;
        int hdr;     // its transfer, 0: SDR
        int smaller; // than the video by this
    } cases[] = {{AV_PIX_FMT_YUV420P, 0, 1},       {AV_PIX_FMT_YUV422P10LE, 0, 1},
                 {AV_PIX_FMT_GRAY8, 0, 1},         {AV_PIX_FMT_P010LE, AVCOL_TRC_SMPTE2084, 1},
                 {AV_PIX_FMT_NV12, 0, 2},          {AV_PIX_FMT_YUV420P10LE, AVCOL_TRC_ARIB_STD_B67, 2}};
    for (size_t k = 0; k < FF_ARRAY_ELEMS(cases) * FF_ARRAY_ELEMS(sizes); k++) {
        if (!takes(PLAIN, (int)k, 5)) {
            continue;
        }
        const int *size = sizes[k % FF_ARRAY_ELEMS(sizes)], w = size[0], h = size[1];
        const int hdr = cases[k / FF_ARRAY_ELEMS(sizes)].hdr, by = cases[k / FF_ARRAY_ELEMS(sizes)].smaller;
        const size_t bytes = (size_t)w * (size_t)h * 4;
        raw_t p = raw_picture(cases[k / FF_ARRAY_ELEMS(sizes)].format, w * by, h * by, 0, SWS_CS_BT2020, RAW_FILM, (int)k, 0);
        tone_t *tone = NULL;
        uint8_t *want[8];
        CHECK(hdr == 0 || tone_ready(&tone, hdr, AVCOL_PRI_BT2020, 1000));
        for (int threads = 1; threads <= CREW_MOST; threads += WITH_ASAN || WITH_TSAN ? CREW_MOST - 1 : 1) { // which is slow
            rgba_t *c = rgba_open(p.format, p.w, p.h, w, h, p.table, p.full, tone != NULL, threads);
            CHECK(c != NULL);
            if (tone != NULL) {
                rgba_tone(c, tone);
            }
            for (int way = 0; way < 8; way++) {
                uint8_t *got = malloc(bytes); // it ends with the picture
                CHECK(got != NULL);
                memset(got, 1, bytes);
                const turn_t turn = {way >> 2, way >> 1 & 1, way & 1};
                EQ(rgba_convert(c, p.data, p.stride, p.h, turn, got, c->threads), 0);
                if (threads == 1) {
                    want[way] = got;
                    continue;
                }
                CHECK(memcmp(got, want[way], bytes) == 0);
                if (threads == CREW_MOST) { // switch back to one on the same converter
                    memset(got, 1, bytes);
                    EQ(rgba_convert(c, p.data, p.stride, p.h, turn, got, 1), 0);
                    CHECK(memcmp(got, want[way], bytes) == 0);
                }
                free(got);
            }
            rgba_free(&c);
        }
        for (int way = 0; way < 8; way++) {
            free(want[way]);
        }
        tone_drop(&tone);
        raw_free(&p);
    }
    EQ(atomic_load(&g_crew_there), 0);
    printf("ok rgba threads\n");
}

// HDR as SDR: near the formulas, and the same bytes on all processors, for any width (blocks are of RGBA_BLOCK pixels).
static void test_rgba_tone(void) {
    static const enum AVPixelFormat formats[] = {AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_P010LE,  AV_PIX_FMT_YUV422P10LE,
                                                 AV_PIX_FMT_YUV444P12LE, AV_PIX_FMT_YUV420P, AV_PIX_FMT_GRAY8};
    static const int widths[] = {1, 7, RGBA_BLOCK, RGBA_BLOCK + 1, RGBA_BLOCK * 2 + 19};
    const rgba_loops_t *kinds[3];
    int n = all_loops(kinds);
    for (int i = 0; i < 6 * 2 * RAW_KINDS; i++) {
        if (!takes(PLAIN, i, 7)) {
            continue;
        }
        int hlg = i % 2, p3 = i % 3 == 0, kind = i / 12, w = widths[(i + kind) % 5], h = 6;
        tone_t tone = {.transfer = hlg ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084,
                       .primaries = p3 ? AVCOL_PRI_SMPTE432 : AVCOL_PRI_BT2020,
                       .peak = hlg || i % 4 == 0 ? 1000 : 4000};
        raw_t p = raw_picture(formats[i / 2 % 6], w, h, i % 7 == 0, SWS_CS_BT2020, kind, 5, i % 2);
        double *exact = exact_rgb(&p, w, h);
        exact_tone(exact, w * h, hlg, p3, tone.peak);
        uint8_t *first = toned_by_us(&p, w, h, kinds[0], &tone);
        how_far_t a = how_far(first, exact, w * h);
        if (a.mean > 0.2 || (kind == RAW_FILM && a.most > 3)) {
            fprintf(stderr, "tone %d: %.4f off, at most %d\n", i, a.mean, a.most);
            exit(1);
        }
        for (int k = 1; k < n; k++) {
            uint8_t *got = toned_by_us(&p, w, h, kinds[k], &tone);
            CHECK(memcmp(got, first, (size_t)w * (size_t)h * 4) == 0);
            free(got);
        }
        free(first);
        free(exact);
        raw_free(&p);
    }
    // To another size, where swscale's part is as good as in SDR.
    raw_t p = raw_picture(AV_PIX_FMT_YUV420P10LE, 160, 90, 0, SWS_CS_BT2020, RAW_FILM, 0, 0);
    const tone_t tone = {.transfer = AVCOL_TRC_SMPTE2084, .primaries = AVCOL_PRI_BT2020, .peak = 1000};
    double *exact = exact_rgb(&p, 64, 36);
    exact_tone(exact, 64 * 36, 0, 0, 1000);
    uint8_t *got = toned_by_us(&p, 64, 36, NULL, &tone);
    CHECK(how_far(got, exact, 64 * 36).mean < 0.2);
    free(got);
    free(exact);
    raw_free(&p);
    printf("ok rgba tone\n");
}

#if !WITH_TSAN
// Grey stays grey, white is 255 and black 0, in every depth and range.
static void test_rgba_grey(void) {
    for (size_t f = 0; f < FF_ARRAY_ELEMS(RAW_FORMATS); f++) {
        for (int full = 0; full < 2; full++) {
            const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(RAW_FORMATS[f]);
            const AVComponentDescriptor *k = &d->comp[0];
            int numbers = FFMIN(1 << k->depth, 4096), step = (1 << k->depth) / numbers, one = 1 << (k->depth - 8);
            raw_t p = raw_picture(RAW_FORMATS[f], numbers, 2, full, SWS_CS_ITU709, RAW_FILM, 0, 0);
            for (int c = 0; c < d->nb_components; c++) {
                int pw = c ? AV_CEIL_RSHIFT(numbers, d->log2_chroma_w) : numbers;
                int ph = c ? AV_CEIL_RSHIFT(2, d->log2_chroma_h) : 2;
                for (int i = 0; i < pw * ph; i++) {
                    int x = i % pw, number = c ? 128 * one : x == numbers - 1 ? (1 << k->depth) - 1 : x * step;
                    raw_put(&p, c, x, i / pw, number);
                }
            }
            uint8_t *got = by_us(&p, numbers, 2, NULL);
            for (int x = 0; x < numbers * 2; x++) {
                int number = raw_number(&p, 0, x % numbers, x / numbers);
                double want = full ? number * 255.0 / ((1 << k->depth) - 1) : ((double)number / one - 16) * 255 / 219;
                CHECK(got[x * 4] == got[x * 4 + 1] && got[x * 4] == got[x * 4 + 2]);
                CHECK(fabs(got[x * 4] - av_clipd(want, 0, 255)) < 0.52);
            }
            EQ(got[0], 0);
            EQ(got[numbers * 4 - 1], 255);
            EQ(got[numbers * 4 - 4], 255);
            free(got);
            raw_free(&p);
        }
    }
    printf("ok rgba grey\n");
}

// Everything else is left to swscale: other shapes, an alpha, numbers with the high byte first.
static void test_rgba_left(void) {
    static const enum AVPixelFormat others[] = {
        AV_PIX_FMT_NONE,     AV_PIX_FMT_GRAY10LE, AV_PIX_FMT_YUV410P,   AV_PIX_FMT_YUV411P,
        AV_PIX_FMT_YUV440P,  AV_PIX_FMT_YUYV422, AV_PIX_FMT_UYVY422,    AV_PIX_FMT_YUVA420P,
        AV_PIX_FMT_GBRP,     AV_PIX_FMT_RGB24,   AV_PIX_FMT_GBRP10LE,   AV_PIX_FMT_PAL8,
        AV_PIX_FMT_P010BE,   AV_PIX_FMT_YUV420P9BE, AV_PIX_FMT_YUV420P10BE, AV_PIX_FMT_VIDEOTOOLBOX,
    };
    for (size_t i = 0; i < FF_ARRAY_ELEMS(others); i++) {
        CHECK(!rgba_can(others[i]));
    }
    // Whatever FFmpeg has that is taken: it comes out right.
    for (const AVPixFmtDescriptor *d = av_pix_fmt_desc_next(NULL); d != NULL; d = av_pix_fmt_desc_next(d)) {
        enum AVPixelFormat format = av_pix_fmt_desc_get_id(d);
        if (rgba_can(format)) {
            int sizes = strncmp(d->name, "yuvj", 4) == 0 ? 1 : 2; // the reader gives those by their plain name
            for (int larger = 0; larger < sizes; larger++) { // larger: swscale has to read it too
                int w = larger ? 96 : 21, h = larger ? 56 : 7;
                raw_t p = raw_picture(format, larger ? 48 : 21, larger ? 28 : 7, 0, SWS_CS_ITU709, larger ? RAW_FILM : RAW_NOISE, 3, 0);
                double *exact = exact_rgb(&p, w, h);
                uint8_t *got = by_us(&p, w, h, NULL);
                CHECK(how_far(got, exact, w * h).most <= 1 + larger);
                free(got);
                free(exact);
                raw_free(&p);
            }
        }
    }
    printf("ok rgba left\n");
}

// The first picture of `data`, raw ones of `format`, `w` x `h`, at `width` (0: as it is).
static int64_t raw_read(const uint8_t *data, int64_t len, const char *format, int w, int h, int width, int deep, uint8_t **out) {
    char list[128];
    int64_t cfg[PION_FFMPEG_RCFG_CELLS + 32], info[9];
    snprintf(list, sizeof(list), "rawvideo|pixel_format|%s|video_size|%dx%d|framerate|25", format, w, h);
    memcpy(cfg, say_input(1, 0, list), sizeof(cfg));
    cfg[PION_FFMPEG_RCFG_WIDTH] = width;
    cfg[PION_FFMPEG_RCFG_DEEP] = deep;
    int64_t r = pion_ffmpeg_reader_open_bytes(data, len, cfg);
    CHECK(r > 0);
    int64_t got = pion_ffmpeg_reader_next(r, out, info);
    if (got < 0) {
        char said[256];
        pion_ffmpeg_strerror((int32_t)got, said, sizeof(said)); // what it says is of this thread's last call
        CHECK(strstr(said, format) != NULL && strstr(said, av_version_info()) != NULL);
        CHECK(strstr(said, "such as yuv420p") != NULL); // what to do, to its last word
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    return got;
}

// Pictures with U and V in one plane, at any size and depth: the same as with the numbers in three planes, also where
// swscale reads no pairs (NV16 in FFmpeg 5.1, NV20 before 8.0). What it cannot read at all is named.
static void test_rgba_pairs(void) {
    if (!has_demuxer("rawvideo")) {
        return;
    }
    static const enum AVPixelFormat both[][2] = {
        {AV_PIX_FMT_NV16, AV_PIX_FMT_YUV422P},       {AV_PIX_FMT_NV20LE, AV_PIX_FMT_YUV422P10LE},
        {AV_PIX_FMT_NV20BE, AV_PIX_FMT_YUV422P10BE}, {AV_PIX_FMT_NV24, AV_PIX_FMT_YUV444P},
    };
    enum { LEN = W * H * 2 * 3 };
    static uint8_t data[2][LEN + 64];
    for (size_t f = 0; f < FF_ARRAY_ELEMS(both); f++) {
        int64_t len = 0;
        for (int k = 0; k < 2; k++) {
            const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(both[f][k]);
            uint8_t *planes[4];
            int strides[4];
            len = av_image_get_buffer_size(both[f][k], W, H, 1);
            CHECK(len > 0 && len <= LEN && av_image_fill_arrays(planes, strides, data[k], both[f][k], W, H, 1) == len);
            for (int i = 0; i < 3 * W * H; i++) {
                int c = i / (W * H), x = i % W, y = i / W % H;
                if (c > 0 && x >= AV_CEIL_RSHIFT(W, d->log2_chroma_w)) {
                    continue;
                }
                const AVComponentDescriptor *to = &d->comp[c];
                uint8_t *at = planes[to->plane] + (ptrdiff_t)strides[to->plane] * y + x * to->step + to->offset;
                int number = 64 + (x * (c + 2) + y * 3 + c * 40) % 128;
                if (to->depth == 8) {
                    *at = (uint8_t)number;
                } else if ((d->flags & AV_PIX_FMT_FLAG_BE) != 0) {
                    AV_WB16(at, number * 4 + 1);
                } else {
                    AV_WL16(at, number * 4 + 1);
                }
            }
        }
        for (int kind = 0; kind < 6; kind++) {
            const int width = (const int[]){0, W / 2 - 1, W * 2}[kind / 2];
            uint8_t *got = NULL, *want = NULL;
            int64_t n = raw_read(data[0], len, av_get_pix_fmt_name(both[f][0]), W, H, width, kind % 2, &got);
            CHECK(n > 0);
            EQ(raw_read(data[1], len, av_get_pix_fmt_name(both[f][1]), W, H, width, kind % 2, &want), n);
            CHECK(memcmp(got, want, (size_t)n) == 0);
            pion_ffmpeg_free(got);
            pion_ffmpeg_free(want);
        }
    }
    int refused = 0;
    static uint8_t any[W * H * 32];
    for (const AVPixFmtDescriptor *d = av_pix_fmt_desc_next(NULL); d != NULL; d = av_pix_fmt_desc_next(d)) {
        enum AVPixelFormat format = av_pix_fmt_desc_get_id(d);
        int64_t len = (d->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0 ? 0 : av_image_get_buffer_size(format, W, H, 1);
        if (len > 0 && !sws_isSupportedInput(format) && len <= (int64_t)sizeof(any)) {
            uint8_t *got = NULL;
            int64_t n = raw_read(any, len, d->name, W, H, W / 2, 0, &got);
            CHECK(n > 0 || n == AVERROR(ENOSYS));
            refused += n < 0;
            pion_ffmpeg_free(got);
        }
    }
    printf("ok rgba pairs, and %d formats refused\n", refused);
}

enum { BAR = 16 }; // the pictures of what follows are bars, so many pixels wide

// How far the middle of bar `i` of `bars` is from the colour `r`, `g`, `b`, in steps of 8 bits.
static double bar_off(const uint8_t *rgba, int w, int h, int deep, int bars, int i, double r, double g, double b) {
    const double want[4] = {r, g, b, 1};
    const uint8_t *at = rgba + ((int64_t)(h / 2) * w + (2 * i + 1) * w / (2 * bars)) * (deep ? 8 : 4);
    double most = 0;
    for (int k = 0; k < 4; k++) {
        most = fmax(most, fabs((deep ? AV_RN16(at + k * 2) / 257.0 : at[k]) - 255 * want[k]));
    }
    return most;
}

// The colours of digital cinema, as FFmpeg means them: the light of BT.709 with a gamma of 2.2, as XYZ with one of 2.6.
static void exact_xyz(const double *rgb, int *xyz) {
    static const double of[3][3] = {{0.4124564, 0.3575761, 0.1804375}, {0.2126729, 0.7151522, 0.0721750}, {0.0193339, 0.1191920, 0.9503041}};
    for (int i = 0; i < 3; i++) {
        double sum = 0;
        for (int k = 0; k < 3; k++) {
            sum += of[i][k] * pow(rgb[k], 2.2);
        }
        xyz[i] = (int)lrint(4095 * pow(sum, 1 / 2.6));
    }
}

// They are no YUV, though they look like it: swscale makes RGB of them by itself, and with the matrix for a picture of 720
// lines on top green came out as 10 199 20 instead of 26 230 26. Read at both depths and sizes, and written.
static void test_rgba_xyz(void) {
    enum { BARS = 8, GREYS = 4, WIDE = BAR * BARS, LINES = 720 };
    static const double colours[BARS][3] = {{0, 0, 0},       {0.25, 0.25, 0.25}, {0.5, 0.5, 0.5}, {0.95, 0.95, 0.95}, // white has a Z above 1
                                            {0.9, 0.1, 0.1}, {0.1, 0.9, 0.1},    {0.1, 0.1, 0.9}, {0.8, 0.6, 0.5}};
    if (!has_demuxer("rawvideo") || !has_muxer("rawvideo")) {
        return;
    }
    static uint8_t film[WIDE * LINES * 6], rgba[WIDE * LINES * 8];
    char path[512];
    at(path, "film.xyz");
    for (int kind = 0; kind < 8; kind++) {
        const int h = kind % 2 ? LINES : 48, deep = kind / 2 % 2, be = kind / 4;
        const char *format = be ? "xyz12be" : "xyz12le";
        int xyz[3] = {0};
        for (int i = 0; i < WIDE * h; i++) {
            const double *c = colours[i % WIDE / BAR];
            if (i % BAR == 0) {
                exact_xyz(c, xyz);
            }
            for (int k = 0; k < 4; k++) {
                if (deep) {
                    AV_WN16(rgba + i * 8 + k * 2, (uint16_t)lrint(k == 3 ? 65535 : 65535 * c[k]));
                } else {
                    rgba[i * 4 + k] = (uint8_t)lrint(k == 3 ? 255 : 255 * c[k]);
                }
                if (k < 3) {
                    film[i * 6 + k * 2 + be] = (uint8_t)(xyz[k] << 4);
                    film[i * 6 + k * 2 + !be] = (uint8_t)(xyz[k] >> 4);
                }
            }
        }
        const int64_t len = (int64_t)WIDE * h * 6;
        for (int half = 0; half < 2; half++) {
            uint8_t *got = NULL;
            EQ(raw_read(film, len, format, WIDE, h, WIDE >> half, deep, &got), (WIDE >> half) * (int64_t)(h >> half) * (deep ? 8 : 4));
            for (int i = 0; i < BARS; i++) {
                const double *c = colours[i], most = !deep ? 1.01 : i < GREYS ? 0.4 : 1; // FFmpeg before 9 has rough tables of it
                CHECK(bar_off(got, WIDE >> half, h >> half, deep, BARS, i, c[0], c[1], c[2]) < most);
            }
            pion_ffmpeg_free(got);
        }
        char names[64];
        const int64_t names_len = snprintf(names, sizeof(names), "rawvideo%c%crawvideo%c%s%c", 0, 0, 0, format, 0) + 1;
        const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, WIDE, h, FPS, 1, 0, 1, 0, 0, 0, 0, 0, deep};
        int64_t f = writer(path, names, names_len, cfg), n = 0;
        CHECK(f > 0);
        EQ(pion_ffmpeg_writer_video(f, rgba, (int64_t)WIDE * h * (deep ? 8 : 4), -1), 1);
        CHECK(pion_ffmpeg_writer_finish(f) == 0 && pion_ffmpeg_writer_close(f) == 0);
        uint8_t *made = slurp(path, &n);
        EQ(n, len);
        for (int i = 0; i < BARS * 3; i++) { // numbers of 12 bits; from 8 bits swscale makes a white of 65280 of 65535 first
            const int64_t number = ((int64_t)(h / 2) * WIDE + i / 3 * BAR + BAR / 2) * 6 + i % 3 * 2;
            const int off = (be ? AV_RB16(made + number) - AV_RB16(film + number) : AV_RL16(made + number) - AV_RL16(film + number)) / 16;
            CHECK(abs(off) <= (deep ? 4 : 24));
        }
        free(made);
        CHECK(unlink(path) == 0);
    }
    printf("ok rgba xyz\n");
}

// A film of one grey picture in four bars of 16 pixels, which says `range` of itself; the numbers are of that range, or of
// full where it says nothing: black, a quarter, half and white, as near as they get. `part` is what each then is.
static void grey_film(const char *path, enum AVPixelFormat format, enum AVColorRange range, double *part) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
    const int depth = d->comp[0].depth, limited = range == AVCOL_RANGE_MPEG;
    const int black = limited ? 16 << (depth - 8) : 0, white = limited ? 235 << (depth - 8) : (1 << depth) - 1;
    AVFormatContext *out = NULL;
    AVCodecContext *c = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_FFV1));
    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(c != NULL && f != NULL && pkt != NULL && avformat_alloc_output_context2(&out, NULL, "matroska", path) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    c->width = f->width = BAR * 4;
    c->height = f->height = BAR;
    c->pix_fmt = f->format = format;
    c->color_range = f->color_range = range;
    c->time_base = st->time_base = (AVRational){1, 25};
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    c->thread_count = 1;
    EQ(avcodec_open2(c, NULL, NULL), 0);
    EQ(avcodec_parameters_from_context(st->codecpar, c), 0);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    EQ(av_frame_get_buffer(f, 0), 0);
    for (int i = 0; i < BAR * 4 * BAR; i++) {
        const int x = i % (BAR * 4), bar = x / BAR, number = black + (int)lrint((white - black) * (bar == 3 ? 1 : bar / 4.0));
        uint8_t *to = f->data[0] + f->linesize[0] * (i / (BAR * 4)) + x * d->comp[0].step;
        if (depth > 8) {
            AV_WL16(to, number);
        } else {
            to[0] = (uint8_t)number;
        }
        if (d->nb_components == 2) {
            to[d->comp[1].offset] = 255; // nothing shows through
        }
        part[bar] = (double)(number - black) / (white - black);
    }
    f->pts = 0;
    tc_put(out, c, st, f, pkt);
    tc_put(out, c, st, NULL, pkt);
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avcodec_free_context(&c);
    av_frame_free(&f);
    av_packet_free(&pkt);
}

// A grey film is of limited range if it says so, and else of full, at every depth and size: black is 0 and white 255. What
// the writer makes is of full range and says so, since HEVC and AV1 that do not count as limited.
static void test_rgba_grey_film(void) {
    static const enum AVPixelFormat formats[] = {AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY10LE, AV_PIX_FMT_GRAY16LE, AV_PIX_FMT_YA8};
    static const enum AVColorRange ranges[] = {AVCOL_RANGE_MPEG, AVCOL_RANGE_JPEG, AVCOL_RANGE_UNSPECIFIED};
    char path[512];
    at(path, "grey.mkv");
    for (int i = 0; i < 4 * 3; i++) {
        double part[4];
        grey_film(path, formats[i / 3], ranges[i % 3], part);
        for (int kind = 0; kind < 4; kind++) {
            const int deep = kind % 2, w = BAR * 4 >> kind / 2, h = BAR >> kind / 2;
            int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, w, 0, 0, 0, 1}, info[9];
            cfg[PION_FFMPEG_RCFG_DEEP] = deep;
            int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
            CHECK(r > 0);
            uint8_t *got;
            EQ(pion_ffmpeg_reader_next(r, &got, info), (int64_t)w * h * (deep ? 8 : 4));
            for (int k = 0; k < 4; k++) {
                double off = bar_off(got, w, h, deep, 4, k, part[k], part[k], part[k]);
                CHECK(off < (deep ? 0.02 : 0.52) && (off == 0 || (k != 0 && k != 3)));
            }
            pion_ffmpeg_free(got);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        CHECK(unlink(path) == 0);
    }
    for (int deep = 0; deep < 2; deep++) {
        const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0, 0, 0, deep};
        static uint8_t rgba[W * H * 8];
        static tc_seen_t seen;
        int64_t f = deep ? writer(path, NAMES("matroska\0\0ffv1\0gray16le\0"), cfg) : writer(path, NAMES("matroska\0\0ffv1\0gray\0"), cfg);
        CHECK(f > 0);
        EQ(pion_ffmpeg_writer_video(f, rgba, W * H * (deep ? 8 : 4), -1), 1);
        CHECK(pion_ffmpeg_writer_finish(f) == 0 && pion_ffmpeg_writer_close(f) == 0);
        tc_see(path, &seen);
        CHECK(seen.n == 1 && seen.format == (deep ? AV_PIX_FMT_GRAY16LE : AV_PIX_FMT_GRAY8) && seen.range == AVCOL_RANGE_JPEG);
        CHECK(unlink(path) == 0);
    }
    printf("ok rgba grey film\n");
}

#if defined(PION_FFMPEG_TESTING)
void pion_ffmpeg_test_no_scaler(int fails);
#else
static void pion_ffmpeg_test_no_scaler(int fails) { (void)fails; }
#endif

// An even grey as JPEG, whose first plane is larger than those of the colours: twice as wide and tall with 0x22 (4:2:0),
// twice as tall with 0x12 (4:4:0). Every block is two codes of one bit.
static void put_jpeg(FILE *f, int w, int h, uint8_t larger) {
    uint8_t b[512] = {0xff, 0xd8, 0xff, 0xdb, 0, 67, 0}, *p = b + 7;
    memset(p, 1, 64);
    p += 64;
    const uint8_t size[] = {0xff, 0xc0, 0, 17, 8, 0, (uint8_t)h, 0, (uint8_t)w, 3};
    memcpy(p, size, sizeof(size));
    p += sizeof(size);
    for (int i = 0; i < 3; i++) {
        *p++ = (uint8_t)(i + 1);
        *p++ = i == 0 ? larger : 0x11;
        *p++ = 0;
    }
    for (int ac = 0; ac < 2; ac++) { // one code, `0`, for 0: no difference, and the end of the block
        const uint8_t table[22] = {0xff, 0xc4, 0, 20, (uint8_t)(ac << 4), 1};
        memcpy(p, table, sizeof(table));
        p += sizeof(table);
    }
    const uint8_t scan[] = {0xff, 0xda, 0, 12, 3};
    memcpy(p, scan, sizeof(scan));
    p += sizeof(scan);
    for (int i = 0; i < 3; i++) {
        *p++ = (uint8_t)(i + 1);
        *p++ = 0;
    }
    *p++ = 0;
    *p++ = 63;
    *p++ = 0;
    int times = (larger >> 4) * (larger & 15), blocks = w * h / (64 * times) * (times + 2);
    p += (blocks * 2 + 7) / 8;
    *p++ = 0xff;
    *p++ = 0xd9;
    CHECK(p <= b + sizeof(b) && fwrite(b, 1, (size_t)(p - b), f) == (size_t)(p - b));
}

#if defined(PION_FFMPEG_TESTING)
// What is lent for a picture is not taken back once the reader needed another, not even when it got none.
static void test_rgba_late_change(void) {
    if (av_find_input_format("mjpeg") == NULL) { // a small build may leave it out
        printf("skipped: rgba late change, no mjpeg here\n");
        return;
    }
    char path[512];
    FILE *f = fopen(at(path, "change.mjpg"), "wb");
    CHECK(f != NULL);
    enum { OURS = 0x22, SWSCALES = 0x12 }; // who makes RGBA of it
    put_jpeg(f, 32, 32, OURS);
    put_jpeg(f, 32, 32, SWSCALES);
    put_jpeg(f, 32, 16, SWSCALES);
    put_jpeg(f, 32, 32, SWSCALES);
    put_jpeg(f, 32, 32, OURS);
    CHECK(fclose(f) == 0);
    const int size = 32 * 32 * 4;
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 32, 32, 0, 0, 1}, info[9];
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(r > 0);
    uint8_t *late, *p, *got = malloc((size_t)size);
    CHECK(got != NULL);
    EQ(pion_ffmpeg_reader_next_late(r, &late, info), size);
    EQ(pion_ffmpeg_reader_next(r, &p, info), size);
    pion_ffmpeg_free(p);
    pion_ffmpeg_test_no_scaler(1);
    CHECK(pion_ffmpeg_reader_next(r, &p, info) < 0);
    pion_ffmpeg_test_no_scaler(0);
    EQ(pion_ffmpeg_reader_picture(r, late, got, size), 0);
    for (int i = 0; i < 2; i++) { // in the format of the second picture again, then in that of the first
        EQ(pion_ffmpeg_reader_next(r, &p, info), size);
        for (int k = 0; k < size; k++) {
            EQ(p[k], k % 4 == 3 ? 255 : 128);
            EQ(got[k], p[k]);
        }
        pion_ffmpeg_free(p);
    }
    free(got);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(path) == 0);
    printf("ok rgba late change\n");
}
#else
static void test_rgba_late_change(void) { printf("skipped: rgba late change, needs PION_FFMPEG_TESTING\n"); }
#endif
#endif // !WITH_TSAN

#if !WITH_TSAN || defined(PION_FFMPEG_TESTING)
// A film for `put_mpeg2`. MPEG-TS: the small build of FFmpeg cannot read MPEG-2 without a container.
static AVFormatContext *begin_mpeg2(const char *path, int w, int h) {
    AVFormatContext *out = NULL;
    CHECK(avformat_alloc_output_context2(&out, NULL, "mpegts", path) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id = AV_CODEC_ID_MPEG2VIDEO;
    st->codecpar->width = w;
    st->codecpar->height = h;
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    return out;
}

static void end_mpeg2(AVFormatContext *out) {
    EQ(av_write_trailer(out), 0);
    CHECK(avio_closep(&out->pb) >= 0);
    avformat_free_context(out);
}

// `n` pictures of the same colours, marked as `transfer`, from time `from` on.
static void put_mpeg2(AVFormatContext *out, enum AVColorTransferCharacteristic transfer, int w, int h, int from, int n) {
    AVCodecContext *c = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO));
    AVFrame *p = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(c != NULL && p != NULL && pkt != NULL);
    c->width = p->width = w;
    c->height = p->height = h;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    p->format = AV_PIX_FMT_YUV420P;
    c->color_trc = p->color_trc = transfer;
    c->color_primaries = p->color_primaries = transfer == AVCOL_TRC_BT709 ? AVCOL_PRI_BT709 : AVCOL_PRI_BT2020;
    c->colorspace = p->colorspace = AVCOL_SPC_BT709;
    c->time_base = (AVRational){1, 25};
    EQ(avcodec_open2(c, c->codec, NULL), 0);
    EQ(av_frame_get_buffer(p, 0), 0);
    for (int k = 0; k < 3; k++) {
        for (int y = 0; y < (k == 0 ? h : h / 2); y++) {
            for (int x = 0; x < (k == 0 ? w : w / 2); x++) {
                p->data[k][y * p->linesize[k] + x] = (uint8_t)(k == 0 ? 40 + 2 * (x % 64) + y % 48 / 2 : 110 + k * (y % 24) / 2);
            }
        }
    }
    for (int i = 0; i <= n; i++) {
        p->pts = from + i;
        EQ(avcodec_send_frame(c, i < n ? p : NULL), 0);
        while (avcodec_receive_packet(c, pkt) == 0) {
            av_packet_rescale_ts(pkt, c->time_base, out->streams[0]->time_base);
            EQ(av_write_frame(out, pkt), 0);
            av_packet_unref(pkt);
        }
    }
    avcodec_free_context(&c);
    av_frame_free(&p);
    av_packet_free(&pkt);
}
#endif

#if !WITH_TSAN
static const int32_t CLOCKWISE[9] = {0, 65536, 0, -65536, 0, 0, 0, 0, 1 << 30}; // to (-y, x)

// Pictures of HDR and SDR in turn, made RGBA only when the reader is at the end: each keeps the tone it had. Then the same
// of a phone that was held upright.
static void test_rgba_late_hdr(void) {
    static const enum AVColorTransferCharacteristic kinds[] = {AVCOL_TRC_BT709, AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67,
                                                               AVCOL_TRC_BT709};
    enum { EACH = 3, ALL_OF_THEM = 4 * EACH, WIDTH = 64, HEIGHT = 48, BYTES = WIDTH * HEIGHT * 4 };
    char paths[2][512];
    AVFormatContext *out = begin_mpeg2(at(paths[0], "late.ts"), WIDTH, HEIGHT);
    for (int k = 0; k < 4; k++) {
        put_mpeg2(out, kinds[k], WIDTH, HEIGHT, k * EACH, EACH);
    }
    end_mpeg2(out);
    lay(paths[0], at(paths[1], "late.mov"), CLOCKWISE, SQUARE);
    uint8_t *flat[ALL_OF_THEM], *want[ALL_OF_THEM], *late[ALL_OF_THEM], *got = malloc(BYTES);
    CHECK(got != NULL);
    for (int upright = 0; upright < 2; upright++) {
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, upright, 0, 1}, info[9];
        int64_t now = pion_ffmpeg_reader_open(paths[upright], (int64_t)strlen(paths[upright]), cfg);
        int64_t later = pion_ffmpeg_reader_open(paths[upright], (int64_t)strlen(paths[upright]), cfg);
        CHECK(now > 0 && later > 0);
        pion_ffmpeg_test_no_scaler(1); // none goes the long way, over a picture that is turned after it was made
        for (int i = 0; i < ALL_OF_THEM; i++) {
            EQ(pion_ffmpeg_reader_next(now, &want[i], info), BYTES);
            CHECK(info[3] == (upright ? HEIGHT : WIDTH) && info[4] == (upright ? WIDTH : HEIGHT));
            EQ(pion_ffmpeg_reader_next_late(later, &late[i], info), BYTES);
            CHECK(info[3] == (upright ? HEIGHT : WIDTH) && info[4] == (upright ? WIDTH : HEIGHT));
            if (i >= EACH) { // the kinds do differ, but for the last, which is the first again
                CHECK((memcmp(want[i], want[i % EACH], BYTES) == 0) == (i >= 3 * EACH));
            }
            CHECK(!upright || is_turned(want[i], flat[i], WIDTH, HEIGHT, (turn_t){1, 1, 0}));
        }
        pion_ffmpeg_test_no_scaler(0);
        for (int i = ALL_OF_THEM - 1; i >= 0; i--) {
            EQ(pion_ffmpeg_reader_picture(later, late[i], got, BYTES), 0);
            CHECK(memcmp(got, want[i], BYTES) == 0);
            if (upright) {
                pion_ffmpeg_free(flat[i]);
                pion_ffmpeg_free(want[i]);
            }
            flat[i] = want[i];
        }
        CHECK(pion_ffmpeg_reader_close(now) == 0 && pion_ffmpeg_reader_close(later) == 0 && unlink(paths[upright]) == 0);
    }
    free(got);
    printf("ok rgba late hdr\n");
}
#endif // !WITH_TSAN

// How many threads make a picture: only where a whole film is read faster for it.
static void test_rgba_who(void) {
    static const struct {
        int w, h, hdr, wanted, cores, threads;
    } rows[] = {
        {3840, 2160, 1, 0, 1, 1},  {3840, 2160, 1, 0, 2, 1},  {3840, 2160, 1, 0, 4, 2},    {3840, 2160, 1, 0, 6, 3},
        {3840, 2160, 1, 0, 8, 4},  {3840, 2160, 1, 0, 64, 4}, {1920, 1080, 1, 0, 4, 2},    {1920, 1080, 1, 0, 8, 4},
        {1280, 720, 1, 0, 64, 1}, // small
        {3840, 2160, 0, 0, 1, 1},  {3840, 2160, 0, 0, 4, 1},  {3840, 2160, 0, 0, 6, 2},    {3840, 2160, 0, 0, 8, 2},
        {3840, 2160, 0, 0, 16, 4}, {3840, 1600, 0, 0, 8, 2},  {2160, 3840, 0, 0, 8, 2},    {7680, 4320, 0, 0, 64, 4},
        {2560, 1440, 0, 0, 64, 1}, {1920, 1080, 0, 0, 64, 1}, // small
        {3840, 2160, 1, 1, 64, 1}, {3840, 2160, 1, 2, 64, 2}, {3840, 2160, 1, 16, 64, 4}, // what the caller says
        {3840, 2160, 1, 16, 4, 2}, {3840, 2160, 0, 16, 4, 1}, // but not more than there is room for
        {1 << 20, 32, 1, 0, 64, 1}, {1 << 20, 96, 1, 0, 64, 3}, // a few rows
    };
    for (size_t i = 0; i < FF_ARRAY_ELEMS(rows); i++) {
        EQ(rgba_threads(rows[i].w, rows[i].h, rows[i].hdr, rows[i].wanted, rows[i].cores), rows[i].threads);
    }
    printf("ok rgba who\n");
}

#if (!WITH_ASAN && !WITH_TSAN) || defined(PION_FFMPEG_TESTING)
static int64_t sdr_reader(const char *path, int threads) {
    const int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {
        [PION_FFMPEG_RCFG_VIDEO] = 1, [PION_FFMPEG_RCFG_THREADS] = threads, [PION_FFMPEG_RCFG_TO_SDR] = 1};
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(r > 0);
    return r;
}

// Whether the next picture is `want`, `bytes` long. Returns how many threads were started for it, if anybody counts them.
static int next_is(int64_t r, const uint8_t *want, int64_t bytes) {
    const int before = atomic_load(&g_started);
    int64_t info[9];
    uint8_t *got;
    EQ(pion_ffmpeg_reader_next(r, &got, info), bytes);
    CHECK(memcmp(got, want, (size_t)bytes) == 0);
    pion_ffmpeg_free(got);
    return atomic_load(&g_started) - before;
}
#endif

// Who makes the pictures of a large film: as many threads as `rgba_threads` says, which are started once and not for each
// picture, and end with the last reader. None where the caller wants one thread, where the system gives none and where
// this thread has one processor. The pictures are the same, also on systems where nobody counts the threads.
#if WITH_ASAN || WITH_TSAN
static void test_rgba_large(void) { printf("skipped: rgba large, takes long with a sanitizer\n"); }
#else
#if COUNTS_THREADS
#define STARTED(got, want) EQ(got, want)
static int threads_there(void) { // as the system counts them
    int n = 0;
    DIR *d = opendir("/proc/self/task");
    CHECK(d != NULL);
    for (const struct dirent *e; (e = readdir(d)) != NULL;) {
        n += e->d_name[0] != '.';
    }
    closedir(d);
    return n;
}
#else
#define STARTED(got, want) (void)(got)
static int threads_there(void) { return 0; }
#endif

static void test_rgba_large(void) {
    enum { WIDE = 1920, HIGH = 1080, PICTURES = 3, BYTES = WIDE * HIGH * 4 };
    char path[512];
    AVFormatContext *out = begin_mpeg2(at(path, "large.ts"), WIDE, HIGH);
    put_mpeg2(out, AVCOL_TRC_SMPTE2084, WIDE, HIGH, 0, PICTURES);
    end_mpeg2(out);
    const int before = threads_there(), helpers = rgba_threads(WIDE, HIGH, 1, 0, av_cpu_count()) - 1;
    const int64_t one = sdr_reader(path, 1), two = sdr_reader(path, 2);
    int64_t r = sdr_reader(path, 0), info[9]; // FFmpeg's own threads are there from now on
    uint8_t *want[PICTURES], *late, *got = malloc(BYTES);
    CHECK(got != NULL);
    const int started = atomic_load(&g_started);
    for (int i = 0; i < PICTURES; i++) {
        EQ(pion_ffmpeg_reader_next(one, &want[i], info), BYTES);
    }
    EQ(atomic_load(&g_started), started);
    STARTED(next_is(two, want[0], BYTES), FFMIN(helpers, 1));
    STARTED(next_is(r, want[0], BYTES), helpers - FFMIN(helpers, 1)); // those that the other one did not need
    EQ(next_is(two, want[1], BYTES), 0);
    EQ(next_is(r, want[1], BYTES), 0);
    EQ(pion_ffmpeg_reader_next_late(r, &late, info), BYTES);
    CHECK(pion_ffmpeg_reader_close(one) == 0 && pion_ffmpeg_reader_close(two) == 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_reader_picture(r, late, got, BYTES), 0); // the last that has the threads
    CHECK(memcmp(got, want[2], BYTES) == 0);
    for (int64_t end = now_us() + 30000000; threads_there() > before; sleep_ms(1)) { // the system counts one that ends a bit longer
        CHECK(now_us() < end);
    }

#if COUNTS_THREADS
    r = sdr_reader(path, 0);
    atomic_store(&g_refused, 0);
    EQ(next_is(r, want[0], BYTES), 0);
    CHECK((atomic_exchange(&g_refused, -1) > 0) == (helpers > 0));
    EQ(pion_ffmpeg_reader_close(r), 0);

    cpu_set_t all, own;
    CHECK(sched_getaffinity(0, sizeof(all), &all) == 0);
    CPU_ZERO(&own);
    for (int i = 0; CPU_COUNT(&own) == 0; i++) {
        if (CPU_ISSET(i, &all)) {
            CPU_SET(i, &own);
        }
    }
    r = sdr_reader(path, 0);
    CHECK(sched_setaffinity(0, sizeof(own), &own) == 0);
    EQ(next_is(r, want[0], BYTES), 0);
    CHECK(sched_setaffinity(0, sizeof(all), &all) == 0 && pion_ffmpeg_reader_close(r) == 0);
#endif
    for (int i = 0; i < PICTURES; i++) {
        pion_ffmpeg_free(want[i]);
    }
    free(got);
    CHECK(unlink(path) == 0);
    printf("ok rgba large, with %d helpers\n", helpers);
}
#endif

#if defined(PION_FFMPEG_TESTING)
void pion_ffmpeg_test_rgba_threads(int n);

typedef struct {
    const char *path;
    uint8_t *want[2];
    int64_t bytes;
} racing_t;

static void *read_and_close(void *arg) {
    const racing_t *a = arg;
    uint8_t *got = malloc((size_t)a->bytes), *late;
    CHECK(got != NULL);
    for (int i = 0; i < 45; i++) {
        if (!has_try(i)) {
            continue;
        }
        int64_t r = sdr_reader(a->path, 1), info[9];
        next_is(r, a->want[0], a->bytes);
        EQ(pion_ffmpeg_reader_next_late(r, &late, info), a->bytes);
        if (i % 2 == 0) {
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        EQ(pion_ffmpeg_reader_picture(r, late, got, a->bytes), 0);
        CHECK(memcmp(got, a->want[1], (size_t)a->bytes) == 0);
        if (i % 2 != 0) {
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
    }
    free(got);
    return NULL;
}

// Readers that come and go in several threads, each of whose pictures is made by several more: the last one closes while
// another opens.
static void test_rgba_races(void) {
    enum { WIDE = 96, HIGH = 4 * RGBA_PIECE, MANY = 4 };
    char path[512];
    AVFormatContext *out = begin_mpeg2(at(path, "races.ts"), WIDE, HIGH);
    put_mpeg2(out, AVCOL_TRC_ARIB_STD_B67, WIDE, HIGH, 0, 2);
    end_mpeg2(out);
    racing_t a = {path, {NULL, NULL}, WIDE * HIGH * 4};
    int64_t r = sdr_reader(path, 1), info[9];
    for (int i = 0; i < 2; i++) {
        EQ(pion_ffmpeg_reader_next(r, &a.want[i], info), a.bytes);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    pthread_t t[MANY];
    pion_ffmpeg_test_rgba_threads(CREW_MOST);
    for (int i = 0; i < MANY; i++) {
        CHECK(pthread_create(&t[i], NULL, read_and_close, &a) == 0);
    }
    for (int i = 0; i < MANY; i++) {
        CHECK(pthread_join(t[i], NULL) == 0);
    }
    pion_ffmpeg_test_rgba_threads(0);
    pion_ffmpeg_free(a.want[0]);
    pion_ffmpeg_free(a.want[1]);
    CHECK(unlink(path) == 0);
    printf("ok rgba races\n");
}
#else
static void test_rgba_races(void) { printf("skipped: rgba races, needs PION_FFMPEG_TESTING\n"); }
#endif

#if !WITH_TSAN
// Photos one after the other, each of which says itself how it is turned: one that is made RGBA later has its own turn, not
// that of the last one read.
static void test_rgba_late_turned(void) {
    static const struct {
        int orientation; // as EXIF counts them
        turn_t turn;
    } rows[] = {{6, {1, 1, 0}}, {1, {0, 0, 0}}, {3, {0, 1, 1}}, {8, {1, 0, 1}}, {6, {1, 1, 0}}};
    enum { PHOTOS = FF_ARRAY_ELEMS(rows), BYTES = W * H * 4 };
    if (pion_ffmpeg_has_codec("mjpeg", 5, 1) == 0) {
        printf("skipped: rgba late turned, no encoder\n");
        return;
    }
    char one[512], path[512];
    static uint8_t rgba[BYTES];
    paint(rgba, 2);
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 2000000, 1};
    int64_t w = writer(at(one, "one.mjpeg"), NAMES("image2\0\0mjpeg\0\0"), cfg), len = 0;
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_video(w, rgba, BYTES, -1), 1);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    uint8_t *photo = slurp(one, &len);
    AVPacket *pkt = av_packet_alloc();
    AVFormatContext *out = NULL; // Matroska: the small build of FFmpeg cannot read JPEGs without a container
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, "matroska", at(path, "turned.mkv")) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id = AV_CODEC_ID_MJPEG;
    st->codecpar->width = W;
    st->codecpar->height = H;
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i < PHOTOS; i++) {
        const uint8_t exif[] = {0xFF, 0xE1, 0, 34, 'E', 'x', 'i', 'f', 0, 0, 'M', 'M', 0, 42, 0, 0, 0, 8,
                                0, 1, 1, 0x12, 0, 3, 0, 0, 0, 1, 0, (uint8_t)rows[i].orientation, 0, 0, 0, 0, 0, 0};
        CHECK(av_new_packet(pkt, (int)sizeof(exif) + (int)len) >= 0);
        memcpy(pkt->data, photo, 2);
        memcpy(pkt->data + 2, exif, sizeof(exif));
        memcpy(pkt->data + 2 + sizeof(exif), photo + 2, (size_t)len - 2);
        pkt->pts = pkt->dts = av_rescale_q(i, (AVRational){1, FPS}, st->time_base);
        pkt->flags = AV_PKT_FLAG_KEY;
        EQ(av_write_frame(out, pkt), 0);
        av_packet_unref(pkt);
    }
    EQ(av_write_trailer(out), 0);
    CHECK(avio_closep(&out->pb) >= 0);
    avformat_free_context(out);
    av_packet_free(&pkt);
    free(photo);
    uint8_t *flat, *late[PHOTOS], *got = malloc(BYTES);
    CHECK(got != NULL);
    int64_t info[9], r = reader(path, 1, 0), upright[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, 1};
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_next(r, &flat, info), BYTES);
    CHECK(info[3] == W && info[4] == H);
    EQ(pion_ffmpeg_reader_close(r), 0);
    r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), upright);
    CHECK(r > 0);
    for (int i = 0; i < PHOTOS; i++) {
        EQ(pion_ffmpeg_reader_next_late(r, &late[i], info), BYTES);
        CHECK(info[3] == (rows[i].turn.swap ? H : W) && info[4] == (rows[i].turn.swap ? W : H));
    }
    for (int i = PHOTOS - 1; i >= 0; i--) {
        EQ(pion_ffmpeg_reader_picture(r, late[i], got, BYTES), 0);
        CHECK(is_turned(got, flat, W, H, rows[i].turn));
    }
    pion_ffmpeg_free(flat);
    free(got);
    CHECK(pion_ffmpeg_reader_close(r) == 0 && unlink(path) == 0 && unlink(one) == 0);
    printf("ok rgba late turned\n");
}

// The wish for large pages is for whole pages of the picture's own memory, and only for a picture whose memory is new.
static void test_rgba_pages(void) {
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    for (int at = 0; at < 3 * 64; at++) {
        for (int len = 0; len < 5 * 64; len++) {
            uintptr_t from = (uintptr_t)(1024 + at);
            size_t n = whole_pages(&from, (size_t)len, 64);
            CHECK(n % 64 == 0);
            if (n == 0) {
                CHECK(((1024 + at + 63) & ~63) + 64 > 1024 + at + len); // the first whole page does not fit
                continue;
            }
            CHECK(from % 64 == 0 && from >= (uintptr_t)(1024 + at) && from + n <= (uintptr_t)(1024 + at + len));
            CHECK(from - (uintptr_t)(1024 + at) < 64 && (uintptr_t)(1024 + at + len) - (from + n) < 64);
        }
    }
    // What the system then says of the memory around it.
    const size_t page = (size_t)sysconf(_SC_PAGESIZE), all = (size_t)64 << 20;
    uint8_t *memory = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(memory != MAP_FAILED);
    const int is_known = madvise(memory, page, MADV_HUGEPAGE) == 0; // a kernel may be built without
    CHECK(munmap(memory, page) == 0);
    memory = mmap(NULL, all, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(memory != MAP_FAILED);
    const uintptr_t from = (uintptr_t)memory + page * 5 + 16, end = from + RGBA_KEPT + page * 3;
    ask_for_large_pages(memory + ((size_t)48 << 20), RGBA_KEPT);
    ask_for_large_pages((uint8_t *)from, end - from);
    FILE *f = fopen("/proc/self/smaps", "r");
    CHECK(f != NULL);
    char line[4096], *p;
    uintptr_t a = 0, b = 0;
    size_t wished = 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        uintptr_t x = (uintptr_t)strtoull(line, &p, 16);
        if (*p == '-') {
            a = x;
            b = (uintptr_t)strtoull(p + 1, NULL, 16);
        } else if (strncmp(line, "VmFlags:", 8) == 0 && strstr(line, " hg") != NULL && b > (uintptr_t)memory &&
                   a < (uintptr_t)memory + all) {
            CHECK(a >= from && b <= end);
            wished += b - a;
        }
    }
    CHECK(fclose(f) == 0);
    CHECK(munmap(memory, all) == 0);
    EQ(wished, is_known ? RGBA_KEPT + page * 2 : 0); // all whole pages of it
    printf("ok rgba pages%s\n", is_known ? "" : " (this system has no large ones)");
#else
    printf("ok rgba pages (Linux only)\n");
#endif
}

// A picture that is made RGBA later, in the caller's memory, is the same one, whatever happens to the reader meanwhile.
static void test_rgba_late(void) {
    char path[512];
    make(at(path, "late.mkv"), NAMES("matroska\0\0ffv1\0yuv420p\0\0pcm_s16le\0"), 0);
    for (int upright = 0; upright < 2; upright++) {
        const int size = W * H * 4;
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, upright};
        int64_t now = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
        int64_t later = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
        CHECK(now > 0 && later > 0);
        uint8_t *want[4], *late[4], *got = malloc((size_t)size);
        CHECK(got != NULL);
        for (int i = 0; i < 4; i++) {
            int64_t a[9], b[9];
            EQ(pion_ffmpeg_reader_next(now, &want[i], a), size);
            EQ(pion_ffmpeg_reader_next_late(later, &late[i], b), size);
            CHECK(memcmp(a, b, sizeof(a)) == 0);
            if (i != 0) { // two at a time, the newer one first
                EQ(pion_ffmpeg_reader_picture(later, late[i], got, size), 0);
                CHECK(memcmp(got, want[i], (size_t)size) == 0);
                if (i == 1) {
                    EQ(pion_ffmpeg_reader_picture(later, late[0], got, size), 0);
                    CHECK(memcmp(got, want[0], (size_t)size) == 0);
                }
            }
        }
        int64_t info[9];
        EQ(pion_ffmpeg_reader_next_late(later, &late[0], info), size);
        EQ(pion_ffmpeg_reader_picture(later, late[0], got, size - 1), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_reader_next_late(later, &late[0], info), size);
        EQ(pion_ffmpeg_reader_picture(later, late[0], NULL, size), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_reader_picture(later, NULL, got, size), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_reader_seek(later, 0), 0);
        EQ(pion_ffmpeg_reader_next_late(later, &late[0], info), size);
        EQ(pion_ffmpeg_reader_close(later), 0);
        EQ(pion_ffmpeg_reader_picture(later, late[0], got, size), 0);
        CHECK(memcmp(got, want[0], (size_t)size) == 0);
        for (int i = 0; i < 4; i++) {
            pion_ffmpeg_free(want[i]);
        }
        free(got);
        EQ(pion_ffmpeg_reader_close(now), 0);
    }
    // One that is given to another reader: that one makes the picture, and stays as it was.
    int64_t small[PION_FFMPEG_RCFG_CELLS] = {1, 0, W / 2, 0, 0, 0, 1}, large[PION_FFMPEG_RCFG_CELLS] = {1, 0, W * 2, 0, 0, 0, 1};
    int64_t a = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), small), seen[9];
    int64_t b = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), large);
    int64_t c = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), small);
    CHECK(a > 0 && b > 0 && c > 0);
    uint8_t *of_a, *of_b, *mine, *want_c, *room = malloc(W * 2 * H * 2 * 4);
    CHECK(room != NULL);
    EQ(pion_ffmpeg_reader_next_late(a, &of_a, seen), W * H);
    EQ(pion_ffmpeg_reader_next_late(b, &of_b, seen), W * 2 * H * 2 * 4);
    EQ(pion_ffmpeg_reader_picture(a, of_b, room, W * 2 * H * 2 * 4), 0);
    EQ(pion_ffmpeg_reader_next(c, &want_c, seen), W * H);
    pion_ffmpeg_free(want_c);
    EQ(pion_ffmpeg_reader_next(a, &mine, seen), W * H);
    EQ(pion_ffmpeg_reader_next(c, &want_c, seen), W * H);
    CHECK(memcmp(mine, want_c, W * H) == 0);
    pion_ffmpeg_free(mine);
    pion_ffmpeg_free(want_c);
    EQ(pion_ffmpeg_reader_picture(a, of_a, room, W * H), 0);
    free(room);
    CHECK(pion_ffmpeg_reader_close(a) == 0 && pion_ffmpeg_reader_close(b) == 0 && pion_ffmpeg_reader_close(c) == 0);
    // At half the size the first plane of what is decoded has as many bytes as the RGBA, which is not made yet.
    make(path, NAMES("matroska\0\0ffv1\0yuv444p\0\0pcm_s16le\0"), 0);
    CHECK((a = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), small)) > 0);
    EQ(pion_ffmpeg_reader_next_late(a, &of_a, seen), W * H);
    CHECK(pion_ffmpeg_late_bytes(of_a) == NULL);
    EQ(pion_ffmpeg_reader_picture(a, of_a, NULL, W * H), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(a), 0);
    CHECK(unlink(path) == 0);
    printf("ok rgba late\n");
}

static int is_painted(const uint8_t *got, int deep, int frame) {
    static uint8_t want[W * H * 4];
    paint(want, frame);
    for (int k = 0; k < W * H * 4 && deep; k++) {
        if (!near(((const uint16_t *)(const void *)got)[k], want[k] * 257, 257)) { // swscale is not exact here
            return 0;
        }
    }
    return deep || memcmp(got, want, sizeof(want)) == 0;
}

// What swscale makes lies in memory of the reader until it is taken: each picture in a block of its own, also once the reader
// was closed.
static void test_rgba_late_scaled(void) {
    enum { N = 5 };
    char flat[512], turned[512];
    static uint8_t want[W * H * 4], got[W * H * 8 + 1];
    make(at(flat, "scaled.mkv"), NAMES("matroska\0\0ffv1\0bgr0\0\0pcm_s16le\0"), 0);
    lay(flat, at(turned, "scaled.mov"), CLOCKWISE, SQUARE);
    int64_t info[9];
    uint8_t *late[N];
    for (int way = 0; way < 3; way++) { // of 8 bits, of 16, and of a phone that was held upright
        const int deep = way == 1, upright = way == 2, size = W * H * 4 * (1 + deep);
        const int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, upright, 0, 0, 0, 0, deep};
        const char *path = upright ? turned : flat;
        int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
        CHECK(r > 0);
        for (int i = 0; i < N; i++) {
            EQ(pion_ffmpeg_reader_next_late(r, &late[i], info), size);
            CHECK(info[1] == i * 40000 && info[3] == (upright ? H : W) && info[4] == (upright ? W : H));
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        for (int i = N - 1; i >= 0; i--) {
            const uint8_t *there = pion_ffmpeg_late_bytes(late[i]);
            CHECK(upright ? there == NULL : there != NULL && is_painted(there, deep, i));
            memset(got, 77, sizeof(got));
            if (i == 2) { // refused, and freed all the same
                EQ(pion_ffmpeg_reader_picture(r, late[i], got, size - 1), PION_FFMPEG_E_BAD_ARG);
                EQ(got[0], 77);
                continue;
            }
            EQ(pion_ffmpeg_reader_picture(r, late[i], got, size), 0);
            EQ(got[size], 77);
            paint(want, i);
            CHECK(upright ? is_turned(got, want, W, H, (turn_t){1, 1, 0}) : is_painted(got, deep, i));
        }
    }
    CHECK(unlink(flat) == 0 && unlink(turned) == 0);
    if (av_find_input_format("mjpeg") == NULL) { // a small build may leave it out
        printf("ok rgba late scaled, of one size\n");
        return;
    }
    // Each larger than the one before, then as the first.
    static const int sizes[N][2] = {{32, 16}, {32, 32}, {64, 32}, {64, 48}, {32, 16}};
    FILE *f = fopen(at(flat, "sizes.mjpg"), "wb");
    CHECK(f != NULL);
    for (int i = 0; i < N; i++) {
        put_jpeg(f, sizes[i][0], sizes[i][1], 0x12);
    }
    CHECK(fclose(f) == 0);
    int64_t r = reader(flat, 1, 0);
    CHECK(r > 0);
    for (int i = 0; i < N; i++) {
        EQ(pion_ffmpeg_reader_next_late(r, &late[i], info), sizes[i][0] * sizes[i][1] * 4);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    for (int i = 0; i < N; i++) {
        const int size = sizes[i][0] * sizes[i][1] * 4;
        CHECK(size <= (int)sizeof(got));
        EQ(pion_ffmpeg_reader_picture(r, late[i], got, size), 0);
        for (int k = 0; k < size; k++) {
            EQ(got[k], k % 4 == 3 ? 255 : 128);
        }
    }
    CHECK(unlink(flat) == 0);
    printf("ok rgba late scaled\n");
}
#endif // !WITH_TSAN
