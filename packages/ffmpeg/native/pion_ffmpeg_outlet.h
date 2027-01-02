// A part of pion_ffmpeg.c, included once, at its end: an outlet, which hands a writer's output to the program while it
// is being made.
//
// The writer puts pieces in and `outlet_next` takes them out, on any threads. A call of the writer that finds `max_bytes`
// waiting waits in `outlet_room`, behind every refusal and before it does anything, and nowhere else, never without the
// timeout. What it makes then always goes in, however much: a thread that writes and takes in turn would otherwise wait
// for itself. An outlet is held by its handle and by its writer, and its lock is a leaf. Calls on an outlet only pin it,
// since `outlet_next` waits in there; so `outlet_close` and `writer_close` end every wait before they drain.

#if defined(__EMSCRIPTEN__) // where nothing can wait, and no writer has one

static int32_t outlet_prepare(AVFormatContext *fmt) { return (void)fmt, 0; }
static int outlet_pb(struct outlet *o, AVFormatContext *fmt, int has_video) { return (void)o, (void)fmt, (void)has_video, AVERROR(ENOSYS); }
static int32_t outlet_room(struct outlet *o) { return (void)o, 0; }
static int outlet_flush(AVFormatContext *fmt) { return (void)fmt, 0; }
static void outlet_over(struct outlet *o, int32_t end, int32_t over) { (void)o, (void)end, (void)over; }
static void outlet_drop(struct outlet *o) { (void)o; }
static int outlet_is_full(struct outlet *o) { return (void)o, 0; }

#else

#define PION_FFMPEG_SLOT_OUTLET 11u

// FFmpeg hands over what it has whenever this much is full. A whole number of packets of MPEG-TS (188 bytes) and of
// M2TS (192), so that every piece starts with one.
#define OUTLET_PIECE (2 * 188 * 192)

typedef struct outlet_piece {
    struct outlet_piece *next;
    uint8_t *data;
    int64_t len;
    int32_t kind; // PION_FFMPEG_PIECE_*
} outlet_piece_t;

typedef struct outlet {
    pion_ffmpeg_lock_t lock;
    pion_ffmpeg_cond_t cond;
    int refs; // its handle and its writer
    int taken;
    int is_ts, has_video; // the writer's, from the first piece on
    int begun; // the writer was called since it was opened
    int64_t max_bytes;
    int32_t timeout_ms;
    int32_t end;  // what comes behind the last piece: 1 the end, negative why there is none; 0 = more may come
    int32_t over; // why the writer can put nothing more; 0 = it can
    volatile uint64_t closed; // by its handle: read without the lock, by whoever waits for a server (`net_is_over`)
    outlet_piece_t *first, *last;
    int64_t pieces, bytes; // that wait
    uint64_t gone;         // pieces that were taken
} outlet_t;

static outlet_piece_t *outlet_pop(outlet_t *o) {
    outlet_piece_t *one = o->first;
    o->first = one->next;
    o->last = o->first == NULL ? NULL : o->last;
    o->pieces--;
    o->bytes -= one->len;
    o->gone++;
    return one;
}

static void outlet_empty(outlet_t *o) {
    while (o->first != NULL) {
        outlet_piece_t *one = outlet_pop(o);
        free(one->data);
        free(one);
    }
}

static void outlet_drop(outlet_t *o) {
    if (o == NULL) {
        return;
    }
    pion_ffmpeg_lock(&o->lock);
    int refs = --o->refs;
    pion_ffmpeg_unlock(&o->lock);
    if (refs == 0) {
        outlet_empty(o);
        pion_ffmpeg_cond_free(&o->cond);
        pion_ffmpeg_lock_free(&o->lock);
        free(o);
    }
}

// Under the lock. The first reasons stay.
static void outlet_ends(outlet_t *o, int32_t end, int32_t over) {
    o->end = o->end == 0 ? end : o->end;
    o->over = o->over == 0 ? over : o->over;
    pion_ffmpeg_cond_broadcast(&o->cond);
}

