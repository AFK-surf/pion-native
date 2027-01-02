// ---------------------------------------------------------------------------------------------
// Streaming packet and frame inspection (PION_FFMPEG_SLOT_INSPECT)
// ---------------------------------------------------------------------------------------------

// When reading multiple streams (or a single sparse stream like subtitles) with an `end_us`,
// a sparse stream or a track that ended early must not force reading a long file to its end.
// Once another stream is this far past `end_us`, demuxing stops.
#define INSPECT_SPARSE_SLACK_US ((int64_t)10000000)

typedef struct inspect_dec {
    int index;
    AVCodecContext *ctx;
    int defer_explode;
    int sent_key;
    int draining;
    int past_sent;
    int done;
    int got_frame;
    int32_t first_err;
    sound_rest_t rest; // of sound
    undated_t undated;
    first_sound_t first;
} inspect_dec_t;

typedef struct inspect {
    reader_t *r;
    int decode;
    int only_stream;
    int64_t start_us;
    int64_t end_us;
    int threads;
    AVPacket *pkt;
    AVFrame *frame;
    int64_t packets_read;
    int64_t frames_read;
    int64_t max_dts_us;
    int has_max_dts;
    int eof;
    int32_t pending_err;
    int need_key_stream;
    int stream_cap;
    uint8_t *last_in_range;
    uint8_t *stream_done;
    uint8_t *stream_has_ts;
    uint8_t *stream_dec_tried;
    int64_t *stream_pkts;
    inspect_dec_t *decs;
    int n_decs;
    int dec_cap;
    int active_dec;
} inspect_t;

static int frame_is_key(const AVFrame *f) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 7, 100)
    return (f->flags & AV_FRAME_FLAG_KEY) != 0;
#else
    return f->key_frame != 0;
#endif
}

static int frame_is_interlaced(const AVFrame *f) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 7, 100)
    return (f->flags & AV_FRAME_FLAG_INTERLACED) != 0;
#else
    return f->interlaced_frame != 0;
#endif
}

static int frame_is_tff(const AVFrame *f) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 7, 100)
    return (f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0;
#else
    return f->top_field_first != 0;
#endif
}

static int64_t stream_kind_of(enum AVMediaType t) {
    return t == AVMEDIA_TYPE_VIDEO      ? PION_FFMPEG_KIND_VIDEO
           : t == AVMEDIA_TYPE_AUDIO    ? PION_FFMPEG_KIND_AUDIO
           : t == AVMEDIA_TYPE_SUBTITLE ? PION_FFMPEG_KIND_SUBTITLE
                                        : PION_FFMPEG_KIND_OTHER;
}

static int64_t pict_type_code(enum AVPictureType t) {
    switch (t) {
    case AV_PICTURE_TYPE_I:  return PION_FFMPEG_PICT_I;
    case AV_PICTURE_TYPE_P:  return PION_FFMPEG_PICT_P;
    case AV_PICTURE_TYPE_B:  return PION_FFMPEG_PICT_B;
    case AV_PICTURE_TYPE_S:  return PION_FFMPEG_PICT_S;
    case AV_PICTURE_TYPE_SI: return PION_FFMPEG_PICT_SI;
    case AV_PICTURE_TYPE_SP: return PION_FFMPEG_PICT_SP;
    case AV_PICTURE_TYPE_BI: return PION_FFMPEG_PICT_BI;
    default:                 return PION_FFMPEG_PICT_NONE;
    }
}

static void inspect_free(inspect_t *in) {
    if (in == NULL) {
        return;
    }
    for (int i = 0; i < in->n_decs; i++) {
        avcodec_free_context(&in->decs[i].ctx);
        undated_free(&in->decs[i].undated);
    }
    free(in->decs);
    free(in->last_in_range);
    free(in->stream_done);
    free(in->stream_has_ts);
    free(in->stream_dec_tried);
    free(in->stream_pkts);
    av_packet_free(&in->pkt);
    av_frame_free(&in->frame);
    reader_free(in->r);
    free(in);
}

// Ensures per-stream arrays hold at least `need` entries (FLV and MPEG-TS can add streams mid-file).
static int32_t inspect_ensure_streams(inspect_t *in, unsigned need) {
    if ((int)need <= in->stream_cap) {
        return 0;
    }
    int ncap = in->stream_cap > 0 ? in->stream_cap : 8;
    while (ncap < (int)need) {
        if (ncap > INT_MAX / 2) {
            return PION_FFMPEG_E_NOMEM;
        }
        ncap *= 2;
    }
    uint8_t *lir = calloc((size_t)ncap, 1);
    uint8_t *sd = calloc((size_t)ncap, 1);
    uint8_t *sht = calloc((size_t)ncap, 1);
    uint8_t *sdt = calloc((size_t)ncap, 1);
    int64_t *sp = calloc((size_t)ncap, sizeof(*sp));
    if (lir == NULL || sd == NULL || sht == NULL || sdt == NULL || sp == NULL) {
        free(lir);
        free(sd);
        free(sht);
        free(sdt);
        free(sp);
        return PION_FFMPEG_E_NOMEM;
    }
    if (in->stream_cap > 0) {
        memcpy(lir, in->last_in_range, (size_t)in->stream_cap);
        memcpy(sd, in->stream_done, (size_t)in->stream_cap);
        memcpy(sht, in->stream_has_ts, (size_t)in->stream_cap);
        memcpy(sdt, in->stream_dec_tried, (size_t)in->stream_cap);
        memcpy(sp, in->stream_pkts, (size_t)in->stream_cap * sizeof(*sp));
    }
    for (int i = in->stream_cap; i < ncap; i++) {
        lir[i] = (uint8_t)(!in->decode || in->start_us == PION_FFMPEG_UNKNOWN);
    }
    free(in->last_in_range);
    free(in->stream_done);
    free(in->stream_has_ts);
    free(in->stream_dec_tried);
    free(in->stream_pkts);
    in->last_in_range = lir;
    in->stream_done = sd;
    in->stream_has_ts = sht;
    in->stream_dec_tried = sdt;
    in->stream_pkts = sp;
    in->stream_cap = ncap;
    return 0;
}

