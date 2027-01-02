// ---------------------------------------------------------------------------------------------
// Streaming packet and frame inspection tests
// ---------------------------------------------------------------------------------------------

// Encodes an interlaced top-field-first MPEG-2 TS file directly via libavcodec/libavformat.
static void make_interlaced_ts(const char *path) {
    AVFormatContext *oc = NULL;
    CHECK(avformat_alloc_output_context2(&oc, NULL, "mpegts", path) >= 0);
    const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
    CHECK(enc != NULL);
    AVStream *st = avformat_new_stream(oc, enc);
    CHECK(st != NULL);
    AVCodecContext *c = avcodec_alloc_context3(enc);
    CHECK(c != NULL);
    c->width = 64;
    c->height = 48;
    c->time_base = (AVRational){1, 25};
    c->framerate = (AVRational){25, 1};
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->gop_size = 10;
    c->max_b_frames = 0;
    c->bit_rate = 400000;
    c->flags |= AV_CODEC_FLAG_INTERLACED_DCT | AV_CODEC_FLAG_INTERLACED_ME;
    c->color_primaries = AVCOL_PRI_BT709;
    c->color_trc = AVCOL_TRC_BT709;
    c->colorspace = AVCOL_SPC_BT709;
    c->color_range = AVCOL_RANGE_MPEG;
    c->sample_aspect_ratio = (AVRational){4, 3};
    CHECK(avcodec_open2(c, enc, NULL) >= 0);
    CHECK(avcodec_parameters_from_context(st->codecpar, c) >= 0);
    st->sample_aspect_ratio = c->sample_aspect_ratio;
    st->time_base = c->time_base;
    av_dict_set(&oc->metadata, "service_name", "PionTestSvc", 0);
    CHECK(avio_open(&oc->pb, path, AVIO_FLAG_WRITE) >= 0);
    CHECK(avformat_write_header(oc, NULL) >= 0);
    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(f != NULL && pkt != NULL);
    f->format = c->pix_fmt;
    f->width = c->width;
    f->height = c->height;
    CHECK(av_frame_get_buffer(f, 0) >= 0);
    for (int i = 0; i < 15; i++) {
        CHECK(av_frame_make_writable(f) >= 0);
        memset(f->data[0], 40 + i * 8, (size_t)f->linesize[0] * (size_t)c->height);
        memset(f->data[1], 128, (size_t)f->linesize[1] * (size_t)(c->height / 2));
        memset(f->data[2], 128, (size_t)f->linesize[2] * (size_t)(c->height / 2));
        f->pts = i;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 7, 100)
        f->flags |= AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST;
#else
        f->interlaced_frame = 1;
        f->top_field_first = 1;
#endif
        CHECK(avcodec_send_frame(c, f) >= 0);
        while (avcodec_receive_packet(c, pkt) == 0) {
            av_packet_rescale_ts(pkt, c->time_base, st->time_base);
            pkt->stream_index = st->index;
            CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
    }
    CHECK(avcodec_send_frame(c, NULL) >= 0);
    while (avcodec_receive_packet(c, pkt) == 0) {
        av_packet_rescale_ts(pkt, c->time_base, st->time_base);
        pkt->stream_index = st->index;
        CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(oc) >= 0);
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&c);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
}

static void test_inspect_stream_and_programs(void) {
    char ts_path[512];
    at(ts_path, "insp_il.ts");
    make_interlaced_ts(ts_path);

    int64_t r = reader(ts_path, 1, 0);
    CHECK(r > 0);
    int64_t level = 0;
    char names[5 * PION_FFMPEG_NAME_CAP];
    EQ(pion_ffmpeg_reader_stream_detail(r, 0, &level, names), 0);
    CHECK(strlen(names) > 0); // MPEG-2 profile (e.g. "Main")
    CHECK(level != -99);      // never raw FF_LEVEL_UNKNOWN
    EQ(strcmp(names + PION_FFMPEG_NAME_CAP, "bt709"), 0);
    EQ(strcmp(names + 2 * PION_FFMPEG_NAME_CAP, "bt709"), 0);
    EQ(strcmp(names + 3 * PION_FFMPEG_NAME_CAP, "bt709"), 0);
    EQ(strcmp(names + 4 * PION_FFMPEG_NAME_CAP, "tv"), 0);

    uint8_t *progs = NULL;
    int64_t np = pion_ffmpeg_reader_programs(r, &progs);
    CHECK(np >= 1 && progs != NULL);
    int64_t *cells = (int64_t *)(void *)progs;
    CHECK(cells[0] >= 5);
    EQ(cells[2], 1);      // program_num == 1
    CHECK(cells[3] >= 1); // nb_stream_indexes >= 1
    EQ(cells[4], 0);      // stream 0 belongs to program 0
    CHECK(cells[4 + cells[3]] >= 1); // program has at least 1 metadata tag (service_name)
    pion_ffmpeg_free(progs);

    // Handle-kind separation: reader handle must be refused by inspect calls.
    int64_t dummy[11];
    EQ(pion_ffmpeg_inspect_clock(r, dummy), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_inspect_next_packet(r, dummy), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // Interlaced + top_field_first verified through FrameReader.
    int64_t fh = pion_ffmpeg_inspect_open(ts_path, (int64_t)strlen(ts_path), NULL, 0, 1, -1, PION_FFMPEG_UNKNOWN,
                                          PION_FFMPEG_UNKNOWN, THREADS);
    CHECK(fh > 0);
    // Inspect handle must be refused by reader calls, and decode=1 refused by next_packet.
    char fmt[PION_FFMPEG_NAME_CAP];
    EQ(pion_ffmpeg_reader_info(fh, dummy, fmt), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_inspect_next_packet(fh, dummy), PION_FFMPEG_E_BAD_ARG);
    int saw_il = 0, saw_tff = 0, count = 0;
    int64_t finfo[11];
    int32_t rc;
    while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
        count++;
        EQ(finfo[1], PION_FFMPEG_KIND_VIDEO);
        EQ(finfo[4], 40000); // 25 fps = 40ms
        EQ(finfo[5], 64);
        EQ(finfo[6], 48);
        EQ(finfo[7], 4);     // SAR 4:3
        EQ(finfo[8], 3);
        EQ(strcmp(names, "yuv420p"), 0);
        EQ(strcmp(names + PION_FFMPEG_NAME_CAP, "bt709"), 0);
        EQ(strcmp(names + 2 * PION_FFMPEG_NAME_CAP, "bt709"), 0);
        EQ(strcmp(names + 3 * PION_FFMPEG_NAME_CAP, "bt709"), 0);
        EQ(strcmp(names + 4 * PION_FFMPEG_NAME_CAP, "tv"), 0);
        if ((finfo[10] & PION_FFMPEG_FRM_FLAG_INTERLACED) != 0) {
            saw_il++;
        }
        if ((finfo[10] & PION_FFMPEG_FRM_FLAG_TFF) != 0) {
            saw_tff++;
        }
    }
    EQ(rc, 0);
    EQ(count, 15);
    CHECK(saw_il == 15 && saw_tff == 15);
    EQ(pion_ffmpeg_inspect_close(fh), 0);
    EQ(pion_ffmpeg_inspect_close(fh), PION_FFMPEG_E_BAD_HANDLE);
}

// Writes a 36-frame 25fps MPEG-4 (g=12, bf=2) + AAC MP4 so each sharded inspect test is self-contained.
static void make_inspect_b_mp4(const char *mp4) {
    int64_t wcfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0};
    wcfg[PION_FFMPEG_WCFG_VIDEO] = 1;
    wcfg[PION_FFMPEG_WCFG_WIDTH] = W;
    wcfg[PION_FFMPEG_WCFG_HEIGHT] = H;
    wcfg[PION_FFMPEG_WCFG_FPS_NUM] = 25;
    wcfg[PION_FFMPEG_WCFG_FPS_DEN] = 1;
    wcfg[PION_FFMPEG_WCFG_VBITRATE] = 800000;
    wcfg[PION_FFMPEG_WCFG_TRACKS] = 1;
    wcfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_RATE] = RATE;
    wcfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CHANNELS] = 2;
    int64_t w = writer(mp4, NAMES("\0\0mpeg4\0\0g=12\nbf=2\nsc_threshold=1000000000\0" AAC), wcfg);
    CHECK(w > 0);
    uint8_t rgba[W * H * 4];
    int16_t pcm[1920 * 2] = {0};
    for (int i = 0; i < 36; i++) {
        memset(rgba, (i * 7) & 255, sizeof(rgba));
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), PION_FFMPEG_UNKNOWN), 1);
        EQ(pion_ffmpeg_writer_audio(w, 0, (const uint8_t *)pcm, 1920), 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

#if !WITH_TSAN
// Count samples as FrameReader does, also where a seek starts decoding at a packet
// other than the first one. Compare the first four sound frames from each of `n` places on with
// those of one straight read: beside all streams, and alone.
static void inspect_sound_from(const char *path, int sound, const int64_t *from, int n) {
    enum { MOST = 5 };
    char names[5 * PION_FFMPEG_NAME_CAP];
    int64_t want[MOST][4][11], info[11];
    int found[MOST] = {0}, check[MOST] = {0}, need = 0;
    CHECK(n <= MOST);
    for (int i = 0; i < n; i++) {
        check[i] = n == 1 || takes(PLAIN, i, 3);
        need += check[i];
    }
    int64_t h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 1, -1, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
    CHECK(h > 0);
    for (int left = 4 * need; left > 0;) {
        EQ(pion_ffmpeg_inspect_next_frame(h, info, names), 1);
        for (int i = 0; i < n; i++) {
            if (check[i] && info[0] == sound && info[3] >= from[i] && found[i] < 4) {
                EQ(info[1], PION_FFMPEG_KIND_AUDIO);
                CHECK(info[7] > 0);
                memcpy(want[i][found[i]++], info, sizeof(info));
                left--;
            }
        }
    }
    EQ(pion_ffmpeg_inspect_close(h), 0);
    for (int i = 0; i < n; i++) {
        if (!check[i]) {
            continue;
        }
        for (int alone = 0; alone < 2; alone++) {
            h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 1, alone ? sound : -1, from[i], PION_FFMPEG_UNKNOWN, 1);
            CHECK(h > 0);
            for (int k = 0; k < 4; k++) {
                do {
                    EQ(pion_ffmpeg_inspect_next_frame(h, info, names), 1);
                } while (info[0] != sound);
                EQ(info[1], PION_FFMPEG_KIND_AUDIO);
                CHECK(info[3] >= from[i] && info[7] > 0);
                EQ(info[7], want[i][k][7]); // samples
                EQ(info[2], want[i][k][2]); // time and best estimate of it
                EQ(info[3], want[i][k][3]);
                EQ(info[4], want[i][k][4]); // duration
            }
            EQ(pion_ffmpeg_inspect_close(h), 0);
        }
    }
}
#define INSPECT_FROM(path, sound, ...)                                                                                     \
    inspect_sound_from(path, sound, (const int64_t[]){__VA_ARGS__}, (int)FF_ARRAY_ELEMS(((const int64_t[]){__VA_ARGS__})))

static int mkv_read_vint(const uint8_t *buf, size_t len, size_t *pos, int keep_marker, uint64_t *out) {
    if (*pos >= len || buf[*pos] == 0) {
        return 0;
    }
    uint8_t first = buf[*pos];
    size_t w = 1;
    while (w <= 8 && (first & (0x80u >> (w - 1))) == 0) {
        w++;
    }
    if (w > 8 || *pos + w > len) {
        return 0;
    }
    uint64_t v = keep_marker ? first : (uint64_t)(first & ((0x80u >> (w - 1)) - 1u));
    for (size_t i = 1; i < w; i++) {
        v = (v << 8) | buf[*pos + i];
    }
    *pos += w;
    *out = v;
    return 1;
}

static size_t mkv_put_vint(uint8_t *dst, uint64_t v, size_t width) {
    size_t w = width;
    if (w == 0) {
        for (w = 1; w <= 7; w++) {
            if (v < ((uint64_t)1 << (7 * w)) - 1) {
                break;
            }
        }
    }
    CHECK(w >= 1 && w <= 8);
    uint64_t enc = v | ((uint64_t)1 << (7 * w));
    for (size_t i = 0; i < w; i++) {
        dst[w - 1 - i] = (uint8_t)(enc >> (8 * i));
    }
    return w;
}

static size_t mkv_put_uint(uint8_t *dst, uint64_t v) {
    uint8_t tmp[8];
    size_t n = 0;
    do {
        tmp[n++] = (uint8_t)(v & 0xffu);
        v >>= 8;
    } while (v != 0);
    for (size_t i = 0; i < n; i++) {
        dst[i] = tmp[n - 1 - i];
    }
    return n;
}

static size_t mkv_put_elem(uint8_t *dst, uint32_t id, const uint8_t *body, size_t body_len) {
    size_t n = mkv_put_uint(dst, id);
    n += mkv_put_vint(dst + n, body_len, 0);
    memcpy(dst + n, body, body_len);
    return n + body_len;
}

// Appends Matroska CuePoint entries for `track_num` (1-based) using each cluster's raw block timestamp,
// matching what mkvmerge writes for Opus tracks (before CodecDelay is subtracted by the demuxer).
static void add_mkv_track_cues(const char *path, uint64_t track_num) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    EQ(fseek(f, 0, SEEK_END), 0);
    long sz = ftell(f);
    CHECK(sz > 0);
    EQ(fseek(f, 0, SEEK_SET), 0);
    size_t len = (size_t)sz;
    uint8_t *buf = malloc(len);
    CHECK(buf != NULL && fread(buf, 1, len, f) == len);
    EQ(fclose(f), 0);

    size_t pos = 0, seg_sz_pos = 0, seg_sz_w = 0, seg_data = 0;
    while (pos < len) {
        uint64_t eid = 0, esz = 0;
        CHECK(mkv_read_vint(buf, len, &pos, 1, &eid));
        size_t sp = pos;
        CHECK(mkv_read_vint(buf, len, &pos, 0, &esz));
        if (eid == 0x18538067u) {
            seg_sz_pos = sp;
            seg_sz_w = pos - sp;
            seg_data = pos;
            break;
        }
        pos += (size_t)esz;
    }
    CHECK(seg_data > 0 && seg_sz_w > 0);

    size_t cues_pos = 0, cues_body = 0, cues_end = 0;
    uint8_t *extra = NULL;
    size_t extra_len = 0, extra_cap = 0;
    int added = 0;

    while (pos < len) {
        size_t el_start = pos;
        uint64_t eid = 0, esz = 0;
        CHECK(mkv_read_vint(buf, len, &pos, 1, &eid));
        CHECK(mkv_read_vint(buf, len, &pos, 0, &esz));
        CHECK(pos + (size_t)esz <= len);
        size_t el_end = pos + (size_t)esz;
        if (eid == 0x1F43B675u) { // Cluster
            size_t cp = pos;
            uint64_t cluster_ts = 0;
            int got_track = 0;
            while (cp < el_end) {
                uint64_t ceid = 0, csz = 0;
                CHECK(mkv_read_vint(buf, el_end, &cp, 1, &ceid));
                CHECK(mkv_read_vint(buf, el_end, &cp, 0, &csz));
                CHECK(cp + (size_t)csz <= el_end);
                if (ceid == 0xE7u) { // Cluster Timestamp
                    cluster_ts = 0;
                    for (size_t k = 0; k < (size_t)csz; k++) {
                        cluster_ts = (cluster_ts << 8) | buf[cp + k];
                    }
                } else if ((ceid == 0xA3u || ceid == 0xA0u) && !got_track) {
                    size_t bp = cp, bend = cp + (size_t)csz;
                    if (ceid == 0xA0u) { // BlockGroup -> find Block (0xA1)
                        while (bp < bend) {
                            uint64_t beid = 0, bsz = 0;
                            CHECK(mkv_read_vint(buf, bend, &bp, 1, &beid));
                            CHECK(mkv_read_vint(buf, bend, &bp, 0, &bsz));
                            if (beid == 0xA1u) {
                                bend = bp + (size_t)bsz;
                                break;
                            }
                            bp += (size_t)bsz;
                        }
                    }
                    uint64_t tr = 0;
                    if (bp < bend && mkv_read_vint(buf, bend, &bp, 0, &tr) && tr == track_num && bp + 2 <= bend) {
                        int16_t rel = (int16_t)(((uint16_t)buf[bp] << 8) | buf[bp + 1]);
                        int64_t raw_ts = (int64_t)cluster_ts + rel;
                        if (raw_ts >= 0) {
                            uint8_t u_tr[8], u_cl[8], u_ts[8];
                            size_t n_tr = mkv_put_uint(u_tr, track_num);
                            size_t n_cl = mkv_put_uint(u_cl, (uint64_t)(el_start - seg_data));
                            size_t n_ts = mkv_put_uint(u_ts, (uint64_t)raw_ts);
                            uint8_t tp_body[40], tp_el[48], pt_body[80], pt_el[96];
                            size_t n_tpb = mkv_put_elem(tp_body, 0xF7u, u_tr, n_tr);
                            n_tpb += mkv_put_elem(tp_body + n_tpb, 0xF1u, u_cl, n_cl);
                            size_t n_tpe = mkv_put_elem(tp_el, 0xB7u, tp_body, n_tpb);
                            size_t n_ptb = mkv_put_elem(pt_body, 0xB3u, u_ts, n_ts);
                            memcpy(pt_body + n_ptb, tp_el, n_tpe);
                            n_ptb += n_tpe;
                            size_t n_pt = mkv_put_elem(pt_el, 0xBBu, pt_body, n_ptb);
                            if (extra_len + n_pt > extra_cap) {
                                extra_cap = extra_cap == 0 ? 4096 : extra_cap * 2;
                                extra = realloc(extra, extra_cap);
                                CHECK(extra != NULL);
                            }
                            memcpy(extra + extra_len, pt_el, n_pt);
                            extra_len += n_pt;
                            added++;
                            got_track = 1;
                        }
                    }
                }
                cp += (size_t)csz;
            }
        } else if (eid == 0x1C53BB6Bu) { // Cues
            cues_pos = el_start;
            cues_body = pos;
            cues_end = el_end;
        }
        pos = el_end;
    }
    CHECK(added > 0 && cues_pos > 0);

    size_t old_body_len = cues_end - cues_body;
    size_t new_body_len = old_body_len + extra_len;
    uint8_t cues_hdr[16];
    size_t cues_hdr_len = mkv_put_uint(cues_hdr, 0x1C53BB6Bu);
    cues_hdr_len += mkv_put_vint(cues_hdr + cues_hdr_len, new_body_len, 0);
    size_t tail_len = len - cues_end;
    size_t out_len = cues_pos + cues_hdr_len + new_body_len + tail_len;
    uint8_t *out = malloc(out_len);
    CHECK(out != NULL);
    size_t o = 0;
    memcpy(out + o, buf, cues_pos);
    o += cues_pos;
    memcpy(out + o, cues_hdr, cues_hdr_len);
    o += cues_hdr_len;
    memcpy(out + o, buf + cues_body, old_body_len);
    o += old_body_len;
    memcpy(out + o, extra, extra_len);
    o += extra_len;
    memcpy(out + o, buf + cues_end, tail_len);
    o += tail_len;
    EQ(o, out_len);
    mkv_put_vint(out + seg_sz_pos, (uint64_t)(out_len - seg_data), seg_sz_w);

    f = fopen(path, "wb");
    CHECK(f != NULL);
    EQ(fwrite(out, 1, out_len, f), out_len);
    EQ(fclose(f), 0);
    free(out);
    free(extra);
    free(buf);
}

