// Tests of `pion_ffmpeg_faults.h`. A part of `pion_ffmpeg_test.c`, included once.

#include <libswscale/swscale.h>

// One picture of w x h through the graph `text`, into `to` (room for w * h * 4). What opening said, if it did not open.
static int64_t one_picture(const char *text, int w, int h, int flat, uint8_t *to) {
    const int64_t cfg[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, w, h, FPS, 1, 0, 0, 0};
    int64_t f = graph(text, NAMES("in"), cfg), info[9];
    if (f <= 0) {
        return f;
    }
    uint8_t *rgba = malloc((size_t)(w * h * 4)), *out = NULL;
    CHECK(rgba != NULL);
    for (int i = 0; i < w * h; i++) {
        int x = i % w, y = i / w;
        rgba[i * 4] = (uint8_t)(flat ? 200 : x * 37 + y * 91);
        rgba[i * 4 + 1] = (uint8_t)(flat ? 120 : x * 53 + y * 17);
        rgba[i * 4 + 2] = (uint8_t)(flat ? 60 : x * 11 + y * 71);
        rgba[i * 4 + 3] = 255;
    }
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, w * h * 4, w, h, 0), 1);
    int64_t n = pion_ffmpeg_filter_next(f, &out, info);
    if (n == 0) {
        EQ(pion_ffmpeg_filter_end(f, 0), 0);
        n = pion_ffmpeg_filter_next(f, &out, info);
    }
    EQ(n, w * h * 4);
    memcpy(to, out, (size_t)n);
    pion_ffmpeg_free(out);
    free(rgba);
    EQ(pion_ffmpeg_filter_close(f), 0);
    return f;
}

// ---------------------------------------------------------------------------------------------
// The very numbers of a picture
// ---------------------------------------------------------------------------------------------

enum { PLANES = 16, ROOM = 130 * 130 };

// One plane of a picture, row by row.
typedef struct {
    int w, h;
    uint16_t v[ROOM];
} plane_t;

// What goes into a graph, and what comes out.
typedef struct {
    int inputs, sizes[3][2]; // "a", "b" and "c"
    int pictures;            // into each, one after the other
    int planes;              // the outputs, "0", "1" and so on: each is one plane, as grey
    int bits;                // of each number
} job_t;

static plane_t g_planes[PLANES]; // the last picture of each output

// A number that the picture `n` has at a place: red, green, blue, opacity.
static uint8_t number_at(int n, int x, int y, int c) {
    static const int STEPS[4][3] = {{37, 91, 71}, {53, 17, 29}, {11, 71, 113}, {29, 43, 59}};
    return (uint8_t)(x * STEPS[c][0] + y * STEPS[c][1] + n * STEPS[c][2]);
}

// The text with the name of a table of colours for each `TABLE`: `lut3d` reads one, and only one that is listed.
static const char *name_table(const char *text, char path[512]) {
    static char full[8192];
    if (strstr(text, "TABLE") == NULL) {
        path[0] = 0;
        return text;
    }
    size_t len = 0;
    write_opposite(at(path, "t.cube"));
    for (const char *mark; (mark = strstr(text, "TABLE")) != NULL; text = mark + 5) {
        len += (size_t)snprintf(full + len, sizeof(full) - len, "%.*s%s", (int)(mark - text), text, quoted(path));
        CHECK(len < sizeof(full));
    }
    CHECK(len + strlen(text) < sizeof(full));
    strcpy(full + len, text);
    return full;
}

// Fills `g_planes`. What opening said, if the graph did not open.
static int64_t see_threads(const char *text, const job_t *job, int threads) {
    int wide = job->bits > 8 ? PION_FFMPEG_WIDE_PICTURES : 0, bytes = wide ? 8 : 4; // of a pixel
    int64_t cfg[PION_FFMPEG_FCFG_CELLS + 3 * PION_FFMPEG_FIN_CELLS] = {job->inputs, threads, 0, wide};
    char labels[6 + 512 + PLANES * 3], path[512];
    int64_t len = 0, info[9];
    for (int k = 0; k < job->inputs; k++) {
        int64_t *in = cfg + PION_FFMPEG_FCFG_CELLS + k * PION_FFMPEG_FIN_CELLS;
        in[PION_FFMPEG_FIN_KIND] = PION_FFMPEG_KIND_VIDEO;
        in[PION_FFMPEG_FIN_WIDTH] = job->sizes[k][0];
        in[PION_FFMPEG_FIN_HEIGHT] = job->sizes[k][1];
        in[PION_FFMPEG_FIN_FPS_NUM] = FPS;
        in[PION_FFMPEG_FIN_FPS_DEN] = 1;
        len += snprintf(labels + len, sizeof(labels) - (size_t)len, "%c", 'a' + k) + 1;
    }
    text = name_table(text, path);
    if (path[0] != 0) {
        cfg[2] = 1;
        len += snprintf(labels + len, sizeof(labels) - (size_t)len, "%s", path) + 1;
    }
    for (int i = 0; i < job->planes; i++) {
        len += snprintf(labels + len, sizeof(labels) - (size_t)len, "%d", i) + 1;
    }
    int64_t f = outputs(text, labels, len, cfg, job->planes);
    if (path[0] != 0) {
        unlink(path);
    }
    if (f <= 0) {
        return f;
    }
    static uint8_t rgba[ROOM * 4];
    for (int i = 0; i < job->pictures; i++) {
        for (int k = 0; k < job->inputs; k++) {
            int w = job->sizes[k][0], h = job->sizes[k][1];
            CHECK(w * h <= ROOM);
            for (int p = 0; p < w * h * 4; p++) {
                rgba[p] = number_at(i * 3 + k, p / 4 % w, p / 4 / w, p % 4);
            }
            EQ(pion_ffmpeg_filter_video(f, k, rgba, w * h * 4, w, h, i * INT64_C(1000000) / FPS), 1);
        }
    }
    for (int k = 0; k < job->inputs; k++) {
        EQ(pion_ffmpeg_filter_end(f, k), 0);
    }
    for (int i = 0; i < job->planes; i++) {
        plane_t *to = &g_planes[i];
        int64_t shown[7], n;
        uint8_t *got = NULL;
        int seen = 0;
        EQ(pion_ffmpeg_filter_output_at(f, i, shown), 0);
        to->w = (int)shown[1], to->h = (int)shown[2];
        CHECK(to->w * to->h <= ROOM);
        while ((n = pion_ffmpeg_filter_next_of(f, i, &got, info)) > 0) {
            EQ(n, (int64_t)to->w * to->h * bytes);
            for (int p = 0; p < to->w * to->h; p++) {
                uint16_t v;
                memcpy(&v, got + p * bytes, 2);
                to->v[p] = wide ? (uint16_t)lrint((double)v * ((1 << job->bits) - 1) / 65535.0) : got[p * bytes];
            }
            pion_ffmpeg_free(got);
            seen++;
        }
        EQ(n, 0);
        CHECK(seen > 0);
    }
    EQ(pion_ffmpeg_filter_close(f), 0);
    return f;
}

// Opens that graph, which has to open, unless this build of FFmpeg lacks a filter.
static int sees_threads(const char *text, const job_t *job, int threads) {
    int64_t f = see_threads(text, job, threads);
    if (f <= 0 && f != PION_FFMPEG_E_NO_FILTER) {
        char why[512];
        pion_ffmpeg_strerror((int32_t)f, why, sizeof(why));
        fprintf(stderr, "%s: %lld %s\n", text, (long long)f, why);
        exit(1);
    }
    return f > 0;
}

static int sees(const char *text, const job_t *job) { return sees_threads(text, job, 1); }

// Holds the first `rows` of a plane against what it has to be.
static void expect_plane(const char *text, int i, const plane_t *want, int rows, int by) {
    const plane_t *got = &g_planes[i];
    CHECK(got->w == want->w && got->h >= rows && want->h >= rows);
    for (int p = 0; p < got->w * rows; p++) {
        if (!near(got->v[p], want->v[p], by)) {
            fprintf(stderr, "%s: output %d has %d at %d,%d of %dx%d, not %d\n", text, i, got->v[p], p % got->w, p / got->w,
                    got->w, got->h, want->v[p]);
            exit(1);
        }
    }
}

// "[0][1][2]", from `first` on.
static const char *put_labels(char to[64], int first, int n) {
    to[0] = 0;
    for (int i = 0; i < n; i++) {
        snprintf(to + strlen(to), 64 - strlen(to), "[%d]", first + i);
    }
    return to;
}

// ---------------------------------------------------------------------------------------------
// Pictures in sizes that go wrong
// ---------------------------------------------------------------------------------------------

// A format whose planes can be read, some of them only behind another one with the same numbers.
typedef struct {
    const char *name, *read, *planes; // as `extractplanes` calls them
    int n, bits, wide, high;          // how many planes; two to the power of `wide` columns share a colour, and `high` rows
} format_t;

// Whether swscale makes such pictures and reads them: before 6.0 it knows no `nv16` and no `y212le`.
static int converts(const char *name) {
    enum AVPixelFormat format = av_get_pix_fmt(name);
    return sws_isSupportedInput(format) && sws_isSupportedOutput(format);
}

// Filters of FFmpeg before 7.0 do not always hand on the range of a picture, and the way to grey stretches what is known to be of
// limited range. So this is said of all that are compared.
#define AS_IT_IS "setrange=full,"

// One way of `gblur`: the formulas of its C code.
static void sweep(float *p, int n, int step, float nu) {
    float edge = 1 / (1 - nu);
    p[0] *= edge;
    for (int i = 1; i < n; i++) {
        p[i * step] += nu * p[(i - 1) * step];
    }
    p[(n - 1) * step] *= edge;
    for (int i = n - 1; i > 0; i--) {
        p[(i - 1) * step] += nu * p[i * step];
    }
}

static void blur(const plane_t *from, double sigma, int steps, int most, plane_t *to) {
    static float p[ROOM];
    double lambda = sigma * sigma / (2 * steps), nu = (1 + 2 * lambda - sqrt(1 + 4 * lambda)) / (2 * lambda);
    for (int i = 0; i < from->w * from->h; i++) {
        p[i] = from->v[i];
    }
    for (int y = 0; y < from->h * steps; y++) {
        sweep(p + y % from->h * from->w, from->w, 1, (float)nu);
    }
    for (int x = 0; x < from->w * steps; x++) {
        sweep(p + x % from->w, from->h, from->w, (float)nu);
    }
    to->w = from->w, to->h = from->h;
    for (int i = 0; i < from->w * from->h; i++) {
        double v = p[i] * pow(nu / lambda, 2 * steps);
        to->v[i] = (uint16_t)lrint(v > most ? most : v);
    }
}

// Whether `gblur` is refused in words for a picture of that size: only with more than one step, or without a filter that helps.
static int is_too_small(const char *text, int64_t f, int w, int h, int steps) {
    char why[512];
    pion_ffmpeg_strerror((int32_t)f, why, sizeof(why));
    int may = steps > 1 || avfilter_get_by_name("fillborders") == NULL;
    if (!may || f != PION_FFMPEG_E_LIMIT || strstr(why, "is too small for gblur") == NULL || (w >= 68 && h >= 8)) {
        fprintf(stderr, "%s, %dx%d: %lld %s\n", text, w, h, (long long)f, why);
        exit(1);
    }
    return 1;
}