static void outlet_over(outlet_t *o, int32_t end, int32_t over) {
    if (o != NULL) {
        pion_ffmpeg_lock(&o->lock);
        outlet_ends(o, end, over);
        pion_ffmpeg_unlock(&o->lock);
    }
}

// Whether somebody can start to read MPEG-TS with this piece: there is a keyframe (or, without pictures, sound) that
// says so itself, and the tables before it. FFmpeg marks the place in the other formats, but none in Matroska before 6.1.
static int is_ts_start(const uint8_t *data, int len, int step, int has_video) {
    int tables = 0;
    for (const uint8_t *p = data + step - 188; p + 188 <= data + len && p[0] == 0x47; p += step) {
        int pid = (p[1] & 0x1F) << 8 | p[2];
        if (pid == 0) {
            tables = 1;
        }
        // The first packet of a frame, with an adaptation field that names a place to start, and with a frame behind it.
        if ((p[1] & 0x40) == 0 || (p[3] & 0x30) != 0x30 || p[4] == 0 || p[4] > 183 - 4 || (p[5] & 0x40) == 0) {
            continue;
        }
        const uint8_t *pes = p + 5 + p[4];
        int is_video = (pes[3] & 0xF0) == 0xE0;
        if (tables && pes[0] == 0 && pes[1] == 0 && pes[2] == 1 && is_video == has_video) {
            return 1;
        }
    }
    return 0;
}

static int32_t piece_kind(const outlet_t *o, const uint8_t *data, int len, enum AVIODataMarkerType type) {
    if (type == AVIO_DATA_MARKER_HEADER) {
        return PION_FFMPEG_PIECE_HEADER;
    }
    int is_start = type == AVIO_DATA_MARKER_SYNC_POINT;
    if (o->is_ts) {
        int step = data[0] == 0x47 ? 188 : 192;
        is_start = is_ts_start(data, len, step, o->has_video);
    }
    return is_start ? PION_FFMPEG_PIECE_START : PION_FFMPEG_PIECE_MORE;
}

// Every call of the writer asks this before it touches an encoder. An error is one for good. The first does not wait, since what lies there then
// is the header, which nobody had to take yet.
static int32_t outlet_room(outlet_t *o) {
    if (o == NULL) {
        return 0;
    }
    pion_ffmpeg_lock(&o->lock);
    int64_t since = now_us();
    uint64_t gone = o->gone;
    while (o->over == 0 && o->begun && o->bytes >= o->max_bytes) {
        int64_t now = now_us();
        if (o->gone != gone) {
            gone = o->gone;
            since = now;
        }
        int64_t left = o->timeout_ms - (now - since) / 1000;
        if (left <= 0) {
            outlet_ends(o, PION_FFMPEG_E_OUTLET_FULL, PION_FFMPEG_E_OUTLET_FULL);
        } else {
            pion_ffmpeg_cond_wait_for(&o->cond, &o->lock, (int32_t)left);
        }
    }
    o->begun = 1;
    int32_t rc = o->over;
    pion_ffmpeg_unlock(&o->lock);
    return rc;
}

// For a call that makes many pieces: it stops then.
static int outlet_is_full(outlet_t *o) {
    if (o == NULL) {
        return 0;
    }
    pion_ffmpeg_lock(&o->lock);
    int full = o->bytes >= o->max_bytes;
    pion_ffmpeg_unlock(&o->lock);
    return full;
}

