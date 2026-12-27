// A part of pion_ffmpeg.c, included once, at its end: a remuxer whose input is an address, and one that writes into an
// outlet.
//
// An address is opened once and only read forward, since what a camera sent is gone. So where the output starts is found
// in the packets that come (`live_next`), and nothing here may open the input again or seek in it. A wait for the server
// ends by `net_is_over`, which looks at the slot and at `stopped` of the remuxer, and at `closed` of its outlet. What
// ends the input is no reason to lose hours of a recording: `step` keeps such an output, and `stop` finishes it.

#if defined(__EMSCRIPTEN__)

static int live_next(remux_t *m, AVPacket *pkt) { return (void)m, (void)pkt, AVERROR(ENOSYS); }
static int32_t live_lost(remux_t *m) { return m->lost; }
static void live_close(remux_t *m) { (void)m; }

#else

#define LIVE_EARLY_US 2000000 // sound that belongs to a keyframe may come this long before it

// Before the connection is closed: saying goodbye has a time of its own, and the slot may be another one's by then.
static void live_close(remux_t *m) {
    if (m->in != NULL && m->in->net != NULL) {
        m->in->net->stop = m->in->net->state = m->in->net->gone = NULL;
    }
}

// Whoever took the copy has left: nothing that the server still sends is for anybody.
static int is_left(const remux_t *m) { return m->outlet != NULL && a_load64(&m->outlet->closed) != 0; }

static int live_read(remux_t *m, AVPacket *pkt) {
    reader_t *r = m->in;
    net_enter(r->net);
    int rc = read_whole(r, pkt);
    NET_LOOK(r);
    int32_t lost = lost_in(r, rc);
    int64_t st = net_leave(r->net, lost != 0 ? lost : rc);
    if (st >= 0 || (a_load64(&m->stopped) != 0 && st != PION_FFMPEG_E_BAD_HANDLE)) {
        // What a stop or the end of the connection cut short may be half a packet, which no decoder takes.
        int is_half = st >= 0 && (pkt->flags & AV_PKT_FLAG_CORRUPT) != 0 && r->fmt->pb != NULL && r->fmt->pb->eof_reached;
        st = is_half || a_load64(&m->stopped) != 0 ? AVERROR(EAGAIN) : 0;
    }
    if (is_left(m) && st != PION_FFMPEG_E_BAD_HANDLE) {
        st = PION_FFMPEG_E_OUTLET_CLOSED;
    }
    if (st < 0) {
        av_packet_unref(pkt);
    }
    return (int)st;
}

// The film on the server is itself broken off. As with a connection that breaks, `stop` keeps what came.
static int32_t live_cut(remux_t *m) {
    m->was_cut = 1;
    return m->in->cut > 0 ? cut_says(m->in, NULL)
                          : bsf_says(PION_FFMPEG_E_INPUT_CUT, "what the address gives breaks off before its end; `stop`, and the steps after it, keep what came");
}

// The same as before, with the words for it.
static int32_t live_lost(remux_t *m) { return m->in != NULL ? (int32_t)net_leave(m->in->net, m->lost) : m->lost; }

static int64_t live_at(const remux_t *m, const AVPacket *pkt) {
    return rel_us(m->in, m->in->fmt->streams[pkt->stream_index], shown_at(pkt));
}

// Keeps a packet until it is known where the output starts, and lets go of those that lie too long before.
static int live_hold(remux_t *m, AVPacket *pkt) {
    packets_t *q = &m->early;
    int64_t at = live_at(m, pkt);
    int n = 0;
    while (n < q->n && live_at(m, q->at[n]) < at - LIVE_EARLY_US) {
        int64_t bytes = (int64_t)q->at[n]->size + COPY_HELD_EACH;
        q->bytes -= bytes;
        m->held_bytes -= bytes;
        av_packet_free(&q->at[n++]);
    }
    if (n > 0) {
        q->n -= n;
        memmove(q->at, q->at + n, (size_t)q->n * sizeof(*q->at));
    }
    return hold(m, q, pkt);
}