// One case of `test_small_blurs`: returns 0 if `gblur` is missing (a slim build), else 1.
static int check_blur_case(const format_t *f, int w, int h, double sigma, int steps, int threads, int *drawn, int *refused) {
    static plane_t want;
    job_t job = {1, {{w, h}}, 1, 2 * f->n, f->bits};
    char text[300], a[64], b[64];
    snprintf(text, sizeof(text), "[a]format=%s,split[p][q];[p]extractplanes=%s%s;[q]gblur=sigma=%g:steps=%d,extractplanes=%s%s",
             f->name, f->planes, put_labels(a, 0, f->n), sigma, steps, f->planes, put_labels(b, f->n, f->n));
    int64_t opened = see_threads(text, &job, threads);
    if (opened == PION_FFMPEG_E_NO_FILTER) {
        return 0;
    }
    if (opened <= 0) {
        *refused += is_too_small(text, opened, w, h, steps);
        return 1;
    }
    for (int k = 0; k < f->n; k++) {
        blur(&g_planes[k], sigma, steps, (1 << f->bits) - 1, &want);
        expect_plane(text, f->n + k, &want, want.h, 1);
    }
    (*drawn)++;
    return 1;
}

// `gblur` draws the very picture that the formulas of its C code give, in every size, or is refused.
static void test_small_blurs(void) {
    static const int SIZES[] = {1, 2, 4, 5, 8, 9, 17, 33};
    static const format_t FORMATS[] = {
        {"gray", "", "y", 1, 8, 0, 0},           {"yuv420p", "", "y+u+v", 3, 8, 1, 1},
        {"gbrap", "", "g+b+r+a", 4, 8, 0, 0},    {"yuv422p10le", "", "y+u+v", 3, 10, 1, 0},
        {"gray12le", "", "y", 1, 12, 0, 0},      {"yuv410p", "", "y+u+v", 3, 8, 2, 2},
        {"yuv440p12le", "", "y+u+v", 3, 12, 0, 1},
    };
    static const double SIGMAS[] = {0.5, 2, 10};
    static uint8_t got[33 * 33 * 4];
    const int n = FF_ARRAY_ELEMS(SIZES);
    int drawn = 0, plain = 0, refused = 0, present = 1;
    for (int i = 0; i < n * n * (int)FF_ARRAY_ELEMS(FORMATS); i++) {
        if (!takes(PLAIN, i, 11) || (!ALONE && has_all(PLAIN) && i % 3 != 0)) {
            continue;
        }
        const format_t *f = &FORMATS[i / n / n];
        double sigma = SIGMAS[(drawn + refused) % 3];
        int steps = 1 + (i % n + i / n + i / n / n) % 2;
        if (!check_blur_case(f, SIZES[i % n], SIZES[i / n % n], sigma, steps, 1, &drawn, &refused)) {
            present = 0;
            break; // a slim build
        }
    }
    // Exact 16-pixel plane boundaries (`w <= 16`, `h >= 16`, 32x32 chroma) and multi-thread row-cap (`THREADS`).
    static const struct {
        int fmt, w, h, steps, threaded;
        double sigma;
    } PINNED[] = {
        {0, 16, 16, 1, 0, 0.5},
        {0, 9, 16, 2, 0, 10.0},
        {1, 32, 32, 1, 0, 0.5},
        {0, 2, 2, 1, 1, 10.0},
    };
    for (size_t i = 0; present && i < FF_ARRAY_ELEMS(PINNED); i++) {
        if (!check_blur_case(&FORMATS[PINNED[i].fmt], PINNED[i].w, PINNED[i].h, PINNED[i].sigma, PINNED[i].steps,
                             PINNED[i].threaded ? THREADS : 1, &drawn, &refused)) {
            break;
        }
    }
    for (int i = 0; i < n * n * 4; i++) {
        if (!takes(PLAIN, i, 11) || (!ALONE && has_all(PLAIN) && i % 5 != 0)) {
            continue;
        }
        const char *format = FORMATS[i / n / n].name;
        int w = SIZES[i % n], h = SIZES[i / n % n], steps = 1 + (i / n + i) % 2;
        char text[100];
        snprintf(text, sizeof(text), "format=%s,gblur=sigma=2:steps=%d", format, steps);
        int64_t f = one_picture(text, w, h, 1, got);
        if (f == PION_FFMPEG_E_NO_FILTER) {
            printf("skipped: small blurs, no such filter\n");
            return;
        }
        if (f <= 0) {
            refused += is_too_small(text, f, w, h, steps);
            continue;
        }
        for (int k = 0; k < w * h; k++) {
            const uint8_t *p = got + k * 4;
            int grey = strcmp(format, "gray") == 0; // 200, 120, 60 as one
            int far = grey ? abs(p[0] - p[1]) + abs(p[0] - p[2]) + (abs(p[0] - 137) > 6)
                           : (abs(p[0] - 200) > 3) + (abs(p[1] - 120) > 3) + (abs(p[2] - 60) > 3);
            if (far != 0 || p[3] != 255) {
                fprintf(stderr, "%s, %dx%d: %d,%d has %d %d %d %d\n", text, w, h, k % w, k / w, p[0], p[1], p[2], p[3]);
                exit(1);
            }
        }
        plain++;
    }
    printf("ok small blurs: %d drawn, %d of one colour, %d refused\n", drawn, plain, refused);
}

// Where a filter puts its pictures beside and below each other.
typedef struct {
    const char *filter;
    int n;
    int at[3][4]; // left, top, width, height
} layout_t;

// Pictures of odd sizes beside and below each other, in formats where pixels share a colour: each pixel that a colour is said to
// be of has that colour in the picture that lies there.
static int check_stacks(void) {
    static const layout_t LAYOUTS[] = {
        {"hstack", 2, {{0, 0, 17, 12}, {17, 0, 15, 12}}},
        {"hstack", 2, {{0, 0, 17, 13}, {17, 0, 19, 13}}},
        {"hstack", 2, {{0, 0, 21, 12}, {21, 0, 19, 12}}},
        {"hstack=inputs=3", 3, {{0, 0, 19, 12}, {19, 0, 17, 12}, {36, 0, 16, 12}}},
        {"hstack=inputs=3", 3, {{0, 0, 19, 13}, {19, 0, 16, 13}, {35, 0, 17, 13}}},
        {"vstack", 2, {{0, 0, 20, 17}, {0, 17, 20, 15}}},
        {"vstack", 2, {{0, 0, 19, 17}, {0, 17, 19, 17}}},
        {"vstack=inputs=3", 3, {{0, 0, 20, 17}, {0, 17, 20, 17}, {0, 34, 20, 16}}},
        {"vstack=inputs=3", 3, {{0, 0, 21, 18}, {0, 18, 21, 19}, {0, 37, 21, 15}}},
        {"xstack=grid=2x1", 2, {{0, 0, 21, 13}, {21, 0, 19, 13}}},
        {"xstack=grid=1x2", 2, {{0, 0, 21, 17}, {0, 17, 21, 15}}},
        {"xstack=inputs=2:layout=w1_0|0_0", 2, {{17, 0, 19, 13}, {0, 0, 17, 13}}},
        {"xstack=inputs=2:layout=0_h1|0_0", 2, {{0, 15, 20, 17}, {0, 0, 20, 15}}},
        {"xstack=inputs=3:layout=0_0|0_h0|w0_0", 3, {{0, 0, 19, 15}, {0, 15, 19, 17}, {19, 0, 17, 32}}},
        {"xstack=inputs=3:layout=w1_0|0_0|0_h1", 3, {{19, 0, 17, 32}, {0, 0, 19, 15}, {0, 15, 19, 17}}},
        {"xstack=inputs=3:layout=0_0|w0_0|w0+w1_0", 3, {{0, 0, 19, 13}, {19, 0, 17, 13}, {36, 0, 16, 13}}},
        {"hstack", 2, {{0, 0, 24, 16}, {24, 0, 16, 16}}},
        {"vstack", 2, {{0, 0, 24, 16}, {0, 16, 24, 20}}},
        {"xstack=inputs=2:layout=1_0|17_0", 2, {{1, 0, 16, 12}, {17, 0, 16, 12}}}, // nothing lies in the first column
    };
    static const format_t FORMATS[] = {
        {"yuv420p", "", "y+u+v", 3, 8, 1, 1},         {"nv12", "format=yuv420p,", "y+u+v", 3, 8, 1, 1},
        {"yuva420p", "", "y+u+v+a", 4, 8, 1, 1},      {"p010le", "format=yuv420p10le,", "y+u+v", 3, 10, 1, 1},
        {"yuv422p", "", "y+u+v", 3, 8, 1, 0},         {"yuv440p", "", "y+u+v", 3, 8, 0, 1},
        {"yuv410p", "", "y+u+v", 3, 8, 2, 2},         {"yuv411p", "", "y+u+v", 3, 8, 2, 0},
        {"yuva420p10le", "", "y+u+v+a", 4, 10, 1, 1}, {"yuv420p,setrange=full", "", "y+u+v", 3, 8, 1, 1},
        {"yuyv422", "format=yuv422p,", "y+u+v", 3, 8, 1, 0},     {"uyvy422", "format=yuva422p,", "y+u+v", 3, 8, 1, 0},
        {"yvyu422", "format=yuv422p,", "y+u+v", 3, 8, 1, 0},     {"y210le", "format=yuv422p10le,", "y+u+v", 3, 10, 1, 0},
        {"y212le", "format=yuv422p12le,", "y+u+v", 3, 12, 1, 0},
    };
    static plane_t want;
    int drawn = 0;
    for (int i = 0; i < (int)(FF_ARRAY_ELEMS(LAYOUTS) * FF_ARRAY_ELEMS(FORMATS)); i++) {
        const layout_t *l = &LAYOUTS[i / FF_ARRAY_ELEMS(FORMATS)];
        const format_t *f = &FORMATS[i % FF_ARRAY_ELEMS(FORMATS)];
        if (!takes(PLAIN, i, 7) || (!ALONE && has_all(PLAIN) && i % 4 != 0) || (f > &FORMATS[9] && !converts(f->name))) {
            continue;
        }
        if (f == &FORMATS[9] && avfilter_version() < AV_VERSION_INT(10, 0, 0)) {
            continue; // every `scale` of FFmpeg before 7.0 makes such a picture one of limited range
        }
        job_t job = {l->n, {{0}}, 1, (l->n + 1) * f->n, f->bits};
        char text[1024], labels[64];
        int len = 0;
        for (int k = 0; k < l->n; k++) {
            job.sizes[k][0] = l->at[k][2], job.sizes[k][1] = l->at[k][3];
            len += snprintf(text + len, sizeof(text) - (size_t)len,
                            "[%c]format=%s,split[p%d][q%d];[p%d]%s" AS_IT_IS "extractplanes=%s%s;", 'a' + k, f->name, k, k, k,
                            f->read, f->planes, put_labels(labels, k * f->n, f->n));
        }
        snprintf(text + len, sizeof(text) - (size_t)len, "[q0][q1]%s%s,%s" AS_IT_IS "extractplanes=%s%s", l->n > 2 ? "[q2]" : "",
                 l->filter, f->read, f->planes, put_labels(labels, l->n * f->n, f->n));
        if (!sees_threads(text, &job, i == 0 ? THREADS : 1)) {
            break;
        }
        for (int c = 0; c < f->n; c++) {
            int out = l->n * f->n + c, shares = c == 1 || c == 2, wide = shares ? f->wide : 0, high = shares ? f->high : 0;
            want.w = g_planes[out].w, want.h = g_planes[out].h;
            for (int p = 0; p < want.w * want.h; p++) {
                int x = p % want.w << wide, y = p / want.w << high, k = 0;
                while (k < l->n && (x < l->at[k][0] || x >= l->at[k][0] + l->at[k][2] || y < l->at[k][1] ||
                                    y >= l->at[k][1] + l->at[k][3])) {
                    k++;
                }
                if (k == l->n) { // nobody's
                    want.v[p] = g_planes[out].v[p];
                    continue;
                }
                const plane_t *in = &g_planes[k * f->n + c];
                want.v[p] = in->v[((y - l->at[k][1]) >> high) * in->w + ((x - l->at[k][0]) >> wide)];
            }
            expect_plane(text, out, &want, want.h, 0);
        }
        drawn++;
    }
    return drawn;
}

