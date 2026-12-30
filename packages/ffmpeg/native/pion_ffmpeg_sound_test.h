// Tests of `pion_ffmpeg_sound.h`, a part of `pion_ffmpeg_test.c`: who asks for the sound alone hears all of it, and finds every
// picture behind that.

#if defined(PION_FFMPEG_TESTING)

enum { LATER = 2, HUSHED = 3, PLENTY = 1 << 30 };

// Who listens to a film and looks at it.
typedef struct {
    walk_t x;
    int64_t end;                      // of what it heard last
    int64_t hushed, longest, hush_at; // how much silence it was given, how much of that at once, and where it began
    int64_t hush_end;                 // sound that ends by then comes too late
    int missed;                       // of that so many, ...
    int64_t lapped;                   // ... and of what came so much lies under silence
    int set;                          // how often silence went on by another clock, from `hush_at` on
} listener_t;

static listener_t listener(int64_t h, const given_t *film) {
    if (h <= 0) {
        EQ(h, 1);
    }
    return (listener_t){.x = {h, film, {0, 0}}, .hush_end = INT64_MIN};
}

// A block of sound, which is what comes next in the film (1), or of silence, right behind all that came before (HUSHED).
TEST_FAST static int64_t heard(listener_t *l, uint8_t *out, int64_t n, const int64_t *info) {
    EQ(info[0], PION_FFMPEG_KIND_AUDIO);
    EQ(n, info[7] * info[6] * 2);
    CHECK(info[7] > 0 && llabs(info[2] - av_rescale(info[7], 1000000, info[5])) <= 1);
    const given_t *film = l->x.film;
    if (info[3] == 0) {
        for (int *i = &l->x.at[1]; *i < film->n[1] && film->is[1][*i].at != info[1]; ++*i) {
            CHECK(film->is[1][*i].at + film->is[1][*i].lasts <= l->hush_end);
            l->missed++;
        }
        is_in_film(film, l->x.at[1]++, info, sum_up(l->x.h, out, n, 0));
        l->lapped += l->hush_end != INT64_MIN && l->hush_end > info[1] ? l->hush_end - info[1] : 0;
        l->hush_end = INT64_MIN;
        l->end = info[1] + info[2];
        return 1;
    }
    EQ(info[3], 1);
    for (int64_t i = 0; i < n; i++) {
        EQ(out[i], 0);
    }
    pion_ffmpeg_free(out);
    int set = l->hush_end != INT64_MIN && llabs(info[1] - l->end) > 1;
    l->set += set;
    l->hush_at = l->hushed == 0 || set ? info[1] : l->hush_at;
    l->hushed += info[2];
    l->longest = FFMAX(l->longest, info[2]);
    l->hush_end = l->end = info[1] + info[2];
    return HUSHED;
}

// The next sound alone: as `heard`, 0 = there is no more, LATER, or the error.
static int64_t hear(listener_t *l, int64_t most, int wait) {
    int64_t info[9];
    uint8_t *out = &(uint8_t){0};
    int64_t n = pion_ffmpeg_reader_next_sound(l->x.h, most, wait, &out, info);
    if (n <= 0) {
        CHECK(out == NULL && (info[0] == 0 || ((info[0] == -1 || info[0] == -2) && n == 0)));
        return n == 0 && info[0] != 0 ? LATER : n;
    }
    return heard(l, out, n, info);
}

// Goes on to the next picture, and hears what comes before it.
static void see(listener_t *l) {
    int64_t info[9], n;
    uint8_t *out = NULL;
    while ((n = pion_ffmpeg_reader_next(l->x.h, &out, info)) > 0 && info[0] == PION_FFMPEG_KIND_AUDIO) {
        heard(l, out, n, info);
    }
    CHECK(n > 0);
    is_in_film(l->x.film, l->x.at[0]++, info, sum_up(l->x.h, out, n, 0));
}

// All of the film came, and this is its end.
static void is_all(listener_t *l) {
    EQ(l->x.at[0], l->x.film->n[0]);
    EQ(l->x.at[1], l->x.film->n[1]);
    for (int i = 0; i < 2; i++) {
        EQ(hear(l, PLENTY, i), 0);
        EQ(next_picture(&l->x, i), 0);
    }
}

// Hears some sound and looks at some pictures by turns, up to the end or `turns` times, as `seed` has it.
static void by_turns(listener_t *l, uint32_t seed, int turns) {
    for (int64_t seen = 1; seen > 0 && turns != 0; turns--) {
        seed = seed * 1103515245u + 12345u;
        int wait = seed >> 28 & 1;
        int64_t most = wait ? PLENTY : INT64_C(1) << (seed >> 16) % 22, heard = 1;
        for (uint32_t i = (seed >> 8) % 40; i > 0 && heard == 1; i--) {
            heard = hear(l, most, wait);
        }
        CHECK(heard >= 0 && heard <= LATER);
        for (uint32_t i = 1 + (seed >> 22) % 16; i > 0 && seen > 0; i--) {
            seen = next_picture(&l->x, seed >> 29 & 1);
            if (seen > 1) {
                close_surface(l->x.h, seen, 0);
            }
        }
        CHECK(seen >= 0);
    }
}

#if !WITH_TSAN
static int64_t open_for(const char *path, int several, int sounds) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS + TRACKS] = {
        1, 1, [PION_FFMPEG_RCFG_THREADS] = several ? THREADS : 1, [PION_FFMPEG_RCFG_TRACKS] = sounds, [PION_FFMPEG_RCFG_CELLS] = 1, 2, 3};
    return pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
}

// Whatever is asked for first, both are the film's own, as `reader_next` gives them.
static void test_sound_alone(void) {
    static given_t film;
    char path[512], more[512];
    make_tracks(at(more, "sounds.mkv"), NAMES("matroska\0\0mpeg4\0\0g=12\nbf=2\0" VIDEO_TAG TRACK_TAGS("pcm_s16le\0", AAC, "mp2\0")), 0);
    static const char *const FILMS[] = {"a.mkv", "b.mp4", "c.ts", "v.mp4", "m.mkv", "m.mp4", "sounds.mkv"};
    for (int i = 0; i < 7; i++) {
        int sounds = i == 6 ? TRACKS : 0;
        at(path, FILMS[i]);
        learn_film(open_for(path, 0, sounds), &film);
        CHECK(film.n[0] >= FRAMES - 1 && film.n[1] >= FRAMES * (sounds > 0 ? 2 : 1) / 2);
        for (int k = 0; k < 16; k++) {
            int several = k % 2;
            if (!(several ? takes_threads(k / 2, 4) : has_threads(0) && takes(PLAIN, i * 8 + k / 2, 7))) {
                continue;
            }
            listener_t l = listener(open_for(path, several, sounds), &film);
            if (k < 4) { // all sound, then all pictures
                while (hear(&l, PLENTY, k / 2) == 1) {
                }
                EQ(l.x.at[0], 0);
                EQ(l.x.at[1], film.n[1]);
                EQ(hear(&l, 1, 1), 0); // the end stays the end
            }
            by_turns(&l, (uint32_t)(i * 16 + k), k < 14 ? -1 : 2);
            if (k < 14) {
                is_all(&l);
            } // else it is closed with much of the film waiting
            EQ(l.hushed, 0);
            EQ(pion_ffmpeg_reader_close(l.x.h), 0);
        }
    }
    CHECK(unlink(more) == 0);
    // Nobody looks at the pictures.
    learn_film(reader(at(path, "b.mp4"), 0, 1), &film);
    listener_t l = listener(reader(path, 0, 1), &film);
    while (hear(&l, 1, l.x.at[1] % 2) == 1) {
    }
    is_all(&l);
    EQ(pion_ffmpeg_reader_close(l.x.h), 0);
}

