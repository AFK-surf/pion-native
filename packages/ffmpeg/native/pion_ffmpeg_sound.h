// The next sound alone: a part of pion_ffmpeg.c, included once at its end. The browser's build has only what `reader_next` needs.
//
// Who plays pictures and sound out of one input that comes only once needs the sound some time ahead, and has no room for as many
// decoded pictures. So the packets of pictures on the way to it are put aside as they are, and `reader_next` takes them from there.
// How far the film went by them also tells where it has no sound, or has that far behind in the file: whoever cannot go on without
// it gets silence there.

#define QUIET_US  INT64_C(10000000)  // streams of a file lie at most this far apart (FFmpeg's own limit)
#define APART_US  INT64_C(600000000) // pictures further apart are of two recordings
#define NEEDED_US INT64_C(2000000)   // whoever needs the sound now goes without it behind so much of the film
#define HUSH_US   20000              // no block of silence is shorter, but before a jump of the clock

// Takes down that the film went on by this packet of a picture.
static void film_on(reader_t *r, const AVPacket *pkt) {
    r->largest = FFMAX(r->largest, pkt->size);
    int64_t ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
    if (ts == AV_NOPTS_VALUE) {
        return;
    }
    int64_t now = clamp_us(near_us(ts, r->fmt->streams[pkt->stream_index]->time_base) - r->start_us);
    int64_t was = r->film_us == PION_FFMPEG_UNKNOWN ? now : r->film_us;
    int jumps = now - was > APART_US || was - now > 1000000; // the clock was set anew, as where recordings were joined
    for (int i = 0; i < r->n_audio; i++) {
        const decoder_t *d = &r->audio[i];
        quiet_t *q = &r->audio[i].quiet;
        int came = q->since_us == 0 && q->to_us == PION_FFMPEG_UNKNOWN; // since the last picture
        if (jumps && came && llabs(d->next_us - now) < llabs(d->next_us - was)) {
            q->film_us = q->jump_us = 0; // by the new clock already
        } else if (jumps) {
            q->jump_us = clamp_us(q->jump_us + now - was);
            q->jump_at = q->film_us;
        } else { // what went by from where the sound ends, unless that has another clock
            int64_t from = FFMAX(was, r->skip_us); // UNKNOWN comes before all
            q->since_us += FFMAX(now - from, 0);
            from = q->jump_us == 0 && d->next_us - now <= QUIET_US ? FFMAX(from, d->next_us) : from;
            q->film_us += FFMAX(now - from, 0);
        }
    }
    r->jump_pos = jumps && is_container(r, "mpeg") ? pkt->pos : r->jump_pos;
    r->film_us = jumps ? now : FFMAX(now, was);
}

// Whether silence was given in place of this sound, which comes too late then. What comes behind it may be in time again, so nobody
// goes without that any sooner than at first.
static int is_late(const reader_t *r, decoder_t *d, int64_t pts, int64_t dur) {
    quiet_t *q = &d->quiet;
    q->since_us = 0;
    if (q->to_us != PION_FFMPEG_UNKNOWN && q->jump_us == 0 && pts + dur <= q->to_us) {
        d->next_us = q->to_us;
        return 1;
    }
    int64_t behind = r->film_us == PION_FFMPEG_UNKNOWN ? 0 : r->film_us - d->next_us; // in the file it may lie behind its pictures
    q->film_us = behind > 0 && behind <= QUIET_US ? behind : 0;
    q->jump_us = 0;
    q->to_us = PION_FFMPEG_UNKNOWN;
    return 0;
}

// A picture can carry a second compressed plane in its side data (Matroska with alpha).
static int64_t aside_bytes(const AVPacket *pkt) {
    int64_t bytes = (int64_t)pkt->size + COPY_HELD_EACH;
    for (int i = 0; i < pkt->side_data_elems; i++) {
        bytes += (int64_t)pkt->side_data[i].size;
    }
    return bytes;
}

// The first packet that waits into `pkt`. 0 = none does.
static int take_aside(reader_t *r, AVPacket *pkt) {
    packets_t *q = &r->aside;
    if (r->aside_next == q->n) {
        return 0;
    }
    av_packet_move_ref(pkt, q->at[r->aside_next]);
    av_packet_free(&q->at[r->aside_next++]);
    q->bytes -= aside_bytes(pkt);
    if (r->aside_next == q->n) {
        r->aside_next = q->n = 0;
    }
    return 1;
}

