// Films with two videos, each with keyframes and an edit list of its own, of which the `Remuxer` and the `Transcoder` copy a
// part. What each of them shows then has to be what the film shows there, or the copy has to say why not.

enum { VIDEO_WIDE = 48, VIDEO_PICTURES = 150, PICTURE_MS = 1000 / FPS, VIDEO_MS = VIDEO_PICTURES * PICTURE_MS, SLIDE_MS = 500 };
enum { SOUND_US = 24000 }; // a packet of MP2

// A piece of an edit list, in ms: of a video from `at` on, or nothing at all if that is -1. Before 0 it has no picture yet.
typedef struct {
    int at, ms;
} piece_t;

// The part from `from` to `to` (ms) of a film whose two videos are put together like that (nothing: whole). Where nothing
// may be hidden the copy begins at `start`. `late`: by how much the second video begins later than it does, in an MP4, in
// one that hides its beginning, and in Matroska.
typedef struct {
    piece_t one[8], two[8];
    int from, to, start, late[3];
    int only; // 1: by the `Remuxer`, 2: by the `Transcoder`
    int is_off; // FFmpeg shows its pieces up to 80 ms off the list: only what the copy says is looked at
    int holds; // the list of the second video goes on behind its last picture, which stays on then
} part_t;
// `COPY_NO_KEYFRAME`, `COPY_EDITS`; such a copy is not made here; its first picture comes a little later, and is shown at once
enum { NEVER = -1, EDITS = -2, LEAVE = -3, SOON = -4 };

static const piece_t *pieces_of(const part_t *p, int video) {
    static const piece_t whole[] = {{0, VIDEO_MS}, {0, 0}};
    const piece_t *list = video == 0 ? p->one : p->two;
    return list->ms > 0 ? list : whole;
}

