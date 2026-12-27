// Tests of `pion_ffmpeg_yuv.h`. A part of `pion_ffmpeg_test.c`, included once, behind those of filter commands and of
// `pion_ffmpeg_rgba.h`.

#if defined(PION_FFMPEG_TESTING)
void pion_ffmpeg_test_end_in_rgba(int always);
int pion_ffmpeg_test_end_format(int64_t h, int i);

#define FORGETS_MATRIX (LIBAVFILTER_VERSION_MAJOR == 10 && LIBAVFILTER_VERSION_MINOR < 4) // FFmpeg 7.0, see `yuv_before`

// With an opacity, and JPEG's, which are of full range by their name.
static const enum AVPixelFormat MORE_FORMATS[] = {AV_PIX_FMT_YUVA420P, AV_PIX_FMT_YUVA422P, AV_PIX_FMT_YUVA444P,
#if !FORGETS_MATRIX
                                                  AV_PIX_FMT_YUVJ420P, AV_PIX_FMT_YUVJ422P, AV_PIX_FMT_YUVJ444P
#endif
};

// Format `i` of those that our loops take over, or AV_PIX_FMT_NONE behind the last one.
static enum AVPixelFormat yuv_format(int i) {
    const int films = FF_ARRAY_ELEMS(RAW_FORMATS) - 1; // but not grey, the last one
    CHECK(RAW_FORMATS[films] == AV_PIX_FMT_GRAY8);
    if (i < films) {
        return RAW_FORMATS[i];
    }
    return i < films + (int)FF_ARRAY_ELEMS(MORE_FORMATS) ? MORE_FORMATS[i - films] : AV_PIX_FMT_NONE;
}

static int has_alpha(enum AVPixelFormat f) { return (av_pix_fmt_desc_get(f)->flags & AV_PIX_FMT_FLAG_ALPHA) != 0; }

// A graph of one kind of pictures, of `w` x `h`. With `theirs` FFmpeg makes the RGBA, as it does of any other graph.
static int64_t yuv_graph(const char *text, int w, int h, int wide, int theirs) {
    const int64_t cfg[] = {1, 1, 0, wide, PION_FFMPEG_KIND_VIDEO, w, h, FPS, 1, 0, 0, 0};
    pion_ffmpeg_test_end_in_rgba(theirs);
    int64_t f = graph(text, NAMES("in"), cfg);
    pion_ffmpeg_test_end_in_rgba(0);
    return f;
}

// Any number everywhere, the opacity too, but that in the lower half only at one pixel of each row, all others being opaque; or
// like a film, moved by `kind` - 1.
static uint8_t *yuv_picture(int w, int h, int kind) {
    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4);
    CHECK(rgba != NULL);
    uint32_t dice = (uint32_t)(w * 31 + h);
    for (int i = 0; i < w * h * 4; i++) {
        int x = i / 4 % w + kind, y = i / 4 / w, c = i % 4;
        dice = dice * 1664525u + 1013904223u;
        rgba[i] = kind == 0 ? (uint8_t)(dice >> 24) : (uint8_t)(128 + 90 * sin(x * (0.05 + 0.02 * c) + y * 0.07 + c));
        if (kind == 0 && c == 3 && y >= h / 2 && x != y * 7 % w) {
            rgba[i] = 255;
        }
    }
    return rgba;
}

// Sends one picture and takes the one that comes; the caller frees it with `pion_ffmpeg_free`.
static uint8_t *through(int64_t f, const uint8_t *rgba, int w, int h, int64_t size) {
    int64_t info[9];
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, (int64_t)w * h * 4, w, h, PION_FFMPEG_UNKNOWN), 1);
    EQ(pion_ffmpeg_filter_next(f, &out, info), size);
    return out;
}

// As opaque as each other, and no colour further apart than `most`, on average not more than `mean`.
static void expect_near(const char *what, const uint8_t *a, const uint8_t *b, int pixels, int most, double mean) {
    int far = 0, alpha = 0;
    double sum = 0;
    for (int i = 0; i < pixels * 4; i++) {
        int off = abs(a[i] - b[i]);
        if (i % 4 == 3) {
            alpha = FFMAX(alpha, off);
        } else {
            far = FFMAX(far, off);
            sum += off;
        }
    }
    if (alpha != 0 || far > most || sum > mean * 3 * pixels) {
        fprintf(stderr, "%s: up to %d apart, on average %.3f, the opacity %d\n", what, far, sum / (3.0 * pixels), alpha);
        exit(1);
    }
}

