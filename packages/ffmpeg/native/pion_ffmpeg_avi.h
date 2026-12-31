// When the pictures of an AVI are shown: a part of pion_ffmpeg.c, included by it once.
//
// An AVI has its pictures in the order in which they are decoded and says nothing of when each is shown. Of H.264 and HEVC with B
// pictures that is another order, and whoever takes the one for the other shows them jumbled. FFmpeg's decoder dates a picture by
// the packet that brings it out: the k-th picture shown has the time of the packet that comes `avi_delay` places behind the k-th.
// Somebody else's decoder, as that of a browser, has to be told, and so has a file that the packets are copied to. So each packet
// gets that time here, before anybody has it. Nothing is decoded for that: the header of a picture tells its place among those that
// are shown.
//
// A packet waits until the one has come that dates it, and all that lies between the two in the file waits along, so that the
// packets come in the order that they have there. A jump forgets them (`forget_end`). What this cannot tell stays undated, as FFmpeg
// gave it: a packet without the header of a picture, what comes before the first keyframe, of the film or behind a jump, and films
// whose B pictures FFmpeg did not meet when it opened them.
//
// H.264 may have the two fields of a picture in a chunk each. That is one picture, with one time, and a decoder has it once it has
// both. So they come as one packet, the second field behind the first one, and it has the DTS of the second, with which it is whole.

#define AVI_HELD_MOST 16                  // no decoder of H.264 or HEVC has more pictures wait to be shown
#define AVI_WAIT_MOST (INT64_C(32) << 20) // bytes. Behind the last picture there may be an hour of sound
#define AVI_NOWHERE   (INT64_MIN / 2)     // before all places
#define AVI_ANEW      (INT64_C(1) << 33)  // no two places of one count lie so far apart
#define AVI_BACK_MOST 32                  // so far back lie 16 pictures of H.264, which counts by two. Farther back is a new count
#define AVI_HALVES    512                 // so many first fields are remembered: whoever decodes is no more pictures behind

typedef struct avi_lane { // of one stream
    AVCodecParserContext *parser; // reads the headers. NULL = nobody can, ...
    AVCodecContext *ctx;          // ... with what the container says of the stream; NULL = nobody tried yet
    int base_delay;               // `avi_waits` where the film begins
    int delay;                    // `base_delay`, or more once a picture came that should have been shown already
    int64_t raised[AVI_HELD_MOST + 1]; // earliest DTS where `delay` had to be at least this much; AV_NOPTS_VALUE = never
    int n;                        // so many wait to be dated
    struct {
        AVPacket *pkt; // which `wait` has
        int64_t place;
        int is_b;
    } held[AVI_HELD_MOST + 1]; // in the order in which they are shown
    AVPacket *half;            // the first field of a picture, which waits for the second one, ...
    int64_t half_place;        // ... and its place
    int is_alone;              // the last one waited in vain
    int64_t shown;             // the place of the last one that was dated, ...
    int is_b;                  // ... which was a B picture
    int64_t dts;               // of the last one that came, or of its second field, ...
    int64_t lasts;             // ... and how long it is shown as its packets have it
    int is_counted;            // `parser` counts right. Behind a jump it counts on from where it was before, up to a keyframe
    int64_t since;             // the last keyframe that came
    int64_t last_pts;          // of the last decoded picture, for `avi_best_effort`
    int64_t last_dts;
    int64_t faulty_pts;        // how often each went back since the last jump
    int64_t faulty_dts;
    int64_t halves[AVI_HALVES]; // where the last chunks are that have only the first field of a picture: ...
    unsigned n_halves;          // ... there were so many
} avi_lane_t;

typedef struct avi_order {
    avi_lane_t *lanes[64]; // of the first 64 streams, those with such pictures
    packets_t wait;        // all that came and was not given yet, in the order of the file: ...
    int next;              // ... from this one on they are still there
    int err;               // behind them nothing came, but this error, ...
    int32_t lost;          // ... for this reason (`reader_t.lost`)
} avi_order_t;

