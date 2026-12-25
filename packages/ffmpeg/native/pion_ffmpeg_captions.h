// Closed captions, CEA-608, inside the pictures of H.264, HEVC and what else FFmpeg finds them in, or in a track of their
// own (QuickTime's `c608`). A part of `pion_ffmpeg.c`, included once at its end.
//
// FFmpeg's decoder `cc_dec` makes the text and the times. It takes all that a field carries for one text, so what belongs
// to other channels, to the text services and to the data about the programme (XDS) is left out before.

#define CAP_CHANNELS 4  // CC1 and CC2 in field 1, CC3 and CC4 in field 2
#define CAP_HELD 64     // pictures; no codec here shows one more than 16 later than it stores it
#define CAP_PICTURE 512 // bytes for one picture: 31 pairs of 3 bytes in a message, and a message for each field

// One picture's pairs, `cc_data` of CTA-708: a byte that says whose and whether they count, and the two.
typedef struct cap_picture {
    int64_t us, dur;
    int n;
    uint8_t pairs[CAP_PICTURE];
} cap_picture_t;

typedef struct cap_channel {
    AVCodecContext *ctx;
    int64_t *times;
    int64_t n, cap;
    AVBPrint texts;
    int text;  // it carries a text service now, no captions
    int apart; // something of others was left out since its last pair
} cap_channel_t;

typedef struct captions {
    cap_channel_t of[CAP_CHANNELS];
    int only;       // the channel asked for, -1 = the first that says something
    int speaker[2]; // of each field: whose the characters are, 0 or 1
    int xds;        // field 2 is within data about the programme
    int seen_608, seen_708; // text in either form, whatever channel was asked for
    int64_t now, end;       // when the last picture was shown and when it was over
    int broken; // something could not be read and was left out
    int bad;    // packets in a row
    cap_picture_t *held[CAP_HELD + 1]; // by the time they are shown
    int n_held;
    cap_picture_t *last; // of the picture stored last, for its second field
    int half;            // that picture is one field, of this parity (enum AVPictureStructure)
    AVCodecParserContext *parser;
    uint8_t *clean; // a message without the bytes that keep start codes out of it
    unsigned clean_size;
} captions_t;

static void cap_free(captions_t *c) {
    for (int i = 0; i < CAP_CHANNELS; i++) {
        avcodec_free_context(&c->of[i].ctx);
        free(c->of[i].times);
        av_bprint_finalize(&c->of[i].texts, NULL);
    }
    for (int i = 0; i < c->n_held; i++) {
        free(c->held[i]);
    }
    if (c->parser != NULL) {
        av_parser_close(c->parser);
    }
    av_free(c->clean);
}

static int32_t cap_open(captions_t *c, int channel) {
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_EIA_608);
    c->only = channel - 1;
    c->now = c->end = INT64_MIN;
    for (int i = 0; i < CAP_CHANNELS; i++) {
        av_bprint_init(&c->of[i].texts, 0, INT32_MAX);
    }
    for (int i = 0; i < CAP_CHANNELS; i++) {
        if (c->only >= 0 && i != c->only) {
            continue;
        }
        AVCodecContext *x = c->of[i].ctx = codec == NULL ? NULL : avcodec_alloc_context3(codec);
        if (x == NULL) {
            return codec == NULL ? no_decoder(AV_CODEC_ID_EIA_608) : PION_FFMPEG_E_NOMEM;
        }
        x->pkt_timebase = AV_TIME_BASE_Q;
        int rc = av_opt_set_int(x->priv_data, "data_field", i / 2, 0);
        rc = rc < 0 ? rc : avcodec_open2(x, codec, NULL);
        if (rc < 0) {
            return status_of(rc);
        }
    }
    return 0;
}

