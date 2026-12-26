// Tests of `pion_ffmpeg_faults.h`. A part of `pion_ffmpeg_test.c`, included once.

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

// These four behind filters that take every format, and pictures of formats that some of them do not take: FFmpeg from 7.0 on
// ended the process. The picture is the same as without the filters between, or both graphs are refused in words.
static void test_half_answers(void) {
    static const char *const FILTERS[] = {"extractplanes=y",
                                          "histogram,scale=64:48",
                                          "vectorscope,scale=64:48",
                                          "waveform,scale=64:48",
                                          "waveform=filter=flat,scale=64:48",
                                          "waveform=filter=color,scale=64:48"};
    static const char *const FORMATS[] = {
        "nv12",      "nv16",      "p010le",      "yuyv422",     "rgba",        "rgb24",       "rgba64le",  "gbrp",
        "gbrap",     "gray",      "gray16le",    "ya8",         "pal8",        "rgb565le",    "yuv420p",   "yuva420p",
        "gbrap10le", "gbrpf32le", "yuv420p10le", "yuv420p10be", "yuv440p10le", "yuv420p16le", "gray10le",  "monow",
    };
    static uint8_t want[64 * 48 * 4], got[64 * 48 * 4];
    int drawn = 0, refused = 0;
    char why[512];
    for (size_t i = 0; i < FF_ARRAY_ELEMS(FILTERS) * FF_ARRAY_ELEMS(FORMATS); i++) {
        if (!takes(PLAIN, (int)i, 5)) {
            continue;
        }
        const char *filter = FILTERS[i / FF_ARRAY_ELEMS(FORMATS)], *format = FORMATS[i % FF_ARRAY_ELEMS(FORMATS)];
        char plain[100], behind[100];
        snprintf(plain, sizeof(plain), "format=%s,%s", format, filter);
        snprintf(behind, sizeof(behind), "format=%s,null,fps=%d,%s", format, FPS, filter);
        int64_t a = one_picture(plain, 64, 48, 0, want);
        if (a == PION_FFMPEG_E_NO_FILTER) { // a slim build
            continue;
        }
        int64_t b = one_picture(behind, 64, 48, 0, got);
        if ((a > 0) != (b > 0) || (a > 0 && memcmp(want, got, sizeof(want)) != 0)) {
            fprintf(stderr, "%s: %lld, %s: %lld, or another picture\n", plain, (long long)a, behind, (long long)b);
            exit(1);
        }
        drawn += a > 0;
        refused += a == PION_FFMPEG_E_BAD_GRAPH;
    }
    // Every format of this FFmpeg into each of them, since a new one may look like those they take and not be one
    // (`yuv444p10msble`): the graph opens or is refused, and never ends the process.
    int opened = 0, k = 0;
    for (const AVPixFmtDescriptor *d = av_pix_fmt_desc_next(NULL); d != NULL; d = av_pix_fmt_desc_next(d)) {
        for (size_t i = 0; i < FF_ARRAY_ELEMS(FILTERS); i++) {
            if (!takes(PLAIN, k++, 5)) {
                continue;
            }
            char text[100];
            snprintf(text, sizeof(text), "format=%s,%s", d->name, FILTERS[i]);
            int64_t one = graph(text, NAMES("in"), ONE_VIDEO);
            if (one > 0) {
                EQ(pion_ffmpeg_filter_close(one), 0);
                opened++;
            }
        }
    }
    int64_t f = graph("waveform", NAMES("in"), ONE_VIDEO); // of the RGBA it is given
    if (f != PION_FFMPEG_E_NO_FILTER) {
        EQ(f, PION_FFMPEG_E_BAD_GRAPH);
        pion_ffmpeg_strerror((int32_t)f, why, sizeof(why));
        CHECK(strstr(why, "waveform cannot take pictures of the format rgba: put `format=yuv444p` before it") != NULL);
        printf("ok half answers: %d drawn, %d refused, %d opened\n", drawn, refused, opened);
    } else {
        printf("skipped: half answers, no such filter\n");
    }
}

