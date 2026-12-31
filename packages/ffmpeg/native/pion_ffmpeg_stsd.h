// Second sample descriptions (`stsd`) with their own width and height when an H.264 or HEVC stream changes size on the way
// into an MP4 or MOV: a part of pion_ffmpeg.c, included behind `pion_ffmpeg_sets.h`.
//
// Apple's players stop or fail at a mid-stream size change unless a new `stsd` description describes the new size, and FFmpeg's
// MP4/MOV muxer (from 8.0 on, which writes multiple `stsd` entries on `AV_PKT_DATA_NEW_EXTRADATA`) writes the first stream's
// width and height into every entry, making Apple's players crop or stretch every picture behind the change to the first size.
// Keeping parameter sets in-band in the packets as well lets Android's players (which read every `stsd` entry and keep the last
// one for the whole track) decode the opening part when the source carries its opening sets in the packets too.

static int stsd_is_fragmented(AVFormatContext *fmt, int has_outlet) {
    if (has_outlet || fmt->pb == NULL || (fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) == 0 ||
        av_match_name(fmt->oformat->name, "ismv")) {
        return 1;
    }
    if (fmt->priv_data != NULL) {
        // `hybrid_fragmented` writes a full classic `moov` at trailer time even when paired with `frag_keyframe` / `frag_duration`,
        // so multiple `stsd` entries work and should not be suppressed.
        if (av_opt_flag_is_set(fmt->priv_data, "movflags", "hybrid_fragmented") > 0) {
            return 0;
        }
        static const char *const FLAGS[] = {
            "frag_keyframe", "frag_custom", "frag_every_frame",
            "empty_moov", "delay_moov", "separate_moof", "default_base_moof", "dash", "cmaf",
        };
        for (size_t i = 0; i < sizeof(FLAGS) / sizeof(FLAGS[0]); i++) {
            if (av_opt_flag_is_set(fmt->priv_data, "movflags", FLAGS[i]) > 0) {
                return 1;
            }
        }
        int64_t v = 0;
        if ((av_opt_get_int(fmt->priv_data, "frag_duration", 0, &v) >= 0 && v > 0) ||
            (av_opt_get_int(fmt->priv_data, "frag_size", 0, &v) >= 0 && v > 0)) {
            return 1;
        }
    }
    return 0;
}

// Shown size from the LAST valid layer-0 SPS before the first VCL slice in `data`.
// Using the last SPS handles filters like `hevc_mp4toannexb` that prepend the initial stream's parameter sets ahead of newer
// in-band parameter sets already present in the packet.
static int stsd_shown_last(int hevc, int prefix, const uint8_t *data, int size, int64_t shown[5]) {
    const uint8_t *p = data, *end = data + size, *at;
    int n = 0, found = 0;
    while ((at = sets_next(prefix, &p, end, &n)) != NULL) {
        if (n < 2) {
            continue;
        }
        int kind = hevc ? (AV_RB16(at) >> 3 & 0xfff) : (at[0] & 31);
        if (hevc ? kind < (32 << 6) : (kind >= 1 && kind <= 5)) {
            break;
        }
        if (kind == (hevc ? (33 << 6) : 7)) {
            bsf_bits_t b = {.at = at, .end = at + n, .more = 1};
            int64_t cur[5] = {0};
            if (hevc ? bsf_hevc_shown(&b, cur) : bsf_h264_shown(&b, cur)) {
                memcpy(shown, cur, sizeof(cur));
                found = 1;
            }
        }
    }
    return found;
}

// Shown size from the LAST valid layer-0 SPS in an `avcC`/`hvcC` or Annex B codec header.
static int stsd_header_shown_last(int hevc, const uint8_t *p, int64_t n, int64_t shown[5]) {
    int64_t head = hevc ? 23 : 6;
    if (p == NULL || n <= head || (hevc ? p[0] == 0 && p[1] == 0 && p[2] <= 1 : p[0] != 1)) {
        return p != NULL && n > 0 && n <= INT_MAX && stsd_shown_last(hevc, 0, p, (int)n, shown);
    }
    const uint8_t *end = p + n;
    int kinds = hevc ? p[22] : 1, sets = hevc ? 0 : p[5] & 31, found = 0;
    p += head;
    for (; kinds > 0; kinds--) {
        if (hevc) {
            if (end - p < 3) {
                break;
            }
            sets = AV_RB16(p + 1);
            p += 3;
        }
        for (; sets > 0; sets--) {
            if (end - p < 2 || end - p - 2 < AV_RB16(p)) {
                return found;
            }
            int len = 2 + AV_RB16(p);
            int64_t cur[5] = {0};
            if (bsf_shown(hevc, 2, p, len, 0, cur)) {
                memcpy(shown, cur, sizeof(cur));
                found = 1;
            }
            p += len;
        }
    }
    return found;
}