// Gives the decoder of `ch` some pairs and keeps the caption that is over with them. It makes one at most of what it gets
// at once, so of the codes that change the screen only the last may be one.
static int cap_decode(cap_channel_t *ch, const uint8_t *data, int size, int64_t us) {
    AVPacket *pkt = av_packet_alloc();
    AVSubtitle sub = {0};
    int got = 0;
    int rc = pkt == NULL ? AVERROR(ENOMEM) : av_new_packet(pkt, size);
    if (rc >= 0) {
        memcpy(pkt->data, data, (size_t)size);
        pkt->pts = us;
        rc = avcodec_decode_subtitle2(ch->ctx, &sub, &got, pkt);
    }
    av_packet_free(&pkt);
    if (rc >= 0 && got) {
        if (ch->n == ch->cap) {
            ch->cap = ch->cap == 0 ? 256 : ch->cap * 2;
            int64_t *more = realloc(ch->times, (size_t)ch->cap * 2 * sizeof(*more));
            rc = more == NULL ? AVERROR(ENOMEM) : 0;
            ch->times = more == NULL ? ch->times : more;
        }
        rc = rc < 0 ? rc : add_cue(&sub, AV_CODEC_ID_EIA_608, &ch->texts);
        if (rc > 0) {
            ch->times[2 * ch->n] = clamp_us(sub.pts);
            ch->times[2 * ch->n++ + 1] = us; // it ends with what came now; FFmpeg says that in ms only
        }
    }
    if (got) {
        avsubtitle_free(&sub);
    }
    return rc < 0 ? rc : got;
}

// Takes off what is on the screens, at `us`, by the code for it.
static int32_t cap_wipe(captions_t *c, int64_t us) {
    int rc = 0;
    for (int k = 0; k < CAP_CHANNELS && rc >= 0; k++) {
        // Behind a pair that means nothing, or it is the repetition of one before.
        const uint8_t code[] = {(uint8_t)(0xFC | k / 2), 0x8F, 0x80, (uint8_t)(0xFC | k / 2), 0x94, 0x2C};
        rc = c->of[k].ctx == NULL ? 0 : cap_decode(&c->of[k], code, sizeof(code), us);
    }
    return rc < 0 ? status_of(rc) : 0;
}

// The next picture is shown at `us`. Where the clock was set back, what is on ends with the picture before.
static int32_t cap_tick(captions_t *c, int64_t us, int64_t dur) {
    int32_t st = 0;
    if (us < c->now) {
        st = cap_wipe(c, c->end);
        st = st == 0 ? cap_wipe(c, us) : st; // FFmpeg has a caption begin with the last change of the screen: here, not there
    }
    c->now = us;
    c->end = clamp_us(us + dur);
    return st;
}

// The end of the film. FFmpeg's own way to ask for what is still on guesses its end from the caption before, and says
// nothing of one that was not loaded first.
static int32_t cap_finish(captions_t *c) {
    int32_t st = c->now == INT64_MIN ? 0 : cap_wipe(c, c->end);
    for (int k = 0; k < CAP_CHANNELS; k++) {
        cap_channel_t *ch = &c->of[k];
        if (ch->n > 0 && ch->times[2 * ch->n - 1] == c->end && ch->times[2 * ch->n - 2] >= c->end) {
            ch->times[2 * ch->n - 1] = PION_FFMPEG_UNKNOWN; // the last picture does not say how long it is shown
        }
    }
    return st;
}

// Whose a pair is, 0 to 3, or -1 when it is no caption's. `hi`, `lo`: without their parity bits.
static int cap_owner(captions_t *c, int field, int hi, int lo) {
    int code = hi >= 0x10 && hi < 0x20;
    if (field == 1 && !code && (c->xds || (hi > 0 && hi < 0x10))) {
        c->xds = hi != 0x0F; // its end; any code of a caption breaks it off as well
        return -1;
    }
    if (code) {
        c->speaker[field] = hi >> 3 & 1;
        c->xds = field == 1 ? 0 : c->xds;
    }
    int at = 2 * field + c->speaker[field];
    cap_channel_t *ch = &c->of[at];
    // 0x14 speaks of the whole channel, in field 2 as 0x15.
    if (code && (hi & 0x16) == 0x14 && lo >= 0x20 && lo < 0x30) {
        if (lo == 0x2A || lo == 0x2B) {
            ch->text = 1;
        } else if (lo == 0x20 || (lo >= 0x25 && lo <= 0x27) || lo == 0x29 || lo == 0x2F) {
            ch->text = 0;
        } else if (lo == 0x2C || lo == 0x2E) {
            return at; // what is on the screen is wiped, whatever else goes on
        }
    }
    return ch->text ? -1 : at;
}

