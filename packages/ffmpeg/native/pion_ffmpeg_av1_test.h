// AV1: a part of pion_ffmpeg_test.c, included there once, whose helpers it uses.

// One key picture of 64 x 64 in the shortest Matroska file, all of it Y 80, U 110, V 150 of BT.709: so that decoding is
// tested where nothing can encode it.
static const uint8_t AV1_FILE[] = {
    0x1A, 0x45, 0xDF, 0xA3, 0x87, 0x42, 0x82, 0x84, 'w', 'e', 'b', 'm',           // EBML, DocType
    0x18, 0x53, 0x80, 0x67, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,       // Segment
    0x16, 0x54, 0xAE, 0x6B, 0xB2, 0xAE, 0xB0,                                     // Tracks, TrackEntry
    0xD7, 0x81, 0x01, 0x73, 0xC5, 0x81, 0x01, 0x83, 0x81, 0x01,                   // number, UID, video
    0x86, 0x85, 'V', '_', 'A', 'V', '1',                                          //
    0x63, 0xA2, 0x94, 0x81, 0x00, 0x0C, 0x00,                                     // av1C
    0x0A, 0x0E, 0x02, 0x00, 0x00, 0x05, 0x55, 0x7F, 0xFC, 0x02, 0xF8, 0x10, 0x10, 0x10, 0x10, 0x40,
    0xE0, 0x86, 0xB0, 0x81, 0x40, 0xBA, 0x81, 0x40,                               // 64 x 64
    0x1F, 0x43, 0xB6, 0x75, 0xB0, 0xE7, 0x81, 0x00, 0xA3, 0xAB, 0x81, 0x00, 0x00, 0x80, // Cluster, SimpleBlock
    0x0A, 0x0E, 0x02, 0x00, 0x00, 0x05, 0x55, 0x7F, 0xFC, 0x6A, 0xF9, 0x90, 0x10, 0x10, 0x10, 0x40,
    0x32, 0x15, 0x10, 0x00, 0xBA, 0x82, 0x08, 0x20, 0x41, 0x01, 0x00, 0x00, 0x08, 0x00, 0x95, 0xD1, 0xEF, 0xAF, 0x2D, 0xB6, 0x7A,
    0xE1, 0x30,
};

enum { AV1_SIDE = 64, AV1_PICTURES = 4 };

static int near_to(const uint8_t *p, int r, int g, int b, int by) {
    return abs(p[0] - r) <= by && abs(p[1] - g) <= by && abs(p[2] - b) <= by && p[3] == 255;
}

static void test_av1_decode(void) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1}, info[9];
    int64_t r = pion_ffmpeg_reader_open_bytes(AV1_FILE, sizeof(AV1_FILE), cfg);
    if (r == PION_FFMPEG_E_NO_CODEC) { // an FFmpeg of somebody else: those of bundled/ all can
        CHECK(says_last(r, "no decoder for av1"));
        printf("skipped: AV1, no decoder\n");
        return;
    }
    CHECK(r > 0);
    uint8_t *p = NULL;
    EQ(pion_ffmpeg_reader_next(r, &p, info), AV1_SIDE * AV1_SIDE * 4);
    for (int i = 0; i < AV1_SIDE * AV1_SIDE; i++) {
        CHECK(near_to(p + 4 * i, 114, 67, 37, 2));
    }
    pion_ffmpeg_free(p);
    EQ(pion_ffmpeg_reader_next(r, &p, info), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    printf("ok AV1 is decoded\n");
}