// Goes elsewhere with sound ahead of the pictures: what waited is forgotten, and all is as for who never asked for it alone.
static void test_sound_places(void) {
    static given_t films[3], there;
    char path[512], one[512], two[512];
    make(at(one, "places.mkv"), FILM("bgr0"), 0);
    make_frames_wh(at(two, "places.mp4"), NAMES("\0\0mpeg4\0\0g=12\nbf=2\0mp2\0"), 1000000, FRAMES, 16, 16); // what AAC gives depends on all it had before
    static const char *const FILMS[] = {"places.mp4", "c.ts", "places.mkv"};
    static const int64_t PLACES[] = {1300000, 0, 640000, 1900000, 1799999, 5000000};
    for (int f = 0; f < 3; f++) {
        learn_film(reader(at(path, FILMS[f]), 1, 1), &films[f]);
    }
    for (int i = 0; i < 3 * 6 * 2 * 3; i++) {
        int by_key = i / 3 % 2, ahead = i / 6 % 3; // some sound, much, all of it
        int64_t to = PLACES[i / 18];
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        const given_t *film = &films[i % 3];
        at(path, FILMS[i % 3]);
        listener_t l = listener(reader(path, 1, 1), film);
        int64_t twin = reader(path, 1, 1);
        walk_t y = {twin, film, {0, 0}};
        CHECK(twin > 0);
        for (int k = 0; k < 7; k++) {
            EQ(next_picture(&l.x, 0), 1);
            EQ(next_picture(&y, 0), 1);
        }
        for (int64_t k = ahead == 0 ? 3 : ahead == 1 ? 30 : MOST; k > 0 && hear(&l, PLENTY, 0) == 1; k--) {
        }
        CHECK((l.x.at[1] == film->n[1]) == (ahead == 2));
        int32_t moved = by_key ? pion_ffmpeg_reader_seek_keyframe(l.x.h, to) : pion_ffmpeg_reader_seek(l.x.h, to);
        EQ(by_key ? pion_ffmpeg_reader_seek_keyframe(twin, to) : pion_ffmpeg_reader_seek(twin, to), moved);
        if (by_key && moved == 0) { // there is none: it goes on where it was, and gives nothing twice
            EQ(learn_rest(l.x.h, &there), 0);
            for (int sound = 0; sound < 2; sound++) {
                int from = l.x.at[sound];
                EQ(there.n[sound], film->n[sound] - from);
                for (int k = 0; k < there.n[sound]; k++) {
                    EQ(there.is[sound][k].at, film->is[sound][from + k].at);
                    CHECK(sound || there.is[0][k].sum == film->is[0][from + k].sum); // a decoder of sound that begins anew rings
                }
            }
            EQ(pion_ffmpeg_reader_close(twin), 0);
        } else {
            learn_film(twin, &there);
            l = listener(l.x.h, &there);
            by_turns(&l, (uint32_t)i, -1);
            is_all(&l);
        }
        EQ(l.hushed, 0);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    }
    CHECK(unlink(one) == 0 && unlink(two) == 0);
}
#endif // !WITH_TSAN

// What becomes of a film, in ms.
typedef struct {
    int64_t start, end;  // the sound from here to there is left out,
    int64_t late;        // the rest of it lies so far behind the pictures it belongs to,
    int64_t slow;        // each picture lasts so many times as long,
    int64_t at, by;      // all from here on has the time of another recording,
    int side;            // the first picture has so many extra bytes in BlockAdditional
} change_t;

static void change(const char *from, const char *to, change_t c) {
    AVFormatContext *in[2] = {NULL}, *out = NULL;
    AVPacket *pkt[2] = {av_packet_alloc(), av_packet_alloc()};
    int64_t due[2] = {0, 0}; // when the next packet of each is to come; INT64_MAX = there is none
    CHECK(pkt[0] != NULL && pkt[1] != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    for (int i = 0; i < 2; i++) {
        EQ(avformat_open_input(&in[i], from, NULL, NULL), 0);
        CHECK(avformat_find_stream_info(in[i], NULL) >= 0);
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in[i]->streams[i]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = in[i]->streams[i]->time_base;
    }
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0, n = 0; due[0] != INT64_MAX || due[1] != INT64_MAX; n++) {
        if (n >= 2) { // both are there
            i = due[1] < due[0];
            if (i == 0 && c.side > 0) {
                uint8_t *data = av_packet_new_side_data(pkt[i], AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL, c.side);
                CHECK(data != NULL);
                memset(data, 0, c.side);
                data[7] = 1;
                c.side = 0;
            }
            CHECK(av_write_frame(out, pkt[i]) >= 0);
            av_packet_unref(pkt[i]);
        }
        for (;;) {
            if (av_read_frame(in[i], pkt[i]) < 0) {
                due[i] = INT64_MAX;
                break;
            }
            AVPacket *p = pkt[i];
            AVRational tb = in[i]->streams[p->stream_index]->time_base;
            int64_t ms = av_rescale_q(p->dts, tb, (AVRational){1, 1000}) - av_rescale(in[i]->start_time, 1000, AV_TIME_BASE);
            if (p->stream_index == i && (i == 0 || ms < c.start || ms >= c.end)) {
                int64_t times = i == 0 && c.slow > 0 ? c.slow : 1, by = c.by != 0 && ms >= c.at ? c.by : 0;
                due[i] = ms * times + (i == 1 ? c.late : 0); // the order is that of the film before
                p->pts = p->pts * times + av_rescale_q(by, (AVRational){1, 1000}, tb);
                p->dts = p->dts * times + av_rescale_q(by, (AVRational){1, 1000}, tb);
                p->pos = -1;
                av_packet_rescale_ts(p, tb, out->streams[i]->time_base);
                break;
            }
            av_packet_unref(p);
        }
        i = n == 0 ? 1 : i;
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    for (int i = 0; i < 2; i++) {
        avformat_close_input(&in[i]);
        av_packet_free(&pkt[i]);
    }
}

// Plays a film as a program does that must not run out of sound: it has that some time ahead of the pictures, and lets at most `most`
// bytes of these wait. It never sees one without the sound that belongs to it. Answers how often it had to take a picture first.
static int play_film(listener_t *l, int64_t most) {
    const given_t *film = l->x.film;
    int first = 0;
    int64_t was = 0;
    for (int over = 0; l->x.at[0] < film->n[0];) {
        int64_t at = film->is[0][l->x.at[0]].at;
        if (!over && l->end - at < 300000) {
            int wait = l->end - at < 100000;
            int64_t rc = hear(l, most, wait);
            over = rc == 0;
            first += wait && rc == LATER;
            if (rc != LATER) {
                CHECK(rc >= 0);
                continue;
            }
        }
        CHECK(over || l->end > at - 20000 || at - was > 600000000); // so little is no silence, and that one begins another recording
        was = at;
        see(l);
    }
    return first;
}

// All its sound at once, and then its pictures. `wait`: for who needs the sound now.
static void hear_film(listener_t *l, int wait) {
    int64_t rc = 1;
    while (rc > 0) {
        CHECK((rc = hear(l, PLENTY, wait)) != LATER);
    }
    EQ(rc, 0);
    EQ(l->x.at[0], 0);
    while ((rc = next_picture(&l->x, 0)) > 0) {
    }
    EQ(rc, 0);
}

// A jump into a stretch of silence. A sound from before the jump may come first in the file,
// and a reader of parts may already have pictures waiting for which it offered silence.
static void quiet_after_seek(int64_t h, int64_t to) {
    int64_t info[9], next = to;
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_reader_seek(h, to), 0);
    for (int i = 0; i < 3; i++) {
        CHECK(pion_ffmpeg_reader_next_sound(h, PLENTY, 1, &out, info) > 0);
        pion_ffmpeg_free(out);
        EQ(info[3], 1);
        EQ(info[1], next);
        next += info[2];
    }
}

