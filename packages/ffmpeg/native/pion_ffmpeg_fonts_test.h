// A part of pion_ffmpeg_test.c, included once: which fonts text was drawn with, and that text without any font is an error, for
// a filter and for a film made from a film. The font is made here (`write_font`: "Pion Test", which has only the letter A).
// Whether the fonts that a system really has are found, and drawn as they should be, shows `e2e/text`.

#ifndef PION_FFMPEG_FONTS_TEST_H
#define PION_FFMPEG_FONTS_TEST_H

// What `ask` tells of `h`, one text after the other with a '|' behind each, of a full path the name of the file only.
static const char *told(int64_t (*ask)(int64_t, uint8_t **), int64_t h) {
    static char said[2048];
    uint8_t *out = NULL;
    int64_t n = ask(h, &out);
    CHECK(n >= 0 && out != NULL);
    said[0] = 0;
    for (int64_t i = 0; i < n; i += (int64_t)strlen((char *)out + i) + 1) {
        const char *what = (char *)out + i, *name = strrchr(what, '/');
        av_strlcat(said, name != NULL ? name + 1 : what, sizeof(said));
        av_strlcat(said, "|", sizeof(said));
    }
    pion_ffmpeg_free(out);
    return said;
}

static void expect_told(int64_t (*ask)(int64_t, uint8_t **), int64_t h, const char *want, int line) {
    const char *got = told(ask, h);
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "line %d: \"%s\", not \"%s\"\n", line, got, want);
        exit(1);
    }
}
#define TOLD(ask, h, want) expect_told(ask, h, want, __LINE__)

// Whether an error says what to do about it.
static void expect_help(int32_t st) {
    char why[1024];
    EQ(st, PION_FFMPEG_E_NO_FONT);
    pion_ffmpeg_strerror(st, why, sizeof(why));
    CHECK(says(why, "No Such Font") && says(why, "fontsdir"));
#if defined(__linux__) && !defined(__ANDROID__)
    CHECK(says(why, "apt install fonts-"));
#endif
}

// As long as it is `on`, fontconfig knows no font at all. Where there is no fontconfig another one may stand in.
static void hide_fonts(int on) {
#if defined(_WIN32)
    (void)on;
#else
    static char *was;
    static int had;
    char conf[512];
    if (on) {
        const char *now = getenv("FONTCONFIG_FILE");
        had = now != NULL;
        was = had ? strdup(now) : NULL;
        FILE *f = fopen(at(conf, "none.conf"), "wb");
        CHECK(f != NULL && fprintf(f, "<fontconfig><dir>%s/none</dir><cachedir>%s/none</cachedir></fontconfig>\n", conf, conf) > 0 && fclose(f) == 0);
        CHECK(setenv("FONTCONFIG_FILE", conf, 1) == 0);
    } else {
        CHECK(had ? setenv("FONTCONFIG_FILE", was, 1) == 0 : unsetenv("FONTCONFIG_FILE") == 0);
        CHECK(unlink(at(conf, "none.conf")) == 0);
        free(was);
    }
#endif
}

// Another font may stand in for one that is not there, but not where fontconfig is, which `hide_fonts` told that there is none.
static void check_stand_in(const char *fonts) {
#if defined(__linux__)
    CHECK(access("/etc/fonts/fonts.conf", R_OK) != 0);
#endif
    static const char ASKED[] = "No Such Font|";
    CHECK(strncmp(fonts, ASKED, sizeof(ASKED) - 1) == 0 && fonts[sizeof(ASKED) - 1] != '|');
    printf("in place of what is asked for: %s\n", fonts);
}

