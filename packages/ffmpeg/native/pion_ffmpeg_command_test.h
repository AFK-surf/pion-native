// Tests of `pion_ffmpeg_command.h`. A part of `pion_ffmpeg_test.c`, included once, behind those of missing characters, whose
// font it writes.

#define COMMAND_FRAMES 2

// `drawtext` before FFmpeg 9.1 does not free the text and names it had before a change; that is not for us to report.
#if defined(__linux__) && defined(__SANITIZE_ADDRESS__) && LIBAVFILTER_VERSION_MAJOR < 12
#include <sanitizer/lsan_interface.h>
#define LOSES_TEXT(on) ((on) ? __lsan_disable() : __lsan_enable())
#else
#define LOSES_TEXT(on) ((void)(on))
#endif

static int32_t command(int64_t f, const char *target, const char *option, const char *value) {
    return pion_ffmpeg_filter_command(f, target, (int64_t)strlen(target), option, (int64_t)strlen(option), value,
                                      (int64_t)strlen(value));
}

static const int64_t ONE_SOUND[] = {1, THREADS, 0, 0, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 2, 0};

static int64_t command_graph(const char *text, int sound) { return graph(text, NAMES("in"), sound ? ONE_SOUND : ONE_VIDEO); }

// Sends frame `i`, and adds what comes out to `c`.
static void command_frame(int64_t f, int sound, int i, came_t *c) {
    static uint8_t rgba[W * H * 4];
    static int16_t pcm[RATE / FPS * 2];
    int64_t info[9], n;
    uint8_t *out = NULL;
    if (sound) {
        for (int k = 0; k < RATE / FPS; k++) {
            pcm[k * 2] = (int16_t)(9000 * sin((i * (RATE / FPS) + k) * 0.05));
            pcm[k * 2 + 1] = (int16_t)(7000 * sin((i * (RATE / FPS) + k) * 0.31));
        }
        EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, sizeof(pcm), RATE / FPS, RATE, 2, i * 40000), 1);
    } else {
        for (int k = 0; k < W * H; k++) {
            uint8_t *p = rgba + k * 4;
            p[0] = (uint8_t)(k % W * 255 / W), p[1] = (uint8_t)(k / W * 255 / H), p[2] = (uint8_t)(40 + i * 5), p[3] = 255;
        }
        EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, i * 40000), 1);
    }
    while ((n = pion_ffmpeg_filter_next(f, &out, info)) > 0) {
        add_to(c, out, n, info);
    }
    EQ(n, 0);
    EQ(info[0], -1);
}

typedef struct changed {
    const char *before; // the graph as it starts
    const char *target, *option, *value;
    const char *after; // one that starts with the new value; NULL: the value is refused
} changed_t;

// `before` with the change behind half of the frames, against a graph that never changes: up to there `before`, then `after`.
// Filters that remember sound are not among these: what they remember differs. 0 if this FFmpeg lacks the filter.
static int expect_changed(const changed_t *c, int sound) {
    int64_t f = command_graph(c->before, sound);
    if (f == PION_FFMPEG_E_NO_FILTER) { // `eq` is in GPL builds alone, and a slim build has few
        return 0;
    }
    int64_t old = command_graph(c->before, sound);
    int64_t want = c->after != NULL ? command_graph(c->after, sound) : 0;
    if (f <= 0 || old <= 0 || (c->after != NULL && want <= 0)) {
        fprintf(stderr, "%s, %s: %lld %lld %lld\n", c->before, c->after != NULL ? c->after : "", (long long)f, (long long)old,
                (long long)want);
        exit(1);
    }
    came_t kept = {0}, a = {0}, b = {0}, none = {0};
    for (int i = 0; i < COMMAND_FRAMES / 2; i++) {
        command_frame(f, sound, i, &a);
        command_frame(old, sound, i, &kept);
        if (want > 0) {
            command_frame(want, sound, i, &none);
        }
    }
    if (a.n != kept.n || a.crc != kept.crc) {
        fprintf(stderr, "%s: not the same before the change\n", c->before);
        exit(1);
    }
    int32_t st = command(f, c->target, c->option, c->value);
    if (st != (c->after != NULL ? 0 : PION_FFMPEG_E_COMMAND_VALUE)) {
        fprintf(stderr, "%s, %s %s=%s: %d\n", c->before, c->target, c->option, c->value, st);
        exit(1);
    }
    a = (came_t){0}, kept = (came_t){0};
    for (int i = COMMAND_FRAMES / 2; i < COMMAND_FRAMES; i++) {
        command_frame(f, sound, i, &a);
        if (want > 0) {
            command_frame(want, sound, i, &b);
        }
        command_frame(old, sound, i, &kept);
    }
    if (want == 0) {
        b = kept;
    }
    if (a.n != b.n || a.crc != b.crc || (c->after != NULL && a.crc == kept.crc)) {
        fprintf(stderr, "%s, %s %s=%s: %s\n", c->before, c->target, c->option, c->value,
                a.crc == kept.crc ? "nothing changed" : "not what it gives from the start");
        exit(1);
    }
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_filter_close(old), 0);
    if (want > 0) {
        EQ(pion_ffmpeg_filter_close(want), 0);
    }
    return 1;
}

