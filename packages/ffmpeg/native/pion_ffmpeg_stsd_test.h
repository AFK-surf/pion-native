// Tests of `pion_ffmpeg_stsd.h`: second sample descriptions (`stsd`) with their own width and height on mid-stream
// H.264/HEVC size changes into MP4/MOV. A part of `pion_ffmpeg_test.c`, included behind `pion_ffmpeg_sets_test.h`.

#if defined(PION_FFMPEG_TESTING) && !WITH_TSAN

static int stsd_test_box(const uint8_t *buf, size_t limit, size_t pos, uint32_t *tag, size_t *body, size_t *end) {
    if (pos + 8 > limit) {
        return 0;
    }
    uint64_t sz = AV_RB32(buf + pos);
    *tag = AV_RB32(buf + pos + 4);
    size_t hdr = 8;
    if (sz == 1) {
        if (pos + 16 > limit) {
            return 0;
        }
        sz = AV_RB64(buf + pos + 8);
        hdr = 16;
        if (sz < 16) {
            return 0;
        }
    } else if (sz == 0) {
        sz = limit - pos;
    } else if (sz < 8) {
        return 0;
    }
    if (sz > limit - pos) {
        return 0;
    }
    *body = pos + hdr;
    *end = pos + (size_t)sz;
    return 1;
}

static int stsd_test_child(const uint8_t *buf, size_t from, size_t limit, uint32_t want, size_t *body, size_t *end) {
    for (size_t pos = from, next = 0; pos < limit; pos = next) {
        uint32_t tag = 0;
        if (!stsd_test_box(buf, limit, pos, &tag, body, &next) || next <= pos) {
            return 0;
        }
        if (tag == want) {
            *end = next;
            return 1;
        }
    }
    return 0;
}

// Reads the `stsd` sample entry count, each entry's 16-bit (width, height), and optionally each entry's
// `lengthSizeMinusOne` (`avcC[4] & 3` / `hvcC[21] & 3`) from the `track_idx`-th video `trak` of an MP4/MOV file.
static int read_stsd_track(const char *path, int track_idx, int *w, int *h, int *len_m1, int cap) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    CHECK(fseek(f, 0, SEEK_END) == 0);
    long len = ftell(f);
    CHECK(len > 0 && fseek(f, 0, SEEK_SET) == 0);
    uint8_t *buf = malloc((size_t)len);
    CHECK(buf != NULL && fread(buf, 1, (size_t)len, f) == (size_t)len);
    CHECK(fclose(f) == 0);
    int found = 0, vid_idx = 0;
    size_t mb = 0, me = 0;
    if (stsd_test_child(buf, 0, (size_t)len, MKBETAG('m', 'o', 'o', 'v'), &mb, &me)) {
        for (size_t pos = mb, next = 0; pos < me; pos = next) {
            uint32_t tag = 0;
            size_t tb = 0;
            if (!stsd_test_box(buf, me, pos, &tag, &tb, &next) || next <= pos) {
                break;
            }
            if (tag != MKBETAG('t', 'r', 'a', 'k')) {
                continue;
            }
            size_t b = tb, e = next;
            const uint32_t path_tags[4] = {
                MKBETAG('m', 'd', 'i', 'a'), MKBETAG('m', 'i', 'n', 'f'),
                MKBETAG('s', 't', 'b', 'l'), MKBETAG('s', 't', 's', 'd'),
            };
            int ok = 1;
            for (int i = 0; i < 4 && ok; i++) {
                ok = stsd_test_child(buf, b, e, path_tags[i], &b, &e);
            }
            if (!ok || e - b < 8) {
                continue;
            }
            uint32_t count = AV_RB32(buf + b + 4);
            size_t epos = b + 8;
            int n = 0;
            for (uint32_t k = 0; k < count && epos < e; k++) {
                uint32_t etag = 0;
                size_t eb = 0, ee = 0;
                if (!stsd_test_box(buf, e, epos, &etag, &eb, &ee) || ee <= epos) {
                    break;
                }
                epos = ee;
                int hevc = etag == MKBETAG('h', 'v', 'c', '1') || etag == MKBETAG('h', 'e', 'v', '1');
                int h264 = etag == MKBETAG('a', 'v', 'c', '1') || etag == MKBETAG('a', 'v', 'c', '3');
                if ((!hevc && !h264) || ee - eb < 28) {
                    break;
                }
                if (vid_idx == track_idx && n < cap) {
                    w[n] = AV_RB16(buf + eb + 24);
                    h[n] = AV_RB16(buf + eb + 26);
                    if (len_m1 != NULL) {
                        len_m1[n] = -1;
                        size_t cb = 0, ce = 0;
                        uint32_t ctag = hevc ? MKBETAG('h', 'v', 'c', 'C') : MKBETAG('a', 'v', 'c', 'C');
                        size_t off = hevc ? 21 : 4;
                        if (ee - eb > 78 && stsd_test_child(buf, eb + 78, ee, ctag, &cb, &ce) && ce - cb > off) {
                            len_m1[n] = buf[cb + off] & 3;
                        }
                    }
                }
                n++;
            }
            if (n > 0) {
                if (vid_idx == track_idx) {
                    found = n;
                    break;
                }
                vid_idx++;
            }
        }
    }
    free(buf);
    return found;
}

static int read_stsd_sizes(const char *path, int *w, int *h, int cap) {
    return read_stsd_track(path, 0, w, h, NULL, cap);
}