// Heights that end with half a row of colour. The same picture is there twice, once cut below without a number changed, and
// what comes of the two has to be the same as far as the shorter one goes.
static int check_heights(void) {
    static const format_t YUV420P = {"yuv420p", "", "y+u+v", 3, 8, 1, 1}, YUV410P = {"yuv410p", "", "y+u+v", 3, 8, 2, 2},
                          YUVA420P10 = {"yuva420p10le", "", "y+u+v+a", 4, 10, 1, 1}, ARGB = {"argb", "", "r+g+b+a", 4, 8, 0, 0},
                          YUV440P = {"yuv440p", "", "y+u+v", 3, 8, 0, 1};
    static const struct {
        const char *filter;
        const format_t *format;
        int inputs, reach; // how many rows further down it looks
    } ROWS[] = {
        {"colormatrix=bt601:bt709", &YUV420P, 1, 0},
        {"tinterlace=mode=merge", &YUV420P, 1, 0},
        {"tinterlace=mode=pad", &YUV410P, 1, 0},
        {"tinterlace=mode=mergex2", &YUVA420P10, 1, 0},
        {"tinterlace=mode=interlacex2", &YUV420P, 1, 0},
        {"framepack=lines", &YUV420P, 2, 0},
        {"framepack=lines", &YUV410P, 2, 0},
        {"framepack=lines", &YUV440P, 2, 0},
        {"kerndeint", &YUV420P, 1, 8},
        {"kerndeint=order=1:sharp=1:twoway=1:thresh=0", &YUV420P, 1, 8},
        {"kerndeint=map=1", &ARGB, 1, 8},
    };
    int drawn = 0;
    for (int i = 0; i < (int)FF_ARRAY_ELEMS(ROWS) * 4; i++) {
        const format_t *f = ROWS[i / 4].format;
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        int n = ROWS[i / 4].inputs, w = 24 - i % 3, high = 36, cut = high - 1 - i % 4;
        job_t job = {n, {{w, high}, {w, high}}, 2, 2 * f->n, f->bits};
        char text[600], a[64], b[64];
        int len = 0;
        for (int k = 0; k < n; k++) {
            len += snprintf(text + len, sizeof(text) - (size_t)len,
                            "[%c]format=%s,split[p%d][q%d];[q%d]crop=%d:%d:0:0:exact=1[r%d];", 'a' + k, f->name, k, k, k, w, cut,
                            k);
        }
        snprintf(text + len, sizeof(text) - (size_t)len, "[p0]%s%s,extractplanes=%s%s;[r0]%s%s,extractplanes=%s%s",
                 n > 1 ? "[p1]" : "", ROWS[i / 4].filter, f->planes, put_labels(a, 0, f->n), n > 1 ? "[r1]" : "",
                 ROWS[i / 4].filter, f->planes, put_labels(b, f->n, f->n));
        if (!sees(text, &job)) {
            i += 3 - i % 4; // most of them are GPL
            continue;
        }
        for (int c = 0; c < f->n; c++) {
            CHECK(g_planes[f->n + c].h > ROWS[i / 4].reach);
            int by = f == &ARGB && c == 3; // swscale before 8.0 gives opacity a plane of its own only so
            expect_plane(text, f->n + c, &g_planes[c], g_planes[f->n + c].h - ROWS[i / 4].reach, by);
        }
        drawn++;
    }
    return drawn;
}

// `waveform` with `lowpass` and subsampled colours at odd heights (`m=0`) and odd widths (`m=1`): every pixel of the cut picture
// matches the corresponding part of the whole picture.
static int check_waveforms(void) {
    static const format_t YUV420P = {"yuv420p", "", "y+u+v", 3, 8, 1, 1}, YUV410P = {"yuv410p", "", "y+u+v", 3, 8, 2, 2},
                          YUV411P = {"yuv411p", "", "y+u+v", 3, 8, 2, 0}, YUV422P = {"yuv422p", "", "y+u+v", 3, 8, 1, 0},
                          YUVA420P10 = {"yuva420p10le", "", "y+u+v+a", 4, 10, 1, 1};
    static const struct {
        const char *filter;
        const format_t *format;
        int col, w, h, cut;
    } ROWS[] = {
        {"waveform=m=0:c=7", &YUV420P, 0, 20, 20, 19},
        {"waveform=m=0:c=7:d=overlay", &YUV410P, 0, 20, 20, 17},
        {"waveform=m=0:c=2:d=parade", &YUV420P, 0, 20, 20, 19},
        {"waveform=m=0:c=7:d=overlay", &YUVA420P10, 0, 16, 16, 15},
        {"waveform=m=1:c=7", &YUV420P, 1, 20, 20, 19},
        {"waveform=m=1:c=7:d=overlay", &YUV411P, 1, 20, 20, 17},
        {"waveform=m=1:c=2:d=parade", &YUV422P, 1, 20, 20, 19},
        {"waveform=m=1:c=7:d=overlay", &YUVA420P10, 1, 16, 16, 15},
    };
    int drawn = 0;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(ROWS); i++) {
        const format_t *f = ROWS[i].format;
        int cw = ROWS[i].col ? ROWS[i].cut : ROWS[i].w, ch = ROWS[i].col ? ROWS[i].h : ROWS[i].cut;
        job_t job = {1, {{ROWS[i].w, ROWS[i].h}}, 1, 2 * f->n, f->bits};
        char text[700], a[64], b[64];
        snprintf(text, sizeof(text),
                 "[a]format=%s,split[p][q];[q]crop=%d:%d:0:0:exact=1[r];"
                 "[p]%s,crop=%s:0:0:exact=1,extractplanes=%s%s;[r]%s,extractplanes=%s%s",
                 f->name, cw, ch, ROWS[i].filter, ROWS[i].col ? "iw-1:ih" : "iw:ih-1", f->planes, put_labels(a, 0, f->n),
                 ROWS[i].filter, f->planes, put_labels(b, f->n, f->n));
        if (ROWS[i].w - cw > 1 || ROWS[i].h - ch > 1) {
            snprintf(text, sizeof(text),
                     "[a]format=%s,split[p][q];[q]crop=%d:%d:0:0:exact=1[r];"
                     "[p]%s,crop=%s:0:0:exact=1,extractplanes=%s%s;[r]%s,extractplanes=%s%s",
                     f->name, cw, ch, ROWS[i].filter, ROWS[i].col ? "iw-3:ih" : "iw:ih-3", f->planes, put_labels(a, 0, f->n),
                     ROWS[i].filter, f->planes, put_labels(b, f->n, f->n));
        }
        if (!sees(text, &job)) {
            continue;
        }
        for (int c = 0; c < f->n; c++) {
            EQ(g_planes[f->n + c].w, g_planes[c].w);
            EQ(g_planes[f->n + c].h, g_planes[c].h);
            expect_plane(text, f->n + c, &g_planes[c], g_planes[c].h, 0);
        }
        drawn++;
    }
    return drawn;
}

// What `crop` with `exact=1` gives has the colours of the pixels that it was told to take.
static int check_exact_crops(void) {
    static const format_t FORMATS[] = {
        {"nv12", "format=yuv420p,", "y+u+v", 3, 8, 1, 1},          {"nv21", "format=yuv420p,", "y+u+v", 3, 8, 1, 1},
        {"p010le", "format=yuv420p10le,", "y+u+v", 3, 10, 1, 1},   {"yuv420p", "", "y+u+v", 3, 8, 1, 1},
        {"yuv420p10le", "", "y+u+v", 3, 10, 1, 1},                 {"yuva420p10le", "", "y+u+v+a", 4, 10, 1, 1},
        {"yuv422p10le", "", "y+u+v", 3, 10, 1, 0},                 {"yuv444p10le", "", "y+u+v", 3, 10, 0, 0},
        {"nv16", "format=yuv422p,", "y+u+v", 3, 8, 1, 0},
    };
    static const struct {
        const char *x, *y;
        int is[2], w, h; // the place in the last picture
    } PLACES[] = {
        {"3", "4", {3, 4}, 16, 16},   {"5", "3", {5, 3}, 18, 16},   {"n+2", "n", {3, 1}, 16, 14},  {"2", "3", {2, 3}, 17, 15},
        {"in_w-out_w-1", "0", {7, 0}, 24, 16}, {"1", "1", {1, 1}, 17, 15}, {"99", "99", {15, 11}, 17, 13},
    };
    static plane_t want;
    int drawn = 0;
    for (int i = 0; i < (int)(FF_ARRAY_ELEMS(FORMATS) * FF_ARRAY_ELEMS(PLACES)); i++) {
        const format_t *f = &FORMATS[i % FF_ARRAY_ELEMS(FORMATS)];
        if (!takes(PLAIN, i, 5) || !converts(f->name)) {
            continue;
        }
        const int w = PLACES[i / FF_ARRAY_ELEMS(FORMATS)].w, h = PLACES[i / FF_ARRAY_ELEMS(FORMATS)].h;
        const int *at = PLACES[i / FF_ARRAY_ELEMS(FORMATS)].is;
        job_t job = {1, {{32, 24}}, 2, 2 * f->n, f->bits};
        char text[400], a[64], b[64];
        snprintf(text, sizeof(text),
                 "[a]format=%s,split[p][q];[p]%sextractplanes=%s%s;[q]crop=%d:%d:%s:%s:exact=1,%sextractplanes=%s%s", f->name,
                 f->read, f->planes, put_labels(a, 0, f->n), w, h, PLACES[i / FF_ARRAY_ELEMS(FORMATS)].x,
                 PLACES[i / FF_ARRAY_ELEMS(FORMATS)].y, f->read, f->planes, put_labels(b, f->n, f->n));
        if (!sees(text, &job)) {
            break;
        }
        for (int c = 0; c < f->n; c++) {
            int shares = c == 1 || c == 2, wide = shares ? f->wide : 0, high = shares ? f->high : 0;
            want.w = AV_CEIL_RSHIFT(w, wide), want.h = AV_CEIL_RSHIFT(h, high);
            for (int p = 0; p < want.w * want.h; p++) {
                int x = (at[0] + (p % want.w << wide)) >> wide, y = (at[1] + (p / want.w << high)) >> high;
                want.v[p] = g_planes[c].v[y * g_planes[c].w + x];
            }
            expect_plane(text, f->n + c, &want, want.h, 0);
        }
        drawn++;
    }
    return drawn;
}

// The opacity of grey pictures: that of the same pixel, and the very number that the same picture has as RGBA.
static int check_grey_opacity(void) {
    static const struct {
        const char *format, *as, *text;
        int planes;
    } ROWS[] = {
        {"ya8", "rgba", "alphaextract[1]", 2},
        {"ya16le", "rgba64le", "alphaextract[1]", 2},
        {"ya16be", "rgba64be", "alphaextract[1]", 2},
        {"ya8", "rgba", "extractplanes=a[1]", 2},
        {"ya16le", "rgba64le", "extractplanes=a[1]", 2},
        {"ya16be", "rgba64be", "extractplanes=a[1]", 2},
        {"ya8", "rgba", "extractplanes=y+a[2][1]", 3},
        {"ya8", "rgba", "vflip,vflip,alphaextract[1]", 2},
    };
    static plane_t want;
    int drawn = 0;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(ROWS); i++) {
        job_t job = {1, {{33, 17}}, 1, ROWS[i].planes, 8};
        char text[200];
        snprintf(text, sizeof(text), "[a]format=%s,split[p][q];[p]format=%s,alphaextract[0];[q]%s", ROWS[i].format, ROWS[i].as,
                 ROWS[i].text);
        if (!sees(text, &job)) {
            break;
        }
        want.w = 33, want.h = 17;
        for (int p = 0; p < want.w * want.h; p++) {
            want.v[p] = number_at(0, p % want.w, p / want.w, 3);
        }
        expect_plane(text, 0, &want, want.h, 1); // swscale rounds it on its way in
        expect_plane(text, 1, &g_planes[0], want.h, 0);
        drawn++;
    }
    return drawn;
}

