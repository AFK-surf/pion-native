// A part of pion_ffmpeg_test.c, included once: which fonts text was drawn with, and that text without any font is an error, for
// a filter and for a film made from a film. The font is made here (`write_font`: "Pion Test", which has hardly more than an A).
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

// Starts to make `to` out of `from` with `graph`, which reads `n` files. The program has set a log callback of its own.
static int64_t begin_film(const char *from, tc_out_t to, const char *graph, const char *const *files, int n, int letters) {
    char names[4096];
    int64_t h = pion_ffmpeg_transcode_open(1);
    int len = snprintf(names, sizeof(names), "%s", graph) + 1;
    for (int i = 0; i < n; i++) {
        len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", files[i]) + 1;
    }
    CHECK(h > 0);
    av_log_set_callback(av_log_default_callback);
    TOLD(pion_ffmpeg_transcode_fonts, h, "");
    EQ(tc_output(h, &to), 0);
    EQ(tc_input(h, from, 0, 0), 0);
    if (letters) {
        EQ(pion_ffmpeg_transcode_want_letters(h), 0);
    }
    EQ(pion_ffmpeg_transcode_start(h, names, len, n), 0);
    EQ(pion_ffmpeg_transcode_want_letters(h), PION_FFMPEG_E_STATE);
    return h;
}

// Makes the rest of it, and asks all the while what was drawn, which another thread does. ThreadSanitizer notices a missing lock
// there only when the questions come in the middle of that, so in its build no step waits: a step takes the same lock at its end.
static int32_t end_film(int64_t h) {
    int64_t info[4];
    int32_t st;
    while ((st = pion_ffmpeg_transcode_step(h, WITH_TSAN ? 0 : 1, info)) == 1) {
        told(pion_ffmpeg_transcode_fonts, h);
        told(pion_ffmpeg_transcode_missing, h);
    }
    return st;
}

static int32_t draw_film(const char *from, const char *to, const char *graph, const char *const *files, int n, const char *fonts, const char *lost, int line) {
    int64_t h = begin_film(from, (tc_out_t){.path = to, .video = "ffv1", .maps = {"[v]"}}, graph, files, n, 0);
    uint8_t *out = NULL;
    int32_t st = end_film(h);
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
    EQ(pion_ffmpeg_transcode_want_letters(h), PION_FFMPEG_E_BAD_HANDLE);
    CHECK(out == NULL);
    return st;
}

#define LETTER(last) "\xF1\x8A\xAF" last // U+4ABC0 and on, which are given to nobody: in no font, and what is not known as a sign is a letter

// The filter that writes `text` into a film from one second on, with `more` options.
static const char *writes(const char *text, const char *more, const char *script, const char *fonts) {
    static char graph[4096];
    FILE *f = fopen(script, "wb");
    CHECK(f != NULL && fprintf(f, "1\n00:00:01,000 --> 00:00:09,000\n%s\n", text) > 0 && fclose(f) == 0);
    int len = snprintf(graph, sizeof(graph), "subtitles=%s:fontsdir=", quoted(script));
    snprintf(graph + len, sizeof(graph) - (size_t)len, "%s:force_style='FontName=Pion Test'%s", quoted(fonts), more);
    return graph;
}

// A film with that text for who wants the letters, or the first of two passes: NULL, or why there is none.
static const char *want_letters(const char *in, tc_out_t to, const char *text, const char *more, const char *script, const char *fonts) {
    static char why[1024];
    char graph[4096];
    snprintf(graph, sizeof(graph), "[0:v]%s[v]", writes(text, more, script, fonts));
    int files = tc_files();
    to.maps[0] = "[v]";
    int64_t h = begin_film(in, to, graph, (const char *const[]){script, fonts}, 2, 1);
    int32_t st = end_film(h);
    pion_ffmpeg_strerror(st, why, sizeof(why));
    EQ(pion_ffmpeg_transcode_close(h), 0);
    CHECK(unlink(script) == 0);
    if (st != 0) {
        EQ(st, PION_FFMPEG_E_NO_FONT);
        EQ(tc_files(), files - 1); // nothing is left but what was there
        return why;
    }
    CHECK(to.path == NULL || unlink(to.path) == 0);
    return NULL;
}