// Called right after `avformat_write_header` (once muxer options have taken effect).
static void stsd_init(AVFormatContext *fmt, const AVStream *st, int has_outlet, stsd_lane_t *s) {
    *s = (stsd_lane_t){0};
    const AVCodecParameters *par = st->codecpar;
    if (!is_mov(fmt->oformat) || (par->codec_id != AV_CODEC_ID_H264 && par->codec_id != AV_CODEC_ID_HEVC)) {
        return;
    }
    s->active = 1;
    s->frag = stsd_is_fragmented(fmt, has_outlet);
    const int hevc = par->codec_id == AV_CODEC_ID_HEVC;
    int64_t shown[5] = {0};
    if (stsd_header_shown_last(hevc, par->extradata, par->extradata_size, shown)) {
        s->w = shown[0];
        s->h = shown[1];
    }
}

// Called right before `av_write_trailer`.
// When a multi-stsd track has no declared pixel aspect ratio, set 1:1 on `codecpar` so `movenc` writes a `pasp` box into every
// `stsd` entry; otherwise FFmpeg's MP4 demuxer derives track SAR from `tkhd` (first size) divided by the last `stsd` entry's size
// and stretches the entire film in FFmpeg-based players.
static void stsd_before_trailer(const AVOutputFormat *of, AVStream *st, const stsd_lane_t *s) {
#if LIBAVFORMAT_VERSION_MAJOR > 61
    if (s->multi && !s->frag && is_mov(of) &&
        (st->codecpar->sample_aspect_ratio.num <= 0 || st->codecpar->sample_aspect_ratio.den <= 0)) {
        AVRational sar = st->sample_aspect_ratio.num > 0 && st->sample_aspect_ratio.den > 0
                             ? st->sample_aspect_ratio
                             : (AVRational){1, 1};
        st->codecpar->sample_aspect_ratio = sar;
    }
#else
    (void)of;
    (void)st;
    (void)s;
#endif
}

#if LIBAVFORMAT_VERSION_MAJOR > 61
// Finds the `avcC` or `hvcC` child box inside a one-track empty MP4 in memory.
static int64_t stsd_box_at(const mp4_io_t *film, uint32_t want, int64_t *end) {
    const struct {
        uint32_t tag;
        int skip;
    } way[] = {
        {MKBETAG('m', 'o', 'o', 'v'), 0}, {MKBETAG('t', 'r', 'a', 'k'), 0}, {MKBETAG('m', 'd', 'i', 'a'), 0},
        {MKBETAG('m', 'i', 'n', 'f'), 0}, {MKBETAG('s', 't', 'b', 'l'), 0}, {MKBETAG('s', 't', 's', 'd'), 8},
        {0, 78},                          {want, 0},
    };
    int64_t at = 0;
    *end = film->size;
    for (size_t i = 0; i < sizeof(way) / sizeof(way[0]);) {
        uint32_t tag;
        int64_t body, next;
        if (!mp4_read_box(film, at, *end, &tag, &body, &next)) {
            return -1;
        }
        if (way[i].tag == 0 || way[i].tag == tag) {
            at = body + way[i++].skip;
            *end = next;
        } else {
            at = next;
        }
    }
    return at;
}

