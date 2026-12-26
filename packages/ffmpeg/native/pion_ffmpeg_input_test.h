// Tests of `pion_ffmpeg_input.h`. A part of `pion_ffmpeg_test.c`, included once, behind `pion_ffmpeg_bsf_test.h`.

// A format, then names and values of options, as the bridge takes them.
typedef struct words {
    char text[2048];
    int64_t len;
} words_t;

// `list` has a `|` between the words: "rawvideo|video_size|64x48". The first one is the format, or nothing.
static words_t words(const char *list) {
    words_t w = {{0}, (int64_t)strlen(list) + 1};
    CHECK(w.len <= (int64_t)sizeof(w.text));
    for (int64_t i = 0; i < w.len; i++) {
        w.text[i] = list[i] == '|' ? 0 : list[i];
    }
    return w;
}

// Reader configuration that says what the input is. The bytes go behind the cells.
static const int64_t *say_input(int video, int audio, const char *list) {
    static int64_t cfg[PION_FFMPEG_RCFG_CELLS + 256];
    words_t w = words(list);
    memset(cfg, 0, sizeof(cfg));
    cfg[PION_FFMPEG_RCFG_VIDEO] = video;
    cfg[PION_FFMPEG_RCFG_AUDIO] = audio;
    cfg[PION_FFMPEG_RCFG_THREADS] = 1;
    cfg[PION_FFMPEG_RCFG_INPUT] = w.len;
    memcpy(cfg + PION_FFMPEG_RCFG_CELLS, w.text, (size_t)w.len);
    return cfg;
}

static int64_t open_path(const char *path, const char *list) {
    return pion_ffmpeg_reader_open(path, (int64_t)strlen(path), say_input(1, 1, list));
}

static int32_t only_open(const char *path, const char *list) { return (int32_t)closed(open_path(path, list)); }

static int has_demuxer(const char *name) {
    int is = av_find_input_format(name) != NULL;
    if (!is) {
        printf("skipped: input format %s, not in this build\n", name);
    }
    return is;
}

static int has_muxer(const char *name) {
    int is = av_guess_format(name, NULL, NULL) != NULL;
    if (!is) {
        printf("skipped: output format %s, not in this build\n", name);
    }
    return is;
}

static void put_file(const char *path, const void *data, int64_t len) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(data, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
}

#define VIDEO_RGBA "rawvideo|pixel_format|rgba|video_size|64x48|framerate|25"
#define SOUND_S16 "s16le|sample_rate|48000|channels|2"

// Every option of the linked demuxers has an answer: a new one has to be read first.
static void test_input_listed(void) {
    void *at = NULL;
    int seen = 0, no = 0;
    const AVClass *common = avformat_get_class();
    for (const AVInputFormat *f = NULL; seen == 0 || (f = av_demuxer_iterate(&at)) != NULL;) {
        const AVClass *class = f == NULL ? common : f->priv_class;
        if (f != NULL && only_open("nowhere", f->name) == PION_FFMPEG_E_INPUT_REFUSED) {
            continue; // so nobody gets at its options
        }
        const AVOption *o = NULL;
        while (class != NULL && (o = av_opt_next(&class, o)) != NULL) {
            if (o->type == AV_OPT_TYPE_CONST || (o->flags & AV_OPT_FLAG_DECODING_PARAM) == 0) {
                continue;
            }
            // A value that nothing takes: a word where a number belongs. Allowed ones may answer anything but "nobody".
            char list[256], said[256];
            snprintf(list, sizeof(list), "|%s|nope", o->name);
            int32_t rc = only_open("nowhere", list);
            pion_ffmpeg_strerror(rc, said, sizeof(said));
            if (rc == PION_FFMPEG_E_INPUT_REFUSED) {
                if (strstr(said, "nobody has looked") != NULL) {
                    fprintf(stderr, "option %s of %s: read its source, then put it into INPUT_OPTIONS\n", o->name, f == NULL ? "all" : f->name);
                    exit(1);
                }
                CHECK(strstr(said, o->name) != NULL && strstr(said, "...") == NULL && strlen(said) < 239);
                no++;
            }
            seen++;
        }
    }
    CHECK(seen > 60 && no > 10);
    printf("ok input options listed (%d, %d of them refused)\n", seen, no);
}

// A program that links libavdevice gets devices among the formats. They come to libavformat through this call, which its
// headers do not show; here two that open nothing go that way, one a device and one that has no input of its own to open.
void avpriv_register_devices(const void *const outputs[], const void *const inputs[]);

static void test_input_devices(void) {
    static const AVClass camera = {.class_name = "camera", .version = LIBAVUTIL_VERSION_INT, .category = AV_CLASS_CATEGORY_DEVICE_VIDEO_INPUT};
    static struct {
        AVInputFormat shown;
        void *hidden[64]; // FFmpeg's own part, all of it unset
    } device = {.shown = {.name = "pion_camera", .long_name = "", .priv_class = &camera}},
      opens = {.shown = {.name = "pion_disc", .long_name = "", .flags = AVFMT_NOFILE}};
    static const void *const outputs[] = {NULL}, *const inputs[] = {&device, &opens, NULL};
    avpriv_register_devices(outputs, inputs);
    CHECK(av_find_input_format("pion_camera") == &device.shown && av_find_input_format("pion_disc") == &opens.shown);
    SAYS(only_open("nowhere", "pion_camera"), PION_FFMPEG_E_INPUT_REFUSED, "pion_camera", "a device");
    SAYS(only_open("nowhere", "pion_disc"), PION_FFMPEG_E_INPUT_REFUSED, "pion_disc", "opens its input itself");
    avpriv_register_devices(NULL, NULL);
    CHECK(av_find_input_format("pion_camera") == NULL);
    printf("ok devices refused\n");
}

