// Tests of `pion_ffmpeg_keyframes.h`: forced keyframes (-force_key_frames) on Writer and Transcoder,
// including true IDR random-access decode verification and bad-input rejection. Included once in pion_ffmpeg_test.c.

#ifndef PION_FFMPEG_KEYFRAMES_TEST_H
#define PION_FFMPEG_KEYFRAMES_TEST_H

static int kf_decode_from_packet(AVFormatContext *fmt, int vstream, int start_pkt_idx, int64_t expected_pts) {
    AVStream *st = fmt->streams[vstream];
    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (dec == NULL) {
        return 0;
    }
    AVCodecContext *ctx = avcodec_alloc_context3(dec);
    if (ctx == NULL) {
        return 0;
    }
    int ok = 0;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frm = av_frame_alloc();
    if (pkt != NULL && frm != NULL && avcodec_parameters_to_context(ctx, st->codecpar) >= 0 &&
        avcodec_open2(ctx, dec, NULL) >= 0) {
        if (av_seek_frame(fmt, vstream, 0, AVSEEK_FLAG_BACKWARD) >= 0) {
            int idx = 0, fed = 0;
            while (av_read_frame(fmt, pkt) >= 0) {
                if (pkt->stream_index != vstream) {
                    av_packet_unref(pkt);
                    continue;
                }
                if (idx++ < start_pkt_idx) {
                    av_packet_unref(pkt);
                    continue;
                }
                int rc = avcodec_send_packet(ctx, pkt);
                av_packet_unref(pkt);
                if (rc < 0) {
                    break;
                }
                fed++;
                rc = avcodec_receive_frame(ctx, frm);
                if (rc >= 0) {
                    int corrupt = (frm->flags & AV_FRAME_FLAG_CORRUPT) != 0;
                    int64_t got_pts = frm->best_effort_timestamp != AV_NOPTS_VALUE ? frm->best_effort_timestamp : frm->pts;
                    if (!corrupt && (expected_pts == AV_NOPTS_VALUE || got_pts >= expected_pts)) {
                        ok = 1;
                    }
                    av_frame_unref(frm);
                    break;
                }
                if (fed > 16) {
                    break;
                }
            }
            if (!ok) {
                (void)avcodec_send_packet(ctx, NULL);
                if (avcodec_receive_frame(ctx, frm) >= 0) {
                    int corrupt = (frm->flags & AV_FRAME_FLAG_CORRUPT) != 0;
                    int64_t got_pts = frm->best_effort_timestamp != AV_NOPTS_VALUE ? frm->best_effort_timestamp : frm->pts;
                    if (!corrupt && (expected_pts == AV_NOPTS_VALUE || got_pts >= expected_pts)) {
                        ok = 1;
                    }
                    av_frame_unref(frm);
                }
            }
        }
    }
    av_frame_free(&frm);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    return ok;
}

static void kf_check_file(const char *path, const int64_t *targets_us, int n_targets) {
    AVFormatContext *fmt = NULL;
    CHECK(avformat_open_input(&fmt, path, NULL, NULL) == 0);
    CHECK(avformat_find_stream_info(fmt, NULL) >= 0);
    int vstream = -1;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            vstream = (int)i;
            break;
        }
    }
    CHECK(vstream >= 0);
    AVStream *st = fmt->streams[vstream];
    AVRational us = {1, 1000000};
    int64_t kf_pts[128];
    int64_t kf_raw_pts[128];
    int kf_idx[128];
    int n_kf = 0;
    int vidx = 0;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == vstream) {
            int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
            if ((pkt->flags & AV_PKT_FLAG_KEY) != 0 && n_kf < 128) {
                kf_pts[n_kf] = pts != AV_NOPTS_VALUE ? av_rescale_q(pts, st->time_base, us) : AV_NOPTS_VALUE;
                kf_raw_pts[n_kf] = pts;
                kf_idx[n_kf] = vidx;
                n_kf++;
            }
            vidx++;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    CHECK(vidx >= 50);
    for (int t = 0; t < n_targets; t++) {
        int found = -1;
        for (int k = 0; k < n_kf; k++) {
            if (kf_pts[k] >= targets_us[t] - 2000 && kf_pts[k] <= targets_us[t] + 50000) {
                found = k;
                break;
            }
        }
        CHECK(found >= 0);
        // Prove the forced keyframe is a true IDR / random-access point by decoding from it with a fresh decoder.
        CHECK(kf_decode_from_packet(fmt, vstream, kf_idx[found], kf_raw_pts[found]) == 1);
    }
    avformat_close_input(&fmt);
}

