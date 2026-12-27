// Tests of `pion_ffmpeg_keyframes.h`: forced keyframes (-force_key_frames) on Writer and Transcoder,
// including true IDR random-access decode verification, exact keyframe list checks, 50->25fps Source carry-over,
// and bad-input rejection. Included once in pion_ffmpeg_test.c.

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

static void kf_check_file(const char *path, const int64_t *targets_us, int n_targets, int exact) {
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
    CHECK(vidx >= 40);
    if (exact) {
        EQ(n_kf, n_targets);
        for (int t = 0; t < n_targets; t++) {
            CHECK(kf_pts[t] >= targets_us[t] - 2000 && kf_pts[t] <= targets_us[t] + 2000);
            CHECK(kf_decode_from_packet(fmt, vstream, kf_idx[t], kf_raw_pts[t]) == 1);
        }
    } else {
        CHECK(n_kf < vidx / 2); // must not force every frame
        for (int t = 0; t < n_targets; t++) {
            int found = -1;
            for (int k = 0; k < n_kf; k++) {
                if (kf_pts[k] >= targets_us[t] - 2000 && kf_pts[k] <= targets_us[t] + 2000) {
                    found = k;
                    break;
                }
            }
            CHECK(found >= 0);
            // Prove the forced keyframe is a true IDR / random-access point by decoding from it with a fresh decoder.
            CHECK(kf_decode_from_packet(fmt, vstream, kf_idx[found], kf_raw_pts[found]) == 1);
        }
    }
    avformat_close_input(&fmt);
}

#if defined(PION_FFMPEG_TESTING)
extern void pion_ffmpeg_test_kf_ignore(int on);
#endif

static int kf_write_film_msg(const char *path, const char *fmt_name, const char *encoder, const char *options, int32_t kf_mode,
                             int64_t interval_us, const int64_t *times_us, int64_t n_times, int fps, int n_frames,
                             char *msg, size_t msg_cap) {
    if (msg != NULL && msg_cap > 0) {
        msg[0] = 0;
    }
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

    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 128, 96, fps, 1, 0, 1, 0, 0, 0};
    static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
    uint8_t *rgba = malloc(128u * 96u * 4u);
    CHECK(rgba != NULL);
    int64_t w = pion_ffmpeg_writer_open_with(x, path, (int64_t)strlen(path), NULL, 0, 0, 0, names, pos, cfg, NULL, 0, cells,
                                             NULL, 0);
    if (w < 0) {
        if (msg != NULL && msg_cap > 0) {
            pion_ffmpeg_strerror((int32_t)w, msg, (int64_t)msg_cap);
        }
        free(rgba);
        return (int)w;
    }
    int rc = 0;
    for (int i = 0; i < n_frames; i++) {
        int bar = (i * 2) % 112;
        for (int y = 0; y < 96; y++) {
            for (int x = 0; x < 128; x++) {
                size_t px = (size_t)y * 128u + (size_t)x;
                int in_bar = (x >= bar && x < bar + 16 && y >= 24 && y < 72);
                rgba[px * 4 + 0] = (uint8_t)(in_bar ? 220 : 32 + (x / 2));
                rgba[px * 4 + 1] = (uint8_t)(in_bar ? 60 : 48 + (y / 2));
                rgba[px * 4 + 2] = (uint8_t)(in_bar ? 40 : 96);
                rgba[px * 4 + 3] = 255;
            }
        }
        int32_t wr = pion_ffmpeg_writer_video(w, rgba, 128 * 96 * 4, -1);
        if (wr < 0) {
            rc = wr;
            break;
        }
        EQ(wr, 1);
    }
    free(rgba);
    if (rc == 0) {
        rc = pion_ffmpeg_writer_finish(w);
    }
    if (rc < 0 && msg != NULL && msg_cap > 0) {
        pion_ffmpeg_strerror((int32_t)rc, msg, (int64_t)msg_cap);
    }
    EQ(pion_ffmpeg_writer_close(w), 0);
    return rc;
}