// Which pictures come out of a graph in YUV, for our loops; of all others FFmpeg makes the RGBA, as it always did.
static void test_yuv_ends(void) {
    static const char *const others[] = {"null",           "hflip",               "format=gray", "format=gbrp",
                                         "format=yuv440p", "format=yuva420p10le", "format=bgra", "format=yuv420p,format=rgba",
#if FORGETS_MATRIX
                                         "format=yuvj420p", "format=yuvj422p,vflip", "format=yuvj444p",
#endif
                                         "format=yuv420p,scale=32:24"};
    char text[128];
    int ours = 0;
    for (int i = 0; yuv_format(i) != AV_PIX_FMT_NONE; i++) {
        const enum AVPixelFormat format = yuv_format(i);
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
        for (int k = 0; k < 8; k++) { // also behind a filter that takes any format, of odd sizes, and as 16 bits
            const int w = W + k % 2, h = H + k / 2 % 2, wide = k == 7 ? PION_FFMPEG_WIDE_PICTURES : 0;
            const int halves = (w % 2 != 0 && d->log2_chroma_w != 0) || (h % 2 != 0 && d->log2_chroma_h != 0);
            snprintf(text, sizeof(text), "format=%s%s", d->name, k >= 4 ? ",vflip" : "");
            int64_t f = yuv_graph(text, w, h, wide, 0);
            if (f <= 0) { // an old FFmpeg writes a format that it cannot read
                CHECK(yuv_graph(text, w, h, wide, 1) == f);
                continue;
            }
            EQ(pion_ffmpeg_test_end_format(f, 0), wide ? AV_PIX_FMT_RGBA64 : halves ? AV_PIX_FMT_RGBA : format);
            ours += !wide && !halves;
            uint8_t *rgba = yuv_picture(w, h, 0);
            pion_ffmpeg_free(through(f, rgba, w, h, (int64_t)w * h * (wide ? 8 : 4)));
            free(rgba);
            EQ(pion_ffmpeg_filter_close(f), 0);
        }
    }
    CHECK(ours >= 60);
    for (size_t i = 0; i < FF_ARRAY_ELEMS(others); i++) {
        int64_t f = yuv_graph(others[i], W, H, 0, 0);
        CHECK(f > 0);
        EQ(pion_ffmpeg_test_end_format(f, 0), AV_PIX_FMT_RGBA);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    printf("ok yuv ends\n");
}

// The same pictures as FFmpeg makes: of every format, matrix and range, which the frames say, and where they say nothing. swscale
// spreads chroma with a filter of its own there, and cuts that short in pictures of less than 14 pixels. Of 10 bits of full range
// it takes a quarter, where our loops divide by 1023 / 255.
static void test_yuv_same(void) {
    static const struct {
        const char *to, *said;
    } matrices[] = {{"bt601", "smpte170m"}, {"bt709", "bt709"}, {"bt2020", "bt2020nc"}, {"smpte240m", "smpte240m"}, {"fcc", "fcc"}};
    static const int sizes[][2] = {{64, 48}, {34, 28}, {16, 70}, {33, 27}, {3, 5}, {1, 1}};
    const int says = avfilter_get_by_name("setparams") != NULL; // else `scale` alone, which does so since FFmpeg 7
    char text[256], before[64], behind[64];
    int compared = 0, row = 0;
    for (int i = 0; yuv_format(i) != AV_PIX_FMT_NONE; i++) {
        const enum AVPixelFormat format = yuv_format(i);
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(format);
        const int spread = d->log2_chroma_w != 0 || d->log2_chroma_h != 0;
        const double mean = spread ? 0.6 : d->comp[0].depth > 8 ? 0.4 : 0.1;
        for (int k = -1; k < 2 * (int)FF_ARRAY_ELEMS(matrices); k++) {
            const char *range = k < 0 ? "unknown" : k % 2 ? "full" : "limited";
            before[0] = behind[0] = 0;
            if (k >= 0) {
                snprintf(before, sizeof(before), "scale=out_color_matrix=%s:out_range=%s,", matrices[k / 2].to, range);
            }
            if (says) {
                snprintf(behind, sizeof(behind), ",setparams=colorspace=%s:range=%s", k < 0 ? range : matrices[k / 2].said, range);
            }
            for (int s = 0; s < (spread ? 3 : (int)FF_ARRAY_ELEMS(sizes)); s++) {
                if (!takes(PLAIN, row++, 7)) {
                    continue;
                }
                const int w = sizes[s][0], h = sizes[s][1], size = w * h * 4;
                snprintf(text, sizeof(text), "%sformat=%s%s%s", before, d->name, behind, (i + k + s) % 2 ? ",vflip,vflip" : "");
                int64_t ours = yuv_graph(text, w, h, 0, 0), theirs = yuv_graph(text, w, h, 0, 1);
                if (ours <= 0) {
                    EQ(ours, theirs);
                    continue;
                }
                CHECK(pion_ffmpeg_test_end_format(ours, 0) == format && pion_ffmpeg_test_end_format(theirs, 0) == AV_PIX_FMT_RGBA);
                uint8_t *rgba = yuv_picture(w, h, 0);
                uint8_t *a = through(ours, rgba, w, h, size), *b = through(theirs, rgba, w, h, size);
                expect_near(text, a, b, w * h, spread ? 8 : 1, mean);
                if (!spread && (says || k < 0)) { // and so back to what went in; `scale` may change an opacity by 1 there
                    for (int p = 3; p < size; p += 4) {
                        CHECK(abs(a[p] - (has_alpha(format) ? rgba[p] : 255)) <= 1);
                        rgba[p] = a[p];
                    }
                    expect_near(text, a, rgba, w * h, 3, 1);
                }
                pion_ffmpeg_free(a);
                pion_ffmpeg_free(b);
                free(rgba);
                CHECK(pion_ffmpeg_filter_close(ours) == 0 && pion_ffmpeg_filter_close(theirs) == 0);
                compared++;
            }
        }
    }
    CHECK(compared >= (has_all(PLAIN) ? 500 : 70));
    printf("ok yuv same: %d graphs\n", compared);
}

// Such a graph is opened twice, and both have to be alike in what `pion_ffmpeg_faults.h` does: filters that are put before all
// others, though they are not the first of the text, and pictures below each other of a height that not every FFmpeg can make.
// It opens or is refused, in the same words, as one of which FFmpeg makes the RGBA, and draws the same.
static void test_yuv_twice(void) {
#define TWO(format) "format=" format ",split[a][b];[a][b]"
    static const struct {
        const char *text;
        int h;
    } rows[] = {{"format=yuv444p,hue=h=30,waveform", H},
                {"format=yuv420p,null,vectorscope", H},
                {"format=yuva420p,hflip,split[a][b];[b]extractplanes=a,negate[c];[a][c]alphamerge", H},
                {TWO("yuv420p") "vstack", 33},
                {TWO("yuv420p") "vstack,vflip", 33},
                {TWO("yuv420p") "vstack,pad=h=ih+2", 33},
                {TWO("yuv420p") "vstack,pad=h=ih+2:y=2", 33},
                {TWO("yuv420p") "vstack,pad=h=ih+2:y=2,vflip", 33},
                {TWO("yuva420p") "vstack", 33},
                {TWO("yuv420p10") "vstack", 33},
                {TWO("yuv420p") "xstack=grid=1x2", 33},
                {TWO("yuv420p") "xstack=grid=1x2,vflip", 33},
                {TWO("yuv420p") "framepack=lines", 33},
                {TWO("yuv420p") "framepack=lines,vflip", 33},
                {TWO("yuva420p") "framepack", H},
                {TWO("yuva420p") "framepack=tab,vflip", H},
                {"format=yuv420p,datascope=size=8x8:axis=1", H}};
#undef TWO
    int drawn = 0, refused = 0, lacking = 0;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(rows); i++) {
        const char *text = rows[i].text;
        const int h = rows[i].h;
        uint8_t *rgba = yuv_picture(W, h, 0), *out[2] = {NULL, NULL};
        char why[2][512] = {"", ""};
        int64_t f[2], shown[2][7] = {{0}, {0}};
        for (int theirs = 0; theirs < 2; theirs++) {
            f[theirs] = yuv_graph(text, W, h, 0, theirs);
            if (f[theirs] <= 0) {
                pion_ffmpeg_strerror((int32_t)f[theirs], why[theirs], sizeof(why[theirs]));
                continue;
            }
            CHECK((pion_ffmpeg_test_end_format(f[theirs], 0) == AV_PIX_FMT_RGBA) == theirs);
            EQ(pion_ffmpeg_filter_output(f[theirs], shown[theirs]), 0);
            out[theirs] = through(f[theirs], rgba, W, h, shown[theirs][1] * shown[theirs][2] * 4);
            EQ(pion_ffmpeg_filter_close(f[theirs]), 0);
        }
        if ((f[0] > 0) != (f[1] > 0) || (f[0] <= 0 && f[0] != f[1]) || strcmp(why[0], why[1]) != 0 ||
            memcmp(shown[0], shown[1], sizeof(shown[0])) != 0) {
            fprintf(stderr, "%s: %lld %s, but of FFmpeg's RGBA %lld %s\n", text, (long long)f[0], why[0], (long long)f[1], why[1]);
            exit(1);
        }
        if (f[0] > 0) {
            expect_near(text, out[0], out[1], (int)(shown[0][1] * shown[0][2]), 8, 0.6);
            drawn++;
        }
        refused += f[0] == PION_FFMPEG_E_BAD_GRAPH || f[0] == PION_FFMPEG_E_LIMIT;
        lacking += f[0] == PION_FFMPEG_E_NO_FILTER; // in a slim build
        pion_ffmpeg_free(out[0]);
        pion_ffmpeg_free(out[1]);
        free(rgba);
    }
    CHECK(drawn >= 9 && refused + lacking >= 3);
    printf("ok yuv twice: %d drawn, %d refused\n", drawn, refused);
}