// What is refused, and what is said. Nothing is opened for it: there is no such file.
static void test_input_words(void) {
    static const struct {
        const char *list;
        int32_t code;
        const char *a, *b;
    } rows[] = {
        {"|protocol_whitelist|file,tcp", PION_FFMPEG_E_INPUT_REFUSED, "protocol_whitelist", "the package sets it itself"},
        {"|format_whitelist|hls", PION_FFMPEG_E_INPUT_REFUSED, "format_whitelist", "name the one format"},
        {"mov|enable_drefs|1", PION_FFMPEG_E_INPUT_REFUSED, "enable_drefs", "opens files that the input names"},
        {"mov|use_absolute_path|1", PION_FFMPEG_E_INPUT_REFUSED, "use_absolute_path", "opens files anywhere"},
        {"|safe|0", PION_FFMPEG_E_INPUT_REFUSED, "safe", "below the folder of the list"},
        {"|allowed_extensions|ALL", PION_FFMPEG_E_INPUT_REFUSED, "allowed_extensions", "which files"},
        {"|ts_from_file|1", PION_FFMPEG_E_INPUT_REFUSED, "ts_from_file", "give a framerate"},
        {"|rtsp_transport|tcp", PION_FFMPEG_E_INPUT_REFUSED, "rtsp_transport", "to the network of open_url"},
        {"|seek2any|1", PION_FFMPEG_E_INPUT_REFUSED, "seek2any", "keyframe"},
        {"|pattern_type|glob", PION_FFMPEG_E_INPUT_REFUSED, "pattern_type", "shot%04d.png"},
        {"rtsp", PION_FFMPEG_E_INPUT_REFUSED, "rtsp", "from the address"},
        {"sdp", PION_FFMPEG_E_INPUT_REFUSED, "sdp", "from the address"},
        {"nope", PION_FFMPEG_E_INPUT_FORMAT, "'nope'", "no input format"},
        {"|nope|1", PION_FFMPEG_E_INPUT_OPTION, "'nope'", "no input format has"},
        {"mov|video_size|64x48", PION_FFMPEG_E_INPUT_OPTION, "video_size", "mov"},
        {"|probesize|x", PION_FFMPEG_E_INPUT_OPTION, "probesize", "'x'"},
        {"|probesize|1", PION_FFMPEG_E_INPUT_OPTION, "probesize", "'1'"},
        {"|probesize|5000|probesize|6000", PION_FFMPEG_E_INPUT_OPTION, "probesize", "twice"},
        {"|fflags|nope", PION_FFMPEG_E_INPUT_OPTION, "fflags", "'nope'"},
        {"mov|decryption_key|xyz", PION_FFMPEG_E_INPUT_OPTION, "decryption_key", "'xyz'"},
        {"rawvideo|pixel_format|yuv420p|video_size|64x48", PION_FFMPEG_E_INPUT_OPTION, "framerate", "does not say it"},
        {"rawvideo|pixel_format|yuv420p|framerate|25", PION_FFMPEG_E_INPUT_OPTION, "video_size", "does not say it"},
        {"rawvideo|video_size|64x48|framerate|25", PION_FFMPEG_E_INPUT_OPTION, "pixel_format", "does not say it"},
        {"rawvideo|pixel_format|yuv420q|video_size|64x48|framerate|25", PION_FFMPEG_E_INPUT_OPTION, "pixel_format", "'yuv420q'"},
        {"rawvideo|pixel_format|vaapi|video_size|64x48|framerate|25", PION_FFMPEG_E_INPUT_OPTION, "pixel_format", "'vaapi'"},
        {"rawvideo|pixel_format|yuv420p|video_size|64|framerate|25", PION_FFMPEG_E_INPUT_OPTION, "video_size", "'64'"},
        {"rawvideo|pixel_format|yuv420p|video_size|64x48|framerate|0", PION_FFMPEG_E_INPUT_OPTION, "framerate", "'0'"},
        {"rawvideo|pixel_format|yuv420p|video_size|64x48|framerate|x", PION_FFMPEG_E_INPUT_OPTION, "framerate", "'x'"},
        {"rawvideo|sample_rate|48000", PION_FFMPEG_E_INPUT_OPTION, "sample_rate", "rawvideo"},
        {"s16le|channels|2", PION_FFMPEG_E_INPUT_OPTION, "sample_rate", "does not say it"},
        {"s16le|sample_rate|48000", PION_FFMPEG_E_INPUT_OPTION, "channels", "does not say it"},
        {"s16le|sample_rate|0|channels|2", PION_FFMPEG_E_INPUT_OPTION, "sample_rate", "'0'"},
        {"s16le|sample_rate|-1|channels|2", PION_FFMPEG_E_INPUT_OPTION, "sample_rate", "'-1'"},
        {"s16le|sample_rate|48000|channels|0", PION_FFMPEG_E_INPUT_OPTION, "channels", "'0'"},
        {"s16le|sample_rate|48000|channels|65", PION_FFMPEG_E_INPUT_OPTION, "channels", "'65'"},
        {"s16le|sample_rate|48000|channels|2x", PION_FFMPEG_E_INPUT_OPTION, "channels", "'2x'"},
        {"s16le|sample_rate|48000|ch_layout|nope", PION_FFMPEG_E_INPUT_OPTION, "ch_layout", "'nope'"},
        {"s16le|sample_rate|48000|channels|2|ch_layout|5.1", PION_FFMPEG_E_INPUT_OPTION, "'5.1' has 6 channels", "not 2"},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        const char *bar = strchr(rows[i].list, '|');
        char format[64];
        snprintf(format, sizeof(format), "%.*s", bar == NULL ? 63 : (int)(bar - rows[i].list), rows[i].list);
        if (rows[i].code != PION_FFMPEG_E_INPUT_FORMAT && *format != 0 && av_find_input_format(format) == NULL &&
            strcmp(format, "rtsp") != 0 && strcmp(format, "sdp") != 0) {
            printf("skipped: input format %s, not in this build\n", format);
            continue;
        }
        if (strcmp(rows[i].list, "|ts_from_file|1") == 0 && !has_demuxer("image2")) {
            continue;
        }
        int32_t rc = only_open("nowhere", rows[i].list);
        if (rc != rows[i].code) {
            fprintf(stderr, "%s\n", rows[i].list);
        }
        SAYS(rc, rows[i].code, rows[i].a, rows[i].b);
    }
    // Others that open their input themselves, by whatever name this build has one.
    void *at = NULL;
    for (const AVInputFormat *f; (f = av_demuxer_iterate(&at)) != NULL;) {
        if ((f->flags & AVFMT_NOFILE) != 0 && strcmp(f->name, "image2") != 0 && strchr(f->name, ',') == NULL) {
            EQ(only_open("nowhere", f->name), PION_FFMPEG_E_INPUT_REFUSED);
        }
    }
    // What is well said is only then looked for.
    EQ(only_open("nowhere", "|probesize|100000|fflags|+genpts|analyzeduration|1000000"), AVERROR(ENOENT));

    // Bytes that are no words.
    const int64_t *good = say_input(1, 0, "|probesize|5000");
    int64_t cfg[PION_FFMPEG_RCFG_CELLS + 256];
    static const int64_t lens[] = {-1, INT64_MIN, 11, 10, 1 << 20};
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
        memcpy(cfg, good, sizeof(cfg));
        cfg[PION_FFMPEG_RCFG_INPUT] = lens[i];
        EQ(closed(pion_ffmpeg_reader_open("nowhere", 7, cfg)), lens[i] > 65536 ? PION_FFMPEG_E_LIMIT : PION_FFMPEG_E_BAD_ARG);
    }
    char many[1024] = "";
    for (int i = 0; i < 65; i++) {
        snprintf(many + strlen(many), sizeof(many) - strlen(many), "|a%d|1", i);
    }
    EQ(only_open("nowhere", many), PION_FFMPEG_E_LIMIT);
    char long_one[1500] = "|";
    memset(long_one + 1, 'a', 1300);
    strcpy(long_one + 1301, "|1");
    SAYS(only_open("nowhere", long_one), PION_FFMPEG_E_INPUT_OPTION, "aaaa", "...'");

    // Then this package's own word for a code is untouched.
    char said[256];
    pion_ffmpeg_strerror(PION_FFMPEG_E_INPUT_FORMAT, said, sizeof(said));
    CHECK(strcmp(said, "this FFmpeg build has no such input format, or not for this source") == 0);
    printf("ok input words\n");
}

// `n` pictures as `paint` makes them.
static uint8_t *raw_pictures(int n) {
    uint8_t *p = malloc((size_t)n * W * H * 4);
    CHECK(p != NULL);
    for (int i = 0; i < n; i++) {
        paint(p + i * W * H * 4, i);
    }
    return p;
}

