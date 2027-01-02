// Subtitles that are pictures (PGS, DVD, DVB, XSUB): a part of pion_ffmpeg.c, included there once, behind the readers
// and the filters whose handles, clock and frames it uses.
//
// A reader that has these decodes nothing else. What it reads is a row of sets: from its time on, a set takes the place
// of all that was on before, and one without a picture only clears. So the end of a picture is known once the next set
// was read (`now` waits for that), unless its format names one.
//
// FFmpeg's decoders pass over some damage without a word, so `look` looks at the segments of a packet itself.

#define BITMAP_CELLS 5 // of each rectangle: x, y, width, height, forced
#define BITMAP_BACK_US 10000000 // how far back a seek looks first for what is on, and how far ahead for its time
#define FOREVER_US (INT64_C(1) << 50) // 35 years

// What is on from `start_us` until `end_us` (UNKNOWN: until the next set). Without rectangles nothing is.
typedef struct bitmap_set {
    int64_t start_us, end_us;
    int w, h; // of what the places are in
    int n;
    uint8_t *data; // the cells of all rectangles, then their RGBA
    int64_t size;
} bitmap_set_t;

typedef struct bitmaps {
    int stream;
    AVCodecContext *ctx;
    int transfer;
    int canvas_w, canvas_h; // caller-supplied canvas size (`-canvas_size`); 0 = infer from stream/video
    bitmap_set_t now;  // the last set that shows something; its end may still come
    bitmap_set_t next; // read already, by a seek
    int has_next, held; // held: the reader's packet was not used yet
    int over;           // the input's end was read
    int whole;          // a set came that refers to none before it, so whatever is missing now is damage
    int part;           // of a set some came, but not its end; for DVD the bytes that are missing
    AVPacket *spu;      // DVD: what came of that one
    int skip;           // PGS: the rest of a damaged set
    int64_t from_us;    // what is over by then is left out
    int32_t failed;     // the last seek did, so nobody knows what would come now
} bitmaps_t;

static void set_free(bitmap_set_t *s) {
    free(s->data);
    memset(s, 0, sizeof(*s));
}

static void bitmaps_free(bitmaps_t *b) {
    if (b != NULL) {
        avcodec_free_context(&b->ctx);
        av_packet_free(&b->spu);
        set_free(&b->now);
        set_free(&b->next);
        free(b);
    }
}

static int is_bitmap_codec(enum AVCodecID id) {
    const AVCodecDescriptor *d = avcodec_descriptor_get(id);
    return d != NULL && (d->props & AV_CODEC_PROP_BITMAP_SUB) != 0;
}

static int32_t open_bitmap_decoder(const reader_t *r, const AVStream *st, int canvas_w, int canvas_h, AVCodecContext **out) {
    const AVCodec *codec = input_decoder_for(r, st);
    if (codec == NULL) {
        return no_decoder(st->codecpar->codec_id);
    }
    AVCodecContext *c = avcodec_alloc_context3(codec);
    int rc = c == NULL ? AVERROR(ENOMEM) : avcodec_parameters_to_context(c, st->codecpar);
    if (rc >= 0) {
        if (canvas_w > 0 && canvas_h > 0) {
            c->width = canvas_w;
            c->height = canvas_h;
        }
        c->pkt_timebase = st->time_base;
        c->err_recognition |= AV_EF_EXPLODE; // PGS otherwise leaves out what it cannot decode
        rc = avcodec_open2(c, codec, NULL);
    }
    if (rc < 0) {
        avcodec_free_context(&c);
        return input_decode_err(r, st, codec, status_of(rc));
    }
    *out = c;
    return 0;
}

// Forgets all that came so far. These decoders have no flush, so this takes a new one.
static int32_t bitmaps_reset(const reader_t *r, bitmaps_t *b) {
    AVCodecContext *c = NULL;
    int32_t st = open_bitmap_decoder(r, r->fmt->streams[b->stream], b->canvas_w, b->canvas_h, &c);
    if (st == 0) {
        avcodec_free_context(&b->ctx);
        b->ctx = c;
        av_packet_unref(b->spu);
        b->part = b->skip = b->whole = 0;
    }
    return st;
}

// What a packet is by its own segments.
typedef struct looked {
    int broken; // cut short, or lengths that do not fit
    int starts; // PGS and DVB: a set begins here
    int fresh;  // the set refers to nothing before it
    int any;    // DVB: there is a segment
    int ends;   // the set is complete with this packet, so the decoder has to give one
    int part;   // PGS and DVB: segments that wait for the end of their set
} looked_t;

static looked_t look_pgs(const uint8_t *p, int64_t n) {
    looked_t l = {0};
    int lost = 0; // a set that another one follows before its end
    while (n >= 3) {
        int type = p[0], len = AV_RB16(p + 1);
        if (len > n - 3) {
            break;
        }
        if (type == 0x16) { // presentation composition: size, rate, number, state
            lost |= l.part;
            l.starts = l.part = 1;
            l.fresh = len >= 8 && (p[3 + 7] & 0xC0) != 0;
        }
        l.ends |= type == 0x80;
        l.part &= type != 0x80;
        p += 3 + len;
        n -= 3 + len;
    }
    l.broken = n != 0 || lost;
    return l;
}