// 6 s of pictures with a keyframe every 480 ms, smaller ones with one every 2040 ms, and the sound of the first; an MP4 has a
// cover too, which FFmpeg gives before all others. `slides`: two of the smaller ones a second, every third one a keyframe; 2: in
// fragments, whose header lists none of them, and without the cover; 3: the first video is one of slides too.
static void make_videos(const char *path, int slides) {
    static const char often[] = "mp4\0\0mpeg4\0\0g=3\nbf=2\nqmax=4\nsc_threshold=1000000000\n\0mp2\0";
    static const char seldom[] = "mp4\0\0mpeg4\0\0g=51\nbf=2\nqmax=4\nsc_threshold=1000000000\n\0mp2\0";
    const int streams = strstr(path, ".mp4") != NULL && slides != 2 ? 4 : 3;
    char from[2][512];
    AVFormatContext *in[2] = {NULL, NULL}, *out = NULL;
    static const char every[] = "mp4\0\0mpeg4\0\0g=12\nbf=2\nqmax=4\nsc_threshold=1000000000\n\0mp2\0";
    AVDictionary *opts = NULL;
    AVPacket *pkt = av_packet_alloc();
    make_frames(at(from[0], "one.mp4"), slides == 3 ? often : every, slides == 3 ? sizeof(often) : sizeof(every), 4000000,
                VIDEO_PICTURES);
    make_frames_wh(at(from[1], "two.mp4"), slides ? often : seldom, slides ? sizeof(often) : sizeof(seldom), 4000000,
                   slides ? VIDEO_MS / SLIDE_MS : VIDEO_PICTURES, VIDEO_WIDE, 32);
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, path) >= 0);
    for (int i = 0; i < 2; i++) {
        EQ(avformat_open_input(&in[i], from[i], NULL, NULL), 0);
        CHECK(avformat_find_stream_info(in[i], NULL) >= 0);
    }
    for (int k = 0; k < streams; k++) {
        const AVStream *of = in[k == 1]->streams[k == 2];
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, of->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = of->time_base;
        st->avg_frame_rate = (k == 1 || (k == 0 && slides == 3)) && slides ? (AVRational){1000, SLIDE_MS}
                                                                           : of->avg_frame_rate; // how long, for Matroska
        if (k == 3) {
            st->disposition = AV_DISPOSITION_ATTACHED_PIC;
            st->codecpar->codec_id = AV_CODEC_ID_PNG;
            st->codecpar->extradata_size = 0;
            st->codecpar->width = st->codecpar->height = 1;
        }
    }
    CHECK(slides != 2 || av_dict_set(&opts, "movflags", "frag_keyframe+delay_moov", 0) >= 0);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
    av_dict_free(&opts);
    if (streams == 4) {
        CHECK(av_new_packet(pkt, sizeof(RED)) >= 0);
        memcpy(pkt->data, RED, sizeof(RED));
        pkt->stream_index = 3;
        pkt->pts = pkt->dts = 0;
        pkt->flags = AV_PKT_FLAG_KEY;
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    for (int i = 0, led = 0; i < 2; i++) {
        while (av_read_frame(in[i], pkt) >= 0) {
            int from_k = pkt->stream_index, k = i == 1 ? 1 : 2 * from_k;
            if ((i == 0 || from_k == 0) && (streams == 4 || pkt->pts >= 0) &&
                !(slides == 3 && i == 0 && from_k == 0 && led++ >= VIDEO_MS / SLIDE_MS)) { // Matroska may move all by what lies before 0
                AVRational ticks = in[i]->streams[from_k]->time_base;
                const int slow = (i == 1 || (slides == 3 && from_k == 0)) && slides;
                ticks.num *= slow ? SLIDE_MS / 2 : 1; // of 25 a second those of a longer one
                ticks.den *= slow ? PICTURE_MS / 2 : 1;
                av_packet_rescale_ts(pkt, ticks, out->streams[k]->time_base);
                pkt->stream_index = k;
                pkt->pos = -1;
                CHECK(av_interleaved_write_frame(out, pkt) >= 0);
            }
            av_packet_unref(pkt);
        }
        avformat_close_input(&in[i]);
        unlink(from[i]);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

// The second video of an MP4 as its index has it, which lies at the end.
static uint8_t *second_track(uint8_t *raw, int64_t len) {
    uint8_t *trak = find_box(raw, len, "trak");
    return find_box(trak, raw + len - trak, "trak");
}

// The same MP4, whose index does not name the first `n` of the three keyframes of the second video.
static void unname_keys(const char *from, const char *to, int n) {
    int64_t len = 0;
    uint8_t *raw = slurp(from, &len), *trak = second_track(raw, len), *keys = find_box(trak, raw + len - trak, "stss");
    CHECK(read_be32(keys + 4) == 3);
    for (int i = 0; i < 3; i++) {
        write_be32(keys + 8 + 4 * i, i + n < 3 ? read_be32(keys + 8 + 4 * (i + n)) : INT_MAX);
    }
    put_file(to, raw, len);
    free(raw);
}

// The index of an MP4 has nothing of the second video.
static void forget_track(const char *path) {
    static const struct {
        const char *box;
        int count; // where that is
    } boxes[] = {{"stts", 4}, {"stsc", 4}, {"stsz", 8}, {"stco", 4}};
    int64_t len = 0;
    uint8_t *raw = slurp(path, &len), *trak = second_track(raw, len);
    for (int i = 0; i < 4; i++) {
        write_be32(find_box(trak, raw + len - trak, boxes[i].box) + boxes[i].count, 0);
    }
    put_file(path, raw, len);
    free(raw);
}

// The index of the fragments of an MP4 has nothing of the second stream. Where the last one is in there, FFmpeg reads each fragment
// only once it is needed.
static void forget_fragments(const char *path) {
    int64_t len = 0;
    uint8_t *raw = slurp(path, &len), *first = find_box(raw, len, "sidx");
    memcpy(find_box(first, raw + len - first, "sidx") - 4, "free", 4);
    put_file(path, raw, len);
    free(raw);
}

// The film `whole`, an MP4 with one piece of each video and its index at the end, with those of `p` in their place.
static void put_pieces(const char *whole, const char *path, const part_t *p) {
    int64_t len = 0;
    uint8_t *raw = slurp(whole, &len);
    raw = realloc(raw, (size_t)len + 512);
    CHECK(raw != NULL);
    for (int v = 0; v < 2; v++) {
        const piece_t *list = pieces_of(p, v);
        uint8_t *moov = find_box(raw, len, "moov"), *trak = find_box(moov, raw + len - moov, "trak");
        trak = v == 0 ? trak : find_box(trak, raw + len - trak, "trak");
        uint8_t *edts = find_box(trak, raw + len - trak, "edts"), *elst = find_box(edts, raw + len - edts, "elst");
        const uint8_t *film = find_box(moov, raw + len - moov, "mvhd"), *track = find_box(trak, raw + len - trak, "mdhd");
        CHECK(elst[0] == 0 && elst[7] == 1 && film[0] == 0 && track[0] == 0); // 32 bits, and one entry of 12 bytes
        const int64_t begin = read_be32(elst + 12), film_ticks = read_be32(film + 12), ticks = read_be32(track + 12); // a second
        int n = 0;
        while (list[n].ms > 0) {
            n++;
        }
        const int more = 12 * (n - 1);
        uint8_t *const boxes[] = {moov, trak, edts, elst};
        memmove(elst + 20 + more, elst + 20, (size_t)(raw + len - elst - 20));
        len += more;
        for (int k = 0; k < 4; k++) {
            write_be32(boxes[k] - 8, read_be32(boxes[k] - 8) + more);
        }
        write_be32(elst + 4, n);
        for (int k = 0; k < n; k++) {
            write_be32(elst + 8 + 12 * k, list[k].ms * film_ticks / 1000);
            write_be32(elst + 12 + 12 * k, list[k].at == -1 ? 0xFFFFFFFF : begin + list[k].at * ticks / 1000);
            write_be32(elst + 16 + 12 * k, 0x00010000);
        }
    }
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(raw, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
    free(raw);
}

// Only the second video and the sound, by the `Remuxer` (0) or the `Transcoder`.
static int32_t copy_one(int api, const char *from, const char *to, int from_ms, int to_ms, int hide, int64_t *zero) {
    if (api != 0) {
        const tc_out_t o = {.path = to, .video = "copy", .audio = "copy", .maps = {"0:1", "0:2"}};
        return hide ? tc_hiding(from, from_ms, to_ms, o) : tc_one(from, from_ms, to_ms, o);
    }
    static const int64_t only[2] = {1, 2};
    int64_t h = pion_ffmpeg_remux_open(to, (int64_t)strlen(to), "", 0, PION_FFMPEG_COPY_ONLY, only, 2, 0);
    int32_t rc = pion_ffmpeg_remux_add(h, from, (int64_t)strlen(from), NULL, 0, from_ms * INT64_C(1000), to_ms * INT64_C(1000),
                                       hide ? PION_FFMPEG_CLIP_HIDE : 0, zero);
    rc = rc == 0 ? run(h) : rc;
    EQ(pion_ffmpeg_remux_close(h), 0);
    return rc;
}

// All streams of a part, by the `Remuxer` (0) or the `Transcoder`. `zero`: when the former says that it begins.
static int32_t copy_videos(int api, const char *from, const char *to, int from_ms, int to_ms, int hide, int64_t *zero) {
    if (api != 0) {
        const tc_out_t o = {.path = to, .video = "copy", .audio = "copy", .maps = {"0:0", "0:1", "0:2"}};
        return hide ? tc_hiding(from, from_ms, to_ms, o) : tc_one(from, from_ms, to_ms, o);
    }
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
    int32_t rc = pion_ffmpeg_remux_add(h, from, (int64_t)strlen(from), NULL, 0, from_ms * INT64_C(1000), to_ms * INT64_C(1000),
                                       hide ? PION_FFMPEG_CLIP_HIDE : 0, zero);
    rc = rc == 0 ? run(h) : rc;
    EQ(pion_ffmpeg_remux_close(h), 0);
    return rc;
}

static int video_of(const media_t *m, int video) { // MP4 leaves out one that has no packet
    for (int i = 0; i < (int)m->f->nb_streams; i++) {
        if (m->f->streams[i]->codecpar->width == (video == 0 ? W : VIDEO_WIDE)) {
            return i;
        }
    }
    return -1;
}

static const pkt_t *nth_packet(const media_t *m, int stream, int i) { // NULL behind the last one
    const int k = nth(m, stream, i);
    return k >= 0 ? &m->p[k] : NULL;
}

// In Matroska the packet of sound that is on at the beginning moves all. The first video tells how far, or else the second one,
// which may begin so many ms `late`.
static int64_t moved_by(const media_t *o, int late) {
    if (strstr(o->f->iformat->name, "matroska") == NULL) {
        return 0;
    }
    const int v = nth(o, video_of(o, 0), 0) >= 0 ? 0 : 1;
    const pkt_t *first = nth_packet(o, video_of(o, v), 0);
    const int64_t by = first == NULL ? 0 : first->pts - v * late * INT64_C(1000);
    CHECK(by >= 0 && by <= 25000);
    return by;
}

// What is shown of a video, one picture behind the other: their numbers in the whole film, from when on (us), and where they
// lie.
typedef struct {
    int n, number[2 * VIDEO_PICTURES];
    int64_t at[2 * VIDEO_PICTURES], pos[2 * VIDEO_PICTURES];
} view_t;

static void put_view(view_t *s, int64_t number, int64_t at_us, int64_t pos) {
    CHECK(s->n < 2 * VIDEO_PICTURES);
    int i = s->n++;
    for (; i > 0 && s->at[i - 1] > at_us; i--) {
        s->at[i] = s->at[i - 1];
        s->pos[i] = s->pos[i - 1];
        s->number[i] = s->number[i - 1];
    }
    s->at[i] = at_us;
    s->pos[i] = pos;
    s->number[i] = (int)number;
}

static int64_t step_of(const media_t *whole, int video) { // so long a picture is shown, in us
    return VIDEO_MS * INT64_C(1000) / count(whole, video_of(whole, video));
}

// What FFmpeg shows of the film, which has the packets of `whole` in the same places. Behind a piece that ends among
// B-pictures it shows the next one up to 80 ms earlier than the list says.
static void film_shows(const media_t *whole, const media_t *film, int video, view_t *s) {
    const int is = video_of(whole, video);
    s->n = 0;
    for (int i = 0; i < count(film, is); i++) {
        const pkt_t *p = &film->p[nth(film, is, i)];
        for (int k = 0; !p->skip && k < count(whole, is); k++) {
            const pkt_t *q = &whole->p[nth(whole, is, k)];
            if (q->pos == p->pos) {
                put_view(s, q->pts / step_of(whole, video), p->pts, p->pos);
            }
        }
    }
}

// What the copy `o` shows, hidden pictures too, which come before 0. NULL, or what is wrong with it: its packets have to be a
// run of the film's from a keyframe on, but for what is shown before that.
static const char *copy_shows(const media_t *whole, const media_t *o, int64_t moved, int video, view_t *s) {
    const int from = video_of(whole, video), to = video_of(o, video);
    int64_t key_pts = 0;
    s->n = 0;
    for (int i = 0, k = -1; to >= 0 && i < count(o, to); i++) {
        const pkt_t *p = &o->p[nth(o, to, i)], *q = NULL;
        k = p->key ? -1 : k;
        if (!p->key && k < 0) {
            return "it does not begin with a keyframe";
        }
        do {
            q = nth_packet(whole, from, ++k);
        } while (q != NULL && (p->key ? !q->key || q->sum != p->sum : q->sum != p->sum && q->pts < key_pts));
        if (q == NULL || q->sum != p->sum) {
            return "a picture is missing that others need";
        }
        key_pts = q->key ? q->pts : key_pts;
        put_view(s, q->pts / step_of(whole, video), p->pts - moved, p->pos);
    }
    return NULL;
}

// What FFmpeg shows of the copy by itself, `o`, of which `all` has every picture. It leaves out what begins before the edit
// list does, however long that lasts, and moves the rest then, so that its first whole one comes at once.
static void copy_seen(const media_t *o, int64_t moved, int video, const view_t *all, view_t *s) {
    const int is = video_of(o, video);
    s->n = 0;
    for (int i = 0; is >= 0 && i < count(o, is); i++) {
        const pkt_t *p = &o->p[nth(o, is, i)];
        for (int k = 0; !p->skip && k < all->n; k++) {
            if (all->pos[k] == p->pos) {
                put_view(s, all->number[k], p->pts - moved, p->pos);
            }
        }
    }
}

// Whether that is `want`, and behind it no more than the last B-pictures need, from `end_us` on. NULL, or what is wrong with it.
static const char *differs(const view_t *want, const view_t *got, int64_t end_us) {
    int k = 0;
    while (k < got->n && got->at[k] < -1001) {
        k++;
    }
    for (int i = 0; i < want->n; i++, k++) {
        if (k >= got->n || got->number[k] != want->number[i] || llabs(got->at[k] - want->at[i]) > 1001) {
            return "another picture";
        }
    }
    return k < got->n && got->at[k] < end_us - 1001 ? "a picture too many" : got->n - k > 3 ? "it goes on" : NULL;
}

static int sound_of(const media_t *m) {
    for (int i = 0; i < (int)m->f->nb_streams; i++) {
        if (m->f->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            return i;
        }
    }
    return -1;
}

// The sound of the copy: a run of the film's packets in their places, from the one that is on at the beginning, or where
// something is hidden from the one before that, which makes it whole, to the end, or a little behind it as the pictures.
// `hides` 2: what was read before that may be hidden as well.
static void check_sound(const media_t *whole, const media_t *o, int64_t zero, const char *path, int start, int to, int hides) {
    const int from = sound_of(whole), is = sound_of(o), n = count(o, is);
    const int64_t moved = zero - start * INT64_C(1000);
    const int64_t before = hides && start >= SOUND_US / 1000 ? SOUND_US : 0, end = (to - start) * INT64_C(1000);
    int k = 0;
    for (int i = 0; i < n; i++, k++) {
        const pkt_t *p = &o->p[nth(o, is, i)];
        while (i == 0 && k < count(whole, from) && whole->p[nth(whole, from, k)].pts < p->pts - moved - 1001) {
            k++;
        }
        const pkt_t *q = nth_packet(whole, from, k);
        if (q == NULL || q->sum != p->sum || llabs(q->pts - (p->pts - moved)) > 1001) {
            fprintf(stderr, "%s, from %d ms on: packet %d of the sound is not the film's\n", path, start, i);
            exit(1);
        }
    }
    const pkt_t *first = &o->p[nth(o, is, 0)], *last = &o->p[nth(o, is, n - 1)];
    const int64_t from_us = first->pts - zero, last_us = last->pts - zero;
    if (from_us > 1001 - before || (hides < 2 && from_us <= -SOUND_US - before - 1001) || last_us + SOUND_US < end - 1001 ||
        last_us > end + 3 * PICTURE_MS * 1000) {
        fprintf(stderr, "%s, %d to %d ms: its sound is there from %lld to %lld us\n", path, start, to, (long long)from_us,
                (long long)(last_us + SOUND_US));
        exit(1);
    }
}

// Each video of the copy at `path` has to show what the film shows from `start` on, with the picture that is on then at once,
// or the second one from `late` behind that on.
static void check_videos(const media_t *whole, const media_t *film, const char *path, const part_t *p, int start, int late,
                         int hide) {
    static view_t shown, want, got, seen;
    const int64_t begin = start * INT64_C(1000), end = p->to * INT64_C(1000), cut_off = FFMIN(p->from * INT64_C(1000), begin);
    media_t *o = load_with(path, "advanced_editlist", "0"), *by_itself = load(path);
    const int soon = late == SOON;
    late = soon ? 0 : late;
    const int64_t moved = moved_by(o, late);
    int hides = hide;
    for (int v = 0; v < 2; v++) {
        const char *wrong = copy_shows(whole, o, moved, v, &got);
        hides |= v == 0 && got.n > 0 && got.at[0] < -1001;
        film_shows(whole, film, v, &shown);
        want.n = 0;
        int64_t over = begin; // when the last one is that the film shows there
        const int64_t lasts = v == 1 && p->holds ? INT64_MAX / 2 : step_of(whole, v);
        for (int i = 0; i < shown.n && shown.at[i] < end - 1001; i++) {
            const int64_t at_us = shown.at[i];
            const int64_t next = FFMIN(at_us + lasts, i + 1 < shown.n ? shown.at[i + 1] : INT64_MAX);
            over = FFMAX(over, next);
            if (at_us >= begin + (v == 1 ? late * INT64_C(1000) : 0) - 1001) {
                put_view(&want, shown.number[i], at_us - begin, 0);
            } else if (at_us < begin - 1001 && next > begin + 1001 && (v == 0 || late == 0)) {
                put_view(&want, shown.number[i], 0, 0);
            } else if (!hide && next <= cut_off + 1001) {
                for (int k = 0; k < got.n && got.at[k] < -1001; k++) {
                    wrong = got.number[k] == shown.number[i] ? "it still has what lies before the part" : wrong;
                }
            }
        }
        if (v == 1 && soon) {
            CHECK(want.n > 0 && want.at[0] > 1001 && want.at[0] <= 100000);
            want.at[0] = 0;
        }
        wrong = wrong == NULL ? differs(&want, &got, FFMIN(end, over) - begin) : wrong;
        if (wrong != NULL) {
            fprintf(stderr, "%s, video %d, %d to %d ms, from %d on: %s\n", path, v + 1, p->from, p->to, start, wrong);
            exit(1);
        }
        copy_seen(by_itself, moved, v, &got, &seen);
        const int hidden = over < end - 1001 && strstr(path, ".mp4") != NULL; // what comes behind the video's own end
        wrong = seen.n > 0 && seen.at[0] < -1001 ? "it shows what lies before the part"
                                                 : differs(&want, &seen, hidden ? INT64_MAX : FFMIN(end, over) - begin);
        if (wrong != NULL) {
            fprintf(stderr, "%s, video %d, %d to %d ms, from %d on, by itself: %s\n", path, v + 1, p->from, p->to, start, wrong);
            exit(1);
        }
    }
    check_sound(whole, o, moved, path, start, p->to, hides);
    unload(by_itself);
    unload(o);
}

static int empty_edit_fixed(void);

static int is_read_right(const part_t *p) { // some versions of FFmpeg fill a pause behind another piece with pictures
    int n = 0;
    for (int v = 0; v < 2; v++) {
        const piece_t *list = pieces_of(p, v);
        for (int k = 1; list[0].ms > 0 && list[k].ms > 0; k++) {
            n += list[k].at == -1;
        }
    }
    return n == 0 || empty_edit_fixed();
}

// Whether this build makes any copy of part `i`.
static int part_wanted(const part_t *p, int i) {
    if (!is_read_right(p)) {
        return 0;
    }
    for (int k = 0; k < 6; k++) {
        if (p->late[k / 2] != LEAVE && (p->only == 0 || p->only == k % 2 + 1) && takes(PLAIN, i * 6 + k, 5)) {
            return 1;
        }
    }
    return 0;
}

// A part of the film at `path`, by each way into each kind of file. `whole`: the same film without the pieces of `p`.
static void try_part(const media_t *whole, const char *path, const part_t *p, int i) {
    static const char *const outs[] = {"apart.mp4", "apart.mp4", "apart.mkv"};
    char out[512];
    if (!part_wanted(p, i)) {
        return;
    }
    media_t *film = load(path);
    for (int k = 0; k < 6; k++) {
        const int to = k / 2, late = p->late[to];
        const int from = k % 2 == 0 ? p->from / PICTURE_MS * PICTURE_MS : p->from; // the `Remuxer` begins with a whole picture
        const int start = to == 1 ? FFMAX(from, p->start) : p->start;
        const int32_t want = late == NEVER ? PION_FFMPEG_E_COPY_KEY : late == EDITS ? PION_FFMPEG_E_COPY_EDITS : 0;
        int64_t zero = start * INT64_C(1000);
        if (late == LEAVE || (p->only != 0 && p->only != k % 2 + 1) || !takes(PLAIN, i * 6 + k, 5)) {
            continue;
        }
        int32_t rc = copy_videos(k % 2, path, at(out, outs[to]), p->from, p->to, to == 1, &zero);
        if (rc != want || (rc == 0 && zero != start * INT64_C(1000))) {
            fprintf(stderr, "part %d, copy %d: %d, begins at %lld\n", i, k, rc, (long long)zero);
            exit(1);
        }
        if (rc != 0) {
            no_trace(outs[to]);
            continue;
        }
        if (!p->is_off) {
            check_videos(whole, film, out, p, start, late, to == 1);
        }
        unlink(out);
    }
    unload(film);
}

static void test_videos_apart(void) {
    static const part_t parts[] = {
        // The second video has its keyframes elsewhere: no other shows what is on where the first one begins.
        {.from = 2400, .to = 3600, .start = 2400, .late = {NEVER, 0, NEVER}},
        {.from = 2400, .to = 4400, .start = 2400, .late = {1680, 0, 1680}},
        {.from = 2400, .to = 4040, .start = 2400, .late = {NEVER, 0, NEVER}}, // one that is decoded in there, but shown behind it
        {.from = 2520, .to = 4400, .start = 2400, .late = {1680, 0, 1680}},
        // It shows nothing before that place, and what its first picture needs is hidden already: before the beginning, or not.
        {.two = {{-1, 2400}, {600, 3000}}, .from = 2400, .to = 3600, .start = 2400, .late = {0, 0, NEVER}},
        {.two = {{-1, 2400}, {600, 3000}}, .from = 2400, .to = 5000, .start = 2400, .late = {0, 0, 1440}},
        {.two = {{-1, 2520}, {600, 3000}}, .from = 2400, .to = 3600, .start = 2400, .late = {NEVER, NEVER, NEVER}},
        {.two = {{-1, 2520}, {600, 3000}}, .from = 2400, .to = 5000, .start = 2400, .late = {1560, 1560, 1560}},
        {.two = {{-1, 2520}, {600, 3000}}, .from = 2520, .to = 3600, .start = 2400, .late = {NEVER, 0, NEVER}},
        // The first video shows nothing yet.
        {.one = {{-1, 2520}, {0, 3000}}, .from = 0, .to = 2000, .start = 0, .late = {0, 0, LEAVE}},
        {.one = {{-1, 2520}, {600, 3000}}, .from = 1000, .to = 2440, .start = 1000, .late = {1040, 0, LEAVE}},
        // What the second piece needs is decoded long before it is shown.
        {.two = {{0, 2400}, {5440, 560}}, .from = 960, .to = 2400, .start = 960, .late = {1080, 0, 1080}},
        // The end of one piece has a keyframe, hidden, where the next piece shows one.
        {.one = {{0, 1200}, {1720, 1800}}, .from = 1440, .to = 2400, .start = 1400, .late = {640, 0, 640}},
        // The first one begins at 2400 with a keyframe that the film hides. The second one shows one at 2040: with a part
        // from 2000 on that lies in the file, unseen. One from 2400 on was not to have it.
        {.one = {{-1, 2400}, {400, 3000}}, .from = 2000, .to = 3600, .start = 2400, .late = {0, 0, LEAVE}},
        {.one = {{-1, 2400}, {400, 3000}}, .from = 2400, .to = 3600, .start = 2400, .late = {NEVER, 0, LEAVE}},
        // Its pictures come between those of the first one, 20 ms later, so one is on where the copy begins.
        {.two = {{-1, 100}, {0, 2320}}, .from = 2400, .to = 3600, .start = 2400, .late = {NEVER, 0, NEVER}},
        {.two = {{-1, 20}, {0, 5980}}, .from = 2400, .to = 2420, .start = 2400, .late = {NEVER, 0, NEVER}},
        {.two = {{-1, 20}, {2080, 2380}, {640, 3000}}, .from = 2400, .to = 3600, .start = 2400, .late = {0, 0, NEVER}},
        {.two = {{-1, 340}, {0, 5660}}, .from = 2520, .to = 3600, .start = 2400, .late = {0, 0, NEVER}},
        // The part begins inside of the last picture of the second video. The `Remuxer` begins with all of it.
        {.two = {{0, 2560}, {-1, 1040}}, .from = 2540, .to = 3600, .start = 2400, .late = {NEVER, 0, NEVER}},
        // The first one pauses, and goes on with a picture that needs those from before the pause.
        {.one = {{2080, 720}, {-1, 1240}, {1960, 1200}},
         .from = 880, .to = 1960, .start = 880, .late = {NEVER, 0, NEVER}},
        // Lists by dice. Each finds a mistake that those before it do not.
        {.one = {{-1, 40}, {1600, 2040}, {1480, 1520}}, .two = {{120, 120}},
         .from = 120, .to = 400, .start = 40, .late = {80, 0, LEAVE}},
        {.one = {{-1, 40}, {400, 120}, {520, 720}, {1240, 120}}, .two = {{40, 80}, {3520, 80}},
         .from = 0, .to = 80, .start = 40, .late = {0, 0, EDITS}},
        {.two = {{4000, 1360}, {3880, 200}, {1960, 320}}, .from = 480, .to = 1760, .start = 480, .late = {1160, EDITS, 1160}},
        {.one = {{-1, 1120}, {2880, 1080}}, .two = {{2560, 680}, {1600, 160}, {4480, 720}},
         .from = 1280, .to = 2200, .start = 1280, .late = {NEVER, 0, NEVER}},
        {.one = {{3400, 1880}, {2320, 1560}}, .two = {{0, 6000}},
         .from = 5200, .to = 5560, .start = 3880, .late = {200, 0, LEAVE}, .only = 2},
        {.one = {{-1, 640}, {4840, 1000}, {-1, 640}}, .from = 0, .to = 80, .start = 0, .late = {0, 0, 0}},
        {.one = {{1000, 560}}, .from = 3960, .to = 4080, .start = 1400, .late = {NEVER, 0, 640}},
        {.one = {{4320, 1680}}, .two = {{-1, 2040}, {480, 320}, {-1, 200}},
         .from = 1640, .to = 2000, .start = 1440, .late = {0, 0, 0}},
        {.one = {{-1, 200}, {1240, 120}, {-1, 480}, {1360, 360}, {400, 1800}, {-1, 200}, {4600, 120}},
         .two = {{1600, 160}, {1720, 1440}, {3160, 720}},
         .from = 160, .to = 480, .start = 160, .late = {EDITS, LEAVE, EDITS}, .only = 2},
        {.one = {{4320, 1200}}, .two = {{-1, 1920}, {2560, 160}, {-1, 1760}},
         .from = 2040, .to = 2760, .start = 2040, .late = {NEVER, LEAVE, NEVER}},
        {.one = {{240, 280}, {-1, 1120}}, .two = {{-1, 320}, {1920, 40}},
         .from = 560, .to = 1000, .start = 240, .late = {SOON, 0, 320}},
        {.two = {{-1, 1920}, {1680, 920}}, .from = 2200, .to = 2760, .start = 1920, .late = {0, 0, 360}},
        {.one = {{-1, 320}, {880, 160}}, .two = {{4320, 200}}, .from = 80, .to = 480, .start = 320, .late = {0, 0, EDITS}},
        {.one = {{-1, 1320}, {3040, 1600}, {4360, 1640}}, .from = 0, .to = 1320, .start = 0, .late = {0, 0, 0}},
        {.one = {{4680, 320}}, .two = {{-1, 1240}, {2000, 1680}}, .from = 0, .to = 80, .start = 0, .late = {0, 0, LEAVE}},
        {.one = {{1480, 120}, {4600, 1400}, {5080, 360}}, .two = {{1920, 280}, {-1, 80}},
         .from = 1360, .to = 1760, .start = 1360, .late = {EDITS, EDITS, EDITS}},
        {.one = {{1960, 1440}, {-1, 1560}, {3280, 1800}}, .two = {{4120, 120}, {1000, 160}},
         .from = 360, .to = 960, .start = 360, .late = {EDITS, 0, EDITS}},
        {.one = {{40, 1200}, {-1, 640}, {4600, 640}, {3880, 640}}, .two = {{-1, 320}, {5080, 640}, {2680, 440}, {-1, 840}},
         .from = 1640, .to = 2080, .start = 1920, .late = {0, LEAVE, EDITS}},
        {.one = {{4320, 280}}, .two = {{4320, 440}}, .from = 0, .to = 440, .start = 0, .late = {0, 0, EDITS}},
        {.one = {{-1, 1680}, {2920, 320}, {760, 1520}}, .two = {{3960, 1680}},
         .from = 2000, .to = 2320, .start = 2000, .late = {0, 0, EDITS}},
        {.one = {{1480, 1520}, {-1, 1680}, {4360, 1320}, {2200, 1360}},
         .from = 4640, .to = 5840, .start = 4640, .late = {NEVER, LEAVE, EDITS}, .only = 2},
        {.one = {{-1, 1320}, {3880, 1960}, {1960, 520}, {-1, 400}, {5560, 440}},
         .from = 3960, .to = 4760, .start = 4200, .late = {EDITS, 0, EDITS}},
        {.one = {{-1, 1960}, {2800, 280}, {160, 1080}}, .two = {{-1, 200}, {4120, 1040}},
         .from = 0, .to = 360, .start = 0, .late = {NEVER, NEVER, EDITS}},
        {.one = {{-1, 1520}, {1480, 640}, {-1, 1160}, {160, 1400}}, .two = {{-1, 1480}, {2040, 240}},
         .from = 2760, .to = 3560, .start = 3320, .late = {0, 0, EDITS}},
        {.one = {{3400, 680}, {5320, 680}}, .two = {{1360, 200}, {2080, 1560}, {4360, 160}, {3160, 320}},
         .from = 2080, .to = 2240, .start = 2080, .late = {NEVER, 0, NEVER}, .only = 2},
        {.one = {{4000, 120}, {1480, 120}, {-1, 360}, {40, 160}}, .two = {{1120, 600}, {1720, 1560}, {4960, 840}},
         .from = 1040, .to = 1400, .start = 1040, .late = {NEVER, 0, EDITS}},
        {.one = {{0, 1640}, {-1, 1600}, {3400, 120}}, .two = {{880, 280}, {4000, 880}, {2800, 120}, {4120, 1880}},
         .from = 1320, .to = 1480, .start = 1320, .late = {NEVER, 0, NEVER}},
        {.one = {{-1, 600}, {1240, 1000}, {2320, 120}},
         .two = {{-1, 880}, {1000, 800}, {-1, 520}, {1840, 240}, {-1, 560}, {1000, 120}},
         .from = 1680, .to = 2200, .start = 1680, .late = {0, 0, 0}, .only = 2},
        {.two = {{-1, 200}, {80, 1800}, {4520, 240}, {1480, 800}}, .from = 0, .to = 240, .start = 0, .late = {NEVER, NEVER, EDITS}},
        {.two = {{-1, 1000}, {3360, 240}, {560, 320}}, .from = 227, .to = 2067, .start = 0, .late = {NEVER, NEVER, NEVER}},
        {.one = {{4120, 600}, {5440, 40}}, .from = 4080, .to = 5960, .start = 1160, .late = {880, 0, EDITS}, .only = 2},
        {.one = {{5240, 738}, {5880, 120}}, .two = {{3840, 1309}, {-1, 1560}, {3240, 120}, {800, 1720}},
         .from = 4000, .to = 4600, .start = 777, .late = {LEAVE, 0, EDITS}, .only = 2},
        {.one = {{-1, 1000}, {5800, 200}, {5360, 560}}, .two = {{760, 360}, {80, 280}},
         .from = 680, .to = 1800, .start = 680, .late = {EDITS, EDITS, EDITS}},
        {.one = {{3600, 431}, {-1, 1040}, {280, 2092}, {3640, 240}}, .two = {{-1, 1600}, {680, 200}, {4920, 680}},
         .from = 0, .to = 2320, .start = 0, .late = {EDITS, EDITS, EDITS}},
        {.one = {{-1, 1880}, {4760, 1120}, {1680, 240}, {5600, 400}},
         .two = {{-1, 840}, {5880, 120}, {2680, 840}, {4520, 1478}, {-1, 320}, {1000, 1680}},
         .from = 1000, .to = 1600, .start = 1000, .late = {NEVER, 0, NEVER}},
        // By the list the second one was over before, though FFmpeg shows its last picture for a little longer.
        {.one = {{4080, 200}, {-1, 520}, {3800, 2086}}, .two = {{-1, 1280}, {760, 288}, {3720, 80}},
         .from = 1880, .to = 2240, .start = 1680, .late = {VIDEO_MS, 0, VIDEO_MS}},
        // The first one is shown somewhat before its piece begins.
        {.one = {{-1, 720}, {1320, 40}, {-1, 1600}, {5120, 855}}, .two = {{1240, 1600}, {-1, 280}, {2440, 111}},
         .from = 2000, .to = 2360, .start = 2320, .late = {0, 0, LEAVE}},
        // The film pauses at the end.
        {.one = {{-1, 360}, {1240, 120}}, .two = {{-1, 1760}, {3800, 51}, {-1, 1160}, {3200, 320}, {5040, 960}, {-1, 1480}},
         .from = 5280, .to = 5960, .start = 5280, .late = {0, 0, LEAVE}},
        // The same with pieces that begin elsewhere.
        {.one = {{4320, 1200}}, .two = {{-1, 1960}, {2520, 80}, {4000, 40}, {-1, 1760}},
         .from = 2040, .to = 2760, .start = 2040, .late = {NEVER, EDITS, NEVER}, .is_off = 1},
        {.one = {{3360, 680}, {5320, 680}}, .two = {{1320, 200}, {2080, 1560}, {4360, 160}, {3160, 320}},
         .from = 2080, .to = 2240, .start = 2080, .late = {NEVER, 0, NEVER}, .only = 2, .is_off = 1},
        {.one = {{-1, 600}, {1280, 1040}, {2320, 120}},
         .two = {{-1, 880}, {1040, 800}, {-1, 520}, {1840, 240}, {-1, 560}, {1040, 80}},
         .from = 1680, .to = 2200, .start = 1680, .late = {0, 0, 0}, .is_off = 1},
        {.one = {{-1, 40}, {400, 120}, {520, 720}, {1240, 120}}, .two = {{80, 80}, {3520, 120}},
         .from = 0, .to = 80, .start = 40, .late = {0, 0, EDITS}, .is_off = 1},
        {.one = {{0, 1640}, {-1, 1600}, {3400, 120}}, .two = {{880, 280}, {4000, 880}, {2800, 40}, {4120, 1880}},
         .from = 1320, .to = 1480, .start = 1320, .late = {NEVER, 0, NEVER}, .is_off = 1},
        {.one = {{0, 280}, {5320, 120}}, .two = {{4840, 200}, {4120, 280}, {4120, 1880}, {1120, 280}},
         .from = 680, .to = 1800, .start = 480, .late = {LEAVE, 0, EDITS}, .is_off = 1},
        {.one = {{-1, 680}, {1920, 200}, {2800, 1560}}, .two = {{-1, 1400}, {2240, 720}, {4000, 80}},
         .from = 1680, .to = 2440, .start = 1680, .late = {NEVER, EDITS, NEVER}, .is_off = 1},
    };
    char whole[512], film[512];
    make_videos(at(whole, "videos.mp4"), 0);
    media_t *m = load(whole);
    at(film, "pieces.mp4");
    for (int i = 0; i < (int)(sizeof(parts) / sizeof(parts[0])); i++) {
        if (!part_wanted(&parts[i], i)) {
            continue;
        }
        put_pieces(whole, film, &parts[i]);
        try_part(m, film, &parts[i], i);
    }
    unload(m);
    unlink(film);
    unlink(whole);
}

// The same out of Matroska, which has no edit lists, but may hide the beginning of the copy too.
static void test_videos_matroska(void) {
    static const part_t parts[] = {
        {.from = 2400, .to = 3600, .start = 2400, .late = {NEVER, 0, NEVER}},
        {.from = 2400, .to = 4400, .start = 2400, .late = {1680, 0, 1680}},
        {.from = 2400, .to = 4040, .start = 2400, .late = {NEVER, 0, NEVER}},
        {.from = 2520, .to = 4400, .start = 2400, .late = {1680, 0, 1680}},
    };
    char film[512];
    make_videos(at(film, "videos.mkv"), 0);
    media_t *m = load(film);
    for (int i = 0; i < (int)(sizeof(parts) / sizeof(parts[0])); i++) {
        try_part(m, film, &parts[i], i);
    }
    unload(m);
    unlink(film);
}

// A discarded video packet inside a hidden-start clip must not count as a shown picture (`is_seen`), or `look_for_key` /
// `end_clip` skips the missed-picture check and leaves the copy without video.
static void check_seen_discard(void) {
    static const char fmt[] = "mp4\0\0mpeg4\0\0g=3\nbf=0\nqmax=4\nsc_threshold=1000000000\n\0mp2\0";
    static const int at_ms[5] = {0, 500, 540, 620, 1120};
    static const piece_t list[3] = {{100, 680}, {60, 1360}, {1320, 240}};
    char src[512], film[512], out[512];
    AVFormatContext *in = NULL, *dst = NULL;
    AVPacket *pkt = av_packet_alloc();
    make_frames_wh(at(src, "vfr_src.mp4"), fmt, sizeof(fmt), 4000000, 65, VIDEO_WIDE, 32);
    CHECK(pkt != NULL && avformat_open_input(&in, src, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&dst, NULL, NULL, at(film, "vfr_disc.mp4")) >= 0);
    for (unsigned i = 0; i < in->nb_streams; i++) {
        AVStream *st = avformat_new_stream(dst, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[i]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = i == 0 ? (AVRational){1, 1000} : in->streams[i]->time_base;
    }
    CHECK(avio_open(&dst->pb, film, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(dst, NULL) >= 0);
    for (int v = 0; av_read_frame(in, pkt) >= 0;) {
        const int k = pkt->stream_index;
        if (k == 0) {
            if (v < 5) {
                CHECK((v == 0 || v == 3) == ((pkt->flags & AV_PKT_FLAG_KEY) != 0));
                const AVRational tb = dst->streams[0]->time_base;
                pkt->pts = pkt->dts = av_rescale_q(at_ms[v], (AVRational){1, 1000}, tb);
                pkt->duration = av_rescale_q(v < 4 ? at_ms[v + 1] - at_ms[v] : 500, (AVRational){1, 1000}, tb);
                pkt->pos = -1;
                CHECK(av_interleaved_write_frame(dst, pkt) >= 0);
            }
            v++;
        } else {
            av_packet_rescale_ts(pkt, in->streams[k]->time_base, dst->streams[k]->time_base);
            pkt->pos = -1;
            CHECK(av_interleaved_write_frame(dst, pkt) >= 0);
        }
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(dst) >= 0);
    avio_closep(&dst->pb);
    avformat_free_context(dst);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    unlink(src);

    int64_t len = 0;
    const int n = (int)(sizeof(list) / sizeof(list[0])), elst_size = 16 + 12 * n, edts_size = 8 + elst_size;
    uint8_t *raw = slurp(film, &len);
    raw = realloc(raw, (size_t)len + (size_t)edts_size);
    CHECK(raw != NULL);
    uint8_t *moov = find_box(raw, len, "moov"), *trak = find_box(moov, raw + len - moov, "trak");
    uint8_t *trak_end = trak - 8 + read_be32(trak - 8), *edts = NULL, *mdia = NULL;
    for (uint8_t *p = trak; p + 8 <= trak_end && read_be32(p) >= 8; p += read_be32(p)) {
        if (memcmp(p + 4, "edts", 4) == 0) {
            edts = p;
        } else if (memcmp(p + 4, "mdia", 4) == 0) {
            mdia = p;
        }
    }
    CHECK(mdia != NULL);
    const uint8_t *mvhd = find_box(moov, raw + len - moov, "mvhd"), *mdhd = find_box(mdia + 8, trak_end - (mdia + 8), "mdhd");
    CHECK(mvhd[0] == 0 && mdhd[0] == 0);
    const int64_t film_ticks = read_be32(mvhd + 12), ticks = read_be32(mdhd + 12);
    uint8_t *ins = edts != NULL ? edts : mdia;
    const int old_size = edts != NULL ? (int)read_be32(edts) : 0, delta = edts_size - old_size;
    memmove(ins + edts_size, ins + old_size, (size_t)(raw + len - (ins + old_size)));
    len += delta;
    write_be32(ins, edts_size);
    memcpy(ins + 4, "edts", 4);
    write_be32(ins + 8, elst_size);
    memcpy(ins + 12, "elst", 4);
    write_be32(ins + 16, 0);
    write_be32(ins + 20, n);
    for (int k = 0; k < n; k++) {
        write_be32(ins + 24 + 12 * k, (uint32_t)((int64_t)list[k].ms * film_ticks / 1000));
        write_be32(ins + 28 + 12 * k, (uint32_t)((int64_t)list[k].at * ticks / 1000));
        write_be32(ins + 32 + 12 * k, 0x00010000);
    }
    write_be32(moov - 8, read_be32(moov - 8) + delta);
    write_be32(trak - 8, read_be32(trak - 8) + delta);
    put_file(film, raw, len);
    free(raw);

    const tc_out_t o = {.path = at(out, "vfr_disc_out.mp4"), .video = "copy", .audio = "copy"};
    EQ(tc_hiding(film, 2020, 2320, o), PION_FFMPEG_E_COPY_KEY);
    no_trace("vfr_disc_out.mp4");
    EQ(tc_hiding(film, 2040, 2320, o), PION_FFMPEG_E_COPY_KEY);
    no_trace("vfr_disc_out.mp4");
    int64_t zero = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
    int32_t rc = pion_ffmpeg_remux_add(h, film, (int64_t)strlen(film), NULL, 0, 2040 * INT64_C(1000), 2320 * INT64_C(1000),
                                       PION_FFMPEG_CLIP_HIDE, &zero);
    rc = rc == 0 ? run(h) : rc;
    EQ(pion_ffmpeg_remux_close(h), 0);
    EQ(rc, PION_FFMPEG_E_COPY_KEY);
    no_trace("vfr_disc_out.mp4");
    unlink(film);
}

// The second video shows two pictures a second. The one that is on where a part begins came long before, and is all that is
// shown of it there, or in the whole part.
static void test_videos_slow(void) {
    static const part_t parts[] = {
        {.from = 2960, .to = 3480, .start = 2880, .late = {120, 0, 120}},
        {.from = 2600, .to = 2920, .start = 2400, .late = {NEVER, 0, NEVER}},
        {.from = 2900, .to = 2980, .start = 2880, .late = {NEVER, 0, NEVER}},
        // It is over by the time that is asked for, or before the first video begins; the next one comes behind the end, or
        // what is on there is hidden: a part without it lacks nothing.
        {.two = {{0, 2500}}, .from = 2499, .to = 2920, .start = 2400, .late = {100, 0, 100}},
        {.one = {{-1, 2700}, {480, 3000}}, .two = {{0, 2500}},
         .from = 2450, .to = 3480, .start = 2700, .late = {0, LEAVE, 0}},
        {.two = {{0, 2000}, {-1, 2000}, {2000, 2000}}, .from = 2600, .to = 2920, .start = 2400, .late = {0, 0, 0}},
        {.two = {{0, 2000}, {-1, 2000}, {2000, 2000}}, .from = 3600, .to = 3800, .start = 3360, .late = {0, 0, 0}},
        // From the beginning on, where the first video shows nothing yet: the copy begins with that one.
        {.one = {{-1, 1000}, {120, 2000}}, .two = {{-1, 600}, {1000, 1000}},
         .from = 0, .to = 2000, .start = 1000, .late = {0, 0, EDITS}},
        // Lists by dice, as in `test_videos_apart`.
        {.one = {{-1, 80}, {4520, 1480}, {4760, 312}}, .two = {{3640, 720}, {-1, 720}, {2680, 2000}, {4400, 1600}, {1840, 80}},
         .from = 3080, .to = 3960, .start = 2560, .late = {0, 0, 380}, .only = 2},
        {.one = {{3160, 1895}, {3440, 280}}, .two = {{-1, 400}, {4640, 240}, {3320, 1532}},
         .from = 640, .to = 920, .start = 640, .late = {NEVER, 0, NEVER}},
        {.one = {{-1, 40}, {4160, 320}, {-1, 1800}, {5320, 680}}, .two = {{3800, 978}, {40, 1360}, {2640, 1520}},
         .from = 3458, .to = 4058, .start = 2560, .late = {0, 0, 0}, .only = 2},
        {.one = {{-1, 1280}, {4160, 1833}, {4160, 400}, {-1, 200}, {3160, 1640}},
         .two = {{920, 800}, {4880, 1120}, {240, 40}, {-1, 160}, {2280, 92}},
         .from = 0, .to = 1920, .start = 0, .late = {EDITS, EDITS, EDITS}, .only = 1},
        {.one = {{2280, 1960}}, .two = {{-1, 1480}, {3960, 1200}, {3880, 2120}, {2080, 520}, {5080, 919}},
         .from = 5800, .to = 5960, .start = 5800, .late = {0, 0, EDITS}},
        {.one = {{3160, 140}, {3160, 760}, {4480, 1120}}, .two = {{-1, 2000}, {5240, 163}, {2280, 1440}, {1920, 1400}},
         .from = 3320, .to = 3760, .start = 3320, .late = {NEVER, NEVER, EDITS}},
        {.one = {{40, 109}}, .two = {{3920, 2042}, {3240, 80}, {2360, 280}},
         .from = 2160, .to = 2520, .start = 2160, .late = {NEVER, NEVER, LEAVE}},
        {.two = {{5680, 283}, {5040, 834}, {-1, 1800}, {2200, 1440}, {3440, 400}},
         .from = 812, .to = 1292, .start = 480, .late = {0, NEVER, NEVER}},
        {.one = {{2760, 280}, {320, 80}}, .two = {{4320, 120}, {2920, 124}, {5480, 520}, {2600, 640}},
         .from = 720, .to = 2160, .start = 720, .late = {300, 300, LEAVE}},
        {.one = {{-1, 360}, {4520, 280}, {-1, 680}, {4720, 1277}}, .two = {{3320, 240}, {-1, 280}, {5640, 172}, {160, 1973}, {1000, 1360}},
         .from = 3840, .to = 4320, .start = 2320, .late = {EDITS, 0, 1845}, .only = 2},
        // Its only piece begins inside of a slide, which FFmpeg hides then: it shows nothing. Or FFmpeg shows one elsewhere,
        // and has the last one of the piece before on where that plays.
        {.two = {{1600, 320}}, .from = 0, .to = 480, .start = 0, .late = {0, 0, 0}},
        {.two = {{-1, 440}, {1600, 320}}, .from = 500, .to = 700, .start = 480, .late = {0, 0, 0}},
        {.two = {{4240, 1360}, {1720, 652}}, .from = 1400, .to = 2640, .start = 960, .late = {180, NEVER, 180}},
        {.two = {{240, 280}, {5000, 880}, {-1, 880}, {1360, 580}}, .from = 1456, .to = 3536, .start = 1440, .late = {NEVER, NEVER, NEVER}},
        // By the list one is on in all of the part, or for longer than a moment, and FFmpeg shows none that comes there.
        {.two = {{-1, 1760}, {4680, 1320}, {1600, 1120}, {5760, 240}},
         .from = 4153, .to = 4553, .start = 3840, .late = {NEVER, NEVER, NEVER}},
        {.two = {{-1, 880}, {4960, 480}, {5680, 293}}, .from = 1520, .to = 2040, .start = 1440, .late = {NEVER, NEVER, NEVER}},
        {.two = {{2000, 120}, {-1, 1680}, {5240, 760}}, .from = 2080, .to = 2120, .start = 1920, .late = {NEVER, NEVER, NEVER}},
        {.two = {{-1, 760}, {3200, 705}, {-1, 880}, {4080, 280}},
         .from = 2560, .to = 2600, .start = 2400, .late = {NEVER, NEVER, NEVER}},
        {.two = {{-1, 1720}, {240, 1240}, {1440, 2196}}, .from = 3600, .to = 3680, .start = 3360, .late = {NEVER, NEVER, NEVER}},
        {.two = {{4280, 280}, {1880, 960}}, .from = 0, .to = 80, .start = 0, .late = {NEVER, NEVER, EDITS}},
        {.two = {{-1, 2600}, {1080, 1920}, {3360, 160}}, .from = 4640, .to = 5000, .start = 4320, .late = {0, 0, 0}},
        // A list may name more than the video has: a piece goes on behind the last picture, or has none, or not yet. Players hold
        // the picture next to that there.
        {.two = {{3000, 6000}}, .from = 4000, .to = 5000, .start = 3840, .late = {0, 0, NEVER}, .holds = 1},
        {.two = {{0, 1000}, {7000, 1000}}, .from = 1480, .to = 1900, .start = 1440, .late = {NEVER, NEVER, NEVER}},
        {.two = {{0, 2000}, {-500, 500}}, .from = 2440, .to = 2500, .start = 2400, .late = {NEVER, NEVER, NEVER}},
        {.two = {{5360, 640}}, .from = 520, .to = 640, .start = 480, .late = {0, LEAVE, NEVER}},
        {.two = {{5500, 2000}}, .from = 1000, .to = 1400, .start = 960, .late = {0, 0, NEVER}, .holds = 1},
        // The first three once more, out of Matroska.
        {.from = 2960, .to = 3480, .start = 2880, .late = {120, 0, 120}},
        {.from = 2600, .to = 2920, .start = 2400, .late = {NEVER, 0, NEVER}},
        {.from = 2900, .to = 2980, .start = 2880, .late = {NEVER, 0, NEVER}},
        // The last one, out of an MP4 whose header does not say when it is over.
        {.from = 5800, .to = 5960, .start = 5760, .late = {0, 0, NEVER}},
        // Slides in the first video: a pre-clip keyframe does not stand for a picture shown in the clip.
        {.one = {{3800, 1640}, {-1, 240}, {2560, 2040}}, .two = {{3640, 1600}},
         .from = 2014, .to = 2294, .start = 2000, .late = {NEVER, NEVER, EDITS}},
    };
    // Copying the slides video alone (with sound): `is_seen` catches the hidden-start miss, and `shows == 2` does not turn MKV into `COPY_EDITS`.
    static const part_t ones[] = {
        {.two = {{-1, 1720}, {240, 1240}, {1440, 2196}}, .from = 3600, .to = 3680, .late = {NEVER, NEVER, EDITS}},
        {.two = {{-1, 1000}, {2240, 120}, {-1, 1360}, {2360, 663}}, .from = 3280, .to = 3600, .late = {0, 0, 0}},
    };
    static const char *const films[] = {"slides.mp4", "slides.mkv", "fragments.mp4", "lead.mp4"};
    static const char *const outs[] = {"apart.mp4", "apart.mp4", "apart.mkv"};
    enum { ALL = sizeof(parts) / sizeof(parts[0]) };
    static const int until[] = {ALL - 5, ALL - 2, ALL - 1, ALL};
    char whole[512], film[512], out[512];
    for (int k = 0, i = 0; k < 4; k++) {
        make_videos(at(whole, films[k]), k < 2 ? 1 : k);
        media_t *m = load(whole);
        at(film, "pieces.mp4");
        for (; i < until[k]; i++) {
            if (!part_wanted(&parts[i], i)) {
                continue;
            }
            if (k != 1) {
                put_pieces(whole, film, &parts[i]);
            }
            try_part(m, k == 1 ? whole : film, &parts[i], i);
        }
        for (int j = 0; k == 0 && j < (int)(sizeof(ones) / sizeof(ones[0])); j++) {
            if (!is_read_right(&ones[j])) {
                continue;
            }
            put_pieces(whole, at(film, "pieces.mp4"), &ones[j]);
            for (int c = 0; c < 6; c++) {
                const int to = c / 2, late = ones[j].late[to];
                const int32_t want = late == NEVER ? PION_FFMPEG_E_COPY_KEY : late == EDITS ? PION_FFMPEG_E_COPY_EDITS : 0;
                int64_t zero = 0;
                const int32_t rc = copy_one(c % 2, film, at(out, outs[to]), ones[j].from, ones[j].to, to == 1, &zero);
                if (rc != want) {
                    fprintf(stderr, "one %d, copy %d: %d (want %d)\n", j, c, rc, want);
                    exit(1);
                }
                if (rc != 0) {
                    no_trace(outs[to]);
                } else {
                    unlink(out);
                }
            }
        }
        unload(m);
        unlink(whole);
    }
    unlink(film);
    check_seen_discard();
}

// A part of a film behind the beginning of it, where a slide may be on that lasts for longer than that. Each video has to begin
// there with a keyframe too, and nothing is hidden.
static void test_videos_later(void) {
    static const char *const films[] = {"videos.mp4", "slides.mp4"}, *const outs[] = {"later.mp4", "later.mkv"};
    static const part_t parts[] = {
        {.from = 2400, .to = 3600, .start = 2400, .late = {NEVER, 0, NEVER}},
        {.from = 2400, .to = 4400, .start = 2400, .late = {1680, 0, 1680}},
        {.two = {{-1, 2400}, {600, 3000}}, .from = 2400, .to = 5000, .start = 2400, .late = {1440, 0, 1440}},
        {.one = {{-1, 2520}, {600, 3000}}, .from = 1000, .to = 2440, .start = 1000, .late = {1040, 0, 1040}},
        {.from = 2600, .to = 2920, .start = 2400, .late = {NEVER, 0, NEVER}}, // of slides: the one that is on came before 2400
        {.from = 2960, .to = 3480, .start = 2880, .late = {120, 0, 120}},
    };
    static view_t first, then, want, got;
    char whole[2][512], film[512], out[512], said[256];
    media_t *of[2];
    for (int slides = 0; slides < 2; slides++) {
        make_videos(at(whole[slides], films[slides]), slides);
        of[slides] = load(whole[slides]);
    }
    for (int i = 0; i < 2 * (int)(sizeof(parts) / sizeof(parts[0])); i++) {
        const part_t *p = &parts[i / 2];
        const int late = p->late[i % 2 * 2], slides = i >= 8;
        const int64_t zero = p->start * INT64_C(1000), at_us = slides ? 1720000 : 1000000; // a keyframe is on then
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        put_pieces(whole[slides], at(film, "pieces.mp4"), p);
        int64_t start = -1, h = remuxer(at(out, outs[i % 2]), PION_FFMPEG_COPY_ALL);
        EQ(add(h, whole[slides], 0, at_us, &start), 0);
        EQ(add(h, film, p->from * INT64_C(1000), p->to * INT64_C(1000), &start), 0);
        EQ(start, zero);
        const int32_t rc = run(h);
        pion_ffmpeg_strerror(rc, said, sizeof(said)); // on this thread, before anything else
        EQ(pion_ffmpeg_remux_close(h), 0);
        EQ(rc, late == NEVER ? PION_FFMPEG_E_COPY_KEY : 0);
        if (rc != 0) {
            CHECK(strstr(said, "clip 2: stream 1 shows pictures") != NULL);
            no_trace(outs[i % 2]);
            continue;
        }
        const media_t *m = of[slides];
        media_t *f = load(film), *o = load(out);
        for (int v = 0; v < 2; v++) {
            const char *wrong = copy_shows(m, o, moved_by(o, 0), v, &got);
            film_shows(m, m, v, &first);
            film_shows(m, f, v, &then);
            want.n = 0;
            for (int k = 0; k < first.n && first.at[k] < at_us - 1001; k++) {
                put_view(&want, first.number[k], first.at[k], 0);
            }
            for (int k = 0; k < then.n && then.at[k] < p->to * INT64_C(1000) - 1001; k++) {
                if (then.at[k] > zero + (v == 1 ? late * INT64_C(1000) : 0) - 1001) {
                    put_view(&want, then.number[k], then.at[k] - zero + at_us, 0);
                }
            }
            for (int k = 0; wrong == NULL && k < want.n; k++) {
                int same = k < got.n && got.number[k] == want.number[k] && llabs(got.at[k] - want.at[k]) <= 1001;
                wrong = same ? NULL : "another picture";
            }
            wrong = wrong == NULL && got.n > want.n + 3 ? "it goes on" : wrong;
            if (wrong != NULL) {
                fprintf(stderr, "%s, video %d, clip %d: %s\n", outs[i % 2], v + 1, i / 2, wrong);
                exit(1);
            }
        }
        unload(o);
        unload(f);
        unlink(out);
    }
    for (int slides = 0; slides < 2; slides++) {
        unload(of[slides]);
        unlink(whole[slides]);
    }
    unlink(film);
}

// A film of `n` pictures of 1 s, beside which the second video has `stills` that last for `still_ms`.
typedef struct {
    int n, stills, still_ms;
    int wait_ms;       // all but the first of them are shown so long after they are decoded
    const int *behind; // each lies behind so many packets of the first one; all that are left at the end. NULL: beside those
} far_t;

static void make_far(const char *path, const far_t *f) {
    static const char mpeg4[] = "mp4\0\0mpeg4\0\0g=1\nbf=0\nqmax=4\n\0\0", mpeg2[] = "mp4\0\0mpeg2video\0\0g=1\nbf=0\nqmax=4\n\0\0";
    const int known = strstr(path, ".mp4") != NULL; // of MPEG-2 the header of an MP4 says how large it is, of MPEG-4 the first packet
    const int counts[] = {f->n, f->stills}, lasts[] = {1000, f->still_ms};
    int done[2] = {0, 0};
    char from[2][512];
    AVFormatContext *in[2] = {NULL, NULL}, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, path) >= 0);
    for (int v = 0; v < 2; v++) {
        make_frames_wh(at(from[v], v == 0 ? "one.mp4" : "two.mp4"), known ? mpeg2 : mpeg4, known ? sizeof(mpeg2) : sizeof(mpeg4), 2000000,
                       counts[v], v == 0 ? W : VIDEO_WIDE, v == 0 ? H : 32);
        EQ(avformat_open_input(&in[v], from[v], NULL, NULL), 0);
        CHECK(avformat_find_stream_info(in[v], NULL) >= 0);
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in[v]->streams[0]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = (AVRational){1, 1000};
        st->avg_frame_rate = (AVRational){1000, lasts[v]};
    }
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    while (done[0] < f->n || done[1] < f->stills) {
        const int place = f->behind != NULL && done[1] < f->stills ? f->behind[done[1]] : done[1] * f->still_ms / 1000;
        const int v = done[1] < f->stills && (done[0] == f->n || place <= done[0]);
        CHECK(av_read_frame(in[v], pkt) >= 0);
        if (pkt->stream_index == 0) {
            const AVRational ms = {1, 1000};
            const int64_t due = done[v] * (int64_t)lasts[v];
            pkt->dts = av_rescale_q(due, ms, out->streams[v]->time_base);
            pkt->pts = av_rescale_q(due + (v == 1 && done[v] > 0 ? f->wait_ms : 0), ms, out->streams[v]->time_base);
            done[v]++;
            pkt->duration = av_rescale_q(lasts[v], ms, out->streams[v]->time_base);
            pkt->stream_index = v;
            pkt->pos = -1;
            CHECK(av_write_frame(out, pkt) >= 0);
        }
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
    for (int v = 0; v < 2; v++) {
        avformat_close_input(&in[v]);
        unlink(from[v]);
    }
}

// An encoder that waits for more pictures gives out those that last for long only then: they lie far behind what the first
// video shows with them, in Matroska anywhere. And where a video is over long before a part begins nobody reads the film up to
// there.
static void test_videos_far(void) {
    static const struct { // of the second video: which one is shown there, and from when on (s)
        int from, to, hide, still, at;
    } parts[] = {
        {0, 2, 0, 0, 0}, {3, 5, 0, NEVER, 0}, {3, 5, 1, 0, 0}, {7, 9, 0, 1, 1}, {10, 12, 1, 1, 0},
    };
    static const int behind[] = {14, 16};
    char film[512], out[512];
    make_far(at(film, "far.mkv"), &(far_t){.n = 16, .stills = 2, .still_ms = 8000, .behind = behind});
    media_t *m = load(film);
    for (int i = 0; i < 2 * (int)(sizeof(parts) / sizeof(parts[0])); i++) {
        const int from = parts[i / 2].from, to = parts[i / 2].to, still = parts[i / 2].still;
        int64_t zero = from * INT64_C(1000000);
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        const char *name = parts[i / 2].hide || i % 4 == 0 ? "far.mp4" : "some.mkv";
        const tc_out_t o = {.path = at(out, name), .video = "copy", .maps = {"0:0", "0:1"}};
        const int32_t rc = i % 2 == 0           ? copy_videos(0, film, out, from * 1000, to * 1000, parts[i / 2].hide, &zero)
                           : parts[i / 2].hide ? tc_hiding(film, from * 1000, to * 1000, o)
                                               : tc_one(film, from * 1000, to * 1000, o);
        EQ(rc, still == NEVER ? PION_FFMPEG_E_COPY_KEY : 0);
        EQ(zero, from * INT64_C(1000000));
        if (rc != 0) {
            no_trace(name);
            continue;
        }
        media_t *copy = load(out);
        for (int v = 0; v < 2; v++) {
            const int is = video_of(copy, v);
            int n = 0;
            for (int k = 0; k < count(copy, is); k++) {
                const pkt_t *p = nth_packet(copy, is, k);
                if (!p->skip) {
                    const pkt_t *q = nth_packet(m, v, (v == 0 ? from : still) + n);
                    CHECK(q != NULL && p->sum == q->sum && near((int)p->pts, (v == 0 ? n : parts[i / 2].at) * 1000000, 1001));
                    n++;
                }
            }
            EQ(n, v == 0 ? to - from : 1);
        }
        unload(copy);
        unlink(out);
    }
    unload(m);
    unlink(film);
    static const struct {
        const char *name;
        far_t film;
        int from, to, hide, still, shown; // s; which one of the second video is the first, and how many are shown
    } films[] = {
        {"long.mp4", {.n = 100, .stills = 1, .still_ms = 1000}, 90, 92, 1, 0, 0},
        {"long.mkv", {.n = 100, .stills = 1, .still_ms = 1000}, 90, 92, 1, 0, 0},
        // What is on at the beginning was decoded 40 keyframes before that.
        {"early.mp4", {.n = 100, .stills = 60, .still_ms = 1000, .wait_ms = 40000}, 45, 47, 1, 5, 2},
    };
    for (int i = 0; i < 2 * (int)(sizeof(films) / sizeof(films[0])); i++) {
        const int from = films[i / 2].from, to = films[i / 2].to, before = READ();
        int64_t zero = 0;
        if (i % 2 == 0) {
            make_far(at(film, films[i / 2].name), &films[i / 2].film);
        }
        if (takes(ASAN, i, 3)) {
            const tc_out_t o = {.path = at(out, "far.mp4"), .video = "copy", .maps = {"0:0", "0:1"}};
            const int32_t rc = i % 2 == 0          ? copy_videos(0, film, out, from * 1000, to * 1000, films[i / 2].hide, &zero)
                               : films[i / 2].hide ? tc_hiding(film, from * 1000, to * 1000, o)
                                                   : tc_one(film, from * 1000, to * 1000, o);
            EQ(rc, 0);
            CHECK(i >= 4 || READ() - before <= 60);
            media_t *whole = load(film), *copy = load(out);
            const int is = video_of(copy, 1);
            int n = 0;
            for (int k = 0; is >= 0 && k < count(copy, is); k++) {
                const pkt_t *p = nth_packet(copy, is, k), *q = nth_packet(whole, 1, films[i / 2].still + n);
                if (!p->skip && p->pts < (to - from) * 1000000 - 1001) { // a `Transcoder` goes by when a picture is decoded
                    CHECK(q != NULL && p->sum == q->sum && near((int)p->pts, (int)q->pts - from * 1000000, 1001));
                    n++;
                }
            }
            EQ(n, films[i / 2].shown);
            unload(copy);
            unload(whole);
            unlink(out);
        }
        if (i % 2 == 1) {
            unlink(film);
        }
    }
}

// The index of an MP4 may not name a picture that is a keyframe. No copy begins with that one, and a part in which nothing else is
// shown of a video cannot have it: that is an error, never a copy without it.
static void test_videos_unnamed(void) {
    static const struct {
        int unnamed; // so many keyframes
        part_t part;
    } parts[] = {
        {3, {.from = 2400, .to = 3600, .late = {NEVER, NEVER, NEVER}}},
        {3, {.two = {{0, 1200}, {600, 1200}}, .from = 0, .to = 2000, .late = {NEVER, NEVER, NEVER}}},
        {3, {.two = {{0, 1200}, {2400, 1200}, {600, 1200}}, .from = 1440, .to = 2880, .late = {NEVER, NEVER, NEVER}}},
        {1, {.from = 480, .to = 1400, .late = {NEVER, NEVER, NEVER}}},
        {1, {.from = 480, .to = 3000, .start = 480, .late = {1560, 1560, 1560}}},
        {1, {.two = {{0, 1400}, {2040, 2000}}, .from = 480, .to = 1400, .late = {NEVER, NEVER, NEVER}}},
    };
    char whole[512], changed[512], film[512];
    make_videos(at(whole, "videos.mp4"), 0);
    media_t *m = load(whole);
    for (int i = 0; i < (int)(sizeof(parts) / sizeof(parts[0])); i++) {
        unname_keys(whole, at(changed, "changed.mp4"), parts[i].unnamed);
        put_pieces(changed, at(film, "pieces.mp4"), &parts[i].part);
        try_part(m, film, &parts[i].part, i);
    }
    unload(m);
    unlink(whole);
    unlink(changed);
    unlink(film);
}

// 12 s of two videos, the second with one keyframe, at its beginning. 0 = not with this FFmpeg.
// `PROGRAM`: a program stream has no header that names its streams, each is known once its first packet comes. Half a second of
// sound begins at 8 s: behind what FFmpeg reads when it opens a file, and before what it reads of the end to learn how long that
// is, which may be 500 kB.
// `LATE`: an MP4 in fragments, of which FFmpeg knows only those that it has read. The second video begins at 6 s.
// `NOTHING`: an MP4 that has the second video, but no picture of it.
enum { PROGRAM, LATE, NOTHING };
static int make_half_known(const char *path, int kind) {
    enum { SECONDS = 12 };
    const int pack = kind == PROGRAM ? 3200 : 2200;
    const char *format = kind == PROGRAM ? "vob" : "mp4";
    const int counts[] = {SECONDS * FPS, (kind == LATE ? SECONDS / 2 : SECONDS) * FPS};
    char from[2][512];
    AVFormatContext *in[2] = {NULL, NULL}, *out = NULL;
    AVDictionary *opts = NULL;
    AVPacket *pkt = av_packet_alloc();
    if (av_guess_format(format, NULL, NULL) == NULL || (kind == PROGRAM && av_find_input_format("mpeg") == NULL)) {
        av_packet_free(&pkt);
        return 0;
    }
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, format, path) >= 0);
    out->max_delay = 700000;
    out->max_interleave_delta = 0; // all are put in order, however late one begins
    if (kind == PROGRAM) { // with the rate that FFmpeg 5.1 takes by itself one video lies behind the other
        CHECK(av_dict_set(&opts, "muxrate", "20000000", 0) >= 0);
    } else if (kind == LATE) { // `frag_discont` and `avoid_negative_ts`: a video that begins later says so
        CHECK(av_dict_set(&opts, "movflags", "frag_keyframe+empty_moov+default_base_moof+global_sidx+frag_discont", 0) >= 0 &&
              av_dict_set(&opts, "avoid_negative_ts", "disabled", 0) >= 0);
    }
    make_frames(at(from[0], "one.mp4"), NAMES("mp4\0\0mpeg2video\0\0g=12\nsc_threshold=1000000000\n\0mp2\0"), 2000000, counts[0]);
    make_frames_wh(at(from[1], "two.mp4"), NAMES("mp4\0\0mpeg2video\0\0g=600\nsc_threshold=1000000000\n\0mp2\0"), 2000000, counts[1],
                   VIDEO_WIDE, 32);
    for (int v = 0; v < 2; v++) {
        EQ(avformat_open_input(&in[v], from[v], NULL, NULL), 0);
        CHECK(avformat_find_stream_info(in[v], NULL) >= 0);
    }
    for (int k = 0; k < (kind == NOTHING ? 2 : 3); k++) {
        const AVStream *of = in[k % 2]->streams[k == 2];
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, of->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = of->time_base;
    }
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
    av_dict_free(&opts);
    for (int v = 0; v < 2; v++) {
        while (av_read_frame(in[v], pkt) >= 0) {
            const AVRational ticks = in[v]->streams[pkt->stream_index]->time_base, ms = {1, 1000};
            const int k = pkt->stream_index == 0 ? v : v == 0 && kind != NOTHING ? 2 : 3;
            const int64_t at_ms = av_rescale_q(pkt->pts, ticks, ms);
            if (k < 2 || (k == 2 && (kind == LATE || (at_ms >= 8000 && at_ms < 8500)))) {
                const int more = k < 2 ? FFMAX(pack - pkt->size, 0) : 0; // of several pictures in a pack only the first has a time
                const int64_t late = k == 1 && kind == LATE ? av_rescale_q(SECONDS * 500, ms, out->streams[k]->time_base) : 0;
                CHECK(av_grow_packet(pkt, more) == 0);
                memset(pkt->data + pkt->size - more, 0, (size_t)more);
                av_packet_rescale_ts(pkt, ticks, out->streams[k]->time_base);
                pkt->pts += late;
                pkt->dts += late;
                pkt->stream_index = k;
                pkt->pos = -1;
                CHECK(av_interleaved_write_frame(out, pkt) >= 0);
            }
            av_packet_unref(pkt);
        }
        avformat_close_input(&in[v]);
        unlink(from[v]);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
    if (kind == LATE) {
        forget_fragments(path);
    } else if (kind == NOTHING) {
        forget_track(path);
    }
    int known = 2;
    if (kind == PROGRAM) { // another FFmpeg may read more of it
        EQ(avformat_open_input(&in[0], path, NULL, NULL), 0);
        CHECK(avformat_find_stream_info(in[0], NULL) >= 0);
        known = (int)in[0]->nb_streams;
        avformat_close_input(&in[0]);
    }
    return known == 2;
}

// A video that FFmpeg does not know of yet is not left out without a word, and one without a picture is not missed. For that
// nobody reads an MP4 whose header tells it.
static void test_videos_half_known(void) {
    static const char *const films[] = {"program.vob", "late.mp4", "nothing.mp4"}, *const outs[] = {"known.mp4", "known.mkv"};
    char film[512], out[512];
    for (int i = 0, is = 0; i < 18; i++) {
        const int kind = i / 6, api = i % 2, hide = i % 6 / 2 == 1, mkv = i % 6 / 2 == 2;
        const tc_out_t o = {.path = at(out, outs[mkv]), .video = "copy", .maps = {"0:0", "0:1"}};
        int64_t zero = 0;
        is = i % 6 == 0 ? make_half_known(at(film, films[kind]), kind) : is;
        if (i % 6 == 0 && !is) {
            fprintf(stderr, "%s: skipped, not with this FFmpeg\n", films[kind]);
        }
        if (is && takes(ASAN, i, 5)) {
            const int before = READ();
            const int32_t rc = api == 0 ? copy_videos(0, film, out, 4000, 7000, hide, &zero)
                               : hide   ? tc_hiding(film, 4000, 7000, o)
                                        : tc_one(film, 4000, 7000, o);
            const int read = READ() - before;
            if (rc != (kind == PROGRAM && !hide ? PION_FFMPEG_E_COPY_KEY : 0) || (kind == NOTHING && read > 400)) {
                fprintf(stderr, "%s, copy %d: %d, %d packets read\n", film, i % 6, rc, read);
                exit(1);
            }
            media_t *m = rc == 0 ? load(out) : NULL;
            for (int v = 0; m != NULL && v < 2; v++) {
                // Where nothing is hidden the part begins with the keyframe at 3840 ms. MPEG-2 is decoded one picture ahead.
                const int st = video_of(m, v), whole = hide || v == 1 ? 3 * FPS : 3 * FPS + 4;
                const int all = v == 0 || kind == PROGRAM ? whole : kind == LATE ? FPS : 0;
                int shown = 0;
                for (int k = 0; st >= 0 && k < count(m, st); k++) {
                    shown += !nth_packet(m, st, k)->skip;
                }
                CHECK(near(shown, all, all > 0 ? 2 : 0));
            }
            if (m != NULL) {
                unload(m);
                unlink(out);
            }
            no_trace(outs[mkv]);
        }
        if (i % 6 == 5) {
            unlink(film);
        }
    }
}

// Self-contained reader helper (works without `PION_FFMPEG_TESTING` too, e.g. on Windows).
typedef struct {
    int n;
    int64_t when[256];
    uint32_t what[256];
} ended_shown_t;

static void ended_play(const char *path, int video_stream, ended_shown_t *s) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {video_stream < 0 ? 1 : video_stream + 2, 0, 0, 0, 0, 0, 1}, info[9], got = 0;
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    s->n = 0;
    uint8_t *x = NULL;
    while ((got = pion_ffmpeg_reader_next(h, &x, info)) > 0) {
        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
            CHECK(s->n < 256);
            s->when[s->n] = info[1];
            s->what[s->n] = av_crc(av_crc_get_table(AV_CRC_32_IEEE), 0, x, (size_t)got);
            s->n++;
        }
        pion_ffmpeg_free(x);
    }
    EQ(got, 0);
    EQ(pion_ffmpeg_reader_close(h), 0);
}

// A film at that rate with a keyframe every `gop` pictures and `bf` B-pictures before each other one, all of which `all` gets.
// With `audio_ms > 0`, adds stereo MP2 sound lasting that long. Its video edit list shows the first `shown`.
static void make_ended_ex(const char *path, AVRational rate, int gop, int bf, int shown, int audio_ms, const char *mux_opt,
                          int frames, ended_shown_t *all) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {
        1, W, H, rate.num, rate.den, 4000000, 1, 0, 0, audio_ms > 0 ? 1 : 0, 0, 0, 0, 0,
        [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    static uint8_t rgba[W * H * 4];
    char names[256];
    int size = 0;
    if (audio_ms > 0) {
        size = snprintf(names, sizeof(names), "mp4%c%s%cmpeg4%c%cg=%d\nbf=%d\nqmax=4\nsc_threshold=1000000000\n%cmp2%c", 0,
                        mux_opt, 0, 0, 0, gop, bf, 0, 0);
    } else {
        size = snprintf(names, sizeof(names), "mp4%c%s%cmpeg4%c%cg=%d\nbf=%d\nqmax=4\nsc_threshold=1000000000\n", 0, mux_opt, 0,
                        0, 0, gop, bf);
    }
    int64_t h = writer(path, names, size + 1, cfg);
    CHECK(h > 0);
    for (int i = 0; i < frames; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(h, rgba, sizeof(rgba), -1), 1);
    }
    if (audio_ms > 0) {
        static int16_t pcm[PER * 2];
        const int need = (int)((int64_t)audio_ms * RATE / (1000 * PER)) + 1;
        for (int i = 0; i < need; i++) {
            sound(pcm, i * PER, PER);
            EQ(pion_ffmpeg_writer_audio(h, 0, (const uint8_t *)pcm, sizeof(pcm)), 0);
        }
    }
    EQ(pion_ffmpeg_writer_finish(h), 0);
    EQ(pion_ffmpeg_writer_close(h), 0);
    ended_play(path, 0, all);
    int64_t len = 0;
    uint8_t *raw = slurp(path, &len), *list = find_box(raw, len, "elst");
    const uint8_t *film = find_box(raw, len, "mvhd");
    CHECK(list != NULL && film != NULL && list[0] == 0 && list[7] == 1 && film[0] == 0);
    write_be32(list + 8, av_rescale_rnd(shown * (int64_t)rate.den, read_be32(film + 12), rate.num, AV_ROUND_DOWN));
    put_file(path, raw, len);
    free(raw);
}

static void make_ended_av(const char *path, AVRational rate, int gop, int shown, int audio_ms, ended_shown_t *all) {
    make_ended_ex(path, rate, gop, 2, shown, audio_ms, "", 48, all);
}

static void make_ended(const char *path, AVRational rate, int gop, int shown, ended_shown_t *all) {
    make_ended_av(path, rate, gop, shown, 0, all);
}

// Rewrites the 1-entry `elst` of a single-video MP4 (moov at EOF) to `n` entries (`at_ms < 0` is an empty edit).
static void set_video_elst(const char *path, const piece_t *list, int n) {
    int64_t len = 0;
    uint8_t *raw = slurp(path, &len);
    raw = realloc(raw, (size_t)len + (size_t)(12 * n + 64));
    CHECK(raw != NULL);
    uint8_t *moov = find_box(raw, len, "moov"), *trak = find_box(moov, raw + len - moov, "trak");
    uint8_t *edts = find_box(trak, raw + len - trak, "edts"), *elst = find_box(edts, raw + len - edts, "elst");
    const uint8_t *film = find_box(moov, raw + len - moov, "mvhd"), *track = find_box(trak, raw + len - trak, "mdhd");
    CHECK(elst[0] == 0 && elst[7] == 1 && film[0] == 0 && track[0] == 0);
    const int64_t begin = read_be32(elst + 12), film_ticks = read_be32(film + 12), ticks = read_be32(track + 12);
    const int more = 12 * (n - 1);
    uint8_t *const boxes[] = {moov, trak, edts, elst};
    memmove(elst + 20 + more, elst + 20, (size_t)(raw + len - elst - 20));
    len += more;
    for (int k = 0; k < 4; k++) {
        write_be32(boxes[k] - 8, read_be32(boxes[k] - 8) + more);
    }
    write_be32(elst + 4, n);
    for (int k = 0; k < n; k++) {
        write_be32(elst + 8 + 12 * k, list[k].ms * film_ticks / 1000);
        write_be32(elst + 12 + 12 * k, list[k].at < 0 ? 0xFFFFFFFF : begin + list[k].at * ticks / 1000);
        write_be32(elst + 16 + 12 * k, 0x00010000);
    }
    put_file(path, raw, len);
    free(raw);
}

// Rewrites the first GOP of a 25 fps `mpeg4` (`bf=2`) film (`I0, P3, B1, B2`) into a 1/1000 MP4 whose `elst` shows
// `[0, 120 ms)` while both `P3` (`pts=240`) and `B1` (`pts=160`) are hidden before visible `B2` (`pts=80`), putting two
// out-of-PTS-order hidden packets in `ends` using only the built-in MPEG-4 encoder.
static void make_ended_two_hidden(const char *from, const char *to) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, from, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, "mp4", to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = 0;
    st->time_base = (AVRational){1, 1000};
    AVDictionary *opts = NULL;
    CHECK(av_dict_set(&opts, "video_track_timescale", "1000", 0) >= 0);
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
    av_dict_free(&opts);
    static const int64_t dts_map[] = {-40, 0, 40, 80};
    static const int64_t pts_map[] = {0, 240, 160, 80};
    int wrote = 0;
    while (wrote < 4 && av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == 0) {
            pkt->dts = dts_map[wrote];
            pkt->pts = pts_map[wrote];
            pkt->duration = 40;
            pkt->stream_index = 0;
            pkt->pos = -1;
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
            wrote++;
        }
        av_packet_unref(pkt);
    }
    EQ(wrote, 4);
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    const piece_t one = {.at = 0, .ms = 120};
    set_video_elst(to, &one, 1);
}

