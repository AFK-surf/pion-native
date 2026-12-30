// Inputs that break off: a recording whose program crashed, a download that ended early. Part of pion_ffmpeg.c, included
// once. FFmpeg takes the place where the bytes end for the end of the film, or gives half a packet first. Whoever copies or
// decodes reads with `read_whole` or `next_whole`, which leave that half out, and asks `breaks_off` once they say
// AVERROR_EOF. So the reader, the copy and whatever comes later say the same of the same file. MPEG-TS, Matroska that does not
// say how long it is, and what breaks off just between two fragments or packets without an index look like whole ones.

// Reads a number of EBML. `unknown`: all its bits are set, which stands for a length that nobody knew.
static int ebml_number(const uint8_t *p, int n, int *pos, uint64_t *out, int *unknown) {
    int len = 1;
    if (*pos >= n || p[*pos] == 0) {
        return 0;
    }
    while ((p[*pos] & (0x80 >> (len - 1))) == 0) {
        len++;
    }
    if (len > n - *pos) {
        return 0;
    }
    uint64_t v = p[*pos] & (0xFFu >> len);
    for (int i = 1; i < len; i++) {
        v = v << 8 | p[*pos + i];
    }
    *pos += len;
    *out = v;
    *unknown = v == (UINT64_C(1) << (7 * len)) - 1;
    return 1;
}

// Where the segment of a Matroska file ends that begins with these bytes. 0: it does not say so.
static int64_t mkv_end(const uint8_t *p, int n) {
    static const uint8_t file[4] = {0x1A, 0x45, 0xDF, 0xA3}, segment[4] = {0x18, 0x53, 0x80, 0x67};
    uint64_t len = 0;
    int pos = 4, unknown = 0;
    if (n < 4 || memcmp(p, file, 4) != 0 || !ebml_number(p, n, &pos, &len, &unknown) || unknown || len > (uint64_t)(n - pos)) {
        return 0;
    }
    pos += (int)len;
    if (n - pos < 4 || memcmp(p + pos, segment, 4) != 0) {
        return 0;
    }
    pos += 4;
    if (!ebml_number(p, n, &pos, &len, &unknown) || unknown || len > (uint64_t)(INT64_MAX - pos)) {
        return 0;
    }
    return (int64_t)len + pos;
}

// How many bytes the input has. Of one that only goes forward this is known once it is over. -1: not known.
static int64_t cut_size(AVIOContext *pb) {
    return pb == NULL                                    ? -1
           : (pb->seekable & AVIO_SEEKABLE_NORMAL) != 0 ? avio_size(pb)
           : pb->eof_reached                            ? avio_tell(pb) + (pb->buf_end - pb->buf_ptr)
                                                        : -1;
}

static int is_unread(const reader_t *r, int index) {
    return r->fmt->streams[index]->discard >= AVDISCARD_ALL || (r->unread & stream_bit(index)) != 0;
}

// Whether this packet is not there, or not all of it, and lies before `end_us`, if that is given. No packet is shown before
// its place in the index says.
static int is_beyond(const reader_t *r, AVStream *st, int i, int64_t size, int64_t end_us) {
    const AVIndexEntry *e = avformat_index_get_entry(st, i);
    return e != NULL && e->pos >= 0 && e->size >= 0 && (e->pos > size || e->size > size - e->pos) &&
           (end_us == PION_FFMPEG_UNKNOWN || e->timestamp == AV_NOPTS_VALUE || rel_us(r, st, e->timestamp) < end_us);
}

// Whether the index knows of such a packet: with `wanted` one of a stream that is read. From the end, where they are.
static int lacks_packet(const reader_t *r, int64_t size, int wanted, int64_t end_us) {
    for (unsigned i = 0; size > 0 && i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        for (int j = wanted && is_unread(r, (int)i) ? 0 : avformat_index_get_entries_count(st); j-- > 0;) {
            if (is_beyond(r, st, j, size, end_us)) {
                return 1;
            }
        }
    }
    return 0;
}

// Whether a Matroska file is shorter than it says. What a program or a server gives has been looked at as it came
// (`cut_learn`): it need not be asked again for the beginning, which it may not have any more. An address that is copied
// is only read forward, so of that nobody can tell.
static int lacks_cluster(reader_t *r, int64_t size) {
    AVIOContext *pb = r->fmt->pb;
    if (size <= 0 || !is_container(r, "matroska")) {
        return 0;
    }
#if !defined(__EMSCRIPTEN__)
    if (r->net != NULL && r->net->stop != NULL) {
        return 0;
    }
#endif
    if (r->io == NULL && r->n_head == 0 && (pb->seekable & AVIO_SEEKABLE_NORMAL) != 0) {
        int64_t at = avio_tell(pb);
        int n = avio_seek(pb, 0, SEEK_SET) == 0 ? avio_read(pb, r->head, (int)sizeof(r->head)) : 0;
        r->n_head = n > 0 ? n : 0;
        (void)avio_seek(pb, at, SEEK_SET);
    }
    return mkv_end(r->head, r->n_head) > size;
}