// Sorts out what one picture says and hands it to the decoders.
static int32_t cap_say(captions_t *c, const cap_picture_t *p) {
    uint8_t mine[CAP_CHANNELS][2 * CAP_PICTURE]; // each pair may need another before it
    int n[CAP_CHANNELS] = {0}, rc = cap_tick(c, p->us, p->dur);
    if (rc != 0) {
        return rc;
    }
    for (int i = 0; i + 3 <= p->n && rc >= 0; i += 3) {
        const uint8_t *q = p->pairs + i;
        int field = q[0] & 3, hi = q[1] & 0x7F, lo = q[2] & 0x7F;
        if ((q[0] & 4) == 0 || (field > 1 && q[1] == 0 && q[2] == 0)) {
            continue; // says itself that it does not count
        }
        if (field > 1) {
            c->seen_708 = 1;
            continue;
        }
        if ((hi | lo) == 0) {
            continue; // filling
        }
        int whole = av_parity(q[1]); // else the decoder puts a block there
        c->broken |= !whole || !av_parity(q[2]);
        if (!av_parity(q[2])) {
            continue; // the decoder leaves it out as well
        }
        int owner = cap_owner(c, field, whole ? hi : 0x7F, lo);
        c->seen_608 |= owner >= 0 && (!whole || hi >= 0x20);
        for (int k = 2 * field; k < 2 * field + 2; k++) {
            cap_channel_t *ch = &c->of[k];
            uint8_t *to = mine[k] + n[k];
            if (k != owner || ch->ctx == NULL) {
                ch->apart = 1;
                continue;
            }
            if (ch->apart) { // codes come twice, and the decoder takes only the first: these two are not the same one
                to[0] = q[0];
                to[1] = 0x8F; // means nothing to it
                to[2] = 0x80;
                to += 3;
                n[k] += 3;
                ch->apart = 0;
            }
            int code = whole && hi >= 0x18 && hi < 0x20;
            to[0] = q[0];
            to[1] = code ? q[1] ^ 0x88 : q[1]; // as the first channel of the field says it, and its parity
            to[2] = q[2];
            n[k] += 3;
            if (whole && (hi & 0x16) == 0x14 && (lo == 0x2C || lo == 0x2D || lo == 0x2F)) { // wiped, rolled up or shown
                rc = cap_decode(ch, mine[k], n[k], p->us);
                n[k] = 0;
            }
        }
    }
    for (int k = 0; k < CAP_CHANNELS && rc >= 0; k++) {
        rc = n[k] == 0 ? 0 : cap_decode(&c->of[k], mine[k], n[k], p->us);
        if (c->of[k].n > PION_FFMPEG_MAX_CUES || c->of[k].texts.len > PION_FFMPEG_MAX_CUE_TEXT) {
            return PION_FFMPEG_E_LIMIT;
        }
    }
    return rc < 0 ? status_of(rc) : 0;
}

// Hands on the first `n` pictures held.
static int32_t cap_let_go(captions_t *c, int n) {
    int32_t st = 0;
    for (int i = 0; i < n; i++) {
        st = st == 0 ? cap_say(c, c->held[i]) : st;
        c->last = c->last == c->held[i] ? NULL : c->last;
        free(c->held[i]);
    }
    c->n_held -= n;
    memmove(c->held, c->held + n, (size_t)c->n_held * sizeof(c->held[0]));
    return st;
}