static uint8_t *crop_frame(const char *desc, const char *opt, const char *val, int32_t *cmd_rc) {
    static const int64_t CFG[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, 24, 16, 25, 1, 0, 0, 0};
    int64_t f = graph(desc, NAMES("in"), CFG);
    CHECK(f > 0);
    if (opt != NULL) {
        int32_t rc = pion_ffmpeg_filter_command(f, "crop", 4, opt, (int64_t)strlen(opt), val, (int64_t)strlen(val));
        if (cmd_rc != NULL) {
            *cmd_rc = rc;
            if (rc != 0) {
                EQ(pion_ffmpeg_filter_close(f), 0);
                return NULL;
            }
        } else {
            EQ(rc, 0);
        }
    }
    uint8_t in[24 * 16 * 4];
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 24; x++) {
            uint8_t *p = in + ((size_t)y * 24 + (size_t)x) * 4;
            p[0] = (uint8_t)(x * 6 + y);
            p[1] = (uint8_t)(y * 8 + x * 2);
            p[2] = (uint8_t)(255 - x * 5 - y * 2);
            p[3] = 255;
        }
    }
    EQ(pion_ffmpeg_filter_video(f, 0, in, (int64_t)sizeof(in), 24, 16, 0), 1);
    EQ(pion_ffmpeg_filter_end(f, 0), 0);
    int64_t info[8] = {0};
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_filter_next(f, &out, info), 12 * 12 * 4);
    EQ(pion_ffmpeg_filter_close(f), 0);
    return out;
}

// Sends every command in `cmds` on one open graph and checks that each answers `want`.
static void crop_check_cmds(const char *desc, const char *const cmds[][2], size_t n, int32_t want) {
    static const int64_t CFG[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, 24, 16, 25, 1, 0, 0, 0};
    int64_t f = graph(desc, NAMES("in"), CFG);
    CHECK(f > 0);
    for (size_t k = 0; k < n; k++) {
        int32_t rc = pion_ffmpeg_filter_command(f, "crop", 4, cmds[k][0], (int64_t)strlen(cmds[k][0]), cmds[k][1],
                                                (int64_t)strlen(cmds[k][1]));
        EQ(rc, want);
    }
    EQ(pion_ffmpeg_filter_close(f), 0);
}

// `crop=exact=1` with `hsub`/`vsub`: refused when an odd `x` would need `spread` (which changes `hsub`/`vsub`), kept intact when
// even, and runtime commands mentioning `hsub`/`vsub` are refused on a spread `crop` rather than silently shifting the window.
static int check_crop_subsampling(void) {
    static const int64_t CFG[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, 24, 16, 25, 1, 0, 0, 0};
    static const char *const REFUSED[] = {
        "format=nv12,crop=12:12:hsub+1:0:exact=1",
        "format=nv12,crop=12:12:h sub+1:0:exact=1",
        "format=nv12,crop=12:12:h\tsub+1:0:exact=1",
        "format=nv12,crop=12:12:3:vsub-2:exact=1",
        "format=nv12,crop=12:12:3:v sub:exact=1",
        "format=yuv420p10le,crop=12:12:hsub+1:0:exact=1",
        "format=yuv420p10le,crop=12:12:h su b+1:0:exact=1",
        "format=yuv420p10le,crop=12:12:3:vsub-2:exact=1",
        "format=yuv420p10le,crop=12:12:3:v\tsub:exact=1",
    };
    int ran = 0;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(REFUSED); i++) {
        int64_t f = graph(REFUSED[i], NAMES("in"), CFG);
        EQ(f, PION_FFMPEG_E_BAD_GRAPH);
        char why[256] = "";
        pion_ffmpeg_strerror((int32_t)f, why, sizeof(why));
        CHECK(strstr(why, "hsub") != NULL);
        ran++;
    }
    static const char *const FMTS[] = {"nv12", "yuv420p10le", "yuv420p"};
    for (size_t i = 0; i < FF_ARRAY_ELEMS(FMTS); i++) {
        const int spreads = strcmp(FMTS[i], "yuv420p") != 0;
        char g_expr[128], g_num[128], g_zero[128], g_odd[128], g_refy2[128];
        snprintf(g_expr, sizeof(g_expr), "format=%s,crop=12:12:2*hsub:vsub-2:exact=1", FMTS[i]);
        snprintf(g_num, sizeof(g_num), "format=%s,crop=12:12:4:0:exact=1", FMTS[i]);
        uint8_t *a = crop_frame(g_expr, NULL, NULL, NULL), *b = crop_frame(g_num, NULL, NULL, NULL);
        EQ(memcmp(a, b, 12 * 12 * 4), 0);
        pion_ffmpeg_free(a);
        snprintf(g_zero, sizeof(g_zero), "format=%s,crop=12:12:0:0:exact=1", FMTS[i]);
        snprintf(g_odd, sizeof(g_odd), "format=%s,crop=12:12:3:0:exact=1", FMTS[i]);
        snprintf(g_refy2, sizeof(g_refy2), "format=%s,crop=12:12:0:2:exact=1", FMTS[i]);
        // Unspread (`start=0`): `2*hsub` / `2 * h sub` == 4, `vsub` / `v\tsub` == 2; `hsub+1` / `h sub+1` refused on step>=2.
        static const char *const BAD0[][2] = {{"x", "hsub+1"}, {"x", "h sub+1"}, {"x", "h\tsub+1"}};
        crop_check_cmds(g_zero, BAD0, FF_ARRAY_ELEMS(BAD0), spreads ? PION_FFMPEG_E_COMMAND_VALUE : 0);
        static const char *const GOOD_X[] = {"2*hsub", "2 * h sub", "2*h\tsub"};
        for (size_t k = 0; k < FF_ARRAY_ELEMS(GOOD_X); k++) {
            uint8_t *c4 = crop_frame(g_zero, "x", GOOD_X[k], NULL);
            EQ(memcmp(c4, b, 12 * 12 * 4), 0);
            pion_ffmpeg_free(c4);
        }
        static const char *const GOOD_Y[] = {"vsub", "v sub", "v\tsub"};
        uint8_t *ey = crop_frame(g_refy2, NULL, NULL, NULL);
        for (size_t k = 0; k < FF_ARRAY_ELEMS(GOOD_Y); k++) {
            uint8_t *cy = crop_frame(g_zero, "y", GOOD_Y[k], NULL);
            EQ(memcmp(cy, ey, 12 * 12 * 4), 0);
            pion_ffmpeg_free(cy);
        }
        pion_ffmpeg_free(ey);
        // Spread (`start=3`): `hsub`/`vsub` commands (with or without spaces/tabs) refused on step>=2; plain numbers still work.
        static const char *const CMDS[][2] = {
            {"x", "hsub+1"}, {"x", "h sub + 1"}, {"x", "2*hsub"}, {"x", "2 * h sub"}, {"x", "2*h\tsub"},
            {"y", "vsub"},   {"y", "v sub"},     {"y", "v\tsub"},
        };
        crop_check_cmds(g_odd, CMDS, FF_ARRAY_ELEMS(CMDS), spreads ? PION_FFMPEG_E_COMMAND_VALUE : 0);
        uint8_t *n4 = crop_frame(g_odd, "x", "4", NULL);
        EQ(memcmp(n4, b, 12 * 12 * 4), 0);
        pion_ffmpeg_free(n4);
        // Even `x` with spaced `h sub` / `v\tsub` opens unspread and matches `4:0`.
        char g_sp[128];
        snprintf(g_sp, sizeof(g_sp), "format=%s,crop=12:12:2 * h sub:v\tsub-2:exact=1", FMTS[i]);
        uint8_t *sa = crop_frame(g_sp, NULL, NULL, NULL);
        EQ(memcmp(sa, b, 12 * 12 * 4), 0);
        pion_ffmpeg_free(sa);
        pion_ffmpeg_free(b);
        ran++;
    }
    return ran;
}

static void test_exact_places(void) {
    int crops = check_exact_crops(), grey = check_grey_opacity(), sub = check_crop_subsampling();
    if (crops + grey == 0) {
        printf("skipped: exact places, no such filter\n");
        return;
    }
    printf("ok exact places: %d crops, %d of opacity, %d subsampling checks\n", crops, grey, sub);
}

// ---------------------------------------------------------------------------------------------
// Beside filters that hand on a picture without a copy
// ---------------------------------------------------------------------------------------------