static void test_fonts_filter(const char *script, const char *fonts) {
    static uint8_t rgba[TW * TH * 4];
    char quoted_script[1024], names[4096];
    int64_t cfg[] = {1, 1, 2, 0, PION_FFMPEG_KIND_VIDEO, TW, TH, FPS, 1, 0, 0, 0}, info[9];
    uint8_t *out = NULL;
    snprintf(quoted_script, sizeof(quoted_script), "%s", quoted(script));
    int len = snprintf(names, sizeof(names), "subtitles=%s:fontsdir=%s:force_style='FontName=Pion Test'%cin%c%s%c%s", quoted_script, quoted(fonts),
                       0, 0, script, 0, fonts) + 1;
    int64_t f = pion_ffmpeg_filter_open(names, len, cfg);
    CHECK(f > 0);
    TOLD(pion_ffmpeg_filter_fonts, f, "");
    for (int i = 0; i < 2; i++) { // the line is on from the second picture
        CHECK(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), TW, TH, i * 1000000) == 1);
        EQ(pion_ffmpeg_filter_next(f, &out, info), sizeof(rgba));
        pion_ffmpeg_free(out);
        TOLD(pion_ffmpeg_filter_fonts, f, i == 0 ? "" : "Pion Test|PionTest||");
    }
    EQ(pion_ffmpeg_filter_fonts(f, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_missing(f, &out), PION_FFMPEG_E_BAD_ARG); // nobody said that it would be asked
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_filter_fonts(f, &out), PION_FFMPEG_E_BAD_HANDLE);

    // No font at all: with one output, with two of them, and for who said that he asks.
    for (int way = 0; way < 3; way++) {
        len = snprintf(names, sizeof(names), "[in]subtitles=%s:force_style='FontName=No Such Font'%s%cin%c%s", quoted_script,
                       way == 1 ? ",split[a][b]" : "", 0, 0, script) + 1;
        cfg[PION_FFMPEG_FCFG_FILES] = 1;
        cfg[PION_FFMPEG_FCFG_WIDE] = way == 2 ? PION_FFMPEG_CHECK_TEXT : 0;
        if (way == 1) {
            len += snprintf(names + len, sizeof(names) - (size_t)len, "a%cb", 0) + 1;
        }
        f = way == 1 ? pion_ffmpeg_filter_open_outputs(names, len, cfg, 2) : pion_ffmpeg_filter_open(names, len, cfg);
        CHECK(f > 0);
        av_log_set_callback(av_log_default_callback); // the program has one of its own by now, but only libass's log says it
        CHECK(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), TW, TH, 0) == 1);
        for (int k = 0; k <= (way == 1); k++) {
            EQ(pion_ffmpeg_filter_next_of(f, k, &out, info), sizeof(rgba)); // nothing to draw yet
            pion_ffmpeg_free(out);
        }
        CHECK(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), TW, TH, 1000000) == 1);
        int64_t st = pion_ffmpeg_filter_next_of(f, 0, &out, info);
        if (st == sizeof(rgba) && way != 2) {
            pion_ffmpeg_free(out);
            check_stand_in(told(pion_ffmpeg_filter_fonts, f));
        } else if (way != 2) {
            CHECK(out == NULL);
            expect_help((int32_t)st);
            for (int k = -1; k <= way; k++) { // and so it stays, for every output
                expect_help((int32_t)pion_ffmpeg_filter_next_of(f, k, &out, info));
            }
            TOLD(pion_ffmpeg_filter_fonts, f, "");
        } else {
            EQ(st, sizeof(rgba));
            pion_ffmpeg_free(out);
            if (strcmp(told(pion_ffmpeg_filter_missing, f), "No Such Font|a|") != 0) { // the font that stands in lacks a character too
                TOLD(pion_ffmpeg_filter_missing, f, "No Such Font|c" NOWHERE "|");
                check_stand_in(told(pion_ffmpeg_filter_fonts, f));
            }
        }
        EQ(pion_ffmpeg_filter_close(f), 0);
    }

    // The end comes along with the picture that lacks its text: nobody may hear of the end alone. One output, the same asked for
    // as one of many, one by its name, two.
    cfg[PION_FFMPEG_FCFG_WIDE] = 0;
    for (int way = 0; way < 4; way++) {
        static const char ENDS[] = "a\0b";
        int n_out = way < 2 ? 0 : way - 1;
        len = snprintf(names, sizeof(names), "[in]subtitles=%s:force_style='FontName=No Such Font'%s%cin%c%s", quoted_script,
                       way == 2 ? "[a]" : way == 3 ? ",split[a][b]" : "", 0, 0, script) + 1;
        memcpy(names + len, ENDS, sizeof(ENDS));
        f = pion_ffmpeg_filter_open_outputs(names, len + 2 * n_out, cfg, n_out);
        CHECK(f > 0);
        CHECK(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), TW, TH, 1000000) == 1);
        EQ(pion_ffmpeg_filter_end(f, 0), 0);
        int64_t st = pion_ffmpeg_filter_next_of(f, way == 1 ? -1 : 0, &out, info);
        if (st == sizeof(rgba)) {
            pion_ffmpeg_free(out); // another font stands in
        } else {
            expect_help((int32_t)st);
            for (int k = -1; k < FFMAX(n_out, 1); k++) {
                expect_help((int32_t)pion_ffmpeg_filter_next_of(f, k, &out, info));
            }
        }
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
}