#if !WITH_TSAN
// Where a film has no sound for long, silence comes in its place, and nobody reads through all of the film for the next one.
static void test_sound_silence(void) {
    enum { SECONDS = 15, PICTURES_OF = SECONDS * FPS };
    static given_t film;
    char whole[512], path[512];
    make_frames_wh(at(whole, "whole.mkv"), NAMES("matroska\0\0mpeg4\0\0g=12\0flac\0"), 1000000, PICTURES_OF, 16, 16);
    static const struct {
        int start, end; // without sound (ms)
        int hushed[2];  // how much silence there is, by `wait`: the last seconds may still get their sound
    } GAPS[] = {{4000, 14500, {500, 8500}},  // in the middle
                {0, 12000, {2000, 10000}},   // the sound begins late
                {4000, 15000, {1000, 9000}}, // it ends early
                {0, 15000, {5000, 13000}},   // there is none
                {3000, 4900, {0, 0}},        // not long
                {3000, 12000, {0, 7000}}};
    int cached_gap = -1;
    for (int i = 0; i < 12; i++) {
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        int wait = i % 2;
        int64_t start = GAPS[i / 2].start * INT64_C(1000), end = GAPS[i / 2].end * INT64_C(1000), want = GAPS[i / 2].hushed[wait] * INT64_C(1000);
        int64_t from = 0; // where the last sound before it ends
        if (cached_gap != i / 2) {
            change(whole, at(path, "gap.mkv"), (change_t){.start = GAPS[i / 2].start, .end = GAPS[i / 2].end});
            learn_film(reader(path, 1, 1), &film);
            EQ(film.n[0], PICTURES_OF);
            cached_gap = i / 2;
        }
        listener_t l = listener(reader(path, 1, 1), &film);
        hear_film(&l, wait);
        for (int k = 0; k < film.n[1] && film.is[1][k].at < start; k++) {
            from = film.is[1][k].at + film.is[1][k].lasts;
        }
        CHECK(want == 0 ? l.hushed == 0 : llabs(l.hush_at - from) <= 1 && llabs(from + l.hushed - start - want) <= 120000);
        CHECK(l.longest <= (wait ? 100000 : 1000000));
        CHECK(l.missed == 0 && l.set == 0 && l.lapped == 0);
        is_all(&l);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
        // With room for few pictures alone, or for none: silence as far as they go, up to where the sound begins again.
        l = listener(reader(path, 1, 1), &film);
        int first = play_film(&l, wait ? 1 : 40000);
        CHECK(l.missed == 0 && l.set == 0 && l.lapped == 0 && (first > 0) == wait);
        CHECK(llabs(l.hush_at - from) <= 1 && from + l.hushed >= end - (wait ? 80000 : 1500000));
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    }
    CHECK(unlink(path) == 0);
    // The last packet of sound is before the target, but comes after the keyframe where decoding starts.
    char long_gop[512];
    make_frames_wh(at(long_gop, "long-gop.mkv"), NAMES("matroska\0\0mpeg4\0\0g=300\nsc_threshold=1000000000\0pcm_s16le\0"), 1000000, PICTURES_OF, 16, 16);
    for (int i = 0; i < 2; i++) {
        change(long_gop, at(path, "quiet.mkv"), (change_t){.start = i ? 9000 : 4000, .end = 15000, .late = i ? 200 : 3000});
        int64_t h = reader(path, 1, 1);
        CHECK(h > 0);
        quiet_after_seek(h, 10000000);
        EQ(pion_ffmpeg_reader_close(h), 0);
    }
    CHECK(unlink(long_gop) == 0 && unlink(path) == 0);

    // The sound lies far behind its pictures in the file: with room for them all of it is there but what was needed before it came, and
    // without it there is silence.
    change(whole, at(path, "late.mkv"), (change_t){.late = 3000});
    learn_film(reader(path, 1, 1), &film);
    listener_t l = listener(reader(path, 1, 1), &film);
    EQ(play_film(&l, PLENTY), 0);
    CHECK(l.missed > 0 && l.set == 0 && l.hushed >= 100000 && l.hushed <= 200000);
    EQ(l.x.at[1], film.n[1]);
    EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    l = listener(reader(path, 1, 1), &film);
    hear_film(&l, 0); // who has time hears it all
    EQ(l.hushed, 0);
    is_all(&l);
    EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    l = listener(reader(path, 1, 1), &film);
    CHECK(play_film(&l, 20000) == 0 && l.set == 0);
    CHECK(l.hushed > 10000000 && l.missed > film.n[1] / 2);
    EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    // Pictures that stay for long, and sound under the first of them alone.
    make_frames(whole, NAMES("matroska\0\0mpeg4\0\0g=12\0flac\0"), 1000000, 6);
    change(whole, path, (change_t){.slow = 750});
    learn_film(reader(path, 1, 1), &film);
    CHECK(film.n[0] == 6 && film.is[0][5].at == 150000000);
    for (int i = 0; i < 2; i++) {
        l = listener(reader(path, 1, 1), &film);
        i == 0 ? hear_film(&l, 1) : (void)play_film(&l, 1);
        CHECK(l.set == 0 && llabs(l.hush_at - 240000) <= 1000 && llabs(l.hushed - (i == 0 ? 147760000 : 149760000)) <= 1000);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    }
    // The first picture alone fills the queue when it has extra data. Taking it makes room again.
    for (int i = 0; i < 2; i++) {
        change(whole, path, (change_t){.side = i * 131072});
        learn_film(reader(path, 1, 1), &film);
        l = listener(reader(path, 1, 1), &film);
        if (i != 0) {
            EQ(hear(&l, 65536, 0), LATER);
            EQ(next_picture(&l.x, 0), 1);
        }
        EQ(hear(&l, 65536, 0), 1);
        by_turns(&l, 5, -1);
        is_all(&l);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    }
    CHECK(unlink(path) == 0 && unlink(whole) == 0);
}
#endif // !WITH_TSAN

// Recordings joined into one file, each with times of its own. Silence goes by those of its pictures.
static void test_sound_joined(void) {
    static given_t film;
    char one[512], whole[512], quiet[512], two[512], path[512];
    make_frames_wh(at(one, "one.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=20\0mp2\0"), 1000000, FRAMES, 16, 16);
    make_frames_wh(at(whole, "whole.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=20\0mp2\0"), 1000000, 11 * FPS, 16, 16);
    change(whole, at(quiet, "quiet.ts"), (change_t){.end = 11000});
    concat(one, quiet, at(two, "two.ts"));
    concat(two, one, at(path, "three.ts"));
    learn_film(reader(path, 1, 1), &film);
    CHECK(film.n[0] >= 13 * FPS && film.is[0][FRAMES + 5].at < 1000000);
    int joint = 1;
    while (film.is[0][joint].at > film.is[0][joint - 1].at) {
        joint++;
    }
    // One read can skip a whole recording. The threshold set on the first must expire
    // before the first picture of the second, even when no picture has been returned yet.
    {
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, [PION_FFMPEG_RCFG_THREADS] = 1};
        int64_t len = 0, info[9], got;
        uint8_t *data = slurp(path, &len), *out = NULL;
        server_t v;
        pthread_t t;
        server(data, len, 65536, 60000, &t, &v);
        int64_t h = pion_ffmpeg_reader_open_feed(v.feed, cfg);
        CHECK(h > 0);
        EQ(pion_ffmpeg_reader_skip_video(h, 20000000), 0);
        int i = joint, number = 1;
        while ((got = pion_ffmpeg_reader_next(h, &out, info)) > 0) {
            CHECK(i < film.n[0]);
            EQ(info[1], film.is[0][i].at);
            number += i > joint && film.is[0][i].at < film.is[0][i - 1].at;
            EQ(pion_ffmpeg_reader_recording(h), number);
            i++;
            pion_ffmpeg_free(out);
        }
        EQ(number, 2);
        EQ(got, 0);
        EQ(i, film.n[0]);
        EQ(pion_ffmpeg_reader_take_skipped_video(h), joint);
        EQ(pion_ffmpeg_reader_close(h), 0);
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_feed_close(v.feed), 0);
        free(data);
    }
    for (int wait = 0; wait < 2; wait++) {
        if (!takes(PLAIN, wait, 2)) {
            continue;
        }
        listener_t l = listener(reader(path, 1, 1), &film);
        hear_film(&l, wait);
        CHECK(l.set <= 1 && llabs(l.hush_at - film.is[0][joint].at) <= 120000);
        CHECK(llabs(l.hushed - 11000000) <= 60000);
        CHECK(l.missed <= 3); // the last sound before the silence, which MPEG-TS gives only with the first behind it
        is_all(&l);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    }
    // The sound ends 3 s before the pictures of its recording do, and the next one has some at once: before that comes silence. The
    // last of the first, which MPEG-TS gives only then, comes too late for who needed some of the silence before.
    char whole9[512];
    make_frames_wh(at(whole9, "whole9.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=20\0mp2\0"), 1000000, 9 * FPS, 16, 16);
    change(whole9, path, (change_t){.start = 6000, .end = 10000});
    concat(path, one, at(quiet, "early.ts"));
    learn_film(reader(quiet, 1, 1), &film);
    for (int wait = 0; wait < 2; wait++) {
        if (!takes(PLAIN, wait + 1, 2)) {
            continue;
        }
        listener_t l = listener(reader(quiet, 1, 1), &film);
        hear_film(&l, wait);
        CHECK(llabs(l.hushed - 3000000) <= 60000 && llabs(l.hush_at - 6000000) <= 120000);
        CHECK(l.set == 0 && (wait ? l.missed > 0 && l.missed <= 3 : l.missed == 0));
        is_all(&l);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    }
    CHECK(unlink(quiet) == 0);
    at(quiet, "quiet.ts");
    // Twice without: nothing is lost or waits for ever, wherever the silence lies.
    concat(two, quiet, whole);
    concat(whole, one, path);
    int64_t h = reader(path, 1, 1), n = 0, info[9], hushed = 0;
    uint8_t *out = NULL;
    CHECK(h > 0);
    while ((n = pion_ffmpeg_reader_next_sound(h, PLENTY, 1, &out, info)) > 0) {
        CHECK(info[1] > -100000 && info[1] < 12000000);
        hushed += info[3] == 1 ? info[2] : 0;
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
    CHECK(llabs(hushed - 22000000) <= 60000);
    EQ(pion_ffmpeg_reader_close(h), 0);
    // MPEG-TS gives the last sound of a recording when the next one comes, or the end. Nobody who heard the silence in between goes
    // back to it, nor waits for the time of that.
    change(at(path, "one.ts"), quiet, (change_t){.end = 11000});
    concat(whole9, quiet, at(path, "three.ts"));
    CHECK((h = reader(path, 1, 1)) > 0);
    int64_t last = 0, quiets = 0;
    while ((n = pion_ffmpeg_reader_next_sound(h, 1 << 16, 1, &out, info)) != 0 || info[0] == -2) {
        if (n == 0) {
            CHECK(pion_ffmpeg_reader_next(h, &out, info) > 0);
        } else {
            CHECK(n > 0 && (quiets == 0 || info[3] == 1));
            quiets += info[3];
            last = info[1] + info[2];
        }
        pion_ffmpeg_free(out);
    }
    CHECK(quiets > 0 && last > 1000000 && last <= 2000000);
    EQ(pion_ffmpeg_reader_close(h), 0);
    // Whoever has all sound first still learns of each picture which recording it is of, of however many.
    concat(one, one, two);
    concat(two, two, whole);
    concat(whole, whole, quiet);
    concat(quiet, quiet, path);
    concat(path, whole, two);
    CHECK((h = reader(two, 1, 1)) > 0);
    for (int sound = 1; sound >= 0; sound--) {
        int64_t number = 0;
        last = 0;
        while ((n = sound ? pion_ffmpeg_reader_next_sound(h, PLENTY, 1, &out, info) : pion_ffmpeg_reader_next(h, &out, info)) > 0) {
            number += info[1] < last - 1000000;
            EQ(pion_ffmpeg_reader_recording(h), number);
            last = info[1];
            pion_ffmpeg_free(out);
        }
        EQ(n, 0);
        EQ(number, 19);
    }
    EQ(pion_ffmpeg_reader_close(h), 0);
    EQ(pion_ffmpeg_reader_recording(h), PION_FFMPEG_E_BAD_HANDLE);
    CHECK(unlink(one) == 0 && unlink(whole) == 0 && unlink(whole9) == 0 && unlink(quiet) == 0 && unlink(two) == 0 && unlink(path) == 0);

    // The next one was made an hour later: silence up to the end of the first, and from the beginning of the second.
    make_frames_wh(at(whole, "whole.mkv"), NAMES("matroska\0\0mpeg4\0\0g=12\0flac\0"), 1000000, 12 * FPS, 16, 16);
    change(whole, at(path, "hour.mkv"), (change_t){.start = 3000, .end = 11000, .at = 6000, .by = 3600000});
    learn_film(reader(path, 1, 1), &film);
    for (int i = 0; i < 2; i++) {
        if (!takes(PLAIN, i, 2)) {
            continue;
        }
        listener_t l = listener(reader(path, 1, 1), &film);
        i == 0 ? hear_film(&l, 1) : (void)play_film(&l, 1);
        CHECK(l.missed == 0 && l.set == 1 && l.hush_at == 3606000000);
        CHECK(l.hushed >= 7900000 && l.hushed <= 8000000);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    }
    CHECK(unlink(whole) == 0 && unlink(path) == 0);
}