// Whether packet `index` of video stream 0 still carries in-band parameter sets (`prefix`-byte length-prefixed AVCC/HVCC).
static int has_inband_ps_len(const char *path, int hevc, int index, int prefix) {
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, path, NULL, NULL) >= 0);
    int n = 0, has_sps = 0, has_pps = 0, has_vps = !hevc;
    for (; av_read_frame(in, pkt) >= 0; av_packet_unref(pkt)) {
        if (pkt->stream_index != 0) {
            continue;
        }
        if (n++ == index) {
            const uint8_t *p = pkt->data, *end = pkt->data + pkt->size;
            while (end - p > prefix) {
                uint32_t sz = 0;
                for (int i = 0; i < prefix; i++) {
                    sz = (sz << 8) | *p++;
                }
                if (sz == 0 || sz > (uint32_t)(end - p)) {
                    break;
                }
                int nt = hevc ? ((p[0] >> 1) & 63) : (p[0] & 31);
                if (hevc) {
                    if (nt == 32) has_vps = 1;
                    else if (nt == 33) has_sps = 1;
                    else if (nt == 34) has_pps = 1;
                    else if (nt < 32) break;
                } else {
                    if (nt == 7) has_sps = 1;
                    else if (nt == 8) has_pps = 1;
                    else if (nt >= 1 && nt <= 5) break;
                }
                p += sz;
            }
            av_packet_unref(pkt);
            break;
        }
    }
    avformat_close_input(&in);
    av_packet_free(&pkt);
    return has_vps && has_sps && has_pps;
}

static void check_stsd_out(const char *to, int hevc, const seen_t *all, int n_parts, int n_unique,
                           const int (*cuts)[4], int frag, int since8) {
    seen_t s;
    look_at(to, 0, 1, &s);
    EQ(s.n, n_parts * SHOWN);
    for (int k = 0; k < s.n; k++) {
        is_part(&s, k, all, k % SHOWN, cuts[k / SHOWN]);
    }
    unsee(&s);

    const int want_changes = since8 && !frag ? n_parts - 1 : 0;
    const int min_entries = since8 && !frag ? n_unique : 1;
    const int max_entries = since8 && !frag ? n_parts : 1;
    EQ(more_headers(to), want_changes);
    int w[4] = {0}, h[4] = {0};
    int got_entries = read_stsd_sizes(to, w, h, 4);
    CHECK(got_entries >= min_entries && got_entries <= max_entries);
    for (int p = 0; p < got_entries; p++) {
        EQ(w[p], 64 - cuts[p][0] - cuts[p][1]);
        EQ(h[p], 64 - cuts[p][2] - cuts[p][3]);
    }
    if (n_parts > 1) {
        EQ(has_inband_ps_len(to, hevc, SHOWN, 4), 1);
    }
}

// `TINY_H264` and `TINY_HEVC` SPS units with `aspect_ratio_info_present_flag = 0` (unspecified SAR).
static const uint8_t NOSAR_SPS_H264[] = {
    0x67, 0x64, 0x00, 0x0a, 0xac, 0xb3, 0x08, 0x4f, 0x71, 0x10, 0x80, 0x00,
    0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x19, 0x07, 0x89, 0x13, 0x34,
};
static const uint8_t NOSAR_SPS_HEVC[] = {
    0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00,
    0x00, 0x03, 0x00, 0x1e, 0xa0, 0x20, 0x81, 0x07, 0x71, 0x19, 0x6e, 0xa4, 0x93, 0x2b,
    0x9a, 0x02, 0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x03, 0x00, 0x32, 0x10,
};

