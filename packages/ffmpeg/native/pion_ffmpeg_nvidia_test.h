// Cards of NVIDIA. Nearly all machines have none, nor has any of CI: they run `no_card`, and whoever changes something runs all
// of this by hand on one that has. Part of pion_ffmpeg_test.c. Cards and drivers that are there and will not do are in
// `pion_ffmpeg_driver_test.c`, and one that breaks is in `pion_ffmpeg_cuda_test.c`.

// Films of pictures that are known: above, eight fields; below, on black, thin lines, by which a picture shows that was moved by
// less than a pixel, and a white block that is one place further in each picture.
enum { FIELDS = 8, SHOTS = 32 };
static const int SHOWS[FIELDS][3] = {{0, 0, 0},             {1000, 1000, 1000},    {20000, 20000, 20000}, {65535, 65535, 65535},
                                     {40000, 30000, 20000}, {15000, 40000, 25000}, {20000, 25000, 45000}, {45000, 20000, 22000}};

TEST_FAST static void make_known(const char *path, const char *encoder, int w, int h, int transfer) {
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {
        [PION_FFMPEG_WCFG_VIDEO] = 1,   [PION_FFMPEG_WCFG_WIDTH] = w,          [PION_FFMPEG_WCFG_HEIGHT] = h, [PION_FFMPEG_WCFG_FPS_NUM] = FPS,
        [PION_FFMPEG_WCFG_FPS_DEN] = 1, [PION_FFMPEG_WCFG_VBITRATE] = 20000000, [PION_FFMPEG_WCFG_DEEP] = 1,   [PION_FFMPEG_WCFG_TRANSFER] = transfer};
    char names[64];
    int len = snprintf(names, sizeof(names), "matroska%c%c%s%c%c", 0, 0, encoder, 0, 0);
    int64_t out = writer(path, names, len + 1, cfg), size = (int64_t)w * h * 8;
    uint16_t *rgba = malloc((size_t)size);
    CHECK(out > 0 && rgba != NULL);
    for (int i = 0; i < SHOTS; i++) {
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int is_line = x == w / 4 || x == w / 4 + 1 || x == w / 2 + 1 || x == w / 2 + 2 || y == h * 5 / 8 || y == h * 5 / 8 + 1;
                int is_block = x * SHOTS / w == i;
                for (int k = 0; k < 4; k++) {
                    int v = y < h / 2 ? SHOWS[x * FIELDS / w][k % 3] : (y < h * 3 / 4 ? is_line : is_block) ? 65535 : 0;
                    rgba[((size_t)y * w + x) * 4 + k] = (uint16_t)(k == 3 ? 65535 : v);
                }
            }
        }
        EQ(pion_ffmpeg_writer_video(out, (const uint8_t *)rgba, size, -1), 1);
    }
    free(rgba);
    EQ(pion_ffmpeg_writer_finish(out), 0);
    EQ(pion_ffmpeg_writer_close(out), 0);
}

// All pictures of such a film are there, in their order, and the colours are right. Returns how far off the worst one is.
static int is_known(const char *path, int hardware, int w, int h, int transfer) {
    const int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {
        [PION_FFMPEG_RCFG_VIDEO] = 1, [PION_FFMPEG_RCFG_HARDWARE] = hardware, [PION_FFMPEG_RCFG_DEEP] = 1};
    char codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    int64_t info[16], r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg), len = 0;
    int n = 0, worst = 0;
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
    EQ(info[14], transfer);
    for (uint8_t *data = NULL; (len = pion_ffmpeg_reader_next(r, &data, info)) > 0; n++) {
        EQ(len, (int64_t)w * h * 8);
        const uint16_t *fields = (const uint16_t *)(const void *)data + (size_t)(h / 4) * w * 4;
        const uint16_t *blocks = (const uint16_t *)(const void *)data + (size_t)(h * 7 / 8) * w * 4;
        for (int i = 0; i < FIELDS * 3; i++) {
            int is = fields[(i / 3 * 2 + 1) * w / (2 * FIELDS) * 4 + i % 3], off = abs(is - SHOWS[i / 3][i % 3]);
            worst = FFMAX(worst, off);
            if (off > 1500) {
                fprintf(stderr, "%s of %s, picture %d, field %d, colour %d: ", pix, codec, n, i / 3, i % 3);
                EQ(is, SHOWS[i / 3][i % 3]);
            }
        }
        for (int i = 0; i < SHOTS; i++) {
            int is = blocks[(i * 2 + 1) * w / (2 * SHOTS) * 4 + 1];
            CHECK(i == n ? is > 25000 : is < 10000); // where it was a picture ago some encoders leave it half bright
        }
        pion_ffmpeg_free(data);
    }
    EQ(len, 0);
    EQ(n, SHOTS);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return worst;
}

