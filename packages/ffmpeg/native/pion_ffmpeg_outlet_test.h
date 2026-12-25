// A part of pion_ffmpeg_test.c, included once: writers whose output the program takes while it is made
// (pion_ffmpeg_outlet.h).

enum { OUT_GOP = 10, OUT_PIECE = 2 * 188 * 192 }; // pictures from one keyframe to the next; the largest piece

#define OUT_TS "mpegts\0\0mpeg2video\0\0g=10\nsc_threshold=1000000000\0mp2\0"
#define OUT_FLV "flv\0\0flv\0\0g=10\nsc_threshold=1000000000\0aac\0"
#define OUT_MP4 "mp4\0\0mpeg4\0\0g=10\nsc_threshold=1000000000\0aac\0"

// `sound` alone, `pictures` alone or both; `names` as they fit.
static int64_t out_open(int64_t outlet, int pictures, int sound, const char *names, int64_t names_len) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {pictures, W, H, FPS, 1, 400000, 1, 0, 0, sound};
    cfg[PION_FFMPEG_WCFG_CELLS] = RATE;
    cfg[PION_FFMPEG_WCFG_CELLS + 1] = 2;
    return pion_ffmpeg_writer_open_outlet(outlet, names, names_len, cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
}

static int out_level(int i) { return 20 + i * 4; }

static int32_t out_picture(int64_t w, int i) {
    static _Thread_local uint8_t rgba[W * H * 4];
    for (int k = 0; k < W * H; k++) {
        rgba[4 * k] = rgba[4 * k + 1] = rgba[4 * k + 2] = (uint8_t)out_level(i);
        rgba[4 * k + 3] = 255;
    }
    return pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1);
}

static int32_t out_sound(int64_t w, int i) {
    static _Thread_local int16_t pcm[PER * 2];
    for (int k = 0; k < PER * 2; k++) {
        pcm[k] = (int16_t)((i * PER + k) * 91 % 20000 - 10000);
    }
    return pion_ffmpeg_writer_audio(w, 0, (const uint8_t *)pcm, sizeof(pcm));
}

typedef struct {
    uint8_t *data;
    int64_t len;
    int64_t starts[FRAMES + 8]; // where the pieces lie at which one can begin
    int n_starts;
    int64_t header; // how long it is
    int pieces;
    int packet; // the size of one, where all pieces are to consist of them
    int64_t end;
} taken_t;

static void out_keep(taken_t *t, uint8_t *piece, int64_t n, int32_t kind) {
    CHECK(n <= OUT_PIECE);
    CHECK(t->packet == 0 || (n % t->packet == 0 && piece[t->packet - 188] == 0x47)); // MPEG-TS in whole packets
    t->data = realloc(t->data, (size_t)(t->len + n));
    CHECK(t->data != NULL);
    memcpy(t->data + t->len, piece, (size_t)n);
    if (kind == PION_FFMPEG_PIECE_HEADER) {
        EQ(t->header, t->len); // the very first, all of it
        t->header += n;
    } else if (kind == PION_FFMPEG_PIECE_START) {
        CHECK(t->n_starts < FRAMES + 8);
        t->starts[t->n_starts++] = t->len;
    } else {
        EQ(kind, PION_FFMPEG_PIECE_MORE);
    }
    t->len += n;
    t->pieces++;
    pion_ffmpeg_free(piece);
}

// Takes what is there; with `timeout_ms` < 0 all there will ever be.
static void out_take(int64_t outlet, int64_t timeout_ms, taken_t *t) {
    for (;;) {
        uint8_t *piece = NULL;
        int32_t kind = -1;
        t->end = pion_ffmpeg_outlet_next(outlet, timeout_ms, &piece, &kind);
        if (t->end <= 0) {
            CHECK(piece == NULL);
            return;
        }
        out_keep(t, piece, t->end, kind);
    }
}

typedef struct {
    int64_t outlet, max;
    taken_t t;
} taker_t;

static void *out_taker(void *arg) {
    taker_t *k = arg;
    for (;;) {
        int64_t wait[2] = {0};
        EQ(pion_ffmpeg_outlet_waiting(k->outlet, wait), 0);
        CHECK(wait[1] < k->max + OUT_PIECE);
        CHECK((wait[0] == 0) == (wait[1] == 0));
        uint8_t *piece = NULL;
        int32_t kind = -1;
        k->t.end = pion_ffmpeg_outlet_next(k->outlet, -1, &piece, &kind);
        if (k->t.end <= 0) {
            return NULL;
        }
        out_keep(&k->t, piece, k->t.end, kind);
        if (k->t.pieces % 16 == 0) {
            sleep_us(500); // so that the writer has to wait
        }
    }
}