// Writes `TINY_H264`/`TINY_HEVC` with unspecified SAR into `to` (MP4).
static void make_tiny_nosar(const char *to, int hevc) {
    units_t u;
    tiny_units(hevc, &u);
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    uint8_t head_buf[512];
    int head_len = 0, head = 0;
    const uint8_t *sps = hevc ? NOSAR_SPS_HEVC : NOSAR_SPS_H264;
    int sps_len = hevc ? (int)sizeof(NOSAR_SPS_HEVC) : (int)sizeof(NOSAR_SPS_H264);
    while (head < u.n && unit_kind(&u, head, hevc) >= (hevc ? 32 : 7) && unit_kind(&u, head, hevc) <= (hevc ? 34 : 8)) {
        int kind = unit_kind(&u, head, hevc);
        if (kind == (hevc ? 33 : 7)) {
            AV_WB32(head_buf + head_len, 1);
            memcpy(head_buf + head_len + 4, sps, (size_t)sps_len);
            head_len += 4 + sps_len;
        } else {
            int n = u.at[head + 1] - u.at[head];
            memcpy(head_buf + head_len, u.bytes + u.at[head], (size_t)n);
            head_len += n;
        }
        head++;
    }
    AVCodecParameters *par = st->codecpar;
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id = hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    par->width = 60;
    par->height = 50;
    par->format = AV_PIX_FMT_YUV420P;
    par->extradata = av_mallocz((size_t)head_len + AV_INPUT_BUFFER_PADDING_SIZE);
    CHECK(par->extradata != NULL);
    memcpy(par->extradata, head_buf, (size_t)head_len);
    par->extradata_size = head_len;
    st->time_base = (AVRational){1, 12800};
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int n = 0; n < SHOWN;) {
        for (int k = head, from = head; k < u.n && n < SHOWN; k++) {
            int kind = unit_kind(&u, k, hevc);
            if (hevc ? kind >= 32 : kind > 5) {
                continue;
            }
            CHECK(av_new_packet(pkt, u.at[k + 1] - u.at[from]) >= 0);
            memcpy(pkt->data, u.bytes + u.at[from], (size_t)pkt->size);
            pkt->flags = from == head ? AV_PKT_FLAG_KEY : 0;
            pkt->pts = pkt->dts = av_rescale_q(n++, (AVRational){1, 25}, st->time_base);
            pkt->duration = av_rescale_q(1, (AVRational){1, 25}, st->time_base);
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
            from = k + 1;
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

// Walks Annex B NAL units in `[p, end)`, returning the start of the next non-empty unit and setting `*n` to its length.
static const uint8_t *stsd_test_next_annexb(const uint8_t **p, const uint8_t *end, int *n) {
    const uint8_t *q = *p;
    while (end - q >= 3) {
        if (q[0] == 0 && q[1] == 0 && q[2] == 1) {
            const uint8_t *at = q + 3;
            const uint8_t *nxt = at;
            while (end - nxt >= 3 && !(nxt[0] == 0 && nxt[1] == 0 && nxt[2] == 1)) {
                nxt++;
            }
            if (end - nxt < 3) {
                nxt = end;
            }
            *p = nxt;
            const uint8_t *last = nxt;
            while (last > at && last[-1] == 0) {
                last--;
            }
            if (last > at) {
                *n = (int)(last - at);
                return at;
            }
            q = nxt;
        } else {
            q++;
        }
    }
    *p = end;
    *n = 0;
    return NULL;
}

// Rewrites an Annex B TS `src` (`n_parts` concatenated parts) into a `prefix`-byte length-prefixed MKV or MP4 `to`.
static void make_prefixed_film(const char *src, const char *to, int hevc, int prefix) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, src, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
    // Build a finished avcC/hvcC header from the opening TS stream via a scratch MP4, then patch lengthSizeMinusOne.
    char tmp[512];
    int64_t actual = 0;
    EQ(copy(src, at(tmp, "stsd_hdr_tmp.mp4"), 0, 40000, &actual), 0);
    AVFormatContext *hin = NULL;
    CHECK(avformat_open_input(&hin, tmp, NULL, NULL) >= 0 && avformat_find_stream_info(hin, NULL) >= 0);
    int hlen = hin->streams[0]->codecpar->extradata_size;
    int off = hevc ? 21 : 4;
    CHECK(hlen > off);
    uint8_t *hdr = av_mallocz((size_t)hlen + AV_INPUT_BUFFER_PADDING_SIZE);
    CHECK(hdr != NULL);
    memcpy(hdr, hin->streams[0]->codecpar->extradata, (size_t)hlen);
    hdr[off] = (uint8_t)((hdr[off] & ~3u) | (unsigned)(prefix - 1));
    avformat_close_input(&hin);
    CHECK(unlink(tmp) == 0);

    CHECK(avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    av_freep(&st->codecpar->extradata);
    st->codecpar->extradata = hdr;
    st->codecpar->extradata_size = hlen;
    st->codecpar->codec_tag = hevc && strstr(to, ".mp4") != NULL ? MKTAG('h', 'v', 'c', '1') : 0;
    st->time_base = in->streams[0]->time_base;
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index != 0) {
            av_packet_unref(pkt);
            continue;
        }
        // Convert Annex B start codes in `pkt` to `prefix`-byte lengths.
        const uint8_t *p = pkt->data, *end = pkt->data + pkt->size, *at;
        int n = 0, total = 0;
        while ((at = stsd_test_next_annexb(&p, end, &n)) != NULL) {
            CHECK(prefix == 4 || n < (1 << (8 * prefix)));
            total += prefix + n;
        }
        AVPacket *np = av_packet_alloc();
        CHECK(np != NULL && av_new_packet(np, total) >= 0 && av_packet_copy_props(np, pkt) >= 0);
        uint8_t *dst = np->data;
        p = pkt->data;
        while ((at = stsd_test_next_annexb(&p, end, &n)) != NULL) {
            for (int i = prefix - 1; i >= 0; i--) {
                *dst++ = (uint8_t)((unsigned)n >> (8 * i));
            }
            memcpy(dst, at, (size_t)n);
            dst += n;
        }
        np->stream_index = 0;
        av_packet_rescale_ts(np, in->streams[0]->time_base, st->time_base);
        CHECK(av_interleaved_write_frame(out, np) >= 0);
        av_packet_free(&np);
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
}

// Extracts all leading parameter-set NAL units (with 4-byte Annex B start codes) from packet 0 of `ts_path`.
static int grab_leading_ps(const char *ts_path, int hevc, uint8_t *buf, int cap, int mode) {
    // mode: 0 = normal, 1 = drop PPS, 2 = reversed order (PPS before SPS [before VPS])
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, ts_path, NULL, NULL) >= 0 && av_read_frame(in, pkt) >= 0);
    const uint8_t *units[16];
    int lens[16], nts[16], nu = 0;
    const uint8_t *p = pkt->data, *end = pkt->data + pkt->size, *at;
    int n = 0;
    while ((at = stsd_test_next_annexb(&p, end, &n)) != NULL) {
        int nt = hevc ? ((at[0] >> 1) & 63) : (at[0] & 31);
        if (hevc ? (nt < 32) : (nt >= 1 && nt <= 5)) {
            break;
        }
        int is_ps = hevc ? (nt >= 32 && nt <= 34) : (nt == 7 || nt == 8);
        if (is_ps && !(mode == 1 && nt == (hevc ? 34 : 8))) {
            CHECK(nu < 16);
            units[nu] = at;
            lens[nu] = n;
            nts[nu] = nt;
            nu++;
        }
    }
    int len = 0;
    if (mode == 2) {
        const int rev[3] = {hevc ? 34 : 8, hevc ? 33 : 7, 32};
        const int nk = hevc ? 3 : 2;
        for (int k = 0; k < nk; k++) {
            for (int i = 0; i < nu; i++) {
                if (nts[i] == rev[k]) {
                    CHECK(len + 4 + lens[i] <= cap);
                    AV_WB32(buf + len, 1);
                    memcpy(buf + len + 4, units[i], (size_t)lens[i]);
                    len += 4 + lens[i];
                }
            }
        }
    } else {
        for (int i = 0; i < nu; i++) {
            CHECK(len + 4 + lens[i] <= cap);
            AV_WB32(buf + len, 1);
            memcpy(buf + len + 4, units[i], (size_t)lens[i]);
            len += 4 + lens[i];
        }
    }
    av_packet_unref(pkt);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    return len;
}