// FFmpeg's call for a full buffer, and at the end of every packet. Whatever it answers below 0 stays the error of the
// output, and FFmpeg does not call again.
#if LIBAVFORMAT_VERSION_MAJOR >= 61
static int outlet_put(void *arg, const uint8_t *data, int len, enum AVIODataMarkerType type, int64_t time) {
#else
static int outlet_put(void *arg, uint8_t *data, int len, enum AVIODataMarkerType type, int64_t time) {
#endif
    (void)time;
    outlet_t *o = arg;
    if (len <= 0) {
        return 0;
    }
    outlet_piece_t *one = calloc(1, sizeof(*one));
    uint8_t *copy = one == NULL ? NULL : malloc((size_t)len);
    if (copy == NULL) {
        free(one);
        return AVERROR(ENOMEM);
    }
    memcpy(copy, data, (size_t)len);
    one->data = copy;
    one->len = len;
    one->kind = piece_kind(o, data, len, type);
    pion_ffmpeg_lock(&o->lock);
    int32_t rc = o->over;
    if (rc == 0) {
        if (o->last == NULL) {
            o->first = one;
        } else {
            o->last->next = one;
        }
        o->last = one;
        o->pieces++;
        o->bytes += len;
        one = NULL;
        pion_ffmpeg_cond_broadcast(&o->cond);
    }
    pion_ffmpeg_unlock(&o->lock);
    if (one != NULL) {
        free(one->data);
        free(one);
    }
    return rc < 0 ? rc : len;
}

static int is_flag_set(const AVFormatContext *fmt, const char *field, const char *flag) {
    return av_opt_flag_is_set(fmt->priv_data, field, flag);
}

static int64_t number_set(const AVFormatContext *fmt, const char *name) {
    int64_t n = 0;
    return av_opt_get_int(fmt->priv_data, name, 0, &n) < 0 ? 0 : n;
}

// What a format writes that goes back in its file would be wrong here without a word, so only formats that do not, and
// none of their options that do.
static int32_t outlet_prepare(AVFormatContext *fmt) {
    static const char *const FORMATS[] = {"mpegts", "flv", "mp4", "mov", "matroska", "webm"};
    const AVOutputFormat *of = fmt->oformat;
    int known = 0;
    for (int i = 0; i < (int)FF_ARRAY_ELEMS(FORMATS); i++) {
        known |= strcmp(of->name, FORMATS[i]) == 0;
    }
    if (!known || (strcmp(of->name, "flv") == 0 && is_flag_set(fmt, "flvflags", "add_keyframe_index"))) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    // Matroska's: to make room in front of all that was written, or to leave some there, for an index that never comes.
    if (number_set(fmt, "cues_to_front") != 0 || number_set(fmt, "reserve_index_space") != 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (is_mov(of)) {
        // `frag_custom` waits for a call that nothing here makes.
        if (is_flag_set(fmt, "movflags", "global_sidx") || is_flag_set(fmt, "movflags", "hybrid_fragmented") ||
            is_flag_set(fmt, "movflags", "frag_custom")) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        // Where no option says so, FFmpeg cuts at keyframes. Without `default_base_moof` a fragment says where it lies in
        // the whole, which who comes late does not have.
        int rc = av_opt_set(fmt->priv_data, "movflags",
                            is_flag_set(fmt, "movflags", "delay_moov") ? "+default_base_moof-empty_moov" : "+empty_moov+default_base_moof", 0);
        if (rc < 0) {
            return status_of(rc);
        }
    }
    fmt->flush_packets = 1;
    return 0;
}

// Whether an MP4 can tell what this is only once it has seen a packet of it.
static int is_told_late(const AVCodecParameters *par) {
    return par->codec_id == AV_CODEC_ID_AC3 || par->codec_id == AV_CODEC_ID_EAC3 || par->codec_id == AV_CODEC_ID_TRUEHD ||
           (par->codec_id == AV_CODEC_ID_AAC && par->extradata_size == 0);
}

// Opens `fmt->pb`, once the streams are there.
static int outlet_pb(outlet_t *o, AVFormatContext *fmt, int has_video) {
    o->is_ts = strcmp(fmt->oformat->name, "mpegts") == 0;
    o->has_video = has_video;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        const AVStream *st = fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE || is_data_type(st->codecpar->codec_type)) {
            fmt->max_interleave_delta = 1000000; // FFmpeg waits 10 s for the next cue or data packet, and holds all the rest until then
        }
        if (av_match_name(fmt->oformat->name, "matroska,webm") && st->codecpar->codec_id == AV_CODEC_ID_AAC &&
            st->codecpar->extradata_size == 0) {
            return PION_FFMPEG_E_CONTAINER; // it goes back to its header with what the first packet says, which cannot be here
        }
        if (!is_mov(fmt->oformat)) {
            continue;
        }
        if (is_cover(st)) {
            return PION_FFMPEG_E_CONTAINER; // FFmpeg writes one only with an index at the end, and leaves it out here
        }
        if (is_told_late(st->codecpar)) {
            int rc = av_opt_set(fmt->priv_data, "movflags", "+delay_moov-empty_moov", 0);
            if (rc < 0) {
                return rc;
            }
        }
    }
    if (is_mov(fmt->oformat) && !has_video && number_set(fmt, "frag_duration") == 0 &&
        number_set(fmt, "frag_size") == 0 && !is_flag_set(fmt, "movflags", "frag_every_frame")) {
        // Only pictures have keyframes to cut at: all the sound would come at the end.
        int rc = av_opt_set_int(fmt->priv_data, "frag_duration", 1000000, 0);
        if (rc < 0) {
            return rc;
        }
    }
    uint8_t *buf = av_malloc(OUTLET_PIECE);
    if (buf == NULL) {
        return AVERROR(ENOMEM);
    }
    fmt->pb = avio_alloc_context(buf, OUTLET_PIECE, 1, o, NULL, NULL, NULL);
    if (fmt->pb == NULL) {
        av_free(buf);
        return AVERROR(ENOMEM);
    }
    fmt->pb->write_data_type = outlet_put;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    return 0;
}