// A place for the pairs of a picture shown at `us`, among those held.
static cap_picture_t *cap_hold(captions_t *c, int64_t us, int64_t dur) {
    cap_picture_t *p = malloc(sizeof(*p));
    if (p != NULL) {
        int at = c->n_held++;
        for (; at > 0 && c->held[at - 1]->us > us; at--) {
            c->held[at] = c->held[at - 1];
        }
        c->held[at] = c->last = p;
        p->us = us;
        p->dur = dur;
        p->n = 0;
    }
    return p;
}

// Takes `n` bytes of pairs. More than any stream has for a picture is damage.
static void cap_put(captions_t *c, cap_picture_t *p, const uint8_t *pairs, int64_t n) {
    if (n > CAP_PICTURE - p->n) {
        c->broken = 1;
        return;
    }
    memcpy(p->pairs + p->n, pairs, (size_t)n);
    p->n += (int)n;
}

// The messages (SEI) of one unit, behind its header. Captions are registered data of the ATSC (A/72, 6.4.2).
static void cap_messages(captions_t *c, cap_picture_t *to, const uint8_t *p, const uint8_t *end) {
    static const uint8_t mark[] = {0xB5, 0x00, 0x31, 'G', 'A', '9', '4', 0x03};
    while (end - p > 2) { // the last byte ends the unit
        unsigned type = 0, size = 0;
        for (; p < end && *p == 0xFF; p++) {
            type += 255;
        }
        type += p < end ? *p++ : 0;
        for (; p < end && *p == 0xFF; p++) {
            size += 255;
        }
        size += p < end ? *p++ : 0;
        int64_t left = FFMIN((int64_t)size, end - p);
        if (type == 4 && left >= (int64_t)sizeof(mark) && memcmp(p, mark, sizeof(mark)) == 0) {
            const uint8_t *q = p + sizeof(mark); // flags and how many pairs, a reserved byte, the pairs, a byte of ones
            int64_t rest = left - (int64_t)sizeof(mark), n = rest > 0 ? (q[0] & 31) * 3 : 0;
            if (rest < 1 || (n > 0 && (q[0] & 0x40) != 0 && rest < n + 3)) {
                c->broken = 1;
            } else if ((q[0] & 0x40) != 0) {
                cap_put(c, to, q + 2, n);
            }
        }
        p += left;
    }
}

// The next packet: `rc` as next_packet has it, but 1 for one that is damaged and left out. Some containers find nothing
// but damage from there on.
static int cap_next(captions_t *c, reader_t *r, AVPacket *pkt) {
    int rc = next_packet(r, pkt);
    // Bytes have no errors of their own: it is a place behind their end, since they were cut off.
    if (rc == AVERROR_INVALIDDATA || (rc == AVERROR(EINVAL) && r->mem != NULL)) {
        c->broken = 1;
        return c->bad++ < 64 ? 1 : AVERROR_EOF;
    }
    c->bad = 0;
    return FFMIN(rc, 0);
}