// All pages count, whichever service they belong to: FFmpeg's decoder takes them all as well.
static looked_t look_dvb(const uint8_t *p, int64_t n) {
    looked_t l = {0};
    while (n >= 6 && p[0] == 0x0F) {
        int type = p[1], len = AV_RB16(p + 4);
        if (len > n - 6) {
            break;
        }
        l.starts |= type == 0x10;
        l.fresh |= type == 0x10 && len >= 2 && (p[6 + 1] & 0x0C) != 0;
        l.ends |= type == 0x80;
        // Regions, colours and objects, and a page that names regions; one that names none is all there is.
        l.part = type != 0x80 && (l.part || (type >= 0x11 && type <= 0x13) || (type == 0x10 && len > 2));
        p += 6 + len;
        n -= 6 + len;
        l.any = 1;
    }
    l.broken = !l.any;
    for (; n > 0; n--) { // behind the last segment there is nothing but 0xFF; FFmpeg stops at anything else without a word
        l.broken |= *p++ != 0xFF;
    }
    return l;
}

// The length a DVD subtitle says it has.
static int64_t spu_size(const uint8_t *p, int64_t n) {
    return n < 6 ? INT64_MAX : AV_RB16(p) != 0 ? AV_RB16(p) : AV_RB32(p + 2);
}

// Makes a whole DVD subtitle opaque; 0 when that cannot be told.
static int spu_cover(uint8_t *p, int64_t n) {
    int big = AV_RB16(p) == 0; // HD DVD: offsets of 4 bytes
    int64_t head = big ? 6 : 4;
    int64_t at = big ? (n < 10 ? n : (int64_t)AV_RB32(p + 6)) : AV_RB16(p + 2);
    while (at >= 0 && at + head <= n) {
        int64_t next = big ? AV_RB32(p + at + 2) : AV_RB16(p + at + 2);
        for (int64_t i = at + head; i < n && p[i] != 0xFF;) {
            static const int sizes[] = {0, 0, 0, 2, 2, 6, 4};
            int c = p[i++];
            if (c == 7) { // how opaque parts of it are, which FFmpeg does not read, nor what follows
                return 0;
            }
            int size = c <= 6 ? sizes[c] : c == 0x83 ? 768 : c == 0x84 ? 256 : c == 0x85 ? 6 : c == 0x86 ? 8 : -1;
            if (size < 0 || size > n - i) {
                break;
            }
            if (c == 4 || c == 0x84) {
                memset(p + i, c == 4 ? 0xFF : 0, (size_t)size);
            }
            i += size;
        }
        if (next <= at) {
            break;
        }
        at = next;
    }
    return 1;
}