// The last bytes, and why there were fewer than FFmpeg wrote. Frees `fmt->pb`.
static int outlet_flush(AVFormatContext *fmt) {
    avio_flush(fmt->pb);
    int rc = fmt->pb->error;
    av_freep(&fmt->pb->buffer);
    avio_context_free(&fmt->pb);
    return rc;
}

int64_t pion_ffmpeg_outlet_new(int64_t max_bytes, int32_t timeout_ms) {
    if (max_bytes <= 0 || timeout_ms <= 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    outlet_t *o = calloc(1, sizeof(*o));
    if (o == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    o->refs = 1;
    o->max_bytes = max_bytes;
    o->timeout_ms = timeout_ms;
    if (!pion_ffmpeg_lock_init(&o->lock)) {
        free(o);
        return PION_FFMPEG_E_NOMEM;
    }
    if (!pion_ffmpeg_cond_init(&o->cond)) {
        pion_ffmpeg_lock_free(&o->lock);
        free(o);
        return PION_FFMPEG_E_NOMEM;
    }
    int64_t h = publish(o, PION_FFMPEG_SLOT_OUTLET);
    if (h <= 0) {
        outlet_drop(o);
    }
    return h;
}

int64_t pion_ffmpeg_outlet_next(int64_t h, int64_t timeout_ms, uint8_t **out, int32_t *kind) {
    if (out == NULL || kind == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    *kind = PION_FFMPEG_PIECE_MORE;
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_OUTLET);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    outlet_t *o = s->obj;
    int64_t since = now_us();
    int64_t n = PION_FFMPEG_E_OUTLET_EMPTY;
    outlet_piece_t *one = NULL;
    pion_ffmpeg_lock(&o->lock);
    while (o->first == NULL && o->end == 0) {
        int64_t left = timeout_ms < 0 ? INT32_MAX : timeout_ms - (now_us() - since) / 1000;
        if (left <= 0) {
            break;
        }
        pion_ffmpeg_cond_wait_for(&o->cond, &o->lock, (int32_t)FFMIN(left, INT32_MAX));
    }
    if (o->first != NULL) {
        one = outlet_pop(o);
        pion_ffmpeg_cond_broadcast(&o->cond);
    } else if (o->end != 0) {
        n = FFMIN(o->end, 0);
    }
    pion_ffmpeg_unlock(&o->lock);
    unpin(s);
    if (one != NULL) {
        n = one->len;
        *out = one->data; // the caller's now
        *kind = one->kind;
        free(one);
    }
    return n;
}

int32_t pion_ffmpeg_outlet_waiting(int64_t h, int64_t *out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_OUTLET);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    outlet_t *o = s->obj;
    pion_ffmpeg_lock(&o->lock);
    out[0] = o->pieces;
    out[1] = o->bytes;
    pion_ffmpeg_unlock(&o->lock);
    unpin(s);
    return 0;
}

int32_t pion_ffmpeg_outlet_close(int64_t h) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_OUTLET);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    outlet_t *o = s->obj;
    pion_ffmpeg_lock(&o->lock);
    outlet_ends(o, PION_FFMPEG_E_OUTLET_CLOSED, PION_FFMPEG_E_OUTLET_CLOSED);
    a_store64(&o->closed, o->over == PION_FFMPEG_E_OUTLET_CLOSED); // another reason came first: that one stays
    outlet_empty(o);
    pion_ffmpeg_unlock(&o->lock);
    unpin(s);
    int32_t rc = 0;
    outlet_drop(unpublish(h, PION_FFMPEG_SLOT_OUTLET, &rc));
    return rc;
}