// Picks `f->best_effort_timestamp` for a picture of a lane dated here using FFmpeg's `guess_correct_pts`
// rule with per-lane counts that `avi_forget` resets on each jump (before FFmpeg 9.0, `avcodec_flush_buffers`
// leaves `pts_correction_num_faulty_pts` behind).
static void avi_best_effort(const reader_t *r, int stream_index, AVFrame *f) {
    avi_lane_t *l = r->avi != NULL && stream_index >= 0 && stream_index < 64 ? r->avi->lanes[stream_index] : NULL;
    if (l == NULL) {
        return;
    }
    const int64_t pts = f->pts;
    const int64_t dts = f->pkt_dts;
    if (dts != AV_NOPTS_VALUE) {
        l->faulty_dts += dts <= l->last_dts;
        l->last_dts = dts;
    } else if (pts != AV_NOPTS_VALUE) {
        l->last_dts = pts;
    }
    if (pts != AV_NOPTS_VALUE) {
        l->faulty_pts += pts <= l->last_pts;
        l->last_pts = pts;
    } else if (dts != AV_NOPTS_VALUE) {
        l->last_pts = dts;
    }
    if ((l->faulty_pts <= l->faulty_dts || dts == AV_NOPTS_VALUE) && pts != AV_NOPTS_VALUE) {
        f->best_effort_timestamp = pts;
    } else {
        f->best_effort_timestamp = dts;
    }
}

// None waits any more, and a keyframe has to come before one does again.
static void avi_stop(avi_lane_t *l) {
    l->delay = l->base_delay;
    l->n = l->is_counted = l->is_alone = 0;
    l->half = NULL;
    l->shown = AVI_NOWHERE;
}

static void avi_forget(reader_t *r) {
    avi_order_t *o = r->avi;
    if (o == NULL) {
        return;
    }
    for (; o->next < o->wait.n; o->next++) {
        av_packet_free(&o->wait.at[o->next]);
    }
    o->wait.n = o->next = 0;
    o->wait.bytes = 0;
    o->err = 0;
    o->lost = 0;
    for (int i = 0; i < 64; i++) {
        if (o->lanes[i] != NULL) {
            avi_stop(o->lanes[i]);
            o->lanes[i]->last_pts = o->lanes[i]->last_dts = INT64_MIN;
            o->lanes[i]->faulty_pts = o->lanes[i]->faulty_dts = 0;
        }
    }
}

static void avi_free(reader_t *r) {
    avi_order_t *o = r->avi;
    if (o == NULL) {
        return;
    }
    avi_forget(r);
    for (int i = 0; i < 64; i++) {
        if (o->lanes[i] != NULL) {
            av_parser_close(o->lanes[i]->parser);
            avcodec_free_context(&o->lanes[i]->ctx);
            av_free(o->lanes[i]);
        }
    }
    free(o->wait.at);
    av_freep(&r->avi);
}

// So many pictures of `st` wait to be shown where the film begins. Of HEVC the demuxer says that one does as soon as it has met a B
// picture. But the film may say of itself that none does: B pictures may refer to earlier ones alone, as encoders for calls, in cameras
// and in graphics chips make them, and are then shown in the order in which they are decoded. FFmpeg's decoder goes by what the film
// says, so it is asked. (That of H.264 goes by the demuxer.)
static int avi_waits(const reader_t *r, const AVStream *st) {
    const AVCodecParameters *par = st->codecpar;
    int n = avi_delay(r, st);
    const AVCodec *codec = n == 1 && par->codec_id == AV_CODEC_ID_HEVC ? avcodec_find_decoder(par->codec_id) : NULL;
    AVCodecContext *c = codec != NULL ? avcodec_alloc_context3(codec) : NULL;
    if (c != NULL && avcodec_parameters_to_context(c, par) >= 0) {
        c->thread_count = 1;
        n = avcodec_open2(c, codec, NULL) < 0 ? n : c->has_b_frames;
    }
    avcodec_free_context(&c);
    return FFMIN(n, AVI_HELD_MOST);
}