static int kf_write_film_fps(const char *path, const char *fmt_name, const char *encoder, const char *options, int32_t kf_mode,
                             int64_t interval_us, const int64_t *times_us, int64_t n_times, int fps, int n_frames) {
    return kf_write_film_msg(path, fmt_name, encoder, options, kf_mode, interval_us, times_us, n_times, fps, n_frames, NULL, 0);
}

static void test_keyframes(void) {
    char p1[512], p2[512], p3[512], p4[512], p5[512], p50[512], p25[512], p50up[512], p_bad[512];
    at(p1, "kf_every.mp4");
    at(p2, "kf_at.mp4");
    at(p3, "kf_tc_every.mp4");
    at(p4, "kf_tc_src.mp4");
    at(p5, "kf_enc.mp4");
    at(p50, "kf_50fps.mp4");
    at(p25, "kf_25fps.mp4");
    at(p50up, "kf_50up.mp4");
    at(p_bad, "kf_bad.mp4");

    // 1) Writer: Every(1s) on mpeg4 with g=250 (75 frames @ 25fps = 3s -> exact keyframes [0, 1s, 2s]).
    EQ(kf_write_film_fps(p1, "mp4", "mpeg4", "g=250\nsc_threshold=1000000000\n", PION_FFMPEG_KF_EVERY, 1000000, NULL, 0, 25, 75),
       0);
    static const int64_t every_targets[] = {0, 1000000, 2000000};
    kf_check_file(p1, every_targets, 3, 1);

    // 2) Writer: At(unsorted, duplicates, past-EOF) -> exact keyframes [0, 0.6s, 2.0s].
    static const int64_t at_input[] = {2000000, 600000, 600000, 99000000};
    EQ(kf_write_film_fps(p2, "mp4", "mpeg4", "g=250\nsc_threshold=1000000000\n", PION_FFMPEG_KF_AT, 0, at_input, 4, 25, 75), 0);
    static const int64_t at_targets[] = {0, 600000, 2000000};
    kf_check_file(p2, at_targets, 3, 1);

    // 3) Multiple encoders: exact list on mpeg2video/libx264; IDR + timing on libopenh264/libx265/libsvtav1/vp9/VT/MF.
    static const struct {
        const char *enc, *fmt, *opts;
        int exact, optional_hw;
    } ENCS[] = {
        {"mpeg2video", "matroska", "g=250\nsc_threshold=1000000000\n", 1, 0},
        {"libx264", "mp4", "g=250\npreset=ultrafast\nsc_threshold=0\n", 1, 0},
        {"libx265", "mp4", "g=250\npreset=ultrafast\nx265-params=pools=none:frame-threads=1:log-level=none\n", 0, 0},
        {"libopenh264", "mp4", "g=250\n", 0, 0},
        {"libsvtav1", "matroska", "g=250\npreset=10\nsvtav1-params=lp=1\n", 0, 0},
        {"libvpx-vp9", "webm", "g=250\nspeed=8\ndeadline=realtime\n", 0, 0},
        {"h264_videotoolbox", "mp4", "g=250\n", 0, 1},
        {"hevc_videotoolbox", "mp4", "g=250\n", 0, 1},
        {"h264_mf", "mp4", "g=250\n", 0, 1},
        {"hevc_mf", "mp4", "g=250\n", 0, 1},
    };
    char ran[256] = "", skipped_enc[256] = "";
    for (size_t i = 0; i < sizeof(ENCS) / sizeof(ENCS[0]); i++) {
        if (i != 2 && i != 4 && !takes(PLAIN, (int)i, 3)) {
            continue;
        }
        if (avcodec_find_encoder_by_name(ENCS[i].enc) == NULL) {
            snprintf(skipped_enc + strlen(skipped_enc), sizeof(skipped_enc) - strlen(skipped_enc), "%s%s",
                     skipped_enc[0] ? "," : "", ENCS[i].enc);
            continue;
        }
        char emsg[256] = {0};
        int rc = kf_write_film_msg(p5, ENCS[i].fmt, ENCS[i].enc, ENCS[i].opts, PION_FFMPEG_KF_EVERY, 1000000, NULL, 0, 25, 75,
                                   emsg, sizeof(emsg));
        if (rc < 0 && ENCS[i].optional_hw) {
            unlink(p5);
            snprintf(skipped_enc + strlen(skipped_enc), sizeof(skipped_enc) - strlen(skipped_enc), "%s%s",
                     skipped_enc[0] ? "," : "", ENCS[i].enc);
            continue;
        }
        if (rc < 0 && strcmp(ENCS[i].enc, "libsvtav1") == 0) {
            // Older SVT-AV1 builds (e.g. 1.4.1 / 1.7) ignore AV_PICTURE_TYPE_I; runtime verification must catch and report it.
            EQ(rc, PION_FFMPEG_E_BAD_ARG);
            CHECK(strstr(emsg, "libsvtav1") != NULL && strstr(emsg, "forced keyframe") != NULL);
            unlink(p5);
            snprintf(ran + strlen(ran), sizeof(ran) - strlen(ran), "%s%s(caught)", ran[0] ? "," : "", ENCS[i].enc);
            continue;
        }
        EQ(rc, 0);
        kf_check_file(p5, every_targets, 3, ENCS[i].exact);
        unlink(p5);
        snprintf(ran + strlen(ran), sizeof(ran) - strlen(ran), "%s%s", ran[0] ? "," : "", ENCS[i].enc);
    }
    printf("ok forced keyframes (ran: %s; absent: %s)\n", ran, skipped_enc[0] ? skipped_enc : "none");

#if defined(PION_FFMPEG_TESTING)
    // 3b) Simulated encoder that silently ignores AV_PICTURE_TYPE_I: both Writer and Transcoder must stop and error
    // naming the encoder and the missed timestamp (1.000s) instead of silently succeeding.
    {
        char emsg[256] = {0};
        pion_ffmpeg_test_kf_ignore(1);
        void *xw = pion_ffmpeg_extras_new();
        CHECK(xw != NULL);
        EQ(pion_ffmpeg_extras_keyframes(xw, PION_FFMPEG_KF_EVERY, 1000000, NULL, 0), 0);
        const char wnames[] = "mp4\0\0mpeg4\0\0g=250\nsc_threshold=1000000000\n";
        int64_t wcfg[PION_FFMPEG_WCFG_CELLS] = {1, 128, 96, 25, 1, 0, 1, 0, 0, 0};
        static const int64_t wcells[PION_FFMPEG_MCFG_CELLS];
        int64_t wh = pion_ffmpeg_writer_open_with(xw, p5, (int64_t)strlen(p5), NULL, 0, 0, 0, wnames, (int64_t)sizeof(wnames),
                                                  wcfg, NULL, 0, wcells, NULL, 0);
        CHECK(wh > 0);
        uint8_t *rgba = calloc(128u * 96u * 4u, 1);
        CHECK(rgba != NULL);
        int32_t rc_w = 0;
        for (int i = 0; i < 75; i++) {
            int32_t wr = pion_ffmpeg_writer_video(wh, rgba, 128 * 96 * 4, -1);
            if (wr < 0) {
                rc_w = wr;
                pion_ffmpeg_strerror(rc_w, emsg, (int64_t)sizeof(emsg));
                break;
            }
            EQ(wr, 1);
        }
        if (rc_w == 0) {
            rc_w = pion_ffmpeg_writer_finish(wh);
            if (rc_w < 0) {
                pion_ffmpeg_strerror(rc_w, emsg, (int64_t)sizeof(emsg));
            }
        }
        pion_ffmpeg_test_kf_ignore(0);
        EQ(rc_w, PION_FFMPEG_E_BAD_ARG);
        CHECK(strstr(emsg, "mpeg4") != NULL && strstr(emsg, "1.000s") != NULL);
        // Once kf_check_packet fails, the Writer must be marked over so later calls return E_STATE.
        EQ(pion_ffmpeg_writer_video(wh, rgba, 128 * 96 * 4, -1), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_writer_finish(wh), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_writer_close(wh), 0);
        free(rgba);
        unlink(p5);

        int64_t t = pion_ffmpeg_transcode_open(0);
        CHECK(t > 0);
        EQ(pion_ffmpeg_transcode_input(t, p1, (int64_t)strlen(p1), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0), 0);
        void *x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_EVERY, 1000000, NULL, 0), 0);
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 0, 0, 0, 1, 0, 1, 0, 0, 0};
        static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
        const char maps[] = "\0";
        const char names[] = "mp4\0\0mpeg4\0\0g=250\nsc_threshold=1000000000\n";
        EQ(pion_ffmpeg_transcode_output(x, t, p5, (int64_t)strlen(p5), 0, names, (int64_t)sizeof(names), cfg, maps,
                                        (int64_t)sizeof(maps), NULL, 0, cells, NULL, 0, 0),
           0);
        EQ(pion_ffmpeg_transcode_start(t, "\0", 1, 0), 0);
        pion_ffmpeg_test_kf_ignore(1);
        int64_t info[4] = {0};
        int32_t rc_t = tc_steps(t, info);
        emsg[0] = 0;
        if (rc_t < 0) {
            pion_ffmpeg_strerror(rc_t, emsg, (int64_t)sizeof(emsg));
        }
        pion_ffmpeg_test_kf_ignore(0);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        EQ(rc_t, PION_FFMPEG_E_BAD_ARG);
        CHECK(strstr(emsg, "mpeg4") != NULL && strstr(emsg, "1.000s") != NULL);
        unlink(p5);
    }