// Takes the outlet for its one output, before anything else is looked at: whoever waits there hears of every reason why
// nothing will come. NULL in `*out`: it is not ours.
static int32_t outlet_take(int64_t h, outlet_t **out) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_OUTLET);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    outlet_t *o = s->obj;
    pion_ffmpeg_lock(&o->lock);
    int is_mine = !o->taken;
    if (is_mine) {
        o->taken = 1;
        o->refs++;
    }
    pion_ffmpeg_unlock(&o->lock);
    unpin(s);
    *out = is_mine ? o : NULL;
    return is_mine ? 0 : PION_FFMPEG_E_BAD_ARG;
}

static void outlet_give_up(outlet_t *o) {
    outlet_over(o, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_OUTLET_BROKEN);
    outlet_drop(o);
}

static int64_t outlet_open(int64_t outlet, const char *names, int64_t names_len, const int64_t *cfg, const about_t *about) {
    outlet_t *o = NULL;
    int32_t st = outlet_take(outlet, &o);
    if (st != 0) {
        return st;
    }
    writer_t *w = calloc(1, sizeof(*w));
    if (w == NULL) {
        outlet_give_up(o);
        return PION_FFMPEG_E_NOMEM;
    }
    w->outlet = o;
    st = check_writer(NULL, 0, names, names_len, cfg, about);
    if (st == 0 && cfg[PION_FFMPEG_WCFG_PASS] == 1) {
        st = PION_FFMPEG_E_BAD_ARG; // it has no output
    }
    if (st == 0) {
        st = writer_start(w, NULL, names, cfg, about);
    }
    int64_t h = st == 0 ? publish(w, PION_FFMPEG_SLOT_WRITER) : st;
    if (h <= 0) {
        writer_free(w);
    }
    return h;
}

int64_t pion_ffmpeg_writer_open_outlet_with(void *extras, int64_t outlet, const char *names, int64_t names_len, const int64_t *cfg,
                                            const char *text, int64_t text_len, const int64_t *cells, const uint8_t *cover,
                                            int64_t cover_len) {
    extras_t *x = extras;
    about_t about = {text, text_len, cells, cover, cover_len, x};
    int64_t h = outlet_open(outlet, names, names_len, cfg, &about);
    extras_free(&x);
    return h;
}

int64_t pion_ffmpeg_writer_open_outlet(int64_t outlet, const char *names, int64_t names_len, const int64_t *cfg,
                                       const char *text, int64_t text_len, const int64_t *cells, const uint8_t *cover,
                                       int64_t cover_len) {
    return pion_ffmpeg_writer_open_outlet_with(NULL, outlet, names, names_len, cfg, text, text_len, cells, cover, cover_len);
}

#endif
