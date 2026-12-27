// The next sound alone, and which sound goes with which pictures: a part of pion_ffmpeg.c, included once at its end. The browser's
// build has only what `reader_next` needs.
//
// Who plays pictures and sound out of one input that comes only once needs the sound some time ahead, and has no room for as many
// decoded pictures. So the packets of pictures on the way to it are put aside as they are, and `reader_next` takes them from there.
// How far the film went by them also tells where it has no sound, or has that far behind in the file: whoever cannot go on without
// it gets silence there.
//
// An input may be several recordings one behind the other, as a camera or a recorder of broadcasts leaves them, each with a clock
// that begins anew, and some of them may have no sound. By their times alone the sound of the third would follow that of the
// first. So everything here goes by one line of the film (`joined`), on which each packet of sound gets its place (`settle`).

#define QUIET_US  INT64_C(10000000)  // streams of a file lie at most this far apart (FFmpeg's own limit)
#define APART_US  INT64_C(600000000) // pictures further apart are of two recordings
#define NEEDED_US INT64_C(2000000)   // whoever needs the sound now goes without it behind so much of the film
#define HUSH_US   20000              // no block of silence is shorter, but before a jump of the clock
#define JOINED    ((int)(sizeof(((reader_t *)0)->joined) / sizeof(((reader_t *)0)->joined[0])))

static int64_t line_place(const reader_t *r, int k, int64_t us) { return clamp_us(r->joined[k].at_us + us - r->joined[k].by_us); }
static int64_t line_time(const reader_t *r, int k, int64_t place) { return clamp_us(r->joined[k].by_us + place - r->joined[k].at_us); }

// Where a packet lies in the file, of MPEG-TS and MPEG-PS: these give it only once the next one of its stream begins, so the last
// pictures of a recording come behind the first sound of the next, and its last sound may come only with that of the one after.
static int64_t lies_at(const reader_t *r, const AVPacket *pkt) { return is_container(r, "mpeg") ? pkt->pos : -1; }

// Another recording begins with this picture.
static void join(reader_t *r, const AVPacket *pkt, int64_t shown_us) {
    if (r->n_joined == JOINED) { // nobody has the sound of the first any more
        memmove(r->joined, r->joined + 1, (size_t)(--r->n_joined) * sizeof(*r->joined));
        r->n_left++;
        for (int i = 0; i < r->n_audio; i++) {
            decoder_t *d = &r->audio[i];
            d->past |= d->quiet.of == 0;
            d->quiet.of -= d->quiet.of > 0;
            d->quiet.heard_us = FFMAX(d->quiet.heard_us, r->joined[0].at_us);
        }
    }
    int64_t pos = lies_at(r, pkt);
    r->joined[r->n_joined].at_us = r->gone_us;
    r->joined[r->n_joined].by_us = shown_us;
    r->joined[r->n_joined].pos = pos;
    r->joined[r->n_joined++].end_pos = pos;
}

// A packet of a picture says of which recording it is until its decoder gets it, which may be when `joined` has that no more.
static void put_recording(const reader_t *r, AVPacket *pkt) {
    pkt->opaque = (void *)(intptr_t)(r->n_left + FFMAX(r->n_joined - 1, 0));
}

