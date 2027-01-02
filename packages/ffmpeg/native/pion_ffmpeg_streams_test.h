// Tests of `pion_ffmpeg_streams.h`. A part of `pion_ffmpeg_test.c`, included once, behind its helpers.

static int says_last(int32_t code, const char *word) { // of the error this thread had last
    char text[512];
    pion_ffmpeg_strerror(code, text, sizeof(text));
    return strstr(text, word) != NULL;
}

// ---------------------------------------------------------------------------------------------
// Dispositions
// ---------------------------------------------------------------------------------------------

#if defined(PION_FFMPEG_TESTING)
int32_t pion_ffmpeg_test_marks_held(const char *format, int32_t type, int32_t *apart);

// Streams of `type` in a file FFmpeg itself writes, all but the first marked with `marks`; what is read of the last one, or
// -1 when the container does not take the codec.
static int marks_back(const char *format, enum AVMediaType type, enum AVCodecID codec, int marks) {
    static const uint8_t aac[] = {0x12, 0x10}, opus[] = "OpusHead\1\2\0\0\x80\xbb\0\0\0\0", dvb[] = {0, 1, 0, 1, 0x10},
                         bytes[1024] = {0, 4, 't', 'e', 'x', 't'};
    char path[512];
    at(path, "marks.bin");
    AVFormatContext *out = NULL, *in = NULL;
    CHECK(avformat_alloc_output_context2(&out, NULL, format, path) >= 0);
    int webm = strcmp(format, "webm") == 0;
    for (int i = 0; i < 3; i++) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL);
        AVCodecParameters *par = st->codecpar;
        par->codec_type = i == 0 ? AVMEDIA_TYPE_VIDEO : type;
        par->codec_id = i == 0 ? webm ? AV_CODEC_ID_VP8 : AV_CODEC_ID_MPEG4 : codec;
        st->time_base = (AVRational){1, 90000};
        if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
            par->width = par->height = 64;
        } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
            par->sample_rate = 48000;
            par->frame_size = 1024;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 24, 100)
            av_channel_layout_default(&par->ch_layout, 2);
#else
            par->channels = 2;
            par->channel_layout = AV_CH_LAYOUT_STEREO;
#endif
        }
        const uint8_t *extra = codec == AV_CODEC_ID_AAC ? aac : codec == AV_CODEC_ID_OPUS ? opus : codec == AV_CODEC_ID_DVB_SUBTITLE ? dvb : NULL;
        int size = codec == AV_CODEC_ID_AAC ? 2 : codec == AV_CODEC_ID_OPUS ? 19 : 5;
        if (i > 0 && extra != NULL) {
            par->extradata = av_mallocz(64);
            CHECK(par->extradata != NULL);
            memcpy(par->extradata, extra, (size_t)size);
            par->extradata_size = size;
        }
        st->disposition = i == 2 ? marks : 0;
    }
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0);
    int rc = avformat_write_header(out, NULL), got = -1;
    for (int i = 0; rc >= 0 && i < 9; i++) {
        CHECK(av_new_packet(pkt, 256) >= 0);
        memcpy(pkt->data, bytes, 256);
        pkt->stream_index = i % 3;
        pkt->pts = pkt->dts = av_rescale_q(i / 3 * 3600, (AVRational){1, 90000}, out->streams[i % 3]->time_base);
        pkt->duration = av_rescale_q(1800, (AVRational){1, 90000}, out->streams[i % 3]->time_base);
        pkt->flags = AV_PKT_FLAG_KEY;
        rc = av_interleaved_write_frame(out, pkt);
    }
    int done = rc >= 0 && av_write_trailer(out) >= 0;
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
    if (done && avformat_open_input(&in, path, NULL, NULL) >= 0) {
        for (unsigned i = 0; i < in->nb_streams; i++) {
            got = in->streams[i]->codecpar->codec_type == type ? in->streams[i]->disposition : got;
        }
        avformat_close_input(&in);
    }
    CHECK(unlink(path) == 0);
    return got;
}

// Every disposition and every two in every kind of stream, through FFmpeg alone, against the table that says what a container keeps.
static void test_marks_table(void) {
    static const struct {
        const char *format;
        enum AVMediaType type;
        enum AVCodecID codec;
    } in[] = {
        {"matroska", AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_MPEG2VIDEO},
        {"matroska", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AAC},
        {"matroska", AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_SUBRIP},
        {"matroska", AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_WEBVTT},
        {"webm", AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_VP8},
        {"webm", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_OPUS},
        {"webm", AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_WEBVTT},
        {"mp4", AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_MPEG2VIDEO},
        {"mp4", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AAC},
        {"mp4", AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_MOV_TEXT},
        {"mov", AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_MPEG2VIDEO},
        {"mov", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AAC},
        {"mov", AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_MOV_TEXT},
        {"ipod", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AAC},
        {"3gp", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AAC},
        {"3g2", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AAC},
        {"mpegts", AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_MPEG2VIDEO},
        {"mpegts", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AAC},
        {"mpegts", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AC3},
        {"mpegts", AVMEDIA_TYPE_SUBTITLE, AV_CODEC_ID_DVB_SUBTITLE},
        {"nut", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_MP2},
        {"nut", AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_MPEG2VIDEO},
        {"avi", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_MP2},
        {"asf", AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_MP2},
    };
    int bad = 0, tried = 0;
    for (size_t k = 0; k < sizeof(in) / sizeof(in[0]); k++) {
        if (!takes(PLAIN, (int)k, 5)) {
            continue;
        }
        if (av_guess_format(in[k].format, NULL, NULL) == NULL) {
            printf("skipped %s: this FFmpeg cannot write it\n", in[k].format);
            continue;
        }
        int plain = marks_back(in[k].format, in[k].type, in[k].codec, 0), kept = 0;
        if (plain < 0) {
            printf("skipped %s in %s\n", avcodec_get_name(in[k].codec), in[k].format);
            continue;
        }
        for (int bit = 0; bit < 31; bit++) {
            if (av_disposition_to_string(1 << bit) != NULL && (1 << bit & AV_DISPOSITION_ATTACHED_PIC) == 0) {
                int got = marks_back(in[k].format, in[k].type, in[k].codec, 1 << bit);
                kept |= got > 0 ? got & ~plain & 1 << bit : 0;
            }
        }
        tried++;
        int32_t apart, want = pion_ffmpeg_test_marks_held(in[k].format, in[k].type, &apart);
        // The file has it, but the demuxer of FFmpeg 5.1 looks for it in other subtitles only.
        int unread = LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(60, 16, 100) && in[k].codec == AV_CODEC_ID_WEBVTT &&
                             strcmp(in[k].format, "matroska") == 0
                         ? AV_DISPOSITION_DESCRIPTIONS
                         : 0;
        if ((kept | unread) != want) {
            fprintf(stderr, "%s, %s: FFmpeg keeps %x, the table says %x\n", in[k].format, avcodec_get_name(in[k].codec), kept, want);
            bad = 1;
        }
        for (int pair = 0; pair < 31 * 31; pair++) {
            int two = 1 << pair / 31 | 1 << pair % 31;
            if (pair / 31 < pair % 31 && (two & want & ~unread) == two) {
                int got = marks_back(in[k].format, in[k].type, in[k].codec, two);
                if (((got & two) != two) != ((apart & two) == two)) {
                    fprintf(stderr, "%s, %s: of %x FFmpeg keeps %x, the table says %x of %x\n", in[k].format,
                            avcodec_get_name(in[k].codec), two, got, apart, want);
                    bad = 1;
                }
            }
        }
    }
    CHECK(!bad && tried > 0);
    printf("ok what containers keep of dispositions (%d kinds of streams)\n", tried);
}
#else
static void test_marks_table(void) { printf("skipped: what containers keep of dispositions, needs PION_FFMPEG_TESTING\n"); }
#endif

