// Tests for hardware-accelerated transcoding (pion_ffmpeg_transcode.h). Included by `pion_ffmpeg_test.c`.

#ifndef PION_FFMPEG_HW_TC_TEST_H
#define PION_FFMPEG_HW_TC_TEST_H

#if defined(PION_FFMPEG_TESTING)
void pion_ffmpeg_test_tc_hw_fails(int frame);
#endif

static int32_t hw_tc_make_bars_clip(const char *path, const char *venc, int w, int h, int frames, int transfer,
                                    const char *vopts) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {0};
    cfg[PION_FFMPEG_WCFG_VIDEO] = 1;
    cfg[PION_FFMPEG_WCFG_WIDTH] = w;
    cfg[PION_FFMPEG_WCFG_HEIGHT] = h;
    cfg[PION_FFMPEG_WCFG_FPS_NUM] = 30;
    cfg[PION_FFMPEG_WCFG_FPS_DEN] = 1;
    cfg[PION_FFMPEG_WCFG_VBITRATE] = 4000000;
    cfg[PION_FFMPEG_WCFG_TRANSFER] = transfer;
    char names[256];
    int nlen = 0;
    memcpy(names + nlen, "mp4", 4);
    nlen += 4;
    names[nlen++] = 0; // container options
    memcpy(names + nlen, venc, strlen(venc) + 1);
    nlen += (int)strlen(venc) + 1;
    names[nlen++] = 0; // pixel_format
    if (vopts != NULL && vopts[0] != 0) {
        memcpy(names + nlen, vopts, strlen(vopts) + 1);
        nlen += (int)strlen(vopts) + 1;
    } else {
        names[nlen++] = 0; // video options
    }
    int64_t cells[2] = {0, 0};
    int64_t wr = pion_ffmpeg_writer_open(path, (int64_t)strlen(path), names, nlen, cfg, "", 0, cells, NULL, 0);
    if (wr <= 0) {
        return (int32_t)wr;
    }
    uint8_t *rgba = calloc((size_t)w * (size_t)h * 4, 1);
    CHECK(rgba != NULL);
    static const uint8_t bars[8][3] = {
        {235, 235, 235}, {235, 235, 16}, {16, 235, 235}, {16, 235, 16},
        {235, 16, 235},  {235, 16, 16},  {16, 16, 235},  {16, 16, 16},
    };
    // Top half: 8 color bars. Bottom half: dark background with 2px white vertical & horizontal lines.
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            size_t off = ((size_t)y * (size_t)w + (size_t)x) * 4;
            if (y < h / 2) {
                int bi = (x * 8) / w;
                rgba[off + 0] = bars[bi][0];
                rgba[off + 1] = bars[bi][1];
                rgba[off + 2] = bars[bi][2];
            } else {
                int on = (x == 80 || x == 81 || x == 161 || x == 162 || y == (h * 3) / 4 || y == (h * 3) / 4 + 1);
                uint8_t v = on ? 235 : 16;
                rgba[off + 0] = v;
                rgba[off + 1] = v;
                rgba[off + 2] = v;
            }
            rgba[off + 3] = 255;
        }
    }
    int32_t rc = 0;
    for (int i = 0; i < frames && rc >= 0; i++) {
        // Vary one corner pixel slightly per frame so frames are distinct.
        rgba[0] = (uint8_t)(200 + (i % 35));
        rc = pion_ffmpeg_writer_video(wr, rgba, (int64_t)w * (int64_t)h * 4, (int64_t)i * 1000000 / 30);
    }
    int32_t fc = pion_ffmpeg_writer_finish(wr);
    int32_t cc = pion_ffmpeg_writer_close(wr);
    free(rgba);
    return rc < 0 ? rc : fc != 0 ? fc : cc;
}