// The film goes on by this packet of a picture. Whether that begins another recording.
static int film_goes(reader_t *r, AVPacket *pkt) {
    r->largest = FFMAX(r->largest, pkt->size);
    const AVRational tb = r->fmt->streams[pkt->stream_index]->time_base;
    int64_t ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
    int64_t pos = lies_at(r, pkt);
    if (ts == AV_NOPTS_VALUE) {
        if (r->n_joined > 0 && pos > r->joined[r->n_joined - 1].end_pos) {
            r->joined[r->n_joined - 1].end_pos = pos;
        }
        put_recording(r, pkt);
        return 0;
    }
    int64_t now = clamp_us(near_us(ts, tb) - r->start_us), was = r->gone_us, lasts = near_us(pkt->duration, tb);
    int begins = r->n_joined == 0;
    int64_t on = begins ? 0 : now - r->film_us;
    int jumps = on > APART_US || on < -1000000; // the clock was set anew, as where recordings were joined
    r->gone_us = clamp_us(was + (jumps ? r->last_us : FFMAX(on, 0)));
    r->last_us = lasts > 0 && lasts <= APART_US ? lasts : on > 0 && !jumps ? on : r->last_us;
    r->film_us = begins || jumps ? now : FFMAX(r->film_us, now);
    if (begins || jumps) {
        join(r, pkt, pkt->pts != AV_NOPTS_VALUE ? clamp_us(near_us(pkt->pts, tb) - r->start_us) : now);
    } else if (pos > r->joined[r->n_joined - 1].end_pos) {
        r->joined[r->n_joined - 1].end_pos = pos;
    }
    put_recording(r, pkt);
    for (int i = 0; i < r->n_audio; i++) {
        quiet_t *q = &r->audio[i].quiet;
        if (begins) { // behind a seek nothing is due before the target
            q->came_us = r->skip_us == PION_FFMPEG_UNKNOWN ? 0 : FFMAX(line_place(r, 0, r->skip_us), 0);
            q->heard_us = FFMAX(q->came_us, line_place(r, 0, r->audio[i].next_us));
        }
        if (q->heard_us > FFMAX(r->gone_us, q->came_us) + QUIET_US) { // that sound has another clock than all these pictures
            q->heard_us = FFMAX(was, q->came_us);
        }
    }
    return begins || jumps;
}

// Takes down that the film went on by this packet of a picture, unless `look_ahead` has. What devices give is one recording.
static void film_on(reader_t *r, AVPacket *pkt) {
    if (r->ahead > 0) {
        r->ahead--;
    } else if (r->capture == NULL) {
        film_goes(r, pkt);
    }
}

#if defined(__EMSCRIPTEN__)
static int look_ahead(reader_t *r, AVPacket *pkt, int wait) { return (void)r, (void)pkt, (void)wait, 1; }
static int64_t poll_sound(reader_t *r, decoder_t *d, uint8_t **out, int64_t *info) { return poll_decoder(r, d, out, info); }
#else
static int look_ahead(reader_t *r, AVPacket *pkt, int wait);
#endif

// Finds the recording that this packet of sound is of, before its decoder gets it. Its time does not say: with one that is early it
// may be the first of the next recording, or lie far behind its pictures in the file, as in many a broadcast. But the sound of a
// recording goes on where it ended, lies about as far behind the pictures as the one before (`lag_us`), and never before those of
// the recording in front. Where that is not enough, the pictures that come next tell, which somebody has to want: who asked for
// silence gets that first where there was no sound since then (`owed_us`), and who sought a time loses nothing of a recording
// behind the one in which it was found (`past`). 1, or an error; 0 = without `wait`, the input has to give more first, and the
// packet was put back.
// Whether another packet of `pkt`'s stream already lies in `seen`, and continues right behind `ends` (within 2 ms).
// 1 = continues, -1 = jumps or overlaps (so `pkt` ends the previous recording), 0 = none is in `seen`.
static int seen_goes_on(const reader_t *r, const AVPacket *pkt, int64_t ends) {
    const AVStream *st = r->fmt->streams[pkt->stream_index];
    for (int i = r->seen_next; i < r->seen.n; i++) {
        const AVPacket *p = r->seen.at[i];
        if (p->stream_index == pkt->stream_index && shown_at(p) != AV_NOPTS_VALUE) {
            int64_t next_at = clamp_us(near_us(shown_at(p), st->time_base) - r->start_us);
            return llabs(next_at - ends) <= 2000 ? 1 : -1;
        }
    }
    return 0;
}

