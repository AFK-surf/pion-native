// Tests for MPEG-TS of a high bit rate, whose sound begins behind 5 MB or whose last pictures begin more than 250 KB before its end:
// included once in pion_ffmpeg_test.c. Uses only built-in LGPL encoders (`mpeg2video` + `aac`).

// Writes a valid MPEG-TS with `n_frames` 25 fps MPEG-2 frames (optionally with B-frames) and optional AAC audio:
//   - `head_pad_frames` / `head_pad_bytes`: pads the first N video packets with legal MPEG-2 zero-byte stuffing so
//     audio delayed until `audio_delay_frames` lands past FFmpeg's default 5 MB `probesize`.
//   - `tail_pad_frames` / `tail_pad_bytes`: pads the last M video packets so the final video frame(s) start well
//     before FFmpeg's 250 KB `DURATION_MAX_READ_SIZE` tail scan while tiny AAC packets still appear near EOF.
//   - `pts_shift_ticks`: optional 90 kHz base shift (used to construct clock-reset concatenations).
static void make_high_bitrate_ts(const char *path, int n_frames, int bf, int with_audio, int audio_delay_frames,
                                 int audio_end_frames, int head_pad_frames, int head_pad_bytes, int tail_pad_frames,
                                 int tail_pad_bytes, int64_t v_shift_ticks, int64_t a_shift_ticks) {
    AVFormatContext *out = NULL;
    CHECK(avformat_alloc_output_context2(&out, NULL, "mpegts", path) >= 0 && out != NULL);
    const AVCodec *vc = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
    CHECK(vc != NULL);
    AVCodecContext *vctx = avcodec_alloc_context3(vc);
    CHECK(vctx != NULL);
    vctx->width = 160;
    vctx->height = 120;
    vctx->pix_fmt = AV_PIX_FMT_YUV420P;
    vctx->time_base = (AVRational){1, 25};
    vctx->framerate = (AVRational){25, 1};
    vctx->gop_size = 25;
    vctx->max_b_frames = bf;
    vctx->bit_rate = 400000;
    vctx->thread_count = 1;
    CHECK(avcodec_open2(vctx, vc, NULL) == 0);
    AVStream *vst = avformat_new_stream(out, NULL);
    CHECK(vst != NULL && avcodec_parameters_from_context(vst->codecpar, vctx) >= 0);
    vst->time_base = (AVRational){1, 90000};

    AVCodecContext *actx = NULL;
    AVStream *ast = NULL;
    if (with_audio) {
        const AVCodec *ac = avcodec_find_encoder(AV_CODEC_ID_AAC);
        CHECK(ac != NULL);
        actx = avcodec_alloc_context3(ac);
        CHECK(actx != NULL);
        actx->sample_rate = 48000;
        av_channel_layout_default(&actx->ch_layout, 1);
        actx->sample_fmt = AV_SAMPLE_FMT_FLTP;
        actx->bit_rate = 64000;
        actx->time_base = (AVRational){1, 48000};
        actx->thread_count = 1;
        CHECK(avcodec_open2(actx, ac, NULL) == 0);
        ast = avformat_new_stream(out, NULL);
        CHECK(ast != NULL && avcodec_parameters_from_context(ast->codecpar, actx) >= 0);
        ast->time_base = (AVRational){1, 90000};
    }

    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0);
    CHECK(avformat_write_header(out, NULL) >= 0);

    AVFrame *vf = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(vf != NULL && pkt != NULL);
    vf->format = vctx->pix_fmt;
    vf->width = vctx->width;
    vf->height = vctx->height;
    CHECK(av_frame_get_buffer(vf, 0) == 0);

    AVFrame *af = NULL;
    int a_samples_sent = 0;
    int a_start_s = (int)((int64_t)audio_delay_frames * 48000 / 25);
    int a_end_s = (int)((int64_t)audio_end_frames * 48000 / 25);
    if (with_audio) {
        af = av_frame_alloc();
        CHECK(af != NULL);
        af->format = actx->sample_fmt;
        af->sample_rate = actx->sample_rate;
        CHECK(av_channel_layout_copy(&af->ch_layout, &actx->ch_layout) == 0);
        af->nb_samples = actx->frame_size;
        CHECK(av_frame_get_buffer(af, 0) == 0);
        a_samples_sent = a_start_s;
    }

    int v_out = 0;
    for (int f = 0; f <= n_frames; f++) {
        if (f < n_frames) {
            CHECK(av_frame_make_writable(vf) == 0);
            memset(vf->data[0], (f * 7) & 0xFF, (size_t)vf->linesize[0] * (size_t)vf->height);
            memset(vf->data[1], 128, (size_t)vf->linesize[1] * (size_t)(vf->height / 2));
            memset(vf->data[2], 128, (size_t)vf->linesize[2] * (size_t)(vf->height / 2));
            vf->pts = f;
            CHECK(avcodec_send_frame(vctx, vf) == 0);
        } else {
            CHECK(avcodec_send_frame(vctx, NULL) == 0);
        }
        while (avcodec_receive_packet(vctx, pkt) == 0) {
            int pad = 0;
            if (v_out < head_pad_frames && head_pad_bytes > pad) {
                pad = head_pad_bytes;
            }
            if (v_out >= n_frames - tail_pad_frames && tail_pad_bytes > pad) {
                pad = tail_pad_bytes;
            }
            if (pad > 0) {
                int old_size = pkt->size;
                CHECK(av_grow_packet(pkt, pad) == 0);
                memset(pkt->data + old_size, 0, (size_t)pad);
            }
            pkt->stream_index = vst->index;
            av_packet_rescale_ts(pkt, vctx->time_base, vst->time_base);
            if (pkt->pts != AV_NOPTS_VALUE) {
                pkt->pts += v_shift_ticks;
            }
            if (pkt->dts != AV_NOPTS_VALUE) {
                pkt->dts += v_shift_ticks;
            }
            CHECK(av_interleaved_write_frame(out, pkt) == 0);
            av_packet_unref(pkt);
            v_out++;
        }
        // Interleave audio packets up to the current video time once past `audio_delay_frames`.
        if (with_audio) {
            int target_s = f < n_frames ? (int)((int64_t)(f + 1) * 48000 / 25) : a_end_s;
            if (target_s > a_end_s) {
                target_s = a_end_s;
            }
            while (a_samples_sent + actx->frame_size <= target_s) {
                CHECK(av_frame_make_writable(af) == 0);
                float *dst = (float *)af->data[0];
                for (int k = 0; k < af->nb_samples; k++) {
                    dst[k] = 0.25f * sinf(2.0f * 3.14159265f * 440.0f * (float)(a_samples_sent + k) / 48000.0f);
                }
                af->pts = a_samples_sent;
                CHECK(avcodec_send_frame(actx, af) == 0);
                a_samples_sent += actx->frame_size;
                while (avcodec_receive_packet(actx, pkt) == 0) {
                    pkt->stream_index = ast->index;
                    av_packet_rescale_ts(pkt, actx->time_base, ast->time_base);
                    if (pkt->pts != AV_NOPTS_VALUE) {
                        pkt->pts += a_shift_ticks;
                    }
                    if (pkt->dts != AV_NOPTS_VALUE) {
                        pkt->dts += a_shift_ticks;
                    }
                    CHECK(av_interleaved_write_frame(out, pkt) == 0);
                    av_packet_unref(pkt);
                }
            }
            if (f == n_frames) {
                CHECK(avcodec_send_frame(actx, NULL) == 0);
                while (avcodec_receive_packet(actx, pkt) == 0) {
                    pkt->stream_index = ast->index;
                    av_packet_rescale_ts(pkt, actx->time_base, ast->time_base);
                    if (pkt->pts != AV_NOPTS_VALUE) {
                        pkt->pts += a_shift_ticks;
                    }
                    if (pkt->dts != AV_NOPTS_VALUE) {
                        pkt->dts += a_shift_ticks;
                    }
                    CHECK(av_interleaved_write_frame(out, pkt) == 0);
                    av_packet_unref(pkt);
                }
            }
        }
    }
    EQ(v_out, n_frames);
    CHECK(av_interleaved_write_frame(out, NULL) == 0);
    CHECK(av_write_trailer(out) == 0);
    avio_closep(&out->pb);
    av_packet_free(&pkt);
    av_frame_free(&vf);
    av_frame_free(&af);
    avcodec_free_context(&vctx);
    avcodec_free_context(&actx);
    avformat_free_context(out);
}

