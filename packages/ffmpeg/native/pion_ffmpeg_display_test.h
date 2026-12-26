// Tests for display rotation & mirroring (pion_ffmpeg_display.h). Included by `pion_ffmpeg_test.c`.

#ifndef PION_FFMPEG_DISPLAY_TEST_H
#define PION_FFMPEG_DISPLAY_TEST_H

static void disp_check_info(const char *path, int upright, int64_t want_rot, int64_t want_mir, int64_t want_w, int64_t want_h) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, upright};
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(r > 0);
    int64_t info[16] = {0};
    char codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
    EQ(info[1], want_w);
    EQ(info[2], want_h);
    EQ(info[7], want_rot);
    EQ(info[15], want_mir);
    EQ(pion_ffmpeg_reader_close(r), 0);
}

static int32_t disp_remux(const char *src, const char *dst, const char *fmt, int32_t rot, int32_t mir) {
    int64_t h = pion_ffmpeg_remux_open(dst, (int64_t)strlen(dst), fmt, (int64_t)strlen(fmt), PION_FFMPEG_COPY_ALL, NULL, 0, 0);
    if (h < 0) {
        return (int32_t)h;
    }
    int64_t actual = 0;
    int32_t rc = pion_ffmpeg_remux_add(h, src, (int64_t)strlen(src), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, &actual);
    if (rc == 0 && (rot != -1 || mir != -1)) {
        void *x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        rc = pion_ffmpeg_extras_display(x, rot, mir);
        if (rc == 0) {
            rc = pion_ffmpeg_remux_extras(h, x);
        } else {
            pion_ffmpeg_extras_free(x);
        }
    }
    if (rc == 0) {
        rc = pion_ffmpeg_remux_start(h);
    }
    int64_t prog[4] = {0};
    while (rc == 0) {
        rc = pion_ffmpeg_remux_step(h, 500, prog);
        if (rc == 0 && prog[2] != 0) {
            break;
        }
    }
    int32_t crc = pion_ffmpeg_remux_close(h);
    return rc != 0 ? rc : crc;
}

static void test_display_matrix(void) {
    char src[512], out[512], out2[512], bad[512];
    at(src, "disp_src.mp4");
    at(out, "disp_out.mp4");
    at(out2, "disp_out2.mp4");
    at(bad, "disp_bad.avi");

    // Create a 64x48 asymmetric video (4 distinct quadrants: R, G, B, Y).
    {
        char names[] = "mp4\0\0mpeg4\0\0";
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 64, 48, 25, 1, 0, 1, 0, 0, 0};
        static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
        int64_t w = pion_ffmpeg_writer_open_with(NULL, src, (int64_t)strlen(src), NULL, 0, 0, 0, names, (int64_t)sizeof(names),
                                                 cfg, NULL, 0, cells, NULL, 0);
        CHECK(w > 0);
        uint8_t rgba[64 * 48 * 4];
        for (int y = 0; y < 48; y++) {
            for (int x = 0; x < 64; x++) {
                size_t p = ((size_t)y * 64u + (size_t)x) * 4u;
                int right = x >= 32, bot = y >= 24;
                rgba[p + 0] = (!right && !bot) ? 230 : (right && bot) ? 230 : 20;
                rgba[p + 1] = (right && !bot) ? 230 : (right && bot) ? 230 : 20;
                rgba[p + 2] = (!right && bot) ? 230 : 20;
                rgba[p + 3] = 255;
            }
        }
        for (int i = 0; i < 6; i++) {
            EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
    }

    // 1) All 8 orientations (4 rotations x 2 mirrored) in MP4, MOV, and MKV (FFmpeg >= 6.0).
    static const struct {
        const char *ext, *fmt;
    } FMTS[] = {
        {"mp4", "mp4"},
        {"mov", "mov"},
#if LIBAVFORMAT_VERSION_MAJOR >= 60
        {"mkv", "matroska"},
#endif
    };
    static const int ROTS[4] = {0, 90, 180, 270};
    for (size_t fi = 0; fi < sizeof(FMTS) / sizeof(FMTS[0]); fi++) {
        char fpath[512];
        snprintf(fpath, sizeof(fpath), "%s/disp_all.%s", g_dir, FMTS[fi].ext);
        for (int r = 0; r < 4; r++) {
            for (int m = 0; m < 2; m++) {
                EQ(disp_remux(src, fpath, FMTS[fi].fmt, ROTS[r], m), 0);
                // Stored (upright=0): coded 64x48, rotation=ROTS[r], mirrored=m.
                disp_check_info(fpath, 0, ROTS[r], m, 64, 48);
                // Upright (upright=1): swapped dims for 90/270, rotation=0, mirrored=0.
                int64_t uw = (ROTS[r] == 90 || ROTS[r] == 270) ? 48 : 64;
                int64_t uh = (ROTS[r] == 90 || ROTS[r] == 270) ? 64 : 48;
                disp_check_info(fpath, 1, 0, 0, uw, uh);
                unlink(fpath);
            }
        }
    }

    // 2) Partial override: unspecified field keeps input's value.
    EQ(disp_remux(src, out, "mp4", 90, 1), 0);
    disp_check_info(out, 0, 90, 1, 64, 48);
    // Change only rotation -> mirrored stays 1.
    EQ(disp_remux(out, out2, "mp4", 270, -1), 0);
    disp_check_info(out2, 0, 270, 1, 64, 48);
    // Change only mirrored -> rotation stays 270.
    EQ(disp_remux(out2, out, "mp4", -1, 0), 0);
    disp_check_info(out, 0, 270, 0, 64, 48);
    // Clear both -> (0, 0).
    EQ(disp_remux(out, out2, "mp4", 0, 0), 0);
    disp_check_info(out2, 0, 0, 0, 64, 48);

    // 3) Refusals before file creation: bad angle, unsupported container, Writer.
    {
        void *x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_display(x, 45, -1), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_extras_display(x, -90, -1), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_extras_display(x, 360, -1), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_extras_display(x, -1, 2), PION_FFMPEG_E_BAD_ARG);
        pion_ffmpeg_extras_free(x);

        unlink(bad);
        EQ(disp_remux(src, bad, "avi", 90, 0), PION_FFMPEG_E_CONTAINER);
        CHECK(access(bad, F_OK) != 0);

        char bad_ts[512];
        at(bad_ts, "disp_bad.ts");
        unlink(bad_ts);
        EQ(disp_remux(src, bad_ts, "mpegts", 90, 0), PION_FFMPEG_E_CONTAINER);
        CHECK(access(bad_ts, F_OK) != 0);

        // Writer with display matrix -> BAD_ARG, file not created.
        char bad_w[512];
        at(bad_w, "disp_bad_w.mp4");
        unlink(bad_w);
        x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_display(x, 90, 0), 0);
        char names[] = "mp4\0\0mpeg4\0\0";
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 64, 48, 25, 1, 0, 1, 0, 0, 0};
        static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
        EQ(pion_ffmpeg_writer_open_with(x, bad_w, (int64_t)strlen(bad_w), NULL, 0, 0, 0, names, (int64_t)sizeof(names), cfg,
                                        NULL, 0, cells, NULL, 0),
           PION_FFMPEG_E_BAD_ARG);
        CHECK(access(bad_w, F_OK) != 0);
    }

    unlink(src);
    unlink(out);
    unlink(out2);
    printf("ok display matrix\n");
}

#endif