static int has_filter(const char *name) { return avfilter_get_by_name(name) != NULL; }

static void test_command_changes(void) {
    static const changed_t sounds[] = {
        {"volume=1", "volume", "volume", "0.5", "volume=0.5"},
        {"volume=1", "volume", "volume", "-6dB", "volume=-6dB"},
        {"volume@music=1", "music", "volume", "0.25", "volume=0.25"},
        {"volume=1,volume@second=0.5", "volume@second", "volume", "0.25", "volume=1,volume=0.25"},
        {"stereotools=balance_out=0", "stereotools", "balance_out", "0.5", "stereotools=balance_out=0.5"},
        {"extrastereo=m=2.5", "extrastereo", "m", "0", "extrastereo=m=0"},
        {"volume=0.5", "volume", "volume", "no_such(1)", NULL},
        {"volume=0.5", "volume", "volume", "", NULL},
        // The filter would go past its memory (FFmpeg 7), end the process, or lose its sound for good.
        {"equalizer=f=1000:w=200", "equalizer", "frequency", "0/0", NULL},
        {"equalizer=f=1000:w=200:g=6", "equalizer", "f", "0", NULL},
        {"equalizer=f=1000:w=200:g=6", "equalizer", "f", "24001", NULL},
        {"equalizer=f=1000:w=200:g=6", "equalizer", "w", "0", NULL},
        {"atempo=1", "atempo", "tempo", "3", NULL},
        {"atempo=3", "atempo", "tempo", "1", NULL},
    };
    static const changed_t pictures[] = {
        {"eq=brightness=0", "eq", "brightness", "0.3", "eq=brightness=0.3"},
        {"eq=saturation=1", "eq", "saturation", "0", "eq=saturation=0"},
        {"eq=saturation=1.5", "eq", "saturation", "none", NULL},
        {"hue=s=1", "hue", "s", "0", "hue=s=0"},
        {"hue=h=0", "hue", "h", "90", "hue=h=90"},
        {"colorbalance=rs=0", "colorbalance", "rs", "0.5", "colorbalance=rs=0.5"},
        {"colorbalance=rs=0.2", "colorbalance", "rs", "7", NULL},
        {"crop=60:40:0:0", "crop", "x", "20", "crop=60:40:20:0"},
        {"crop=60:40:0:0", "crop", "y", "n*2", "crop=60:40:0:n*2"},
        {"crop=60:40:8:0", "crop", "x", "no_such(", NULL},
        {"format=nv12,crop=30:20:0:0:exact=1", "crop", "x", "20", "format=nv12,crop=30:20:20:0:exact=1"},
        {"format=nv12,crop=30:20:0:0:exact=1", "crop", "x", "21", NULL}, // FFmpeg would take the colours from a wrong place
        {"format=nv12,crop=30:20:0:0:exact=1", "crop", "x", "n", NULL},
        {"format=nv12,crop=30:20:0:0:exact=1", "crop", "y", "21", "format=nv12,crop=30:20:0:21:exact=1"},
        {"format=nv12,crop=30:20:0:0", "crop", "x", "21", "format=nv12,crop=30:20:21:0"},
        {"format=nv12,crop=30:20:3:0:exact=1", "crop", "x", "21", "format=nv12,crop=30:20:21:0:exact=1"},
        {"format=yuv420p,crop=30:20:0:0:exact=1", "crop", "x", "21", "format=yuv420p,crop=30:20:21:0:exact=1"},
        // The package has put some of that name beside `vstack`, and they are nobody's to change.
        {"format=yuv420p,crop=30:33:0:0:exact=1,split[a][b];[a][b]vstack", "crop", "x", "20",
         "format=yuv420p,crop=30:33:20:0:exact=1,split[a][b];[a][b]vstack"},
        {"split[a][b];[b]crop=20:20[c];[a][c]overlay=0:0", "overlay", "x", "30", "split[a][b];[b]crop=20:20[c];[a][c]overlay=30:0"},
        {"split[a][b];[b]crop=20:20[c];[a][c]overlay=9:0", "overlay", "x", "no_such(", NULL},
        {"split[a][b];[b]negate[c];[a][c]streamselect=inputs=2:map=0", "streamselect", "map", "1", "negate"},
        {"split[a][b];[b]negate[c];[a][c]streamselect=inputs=2:map=0", "streamselect", "map", "0 1", NULL},
        {"split[a][b];[b]negate[c];[a][c]streamselect=inputs=2:map=0", "streamselect", "map", "2", NULL},
        {"split[a][b];[b]scale=8:8[c];[a][c]streamselect=inputs=2:map=0", "streamselect", "map", "1", NULL}, // another size
        {"curves=master='0/0 1/1'", "curves", "master", "0/0.5 1/1", "curves=master='0/0.5 1/1'"},
        {"curves=master='0/0 1/0.5'", "curves", "master", "0.5/0 0.2/1", NULL},
        {"curves=master='0/0 1/0.5'", "curves", "master", "0/0 1/2", NULL},
        {"gblur=sigma=1", "gblur", "sigma", "4", "gblur=sigma=4"}, // both ways, as from the start
        {"gblur=sigma=1:sigmaV=2", "gblur", "sigma", "4", "gblur=sigma=4:sigmaV=2"},
        {"gblur=sigma=1", "gblur", "sigmaV", "-1", NULL},
        {"rotate=0", "rotate", "angle", "PI/2", "rotate=PI/2"},
        {"drawbox=x=0:y=0:w=20:h=20:color=red:t=fill", "drawbox", "x", "40", "drawbox=x=40:y=0:w=20:h=20:color=red:t=fill"},
        {"drawbox=x=0:y=0:w=20:h=20:color=red:t=fill", "drawbox", "color", "blue", "drawbox=x=0:y=0:w=20:h=20:color=blue:t=fill"},
        {"negate", "negate", "enable", "0", "null"},
        {"negate=enable=0", "negate", "enable", "1", "negate"},
        {"negate", "negate", "enable", "no_such(", NULL},
    };
    int tried = 0;
    for (size_t i = 0; i < sizeof(sounds) / sizeof(sounds[0]); i++) {
        tried += expect_changed(&sounds[i], 1);
    }
    for (size_t i = 0; i < sizeof(pictures) / sizeof(pictures[0]); i++) {
        tried += expect_changed(&pictures[i], 0);
    }
    CHECK(tried >= 25);
    printf("ok commands: %d changes\n", tried);
}

