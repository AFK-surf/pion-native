// A part of pion_ffmpeg.c, included once, at its end: from files to files, decoded, filtered and encoded without a
// picture ever leaving FFmpeg.
//
// Three threads. One reads and decodes (`read_main`), one runs the filters (`filter_main`), and whoever calls `step`
// encodes and writes. Between them lie short queues, so when nobody calls `step` all stand still. The second always says
// which stream it needs next (`wanted`), and the first serves that one before it works ahead. That choice, and in what
// order pictures and sound go on to the encoders, depends on the times in the film alone, never on which thread was
// faster: the same input gives the same bytes.
//
// `t->lock` guards the queues and is a leaf. What only one thread uses says so. An error goes with the stream: what lay
// before it is encoded first. `close` and `stop` set a mark, wake everybody and join; no wait is without that mark.
//
// The `ffmpeg` program is the measure: with the same encoder and settings the streams have the same bytes. Rules that
// look odd here (`sync_picture`, `take_rate`, `fix_times`, the order of the filters in `add_source` and `add_sink`)
// are its own; `e2e/transcode/compare.sh` compares both.

#if !defined(__EMSCRIPTEN__)

#define PION_FFMPEG_SLOT_TRANSCODE 12u

#define TC_PICTURES 8                    // decoded ones that wait, of each stream; and before the encoders
#define TC_BLOCKS   64                   // the same of sound
#define TC_AHEAD    (INT64_C(32) << 20)  // packets held for other streams; beyond, only what is wanted is read
#define TC_HELD     (INT64_C(512) << 20) // beyond that a file is too badly interleaved
#define TC_DAMAGE   2                    // a word between functions here, no status
#define TC_MAX_DUPS (30 * 108000)        // one picture is not shown again more often

enum { SYNC_EACH, SYNC_VARIABLE, SYNC_CONSTANT, SYNC_CONSTANT_LATE }; // the last: without pictures before the first

// A decoded stream of an input.
typedef struct tc_stream {
    int source;
    AVStream *st;
    AVCodecContext *ctx;
    int users; // the filter thread's: how many ends of graphs still take from it

    // The reading thread's.
    packets_t packets;
    int taken; // of them
    int flushed, unwrapped;
    int hurt, broken, whole; // the decoder refused this packet; what it said of the first one; it has given a frame
    int64_t dts, next_dts; // us, as the input goes on by itself
    int64_t last_pts, lasts, resample; // of the last frame, in `tick`
    AVRational tick;
    int rate;

    // Under the lock.
    AVFrame *frames[TC_BLOCKS];
    int first, n;
    int asked; // how often: the second time on it is worth working ahead
    int ended; // nothing comes behind the frames
    int over;  // nobody wants any more
    int64_t end_pts;
    AVRational end_tick;
} tc_stream_t;

typedef struct tc_source {
    reader_t *r;
    uint8_t *mem;
    input_t *input;
    int64_t start_us, end_us; // UNKNOWN: to its end
    int over;                 // the reading thread's, as those below
    int64_t offset_us, jump_us, last_us;
} tc_source_t;

struct tc_output;

// A stream of an output.
typedef struct tc_lane {
    struct tc_output *out;
    enum AVMediaType type;
    encoder_t e;
    const AVCodec *codec;
    int from; // the stream it is, or -1: a graph made it

    // How it leaves the graph. What is 0 or NONE is free; it is fixed once the graph ran, so that a change in the input
    // does not reach the encoder.
    int width, height, format, matrix, range, rate, channels, fixed;
    AVChannelLayout layout;
    int palette;
    const AVCodecHWConfig *hw;

    // The filter thread's.
    int sync, variable, timed, came, ended;
    AVRational fps, tick; // read by the encoding one behind the first frame
    int64_t next_pts, number;
    AVFrame *last;
    int64_t again[3]; // how often the last pictures were shown once more
    int dropped;

    // The encoding thread's.
    AVFrame *surface;
    int opened, done;
    AVFrame **blocks; // of sound, until there are as many samples as the encoder takes
    int n_blocks, cap_blocks, cut;
    int64_t samples;
    int64_t last_dts;
    int gave; // the encoder gave something
    AVDictionary *late; // options of the caller's that only opening the encoder can judge
} tc_lane_t;

typedef struct tc_sound {
    const int64_t *cfg;
    const char *encoder, *options;
    AVDictionary *tags;
} tc_sound_t;

typedef struct tc_output {
    writer_t *w; // `w->fmt` is the output; its own encoders stay empty
    struct transcode *t;
    char *path, *temp;
    int temp_made, header, complete;
    int64_t *cfg;
    char *names, *maps; // `maps`: filter of the pictures, of the sound, then the streams
    int n_maps, untagged;
    const char *video_encoder, *pixel_format, *video_options, *stats, *subtitles;
    const int64_t *subtitles_cfg;
    AVDictionary *video_tags;
    tc_sound_t *sounds;
    int n_sounds;
    extras_t *extras;
    tc_lane_t **lanes;
    int n_lanes;
    packets_t held; // until the header is written
    int64_t held_bytes;
    unsigned chapters;
    int64_t bytes;
} tc_output_t;

// An end of a graph that takes from a stream.
typedef struct tc_end {
    int stream;
    AVFilterContext *src;
    AVFrame *like; // what the graph is built for; without data
    int known, ended, turned, bits;
    int has_matrix;
    int32_t matrix[9];
    int has_mix;
    AVDownmixInfo mix; // how loud the film wants its other channels in stereo
    AVFrame *held; // the one that says what comes, until the graph is there
} tc_end_t;

typedef struct tc_graph {
    const char *text;
    int simple, threads;
    AVFilterGraph *graph;
    tc_end_t *ins;
    int n_ins;
    tc_lane_t **outs;
    AVFilterContext **sinks;
    int n_outs;
    int endless; // it may give frames without getting any
    int plain;   // it touches no sample
    int over, waits;
    char *text_own;
} tc_graph_t;

enum { TC_FRAME, TC_SHAPE, TC_END }; // SHAPE: there is no frame, only what one would look like

typedef struct tc_item {
    AVFrame *frame;
    tc_lane_t *to;
    int kind, bits;
} tc_item_t;

typedef struct transcode {
    tc_source_t *sources;
    int n_sources;
    tc_stream_t *streams;
    int n_streams;
    tc_graph_t *graphs;
    int n_graphs;
    tc_output_t *outs[PION_FFMPEG_MAX_OUTPUTS];
    int n_outs;
    char *names; // the graph and the files
    allowed_files_t files;
    int threads;
    int started, over, complete;
    AVPacket *pkt; // the reading thread's, as the next one
    int64_t held_bytes;
    int64_t done_us, total_us;

    pion_ffmpeg_lock_t lock;
    pion_ffmpeg_cond_t cond;
    int wanted; // a stream, or -1
    tc_item_t items[TC_BLOCKS];
    int first, n, pictures;
    int32_t lost;     // why the reading thread gave up
    int damage;       // a decoder refused a packet, and no step has said so yet
    int filter_ended; // nothing comes behind the items; `status` says why
    int32_t status;
    volatile uint64_t quit, stopped, closed;
    int running;
#if defined(_WIN32)
    HANDLE threads_at[2];
#else
    pthread_t threads_at[2];
#endif
} transcode_t;

#if defined(PION_FFMPEG_TESTING)
static int g_tc_left; // those that `close` left to a thread
int pion_ffmpeg_transcode_left(void) { return __atomic_load_n(&g_tc_left, __ATOMIC_ACQUIRE); }
#endif

static int is_interlaced(const AVFrame *f, int *top) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 7, 100)
    *top = (f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0;
    return (f->flags & AV_FRAME_FLAG_INTERLACED) != 0;
#else
    *top = f->top_field_first;
    return f->interlaced_frame;
#endif
}

static int tc_is_over(void *arg) { return a_load64(&((transcode_t *)arg)->quit) != 0; }

// What a write looks at: the threads are over before the outputs are finished.
static int tc_is_closed(void *arg) { return a_load64(&((transcode_t *)arg)->closed) != 0; }

// ---------------------------------------------------------------------------------------------
// Reading and decoding: a thread of its own
// ---------------------------------------------------------------------------------------------

static int tc_room(const tc_stream_t *s) {
    return !s->ended && !s->over && s->n < (s->st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ? TC_PICTURES : TC_BLOCKS);
}

// Puts the packet's times on the clip's own clock, which begins where the clip does, and mends what broadcasts do to
// theirs: a counter that starts anew, and clocks set to another time.
static int fix_times(tc_source_t *c, tc_stream_t *s, AVPacket *pkt) {
    enum { JUMP_US = 10 * 1000000, WRONG_US = 108000 };
    const AVFormatContext *fmt = c->r->fmt;
    const AVStream *st = s->st;
    const AVRational tb = st->time_base;
    if (is_far_ts(pkt->pts, st) || is_far_ts(pkt->dts, st)) {
        return AVERROR_INVALIDDATA;
    }
    if (!s->unwrapped && fmt->start_time != AV_NOPTS_VALUE && st->pts_wrap_bits > 0 && st->pts_wrap_bits < 63) {
        int64_t late = av_sat_add64(av_rescale_q(c->r->start_us, US, tb), INT64_C(1) << (st->pts_wrap_bits - 1));
        int64_t *both[2] = {&pkt->dts, &pkt->pts};
        s->unwrapped = 1;
        for (int i = 0; i < 2; i++) {
            if (*both[i] != AV_NOPTS_VALUE && *both[i] > late) {
                *both[i] -= INT64_C(1) << st->pts_wrap_bits;
                s->unwrapped = 0;
            }
        }
    }
    int64_t by = av_sat_add64(av_rescale_q(c->offset_us, US, tb), av_rescale_q(c->jump_us, US, tb));
    pkt->dts = pkt->dts == AV_NOPTS_VALUE ? pkt->dts : av_sat_add64(pkt->dts, by);
    pkt->pts = pkt->pts == AV_NOPTS_VALUE ? pkt->pts : av_sat_add64(pkt->pts, by);
    if (pkt->dts != AV_NOPTS_VALUE) {
        int64_t at = near_us(pkt->dts, tb), jump = 0;
        if ((fmt->iformat->flags & AVFMT_TS_DISCONT) != 0) {
            if (s->next_dts != AV_NOPTS_VALUE) {
                jump = at - s->next_dts;
                jump = llabs(jump) > JUMP_US || at + 100000 < s->dts ? jump : 0;
            } else if (c->last_us != AV_NOPTS_VALUE) {
                jump = at - c->last_us;
                jump = llabs(jump) > JUMP_US ? jump : 0;
            }
            if (jump != 0) {
                c->jump_us = clamp_us(c->jump_us - jump);
                pkt->dts = av_sat_sub64(pkt->dts, av_rescale_q(jump, US, tb));
                pkt->pts = pkt->pts == AV_NOPTS_VALUE ? pkt->pts : av_sat_sub64(pkt->pts, av_rescale_q(jump, US, tb));
            }
        } else if (s->next_dts != AV_NOPTS_VALUE) { // so far off that it cannot be meant
            if (llabs(at - s->next_dts) > WRONG_US * INT64_C(1000000)) {
                pkt->dts = AV_NOPTS_VALUE;
            }
            if (pkt->pts != AV_NOPTS_VALUE && llabs(near_us(pkt->pts, tb) - s->next_dts) > WRONG_US * INT64_C(1000000)) {
                pkt->pts = AV_NOPTS_VALUE;
            }
        }
        c->last_us = pkt->dts == AV_NOPTS_VALUE ? c->last_us : near_us(pkt->dts, tb);
    }
    if (is_far_ts(pkt->pts, st) || is_far_ts(pkt->dts, st)) { // now that it is moved
        return AVERROR_INVALIDDATA;
    }
    // Where the next packet should lie.
    const AVCodecParameters *par = st->codecpar;
    if (s->next_dts == AV_NOPTS_VALUE) {
        int64_t early = st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0
                            ? av_rescale(par->video_delay, 1000000 * (int64_t)st->avg_frame_rate.den, st->avg_frame_rate.num) : 0;
        s->dts = (pkt->pts == AV_NOPTS_VALUE ? 0 : near_us(pkt->pts, tb)) - early;
        s->next_dts = s->dts;
    }
    s->dts = pkt->dts != AV_NOPTS_VALUE ? near_us(pkt->dts, tb) : clamp_us(s->next_dts);
    s->next_dts = s->dts;
    if (par->codec_type == AVMEDIA_TYPE_AUDIO && par->sample_rate > 0) {
        s->next_dts += INT64_C(1000000) * par->frame_size / par->sample_rate;
    } else if (pkt->duration > 0) {
        s->next_dts += near_us(pkt->duration, tb);
    } else if (par->codec_type == AVMEDIA_TYPE_VIDEO && st->avg_frame_rate.num > 0) {
        s->next_dts += av_rescale(1000000, st->avg_frame_rate.den, st->avg_frame_rate.num);
    }
    if ((fmt->iformat->flags & AVFMT_NOTIMESTAMPS) != 0) {
        pkt->pts = pkt->dts = AV_NOPTS_VALUE; // the demuxer made them up; the decoder counts better
    }
    return 0;
}

static int64_t picture_lasts(const tc_source_t *c, const tc_stream_t *s, AVFrame *f) {
    int counted = (c->r->fmt->iformat->flags & AVFMT_NOTIMESTAMPS) != 0;
    int64_t said = *frame_ticks(f), step = s->last_pts == AV_NOPTS_VALUE ? -1 : av_sat_sub64(f->pts, s->last_pts), coded = 0;
    if (said > 0 && !counted && !(said == 1 && step > 2)) { // 1 is what FFmpeg says when it does not know
        return said;
    }
    AVRational fps = s->ctx->framerate;
    if (fps.num > 0 && fps.den > 0) {
        coded = av_rescale_q(f->repeat_pict + 2, (AVRational){fps.den, 2 * fps.num}, f->time_base);
    }
    if (coded > 0 && counted) {
        return coded;
    }
    if (step > 0 || said > 0 || coded > 0) {
        return step > 0 ? step : said > 0 ? said : coded;
    }
    fps = s->st->avg_frame_rate;
    int64_t usual = fps.num > 0 && fps.den > 0 ? av_rescale_q(1, av_inv_q(fps), f->time_base) : 0;
    return usual > 0 ? usual : FFMAX(s->lasts, 1);
}

static int take_picture(const tc_source_t *c, tc_stream_t *s, AVFrame *f) {
    f->pts = f->best_effort_timestamp;
    f->time_base = s->ctx->pkt_timebase;
    if (f->pts == AV_NOPTS_VALUE) {
        f->pts = s->last_pts == AV_NOPTS_VALUE ? 0 : av_sat_add64(s->last_pts, s->lasts);
    }
    s->lasts = picture_lasts(c, s, f);
    s->last_pts = f->pts;
    s->tick = f->time_base;
    if (s->st->sample_aspect_ratio.num != 0) {
        f->sample_aspect_ratio = s->st->sample_aspect_ratio;
    }
    return av_frame_apply_cropping(f, AV_FRAME_CROP_UNALIGNED); // the filters take any address
}

// Sound counts in samples from here on. Containers with coarse times (Matroska: milliseconds) would have it jump to and
// fro, so what lies that near follows on without a gap.
static void take_sound(tc_stream_t *s, AVFrame *f) {
    if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) { // PCM often says only how many; most filters want to know which
        av_channel_layout_default(&f->ch_layout, f->ch_layout.nb_channels);
    }
    f->time_base = s->ctx->pkt_timebase;
    if (f->sample_rate != s->rate) {
        int64_t before = s->tick.den, after = f->sample_rate, common = av_gcd(before, after);
        AVRational tick = before / common >= INT_MAX / after ? (AVRational){1, 28224000}
                                                             : (AVRational){1, (int)(before / common * after)};
        if (f->time_base.num == 1 && f->time_base.den > tick.den && f->time_base.den % tick.den == 0) {
            tick = f->time_base;
        }
        s->last_pts = s->last_pts == AV_NOPTS_VALUE ? s->last_pts : av_rescale_q(s->last_pts, s->tick, tick);
        s->lasts = av_rescale_q(s->lasts, s->tick, tick);
        s->tick = tick;
        s->rate = f->sample_rate;
    }
    int64_t next = s->last_pts == AV_NOPTS_VALUE ? 0 : av_sat_add64(s->last_pts, s->lasts);
    if (f->pts == AV_NOPTS_VALUE) {
        f->pts = next;
        f->time_base = s->tick;
    } else if (s->last_pts != AV_NOPTS_VALUE && f->pts > av_rescale_q_rnd(next, s->tick, f->time_base, AV_ROUND_UP)) {
        s->resample = AV_NOPTS_VALUE; // a real gap
    }
    AVRational sample = {1, f->sample_rate};
    f->pts = av_rescale_delta(f->time_base, f->pts, s->tick, f->nb_samples, &s->resample, s->tick);
    s->last_pts = f->pts;
    s->lasts = av_rescale_q(f->nb_samples, sample, s->tick);
    f->pts = av_rescale_q(f->pts, s->tick, sample);
    f->time_base = sample;
    *frame_ticks(f) = f->nb_samples;
}