#endif

    // 4) Transcoder: Source (preserving p2's exact keyframes [0, 0.6s, 2.0s]).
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
        const char names[] = "mp4\0\0mpeg4\0\0g=250\nsc_threshold=1000000000\n";
        EQ(pion_ffmpeg_transcode_output(x, t, p4, (int64_t)strlen(p4), 0, names, (int64_t)sizeof(names), cfg, maps,
                                        (int64_t)sizeof(maps), NULL, 0, cells, NULL, 0, 0),
           0);
        EQ(pion_ffmpeg_transcode_start(t, "\0", 1, 0), 0);
        int64_t info[4] = {0};
        EQ(tc_steps(t, info), 0);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        kf_check_file(p4, at_targets, 3, 1);
    }

    // 5) Transcoder: Source with 50fps -> 25fps where keyframes fall on dropped frames (frame 24 @ 480ms, frame 74 @ 1480ms).
    // CFR keeps a 1.1-frame lead before dropping, so frames 24 & 74 are dropped and must carry over to the next kept output frames (560ms, 1560ms).
    {
        static const int64_t dropped_kfs[] = {480000, 1480000};
        EQ(kf_write_film_fps(p50, "mp4", "mpeg4", "g=250\nsc_threshold=1000000000\n", PION_FFMPEG_KF_AT, 0, dropped_kfs, 2, 50,
                             100),
           0);
        int64_t t = pion_ffmpeg_transcode_open(0);
        CHECK(t > 0);
        EQ(pion_ffmpeg_transcode_input(t, p50, (int64_t)strlen(p50), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0), 0);
        void *x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_SOURCE, 0, NULL, 0), 0);
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 0, 0, 25, 1, 0, 1, 0, 0, 0};
        static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
        const char maps[] = "\0";
        const char names[] = "mp4\0\0mpeg4\0\0g=250\nsc_threshold=1000000000\n";
        EQ(pion_ffmpeg_transcode_output(x, t, p25, (int64_t)strlen(p25), 0, names, (int64_t)sizeof(names), cfg, maps,
                                        (int64_t)sizeof(maps), NULL, 0, cells, NULL, 0, 0),
           0);
        EQ(pion_ffmpeg_transcode_start(t, "\0", 1, 0), 0);
        int64_t info[4] = {0};
        EQ(tc_steps(t, info), 0);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        static const int64_t carried_targets[] = {0, 560000, 1560000};
        kf_check_file(p25, carried_targets, 3, 1);
    }

    // 5b) Transcoder: Source with 25fps -> 50fps (frame duplication) must NOT duplicate keyframes.
    {
        int64_t t = pion_ffmpeg_transcode_open(0);
        CHECK(t > 0);
        EQ(pion_ffmpeg_transcode_input(t, p2, (int64_t)strlen(p2), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0), 0);
        void *x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_SOURCE, 0, NULL, 0), 0);
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 0, 0, 50, 1, 0, 1, 0, 0, 0};
        static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
        const char maps[] = "\0";
        const char names[] = "mp4\0\0mpeg4\0\0g=250\nsc_threshold=1000000000\n";
        EQ(pion_ffmpeg_transcode_output(x, t, p50up, (int64_t)strlen(p50up), 0, names, (int64_t)sizeof(names), cfg, maps,
                                        (int64_t)sizeof(maps), NULL, 0, cells, NULL, 0, 0),
           0);
        EQ(pion_ffmpeg_transcode_start(t, "\0", 1, 0), 0);
        int64_t info[4] = {0};
        EQ(tc_steps(t, info), 0);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        kf_check_file(p50up, at_targets, 3, 1);
    }

    // 5c) Transcoder respects caller's forced-idr=0 (when libx265 is present, must not override user option).
    if ((HERE != TSAN || ALONE) && avcodec_find_encoder_by_name("libx265") != NULL) {
        int64_t t = pion_ffmpeg_transcode_open(0);
        CHECK(t > 0);
        EQ(pion_ffmpeg_transcode_input(t, p1, (int64_t)strlen(p1), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0), 0);
        void *x = pion_ffmpeg_extras_new();
        CHECK(x != NULL);
        EQ(pion_ffmpeg_extras_keyframes(x, PION_FFMPEG_KF_EVERY, 1000000, NULL, 0), 0);
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, 0, 0, 0, 1, 0, 1, 0, 0, 0};
        static const int64_t cells[PION_FFMPEG_MCFG_CELLS];
        const char maps[] = "\0";
        const char names[] = "mp4\0\0libx265\0\0preset=ultrafast\nforced-idr=0\nx265-params=pools=none:frame-threads=1:log-level=none\n";
        EQ(pion_ffmpeg_transcode_output(x, t, p3, (int64_t)strlen(p3), 0, names, (int64_t)sizeof(names), cfg, maps,
                                        (int64_t)sizeof(maps), NULL, 0, cells, NULL, 0, 0),
           0);
        EQ(pion_ffmpeg_transcode_start(t, "\0", 1, 0), 0);
        int64_t info[4] = {0};
        EQ(tc_steps(t, info), 0);
        EQ(pion_ffmpeg_transcode_close(t), 0);
    }

    // 6) Bad inputs: all refused with BAD_ARG and no output file created.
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
        EQ(kf_write_film_fps(p_bad, "mp4", "mpeg4", "", PION_FFMPEG_KF_SOURCE, 0, NULL, 0, 25, 5), PION_FFMPEG_E_BAD_ARG);
        CHECK(access(p_bad, F_OK) != 0);

        // Unsupported inter-frame encoder -> BAD_ARG, file not created.
        const char *unsupported = NULL;
        static const char *const CANDIDATES[] = {
            "libtheora", "librav1e", "cinepak", "svq1", "roqvideo", "snow", "dirac"};
        for (size_t i = 0; i < sizeof(CANDIDATES) / sizeof(CANDIDATES[0]); i++) {
            const AVCodec *c = avcodec_find_encoder_by_name(CANDIDATES[i]);
            if (c != NULL) {
                unsupported = CANDIDATES[i];
                break;
            }
        }
        if (unsupported != NULL) {
            EQ(kf_write_film_fps(p_bad, "matroska", unsupported, "", PION_FFMPEG_KF_EVERY, 1000000, NULL, 0, 25, 5),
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
    unlink(p50);
    unlink(p25);
    unlink(p50up);
    unlink(p_bad);
}

#endif