static void test_inspect_delay(void) {
    if (avcodec_find_encoder_by_name("opus") == NULL) {
        printf("skipped: inspecting Opus, no encoder\n");
        return;
    }
    char path[512], late[512], both[512];
    sound_alone(at(path, "inspect.mka"), NAMES("\0\0\0\0\0opus\0strict=-2\nb=12000"), RATE);
    INSPECT_FROM(path, 0, 240000);
    // 312 samples at 48 kHz, as with libopus. The delay can also fill a whole packet.
    moved(path, at(late, "inspect.webm"), (const int64_t[]){0}, NULL, 0, 312);
    INSPECT_FROM(late, 0, 1, 41000, 41001, 501000);
    EQ(remove(late), 0);
    EQ(remove(path), 0);
    make_frames_wh(at(path, "opus.mkv"), NAMES("\0\0mpeg4\0\0\0opus\0strict=-2\nopus_delay=2.5\nb=12000"), 4000000, FRAMES, 16, 16);
    joined(at(both, "both.mkv"), path, (const char *const[]){path, path}, (const int64_t[]){0, 500000}, 2);
    INSPECT_FROM(both, 1, 400000);
    INSPECT_FROM(both, 2, 400000, 700000);
    EQ(remove(both), 0);
    EQ(remove(path), 0);
    // A second track first heard after probing the file. Keep its own first
    // packet at the boundary, yet do not shorten one in the middle of it,
    // including right after a long pause where `go_back` must reach across it.
    make_frames_wh(at(path, "longer.mkv"), NAMES("\0\0mpeg4\0\0g=3\0opus\0strict=-2\nb=12000"), 400000, 17 * FPS, 16, 16);
    joined(at(both, "later.mkv"), path, (const char *const[]){path, path}, (const int64_t[]){0, 5400000}, 2);
    moved(both, at(late, "later.mka"), (const int64_t[]){-1, 0, 0}, NULL, 1, 312);
    INSPECT_FROM(late, 1, 5200000, 5407000, 6121000);
    EQ(remove(late), 0);
    {
        // Rewrite `later.mkv` keeping video + both audio tracks, shifting track 1 by +8 ms so a seek to
        // the 15.600 s cluster sees track 1 slightly late on try 0 (resetting `go_back`'s step), while
        // track 2 has a 10.5 s pause (5.60 s -> 16.081 s) that only `go_back`'s last-try `LOOK_FAR_US` crosses.
        AVFormatContext *in = NULL, *out = NULL;
        AVPacket *pkt = av_packet_alloc();
        AVDictionary *opts = NULL;
        int64_t gap2 = PION_FFMPEG_UNKNOWN;
        CHECK(pkt != NULL && avformat_open_input(&in, both, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
        CHECK(avformat_alloc_output_context2(&out, NULL, "matroska", at(late, "pause.mkv")) >= 0);
        for (unsigned i = 0; i < in->nb_streams; i++) {
            AVStream *st = avformat_new_stream(out, NULL);
            CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[i]->codecpar) >= 0);
            st->codecpar->codec_tag = 0;
            if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                st->codecpar->initial_padding = 312;
                AV_WL16(st->codecpar->extradata + 10, 312);
            }
            st->time_base = in->streams[i]->time_base;
        }
        CHECK(av_dict_set_int(&opts, "cluster_time_limit", 400, 0) >= 0);
        CHECK(avio_open(&out->pb, late, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
        EQ(av_dict_count(opts), 0);
        while (av_read_frame(in, pkt) >= 0) {
            int o = pkt->stream_index;
            const AVStream *ist = in->streams[o];
            av_packet_rescale_ts(pkt, ist->time_base, out->streams[o]->time_base);
            int64_t t_us = av_rescale_q(pkt->pts, out->streams[o]->time_base, (AVRational){1, 1000000});
            if (o == 1) {
                int64_t d1 = av_rescale_q(8000, (AVRational){1, 1000000}, out->streams[o]->time_base);
                pkt->pts += d1;
                pkt->dts += d1;
            } else if (o == 2 && t_us >= 5600000) {
                if (gap2 == PION_FFMPEG_UNKNOWN) {
                    gap2 = av_rescale_q(16081000, (AVRational){1, 1000000}, out->streams[o]->time_base) - pkt->pts;
                }
                pkt->pts += gap2;
                pkt->dts += gap2;
                if (av_rescale_q(pkt->pts, out->streams[o]->time_base, (AVRational){1, 1000000}) > 17000000) {
                    av_packet_unref(pkt);
                    continue;
                }
            }
            pkt->pos = -1;
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
        CHECK(av_write_trailer(out) >= 0);
        avio_closep(&out->pb);
        avformat_free_context(out);
        avformat_close_input(&in);
        av_packet_free(&pkt);
        av_dict_free(&opts);
        CHECK(gap2 != PION_FFMPEG_UNKNOWN);
        INSPECT_FROM(late, 2, 16080000);
        EQ(remove(late), 0);
    }
    // Late-starting Opus track with Matroska Cues (raw CueTime before CodecDelay subtraction, as
    // mkvmerge writes): track 0 has 2 ms PCM packets (> 1000 packets in the 5 s probe window so
    // `before_seek`'s 1000-packet cap stops before reaching track 1, leaving track 1 known solely
    // through Cues, as with 2.5 ms Opus in mkvmerge). `to_beginning` must not skip track 1's first
    // block when reading track 1 alone, both when track 0 continues past track 1's start (mode 0)
    // and when track 0 ends well before track 1 starts (mode 1); and audio-only seeks past the
    // first cluster must not take the 200 ms video-only lead in `inspect_from`.
    for (int mode = 0; mode < 2; mode++) {
        AVFormatContext *in = NULL, *out = NULL;
        AVPacket *pkt = av_packet_alloc();
        AVDictionary *opts = NULL;
        CHECK(pkt != NULL && avformat_open_input(&in, both, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
        CHECK(avformat_alloc_output_context2(&out, NULL, "matroska", at(late, mode == 0 ? "late_cue.mka" : "late_end0.mka")) >= 0);
        AVStream *s0 = avformat_new_stream(out, NULL);
        CHECK(s0 != NULL);
        s0->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        s0->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
        s0->codecpar->sample_rate = RATE;
        av_channel_layout_default(&s0->codecpar->ch_layout, 1);
        s0->time_base = (AVRational){1, 1000};
        AVStream *s1 = avformat_new_stream(out, NULL);
        CHECK(s1 != NULL && avcodec_parameters_copy(s1->codecpar, in->streams[2]->codecpar) >= 0);
        s1->codecpar->codec_tag = 0;
        s1->codecpar->initial_padding = 312;
        AV_WL16(s1->codecpar->extradata + 10, 312);
        s1->time_base = in->streams[2]->time_base;
        CHECK(av_dict_set_int(&opts, "cluster_time_limit", 160, 0) >= 0);
        CHECK(av_dict_set_int(&opts, "cluster_size_limit", 1048576, 0) >= 0);
        CHECK(avio_open(&out->pb, late, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
        EQ(av_dict_count(opts), 0);

        // Write 2 ms (96-sample) PCM packets on stream 0: 0..10 s (mode 0) or 0..6 s (mode 1),
        // giving exact 160 ms clusters (0, 160, ..., 7200 ms) and > 1000 packets in the 5 s probe window.
        int n0_pkts = mode == 0 ? 5000 : 3000;
        for (int k = 0; k < n0_pkts; k++) {
            CHECK(av_new_packet(pkt, 96 * 2) >= 0);
            memset(pkt->data, 0, (size_t)pkt->size);
            pkt->stream_index = 0;
            pkt->pts = pkt->dts = av_rescale_q((int64_t)k * 96, (AVRational){1, RATE}, s0->time_base);
            pkt->duration = av_rescale_q(96, (AVRational){1, RATE}, s0->time_base);
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
        // Copy Opus stream 2 from `both` shifted so its raw Matroska timestamp (pts + 7 ms CodecDelay)
        // lands at 7203 ms in mode 0 (inside track 0's 7200 ms cluster, while track 0 continues to
        // 10 s) and at 7307 ms in mode 1 (after track 0 ends at 6 s).
        int64_t t1_base = PION_FFMPEG_UNKNOWN;
        int64_t target1 = av_rescale_q(mode == 0 ? 7196000 : 7300000, (AVRational){1, 1000000}, s1->time_base);
        while (av_read_frame(in, pkt) >= 0) {
            if (pkt->stream_index != 2) {
                av_packet_unref(pkt);
                continue;
            }
            av_packet_rescale_ts(pkt, in->streams[2]->time_base, s1->time_base);
            if (t1_base == PION_FFMPEG_UNKNOWN) {
                t1_base = pkt->pts;
            }
            pkt->pts = pkt->pts - t1_base + target1;
            pkt->dts = pkt->pts;
            if (av_rescale_q(pkt->pts, s1->time_base, (AVRational){1, 1000000}) > 9500000) {
                av_packet_unref(pkt);
                break;
            }
            pkt->stream_index = 1;
            pkt->pos = -1;
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
        CHECK(av_write_trailer(out) >= 0);
        avio_closep(&out->pb);
        avformat_free_context(out);
        avformat_close_input(&in);
        av_packet_free(&pkt);
        av_dict_free(&opts);

        add_mkv_track_cues(late, 2);

        // Find exact first frame PTS of track 1 from a sequential read from 0.
        int64_t h0 = pion_ffmpeg_inspect_open(late, (int64_t)strlen(late), NULL, 0, 1, 1, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
        CHECK(h0 > 0);
        int64_t finfo[11];
        char fnames[5 * PION_FFMPEG_NAME_CAP];
        EQ(pion_ffmpeg_inspect_next_frame(h0, finfo, fnames), 1);
        int64_t first_pts = finfo[3];
        CHECK(first_pts > 7000000);
        EQ(pion_ffmpeg_inspect_close(h0), 0);

        INSPECT_FROM(late, 1, 5000000, first_pts, first_pts + 3000, first_pts + 7000, first_pts + 200000);

        if (mode == 0) {
            // Audio-only seek into the second 160 ms cluster must not take the 200 ms video lead
            // (which would pull it back before track 1's start and read an extra cluster of packets).
            int64_t h1 = pion_ffmpeg_inspect_open(late, (int64_t)strlen(late), NULL, 0, 1, 1, first_pts + 200000, PION_FFMPEG_UNKNOWN, 1);
            CHECK(h1 > 0);
            EQ(pion_ffmpeg_inspect_next_frame(h1, finfo, fnames), 1);
            int64_t pkts = 0, frms = 0;
            EQ(pion_ffmpeg_inspect_counts(h1, &pkts, &frms), 0);
            CHECK(pkts <= 9);
            EQ(pion_ffmpeg_inspect_close(h1), 0);

            // Reader reading track 1 alone must also match sequential PCM after seeking before track 1.
            int64_t rcfg[PION_FFMPEG_RCFG_CELLS + 1] = {0};
            rcfg[PION_FFMPEG_RCFG_AUDIO] = 1;
            rcfg[PION_FFMPEG_RCFG_TRACKS] = 1;
            rcfg[PION_FFMPEG_RCFG_CELLS] = 1;
            int64_t r0 = pion_ffmpeg_reader_open(late, (int64_t)strlen(late), rcfg);
            int64_t r1 = pion_ffmpeg_reader_open(late, (int64_t)strlen(late), rcfg);
            CHECK(r0 > 0 && r1 > 0);
            EQ(pion_ffmpeg_reader_seek(r1, 5000000), 0);
            for (int k = 0; k < 3; k++) {
                uint8_t *b0 = NULL, *b1 = NULL;
                int64_t i0[9] = {0}, i1[9] = {0};
                int64_t n0 = pion_ffmpeg_reader_next(r0, &b0, i0);
                int64_t n1 = pion_ffmpeg_reader_next(r1, &b1, i1);
                CHECK(n0 > 0 && n0 == n1);
                EQ(i0[1], i1[1]);
                EQ(memcmp(b0, b1, (size_t)n0), 0);
                pion_ffmpeg_free(b0);
                pion_ffmpeg_free(b1);
            }
            EQ(pion_ffmpeg_reader_close(r0), 0);
            EQ(pion_ffmpeg_reader_close(r1), 0);
        }
        EQ(remove(late), 0);
    }
    EQ(remove(both), 0);
    EQ(remove(path), 0);
    // Video + two AC-3 tracks where stream 2 starts after probing (~6.2 s): seeking just past an
    // 8 s keyframe must lead far enough back to bring an earlier audio packet into the index.
    if (avcodec_find_encoder(AV_CODEC_ID_AC3) != NULL) {
        make_frames(at(path, "long.mkv"), NAMES("\0\0mpeg4\0\0g=50\nsc_threshold=1000000000\0ac3\0"), 400000, 11 * FPS);
        joined(at(both, "beside.mkv"), path, (const char *const[]){path, path}, (const int64_t[]){0, 6200000}, 2);
        INSPECT_FROM(both, 2, 8006500);
        EQ(remove(both), 0);
        EQ(remove(path), 0);
    }
    // HLS with fMP4 segments and Opus: `before_seek` must record the first packet and `inspect_delay`
    // must honor `first->met`, or a mid-playlist seek strips the encoder delay a second time.
    if (LIBAVFORMAT_VERSION_MAJOR >= 62 && av_guess_format("hls", NULL, NULL) != NULL &&
        av_find_input_format("hls") != NULL) {
        char names[1400];
        int n = snprintf(names, sizeof(names),
                         "hls%chls_time=0.25\nhls_segment_type=fmp4\nhls_fmp4_init_filename=insp_init.mp4\nhls_list_size=0\nhls_segment_filename=%s%c%c%c%copus%cstrict=-2\nopus_delay=2.5\nb=12000",
                         0, at(path, "insp_hls%d.m4s"), 0, 0, 0, 0, 0);
        sound_alone(at(path, "insp_hls.m3u8"), names, n + 1, RATE);
        INSPECT_FROM(path, 0, 500000);
        EQ(remove(path), 0);
        EQ(remove(at(path, "insp_init.mp4")), 0);
        for (int i = 0; i < 6; i++) {
            char seg[32];
            snprintf(seg, sizeof(seg), "insp_hls%d.m4s", i);
            remove(at(path, seg));
        }
    }
}
#endif

static void test_inspect_packets_and_frames(void) {
    char mp4[512], disc[512];
    at(mp4, "insp_b.mp4");
    at(disc, "insp_disc.mp4");
    make_inspect_b_mp4(mp4);

    // PacketReader: clock_us matches Reader::clock_us, B-frame reordering visible.
    int64_t r = reader(mp4, 0, 0);
    int64_t r_clk = -1, p_clk = -2;
    EQ(pion_ffmpeg_reader_clock(r, &r_clk), 0);
    // AAC stream has FF_LEVEL_UNKNOWN (-99) in FFmpeg -> must be mapped to PION_FFMPEG_UNKNOWN.
    int64_t a_level = 0;
    char a_names[5 * PION_FFMPEG_NAME_CAP];
    EQ(pion_ffmpeg_reader_stream_detail(r, 1, &a_level, a_names), 0);
    EQ(a_level, PION_FFMPEG_UNKNOWN);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // Load whole MP4 into memory to verify packet `pos` and raw packet `data` byte-for-byte.
    FILE *mp4f = fopen(mp4, "rb");
    CHECK(mp4f != NULL);
    fseek(mp4f, 0, SEEK_END);
    long mp4_sz = ftell(mp4f);
    fseek(mp4f, 0, SEEK_SET);
    uint8_t *mp4_bytes = malloc((size_t)mp4_sz);
    CHECK(mp4_bytes != NULL && (long)fread(mp4_bytes, 1, (size_t)mp4_sz, mp4f) == mp4_sz);
    fclose(mp4f);

    int64_t ph = pion_ffmpeg_inspect_open(mp4, (int64_t)strlen(mp4), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    EQ(pion_ffmpeg_inspect_clock(ph, &p_clk), 0);
    EQ(p_clk, r_clk);
    uint8_t *extradata = NULL;
    int64_t ed_len = pion_ffmpeg_inspect_codec_data(ph, 1, &extradata);
    CHECK(ed_len >= 2 && extradata != NULL); // AAC AudioSpecificConfig
    pion_ffmpeg_free(extradata);
    int64_t pinfo[8];
    int vpkts = 0, keys = 0, reordered = 0;
    int32_t rc;
    uint8_t *pdata = NULL, *pside = NULL;
    int64_t pside_n = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet_data(ph, pinfo, &pdata, &pside, &pside_n)) == 1) {
        EQ(pinfo[0], 0);
        EQ(pinfo[1], PION_FFMPEG_KIND_VIDEO);
        EQ(pinfo[4], 40000); // 25 fps packet duration
        CHECK(pinfo[5] > 0 && pdata != NULL);
        CHECK(pinfo[6] >= 0 && pinfo[6] + pinfo[5] <= mp4_sz);
        EQ(memcmp(pdata, mp4_bytes + pinfo[6], (size_t)pinfo[5]), 0);
        pion_ffmpeg_free(pdata);
        pion_ffmpeg_free(pside);
        if ((pinfo[7] & PION_FFMPEG_PKT_FLAG_KEY) != 0) {
            keys++;
        }
        if (pinfo[2] != PION_FFMPEG_UNKNOWN && pinfo[3] != PION_FFMPEG_UNKNOWN && pinfo[2] != pinfo[3]) {
            reordered++;
        }
        vpkts++;
    }
    EQ(rc, 0);
    EQ(vpkts, 36);
    CHECK(keys >= 3 && keys <= 5);
    CHECK(reordered > 0);
    EQ(pion_ffmpeg_inspect_close(ph), 0);
    free(mp4_bytes);

    // B-frame end_us: 10 frames (0..360ms, end_us = 400000). With bf=2, P-frame at 400ms has DTS < 400ms
    // while B-frames at 320ms/360ms come behind it in file order. Neither PacketReader nor FrameReader may miss them.
    ph = pion_ffmpeg_inspect_open(mp4, (int64_t)strlen(mp4), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, 400000, 0);
    CHECK(ph > 0);
    vpkts = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        CHECK(pinfo[2] < 400000);
        vpkts++;
    }
    EQ(rc, 0);
    EQ(vpkts, 10);
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    int64_t fh = pion_ffmpeg_inspect_open(mp4, (int64_t)strlen(mp4), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN, 400000,
                                          THREADS < 2 ? THREADS : 2);
    CHECK(fh > 0);
    int64_t finfo[11];
    char names[5 * PION_FFMPEG_NAME_CAP];
    int vfrms = 0, saw_i = 0, saw_p = 0, saw_b = 0, saw_fkey = 0;
    while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
        CHECK(finfo[3] != PION_FFMPEG_UNKNOWN && finfo[3] < 400000);
        EQ(finfo[4], 40000);
        saw_i += finfo[9] == PION_FFMPEG_PICT_I;
        saw_p += finfo[9] == PION_FFMPEG_PICT_P;
        saw_b += finfo[9] == PION_FFMPEG_PICT_B;
        saw_fkey += (finfo[10] & PION_FFMPEG_FRM_FLAG_KEY) != 0;
        vfrms++;
    }
    EQ(rc, 0);
    EQ(vfrms, 10);
    EQ(saw_fkey, 1);
    CHECK(saw_i >= 1 && saw_p >= 1 && saw_b >= 1);
    EQ(pion_ffmpeg_inspect_close(fh), 0);

    // Audio frame metadata: exact sample_rate, channels, samples.
    fh = pion_ffmpeg_inspect_open(mp4, (int64_t)strlen(mp4), NULL, 0, 1, 1, PION_FFMPEG_UNKNOWN, 200000, 1);
    CHECK(fh > 0);
    int afrms = 0;
    while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
        EQ(finfo[0], 1);
        EQ(finfo[1], PION_FFMPEG_KIND_AUDIO);
        EQ(finfo[5], RATE);
        EQ(finfo[6], 2);
        EQ(finfo[7], 1024);
        afrms++;
    }
    EQ(rc, 0);
    CHECK(afrms >= 5);
    EQ(pion_ffmpeg_inspect_close(fh), 0);

    // start_us semantics: 700ms lies between keyframes at 480ms and 960ms.
    // PacketReader starts from the keyframe at 480ms; FrameReader decodes from 480ms and emits only >= 700ms.
    ph = pion_ffmpeg_inspect_open(mp4, (int64_t)strlen(mp4), NULL, 0, 0, 0, 700000, 1000000, 0);
    CHECK(ph > 0);
    EQ(pion_ffmpeg_inspect_next_packet(ph, pinfo), 1);
    CHECK((pinfo[7] & PION_FFMPEG_PKT_FLAG_KEY) != 0);
    CHECK(pinfo[2] >= 440000 && pinfo[2] <= 480000 + 1000);
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    fh = pion_ffmpeg_inspect_open(mp4, (int64_t)strlen(mp4), NULL, 0, 1, 0, 700000, 1000000, THREADS);
    CHECK(fh > 0);
    int64_t first_pts = PION_FFMPEG_UNKNOWN;
    vfrms = 0;
    while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
        if (first_pts == PION_FFMPEG_UNKNOWN) {
            first_pts = finfo[3];
        }
        CHECK(finfo[3] >= 700000 && finfo[3] < 1000000);
        vfrms++;
    }
    EQ(rc, 0);
    CHECK(vfrms == 7 && first_pts >= 700000 && first_pts <= 720000 + 1000);
    EQ(pion_ffmpeg_inspect_close(fh), 0);

    // Discard flag: hidden edit-list trim produces AV_PKT_FLAG_DISCARD packets.
    int64_t m = pion_ffmpeg_remux_open(disc, (int64_t)strlen(disc), "", 0, PION_FFMPEG_COPY_VIDEO, NULL, 0, 0);
    CHECK(m > 0);
    int64_t actual = 0;
    EQ(pion_ffmpeg_remux_add(m, mp4, (int64_t)strlen(mp4), NULL, 0, 700000, 1200000, PION_FFMPEG_CLIP_HIDE, &actual), 0);
    EQ(pion_ffmpeg_remux_start(m), 0);
    int64_t prog[3];
    while ((rc = pion_ffmpeg_remux_step(m, 500, prog)) == 1) {}
    EQ(rc, 0);
    EQ(pion_ffmpeg_remux_close(m), 0);
    ph = pion_ffmpeg_inspect_open(disc, (int64_t)strlen(disc), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    int saw_discard = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        if ((pinfo[7] & PION_FFMPEG_PKT_FLAG_DISCARD) != 0) {
            saw_discard++;
        }
    }
    EQ(rc, 0);
    CHECK(saw_discard > 0);
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    // end_us on B-frame stream must stop by DTS, not PTS: a reference frame with PTS >= end_us
    // but DTS < end_us must not cut off the following B-frames whose PTS < end_us.
    ph = pion_ffmpeg_inspect_open(mp4, (int64_t)strlen(mp4), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, 200000, 0);
    CHECK(ph > 0);
    int b_before_200 = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        CHECK(pinfo[2] < 200000);
        b_before_200++;
    }
    EQ(rc, 0);
    EQ(b_before_200, 5);
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    // Explicit input format/decoders (`ffprobe -f` / `-c`) via pion_ffmpeg_inspect_open_input.
    {
        static const char dec_spec[] = "\0" "0\0" "v\0mpeg4\0" "a\0aac";
        fh = pion_ffmpeg_inspect_open_input(mp4, (int64_t)strlen(mp4), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN, 400000, 1,
                                            dec_spec, (int64_t)sizeof(dec_spec));
        CHECK(fh > 0);
        int cnt = 0;
        while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
            CHECK(finfo[3] < 400000);
            cnt++;
        }
        EQ(rc, 0);
        EQ(cnt, 10);
        EQ(pion_ffmpeg_inspect_close(fh), 0);

        // Raw video input via inspect_open_input (no container header).
        static const char raw_spec[] = "rawvideo\0pixel_format\0yuv420p\0video_size\0" "16x16\0framerate\0" "25/1";
        uint8_t raw[3 * 16 * 16 * 3 / 2];
        memset(raw, 0x80, sizeof(raw));
        fh = pion_ffmpeg_inspect_open_input(NULL, 0, raw, (int64_t)sizeof(raw), 1, 0, PION_FFMPEG_UNKNOWN,
                                            PION_FFMPEG_UNKNOWN, 1, raw_spec, (int64_t)sizeof(raw_spec));
        CHECK(fh > 0);
        int rcnt = 0;
        while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
            EQ(finfo[5], 16);
            EQ(finfo[6], 16);
            rcnt++;
        }
        EQ(rc, 0);
        EQ(rcnt, 3);
        EQ(pion_ffmpeg_inspect_close(fh), 0);

        // Error cases: unknown decoder, wrong media type, unmatched stream specifier, bad input_len.
        static const char bad_dec[] = "\0" "0\0" "v\0no_such_decoder_xyz";
        EQ(pion_ffmpeg_inspect_open_input(mp4, (int64_t)strlen(mp4), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN,
                                          PION_FFMPEG_UNKNOWN, 1, bad_dec, (int64_t)sizeof(bad_dec)),
           PION_FFMPEG_E_NO_CODEC);
        static const char wrong_type[] = "\0" "0\0" "v\0aac";
        EQ(pion_ffmpeg_inspect_open_input(mp4, (int64_t)strlen(mp4), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN,
                                          PION_FFMPEG_UNKNOWN, 1, wrong_type, (int64_t)sizeof(wrong_type)),
           PION_FFMPEG_E_BAD_ARG);
        static const char no_match[] = "\0" "0\0" "a:5\0aac";
        EQ(pion_ffmpeg_inspect_open_input(mp4, (int64_t)strlen(mp4), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN,
                                          PION_FFMPEG_UNKNOWN, 1, no_match, (int64_t)sizeof(no_match)),
           PION_FFMPEG_E_NO_STREAM);
        EQ(pion_ffmpeg_inspect_open_input(mp4, (int64_t)strlen(mp4), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN,
                                          PION_FFMPEG_UNKNOWN, 1, NULL, 1),
           PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_inspect_open_input(mp4, (int64_t)strlen(mp4), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN,
                                          PION_FFMPEG_UNKNOWN, 1, dec_spec, -1),
           PION_FFMPEG_E_BAD_ARG);
    }
}

// Writes a wide-interleave MKV (audio lags video by 1.5s in file order + sparse subtitle track) so sharded tests are self-contained.
static void make_inspect_skew_mkv(const char *path) {
    AVFormatContext *oc = NULL;
    CHECK(avformat_alloc_output_context2(&oc, NULL, "matroska", path) >= 0);
    AVStream *sv = avformat_new_stream(oc, NULL);
    AVStream *sa = avformat_new_stream(oc, NULL);
    AVStream *ss = avformat_new_stream(oc, NULL);
    CHECK(sv != NULL && sa != NULL && ss != NULL);
    sv->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    sv->codecpar->codec_id = AV_CODEC_ID_MPEG4;
    sv->codecpar->width = 64;
    sv->codecpar->height = 48;
    sv->time_base = (AVRational){1, 1000};
    sa->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    sa->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    sa->codecpar->sample_rate = 1000;
    av_channel_layout_default(&sa->codecpar->ch_layout, 1);
    sa->time_base = (AVRational){1, 1000};
    ss->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
    ss->codecpar->codec_id = AV_CODEC_ID_SUBRIP;
    ss->time_base = (AVRational){1, 1000};
    CHECK(avio_open(&oc->pb, path, AVIO_FLAG_WRITE) >= 0);
    CHECK(avformat_write_header(oc, NULL) >= 0);

    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    uint8_t vbuf[16] = {0, 0, 1, 0xb6, 1, 2, 3, 4};
    uint8_t abuf[80] = {0}; // 40ms of 1000 Hz mono s16le
    const char *sub = "hello";
    // Write 1 sparse subtitle at 200ms.
    CHECK(av_new_packet(pkt, (int)strlen(sub)) == 0);
    memcpy(pkt->data, sub, strlen(sub));
    pkt->stream_index = ss->index;
    pkt->pts = pkt->dts = 200;
    pkt->duration = 500;
    CHECK(av_write_frame(oc, pkt) >= 0);
    av_packet_unref(pkt);

    // Write 500 video packets (0..20s, 40ms each) with audio deliberately lagging 1500ms behind in file order.
    // Use av_write_frame (non-interleaved) so the file really has 1.5s skew!
    for (int i = 0; i < 500; i++) {
        CHECK(av_new_packet(pkt, sizeof(vbuf)) == 0);
        memcpy(pkt->data, vbuf, sizeof(vbuf));
        pkt->stream_index = sv->index;
        pkt->pts = pkt->dts = i * 40;
        pkt->duration = 40;
        pkt->flags = (i % 25 == 0) ? AV_PKT_FLAG_KEY : 0;
        CHECK(av_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);

        int a = i - 38; // 1.52s behind video in file order
        if (a >= 0) {
            CHECK(av_new_packet(pkt, sizeof(abuf)) == 0);
            memcpy(pkt->data, abuf, sizeof(abuf));
            pkt->stream_index = sa->index;
            pkt->pts = pkt->dts = a * 40;
            pkt->duration = 40;
            pkt->flags = AV_PKT_FLAG_KEY;
            CHECK(av_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
    }
    CHECK(av_write_trailer(oc) >= 0);
    av_packet_free(&pkt);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
}

// Wide interleave (audio lags video by 1.5s in file order) + sparse subtitle track (1 cue at 0.2s, 20s file).
static void test_inspect_wide_and_sparse(void) {
    char path[512];
    at(path, "insp_skew.mkv");
    make_inspect_skew_mkv(path);

    // Read all streams up to end_us = 2.0s: must get all 50 video packets, all 50 audio packets (despite 1.52s lag),
    // and the 1 subtitle packet, and stop around 12s (end_us + 10s sparse slack), well before the 20s EOF.
    int64_t ph = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 0, -1, PION_FFMPEG_UNKNOWN, 2000000, 0);
    CHECK(ph > 0);
    int64_t pinfo[8];
    int vc = 0, ac = 0, sc = 0;
    int32_t rc;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        if (pinfo[0] == 0) {
            vc++;
        } else if (pinfo[0] == 1) {
            ac++;
        } else if (pinfo[0] == 2) {
            sc++;
        }
    }
    EQ(rc, 0);
    EQ(vc, 50);
    EQ(ac, 50);
    EQ(sc, 1);
    int64_t demuxed = 0, decoded = 0;
    EQ(pion_ffmpeg_inspect_counts(ph, &demuxed, &decoded), 0);
    CHECK(demuxed < 700); // full file has 963 packets; stopped at ~12s (~565 packets), not 20s
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    // Selecting ONLY the sparse subtitle stream (stream=2) with end_us=2s must also stop at ~12s, not EOF.
    ph = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 0, 2, PION_FFMPEG_UNKNOWN, 2000000, 0);
    CHECK(ph > 0);
    sc = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        EQ(pinfo[0], 2);
        sc++;
    }
    EQ(rc, 0);
    EQ(sc, 1);
    EQ(pion_ffmpeg_inspect_counts(ph, &demuxed, &decoded), 0);
    CHECK(demuxed < 700);
    EQ(pion_ffmpeg_inspect_close(ph), 0);
}

