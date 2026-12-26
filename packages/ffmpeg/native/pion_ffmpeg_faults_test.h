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