// Such a picture is FFmpeg's until it is copied, once, also after the graph was closed; upside down and out of the middle too.
static void test_yuv_late(void) {
    enum { N = 4 };
    static const char *const graphs[] = {"format=yuv420p", "format=yuva444p,vflip", "format=yuva420p,crop=20:16:4:2",
                                         "format=yuv420p10le,vflip,crop=16:18:6:4"};
    int64_t info[9];
    for (size_t g = 0; g < FF_ARRAY_ELEMS(graphs); g++) {
        int64_t f = yuv_graph(graphs[g], W, H, 0, 0), theirs = yuv_graph(graphs[g], W, H, 0, 1);
        CHECK(f > 0 && theirs > 0 && pion_ffmpeg_test_end_format(f, 0) != AV_PIX_FMT_RGBA);
        uint8_t *late[N], *want[N];
        int64_t size = 0;
        for (int i = 0; i < N; i++) {
            uint8_t *rgba = yuv_picture(W, H, 1 + i * 9);
            EQ(pion_ffmpeg_filter_video(f, 0, rgba, W * H * 4, W, H, PION_FFMPEG_UNKNOWN), 1);
            size = pion_ffmpeg_filter_next_late(f, 0, &late[i], info);
            CHECK(size > 0 && info[1] == i * 40000 && info[3] * info[4] * 4 == size);
            want[i] = through(theirs, rgba, W, H, size);
            free(rgba);
        }
        CHECK(pion_ffmpeg_filter_close(f) == 0 && pion_ffmpeg_filter_close(theirs) == 0);
        for (int i = N - 1; i >= 0; i--) {
            uint8_t *got = malloc((size_t)size + 1);
            CHECK(got != NULL && pion_ffmpeg_late_bytes(late[i]) == NULL); // there is no RGBA yet
            got[0] = got[size] = 77;
            if (i == 1) { // refused, and freed all the same
                EQ(pion_ffmpeg_reader_picture(0, late[i], got, size - 1), PION_FFMPEG_E_BAD_ARG);
                EQ(got[0], 77);
            } else {
                EQ(pion_ffmpeg_reader_picture(0, late[i], got, size), 0);
                expect_near(graphs[g], got, want[i], (int)(size / 4), 3, 0.3);
            }
            EQ(got[size], 77);
            free(got);
            pion_ffmpeg_free(want[i]);
        }
    }
    printf("ok yuv late\n");
}

