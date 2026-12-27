// Tests of `pion_ffmpeg_surface.h`, a part of `pion_ffmpeg_test.c`. No device decodes FFV1, so for that it is a pretended one
// on every machine, whose pictures lie in FFmpeg's own memory. The tiny films of H.264 and HEVC go through VideoToolbox on a
// Mac.

#if defined(PION_FFMPEG_TESTING)
#if defined(__APPLE__)
#include <CoreVideo/CoreVideo.h>
#endif

// What a film gives, pictures and sound each in turn.
typedef struct {
    int n[2];
    struct {
        int64_t at, lasts, w, h;
        uint32_t sum;
    } is[2][MOST];
} given_t;

// A reader of it, and what comes next.
typedef struct {
    int64_t h;
    const given_t *film;
    int at[2];
} walk_t;

// FFV1 with sound and a keyframe every fifth picture.
#define FILM(format) NAMES("matroska\0\0ffv1\0" format "\0g=5\0pcm_s16le\0")

// Opens `path` with a device and for `surfaces` held at once. `how`: what else to ask for, NULL = pictures and sound.
static int64_t open_surfaces(const char *path, const int64_t *how, int surfaces, int threads) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1};
    if (how != NULL) {
        memcpy(cfg, how, sizeof(cfg));
    }
    cfg[PION_FFMPEG_RCFG_THREADS] = threads;
    cfg[PION_FFMPEG_RCFG_HARDWARE] = 1;
    cfg[PION_FFMPEG_RCFG_SURFACES] = surfaces;
    pion_ffmpeg_test_device_fails(1 << 30, -1, 0); // a pretended one, if there is no other
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    pion_ffmpeg_test_device_fails(-1, -1, 0);
    CHECK(h > 0);
    return h;
}
static const int64_t PICTURES[PION_FFMPEG_RCFG_CELLS] = {1};

// The checksum of what came as `x`, which is gone then. A picture that is `late` has still to be written down.
static uint32_t sum_up(int64_t reader, uint8_t *x, int64_t n, int late) {
    if (late) {
        uint8_t *to = malloc((size_t)n);
        CHECK(to != NULL);
        EQ(pion_ffmpeg_reader_picture(reader, x, to, n), 0);
        x = to;
    }
    uint32_t sum = av_crc(av_crc_get_table(AV_CRC_32_IEEE), 0, x, (size_t)n);
    pion_ffmpeg_free(x);
    return sum;
}

static uint32_t sum_surface(int64_t surface, int64_t *info) {
    uint8_t *x = NULL;
    int64_t n = pion_ffmpeg_surface_rgba(surface, &x, info);
    CHECK(n > 0 && x != NULL);
    EQ(info[0], PION_FFMPEG_KIND_VIDEO);
    EQ(n, info[3] * info[4] * 4);
    return sum_up(0, x, n, 1);
}

static void is_in_film(const given_t *film, int i, const int64_t *info, uint32_t sum) {
    int sound = info[0] == PION_FFMPEG_KIND_AUDIO;
    CHECK(i < film->n[sound]);
    EQ(info[1], film->is[sound][i].at);
    EQ(info[2], film->is[sound][i].lasts);
    EQ(info[3], film->is[sound][i].w);
    EQ(info[4], film->is[sound][i].h);
    EQ(sum, film->is[sound][i].sum);
}

#if !WITH_TSAN
static void is_picture(int64_t surface, const given_t *film, int i) {
    int64_t info[9];
    uint32_t sum = sum_surface(surface, info);
    is_in_film(film, i, info, sum);
}
#endif

// Goes on to the next picture: its surface, 1 where it came as RGBA, or what the call answers in its place. That picture and
// the sound on the way have to be what comes next in the film.
static int64_t next_picture(walk_t *x, int decoded) {
    for (;;) {
        int64_t info[11], again[9];
        uint8_t *out = &(uint8_t){0};
        int64_t n = decoded ? pion_ffmpeg_reader_next_decoded(x->h, &out, info) : pion_ffmpeg_reader_next(x->h, &out, info);
        if (n <= 0) {
            CHECK(out == NULL);
            return n;
        }
        int sound = info[0] == PION_FFMPEG_KIND_AUDIO, stays = !sound && info[5] == 1;
        if (stays) {
            CHECK(decoded && n == 1 && out == NULL && info[6] > 1);
            CHECK(pion_ffmpeg_reader_hardware(x->h) == 1 || lacks_chip(1)); // `test_who_decodes`
        }
        uint32_t sum = stays ? sum_surface(info[6], again) : sum_up(x->h, out, n, decoded && !sound);
        if (stays) {
            EQ(memcmp(again, info, 3 * sizeof(*info)), 0);
            CHECK(memcmp(again + 3, info + 3, 2 * sizeof(*info)) == 0 || memcmp(again + 3, info + 9, 2 * sizeof(*info)) == 0);
        }
        is_in_film(x->film, x->at[sound]++, stays ? again : info, sum);
        if (!sound) {
            return stays ? info[6] : 1;
        }
    }
}

// All that the reader still gives, without any surface, and what it answers at last.
static int64_t learn_rest(int64_t h, given_t *film) {
    int64_t n, info[9];
    uint8_t *x = NULL;
    memset(film, 0, sizeof(*film));
    while ((n = pion_ffmpeg_reader_next(h, &x, info)) > 0) {
        int sound = info[0] == PION_FFMPEG_KIND_AUDIO, i = film->n[sound]++;
        CHECK(i < MOST);
        film->is[sound][i].at = info[1];
        film->is[sound][i].lasts = info[2];
        film->is[sound][i].w = info[3];
        film->is[sound][i].h = info[4];
        film->is[sound][i].sum = sum_up(h, x, n, 0);
    }
    return n;
}

static void learn_film(int64_t h, given_t *film) {
    if (h <= 0) {
        EQ(h, 1);
    }
    EQ(learn_rest(h, film), 0);
    EQ(pion_ffmpeg_reader_close(h), 0);
}

static void close_surface(int64_t reader, int64_t surface, int left) {
    EQ(pion_ffmpeg_surface_close(surface), 0);
    EQ(pion_ffmpeg_surface_close(surface), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_surfaces(reader), left);
}