// Pictures of one of the programs below: sent from picture `from` on, by a clock that says `clock` at the beginning of the film.
typedef struct {
    int program, from;
    int64_t clock;
} ts_pictures_t;

// Several programs in one file, as a whole DVB or ATSC multiplex has them: the same `n_frames` pictures of `bytes` each, at 25 a second,
// in each of `streams`, all announced from the beginning. `ahead` not 0: the last program has subtitles too, one with its first picture
// and one with the tenth from the end, whose time is so many ticks later than that of the picture.
static void make_programs_ts(const char *path, const ts_pictures_t *of, int streams, int n_frames, int bytes, int64_t ahead) {
    AVFormatContext *out = NULL;
    CHECK(avformat_alloc_output_context2(&out, NULL, "mpegts", path) >= 0 && out != NULL);
    const AVCodec *vc = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
    CHECK(vc != NULL);
    AVCodecContext *vctx = avcodec_alloc_context3(vc);
    AVFrame *vf = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc(), *one = av_packet_alloc();
    CHECK(vctx != NULL && vf != NULL && pkt != NULL && one != NULL);
    vctx->width = vf->width = 160;
    vctx->height = vf->height = 120;
    vctx->pix_fmt = AV_PIX_FMT_YUV420P;
    vf->format = AV_PIX_FMT_YUV420P;
    vctx->time_base = (AVRational){1, 25};
    vctx->framerate = (AVRational){25, 1};
    vctx->bit_rate = 400000;
    vctx->gop_size = 0; // each picture can be the first of a program
    vctx->thread_count = 1;
    CHECK(avcodec_open2(vctx, vc, NULL) == 0 && av_frame_get_buffer(vf, 0) == 0);
    for (int i = 0; i < streams + (ahead != 0); i++) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL);
        const int program = of[FFMIN(i, streams - 1)].program;
        if (i < streams) {
            CHECK(avcodec_parameters_from_context(st->codecpar, vctx) >= 0 && av_new_program(out, program) != NULL);
        } else {
            st->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
            st->codecpar->codec_id = AV_CODEC_ID_DVB_SUBTITLE;
        }
        st->time_base = (AVRational){1, 90000};
        av_program_add_stream_index(out, program, (unsigned)st->index);
    }
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    int written = 0;
    for (int f = 0; f <= n_frames; f++) {
        if (f < n_frames) {
            CHECK(av_frame_make_writable(vf) == 0);
            memset(vf->data[0], (f * 7) & 0xFF, (size_t)vf->linesize[0] * (size_t)vf->height);
            memset(vf->data[1], 128, (size_t)vf->linesize[1] * (size_t)(vf->height / 2));
            memset(vf->data[2], 128, (size_t)vf->linesize[2] * (size_t)(vf->height / 2));
            vf->pts = f;
        }
        CHECK(avcodec_send_frame(vctx, f < n_frames ? vf : NULL) == 0);
        while (avcodec_receive_packet(vctx, pkt) == 0) {
            const int size = pkt->size, pad = FFMAX(bytes - size, 0);
            CHECK(av_grow_packet(pkt, pad) == 0);
            memset(pkt->data + size, 0, (size_t)pad);
            for (int i = 0; i < streams; i++) {
                if (written < of[i].from) {
                    continue;
                }
                CHECK(av_packet_ref(one, pkt) == 0);
                av_packet_rescale_ts(one, vctx->time_base, out->streams[i]->time_base);
                one->stream_index = i;
                one->pts += of[i].clock;
                one->dts += of[i].clock;
                CHECK(av_write_frame(out, one) == 0); // interleaved it would put one program behind the other
                av_packet_unref(one);
            }
            if (ahead != 0 && (written == 0 || written == n_frames - 10)) {
                CHECK(av_new_packet(one, 32) == 0);
                memset(one->data, 0x0f, 32);
                one->stream_index = streams;
                one->pts = of[streams - 1].clock + (written > 0 ? ahead : 0);
                one->pts += av_rescale_q(pkt->pts, vctx->time_base, (AVRational){1, 90000});
                one->dts = one->pts;
                CHECK(av_write_frame(out, one) == 0);
                av_packet_unref(one);
            }
            av_packet_unref(pkt);
            written++;
        }
    }
    EQ(written, n_frames);
    CHECK(av_write_trailer(out) == 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avcodec_free_context(&vctx);
    av_frame_free(&vf);
    av_packet_free(&pkt);
    av_packet_free(&one);
}