// All pictures from number `from` on, each in its place, and `sound` samples or up to two frames of the codec more.
static void out_whole(const uint8_t *data, int64_t len, int from, int has_video, int64_t sound, int64_t longer) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {has_video, sound > 0, 0, 0, 0, 0, 1};
    int64_t r = pion_ffmpeg_reader_open_bytes(data, len, cfg), n, info[9], heard = 0;
    if (r <= 0) {
        EQ(r, 1);
    }
    uint8_t *p = NULL;
    int i = from;
    int64_t last = -1;
    while ((n = pion_ffmpeg_reader_next(r, &p, info)) > 0) {
        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
            EQ(n, W * H * 4);
            int got = p[4 * (W * H / 2 + W / 2)];
            CHECK(got > out_level(i) - 3 && got < out_level(i) + 3);
            // `longer` is what FFmpeg may add to the very first one, see pion_ffmpeg_outlet.h.
            CHECK(last < 0 || (info[1] - last > 38000 && info[1] - last < 42000 + (i == 1 ? longer : 0)));
            last = info[1];
            i++;
        } else {
            heard += n / 4;
        }
        pion_ffmpeg_free(p);
    }
    EQ(n, 0);
    EQ(i, has_video ? FRAMES : from);
    CHECK(heard >= sound && heard <= sound + 3 * 1152);
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// Not every build has every encoder and every format that is asked for here.
static int out_lacks(int64_t w, int64_t outlet, const char *format) {
    int lacks = w == PION_FFMPEG_E_NO_CODEC || av_guess_format(format, NULL, NULL) == NULL;
    if (lacks) {
        printf("skipped: %s from an outlet, not in this build\n", format);
        EQ(pion_ffmpeg_outlet_close(outlet), 0);
    }
    return lacks;
}