// Keeps the first bytes of what is read through `r->io`: `n` more of them that lie at `at`.
static void cut_learn(reader_t *r, int64_t at, const uint8_t *p, int n) {
    if (at == r->n_head && n > 0 && r->n_head < (int)sizeof(r->head)) {
        n = FFMIN(n, (int)sizeof(r->head) - r->n_head);
        memcpy(r->head + r->n_head, p, (size_t)n);
        r->n_head += n;
    }
}

// The demuxer was put elsewhere: what is known of the end counts no more.
static void forget_end(reader_t *r) {
    r->cut = r->half = r->lacks = 0;
    r->avi_jumped = 1;
    if (is_avi(r)) {
        avi_keep_text(r->fmt);
    }
    for (unsigned i = 0; i < 64 && i < r->fmt->nb_streams; i++) {
        r->avi_gap[i] = is_avi(r) && r->fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ? AV_NOPTS_VALUE : 0;
    }
    r->last_size = 0;
    memset(r->given, 0, sizeof(r->given));
    r->base_us = r->sound_us = r->lead_us = PION_FFMPEG_UNKNOWN;
    avi_forget(r);
    forget_seen(r);
}

// Whether each stream that is read gave the last whole packet that the index knows of, or has none. Then all that is left
// is behind the end, and to ask for it one by one costs a seek each, over the network a request. Sound may lie behind the
// pictures or before them, so the first packet that is missing tells nothing of the other streams.
static int is_all_given(reader_t *r) {
    int64_t size = cut_size(r->fmt->pb);
    int n = (int)r->fmt->nb_streams;
    if (size <= 0) {
        return 0;
    }
    if (r->last_size != size) {
        for (int i = 0; i < n && i < 64; i++) {
            AVStream *st = r->fmt->streams[i];
            int j = avformat_index_get_entries_count(st) - 1;
            while (j >= 0 && is_beyond(r, st, j, size, PION_FFMPEG_UNKNOWN)) {
                j--;
            }
            const AVIndexEntry *e = j >= 0 ? avformat_index_get_entry(st, j) : NULL;
            r->last[i] = e != NULL ? (struct place){e->pos, e->size} : (struct place){-1, 0};
        }
        r->last_size = size;
    }
    for (int i = 0; i < n; i++) {
        if (avformat_index_get_entries_count(r->fmt->streams[i]) == 0 || is_unread(r, i)) {
            continue;
        }
        if (i >= 64 || (r->last[i].pos >= 0 && (r->given[i].pos != r->last[i].pos || r->given[i].size != r->last[i].size))) {
            return 0;
        }
    }
    return 1;
}

// Asked once the demuxer has read the index: in an input that cannot go back it still can within its buffer.
static void learn_reach(reader_t *r) {
    const AVIOContext *pb = r->fmt->pb;
    if (pb != NULL && (pb->seekable & AVIO_SEEKABLE_NORMAL) == 0 && is_container(r, "mp4")) {
        r->reach = pb->pos - (pb->buf_end - pb->buffer);
    }
}

// Whether the index speaks of what lay before that, in a stream that the demuxer reads. That is not only what is wanted: a
// copy lets it read all, and fails for a stream that it passes over.
static int went_by(const reader_t *r) {
    for (unsigned i = 0; r->reach > 0 && i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        const AVIndexEntry *first = st->discard < AVDISCARD_ALL ? avformat_index_get_entry(st, 0) : NULL;
        if (first != NULL && first->pos >= 0 && first->pos < r->reach) {
            return 1;
        }
    }
    return 0;
}

// `input_read`, whose error then has this for its reason. An end is none.
static int read_any(reader_t *r, AVPacket *pkt) {
    int rc = input_read(r, pkt);
    if (rc >= 0 || rc == AVERROR_EOF || r->lost != 0 || !went_by(r)) {
        return rc;
    }
    r->lost = PION_FFMPEG_E_INDEX_LAST;
    return r->lost;
}