// Gives `f`, which has pictures and sound going in, what it asks for until each has had `most`, and takes what comes out of
// any output, `kept` of each. With `most` negative the inputs end after that many instead.
enum { YUV_OUTS = 4, YUV_KEPT = 6 };
typedef struct {
    uint8_t *frames[YUV_OUTS][YUV_KEPT];
    int64_t sizes[YUV_OUTS][YUV_KEPT], times[YUV_OUTS][YUV_KEPT];
    int n[YUV_OUTS], sent[2];
} yuv_came_t;

static void run_yuv(int64_t f, int most, yuv_came_t *c) {
    static int16_t pcm[PER * 2];
    int64_t info[PION_FFMPEG_FILTER_INFO_CELLS], n;
    uint8_t *out = NULL;
    while ((n = pion_ffmpeg_filter_next_of(f, -1, &out, info)) != 0 || info[0] != 0) {
        CHECK(n >= 0);
        if (n > 0) {
            int from = (int)info[PION_FFMPEG_FILTER_INFO_OUTPUT], at = c->n[from]++;
            CHECK(from < YUV_OUTS && at < YUV_KEPT);
            c->frames[from][at] = out;
            c->sizes[from][at] = n;
            c->times[from][at] = info[1];
        } else if (info[0] == -1) {
            int input = (int)info[1], i = c->sent[input]++;
            if (i >= abs(most)) {
                c->sent[input]--;
                if (most > 0) {
                    return;
                }
                EQ(pion_ffmpeg_filter_end(f, input), 0);
            } else if (input == 0) {
                uint8_t *rgba = yuv_picture(W, H, 1 + i);
                CHECK(pion_ffmpeg_filter_video(f, 0, rgba, W * H * 4, W, H, i * 40000) >= 0);
                free(rgba);
            } else {
                sound(pcm, i * PER, PER);
                CHECK(pion_ffmpeg_filter_audio(f, 1, (uint8_t *)pcm, sizeof(pcm), PER, RATE, 2, PION_FFMPEG_UNKNOWN) >= 0);
            }
        }
    }
}