// Keeps the packet for its stream.
static int32_t keep_packet(int64_t *all, packets_t *q, AVPacket *pkt, int64_t most) {
    int64_t bytes = (int64_t)pkt->size + COPY_HELD_EACH;
    if (*all + bytes > most) {
        return PION_FFMPEG_E_LIMIT;
    }
    if (q->n == q->cap) {
        int cap = q->cap == 0 ? 16 : q->cap * 2;
        AVPacket **at = realloc(q->at, (size_t)cap * sizeof(*at));
        if (at == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        q->at = at;
        q->cap = cap;
    }
    AVPacket *own = av_packet_alloc();
    if (own == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    av_packet_move_ref(own, pkt);
    q->at[q->n++] = own;
    *all += bytes;
    return 0;
}

static AVPacket *next_kept(transcode_t *t, tc_stream_t *s) {
    if (s->taken == s->packets.n) {
        return NULL;
    }
    AVPacket *pkt = s->packets.at[s->taken++];
    t->held_bytes -= (int64_t)pkt->size + COPY_HELD_EACH;
    if (s->taken == s->packets.n) {
        s->taken = s->packets.n = 0;
    } else if (s->taken >= 1024) {
        s->packets.n -= s->taken;
        memmove(s->packets.at, s->packets.at + s->taken, (size_t)s->packets.n * sizeof(*s->packets.at));
        s->taken = 0;
    }
    return pkt;
}

static tc_stream_t *stream_at(transcode_t *t, int source, int index) {
    for (int i = 0; i < t->n_streams; i++) {
        if (t->streams[i].source == source && t->streams[i].st->index == index) {
            return &t->streams[i];
        }
    }
    return NULL;
}

static int still_wanted(transcode_t *t, const tc_stream_t *s) {
    pion_ffmpeg_lock(&t->lock);
    int wanted = !s->over;
    pion_ffmpeg_unlock(&t->lock);
    return wanted;
}

// Whether a decoder says of a packet that it is of no use, by whatever number: old ones answer -1.
static int is_damage(int rc) { return rc < 0 && rc != AVERROR(EAGAIN) && rc != AVERROR(ENOMEM) && rc != AVERROR_EOF && rc != AVERROR_EXIT; }

static int send_one(const tc_source_t *c, tc_stream_t *s, const AVPacket *pkt) {
    if (pkt != NULL && pkt->size == 0) {
        return 0; // for a decoder that would be the end
    }
    int rc = avcodec_send_packet(s->ctx, pkt);
    s->hurt = is_damage(rc);
    if (s->hurt && pkt != NULL && c->start_us > 0 && pkt->pts != AV_NOPTS_VALUE && pkt->pts < 0) {
        return 0; // before the clip begins
    }
    return rc == AVERROR_EOF ? 0 : rc;
}

// Brings the stream one frame on, into `f`. 1 = there is one, 0 = that was the end.
static int decode_one(transcode_t *t, tc_stream_t *s, AVFrame *f) {
    tc_source_t *c = &t->sources[s->source];
    while (!tc_is_over(t)) {
        int rc = avcodec_receive_frame(s->ctx, f);
        if (rc >= 0) {
            if (s->ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
                rc = take_picture(c, s, f);
            } else {
                take_sound(s, f);
            }
            f->opaque = (void *)(intptr_t)s->ctx->bits_per_raw_sample;
            return rc < 0 ? rc : 1;
        }
        if (rc != AVERROR(EAGAIN)) {
            s->hurt = is_damage(rc);
            return rc == AVERROR_EOF ? 0 : rc;
        }
        AVPacket *kept = next_kept(t, s);
        if (kept != NULL) {
            rc = send_one(c, s, kept);
            av_packet_free(&kept);
        } else if (c->over) {
            rc = s->flushed ? AVERROR_EOF : send_one(c, s, NULL);
            s->flushed = 1;
        } else {
            rc = next_packet(c->r, t->pkt);
            if (rc == AVERROR_EOF) {
                c->over = 1;
                continue;
            }
            tc_stream_t *to = rc < 0 ? NULL : stream_at(t, s->source, t->pkt->stream_index);
            if (to != NULL && still_wanted(t, to)) {
                rc = fix_times(c, to, t->pkt);
                rc = rc < 0 ? rc : to == s ? send_one(c, s, t->pkt) : keep_packet(&t->held_bytes, &to->packets, t->pkt, TC_HELD);
            }
            av_packet_unref(t->pkt);
        }
        if (rc < 0) {
            return rc == AVERROR_EOF ? 0 : rc;
        }
    }
    return AVERROR_EXIT;
}

// Under the lock: what to go on with, or NULL.
static tc_stream_t *next_stream(transcode_t *t) {
    if (t->wanted >= 0 && tc_room(&t->streams[t->wanted])) {
        return &t->streams[t->wanted];
    }
    tc_stream_t *best = NULL;
    for (int i = 0; i < t->n_streams; i++) {
        tc_stream_t *s = &t->streams[i];
        int ready = s->taken < s->packets.n || t->held_bytes < TC_AHEAD;
        if (s->asked > 1 && ready && tc_room(s) && (best == NULL || s->n < best->n)) {
            best = s;
        }
    }
    return best;
}

static void read_thread(transcode_t *t) {
    pion_ffmpeg_lock(&t->lock);
    while (!tc_is_over(t) && t->lost == 0) {
        tc_stream_t *s = next_stream(t);
        if (s == NULL) {
            pion_ffmpeg_cond_wait(&t->cond, &t->lock);
            continue;
        }
        pion_ffmpeg_unlock(&t->lock);
        AVFrame *f = av_frame_alloc();
        s->hurt = 0;
        int rc = f == NULL ? PION_FFMPEG_E_NOMEM : decode_one(t, s, f);
        s->whole |= rc > 0;
        if (rc == 0 && s->broken != 0 && !s->whole) { // there was something, and nothing of it could be read
            rc = s->broken;
            s->hurt = 0;
        }
        pion_ffmpeg_lock(&t->lock);
        if (rc < 0 && s->hurt) {
            // A recording often begins between two keyframes: what comes before the first whole picture is no damage.
            t->damage |= s->whole && !s->over;
            s->broken = s->broken != 0 ? s->broken : rc;
        } else if (rc > 0 && !s->over) {
            s->frames[(s->first + s->n++) % TC_BLOCKS] = f;
            f = NULL;
        } else if (rc == 0) {
            s->ended = 1;
            s->end_pts = s->last_pts == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : av_sat_add64(s->last_pts, s->lasts);
            s->end_tick = s->tick;
        } else if (rc < 0 && !s->over) {
            t->lost = status_of(rc);
        } else if (rc < 0) { // it broke where nobody looks any more
            s->ended = 1;
        }
        pion_ffmpeg_cond_broadcast(&t->cond);
        av_frame_free(&f);
    }
    pion_ffmpeg_unlock(&t->lock);
}

// ---------------------------------------------------------------------------------------------
// Filtering: another thread
// ---------------------------------------------------------------------------------------------

// Waits for the next frame of stream `i`: 1 with `*f`, 0 at its end.
static int32_t wait_frame(transcode_t *t, int i, AVFrame **f) {
    tc_stream_t *s = &t->streams[i];
    int32_t st = 1;
    pion_ffmpeg_lock(&t->lock);
    s->asked++;
    while (s->n == 0 && !s->ended && t->lost == 0 && !tc_is_over(t)) {
        if (t->wanted != i) {
            t->wanted = i;
            pion_ffmpeg_cond_broadcast(&t->cond);
        }
        pion_ffmpeg_cond_wait(&t->cond, &t->lock);
    }
    t->wanted = -1;
    if (tc_is_over(t)) {
        st = AVERROR_EXIT;
    } else if (s->n > 0) {
        *f = s->frames[s->first];
        s->first = (s->first + 1) % TC_BLOCKS;
        s->n--;
        pion_ffmpeg_cond_broadcast(&t->cond); // there is room
    } else {
        st = s->ended ? 0 : t->lost;
    }
    pion_ffmpeg_unlock(&t->lock);
    return st;
}

// Hands a frame on to whoever encodes; takes it. Waits while there are enough.
static int32_t tc_hand_over(transcode_t *t, tc_lane_t *to, AVFrame *f, int kind, int bits) {
    int picture = f != NULL && to->type == AVMEDIA_TYPE_VIDEO;
    pion_ffmpeg_lock(&t->lock);
    while (!tc_is_over(t) && (t->n == TC_BLOCKS || (picture && t->pictures == TC_PICTURES))) {
        pion_ffmpeg_cond_wait(&t->cond, &t->lock);
    }
    int over = tc_is_over(t);
    if (!over) {
        t->items[(t->first + t->n++) % TC_BLOCKS] = (tc_item_t){f, to, kind, bits};
        t->pictures += picture;
        if (t->n == 1) {
            pion_ffmpeg_cond_broadcast(&t->cond);
        }
    }
    pion_ffmpeg_unlock(&t->lock);
    if (over) {
        av_frame_free(&f);
    }
    return over ? AVERROR_EXIT : 0;
}

static int put_filter(AVFilterGraph *g, const char *name, const char *args, AVFilterContext **last, int *pad) {
    const AVFilter *filter = avfilter_get_by_name(name);
    AVFilterContext *ctx = NULL;
    int rc = filter == NULL ? AVERROR_FILTER_NOT_FOUND : avfilter_graph_create_filter(&ctx, filter, NULL, args, NULL, g);
    rc = rc < 0 ? rc : avfilter_link(*last, (unsigned)*pad, ctx, 0);
    *last = rc < 0 ? *last : ctx;
    *pad = rc < 0 ? *pad : 0;
    return rc;
}

// Turns the picture upright, as its matrix says. FFmpeg's `rotate` takes any angle and leaves the corners black.
static int put_turn(AVFilterGraph *g, const int32_t *m, AVFilterContext **last, int *pad) {
    double angle = av_display_rotation_get(m);
    if (isnan(angle)) {
        return 0;
    }
    angle = -angle - 360 * floor(-angle / 360 + 0.9 / 360);
    if (fabs(angle - 90) < 1) {
        return put_filter(g, "transpose", m[3] > 0 ? "cclock_flip" : "clock", last, pad);
    }
    if (fabs(angle - 270) < 1) {
        return put_filter(g, "transpose", m[3] < 0 ? "clock_flip" : "cclock", last, pad);
    }
    if (fabs(angle - 180) < 1) {
        int rc = m[0] < 0 ? put_filter(g, "hflip", NULL, last, pad) : 0;
        return rc >= 0 && m[4] < 0 ? put_filter(g, "vflip", NULL, last, pad) : rc;
    }
    if (fabs(angle) > 1) {
        char args[64];
        snprintf(args, sizeof(args), "%f*PI/180", angle);
        return put_filter(g, "rotate", args, last, pad);
    }
    return m[4] < 0 ? put_filter(g, "vflip", NULL, last, pad) : 0;
}

// From FFmpeg 8 a source tells the filters behind it how a film wants its channels mixed: `aresample` asks only there.
static int put_mix(const tc_end_t *in) {
#if LIBAVFILTER_VERSION_MAJOR >= 11
    if (in->has_mix) {
        AVBufferSrcParameters *p = av_buffersrc_parameters_alloc();
        AVFrameSideData **side = NULL;
        int n = 0, rc = p == NULL ? AVERROR(ENOMEM) : 0;
        if (rc >= 0) {
            AVFrameSideData *own = av_frame_side_data_new(&side, &n, AV_FRAME_DATA_DOWNMIX_INFO, sizeof(in->mix), 0);
            if (own == NULL) {
                rc = AVERROR(ENOMEM);
            } else {
                memcpy(own->data, &in->mix, sizeof(in->mix));
                p->side_data = side;
                p->nb_side_data = n;
                rc = av_buffersrc_parameters_set(in->src, p);
            }
        }
        av_frame_side_data_free(&side, &n);
        av_free(p);
        return rc;
    }
#else
    (void)in;
#endif
    return 0;
}

static int same_mix(const tc_end_t *in, const AVFrame *f) {
#if LIBAVFILTER_VERSION_MAJOR >= 11
    const AVFrameSideData *own = av_frame_get_side_data(f, AV_FRAME_DATA_DOWNMIX_INFO);
    int has = own != NULL && own->size >= sizeof(in->mix);
    return has == in->has_mix && (!has || memcmp(own->data, &in->mix, sizeof(in->mix)) == 0);
#else
    (void)in;
    (void)f;
    return 1;
#endif
}

static int add_source(transcode_t *t, tc_graph_t *g, tc_end_t *in, const AVFilterInOut *to) {
    const tc_stream_t *s = &t->streams[in->stream];
    const tc_source_t *c = &t->sources[s->source];
    const AVFrame *f = in->like;
    int video = s->st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO, pad = 0;
    const AVFilter *filter = avfilter_get_by_name(video ? "buffer" : "abuffer");
    AVBPrint args;
    av_bprint_init(&args, 0, AV_BPRINT_SIZE_UNLIMITED);
    if (video) {
        AVRational sar = f->sample_aspect_ratio.den != 0 ? f->sample_aspect_ratio : (AVRational){0, 1};
        AVRational fps = av_guess_frame_rate(c->r->fmt, s->st, NULL);
        av_bprintf(&args, "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d", f->width, f->height, f->format,
                   f->time_base.num, f->time_base.den, sar.num, sar.den);
#if LIBAVFILTER_VERSION_MAJOR >= 10
        av_bprintf(&args, ":colorspace=%d:range=%d", f->colorspace, f->color_range);
#endif
        if (fps.num != 0 && fps.den != 0) {
            av_bprintf(&args, ":frame_rate=%d/%d", fps.num, fps.den);
        }
    } else {
        av_bprintf(&args, "time_base=1/%d:sample_rate=%d:sample_fmt=%s", f->sample_rate, f->sample_rate,
                   av_get_sample_fmt_name(f->format));
        char layout[256];
        if (f->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC &&
            av_channel_layout_describe(&f->ch_layout, layout, sizeof(layout)) > 0) {
            av_bprintf(&args, ":channel_layout=%s", layout);
        } else {
            av_bprintf(&args, ":channels=%d", f->ch_layout.nb_channels);
        }
    }
    int rc = !av_bprint_is_complete(&args) ? AVERROR(ENOMEM)
             : filter == NULL              ? AVERROR_FILTER_NOT_FOUND
                                           : avfilter_graph_create_filter(&in->src, filter, NULL, args.str, NULL, g->graph);
    av_bprint_finalize(&args, NULL);
    rc = rc < 0 ? rc : put_mix(in);
    AVFilterContext *last = in->src;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 2, 100)
    const uint8_t *edge = video ? stream_data(s->st, AV_PKT_DATA_FRAME_CROPPING, 16) : NULL;
    if (rc >= 0 && edge != NULL) { // the container's, on top of the codec's
        uint32_t top = AV_RL32(edge), bottom = AV_RL32(edge + 4), left = AV_RL32(edge + 8), right = AV_RL32(edge + 12);
        if ((top | bottom | left | right) != 0) {
            char crop[128];
            snprintf(crop, sizeof(crop), "w=iw-%u-%u:h=ih-%u-%u:x=%u:y=%u", left, right, top, bottom, left, top);
            rc = put_filter(g->graph, "crop", crop, &last, &pad);
        }
    }
#endif
    in->turned = video && in->has_matrix;
    if (rc >= 0 && in->turned) {
        rc = put_turn(g->graph, in->matrix, &last, &pad);
    }
    if (rc >= 0 && (c->start_us > 0 || c->end_us != PION_FFMPEG_UNKNOWN)) {
        // They are written as times, not as microseconds.
        const AVFilter *trim = avfilter_get_by_name(video ? "trim" : "atrim");
        AVFilterContext *ctx = trim == NULL ? NULL : avfilter_graph_alloc_filter(g->graph, trim, NULL);
        rc = trim == NULL ? AVERROR_FILTER_NOT_FOUND : ctx == NULL ? AVERROR(ENOMEM) : 0;
        if (rc >= 0 && c->end_us != PION_FFMPEG_UNKNOWN) {
            rc = av_opt_set_int(ctx, "durationi", c->end_us - FFMAX(c->start_us, 0), AV_OPT_SEARCH_CHILDREN);
        }
        if (rc >= 0 && c->start_us > 0) {
            rc = av_opt_set_int(ctx, "starti", 0, AV_OPT_SEARCH_CHILDREN);
        }
        rc = rc < 0 ? rc : avfilter_init_str(ctx, NULL);
        rc = rc < 0 ? rc : avfilter_link(last, (unsigned)pad, ctx, 0);
        last = ctx;
        pad = 0;
    }
    return rc < 0 ? rc : avfilter_link(last, (unsigned)pad, to->filter_ctx, (unsigned)to->pad_idx);
}

#define EACH_OF(type, list, none, b, ...)                                                                              \
    for (const type *p_ = (list); p_ != NULL && *p_ != (none); p_++) {                                                 \
        const type one = *p_;                                                                                          \
        av_bprintf(b, "%s", p_ == (const type *)(list) ? "" : "|");                                                    \
        av_bprintf(b, __VA_ARGS__);                                                                                    \
    }

// What the encoder can take, for `format`.
static void picture_formats(const tc_lane_t *l, AVBPrint *b) {
    const AVCodecContext *c = l->e.ctx;
    const enum AVPixelFormat *formats = SUPPORTED(c, l->codec, AV_CODEC_CONFIG_PIX_FORMAT, pix_fmts);
#if LIBAVCODEC_VERSION_MAJOR < 61
    // It lists formats of the narrow range, which it then refuses.
    static const enum AVPixelFormat full[] = {AV_PIX_FMT_YUVJ420P, AV_PIX_FMT_YUVJ422P, AV_PIX_FMT_YUVJ444P, AV_PIX_FMT_NONE};
    if (strcmp(l->codec->name, "mjpeg") == 0 && c->strict_std_compliance > FF_COMPLIANCE_UNOFFICIAL) {
        formats = full;
    }
#endif
    if (l->format != AV_PIX_FMT_NONE) {
        av_bprintf(b, "pix_fmts=%s", av_get_pix_fmt_name(l->format));
    } else if (formats != NULL) {
        av_bprintf(b, "pix_fmts=");
        EACH_OF(enum AVPixelFormat, formats, AV_PIX_FMT_NONE, b, "%s", av_get_pix_fmt_name(one))
    }
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    const enum AVColorSpace *matrices = supported(c, l->codec, AV_CODEC_CONFIG_COLOR_SPACE);
    const enum AVColorRange *ranges = supported(c, l->codec, AV_CODEC_CONFIG_COLOR_RANGE);
    if (l->matrix != AVCOL_SPC_UNSPECIFIED) {
        av_bprintf(b, "%scolor_spaces=%s", b->len > 0 ? ":" : "", av_color_space_name(l->matrix));
    } else if (matrices != NULL) {
        av_bprintf(b, "%scolor_spaces=", b->len > 0 ? ":" : "");
        EACH_OF(enum AVColorSpace, matrices, AVCOL_SPC_UNSPECIFIED, b, "%s", av_color_space_name(one))
    }
    if (l->range != AVCOL_RANGE_UNSPECIFIED) {
        av_bprintf(b, "%scolor_ranges=%s", b->len > 0 ? ":" : "", av_color_range_name(l->range));
    } else if (ranges != NULL) {
        av_bprintf(b, "%scolor_ranges=", b->len > 0 ? ":" : "");
        EACH_OF(enum AVColorRange, ranges, AVCOL_RANGE_UNSPECIFIED, b, "%s", av_color_range_name(one))
    }
#endif
}

static void sound_formats(const tc_lane_t *l, AVBPrint *b) {
    const AVCodecContext *c = l->e.ctx;
    const enum AVSampleFormat *formats = SUPPORTED(c, l->codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, sample_fmts);
    const int *rates = SUPPORTED(c, l->codec, AV_CODEC_CONFIG_SAMPLE_RATE, supported_samplerates);
    const AVChannelLayout *layouts = SUPPORTED(c, l->codec, AV_CODEC_CONFIG_CHANNEL_LAYOUT, ch_layouts);
    char name[256];
    if (l->format != AV_SAMPLE_FMT_NONE) {
        av_bprintf(b, "sample_fmts=%s", av_get_sample_fmt_name(l->format));
    } else if (formats != NULL) {
        av_bprintf(b, "sample_fmts=");
        EACH_OF(enum AVSampleFormat, formats, AV_SAMPLE_FMT_NONE, b, "%s", av_get_sample_fmt_name(one))
    }
    if (l->rate > 0) {
        av_bprintf(b, "%ssample_rates=%d", b->len > 0 ? ":" : "", l->rate);
    } else if (rates != NULL) {
        av_bprintf(b, "%ssample_rates=", b->len > 0 ? ":" : "");
        EACH_OF(int, rates, 0, b, "%d", one)
    }
    if (l->layout.nb_channels > 0) {
        if (av_channel_layout_describe(&l->layout, name, sizeof(name)) > 0) {
            av_bprintf(b, "%schannel_layouts=%s", b->len > 0 ? ":" : "", name);
        }
    } else if (layouts != NULL && layouts->nb_channels > 0) {
        av_bprintf(b, "%schannel_layouts=", b->len > 0 ? ":" : "");
        for (const AVChannelLayout *p = layouts; p->nb_channels > 0; p++) {
            if (av_channel_layout_describe(p, name, sizeof(name)) > 0) {
                av_bprintf(b, "%s%s", p == layouts ? "" : "|", name);
            }
        }
    }
}

// The best 256 colours of each picture, as `open_palette` finds them.
static int put_palette(AVFilterGraph *g, AVFilterContext **last, int *pad) {
    AVFilterContext *split = NULL, *gen = NULL, *use = NULL;
    int rc = put_filter(g, "format", "pix_fmts=rgba", last, pad);
    rc = rc < 0 ? rc : put_filter(g, "split", NULL, last, pad);
    split = *last;
    rc = rc < 0 ? rc : put_filter(g, "palettegen", "stats_mode=single", last, pad);
    gen = *last;
    rc = rc < 0 ? rc : avfilter_graph_create_filter(&use, avfilter_get_by_name("paletteuse"), NULL, "new=1", NULL, g);
    rc = rc < 0 ? rc : avfilter_link(split, 1, use, 0);
    rc = rc < 0 ? rc : avfilter_link(gen, 0, use, 1);
    *last = rc < 0 ? *last : use;
    *pad = 0;
    return rc;
}

static int has_filter(const AVFilterGraph *g, const char *name) {
    for (unsigned i = 0; i < g->nb_filters; i++) {
        if (strcmp(g->filters[i]->filter->name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int add_sink(tc_graph_t *g, int i, const AVFilterInOut *from) {
    tc_lane_t *l = g->outs[i];
    int video = l->type == AVMEDIA_TYPE_VIDEO, pad = from->pad_idx;
    AVFilterContext *last = from->filter_ctx;
    AVBPrint args;
    int rc = 0;
    if (video && (l->width > 0 || l->height > 0)) {
        char size[96];
        // A side that is not given goes with the other one, even as most encoders need it.
        snprintf(size, sizeof(size), "%d:%d:flags=bicubic", l->width > 0 ? l->width : -2, l->height > 0 ? l->height : -2);
        rc = put_filter(g->graph, "scale", size, &last, &pad);
    }
    if (rc >= 0 && l->palette && !has_filter(g->graph, "paletteuse")) {
        rc = put_palette(g->graph, &last, &pad);
    }
    av_bprint_init(&args, 0, AV_BPRINT_SIZE_UNLIMITED);
    if (video) {
        picture_formats(l, &args);
    } else {
        sound_formats(l, &args);
    }
    rc = rc >= 0 && !av_bprint_is_complete(&args) ? AVERROR(ENOMEM) : rc;
    if (rc >= 0 && args.len > 0) {
        rc = put_filter(g->graph, video ? "format" : "aformat", args.str, &last, &pad);
    }
    av_bprint_finalize(&args, NULL);
    rc = rc < 0 ? rc : put_filter(g->graph, video ? "buffersink" : "abuffersink", NULL, &last, &pad);
    g->sinks[i] = last;
    return rc;
}

// Remembers what `f` is like, the frame that a graph is built for.
static int learn_frame(const transcode_t *t, tc_end_t *in, const AVFrame *f) {
    av_frame_unref(in->like);
    in->like->format = f->format;
    in->like->width = f->width;
    in->like->height = f->height;
    in->like->time_base = f->time_base;
    in->like->sample_aspect_ratio = f->sample_aspect_ratio;
    in->like->colorspace = f->colorspace;
    in->like->color_range = f->color_range;
    in->like->sample_rate = f->sample_rate;
    in->known = 1;
    const AVFrameSideData *own = av_frame_get_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
    in->has_matrix = own != NULL && own->size >= sizeof(in->matrix);
    if (in->has_matrix) {
        memcpy(in->matrix, own->data, sizeof(in->matrix));
    } else if (f->width > 0) {
        in->has_matrix = stream_matrix(t->streams[in->stream].st, in->matrix); // before 6.1 only the container has it
    }
    const AVFrameSideData *mix = av_frame_get_side_data(f, AV_FRAME_DATA_DOWNMIX_INFO);
    in->has_mix = mix != NULL && mix->size >= sizeof(in->mix);
    if (in->has_mix) {
        memcpy(&in->mix, mix->data, sizeof(in->mix));
    }
    return av_channel_layout_copy(&in->like->ch_layout, &f->ch_layout);
}

static int is_like(const tc_end_t *in, const AVFrame *f) {
    const AVFrame *l = in->like;
    if (l->format != f->format) {
        return 0;
    }
    if (f->width == 0) {
        return l->sample_rate == f->sample_rate && av_channel_layout_compare(&l->ch_layout, &f->ch_layout) == 0 &&
               same_mix(in, f);
    }
    const AVFrameSideData *own = av_frame_get_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
    return l->width == f->width && l->height == f->height && l->colorspace == f->colorspace &&
           l->color_range == f->color_range &&
           (own == NULL || own->size < sizeof(in->matrix) || (in->has_matrix && memcmp(own->data, in->matrix, sizeof(in->matrix)) == 0));
}

static int give_source(tc_end_t *in, AVFrame *f) {
    if (in->turned) {
        av_frame_remove_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
    }
    in->bits = (int)(intptr_t)f->opaque;
    f->opaque = NULL;
    f->pts = av_rescale_q(f->pts, f->time_base, in->like->time_base);
    *frame_ticks(f) = av_rescale_q(*frame_ticks(f), f->time_base, in->like->time_base);
    f->time_base = in->like->time_base;
    return av_buffersrc_add_frame_flags(in->src, f, AV_BUFFERSRC_FLAG_PUSH);
}

static void fix_lane(tc_lane_t *l, AVFilterContext *sink) {
    l->format = av_buffersink_get_format(sink);
    if (l->type == AVMEDIA_TYPE_VIDEO) {
        l->width = av_buffersink_get_w(sink);
        l->height = av_buffersink_get_h(sink);
#if LIBAVFILTER_VERSION_MAJOR >= 10
        l->matrix = av_buffersink_get_colorspace(sink);
        l->range = av_buffersink_get_color_range(sink);
#endif
    } else {
        l->rate = av_buffersink_get_sample_rate(sink);
        av_channel_layout_uninit(&l->layout);
        av_buffersink_get_ch_layout(sink, &l->layout);
    }
    if (!l->timed) { // only if no frame ever comes
        AVRational fps = av_buffersink_get_frame_rate(sink);
        l->fps = l->fps.num > 0 || fps.num <= 0 || fps.den <= 0 ? l->fps : fps;
        l->tick = l->type == AVMEDIA_TYPE_AUDIO ? (AVRational){1, l->rate}
                  : l->fps.num > 0              ? av_inv_q(l->fps)
                                                : av_buffersink_get_time_base(sink);
    }
    l->fixed = 1;
}

// Builds the graph for the frames its inputs have now, and gives it those.
static int32_t build_graph(transcode_t *t, tc_graph_t *g) {
    AVFilterInOut *ins = NULL, *outs = NULL;
    avfilter_graph_free(&g->graph);
    g->graph = avfilter_graph_alloc();
    if (g->graph == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    g->graph->nb_threads = g->threads;
    if (g->simple && (g->graph->scale_sws_opts = av_strdup("flags=bicubic")) == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int32_t st = parse_graph(g->graph, g->text, &t->files, &ins, &outs);
    int i = 0, rc = 0;
    for (const AVFilterInOut *one = ins; st == 0 && rc >= 0 && one != NULL; one = one->next) {
        rc = add_source(t, g, &g->ins[i++], one);
    }
    i = 0;
    for (const AVFilterInOut *one = outs; st == 0 && rc >= 0 && one != NULL; one = one->next) {
        rc = add_sink(g, i++, one);
    }
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    st = st != 0 ? st : rc < 0 ? status_of(rc) : configure_graph(g->graph);
    if (st != 0) {
        return st;
    }
    g->plain = 1;
    for (unsigned k = 0; k < g->graph->nb_filters; k++) {
        const AVFilterContext *f = g->graph->filters[k];
        int source = strcmp(f->filter->name, "buffer") == 0 || strcmp(f->filter->name, "abuffer") == 0;
        g->plain &= source || f->nb_outputs == 0 || (f->filter->flags & AVFILTER_FLAG_METADATA_ONLY) != 0;
    }
    for (i = 0; i < g->n_outs; i++) {
        fix_lane(g->outs[i], g->sinks[i]);
    }
    for (i = 0; i < g->n_ins && rc >= 0; i++) {
        tc_end_t *in = &g->ins[i];
        rc = in->held != NULL ? give_source(in, in->held) : 0;
        av_frame_free(&in->held);
        if (rc >= 0 && in->ended) {
            rc = av_buffersrc_add_frame(in->src, NULL);
        }
        rc = rc == AVERROR_EOF ? 0 : rc;
    }
    return rc < 0 ? status_of(rc) : 0;
}

// The rate of the pictures and the clock their times count in, once the first one is there.
static void take_rate(tc_lane_t *l, const AVFilterContext *sink, const AVFrame *f) {
    l->timed = 1;
    if (l->type == AVMEDIA_TYPE_AUDIO) {
        l->tick = (AVRational){1, f->sample_rate};
        return;
    }
    AVRational fps = l->fps;
    if (l->number == 0 && fps.num <= 0) {
        fps = av_buffersink_get_frame_rate(sink);
        fps = fps.num > 0 && fps.den > 0 ? fps : (AVRational){0, 1};
    }
    if (l->sync >= SYNC_CONSTANT && fps.num == 0) {
        fps = (AVRational){25, 1};
    }
    if (fps.num > 0) {
        const AVRational *list = SUPPORTED(l->e.ctx, l->codec, AV_CODEC_CONFIG_FRAME_RATE, supported_framerates);
        fps = list != NULL ? list[av_find_nearest_q_idx(fps, list)] : fps;
        if (l->codec->id == AV_CODEC_ID_MPEG4) {
            av_reduce(&fps.num, &fps.den, fps.num, fps.den, 65535); // it has no more room for one
        }
    }
    l->fps = fps;
    l->tick = fps.num > 0 && !l->variable ? av_inv_q(fps) : f->time_base;
    if (l->codec->id == AV_CODEC_ID_MPEG4 && l->tick.den > 65535) { // clips of different rates have no other than 1/1000000
        l->tick = (AVRational){1, 60000};
    }
}

static int64_t middle(const int64_t *v) {
    return FFMAX(FFMIN(v[0], v[1]), FFMIN(FFMAX(v[0], v[1]), v[2]));
}

// Only the counts of very odd times are that large, and they come to no picture.
static double countable(double v) { return av_clipd(v, -(double)FAR_US, (double)FAR_US); }

// Where the picture `f` goes in the clock of the output, and how often: `*again` times the one before it, then itself up
// to `*all`. NULL: the end.
static void sync_picture(tc_lane_t *l, AVFrame *f, int64_t *all, int64_t *again) {
    if (f == NULL) {
        *again = *all = middle(l->again);
    } else {
        AVRational fine = l->tick;
        int more = av_clip(29 - av_log2((unsigned)l->tick.den), 0, 16);
        double lasts = countable((double)*frame_ticks(f) * av_q2d(f->time_base) / av_q2d(l->tick));
        fine.den <<= more;
        double at = countable((double)av_rescale_q(f->pts, f->time_base, fine) / (1 << more));
        if (at != (double)llrint(at)) {
            at += FFSIGN(at) * 1.0 / (1 << 17); // never just between two
        }
        f->pts = av_rescale_q(f->pts, f->time_base, l->tick);
        f->time_base = l->tick;
        double late = at - (double)l->next_pts, until = late + lasts;
        *again = 0;
        *all = 1;
        if (late < 0 && until > 0 && l->sync != SYNC_EACH) {
            at = (double)l->next_pts; // it began while the last one was shown
            lasts += late;
            late = 0;
        }
        if (l->sync == SYNC_CONSTANT_LATE && l->number == 0 && late >= 0.5) {
            until = lasts;
            late = 0;
            l->next_pts = llrint(at);
        }
        if (l->sync >= SYNC_CONSTANT) {
            if (until < -1.1) {
                *all = 0;
            } else if (until > 1.1) {
                *all = llrintf((float)until);
                *again = late > 1.1 ? llrintf((float)(late - 0.6)) : 0;
            }
            *frame_ticks(f) = 1;
        } else {
            if (l->sync == SYNC_VARIABLE && until <= -0.6) {
                *all = 0;
            } else if (l->sync == SYNC_EACH || until > 0.6) {
                l->next_pts = llrint(at);
            }
            *frame_ticks(f) = llrint(lasts);
        }
    }
    memmove(l->again + 1, l->again, 2 * sizeof(l->again[0]));
    l->again[0] = *again;
    if (*all > TC_MAX_DUPS) {
        *all = 0;
        return;
    }
    l->dropped = f != NULL && *all == *again;
}

// One frame out of the graph (NULL: its end) on its way to the encoder. Leaves `f` empty.
static int32_t pass_frame(transcode_t *t, tc_graph_t *g, tc_lane_t *l, AVFrame *f) {
    int bits = g->plain && g->n_ins > 0 ? g->ins[0].bits : 0;
    int32_t st = 0;
    if (l->type == AVMEDIA_TYPE_AUDIO && f != NULL) {
        AVRational sample = {1, f->sample_rate};
        f->pts = f->pts == AV_NOPTS_VALUE ? l->next_pts : av_rescale_q(f->pts, f->time_base, l->tick);
        f->time_base = l->tick;
        *frame_ticks(f) = av_rescale_q(f->nb_samples, sample, l->tick);
        l->next_pts = av_sat_add64(f->pts, *frame_ticks(f));
        AVFrame *own = av_frame_alloc();
        if (own == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        av_frame_move_ref(own, f);
        l->came = 1;
        return tc_hand_over(t, l, own, TC_FRAME, bits);
    }
    if (l->type == AVMEDIA_TYPE_VIDEO && (f != NULL || l->came)) {
        int64_t all = 0, again = 0;
        if (f != NULL && f->pts == AV_NOPTS_VALUE) {
            f->pts = av_rescale_q(l->next_pts, l->tick, f->time_base);
        }
        sync_picture(l, f, &all, &again);
        for (int64_t i = 0; i < all && st == 0; i++) {
            const AVFrame *from = i < again && l->last->buf[0] != NULL ? l->last : f;
            if (from == NULL) {
                break;
            }
            AVFrame *own = av_frame_clone(from);
            if (own == NULL) {
                return PION_FFMPEG_E_NOMEM;
            }
            own->pts = l->next_pts++;
            l->number++;
            l->came = 1;
            st = tc_hand_over(t, l, own, TC_FRAME, bits);
        }
    }
    if (f != NULL) {
        av_frame_unref(l->last);
        av_frame_move_ref(l->last, f);
        return st;
    }
    if (st == 0 && !l->came) { // the encoder still has to know what there would have been
        AVFrame *shape = av_frame_alloc();
        if (shape == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        shape->format = l->format;
        shape->time_base = l->tick;
        shape->width = l->type == AVMEDIA_TYPE_VIDEO ? l->width : 0;
        shape->height = l->type == AVMEDIA_TYPE_VIDEO ? l->height : 0;
        shape->sample_rate = l->rate;
        int rc = l->type == AVMEDIA_TYPE_AUDIO ? av_channel_layout_copy(&shape->ch_layout, &l->layout) : 0;
        if (rc < 0) {
            av_frame_free(&shape);
            return PION_FFMPEG_E_NOMEM;
        }
        st = tc_hand_over(t, l, shape, TC_SHAPE, 0);
    }
    l->ended = 1;
    av_frame_unref(l->last);
    return st == 0 ? tc_hand_over(t, l, NULL, TC_END, 0) : st;
}

// Takes all that lies in the sinks.
static int32_t empty_sinks(transcode_t *t, tc_graph_t *g, AVFrame *f) {
    int left = 0;
    for (int i = 0; i < g->n_outs; i++) {
        tc_lane_t *l = g->outs[i];
        while (!l->ended) {
            int rc = av_buffersink_get_frame_flags(g->sinks[i], f, AV_BUFFERSINK_FLAG_NO_REQUEST);
            if (rc == AVERROR(EAGAIN)) {
                break;
            }
            if (rc < 0 && rc != AVERROR_EOF) {
                return status_of(rc);
            }
            if (rc >= 0) {
                f->time_base = av_buffersink_get_time_base(g->sinks[i]);
                if (!l->timed) {
                    take_rate(l, g->sinks[i], f);
                }
                AVRational fps = l->type == AVMEDIA_TYPE_VIDEO ? av_buffersink_get_frame_rate(g->sinks[i]) : (AVRational){0, 1};
                if (*frame_ticks(f) == 0 && fps.num > 0 && fps.den > 0) {
                    *frame_ticks(f) = av_rescale_q(1, av_inv_q(fps), f->time_base);
                }
                *frame_ticks(f) = av_clip64(*frame_ticks(f), -FAR_US, FAR_US);
                if (f->pts != AV_NOPTS_VALUE && (is_far(f->pts) || is_far(near_us(f->pts, f->time_base)))) {
                    av_frame_unref(f);
                    return PION_FFMPEG_E_BAD_GRAPH; // what is read is nearer, so a filter made that
                }
            }
            int32_t st = pass_frame(t, g, l, rc < 0 ? NULL : f);
            av_frame_unref(f);
            if (st != 0) {
                return st;
            }
        }
        left += !l->ended;
    }
    if (left == 0) {
        g->over = 1;
    }
    return 0;
}

// Nothing more goes into this end.
static void leave_stream(transcode_t *t, tc_end_t *in) {
    tc_stream_t *s = &t->streams[in->stream];
    if (!in->ended) {
        in->ended = 1;
        if (--s->users == 0) {
            pion_ffmpeg_lock(&t->lock);
            s->over = 1;
            for (; s->n > 0; s->n--, s->first = (s->first + 1) % TC_BLOCKS) {
                av_frame_free(&s->frames[s->first]);
            }
            pion_ffmpeg_unlock(&t->lock);
        }
    }
}

static int all_known(const tc_graph_t *g) {
    for (int i = 0; i < g->n_ins; i++) {
        if (!g->ins[i].known) {
            return 0;
        }
    }
    return 1;
}

// Gives the frame, or the end of its stream (NULL), to one end of a graph.
static int32_t feed_end(transcode_t *t, tc_graph_t *g, tc_end_t *in, const AVFrame *from, AVFrame *spare) {
    const tc_stream_t *s = &t->streams[in->stream];
    int rc = 0;
    g->waits = 0;
    if (from == NULL) {
        leave_stream(t, in);
        if (g->graph != NULL) {
            int64_t end = s->end_pts == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : av_rescale_q(s->end_pts, s->end_tick, in->like->time_base);
            rc = av_buffersrc_close(in->src, end, AV_BUFFERSRC_FLAG_PUSH);
        } else if (!in->known) { // nothing ever came: what the container says has to do
            const AVCodecParameters *par = s->st->codecpar;
            spare->format = par->format;
            spare->width = par->width;
            spare->height = par->height;
            spare->sample_aspect_ratio = s->st->sample_aspect_ratio;
            spare->colorspace = par->color_space;
            spare->color_range = par->color_range;
            spare->sample_rate = par->sample_rate;
            spare->time_base = par->codec_type == AVMEDIA_TYPE_AUDIO ? (AVRational){1, FFMAX(par->sample_rate, 1)} : s->st->time_base;
            rc = av_channel_layout_copy(&spare->ch_layout, &par->ch_layout);
            rc = rc < 0 ? rc : par->format < 0 || (par->width <= 0 && par->sample_rate <= 0) ? AVERROR_INVALIDDATA : learn_frame(t, in, spare);
            av_frame_unref(spare);
            return rc < 0 ? status_of(rc) : all_known(g) ? build_graph(t, g) : 0;
        }
        return rc < 0 && rc != AVERROR_EOF ? status_of(rc) : 0;
    }
    AVFrame *f = av_frame_clone(from);
    if (f == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int changed = !in->known || !is_like(in, f);
    if (changed && g->graph != NULL) { // what went in before comes out first
        int32_t st = 0;
        while (st == 0 && !g->over && (rc = avfilter_graph_request_oldest(g->graph)) >= 0 && !g->endless) {
            st = empty_sinks(t, g, spare);
        }
        if (st != 0 || g->over) {
            av_frame_free(&f);
            return st;
        }
    }
    rc = changed ? learn_frame(t, in, f) : 0;
    if (rc >= 0 && (changed || g->graph == NULL)) {
        if (in->held != NULL) { // `filter_round` sees to it that there is never a second one
            av_frame_free(&f);
            return PION_FFMPEG_E_LIMIT;
        }
        in->held = f;
        return all_known(g) ? build_graph(t, g) : 0;
    }
    rc = rc < 0 ? rc : give_source(in, f);
    av_frame_free(&f);
    if (rc == AVERROR_EOF) { // a `trim` that has all it wants
        leave_stream(t, in);
        rc = 0;
    }
    return rc < 0 ? status_of(rc) : 0;
}

// The next frame of a stream, for every end that takes from it.
static int32_t pull(transcode_t *t, int stream, AVFrame *spare) {
    AVFrame *f = NULL;
    int32_t st = wait_frame(t, stream, &f);
    if (st < 0) {
        return st;
    }
    st = 0;
    for (int i = 0; i < t->n_graphs && st == 0; i++) {
        tc_graph_t *g = &t->graphs[i];
        for (int k = 0; k < g->n_ins && st == 0; k++) {
            if (g->ins[k].stream == stream && !g->ins[k].ended && !g->over) {
                st = feed_end(t, g, &g->ins[k], f, spare);
            }
        }
    }
    av_frame_free(&f);
    return st;
}

// The end of a graph that it waits for most, or -1.
static int neediest(const tc_graph_t *g) {
    int best = -1;
    unsigned most = 0;
    for (int i = 0; i < g->n_ins; i++) {
        const tc_end_t *in = &g->ins[i];
        if (in->ended) {
            continue;
        }
        if (g->graph == NULL) {
            if (!in->known) {
                return i;
            }
            continue;
        }
        unsigned asked = av_buffersrc_get_nb_failed_requests(in->src);
        if (best < 0 || asked > most) {
            best = i;
            most = asked;
        }
    }
    return best;
}

// How far a graph is.
static int64_t graph_us(const tc_graph_t *g) {
    int64_t least = FAR_US;
    for (int i = 0; i < g->n_outs; i++) {
        const tc_lane_t *l = g->outs[i];
        if (!l->ended) {
            least = FFMIN(least, l->timed ? near_us(l->next_pts, l->tick) : 0);
        }
    }
    return least;
}

// One round: every graph goes as far as it can with what it has; then the one that is behind the others gets more. First of
// all come those that are not built yet: each of their ends needs one frame for that, and whatever else is read meanwhile
// would pile up at the ends that have theirs. 1 = go on, 0 = all are done.
static int32_t filter_round(transcode_t *t, AVFrame *f) {
    tc_graph_t *next = NULL;
    for (int i = 0; i < t->n_graphs; i++) {
        tc_graph_t *g = &t->graphs[i];
        while (!g->over && !g->waits && !g->endless && g->graph != NULL) {
            int rc = avfilter_graph_request_oldest(g->graph);
            if (rc < 0 && rc != AVERROR(EAGAIN) && rc != AVERROR_EOF) {
                return status_of(rc);
            }
            int32_t st = empty_sinks(t, g, f);
            if (st != 0) {
                return st;
            }
            g->waits = rc == AVERROR(EAGAIN);
            if (rc == AVERROR_EOF && !g->over) {
                return PION_FFMPEG_E_BAD_GRAPH;
            }
        }
        if (g->over) {
            for (int k = 0; k < g->n_ins; k++) {
                leave_stream(t, &g->ins[k]);
            }
        } else if (next == NULL || (g->graph == NULL) > (next->graph == NULL) ||
                   ((g->graph == NULL) == (next->graph == NULL) && graph_us(g) < graph_us(next))) {
            next = g;
        }
    }
    if (next == NULL) {
        return 0;
    }
    if (next->endless && next->graph != NULL && !next->waits) {
        int rc = avfilter_graph_request_oldest(next->graph);
        if (rc < 0 && rc != AVERROR(EAGAIN) && rc != AVERROR_EOF) {
            return status_of(rc);
        }
        next->waits = rc == AVERROR(EAGAIN);
        int32_t st = empty_sinks(t, next, f);
        return st != 0 ? st : rc == AVERROR_EOF && !next->over ? PION_FFMPEG_E_BAD_GRAPH : 1;
    }
    int in = neediest(next);
    if (in < 0) {
        return PION_FFMPEG_E_BAD_GRAPH;
    }
    int32_t st = pull(t, next->ins[in].stream, f);
    return st != 0 ? st : 1;
}

static void filter_thread(transcode_t *t) {
    AVFrame *f = av_frame_alloc();
    int32_t st = f == NULL ? PION_FFMPEG_E_NOMEM : 1;
    for (int i = 0; st == 1 && i < t->n_graphs; i++) {
        st = t->graphs[i].n_ins > 0 ? 1 : build_graph(t, &t->graphs[i]); // one that makes its own pictures
        st = st == 0 ? 1 : st;
    }
    while (st == 1 && !tc_is_over(t)) {
        st = filter_round(t, f);
    }
    av_frame_free(&f);
    pion_ffmpeg_lock(&t->lock);
    t->filter_ended = 1;
    t->status = st == 1 ? AVERROR_EXIT : st; // 1: somebody ended it before its time
    pion_ffmpeg_cond_broadcast(&t->cond);
    pion_ffmpeg_unlock(&t->lock);
}

// ---------------------------------------------------------------------------------------------
// Encoding and writing: the caller's thread
// ---------------------------------------------------------------------------------------------

static int32_t tc_write(tc_output_t *o, tc_lane_t *l, AVPacket *pkt) {
    writer_t *w = o->w;
    av_packet_rescale_ts(pkt, l->e.clock, l->e.st->time_base);
    if ((w->fmt->oformat->flags & AVFMT_NOTIMESTAMPS) == 0 && pkt->dts != AV_NOPTS_VALUE) {
        int64_t least = l->last_dts == AV_NOPTS_VALUE ? INT64_MIN
                                                      : l->last_dts + ((w->fmt->oformat->flags & AVFMT_TS_NONSTRICT) == 0);
        if (pkt->pts != AV_NOPTS_VALUE && pkt->dts > pkt->pts) {
            pkt->pts = pkt->dts = l->last_dts == AV_NOPTS_VALUE ? pkt->pts : FFMAX(FFMIN(pkt->pts, pkt->dts), l->last_dts + 1);
        }
        if (pkt->dts < least) { // two that the container cannot tell apart
            pkt->pts = pkt->pts >= pkt->dts ? FFMAX(pkt->pts, least) : pkt->pts;
            pkt->dts = least;
        }
    }
    l->last_dts = pkt->dts;
    if (is_mov(w->fmt->oformat) && pkt->pts != AV_NOPTS_VALUE && pkt->dts != AV_NOPTS_VALUE && av_sat_sub64(pkt->pts, pkt->dts) > INT32_MAX) {
        return PION_FFMPEG_E_CONTAINER;
    }
    int rc = w->n_subtitles > 0 && pkt->dts != AV_NOPTS_VALUE ? write_cues(w, near_us(pkt->dts, l->e.st->time_base)) : 0;
    rc = rc < 0 ? rc : av_interleaved_write_frame(w->fmt, pkt);
    return rc < 0 ? status_of(rc) : 0;
}

// Gives the encoder a frame (NULL: the end) and passes on what comes out.
static int32_t tc_encode(tc_lane_t *l, AVFrame *f) {
    tc_output_t *o = l->out;
    writer_t *w = o->w;
    AVCodecContext *c = l->e.ctx;
    if (f == NULL && !l->e.is_fed && is_svt(c->codec)) {
        return 0; // as in `encode`
    }
    if (f != NULL && l->type == AVMEDIA_TYPE_VIDEO) {
        f->quality = c->global_quality;
        f->pict_type = AV_PICTURE_TYPE_NONE;
        if (f->sample_aspect_ratio.num != 0) {
            c->sample_aspect_ratio = f->sample_aspect_ratio;
        }
        if (l->surface != NULL) {
            int rc = av_hwframe_get_buffer(c->hw_frames_ctx, l->surface, 0);
            rc = rc < 0 ? rc : av_hwframe_transfer_data(l->surface, f, 0);
            rc = rc < 0 ? rc : av_frame_copy_props(l->surface, f);
            if (rc < 0) {
                return status_of(rc);
            }
            f = l->surface;
        }
    }
    if (f != NULL && l->e.times != NULL) {
        l->e.times[l->e.count % TIMES] = f->pts;
        f->pts = l->e.count++;
        *frame_ticks(f) = 1;
    }
    int rc = avcodec_send_frame(c, f);
    l->e.is_fed |= f != NULL && rc >= 0;
    if (l->surface != NULL) {
        av_frame_unref(l->surface);
    }
    while (rc >= 0) {
        rc = avcodec_receive_packet(c, w->pkt);
        if (w->stats != NULL && c->stats_out != NULL && (rc >= 0 || rc == AVERROR_EOF)) {
            avio_write(w->stats, (const unsigned char *)c->stats_out, (int)strlen(c->stats_out));
            c->stats_out[0] = 0;
            if (w->stats->error < 0) {
                return status_of(w->stats->error);
            }
        }
        if (rc < 0) {
            break;
        }
        if (l->e.times != NULL) {
            w->pkt->pts = time_of(&l->e, w->pkt->pts);
            w->pkt->dts = time_of(&l->e, w->pkt->dts);
            w->pkt->duration = 0;
        }
        if (w->pkt->duration == 0 && l->type == AVMEDIA_TYPE_VIDEO) {
            w->pkt->duration = l->e.shown; // before 6.1 none says it
        }
        int32_t st = 0;
        l->gave = 1;
        if (w->measured == NULL) {
            w->pkt->stream_index = l->e.st->index;
            st = o->header ? tc_write(o, l, w->pkt) : keep_packet(&o->held_bytes, &o->held, w->pkt, TC_HELD);
        }
        av_packet_unref(w->pkt);
        if (st != 0) {
            return st;
        }
    }
    return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF ? 0 : status_of(rc);
}

// Sound in blocks of as many samples as the encoder takes; the last one may be shorter.
static int32_t tc_blocks(tc_lane_t *l, AVFrame *f) {
    int size = l->e.ctx->frame_size;
    if (f != NULL && size <= 0) {
        return tc_encode(l, f);
    }
    if (f != NULL) {
        if (l->n_blocks == l->cap_blocks) {
            int cap = l->cap_blocks == 0 ? 16 : 2 * l->cap_blocks;
            AVFrame **more = realloc(l->blocks, (size_t)cap * sizeof(*more));
            if (more == NULL) {
                return PION_FFMPEG_E_NOMEM;
            }
            l->blocks = more;
            l->cap_blocks = cap;
        }
        if ((l->blocks[l->n_blocks] = av_frame_clone(f)) == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        l->n_blocks++;
        l->samples += f->nb_samples;
    }
    int32_t st = 0;
    while (st == 0 && l->samples > 0 && (l->samples >= size || f == NULL)) {
        int want = (int)FFMIN(l->samples, size), got = 0, used = 0;
        const AVFrame *head = l->blocks[0];
        AVFrame *block = NULL;
        if (l->cut == 0 && head->nb_samples == want) {
            block = l->blocks[0];
            l->blocks[0] = NULL;
            used = 1;
            got = want;
        } else if ((block = av_frame_alloc()) != NULL) {
            block->format = head->format;
            block->nb_samples = want;
            int rc = av_channel_layout_copy(&block->ch_layout, &head->ch_layout);
            rc = rc < 0 ? rc : av_frame_get_buffer(block, 0);
            rc = rc < 0 ? rc : av_frame_copy_props(block, head);
            if (rc < 0) {
                av_frame_free(&block);
                return status_of(rc);
            }
            block->sample_rate = head->sample_rate;
            block->pts += av_rescale_q(l->cut, (AVRational){1, head->sample_rate}, head->time_base);
        }
        if (block == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        while (got < want) {
            AVFrame *from = l->blocks[used];
            int n = FFMIN(want - got, from->nb_samples - l->cut);
            av_samples_copy(block->extended_data, from->extended_data, got, l->cut, n, block->ch_layout.nb_channels, block->format);
            got += n;
            l->cut += n;
            if (l->cut == from->nb_samples) {
                av_frame_free(&l->blocks[used++]);
                l->cut = 0;
            }
        }
        *frame_ticks(block) = av_rescale_q(want, (AVRational){1, block->sample_rate}, block->time_base);
        l->n_blocks -= used;
        memmove(l->blocks, l->blocks + used, (size_t)l->n_blocks * sizeof(*l->blocks));
        l->samples -= want;
        st = tc_encode(l, block);
        av_frame_free(&block);
    }
    return st;
}

// How many bits a second a picture of that size and rate deserves, for encoders whose own default is a constant that
// was meant for 1998. 0 = the encoder knows better itself.
static int64_t usual_bits(const tc_lane_t *l, const AVFrame *f) {
    if (l->type != AVMEDIA_TYPE_VIDEO || l->e.in_rate == 0) { // `in_rate`: `prepare_lane` found nothing said
        return 0;
    }
    const AVCodecDescriptor *d = avcodec_descriptor_get(l->codec->id);
    double fps = l->fps.num > 0 && l->fps.den > 0 ? av_q2d(l->fps) : 25;
    double much = pow((double)f->width * f->height / (1920.0 * 1080.0), 0.75) * pow(fps / 30, 0.75);
    double each = d != NULL && (d->props & AV_CODEC_PROP_INTRA_ONLY) != 0 ? 60e6
                  : l->codec->id == AV_CODEC_ID_H264                      ? 8e6
                  : l->codec->id == AV_CODEC_ID_HEVC || l->codec->id == AV_CODEC_ID_AV1 || l->codec->id == AV_CODEC_ID_VP9 ? 5e6
                                                                          : 14e6;
    return (int64_t)FFMIN(FFMAX(each * much, 200e3), 1e9);
}

// What the first frame says of the film goes into the encoder, and into the container beside it.
static int32_t open_lane(tc_lane_t *l, const AVFrame *f, int bits) {
    tc_output_t *o = l->out;
    encoder_t *e = &l->e;
    AVCodecContext *c = e->ctx;
    int rc = 0;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 39, 100) && LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 19, 100)
    for (int i = 0; i < f->nb_side_data && rc >= 0; i++) {
        const AVSideDataDescriptor *d = av_frame_side_data_desc(f->side_data[i]->type);
        if (d != NULL && (d->props & AV_SIDE_DATA_PROP_GLOBAL) != 0) {
            rc = av_frame_side_data_clone(&c->decoded_side_data, &c->nb_decoded_side_data, f->side_data[i], AV_FRAME_SIDE_DATA_FLAG_UNIQUE);
        }
    }
#endif
    c->time_base = e->clock = f->time_base;
    if (l->type == AVMEDIA_TYPE_AUDIO) {
        c->sample_fmt = f->format;
        c->sample_rate = f->sample_rate;
        rc = rc < 0 ? rc : av_channel_layout_copy(&c->ch_layout, &f->ch_layout);
        c->bits_per_raw_sample = FFMIN(bits, av_get_bytes_per_sample(c->sample_fmt) * 8);
    } else {
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
        int top = 0, laced = is_interlaced(f, &top) || (c->flags & (AV_CODEC_FLAG_INTERLACED_DCT | AV_CODEC_FLAG_INTERLACED_ME)) != 0;
        AVRational fps = l->fps.num > 0 ? l->fps : (AVRational){25, 1};
        c->framerate = e->st->avg_frame_rate = l->fps;
        e->shown = FFMAX(av_rescale_q(1, av_inv_q(fps), e->clock), 1);
        if ((l->variable || l->fps.num <= 0) && counts_pictures(l->codec->id)) {
            e->times = calloc(TIMES, sizeof(*e->times));
            if (e->times == NULL) {
                return PION_FFMPEG_E_NOMEM;
            }
            c->framerate = fps;
            c->time_base = av_inv_q(fps);
        }
        if (is_svt(l->codec) && (int64_t)f->width * f->height < 64 * 64) {
            return PION_FFMPEG_E_BAD_ARG; // as in `open_video`
        }
        c->width = f->width;
        c->height = f->height;
        c->pix_fmt = f->format;
        c->sample_aspect_ratio = e->st->sample_aspect_ratio = f->sample_aspect_ratio;
        c->bits_per_raw_sample = FFMIN(bits, d != NULL ? d->comp[0].depth : 0);
        c->color_range = f->color_range;
        c->color_primaries = f->color_primaries;
        c->color_trc = f->color_trc;
        c->colorspace = f->colorspace;
        c->chroma_sample_location = f->chroma_location;
        c->field_order = !laced                             ? AV_FIELD_PROGRESSIVE
                         : l->codec->id == AV_CODEC_ID_MJPEG ? (top ? AV_FIELD_TT : AV_FIELD_BB)
                                                             : (top ? AV_FIELD_TB : AV_FIELD_BT);
        if (l->hw != NULL && rc >= 0) {
            int32_t st = use_device(o->w, c, l->hw);
            l->surface = o->w->surface;
            o->w->surface = NULL;
            if (st != 0) {
                return st;
            }
        }
    }
#if defined(AV_CODEC_FLAG_FRAME_DURATION)
    c->flags |= AV_CODEC_FLAG_FRAME_DURATION;
#endif
    if (rc < 0) {
        return status_of(rc);
    }
    AVDictionary *more = NULL;
    rc = av_dict_copy(&more, l->late, 0);
    int32_t st = rc < 0 ? status_of(rc) : 0;
    if (st == 0 && o->stats != NULL && l->type == AVMEDIA_TYPE_VIDEO) {
        st = set_pass(e, l->codec, (int)o->cfg[PION_FFMPEG_WCFG_PASS], o->w->measured != NULL ? o->temp : o->stats, &more);
    }
    if (st == 0 && c->bit_rate == 0) {
        c->bit_rate = usual_bits(l, f);
    }
    st = st == 0 ? open_encoder(o->w->fmt->oformat, e, l->codec, "", more) : st;
    av_dict_free(&more);
    if (st == 0 && (f->color_trc == AVCOL_TRC_SMPTE2084 || f->color_trc == AVCOL_TRC_ARIB_STD_B67)) {
        int64_t light[PION_FFMPEG_LIGHT_CELLS] = {0};
        if (l->from >= 0) {
            stream_light(o->t->streams[l->from].st, light); // before 6.1 no picture says it
        }
        frame_light(f, light);
        st = check_light(light) == 0 ? say_light(e, light, 0) : 0;
    }
    l->opened = st == 0;
    return st;
}

// Creates the file once every encoder is open, and writes what waited for that.
static int32_t begin_output(tc_output_t *o) {
    writer_t *w = o->w;
    int video = 0, rc = 0;
    for (int i = 0; i < o->n_lanes; i++) {
        if (!o->lanes[i]->opened) {
            return 0;
        }
        video |= o->lanes[i]->type == AVMEDIA_TYPE_VIDEO;
    }
    if (o->header) {
        return 0;
    }
    if (w->measured != NULL) {
        o->header = 1;
        return 0;
    }
    if (w->outlet != NULL) {
        rc = outlet_pb(w->outlet, w->fmt, video);
    } else {
        rc = file_create(o->temp);
        o->temp_made = rc >= 0;
        char *url = rc < 0 ? NULL : file_url(o->temp);
        rc = rc >= 0 && url == NULL ? AVERROR(ENOMEM) : rc;
        if (rc >= 0) {
            av_free(w->fmt->url);
            w->fmt->url = url; // to move the index FFmpeg reads the file again, by this name
            rc = avio_open2(&w->fmt->pb, url, AVIO_FLAG_WRITE, &w->fmt->interrupt_callback, NULL);
        }
    }
    // As in `remux_start`: written with the end, chapters are not longer than a film that `stop` cut short.
    int later = is_mov(w->fmt->oformat) && w->outlet == NULL && o->cfg[PION_FFMPEG_WCFG_INDEX_FIRST] == 0 && o->names[strlen(o->names) + 1] == 0;
    o->chapters = w->fmt->nb_chapters;
    w->fmt->nb_chapters = later ? 0 : o->chapters;
    rc = rc < 0 ? rc : avformat_write_header(w->fmt, NULL);
    w->fmt->nb_chapters = o->chapters;
    if (rc >= 0 && w->cover != NULL) {
        rc = write_cover(w->fmt, (int)w->fmt->nb_streams - 1, w->cover);
        av_packet_free(&w->cover);
    }
    if (rc < 0) {
        return status_of(rc);
    }
    o->header = 1;
    int32_t st = 0;
    for (int i = 0; i < o->held.n; i++) {
        AVPacket *pkt = o->held.at[i];
        for (int k = 0; k < o->n_lanes && st == 0; k++) {
            if (o->lanes[k]->e.st->index == pkt->stream_index) {
                st = tc_write(o, o->lanes[k], pkt);
                break;
            }
        }
        av_packet_free(&o->held.at[i]);
    }
    o->held.n = 0;
    return st;
}

static int32_t end_lane(tc_lane_t *l) {
    int32_t st = l->type == AVMEDIA_TYPE_AUDIO ? tc_blocks(l, NULL) : 0;
    l->done = 1;
    return st == 0 ? tc_encode(l, NULL) : st;
}

static int32_t tc_item(transcode_t *t, const tc_item_t *item) {
    tc_lane_t *l = item->to;
    if (item->kind == TC_END) {
        return end_lane(l);
    }
    int32_t st = 0;
    if (!l->opened) {
        st = open_lane(l, item->frame, item->bits);
        st = st == 0 ? begin_output(l->out) : st;
    }
    if (st != 0 || item->kind == TC_SHAPE) {
        return st;
    }
    if (l == t->outs[0]->lanes[0]) {
        t->done_us = FFMAX(t->done_us, near_us(av_sat_add64(item->frame->pts, *frame_ticks(item->frame)), item->frame->time_base));
    }
    return l->type == AVMEDIA_TYPE_AUDIO ? tc_blocks(l, item->frame) : tc_encode(l, item->frame);
}

// Ends both threads and forgets what lies between them.
static void tc_join(transcode_t *t) {
    pion_ffmpeg_lock(&t->lock);
    a_store64(&t->quit, 1);
    pion_ffmpeg_cond_broadcast(&t->cond);
    pion_ffmpeg_unlock(&t->lock);
    for (; t->running > 0; t->running--) {
#if defined(_WIN32)
        WaitForSingleObject(t->threads_at[t->running - 1], INFINITE);
        CloseHandle(t->threads_at[t->running - 1]);
#else
        pthread_join(t->threads_at[t->running - 1], NULL);
#endif
    }
    for (; t->n > 0; t->n--, t->first = (t->first + 1) % TC_BLOCKS) {
        av_frame_free(&t->items[t->first].frame);
    }
    t->pictures = 0;
}

static void close_sources(transcode_t *t) {
    for (int i = 0; i < t->n_streams; i++) {
        tc_stream_t *s = &t->streams[i];
        for (; s->n > 0; s->n--, s->first = (s->first + 1) % TC_BLOCKS) {
            av_frame_free(&s->frames[s->first]);
        }
        for (; s->taken < s->packets.n; s->taken++) {
            av_packet_free(&s->packets.at[s->taken]);
        }
        s->packets.n = s->taken = 0;
        avcodec_free_context(&s->ctx);
    }
    for (int i = 0; i < t->n_sources; i++) {
        close_source(&t->sources[i].r);
    }
}

static int64_t output_bytes(const tc_output_t *o) {
    int64_t at = o->w != NULL && o->header && o->w->fmt->pb != NULL ? avio_tell(o->w->fmt->pb) : o->bytes;
    return FFMAX(at, 0);
}

// x264 and x265 put a second file beside their statistics.
static const char *second_file(const tc_output_t *o) {
    int kind = o->w->measured == NULL ? NO_PASSES : passes_of(o->lanes[0]->codec);
    return kind == X264 ? ".mbtree" : kind == X265 ? ".cutree" : NULL;
}

// Closes the statistics of a first pass. x264 and x265 write the last of theirs, and give them their name, when they close.
static int end_stats(tc_output_t *o) {
    int own = o->w->stats == NULL;
    int rc = avio_closep(&o->w->stats);
    if (own && o->n_lanes > 0) {
        close_encoder(&o->lanes[0]->e);
        rc = avio_check(o->w->measured, AVIO_FLAG_READ);
    }
    return FFMIN(rc, 0);
}

static int take_place(const tc_output_t *o) {
    const char *more = second_file(o);
    int rc = file_special(o->path) ? AVERROR(EEXIST) : 0;
    if (rc == 0 && more != NULL) { // it need not be there
        char *from = av_asprintf("%s%s", o->temp, more), *to = av_asprintf("%s%s", o->path, more);
        rc = from == NULL || to == NULL ? AVERROR(ENOMEM) : 0;
        if (rc == 0 && file_replace(from, to) < 0) {
            file_remove(to); // one of an earlier pass
        }
        av_free(from);
        av_free(to);
    }
    return rc < 0 ? rc : file_replace(o->temp, o->path);
}

static void remove_temp(const tc_output_t *o) {
    char *more = second_file(o) != NULL ? av_asprintf("%s%s", o->temp, second_file(o)) : NULL;
    file_remove(o->temp);
    if (more != NULL) {
        file_remove(more);
    }
    av_free(more);
}

static int32_t finish_output(transcode_t *t, tc_output_t *o) {
    writer_t *w = o->w;
    if (w->measured != NULL) {
        int rc = end_stats(o);
        rc = rc >= 0 && tc_is_closed(t) ? AVERROR_EXIT : rc;
        return rc < 0 ? status_of(rc) : 0;
    }
    int rc = w->n_subtitles > 0 ? write_cues(w, INT64_MAX) : 0;
    rc = rc < 0 ? rc : av_write_trailer(w->fmt);
    rc = rc >= 0 && tc_is_closed(t) ? AVERROR_EXIT : rc;
    int64_t size = w->outlet != NULL ? avio_tell(w->fmt->pb) : avio_size(w->fmt->pb);
    o->bytes = FFMAX(size, 0);
    int closed = w->outlet != NULL ? outlet_flush(w->fmt) : avio_closep(&w->fmt->pb);
    rc = rc < 0 ? rc : closed;
    return rc < 0 ? status_of(rc) : 0;
}

// Every encoder is at its end. The inputs are closed first, since an output may take the place of one.
static int32_t tc_finish(transcode_t *t) {
    tc_join(t);
    if (tc_is_closed(t)) { // the threads ended for that, not because there was no more
        return AVERROR_EXIT;
    }
    close_sources(t);
    int32_t st = 0;
    for (int i = 0; i < t->n_outs && st == 0; i++) {
        int gave = 0;
        for (int k = 0; k < t->outs[i]->n_lanes; k++) {
            gave |= t->outs[i]->lanes[k]->gave;
        }
        st = gave && t->outs[i]->header ? 0 : PION_FFMPEG_E_EMPTY;
    }
    for (int i = 0; i < t->n_outs && st == 0; i++) {
        st = finish_output(t, t->outs[i]);
    }
    for (int i = 0; i < t->n_outs && st == 0; i++) { // all are whole
        tc_output_t *o = t->outs[i];
        if (o->temp_made) {
            st = status_of(take_place(o));
        }
        if (st == 0) {
            outlet_over(o->w->outlet, 1, PION_FFMPEG_E_STATE);
            o->complete = 1;
        }
    }
    return st;
}

// Closes the outputs and removes those that are not whole.
static void drop_outputs(transcode_t *t) {
    for (int i = 0; i < t->n_outs; i++) {
        tc_output_t *o = t->outs[i];
        if (o->w == NULL) {
            continue;
        }
        if (o->w->outlet != NULL && !o->complete) {
            outlet_over(o->w->outlet, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_STATE);
        }
        o->bytes = output_bytes(o);
        if (o->w->fmt != NULL && o->w->fmt->pb != NULL) {
            if (o->w->outlet != NULL) {
                outlet_flush(o->w->fmt);
            } else {
                avio_closep(&o->w->fmt->pb);
            }
        }
        if (o->temp_made && !o->complete) {
            if (o->w->measured != NULL) {
                end_stats(o);
            }
            remove_temp(o);
        }
        o->temp_made = 0;
    }
}

static void tc_fail(transcode_t *t) {
    t->over = 1;
    tc_join(t);
    close_sources(t);
    drop_outputs(t);
}

// `stop` was called: the outputs end with what they have.
static int32_t tc_stop_here(transcode_t *t) {
    int32_t st = 0;
    tc_join(t);
    for (int i = 0; i < t->n_outs; i++) {
        tc_output_t *o = t->outs[i];
        for (int k = 0; k < o->n_lanes && st == 0; k++) {
            st = !o->lanes[k]->opened ? PION_FFMPEG_E_EMPTY : o->lanes[k]->done ? 0 : end_lane(o->lanes[k]);
        }
        cut_chapters(o->w->fmt, t->done_us);
    }
    return st;
}

static int all_done(const transcode_t *t) {
    for (int i = 0; i < t->n_outs; i++) {
        for (int k = 0; k < t->outs[i]->n_lanes; k++) {
            if (!t->outs[i]->lanes[k]->done) {
                return 0;
            }
        }
    }
    return 1;
}

// One frame on, or waits for one until `until`. 1 = more, 0 = complete, EAGAIN = nothing came, TC_DAMAGE = a piece of an
// input is lost, and the next step goes on behind it.
static int32_t tc_step_one(transcode_t *t, int64_t until) {
    tc_item_t item = {0};
    int32_t st = 1;
    if (a_load64(&t->stopped) != 0) {
        st = all_done(t) ? 0 : tc_stop_here(t);
        st = st == 0 ? tc_finish(t) : st;
        return st;
    }
    pion_ffmpeg_lock(&t->lock);
    while (t->n == 0 && !t->filter_ended && !t->damage && !tc_is_over(t) && a_load64(&t->stopped) == 0) {
        int64_t left = until - now_us();
        if (left <= 0) {
            break;
        }
        pion_ffmpeg_cond_wait_for(&t->cond, &t->lock, (int32_t)FFMIN(left / 1000 + 1, 1000));
    }
    if (t->damage) {
        st = TC_DAMAGE;
        t->damage = 0;
    } else if (t->n > 0) {
        item = t->items[t->first];
        t->first = (t->first + 1) % TC_BLOCKS;
        t->n--;
        t->pictures -= item.frame != NULL && item.to->type == AVMEDIA_TYPE_VIDEO;
        pion_ffmpeg_cond_broadcast(&t->cond);
    } else {
        st = t->filter_ended ? (t->status != 0 ? t->status : 0) : AVERROR(EAGAIN);
    }
    pion_ffmpeg_unlock(&t->lock);
    if (st < 0 || st == TC_DAMAGE) {
        return st;
    }
    if (st == 0) {
        return tc_finish(t);
    }
    st = tc_item(t, &item);
    av_frame_free(&item.frame);
    return st == 0 ? 1 : st;
}

// ---------------------------------------------------------------------------------------------
// From the description to streams, graphs and encoders
// ---------------------------------------------------------------------------------------------

static void output_free(tc_output_t *o) {
    if (o == NULL) {
        return;
    }
    for (int i = 0; i < o->n_lanes; i++) {
        tc_lane_t *l = o->lanes[i];
        for (int k = 0; k < l->n_blocks; k++) {
            av_frame_free(&l->blocks[k]);
        }
        free(l->blocks);
        av_frame_free(&l->last);
        av_frame_free(&l->surface);
        av_channel_layout_uninit(&l->layout);
        encoder_free(&l->e);
        av_dict_free(&l->late);
        free(l);
    }
    free(o->lanes);
    for (int i = 0; i < o->held.n; i++) {
        av_packet_free(&o->held.at[i]);
    }
    free(o->held.at);
    for (int i = 0; i < o->n_sounds; i++) {
        av_dict_free(&o->sounds[i].tags);
    }
    free(o->sounds);
    av_dict_free(&o->video_tags);
    extras_free(&o->extras);
    writer_free(o->w);
    av_free(o->path);
    av_free(o->temp);
    free(o->cfg);
    free(o->names);
    free(o->maps);
    free(o);
}

static void transcode_free(transcode_t *t) {
    if (t == NULL) {
        return;
    }
    tc_join(t);
    close_sources(t);
    for (int i = 0; i < t->n_graphs; i++) {
        tc_graph_t *g = &t->graphs[i];
        avfilter_graph_free(&g->graph);
        for (int k = 0; k < g->n_ins; k++) {
            av_frame_free(&g->ins[k].held);
            av_frame_free(&g->ins[k].like);
        }
        free(g->ins);
        free(g->outs);
        free(g->sinks);
        free(g->text_own);
    }
    free(t->graphs);
    drop_outputs(t);
    for (int i = 0; i < t->n_outs; i++) {
        output_free(t->outs[i]);
    }
    for (int i = 0; i < t->n_streams; i++) {
        free(t->streams[i].packets.at);
    }
    free(t->streams);
    for (int i = 0; i < t->n_sources; i++) {
        free(t->sources[i].mem);
        input_drop(&t->sources[i].input);
    }
    free(t->sources);
    free_files(&t->files);
    free(t->names);
    av_packet_free(&t->pkt);
    pion_ffmpeg_cond_free(&t->cond);
    pion_ffmpeg_lock_free(&t->lock);
    free(t);
}

// The stream `index` of a source, decoded for whoever asks for it: its number in `t->streams`, or an error.
static int32_t use_stream(transcode_t *t, int source, int index) {
    for (int i = 0; i < t->n_streams; i++) {
        if (t->streams[i].source == source && t->streams[i].st->index == index) {
            return i;
        }
    }
    tc_stream_t *more = realloc(t->streams, ((size_t)t->n_streams + 1) * sizeof(*more));
    if (more == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    t->streams = more;
    tc_stream_t *s = &more[t->n_streams];
    memset(s, 0, sizeof(*s));
    s->source = source;
    s->st = t->sources[source].r->fmt->streams[index];
    s->dts = s->next_dts = s->last_pts = s->resample = s->end_pts = AV_NOPTS_VALUE;
    s->tick = (AVRational){1, 1};
    int32_t st = new_decoder(t->sources[source].r, s->st, 0, &s->ctx);
    if (st != 0) {
        avcodec_free_context(&s->ctx);
        return st;
    }
    return t->n_streams++;
}

static int is_film(const AVStream *st, enum AVMediaType type) { return st->codecpar->codec_type == type && !is_cover(st); }

// What a name such as `0:v`, `1:a:0` or `0:3` stands for: `*source` and what of it; with `*nth` -1 all of that kind. 0 = it
// is none.
static int read_spec(const char *s, int *source, enum AVMediaType *type, int *nth) {
    char *end = NULL;
    if (*s < '0' || *s > '9') {
        return 0;
    }
    long n = strtol(s, &end, 10);
    *source = n > INT_MAX ? INT_MAX : (int)n;
    *type = AVMEDIA_TYPE_UNKNOWN;
    *nth = -1;
    if (*end == 0) {
        return 1;
    }
    s = end;
    if (*s++ != ':') {
        return 0;
    }
    if (*s == 'v' || *s == 'V' || *s == 'a') {
        *type = *s == 'a' ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_VIDEO;
        if (*++s == 0) {
            return 1;
        }
        if (*s++ != ':') {
            return 0;
        }
    }
    if (*s < '0' || *s > '9') {
        return 0;
    }
    n = strtol(s, &end, 10);
    *nth = n > INT_MAX ? INT_MAX : (int)n;
    return *end == 0;
}

// The `from`th or a later stream of a source that fits, as an index; -1 = there is none.
static int find_stream(const transcode_t *t, int source, enum AVMediaType type, int nth, int from) {
    if (source >= t->n_sources) {
        return -1;
    }
    const AVFormatContext *fmt = t->sources[source].r->fmt;
    for (int i = from, seen = 0; i < (int)fmt->nb_streams; i++) {
        const AVStream *st = fmt->streams[i];
        int known = is_film(st, AVMEDIA_TYPE_VIDEO) || is_film(st, AVMEDIA_TYPE_AUDIO);
        if (!known || (type != AVMEDIA_TYPE_UNKNOWN && st->codecpar->codec_type != type)) {
            continue;
        }
        if (nth < 0 || (type == AVMEDIA_TYPE_UNKNOWN ? i : seen) == nth) {
            return i;
        }
        seen++;
    }
    return -1;
}

// The stream that goes into a film when nobody names one: the largest picture, the sound with the most channels.
static int32_t best_stream(transcode_t *t, enum AVMediaType type) {
    int64_t best = 0;
    int source = -1, index = -1;
    for (int i = 0; i < t->n_sources; i++) {
        const AVFormatContext *fmt = t->sources[i].r->fmt;
        int64_t most = 0, plain = 0;
        int at = -1;
        for (int k = 0; k < (int)fmt->nb_streams; k++) {
            const AVStream *st = fmt->streams[k];
            const AVCodecParameters *par = st->codecpar;
            if (!is_film(st, type)) {
                continue;
            }
            int64_t size = type == AVMEDIA_TYPE_VIDEO ? par->width * (int64_t)par->height : par->ch_layout.nb_channels;
            int64_t score = size + (st->disposition & AV_DISPOSITION_DEFAULT ? 5000000 : 0);
#if defined(AVSTREAM_EVENT_FLAG_NEW_PACKETS)
            score += (st->event_flags & AVSTREAM_EVENT_FLAG_NEW_PACKETS) != 0 ? 100000000 : 0;
#endif
            if (score > most) {
                most = score;
                plain = score - (st->disposition & AV_DISPOSITION_DEFAULT ? 5000000 : 0);
                at = k;
            }
        }
        if (at >= 0 && plain > best) {
            best = plain;
            source = i;
            index = at;
        }
    }
    return source < 0 ? PION_FFMPEG_E_NO_STREAM : use_stream(t, source, index);
}

static tc_graph_t *new_graph(transcode_t *t, const char *text, int threads, int simple) {
    tc_graph_t *more = realloc(t->graphs, ((size_t)t->n_graphs + 1) * sizeof(*more));
    if (more == NULL) {
        return NULL;
    }
    t->graphs = more;
    tc_graph_t *g = &more[t->n_graphs++];
    memset(g, 0, sizeof(*g));
    g->text = text;
    g->threads = threads;
    g->simple = simple;
    return g;
}

static int32_t graph_room(tc_graph_t *g, int ins, int outs) {
    g->ins = calloc((size_t)ins + 1, sizeof(*g->ins));
    g->outs = calloc((size_t)outs + 1, sizeof(*g->outs));
    g->sinks = calloc((size_t)outs + 1, sizeof(*g->sinks));
    if (g->ins == NULL || g->outs == NULL || g->sinks == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    g->n_outs = outs;
    for (int i = 0; i < ins; i++, g->n_ins++) {
        if ((g->ins[i].like = av_frame_alloc()) == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
    }
    return 0;
}

// Some filters give more than they get, for ever if nobody stops them.
static int is_endless(const AVFilterGraph *g) {
    static const char *const MORE[] = {"loop", "aloop", "apad", "tpad"};
    for (unsigned i = 0; i < g->nb_filters; i++) {
        if (g->filters[i]->nb_inputs == 0 || is_listed(MORE, COUNT(MORE), g->filters[i]->filter->name)) {
            return 1;
        }
    }
    return 0;
}

static int count_ends(const AVFilterInOut *list) {
    int n = 0;
    for (; list != NULL; list = list->next) {
        n++;
    }
    return n;
}

static enum AVMediaType end_type(const AVFilterInOut *end, int output) {
    return avfilter_pad_get_type(output ? end->filter_ctx->output_pads : end->filter_ctx->input_pads, end->pad_idx);
}

// Reads the graph of the caller and finds what goes into it. What comes out stays in `*outs`.
static int32_t read_graph(transcode_t *t, const char *text, AVFilterInOut **outs) {
    AVFilterInOut *ins = NULL;
    AVFilterGraph *graph = avfilter_graph_alloc();
    tc_graph_t *g = new_graph(t, text, t->threads, 0);
    int32_t st = graph == NULL || g == NULL ? PION_FFMPEG_E_NOMEM : parse_graph(graph, text, &t->files, &ins, outs);
    if (st == 0) {
        st = graph_room(g, count_ends(ins), count_ends(*outs));
        g->endless = is_endless(graph);
    }
    int i = 0;
    for (const AVFilterInOut *one = ins; st == 0 && one != NULL; one = one->next) {
        enum AVMediaType type = end_type(one, 0), said = type;
        int source = 0, nth = -1, index = -1;
        if (one->name != NULL) {
            if (!read_spec(one->name, &source, &said, &nth)) {
                st = PION_FFMPEG_E_BAD_GRAPH;
                break;
            }
            index = find_stream(t, source, said, nth, 0);
            index = nth < 0 && said == AVMEDIA_TYPE_UNKNOWN ? find_stream(t, source, type, -1, 0) : index;
        } else { // the first one that is still free
            for (; source < t->n_sources && index < 0; source++) {
                index = find_stream(t, source, type, -1, 0);
                while (index >= 0 && stream_at(t, source, index) != NULL) {
                    index = find_stream(t, source, type, -1, index + 1);
                }
                source -= index >= 0;
            }
        }
        if (index < 0) {
            st = PION_FFMPEG_E_NO_STREAM;
        } else if (t->sources[source].r->fmt->streams[index]->codecpar->codec_type != type) {
            st = PION_FFMPEG_E_BAD_GRAPH;
        } else {
            int32_t s = use_stream(t, source, index);
            st = s < 0 ? s : 0;
            if (s >= 0) {
                g->ins[i++].stream = s;
                t->streams[s].users++;
            }
        }
    }
    // Their labels are the caller's to name; the filters go.
    avfilter_inout_free(&ins);
    for (AVFilterInOut *one = st == 0 ? *outs : NULL; one != NULL; one = one->next) {
        one->pad_idx = end_type(one, 1);
        one->filter_ctx = NULL;
    }
    if (st != 0) {
        avfilter_inout_free(outs);
    }
    avfilter_graph_free(&graph);
    return st;
}

static int64_t shift_of(const tc_source_t *c) { return FFMAX(c->start_us, 0) + c->r->start_us; }

// Whether the caller, or the encoder's own default, already says how good the pictures get.
static int is_quality_said(const tc_lane_t *l, const AVDictionary *options) {
    static const char *const SAY[] = {"b", "q", "qscale", "global_quality", "crf", "cq", "qp", "cqp", "rc", "qmin", "qmax", "quality",
                                      "rc_mode", "x264-params", "x265-params", "svtav1-params", "aom-params", "constant_bit_rate"};
    const AVCodecDescriptor *d = avcodec_descriptor_get(l->codec->id);
    int constant = l->e.ctx->bit_rate == 200000 || strstr(l->codec->name, "_nvenc") != NULL;
    if (!constant || d == NULL || (d->props & AV_CODEC_PROP_LOSSY) == 0) {
        return 1;
    }
    for (size_t i = 0; i < COUNT(SAY); i++) {
        if (av_dict_get(options, SAY[i], NULL, 0) != NULL) {
            return 1;
        }
    }
    return 0;
}

// Makes the encoder of a lane with all that is known before the first frame, so that what cannot be is refused at once.
static int32_t prepare_lane(tc_lane_t *l, const char *name, const char *options, int64_t bits, AVDictionary *tags) {
    tc_output_t *o = l->out;
    encoder_t *e = &l->e;
    int32_t st = new_encoder(o->w, e, l->type, name, usual_codec(o->w->fmt, l->type), &l->codec);
    if (st != 0) {
        return st;
    }
    AVCodecContext *c = e->ctx;
    AVDictionary *dict = NULL;
    c->thread_count = (int)o->cfg[PION_FFMPEG_WCFG_THREADS];
    st = parse_options(options, &dict);
    int said = st == 0 && (bits > 0 || is_quality_said(l, dict));
    const AVDictionaryEntry *list = av_dict_get(dict, "x265-params", NULL, AV_DICT_MATCH_CASE);
    if (st == 0 && (list != NULL || is_svt(l->codec))) { // for `set_pass`, and for `is_list_wrong`, which tries without the list
        int rc = list != NULL ? av_dict_set(&l->late, list->key, list->value, 0) : av_dict_copy(&l->late, dict, 0);
        rc = rc >= 0 && bits > 0 ? av_dict_set(&l->late, "b", NULL, 0) : rc;
        st = rc < 0 ? status_of(rc) : 0;
    }
    if (st == 0) {
        int rc = av_opt_set_dict2(c, &dict, AV_OPT_SEARCH_CHILDREN);
        st = rc < 0 ? status_of(rc) : av_dict_count(dict) != 0 ? PION_FFMPEG_E_BAD_OPTION : 0;
    }
    av_dict_free(&dict);
    if (bits > 0) {
        c->bit_rate = bits;
    } else if (l->type == AVMEDIA_TYPE_VIDEO && !said && (c->flags & AV_CODEC_FLAG_QSCALE) == 0) {
        c->bit_rate = 0;
        e->in_rate = 1; // `usual_bits`
    }
    if (st == 0) {
        const tc_stream_t *from = l->from < 0 ? NULL : &o->t->streams[l->from];
        int rc = from == NULL ? 0 : av_dict_copy(&e->st->metadata, from->st->metadata, 0);
        if (rc >= 0 && from != NULL) {
            rc = av_dict_set(&e->st->metadata, "encoder", NULL, 0);
            if (rc >= 0 && l->type == AVMEDIA_TYPE_VIDEO && o->t->sources[from->source].start_us > 0) {
                AVRational fps = av_guess_frame_rate(o->t->sources[from->source].r->fmt, from->st, NULL);
                rc = fps.num > 0 && fps.den > 0
                         ? clock_move(&e->st->metadata, fps, av_rescale(o->t->sources[from->source].start_us, fps.num, INT64_C(1000000) * fps.den)) : 0;
            }
        }
        rc = rc < 0 ? rc : av_dict_copy(&e->st->metadata, tags, 0);
        if (rc >= 0 && av_dict_get(e->st->metadata, "encoder", NULL, 0) == NULL) {
            char told[128];
            snprintf(told, sizeof(told), "%s %s", (c->flags & AV_CODEC_FLAG_BITEXACT) != 0 ? "Lavc" : LIBAVCODEC_IDENT, l->codec->name);
            rc = av_dict_set(&e->st->metadata, "encoder", told, 0);
        }
        e->st->disposition = from == NULL ? 0 : from->st->disposition;
        st = rc < 0 ? status_of(rc) : 0;
    }
    return st;
}

static int32_t prepare_picture(tc_lane_t *l) {
    tc_output_t *o = l->out;
    const int64_t *cfg = o->cfg;
    const AVOutputFormat *of = o->w->fmt->oformat;
    int32_t st = prepare_lane(l, o->video_encoder, o->video_options, cfg[PION_FFMPEG_WCFG_VBITRATE], o->video_tags);
    if (st != 0) {
        return st;
    }
    l->width = (int)cfg[PION_FFMPEG_WCFG_WIDTH];
    l->height = (int)cfg[PION_FFMPEG_WCFG_HEIGHT];
    if (cfg[PION_FFMPEG_WCFG_FPS_NUM] > 0) {
        l->fps = (AVRational){(int)cfg[PION_FFMPEG_WCFG_FPS_NUM], (int)cfg[PION_FFMPEG_WCFG_FPS_DEN]};
    }
    l->variable = cfg[PION_FFMPEG_WCFG_VARIABLE] != 0;
    if (l->variable && !keeps_times(of)) {
        return PION_FFMPEG_E_CONTAINER;
    }
    int given = l->fps.num > 0 && !l->variable;
    int variable = l->variable || strcmp(of->name, "avi") == 0 || (of->flags & AVFMT_VARIABLE_FPS) != 0; // MP4 since 7.0
    l->sync = given                                             ? SYNC_CONSTANT
              : !variable                                       ? SYNC_CONSTANT
              : (of->flags & AVFMT_NOTIMESTAMPS) != 0           ? SYNC_EACH
                                                                : SYNC_VARIABLE;
    if (l->sync == SYNC_CONSTANT && !given && l->from >= 0 &&
        o->t->sources[o->t->streams[l->from].source].r->fmt->nb_streams == 1) {
        l->sync = SYNC_CONSTANT_LATE;
    }
    if (o->stats != NULL && passes_of(l->codec) == NO_PASSES) {
        return PION_FFMPEG_E_NO_PASSES;
    }
    l->palette = l->codec->id == AV_CODEC_ID_GIF && o->pixel_format[0] == 0 && avfilter_get_by_name("palettegen") != NULL &&
                 avfilter_get_by_name("paletteuse") != NULL;
    enum AVPixelFormat format = AV_PIX_FMT_NONE;
    st = pick_pixel_format(l->e.ctx, l->codec, o->pixel_format, 0, &format);
    if (st != 0) { // it takes nothing but a device's own
        l->hw = device_config(l->codec, o->pixel_format);
        if (l->hw == NULL) {
            return st;
        }
        int deep = 0;
        if (l->from >= 0) {
            deep = is_deep(o->t->streams[l->from].st->codecpar->format);
        }
        l->format = deep ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
    } else if (o->pixel_format[0] != 0) {
        l->format = format;
    }
    l->last = av_frame_alloc();
    return l->last == NULL ? PION_FFMPEG_E_NOMEM : 0;
}

static int32_t prepare_sound(tc_lane_t *l, int nth) {
    static const int64_t NONE[PION_FFMPEG_ACFG_CELLS] = {0};
    tc_output_t *o = l->out;
    tc_sound_t none = {NONE, "", "", NULL};
    const tc_sound_t *s = o->n_sounds == 0 ? &none : &o->sounds[FFMIN(nth, o->n_sounds - 1)];
    int32_t st = prepare_lane(l, s->encoder, s->options, s->cfg[PION_FFMPEG_ACFG_BITRATE], s->tags);
    if (st != 0) {
        return st;
    }
    if (s->cfg[PION_FFMPEG_ACFG_RATE] > 0) {
        l->rate = pick_rate(l->e.ctx, l->codec, (int)s->cfg[PION_FFMPEG_ACFG_RATE]);
    }
    int channels = (int)s->cfg[PION_FFMPEG_ACFG_CHANNELS];
    if (channels > 0) {
        const AVChannelLayout *list = SUPPORTED(l->e.ctx, l->codec, AV_CODEC_CONFIG_CHANNEL_LAYOUT, ch_layouts);
        while (list != NULL && list->nb_channels > 0 && list->nb_channels != channels) {
            list++;
        }
        if (list != NULL && list->nb_channels > 0) {
            int rc = av_channel_layout_copy(&l->layout, list);
            return rc < 0 ? status_of(rc) : 0;
        }
        av_channel_layout_default(&l->layout, channels);
    }
    return 0;
}

static tc_lane_t *new_lane(tc_output_t *o, enum AVMediaType type, int from) {
    tc_lane_t **more = realloc(o->lanes, ((size_t)o->n_lanes + 1) * sizeof(*more));
    tc_lane_t *l = more == NULL ? NULL : calloc(1, sizeof(*l));
    o->lanes = more != NULL ? more : o->lanes;
    if (l == NULL) {
        return NULL;
    }
    l->out = o;
    l->type = type;
    l->from = from;
    l->format = -1;
    l->matrix = AVCOL_SPC_UNSPECIFIED;
    l->range = AVCOL_RANGE_UNSPECIFIED;
    l->fps = (AVRational){0, 1};
    l->last_dts = AV_NOPTS_VALUE;
    o->lanes[o->n_lanes++] = l;
    int nth = 0;
    for (int i = 0; i + 1 < o->n_lanes; i++) {
        nth += o->lanes[i]->type == type;
    }
    l->channels = nth; // its number among those of its kind, for `prepare_sound`
    return l;
}

// A stream goes into the output through a graph of its own.
static int32_t map_stream(transcode_t *t, tc_output_t *o, int32_t stream) {
    if (stream < 0) {
        return stream;
    }
    if (o->n_lanes >= PION_FFMPEG_MAX_TRACKS) {
        return PION_FFMPEG_E_LIMIT;
    }
    enum AVMediaType type = t->streams[stream].st->codecpar->codec_type;
    int video = type == AVMEDIA_TYPE_VIDEO;
    const char *text = video ? o->maps : o->maps + strlen(o->maps) + 1;
    tc_lane_t *l = new_lane(o, type, stream);
    tc_graph_t *g = new_graph(t, text[0] != 0 ? text : video ? "null" : "anull", (int)o->cfg[PION_FFMPEG_WCFG_THREADS], 1);
    int32_t st = l == NULL || g == NULL ? PION_FFMPEG_E_NOMEM : graph_room(g, 1, 1);
    if (st != 0) {
        return st;
    }
    g->outs[0] = l;
    g->ins[0].stream = stream;
    t->streams[stream].users++;
    if (text[0] != 0) {
        AVFilterInOut *ins = NULL, *outs = NULL;
        AVFilterGraph *graph = avfilter_graph_alloc();
        st = graph == NULL ? PION_FFMPEG_E_NOMEM : parse_graph(graph, text, &t->files, &ins, &outs);
        if (st == 0 && (count_ends(ins) != 1 || count_ends(outs) != 1 || end_type(ins, 0) != type || end_type(outs, 1) != type)) {
            st = PION_FFMPEG_E_BAD_GRAPH; // one in and one out; anything else goes into the graph for all
        }
        g->endless = st == 0 && is_endless(graph);
        avfilter_inout_free(&ins);
        avfilter_inout_free(&outs);
        avfilter_graph_free(&graph);
    }
    return st;
}

// Gives the output the end `one` of the caller's graph, which is taken from then on.
static int32_t map_end(transcode_t *t, tc_output_t *o, AVFilterInOut *one, int index) {
    if (one->filter_ctx != NULL) {
        return PION_FFMPEG_E_BAD_GRAPH; // taken already: `split` makes two of one
    }
    if (o->n_lanes >= PION_FFMPEG_MAX_TRACKS) {
        return PION_FFMPEG_E_LIMIT;
    }
    tc_lane_t *l = new_lane(o, (enum AVMediaType)one->pad_idx, -1);
    if (l == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    one->filter_ctx = (AVFilterContext *)(void *)l; // no filter: only a mark
    t->graphs[0].outs[index] = l;
    return 0;
}

static int32_t map_named(transcode_t *t, tc_output_t *o, AVFilterInOut *outs, const char *name) {
    char plain[256];
    size_t n = strlen(name);
    int optional = n > 1 && name[n - 1] == '?', bracket = name[0] == '[' && name[n - 1] == ']';
    if (n >= sizeof(plain)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    n -= (size_t)(optional + 2 * bracket);
    memcpy(plain, name + bracket, n);
    plain[n] = 0;
    int i = 0;
    for (AVFilterInOut *one = outs; one != NULL; one = one->next, i++) {
        if (one->name != NULL && strcmp(one->name, plain) == 0) {
            return map_end(t, o, one, i);
        }
    }
    int source, nth, found = 0;
    enum AVMediaType type;
    if (bracket || !read_spec(plain, &source, &type, &nth)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int32_t st = 0;
    for (int at = find_stream(t, source, type, nth, 0); at >= 0 && st == 0; at = nth >= 0 ? -1 : find_stream(t, source, type, -1, at + 1)) {
        st = map_stream(t, o, use_stream(t, source, at));
        found = 1;
    }
    return st == 0 && !found && !optional ? PION_FFMPEG_E_NO_STREAM : st;
}

// The streams of an output: those that are named; else all that the graph gives, and the best of each kind that it does
// not.
static int32_t map_output(transcode_t *t, tc_output_t *o, AVFilterInOut *outs) {
    const char *name = o->maps;
    int32_t st = 0;
    for (int i = 0; i < 2 + o->n_maps && st == 0; i++, name += strlen(name) + 1) {
        st = i < 2 ? 0 : map_named(t, o, outs, name);
    }
    if (o->n_maps == 0) {
        int kinds[2] = {0, 0}, i = 0;
        for (AVFilterInOut *one = outs; one != NULL && st == 0; one = one->next, i++) {
            if (one->filter_ctx == NULL && (t->n_outs == 1 || one->name == NULL)) {
                kinds[one->pad_idx == AVMEDIA_TYPE_AUDIO] = 1;
                st = map_end(t, o, one, i);
            }
        }
        for (int k = 0; k < 2 && st == 0; k++) {
            enum AVMediaType type = k == 0 ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO;
            int asked = k == 0 ? o->cfg[PION_FFMPEG_WCFG_VIDEO] != 0 : o->n_sounds > 0;
            if (kinds[k] || (o->stats != NULL && o->cfg[PION_FFMPEG_WCFG_PASS] == 1 && k == 1) ||
                (!asked && usual_codec(o->w->fmt, type) == AV_CODEC_ID_NONE)) {
                continue;
            }
            int32_t s = best_stream(t, type);
            st = s == PION_FFMPEG_E_NO_STREAM && !asked ? 0 : map_stream(t, o, s);
        }
    }
    return st == 0 && o->n_lanes == 0 ? PION_FFMPEG_E_NO_STREAM : st;
}

// Tags and chapters of the first input, below those of the caller.
static int32_t take_about(transcode_t *t, tc_output_t *o) {
    static const char *const OTHERS[] = {"creation_time", "company_name", "product_name", "product_version", "duration",
                                         "major_brand", "minor_version", "compatible_brands", "encoder"};
    AVFormatContext *fmt = o->w->fmt;
    AVDictionary *own = NULL;
    if (o->untagged) {
        return 0;
    }
    int rc = av_dict_copy(&own, t->sources[0].r->fmt->metadata, 0);
    for (size_t i = 0; i < COUNT(OTHERS) && rc >= 0; i++) {
        rc = av_dict_set(&own, OTHERS[i], NULL, 0);
    }
    rc = rc < 0 ? rc : av_dict_copy(&fmt->metadata, own, AV_DICT_DONT_OVERWRITE);
    av_dict_free(&own);
    const AVDictionaryEntry *one = NULL;
    while (rc >= 0 && (one = av_dict_get(fmt->metadata, "", one, AV_DICT_IGNORE_SUFFIX)) != NULL) {
        if (one->value[0] == 0) { // the caller wants none
            rc = av_dict_set(&fmt->metadata, one->key, NULL, 0);
            one = NULL;
        }
    }
    for (int i = 0; i < t->n_sources && rc >= 0 && fmt->nb_chapters == 0; i++) {
        const tc_source_t *c = &t->sources[i];
        for (unsigned k = 0; k < c->r->fmt->nb_chapters && rc >= 0; k++) {
            const AVChapter *in = c->r->fmt->chapters[k];
            int64_t most = c->end_us == PION_FFMPEG_UNKNOWN ? FAR_US : c->end_us - FFMAX(c->start_us, 0);
            int64_t from = near_us(in->start, in->time_base) - shift_of(c), to = near_us(in->end, in->time_base) - shift_of(c);
            from = FFMAX(from, 0);
            to = FFMIN(to, most);
            if (to <= from) {
                continue;
            }
            AVChapter *out = add_chapter(fmt, from, to);
            rc = out == NULL ? AVERROR(ENOMEM) : av_dict_copy(&out->metadata, in->metadata, 0);
        }
    }
    return rc < 0 ? status_of(rc) : 0;
}

static int32_t prepare_output_lanes(transcode_t *t, tc_output_t *o) {
    int32_t st = 0;
    int counts[2] = {0, 0}, marked[2] = {0, 0}, made[2] = {0, 0};
    for (int i = 0; i < o->n_lanes && st == 0; i++) {
        tc_lane_t *l = o->lanes[i];
        int sound = l->type == AVMEDIA_TYPE_AUDIO;
        st = sound ? prepare_sound(l, l->channels) : prepare_picture(l);
        if (st == 0) {
            counts[sound]++;
            made[sound] |= l->from < 0;
            marked[sound] |= (l->e.st->disposition & AV_DISPOSITION_DEFAULT) != 0;
        }
    }
    if (st != 0) {
        return st;
    }
    // Settings for what is not there would be left out without a word.
    int filters[2] = {o->maps[0] != 0, o->maps[strlen(o->maps) + 1] != 0};
    if ((o->cfg[PION_FFMPEG_WCFG_VIDEO] != 0 && counts[0] == 0) || o->n_sounds > FFMAX(counts[1], 0) ||
        (filters[0] && counts[0] == 0) || (filters[1] && counts[1] == 0) ||
        (o->stats != NULL && o->cfg[PION_FFMPEG_WCFG_PASS] == 1 && (counts[1] > 0 || counts[0] != 1))) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    if ((filters[0] && made[0]) || (filters[1] && made[1])) { // the graph is where to filter what comes out of it
        return PION_FFMPEG_E_BAD_ARG;
    }
    for (int i = 0; i < o->n_lanes; i++) { // of several, players start with the one that is marked
        int sound = o->lanes[i]->type == AVMEDIA_TYPE_AUDIO;
        if (counts[sound] > 1 && !marked[sound]) {
            o->lanes[i]->e.st->disposition |= AV_DISPOSITION_DEFAULT;
            marked[sound] = 1;
        }
    }
    writer_t *w = o->w;
    if (o->stats != NULL && o->cfg[PION_FFMPEG_WCFG_PASS] == 1) {
        w->measured = file_url(o->temp);
        int rc = w->measured == NULL ? AVERROR(ENOMEM) : file_create(o->temp);
        o->temp_made = rc >= 0;
        if (rc >= 0 && passes_of(o->lanes[0]->codec) == IN_TEXT) {
            rc = avio_open(&w->stats, w->measured, AVIO_FLAG_WRITE);
        } else if (rc >= 0) { // x264 makes its own: that was only to see that one can be there
            file_remove(o->temp);
        }
        return rc < 0 ? status_of(rc) : 0;
    }
    const char *names = o->subtitles;
    const int64_t *track = o->subtitles_cfg;
    for (int i = 0; i < (int)o->cfg[PION_FFMPEG_WCFG_SUBTITLES] && st == 0; i++) {
        w->n_subtitles = i + 1;
        st = open_subtitles(w, &w->subtitles[i], track, &names);
        track += PION_FFMPEG_SCFG_CELLS + 2 * track[PION_FFMPEG_SCFG_CUES];
    }
    st = st == 0 ? take_about(t, o) : st;
    int rc = st == 0 ? add_cover(w->fmt, &w->cover) : 0;
    st = rc < 0 ? status_of(rc) : st;
    return st == 0 ? extras_put(w->fmt, o->extras) : st;
}

static int32_t seek_sources(transcode_t *t) {
    for (int i = 0; i < t->n_sources; i++) {
        tc_source_t *c = &t->sources[i];
        int lead = -1;
        for (unsigned k = 0; k < c->r->fmt->nb_streams; k++) {
            int used = stream_at(t, i, (int)k) != NULL;
            AVStream *st = c->r->fmt->streams[k];
            st->discard = used ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
            if (used && (lead < 0 || (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                                      c->r->fmt->streams[lead]->codecpar->codec_type != AVMEDIA_TYPE_VIDEO))) {
                lead = (int)k;
            }
        }
        c->offset_us = -shift_of(c);
        c->last_us = AV_NOPTS_VALUE;
        if (lead >= 0 && c->start_us > 0) {
            int rc = go_near(c->r, lead, c->start_us);
            if (rc < 0) {
                return status_of(rc);
            }
        }
        int64_t length = c->r->fmt->duration == AV_NOPTS_VALUE ? 0 : av_clip64(c->r->fmt->duration, 0, FAR_US);
        length = c->end_us == PION_FFMPEG_UNKNOWN ? length : length == 0 ? c->end_us : FFMIN(length, c->end_us);
        length = lead < 0 ? 0 : FFMAX(length - FFMAX(c->start_us, 0), 0);
        t->total_us = strstr(t->names, "concat") != NULL ? clamp_us(t->total_us + length) : FFMAX(t->total_us, length);
    }
    return 0;
}

static void free_thread(transcode_t *t) {
    transcode_free(t);
#if defined(PION_FFMPEG_TESTING)
    __atomic_sub_fetch(&g_tc_left, 1, __ATOMIC_RELEASE);
#endif
}

// `at` NULL: nobody waits for its end.
#if defined(_WIN32)
static DWORD WINAPI read_main(void *arg) { return read_thread(arg), 0; }
static DWORD WINAPI filter_main(void *arg) { return filter_thread(arg), 0; }
static DWORD WINAPI free_main(void *arg) { return free_thread(arg), 0; }
static int start_thread(HANDLE *at, LPTHREAD_START_ROUTINE run, transcode_t *t) {
    HANDLE h = CreateThread(NULL, 0, run, t, 0, NULL);
    if (at != NULL) {
        *at = h;
    } else if (h != NULL) {
        CloseHandle(h);
    }
    return h != NULL;
}
#else
static void *read_main(void *arg) { return read_thread(arg), NULL; }
static void *filter_main(void *arg) { return filter_thread(arg), NULL; }
static void *free_main(void *arg) { return free_thread(arg), NULL; }
static int start_thread(pthread_t *at, void *(*run)(void *), transcode_t *t) {
    pthread_attr_t a;
    pthread_t own;
    if (pthread_attr_init(&a) != 0) {
        return 0;
    }
    int ok = pthread_attr_setstacksize(&a, 2 << 20) == 0 && // some systems give 128 KiB
             (at != NULL || pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED) == 0) &&
             pthread_create(at != NULL ? at : &own, &a, run, t) == 0;
    pthread_attr_destroy(&a);
    return ok;
}
#endif

static int32_t transcode_start(transcode_t *t, int n_files) {
    AVFilterInOut *outs = NULL;
    const char *graph = t->names;
    t->pkt = av_packet_alloc();
    int32_t st = t->pkt == NULL ? PION_FFMPEG_E_NOMEM : read_files(&t->files, graph + strlen(graph) + 1, n_files);
    if (st == 0 && graph[0] != 0) {
        st = read_graph(t, graph, &outs);
    }
    for (int i = 0; i < t->n_outs && st == 0; i++) {
        st = map_output(t, t->outs[i], outs);
    }
    for (const AVFilterInOut *one = outs; one != NULL && st == 0; one = one->next) {
        st = one->filter_ctx == NULL ? PION_FFMPEG_E_BAD_GRAPH : 0; // nobody takes it
    }
    for (AVFilterInOut *one = outs; one != NULL; one = one->next) {
        one->filter_ctx = NULL;
    }
    avfilter_inout_free(&outs);
    for (int i = 0; i < t->n_outs && st == 0; i++) {
        st = prepare_output_lanes(t, t->outs[i]);
    }
    st = st == 0 ? seek_sources(t) : st;
    if (st == 0 && start_thread(&t->threads_at[0], read_main, t)) {
        t->running = 1;
        t->running += start_thread(&t->threads_at[1], filter_main, t);
    }
    return st != 0 ? st : t->running == 2 ? 0 : AVERROR(EAGAIN);
}

// ---------------------------------------------------------------------------------------------
// Entry points
// ---------------------------------------------------------------------------------------------

int64_t pion_ffmpeg_transcode_open(int32_t threads) {
    int32_t st = threads < 0 || threads > 1024 ? PION_FFMPEG_E_BAD_ARG : begin();
    transcode_t *t = st != 0 ? NULL : calloc(1, sizeof(*t));
    if (t == NULL) {
        return st != 0 ? st : PION_FFMPEG_E_NOMEM;
    }
    t->threads = threads;
    t->wanted = -1;
    if (!pion_ffmpeg_lock_init(&t->lock)) {
        free(t);
        return PION_FFMPEG_E_NOMEM;
    }
    if (!pion_ffmpeg_cond_init(&t->cond)) {
        pion_ffmpeg_lock_free(&t->lock);
        free(t);
        return PION_FFMPEG_E_NOMEM;
    }
    int64_t h = publish(t, PION_FFMPEG_SLOT_TRANSCODE);
    if (h <= 0) {
        transcode_free(t);
    }
    return h;
}

static int32_t add_input(transcode_t *t, const char *path, const uint8_t *data, int64_t data_len, int64_t start_us, int64_t end_us,
                         const char *input, int64_t input_len) {
    tc_source_t *more = realloc(t->sources, ((size_t)t->n_sources + 1) * sizeof(*more));
    if (more == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    t->sources = more;
    tc_source_t *c = &more[t->n_sources++];
    memset(c, 0, sizeof(*c));
    c->start_us = start_us;
    c->end_us = end_us;
    char *url = NULL;
    if (path != NULL) {
        url = file_url(path);
    } else {
        c->mem = malloc((size_t)data_len + 1);
        if (c->mem != NULL && data_len > 0) {
            memcpy(c->mem, data, (size_t)data_len);
        }
    }
    int32_t st = url == NULL && c->mem == NULL ? PION_FFMPEG_E_NOMEM : input_len > 0 ? input_learn(input, input_len, &c->input) : 0;
    st = st == 0 ? open_source(url, c->mem, data_len, c->input, &c->r) : st;
    av_free(url);
    if (st == 0) {
        c->r->threads = t->threads;
        c->r->uncut = 1;
        c->r->fmt->interrupt_callback = (AVIOInterruptCB){tc_is_over, t};
    }
    return st;
}

int32_t pion_ffmpeg_transcode_input(int64_t h, const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                                    int64_t start_us, int64_t end_us, const char *input, int64_t input_len) {
    if ((path != NULL ? !is_text(path, path_len) || path_len == 0 : data == NULL || data_len < 0) || input_len < 0 ||
        (input == NULL && input_len > 0) || start_us < 0 || start_us > FAR_US ||
        (end_us != PION_FFMPEG_UNKNOWN && (end_us <= start_us || end_us > FAR_US))) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    int32_t st = t->started || t->over ? PION_FFMPEG_E_STATE : t->n_sources >= PION_FFMPEG_MAX_INPUTS ? PION_FFMPEG_E_LIMIT : 0;
    if (st == 0) {
        st = add_input(t, path, data, data_len, start_us, end_us, input, input_len);
        t->over = st != 0;
    }
    release(s);
    return st;
}

static int32_t check_tc_cfg(const int64_t *c) {
    if (c == NULL || c[PION_FFMPEG_WCFG_THREADS] < 0 || c[PION_FFMPEG_WCFG_THREADS] > 1024 || c[PION_FFMPEG_WCFG_TRACKS] < 0 ||
        c[PION_FFMPEG_WCFG_SUBTITLES] < 0 || c[PION_FFMPEG_WCFG_VTAGS] < 0 || c[PION_FFMPEG_WCFG_WIDTH] < 0 ||
        c[PION_FFMPEG_WCFG_HEIGHT] < 0 || c[PION_FFMPEG_WCFG_FPS_NUM] < 0 || c[PION_FFMPEG_WCFG_FPS_NUM] > INT32_MAX ||
        (c[PION_FFMPEG_WCFG_FPS_NUM] > 0 && (c[PION_FFMPEG_WCFG_FPS_DEN] <= 0 || c[PION_FFMPEG_WCFG_FPS_DEN] > INT32_MAX ||
                                             c[PION_FFMPEG_WCFG_FPS_NUM] / c[PION_FFMPEG_WCFG_FPS_DEN] > 1000)) ||
        c[PION_FFMPEG_WCFG_VBITRATE] < 0 || c[PION_FFMPEG_WCFG_DEEP] != 0 || c[PION_FFMPEG_WCFG_TRANSFER] != 0 ||
        has_light(c, PION_FFMPEG_WCFG_LIGHT, PION_FFMPEG_WCFG_PASS) || c[PION_FFMPEG_WCFG_PASS] < 0 || c[PION_FFMPEG_WCFG_PASS] > 2 ||
        (c[PION_FFMPEG_WCFG_VIDEO] == 0 && (c[PION_FFMPEG_WCFG_PASS] != 0 || c[PION_FFMPEG_WCFG_VTAGS] != 0)) ||
        (c[PION_FFMPEG_WCFG_PASS] != 0 && c[PION_FFMPEG_WCFG_VBITRATE] <= 0) ||
        (c[PION_FFMPEG_WCFG_PASS] == 1 && (c[PION_FFMPEG_WCFG_TRACKS] != 0 || c[PION_FFMPEG_WCFG_SUBTITLES] != 0))) {
        return PION_FFMPEG_E_BAD_ARG; // what the pictures are the film says, not the caller
    }
    if (c[PION_FFMPEG_WCFG_TRACKS] > PION_FFMPEG_MAX_TRACKS || c[PION_FFMPEG_WCFG_SUBTITLES] > PION_FFMPEG_MAX_TRACKS ||
        c[PION_FFMPEG_WCFG_VTAGS] > PION_FFMPEG_MAX_TAGS ||
        !size_ok(FFMAX(c[PION_FFMPEG_WCFG_WIDTH], 1), FFMAX(c[PION_FFMPEG_WCFG_HEIGHT], 1))) {
        return PION_FFMPEG_E_LIMIT;
    }
    const int64_t *a = c + PION_FFMPEG_WCFG_CELLS;
    for (int64_t i = 0; i < c[PION_FFMPEG_WCFG_TRACKS]; i++, a += PION_FFMPEG_ACFG_CELLS) {
        if (a[PION_FFMPEG_ACFG_RATE] < 0 || a[PION_FFMPEG_ACFG_RATE] > PION_FFMPEG_MAX_RATE || a[PION_FFMPEG_ACFG_CHANNELS] < 0 ||
            a[PION_FFMPEG_ACFG_CHANNELS] > PION_FFMPEG_MAX_CHANNELS || a[PION_FFMPEG_ACFG_BITRATE] < 0 ||
            a[PION_FFMPEG_ACFG_TAGS] < 0 || a[PION_FFMPEG_ACFG_FLOAT] != 0) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        if (a[PION_FFMPEG_ACFG_TAGS] > PION_FFMPEG_MAX_TAGS) {
            return PION_FFMPEG_E_LIMIT;
        }
    }
    int64_t cues = 0;
    for (int64_t i = 0; i < c[PION_FFMPEG_WCFG_SUBTITLES]; i++) {
        int64_t n = a[PION_FFMPEG_SCFG_CUES];
        if (n < 0 || a[PION_FFMPEG_SCFG_TAGS] < 0) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        if (n > PION_FFMPEG_MAX_CUES - cues || a[PION_FFMPEG_SCFG_TAGS] > PION_FFMPEG_MAX_TAGS) {
            return PION_FFMPEG_E_LIMIT;
        }
        cues += n;
        a += PION_FFMPEG_SCFG_CELLS;
        for (int64_t k = 0; k < n; k++, a += 2) {
            if (a[0] < 0 || a[1] <= a[0] || a[1] > FAR_US / 2) {
                return PION_FFMPEG_E_BAD_ARG;
            }
        }
    }
    return 0;
}

static int64_t cfg_cells(const int64_t *c) {
    const int64_t *a = c + PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS * c[PION_FFMPEG_WCFG_TRACKS];
    for (int64_t i = 0; i < c[PION_FFMPEG_WCFG_SUBTITLES]; i++) {
        a += PION_FFMPEG_SCFG_CELLS + 2 * a[PION_FFMPEG_SCFG_CUES];
    }
    return a - c;
}

static int64_t count_nuls(const char *s, int64_t len) {
    int64_t n = 0;
    for (int64_t i = 0; i < len; i++) {
        n += s[i] == 0;
    }
    return n;
}

static int32_t output_start(tc_output_t *o, const char *path, const about_t *about) {
    writer_t *w = o->w;
    const int64_t *cfg = o->cfg;
    const char *names = o->names, *format = next_name(&names), *options = next_name(&names);
    w->pkt = av_packet_alloc();
    if (w->pkt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = avformat_alloc_output_context2(&w->fmt, NULL, format[0] != 0 ? format : NULL, path);
    if (rc < 0) {
        return status_of(rc);
    }
    if ((w->fmt->oformat->flags & AVFMT_NOFILE) != 0) {
        return PION_FFMPEG_E_BAD_ARG; // it makes files of its own, or none
    }
    w->fmt->interrupt_callback = (AVIOInterruptCB){tc_is_closed, o->t};
    w->fmt->max_delay = 700000; // MPEG streams give their decoder that long to fill up; the caller's options go over it
    av_opt_set_int(w->fmt, "preload", 500000, AV_OPT_SEARCH_CHILDREN);
    int32_t st = set_container(w->fmt, options, cfg[PION_FFMPEG_WCFG_INDEX_FIRST] != 0, w->outlet != NULL);
    st = st == 0 && w->outlet != NULL ? outlet_prepare(w->fmt) : st;
    o->video_encoder = next_name(&names);
    o->pixel_format = next_name(&names);
    o->video_options = next_name(&names);
    o->stats = cfg[PION_FFMPEG_WCFG_PASS] != 0 ? next_name(&names) : NULL;
    st = st == 0 && o->stats != NULL && o->stats[0] == 0 ? PION_FFMPEG_E_BAD_ARG : st;
    path = cfg[PION_FFMPEG_WCFG_PASS] == 1 ? o->stats : path; // the statistics are the file then
    if (st == 0 && path != NULL) {
        o->path = av_strdup(path);
        o->temp = av_asprintf("%s.%08x%08x.part", path, (unsigned)av_get_random_seed(), (unsigned)av_get_random_seed());
        st = o->path == NULL || o->temp == NULL ? PION_FFMPEG_E_NOMEM : file_special(path) ? PION_FFMPEG_E_BAD_ARG : 0;
    }
    st = st == 0 ? next_tags(&names, cfg[PION_FFMPEG_WCFG_VTAGS], &o->video_tags) : st;
    const int64_t *track = cfg + PION_FFMPEG_WCFG_CELLS;
    o->sounds = calloc((size_t)cfg[PION_FFMPEG_WCFG_TRACKS] + 1, sizeof(*o->sounds));
    st = st == 0 && o->sounds == NULL ? PION_FFMPEG_E_NOMEM : st;
    for (; st == 0 && o->n_sounds < (int)cfg[PION_FFMPEG_WCFG_TRACKS]; track += PION_FFMPEG_ACFG_CELLS) {
        tc_sound_t *a = &o->sounds[o->n_sounds++];
        a->cfg = track;
        a->encoder = next_name(&names);
        a->options = next_name(&names);
        st = next_tags(&names, track[PION_FFMPEG_ACFG_TAGS], &a->tags);
    }
    o->subtitles = names;
    o->subtitles_cfg = track;
    return st == 0 ? describe(w->fmt, about, &w->cover) : st;
}

static void *copy_of(const void *from, size_t n) {
    void *to = malloc(n);
    if (to != NULL) {
        memcpy(to, from, n);
    }
    return to;
}

int32_t pion_ffmpeg_transcode_output(void *extras, int64_t h, const char *path, int64_t path_len, int64_t outlet, const char *names,
                                     int64_t names_len, const int64_t *cfg, const char *maps, int64_t maps_len, const char *text,
                                     int64_t text_len, const int64_t *cells, const uint8_t *cover, int64_t cover_len, int32_t flags) {
    extras_t *x = extras;
    outlet_t *to = NULL;
    // Whoever waits at an outlet hears of every refusal, so it is taken first.
    int32_t st = outlet != 0 ? outlet_take(outlet, &to) : 0;
    about_t about = {text, text_len, cells, cover, cover_len, NULL};
    st = st == 0 ? check_tc_cfg(cfg) : st;
    st = st == 0 ? check_about(&about) : st;
    int measures = st == 0 && cfg[PION_FFMPEG_WCFG_PASS] == 1;
    if (st == 0 && ((path != NULL && (!is_text(path, path_len) || path_len == 0 || to != NULL || measures || file_special(path))) ||
                    (path == NULL && to == NULL && !measures) || names == NULL || names_len <= 0 || names[names_len - 1] != 0 ||
                    maps == NULL || maps_len < 2 || maps[maps_len - 1] != 0 || count_nuls(names, names_len) != count_names(cfg) ||
                    count_nuls(maps, maps_len) < 2 || (flags & ~PION_FFMPEG_OUTPUT_UNTAGGED) != 0 || (path == NULL && names[0] == 0) ||
                    (to != NULL && cfg[PION_FFMPEG_WCFG_INDEX_FIRST] != 0))) {
        st = PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = st == 0 ? acquire(h, PION_FFMPEG_SLOT_TRANSCODE) : NULL;
    st = st == 0 && s == NULL ? PION_FFMPEG_E_BAD_HANDLE : st;
    transcode_t *t = s != NULL ? s->obj : NULL;
    tc_output_t *o = NULL;
    if (st == 0) {
        st = t->started || t->over ? PION_FFMPEG_E_STATE : t->n_outs == PION_FFMPEG_MAX_OUTPUTS ? PION_FFMPEG_E_LIMIT : 0;
    }
    for (int i = 0; st == 0 && path != NULL && i < t->n_outs; i++) { // the second would take the place of the first
        st = t->outs[i]->path != NULL && strcmp(t->outs[i]->path, path) == 0 ? PION_FFMPEG_E_BAD_ARG : 0;
    }
    if (st == 0) {
        o = calloc(1, sizeof(*o));
        st = o == NULL || (o->w = calloc(1, sizeof(*o->w))) == NULL ? PION_FFMPEG_E_NOMEM : 0;
    }
    if (st == 0) {
        o->t = t;
        o->w->outlet = to;
        to = NULL;
        o->extras = x;
        x = NULL;
        o->cfg = copy_of(cfg, (size_t)cfg_cells(cfg) * sizeof(*cfg));
        o->names = copy_of(names, (size_t)names_len);
        o->maps = copy_of(maps, (size_t)maps_len);
        o->n_maps = (int)count_nuls(maps, maps_len) - 2;
        o->untagged = (flags & PION_FFMPEG_OUTPUT_UNTAGGED) != 0;
        st = o->cfg == NULL || o->names == NULL || o->maps == NULL ? PION_FFMPEG_E_NOMEM : output_start(o, path, &about);
    }
    if (t != NULL && o != NULL && o->w != NULL && st == 0) {
        pion_ffmpeg_lock(&t->lock);
        t->outs[t->n_outs++] = o;
        pion_ffmpeg_unlock(&t->lock);
        o = NULL;
    }
    if (t != NULL) {
        t->over |= st != 0;
        release(s);
    }
    output_free(o);
    outlet_over(to, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_STATE);
    outlet_drop(to);
    extras_free(&x);
    return st;
}

int32_t pion_ffmpeg_transcode_start(int64_t h, const char *names, int64_t names_len, int32_t n_files) {
    int64_t n = 0;
    if (names == NULL || names_len <= 0 || names[names_len - 1] != 0 || n_files < 0 || (n = count_nuls(names, names_len)) != n_files + 1 ||
        strlen(names) > PION_FFMPEG_MAX_GRAPH) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    int32_t st = t->started || t->over ? PION_FFMPEG_E_STATE : t->n_sources == 0 || t->n_outs == 0 ? PION_FFMPEG_E_BAD_ARG : 0;
    if (st == 0) {
        t->started = 1;
        t->names = copy_of(names, (size_t)names_len);
        st = t->names == NULL ? PION_FFMPEG_E_NOMEM : transcode_start(t, n_files);
        if (st != 0) {
            tc_fail(t);
        }
    }
    release(s);
    return st;
}

int32_t pion_ffmpeg_transcode_step(int64_t h, int32_t budget_ms, int64_t *info) {
    if (info == NULL || budget_ms < 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    memset(info, 0, 3 * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    int32_t st = t->complete ? 0 : t->over || !t->started ? PION_FFMPEG_E_STATE : 1;
    if (st == 1) {
        int64_t until = now_us() + (int64_t)budget_ms * 1000;
        for (int i = 0; i < t->n_outs && st == 1; i++) {
            int32_t room = outlet_room(t->outs[i]->w->outlet);
            st = room < 0 ? room : 1;
        }
        int full = 0;
        while (st == 1 && !full) {
            st = tc_step_one(t, until);
            if (tc_is_over(t) || now_us() >= until) {
                break;
            }
            for (int i = 0; i < t->n_outs; i++) {
                full |= outlet_is_full(t->outs[i]->w->outlet);
            }
        }
        st = st == AVERROR(EAGAIN) ? 1 : st;
        t->complete = t->over = st == 0;
    }
    int closed = st != 0 && tc_is_closed(t);
    if (st == TC_DAMAGE) {
        st = AVERROR_INVALIDDATA;
    } else if (st < 0 && !t->over) {
        tc_fail(t);
    }
    info[0] = t->done_us;
    info[1] = t->complete ? t->done_us : FFMAX(t->total_us, t->done_us);
    for (int i = 0; i < t->n_outs; i++) {
        info[2] += output_bytes(t->outs[i]);
    }
    release(s);
    return closed ? PION_FFMPEG_E_BAD_HANDLE : st;
}

// Only pins it, as the next one: a step may be waiting.
int32_t pion_ffmpeg_transcode_stop(int64_t h) {
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    pion_ffmpeg_lock(&t->lock);
    a_store64(&t->stopped, 1);
    pion_ffmpeg_cond_broadcast(&t->cond);
    pion_ffmpeg_unlock(&t->lock);
    unpin(s);
    return 0;
}

int32_t pion_ffmpeg_transcode_close(int64_t h) {
    int32_t rc = 0;
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s != NULL) {
        transcode_t *t = s->obj;
        pion_ffmpeg_lock(&t->lock);
        a_store64(&t->closed, 1);
        a_store64(&t->quit, 1);
        pion_ffmpeg_cond_broadcast(&t->cond);
        int n = t->n_outs;
        pion_ffmpeg_unlock(&t->lock);
        for (int i = 0; i < n; i++) {
            outlet_over(t->outs[i]->w->outlet, PION_FFMPEG_E_OUTLET_BROKEN, PION_FFMPEG_E_BAD_HANDLE);
        }
        unpin(s);
    }
    transcode_t *t = unpublish(h, PION_FFMPEG_SLOT_TRANSCODE, &rc);
    if (t != NULL && t->started && !t->complete) {
        tc_fail(t); // no thread, no input and no file is left
        // Encoders with threads finish the pictures they began before they go: libx264 takes a third of a second.
#if defined(PION_FFMPEG_TESTING)
        __atomic_add_fetch(&g_tc_left, 1, __ATOMIC_RELEASE);
#endif
        if (start_thread(NULL, free_main, t)) {
            return rc;
        }
        free_thread(t);
        return rc;
    }
    transcode_free(t);
    return rc;
}

#endif