static void test_command_refused(void) {
    static const struct {
        const char *graph, *target, *option, *value;
        int32_t want;
    } rows[] = {
        {"negate", "hflip", "enable", "1", PION_FFMPEG_E_COMMAND_TARGET},
        {"negate", "negate@one", "enable", "1", PION_FFMPEG_E_COMMAND_TARGET},
        {"negate@one,negate@two", "negate", "enable", "1", PION_FFMPEG_E_COMMAND_TARGET}, // which one?
        {"negate@one,negate@two", "two", "enable", "0", 0},
        {"negate@one,negate@two", "negate@one", "enable", "0", 0},
        {"negate@one,negate@two", "hflip@one", "enable", "0", PION_FFMPEG_E_COMMAND_TARGET},
        {"negate", "negate", "colour", "1", PION_FFMPEG_E_FILTER_OPTION},
        {"hflip,scale=64:48", "scale", "enable", "1", PION_FFMPEG_E_FILTER_OPTION},
        {"scale=64:48", "scale", "w", "32", PION_FFMPEG_E_FILTER_REFUSED}, // the size is told to nobody
        {"scale=64:48", "scale", "width", "32", PION_FFMPEG_E_FILTER_REFUSED},
        {"crop=32:32", "crop", "w", "16", PION_FFMPEG_E_FILTER_REFUSED},
        {"crop=32:32", "crop", "out_w", "16", PION_FFMPEG_E_FILTER_REFUSED},
        {"setpts=PTS", "setpts", "expr", "0", PION_FFMPEG_E_FILTER_REFUSED},
        {"curves", "curves", "psfile", "/etc/passwd", PION_FFMPEG_E_FILTER_REFUSED},
        {"curves", "curves", "plot", "/tmp/no", PION_FFMPEG_E_FILTER_REFUSED},
        {"format=rgba,colorbalance", "colorbalance", "pl", "1", PION_FFMPEG_E_FILTER_REFUSED},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        int64_t f = graph1(rows[i].graph);
        CHECK(f > 0);
        int32_t st = command(f, rows[i].target, rows[i].option, rows[i].value);
        if (st != rows[i].want) {
            fprintf(stderr, "%s, %s %s=%s: %d, not %d\n", rows[i].graph, rows[i].target, rows[i].option, rows[i].value, st,
                    rows[i].want);
            exit(1);
        }
        came_t c = {0};
        command_frame(f, 0, 0, &c);
        EQ(c.n, 1); // it goes on
        EQ(pion_ffmpeg_filter_close(f), 0);
        EQ(command(f, "negate", "enable", "1"), PION_FFMPEG_E_BAD_HANDLE);
    }
    int64_t f = graph1("negate");
    EQ(command(f, "", "enable", "1"), PION_FFMPEG_E_BAD_ARG);
    EQ(command(f, "negate", "", "1"), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_command(f, NULL, 3, "enable", 6, "1", 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_command(f, "negate", 6, "enable", -1, "1", 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_command(f, "negate", 6, "en\0ble", 6, "1", 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_command(f, "negate", 6, "enable", 6, "1\0", 2), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_command(f, "negate", 6, "enable", 6, "1", PION_FFMPEG_MAX_GRAPH + 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(command(0, "negate", "enable", "1"), PION_FFMPEG_E_BAD_HANDLE);
    static const int32_t own[] = {PION_FFMPEG_E_COMMAND_TARGET, PION_FFMPEG_E_COMMAND_VALUE};
    for (int i = 0; i < 2; i++) {
        char why[256];
        pion_ffmpeg_strerror(own[i], why, sizeof(why));
        CHECK(why[0] != 0 && strstr(why, "Error number") == NULL);
    }
    printf("ok commands refused\n");
}

#if defined(PION_FFMPEG_TESTING)
void pion_ffmpeg_test_spoil_commands(int n);

// A value that failed is taken back; where that fails too, no frame and no command goes into the graph again.
static void test_command_broken(void) {
    static uint8_t rgba[W * H * 4];
    static const changed_t back = {"crop=60:40:8:0", "crop", "x", "20", NULL};
    pion_ffmpeg_test_spoil_commands(1);
    CHECK(expect_changed(&back, 0));
    int64_t f = graph1("crop=60:40:8:0"), info[9];
    uint8_t *out = NULL;
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, 0), 1);
    pion_ffmpeg_test_spoil_commands(2);
    EQ(command(f, "crop", "x", "20"), PION_FFMPEG_E_COMMAND_VALUE);
    pion_ffmpeg_test_spoil_commands(0);
    for (int i = 0; i < 2; i++) {
        EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, 40000), AVERROR(EINVAL));
        EQ(command(f, "crop", "x", "8"), AVERROR(EINVAL));
        EQ(command(f, "crop", "enable", "1"), AVERROR(EINVAL));
        EQ(pion_ffmpeg_filter_next(f, &out, info), AVERROR(EINVAL));
        EQ(pion_ffmpeg_filter_end(f, 0), AVERROR(EINVAL));
    }
    EQ(pion_ffmpeg_filter_close_output(f, 0), 0);
    EQ(pion_ffmpeg_filter_close(f), 0);
    printf("ok command broken\n");
}
#else
static void test_command_broken(void) { printf("skipped: a filter left without a value, needs PION_FFMPEG_TESTING\n"); }
#endif

static int light_of(int64_t f, int i) {
    static uint8_t rgba[TW * TH * 4];
    int64_t info[9];
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), TW, TH, 40000 * i), 1);
    EQ(pion_ffmpeg_filter_next(f, &out, info), sizeof(rgba));
    int light = 0;
    for (int k = 0; k < TW * TH; k++) {
        light += out[k * 4] > 128;
    }
    pion_ffmpeg_free(out);
    return light;
}