// `vflip` turns a picture and copies nothing, and many a filter crashes or draws wrong beside it. Behind each of these it has to
// turn what they draw, and before them it has to be the same as with a copy between.
static int check_turned(void) {
#define YUV420P {"yuv420p", "", "y+u+v", 3, 8, 1, 1}
#define YUV410P {"yuv410p", "", "y+u+v", 3, 8, 2, 2}
#define GRAY {"gray", "", "y", 1, 8, 0, 0}
#define GBRP16 {"gbrp16le", "", "g+b+r", 3, 16, 0, 0}
#define DEEP(format) {format, "format=gbrap16le,", "g+b+r+a", 4, 16, 0, 0} // not of `gbrp16`: swscale 8.0 to 9.0 leaves half out
    static const struct {
        const char *filter;
        format_t format;
        int inputs, w, h, other[2], pictures; // the size of the second input, if not the same
    } ROWS[] = {
        {"null", YUV420P, 1, 21, 19, {0, 0}, 1},
        {"avgblur=3", YUV420P, 1, 32, 24, {0, 0}, 1},
        {"colormatrix=bt601:bt709", YUV420P, 1, 21, 19, {0, 0}, 1},
        {"deshake", YUV410P, 1, 48, 36, {0, 0}, 2},
        {"deshake=edge=clamp", YUV420P, 1, 48, 36, {0, 0}, 2},
        {"fillborders=3:5:4:6:mode=margins", YUV420P, 1, 32, 24, {0, 0}, 1},
        {"framepack=lines", YUV410P, 2, 34, 26, {0, 0}, 1},
        {"framepack=lines", YUV420P, 2, 32, 21, {0, 0}, 1},
        {"gblur", YUV420P, 1, 36, 24, {0, 0}, 1},
        {"greyedge=difford=1:minknorm=0:sigma=1", DEEP("gbrp"), 1, 32, 24, {0, 0}, 1},
        {"haldclut", GBRP16, 2, 32, 24, {8, 8}, 1},
        {"haldclut", DEEP("gbrapf32le"), 2, 32, 24, {8, 8}, 1},
        {"interlace", GRAY, 1, 32, 24, {0, 0}, 2},
        {"interlace=lowpass=complex", YUV410P, 1, 34, 28, {0, 0}, 2},
        {"kerndeint=map=1:sharp=1:twoway=1", YUV420P, 1, 32, 24, {0, 0}, 2},
        {"kerndeint=map=1:sharp=1:twoway=1", DEEP("0rgb"), 1, 33, 25, {0, 0}, 2},
        {"lut3d=TABLE", DEEP("gbrpf32le"), 1, 32, 24, {0, 0}, 1},
        {"lut3d=TABLE", GBRP16, 1, 33, 25, {0, 0}, 1},
        {"lut3d=TABLE:interp=trilinear", DEEP("rgb48le"), 1, 32, 24, {0, 0}, 1},
        {"morpho=mode=gradient", YUV420P, 2, 32, 24, {8, 8}, 1},
        {"morpho=mode=blackhat", YUV410P, 2, 32, 24, {8, 8}, 1},
        {"oscilloscope=x=1:y=1:s=1:t=1:c=15", DEEP("ya16le"), 1, 32, 24, {0, 0}, 1},
        {"phase=A", YUV420P, 1, 32, 24, {0, 0}, 2},
        {"phase=a", DEEP("gbrap"), 1, 16, 16, {0, 0}, 2},
        {"super2xsai", DEEP("argb"), 1, 32, 24, {0, 0}, 1},
        {"super2xsai", DEEP("bgr565le"), 1, 21, 19, {0, 0}, 1},
        {"swaprect=w/2:h/2:0:0:w/2:h/2", YUV420P, 1, 32, 24, {0, 0}, 1},
        {"swaprect=w/2:h/2:0:0:w/2:h/2", DEEP("rgb24"), 1, 32, 24, {0, 0}, 1},
        {"tinterlace=mode=merge", YUV410P, 1, 34, 26, {0, 0}, 2},
        {"tinterlace=mode=pad", YUV420P, 1, 32, 21, {0, 0}, 2},
        {"tinterlace=mode=interleave_top:flags=vlpf", GRAY, 1, 32, 24, {0, 0}, 2},
        {"tinterlace=mode=interleave_top:flags=cvlpf", YUV410P, 1, 34, 28, {0, 0}, 2},
        {"tonemap", DEEP("gbrpf32le"), 1, 32, 24, {0, 0}, 1},
        {"tonemap=hable", DEEP("gbrapf32le"), 1, 32, 24, {0, 0}, 1},
        {"xpsnr", GBRP16, 2, 64, 48, {0, 0}, 1},
        {"xpsnr", GRAY, 2, 64, 48, {0, 0}, 1},
        // These have sources of their own.
        {"sine=d=0.1,avectorscope=s=64x48:draw=line", DEEP("rgba"), 0, 64, 48, {0, 0}, 1},
        {"sine=d=0.1,showcqt=s=64x48:axis_h=0:bar_h=24:sono_h=24", YUV420P, 0, 64, 48, {0, 0}, 1},
        {"sine=d=0.1,showspectrumpic=s=64x48:legend=0", DEEP("gbrp"), 0, 64, 48, {0, 0}, 1},
    };
#undef YUV420P
#undef YUV410P
#undef GRAY
#undef GBRP16
#undef DEEP
    // Without `vflip`, with one behind, with one before that is made good by hand, with one before.
    static const char *const BEFORE[] = {"copy", "copy", "copy,vflip,copy", "copy,vflip"};
    static plane_t want;
    int drawn = 0;
    for (int i = 0; i < (int)FF_ARRAY_ELEMS(ROWS); i++) {
        const format_t *f = &ROWS[i].format;
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        int n = ROWS[i].inputs, w = ROWS[i].w, h = ROWS[i].h, ways = n > 0 ? 4 : 2, len = 0;
        int w2 = ROWS[i].other[0] > 0 ? ROWS[i].other[0] : w, h2 = ROWS[i].other[1] > 0 ? ROWS[i].other[1] : h;
        job_t job = {n, {{w, h}, {w2, h2}}, ROWS[i].pictures, ways * f->n, f->bits};
        char text[1500], labels[64];
        for (int k = 0; k < n; k++) {
            char c = (char)('a' + k);
            len += snprintf(text + len, sizeof(text) - (size_t)len, "[%c]format=%s,split=4[%c0][%c1][%c2][%c3];", c, f->name, c, c,
                            c, c);
            for (int way = 0; way < ways; way++) {
                len += snprintf(text + len, sizeof(text) - (size_t)len, "[%c%d]%s[%c%d];", c, way, BEFORE[way], c - 'a' + 'A', way);
            }
        }
        for (int way = 0; way < ways; way++) {
            for (int k = 0; k < n; k++) {
                len += snprintf(text + len, sizeof(text) - (size_t)len, "[%c%d]", 'A' + k, way);
            }
            len += snprintf(text + len, sizeof(text) - (size_t)len, "%s,%s%sextractplanes=%s%s%s", ROWS[i].filter,
                            way == 1 ? "vflip," : "", f->read, f->planes, put_labels(labels, way * f->n, f->n),
                            way < ways - 1 ? ";" : "");
        }
        if (!sees(text, &job)) {
            continue;
        }
        for (int c = 0; c < f->n; c++) {
            const plane_t *one = &g_planes[c];
            want.w = one->w, want.h = one->h;
            for (int p = 0; p < one->w * one->h; p++) {
                want.v[p] = one->v[(one->h - 1 - p / one->w) * one->w + p % one->w];
            }
            expect_plane(text, f->n + c, &want, want.h, 0);
            if (ways > 2) {
                expect_plane(text, 3 * f->n + c, &g_planes[2 * f->n + c], want.h, 0);
            }
        }
        drawn++;
    }
    return drawn;
}

// Other neighbours, and filters between that hand on what they get: each graph draws the same as with a `copy` in the place that
// is marked with `|`.
static int check_neighbours(void) {
    static const struct {
        const char *text, *format; // what goes in
        int inputs;
    } ROWS[] = {
        {"maskedclamp|,pad=80:60:8:6", "gray", 3},
        {"maskedclamp|,pad=80:60:8:6", "gbrp", 3},
        {"tonemap=hable|,pad=80:60:8:6", "gbrapf32le", 1},
        {"tonemap=hable|,crop=33:31:7:9", "gbrapf32le", 1},
        {"crop=33:31:7:9|,lut3d=TABLE", "gbrpf32le", 1},
        {"crop=33:31:7:9|,null,lut3d=TABLE", "gbrapf32le", 1},
        {"format=gbrp,vflip|,scale=64:48,super2xsai", "rgb24", 1},
        {"vflip|,crop=40:32:8:4,kerndeint=map=1", "yuv420p", 1},
        {"vflip|,hflip=enable=0,phase=A", "yuv420p", 1},
        {"vflip|,scale=64:48,transpose=passthrough=landscape,phase=A", "yuv420p", 1},  // neither has anything to do
        {"vflip|,crop=33:31:7:9:exact=1,format=yuv420p,phase=A", "yuv420p10le", 1},    // `crop` has aids of its own
        {"vflip|,crop=34:32:7:8:exact=1,interlace=lowpass=complex", "yuv420p10le", 1}, // here too
        {"vflip|,scale=40:32,phase=A", "yuv420p", 1},
        {"vflip|,select=1,setpts=PTS,fps=25,setsar=1,trim=start=0,colormatrix=bt601:bt709", "yuv420p", 1},
        {"vflip|,split[x][y];[x]phase=A[z];[z][y]vstack", "yuv420p", 1},
        {"super2xsai|,hflip=enable=0,vflip", "argb", 1},
        {"super2xsai|,pad=130:100:1:2,vflip", "argb", 1},
        {"vectorscope|,crop=64:48:90:90,super2xsai", "yuv444p", 1},
        {"vectorscope|,crop=64:48:90:90,phase=A", "yuva444p", 1},
        {"vflip|,vflip,kerndeint", "yuv420p", 1},
        {"vflip|,field,super2xsai", "rgb24", 1},
        // The six of `GO_BY_OTHERS` get no `copy` and take the picture as it lies.
        {"vflip|,alphaextract", "yuva420p", 1},
        {"vflip|,extractplanes=u", "yuv420p", 1},
        {"vflip|,histogram,scale=64:64:flags=area", "yuv420p10le", 1},
        {"vflip|,thistogram,scale=64:64:flags=area", "gbrp", 1},
        {"vflip|,vectorscope,scale=64:64:flags=area", "yuv444p", 1},
        {"vflip|,waveform=filter=color:c=7,scale=64:64:flags=area", "yuv422p", 1},
    };
    int drawn = 0;
    for (int i = 0; i < (int)FF_ARRAY_ELEMS(ROWS); i++) {
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        const char *mark = strchr(ROWS[i].text, '|');
        job_t job = {ROWS[i].inputs, {{64, 48}, {64, 48}, {64, 48}}, 2, 8, 16};
        char text[1000];
        int len = 0;
        for (int k = 0; k < job.inputs; k++) {
            len += snprintf(text + len, sizeof(text) - (size_t)len, "[%c]format=%s,split[s%d][t%d];[s%d]copy[p%d];[t%d]copy[q%d];",
                            'a' + k, ROWS[i].format, k, k, k, k, k, k);
        }
        for (int way = 0; way < 2; way++) {
            for (int k = 0; k < job.inputs; k++) {
                len += snprintf(text + len, sizeof(text) - (size_t)len, "[%c%d]", "pq"[way], k);
            }
            char rest[200];
            snprintf(rest, sizeof(rest), "%s%s", way == 0 ? ",copy" : "", mark + 1);
            for (char *x = rest; way == 1 && *x != 0; x++) { // labels of its own
                *x = *x == 'x' && x[-1] == '[' ? 'u' : *x == 'y' && x[-1] == '[' ? 'v' : *x == 'z' && x[-1] == '[' ? 'w' : *x;
            }
            len += snprintf(text + len, sizeof(text) - (size_t)len, "%.*s%s,format=gbrap16le,extractplanes=g+b+r+a%s",
                            (int)(mark - ROWS[i].text), ROWS[i].text, rest, way == 0 ? "[0][1][2][3];" : "[4][5][6][7]");
        }
        if (!sees(text, &job)) {
            continue;
        }
        for (int c = 0; c < 4; c++) {
            expect_plane(text, 4 + c, &g_planes[c], g_planes[c].h, 0);
        }
        drawn++;
    }
    return drawn;
}

// What is put beside a filter leaves the others the formats that they worked in, so that they draw what they always did. Of each
// two the first has it in front of a filter that takes RGB as well, the second only behind it.
static int check_formats(void) {
    static const char *const ROWS[][2] = {
        {"vflip,negate", "negate,vflip"},
        {"vflip,negate,vflip,hue=h=40", "negate,hue=h=40"},
        {"crop=20:16,gblur=sigma=1:steps=2,crop=8:8,negate", "crop=20:16,gblur=sigma=1:steps=2,negate,crop=8:8"},
        {"maskedclamp,vflip,negate", "maskedclamp,negate,vflip"},
    };
    static const char *const FORMATS[] = {"yuv444p", "yuv444p10le", "gbrp", "gray"};
    int drawn = 0;
    for (int i = 0; i < (int)FF_ARRAY_ELEMS(ROWS) * (int)FF_ARRAY_ELEMS(FORMATS); i++) {
        const char *const *row = ROWS[i % (int)FF_ARRAY_ELEMS(ROWS)], *format = FORMATS[i / (int)FF_ARRAY_ELEMS(ROWS)];
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        job_t job = {strncmp(row[0], "masked", 6) == 0 ? 3 : 1, {{32, 24}, {32, 24}, {32, 24}}, 1, 8, 16};
        char text[1000];
        int len = 0;
        for (int k = 0; k < job.inputs; k++) {
            len += snprintf(text + len, sizeof(text) - (size_t)len, "[%c]format=%s,split[p%d][q%d];", 'a' + k, format, k, k);
        }
        for (int way = 0; way < 2; way++) {
            for (int k = 0; k < job.inputs; k++) {
                len += snprintf(text + len, sizeof(text) - (size_t)len, "[%c%d]", "pq"[way], k);
            }
            len += snprintf(text + len, sizeof(text) - (size_t)len, "%s,format=gbrap16le,extractplanes=g+b+r+a%s", row[way],
                            way == 0 ? "[0][1][2][3];" : "[4][5][6][7]");
        }
        if (!sees(text, &job)) {
            continue;
        }
        for (int c = 0; c < 4; c++) {
            expect_plane(text, 4 + c, &g_planes[c], g_planes[c].h, 0);
        }
        drawn++;
    }
    return drawn;
}