// Reads `r` to its end or error, which it returns, and holds what comes against `data`.
static int64_t same_as(int64_t r, const uint8_t *data, int64_t *got) {
    int64_t info[9], n;
    uint8_t *out = NULL;
    *got = 0;
    int frames = 0;
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        CHECK(memcmp(out, data + *got, (size_t)n) == 0);
        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
            EQ(info[1], frames++ * 40000);
            EQ(info[2], 40000);
        } else {
            CHECK(llabs(info[1] - *got / 4 * 1000000 / RATE) <= 1);
        }
        *got += n;
        pion_ffmpeg_free(out);
    }
    return n;
}

// The same bytes from a file, memory, a feed, parts and a pipe: 0 to 4.
typedef struct source {
    int64_t r;
    int kind;
    server_t v;
    giver_t g;
    pthread_t t;
} source_t;

enum { FROM_FILE, FROM_BYTES, FROM_FEED, FROM_PARTS, FROM_PIPE, SOURCES };

typedef struct pour {
    const char *path;
    const uint8_t *data;
    int64_t len;
} pour_t;

#if !defined(_WIN32)
static void *pour_out(void *arg) {
    pour_t *p = arg;
    int fd = open(p->path, O_WRONLY);
    CHECK(fd >= 0);
    for (int64_t at = 0; at < p->len;) {
        ssize_t n = write(fd, p->data + at, (size_t)(p->len - at < 1000 ? p->len - at : 1000));
        if (n <= 0) {
            break;
        }
        at += n;
    }
    close(fd);
    return NULL;
}
#endif

static void open_from(source_t *s, int kind, const uint8_t *data, int64_t len, const char *list, const char *format) {
    char path[512];
    const int64_t *cfg = say_input(1, 1, list);
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    at(path, "raw.bin");
    if (kind == FROM_FILE) {
        put_file(path, data, len);
        s->r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    } else if (kind == FROM_BYTES) {
        s->r = pion_ffmpeg_reader_open_bytes(data, len, cfg);
    } else if (kind == FROM_FEED) {
        server(data, len, 977, 60000, &s->t, &s->v);
        s->r = pion_ffmpeg_reader_open_feed(s->v.feed, cfg);
    } else if (kind == FROM_PARTS) {
        s->g = (giver_t){.data = data, .len = len, .piece = 977, .most = 4};
        s->r = pion_ffmpeg_reader_open_parts(parts_of(&s->g, format, 60000, &s->t), cfg);
    } else {
#if !defined(_WIN32)
        static char name[512];
        static pour_t p;
        snprintf(name, sizeof(name), "%s", path);
        p = (pour_t){name, data, len};
        CHECK(mkfifo(name, 0600) == 0 && pthread_create(&s->t, NULL, pour_out, &p) == 0);
        s->r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
#endif
    }
}

static void close_from(source_t *s) {
    char path[512];
    if (s->r > 0) {
        EQ(pion_ffmpeg_reader_close(s->r), 0);
    }
    if (s->kind == FROM_FEED) {
        pion_ffmpeg_feed_close(s->v.feed);
        pthread_join(s->t, NULL);
    } else if (s->kind == FROM_PARTS) {
        parts_gone(&s->g, s->t);
    } else if (s->kind == FROM_PIPE) {
        pthread_join(s->t, NULL);
    }
    if (s->kind == FROM_FILE || s->kind == FROM_PIPE) {
        CHECK(unlink(at(path, "raw.bin")) == 0);
    }
}