static int ts_pid(const uint8_t *p) {
    CHECK(p[0] == 0x47);
    return (p[1] & 0x1f) << 8 | p[2];
}

// Adds `by` to the PTS of the last `most` PES packets on `pid`.
static void move_pts(uint8_t *ts, int64_t len, int pid, int most, int64_t by) {
    int n = 0;
    for (uint8_t *p = ts + len - 188; p >= ts && n < most; p -= 188) {
        if (ts_pid(p) == pid && (p[1] & 0x40) != 0) {
            uint8_t *pes = p + 4 + ((p[3] & 0x20) != 0 ? 1 + p[4] : 0), *t = pes + 9;
            CHECK(pes[0] == 0 && pes[1] == 0 && pes[2] == 1 && (pes[7] & 0x80) != 0);
            const int64_t pts = (((int64_t)(t[0] >> 1 & 7) << 30) | (AV_RB16(t + 1) >> 1 << 15) | AV_RB16(t + 3) >> 1) + by;
            t[0] = (uint8_t)((t[0] & 0xf0) | (pts >> 30 & 7) << 1 | 1);
            AV_WB16(t + 1, (pts >> 15 & 0x7fff) << 1 | 1);
            AV_WB16(t + 3, (pts & 0x7fff) << 1 | 1);
            n++;
        }
    }
    CHECK(n > 0);
}