// A Matroska packet may begin before the requested time, yet give a frame
// at that time, once the samples put before the beginning have been taken
// off. Seeking by sound to the time of the frame can miss that packet.
static int64_t inspect_from(const inspect_t *in, int64_t target, int video) {
    reader_t *r = in->r;
    if (!is_container(r, "matroska")) {
        return target;
    }
    int64_t from = target;
    for (int i = 0; i < in->n_decs; i++) {
        const inspect_dec_t *d = &in->decs[i];
        AVStream *st = r->fmt->streams[d->index];
        const AVCodecParameters *par = st->codecpar;
        if (d->first.delay > 0 && par->sample_rate > 0 && st->time_base.num > 0 && st->time_base.den > 0) {
            // Round up in the stream's ticks, as 312 samples at 48 kHz can be 7 ms here.
            // With pictures the index can tell of those alone. Leave the sound
            // its seek preroll where it is not yet known to have begun.
            int samples = video ? FFMAX(d->first.delay, par->seek_preroll) : d->first.delay;
            int64_t ticks = av_rescale_q_rnd(samples, (AVRational){1, par->sample_rate}, st->time_base, AV_ROUND_UP);
            int64_t at = target - av_clip64(near_us(ticks, st->time_base), 0, LOOK_FAR_US);
            const int64_t first = first_key_us(st);
            // The index of the pictures does not tell whether a track that the opening did not reach has begun, only an
            // earlier packet of it does: take one along, as the one over the keyframe may lie in the cluster before.
            at -= video && first == INT64_MAX ? 200000 : 0;
            if (at <= first) { // or the opening did not reach that track
                from = FFMIN(from, at);
            }
        }
    }
    return FFMAX(from, r->start_us);
}

// FrameReader opens a decoder just once. If the sound began too late for the
// opening to meet it, keep the decoder's usual delay unless the index shows
// that an earlier packet went by. A time alone cannot identify a known one.
static int inspect_delay(reader_t *r, first_sound_t *first, AVPacket *pkt) {
    int delay = first->delay;
    first->delay = 0;
    if (first_packet(r, first, pkt)) {
        return give_delay(pkt, delay);
    }
    AVStream *st = r->fmt->streams[pkt->stream_index];
    const AVIndexEntry *earlier = avformat_index_get_entry(st, 0);
    if (first->met || (earlier != NULL && earlier->timestamp != AV_NOPTS_VALUE && earlier->timestamp < pkt->pts)) {
        return 0;
    }
    return give_delay(pkt, delay);
}