static void test_inspect_corrupt_and_long(void) {
    // 1. Corrupt video packet: FrameReader must fail with an error and report packets_read > 0.
    char src[512], bad[512], long_path[512];
    at(src, "insp_b_corrupt.mp4");
    at(bad, "insp_bad.mp4");
    at(long_path, "insp_1h.mkv");
    make_inspect_b_mp4(src);

    FILE *in = fopen(src, "rb");
    CHECK(in != NULL);
    fseek(in, 0, SEEK_END);
    long sz = ftell(in);
    CHECK(sz > 2048);
    fseek(in, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)sz);
    CHECK(buf != NULL && (long)fread(buf, 1, (size_t)sz, in) == sz);
    fclose(in);

    // Flip 4 bytes in the middle of a P-frame (packet >= 10, keeping its VOP header intact):
    // without AV_EF_EXPLODE the MPEG-4 decoder conceals the damaged macroblocks and returns rc == 0;
    // with AV_EF_EXPLODE enabled after the first frame, decoding fails with AVERROR_INVALIDDATA.
    int64_t ph = pion_ffmpeg_inspect_open(src, (int64_t)strlen(src), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    int64_t pinfo[8], target_pos = -1, target_sz = 0;
    for (int i = 0; i < 30; i++) {
        if (pion_ffmpeg_inspect_next_packet(ph, pinfo) != 1) {
            break;
        }
        if (i >= 10 && (pinfo[7] & PION_FFMPEG_PKT_FLAG_KEY) == 0 && pinfo[5] >= 32) {
            target_pos = pinfo[6];
            target_sz = pinfo[5];
            break;
        }
    }
    EQ(pion_ffmpeg_inspect_close(ph), 0);
    CHECK(target_pos > 0 && target_pos + target_sz <= sz);
    for (int64_t i = 0; i < 4; i++) {
        buf[target_pos + target_sz / 2 + i] ^= 0xFF;
    }
    FILE *out = fopen(bad, "wb");
    CHECK(out != NULL && (long)fwrite(buf, 1, (size_t)sz, out) == sz);
    fclose(out);

    int64_t fh = pion_ffmpeg_inspect_open(bad, (int64_t)strlen(bad), NULL, 0, 1, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN,
                                          1);
    CHECK(fh > 0);
    int64_t finfo[11];
    char names[5 * PION_FFMPEG_NAME_CAP];
    int32_t rc = 0;
    int saw_err = 0;
    while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) != 0) {
        if (rc < 0) {
            saw_err = 1;
            int64_t pkts = 0, frms = 0;
            EQ(pion_ffmpeg_inspect_counts(fh, &pkts, &frms), 0);
            CHECK(pkts >= 10); // pinpoints the packet where decoding failed
            break;
        }
    }
    EQ(saw_err, 1);
    EQ(pion_ffmpeg_inspect_close(fh), 0);
    free(buf);

    // 2. Truncated MKV (50% cut) must fail with an error (never silent EOF) and report packets_read > 0.
    char skew[512], trunc_mkv[512], empty_f[512];
    at(skew, "insp_skew_corrupt.mkv");
    at(trunc_mkv, "insp_trunc.mkv");
    at(empty_f, "insp_empty.mp4");
    make_inspect_skew_mkv(skew);
    FILE *em = fopen(empty_f, "wb");
    CHECK(em != NULL);
    fclose(em);
    CHECK(pion_ffmpeg_inspect_open(empty_f, (int64_t)strlen(empty_f), NULL, 0, 0, -1, PION_FFMPEG_UNKNOWN,
                                   PION_FFMPEG_UNKNOWN, 0) < 0);

    FILE *sf = fopen(skew, "rb");
    CHECK(sf != NULL);
    fseek(sf, 0, SEEK_END);
    long ssz = ftell(sf);
    CHECK(ssz > 1024);
    fseek(sf, 0, SEEK_SET);
    uint8_t *sbuf = malloc((size_t)(ssz / 2));
    CHECK(sbuf != NULL && (long)fread(sbuf, 1, (size_t)(ssz / 2), sf) == ssz / 2);
    fclose(sf);
    FILE *tf = fopen(trunc_mkv, "wb");
    CHECK(tf != NULL && (long)fwrite(sbuf, 1, (size_t)(ssz / 2), tf) == ssz / 2);
    fclose(tf);
    free(sbuf);

    ph = pion_ffmpeg_inspect_open(trunc_mkv, (int64_t)strlen(trunc_mkv), NULL, 0, 0, -1, PION_FFMPEG_UNKNOWN,
                                  PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {}
    CHECK(rc < 0);
    int64_t tpkts = 0, tfrms = 0;
    EQ(pion_ffmpeg_inspect_counts(ph, &tpkts, &tfrms), 0);
    CHECK(tpkts > 0 && tpkts < 963);
    EQ(pion_ffmpeg_inspect_close(ph), 0);
    remove(trunc_mkv);
    remove(empty_f);

    // 3. Two simultaneous readers + close one + reuse slot + error-then-retry.
    int64_t h1 = pion_ffmpeg_inspect_open(src, (int64_t)strlen(src), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, 400000, 0);
    int64_t h2 = pion_ffmpeg_inspect_open(src, (int64_t)strlen(src), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0);
    CHECK(h1 > 0 && h2 > 0 && h1 != h2);
    EQ(pion_ffmpeg_inspect_next_packet(h1, pinfo), 1);
    EQ(pion_ffmpeg_inspect_next_packet(h2, pinfo), 1);
    EQ(pion_ffmpeg_inspect_close(h1), 0);
    int64_t h3 = pion_ffmpeg_inspect_open(src, (int64_t)strlen(src), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, 400000, 0);
    CHECK(h3 > 0 && h3 != h1);
    EQ(pion_ffmpeg_inspect_next_packet(h1, pinfo), PION_FFMPEG_E_BAD_HANDLE);
    int c2 = 1, c3 = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet(h2, pinfo)) == 1) {
        c2++;
    }
    EQ(rc, 0);
    EQ(c2, 36);
    while ((rc = pion_ffmpeg_inspect_next_packet(h3, pinfo)) == 1) {
        c3++;
    }
    EQ(rc, 0);
    EQ(c3, 10);
    EQ(pion_ffmpeg_inspect_close(h2), 0);
    EQ(pion_ffmpeg_inspect_close(h3), 0);

    // 4. 1-hour file (90,000 packets at 40ms each = 3600s) must stream with flat memory, which only the plain build counts.
    const int packets = has_all(PLAIN) ? 90000 : 3000;
    AVFormatContext *oc = NULL;
    CHECK(avformat_alloc_output_context2(&oc, NULL, "matroska", long_path) >= 0);
    AVStream *st = avformat_new_stream(oc, NULL);
    CHECK(st != NULL);
    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id = AV_CODEC_ID_MPEG4;
    st->codecpar->width = 64;
    st->codecpar->height = 48;
    st->time_base = (AVRational){1, 1000};
    CHECK(avio_open(&oc->pb, long_path, AVIO_FLAG_WRITE) >= 0);
    CHECK(avformat_write_header(oc, NULL) >= 0);
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    uint8_t tiny[24] = {0, 0, 1, 0xb6, 1, 2, 3, 4};
    for (int i = 0; i < packets; i++) {
        CHECK(av_new_packet(pkt, sizeof(tiny)) == 0);
        memcpy(pkt->data, tiny, sizeof(tiny));
        pkt->stream_index = 0;
        pkt->pts = pkt->dts = (int64_t)i * 40;
        pkt->duration = 40;
        pkt->flags = (i % 250 == 0) ? AV_PKT_FLAG_KEY : 0;
        CHECK(av_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(oc) >= 0);
    av_packet_free(&pkt);
    avio_closep(&oc->pb);
    avformat_free_context(oc);

    int64_t before = memory_used();
    ph = pion_ffmpeg_inspect_open(long_path, (int64_t)strlen(long_path), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    int64_t count = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        count++;
    }
    EQ(rc, 0);
    EQ(count, packets);
    CHECK(memory_used() - before < ((int64_t)16 << 20));
    EQ(pion_ffmpeg_inspect_close(ph), 0);
}

// In a stream without a packet there is no place to go to, so the input is opened once more: its bytes stay the same ones.
static void test_inspect_again(void) {
    char path[512];
    AVFormatContext *oc = NULL;
    CHECK(avformat_alloc_output_context2(&oc, NULL, "matroska", at(path, "insp_again.mkv")) >= 0);
    AVStream *pictures = avformat_new_stream(oc, NULL), *sound = avformat_new_stream(oc, NULL);
    AVPacket *pkt = av_packet_alloc();
    CHECK(pictures != NULL && sound != NULL && pkt != NULL);
    pictures->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    pictures->codecpar->codec_id = AV_CODEC_ID_MPEG4;
    pictures->codecpar->width = 64;
    pictures->codecpar->height = 48;
    sound->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    sound->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    sound->codecpar->sample_rate = 8000;
    av_channel_layout_default(&sound->codecpar->ch_layout, 1);
    CHECK(avio_open(&oc->pb, path, AVIO_FLAG_WRITE) >= 0);
    CHECK(avformat_write_header(oc, NULL) >= 0);
    static const uint8_t tiny[8] = {0, 0, 1, 0xb6, 1, 2, 3, 4};
    for (int i = 0; i < 10; i++) {
        CHECK(av_new_packet(pkt, sizeof(tiny)) == 0);
        memcpy(pkt->data, tiny, sizeof(tiny));
        pkt->pts = pkt->dts = i * 40;
        pkt->flags = AV_PKT_FLAG_KEY;
        CHECK(av_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(oc) >= 0);
    av_packet_free(&pkt);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    for (int i = 0; i < 4; i++) {
        int64_t len = 0, info[11];
        uint8_t *data = i < 2 ? NULL : slurp(path, &len);
        char names[5 * PION_FFMPEG_NAME_CAP];
        int64_t h = pion_ffmpeg_inspect_open(data == NULL ? path : NULL, data == NULL ? (int64_t)strlen(path) : 0, data, len,
                                             i % 2, 1, 200000, PION_FFMPEG_UNKNOWN, 0);
        free(data);
        CHECK(h > 0);
        EQ(i % 2 == 0 ? pion_ffmpeg_inspect_next_packet(h, info) : pion_ffmpeg_inspect_next_frame(h, info, names), 0);
        EQ(pion_ffmpeg_inspect_close(h), 0);
    }
}

static void *race_inspect(void *arg) {
    int64_t h = *(int64_t *)arg;
    for (int i = 0; i < 10000; i++) {
        int64_t info[11];
        char names[5 * PION_FFMPEG_NAME_CAP];
        int32_t rc = pion_ffmpeg_inspect_next_frame(h, info, names);
        if (rc == PION_FFMPEG_E_BAD_HANDLE) {
            return NULL;
        }
        CHECK(rc >= 0);
        if (rc == 0) {
            return NULL;
        }
    }
    return NULL;
}

static void test_inspect_race(void) {
    char mp4[512];
    at(mp4, "insp_b_race.mp4");
    make_inspect_b_mp4(mp4);
    for (int round = 0; round < 6; round++) {
        if (!has_try(round)) {
            continue;
        }
        int64_t h = pion_ffmpeg_inspect_open(mp4, (int64_t)strlen(mp4), NULL, 0, 1, -1, PION_FFMPEG_UNKNOWN,
                                             PION_FFMPEG_UNKNOWN, THREADS);
        CHECK(h > 0);
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            CHECK(pthread_create(&t[i], NULL, race_inspect, &h) == 0);
        }
        sleep_ms(round);
        EQ(pion_ffmpeg_inspect_close(h), 0);
        // Immediately reuse the freed slot while old threads are still racing on the stale handle.
        int64_t h2 = pion_ffmpeg_inspect_open(mp4, (int64_t)strlen(mp4), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, 400000, 0);
        CHECK(h2 > 0 && h2 != h);
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
        int64_t pinfo[8];
        int c = 0;
        int32_t rc;
        while ((rc = pion_ffmpeg_inspect_next_packet(h2, pinfo)) == 1) {
            c++;
        }
        EQ(rc, 0);
        EQ(c, 10);
        EQ(pion_ffmpeg_inspect_close(h2), 0);
    }
}

typedef struct atomic_pkt_arg {
    int64_t h;
    int count;
} atomic_pkt_arg_t;

static void *race_packet_data(void *arg) {
    atomic_pkt_arg_t *a = (atomic_pkt_arg_t *)arg;
    for (;;) {
        int64_t info[8];
        uint8_t *data = NULL, *side = NULL;
        int64_t side_n = 0;
        int32_t rc = pion_ffmpeg_inspect_next_packet_data(a->h, info, &data, &side, &side_n);
        if (rc == 0) {
            return NULL;
        }
        EQ(rc, 1);
        CHECK(info[5] >= 16 && data != NULL);
        int64_t embedded_pts = 0;
        memcpy(&embedded_pts, data, 8);
        EQ(embedded_pts, info[2]);
        pion_ffmpeg_free(data);
        pion_ffmpeg_free(side);
        a->count++;
    }
}