static int settle(reader_t *r, decoder_t *d, AVPacket *pkt, int wait) {
    quiet_t *q = &d->quiet;
    const AVStream *st = r->fmt->streams[pkt->stream_index];
    int64_t ts = shown_at(pkt), lasts = lasts_us(pkt, st);
    if (r->video.index < 0 || r->capture != NULL || ts == AV_NOPTS_VALUE) {
        q->ends_us = q->ends_us == PION_FFMPEG_UNKNOWN ? PION_FFMPEG_UNKNOWN : clamp_us(q->ends_us + lasts);
        return 1;
    }
    int64_t at = clamp_us(near_us(ts, st->time_base) - r->start_us), ends = clamp_us(at + lasts), pos = lies_at(r, pkt);
    int goes_on = q->ends_us != PION_FFMPEG_UNKNOWN && llabs(at - q->ends_us) <= 100000;
    int64_t end_pos = r->n_joined > q->of ? r->joined[q->of].end_pos : -1;
    // A flushed last packet of the current recording in MPEG-TS/PS lies before its later pictures,
    // unlike the first packet of a new recording that continues the same clock behind silence.
    int flushed = goes_on && pos >= 0 && end_pos >= 0 && pos < end_pos;
    int k = 0;
    int64_t film = 0, place = 0;
    for (int looked = 0; r->n_joined > 0; looked = 1) {
        int next = q->of + 1; // the first of those whose pictures begin behind this packet, or may do so
        while (next < r->n_joined && (pos < 0 || r->joined[next].pos <= pos)) {
            next++;
        }
        film = next < r->n_joined ? FFMIN(r->gone_us, r->joined[next].at_us) : r->gone_us;
        k = q->of;
        place = line_place(r, k, at);
        int64_t err = llabs(place - (film - q->lag_us));
        // Only the recording this sound already belonged to carries its old lag; candidates behind silence start at 0.
        for (int i = k + 1; i <= next && i < r->n_joined && !(flushed && next == q->of + 1); i++) {
            int64_t other = line_place(r, i, at);
            int64_t oerr = llabs(other - film);
            int can_switch = !(goes_on && next == q->of + 1);
            if (!can_switch && oerr <= 500000 && clamp_us(other + lasts) >= r->joined[i].at_us) {
                int follow = seen_goes_on(r, pkt, ends);
                can_switch = follow > 0 || (follow == 0 && llabs(at - q->ends_us) > 2000);
            }
            if (oerr <= err && can_switch) {
                k = i;
                place = other;
                err = oerr;
            }
        }
        if (looked || (flushed && next == q->of + 1) || (err <= 500000 && !(k > q->of && next == r->n_joined))) {
            break;
        }
        int rc = look_ahead(r, pkt, wait);
        if (rc <= 0) {
            return rc;
        }
    }
    if (k > q->of) {
        d->past = 1;
        int64_t to = FFMIN(place, r->gone_us), begins = r->joined[k].at_us;
        to = to > begins && to - begins < HUSH_US ? begins : to;
        q->owed_us = r->hushes && to - q->heard_us >= HUSH_US ? to : 0;
    }
    int stale = k == q->of && goes_on && r->gone_us - q->came_us >= 1000000;
    if (!stale) { // else it is the last of that sound, which MPEG-TS gives only now
        q->lag_us = film - place;
        if (d->past || ends > r->skip_us) {
            q->came_us = FFMAX(q->came_us, r->gone_us);
        }
    }
    q->of = k;
    q->ends_us = ends;
    return 1;
}

// Whether silence was given in place of this sound, which comes too late then. What comes behind it may be in time again, so nobody
// goes without that any sooner than at first.
static int is_late(const reader_t *r, decoder_t *d, int64_t pts, int64_t dur) {
    quiet_t *q = &d->quiet;
    if (r->n_joined == 0) {
        return 0;
    }
    int64_t ends = line_place(r, q->of, clamp_us(pts + dur));
    if (q->hushed && ends <= q->heard_us) {
        d->next_us = line_time(r, q->of, q->heard_us);
        return 1;
    }
    q->hushed = 0;
    q->heard_us = FFMAX(q->heard_us, ends >= r->gone_us - QUIET_US ? ends : r->gone_us);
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
    int took = take_first(&r->aside, &r->aside_next, pkt);
    r->aside.bytes -= took ? aside_bytes(pkt) : 0;
    return took;
}

// Lets go of the packets that wait, and of what is known of the place where the reader was.
static void forget_aside(reader_t *r) {
    for (int i = r->aside_next; i < r->aside.n; i++) {
        av_packet_free(&r->aside.at[i]);
    }
    r->aside.n = r->aside_next = 0;
    r->aside.bytes = 0;
    r->ended = r->ahead = r->n_joined = 0;
    r->gone_us = r->last_us = r->n_left = r->recording = 0;
    for (int i = 0; i < r->n_audio; i++) {
        r->audio[i].quiet = (quiet_t){.ends_us = PION_FFMPEG_UNKNOWN};
    }
}