// Lets go of the packets that wait, and of what is known of the place where the reader was.
static void forget_aside(reader_t *r) {
    for (int i = r->aside_next; i < r->aside.n; i++) {
        av_packet_free(&r->aside.at[i]);
    }
    r->aside.n = r->aside_next = 0;
    r->aside.bytes = 0;
    r->ended = 0;
    r->jump_pos = 0;
    r->film_us = PION_FFMPEG_UNKNOWN;
    for (int i = 0; i < r->n_audio; i++) {
        r->audio[i].quiet = (quiet_t){.to_us = PION_FFMPEG_UNKNOWN};
    }
}

#if !defined(__EMSCRIPTEN__)
// Whether a reader finds `enough` bytes from `pos` on, or an end. If not, they are asked for, and nobody waits.
static int feed_has(feed_t *f, int64_t pos, int64_t enough) {
    pion_ffmpeg_lock(&f->lock);
    int64_t end = f->size - pos < enough ? f->size : pos + enough;
    int64_t gap = feed_gap(f, pos, end);
    int has = gap >= end || f->status != 0;
    if (!has) {
        feed_ask(f, gap);
    }
    pion_ffmpeg_unlock(&f->lock);
    return has;
}

// The same of parts, which are not asked for.
static int parts_has(parts_t *p) {
    pion_ffmpeg_lock(&p->bell->lock);
    int has = p->first != NULL || p->end != 0 || p->status != 0;
    pion_ffmpeg_unlock(&p->bell->lock);
    return has;
}

static int can_peek_now(const reader_t *r) {
    if (r->feed != NULL) {
        // Leave room for one more refill of the demuxer's buffer. Asking for another whole download here would
        // keep the reader from using even the first 128 KiB until the second request had been answered.
        int64_t enough = FFMIN(r->largest + r->io->buffer_size, FEED_MOST / 2);
        return feed_has(r->feed, r->mem_pos, enough);
    }
    return r->parts == NULL || parts_has(r->parts);
}

// Whether to read on without waiting. The next packet may be as large as any before.
static int has_more(const reader_t *r) {
    if ((r->seen_next < r->seen.n && !seen_needs_peek(r)) || (r->seen_next == r->seen.n && r->seen_err < 0)) {
        return 1;
    }
    return can_peek_now(r);
}

// Keeps a packet of a picture until `reader_next` takes it.
static int put_aside(reader_t *r, AVPacket *pkt) {
    packets_t *q = &r->aside;
    if (q->n == q->cap && r->aside_next > q->n / 2) { // room for more is where the taken ones were
        q->n -= r->aside_next;
        memmove(q->at, q->at + r->aside_next, (size_t)q->n * sizeof(*q->at));
        r->aside_next = 0;
    }
    int64_t bytes = aside_bytes(pkt);
    int rc = put_last(q, pkt);
    q->bytes += rc < 0 ? 0 : bytes;
    return rc;
}

// Silence in place of sound that did not come, for all that the film went on without any but the last `patience`, and at most
// `longest`. Its times are by the clock of the pictures. 0 = none is due.
static int64_t give_quiet(const reader_t *r, decoder_t *d, int64_t patience, int64_t longest, uint8_t **out, int64_t *info) {
    quiet_t *q = &d->quiet;
    int64_t due = q->since_us < patience ? 0 : FFMIN(q->film_us - patience, longest);
    if (due < HUSH_US) {
        return 0;
    }
    if (q->jump_us != 0 && q->jump_at >= 1000) {
        due = FFMIN(due, q->jump_at);
    } else if (q->jump_us != 0) { // from here on by the new clock
        q->jump_us = 0;
    }
    if (d->out_rate == 0) { // nothing of it was decoded so far
        const AVCodecContext *c = d->ctx;
        d->out_rate = r->want_rate != 0 ? r->want_rate : c->sample_rate > 0 ? FFMIN(c->sample_rate, PION_FFMPEG_MAX_RATE) : 48000;
        d->out_channels = r->want_channels != 0         ? r->want_channels
                          : c->ch_layout.nb_channels > 0 ? FFMIN(c->ch_layout.nb_channels, PION_FFMPEG_MAX_CHANNELS)
                                                         : 2;
    }
    int64_t at = clamp_us(r->film_us - q->film_us - q->jump_us), n = FFMAX(av_rescale(due, d->out_rate, 1000000), 1);
    int64_t size = give_silence(r, d, n, at, out, info);
    if (size > 0) {
        info[3] = 1;
        d->next_us = q->to_us = clamp_us(at + info[2]);
        q->film_us -= info[2];
        q->jump_at -= info[2];
        d->gave = 1;
    }
    return size;
}