// Rewrites Part 2's keyframes of `b_ts` behind `a_ts` into `to` (TS), replacing/prepending `ps_prefix` before Part 2's VCL/PS.
// If `strip_b_ps` is 1, existing parameter sets in Part 2 keyframes are stripped and replaced by `ps_prefix`.
static void make_mutated_join(const char *a_ts, const char *b_ts, const char *to, int hevc,
                              const uint8_t *ps_prefix, int ps_len, int strip_b_ps) {
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    for (int part = 0; part < 2; part++) {
        AVFormatContext *in = NULL;
        CHECK(avformat_open_input(&in, part == 0 ? a_ts : b_ts, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
        if (part == 0) {
            AVStream *st = avformat_new_stream(out, NULL);
            CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
            st->codecpar->codec_tag = 0;
            CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
        }
        while (av_read_frame(in, pkt) >= 0) {
            pkt->pts += part * SHOWN * 3600;
            pkt->dts += part * SHOWN * 3600;
            if (part == 1 && (pkt->flags & AV_PKT_FLAG_KEY) != 0) {
                uint8_t tmp[4096];
                int dst = 0;
                const uint8_t *p = pkt->data, *end = pkt->data + pkt->size, *at;
                int n = 0, inserted = 0;
                while ((at = stsd_test_next_annexb(&p, end, &n)) != NULL) {
                    int nt = hevc ? ((at[0] >> 1) & 63) : (at[0] & 31);
                    int is_aud = hevc ? (nt == 35) : (nt == 9);
                    int is_ps = hevc ? (nt >= 32 && nt <= 34) : (nt == 7 || nt == 8);
                    if (!is_aud && !inserted) {
                        CHECK(dst + ps_len <= (int)sizeof(tmp));
                        memcpy(tmp + dst, ps_prefix, (size_t)ps_len);
                        dst += ps_len;
                        inserted = 1;
                    }
                    if (strip_b_ps && is_ps) {
                        continue;
                    }
                    CHECK(dst + 4 + n <= (int)sizeof(tmp));
                    AV_WB32(tmp + dst, 1);
                    memcpy(tmp + dst + 4, at, (size_t)n);
                    dst += 4 + n;
                }
                AVPacket *np = av_packet_alloc();
                CHECK(np != NULL && av_new_packet(np, dst) >= 0 && av_packet_copy_props(np, pkt) >= 0);
                memcpy(np->data, tmp, (size_t)dst);
                av_packet_unref(pkt);
                av_packet_move_ref(pkt, np);
                av_packet_free(&np);
            }
            pkt->stream_index = 0;
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
            av_packet_unref(pkt);
        }
        avformat_close_input(&in);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

// Writes `n_parts` alternating single-keyframe parts (`a_ts` packet 0, `b_ts` packet 0, ...) into `to` (TS).
static void make_alternating_ts(const char *a_ts, const char *b_ts, const char *to, int n_parts) {
    AVFormatContext *ina = NULL, *inb = NULL, *out = NULL;
    AVPacket *pa = av_packet_alloc(), *pb = av_packet_alloc(), *p = av_packet_alloc();
    CHECK(pa != NULL && pb != NULL && p != NULL);
    CHECK(avformat_open_input(&ina, a_ts, NULL, NULL) >= 0 && avformat_find_stream_info(ina, NULL) >= 0 &&
          av_read_frame(ina, pa) >= 0);
    CHECK(avformat_open_input(&inb, b_ts, NULL, NULL) >= 0 && avformat_find_stream_info(inb, NULL) >= 0 &&
          av_read_frame(inb, pb) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, ina->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = 0;
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i < n_parts; i++) {
        CHECK(av_packet_ref(p, (i & 1) ? pb : pa) >= 0);
        p->stream_index = 0;
        p->pts = p->dts = (int64_t)i * 3600;
        p->duration = 3600;
        p->flags |= AV_PKT_FLAG_KEY;
        CHECK(av_interleaved_write_frame(out, p) >= 0);
        av_packet_unref(p);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&ina);
    avformat_close_input(&inb);
    av_packet_free(&pa);
    av_packet_free(&pb);
    av_packet_free(&p);
}

// Verifies upright frame sizes and stream SAR on a 2-part (or 3-part) unspecified-SAR film.
static void check_upright_sar(const char *path, int since8, int n1, int w1, int h1, int n2, int w2, int h2) {
    int64_t plain[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, 1};
    int64_t info[16] = {0};
    char codec[PION_FFMPEG_NAME_CAP], pixels[PION_FFMPEG_NAME_CAP];
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), plain);
    CHECK(h > 0);
    EQ(pion_ffmpeg_reader_stream(h, 0, info, codec, pixels), 0);
    if (since8) {
        EQ(info[5], 1);
        EQ(info[6], 1);
    } else {
        CHECK(info[5] == 0 || (info[5] == 1 && info[6] == 1));
    }
    EQ(pion_ffmpeg_reader_close(h), 0);

    h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    uint8_t *rgba = NULL;
    int got = 0;
    while (pion_ffmpeg_reader_next(h, &rgba, info) > 0) {
        if (got < n1) {
            EQ(info[3], w1);
            EQ(info[4], h1);
        } else {
            EQ(info[3], w2);
            EQ(info[4], h2);
        }
        got++;
        pion_ffmpeg_free(rgba);
    }
    EQ(got, n1 + n2);
    EQ(pion_ffmpeg_reader_close(h), 0);
}

static void test_stsd_size(void) {
    const int since8 = avformat_version() >= AV_VERSION_INT(62, 0, 100);
    char tiny[512], whole[512], cut[512], third[512], shrink_ts[512], grow_ts[512], rest_ts[512], three_ts[512];
    char rest3_ts[512], distinct3_ts[512], shrink_mkv[512], to[512], again[512];
    char wcut[512], hcut[512], w_ts[512], h_ts[512], aux[512], aux2[512], aux3[512];
    static const int THIRD[4] = {12, 12, 8, 12};
    static const int WCUT[4] = {6, 10, 0, 0};
    static const int HCUT[4] = {0, 0, 8, 8};
    static const int LAND[4] = {0, 0, 8, 8};  // 64x48
    static const int PORT[4] = {8, 8, 0, 0};  // 48x64
    const int cuts_shrink[2][4] = {{0, 0, 0, 0}, {6, 10, 4, 8}};
    const int cuts_grow[2][4] = {{6, 10, 4, 8}, {0, 0, 0, 0}};
    const int cuts_three[3][4] = {{0, 0, 0, 0}, {6, 10, 4, 8}, {0, 0, 0, 0}};
    const int cuts_distinct3[3][4] = {{0, 0, 0, 0}, {6, 10, 4, 8}, {12, 12, 8, 12}};
    const int cuts_one[1][4] = {{0, 0, 0, 0}};
    const int cuts_wonly[2][4] = {{0, 0, 0, 0}, {6, 10, 0, 0}};
    const int cuts_honly[2][4] = {{0, 0, 0, 0}, {0, 0, 8, 8}};

    for (int hevc = 0; hevc < 2; hevc++) {
        make_tiny(at(tiny, "stsd_tiny.mp4"), hevc, GROUPS, 0, 12800);
        cut_edges(tiny, at(whole, "stsd_whole.ts"), hevc, UNCUT);
        cut_edges(tiny, at(cut, "stsd_cut.ts"), hevc, INSIDE);
        cut_edges(tiny, at(third, "stsd_third.ts"), hevc, THIRD);
        cut_edges(tiny, at(wcut, "stsd_wcut.ts"), hevc, WCUT);
        cut_edges(tiny, at(hcut, "stsd_hcut.ts"), hevc, HCUT);
        CHECK(unlink(tiny) == 0);
        seen_t all;
        look_at(whole, 0, 1, &all);
        EQ(all.n, SHOWN);

        go_on(at(shrink_ts, "stsd_shrink.ts"), (recording_t){.a = whole, .b = cut});
        go_on(at(grow_ts, "stsd_grow.ts"), (recording_t){.a = cut, .b = whole});
        go_on(at(rest_ts, "stsd_rest.ts"), (recording_t){.a = cut, .b = whole});
        go_on(at(three_ts, "stsd_three.ts"), (recording_t){.a = whole, .b = rest_ts});
        go_on(at(rest3_ts, "stsd_rest3.ts"), (recording_t){.a = cut, .b = third});
        go_on(at(distinct3_ts, "stsd_distinct3.ts"), (recording_t){.a = whole, .b = rest3_ts});
        go_on(at(w_ts, "stsd_wonly.ts"), (recording_t){.a = whole, .b = wcut});
        go_on(at(h_ts, "stsd_honly.ts"), (recording_t){.a = whole, .b = hcut});
        int64_t actual = 0;
        EQ(copy(shrink_ts, at(shrink_mkv, "stsd_shrink.mkv"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);

        // 1. Core matrix: shrink (TS + MKV), grow, A->B->A, A->B->C across 5 modes, plus re-copy.
        const struct {
            const char *src;
            int n_parts;
            int n_unique;
            const int (*cuts)[4];
        } cases[] = {
            {shrink_ts, 2, 2, cuts_shrink},
            {shrink_mkv, 2, 2, cuts_shrink},
            {grow_ts, 2, 2, cuts_grow},
            {three_ts, 3, 2, cuts_three},
            {distinct3_ts, 3, 3, cuts_distinct3},
        };
        for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            for (int mode = 0; mode < 5; mode++) {
                const char *ext = (mode == 2 || mode == 4) ? "stsd_out.mov" : "stsd_out.mp4";
                at(to, ext);
                if (mode >= 3) {
                    EQ(tc_one(cases[c].src, 0, 0, (tc_out_t){.path = to, .video = "copy"}), 0);
                } else {
                    int64_t h = mode == 1
                                    ? pion_ffmpeg_remux_open(to, (int64_t)strlen(to), "", 0, PION_FFMPEG_COPY_ALL, NULL, 0,
                                                             PION_FFMPEG_INDEX_FIRST)
                                    : remuxer(to, PION_FFMPEG_COPY_ALL);
                    CHECK(h > 0);
                    EQ(add(h, cases[c].src, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                    EQ(run(h), 0);
                    EQ(pion_ffmpeg_remux_close(h), 0);
                }
                check_stsd_out(to, hevc, &all, cases[c].n_parts, cases[c].n_unique, cases[c].cuts, 0, since8);

                if (c == 0 && (mode == 0 || mode == 3)) {
                    at(again, "stsd_again.mp4");
                    if (mode == 0) {
                        EQ(copy(to, again, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                    } else {
                        EQ(tc_one(to, 0, 0, (tc_out_t){.path = again, .video = "copy"}), 0);
                    }
                    check_stsd_out(again, hevc, &all, 2, 2, cuts_shrink, 0, since8);
                    CHECK(unlink(again) == 0);
                }
                CHECK(unlink(to) == 0);
            }
        }

        // 2. Width-only (64x64 -> 48x64) and height-only (64x64 -> 64x48) size changes.
        at(to, "stsd_wonly.mp4");
        EQ(copy(w_ts, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        check_stsd_out(to, hevc, &all, 2, 2, cuts_wonly, 0, since8);
        CHECK(unlink(to) == 0);

        at(to, "stsd_honly.mp4");
        EQ(copy(h_ts, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        check_stsd_out(to, hevc, &all, 2, 2, cuts_honly, 0, since8);
        CHECK(unlink(to) == 0);

        // 3. Cut starting at/behind the size change: header is still Part 1 (64x64), first packet is Part 2 (48x52).
        at(to, "stsd_cut_part2.mp4");
        EQ(copy(shrink_ts, to, SHOWN * INT64_C(40000), PION_FFMPEG_UNKNOWN, &actual), 0);
        {
            seen_t s;
            look_at(to, 0, 1, &s);
            EQ(s.n, SHOWN);
            for (int k = 0; k < s.n; k++) {
                is_part(&s, k, &all, k, INSIDE);
            }
            unsee(&s);
            // All samples in the cut point to stsd entry 2, so mov demuxer emits 0 NEW_EXTRADATA transitions,
            // while stsd itself has both descriptions (64x64 and 48x52) on FFmpeg >= 8.0.
            EQ(more_headers(to), 0);
            int w[4] = {0}, h[4] = {0};
            int n = read_stsd_sizes(to, w, h, 4);
            EQ(n, since8 ? 2 : 1);
            EQ(w[0], 64);
            EQ(h[0], 64);
            if (since8) {
                EQ(w[1], 48);
                EQ(h[1], 52);
            }
        }
        CHECK(unlink(to) == 0);

        // 4. Unspecified SAR (64x48 -> 48x64): `stsd_before_trailer` sets 1:1 so `pasp` prevents stretching and join works.
        make_tiny_nosar(at(tiny, "stsd_nosar.mp4"), hevc);
        cut_edges(tiny, at(aux, "stsd_nosar_a.ts"), hevc, LAND);
        cut_edges(tiny, at(aux2, "stsd_nosar_b.ts"), hevc, PORT);
        CHECK(unlink(tiny) == 0);
        go_on(at(aux3, "stsd_nosar_rot.ts"), (recording_t){.a = aux, .b = aux2});
        // Copy via Remuxer MP4, Remuxer MOV, Transcoder MP4 + re-copy + join behind single-size 64x48 MP4.
        for (int m = 0; m < 3; m++) {
            at(to, m == 1 ? "stsd_nosar_out.mov" : "stsd_nosar_out.mp4");
            if (m == 2) {
                EQ(tc_one(aux3, 0, 0, (tc_out_t){.path = to, .video = "copy"}), 0);
            } else {
                EQ(copy(aux3, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            }
            check_upright_sar(to, since8, SHOWN, 64, 48, SHOWN, 48, 64);
            if (m == 0) {
                // Re-copy preserves 1:1 SAR and sizes.
                at(again, "stsd_nosar_again.mp4");
                EQ(copy(to, again, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                check_upright_sar(again, since8, SHOWN, 64, 48, SHOWN, 48, 64);
                CHECK(unlink(again) == 0);

                // Join behind a single-size unspecified-SAR 64x48 MP4 must succeed (not -10033).
                char first_mp4[512], joined_mp4[512];
                EQ(copy(aux, at(first_mp4, "stsd_nosar_first.mp4"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                int64_t jh = remuxer(at(joined_mp4, "stsd_nosar_joined.mp4"), PION_FFMPEG_COPY_ALL);
                EQ(add(jh, first_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                EQ(add(jh, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                EQ(run(jh), 0);
                EQ(pion_ffmpeg_remux_close(jh), 0);
                check_upright_sar(joined_mp4, since8, 2 * SHOWN, 64, 48, SHOWN, 48, 64);
                CHECK(unlink(first_mp4) == 0 && unlink(joined_mp4) == 0);
            }
            CHECK(unlink(to) == 0);
        }
        CHECK(unlink(aux) == 0 && unlink(aux2) == 0 && unlink(aux3) == 0);

        // 5. Non-4-byte (2-byte) NAL length prefix from MKV and MP4 into MP4, MOV, and Transcoder.
        make_prefixed_film(shrink_ts, at(aux, "stsd_len2.mkv"), hevc, 2);
        make_prefixed_film(shrink_ts, at(aux2, "stsd_len2.mp4"), hevc, 2);
        for (int s = 0; s < 2; s++) {
            const char *src = s == 0 ? aux : aux2;
            for (int m = 0; m < 3; m++) {
                at(to, m == 1 ? "stsd_len2_out.mov" : "stsd_len2_out.mp4");
                if (m == 2) {
                    EQ(tc_one(src, 0, 0, (tc_out_t){.path = to, .video = "copy"}), 0);
                } else {
                    EQ(copy(src, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                }
                seen_t dec;
                look_at(to, 0, 1, &dec);
                EQ(dec.n, 2 * SHOWN);
                for (int k = 0; k < dec.n; k++) {
                    is_part(&dec, k, &all, k % SHOWN, cuts_shrink[k / SHOWN]);
                }
                unsee(&dec);
                EQ(more_headers(to), since8 ? 1 : 0);
                int w[4] = {0}, h[4] = {0}, lm1[4] = {0};
                int n = read_stsd_track(to, 0, w, h, lm1, 4);
                EQ(n, since8 ? 2 : 1);
                EQ(w[0], 64);
                EQ(h[0], 64);
                EQ(lm1[0], 1);
                if (since8) {
                    EQ(w[1], 48);
                    EQ(h[1], 52);
                    EQ(lm1[1], 1);
                }
                EQ(has_inband_ps_len(to, hevc, SHOWN, 2), 1);
                CHECK(unlink(to) == 0);
            }
        }
        CHECK(unlink(aux) == 0 && unlink(aux2) == 0);

        // 6. Old parameter sets prepended ahead of new ones (as `hevc_mp4toannexb` produces): entry 1 gets new size (48x52).
        {
            uint8_t old_ps[512];
            int old_len = grab_leading_ps(whole, hevc, old_ps, (int)sizeof(old_ps), 0);
            make_mutated_join(whole, cut, at(aux, "stsd_oldnew.ts"), hevc, old_ps, old_len, 0);
            at(to, "stsd_oldnew.mp4");
            EQ(copy(aux, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            check_stsd_out(to, hevc, &all, 2, 2, cuts_shrink, 0, since8);
            CHECK(unlink(aux) == 0 && unlink(to) == 0);
        }

        // 7. 70-part alternating A <-> B stream: cap counts distinct descriptions, not total switches (> 64 switches all work).
        make_alternating_ts(whole, cut, at(aux, "stsd_alt70.ts"), 70);
        at(to, "stsd_alt70.mp4");
        EQ(copy(aux, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        {
            int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
            int64_t info[16] = {0};
            int64_t rh = pion_ffmpeg_reader_open(to, (int64_t)strlen(to), cfg);
            CHECK(rh > 0);
            uint8_t *rgba = NULL;
            int got = 0;
            while (pion_ffmpeg_reader_next(rh, &rgba, info) > 0) {
                EQ(info[3], (got & 1) ? 48 : 64);
                EQ(info[4], (got & 1) ? 52 : 64);
                got++;
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 70);
            EQ(pion_ffmpeg_reader_close(rh), 0);
            EQ(more_headers(to), since8 ? 69 : 0);
            int w[4] = {0}, h[4] = {0};
            int n = read_stsd_sizes(to, w, h, 4);
            CHECK(since8 ? (n >= 2 && n <= 3) : (n == 1));
            EQ(w[0], 64);
            EQ(h[0], 64);
            if (since8) {
                EQ(w[1], 48);
                EQ(h[1], 52);
            }
        }
        CHECK(unlink(aux) == 0 && unlink(to) == 0);

        // 8. Fragmented MP4 modes stay single-stsd (including deferred moov `frag_duration` & `delay_moov`);
        //    `hybrid_fragmented` (FFmpeg >= 8.0) writes a classic moov and DOES emit the second stsd.
        static const char *const FRAG_OPTS[] = {
            "movflags=+frag_keyframe+empty_moov\n",
            "movflags=+frag_keyframe+delay_moov\n",
            "frag_duration=10000000\n",
        };
        for (size_t fo = 0; fo < sizeof(FRAG_OPTS) / sizeof(FRAG_OPTS[0]); fo++) {
            at(to, "stsd_frag.mp4");
            int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
            EQ(pion_ffmpeg_remux_options(h, FRAG_OPTS[fo], (int64_t)strlen(FRAG_OPTS[fo])), 0);
            EQ(add(h, shrink_ts, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            check_stsd_out(to, hevc, &all, 2, 2, cuts_shrink, 1, since8);
            CHECK(unlink(to) == 0);
        }
        if (since8) {
            at(to, "stsd_hybrid.mp4");
            int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
            EQ(pion_ffmpeg_remux_options(h, NAMES("movflags=+hybrid_fragmented+frag_keyframe\n") - 1), 0);
            EQ(add(h, shrink_ts, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            check_stsd_out(to, hevc, &all, 2, 2, cuts_shrink, 0, since8);
            CHECK(unlink(to) == 0);
        }

        // 9. Multiple video tracks: track 0 single-size, track 1 size-changing (mends the 2nd `trak` in Remuxer & Transcoder).
        {
            int64_t th = pion_ffmpeg_transcode_open(1), info[4];
            EQ(tc_output(th, &(tc_out_t){.path = at(aux, "stsd_two_v.ts"), .video = "copy", .maps = {"0:v", "1:v"}}), 0);
            EQ(tc_input(th, whole, 0, 0), 0);
            EQ(tc_input(th, shrink_ts, 0, 0), 0);
            EQ(tc_start(th, ""), 0);
            EQ(tc_steps(th, info), 0);
            EQ(pion_ffmpeg_transcode_close(th), 0);
            for (int mode = 0; mode < 2; mode++) {
                at(to, "stsd_two_v.mp4");
                if (mode == 0) {
                    EQ(copy(aux, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                } else {
                    EQ(tc_one(aux, 0, 0, (tc_out_t){.path = to, .video = "copy", .maps = {"0:v:0", "0:v:1"}}), 0);
                }
                int w0[4] = {0}, h0[4] = {0}, w1[4] = {0}, h1[4] = {0};
                EQ(read_stsd_track(to, 0, w0, h0, NULL, 4), 1);
                EQ(w0[0], 64);
                EQ(h0[0], 64);
                int n1 = read_stsd_track(to, 1, w1, h1, NULL, 4);
                EQ(n1, since8 ? 2 : 1);
                EQ(w1[0], 64);
                EQ(h1[0], 64);
                if (since8) {
                    EQ(w1[1], 48);
                    EQ(h1[1], 52);
                }
                CHECK(unlink(to) == 0);
            }
            CHECK(unlink(aux) == 0);
        }

        // 10. Edge cases: missing PPS, reversed parameter-set order, endless HEVC SPS, and `SETS_TAKEN` (`remove=1`).
        {
            uint8_t ps[512];
            // 10a. Missing PPS in Part 2 -> no second stsd emitted.
            int len = grab_leading_ps(cut, hevc, ps, (int)sizeof(ps), 1);
            make_mutated_join(whole, cut, at(aux, "stsd_nopps.ts"), hevc, ps, len, 1);
            at(to, "stsd_nopps.mp4");
            EQ(copy(aux, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(more_headers(to), 0);
            CHECK(unlink(aux) == 0 && unlink(to) == 0);

            // 10b. Reversed parameter-set order in Part 2 (PPS before SPS [before VPS]) -> canonicalized in stsd entry 1.
            if (since8) {
                len = grab_leading_ps(cut, hevc, ps, (int)sizeof(ps), 2);
                make_mutated_join(whole, cut, at(aux, "stsd_revps.ts"), hevc, ps, len, 1);
                at(to, "stsd_revps.mp4");
                EQ(copy(aux, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                EQ(more_headers(to), 1);
                int w[4] = {0}, h[4] = {0};
                EQ(read_stsd_sizes(to, w, h, 4), 2);
                EQ(w[0], 64);
                EQ(h[0], 64);
                EQ(w[1], 48);
                EQ(h[1], 52);
                CHECK(unlink(aux) == 0 && unlink(to) == 0);
            }

            // 10c. Endless HEVC SPS in Part 2 -> rejected cleanly without hanging (`more_headers == 0`).
            if (hevc) {
                sps_t es;
                make_sps(&es, 0, 5);
                uint8_t endless_buf[256];
                int el = put_unit(endless_buf, SPS, 0, es.b.at, (es.from + 7) / 8, 0);
                int el_chk = el;
                EQ(pion_ffmpeg_test_endless(endless_buf, &el_chk), 1);
                int gl = grab_leading_ps(cut, 1, ps, (int)sizeof(ps), 0);
                CHECK(gl + el <= (int)sizeof(ps));
                memcpy(ps + gl, endless_buf, (size_t)el);
                make_mutated_join(whole, cut, at(aux, "stsd_endless.ts"), 1, ps, gl + el, 1);
                at(to, "stsd_endless.mp4");
                EQ(copy(aux, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                EQ(more_headers(to), 0);
                CHECK(unlink(aux) == 0 && unlink(to) == 0);

                // 10d. `SETS_TAKEN` (`extract_extradata=remove=1`) left to FFmpeg + `sets_beside`.
                if (since8) {
                    at(to, "stsd_taken.mp4");
                    EQ(copy_with(shrink_ts, to, PION_FFMPEG_COPY_ALL, "v", "extract_extradata=remove=1"), 0);
                    seen_t dec;
                    look_at(to, 0, 1, &dec);
                    EQ(dec.n, 2 * SHOWN);
                    for (int k = 0; k < dec.n; k++) {
                        is_part(&dec, k, &all, k % SHOWN, cuts_shrink[k / SHOWN]);
                    }
                    unsee(&dec);
                    EQ(more_headers(to), 1);
                    int w[4] = {0}, h[4] = {0};
                    EQ(read_stsd_sizes(to, w, h, 4), 2);
                    EQ(w[1], 48);
                    EQ(h[1], 52);
                    CHECK(unlink(to) == 0);
                }
            }
        }

        // 11. Single-size stream stays single-stsd (no spurious second entry).
        at(to, "stsd_one.mp4");
        EQ(copy(whole, to, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        check_stsd_out(to, hevc, &all, 1, 1, cuts_one, 0, since8);
        CHECK(unlink(to) == 0);

        unsee(&all);
        CHECK(unlink(whole) == 0 && unlink(cut) == 0 && unlink(third) == 0 && unlink(wcut) == 0 && unlink(hcut) == 0 &&
              unlink(shrink_ts) == 0 && unlink(grow_ts) == 0 && unlink(rest_ts) == 0 && unlink(three_ts) == 0 &&
              unlink(rest3_ts) == 0 && unlink(distinct3_ts) == 0 && unlink(w_ts) == 0 && unlink(h_ts) == 0 &&
              unlink(shrink_mkv) == 0);
    }
    printf("ok MP4/MOV second stsd on mid-stream size change\n");
}
#endif