// Recordings joined into one film, each with a clock of its own, on the one line on which they are played.
enum { RECORDINGS = 5, NEAR_US = 60000 };
typedef struct {
    const char *names; // of the recordings, a letter each
    uint8_t *data;     // the film, ...
    int64_t len;
    int comes;                 // ... how it comes (`open_from`), ...
    int64_t from;              // ... and what is sought in it first, 0 = nothing
    given_t alone[RECORDINGS]; // what each recording gives by itself
    given_t film;              // what the film gives, with the times it says
    int n;                     // recordings that are in there
    struct {
        int64_t at, by; // its first picture: the place on the line, and the time by its own clock
        int64_t number; // what the reader calls it, which goes by the clock of the pictures alone
        int first[2];   // of its pictures and its sounds in `film`
        int64_t quiet;  // so much of it has no sound
    } is[RECORDINGS + 1]; // the last one is the end
} line_t;

static const char *recording(char *path, char name) {
    char file[16];
    snprintf(file, sizeof(file), "rec-%c.ts", name);
    return at(path, file);
}

static given_t g_rec_cache[26];
static uint8_t g_rec_cached[26];

static void join(line_t *x, const char *names) {
    char path[512];
    x->names = names;
    x->data = NULL;
    x->len = 0;
    for (int k = 0; names[k] != 0; k++) {
        int64_t len = 0;
        uint8_t *data = slurp(recording(path, names[k]), &len);
        CHECK(k < RECORDINGS && (x->data = realloc(x->data, (size_t)(x->len + len))) != NULL);
        memcpy(x->data + x->len, data, (size_t)len);
        x->len += len;
        free(data);
        int idx = names[k] - 'a';
        if (idx >= 0 && idx < 26) {
            if (!g_rec_cached[idx]) {
                learn_film(reader(path, 1, 1), &g_rec_cache[idx]);
                g_rec_cached[idx] = 1;
            }
            x->alone[k] = g_rec_cache[idx];
        } else {
            learn_film(reader(path, 1, 1), &x->alone[k]);
        }
    }
}

static int64_t open_line(const line_t *x, source_t *s) {
    open_from(s, x->comes, x->data, x->len, "", "mpegts");
    CHECK(s->r > 0);
    EQ(x->from > 0 ? pion_ffmpeg_reader_seek(s->r, x->from) : 0, 0);
    EQ(pion_ffmpeg_reader_recording(s->r), 0);
    return s->r;
}

// What the film gives. The times of one recording come again in the next, so FFmpeg may take any of them for the one in which
// something is sought: that one is the first here. Those behind it come whole, as they do alone.
static void learn_line(line_t *x, int comes, int64_t from) {
    source_t s;
    x->comes = comes;
    x->from = from;
    EQ(learn_rest(open_line(x, &s), &x->film), 0);
    close_from(&s);
    int all = (int)strlen(x->names), led = all - 1;
    for (int left = x->film.n[0]; led > 0 && left > x->alone[led].n[0]; led--) {
        left -= x->alone[led].n[0];
    }
    CHECK(led == 0 || (from > 0 && comes != FROM_PARTS)); // which only go forward
    x->n = all - led;
    memcpy(x->is[x->n].first, x->film.n, sizeof(x->film.n));
    for (int k = x->n - 1; k >= 0; k--) {
        for (int i = 0; i < 2; i++) {
            const given_t *alone = &x->alone[led + k];
            int first = x->is[k].first[i] = k == 0 ? 0 : x->is[k + 1].first[i] - alone->n[i];
            for (int n = 0; n < alone->n[i] && k > 0; n++) {
                if (first < 0 || llabs(x->film.is[i][first + n].at - x->film.is[i][first].at - alone->is[i][n].at + alone->is[i][0].at) > 2) {
                    fprintf(stderr, "%s from %lld, as it comes in way %d: recording %d is not whole, %s %d\n", x->names, (long long)from, comes, led + k,
                            i == 0 ? "picture" : "sound", n);
                    CHECK(0);
                }
            }
        }
        x->is[k].by = x->film.is[0][x->is[k].first[0]].at;
    }
    x->is[0].at = x->is[0].number = 0;
    for (int k = 0; k < x->n; k++) {
        int last = x->is[k + 1].first[0] - 1;
        int64_t ends = x->film.is[0][last].at + x->film.is[0][last].lasts;
        x->is[k + 1].at = x->is[k].at + ends - x->is[k].by;
        x->is[k + 1].number = x->is[k].number + (x->is[k + 1].by < x->film.is[0][last].at - 1000000);
        x->is[k].quiet = ends - (k == 0 && from > 0 ? from : x->is[k].by);
        for (int i = x->is[k].first[1]; i < x->is[k + 1].first[1]; i++) {
            x->is[k].quiet -= x->film.is[1][i].lasts;
        }
    }
}

static int64_t place(const line_t *x, int k, int64_t us) { return x->is[k].at + us - x->is[k].by; }

// The recording that a picture or a sound of the film is of.
static int recording_in(const line_t *x, int sound, int i) {
    int k = 0;
    while (k + 1 < x->n && i >= x->is[k + 1].first[sound]) {
        k++;
    }
    return k;
}

static int64_t place_in(const line_t *x, int sound, int i) {
    return place(x, recording_in(x, sound, i), x->film.is[sound][FFMIN(i, x->film.n[sound] - 1)].at);
}

// Who hears it all: each piece begins where the one before it ended.
typedef struct {
    const line_t *line;
    int64_t h;
    int at[2];                  // what comes next in the film
    int of;                     // the recording of the last piece, ...
    int64_t end;                // ... and where that ended
    int64_t apart;              // the most that lies between two, or under both
    int64_t hushed[RECORDINGS]; // silence in each
    int missed;                 // sounds that came too late
    int astray;                 // pictures, sounds and silence that the reader says to be of another recording
} follower_t;