// The lane of `pkt` if its picture has to be dated here, else NULL. 0, or no memory.
static int avi_lane(reader_t *r, const AVPacket *pkt, avi_lane_t **lane) {
    const int i = pkt->stream_index;
    const AVCodecParameters *par = r->fmt->streams[i]->codecpar;
    *lane = NULL;
    if (i >= 64 || pkt->pts != AV_NOPTS_VALUE || pkt->dts == AV_NOPTS_VALUE || pkt->size <= 0 || avi_delay(r, r->fmt->streams[i]) <= 0) {
        return 0;
    }
    if (r->avi == NULL && (r->avi = av_mallocz(sizeof(*r->avi))) == NULL) {
        return AVERROR(ENOMEM);
    }
    avi_lane_t *l = r->avi->lanes[i];
    if (l == NULL) {
        l = av_mallocz(sizeof(*l));
        if (l == NULL) {
            return AVERROR(ENOMEM);
        }
        l->base_delay = l->delay = avi_waits(r, r->fmt->streams[i]);
        for (int d = 0; d <= AVI_HELD_MOST; d++) {
            l->raised[d] = AV_NOPTS_VALUE;
        }
        l->shown = AVI_NOWHERE;
        l->last_pts = l->last_dts = INT64_MIN;
        r->avi->lanes[i] = l;
    }
    if (l->ctx == NULL) {
        l->ctx = avcodec_alloc_context3(NULL);
        if (l->ctx == NULL || avcodec_parameters_to_context(l->ctx, par) < 0) {
            avcodec_free_context(&l->ctx);
            return AVERROR(ENOMEM);
        }
        l->parser = av_parser_init(par->codec_id);
        if (l->parser != NULL) {
            l->parser->flags |= PARSER_FLAG_COMPLETE_FRAMES;
        }
    }
    *lane = l->parser == NULL ? NULL : l;
    return 0;
}

// Lets go of the `i`-th that waits to be dated, or of the first field that stands behind them.
static void avi_let_go(avi_lane_t *l, int i) {
    if (i == l->n) {
        l->half = NULL;
        return;
    }
    l->n--;
    memmove(l->held + i, l->held + i + 1, (size_t)(l->n - i) * sizeof(*l->held));
}

// Whether `pkt`, which `parser` has just read, is one field of a picture and not both: of a second one behind the first in the same
// chunk that says nothing. Of HEVC each field is a picture of its own.
static int avi_is_field(const AVCodecParameters *par, const AVCodecParserContext *parser, const AVPacket *pkt) {
    return par->codec_id == AV_CODEC_ID_H264 &&
           (parser->picture_structure == AV_PICTURE_STRUCTURE_TOP_FIELD || parser->picture_structure == AV_PICTURE_STRUCTURE_BOTTOM_FIELD) &&
           h264_pictures(par, pkt) < 2;
}

// The last that came is the second field of `first`, and goes behind it into its packet. 0, or no memory.
static int avi_join(avi_order_t *o, AVPacket *first) {
    AVPacket **last = &o->wait.at[o->wait.n - 1];
    const int size = first->size, rc = av_grow_packet(first, (*last)->size);
    if (rc < 0) {
        return rc;
    }
    memcpy(first->data + size, (*last)->data, (size_t)(*last)->size);
    first->dts = (*last)->dts;
    first->duration = av_sat_add64(first->duration, (*last)->duration);
    first->flags |= (*last)->flags & AV_PKT_FLAG_CORRUPT;
    av_packet_free(last);
    o->wait.n--;
    o->wait.bytes -= COPY_HELD_EACH;
    return 0;
}