// Each film is transcoded twice, by the same encoder: the pictures that the card decoded and scaled are those of the software.
static void known_there(const char *encoder, const char *to, int w, int h, int to_w, int to_h, int transfer, const int64_t *says) {
    int64_t on[4] = {-1, -1, -1, -1}, off[4] = {-1, -1, -1, -1};
    char from[512], soft[512], hard[512];
    int new_w = to_w > 0 ? to_w : w, new_h = to_h > 0 ? to_h : h;
    make_known(at(from, "card.mkv"), encoder, w, h, transfer);
    int worst[4] = {is_known(from, 0, w, h, transfer), is_known(from, 1, w, h, transfer), 0, 0};
    EQ(hw_tc_run(from, at(soft, "card_soft.mp4"), to, to_w, to_h, 0, NULL, NULL, off), 0);
    EQ(hw_tc_run(from, at(hard, "card_hard.mp4"), to, to_w, to_h, 1, NULL, NULL, on), 0);
    worst[2] = is_known(soft, 0, new_w, new_h, transfer);
    worst[3] = is_known(hard, 0, new_w, new_h, transfer);
    printf("%s %dx%d, transfer %d, to '%s' %dx%d: decode %d, scale %d, encode %d, zero copy %d; colours at most %d, %d, %d, %d of 65535 off\n",
           encoder, w, h, transfer, to, new_w, new_h, (int)on[0], (int)on[1], (int)on[2], (int)on[3], worst[0], worst[1], worst[2], worst[3]);
    for (int k = 0; k < 4 && says != NULL; k++) {
        EQ(on[k], says[k]);
        EQ(off[k], k == 2 ? says[k] : 0);
    }
    hw_tc_compare_all_frames(soft, hard, 1.5, 48);
    CHECK(unlink(from) == 0 && unlink(soft) == 0 && unlink(hard) == 0);
}

// One of two films that are transcoded at the same time.
typedef struct beside {
    const char *encoder; // of the film, and what it goes to
    int w, h, to_w, to_h, transfer;
    int64_t wants[4], says[4];
    char from[512], to[512];
    struct beside *other;
    int is_open; // its encoder, unless something failed
    int32_t st;
} beside_t;

// Goes on only once the other one's encoder is open as well.
static void *run_beside(void *arg) {
    beside_t *b = arg;
    int64_t info[4] = {0}, t = hw_tc_begin(b->from, b->to, b->encoder, "", "", b->to_w, b->to_h, 1, 0, NULL, NULL);
    int32_t st = t > 0 ? 1 : (int32_t)t;
    while (st == 1 && info[0] == 0) {
        st = pion_ffmpeg_transcode_step(t, 1, info);
    }
    if (st != 1 && t > 0) {
        pion_ffmpeg_strerror(st, t_hw_tc_said, sizeof(t_hw_tc_said));
    }
    __atomic_store_n(&b->is_open, 1, __ATOMIC_SEQ_CST); // after an error too, or the other one would wait for ever
    while (__atomic_load_n(&b->other->is_open, __ATOMIC_SEQ_CST) == 0) {
        sleep_ms(1);
    }
    b->st = st == 1 ? hw_tc_end(t, b->says) : st == 0 ? PION_FFMPEG_E_STATE : st; // one that is over by now proves nothing
    if (b->st != 0) {
        fprintf(stderr, "%s beside another: %s\n", b->encoder, t_hw_tc_said);
    }
    return NULL;
}