static void test_inspect_regressions_and_data(void) {
    // 1. Unknown-size (live) MKV must succeed without false truncation error.
    char live_mkv[512], fast_mp4[512], cut_mp4[512], pcm_avi[512], trunc_wav[512], raw_h264[512], far_mkv[512];
    at(live_mkv, "insp_live.mkv");
    at(fast_mp4, "insp_fast.mp4");
    at(cut_mp4, "insp_cut.mp4");
    at(pcm_avi, "insp_pcm.avi");
    at(trunc_wav, "insp_twav.wav");
    at(raw_h264, "insp_raw.mjpeg");
    at(far_mkv, "insp_far.mkv");

    {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "matroska", live_mkv) >= 0);
        AVStream *st = avformat_new_stream(oc, NULL);
        CHECK(st != NULL);
        st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        st->codecpar->codec_id = AV_CODEC_ID_MPEG4;
        st->codecpar->width = 64;
        st->codecpar->height = 48;
        st->time_base = (AVRational){1, 1000};
        CHECK(avio_open(&oc->pb, live_mkv, AVIO_FLAG_WRITE) >= 0);
        AVDictionary *opts = NULL;
        av_dict_set(&opts, "live", "1", 0);
        CHECK(avformat_write_header(oc, &opts) >= 0);
        av_dict_free(&opts);
        AVPacket *pkt = av_packet_alloc();
        CHECK(pkt != NULL);
        for (int i = 0; i < 40; i++) {
            CHECK(av_new_packet(pkt, 24) == 0);
            int64_t pts_us = (int64_t)i * 40000;
            memset(pkt->data, 0, 24);
            memcpy(pkt->data, &pts_us, 8);
            pkt->stream_index = 0;
            pkt->pts = pkt->dts = (int64_t)i * 40;
            pkt->duration = 40;
            pkt->flags = (i % 10 == 0) ? AV_PKT_FLAG_KEY : 0;
            CHECK(av_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
    }
    int64_t pinfo[8];
    int32_t rc;
    int64_t ph = pion_ffmpeg_inspect_open(live_mkv, (int64_t)strlen(live_mkv), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN,
                                          PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    // Two threads calling next_packet_data concurrently on the same handle must each receive matching
    // metadata + payload from the same packet.
    atomic_pkt_arg_t a1 = {ph, 0}, a2 = {ph, 0};
    pthread_t th1, th2;
    CHECK(pthread_create(&th1, NULL, race_packet_data, &a1) == 0);
    CHECK(pthread_create(&th2, NULL, race_packet_data, &a2) == 0);
    pthread_join(th1, NULL);
    pthread_join(th2, NULL);
    EQ(a1.count + a2.count, 40);
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    // 2. Faststart MP4 cut at 60% must fail both without range and with start_us/end_us.
    char src[512];
    at(src, "insp_b_reg.mp4");
    make_inspect_b_mp4(src);
    int64_t rm = pion_ffmpeg_remux_open(fast_mp4, (int64_t)strlen(fast_mp4), "", 0,
                                        PION_FFMPEG_COPY_ALL,
                                        NULL, 0, 1);
    CHECK(rm > 0);
    int64_t act = 0;
    EQ(pion_ffmpeg_remux_add(rm, src, (int64_t)strlen(src), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, &act), 0);
    EQ(pion_ffmpeg_remux_start(rm), 0);
    int64_t prog[3];
    while ((rc = pion_ffmpeg_remux_step(rm, 500, prog)) == 1) {}
    EQ(rc, 0);
    EQ(pion_ffmpeg_remux_close(rm), 0);
    FILE *ff = fopen(fast_mp4, "rb");
    CHECK(ff != NULL);
    fseek(ff, 0, SEEK_END);
    long fsz = ftell(ff);
    fseek(ff, 0, SEEK_SET);
    long cut_sz = fsz * 6 / 10;
    uint8_t *cbuf = malloc((size_t)cut_sz);
    CHECK(cbuf != NULL && (long)fread(cbuf, 1, (size_t)cut_sz, ff) == cut_sz);
    fclose(ff);
    FILE *cf = fopen(cut_mp4, "wb");
    CHECK(cf != NULL && (long)fwrite(cbuf, 1, (size_t)cut_sz, cf) == cut_sz);
    fclose(cf);
    free(cbuf);

    int64_t ranges[3][2] = {{PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN}, {0, PION_FFMPEG_UNKNOWN}, {PION_FFMPEG_UNKNOWN, 99000000}};
    for (int i = 0; i < 3; i++) {
        ph = pion_ffmpeg_inspect_open(cut_mp4, (int64_t)strlen(cut_mp4), NULL, 0, 0, -1, ranges[i][0], ranges[i][1], 0);
        CHECK(ph > 0);
        while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {}
        EQ(rc, PION_FFMPEG_E_INPUT_CUT);
        EQ(pion_ffmpeg_inspect_close(ph), 0);
    }

    // 3. Valid AVI with PCM audio (nb_frames == sample count, not packet count) must succeed.
    {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "avi", pcm_avi) >= 0);
        AVStream *sa = avformat_new_stream(oc, NULL);
        CHECK(sa != NULL);
        sa->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        sa->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
        sa->codecpar->sample_rate = 8000;
        av_channel_layout_default(&sa->codecpar->ch_layout, 1);
        sa->codecpar->bits_per_coded_sample = 16;
        sa->codecpar->block_align = 2;
        sa->codecpar->bit_rate = 8000 * 16;
        sa->time_base = (AVRational){1, 8000};
        CHECK(avio_open(&oc->pb, pcm_avi, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVPacket *pkt = av_packet_alloc();
        CHECK(pkt != NULL);
        for (int i = 0; i < 10; i++) {
            CHECK(av_new_packet(pkt, 1600) == 0);
            memset(pkt->data, 0, 1600);
            pkt->stream_index = 0;
            pkt->pts = pkt->dts = (int64_t)i * 800;
            pkt->duration = 800;
            CHECK(av_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
    }
    ph = pion_ffmpeg_inspect_open(pcm_avi, (int64_t)strlen(pcm_avi), NULL, 0, 0, -1, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    int avi_pkts = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        avi_pkts++;
    }
    EQ(rc, 0);
    CHECK(avi_pkts >= 1);
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    // 4. Truncated WAV (odd trailing byte) produces AV_PKT_FLAG_CORRUPT packet.
    {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "wav", trunc_wav) >= 0);
        AVStream *sa = avformat_new_stream(oc, NULL);
        CHECK(sa != NULL);
        sa->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        sa->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
        sa->codecpar->sample_rate = 8000;
        av_channel_layout_default(&sa->codecpar->ch_layout, 1);
        sa->time_base = (AVRational){1, 8000};
        CHECK(avio_open(&oc->pb, trunc_wav, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVPacket *pkt = av_packet_alloc();
        CHECK(pkt != NULL);
        CHECK(av_new_packet(pkt, 4096) == 0);
        memset(pkt->data, 0, 4096);
        pkt->stream_index = 0;
        CHECK(av_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
        // Truncate by 1 byte so the final 16-bit PCM sample is incomplete -> AV_PKT_FLAG_CORRUPT.
        FILE *wf = fopen(trunc_wav, "rb");
        CHECK(wf != NULL);
        fseek(wf, 0, SEEK_END);
        long wsz = ftell(wf);
        fseek(wf, 0, SEEK_SET);
        uint8_t *wbuf = malloc((size_t)(wsz - 1));
        CHECK(wbuf != NULL && (long)fread(wbuf, 1, (size_t)(wsz - 1), wf) == wsz - 1);
        fclose(wf);
        wf = fopen(trunc_wav, "wb");
        CHECK(wf != NULL && (long)fwrite(wbuf, 1, (size_t)(wsz - 1), wf) == wsz - 1);
        fclose(wf);
        free(wbuf);
    }
    ph = pion_ffmpeg_inspect_open(trunc_wav, (int64_t)strlen(trunc_wav), NULL, 0, 0, -1, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    int saw_pkt_corrupt = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        if ((pinfo[7] & PION_FFMPEG_PKT_FLAG_CORRUPT) != 0) {
            saw_pkt_corrupt++;
        }
    }
    CHECK(saw_pkt_corrupt >= 1);
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    // 5. Raw undated bitstream (mjpeg elementary stream) with start_us/end_us returns E_BAD_ARG.
    if (av_guess_format("mjpeg", NULL, NULL) != NULL && av_find_input_format("mjpeg") != NULL &&
        avcodec_find_encoder(AV_CODEC_ID_MJPEG) != NULL) {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "mjpeg", raw_h264) >= 0);
        const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
        CHECK(enc != NULL);
        AVStream *sv = avformat_new_stream(oc, enc);
        AVCodecContext *c = avcodec_alloc_context3(enc);
        CHECK(sv != NULL && c != NULL);
        c->width = 64;
        c->height = 48;
        c->time_base = (AVRational){1, 25};
        c->pix_fmt = AV_PIX_FMT_YUV420P;
        c->color_range = AVCOL_RANGE_JPEG;
        c->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
        CHECK(avcodec_open2(c, enc, NULL) >= 0);
        CHECK(avcodec_parameters_from_context(sv->codecpar, c) >= 0);
        CHECK(avio_open(&oc->pb, raw_h264, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVFrame *f = av_frame_alloc();
        AVPacket *pkt = av_packet_alloc();
        f->format = c->pix_fmt;
        f->width = c->width;
        f->height = c->height;
        CHECK(av_frame_get_buffer(f, 0) >= 0);
        for (int i = 0; i < 5; i++) {
            CHECK(av_frame_make_writable(f) >= 0);
            memset(f->data[0], 64, (size_t)f->linesize[0] * (size_t)c->height);
            memset(f->data[1], 128, (size_t)f->linesize[1] * (size_t)(c->height / 2));
            memset(f->data[2], 128, (size_t)f->linesize[2] * (size_t)(c->height / 2));
            f->pts = i;
            CHECK(avcodec_send_frame(c, f) >= 0);
            while (avcodec_receive_packet(c, pkt) == 0) {
                CHECK(av_write_frame(oc, pkt) >= 0);
                av_packet_unref(pkt);
            }
        }
        CHECK(avcodec_send_frame(c, NULL) >= 0);
        while (avcodec_receive_packet(c, pkt) == 0) {
            CHECK(av_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        av_frame_free(&f);
        avcodec_free_context(&c);
        avio_closep(&oc->pb);
        avformat_free_context(oc);

        ph = pion_ffmpeg_inspect_open(raw_h264, (int64_t)strlen(raw_h264), NULL, 0, 0, 0, 100000, PION_FFMPEG_UNKNOWN, 0);
        CHECK(ph > 0);
        EQ(pion_ffmpeg_inspect_next_packet(ph, pinfo), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_inspect_close(ph), 0);
        int64_t fh = pion_ffmpeg_inspect_open(raw_h264, (int64_t)strlen(raw_h264), NULL, 0, 1, 0, 100000, PION_FFMPEG_UNKNOWN, 1);
        CHECK(fh > 0);
        int64_t finfo[11];
        char names[5 * PION_FFMPEG_NAME_CAP];
        EQ(pion_ffmpeg_inspect_next_frame(fh, finfo, names), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_inspect_close(fh), 0);
    } else {
        printf("skipped: raw mjpeg bitstream, not in this build\n");
    }

    // 6. Far timestamp (> 35 years) must be refused as AVERROR_INVALIDDATA.
    {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "matroska", far_mkv) >= 0);
        AVStream *st = avformat_new_stream(oc, NULL);
        CHECK(st != NULL);
        st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        st->codecpar->codec_id = AV_CODEC_ID_MPEG4;
        st->codecpar->width = 64;
        st->codecpar->height = 48;
        st->time_base = (AVRational){1, 1000};
        CHECK(avio_open(&oc->pb, far_mkv, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVPacket *pkt = av_packet_alloc();
        uint8_t tiny[8] = {0, 0, 1, 0xb6, 1, 2, 3, 4};
        CHECK(av_new_packet(pkt, 8) == 0);
        memcpy(pkt->data, tiny, 8);
        pkt->stream_index = 0;
        pkt->pts = pkt->dts = 0;
        pkt->flags = AV_PKT_FLAG_KEY;
        CHECK(av_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);
        CHECK(av_new_packet(pkt, 8) == 0);
        memcpy(pkt->data, tiny, 8);
        pkt->stream_index = 0;
        pkt->pts = pkt->dts = INT64_C(2000000000000000); // > FAR_US (2^60 us) in ms
        CHECK(av_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
    }
    ph = pion_ffmpeg_inspect_open(far_mkv, (int64_t)strlen(far_mkv), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0);
    if (ph > 0) {
        while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {}
        EQ(rc, AVERROR_INVALIDDATA);
        EQ(pion_ffmpeg_inspect_close(ph), 0);
    }

    // 7. Review-2 fixes & mutation guards:
    //    (a) Valid MP4 with trailing bytes must not be flagged as INPUT_CUT.
    char trail_mp4[512], badkey_mp4[512], shortv_flv[512], seek_ts[512], leadbad_ts[512], allbad_ts[512],
        neg_mkv[512], chap_mp4[512], late_flv[512], sd_mkv[512];
    at(trail_mp4, "insp_trail.mp4");
    at(badkey_mp4, "insp_badkey.mp4");
    at(shortv_flv, "insp_shortv.flv");
    at(seek_ts, "insp_seek.ts");
    at(leadbad_ts, "insp_leadbad.ts");
    at(allbad_ts, "insp_allbad.ts");
    at(neg_mkv, "insp_neg.mkv");
    at(chap_mp4, "insp_chap.mp4");
    at(late_flv, "insp_late.flv");
    at(sd_mkv, "insp_sd.mkv");

    {
        FILE *in_f = fopen(fast_mp4, "rb");
        CHECK(in_f != NULL);
        fseek(in_f, 0, SEEK_END);
        long sz = ftell(in_f);
        fseek(in_f, 0, SEEK_SET);
        uint8_t *buf = malloc((size_t)sz);
        CHECK(buf != NULL && (long)fread(buf, 1, (size_t)sz, in_f) == sz);
        fclose(in_f);
        FILE *out_f = fopen(trail_mp4, "wb");
        static const char tag[] = "Uploaded by tool v1.2, build 77\n";
        CHECK(out_f != NULL && (long)fwrite(buf, 1, (size_t)sz, out_f) == sz &&
              fwrite(tag, 1, sizeof(tag) - 1, out_f) == sizeof(tag) - 1);
        fclose(out_f);
        free(buf);
    }
    ph = pion_ffmpeg_inspect_open(trail_mp4, (int64_t)strlen(trail_mp4), NULL, 0, 0, -1, PION_FFMPEG_UNKNOWN,
                                  PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    int trail_pkts = 0;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        trail_pkts++;
    }
    EQ(rc, 0);
    CHECK(trail_pkts > 20);
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    //    (b) Damaged first keyframe (zeroed packet 0) must fail at both threads=1 and threads=4,
    //        never silently drop the first GOP.
    {
        int64_t pos0 = -1, sz0 = 0;
        ph = pion_ffmpeg_inspect_open(src, (int64_t)strlen(src), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN,
                                      PION_FFMPEG_UNKNOWN, 0);
        CHECK(ph > 0);
        EQ(pion_ffmpeg_inspect_next_packet(ph, pinfo), 1);
        pos0 = pinfo[6];
        sz0 = pinfo[5];
        EQ(pion_ffmpeg_inspect_close(ph), 0);
        CHECK(pos0 >= 0 && sz0 > 8);
        FILE *in_f = fopen(src, "rb");
        CHECK(in_f != NULL);
        fseek(in_f, 0, SEEK_END);
        long sz = ftell(in_f);
        fseek(in_f, 0, SEEK_SET);
        uint8_t *buf = malloc((size_t)sz);
        CHECK(buf != NULL && (long)fread(buf, 1, (size_t)sz, in_f) == sz);
        fclose(in_f);
        CHECK(pos0 + sz0 <= sz);
        memset(buf + pos0, 0, (size_t)sz0);
        FILE *out_f = fopen(badkey_mp4, "wb");
        CHECK(out_f != NULL && (long)fwrite(buf, 1, (size_t)sz, out_f) == sz);
        fclose(out_f);
        free(buf);
    }
    for (int ti = 0; ti < 2; ti++) {
        int th = ti == 0 ? 1 : THREADS;
        int64_t fh = pion_ffmpeg_inspect_open(badkey_mp4, (int64_t)strlen(badkey_mp4), NULL, 0, 1, 0,
                                              PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, th);
        CHECK(fh > 0);
        int64_t finfo[11];
        char names[5 * PION_FFMPEG_NAME_CAP];
        while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {}
        CHECK(rc < 0);
        EQ(pion_ffmpeg_inspect_close(fh), 0);
    }

    //    (c) FLV with 2s video + 5s audio: PacketReader on audio-only with start+end must find packets.
    if (av_guess_format("flv", NULL, NULL) != NULL && avcodec_find_encoder(AV_CODEC_ID_FLV1) != NULL &&
        avcodec_find_encoder(AV_CODEC_ID_AAC) != NULL) {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "flv", shortv_flv) >= 0);
        const AVCodec *ve = avcodec_find_encoder(AV_CODEC_ID_FLV1);
        const AVCodec *ae = avcodec_find_encoder(AV_CODEC_ID_AAC);
        AVStream *sv = avformat_new_stream(oc, ve);
        AVStream *sa = avformat_new_stream(oc, ae);
        AVCodecContext *vc = avcodec_alloc_context3(ve);
        AVCodecContext *ac = avcodec_alloc_context3(ae);
        CHECK(sv != NULL && sa != NULL && vc != NULL && ac != NULL);
        vc->width = 64;
        vc->height = 48;
        vc->time_base = (AVRational){1, 25};
        vc->pix_fmt = AV_PIX_FMT_YUV420P;
        vc->gop_size = 25;
        vc->bit_rate = 100000;
        ac->sample_rate = 44100;
        av_channel_layout_default(&ac->ch_layout, 1);
        ac->sample_fmt = AV_SAMPLE_FMT_FLTP;
        ac->time_base = (AVRational){1, 44100};
        ac->bit_rate = 64000;
        ac->cutoff = 4000;
        if (oc->oformat->flags & AVFMT_GLOBALHEADER) {
            vc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            ac->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }
        CHECK(av_opt_set(ac->priv_data, "aac_coder", "fast", 0) == 0 && av_opt_set_int(ac->priv_data, "aac_pns", 0, 0) == 0);
        CHECK(avcodec_open2(vc, ve, NULL) >= 0 && avcodec_open2(ac, ae, NULL) >= 0);
        CHECK(avcodec_parameters_from_context(sv->codecpar, vc) >= 0);
        CHECK(avcodec_parameters_from_context(sa->codecpar, ac) >= 0);
        sv->time_base = vc->time_base;
        sa->time_base = ac->time_base;
        CHECK(avio_open(&oc->pb, shortv_flv, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVFrame *vf = av_frame_alloc();
        AVFrame *af = av_frame_alloc();
        AVPacket *pkt = av_packet_alloc();
        vf->format = vc->pix_fmt;
        vf->width = vc->width;
        vf->height = vc->height;
        CHECK(av_frame_get_buffer(vf, 0) >= 0);
        af->format = ac->sample_fmt;
        af->nb_samples = ac->frame_size > 0 ? ac->frame_size : 1024;
        CHECK(av_channel_layout_copy(&af->ch_layout, &ac->ch_layout) >= 0);
        CHECK(av_frame_get_buffer(af, 0) >= 0);
        // Interleave 2s video + 10s non-silent audio (so packets have real size and binary seek
        // past 2s fails on stream 0 unless unselected streams are discarded during seek).
        int v_idx = 0;
        int64_t a_pts = 0;
        while (v_idx < 50 || a_pts < 10 * 44100) {
            if (v_idx < 50 && (int64_t)v_idx * 44100 <= a_pts * 25) {
                CHECK(av_frame_make_writable(vf) >= 0);
                memset(vf->data[0], 80 + (v_idx * 3) % 120, (size_t)vf->linesize[0] * (size_t)vc->height);
                memset(vf->data[1], 128, (size_t)vf->linesize[1] * (size_t)(vc->height / 2));
                memset(vf->data[2], 128, (size_t)vf->linesize[2] * (size_t)(vc->height / 2));
                vf->pts = v_idx++;
                CHECK(avcodec_send_frame(vc, vf) >= 0);
                while (avcodec_receive_packet(vc, pkt) == 0) {
                    av_packet_rescale_ts(pkt, vc->time_base, sv->time_base);
                    pkt->stream_index = sv->index;
                    CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                    av_packet_unref(pkt);
                }
                if (v_idx == 50) {
                    CHECK(avcodec_send_frame(vc, NULL) >= 0);
                    while (avcodec_receive_packet(vc, pkt) == 0) {
                        av_packet_rescale_ts(pkt, vc->time_base, sv->time_base);
                        pkt->stream_index = sv->index;
                        CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                        av_packet_unref(pkt);
                    }
                }
            } else {
                CHECK(av_frame_make_writable(af) >= 0);
                float *samples = (float *)af->data[0];
                for (int s = 0; s < af->nb_samples; s++) {
                    samples[s] = ((a_pts + s) % 100) < 50 ? 0.5f : -0.5f;
                }
                af->pts = a_pts;
                a_pts += af->nb_samples;
                CHECK(avcodec_send_frame(ac, af) >= 0);
                while (avcodec_receive_packet(ac, pkt) == 0) {
                    av_packet_rescale_ts(pkt, ac->time_base, sa->time_base);
                    pkt->stream_index = sa->index;
                    CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                    av_packet_unref(pkt);
                }
            }
        }
        CHECK(avcodec_send_frame(ac, NULL) >= 0);
        while (avcodec_receive_packet(ac, pkt) == 0) {
            av_packet_rescale_ts(pkt, ac->time_base, sa->time_base);
            pkt->stream_index = sa->index;
            CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        av_frame_free(&vf);
        av_frame_free(&af);
        avcodec_free_context(&vc);
        avcodec_free_context(&ac);
        avio_closep(&oc->pb);
        avformat_free_context(oc);

        int flv_a_si = -1;
        {
            AVFormatContext *ic = NULL;
            CHECK(avformat_open_input(&ic, shortv_flv, NULL, NULL) >= 0);
            CHECK(avformat_find_stream_info(ic, NULL) >= 0);
            for (unsigned i = 0; i < ic->nb_streams; i++) {
                if (ic->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                    flv_a_si = (int)i;
                    break;
                }
            }
            avformat_close_input(&ic);
        }
        CHECK(flv_a_si >= 0);
        ph = pion_ffmpeg_inspect_open(shortv_flv, (int64_t)strlen(shortv_flv), NULL, 0, 0, flv_a_si, 7000000, 8000000, 0);
        CHECK(ph > 0);
        int flv_ap = 0;
        while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
            EQ(pinfo[0], flv_a_si);
            flv_ap++;
        }
        EQ(rc, 0);
        CHECK(flv_ap >= 20);
        EQ(pion_ffmpeg_inspect_close(ph), 0);
    }

    //    (d) MPEG-TS seek: PacketReader starts on a keyframe (`need_key_stream`) and FrameReader
    //        lands accurately (`go_to` vs `demux_seek`).
    if (av_guess_format("mpegts", NULL, NULL) != NULL && avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO) != NULL) {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "mpegts", seek_ts) >= 0);
        const AVCodec *ve = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
        AVStream *sv = avformat_new_stream(oc, ve);
        AVCodecContext *vc = avcodec_alloc_context3(ve);
        CHECK(sv != NULL && vc != NULL);
        vc->width = 64;
        vc->height = 48;
        vc->time_base = (AVRational){1, 25};
        vc->pix_fmt = AV_PIX_FMT_YUV420P;
        vc->gop_size = 50;
        vc->max_b_frames = 0;
        vc->bit_rate = 200000;
        CHECK(avcodec_open2(vc, ve, NULL) >= 0);
        CHECK(avcodec_parameters_from_context(sv->codecpar, vc) >= 0);
        sv->time_base = vc->time_base;
        CHECK(avio_open(&oc->pb, seek_ts, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVFrame *vf = av_frame_alloc();
        AVPacket *pkt = av_packet_alloc();
        vf->format = vc->pix_fmt;
        vf->width = vc->width;
        vf->height = vc->height;
        CHECK(av_frame_get_buffer(vf, 0) >= 0);
        for (int i = 0; i < 150; i++) { // 6s (keyframes at 0s, 2s, 4s)
            CHECK(av_frame_make_writable(vf) >= 0);
            memset(vf->data[0], 50 + (i * 2) % 180, (size_t)vf->linesize[0] * (size_t)vc->height);
            memset(vf->data[1], 128, (size_t)vf->linesize[1] * (size_t)(vc->height / 2));
            memset(vf->data[2], 128, (size_t)vf->linesize[2] * (size_t)(vc->height / 2));
            vf->pts = i;
            CHECK(avcodec_send_frame(vc, vf) >= 0);
            while (avcodec_receive_packet(vc, pkt) == 0) {
                av_packet_rescale_ts(pkt, vc->time_base, sv->time_base);
                pkt->stream_index = 0;
                CHECK(av_write_frame(oc, pkt) >= 0);
                av_packet_unref(pkt);
            }
        }
        CHECK(avcodec_send_frame(vc, NULL) >= 0);
        while (avcodec_receive_packet(vc, pkt) == 0) {
            av_packet_rescale_ts(pkt, vc->time_base, sv->time_base);
            pkt->stream_index = 0;
            CHECK(av_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        av_frame_free(&vf);
        avcodec_free_context(&vc);
        avio_closep(&oc->pb);
        avformat_free_context(oc);

        ph = pion_ffmpeg_inspect_open(seek_ts, (int64_t)strlen(seek_ts), NULL, 0, 0, 0, 2600000, PION_FFMPEG_UNKNOWN, 0);
        CHECK(ph > 0);
        EQ(pion_ffmpeg_inspect_next_packet(ph, pinfo), 1);
        CHECK((pinfo[7] & PION_FFMPEG_PKT_FLAG_KEY) != 0);
        CHECK(pinfo[2] <= 2600000);
        EQ(pion_ffmpeg_inspect_close(ph), 0);

        // Also check all-stream PacketReader seek on muxed MP4 (`insp_b.mp4`): the first emitted
        // packet must be the video keyframe (`need_key_stream`), never an earlier audio packet.
        ph = pion_ffmpeg_inspect_open(src, (int64_t)strlen(src), NULL, 0, 0, -1, 1200000, PION_FFMPEG_UNKNOWN, 0);
        CHECK(ph > 0);
        EQ(pion_ffmpeg_inspect_next_packet(ph, pinfo), 1);
        EQ(pinfo[0], 0);
        CHECK((pinfo[7] & PION_FFMPEG_PKT_FLAG_KEY) != 0);
        EQ(pion_ffmpeg_inspect_close(ph), 0);

        int64_t fh = pion_ffmpeg_inspect_open(seek_ts, (int64_t)strlen(seek_ts), NULL, 0, 1, 0, 2600000,
                                              PION_FFMPEG_UNKNOWN, 1);
        CHECK(fh > 0);
        int64_t finfo[11];
        char names[5 * PION_FFMPEG_NAME_CAP];
        EQ(pion_ffmpeg_inspect_next_frame(fh, finfo, names), 1);
        CHECK(finfo[2] >= 2600000 && finfo[2] <= 2660000);
        EQ(pion_ffmpeg_inspect_close(fh), 0);
    }

    //    (e) Leading corrupt non-key packets before the first keyframe in MPEG-TS are skipped
    //        cleanly, while a stream whose packets ALL fail before any frame reports `first_err`.
    if (av_guess_format("mpegts", NULL, NULL) != NULL && avcodec_find_encoder(AV_CODEC_ID_MPEG4) != NULL) {
        AVFormatContext *oc1 = NULL, *oc2 = NULL;
        const AVCodec *ve = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
        CHECK(ve != NULL);
        AVCodecContext *vc = avcodec_alloc_context3(ve);
        vc->width = 64;
        vc->height = 48;
        vc->time_base = (AVRational){1, 25};
        vc->pix_fmt = AV_PIX_FMT_YUV420P;
        vc->gop_size = 25;
        vc->max_b_frames = 0;
        CHECK(avcodec_open2(vc, ve, NULL) >= 0);

        CHECK(avformat_alloc_output_context2(&oc1, NULL, "mpegts", leadbad_ts) >= 0);
        AVStream *s1 = avformat_new_stream(oc1, NULL);
        CHECK(avcodec_parameters_from_context(s1->codecpar, vc) >= 0);
        s1->time_base = (AVRational){1, 90000};
        CHECK(avio_open(&oc1->pb, leadbad_ts, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc1, NULL) >= 0);

        CHECK(avformat_alloc_output_context2(&oc2, NULL, "mpegts", allbad_ts) >= 0);
        AVStream *s2 = avformat_new_stream(oc2, NULL);
        CHECK(avcodec_parameters_from_context(s2->codecpar, vc) >= 0);
        s2->time_base = (AVRational){1, 90000};
        CHECK(avio_open(&oc2->pb, allbad_ts, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc2, NULL) >= 0);

        AVPacket *pkt = av_packet_alloc();
        for (int i = 0; i < 2; i++) {
            CHECK(av_new_packet(pkt, 32) == 0);
            memset(pkt->data, 0xFF, 32);
            pkt->stream_index = 0;
            pkt->pts = pkt->dts = (int64_t)i * 3600;
            pkt->flags = 0; // non-key garbage
            CHECK(av_write_frame(oc1, pkt) >= 0);
            av_packet_unref(pkt);
        }
        for (int i = 0; i < 12; i++) {
            CHECK(av_new_packet(pkt, 188) == 0);
            memset(pkt->data, 0xFF, 188);
            pkt->stream_index = 0;
            pkt->pts = pkt->dts = (int64_t)i * 3600;
            pkt->flags = 0;
            CHECK(av_write_frame(oc2, pkt) >= 0);
            av_packet_unref(pkt);
        }
        AVFrame *vf = av_frame_alloc();
        vf->format = vc->pix_fmt;
        vf->width = vc->width;
        vf->height = vc->height;
        CHECK(av_frame_get_buffer(vf, 0) >= 0);
        for (int i = 0; i < 10; i++) {
            CHECK(av_frame_make_writable(vf) >= 0);
            memset(vf->data[0], 60 + i * 10, (size_t)vf->linesize[0] * (size_t)vc->height);
            memset(vf->data[1], 128, (size_t)vf->linesize[1] * (size_t)(vc->height / 2));
            memset(vf->data[2], 128, (size_t)vf->linesize[2] * (size_t)(vc->height / 2));
            vf->pts = i;
            CHECK(avcodec_send_frame(vc, vf) >= 0);
            while (avcodec_receive_packet(vc, pkt) == 0) {
                pkt->pts = pkt->dts = (int64_t)(i + 2) * 3600;
                pkt->stream_index = 0;
                CHECK(av_write_frame(oc1, pkt) >= 0);
                av_packet_unref(pkt);
            }
        }
        CHECK(av_write_trailer(oc1) >= 0);
        CHECK(av_write_trailer(oc2) >= 0);
        av_frame_free(&vf);
        av_packet_free(&pkt);
        avcodec_free_context(&vc);
        avio_closep(&oc1->pb);
        avio_closep(&oc2->pb);
        avformat_free_context(oc1);
        avformat_free_context(oc2);

        int64_t fh = pion_ffmpeg_inspect_open(leadbad_ts, (int64_t)strlen(leadbad_ts), NULL, 0, 1, 0,
                                              PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
        CHECK(fh > 0);
        int64_t finfo[11];
        char names[5 * PION_FFMPEG_NAME_CAP];
        int good_frames = 0;
        while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
            good_frames++;
        }
        EQ(rc, 0);
        EQ(good_frames, 10);
        EQ(pion_ffmpeg_inspect_close(fh), 0);

        fh = pion_ffmpeg_inspect_open(allbad_ts, (int64_t)strlen(allbad_ts), NULL, 0, 1, 0,
                                      PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
        CHECK(fh > 0);
        while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {}
        CHECK(rc < 0);
        EQ(pion_ffmpeg_inspect_close(fh), 0);
    }

    //    (f) Negative-timestamp MKV with start_us <= |start_time| must not seek forward past start_us.
    {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "matroska", neg_mkv) >= 0);
        oc->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED;
        const AVCodec *ve = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
        CHECK(ve != NULL);
        AVStream *sv = avformat_new_stream(oc, ve);
        AVCodecContext *vc = avcodec_alloc_context3(ve);
        vc->width = 64;
        vc->height = 48;
        vc->time_base = (AVRational){1, 25};
        vc->pix_fmt = AV_PIX_FMT_YUV420P;
        vc->gop_size = 25;
        vc->max_b_frames = 0;
        CHECK(avcodec_open2(vc, ve, NULL) >= 0);
        CHECK(avcodec_parameters_from_context(sv->codecpar, vc) >= 0);
        sv->time_base = (AVRational){1, 1000};
        CHECK(avio_open(&oc->pb, neg_mkv, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVFrame *vf = av_frame_alloc();
        AVPacket *pkt = av_packet_alloc();
        vf->format = vc->pix_fmt;
        vf->width = vc->width;
        vf->height = vc->height;
        CHECK(av_frame_get_buffer(vf, 0) >= 0);
        for (int i = 0; i < 50; i++) {
            CHECK(av_frame_make_writable(vf) >= 0);
            memset(vf->data[0], 60 + (i * 3) % 150, (size_t)vf->linesize[0] * (size_t)vc->height);
            memset(vf->data[1], 128, (size_t)vf->linesize[1] * (size_t)(vc->height / 2));
            memset(vf->data[2], 128, (size_t)vf->linesize[2] * (size_t)(vc->height / 2));
            vf->pts = i;
            CHECK(avcodec_send_frame(vc, vf) >= 0);
            while (avcodec_receive_packet(vc, pkt) == 0) {
                pkt->pts = pkt->dts = -1000 + pkt->pts * 40; // -1000ms .. +960ms
                pkt->duration = 40;
                pkt->stream_index = 0;
                CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                av_packet_unref(pkt);
            }
        }
        CHECK(avcodec_send_frame(vc, NULL) >= 0);
        while (avcodec_receive_packet(vc, pkt) == 0) {
            pkt->pts = pkt->dts = -1000 + pkt->pts * 40;
            pkt->duration = 40;
            pkt->stream_index = 0;
            CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(oc) >= 0);
        av_frame_free(&vf);
        av_packet_free(&pkt);
        avcodec_free_context(&vc);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
    }
    ph = pion_ffmpeg_inspect_open(neg_mkv, (int64_t)strlen(neg_mkv), NULL, 0, 0, 0, 350000, PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    {
        int64_t neg_clk = 0;
        EQ(pion_ffmpeg_inspect_clock(ph, &neg_clk), 0);
        CHECK(neg_clk < 0);
    }
    int neg_cnt = 0;
    int64_t neg_first = PION_FFMPEG_UNKNOWN;
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        if (neg_first == PION_FFMPEG_UNKNOWN) {
            neg_first = pinfo[2];
        }
        neg_cnt++;
    }
    EQ(rc, 0);
    CHECK(neg_first <= 350000);
    CHECK(neg_cnt >= 45);
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    //    (g) MOV with chapters: FFmpeg's AVDISCARD_ALL chapter track must remain discarded when reading all streams.
    {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "mov", chap_mp4) >= 0);
        const AVCodec *ve = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
        AVStream *sv = avformat_new_stream(oc, ve);
        AVCodecContext *vc = avcodec_alloc_context3(ve);
        vc->width = 64;
        vc->height = 48;
        vc->time_base = (AVRational){1, 10};
        vc->pix_fmt = AV_PIX_FMT_YUV420P;
        vc->gop_size = 10;
        vc->max_b_frames = 0;
        vc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        CHECK(avcodec_open2(vc, ve, NULL) >= 0);
        CHECK(avcodec_parameters_from_context(sv->codecpar, vc) >= 0);
        sv->time_base = vc->time_base;
        oc->chapters = av_calloc(2, sizeof(*oc->chapters));
        oc->nb_chapters = 2;
        for (int c = 0; c < 2; c++) {
            AVChapter *ch = av_mallocz(sizeof(*ch));
            ch->id = c + 1;
            ch->time_base = (AVRational){1, 1000};
            ch->start = c == 0 ? 0 : 6000;
            ch->end = c == 0 ? 6000 : 7000;
            av_dict_set(&ch->metadata, "title", c == 0 ? "Part 1" : "Part 2", 0);
            oc->chapters[c] = ch;
        }
        CHECK(avio_open(&oc->pb, chap_mp4, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVFrame *vf = av_frame_alloc();
        AVPacket *pkt = av_packet_alloc();
        vf->format = vc->pix_fmt;
        vf->width = vc->width;
        vf->height = vc->height;
        CHECK(av_frame_get_buffer(vf, 0) >= 0);
        for (int i = 0; i < 70; i++) { // 7s so chapter 2 at 6s lies past find_stream_info's 5s probe
            CHECK(av_frame_make_writable(vf) >= 0);
            memset(vf->data[0], 100, (size_t)vf->linesize[0] * (size_t)vc->height);
            memset(vf->data[1], 128, (size_t)vf->linesize[1] * (size_t)(vc->height / 2));
            memset(vf->data[2], 128, (size_t)vf->linesize[2] * (size_t)(vc->height / 2));
            vf->pts = i;
            CHECK(avcodec_send_frame(vc, vf) >= 0);
            while (avcodec_receive_packet(vc, pkt) == 0) {
                av_packet_rescale_ts(pkt, vc->time_base, sv->time_base);
                pkt->stream_index = 0;
                CHECK(av_write_frame(oc, pkt) >= 0);
                av_packet_unref(pkt);
            }
        }
        CHECK(avcodec_send_frame(vc, NULL) >= 0);
        while (avcodec_receive_packet(vc, pkt) == 0) {
            av_packet_rescale_ts(pkt, vc->time_base, sv->time_base);
            pkt->stream_index = 0;
            CHECK(av_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        av_frame_free(&vf);
        avcodec_free_context(&vc);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
    }
    ph = pion_ffmpeg_inspect_open(chap_mp4, (int64_t)strlen(chap_mp4), NULL, 0, 0, -1, PION_FFMPEG_UNKNOWN,
                                  PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
        // Only video stream 0 packets should be emitted; chapter text track stays AVDISCARD_ALL.
        EQ(pinfo[0], 0);
    }
    EQ(rc, 0);
    EQ(pion_ffmpeg_inspect_close(ph), 0);
    {
        int64_t fh = pion_ffmpeg_inspect_open(chap_mp4, (int64_t)strlen(chap_mp4), NULL, 0, 1, -1, PION_FFMPEG_UNKNOWN,
                                              PION_FFMPEG_UNKNOWN, 1);
        CHECK(fh > 0);
        int64_t finfo[11];
        char names[5 * PION_FFMPEG_NAME_CAP];
        int ch_f = 0;
        while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
            EQ(finfo[0], 0);
            ch_f++;
        }
        EQ(rc, 0);
        CHECK(ch_f >= 20);
        EQ(pion_ffmpeg_inspect_close(fh), 0);
    }

    //    (h) Late-appearing stream in FLV (PCM audio starts at 6.0s, past 5s find_stream_info probe):
    //        FrameReader must lazily open a decoder and emit its audio frames.
    if (av_guess_format("flv", NULL, NULL) != NULL && avcodec_find_encoder(AV_CODEC_ID_FLV1) != NULL &&
        avcodec_find_encoder(AV_CODEC_ID_PCM_S16LE) != NULL) {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "flv", late_flv) >= 0);
        const AVCodec *ve = avcodec_find_encoder(AV_CODEC_ID_FLV1);
        const AVCodec *ae = avcodec_find_encoder(AV_CODEC_ID_PCM_S16LE);
        AVStream *sv = avformat_new_stream(oc, ve);
        AVStream *sa = avformat_new_stream(oc, ae);
        AVCodecContext *vc = avcodec_alloc_context3(ve);
        AVCodecContext *ac = avcodec_alloc_context3(ae);
        vc->width = 64;
        vc->height = 48;
        vc->time_base = (AVRational){1, 10};
        vc->pix_fmt = AV_PIX_FMT_YUV420P;
        vc->gop_size = 10;
        vc->bit_rate = 60000;
        ac->sample_rate = 11025;
        av_channel_layout_default(&ac->ch_layout, 1);
        ac->sample_fmt = AV_SAMPLE_FMT_S16;
        ac->time_base = (AVRational){1, 11025};
        if (oc->oformat->flags & AVFMT_GLOBALHEADER) {
            vc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }
        CHECK(avcodec_open2(vc, ve, NULL) >= 0 && avcodec_open2(ac, ae, NULL) >= 0);
        CHECK(avcodec_parameters_from_context(sv->codecpar, vc) >= 0);
        CHECK(avcodec_parameters_from_context(sa->codecpar, ac) >= 0);
        sv->time_base = vc->time_base;
        sa->time_base = ac->time_base;
        CHECK(avio_open(&oc->pb, late_flv, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVFrame *vf = av_frame_alloc();
        AVFrame *af = av_frame_alloc();
        AVPacket *pkt = av_packet_alloc();
        vf->format = vc->pix_fmt;
        vf->width = vc->width;
        vf->height = vc->height;
        CHECK(av_frame_get_buffer(vf, 0) >= 0);
        af->format = ac->sample_fmt;
        af->nb_samples = 512;
        CHECK(av_channel_layout_copy(&af->ch_layout, &ac->ch_layout) >= 0);
        CHECK(av_frame_get_buffer(af, 0) >= 0);
        for (int i = 0; i < 70; i++) { // 7s video at 10fps
            CHECK(av_frame_make_writable(vf) >= 0);
            memset(vf->data[0], 64, (size_t)vf->linesize[0] * (size_t)vc->height);
            memset(vf->data[1], 128, (size_t)vf->linesize[1] * (size_t)(vc->height / 2));
            memset(vf->data[2], 128, (size_t)vf->linesize[2] * (size_t)(vc->height / 2));
            vf->pts = i;
            CHECK(avcodec_send_frame(vc, vf) >= 0);
            while (avcodec_receive_packet(vc, pkt) == 0) {
                av_packet_rescale_ts(pkt, vc->time_base, sv->time_base);
                pkt->stream_index = sv->index;
                CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                av_packet_unref(pkt);
            }
        }
        CHECK(avcodec_send_frame(vc, NULL) >= 0);
        while (avcodec_receive_packet(vc, pkt) == 0) {
            av_packet_rescale_ts(pkt, vc->time_base, sv->time_base);
            pkt->stream_index = sv->index;
            CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
        int64_t a_pts = 6 * 11025; // audio begins at 6.0s
        for (int i = 0; i < 20; i++) {
            CHECK(av_frame_make_writable(af) >= 0);
            memset(af->data[0], 0, (size_t)af->linesize[0]);
            af->pts = a_pts;
            a_pts += af->nb_samples;
            CHECK(avcodec_send_frame(ac, af) >= 0);
            while (avcodec_receive_packet(ac, pkt) == 0) {
                av_packet_rescale_ts(pkt, ac->time_base, sa->time_base);
                pkt->stream_index = sa->index;
                CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                av_packet_unref(pkt);
            }
        }
        CHECK(avcodec_send_frame(ac, NULL) >= 0);
        while (avcodec_receive_packet(ac, pkt) == 0) {
            av_packet_rescale_ts(pkt, ac->time_base, sa->time_base);
            pkt->stream_index = sa->index;
            CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        av_frame_free(&vf);
        av_frame_free(&af);
        avcodec_free_context(&vc);
        avcodec_free_context(&ac);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
        // Clear FLV header's hasAudio flag (bit 2 of byte 4) so FFmpeg opens with nb_streams == 1
        // and only discovers the audio stream at 6.0s during av_read_frame (exercising dynamic growth).
        {
            FILE *fp = fopen(late_flv, "r+b");
            CHECK(fp != NULL);
            uint8_t flv_hdr[9];
            CHECK(fread(flv_hdr, 1, 9, fp) == 9);
            flv_hdr[4] &= (uint8_t)~0x04;
            CHECK(fseek(fp, 0, SEEK_SET) == 0);
            CHECK(fwrite(flv_hdr, 1, 9, fp) == 9);
            fclose(fp);
        }

        int64_t fh = pion_ffmpeg_inspect_open(late_flv, (int64_t)strlen(late_flv), NULL, 0, 1, -1,
                                              PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
        CHECK(fh > 0);
        int64_t finfo[11];
        char names[5 * PION_FFMPEG_NAME_CAP];
        int late_v = 0, late_a = 0;
        while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
            if (finfo[1] == PION_FFMPEG_KIND_VIDEO) {
                late_v++;
            } else if (finfo[1] == PION_FFMPEG_KIND_AUDIO) {
                late_a++;
            }
        }
        EQ(rc, 0);
        CHECK(late_v >= 60);
        CHECK(late_a >= 10);
        EQ(pion_ffmpeg_inspect_close(fh), 0);
    }

    //    (i) Packet side_data content (`pack_pkt_side_data`) verified non-empty on Matroska BlockAdditional.
    {
        AVFormatContext *oc = NULL;
        CHECK(avformat_alloc_output_context2(&oc, NULL, "matroska", sd_mkv) >= 0);
        AVStream *st = avformat_new_stream(oc, NULL);
        st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        st->codecpar->codec_id = AV_CODEC_ID_MPEG4;
        st->codecpar->width = 64;
        st->codecpar->height = 48;
        st->time_base = (AVRational){1, 1000};
        CHECK(avio_open(&oc->pb, sd_mkv, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(oc, NULL) >= 0);
        AVPacket *pkt = av_packet_alloc();
        CHECK(av_new_packet(pkt, 16) == 0);
        memset(pkt->data, 0, 16);
        uint8_t *sd = av_packet_new_side_data(pkt, AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL, 12);
        CHECK(sd != NULL);
        memset(sd, 0, 12);
        sd[7] = 1; // BlockAddID = 1
        sd[8] = 0xAA;
        sd[9] = 0xBB;
        pkt->stream_index = 0;
        pkt->pts = pkt->dts = 0;
        pkt->flags = AV_PKT_FLAG_KEY;
        CHECK(av_write_frame(oc, pkt) >= 0);
        av_packet_unref(pkt);
        CHECK(av_write_trailer(oc) >= 0);
        av_packet_free(&pkt);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
    }
    ph = pion_ffmpeg_inspect_open(sd_mkv, (int64_t)strlen(sd_mkv), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN,
                                  PION_FFMPEG_UNKNOWN, 0);
    CHECK(ph > 0);
    {
        uint8_t *pdata = NULL, *pside = NULL;
        int64_t pside_cnt = 0;
        EQ(pion_ffmpeg_inspect_next_packet_data(ph, pinfo, &pdata, &pside, &pside_cnt), 1);
        CHECK(pside_cnt >= 1 && pside != NULL);
        pion_ffmpeg_free(pdata);
        pion_ffmpeg_free(pside);
    }
    EQ(pion_ffmpeg_inspect_close(ph), 0);

    //    (j) FrameInfo.light (`frame_light`) verified non-empty on a 1-frame HEVC HDR10 bitstream
    //        (VPS + SPS + PPS + CLL(1600,400) SEI + MDCV SEI + 16x16 IDR slice, no encoder needed).
    {
        static const uint8_t HDR10_HEVC[] = {
            0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00,
            0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0x95, 0x98, 0x09, 0x00, 0x00, 0x00, 0x01,
            0x42, 0x01, 0x01, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03,
            0x00, 0x1e, 0xa0, 0x88, 0x44, 0xd9, 0x65, 0x66, 0xab, 0xca, 0xf0, 0x16, 0x80, 0x80, 0x00, 0x00,
            0x03, 0x00, 0x80, 0x00, 0x00, 0x0c, 0x84, 0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x73, 0xd0,
            0x89, 0x00, 0x00, 0x01, 0x4e, 0x01, 0x90, 0x04, 0x06, 0x40, 0x01, 0x90, 0x80, 0x00, 0x00, 0x01,
            0x4e, 0x01, 0x89, 0x18, 0x33, 0xc2, 0x86, 0xc4, 0x1d, 0x4c, 0x0b, 0xb8, 0x84, 0xd0, 0x3e, 0x80,
            0x3d, 0x13, 0x40, 0x42, 0x02, 0x62, 0x5a, 0x00, 0x00, 0x03, 0x00, 0x00, 0x32, 0x80, 0x00, 0x00,
            0x01, 0x28, 0x01, 0xaf, 0x1d, 0x80, 0xee, 0x23, 0x8f, 0xff, 0x5e, 0x8f,
        };
        int64_t fh = pion_ffmpeg_inspect_open(NULL, 0, HDR10_HEVC, (int64_t)sizeof(HDR10_HEVC), 1, 0,
                                              PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
        CHECK(fh > 0);
        int64_t finfo[11], light[PION_FFMPEG_LIGHT_CELLS];
        char names[5 * PION_FFMPEG_NAME_CAP];
        uint8_t *fside = NULL;
        int64_t fside_cnt = 0;
        EQ(pion_ffmpeg_inspect_next_frame_ex(fh, finfo, names, light, &fside, &fside_cnt), 1);
        EQ(light[PION_FFMPEG_LIGHT_MOST], 1600);
        EQ(light[PION_FFMPEG_LIGHT_AVERAGE], 400);
        EQ(light[PION_FFMPEG_LIGHT_MAX], 40000000);
        EQ(light[PION_FFMPEG_LIGHT_MIN], 50);
        CHECK(fside_cnt >= 2 && fside != NULL);
        pion_ffmpeg_free(fside);
        EQ(pion_ffmpeg_inspect_close(fh), 0);
    }

    //    (k) Open-GOP H.264 (embedded 32x32 25fps 3s MP4, no libx264 encoder required):
    //        1) cut MKV (remuxed from 1s) full read succeeds without false AV_EF_EXPLODE error
    //        2) open-GOP MP4 with start_us=1040000 (`defer_explode`) succeeds
    //        3) open-GOP MPEG-TS cut mid-GOP full read (`|| is_ts`) succeeds
    //        4) FLV with 2s H.264 + 10s AAC, single-stream audio seek to 5..6s (`av_seek_frame` on stream)
    {
        static const uint8_t OPENGOP_MP4[] = {
            0x00, 0x00, 0x00, 0x20, 0x66, 0x74, 0x79, 0x70, 0x69, 0x73, 0x6f, 0x6d, 0x00, 0x00, 0x02, 0x00,
            0x69, 0x73, 0x6f, 0x6d, 0x69, 0x73, 0x6f, 0x32, 0x61, 0x76, 0x63, 0x31, 0x6d, 0x70, 0x34, 0x31,
            0x00, 0x00, 0x00, 0x08, 0x66, 0x72, 0x65, 0x65, 0x00, 0x00, 0x0c, 0xbe, 0x6d, 0x64, 0x61, 0x74,
            0x00, 0x00, 0x02, 0xab, 0x06, 0x05, 0xff, 0xff, 0xa7, 0xdc, 0x45, 0xe9, 0xbd, 0xe6, 0xd9, 0x48,
            0xb7, 0x96, 0x2c, 0xd8, 0x20, 0xd9, 0x23, 0xee, 0xef, 0x78, 0x32, 0x36, 0x34, 0x20, 0x2d, 0x20,
            0x63, 0x6f, 0x72, 0x65, 0x20, 0x31, 0x36, 0x35, 0x20, 0x72, 0x33, 0x32, 0x32, 0x32, 0x20, 0x62,
            0x33, 0x35, 0x36, 0x30, 0x35, 0x61, 0x20, 0x2d, 0x20, 0x48, 0x2e, 0x32, 0x36, 0x34, 0x2f, 0x4d,
            0x50, 0x45, 0x47, 0x2d, 0x34, 0x20, 0x41, 0x56, 0x43, 0x20, 0x63, 0x6f, 0x64, 0x65, 0x63, 0x20,
            0x2d, 0x20, 0x43, 0x6f, 0x70, 0x79, 0x6c, 0x65, 0x66, 0x74, 0x20, 0x32, 0x30, 0x30, 0x33, 0x2d,
            0x32, 0x30, 0x32, 0x35, 0x20, 0x2d, 0x20, 0x68, 0x74, 0x74, 0x70, 0x3a, 0x2f, 0x2f, 0x77, 0x77,
            0x77, 0x2e, 0x76, 0x69, 0x64, 0x65, 0x6f, 0x6c, 0x61, 0x6e, 0x2e, 0x6f, 0x72, 0x67, 0x2f, 0x78,
            0x32, 0x36, 0x34, 0x2e, 0x68, 0x74, 0x6d, 0x6c, 0x20, 0x2d, 0x20, 0x6f, 0x70, 0x74, 0x69, 0x6f,
            0x6e, 0x73, 0x3a, 0x20, 0x63, 0x61, 0x62, 0x61, 0x63, 0x3d, 0x31, 0x20, 0x72, 0x65, 0x66, 0x3d,
            0x31, 0x20, 0x64, 0x65, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x3d, 0x31, 0x3a, 0x30, 0x3a, 0x30, 0x20,
            0x61, 0x6e, 0x61, 0x6c, 0x79, 0x73, 0x65, 0x3d, 0x30, 0x78, 0x33, 0x3a, 0x30, 0x78, 0x31, 0x31,
            0x33, 0x20, 0x6d, 0x65, 0x3d, 0x68, 0x65, 0x78, 0x20, 0x73, 0x75, 0x62, 0x6d, 0x65, 0x3d, 0x32,
            0x20, 0x70, 0x73, 0x79, 0x3d, 0x31, 0x20, 0x70, 0x73, 0x79, 0x5f, 0x72, 0x64, 0x3d, 0x31, 0x2e,
            0x30, 0x30, 0x3a, 0x30, 0x2e, 0x30, 0x30, 0x20, 0x6d, 0x69, 0x78, 0x65, 0x64, 0x5f, 0x72, 0x65,
            0x66, 0x3d, 0x30, 0x20, 0x6d, 0x65, 0x5f, 0x72, 0x61, 0x6e, 0x67, 0x65, 0x3d, 0x31, 0x36, 0x20,
            0x63, 0x68, 0x72, 0x6f, 0x6d, 0x61, 0x5f, 0x6d, 0x65, 0x3d, 0x31, 0x20, 0x74, 0x72, 0x65, 0x6c,
            0x6c, 0x69, 0x73, 0x3d, 0x30, 0x20, 0x38, 0x78, 0x38, 0x64, 0x63, 0x74, 0x3d, 0x31, 0x20, 0x63,
            0x71, 0x6d, 0x3d, 0x30, 0x20, 0x64, 0x65, 0x61, 0x64, 0x7a, 0x6f, 0x6e, 0x65, 0x3d, 0x32, 0x31,
            0x2c, 0x31, 0x31, 0x20, 0x66, 0x61, 0x73, 0x74, 0x5f, 0x70, 0x73, 0x6b, 0x69, 0x70, 0x3d, 0x31,
            0x20, 0x63, 0x68, 0x72, 0x6f, 0x6d, 0x61, 0x5f, 0x71, 0x70, 0x5f, 0x6f, 0x66, 0x66, 0x73, 0x65,
            0x74, 0x3d, 0x30, 0x20, 0x74, 0x68, 0x72, 0x65, 0x61, 0x64, 0x73, 0x3d, 0x31, 0x20, 0x6c, 0x6f,
            0x6f, 0x6b, 0x61, 0x68, 0x65, 0x61, 0x64, 0x5f, 0x74, 0x68, 0x72, 0x65, 0x61, 0x64, 0x73, 0x3d,
            0x31, 0x20, 0x73, 0x6c, 0x69, 0x63, 0x65, 0x64, 0x5f, 0x74, 0x68, 0x72, 0x65, 0x61, 0x64, 0x73,
            0x3d, 0x30, 0x20, 0x6e, 0x72, 0x3d, 0x30, 0x20, 0x64, 0x65, 0x63, 0x69, 0x6d, 0x61, 0x74, 0x65,
            0x3d, 0x31, 0x20, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x6c, 0x61, 0x63, 0x65, 0x64, 0x3d, 0x30, 0x20,
            0x62, 0x6c, 0x75, 0x72, 0x61, 0x79, 0x5f, 0x63, 0x6f, 0x6d, 0x70, 0x61, 0x74, 0x3d, 0x30, 0x20,
            0x63, 0x6f, 0x6e, 0x73, 0x74, 0x72, 0x61, 0x69, 0x6e, 0x65, 0x64, 0x5f, 0x69, 0x6e, 0x74, 0x72,
            0x61, 0x3d, 0x30, 0x20, 0x62, 0x66, 0x72, 0x61, 0x6d, 0x65, 0x73, 0x3d, 0x33, 0x20, 0x62, 0x5f,
            0x70, 0x79, 0x72, 0x61, 0x6d, 0x69, 0x64, 0x3d, 0x32, 0x20, 0x62, 0x5f, 0x61, 0x64, 0x61, 0x70,
            0x74, 0x3d, 0x31, 0x20, 0x62, 0x5f, 0x62, 0x69, 0x61, 0x73, 0x3d, 0x30, 0x20, 0x64, 0x69, 0x72,
            0x65, 0x63, 0x74, 0x3d, 0x31, 0x20, 0x77, 0x65, 0x69, 0x67, 0x68, 0x74, 0x62, 0x3d, 0x31, 0x20,
            0x6f, 0x70, 0x65, 0x6e, 0x5f, 0x67, 0x6f, 0x70, 0x3d, 0x31, 0x20, 0x77, 0x65, 0x69, 0x67, 0x68,
            0x74, 0x70, 0x3d, 0x31, 0x20, 0x6b, 0x65, 0x79, 0x69, 0x6e, 0x74, 0x3d, 0x32, 0x35, 0x20, 0x6b,
            0x65, 0x79, 0x69, 0x6e, 0x74, 0x5f, 0x6d, 0x69, 0x6e, 0x3d, 0x32, 0x20, 0x73, 0x63, 0x65, 0x6e,
            0x65, 0x63, 0x75, 0x74, 0x3d, 0x34, 0x30, 0x20, 0x69, 0x6e, 0x74, 0x72, 0x61, 0x5f, 0x72, 0x65,
            0x66, 0x72, 0x65, 0x73, 0x68, 0x3d, 0x30, 0x20, 0x72, 0x63, 0x5f, 0x6c, 0x6f, 0x6f, 0x6b, 0x61,
            0x68, 0x65, 0x61, 0x64, 0x3d, 0x31, 0x30, 0x20, 0x72, 0x63, 0x3d, 0x63, 0x72, 0x66, 0x20, 0x6d,
            0x62, 0x74, 0x72, 0x65, 0x65, 0x3d, 0x31, 0x20, 0x63, 0x72, 0x66, 0x3d, 0x33, 0x36, 0x2e, 0x30,
            0x20, 0x71, 0x63, 0x6f, 0x6d, 0x70, 0x3d, 0x30, 0x2e, 0x36, 0x30, 0x20, 0x71, 0x70, 0x6d, 0x69,
            0x6e, 0x3d, 0x30, 0x20, 0x71, 0x70, 0x6d, 0x61, 0x78, 0x3d, 0x36, 0x39, 0x20, 0x71, 0x70, 0x73,
            0x74, 0x65, 0x70, 0x3d, 0x34, 0x20, 0x69, 0x70, 0x5f, 0x72, 0x61, 0x74, 0x69, 0x6f, 0x3d, 0x31,
            0x2e, 0x34, 0x30, 0x20, 0x61, 0x71, 0x3d, 0x31, 0x3a, 0x31, 0x2e, 0x30, 0x30, 0x00, 0x80, 0x00,
            0x00, 0x00, 0x17, 0x67, 0x64, 0x00, 0x0a, 0xac, 0xd9, 0x49, 0x6c, 0x04, 0x40, 0x00, 0x00, 0x03,
            0x00, 0x40, 0x00, 0x00, 0x0c, 0x83, 0xc4, 0x89, 0x65, 0x80, 0x00, 0x00, 0x00, 0x05, 0x68, 0xef,
            0x82, 0x9c, 0xb0, 0x00, 0x00, 0x02, 0xab, 0x06, 0x05, 0xff, 0xff, 0xa7, 0xdc, 0x45, 0xe9, 0xbd,
            0xe6, 0xd9, 0x48, 0xb7, 0x96, 0x2c, 0xd8, 0x20, 0xd9, 0x23, 0xee, 0xef, 0x78, 0x32, 0x36, 0x34,
            0x20, 0x2d, 0x20, 0x63, 0x6f, 0x72, 0x65, 0x20, 0x31, 0x36, 0x35, 0x20, 0x72, 0x33, 0x32, 0x32,
            0x32, 0x20, 0x62, 0x33, 0x35, 0x36, 0x30, 0x35, 0x61, 0x20, 0x2d, 0x20, 0x48, 0x2e, 0x32, 0x36,
            0x34, 0x2f, 0x4d, 0x50, 0x45, 0x47, 0x2d, 0x34, 0x20, 0x41, 0x56, 0x43, 0x20, 0x63, 0x6f, 0x64,
            0x65, 0x63, 0x20, 0x2d, 0x20, 0x43, 0x6f, 0x70, 0x79, 0x6c, 0x65, 0x66, 0x74, 0x20, 0x32, 0x30,
            0x30, 0x33, 0x2d, 0x32, 0x30, 0x32, 0x35, 0x20, 0x2d, 0x20, 0x68, 0x74, 0x74, 0x70, 0x3a, 0x2f,
            0x2f, 0x77, 0x77, 0x77, 0x2e, 0x76, 0x69, 0x64, 0x65, 0x6f, 0x6c, 0x61, 0x6e, 0x2e, 0x6f, 0x72,
            0x67, 0x2f, 0x78, 0x32, 0x36, 0x34, 0x2e, 0x68, 0x74, 0x6d, 0x6c, 0x20, 0x2d, 0x20, 0x6f, 0x70,
            0x74, 0x69, 0x6f, 0x6e, 0x73, 0x3a, 0x20, 0x63, 0x61, 0x62, 0x61, 0x63, 0x3d, 0x31, 0x20, 0x72,
            0x65, 0x66, 0x3d, 0x31, 0x20, 0x64, 0x65, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x3d, 0x31, 0x3a, 0x30,
            0x3a, 0x30, 0x20, 0x61, 0x6e, 0x61, 0x6c, 0x79, 0x73, 0x65, 0x3d, 0x30, 0x78, 0x33, 0x3a, 0x30,
            0x78, 0x31, 0x31, 0x33, 0x20, 0x6d, 0x65, 0x3d, 0x68, 0x65, 0x78, 0x20, 0x73, 0x75, 0x62, 0x6d,
            0x65, 0x3d, 0x32, 0x20, 0x70, 0x73, 0x79, 0x3d, 0x31, 0x20, 0x70, 0x73, 0x79, 0x5f, 0x72, 0x64,
            0x3d, 0x31, 0x2e, 0x30, 0x30, 0x3a, 0x30, 0x2e, 0x30, 0x30, 0x20, 0x6d, 0x69, 0x78, 0x65, 0x64,
            0x5f, 0x72, 0x65, 0x66, 0x3d, 0x30, 0x20, 0x6d, 0x65, 0x5f, 0x72, 0x61, 0x6e, 0x67, 0x65, 0x3d,
            0x31, 0x36, 0x20, 0x63, 0x68, 0x72, 0x6f, 0x6d, 0x61, 0x5f, 0x6d, 0x65, 0x3d, 0x31, 0x20, 0x74,
            0x72, 0x65, 0x6c, 0x6c, 0x69, 0x73, 0x3d, 0x30, 0x20, 0x38, 0x78, 0x38, 0x64, 0x63, 0x74, 0x3d,
            0x31, 0x20, 0x63, 0x71, 0x6d, 0x3d, 0x30, 0x20, 0x64, 0x65, 0x61, 0x64, 0x7a, 0x6f, 0x6e, 0x65,
            0x3d, 0x32, 0x31, 0x2c, 0x31, 0x31, 0x20, 0x66, 0x61, 0x73, 0x74, 0x5f, 0x70, 0x73, 0x6b, 0x69,
            0x70, 0x3d, 0x31, 0x20, 0x63, 0x68, 0x72, 0x6f, 0x6d, 0x61, 0x5f, 0x71, 0x70, 0x5f, 0x6f, 0x66,
            0x66, 0x73, 0x65, 0x74, 0x3d, 0x30, 0x20, 0x74, 0x68, 0x72, 0x65, 0x61, 0x64, 0x73, 0x3d, 0x31,
            0x20, 0x6c, 0x6f, 0x6f, 0x6b, 0x61, 0x68, 0x65, 0x61, 0x64, 0x5f, 0x74, 0x68, 0x72, 0x65, 0x61,
            0x64, 0x73, 0x3d, 0x31, 0x20, 0x73, 0x6c, 0x69, 0x63, 0x65, 0x64, 0x5f, 0x74, 0x68, 0x72, 0x65,
            0x61, 0x64, 0x73, 0x3d, 0x30, 0x20, 0x6e, 0x72, 0x3d, 0x30, 0x20, 0x64, 0x65, 0x63, 0x69, 0x6d,
            0x61, 0x74, 0x65, 0x3d, 0x31, 0x20, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x6c, 0x61, 0x63, 0x65, 0x64,
            0x3d, 0x30, 0x20, 0x62, 0x6c, 0x75, 0x72, 0x61, 0x79, 0x5f, 0x63, 0x6f, 0x6d, 0x70, 0x61, 0x74,
            0x3d, 0x30, 0x20, 0x63, 0x6f, 0x6e, 0x73, 0x74, 0x72, 0x61, 0x69, 0x6e, 0x65, 0x64, 0x5f, 0x69,
            0x6e, 0x74, 0x72, 0x61, 0x3d, 0x30, 0x20, 0x62, 0x66, 0x72, 0x61, 0x6d, 0x65, 0x73, 0x3d, 0x33,
            0x20, 0x62, 0x5f, 0x70, 0x79, 0x72, 0x61, 0x6d, 0x69, 0x64, 0x3d, 0x32, 0x20, 0x62, 0x5f, 0x61,
            0x64, 0x61, 0x70, 0x74, 0x3d, 0x31, 0x20, 0x62, 0x5f, 0x62, 0x69, 0x61, 0x73, 0x3d, 0x30, 0x20,
            0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x3d, 0x31, 0x20, 0x77, 0x65, 0x69, 0x67, 0x68, 0x74, 0x62,
            0x3d, 0x31, 0x20, 0x6f, 0x70, 0x65, 0x6e, 0x5f, 0x67, 0x6f, 0x70, 0x3d, 0x31, 0x20, 0x77, 0x65,
            0x69, 0x67, 0x68, 0x74, 0x70, 0x3d, 0x31, 0x20, 0x6b, 0x65, 0x79, 0x69, 0x6e, 0x74, 0x3d, 0x32,
            0x35, 0x20, 0x6b, 0x65, 0x79, 0x69, 0x6e, 0x74, 0x5f, 0x6d, 0x69, 0x6e, 0x3d, 0x32, 0x20, 0x73,
            0x63, 0x65, 0x6e, 0x65, 0x63, 0x75, 0x74, 0x3d, 0x34, 0x30, 0x20, 0x69, 0x6e, 0x74, 0x72, 0x61,
            0x5f, 0x72, 0x65, 0x66, 0x72, 0x65, 0x73, 0x68, 0x3d, 0x30, 0x20, 0x72, 0x63, 0x5f, 0x6c, 0x6f,
            0x6f, 0x6b, 0x61, 0x68, 0x65, 0x61, 0x64, 0x3d, 0x31, 0x30, 0x20, 0x72, 0x63, 0x3d, 0x63, 0x72,
            0x66, 0x20, 0x6d, 0x62, 0x74, 0x72, 0x65, 0x65, 0x3d, 0x31, 0x20, 0x63, 0x72, 0x66, 0x3d, 0x33,
            0x36, 0x2e, 0x30, 0x20, 0x71, 0x63, 0x6f, 0x6d, 0x70, 0x3d, 0x30, 0x2e, 0x36, 0x30, 0x20, 0x71,
            0x70, 0x6d, 0x69, 0x6e, 0x3d, 0x30, 0x20, 0x71, 0x70, 0x6d, 0x61, 0x78, 0x3d, 0x36, 0x39, 0x20,
            0x71, 0x70, 0x73, 0x74, 0x65, 0x70, 0x3d, 0x34, 0x20, 0x69, 0x70, 0x5f, 0x72, 0x61, 0x74, 0x69,
            0x6f, 0x3d, 0x31, 0x2e, 0x34, 0x30, 0x20, 0x61, 0x71, 0x3d, 0x31, 0x3a, 0x31, 0x2e, 0x30, 0x30,
            0x00, 0x80, 0x00, 0x00, 0x00, 0xce, 0x65, 0x88, 0x84, 0x00, 0x47, 0xd3, 0x34, 0xde, 0xaa, 0xca,
            0x6f, 0x3e, 0xc1, 0x7b, 0x82, 0x56, 0x45, 0x45, 0xa1, 0x37, 0xc0, 0x35, 0xed, 0xdf, 0x34, 0xbe,
            0x23, 0x53, 0xec, 0x19, 0x7a, 0xd0, 0xc5, 0xd7, 0x9a, 0x1d, 0x1d, 0x16, 0xca, 0x90, 0x72, 0xec,
            0x2f, 0xbf, 0x58, 0x83, 0xa5, 0xa2, 0x4a, 0x69, 0x22, 0x72, 0xd2, 0x71, 0xa6, 0xfb, 0x2d, 0xcf,
            0xe5, 0x52, 0x8a, 0xfb, 0x6a, 0xfa, 0x06, 0x99, 0xd2, 0x74, 0xc1, 0xe2, 0x11, 0x8a, 0xde, 0xfe,
            0x74, 0xc3, 0x86, 0x01, 0x13, 0xf3, 0x6d, 0xe3, 0xb8, 0x22, 0x99, 0x67, 0x22, 0xa9, 0xd6, 0xcf,
            0x2a, 0xa9, 0x2b, 0xfd, 0xd4, 0x64, 0x0e, 0xbd, 0x8f, 0xc7, 0x84, 0xdf, 0x36, 0x62, 0x72, 0x35,
            0xb9, 0x0d, 0xc6, 0x89, 0x43, 0x71, 0xd0, 0xc8, 0xba, 0xe9, 0xfc, 0xf7, 0x75, 0xb9, 0x87, 0x15,
            0x1c, 0xb1, 0x18, 0x97, 0x41, 0xb8, 0x94, 0x55, 0x6a, 0x69, 0xef, 0x70, 0x0b, 0x58, 0x2c, 0xd7,
            0xb7, 0x14, 0xd6, 0xcf, 0x65, 0xef, 0xee, 0xe3, 0xa9, 0x73, 0x63, 0xe6, 0x37, 0xce, 0xd6, 0x11,
            0x75, 0x41, 0x8d, 0x5d, 0x87, 0xfb, 0xd8, 0xfd, 0x1c, 0x83, 0x91, 0xd4, 0xad, 0xba, 0xb6, 0x82,
            0x7e, 0x29, 0xe4, 0x50, 0x85, 0xe2, 0xcf, 0x65, 0x28, 0x8c, 0xb2, 0x18, 0xaa, 0xe8, 0x14, 0xa0,
            0x9d, 0x49, 0xca, 0x8f, 0x2c, 0x1b, 0x04, 0xde, 0x31, 0xb5, 0x14, 0x01, 0x3e, 0x99, 0x4b, 0xb2,
            0x67, 0x62, 0xae, 0x11, 0x00, 0x00, 0x00, 0x08, 0x41, 0x9a, 0x24, 0x18, 0x8c, 0xff, 0xa2, 0x80,
            0x00, 0x00, 0x00, 0x08, 0x41, 0x9e, 0x42, 0x42, 0x12, 0xff, 0xda, 0x81, 0x00, 0x00, 0x00, 0x08,
            0x01, 0x9e, 0x61, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9e, 0x63, 0x44,
            0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x22, 0x41, 0x9a, 0x66, 0x34, 0x4c, 0xa7, 0x8a, 0xff,
            0xe5, 0x79, 0x0e, 0x5d, 0xbe, 0x4e, 0xac, 0xc9, 0xfc, 0x4f, 0x80, 0xd7, 0x62, 0x5c, 0x4c, 0xbf,
            0xff, 0xf6, 0x86, 0x5d, 0x81, 0x9d, 0x91, 0x39, 0x66, 0x11, 0x00, 0x00, 0x00, 0x0b, 0x01, 0x9e,
            0x85, 0x44, 0x2d, 0xff, 0xfe, 0xef, 0xb0, 0x2b, 0x89, 0x00, 0x00, 0x00, 0x1c, 0x41, 0x9a, 0x8a,
            0x39, 0x31, 0x15, 0xff, 0xe7, 0x7a, 0xdc, 0xb7, 0x51, 0x32, 0xc4, 0x25, 0x3e, 0xcb, 0x29, 0x0b,
            0xc8, 0x41, 0x34, 0xeb, 0xcf, 0xfe, 0xeb, 0xbe, 0x41, 0x00, 0x00, 0x00, 0x0b, 0x41, 0x9e, 0xa8,
            0x45, 0x34, 0x4c, 0x21, 0xff, 0xf5, 0xe2, 0xc0, 0x00, 0x00, 0x00, 0x0f, 0x01, 0x9e, 0xc7, 0x44,
            0x2d, 0xff, 0xfe, 0xf0, 0x36, 0x8b, 0x58, 0x76, 0x3b, 0x08, 0xa0, 0x00, 0x00, 0x00, 0x08, 0x01,
            0x9e, 0xc9, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x09, 0x41, 0x9a, 0xce, 0x34, 0x4c,
            0x45, 0x7f, 0x98, 0x80, 0x00, 0x00, 0x00, 0x0a, 0x41, 0x9e, 0xec, 0x45, 0x11, 0x2c, 0x25, 0xff,
            0xda, 0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0x0b, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00,
            0x00, 0x08, 0x01, 0x9f, 0x0d, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x12, 0x41, 0x9b,
            0x12, 0x34, 0x4c, 0x45, 0x7f, 0xe5, 0x79, 0xf1, 0x5f, 0xfb, 0xd6, 0x3f, 0x78, 0x78, 0x32, 0x61,
            0x00, 0x00, 0x00, 0x0a, 0x41, 0x9f, 0x30, 0x45, 0x15, 0x2c, 0x21, 0xff, 0xd8, 0x80, 0x00, 0x00,
            0x00, 0x08, 0x01, 0x9f, 0x4f, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f,
            0x51, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x0c, 0x41, 0x9b, 0x56, 0x34, 0x4c, 0x45,
            0x7f, 0xe5, 0x66, 0xde, 0xff, 0x40, 0x00, 0x00, 0x00, 0x0a, 0x41, 0x9f, 0x74, 0x45, 0x15, 0x2c,
            0x29, 0xff, 0xdc, 0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0x93, 0x44, 0x2d, 0xff, 0xdd, 0x81,
            0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0x95, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x17,
            0x67, 0x64, 0x00, 0x0a, 0xac, 0xd9, 0x49, 0x6c, 0x04, 0x40, 0x00, 0x00, 0x03, 0x00, 0x40, 0x00,
            0x00, 0x0c, 0x83, 0xc4, 0x89, 0x65, 0x80, 0x00, 0x00, 0x00, 0x05, 0x68, 0xef, 0x82, 0x9c, 0xb0,
            0x00, 0x00, 0x00, 0x05, 0x06, 0x06, 0x01, 0xc4, 0x80, 0x00, 0x00, 0x00, 0xe5, 0x41, 0x88, 0xe6,
            0x42, 0x7f, 0xdb, 0xe1, 0x95, 0xb1, 0x23, 0x93, 0xd3, 0x62, 0x24, 0xf4, 0xb5, 0x05, 0xd2, 0xe4,
            0xc5, 0x35, 0x03, 0x22, 0x59, 0x18, 0x9a, 0x4a, 0x21, 0xa2, 0x73, 0x38, 0xe3, 0x57, 0x0f, 0xa7,
            0x77, 0x95, 0x00, 0xa8, 0xe9, 0x1c, 0xe2, 0xf6, 0x5b, 0x06, 0x41, 0xcf, 0xb0, 0x98, 0xe2, 0xae,
            0x59, 0x03, 0x3c, 0x97, 0x37, 0x6f, 0x24, 0x84, 0x74, 0x68, 0xb4, 0x10, 0x97, 0x78, 0x4a, 0x24,
            0xff, 0xff, 0xef, 0x26, 0x93, 0x24, 0x11, 0x12, 0xec, 0x1f, 0x82, 0x5f, 0xff, 0xc3, 0xd8, 0x12,
            0x50, 0x87, 0x95, 0xba, 0x71, 0xf8, 0x5d, 0xc8, 0x92, 0xbd, 0xbf, 0xf9, 0x9d, 0x7d, 0x79, 0x47,
            0x5e, 0xdc, 0xd6, 0x3b, 0x3b, 0xd2, 0x28, 0x66, 0x1a, 0x4f, 0xbf, 0x64, 0x9c, 0xce, 0x33, 0x7d,
            0x16, 0x8f, 0x13, 0xa8, 0x35, 0x8b, 0xf9, 0xee, 0xae, 0xed, 0x4e, 0xbb, 0x8e, 0x0c, 0x6b, 0x47,
            0x5c, 0x9d, 0x08, 0xf8, 0x7d, 0xdc, 0x3c, 0x6c, 0x72, 0xc6, 0x62, 0x95, 0xc4, 0x7f, 0xd0, 0x92,
            0x99, 0x4c, 0x1f, 0x37, 0x2b, 0x87, 0xbc, 0xa4, 0x26, 0xad, 0xfd, 0x68, 0x2c, 0x89, 0x48, 0x8a,
            0x1d, 0xc6, 0x09, 0xa5, 0x32, 0xf0, 0xdf, 0xf4, 0x4d, 0xff, 0xec, 0xa6, 0x7b, 0x5a, 0x5a, 0xc2,
            0x30, 0x7a, 0x77, 0x01, 0x36, 0x2c, 0x2a, 0xed, 0x94, 0xad, 0x94, 0x43, 0x6d, 0xd1, 0xa7, 0xc4,
            0x74, 0xc7, 0x21, 0x54, 0x8f, 0xe5, 0x76, 0x9e, 0x32, 0xc9, 0xd8, 0x46, 0x74, 0xeb, 0xb8, 0x9d,
            0x68, 0x45, 0xaf, 0xb1, 0x02, 0xbb, 0x2d, 0xef, 0x16, 0x44, 0x85, 0x32, 0x52, 0x3f, 0x70, 0x8f,
            0xb2, 0x6d, 0x00, 0x00, 0x00, 0x0a, 0x41, 0x9f, 0xb7, 0x45, 0x15, 0x2c, 0x2d, 0xff, 0xdd, 0x81,
            0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0xd8, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x10,
            0x41, 0x9b, 0xdd, 0x34, 0x4c, 0xa2, 0x2e, 0x2b, 0xff, 0xb0, 0xa7, 0xe0, 0x74, 0xb8, 0xba, 0x41,
            0x00, 0x00, 0x00, 0x08, 0x41, 0x9f, 0xfb, 0x42, 0x16, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x08,
            0x01, 0x9e, 0x1a, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9e, 0x1c, 0x44,
            0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x0b, 0x41, 0x9a, 0x01, 0x34, 0x4c, 0x45, 0x7f, 0xb0,
            0x8e, 0x98, 0xe0, 0x00, 0x00, 0x00, 0x0a, 0x41, 0x9e, 0x3f, 0x45, 0x15, 0x2c, 0x29, 0xff, 0xdc,
            0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9e, 0x5e, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00,
            0x08, 0x01, 0x9e, 0x40, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x13, 0x41, 0x9a, 0x45,
            0x34, 0x4c, 0x45, 0x7f, 0xb1, 0x65, 0xf6, 0x0b, 0xc7, 0xf7, 0xdf, 0xdc, 0xc8, 0x8b, 0xb5, 0x59,
            0x00, 0x00, 0x00, 0x0a, 0x41, 0x9e, 0x63, 0x45, 0x15, 0x2c, 0x21, 0xff, 0xd8, 0x80, 0x00, 0x00,
            0x00, 0x08, 0x01, 0x9e, 0x82, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9e,
            0x84, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x09, 0x41, 0x9a, 0x89, 0x34, 0x4c, 0x45,
            0x7f, 0x98, 0x81, 0x00, 0x00, 0x00, 0x0a, 0x41, 0x9e, 0xa7, 0x45, 0x15, 0x2c, 0x25, 0xff, 0xda,
            0x81, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9e, 0xc6, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00,
            0x08, 0x01, 0x9e, 0xc8, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x12, 0x41, 0x9a, 0xcd,
            0x34, 0x4c, 0x45, 0x7f, 0xe5, 0x62, 0x2a, 0x6d, 0xcb, 0x59, 0x67, 0x81, 0x74, 0x04, 0x17, 0x00,
            0x00, 0x00, 0x0a, 0x41, 0x9e, 0xeb, 0x45, 0x15, 0x2c, 0x29, 0xff, 0xdc, 0x80, 0x00, 0x00, 0x00,
            0x08, 0x01, 0x9f, 0x0a, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0x0c,
            0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x0e, 0x41, 0x9b, 0x11, 0x34, 0x4c, 0x45, 0x7f,
            0xb0, 0xa5, 0x19, 0xaf, 0xd6, 0x8e, 0x41, 0x00, 0x00, 0x00, 0x0a, 0x41, 0x9f, 0x2f, 0x45, 0x15,
            0x2c, 0x25, 0xff, 0xda, 0x81, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0x4e, 0x44, 0x2d, 0xff, 0xdd,
            0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0x50, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00,
            0x17, 0x67, 0x64, 0x00, 0x0a, 0xac, 0xd9, 0x49, 0x6c, 0x04, 0x40, 0x00, 0x00, 0x03, 0x00, 0x40,
            0x00, 0x00, 0x0c, 0x83, 0xc4, 0x89, 0x65, 0x80, 0x00, 0x00, 0x00, 0x05, 0x68, 0xef, 0x82, 0x9c,
            0xb0, 0x00, 0x00, 0x00, 0x05, 0x06, 0x06, 0x01, 0xc4, 0x80, 0x00, 0x00, 0x00, 0xf9, 0x41, 0x88,
            0xd4, 0x85, 0xff, 0xdb, 0xe5, 0x95, 0xb1, 0x23, 0x93, 0xd3, 0x63, 0x5c, 0x5b, 0xac, 0xe5, 0x58,
            0x36, 0x42, 0x3e, 0xa6, 0x59, 0x06, 0xed, 0xf3, 0x8d, 0x47, 0xf4, 0xe2, 0x46, 0xd6, 0x13, 0xd0,
            0x1e, 0xea, 0x50, 0x40, 0x77, 0x66, 0xd1, 0x59, 0x7c, 0x84, 0xcd, 0x34, 0x2a, 0xcc, 0x50, 0x7b,
            0x1e, 0x91, 0x9e, 0x31, 0x5c, 0x58, 0x18, 0x02, 0xa4, 0x19, 0x45, 0x05, 0xd4, 0xa0, 0x7c, 0x70,
            0xc9, 0x70, 0x05, 0x16, 0x4b, 0xff, 0xa2, 0x95, 0xc1, 0x8e, 0x9b, 0x5a, 0x97, 0xff, 0xd3, 0xeb,
            0x19, 0x28, 0x20, 0xe2, 0x96, 0xff, 0xf7, 0xf1, 0x4d, 0xa0, 0x6d, 0xbf, 0xf8, 0xcf, 0xcc, 0x20,
            0x00, 0x20, 0x09, 0xda, 0xef, 0xd6, 0x66, 0xab, 0xc5, 0xbf, 0x1f, 0xfe, 0x86, 0x94, 0xba, 0x1e,
            0x73, 0x86, 0xbe, 0xae, 0x03, 0xa3, 0x90, 0x0a, 0x55, 0x3e, 0x7d, 0x39, 0x4c, 0x24, 0x28, 0xda,
            0x69, 0x3b, 0x48, 0xec, 0xa3, 0x22, 0x77, 0x97, 0x91, 0x5d, 0xa0, 0xd9, 0x76, 0x0b, 0xdf, 0x8d,
            0x2a, 0x9d, 0x3c, 0xf3, 0x5b, 0x25, 0xa0, 0x32, 0xf0, 0x41, 0x4c, 0x53, 0x8c, 0x7b, 0x9c, 0xc4,
            0x25, 0x43, 0x4a, 0x90, 0x86, 0x23, 0xc9, 0xa7, 0x19, 0xa0, 0x28, 0xa1, 0x22, 0x5a, 0x9e, 0x7d,
            0x66, 0xcb, 0x86, 0xbd, 0xc4, 0x1d, 0x7f, 0xfe, 0xc8, 0xd6, 0xc5, 0xfa, 0x66, 0xdc, 0xf2, 0x4d,
            0x9c, 0x22, 0xb4, 0x4a, 0x59, 0xcc, 0xd8, 0x44, 0x99, 0xce, 0xd1, 0x85, 0x0c, 0xe4, 0x0a, 0xb8,
            0xdc, 0x6c, 0x2d, 0xd1, 0xaa, 0x71, 0xc0, 0xbc, 0x9f, 0x2f, 0x6b, 0x8e, 0x2a, 0x06, 0x16, 0x10,
            0x6c, 0xe6, 0x23, 0x3b, 0x66, 0xd1, 0x3d, 0x2b, 0x78, 0x97, 0x2e, 0xe8, 0x97, 0xba, 0x97, 0x45,
            0x68, 0xe8, 0x4b, 0x9d, 0xcc, 0xef, 0x6f, 0x00, 0x00, 0x00, 0x0f, 0x41, 0x9b, 0x76, 0x39, 0x32,
            0x8a, 0x9a, 0x58, 0xaf, 0xb0, 0xa2, 0xbf, 0x72, 0xd2, 0x60, 0x00, 0x00, 0x00, 0x08, 0x41, 0x9f,
            0x94, 0x42, 0x16, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0xb3, 0x44, 0x2d, 0xff,
            0xdd, 0x81, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0xb5, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00,
            0x00, 0x09, 0x41, 0x9b, 0xba, 0x34, 0x4c, 0x45, 0x7f, 0x98, 0x81, 0x00, 0x00, 0x00, 0x0a, 0x41,
            0x9f, 0xd8, 0x45, 0x11, 0x2c, 0x25, 0xff, 0xda, 0x81, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0xf7,
            0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f, 0xf9, 0x44, 0x2d, 0xff, 0xdd,
            0x81, 0x00, 0x00, 0x00, 0x10, 0x41, 0x9b, 0xfb, 0x34, 0x4c, 0x44, 0x7f, 0xb0, 0xd0, 0xe9, 0x6b,
            0xf7, 0x32, 0x0b, 0xce, 0x40, 0x00, 0x00, 0x00, 0x0d, 0x41, 0x9a, 0x1f, 0x39, 0x31, 0x15, 0xff,
            0xb0, 0x88, 0xf2, 0x42, 0xa7, 0x57, 0x00, 0x00, 0x00, 0x0a, 0x41, 0x9e, 0x3d, 0x45, 0x34, 0x4c,
            0x25, 0xff, 0xda, 0x81, 0x00, 0x00, 0x00, 0x0b, 0x01, 0x9e, 0x5c, 0x44, 0x2d, 0xff, 0xed, 0x79,
            0x40, 0x36, 0xe8, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9e, 0x5e, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00,
            0x00, 0x00, 0x09, 0x41, 0x9a, 0x43, 0x34, 0x4c, 0x45, 0x7f, 0x98, 0x81, 0x00, 0x00, 0x00, 0x10,
            0x41, 0x9e, 0x61, 0x45, 0x11, 0x2c, 0x25, 0xff, 0xeb, 0x75, 0xff, 0xa5, 0x3d, 0x23, 0x15, 0xa8,
            0x00, 0x00, 0x00, 0x08, 0x01, 0x9e, 0x80, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x08,
            0x01, 0x9e, 0x82, 0x44, 0x2d, 0xff, 0xdd, 0x80, 0x00, 0x00, 0x00, 0x1d, 0x41, 0x9a, 0x87, 0x34,
            0x4c, 0x47, 0x7f, 0xcb, 0xd6, 0xdb, 0xf5, 0x5e, 0x7c, 0x80, 0x5f, 0x66, 0x00, 0xfd, 0xe2, 0xeb,
            0xee, 0x80, 0x44, 0xb4, 0x35, 0x68, 0x8e, 0xf1, 0xaf, 0x00, 0x00, 0x00, 0x0a, 0x41, 0x9e, 0xa5,
            0x45, 0x15, 0x2c, 0x25, 0xff, 0xda, 0x81, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9e, 0xc4, 0x44, 0x2d,
            0xff, 0xdd, 0x81, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9e, 0xc6, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00,
            0x00, 0x00, 0x09, 0x41, 0x9a, 0xca, 0x34, 0x4c, 0x42, 0xdf, 0xbb, 0x80, 0x00, 0x00, 0x00, 0x0a,
            0x41, 0x9e, 0xe8, 0x45, 0x15, 0x2c, 0x29, 0xff, 0xdc, 0x80, 0x00, 0x00, 0x00, 0x08, 0x01, 0x9f,
            0x09, 0x44, 0x2d, 0xff, 0xdd, 0x81, 0x00, 0x00, 0x06, 0xb3, 0x6d, 0x6f, 0x6f, 0x76, 0x00, 0x00,
            0x00, 0x6c, 0x6d, 0x76, 0x68, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x03, 0xe8, 0x00, 0x00, 0x0b, 0xb8, 0x00, 0x01, 0x00, 0x00, 0x01, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x05, 0xde, 0x74, 0x72,
            0x61, 0x6b, 0x00, 0x00, 0x00, 0x5c, 0x74, 0x6b, 0x68, 0x64, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x0b, 0xb8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x24, 0x65, 0x64, 0x74, 0x73, 0x00, 0x00, 0x00, 0x1c, 0x65, 0x6c, 0x73, 0x74, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0b, 0xb8, 0x00, 0x00, 0x04, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x00, 0x05, 0x56, 0x6d, 0x64, 0x69, 0x61, 0x00, 0x00, 0x00, 0x20, 0x6d, 0x64,
            0x68, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x32, 0x00, 0x00, 0x00, 0x96, 0x00, 0x55, 0xc4, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2d, 0x68, 0x64,
            0x6c, 0x72, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x76, 0x69, 0x64, 0x65, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x56, 0x69, 0x64, 0x65, 0x6f, 0x48,
            0x61, 0x6e, 0x64, 0x6c, 0x65, 0x72, 0x00, 0x00, 0x00, 0x05, 0x01, 0x6d, 0x69, 0x6e, 0x66, 0x00,
            0x00, 0x00, 0x14, 0x76, 0x6d, 0x68, 0x64, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x24, 0x64, 0x69, 0x6e, 0x66, 0x00, 0x00, 0x00, 0x1c, 0x64,
            0x72, 0x65, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0c, 0x75,
            0x72, 0x6c, 0x20, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0xc1, 0x73, 0x74, 0x62, 0x6c, 0x00,
            0x00, 0x00, 0xbd, 0x73, 0x74, 0x73, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
            0x00, 0x00, 0xad, 0x61, 0x76, 0x63, 0x31, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x20, 0x00, 0x20, 0x00, 0x48, 0x00, 0x00, 0x00, 0x48, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x01, 0x14, 0x4c, 0x61, 0x76, 0x63, 0x36, 0x33, 0x2e, 0x31, 0x2e, 0x31, 0x30, 0x32, 0x20, 0x6c,
            0x69, 0x62, 0x78, 0x32, 0x36, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x18, 0xff, 0xff, 0x00, 0x00, 0x00, 0x33, 0x61, 0x76, 0x63, 0x43, 0x01, 0x64, 0x00,
            0x0a, 0xff, 0xe1, 0x00, 0x17, 0x67, 0x64, 0x00, 0x0a, 0xac, 0xd9, 0x49, 0x6c, 0x04, 0x40, 0x00,
            0x00, 0x03, 0x00, 0x40, 0x00, 0x00, 0x0c, 0x83, 0xc4, 0x89, 0x65, 0x80, 0x01, 0x00, 0x05, 0x68,
            0xef, 0x82, 0x9c, 0xb0, 0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x00, 0x00, 0x10, 0x70, 0x61, 0x73, 0x70,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x14, 0x62, 0x74, 0x72, 0x74,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x21, 0xe5, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18,
            0x73, 0x74, 0x74, 0x73, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x4b,
            0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x1c, 0x73, 0x74, 0x73, 0x73, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x33,
            0x00, 0x00, 0x02, 0x58, 0x63, 0x74, 0x74, 0x73, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x49,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x06, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x08, 0x00,
            0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x0a, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x08, 0x00,
            0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x1c, 0x73, 0x74, 0x73, 0x63,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x4b,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x01, 0x40, 0x73, 0x74, 0x73, 0x7a, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4b, 0x00, 0x00, 0x06, 0x54, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x26,
            0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x13,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x16, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x01, 0x16, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x17, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x16, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x12, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x01, 0x2a, 0x00, 0x00, 0x00, 0x13, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x0c,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x0e,
            0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x14,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x21, 0x00, 0x00, 0x00, 0x0e,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x0e,
            0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x14, 0x73, 0x74, 0x63, 0x6f, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x00, 0x61, 0x75, 0x64, 0x74, 0x61,
            0x00, 0x00, 0x00, 0x59, 0x6d, 0x65, 0x74, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x21,
            0x68, 0x64, 0x6c, 0x72, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6d, 0x64, 0x69, 0x72,
            0x61, 0x70, 0x70, 0x6c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x2c, 0x69, 0x6c, 0x73, 0x74, 0x00, 0x00, 0x00, 0x24, 0xa9, 0x74, 0x6f, 0x6f, 0x00, 0x00, 0x00,
            0x1c, 0x64, 0x61, 0x74, 0x61, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x61, 0x76,
            0x66, 0x36, 0x33, 0x2e, 0x31, 0x2e, 0x31, 0x30, 0x32,
        };
        char og_mp4[512], og_cut_mkv[512], og_mido_ts[512], og_shortv_flv[512];
        at(og_mp4, "og_full.mp4");
        at(og_cut_mkv, "og_cut.mkv");
        at(og_mido_ts, "og_mido.ts");
        at(og_shortv_flv, "og_shortv.flv");
        FILE *fp = fopen(og_mp4, "wb");
        CHECK(fp != NULL && fwrite(OPENGOP_MP4, 1, sizeof(OPENGOP_MP4), fp) == sizeof(OPENGOP_MP4));
        fclose(fp);

        // Remux og_mp4 from the 2nd keyframe (~1s) into og_cut_mkv and og_mido_ts (with h264_mp4toannexb).
        {
            AVFormatContext *ic = NULL;
            CHECK(avformat_open_input(&ic, og_mp4, NULL, NULL) >= 0);
            CHECK(avformat_find_stream_info(ic, NULL) >= 0);
            AVStream *ist = ic->streams[0];
            AVFormatContext *o_mkv = NULL, *o_ts = NULL;
            CHECK(avformat_alloc_output_context2(&o_mkv, NULL, "matroska", og_cut_mkv) >= 0);
            CHECK(avformat_alloc_output_context2(&o_ts, NULL, "mpegts", og_mido_ts) >= 0);
            AVStream *s_mkv = avformat_new_stream(o_mkv, NULL);
            AVStream *s_ts = avformat_new_stream(o_ts, NULL);
            CHECK(avcodec_parameters_copy(s_mkv->codecpar, ist->codecpar) >= 0);
            CHECK(avcodec_parameters_copy(s_ts->codecpar, ist->codecpar) >= 0);
            s_mkv->codecpar->codec_tag = s_ts->codecpar->codec_tag = 0;
            s_mkv->time_base = (AVRational){1, 1000};
            s_ts->time_base = (AVRational){1, 90000};
            CHECK(avio_open(&o_mkv->pb, og_cut_mkv, AVIO_FLAG_WRITE) >= 0);
            CHECK(avio_open(&o_ts->pb, og_mido_ts, AVIO_FLAG_WRITE) >= 0);
            CHECK(avformat_write_header(o_mkv, NULL) >= 0);
            CHECK(avformat_write_header(o_ts, NULL) >= 0);

            AVPacket *pkt = av_packet_alloc();
            AVPacket *dup = av_packet_alloc();
            int64_t idx = 0;
            int cut_started = 0;
            int64_t cut_dts0 = 0;
            while (av_read_frame(ic, pkt) >= 0) {
                if (pkt->stream_index != 0) { av_packet_unref(pkt); continue; }
                if (!cut_started && idx >= 20 && (pkt->flags & AV_PKT_FLAG_KEY)) {
                    cut_started = 1;
                    cut_dts0 = pkt->dts;
                }
                if (cut_started) {
                    CHECK(av_packet_ref(dup, pkt) == 0);
                    dup->dts -= cut_dts0;
                    dup->pts -= cut_dts0;
                    av_packet_rescale_ts(dup, ist->time_base, s_mkv->time_base);
                    dup->stream_index = 0;
                    CHECK(av_interleaved_write_frame(o_mkv, dup) >= 0);
                    av_packet_unref(dup);

                    CHECK(av_packet_ref(dup, pkt) == 0);
                    dup->dts -= cut_dts0;
                    dup->pts -= cut_dts0;
                    av_packet_rescale_ts(dup, ist->time_base, s_ts->time_base);
                    dup->dts += 90000;
                    dup->pts += 90000;
                    dup->stream_index = 0;
                    CHECK(av_interleaved_write_frame(o_ts, dup) >= 0);
                    av_packet_unref(dup);
                }
                av_packet_unref(pkt);
                idx++;
            }
            CHECK(av_write_trailer(o_mkv) >= 0);
            CHECK(av_write_trailer(o_ts) >= 0);
            av_packet_free(&dup);
            av_packet_free(&pkt);
            avio_closep(&o_mkv->pb);
            avio_closep(&o_ts->pb);
            avformat_free_context(o_mkv);
            avformat_free_context(o_ts);
            avformat_close_input(&ic);
        }

        int64_t finfo[11];
        char names[5 * PION_FFMPEG_NAME_CAP];
        // 1) cut.mkv full read (threads=1 and threads=0; under TSan skip threads=0 to avoid uninstrumented libavcodec worker races)
        for (int th = WITH_TSAN ? 1 : 0; th <= 1; th++) {
            int64_t fh = pion_ffmpeg_inspect_open(og_cut_mkv, (int64_t)strlen(og_cut_mkv), NULL, 0, 1, 0,
                                                  PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, th);
            CHECK(fh > 0);
            int cnt = 0;
            while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
                cnt++;
            }
            EQ(rc, 0);
            CHECK(cnt >= 45);
            EQ(pion_ffmpeg_inspect_close(fh), 0);
        }
        // 2) og_mp4 with start_us=1040000 (`defer_explode`)
        {
            int64_t fh = pion_ffmpeg_inspect_open(og_mp4, (int64_t)strlen(og_mp4), NULL, 0, 1, 0, 1040000,
                                                  PION_FFMPEG_UNKNOWN, 1);
            CHECK(fh > 0);
            int cnt = 0;
            while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
                cnt++;
            }
            EQ(rc, 0);
            CHECK(cnt >= 45);
            EQ(pion_ffmpeg_inspect_close(fh), 0);
        }
        // 3) og_mido_ts full read (`|| is_ts`)
        {
            int64_t fh = pion_ffmpeg_inspect_open(og_mido_ts, (int64_t)strlen(og_mido_ts), NULL, 0, 1, 0,
                                                  PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
            CHECK(fh > 0);
            int cnt = 0;
            while ((rc = pion_ffmpeg_inspect_next_frame(fh, finfo, names)) == 1) {
                cnt++;
            }
            EQ(rc, 0);
            CHECK(cnt >= 45);
            EQ(pion_ffmpeg_inspect_close(fh), 0);
        }
        // 4) FLV with 2s H.264 (from og_mp4) + 10s AAC: single-stream audio seek to 5..6s
        if (av_guess_format("flv", NULL, NULL) != NULL && avcodec_find_encoder(AV_CODEC_ID_AAC) != NULL) {
            AVFormatContext *ic = NULL;
            CHECK(avformat_open_input(&ic, og_mp4, NULL, NULL) >= 0);
            CHECK(avformat_find_stream_info(ic, NULL) >= 0);
            AVFormatContext *oc = NULL;
            CHECK(avformat_alloc_output_context2(&oc, NULL, "flv", og_shortv_flv) >= 0);
            AVStream *sv = avformat_new_stream(oc, NULL);
            CHECK(avcodec_parameters_copy(sv->codecpar, ic->streams[0]->codecpar) >= 0);
            sv->codecpar->codec_tag = 0;
            sv->time_base = (AVRational){1, 1000};
            const AVCodec *ae = avcodec_find_encoder(AV_CODEC_ID_AAC);
            AVStream *sa = avformat_new_stream(oc, ae);
            AVCodecContext *ac = avcodec_alloc_context3(ae);
            ac->sample_rate = 44100;
            av_channel_layout_default(&ac->ch_layout, 1);
            ac->sample_fmt = AV_SAMPLE_FMT_FLTP;
            ac->time_base = (AVRational){1, 44100};
            ac->bit_rate = 64000;
            ac->cutoff = 4000;
            if (oc->oformat->flags & AVFMT_GLOBALHEADER) {
                ac->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            }
            CHECK(av_opt_set(ac->priv_data, "aac_coder", "fast", 0) == 0 && av_opt_set_int(ac->priv_data, "aac_pns", 0, 0) == 0);
            CHECK(avcodec_open2(ac, ae, NULL) >= 0);
            CHECK(avcodec_parameters_from_context(sa->codecpar, ac) >= 0);
            sa->time_base = (AVRational){1, 1000};
            CHECK(avio_open(&oc->pb, og_shortv_flv, AVIO_FLAG_WRITE) >= 0);
            CHECK(avformat_write_header(oc, NULL) >= 0);
            AVPacket *pkt = av_packet_alloc();
            int v_written = 0;
            while (v_written < 50 && av_read_frame(ic, pkt) >= 0) {
                if (pkt->stream_index != 0) { av_packet_unref(pkt); continue; }
                av_packet_rescale_ts(pkt, ic->streams[0]->time_base, sv->time_base);
                pkt->stream_index = sv->index;
                CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                av_packet_unref(pkt);
                v_written++;
            }
            AVFrame *af = av_frame_alloc();
            af->format = ac->sample_fmt;
            af->nb_samples = ac->frame_size > 0 ? ac->frame_size : 1024;
            CHECK(av_channel_layout_copy(&af->ch_layout, &ac->ch_layout) >= 0);
            CHECK(av_frame_get_buffer(af, 0) >= 0);
            for (int64_t a_pts = 0; a_pts < 10 * 44100; a_pts += af->nb_samples) {
                CHECK(av_frame_make_writable(af) >= 0);
                float *samples = (float *)af->data[0];
                for (int s = 0; s < af->nb_samples; s++) {
                    samples[s] = ((a_pts + s) % 100) < 50 ? 0.5f : -0.5f;
                }
                af->pts = a_pts;
                CHECK(avcodec_send_frame(ac, af) >= 0);
                while (avcodec_receive_packet(ac, pkt) == 0) {
                    av_packet_rescale_ts(pkt, ac->time_base, sa->time_base);
                    pkt->stream_index = sa->index;
                    CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                    av_packet_unref(pkt);
                }
            }
            CHECK(avcodec_send_frame(ac, NULL) >= 0);
            while (avcodec_receive_packet(ac, pkt) == 0) {
                av_packet_rescale_ts(pkt, ac->time_base, sa->time_base);
                pkt->stream_index = sa->index;
                CHECK(av_interleaved_write_frame(oc, pkt) >= 0);
                av_packet_unref(pkt);
            }
            CHECK(av_write_trailer(oc) >= 0);
            av_frame_free(&af);
            av_packet_free(&pkt);
            avcodec_free_context(&ac);
            avio_closep(&oc->pb);
            avformat_free_context(oc);
            avformat_close_input(&ic);

            int flv_a = -1;
            {
                AVFormatContext *chk = NULL;
                CHECK(avformat_open_input(&chk, og_shortv_flv, NULL, NULL) >= 0);
                CHECK(avformat_find_stream_info(chk, NULL) >= 0);
                for (unsigned i = 0; i < chk->nb_streams; i++) {
                    if (chk->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                        flv_a = (int)i;
                        break;
                    }
                }
                avformat_close_input(&chk);
            }
            CHECK(flv_a >= 0);
            ph = pion_ffmpeg_inspect_open(og_shortv_flv, (int64_t)strlen(og_shortv_flv), NULL, 0, 0, flv_a, 5000000,
                                          6000000, 0);
            CHECK(ph > 0);
            int flv_cnt = 0;
            while ((rc = pion_ffmpeg_inspect_next_packet(ph, pinfo)) == 1) {
                EQ(pinfo[0], flv_a);
                flv_cnt++;
            }
            EQ(rc, 0);
            CHECK(flv_cnt >= 30);
            EQ(pion_ffmpeg_inspect_close(ph), 0);
        }
        remove(og_mp4);
        remove(og_cut_mkv);
        remove(og_mido_ts);
        remove(og_shortv_flv);
    }

    remove(trail_mp4);
    remove(badkey_mp4);
    remove(shortv_flv);
    remove(seek_ts);
    remove(leadbad_ts);
    remove(allbad_ts);
    remove(neg_mkv);
    remove(chap_mp4);
    remove(late_flv);
    remove(sd_mkv);
    remove(live_mkv);
    remove(fast_mp4);
    remove(cut_mp4);
    remove(pcm_avi);
    remove(trunc_wav);
    remove(raw_h264);
    remove(far_mkv);
}