// The last that came, which is the last to be decoded so far, takes its place among those that wait in its lane. If enough of them
// do, it brings out the first. 0, or no memory.
static int avi_hold(reader_t *r, avi_lane_t *l) {
    AVPacket *pkt = r->avi->wait.at[r->avi->wait.n - 1];
    const AVCodecParameters *par = r->fmt->streams[pkt->stream_index]->codecpar;
    uint8_t *out = NULL;
    int n_out = 0;
    l->parser->output_picture_number = INT_MIN;
    av_parser_parse2(l->parser, l->ctx, &out, &n_out, pkt->data, pkt->size, AV_NOPTS_VALUE, AV_NOPTS_VALUE, -1);
    int64_t place = l->parser->output_picture_number;
    const int64_t now = pkt->dts;
    if (place == INT_MIN) {
        return 0; // no picture comes of it
    }
    const int is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0, is_field = avi_is_field(par, l->parser, pkt);
    const int is_second = is_field && l->half != NULL && l->parser->field_order != AV_FIELD_UNKNOWN &&
                          (!is_key || (l->half->flags & AV_PKT_FLAG_KEY) != 0);
    if (l->half != NULL && !is_second) { // that has no second field, and is never shown
        if (l->is_alone || (l->half->flags & AV_PKT_FLAG_KEY) != 0) {
            avi_stop(l); // of two in a row the decoder shows some after all, and without its keyframe it knows of no new count
        } else {
            l->half = NULL;
            l->is_alone = 1;
        }
    }
    if (is_key && !is_second) {
        l->is_counted = 1;
        l->since = now;
    }
    if (!l->is_counted) {
        return 0; // it needs a keyframe before the jump, and is never shown
    }
    if (is_second) {
        pkt = l->half;
        place = FFMIN(place, l->half_place);
        l->half = NULL;
        l->is_alone = 0;
        const int rc = avi_join(r->avi, pkt);
        if (rc < 0) {
            return rc;
        }
    } else if (is_field) {
        l->half = pkt;
        l->half_place = place;
        l->halves[l->n_halves++ % AVI_HALVES] = now;
        return 0;
    }
    l->dts = now;
    l->lasts = pkt->duration;
    while (l->delay < AVI_HELD_MOST && l->raised[l->delay + 1] != AV_NOPTS_VALUE && now >= l->raised[l->delay + 1]) {
        l->delay++;
    }
    const int is_b = l->parser->pict_type == AV_PICTURE_TYPE_B, is_h264 = par->codec_id == AV_CODEC_ID_H264;
    const int64_t last = l->n > 0 ? l->held[l->n - 1].place : l->shown;
    int is_taken = place == l->shown;
    for (int i = 0; i < l->n; i++) {
        is_taken |= l->held[i].place == place;
    }
    // A keyframe is shown behind all that came before it, or it begins a new count, as where films were joined.
    if (is_clean_break(par, pkt) || ((pkt->flags & AV_PKT_FLAG_KEY) != 0 && place <= last) || place < l->shown - AVI_BACK_MOST) {
        for (int i = 0; i < l->n; i++) {
            l->held[i].place -= AVI_ANEW;
        }
        l->shown = FFMAX(l->shown - AVI_ANEW, AVI_NOWHERE);
    } else if (is_h264 && (is_taken || (place < l->shown && !(is_b && l->is_b)))) {
        avi_stop(l); // a new count without a keyframe, since only a B picture is late, behind another one. Who is next nobody knows
        return 0;
    } else if (place < l->shown) { // it is late: the decoder brings it out at once, and has one more wait from here on
        const int next = FFMIN(FFMAX(l->delay, l->n + 1), AVI_HELD_MOST);
        if (next > l->delay) {
            const int64_t at = r->avi_from_key ? l->since : now;
            if (l->raised[next] == AV_NOPTS_VALUE || at < l->raised[next]) {
                l->raised[next] = at;
            }
        }
        l->delay = next;
        pkt->pts = now;
        return 0;
    }
    int i = l->n++;
    for (; i > 0 && l->held[i - 1].place > place; i--) {
        l->held[i] = l->held[i - 1];
    }
    l->held[i].pkt = pkt;
    l->held[i].place = place;
    l->held[i].is_b = is_b;
    if (l->n > l->delay) {
        l->held[0].pkt->pts = now;
        l->shown = l->held[0].place;
        l->is_b = l->held[0].is_b;
        avi_let_go(l, 0);
    }
    return 0;
}

// Whether the chunk at `dts` was read, and has only the first field of a picture. Such a one never brings a picture out.
static int avi_is_half(const reader_t *r, const AVStream *st, int64_t dts) {
    const avi_lane_t *l = r->avi != NULL && st->index < 64 ? r->avi->lanes[st->index] : NULL;
    for (unsigned i = 0; l != NULL && i < FFMIN(l->n_halves, AVI_HALVES); i++) {
        if (l->halves[i] == dts) {
            return 1;
        }
    }
    return 0;
}