// Of a whole DVD subtitle FFmpeg gave nothing, which it does both for a damaged one and for one that is all
// transparent: whether it is the latter, so whether it gives a picture once all is opaque.
static int spu_is_clear(const AVStream *st, const AVPacket *pkt) {
    // One that only says how opaque the next ones are that do not say it themselves.
    static uint8_t opaque[14 + AV_INPUT_BUFFER_PADDING_SIZE] = {0, 14, 0, 4, 0, 0, 0, 4, 0x04, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    AVPacket *copy = av_packet_clone(pkt), *first = av_packet_alloc();
    AVCodecContext *c = NULL;
    int clear = 0;
    if (copy != NULL && first != NULL && av_packet_make_writable(copy) >= 0 && spu_cover(copy->data, copy->size) &&
        open_bitmap_decoder(NULL, st, 0, 0, &c) == 0) {
        AVSubtitle sub = {0};
        first->data = opaque;
        first->size = 14;
        avcodec_decode_subtitle2(c, &sub, &clear, first);
        avcodec_decode_subtitle2(c, &sub, &clear, copy);
        if (clear) {
            avsubtitle_free(&sub);
        }
    }
    avcodec_free_context(&c);
    av_packet_free(&first);
    av_packet_free(&copy);
    return clear;
}

// Puts the pieces of a DVD subtitle together, which Matroska may have as packets of their own, at the time of the first.
// 1 = the reader's packet is whole, 0 = more has to come.
static int32_t join_spu(reader_t *r, bitmaps_t *b, looked_t *l) {
    AVPacket *pkt = r->pkt;
    int64_t size = spu_size(pkt->data, pkt->size);
    // The rest of one never came, and this is the next: it is as long as it says, which a piece can only seem to be.
    if (b->part > 0 && size == pkt->size && (size > b->part || (pkt->pts != AV_NOPTS_VALUE && pkt->pts != b->spu->pts))) {
        av_packet_unref(b->spu);
        b->part = 0;
        b->held = 1;
        return AVERROR_INVALIDDATA;
    }
    int64_t left = (b->part > 0 ? b->part : size) - pkt->size;
    l->broken = left > UINT16_MAX; // so much is damage
    l->ends = 1;
    int rc = 0;
    if (b->part > 0) {
        int at = b->spu->size;
        rc = av_grow_packet(b->spu, pkt->size);
        if (rc >= 0) {
            memcpy(b->spu->data + at, pkt->data, (size_t)pkt->size);
            b->spu->flags |= pkt->flags;
            av_packet_unref(pkt);
            av_packet_move_ref(pkt, b->spu);
        }
    }
    b->part = left > 0 && !l->broken ? (int)left : 0;
    if (rc >= 0 && b->part > 0) {
        av_packet_move_ref(b->spu, pkt);
        return 0;
    }
    return rc < 0 ? status_of(rc) : 1;
}

// A colour of SDR as pictures of `transfer` have it: white is `SDR_WHITE`, the primaries become those of BT.2020.
static void to_hdr(int transfer, const uint8_t *from, uint8_t *to) {
    static const double wide[3][3] = {
        {0.627404, 0.329283, 0.043313}, {0.069097, 0.919540, 0.011362}, {0.016391, 0.088013, 0.895595}};
    double in[3], light[3];
    for (int i = 0; i < 3; i++) {
        in[i] = pow(from[i] / 255.0, 2.4); // BT.1886
    }
    for (int i = 0; i < 3; i++) {
        light[i] = SDR_WHITE * (wide[i][0] * in[0] + wide[i][1] * in[1] + wide[i][2] * in[2]);
    }
    // HLG says how light the scene is, of which a screen of 1000 cd/m2 makes this: BT.2100, gamma 1.2.
    double bright = (0.2627 * light[0] + 0.6780 * light[1] + 0.0593 * light[2]) / HDR_PEAK;
    double scene = bright > 0 ? pow(bright, -0.2 / 1.2) / HDR_PEAK : 0;
    for (int i = 0; i < 3; i++) {
        double e = light[i] * scene;
        double v = transfer == PION_FFMPEG_TRANSFER_PQ ? pq_signal(light[i])
                   : e <= 1.0 / 12                     ? sqrt(3 * e)
                                                       : 0.17883277 * log(12 * e - 0.28466892) + 0.55991073;
        to[i] = (uint8_t)lrint(255 * FFMIN(FFMAX(v, 0), 1));
    }
}

// The canvas: caller's explicit canvas, else what the subtitles say, else the size of the picture beside them, as `ffmpeg`
// has it. 0 when nobody says.
static int bitmap_size(const reader_t *r, const bitmaps_t *b, int *w, int *h) {
    if (b->canvas_w > 0 && b->canvas_h > 0) {
        *w = b->canvas_w;
        *h = b->canvas_h;
        return 1;
    }
    const AVCodecParameters *par = r->fmt->streams[b->stream]->codecpar;
    *w = b->ctx->width > 0 && b->ctx->height > 0 ? b->ctx->width : par->width;
    *h = b->ctx->width > 0 && b->ctx->height > 0 ? b->ctx->height : par->height;
    for (unsigned i = 0; (*w <= 0 || *h <= 0) && i < r->fmt->nb_streams; i++) {
        par = r->fmt->streams[i]->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO && (r->fmt->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC) == 0) {
            *w = par->width;
            *h = par->height;
        }
    }
    return *w > 0 && *h > 0;
}

// Whether any of the picture is to be seen.
static int is_seen(const AVSubtitleRect *t) {
    for (int y = 0; y < t->h; y++) {
        for (int x = 0; x < t->w; x++) {
            uint32_t c = 0;
            memcpy(&c, t->data[1] + 4 * t->data[0][(ptrdiff_t)y * t->linesize[0] + x], 4);
            if (c >> 24 != 0) {
                return 1;
            }
        }
    }
    return 0;
}