// The units of a packet of H.264 or HEVC.
static int cap_units(captions_t *c, cap_picture_t *to, const AVCodecParameters *par, const AVPacket *pkt) {
    int hevc = par->codec_id == AV_CODEC_ID_HEVC;
    int len_size = unit_prefix(par), prefixed = len_size > 0;
    const uint8_t *p = pkt->data, *end = p + pkt->size;
    while (p < end) {
        const uint8_t *stop = end;
        if (prefixed) {
            int64_t len = 0;
            int have = 0;
            for (int i = 0; i < len_size && p < end; i++) {
                len = len << 8 | *p++;
                have++;
            }
            if (have < len_size || len > end - p) {
                c->broken = 1;
                return 0;
            }
            stop = p + len;
        } else {
            while (end - p > 3 && !(p[0] == 0 && p[1] == 0 && p[2] == 1)) {
                p += p[2] > 1 ? 3 : 1;
            }
            if (end - p <= 3) {
                return 0;
            }
            p += 3;
        }
        int head = hevc ? 2 : 1;
        if (p >= stop || (hevc ? (p[0] >> 1 & 63) != 39 && (p[0] >> 1 & 63) != 40 : (p[0] & 31) != 6)) {
            p = prefixed ? stop : p;
            continue;
        }
        for (const uint8_t *q = p; !prefixed && end - q >= 3; q++) {
            if (q[0] == 0 && q[1] == 0 && q[2] <= 1) {
                stop = q;
                break;
            }
        }
        av_fast_padded_malloc(&c->clean, &c->clean_size, (size_t)(stop - p));
        if (c->clean == NULL) {
            return AVERROR(ENOMEM);
        }
        int64_t n = 0;
        for (const uint8_t *q = p + FFMIN(head, stop - p); q < stop; q++) {
            if (*q != 3 || q - p < 2 || q[-1] != 0 || q[-2] != 0) {
                c->clean[n++] = *q;
            }
        }
        cap_messages(c, to, c->clean, c->clean + n);
        p = stop;
    }
    return 0;
}

// Whether the packet holds the second field of the picture before it, which FFmpeg shows as one.
static int cap_is_second(captions_t *c, AVCodecContext *x, const AVPacket *pkt) {
    if (c->parser == NULL) {
        return 0;
    }
    uint8_t *out = NULL;
    int size = 0;
    av_parser_parse2(c->parser, x, &out, &size, pkt->data, pkt->size, pkt->pts, pkt->dts, pkt->pos);
    int is = c->parser->picture_structure;
    int field = is == AV_PICTURE_STRUCTURE_TOP_FIELD || is == AV_PICTURE_STRUCTURE_BOTTOM_FIELD;
    int second = field && c->half != 0 && is != c->half && c->last != NULL;
    c->half = field && !second ? is : 0;
    return second;
}

// Reads the pairs out of the packets, without decoding the pictures.
static int32_t cap_read(captions_t *c, reader_t *r, int stream) {
    const AVStream *s = r->fmt->streams[stream];
    const AVCodecParameters *par = s->codecpar;
    int alone = par->codec_type == AVMEDIA_TYPE_SUBTITLE;
    AVPacket *pkt = av_packet_alloc();
    AVCodecContext *x = avcodec_alloc_context3(NULL); // for the parser only
    int rc = pkt == NULL || x == NULL ? AVERROR(ENOMEM) : avcodec_parameters_to_context(x, par);
    int32_t st = rc < 0 ? status_of(rc) : 0;
    if (st == 0 && par->codec_id == AV_CODEC_ID_H264) {
        c->parser = av_parser_init(par->codec_id);
        if (c->parser != NULL) {
            c->parser->flags |= PARSER_FLAG_COMPLETE_FRAMES;
        }
    }
    r->fmt->streams[stream]->discard = AVDISCARD_DEFAULT;
    while (st == 0 && (rc = cap_next(c, r, pkt)) >= 0) {
        int64_t ts = shown_at(pkt);
        c->broken |= rc == 0 && pkt->stream_index == stream && (pkt->flags & AV_PKT_FLAG_CORRUPT) != 0;
        // What an edit list hides is not shown, and so says nothing.
        if (rc == 0 && pkt->stream_index == stream && pkt->size > 0 && (pkt->flags & AV_PKT_FLAG_DISCARD) == 0) {
            int second = cap_is_second(c, x, pkt);
            int64_t dur = FFMAX(near_us(pkt->duration, s->time_base), 0);
            if (!second) {
                // A picture that forgets all before it comes after them, also where the clock is set back.
                int over = !alone && is_clean_break(par, pkt) ? c->n_held : FFMAX(c->n_held - CAP_HELD + 1, 0);
                int64_t us = ts != AV_NOPTS_VALUE ? clamp_us(rel_us(r, s, ts)) : c->last != NULL ? c->last->us : 0;
                int64_t dts = pkt->dts != AV_NOPTS_VALUE ? clamp_us(rel_us(r, s, pkt->dts)) : INT64_MIN;
                while (over < c->n_held && c->held[over]->us < dts) { // nothing earlier can come any more
                    over++;
                }
                st = cap_let_go(c, over);
                st = st == 0 && cap_hold(c, us, dur) == NULL ? PION_FFMPEG_E_NOMEM : st;
            } else {
                c->last->dur = clamp_us(c->last->dur + dur);
            }
            if (st == 0 && alone) {
                cap_put(c, c->last, pkt->data, pkt->size);
            } else if (st == 0) {
                rc = cap_units(c, c->last, par, pkt);
                st = rc < 0 ? status_of(rc) : 0;
            }
        }
        av_packet_unref(pkt);
    }
    st = st == 0 && rc != AVERROR_EOF ? status_of(rc) : st;
    st = st == 0 ? cap_let_go(c, c->n_held) : st;
    avcodec_free_context(&x);
    av_packet_free(&pkt);
    return st;
}