// When the chunk came with which the picture in `pkt` begins: that of its first field, if each has one of its own.
static int64_t avi_began(const reader_t *r, AVStream *st, const AVPacket *pkt) {
    const int i = av_index_search_timestamp(st, av_sat_sub64(pkt->dts, 1), AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY);
    const AVIndexEntry *e = i < 0 ? NULL : avformat_index_get_entry(st, i);
    return e != NULL && e->pos + 8 == pkt->pos && avi_is_half(r, st, e->timestamp) ? e->timestamp : pkt->dts;
}

// How far apart the pictures are that lead up to the one at `dts`, but for those that an empty chunk holds. Where a chunk may have one
// field alone only those from the last keyframe on tell, which were all read: a jump may have passed over the others.
static int64_t avi_step(const reader_t *r, AVStream *st, int64_t dts) {
    const avi_lane_t *l = r->avi != NULL && st->index < 64 ? r->avi->lanes[st->index] : NULL;
    const int has_two = st->codecpar->field_order == AV_FIELD_TT || st->codecpar->field_order == AV_FIELD_BB;
    int64_t step = INT64_MAX, until = AV_NOPTS_VALUE;
    int i = av_index_search_timestamp(st, dts, AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY);
    for (int n = 0; n <= AVI_HELD_MOST && i >= 0; i--) {
        const int64_t at = avformat_index_get_entry(st, i)->timestamp, by = until == AV_NOPTS_VALUE ? 0 : av_sat_sub64(until, at);
        if (l != NULL && at < l->since && (l->n_halves > 0 || (has_two && n > 1))) {
            break;
        }
        if (!avi_is_half(r, st, at)) {
            step = by > 0 ? FFMIN(step, by) : step;
            until = at;
            n++;
        }
    }
    return step < INT64_MAX ? step : FFMAX(l != NULL ? l->lasts : 0, 1);
}

// An AVI counts its pictures, and FFmpeg takes the end of that count for the end of the film. Those that lie out of order there are all
// shown `delay` places later than they are counted, so without this the last of them were shown behind that end.
static void avi_lasts(reader_t *r) {
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        const int delay = avi_reorders(r, st) ? FFMIN(st->codecpar->video_delay, AVI_HELD_MOST) : avi_waits(r, st);
        if (delay > 0 && st->duration > 0 && r->fmt->duration > 0) { // unknown is less than 0
            const int64_t later = delay * FFMIN(avi_step(r, st, st->duration), INT64_MAX / (2 * AVI_HELD_MOST));
            r->fmt->duration = FFMAX(r->fmt->duration, near_us(av_sat_add64(st->duration, later), st->time_base));
        }
    }
}

// Nothing comes that would date those which still wait, or those of `only` that lane: they are shown one behind the other. When they
// are all the film has, no packet brought one out before the film was over, and the first is shown as soon as none has to be before
// it is decoded. A field without a second one is never shown.
static void avi_end(reader_t *r, const avi_lane_t *only) {
    for (int i = 0; i < 64; i++) {
        avi_lane_t *l = r->avi->lanes[i];
        if (l == NULL || (only != NULL && l != only)) {
            continue;
        }
        l->half = NULL;
        if (l->n == 0) {
            continue;
        }
        AVStream *st = r->fmt->streams[i];
        const int64_t step = FFMIN(avi_step(r, st, l->dts), INT64_MAX / (2 * AVI_HELD_MOST));
        int64_t begins = INT64_MAX, soon = INT64_MIN;
        for (int k = 0; k < l->n; k++) {
            begins = FFMIN(begins, l->held[k].pkt->pos);
            soon = FFMAX(soon, av_sat_sub64(l->held[k].pkt->dts, k * step));
        }
        const AVIndexEntry *first = avformat_index_get_entry(st, 0);
        const int is_all = l->shown == AVI_NOWHERE && (first == NULL || begins <= first->pos + 8); // the index has the header of the chunk
        const int64_t from = is_all ? soon : av_sat_add64(l->dts, (l->delay - l->n + 1) * step);
        for (int k = 0; k < l->n; k++) {
            l->held[k].pkt->pts = av_sat_add64(from, k * step);
            l->held[k].pkt->duration = step;
        }
        l->n = 0;
        l->shown = AVI_NOWHERE;
    }
}

