// Inputs that break off (pion_ffmpeg_cut.h), part of pion_ffmpeg_test.c.

// What a reader gave: each picture and piece of sound by its kind, time and content.
typedef struct took {
    int n;
    struct {
        int64_t kind, pts;
        uint64_t sum;
    } f[1024];
} took_t;

static int64_t cut_read(int64_t r, took_t *t) {
    int64_t info[15], n = 0;
    uint8_t *out = NULL;
    t->n = 0;
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        CHECK(t->n < 1024);
        t->f[t->n].kind = info[0];
        t->f[t->n].pts = info[1];
        t->f[t->n++].sum = sum_of(out, (int)n);
        pion_ffmpeg_free(out);
    }
    return n;
}

// Everything in `some` is in `all` as well, and it is something.
static void cut_is_part(const took_t *some, const took_t *all) {
    int k = 0;
    for (int i = 0; i < some->n; i++) {
        for (k = 0; k < all->n && (all->f[k].kind != some->f[i].kind || all->f[k].pts != some->f[i].pts); k++) {
        }
        CHECK(k < all->n && all->f[k].sum == some->f[i].sum);
    }
    CHECK(some->n > 0);
}

#if !WITH_TSAN
static int32_t cut_copy(const char *from, const uint8_t *data, int64_t len, const char *to, int64_t end, int keep, int32_t *was_cut) {
    unlink(to);
    int64_t actual = 0, h = remuxer(to, PION_FFMPEG_COPY_ALL);
    if (keep) {
        EQ(pion_ffmpeg_remux_keep_cut(h), 0);
    }
    int32_t rc = data == NULL ? add(h, from, 0, end, &actual) : pion_ffmpeg_remux_add(h, NULL, 0, data, len, 0, end, 0, &actual);
    rc = rc == 0 ? run(h) : rc; // of what lacks a whole stream it is known at once
    char said[256] = "";
    pion_ffmpeg_strerror(rc, said, sizeof(said)); // on this thread, before anything else
    *was_cut = pion_ffmpeg_remux_was_cut(h);
    EQ(pion_ffmpeg_remux_keep_cut(h), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_remux_close(h), 0);
    if (rc == PION_FFMPEG_E_INPUT_CUT) {
        CHECK(!keep && strstr(said, "clip 1 breaks off") != NULL && strstr(said, "`keep_cut`") != NULL);
        no_trace(strrchr(to, '/') + 1);
    }
    return rc;
}

// The packets of each stream of `some` are the first ones of `all`. Returns how many there are.
static int cut_is_front(const char *some, const media_t *all) {
    media_t *m = load(some);
    int n = m->n;
    EQ(m->f->nb_streams, all->f->nb_streams);
    for (int s = 0; s < (int)m->f->nb_streams; s++) {
        for (int i = 0; i < count(m, s); i++) {
            const pkt_t *a = &m->p[nth(m, s, i)], *b = &all->p[nth(all, s, i)];
            CHECK(a->size == b->size && a->sum == b->sum);
        }
    }
    unload(m);
    return n;
}
#endif // !WITH_TSAN

// How many packets the plain demuxer finds whole.
static int cut_whole(const char *path) {
    AVFormatContext *f = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&f, path, NULL, NULL) == 0);
    int n = 0;
    for (; av_read_frame(f, pkt) >= 0; av_packet_unref(pkt)) {
        n += (pkt->flags & AV_PKT_FLAG_CORRUPT) == 0;
    }
    av_packet_free(&pkt);
    avformat_close_input(&f);
    return n;
}

// The small builds in `bundled/` cannot make every film.
static int cut_can_make(const char *name) {
    int can = strstr(name, ".flv") == NULL || avcodec_find_encoder_by_name("flv") != NULL;
    if (!can) {
        printf("skipped: %s that breaks off, no encoder\n", name);
    }
    return can;
}

typedef struct cut_spec {
    const char *name, *names;
    int64_t len;
    int told;
} cut_spec_t;