// What is taken is a whole film, and whoever begins at a place that is marked so gets all from there on.
static void test_outlet_formats(void) {
    static const struct {
        const char *names;
        int64_t names_len;
        int pictures, sound, header, starts, longer;
    } made[] = {
        {NAMES(OUT_TS), 1, 1, 0, FRAMES / OUT_GOP, 0},
        {NAMES(OUT_FLV), 1, 1, 1, FRAMES / OUT_GOP, 0},
        {NAMES(OUT_MP4), 1, 1, 1, FRAMES / OUT_GOP, 24000},
        {NAMES("mp4\0movflags=+delay_moov\0mpeg4\0\0g=10\nsc_threshold=1000000000\0aac\0"), 1, 1, 1, FRAMES / OUT_GOP, 0},
        {NAMES("mov\0\0mpeg4\0\0g=10\nsc_threshold=1000000000\0aac\0"), 1, 1, 1, FRAMES / OUT_GOP, 24000},
        // The last cluster is written with the end of the file, and FFmpeg marks it as that.
        {NAMES("matroska\0\0mpeg4\0\0g=10\nsc_threshold=1000000000\0aac\0"), 1, 1, 1, FRAMES / OUT_GOP - 1, 0},
        {NAMES("mp4\0movflags=frag_every_frame\0mpeg4\0\0g=10\nsc_threshold=1000000000"), 1, 0, 1, FRAMES / OUT_GOP, 0},
        {NAMES("mp4\0frag_duration=200000\0mpeg4\0\0g=10\nsc_threshold=1000000000"), 1, 0, 1, 0, 0}, // where it falls
        {NAMES("mpegts\0mpegts_m2ts_mode=1\0mpeg2video\0\0g=10\nsc_threshold=1000000000"), 1, 0, 0, FRAMES / OUT_GOP, 0},
        // Sound alone: a new piece begins without a keyframe.
        {NAMES("mp4\0\0\0\0\0aac\0"), 0, 1, 1, 2, 0},
        {NAMES("webm\0\0libvpx\0\0g=10\nkeyint_min=10\0libopus\0"), 1, 1, 1, FRAMES / OUT_GOP - 1, 0}, // where the build has them
        {NAMES("webm\0\0\0\0\0vorbis\0strict=-2"), 0, 1, 1, 1, 0},
        {NAMES("mpegts\0\0\0\0\0mp2\0"), 0, 1, 0, 2, 0},
    };
    for (int k = 0; k < (int)(sizeof(made) / sizeof(made[0])); k++) {
        if (WITH_TSAN && k % 4 != 0) {
            continue; // the threads are the same for each: two of MPEG-TS, MOV and sound alone will do
        }
        taker_t taker = {.max = 3000};
        if (strncmp(made[k].names, "mpegts", 6) == 0) {
            taker.t.packet = strstr(made[k].names + 7, "m2ts") != NULL ? 192 : 188;
        }
        taker.outlet = pion_ffmpeg_outlet_new(taker.max, 20000);
        CHECK(taker.outlet > 0);
        int64_t w = out_open(taker.outlet, made[k].pictures, made[k].sound, made[k].names, made[k].names_len);
        if (out_lacks(w, taker.outlet, made[k].names)) {
            continue;
        }
        if (w <= 0) {
            fprintf(stderr, "%s\n", made[k].names);
            EQ(w, 1);
        }
        pthread_t t;
        CHECK(pthread_create(&t, NULL, out_taker, &taker) == 0);
        for (int i = 0; i < FRAMES; i++) {
            CHECK(!made[k].pictures || out_picture(w, i) == 1);
            CHECK(!made[k].sound || out_sound(w, i) == 0);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        uint8_t *none = NULL;
        EQ(pion_ffmpeg_writer_take(w, &none), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_writer_close(w), 0);
        pthread_join(t, NULL);
        taken_t *o = &taker.t;
        EQ(o->end, 0);
        EQ(pion_ffmpeg_outlet_next(taker.outlet, -1, &none, &(int32_t){0}), 0); // and again
        EQ(pion_ffmpeg_outlet_close(taker.outlet), 0);
        CHECK((o->header > 0) == made[k].header);
        int64_t sound = made[k].sound ? FRAMES * PER : 0;
        out_whole(o->data, o->len, 0, made[k].pictures, sound, made[k].longer);
        int starts = made[k].starts;
#if LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(60, 16, 100) // it forgets to mark them
        starts = strstr(made[k].names, "webm") != NULL || strstr(made[k].names, "matroska") != NULL ? 0 : starts;
#endif
        if (made[k].pictures && starts > 0) {
            EQ(o->n_starts, starts);
        }
        CHECK(o->n_starts >= starts);
        for (int i = 0; i < o->n_starts && made[k].starts > 1 && made[k].pictures; i++) {
            int from = i * OUT_GOP;
            int64_t rest = o->len - o->starts[i];
            uint8_t *late = malloc((size_t)(o->header + rest));
            CHECK(late != NULL);
            memcpy(late, o->data, (size_t)o->header);
            memcpy(late + o->header, o->data + o->starts[i], (size_t)rest);
            out_whole(late, o->header + rest, from, 1, 0, from == 0 ? made[k].longer : 0);
            free(late);
        }
        free(o->data);
    }
}

// Sound that an MP4 can only describe once it has seen a packet of it, a cover, and cues: nothing is lost, and nothing
// waits for more of it.
static void test_outlet_header(void) {
    static const struct {
        const char *names;
        int64_t names_len;
        int cover, starts;
    } made[] = {
        {NAMES(OUT_MP4 "\0mov_text\0A cue\0"), 0, FRAMES / OUT_GOP},
        {NAMES("mp4\0\0mpeg4\0\0g=10\nsc_threshold=1000000000\0ac3\0"), 0, FRAMES / OUT_GOP},
        {NAMES("mov\0\0mpeg4\0\0g=10\nsc_threshold=1000000000\0eac3\0"), 0, FRAMES / OUT_GOP},
        {NAMES("matroska\0\0mpeg4\0\0g=10\nsc_threshold=1000000000\0ac3\0"), 1, FRAMES / OUT_GOP - 1},
    };
    for (int k = 0; k < (int)(sizeof(made) / sizeof(made[0])); k++) {
        int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS + PION_FFMPEG_SCFG_CELLS + 2] = {1, W, H, FPS, 1, 400000, 1, 0, 0, 1};
        cfg[PION_FFMPEG_WCFG_CELLS] = RATE;
        cfg[PION_FFMPEG_WCFG_CELLS + 1] = 2;
        if (k == 0) {
            if (no_cues()) {
                continue;
            }
            int64_t *cues = cfg + PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS;
            cfg[PION_FFMPEG_WCFG_SUBTITLES] = 1;
            cues[PION_FFMPEG_SCFG_CUES] = 1;
            cues[PION_FFMPEG_SCFG_CELLS] = 100000;
            cues[PION_FFMPEG_SCFG_CELLS + 1] = 300000;
        }
        int64_t outlet = pion_ffmpeg_outlet_new(1, 20000);
        int64_t w = pion_ffmpeg_writer_open_outlet(outlet, made[k].names, made[k].names_len, cfg, NULL, 0, (int64_t[2]){0},
                                                   made[k].cover ? RED : NULL, made[k].cover ? sizeof(RED) : 0);
        if (out_lacks(w, outlet, made[k].names)) {
            continue;
        }
        CHECK(w > 0);
        taken_t t = {0};
        for (int i = 0; i < FRAMES; i++) {
            EQ(out_picture(w, i), 1);
            out_take(outlet, 0, &t);
            EQ(out_sound(w, i), 0);
            out_take(outlet, 0, &t);
            CHECK(i < 4 * OUT_GOP || t.len > t.header); // it goes out while it is made
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        out_take(outlet, 0, &t);
        EQ(t.end, 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        EQ(pion_ffmpeg_outlet_close(outlet), 0);
        CHECK(t.header > 0);
        out_whole(t.data, t.len, 0, 1, FRAMES * PER, 24000);
#if LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(60, 16, 100)
        EQ(t.n_starts, made[k].starts);
#endif
        if (t.n_starts > 1) { // from a later place on, too
            memmove(t.data + t.header, t.data + t.starts[1], (size_t)(t.len - t.starts[1]));
            t.len -= t.starts[1] - t.header;
            out_whole(t.data, t.len, OUT_GOP, 1, 0, 0);
        }
        int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
        int64_t r = pion_ffmpeg_reader_open_bytes(t.data, t.len, rcfg);
        CHECK(r > 0);
        uint8_t *got = NULL;
        EQ(pion_ffmpeg_reader_cover(r, &got), made[k].cover ? (int64_t)sizeof(RED) : 0);
        CHECK(!made[k].cover || memcmp(got, RED, sizeof(RED)) == 0);
        pion_ffmpeg_free(got);
        EQ(pion_ffmpeg_reader_close(r), 0);
        free(t.data);
    }
}

// One thread alone writes and takes in turn, and never waits for itself, though each call makes more than may wait.
// Pieces come while the film is made, not at the end.
static void test_outlet_alone(void) {
    int64_t outlet = pion_ffmpeg_outlet_new(1, 60000);
    uint8_t *piece = NULL;
    int32_t kind = 0;
    EQ(pion_ffmpeg_outlet_next(outlet, 0, &piece, &kind), PION_FFMPEG_E_OUTLET_EMPTY);
    int64_t since = now_ms();
    EQ(pion_ffmpeg_outlet_next(outlet, 100, &piece, &kind), PION_FFMPEG_E_OUTLET_EMPTY);
    CHECK(now_ms() - since >= 80);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
    EQ(pion_ffmpeg_outlet_close(outlet), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_outlet_next(outlet, -1, &piece, &kind), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_outlet_waiting(outlet, (int64_t[2]){0}), PION_FFMPEG_E_BAD_HANDLE);

    static const struct {
        const char *names;
        int64_t names_len;
        int gap; // pictures that may go by without a piece
    } made[] = {
        {NAMES(OUT_TS), 3}, // the encoder and the interleaver hold a few
        {NAMES(OUT_FLV), 3},
        {NAMES(OUT_MP4), OUT_GOP + 3},
        {NAMES("matroska\0\0mpeg4\0\0g=10\nsc_threshold=1000000000\0aac\0"), OUT_GOP + 3},
    };
    for (int k = 0; k < (int)(sizeof(made) / sizeof(made[0])); k++) {
        outlet = pion_ffmpeg_outlet_new(1, 60000);
        since = now_ms();
        int64_t w = out_open(outlet, 1, 1, made[k].names, made[k].names_len);
        if (out_lacks(w, outlet, made[k].names)) {
            continue;
        }
        CHECK(w > 0);
        taken_t t = {0};
        int before = 0, last = 0;
        for (int i = 0; i < FRAMES; i++) {
            EQ(out_picture(w, i), 1);
            out_take(outlet, 0, &t);
            EQ(t.end, PION_FFMPEG_E_OUTLET_EMPTY);
            EQ(out_sound(w, i), 0);
            out_take(outlet, 0, &t);
            last = t.pieces > before ? i : last;
            before = t.pieces;
            CHECK(i - last <= made[k].gap);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        out_take(outlet, 0, &t);
        EQ(t.end, 0);
        CHECK(now_ms() - since < 50000); // it never waited
        EQ(pion_ffmpeg_writer_close(w), 0);
        EQ(pion_ffmpeg_outlet_close(outlet), 0);
        out_whole(t.data, t.len, 0, 1, FRAMES * PER, 24000);
        free(t.data);
    }

    // MP4 of sound alone has no keyframes to cut at, and would keep all of it in memory.
    outlet = pion_ffmpeg_outlet_new(INT64_C(16) << 20, 200);
    int64_t w = out_open(outlet, 0, 1, NAMES("mp4\0\0\0\0\0aac\0"));
    CHECK(w > 0);
    for (int i = 0; i < 4 * FPS; i++) {
        EQ(out_sound(w, i), 0);
    }
    taken_t t = {0};
    out_take(outlet, 0, &t);
    CHECK(t.n_starts >= 2 && t.header > 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
    free(t.data);
}

// Nobody takes: the writer fails in time, says why, and what was made is still there. Then nothing more is.
static void test_outlet_full(void) {
    int64_t outlet = pion_ffmpeg_outlet_new(1, 150);
    int64_t w = out_open(outlet, 1, 1, NAMES(OUT_TS));
    CHECK(w > 0);
    int64_t since = now_ms();
    int32_t rc = 0;
    for (int i = 0; i < FRAMES && rc >= 0; i++) {
        rc = out_picture(w, i);
        rc = rc < 0 ? rc : out_sound(w, i);
    }
    EQ(rc, PION_FFMPEG_E_OUTLET_FULL);
    CHECK(now_ms() - since >= 150 && now_ms() - since < 20000);
    int64_t wait[2] = {0};
    EQ(pion_ffmpeg_outlet_waiting(outlet, wait), 0);
    CHECK(wait[0] >= 1); // what one call makes is let in, however large
    EQ(out_picture(w, 0), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_writer_finish(w), PION_FFMPEG_E_STATE);
    since = now_ms();
    EQ(pion_ffmpeg_writer_close(w), 0);
    CHECK(now_ms() - since < 100); // no more waiting
    taken_t t = {0};
    out_take(outlet, -1, &t);
    CHECK(t.pieces == wait[0] && t.len == wait[1]);
    EQ(t.end, PION_FFMPEG_E_OUTLET_FULL);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
    free(t.data);

    // Sound waits for room by itself, not only behind pictures.
    outlet = pion_ffmpeg_outlet_new(1, 150);
    w = out_open(outlet, 0, 1, NAMES(OUT_TS));
    CHECK(w > 0);
    rc = 0;
    for (int i = 0; i < FRAMES && rc >= 0; i++) {
        rc = out_sound(w, i);
    }
    EQ(rc, PION_FFMPEG_E_OUTLET_FULL);
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);

    // At the very end too: `finish` is no success when there is no room for the last of it.
    outlet = pion_ffmpeg_outlet_new(1, 150);
    w = out_open(outlet, 1, 0, NAMES("mp4\0\0mpeg4\0\0g=250"));
    CHECK(w > 0);
    EQ(out_picture(w, 0), 1); // the first is not held up by the header
    EQ(pion_ffmpeg_writer_finish(w), PION_FFMPEG_E_OUTLET_FULL);
    EQ(pion_ffmpeg_writer_close(w), 0);
    t = (taken_t){0};
    out_take(outlet, -1, &t);
    CHECK(t.pieces > 0 && t.header == t.len);
    EQ(t.end, PION_FFMPEG_E_OUTLET_FULL);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
    free(t.data);
}

// What a full outlet makes no difference to: a call that is refused, or has nothing to write, neither waits for room nor
// ends anything.
static void test_outlet_refuses_at_once(void) {
    static const uint8_t some[6] = {0};
    int64_t outlet = pion_ffmpeg_outlet_new(1, 5000), wait[2] = {0};
    int64_t w = out_open(outlet, 0, 1, NAMES(OUT_TS));
    CHECK(w > 0);
    int i = 0;
    for (; i < FRAMES && wait[1] == 0; i++) {
        EQ(out_sound(w, i), 0);
        EQ(pion_ffmpeg_outlet_waiting(outlet, wait), 0);
    }
    CHECK(wait[1] > 0);
    int64_t since = now_ms();
    EQ(out_picture(w, 0), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_writer_audio(w, 1, some, 4), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_writer_audio(w, 0, some, 6), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_writer_audio(w, 0, NULL, 4), PION_FFMPEG_E_BAD_ARG);
    CHECK(now_ms() - since < 2500);
    taken_t t = {.packet = 188};
    out_take(outlet, 0, &t);
    EQ(t.end, PION_FFMPEG_E_OUTLET_EMPTY);
    EQ(out_sound(w, i), 0);
    out_take(outlet, 0, &t);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    out_take(outlet, -1, &t);
    EQ(t.end, 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
    free(t.data);

    // Nor does a refusal count as the first call, which is not held up by the header.
    outlet = pion_ffmpeg_outlet_new(1, 5000);
    w = out_open(outlet, 1, 0, NAMES("mp4\0\0mpeg4\0\0g=250"));
    CHECK(w > 0);
    EQ(pion_ffmpeg_outlet_waiting(outlet, wait), 0);
    CHECK(wait[1] > 0);
    static uint8_t rgba[W * H * 4];
    since = now_ms();
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba) - 1, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_writer_video(w, NULL, sizeof(rgba), 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), INT64_MAX), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), 0), 1);
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), 0), 0); // at the same time: left out
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba) - 1, 0), PION_FFMPEG_E_BAD_ARG);
    CHECK(now_ms() - since < 2500);
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
}