#if !WITH_TSAN
// Reads all of a film: nothing is missing, and as RGBA a surface is what the reader itself would have made of it. Answers how
// many came as surfaces, all of them first; -1 on a machine whose device cannot give any.
static int all_as_surfaces(const char *path, const int64_t *how, int threads) {
    static given_t film;
    learn_film(open_surfaces(path, how, 0, 1), &film);
    walk_t x = {open_surfaces(path, how, 1, threads), &film, {0, 0}};
    int kind = pion_ffmpeg_test_has_device(x.h), n = 0;
    int64_t s;
    while ((s = next_picture(&x, 1)) > 0) {
        if (s > 1) {
            EQ(++n, x.at[0]);
            close_surface(x.h, s, 0);
        }
    }
    EQ(s, 0);
    CHECK(film.n[0] >= 3 && x.at[0] == film.n[0] && x.at[1] == film.n[1]);
    EQ(pion_ffmpeg_reader_close(x.h), 0);
    CHECK(kind != 2 || n == 0);
    return kind == 2 ? -1 : n;
}
#endif // !WITH_TSAN

#if !WITH_TSAN || defined(__APPLE__)
// Whether the pictures of a film by `make_tiny` can be surfaces, where there are any.
static int can_stay(int hevc) { return hevc || !lacks_chip(0); }
#endif

#if !WITH_TSAN
static void test_surface_film(void) {
    static const struct {
        const char *names;
        int64_t len;
    } KINDS[] = {{FILM("yuv420p")}, {FILM("yuv420p10le")}, {FILM("yuv422p10le")}, {FILM("yuv444p")}, {FILM("bgr0")}};
    char path[512];
    at(path, "surface.mkv");
    for (size_t i = 0; i < sizeof(KINDS) / sizeof(KINDS[0]); i++) {
        if (!takes_threads((int)i, 5)) {
            continue;
        }
        make(path, KINDS[i].names, KINDS[i].len, 0);
        for (int several = 0; several < 2; several++) {
            if (has_threads(several)) {
                EQ(all_as_surfaces(path, NULL, several ? THREADS : 1), FRAMES);
            }
        }
    }
    // Who did not ask for them gets none.
    static given_t film;
    learn_film(open_surfaces(path, NULL, 0, 1), &film);
    walk_t x = {open_surfaces(path, NULL, 0, 1), &film, {0, 0}};
    EQ(next_picture(&x, 1), 1);
    EQ(pion_ffmpeg_reader_surfaces(x.h), 0);
    EQ(pion_ffmpeg_reader_close(x.h), 0);
    // HDR, also as SDR, for which a surface has to know how bright its film gets.
    static const int px[3][3] = {{450, 450, 450}, {594, 594, 594}, {592, 429, 429}};
    for (int peak = 0; peak <= 4000; peak += 2000) {
        for (int sdr = 0; sdr < 2; sdr++) {
            if (!takes(PLAIN, peak / 1000 + sdr, 5)) {
                continue;
            }
            const int64_t how[PION_FFMPEG_RCFG_CELLS] = {1, [PION_FFMPEG_RCFG_TO_SDR] = sdr};
            make_hdr(path, AV_PIX_FMT_YUV444P10, AVCOL_SPC_BT2020_NCL, AVCOL_PRI_BT2020, AVCOL_TRC_SMPTE2084, 0, peak, px, 3);
            CHECK(all_as_surfaces(path, how, 1) >= 3);
        }
    }
    CHECK(unlink(path) == 0);
    for (int hevc = 0; hevc < 2; hevc++) {
        make_tiny(at(path, "surface.mp4"), hevc, GROUPS, 0, 12800);
        for (int several = 0; several < 2; several++) {
            if (has_threads(several)) {
                int n = all_as_surfaces(path, PICTURES, several ? THREADS : 1);
                CHECK(n == (can_stay(hevc) ? SHOWN : 0) || n < 0);
            }
        }
    }
    CHECK(unlink(path) == 0);
    printf("ok surfaces\n");
}

// As many as were asked for, and not one more. A picture there is no room for waits, and all behind it.
static void test_surface_room(void) {
    static given_t film;
    char path[512];
    make(at(path, "surface.mkv"), FILM("yuv420p"), 0);
    learn_film(open_surfaces(path, NULL, 0, 1), &film);
    for (int several = 0; several < 2; several++) { // then pictures come packets later
        if (!has_threads(several)) {
            continue;
        }
        walk_t x = {open_surfaces(path, NULL, 3, several ? THREADS : 1), &film, {0, 0}};
        int64_t held[3];
        int is[3]; // which pictures they are
        for (int i = 0; i < 3; i++) {
            is[i] = x.at[0];
            held[i] = next_picture(&x, 1);
            CHECK(held[i] > 1);
            EQ(pion_ffmpeg_reader_surfaces(x.h), i + 1);
        }
        for (int i = 0; x.at[0] < film.n[0]; i = (i + 1) % 4) {
            EQ(next_picture(&x, 1), PION_FFMPEG_E_SURFACES_HELD);
            int heard = x.at[1];
            EQ(next_picture(&x, 1), PION_FFMPEG_E_SURFACES_HELD);
            EQ(x.at[1], heard);
            if (i == 3) { // as RGBA it needs none
                EQ(next_picture(&x, 0), 1);
                EQ(pion_ffmpeg_reader_surfaces(x.h), 3);
                continue;
            }
            is_picture(held[i], &film, is[i]); // still what it was
            close_surface(x.h, held[i], 2);
            is[i] = x.at[0];
            held[i] = next_picture(&x, 1);
            CHECK(held[i] > 1);
        }
        EQ(next_picture(&x, 1), 0); // nor does the end
        EQ(x.at[1], film.n[1]);
        for (int i = 0; i < 3; i++) {
            close_surface(x.h, held[i], 2 - i);
        }
        EQ(pion_ffmpeg_reader_close(x.h), 0);
    }
    CHECK(unlink(path) == 0);
    // Where the film does not say when a picture is shown, the reader counts, and one that waits only once.
    char tiny[512];
    make_tiny(at(tiny, "surface.mp4"), 0, GROUPS, 0, 12800);
    EQ(copy_with(tiny, at(path, "surface.h264"), PION_FFMPEG_COPY_ALL, "v", "null"), 0);
    learn_film(open_surfaces(path, PICTURES, 0, 1), &film);
    EQ(film.n[0], SHOWN);
    walk_t x = {open_surfaces(path, PICTURES, 1, 1), &film, {0, 0}};
    int64_t s;
    while ((s = next_picture(&x, 1)) > 0) {
        for (int i = 0; s > 1 && x.at[0] < SHOWN && i < 2; i++) {
            EQ(next_picture(&x, 1), PION_FFMPEG_E_SURFACES_HELD);
        }
        CHECK(s == 1 || pion_ffmpeg_surface_close(s) == 0);
    }
    EQ(s, 0);
    EQ(x.at[0], SHOWN);
    EQ(pion_ffmpeg_reader_close(x.h), 0);
    CHECK(unlink(path) == 0 && unlink(tiny) == 0);
    printf("ok room for surfaces\n");
}