static int32_t hw_tc_run_threads(const char *in_path, const char *out_path, const char *venc, int w, int h, int hw_on,
                                 int threads, const char *vfilter, const char *graph, int64_t hw_out[4]) {
    int64_t t = pion_ffmpeg_transcode_open(threads);
    if (t <= 0) {
        return (int32_t)t;
    }
    int32_t rc = pion_ffmpeg_transcode_input(t, in_path, (int64_t)strlen(in_path), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, "", 0);
    if (rc == 0 && hw_on) {
        rc = pion_ffmpeg_transcode_set_hardware(t, 0, 1);
    }
    int64_t ocfg[PION_FFMPEG_WCFG_CELLS] = {0};
    ocfg[PION_FFMPEG_WCFG_VIDEO] = 1;
    ocfg[PION_FFMPEG_WCFG_WIDTH] = w;
    ocfg[PION_FFMPEG_WCFG_HEIGHT] = h;
    ocfg[PION_FFMPEG_WCFG_VBITRATE] = 4000000;
    char onames[128];
    int nlen = 0;
    const char *fmt = strcmp(venc, "ffv1") == 0 ? "matroska" : "mp4";
    memcpy(onames + nlen, fmt, strlen(fmt) + 1);
    nlen += (int)strlen(fmt) + 1;
    onames[nlen++] = 0; // container options
    memcpy(onames + nlen, venc, strlen(venc) + 1);
    nlen += (int)strlen(venc) + 1;
    onames[nlen++] = 0; // pixel_format
    onames[nlen++] = 0; // video options
    char omaps[128];
    int mlen = 0;
    if (vfilter != NULL && vfilter[0] != 0) {
        memcpy(omaps + mlen, vfilter, strlen(vfilter) + 1);
        mlen += (int)strlen(vfilter) + 1;
    } else {
        omaps[mlen++] = 0;
    }
    omaps[mlen++] = 0; // audio filter
    int64_t ocells[2] = {0, 0};
    if (rc == 0) {
        rc = pion_ffmpeg_transcode_output(NULL, t, out_path, (int64_t)strlen(out_path), 0, onames, nlen, ocfg, omaps, mlen,
                                          "", 0, ocells, NULL, 0, 0);
    }
    if (rc == 0) {
        if (graph != NULL && graph[0] != 0) {
            rc = pion_ffmpeg_transcode_start(t, graph, (int64_t)strlen(graph) + 1, 0);
        } else {
            rc = pion_ffmpeg_transcode_start(t, "", 1, 0);
        }
    }
    int64_t info[4] = {0};
    int32_t st = rc == 0 ? 1 : rc;
    while (st == 1) {
        st = pion_ffmpeg_transcode_step(t, 1000, info);
    }
    if (hw_out != NULL) {
        pion_ffmpeg_transcode_hardware(t, hw_out);
    }
    pion_ffmpeg_transcode_close(t);
    return st;
}

static int32_t hw_tc_run(const char *in_path, const char *out_path, const char *venc, int w, int h, int hw_on,
                         const char *vfilter, const char *graph, int64_t hw_out[4]) {
    return hw_tc_run_threads(in_path, out_path, venc, w, h, hw_on, 0, vfilter, graph, hw_out);
}

static void hw_tc_compare_all_frames(const char *path_a, const char *path_b, double max_mean_allowed, int max_diff_allowed) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    int64_t ra = pion_ffmpeg_reader_open(path_a, (int64_t)strlen(path_a), cfg);
    int64_t rb = pion_ffmpeg_reader_open(path_b, (int64_t)strlen(path_b), cfg);
    CHECK(ra > 0 && rb > 0);
    int count = 0;
    for (;;) {
        uint8_t *ba = NULL, *bb = NULL;
        int64_t ia[9] = {0}, ib[9] = {0};
        int64_t na = pion_ffmpeg_reader_next(ra, &ba, ia);
        int64_t nb = pion_ffmpeg_reader_next(rb, &bb, ib);
        EQ(na, nb);
        if (na <= 0) {
            break;
        }
        EQ(ia[1], ib[1]); // PTS must match exactly
        EQ(ia[3], ib[3]); // width
        EQ(ia[4], ib[4]); // height
        int max_d = 0;
        int64_t sum_d = 0;
        for (int64_t k = 0; k < na; k++) {
            int d = (int)ba[k] - (int)bb[k];
            if (d < 0) d = -d;
            sum_d += d;
            if (d > max_d) max_d = d;
        }
        double mean_d = (double)sum_d / (double)na;
        if (mean_d > max_mean_allowed || max_d > max_diff_allowed) {
            fprintf(stderr, "hw_tc_compare_all_frames(%s vs %s) frame %d: mean=%.3f (allowed %.3f) max_d=%d (allowed %d)\n",
                    path_a, path_b, count, mean_d, max_mean_allowed, max_d, max_diff_allowed);
        }
        CHECK(mean_d <= max_mean_allowed);
        CHECK(max_d <= max_diff_allowed);
        pion_ffmpeg_free(ba);
        pion_ffmpeg_free(bb);
        count++;
    }
    CHECK(count >= 25);
    EQ(pion_ffmpeg_reader_close(ra), 0);
    EQ(pion_ffmpeg_reader_close(rb), 0);
}