static void test_turned_pictures(void) {
    int turned = check_turned(), others = check_neighbours(), formats = check_formats();
    if (turned + others + formats == 0) {
        printf("skipped: turned pictures, no such filter\n");
        return;
    }
    printf("ok turned pictures: %d filters beside vflip, %d and %d other graphs\n", turned, others, formats);
}

// The first picture of a graph with nothing but its own sources, its size in `w` and `h`. What opening said, if it did not open.
static int64_t own_picture(const char *text, uint8_t **out, int *w, int *h) {
    static const int64_t NOTHING[] = {0, 1, 0, 0};
    int64_t f = pion_ffmpeg_filter_open(text, (int64_t)strlen(text) + 1, NOTHING), info[9], shown[7];
    if (f <= 0) {
        return f;
    }
    EQ(pion_ffmpeg_filter_output(f, shown), 0);
    EQ(shown[0], PION_FFMPEG_KIND_VIDEO);
    *w = (int)shown[1], *h = (int)shown[2];
    EQ(pion_ffmpeg_filter_next(f, out, info), (int64_t)*w * *h * 4);
    for (int i = 0; i < 1; i++) { // one more behind it, to catch multi-frame faults without wasting CI time
        uint8_t *next = NULL;
        int64_t n = pion_ffmpeg_filter_next(f, &next, info);
        CHECK(n >= 0);
        pion_ffmpeg_free(next);
        if (n == 0) {
            break;
        }
    }
    EQ(pion_ffmpeg_filter_close(f), 0);
    return f;
}

// A graph with nothing but its own sources, and what comes of it.
typedef struct {
    const char *text;
    int32_t status;        // 0: it works
    int w, h, x, y, light; // the picture, a place in it and how light that is; -1: it only has to be opaque
    const char *says;      // when it is refused
} own_graph_t;

// Opens the graphs of `rows` one after the other and holds them against what their rows say. How many it did, which is less than
// `n` where this build of FFmpeg lacks a filter.
static size_t run_own_graphs(const own_graph_t *rows, size_t n) {
    char why[512];
    size_t i = 0;
    int wrong = 0;
    for (; i < n; i++) {
        const own_graph_t *r = &rows[i];
        uint8_t *rgba = NULL;
        int w = r->w, h = r->h, light = r->light;
        int64_t f = own_picture(r->text, &rgba, &w, &h);
        if (f == PION_FFMPEG_E_NO_FILTER) {
            break;
        }
        why[0] = 0;
        if (f < 0) {
            pion_ffmpeg_strerror((int32_t)f, why, sizeof(why));
        }
        const uint8_t *p = f > 0 ? rgba + ((size_t)r->y * (size_t)w + (size_t)r->x) * 4 : (const uint8_t *)"\0\0\0\0";
        if ((f < 0 ? f : 0) != r->status || w != r->w || h != r->h || (f < 0 && strstr(why, r->says) == NULL) ||
            (f > 0 && (p[3] < 253 || (light >= 0 && (abs(p[0] - light) > 2 || abs(p[1] - light) > 2 || abs(p[2] - light) > 2))))) {
            fprintf(stderr, "%s: %lld %dx%d, %d %d %d %d, %s\n", r->text, (long long)f, w, h, p[0], p[1], p[2], p[3], why);
            wrong++;
        }
        pion_ffmpeg_free(rgba);
    }
    EQ(wrong, 0);
    return i;
}

// Filters that draw what they measured, in sizes or with options FFmpeg gets wrong: the graph does not open, and says what works.
// That does, up to the last size or value that is refused, and has drawn where something belongs.
static void test_measured_pictures(void) {
#define LOUD "aevalsrc=1:d=0.08,ahistogram=" // the loudest there is, whose column is the last one
#define SCOPE "color=red:s=64x48:d=0.08,format=rgba,datascope=axis=1:"
#define SYNC(options) "avsynctest=d=1:" options "[a][v];[a]anullsink;[v]vflip,vflip"
    static const own_graph_t GRAPHS[] = {
        {LOUD "hmode=sign", PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "where the width is even: give it `size=1281x720` and put `scale=1280:720` behind it, or give it `ascale=lin`"},
        {LOUD "hmode=sign:size=1281x720,scale=1280:720", 0, 1280, 720, 1279, 30, -1, NULL},
        {LOUD "hmode=sign:size=1281x720,scale=1280:720,format=yuv420p", 0, 1280, 720, 1279, 30, -1, NULL},
        {LOUD "hmode=sign:ascale=lin", 0, 1280, 720, 1279, 30, 255, NULL},
        {LOUD "hmode=sign:size=16x16", PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "give it `size=17x16` and put `scale=16:16` behind"},
        {LOUD "hmode=sign:size=17x16:rheight=0.5", 0, 17, 16, 16, 4, 255, NULL},
        {LOUD "hmode=sign:size=15x16:rheight=0.5,vflip", 0, 15, 16, 14, 11, 255, NULL},
        {LOUD "size=16x16:rheight=0.5", 0, 16, 16, 15, 4, 255, NULL},
        {LOUD "size=64x40:dmode=separate:rheight=1", PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "takes the whole height: give it `rheight=0.9` and at least 2 rows"},
        {LOUD "size=64x40:dmode=separate:rheight=0.9", 0, 64, 40, 63, 20, -1, NULL},
        {LOUD "size=64x40:dmode=separate:rheight=0.99,vflip", 0, 64, 40, 63, 20, -1, NULL},
        {LOUD "size=64x1:dmode=separate", PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "and at least 2 rows"},
        {LOUD "size=64x2:dmode=separate:rheight=0.9,vflip", 0, 64, 2, 63, 0, -1, NULL},
        {LOUD "size=64x40:rheight=1", 0, 64, 40, 63, 20, 255, NULL},
        {SCOPE "size=60x9", PION_FFMPEG_E_LIMIT, 0, 0, 0, 0, 0,
         "at 60x9, which has no room for its numbers: `size=60x10` is enough"},
        {SCOPE "size=60x10", 0, 60, 10, 12, 0, 77, NULL},
        {SCOPE "size=60x10,vflip", 0, 60, 10, 12, 9, 77, NULL},
        {SCOPE "size=9x60", PION_FFMPEG_E_LIMIT, 0, 0, 0, 0, 0, "at 9x60, which has no room for its numbers: `size=10x60` is"},
        {SCOPE "size=10x60,vflip", 0, 10, 60, 0, 59 - 28, 77, NULL},
        {SCOPE "size=20x480:y=99", PION_FFMPEG_E_LIMIT, 0, 0, 0, 0, 0, "`size=30x480` is enough"},
        {SCOPE "size=30x480:y=99", 0, 30, 480, 0, 28, 77, NULL},
        {"color=red:s=64x48:d=0.2,format=rgba,datascope=size=9x9:opacity=1", 0, 9, 9, 0, 0, 0, NULL},
        {SYNC("size=1x17"), PION_FFMPEG_E_LIMIT, 0, 0, 0, 0, 0, "at 1x17: it needs `size=2x17` or more"},
        {SYNC("size=2x16"), PION_FFMPEG_E_LIMIT, 0, 0, 0, 0, 0, "at 2x16: it needs `size=2x17` or more"},
        {SYNC("size=2x17"), 0, 2, 17, 0, 12, 255, NULL},
        {SYNC("size=250x17:framerate=25"), 0, 250, 17, 125, 12, 255, NULL},
        {SYNC("size=250x34:framerate=999/1000"), PION_FFMPEG_E_LIMIT, 0, 0, 0, 0, 0,
         "with `framerate=999/1000`: it needs `framerate=1` or more"},
        {SYNC("size=250x17:framerate=1"), 0, 250, 17, 125, 12, 255, NULL},
    };
    if (run_own_graphs(GRAPHS, FF_ARRAY_ELEMS(GRAPHS)) < FF_ARRAY_ELEMS(GRAPHS)) { // a slim build has none of them
        printf("skipped: measured pictures, no such filter\n");
        return;
    }
    printf("ok measured pictures: %d graphs\n", (int)FF_ARRAY_ELEMS(GRAPHS));
#undef LOUD
#undef SCOPE
#undef SYNC
}

// White over black, both of `h` rows, or whatever else `rest` makes of the two. In a format with half the rows of colour older
// versions of FFmpeg make `color` only as high as an even number, so it is made in another one first.
#define PLANE(colour, format, h) "color=" colour ":s=64x" h ":d=0.08,format=gbrp,format=" format
#define PAIR(format, h, rest) PLANE("white", format, h) "[a];" PLANE("black", format, h) "[b];[a][b]" rest

// Pictures below or beside each other, of an odd size in a format where pixels share a colour, whatever comes behind.
static void test_stacked_pictures(void) {
    static const own_graph_t GRAPHS[] = {
        {PAIR("yuv420p", "33", "vstack"), 0, 64, 66, 63, 65, 0, NULL},
        {PAIR("yuv420p", "33", "vstack,vflip"), 0, 64, 66, 63, 65, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,format=yuv420p,vflip"), 0, 64, 66, 63, 65, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,null,vflip,vflip"), 0, 64, 66, 63, 65, 0, NULL},
        {PAIR("yuv420p", "34", "vstack,vflip"), 0, 64, 68, 63, 67, 255, NULL},
        {PAIR("yuva420p10", "33", "vstack,vflip"), 0, 64, 66, 63, 65, 255, NULL},
        {PAIR("yuv410p", "34", "vstack,vflip"), 0, 64, 68, 63, 67, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,pad=h=ih+2"), 0, 64, 68, 63, 65, 0, NULL},
        {PAIR("yuv420p", "33", "vstack,pad=h=ih+2:y=2"), 0, 64, 68, 63, 2, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,pad=h=ih+2:y=2,vflip"), 0, 64, 68, 63, 65, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,vflip,pad=h=ih+2:y=2"), 0, 64, 68, 63, 67, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,transpose=1,vflip"), 0, 66, 64, 65, 0, 255, NULL},
        {PAIR("yuv420p", "33", "vstack[c];color=white:s=64x66:d=0.2,format=yuv420p[d];[d][c]concat,vflip"), 0, 64, 66, 63, 65, 255,
         NULL},
        {PAIR("yuv420p", "33", "xstack=grid=1x2,vflip"), 0, 64, 66, 63, 65, 255, NULL},
        {PAIR("yuv420p", "33", "xstack=inputs=2:layout=0_0|0_h0,vflip"), 0, 64, 66, 63, 65, 255, NULL},
        {PAIR("yuv420p", "33", "xstack=grid=2x1,vflip"), 0, 128, 33, 63, 32, 255, NULL}, // beside each other
        {PAIR("yuv420p", "33", "xstack=inputs=2:layout=0_0|w0_0,vflip"), 0, 128, 33, 64, 32, 0, NULL},
        {PAIR("yuv420p", "33", "xstack=inputs=2:layout=0_0|64_1,vflip"), 0, 128, 34, 127, 0, 0, NULL},
    };
    int stacks = check_stacks();
    size_t n = run_own_graphs(GRAPHS, FF_ARRAY_ELEMS(GRAPHS));
    EQ(n, FF_ARRAY_ELEMS(GRAPHS)); // every build has these filters
    printf("ok stacked pictures: %d compared, %d other graphs\n", stacks, (int)n);
}