// The font has an A with its accent only in one, and that is empty. So where libass joins the two nothing is to be seen, and
// nothing lacks; where the A is to be seen, no font has the accent, unless another one of the system does and draws it there.
static void test_fonts_accent(const char *in, tc_out_t film, const char *script, const char *fonts) {
    static const char TEXT[] = "A\xCC\x81";
    static uint8_t rgba[TW * TH * 4];
    const AVClass *options = avfilter_get_by_name("subtitles")->priv_class;
    int has_shaping = av_opt_find(&options, "shaping", NULL, 0, AV_OPT_SEARCH_FAKE_OBJ) != NULL;
    for (int simply = 0; simply <= has_shaping; simply++) {
        const char *more = simply ? ":shaping=simple" : "";
        const char *why = want_letters(in, film, TEXT, more, script, fonts);
        CHECK(why == NULL || says(why, "no font has \xCC\x81, which"));
        int64_t cfg[] = {1, 1, 2, PION_FFMPEG_CHECK_TEXT, PION_FFMPEG_KIND_VIDEO, TW, TH, FPS, 1, 0, 0, 0}, info[9];
        char names[4096];
        uint8_t *drawn = NULL;
        int light = 0, len = snprintf(names, sizeof(names), "%s%cin%c%s%c%s", writes(TEXT, more, script, fonts), 0, 0, script, 0, fonts) + 1;
        int64_t f = pion_ffmpeg_filter_open(names, len, cfg);
        CHECK(f > 0 && pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), TW, TH, 1000000) == 1);
        EQ(pion_ffmpeg_filter_next(f, &drawn, info), sizeof(rgba));
        for (int i = 0; i < TW * TH; i++) {
            light += drawn[i * 4] > 128;
        }
        pion_ffmpeg_free(drawn);
        int is_there = told(pion_ffmpeg_filter_missing, f)[0] == 0;
        EQ(pion_ffmpeg_filter_close(f), 0);
        CHECK(unlink(script) == 0);
        EQ(light > 0, is_there || simply || !has_shaping);
        EQ(why != NULL, light > 0 && !is_there);
    }
}

static void test_fonts_letters(const char *in, const char *fonts, const char *font, int drawtext) {
    static const struct {
        const char *text, *lost, *install; // `lost` as the message names them, or NULL where there is a film
    } CASES[] = {
        {"A" NOWHERE "!\xE2\x86\x92", NULL, NULL}, // nobody's, a mark, an arrow
        {"A" LETTER("\x81") NOWHERE "A" LETTER("\x80") LETTER("\x81"), LETTER("\x81") LETTER("\x80"), " fonts-noto-core`"},
        {LETTER("\x80") "<font face=\"pion test\">" LETTER("\x80") "</font>", LETTER("\x80"), " fonts-noto-core`"}, // asked for by two names
        {LETTER("\x80") LETTER("\x81") LETTER("\x82") LETTER("\x83") LETTER("\x84") LETTER("\x85") LETTER("\x86") LETTER("\x87") LETTER("\x88")
             LETTER("\x89"),
         LETTER("\x80") LETTER("\x81") LETTER("\x82") LETTER("\x83") LETTER("\x84") LETTER("\x85") LETTER("\x86") LETTER("\x87") LETTER("\x88")
             LETTER("\x89"),
         " fonts-noto-core`"},
        {LETTER("\x80") LETTER("\x81") LETTER("\x82") LETTER("\x83") LETTER("\x84") LETTER("\x85") LETTER("\x86") LETTER("\x87") LETTER("\x88")
             LETTER("\x89") LETTER("\x8A"),
         LETTER("\x80") LETTER("\x81") LETTER("\x82") LETTER("\x83") LETTER("\x84") LETTER("\x85") LETTER("\x86") LETTER("\x87") LETTER("\x88")
             LETTER("\x89") " and others",
         " fonts-noto-core`"},
#if defined(__linux__) && !defined(__ANDROID__) // elsewhere the system has them
        {"A\xE4\xBD\xA0\xE5\xA5\xBD", "\xE4\xBD\xA0\xE5\xA5\xBD", " fonts-noto-cjk`"},
        {"\xE0\xB8\x81\xE4\xBD\xA0", "\xE0\xB8\x81\xE4\xBD\xA0", " fonts-noto-cjk fonts-noto-core`"}, // Thai and Chinese
#endif
    };
    char script[512], out[512], stats[512], graph[2048], want[256];
    at(script, "letters.srt");
    at(out, "letters.mkv");
    tc_out_t film = {.path = out, .video = "ffv1"};
    for (int i = 0; i < (int)(sizeof(CASES) / sizeof(CASES[0])); i++) {
        if (HERE == TSAN && !ALONE && i >= 2) {
            break;
        }
        if (i > 0 && i != 2 && i != 4 && i != 5 && !takes(PLAIN, i, 3)) {
            continue;
        }
        const char *why = want_letters(in, film, CASES[i].text, "", script, fonts);
        if (CASES[i].lost == NULL || why == NULL) {
            CHECK(why == CASES[i].lost);
            continue;
        }
        snprintf(want, sizeof(want), "no font has %s, which the subtitles write: ", CASES[i].lost);
        if (!says(why, want) || !says(why, "fontsdir")) {
            fprintf(stderr, "case %d: \"%s\"\n", i, why);
            exit(1);
        }
#if defined(__linux__) && !defined(__ANDROID__)
        CHECK(says(why, CASES[i].install));
#endif
    }
    if (HERE == TSAN && !ALONE) {
        return;
    }
    snprintf(graph, sizeof(graph), "[0:v]%s[v]", writes("A" LETTER("\x80"), "", script, fonts)); // for who did not ask for the letters
    EQ(draw_film(in, out, graph, (const char *const[]){script, fonts}, 2, "Pion Test|PionTest||", "Pion Test|c" LETTER("\x80") "|", __LINE__), 0);
    CHECK(unlink(out) == 0 && unlink(script) == 0);
    // The first of two passes says it too, before hours of work are lost.
    tc_out_t pass = {.format = "matroska", .video = "mpeg4", .bits = 200000, .stats = at(stats, "letters.log"), .pass = 1};
    const char *why = want_letters(in, pass, "A" LETTER("\x80"), "", script, fonts);
    CHECK(why != NULL && says(why, "no font has " LETTER("\x80") ", which"));
    test_fonts_accent(in, film, script, fonts);
#if defined(PION_FFMPEG_TESTING)
    for (int when = 1; when <= 2; when++) { // a log callback was set in the middle, so it is not known whether a font has it
        pion_ffmpeg_test_take_log(when);
        CHECK(want_letters(in, film, "A" LETTER("\x80"), "", script, fonts) == NULL);
        pion_ffmpeg_test_take_log(0);
    }
#endif
    if (drawtext) { // the caller has named that font
        snprintf(graph, sizeof(graph), "[0:v]drawtext=fontfile=%s:text=A" LETTER("\x80") ":fontsize=30[v]", quoted(font));
        film.maps[0] = "[v]";
        int64_t h = begin_film(in, film, graph, (const char *const[]){font}, 1, 1);
        EQ(end_film(h), 0);
        TOLD(pion_ffmpeg_transcode_missing, h, "own.ttf|c" LETTER("\x80") "|");
        EQ(pion_ffmpeg_transcode_close(h), 0);
        CHECK(unlink(out) == 0);
    }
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
    test_fonts_letters(in, fonts, font, drawtext);
#if defined(PION_FFMPEG_TESTING)
    test_fonts_taken(in, out, script, fonts);
#endif
    if (HERE != TSAN || ALONE) {
        int files = tc_files();
        snprintf(graph, sizeof(graph), "[0:v]subtitles=%s:force_style='FontName=No Such Font'[v]", quoted_script);
        if (draw_film(in, out, graph, (const char *const[]){script}, 1, NULL, NULL, __LINE__) == 0) {
            CHECK(unlink(out) == 0);
        }
        EQ(tc_files(), files); // half a film without its subtitles is not left
    }
    CHECK(unlink(in) == 0);
    tc_settle();
}