// Builds a finished `avcC` (H.264) or `hvcC` (HEVC) record from Annex B parameter sets via FFmpeg's own MP4 muxer,
// preserving the source's NAL unit length prefix size (`1..4` bytes).
// Output is allocated with `av_mallocz` (suitable for `av_packet_add_side_data`).
static int stsd_config_record(int hevc, int prefix, const AVOutputFormat *of, const uint8_t *annexb, int annexb_len,
                              uint8_t **out, int *out_len) {
    *out = NULL;
    *out_len = 0;
    if (annexb == NULL || annexb_len <= 0 || annexb_len > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        return 0;
    }
    uint8_t *copy = av_mallocz((size_t)annexb_len + AV_INPUT_BUFFER_PADDING_SIZE);
    if (copy == NULL) {
        return AVERROR(ENOMEM);
    }
    memcpy(copy, annexb, (size_t)annexb_len);
    int copy_len = annexb_len;
    if (hevc && sets_any_endless(copy, &copy_len)) {
        av_free(copy);
        return 0;
    }
    const AVOutputFormat *mp4 = is_mov(of) ? of : av_guess_format("mp4", NULL, NULL);
    AVFormatContext *fmt = NULL;
    AVDictionary *how = NULL;
    int rc = mp4 == NULL ? AVERROR_MUXER_NOT_FOUND : avformat_alloc_output_context2(&fmt, mp4, NULL, NULL);
    AVStream *st = rc < 0 ? NULL : avformat_new_stream(fmt, NULL);
    if (rc >= 0 && st == NULL) {
        rc = AVERROR(ENOMEM);
    }
    if (rc >= 0) {
        st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        st->codecpar->codec_id = hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
        st->codecpar->codec_tag = hevc ? MKTAG('h', 'v', 'c', '1') : 0;
        st->codecpar->width = 64;
        st->codecpar->height = 64;
        st->codecpar->extradata = copy;
        st->codecpar->extradata_size = copy_len;
        copy = NULL; // owned by fmt now
    }
    rc = rc < 0 ? rc : av_dict_set(&how, "movflags", "empty_moov", 0);
    rc = rc < 0 ? rc : avio_open_dyn_buf(&fmt->pb);
    uint8_t *bytes = NULL;
    int bytes_len = 0;
    if (rc >= 0) {
        rc = avformat_write_header(fmt, &how);
        bytes_len = avio_close_dyn_buf(fmt->pb, &bytes);
        fmt->pb = NULL;
    }
    av_dict_free(&how);
    avformat_free_context(fmt);
    av_free(copy);
    int64_t end = 0;
    int64_t at = rc < 0 ? -1 : stsd_box_at(&(mp4_io_t){.mem = bytes, .size = bytes_len},
                                           hevc ? MKBETAG('h', 'v', 'c', 'C') : MKBETAG('a', 'v', 'c', 'C'), &end);
    int len = at >= 0 && end > at ? (int)(end - at) : 0;
    if (len > 0) {
        uint8_t *rec = av_mallocz((size_t)len + AV_INPUT_BUFFER_PADDING_SIZE);
        if (rec == NULL) {
            av_free(bytes);
            return AVERROR(ENOMEM);
        }
        memcpy(rec, bytes + at, (size_t)len);
        if (prefix >= 1 && prefix <= 4) {
            int off = hevc ? 21 : 4;
            if (len > off) {
                rec[off] = (uint8_t)((rec[off] & ~3u) | (unsigned)(prefix - 1));
            }
        }
        *out = rec;
        *out_len = len;
    }
    av_free(bytes);
    return rc == AVERROR(ENOMEM) ? rc : 0;
}

// Extracts the parameter-set ID (H.264: sps_id / pps_id; HEVC: vps_id / sps_id / pps_id).
// Returns -1 if the unit is truncated or out of range.
static int stsd_ps_id(int hevc, int nt, const uint8_t *at, int n) {
    if (hevc) {
        if (n < 3) {
            return -1;
        }
        bsf_bits_t b = {.at = at + 2, .end = at + n};
        if (nt == 32) {
            uint32_t id = bsf_u(&b, 4);
            return b.short_ ? -1 : (int)id;
        }
        if (nt == 33) {
            int layer = (AV_RB16(at) >> 3) & 63;
            if (layer > 0 && ((at[2] >> 1) & 7) == 7) {
                bsf_u(&b, 7);
            } else {
                bsf_hevc_head(&b);
            }
            uint32_t id = bsf_ue(&b);
            return b.short_ || id > 15 ? -1 : (int)id;
        }
        if (nt == 34) {
            uint32_t id = bsf_ue(&b);
            return b.short_ || id > 63 ? -1 : (int)id;
        }
        return -1;
    }
    if (n < 2) {
        return -1;
    }
    bsf_bits_t b = {.at = at + 1, .end = at + n};
    if (nt == 7) {
        bsf_u(&b, 24);
        uint32_t id = bsf_ue(&b);
        return b.short_ || id > 31 ? -1 : (int)id;
    }
    if (nt == 8) {
        uint32_t id = bsf_ue(&b);
        return b.short_ || id > 255 ? -1 : (int)id;
    }
    return -1;
}

typedef struct stsd_ps {
    const uint8_t *at;
    int n, kind, layer, id;
} stsd_ps_t;