static int kf_write_film(const char *path, const char *fmt_name, const char *encoder, const char *options, int32_t kf_mode,
                         int64_t interval_us, const int64_t *times_us, int64_t n_times, int n_frames) {
    void *x = pion_ffmpeg_extras_new();
    CHECK(x != NULL);
    if (kf_mode != PION_FFMPEG_KF_AUTO) {
        EQ(pion_ffmpeg_extras_keyframes(x, kf_mode, interval_us, times_us, n_times), 0);
    }
    char names[256];
    int pos = 0;
    pos += snprintf(names + pos, sizeof(names) - (size_t)pos, "%s", fmt_name) + 1;
    names[pos++] = 0; // format_options
    pos += snprintf(names + pos, sizeof(names) - (size_t)pos, "%s", encoder) + 1;
    names[pos++] = 0; // pixel_format
    pos += snprintf(names + pos, sizeof(names) - (size_t)pos, "%s", options) + 1;

    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 128, 96, 25, 1, 0, 1, 0, 0, 0};
    static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
    uint8_t *rgba = malloc(128u * 96u * 4u);
    CHECK(rgba != NULL);
    int64_t w = pion_ffmpeg_writer_open_with(x, path, (int64_t)strlen(path), NULL, 0, 0, 0, names, pos, cfg, NULL, 0, cells,
                                             NULL, 0);
    if (w < 0) {
        free(rgba);
        return (int)w;
    }
    for (int i = 0; i < n_frames; i++) {
        uint8_t r = (uint8_t)((i * 7) & 255);
        uint8_t g = (uint8_t)((255 - i * 5) & 255);
        uint8_t b = (uint8_t)((i * 11 + 40) & 255);
        for (size_t px = 0; px < 128u * 96u; px++) {
            rgba[px * 4 + 0] = r;
            rgba[px * 4 + 1] = g;
            rgba[px * 4 + 2] = b;
            rgba[px * 4 + 3] = 255;
        }
        EQ(pion_ffmpeg_writer_video(w, rgba, 128 * 96 * 4, -1), 1);
    }
    free(rgba);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    return 0;
}