static void follow(follower_t *l, uint8_t *out, int64_t n, const int64_t *info) {
    const line_t *x = l->line;
    const given_t *film = &x->film;
    int64_t number = pion_ffmpeg_reader_recording(l->h);
    if (info[0] == PION_FFMPEG_KIND_VIDEO) {
        l->astray += number != x->is[recording_in(x, 0, l->at[0])].number;
        is_in_film(film, l->at[0]++, info, sum_up(l->h, out, n, 0));
        return;
    }
    int k = l->of;
    if (info[3] == 1) { // of the recording in which it goes on
        for (int i = k + 1; i < x->n; i++) {
            k = llabs(place(x, i, info[1]) - l->end) < llabs(place(x, k, info[1]) - l->end) ? i : k;
        }
        l->hushed[k] += info[2];
        pion_ffmpeg_free(out);
    } else {
        for (; l->at[1] < film->n[1] && film->is[1][l->at[1]].at != info[1]; l->at[1]++) {
            l->missed++;
        }
        for (; k + 1 < x->n && l->at[1] >= x->is[k + 1].first[1]; k++) {
        }
        is_in_film(film, l->at[1]++, info, sum_up(l->h, out, n, 0));
    }
    int64_t from = place(x, k, info[1]);
    l->apart = FFMAX(l->apart, llabs(from - l->end));
    l->astray += number != x->is[k].number;
    l->of = k;
    l->end = from + info[2];
}

// All sound at once and then the pictures, for who has time and who needs it now; by turns, as a program plays it; with one
// call for both, once it asked for sound alone.
enum { AT_ONCE, NEEDED, PLAYED, MIXED, WAYS };

static void follow_line(const line_t *x, int way) {
    source_t s;
    follower_t l = {.line = x, .h = open_line(x, &s)};
    l.end = x->from > 0 ? place(x, 0, x->from) : 0;
    int64_t most = 0; // sound ahead of the next picture
    for (int over = 0, sound = 1; !over || sound;) {
        int64_t info[9], ahead = l.end - place_in(x, 0, l.at[0]);
        most = FFMAX(most, ahead);
        uint8_t *out = NULL;
        sound = !over && (way == PLAYED ? ahead < 300000 : way != MIXED || l.at[1] == 0);
        int wait = way == NEEDED || (way == PLAYED && ahead < 100000);
        CHECK(way != PLAYED || sound || over || ahead > -NEAR_US); // nobody sees a picture without its sound
        int64_t n = sound ? pion_ffmpeg_reader_next_sound(l.h, PLENTY, wait, &out, info) : pion_ffmpeg_reader_next(l.h, &out, info);
        CHECK(n >= 0);
        if (n > 0) {
            follow(&l, out, n, info);
            sound = 1; // there may be more
        } else if (sound && info[0] != 0) {
            CHECK(info[0] == -1 && x->comes != FROM_FILE && !wait);
            sleep_us(200);
        } else {
            over = 1;
        }
    }
    int bad = l.apart > NEAR_US || l.astray > 0 || l.at[0] != x->film.n[0] || l.at[1] != x->film.n[1] || l.missed > 3 * (x->n - 1);
    // Who asks for a second of sound gets no more than that before the next picture: all the silence of a recording may be ten.
    bad |= way == PLAYED && most > 1300000 + NEAR_US;
    for (int k = 0; k < x->n; k++) {
        bad |= llabs(l.hushed[k] - x->is[k].quiet) > NEAR_US + 24000 * l.missed;
    }
    if (bad) {
        fprintf(stderr, "%s from %lld, as it comes in way %d, asked in way %d: %lld us apart, %d of %d pictures, %d of %d sounds, %d too late, ",
                x->names, (long long)x->from, x->comes, way, (long long)l.apart, l.at[0], x->film.n[0], l.at[1], x->film.n[1], l.missed);
        fprintf(stderr, "%d of another recording, %lld us ahead, silence", l.astray, (long long)most);
        for (int k = 0; k < x->n; k++) {
            fprintf(stderr, " %lld of %lld", (long long)l.hushed[k], (long long)x->is[k].quiet);
        }
        fprintf(stderr, "\n");
    }
    CHECK(!bad);
    close_from(&s);
}