static void two_at_once(beside_t *two) {
    pthread_t threads[2];
    for (int i = 0; i < 2; i++) {
        make_known(at(two[i].from, i == 0 ? "beside0.mkv" : "beside1.mkv"), two[i].encoder, two[i].w, two[i].h, two[i].transfer);
        at(two[i].to, i == 0 ? "beside0.mp4" : "beside1.mp4");
        two[i].other = &two[1 - i];
    }
    for (int i = 0; i < 2; i++) {
        CHECK(pthread_create(&threads[i], NULL, run_beside, &two[i]) == 0);
    }
    for (int i = 0; i < 2; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    for (int i = 0; i < 2; i++) {
        const beside_t *b = &two[i];
        EQ(b->st, 0);
        int worst = is_known(b->to, 0, b->to_w, b->to_h, b->transfer);
        printf("%s %dx%d, transfer %d, to %dx%d beside another: decode %d, scale %d, encode %d, zero copy %d; colours at most %d of 65535 off\n",
               b->encoder, b->w, b->h, b->transfer, b->to_w, b->to_h, (int)b->says[0], (int)b->says[1], (int)b->says[2], (int)b->says[3], worst);
        for (int k = 0; k < 4; k++) {
            EQ(b->says[k], b->wants[k]);
        }
        CHECK(unlink(b->from) == 0 && unlink(b->to) == 0);
    }
}

// A film of 640x480 with that encoder: how opening it ended.
static int64_t opened_with(const char *encoder) {
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, 640, 480, FPS, 1, 0, 1};
    char path[512], names[64];
    int len = snprintf(names, sizeof(names), "mp4%c%c%s%c%c", 0, 0, encoder, 0, 0);
    int64_t w = writer(at(path, "theirs.mp4"), names, len + 1, cfg);
    if (w > 0) {
        EQ(pion_ffmpeg_writer_close(w), 0);
        CHECK(unlink(path) == 0);
    }
    CHECK(access(path, F_OK) != 0);
    return w;
}

