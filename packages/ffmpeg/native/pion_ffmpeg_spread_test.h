// Films in Matroska whose streams lie apart in the file. An encoder that waits for more pictures gives out those of a slow
// video long after their time, those that B-pictures need lie before it, and a program that waits until each stream has begun
// writes what it has of the others one stream behind the other. A copy of a part has to show all that the part shows, and to
// have its sound. A part of `pion_ffmpeg_test.c`, included once, behind its helpers.

enum { NO_INDEX = 1, NO_NOTES = 2, ONE_CUED = 4, AT_END = 1000000 };

// A stream of such a film: `n` packets of `ms` each, the first one at `from`. Each lies in the file where the times of the
// others are `behind` ms past the one at which it is decoded.
typedef struct {
    const char *with; // what the encoder of its pictures is told, or "h264": those of a film with B-pictures; NULL = it is sound
    int n, ms, from, behind;
} strand_t;

typedef struct {
    int64_t at; // where in the file, in ms
    int nth;    // of all that came
    AVPacket *pkt;
} lying_t;

static int by_lying(const void *a, const void *b) {
    const lying_t *x = a, *y = b;
    return x->at != y->at ? (x->at > y->at) - (x->at < y->at) : x->nth - y->nth;
}

// Has a file say no more how long each stream lasts, or its index nothing of the second one.
static void unsay(const char *path, int how) {
    int64_t len = 0, cues = 0;
    uint8_t *data = slurp(path, &len);
    for (int64_t i = 0; i + 8 <= len; i++) {
        cues = AV_RB32(data + i) == 0x1C53BB6B ? i : cues; // the beginning of the file names it too
        if ((how & NO_NOTES) != 0 && memcmp(data + i, "DURATION", 8) == 0) {
            data[i + 7] = 'X';
        }
    }
    CHECK(cues > len / 2);
    for (int64_t i = cues; (how & ONE_CUED) != 0 && i + 3 <= len; i++) {
        if (memcmp(data + i, "\xF7\x81\x02", 3) == 0) {
            data[i + 2] = 9;
        }
    }
    put_file(path, data, len);
    free(data);
}

// The file with the packets of a stream, the `nth` of its film. Several films have the same, which is made once.
static const char *strand_path(const strand_t *of, int nth, char *path) {
    char name[80];
    const char *with = of->with == NULL ? "" : of->with;
    snprintf(name, sizeof(name), "strand-%llx-%d-%d.mp4", (unsigned long long)sum_of((const uint8_t *)with, (int)strlen(with)), of->n, nth > 0);
    return at(path, name);
}