// Of recordings that were joined some have no sound. For these there is silence, as long as they are, before the sound of the next:
// or a player would hear that with their pictures.
static void test_sound_recordings(void) {
    static const char *const ROWS[] = {
        "aqa", "ana", "awa", "asa", "aqt", "aqqa", "anqa", "qa",   "aqaqa", "bqb", "aqe", "aql",
        "aqv", "vqv", "eqe", "lql", "lqe", "eqv",  "aa",   "ate",  "ha",    "hqa", "haha", "aqha",
        "awt", "amt", "cd",  "fqa", "fse", "gsa",
    };
    static const char *const NEXT_ROWS[] = {"aqa", "aqe", "vqa", "cd", "fsa"};
    static const int COMES[] = {FROM_FILE, FROM_FEED, FROM_PARTS};
    static line_t line;
    char path[512], one[512], whole[512];
    uint32_t need = 0, made = 0;
    int made_whole = 0;
#define REC_BIT(ch) (1u << ((ch) - 'a'))
    need |= REC_BIT('a') | REC_BIT('q'); // always used by the parts seek test below
    for (int i = 0; i < (int)(sizeof(ROWS) / sizeof(ROWS[0])); i++) {
        int any = 0;
        for (int k = 0; k < 6; k++) {
            any |= (HERE == ASAN && i * 6 + k == 160) || takes(PLAIN, i * 6 + k, 17);
        }
        for (const char *p = ROWS[i]; any && *p != 0; p++) {
            need |= REC_BIT(*p);
        }
    }
    for (int i = 0; i < (int)(sizeof(NEXT_ROWS) / sizeof(NEXT_ROWS[0])); i++) {
        int any = 0;
        for (int c = 0; c < 3; c++) {
            any |= takes(PLAIN, i * 3 + c, 6);
        }
        for (const char *p = NEXT_ROWS[i]; any && *p != 0; p++) {
            need |= REC_BIT(*p);
        }
    }
    memset(g_rec_cached, 0, sizeof(g_rec_cached));
    make_frames_wh(recording(one, 'a'), NAMES("mpegts\0\0mpeg2video\0\0g=20\0mp2\0"), 1000000, FRAMES, 16, 16);
    made |= REC_BIT('a');
    if (need & REC_BIT('b')) {
        make_frames_wh(recording(path, 'b'), NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\0mp2\0"), 1000000, FRAMES, 16, 16);
        made |= REC_BIT('b');
    }
    if (need & REC_BIT('e')) { change(one, recording(path, 'e'), (change_t){.late = -400}); made |= REC_BIT('e'); }
    if (need & REC_BIT('l')) { change(one, recording(path, 'l'), (change_t){.late = 400}); made |= REC_BIT('l'); }
    if (need & REC_BIT('v')) { change(one, recording(path, 'v'), (change_t){.late = 1500}); made |= REC_BIT('v'); }
    if (need & REC_BIT('q')) { change(one, recording(path, 'q'), (change_t){.end = 11000}); made |= REC_BIT('q'); }
    if (need & REC_BIT('h')) { change(one, recording(path, 'h'), (change_t){.start = 1000, .end = 11000}); made |= REC_BIT('h'); }
    if (need & REC_BIT('t')) { change(one, recording(path, 't'), (change_t){.at = -1000, .by = 2000}); made |= REC_BIT('t'); }
    if (need & REC_BIT('d')) { change(one, recording(path, 'd'), (change_t){.at = -1000, .by = 2000, .late = -400}); made |= REC_BIT('d'); }
    at(whole, "whole.ts");
    if (need & REC_BIT('w')) {
        make_frames_wh(whole, NAMES("mpegts\0\0mpeg2video\0\0g=20\0mp2\0"), 1000000, 11 * FPS, 16, 16);
        made_whole = 1;
        change(whole, recording(path, 'w'), (change_t){.end = 11000}); // none for longer than anybody waits for it
        made |= REC_BIT('w');
    }
    if (need & (REC_BIT('m') | REC_BIT('c') | REC_BIT('f') | REC_BIT('g'))) {
        make_frames_wh(whole, NAMES("mpegts\0\0mpeg2video\0\0g=20\0mp2\0"), 1000000, 4 * FPS, 16, 16);
        made_whole = 1;
        if (need & REC_BIT('m')) { change(whole, recording(path, 'm'), (change_t){.end = 11000}); made |= REC_BIT('m'); }
        if (need & REC_BIT('c')) { change(whole, recording(path, 'c'), (change_t){.start = 2000, .end = 11000}); made |= REC_BIT('c'); }
        if (need & REC_BIT('f')) { change(whole, recording(path, 'f'), (change_t){.start = 2000, .end = 11000, .late = 1500}); made |= REC_BIT('f'); }
        if (need & REC_BIT('g')) { change(whole, recording(path, 'g'), (change_t){.start = 2500, .end = 11000, .late = 800}); made |= REC_BIT('g'); }
    }
    if (need & REC_BIT('s')) {
        make_frames_wh(whole, NAMES("mpegts\0\0mpeg2video\0\0g=20\0mp2\0"), 1000000, 30, 16, 16);
        made_whole = 1;
        change(whole, recording(path, 's'), (change_t){.end = 11000}); // a short one
        made |= REC_BIT('s');
    }
    if (need & REC_BIT('n')) {
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 16, 16, FPS, 1, 1000000, 1};
        static uint8_t rgba[16 * 16 * 4];
        int64_t w = writer(recording(path, 'n'), NAMES("mpegts\0\0mpeg2video\0\0g=20"), cfg); // not even a stream of it
        CHECK(w > 0);
        for (int i = 0; i < FRAMES; i++) {
            paint_wh(rgba, 16, 16, i);
            EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        made |= REC_BIT('n');
    }
    for (int i = 0; i < (int)(sizeof(ROWS) / sizeof(ROWS[0])); i++) {
        int any = 0;
        for (int k = 0; k < 6; k++) {
            any |= (HERE == ASAN && i * 6 + k == 160) || takes(PLAIN, i * 6 + k, 17);
        }
        if (!any) {
            continue;
        }
        join(&line, ROWS[i]);
        for (int f = 0; f < 2; f++) { // learn once per (offset, parts-seek) instead of 6 times per row
            int64_t from = f * INT64_C(400000);
            int learned_kind = -1;
            for (int c = 0; c < 3; c++) {
                int k = c * 2 + f;
                if (!((HERE == ASAN && i * 6 + k == 160) || takes(PLAIN, i * 6 + k, 17))) {
                    continue;
                }
                int kind = COMES[c] == FROM_PARTS && from > 0 ? 1 : 0;
                if (learned_kind != kind) {
                    learn_line(&line, kind ? FROM_PARTS : FROM_FILE, from);
                    learned_kind = kind;
                }
                line.comes = COMES[c];
                follow_line(&line, (i + k) % WAYS); // so each film is asked in every way
            }
        }
        free(line.data);
    }
    // Reader::recording() via reader_next() alone (without read_sound or seek) must also name every recording accurately.
    for (int i = 0; i < (int)(sizeof(NEXT_ROWS) / sizeof(NEXT_ROWS[0])); i++) {
        int any = 0;
        for (int c = 0; c < 3; c++) {
            any |= takes(PLAIN, i * 3 + c, 6);
        }
        if (!any) {
            continue;
        }
        join(&line, NEXT_ROWS[i]);
        int learned = 0;
        for (int c = 0; c < 3; c++) {
            if (!takes(PLAIN, i * 3 + c, 6)) {
                continue;
            }
            if (!learned) {
                learn_line(&line, FROM_FILE, 0);
                learned = 1;
            }
            line.comes = COMES[c];
            source_t s;
            int64_t h = open_line(&line, &s), info[9], n;
            uint8_t *out = NULL;
            int at[2] = {0, 0}, astray = 0;
            while ((n = pion_ffmpeg_reader_next(h, &out, info)) > 0) {
                int kind = info[0] == PION_FFMPEG_KIND_AUDIO;
                int rec = recording_in(&line, kind, at[kind]);
                astray += pion_ffmpeg_reader_recording(h) != line.is[rec].number;
                is_in_film(&line.film, at[kind]++, info, sum_up(h, out, n, 0));
            }
            EQ(n, 0);
            EQ(at[0], line.film.n[0]);
            EQ(at[1], line.film.n[1]);
            EQ(astray, 0);
            close_from(&s);
        }
        free(line.data);
    }
    // Parts: seeking to an earlier time after read_sound has pre-read into a later recording must not skip remaining silence
    // of the current recording or drop sound of the later one.
    {
        join(&line, "aqa");
        learn_line(&line, FROM_PARTS, 0);
        source_t s;
        int64_t h = open_line(&line, &s), info[9], n, hushed = 0;
        uint8_t *out = NULL;
        int sounds = 0, sought = 0, astray = 0;
        while ((n = pion_ffmpeg_reader_next_sound(h, PLENTY, 1, &out, info)) > 0) {
            if (info[3] == 1) {
                hushed += info[2];
                astray += pion_ffmpeg_reader_recording(h) != 1;
                pion_ffmpeg_free(out);
                if (!sought) {
                    EQ(pion_ffmpeg_reader_seek(h, 400000), 0);
                    sought = 1;
                }
            } else {
                int rec = recording_in(&line, 1, sounds);
                astray += pion_ffmpeg_reader_recording(h) != line.is[rec].number;
                sounds++;
                pion_ffmpeg_free(out);
            }
        }
        EQ(n, 0);
        EQ(sought, 1);
        EQ(sounds, line.film.n[1]);
        EQ(astray, 0);
        CHECK(llabs(hushed - line.is[1].quiet) <= NEAR_US);
        close_from(&s);
        free(line.data);
    }
    if (made_whole) {
        CHECK(unlink(whole) == 0);
    }
    for (const char *k = "abelvqhtwsnmcdfg"; *k != 0; k++) {
        if (made & REC_BIT(*k)) {
            CHECK(unlink(recording(path, *k)) == 0);
        }
    }
#undef REC_BIT
}

// All sound of a film that comes from elsewhere, asked for again and again as long as it says "later".
static int64_t hear_all(listener_t *l, int *later) {
    int64_t rc = 0;
    while ((rc = hear(l, PLENTY, 0)) > 0) {
        if (rc == LATER) {
            ++*later;
            sleep_us(200);
        }
    }
    return rc;
}

// All sound that is there without waiting, and what the call says then.
static int64_t hear_there(listener_t *l) {
    int64_t rc = 1;
    for (int quiet = 0; quiet < 100 && rc > 0; quiet = rc == LATER ? quiet + 1 : 0) {
        rc = hear(l, PLENTY, 0);
        sleep_us(rc == LATER ? 200 : 0);
    }
    return rc;
}

// A film whose pictures are larger than what a reader finds enough at first.
static void make_large(const char *path) {
    enum { LW = 320, LH = 240, N = 12 };
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, LW, LH, FPS, 1, 0, 1, 0, 0, 1, 0, 0, 0, 0, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    static uint8_t rgba[LW * LH * 4];
    static int16_t pcm[PER * 2];
    int64_t w = writer(path, NAMES("matroska\0\0ffv1\0bgr0\0g=1\0pcm_s16le\0"), cfg);
    CHECK(w > 0);
    for (uint32_t i = 0, x = 1; i < N; i++) {
        for (size_t k = 0; k < sizeof(rgba); k++) {
            x = x * 1103515245u + 12345u;
            rgba[k] = k % 4 == 3 ? 255 : (uint8_t)(x >> 16);
        }
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

// What comes only once, and slowly: nobody waits who did not ask for that, and what is missing is on its way then.
static void test_sound_feed(void) {
    char path[512];
    static given_t films[3], film;
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, [PION_FFMPEG_RCFG_THREADS] = 1};
    static const char *const FILMS[] = {"a.mkv", "b.mp4", "c.ts"};
    static const int64_t PIECES[] = {977, 65536, 1 << 20};
    uint8_t *fdata[3] = {NULL};
    int64_t flen[3] = {0};
    for (int f = 0; f < 3; f++) {
        fdata[f] = slurp(at(path, FILMS[f]), &flen[f]);
        learn_film(pion_ffmpeg_reader_open_bytes(fdata[f], flen[f], cfg), &films[f]);
    }
    server_t v;
    pthread_t t;
    int later = 0;
    for (int i = 0; i < 18; i++) {
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        int f = i % 3;
        server(fdata[f], flen[f], PIECES[i / 6], 60000, &t, &v);
        listener_t l = listener(pion_ffmpeg_reader_open_feed(v.feed, cfg), &films[f]);
        if (i / 3 % 2 == 0) {
            EQ(hear_all(&l, &later), 0);
            EQ(l.x.at[1], films[f].n[1]);
        }
        by_turns(&l, (uint32_t)i, -1);
        is_all(&l);
        EQ(l.hushed, 0);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
        pthread_join(t, NULL);
        CHECK(v.sent <= flen[f] + (2 << 20)); // nothing twice
        EQ(pion_ffmpeg_feed_close(v.feed), 0);
    }
    for (int f = 0; f < 3; f++) {
        free(fdata[f]);
    }

    // The first request brought 128 KiB. The first sound lies behind three seconds of pictures,
    // but all of it is here already. Asking for it must not depend on when the next request is answered.
    {
        char whole[512];
        make_frames(at(whole, "before.mkv"), NAMES("matroska\0\0mpeg4\0\0g=12\0pcm_s16le\0"), 1000000, 4 * FPS);
        change(whole, at(path, "behind.mkv"), (change_t){.late = 3000});
        int64_t size = 0;
        uint8_t *bytes = slurp(path, &size);
        learn_film(pion_ffmpeg_reader_open_bytes(bytes, size, cfg), &film);
        CHECK(size > 128 * 1024);
        for (int wait = 0; wait < 2; wait++) {
            server(bytes, size, 128 * 1024, 5000, NULL, &v);
            v.stop = v.piece;
            v.then = 2;
            CHECK(pthread_create(&t, NULL, serve, &v) == 0);
            listener_t l = listener(pion_ffmpeg_reader_open_feed(v.feed, cfg), &film);
            EQ(hear(&l, PLENTY, wait), 1);
            EQ(pion_ffmpeg_reader_close(l.x.h), 0);
            pthread_join(t, NULL);
            EQ(pion_ffmpeg_feed_close(v.feed), 0);
        }
        free(bytes);
        CHECK(unlink(path) == 0 && unlink(whole) == 0);
    }

    // It stops, without a word or with one. All that was there came, the pictures before the error.
    int64_t len = 0;
    uint8_t *data = slurp(at(path, "a.mkv"), &len);
    for (int then = 1; then < 3; then++) {
        int64_t end = then == 1 ? PION_FFMPEG_E_FEED_FAILED : PION_FFMPEG_E_FEED_TIMEOUT;
        for (int alone = 0; alone < 2; alone++) {
            server(data, len, 977, 300, NULL, &v);
            v.stop = len * 2 / 3;
            v.then = then;
            CHECK(pthread_create(&t, NULL, serve, &v) == 0);
            int64_t h = pion_ffmpeg_reader_open_feed(v.feed, cfg);
            CHECK(h > 0);
            if (!alone) {
                EQ(learn_rest(h, &film), end);
                CHECK(film.n[0] > 20 && film.n[0] < 40 && film.n[1] > 20);
            } else {
                listener_t l = listener(h, &film);
                int64_t rc = hear_there(&l);
                CHECK(rc == (then == 1 ? end : LATER));
                while ((rc = hear(&l, PLENTY, 1)) == 1) {
                }
                EQ(rc, end);
                EQ(hear(&l, PLENTY, 0), end);
                EQ(l.x.at[0], 0);
                while ((rc = next_picture(&l.x, 0)) > 0) {
                }
                EQ(rc, end);
                EQ(l.x.at[0], film.n[0]);
                EQ(l.x.at[1], film.n[1]);
            }
            EQ(pion_ffmpeg_reader_close(h), 0);
            pthread_join(t, NULL);
            EQ(pion_ffmpeg_feed_close(v.feed), 0);
        }
    }

    // It stops within a picture: nobody waits for the rest of that either.
    int64_t much = 0;
    make_large(at(path, "large.mkv"));
    uint8_t *large = slurp(path, &much);
    CHECK(much > 12 * (200 << 10));
    learn_film(pion_ffmpeg_reader_open_bytes(large, much, cfg), &film);
    for (int i = 0; i < 8; i++) {
        if (!takes(TSAN, i, 3)) {
            continue;
        }
        server(large, much, 4096, 60000, NULL, &v);
        v.stop = much * 3 / 4 + i * (30 << 10);
        v.then = 2;
        CHECK(pthread_create(&t, NULL, serve, &v) == 0);
        listener_t l = listener(pion_ffmpeg_reader_open_feed(v.feed, cfg), &film);
        int64_t since = now_ms();
        EQ(hear_there(&l), LATER);
        CHECK(l.x.at[1] >= film.n[1] / 2 && l.x.at[1] <= film.n[1] * 4 / 5 && now_ms() - since < 30000);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_feed_close(v.feed), 0);
    }
    free(large);
    CHECK(unlink(path) == 0);

    // A close ends what waits for more.
    server(data, len, 977, 60000, NULL, &v);
    v.stop = len / 2;
    v.then = 2;
    pthread_t u;
    CHECK(pthread_create(&t, NULL, serve, &v) == 0);
    int64_t h = pion_ffmpeg_reader_open_feed(v.feed, cfg), info[9], n = 1, since = now_ms();
    CHECK(h > 0 && pthread_create(&u, NULL, close_reader, &h) == 0);
    for (uint8_t *out = NULL; n > 0;) {
        n = pion_ffmpeg_reader_next_sound(h, PLENTY, 1, &out, info);
        pion_ffmpeg_free(out);
    }
    EQ(n, PION_FFMPEG_E_BAD_HANDLE);
    CHECK(now_ms() - since < 30000);
    pthread_join(u, NULL);
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_feed_close(v.feed), 0);

    // Parts only go forward. Keep pictures already read, but let no silence from before the jump follow it.
    char first[512], gap[512];
    make_frames(at(first, "parts-whole.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=12\0mp2\0"), 1000000, 9 * FPS);
    change(first, at(gap, "parts-gap.ts"), (change_t){.start = 1000, .end = 8000});
    giver_t in = {.piece = 65536, .most = 2};
    uint8_t *all = slurp(gap, &in.len), *audio = NULL;
    in.data = all;
    int64_t p = pion_ffmpeg_reader_open_parts(parts_of(&in, "mpegts", 60000, &t), cfg);
    CHECK(p > 0);
    do {
        CHECK(pion_ffmpeg_reader_next_sound(p, PLENTY, 1, &audio, info) > 0);
        pion_ffmpeg_free(audio);
    } while (!info[3]);
    CHECK(info[1] < 2000000);
    quiet_after_seek(p, 2500000);
    quiet_after_seek(p, 4000000);
    CHECK(pion_ffmpeg_reader_next(p, &audio, info) > 0);
    EQ(info[0], PION_FFMPEG_KIND_VIDEO);
    CHECK(info[1] <= 4000000 && info[1] + info[2] > 4000000); // the picture on screen at the target
    pion_ffmpeg_free(audio);
    EQ(pion_ffmpeg_reader_close(p), 0);
    parts_gone(&in, t);
    free(all);
    CHECK(unlink(first) == 0 && unlink(gap) == 0);

    // The same in parts, which are not asked for.
    free(data);
    data = slurp(at(path, "c.ts"), &len);
    learn_film(pion_ffmpeg_reader_open_bytes(data, len, cfg), &film);
    for (int i = 0; i < 4; i++) {
        giver_t g = {0, 0, data, len, i % 2 == 0 ? 1000 : 40000, 2, 0};
        listener_t l = listener(pion_ffmpeg_reader_open_parts(parts_of(&g, "mpegts", 60000, &t), cfg), &film);
        if (i < 2) {
            EQ(hear_all(&l, &later), 0);
        }
        by_turns(&l, (uint32_t)i, -1);
        is_all(&l);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
        parts_gone(&g, t);
    }
    giver_t g = {0, 0, data, len * 5 / 6, 1000, 2, 2}; // they stay away
    listener_t l = listener(pion_ffmpeg_reader_open_parts(parts_of(&g, "mpegts", 300, &t), cfg), &film);
    int64_t rc = 1;
    for (int quiet = 0; quiet < 50 && rc != PION_FFMPEG_E_FEED_TIMEOUT; quiet += rc == LATER) { // for the rest of a packet it waits
        rc = hear(&l, PLENTY, 0);
        CHECK(rc == 1 || rc == LATER || rc == PION_FFMPEG_E_FEED_TIMEOUT);
        sleep_us(rc == LATER ? 200 : 0);
    }
    while ((rc = hear(&l, PLENTY, 1)) == 1) {
    }
    EQ(rc, PION_FFMPEG_E_FEED_TIMEOUT);
    CHECK(l.x.at[1] > 10 && next_picture(&l.x, 0) == 1);
    EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    parts_gone(&g, t);
    free(data);
    CHECK(later > 0);
}