// Pictures and sound without a header: what goes in comes out, at the right times, from every kind of source; and where
// the end is missing no source gives less without an error.
static void test_input_raw(void) {
    enum { N = 7, SAMPLES = 10000 };
    if (!has_demuxer("rawvideo") || !has_demuxer("s16le")) {
        return;
    }
    uint8_t *pictures = raw_pictures(N);
    static int16_t pcm[SAMPLES * 2];
    sound(pcm, 0, SAMPLES);
    static const struct {
        const char *list, *format;
        int64_t len, unit;
    } rows[] = {{VIDEO_RGBA, "rawvideo", N * W * H * 4, W * H * 4}, {SOUND_S16, "s16le", SAMPLES * 4, 4}};
#if defined(_WIN32)
    const int sources = FROM_PIPE;
#else
    const int sources = SOURCES;
    void (*was)(int) = signal(SIGPIPE, SIG_IGN);
#endif
    for (int k = 0; k < 2; k++) {
        const uint8_t *data = k == 0 ? pictures : (const uint8_t *)pcm;
        int64_t len = rows[k].len, unit = rows[k].unit, got = 0;
        for (int from = 0; from < sources; from++) {
            int early = from <= FROM_FEED; // how much there is, is known
            source_t s;
            open_from(&s, from, data, len, rows[k].list, rows[k].format);
            if (s.r <= 0) {
                EQ(s.r, 1);
            }
            EQ(same_as(s.r, data, &got), 0);
            EQ(got, len);
            if (from <= FROM_FEED) { // and again from the middle
                uint8_t *out = NULL;
                int64_t info[9];
                EQ(pion_ffmpeg_reader_seek(s.r, 80000), 0);
                CHECK(pion_ffmpeg_reader_next(s.r, &out, info) > 0);
                EQ(info[1], 80000);
                CHECK(memcmp(out, data + (k == 0 ? 2 * unit : RATE * 4 * 80 / 1000), 1000) == 0);
                pion_ffmpeg_free(out);
            }
            close_from(&s);

            // One byte too few, one too many, less than one, and nothing at all.
            const int64_t cuts[] = {len - 1, len - unit + 1, 1, 0};
            for (int i = 0; i < 4; i++) {
                if (from != FROM_PARTS && cuts[i] == 0 && from != FROM_FILE && from != FROM_PIPE) {
                    continue; // neither bytes nor a feed can be empty
                }
                open_from(&s, from, data, cuts[i], rows[k].list, rows[k].format);
                int64_t rc = s.r;
                if (early) {
                    CHECK(rc < 0);
                } else if (rc > 0) {
                    rc = same_as(s.r, data, &got);
                    EQ(got, cuts[i] / unit * unit);
                    char left[64];
                    snprintf(left, sizeof(left), "%d bytes are left, and each takes %d", (int)(cuts[i] % unit), (int)unit);
                    SAYS((int32_t)rc, PION_FFMPEG_E_INPUT_CUT, k == 0 ? "picture" : "sample", cuts[i] == 0 ? "empty" : left);
                    uint8_t *out = NULL; // and it stays so
                    int64_t info[9];
                    EQ(pion_ffmpeg_reader_next(s.r, &out, info), PION_FFMPEG_E_INPUT_CUT);
                }
                if (rc != PION_FFMPEG_E_INPUT_CUT) {
                    fprintf(stderr, "source %d, %d bytes of %d\n", from, (int)cuts[i], (int)len);
                    EQ(rc, PION_FFMPEG_E_INPUT_CUT);
                }
                close_from(&s);
            }
        }
    }
#if !defined(_WIN32)
    signal(SIGPIPE, was);
#endif

    // Every name of its own, and what the reader says of it.
    char codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    int64_t info[16];
    int64_t r = pion_ffmpeg_reader_open_bytes(pictures, 3 * W * H * 3 / 2,
                                              say_input(1, 0, "rawvideo|pixel_format|yuv420p|video_size|64x48|framerate|30000/1001"));
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
    CHECK(strcmp(codec, "rawvideo") == 0 && strcmp(pix, "yuv420p") == 0);
    CHECK(info[1] == W && info[2] == H && info[3] == 30000 && info[4] == 1001);
    EQ(pion_ffmpeg_reader_close(r), 0);
    static const struct {
        const char *list;
        int channels;
    } sounds[] = {{"s16le|sample_rate|44100|channels|1", 1}, {"s16le|sample_rate|8000|channels|6", 6},
                  {"s16le|sample_rate|48000|ch_layout|5.1", 6}, {"s16le|sample_rate|48000|channels|4|ch_layout|quad", 4}};
    for (int i = 0; i < 4; i++) {
        r = pion_ffmpeg_reader_open_bytes((uint8_t *)pcm, sounds[i].channels * 200, say_input(0, 1, sounds[i].list));
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
        CHECK(strcmp(codec, "pcm_s16le") == 0 && info[9] == sounds[i].channels);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }

    // Parts know their format already, and a source without a header says nothing by itself.
    giver_t g = {.data = pictures, .len = W * H * 4, .piece = 4096, .most = 4};
    pthread_t t;
    SAYS((int32_t)pion_ffmpeg_reader_open_parts(parts_of(&g, "rawvideo", 60000, &t), say_input(1, 0, SOUND_S16)), PION_FFMPEG_E_INPUT_FORMAT,
         "s16le", "made for rawvideo");
    parts_gone(&g, t);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    SAYS((int32_t)pion_ffmpeg_reader_open_parts(parts_of(&g, "rawvideo", 60000, &t), cfg), PION_FFMPEG_E_INPUT_OPTION, "rawvideo", "video_size");
    parts_gone(&g, t);
    r = pion_ffmpeg_reader_open_parts(parts_of(&g, "rawvideo", 60000, &t),
                                      say_input(1, 0, "|pixel_format|rgba|video_size|64x48|framerate|25"));
    CHECK(r > 0);
    EQ(same_as(r, pictures, &(int64_t){0}), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    parts_gone(&g, t);
    if (has_demuxer("image2")) {
        SAYS((int32_t)pion_ffmpeg_reader_open_bytes(RED, sizeof(RED), say_input(1, 0, "image2")), PION_FFMPEG_E_INPUT_FORMAT, "image2", "give a path");
    }
    free(pictures);
    printf("ok raw input\n");
}

// Options of formats that do say what they are.
static void test_input_options(void) {
    char path[512], other[512];
    int64_t len = 0;
    make(at(path, "opt.mp4"), NAMES("\0\0mpeg4\0\0g=12\0" AAC), 1000000);
    uint8_t *data = slurp(path, &len);
    // One of these flags says that the bridge closes what it reads from: `0` must not clear it.
    static const char *const flags[] = {"0", "+genpts", "bitexact", "+discardcorrupt+fastseek", "-autobsf"};
    for (int i = 0; i < 5; i++) {
        char list[128];
        snprintf(list, sizeof(list), "|fflags|%s", flags[i]);
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
        int64_t a = pion_ffmpeg_reader_open_bytes(data, len, cfg);
        int64_t b = pion_ffmpeg_reader_open_bytes(data, len, say_input(1, 1, list));
        CHECK(a > 0 && b > 0);
        expect_same(a, b, 1000);
        EQ(pion_ffmpeg_reader_close(a), 0);
        EQ(pion_ffmpeg_reader_close(b), 0);
    }
    // They reach the demuxer: there are two streams.
    CHECK(closed(pion_ffmpeg_reader_open_bytes(data, len, say_input(1, 1, "|max_streams|1"))) < 0);
    EQ(closed(pion_ffmpeg_reader_open_bytes(data, len, say_input(1, 1, "|max_streams|2"))), 1);
    // An option of some format, but not of the one that this turns out to be; and a format it is not.
    if (has_demuxer("mpegts")) {
        SAYS((int32_t)closed(open_path(path, "|scan_all_pmts|1")), PION_FFMPEG_E_INPUT_OPTION, "mov", "'scan_all_pmts'");
        CHECK(closed(open_path(path, "mpegts")) < 0);
        make(at(other, "opt.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=20\0mp2\0"), 1000000);
        EQ(closed(open_path(other, "mpegts|scan_all_pmts|1")), 1);
        unlink(other);
    }
    EQ(closed(open_path(path, "mov|ignore_editlist|1")), 1);
    EQ(closed(open_path(path, "mp4")), 1); // any of its names
    free(data);
    unlink(path);
    printf("ok input options\n");
}

static int32_t remux_says(int64_t h, const char *list) {
    words_t w = words(list);
    return pion_ffmpeg_remux_input(h, w.text, w.len);
}

// Raw data into a file, as a clip and as a track beside it.
static void test_input_copied(void) {
    enum { N = 5 };
    if (!has_demuxer("rawvideo") || !has_demuxer("s16le") || !has_muxer("nut")) {
        return;
    }
    char yuv[512], pcm_path[512], to[512];
    const int64_t unit = W * H * 3 / 2, samples = RATE / 5;
    uint8_t *data = raw_pictures(3);
    static int16_t pcm[RATE / 5 * 2];
    sound(pcm, 0, (int)samples);
    put_file(at(yuv, "in.yuv"), data, N * unit);
    put_file(at(pcm_path, "in.pcm"), pcm, sizeof(pcm));
    at(to, "raw.nut");
    int64_t actual = 0;
    static const char SIZE[] = "rawvideo|pixel_format|yuv420p|video_size|64x48|framerate|25";
    for (int memory = 0; memory < 2; memory++) {
        int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
        EQ(remux_says(h, SIZE), 0);
        EQ(memory ? pion_ffmpeg_remux_add(h, NULL, 0, data, N * unit, 0, PION_FFMPEG_UNKNOWN, 0, &actual)
                  : add(h, yuv, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(remux_says(h, SIZE), 0); // each input has its own
        EQ(add(h, yuv, 80000, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(actual, 80000);
        EQ(remux_says(h, SOUND_S16), 0);
        EQ(pion_ffmpeg_remux_track(h, pcm_path, (int64_t)strlen(pcm_path), NULL, 0, 0, 0, NULL, 0, 0), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *m = load(to);
        EQ(m->f->nb_streams, 2);
        EQ(count(m, 0), N + N - 2);
        int64_t got = 0;
        for (int i = 0; i < m->n; i++) {
            const pkt_t *p = &m->p[i];
            if (p->stream == 0) {
                int k = nth(m, 0, 0) == i ? 0 : (int)(p->pts / 40000);
                EQ(p->size, unit);
                CHECK(p->sum == sum_of(data + (k < N ? k : k - N + 2) * unit, (int)unit));
            } else {
                CHECK(p->sum == sum_of((uint8_t *)pcm + got, p->size));
                got += p->size;
            }
        }
        EQ(got, sizeof(pcm));
        unload(m);
        unlink(to);
    }
    // What was said holds for one input alone, and a wrong word ends the copy before there is a file.
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(remux_says(h, SIZE), 0);
    EQ(add(h, yuv, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    CHECK(add(h, yuv, 0, PION_FFMPEG_UNKNOWN, &actual) < 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    SAYS(remux_says(h, "rawvideo|video_size|64x48"), PION_FFMPEG_E_INPUT_OPTION, "rawvideo", "framerate");
    EQ(remux_says(h, SIZE), PION_FFMPEG_E_STATE);
    EQ(add(h, yuv, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_remux_close(h), 0);
    EQ(pion_ffmpeg_remux_input(h, "", 1), PION_FFMPEG_E_BAD_HANDLE);
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(remux_says(h, SIZE), 0);
    EQ(pion_ffmpeg_remux_add(h, NULL, 0, data, N * unit - 1, 0, PION_FFMPEG_UNKNOWN, 0, &actual), PION_FFMPEG_E_INPUT_CUT);
    EQ(pion_ffmpeg_remux_close(h), 0);
    // Also when that one is refused.
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(remux_says(h, SIZE), 0);
    EQ(add(h, yuv, 1000, 500, &actual), PION_FFMPEG_E_BAD_ARG);
    CHECK(add(h, yuv, 0, PION_FFMPEG_UNKNOWN, &actual) < 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(remux_says(h, SIZE), 0);
    EQ(pion_ffmpeg_remux_track(h, yuv, (int64_t)strlen(yuv), NULL, 0, -2, 0, NULL, 0, 0), PION_FFMPEG_E_BAD_ARG);
    CHECK(add(h, yuv, 0, PION_FFMPEG_UNKNOWN, &actual) < 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    // It got shorter after it was added: no file that stops early.
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(remux_says(h, SIZE), 0);
    EQ(add(h, yuv, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    put_file(yuv, data, 2 * unit + 5);
    SAYS(run(h), PION_FFMPEG_E_INPUT_CUT, "5 bytes are left", "with `keep_cut`");
    EQ(pion_ffmpeg_remux_close(h), 0);
    no_trace("raw.nut");
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_keep_cut(h), 0);
    EQ(remux_says(h, SIZE), 0);
    EQ(add(h, yuv, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_was_cut(h), 1);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *kept = load(to);
    EQ(kept->n, 2);
    CHECK(kept->p[1].size == unit && kept->p[1].sum == sum_of(data + unit, (int)unit));
    unload(kept);
    put_file(yuv, data, 0); // nothing to keep
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_keep_cut(h), 0);
    EQ(remux_says(h, SIZE), 0);
    EQ(add(h, yuv, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_INPUT_CUT);
    EQ(pion_ffmpeg_remux_close(h), 0);
    unlink(to);
    unlink(yuv);
    unlink(pcm_path);
    free(data);
    printf("ok raw input copied\n");
}

// Numbered pictures out and in.
static void test_input_pictures(void) {
    enum { N = 6 };
    if (!has_demuxer("image2") || !has_muxer("image2") || pion_ffmpeg_has_codec("png", 3, 1) != 1) {
        printf("skipped: numbered pictures\n");
        return;
    }
    char pattern[512], name[64], path[512];
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1};
    static uint8_t rgba[W * H * 4];
    int64_t w = writer(at(pattern, "shot%03d.png"), NAMES("image2\0start_number=8\0png\0rgba\0"), cfg);
    if (w <= 0) {
        EQ(w, 1);
    }
    for (int i = 0; i < N; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    // At 10 pictures a second, from the third on.
    int64_t r = open_path(pattern, "image2|start_number|10|framerate|10"), info[9], n;
    CHECK(r > 0);
    int got = 0;
    uint8_t *out = NULL;
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        paint(rgba, 2 + got);
        CHECK(n == (int64_t)sizeof(rgba) && memcmp(out, rgba, sizeof(rgba)) == 0);
        EQ(info[1], 100000 * got++);
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
    EQ(got, N - 2);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(closed(open_path(pattern, "image2|start_number|50|framerate|10")) < 0); // nothing there
    // One goes away meanwhile: an error at its place, not a film without it.
    r = open_path(pattern, "image2|start_number|8|framerate|25|probesize|32"); // else all are read when it is opened
    CHECK(r > 0);
    CHECK(closed(open_path(at(path, "shot%*.png"), "image2|framerate|25")) < 0); // no pattern of the shell's, on any system
    int64_t len = 0;
    uint8_t *data = slurp(at(path, "shot011.png"), &len);
    CHECK(unlink(path) == 0);
    got = 0;
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        EQ(info[1], 40000 * got++);
        pion_ffmpeg_free(out);
    }
    if (n >= 0 || got != 3) {
        fprintf(stderr, "%d pictures, then %d\n", got, (int)n);
    }
    CHECK(n < 0 && got == 3);
    EQ(pion_ffmpeg_reader_close(r), 0);
    put_file(path, data, len);
    free(data);
    SAYS((int32_t)closed(open_path(pattern, "image2|framerate|0")), PION_FFMPEG_E_INPUT_OPTION, "framerate", "'0'");
    for (int i = 0; i < N; i++) {
        snprintf(name, sizeof(name), "shot%03d.png", 8 + i);
        CHECK(unlink(at(path, name)) == 0);
    }
    printf("ok numbered pictures\n");
}

// All frames of a file, and how many samples.
static void tally(const char *path, int *frames, int64_t *samples) {
    int64_t r = reader(path, 1, 1), info[9], n;
    if (r <= 0) {
        EQ(r, 1);
    }
    uint8_t *out = NULL;
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
            // Which picture it is, by its grey.
            CHECK(near(out[(H / 2 * W + W / 2) * 4], 20 + *frames * 4, 8));
            (*frames)++;
        } else {
            *samples += info[7];
        }
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// Files put one behind the other, as whoever plays them does.
static int64_t pile(const char *to, const char *pattern, int first) {
    FILE *f = fopen(to, "ab");
    CHECK(f != NULL);
    int64_t n = 0;
    for (int i = first;; i++, n++) {
        char name[128], path[512];
        snprintf(name, sizeof(name), pattern, i);
        if (access(at(path, name), F_OK) != 0) {
            break;
        }
        int64_t len = 0;
        uint8_t *data = slurp(path, &len);
        CHECK(fwrite(data, 1, (size_t)len, f) == (size_t)len);
        free(data);
        CHECK(unlink(path) == 0);
    }
    CHECK(fclose(f) == 0);
    return n;
}

// A film in pieces, with a playlist: HLS, DASH, and plain files. Every piece is there, and together they are the film.
static void test_input_pieces(void) {
    char list[512], path[512], names[1400];
    int frames = 0;
    int64_t samples = 0;
    if (has_muxer("hls") && has_demuxer("hls") && has_demuxer("mpegts") && has_muxer("mpegts")) {
        int n = snprintf(names, sizeof(names), "hls%chls_time=0.4\nhls_playlist_type=vod\nhls_segment_filename=%s%cmpeg2video%c%cg=10%cmp2%c", 0,
                         at(path, "h%02d.ts"), 0, 0, 0, 0, 0);
        make(at(list, "h.m3u8"), names, n + 1, 1000000);
        tally(list, &frames, &samples);
        EQ(frames, FRAMES);
        CHECK(samples >= FRAMES * PER && samples < FRAMES * PER + 3000);
        EQ(pile(at(path, "all.ts"), "h%02d.ts", 0), 5);
        frames = 0;
        samples = 0;
        tally(path, &frames, &samples);
        EQ(frames, FRAMES);
        int64_t len = 0;
        uint8_t *text = slurp(list, &len);
        CHECK(len > 200 && memcmp(text, "#EXTM3U", 7) == 0 && memcmp(text + len - 15, "#EXT-X-ENDLIST\n", 15) == 0);
        free(text);
        unlink(path);
        CHECK(closed(reader(list, 1, 1)) < 0); // the pieces are gone: an error, no empty film
        unlink(list);
    }
    if (has_muxer("dash")) {
        make(at(list, "d.mpd"), NAMES("dash\0seg_duration=0.4\nuse_template=1\nuse_timeline=1\ninit_seg_name=d$RepresentationID$_00.m4s\n"
                                      "media_seg_name=d$RepresentationID$_$Number%02d$.m4s\0mpeg4\0\0g=10\0" AAC), 1000000);
        frames = 0;
        samples = 0;
        for (int i = 0; i < 2; i++) { // a stream each: its head and its pieces
            char pattern[32];
            snprintf(pattern, sizeof(pattern), "d%d_%%02d.m4s", i);
            CHECK(pile(at(path, "all.mp4"), pattern, 0) >= 5);
            tally(path, &frames, &samples);
            unlink(path);
        }
        EQ(frames, FRAMES);
        CHECK(samples >= FRAMES * PER && samples < FRAMES * PER + 3000);
        CHECK(access(list, F_OK) == 0 && unlink(list) == 0);
    }
    if (has_muxer("segment") && has_muxer("nut")) { // the usual codec of its pieces, whatever they are called
        make(at(path, "s%02d.bin"), NAMES("segment\0segment_time=100\nsegment_format=nut\0\0\0\0\0"), 1000000);
        frames = 0;
        tally(at(path, "s00.bin"), &frames, &samples);
        EQ(frames, FRAMES);
        unlink(path);
    }
    if (has_muxer("segment")) {
        make(at(path, "s%02d.mkv"), NAMES("segment\0segment_time=0.4\nsegment_format=matroska\0ffv1\0bgr0\0g=10\0pcm_s16le\0"), 0);
        frames = 0;
        samples = 0;
        for (int i = 0; i < 5; i++) {
            char name[32];
            snprintf(name, sizeof(name), "s%02d.mkv", i);
            tally(at(path, name), &frames, &samples);
            EQ(frames, (i + 1) * 10);
            unlink(path);
        }
        EQ(samples, FRAMES * PER);
        CHECK(access(at(path, "s05.mkv"), F_OK) != 0);
        make(at(path, "s%02d.nut"), NAMES("segment\0segment_time=0.4\0\0\0g=10\0\0"), 1000000); // the usual encoders of NUT
        frames = 0;
        int n = 0;
        for (char name[32]; snprintf(name, sizeof(name), "s%02d.nut", n), access(at(path, name), F_OK) == 0; n++) {
            tally(path, &frames, &samples);
            unlink(path);
        }
        CHECK(n >= 3);
        EQ(frames, FRAMES);
        // A program may call its own files `.tmp`, to rename them itself: nothing is wrong when they are still there.
        make(at(path, "s%02d.tmp"), NAMES("segment\0segment_time=0.4\nsegment_format=nut\0\0\0g=10\0\0"), 1000000);
        for (int i = 0; i < n; i++) {
            char name[32];
            snprintf(name, sizeof(name), "s%02d.tmp", i);
            CHECK(unlink(at(path, name)) == 0);
        }
    }
    if (has_muxer("hls") && has_muxer("mpegts")) {
        char names[900];
        int n = snprintf(names, sizeof(names), "hls%chls_time=0.4\nhls_playlist_type=vod\nhls_segment_filename=%s%cmpeg2video%c%cg=10%cmp2%c", 0,
                         at(path, "own%02d.tmp"), 0, 0, 0, 0, 0);
        for (int list = 0; list < 2; list++) { // the list as well, or the pieces alone
            make(at(path, list == 0 ? "own.m3u8.tmp" : "own.m3u8"), names, n + 1, 1000000);
            CHECK(unlink(path) == 0);
            for (int i = 0; i < 5; i++) {
                char name[32];
                snprintf(name, sizeof(name), "own%02d.tmp", i);
                CHECK(unlink(at(path, name)) == 0);
            }
        }
    }
    printf("ok films in pieces\n");
}

#if defined(__linux__)
// A film in pieces on a disk that gets full: `piece` lies on one that is. Its muxer says nothing of that. `early`: the
// error comes with the pictures, not only at the end.
static void lose_piece(const char *onto, const char *list, const char *piece, int early, const char *names, int64_t names_len) {
    char path[512], full[512];
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 1000000, 1};
    static uint8_t rgba[W * H * 4];
    CHECK((onto != NULL ? symlink(onto, at(full, piece)) : mkdir(at(full, piece), 0700)) == 0);
    int64_t w = writer(at(path, list), names, names_len, cfg);
    int32_t rc = (int32_t)w;
    for (int i = 0; i < FRAMES && rc >= 0; i++) {
        paint(rgba, i);
        rc = pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1);
    }
    CHECK(rc < 0 || !early);
    rc = rc >= 0 ? pion_ffmpeg_writer_finish(w) : rc;
    // `image2` answers EIO itself.
    CHECK(onto == NULL ? rc == AVERROR(EIO) || rc == AVERROR(EISDIR) : rc == (strcmp(onto, "/dev/full") == 0 ? AVERROR(ENOSPC) : AVERROR(EISDIR)) || (rc == AVERROR(EIO) && strstr(list, "png")));
    if (w > 0) {
        EQ(pion_ffmpeg_writer_finish(w), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_writer_close(w), 0);
    }
    CHECK(onto != NULL || rmdir(full) == 0);
    DIR *d = opendir(g_dir); // whatever it had come to
    CHECK(d != NULL);
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (strncmp(e->d_name, "full", 4) == 0) {
            unlink(at(path, e->d_name));
        }
    }
    closedir(d);
}

// `onto`: where the piece leads instead of being a file. NULL: a folder has its name, so that all is written well under
// another one and only the last step fails.
// Where the piece should go is a full disk, and then a folder: it cannot even be opened.
static void full_piece(const char *list, const char *piece, int early, const char *names, int64_t names_len) {
    lose_piece("/dev/full", list, piece, early, names, names_len);
    lose_piece("/", list, piece, early, names, names_len);
}

static void test_input_full(void) {
    char names[1400], path[512];
    static const char *const pieces[] = {"full00.ts", "full02.ts", "full04.ts", "full.m3u8"}; // the last two end with the film
    // Left in the middle, FFmpeg's HLS loses the piece it had in memory (some 2 kB; 7.1 and 9.1 do not).
#if defined(__SANITIZE_ADDRESS__)
    int first = 2;
#else
    int first = 0;
#endif
    for (int i = first; i < 4 && has_muxer("hls") && has_muxer("mpegts"); i++) {
        int n = snprintf(names, sizeof(names), "hls%chls_time=0.4\nhls_playlist_type=vod\nhls_segment_filename=%s%cmpeg2video%c%cg=10%c", 0,
                         at(path, "full%02d.ts"), 0, 0, 0, 0);
        full_piece("full.m3u8", pieces[i], i < 2, names, n);
    }
    static const char *const parts[] = {"full0_00.m4s", "full0_02.m4s.tmp", "full0_05.m4s.tmp", "full.mpd.tmp"};
    for (int i = 0; i < 4 && has_muxer("dash"); i++) {
        full_piece("full.mpd", parts[i], i < 2, NAMES("dash\0seg_duration=0.4\nuse_template=1\nuse_timeline=1\n"
                                               "init_seg_name=full$RepresentationID$_00.m4s\n"
                                               "media_seg_name=full$RepresentationID$_$Number%02d$.m4s\0mpeg4\0\0g=10"));
    }
    for (int i = 0; i < 5 && has_muxer("segment"); i += 2) {
        snprintf(names, sizeof(names), "full%02d.mkv", i);
        full_piece("full%02d.mkv", names, i < 4, NAMES("segment\0segment_time=0.4\nsegment_format=matroska\0ffv1\0bgr0\0g=10"));
    }
    if (has_muxer("image2") && pion_ffmpeg_has_codec("png", 3, 1) == 1) {
        full_piece("full%02d.png", "full50.png", 0, NAMES("image2\0\0png\0rgba\0")); // the last one
    }
    // Written under another name first. The list gets its name anew with each piece, and once is enough.
    for (int i = 0; i < 3 && has_muxer("hls") && has_muxer("mpegts"); i++) {
        static const char *const folders[] = {"full01.ts", "full.m3u8", "full03.ts"};
        int n = snprintf(names, sizeof(names),
                         "hls%chls_time=0.4\nhls_flags=temp_file+delete_segments\nhls_list_size=1\nhls_segment_filename=%s%cmpeg2video%c%cg=10%c", 0,
                         at(path, "full%02d.ts"), 0, 0, 0, 0);
        lose_piece(NULL, "full.m3u8", folders[i], 0, names, n);
        if (i == 0) {
            const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 1000000, 1};
            static uint8_t rgba[W * H * 4];
            int64_t w = writer(at(path, "full.m3u8"), names, n, cfg);
            CHECK(w > 0 && mkdir(path, 0700) == 0);
            for (int k = 0; k < FRAMES; k++) {
                if (k == FRAMES / 2) { // two pieces are there: whoever kept the list from being replaced is gone
                    CHECK(rmdir(path) == 0);
                }
                EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
            }
            EQ(pion_ffmpeg_writer_finish(w), 0);
            EQ(pion_ffmpeg_writer_close(w), 0);
            CHECK(unlink(path) == 0);
            for (int k = 0; k < 5; k++) {
                char name[32];
                snprintf(name, sizeof(name), "full%02d.ts", k);
                unlink(at(path, name));
            }
        }
    }
    if (has_muxer("image2") && pion_ffmpeg_has_codec("png", 3, 1) == 1) {
        lose_piece(NULL, "full%02d.png", "full03.png", 0, NAMES("image2\0atomic_writing=1\0png\0rgba\0"));
    }
    if (has_muxer("segment")) {
        int n = snprintf(names, sizeof(names), "segment%csegment_time=0.4\nsegment_format=matroska\nsegment_list=%s%cffv1%cbgr0%cg=10%c", 0,
                         at(path, "full.csv"), 0, 0, 0, 0);
        lose_piece(NULL, "full%02d.mkv", "full.csv", 0, names, n);
    }
    if (has_muxer("hls") && has_muxer("mpegts")) { // a program may say that it does not matter
        const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 1000000, 1};
        static uint8_t rgba[W * H * 4];
        CHECK(symlink("/", at(path, "full00.ts")) == 0);
        int n = snprintf(names, sizeof(names), "hls%cignore_io_errors=1\nhls_segment_filename=%s%cmpeg2video%c%c%c", 0, at(path, "full%02d.ts"), 0,
                         0, 0, 0);
        int64_t w = writer(at(path, "full.m3u8"), names, n, cfg);
        CHECK(w > 0);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        unlink(at(path, "full00.ts"));
        unlink(at(path, "full.m3u8"));
    }
    printf("ok films in pieces on a full disk\n");
}
#endif

// Specified input decoders (`-c` before `-i`): Reader, Transcoder, Remuxer, mislabeled track, and refusals.
static void test_input_decoders(void) {
    char avi[512], bad_avi[512], out_mkv[512], tc_out[512];
    at(avi, "dec_in.avi");
    at(bad_avi, "dec_mislabeled.avi");
    at(out_mkv, "dec_out.mkv");
    at(tc_out, "dec_tc.mkv");
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 500000, 1};
    static uint8_t rgba[W * H * 4];
    int64_t w = writer(avi, NAMES("avi\0\0mpeg2video\0\0"), cfg);
    CHECK(w > 0);
    for (int i = 0; i < 6; i++) {
        paint(rgba, i + 3);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);

    // Patch AVI FourCC 'mpg2' -> 'XVID' so demuxer labels the stream as mpeg4, while the bitstream is still mpeg2video.
    int64_t flen = 0;
    uint8_t *bytes = slurp(avi, &flen);
    CHECK(bytes != NULL && flen > 64);
    int patched = 0;
    for (int64_t i = 0; i + 4 <= flen; i++) {
        if (memcmp(bytes + i, "mpg2", 4) == 0 || memcmp(bytes + i, "MPG2", 4) == 0) {
            memcpy(bytes + i, "XVID", 4);
            patched++;
        }
    }
    CHECK(patched > 0);
    put_file(bad_avi, bytes, flen);
    free(bytes);

    // 1. Default open of mislabeled AVI fails to decode (mpeg4 decoder rejects mpeg2 bitstream).
    {
        int64_t r = open_path(bad_avi, "");
        if (r > 0) {
            int64_t info[9] = {0}, n = 0;
            uint8_t *out = NULL;
            int got = 0;
            while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
                got++;
                pion_ffmpeg_free(out);
            }
            CHECK(n < 0 || got == 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
    }

    // 2. Forcing ("v", "mpeg2video") decodes all 6 frames cleanly.
    {
        int64_t r = open_path(bad_avi, "|0|v|mpeg2video");
        CHECK(r > 0);
        int64_t info[9] = {0}, n = 0;
        uint8_t *out = NULL;
        int got = 0;
        while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
            got++;
            pion_ffmpeg_free(out);
        }
        EQ(n, 0);
        CHECK(got >= 6);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }

    // 3. Unknown / empty / overlong / weird decoder names -> NO_CODEC upfront on Reader AND Remuxer (even on stream copy).
    SAYS(closed(open_path(avi, "|0|v|no_such_decoder_xyz")), PION_FFMPEG_E_NO_CODEC, "no decoder", "no_such_decoder_xyz");
    SAYS(closed(open_path(avi, "|0|v|")), PION_FFMPEG_E_NO_CODEC, "no decoder", "");
    SAYS(closed(open_path(avi, "|0|v|bad\tname!")), PION_FFMPEG_E_NO_CODEC, "no decoder", "");
    {
        char long_spec[400];
        memset(long_spec, 'x', sizeof(long_spec) - 1);
        long_spec[sizeof(long_spec) - 1] = 0;
        char buf[420];
        snprintf(buf, sizeof(buf), "|0|v|%s", long_spec);
        SAYS(closed(open_path(avi, buf)), PION_FFMPEG_E_NO_CODEC, "no decoder", "");
    }
    {
        int64_t h = remuxer(out_mkv, PION_FFMPEG_COPY_ALL);
        CHECK(h > 0);
        SAYS(remux_says(h, "|0|v|no_such_decoder_xyz"), PION_FFMPEG_E_NO_CODEC, "no decoder", "no_such_decoder_xyz");
        EQ(pion_ffmpeg_remux_close(h), 0);
    }

    // 4. Invalid specifier -> BAD_ARG; unmatched specifier -> NO_STREAM; media-type mismatch -> BAD_ARG.
    EQ(closed(open_path(avi, "|0|z:0|mpeg2video")), PION_FFMPEG_E_BAD_ARG);
    SAYS(closed(open_path(avi, "|0|a|aac")), PION_FFMPEG_E_NO_STREAM, "no stream", "aac");
    SAYS(closed(open_path(avi, "|0|v:1|mpeg2video")), PION_FFMPEG_E_NO_STREAM, "no stream", "mpeg2video");
    SAYS(closed(open_path(avi, "|0|v|aac")), PION_FFMPEG_E_BAD_ARG, "aac", "audio");

    // 5. Wrong same-type decoder (mjpeg on mpeg2video) -> error message names BOTH file codec and requested decoder.
    {
        int64_t r = open_path(avi, "|0|v|mjpeg");
        if (r < 0) {
            SAYS((int32_t)r, (int32_t)r, "mjpeg", "mpeg2video");
        } else {
            int64_t info[9] = {0}, n = 0;
            uint8_t *out = NULL;
            while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
                pion_ffmpeg_free(out);
            }
            CHECK(n < 0);
            SAYS((int32_t)n, (int32_t)n, "mjpeg", "mpeg2video");
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
    }

    // 6. Transcoder decodes mislabeled AVI when Input.decoders specifies mpeg2video.
    {
        words_t w_in = words("|0|v|mpeg2video");
        int64_t t = pion_ffmpeg_transcode_open(1);
        CHECK(t > 0);
        EQ(pion_ffmpeg_transcode_input(t, bad_avi, (int64_t)strlen(bad_avi), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, w_in.text,
                                       w_in.len),
           0);
        const int64_t ocfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 500000, 1};
        const char onames[] = "matroska\0\0mpeg4\0\0";
        const char omaps[] = "\0";
        const int64_t ocells[2] = {0, 0};
        EQ(pion_ffmpeg_transcode_output(NULL, t, tc_out, (int64_t)strlen(tc_out), 0, onames, (int64_t)sizeof(onames), ocfg, omaps,
                                        (int64_t)sizeof(omaps), "", 0, ocells, NULL, 0, 0),
           0);
        EQ(pion_ffmpeg_transcode_start(t, "", 1, 0), 0);
        int64_t tinfo[4] = {0};
        int32_t st = 1;
        while (st == 1) {
            st = pion_ffmpeg_transcode_step(t, 1000, tinfo);
        }
        EQ(st, 0);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        int64_t r = open_path(tc_out, "");
        CHECK(r > 0);
        int64_t info[9] = {0}, n = 0;
        uint8_t *out = NULL;
        int got = 0;
        while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
            got++;
            pion_ffmpeg_free(out);
        }
        EQ(n, 0);
        CHECK(got >= 6);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }

    // 4b) Transcoder with wrong-codec decoder override must propagate "(the file says ...)" across read_thread.
    if (avcodec_find_decoder_by_name("mjpeg") != NULL) {
        char tc_bad[512];
        at(tc_bad, "dec_tc_bad.mkv");
        words_t w_in = words("|0|v|mjpeg");
        int64_t t = pion_ffmpeg_transcode_open(1);
        CHECK(t > 0);
        EQ(pion_ffmpeg_transcode_input(t, avi, (int64_t)strlen(avi), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, w_in.text, w_in.len), 0);
        const int64_t ocfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 500000, 1};
        const char onames[] = "matroska\0\0mpeg4\0\0";
        const char omaps[] = "\0";
        const int64_t ocells[2] = {0, 0};
        EQ(pion_ffmpeg_transcode_output(NULL, t, tc_bad, (int64_t)strlen(tc_bad), 0, onames, (int64_t)sizeof(onames), ocfg, omaps,
                                        (int64_t)sizeof(omaps), "", 0, ocells, NULL, 0, 0),
           0);
        EQ(pion_ffmpeg_transcode_start(t, "", 1, 0), 0);
        int64_t tinfo[4] = {0};
        int32_t st = 1;
        while (st == 1) {
            st = pion_ffmpeg_transcode_step(t, 1000, tinfo);
        }
        CHECK(st < 0);
        SAYS(st, st, "mjpeg", "mpeg2video");
        EQ(pion_ffmpeg_transcode_close(t), 0);
        unlink(tc_bad);
    }

    // 5) Matroska bitmap subtitle with decoder override: rewind_input on seek must re-apply input decoders
    // so a second seek does not fail with EINVAL when reopening the bitmap decoder.
    if (avcodec_find_decoder_by_name("dvdsub") != NULL) {
        char sub_mkv[512];
        at(sub_mkv, "dec_sub.mkv");
        AVFormatContext *in_v = NULL, *of = NULL;
        EQ(avformat_open_input(&in_v, avi, NULL, NULL), 0);
        CHECK(avformat_find_stream_info(in_v, NULL) >= 0);
        EQ(avformat_alloc_output_context2(&of, NULL, "matroska", sub_mkv), 0);
        CHECK(of != NULL);
        AVStream *vst = avformat_new_stream(of, NULL);
        CHECK(vst != NULL);
        EQ(avcodec_parameters_copy(vst->codecpar, in_v->streams[0]->codecpar), 0);
        vst->codecpar->codec_tag = 0;
        AVStream *sst = avformat_new_stream(of, NULL);
        CHECK(sst != NULL);
        sst->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
        sst->codecpar->codec_id = AV_CODEC_ID_HDMV_PGS_SUBTITLE;
        sst->codecpar->width = 320;
        sst->codecpar->height = 180;
        sst->time_base = (AVRational){1, 1000};
        EQ(avio_open(&of->pb, sub_mkv, AVIO_FLAG_WRITE), 0);
        EQ(avformat_write_header(of, NULL), 0);
        AVPacket *sp = av_packet_alloc();
        CHECK(sp != NULL);
        while (av_read_frame(in_v, sp) >= 0) {
            if (sp->stream_index == 0) {
                if (sp->pts == AV_NOPTS_VALUE) {
                    sp->pts = sp->dts;
                }
                av_packet_rescale_ts(sp, in_v->streams[0]->time_base, vst->time_base);
                sp->pos = -1;
                EQ(av_write_frame(of, sp), 0);
            }
            av_packet_unref(sp);
        }
        av_packet_free(&sp);
        EQ(av_write_trailer(of), 0);
        avio_closep(&of->pb);
        avformat_free_context(of);
        avformat_close_input(&in_v);

        int64_t r = pion_ffmpeg_reader_open(sub_mkv, (int64_t)strlen(sub_mkv), say_input(0, 0, "|0|s|dvdsub"));
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_bitmaps(r, 1, 0), 0);
        EQ(pion_ffmpeg_reader_seek(r, 100000), 0);
        EQ(pion_ffmpeg_reader_seek(r, 200000), 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        unlink(sub_mkv);
    }

    unlink(avi);
    unlink(bad_avi);
    unlink(out_mkv);
    unlink(tc_out);
    printf("ok input decoders\n");
}

static void test_input(void) {
    static const test_t all[] = {
#if defined(__linux__)
        {test_input_full, "input full", ONE_THREAD},
#endif
        {test_input_listed, "input listed", ONE_THREAD},
        {test_input_devices, "input devices", ONE_THREAD},
        {test_input_words, "input words", 0},
        {test_input_raw, "input raw", 0},
        {test_input_options, "input options", ONE_THREAD},
        {test_input_copied, "input copied", ONE_THREAD},
        {test_input_pictures, "input pictures", ONE_THREAD},
        {test_input_pieces, "input pieces", ONE_THREAD},
        {test_input_decoders, "input decoders", 0},
    };
    run_tests(all, (int)(sizeof(all) / sizeof(all[0])), NULL);
}