// Whether FFmpeg can be told how much of the end to look at (7.1). Before that a film may end before its last pictures.
static int ts_looks_back(void) {
    return avformat_version() >= AV_VERSION_INT(61, 3, 100);
}

// How long the film and its streams are said to last, with the pictures and the sound that were chosen; `info` as `reader_info` has it.
static void read_ts_ends(const char *path, const int64_t *cfg, int64_t *info, int64_t *lasts, int streams) {
    char name[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg), one[16] = {0};
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_info(r, info, name), streams);
    for (int32_t i = 0; i < streams; i++) {
        EQ(pion_ffmpeg_reader_stream(r, i, one, name, pix), 0);
        lasts[i] = one[10];
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
}

static void check_hbr_ts_reader(int64_t r, int want_audio, int64_t min_dur_us, int64_t max_dur_us) {
    CHECK(r > 0);
    int64_t info[4] = {0};
    char fmt[PION_FFMPEG_NAME_CAP] = {0}, codec[PION_FFMPEG_NAME_CAP] = {0}, pix[PION_FFMPEG_NAME_CAP] = {0};
    CHECK(pion_ffmpeg_reader_info(r, info, fmt) >= (want_audio ? 2 : 1));
    CHECK(info[0] >= min_dur_us && info[0] <= max_dur_us);
    CHECK(info[2] >= 0); // video selected
    int64_t sinfo[16] = {0};
    EQ(pion_ffmpeg_reader_stream(r, (int32_t)info[2], sinfo, codec, pix), 0);
    EQ(sinfo[1], 160);
    EQ(sinfo[2], 120);
    CHECK(sinfo[10] >= min_dur_us && sinfo[10] <= max_dur_us);
    if (want_audio) {
        CHECK(info[3] >= 0); // audio selected (would be -1 on unfixed 5 MB probe)
        memset(sinfo, 0, sizeof(sinfo));
        EQ(pion_ffmpeg_reader_stream(r, (int32_t)info[3], sinfo, codec, pix), 0);
        EQ(sinfo[8], 48000);
        EQ(sinfo[9], 1);
        // Verify audio samples actually decode.
        int got_audio = 0;
        for (int iter = 0; iter < 512 && !got_audio; iter++) {
            uint8_t *data = NULL;
            int64_t finfo[16] = {0};
            int64_t n = pion_ffmpeg_reader_next(r, &data, finfo);
            pion_ffmpeg_free(data);
            if (n == 0) {
                break;
            }
            CHECK(n > 0);
            if (finfo[0] == PION_FFMPEG_KIND_AUDIO) {
                got_audio = 1;
            }
        }
        CHECK(got_audio);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
}

static void test_mpegts_high_bitrate(void) {
    char late[512], tail_only[512], vonly[512], part_a[512], part_b[512], reset_ts[512], film[512];
    int64_t info[4] = {0}, lasts[3] = {0};
    at(late, "hbr_late.ts");
    at(tail_only, "hbr_tail.ts");
    at(vonly, "hbr_vonly.ts");
    at(part_a, "hbr_reset_a.ts");
    at(part_b, "hbr_reset_b.ts");
    at(reset_ts, "hbr_reset.ts");
    at(film, "hbr_film.ts");
    const int64_t least = 3999000, most = 4022500; // 4 s, and the sound may begin 21 ms before the pictures

    // 1. Audio starts past 5 MB (22 video frames * 300 KB = 6.6 MB before first audio packet),
    //    audio ends 200 ms before video, and final 2 video frames are 900 KB each (> FFmpeg tail scan).
    //    Tests both file-backed and memory-backed (`open_bytes`) readers, plus explicit `probesize` respect.
    make_high_bitrate_ts(late, 100, 2, 1, 22, 95, 22, 300000, 2, 900000, 0, 0);
    {
        int64_t r = reader(late, 1, 1);
        check_hbr_ts_reader(r, 1, least, most);

        int64_t len = 0;
        uint8_t *bytes = slurp(late, &len);
        CHECK(bytes != NULL && len > 6000000);
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
        cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
        cfg[PION_FFMPEG_RCFG_AUDIO] = 1;
        cfg[PION_FFMPEG_RCFG_THREADS] = THREADS;
        int64_t mr = pion_ffmpeg_reader_open_bytes(bytes, len, cfg);
        free(bytes);
        check_hbr_ts_reader(mr, 1, least, most);

        // Explicit caller `probesize=5000000` must be honoured (no automatic reopen).
        const int64_t *capped = say_input(1, 1, "|probesize|5000000");
        int64_t cr = pion_ffmpeg_reader_open(late, (int64_t)strlen(late), capped);
        CHECK(cr > 0);
        int64_t cinfo[4] = {0};
        char cfmt[PION_FFMPEG_NAME_CAP] = {0};
        CHECK(pion_ffmpeg_reader_info(cr, cinfo, cfmt) >= 2);
        EQ(cinfo[3], -1);
        EQ(pion_ffmpeg_reader_close(cr), 0);

        // The other options hold when the film is opened again too: the sound begins behind half a second.
        read_ts_ends(late, say_input(1, 1, "|analyzeduration|500000"), info, lasts, 2);
        EQ(info[3], -1);
    }

    // 2. Normal audio from t=0 (no head reopen needed), audio stops 200 ms before the last B-frame video frame,
    //    and final 2 video frames are 900 KB each so FFmpeg's tail scan stops on audio and misses video end.
    //    Both begin at the same tick, and each has an end of its own.
    make_high_bitrate_ts(tail_only, 100, 2, 1, 0, 95, 0, 0, 2, 900000, 0, 1920);
    if (ts_looks_back()) {
        check_hbr_ts_reader(reader(tail_only, 1, 1), 1, least, most);
        read_ts_ends(tail_only, say_input(1, 1, ""), info, lasts, 2);
        CHECK(lasts[1] >= 3797000 && lasts[1] <= 3819500);

        // What the caller says of the end holds, and so the film ends early again.
        read_ts_ends(tail_only, say_input(1, 1, "|duration_probesize|250000"), info, lasts, 2);
        CHECK(info[0] < 3990000);
    }
    {
        // The time of the last picture is damaged and says half a minute more. It is sent before two others and 1.8 MB before the end,
        // so only the second look goes by it: what the first one said holds, and nothing is known of the end of the pictures.
        int64_t len = 0;
        uint8_t *bytes = slurp(tail_only, &len);
        move_pts(bytes, len, 0x100, 3, 30 * 90000);
        move_pts(bytes, len, 0x100, 2, -30 * 90000);
        rewrite(film, bytes, (size_t)len);
        free(bytes);
        read_ts_ends(film, say_input(1, 1, ""), info, lasts, 2);
        CHECK(info[0] >= 3797000 && info[0] <= 3819500);
        CHECK(lasts[0] < 4001000);
    }

    // 3. Pictures alone, at 11 Mbit/s: they have an end within 1 MB, but the last one is sent before two others and 1.8 MB before the end.
    make_high_bitrate_ts(vonly, 52, 2, 0, 0, 0, 10, 100000, 3, 600000, 0, 0);
    check_hbr_ts_reader(reader(vonly, 1, 0), 0, ts_looks_back() ? 2079000 : 2039000, 2081000);

    //    The tenth time from the end is damaged and says half a minute more. Only the second look meets it, and the film ends all the same.
    make_programs_ts(film, &(const ts_pictures_t){1, 0, 0}, 1, 25, 150000, 0);
    {
        int64_t len = 0;
        uint8_t *bytes = slurp(film, &len);
        move_pts(bytes, len, 0x100, 10, 30 * 90000);
        move_pts(bytes, len, 0x100, 9, -30 * 90000);
        rewrite(film, bytes, (size_t)len);
        free(bytes);
        read_ts_ends(film, say_input(1, 0, ""), info, lasts, 1);
        CHECK(info[0] >= 959000 && info[0] <= 1001000 && lasts[0] >= 959000 && lasts[0] <= 1001000);
    }

    //    160 Mbit/s: half a second of the end is 10 MB.
    make_high_bitrate_ts(film, 13, 2, 1, 0, 11, 13, 800000, 0, 0, 0, 0);
    read_ts_ends(film, say_input(1, 1, ""), info, lasts, 2);
    CHECK(info[0] >= (ts_looks_back() ? 519000 : 400000) && info[0] <= 542500);

    // 4. Concatenated TS where part_a exceeds 5 MB (100 s -> 101 s) and part_b keeps audio continuous
    //    (101 s -> 102 s) at EOF while video resets back to 0 s (900 KB tail frames so FFmpeg's tail
    //    scan only sees audio). A clock that begins anew has not run over: neither the film nor its video
    //    lasts ~95443 s (26.5 h).
    make_high_bitrate_ts(part_a, 25, 0, 1, 0, 25, 20, 300000, 0, 0, 100 * INT64_C(90000), 100 * INT64_C(90000));
    make_high_bitrate_ts(part_b, 2, 0, 1, 0, 25, 0, 0, 2, 900000, 0, 101 * INT64_C(90000));
    {
        int64_t la = 0, lb = 0;
        uint8_t *ba = slurp(part_a, &la), *bb = slurp(part_b, &lb);
        CHECK(ba != NULL && bb != NULL);
        FILE *fp = fopen(reset_ts, "wb");
        CHECK(fp != NULL && fwrite(ba, 1, (size_t)la, fp) == (size_t)la && fwrite(bb, 1, (size_t)lb, fp) == (size_t)lb);
        CHECK(fclose(fp) == 0);
        free(ba);
        free(bb);
        read_ts_ends(reset_ts, say_input(1, 1, ""), info, lasts, 2);
        CHECK(info[0] > 0 && info[0] < INT64_C(10) * 1000000);
        CHECK(lasts[0] < INT64_C(10) * 1000000 && lasts[1] < INT64_C(10) * 1000000);
    }

    // 5. True 33-bit PTS wraparound (starts 2 s before 2^33 ticks and runs 4 s) with > 250 KB tail frames
    //    must unwrap cleanly and report the exact ~4 s duration.
    {
        char wrapped[512];
        at(wrapped, "hbr_wrap.ts");
        int64_t base = (INT64_C(1) << 33) - 2 * INT64_C(90000);
        make_high_bitrate_ts(wrapped, 100, 2, 1, 0, 95, 0, 0, 2, 900000, base, base);
        if (ts_looks_back()) {
            check_hbr_ts_reader(reader(wrapped, 1, 1), 1, least, most);
        }
        CHECK(unlink(wrapped) == 0);
    }

    // 6. Each program goes by a clock of its own, here 18 h or 5 s apart: the film lasts as long as the longest one, not from the start of
    //    one to the end of another. The second one has other pictures from its middle on, which end 0.2 s later.
    for (int near = 0; near < 2; near++) {
        const int64_t first = 7200 * INT64_C(90000), second = (near ? 7205 : 72000) * INT64_C(90000);
        make_programs_ts(film, (const ts_pictures_t[3]){{1, 0, first}, {2, 0, second}, {2, 25, second + 18000}}, 3, 50, 40000, 0);
        read_ts_ends(film, say_input(1, 0, ""), info, lasts, 3);
        CHECK(info[0] >= 2159000 && info[0] <= 2201000);
        CHECK(lasts[0] >= 1959000 && lasts[0] <= 2001000 && lasts[1] >= 1959000 && lasts[1] <= 2001000);
        CHECK(lasts[2] >= 959000 && lasts[2] <= 1001000);
    }

    //    The first program is sent from the 21st picture on, and ends with its own pictures: where by their clocks both begin at the same
    //    tick, and where its first one comes behind 6 MB of the other, so that FFmpeg has to look farther to know its size.
    for (int far = 0; far < 2; far++) {
        make_programs_ts(film, (const ts_pictures_t[2]){{1, 20, far ? 0 : -72000}, {2, 0, 0}}, 2, 30, far ? 300000 : 40000, 0);
        read_ts_ends(film, say_input(1, 0, ""), info, lasts, 2);
        CHECK(info[0] >= 1199000 && info[0] <= 1201000);
        CHECK(lasts[0] >= 399000 && lasts[0] <= 401000 && lasts[1] >= 1199000 && lasts[1] <= 1201000);
        int64_t r = reader(film, 1, 0), one[16] = {0};
        char name[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
        EQ(pion_ffmpeg_reader_stream(r, 0, one, name, pix), 0);
        EQ(one[1], 160);
        EQ(one[2], 120);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }

    //    A subtitle is sent ahead of its time, here 0.4 s before the end for 0.8 s behind it. Only the second look meets it, and the film
    //    ends with its pictures all the same: of one program, and of the second one where nothing of the first ever comes.
    for (int programs = 1; programs <= 2; programs++) {
        make_programs_ts(film, &(const ts_pictures_t[2]){{1, 50, 0}, {2, 0, 0}}[2 - programs], programs, 50, 60000, 108000);
        read_ts_ends(film, say_input(1, 0, ""), info, lasts, programs + 1);
        CHECK(info[0] >= 1959000 && info[0] <= 2001000);
    }

    //    A recording begins in the middle of a broadcast, here with two pictures of either program before any table. FFmpeg then reads
    //    those of the second one by the clock of the first and puts them 26.5 h later, until more of that program comes, here behind 7 MB:
    //    only the first look finds their end, which it reads before that of the third stream. Neither the film nor its pictures last
    //    26.5 h. The second program is the longer one, since the first picture of the other one has a time 0.2 s too late.
    make_programs_ts(film, (const ts_pictures_t[3]){{1, 0, 3600 * INT64_C(90000)}, {2, 0, 0}, {2, 31, 0}}, 3, 41, 120000, 0);
    {
        int64_t len = 0, from = 0;
        uint8_t *bytes = slurp(film, &len);
        for (int k = 0; k < 3; k++) { // to the second picture, since the tables are written before the first one of every stream
            while (ts_pid(bytes + from) != 0x100 + k % 2) {
                from += 188;
            }
        }
        int64_t table = from;
        while (ts_pid(bytes + table) != 0) {
            table += 188;
        }
        CHECK(table - from > 4 * 120000);
        move_pts(bytes, len, 0x100, 39, -18000);
        rewrite(film, bytes + from, (size_t)(len - from));
        free(bytes);
        read_ts_ends(film, say_input(1, 0, ""), info, lasts, 3);
        CHECK(info[0] >= 1599000 && info[0] <= 1601000);
        CHECK(lasts[0] >= 1399000 && lasts[0] <= 1401000 && lasts[1] >= 1599000 && lasts[1] <= 1601000);
        CHECK(lasts[2] >= 399000 && lasts[2] <= 401000);
    }

    // 7. Here the second look knows less: it finds the end of the sound, which was not known before, and passes over the last picture, of
    //    10 MB, which is also shown 10.6 s later. That sound comes behind 6.6 MB, but begins half a second before the pictures, and with it
    //    the film.
    make_high_bitrate_ts(film, 100, 0, 1, 22, 95, 22, 300000, 1, 10000000, 900000, 900000);
    for (int later = 0; later < 2; later++) {
        int64_t len = 0;
        uint8_t *bytes = slurp(film, &len);
        move_pts(bytes, len, later ? 0x100 : 0x101, later ? 1 : INT_MAX, later ? 10600 * 90 : -1380 * 90);
        rewrite(film, bytes, (size_t)len);
        free(bytes);
        read_ts_ends(film, say_input(1, 1, ""), info, lasts, 2);
        CHECK(info[3] >= 0);
        CHECK(info[0] >= 4499000 + later * 10600000 && info[0] <= 4522500 + later * 10600000);
        CHECK(lasts[0] >= 3999000 + later * 10600000 && lasts[0] <= 4001000 + later * 10600000);
        const int64_t rate = av_rescale(len, 8 * 1000000, info[0]);
        CHECK(info[1] >= rate - 1 && info[1] <= rate + 1);
    }

    // 8. Every source gives all pictures of the film of 1. Only a file and a film in memory are opened again: of the others FFmpeg knows as
    //    much as ever, and so of no sound.
    {
        int64_t len = 0;
        uint8_t *bytes = slurp(late, &len);
        for (int kind = FROM_FILE; kind < SOURCES; kind++) {
#if defined(_WIN32)
            if (kind == FROM_PIPE) {
                continue;
            }
#endif
            source_t s;
            char name[PION_FFMPEG_NAME_CAP];
            open_from(&s, kind, bytes, len, "", "mpegts");
            CHECK(s.r > 0);
            EQ(pion_ffmpeg_reader_info(s.r, info, name), 2);
            EQ(info[3], kind <= FROM_BYTES ? 1 : -1);
            int pictures = 0;
            for (;;) {
                uint8_t *data = NULL;
                int64_t frame[16] = {0};
                const int64_t rc = pion_ffmpeg_reader_next(s.r, &data, frame);
                pion_ffmpeg_free(data);
                if (rc == 0) {
                    break;
                }
                CHECK(rc > 0);
                pictures += frame[0] == PION_FFMPEG_KIND_VIDEO;
            }
            EQ(pictures, 100);
            close_from(&s);
        }
        free(bytes);
    }

    // 9. 192-byte M2TS (4-byte BDAV header + 188-byte TS packet) of `tail_only`: tail scan detects
    //    stride 192, reports the full ~4 s duration, and restores `pb` so all 100 frames decode cleanly.
    if (ts_looks_back()) {
        char m2ts[512];
        at(m2ts, "hbr_tail.m2ts");
        int64_t len = 0;
        uint8_t *bytes = slurp(tail_only, &len);
        CHECK(bytes != NULL && len > 0 && len % 188 == 0);
        const int64_t pkts = len / 188;
        uint8_t *bdav = malloc((size_t)(pkts * 192));
        CHECK(bdav != NULL);
        for (int64_t i = 0; i < pkts; i++) {
            AV_WB32(bdav + i * 192, (uint32_t)(i * 100));
            memcpy(bdav + i * 192 + 4, bytes + i * 188, 188);
        }
        rewrite(m2ts, bdav, (size_t)(pkts * 192));
        free(bdav);
        free(bytes);
        int64_t r = reader(m2ts, 1, 1);
        CHECK(r > 0);
        char fmt[PION_FFMPEG_NAME_CAP] = {0};
        CHECK(pion_ffmpeg_reader_info(r, info, fmt) >= 2);
        CHECK(info[0] >= least && info[0] <= most);
        int pictures = 0;
        for (;;) {
            uint8_t *data = NULL;
            int64_t frame[16] = {0};
            const int64_t rc = pion_ffmpeg_reader_next(r, &data, frame);
            pion_ffmpeg_free(data);
            if (rc == 0) {
                break;
            }
            CHECK(rc > 0);
            pictures += frame[0] == PION_FFMPEG_KIND_VIDEO;
        }
        EQ(pictures, 100);
        EQ(pion_ffmpeg_reader_close(r), 0);
        CHECK(unlink(m2ts) == 0);
    }

    CHECK(unlink(film) == 0 && unlink(late) == 0 && unlink(tail_only) == 0 && unlink(vonly) == 0 &&
          unlink(part_a) == 0 && unlink(part_b) == 0 && unlink(reset_ts) == 0);
}