// Whether the end of the input cuts `pkt` short. Only where a container says how long each packet is: a WAV or MPEG-TS that is
// whole may end like that too.
static int is_half(const reader_t *r, const AVPacket *pkt) {
    return (pkt->flags & AV_PKT_FLAG_CORRUPT) != 0 && r->fmt->pb != NULL && r->fmt->pb->eof_reached &&
           (is_container(r, "mp4") || is_container(r, "matroska") || is_container(r, "avi") || is_container(r, "flv"));
}

// The same, but whole packets only: AVERROR_EOF comes where the input ends or breaks off, and `breaks_off` says which.
static int read_whole(reader_t *r, AVPacket *pkt) {
    for (int64_t left = -1;;) { // so many packets are passed over at most
        int rc = read_any(r, pkt);
        if (rc == PION_FFMPEG_E_INPUT_CUT && r->cut > 0) {
            return AVERROR_EOF; // of data without a header
        }
        // To the MP4 demuxer each packet behind the end is an end, or in some FFmpegs damage where it ran into the end on the
        // way. It has passed over that packet then, and those of other streams may still be there.
        int ran_out = rc == AVERROR_EOF || (rc == AVERROR_INVALIDDATA && r->fmt->pb != NULL && r->fmt->pb->eof_reached);
        if (ran_out && r->lost == 0 && is_container(r, "mp4")) {
            r->lacks = r->lacks || lacks_packet(r, cut_size(r->fmt->pb), 0, PION_FFMPEG_UNKNOWN);
            if (r->lacks && is_all_given(r)) {
                return AVERROR_EOF;
            }
            if (left < 0) {
                left = r->lacks ? count_indexed(r) : 0;
            }
            if (left-- > 0) {
                continue;
            }
            return r->lacks ? AVERROR_EOF : rc;
        }
        if (rc < 0 || !is_half(r, pkt)) {
            if (rc >= 0 && pkt->stream_index < 64) {
                r->given[pkt->stream_index] = (struct place){pkt->pos, pkt->size};
            }
            return rc;
        }
        if (!is_unread(r, pkt->stream_index)) {
            int64_t ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
            int64_t us = ts == AV_NOPTS_VALUE ? INT64_MIN : rel_us(r, r->fmt->streams[pkt->stream_index], ts);
            if (!r->half || us < r->half_us) {
                r->half_us = us;
                r->half_of = pkt->stream_index;
            }
            r->half = 1;
        }
        av_packet_unref(pkt);
    }
}

#if !defined(__EMSCRIPTEN__)
// Whether the index knows of packets of `stream`, the first of them before `end_us`, and none is there.
static int lacks_all(const reader_t *r, int stream, int64_t end_us) {
    AVStream *st = r->fmt->streams[stream];
    int64_t size = cut_size(r->fmt->pb);
    int n = size > 0 ? avformat_index_get_entries_count(st) : 0;
    for (int i = 1; i < n; i++) {
        if (!is_beyond(r, st, i, size, PION_FFMPEG_UNKNOWN)) {
            return 0;
        }
    }
    return n > 0 && is_beyond(r, st, 0, size, end_us);
}

// Whether something is missing behind the end that `read_whole` or `next_whole` told of, in the streams that are read and,
// if `end_us` is given, before that.
static int breaks_off(reader_t *r, int64_t end_us) {
    if (r->capture != NULL || r->lost != 0) {
        return 0;
    }
    int64_t size = cut_size(r->fmt->pb);
    int half = r->half && !is_unread(r, r->half_of) && (end_us == PION_FFMPEG_UNKNOWN || r->half_us < end_us);
    return r->cut > 0 || half || lacks_packet(r, size, 1, end_us) || lacks_cluster(r, size);
}
#endif

// INPUT_CUT, and what `strerror` says of it. `copied`: what a copy reads it as, so that it can be kept; NULL = no copy.
static int32_t cut_says(reader_t *r, const char *copied) {
    return r->cut > 0       ? input_cut(r, r->cut)
           : copied == NULL ? bsf_says(PION_FFMPEG_E_INPUT_CUT, "the input breaks off before its end: this is all that can be read of it")
                            : bsf_says(PION_FFMPEG_E_INPUT_CUT, "%s breaks off before its end" CUT_KEEP, copied);
}

int32_t pion_ffmpeg_remux_keep_cut(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    int32_t st = m->over || m->header || m->n_clips > 0 || m->live ? PION_FFMPEG_E_STATE : 0;
    m->keep_cut |= st == 0;
    release(s);
    return st;
}

int32_t pion_ffmpeg_remux_was_cut(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t cut = ((const remux_t *)s->obj)->was_cut;
    release(s);
    return cut;
}