// Collects leading parameter sets (H.264: SPS+PPS; HEVC: VPS+SPS+PPS) before the first VCL slice in `pkt`,
// deduplicating by `(kind, layer, id)` so that when old sets are prepended ahead of newer ones only the later set is kept.
// Formatted as Annex B in canonical order (`av_mallocz`). Leaves `*out == NULL` if sets are incomplete or too large.
static int stsd_collect_ps(int hevc, int prefix, const uint8_t *data, int size, uint8_t **out, int *out_len) {
    *out = NULL;
    *out_len = 0;
    const uint8_t *end = data + size;
    const int order[3] = {hevc ? 32 : 7, hevc ? 33 : 8, 34};
    const int n_kinds = hevc ? 3 : 2;
    stsd_ps_t list[64];
    int count = 0;
    const uint8_t *p = data, *at;
    int n = 0;
    while ((at = sets_next(prefix, &p, end, &n)) != NULL) {
        int nt = hevc ? ((at[0] >> 1) & 63) : (at[0] & 31);
        int is_vcl = hevc ? (nt < 32) : (nt >= 1 && nt <= 5);
        if (is_vcl) {
            break;
        }
        int kind = -1;
        for (int k = 0; k < n_kinds; k++) {
            if (nt == order[k]) {
                kind = k;
                break;
            }
        }
        if (kind < 0) {
            continue;
        }
        int id = stsd_ps_id(hevc, nt, at, n);
        if (id < 0) {
            continue;
        }
        int layer = hevc && n >= 2 ? ((AV_RB16(at) >> 3) & 63) : 0;
        for (int i = 0; i < count; i++) {
            if (list[i].kind == kind && list[i].layer == layer && list[i].id == id) {
                memmove(&list[i], &list[i + 1], (size_t)(count - 1 - i) * sizeof(list[0]));
                count--;
                break;
            }
        }
        if (count >= 64) {
            return 0;
        }
        list[count++] = (stsd_ps_t){.at = at, .n = n, .kind = kind, .layer = layer, .id = id};
    }
    int seen[3] = {0, 0, 0};
    int64_t total = 0;
    const int sps_k = hevc ? 1 : 0;
    for (int i = 0; i < count; i++) {
        if (list[i].kind != sps_k || list[i].layer == 0) {
            seen[list[i].kind] = 1;
        }
        total += 4 + (int64_t)list[i].n;
    }
    for (int k = 0; k < n_kinds; k++) {
        if (!seen[k]) {
            return 0;
        }
    }
    if (total <= 0 || total > 65536) {
        return 0;
    }
    uint8_t *buf = av_mallocz((size_t)total + AV_INPUT_BUFFER_PADDING_SIZE);
    if (buf == NULL) {
        return AVERROR(ENOMEM);
    }
    int dst = 0;
    for (int k = 0; k < n_kinds; k++) {
        for (int i = 0; i < count; i++) {
            if (list[i].kind == k) {
                AV_WB32(buf + dst, 1);
                memcpy(buf + dst + 4, list[i].at, (size_t)list[i].n);
                dst += 4 + list[i].n;
            }
        }
    }
    *out = buf;
    *out_len = dst;
    return 0;
}

static uint64_t stsd_hash(const uint8_t *data, int len) {
    uint64_t h = UINT64_C(14695981039346656037);
    h = (h ^ (uint64_t)(uint32_t)len) * UINT64_C(1099511628211);
    for (int i = 0; i < len; i++) {
        h = (h ^ data[i]) * UINT64_C(1099511628211);
    }
    return h;
}
#endif

// Called right before `sets_turn` on each packet of a copied video stream.
// Tracks size changes and attaches `AV_PKT_DATA_NEW_EXTRADATA` (keeping parameter sets in-band) on non-fragmented MP4/MOV
// when FFmpeg >= 8.0 can write a second `stsd` description.
static int stsd_packet(const AVOutputFormat *of, const AVStream *st, int turn, stsd_lane_t *s, AVPacket *pkt) {
    (void)turn;
    const AVCodecParameters *par = st->codecpar;
    if (!s->active || !is_mov(of) || pkt->size <= 0 ||
        (par->codec_id != AV_CODEC_ID_H264 && par->codec_id != AV_CODEC_ID_HEVC)) {
        return 0;
    }
    const int hevc = par->codec_id == AV_CODEC_ID_HEVC;
    size_t side_n = 0;
    const uint8_t *side = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &side_n);
    if (side != NULL && side_n > 0) {
        s->multi = 1;
        int64_t shown[5] = {0};
        if (stsd_header_shown_last(hevc, side, (int64_t)side_n, shown)) {
            s->w = shown[0];
            s->h = shown[1];
        }
        return 0;
    }