static const cut_spec_t CUT_ALL[] = {
    {"i.mp4", NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0g=6\nbf=2\n\0aac\0"), 10},
    {"i.mov", NAMES("mov\0movflags=+faststart\n\0mpeg4\0\0g=6\n\0pcm_s16le\0"), 10},
    {"f.mp4", NAMES("mp4\0movflags=+frag_keyframe+empty_moov+default_base_moof\n\0mpeg4\0\0g=6\n\0aac\0"), 7},
    {"i.mkv", NAMES("matroska\0\0mpeg4\0\0g=6\nbf=2\n\0aac\0"), 10},
    {"i.avi", NAMES("avi\0\0mpeg4\0\0g=6\n\0pcm_s16le\0"), 8},
    {"i.flv", NAMES("flv\0\0flv\0\0g=6\n\0aac\0"), 8},
};

#if !WITH_TSAN
static void test_broken_off(void) {
    // `told`: of ten places, the least at which it is known. The others lie between two packets or fragments.
    char path[512], broken[512], full[512], to[512];
    static took_t whole, some, again;
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    int32_t was = 0;
    for (size_t k = 0; k < sizeof(CUT_ALL) / sizeof(CUT_ALL[0]); k++) {
        if (!cut_can_make(CUT_ALL[k].name)) {
            continue;
        }
        make_frames(at(path, CUT_ALL[k].name), CUT_ALL[k].names, CUT_ALL[k].len, 0, 18);
        snprintf(broken, sizeof(broken), "%s/cut-%s", g_dir, CUT_ALL[k].name);
        int flv = strcmp(CUT_ALL[k].name, "i.flv") == 0; // Matroska cannot hold its codec
        at(full, flv ? "full.flv" : "full.mkv");          // it stays open, so Windows lets nobody write over it
        at(to, flv ? "kept.flv" : "kept.mkv");
        int64_t len = 0;
        uint8_t *data = slurp(path, &len);
        int64_t r = reader(path, 1, 1);
        EQ(cut_read(r, &whole), 0);
        EQ(pion_ffmpeg_reader_seek(r, 0), 0);
        EQ(cut_read(r, &again), 0);
        int more = again.n - whole.n; // FFmpeg 9.1 gives what an encoder puts before the sound after a seek only
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(cut_copy(path, NULL, 0, full, PION_FFMPEG_UNKNOWN, 0, &was), 0);
        EQ(was, 0);
        media_t *film = load(full);
        EQ(cut_copy(path, NULL, 0, to, PION_FFMPEG_UNKNOWN, 1, &was), 0);
        EQ(was, 0);
        EQ(cut_is_front(to, film), film->n);
        int told = 0;
        for (int i = 0; i < 10; i++) {
            int64_t n = len * (55 + 3 * i) / 100 + i;
            put_file(broken, data, n);
            r = reader(broken, 1, 1);
            if (r == AVERROR_INVALIDDATA && strcmp(CUT_ALL[k].name, "f.mp4") == 0 && avformat_version() >= AV_VERSION_INT(63, 0, 0)) {
                told++; // FFmpeg 9.1 refuses a description of a fragment that is cut
                continue;
            }
            int64_t rc = cut_read(r, &some);
            cut_is_part(&some, &whole);
            CHECK(rc == 0 || rc == PION_FFMPEG_E_INPUT_CUT);
            if (rc != 0) {
                char said[256];
                pion_ffmpeg_strerror((int32_t)rc, said, sizeof(said));
                CHECK(strstr(said, "breaks off") != NULL && strstr(said, "keep_cut") == NULL);
            }
            uint8_t *out = NULL;
            int64_t info[15];
            EQ(pion_ffmpeg_reader_next(r, &out, info), rc); // it stays so
            told += rc != 0;
            if (!takes(ASAN, (int)k * 10 + i, 7)) {
                EQ(pion_ffmpeg_reader_close(r), 0);
                continue;
            }
            EQ(pion_ffmpeg_reader_seek(r, 0), 0);
            EQ(cut_read(r, &again), rc);
            EQ(again.n, some.n + more);
            EQ(pion_ffmpeg_reader_close(r), 0);
            // The copy says the same, and with `keep_cut` it has all that is whole.
            int exp_whole = cut_whole(broken);
            EQ(cut_copy(broken, NULL, 0, to, PION_FFMPEG_UNKNOWN, 0, &was), rc);
            EQ(was, rc != 0);
            EQ(cut_copy(broken, NULL, 0, to, PION_FFMPEG_UNKNOWN, 1, &was), 0);
            EQ(was, rc != 0);
            EQ(cut_is_front(to, film), exp_whole);
            // What lies before the place is all that this one needs.
            EQ(cut_copy(broken, NULL, 0, to, 240000, 0, &was), 0);
            EQ(was, 0);
            // From memory.
            EQ(cut_copy(NULL, data, n, to, PION_FFMPEG_UNKNOWN, 0, &was), rc);
            EQ(cut_copy(NULL, data, n, to, PION_FFMPEG_UNKNOWN, 1, &was), 0);
            EQ(was, rc != 0);
            EQ(cut_is_front(to, film), exp_whole);
            r = pion_ffmpeg_reader_open_bytes(data, n, cfg);
            CHECK(r > 0);
            EQ(cut_read(r, &again), rc);
            EQ(again.n, some.n);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        printf("    %s: told at %d of 10\n", CUT_ALL[k].name, told);
        CHECK(told >= CUT_ALL[k].told);
        unload(film);
        free(data);
        unlink(path);
        unlink(broken);
        unlink(full);
        unlink(to);
    }
}

// Behind the end the last picture passed is the one that was shown last. In particular, a B-picture shown before
// the keyframe but stored behind it must not put the time back when we jump to that keyframe.
static void cut_steps(int64_t r, int64_t rc, const took_t *some) {
    int64_t n, info[15];
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_reader_seek(r, 9000000), 0);
    int64_t last_us = INT64_MIN;
    while ((n = pion_ffmpeg_reader_next_step(r, &out, info)) > 0) {
        EQ(info[0], PION_FFMPEG_KIND_PASSED);
        CHECK(info[1] > last_us);
        last_us = info[1];
    }
    EQ(n, rc);
    n = pion_ffmpeg_reader_passed(r, &out, info);
    EQ(n > 0, some->n > 0);
    if (n > 0) {
        uint8_t *last = malloc((size_t)n);
        CHECK(last != NULL);
        EQ(pion_ffmpeg_reader_picture(r, out, last, n), 0);
        EQ(info[1], some->f[some->n - 1].pts);
        EQ(sum_of(last, (int)n), some->f[some->n - 1].sum);
        free(last);
    }
}

// Whole films, and ones that break off, even within a keyframe, where none begins that could be decoded.
static void test_broken_steps(void) {
    char path[512], broken[512];
    static took_t whole, some;
    for (size_t k = 0; k < sizeof(CUT_ALL) / sizeof(CUT_ALL[0]); k++) {
        if (!cut_can_make(CUT_ALL[k].name)) {
            continue;
        }
        make_frames(at(path, CUT_ALL[k].name), CUT_ALL[k].names, CUT_ALL[k].len, 0, 18);
        snprintf(broken, sizeof(broken), "%s/cut-%s", g_dir, CUT_ALL[k].name);
        int64_t len = 0;
        uint8_t *data = slurp(path, &len);
        int64_t r = reader(path, 1, 0);
        EQ(cut_read(r, &whole), 0);
        cut_steps(r, 0, &whole);
        EQ(pion_ffmpeg_reader_close(r), 0);
        for (int i = 0; i < 60; i++) {
            if (!takes(PLAIN, (int)k * 60 + i, 13)) {
                continue;
            }
            put_file(broken, data, len * (300 + 11 * i) / 1000 + i);
            r = reader(broken, 1, 0);
            if (r <= 0) {
                continue; // `test_broken_off` says which, and why
            }
            int64_t rc = cut_read(r, &some);
            cut_steps(r, rc, &some);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        free(data);
        unlink(path);
        unlink(broken);
    }
    printf("ok the last picture of a film that breaks off\n");
}
#endif // !WITH_TSAN

// The threaded part of `test_broken_off`: reading a cut film from a feed and piece by piece (so TSan runs it without
// repeating the single-threaded file/copy sweeps above).
static void test_broken_off_feed(void) {
    char path[512];
    static took_t whole, some, again;
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    for (size_t k = 0; k < sizeof(CUT_ALL) / sizeof(CUT_ALL[0]); k++) {
        if (!cut_can_make(CUT_ALL[k].name)) {
            continue;
        }
        make_frames(at(path, CUT_ALL[k].name), CUT_ALL[k].names, CUT_ALL[k].len, 0, 18);
        int64_t len = 0;
        uint8_t *data = slurp(path, &len);
        int64_t r = reader(path, 1, 1);
        EQ(cut_read(r, &whole), 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        int told = 0;
        for (int i = 0; i < 10; i += 5) {
            int64_t n = len * (55 + 3 * i) / 100 + i;
            r = pion_ffmpeg_reader_open_bytes(data, n, cfg);
            if (r == AVERROR_INVALIDDATA && strcmp(CUT_ALL[k].name, "f.mp4") == 0 && avformat_version() >= AV_VERSION_INT(63, 0, 0)) {
                told++;
                continue;
            }
            CHECK(r > 0);
            int64_t rc = cut_read(r, &some);
            EQ(pion_ffmpeg_reader_close(r), 0);
            CHECK(rc == 0 || rc == PION_FFMPEG_E_INPUT_CUT);
            told += rc != 0;
            if (!takes(ASAN, (int)k * 2 + i / 5, 3)) {
                continue;
            }
            pthread_t t;
            server_t v;
            server(data, n, 4096, 60000, &t, &v);
            r = pion_ffmpeg_reader_open_feed(v.feed, cfg);
            CHECK(r > 0);
            EQ(cut_read(r, &again), rc);
            EQ(again.n, some.n);
            EQ(pion_ffmpeg_reader_close(r), 0);
            pthread_join(t, NULL);
            EQ(pion_ffmpeg_feed_close(v.feed), 0);
            if (strcmp(CUT_ALL[k].name, "f.mp4") == 0) { // the one of them that parts may be
                giver_t g = {.data = data, .len = n, .piece = 10, .most = 64};
                r = pion_ffmpeg_reader_open_parts(parts_of(&g, "mov", 60000, &t), cfg);
                CHECK(r > 0);
                EQ(cut_read(r, &again), rc);
                cut_is_part(&again, &whole);
                EQ(pion_ffmpeg_reader_close(r), 0);
                parts_gone(&g, t);
            }
        }
        CHECK(told > 0);
        free(data);
        unlink(path);
    }
}

// Where the packets of a film lie, and when each is due.
typedef struct lies {
    int n;
    struct {
        int64_t pos, size, us;
        int stream;
    } p[1024];
} lies_t;

static void cut_lies(const char *path, lies_t *l) {
    AVFormatContext *f = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&f, path, NULL, NULL) == 0);
    for (l->n = 0; av_read_frame(f, pkt) >= 0; av_packet_unref(pkt)) {
        CHECK(l->n < 1024);
        l->p[l->n].pos = pkt->pos;
        l->p[l->n].size = pkt->size;
        l->p[l->n].us = av_rescale_q(pkt->dts, f->streams[pkt->stream_index]->time_base, (AVRational){1, 1000000});
        l->p[l->n++].stream = pkt->stream_index;
    }
    av_packet_free(&pkt);
    avformat_close_input(&f);
}

// The same film, `slower` than it was, with all its sound in front of the pictures; or behind them (`sound` 0), where what is
// behind begins `later` seconds.
static void cut_apart(const char *from, const char *to, int sound, int slower, int later) {
    AVFormatContext *in = NULL, *out = NULL;
    EQ(avformat_open_input(&in, from, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0 && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    for (unsigned i = 0; i < in->nb_streams; i++) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[i]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = in->streams[i]->time_base;
    }
    AVDictionary *how = NULL;
    av_dict_set(&how, "movflags", "+faststart", 0);
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &how) >= 0);
    av_dict_free(&how);
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    for (int i = 0; i < 2; i++) {
        int kind = i == 0 ? sound : !sound;
        EQ(avformat_seek_file(in, -1, INT64_MIN, 0, 0, 0) < 0, 0);
        while (av_read_frame(in, pkt) >= 0) {
            if ((in->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) == kind) {
                av_packet_rescale_ts(pkt, in->streams[pkt->stream_index]->time_base, out->streams[pkt->stream_index]->time_base);
                pkt->pos = -1;
                int64_t shift = i == 0 ? 0 : av_rescale_q(later, (AVRational){1, 1}, out->streams[pkt->stream_index]->time_base);
                pkt->pts = pkt->pts * slower + shift;
                pkt->dts = pkt->dts * slower + shift;
                pkt->duration *= slower;
                CHECK(av_write_frame(out, pkt) >= 0);
            }
            av_packet_unref(pkt);
        }
    }
    av_packet_free(&pkt);
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
}