// At the limit (-2) only reading a picture can make room. Missing input (-1) can come by itself.
static int64_t reader_next_sound(reader_t *r, int64_t most, int wait, uint8_t **out, int64_t *info) {
    if (r->audio[0].index < 0) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    for (;;) {
        int full = r->aside.bytes >= most;
        int over = 1;
        for (int i = 0; i < r->n_audio; i++) {
            decoder_t *d = &r->audio[i];
            int64_t n = poll_decoder(r, d, out, info);
            // Do not forge silence while initial undated frames are held awaiting their timestamp anchor:
            // let the `full` branch below return -2 so the caller drains video and keeps feeding audio.
            int holding = !d->undated.dated && d->undated.n > d->undated.head;
            if (n == 0 && !d->done && !holding) {
                n = give_quiet(r, d, QUIET_US, 1000000, out, info);
            }
            // A feed supplies a file in pieces. Waiting for the next piece must not cut off sound that would
            // come in time if the whole file were here.
            if (n == 0 && !d->done && !holding && wait && r->feed == NULL) {
                n = give_quiet(r, d, full ? 0 : NEEDED_US, 100000, out, info);
            }
            if (n != 0) {
                return n;
            }
            over = over && d->done;
        }
        if (over || r->ended || r->eof) {
            // Where pictures are wanted, let reader_next report the cut after the last of them.
            if (over && r->video.index < 0 && breaks_off(r, PION_FFMPEG_UNKNOWN)) {
                return cut_says(r, NULL);
            }
            return over ? 0 : AVERROR_BUG; // told to drain, a decoder only ever has a frame or its end
        }
        if (full || (!wait && !has_more(r))) {
            info[0] = full ? -2 : -1;
            return 0;
        }
        r->no_wait = !wait;
        int rc = read_whole(r, r->pkt);
        r->no_wait = 0;
        if (rc == AVERROR(EAGAIN)) {
            av_packet_unref(r->pkt);
            info[0] = -1;
            return 0;
        }
        if (lost_in(r, rc) != 0) {
            av_packet_unref(r->pkt);
            return r->lost;
        }
        if (rc == AVERROR_EOF) {
            r->ended = 1;
            for (int i = 0; i < r->n_audio; i++) {
                avcodec_send_packet(r->audio[i].ctx, NULL);
            }
            continue;
        }
        if (rc < 0) {
            return status_of(rc);
        }
        decoder_t *d = decoder_of(r, r->pkt->stream_index);
        if (d == &r->video) {
            film_on(r, r->pkt);
            rc = put_aside(r, r->pkt);
        } else {
            rc = d == NULL ? 0 : send_sound(r, d, r->pkt);
        }
        av_packet_unref(r->pkt);
        if (rc < 0) {
            return d == &r->video ? status_of(rc) : input_decode_err(r, r->fmt->streams[d->index], d->ctx->codec, status_of(rc));
        }
    }
}

int64_t pion_ffmpeg_reader_next_sound(int64_t h, int64_t most, int32_t wait, uint8_t **out, int64_t *info) {
    if (out == NULL || info == NULL || most <= 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    memset(info, 0, 9 * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    if (r->capture != NULL) {
        release(s);
        return PION_FFMPEG_E_BAD_ARG;
    }
    AVFrame *kept = NULL;
    if (r->waits) { // the picture that found no room stays in its frame
        kept = r->frame;
        r->frame = av_frame_alloc();
        r->waits = 0;
    }
    NET_ENTER(r);
    int64_t n = r->frame == NULL ? PION_FFMPEG_E_NOMEM : reader_next_sound(r, most, wait, out, info);
    NET_LOOK(r);
    int64_t st = NET_LEAVE(r, n);
    if (kept != NULL) {
        av_frame_free(&r->frame);
        r->frame = kept;
        r->waits = 1;
    }
    release(s);
    if (n > 0 && st < 0) { // out of a place where this reader may not read
        free(*out);
        *out = NULL;
    }
    return st;
}
#endif