// The same for other codecs, and for containers that do not say when a picture is shown: from the decoded pictures.
static int32_t cap_decode_all(captions_t *c, reader_t *r, int stream) {
    AVPacket *pkt = av_packet_alloc();
    int32_t st = pkt == NULL ? PION_FFMPEG_E_NOMEM : open_decoder(r, AVMEDIA_TYPE_VIDEO, stream, &r->video);
    if (st == 0) {
        r->video.ctx->skip_loop_filter = AVDISCARD_ALL; // nobody sees them
        r->fmt->streams[stream]->discard = AVDISCARD_DEFAULT;
    }
    for (int end = 0; st == 0 && !end;) {
        int rc = cap_next(c, r, pkt);
        end = rc == AVERROR_EOF;
        if (rc < 0 && !end) {
            st = status_of(rc);
            break;
        }
        if (end || (rc == 0 && pkt->stream_index == stream)) {
            c->broken |= !end && (pkt->flags & AV_PKT_FLAG_CORRUPT) != 0;
            rc = avcodec_send_packet(r->video.ctx, end ? NULL : pkt);
            while (rc >= 0 && (rc = avcodec_receive_frame(r->video.ctx, r->frame)) >= 0 && st == 0) {
                const AVFrameSideData *sd = av_frame_get_side_data(r->frame, AV_FRAME_DATA_A53_CC);
                int64_t pts = 0, dur = 0;
                frame_times(r, &r->video, &pts, &dur);
                if (sd == NULL) {
                    st = cap_tick(c, pts, dur);
                } else {
                    if (cap_hold(c, pts, dur) == NULL) {
                        st = PION_FFMPEG_E_NOMEM;
                    } else {
                        cap_put(c, c->last, sd->data, (int64_t)sd->size);
                        st = cap_let_go(c, 1);
                    }
                }
                av_frame_unref(r->frame);
            }
            if (rc == AVERROR_INVALIDDATA) {
                c->broken = 1;
            } else if (rc < 0 && rc != AVERROR(EAGAIN) && rc != AVERROR_EOF) {
                st = status_of(rc);
            }
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    return st;
}

static int cap_can_read(const reader_t *r, const AVCodecParameters *par) {
    // FFmpeg 5.1 does not mark the raw ones with AVFMT_NOTIMESTAMPS.
    int timed = !av_match_name(r->fmt->iformat->name, "avi,h264,hevc");
    return par->codec_id == AV_CODEC_ID_EIA_608 || (timed && (par->codec_id == AV_CODEC_ID_H264 || par->codec_id == AV_CODEC_ID_HEVC));
}

// The stream to read: with `track` one of captions before the pictures, since whoever wrote it meant it. -1 = there is none.
static int cap_choose(const reader_t *r, int stream, int track) {
    const AVFormatContext *f = r->fmt;
    for (int i = 0; stream < 0 && track && i < (int)f->nb_streams; i++) {
        stream = f->streams[i]->codecpar->codec_id == AV_CODEC_ID_EIA_608 ? i : stream;
    }
    stream = stream < 0 ? av_find_best_stream(r->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0) : stream;
    if (stream < 0 || stream >= (int)f->nb_streams) {
        return -1;
    }
    const AVCodecParameters *par = f->streams[stream]->codecpar; // `open_decoder` refuses a cover
    return par->codec_type == AVMEDIA_TYPE_VIDEO || par->codec_id == AV_CODEC_ID_EIA_608 ? stream : -1;
}

// `*track`: whether a track of captions may be chosen, and then whether one was.
static int64_t cap_all(const char *path, const uint8_t *data, int64_t data_len, int stream, int channel, int *track, int64_t *about,
                       uint8_t **out) {
    captions_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    char *url = path == NULL ? NULL : file_url(path);
    reader_t *r = NULL;
    int32_t st = cap_open(c, channel);
    if (st == 0) { // the bytes are only read, and not after this call
        st = path != NULL && url == NULL ? PION_FFMPEG_E_NOMEM : open_source(url, (uint8_t *)(uintptr_t)data, data_len, NULL, &r);
    }
    av_free(url);
    if (st == 0) {
        stream = cap_choose(r, stream, *track);
        *track = stream >= 0 && r->fmt->streams[stream]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE;
        if (stream < 0) {
            st = PION_FFMPEG_E_NO_STREAM;
        } else {
            st = cap_can_read(r, r->fmt->streams[stream]->codecpar) ? cap_read(c, r, stream) : cap_decode_all(c, r, stream);
        }
    }
    st = st == 0 ? cap_finish(c) : st;
    int best = -1;
    for (int i = 0; i < CAP_CHANNELS && st == 0; i++) {
        cap_channel_t *ch = &c->of[i];
        if (!av_bprint_is_complete(&ch->texts)) {
            st = PION_FFMPEG_E_NOMEM;
        }
        ch->n = st == 0 && ch->n > 0 ? settle_cues(ch->times, ch->n, ch->texts.str, &ch->texts.len) : 0;
        if (ch->n > 0 && (best < 0 || ch->times[0] < c->of[best].times[0])) {
            best = i;
        }
    }
    int64_t n = 0;
    if (st == 0 && best < 0) {
        st = c->broken ? AVERROR_INVALIDDATA : c->seen_708 && !c->seen_608 ? PION_FFMPEG_E_CAPTIONS_708 : PION_FFMPEG_E_NO_CAPTIONS;
    } else if (st == 0) {
        cap_channel_t *ch = &c->of[best];
        n = ch->n;
        *out = pack_cues(ch->times, n, &ch->texts);
        st = *out == NULL ? PION_FFMPEG_E_NOMEM : 0;
        about[0] = best + 1;
        about[1] = c->broken;
    }
    cap_free(c);
    free(c);
    close_source(&r);
    return st != 0 ? st : n;
}

int64_t pion_ffmpeg_captions(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len, int32_t stream,
                             int32_t channel, int64_t *about, uint8_t **out) {
    if (out == NULL || about == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    about[0] = about[1] = 0;
    if ((path == NULL ? data == NULL || data_len <= 0 : !is_text(path, path_len) || path_len == 0) || stream < -1 ||
        channel < 0 || channel > CAP_CHANNELS) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int32_t st = begin();
    if (st != 0) {
        return st;
    }
    int track = 1;
    int64_t n = cap_all(path, data, data_len, stream, channel, &track, about, out);
    if (n == PION_FFMPEG_E_NO_CAPTIONS && track && stream < 0) { // an empty track says nothing of the pictures
        track = 0;
        int64_t more = cap_all(path, data, data_len, stream, channel, &track, about, out);
        n = more == PION_FFMPEG_E_NO_STREAM ? n : more;
    }
    return n;
}