// The next packet of the input, in the order they came. EAGAIN: there was one, but none to copy yet.
static int live_next(remux_t *m, AVPacket *pkt) {
    if (m->begun && m->fed < m->early.n) {
        av_packet_move_ref(pkt, m->early.at[m->fed++]);
        if (m->fed == m->early.n) {
            drop_held(m, &m->early);
            m->fed = 0;
        }
        return 0;
    }
    int rc = live_read(m, pkt);
    if (rc < 0 || m->begun) {
        m->ended |= rc == AVERROR_EOF && !m->begun;
        return rc == AVERROR_EOF && !m->begun ? PION_FFMPEG_E_EMPTY : rc;
    }
    int lane = -1;
    for (int i = 0; i < m->n_lanes; i++) {
        lane = m->lanes[i].in == pkt->stream_index ? i : lane;
    }
    const AVStream *in = m->in->fmt->streams[pkt->stream_index];
    int is_video = in->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    int is_first = lane == m->primary && (!is_video || (pkt->flags & AV_PKT_FLAG_KEY) != 0);
    if (is_first && shown_at(pkt) == AV_NOPTS_VALUE) {
        rc = PION_FFMPEG_E_NO_TIMES;
    } else if (is_far_ts(pkt->pts, in) || is_far_ts(pkt->dts, in)) {
        rc = lane < 0 ? 0 : AVERROR_INVALIDDATA;
    } else if (is_first) {
        clip_t *c = &m->clips[0];
        int64_t at = live_at(m, pkt);
        // A film that a server gives from its beginning keeps that as a file does. A stream that is under way starts with
        // the picture, or players would show nothing until it comes.
        c->whole_start = !m->passed && at <= COPY_JOIN_US && (at >= 0 || can_hide(m));
        c->start_us = c->zero_us = c->whole_start ? 0 : at;
        m->begun = 1;
        rc = place_lanes(m, c);
        rc = rc < 0 ? rc : hold(m, &m->early, pkt);
    } else if (lane == m->primary) {
        m->passed = 1;
    } else if (lane >= 0 && shown_at(pkt) != AV_NOPTS_VALUE) {
        rc = live_hold(m, pkt);
    }
    av_packet_unref(pkt);
    return rc < 0 ? rc : AVERROR(EAGAIN);
}

static int32_t live_add(remux_t *m, const char *url) {
    reader_t *r = m->in;
    int32_t st = start_source(r, url);
    st = st == 0 ? choose_streams(m, r) : st;
    st = st == 0 ? map_streams(m, r) : st;
    st = st == 0 ? files_from(m, r, 1) : st;
    if (st != 0) {
        return st;
    }
    clip_t *c = &m->clips[0];
    c->end_us = c->stop_us = c->over_us = PION_FFMPEG_UNKNOWN;
    c->dur_us = r->fmt->duration > 0 ? r->fmt->duration : 0; // as the server says it
    m->n_clips = 1;
    int rc = m->own || c->dur_us == 0 ? 0 : add_chapters(m, r, &(clip_t){0}, c->dur_us);
    m->total_us = c->dur_us; // not before `add_chapters`, which counts from there
    return rc < 0 ? status_of(rc) : 0;
}

int32_t pion_ffmpeg_remux_add_url(int64_t h, const char *url, int64_t url_len, const char *text, int64_t text_len,
                                  int32_t timeout_ms, int64_t cancel) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    m->slot = s;
    net_t *n = NULL;
    int32_t st = m->over || m->header ? PION_FFMPEG_E_STATE : m->n_clips != 0 ? PION_FFMPEG_E_BAD_ARG : 0;
    if (st == 0) {
        st = net_new(url, url_len, text, text_len, timeout_ms, cancel, NULL, &n);
        m->clips = calloc(1, sizeof(*m->clips));
        m->in = calloc(1, sizeof(*m->in));
        if (st == 0 && (m->clips == NULL || m->in == NULL)) {
            st = PION_FFMPEG_E_NOMEM;
        }
        if (st == 0) {
            m->live = 1;
            m->in->net = n;
            m->in->input = m->input; // its own from here on
            m->input = NULL;
            n->lost = &m->in->lost;
            n->stop = &m->stopped;
            n->state = &s->state;
            n->gone = m->outlet != NULL ? &m->outlet->closed : NULL;
            net_enter(n);
            st = (int32_t)net_leave(n, live_add(m, url));
            if (a_load64(&n->status) == 0 && (is_left(m) || a_load64(&m->stopped) != 0)) {
                // also where FFmpeg calls half a look at the input a success
                st = is_left(m) ? PION_FFMPEG_E_OUTLET_CLOSED : PION_FFMPEG_E_EMPTY;
            }
            if (n->cancel != NULL) {
                cancel_drop(n->cancel);
                n->cancel = NULL;
            }
        } else {
            net_free(n);
        }
        if (st != 0) {
            m->over = 1; // half an input may be in the output's description
            close_input(m);
        }
    }
    release(s);
    return st;
}

int64_t pion_ffmpeg_remux_open_outlet(int64_t outlet, const char *format, int64_t format_len, int32_t which,
                                      const int64_t *only, int64_t n_only) {
    outlet_t *o = NULL;
    int32_t st = outlet_take(outlet, &o);
    return st != 0 ? st : remux_new(NULL, o, format, format_len, which, only, n_only, 0);
}

#endif