static void test_transcode_hardware(void) {
    char src[512], dst_sw[512], dst_hw[512], dst_fb[512], dst_sc_sw[512], dst_sc_hw[512], dst_flt[512];
    at(src, "hw_tc_src.mp4");
    at(dst_sw, "hw_tc_sw.mp4");
    at(dst_hw, "hw_tc_hw.mp4");
    at(dst_fb, "hw_tc_fb.mp4");
    at(dst_sc_sw, "hw_tc_sc_sw.mp4");
    at(dst_sc_hw, "hw_tc_sc_hw.mp4");
    at(dst_flt, "hw_tc_flt.mp4");

    // Pick an available H.264 encoder (prefer VideoToolbox on macOS so zero-copy is exercised in CI).
    const char *venc = NULL;
    int expect_vt_zc = 0;
#if defined(__APPLE__)
    if (pion_ffmpeg_has_codec("h264_videotoolbox", 17, 1)) {
        venc = "h264_videotoolbox";
        expect_vt_zc = 1;
    }
#endif
    if (venc == NULL && pion_ffmpeg_has_codec("libopenh264", 11, 1)) {
        venc = "libopenh264";
    }
    if (venc == NULL) {
        venc = "mpeg4";
    }

    EQ(hw_tc_make_bars_clip(src, venc, 320, 180, 30, PION_FFMPEG_TRANSFER_SDR, NULL), 0);

    // 1. Hardware::Off vs Hardware::Auto (same size)
    int64_t hw_off[4] = {-1, -1, -1, -1};
    EQ(hw_tc_run(src, dst_sw, venc, 0, 0, 0, NULL, NULL, hw_off), 0);
    EQ(hw_off[0], 0); // decode
    EQ(hw_off[1], 0); // scale
    EQ(hw_off[3], 0); // zero_copy

    int64_t hw_on[4] = {-1, -1, -1, -1};
    EQ(hw_tc_run(src, dst_hw, venc, 0, 0, 1, NULL, NULL, hw_on), 0);
    if (expect_vt_zc) {
        EQ(hw_on[0], 1);
        EQ(hw_on[1], 0);
        EQ(hw_on[2], 1);
        EQ(hw_on[3], 1);
    }

    // 2. Scaled transcode (320x180 -> 160x90): verify color bars & alignment match SW.
    int64_t hw_sc_sw[4] = {0}, hw_sc_hw[4] = {0};
    EQ(hw_tc_run(src, dst_sc_sw, venc, 160, 90, 0, NULL, NULL, hw_sc_sw), 0);
    EQ(hw_tc_run(src, dst_sc_hw, venc, 160, 90, 1, NULL, NULL, hw_sc_hw), 0);
#if defined(__APPLE__)
    // VideoToolbox scale_vt is disabled due to +0.12..+0.38 px sub-pixel shift.
    EQ(hw_sc_hw[1], 0);
#endif
    hw_tc_compare_all_frames(dst_sc_sw, dst_sc_hw, 1.5, 48);

    // 3. User filter forces download to CPU RAM (zero_copy == 0).
    int64_t hw_flt[4] = {-1, -1, -1, -1};
    EQ(hw_tc_run(src, dst_flt, venc, 0, 0, 1, "hflip", NULL, hw_flt), 0);
    EQ(hw_flt[3], 0);

#if defined(PION_FFMPEG_TESTING)
    // 4. Mid-stream HW decode failure falls back to SW seamlessly with identical frames & PTS
    //    (mid-clip, GOP tail near EOF, and second GOP under multi-threaded SW decode, lossless ffv1 comparison).
    if (hw_on[0] == 1) {
        static const int fail_frames[2] = {10, 25};
        for (int fi = 0; fi < 2; fi++) {
            int64_t hw_fb[4] = {0};
            pion_ffmpeg_test_tc_hw_fails(fail_frames[fi]);
            EQ(hw_tc_run(src, dst_fb, venc, 0, 0, 1, NULL, NULL, hw_fb), 0);
            pion_ffmpeg_test_tc_hw_fails(-1);
            hw_tc_compare_all_frames(dst_hw, dst_fb, 1.0, 48);
        }
        // 60-frame B-frame clip (g=60, bf=2) transcoded to lossless ffv1: fail@50 and fail@58 with threads=0 and threads=1.
        // 120-frame 2-GOP B-frame clip (g=60, bf=2): fail@110 with threads=0 and threads=1.
        char src_b60[512], src_b120[512], dst_sw_ffv1[512], dst_fb_ffv1[512];
        at(src_b60, "hw_tc_b60.mp4");
        at(src_b120, "hw_tc_b120.mp4");
        at(dst_sw_ffv1, "hw_tc_long_sw.mkv");
        at(dst_fb_ffv1, "hw_tc_long_fb.mkv");
        const char *b_enc = pion_ffmpeg_has_codec("hevc_videotoolbox", 17, 1) ? "hevc_videotoolbox" : venc;
        const char *b_opts = (strcmp(b_enc, "hevc_videotoolbox") == 0 || strcmp(b_enc, "mpeg4") == 0) ? "g=60\nbf=2" : "g=60";
        EQ(hw_tc_make_bars_clip(src_b60, b_enc, 160, 90, 60, PION_FFMPEG_TRANSFER_SDR, b_opts), 0);
        EQ(hw_tc_make_bars_clip(src_b120, b_enc, 160, 90, 120, PION_FFMPEG_TRANSFER_SDR, b_opts), 0);
        int64_t dummy_hw[4] = {0};
        EQ(hw_tc_run_threads(src_b60, dst_sw_ffv1, "ffv1", 0, 0, 0, 0, NULL, NULL, dummy_hw), 0);
        static const int b60_fails[2] = {50, 58};
        for (int ti = 0; ti < 2; ti++) {
            int th = ti == 0 ? 0 : 1;
            for (int fi = 0; fi < 2; fi++) {
                pion_ffmpeg_test_tc_hw_fails(b60_fails[fi]);
                EQ(hw_tc_run_threads(src_b60, dst_fb_ffv1, "ffv1", 0, 0, 1, th, NULL, NULL, dummy_hw), 0);
                pion_ffmpeg_test_tc_hw_fails(-1);
                hw_tc_compare_all_frames(dst_sw_ffv1, dst_fb_ffv1, 0.0, 0);
            }
        }
        EQ(hw_tc_run_threads(src_b120, dst_sw_ffv1, "ffv1", 0, 0, 0, 0, NULL, NULL, dummy_hw), 0);
        for (int ti = 0; ti < 2; ti++) {
            int th = ti == 0 ? 0 : 1;
            pion_ffmpeg_test_tc_hw_fails(110);
            EQ(hw_tc_run_threads(src_b120, dst_fb_ffv1, "ffv1", 0, 0, 1, th, NULL, NULL, dummy_hw), 0);
            pion_ffmpeg_test_tc_hw_fails(-1);
            hw_tc_compare_all_frames(dst_sw_ffv1, dst_fb_ffv1, 0.0, 0);
        }
        unlink(src_b60);
        unlink(src_b120);
        unlink(dst_sw_ffv1);
        unlink(dst_fb_ffv1);
    }
#endif

    // 5. Device filters in user filter/graph are still refused.
    static const char *const dev_filters[] = {"scale_vt", "scale_cuda", "scale_vaapi"};
    for (int i = 0; i < 3; i++) {
        char tmp_out[512], spec[64];
        at(tmp_out, "hw_tc_refused.mp4");
        snprintf(spec, sizeof(spec), "%s=160:90", dev_filters[i]);
        int32_t rc = hw_tc_run(src, tmp_out, venc, 0, 0, 1, spec, NULL, NULL);
        if (avfilter_get_by_name(dev_filters[i]) != NULL) {
            EQ(rc, PION_FFMPEG_E_FILTER_REFUSED);
        } else {
            CHECK(rc < 0);
        }
        unlink(tmp_out);
    }

    // 6. Invalid hardware index / value rejected.
    {
        int64_t t = pion_ffmpeg_transcode_open(0);
        CHECK(t > 0);
        EQ(pion_ffmpeg_transcode_set_hardware(t, 0, 1), PION_FFMPEG_E_BAD_ARG); // no input 0 yet
        EQ(pion_ffmpeg_transcode_input(t, src, (int64_t)strlen(src), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, "", 0), 0);
        EQ(pion_ffmpeg_transcode_set_hardware(t, 0, 2), PION_FFMPEG_E_BAD_ARG); // invalid value
        EQ(pion_ffmpeg_transcode_set_hardware(t, 1, 1), PION_FFMPEG_E_BAD_ARG); // out of range
        pion_ffmpeg_transcode_close(t);
    }

    // 7. Mid-stream resolution change (concatenated MPEG-TS 320x180 -> 240x136) succeeds and matches SW.
    {
        char ts1[512], ts2[512], ts_cat[512], res_sw[512], res_hw[512];
        at(ts1, "hw_tc_res1.ts");
        at(ts2, "hw_tc_res2.ts");
        at(ts_cat, "hw_tc_res_cat.ts");
        at(res_sw, "hw_tc_res_sw.mp4");
        at(res_hw, "hw_tc_res_hw.mp4");
        // Write two MPEG-TS clips of different sizes and concatenate their raw bytes.
        int64_t cfg1[PION_FFMPEG_WCFG_CELLS] = {0}, cfg2[PION_FFMPEG_WCFG_CELLS] = {0};
        cfg1[PION_FFMPEG_WCFG_VIDEO] = 1; cfg1[PION_FFMPEG_WCFG_WIDTH] = 320; cfg1[PION_FFMPEG_WCFG_HEIGHT] = 180;
        cfg1[PION_FFMPEG_WCFG_FPS_NUM] = 30; cfg1[PION_FFMPEG_WCFG_FPS_DEN] = 1; cfg1[PION_FFMPEG_WCFG_VBITRATE] = 2000000;
        cfg2[PION_FFMPEG_WCFG_VIDEO] = 1; cfg2[PION_FFMPEG_WCFG_WIDTH] = 240; cfg2[PION_FFMPEG_WCFG_HEIGHT] = 136;
        cfg2[PION_FFMPEG_WCFG_FPS_NUM] = 30; cfg2[PION_FFMPEG_WCFG_FPS_DEN] = 1; cfg2[PION_FFMPEG_WCFG_VBITRATE] = 2000000;
        char tnames[128];
        int tn = 0;
        memcpy(tnames + tn, "mpegts", 7); tn += 7;
        tnames[tn++] = 0;
        memcpy(tnames + tn, venc, strlen(venc) + 1); tn += (int)strlen(venc) + 1;
        tnames[tn++] = 0; tnames[tn++] = 0;
        int64_t tcells[2] = {0, 0};
        int64_t w1 = pion_ffmpeg_writer_open(ts1, (int64_t)strlen(ts1), tnames, tn, cfg1, "", 0, tcells, NULL, 0);
        int64_t w2 = pion_ffmpeg_writer_open(ts2, (int64_t)strlen(ts2), tnames, tn, cfg2, "", 0, tcells, NULL, 0);
        CHECK(w1 > 0 && w2 > 0);
        uint8_t *b1 = calloc(320 * 180 * 4, 1);
        uint8_t *b2 = calloc(240 * 136 * 4, 1);
        CHECK(b1 != NULL && b2 != NULL);
        for (int i = 0; i < 320 * 180; i++) { b1[i * 4 + 0] = 200; b1[i * 4 + 1] = 40; b1[i * 4 + 2] = 40; b1[i * 4 + 3] = 255; }
        for (int i = 0; i < 240 * 136; i++) { b2[i * 4 + 0] = 40; b2[i * 4 + 1] = 200; b2[i * 4 + 2] = 40; b2[i * 4 + 3] = 255; }
        for (int i = 0; i < 15; i++) CHECK(pion_ffmpeg_writer_video(w1, b1, 320 * 180 * 4, (int64_t)i * 1000000 / 30) >= 0);
        for (int i = 0; i < 15; i++) CHECK(pion_ffmpeg_writer_video(w2, b2, 240 * 136 * 4, (int64_t)(15 + i) * 1000000 / 30) >= 0);
        EQ(pion_ffmpeg_writer_finish(w1), 0); EQ(pion_ffmpeg_writer_close(w1), 0);
        EQ(pion_ffmpeg_writer_finish(w2), 0); EQ(pion_ffmpeg_writer_close(w2), 0);
        free(b1); free(b2);
        FILE *fo = fopen(ts_cat, "wb");
        CHECK(fo != NULL);
        const char *parts[2] = {ts1, ts2};
        for (int p = 0; p < 2; p++) {
            FILE *fi = fopen(parts[p], "rb");
            CHECK(fi != NULL);
            uint8_t buf[8192];
            size_t nr;
            while ((nr = fread(buf, 1, sizeof(buf), fi)) > 0) CHECK(fwrite(buf, 1, nr, fo) == nr);
            fclose(fi);
        }
        fclose(fo);
        int64_t r_sw[4] = {0}, r_hw[4] = {0};
        EQ(hw_tc_run(ts_cat, res_sw, venc, 0, 0, 0, NULL, NULL, r_sw), 0);
        EQ(hw_tc_run(ts_cat, res_hw, venc, 0, 0, 1, NULL, NULL, r_hw), 0);
        hw_tc_compare_all_frames(res_sw, res_hw, 1.5, 48);
        unlink(ts1); unlink(ts2); unlink(ts_cat); unlink(res_sw); unlink(res_hw);
    }

    // 8. HDR (PQ) -> H.264 downloads to CPU RAM (never stays zero-copy into 8-bit H.264).
    const char *hevc_enc = NULL;
#if defined(__APPLE__)
    if (pion_ffmpeg_has_codec("hevc_videotoolbox", 17, 1)) {
        hevc_enc = "hevc_videotoolbox";
    }
#endif
    if (hevc_enc != NULL && strcmp(venc, "mpeg4") != 0) {
        char hdr_src[512], hdr_out[512];
        at(hdr_src, "hw_tc_hdr.mp4");
        at(hdr_out, "hw_tc_hdr_out.mp4");
        if (hw_tc_make_bars_clip(hdr_src, hevc_enc, 320, 180, 10, PION_FFMPEG_TRANSFER_PQ, NULL) == 0) {
            int64_t hw_hdr[4] = {-1, -1, -1, -1};
            EQ(hw_tc_run(hdr_src, hdr_out, venc, 0, 0, 1, NULL, NULL, hw_hdr), 0);
            EQ(hw_hdr[3], 0);
        }
        unlink(hdr_src);
        unlink(hdr_out);
    }

    unlink(src);
    unlink(dst_sw);
    unlink(dst_hw);
    unlink(dst_fb);
    unlink(dst_sc_sw);
    unlink(dst_sc_hw);
    unlink(dst_flt);
    printf("ok transcode hardware\n");
}

#endif
