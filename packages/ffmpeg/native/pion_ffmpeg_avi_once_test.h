// Tests of `pion_ffmpeg_avi_once.h`, a part of `pion_ffmpeg_test.c`.

#define U PION_FFMPEG_UNKNOWN

// Streams of subtitles as text: `n` of them, before those of the film (`first`) or behind them. Each is one chunk with three subtitles.
// `behind` says where they lie, one after the other as they come in the file: behind so many packets of the film, or at its end. That is the
// order of the streams, or (not `first`) the other way round. Amid a film with B pictures one lies right before one of those, from which
// FFmpeg would know of them before it reads the first picture. `version` is 2, or 3, which FFmpeg leaves alone, or 0: a chunk of version 2 in
// which it finds no subtitles. A clock of its own has so many ticks a second, and begins at the first second.
typedef struct worded {
    int n, first, behind[2], version, clock;
} worded_t;
enum { AT_THE_END = INT_MAX, CUES = 3 };

// What else becomes of the film. Its pictures and its sound begin at these seconds (`late`), its picture subtitles at this tick of their
// clock (`from`). The first picture is not marked as a keyframe, nor the first of those subtitles (`unmarked`). So many packets of its sound
// are one chunk (`joined`). Behind its streams come one for sound and one for text that have no packet (`empty`). Its index is in the header
// (`in_header`), as that of a film of more than a gigabyte.
typedef struct edited {
    int late[2], from, unmarked, joined, empty, in_header;
} edited_t;

// The first entry in the index of an AVI. Each has 16 bytes: its stream and its kind ("00dc"), its marks (16: a keyframe), and where it lies.
static uint8_t *indexed_first(uint8_t *bytes, int64_t len) {
    int64_t i = len - 8;
    while (i > 0 && memcmp(bytes + i, "idx1", 4) != 0) {
        i--;
    }
    CHECK(i > 0);
    return bytes + i + 8;
}

// Puts that index into the header, but not what it has of the stream `but` (-1: all of it). The muxer leaves room for 512 entries of each
// stream there.
static void index_to_header(uint8_t *bytes, int64_t len, int but) {
    enum { ROOM = 512, STREAMS = 8 };
    uint8_t *room[STREAMS] = {NULL}, *movi = NULL, *e = indexed_first(bytes, len);
    memcpy(e - 8, "JUNK", 4);
    for (int64_t i = 0, streams = 0; movi == NULL; i++) {
        CHECK(i + 4 <= len && streams <= STREAMS);
        if (memcmp(bytes + i, "strh", 4) == 0) {
            streams++;
        } else if (memcmp(bytes + i, "JUNK", 4) == 0 && streams > 0 && room[streams - 1] == NULL) {
            room[streams - 1] = bytes + i;
        } else if (memcmp(bytes + i, "movi", 4) == 0) {
            movi = bytes + i;
        }
    }
    for (; e + 16 <= bytes + len; e += 16) {
        const int k = (e[0] - '0') * 10 + e[1] - '0';
        if (k == but) {
            continue;
        }
        CHECK(k < STREAMS && room[k] != NULL);
        uint8_t *of = room[k] + 8;
        const uint32_t n = AV_RL32(of + 4);
        CHECK(n < ROOM);
        memcpy(room[k], "indx", 4);
        AV_WL16(of, 2); // an entry is two numbers: where the bytes of a chunk lie, ...
        of[3] = 1;
        AV_WL32(of + 4, n + 1);
        AV_WL64(of + 12, movi - bytes);
        AV_WL32(of + 24 + 8 * n, AV_RL32(e + 8) + 8);
        AV_WL32(of + 28 + 8 * n, AV_RL32(e + 12) | (e[4] & 0x10 ? 0 : 1U << 31)); // ... and how many, with a mark if that is no keyframe
    }
}

