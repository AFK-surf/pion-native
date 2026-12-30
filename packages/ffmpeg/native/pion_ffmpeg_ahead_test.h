// Films in which the sound does not lie beside its pictures: a part of pion_ffmpeg_test.c, included there once.
//
// In many a WMV it lies seconds before them, and other files have the two in turns. FFmpeg goes to a place by the pictures, and
// reads from there on: what is heard at that time has gone by then.

enum { AHEAD_FRAMES = 176 };   // 7.04 s, whose sound is a whole number of packets of PCM
enum { LONGEST_FRAMES = 440 }; // of all films here

static const struct {
    const char *name, *from; // the film, and one with the same streams as the writer makes it
    const char *codecs;
    int64_t codecs_len;
    const char *pictures, *sound; // their encoders
    int64_t ahead_us, turn_us;    // the sound lies so much before the pictures, or they come in turns of that length
    int64_t late_us;              // its decoder gives nothing for so much of a copy, whose first packet is the first that it gets
    int64_t rest_us;              // all sound from there on lies there, farther and farther ahead of its pictures. 0 = not so
} AHEAD[] = {
    {"ahead.asf", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0pcm_s16le\0"), "mpeg4", "pcm_s16le", 1500000, 0, 0, 0},
    {"ahead.mkv", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", 1500000, 0, 0, 0},
    {"ahead.ts", "from.mkv", NAMES("\0\0mpeg2video\0\0g=12\0" AAC), "mpeg2video", "aac", 1500000, 0, 0, 0},
    {"ahead.wmv", "from.wmv", NAMES("\0\0wmv2\0\0g=12\0wmav2\0"), "wmv2", "wmav2", 1500000, 0, 90000, 0},
    {"turns.mkv", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", 0, 3000000, 0, 0},
    {"early.mkv", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", 6000000, 0, 0, 0},
    {"ahead.nut", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", 1500000, 0, 0, 0},
    {"ahead.flv", "from.flv", NAMES("\0\0flv\0\0g=12\0" AAC), "flv", "aac", 1500000, 0, 0, 0},
    {"turns.nut", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", 0, 3000000, 0, 0},
    {"ahead.avi", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0mp2\0"), "mpeg4", "mp2", 1500000, 0, 0, 0},
    {"turns.mp4", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", 0, 3000000, 0, 0},
    {"later.mkv", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", 0, 0, 0, 1600000}, // more than what FFmpeg reads when it opens the file
    {"beside.mkv", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", 0, 0, 0, 0}, // as usual
    {"beside.flv", "from.flv", NAMES("\0\0flv\0\0g=12\0" AAC), "flv", "aac", 0, 0, 0, 0},
};
enum { AHEAD_ALL = sizeof(AHEAD) / sizeof(AHEAD[0]), AHEAD_FILMS = AHEAD_ALL - 2 };

typedef struct {
    AVPacket *pkt;
    int64_t place;
    int n;
} laid_t;

static int by_place(const void *a, const void *b) {
    const laid_t *x = a, *y = b;
    return x->place != y->place ? (x->place > y->place) - (x->place < y->place) : x->n - y->n;
}

typedef struct { // a stream of a film that `lay_film` makes
    int sound;                         // the sound of the other one, or else its pictures
    int64_t ahead_us;                  // it lies in the file so much before its time
    int64_t gone_us, back_us, over_us; // it has nothing between the first two, nor from the third on (0: it ends with the film)
    int64_t heap_us, heaped_us;        // what it has between these two lies all together where the first is
} placed_t;

// Whether this build can make a film of that name with these encoders.
static int can_lay(const char *name, const char *pictures, const char *sound) {
    int can = av_guess_format(NULL, name, NULL) != NULL && avcodec_find_encoder_by_name(pictures) != NULL && avcodec_find_encoder_by_name(sound) != NULL;
    if (!can) {
        printf("skipped: %s, not in this build\n", name);
    }
    return can;
}

// Makes the film `path` of `from`, which has pictures and one sound (deleted unless `keep_from`). With `turn_us` its
// streams come in turns of that length.
static void lay_film_keep(const char *from, const char *path, const placed_t *streams, int n_streams, int64_t turn_us, int keep_from) {
    enum { MOST = 2000 };
    static laid_t all[MOST];
    AVFormatContext *in = NULL, *out = NULL;
    AVDictionary *options = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, from, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0 && in->nb_streams == 2);
    int heard = in->streams[0]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO ? 0 : 1, n = 0;
    CHECK(avformat_alloc_output_context2(&out, NULL, NULL, path) >= 0);
    for (int k = 0; k < n_streams; k++) {
        const AVStream *of = in->streams[streams[k].sound ? heard : 1 - heard];
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, of->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = streams[k].sound ? of->time_base : (AVRational){1, FPS}; // AVI counts pictures
    }
    while (av_read_frame(in, pkt) >= 0) {
        int sound = pkt->stream_index == heard;
        pkt->time_base = in->streams[pkt->stream_index]->time_base;
        pkt->dts = pkt->pts; // no picture refers to a later one
        pkt->pos = -1;
        int64_t due = av_rescale_q(pkt->pts, pkt->time_base, (AVRational){1, 1000000});
        for (int k = 0; k < n_streams; k++) {
            const placed_t *to = &streams[k];
            if (to->sound != sound || (due >= to->gone_us && due < to->back_us) || (to->over_us > 0 && due >= to->over_us)) {
                continue;
            }
            CHECK(n < MOST);
            int64_t place = due > to->heap_us && due < to->heaped_us ? to->heap_us : due - to->ahead_us;
            all[n] = (laid_t){av_packet_clone(pkt), turn_us > 0 ? due / turn_us * 2 + !sound : place, n};
            CHECK(all[n].pkt != NULL);
            all[n++].pkt->stream_index = k;
        }
        if (sound && av_dict_count(options) == 0 && strcmp(out->oformat->name, "asf") == 0) {
            // FFmpeg's ASF is made of packets of one size, and it writes sound that is ahead only where that fills them.
            CHECK(av_dict_set_int(&options, "packet_size", (pkt->size > 4000 ? pkt->size / 2 : pkt->size) + 26, 0) >= 0);
        }
        av_packet_unref(pkt);
    }
    if (strcmp(out->oformat->name, "flv") == 0 && streams[n_streams - 1].ahead_us > 0) {
        CHECK(av_dict_set(&options, "flvflags", "add_keyframe_index", 0) >= 0); // of the pictures, which FFmpeg takes for the sound as well
    }
    qsort(all, (size_t)n, sizeof(all[0]), by_place);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &options) >= 0);
    EQ(av_dict_count(options), 0);
    for (int k = 0; k < n; k++) {
        av_packet_rescale_ts(all[k].pkt, all[k].pkt->time_base, out->streams[all[k].pkt->stream_index]->time_base);
        CHECK(av_write_frame(out, all[k].pkt) >= 0);
        av_packet_free(&all[k].pkt);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    av_dict_free(&options);
    if (!keep_from) {
        EQ(remove(from), 0);
    }
}

#if !WITH_TSAN
static void lay_film(const char *from, const char *path, const placed_t *streams, int n_streams, int64_t turn_us) {
    lay_film_keep(from, path, streams, n_streams, turn_us, 0);
}
#endif

enum { PAUSES_US = 2500000, GOES_ON_US = 4000000, STOPS_US = 5500000 };

// Makes the film `i`, whose sound may pause and then be over before the pictures are. When `cached` is non-NULL,
// reuses it for the common `mpeg4` + `aac` `from.mkv` source instead of re-encoding it each time. 0: this build cannot.
static int lay_ahead(int i, int pauses, char path[512], const char *cached) {
    char from[512];
    if (!can_lay(AHEAD[i].name, AHEAD[i].pictures, AHEAD[i].sound)) {
        return 0;
    }
    placed_t streams[] = {{0}, {.sound = 1, .ahead_us = AHEAD[i].ahead_us, .heap_us = AHEAD[i].rest_us, .heaped_us = AHEAD[i].rest_us > 0 ? 99000000 : 0}};
    if (pauses) {
        streams[1].gone_us = PAUSES_US;
        streams[1].back_us = GOES_ON_US;
        streams[1].over_us = STOPS_US;
    }
    int reuse = cached != NULL && strcmp(AHEAD[i].from, "from.mkv") == 0 && strcmp(AHEAD[i].pictures, "mpeg4") == 0 && strcmp(AHEAD[i].sound, "aac") == 0;
    if (!reuse) {
        make_frames_wh(at(from, AHEAD[i].from), AHEAD[i].codecs, AHEAD[i].codecs_len, 1000000, AHEAD_FRAMES, 16, 16);
    }
    lay_film_keep(reuse ? cached : from, at(path, AHEAD[i].name), streams, 2, AHEAD[i].turn_us, reuse);
    return 1;
}

typedef struct {
    int64_t sound, over; // the sound is there from then until then, without a hole. -1 = there is none
    int shown;
    int64_t times[LONGEST_FRAMES]; // of the pictures
    uint64_t sums[LONGEST_FRAMES];
} rest_t;

// All that a reader still gives.
static void read_rest(int64_t r, rest_t *g) {
    int64_t info[15], n = 0;
    uint8_t *out = NULL;
    *g = (rest_t){.sound = -1, .over = -1};
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
            CHECK(g->shown < LONGEST_FRAMES);
            g->times[g->shown] = info[1];
            g->sums[g->shown++] = sum_of(out, (int)n);
        } else {
            CHECK(g->sound < 0 || llabs(info[1] - g->over) <= 2000);
            g->sound = g->sound < 0 ? info[1] : g->sound;
            g->over = info[1] + info[2];
        }
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
}

static void read_whole_file(const char *path, rest_t *g) {
    int64_t r = reader(path, 1, 1);
    CHECK(r > 0);
    read_rest(r, g);
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(remove(path), 0);
}

#if !WITH_TSAN
// When the sound begins that is read from `from_us` on, one by one: frames or packets, of all streams or of one. -1: it has none
static int64_t first_sound(const char *path, int frames, int stream, int64_t from_us) {
    int64_t info[11], at = -1;
    char names[5 * PION_FFMPEG_NAME_CAP];
    int64_t h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, frames, stream, from_us, PION_FFMPEG_UNKNOWN, 1);
    CHECK(h > 0);
    while (at < 0 && (frames ? pion_ffmpeg_inspect_next_frame(h, info, names) : pion_ffmpeg_inspect_next_packet(h, info)) == 1) {
        at = info[1] == PION_FFMPEG_KIND_AUDIO ? info[2] : at;
    }
    EQ(pion_ffmpeg_inspect_close(h), 0);
    return at;
}

// Behind a seek there is the same as when the film is read once, read with its pictures or without them: nothing of the sound is
// missing but what the first packet has, at most. Behind the first place all of it has gone by, to the end of the film.
static void test_sound_ahead(void) {
    static const int64_t to[] = {6200000, 1000000, 3300000, 5200000};
    static rest_t all, got;
    char path[512], cut[512], cached[512];
    int has_cached = 0;
    at(cached, "from-aac.mkv");
    for (int i = 0; i < AHEAD_FILMS; i++) {
        if (i != 3 && i != 9 && !takes(PLAIN, i, 5)) {
            continue;
        }
        if (!has_cached && strcmp(AHEAD[i].from, "from.mkv") == 0 && strcmp(AHEAD[i].pictures, "mpeg4") == 0 && strcmp(AHEAD[i].sound, "aac") == 0 &&
            can_lay(AHEAD[i].name, AHEAD[i].pictures, AHEAD[i].sound)) {
            make_frames_wh(cached, AHEAD[i].codecs, AHEAD[i].codecs_len, 1000000, AHEAD_FRAMES, 16, 16);
            has_cached = 1;
        }
        if (!lay_ahead(i, 0, path, has_cached ? cached : NULL)) {
            continue;
        }
        int64_t with = film(path, 1, 0), without = film(path, 0, 0);
        read_rest(with, &all);
        CHECK(all.shown == AHEAD_FRAMES && all.sound >= 0 && all.sound < 100000 && all.over > 7000000);
        EQ(pion_ffmpeg_reader_close(with), 0);
        with = film(path, 1, 0); // one that knows no more of the film than its beginning, and goes on before it has read anything
        EQ(pion_ffmpeg_reader_seek(with, 5900000), 0);
        EQ(pion_ffmpeg_reader_seek(without, 5900000), 0);
        for (size_t k = 0; k < sizeof(to) / sizeof(to[0]); k++) {
            if (!has_all(PLAIN) && k >= 2) {
                continue;
            }
            int first = 0;
            while (all.times[first + 1] <= to[k]) {
                first++;
            }
            for (int pictures = 0; pictures < 2; pictures++) {
                EQ(pion_ffmpeg_reader_seek(pictures ? with : without, to[k]), 0);
                read_rest(pictures ? with : without, &got);
                if (got.sound < 0 || got.sound > to[k] + 25000 || llabs(got.over - all.over) > 2000) {
                    printf("%s to %lld us, pictures %d: sound from %lld to %lld, of %lld\n", AHEAD[i].name, (long long)to[k], pictures, (long long)got.sound,
                           (long long)got.over, (long long)all.over);
                    CHECK(0);
                }
                EQ(got.shown, pictures ? AHEAD_FRAMES - first : 0);
                CHECK(memcmp(got.times, all.times + first, (size_t)got.shown * sizeof(got.times[0])) == 0);
                CHECK(memcmp(got.sums, all.sums + first, (size_t)got.shown * sizeof(got.sums[0])) == 0);
            }
        }
        EQ(pion_ffmpeg_reader_close(with), 0);
        EQ(pion_ffmpeg_reader_close(without), 0);

        // So it is with single frames of all streams, and with frames and packets of the sound alone, whichever stream that is. There
        // the decoder of 8.1 and 9.0 cuts the packet that lies across this place, and what is left of it may begin a hair earlier.
        int64_t frame = first_sound(path, 1, -1, 5900000), alone = FFMAX(first_sound(path, 1, 0, 5900000), first_sound(path, 1, 1, 5900000));
        int64_t packet = FFMAX(first_sound(path, 0, 0, 5900000), first_sound(path, 0, 1, 5900000));
        if (frame < 5900000 || frame > 5950000 || alone < 5900000 || alone > frame || alone < frame - 2000 || packet < 0 || packet > 5925000) {
            printf("%s from 5900000 us: frames from %lld, of the sound alone from %lld, its packets from %lld\n", AHEAD[i].name, (long long)frame,
                   (long long)alone, (long long)packet);
            CHECK(0);
        }

        // A piece out of the middle, copied: its sound is there from its first picture until its last.
        int64_t actual = 0, h = remuxer(at(cut, strcmp(AHEAD[i].from, "from.mkv") == 0 ? "cut.mkv" : AHEAD[i].from), PION_FFMPEG_COPY_ALL);
        EQ(add(h, path, 2000000, 5300000, &actual), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        read_whole_file(cut, &got);
        CHECK(got.shown > 3 * FPS && actual <= 2000000);
        if (got.sound < 0 || got.sound > got.times[0] + AHEAD[i].late_us + 25000 || got.over < got.times[got.shown - 1]) {
            printf("%s cut at %lld us: sound from %lld to %lld, pictures from %lld to %lld\n", AHEAD[i].name, (long long)actual, (long long)got.sound,
                   (long long)got.over, (long long)got.times[0], (long long)got.times[got.shown - 1]);
            CHECK(0);
        }
        EQ(remove(path), 0);
    }
    if (has_cached) {
        EQ(remove(cached), 0);
    }
}

#endif // !WITH_TSAN

#if defined(PION_FFMPEG_TESTING)
int pion_ffmpeg_test_seeks(void);
int pion_ffmpeg_test_read(void);
int64_t pion_ffmpeg_test_sent(int64_t h);
int pion_ffmpeg_test_in_order(int64_t h);
int pion_ffmpeg_test_edit_flushes(int64_t h);
void pion_ffmpeg_test_look_bytes(int64_t n);
#define SEEKS()         pion_ffmpeg_test_seeks()
#define READ()          pion_ffmpeg_test_read()
#define SENT(r)         pion_ffmpeg_test_sent(r)
#define IN_ORDER(r)     pion_ffmpeg_test_in_order(r)
#define EDIT_FLUSHES(r) pion_ffmpeg_test_edit_flushes(r)
#define KEEP_SEEN(n)    pion_ffmpeg_test_look_bytes(n)
#else
#define SEEKS()         0
#define READ()          0
#define SENT(r)         ((void)(r), INT64_C(0))
#define IN_ORDER(r)     ((void)(r), -1)
#define EDIT_FLUSHES(r) ((void)(r), -1)
#define KEEP_SEEN(n)    (void)(n)
#endif

#if !WITH_TSAN
// Sound that pauses, or is over long before the pictures, does not come behind many a jump, and may yet lie before that place. In a
// film that has it beside its pictures it is looked for until that was in vain, and from there on a jump costs no more than any.
static void test_sound_pauses(void) {
    static const struct {
        int64_t to_us;
        int is_usual; // one seek does, where the sound lies beside its pictures
    } JUMPS[] = {{6500000, 0}, {6600000, 1}, {5000000, 1}, {6200000, 0}, {6800000, 1}, {2900000, 0}, {3300000, 1}, {2000000, 1}, {5700000, 1}, {5400000, 1}, {3900000, 0}};
    char path[512], cached[512];
    int has_cached = 0;
    at(cached, "from-aac.mkv");
    for (int i = 0; i < AHEAD_ALL; i++) {
        if (!takes(PLAIN, i, 5) || strcmp(AHEAD[i].sound, "aac") != 0) {
            continue;
        }
        if (!has_cached && strcmp(AHEAD[i].from, "from.mkv") == 0 && strcmp(AHEAD[i].pictures, "mpeg4") == 0 &&
            can_lay(AHEAD[i].name, AHEAD[i].pictures, AHEAD[i].sound)) {
            make_frames(cached, AHEAD[i].codecs, AHEAD[i].codecs_len, 1000000, AHEAD_FRAMES);
            has_cached = 1;
        }
        if (!lay_ahead(i, 1, path, has_cached ? cached : NULL)) {
            continue;
        }
        int64_t r = film(path, 1, 0), info[15], n = 0;
        uint8_t *out = NULL;
        for (size_t k = 0; k < sizeof(JUMPS) / sizeof(JUMPS[0]); k++) {
            if (!has_all(PLAIN) && i < AHEAD_FILMS && i != 1 && JUMPS[k].is_usual && k != 7) {
                continue; // plain/standalone runs all jumps; ASan keeps all pause/stop edges + before-pause
            }
            int before = SEEKS();
            const int64_t to = JUMPS[k].to_us;
            EQ(pion_ffmpeg_reader_seek(r, to), 0);
            int seeks = SEEKS() - before;
            int64_t due = FFMAX(PAUSES_US - to, 0) + STOPS_US - av_clip64(to, GOES_ON_US, STOPS_US), heard = 0;
            while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
                heard += info[0] == PION_FFMPEG_KIND_AUDIO ? info[2] : 0;
                pion_ffmpeg_free(out);
            }
            EQ(n, 0);
            if (heard < due - 25000 || heard > due + 70000 || (JUMPS[k].is_usual && i >= AHEAD_FILMS && seeks > 1)) {
                printf("%s to %lld us: %lld us of sound, of %lld, with %d seeks\n", AHEAD[i].name, (long long)to, (long long)heard, (long long)due, seeks);
                CHECK(0);
            }
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(remove(path), 0);
    }
    if (has_cached) {
        EQ(remove(cached), 0);
    }
}

// How far ahead a file has its sound may change on the way, and what was looked for in vain behind one jump may lie there behind
// the next: before that time, or where some of it comes.
static void test_sound_sought_again(void) {
    static const struct {
        int frames;
        placed_t sound;
        struct {
            int64_t to_us, from_us, over_us; // what is heard there. -1 = nothing
        } jumps[2];
    } FILMS[] = {
        {AHEAD_FRAMES, {.sound = 1, .heap_us = 1000000, .heaped_us = 2500000, .over_us = 2500000}, {{6900000, -1, -1}, {2000000, 2000000, 2500000}}},
        {AHEAD_FRAMES,
         {.sound = 1, .gone_us = 2000000, .back_us = 4000000, .heap_us = 4000000, .heaped_us = 5000000},
         {{2500000, 4000000, 7040000}, {4900000, 4900000, 7040000}}},
        // Nobody looks so far back from the first place that it is met there, or seen how far ahead it lies:
        {LONGEST_FRAMES, {.sound = 1, .heap_us = 5000000, .heaped_us = 7000000, .over_us = 7000000}, {{17400000, -1, -1}, {6000000, 6000000, 7000000}}},
    };
    static rest_t got;
    char from[512], path[512], cached[512];
    int has_cached = 0;
    at(cached, "from-again.mkv");
    for (int i = 0; i < 3; i++) {
        if (!takes(PLAIN, i + 1, 2)) {
            continue;
        }
        if (FILMS[i].frames == AHEAD_FRAMES) {
            if (!has_cached) {
                make_frames_wh(cached, NAMES("\0\0mpeg4\0\0g=12\0" AAC), 1000000, AHEAD_FRAMES, 16, 16);
                has_cached = 1;
            }
            lay_film_keep(cached, at(path, "heap.mkv"), (const placed_t[]){{0}, FILMS[i].sound}, 2, 0, 1);
        } else {
            make_frames_wh(at(from, "from.mkv"), NAMES("\0\0mpeg4\0\0g=12\0" AAC), 1000000, FILMS[i].frames, 16, 16);
            lay_film(from, at(path, "heap.mkv"), (const placed_t[]){{0}, FILMS[i].sound}, 2, 0);
        }
        int64_t r = film(path, 1, 0), info[15];
        uint8_t *out = NULL;
        for (int n = 0; n < 6; n++) { // the sound lies beside its pictures there
            CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
            pion_ffmpeg_free(out);
        }
        for (int k = 0; k < 2; k++) {
            int64_t from_us = FILMS[i].jumps[k].from_us, over_us = FILMS[i].jumps[k].over_us;
            EQ(pion_ffmpeg_reader_seek(r, FILMS[i].jumps[k].to_us), 0);
            read_rest(r, &got);
            if (got.sound < from_us - 25000 || got.sound > from_us + 45000 || llabs(got.over - over_us) > 50000) { // it begins with a packet
                printf("film %d to %lld us: sound from %lld to %lld\n", i, (long long)FILMS[i].jumps[k].to_us, (long long)got.sound, (long long)got.over);
                CHECK(0);
            }
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(remove(path), 0);
    }
    if (has_cached) {
        EQ(remove(cached), 0);
    }
}

typedef struct { // a sound: when its first piece begins and its last one (-1: it has none), and the longest way from one to the next
    int64_t first, last, step;
} pieces_t;

enum { BY_SEEK, BY_FRAMES, BY_PACKETS };

// Who goes backwards behind the end of a sound, or forwards to its beginning, comes each time to a new place where there is none.
// It is looked for a few times and then no more, and where it is, it is given as ever. A film that has it far ahead of the pictures
// is always looked at, but then at once as far back as that may be, never step by step.
static void test_sound_sought_no_more(void) {
    static const struct {
        placed_t sound;
        int64_t first_us, step_us; // six jumps to where none is, ...
        int most;                  // ... which may take so many seeks in the end, ...
        int64_t last_us, over_us;  // ... and one to where it is, until then
    } FILMS[] = {
        {{.sound = 1, .over_us = 1000000}, 6500000, -500000, 1, 500000, 1000000},
        {{.sound = 1, .gone_us = -1000000, .back_us = 4000000}, 500000, 500000, 1, 5000000, 7040000},
        {{.sound = 1, .over_us = 1000000, .ahead_us = 1500000}, 6500000, -500000, 2, 500000, 1000000}, // not counted: to the first byte
    };
    static rest_t got;
    char from[512], path[512];
    make_frames_wh(at(from, "from.mkv"), NAMES("\0\0mpeg4\0\0g=12\0" AAC), 1000000, AHEAD_FRAMES, 16, 16);
    for (int i = 0; i < 3; i++) {
        lay_film_keep(from, at(path, "none.mkv"), (const placed_t[]){{0}, FILMS[i].sound}, 2, 0, 1);
        int64_t r = film(path, 1, 0);
        for (int n = 0; n < 6; n++) {
            int before = SEEKS();
            EQ(pion_ffmpeg_reader_seek(r, FILMS[i].first_us + n * FILMS[i].step_us), 0);
            int seeks = SEEKS() - before;
            if (n >= 3 && seeks > FILMS[i].most) {
                printf("film %d, jump %d: %d seeks\n", i, n, seeks);
                CHECK(0);
            }
        }
        EQ(pion_ffmpeg_reader_seek(r, FILMS[i].last_us), 0);
        read_rest(r, &got);
        if (llabs(got.sound - FILMS[i].last_us) > 45000 || llabs(got.over - FILMS[i].over_us) > 50000) {
            printf("film %d: sound from %lld to %lld\n", i, (long long)got.sound, (long long)got.over);
            CHECK(0);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(remove(path), 0);
    }
    EQ(remove(from), 0);
}

// What a file has of its `n_sounds` streams of sound, of which `lead` is the first, from `from_us` on: by the reader of all of them,
// which has read something elsewhere before, or one by one.
static void read_sounds(const char *path, int by, int lead, int n_sounds, int64_t from_us, pieces_t got[3]) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS + 3] = {0, 1, 0, 0, 0, 0, 1, [PION_FFMPEG_RCFG_TRACKS] = n_sounds, [PION_FFMPEG_RCFG_CELLS] = lead, lead + 1, lead + 2};
    int64_t info[15], n = 0, size = (int64_t)strlen(path);
    int64_t h = by == BY_SEEK ? pion_ffmpeg_reader_open(path, size, cfg)
                              : pion_ffmpeg_inspect_open(path, size, NULL, 0, by == BY_FRAMES, -1, from_us, PION_FFMPEG_UNKNOWN, 1);
    char names[5 * PION_FFMPEG_NAME_CAP];
    uint8_t *out = NULL;
    CHECK(h > 0);
    for (int k = 0; by == BY_SEEK && from_us > 0 && k < 6; k++) {
        CHECK(pion_ffmpeg_reader_next(h, &out, info) > 0);
        pion_ffmpeg_free(out);
    }
    EQ(by == BY_SEEK ? pion_ffmpeg_reader_seek(h, from_us) : 0, 0);
    for (int k = 0; k < 3; k++) {
        got[k] = (pieces_t){-1, -1, 0};
    }
    while ((n = by == BY_SEEK     ? pion_ffmpeg_reader_next(h, &out, info)
                : by == BY_FRAMES ? pion_ffmpeg_inspect_next_frame(h, info, names)
                                  : pion_ffmpeg_inspect_next_packet(h, info)) > 0) {
        int64_t kind = info[by != BY_SEEK], begins = info[by == BY_SEEK ? 1 : 2], k = info[by == BY_SEEK ? 8 : 0];
        if (by == BY_SEEK) {
            pion_ffmpeg_free(out);
        }
        if (kind == PION_FFMPEG_KIND_AUDIO && begins != PION_FFMPEG_UNKNOWN) {
            CHECK(k >= 0 && k < 3);
            got[k].step = got[k].first < 0 ? 0 : FFMAX(got[k].step, begins - got[k].last);
            got[k].first = got[k].first < 0 ? begins : got[k].first;
            got[k].last = begins;
        }
    }
    EQ(n, 0);
    EQ(by == BY_SEEK ? pion_ffmpeg_reader_close(h) : pion_ffmpeg_inspect_close(h), 0);
}

// Without pictures FFmpeg goes by the first sound, as if the others lay beside it, and where that one is over by its last
// packet, wherever the file has that. Nothing of any of them is missing all the same.
//
// Nor is it of one that begins only later, and lies by then before the place (`soon.ts`); nor of one that FFmpeg did not meet when
// it opened the file: it takes that one to be over with the others (`unmet.ts`). And one may be announced and have no packet
// (`none.mka`): there is no way by that, for which FFmpeg reads the whole file, so not at each jump.
static void test_sounds_apart(void) {
    static const struct {
        const char *name, *from, *codecs;
        int64_t codecs_len;
        const char *pictures, *sound;
        placed_t streams[3];
        int n_streams;
        int64_t piece_us; // so long is a packet of the sound, or a little less
        int frames;       // so long is the film; 0 = as long as the others
        int64_t to[4];    // from there on it is read; 0 = from the usual places
    } FILMS[] = {
        {"apart.mka", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", {{.sound = 1}, {.sound = 1, .ahead_us = 3500000}}, 2, 25000, 0, {0}},
        {"apart.ts", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", {{.sound = 1}, {.sound = 1, .ahead_us = 3500000}}, 2, 25000, 0, {0}},
        {"apart.nut", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", {{.sound = 1}, {.sound = 1, .ahead_us = 3500000}}, 2, 25000, 0, {0}},
        {"apart.wma", "from.wmv", NAMES("\0\0wmv2\0\0g=12\0wmav2\0"), "wmv2", "wmav2", {{.sound = 1}, {.sound = 1, .ahead_us = 3500000}}, 2, 50000, 0, {0}},
        {"over.ts", "from.mkv", NAMES("\0\0mpeg2video\0\0g=12\0" AAC), "mpeg2video", "aac", {{0}, {.sound = 1, .over_us = 2500000}, {.sound = 1}}, 3, 25000, 0, {0}},
        {"over.mkv", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", {{0}, {.sound = 1, .over_us = 2500000}, {.sound = 1, .ahead_us = 3500000}}, 3, 25000, 0, {0}},
        {"late.mkv", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", {{0}, {.sound = 1}, {.sound = 1, .ahead_us = 6000000, .gone_us = -1000000, .back_us = 7000000}}, 3, 25000, 300, {10800000, 11200000, 8000000, 900000}},
        {"soon.ts", "from.mkv", NAMES("\0\0mpeg2video\0\0g=12\0" AAC), "mpeg2video", "aac", {{0}, {.sound = 1}, {.sound = 1, .gone_us = -1000000, .back_us = 3000000, .heap_us = 1500000, .heaped_us = 5000000}}, 3, 25000, 0, {2000000, 900000, 2500000, 4000000}},
        {"unmet.ts", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", {{.sound = 1, .gone_us = -1000000, .back_us = 8000000, .heap_us = 8000000, .heaped_us = 99000000}, {.sound = 1, .over_us = 9000000}}, 2, 25000, 350, {12000000, 8500000, 13500000, 2000000}},
        {"none.mka", "from.mkv", NAMES("\0\0mpeg4\0\0g=12\0" AAC), "mpeg4", "aac", {{.sound = 1, .over_us = 2500000}, {.sound = 1, .gone_us = -1000000, .back_us = 99000000}}, 2, 25000, 0, {13500000, 2000000, 2400000, 900000}},
    };
    static const char *const ways[] = {"a seek", "frames", "packets", "a copy"};
    static const int64_t USUAL[] = {5000000, 2000000, 6000000, 900000};
    char from[512], path[512], cut[512], cached[512];
    int has_cached = 0;
    at(cached, "from-apart.mkv");
    for (int i = 0; i < (int)(sizeof(FILMS) / sizeof(FILMS[0])); i++) {
        const int64_t *to = FILMS[i].to[0] > 0 ? FILMS[i].to : USUAL;
        if ((i != 6 && i != 9 && !takes(PLAIN, i, 7)) || !can_lay(FILMS[i].name, FILMS[i].pictures, FILMS[i].sound)) {
            continue;
        }
        int reuse = FILMS[i].frames == 0 && strcmp(FILMS[i].from, "from.mkv") == 0 && strcmp(FILMS[i].pictures, "mpeg4") == 0 && strcmp(FILMS[i].sound, "aac") == 0;
        if (reuse) {
            if (!has_cached) {
                make_frames_wh(cached, FILMS[i].codecs, FILMS[i].codecs_len, 1000000, AHEAD_FRAMES, 16, 16);
                has_cached = 1;
            }
            lay_film_keep(cached, at(path, FILMS[i].name), FILMS[i].streams, FILMS[i].n_streams, 0, 1);
        } else {
            make_frames_wh(at(from, FILMS[i].from), FILMS[i].codecs, FILMS[i].codecs_len, 1000000, FILMS[i].frames > 0 ? FILMS[i].frames : AHEAD_FRAMES, 16, 16);
            lay_film(from, at(path, FILMS[i].name), FILMS[i].streams, FILMS[i].n_streams, 0);
        }
        int pictures = FILMS[i].n_streams - 2;
        pieces_t all[3], got[3];
        read_sounds(path, BY_SEEK, pictures, 2, 0, all);
        for (int k = 0; k < 16; k++) {
            if (!takes(PLAIN, i * 16 + k, 5)) {
                continue;
            }
            int64_t place = to[k / 4], from_us = place, actual = 0;
            int by = k % 4, lacks = 0;
            for (int s = pictures; s < pictures + 2; s++) {
                lacks |= all[s].last < place || all[s].first >= place + 1000000;
            }
            if (by == BY_PACKETS && pictures) {
                continue; // those of all streams begin with a keyframe
            }
            if (by > BY_PACKETS && (lacks || FILMS[i].frames > 0)) {
                continue; // a copy is refused that lacks one of its streams, or has one of which FFmpeg knows nothing yet
            }
            if (by > BY_PACKETS) {
                int64_t h = remuxer(at(cut, strcmp(FILMS[i].from, "from.mkv") == 0 ? "cut.mka" : "cut.wma"), PION_FFMPEG_COPY_AUDIO);
                EQ(add(h, path, place, place + 1000000, &actual), 0);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
                from_us = 0;
            }
            read_sounds(by > BY_PACKETS ? cut : path, by > BY_PACKETS ? BY_PACKETS : by, by > BY_PACKETS ? 0 : pictures, 2, from_us, got);
            for (int s = pictures; s < pictures + 2; s++) {
                const pieces_t *of = &got[by > BY_PACKETS ? s - pictures : s];
                int64_t last = by > BY_PACKETS ? FFMIN(1000000, all[s].last - place) : all[s].last;
                int64_t first = FFMAX(from_us, by > BY_PACKETS ? all[s].first - place : all[s].first);
                if (all[s].last < place) {
                    continue; // it was over by then
                }
                if (of->first < 0 || of->first > first + FILMS[i].piece_us || of->step > FILMS[i].piece_us || of->last < last - 2 * FILMS[i].piece_us) {
                    printf("%s, %s to %lld us: the sound %d from %lld to %lld, of %lld, at most %lld apart\n", FILMS[i].name, ways[by], (long long)place, s,
                           (long long)of->first, (long long)of->last, (long long)last, (long long)of->step);
                    CHECK(0);
                }
            }
            EQ(by > BY_PACKETS ? remove(cut) : 0, 0);
        }
        if (all[pictures + 1].first < 0) {
            int64_t cfg[PION_FFMPEG_RCFG_CELLS + 2] = {0, 1, 0, 0, 0, 0, 1, [PION_FFMPEG_RCFG_TRACKS] = 2, [PION_FFMPEG_RCFG_CELLS] = pictures, pictures + 1};
            int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
            EQ(pion_ffmpeg_reader_seek(h, 13500000), 0);
            int seeks = SEEKS();
            EQ(pion_ffmpeg_reader_seek(h, 14000000), 0);
            CHECK(SEEKS() - seeks <= 1);
            EQ(pion_ffmpeg_reader_close(h), 0);
        }
        EQ(remove(path), 0);
    }
    if (has_cached) {
        EQ(remove(cached), 0);
    }
}

// Ogg has each sound in pages of up to a second. One that begins before a pause ends behind it, and there it lies in the file, behind
// what the others have for the time of the pause. FFmpeg goes past it to a place in the pause as long as it has not read it, and
// then right to it. So whoever looked for the third sound here, which is over by then, and goes back for the second one has to
// find another way than by the same time.
static void test_pause_in_page(void) {
    static const placed_t SOUNDS[] = {{.sound = 1, .gone_us = 3500000, .back_us = 6000000}, {.sound = 1, .over_us = 5500000}, {.sound = 1, .over_us = 1500000}};
    static const int64_t to[] = {4000000, 4900000};
    static const char *const ways[] = {"a seek", "frames", "packets"};
    char from[512], path[512];
    pieces_t got[3];
    if (!can_lay("pause.ogg", "mpeg4", "opus")) {
        return;
    }
    make_frames_wh(at(from, "from.mkv"), NAMES("\0\0mpeg4\0\0g=12\0opus\0strict=-2\nb=12000"), 1000000, AHEAD_FRAMES, 16, 16);
    lay_film(from, at(path, "pause.ogg"), SOUNDS, 3, 0);
    for (int k = 0; k < 6; k++) {
        read_sounds(path, k % 3, 0, 3, to[k / 3], got);
        if (got[1].first < 0 || got[1].first > to[k / 3] + 25000 || got[1].step > 25000 || got[1].last < 5450000) {
            printf("%s to %lld us: the sound from %lld to %lld, at most %lld apart\n", ways[k % 3], (long long)to[k / 3], (long long)got[1].first,
                   (long long)got[1].last, (long long)got[1].step);
            CHECK(0);
        }
    }
    EQ(remove(path), 0);
}

// Nor does FFmpeg know when the last page of a sound is due if that one comes first behind a jump: it gives it the time it was sent
// to. So whoever looked farther back for the second sound, which is over by then, and goes back by an earlier time than the first
// time gets the last of the third one with times that lie before the place, and leaves it out.
static void test_last_page(void) {
    static const placed_t SOUNDS[] = {{.sound = 1}, {.sound = 1, .over_us = 1500000}, {.sound = 1, .over_us = 5600000}};
    static const int64_t to[] = {4730000, 4860000, 4990000};
    char from[512], path[512];
    pieces_t got[3];
    if (!can_lay("last.ogg", "mpeg4", "vorbis")) {
        return;
    }
    make_frames_wh(at(from, "from.mkv"), NAMES("\0\0mpeg4\0\0g=12\0vorbis\0strict=-2\nflags=+qscale\nglobal_quality=118"), 1000000, AHEAD_FRAMES, 16, 16);
    lay_film(from, at(path, "last.ogg"), SOUNDS, 3, 0);
    for (int k = 0; k < 3; k++) {
        read_sounds(path, BY_SEEK, 0, 3, to[k], got);
        if (got[2].first < 0 || got[2].first > to[k] + 25000 || got[2].last - got[2].first < 500000) {
            printf("a seek to %lld us: the last of the sound from %lld to %lld\n", (long long)to[k], (long long)got[2].first, (long long)got[2].last);
            CHECK(0);
        }
    }
    EQ(remove(path), 0);
}

// Behind a jump FFmpeg does not know when the first page of FLAC in Ogg is due: it gives that the time that was asked for, and goes
// by such times later on. So nothing can be told from what comes, and whatever else is tried, or only read, leads that jump and the
// next ones to other places. Here each of them gives what FFmpeg alone gives for the same ones.
static void test_flac_in_ogg(void) {
    static const placed_t SOUNDS[] = {{.sound = 1}, {.sound = 1, .ahead_us = 1500000}};
    static const int64_t to[][4] = { // by a reader of its own each
        {5000000, 0, 2000000, 3500000}, {100000, 3000000, 6000000, 1400000}, {800000, 0, 900000, 2200000}, {1500000, 400000, 5000000, 4000000}};
    char from[512], path[512];
    if (!can_lay("flac.ogg", "mpeg4", "flac")) {
        return;
    }
    make_frames_wh(at(from, "from.mkv"), NAMES("\0\0mpeg4\0\0g=12\0flac\0"), 1000000, AHEAD_FRAMES, 16, 16);
    lay_film(from, at(path, "flac.ogg"), SOUNDS, 2, 0);
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    for (size_t i = 0; i < sizeof(to) / sizeof(to[0]); i++) {
        int64_t cfg[PION_FFMPEG_RCFG_CELLS + 2] = {0, 1, 0, 0, 0, 0, 1, [PION_FFMPEG_RCFG_TRACKS] = 2, [PION_FFMPEG_RCFG_CELLS] = 0, 1};
        int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg), info[15], n;
        AVFormatContext *alone = NULL;
        CHECK(r > 0 && avformat_open_input(&alone, path, NULL, NULL) >= 0 && avformat_find_stream_info(alone, NULL) >= 0);
        EQ(alone->start_time, 0);
        for (int k = 0; k < 4; k++) {
            const int64_t place = to[i][k];
            struct {
                int frames;
                int64_t first, next;
            } got[2] = {{0, -1, 0}, {0, -1, 0}}, due[2] = {{0, -1, place}, {0, -1, place}};
            uint8_t *out = NULL;
            EQ(pion_ffmpeg_reader_seek(r, place), 0);
            while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
                CHECK(info[8] == 0 || info[8] == 1);
                got[info[8]].first = got[info[8]].frames++ == 0 ? info[1] : got[info[8]].first;
                pion_ffmpeg_free(out);
            }
            EQ(n, 0);
            CHECK(avformat_seek_file(alone, -1, INT64_MIN, place, place, 0) >= 0);
            for (; av_read_frame(alone, pkt) >= 0; av_packet_unref(pkt)) {
                const AVRational tb = alone->streams[pkt->stream_index]->time_base;
                int s = pkt->stream_index;
                int64_t t = pkt->pts == AV_NOPTS_VALUE ? due[s].next : av_rescale_q(pkt->pts, tb, AV_TIME_BASE_Q); // some have no time at all
                due[s].next = t + av_rescale_q(pkt->duration, tb, AV_TIME_BASE_Q);
                if (due[s].next > place) { // the reader leaves out what ends before
                    due[s].first = due[s].frames++ == 0 ? t : due[s].first;
                }
            }
            for (int s = 0; s < 2; s++) {
                if (got[s].frames != due[s].frames || llabs(got[s].first - due[s].first) > 1) {
                    printf("reader %d to %lld us: %d frames of sound %d from %lld on, with FFmpeg alone %d from %lld on\n", (int)i, (long long)place,
                           got[s].frames, s, (long long)got[s].first, due[s].frames, (long long)due[s].first);
                    CHECK(0);
                }
            }
        }
        avformat_close_input(&alone);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    av_packet_free(&pkt);
    EQ(remove(path), 0);
}

// The decoder of WMA gives nothing for its first frames behind a jump. In a file of sound alone they are asked for as well.
static void test_wma_alone(void) {
    static const int64_t to[] = {1000000, 3300000, 20000, 5000000, 1234567};
    static rest_t all, got;
    char from[512], path[512];
    if (av_guess_format(NULL, "alone.wma", NULL) == NULL || avcodec_find_encoder_by_name("wmav2") == NULL) {
        printf("skipped: alone.wma, not in this build\n");
        return;
    }
    make_frames_wh(at(from, "alone.wmv"), NAMES("\0\0wmv2\0\0g=12\0wmav2\0"), 1000000, AHEAD_FRAMES, 16, 16);
    int64_t actual = 0, h = remuxer(at(path, "alone.wma"), PION_FFMPEG_COPY_AUDIO);
    EQ(add(h, from, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    int64_t r = reader(path, 0, 1);
    CHECK(r > 0);
    read_rest(r, &all);
    CHECK(all.sound >= 0 && all.sound < 100000 && all.over > 6900000);
    for (size_t k = 0; k < sizeof(to) / sizeof(to[0]); k++) {
        EQ(pion_ffmpeg_reader_seek(r, to[k]), 0);
        read_rest(r, &got);
        if (got.sound < 0 || got.sound > FFMAX(to[k], all.sound) || llabs(got.over - all.over) > 2000) {
            printf("WMA alone to %lld us: from %lld to %lld, of %lld\n", (long long)to[k], (long long)got.sound, (long long)got.over, (long long)all.over);
            CHECK(0);
        }
        int64_t frame = first_sound(path, 1, -1, to[k]); // one by one the next that begins, of 43 ms each
        CHECK(frame >= to[k] && frame <= FFMAX(to[k], all.sound) + 43000);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(remove(path), 0);
    EQ(remove(from), 0);
}
#endif // !WITH_TSAN

// Nor of a piece that is transcoded, where the `ffmpeg` command loses it.
static void test_transcode_sound_ahead(void) {
    static rest_t got;
    char path[512], to[512], cached[512];
    int has_cached = 0;
    at(cached, "from-tc-aac.mkv");
    for (int i = 0; i < AHEAD_FILMS; i++) {
        if (i != 3 && i != 9 && !takes(PLAIN, i, 5)) {
            continue;
        }
        if (!has_cached && strcmp(AHEAD[i].from, "from.mkv") == 0 && strcmp(AHEAD[i].pictures, "mpeg4") == 0 && strcmp(AHEAD[i].sound, "aac") == 0 &&
            can_lay(AHEAD[i].name, AHEAD[i].pictures, AHEAD[i].sound)) {
            make_frames_wh(cached, AHEAD[i].codecs, AHEAD[i].codecs_len, 1000000, AHEAD_FRAMES, 16, 16);
            has_cached = 1;
        }
        if (!lay_ahead(i, 0, path, has_cached ? cached : NULL)) {
            continue;
        }
        EQ(tc_one(path, 5900, 6900, (tc_out_t){.path = at(to, "piece.mkv"), .video = "mpeg4", .audio = "aac", .audio_options = AAC_QUICK}), 0);
        read_whole_file(to, &got);
        if (got.shown != FPS || got.sound < 0 || got.sound > 25000 || got.over < 990000) {
            printf("%s transcoded: %d pictures, sound from %lld to %lld\n", AHEAD[i].name, got.shown, (long long)got.sound, (long long)got.over);
            CHECK(0);
        }
        EQ(remove(path), 0);
    }
    if (has_cached) {
        EQ(remove(cached), 0);
    }
}

#if defined(PION_FFMPEG_TESTING) && !WITH_TSAN
// In a usual film, whose sound lies beside its pictures, nobody goes anywhere twice for that: a connection would ask once more.
static void test_seeks_once(void) {
    static const char *const FILMS[] = {"usual.mp4", "usual.mkv", "usual.mov"};
    static const int64_t to[] = {1500000, 200000, 1000000, 1990000, 0, 640000};
    char path[512];
    for (int i = 0; i < 3; i++) {
        make_frames_wh(at(path, FILMS[i]), NAMES("\0\0mpeg4\0\0g=12\0" AAC), 1000000, FRAMES, 16, 16);
        for (int pictures = 0; pictures < 2; pictures++) {
            int64_t r = film(path, pictures, 0), info[15];
            uint8_t *out = NULL;
            for (size_t k = 0; k < sizeof(to) / sizeof(to[0]); k++) {
                int before = SEEKS();
                EQ(pion_ffmpeg_reader_seek(r, to[k]), 0);
                CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
                pion_ffmpeg_free(out);
                CHECK(SEEKS() - before <= 1);
            }
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        EQ(remove(path), 0);
    }
}
#endif