// Takes over what a decoder gave. Rectangles of which nothing is to be seen are left out.
static int32_t take_set(const reader_t *r, const bitmaps_t *b, const AVSubtitle *sub, bitmap_set_t *s) {
    if (!bitmap_size(r, b, &s->w, &s->h)) {
        return PION_FFMPEG_E_NO_CANVAS;
    }
    if (!size_ok(s->w, s->h)) {
        return PION_FFMPEG_E_LIMIT;
    }
    int64_t pixels = 0;
    uint8_t *seen = calloc(sub->num_rects + 1u, 1);
    if (seen == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    for (unsigned i = 0; i < sub->num_rects; i++) {
        const AVSubtitleRect *t = sub->rects[i];
        seen[i] = t->type == SUBTITLE_BITMAP && t->w > 0 && t->h > 0 && t->data[0] != NULL && t->data[1] != NULL && is_seen(t);
        s->n += seen[i];
        pixels += seen[i] ? (int64_t)t->w * t->h : 0;
    }
    if (pixels > PION_FFMPEG_MAX_PIXELS) {
        free(seen);
        return PION_FFMPEG_E_LIMIT;
    }
    s->size = s->n * BITMAP_CELLS * (int64_t)sizeof(int64_t) + pixels * 4;
    if (s->size > INT32_MAX) {
        free(seen);
        return PION_FFMPEG_E_LIMIT;
    }
    s->data = s->n > 0 ? malloc((size_t)s->size) : NULL;
    if (s->n > 0 && s->data == NULL) {
        free(seen);
        return PION_FFMPEG_E_NOMEM;
    }
    uint8_t *cell = s->data, *to = s->n > 0 ? s->data + s->n * BITMAP_CELLS * sizeof(int64_t) : NULL;
    for (unsigned i = 0; i < sub->num_rects; i++) {
        const AVSubtitleRect *t = sub->rects[i];
        if (!seen[i]) {
            continue;
        }
        const int64_t cells[BITMAP_CELLS] = {t->x, t->y, t->w, t->h, (t->flags & AV_SUBTITLE_FLAG_FORCED) != 0};
        memcpy(cell, cells, sizeof(cells));
        cell += sizeof(cells);
        uint8_t colours[256][4];
        for (int k = 0; k < 256; k++) {
            uint32_t c = 0; // A, R, G, B from the top
            memcpy(&c, t->data[1] + 4 * k, 4);
            const uint8_t rgb[3] = {(uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
            memcpy(colours[k], rgb, 3);
            colours[k][3] = (uint8_t)(c >> 24);
            if (b->transfer != PION_FFMPEG_TRANSFER_SDR) {
                to_hdr(b->transfer, rgb, colours[k]);
            }
        }
        for (int y = 0; y < t->h; y++) {
            const uint8_t *from = t->data[0] + (ptrdiff_t)y * t->linesize[0];
            for (int x = 0; x < t->w; x++, to += 4) {
                memcpy(to, colours[from[x]], 4);
            }
        }
    }
    free(seen);
    return 0;
}

// Decodes the reader's packet. 1 = `s` is a set, 0 = there is more to come first.
static int32_t decode_set(reader_t *r, bitmaps_t *b, bitmap_set_t *s) {
    const AVStream *st = r->fmt->streams[b->stream];
    AVPacket *pkt = r->pkt;
    enum AVCodecID id = st->codecpar->codec_id;
    looked_t l = {0};
    if (id == AV_CODEC_ID_HDMV_PGS_SUBTITLE) {
        l = look_pgs(pkt->data, pkt->size);
    } else if (id == AV_CODEC_ID_DVB_SUBTITLE) {
        if (pkt->size > 2 && pkt->data[0] == 0x20 && pkt->data[1] == 0) { // FFmpeg's parser leaves it there at time 0
            pkt->data += 2;
            pkt->size -= 2;
        }
        l = look_dvb(pkt->data, pkt->size);
    } else if (id == AV_CODEC_ID_DVD_SUBTITLE) {
        b->whole = 1;
        int32_t rc = join_spu(r, b, &l);
        if (rc <= 0) {
            return rc;
        }
    } else {
        l.fresh = l.ends = 1;
    }
    if (b->part && b->whole && l.starts) { // the last one never ended, and FFmpeg did not find it complete either
        b->part = 0;
        b->held = 1;
        return AVERROR_INVALIDDATA;
    }
    b->part = id == AV_CODEC_ID_DVB_SUBTITLE ? l.part || (b->part && !l.ends) : b->part;
    b->whole |= l.fresh;
    if (id == AV_CODEC_ID_HDMV_PGS_SUBTITLE) {
        if (b->skip && !l.starts) {
            return 0;
        }
        b->part |= l.starts;
        b->skip = 0;
    }
    AVSubtitle sub = {0};
    int got = 0;
    int rc = l.broken || (pkt->flags & AV_PKT_FLAG_CORRUPT) != 0 ? AVERROR_INVALIDDATA
                                                               : avcodec_decode_subtitle2(b->ctx, &sub, &got, pkt);
    if (rc >= 0 && !got && l.ends) {
        rc = id == AV_CODEC_ID_DVD_SUBTITLE && spu_is_clear(st, pkt) ? 0 : AVERROR_INVALIDDATA;
    }
    if (rc < 0) {
        b->part = 0;
        b->skip = 1;
        rc = rc == AVERROR(ENOMEM) ? rc : AVERROR_INVALIDDATA; // some decoders just say -1
        if (id == AV_CODEC_ID_DVD_SUBTITLE) { // it may keep the bytes, to put them before those of the next one
            int32_t status = bitmaps_reset(r, b);
            return status != 0 ? status : status_of(rc);
        }
        return b->whole || l.broken || rc != AVERROR_INVALIDDATA ? status_of(rc) : 0; // the input began in the middle of something
    }
    if (!got) {
        return 0;
    }
    b->part = l.ends && l.part; // the next one began in the same packet
    int64_t t = id == AV_CODEC_ID_XSUB ? 0 : sub.pts; // PGS: that of the first packet of the set. XSUB counts from the film's beginning
    if (t == AV_NOPTS_VALUE && shown_at(pkt) != AV_NOPTS_VALUE) {
        t = near_us(shown_at(pkt), st->time_base);
    }
    memset(s, 0, sizeof(*s));
    int32_t status = t == AV_NOPTS_VALUE ? AVERROR_INVALIDDATA : take_set(r, b, &sub, s);
    if (status == 0) {
        t = clamp_us(t) - r->start_us;
        s->start_us = clamp_us(t + (int64_t)sub.start_display_time * 1000);
        s->end_us = sub.end_display_time == UINT32_MAX || sub.end_display_time <= sub.start_display_time
                        ? PION_FFMPEG_UNKNOWN
                        : clamp_us(t + (int64_t)sub.end_display_time * 1000);
    } else {
        set_free(s);
    }
    avsubtitle_free(&sub);
    return status != 0 ? status : 1;
}

// The next set: 1, or 0 at the input's end. A seek reads on only until packets of any stream are shown after `until_us`
// (else UNKNOWN), and then it is 0 as well.
static int32_t read_set(reader_t *r, const pion_ffmpeg_slot_t *slot, int64_t until_us, bitmap_set_t *s) {
    bitmaps_t *b = r->bitmaps;
    while (!b->over) {
        if ((a_load64((volatile uint64_t *)(uintptr_t)&slot->state) & PION_FFMPEG_ST_CLOSING) != 0) {
            return PION_FFMPEG_E_BAD_HANDLE; // a `close` waits
        }
        int rc = b->held ? 0 : next_packet(r, r->pkt);
        b->held = 0;
        if (r->lost != 0) {
            av_packet_unref(r->pkt);
            return r->lost;
        }
        if (rc == AVERROR_EOF) {
            b->over = 1;
            if (b->part != 0 && b->whole) {
                b->part = 0;
                return AVERROR_INVALIDDATA; // it ends in the middle of a set
            }
            break;
        }
        if (rc < 0) {
            return status_of(rc);
        }
        if (r->pkt->stream_index == b->stream && r->fmt->streams[b->stream]->codecpar->codec_id == AV_CODEC_ID_XSUB) {
            r->pkt->pts = r->pkt->dts = AV_NOPTS_VALUE; // each says when it is shown. What an AVI has instead only counts them
        }
        int32_t n = 0;
        int64_t t = shown_at(r->pkt);
        int late = until_us != PION_FFMPEG_UNKNOWN && t != AV_NOPTS_VALUE &&
                   rel_us(r, r->fmt->streams[r->pkt->stream_index], t) > until_us;
        if (r->pkt->stream_index == b->stream && r->pkt->size > 0) {
            n = decode_set(r, b, s);
        }
        if (!b->held) {
            av_packet_unref(r->pkt);
        }
        if (n != 0) {
            return n;
        }
        if (late) {
            break;
        }
    }
    return 0;
}

// Puts `s` behind `now`, whose end it may be, and gives what was there in `last`.
static int32_t follow(bitmaps_t *b, bitmap_set_t *s, bitmap_set_t *last) {
    memset(last, 0, sizeof(*last));
    if (b->now.n > 0) {
        if (s->start_us < b->now.start_us) { // its place is before what was read already
            set_free(s);
            return AVERROR_INVALIDDATA;
        }
        if (b->now.end_us == PION_FFMPEG_UNKNOWN || b->now.end_us > s->start_us) {
            b->now.end_us = s->start_us;
        }
        *last = b->now;
        memset(&b->now, 0, sizeof(b->now));
    }
    if (s->n > 0) {
        b->now = *s;
        memset(s, 0, sizeof(*s));
    } else {
        set_free(s);
    }
    return 0;
}

static int is_on(const bitmaps_t *b, const bitmap_set_t *s) {
    return s->n > 0 && (s->end_us == PION_FFMPEG_UNKNOWN || (s->end_us > s->start_us && s->end_us > b->from_us));
}

static int32_t next_bitmap(reader_t *r, const pion_ffmpeg_slot_t *slot, bitmap_set_t *out) {
    bitmaps_t *b = r->bitmaps;
    for (;;) {
        bitmap_set_t s = {0};
        int32_t rc = b->has_next ? 1 : read_set(r, slot, PION_FFMPEG_UNKNOWN, &s);
        if (rc < 0) {
            return rc;
        }
        if (b->has_next) {
            s = b->next;
            memset(&b->next, 0, sizeof(b->next));
            b->has_next = 0;
        }
        if (rc == 0) {
            *out = b->now;
            memset(&b->now, 0, sizeof(b->now));
        } else {
            rc = follow(b, &s, out);
            if (rc < 0) {
                return rc;
            }
            rc = 1;
        }
        if (is_on(b, out)) {
            return 1;
        }
        set_free(out);
        if (rc == 0) {
            return 0;
        }
    }
}

// To the very first packet. FFmpeg's seek goes to the first keyframe of the pictures, and subtitles may lie before that.
static int32_t rewind_input(reader_t *r) {
    forget_end(r);
    // An AVI that has met a text goes by the index so reopening it would not come by its text once more and lose one behind that
    // (pion_ffmpeg_avi_once.h). An AVI without text still reopens the file, which copes better with a damaged index.
    const AVIndexEntry *first = avi_has_met_text(r) ? avformat_index_get_entry(r->fmt->streams[r->bitmaps->stream], 0) : NULL;
    if (first != NULL && avformat_seek_file(r->fmt, r->bitmaps->stream, INT64_MIN, first->timestamp, first->timestamp, AVSEEK_FLAG_ANY) >= 0) {
        return 0;
    }
    if (!is_container(r, "matroska") && !is_avi(r)) {
        int rc = (r->fmt->iformat->flags & AVFMT_NO_BYTE_SEEK) == 0 ? avformat_seek_file(r->fmt, -1, 0, 0, 0, AVSEEK_FLAG_BYTE) : -1;
        rc = rc < 0 ? avformat_seek_file(r->fmt, -1, INT64_MIN, r->start_us, INT64_MAX, 0) : rc;
        return rc < 0 ? status_of(rc) : 0;
    }
    // These know no way there but to open the file again: Matroska, and an AVI without an index. That one goes on behind a jump to a byte
    // as if it were still where it was.
    AVFormatContext *again = avformat_alloc_context();
    if (again == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (r->io != NULL) {
        int64_t at = avio_seek(r->io, 0, SEEK_SET);
        if (at < 0) {
            avformat_free_context(again);
            return status_of((int)at);
        }
        again->pb = r->io;
    }
    const char *url = r->io != NULL ? NULL : r->fmt->url;
    AVDictionary *opts = NULL;
    int rc = only_files(url, &opts), without = 0;
#if !defined(__EMSCRIPTEN__)
    without = left_out(NULL);
    rc = rc >= 0 ? input_options(r, &opts) : rc;
#endif
    if (rc >= 0) {
        rc = open_format(&again, url, r->fmt->iformat, without, &opts);
    } else {
        avformat_free_context(again);
        again = NULL;
    }
    av_dict_free(&opts);
    if (rc >= 0 && again->nb_streams != r->fmt->nb_streams) {
        rc = AVERROR_INVALIDDATA; // another file by now
    }
    if (rc < 0) {
        avformat_close_input(&again);
        return status_of(rc);
    }
    avformat_close_input(&r->fmt);
    r->fmt = again;
    int32_t dec_st = input_apply_decoders(r, 1);
    if (dec_st != 0) {
        return dec_st;
    }
    return 0;
}

// Reads from far enough before `pos_us` to know what is on then: that began some time before, and is a set that refers
// to none before it.
static int32_t seek_back(reader_t *r, const pion_ffmpeg_slot_t *slot, int64_t pos_us) {
    bitmaps_t *b = r->bitmaps;
    b->from_us = pos_us;
#if !defined(__EMSCRIPTEN__)
    if (r->parts != NULL) { // these only go on
        return r->lost;
    }
#endif
    int32_t st = 0;
    for (int64_t back = BITMAP_BACK_US;; back *= 2) {
        int at_start = back >= pos_us, found = 0;
        set_free(&b->now);
        set_free(&b->next);
        b->has_next = b->held = b->over = 0;
        av_packet_unref(r->pkt);
        st = bitmaps_reset(r, b);
        if (st != 0) {
            return st;
        }
        int rc = at_start ? 0 : demux_seek(r, r->start_us + pos_us - back);
        st = at_start ? rewind_input(r) : 0;
        if (r->lost != 0 || st != 0) {
            return r->lost != 0 ? r->lost : st;
        }
        if (rc < 0) {
            continue;
        }
        // Packets of the others tell how far this is.
        for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
            r->fmt->streams[i]->discard = AVDISCARD_DEFAULT;
        }
        int32_t damage = 0; // of what was to come last before `pos_us`
        while (!b->has_next) {
            bitmap_set_t s = {0}, last = {0};
            rc = read_set(r, slot, clamp_us(pos_us + BITMAP_BACK_US), &s);
            if (rc == AVERROR_INVALIDDATA && r->lost == 0) {
                damage = rc;
                continue;
            }
            if (rc <= 0) {
                break;
            }
            if (s.start_us > pos_us) {
                b->next = s;
                b->has_next = 1;
            } else {
                found |= b->whole;
                damage = 0;
                if (follow(b, &s, &last) < 0) {
                    damage = AVERROR_INVALIDDATA;
                }
                set_free(&last);
            }
        }
        for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
            r->fmt->streams[i]->discard = (int)i == b->stream ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
        }
        if (rc < 0) {
            return rc;
        }
        if (found || at_start) {
            return damage;
        }
    }
}

static int32_t seek_bitmaps(reader_t *r, const pion_ffmpeg_slot_t *slot, int64_t pos_us) {
    int32_t st = seek_back(r, slot, pos_us);
    r->bitmaps->failed = st == AVERROR_INVALIDDATA ? 0 : st;
    return st;
}

int32_t pion_ffmpeg_reader_bitmaps_canvas(int64_t h, int32_t stream, int32_t transfer, int32_t width, int32_t height) {
    if (stream < -1 || transfer < PION_FFMPEG_TRANSFER_SDR || transfer > PION_FFMPEG_TRANSFER_HLG ||
        width < 0 || height < 0 || (width == 0) != (height == 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (width > 0 && !size_ok(width, height)) {
        return PION_FFMPEG_E_LIMIT;
    }
    pion_ffmpeg_slot_t *slot = acquire(h, PION_FFMPEG_SLOT_READER);
    if (slot == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = slot->obj;
    int32_t st = r->bitmaps != NULL || r->video.index >= 0 || r->audio[0].index >= 0 ? PION_FFMPEG_E_BAD_ARG : 0;
#if !defined(__EMSCRIPTEN__)
    st = r->net != NULL ? PION_FFMPEG_E_BAD_ARG : st; // nothing here watches over a connection
#endif
    int found = -1, others = 0;
    for (int need = AV_DISPOSITION_DEFAULT; st == 0 && found < 0; need = 0) {
        for (int i = 0; i < (int)r->fmt->nb_streams && found < 0; i++) {
            const AVStream *s = r->fmt->streams[i];
            if (s->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE || (stream < 0 ? (s->disposition & need) != need : i != stream)) {
                continue;
            }
            others |= !is_bitmap_codec(s->codecpar->codec_id);
            found = is_bitmap_codec(s->codecpar->codec_id) ? i : -1;
        }
        if (need == 0) {
            break;
        }
    }
    if (st == 0 && found < 0) {
        st = others ? PION_FFMPEG_E_NO_BITMAPS : PION_FFMPEG_E_NO_STREAM;
    }
    bitmaps_t *b = st == 0 ? calloc(1, sizeof(*b)) : NULL;
    if (st == 0 && b == NULL) {
        st = PION_FFMPEG_E_NOMEM;
    }
    if (st == 0) {
        b->stream = found;
        b->transfer = transfer;
        b->canvas_w = width;
        b->canvas_h = height;
        b->spu = av_packet_alloc();
        st = b->spu == NULL ? PION_FFMPEG_E_NOMEM
                            : open_bitmap_decoder(r, r->fmt->streams[found], width, height, &b->ctx);
    }
    int alone = 1;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        enum AVMediaType type = r->fmt->streams[i]->codecpar->codec_type;
        alone &= type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO;
    }
    if (st == 0) {
        // Beside a film they count from where it starts. A file of subtitles belongs to a film elsewhere and has its times.
        r->start_us = alone ? 0 : r->start_us;
        r->bitmaps = b;
        r->fmt->streams[found]->discard = AVDISCARD_DEFAULT;
    } else {
        bitmaps_free(b);
    }
    release(slot);
    return st;
}

int32_t pion_ffmpeg_reader_bitmaps(int64_t h, int32_t stream, int32_t transfer) {
    return pion_ffmpeg_reader_bitmaps_canvas(h, stream, transfer, 0, 0);
}

int64_t pion_ffmpeg_reader_bitmap(int64_t h, uint8_t **out, int64_t *info) {
    if (out == NULL || info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    memset(info, 0, 5 * sizeof(*info));
    pion_ffmpeg_slot_t *slot = acquire(h, PION_FFMPEG_SLOT_READER);
    if (slot == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = slot->obj;
    bitmap_set_t s = {0};
    int64_t n = r->bitmaps == NULL ? PION_FFMPEG_E_BAD_ARG : r->lost != 0 ? r->lost : r->bitmaps->failed != 0 ? r->bitmaps->failed : next_bitmap(r, slot, &s);
    if (n > 0) {
        info[0] = FFMAX(s.start_us, 0);
        info[1] = s.end_us;
        info[2] = s.w;
        info[3] = s.h;
        info[4] = s.n;
        *out = s.data;
        n = s.size;
    }
    release(slot);
    return n;
}

// ---------------------------------------------------------------------------------------------
// Into a filter graph
// ---------------------------------------------------------------------------------------------

// Whether what this input leads to shows nothing of it once it ended (`eof_action=pass` or `repeatlast=0` of `overlay`).
static int is_passed(AVFilterContext *at) {
    while (at->nb_outputs == 1 && at->outputs[0] != NULL) {
        at = at->outputs[0]->dst;
        int64_t action = 0, repeats = 1;
        if (at->nb_inputs > 1 && // `scale` has these options as well
            av_opt_get_int(at, "eof_action", AV_OPT_SEARCH_CHILDREN, &action) >= 0 &&
            av_opt_get_int(at, "repeatlast", AV_OPT_SEARCH_CHILDREN, &repeats) >= 0) {
            return action == 2 || !repeats; // EOF_ACTION_PASS
        }
    }
    return 0;
}

// Clears the input when what is on ends before `next_us` (UNKNOWN: nothing follows).
static int32_t send_clear(filter_t *f, filter_input_t *in, int64_t next_us) {
    int64_t at = in->clear_us;
    if (in->lasts && next_us == PION_FFMPEG_UNKNOWN && is_passed(in->src)) {
        at = FOREVER_US; // or the last one would go as soon as the input ends
    }
    in->lasts = 0;
    in->clear_us = PION_FFMPEG_UNKNOWN;
    if (at == PION_FFMPEG_UNKNOWN || (next_us != PION_FFMPEG_UNKNOWN && at >= next_us) || in->over) {
        return 1;
    }
    uint8_t *none = calloc((size_t)in->w * (size_t)in->h, (size_t)pixel_of(in->deep));
    int32_t rc = none == NULL ? PION_FFMPEG_E_NOMEM : filter_send(f, in, none, 1, at);
    free(none);
    return rc;
}

// Draws the rectangles that `cells` places, one over the other as `ffmpeg` does, and no further than the canvas goes.
static void draw_rects(uint8_t *to, int w, int h, int deep, const uint8_t *cells, int n) {
    const uint8_t *from = cells + (size_t)n * BITMAP_CELLS * sizeof(int64_t);
    for (int i = 0; i < n; i++) {
        int64_t c[BITMAP_CELLS];
        memcpy(c, cells + (size_t)i * sizeof(c), sizeof(c));
        int64_t x0 = FFMAX(c[0], 0), x1 = FFMIN(c[0] + c[2], w);
        for (int64_t y = FFMAX(c[1], 0); y < FFMIN(c[1] + c[3], h) && x0 < x1; y++) {
            const uint8_t *p = from + ((y - c[1]) * c[2] + x0 - c[0]) * 4;
            uint8_t *q = to + (y * w + x0) * pixel_of(deep);
            if (!deep) {
                memcpy(q, p, (size_t)(x1 - x0) * 4);
                continue;
            }
            for (int64_t k = 0; k < (x1 - x0) * 4; k++) {
                uint16_t v = (uint16_t)(p[k] * 257);
                memcpy(q + 2 * k, &v, 2);
            }
        }
        from += c[2] * c[3] * 4;
    }
}

static int rects_ok(const uint8_t *data, int64_t len, int32_t n) {
    int64_t cells = (int64_t)n * BITMAP_CELLS * (int64_t)sizeof(int64_t), at = cells;
    if (data == NULL || n <= 0 || cells > len) {
        return 0;
    }
    for (int32_t i = 0; i < n; i++) {
        int64_t c[BITMAP_CELLS];
        memcpy(c, data + (size_t)i * sizeof(c), sizeof(c));
        if (c[0] < INT32_MIN || c[0] > INT32_MAX || c[1] < INT32_MIN || c[1] > INT32_MAX || c[2] <= 0 || c[3] <= 0 ||
            !size_ok(c[2], c[3])) {
            return 0;
        }
        at += c[2] * c[3] * 4;
    }
    return at == len;
}

int32_t pion_ffmpeg_filter_bitmap(int64_t h, int32_t index, const uint8_t *data, int64_t len, int32_t rects, int32_t width,
                                  int32_t height, int64_t start_us, int64_t end_us) {
    if (!rects_ok(data, len, rects) || clamp_us(start_us) != start_us ||
        (end_us != PION_FFMPEG_UNKNOWN && (clamp_us(end_us) != end_us || end_us <= start_us))) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    filter_t *f = s->obj;
    filter_input_t *in = input_at(f, index, PION_FFMPEG_KIND_VIDEO);
    int32_t rc = in == NULL || width != in->w || height != in->h ? PION_FFMPEG_E_BAD_ARG : in->over ? 0 : 1;
    uint8_t *canvas = rc == 1 ? calloc((size_t)width * (size_t)height, (size_t)pixel_of(in->deep)) : NULL;
    if (rc == 1 && canvas == NULL) {
        rc = PION_FFMPEG_E_NOMEM;
    }
    if (rc == 1) {
        draw_rects(canvas, width, height, in->deep, data, rects);
        rc = send_clear(f, in, start_us);
        rc = rc == 1 ? filter_send(f, in, canvas, 1, start_us) : rc;
        in->clear_us = rc == 1 ? end_us : PION_FFMPEG_UNKNOWN;
        in->lasts = rc == 1 && end_us == PION_FFMPEG_UNKNOWN && start_us < FOREVER_US;
    }
    free(canvas);
    release(s);
    return rc;
}