#if !WITH_TSAN
// Sound goes on while a picture waits for room, and is all there when the device that decodes the pictures fails.
static void test_sound_device(void) {
    static given_t film;
    char path[512];
    make(at(path, "device.mkv"), FILM("yuv420p"), 0);
    learn_film(open_surfaces(path, NULL, 0, 1), &film);
    for (int several = 0; several < 2; several++) {
        if (!has_threads(several)) {
            continue;
        }
        listener_t l = listener(open_surfaces(path, NULL, 1, several ? THREADS : 1), &film);
        int64_t s = next_picture(&l.x, 1);
        for (int i = 0; s > 1; i++) {
            int64_t next = next_picture(&l.x, 1);
            if (next == 0) {
                break;
            }
            EQ(next, PION_FFMPEG_E_SURFACES_HELD);
            for (int64_t k = i == 0 ? 5 : i == 20 ? MOST : 2, rc = 1; k > 0 && rc == 1; k--) {
                rc = hear(&l, PLENTY, 0);
                CHECK(rc == 0 || rc == 1);
            }
            EQ(next_picture(&l.x, 1), PION_FFMPEG_E_SURFACES_HELD);
            close_surface(l.x.h, s, 0);
            s = next_picture(&l.x, 1);
        }
        CHECK(s > 1);
        close_surface(l.x.h, s, 0);
        is_all(&l);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
        // All that waited is of no use somewhere else.
        l = listener(open_surfaces(path, NULL, 1, several ? THREADS : 1), &film);
        s = next_picture(&l.x, 1);
        EQ(next_picture(&l.x, 1), PION_FFMPEG_E_SURFACES_HELD);
        while (hear(&l, PLENTY, 0) == 1) {
        }
        EQ(pion_ffmpeg_reader_seek(l.x.h, 1070000), 0);
        l.x.at[0] = first_behind(&film, 0, 1070000);
        l.x.at[1] = first_behind(&film, 1, 1070000);
        EQ(hear(&l, PLENTY, 0), 1);
        close_surface(l.x.h, s, 0);
        by_turns(&l, 3, 3);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    }
    for (int i = 0; i < 2 * FRAMES; i++) {
        int by_packet = i % 2, at_ = i / 2;
        if (!takes_place(i, by_packet)) {
            continue;
        }
        listener_t l = listener(open_surfaces(path, NULL, 0, by_packet ? THREADS : 1), &film);
        pion_ffmpeg_test_device_fails(by_packet ? -1 : at_, by_packet ? at_ : -1, 0);
        by_turns(&l, (uint32_t)i, -1);
        is_all(&l);
        extern int pion_ffmpeg_test_has_device(int64_t h);
        EQ(pion_ffmpeg_test_has_device(l.x.h), 0);
        pion_ffmpeg_test_device_fails(-1, -1, 0);
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
    }
    CHECK(unlink(path) == 0);
}