// Just as they lie in the file `from`, its packets go into the AVI `path`, and the text with them. The muxer takes no text, so it is told
// that these are pictures of JPEG, and the file says better afterwards, and when its streams begin: the muxer writes 0.
static void make_edited(const char *path, const char *from, worded_t how, edited_t film_is) {
    static const char WORDS[] = "1\n00:00:00,500 --> 00:00:00,900\nOne\n\n"
                                "2\n00:00:01,000 --> 00:00:01,400\nTwo\n\n"
                                "3\n00:00:01,500 --> 00:00:01,900\nThree\n\n";
    enum { LEN = sizeof(WORDS) - 1, STREAMS = 8 };
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc(), *all[READ_ON];
    char is_b[READ_ON];
    enum AVMediaType kinds[STREAMS]; // AVMEDIA_TYPE_UNKNOWN: a text
    int count = 0, heard = 0, chunk = 0, begun = 0, told = 0;
    CHECK(pkt != NULL && avformat_open_input(&in, from, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
    while (av_read_frame(in, pkt) >= 0) {
        const AVStream *of = in->streams[pkt->stream_index];
        const AVCodecParserContext *says = av_stream_get_parser(of);
        const int sound = of->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
        if (sound && film_is.joined > 0 && heard++ % film_is.joined > 0) {
            const int size = all[chunk]->size;
            CHECK(av_grow_packet(all[chunk], pkt->size) >= 0);
            memcpy(all[chunk]->data + size, pkt->data, (size_t)pkt->size);
            av_packet_unref(pkt);
            continue;
        }
        CHECK(count < READ_ON && (all[count] = av_packet_alloc()) != NULL);
        is_b[count] = says != NULL && says->pict_type == AV_PICTURE_TYPE_B;
        av_packet_move_ref(all[count], pkt);
        chunk = sound ? count : chunk;
        count++;
    }
    CHECK(avformat_alloc_output_context2(&out, NULL, "avi", path) >= 0);
    const int own = (int)in->nb_streams, film = how.first ? how.n : 0, text = how.first ? 0 : own + 2 * film_is.empty;
    const int streams = own + 2 * film_is.empty + how.n;
    CHECK(streams <= STREAMS);
    for (int i = 0; i < streams; i++) {
        const int k = i - film, is_text = (i >= text && i < text + how.n) || k == own + 1;
        AVStream *st = avformat_new_stream(out, NULL), *of = in->streams[is_text ? 0 : FFMIN(k, own - 1)];
        CHECK(st != NULL && (is_text || avcodec_parameters_copy(st->codecpar, of->codecpar) >= 0));
        if (is_text) {
            st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
            st->codecpar->codec_id = AV_CODEC_ID_MJPEG;
            st->codecpar->width = st->codecpar->height = 16;
        }
        st->time_base = of->time_base;
        kinds[i] = is_text ? AVMEDIA_TYPE_UNKNOWN : of->codecpar->codec_type;
    }
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    const int anywhere = in->streams[0]->codecpar->video_delay == 0;
    for (int n = 0, put = 0; n <= count; n++) {
        while (put < how.n && (n == count || (n >= how.behind[put] && (anywhere || how.behind[put] == 0 || is_b[n])))) {
            AVPacket *words = av_packet_alloc();
            CHECK(words != NULL && av_new_packet(words, 25 + LEN) >= 0);
            uint8_t *p = words->data;
            memcpy(p, "GAB2", 5);
            AV_WL16(p + 5, how.version == 3 ? 3 : 2);
            AV_WL32(p + 7, 8); // bytes of the name, ...
            memcpy(p + 11, "e\0n\0g\0\0", 8);
            AV_WL16(p + 19, 4);
            AV_WL32(p + 21, LEN); // ... and of the text
            memcpy(p + 25, WORDS, LEN);
            if (how.version == 0) {
                memset(p + 25, 'a', LEN);
            }
            words->stream_index = text + (how.first ? put : how.n - 1 - put);
            words->pts = words->dts = 0;
            CHECK(av_write_frame(out, words) >= 0);
            av_packet_free(&words);
            put++;
        }
        if (n < count) {
            AVPacket *of_film = all[n];
            const int k = of_film->stream_index;
            of_film->stream_index = film + k;
            of_film->pts = of_film->dts; // an AVI has no other
            of_film->pos = -1;
            av_packet_rescale_ts(of_film, in->streams[k]->time_base, out->streams[film + k]->time_base);
            CHECK(av_write_frame(out, of_film) >= 0);
            av_packet_free(&all[n]);
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    int64_t len = 0;
    uint8_t *bytes = slurp(path, &len);
    for (int64_t i = 0; told < streams; i++) {
        CHECK(i + 56 <= len);
        if (memcmp(bytes + i, "strh", 4) != 0) {
            continue;
        }
        uint8_t *says = bytes + i + 8; // behind its kind the length of its ticks, when it begins, and how large a sample is
        const enum AVMediaType kind = kinds[told++];
        uint32_t begins = (uint32_t)film_is.from;
        if (kind == AVMEDIA_TYPE_UNKNOWN) {
            CHECK(memcmp(says, "vids", 4) == 0);
            memcpy(says, "txts\0\0\0\0", 8);
            begins = (uint32_t)how.clock;
            if (how.clock > 0) {
                AV_WL32(says + 20, 1);
                AV_WL32(says + 24, how.clock);
            }
        } else if (kind != AVMEDIA_TYPE_SUBTITLE) {
            begins = (uint32_t)film_is.late[kind == AVMEDIA_TYPE_AUDIO] * AV_RL32(says + 24) / AV_RL32(says + 20);
        }
        AV_WL32(says + 28, begins);
        if (kind == AVMEDIA_TYPE_AUDIO && film_is.joined > 0) {
            AV_WL32(says + 44, 0); // so that FFmpeg does not cut the chunk into samples
        }
    }
    for (uint8_t *e = indexed_first(bytes, len); e + 16 <= bytes + len; e += 16) {
        const int k = (e[0] - '0') * 10 + e[1] - '0', is_first = (begun >> k & 1) == 0;
        CHECK(k < streams);
        // The muxer marks every text, and every picture subtitle. Either may be, and FFmpeg finds what is not marked only if it is told to.
        if (is_first && (kinds[k] == AVMEDIA_TYPE_UNKNOWN ? !how.first : film_is.unmarked && kinds[k] != AVMEDIA_TYPE_AUDIO)) {
            e[4] &= (uint8_t)~0x10;
        }
        begun |= 1 << k;
    }
    if (film_is.in_header) {
        index_to_header(bytes, len, -1);
    }
    rewrite(path, bytes, (size_t)len);
    free(bytes);
}

static void make_worded(const char *path, const char *from, worded_t how) { make_edited(path, from, how, (edited_t){.from = 0}); }

// The pictures and the sound of `worded` are those of `plain`, one as the other, with `by` streams before them: packets, or (`decode`)
// what comes of them, from the time `from` on. Beside them are `texts` packets with a text (-1: whatever there is).
static void words_leave(const char *worded, const char *plain, int by, int decode, int64_t from, int texts) {
    static read_on_t a[READ_ON], b[READ_ON];
    const int n = read_on_all(plain, decode, from, U, a), m = read_on_all(worded, decode, from, U, b);
    for (int kind = PION_FFMPEG_KIND_VIDEO; kind <= PION_FFMPEG_KIND_AUDIO; kind++) {
        for (int i = 0, k = 0;; i++, k++) {
            while (i < n && a[i].info[1] != kind) {
                i++;
            }
            while (k < m && b[k].info[1] != kind) {
                k++;
            }
            EQ(k == m, i == n);
            if (i == n) {
                break;
            }
            EQ(b[k].info[0], a[i].info[0] + by);
            for (int c = 2; c < 6; c++) { // when it is shown and decoded, for how long, and how large it is
                EQ(b[k].info[c], a[i].info[c]);
            }
            EQ(b[k].crc, a[i].crc);
        }
    }
    int got = 0;
    for (int k = 0; k < m; k++) {
        got += b[k].info[1] == PION_FFMPEG_KIND_SUBTITLE;
    }
    CHECK(texts < 0 || got == texts);
}

// `b` gives what `a` does, up to `most` pieces, of a stream that comes `by` later.
static void expect_moved(int64_t a, int64_t b, int by, int most) {
    int64_t n = 1;
    for (int i = 0; i < most && n > 0; i++) {
        int64_t ia[9], ib[9];
        uint8_t *oa = NULL, *ob = NULL;
        n = pion_ffmpeg_reader_next(a, &oa, ia);
        EQ(pion_ffmpeg_reader_next(b, &ob, ib), n);
        CHECK(n >= 0);
        if (n > 0) {
            ia[8] += by;
            CHECK(memcmp(ia, ib, sizeof(ia)) == 0 && memcmp(oa, ob, (size_t)n) == 0);
        }
        pion_ffmpeg_free(oa);
        pion_ffmpeg_free(ob);
    }
}

// So many packets are read to open `film`, which only the build for tests counts.
static int read_to_open(const char *film) {
    const int before = READ();
    const int64_t r = reader(film, 1, 1);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return READ() - before;
}

// Whoever shows `worded` sees and hears what `plain` has, at the beginning, behind each jump, and once more from the beginning to the end.
static void words_do_not_show(const char *worded, const char *plain, int by) {
    static const int64_t to[] = {0, 900000, 40000, 1500000, 400000, 0};
    for (int k = 0; k < 2; k++) {
        const int64_t a = reader(plain, k == 0, k == 1), b = reader(worded, k == 0, k == 1);
        CHECK(a > 0 && b > 0);
        expect_moved(a, b, by, 60);
        for (size_t i = 0; i < FF_ARRAY_ELEMS(to); i++) {
            const int32_t rc = pion_ffmpeg_reader_seek(a, to[i]); // sound alone that begins later leads to nothing before that
            EQ(pion_ffmpeg_reader_seek(b, to[i]), rc);
            expect_moved(a, b, by, rc != 0 ? 0 : i + 1 < FF_ARRAY_ELEMS(to) ? 14 : READ_ON);
        }
        CHECK(pion_ffmpeg_reader_close(a) == 0 && pion_ffmpeg_reader_close(b) == 0);
    }
}

// Builds a 25 fps interleaved AVI with `want` GAB2 SRT cues spaced every 2 s (`place`: 0 = front,
// 1 = directly behind the first chunk of each other stream, 2 = end).
static void make_cued_avi(const char *path, int secs, int want, int has_sound, int place) {
    const int sub_idx = has_sound ? 2 : 1;
    const int put_after = place == 0 ? 0 : place == 1 ? (has_sound ? 2 : 1) : INT_MAX;
    const int fps = 25, sr = 8000, achunk = 800;
    char srt[20480];
    size_t srt_len = 0;
    for (int q = 1; q <= want; q++) {
        const int s0 = q * 2, s1 = s0 + 1;
        const int w = snprintf(srt + srt_len, sizeof(srt) - srt_len,
                               "%d\n%02d:%02d:%02d,000 --> %02d:%02d:%02d,000\nCue %d\n\n",
                               q, s0 / 3600, (s0 / 60) % 60, s0 % 60, s1 / 3600, (s1 / 60) % 60, s1 % 60, q);
        CHECK(w > 0 && (size_t)w < sizeof(srt) - srt_len);
        srt_len += (size_t)w;
    }
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, "avi", path) >= 0);
    AVStream *vs = avformat_new_stream(out, NULL);
    CHECK(vs != NULL);
    vs->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    vs->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    vs->codecpar->format = AV_PIX_FMT_BGR24;
    vs->codecpar->bits_per_coded_sample = 24;
    vs->codecpar->width = vs->codecpar->height = 16;
    vs->time_base = (AVRational){1, fps};
    if (has_sound) {
        AVStream *as = avformat_new_stream(out, NULL);
        CHECK(as != NULL);
        as->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        as->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
        as->codecpar->sample_rate = sr;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 24, 100)
        av_channel_layout_default(&as->codecpar->ch_layout, 1);
#else
        as->codecpar->channels = 1;
        as->codecpar->channel_layout = AV_CH_LAYOUT_MONO;
#endif
        as->codecpar->bits_per_coded_sample = 16;
        as->codecpar->block_align = 2;
        as->codecpar->bit_rate = (int64_t)sr * 16;
        as->time_base = (AVRational){1, sr};
    }
    AVStream *ts = avformat_new_stream(out, NULL);
    CHECK(ts != NULL);
    ts->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    ts->codecpar->codec_id = AV_CODEC_ID_MJPEG;
    ts->codecpar->width = ts->codecpar->height = 16;
    ts->time_base = (AVRational){1, fps};
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    const int64_t vtot = (int64_t)secs * fps, atot = has_sound ? (int64_t)secs * sr : 0;
    int64_t v = 0, a = 0;
    int emitted = 0, written = 0;
    while (v < vtot || a < atot || !emitted) {
        if (!emitted && (written >= put_after || (v >= vtot && a >= atot))) {
            CHECK(av_new_packet(pkt, 25 + (int)srt_len) >= 0);
            memcpy(pkt->data, "GAB2", 5);
            AV_WL16(pkt->data + 5, 2);
            AV_WL32(pkt->data + 7, 8);
            memcpy(pkt->data + 11, "e\0n\0g\0\0", 8);
            AV_WL16(pkt->data + 19, 4);
            AV_WL32(pkt->data + 21, (uint32_t)srt_len);
            memcpy(pkt->data + 25, srt, srt_len);
            pkt->stream_index = sub_idx;
            pkt->pts = pkt->dts = 0;
            CHECK(av_write_frame(out, pkt) >= 0);
            av_packet_unref(pkt);
            emitted = 1;
        }
        if (v >= vtot && a >= atot) {
            break;
        }
        const int do_a = has_sound && a < atot && (v >= vtot || a * fps < v * sr);
        if (do_a) {
            const int n = (int)FFMIN((int64_t)achunk, atot - a);
            CHECK(av_new_packet(pkt, n * 2) >= 0);
            memset(pkt->data, 0, (size_t)(n * 2));
            pkt->stream_index = 1;
            pkt->pts = pkt->dts = a;
            pkt->flags = AV_PKT_FLAG_KEY;
            CHECK(av_write_frame(out, pkt) >= 0);
            av_packet_unref(pkt);
            a += n;
        } else {
            CHECK(av_new_packet(pkt, 16 * 16 * 3) >= 0);
            memset(pkt->data, (uint8_t)(v & 0xFF), 16 * 16 * 3);
            pkt->stream_index = 0;
            pkt->pts = pkt->dts = v;
            pkt->flags = AV_PKT_FLAG_KEY;
            CHECK(av_write_frame(out, pkt) >= 0);
            av_packet_unref(pkt);
            v++;
        }
        written++;
    }
    CHECK(emitted && av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
    int64_t len = 0;
    uint8_t *bytes = slurp(path, &len);
    for (int64_t pos = 0, seen = 0; seen <= sub_idx; pos++) {
        CHECK(pos + 56 <= len);
        if (memcmp(bytes + pos, "strh", 4) != 0) {
            continue;
        }
        if (seen == sub_idx) {
            CHECK(memcmp(bytes + pos + 8, "vids", 4) == 0);
            memcpy(bytes + pos + 8, "txts\0\0\0\0", 8);
            AV_WL32(bytes + pos + 8 + 28, 0);
        }
        seen++;
    }
    rewrite(path, bytes, (size_t)len);
    free(bytes);
}

// The pictures and the sound of a film with subtitles as text, wherever that lies and whichever stream it is, are those that the film has
// without it. FFmpeg by itself loses a picture and a piece of sound at the beginning, where it goes by the index: that is so where the
// text lies before all others or behind them, or farther than 2 s from its time, and with two texts.
static void test_avi_text(void) {
    enum { SOME = 5, MOST = 10 }; // how many of the ways are tried
    static const struct {
        const char *names;
        int64_t len;
        int frames; // 0: those of `make_undated`, or of `make_sparse`
        int ways;
        edited_t is;
    } films[] = {
        {NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), .frames = 100, .ways = MOST},
        {NAMES("avi\0\0mpeg4\0\0g=12\nbf=2\nsc_threshold=1000000000\0mp2\0"), .frames = 100, .ways = MOST},
        {NAMES("avi\0\0mpeg2video\0\0g=12\nbf=2\nsc_threshold=1000000000\0mp2\0"), .frames = FRAMES, .ways = MOST},
        {NAMES("avi\0\0mpeg1video\0\0g=12\nbf=2\nsc_threshold=1000000000\0pcm_s16le\0"), .frames = FRAMES, .ways = SOME},
        {NULL, 0, .ways = MOST}, // H.264 with B pictures
        {NULL, 1, .ways = SOME}, // HEVC with B pictures
        {NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), .ways = SOME}, // most of its chunks are empty
        // It begins behind the text, ...
        {NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), .frames = FRAMES, .ways = MOST, .is = {.late = {2, 2}}},
        // ... or with sound alone, or with pictures alone.
        {NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), .frames = FRAMES, .ways = SOME, .is = {.late = {1, 0}}},
        {NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), .frames = FRAMES, .ways = SOME, .is = {.late = {0, 1}}},
        {NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), .frames = FRAMES, .ways = SOME, .is = {.unmarked = 1}},
        {NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), .frames = FRAMES, .ways = SOME, .is = {.empty = 1}},
        {NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), .frames = 100, .ways = SOME, .is = {.in_header = 1}},
        {NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0mp2\0"), .frames = FRAMES, .ways = SOME, .is = {.joined = 10}},
    };
    static const worded_t ways[MOST] = {
        {1, 0, {0, 0}, 2, 0},          {1, 1, {0, 0}, 2, 0},
        {1, 0, {170, 0}, 2, 0},        {1, 1, {170, 0}, 2, 0},
        {2, 0, {0, AT_THE_END}, 2, 0}, {2, 0, {AT_THE_END, AT_THE_END}, 2, 0},
        {2, 1, {0, 20}, 2, 90000},     {2, 1, {AT_THE_END, AT_THE_END}, 2, 0},
        {1, 0, {0, 0}, 3, 0},          {1, 0, {0, 0}, 0, 0},
    };
    char film[512], plain[512], worded[512], beside[512], copied[2][512];
    int64_t actual = 0;
    make_frames_wh(at(beside, "beside.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0mp2\0"), 4000000, FRAMES, 16, 16);
    at(copied[0], "plain.mkv");
    at(copied[1], "worded.mkv");
    for (size_t i = 0; i < FF_ARRAY_ELEMS(films); i++) {
        const char *encoder = films[i].names != NULL ? films[i].names + 5 : "mpeg4"; // behind "avi" and no format of the pictures
        if (!pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1)) {
            printf("skipped: AVI with text, %s encoder not in this build\n", encoder);
            continue;
        }
        at(film, "film.avi");
        if (films[i].names == NULL) {
            make_undated(film, (int)films[i].len, 1, beside);
        } else if (films[i].frames == 0) {
            make_sparse(film, films[i].names, films[i].len, 600);
        } else {
            make_frames(film, films[i].names, films[i].len, 4000000, films[i].frames);
        }
        make_edited(at(plain, "plain.avi"), film, (worded_t){0, 0, {0, 0}, 0, 0}, films[i].is);
        const int32_t copies = copy(plain, copied[0], U, U, &actual); // MPEG with B pictures says too little for that
        CHECK(copies == 0 || copies == PION_FFMPEG_E_NO_TIMES);
        for (int k = 0; k < films[i].ways; k++) {
            const worded_t how = ways[k];
            const int by = how.first ? how.n : 0, is_text = how.version == 2;
            // With a clock of its own a text does not lead to the beginning, and its first subtitles are lost where the film begins later.
            const int texts = how.clock > 0 && films[i].is.late[0] > 1 ? -1 : is_text ? CUES * how.n : how.n;
            if (!takes(PLAIN, (int)i * MOST + k, 3)) {
                continue;
            }
            make_edited(at(worded, "worded.avi"), film, how, films[i].is);
            // To open it costs for each text no more than a packet of the pictures, one of the sound, and itself, for the second one the
            // subtitles of the first as well, one more where FFmpeg does not know it for a text, and up to two more in file order.
            CHECK(read_to_open(worded) - read_to_open(plain) <= 3 * how.n + CUES * (how.n - 1) + !is_text + 2);
            words_leave(worded, plain, by, 0, U, texts);
            words_leave(worded, plain, by, 1, U, 0);
            words_do_not_show(worded, plain, by);
            EQ(copy(worded, copied[1], U, U, &actual), copies);
            if (copies == 0) {
                words_leave(copied[1], copied[0], by, 0, U, is_text ? texts : 0);
                CHECK(unlink(copied[1]) == 0);
            }
            CHECK(unlink(worded) == 0);
        }
        CHECK(unlink(film) == 0 && unlink(plain) == 0 && (copies != 0 || unlink(copied[0]) == 0));
    }
    // A text whose clock begins later (`begins`): on the way to it FFmpeg may come by another text (emitting its first cue early, a
    // misordered trailing chunk, or EOF) or, with empty chunks / a finer clock (`sparse`), one later packet of another stream before `st`
    // is due.
    static const struct {
        worded_t how;
        uint32_t begins; // of 90000 in a second
        int sparse;
    } late[] = {
        {{2, 0, {1, 20}, 2, 0}, 36000, 0},   {{2, 0, {0, 20}, 2, 0}, 27000, 0}, {{2, 1, {60, AT_THE_END}, 2, 0}, 90000, 0},
        {{2, 0, {20, 20}, 2, 0}, 90000, 0},  {{2, 0, {0, 20}, 2, 0}, 22500, 1}, {{2, 0, {1, 20}, 2, 0}, 22500, 1},
        {{1, 0, {0, 0}, 2, 0}, 22500, 1},
    };
    int built_sparse = -1;
    for (size_t k = 0; k < FF_ARRAY_ELEMS(late); k++) {
        if (late[k].sparse != built_sparse) {
            built_sparse = late[k].sparse;
            if (built_sparse) {
                make_sparse(film, NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), 600);
            } else {
                make_frames(film, NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), 4000000, 100);
            }
            make_worded(plain, film, (worded_t){0, 0, {0, 0}, 0, 0});
        }
        const int by = late[k].how.first ? late[k].how.n : 0;
        make_worded(worded, film, late[k].how);
        int64_t len = 0, i = 0;
        uint8_t *bytes = slurp(worded, &len);
        while (i + 32 < len && memcmp(bytes + i, "txts", 4) != 0) {
            i++;
        }
        CHECK(i + 32 < len);
        AV_WL32(bytes + i + 20, 1);
        AV_WL32(bytes + i + 24, 90000);
        AV_WL32(bytes + i + 28, late[k].begins);
        rewrite(worded, bytes, (size_t)len);
        free(bytes);
        words_leave(worded, plain, by, 0, U, late[k].how.n * CUES);
        words_leave(worded, plain, by, 1, U, 0);
        words_do_not_show(worded, plain, by);
    }
    CHECK(unlink(film) == 0 && unlink(plain) == 0 && unlink(worded) == 0);
    CHECK(unlink(beside) == 0);
    // Interleaved AVI with GAB2 text subtitles placed behind the first chunk of each other stream (and
    // at start / end): `pion_ffmpeg_subtitles` and single-stream `PacketReader` must read every cue,
    // while audio-only `PacketReader` seeks still keep video discarded so seeking lands on what is playing.
    {
        static const struct {
            int seconds, cues, with_sound, place;
        } cases[] = {
            {60, 29, 1, 1},
            {60, 29, 0, 1},
            {600, 299, 1, 1},
            {60, 29, 1, 0},
            {60, 29, 1, 2},
        };
        char cued[512];
        at(cued, "cued.avi");
        for (size_t ci = 0; ci < FF_ARRAY_ELEMS(cases); ci++) {
            const int want = cases[ci].cues, sub_idx = cases[ci].with_sound ? 2 : 1;
            make_cued_avi(cued, cases[ci].seconds, want, cases[ci].with_sound, cases[ci].place);
            said_t got_cues[320];
            uint8_t *cue_buf = NULL;
            EQ(read_cues_of(cued, sub_idx, got_cues, 320, &cue_buf), want);
            EQ(got_cues[0].start, 2000000);
            EQ(got_cues[0].end, 3000000);
            CHECK(strcmp(got_cues[0].text, "Cue 1") == 0);
            EQ(got_cues[want - 1].start, (int64_t)want * 2000000);
            EQ(got_cues[want - 1].end, (int64_t)(want * 2 + 1) * 1000000);
            char last_txt[32];
            snprintf(last_txt, sizeof(last_txt), "Cue %d", want);
            CHECK(strcmp(got_cues[want - 1].text, last_txt) == 0);
            pion_ffmpeg_free(cue_buf);

            const int64_t ph = pion_ffmpeg_inspect_open(cued, (int64_t)strlen(cued), NULL, 0, 0, sub_idx, U, U, 0);
            CHECK(ph > 0);
            int64_t pinfo[8], pkts = 0, last_pts = -1;
            int32_t prc;
            while ((prc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) > 0) {
                EQ(pinfo[0], sub_idx);
                EQ(pinfo[1], PION_FFMPEG_KIND_SUBTITLE);
                if (pkts == 0) {
                    EQ(pinfo[2], 2000000);
                }
                last_pts = pinfo[2];
                pkts++;
            }
            EQ(prc, 0);
            EQ(pkts, want);
            EQ(last_pts, (int64_t)want * 2000000);
            EQ(pion_ffmpeg_inspect_close(ph), 0);
            CHECK(unlink(cued) == 0);
        }
        // Audio-only PacketReader on an AVI with a long video GOP must keep video discarded so seeking
        // by `start_us` begins with the audio packet playing at `start_us` (neither jumping back to the
        // opening video keyframe nor skipping past `start_us`).
        if (pion_ffmpeg_has_codec("mpeg4", 5, 1)) {
            char long_gop[512];
            make_frames_wh(at(long_gop, "long_gop.avi"),
                           NAMES("avi\0\0mpeg4\0\0g=200\nsc_threshold=1000000000\0pcm_s16le\0"),
                           4000000, 150, 16, 16);
            const int64_t target_us = 3000000;
            const int64_t ph = pion_ffmpeg_inspect_open(long_gop, (int64_t)strlen(long_gop), NULL, 0, 0, 1, target_us, U, 0);
            CHECK(ph > 0);
            int64_t pinfo[8];
            EQ(pion_ffmpeg_inspect_next_packet(ph, pinfo), 1);
            EQ(pinfo[0], 1);
            CHECK(pinfo[2] <= target_us && pinfo[4] > 0 && pinfo[2] + pinfo[4] > target_us);
            EQ(pion_ffmpeg_inspect_close(ph), 0);
            CHECK(unlink(long_gop) == 0);
        }
    }
}