// A picture of one colour stays as it is, however it is blurred. In sizes FFmpeg gets wrong the graph does not open, and says why.
static void test_small_blurs(void) {
    static const int SIZES[] = {1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 18, 31, 32, 33, 34, 35, 60};
    static const char *const FORMATS[] = {"gray", "yuv420p", "yuv444p10le", "gbrp"};
    static uint8_t got[60 * 60 * 4];
    int drawn = 0, refused = 0;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(SIZES) * FF_ARRAY_ELEMS(SIZES) * FF_ARRAY_ELEMS(FORMATS); i++) {
        if (!takes(PLAIN, (int)i, 5)) {
            continue;
        }
        int w = SIZES[i % FF_ARRAY_ELEMS(SIZES)], h = SIZES[i / FF_ARRAY_ELEMS(SIZES) % FF_ARRAY_ELEMS(SIZES)];
        const char *format = FORMATS[i / FF_ARRAY_ELEMS(SIZES) / FF_ARRAY_ELEMS(SIZES)];
        char text[100], why[512];
        snprintf(text, sizeof(text), "format=%s,gblur=sigma=2:steps=2", format);
        int64_t f = one_picture(text, w, h, 1, got);
        if (f == PION_FFMPEG_E_NO_FILTER) {
            printf("skipped: small blurs, no such filter\n");
            return;
        }
        if (f <= 0) {
            pion_ffmpeg_strerror((int32_t)f, why, sizeof(why));
            if (f != PION_FFMPEG_E_LIMIT || strstr(why, "is too small for gblur") == NULL || (w >= 34 && h >= 4)) {
                fprintf(stderr, "%s, %dx%d: %lld %s\n", text, w, h, (long long)f, why);
                exit(1);
            }
            refused++;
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
        drawn++;
    }
    printf("ok small blurs: %d drawn, %d refused\n", drawn, refused);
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
    for (int i = 0; i < 40; i++) { // those behind it, one second of most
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
    int32_t status;        // 0: it works; MAYBE: with FFmpeg from 8.1 on, an older one may be refused
    int w, h, x, y, light; // the picture, a place in it and how light that is; -1: it only has to be opaque
    const char *says;      // when it is refused
} own_graph_t;

#define MAYBE 1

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
        int32_t status = r->status;
        if (status == MAYBE) {
            status = f < 0 && avfilter_version() < AV_VERSION_INT(11, 14, 0) ? PION_FFMPEG_E_BAD_GRAPH : 0;
        }
        const uint8_t *p = f > 0 ? rgba + ((size_t)r->y * (size_t)w + (size_t)r->x) * 4 : (const uint8_t *)"\0\0\0\0";
        if ((f < 0 ? f : 0) != status || w != r->w || h != r->h || (f < 0 && strstr(why, r->says) == NULL) ||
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
#define LOUD "aevalsrc=1:d=0.5,ahistogram=" // the loudest there is, whose column is the last one
#define SCOPE "color=red:s=64x48:d=0.2,format=rgba,datascope=axis=1:"
#define SYNC(options) "avsynctest=d=2:" options "[a][v];[a]anullsink;[v]vflip,vflip"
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
#define PLANE(colour, format, h) "color=" colour ":s=64x" h ":d=0.2,format=gbrp,format=" format
#define PAIR(format, h, rest) PLANE("white", format, h) "[a];" PLANE("black", format, h) "[b];[a][b]" rest

// Whether FFmpeg's pictures of `w` x 66 in yuv420p have a row of colour more than they need. `scale` makes this one, in the way
// that `vstack` makes its own.
static int has_spare_row(int w) {
    char text[96];
    snprintf(text, sizeof(text), "color=s=%dx66:d=0.1,format=gbrp,format=yuv420p,buffersink", w);
    AVFilterGraph *graph = avfilter_graph_alloc();
    AVFilterInOut *in = NULL, *out = NULL;
    AVFrame *one = av_frame_alloc();
    CHECK(graph != NULL && one != NULL);
    graph->nb_threads = 1;
    CHECK(avfilter_graph_parse_ptr(graph, text, &in, &out, NULL) >= 0);
    AVFilterContext *sink = graph->filters[graph->nb_filters - 1];
    EQ(avfilter_graph_config(graph, NULL), 0);
    EQ(av_buffersink_get_frame(sink, one), 0);
    int64_t rows = (one->buf[1]->data + one->buf[1]->size - one->data[1]) / one->linesize[1];
    av_frame_free(&one);
    avfilter_graph_free(&graph);
    return rows > 33;
}

// Pictures below each other, of an odd height in a format with half the rows of colour. Whether FFmpeg draws them right depends on
// its version, on the size and on the filter behind: where it does not, the graph does not open, and says what works.
static void test_stacked_pictures(void) {
    static const own_graph_t GRAPHS[] = {
        {PAIR("yuv420p", "33", "vstack"), MAYBE, 64, 66, 63, 65, 0, "with a height like 33 in yuv420p: before each of its inputs"},
        {PAIR("yuv420p", "33", "vstack,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "vstack crashes or draws wrong in FFmpeg with a height like 33 in yuv420p: before each of its inputs put `scale=64:-2`, "
         "which makes it even, or `format=yuv444p`"},
        {PAIR("yuv420p,scale=64:-2", "33", "vstack,vflip"), 0, 64, 68, 63, 67, 255, NULL},
        {PAIR("yuv420p,format=yuv444p", "33", "vstack,vflip"), 0, 64, 66, 63, 65, 255, NULL},
        {PAIR("yuv420p", "34", "vstack,vflip"), 0, 64, 68, 63, 67, 255, NULL},
        {PAIR("yuva420p10", "33", "vstack,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "even, or `format=yuva444p10`"},
        {PAIR("yuva420p10,format=yuva444p10", "33", "vstack,vflip"), 0, 64, 66, 63, 65, 255, NULL},
        {PAIR("yuv410p", "34", "vstack"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "with a height like 34 in yuv410p: before each of its inputs put `format=yuv444p`"},
        {PAIR("yuv410p,format=yuv444p", "34", "vstack,vflip"), 0, 64, 68, 63, 67, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,format=yuv420p,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "a height like 33"},
        {PAIR("yuv420p", "33", "vstack,null,vflip"), MAYBE, 64, 66, 63, 65, 255, "a height like 33"},
        {PAIR("yuv420p", "33", "vstack,vflip,vflip"), MAYBE, 64, 66, 63, 65, 0, "a height like 33"},
        // `pad` makes a larger picture: what comes behind that one counts, and on which side its new rows are.
        {PAIR("yuv420p", "33", "vstack,pad=h=ih+2"), 0, 64, 68, 63, 65, 0, NULL},
        {PAIR("yuv420p", "33", "vstack,pad=h=ih+2:y=2"), MAYBE, 64, 68, 63, 2, 255, "a height like 33"},
        {PAIR("yuv420p", "33", "vstack,pad=h=ih+2,vflip"), 0, 64, 68, 63, 67, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,pad=h=ih+2:y=2,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "a height like 33"},
        {PAIR("yuv420p", "33", "vstack,pad=h=ih+3:y=3,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "a height like 33"},
        {PAIR("yuv420p", "33", "vstack,pad=h=ih+4:y=-1,vflip"), 0, 64, 70, 63, 67, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,vflip,pad=h=ih+2:y=2"), 0, 64, 68, 63, 67, 255, NULL},
        {PAIR("yuv420p", "33", "vstack,vflip,pad=h=ih+2"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "a height like 33"},
        {PAIR("yuv420p", "33", "vstack,transpose=1:passthrough=portrait,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "a height like 33"},
        {PAIR("yuv420p", "33", "vstack,transpose=1,vflip"), MAYBE, 66, 64, 65, 0, 255, "a height like 33"},
        {PAIR("yuv420p", "33", "vstack[c];color=white:s=64x66:d=0.2,format=yuv420p[d];[d][c]concat,vflip"),
         PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "a height like 33"},
        {PAIR("yuv420p", "33", "xstack=grid=1x2,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "xstack crashes or draws wrong"},
        {PAIR("yuv420p", "33", "xstack=inputs=2:layout=0_0|0_h0,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "a height like 33"},
        {PAIR("yuv420p", "33", "xstack=grid=2x1,vflip"), 0, 128, 33, 63, 32, 255, NULL}, // beside each other
        {PAIR("yuv420p", "33", "xstack=inputs=2:layout=0_0|w0_0,vflip"), 0, 128, 33, 64, 32, 0, NULL},
        {PAIR("yuv420p", "33", "xstack=inputs=2:layout=0_0|64_1,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0,
         "a height like 33"},
        {PAIR("yuv420p", "33", "xstack=inputs=2:layout=0_0|64_2,vflip"), 0, 128, 35, 127, 0, 0, NULL},
        {PAIR("yuv420p,scale=64:-2", "33", "xstack=grid=1x2,vflip"), 0, 64, 68, 63, 67, 255, NULL},
    };
    size_t n = run_own_graphs(GRAPHS, FF_ARRAY_ELEMS(GRAPHS));
    EQ(n, FF_ARRAY_ELEMS(GRAPHS)); // every build has these filters
    int opened = 0;
    for (int w = 8; w <= 129; w += w % 8 == 0 ? 1 : 7) { // FFmpeg's lines get longer in steps of 8 to 64 columns
        char text[128];
        uint8_t *rgba = NULL;
        int wide = 0, high = 0;
        snprintf(text, sizeof(text), "color=s=%dx33:d=0.1,format=gbrp,format=yuv420p,split[a][b];[a][b]vstack", w);
        int works = own_picture(text, &rgba, &wide, &high) > 0;
        EQ(works, has_spare_row(w));
        pion_ffmpeg_free(rgba);
        opened += works;
    }
    printf("ok stacked pictures: %d graphs, and %d of 32 widths\n", (int)n, opened);
}

// `framepack` with opacity, which it knows nothing of, and line by line, where it is like pictures below each other.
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
        {PAIR("yuv420p", "33", "framepack=lines"), MAYBE, 64, 66, 63, 65, 0,
         "framepack crashes or draws wrong in FFmpeg with a height like 33"},
        {PAIR("yuv420p", "33", "framepack=lines,vflip"), PION_FFMPEG_E_BAD_GRAPH, 0, 0, 0, 0, 0, "a height like 33 in yuv420p"},
        {PAIR("yuv420p,scale=64:-2", "33", "framepack=lines,vflip"), 0, 64, 68, 63, 67, 255, NULL},
    };
    if (run_own_graphs(GRAPHS, FF_ARRAY_ELEMS(GRAPHS)) < FF_ARRAY_ELEMS(GRAPHS)) {
        printf("skipped: packed pictures, no such filter\n");
        return;
    }
    printf("ok packed pictures: %d graphs\n", (int)FF_ARRAY_ELEMS(GRAPHS));
}
#undef PAIR
#undef PLANE

#if defined(PION_FFMPEG_TESTING)
int pion_ffmpeg_test_motion_mended(const char *version, uint32_t libavfilter);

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
#define BETWEEN(size, options) "testsrc2=s=" size ":r=10:d=0.6,format=yuv420p,minterpolate=fps=20:mi_mode=mci:" options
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
static void test_pictures_between(void) { printf("skipped: pictures between, needs PION_FFMPEG_TESTING\n"); }
#endif
