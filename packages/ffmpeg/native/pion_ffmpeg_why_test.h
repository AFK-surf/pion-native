// What went wrong, in the words of `strerror`, since nothing is printed by itself. Part of pion_ffmpeg_test.c.

static void why_has(int64_t rc, int64_t want, const char *words, int line) {
    char said[512];
    pion_ffmpeg_strerror((int32_t)rc, said, sizeof(said));
    if (rc != want || strstr(said, words) == NULL) {
        fprintf(stderr, "line %d: %lld (%s), want %lld with '%s'\n", line, (long long)rc, said, (long long)want, words);
        exit(1);
    }
}
#define WHY_HAS(rc, want, words) why_has(rc, want, words, __LINE__)

// Audio interleaved ahead of video in ASF can put the last timestamp of a packet before its first. FFmpeg then aborts.
static void test_asf_preload(void) {
    if (av_guess_format("asf", NULL, NULL) == NULL) {
        printf("skipped: ASF, not in this build\n");
        return;
    }
    char path[512], to[512], both[2300];
    static const char ahead[] = "audio_preload=2000000";
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] =
        {1, W, H, FPS, 1, 300000, 1, 0, 0, 1, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    FILE *f = fopen(at(path, "stay.wmv"), "wb");
    CHECK(f != NULL && fputs("stay", f) >= 0 && fclose(f) == 0);
    WHY_HAS(writer(path, NAMES("\0audio_preload=2000000\0wmv2\0\0\0wmav2\0"), cfg), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
    if (av_guess_format("asf_stream", NULL, NULL) != NULL) {
        WHY_HAS(writer(NULL, NAMES("asf_stream\0audio_preload=500+500\0wmv2\0\0\0wmav2\0"), cfg), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
    }
    if (av_guess_format("segment", NULL, NULL) != NULL) {
        WHY_HAS(writer(at(to, "%03d.wmv"), NAMES("segment\0audio_preload=1\0wmv2\0\0\0wmav2\0"), cfg), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
        WHY_HAS(writer(at(to, "%03d.bin"), NAMES("segment\0segment_format=asf\nsegment_format_options=audio_preload=5\nreset_timestamps=1\0wmv2\0\0\0wmav2\0"),
                       cfg), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
    }
    if (av_guess_format("ssegment", NULL, NULL) != NULL) {
        WHY_HAS(writer(at(to, "%03d.wma"), NAMES("ssegment\0audio_preload=2000000\0wmv2\0\0\0wmav2\0"), cfg), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
    }
    int64_t h = remuxer(path, PION_FFMPEG_COPY_ALL);
    WHY_HAS(pion_ffmpeg_remux_options(h, ahead, sizeof(ahead) - 1), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
    EQ(pion_ffmpeg_remux_close(h), 0);
    h = pion_ffmpeg_transcode_open(1);
    CHECK(h > 0);
    WHY_HAS(tc_output(h, &(tc_out_t){.path = path, .options = ahead, .video = "wmv2", .audio = "wmav2"}), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
    EQ(pion_ffmpeg_transcode_close(h), 0);
    int64_t len = 0;
    uint8_t *bytes = slurp(path, &len);
    CHECK(len == 4 && memcmp(bytes, "stay", 4) == 0);
    free(bytes);
    if (av_guess_format("tee", NULL, NULL) != NULL) {
        // The name of the test directory contains a backslash. Give tee two, as in its own list of outputs.
        char *first = NULL, *last = NULL;
        CHECK(av_escape(&first, at(to, "first.mkv"), "|", AV_ESCAPE_MODE_BACKSLASH, 0) >= 0);
        CHECK(av_escape(&last, path, "|", AV_ESCAPE_MODE_BACKSLASH, 0) >= 0);
        snprintf(both, sizeof(both), "%s|[f=asf:audio_preload=1]%s", first, last);
        WHY_HAS(writer(both, NAMES("tee\0\0wmv2\0\0\0wmav2\0"), cfg), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
        snprintf(both, sizeof(both), "%s|[f=asf]%s", first, last);
        WHY_HAS(writer(both, NAMES("tee\0audio_preload=1\0wmv2\0\0\0wmav2\0"), cfg), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
        WHY_HAS(pion_ffmpeg_writer_open_url(both, (int64_t)strlen(both), NAMES("file\0audio_preload=2000000\n"), 5000, 0,
                                             NAMES("tee\0\0wmv2\0\0\0wmav2\0"), cfg, NULL, 0, (int64_t[2]){0}, NULL, 0),
                PION_FFMPEG_E_BAD_OPTION, "audio_preload");
        if (av_guess_format("segment", NULL, NULL) != NULL) {
            snprintf(both, sizeof(both), "%s|[f=segment:segment_format=asf:reset_timestamps=1:segment_format_options=audio_preload=2000000]%s%%03d", first, last);
            WHY_HAS(writer(both, NAMES("tee\0\0wmv2\0\0\0wmav2\0"), cfg), PION_FFMPEG_E_BAD_OPTION, "audio_preload");
        }
        CHECK(access(to, F_OK) != 0);
        int64_t size = 0;
        uint8_t *after = slurp(path, &size);
        CHECK(size == 4 && memcmp(after, "stay", 4) == 0);
        free(after);
        if (avcodec_find_encoder_by_name("wmv2") != NULL && avcodec_find_encoder_by_name("wmav2") != NULL) {
            snprintf(both, sizeof(both), "%s|[f=asf:audio_preload=0]%s", first, last);
            make_frames(both, NAMES("tee\0\0wmv2\0\0\0wmav2\0"), 300000, 12);
            for (int i = 0; i < 2; i++) {
                heard_t got = sounds_again(i == 0 ? to : path, 1, 0, 0);
                CHECK(got.shown == 12 && got.bytes >= RATE * 4 / 3);
            }
            EQ(remove(to), 0);
        }
        av_free(last);
        av_free(first);
    }
    EQ(remove(path), 0);
    // The same option works in Matroska, and zero leaves ASF alone.
    make_frames(at(to, "early.mkv"), NAMES("\0audio_preload=2000000\0mpeg4\0\0\0" AAC), 300000, 12);
    heard_t heard = sounds_again(to, 1, 0, 0);
    CHECK(heard.shown == 12 && heard.bytes >= RATE * 4 / 3);
    EQ(remove(to), 0);
    if (av_guess_format("segment", NULL, NULL) != NULL) {
        // An explicit choice of container overrides the suffix.
        make_frames(at(to, "early%02d.wmv"), NAMES("segment\0segment_format=matroska\naudio_preload=2000000\0mpeg4\0\0\0" AAC), 300000, 12);
        heard = sounds_again(at(to, "early00.wmv"), 1, 0, 0);
        CHECK(heard.shown == 12 && heard.bytes >= RATE * 4 / 3);
        EQ(remove(to), 0);
    }
    if (avcodec_find_encoder_by_name("wmv2") != NULL && avcodec_find_encoder_by_name("wmav2") != NULL) {
        make_frames(path, NAMES("\0audio_preload=0\0wmv2\0\0\0wmav2\0"), 300000, 12);
        heard = sounds_again(path, 1, 0, 0);
        CHECK(heard.shown == 12 && heard.bytes >= RATE * 4 / 3);
        EQ(remove(path), 0);
    }
}

static void test_why(void) {
    char path[512], other[512], said[512];
    make(at(path, "y.mp4"), NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0g=12\n\0" AAC), 0);
    if (getenv("PION_FFMPEG_TEST_LOG") == NULL) {
        EQ(av_log_get_level(), AV_LOG_QUIET);
    }
    // Filters: what is ours to say, and what FFmpeg says.
    WHY_HAS(graph1("nothing_like_it"), PION_FFMPEG_E_NO_FILTER, "'nothing_like_it'");
    WHY_HAS(graph1("null,movie=/etc/passwd"), PION_FFMPEG_E_FILTER_REFUSED, "filter movie");
    WHY_HAS(graph1("negate=no_such=1"), PION_FFMPEG_E_FILTER_OPTION, "negate has no option 'no_such'");
    WHY_HAS(graph1("metadata=print:file=/tmp/x"), PION_FFMPEG_E_FILTER_REFUSED, "option file of the filter metadata");
    WHY_HAS(graph1("lut3d=file=/none"), PION_FFMPEG_E_FILTER_REFUSED, "filter lut3d reads files, and `files` lists none");
    WHY_HAS(with_file("lut3d=file=/none", path), PION_FFMPEG_E_FILTER_REFUSED, "names '/none', which `files` does not list");
    WHY_HAS(with_file("lut3d=C:/a.cube", path), PION_FFMPEG_E_FILTER_REFUSED, "names 'C', which `files` does not list (`filter_path`");
    WHY_HAS(with_file("lut3d=.", "."), PION_FFMPEG_E_FILTER_REFUSED, "names '.', which is a folder");
    WHY_HAS(with_file("null", "none.cube"), AVERROR(ENOENT), "`files` lists 'none.cube', here '");
    WHY_HAS(with_file("null", at(other, "none.cube")), AVERROR(ENOENT), "none.cube', which is not there");
#if !defined(_WIN32)
    WHY_HAS(with_file("null", at(other, "y.mp4/in_a_file")), AVERROR(ENOTDIR), "in_a_file', which cannot be used: ");
    CHECK(getcwd(said, sizeof(said)) != NULL && chdir("/") == 0);
    WHY_HAS(with_file("null", "none.cube"), AVERROR(ENOENT), "here '/none.cube', which is not there");
    CHECK(chdir(said) == 0);
#endif
    WHY_HAS(graph1("[in][b]overlay,split[b][out]"), PION_FFMPEG_E_BAD_GRAPH, "loop");
    WHY_HAS(graph1("scale=w=nonsense"), AVERROR(EINVAL), "nonsense");
    WHY_HAS(graph1("crop=6400:10"), AVERROR(EINVAL), "crop: ");
    int64_t f = graph1("negate,hflip,hflip@b");
    CHECK(f > 0);
    WHY_HAS(command(f, "none", "enable", "1"), PION_FFMPEG_E_COMMAND_TARGET, "no filter of the graph is 'none'");
    WHY_HAS(command(f, "hflip", "enable", "1"), PION_FFMPEG_E_COMMAND_TARGET, "more than one");
    EQ(command(f, "negate", "enable", "1"), 0);
    pion_ffmpeg_strerror(PION_FFMPEG_E_COMMAND_TARGET, said, sizeof(said)); // of the call before the last one
    CHECK(strstr(said, "'") == NULL);
    EQ(pion_ffmpeg_filter_close(f), 0);
    // Not cut within a character, and what is none is replaced.
    char longer[400] = "";
    for (int i = 0; i < 90; i++) {
        strcat(longer, i % 2 != 0 ? "\xE4\xB8\xAD" : "\xC3\xA9");
    }
    char text[512];
    snprintf(text, sizeof(text), "scale=w=x%s", longer);
    int64_t rc = graph1(text);
    CHECK(rc < 0);
    pion_ffmpeg_strerror((int32_t)rc, said, sizeof(said));
    int32_t c = 0;
    for (const uint8_t *p = (const uint8_t *)said, *end = p + strlen(said); p < end;) {
        CHECK(av_utf8_decode(&c, &p, end, 0) >= 0);
    }
    // Encoders, containers and inputs.
    int64_t w[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 0, 1};
    at(other, "y2.mp4");
    WHY_HAS(writer(other, NAMES("\0\0mpeg4\0\0no_such_option=1"), w), PION_FFMPEG_E_BAD_OPTION, "mpeg4 has no option 'no_such_option'");
    WHY_HAS(writer(other, NAMES("\0no_such=1\0mpeg4\0\0"), w), PION_FFMPEG_E_BAD_OPTION, "mp4 has no option 'no_such'");
    WHY_HAS(writer(other, NAMES("\0\0mpeg4\0\0g=many"), w), AVERROR(EINVAL), "many");
    // A container that this build cannot write, by its name and by the ending of a file: of the writer, a copy, the transcoder.
    at(other, "y2.of_another_build");
    for (int k = 0; k < 2; k++) {
        int64_t t = pion_ffmpeg_transcode_open(1);
        CHECK(t > 0);
        const char *format = k == 0 ? "of_another_build" : "", *lacks = k == 0 ? "no container 'of_another_build'" : "with that ending";
        EQ(k == 0 ? writer(other, NAMES("of_another_build\0\0mpeg4\0\0"), w) : writer(other, NAMES("\0\0mpeg4\0\0"), w), AVERROR(EINVAL));
        lacks_here(AVERROR(EINVAL), lacks, "none");
        EQ(pion_ffmpeg_remux_open(other, (int64_t)strlen(other), format, (int64_t)strlen(format), PION_FFMPEG_COPY_ALL, NULL, 0, 0), AVERROR(EINVAL));
        lacks_here(AVERROR(EINVAL), lacks, "none");
        EQ(tc_output(t, &(tc_out_t){.path = other, .format = format, .video = "mpeg4"}), AVERROR(EINVAL));
        lacks_here(AVERROR(EINVAL), lacks, "none");
        EQ(pion_ffmpeg_transcode_close(t), 0);
    }
    at(other, "y2.mp4");
    int64_t len = 0;
    make(other, NAMES("mp4\0\0mpeg4\0\0g=12\n\0" AAC), 0);
    uint8_t *data = slurp(other, &len);
    put_file(other, data, len / 2); // its index was at the end
    int64_t bad = open_path(path, "|0|v|mjpeg"), of[9]; // one of the same code that is remembered longer
    uint8_t *none = NULL;
    WHY_HAS(bad > 0 ? pion_ffmpeg_reader_next(bad, &none, of) : bad, AVERROR_INVALIDDATA, "decoder 'mjpeg' failed");
    if (bad > 0) {
        EQ(pion_ffmpeg_reader_close(bad), 0);
    }
    WHY_HAS(reader(other, 1, 1), AVERROR_INVALIDDATA, "moov atom not found");
    int64_t r = reader(path, 1, 1); // both are forgotten by then
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    pion_ffmpeg_strerror(AVERROR_INVALIDDATA, said, sizeof(said));
    CHECK(strstr(said, "moov") == NULL && strstr(said, "mjpeg") == NULL);
    free(data);
    // A `bsf_says` message (e.g. display matrix BAD_ARG) must not shadow a newer `why_says` of the same code, and vice versa.
#if defined(PION_FFMPEG_TESTING)
    {
        extern void pion_ffmpeg_test_kf_ignore(int on);
        pion_ffmpeg_test_kf_ignore(1);
        void *xw = pion_ffmpeg_extras_new();
        CHECK(xw != NULL);
        EQ(pion_ffmpeg_extras_keyframes(xw, PION_FFMPEG_KF_EVERY, 1000000, NULL, 0), 0);
        const char wnames[] = "mp4\0\0mpeg4\0\0g=250\nsc_threshold=1000000000\n";
        int64_t wcfg[PION_FFMPEG_WCFG_CELLS] = {1, 128, 96, 25, 1, 0, 1, 0, 0, 0};
        static const int64_t wcells[PION_FFMPEG_MCFG_CELLS];
        int64_t wh = pion_ffmpeg_writer_open_with(xw, other, (int64_t)strlen(other), NULL, 0, 0, 0, wnames, (int64_t)sizeof(wnames),
                                                  wcfg, NULL, 0, wcells, NULL, 0);
        CHECK(wh > 0);
        // 1) `bsf_says(BAD_ARG)` then `why_says(BAD_ARG)` must return the newer `why_says` message.
        void *x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_display(x, 45, -1), PION_FFMPEG_E_BAD_ARG);
        pion_ffmpeg_extras_free(x);
        uint8_t *rgba = calloc(128u * 96u * 4u, 1);
        CHECK(rgba != NULL);
        int32_t wr = 0;
        for (int i = 0; i < 75 && wr >= 0; i++) {
            wr = pion_ffmpeg_writer_video(wh, rgba, 128 * 96 * 4, -1);
        }
        if (wr >= 0) {
            wr = pion_ffmpeg_writer_finish(wh);
        }
        pion_ffmpeg_test_kf_ignore(0);
        EQ(wr, PION_FFMPEG_E_BAD_ARG);
        pion_ffmpeg_strerror(wr, said, sizeof(said));
        CHECK(strstr(said, "mpeg4") != NULL && strstr(said, "1.000s") != NULL);
        // 2) `why_says(BAD_ARG)` then `bsf_says(BAD_ARG)` must return the newer `bsf_says` message.
        x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_display(x, 45, -1), PION_FFMPEG_E_BAD_ARG);
        pion_ffmpeg_extras_free(x);
        pion_ffmpeg_strerror(PION_FFMPEG_E_BAD_ARG, said, sizeof(said));
        CHECK(strstr(said, "rotation") != NULL && strstr(said, "45") != NULL);
        // 3) The next call forgets the newer one, and the older one must not come back for it.
        xw = pion_ffmpeg_extras_new();
        CHECK(xw != NULL);
        EQ(pion_ffmpeg_extras_keyframes(xw, PION_FFMPEG_KF_SOURCE, 0, NULL, 0), 0);
        WHY_HAS(pion_ffmpeg_writer_open_with(xw, other, (int64_t)strlen(other), NULL, 0, 0, 0, wnames, (int64_t)sizeof(wnames), wcfg, NULL,
                                             0, wcells, NULL, 0),
                PION_FFMPEG_E_BAD_ARG, "Keyframes::Source");
        EQ(pion_ffmpeg_writer_finish(wh), PION_FFMPEG_E_STATE);
        pion_ffmpeg_strerror(PION_FFMPEG_E_BAD_ARG, said, sizeof(said));
        CHECK(strstr(said, "Keyframes") == NULL && strstr(said, "rotation") == NULL);
        EQ(pion_ffmpeg_writer_close(wh), 0);
        free(rgba);
        unlink(other);
    }
#endif
    // One of another code leaves the words of an older `bsf_says` alone: `message()` promises those until a newer such error.
    EQ(only_filters("v", "nope"), PION_FFMPEG_E_BSF_REFUSED);
    WHY_HAS(graph1("crop=6400:10"), AVERROR(EINVAL), "crop: ");
    WHY_HAS(PION_FFMPEG_E_BSF_REFUSED, PION_FFMPEG_E_BSF_REFUSED, "'nope'");
    // The transcoder builds its graphs in another thread and must leave unrelated `t_bsf` words alone.
    int64_t h = pion_ffmpeg_transcode_open(1), info[4];
    tc_out_t o = {.path = other, .video = "mpeg4", .maps = {"0:v"}, .vf = "crop=6400:10"};
    CHECK(h > 0);
    EQ(tc_output(h, &o), 0);
    EQ(tc_input(h, path, 0, 0), 0);
    EQ(tc_start(h, ""), 0);
    int32_t st = tc_steps(h, info);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    WHY_HAS(st, AVERROR(EINVAL), "crop: ");
    WHY_HAS(PION_FFMPEG_E_BSF_REFUSED, PION_FFMPEG_E_BSF_REFUSED, "'nope'");
    // A succeeding transcode must also leave the caller thread's remembered `t_bsf` words intact.
    h = pion_ffmpeg_transcode_open(1);
    tc_out_t ok = {.path = other, .video = "mpeg4", .maps = {"0:v"}};
    CHECK(h > 0);
    EQ(tc_output(h, &ok), 0);
    EQ(tc_input(h, path, 0, 0), 0);
    EQ(tc_start(h, ""), 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    WHY_HAS(PION_FFMPEG_E_BSF_REFUSED, PION_FFMPEG_E_BSF_REFUSED, "'nope'");
    tc_settle();
    unlink(path);
    unlink(other);
    printf("ok why\n");
}

#if defined(_WIN32)
static void test_why_broken(void) { printf("skipped: what is printed\n"); }
#else
// How many lines `to_do` makes FFmpeg print at `level`, or by itself with 0.
static int why_lines(const char *film, int level, int copies, int64_t want) {
    char path[512], out[512];
    at(path, "y.log");
    fflush(stderr);
    int before = dup(2), fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(before >= 0 && fd >= 0 && dup2(fd, 2) == 2);
    if (level != 0) {
        pion_ffmpeg_set_log_level(level);
    }
    int64_t rc = 0;
    static took_t some;
    if (copies) {
        int64_t actual = 0, h = remuxer(at(out, "y-out.mkv"), PION_FFMPEG_COPY_ALL);
        rc = add(h, film, 0, PION_FFMPEG_UNKNOWN, &actual);
        rc = rc == 0 ? run(h) : rc;
        pion_ffmpeg_remux_close(h);
    } else {
        int64_t r = reader(film, 1, 1);
        rc = cut_read(r, &some);
        pion_ffmpeg_reader_close(r);
    }
    if (level != 0) {
        pion_ffmpeg_set_log_level(-8);
    }
    dup2(before, 2);
    close(before);
    close(fd);
    EQ(rc, want);
    int64_t len = 0;
    uint8_t *said = slurp(path, &len);
    int n = 0;
    for (int64_t i = 0; i < len; i++) {
        n += said[i] == '\n';
    }
    free(said);
    unlink(path);
    unlink(out);
    return n;
}

// Of an MP4 that breaks off, the packets behind the end are not asked for one by one, and nothing is printed.
static void test_why_broken(void) {
    char film[512], broken[512];
    at(broken, "y-cut.mp4");
    make(at(film, "y.mp4"), NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0g=12\n\0" AAC), 0);
    int64_t len = 0;
    uint8_t *data = slurp(film, &len);
    put_file(broken, data, len * 55 / 100);
    int missing = cut_whole(film) - cut_whole(broken);
    for (int copies = 0; copies < 2; copies++) {
        if (getenv("PION_FFMPEG_TEST_LOG") == NULL) {
            EQ(why_lines(broken, 0, copies, PION_FFMPEG_E_INPUT_CUT), 0);
        }
        int n = why_lines(broken, 16, copies, PION_FFMPEG_E_INPUT_CUT);
        printf("    %s: %d lines of %d packets that are missing\n", copies ? "copied" : "read", n, missing);
        CHECK(missing > 40 && n > 0 && n <= 12);
    }
    free(data);
    unlink(film);
    unlink(broken);
    printf("ok why broken\n");
}
#endif