// Some films FFmpeg reads in the order of the file, where nothing is lost: out of a pipe, where the text lies among packets of its time, and
// without an index. Nobody may go back in one with chunks that the index does not have, for no jump leads to those. Behind a jump back FFmpeg
// comes by the text once more, and nobody hears of that: neither of the chunk nor of a subtitle that came already.
static void test_avi_text_left(void) {
    // What the index lacks. The late one begins at 1 s with its sound. By that in the header the first picture lies before all that is indexed.
    enum { WHOLE, NO_PICTURES, NO_PICTURES_LATE, NO_PICTURES_IN_HEADER, NO_SOUND, NO_INDEX, KINDS };
    char film[512], path[2][512];
    uint8_t *bytes = NULL;
    int64_t len = 0;
    at(path[0], "plain.avi");
    at(path[1], "worded.avi");
    make(at(film, "film.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), 4000000);
#if !defined(_WIN32)
    make_worded(path[0], film, (worded_t){0, 0, {0, 0}, 0, 0});
    make_worded(path[1], film, (worded_t){2, 0, {40, 40}, 2, 0});
    bytes = slurp(path[1], &len);
    source_t pipe;
    open_from(&pipe, FROM_PIPE, bytes, len, "", "avi");
    const int64_t a = reader(path[0], 1, 1);
    CHECK(a > 0 && pipe.r > 0);
    expect_moved(a, pipe.r, 0, READ_ON);
    EQ(pion_ffmpeg_reader_close(a), 0);
    close_from(&pipe);
    free(bytes);
#endif
    for (int kind = WHOLE; kind < KINDS; kind++) {
        const int late = kind == NO_PICTURES_LATE;
        const worded_t how = {kind == NO_INDEX ? 2 : 1, 0, {40, 40}, 2, late ? 90000 : 0};
        for (int k = 0; k < 2; k++) {
            make_edited(path[k], film, k == 0 ? (worded_t){0, 0, {0, 0}, 0, 0} : how, (edited_t){.late = {0, late}});
            bytes = slurp(path[k], &len);
            uint8_t *e = indexed_first(bytes, len);
            if (kind == NO_INDEX) {
                memcpy(e - 8, "JUNK", 4);
            } else if (kind == NO_PICTURES_IN_HEADER) {
                index_to_header(bytes, len, 0);
            }
            const char *lacks = kind == NO_PICTURES || kind == NO_PICTURES_LATE ? "00dc" : kind == NO_SOUND ? "01wb" : "    ";
            for (; e + 16 <= bytes + len; e += 16) {
                e[0] = memcmp(e, lacks, 4) == 0 ? '9' : e[0]; // there is no stream 90 or 91
            }
            rewrite(path[k], bytes, (size_t)len);
            free(bytes);
        }
        CHECK(read_to_open(path[1]) - read_to_open(path[0]) <= 5); // it does not look for the text in all of the film
        words_leave(path[1], path[0], 0, 0, U, CUES * how.n);
        words_leave(path[1], path[0], 0, 1, U, 0);
        if (kind < NO_PICTURES || kind > NO_PICTURES_IN_HEADER) {
            words_leave(path[1], path[0], 0, 0, 1, CUES * how.n);
            words_do_not_show(path[1], path[0], 0);
        }
    }
    const int64_t r = reader(path[1], 1, 1);
    CHECK(r > 0);
    for (int i = 0; i < 2; i++) { // it has no tag, neither before FFmpeg met it nor behind that
        uint8_t *tag = NULL, *out = NULL;
        int64_t info[16];
        EQ(pion_ffmpeg_reader_codec_tag(r, 2, &tag), 0);
        CHECK(tag == NULL);
        while (pion_ffmpeg_reader_next(r, &out, info) > 0) {
            pion_ffmpeg_free(out);
        }
        EQ(pion_ffmpeg_reader_seek(r, 0), 0);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    // Transcoder mapping only the AVI subtitle stream (`0:s:0`) must copy every cue (whole film and
    // mid-film 20 s..40 s cut), and mapping `audio + subtitle` from a start time must seek on audio just
    // like audio-only so sound begins at the cut rather than snapping to a video keyframe.
    {
        char cued[512], sub_mkv[512], cut_mkv[512];
        make_cued_avi(at(cued, "tc_cued.avi"), 60, 29, 1, 1);
        EQ(tc_one(cued, 0, 0, (tc_out_t){.path = at(sub_mkv, "tc_sub.mkv"), .format = "matroska", .maps = {"0:s:0"}}), 0);
        said_t got_cues[64];
        uint8_t *cue_buf = NULL;
        EQ(read_cues_of(sub_mkv, 0, got_cues, 64, &cue_buf), 29);
        EQ(got_cues[0].start, 2000000);
        EQ(got_cues[28].start, 58000000);
        pion_ffmpeg_free(cue_buf);

        EQ(tc_one(cued, 20000, 40000, (tc_out_t){.path = at(cut_mkv, "tc_cut.mkv"), .format = "matroska", .maps = {"0:s:0"}}), 0);
        EQ(read_cues_of(cut_mkv, 0, got_cues, 64, &cue_buf), 10);
        EQ(got_cues[0].start, 0);
        EQ(got_cues[9].start, 18000000);
        pion_ffmpeg_free(cue_buf);
        CHECK(unlink(cued) == 0 && unlink(sub_mkv) == 0 && unlink(cut_mkv) == 0);

        if (pion_ffmpeg_has_codec("mpeg4", 5, 1) && pion_ffmpeg_has_codec("mp2", 3, 1)) {
            char lg_film[512], lg_worded[512], a_only[512], a_sub[512];
            make_frames_wh(at(lg_film, "tc_lg.avi"),
                           NAMES("avi\0\0mpeg4\0\0g=200\nsc_threshold=1000000000\0mp2\0"),
                           4000000, 150, 16, 16);
            make_edited(at(lg_worded, "tc_lg_w.avi"), lg_film, (worded_t){1, 0, {2, 0}, 2, 0}, (edited_t){0});
            EQ(tc_one(lg_worded, 3000, 5000,
                      (tc_out_t){.path = at(a_only, "tc_a_only.mkv"), .format = "matroska", .audio = "pcm_s16le", .maps = {"0:a:0"}}),
               0);
            EQ(tc_one(lg_worded, 3000, 5000,
                      (tc_out_t){.path = at(a_sub, "tc_a_sub.mkv"),
                                 .format = "matroska",
                                 .audio = "pcm_s16le",
                                 .maps = {"0:a:0", "0:s:0"}}),
               0);
            tc_seen_t sa, sas;
            tc_see(a_only, &sa);
            tc_see(a_sub, &sas);
            EQ(sas.samples, sa.samples);
            EQ(sas.sound_us, sa.sound_us);
            CHECK(sa.samples > 0 && memcmp(sas.pcm, sa.pcm, (size_t)sa.samples * sizeof(*sa.pcm)) == 0);
            free(sa.pcm);
            free(sas.pcm);
            CHECK(unlink(lg_film) == 0 && unlink(lg_worded) == 0 && unlink(a_only) == 0 && unlink(a_sub) == 0);
        }
    }
    // Two text streams whose first cues start at 00:00:00,000 in a >5 MiB AVI: opening via a seekable feed must not buffer `probesize`
    // bytes of video per text stream, neither during `avi_meet_text` nor afterwards, when the first cue of a text comes whose chunk is the
    // last of the file (`last`).
    for (int last = 0; last < 2; last++) {
        static const char ZERO_SRT[] = "1\n00:00:00,000 --> 00:00:00,400\nZero\n\n2\n00:00:01,000 --> 00:00:01,400\nOne\n\n";
        enum { ZLEN = sizeof(ZERO_SRT) - 1, ZW = 320, ZH = 240, ZN = 30 };
        AVFormatContext *out = NULL;
        AVPacket *pkt = av_packet_alloc();
        CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, "avi", path[1]) >= 0);
        AVStream *vs = avformat_new_stream(out, NULL);
        CHECK(vs != NULL);
        vs->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        vs->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
        vs->codecpar->format = AV_PIX_FMT_BGR24;
        vs->codecpar->bits_per_coded_sample = 24;
        vs->codecpar->width = ZW;
        vs->codecpar->height = ZH;
        vs->time_base = (AVRational){1, FPS};
        for (int t = 0; t < 2; t++) {
            AVStream *ss = avformat_new_stream(out, NULL);
            CHECK(ss != NULL);
            ss->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
            ss->codecpar->codec_id = AV_CODEC_ID_MJPEG;
            ss->codecpar->width = ss->codecpar->height = 16;
            ss->time_base = (AVRational){1, FPS};
        }
        CHECK(avio_open(&out->pb, path[1], AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
        for (int n = 0; n <= ZN; n++) {
            for (int t = 0; t < 2; t++) {
                if (n == (t == 1 && last ? ZN : 5)) {
                    CHECK(av_new_packet(pkt, 25 + ZLEN) >= 0);
                    uint8_t *p = pkt->data;
                    memcpy(p, "GAB2", 5);
                    AV_WL16(p + 5, 2);
                    AV_WL32(p + 7, 8);
                    memcpy(p + 11, "e\0n\0g\0\0", 8);
                    AV_WL16(p + 19, 4);
                    AV_WL32(p + 21, ZLEN);
                    memcpy(p + 25, ZERO_SRT, ZLEN);
                    pkt->stream_index = 1 + t;
                    pkt->pts = pkt->dts = 0;
                    pkt->flags = AV_PKT_FLAG_KEY;
                    CHECK(av_write_frame(out, pkt) >= 0);
                    av_packet_unref(pkt);
                }
            }
            if (n == ZN) {
                break;
            }
            CHECK(av_new_packet(pkt, ZW * ZH * 3) >= 0);
            memset(pkt->data, n * 7, (size_t)(ZW * ZH * 3));
            pkt->stream_index = 0;
            pkt->pts = pkt->dts = n;
            pkt->flags = AV_PKT_FLAG_KEY;
            CHECK(av_write_frame(out, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(out) >= 0);
        avio_closep(&out->pb);
        avformat_free_context(out);
        av_packet_free(&pkt);
        bytes = slurp(path[1], &len);
        int seen_strh = 0;
        for (int64_t i = 0; i + 16 < len; i++) {
            if (memcmp(bytes + i, "strh", 4) == 0) {
                if (seen_strh >= 1) {
                    memcpy(bytes + i + 8, "txts\0\0\0\0", 8);
                }
                seen_strh++;
            }
        }
        for (int64_t i = 0; i + 4 <= len; i++) {
            if (bytes[i] == '0' && (bytes[i + 1] == '1' || bytes[i + 1] == '2') && bytes[i + 2] == 'd' && bytes[i + 3] == 'c') {
                bytes[i + 2] = 't';
                bytes[i + 3] = 'x';
            }
        }
        CHECK(len > 6 * (1 << 20));
        pthread_t th;
        server_t sv;
        server(bytes, len, 32768, 60000, &th, &sv);
        int64_t fr = pion_ffmpeg_reader_open_feed(sv.feed, say_input(1, 0, ""));
        CHECK(fr > 0);
        EQ(pion_ffmpeg_reader_close(fr), 0);
        pion_ffmpeg_feed_close(sv.feed);
        pthread_join(th, NULL);
        CHECK(sv.sent < 2 * (1 << 20));
        // Also verify both text streams' 2 cues are still read cleanly via PacketReader.
        rewrite(path[1], bytes, (size_t)len);
        free(bytes);
        static read_on_t got_z[READ_ON];
        const int nz = read_on_all(path[1], 0, U, U, got_z);
        int z_vid = 0, z_s1 = 0, z_s2 = 0;
        for (int i = 0; i < nz; i++) {
            z_vid += got_z[i].info[0] == 0;
            z_s1 += got_z[i].info[0] == 1;
            z_s2 += got_z[i].info[0] == 2;
        }
        EQ(z_vid, ZN);
        EQ(z_s1, 2);
        EQ(z_s2, 2);
    }
    CHECK(unlink(film) == 0 && unlink(path[0]) == 0 && unlink(path[1]) == 0);
}

// How bright the `i`-th picture is of a film whose colours change on its way.
enum { COLOURED = 12, COLOURED_ANEW = 6 };
static int coloured(int i) { return 40 + 60 * (i % 3) + (i < COLOURED_ANEW ? 0 : 20); }

// Such a film, with so many bits for a pixel. FFmpeg writes the uppermost row first. As others write it, the lowest one comes first
// (`turned`), and then FFmpeg has a word behind the colours of the header.
static void make_coloured(const char *path, int bits, int turned) {
    enum { SIDE = 16 };
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, "avi", path) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    st->codecpar->format = AV_PIX_FMT_PAL8;
    st->codecpar->bits_per_coded_sample = bits;
    st->codecpar->width = st->codecpar->height = SIDE;
    st->time_base = (AVRational){1, FPS};
    if (turned >= 2) {
        // Pre-seed strf with palette + trailing "BottomUp\0" marker(s):
        // turned == 2/3: 2 or 3 words (avienc strips one and writes the rest into strf; avidec appends one more on read);
        // turned == 4: 1 word + a trailing zero byte with height=-SIDE and biSize=40 (RIFF-padded marker).
        const int pal = 4 << bits;
        const int extra = turned == 4 ? 10 : 9 * turned;
        st->codecpar->extradata = av_mallocz((size_t)(pal + extra + AV_INPUT_BUFFER_PADDING_SIZE));
        CHECK(st->codecpar->extradata != NULL);
        for (int k = 0; k < 3; k++) {
            AV_WN32(st->codecpar->extradata + 4 * (1 + k), 0xFFU << 24 | (uint32_t)coloured(k) * 0x010101);
        }
        if (turned == 4) {
            memcpy(st->codecpar->extradata + pal, "BottomUp", 9);
            st->codecpar->extradata[pal + 9] = 0;
        } else {
            for (int w = 0; w < turned; w++) {
                memcpy(st->codecpar->extradata + pal + 9 * w, "BottomUp", 9);
            }
        }
        st->codecpar->extradata_size = pal + extra;
    }
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i < COLOURED; i++) {
        const int size = SIDE * SIDE * bits / 8;
        CHECK(av_new_packet(pkt, size) >= 0);
        memset(pkt->data, (1 + i % 3) * (bits == 4 ? 0x11 : 1), (size_t)size);
        uint8_t *colours = av_packet_new_side_data(pkt, AV_PKT_DATA_PALETTE, AVPALETTE_SIZE);
        CHECK(colours != NULL);
        memset(colours, 0, AVPALETTE_SIZE);
        for (int k = 0; k < 3; k++) {
            AV_WN32(colours + 4 * (1 + k), 0xFFU << 24 | (uint32_t)coloured(i / COLOURED_ANEW * COLOURED_ANEW + k) * 0x010101);
        }
        pkt->pts = pkt->dts = i;
        pkt->flags = AV_PKT_FLAG_KEY;
        CHECK(av_write_frame(out, pkt) >= 0);
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
    if (turned >= 1 && turned <= 4) {
        int64_t len = 0, i = 0;
        uint8_t *bytes = slurp(path, &len);
        while (i + 20 < len && memcmp(bytes + i, "strf", 4) != 0) {
            i++;
        }
        CHECK(i + 20 < len && (int32_t)AV_RL32(bytes + i + 16) == (turned == 2 || turned == 3 ? SIDE : -SIDE));
        if (turned == 1) {
            AV_WL32(bytes + i + 16, SIDE);
        } else if (turned == 4) {
            AV_WL32(bytes + i + 8, 40);
        } else { // the header counts the word(s), as FFmpeg's did before 3.0, or FFmpeg itself takes the colours from the wrong place
            AV_WL32(bytes + i + 8, (uint32_t)(40 + (4 << bits) + 9 * (turned - 1)));
        }
        rewrite(path, bytes, (size_t)len);
        free(bytes);
    }
}

// From its picture `from` on, at which the reader is, the film shows those from `is` on.
static void are_coloured(int64_t r, int from, int is) {
    int64_t info[16];
    int grey = 0;
    uint8_t red[4];
    for (; is < COLOURED; from++, is++) {
        EQ(picture(r, info, &grey, red), 1);
        EQ(info[1], from * 40000);
        CHECK(near(grey, coloured(is), 1));
    }
    EQ(picture(r, info, &grey, red), 0);
}

// Pictures with a byte for each pixel have the colours of the film behind a jump too, and before and behind the change of them that the
// reader met. So has a copy that begins amid the film. Beside a text they are read by the index, by which FFmpeg never meets the change.
static void test_avi_colours(void) {
    char path[512], out[512];
    int64_t actual = 0, info[16];
    int grey = 0;
    uint8_t red[4];
    for (int way = 0; way < 3; way++) {
        make_coloured(at(path, "coloured.avi"), way == 2 ? 4 : 8, way > 0);
        int64_t r = reader(path, 1, 0);
        CHECK(r > 0);
        are_coloured(r, 0, 0);
        for (int to = COLOURED - 1; to >= 0; to--) {
            EQ(pion_ffmpeg_reader_seek(r, to * 40000), 0);
            are_coloured(r, to, to);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        for (int to = 1; to < COLOURED_ANEW; to++) { // before anything was read
            r = reader(path, 1, 0);
            CHECK(r > 0);
            EQ(pion_ffmpeg_reader_seek(r, to * 40000), 0);
            are_coloured(r, to, to);
            EQ(pion_ffmpeg_reader_close(r), 0);
            EQ(copy(path, at(out, "copied.avi"), to * 40000, U, &actual), 0);
            r = reader(out, 1, 0);
            CHECK(r > 0);
            are_coloured(r, 0, to);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        make_worded(out, path, (worded_t){1, 0, {0, 0}, 2, 0});
        r = reader(out, 1, 0);
        CHECK(r > 0);
        for (int i = 0; i < COLOURED_ANEW; i++) {
            EQ(picture(r, info, &grey, red), 1);
            EQ(info[1], i * 40000);
            CHECK(near(grey, coloured(i), 1) && near(red[0], coloured(i), 1) && near(red[2], coloured(i), 1));
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    // Two trailing "BottomUp\0" words (one in strf, one appended by FFmpeg): `avi_colours_of` must strip both so jumping back past a
    // palette change still recovers the exact header palette. Also check three "BottomUp\0" words (3) and a RIFF-padded "BottomUp\0\0"
    // word with biSize=40 (4) beside a text subtitle (where `avi_meet_text` jumps before the first picture so `avi_colours_of` supplies
    // the palette directly).
    make_coloured(at(path, "coloured.avi"), 8, 2);
    {
        int64_t r = reader(path, 1, 0);
        CHECK(r > 0);
        are_coloured(r, 0, 0);
        for (int to = COLOURED_ANEW - 1; to >= 0; to--) {
            EQ(pion_ffmpeg_reader_seek(r, to * 40000), 0);
            are_coloured(r, to, to);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    for (int extra = 3; extra <= 4; extra++) {
        make_coloured(at(path, "coloured.avi"), 8, extra);
        make_worded(out, path, (worded_t){1, 0, {0, 0}, 2, 0});
        // `make_worded` remuxes through FFmpeg, which only strips one "BottomUp\0" when reading `path`'s palette side data and therefore
        // writes a shifted palette into `out`'s strf. Restore the header palette and `biSize` in `out` while keeping its trailing words.
        int64_t len = 0, off = 0;
        uint8_t *bytes = slurp(out, &len);
        while (off + 48 + AVPALETTE_SIZE + 9 <= len && memcmp(bytes + off, "strf", 4) != 0) {
            off++;
        }
        CHECK(off + 48 + AVPALETTE_SIZE + 9 <= len && memcmp(bytes + off + 48 + AVPALETTE_SIZE, "BottomUp", 9) == 0);
        AV_WL32(bytes + off + 8, extra == 4 ? 40U : (uint32_t)(40 + AVPALETTE_SIZE + 18));
        memset(bytes + off + 48, 0, AVPALETTE_SIZE);
        for (int k = 0; k < 3; k++) {
            AV_WL32(bytes + off + 48 + 4 * (1 + k), (uint32_t)coloured(k) * 0x010101);
        }
        rewrite(out, bytes, (size_t)len);
        free(bytes);
        int64_t r = reader(out, 1, 0);
        CHECK(r > 0);
        for (int i = 0; i < COLOURED_ANEW; i++) {
            EQ(picture(r, info, &grey, red), 1);
            EQ(info[1], i * 40000);
            CHECK(near(grey, coloured(i), 1) && near(red[0], coloured(i), 1) && near(red[2], coloured(i), 1));
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    CHECK(unlink(path) == 0 && unlink(out) == 0);
}
#undef U