// The same file said to be AVS3, which FFmpeg knows and has no decoder of its own for.
static void test_no_decoder(void) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1};
    uint8_t f[sizeof(AV1_FILE) + 1];
    size_t at_id = 0;
    while (memcmp(AV1_FILE + at_id, "V_AV1", 5) != 0) {
        at_id++;
    }
    memcpy(f, AV1_FILE, at_id);
    memcpy(f + at_id, "V_AVS3", 6);
    memcpy(f + at_id + 6, AV1_FILE + at_id + 5, sizeof(AV1_FILE) - at_id - 5);
    f[at_id - 1]++; // the lengths of the name, of the track and of the tracks
    static const uint8_t TRACKS[] = {0x16, 0x54, 0xAE, 0x6B, 0xB2, 0xAE, 0xB0};
    size_t k = 0;
    while (memcmp(f + k, TRACKS, sizeof(TRACKS)) != 0) {
        k++;
    }
    f[k + 4]++;
    f[k + 6]++;
    if (pion_ffmpeg_has_codec("libuavs3d", 9, 0)) {
        printf("skipped: a missing decoder, this FFmpeg has one for AVS3\n");
        return;
    }
    EQ(pion_ffmpeg_reader_open_bytes(f, sizeof(f), cfg), PION_FFMPEG_E_NO_CODEC);
    CHECK(says_last(PION_FFMPEG_E_NO_CODEC, "no decoder for avs3"));
    // The frames of `inspect_open` as well, and not the answer from before.
    const int64_t of[PION_FFMPEG_WCFG_CELLS] = {1, AV1_SIDE, AV1_SIDE, FPS, 1, 0, 1};
    char path[512];
    EQ(writer(at(path, "none.mp4"), NAMES("\0\0nosuch\0\0"), of), PION_FFMPEG_E_NO_CODEC);
    CHECK(says_last(PION_FFMPEG_E_NO_CODEC, "no encoder nosuch"));
    EQ(pion_ffmpeg_inspect_open(NULL, 0, f, sizeof(f), 1, -1, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0), PION_FFMPEG_E_NO_CODEC);
    CHECK(says_last(PION_FFMPEG_E_NO_CODEC, "no decoder for avs3"));
}