static int32_t inspect_add_decoder(inspect_t *in, int index) {
    if (in->n_decs >= in->dec_cap) {
        int ncap = in->dec_cap > 0 ? in->dec_cap * 2 : 4;
        inspect_dec_t *nd = realloc(in->decs, (size_t)ncap * sizeof(*nd));
        if (nd == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        in->decs = nd;
        in->dec_cap = ncap;
    }
    AVStream *s = in->r->fmt->streams[index];
    const AVCodec *codec = input_decoder_for(in->r, s);
    if (codec == NULL) {
        return no_decoder(s->codecpar->codec_id);
    }
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    if (ctx == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = avcodec_parameters_to_context(ctx, s->codecpar);
    if (rc < 0) {
        avcodec_free_context(&ctx);
        return status_of(rc);
    }
    ctx->pkt_timebase = s->time_base;
    ctx->thread_count = in->r->threads;
    ctx->max_pixels = PION_FFMPEG_MAX_PIXELS;
    int is_video = s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    // Enable AV_EF_EXPLODE before avcodec_open2 (so frame-thread workers inherit it) for audio
    // and for unseeked non-broadcast video. When seeking mid-file (or on MPEG-TS, which may start
    // mid-GOP), defer AV_EF_EXPLODE until the first decoded frame so open-GOP / intra-refresh
    // pre-roll is discarded cleanly.
    int is_ts = in->r->fmt->iformat != NULL && in->r->fmt->iformat->name != NULL &&
                strstr(in->r->fmt->iformat->name, "mpegts") != NULL;
    int defer_explode = is_video && ((in->start_us != PION_FFMPEG_UNKNOWN && in->start_us > 0) || is_ts);
    if (!defer_explode && s->codecpar->codec_id != AV_CODEC_ID_H264) {
        ctx->err_recognition |= AV_EF_EXPLODE;
    }
    // On a seek the first packet decoded may be well into the sound. Only the first
    // packet of the stream has the samples that its encoder put before the beginning.
    int delay = !is_video && in->start_us > 0 && in->packets_read == 0 ? take_delay(in->r, s, ctx) : 0;
    rc = avcodec_open2(ctx, codec, NULL);
    if (rc < 0) {
        avcodec_free_context(&ctx);
        return input_decode_err(in->r, s, codec, status_of(rc));
    }
    in->decs[in->n_decs++] = (inspect_dec_t){.index = index, .ctx = ctx, .defer_explode = defer_explode, .first.delay = delay};
    s->discard = AVDISCARD_DEFAULT;
    return 0;
}

static int inspect_all_done(const inspect_t *in) {
    if (in->end_us == PION_FFMPEG_UNKNOWN) {
        return 0;
    }
    if (in->has_max_dts && in->max_dts_us >= in->end_us + INSPECT_SPARSE_SLACK_US) {
        return 1;
    }
    if (in->only_stream >= 0) {
        return in->only_stream < in->stream_cap && in->stream_done[in->only_stream] != 0;
    }
    if (in->decode) {
        for (int i = 0; i < in->n_decs; i++) {
            int si = in->decs[i].index;
            if (si < in->stream_cap && !in->stream_done[si]) {
                return 0;
            }
        }
        return in->n_decs > 0;
    }
    int any = 0;
    unsigned nb = in->r->fmt->nb_streams;
    if ((int)nb > in->stream_cap) {
        nb = (unsigned)in->stream_cap;
    }
    for (unsigned i = 0; i < nb; i++) {
        const AVStream *st = in->r->fmt->streams[i];
        if (is_cover(st) || st->discard == AVDISCARD_ALL) {
            continue;
        }
        any = 1;
        if (!in->stream_done[i]) {
            return 0;
        }
    }
    return any;
}

static void inspect_drain_all(inspect_t *in) {
    for (int i = 0; i < in->n_decs; i++) {
        if (!in->decs[i].draining) {
            in->decs[i].draining = 1;
            avcodec_send_packet(in->decs[i].ctx, NULL);
        }
    }
}

int64_t pion_ffmpeg_inspect_open_input(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                                       int32_t decode, int32_t stream, int64_t start_us, int64_t end_us, int32_t threads,
                                       const char *input, int64_t input_len) {
    if ((path == NULL ? data == NULL || data_len <= 0 || (uint64_t)data_len > SIZE_MAX : !is_text(path, path_len) || path_len == 0) ||
        (decode != 0 && decode != 1) || stream < -1 || threads < 0 || threads > 1024 ||
        input_len < 0 || (input_len > 0 && input == NULL) ||
        (start_us != PION_FFMPEG_UNKNOWN && (start_us < -FAR_US / 2 || start_us > FAR_US / 2)) ||
        (end_us != PION_FFMPEG_UNKNOWN && (end_us < -FAR_US / 2 || end_us > FAR_US / 2)) ||
        (start_us != PION_FFMPEG_UNKNOWN && end_us != PION_FFMPEG_UNKNOWN && end_us <= start_us)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int32_t st = begin();
    if (st != 0) {
        return st;
    }
    inspect_t *in = calloc(1, sizeof(*in));
    reader_t *r = calloc(1, sizeof(*r));
    char *url = path == NULL ? NULL : file_url(path);
    if (in == NULL || r == NULL || (path != NULL && url == NULL)) {
        av_free(url);
        free(r);
        free(in);
        return PION_FFMPEG_E_NOMEM;
    }
    in->r = r;
    in->decode = decode;
    in->only_stream = stream;
    in->start_us = start_us;
    in->end_us = end_us;
    in->threads = threads;
    in->need_key_stream = -1;
    in->pkt = av_packet_alloc();
    in->frame = av_frame_alloc();
    if (in->pkt == NULL || in->frame == NULL) {
        av_free(url);
        inspect_free(in);
        return PION_FFMPEG_E_NOMEM;
    }
    if (path == NULL && read_copy(r, data, data_len) != 0) {
        inspect_free(in);
        return PION_FFMPEG_E_NOMEM;
    }
    if (input_len > 0) {
#if !defined(__EMSCRIPTEN__)
        st = input_learn(input, input_len, &r->input);
#else
        st = AVERROR(ENOSYS);
#endif
    }
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0, 0, 0, 0, 0, 0, threads};
    if (st == 0) {
        st = reader_start(r, url, cfg);
    }
    if (st == 0 && (is_far(r->start_us) || (r->fmt->duration != AV_NOPTS_VALUE && is_far(r->fmt->duration)))) {
        st = AVERROR_INVALIDDATA;
    }
    if (st == 0 && stream >= 0 && (unsigned)stream >= r->fmt->nb_streams) {
        st = PION_FFMPEG_E_NO_STREAM;
    }
    unsigned nb = st == 0 ? r->fmt->nb_streams : 0;
    const int keep_avi = st == 0 && stream >= 0 && is_avi(r) &&
                         r->fmt->streams[stream]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE;
    if (st == 0) {
        r->fmt->error_recognition |= AV_EF_EXPLODE;
        st = inspect_ensure_streams(in, nb > 0 ? nb : 1);
    }
    if (st == 0) {
        if (decode) {
            for (unsigned i = 0; i < nb; i++) {
                r->fmt->streams[i]->discard = AVDISCARD_ALL;
            }
            for (unsigned i = 0; i < nb && st == 0; i++) {
                if (stream >= 0 && (int)i != stream) {
                    continue;
                }
                AVStream *s = r->fmt->streams[i];
                enum AVMediaType t = s->codecpar->codec_type;
                if ((t != AVMEDIA_TYPE_VIDEO && t != AVMEDIA_TYPE_AUDIO) || is_cover(s)) {
                    if (stream >= 0) {
                        st = PION_FFMPEG_E_NO_STREAM;
                    }
                    continue;
                }
                in->stream_dec_tried[i] = 1;
                st = inspect_add_decoder(in, (int)i);
            }
            if (st == 0 && in->n_decs == 0) {
                st = PION_FFMPEG_E_NO_STREAM;
            }
        } else {
            // Preserve FFmpeg's own AVDISCARD_ALL on auxiliary tracks (e.g. MP4/M4A chapter text tracks)
            // when reading all streams. When reading a single stream with `end_us`, keep other active
            // streams readable so `max_dts_us` can stop a sparse subtitle track without reading to EOF;
            // on AVI also keep other streams when reading a subtitle stream so interleaved `GAB2` text advances.
            for (unsigned i = 0; i < nb; i++) {
                if (stream >= 0) {
                    if ((int)i == stream) {
                        r->fmt->streams[i]->discard = AVDISCARD_DEFAULT;
                    } else if (end_us == PION_FFMPEG_UNKNOWN && !keep_avi) {
                        r->fmt->streams[i]->discard = AVDISCARD_ALL;
                    }
                }
            }
        }
    }
    if (st == 0 && start_us != PION_FFMPEG_UNKNOWN && start_us > 0) {
        int vs = -1;
        if (stream >= 0) {
            if (r->fmt->streams[stream]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !is_cover(r->fmt->streams[stream])) {
                vs = stream;
            }
        } else {
            for (unsigned i = 0; i < nb; i++) {
                if (r->fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !is_cover(r->fmt->streams[i])) {
                    vs = (int)i;
                    break;
                }
            }
        }
        int hears = stream < 0 || r->fmt->streams[stream]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
        int64_t target = start_us + r->start_us;
        // Containers like Matroska cannot seek to negative timestamps; when the stream starts below 0
        // and the target is still <= 0, stay at the beginning instead of jumping forward to timestamp 0.
        if (!(r->start_us < 0 && target <= 0)) {
            int s_rc;
            if (decode && inspect_needs_first(in, UINT64_MAX)) {
                r->inspecting = in;
                target = inspect_from(in, target, vs >= 0);
            }
            if (vs >= 0) {
                r->video.index = vs;
                s_rc = go_to(r, target, decode ? target : PION_FFMPEG_UNKNOWN);
                r->video.index = -1;
            } else if (hears) {
                s_rc = go_to(r, target, target);
            } else if (r->fmt->streams[stream]->time_base.num > 0) {
                // Seek directly on the requested non-video stream so containers like FLV do not
                // seek on an earlier-ending default video stream (works across FFmpeg 5.1..9.1).
                forget_end(r);
                int64_t s_ts = av_rescale_q(target, AV_TIME_BASE_Q, r->fmt->streams[stream]->time_base);
                s_rc = avformat_seek_file(r->fmt, stream, INT64_MIN, s_ts, s_ts, 0);
            } else {
                s_rc = demux_seek(r, target);
            }
            r->inspecting = NULL;
            if (s_rc >= 0) {
                if (vs >= 0) {
                    in->need_key_stream = vs;
                }
            } else {
                // Seeking failed (e.g. unindexed or negative-timestamp container): reopen cleanly at byte 0.
                reader_t *again = calloc(1, sizeof(*again));
                if (again == NULL) {
                    st = PION_FFMPEG_E_NOMEM;
                } else {
                    again->mem = r->mem;
                    again->mem_len = r->mem_len;
                    again->let_go = r->let_go;
                    again->keeper = r->keeper;
                    r->let_go = NULL; // that is up to the new one
#if !defined(__EMSCRIPTEN__)
                    again->input = r->input;
                    r->input = NULL;
#endif
                    reader_free(r);
                    in->r = r = again;
                    st = reader_start(r, url, cfg);
                    if (st == 0) {
                        r->fmt->error_recognition |= AV_EF_EXPLODE;
                        if (decode) {
                            for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
                                r->fmt->streams[i]->discard = AVDISCARD_ALL;
                            }
                            for (int i = 0; i < in->n_decs; i++) {
                                r->fmt->streams[in->decs[i].index]->discard = AVDISCARD_DEFAULT;
                            }
                        } else if (stream >= 0) {
                            for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
                                if ((int)i == stream) {
                                    r->fmt->streams[i]->discard = AVDISCARD_DEFAULT;
                                } else if (end_us == PION_FFMPEG_UNKNOWN && !keep_avi) {
                                    r->fmt->streams[i]->discard = AVDISCARD_ALL;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    av_free(url);
    int64_t h = st == 0 ? publish(in, PION_FFMPEG_SLOT_INSPECT) : st;
    if (h <= 0) {
        inspect_free(in);
    }
    return h;
}

int64_t pion_ffmpeg_inspect_open(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                                 int32_t decode, int32_t stream, int64_t start_us, int64_t end_us, int32_t threads) {
    return pion_ffmpeg_inspect_open_input(path, path_len, data, data_len, decode, stream, start_us, end_us, threads,
                                          NULL, 0);
}

int32_t pion_ffmpeg_inspect_clock(int64_t h, int64_t *start_us) {
    if (start_us == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    *start_us = ((const inspect_t *)s->obj)->r->start_us;
    release(s);
    return 0;
}

int32_t pion_ffmpeg_inspect_info(int64_t h, int64_t *info, char *format) {
    if (info == NULL || format == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t n = reader_info_of(((const inspect_t *)s->obj)->r, info, format);
    release(s);
    return n;
}

int32_t pion_ffmpeg_inspect_stream(int64_t h, int32_t index, int64_t *info, char *codec, char *pixel_format) {
    if (info == NULL || codec == NULL || pixel_format == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t rc = reader_stream_of(((inspect_t *)s->obj)->r, index, info, codec, pixel_format);
    release(s);
    return rc;
}

int32_t pion_ffmpeg_inspect_stream_detail(int64_t h, int32_t index, int64_t *level, char *names) {
    if (level == NULL || names == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t rc = reader_stream_detail_of(((const inspect_t *)s->obj)->r, index, level, names);
    release(s);
    return rc;
}

int32_t pion_ffmpeg_inspect_light(int64_t h, int32_t index, int64_t *light) {
    if (light == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t st = reader_light_of(((const inspect_t *)s->obj)->r, index, light);
    release(s);
    return st;
}

int64_t pion_ffmpeg_inspect_tags(int64_t h, int32_t index, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = reader_tags_of(((const inspect_t *)s->obj)->r, index, out);
    release(s);
    return n;
}

int64_t pion_ffmpeg_inspect_marks(int64_t h, int32_t index, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const inspect_t *in = s->obj;
    int64_t n = PION_FFMPEG_E_BAD_ARG;
    if (index >= 0 && (unsigned)index < in->r->fmt->nb_streams) {
        AVBPrint text;
        av_bprint_init(&text, 0, INT32_MAX);
        for (int bit = 0; bit < 31; bit++) {
            const char *name =
                (in->r->fmt->streams[index]->disposition & (1 << bit)) == 0 ? NULL : av_disposition_to_string(1 << bit);
            if (name != NULL) {
                put_text(&text, name);
            }
        }
        n = give_text(&text, out);
    }
    release(s);
    return n;
}

int64_t pion_ffmpeg_inspect_chapters(int64_t h, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = reader_chapters_of(((const inspect_t *)s->obj)->r, out);
    release(s);
    return n;
}

int64_t pion_ffmpeg_inspect_programs(int64_t h, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = reader_programs_of(((const inspect_t *)s->obj)->r, out);
    release(s);
    return n;
}

int64_t pion_ffmpeg_inspect_codec_data(int64_t h, int32_t index, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const AVFormatContext *fmt = ((const inspect_t *)s->obj)->r->fmt;
    if (index < 0) {
        release(s);
        return PION_FFMPEG_E_BAD_ARG;
    }
    if ((unsigned)index >= fmt->nb_streams) {
        release(s);
        return PION_FFMPEG_E_NO_STREAM;
    }
    const AVCodecParameters *par = fmt->streams[index]->codecpar;
    int64_t n = 0;
    if (par != NULL && par->extradata != NULL && par->extradata_size > 0) {
        uint8_t *copy = malloc((size_t)par->extradata_size);
        if (copy == NULL) {
            release(s);
            return PION_FFMPEG_E_NOMEM;
        }
        memcpy(copy, par->extradata, (size_t)par->extradata_size);
        *out = copy;
        n = par->extradata_size;
    }
    release(s);
    return n;
}

int32_t pion_ffmpeg_inspect_counts(int64_t h, int64_t *packets, int64_t *frames) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const inspect_t *in = s->obj;
    if (packets != NULL) {
        *packets = in->packets_read;
    }
    if (frames != NULL) {
        *frames = in->frames_read;
    }
    release(s);
    return 0;
}

// Checks whether a natural EOF happened before a container's declared end (truncated MP4/MOV/MKV or I/O error).
static int32_t inspect_check_eof(const inspect_t *in) {
    if (in->r->fmt->pb != NULL && in->r->fmt->pb->error < 0) {
        return status_of(in->r->fmt->pb->error);
    }
    int64_t size = cut_size(in->r->fmt->pb);
    if (lacks_packet(in->r, size, 0, PION_FFMPEG_UNKNOWN) || lacks_cluster(in->r, size)) {
        return cut_says(in->r, NULL);
    }
    return 0;
}

static int32_t pack_pkt_side_data(const AVPacket *pkt, uint8_t **out_side, int64_t *out_count) {
    *out_side = NULL;
    *out_count = 0;
    int n = pkt->side_data_elems;
    if (n <= 0 || pkt->side_data == NULL) {
        return 0;
    }
    size_t hdr = (size_t)n * 2 * sizeof(int64_t);
    size_t total = hdr;
    for (int i = 0; i < n; i++) {
        const AVPacketSideData *sd = &pkt->side_data[i];
        const char *name = av_packet_side_data_name(sd->type);
        size_t nlen = name != NULL ? strlen(name) : 0;
        size_t dlen = sd->size;
        if (total > SIZE_MAX - nlen - 1 - dlen) {
            return PION_FFMPEG_E_NOMEM;
        }
        total += nlen + 1 + dlen;
    }
    uint8_t *buf = malloc(total);
    if (buf == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int64_t *lens = (int64_t *)buf;
    size_t pos = hdr;
    for (int i = 0; i < n; i++) {
        const AVPacketSideData *sd = &pkt->side_data[i];
        const char *name = av_packet_side_data_name(sd->type);
        size_t nlen = name != NULL ? strlen(name) : 0;
        size_t dlen = sd->size;
        lens[2 * i] = (int64_t)nlen;
        lens[2 * i + 1] = (int64_t)dlen;
        if (nlen > 0) {
            memcpy(buf + pos, name, nlen);
        }
        buf[pos + nlen] = '\0';
        pos += nlen + 1;
        if (dlen > 0 && sd->data != NULL) {
            memcpy(buf + pos, sd->data, dlen);
            pos += dlen;
        }
    }
    *out_side = buf;
    *out_count = n;
    return 0;
}

static int32_t pack_frame_side_data(const AVFrame *f, uint8_t **out_side, int64_t *out_count) {
    *out_side = NULL;
    *out_count = 0;
    int n = f->nb_side_data;
    if (n <= 0 || f->side_data == NULL) {
        return 0;
    }
    size_t hdr = (size_t)n * 2 * sizeof(int64_t);
    size_t total = hdr;
    for (int i = 0; i < n; i++) {
        const AVFrameSideData *sd = f->side_data[i];
        const char *name = av_frame_side_data_name(sd->type);
        size_t nlen = name != NULL ? strlen(name) : 0;
        size_t dlen = sd->size;
        if (total > SIZE_MAX - nlen - 1 - dlen) {
            return PION_FFMPEG_E_NOMEM;
        }
        total += nlen + 1 + dlen;
    }
    uint8_t *buf = malloc(total);
    if (buf == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int64_t *lens = (int64_t *)buf;
    size_t pos = hdr;
    for (int i = 0; i < n; i++) {
        const AVFrameSideData *sd = f->side_data[i];
        const char *name = av_frame_side_data_name(sd->type);
        size_t nlen = name != NULL ? strlen(name) : 0;
        size_t dlen = sd->size;
        lens[2 * i] = (int64_t)nlen;
        lens[2 * i + 1] = (int64_t)dlen;
        if (nlen > 0) {
            memcpy(buf + pos, name, nlen);
        }
        buf[pos + nlen] = '\0';
        pos += nlen + 1;
        if (dlen > 0 && sd->data != NULL) {
            memcpy(buf + pos, sd->data, dlen);
            pos += dlen;
        }
    }
    *out_side = buf;
    *out_count = n;
    return 0;
}

static int32_t inspect_next_packet(inspect_t *in, int64_t *info, uint8_t **out_data,
                                   uint8_t **out_side, int64_t *out_side_count) {
    if (in->decode) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if ((in->start_us != PION_FFMPEG_UNKNOWN || in->end_us != PION_FFMPEG_UNKNOWN) &&
        in->r->fmt->iformat != NULL && (in->r->fmt->iformat->flags & AVFMT_NOTIMESTAMPS) != 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (in->eof) {
        return 0;
    }
    for (;;) {
        av_packet_unref(in->pkt);
        int rc = next_packet(in->r, in->pkt);
        if (rc == AVERROR_EOF) {
            in->eof = 1;
            return inspect_check_eof(in);
        }
        if (rc < 0) {
            return status_of(rc);
        }
        in->packets_read++;
        int si = in->pkt->stream_index;
        if (si < 0 || (unsigned)si >= in->r->fmt->nb_streams) {
            continue;
        }
        int32_t grow_rc = inspect_ensure_streams(in, in->r->fmt->nb_streams);
        if (grow_rc < 0) {
            av_packet_unref(in->pkt);
            return grow_rc;
        }
        in->stream_pkts[si]++;
        const AVStream *st = in->r->fmt->streams[si];
        if (is_far_ts(in->pkt->pts, st) || is_far_ts(in->pkt->dts, st)) {
            av_packet_unref(in->pkt);
            return AVERROR_INVALIDDATA;
        }
        int64_t pts_us = in->pkt->pts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : rel_us(in->r, st, in->pkt->pts);
        int64_t dts_us = in->pkt->dts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : rel_us(in->r, st, in->pkt->dts);
        int64_t dur_us = in->pkt->duration > 0 ? near_us(in->pkt->duration, st->time_base) : PION_FFMPEG_UNKNOWN;
        if (pts_us != PION_FFMPEG_UNKNOWN || dts_us != PION_FFMPEG_UNKNOWN) {
            in->stream_has_ts[si] = 1;
        }
        // Track max_dts_us across all non-discarded streams so selecting a single sparse subtitle track
        // with `end_us` still stops at `end_us + INSPECT_SPARSE_SLACK_US` instead of reading to EOF.
        if (dts_us != PION_FFMPEG_UNKNOWN && (!in->has_max_dts || dts_us > in->max_dts_us)) {
            in->max_dts_us = dts_us;
            in->has_max_dts = 1;
        }
        if (in->end_us != PION_FFMPEG_UNKNOWN && in->has_max_dts &&
            in->max_dts_us >= in->end_us + INSPECT_SPARSE_SLACK_US) {
            in->eof = 1;
            av_packet_unref(in->pkt);
            return 0;
        }
        // After a seek on unindexed containers (e.g. MPEG-TS), skip leading packets until the first
        // keyframe of the primary video stream so PacketReader always starts at a keyframe.
        if (in->need_key_stream >= 0) {
            if (si == in->need_key_stream && (in->pkt->flags & AV_PKT_FLAG_KEY) != 0) {
                in->need_key_stream = -1;
            } else {
                continue;
            }
        }
        if (in->only_stream >= 0 && si != in->only_stream) {
            continue;
        }
        if (pts_us == PION_FFMPEG_UNKNOWN && dts_us == PION_FFMPEG_UNKNOWN && !in->stream_has_ts[si] &&
            st->start_time == AV_NOPTS_VALUE &&
            (in->start_us != PION_FFMPEG_UNKNOWN || in->end_us != PION_FFMPEG_UNKNOWN)) {
            av_packet_unref(in->pkt);
            return PION_FFMPEG_E_BAD_ARG;
        }
        if (in->end_us != PION_FFMPEG_UNKNOWN) {
            // Stop by DTS so B-frames whose PTS precedes `end_us` after a higher-PTS reference frame are not missed.
            if (dts_us != PION_FFMPEG_UNKNOWN && dts_us >= in->end_us) {
                in->stream_done[si] = 1;
                if (inspect_all_done(in)) {
                    in->eof = 1;
                    av_packet_unref(in->pkt);
                    return 0;
                }
            } else if (inspect_all_done(in)) {
                in->eof = 1;
                av_packet_unref(in->pkt);
                return 0;
            }
            if (in->stream_done[si]) {
                continue;
            }
        }
        int64_t t = pts_us != PION_FFMPEG_UNKNOWN ? pts_us : dts_us;
        if (t != PION_FFMPEG_UNKNOWN) {
            int in_range = in->end_us == PION_FFMPEG_UNKNOWN || t < in->end_us;
            in->last_in_range[si] = (uint8_t)in_range;
            if (!in_range) {
                continue;
            }
        } else if (!in->last_in_range[si]) {
            continue;
        }
        if (out_data != NULL) {
            *out_data = NULL;
            if (in->pkt->size > 0 && in->pkt->data != NULL) {
                uint8_t *copy = malloc((size_t)in->pkt->size);
                if (copy == NULL) {
                    av_packet_unref(in->pkt);
                    return PION_FFMPEG_E_NOMEM;
                }
                memcpy(copy, in->pkt->data, (size_t)in->pkt->size);
                *out_data = copy;
            }
        }
        if (out_side != NULL && out_side_count != NULL) {
            int32_t sd_rc = pack_pkt_side_data(in->pkt, out_side, out_side_count);
            if (sd_rc < 0) {
                if (out_data != NULL) {
                    free(*out_data);
                    *out_data = NULL;
                }
                av_packet_unref(in->pkt);
                return sd_rc;
            }
        }
        info[0] = si;
        info[1] = stream_kind_of(st->codecpar->codec_type);
        info[2] = pts_us;
        info[3] = dts_us;
        info[4] = dur_us;
        info[5] = in->pkt->size;
        info[6] = in->pkt->pos >= 0 ? in->pkt->pos : PION_FFMPEG_UNKNOWN;
        info[7] = ((in->pkt->flags & AV_PKT_FLAG_KEY) != 0 ? PION_FFMPEG_PKT_FLAG_KEY : 0) |
                  ((in->pkt->flags & AV_PKT_FLAG_DISCARD) != 0 ? PION_FFMPEG_PKT_FLAG_DISCARD : 0) |
                  ((in->pkt->flags & AV_PKT_FLAG_CORRUPT) != 0 ? PION_FFMPEG_PKT_FLAG_CORRUPT : 0);
        av_packet_unref(in->pkt);
        return 1;
    }
}

int32_t pion_ffmpeg_inspect_next_packet(int64_t h, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    memset(info, 0, 8 * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t rc = inspect_next_packet(s->obj, info, NULL, NULL, NULL);
    release(s);
    return rc;
}

int32_t pion_ffmpeg_inspect_next_packet_data(int64_t h, int64_t *info, uint8_t **out_data,
                                             uint8_t **out_side, int64_t *out_side_count) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    memset(info, 0, 8 * sizeof(*info));
    if (out_data != NULL) {
        *out_data = NULL;
    }
    if (out_side != NULL) {
        *out_side = NULL;
    }
    if (out_side_count != NULL) {
        *out_side_count = 0;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t rc = inspect_next_packet(s->obj, info, out_data, out_side, out_side_count);
    release(s);
    return rc;
}

static inspect_dec_t *inspect_decoder_of(inspect_t *in, int stream) {
    for (int i = 0; i < in->n_decs; i++) {
        if (in->decs[i].index == stream) {
            return &in->decs[i];
        }
    }
    return NULL;
}

static int inspect_needs_first(const inspect_t *in, uint64_t sounds) {
    for (int i = 0; i < in->n_decs; i++) {
        const first_sound_t *first = &in->decs[i].first;
        if (first->delay > 0 && !first->met && (sounds == UINT64_MAX || (sounds & stream_bit(in->decs[i].index)) != 0)) {
            return 1;
        }
    }
    return 0;
}

static void inspect_meet_first(inspect_t *in, const AVPacket *pkt) {
    inspect_dec_t *d = inspect_decoder_of(in, pkt->stream_index);
    if (d != NULL && d->first.delay > 0) {
        first_packet(in->r, &d->first, pkt);
    }
}

static int32_t inspect_next_frame(inspect_t *in, int64_t *info, char *names, int64_t *light,
                                  uint8_t **out_side, int64_t *out_side_count) {
    if (!in->decode) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if ((in->start_us != PION_FFMPEG_UNKNOWN || in->end_us != PION_FFMPEG_UNKNOWN) &&
        in->r->fmt->iformat != NULL && (in->r->fmt->iformat->flags & AVFMT_NOTIMESTAMPS) != 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    for (;;) {
        int all_done = 1;
        for (int k = 0; k < in->n_decs; k++) {
            int idx = (in->active_dec + k) % in->n_decs;
            inspect_dec_t *d = &in->decs[idx];
            if (d->done) {
                continue;
            }
            all_done = 0;
            int rc = d->ctx->codec_type == AVMEDIA_TYPE_AUDIO
                         ? undated_receive(d->ctx, in->r->fmt->streams[d->index]->time_base, can_hold_undated(in->r),
                                           &d->undated, in->frame)
                         : avcodec_receive_frame(d->ctx, in->frame);
            if (rc == AVERROR(EAGAIN)) {
                continue;
            }
            if (rc == AVERROR_EOF) {
                d->done = 1;
                continue;
            }
            if (rc < 0) {
                av_frame_unref(in->frame);
                if (d->defer_explode && !d->sent_key && !d->got_frame && rc == AVERROR_INVALIDDATA) {
                    if (d->first_err == 0) {
                        d->first_err = rc;
                    }
                    in->active_dec = idx;
                    goto next_iter;
                }
                return status_of(rc);
            }
            if (!d->got_frame) {
                d->got_frame = 1;
                d->ctx->err_recognition |= AV_EF_EXPLODE;
            }
            const AVStream *st = in->r->fmt->streams[d->index];
            const AVFrame *f = in->frame;
            if (is_far_ts(f->pts, st) || is_far_ts(f->best_effort_timestamp, st)) {
                av_frame_unref(in->frame);
                return AVERROR_INVALIDDATA;
            }
            int64_t pts_us = f->pts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : rel_us(in->r, st, f->pts);
            int64_t best_us =
                f->best_effort_timestamp == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : rel_us(in->r, st, f->best_effort_timestamp);
            int64_t t = best_us != PION_FFMPEG_UNKNOWN ? best_us : pts_us;
            if (in->start_us == PION_FFMPEG_UNKNOWN || t == PION_FFMPEG_UNKNOWN || t >= in->start_us) {
                d->rest.needed = 0;
            }
            if (t != PION_FFMPEG_UNKNOWN) {
                int in_range = (in->start_us == PION_FFMPEG_UNKNOWN || t >= in->start_us) &&
                               (in->end_us == PION_FFMPEG_UNKNOWN || t < in->end_us);
                in->last_in_range[d->index] = (uint8_t)in_range;
                if (!in_range) {
                    av_frame_unref(in->frame);
                    in->active_dec = idx;
                    goto next_iter;
                }
            } else if (!in->last_in_range[d->index]) {
                av_frame_unref(in->frame);
                in->active_dec = idx;
                goto next_iter;
            }
            int video = st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
            int64_t ticks = *frame_ticks(in->frame);
            int64_t dur_us = ticks > 0 ? near_us(ticks, st->time_base) : PION_FFMPEG_UNKNOWN;
            if (!video && dur_us == PION_FFMPEG_UNKNOWN && f->sample_rate > 0 && f->nb_samples > 0) {
                dur_us = av_rescale(f->nb_samples, 1000000, f->sample_rate);
            }
            memset(names, 0, 5 * PION_FFMPEG_NAME_CAP);
            info[0] = d->index;
            info[1] = video ? PION_FFMPEG_KIND_VIDEO : PION_FFMPEG_KIND_AUDIO;
            info[2] = pts_us;
            info[3] = best_us;
            info[4] = dur_us;
            if (video) {
                info[5] = f->width;
                info[6] = f->height;
                info[7] = f->sample_aspect_ratio.num > 0 && f->sample_aspect_ratio.den > 0 ? f->sample_aspect_ratio.num : 0;
                info[8] = f->sample_aspect_ratio.num > 0 && f->sample_aspect_ratio.den > 0 ? f->sample_aspect_ratio.den : 0;
                info[9] = pict_type_code(f->pict_type);
                info[10] = (frame_is_key(f) ? PION_FFMPEG_FRM_FLAG_KEY : 0) |
                           (frame_is_interlaced(f) ? PION_FFMPEG_FRM_FLAG_INTERLACED : 0) |
                           (frame_is_tff(f) ? PION_FFMPEG_FRM_FLAG_TFF : 0) |
                           (((f->flags & AV_FRAME_FLAG_CORRUPT) != 0 || f->decode_error_flags != 0) ? PION_FFMPEG_FRM_FLAG_CORRUPT : 0);
                const char *pf = av_get_pix_fmt_name(f->format);
                av_strlcpy(names, pf == NULL ? "" : pf, PION_FFMPEG_NAME_CAP);
                if (f->color_primaries != AVCOL_PRI_UNSPECIFIED) {
                    av_strlcpy(names + PION_FFMPEG_NAME_CAP, clean_color_name(av_color_primaries_name(f->color_primaries)),
                               PION_FFMPEG_NAME_CAP);
                }
                if (f->color_trc != AVCOL_TRC_UNSPECIFIED) {
                    av_strlcpy(names + 2 * PION_FFMPEG_NAME_CAP, clean_color_name(av_color_transfer_name(f->color_trc)),
                               PION_FFMPEG_NAME_CAP);
                }
                if (f->colorspace != AVCOL_SPC_UNSPECIFIED) {
                    av_strlcpy(names + 3 * PION_FFMPEG_NAME_CAP, clean_color_name(av_color_space_name(f->colorspace)),
                               PION_FFMPEG_NAME_CAP);
                }
                if (f->color_range != AVCOL_RANGE_UNSPECIFIED) {
                    av_strlcpy(names + 4 * PION_FFMPEG_NAME_CAP, clean_color_name(av_color_range_name(f->color_range)),
                               PION_FFMPEG_NAME_CAP);
                }
            } else {
                info[5] = f->sample_rate;
                info[6] = f->ch_layout.nb_channels;
                info[7] = f->nb_samples;
                info[8] = 0;
                info[9] = PION_FFMPEG_PICT_NONE;
                info[10] = (frame_is_key(f) ? PION_FFMPEG_FRM_FLAG_KEY : 0) |
                           (((f->flags & AV_FRAME_FLAG_CORRUPT) != 0 || f->decode_error_flags != 0) ? PION_FFMPEG_FRM_FLAG_CORRUPT : 0);
                const char *sf = av_get_sample_fmt_name(f->format);
                av_strlcpy(names, sf == NULL ? "" : sf, PION_FFMPEG_NAME_CAP);
            }
            if (light != NULL) {
                memset(light, 0, PION_FFMPEG_LIGHT_CELLS * sizeof(*light));
                if (video) {
                    frame_light(f, light);
                }
            }
            if (out_side != NULL && out_side_count != NULL) {
                int32_t sd_rc = pack_frame_side_data(f, out_side, out_side_count);
                if (sd_rc < 0) {
                    av_frame_unref(in->frame);
                    return sd_rc;
                }
            }
            in->frames_read++;
            in->active_dec = idx;
            av_frame_unref(in->frame);
            return 1;
        }
        if (all_done) {
            if (in->pending_err < 0) {
                int32_t err = in->pending_err;
                in->pending_err = 0;
                return err;
            }
            for (int i = 0; i < in->n_decs; i++) {
                if (in->decs[i].rest.needed) {
                    in->decs[i].rest.needed = 0;
                    return status_of(AVERROR_INVALIDDATA);
                }
                if (!in->decs[i].got_frame && in->decs[i].first_err < 0) {
                    int32_t err = status_of(in->decs[i].first_err);
                    in->decs[i].first_err = 0;
                    return err;
                }
            }
            return 0;
        }
        if (in->eof) {
            inspect_drain_all(in);
            continue;
        }
        av_packet_unref(in->pkt);
        int rc = next_packet(in->r, in->pkt);
        if (rc == AVERROR_EOF) {
            in->eof = 1;
            int32_t eof_err = inspect_check_eof(in);
            if (eof_err < 0 && in->pending_err == 0) {
                in->pending_err = eof_err;
            }
            inspect_drain_all(in);
            continue;
        }
        if (rc < 0) {
            if (in->pending_err == 0) {
                in->pending_err = status_of(rc);
            }
            in->eof = 1;
            inspect_drain_all(in);
            continue;
        }
        in->packets_read++;
        int si = in->pkt->stream_index;
        if (si < 0 || (unsigned)si >= in->r->fmt->nb_streams) {
            continue;
        }
        int32_t grow_rc = inspect_ensure_streams(in, in->r->fmt->nb_streams);
        if (grow_rc < 0) {
            av_packet_unref(in->pkt);
            return grow_rc;
        }
        in->stream_pkts[si]++;
        const AVStream *st = in->r->fmt->streams[si];
        if (is_far_ts(in->pkt->pts, st) || is_far_ts(in->pkt->dts, st)) {
            av_packet_unref(in->pkt);
            return AVERROR_INVALIDDATA;
        }
        inspect_dec_t *d = inspect_decoder_of(in, si);
        if (d != NULL && d->ctx->codec_type == AVMEDIA_TYPE_AUDIO) {
            shift_piece(in->pkt, &d->rest);
            if (is_far_ts(in->pkt->pts, st) || is_far_ts(in->pkt->dts, st)) {
                av_packet_unref(in->pkt);
                return AVERROR_INVALIDDATA;
            }
        }
        int64_t pts_us = in->pkt->pts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : rel_us(in->r, st, in->pkt->pts);
        int64_t dts_us = in->pkt->dts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : rel_us(in->r, st, in->pkt->dts);
        if (pts_us != PION_FFMPEG_UNKNOWN || dts_us != PION_FFMPEG_UNKNOWN) {
            in->stream_has_ts[si] = 1;
        }
        if (dts_us != PION_FFMPEG_UNKNOWN && (!in->has_max_dts || dts_us > in->max_dts_us)) {
            in->max_dts_us = dts_us;
            in->has_max_dts = 1;
        }
        if (in->need_key_stream >= 0 && st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) { // sound of that time may lie before it
            if (si == in->need_key_stream && (in->pkt->flags & AV_PKT_FLAG_KEY) != 0) {
                in->need_key_stream = -1;
            } else {
                continue;
            }
        }
        // Lazily open decoders for streams that appear mid-file (e.g. FLV/TS late-starting audio).
        if (d == NULL && in->only_stream < 0 && !in->stream_dec_tried[si]) {
            enum AVMediaType t = st->codecpar->codec_type;
            if ((t == AVMEDIA_TYPE_VIDEO || t == AVMEDIA_TYPE_AUDIO) && !is_cover(st)) {
                in->stream_dec_tried[si] = 1;
                int32_t add_rc = inspect_add_decoder(in, si);
                if (add_rc < 0) {
                    av_packet_unref(in->pkt);
                    return add_rc;
                }
                d = inspect_decoder_of(in, si);
            }
        }
        if (d == NULL) {
            continue;
        }
        if (pts_us == PION_FFMPEG_UNKNOWN && dts_us == PION_FFMPEG_UNKNOWN && !in->stream_has_ts[si] &&
            st->start_time == AV_NOPTS_VALUE &&
            (in->start_us != PION_FFMPEG_UNKNOWN || in->end_us != PION_FFMPEG_UNKNOWN)) {
            av_packet_unref(in->pkt);
            return PION_FFMPEG_E_BAD_ARG;
        }
        if (in->end_us != PION_FFMPEG_UNKNOWN) {
            if (dts_us != PION_FFMPEG_UNKNOWN && dts_us >= in->end_us) {
                if (d->ctx->codec_type == AVMEDIA_TYPE_AUDIO && !d->undated.dated && d->undated.n > d->undated.head &&
                    d->past_sent < 32) {
                    // Send dated packet(s) past `end_us` so initial undated frames get anchored; frames >= end_us are filtered out.
                    d->past_sent++;
                } else {
                    in->stream_done[si] = 1;
                    if (!d->draining) {
                        d->draining = 1;
                        avcodec_send_packet(d->ctx, NULL);
                    }
                    if (inspect_all_done(in)) {
                        in->eof = 1;
                        inspect_drain_all(in);
                    }
                    continue;
                }
            } else if (inspect_all_done(in)) {
                in->eof = 1;
                inspect_drain_all(in);
                continue;
            }
        }
        if (d->draining) {
            continue;
        }
        if ((in->pkt->flags & AV_PKT_FLAG_KEY) != 0) {
            d->sent_key = 1;
        }
        if (d->ctx->codec_type == AVMEDIA_TYPE_AUDIO) {
            rc = d->first.delay > 0 ? inspect_delay(in->r, &d->first, in->pkt) : 0;
            if (rc == 0) {
                rc = send_piece(in->r, d->ctx, in->pkt, &d->rest, in->start_us);
            }
        } else {
            rc = avcodec_send_packet(d->ctx, in->pkt);
        }
        av_packet_unref(in->pkt);
        if (rc > 0) {
            continue;
        }
        if (rc < 0) {
            if (d->defer_explode && !d->sent_key && !d->got_frame && rc == AVERROR_INVALIDDATA) {
                if (d->first_err == 0) {
                    d->first_err = rc;
                }
                continue;
            }
            if (in->pending_err == 0) {
                in->pending_err = status_of(rc);
            }
            in->eof = 1;
            inspect_drain_all(in);
            continue;
        }
        in->active_dec = (int)(d - in->decs);
    next_iter:;
    }
}

int32_t pion_ffmpeg_inspect_next_frame(int64_t h, int64_t *info, char *names) {
    if (info == NULL || names == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    memset(info, 0, 11 * sizeof(*info));
    memset(names, 0, 5 * PION_FFMPEG_NAME_CAP);
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t rc = inspect_next_frame(s->obj, info, names, NULL, NULL, NULL);
    release(s);
    return rc;
}

int32_t pion_ffmpeg_inspect_next_frame_ex(int64_t h, int64_t *info, char *names, int64_t *light,
                                          uint8_t **out_side, int64_t *out_side_count) {
    if (info == NULL || names == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    memset(info, 0, 11 * sizeof(*info));
    memset(names, 0, 5 * PION_FFMPEG_NAME_CAP);
    if (light != NULL) {
        memset(light, 0, PION_FFMPEG_LIGHT_CELLS * sizeof(*light));
    }
    if (out_side != NULL) {
        *out_side = NULL;
    }
    if (out_side_count != NULL) {
        *out_side_count = 0;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int32_t rc = inspect_next_frame(s->obj, info, names, light, out_side, out_side_count);
    release(s);
    return rc;
}

int32_t pion_ffmpeg_inspect_close(int64_t h) {
    int32_t rc = 0;
    inspect_free(unpublish(h, PION_FFMPEG_SLOT_INSPECT, &rc));
    return rc;
}