#if LIBAVFORMAT_VERSION_MAJOR > 61
    if (s->frag || (hevc && turn == SETS_TAKEN)) {
        return 0;
    }
    const int prefix = !hevc ? unit_prefix(par) : turn > SETS_TURNED ? turn - SETS_TURNED : turn > 0 ? 0 : unit_prefix(par);
    int64_t shown[5] = {0};
    if (!stsd_shown_last(hevc, prefix, pkt->data, pkt->size, shown)) {
        return 0;
    }
    if (s->w <= 0) {
        s->w = shown[0];
        s->h = shown[1];
        return 0;
    }
    if (shown[0] == s->w && shown[1] == s->h) {
        return 0;
    }
    uint8_t *annexb = NULL;
    int annexb_len = 0;
    int rc = stsd_collect_ps(hevc, prefix, pkt->data, pkt->size, &annexb, &annexb_len);
    if (rc < 0 || annexb == NULL) {
        av_free(annexb);
        return rc;
    }
    if (hevc && sets_any_endless(annexb, &annexb_len)) {
        av_free(annexb);
        return 0;
    }
    uint8_t *header = annexb;
    int header_len = annexb_len;
    if (prefix > 0) {
        header = NULL;
        header_len = 0;
        rc = stsd_config_record(hevc, prefix, of, annexb, annexb_len, &header, &header_len);
        av_free(annexb);
        if (rc < 0 || header == NULL) {
            av_free(header);
            return rc;
        }
    }
    uint64_t hash = stsd_hash(header, header_len);
    int known = 0;
    for (int i = 0; i < s->n_descs; i++) {
        if (s->descs[i] == hash) {
            known = 1;
            break;
        }
    }
    if (!known && s->n_descs >= 64) {
        av_free(header);
        return 0;
    }
    rc = av_packet_add_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, header, (size_t)header_len);
    if (rc < 0) {
        av_free(header);
        return rc;
    }
    if (!known) {
        s->descs[s->n_descs++] = hash;
    }
    s->w = shown[0];
    s->h = shown[1];
    s->multi = 1;
#endif
    return 0;
}