// Makes `to` out of `from` with `graph`, which reads `n` files, and asks all the while what was drawn, which another thread does.
// The program has set a log callback of its own.
static int32_t draw_film(const char *from, const char *to, const char *graph, const char *const *files, int n, const char *fonts, const char *lost, int line) {
    char names[4096];
    int64_t h = pion_ffmpeg_transcode_open(1), info[4];
    uint8_t *out = NULL;
    int32_t st;
    int len = snprintf(names, sizeof(names), "%s", graph) + 1;
    for (int i = 0; i < n; i++) {
        len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", files[i]) + 1;
    }
    CHECK(h > 0);
    av_log_set_callback(av_log_default_callback);
    TOLD(pion_ffmpeg_transcode_fonts, h, "");
    EQ(tc_output(h, &(tc_out_t){.path = to, .video = "ffv1", .maps = {"[v]"}}), 0);
    EQ(tc_input(h, from, 0, 0), 0);
    EQ(pion_ffmpeg_transcode_start(h, names, len, n), 0);
    while ((st = pion_ffmpeg_transcode_step(h, 0, info)) == 1) {
        told(pion_ffmpeg_transcode_fonts, h);
        told(pion_ffmpeg_transcode_missing, h);
    }
    if (lost != NULL && lost[0] == '?') {
        CHECK(strstr(told(pion_ffmpeg_transcode_missing, h), "|u|") != NULL);
    } else if (fonts != NULL) {
        expect_told(pion_ffmpeg_transcode_fonts, h, fonts, line);
        expect_told(pion_ffmpeg_transcode_missing, h, lost, line);
    } else if (st == 0) {
        check_stand_in(told(pion_ffmpeg_transcode_fonts, h));
    }
    EQ(pion_ffmpeg_transcode_fonts(h, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_transcode_missing(h, NULL), PION_FFMPEG_E_BAD_ARG);
    if (st != 0) {
        expect_help(st);
    }
    EQ(pion_ffmpeg_transcode_close(h), 0);
    EQ(pion_ffmpeg_transcode_fonts(h, &out), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_transcode_missing(h, &out), PION_FFMPEG_E_BAD_HANDLE);
    CHECK(out == NULL);
    return st;
}

#if defined(PION_FFMPEG_TESTING)
// Another part of the program sets a log callback in the middle of a picture. What libass says after that nobody hears, so what a
// font lacks is unknown, never left out: for a filter, and for a film.
static void test_fonts_taken(const char *in, const char *out, const char *script, const char *fonts) {
    static uint8_t rgba[TW * TH * 4];
    char graph[2048], names[4096];
    int64_t cfg[] = {1, 1, 2, PION_FFMPEG_CHECK_TEXT, PION_FFMPEG_KIND_VIDEO, TW, TH, FPS, 1, 0, 0, 0}, info[9];
    uint8_t *drawn = NULL;
    int len = snprintf(graph, sizeof(graph), "subtitles=%s:fontsdir=", quoted(script));
    snprintf(graph + len, sizeof(graph) - (size_t)len, "%s:force_style='FontName=Pion Test'", quoted(fonts));
    len = snprintf(names, sizeof(names), "%s%cin%c%s%c%s", graph, 0, 0, script, 0, fonts) + 1;
    int64_t f = pion_ffmpeg_filter_open(names, len, cfg);
    CHECK(f > 0);
    pion_ffmpeg_test_take_log(1);
    CHECK(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), TW, TH, 1000000) == 1);
    EQ(pion_ffmpeg_filter_next(f, &drawn, info), sizeof(rgba));
    pion_ffmpeg_free(drawn);
    CHECK(strstr(told(pion_ffmpeg_filter_missing, f), "|u|") != NULL);
    EQ(pion_ffmpeg_filter_close(f), 0);
    snprintf(names, sizeof(names), "[0:v]%s[v]", graph);
    EQ(draw_film(in, out, names, (const char *const[]){script, fonts}, 2, NULL, "?", __LINE__), 0);
    pion_ffmpeg_test_take_log(0);
    CHECK(unlink(out) == 0);
}
#endif