// Input that breaks off or is damaged ends or fails as for `reader_next`, whoever asks first; never a crash or an endless loop.
static void test_sound_damage(void) {
    static given_t film;
    char path[512];
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, [PION_FFMPEG_RCFG_THREADS] = 1}, len = 0;
    static const char *const FILMS[] = {"a.mkv", "b.mp4", "c.ts"};
    for (int i = 0; i < 9; i++) {
        if (!takes(ASAN, i, 3)) {
            continue;
        }
        uint8_t *data = slurp(at(path, FILMS[i % 3]), &len);
        int64_t some = len * (2 + i / 3) / 5, h = pion_ffmpeg_reader_open_bytes(data, some, cfg);
        if (h > 0) { // the index of the MP4 is at its end
            int64_t end = learn_rest(h, &film), rc = 0;
            EQ(pion_ffmpeg_reader_close(h), 0);
            listener_t l = listener(pion_ffmpeg_reader_open_bytes(data, some, cfg), &film);
            while ((rc = hear(&l, PLENTY, i / 3 % 2)) == 1) {
            }
            CHECK(rc == 0 || rc == end);
            EQ(l.x.at[1], film.n[1]);
            while ((rc = next_picture(&l.x, 0)) > 0) {
            }
            EQ(rc, end);
            EQ(l.x.at[0], film.n[0]);
            EQ(pion_ffmpeg_reader_close(l.x.h), 0);
        } else {
            EQ(i % 3, 1);
        }
        free(data);
    }
    // Without pictures there is no other call on which to report a file that breaks off.
    uint8_t *half = slurp(at(path, "a.mkv"), &len);
    cfg[0] = 0;
    int64_t only = pion_ffmpeg_reader_open_bytes(half, len / 2, cfg), info[9], got;
    uint8_t *pcm = NULL;
    CHECK(only > 0);
    while ((got = pion_ffmpeg_reader_next_sound(only, PLENTY, 1, &pcm, info)) > 0) {
        pion_ffmpeg_free(pcm);
    }
    EQ(got, PION_FFMPEG_E_INPUT_CUT);
    EQ(pion_ffmpeg_reader_close(only), 0);
    free(half);
    cfg[0] = 1;
    uint8_t *src[3] = {NULL};
    int64_t slen[3] = {0}, max_len = 0;
    for (int f = 0; f < 3; f++) {
        src[f] = slurp(at(path, FILMS[f]), &slen[f]);
        max_len = FFMAX(max_len, slen[f]);
    }
    uint8_t *buf = malloc((size_t)max_len);
    CHECK(buf != NULL);
    uint32_t seed = 7;
    for (int round = 0; round < 48; round++) {
        len = slen[round % 3];
        memcpy(buf, src[round % 3], (size_t)len);
        for (int i = 0; i < 1 + round; i++) {
            seed = seed * 1103515245u + 12345u;
            buf[(seed >> 8) % (uint32_t)len] = (uint8_t)(seed >> 3);
        }
        int64_t h = takes(ASAN, round, 4) ? pion_ffmpeg_reader_open_bytes(buf, len, cfg) : 0, info[9], n = 0;
        uint8_t *out = NULL;
        // Damage to the header can leave a reader with pictures alone. Check what was selected before reading.
        int64_t selected[4];
        char format[PION_FFMPEG_NAME_CAP];
        CHECK(h <= 0 || pion_ffmpeg_reader_info(h, selected, format) > 0);
        for (int i = 0, errors = 0; h > 0 && i < 3000 && errors < 50; i++) {
            seed = seed * 1103515245u + 12345u;
            int sound = (seed >> 16) % 50 < 40, wait = seed >> 24 & 1;
            out = &(uint8_t){0};
            n = sound ? pion_ffmpeg_reader_next_sound(h, wait ? 20000 : PLENTY, wait, &out, info) : pion_ffmpeg_reader_next(h, &out, info);
            CHECK((n > 0) == (out != NULL));
            errors += n < 0;
            pion_ffmpeg_free(out);
            if (n == 0 && !sound) {
                EQ(pion_ffmpeg_reader_next_sound(h, 1, 1, &out, info), selected[3] < 0 ? PION_FFMPEG_E_NO_STREAM : 0);
                CHECK(out == NULL);
                EQ(info[0], 0);
                break;
            }
        }
        CHECK(h <= 0 || pion_ffmpeg_reader_close(h) == 0);
    }
    free(buf);
    for (int f = 0; f < 3; f++) {
        free(src[f]);
    }
}

static void test_sound_refusals(void) {
    char path[512];
    int64_t info[9], h = reader(at(path, "b.mp4"), 1, 1);
    uint8_t *out = NULL;
    CHECK(h > 0);
    EQ(pion_ffmpeg_reader_next_sound(h, 0, 0, &out, info), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_next_sound(h, -1, 1, &out, info), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_next_sound(h, PLENTY, 0, NULL, info), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_next_sound(h, PLENTY, 0, &out, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(h), 0);
    EQ(pion_ffmpeg_reader_next_sound(h, PLENTY, 0, &out, info), PION_FFMPEG_E_BAD_HANDLE);
    CHECK(out == NULL);
    h = reader(path, 1, 0);
    EQ(pion_ffmpeg_reader_next_sound(h, PLENTY, 0, &out, info), PION_FFMPEG_E_NO_STREAM);
    EQ(info[0], 0);
    CHECK(pion_ffmpeg_reader_next(h, &out, info) > 0);
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_reader_close(h), 0);
}
#endif // !WITH_TSAN

// One thread listens and another looks. Each sound comes to one of the two, and the pictures in their order.
typedef struct {
    int64_t h;
    const given_t *film;
    atomic_int came[MOST];
} shared_t;

static void it_came(shared_t *s, const int64_t *info, uint32_t sum) {
    int i = 0;
    while (i < s->film->n[1] && s->film->is[1][i].at != info[1]) {
        i++;
    }
    is_in_film(s->film, i, info, sum);
    EQ(atomic_fetch_add(&s->came[i], 1), 0);
}

static void *listens(void *arg) {
    shared_t *s = arg;
    for (;;) {
        int64_t info[9];
        uint8_t *out = NULL;
        int64_t n = pion_ffmpeg_reader_next_sound(s->h, 40000, 0, &out, info);
        CHECK(n >= 0);
        if (n > 0) {
            it_came(s, info, sum_up(s->h, out, n, 0));
        } else if (info[0] == 0) {
            return NULL;
        }
    }
}

static void test_sound_threads(void) {
    static given_t film;
    static shared_t s;
    char path[512];
    learn_film(reader(at(path, "a.mkv"), 1, 1), &film);
    for (int round = 0; round < 6; round++) {
        if (!has_try(round)) {
            continue;
        }
        memset(&s, 0, sizeof(s));
        s.h = reader(path, 1, 1);
        s.film = &film;
        pthread_t t;
        CHECK(s.h > 0 && pthread_create(&t, NULL, listens, &s) == 0);
        int64_t n = 0, info[9];
        uint8_t *out = NULL;
        int pictures = 0;
        while ((n = pion_ffmpeg_reader_next(s.h, &out, info)) > 0) {
            uint32_t sum = sum_up(s.h, out, n, 0);
            if (info[0] == PION_FFMPEG_KIND_AUDIO) {
                it_came(&s, info, sum);
            } else {
                is_in_film(&film, pictures++, info, sum);
            }
        }
        EQ(n, 0);
        pthread_join(t, NULL);
        EQ(pictures, film.n[0]);
        for (int i = 0; i < film.n[1]; i++) {
            EQ(atomic_load(&s.came[i]), 1);
        }
        EQ(pion_ffmpeg_reader_close(s.h), 0);
    }
}
#endif