// The lane of the first of all that wait, and where it stands there: `n` for a first field, -1 = it waits for nothing.
static avi_lane_t *avi_first(const avi_order_t *o, int *at) {
    const AVPacket *first = o->wait.at[o->next];
    avi_lane_t *l = first->stream_index < 64 ? o->lanes[first->stream_index] : NULL;
    *at = l != NULL && l->half == first ? l->n : -1;
    for (int i = 0; l != NULL && i < l->n; i++) {
        *at = l->held[i].pkt == first ? i : *at;
    }
    return l;
}

// Whether the next packet, or why there is none, is there without anything being read. One that nobody wants any more keeps none
// waiting.
static int avi_is_ready(const reader_t *r) {
    const avi_order_t *o = r->avi;
    int at = -1;
    if (o == NULL || o->next == o->wait.n) {
        return o != NULL && o->err < 0;
    }
    avi_first(o, &at);
    return at < 0 || is_unread(r, o->wait.at[o->next]->stream_index);
}

// Gives the first of all that wait, dated or not, or else why nothing comes behind them. 0 = neither.
static int avi_take(reader_t *r, AVPacket *pkt, int *rc) {
    avi_order_t *o = r->avi;
    if (o == NULL || (o->next == o->wait.n && o->err == 0)) {
        return 0;
    }
    if (o->next < o->wait.n) {
        int at = -1;
        avi_lane_t *l = avi_first(o, &at);
        if (at >= 0) {
            avi_let_go(l, at);
        }
        take_first(&o->wait, &o->next, pkt);
        o->wait.bytes -= (int64_t)pkt->size + COPY_HELD_EACH;
        *rc = 0;
        return 1;
    }
    *rc = o->err;
    r->lost = r->lost == 0 ? o->lost : r->lost;
    o->err = 0;
    o->lost = 0;
    return 1;
}

// The next packet, dated. While `no_wait` says so it reads no more than one that may not be there yet, and then answers EAGAIN.
static int avi_read(reader_t *r, AVPacket *pkt) {
#if !defined(__EMSCRIPTEN__)
    int n = 0; // so many were read
#endif
    for (;;) {
        int rc = 0;
        if (avi_is_ready(r) && avi_take(r, pkt, &rc)) {
            return rc;
        }
#if !defined(__EMSCRIPTEN__)
        if (n++ > 0 && r->no_wait && !can_peek_now(r)) {
            return AVERROR(EAGAIN);
        }
#endif
        const int32_t had_lost = r->lost;
        rc = read_raw(r, pkt);
        const int over = rc < 0 || r->lost != had_lost, waits = r->avi != NULL && r->avi->next < r->avi->wait.n;
        avi_lane_t *l = NULL;
        if (!over) {
            rc = avi_lane(r, pkt, &l);
            if (rc < 0) {
                av_packet_unref(pkt);
                return rc;
            }
        }
        if (!waits && l == NULL) {
            return rc;
        }
        avi_order_t *o = r->avi;
        if (over) { // what came before that is given first
            if (rc >= 0) { // the input broke off in this one
                av_packet_unref(pkt);
            }
            o->err = rc < 0 ? rc : AVERROR(EIO);
            o->lost = r->lost;
            r->lost = had_lost;
            avi_end(r, NULL);
            continue;
        }
        const int64_t bytes = (int64_t)pkt->size + COPY_HELD_EACH;
        rc = put_behind(&o->wait, &o->next, pkt);
        if (rc < 0) {
            av_packet_unref(pkt);
            return rc;
        }
        o->wait.bytes += bytes;
        rc = l == NULL ? 0 : avi_hold(r, l);
        if (rc < 0) {
            return rc;
        }
        int at = -1;
        l = o->wait.bytes > AVI_WAIT_MOST ? avi_first(o, &at) : NULL;
        if (at >= 0) { // too much lies behind the first
            avi_end(r, l);
        }
    }
}