// Goes elsewhere in the film: what was waiting there is forgotten, and what is held stays what it is.
static void test_surface_seek(void) {
    static given_t film;
    char path[512];
    make(at(path, "surface.mkv"), FILM("yuv420p"), 0);
    learn_film(open_surfaces(path, PICTURES, 0, 1), &film);
    for (int several = 0; several < 2; several++) {
        if (!has_threads(several)) {
            continue;
        }
        walk_t x = {open_surfaces(path, PICTURES, 1, several ? THREADS : 1), &film, {0, 0}};
        int64_t s = next_picture(&x, 1);
        for (int by_key = 0; by_key < 2; by_key++) {
            int was = x.at[0] - 1, to = by_key ? 15 : 27;
            EQ(next_picture(&x, 1), PION_FFMPEG_E_SURFACES_HELD);
            if (by_key) {
                EQ(pion_ffmpeg_reader_seek_keyframe(x.h, to * 40000), 1);
            } else {
                EQ(pion_ffmpeg_reader_seek(x.h, to * 40000), 0);
            }
            x.at[0] = to;
            EQ(next_picture(&x, 1), PION_FFMPEG_E_SURFACES_HELD);
            is_picture(s, &film, was);
            close_surface(x.h, s, 0);
            s = next_picture(&x, 1);
            CHECK(s > 1);
        }
        // Over all that is left: the last picture comes all the same, once there is room.
        EQ(pion_ffmpeg_reader_skip_video(x.h, 3600 * INT64_C(1000000)), 0);
        EQ(next_picture(&x, 1), PION_FFMPEG_E_SURFACES_HELD);
        EQ(next_picture(&x, 1), PION_FFMPEG_E_SURFACES_HELD);
        close_surface(x.h, s, 0);
        EQ(pion_ffmpeg_reader_take_skipped_video(x.h), FRAMES - x.at[0]);
        x.at[0] = FRAMES - 1;
        s = next_picture(&x, 1);
        CHECK(s > 1);
        EQ(next_picture(&x, 1), 0);
        close_surface(x.h, s, 0);
        EQ(pion_ffmpeg_reader_close(x.h), 0);
    }
    CHECK(unlink(path) == 0);
    printf("ok surfaces and seeks\n");
}
// The first that ends behind `at`: what a seek there gives.
static int first_behind(const given_t *film, int sound, int64_t at) {
    int i = 0;
    while (i < film->n[sound] && film->is[sound][i].at + film->is[sound][i].lasts <= at) {
        i++;
    }
    return i;
}

// Goes on in steps, up to `most` pictures that are passed. Those have to come one after the other, from a keyframe on, before
// the picture `x->at[0]`. `*last` is the last one of them, -1 before the first. 2 = as many were passed, else what
// `next_picture` answers.
static int64_t next_step(walk_t *x, int *last, int most, int64_t *surface) {
    *surface = 0;
    while (most > 0) {
        int64_t info[11], again[9];
        uint8_t *out = &(uint8_t){0};
        int64_t n = pion_ffmpeg_reader_next_step(x->h, &out, info);
        if (n <= 0) {
            CHECK(out == NULL);
            return n;
        }
        if (info[0] == PION_FFMPEG_KIND_PASSED) {
            CHECK(n == 1 && out == NULL);
            int i = first_behind(x->film, 0, info[1]);
            CHECK(*last < 0 ? i < x->at[0] : i == *last + 1);
            EQ(info[1], x->film->is[0][i].at);
            EQ(info[2], x->film->is[0][i].lasts);
            CHECK(i < x->at[0]);
            *last = i;
            most--;
            continue;
        }
        int sound = info[0] == PION_FFMPEG_KIND_AUDIO, stays = !sound && info[5] == 1;
        uint32_t sum = stays ? sum_surface(info[6], again) : sum_up(x->h, out, n, !sound);
        is_in_film(x->film, x->at[sound]++, stays ? again : info, sum);
        if (!sound) {
            *surface = stays ? info[6] : 0;
            return 1;
        }
    }
    return 2;
}

// Takes the picture that was passed last, twice: it is there until the next one is given.
static void take_passed(const walk_t *x, int i, int left) {
    for (int k = 0; k < 2; k++) {
        int64_t info[11], again[9];
        uint8_t *out = &(uint8_t){0};
        int64_t n = pion_ffmpeg_reader_passed(x->h, &out, info);
        CHECK(n > 0);
        if (info[5] == 1) {
            CHECK(n == 1 && out == NULL);
            is_in_film(x->film, i, again, sum_surface(info[6], again));
            close_surface(x->h, info[6], left);
        } else {
            is_in_film(x->film, i, info, sum_up(x->h, out, n, 1));
        }
    }
}