#if !WITH_TSAN
// Exactly where something that is wanted is missing, by when it is due and in which stream.
static void test_broken_exactly(void) {
    char film[512], apart[512], broken[512], to[512], said[256];
    static lies_t l;
    static took_t whole, some;
    int64_t len = 0, actual = 0;
    make(at(film, "e.mov"), NAMES("mov\0movflags=+faststart\n\0mpeg4\0\0g=12\n\0pcm_s16le\0"), 0);
    uint8_t *data = slurp(film, &len);
    cut_lies(film, &l);
    at(broken, "e-cut.mov");
    at(to, "e-out.mkv");
    // Any end of a clip near the place, in steps of half a picture.
    int64_t n = len * 6 / 10, first = INT64_MAX;
    for (int i = 0; i < l.n; i++) {
        first = l.p[i].pos + l.p[i].size > n ? FFMIN(first, l.p[i].us) : first;
    }
    CHECK(first > 400000 && first < 1900000);
    put_file(broken, data, n);
    for (int64_t end = first - 80000; end <= first + 80000; end += 20000) {
        int32_t was = 0;
        EQ(cut_copy(broken, NULL, 0, to, end, 0, &was), end > first ? PION_FFMPEG_E_INPUT_CUT : 0);
        EQ(was, end > first);
    }
    // All the sound comes first in this one, so it is whole where the pictures are not.
    at(apart, "e2.mov");
    cut_apart(film, apart, 1, 1, 0);
    free(data);
    data = slurp(apart, &len);
    cut_lies(apart, &l);
    for (int k = 0; k < 5; k++) { // the sound alone, the pictures alone, both; and both without the last ten pictures or the last 45,
                                  // which is more than the second within which FFmpeg reads what lies first
        int sound = k != 1, pictures = k != 0, lacks = k == 4 ? 45 : k == 3 ? 10 : pictures;
        for (int i = 0; i < l.n; i++) { // where the first picture begins that is lacking, or would be
            int behind = 0;
            for (int j = 0; j < l.n; j++) {
                behind += l.p[j].pos > l.p[i].pos;
            }
            n = behind == FFMAX(lacks, 1) - 1 ? l.p[i].pos : n;
        }
        put_file(broken, data, n + 1);
        int64_t r;
        if (k <= 2) { // k = 2, 3, 4 all read both streams of the same `apart`
            r = reader(apart, pictures, sound);
            EQ(cut_read(r, &whole), 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        r = reader(broken, pictures, sound);
        EQ(cut_read(r, &some), lacks ? PION_FFMPEG_E_INPUT_CUT : 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        cut_is_part(&some, &whole);
        EQ(some.n, whole.n - lacks);
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {pictures, sound, 0, 0, 0, 0, 1};
        r = pion_ffmpeg_reader_open_bytes(data, n + 1, cfg);
        CHECK(r > 0);
        EQ(cut_read(r, &some), lacks ? PION_FFMPEG_E_INPUT_CUT : 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(some.n, whole.n - lacks);
        int64_t h = remuxer(to, k == 0 ? PION_FFMPEG_COPY_AUDIO : k == 1 ? PION_FFMPEG_COPY_VIDEO : PION_FFMPEG_COPY_ALL);
        EQ(add(h, broken, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        int32_t rc = run(h);
        pion_ffmpeg_strerror(rc, said, sizeof(said));
        EQ(rc, lacks ? PION_FFMPEG_E_INPUT_CUT : 0);
        CHECK(!lacks || strstr(said, "clip 1 breaks off") != NULL);
        EQ(pion_ffmpeg_remux_close(h), 0);
        unlink(to);
    }
    free(data);
    unlink(film);
    unlink(apart);
    unlink(broken);
    // The sound goes on for more than ten seconds past the end of the clip, which the pictures do not reach.
    make(at(film, "e.mp4"), NAMES("mp4\0\0mpeg4\0\0g=12\n\0" AAC_FULL), 0);
    cut_apart(film, at(apart, "e2.mp4"), 1, 8, 0);
    data = slurp(apart, &len);
    cut_lies(apart, &l);
    first = n = INT64_MAX;
    for (int i = 0; i < l.n; i++) { // the first picture from two seconds on is gone
        if (l.p[i].stream == 0 && l.p[i].us >= 2000000 && l.p[i].us < first) {
            first = l.p[i].us;
            n = l.p[i].pos;
        }
    }
    for (int i = 0; i < l.n; i++) {
        CHECK(l.p[i].stream == 0 || l.p[i].pos < n);
    }
    put_file(broken, data, n);
    for (int k = 0; k < 4; k++) {
        int32_t was = 0;
        EQ(cut_copy(broken, NULL, 0, to, k < 2 ? first + 1000000 : first / 2, k % 2, &was), k == 0 ? PION_FFMPEG_E_INPUT_CUT : 0);
        EQ(was, k < 2);
        unlink(to);
    }
    free(data);
    unlink(apart);
    unlink(broken);
    // Sound that begins after the clip is over, and of which nothing is there.
    cut_apart(film, at(apart, "e2.mp4"), 0, 1, 1);
    data = slurp(apart, &len);
    cut_lies(apart, &l);
    first = n = INT64_MAX;
    for (int i = 0; i < l.n; i++) {
        if (l.p[i].stream == 1) {
            first = FFMIN(first, l.p[i].us);
            n = FFMIN(n, l.p[i].pos);
        }
    }
    CHECK(first > 800000 && first < 1100000);
    put_file(broken, data, n);
    for (int k = 0; k < 2; k++) {
        int32_t was = 0;
        EQ(cut_copy(broken, NULL, 0, to, k == 0 ? 600000 : 1600000, 0, &was), k == 0 ? 0 : PION_FFMPEG_E_INPUT_CUT);
        EQ(was, k);
        unlink(to);
    }
    free(data);
    unlink(film);
    unlink(apart);
    unlink(broken);
    // Within a packet it is known in these two as well, whatever packet it is.
    static const struct {
        const char *name, *names;
        int64_t len;
    } all[] = {{"e.avi", NAMES("avi\0\0mpeg4\0\0g=12\n\0pcm_s16le\0")}, {"e.flv", NAMES("flv\0\0flv\0\0g=12\n\0" AAC_FULL)}};
    for (int k = 0; k < 2; k++) {
        if (!cut_can_make(all[k].name)) {
            continue;
        }
        make_frames(at(film, all[k].name), all[k].names, all[k].len, 0, 24);
        data = slurp(film, &len);
        cut_lies(film, &l);
        int tried = 0;
        for (int i = l.n / 2; i < l.n; i++) {
            if (l.p[i].size < 100) {
                continue;
            }
            tried++;
            if (!takes(ASAN, i, 5)) {
                continue;
            }
            put_file(broken, data, l.p[i].pos + l.p[i].size / 2 + 8);
            int64_t r = reader(broken, 1, 1);
            EQ(cut_read(r, &some), PION_FFMPEG_E_INPUT_CUT);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        CHECK(tried > 10);
        free(data);
        unlink(film);
        unlink(broken);
    }
}

// Behind the place, or with nothing in front of it: a copy still says why there is nothing, and which clip it is.
static void test_broken_empty(void) {
    static const struct {
        const char *name, *names;
        int64_t len;
    } all[] = {{"be.mp4", NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0g=12\n\0" AAC_FULL)},
               {"be.mkv", NAMES("matroska\0\0mpeg4\0\0g=12\n\0" AAC_FULL)}};
    static const char *const outs[] = {"b-out.mp4", "b-out.mkv"};
    char film[512], broken[512], to[512], said[256];
    static lies_t l;
    at(broken, "b-cut.any");
    for (int k = 0; k < 2; k++) {
        int64_t len = 0, actual = 0;
        make(at(film, all[k].name), all[k].names, all[k].len, 0);
        uint8_t *data = slurp(film, &len);
        cut_lies(film, &l);
        int64_t first = l.p[0].pos, next = INT64_MAX;
        for (int i = 0; i < l.n; i++) {
            first = FFMIN(first, l.p[i].pos);
        }
        for (int i = 0; i < l.n; i++) {
            next = l.p[i].pos > first ? FFMIN(next, l.p[i].pos) : next;
        }
        // The sound from a time that is gone; and everything, of which nothing is whole.
        for (int n = 0; n < 8; n++) {
            if (!takes(ASAN, k * 8 + n, 5)) {
                continue;
            }
            int gone = n < 2, keep = n % 2;
            int64_t left = gone ? len * 55 / 100 : n < 4 ? first : n < 6 ? first + 1 : first + (next - first) / 2;
            put_file(broken, data, left);
            for (int o = 0; o < 2; o++) {
                int64_t h = remuxer(at(to, outs[o]), gone ? PION_FFMPEG_COPY_AUDIO : PION_FFMPEG_COPY_ALL);
                EQ(keep ? pion_ffmpeg_remux_keep_cut(h) : 0, 0);
                int32_t rc = add(h, broken, gone ? 1600000 : 0, PION_FFMPEG_UNKNOWN, &actual);
                rc = rc == 0 ? run(h) : rc;
                pion_ffmpeg_strerror(rc, said, sizeof(said));
                EQ(rc, keep ? PION_FFMPEG_E_EMPTY : PION_FFMPEG_E_INPUT_CUT);
                CHECK(keep || strstr(said, "clip 1 breaks off") != NULL);
                EQ(pion_ffmpeg_remux_was_cut(h), 1);
                EQ(pion_ffmpeg_remux_close(h), 0);
                no_trace(outs[o]);
                if (gone) {
                    continue;
                }
                // Behind another clip, which it cannot be compared with.
                h = remuxer(at(to, outs[o]), PION_FFMPEG_COPY_ALL);
                EQ(keep ? pion_ffmpeg_remux_keep_cut(h) : 0, 0);
                EQ(add(h, film, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                rc = add(h, broken, 0, PION_FFMPEG_UNKNOWN, &actual);
                pion_ffmpeg_strerror(rc, said, sizeof(said));
                EQ(rc, keep ? PION_FFMPEG_E_EMPTY : PION_FFMPEG_E_INPUT_CUT);
                CHECK(keep || strstr(said, "clip 2 breaks off") != NULL);
                EQ(pion_ffmpeg_remux_was_cut(h), 1);
                EQ(pion_ffmpeg_remux_close(h), 0);
                no_trace(outs[o]);
            }
        }
#if !defined(_WIN32) // whose C library may say once more that a file is at its end, without looking
        // It may be whole by the time that it is read again.
        put_file(broken, data, len * 6 / 10);
        static took_t some, whole;
        int64_t r = reader(broken, 1, 1);
        EQ(cut_read(r, &some), PION_FFMPEG_E_INPUT_CUT);
        FILE *f = fopen(broken, "ab");
        CHECK(f != NULL && fwrite(data + len * 6 / 10, 1, (size_t)(len - len * 6 / 10), f) == (size_t)(len - len * 6 / 10));
        CHECK(fclose(f) == 0);
        EQ(pion_ffmpeg_reader_seek(r, 0), 0);
        EQ(cut_read(r, &whole), 0);
        CHECK(whole.n > some.n);
        EQ(pion_ffmpeg_reader_close(r), 0);
#endif
        free(data);
        unlink(film);
        unlink(broken);
    }
}

// Only what is needed has to be there: of the streams, and of a track beside the clips.
static void test_broken_needed(void) {
    char film[512], broken[512], to[512];
    int64_t len = 0, actual = 0;
    make(at(film, "n.mp4"), NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0g=12\n\0" AAC_FULL), 0);
    uint8_t *data = slurp(film, &len);
    put_file(at(broken, "n-cut.mp4"), data, len * 6 / 10);
    at(to, "n-out.mkv");
    for (int whole = 0; whole < 2; whole++) {
        for (int keep = 0; keep < 2; keep++) {
            // The track breaks off: this matters where the clip goes on longer.
            int64_t h = remuxer(to, PION_FFMPEG_COPY_VIDEO);
            if (keep) {
                EQ(pion_ffmpeg_remux_keep_cut(h), 0);
            }
            EQ(add(h, film, 0, whole ? PION_FFMPEG_UNKNOWN : 400000, &actual), 0);
            EQ(beside(h, broken, -1, 0), 0);
            int32_t rc = run(h);
            EQ(rc, whole && !keep ? PION_FFMPEG_E_INPUT_CUT : 0);
            char said[256];
            pion_ffmpeg_strerror(PION_FFMPEG_E_INPUT_CUT, said, sizeof(said));
            CHECK(rc == 0 || strstr(said, "track 1 breaks off") != NULL);
            EQ(pion_ffmpeg_remux_was_cut(h), whole);
            EQ(pion_ffmpeg_remux_close(h), 0);
            if (rc != 0) {
                no_trace("n-out.mkv");
            } else {
                media_t *m = load(to);
                EQ(count(m, 0), whole ? FRAMES : count(m, 0));
                CHECK(count(m, 1) > 0);
                unload(m);
            }
            unlink(to);
        }
    }
    // The clip may go on as far as the track does, to the picture.
    static lies_t l;
    cut_lies(film, &l);
    for (int i = 0; i < 12; i++) {
        if (!takes(ASAN, i, 5)) {
            continue;
        }
        int64_t n = len * (50 + 3 * i) / 100, first = INT64_MAX;
        for (int j = 0; j < l.n; j++) {
            first = l.p[j].stream == 1 && l.p[j].pos + l.p[j].size > n ? FFMIN(first, l.p[j].us) : first;
        }
        put_file(broken, data, n);
        for (int more = 0; more < 2; more++) {
            int64_t h = remuxer(to, PION_FFMPEG_COPY_VIDEO), last = first / 40000 * 40000 + more * 40000;
            EQ(add(h, film, 0, last, &actual), 0);
            EQ(beside(h, broken, -1, 0), 0);
            EQ(run(h), more ? PION_FFMPEG_E_INPUT_CUT : 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            unlink(to);
        }
    }
    put_file(broken, data, len * 6 / 10);
    // Joined: each clip as far as it goes, and the next one behind it.
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_keep_cut(h), 0);
    EQ(add(h, broken, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(pion_ffmpeg_remux_keep_cut(h), PION_FFMPEG_E_STATE);
    EQ(add(h, film, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_was_cut(h), 1);
    EQ(pion_ffmpeg_remux_close(h), 0);
    EQ(pion_ffmpeg_remux_keep_cut(h), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_remux_was_cut(h), PION_FFMPEG_E_BAD_HANDLE);
    media_t *m = load(to);
    CHECK(count(m, 0) > FRAMES && count(m, 0) < 2 * FRAMES);
    unload(m);
    unlink(to);
    // The one place where nobody can tell.
    static const struct {
        const char *name, *names;
        int64_t len;
    } quiet[] = {{"q.ts", NAMES("mpegts\0\0mpeg2video\0\0\0mp2\0")}, {"q.mkv", NAMES("matroska\0live=1\n\0mpeg4\0\0\0" AAC_FULL)}};
    for (int i = 0; i < 2; i++) {
        char path[512];
        int32_t was = 0;
        make(at(path, quiet[i].name), quiet[i].names, quiet[i].len, 0);
        free(data);
        data = slurp(path, &len);
        put_file(path, data, len * 6 / 10 + 5);
        EQ(cut_copy(path, NULL, 0, to, PION_FFMPEG_UNKNOWN, 0, &was), 0);
        EQ(was, 0);
        unlink(path);
        unlink(to);
    }
    free(data);
    unlink(film);
    unlink(broken);
}

// Chapters behind the place where the film now ends go, and one that reaches over it ends there.
static void test_broken_chapters(void) {
    char film[512], broken[512], to[512];
    int64_t len = 0, actual = 0;
    make(at(film, "c.mp4"), NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0g=12\n\0" AAC_FULL), 0);
    AVFormatContext *in = NULL, *out = NULL;
    at(broken, "c2.mp4");
    EQ(avformat_open_input(&in, film, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0 && avformat_alloc_output_context2(&out, NULL, "mp4", broken) >= 0);
    for (unsigned i = 0; i < in->nb_streams; i++) {
        AVStream *s = avformat_new_stream(out, NULL);
        CHECK(s != NULL && avcodec_parameters_copy(s->codecpar, in->streams[i]->codecpar) >= 0);
        s->codecpar->codec_tag = 0;
        s->time_base = in->streams[i]->time_base;
    }
    out->chapters = av_calloc(3, sizeof(*out->chapters));
    CHECK(out->chapters != NULL);
    for (int i = 0; i < 3; i++) {
        AVChapter *c = av_mallocz(sizeof(*c));
        CHECK(c != NULL);
        *c = (AVChapter){.id = i, .time_base = {1, 1000}, .start = i * 700, .end = i == 2 ? 2000 : i * 700 + 700};
        av_dict_set(&c->metadata, "title", i == 0 ? "first" : i == 1 ? "second" : "third", 0);
        out->chapters[out->nb_chapters++] = c;
    }
    AVDictionary *how = NULL;
    av_dict_set(&how, "movflags", "+faststart", 0);
    CHECK(avio_open(&out->pb, broken, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &how) >= 0);
    av_dict_free(&how);
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    while (av_read_frame(in, pkt) >= 0) {
        av_packet_rescale_ts(pkt, in->streams[pkt->stream_index]->time_base, out->streams[pkt->stream_index]->time_base);
        pkt->pos = -1;
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    av_packet_free(&pkt);
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    uint8_t *data = slurp(broken, &len);
    put_file(broken, data, len * 6 / 10);
    int64_t h = remuxer(at(to, "c-out.mp4"), PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_keep_cut(h), 0);
    EQ(add(h, broken, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_was_cut(h), 1);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *m = load(to);
    EQ(m->f->nb_chapters, 2);
    const AVChapter *last = m->f->chapters[1];
    int64_t end = av_rescale_q(last->end, last->time_base, (AVRational){1, 1000000});
    CHECK(end > 700000 && end < 1390000 && end <= m->f->duration + 1000);
    unload(m);
    free(data);
    unlink(film);
    unlink(broken);
    unlink(to);
}
#endif // !WITH_TSAN