// Re-muxes `from` (25 fps, bf=2) into `to` at 90 kHz so the 26th visible picture (`pts == 1000 ms`) gets a 1-tick
// `stts` duration while keeping ~25 fps `avg_frame_rate` (rounds to 0 in Matroska `1/1000`, exercising `move_behind`).
static void make_ended_one_tick(const char *from, const char *to) {
    enum { TS = 90000 };
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, from, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, "mp4", to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = 0;
    st->time_base = (AVRational){1, TS};
    AVDictionary *opts = NULL;
    CHECK(av_dict_set(&opts, "video_track_timescale", "90000", 0) >= 0);
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
    av_dict_free(&opts);
    const AVRational in_tb = in->streams[0]->time_base;
    const int64_t step = TS / 25;
    int shrunk = 0;
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == 0) {
            av_packet_rescale_ts(pkt, in_tb, st->time_base);
            pkt->stream_index = 0;
            pkt->pos = -1;
            if (shrunk) {
                pkt->dts -= step - 1; // keeps `B25`'s `stts` delta at 1 tick while preserving ~25 fps `avg_frame_rate`
                shrunk++;
            } else if (pkt->pts == TS && pkt->dts == TS) {
                pkt->duration = 1;
                shrunk = 1;
            }
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
        av_packet_unref(pkt);
    }
    CHECK(shrunk > 1 && av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    const piece_t one = {.at = 0, .ms = 1040};
    set_video_elst(to, &one, 1);
}