static const char *made_of(const strand_t *of, int nth, char *path) {
    char names[128] = "mp4\0\0mpeg4\0";
    const char *with = of->with == NULL ? "" : of->with;
    if (access(strand_path(of, nth, path), F_OK) == 0) {
        return path;
    }
    if (of->with == NULL) {
        int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0,
                                                                        [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
        static int16_t pcm[1152 * 2];
        int64_t w = writer(path, NAMES("mp4\0\0\0\0\0mp2\0"), cfg);
        CHECK(w > 0);
        for (int k = 0; k < of->n + 2; k++) {
            sound(pcm, k * 1152, 1152);
            EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        return path;
    }
#if !WITH_TSAN
    if (strcmp(with, "h264") == 0) {
        put_file(path, OPEN_GOP_H264_MP4, sizeof(OPEN_GOP_H264_MP4));
        return path;
    }
#endif
    const int len = 13 + snprintf(names + 12, sizeof(names) - 20, "%s", with);
    memcpy(names + len, "mp2\0", 5);
    make_frames_wh(path, names, len + 5, 2000000, of->n, nth == 0 ? W : VIDEO_WIDE, nth == 0 ? H : 32);
    return path;
}

static void make_spread(const char *path, const strand_t *list, int how) {
    static lying_t all[4096];
    int n = 0;
    AVFormatContext *out = NULL;
    CHECK(avformat_alloc_output_context2(&out, NULL, NULL, path) >= 0);
    for (int s = 0; s < 3 && list[s].n > 0; s++) {
        const strand_t *of = &list[s];
        const int sound = of->with == NULL;
        char from[512];
        AVFormatContext *in = NULL;
        EQ(avformat_open_input(&in, made_of(of, s, from), NULL, NULL), 0);
        CHECK(avformat_find_stream_info(in, NULL) >= 0);
        const AVStream *its = in->streams[0];
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, its->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->codecpar->initial_padding = 0; // not all versions of FFmpeg count from behind that
        st->time_base = (AVRational){1, 1000};
        st->avg_frame_rate = sound ? (AVRational){0, 1} : (AVRational){1000, of->ms};
        for (int k = 0; k < of->n;) {
            AVPacket *pkt = av_packet_alloc();
            CHECK(pkt != NULL && av_read_frame(in, pkt) >= 0 && n < (int)(sizeof(all) / sizeof(all[0])));
            if (pkt->stream_index != 0) {
                av_packet_free(&pkt);
                continue;
            }
            const AVRational each = sound ? (AVRational){0, 1} : av_inv_q(its->avg_frame_rate);
            pkt->pts = of->from + of->ms * (sound ? k : av_rescale_q(pkt->pts, its->time_base, each));
            pkt->dts = sound ? pkt->pts : of->from + of->ms * av_rescale_q(pkt->dts, its->time_base, each);
            pkt->duration = of->ms;
            pkt->stream_index = s;
            pkt->pos = -1;
            all[n] = (lying_t){.at = pkt->dts + of->behind, .nth = n, .pkt = pkt};
            n++;
            k++;
        }
        avformat_close_input(&in);
    }
    qsort(all, (size_t)n, sizeof(all[0]), by_lying);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0);
    out->pb->seekable = (how & NO_INDEX) != 0 ? 0 : out->pb->seekable; // then nothing can be written there later on
    CHECK(avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i < n; i++) {
        av_packet_rescale_ts(all[i].pkt, (AVRational){1, 1000}, out->streams[all[i].pkt->stream_index]->time_base);
        CHECK(av_write_frame(out, all[i].pkt) >= 0);
        av_packet_free(&all[i].pkt);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    if ((how & (NO_NOTES | ONE_CUED)) != 0) {
        unsay(path, how);
    }
}

static int32_t copy_spread(int api, const char *from, const char *to, int streams, int from_ms, int to_ms, int hide, int64_t *zero) {
    static const char *const each[] = {"0:0", "0:1", "0:2"};
    if (api == 0) {
        int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
        int32_t rc = pion_ffmpeg_remux_add(h, from, (int64_t)strlen(from), NULL, 0, from_ms * INT64_C(1000),
                                           to_ms > 0 ? to_ms * INT64_C(1000) : PION_FFMPEG_UNKNOWN, hide ? PION_FFMPEG_CLIP_HIDE : 0, zero);
        rc = rc == 0 ? run(h) : rc;
        EQ(pion_ffmpeg_remux_close(h), 0);
        return rc;
    }
    tc_out_t o = {.path = to, .video = "copy", .audio = "copy"};
    for (int i = 0; i < streams; i++) {
        o.maps[i] = each[i];
    }
    return hide ? tc_hiding(from, from_ms, to_ms, o) : tc_one(from, from_ms, to_ms, o);
}

// The part from `from` to `to` (ms) of a film, by one of both ways. `most`: so many packets are read for that; 0 = nobody
// counts.
static void try_spread(const media_t *film, const char *path, const strand_t *list, int api, int from, int to, int hide, int most, const char *name) {
    static view_t want[2], got;
    const int64_t start = film->f->start_time, end = to > 0 ? to * INT64_C(1000) : INT64_MAX / 2; // `start`: of the streams FFmpeg meets first
    const int streams = (int)film->f->nb_streams, hides = strstr(name, ".mp4") != NULL;
    // Or else with all of the picture that is on then, a plain one at a keyframe.
    int64_t begin = api == 1 && hide ? from * INT64_C(1000) : from == 0 ? 0 : INT64_MIN / 4;
    for (int i = 0; i < count(film, 0) && !(api == 1 && hide); i++) {
        const pkt_t *p = nth_packet(film, 0, i);
        begin = (hide || p->key) && p->pts - start <= from * INT64_C(1000) ? FFMAX(begin, p->pts - start) : begin;
    }
    const int64_t since = begin;
    const int early = api == 1 && begin < 0; // it was on before the film began: a transcoder shows it from there on
    begin = early ? 0 : begin;
    char out[512];
    int lacks = 0;
    for (int v = 0; v < 2; v++) {
        int64_t first = INT64_MAX;
        want[v].n = 0;
        if (list[v].with == NULL) {
            continue;
        }
        for (int i = 0; i < count(film, v); i++) {
            const pkt_t *p = nth_packet(film, v, i);
            // Of a plain one each video has a keyframe of its own, in an MP4 one that is still on.
            first = p->key && (from == 0 || p->pts - start + (hides ? list[v].ms * INT64_C(1000) : 1) > since) ? FFMIN(first, p->pts) : first;
        }
        int shows = 0;
        for (int i = 0; i < count(film, v); i++) {
            const pkt_t *p = nth_packet(film, v, i);
            const int64_t is_at = p->pts - start - begin;
            const int is_on = is_at + list[v].ms * INT64_C(1000) > 0 && is_at < end - begin;
            shows |= is_on;
            if (is_on && (hide || p->pts >= first)) {
                put_view(&want[v], i, hides || early ? FFMAX(is_at, 0) : is_at, 0);
            }
        }
        lacks |= shows && want[v].n == 0;
    }
    int64_t zero = begin;
    const int before = READ();
    const int32_t rc = copy_spread(api, path, at(out, name), streams, from, to, hide, &zero);
    const int read = READ() - before;
    if (rc != (lacks ? PION_FFMPEG_E_COPY_KEY : 0) || (rc == 0 && zero != begin) || (most > 0 && read > most)) {
        fprintf(stderr, "%s by %d, %d to %d ms: %d, begins at %lld, reads %d packets\n", path, api, from, to, rc, (long long)zero, read);
        exit(1);
    }
    if (rc != 0) {
        no_trace(name);
        return;
    }
    media_t *o = load(out);
    const int64_t moved = hides ? 0 : nth_packet(o, 0, 0)->pts - want[0].at[0]; // Matroska has no times before 0
    for (int v = 0; v < 2 && list[v].with != NULL; v++) {
        got.n = 0;
        for (int i = 0; i < o->n; i++) { // whichever stream that is: how wide one of MPEG-4 is, FFmpeg knows only once it has read of it
            for (int k = 0; !o->p[i].skip && k < count(film, v); k++) {
                if (nth_packet(film, v, k)->sum == o->p[i].sum) {
                    put_view(&got, k, o->p[i].pts - moved, 0);
                }
            }
        }
        const char *wrong = differs(&want[v], &got, to > 0 ? end - begin : INT64_MAX);
        if (wrong != NULL) {
            fprintf(stderr, "%s by %d, video %d, %d to %d ms: %s\n", path, api, v + 1, from, to, wrong);
            for (int i = 0; i < want[v].n || i < got.n; i++) {
                fprintf(stderr, "    %d at %lld, but %d at %lld\n", i < want[v].n ? want[v].number[i] : -1, i < want[v].n ? (long long)want[v].at[i] : 0,
                        i < got.n ? got.number[i] : -1, i < got.n ? (long long)got.at[i] : 0);
            }
            exit(1);
        }
    }
    const int64_t over = begin + want[0].at[want[0].n - 1] + list[0].ms * INT64_C(1000); // so long the remuxer goes on with the sound too
    const int64_t until = to == 0 ? 40000000 : api == 0 ? FFMAX(end, over) : end;
    const int64_t heard = FFMAX(begin, 0); // the film may begin with the sound
    check_sound(film, o, moved + heard - begin, path, (int)((heard + start) / 1000), (int)((until + start) / 1000),
                hide * (api == 1 && list[1].with == NULL ? 2 : 1));
    unload(o);
    unlink(out);
}

static void test_spread(void) {
#define QUICK {"g=4\nbf=0\nqmax=4\n", 40, 1000, 0, 0}
#define HEARD {NULL, 1667, 24, 0, 0}
#define SLOW(behind) {"g=4\nbf=0\nqmax=4\n", 20, 2000, 0, behind}
#define B_PICTURES "g=12\nbf=2\nqmax=4\n"
    static const struct {
        strand_t list[3];
        int how;
        struct {
            int from, to, hide, most;
        } parts[6];
    } films[] = {
        // The slow one lies far behind all else, or is all that there is to see. FFmpeg does not meet it when it opens the
        // file: where only the sound tells when the film begins, that is behind the first picture.
        {{QUICK, SLOW(14000), HEARD}, 0, {{0, 3000, 0, 0}, {9000, 12000, 1, 0}, {16000, 20000, 0, 0}, {20000, 23000, 0, 0}, {20000, 26000, 0, 0}, {29000, 0, 1, 0}}},
        {{SLOW(14000), {NULL, 1667, 24, 40, 0}}, 0, {{0, 3000, 0, 0}, {9000, 12000, 1, 0}, {16000, 20000, 0, 0}, {25000, 0, 1, 0}}},
        {{QUICK, SLOW(24000), HEARD}, NO_INDEX, {{0, 3000, 0, 0}, {9000, 12000, 1, 0}, {20000, 23000, 0, 0}, {29000, 0, 1, 0}}},
        {{QUICK, SLOW(14000), HEARD}, ONE_CUED, {{0, 3000, 0, 0}, {9000, 12000, 1, 0}, {20000, 23000, 0, 0}}},
        // With B-pictures it lies before what is shown with it. The build with ThreadSanitizer has no film of H.264.
        {{QUICK, {B_PICTURES, 40, 1000, 0, 0}, HEARD}, 0, {{0, 3000, 0, 0}, {13000, 16000, 1, 0}, {25000, 0, 1, 0}}},
        {{QUICK, {WITH_TSAN ? B_PICTURES : "h264", 40, 1000, 0, 14000}, HEARD}, 0, {{0, 3000, 0, 0}, {13000, 16000, 1, 0}, {28000, 33000, 0, 0}, {31000, 0, 1, 0}}},
        // It is over early, and all of it lies at the end. Where the file says so nobody reads up to there (it has some 1700
        // packets), or else once.
        {{QUICK, {"g=1\nbf=0\nqmax=4\n", 4, 2000, 0, AT_END}, HEARD}, 0, {{0, 3000, 0, 0}, {6500, 9000, 1, 0}, {9000, 12000, 1, 1600}}},
        {{QUICK, {"g=1\nbf=0\nqmax=4\n", 4, 2000, 0, 0}, HEARD}, NO_NOTES, {{0, 3000, 0, 0}, {9000, 12000, 1, 2600}}},
        // It begins late.
        {{QUICK, {"g=4\nbf=0\nqmax=4\n", 5, 2000, 30000, 0}, HEARD}, 0, {{0, 3000, 0, 1000}, {9000, 12000, 1, 1600}, {28000, 33000, 1, 0}}},
        // Its keyframe behind the start lies at the end of the file, and the index says nothing of it.
        {{QUICK, {"g=4\nbf=0\nqmax=4\n", 10, 5000, 700, AT_END}, HEARD}, ONE_CUED, {{2500, 7000, 0, 0}}},
        // With B-pictures FFmpeg only guesses when the first one behind a jump is decoded: seconds too early or too late.
        {{QUICK, {"g=4\nbf=1\nqmax=4\n", 20, 1000, 20000, 0}, HEARD}, 0, {{15500, 23200, 1, 0}, {16000, 0, 1, 0}}},
        {{QUICK, {"g=4\nbf=1\nqmax=4\n", 20, 5000, 0, 0}, {NULL, 1667, 24, 40, 30000}}, 0, {{27000, 31500, 1, 0}}},
        // The film begins with the sound, while the first picture is on already.
        {{{B_PICTURES, 10, 500, 0, 34000}, {NULL, 1667, 24, 40, 0}}, 0, {{4200, 11800, 0, 0}}},
        // The sound lies behind all that is shown with it.
        {{QUICK, SLOW(0), {NULL, 1667, 24, 0, 30000}}, 0, {{0, 3000, 0, 0}, {9000, 12000, 1, 0}, {16000, 20000, 0, 0}, {29000, 0, 1, 0}}},
    };
    char film[512];
    for (int i = 0, n = 0; i < (int)(sizeof(films) / sizeof(films[0])); i++) {
        int any = 0;
        for (int k = 0; k < 12; k++) {
            any |= films[i].parts[k / 2].from + films[i].parts[k / 2].to > 0 && takes(PLAIN, n + k, 5);
        }
        if (!any) {
            n += 12;
            continue;
        }
        make_spread(at(film, "spread.mkv"), films[i].list, films[i].how);
        media_t *m = load(film);
        for (int k = 0; k < 12; k++, n++) {
            const int from = films[i].parts[k / 2].from, to = films[i].parts[k / 2].to, hide = films[i].parts[k / 2].hide;
            if (from + to > 0 && takes(PLAIN, n, 5)) {
                try_spread(m, film, films[i].list, k % 2, from, to, hide, k % 2 == 0 ? films[i].parts[k / 2].most : 0,
                           hide || k % 4 < 2 ? "part.mp4" : "part.mkv"); // the transcoder reads in a thread of its own, where nobody counts
            }
        }
        unload(m);
        unlink(film);
    }
    for (int i = 0; i < 3 * (int)(sizeof(films) / sizeof(films[0])); i++) {
        const strand_t *of = &films[i / 3].list[i % 3];
        if (of->n > 0) {
            unlink(strand_path(of, i % 3, film));
        }
    }
}
#undef QUICK
#undef HEARD
#undef SLOW
#undef B_PICTURES