// Filters that work on two fields or put two pictures together line by line, in heights that end with half a row of colour, and
// `framepack` with opacity, which it knows nothing of.
static void test_packed_pictures(void) {
    static const own_graph_t GRAPHS[] = {
        {PAIR("rgba", "34", "framepack=sbs"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "framepack crashes or draws wrong in FFmpeg with pictures that have opacity (gbrap): before each of its inputs put "
         "`format=gbrp`"},
        {PAIR("rgba,format=gbrp", "34", "framepack=sbs"), 0, 128, 34, 64, 33, 0, NULL},
        {PAIR("yuva420p", "34", "framepack=tab"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "that have opacity (yuva420p): before each of its inputs put `format=yuv420p`"},
        {PAIR("yuva420p,format=yuv420p", "33", "framepack=tab,vflip"), 0, 64, 66, 63, 65, 255, NULL},
        {PAIR("yuva422p10", "34", "framepack=lines"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "before each of its inputs put `format=yuv422p10le`"},
        {PAIR("yuva422p10,format=yuv422p10le", "34", "framepack=lines"), 0, 64, 68, 63, 67, 0, NULL},
        {PAIR("rgba", "34", "framepack=columns"), 0, 128, 34, 1, 33, 0, NULL},
        {PAIR("rgba", "34", "framepack=frameseq"), 0, 64, 34, 63, 33, 255, NULL},
        {PAIR("yuv420p", "33", "framepack=lines"), 0, 64, 66, 63, 65, 0, NULL},
        {PAIR("yuv420p", "33", "framepack=lines,vflip"), 0, 64, 66, 63, 65, 255, NULL},
        // `waveform` with `lowpass` and subsampled colours at odd sizes: enlarged for overlay/stack/1-component parade, refused
        // for multi-component parade.
        {"color=white:s=33x27:d=0.1,format=gbrp,format=yuv420p,waveform=m=0:c=7", 0, 768, 27, 0, 0, -1, NULL},
        {"color=white:s=33x27:d=0.1,format=gbrp,format=yuv420p,waveform=m=1:c=7", 0, 33, 768, 0, 0, -1, NULL},
        {"color=white:s=33x27:d=0.1,format=gbrp,format=yuv411p,waveform=m=1:c=7:d=overlay", 0, 33, 256, 0, 0, -1, NULL},
        {"color=white:s=33x27:d=0.1,format=gbrp,format=yuv420p,waveform=m=0:c=7:d=parade", PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "waveform crashes or draws wrong in FFmpeg at 33x27 in yuv420p: put `scale=33:28` before it"},
        {"color=white:s=33x27:d=0.1,format=gbrp,format=yuv420p,scale=33:28,waveform=m=0:c=7:d=parade", 0, 256, 84, 0, 0, -1, NULL},
        {"color=white:s=33x27:d=0.1,format=gbrp,format=yuv420p,waveform=m=1:c=7:d=parade", PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "waveform crashes or draws wrong in FFmpeg at 33x27 in yuv420p: put `scale=34:27` before it"},
        {"color=white:s=33x27:d=0.1,format=gbrp,format=yuv420p,scale=34:27,waveform=m=1:c=7:d=parade", 0, 102, 256, 0, 0, -1, NULL},
    };
    int heights = check_heights() + check_waveforms();
    if (run_own_graphs(GRAPHS, FF_ARRAY_ELEMS(GRAPHS)) < FF_ARRAY_ELEMS(GRAPHS)) {
        printf("skipped: packed pictures, no such filter\n");
        return;
    }
    printf("ok packed pictures: %d heights, %d other graphs\n", heights, (int)FF_ARRAY_ELEMS(GRAPHS));
}
#undef PAIR
#undef PLANE

#if defined(PION_FFMPEG_TESTING)
int pion_ffmpeg_test_motion_mended(const char *version, uint32_t libavfilter);
void pion_ffmpeg_test_lack_filter(const char *name);
int pion_ffmpeg_test_count_filter(int64_t h, const char *name);
const char *pion_ffmpeg_test_scope(int64_t h, int i, enum AVPixelFormat *gets, enum AVPixelFormat *gives);

// What helps a filter is made of others. An FFmpeg that lacks one of these refuses the graph, and what it says to write works.
static void test_lacking_aids(void) {
    static const struct {
        const char *lacks, *text;
        int32_t status; // 0 where only some systems need the aid
        const char *says, *instead;
    } ROWS[] = {
        {"tile", "color=s=5x3:d=0.1,format=gbrp,format=yuv420p,gblur=sigma=2", 0,
         "a picture of 5x3 (yuv420p) is too small for gblur, FFmpeg would draw it wrong: make it larger before, 68x8 is enough for "
         "all",
         "color=s=68x8:d=0.1,format=yuv420p,gblur=sigma=2"},
        {"fillborders", "color=s=1x60:d=0.1,format=gray,gblur", 0, "a picture of 1x60 (gray) is too small for gblur",
         "color=s=68x60:d=0.1,format=gray,gblur"},
        {"scale", "color=s=40x33:d=0.1,format=gbrp,format=yuv420p,split[a][b];[a][b]vstack", PION_FFMPEG_E_BAD_GRAPH,
         "vstack crashes or draws wrong in FFmpeg with a size like 40x33 in yuv420p: before each of its inputs put "
         "`format=yuv444p`",
         "color=s=40x33:d=0.1,format=gbrp,format=yuv420p,split[a][b];[a]format=yuv444p[c];[b]format=yuv444p[d];[c][d]vstack"},
        {"tile", "color=s=33x40:d=0.1,format=gbrp,format=yuva420p10,split[a][b];[a][b]xstack=inputs=2:layout=0_0|w0_0", 0,
         "xstack crashes or draws wrong in FFmpeg with a size like 33x40 in yuva420p10le: before each of its inputs put "
         "`format=yuva444p10`",
         "color=s=33x40:d=0.1,format=yuva444p10,split[a][b];[a][b]xstack=inputs=2:layout=0_0|w0_0"},
        {"scale", "color=s=40x40:d=0.1,format=nv12,crop=20:20:3:0:exact=1", PION_FFMPEG_E_BAD_GRAPH,
         "crop with `exact=1` draws wrong in FFmpeg where `x` is odd in nv12: put `format=yuv444p` before it",
         "color=s=40x40:d=0.1,format=nv12,format=yuv444p,crop=20:20:3:0:exact=1"},
        {"scale", "color=s=40x40:d=0.1,format=ya8,alphaextract", PION_FFMPEG_E_BAD_GRAPH,
         "alphaextract draws wrong in FFmpeg with pictures of the format ya8: put `format=yuva444p` before it",
         "color=s=40x40:d=0.1,format=ya8,format=yuva444p,alphaextract"},
        {"scale", "color=s=40x40:d=0.1,format=ya16le,extractplanes=a", PION_FFMPEG_E_BAD_GRAPH,
         "extractplanes draws wrong in FFmpeg with pictures of the format ya16le: put `format=yuva444p16` before it",
         "color=s=40x40:d=0.1,format=ya16le,format=yuva444p16,extractplanes=a"},
        {"scale", "color=s=40x40:d=0.1,format=ya16be,extractplanes=a", PION_FFMPEG_E_BAD_GRAPH,
         "extractplanes draws wrong in FFmpeg with pictures of the format ya16be: put `format=yuva444p16be` before it",
         "color=s=40x40:d=0.1,format=ya16be,format=yuva444p16be,extractplanes=a"},
        {"tile", "color=s=40x33:d=0.1,format=gbrp,format=yuv420p,split[a][b];[a][b]framepack=lines", PION_FFMPEG_E_BAD_GRAPH,
         "framepack crashes or draws wrong in FFmpeg with a height like 33 in yuv420p: put `scale=40:34` before it",
         "color=s=40x33:d=0.1,format=gbrp,format=yuv420p,scale=40:34,split[a][b];[a][b]framepack=lines"},
        {"tile", "color=s=40x34:d=0.1,format=yuv420p,kerndeint", PION_FFMPEG_E_BAD_GRAPH,
         "kerndeint crashes or draws wrong in FFmpeg with a height like 34 in yuv420p: put `scale=40:36` before it",
         "color=s=40x34:d=0.1,format=yuv420p,scale=40:36,kerndeint"},
        {"tile", "color=s=33x27:d=0.1,format=gbrp,format=yuv420p,waveform=m=0:c=7", PION_FFMPEG_E_BAD_GRAPH,
         "waveform crashes or draws wrong in FFmpeg at 33x27 in yuv420p: put `scale=33:28` before it",
         "color=s=33x27:d=0.1,format=gbrp,format=yuv420p,scale=33:28,waveform=m=0:c=7"},
        {"copy", "color=s=40x40:d=0.1,format=gbrpf32le,crop=20:20:3:0,lut3d=TABLE", 0,
         "lut3d crashes in FFmpeg behind `crop` with pictures of floating point: put `format=gbrp16` before it",
         "color=s=40x40:d=0.1,format=gbrpf32le,crop=20:20:3:0,format=gbrp16,lut3d=TABLE"},
        {"copy", "color=s=40x40:d=0.1,format=yuv420p,vflip,phase", PION_FFMPEG_E_BAD_GRAPH,
         "phase crashes or draws wrong in FFmpeg behind vflip: put `copy` or a format conversion between them",
         "color=s=40x40:d=0.1,format=yuv420p,vflip,format=yuv444p,format=yuv420p,phase"},
        {"copy", "color=s=40x40:d=0.1,format=yuv420p,vflip,kerndeint", PION_FFMPEG_E_BAD_GRAPH,
         "kerndeint crashes or draws wrong in FFmpeg behind vflip: put `copy` or a format conversion between them",
         "color=s=40x40:d=0.1,format=yuv420p,vflip,format=yuv444p,format=yuv420p,kerndeint"},
        {"null", "color=s=40x40:d=0.1,format=gbrpf32le,tonemap,pad=104:72", PION_FFMPEG_E_BAD_GRAPH,
         "tonemap crashes or draws wrong in FFmpeg before pad: put `null` or `copy` between them",
         "color=s=40x40:d=0.1,format=gbrpf32le,tonemap,copy,pad=104:72"},
        {"null", "color=s=40x40:d=0.1,format=yuv420p,fillborders=left=2,vflip", PION_FFMPEG_E_BAD_GRAPH,
         "vflip crashes or draws wrong in FFmpeg behind fillborders: put `null` or `copy` between them",
         "color=s=40x40:d=0.1,format=yuv420p,fillborders=left=2,copy,vflip"},
        {"null", "color=s=40x40:d=0.1,format=yuv420p,split=3[a][b][c];[a][b][c]maskedclamp,pad=104:72", PION_FFMPEG_E_BAD_GRAPH,
         "maskedclamp crashes or draws wrong in FFmpeg before pad: put `null` or `copy` between them",
         "color=s=40x40:d=0.1,format=yuv420p,split=3[a][b][c];[a][b][c]maskedclamp,copy,pad=104:72"},
    };
    int refused = 0, opened = 0;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(ROWS); i++) {
        static const int64_t ONLY_A_FILE[] = {0, 1, 1, 0}, NO_FILES[] = {0, 1, 0, 0};
        char why[512] = "", path[512];
        const char *text = name_table(ROWS[i].text, path);
        pion_ffmpeg_test_lack_filter(ROWS[i].lacks);
        int64_t f = path[0] != 0 ? graph(text, path, (int64_t)strlen(path) + 1, ONLY_A_FILE) : graph(text, "", 0, NO_FILES);
        if (f < 0) {
            pion_ffmpeg_strerror((int32_t)f, why, sizeof(why));
        }
        if (path[0] != 0) {
            unlink(path);
        }
        text = name_table(ROWS[i].instead, path);
        int64_t g = path[0] != 0 ? graph(text, path, (int64_t)strlen(path) + 1, ONLY_A_FILE) : graph(text, "", 0, NO_FILES);
        if (path[0] != 0) {
            unlink(path);
        }
        pion_ffmpeg_test_lack_filter("");
        if (g == PION_FFMPEG_E_NO_FILTER) {
            EQ(f, PION_FFMPEG_E_NO_FILTER);
            continue;
        }
        if (g < 0 || (f > 0 && ROWS[i].status != 0) || (f < 0 && strstr(why, ROWS[i].says) == NULL)) {
            fprintf(stderr, "%s without %s: %lld %s; %s: %lld\n", ROWS[i].text, ROWS[i].lacks, (long long)f, why, ROWS[i].instead,
                    (long long)g);
            exit(1);
        }
        if (f > 0) {
            EQ(pion_ffmpeg_filter_close(f), 0);
        }
        EQ(pion_ffmpeg_filter_close(g), 0);
        refused += f < 0;
        opened++;
    }
    // Safe paths (and minimal builds without `null` or `copy`) still open when those helpers are absent.
    static const char *const SAFE_LACKING[] = {
        "vflip",
        "hflip,vflip",
        "vflip,negate",
        "hflip,vflip,split[a][b];[a]scale=20:20[c];[b]scale=20:20[d];[c][d]hstack",
    };
    static const char *const ABSENT[] = {"null", "copy"};
    for (size_t a = 0; a < FF_ARRAY_ELEMS(ABSENT); a++) {
        pion_ffmpeg_test_lack_filter(ABSENT[a]);
        for (size_t i = 0; i < FF_ARRAY_ELEMS(SAFE_LACKING); i++) {
            int64_t f = graph(SAFE_LACKING[i], NAMES("in"), ONE_VIDEO);
            if (f == PION_FFMPEG_E_NO_FILTER) {
                continue;
            }
            CHECK(f > 0);
            EQ(pion_ffmpeg_filter_close(f), 0);
        }
        pion_ffmpeg_test_lack_filter("");
    }
    if (avfilter_get_by_name("alphaextract") != NULL) {
        int64_t f = graph("format=ya16be,alphaextract", NAMES("in"), ONE_VIDEO);
        enum AVPixelFormat gets = AV_PIX_FMT_NONE, gives = AV_PIX_FMT_NONE;
        CHECK(f > 0 && pion_ffmpeg_test_scope(f, 0, &gets, &gives) != NULL);
        EQ(gets, AV_PIX_FMT_YUVA444P16BE);
        EQ(gives, AV_PIX_FMT_GRAY16BE);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    printf("ok lacking aids: %d graphs, %d refused\n", opened, refused);
}

// Nothing is put beside filters that need nothing: what costs time stays out of the graphs that most programs have.
static void test_no_aids(void) {
    static const struct {
        const char *text;
        int nulls, copies, tiles;
    } ROWS[] = {
        {"vflip", 0, 0, 0},
        {"vflip,scale=40:30", 0, 0, 0},
        {"scale=40:30,vflip", 1, 0, 0},
        {"hflip,vflip", 0, 0, 0},
        {"vflip,crop=20:20,setpts=PTS,fps=10,scale=40:30", 0, 0, 0},
        {"vflip,transpose=1,format=yuv420p", 0, 0, 0},
        {"vflip,scale=40:30,negate", 0, 0, 0}, // `scale` made a picture of its own
        {"format=yuv420p,vflip,format=gbrp,negate", 1, 0, 0},
        {"vflip,transpose=1,negate", 0, 0, 0},
        {"vflip,negate", 0, 0, 0},
        {"format=yuv420p,vflip,negate", 1, 0, 0},
        {"vflip,vflip,negate", 0, 0, 0},
        {"vflip,scale=iw:ih,swaprect", 0, 1, 0},
        {"format=yuv420p,vflip,scale=iw:ih,phase", 1, 1, 0},
        {"format=yuv420p,vflip,phase", 1, 1, 0},
        {"format=yuv420p,vflip,phase,vflip,phase", 2, 2, 0},
        {"crop=33:31:3:5,negate", 0, 0, 0},
        {"crop=33:31:3:5,format=yuv420p,negate,pad=40:40:2:2", 0, 0, 0},
        {"split[a][b];[b]negate[c];[a][c]vstack", 0, 0, 0},
        {"split[a][b];[b]negate[c];[a][c]hstack,format=yuv420p", 0, 0, 0},
        {"format=yuv420p,split[a][b];[b]negate[c];[a][c]vstack", 0, 0, 0},
        {"format=yuv420p,crop=32:32:4:4:exact=1", 0, 0, 0},
        {"format=nv12,crop=32:32:4:3:exact=1", 0, 0, 0},
        {"format=yuv420p,crop=31:31:3:3:exact=1", 0, 0, 0},
        {"scale=33:31,format=nv12,crop=20:20:2*hsub:vsub-2:exact=1", 0, 0, 0},
        {"format=yuv420p,crop=40:33:0:0:exact=1,split[a][b];[b]negate[c];[a][c]hstack", 0, 0, 0},
        {"format=yuv420p,waveform=m=0:c=7", 0, 0, 0},
        {"format=yuv420p,scale=33:27,waveform=m=0:c=1", 0, 0, 0},
        {"format=yuv444p,scale=33:27,waveform=m=0:c=7", 0, 0, 0},
        {"format=yuv420p,scale=33:27,waveform=m=0:c=7:filter=flat", 0, 0, 0},
        {"gblur=sigma=2", 0, 0, 0},
    };
    int checked = 0;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(ROWS); i++) {
        int64_t f = graph(ROWS[i].text, NAMES("in"), ONE_VIDEO);
        if (f == PION_FFMPEG_E_NO_FILTER) {
            continue;
        }
        CHECK(f > 0);
        int nulls = pion_ffmpeg_test_count_filter(f, "null"), copies = pion_ffmpeg_test_count_filter(f, "copy"),
            tiles = pion_ffmpeg_test_count_filter(f, "tile");
        if (nulls != ROWS[i].nulls || copies != ROWS[i].copies || tiles != ROWS[i].tiles) {
            fprintf(stderr, "%s: %d times `null`, %d times `copy`, %d times `tile`\n", ROWS[i].text, nulls, copies, tiles);
            exit(1);
        }
        EQ(pion_ffmpeg_filter_close(f), 0);
        checked++;
    }
    // They count among the filters that a graph may have (`scale,vflip` puts one `null` before each `vflip`).
    static char many[12 * (PION_FFMPEG_MAX_FILTERS / 3 + 1) + 4];
    for (int n = PION_FFMPEG_MAX_FILTERS / 3 + 1; n > 0; n -= PION_FFMPEG_MAX_FILTERS / 3 + 1 - 10) {
        for (int i = 0; i < n; i++) {
            memcpy(many + i * 12, "scale,vflip,", 12);
        }
        many[n * 12 - 1] = 0;
        memcpy(many + n * 12, "in", 3);
        int64_t f = pion_ffmpeg_filter_open(many, (int64_t)(n * 12 + 3), ONE_VIDEO);
        if (n > 10) {
            EQ(f, PION_FFMPEG_E_LIMIT);
        } else {
            CHECK(f > 0);
            EQ(pion_ffmpeg_filter_close(f), 0);
        }
    }
    printf("ok no aids: %d graphs\n", checked);
}

// `minterpolate` with `mc_mode=aobmc`: refused in the versions that get it wrong, and only where they do.
static void test_pictures_between(void) {
    static const struct {
        const char *version;
        uint32_t libavfilter;
        int is_mended;
    } VERSIONS[] = {
        {"5.1", AV_VERSION_INT(8, 44, 100), 0},     {"5.1.10-0+deb12u1", AV_VERSION_INT(8, 44, 100), 0},
        {"5.1.11", AV_VERSION_INT(8, 44, 100), 1},  {"6.0.1", AV_VERSION_INT(9, 3, 100), 0},
        {"n6.1.6", AV_VERSION_INT(9, 12, 100), 0},  {"n6.1.7", AV_VERSION_INT(9, 12, 100), 1},
        {"7.0.99", AV_VERSION_INT(10, 1, 100), 0},  {"7.1.5-0+deb13u1", AV_VERSION_INT(10, 4, 100), 0},
        {"7.1.16", AV_VERSION_INT(10, 4, 100), 1},  {"8.0.3", AV_VERSION_INT(11, 4, 100), 0},
        {"8.0.4", AV_VERSION_INT(11, 4, 100), 1},   {"8.1", AV_VERSION_INT(11, 14, 100), 0},
        {"8.1.4", AV_VERSION_INT(11, 14, 100), 1},  {"9.0.2", AV_VERSION_INT(12, 1, 100), 0},
        {"9.0.3", AV_VERSION_INT(12, 1, 100), 1},   {"9.1", AV_VERSION_INT(12, 8, 100), 1},
        {"10.0", AV_VERSION_INT(13, 1, 100), 1},    {"N-121000-g0123456789", AV_VERSION_INT(12, 7, 100), 0},
        {"N-124000", AV_VERSION_INT(12, 8, 0), 1},  {"2026-12-01-git-0123456789", AV_VERSION_INT(12, 9, 100), 1},
        {"git", AV_VERSION_INT(11, 14, 100), 0},    {"", AV_VERSION_INT(12, 7, 255), 0},
    };
    for (size_t i = 0; i < FF_ARRAY_ELEMS(VERSIONS); i++) {
        if (pion_ffmpeg_test_motion_mended(VERSIONS[i].version, VERSIONS[i].libavfilter) != VERSIONS[i].is_mended) {
            fprintf(stderr, "FFmpeg %s: not %d\n", VERSIONS[i].version, VERSIONS[i].is_mended);
            exit(1);
        }
    }
#define BETWEEN(size, options) "testsrc2=s=" size ":r=10:d=0.4,format=yuv420p,minterpolate=fps=20:mi_mode=mci:" options
    int mended = pion_ffmpeg_test_motion_mended(av_version_info(), avfilter_version());
    const own_graph_t GRAPHS[] = {
        {BETWEEN("66x50", "mc_mode=aobmc"), mended ? 0 : PION_FFMPEG_E_BAD_GRAPH, mended ? 66 : 0, mended ? 50 : 0, 65, 49, -1,
         "at 66x50, which is no multiple of 16: give it `me_mode=bidir` or `mc_mode=obmc`"},
        {BETWEEN("66x50", "mc_mode=aobmc:me_mode=bidir"), 0, 66, 50, 65, 49, -1, NULL},
        {BETWEEN("66x50", "mc_mode=obmc"), 0, 66, 50, 65, 49, -1, NULL},
        {BETWEEN("64x48", "mc_mode=aobmc"), 0, 64, 48, 63, 47, -1, NULL},
        {BETWEEN("72x56", "mc_mode=aobmc:mb_size=8"), 0, 72, 56, 71, 55, -1, NULL},
    };
#undef BETWEEN
    if (run_own_graphs(GRAPHS, FF_ARRAY_ELEMS(GRAPHS)) < FF_ARRAY_ELEMS(GRAPHS)) {
        printf("skipped: pictures between, no such filter\n");
        return;
    }
    printf("ok pictures between: %d graphs\n", (int)FF_ARRAY_ELEMS(GRAPHS));
}
#else
static void test_lacking_aids(void) { printf("skipped: lacking aids, needs PION_FFMPEG_TESTING\n"); }
static void test_no_aids(void) { printf("skipped: no aids, needs PION_FFMPEG_TESTING\n"); }
static void test_pictures_between(void) { printf("skipped: pictures between, needs PION_FFMPEG_TESTING\n"); }
#endif