// Encodes a 600 Hz MPEG-4 film (`bf=2`, `gop=12`) with alternating 17/31-tick cadence (~25 fps average, `r_frame_rate = 600/1`)
// and an edit list ending after picture 25 (`pts = 593/600 s`, hiding `P27` and `B26`). On FFmpeg < 8.0, `mov` reports
// `pkt->duration == 1` tick, exercising `fix_duration`'s `guessed` repair and `Transcoder`'s `copy_packet` call.
static void make_ended_coarse600(const char *path) {
    const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    CHECK(enc != NULL);
    AVCodecContext *c = avcodec_alloc_context3(enc);
    CHECK(c != NULL);
    c->width = W;
    c->height = H;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->time_base = (AVRational){1, 600};
    c->gop_size = 12;
    c->max_b_frames = 2;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary *eo = NULL;
    CHECK(av_dict_set(&eo, "sc_threshold", "1000000000", 0) >= 0 && av_dict_set(&eo, "qmax", "4", 0) >= 0);
    CHECK(avcodec_open2(c, enc, &eo) == 0);
    av_dict_free(&eo);
    AVFormatContext *oc = NULL;
    CHECK(avformat_alloc_output_context2(&oc, NULL, "mp4", path) >= 0);
    AVStream *st = avformat_new_stream(oc, NULL);
    CHECK(st != NULL && avcodec_parameters_from_context(st->codecpar, c) >= 0);
    st->time_base = c->time_base;
    AVDictionary *mo = NULL;
    CHECK(av_dict_set(&mo, "video_track_timescale", "600", 0) >= 0);
    CHECK(avio_open(&oc->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(oc, &mo) >= 0);
    av_dict_free(&mo);
    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(f != NULL && pkt != NULL);
    f->format = c->pix_fmt;
    f->width = c->width;
    f->height = c->height;
    CHECK(av_frame_get_buffer(f, 0) == 0);
    int64_t pts = 0;
    for (int i = 0; i < 36; i++) {
        CHECK(av_frame_make_writable(f) == 0);
        memset(f->data[0], 16 + (i * 5) % 210, (size_t)f->linesize[0] * (size_t)f->height);
        memset(f->data[1], 128, (size_t)f->linesize[1] * (size_t)(f->height / 2));
        memset(f->data[2], 128, (size_t)f->linesize[2] * (size_t)(f->height / 2));
        f->pts = pts;
        pts += (i % 2 == 0) ? 17 : 31;
        CHECK(avcodec_send_frame(c, f) == 0);
        while (avcodec_receive_packet(c, pkt) >= 0) {
            pkt->stream_index = 0;
            CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
    }
    CHECK(avcodec_send_frame(c, NULL) == 0);
    while (avcodec_receive_packet(c, pkt) >= 0) {
        pkt->stream_index = 0;
        CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(oc) >= 0);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&c);
    const piece_t one = {.at = 0, .ms = 1040};
    set_video_elst(path, &one, 1);
}

// Builds a 3-edit MP4 where Edit 1 shows a late-PTS reference picture `P3` (`pts = 2000 ms`, so `!is_perm_hidden`),
// Edit 2 replays its GOP ending among B-pictures so `P3` waits in `ends` (`pts = 4080 ms`), an empty edit separates
// Edit 3, and Edit 3 starts with a short keyframe `I` (`pts = 2240 ms`, ending at `2280 ms` << `P3`'s `4120 ms`),
// exercising `put_ends(..., 0)`'s `add_shown` on hidden packets.
static void make_ended_multi_edit(const char *path) {
    char raw_path[512];
    at(raw_path, "ends_multi_src.mp4");
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, 25, 1, 4000000, 1, 0, 0, 0, 0, 0, 0, 0};
    static uint8_t rgba[W * H * 4];
    int64_t h = writer(raw_path, NAMES("mp4\0\0mpeg4\0\0g=6\nbf=3\nqmax=4\nsc_threshold=1000000000\n"), cfg);
    CHECK(h > 0);
    for (int i = 0; i < 12; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(h, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(h), 0);
    EQ(pion_ffmpeg_writer_close(h), 0);
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, raw_path, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, "mp4", path) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = 0;
    st->time_base = (AVRational){1, 1000};
    AVDictionary *opts = NULL;
    CHECK(av_dict_set(&opts, "video_track_timescale", "1000", 0) >= 0);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
    av_dict_free(&opts);
    // Keep only the first GOP (`I0, P4, B1, B2, B3`) and the second keyframe (`I6`) at `pts = 2040 ms`.
    static const int64_t dts_map[] = {-40, 0, 40, 80, 120, 2000};
    static const int64_t pts_map[] = {0, 2000, 40, 80, 120, 2040};
    int idx = 0, wrote = 0;
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == 0) {
            int take_it = idx < 5 || (idx >= 5 && (pkt->flags & AV_PKT_FLAG_KEY) != 0 && wrote == 5);
            if (take_it) {
                pkt->dts = dts_map[wrote];
                pkt->pts = pts_map[wrote];
                pkt->duration = 40;
                pkt->stream_index = 0;
                pkt->pos = -1;
                CHECK(av_interleaved_write_frame(out, pkt) >= 0);
                wrote++;
            }
            idx++;
        }
        av_packet_unref(pkt);
        if (wrote == 6) {
            break;
        }
    }
    EQ(wrote, 6);
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    unlink(raw_path);
    static const piece_t edits[] = {{.at = 0, .ms = 2080}, {.at = 0, .ms = 120}, {.at = -1, .ms = 40}, {.at = 2040, .ms = 40}};
    set_video_elst(path, edits, 4);
}