// One jump after the other through a film. Some are given up on the way, `left[1]` of them with the picture passed last taken,
// `left[0]` without.
static void jump_about(const char *path, const int64_t *how, int surfaces, int threads, int *left) {
    static given_t film;
    learn_film(open_surfaces(path, how, 0, 1), &film);
    walk_t x = {open_surfaces(path, how, surfaces, threads), &film, {0, 0}};
    int64_t info[11], s = 0;
    uint8_t *out = NULL;
    for (int i = 0; i < 3 * film.n[0]; i++) {
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        int to = i * 19 % (film.n[0] + 1), last = -1, took = 0; // behind the last one, too
        int64_t at = to < film.n[0] ? film.is[0][to].at + film.is[0][to].lasts / 2 : film.is[0][to - 1].at + 3 * film.is[0][to - 1].lasts;
        EQ(pion_ffmpeg_reader_seek(x.h, at), 0);
        EQ(pion_ffmpeg_reader_passed(x.h, &out, info), 0); // none of those before
        x.at[0] = to;
        x.at[1] = first_behind(&film, 1, at);
        int64_t rc = 2;
        for (int k = 0; rc == 2 && k < 1 + i % 3; k++) {
            rc = next_step(&x, &last, 1 + i % 4, &s);
            took = (i / 4 + k) % 2;
            if (rc == 2 && took) {
                take_passed(&x, last, 0);
            }
        }
        if (rc == 2 && i % 2 == 0) {
            left[took]++;
            continue; // the program wants to be elsewhere by now
        }
        rc = rc == 2 ? next_step(&x, &last, MOST, &s) : rc;
        EQ(rc, to < film.n[0]);
        CHECK(to == 0 || last < 0 || last == to - 1);
        if (rc == 0) { // the end: there the last one is the picture that a player stays with
            EQ(last, film.n[0] - 1);
            take_passed(&x, last, 0);
            EQ(next_step(&x, &last, MOST, &s), 0);
            EQ(x.at[1], film.n[1]);
            continue;
        }
        EQ(pion_ffmpeg_reader_passed(x.h, &out, info), 0);
        if (s != 0) {
            close_surface(x.h, s, 0);
        }
        last = -1;
        rc = next_step(&x, &last, MOST, &s); // from there on nothing is passed
        CHECK(rc == (to + 1 < film.n[0]) && last == -1);
        if (s != 0) {
            close_surface(x.h, s, 0);
        }
    }
    EQ(pion_ffmpeg_reader_close(x.h), 0);
}

// On the way to a place each picture that is passed can be had, and nothing else changes for that.
static void test_surface_steps(void) {
    char path[512];
    int left[2] = {0, 0};
    for (int several = 0; several < 2; several++) {
        int threads = several ? THREADS : 1;
        if (!has_threads(several)) {
            continue;
        }
        make(at(path, "surface.mkv"), FILM("yuv420p"), 0);
        jump_about(path, NULL, 1, threads, left);
        jump_about(path, NULL, 0, threads, left);
        make(path, NAMES("matroska\0\0mpeg4\0\0g=12\nbf=2\0pcm_s16le\0"), 4000000); // stored in another order
        jump_about(path, NULL, 1, threads, left);
        for (int hevc = 0; hevc < 2; hevc++) {
            make_tiny(path, hevc, GROUPS, 0, 12800);
            jump_about(path, PICTURES, 1, threads, left);
        }
    }
    CHECK(left[0] > 0 && left[1] > 0);
    static given_t film;
    int64_t s, info[11];
    int last = -1;
    uint8_t *out = NULL;
    make(path, FILM("yuv420p"), 0);
    learn_film(open_surfaces(path, PICTURES, 0, 1), &film);
    walk_t x = {open_surfaces(path, PICTURES, 1, 1), &film, {0, 0}};
    // Without room one that was passed waits as well, and is not in the way of the next.
    EQ(next_step(&x, &last, MOST, &s), 1);
    CHECK(s > 1 && last == -1);
    EQ(pion_ffmpeg_reader_seek(x.h, film.is[0][14].at), 0);
    x.at[0] = 14;
    int64_t none = 0;
    EQ(next_step(&x, &last, 2, &none), 2);
    EQ(last, 11);
    EQ(pion_ffmpeg_reader_passed(x.h, &out, info), PION_FFMPEG_E_SURFACES_HELD);
    EQ(pion_ffmpeg_reader_passed(x.h, &out, info), PION_FFMPEG_E_SURFACES_HELD);
    close_surface(x.h, s, 0);
    take_passed(&x, 11, 0);
    // The other calls pass over them without a word, and what one of them has passed nobody can have.
    EQ(next_step(&x, &last, 1, &none), 2);
    EQ(last, 12); // 13 is still to come
    s = next_picture(&x, 1);
    CHECK(s > 1);
    EQ(pion_ffmpeg_reader_passed(x.h, &out, info), 0);
    close_surface(x.h, s, 0);
    EQ(pion_ffmpeg_reader_seek(x.h, film.is[0][23].at), 0);
    x.at[0] = 23;
    EQ(next_picture(&x, 0), 1);
    EQ(pion_ffmpeg_reader_passed(x.h, &out, info), 0);
    EQ(pion_ffmpeg_reader_close(x.h), 0);
    // A device that fails takes its pictures along. Those behind them come as if nothing had been.
    for (int k = 0; k < 10; k++) { // at a picture, or at a packet
        x = (walk_t){open_surfaces(path, PICTURES, 1, 1), &film, {14, 0}};
        EQ(pion_ffmpeg_reader_seek(x.h, film.is[0][14].at), 0);
        last = -1;
        pion_ffmpeg_test_device_fails(k % 2 ? -1 : k / 2, k % 2 ? k / 2 : -1, 0);
        for (int from = 10; from < 14; from++) {
            EQ(next_step(&x, &last, 1, &s), 2);
            EQ(last, from);
            if (from % 2 == 0) {
                take_passed(&x, from, 0);
            }
        }
        EQ(next_step(&x, &last, 1, &s), 1);
        pion_ffmpeg_test_device_fails(-1, -1, 0);
        EQ(s, 0);
        EQ(pion_ffmpeg_test_has_device(x.h), 0);
        EQ(pion_ffmpeg_reader_close(x.h), 0);
    }
    EQ(pion_ffmpeg_reader_next_step(0, &out, info), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_passed(0, &out, info), PION_FFMPEG_E_BAD_HANDLE);
    CHECK(unlink(path) == 0);
    printf("ok steps on the way to a place\n");
}