static void test_fonts_film(const char *script, const char *fonts, const char *font, int drawtext) {
    static tc_seen_t was, now;
    char in[512], out[512], quoted_script[1024], graph[4096];
    tc_make(at(in, "plain.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .pixels = AV_PIX_FMT_YUV420P, .n = TC_N});
    tc_see(in, &was);
    EQ(was.n, TC_N);
    at(out, "drawn.mkv");
    snprintf(quoted_script, sizeof(quoted_script), "%s", quoted(script));
    for (int with = 0; with <= drawtext; with++) {
        if (with == 0) {
            snprintf(graph, sizeof(graph), "[0:v]subtitles=%s:fontsdir=%s:force_style='FontName=Pion Test,FontSize=60'[v]", quoted_script, quoted(fonts));
            EQ(draw_film(in, out, graph, (const char *const[]){script, fonts}, 2, "Pion Test|PionTest||", "Pion Test|c" NOWHERE "|", __LINE__), 0);
        } else { // its own font file is all it has, and that it looks at before the first picture
            snprintf(graph, sizeof(graph), "[0:v]drawtext=fontfile=%s:text=A" NOWHERE ":fontsize=30:enable='gte(t,1)'[v]", quoted(font));
            EQ(draw_film(in, out, graph, (const char *const[]){font}, 1, "", "own.ttf|c" NOWHERE "|", __LINE__), 0);
        }
        tc_see(out, &now);
        EQ(now.n, TC_N);
        for (int i = 0; i < TC_N; i++) { // the text is there from one second on, and nothing else has changed
            EQ(now.us[i], was.us[i]);
            CHECK((now.crc[i] == was.crc[i]) == (was.us[i] < 1000000));
        }
        CHECK(unlink(out) == 0);
    }
#if defined(PION_FFMPEG_TESTING)
    test_fonts_taken(in, out, script, fonts);
#endif
    int files = tc_files();
    snprintf(graph, sizeof(graph), "[0:v]subtitles=%s:force_style='FontName=No Such Font'[v]", quoted_script);
    if (draw_film(in, out, graph, (const char *const[]){script}, 1, NULL, NULL, __LINE__) == 0) {
        CHECK(unlink(out) == 0);
    }
    EQ(tc_files(), files); // half a film without its subtitles is not left
    CHECK(unlink(in) == 0);
    tc_settle();
}

static void test_fonts(void) {
    if (avfilter_get_by_name("subtitles") == NULL) {
        printf("skipped fonts: no subtitles\n");
        return;
    }
    char script[512], fonts[512], font[1024];
    at(fonts, "facesXXXXXX");
    CHECK(make_dir(fonts) == 0);
    snprintf(font, sizeof(font), "%s/own.ttf", fonts);
    write_font(font, 12, 0);
    FILE *f = fopen(at(script, "line.srt"), "wb");
    CHECK(f != NULL && fputs("1\n00:00:01,000 --> 00:00:09,000\nA" NOWHERE "\n", f) >= 0 && fclose(f) == 0);
    hide_fonts(1);
    test_fonts_filter(script, fonts);
    test_fonts_film(script, fonts, font, avfilter_get_by_name("drawtext") != NULL);
    hide_fonts(0);
    CHECK(unlink(script) == 0 && unlink(font) == 0 && rmdir(fonts) == 0);
    printf("ok fonts\n");
}

#endif