static void on_card(void) {
    enum { PQ = PION_FFMPEG_TRANSFER_PQ, HLG = PION_FFMPEG_TRANSFER_HLG }; // these have 10 bits
    static const struct {
        const char *from; // the encoder of the film
        int w, h, transfer;
        const char *to; // the encoder that it goes to, "": nobody names one
        int to_w, to_h; // 0: as it is
        int64_t says[4];
    } ROWS[] = {
        {"h264_nvenc", 640, 360, 0, "h264_nvenc", 0, 0, {1, 0, 1, 1}},
        {"h264_nvenc", 640, 360, 0, "h264_nvenc", 320, 180, {1, 1, 1, 1}},
        {"h264_nvenc", 640, 360, 0, "hevc_nvenc", 1280, 720, {1, 1, 1, 1}},
        {"hevc_nvenc", 640, 360, 0, "h264_nvenc", 0, 0, {1, 1, 1, 1}}, // from 10 bits to 8
        {"hevc_nvenc", 3840, 2160, 0, "h264_nvenc", 1920, 1080, {1, 1, 1, 1}},
        {"hevc_nvenc", 3840, 2160, 0, "hevc_nvenc", 0, 0, {1, 0, 1, 1}},
        {"hevc_nvenc", 640, 360, PQ, "hevc_nvenc", 0, 0, {1, 0, 1, 1}},
        {"hevc_nvenc", 640, 360, HLG, "hevc_nvenc", 320, 180, {1, 1, 1, 1}},
        {"hevc_nvenc", 640, 360, PQ, "h264_nvenc", 0, 0, {1, 0, 1, 0}}, // which has 8
        {"mpeg4", 640, 360, 0, "h264_nvenc", 320, 180, {1, 1, 1, 1}},
        {"ffv1", 640, 360, 0, "h264_nvenc", 320, 180, {0, 0, 1, 0}}, // no card decodes that
        {"h264_nvenc", 640, 360, 0, "", 0, 0, {1, 0, 0, 0}},
        {"h264_nvenc", 640, 360, 0, "av1_nvenc", 320, 180, {1, 1, 1, 1}}, // which few cards have
        {"hevc_nvenc", 640, 360, PQ, "av1_nvenc", 0, 0, {1, 0, 1, 1}},
        {"av1_nvenc", 640, 360, HLG, "hevc_nvenc", 0, 0, {0, 0, 1, 0}}, // and which our builds decode in software
    };
    int has_av1 = opened_with("av1_nvenc") > 0;
    for (size_t i = 0; i < sizeof(ROWS) / sizeof(ROWS[0]); i++) {
        if (!has_av1 && (strcmp(ROWS[i].from, "av1_nvenc") == 0 || strcmp(ROWS[i].to, "av1_nvenc") == 0)) {
            continue;
        }
        int is_told = IS_OURS || (ROWS[i].to[0] != 0 && strcmp(ROWS[i].from, "av1_nvenc") != 0); // the system's goes its own ways
        known_there(ROWS[i].from, ROWS[i].to, ROWS[i].w, ROWS[i].h, ROWS[i].to_w, ROWS[i].to_h, ROWS[i].transfer,
                    is_told ? ROWS[i].says : NULL);
    }
    beside_t two[2] = {{.encoder = "h264_nvenc", .w = 1280, .h = 720, .to_w = 640, .to_h = 360, .wants = {1, 1, 1, 1}},
                       {.encoder = "hevc_nvenc", .w = 640, .h = 360, .to_w = 640, .to_h = 360, .transfer = PQ, .wants = {1, 0, 1, 1}}};
    two_at_once(two);
    printf("ok nvidia, a card with%s AV1\n", has_av1 ? "" : "out");
}

static void no_card(void) {
    static const char *const THEIRS[] = {"h264_nvenc", "hevc_nvenc", "av1_nvenc"};
    uint8_t *names = NULL;
    int64_t len = pion_ffmpeg_list(PION_FFMPEG_LIST_HWACCELS, &names);
    CHECK(len >= 0 && !(IS_OURS && list_has(names, len, "cuda")));
    pion_ffmpeg_free(names);
    for (int i = 0; i < 3; i++) {
        const char *encoder = THEIRS[i];
        int is_built = avcodec_find_encoder_by_name(encoder) != NULL;
#if defined(PION_FFMPEG_BUILD) && (defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__)))
        CHECK(is_built); // or none of this is looked at any more
#endif
        EQ(pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1), is_built && !IS_OURS);
        if (is_built) {
            char said[64];
            int64_t w = opened_with(encoder);
            snprintf(said, sizeof(said), "%s encodes on a card of NVIDIA, and this", encoder);
            CHECK(w < 0);
            WHY_HAS(w, IS_OURS ? PION_FFMPEG_E_NO_CODEC : w, said);
        }
    }
}

static void test_nvidia(void) {
    int is_there = has_cuda();
    if (!is_there) {
        no_card();
        if (has_all(PLAIN)) {
            // Here what a card has to pass is made in software, so that it goes on working.
            beside_t two[2] = {{.encoder = "mpeg4", .w = 320, .h = 180, .to_w = 160, .to_h = 90},
                               {.encoder = "mpeg2video", .w = 320, .h = 180, .to_w = 320, .to_h = 180}};
            known_there("mpeg4", "mpeg4", 320, 180, 0, 0, 0, NULL);
            two_at_once(two);
        }
    } else if (pion_ffmpeg_has_codec("h264_nvenc", 10, 1) && pion_ffmpeg_has_codec("hevc_nvenc", 10, 1)) {
        on_card();
    }
    printf("ok nvidia, %s a card\n", is_there ? "with" : "without");
}