static void expect_same_yuv(const char *what, yuv_came_t *a, yuv_came_t *b, int outs, int sound_at) {
    for (int o = 0; o < outs; o++) {
        CHECK(a->n[o] == b->n[o] && a->n[o] > 0);
        for (int i = 0; i < a->n[o]; i++) {
            CHECK(a->sizes[o][i] == b->sizes[o][i] && a->times[o][i] == b->times[o][i]);
            if (o == sound_at) {
                CHECK(memcmp(a->frames[o][i], b->frames[o][i], (size_t)a->sizes[o][i]) == 0);
            } else {
                expect_near(what, a->frames[o][i], b->frames[o][i], (int)(a->sizes[o][i] / 4), 4, 0.6);
            }
            pion_ffmpeg_free(a->frames[o][i]);
            pion_ffmpeg_free(b->frames[o][i]);
        }
    }
}

// Pictures that change their size on the way, a filter that is changed, and several outputs of which only some are in YUV.
static void test_yuv_changes(void) {
    static const char resized[] = "scale=w='if(lt(n,2),iw,iw/2)':h=ih:eval=frame,format=yuv420p";
    static const char moved[] = "split[a][b];[b]crop=16:16,negate[c];[a][c]overlay=x=2:y=2";
    static const char all[] = "[v]split=3[x][y][z];[x]hue=h=90[hue];[y]hflip[flip];[z]scale=32:24,format=yuv420p[small];"
                              "[s]volume=0.5[loud]";
    yuv_came_t came[2] = {{{{NULL}}, {{0}}, {{0}}, {0}, {0}}};
    for (int theirs = 0; theirs < 2; theirs++) {
        int64_t f = yuv_graph(resized, W, H, 0, theirs);
        CHECK(f > 0 && (pion_ffmpeg_test_end_format(f, 0) == AV_PIX_FMT_YUV420P) == !theirs);
        run_yuv(f, -4, &came[theirs]);
        CHECK(came[theirs].n[0] == 4 && came[theirs].sizes[0][3] == W * H * 4); // all as large as the first
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    expect_same_yuv(resized, &came[0], &came[1], 1, -1);

    memset(came, 0, sizeof(came));
    for (int theirs = 0; theirs < 2; theirs++) {
        int64_t f = yuv_graph(moved, W, H, 0, theirs);
        CHECK(f > 0 && (pion_ffmpeg_test_end_format(f, 0) == AV_PIX_FMT_RGBA) == theirs);
        run_yuv(f, 2, &came[theirs]);
        EQ(command(f, "overlay", "x", "40"), 0);
        run_yuv(f, -4, &came[theirs]);
        CHECK(came[theirs].n[0] == 4);
        const uint8_t *before = came[theirs].frames[0][1] + 10 * W * 4, *after = came[theirs].frames[0][3] + 10 * W * 4;
        CHECK(abs(before[5 * 4] - after[5 * 4]) > 20 && abs(before[50 * 4] - after[50 * 4]) > 20); // it has moved
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    expect_same_yuv(moved, &came[0], &came[1], 1, -1);

    memset(came, 0, sizeof(came));
    for (int theirs = 0; theirs < 2; theirs++) {
        pion_ffmpeg_test_end_in_rgba(theirs);
        int64_t f = outputs(all, NAMES("v\0s\0hue\0flip\0small\0loud"), PICTURES_AND_SOUND, 4);
        pion_ffmpeg_test_end_in_rgba(0);
        CHECK(f > 0 && pion_ffmpeg_test_end_format(f, 1) == AV_PIX_FMT_RGBA);
        CHECK((pion_ffmpeg_test_end_format(f, 0) == AV_PIX_FMT_RGBA) == theirs);
        CHECK((pion_ffmpeg_test_end_format(f, 2) == AV_PIX_FMT_YUV420P) == !theirs);
        run_yuv(f, -5, &came[theirs]);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    expect_same_yuv(all, &came[0], &came[1], 4, 3);
    printf("ok yuv changes\n");
}

// One colour in the part of a picture that is `w` pixels wide that lies from `x0`, `y0` to before `x1`, `y1`.
static void fill(uint8_t *rgba, int w, int x0, int y0, int x1, int y1, const int *color) {
    for (int y = y0; y < y1; y++) {
        for (int i = (y * w + x0) * 4; i < (y * w + x1) * 4; i++) {
            rgba[i] = (uint8_t)color[i % 4];
        }
    }
}

// `above` laid upon `below`, which is W x H, at the place and in the way that `how` says: the RGBA of our loops, which take
// `end`, in `out[0]`, and FFmpeg's in `out[1]`.
static void lay_over(const char *how, enum AVPixelFormat end, const uint8_t *below, const uint8_t *above, int w, int h,
                     uint8_t *out[2]) {
    const int64_t cfg[] = {2, 1, 0,   0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0, PION_FFMPEG_KIND_VIDEO,
                           w, h, FPS, 1, 0,                      0, 0};
    int64_t info[9];
    for (int theirs = 0; theirs < 2; theirs++) {
        pion_ffmpeg_test_end_in_rgba(theirs);
        int64_t f = graph(how, NAMES("a\0b"), cfg);
        pion_ffmpeg_test_end_in_rgba(0);
        CHECK(f > 0);
        EQ(pion_ffmpeg_test_end_format(f, 0), theirs ? AV_PIX_FMT_RGBA : end);
        CHECK(pion_ffmpeg_filter_video(f, 0, below, W * H * 4, W, H, 0) >= 0 && pion_ffmpeg_filter_end(f, 0) == 0);
        CHECK(pion_ffmpeg_filter_video(f, 1, above, (int64_t)w * h * 4, w, h, 0) >= 0 && pion_ffmpeg_filter_end(f, 1) == 0);
        EQ(pion_ffmpeg_filter_next(f, &out[theirs], info), W * H * 4);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    expect_near(how, out[0], out[1], W * H, 8, 0.6);
    pion_ffmpeg_free(out[1]);
}

// The colour at `x`, `y`, give or take what 8 bits of YUV lose. There and not there are exact, half may be a step off.
static void expect_color(const char *how, const uint8_t *rgba, int x, int y, int r, int g, int b, int a) {
    const uint8_t *p = rgba + (y * W + x) * 4;
    if (abs(p[0] - r) > 4 || abs(p[1] - g) > 4 || abs(p[2] - b) > 4 || abs(p[3] - a) > (a % 255 != 0)) {
        fprintf(stderr, "%s: at %d, %d there is %d %d %d %d, not %d %d %d %d\n", how, x, y, p[0], p[1], p[2], p[3], r, g, b, a);
        exit(1);
    }
}

static const int SEA[] = {40, 90, 200, 255}, FIRE[] = {220, 60, 30, 255}, HALF_FIRE[] = {220, 60, 30, 128},
                 NO_FIRE[] = {220, 60, 30, 0}, NO_SEA[] = {40, 90, 200, 0};

// A small picture that is opaque, half and not at all, upon a large one that is there and is not.
static void test_overlay_clear(void) {
    enum { SW = 40, SH = 36, X = 12, Y = 6 };
    static const char how[] = "[a][b]overlay=x=12:y=6";
    uint8_t *below = malloc(W * H * 4), *above = malloc(SW * SH * 4), *out[2];
    CHECK(below != NULL && above != NULL);
    fill(below, W, 0, 0, W / 2, H, SEA);
    fill(below, W, W / 2, 0, W, H, NO_SEA);
    fill(above, SW, 0, 0, SW, 12, FIRE);
    fill(above, SW, 0, 12, SW, 24, HALF_FIRE);
    fill(above, SW, 0, 24, SW, SH, NO_FIRE);
    lay_over(how, AV_PIX_FMT_YUVA420P, below, above, SW, SH, out);
    for (int side = 0; side < 2; side++) {
        const int x = side == 0 ? 20 : 44, there = side == 0 ? 255 : 0;
        expect_color(how, out[0], side == 0 ? 4 : 60, 24, 40, 90, 200, there);
        expect_color(how, out[0], x, Y + 6, 220, 60, 30, 255);
        if (side == 0) {
            expect_color(how, out[0], x, Y + 18, 130, 75, 115, 255);
        } else {
            expect_color(how, out[0], x, Y + 18, 220, 60, 30, 128);
        }
        expect_color(how, out[0], x, Y + 30, 40, 90, 200, there);
    }
    pion_ffmpeg_free(out[0]);
    free(below);
    free(above);
    printf("ok overlay clear\n");
}

// Over each edge, over a corner, and beside the picture, of which nothing is seen.
static void test_overlay_outside(void) {
    enum { SW = 36, SH = 24 };
    static const int places[][2] = {{-20, 12},          {W - 16, 12}, {14, -10}, {14, H - 12}, {-20, -10},
                                    {W - 16, H - 12}, {W, 0},       {0, -SH},  {-999, 7}};
    char how[64];
    uint8_t *below = malloc(W * H * 4), *above = malloc(SW * SH * 4), *out[2];
    CHECK(below != NULL && above != NULL);
    fill(below, W, 0, 0, W, H, SEA);
    fill(above, SW, 0, 0, SW, SH, FIRE);
    for (size_t i = 0; i < FF_ARRAY_ELEMS(places); i++) {
        const int left = places[i][0], top = places[i][1];
        int seen = 0;
        snprintf(how, sizeof(how), "[a][b]overlay=x=%d:y=%d", left, top);
        lay_over(how, AV_PIX_FMT_YUVA420P, below, above, SW, SH, out);
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                int in = FFMIN(FFMIN(x - left, left + SW - 1 - x), FFMIN(y - top, top + SH - 1 - y)); // how far inside
                if (in >= 3) {
                    expect_color(how, out[0], x, y, 220, 60, 30, 255);
                    seen++;
                } else if (in < -3) { // the colours reach a little over the edge, as half of them do in any film
                    expect_color(how, out[0], x, y, 40, 90, 200, 255);
                }
            }
        }
        CHECK((seen > 60) == (i < 6));
        pion_ffmpeg_free(out[0]);
    }
    free(below);
    free(above);
    printf("ok overlay outside\n");
}

// At an odd place, and of an odd size. Where two pixels share a colour `overlay` goes to the even place before it.
static void test_overlay_odd(void) {
    enum { SW = 19, SH = 13, X = 7, Y = 5 };
    static const int dark[] = {60, 60, 60, 255}, light[] = {180, 180, 180, 255};
    static const struct {
        const char *how;
        enum AVPixelFormat end;
        int x, y;
    } rows[] = {{"[a][b]overlay=x=7:y=5", AV_PIX_FMT_YUVA420P, 6, 4},
                {"[a][b]overlay=x=7:y=5:format=yuv422", AV_PIX_FMT_YUVA422P, 6, 5},
                {"[a][b]overlay=x=7:y=5:format=yuv444", AV_PIX_FMT_YUVA444P, 7, 5}};
    uint8_t *below = malloc(W * H * 4), *above = malloc(SW * SH * 4), *out[2];
    CHECK(below != NULL && above != NULL);
    for (int i = 0; i < 2 * (int)FF_ARRAY_ELEMS(rows); i++) {
        const char *how = rows[i / 2].how;
        const int left = rows[i / 2].x, top = rows[i / 2].y;
        fill(below, W, 0, 0, W, H, i % 2 ? SEA : dark);
        fill(above, SW, 0, 0, SW, SH, i % 2 ? FIRE : light);
        lay_over(how, rows[i / 2].end, below, above, SW, SH, out);
        for (int p = 0; i % 2 == 0 && p < W * H; p++) { // greys have an edge to the pixel in every format
            const int x = p % W, y = p / W, in = x >= left && x < left + SW && y >= top && y < top + SH;
            expect_color(how, out[0], x, y, in ? 180 : 60, in ? 180 : 60, in ? 180 : 60, 255);
        }
        expect_color(how, out[0], left + SW / 2, top + SH / 2, i % 2 ? 220 : 180, i % 2 ? 60 : 180, i % 2 ? 30 : 180, 255);
        pion_ffmpeg_free(out[0]);
    }
    free(below);
    free(above);
    printf("ok overlay odd\n");
}

// Upon pictures of 10 bits. With an opacity of 10 bits it is FFmpeg that makes the RGBA, as ever.
static void test_overlay_deep(void) {
    enum { SW = 24, SH = 20 };
    static const struct {
        const char *how;
        enum AVPixelFormat end;
    } rows[] = {{"[a]format=yuv420p10le[c];[c][b]overlay=x=16:y=12:format=yuv420p10", AV_PIX_FMT_YUV420P10LE},
                {"[a]format=yuv422p10le[c];[c][b]overlay=x=16:y=12:format=yuv422p10", AV_PIX_FMT_YUV422P10LE},
                {"[a][b]overlay=x=16:y=12:format=yuv420p10", AV_PIX_FMT_RGBA}};
    uint8_t *below = malloc(W * H * 4), *above = malloc(SW * SH * 4), *out[2];
    CHECK(below != NULL && above != NULL);
    fill(below, W, 0, 0, W, H, SEA);
    fill(above, SW, 0, 0, SW, SH / 2, FIRE);
    fill(above, SW, 0, SH / 2, SW, SH, HALF_FIRE);
    for (size_t i = 0; i < FF_ARRAY_ELEMS(rows); i++) {
        lay_over(rows[i].how, rows[i].end, below, above, SW, SH, out);
        expect_color(rows[i].how, out[0], 8, 24, 40, 90, 200, 255);
        expect_color(rows[i].how, out[0], 28, 17, 220, 60, 30, 255);
        expect_color(rows[i].how, out[0], 28, 27, 130, 75, 115, 255);
        pion_ffmpeg_free(out[0]);
    }
    free(below);
    free(above);
    printf("ok overlay deep\n");
}

// Such a graph is opened twice, and what its text lacks is told once all the same.
static void test_yuv_missing(void) {
    char fonts[512], font[1024], script[512], graph[4096], names[1024], said[512];
    const int drawtext = avfilter_get_by_name("drawtext") != NULL, subtitles = avfilter_get_by_name("subtitles") != NULL;
    at(fonts, "fontsXXXXXX");
    CHECK(make_dir(fonts) == 0);
    snprintf(font, sizeof(font), "%s/read.ttf", fonts);
    write_font(font, 12, 0);
    FILE *to = fopen(at(script, "yuv.srt"), "wb");
    CHECK(to != NULL && fputs("1\n00:00:00,000 --> 00:00:01,000\nA" NOWHERE "A" NOWHERE "\n", to) >= 0 && fclose(to) == 0);
    snprintf(names, sizeof(names), "%s", quoted(font));
    for (int k = !drawtext; k < 1 + subtitles; k++) {
        if (k == 0) {
            snprintf(graph, sizeof(graph), "format=yuv420p,drawtext=fontfile=%s:fontsize=100:fontcolor=white:text=AB" NOWHERE "BA",
                     names);
        } else {
            snprintf(names, sizeof(names), "%s", quoted(script));
            snprintf(graph, sizeof(graph), "format=yuv420p,subtitles=%s:fontsdir=%s:force_style='FontName=Pion Test,FontSize=60'",
                     names, quoted(fonts));
        }
        int64_t f = missing_graph(graph, script, fonts, font);
        CHECK(f > 0);
        EQ(pion_ffmpeg_test_end_format(f, 0), AV_PIX_FMT_YUV420P);
        EQ(pion_ffmpeg_filter_close(f), 0);
        CHECK(missing_of(graph, script, fonts, font, said, sizeof(said)) > 1000);
        expect_said(graph, said, k == 0 ? "read.ttf|cB" NOWHERE ";" : "Pion Test|c" NOWHERE ";");
    }
    CHECK(unlink(script) == 0 && unlink(font) == 0 && rmdir(fonts) == 0);
    printf("ok yuv missing%s%s\n", drawtext ? "" : ", skipped: no drawtext", subtitles ? "" : ", skipped: no subtitles");
}
#else
static void test_yuv_ends(void) { printf("skipped: graphs that end in YUV, needs PION_FFMPEG_TESTING\n"); }
static void test_yuv_same(void) {}
static void test_yuv_twice(void) {}
static void test_yuv_late(void) {}
static void test_yuv_changes(void) {}
static void test_yuv_missing(void) {}
static void test_overlay_clear(void) {}
static void test_overlay_outside(void) {}
static void test_overlay_odd(void) {}
static void test_overlay_deep(void) {}
#endif