// Sound of `FRAMES` pictures in one call: many pieces at once.
static int32_t out_long_sound(int64_t w) {
    static int16_t pcm[FRAMES * PER * 2];
    for (int k = 0; k < FRAMES * PER * 2; k++) {
        pcm[k] = (int16_t)(k * 91 % 20000 - 10000);
    }
    return pion_ffmpeg_writer_audio(w, 0, (const uint8_t *)pcm, sizeof(pcm));
}

static void *out_slowly(void *arg) {
    taker_t *k = arg;
    do {
        sleep_ms(40);
        uint8_t *piece = NULL;
        int32_t kind = -1;
        k->t.end = pion_ffmpeg_outlet_next(k->outlet, -1, &piece, &kind);
        if (k->t.end > 0) {
            out_keep(&k->t, piece, k->t.end, kind);
        }
    } while (k->t.end > 0);
    return NULL;
}

// Who takes slowly is still somebody who takes: the time begins anew with each piece.
static void test_outlet_slow(void) {
    taker_t k = {.outlet = pion_ffmpeg_outlet_new(1, 700), .t.packet = 188};
    int64_t w = out_open(k.outlet, 0, 1, NAMES("mpegts\0\0\0\0\0mp2\0"));
    CHECK(w > 0);
    EQ(out_long_sound(w), 0);
    int64_t wait[2];
    EQ(pion_ffmpeg_outlet_waiting(k.outlet, wait), 0);
    CHECK(wait[0] * 40 > 2 * 700);
    pthread_t t;
    CHECK(pthread_create(&t, NULL, out_slowly, &k) == 0);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    pthread_join(t, NULL);
    EQ(k.t.end, 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(pion_ffmpeg_outlet_close(k.outlet), 0);
    free(k.t.data);
}

// A frame larger than a piece goes on in the next one, which begins with a packet of MPEG-TS too.
static void test_outlet_large(void) {
    enum { LW = 640, LH = 480 };
    static const char *const OPTIONS[] = {"mpegts\0\0mpeg2video\0\0g=10\nqmax=2", "mpegts\0mpegts_m2ts_mode=1\0mpeg2video\0\0g=10\nqmax=2"};
    static uint8_t rgba[LW * LH * 4];
    uint32_t noise = 1;
    for (int k = 0; k < LW * LH * 4; k++) {
        noise = noise * 1103515245 + 12345;
        rgba[k] = (uint8_t)(noise >> 16);
    }
    for (int k = 0; k < 2; k++) {
        static const int64_t LENGTHS[] = {sizeof("mpegts\0\0mpeg2video\0\0g=10\nqmax=2"),
                                          sizeof("mpegts\0mpegts_m2ts_mode=1\0mpeg2video\0\0g=10\nqmax=2")};
        const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, LW, LH, FPS, 1, 40000000, 1};
        int64_t outlet = pion_ffmpeg_outlet_new(INT64_C(16) << 20, 1000);
        int64_t w = pion_ffmpeg_writer_open_outlet(outlet, OPTIONS[k], LENGTHS[k], cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
        CHECK(w > 0);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        EQ(pion_ffmpeg_writer_finish(w), 0);
        taken_t t = {.packet = k == 0 ? 188 : 192};
        out_take(outlet, 0, &t);
        EQ(t.end, 0);
        CHECK(t.pieces >= 2 && t.len > OUT_PIECE);
        EQ(t.n_starts, 1);
        EQ(pion_ffmpeg_writer_close(w), 0);
        EQ(pion_ffmpeg_outlet_close(outlet), 0);
        free(t.data);
    }
}

typedef struct {
    int64_t handle;
    int is_writer, after_ms;
} closer_t;

static void *out_closer(void *arg) {
    closer_t *c = arg;
    sleep_ms(c->after_ms);
    EQ(c->is_writer ? pion_ffmpeg_writer_close(c->handle) : pion_ffmpeg_outlet_close(c->handle), 0);
    return NULL;
}

// Who writes, who takes: either may leave at any time, and the other one is told, at once.
static void test_outlet_leaves(void) {
    pthread_t t;
    for (int is_writer = 0; is_writer < 2; is_writer++) { // while the writer waits for room
        int64_t outlet = pion_ffmpeg_outlet_new(1, 60000);
        int64_t w = out_open(outlet, 1, 1, NAMES(OUT_TS));
        CHECK(w > 0);
        closer_t c = {is_writer ? w : outlet, is_writer, 50};
        int64_t since = now_ms();
        CHECK(pthread_create(&t, NULL, out_closer, &c) == 0);
        int32_t rc = 0;
        for (int i = 0; i < FRAMES && rc >= 0; i++) {
            rc = out_picture(w, i);
            rc = rc < 0 ? rc : out_sound(w, i);
        }
        EQ(rc, is_writer ? PION_FFMPEG_E_BAD_HANDLE : PION_FFMPEG_E_OUTLET_CLOSED);
        pthread_join(t, NULL);
        CHECK(now_ms() - since < 20000);
        if (is_writer) {
            taken_t got = {0};
            out_take(outlet, -1, &got);
            CHECK(got.pieces > 0); // what was made is given, then that it is not whole
            EQ(got.end, PION_FFMPEG_E_OUTLET_BROKEN);
            free(got.data);
            EQ(pion_ffmpeg_outlet_close(outlet), 0);
        } else {
            EQ(pion_ffmpeg_writer_finish(w), PION_FFMPEG_E_STATE);
            EQ(pion_ffmpeg_writer_close(w), 0);
        }
    }
    for (int is_writer = 0; is_writer < 2; is_writer++) { // while the other one waits for a piece
        int64_t outlet = pion_ffmpeg_outlet_new(INT64_C(16) << 20, 60000);
        int64_t w = out_open(outlet, 1, 0, NAMES("mpegts\0\0mpeg2video\0\0g=10\nsc_threshold=1000000000"));
        CHECK(w > 0);
        closer_t c = {is_writer ? w : outlet, is_writer, 50};
        CHECK(pthread_create(&t, NULL, out_closer, &c) == 0);
        taken_t got = {0};
        out_take(outlet, -1, &got);
        CHECK(got.end == (is_writer ? PION_FFMPEG_E_OUTLET_BROKEN : PION_FFMPEG_E_OUTLET_CLOSED));
        pthread_join(t, NULL);
        free(got.data);
        EQ(is_writer ? pion_ffmpeg_outlet_close(outlet) : pion_ffmpeg_writer_close(w), 0);
    }
    // A closed outlet at the end: the file is whole for nobody.
    int64_t outlet = pion_ffmpeg_outlet_new(INT64_C(16) << 20, 60000);
    int64_t w = out_open(outlet, 1, 0, NAMES("mp4\0\0mpeg4\0\0g=250"));
    EQ(out_picture(w, 0), 1);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
    EQ(pion_ffmpeg_writer_finish(w), PION_FFMPEG_E_OUTLET_CLOSED);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

// A writer that fails tells whoever takes at once, not only when it is closed, and never that the film is whole. Here
// the second pass goes on longer than the first did, by many pictures or by so few that the encoder notices in `finish`.
static void test_outlet_fails(void) {
    enum { MEASURED = 5 };
    static uint8_t rgba[W * H * 4];
    char stats[512], names[700];
    at(stats, "outlet.log");
    int64_t len = snprintf(names, sizeof(names), "mpegts%c%cmpeg4%c%cbf=2%c%s", 0, 0, 0, 0, 0, stats) + 1;
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 100000, 1, [PION_FFMPEG_WCFG_PASS] = 1};
    int64_t w = writer(NULL, names, len, cfg);
    CHECK(w > 0);
    for (int i = 0; i < MEASURED; i++) {
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    cfg[PION_FFMPEG_WCFG_PASS] = 2;
    for (int at_end = 0; at_end < 2; at_end++) {
        int64_t outlet = pion_ffmpeg_outlet_new(INT64_C(16) << 20, 1000);
        w = pion_ffmpeg_writer_open_outlet(outlet, names, len, cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
        CHECK(w > 0);
        int32_t rc = 1;
        for (int i = 0; i < (at_end ? MEASURED + 4 : 3 * MEASURED) && rc >= 0; i++) {
            rc = pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1);
        }
        CHECK((rc > 0) == at_end);
        CHECK(!at_end || pion_ffmpeg_writer_finish(w) < 0);
        taken_t t = {.packet = 188};
        out_take(outlet, 0, &t);
        CHECK(t.pieces > 0); // what was made before is there
        EQ(t.end, PION_FFMPEG_E_OUTLET_BROKEN);
        free(t.data);
        EQ(pion_ffmpeg_writer_close(w), 0);
        EQ(pion_ffmpeg_outlet_close(outlet), 0);
    }
    EQ(unlink(stats), 0);
}

static void test_outlet_refused(void) {
    // The first of two passes has no output.
    const int64_t first[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 400000, 1, [PION_FFMPEG_WCFG_PASS] = 1};
    char names[700];
    int64_t len = snprintf(names, sizeof(names), "mpegts%c%cmpeg2video%c%c%c%s/outlet.log", 0, 0, 0, 0, 0, g_dir) + 1;
    int64_t unused = pion_ffmpeg_outlet_new(100, 100);
    EQ(pion_ffmpeg_writer_open_outlet(unused, names, len, first, NULL, 0, (int64_t[2]){0}, NULL, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_outlet_next(unused, 0, &(uint8_t *){NULL}, &(int32_t){0}), PION_FFMPEG_E_OUTLET_BROKEN);
    EQ(pion_ffmpeg_outlet_close(unused), 0);
    EQ(pion_ffmpeg_outlet_new(0, 100), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_outlet_new(-1, 100), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_outlet_new(100, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_outlet_new(100, -1), PION_FFMPEG_E_BAD_ARG);
    const int64_t plain[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 400000, 1};
    unused = pion_ffmpeg_outlet_new(100, 100);
    EQ(pion_ffmpeg_writer_open_outlet(unused, NAMES("mp4\0\0mpeg4\0\0"), plain, NULL, 0, (int64_t[2]){0}, RED, sizeof(RED)),
       PION_FFMPEG_E_CONTAINER); // FFmpeg takes the cover and leaves it out
    EQ(pion_ffmpeg_outlet_close(unused), 0);
    // What cannot be written without going back in the file, and what would only come at the end.
    static const struct {
        const char *names;
        int64_t names_len;
        int32_t why;
    } bad[] = {
        {NAMES("\0\0mpeg4\0\0\0aac\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("avi\0\0mpeg4\0\0\0mp2\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("ipod\0\0mpeg4\0\0\0aac\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("tee\0\0mpeg4\0\0\0aac\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("hls\0\0mpeg2video\0\0\0mp2\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("mp4\0movflags=+faststart\0mpeg4\0\0\0aac\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("mp4\0movflags=+frag_custom\0mpeg4\0\0\0aac\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("mov\0movflags=+frag_keyframe+global_sidx\0mpeg4\0\0\0aac\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("flv\0flvflags=add_keyframe_index\0flv\0\0\0aac\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("matroska\0cues_to_front=1\0mpeg4\0\0\0mp2\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("matroska\0reserve_index_space=4096\0mpeg4\0\0\0mp2\0"), PION_FFMPEG_E_BAD_ARG},
        {NAMES("mpegts\0\0no_such_encoder\0\0\0mp2\0"), PION_FFMPEG_E_NO_CODEC},
        {NAMES("mpegts\0nonsense=1\0mpeg2video\0\0\0mp2\0"), PION_FFMPEG_E_BAD_OPTION},
    };
    for (int i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); i++) {
        int64_t outlet = pion_ffmpeg_outlet_new(1000, 60000);
        int64_t w = out_open(outlet, 1, 1, bad[i].names, bad[i].names_len);
        if (bad[i].names[0] != 0 && bad[i].why != PION_FFMPEG_E_NO_CODEC && out_lacks(w, outlet, bad[i].names)) {
            continue;
        }
        EQ(w, bad[i].why);
        // Whoever waits for its pieces hears of it, and it takes no other writer.
        EQ(pion_ffmpeg_outlet_next(outlet, 5000, &(uint8_t *){NULL}, &(int32_t){0}), PION_FFMPEG_E_OUTLET_BROKEN);
        EQ(out_open(outlet, 1, 1, NAMES(OUT_TS)), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_outlet_close(outlet), 0);
        EQ(out_open(outlet, 1, 1, NAMES(OUT_TS)), PION_FFMPEG_E_BAD_HANDLE);
    }
}

static void *out_drain(void *arg) {
    for (;;) {
        uint8_t *piece = NULL;
        int32_t kind;
        if (pion_ffmpeg_outlet_next(*(int64_t *)arg, -1, &piece, &kind) <= 0) {
            return NULL;
        }
        pion_ffmpeg_free(piece);
    }
}

// A writer, two that take, and one that closes either of them at any moment, over and over in the same few slots.
static void test_outlet_race(void) {
    for (int round = 0; round < 60; round++) {
        int64_t outlet = pion_ffmpeg_outlet_new(500, 60000);
        int64_t w = out_open(outlet, 1, 1, NAMES(OUT_TS));
        CHECK(w > 0);
        pthread_t t[3];
        closer_t c = {round % 2 ? w : outlet, round % 2, round / 2 % 6};
        CHECK(pthread_create(&t[0], NULL, out_drain, &outlet) == 0 && pthread_create(&t[1], NULL, out_drain, &outlet) == 0);
        CHECK(pthread_create(&t[2], NULL, out_closer, &c) == 0);
        int32_t rc = 0;
        for (int i = 0; i < FRAMES && rc >= 0; i++) {
            rc = out_picture(w, i);
            rc = rc < 0 ? rc : out_sound(w, i);
        }
        CHECK(rc >= 0 || rc == PION_FFMPEG_E_BAD_HANDLE || (!c.is_writer && rc == PION_FFMPEG_E_OUTLET_CLOSED));
        rc = pion_ffmpeg_writer_finish(w);
        CHECK(rc <= 0);
        pthread_join(t[2], NULL);
        EQ(c.is_writer ? pion_ffmpeg_outlet_close(outlet) : pion_ffmpeg_writer_close(w), 0);
        pthread_join(t[0], NULL);
        pthread_join(t[1], NULL);
    }
}

static void test_outlet(void) {
    test_outlet_formats();
    test_outlet_header();
    test_outlet_alone();
    test_outlet_full();
    test_outlet_refuses_at_once();
    test_outlet_slow();
    test_outlet_large();
    test_outlet_leaves();
    test_outlet_fails();
    test_outlet_refused();
    test_outlet_race();
}