// A surface needs nothing of its reader, and whoever borrowed its picture nothing of the surface.
static void test_surface_alone(void) {
    static given_t film;
    char path[512];
    make(at(path, "surface.mkv"), FILM("yuv420p"), 0);
    learn_film(open_surfaces(path, NULL, 0, 1), &film);
    walk_t x = {open_surfaces(path, NULL, 4, 1), &film, {0, 0}};
    int64_t s[4];
    for (int i = 0; i < 4; i++) {
        s[i] = next_picture(&x, 1);
        CHECK(s[i] > 1);
    }
    void *picture[2] = {NULL, NULL}, *hold[2] = {NULL, NULL};
    for (int i = 0; i < 2; i++) { // as often as one likes
        EQ(pion_ffmpeg_surface_borrow(s[1], &picture[i], &hold[i]), 0);
    }
    CHECK(picture[0] != NULL && picture[0] == picture[1] && hold[0] != hold[1]);
    uint8_t row[W];
    memcpy(row, picture[0], sizeof(row));
    EQ(pion_ffmpeg_reader_surfaces(x.h), 4); // lent or not
    void *lent = NULL, *back = NULL;
    uint8_t first[W];
    EQ(pion_ffmpeg_surface_borrow(s[0], &lent, &back), 0);
    memcpy(first, lent, sizeof(first));
    CHECK(memcmp(first, row, sizeof(row)) != 0);
    close_surface(x.h, s[0], 3); // there is room at once, though somebody still looks at it
    s[0] = next_picture(&x, 1);
    CHECK(s[0] > 1 && memcmp(lent, first, sizeof(first)) == 0);
    pion_ffmpeg_surface_return(back);
    EQ(pion_ffmpeg_reader_surfaces(x.h), 4);
    EQ(pion_ffmpeg_reader_close(x.h), 0);
    EQ(pion_ffmpeg_reader_surfaces(x.h), PION_FFMPEG_E_BAD_HANDLE);
    for (int i = 0; i < 4; i++) {
        is_picture(s[i], &film, i == 0 ? 4 : i);
        EQ(pion_ffmpeg_surface_close(s[i]), 0);
    }
    for (int i = 0; i < 2; i++) {
        CHECK(memcmp(picture[i], row, sizeof(row)) == 0);
        pion_ffmpeg_surface_return(hold[i]);
    }
    CHECK(unlink(path) == 0);
    printf("ok surfaces without their reader\n");
}
#endif // !WITH_TSAN

// What the thread that reads hands to two others, each of which makes RGBA of it and closes it.
typedef struct {
    const given_t *film;
    int64_t surface[MOST];
    atomic_int n, over, closed, made;
} handed_t;

static void *use_surfaces(void *arg) {
    handed_t *all = arg;
    for (int i = 0;; i++) {
        while (i == atomic_load(&all->n)) {
            if (atomic_load(&all->over) && i == atomic_load(&all->n)) {
                return NULL;
            }
            sleep_us(200);
        }
        int64_t info[9];
        uint8_t *out = NULL;
        void *picture = NULL, *hold = NULL;
        int32_t rc = pion_ffmpeg_surface_borrow(all->surface[i], &picture, &hold);
        int64_t n = pion_ffmpeg_surface_rgba(all->surface[i], &out, info);
        CHECK(rc == 0 || (rc == PION_FFMPEG_E_BAD_HANDLE && n == rc)); // the other one was faster
        if (n > 0) {
            is_in_film(all->film, i, info, sum_up(0, out, n, 1));
            atomic_fetch_add(&all->made, 1);
        } else {
            EQ(n, PION_FFMPEG_E_BAD_HANDLE);
        }
        rc = pion_ffmpeg_surface_close(all->surface[i]);
        CHECK(rc == 0 || rc == PION_FFMPEG_E_BAD_HANDLE);
        atomic_fetch_add(&all->closed, rc == 0);
        pion_ffmpeg_surface_return(hold);
    }
}

static void test_surface_threads(void) {
    static given_t film;
    static handed_t all;
    char path[512];
    make(at(path, "surface.mkv"), FILM("yuv420p"), 0);
    learn_film(open_surfaces(path, NULL, 0, 1), &film);
    for (int round = 0; round < 4; round++) {
        if (!takes(TSAN, round, 2)) { // ASan has those with several of FFmpeg's threads
            continue;
        }
        memset(&all, 0, sizeof(all));
        all.film = &film;
        walk_t x = {open_surfaces(path, NULL, 1 + 2 * round, round % 2 ? THREADS : 1), &film, {0, 0}};
        pthread_t t[2];
        for (int i = 0; i < 2; i++) {
            CHECK(pthread_create(&t[i], NULL, use_surfaces, &all) == 0);
        }
        int64_t s;
        while ((s = next_picture(&x, 1)) != 0) {
            if (s == PION_FFMPEG_E_SURFACES_HELD) {
                sleep_us(200);
                continue;
            }
            CHECK(s > 1);
            all.surface[x.at[0] - 1] = s;
            atomic_store(&all.n, x.at[0]);
        }
        EQ(pion_ffmpeg_reader_close(x.h), 0); // while the last ones are at work
        atomic_store(&all.over, 1);
        for (int i = 0; i < 2; i++) {
            pthread_join(t[i], NULL);
        }
        EQ(atomic_load(&all.closed), FRAMES);
        CHECK(atomic_load(&all.made) >= FRAMES);
        CHECK(x.at[0] == film.n[0] && x.at[1] == film.n[1]);
    }
    CHECK(unlink(path) == 0);
    printf("ok surfaces in other threads\n");
}