// The names that a reader gives, joined by `+`.
static const char *marks_of(const char *path, int index) {
    static char text[512];
    int64_t r = reader(path, 0, 1);
    CHECK(r > 0);
    uint8_t *out = NULL;
    int64_t n = pion_ffmpeg_reader_marks(r, index, &out);
    CHECK(n >= 0 && n < (int64_t)sizeof(text));
    text[0] = 0;
    for (int64_t i = 0; i < n; i++) {
        text[i] = out[i] != 0 ? (char)out[i] : i + 1 < n ? '+' : 0;
    }
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_reader_marks(r, 99, &out), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return text;
}

static int32_t mark(void *x, const char *spec, const char *marks) {
    return pion_ffmpeg_extras_mark(x, spec, (int64_t)strlen(spec), marks, (int64_t)strlen(marks));
}

static int32_t attach(void *x, const char *name, const char *mime, const void *data, int64_t len) {
    return pion_ffmpeg_extras_attach(x, name, (int64_t)strlen(name), mime, (int64_t)strlen(mime), data, len);
}

// Copies all of `from` with these, which it takes.
static int32_t copy_extras(const char *from, const char *to, void *extras) {
    int64_t actual;
    unlink(to);
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(add(h, from, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    int32_t rc = pion_ffmpeg_remux_extras(h, extras);
    rc = rc == 0 ? run(h) : rc;
    EQ(pion_ffmpeg_remux_close(h), 0);
    return rc;
}

static int32_t copy_marked(const char *from, const char *to, const char *spec, const char *marks) {
    void *x = pion_ffmpeg_extras_new();
    CHECK(x != NULL);
    int32_t rc = mark(x, spec, marks);
    if (rc != 0) {
        pion_ffmpeg_extras_free(x);
        return rc;
    }
    return copy_extras(from, to, x);
}

#define SAME(got, want)                                                                                                \
    do {                                                                                                               \
        const char *g_ = (got), *w_ = (want);                                                                          \
        if (strcmp(g_, w_) != 0) {                                                                                     \
            fprintf(stderr, "%s:%d: '%s', want '%s'\n", __FILE__, __LINE__, g_, w_);                                   \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static void test_marks(void) {
    char from[512], to[512];
    make_tracks(at(from, "tracks.mkv"),
                NAMES("matroska\0\0mpeg4\0\0\0" VIDEO_TAG TRACK_TAGS(AAC, AAC, AAC)), 0);
    at(to, "marked.mkv");
    EQ(copy_marked(from, to, "a:1", "forced+dub"), 0);
    SAME(marks_of(to, 2), "dub+forced");
    void *x = pion_ffmpeg_extras_new(); // the last rule that fits counts, and "2" is a number in the output
    EQ(mark(x, "", "comment"), 0);
    EQ(mark(x, "a", "0"), 0);
    EQ(mark(x, "2", "original+visual_impaired"), 0);
    EQ(copy_extras(from, to, x), 0);
    SAME(marks_of(to, 0), "comment");
    SAME(marks_of(to, 2), "original+visual_impaired");
    char again[512];
    int64_t actual;
    EQ(copy(to, at(again, "marked2.mkv"), 0, PION_FFMPEG_UNKNOWN, &actual), 0); // they come along by themselves
    SAME(marks_of(again, 2), "original+visual_impaired");
    EQ(copy_marked(to, again, "a:1", "+default-original"), 0);
    SAME(marks_of(again, 2), "default+visual_impaired");
    SAME(marks_of(again, 0), "comment");
    EQ(copy_marked(to, again, "a:1", "+dub"), PION_FFMPEG_E_MARK_FORMAT); // it is `original` already: Matroska would keep neither
    CHECK(says_last(PION_FFMPEG_E_MARK_FORMAT, "'dub' and 'original'"));
    EQ(copy_marked(to, again, "a:1", "+dub-original"), 0);
    SAME(marks_of(again, 2), "dub+visual_impaired");
    EQ(copy_marked(to, again, "a:1", "forced"), 0); // without a sign in place of those there are
    SAME(marks_of(again, 2), "forced");
    EQ(copy_marked(to, again, "a:1", "0"), 0);
    SAME(marks_of(again, 2), "");

    EQ(copy_marked(from, to, "a", "loud"), PION_FFMPEG_E_MARK);
    CHECK(says_last(PION_FFMPEG_E_MARK, "'loud'"));
    static const char *const fixed[] = {"attached_pic", "default+timed_thumbnails", "+still_image"};
    for (int i = 0; i < 3; i++) {
        EQ(copy_marked(from, to, "v", fixed[i]), PION_FFMPEG_E_MARK);
        CHECK(says_last(PION_FFMPEG_E_MARK, "cover"));
    }
    static const char *const none[] = {"", "default+", "+", "-", "default++dub", " default",
                                       "a_name_that_is_longer_than_any_that_ffmpeg_has_or_will_have"};
    for (size_t i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
        EQ(copy_marked(from, to, "v", none[i]), PION_FFMPEG_E_MARK);
    }
    EQ(copy_marked(from, to, "x", "default"), PION_FFMPEG_E_MARK_STREAM);
    put_old(to); // what is refused leaves the old file alone
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_extras(h, pion_ffmpeg_extras_new()), PION_FFMPEG_E_STATE); // before any input
    EQ(add(h, from, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    x = pion_ffmpeg_extras_new();
    EQ(mark(x, "a:7", "default"), 0);
    EQ(pion_ffmpeg_remux_extras(h, x), 0);
    x = pion_ffmpeg_extras_new();
    EQ(mark(x, "a", "default"), 0);
    EQ(pion_ffmpeg_remux_extras(h, x), PION_FFMPEG_E_STATE); // once
    EQ(run(h), PION_FFMPEG_E_MARK_STREAM);
    CHECK(says_last(PION_FFMPEG_E_MARK_STREAM, "'a:7'"));
    EQ(pion_ffmpeg_remux_extras(h, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_extras(h, pion_ffmpeg_extras_new()), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_remux_close(h), 0);
    EQ(pion_ffmpeg_remux_extras(h, pion_ffmpeg_extras_new()), PION_FFMPEG_E_BAD_HANDLE);
    EQ(bytes_of_file(to), 3);
    x = pion_ffmpeg_extras_new(); // what was refused is not kept beside what was not
    EQ(mark(x, "a", "loud"), PION_FFMPEG_E_MARK);
    EQ(mark(x, "nobody", "default"), PION_FFMPEG_E_MARK_STREAM);
    EQ(mark(x, "a:1", "comment"), 0);
    EQ(copy_extras(from, to, x), 0);
    SAME(marks_of(to, 2), "comment");

    char mp4[512];
    EQ(copy_marked(from, at(mp4, "marked.mp4"), "a:0", "original"), PION_FFMPEG_E_MARK_FORMAT);
    CHECK(says_last(PION_FFMPEG_E_MARK_FORMAT, "mp4") && says_last(PION_FFMPEG_E_MARK_FORMAT, "'original'"));
    no_trace("marked.mp4");
    EQ(copy_marked(from, mp4, "a:1", "comment"), 0);
    SAME(marks_of(mp4, 2), "comment");
    EQ(copy_marked(from, mp4, "a:1", "hearing_impaired"), 0); // one word of MPEG-4 for both
    SAME(marks_of(mp4, 2), "hearing_impaired+captions");
    EQ(copy_marked(from, mp4, "a:1", "-original"), 0); // not to have what MP4 does not keep is no wish it cannot fulfil
    EQ(copy_marked(from, mp4, "a:1", "+original-original"), 0);

    // A cover is a picture too, but no `v`, also where it comes first: `udta`, which holds it, goes before the tracks.
    char covered[512];
    EQ(described(at(covered, "covered.mp4"), NAMES("mp4\0\0mpeg4\0\0\0" AAC), 0, RED, sizeof(RED)), 0);
    int64_t len, trak = 0, udta = 0;
    uint8_t *data = slurp(covered, &len);
    for (int64_t i = 4; i + 4 <= len; i++) {
        trak = trak == 0 && memcmp(data + i, "trak", 4) == 0 ? i - 4 : trak;
        udta = memcmp(data + i, "udta", 4) == 0 ? i - 4 : udta;
    }
    CHECK(trak > 0 && udta > trak);
    int64_t size = (int64_t)data[udta] << 24 | data[udta + 1] << 16 | data[udta + 2] << 8 | data[udta + 3];
    CHECK(size > (int64_t)sizeof(RED) && udta + size <= len);
    uint8_t *box = malloc((size_t)size);
    CHECK(box != NULL);
    memcpy(box, data + udta, (size_t)size);
    memmove(data + trak + size, data + trak, (size_t)(udta - trak));
    memcpy(data + trak, box, (size_t)size);
    rewrite(covered, data, (size_t)len);
    free(box);
    free(data);
    CHECK(strstr(marks_of(covered, 0), "attached_pic") != NULL);
    EQ(copy_marked(covered, mp4, "v:0", "+comment"), 0);
    int commented = 0;
    for (int i = 0; i < 3; i++) {
        commented += strstr(marks_of(mp4, i), "comment") != NULL;
    }
    EQ(commented, 1);
    EQ(copy_marked(covered, mp4, "v:1", "+comment"), PION_FFMPEG_E_MARK_STREAM);
    h = remuxer(mp4, PION_FFMPEG_COPY_ALL); // too late, though nothing was given before
    EQ(add(h, from, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_extras(h, pion_ffmpeg_extras_new()), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_remux_close(h), 0);
    CHECK(unlink(covered) == 0);

    // A writer.
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 1, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    static uint8_t rgba[W * H * 4];
    static int16_t pcm[PER * 2];
    x = pion_ffmpeg_extras_new();
    EQ(mark(x, "a", "+forced"), 0);
    EQ(attach(x, "a.ttf", "", "font", 4), 0);
    unlink(to);
    static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
    h = pion_ffmpeg_writer_open_with(x, to, (int64_t)strlen(to), NULL, 0, 0, 0, NAMES("\0\0mpeg4\0\0\0" AAC), cfg, NULL, 0, cells, NULL, 0);
    CHECK(h > 0);
    for (int i = 0; i < 5; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(h, rgba, sizeof(rgba), -1), 1);
        EQ(pion_ffmpeg_writer_audio(h, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
    }
    EQ(pion_ffmpeg_writer_finish(h), 0);
    EQ(pion_ffmpeg_writer_close(h), 0);
    CHECK(strstr(marks_of(to, 1), "forced") != NULL);
    x = pion_ffmpeg_extras_new();
    EQ(mark(x, "a", "lyrics"), 0);
    put_old(to);
    EQ(pion_ffmpeg_writer_open_with(x, to, (int64_t)strlen(to), NULL, 0, 0, 0, NAMES("\0\0mpeg4\0\0\0" AAC), cfg, NULL, 0, cells, NULL, 0),
       PION_FFMPEG_E_MARK_FORMAT);
    EQ(bytes_of_file(to), 3);
    CHECK(unlink(to) == 0 && unlink(again) == 0 && unlink(mp4) == 0);
    printf("ok dispositions\n");
}

// ---------------------------------------------------------------------------------------------
// Attachments
// ---------------------------------------------------------------------------------------------

typedef struct note {
    const char *name, *mime, *data;
} note_t;

static void *extras_of(const note_t *files, int n) {
    void *x = pion_ffmpeg_extras_new();
    CHECK(x != NULL);
    for (int i = 0; i < n; i++) {
        EQ(attach(x, files[i].name, files[i].mime, files[i].data, (int64_t)strlen(files[i].data)), 0);
    }
    return x;
}

// These and no others, in this order, behind all other streams.
static void has_files(const char *path, const note_t *files, int n, int line) {
    int64_t r = reader(path, 1, 0), info[4];
    char format[PION_FFMPEG_NAME_CAP];
    CHECK(r > 0);
    int streams = pion_ffmpeg_reader_info(r, info, format);
    int seen = 0;
    for (int i = 0; i < streams; i++) {
        uint8_t *data = NULL;
        int64_t len = pion_ffmpeg_reader_attached(r, i, 1 << 20, &data);
        if (len == PION_FFMPEG_E_NO_STREAM) {
            CHECK(seen == 0);
            continue;
        }
        const note_t *f = &files[seen++];
        if (seen > n || len != (int64_t)strlen(f->data) || memcmp(data, f->data, (size_t)len) != 0 || !has_tag(r, i, "filename", f->name) ||
            !has_tag(r, i, "mimetype", f->mime)) {
            fprintf(stderr, "line %d: attachment %d of %s is not the one expected\n", line, seen - 1, path);
            exit(1);
        }
        pion_ffmpeg_free(data);
        EQ(pion_ffmpeg_reader_attached(r, i, 0, NULL), len);
        EQ(pion_ffmpeg_reader_attached(r, i, len - 1, &data), PION_FFMPEG_E_ATTACHED_LIMIT);
        CHECK(data == NULL && says_last(PION_FFMPEG_E_ATTACHED_LIMIT, f->name));
    }
    if (seen != n) {
        fprintf(stderr, "line %d: %d attachments in %s, want %d\n", line, seen, path, n);
        exit(1);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
}
#define HAS_FILES(path, files) has_files(path, files, (int)(sizeof(files) / sizeof((files)[0])), __LINE__)

#define TTF "application/x-truetype-font"
#define OTF "application/vnd.ms-opentype"

static void test_attachments(void) {
    char plain[512], a[512], b[512], to[512];
    int64_t actual;
    if (access(at(plain, "a.mkv"), F_OK) != 0) {
        make(plain, NAMES("matroska\0\0ffv1\0bgr0\0\0pcm_s16le\0"), 0);
    }
    static const note_t first[] = {{"x.TTF", "", "the font x"}, {"both.otf", "", "in both"}, {"same.ttf", "", "one"}};
    static const note_t second[] = {{"y.ttc", "", "the font y"}, {"both.otf", "", "in both"}, {"same.ttf", "", "two"},
                                    {"notes.txt", "text/plain", "in both"}};
    EQ(copy_extras(plain, at(a, "fonts_a.mkv"), extras_of(first, 3)), 0);
    EQ(copy_extras(plain, at(b, "fonts_b.mkv"), extras_of(second, 4)), 0);
    static const note_t in_a[] = {{"x.TTF", TTF, "the font x"}, {"both.otf", OTF, "in both"}, {"same.ttf", TTF, "one"}};
    HAS_FILES(a, in_a);

    // Joined: all of both, but what is the same by name and bytes once.
    at(to, "fonts.mkv");
    static const note_t in_both[] = {{"x.TTF", TTF, "the font x"}, {"both.otf", OTF, "in both"}, {"same.ttf", TTF, "one"},
                                     {"y.ttc", TTF, "the font y"}, {"same.ttf", TTF, "two"}, {"notes.txt", "text/plain", "in both"}};
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(add(h, a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(add(h, b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    for (int i = 0; i < 5; i++) {
        EQ(pion_ffmpeg_remux_stream(h, i), i); // the first input's own
    }
    EQ(pion_ffmpeg_remux_stream(h, 5), PION_FFMPEG_E_BAD_ARG);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    HAS_FILES(to, in_both);
    // The program's own behind them, by the same rule.
    static const note_t mine[] = {{"both.otf", "", "in both"}, {"z.ttf", "font/ttf", "mine"}};
    static const note_t with_mine[] = {{"x.TTF", TTF, "the font x"}, {"both.otf", OTF, "in both"}, {"same.ttf", TTF, "one"},
                                       {"z.ttf", "font/ttf", "mine"}};
    EQ(copy_extras(a, to, extras_of(mine, 2)), 0);
    HAS_FILES(to, with_mine);
    // A track of another file brings its own too.
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(add(h, plain, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(beside(h, a, 1, 0), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    HAS_FILES(to, in_a);

    // Named by its number, and not where only a kind of streams is asked for.
    static const int64_t only[] = {0, 3};
    unlink(to);
    h = pion_ffmpeg_remux_open(to, (int64_t)strlen(to), "", 0, PION_FFMPEG_COPY_ONLY, only, 2, 0);
    EQ(add(h, a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    static const note_t one[] = {{"both.otf", OTF, "in both"}};
    HAS_FILES(to, one);
    h = remuxer(to, PION_FFMPEG_COPY_VIDEO);
    EQ(add(h, a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    has_files(to, NULL, 0, __LINE__);

    // Containers without attachments: those of the input stay behind, those asked for are an error, before any file.
    char mp4[512], source[512];
    make(at(source, "t.mkv"), NAMES("matroska\0\0mpeg4\0\0\0" AAC), 1000000);
    EQ(copy_extras(source, a, extras_of(first, 3)), 0);
    EQ(copy(a, at(mp4, "fonts.mp4"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    has_files(mp4, NULL, 0, __LINE__);
    EQ(copy_extras(a, mp4, extras_of(mine, 1)), PION_FFMPEG_E_ATTACHED);
    CHECK(says_last(PION_FFMPEG_E_ATTACHED, "both.otf") && says_last(PION_FFMPEG_E_ATTACHED, "mp4"));
    no_trace("fonts.mp4");
    h = pion_ffmpeg_remux_open(mp4, (int64_t)strlen(mp4), "", 0, PION_FFMPEG_COPY_ONLY, only, 2, 0);
    EQ(add(h, a, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_CONTAINER);
    EQ(pion_ffmpeg_remux_close(h), 0);

    // What nobody could use, and too much.
    void *x = pion_ffmpeg_extras_new();
    EQ(attach(x, "", "font/ttf", "x", 1), PION_FFMPEG_E_ATTACHED);
    EQ(attach(x, "empty.ttf", "", "", 0), PION_FFMPEG_E_ATTACHED);
    CHECK(says_last(PION_FFMPEG_E_ATTACHED, "empty.ttf"));
    EQ(attach(x, "notes.txt", "", "x", 1), PION_FFMPEG_E_ATTACHED);
    CHECK(says_last(PION_FFMPEG_E_ATTACHED, "notes.txt"));
    EQ(attach(x, ".ttf", "", "x", 1), PION_FFMPEG_E_ATTACHED);
    EQ(pion_ffmpeg_extras_attach(x, "a\0b.ttf", 7, "", 0, (const uint8_t *)"x", 1), PION_FFMPEG_E_BAD_ARG);
    uint8_t *much = calloc(1, (size_t)PION_FFMPEG_MAX_ATTACHED + 1);
    CHECK(much != NULL);
    EQ(attach(x, "big.ttf", "", much, PION_FFMPEG_MAX_ATTACHED + 1), PION_FFMPEG_E_ATTACHED_LIMIT);
    CHECK(says_last(PION_FFMPEG_E_ATTACHED_LIMIT, "big.ttf"));
    EQ(attach(x, "small.ttf", "", much, 1), 0);
    EQ(attach(x, "rest.ttf", "", much, PION_FFMPEG_MAX_ATTACHED), PION_FFMPEG_E_ATTACHED_LIMIT);
    CHECK(says_last(PION_FFMPEG_E_ATTACHED_LIMIT, "rest.ttf"));
    free(much);
    for (int i = 1; i <= PION_FFMPEG_MAX_ATTACHMENTS; i++) {
        char name[32];
        snprintf(name, sizeof(name), "%d.ttf", i);
        EQ(attach(x, name, "", "x", 1), i < PION_FFMPEG_MAX_ATTACHMENTS ? 0 : PION_FFMPEG_E_ATTACHED_LIMIT);
    }
    // With those of the input they are too many: nothing is written, and the copy is over.
    unlink(to);
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(add(h, b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(pion_ffmpeg_remux_extras(h, x), PION_FFMPEG_E_ATTACHED_LIMIT);
    EQ(run(h), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_remux_close(h), 0);
    no_trace("fonts.mkv");
    pion_ffmpeg_extras_free(NULL);

    // A file that breaks off within an attachment, or whose attachment claims more than there is.
    int64_t len;
    uint8_t *data = slurp(b, &len);
    int64_t inside = 0;
    for (int64_t i = 0; inside == 0 && i + 10 < len; i++) {
        inside = memcmp(data + i, "the font y", 10) == 0 ? i + 4 : 0;
    }
    CHECK(inside > 0);
    // One whose name is empty goes along like the others: `y.ttc` gives way to nothing, and to a filler as long.
    int64_t named = 0;
    for (int64_t i = 0; named == 0 && i + 8 < len; i++) {
        named = memcmp(data + i, "\x46\x6E\x85y.ttc", 8) == 0 ? i : 0;
    }
    CHECK(named > 0);
    uint8_t name[8];
    memcpy(name, data + named, sizeof(name));
    memcpy(data + named, "\x46\x6E\x80\xEC\x83\0\0\0", sizeof(name));
    rewrite(at(mp4, "fonts_cut.mkv"), data, (size_t)len);
    EQ(copy(mp4, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    static const note_t nameless[] = {{"", TTF, "the font y"}, {"both.otf", OTF, "in both"}, {"same.ttf", TTF, "two"},
                                      {"notes.txt", "text/plain", "in both"}};
    HAS_FILES(to, nameless);
    memcpy(data + named, name, sizeof(name));
    rewrite(at(mp4, "fonts_cut.mkv"), data, (size_t)inside);
    CHECK(copy(mp4, to, 0, PION_FFMPEG_UNKNOWN, &actual) < 0);
    free(data);
    static const char *const made[] = {"fonts_a.mkv", "fonts_b.mkv", "fonts.mkv", "fonts.mp4", "fonts_cut.mkv"};
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++) {
        unlink(at(to, made[i]));
    }
    printf("ok attachments\n");
}

// ---------------------------------------------------------------------------------------------
// Timecode
// ---------------------------------------------------------------------------------------------

// Counts on picture by picture, as a clock on the wall of a studio would: with `;`, the first two (four) numbers of each
// minute but every tenth do not exist.
static void clock_on(char text[16], int fps, int64_t pictures) {
    int h, m, s, f;
    char dot;
    CHECK(sscanf(text, "%d:%d:%d%c%d", &h, &m, &s, &dot, &f) == 5);
    for (int64_t i = 0; i < pictures; i++) {
        if (++f == fps) {
            f = 0;
            if (++s == 60) {
                s = 0;
                if (++m == 60) {
                    m = 0;
                    h = (h + 1) % 24;
                }
                f = dot == ';' && m % 10 != 0 ? fps / 15 : 0;
            }
        }
    }
    snprintf(text, 16, "%02u:%02u:%02u%c%02u", h % 100u, m % 100u, s % 100u, dot, f % 100u);
}

// `n` pictures at that rate with a keyframe every `gop`, the first `late_us` behind 0; the timecode as a track of its own (MOV, MP4) or a tag of the file.
static void make_clocked(const char *path, AVRational rate, int gop, int n, int64_t late_us, const char *timecode) {
    AVCodecContext *c = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_MPEG4));
    AVFormatContext *out = NULL;
    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(c != NULL && f != NULL && pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, path) >= 0);
    c->width = f->width = c->height = f->height = 32;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    f->format = AV_PIX_FMT_YUV420P;
    c->time_base = av_inv_q(rate);
    c->framerate = rate;
    c->gop_size = gop;
    c->flags |= (out->oformat->flags & AVFMT_GLOBALHEADER) != 0 ? AV_CODEC_FLAG_GLOBAL_HEADER : 0;
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(av_opt_set_int(c, "sc_threshold", 1000000000, AV_OPT_SEARCH_CHILDREN) >= 0); // no other keyframes
    CHECK(st != NULL && avcodec_open2(c, NULL, NULL) >= 0 && avcodec_parameters_from_context(st->codecpar, c) >= 0);
    st->time_base = c->time_base;
    st->avg_frame_rate = rate;
    if (timecode != NULL) {
        CHECK(av_dict_set(strstr(path, ".mkv") != NULL ? &out->metadata : &st->metadata, "timecode", timecode, 0) >= 0);
    }
    CHECK(av_frame_get_buffer(f, 0) >= 0 && avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i <= n; i++) {
        CHECK(av_frame_make_writable(f) >= 0);
        for (int p = 0; p < 3; p++) {
            memset(f->data[p], 16 + i % 200, (size_t)f->linesize[p] * (p == 0 ? 32 : 16));
        }
        f->pts = i;
        CHECK(avcodec_send_frame(c, i < n ? f : NULL) >= 0);
        while (avcodec_receive_packet(c, pkt) >= 0) {
            pkt->duration = 1;
            av_packet_rescale_ts(pkt, c->time_base, st->time_base);
            pkt->pts += av_rescale_q(late_us, (AVRational){1, 1000000}, st->time_base);
            pkt->dts += av_rescale_q(late_us, (AVRational){1, 1000000}, st->time_base);
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avcodec_free_context(&c);
    av_frame_free(&f);
    av_packet_free(&pkt);
}

// What the file says, wherever it does; "" when nowhere. Two places must agree.
static const char *clock_of(const char *path) {
    static char text[64];
    AVFormatContext *in = NULL;
    text[0] = 0;
    CHECK(avformat_open_input(&in, path, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
    for (int i = -1; i < (int)in->nb_streams; i++) {
        const char *t = tag(i < 0 ? in->metadata : in->streams[i]->metadata, "timecode");
        if (t != NULL && *t != 0) {
            CHECK(text[0] == 0 || strcmp(text, t) == 0);
            snprintf(text, sizeof(text), "%s", t);
        }
    }
    avformat_close_input(&in);
    return text;
}

static void cut_clocked(const char *from, const char *to, AVRational rate, int first, int hide, const char *want, int line) {
    int64_t actual, start = av_rescale(first, 1000000LL * rate.den, rate.num) + 2000;
    unlink(to);
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_add(h, from, (int64_t)strlen(from), NULL, 0, start, PION_FFMPEG_UNKNOWN, hide ? PION_FFMPEG_CLIP_HIDE : 0, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    const char *got = clock_of(to);
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "line %d: %s from picture %d (hidden: %d) into %s: '%s', want '%s'\n", line, from, first, hide, to, got, want);
        exit(1);
    }
}

static void test_timecode(void) {
    static const struct {
        AVRational rate;
        const char *starts;
    } in[] = {
        {{25, 1}, "10:00:00:00"},
        {{50, 1}, "00:59:59:10"},
        {{24000, 1001}, "01:02:03:23"},
        {{30000, 1001}, "01:00:59;28"},      // into a minute that lacks two numbers
        {{30000, 1001}, "00:09:59;10"},      // into a tenth one, which has them
        {{30000, 1001}, "00:09:59:10"},      // counted without leaving any out
        {{60000, 1001}, "00:00:59;40"},
        {{60000, 1001}, "00:19:59;58"},
        {{25, 1}, "23:59:59:12"},            // round the clock
        {{30000, 1001}, "23:59:59;12"},
    };
    static const char *const to[] = {"clock.mov", "clock.mp4", "clock_out.mkv"};
    char from[512], out[512];
    for (size_t k = 0; k < sizeof(in) / sizeof(in[0]); k++) {
        int fps = (in[k].rate.num + in[k].rate.den / 2) / in[k].rate.den;
        for (int tagged = 0; tagged < 2; tagged++) { // a track, a tag
            if (!takes(PLAIN, (int)k * 2 + tagged, 7)) {
                continue;
            }
            make_clocked(at(from, tagged ? "clock_in.mkv" : "clock_in.mov"), in[k].rate, 30, 100, 0, in[k].starts);
            for (int t = 0; t < 3; t++) {
                char key[16], asked[16];
                snprintf(key, sizeof(key), "%s", in[k].starts);
                clock_on(key, fps, 30);
                snprintf(asked, sizeof(asked), "%s", in[k].starts);
                clock_on(asked, fps, 47);
                at(out, to[t]);
                cut_clocked(from, out, in[k].rate, 0, 0, in[k].starts, __LINE__);
                cut_clocked(from, out, in[k].rate, 47, 0, key, __LINE__); // begins with the keyframe before, and says so
                if (t < 2) {
                    cut_clocked(from, out, in[k].rate, 47, 1, asked, __LINE__); // shown from there
                }
            }
        }
    }
    // Joined: that of the first, from where it is cut.
    int64_t actual;
    char other[512], key[16] = "10:00:00:00";
    AVRational pal = {25, 1};
    make_clocked(at(from, "clock_in.mov"), pal, 30, 100, 0, key);
    make_clocked(at(other, "clock_in2.mov"), pal, 30, 100, 0, "20:00:00:00");
    clock_on(key, 25, 60);
    int64_t h = remuxer(at(out, "clock.mov"), PION_FFMPEG_COPY_ALL);
    EQ(add(h, from, 2600000, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(actual, 2400000);
    EQ(add(h, other, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    SAME(clock_of(out), key);
    // The first picture comes half a one after the clock's beginning, as where the sound begins first.
    make_clocked(from, pal, 30, 100, 20000, "10:00:00:00");
    cut_clocked(from, out, pal, 47, 0, "10:00:01:05", __LINE__);
    cut_clocked(from, out, pal, 47, 1, "10:00:01:21", __LINE__); // 1.882 s, when picture 46 is on
    make_clocked(from, pal, 30, 100, 100000, "10:00:00:00"); // two and a half
    cut_clocked(from, out, pal, 47, 0, "10:00:01:07", __LINE__);
    cut_clocked(from, out, pal, 47, 1, "10:00:01:21", __LINE__);
    // None, and what is no time.
    make_clocked(from, pal, 30, 100, 0, NULL);
    cut_clocked(from, out, pal, 47, 0, "", __LINE__);
    static const char *const odd[] = {"soon", "10:00:00", "99999999999:00:00:00", "10:00:00:00 or so",
                                      "-1:00:00:00", "10:-1:00:00", "10:00:-1:00", "10:00:00:-1", "24:00:00:00", "10:60:00:00",
                                      "10:00:60:00"};
    for (size_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
        make_clocked(at(from, "clock_in.mkv"), pal, 30, 100, 0, odd[i]);
        cut_clocked(from, at(out, "clock_out.mkv"), pal, 47, 0, odd[i], __LINE__);
    }
    static const char *const made[] = {"clock_in.mov", "clock_in2.mov", "clock_in.mkv", "clock.mov", "clock.mp4", "clock_out.mkv"};
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++) {
        CHECK(unlink(at(out, made[i])) == 0);
    }
    printf("ok timecodes\n");
}

// The same for a writer whose output the program takes.
static void test_streams_outlet(void) {
    static const note_t font[] = {{"a.ttf", TTF, "not much of a font"}};
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 400000, 1, 0, 0, 1, [PION_FFMPEG_WCFG_CELLS] = RATE, 2};
    for (int bad = 0; bad < 3; bad++) {
        void *x = extras_of(font, bad == 1 ? 0 : 1);
        EQ(mark(x, bad == 1 ? "a:3" : "a", "comment"), 0);
        int64_t outlet = pion_ffmpeg_outlet_new(INT64_C(16) << 20, 1000), w;
        if (bad == 2) { // MP4 holds none
            w = pion_ffmpeg_writer_open_outlet_with(x, outlet, NAMES("mp4\0\0mpeg4\0\0\0" AAC), cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
        } else {
            w = pion_ffmpeg_writer_open_outlet_with(x, outlet, NAMES("matroska\0\0mpeg4\0\0g=10\0" AAC), cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
        }
        taken_t t = {0};
        if (bad == 0) {
            CHECK(w > 0);
            for (int i = 0; i < 20; i++) {
                EQ(out_picture(w, i), 1);
                CHECK(out_sound(w, i) >= 0);
            }
            EQ(pion_ffmpeg_writer_finish(w), 0);
            EQ(pion_ffmpeg_writer_close(w), 0);
            out_take(outlet, 0, &t);
            EQ(t.end, 0);
            char path[512];
            rewrite(at(path, "taken.mkv"), t.data, (size_t)t.len);
            HAS_FILES(path, font);
            SAME(marks_of(path, 1), "comment");
            CHECK(unlink(path) == 0);
        } else {
            EQ(w, bad == 1 ? PION_FFMPEG_E_MARK_STREAM : PION_FFMPEG_E_ATTACHED);
            out_take(outlet, 0, &t);
            EQ(t.end, PION_FFMPEG_E_OUTLET_BROKEN);
        }
        free(t.data);
        EQ(pion_ffmpeg_outlet_close(outlet), 0);
    }
    printf("ok marks and attachments in an outlet\n");
}

// Writes a short video + one or two data streams into `path` (MP4/MOV/MPEG-TS).
static void make_data_film(const char *path, enum AVCodecID cid1, uint32_t tag1, enum AVCodecID cid2, uint32_t tag2,
                           int n_data) {
    AVFormatContext *out = NULL;
    CHECK(avformat_alloc_output_context2(&out, NULL, NULL, path) >= 0);
    const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    CHECK(enc != NULL);
    AVStream *sv = avformat_new_stream(out, NULL);
    CHECK(sv != NULL);
    AVCodecContext *c = avcodec_alloc_context3(enc);
    CHECK(c != NULL);
    c->width = 64;
    c->height = 48;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->time_base = (AVRational){1, 25};
    c->framerate = (AVRational){25, 1};
    c->gop_size = 10;
    c->max_b_frames = 0;
    c->bit_rate = 400000;
    if ((out->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    CHECK(avcodec_open2(c, enc, NULL) >= 0);
    CHECK(avcodec_parameters_from_context(sv->codecpar, c) >= 0);
    sv->time_base = c->time_base;

    AVStream *sd1 = avformat_new_stream(out, NULL);
    CHECK(sd1 != NULL);
    sd1->codecpar->codec_type = AVMEDIA_TYPE_DATA;
    sd1->codecpar->codec_id = cid1;
    sd1->codecpar->codec_tag = tag1;
    sd1->time_base = (AVRational){1, 1000};

    AVStream *sd2 = NULL;
    if (cid2 != AV_CODEC_ID_NONE || tag2 != 0) {
        sd2 = avformat_new_stream(out, NULL);
        CHECK(sd2 != NULL);
        sd2->codecpar->codec_type = AVMEDIA_TYPE_DATA;
        sd2->codecpar->codec_id = cid2;
        sd2->codecpar->codec_tag = tag2;
        sd2->time_base = (AVRational){1, 1000};
    }

    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0);
    CHECK(avformat_write_header(out, NULL) >= 0);

    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(f != NULL && pkt != NULL);
    f->format = AV_PIX_FMT_YUV420P;
    f->width = 64;
    f->height = 48;
    CHECK(av_frame_get_buffer(f, 0) >= 0);
    for (int i = 0; i < 20; i++) {
        CHECK(av_frame_make_writable(f) >= 0);
        memset(f->data[0], 40 + i * 5, (size_t)f->linesize[0] * 48u);
        memset(f->data[1], 128, (size_t)f->linesize[1] * 24u);
        memset(f->data[2], 128, (size_t)f->linesize[2] * 24u);
        f->pts = i;
        CHECK(avcodec_send_frame(c, f) >= 0);
        while (avcodec_receive_packet(c, pkt) == 0) {
            pkt->stream_index = sv->index;
            av_packet_rescale_ts(pkt, c->time_base, sv->time_base);
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
    }
    CHECK(avcodec_send_frame(c, NULL) >= 0);
    while (avcodec_receive_packet(c, pkt) == 0) {
        pkt->stream_index = sv->index;
        av_packet_rescale_ts(pkt, c->time_base, sv->time_base);
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    for (int k = 0; k < n_data; k++) {
        char payload[16];
        int plen = snprintf(payload, sizeof(payload), "DAT%02d_%02d", k, (int)(tag1 & 0xFFu));
        CHECK(av_new_packet(pkt, plen) >= 0);
        memcpy(pkt->data, payload, (size_t)plen);
        pkt->stream_index = sd1->index;
        pkt->pts = pkt->dts = av_rescale_q((int64_t)k * 200, (AVRational){1, 1000}, sd1->time_base);
        pkt->duration = av_rescale_q(200, (AVRational){1, 1000}, sd1->time_base);
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        if (sd2 != NULL) {
            static const uint8_t id3_hdr[10] = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 8};
            char id3_body[32];
            snprintf(id3_body, sizeof(id3_body), "ID3%02dXYZ", k % 100);
            CHECK(av_new_packet(pkt, 18) >= 0);
            memcpy(pkt->data, id3_hdr, 10);
            memcpy(pkt->data + 10, id3_body, 8);
            pkt->stream_index = sd2->index;
            pkt->pts = pkt->dts = av_rescale_q((int64_t)k * 200, (AVRational){1, 1000}, sd2->time_base);
            pkt->duration = av_rescale_q(200, (AVRational){1, 1000}, sd2->time_base);
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&c);
    avio_closep(&out->pb);
    avformat_free_context(out);
}

static int count_data_packets(const char *path, int stream_idx, uint8_t *first_payload, size_t cap, size_t *first_len) {
    AVFormatContext *in = NULL;
    CHECK(avformat_open_input(&in, path, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(stream_idx >= 0 && (unsigned)stream_idx < in->nb_streams);
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    int n = 0;
    if (first_len != NULL) {
        *first_len = 0;
    }
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == stream_idx) {
            if (n == 0 && first_payload != NULL && cap > 0) {
                size_t copy = (size_t)pkt->size < cap ? (size_t)pkt->size : cap;
                memcpy(first_payload, pkt->data, copy);
                if (first_len != NULL) {
                    *first_len = copy;
                }
            }
            n++;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&in);
    return n;
}

static void test_remux_data(void) {
    char gpmd_mp4[512], gpmd_mov[512], mebx_mov[512], klv_ts[512], tc_mov[512], out[512];
    make_data_film(at(gpmd_mp4, "data_gpmd.mp4"), AV_CODEC_ID_BIN_DATA, MKTAG('g', 'p', 'm', 'd'), AV_CODEC_ID_NONE, 0, 4);
    make_data_film(at(gpmd_mov, "data_gpmd.mov"), AV_CODEC_ID_BIN_DATA, MKTAG('g', 'p', 'm', 'd'), AV_CODEC_ID_NONE, 0, 4);
    make_data_film(at(mebx_mov, "data_mebx.mov"), AV_CODEC_ID_BIN_DATA, MKTAG('m', 'e', 'b', 'x'), AV_CODEC_ID_NONE, 0, 4);
    make_data_film(at(klv_ts, "data_klv.ts"), AV_CODEC_ID_SMPTE_KLV, 0, AV_CODEC_ID_TIMED_ID3, 0, 4);
    make_clocked(at(tc_mov, "data_tc.mov"), (AVRational){25, 1}, 10, 20, 0, "01:00:00:00");

    // 1. Default COPY_ALL without copy_unknown skips data streams.
    int64_t actual = 0;
    int64_t h = remuxer(at(out, "data_def.mp4"), PION_FFMPEG_COPY_ALL);
    EQ(add(h, gpmd_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    {
        media_t *o = load(out);
        EQ(o->f->nb_streams, 1);
        unload(o);
    }

    // 2. COPY_ALL + copy_unknown preserves gpmd in MP4 and MOV, tmcd in MOV and TS, and KLV+ID3 in TS.
    uint8_t first[32];
    size_t flen = 0;
    h = remuxer(at(out, "data_out.mp4"), PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_copy_unknown(h), 0);
    EQ(add(h, gpmd_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(pion_ffmpeg_remux_copy_unknown(h), PION_FFMPEG_E_STATE); // refused after first clip
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    {
        media_t *o = load(out);
        EQ(o->f->nb_streams, 2);
        EQ(o->f->streams[1]->codecpar->codec_type, AVMEDIA_TYPE_DATA);
        EQ(o->f->streams[1]->codecpar->codec_id, AV_CODEC_ID_BIN_DATA);
        EQ(o->f->streams[1]->codecpar->codec_tag, MKTAG('g', 'p', 'm', 'd'));
        unload(o);
    }
    EQ(count_data_packets(out, 1, first, sizeof(first), &flen), 4);
    CHECK(flen >= 6 && memcmp(first, "DAT00_", 6) == 0);

    // MOV tmcd copied once (no duplicate tmcd track from movenc).
    h = remuxer(at(out, "data_out_tc.mov"), PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_copy_unknown(h), 0);
    EQ(add(h, tc_mov, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    {
        media_t *o = load(out);
        EQ(o->f->nb_streams, 2);
        EQ(o->f->streams[1]->codecpar->codec_type, AVMEDIA_TYPE_DATA);
        EQ(o->f->streams[1]->codecpar->codec_tag, MKTAG('t', 'm', 'c', 'd'));
        unload(o);
    }

    // MPEG-TS KLV + TIMED_ID3 preserved byte-for-byte (compare against demuxed input payload across FFmpeg versions).
    uint8_t want_klv[32], want_id3[32];
    size_t want_klv_len = 0, want_id3_len = 0;
    EQ(count_data_packets(klv_ts, 1, want_klv, sizeof(want_klv), &want_klv_len), 4);
    EQ(count_data_packets(klv_ts, 2, want_id3, sizeof(want_id3), &want_id3_len), 4);
    CHECK(want_klv_len >= 6 && want_id3_len >= 18);
    h = remuxer(at(out, "data_out_klv.ts"), PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_copy_unknown(h), 0);
    EQ(add(h, klv_ts, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    {
        media_t *o = load(out);
        EQ(o->f->nb_streams, 3);
        EQ(o->f->streams[1]->codecpar->codec_type, AVMEDIA_TYPE_DATA);
        EQ(o->f->streams[1]->codecpar->codec_id, AV_CODEC_ID_SMPTE_KLV);
        EQ(o->f->streams[2]->codecpar->codec_type, AVMEDIA_TYPE_DATA);
        EQ(o->f->streams[2]->codecpar->codec_id, AV_CODEC_ID_TIMED_ID3);
        unload(o);
    }
    EQ(count_data_packets(out, 1, first, sizeof(first), &flen), 4);
    EQ(flen, want_klv_len);
    CHECK(memcmp(first, want_klv, flen) == 0);
    EQ(count_data_packets(out, 2, first, sizeof(first), &flen), 4);
    EQ(flen, want_id3_len);
    CHECK(memcmp(first, want_id3, flen) == 0);

    // COPY_ALL + copy_unknown into Matroska silently skips data (container cannot hold it) and keeps video.
    h = remuxer(at(out, "data_skip.mkv"), PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_copy_unknown(h), 0);
    EQ(add(h, gpmd_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    {
        media_t *o = load(out);
        EQ(o->f->nb_streams, 1);
        unload(o);
    }

    // 3. COPY_ONLY copies data streams without copy_unknown (including data-only), and refuses unsupported containers.
    static const int64_t only_d[] = {1};
    at(out, "data_only.mp4");
    h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ONLY, only_d, 1, 0);
    CHECK(h > 0);
    EQ(add(h, gpmd_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    {
        media_t *o = load(out);
        EQ(o->f->nb_streams, 1);
        EQ(o->f->streams[0]->codecpar->codec_type, AVMEDIA_TYPE_DATA);
        unload(o);
    }
    EQ(count_data_packets(out, 0, first, sizeof(first), &flen), 4);
    CHECK(flen >= 6 && memcmp(first, "DAT00_", 6) == 0);

    static const int64_t only_vd[] = {0, 1};
    at(out, "data_bad.mkv");
    h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ONLY, only_vd, 2, 0);
    CHECK(h > 0);
    EQ(add(h, gpmd_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_CONTAINER);
    EQ(pion_ffmpeg_remux_close(h), 0);

    at(out, "data_bad_tc.mp4");
    h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ONLY, only_vd, 2, 0);
    CHECK(h > 0);
    EQ(add(h, tc_mov, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_CONTAINER);
    EQ(pion_ffmpeg_remux_close(h), 0);

    at(out, "data_bad_klv.mp4");
    h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ONLY, only_vd, 2, 0);
    CHECK(h > 0);
    EQ(add(h, klv_ts, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_CONTAINER);
    EQ(pion_ffmpeg_remux_close(h), 0);

    // 4. Trimming (end_us) cuts data packets; joining two clips concatenates data; mismatched codec_tag is refused.
    h = remuxer(at(out, "data_trim.mp4"), PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_copy_unknown(h), 0);
    EQ(add(h, gpmd_mp4, 0, 350000, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    EQ(count_data_packets(out, 1, NULL, 0, NULL), 2);

    h = remuxer(at(out, "data_join.mp4"), PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_copy_unknown(h), 0);
    EQ(add(h, gpmd_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(add(h, gpmd_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    EQ(count_data_packets(out, 1, NULL, 0, NULL), 8);

    h = remuxer(at(out, "data_mismatch.mov"), PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_copy_unknown(h), 0);
    EQ(add(h, gpmd_mov, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(add(h, mebx_mov, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_JOIN_CODEC);
    EQ(pion_ffmpeg_remux_close(h), 0);

    // 5. Explicit Track data stream muxed beside video + bsf on data stream.
    h = remuxer(at(out, "data_track.mp4"), PION_FFMPEG_COPY_VIDEO);
    static const char bsf_d[] = "d\0null";
    EQ(pion_ffmpeg_remux_bsf(h, bsf_d, (int64_t)sizeof(bsf_d), 1), 0);
    EQ(add(h, gpmd_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(pion_ffmpeg_remux_track(h, gpmd_mp4, (int64_t)strlen(gpmd_mp4), NULL, 0, 1, 0, NULL, 0, 0), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    EQ(count_data_packets(out, 1, first, sizeof(first), &flen), 4);
    CHECK(flen >= 6 && memcmp(first, "DAT00_", 6) == 0);

    // 6. Bad handle check.
    EQ(pion_ffmpeg_remux_copy_unknown(0), PION_FFMPEG_E_BAD_HANDLE);

    static const char *const made[] = {
        "data_gpmd.mp4", "data_gpmd.mov", "data_mebx.mov", "data_klv.ts",   "data_tc.mov",
        "data_def.mp4",  "data_out.mp4",  "data_out_tc.mov", "data_out_klv.ts", "data_skip.mkv",
        "data_only.mp4", "data_trim.mp4", "data_join.mp4", "data_track.mp4",
    };
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++) {
        CHECK(unlink(at(out, made[i])) == 0);
    }
    printf("ok remux data streams\n");
}