// Writes a single-GOP MP4 (`mpeg4`, `bf=3`, 25 fps, timescale 1000) whose B-frames arrive out of display order
// (`[I0, P4, B2, B3, B1]`, `pts = 0, 160, 80, 120, 40`) with an edit list ending before `P4` (`ms = 160`).
// Cutting at 60 ms buffers `[P4, B2, B3]` in `lane->held` while `lane->edit` moves past `B1`, exercising `lane->held.n == 0`.
static void make_ended_held_order(const char *path) {
    char raw_path[512];
    at(raw_path, "ends_held_src.mp4");
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, 25, 1, 4000000, 1, 0, 0, 0, 0, 0, 0, 0};
    static uint8_t rgba[W * H * 4];
    int64_t h = writer(raw_path, NAMES("mp4\0\0mpeg4\0\0g=12\nbf=3\nqmax=4\nsc_threshold=1000000000\n"), cfg);
    CHECK(h > 0);
    for (int i = 0; i < 8; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(h, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(h), 0);
    EQ(pion_ffmpeg_writer_close(h), 0);
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkts[5] = {NULL};
    CHECK(avformat_open_input(&in, raw_path, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    for (int n = 0; n < 5;) {
        AVPacket *p = av_packet_alloc();
        CHECK(p != NULL && av_read_frame(in, p) >= 0);
        if (p->stream_index == 0) {
            pkts[n++] = p;
        } else {
            av_packet_free(&p);
        }
    }
    CHECK(avformat_alloc_output_context2(&out, NULL, "mp4", path) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = 0;
    st->time_base = (AVRational){1, 1000};
    AVDictionary *opts = NULL;
    CHECK(av_dict_set(&opts, "video_track_timescale", "1000", 0) >= 0);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
    av_dict_free(&opts);
    // Original decode order is `[I0, P4, B1, B2, B3]`; reorder B-frames to `[I0, P4, B2, B3, B1]` with `pts >= dts`.
    static const int order[5] = {0, 1, 3, 4, 2};
    static const int64_t dts_map[5] = {-120, -80, -40, 0, 40};
    static const int64_t pts_map[5] = {0, 160, 80, 120, 40};
    for (int i = 0; i < 5; i++) {
        AVPacket *p = pkts[order[i]];
        p->dts = dts_map[i];
        p->pts = pts_map[i];
        p->duration = 40;
        p->stream_index = 0;
        p->pos = -1;
        CHECK(av_interleaved_write_frame(out, p) >= 0);
        av_packet_free(&pkts[order[i]]);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    unlink(raw_path);
    const piece_t one = {.at = 0, .ms = 160};
    set_video_elst(path, &one, 1);
}

// Writes a 5 fps MP4 with 8 s of audio where a leading keyframe `I0` (`dts=-200, pts=0`) is followed by GOP `[I0, P4, B3, B1, B2]`
// placing two consecutive hidden packets (`P4` at 1800 ms, `B3` at 1600 ms; `elst` ends at 1600 ms) at `dts = 800, 1000 ms` ahead
// of visible `B1, B2` (`dts = 1200, 1400 ms`). Audio > `2 * TC_BLOCKS` keeps `filter_ended == 0` so `Transcoder::stop()` at
// `~1060 ms` leaves `[P4, B3]` in `l->ends`.
static void make_ended_two_hidden_stop(const char *path) {
    static ended_shown_t dummy;
    char raw_path[512];
    at(raw_path, "ends_two_hid_src.mp4");
    make_ended_ex(raw_path, (AVRational){5, 1}, 12, 3, 8, 8000, "", 12, &dummy);
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *vpkts[5] = {NULL};
    CHECK(avformat_open_input(&in, raw_path, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, "mp4", path) >= 0);
    for (int s = 0; s < 2; s++) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[s]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = s == 0 ? (AVRational){1, 1000} : in->streams[s]->time_base;
    }
    AVDictionary *opts = NULL;
    CHECK(av_dict_set(&opts, "video_track_timescale", "1000", 0) >= 0);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
    av_dict_free(&opts);
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    int vn = 0, wrote_v = 0;
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == 0) {
            if (vn < 5) {
                vpkts[vn] = av_packet_clone(pkt);
                CHECK(vpkts[vn] != NULL);
                vn++;
                if (vn == 5 && !wrote_v) {
                    // Leading `I0` (`dts < pts` so `movenc` emits `elst`) followed by `[I0, P4, B3, B1, B2]`, all `pts >= dts`.
                    static const int order[6] = {0, 0, 1, 4, 2, 3};
                    static const int64_t dts_map[6] = {-200, 600, 800, 1000, 1200, 1400};
                    static const int64_t pts_map[6] = {0, 1000, 1800, 1600, 1200, 1400};
                    static const int64_t dur_map[6] = {800, 200, 200, 200, 200, 200};
                    CHECK((vpkts[0]->flags & AV_PKT_FLAG_KEY) != 0);
                    for (int i = 0; i < 6; i++) {
                        AVPacket *p = av_packet_clone(vpkts[order[i]]);
                        CHECK(p != NULL);
                        p->dts = dts_map[i];
                        p->pts = pts_map[i];
                        p->duration = dur_map[i];
                        p->stream_index = 0;
                        p->pos = -1;
                        CHECK(av_interleaved_write_frame(out, p) >= 0);
                        av_packet_free(&p);
                    }
                    wrote_v = 1;
                }
            }
        } else if (pkt->stream_index == 1) {
            av_packet_rescale_ts(pkt, in->streams[1]->time_base, out->streams[1]->time_base);
            pkt->pos = -1;
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
        av_packet_unref(pkt);
    }
    EQ(wrote_v, 1);
    for (int i = 0; i < vn; i++) {
        av_packet_free(&vpkts[i]);
    }
    av_packet_free(&pkt);
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    unlink(raw_path);
    const piece_t one = {.at = 0, .ms = 1600};
    set_video_elst(path, &one, 1);
}

// The edit list of a film ends among B-pictures. The picture that the last of them need comes before them in the file and is
// not shown. So it is in a copy: an MP4 does not show it, and elsewhere, or before the next clip, it is on for the last tick.
static void test_video_ended(void) {
    static const struct {
        AVRational rate;
        int gop, shown, needs; // the last one, or -1
    } films[] = {{{25, 1}, 12, 26, 27}, {{30000, 1001}, 12, 26, 27}, {{30000, 1001}, 12, 29, 30}, {{30000, 1001}, 12, 28, -1},
                 {{24, 1}, 3, 8, 9},    {{60, 1}, 3, 11, 12},        {{24000, 1001}, 24, 35, 36}, {{10, 1}, 12, 14, 15}};
    static const char *const outs[] = {"ended.mp4", "ended.mov", "ended.mkv", "ended.ts"};
    static ended_shown_t all, want, got;
    char film[512], out[512];
    at(film, "ends.mp4");
    for (int i = 0; i < (int)(sizeof(films) / sizeof(films[0])); i++) {
        const int shown = films[i].shown, needs = films[i].needs;
        const int64_t end = av_rescale(shown * INT64_C(1000000), films[i].rate.den, films[i].rate.num);
        make_ended(film, films[i].rate, films[i].gop, shown, &all);
        ended_play(film, 0, &want);
        EQ(want.n, shown);
        for (int k = 0; k < 12; k++) { // each way into each kind of file, and twice in a row
            const int turns = k / 4 == 1, twice = k / 4 == 2, is_mp4 = k % 4 < 2;
            const int64_t near_by = is_mp4 ? 1 : 2001; // Matroska counts in ms
            if (!takes(PLAIN, i * 12 + k, 5)) {
                continue;
            }
            at(out, outs[k % 4]);
            if (turns) {
                EQ(tc_one(film, 0, 0, (tc_out_t){.path = out, .video = "copy"}), 0);
            } else {
                int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
                EQ(add(h, film, 0, PION_FFMPEG_UNKNOWN, &start), 0);
                EQ(twice ? add(h, film, 0, PION_FFMPEG_UNKNOWN, &start) : 0, 0);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
            }
            ended_play(out, 0, &got);
            int n = 0;
            for (int clip = 0; clip < 1 + twice; clip++) {
                const int more = needs >= 0 && (!is_mp4 || clip < twice);
                for (int p = 0; p < shown + more; p++, n++) {
                    const int64_t when = clip * end + (p < shown ? want.when[p] : end);
                    if (n >= got.n || got.what[n] != all.what[p < shown ? p : needs] || got.when[n] > when + near_by ||
                        got.when[n] < when - near_by - (p < shown ? 0 : 1000)) {
                        fprintf(stderr, "film %d, copy %d, clip %d: picture %d is another, or at %lld us, not %lld\n", i, k, clip, p,
                                (long long)(n < got.n ? got.when[n] : -1), (long long)when);
                        exit(1);
                    }
                }
            }
            EQ(got.n, n);
            unlink(out);
        }
    }
    // With sound (shorter, equal, and longer than the video), copying or re-encoding sound: interleaving must not expose the hidden picture.
    static const int audio_lens[] = {600, 1040, 2200};
    for (int i = 0; i < 3; i++) {
        make_ended_av(film, (AVRational){30000, 1001}, 12, 26, audio_lens[i], &all);
        ended_play(film, 0, &want);
        EQ(want.n, 26);
        for (int k = 0; k < 3; k++) { // Remuxer, Transcoder video copy + audio copy, Transcoder video copy + audio re-encode
            at(out, "ended_av.mp4");
            if (k == 0) {
                int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
                EQ(add(h, film, 0, PION_FFMPEG_UNKNOWN, &start), 0);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
            } else {
                EQ(tc_one(film, 0, 0, (tc_out_t){.path = out, .video = "copy", .audio = k == 1 ? "copy" : "mp2"}), 0);
            }
            ended_play(out, 0, &got);
            EQ(got.n, 26);
            for (int p = 0; p < 26; p++) {
                CHECK(got.what[p] == want.what[p] && llabs(got.when[p] - want.when[p]) <= 1);
            }
            unlink(out);
        }
    }
    // Sound outlasting video followed by another clip in MP4: `shows_more` keeps the hidden reference at the clip end, not `lane->end`.
    {
        make_ended_av(film, (AVRational){25, 1}, 12, 26, 2200, &all);
        at(out, "ended_shows_more.mp4");
        int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
        EQ(add(h, film, 0, PION_FFMPEG_UNKNOWN, &start), 0);
        EQ(add(h, film, 0, PION_FFMPEG_UNKNOWN, &start), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        ended_play(out, 0, &got);
        EQ(got.n, 53);
        CHECK(got.what[26] == all.what[27] && got.when[26] >= 2000000);
        unlink(out);
    }
    // Long audio tail (15 s behind 1.04 s video): early `ends` flush keeps the last video packets interleaved near 1.04 s, not >4 s late.
    {
        make_ended_av(film, (AVRational){25, 1}, 12, 26, 15000, &all);
        ended_play(film, 0, &want);
        EQ(want.n, 26);
        for (int k = 0; k < 3; k++) { // Remuxer MP4, Transcoder MP4, Transcoder MKV
            at(out, k == 2 ? "ended_long.mkv" : "ended_long.mp4");
            if (k == 0) {
                int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
                EQ(add(h, film, 0, PION_FFMPEG_UNKNOWN, &start), 0);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
            } else {
                EQ(tc_one(film, 0, 0, (tc_out_t){.path = out, .video = "copy", .audio = "copy"}), 0);
            }
            ended_play(out, 0, &got);
            EQ(got.n, k == 2 ? 27 : 26);
            // Matroska shifts all tracks forward by the copied MP2 encoder delay (~10 ms) on FFmpeg < 8.1.
            const int64_t shift = k == 2 ? got.when[0] : 0;
            CHECK(shift >= 0 && shift <= 20000);
            for (int p = 0; p < 26; p++) {
                CHECK(got.what[p] == want.what[p] && llabs((got.when[p] - shift) - want.when[p]) <= (k == 2 ? 2001 : 1));
            }
            media_t *m = load(out);
            int vs = video_of(m, 0), last_v = -1;
            for (int j = 0; j < m->n; j++) {
                if (m->p[j].stream == vs) {
                    last_v = j;
                }
            }
            CHECK(last_v >= 0);
            int64_t max_a_before = 0;
            for (int j = 0; j < last_v; j++) {
                if (m->p[j].stream != vs && m->p[j].dts > max_a_before) {
                    max_a_before = m->p[j].dts;
                }
            }
            CHECK(max_a_before < 1500000);
            unload(m);
            unlink(out);
        }
    }
    // `bf=4` (`awaits_end` holds >2 packets), `Transcoder` progress (`came_us` ignores hidden MOV video), and external subtitles (`read_stop` ignores hidden MOV video).
    {
        make_ended_ex(film, (AVRational){10, 1}, 24, 4, 14, 0, "", 36, &all);
        ended_play(film, 0, &want);
        EQ(want.n, 14);
        // Remuxer MP4: 4 packets wait in `ends` (`P15` + `B11..B13`).
        at(out, "ended_bf4.mp4");
        int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
        EQ(add(h, film, 0, PION_FFMPEG_UNKNOWN, &start), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        ended_play(out, 0, &got);
        EQ(got.n, 14);
        for (int p = 0; p < 14; p++) {
            CHECK(got.what[p] == want.what[p] && llabs(got.when[p] - want.when[p]) <= 1);
        }
        unlink(out);
        // Transcoder MP4: progress `info[0]` ends at visible pictures (~1.4 s), not hidden `P15` (~1.6 s).
        {
            int64_t th = pion_ffmpeg_transcode_open(1), info[4] = {0}, max_info = 0;
            const tc_out_t o = {.path = out, .video = "copy"};
            EQ(tc_output(th, &o), 0);
            EQ(tc_input(th, film, 0, 0), 0);
            EQ(tc_start(th, ""), 0);
            int32_t rc = 1;
            while (rc == 1) {
                rc = pion_ffmpeg_transcode_step(th, 20, info);
                max_info = FFMAX(max_info, info[0]);
            }
            EQ(rc, 0);
            EQ(pion_ffmpeg_transcode_close(th), 0);
            CHECK(max_info <= 1450000);
            ended_play(out, 0, &got);
            EQ(got.n, 14);
            unlink(out);
        }
        // External subtitles beside a B-frame-ended clip: `read_stop` ignores hidden `P15` so subtitles end at ~1.4 s, not ~1.6 s.
        {
            static const char srt[] = "1\n00:00:00,000 --> 00:00:05,000\nhello\n\n";
            at(out, "ended_sub.mkv");
            int64_t sh = remuxer(out, PION_FFMPEG_COPY_ALL);
            EQ(add(sh, film, 0, PION_FFMPEG_UNKNOWN, &start), 0);
            EQ(pion_ffmpeg_remux_track(sh, NULL, 0, (const uint8_t *)srt, (int64_t)(sizeof(srt) - 1), 0, 0, NULL, 0, 0), 0);
            EQ(run(sh), 0);
            EQ(pion_ffmpeg_remux_close(sh), 0);
            media_t *m = load(out);
            int sub_s = -1;
            for (unsigned s = 0; s < m->f->nb_streams; s++) {
                if (m->f->streams[s]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                    sub_s = (int)s;
                }
            }
            CHECK(sub_s >= 0 && count(m, sub_s) == 1);
            const pkt_t *sp = nth_packet(m, sub_s, 0);
            CHECK(sp->dur >= 1350000 && sp->dur <= 1450000);
            unload(m);
            unlink(out);
        }
    }
    // Two out-of-PTS-order hidden packets in `ends` (like B-pyramid): `move_behind` gives them distinct timestamps in PTS order.
    {
        char two_hid[512];
        make_ended(film, (AVRational){25, 1}, 12, 26, &all);
        make_ended_two_hidden(film, at(two_hid, "ends_two_hid.mp4"));
        ended_play(two_hid, 0, &want);
        EQ(want.n, 2);
        // Single MP4 via Remuxer and Transcoder hides both packets.
        for (int k = 0; k < 2; k++) {
            at(out, "ended_two_hid.mp4");
            if (k == 0) {
                int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
                EQ(add(h, two_hid, 0, PION_FFMPEG_UNKNOWN, &start), 0);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
            } else {
                EQ(tc_one(two_hid, 0, 0, (tc_out_t){.path = out, .video = "copy"}), 0);
            }
            ended_play(out, 0, &got);
            EQ(got.n, 2);
            for (int p = 0; p < 2; p++) {
                CHECK(got.what[p] == want.what[p] && llabs(got.when[p] - want.when[p]) <= 1);
            }
            unlink(out);
        }
        // Two-clip MP4 join and single MKV: clip 0 gives both hidden packets distinct timestamps in PTS order (`B1` before `P3`).
        for (int k = 0; k < 2; k++) {
            at(out, k == 0 ? "ended_two_hid_join.mp4" : "ended_two_hid.mkv");
            int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
            EQ(add(h, two_hid, 0, PION_FFMPEG_UNKNOWN, &start), 0);
            EQ(k == 0 ? add(h, two_hid, 0, PION_FFMPEG_UNKNOWN, &start) : 0, 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            media_t *m = load(out);
            int vs = video_of(m, 0);
            EQ(count(m, vs), k == 0 ? 8 : 4);
            const pkt_t *p3 = nth_packet(m, vs, 1), *b1 = nth_packet(m, vs, 2), *b2 = nth_packet(m, vs, 3);
            CHECK(b1->pts > b2->pts && p3->pts > b1->pts);
            unload(m);
            unlink(out);
        }
        unlink(two_hid);
    }
    // Coarse timescale (`video_track_timescale=600`, `r_frame_rate = 600/1`): FFmpeg < 8.0 `fix_duration` `guessed` and `Transcoder`'s call.
    {
        char film600[512];
        make_ended_coarse600(at(film600, "ends_600.mp4"));
        // Last visible picture `B25` sits at `593/600 s` (`988.3 ms`); repaired duration gives `>= 1026 ms` (1 tick gives `990 ms`).
        // Remuxer 2-clip join: clip 1 starts at `>= 1020 ms`, not 37 ms early at `~990 ms`.
        at(out, "ended_600_join.mp4");
        int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_VIDEO);
        EQ(add(h, film600, 0, PION_FFMPEG_UNKNOWN, &start), 0);
        EQ(add(h, film600, 0, PION_FFMPEG_UNKNOWN, &start), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        ended_play(out, 0, &got);
        EQ(got.n, 53);
        CHECK(got.when[27] >= 1020000);
        unlink(out);
        // Transcoder video-only copy: output lasts `>= 1020 ms`, not `~990 ms`.
        at(out, "ended_600_tc.mp4");
        EQ(tc_one(film600, 0, 0, (tc_out_t){.path = out, .video = "copy"}), 0);
        media_t *m = load(out);
        CHECK(m->f->duration >= 1020000);
        unload(m);
        unlink(out);
        unlink(film600);
    }
    // Last visible picture with `duration <= 0` in output ticks (`1/90000` -> Matroska `1/1000`): `move_behind` closes its duration.
    {
        char zero_film[512];
        make_ended(film, (AVRational){25, 1}, 12, 26, &all);
        make_ended_one_tick(film, at(zero_film, "ends_zero.mp4"));
        for (int k = 0; k < 2; k++) { // Remuxer MKV, Transcoder MKV
            at(out, "ended_zero.mkv");
            if (k == 0) {
                int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
                EQ(add(h, zero_film, 0, PION_FFMPEG_UNKNOWN, &start), 0);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
            } else {
                EQ(tc_one(zero_film, 0, 0, (tc_out_t){.path = out, .video = "copy"}), 0);
            }
            ended_play(out, 0, &got);
            EQ(got.n, 27);
            CHECK(got.what[26] == all.what[27] && got.when[26] >= 1035000);
            unlink(out);
        }
        unlink(zero_film);
    }
    // Multi-edit MP4 where a hidden picture in `ends` is followed by a shorter keyframe edit: `put_ends(..., 0)` calls `add_shown`.
    {
        char multi[512];
        make_ended_multi_edit(at(multi, "ends_multi.mp4"));
        at(out, "ended_multi.mp4");
        int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL), info[3] = {0};
        EQ(add(h, multi, 0, PION_FFMPEG_UNKNOWN, &start), 0);
        EQ(pion_ffmpeg_remux_start(h), 0);
        int32_t rc = 1;
        while (rc == 1) {
            rc = pion_ffmpeg_remux_step(h, 20, info);
        }
        EQ(rc, 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        CHECK(info[0] >= 4000000);
        unlink(out);
        unlink(multi);
    }
    // Two videos of different timescales in one MP4, both ending among B-pictures: `end_exactly` combines both timescales.
    char film2[512], two[512];
    static ended_shown_t all2, want2, got2;
    make_ended(film, (AVRational){25, 1}, 12, 26, &all);
    make_ended(at(film2, "ends2.mp4"), (AVRational){30000, 1001}, 12, 26, &all2);
    ended_play(film, 0, &want);
    ended_play(film2, 0, &want2);
    {
        int64_t h = pion_ffmpeg_transcode_open(1), start = 0, info[4] = {0};
        const tc_out_t o = {.path = at(two, "ends_two.mp4"), .video = "copy", .maps = {"0:0", "1:0"}};
        EQ(tc_output(h, &o), 0);
        EQ(tc_input(h, film, 0, 0), 0);
        EQ(tc_input(h, film2, 0, 0), 0);
        EQ(tc_start(h, ""), 0);
        int32_t rc = 1;
        while (rc == 1) {
            rc = pion_ffmpeg_transcode_step(h, 20, info);
        }
        EQ(rc, 0);
        EQ(pion_ffmpeg_transcode_close(h), 0);
        ended_play(two, 0, &got);
        ended_play(two, 1, &got2);
        EQ(got.n, 26);
        EQ(got2.n, 26);
        for (int p = 0; p < 26; p++) {
            CHECK(got.what[p] == want.what[p] && llabs(got.when[p] - want.when[p]) <= 1);
            CHECK(got2.what[p] == want2.what[p] && llabs(got2.when[p] - want2.when[p]) <= 1);
        }
        // Copy that two-video MP4 once more through `Remuxer` so both streams go through `ends` in a single clip.
        at(out, "ends_two_copy.mp4");
        h = remuxer(out, PION_FFMPEG_COPY_ALL);
        EQ(add(h, two, 0, PION_FFMPEG_UNKNOWN, &start), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        ended_play(out, 0, &got);
        ended_play(out, 1, &got2);
        EQ(got.n, 26);
        EQ(got2.n, 26);
        for (int p = 0; p < 26; p++) {
            CHECK(got.what[p] == want.what[p] && llabs(got.when[p] - want.when[p]) <= 1);
            CHECK(got2.what[p] == want2.what[p] && llabs(got2.when[p] - want2.when[p]) <= 1);
        }
        unlink(out);
        unlink(two);
    }
    unlink(film2);
    // `Transcoder::stop()` cutting between a hidden reference picture's DTS and its B-picture's DTS: `trim_hidden_tail` drops it.
    make_ended_ex(film, (AVRational){5, 1}, 12, 2, 14, 4000, "", 24, &all);
    {
        media_t *m = load(film);
        int vs = video_of(m, 0), seen_vis = 0;
        int64_t hid_dts = PION_FFMPEG_UNKNOWN, hid_pts = PION_FFMPEG_UNKNOWN;
        for (int j = 0; j < count(m, vs); j++) {
            const pkt_t *p = nth_packet(m, vs, j);
            if (!p->skip) {
                seen_vis = 1;
            } else if (seen_vis && hid_dts == PION_FFMPEG_UNKNOWN) {
                hid_dts = p->dts;
                hid_pts = p->pts;
            }
        }
        unload(m);
        CHECK(hid_dts != PION_FFMPEG_UNKNOWN);
        uint32_t hid_what = 0;
        int found_hid = 0;
        for (int p = 0; p < all.n; p++) {
            if (llabs(all.when[p] - hid_pts) <= 1000) {
                hid_what = all.what[p];
                found_hid = 1;
                break;
            }
        }
        CHECK(found_hid);
        at(out, "ended_stop.mkv");
        int64_t h = pion_ffmpeg_transcode_open(1), info[4] = {0};
        // Audio is lane 0 so `info[0]` tracks audio encoding progress across the 200 ms window between `hid_dts` and its B-frame.
        const tc_out_t o = {.path = out, .video = "copy", .audio = "mp2", .maps = {"0:1", "0:0"}};
        EQ(tc_output(h, &o), 0);
        EQ(tc_input(h, film, 0, 0), 0);
        EQ(tc_start(h, ""), 0);
        int32_t rc = 1;
        while (rc == 1 && info[0] < hid_dts + 40000) {
            rc = pion_ffmpeg_transcode_step(h, 0, info);
        }
        CHECK(rc == 1 && info[0] < hid_dts + 160000);
        EQ(pion_ffmpeg_transcode_stop(h), 0);
        do {
            rc = pion_ffmpeg_transcode_step(h, 20, info);
        } while (rc == 1);
        EQ(rc, 0);
        EQ(pion_ffmpeg_transcode_close(h), 0);
        ended_play(out, -1, &got);
        CHECK(got.n >= 1 && got.n < 14);
        for (int p = 0; p < got.n; p++) {
            CHECK(got.what[p] != hid_what);
        }
        unlink(out);
    }
    unlink(film);
    // Out-of-order B-frames (`[I0, P4, B2, B3, B1]`) cut at 60 ms: `give_held` delivers `[P4, B2, B3]` while `lane->held.n > 0`
    // and `lane->edit` is already past `B1`; `put_raw` must wait until `lane->held.n == 0` so `P4` stays hidden.
    {
        char held_film[512];
        make_ended_held_order(at(held_film, "ends_held.mp4"));
        ended_play(held_film, 0, &want);
        EQ(want.n, 4);
        at(out, "ended_held.mp4");
        int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
        EQ(add(h, held_film, 0, 60000, &start), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        ended_play(out, 0, &got);
        EQ(got.n, 4);
        for (int p = 0; p < 4; p++) {
            CHECK(got.what[p] == want.what[p] && llabs(got.when[p] - want.when[p]) <= 1);
        }
        unlink(out);
        unlink(held_film);
    }
    // `Transcoder::stop()` right behind TWO consecutive hidden packets (`[P4, B3]` before `[B1, B2]`): `while` in `trim_hidden_tail`
    // drops both instead of leaking `P4`.
    {
        char two_hid[512];
        make_ended_two_hidden_stop(at(two_hid, "ends_two_hid_stop.mp4"));
        ended_play(two_hid, 0, &want);
        EQ(want.n, 4);
        at(out, "ended_stop2.mkv");
        int64_t h = pion_ffmpeg_transcode_open(1), info[4] = {0};
        const tc_out_t o = {.path = out, .video = "copy", .audio = "mp2", .maps = {"0:1", "0:0"}};
        EQ(tc_output(h, &o), 0);
        EQ(tc_input(h, two_hid, 0, 0), 0);
        EQ(tc_start(h, ""), 0);
        int32_t rc = 1;
        // `P4.dts = 800 ms`, `B3.dts = 1000 ms`, `B1.dts = 1200 ms`: stop after `B3.dts` and before `B1.dts`.
        while (rc == 1 && info[0] < 1060000) {
            rc = pion_ffmpeg_transcode_step(h, 0, info);
        }
        CHECK(rc == 1 && info[0] < 1160000);
        EQ(pion_ffmpeg_transcode_stop(h), 0);
        do {
            rc = pion_ffmpeg_transcode_step(h, 20, info);
        } while (rc == 1);
        EQ(rc, 0);
        EQ(pion_ffmpeg_transcode_close(h), 0);
        ended_play(out, -1, &got);
        EQ(got.n, 2);
        CHECK(got.what[0] == want.what[0] && got.what[1] == want.what[1]);
        unlink(out);
        unlink(two_hid);
    }
}

// The next packet of that stream. 0: there is none.
static int next_of(AVFormatContext *in, int stream, AVPacket *pkt) {
    int rc;
    while ((rc = av_read_frame(in, pkt)) >= 0 && pkt->stream_index != stream) {
        av_packet_unref(pkt);
    }
    return rc >= 0;
}

// Writes `from` (25 fps, `bf=2`, its sound the second stream) again, as a film whose sound lies 4 s ahead of its pictures in the
// file and whose edit list shows the first `shown`.
static void make_ended_ahead(const char *from, const char *to, int shown) {
    AVFormatContext *in[2] = {NULL, NULL}, *out = NULL; // one for the pictures, one for the sound
    AVPacket *pkt[2] = {av_packet_alloc(), av_packet_alloc()};
    int more[2];
    CHECK(pkt[0] != NULL && pkt[1] != NULL && avformat_alloc_output_context2(&out, NULL, "mp4", to) >= 0);
    for (int k = 0; k < 2; k++) {
        CHECK(avformat_open_input(&in[k], from, NULL, NULL) == 0 && avformat_find_stream_info(in[k], NULL) >= 0);
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in[k]->streams[k]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = in[k]->streams[k]->time_base;
        more[k] = next_of(in[k], k, pkt[k]);
    }
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    const AVRational tb[2] = {in[0]->streams[0]->time_base, in[1]->streams[1]->time_base};
    while (more[0] || more[1]) {
        const int k = !more[0] || (more[1] && av_compare_ts(pkt[1]->dts, tb[1], pkt[0]->dts + 4 * tb[0].den / tb[0].num, tb[0]) < 0);
        pkt[k]->flags &= ~AV_PKT_FLAG_DISCARD;
        av_packet_rescale_ts(pkt[k], tb[k], out->streams[k]->time_base);
        pkt[k]->pos = -1;
        CHECK(av_write_frame(out, pkt[k]) >= 0);
        av_packet_unref(pkt[k]);
        more[k] = next_of(in[k], k, pkt[k]);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    for (int k = 0; k < 2; k++) {
        avformat_close_input(&in[k]);
        av_packet_free(&pkt[k]);
    }
    const piece_t one = {.at = 0, .ms = shown * 40};
    set_video_elst(to, &one, 1);
}

// An input that is read as it lies in the file, as from a server without ranges, may give sound of long behind the end of the
// video while the hidden picture and only the first of the two that need it have come. Neither is written before the other one,
// nor where a clip ends 1 ms after that one begins, which comes all the same.
static void test_video_ended_ahead(void) {
    static ended_shown_t all, want, got;
    const AVClass *mov = av_find_input_format("mov")->priv_class;
    if (av_opt_find(&mov, "interleaved_read", NULL, 0, AV_OPT_SEARCH_FAKE_OBJ) == NULL) {
        printf("skipped: an MP4 read as it lies in the file, which this FFmpeg cannot be told\n");
        return;
    }
    const words_t by_place = words("|interleaved_read|0");
    char whole[512], film[512], out[512];
    make_ended_ex(at(whole, "ends.mp4"), (AVRational){25, 1}, 12, 2, 36, 9000, "", 36, &all);
    make_ended_ahead(whole, at(film, "ends_ahead.mp4"), 27);
    ended_play(film, 0, &want);
    EQ(want.n, 27);
    for (int k = 0; k < 7; k++) { // Remuxer: MP4, cut, twice in a row, MKV. Transcoder: MP4, cut, MKV
        const int turns = k >= 4, twice = k == 2, cut = k == 1 || k == 5, is_mp4 = k != 3 && k != 6;
        const int64_t end = cut ? 1041000 : PION_FFMPEG_UNKNOWN;
        at(out, is_mp4 ? "ended_ahead.mp4" : "ended_ahead.mkv");
        if (turns) {
            const tc_out_t o = {.path = out, .video = "copy", .audio = "copy"};
            int64_t h = pion_ffmpeg_transcode_open(1), info[4] = {0};
            EQ(tc_output(h, &o), 0);
            EQ(pion_ffmpeg_transcode_input(h, film, (int64_t)strlen(film), NULL, 0, 0, end, 0, by_place.text, cut ? 0 : by_place.len), 0);
            EQ(tc_start(h, ""), 0);
            EQ(tc_steps(h, info), 0);
            EQ(pion_ffmpeg_transcode_close(h), 0);
        } else {
            int64_t start = 0, h = remuxer(out, PION_FFMPEG_COPY_ALL);
            for (int clip = 0; clip < 1 + twice; clip++) {
                EQ(cut ? 0 : pion_ffmpeg_remux_input(h, by_place.text, by_place.len), 0);
                EQ(add(h, film, 0, end, &start), 0);
            }
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
        }
        ended_play(out, 0, &got);
        const int seen = twice || !is_mp4; // the hidden one, behind the others of its clip
        EQ(got.n, 27 + seen + 27 * twice);
        for (int p = 0; p < 27; p++) {
            CHECK(got.what[p] == want.what[p] && llabs(got.when[p] - got.when[0] - want.when[p]) <= (is_mp4 ? 1 : 2001));
        }
        CHECK(!seen || (got.what[27] == all.what[27] && got.when[27] - got.when[0] >= (turns ? 1075000 : 8900000)));
        CHECK(!twice || (got.what[28] == want.what[0] && got.what[54] == want.what[26]));
        unlink(out);
    }
    unlink(whole);
    unlink(film);
}

// Of a part in which the only video shows nothing yet a `Transcoder` copies the sound if it begins with the film, and none of
// the pictures that are hidden there. Any other part begins where that video does, so there is nothing before that.
static void test_video_unseen(void) {
    static const char *const outs[] = {"unseen.mp4", "unseen.mkv"};
    char whole[512], film[512], out[512];
    make_frames(at(whole, "all.mp4"), NAMES("mp4\0\0mpeg4\0\0g=12\nbf=2\nqmax=4\nsc_threshold=1000000000\n\0mp2\0"), 4000000, 90);
    make_sound_first(whole, at(film, "late.mp4"), 2, 0);
    for (int k = 0; k < 2; k++) {
        const tc_out_t o = {.path = at(out, outs[k]), .video = "copy", .audio = "copy"};
        EQ(tc_one(film, 0, 300, o), 0);
        media_t *m = load(out);
        const int sound = (int)m->f->nb_streams - 1;
        EQ(sound, k); // an MP4 leaves out a video of which nothing comes
        CHECK(m->n == count(m, sound) && m->n >= 12 && m->n <= 14);
        unload(m);
        unlink(out);
        EQ(tc_one(film, 100, 300, o), PION_FFMPEG_E_EMPTY);
        EQ(tc_one(film, 100, 0, o), k == 0 ? 0 : PION_FFMPEG_E_COPY_EDITS); // the first picture needs hidden ones
        if (k == 0) {
            m = load(out);
            const pkt_t *first = nth_packet(m, 0, 0);
            CHECK(first->skip && first->key && nth_packet(m, 1, 0)->pts > -100000);
            unload(m);
            unlink(out);
        }
        CHECK(fopen(out, "rb") == NULL);
    }
    unlink(whole);
    unlink(film);
}

// A copy that is told to stop keeps whatever there is, though the second video showed nothing it can begin with so far. Of a
// film that breaks off before it does, that is what there is to say.
static void test_videos_kept(void) {
    char film[512], broken[512], out[512];
    int64_t len = 0, info[4], start = 0;
    make_videos(at(film, "videos.mkv"), 0);
    uint8_t *data = slurp(film, &len);
    put_file(at(broken, "broken.mkv"), data, len * 55 / 100);
    free(data);
    at(out, "some.mp4");
    for (int i = 0; i < 5; i++) {
        const int turns = i % 2, is_broken = i >= 2; // by the `Transcoder`; the last one is told to keep what there is
        int64_t h = turns ? pion_ffmpeg_transcode_open(1) : remuxer(out, PION_FFMPEG_COPY_ALL);
        if (turns) {
            const tc_out_t o = {.path = out, .video = "copy", .audio = "copy", .maps = {"0:0", "0:1", "0:2"}};
            EQ(tc_output(h, &o), 0);
            EQ(tc_input(h, is_broken ? broken : film, 2400, is_broken ? 0 : 3600), 0);
            EQ(tc_start(h, ""), 0);
        } else {
            EQ(i == 4 ? pion_ffmpeg_remux_keep_cut(h) : 0, 0);
            EQ(add(h, is_broken ? broken : film, 2400000, is_broken ? PION_FFMPEG_UNKNOWN : 3600000, &start), 0);
            EQ(pion_ffmpeg_remux_start(h), 0);
        }
        int32_t rc = 1;
        info[0] = 0;
        while (rc == 1 && (is_broken || info[0] < (turns ? 1 : 200000))) { // a `Transcoder` reads ahead of that
            rc = turns ? pion_ffmpeg_transcode_step(h, 0, info) : pion_ffmpeg_remux_step(h, 0, info);
        }
        EQ(rc, i == 4 ? 0 : is_broken ? PION_FFMPEG_E_INPUT_CUT : 1);
        if (!is_broken || turns) {
            EQ(turns ? pion_ffmpeg_transcode_stop(h) : pion_ffmpeg_remux_stop(h), 0);
            do {
                rc = turns ? pion_ffmpeg_transcode_step(h, 20, info) : pion_ffmpeg_remux_step(h, 0, info);
            } while (rc == 1);
            EQ(rc, 0);
        }
        EQ(turns ? pion_ffmpeg_transcode_close(h) : pion_ffmpeg_remux_close(h), 0);
        if (rc != 0) {
            no_trace("some.mp4");
            continue;
        }
        media_t *o = load(out);
        CHECK(count(o, video_of(o, 0)) >= (is_broken ? 20 : 1) && video_of(o, 1) < 0);
        unload(o);
        unlink(out);
    }
    unlink(broken);
    unlink(film);
}