// Films that become another size on the way, that no device gets, or that lose theirs.
#if !WITH_TSAN
static void test_surface_change(void) {
    static const int whole[4] = {0, 0, 0, 0}, smaller[4] = {0, 4, 0, 14}, inside[4] = {6, 10, 4, 8};
    char tiny[512], a[512], b[512], joined[512];
    at(tiny, "surface.mp4"), at(a, "surface-a.ts"), at(b, "surface-b.ts"), at(joined, "surface-ab.ts");
    for (int hevc = 0; hevc < 2; hevc++) {
        make_tiny(tiny, hevc, GROUPS, 0, 12800);
        cut_edges(tiny, a, hevc, whole);
        for (int several = 0; several < 2; several++) {
            int threads = several ? THREADS : 1;
            if (!has_threads(several)) {
                continue;
            }
            cut_edges(tiny, b, hevc, smaller);
            join_bytes(joined, a, b);
            int n = all_as_surfaces(joined, PICTURES, threads);
            CHECK(n == (can_stay(hevc) ? 2 * SHOWN : 0) || n < 0);
            cut_edges(tiny, b, hevc, inside); // as RGBA from there on, or a little earlier
            join_bytes(joined, a, b);
            n = all_as_surfaces(joined, PICTURES, threads);
            CHECK((can_stay(hevc) ? n > SHOWN / 2 && n <= SHOWN : n == 0) || n < 0);
            n = all_as_surfaces(b, PICTURES, threads);
            CHECK(n == 0 || n < 0);
        }
    }
    CHECK(unlink(a) == 0 && unlink(b) == 0 && unlink(joined) == 0 && unlink(tiny) == 0);
    static given_t film;
    char path[512];
    make(at(path, "surface.mkv"), FILM("yuv420p"), 0);
    learn_film(open_surfaces(path, NULL, 0, 1), &film);
    for (int k = 0; k < 24; k++) { // at a picture, or at a packet
        if (!takes(PLAIN, k, 3)) {
            continue;
        }
        walk_t x = {open_surfaces(path, NULL, 2, 1), &film, {0, 0}};
        int64_t s, first = 0;
        int n = 0;
        pion_ffmpeg_test_device_fails(k % 2 ? -1 : k / 2, k % 2 ? k / 2 : -1, 0);
        while ((s = next_picture(&x, 1)) > 0) {
            if (s > 1) {
                EQ(++n, x.at[0]);
                if (n == 1) {
                    first = s;
                } else {
                    close_surface(x.h, s, 1);
                }
            }
        }
        pion_ffmpeg_test_device_fails(-1, -1, 0);
        EQ(s, 0);
        EQ(n, k / 2);
        CHECK(x.at[0] == film.n[0] && x.at[1] == film.n[1]);
        EQ(pion_ffmpeg_test_has_device(x.h), 0);
        if (first != 0) { // its device is gone
            is_picture(first, &film, 0);
            close_surface(x.h, first, 0);
        }
        EQ(pion_ffmpeg_reader_close(x.h), 0);
    }
    CHECK(unlink(path) == 0);
    printf("ok surfaces of films that change\n");
}

// The first picture of a film as RGBA, to be freed, made of its surface: what that says of itself, and of what became of it.
static uint8_t *first_surface(const char *path, const int64_t *how, int64_t *info, int64_t *made) {
    uint8_t *x = NULL;
    int64_t h = open_surfaces(path, how, 1, 1);
    EQ(pion_ffmpeg_reader_next_decoded(h, &x, info), 1);
    EQ(info[5], 1);
    int64_t n = pion_ffmpeg_surface_rgba(info[6], &x, made);
    CHECK(n > 0);
    uint8_t *rgba = malloc((size_t)n);
    CHECK(rgba != NULL);
    EQ(pion_ffmpeg_reader_picture(0, x, rgba, n), 0);
    close_surface(h, info[6], 0);
    EQ(pion_ffmpeg_reader_close(h), 0);
    return rgba;
}

// A surface lies as the film has it and says how it is to be shown, `upright` or not. That is held against what the reader
// makes of the picture with `upright`, by turning it here.
static void test_surface_upright(void) {
    static const int64_t UPRIGHT[PION_FFMPEG_RCFG_CELLS] = {1, [PION_FFMPEG_RCFG_UPRIGHT] = 1};
    enum { ONE = 65536 };
    static const struct {
        int a, b, c, d; // where the display matrix puts (x, y): at (a x + c y, b x + d y)
        int wide, rotation, mirrored;
    } WAYS[] = {{ONE, 0, 0, ONE, 1, 0, 0},     {0, ONE, -ONE, 0, 1, 90, 0}, {-ONE, 0, 0, -ONE, 1, 180, 0},
                {0, -ONE, ONE, 0, 1, 270, 0},  {-ONE, 0, 0, ONE, 1, 0, 1},  {0, -ONE, -ONE, 0, 1, 90, 1},
                {ONE, 0, 0, -ONE, 1, 180, 1},  {0, ONE, ONE, 0, 1, 270, 1}, {ONE, 0, 0, ONE, 2, 0, 0},
                {0, ONE, -ONE, 0, 2, 90, 0},   {56756, 32768, -32768, 56756, 1, 0, 0}}; // the last by 30 degrees
    char from[512], path[512];
    make(at(from, "surface.mkv"), FILM("yuv420p"), 0);
    at(path, "surface-laid.mov");
    for (size_t i = 0; i < sizeof(WAYS) / sizeof(WAYS[0]); i++) {
        if (!takes(PLAIN, (int)i, 5)) {
            continue;
        }
        const int32_t matrix[9] = {WAYS[i].a, WAYS[i].b, 0, WAYS[i].c, WAYS[i].d, 0, 0, 0, 1 << 30};
        lay(from, path, matrix, (AVRational){WAYS[i].wide, 1});
        EQ(all_as_surfaces(path, UPRIGHT, 1), FRAMES);
        EQ(all_as_surfaces(path, PICTURES, 1), FRAMES);
        int64_t info[2][11], made[2][9];
        uint8_t *laid = first_surface(path, PICTURES, info[0], made[0]), *up = first_surface(path, UPRIGHT, info[1], made[1]);
        int w = (int)made[0][3], h = (int)made[0][4], turn = WAYS[i].rotation, across = turn % 180 != 0;
        for (int k = 0; k < 2; k++) {
            CHECK(info[k][3] == w && info[k][4] == h);
            CHECK(info[k][7] == turn && info[k][8] == WAYS[i].mirrored);
            CHECK(info[k][9] == (across ? h : w * WAYS[i].wide) && info[k][10] == (across ? w * WAYS[i].wide : h));
        }
        CHECK(made[1][3] == info[1][9] && made[1][4] == info[1][10]);
        for (int k = 0; WAYS[i].wide == 1 && k < w * h; k++) {
            int y = k / w, x = WAYS[i].mirrored ? w - 1 - k % w : k % w;
            int to_x = turn == 0 ? x : turn == 90 ? h - 1 - y : turn == 180 ? w - 1 - x : y;
            int to_y = turn == 0 ? y : turn == 90 ? x : turn == 180 ? h - 1 - y : w - 1 - x;
            EQ(memcmp(up + (to_y * (across ? h : w) + to_x) * 4, laid + k * 4, 4), 0);
        }
        free(laid);
        free(up);
    }
    CHECK(unlink(path) == 0 && unlink(from) == 0);
    printf("ok surfaces of films that are laid down\n");
}