#if defined(PION_FFMPEG_TESTING)
int pion_ffmpeg_test_is_sign(int32_t c);

// Signs, whose lack is no error, against letters, whose lack is one: the first and the last of what lies on each side.
static void test_signs(void) {
    static const int32_t SIGNS[] = {' ', '!', '/', ':', '@', '[', '`', '{', 0xA0, 0xBF, 0xD7, 0xF7, 0x200D, 0x2010, 0x2026, 0x20AC, 0x2192, 0x25A1,
                                    0x2764, 0x2BFF, 0x3000, 0x3002, 0x300C, 0x301C, 0x309B, 0x309C, 0x3297, 0x33FF, 0x4DC0, 0xD800, 0xDFFF, 0xE000,
                                    0xF8FF, 0xFE10, 0xFF01, 0xFF0C, 0xFF1F, 0xFF5E, 0xFFE5, 0xFFFD, 0x1D11E, 0x1F1E6, 0x1F3FB, 0x1F600, 0x1FAE8,
                                    0x1FBFF, 0xE0020, 0xE01EF, 0xF0000, 0x10ABCD, 0x10FFFF};
    static const int32_t LETTERS[] = {'0', '9', 'A', 'z', 0xC0, 0xE9, 0x1EBF, 0x2FF, 0x301, 0x3B1, 0x430, 0x5D0, 0x627, 0x905, 0xE01, 0xE31, 0x10D0,
                                      0x1100, 0x1161, 0x1780, 0x1FFF, 0x2C00, 0x2E80, 0x3005, 0x3007, 0x3021, 0x3042, 0x3099, 0x30A2, 0x30FC, 0x3131,
                                      0x3400, 0x4DBF, 0x4E00, 0x4F60, 0x9FFF, 0xAC00, 0xD7A3, 0xF900, 0xFB01, 0xFF10, 0xFF21, 0xFF71, 0x1CFFF,
                                      0x1D400, 0x1EFFF, 0x20000, 0x2A6DF, 0x30EDD, 0x4ABCD, 0xDFFFF};
    for (size_t i = 0; i < sizeof(SIGNS) / sizeof(SIGNS[0]); i++) {
        EQ(pion_ffmpeg_test_is_sign(SIGNS[i]) ? SIGNS[i] : 0, SIGNS[i]);
    }
    for (size_t i = 0; i < sizeof(LETTERS) / sizeof(LETTERS[0]); i++) {
        EQ(pion_ffmpeg_test_is_sign(LETTERS[i]) ? 0 : LETTERS[i], LETTERS[i]);
    }
    printf("ok signs\n");
}
#endif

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
    if (HERE != TSAN || ALONE) {
        test_fonts_filter(script, fonts);
    }
    test_fonts_film(script, fonts, font, avfilter_get_by_name("drawtext") != NULL);
    hide_fonts(0);
    CHECK(unlink(script) == 0 && unlink(font) == 0 && rmdir(fonts) == 0);
    printf("ok fonts\n");
}

#endif