// Parts only go forward: what they have before `to_us` will be left out, and no silence is due for it either.
static void pass_over(reader_t *r, int64_t to_us) {
    r->video.past = 0;
    for (int i = 0; i < r->n_audio; i++) {
        quiet_t *q = &r->audio[i].quiet;
        int k = r->n_joined - 1;
        while (k > 0 && r->joined[k].at_us > q->heard_us + 999) {
            k--;
        }
        int64_t to = r->n_joined == 0 ? 0 : line_place(r, k, to_us);
        r->audio[i].past = r->n_joined > 0 && q->of > k;
        q->hushed = 0;
        q->came_us = FFMAX(q->came_us, to);
        q->heard_us = FFMAX(q->heard_us, to);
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
    if ((r->seen_next < r->seen.n && !seen_needs_peek(r)) ||
        (r->seen_next == r->seen.n && (r->seen_err < 0 || r->seen_lost != 0))) {
        return 1;
    }
    return can_peek_now(r);
}

// Whether one more packet may come without waiting: only what is not in the demuxer's buffer yet has to be there.
static int has_next(const reader_t *r) {
    if (r->feed == NULL && r->parts == NULL) {
        return 1;
    }
    int64_t enough = r->largest + COPY_HELD_EACH - (r->io->buf_end - r->io->buf_ptr);
    return enough <= 0 || (r->feed != NULL ? feed_has(r->feed, r->mem_pos, enough) : parts_has(r->parts));
}

// Puts a packet behind those that wait from `*next` on: room for more is where the taken ones were.
static int put_behind(packets_t *q, int *next, AVPacket *pkt) {
    if (q->n == q->cap && *next > q->n / 2) {
        q->n -= *next;
        memmove(q->at, q->at + *next, (size_t)q->n * sizeof(*q->at));
        *next = 0;
    }
    return put_last(q, pkt);
}

// Keeps a packet of a picture until `reader_next` takes it.
static int put_aside(reader_t *r, AVPacket *pkt) {
    int64_t bytes = aside_bytes(pkt);
    int rc = put_behind(&r->aside, &r->aside_next, pkt);
    r->aside.bytes += rc < 0 ? 0 : bytes;
    return rc;
}

// One more packet for `read_on`, or in `seen_err`/`seen_lost` why there is none. 0, or no memory.
static int read_ahead(reader_t *r) {
    AVPacket *pkt = av_packet_alloc();
    int rc = pkt == NULL ? AVERROR(ENOMEM) : 0;
    if (rc == 0) {
        int32_t had_lost = r->lost;
        int got = read_wanted(r, pkt);
        if (had_lost == 0 && r->lost != 0) {
            r->seen_lost = r->lost;
            r->lost = 0;
        }
        if (got < 0) {
            r->seen_err = got;
        } else if (r->seen_lost != 0) {
            r->seen_err = AVERROR(EIO); // a packet that was cut short
        } else {
            rc = put_seen(r, pkt);
        }
    }
    av_packet_free(&pkt);
    return rc;
}

// Reads on behind this packet of sound to the first picture that lies behind it in the file or begins another recording, and
// leaves all that for `read_on`. It goes no further than a second of this sound, since a picture may stay for long. 1, or as
// `settle` answers.
static int look_ahead(reader_t *r, AVPacket *pkt, int wait) {
    const AVRational tb = r->fmt->streams[pkt->stream_index]->time_base;
    int64_t pos = lies_at(r, pkt), us = near_us(shown_at(pkt), tb);
    int pictures = 0;
    for (int n = 0; n < 512 && r->seen_err >= 0 && r->seen_lost == 0; n++) {
        int rc = 0;
        if (r->seen_next + n == r->seen.n) {
            if (!wait && !has_next(r)) { // so the caller comes again, and then begins with this one
                return put_seen_front(r, pkt);
            }
            rc = read_ahead(r);
        }
        if (rc < 0 || r->seen_err < 0 || r->seen_lost != 0) {
            return rc < 0 ? rc : 1;
        }
        AVPacket *p = r->seen.at[r->seen_next + n];
        if (p->stream_index == r->video.index) {
            int begins = pictures++ == r->ahead && film_goes(r, p);
            r->ahead = FFMAX(r->ahead, pictures);
            if (begins || pos < 0 || p->pos < 0 || p->pos > pos) {
                return 1;
            }
        } else if (p->stream_index == pkt->stream_index && shown_at(p) != AV_NOPTS_VALUE && near_us(shown_at(p), tb) - us > 1000000) {
            return 1;
        }
    }
    return 1;
}

// Silence for what comes behind `heard_us`, as long as `due` at most and never into another recording. Its times are by the clock of
// the pictures there.
static int64_t give_still(reader_t *r, decoder_t *d, int64_t due, uint8_t **out, int64_t *info) {
    quiet_t *q = &d->quiet;
    int k = r->n_joined - 1;
    while (k > 0 && r->joined[k].at_us > q->heard_us + 999) { // what is shorter than a millisecond is no block
        k--;
    }
    int64_t from = FFMAX(q->heard_us, r->joined[k].at_us), to = q->heard_us + due;
    to = k + 1 < r->n_joined ? FFMIN(to, r->joined[k + 1].at_us) : to;
    if (d->out_rate == 0) { // nothing of it was decoded so far
        const AVCodecContext *c = d->ctx;
        d->out_rate = r->want_rate != 0 ? r->want_rate : c->sample_rate > 0 ? FFMIN(c->sample_rate, PION_FFMPEG_MAX_RATE) : 48000;
        d->out_channels = r->want_channels != 0         ? r->want_channels
                          : c->ch_layout.nb_channels > 0 ? FFMIN(c->ch_layout.nb_channels, PION_FFMPEG_MAX_CHANNELS)
                                                         : 2;
    }
    int64_t size = give_silence(r, d, FFMAX(av_rescale(to - from, d->out_rate, 1000000), 1), line_time(r, k, from), out, info);
    if (size > 0) {
        info[3] = 1;
        d->next_us = clamp_us(info[1] + info[2]);
        q->heard_us = clamp_us(from + info[2]);
        q->hushed = d->gave = 1;
        r->recording = r->n_left + k;
    }
    return size;
}

// Silence in place of sound that did not come, for all that the film went on without any but the last `patience`, and at most
// `longest`. 0 = none is due.
static int64_t give_quiet(reader_t *r, decoder_t *d, int64_t patience, int64_t longest, uint8_t **out, int64_t *info) {
    const quiet_t *q = &d->quiet;
    int64_t due = r->n_joined == 0 || r->gone_us - q->came_us < patience ? 0 : FFMIN(r->gone_us - patience - q->heard_us, longest);
    return due < HUSH_US ? 0 : give_still(r, d, due, out, info);
}

// Silence that comes before the sound which the decoder has (`settle`), at most `longest` at a time. 0 = that is next.
static int64_t give_owed(reader_t *r, decoder_t *d, int64_t longest, uint8_t **out, int64_t *info) {
    int64_t due = d->quiet.owed_us - d->quiet.heard_us;
    int64_t size = d->quiet.owed_us == 0 || due < HUSH_US ? 0 : give_still(r, d, due < longest + HUSH_US ? due : longest, out, info);
    if (size <= 0) {
        d->quiet.owed_us = 0;
    }
    return size;
}

// The next sound for who takes the pictures too. There that silence comes in step with those that wait: a player that got all of it
// before the next one would have to keep ten seconds of it, and show nothing meanwhile. 0 = more has to be read first.
static int64_t poll_sound(reader_t *r, decoder_t *d, uint8_t **out, int64_t *info) {
    int64_t longest = 1000000;
    if (d->quiet.owed_us != 0 && r->aside_next < r->aside.n) {
        const AVPacket *pkt = r->aside.at[r->aside_next];
        int64_t k = (intptr_t)pkt->opaque - r->n_left; // below 0: of one that nobody remembers
        int64_t at = clamp_us(near_us(shown_at(pkt), r->fmt->streams[pkt->stream_index]->time_base) - r->start_us);
        int64_t left = k < 0 ? -1 : line_place(r, (int)k, at) - d->quiet.heard_us;
        if (left < 0) {
            return 0;
        }
        longest = FFMIN(FFMAX(left, HUSH_US), longest);
    }
    int64_t size = give_owed(r, d, longest, out, info);
    return size != 0 ? size : poll_decoder(r, d, out, info);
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
            int64_t n = give_owed(r, d, 1000000, out, info);
            n = n != 0 ? n : poll_decoder(r, d, out, info);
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
        } else if (d != NULL) {
            rc = settle(r, d, r->pkt, wait);
            if (rc == 0) {
                info[0] = -1;
                return 0;
            }
            rc = rc < 0 ? rc : send_sound(r, d, r->pkt);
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
    r->hushes = 1;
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

int64_t pion_ffmpeg_reader_recording(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = ((const reader_t *)s->obj)->recording;
    release(s);
    return n;
}
#endif