static void test_surface_refusals(void) {
    static const struct {
        int surfaces, hardware, cell;
        int64_t value;
        int32_t rc;
    } ASKED[] = {{-1, 1, 0, 1, PION_FFMPEG_E_BAD_ARG},
                 {PION_FFMPEG_MAX_SURFACES + 1, 1, 0, 1, PION_FFMPEG_E_BAD_ARG},
                 {1, 0, 0, 1, PION_FFMPEG_E_BAD_ARG},
                 {1, 1, PION_FFMPEG_RCFG_WIDTH, W, PION_FFMPEG_E_BAD_ARG},
                 {1, 1, PION_FFMPEG_RCFG_HEIGHT, H, PION_FFMPEG_E_BAD_ARG},
                 {1, 1, PION_FFMPEG_RCFG_UPRIGHT, 1, 0},
                 {1, 1, PION_FFMPEG_RCFG_DEEP, 1, PION_FFMPEG_E_BAD_ARG},
                 {0, 1, PION_FFMPEG_RCFG_DEEP, 1, 0},
                 {1, 1, PION_FFMPEG_RCFG_TO_SDR, 1, 0},
                 {PION_FFMPEG_MAX_SURFACES, 1, 0, 1, 0}};
    static given_t film;
    char path[512];
    make_frames(at(path, "surface.mkv"), FILM("yuv420p"), 0, 10);
    for (size_t i = 0; i < sizeof(ASKED) / sizeof(ASKED[0]); i++) {
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, [PION_FFMPEG_RCFG_THREADS] = 1};
        cfg[ASKED[i].cell] = ASKED[i].value;
        cfg[PION_FFMPEG_RCFG_HARDWARE] = ASKED[i].hardware;
        cfg[PION_FFMPEG_RCFG_SURFACES] = ASKED[i].surfaces;
        int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
        EQ(h > 0 ? 0 : h, ASKED[i].rc);
        CHECK(h <= 0 || pion_ffmpeg_reader_close(h) == 0);
    }
    learn_film(open_surfaces(path, PICTURES, 0, 1), &film);
    walk_t x = {open_surfaces(path, PICTURES, 1, 1), &film, {0, 0}};
    int64_t s = next_picture(&x, 1), info[11];
    CHECK(s > 1);
    uint8_t *out = &(uint8_t){0};
    void *picture = &out, *hold = &out;
    // A handle is good for its own kind only.
    const int64_t others[] = {0, -1, x.h, s + 1};
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        out = &(uint8_t){0};
        picture = hold = &out;
        EQ(pion_ffmpeg_surface_rgba(others[i], &out, info), PION_FFMPEG_E_BAD_HANDLE);
        EQ(pion_ffmpeg_surface_borrow(others[i], &picture, &hold), PION_FFMPEG_E_BAD_HANDLE);
        CHECK(out == NULL && picture == NULL && hold == NULL);
        EQ(pion_ffmpeg_surface_close(others[i]), PION_FFMPEG_E_BAD_HANDLE);
    }
    EQ(pion_ffmpeg_reader_next_decoded(s, &out, info), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_surfaces(s), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_close(s), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_next_decoded(x.h, NULL, info), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_surface_rgba(s, NULL, info), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_surface_rgba(s, &out, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_surface_borrow(s, NULL, &hold), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_surface_borrow(s, &picture, NULL), PION_FFMPEG_E_BAD_ARG);
    pion_ffmpeg_surface_return(NULL);
    is_picture(s, &film, 0);
    close_surface(x.h, s, 0);
    if (av_find_input_format("yuv4mpegpipe") != NULL) { // What is too large as RGBA is too large.
        char wide[512];
        static const char dark[PION_FFMPEG_MAX_SIDE + 1];
        FILE *f = fopen(at(wide, "surface.y4m"), "wb");
        CHECK(f != NULL && fprintf(f, "YUV4MPEG2 W%d H1 F25:1 Ip A1:1 Cmono\nFRAME\n", (int)sizeof(dark)) > 0);
        CHECK(fwrite(dark, 1, sizeof(dark), f) == sizeof(dark) && fclose(f) == 0);
        int64_t large = open_surfaces(wide, PICTURES, 1, 1);
        EQ(pion_ffmpeg_reader_next_decoded(large, &out, info), PION_FFMPEG_E_LIMIT);
        CHECK(out == NULL && pion_ffmpeg_reader_surfaces(large) == 0);
        EQ(pion_ffmpeg_reader_close(large), 0);
        CHECK(unlink(wide) == 0);
    } else {
        printf("skipped: a surface that is too large, no Y4M in this build\n");
    }
    // No handle is left: that picture is lost, and said to be.
    static int64_t bells[4096];
    int n = 0;
    while ((bells[n] = pion_ffmpeg_bell_new()) > 0) {
        CHECK(++n < 4096);
    }
    EQ(bells[n], PION_FFMPEG_E_TABLE_FULL);
    EQ(next_picture(&x, 1), PION_FFMPEG_E_TABLE_FULL);
    EQ(pion_ffmpeg_reader_surfaces(x.h), 0);
    while (n > 0) {
        EQ(pion_ffmpeg_bell_close(bells[--n]), 0);
    }
    x.at[0]++;
    s = next_picture(&x, 1);
    CHECK(s > 1);
    close_surface(x.h, s, 0);
    EQ(pion_ffmpeg_reader_close(x.h), 0);
    CHECK(unlink(path) == 0);
    printf("ok refusals of surfaces\n");
}
#endif // !WITH_TSAN