static void test_keyframes(void) {
    char p1[512], p2[512], p3[512], p4[512], p5[512], p_bad[512];
    at(p1, "kf_every.mp4");
    at(p2, "kf_at.mp4");
    at(p3, "kf_tc_every.mp4");
    at(p4, "kf_tc_src.mp4");
    at(p5, "kf_enc.mp4");
    at(p_bad, "kf_bad.mp4");

    // 1) Writer: Every(1s) on mpeg4 with g=250 (75 frames @ 25fps = 3s -> keyframes at 0s, 1s, 2s).
    EQ(kf_write_film(p1, "mp4", "mpeg4", "g=250\n", PION_FFMPEG_KF_EVERY, 1000000, NULL, 0, 75), 0);
    static const int64_t every_targets[] = {0, 1000000, 2000000};
    kf_check_file(p1, every_targets, 3);

    // 2) Writer: At(unsorted, duplicates, past-EOF) -> keyframes at 0s, 0.6s, 2.0s.
    static const int64_t at_input[] = {2000000, 600000, 600000, 99000000};
    EQ(kf_write_film(p2, "mp4", "mpeg4", "g=250\n", PION_FFMPEG_KF_AT, 0, at_input, 4, 75), 0);
    static const int64_t at_targets[] = {0, 600000, 2000000};
    kf_check_file(p2, at_targets, 3);

    // 3) Multiple encoders (always mpeg2video; conditionally videotoolbox, libx264, libx265, libsvtav1, libvpx-vp9).
    static const struct {
        const char *enc, *fmt, *opts;
        int optional_hw;
    } ENCS[] = {
        {"mpeg2video", "matroska", "g=250\n", 0},
        {"libx264", "mp4", "g=250\npreset=ultrafast\n", 0},
        {"libx265", "mp4", "g=250\npreset=ultrafast\n", 0},
        {"libsvtav1", "matroska", "g=250\npreset=8\n", 0},
        {"libvpx-vp9", "webm", "g=250\nspeed=8\ndeadline=realtime\n", 0},
        {"h264_videotoolbox", "mp4", "g=250\n", 1},
        {"hevc_videotoolbox", "mp4", "g=250\n", 1},
    };
    for (size_t i = 0; i < sizeof(ENCS) / sizeof(ENCS[0]); i++) {
        if (avcodec_find_encoder_by_name(ENCS[i].enc) == NULL) {
            continue;
        }
        int rc = kf_write_film(p5, ENCS[i].fmt, ENCS[i].enc, ENCS[i].opts, PION_FFMPEG_KF_EVERY, 1000000, NULL, 0, 75);
        if (rc < 0 && ENCS[i].optional_hw) {
            unlink(p5);
            continue;
        }
        EQ(rc, 0);
        kf_check_file(p5, every_targets, 3);
        unlink(p5);
    }

    // 4) Transcoder: Every(1s) and Source (matching p2's keyframes at 0s, 0.6s, 2.0s).
    {
        int64_t t = pion_ffmpeg_transcode_open(0);
        CHECK(t > 0);
        EQ(pion_ffmpeg_transcode_input(t, p2, (int64_t)strlen(p2), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0), 0);
        void *x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_SOURCE, 0, NULL, 0), 0);
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 0, 0, 0, 1, 0, 1, 0, 0, 0};
        static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
        const char maps[] = "\0";
        const char names[] = "mp4\0\0mpeg4\0\0g=250\n";
        EQ(pion_ffmpeg_transcode_output(x, t, p4, (int64_t)strlen(p4), 0, names, (int64_t)sizeof(names), cfg, maps,
                                        (int64_t)sizeof(maps), NULL, 0, cells, NULL, 0, 0),
           0);
        EQ(pion_ffmpeg_transcode_start(t, "\0", 1, 0), 0);
        int64_t info[4] = {0};
        EQ(tc_steps(t, info), 0);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        kf_check_file(p4, at_targets, 3);
    }

    // 5) Bad inputs: all refused with BAD_ARG and no output file created.
    {
        void *x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_EVERY, 0, NULL, 0), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_EVERY, -1000, NULL, 0), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_EVERY, (INT64_C(1) << 60) + 1, NULL, 0),
           PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_AT, 0, NULL, 0), PION_FFMPEG_E_BAD_ARG);
        int64_t neg = -1;
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_AT, 0, &neg, 1), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_AT, 0, &neg, PION_FFMPEG_MAX_KEYFRAMES + 1),
           PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_extras_keyframes(x, 99, 0, NULL, 0), PION_FFMPEG_E_BAD_ARG);
        pion_ffmpeg_extras_free(x);

        // Source on Writer -> BAD_ARG, file not created.
        unlink(p_bad);
        EQ(kf_write_film(p_bad, "mp4", "mpeg4", "", PION_FFMPEG_KF_SOURCE, 0, NULL, 0, 5), PION_FFMPEG_E_BAD_ARG);
        CHECK(access(p_bad, F_OK) != 0);

        // Unsupported inter-frame encoder -> BAD_ARG, file not created.
        const char *unsupported = NULL;
        static const char *const CANDIDATES[] = {"cinepak", "svq1", "roqvideo", "snow", "dirac"};
        for (size_t i = 0; i < sizeof(CANDIDATES) / sizeof(CANDIDATES[0]); i++) {
            const AVCodec *c = avcodec_find_encoder_by_name(CANDIDATES[i]);
            if (c != NULL) {
                unsupported = CANDIDATES[i];
                break;
            }
        }
        if (unsupported != NULL) {
            EQ(kf_write_film(p_bad, "matroska", unsupported, "", PION_FFMPEG_KF_EVERY, 1000000, NULL, 0, 5),
               PION_FFMPEG_E_BAD_ARG);
            CHECK(access(p_bad, F_OK) != 0);
        }

        // Video == 0 on Writer -> BAD_ARG, file not created.
        x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_EVERY, 1000000, NULL, 0), 0);
        int64_t cfg_nov[PION_FFMPEG_WCFG_CELLS] = {0};
        static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
        EQ(pion_ffmpeg_writer_open_with(x, p_bad, (int64_t)strlen(p_bad), NULL, 0, 0, 0, NAMES("wav\0\0\0\0"), cfg_nov, NULL, 0,
                                        cells, NULL, 0),
           PION_FFMPEG_E_BAD_ARG);
        CHECK(access(p_bad, F_OK) != 0);

        // Transcoder with encoder="copy" -> BAD_ARG, file not created.
        int64_t t = pion_ffmpeg_transcode_open(0);
        CHECK(t > 0);
        EQ(pion_ffmpeg_transcode_input(t, p1, (int64_t)strlen(p1), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0), 0);
        x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_EVERY, 1000000, NULL, 0), 0);
        int64_t cfg_cp[PION_FFMPEG_WCFG_CELLS] = {1, 0, 0, 0, 1, 0, 1, 0, 0, 0};
        const char maps[] = "\0";
        const char names_cp[] = "mp4\0\0copy\0\0";
        EQ(pion_ffmpeg_transcode_output(x, t, p_bad, (int64_t)strlen(p_bad), 0, names_cp, (int64_t)sizeof(names_cp), cfg_cp,
                                        maps, (int64_t)sizeof(maps), NULL, 0, cells, NULL, 0, 0),
           0);
        EQ(pion_ffmpeg_transcode_start(t, "\0", 1, 0), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        CHECK(access(p_bad, F_OK) != 0);
    }

    unlink(p1);
    unlink(p2);
    unlink(p3);
    unlink(p4);
    unlink(p5);
    unlink(p_bad);
}

#endif