#if !defined(__EMSCRIPTEN__)
static int stsd_fseek(FILE *f, int64_t off) {
#if defined(_WIN32)
    return _fseeki64(f, off, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}

static int64_t stsd_fsize(FILE *f) {
#if defined(_WIN32)
    return _fseeki64(f, 0, SEEK_END) == 0 ? (int64_t)_ftelli64(f) : -1;
#else
    return fseeko(f, 0, SEEK_END) == 0 ? (int64_t)ftello(f) : -1;
#endif
}

static int stsd_read_at(FILE *f, int64_t size, int64_t pos, uint8_t *buf, int n) {
    return pos >= 0 && n >= 0 && pos <= size - n && stsd_fseek(f, pos) && fread(buf, 1, (size_t)n, f) == (size_t)n;
}

static int stsd_read_box(FILE *f, int64_t limit, int64_t pos, uint32_t *type, int64_t *body, int64_t *end) {
    if (pos < 0 || pos > limit - 8) {
        return 0;
    }
    uint8_t hdr[16];
    if (!stsd_read_at(f, limit, pos, hdr, 8)) {
        return 0;
    }
    uint64_t size = AV_RB32(hdr);
    uint32_t tag = AV_RB32(hdr + 4);
    int64_t hdr_len = 8;
    if (size == 1) {
        if (pos > limit - 16 || !stsd_read_at(f, limit, pos + 8, hdr + 8, 8)) {
            return 0;
        }
        size = AV_RB64(hdr + 8);
        hdr_len = 16;
        if (size < 16) {
            return 0;
        }
    } else if (size == 0) {
        size = (uint64_t)(limit - pos);
    } else if (size < 8) {
        return 0;
    }
    if (size > (uint64_t)(limit - pos)) {
        return 0;
    }
    *type = tag;
    *body = pos + hdr_len;
    *end = pos + (int64_t)size;
    return 1;
}

static int stsd_find_child(FILE *f, int64_t from, int64_t limit, uint32_t want, int64_t *body, int64_t *end) {
    for (int64_t pos = from, next = 0; pos < limit; pos = next) {
        uint32_t tag = 0;
        if (!stsd_read_box(f, limit, pos, &tag, body, &next) || next <= pos) {
            return 0;
        }
        if (tag == want) {
            *end = next;
            return 1;
        }
    }
    return 0;
}

// Rewrites the 16-bit width/height of every additional H.264/HEVC `stsd` description (`entry >= 1`) in-place
// from its own `avcC`/`hvcC` SPS, since FFmpeg writes entry 0's width and height into all of them.
static int stsd_fix_trak(FILE *f, int64_t fsize, int64_t t_body, int64_t t_end) {
    int64_t b = t_body, e = t_end;
    const uint32_t path[4] = {
        MKBETAG('m', 'd', 'i', 'a'), MKBETAG('m', 'i', 'n', 'f'),
        MKBETAG('s', 't', 'b', 'l'), MKBETAG('s', 't', 's', 'd'),
    };
    for (int i = 0; i < 4; i++) {
        if (!stsd_find_child(f, b, e, path[i], &b, &e)) {
            return 0;
        }
    }
    uint8_t head[8];
    if (e - b < 8 || !stsd_read_at(f, fsize, b, head, 8)) {
        return 0;
    }
    uint32_t count = AV_RB32(head + 4);
    if (count <= 1 || count > 1024) {
        return 0;
    }
    int64_t pos = b + 8;
    for (uint32_t k = 0; k < count && pos < e; k++) {
        uint32_t etag = 0;
        int64_t ebody = 0, eend = 0;
        if (!stsd_read_box(f, e, pos, &etag, &ebody, &eend) || eend <= pos) {
            break;
        }
        pos = eend;
        if (k == 0 || eend - ebody <= 78) {
            continue;
        }
        int hevc = etag == MKBETAG('h', 'v', 'c', '1') || etag == MKBETAG('h', 'e', 'v', '1');
        int h264 = etag == MKBETAG('a', 'v', 'c', '1') || etag == MKBETAG('a', 'v', 'c', '3');
        if (!hevc && !h264) {
            continue;
        }
        int64_t cbody = 0, cend = 0;
        uint32_t ctag = hevc ? MKBETAG('h', 'v', 'c', 'C') : MKBETAG('a', 'v', 'c', 'C');
        if (!stsd_find_child(f, ebody + 78, eend, ctag, &cbody, &cend)) {
            continue;
        }
        int64_t clen = cend - cbody;
        if (clen <= 0 || clen > 65536) {
            continue;
        }
        uint8_t *buf = malloc((size_t)clen);
        if (buf == NULL) {
            return AVERROR(ENOMEM);
        }
        int ok = stsd_read_at(f, fsize, cbody, buf, (int)clen);
        int64_t shown[5] = {0};
        if (ok && stsd_header_shown_last(hevc, buf, clen, shown) &&
            shown[0] >= 1 && shown[0] <= 65535 && shown[1] >= 1 && shown[1] <= 65535) {
            uint8_t wh[4];
            AV_WB16(wh, (uint16_t)shown[0]);
            AV_WB16(wh + 2, (uint16_t)shown[1]);
            if (!stsd_fseek(f, ebody + 24) || fwrite(wh, 1, 4, f) != 4) {
                free(buf);
                return AVERROR(EIO);
            }
        }
        free(buf);
    }
    return 0;
}

static int stsd_fix_file(const char *path) {
    if (path == NULL || path[0] == 0) {
        return 0;
    }
#if defined(_WIN32)
    wchar_t *w = wide(path);
    FILE *f = w == NULL ? NULL : _wfopen(w, L"r+b");
    free(w);
#else
    FILE *f = fopen(path, "r+b");
#endif
    if (f == NULL) {
        return AVERROR(errno ? errno : EIO);
    }
    int64_t fsize = stsd_fsize(f);
    int rc = 0;
    int64_t mbody = 0, mend = 0;
    if (fsize > 0 && stsd_find_child(f, 0, fsize, MKBETAG('m', 'o', 'o', 'v'), &mbody, &mend)) {
        for (int64_t pos = mbody, next = 0; rc >= 0 && pos < mend; pos = next) {
            uint32_t tag = 0;
            int64_t tbody = 0;
            if (!stsd_read_box(f, mend, pos, &tag, &tbody, &next) || next <= pos) {
                break;
            }
            if (tag == MKBETAG('t', 'r', 'a', 'k')) {
                rc = stsd_fix_trak(f, fsize, tbody, next);
            }
        }
    }
    if (fclose(f) != 0 && rc >= 0) {
        rc = AVERROR(errno ? errno : EIO);
    }
    return rc;
}
#else
static int stsd_fix_file(const char *path) { return (void)path, 0; }
#endif