#if defined(__APPLE__)
static void has_label(CVPixelBufferRef p, CFStringRef key, CFTypeRef want) {
    CFTypeRef got = CVBufferCopyAttachment(p, key, NULL);
    CHECK((got == NULL) == (want == NULL) && (got == NULL || CFEqual(got, want)));
    if (got != NULL) {
        CFRelease(got);
    }
}

// Some go by the colour space alone, so it has to be the one that the three words make.
static void has_space(CVPixelBufferRef p, CFStringRef primaries, CFStringRef transfer, CFStringRef matrix) {
    const void *keys[] = {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey, kCVImageBufferYCbCrMatrixKey};
    const void *words[] = {primaries, transfer, matrix};
    CFDictionaryRef three = CFDictionaryCreate(NULL, keys, words, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CGColorSpaceRef want = CVImageBufferCreateColorSpaceFromAttachments(three);
    CHECK(want != NULL);
    has_label(p, kCVImageBufferCGColorSpaceKey, want);
    CFRelease(want);
    CFRelease(three);
}

// What the picture says of its colours, which is all that a layer goes by: what the stream says, else the container, else
// what RGBA is made with.
static void test_surface_labels(void) {
    static const uint8_t display[24] = {0x33, 0xc2, 0x86, 0xc4, 0x1d, 0x4c, 0x0b, 0xb8, 0x84, 0xd0, 0x3e, 0x80,
                                        0x3d, 0x13, 0x40, 0x42, 0x00, 0x98, 0x96, 0x80, 0x00, 0x00, 0x00, 0x32};
    static const uint8_t level[4] = {0x03, 0xe8, 0x01, 0x90};
    const struct {
        int container; // for `make_tiny`
        const char *stream;
        CFStringRef primaries, transfer, matrix;
        int bright;
    } FILMS[] = {
        {0, "", kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunction_ITU_R_709_2, kCVImageBufferYCbCrMatrix_ITU_R_601_4, 0},
        {0, "colour_primaries=5:transfer_characteristics=6:matrix_coefficients=5", kCVImageBufferColorPrimaries_EBU_3213,
         kCVImageBufferTransferFunction_ITU_R_709_2, kCVImageBufferYCbCrMatrix_ITU_R_601_4, 0},
        {3, "", kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunction_ITU_R_709_2, kCVImageBufferYCbCrMatrix_ITU_R_709_2, 0},
        {1, "", kCVImageBufferColorPrimaries_ITU_R_2020, kCVImageBufferTransferFunction_ITU_R_2100_HLG, kCVImageBufferYCbCrMatrix_ITU_R_2020, 0},
        {2, "", kCVImageBufferColorPrimaries_ITU_R_2020, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ, kCVImageBufferYCbCrMatrix_ITU_R_2020, 1},
        {4, "", kCVImageBufferColorPrimaries_P3_D65, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ, kCVImageBufferYCbCrMatrix_ITU_R_2020, 0},
    };
    char tiny[512], path[512], filter[160];
    int seen = 0;
    for (int hevc = 0; hevc < 2; hevc++) {
        for (size_t i = 0; i < sizeof(FILMS) / sizeof(FILMS[0]); i++) {
            if (!can_stay(hevc) || (FILMS[i].container != 0 && !keeps_label(hevc))) {
                continue;
            }
            make_tiny(at(tiny, "surface.mp4"), hevc, 1, FILMS[i].container, 12800);
            snprintf(filter, sizeof(filter), "%s_metadata=%s", hevc ? "hevc" : "h264", FILMS[i].stream);
            EQ(copy_with(tiny, at(path, "surface-said.mp4"), PION_FFMPEG_COPY_ALL, "v", FILMS[i].stream[0] != 0 ? filter : "null"), 0);
            int64_t h = open_surfaces(path, PICTURES, 1, 1), info[11];
            uint8_t *out = NULL;
            for (int passed = 0, where = 0; passed < 2; passed++) { // the first picture, and once more on the way to the last
                if (passed) {
                    EQ(pion_ffmpeg_reader_seek(h, 60000000), 0);
                    EQ(pion_ffmpeg_reader_next_step(h, &out, info), 1);
                    EQ(info[0], PION_FFMPEG_KIND_PASSED);
                }
                void *picture = NULL, *hold = NULL;
                EQ(passed ? pion_ffmpeg_reader_passed(h, &out, info) : pion_ffmpeg_reader_next_decoded(h, &out, info), 1);
                EQ(pion_ffmpeg_surface_borrow(info[6], &picture, &hold), 0);
                where = passed ? where : ((const AVFrame *)hold)->format;
                EQ(((const AVFrame *)hold)->format, where); // in the memory of the same device
                CVPixelBufferRef p = picture;
                if (CFGetTypeID(p) == CVPixelBufferGetTypeID()) {
                    EQ(CVPixelBufferGetWidth(p), info[3]);
                    EQ(CVPixelBufferGetHeight(p), info[4]);
                    has_label(p, kCVImageBufferColorPrimariesKey, FILMS[i].primaries);
                    has_label(p, kCVImageBufferTransferFunctionKey, FILMS[i].transfer);
                    has_label(p, kCVImageBufferYCbCrMatrixKey, FILMS[i].matrix);
                    has_space(p, FILMS[i].primaries, FILMS[i].transfer, FILMS[i].matrix);
                    CFDataRef a = CFDataCreate(NULL, display, sizeof(display)), b = CFDataCreate(NULL, level, sizeof(level));
                    has_label(p, kCVImageBufferMasteringDisplayColorVolumeKey, FILMS[i].bright ? a : NULL);
                    has_label(p, kCVImageBufferContentLightLevelInfoKey, FILMS[i].bright ? b : NULL);
                    CFRelease(a);
                    CFRelease(b);
                    seen += passed;
                }
                pion_ffmpeg_surface_return(hold);
                close_surface(h, info[6], 0);
            }
            EQ(pion_ffmpeg_reader_close(h), 0);
            CHECK(unlink(path) == 0 && unlink(tiny) == 0);
        }
    }
    printf("ok what surfaces say of their colours, %d films\n", seen);
}
#endif
#endif