// Another text, size and colour; what a font lacks of both texts is told.
static void test_command_text(void) {
    static const int64_t cfg[] = {1, 1, 1, PION_FFMPEG_CHECK_TEXT, PION_FFMPEG_KIND_VIDEO, TW, TH, FPS, 1, 0, 0, 0};
    if (!has_filter("drawtext")) {
        printf("skipped command text: no drawtext\n");
        return;
    }
    LOSES_TEXT(1);
    char font[512], names[4096];
    write_font(at(font, "command.ttf"), 12, 0);
    char path[1024];
    size_t n = 0;
    for (const char *p = font; *p != 0; p++) { // for the graph and for the option
        if (strchr(":\\", *p) != NULL) {
            n += (size_t)snprintf(path + n, sizeof(path) - n, "%s", *p == ':' ? "\\\\:" : "\\\\\\\\");
        } else {
            path[n++] = *p;
        }
    }
    path[n] = 0;
    int len = snprintf(names, sizeof(names), "drawtext=fontfile=%s:text=A:fontsize=20:fontcolor=white:x=4:y=4%cin%c%s", path, 0, 0,
                       font) + 1;
    int64_t f = pion_ffmpeg_filter_open(names, len, cfg);
    if (f <= 0) {
        fprintf(stderr, "%s: ", names);
        EQ(f, 1);
    }
    int one = light_of(f, 0);
    CHECK(one > 0);
    EQ(command(f, "drawtext", "text", "AC"), 0);
    EQ(light_of(f, 1), 2 * one);
    // Characters that mean something in a graph are only characters here.
    EQ(command(f, "drawtext", "text", "A:x=9'[C],;B"), 0);
    CHECK(light_of(f, 2) >= 2 * one);
    EQ(command(f, "drawtext", "text", "A"), 0);
    EQ(light_of(f, 3), one);
    EQ(command(f, "drawtext", "fontsize", "40"), 0);
    int large = light_of(f, 4);
    CHECK(large > 3 * one && large < 5 * one);
    EQ(command(f, "drawtext", "x", "-500"), 0);
    EQ(light_of(f, 5), 0);
    EQ(command(f, "drawtext", "x", "4"), 0);
    EQ(light_of(f, 6), large);
    static const char *const bad[][2] = {
        {"fontsize", "0"}, {"fontsize", "2000"}, {"fontsize", "n*9"}, {"x", "1e9"}, {"x", "w/2"}, {"y", "nan"}, {"y", ""},
        {"borderw", "-1"}, {"alpha", "2"}, {"fontcolor", "no colour"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        if (command(f, "drawtext", bad[i][0], bad[i][1]) != PION_FFMPEG_E_COMMAND_VALUE) {
            fprintf(stderr, "drawtext took %s=%s\n", bad[i][0], bad[i][1]);
            exit(1);
        }
        EQ(light_of(f, 7 + (int)i), large);
    }
    EQ(command(f, "drawtext", "fontfile", font), PION_FFMPEG_E_FILTER_REFUSED);
    EQ(command(f, "drawtext", "textfile", font), PION_FFMPEG_E_FILTER_REFUSED);
    EQ(command(f, "drawtext", "reinit", "text=B"), PION_FFMPEG_E_FILTER_OPTION);
    EQ(command(f, "drawtext", "fontcolor", "black"), 0);
    EQ(light_of(f, 30), 0);
    uint8_t *out = NULL;
    int64_t got = pion_ffmpeg_filter_missing(f, &out); // font, 0, "c" and the characters, 0
    CHECK(got > 0);
    size_t name = strlen((char *)out);
    expect_said("a text that was changed", (char *)out + name + 1, "c:x=9'[],;B");
    EQ(got, (int64_t)(name + strlen((char *)out + name + 1) + 2));
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_filter_close(f), 0);
    CHECK(unlink(font) == 0);
    LOSES_TEXT(0);
    printf("ok command text\n");
}

static void *race_command(void *arg) {
    int64_t f = *(int64_t *)arg;
    for (int i = 0; i < 100000; i++) {
        int32_t st = command(f, "colorbalance", "rs", i % 2 ? "0.5" : "-0.5");
        if (st == PION_FFMPEG_E_BAD_HANDLE) {
            return NULL;
        }
        CHECK(st == 0);
    }
    return NULL;
}

// From another thread than the one that takes frames, until the filter closes under both.
static void test_command_race(void) {
    for (int round = 0; round < 8; round++) {
        int64_t f = graph1("hflip,colorbalance");
        CHECK(f > 0);
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            CHECK(pthread_create(&t[i], NULL, i % 2 ? race_filter : race_command, &f) == 0);
        }
        usleep((useconds_t)(1000 * round));
        EQ(pion_ffmpeg_filter_close(f), 0);
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
    }
    printf("ok command race\n");
}