static void test_av1_encode(void) {
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, AV1_SIDE, AV1_SIDE, FPS, 1, 0, 1};
    static const struct {
        const char *file, *names;
        int64_t names_len;
    } to[] = {
        {"av1.webm", NAMES("\0\0libsvtav1\0\0crf=20\npreset=12\n")},
        {"av1.mp4", NAMES("\0\0libsvtav1\0\0crf=20\npreset=12\nsvtav1-params=lp=1\n")},
        {"av1.mkv", NAMES("\0\0libsvtav1\0yuv420p10le\0crf=20\npreset=12\nsvtav1-params=lp=1\n")},
    };
    static uint8_t rgba[AV1_SIDE * AV1_SIDE * 4];
    int has = pion_ffmpeg_has_codec("libsvtav1", 9, 1);
    char path[512];
    for (size_t k = 0; k < sizeof(to) / sizeof(to[0]); k++) {
        if (!takes(PLAIN, (int)k + 2, 3)) { // the first has as many threads as there are processors
            continue;
        }
        int64_t w = writer(at(path, to[k].file), to[k].names, to[k].names_len, cfg);
        if (!has) {
            EQ(w, PION_FFMPEG_E_NO_CODEC);
            CHECK(says_last(PION_FFMPEG_E_NO_CODEC, "`full`") && says_last(PION_FFMPEG_E_NO_CODEC, "slim-av1 <directory>"));
            no_trace(to[k].file);
            continue;
        }
        CHECK(w > 0);
        for (int i = 0; i < AV1_PICTURES; i++) {
            for (int j = 0; j < AV1_SIDE * AV1_SIDE; j++) {
                const uint8_t now[4] = {(uint8_t)(200 - 10 * i), (uint8_t)(40 + 10 * i), (uint8_t)(j % AV1_SIDE < 32 ? 60 : 160), 255};
                memcpy(rgba + 4 * j, now, 4);
            }
            EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        int64_t r = reader(path, 1, 0), info[9], n;
        CHECK(r > 0);
        uint8_t *p = NULL;
        int got = 0;
        while ((n = pion_ffmpeg_reader_next(r, &p, info)) > 0) {
            EQ(n, (int64_t)sizeof(rgba));
            CHECK(near_to(p + 4 * (30 * AV1_SIDE + 10), 200 - 10 * got, 40 + 10 * got, 60, 8));
            CHECK(near_to(p + 4 * (30 * AV1_SIDE + 54), 200 - 10 * got, 40 + 10 * got, 160, 8));
            pion_ffmpeg_free(p);
            got++;
        }
        EQ(n, 0);
        EQ(got, AV1_PICTURES);
        EQ(pion_ffmpeg_reader_close(r), 0);
        CHECK(unlink(path) == 0);
    }
    static const struct {
        const char *names;
        int64_t names_len, want;
    } lists[] = {{NAMES("\0\0libsvtav1\0\0preset=12\nsvtav1-params=lp=1\n"), 0},
                 {NAMES("\0\0libsvtav1\0\0preset=12\nsvtav1-params=lpp=2\n"), PION_FFMPEG_E_BAD_OPTION},
                 {NAMES("\0\0libsvtav1\0\0preset=12\nerr_detect=0\nsvtav1-params=lpp=2\n"), PION_FFMPEG_E_BAD_OPTION},
                 {NAMES("\0\0libsvtav1\0\0preset=12\nerr_detect=-explode\nsvtav1-params=lpp=2\n"), PION_FFMPEG_E_BAD_OPTION},
                 {NAMES("\0\0libsvtav1\0\0preset=12\nerr_detect=crccheck\nsvtav1-params=lp=1\n"), 0},
                 {NAMES("\0\0libsvtav1\0\0preset=12\nprofile=2\nsvtav1-params=lp=1\n"), AVERROR(EINVAL)}, // not the list's fault
                 {NAMES("\0\0libsvtav1\0\0preset=12\nsvtav1-params=lp=1:lp=many\n"), PION_FFMPEG_E_BAD_OPTION}};
    for (size_t k = 0; has && k < sizeof(lists) / sizeof(lists[0]); k++) { // FFmpeg only warns, and goes on without it
        if (!takes(ASAN, (int)k, 4)) { // only that one sees what an encoder that does not open leaves behind
            continue;
        }
        int64_t w = writer(at(path, "av1.mp4"), lists[k].names, lists[k].names_len, cfg);
        EQ(w > 0 ? 0 : w, lists[k].want);
        if (w > 0) {
            EQ(pion_ffmpeg_writer_close(w), 0); // before the first picture, too
            CHECK(unlink(path) == 0);
        }
        no_trace("av1.mp4");
    }
    static const struct {
        int width, height;
    } small[] = {{2, 2}, {8, 8}, {16, 16}, {62, 64}, {128, 30}};
    for (size_t k = 0; has && k < sizeof(small) / sizeof(small[0]); k++) { // SVT-AV1 4 would write beyond its memory
        if (!takes(PLAIN, (int)k, 3)) {
            continue;
        }
        const int64_t of[PION_FFMPEG_WCFG_CELLS] = {1, small[k].width, small[k].height, FPS, 1, 0, 1};
        EQ(writer(at(path, "av1.mp4"), NAMES("\0\0libsvtav1\0\0"), of), PION_FFMPEG_E_BAD_ARG);
        EQ(writer(at(path, "av1.mp4"), NAMES("\0\0libsvtav1\0\0svtav1-params=lp=2\n"), of), PION_FFMPEG_E_BAD_ARG);
        no_trace("av1.mp4");
    }
    if (has) { // an encoder that never got a picture ends as well: SVT-AV1 1.4 by itself does not
        EQ(writer(at(path, "none/av1.mp4"), NAMES("\0\0libsvtav1\0\0preset=12\nsvtav1-params=lp=1\n"), cfg), AVERROR(ENOENT));
        int64_t w = writer(at(path, "av1.mp4"), NAMES("\0\0libsvtav1\0\0preset=12\nsvtav1-params=lp=1\n"), cfg);
        CHECK(w > 0);
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        CHECK(unlink(path) == 0);
    }
    printf(has ? "ok AV1 is encoded\n" : "skipped: AV1, no encoder, which is said\n");
}

// Every NO_CODEC names what is missing, never what an earlier one was about.
static void test_no_codec(void) {
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1};
    char path[512];
    at(path, "none.mkv");
    EQ(writer(path, NAMES("\0\0no_such_encoder\0\0"), cfg), PION_FFMPEG_E_NO_CODEC);
    CHECK(says_last(PION_FFMPEG_E_NO_CODEC, "no encoder no_such_encoder"));
    EQ(writer(at(path, "none.srt"), NAMES("\0\0\0\0"), cfg), PION_FFMPEG_E_NO_CODEC);
    CHECK(says_last(PION_FFMPEG_E_NO_CODEC, "name one"));
}
