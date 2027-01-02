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
#if defined(PION_FFMPEG_TESTING)
#define TC_AHEAD    (INT64_C(2) << 20)   // smaller in tests so wait-for-room is exercised without 58 MiB of rawvideo
#else
#define TC_AHEAD    (INT64_C(32) << 20)  // packets held for other streams; beyond, only what is wanted is read
#endif
#define TC_HELD     (INT64_C(512) << 20) // beyond that a file is too badly interleaved
#define TC_DAMAGE   2                    // a word between functions here, no status
#define TC_CUT      3                    // another: an input gives no more though it is not at its end
#define TC_KEEP     " breaks off before its end; `stop`, and the steps after it, keep what came"
#define TC_MAX_DUPS (30 * 108000)        // one picture is not shown again more often
#define TC_LEAD_US  1000000              // what is copied is read this far ahead of the encoders
#define TC_EARLY_US 2000000              // sound that belongs to a keyframe may come this long before it

enum { SYNC_EACH, SYNC_VARIABLE, SYNC_CONSTANT, SYNC_CONSTANT_LATE }; // the last: without pictures before the first

// A stream of an input that is decoded, copied, or both.
typedef struct tc_stream {
    int source;
    AVStream *st;
    AVCodecContext *ctx; // NULL: only copied
    int users; // the filter thread's: how many ends of graphs still take from it

    // The reading thread's.
    packets_t packets;
    int taken; // of them
    int flushed, unwrapped;
    int hurt, broken, whole; // the decoder refused this packet; what it said of the first one; it has given a frame
    int hw_active, hw_asked; // whether it is a chip that decodes, `by_chip`
    hw_keep_t hw_keep;
    undated_t undated;
#if defined(PION_FFMPEG_TESTING)
    int hw_got;
#endif
    int64_t dts, next_dts; // us, as the input goes on by itself
    int64_t last_pts, lasts, resample; // of the last frame, in `tick`
    AVRational tick;
    int rate;
    int copying, begun, passed; // somebody still copies it; its first packet went out; and one shown behind that
    int is_seen;                // of a video that is copied: one of its pictures is shown in the clip
    opening_t opening;          // of a video that is copied `apart`, ...
    int64_t on, left;           // ... and the picture that is shown at its 0 though it began before that, or a little later (see `part_t`)
    edit_t edit;                // of a video that is copied
    lag_t lag;                  // of any, ...
    rest_t rest;                // ... and what is known of it in a source that is `apart`
    int64_t read_us;            // when its last packet is decoded (see `is_past`)
    int64_t key_us, last_key;   // when that is shown, and the latest one
    int seen_vis, past_end, in_new_edit, tail_lost; // MOV video copy: edit and tail state
    int64_t vis0_ts, in_dts, clip_pos;
    int64_t tail_dts, tail_bytes;
    packets_t tail;             // MOV video copy: trailing AV_PKT_FLAG_DISCARD packets held until needed
    vis_pos_t vis;              // lazy visible-position table for MOV edit checks

    // Under the lock.
    AVFrame *frames[TC_BLOCKS];
    int first, n;
    int by_chip; // the frames that come in a device's memory
    int asked; // how often: the second time on it is worth working ahead
    int ended; // nothing comes behind the frames
    int over;  // nobody wants any more
    int ran_out; // somebody did when nothing came any more
    int64_t end_pts;
    AVRational end_tick;
} tc_stream_t;

typedef struct tc_source {
    reader_t *r;
    uint8_t *mem;
    input_t *input;
    int64_t start_us, end_us; // UNKNOWN: to its end
    int64_t asked_us;         // where the caller wants it to start, before a copy moved it
    int hide;                 // the copied streams may begin earlier, for the player to skip
    int hide_lead;            // source edit list hides opening keyframe; keep it hidden in MP4/MOV
    opening_t key;            // the one to begin with when skipping an earlier edit's tail
    int hidden_start;         // the keyframe at `start_us` is hidden, but nothing else was found
    int skip_video;           // cut falls wholly inside permanently-hidden leading pictures; keep sound only
    int apart;                // several videos are copied: each has an `opening` of its own, but what is above is `lead`'s
    int64_t copy_seek_us;     // where to seek when hide_lead or apart is set
    int hardware;             // 1: offer hardware decoding (and zero-copy GPU path when compatible)
    int no_crop;              // 1: leave codec & container conformance cropping unapplied (`-apply_cropping 0`)
    int lead;                 // the stream of pictures that is copied, or -1
    int moved;                // looking for its keyframe has read some
    int waits;                // of an address: the keyframe it starts with has not come yet
    int passed;               // but a picture before it has
    packets_t early;          // what came of the other streams meanwhile
    int64_t early_bytes;
    int over;                 // the reading thread's, as those below
    int copying;              // so many streams still are
    int64_t at_us;            // how far it is read
    int64_t offset_us, jump_us, last_us;
} tc_source_t;

struct tc_output;

// A stream of an output.
typedef struct tc_lane {
    struct tc_output *out;
    enum AVMediaType type;
    int nth; // of its kind
    encoder_t e;
    const AVCodec *codec;
    int from; // the stream it is, or -1: a graph made it
    int copied; // its packets go round the decoder
    AVCodecContext *cues; // of subtitles that the container has in a form of its own: what reads them

    // How it leaves the graph. What is 0 or NONE is free; it is fixed once the graph ran, so that a change in the input
    // does not reach the encoder.
    int width, height, format, matrix, range, rate, channels, fixed;
    AVChannelLayout layout;
    int palette;
    const AVCodecHWConfig *hw;
    int hw_sw_format; // sw_format of hw_frames_ctx when `format` is a hardware pixel format
    const void *hw_frames_data; // filter_thread-only: first hw_frames_ctx->data fixed for this lane
    int hw_zero_copy;

    // The filter thread's.
    int sync, variable, timed, came, ended;
    AVRational fps, tick; // read by the encoding one behind the first frame
    int64_t next_pts, number;
    AVFrame *last;
    int64_t again[3]; // how often the last pictures were shown once more
    int dropped;
    int dropped_key;

    // The encoding thread's.
    AVFrame *surface;
    int opened, done;
    AVFrame **blocks; // of sound, until there are as many samples as the encoder takes
    int n_blocks, cap_blocks, cut;
    int64_t samples;
    int64_t last_dts, clip_dts, perm_pts, clip_pos;
    int mov_copy, crossed, seen_vis;
    packets_t ends; // as in `lane_t`
    int64_t end;    // where all is over that is shown, in ticks of the output
    int turn; // as in `lane_t`
    stsd_lane_t stsd; // as in `lane_t`
    int gave; // the encoder gave something
    AVDictionary *late; // options of the caller's that only opening the encoder can judge
    int64_t at_us;   // how far the encoder is
    int64_t came_us; // how far what came for it goes
    int64_t rescale; // `av_rescale_delta`'s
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
    AVBufferRef *like_hw_frames;
    int like_sw_fmt;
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
    int hw_mode, hw_failed, hw_scale;
    int over, waits;
    char *text_own;
} tc_graph_t;

enum { TC_FRAME, TC_SHAPE, TC_END }; // SHAPE: there is no frame, only what one would look like

typedef struct tc_item {
    AVFrame *frame;
    tc_lane_t *to;
    int kind, bits;
} tc_item_t;

// A packet for a stream that is copied; NULL: its end.
typedef struct tc_copy {
    AVPacket *pkt;
    tc_lane_t *to;
} tc_copy_t;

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
    int64_t total_us;
    AVBufferRef *hw_devs[16];
    int cuda_alone; // `wants_nvidia`
    int hw_decode, hw_scale, hw_encode, hw_zero_copy;

    pion_ffmpeg_lock_t lock;
    pion_ffmpeg_cond_t cond;
    int wanted; // a stream, or -1
    tc_item_t items[TC_BLOCKS];
    int first, n, pictures;
    tc_copy_t *copies; // from `copies_first` to `copies_end`
    int copies_first, copies_end, copies_cap;
    int64_t copies_bytes;
    int copying;      // so many streams of outputs still get packets
    int64_t paced_us; // how far the slowest encoder is
    int32_t lost;     // why the reading thread gave up
    why_t lost_why;   // what it knows of that
    bsf_why_t lost_bsf;
    int32_t cut;      // why an input gives no more; what came before is still worth keeping
    int cut_at;       // the source that breaks off, when that is the reason
    int looked;       // whether one does
    int damage;       // a decoder refused a packet, and no step has said so yet
    lost_text_t text; // what its filters drew; the filtering thread writes it, under `lock`
    int letters;      // one of the subtitles that no font has ends the film; set before the threads start
    int filter_ended; // nothing comes behind the items; `status` says why
    why_t why;        // what the filtering thread knows of `status`, for the thread that calls `step`
    bsf_why_t bsf;
    int32_t status;
    volatile uint64_t quit, stopped, closed;
    int drained; // all that an address gave before `stop` is encoded
    int running;
    pion_ffmpeg_thread_t threads_at[2];
} transcode_t;

#if defined(PION_FFMPEG_TESTING)
static int g_tc_left; // those that `close` left to a thread
int pion_ffmpeg_transcode_left(void) { return __atomic_load_n(&g_tc_left, __ATOMIC_ACQUIRE); }
static int g_tc_hw_fail_at = -1;
void pion_ffmpeg_test_tc_hw_fails(int frame) { __atomic_store_n(&g_tc_hw_fail_at, frame, __ATOMIC_RELEASE); }
static int tc_hw_should_fail(tc_stream_t *s) {
    int at = __atomic_load_n(&g_tc_hw_fail_at, __ATOMIC_ACQUIRE);
    int n = s->hw_got++;
    if (at >= 0 && n == at) {
        __atomic_store_n(&g_tc_hw_fail_at, -1, __ATOMIC_RELEASE);
        return 1;
    }
    return 0;
}
#else
static int tc_hw_should_fail(tc_stream_t *s) {
    (void)s;
    return 0;
}
#endif

static int tc_is_hw_fmt(int fmt) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(fmt);
    return d != NULL && (d->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0;
}

static int tc_is_hw_frame(const AVFrame *f) { return f != NULL && f->hw_frames_ctx != NULL && tc_is_hw_fmt(f->format); }

static int tc_frame_sw_fmt(const AVFrame *f) {
    if (!tc_is_hw_frame(f)) {
        return f != NULL ? f->format : AV_PIX_FMT_NONE;
    }
    const AVHWFramesContext *hw = (const AVHWFramesContext *)(const void *)f->hw_frames_ctx->data;
    return hw != NULL ? hw->sw_format : AV_PIX_FMT_NONE;
}

static enum AVHWDeviceType tc_hw_dev_type_for_fmt(int fmt) {
    if (fmt == AV_PIX_FMT_VIDEOTOOLBOX) {
        return AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
    }
    if (fmt == AV_PIX_FMT_CUDA) {
        return AV_HWDEVICE_TYPE_CUDA;
    }
    if (fmt == AV_PIX_FMT_VAAPI) {
        return AV_HWDEVICE_TYPE_VAAPI;
    }
    return AV_HWDEVICE_TYPE_NONE;
}

static AVBufferRef *tc_get_hw_device(void *opaque, enum AVHWDeviceType type) {
    transcode_t *t = opaque;
    if (type <= AV_HWDEVICE_TYPE_NONE || (int)type >= (int)COUNT(t->hw_devs) || (t->cuda_alone && type != AV_HWDEVICE_TYPE_CUDA)) {
        return NULL;
    }
    pion_ffmpeg_lock(&t->lock);
    AVBufferRef *ref = t->hw_devs[type] != NULL ? av_buffer_ref(t->hw_devs[type]) : NULL;
    pion_ffmpeg_unlock(&t->lock);
    if (ref != NULL) {
        return ref;
    }
    AVBufferRef *fresh = NULL;
    if (av_hwdevice_ctx_create(&fresh, type, NULL, NULL, 0) < 0) {
        return NULL;
    }
    pion_ffmpeg_lock(&t->lock);
    if (t->hw_devs[type] == NULL) {
        t->hw_devs[type] = av_buffer_ref(fresh);
    } else {
        av_buffer_unref(&fresh);
        fresh = av_buffer_ref(t->hw_devs[type]);
    }
    pion_ffmpeg_unlock(&t->lock);
    return fresh;
}

// Whether a chip encodes the pictures of `c`, which is open. FFmpeg marks its encoders for that, but behind two kinds of them
// there may be software of the system instead. Neither system is ever asked for both at once, so the options say which one it
// is: of a Mac `open_either` takes one of the two, of Windows FFmpeg the encoders of its graphics cards or its own software.
static int chip_encodes(const AVCodecContext *c, const AVCodec *codec) {
    const char *kind = strrchr(codec->name, '_');
    int64_t said = 0;
    if (kind != NULL && strcmp(kind, "_mf") == 0) {
        return av_opt_get_int(c->priv_data, "hw_encoding", 0, &said) >= 0 && said != 0;
    }
#if defined(__APPLE__) && TARGET_OS_OSX
    if (kind != NULL && strcmp(kind, "_videotoolbox") == 0) {
        return !is_apples_software(c, codec);
    }
#endif
    return (codec->capabilities & (AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_HYBRID)) != 0 || avcodec_get_hw_config(codec, 0) != NULL;
}

static int tc_encoder_takes_hw(const AVCodecContext *c, const AVCodec *codec, int hw_fmt) {
    if (codec == NULL || !tc_is_hw_fmt(hw_fmt)) {
        return 0;
    }
    const AVCodecHWConfig *hw = NULL;
    for (int i = 0; (hw = avcodec_get_hw_config(codec, i)) != NULL; i++) {
        if (hw->pix_fmt == hw_fmt && (hw->methods & AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX) != 0) {
            return 1;
        }
    }
    const enum AVPixelFormat *formats = SUPPORTED(c, codec, AV_CODEC_CONFIG_PIX_FORMAT, pix_fmts);
    for (const enum AVPixelFormat *p = formats; p != NULL && *p != AV_PIX_FMT_NONE; p++) {
        if (*p == hw_fmt) {
            return 1;
        }
    }
    return 0;
}

static int tc_leave_device(transcode_t *t, tc_stream_t *s) {
    if (!s->hw_active || s->hw_keep.gap || s->hw_keep.n == 0) {
        return 0;
    }
    AVCodecContext *c = NULL;
    if (new_decoder(t->sources[s->source].r, s->st, 0, &c, NULL) != 0) {
        avcodec_free_context(&c);
        return 0;
    }
    avcodec_free_context(&s->ctx);
    s->ctx = c;
    s->hw_active = 0;
    hw_keep_start_replay(&s->hw_keep);
    s->flushed = 0;
    return 1;
}

static int tc_download_frame(AVFrame *f) {
    if (!tc_is_hw_frame(f)) {
        return 0;
    }
    AVFrame *sw = av_frame_alloc();
    if (sw == NULL) {
        return AVERROR(ENOMEM);
    }
    int flags = ((int)(intptr_t)f->opaque) >> 8;
    int cuda = f->format == AV_PIX_FMT_CUDA && f->hw_frames_ctx != NULL;
    int rc = cuda ? copy_from_cuda_flags(sw, f, (flags & 1) != 0, (flags & 2) != 0) : av_hwframe_transfer_data(sw, f, 0);
    rc = rc < 0 ? rc : av_frame_copy_props(sw, f);
    rc = rc < 0 || (flags & 4) != 0 ? rc : av_frame_apply_cropping(sw, AV_FRAME_CROP_UNALIGNED);
    if (rc < 0) {
        av_frame_free(&sw);
        return rc;
    }
    av_frame_unref(f);
    av_frame_move_ref(f, sw);
    av_frame_free(&sw);
    return 0;
}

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

// Where a clip begins on the clock of its input.
static int64_t shift_of(const tc_source_t *c) { return FFMAX(c->start_us, 0) + c->r->start_us; }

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
    if (pkt->dts != AV_NOPTS_VALUE && st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) {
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
    if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
        s->dts = near_us(shown_at(pkt), tb);
        return 0;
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
    if (c->no_crop) {
        f->crop_top = f->crop_bottom = f->crop_left = f->crop_right = 0;
        return 0;
    }
    if (tc_is_hw_frame(f) && (f->crop_left | f->crop_top) != 0) {
        return 0; // left/top crop is applied when downloaded to RAM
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

// Where it is over. A cue may say that it lasts for ever.
static int64_t shown_until(const AVPacket *pkt) { return av_sat_add64(shown_at(pkt), FFMAX(pkt->duration, 0)); }

// Keeps the packet for its stream.
static int32_t keep_packet(int64_t *all, packets_t *q, AVPacket *pkt, int64_t most) {
    int64_t bytes = (int64_t)pkt->size + COPY_HELD_EACH;
    if (*all + bytes > most) {
        return PION_FFMPEG_E_LIMIT;
    }
    if (put_last(q, pkt) < 0) {
        return PION_FFMPEG_E_NOMEM;
    }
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

static int send_one(const tc_source_t *c, tc_stream_t *s, AVPacket *pkt) {
    if (pkt != NULL && pkt->size == 0) {
        return 0; // for a decoder that would be the end
    }
    int64_t seq = 0;
    if (s->hw_active && pkt != NULL) {
        seq = ++s->hw_keep.sent; // 1-based so NULL / 0 never collides with kept packets
        int32_t kst = hw_keep_add(&s->hw_keep, pkt, seq);
        if (kst != 0) {
            return AVERROR(ENOMEM);
        }
        if (s->ctx->hw_device_ctx != NULL &&
            ((AVHWDeviceContext *)s->ctx->hw_device_ctx->data)->type == AV_HWDEVICE_TYPE_VIDEOTOOLBOX &&
            begins_inside(s->st->codecpar, pkt)) {
            s->hurt = 1;
            return AVERROR_EXTERNAL;
        }
    } else if (pkt != NULL && s->hw_keep.n > 0) {
        seq = ++s->hw_keep.sent; // keep numbering past kept packets (also updates reordered_opaque on FFmpeg 5.1)
    }
    int rc = pkt != NULL ? hw_keep_send(s->ctx, pkt, seq) : avcodec_send_packet(s->ctx, NULL);
    s->hurt = is_damage(rc);
    if (s->hurt && pkt != NULL && c->start_us > 0 && pkt->pts != AV_NOPTS_VALUE && pkt->pts < 0) {
        return 0; // before the clip begins
    }
    return rc == AVERROR_EOF ? 0 : rc;
}

// Gives a packet to everybody who copies the stream, or tells them of its end (NULL). Waits while there are many.
static int32_t hand_copy(transcode_t *t, tc_stream_t *s, const AVPacket *pkt) {
    int32_t st = 0;
    pion_ffmpeg_lock(&t->lock);
    while (pkt != NULL && t->copies_bytes >= TC_AHEAD && !tc_is_over(t)) {
        pion_ffmpeg_cond_wait(&t->cond, &t->lock);
    }
    for (int i = 0; i < t->n_outs; i++) {
        for (int k = 0; k < t->outs[i]->n_lanes && st == 0; k++) {
            tc_lane_t *l = t->outs[i]->lanes[k];
            if (!l->copied || &t->streams[l->from] != s) {
                continue;
            }
            if (t->copies_first == t->copies_end) {
                t->copies_first = t->copies_end = 0;
            } else if (t->copies_end == t->copies_cap && t->copies_first > t->copies_cap / 2) {
                t->copies_end -= t->copies_first;
                memmove(t->copies, t->copies + t->copies_first, (size_t)t->copies_end * sizeof(*t->copies));
                t->copies_first = 0;
            }
            if (t->copies_end == t->copies_cap) {
                int cap = t->copies_cap == 0 ? 64 : t->copies_cap * 2;
                tc_copy_t *more = realloc(t->copies, (size_t)cap * sizeof(*more));
                if (more == NULL) {
                    st = PION_FFMPEG_E_NOMEM;
                    break;
                }
                t->copies = more;
                t->copies_cap = cap;
            }
            AVPacket *own = pkt == NULL ? NULL : av_packet_clone(pkt);
            if (pkt != NULL && own == NULL) {
                st = PION_FFMPEG_E_NOMEM;
                break;
            }
            t->copies[t->copies_end++] = (tc_copy_t){own, l};
            t->copies_bytes += own == NULL ? 0 : (int64_t)own->size + COPY_HELD_EACH;
            t->copying -= own == NULL;
        }
    }
    pion_ffmpeg_cond_broadcast(&t->cond);
    pion_ffmpeg_unlock(&t->lock);
    return st;
}

static void tc_drop_tail(tc_stream_t *s) {
    for (int i = 0; i < s->tail.n; i++) {
        av_packet_free(&s->tail.at[i]);
    }
    s->tail.n = 0;
    s->tail_bytes = 0;
    s->tail_dts = AV_NOPTS_VALUE;
}

static int32_t tc_hold_tail(tc_stream_t *s, const AVPacket *pkt, int perm) {
    int64_t bytes = (int64_t)pkt->size + COPY_HELD_EACH;
    if (s->tail_bytes + bytes > COPY_HELD_BYTES) {
        return PION_FFMPEG_E_LIMIT;
    }
    AVPacket *own = av_packet_clone(pkt);
    if (own == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    own->opaque = perm ? (void *)(intptr_t)1 : NULL;
    int rc = put_last(&s->tail, own);
    av_packet_free(&own);
    if (rc < 0) {
        return PION_FFMPEG_E_NOMEM;
    }
    s->tail_bytes += bytes;
    return 0;
}

static int32_t end_copy(transcode_t *t, tc_stream_t *s) {
    if (!s->copying) {
        return 0;
    }
    tc_drop_tail(s);
    s->tail_lost = s->in_new_edit = 0;
    s->copying = 0;
    t->sources[s->source].copying--;
    return hand_copy(t, s, NULL);
}

// `ran_out`: they wanted more than there is.
static int32_t end_copies(transcode_t *t, int source, int ran_out) {
    int32_t st = 0;
    for (int i = 0; i < t->n_streams && st == 0; i++) {
        tc_stream_t *s = &t->streams[i];
        if (s->source == source && s->copying) {
            pion_ffmpeg_lock(&t->lock);
            s->ran_out |= ran_out;
            pion_ffmpeg_unlock(&t->lock);
            st = end_copy(t, s);
        }
    }
    return st;
}

// Whether a stream that is copied has more of the clip behind what an edit list hides, or a Matroska file has before that.
static int is_owed(const transcode_t *t, int source) {
    const tc_source_t *c = &t->sources[source];
    int owed = 0;
    for (int i = 0; i < t->n_streams && !owed; i++) {
        tc_stream_t *s = &t->streams[i];
        owed = s->source == source && s->copying && (lags(&s->lag, t->pkt->pos) || is_due(c->r, s->st, &s->edit, s->vis0_ts, c->end_us));
    }
    return owed;
}

// Subtitles that are on when the clip starts or ends are cut there. 0: nothing is left of it.
static int cut_cue(const tc_source_t *c, const AVStream *st, AVPacket *pkt, int64_t length_us) {
    pkt->pts = shown_at(pkt);
    if (pkt->pts == AV_NOPTS_VALUE) {
        return 0;
    }
    pkt->duration = FFMAX(pkt->duration, 0);
    int said = pkt->duration > 0;
    if (c->start_us > 0 && pkt->pts < 0) {
        pkt->duration += pkt->pts;
        pkt->pts = 0;
        if (pkt->duration <= 0) {
            return 0;
        }
    }
    if (said && length_us != PION_FFMPEG_UNKNOWN) {
        pkt->duration = FFMIN(pkt->duration, FFMAX(av_sat_sub64(av_rescale_q(length_us, US, st->time_base), pkt->pts), 1));
    }
    pkt->dts = pkt->pts;
    return 1;
}

// Sorts out what of a stream is copied, with its times on the clip's clock. As the command does it, but for the start of
// a clip, which has nothing in front of it here unless the caller wants that hidden. `pkt` stays as it is.
static int32_t copy_packet(transcode_t *t, tc_source_t *c, tc_stream_t *s, AVPacket *pkt) {
    enum AVMediaType type = s->st->codecpar->codec_type;
    AVRational tb = s->st->time_base;
    int64_t pts = pkt->pts, dts = pkt->dts, duration = pkt->duration;
    int64_t length = c->end_us == PION_FFMPEG_UNKNOWN ? c->end_us : c->end_us - FFMAX(c->start_us, 0);
    int own = c->apart && type == AVMEDIA_TYPE_VIDEO && s->st->index != c->lead;
    int exact = own || (c->asked_us > 0 && !c->hide && !c->hide_lead), goes = 1;
    if (!s->copying) {
        return 0;
    }
    if (type == AVMEDIA_TYPE_VIDEO && c->skip_video && !own) {
        return end_copy(t, s);
    }
    int mov_video = type == AVMEDIA_TYPE_VIDEO && is_container(c->r, "mov");
    int disc = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
    int key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
    if (type == AVMEDIA_TYPE_AUDIO && is_container(c->r, "mov") && disc &&
        s->in_dts != AV_NOPTS_VALUE && dts != AV_NOPTS_VALUE && dts <= s->in_dts) {
        return 0;
    }
    if (mov_video && s->seen_vis) {
        if (dts != AV_NOPTS_VALUE && s->in_dts != AV_NOPTS_VALUE &&
            (dts < s->in_dts ||
             (dts == s->in_dts && key &&
              (disc || s->tail.n > 0 || s->tail_lost ||
               (pkt->pos >= 0 && s->clip_pos >= 0 && pkt->pos <= s->clip_pos))))) {
            s->in_new_edit = 1;
            tc_drop_tail(s);
            s->tail_lost = 0;
        }
        if (dts != AV_NOPTS_VALUE) {
            s->in_dts = dts;
        }
        if (pkt->pos >= 0 && pkt->pos > s->clip_pos) {
            s->clip_pos = pkt->pos;
        }
        if (s->in_new_edit && !disc) {
            s->in_new_edit = 0;
            if (length != PION_FFMPEG_UNKNOWN && s->st->start_time != AV_NOPTS_VALUE &&
                s->vis0_ts != AV_NOPTS_VALUE && dts != AV_NOPTS_VALUE) {
                int64_t edit_ts = av_sat_add64(dts, av_sat_sub64(s->st->start_time, s->vis0_ts));
                if (near_us(edit_ts, tb) >= length - 1000) {
                    return end_copy(t, s);
                }
            }
        }
    }
    // What is hidden may lie behind the pictures of a later edit, with which a video still begins.
    if (length != PION_FFMPEG_UNKNOWN && s->dts >= length && !(mov_video && !s->begun && disc)) {
        if (mov_video && s->begun && disc) {
            s->past_end = 1;
            tc_drop_tail(s);
            s->tail_lost = 0;
            return 0;
        }
        return end_copy(t, s);
    }
    if (type == AVMEDIA_TYPE_SUBTITLE) {
        goes = cut_cue(c, s->st, pkt, length);
    } else {
        int64_t at = pts == AV_NOPTS_VALUE ? s->dts : near_us(pts, tb);
        s->last_key = key ? at : s->last_key;
        if (!s->begun) {
            int late = length != PION_FFMPEG_UNKNOWN && at >= length - 1000; // both may be rounded
            goes = key && !(type == AVMEDIA_TYPE_VIDEO && late && (disc || s->st->index != c->lead)); // nobody would see that one
            const int sure = s->st->index == c->lead && c->key.is && c->start_us > FFMAX(c->asked_us, 0); // the clip begins with what it shows
            goes = goes && !(mov_video && disc && !sure && leads_nowhere(c->r, s->st, &s->edit, s->vis0_ts, c->end_us));
            int64_t by = av_sat_add64(av_rescale_q(c->offset_us, US, tb), av_rescale_q(c->jump_us, US, tb));
            if (goes && (own || ((c->apart || exact) && s->opening.is && !c->key.is))) { // the latter: of `lead`, outside an MP4
                goes = is_opening(&s->opening, pkt, by) || (at >= -1000 && !disc);
            } else if (goes && type == AVMEDIA_TYPE_VIDEO && c->key.is && s->st->index == c->lead) {
                goes = is_opening(&c->key, pkt, by);
            } else if (goes && exact && type == AVMEDIA_TYPE_VIDEO) {
                goes = starts_near(at, disc, c->hidden_start);
            } else if (goes && (exact || c->hide_lead || (c->apart && type == AVMEDIA_TYPE_AUDIO))) {
                fix_duration(s->st, pkt); // behind a hidden start one more: the first one that a decoder gets is not whole
                goes = at + near_us(pkt->duration, tb) * (exact ? 1 : 2) > 0;
                pkt->duration = duration;
            }
            s->begun = goes;
            s->key_us = at;
        } else if (exact && mov_video && disc && at < s->key_us && s->last_key >= s->key_us) {
            goes = 0; // a B-picture that a later edit begins with, as this one did: nothing that is copied needs it
        } else if (exact && type == AVMEDIA_TYPE_VIDEO && !s->passed) {
            if (mov_video && s->in_new_edit && disc) {
                goes = 1;
            } else if (at < s->key_us && key && mov_video) {
                pkt->pts = pts;
                pkt->dts = dts;
                pkt->duration = duration;
                return PION_FFMPEG_E_COPY_EDITS;
            } else {
                goes = at >= s->key_us; // else it is one of the pictures before, which it cannot do without
                s->passed = at > s->key_us;
            }
        }
        if (goes && type == AVMEDIA_TYPE_VIDEO && pts == AV_NOPTS_VALUE) {
            if (dts == AV_NOPTS_VALUE || s->st->codecpar->video_delay > 0) {
                return PION_FFMPEG_E_NO_TIMES;
            }
            pkt->pts = dts;
        }
        if (dts == AV_NOPTS_VALUE) {
            pkt->dts = av_rescale_q(s->dts, US, tb);
            pkt->dts = pkt->pts == AV_NOPTS_VALUE ? pkt->dts : FFMIN(pkt->dts, pkt->pts);
        }
    }
    if (goes && mov_video) {
        fix_duration(s->st, pkt);
    }
    if (goes && s->left > 0 && !disc) {
        int64_t by = av_sat_add64(av_rescale_q(c->offset_us, US, tb), av_rescale_q(c->jump_us, US, tb));
        if (av_sat_sub64(pkt->pts, by) == s->on) { // as in `give`
            pkt->pts = 0;
            pkt->duration = s->left;
        }
    }
    if (goes && type == AVMEDIA_TYPE_VIDEO && !disc) {
        const int64_t at = near_us(pkt->pts, tb);
        s->is_seen |= at > -1000 && (length == PION_FFMPEG_UNKNOWN || at < length); // both may be rounded
    }
    int32_t st = 0;
    if (goes && mov_video) {
        if (!s->seen_vis) {
            if (dts != AV_NOPTS_VALUE) {
                s->in_dts = dts;
            }
            if (pkt->pos >= 0 && pkt->pos > s->clip_pos) {
                s->clip_pos = pkt->pos;
            }
        }
        if ((s->tail.n > 0 || s->tail_lost) && pkt->dts != AV_NOPTS_VALUE && s->tail_dts != AV_NOPTS_VALUE &&
            (pkt->dts <= s->tail_dts || needs_none(s->st, pkt))) {
            tc_drop_tail(s);
            s->tail_lost = 0;
        }
        int perm = disc && is_perm_hidden(s->st, &s->vis, pkt);
        int64_t at_us = pkt->pts == AV_NOPTS_VALUE ? s->dts : near_us(pkt->pts, tb);
        if (s->seen_vis && // what lies behind the clip does not need the hidden ones before it, unless a B-picture of the clip needs it
            (disc || ((s->past_end || s->tail.n > 0) && length != PION_FFMPEG_UNKNOWN && at_us >= length))) {
            if (pkt->dts != AV_NOPTS_VALUE && (s->tail_dts == AV_NOPTS_VALUE || pkt->dts > s->tail_dts)) {
                s->tail_dts = pkt->dts;
            }
            if (s->tail_lost) {
                st = 0;
            } else {
                st = tc_hold_tail(s, pkt, perm);
                if (st == PION_FFMPEG_E_LIMIT) {
                    int64_t tdts = s->tail_dts;
                    tc_drop_tail(s);
                    s->tail_dts = tdts;
                    s->tail_lost = 1;
                    st = 0;
                }
            }
            pkt->pts = pts;
            pkt->dts = dts;
            pkt->duration = duration;
            return st;
        }
        if (s->tail_lost) {
            pkt->pts = pts;
            pkt->dts = dts;
            pkt->duration = duration;
            return PION_FFMPEG_E_COPY_EDITS;
        }
        if (s->tail.n > 0) {
            for (int i = 0; i < s->tail.n && st == 0; i++) {
                st = hand_copy(t, s, s->tail.at[i]);
            }
            tc_drop_tail(s);
        }
        if (!disc) {
            s->seen_vis = 1;
        }
        void *opaque = pkt->opaque;
        const int last = leads_nowhere(c->r, s->st, &s->edit, s->vis0_ts, PION_FFMPEG_UNKNOWN); // as in `put_raw`
        pkt->opaque = (void *)(intptr_t)(perm | last << 1);
        st = st == 0 ? hand_copy(t, s, pkt) : st;
        pkt->opaque = opaque;
    } else if (goes) {
        if (type == AVMEDIA_TYPE_AUDIO && is_container(c->r, "mov") && dts != AV_NOPTS_VALUE &&
            (s->in_dts == AV_NOPTS_VALUE || dts > s->in_dts)) {
            s->in_dts = dts;
        }
        st = hand_copy(t, s, pkt);
    }
    pkt->pts = pts;
    pkt->dts = dts;
    pkt->duration = duration;
    return st;
}

// The next packet of a source. When an address gives no more, for whatever reason, that is its end here, so that all who
// are behind it finish what they have; `step` then says why, until the caller says `stop`.
static int tc_read(transcode_t *t, tc_source_t *c) {
    reader_t *r = c->r;
    if (r->net == NULL) {
        return next_whole(r, t->pkt);
    }
    if (a_load64(&t->stopped) != 0) {
        return AVERROR_EOF; // what came before is kept, as behind a connection that breaks
    }
    net_enter(r->net);
    int rc = read_whole(r, t->pkt);
    NET_LOOK(r);
    int32_t lost = lost_in(r, rc);
    int64_t st = net_leave(r->net, lost != 0 ? lost : rc);
    if (tc_is_over(t)) {
        st = AVERROR_EXIT;
    } else if (a_load64(&t->stopped) != 0) {
        st = AVERROR_EOF; // which may have cut this one short
    } else if (st >= 0 && (t->pkt->flags & AV_PKT_FLAG_CORRUPT) != 0 && r->fmt->pb != NULL && r->fmt->pb->eof_reached) {
        st = AVERROR(EAGAIN); // half a packet, which no decoder takes: the next read says why
    }
    if (st < 0) {
        av_packet_unref(t->pkt);
    }
    if (st < 0 && st != AVERROR_EOF && st != AVERROR(EAGAIN) && st != AVERROR_EXIT && status_of((int)st) != PION_FFMPEG_E_NOMEM &&
        st != PION_FFMPEG_E_INDEX_LAST) { // of which nothing came nor ever will
        pion_ffmpeg_lock(&t->lock);
        t->cut = t->cut != 0 ? t->cut : st == AVERROR_INVALIDDATA ? AVERROR(EIO) : (int32_t)st; // the former is damage, behind which it goes on
        pion_ffmpeg_unlock(&t->lock);
        st = AVERROR_EOF;
    }
    return (int)st;
}

// Forgets the first `n` of what came early.
static void drop_early(tc_source_t *c, int n) {
    for (int i = 0; i < n; i++) {
        if (c->early.at[i] != NULL) {
            c->early_bytes -= (int64_t)c->early.at[i]->size + COPY_HELD_EACH;
            av_packet_free(&c->early.at[i]);
        }
    }
    c->early.n -= n;
    if (n > 0 && c->early.n > 0) {
        memmove(c->early.at, c->early.at + n, (size_t)c->early.n * sizeof(*c->early.at));
    }
}

static int give_packet(transcode_t *t, int source, tc_stream_t *self);

// An address cannot be asked for its beginning. One that is under way starts at the first keyframe that comes, as a clip
// that was cut there; a film from its beginning stays as it is. Until then the last packets of the other streams are kept.
static int find_first(transcode_t *t, int source) {
    tc_source_t *c = &t->sources[source];
    const reader_t *r = c->r;
    const AVStream *st = r->fmt->streams[t->pkt->stream_index];
    int64_t at = shown_at(t->pkt) == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : near_us(shown_at(t->pkt), st->time_base) - r->start_us;
    if (st->index != c->lead) {
        int n = 0;
        while (at != AV_NOPTS_VALUE && n < c->early.n) {
            const AVPacket *old = c->early.at[n];
            if (near_us(shown_at(old), r->fmt->streams[old->stream_index]->time_base) - r->start_us >= at - TC_EARLY_US) {
                break;
            }
            n++;
        }
        drop_early(c, n);
        return at == AV_NOPTS_VALUE || stream_at(t, source, st->index) == NULL ? 0 : keep_packet(&c->early_bytes, &c->early, t->pkt, TC_HELD);
    }
    if ((t->pkt->flags & AV_PKT_FLAG_KEY) == 0) {
        c->passed = 1;
        return 0;
    }
    c->waits = 0;
    if (at != AV_NOPTS_VALUE && at > 0 && (c->passed || at > COPY_JOIN_US)) {
        c->start_us = c->asked_us = at;
        c->offset_us = -shift_of(c);
    }
    int rc = keep_packet(&c->early_bytes, &c->early, t->pkt, INT64_MAX);
    for (int i = 0; i < c->early.n && rc >= 0; i++) {
        av_packet_move_ref(t->pkt, c->early.at[i]);
        rc = give_packet(t, source, NULL);
    }
    c->early_bytes = 0;
    for (int i = 0; i < c->early.n; i++) {
        av_packet_free(&c->early.at[i]);
    }
    c->early.n = 0;
    return rc;
}

// The next packet of a source goes to all who want it, and to the decoder of `self` at once.
static int read_one(transcode_t *t, int source, tc_stream_t *self) {
    tc_source_t *c = &t->sources[source];
    int rc = tc_read(t, c);
    if (rc == AVERROR_EOF) {
        c->over = 1;
        return end_copies(t, source, 1);
    }
    if (rc >= 0 && c->waits) {
        rc = find_first(t, source);
    } else if (rc >= 0) {
        rc = give_packet(t, source, self);
    }
    av_packet_unref(t->pkt);
    return rc == AVERROR(EAGAIN) ? 0 : rc;
}

// Takes `t->pkt`.
static int give_packet(transcode_t *t, int source, tc_stream_t *self) {
    tc_source_t *c = &t->sources[source];
    int rc = 0;
    tc_stream_t *to = stream_at(t, source, t->pkt->stream_index);
    int wanted = to != NULL && still_wanted(t, to);
    if (wanted || (to != NULL && c->copying > 0)) {
        int bounded = c->copying > 0 && c->end_us != PION_FFMPEG_UNKNOWN;
        if (c->copying > 0 && to->copying && to->vis0_ts != AV_NOPTS_VALUE) {
            find_entry(&to->edit, to->st, t->pkt); // by the times that the file has
        }
        lag_less(&to->lag, to->st, t->pkt);
        if (c->copying > 0 && to->copying && !to->begun) {
            forget_guess(c->r, to->st, t->pkt);
        }
        rc = fix_times(c, to, t->pkt);
        if (rc >= 0 && c->copying > 0) {
            int disc_mov = to->st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                           (t->pkt->flags & AV_PKT_FLAG_DISCARD) != 0 && is_container(c->r, "mov");
            // Subtitles may have nothing more to say for the rest of a long file.
            int tells = to->st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE && !disc_mov;
            c->at_us = tells ? FFMAX(c->at_us, to->dts) : c->at_us;
            rc = copy_packet(t, c, to, t->pkt);
            if (rc >= 0 && bounded && tells &&
                is_past(&to->read_us, to->dts, av_sat_add64(c->end_us - FFMAX(c->start_us, 0), COPY_SLACK_US)) && !is_owed(t, source)) {
                rc = end_copies(t, source, c->r->lacks); // or one that is due earlier has been passed over
            }
        }
        if ((c->r->fmt->iformat->flags & AVFMT_NOTIMESTAMPS) != 0) {
            t->pkt->pts = t->pkt->dts = AV_NOPTS_VALUE; // the demuxer made them up; the decoder counts better
        }
        if (rc >= 0 && wanted) {
            rc = to == self ? send_one(c, to, t->pkt) : keep_packet(&t->held_bytes, &to->packets, t->pkt, TC_HELD);
        }
    }
    av_packet_unref(t->pkt);
    return rc;
}

// Brings the stream one frame on, into `f`. 1 = there is one, 0 = that was the end.
static int decode_one(transcode_t *t, tc_stream_t *s, AVFrame *f) {
    tc_source_t *c = &t->sources[s->source];
    while (!tc_is_over(t)) {
        int rc = s->ctx->codec_type == AVMEDIA_TYPE_AUDIO
                     ? undated_receive(s->ctx, s->st->time_base, can_hold_undated(c->r), &s->undated, f)
                     : avcodec_receive_frame(s->ctx, f);
        if (rc >= 0) {
            if (!s->hw_active && hw_keep_skip(&s->hw_keep, f)) {
                av_frame_unref(f);
                continue;
            }
            if (s->hw_active) {
                if (tc_hw_should_fail(s)) {
                    av_frame_unref(f);
                    if (tc_leave_device(t, s)) {
                        continue;
                    }
                    return AVERROR_EXTERNAL;
                }
                hw_keep_shown(&s->hw_keep, hw_keep_packet_of(&s->hw_keep, f));
                if (tc_is_hw_frame(f) && !s->hw_asked) {
                    int by_chip = chip_decodes(s->ctx);
                    s->hw_asked = 1;
                    pion_ffmpeg_lock(&t->lock);
                    s->by_chip = by_chip;
                    t->hw_decode |= by_chip;
                    pion_ffmpeg_unlock(&t->lock);
                }
            }
            if (s->ctx->codec_type == AVMEDIA_TYPE_VIDEO) {
                rc = take_picture(c, s, f);
            } else {
                take_sound(s, f);
            }
            int cuda_flags = c->no_crop ? 4 : 0;
            if (f->format == AV_PIX_FMT_CUDA) {
                if (s->ctx->height % 2 != 0) {
                    cuda_flags |= 1;
                }
                if (!c->no_crop && s->ctx->width % 2 != 0 && f->width == s->ctx->width + (int)f->crop_left + 1) {
                    cuda_flags |= 2;
                }
            }
            f->opaque = (void *)(intptr_t)((s->ctx->bits_per_raw_sample & 0xff) | (cuda_flags << 8));
            return rc < 0 ? rc : 1;
        }
        if (rc != AVERROR(EAGAIN)) {
            if (rc != AVERROR_EOF && rc != AVERROR(ENOMEM) && rc != AVERROR_EXIT && s->hw_active && tc_leave_device(t, s)) {
                continue;
            }
            s->hurt = is_damage(rc);
            return rc == AVERROR_EOF ? 0 : rc;
        }
        if (s->hw_keep.catching) {
            if (s->hw_keep.next < s->hw_keep.n) {
                kept_t *k = &s->hw_keep.at[s->hw_keep.next];
                int64_t rpts = k->pkt != NULL ? k->pkt->pts : AV_NOPTS_VALUE;
                rc = k->pkt != NULL ? hw_keep_send(s->ctx, k->pkt, s->hw_keep.first + s->hw_keep.next) : 0;
                s->hw_keep.next++;
                hw_keep_free_pkt(&s->hw_keep, k); // keep `k->shown` until stream closes
                if (rc < 0 && rc != AVERROR_EOF) {
                    s->hurt = is_damage(rc);
                    if (s->hurt && c->start_us > 0 && rpts != AV_NOPTS_VALUE && rpts < 0) {
                        s->hurt = 0;
                        continue;
                    }
                    return rc;
                }
                continue;
            }
            s->hw_keep.catching = 0;
#if LIBAVCODEC_VERSION_MAJOR < 60
            s->ctx->reordered_opaque = 0;
#endif
        }
        s->hurt = 0;
        AVPacket *kept = next_kept(t, s);
        if (kept != NULL) {
            rc = send_one(c, s, kept);
            av_packet_free(&kept);
        } else if (c->over) {
            rc = s->flushed ? AVERROR_EOF : send_one(c, s, NULL);
            s->flushed = 1;
        } else {
            rc = read_one(t, s->source, s);
        }
        if (rc < 0) {
            if (s->hurt && rc != AVERROR_EOF && rc != AVERROR(ENOMEM) && rc != AVERROR_EXIT && s->hw_active && tc_leave_device(t, s)) {
                s->hurt = 0;
                continue;
            }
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

// Under the lock: the source to read for those who copy, or -1. Decoders ask for what they need, but nobody asks here:
// it goes by how far the encoders are, or an output would have to keep all that came too early.
static int next_source(transcode_t *t) {
    int best = -1;
    for (int i = 0; i < t->n_streams && t->copying > 0; i++) {
        tc_stream_t *s = &t->streams[i];
        while (s->over && s->taken < s->packets.n) { // nobody will take these
            AVPacket *pkt = next_kept(t, s);
            av_packet_free(&pkt);
        }
    }
    if (t->copies_bytes >= TC_AHEAD || t->held_bytes >= TC_AHEAD) {
        return -1;
    }
    for (int i = 0; i < t->n_sources; i++) {
        const tc_source_t *c = &t->sources[i];
        if (c->copying > 0 && !c->over && c->at_us - TC_LEAD_US < t->paced_us && (best < 0 || c->at_us < t->sources[best].at_us)) {
            best = i;
        }
    }
    return best;
}

// Carries a worker thread's error text onto the current thread without wiping unrelated `t_bsf` messages.
static void tc_take_why(int32_t st, const why_t *w, const bsf_why_t *b) {
    if (st >= 0) {
        return;
    }
    if (t_why.code == st) {
        t_why.code = 0;
    }
    forget_bsf(st);
    if (w->code != 0) {
        t_why = *w;
        forget_bsf(w->code);
    }
    if (b->code != 0) {
        t_bsf = *b;
        if (t_why.code == b->code) {
            t_why.code = 0;
        }
    }
}

static void read_thread(transcode_t *t) {
    pion_ffmpeg_lock(&t->lock);
    while (!tc_is_over(t) && t->lost == 0) {
        int source = next_source(t);
        tc_stream_t *s = source >= 0 ? NULL : next_stream(t);
        if (source < 0 && s == NULL) {
            pion_ffmpeg_cond_wait(&t->cond, &t->lock);
            continue;
        }
        pion_ffmpeg_unlock(&t->lock);
        if (source >= 0) {
            int one = read_one(t, source, NULL);
            pion_ffmpeg_lock(&t->lock);
            t->lost = one < 0 ? status_of(one) : 0;
            if (one < 0) {
                t->lost_why = t_why;
                t->lost_bsf = t_bsf;
            }
            pion_ffmpeg_cond_broadcast(&t->cond);
            continue;
        }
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
            t->lost = input_decode_err(t->sources[s->source].r, s->st, s->ctx != NULL ? s->ctx->codec : NULL, status_of(rc));
            t->lost_why = t_why;
            t->lost_bsf = t_bsf;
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
        s->ran_out |= s->ended;
        st = s->ended ? 0 : t->lost;
        tc_take_why(st, &t->lost_why, &t->lost_bsf);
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
    if (fabs(angle - 180) < 1) { // `hflip` last, since that draws a picture, and `vflip` hands one on that lies upside down
        int rc = m[4] < 0 ? put_filter(g, "vflip", NULL, last, pad) : 0;
        return rc >= 0 && m[0] < 0 ? put_filter(g, "hflip", NULL, last, pad) : rc;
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

static int put_hw_frames(const tc_end_t *in) {
    if (in->like_hw_frames == NULL) {
        return 0;
    }
    AVBufferSrcParameters *p = av_buffersrc_parameters_alloc();
    if (p == NULL) {
        return AVERROR(ENOMEM);
    }
    p->hw_frames_ctx = av_buffer_ref(in->like_hw_frames);
    int rc = p->hw_frames_ctx == NULL ? AVERROR(ENOMEM) : av_buffersrc_parameters_set(in->src, p);
    av_buffer_unref(&p->hw_frames_ctx);
    av_free(p);
    return rc;
}

static int tc_frame_has_matrix(const transcode_t *t, const tc_end_t *in, const AVFrame *f) {
    const AVFrameSideData *own = av_frame_get_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
    int32_t m[9];
    int has = 0;
    if (own != NULL && own->size >= sizeof(m)) {
        memcpy(m, own->data, sizeof(m));
        has = 1;
    } else if (f->width > 0 && stream_matrix(t->streams[in->stream].st, m)) {
        has = 1;
    }
    if (!has) {
        return 0;
    }
    turn_t turn = {0};
    if (!matrix_turn(m, &turn)) {
        double angle = av_display_rotation_get(m);
        return !isnan(angle) && (fabs(angle) > 1.0 || m[4] < 0);
    }
    return turn.swap || turn.flip_x || turn.flip_y;
}

static const char *tc_hw_scale_name(int hw_fmt) {
    // VideoToolbox's scale_vt (VTPixelTransferSession) uses pixel-corner origin with no alignment option,
    // shifting downscaled pictures by +0.12..+0.38 px — which would also cause a visible jump if decoding
    // falls back from hardware to software mid-stream. Keep VideoToolbox zero-copy for same-size transcodes
    // and download to swscale when scaling.
    if (hw_fmt == AV_PIX_FMT_CUDA) {
        return "scale_cuda";
    }
    if (hw_fmt == AV_PIX_FMT_VAAPI) {
        return "scale_vaapi";
    }
    return NULL;
}

// Whether a hardware-decoded frame can stay in GPU memory through `g` directly to its encoder.
// Enforces color fidelity: if color description (range/matrix/transfer/primaries) or requested pixel format
// would differ from what the GPU path preserves identically, downloads to CPU RAM for the standard software path.
static int tc_graph_can_stay_hw(const transcode_t *t, const tc_graph_t *g, const tc_end_t *in, const AVFrame *f,
                                int *need_scale_out, int *need_nv12_out) {
    if (need_scale_out != NULL) {
        *need_scale_out = 0;
    }
    if (need_nv12_out != NULL) {
        *need_nv12_out = 0;
    }
    if (!tc_is_hw_frame(f) || g->hw_failed || !g->simple || strcmp(g->text, "null") != 0 || g->n_ins != 1 || g->n_outs != 1) {
        return 0;
    }
    const tc_lane_t *l = g->outs[0];
    if (l->type != AVMEDIA_TYPE_VIDEO || l->palette || tc_hw_dev_type_for_fmt(f->format) == AV_HWDEVICE_TYPE_NONE) {
        return 0;
    }
    if (t->sources[t->streams[in->stream].source].no_crop || (f->crop_left | f->crop_top) != 0 || tc_frame_has_matrix(t, in, f)) {
        return 0;
    }
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 10, 100)
    const uint8_t *edge = stream_data(t->streams[in->stream].st, AV_PKT_DATA_FRAME_CROPPING, 16);
    if (edge != NULL && (AV_RL32(edge) | AV_RL32(edge + 4) | AV_RL32(edge + 8) | AV_RL32(edge + 12)) != 0) {
        return 0;
    }
#endif
    if (!tc_encoder_takes_hw(l->e.ctx, l->codec, f->format)) {
        return 0;
    }
    int sw_fmt = tc_frame_sw_fmt(f);
    if (sw_fmt == AV_PIX_FMT_NONE) {
        return 0;
    }
    // If the lane was already fixed (mid-stream rebuild), only stay HW if format & color description still match.
    if (l->fixed) {
        if (l->format != f->format) {
            return 0;
        }
        if (l->matrix != AVCOL_SPC_UNSPECIFIED && f->colorspace != AVCOL_SPC_UNSPECIFIED && l->matrix != (int)f->colorspace) {
            return 0;
        }
        if (l->range != AVCOL_RANGE_UNSPECIFIED && f->color_range != AVCOL_RANGE_UNSPECIFIED && l->range != (int)f->color_range) {
            return 0;
        }
    }
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    // If the encoder restricts color spaces or ranges and the frame doesn't match, download for software conversion.
    const enum AVColorSpace *matrices = supported(l->e.ctx, l->codec, AV_CODEC_CONFIG_COLOR_SPACE);
    if (matrices != NULL && f->colorspace != AVCOL_SPC_UNSPECIFIED) {
        int ok = 0;
        for (const enum AVColorSpace *p = matrices; *p != AVCOL_SPC_UNSPECIFIED; p++) {
            ok |= *p == f->colorspace;
        }
        if (!ok) {
            return 0;
        }
    }
    const enum AVColorRange *ranges = supported(l->e.ctx, l->codec, AV_CODEC_CONFIG_COLOR_RANGE);
    if (ranges != NULL && f->color_range != AVCOL_RANGE_UNSPECIFIED) {
        int ok = 0;
        for (const enum AVColorRange *p = ranges; *p != AVCOL_RANGE_UNSPECIFIED; p++) {
            ok |= *p == f->color_range;
        }
        if (!ok) {
            return 0;
        }
    }
#endif
    // HDR input going into an 8-bit H.264 encoder: use the software path for consistent color handling.
    int is_hdr = f->color_trc == AVCOL_TRC_SMPTE2084 || f->color_trc == AVCOL_TRC_ARIB_STD_B67;
    if (is_hdr && l->codec->id == AV_CODEC_ID_H264) {
        return 0;
    }
    int need_scale = (l->width > 0 && l->width != f->width) || (l->height > 0 && l->height != f->height);
    int need_nv12 = (sw_fmt == AV_PIX_FMT_P010 && l->codec->id == AV_CODEC_ID_H264 && f->format != AV_PIX_FMT_VIDEOTOOLBOX);
    const char *req_fmt = l->out->pixel_format;
    if (req_fmt != NULL && req_fmt[0] != 0) {
        enum AVPixelFormat want = av_get_pix_fmt(req_fmt);
        if (want == AV_PIX_FMT_NONE) {
            return 0;
        }
        if (want != f->format && want != sw_fmt) {
            if (want == AV_PIX_FMT_NV12 && f->format != AV_PIX_FMT_VIDEOTOOLBOX) {
                need_nv12 = 1;
            } else {
                return 0;
            }
        }
    }
    int out_sw_fmt = need_nv12 ? AV_PIX_FMT_NV12 : sw_fmt;
    if (l->fixed) {
        if (!tc_is_hw_fmt(l->format)) {
            return 0;
        }
        if (l->hw_sw_format != AV_PIX_FMT_NONE && out_sw_fmt != l->hw_sw_format) {
            return 0;
        }
        if (l->hw_frames_data != NULL && f->hw_frames_ctx != NULL) {
            enum AVHWDeviceType dtype = tc_hw_dev_type_for_fmt(f->format);
            if (dtype != AV_HWDEVICE_TYPE_CUDA && dtype != AV_HWDEVICE_TYPE_VIDEOTOOLBOX &&
                (need_scale || need_nv12 || (const void *)f->hw_frames_ctx->data != l->hw_frames_data)) {
                return 0;
            }
        }
    }
    if (need_scale || need_nv12) {
        const char *sname = tc_hw_scale_name(f->format);
        if (sname == NULL || avfilter_get_by_name(sname) == NULL) {
            return 0;
        }
    }
    if (need_scale_out != NULL) {
        *need_scale_out = need_scale;
    }
    if (need_nv12_out != NULL) {
        *need_nv12_out = need_nv12;
    }
    return 1;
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
                                           : 0;
    if (rc >= 0) {
        in->src = avfilter_graph_alloc_filter(g->graph, filter, NULL);
        rc = in->src == NULL ? AVERROR(ENOMEM) : put_hw_frames(in);
        rc = rc < 0 ? rc : avfilter_init_str(in->src, args.str);
    }
    av_bprint_finalize(&args, NULL);
    rc = rc < 0 ? rc : put_mix(in);
    AVFilterContext *last = in->src;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 10, 100)
    const uint8_t *edge = video && !c->no_crop ? stream_data(s->st, AV_PKT_DATA_FRAME_CROPPING, 16) : NULL;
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

// What the encoder can take, for `format`. `deep`: pictures of 10 bits or more go into the graph.
static void picture_formats(const tc_lane_t *l, int deep, AVBPrint *b) {
    const AVCodecContext *c = l->e.ctx;
    const enum AVPixelFormat *formats = SUPPORTED(c, l->codec, AV_CODEC_CONFIG_PIX_FORMAT, pix_fmts);
    enum AVPixelFormat shallow[64];
    if (deep && l->format == AV_PIX_FMT_NONE && formats != NULL && is_shallow(l->codec)) {
        int n = 0;
        for (const enum AVPixelFormat *f = formats; *f != AV_PIX_FMT_NONE && n < 63; f++) {
            if (!is_deep(*f)) {
                shallow[n++] = *f;
            }
        }
        shallow[n] = AV_PIX_FMT_NONE;
        formats = shallow;
    }
#if LIBAVCODEC_VERSION_MAJOR < 61
    // It lists formats of the narrow range, which it then refuses.
    static const enum AVPixelFormat full[] = {AV_PIX_FMT_YUVJ420P, AV_PIX_FMT_YUVJ422P, AV_PIX_FMT_YUVJ444P, AV_PIX_FMT_NONE};
    if (strcmp(l->codec->name, "mjpeg") == 0 && c->strict_std_compliance > FF_COMPLIANCE_UNOFFICIAL) {
        formats = full;
    }
#endif
    if (l->format != AV_PIX_FMT_NONE) {
        int fmt = tc_is_hw_fmt(l->format) && l->hw_sw_format != AV_PIX_FMT_NONE ? l->hw_sw_format : l->format;
        av_bprintf(b, "pix_fmts=%s", av_get_pix_fmt_name(fmt));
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

static int add_sink(transcode_t *t, tc_graph_t *g, int i, const AVFilterInOut *from) {
    tc_lane_t *l = g->outs[i];
    int video = l->type == AVMEDIA_TYPE_VIDEO, pad = from->pad_idx;
    AVFilterContext *last = from->filter_ctx;
    AVBPrint args;
    int rc = 0;
    if (video && g->hw_mode) {
        const AVFrame *in_f = g->ins[0].like;
        int need_scale = (l->width > 0 && l->width != in_f->width) || (l->height > 0 && l->height != in_f->height);
        int sw_fmt = g->ins[0].like_sw_fmt;
        int need_nv12 = (sw_fmt == AV_PIX_FMT_P010 && l->codec->id == AV_CODEC_ID_H264 && in_f->format != AV_PIX_FMT_VIDEOTOOLBOX);
        if (l->out->pixel_format != NULL && l->out->pixel_format[0] != 0 &&
            av_get_pix_fmt(l->out->pixel_format) == AV_PIX_FMT_NV12 && sw_fmt != AV_PIX_FMT_NV12 &&
            in_f->format != AV_PIX_FMT_VIDEOTOOLBOX) {
            need_nv12 = 1;
        }
        g->hw_scale = 0;
        if (need_scale || need_nv12) {
            const char *sname = tc_hw_scale_name(in_f->format);
            const AVFilter *sf = sname != NULL ? avfilter_get_by_name(sname) : NULL;
            AVFilterContext *sctx = sf != NULL ? avfilter_graph_alloc_filter(g->graph, sf, NULL) : NULL;
            if (sf == NULL) {
                rc = AVERROR_FILTER_NOT_FOUND;
            } else if (sctx == NULL) {
                rc = AVERROR(ENOMEM);
            } else {
                enum AVHWDeviceType dtype = tc_hw_dev_type_for_fmt(in_f->format);
                sctx->hw_device_ctx = tc_get_hw_device(t, dtype);
                sctx->extra_hw_frames = TC_PICTURES + 16;
                char sargs[160];
                int w = l->width > 0 ? l->width : -2;
                int h = l->height > 0 ? l->height : -2;
                if (!need_scale) {
                    w = in_f->width;
                    h = in_f->height;
                }
                if (in_f->format == AV_PIX_FMT_CUDA) {
                    snprintf(sargs, sizeof(sargs), "w=%d:h=%d:interp_algo=bicubic%s", w, h, need_nv12 ? ":format=nv12" : "");
                } else if (in_f->format == AV_PIX_FMT_VAAPI) {
                    snprintf(sargs, sizeof(sargs), "w=%d:h=%d%s", w, h, need_nv12 ? ":format=nv12" : "");
                } else {
                    snprintf(sargs, sizeof(sargs), "w=%d:h=%d", w, h);
                }
                rc = avfilter_init_str(sctx, sargs);
                rc = rc < 0 ? rc : avfilter_link(last, (unsigned)pad, sctx, 0);
                if (rc >= 0) {
                    last = sctx;
                    pad = 0;
                    g->hw_scale = 1;
                }
            }
        }
        rc = rc < 0 ? rc : put_filter(g->graph, "buffersink", NULL, &last, &pad);
        g->sinks[i] = last;
        return rc;
    }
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
        int deep = 0;
        for (int k = 0; k < g->n_ins; k++) {
            deep |= is_deep(g->ins[k].like_sw_fmt);
        }
        picture_formats(l, deep, &args);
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
    av_buffer_unref(&in->like_hw_frames);
    in->like_sw_fmt = tc_frame_sw_fmt(f);
    if (tc_is_hw_frame(f)) {
        in->like_hw_frames = av_buffer_ref(f->hw_frames_ctx);
        if (in->like_hw_frames == NULL) {
            return AVERROR(ENOMEM);
        }
    }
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
    if (l->format != f->format || in->like_sw_fmt != tc_frame_sw_fmt(f)) {
        return 0;
    }
    const void *in_hw = in->like_hw_frames != NULL ? in->like_hw_frames->data : NULL;
    const void *f_hw = f->hw_frames_ctx != NULL ? f->hw_frames_ctx->data : NULL;
    if (in_hw != f_hw) {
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

// A copy of `f` in its place, where it lies upside down, as some decoders and `vflip` give it: for what goes wrong with one like
// that.
static int set_right(AVFrame *f) {
    if (f->hw_frames_ctx != NULL || f->linesize[0] >= 0) {
        return 0;
    }
    AVFrame *copy = av_frame_alloc();
    if (copy == NULL) {
        return AVERROR(ENOMEM);
    }
    copy->format = f->format;
    copy->width = f->width;
    copy->height = f->height;
    int rc = av_frame_get_buffer(copy, 0);
    rc = rc < 0 ? rc : av_frame_copy(copy, f);
    rc = rc < 0 ? rc : av_frame_copy_props(copy, f);
    if (rc >= 0) {
        av_frame_unref(f);
        av_frame_move_ref(f, copy);
    }
    av_frame_free(&copy);
    return rc;
}

static int give_source(transcode_t *t, tc_end_t *in, AVFrame *f) {
    if (in->turned) {
        av_frame_remove_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
    }
    in->bits = ((int)(intptr_t)f->opaque) & 0xff;
    f->opaque = NULL;
    f->pts = av_rescale_q(f->pts, f->time_base, in->like->time_base);
    *frame_ticks(f) = av_rescale_q(*frame_ticks(f), f->time_base, in->like->time_base);
    f->time_base = in->like->time_base;
    int rc = set_right(f);
    return rc < 0 ? rc : HEAR(&t->text, av_buffersrc_add_frame_flags(in->src, f, AV_BUFFERSRC_FLAG_PUSH));
}

static void fix_lane(tc_lane_t *l, AVFilterContext *sink, int fallback_sw_fmt) {
    l->format = av_buffersink_get_format(sink);
    if (l->type == AVMEDIA_TYPE_VIDEO) {
        l->width = av_buffersink_get_w(sink);
        l->height = av_buffersink_get_h(sink);
        if (tc_is_hw_fmt(l->format)) {
            AVBufferRef *hwf = av_buffersink_get_hw_frames_ctx(sink);
            const AVHWFramesContext *hwc = hwf != NULL ? (const AVHWFramesContext *)(const void *)hwf->data : NULL;
            l->hw_sw_format = hwc != NULL ? hwc->sw_format : fallback_sw_fmt;
            if (!l->fixed) {
                l->hw_frames_data = hwf != NULL ? (const void *)hwf->data : NULL;
            }
        }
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

// Makes the graph for the frames its inputs have now. GRAPH_AGAIN as with `configure_graph`.
static int32_t make_graph(transcode_t *t, tc_graph_t *g, settled_t *settled) {
    AVFilterInOut *ins = NULL, *outs = NULL;
    avfilter_graph_free(&g->graph);
    g->hw_mode = g->n_ins == 1 && g->ins[0].like_hw_frames != NULL && !g->hw_failed;
    g->hw_scale = 0;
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
        rc = add_sink(t, g, i++, one);
    }
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    return st != 0 ? st : rc < 0 ? status_of(rc) : configure_graph(g->graph, settled);
}

// Builds the graph for the frames its inputs have now, and gives it those.
static int32_t build_graph(transcode_t *t, tc_graph_t *g) {
    settled_t settled = {0};
    int32_t st = 0;
    do {
        st = make_graph(t, g, &settled);
    } while (st == GRAPH_AGAIN);
    settled_free(&settled);
    int i = 0, rc = 0;
    if (st != 0) {
        // If GPU filter graph setup failed (e.g. unsupported format/driver), download to CPU RAM and rebuild in software.
        if (g->hw_mode && g->n_ins == 1 && g->ins[0].held != NULL) {
            g->hw_failed = 1;
            g->hw_mode = 0;
            g->hw_scale = 0;
            int drc = tc_download_frame(g->ins[0].held);
            if (drc >= 0 && learn_frame(t, &g->ins[0], g->ins[0].held) >= 0) {
                return build_graph(t, g);
            }
        }
        return st;
    }
    if (g->hw_mode && g->hw_scale) {
        pion_ffmpeg_lock(&t->lock);
        t->hw_scale = 1;
        pion_ffmpeg_unlock(&t->lock);
    }
    g->plain = 1;
    for (unsigned k = 0; k < g->graph->nb_filters; k++) {
        const AVFilterContext *f = g->graph->filters[k];
        int source = strcmp(f->filter->name, "buffer") == 0 || strcmp(f->filter->name, "abuffer") == 0;
        g->plain &= source || f->nb_outputs == 0 || (f->filter->flags & AVFILTER_FLAG_METADATA_ONLY) != 0;
        will_draw(&t->text, f);
        if (strcmp(f->filter->name, "drawtext") == 0 && (st = look_up(&t->text, g->graph->filters[k])) != 0) {
            return st;
        }
    }
    for (i = 0; i < g->n_outs; i++) {
        fix_lane(g->outs[i], g->sinks[i], g->n_ins > 0 ? g->ins[0].like_sw_fmt : AV_PIX_FMT_NONE);
    }
    for (i = 0; i < g->n_ins && rc >= 0; i++) {
        tc_end_t *in = &g->ins[i];
        rc = in->held != NULL ? give_source(t, in, in->held) : 0;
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

static void set_frame_key(AVFrame *f, int key) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 7, 100)
    if (key) {
        f->flags |= AV_FRAME_FLAG_KEY;
    } else {
        f->flags &= ~AV_FRAME_FLAG_KEY;
    }
#else
    f->key_frame = key ? 1 : 0;
#endif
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
        if (l->dropped && f != NULL && frame_is_key(f)) {
            l->dropped_key = 1;
        }
        for (int64_t i = 0; i < all && st == 0; i++) {
            const AVFrame *from = i < again && l->last->buf[0] != NULL ? l->last : f;
            if (from == NULL) {
                break;
            }
            AVFrame *own = av_frame_clone(from);
            if (own == NULL) {
                return PION_FFMPEG_E_NOMEM;
            }
            if (l->dropped_key) {
                set_frame_key(own, 1);
                l->dropped_key = 0;
            } else if (i != again) {
                set_frame_key(own, 0);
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
            rc = HEAR(&t->text, av_buffersrc_close(in->src, end, AV_BUFFERSRC_FLAG_PUSH));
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
    if (tc_is_hw_frame(f) && !tc_graph_can_stay_hw(t, g, in, f, NULL, NULL)) {
        rc = tc_download_frame(f);
        if (rc < 0) {
            av_frame_free(&f);
            return status_of(rc);
        }
    }
    int changed = !in->known || !is_like(in, f);
    if (changed && g->graph != NULL) { // what went in before comes out first
        int32_t st = 0;
        while (st == 0 && !g->over && (rc = HEAR(&t->text, avfilter_graph_request_oldest(g->graph))) >= 0 && !g->endless) {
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
    rc = rc < 0 ? rc : give_source(t, in, f);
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
            int rc = WHY(HEAR(&t->text, avfilter_graph_request_oldest(g->graph)));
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
        int rc = WHY(HEAR(&t->text, avfilter_graph_request_oldest(next->graph)));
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

// Emojis, arrows, punctuation, what belongs to nobody: text can be read without them. All that is not in here is a letter.
static int is_sign(int32_t c) {
    static const int32_t SIGNS[][2] = {
        {0x20, 0x2F}, {0x3A, 0x40}, {0x5B, 0x60}, {0x7B, 0xBF}, {0xD7, 0xD7}, {0xF7, 0xF7},
        {0x2000, 0x2BFF},                                                       // from general punctuation to arrows
        {0x2E00, 0x2E7F}, {0x2FF0, 0x3004}, {0x3008, 0x3020}, {0x3030, 0x3030}, // punctuation of Chinese and Japanese,
        {0x3036, 0x3037}, {0x303D, 0x303F}, {0x309B, 0x309C}, {0xFE10, 0xFE6F}, // also upright and small,
        {0xFF01, 0xFF0F}, {0xFF1A, 0xFF20}, {0xFF3B, 0xFF40}, {0xFF5B, 0xFF65}, // and as wide as a character
        {0x3200, 0x33FF}, {0x4DC0, 0x4DFF},                                     // in circles and squares; hexagrams
        {0xD800, 0xF8FF}, {0xFFE0, 0xFFFF}, {0x1D000, 0x1D37F}, {0x1F000, 0x1FBFF}, {0xE0000, 0x10FFFF},
    };
    for (size_t i = 0; i < sizeof(SIGNS) / sizeof(SIGNS[0]); i++) {
        if (c >= SIGNS[i][0] && c <= SIGNS[i][1]) {
            return 1;
        }
    }
    return 0;
}

#if defined(PION_FFMPEG_TESTING)
int pion_ffmpeg_test_is_sign(int32_t c) { return is_sign(c); }
#endif

// Those that stand behind a letter as characters of their own, as in text from a Mac, while many a font has only both in one.
static int is_accent(int32_t c) { return (c >= 0x300 && c <= 0x36F) || c == 0x3099 || c == 0x309A; }

// Those that `fonts-noto-cjk` is for: Chinese, Japanese, Korean.
static int is_cjk(int32_t c) {
    return (c >= 0x1100 && c <= 0x11FF) || (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xA960 && c <= 0xA97F) || (c >= 0xAC00 && c <= 0xD7FF) ||
           (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFFDF) || (c >= 0x1AFF0 && c <= 0x1B16F) || (c >= 0x20000 && c <= 0x3FFFF);
}

// 0, or an error that says which letters of the subtitles no font has: with boxes in their place they are no better than left out.
static int32_t lost_letters(lost_text_t *l) {
    enum { MOST = 10 };
    int32_t codes[MOST];
    uint8_t text[MOST * 4 + 1], *to = text;
    char what[128], install[128];
    int n = 0, more = 0, cjk = 0;
    for (; l->looked < l->n && !more; l->looked++) {
        int32_t code = l->at[l->looked].code;
        int i = 0;
        while (i < n && codes[i] != code) {
            i++;
        }
        if (code <= 0 || l->at[l->looked].chosen || is_sign(code) || (is_accent(code) && !l->apart) || i < n) {
            continue;
        }
        if (n == MOST) {
            more = 1;
            continue;
        }
        codes[n++] = code;
        cjk += is_cjk(code);
        PUT_UTF8((uint32_t)code, uint8_t byte, *to++ = byte;)
    }
    if (n == 0) {
        return 0;
    }
    *to = 0;
    snprintf(what, sizeof(what), "no font has %s%s, which the subtitles write", (char *)text, more ? " and others" : "");
    snprintf(install, sizeof(install), "install one that does, as with `apt install%s%s`", cjk > 0 ? " fonts-noto-cjk" : "", cjk < n ? " fonts-noto-core" : "");
    return say_no_font(what, install);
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
        int32_t lost = st < 0 ? 0 : t->text.none != 0 ? no_font(&t->text) : t->letters ? lost_letters(&t->text) : 0;
        st = lost != 0 ? lost : st;
    }
    av_frame_free(&f);
    pion_ffmpeg_lock(&t->lock);
    t->filter_ended = 1;
    t->status = st == 1 ? AVERROR_EXIT : st; // 1: somebody ended it before its time
    t->why = t_why;
    t->bsf = t_bsf;
    pion_ffmpeg_cond_broadcast(&t->cond);
    pion_ffmpeg_unlock(&t->lock);
}

// ---------------------------------------------------------------------------------------------
// Encoding and writing: the caller's thread
// ---------------------------------------------------------------------------------------------

static int32_t tc_pass_on(tc_output_t *o, tc_lane_t *l, AVPacket *pkt) {
    writer_t *w = o->w;
    if (is_mov(w->fmt->oformat) && pkt->pts != AV_NOPTS_VALUE && pkt->dts != AV_NOPTS_VALUE && av_sat_sub64(pkt->pts, pkt->dts) > INT32_MAX) {
        return PION_FFMPEG_E_CONTAINER;
    }
    int rc = w->n_subtitles > 0 && pkt->dts != AV_NOPTS_VALUE ? write_cues(w, near_us(pkt->dts, l->e.st->time_base)) : 0;
    rc = rc >= 0 && l->copied ? headers_in_band(w->fmt->oformat, l->e.st, pkt) : rc;
    rc = rc >= 0 && l->copied ? stsd_packet(w->fmt->oformat, l->e.st, l->turn, &l->stsd, pkt) : rc;
    rc = rc >= 0 && l->copied ? sets_turn(w->fmt->oformat, l->e.st, &l->turn, pkt) : rc;
    rc = rc < 0 ? rc : WHY(write_next(w->fmt, l->e.st, pkt));
    return rc < 0 ? status_of(rc) : 0;
}

// Drops trailing hidden packets that no later visible packet in `q` needs to decode
// (possible when `stop` cuts between a hidden reference and its B-pictures).
static void trim_hidden_tail(packets_t *q) {
    while (q->n > 0 && is_hidden(q->at[q->n - 1])) {
        AVPacket *pkt = q->at[--q->n];
        q->bytes -= (int64_t)pkt->size + COPY_HELD_EACH;
        av_packet_free(&pkt);
    }
}

// As `put_ends`, of the only piece.
static int32_t tc_put_ends(tc_output_t *o, tc_lane_t *l, int over) {
    writer_t *w = o->w;
    packets_t *q = &l->ends;
    if (over) {
        trim_hidden_tail(q);
    }
    if (over && q->n > 0) {
        const int hides = w->outlet == NULL && is_mp4(w->fmt->oformat);
        if (hides) {
            end_exactly(w->fmt, l->e.st);
        }
        move_behind(q, l->end, !hides);
    }
    int32_t st = 0;
    for (int i = 0; i < q->n; i++) {
        l->end = over ? l->end : FFMAX(l->end, shown_until(q->at[i]));
        st = st == 0 ? tc_pass_on(o, l, q->at[i]) : st;
        av_packet_free(&q->at[i]);
    }
    q->n = 0;
    q->bytes = 0;
    return st;
}

static int32_t tc_write(tc_output_t *o, tc_lane_t *l, AVPacket *pkt) {
    writer_t *w = o->w;
    const AVCodecParameters *par = l->e.st->codecpar;
    if (l->copied && l->type == AVMEDIA_TYPE_AUDIO && par->sample_rate > 0) { // counted in samples, whatever the ticks are
        int samples = av_get_audio_frame_duration2(l->e.st->codecpar, pkt->size);
        pkt->pts = pkt->dts = av_rescale_delta(l->e.clock, pkt->dts, (AVRational){1, par->sample_rate},
                                               samples > 0 ? samples : FFMAX(par->frame_size, 0), &l->rescale, l->e.st->time_base);
        pkt->duration = av_rescale_q(pkt->duration, l->e.clock, l->e.st->time_base);
    } else {
        av_packet_rescale_ts(pkt, l->e.clock, l->e.st->time_base);
    }
    int64_t in_pts = pkt->pts;
    if (l->mov_copy && pkt->dts != AV_NOPTS_VALUE) {
        if ((pkt->flags & AV_PKT_FLAG_KEY) != 0 && l->clip_dts != AV_NOPTS_VALUE &&
            (pkt->dts < l->clip_dts ||
             (pkt->dts == l->clip_dts &&
              ((pkt->flags & AV_PKT_FLAG_DISCARD) != 0 ||
               (pkt->pos >= 0 && l->clip_pos >= 0 && pkt->pos <= l->clip_pos))))) {
            l->crossed = 1;
        }
        if (l->clip_dts == AV_NOPTS_VALUE || pkt->dts > l->clip_dts) {
            l->clip_dts = pkt->dts;
        }
        if (pkt->pos >= 0 && pkt->pos > l->clip_pos) {
            l->clip_pos = pkt->pos;
        }
    }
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
    if (l->mov_copy) {
        const int perm = ((intptr_t)pkt->opaque & 1) != 0, last = ((intptr_t)pkt->opaque & 2) != 0; // `last`: the film shows none behind it
        pkt->opaque = NULL;
        int hidden_ok = w->outlet == NULL && is_mp4(w->fmt->oformat) && pkt->pts != AV_NOPTS_VALUE && pkt->pts < 0;
        if (l->crossed && in_pts != AV_NOPTS_VALUE && pkt->pts > in_pts && !hidden_ok) {
            return PION_FFMPEG_E_COPY_EDITS;
        }
        if ((pkt->flags & AV_PKT_FLAG_DISCARD) != 0) {
            if (perm && !hidden_ok && pkt->pts != AV_NOPTS_VALUE &&
                (l->perm_pts == AV_NOPTS_VALUE || pkt->pts < l->perm_pts)) {
                l->perm_pts = pkt->pts;
            }
        } else {
            l->seen_vis = 1;
            if (l->perm_pts != AV_NOPTS_VALUE && pkt->pts != AV_NOPTS_VALUE &&
                (pkt->pts >= l->perm_pts || l->crossed || (pkt->flags & AV_PKT_FLAG_KEY) != 0)) {
                return PION_FFMPEG_E_COPY_EDITS;
            }
        }
        const int unseen = l->seen_vis && is_hidden(pkt);
        const int64_t end = FFMAX(l->end, shown_until(pkt));
        l->end = unseen ? l->end : end;
        int32_t st = awaits_end(&l->ends, pkt, unseen) ? keep_packet(&l->ends.bytes, &l->ends, pkt, COPY_HELD_BYTES) : PION_FFMPEG_E_LIMIT;
        if (st != PION_FFMPEG_E_LIMIT) {
            return st == 0 && last ? tc_put_ends(o, l, 1) : st;
        }
        st = tc_put_ends(o, l, 0);
        l->end = FFMAX(l->end, end);
        if (st != 0) {
            return st;
        }
    }
    return tc_pass_on(o, l, pkt);
}

// Now, or once there is a header.
static int32_t write_or_keep(tc_lane_t *l, AVPacket *pkt) {
    tc_output_t *o = l->out;
    l->gave = 1;
    pkt->stream_index = l->e.st->index;
    return o->header ? tc_write(o, l, pkt) : keep_packet(&o->held_bytes, &o->held, pkt, TC_HELD);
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
        int src_key = frame_is_key(f);
        int64_t pts_us = f->pts != AV_NOPTS_VALUE ? av_rescale_q(f->pts, l->e.clock, US) : AV_NOPTS_VALUE;
        f->quality = c->global_quality;
        int32_t kf_st = kf_mark_frame(l->e.kf, f, f->pts, pts_us, src_key, w->measured == NULL);
        if (kf_st != 0) {
            return kf_st;
        }
        if (f->sample_aspect_ratio.num != 0) {
            c->sample_aspect_ratio = f->sample_aspect_ratio;
        }
        if (is_svt(c->codec)) {
            int rc = set_right(f);
            if (rc < 0) {
                return status_of(rc);
            }
        }
        if (f->hw_frames_ctx == NULL && c->hw_frames_ctx != NULL) {
            if (l->surface == NULL && (l->surface = av_frame_alloc()) == NULL) {
                return PION_FFMPEG_E_NOMEM;
            }
            int rc = av_hwframe_get_buffer(c->hw_frames_ctx, l->surface, 0);
            rc = rc < 0 ? rc : av_hwframe_transfer_data(l->surface, f, 0);
            rc = rc < 0 ? rc : av_frame_copy_props(l->surface, f);
            if (rc < 0) {
                av_frame_unref(l->surface);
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
        if (w->measured == NULL) {
            int32_t kf_st = kf_check_packet(l->e.kf, c->codec, l->e.clock, w->pkt);
            if (kf_st != 0) {
                av_packet_unref(w->pkt);
                return kf_st;
            }
        }
        if (w->pkt->duration == 0 && l->type == AVMEDIA_TYPE_VIDEO) {
            w->pkt->duration = l->e.shown; // before 6.1 none says it
        }
        int32_t st = 0;
        l->gave = 1;
        if (w->measured == NULL) {
            l->at_us = w->pkt->dts == AV_NOPTS_VALUE ? l->at_us : FFMAX(l->at_us, near_us(w->pkt->dts, l->e.clock));
            st = write_or_keep(l, w->pkt);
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
        int desc_fmt = tc_is_hw_frame(f) ? tc_frame_sw_fmt(f) : f->format;
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(desc_fmt);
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
        int32_t size = check_size(l->codec, f->width, f->height);
        if (size != 0) {
            return size;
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
        if (tc_is_hw_frame(f) && rc >= 0) {
            c->hw_frames_ctx = av_buffer_ref(f->hw_frames_ctx);
            if (c->hw_frames_ctx == NULL) {
                return PION_FFMPEG_E_NOMEM;
            }
            l->hw_zero_copy = 1;
        } else if (l->hw != NULL && rc >= 0) {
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
    if (st == 0 && e->is_usual) {
        set_usual_rate(c, l->codec, f->width, f->height, l->fps);
    }
    if (st == 0 && l->type == AVMEDIA_TYPE_VIDEO && l->e.kf != NULL) {
        st = kf_prepare_encoder(l->e.kf, l->codec, o->video_options, &more);
    }
    st = st == 0 ? (l->type == AVMEDIA_TYPE_VIDEO ? open_pictures : open_encoder)(o->w->fmt->oformat, e, l->codec, "", more) : st;
    av_dict_free(&more);
    c = e->ctx;
    if (st == 0 && l->type == AVMEDIA_TYPE_VIDEO && chip_encodes(c, l->codec)) {
        pion_ffmpeg_lock(&o->t->lock);
        o->t->hw_encode = 1;
        o->t->hw_zero_copy |= l->hw_zero_copy && l->from >= 0 && o->t->streams[l->from].by_chip;
        pion_ffmpeg_unlock(&o->t->lock);
    }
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
    if (o->extras != NULL && o->extras->tags != NULL) {
        int32_t tst = tags_put(w->fmt, o->extras->tags);
        if (tst != 0) {
            return tst;
        }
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
            rc = open_fresh(&w->fmt->pb, url, &w->fmt->interrupt_callback);
        }
    }
    // As in `remux_start`: written with the end, chapters are not longer than a film that `stop` cut short.
    int later = is_mov(w->fmt->oformat) && w->outlet == NULL && o->cfg[PION_FFMPEG_WCFG_INDEX_FIRST] == 0 && o->names[strlen(o->names) + 1] == 0;
    o->chapters = w->fmt->nb_chapters;
    w->fmt->nb_chapters = later ? 0 : o->chapters;
    for (int i = 0; rc >= 0 && i < o->n_lanes; i++) {
        tc_lane_t *l = o->lanes[i];
        rc = l->turn = l->copied ? sets_stay(w->fmt->oformat, l->e.st, 0) : 0;
    }
    rc = rc < 0 ? rc : WHY(avformat_write_header(w->fmt, NULL));
    w->fmt->nb_chapters = o->chapters;
    if (rc >= 0) {
        w->header_open = 1;
        for (int i = 0; i < o->n_lanes; i++) {
            if (o->lanes[i]->copied) {
                stsd_init(w->fmt, o->lanes[i]->e.st, w->outlet != NULL, &o->lanes[i]->stsd);
            }
        }
    }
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

static int32_t tc_item(const tc_item_t *item) {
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
    l->came_us = FFMAX(l->came_us, near_us(av_sat_add64(item->frame->pts, *frame_ticks(item->frame)), item->frame->time_base));
    return l->type == AVMEDIA_TYPE_AUDIO ? tc_blocks(l, item->frame) : tc_encode(l, item->frame);
}

// Turns a subtitle into the container's own form. 0 and an empty packet: it shows no text.
static int32_t convert_cue(tc_lane_t *l, AVPacket *pkt) {
    AVSubtitle sub = {0};
    AVPacket *made = NULL;
    AVBPrint line;
    int got = 0;
    cue_t cue = {.start = near_us(pkt->pts, l->cues->pkt_timebase), .order = l->samples++};
    cue.end = cue.start + (pkt->duration > 0 ? FFMAX(near_us(pkt->duration, l->cues->pkt_timebase), 1) : CUE_OPEN_US);
    int rc = pkt->size > 0 ? avcodec_decode_subtitle2(l->cues, &sub, &got, pkt) : 0;
    av_packet_unref(pkt);
    av_bprint_init(&line, 0, INT32_MAX);
    int32_t st = rc < 0 ? rc == AVERROR(ENOMEM) ? PION_FFMPEG_E_NOMEM : TC_DAMAGE : 0;
    if (st == 0 && got) {
        cue_text(&sub, l->cues->codec_id, &line);
        cue.line = line.str;
        st = !av_bprint_is_complete(&line) ? PION_FFMPEG_E_NOMEM : line.len > 0 ? encode_cue(l->e.ctx, &cue, cue.order, &made) : 0;
    }
    if (st == 0 && made != NULL) {
        av_packet_move_ref(pkt, made);
    }
    av_packet_free(&made);
    av_bprint_finalize(&line, NULL);
    if (got) {
        avsubtitle_free(&sub);
    }
    return st;
}

// Writes what is copied; empties the packet.
static int32_t tc_copied(transcode_t *t, tc_lane_t *l, AVPacket *pkt) {
    int32_t st = l->out->header ? 0 : begin_output(l->out);
    if (pkt == NULL) {
        l->done = 1;
        if (st == 0 && l->mov_copy && l->perm_pts != AV_NOPTS_VALUE && !l->seen_vis) {
            return PION_FFMPEG_E_COPY_EDITS;
        }
        return st == 0 && l->out->header ? tc_put_ends(l->out, l, 1) : st;
    }
    if (!l->mov_copy || !is_hidden(pkt)) {
        l->came_us = FFMAX(l->came_us, near_us(shown_until(pkt), t->streams[l->from].st->time_base));
    }
    if (st == 0 && l->cues != NULL) {
        st = convert_cue(l, pkt);
        if (pkt->data == NULL) {
            return st;
        }
    }
    return st == 0 ? write_or_keep(l, pkt) : st;
}

// Tells the reading thread how far the encoders are.
static void tell_pace(transcode_t *t) {
    int64_t least = INT64_MAX;
    for (int i = 0; i < t->n_outs; i++) {
        for (int k = 0; k < t->outs[i]->n_lanes; k++) {
            const tc_lane_t *l = t->outs[i]->lanes[k];
            least = l->copied || l->done ? least : FFMIN(least, l->at_us);
        }
    }
    pion_ffmpeg_lock(&t->lock);
    if (t->paced_us != least) {
        t->paced_us = least;
        pion_ffmpeg_cond_broadcast(&t->cond);
    }
    pion_ffmpeg_unlock(&t->lock);
}

// How far the first output is, 0 where it has no stream yet. Its first one says so, or the next one where that ended with
// nothing to be seen, as pictures do that an edit list hides.
static int64_t done_us(const transcode_t *t) {
    const int n = t->n_outs > 0 ? t->outs[0]->n_lanes : 0;
    int64_t us = 0;
    for (int i = 0, goes_on = 1; i < n && goes_on; i++) {
        us = t->outs[0]->lanes[i]->came_us;
        goes_on = t->outs[0]->lanes[i]->done && us <= 0;
    }
    return us;
}

// Ends both threads and forgets what lies between them.
static void tc_join(transcode_t *t) {
    pion_ffmpeg_lock(&t->lock);
    a_store64(&t->quit, 1);
    pion_ffmpeg_cond_broadcast(&t->cond);
    pion_ffmpeg_unlock(&t->lock);
    for (; t->running > 0; t->running--) {
        pion_ffmpeg_thread_join(t->threads_at[t->running - 1]);
    }
    for (; t->n > 0; t->n--, t->first = (t->first + 1) % TC_BLOCKS) {
        av_frame_free(&t->items[t->first].frame);
    }
    t->pictures = 0;
}

// Whether an input breaks off before all was there that somebody wanted. Asked once the filters and copies are done, since
// only then is it known what that was; how far ahead a decoder worked must not count, for that differs from run to run.
static void look_for_cut(transcode_t *t) {
    t->looked = 1;
    tc_join(t);
    for (int i = 0; i < t->n_sources && t->cut == 0; i++) {
        reader_t *r = t->sources[i].r;
        const uint64_t unread = r->unread;
        int wanted = 0;
        for (unsigned k = 0; k < r->fmt->nb_streams; k++) {
            const tc_stream_t *s = stream_at(t, i, (int)k);
            if (s != NULL && s->ran_out) {
                wanted = 1;
            } else {
                r->unread |= stream_bit((int)k);
            }
        }
        if (wanted && breaks_off(r, t->sources[i].end_us)) {
            t->cut = PION_FFMPEG_E_INPUT_CUT;
            t->cut_at = i;
        }
        r->unread = unread; // `look_for_key` goes back in it, by all that is read
    }
}

// Whether a video that was copied lacks a keyframe in the clip to begin with, behind the same question. An address gives
// nothing again, so what came of it is kept.
static int32_t look_for_key(transcode_t *t) {
    for (int i = 0; i < t->n_outs; i++) {
        for (int k = 0; k < t->outs[i]->n_lanes; k++) {
            const tc_lane_t *l = t->outs[i]->lanes[k];
            const tc_stream_t *s = l->copied && l->type == AVMEDIA_TYPE_VIDEO ? &t->streams[l->from] : NULL;
            const tc_source_t *c = s == NULL ? NULL : &t->sources[s->source];
            if (s == NULL || s->is_seen || s->rest.none || c->r->net != NULL) {
                continue;
            }
            part_t part;
            int rc = find_part(c->r, t->pkt, s->st->index, PION_FFMPEG_UNKNOWN, FFMAX(c->start_us, c->asked_us), c->end_us, tc_is_closed, t, &part);
            if (rc < 0 || part.shows) {
                return rc < 0 ? status_of(rc) : lacks_key(s->source, s->st->index);
            }
        }
    }
    return 0;
}

// Why an input gives no more, with the words for it.
static int32_t cut_reason(transcode_t *t) {
    if (t->cut == PION_FFMPEG_E_INPUT_CUT) {
        reader_t *r = t->sources[t->cut_at].r;
        if (r->cut > 0) {
            return cut_says(r, NULL);
        }
        return r->net != NULL ? bsf_says(PION_FFMPEG_E_INPUT_CUT, "what the address gives" TC_KEEP)
                              : bsf_says(PION_FFMPEG_E_INPUT_CUT, "clip %d" TC_KEEP, t->cut_at + 1);
    }
    int32_t st = t->cut;
    for (int i = 0; i < t->n_sources; i++) {
        st = t->sources[i].r->net == NULL ? st : (int32_t)net_leave(t->sources[i].r->net, st);
    }
    return st;
}

static void close_sources(transcode_t *t) {
    for (; t->copies_first < t->copies_end; t->copies_first++) {
        av_packet_free(&t->copies[t->copies_first].pkt);
    }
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
        undated_reset(&s->undated);
        tc_drop_tail(s);
        free(s->tail.at);
        s->tail = (packets_t){0};
        free(s->vis.pos);
        s->vis = (vis_pos_t){0};
    }
    for (int i = 0; i < t->n_sources; i++) {
        tc_source_t *c = &t->sources[i];
        drop_early(c, c->early.n);
        if (c->r != NULL && c->r->net != NULL) {
            c->r->net->stop = c->r->net->gone = NULL; // saying goodbye has a time of its own
        }
        close_source(&c->r);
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
    for (int i = 0; i < o->n_lanes; i++) { // of a copy that `stop` ended, or that was over before there was a header
        int32_t st = tc_put_ends(o, o->lanes[i], 1);
        if (st != 0) {
            return st;
        }
    }
    int rc = w->n_subtitles > 0 ? write_cues(w, INT64_MAX) : 0;
    if (rc >= 0) {
        for (int i = 0; i < o->n_lanes; i++) {
            stsd_before_trailer(w->fmt->oformat, o->lanes[i]->e.st, &o->lanes[i]->stsd);
        }
        w->header_open = 0;
        rc = WHY(av_write_trailer(w->fmt));
    }
    drop_unfinished_muxer(w->fmt, &w->header_open);
    rc = rc >= 0 && tc_is_closed(t) ? AVERROR_EXIT : rc;
    int64_t size = w->outlet != NULL ? avio_tell(w->fmt->pb) : avio_size(w->fmt->pb);
    o->bytes = FFMAX(size, 0);
    int closed = w->outlet != NULL ? outlet_flush(w->fmt) : avio_closep(&w->fmt->pb);
    rc = rc < 0 ? rc : closed;
    if (rc >= 0 && w->outlet == NULL && is_mov(w->fmt->oformat)) {
        int multi = 0;
        for (int i = 0; i < o->n_lanes; i++) {
            multi |= o->lanes[i]->stsd.multi;
        }
        if (multi) {
            rc = stsd_fix_file(o->temp);
        }
    }
    return rc < 0 ? status_of(rc) : 0;
}

// Whether there is a picture, or sound where there are to be none. Of what an address gives a copy asks the same.
static int has_begun(const tc_output_t *o) {
    const tc_lane_t *lead = NULL;
    for (int i = 0; i < o->n_lanes; i++) {
        const tc_lane_t *l = o->lanes[i];
        if (l->type == AVMEDIA_TYPE_VIDEO || (l->type == AVMEDIA_TYPE_AUDIO && (lead == NULL || lead->type != AVMEDIA_TYPE_VIDEO))) {
            if (lead == NULL || lead->type != l->type || l->came || (l->copied && l->gave)) {
                lead = l;
            }
        }
    }
    return lead == NULL || lead->came || (lead->copied && lead->gave);
}

// Every encoder is at its end. The inputs are closed first, since an output may take the place of one.
static int32_t tc_finish(transcode_t *t) {
    tc_join(t);
    if (tc_is_closed(t)) { // the threads ended for that, not because there was no more
        return AVERROR_EXIT;
    }
    int live = t->sources[0].r->net != NULL;
    close_sources(t);
    int32_t st = 0;
    for (int i = 0; i < t->n_outs && st == 0; i++) {
        int gave = 0;
        for (int k = 0; k < t->outs[i]->n_lanes; k++) {
            gave |= t->outs[i]->lanes[k]->gave;
        }
        st = gave && t->outs[i]->header && (!live || has_begun(t->outs[i])) ? 0 : PION_FFMPEG_E_EMPTY;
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
            drop_unfinished_muxer(o->w->fmt, &o->w->header_open);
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
    int64_t encoded = -1;
    tc_join(t);
    for (int i = 0; i < t->n_outs; i++) {
        tc_output_t *o = t->outs[i];
        for (int k = 0; k < o->n_lanes && st == 0; k++) {
            st = !o->lanes[k]->opened ? PION_FFMPEG_E_EMPTY : o->lanes[k]->done || o->lanes[k]->copied ? 0 : end_lane(o->lanes[k]);
            encoded = o->lanes[k]->copied ? encoded : FFMAX(encoded, o->lanes[k]->at_us);
        }
    }
    for (; t->copies_first < t->copies_end && st == 0; t->copies_first++) { // as far as the encoders came
        tc_copy_t *one = &t->copies[t->copies_first];
        if (one->pkt == NULL || encoded < 0 || near_us(one->pkt->dts, t->streams[one->to->from].st->time_base) <= encoded) {
            st = tc_copied(t, one->to, one->pkt);
            st = st == TC_DAMAGE ? 0 : st;
        }
        av_packet_free(&one->pkt);
    }
    for (int i = 0; i < t->n_outs; i++) {
        tc_output_t *o = t->outs[i];
        for (int k = 0; k < o->n_lanes && st == 0; k++) {
            tc_lane_t *l = o->lanes[k];
            if (l->copied) {
                l->done = 1;
            }
        }
        cut_chapters(o->w->fmt, done_us(t));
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

// Under the lock: nothing comes behind what already waits.
static int is_all_there(const transcode_t *t) {
    return t->filter_ended && (t->copying == 0 || t->lost != 0 || t->status != 0);
}

// Under the lock: whether the next packet that is copied may go. Not before the encoders are as far, so that `stop` ends all
// streams at one time; unless so many wait that nobody could go on.
static int is_copy_due(const transcode_t *t) {
    if (t->copies_first == t->copies_end) {
        return 0;
    }
    const tc_copy_t *one = &t->copies[t->copies_first];
    return one->pkt == NULL || one->pkt->dts == AV_NOPTS_VALUE || t->copies_bytes >= TC_AHEAD || t->filter_ended ||
           near_us(one->pkt->dts, t->streams[one->to->from].st->time_base) <= t->paced_us;
}

// Whether the outputs end with what is encoded by now. An address gives nothing again, so there `stop` only ends the input,
// and what came waits for nobody but the encoders; unless a filter would go on for ever behind the end.
static int is_stop_due(transcode_t *t) {
    if (a_load64(&t->stopped) == 0) {
        return 0;
    }
    int drains = t->sources[0].r->net != NULL && !t->drained;
    for (int i = 0; i < t->n_graphs; i++) {
        drains &= !t->graphs[i].endless;
    }
    return !drains;
}

// One frame on, or waits for one until `until`. 1 = more, 0 = complete, EAGAIN = nothing came, TC_DAMAGE = a piece of an
// input is lost, and the next step goes on behind it. TC_CUT = all that came is encoded, but an input is not at its end.
static int32_t tc_step_one(transcode_t *t, int64_t until) {
    tc_item_t item = {0};
    tc_copy_t copy = {NULL, NULL};
    int32_t st = 1;
    int copies = 0;
    if (is_stop_due(t)) {
        if (all_done(t)) { // the connection broke, and all that came is encoded
            for (int i = 0; i < t->n_outs; i++) {
                cut_chapters(t->outs[i]->w->fmt, done_us(t));
            }
            st = 0;
        } else {
            st = tc_stop_here(t);
        }
        st = st == 0 ? tc_finish(t) : st;
        return st;
    }
    pion_ffmpeg_lock(&t->lock);
    while (t->n == 0 && !is_copy_due(t) && !is_all_there(t) && !t->damage && !tc_is_over(t) && !is_stop_due(t)) {
        int64_t left = until - now_us();
        if (left <= 0) {
            break;
        }
        pion_ffmpeg_cond_wait_for(&t->cond, &t->lock, (int32_t)FFMIN(left / 1000 + 1, 1000));
    }
    if (t->damage) {
        st = TC_DAMAGE;
        t->damage = 0;
    } else if (is_copy_due(t)) {
        copy = t->copies[t->copies_first++];
        t->copies_bytes -= copy.pkt == NULL ? 0 : (int64_t)copy.pkt->size + COPY_HELD_EACH;
        pion_ffmpeg_cond_broadcast(&t->cond);
    } else if (t->n > 0) {
        item = t->items[t->first];
        t->first = (t->first + 1) % TC_BLOCKS;
        t->n--;
        t->pictures -= item.frame != NULL && item.to->type == AVMEDIA_TYPE_VIDEO;
        pion_ffmpeg_cond_broadcast(&t->cond);
    } else {
        st = !is_all_there(t) ? AVERROR(EAGAIN) : t->status != 0 ? t->status : t->copying > 0 ? t->lost : 0;
        if (is_all_there(t) && st < 0) {
            tc_take_why(st, t->status != 0 ? &t->why : &t->lost_why, t->status != 0 ? &t->bsf : &t->lost_bsf);
        }
        st = t->cut != 0 && (st == 0 || st == PION_FFMPEG_E_EMPTY) ? TC_CUT : st;
    }
    copies = t->copying > 0 || t->copies_first < t->copies_end;
    pion_ffmpeg_unlock(&t->lock);
    if (a_load64(&t->stopped) != 0 && (st == 0 || st == PION_FFMPEG_E_EMPTY || st == TC_CUT)) {
        t->drained = 1;
        return tc_step_one(t, until);
    }
    if (!t->looked && (st == 0 || st == PION_FFMPEG_E_EMPTY)) {
        look_for_cut(t);
        int32_t key = t->cut != 0 ? 0 : look_for_key(t);
        st = t->cut != 0 ? TC_CUT : key != 0 ? key : st;
    }
    if (st < 0 || st == TC_DAMAGE || st == TC_CUT) {
        return st;
    }
    if (st == 0) {
        return tc_finish(t);
    }
    if (copy.to != NULL) {
        st = tc_copied(t, copy.to, copy.pkt);
        av_packet_free(&copy.pkt);
        return st == 0 ? 1 : st;
    }
    st = tc_item(&item);
    av_frame_free(&item.frame);
    if (copies) {
        tell_pace(t);
    }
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
        avcodec_free_context(&l->cues);
        encoder_free(&l->e);
        av_dict_free(&l->late);
        for (int k = 0; k < l->ends.n; k++) {
            av_packet_free(&l->ends.at[k]);
        }
        free(l->ends.at);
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
            av_buffer_unref(&g->ins[k].like_hw_frames);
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
        hw_keep_destroy(&t->streams[i].hw_keep);
        undated_free(&t->streams[i].undated);
    }
    free(t->streams);
    for (int i = 0; i < (int)COUNT(t->hw_devs); i++) {
        av_buffer_unref(&t->hw_devs[i]);
    }
    for (int i = 0; i < t->n_sources; i++) {
        free(t->sources[i].mem);
        free(t->sources[i].early.at);
        input_drop(&t->sources[i].input);
    }
    free(t->sources);
    free(t->copies);
    free_files(&t->files);
    free(t->names);
    lost_clear(&t->text);
    av_packet_free(&t->pkt);
    pion_ffmpeg_cond_free(&t->cond);
    pion_ffmpeg_lock_free(&t->lock);
    free(t);
}

static int32_t tc_open_decoder(transcode_t *t, tc_stream_t *s) {
    int want_hw = s->st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && t->sources[s->source].hardware;
    if (want_hw) {
        int32_t st = new_decoder_with(t->sources[s->source].r, s->st, 1, tc_get_hw_device, t, &s->ctx, NULL);
        if (st == 0) {
            s->hw_active = s->ctx->hw_device_ctx != NULL;
            return 0;
        }
        avcodec_free_context(&s->ctx);
    }
    s->hw_active = 0;
    return new_decoder(t->sources[s->source].r, s->st, 0, &s->ctx, NULL);
}

// The stream `index` of a source for whoever asks for it, with a decoder if they need one: its number in `t->streams`, or
// an error.
static int32_t use_stream(transcode_t *t, int source, int index, int decoded) {
    for (int i = 0; i < t->n_streams; i++) {
        tc_stream_t *s = &t->streams[i];
        if (s->source == source && s->st->index == index) {
            int32_t st = 0;
            if (decoded && s->ctx == NULL) {
                st = tc_open_decoder(t, s);
                s->ended = s->over = 0;
            }
            return st != 0 ? st : i;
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
    s->dts = s->next_dts = s->last_pts = s->resample = s->end_pts = s->tail_dts = s->in_dts = AV_NOPTS_VALUE;
    s->edit = NO_EDIT;
    s->read_us = PION_FFMPEG_UNKNOWN;
    s->clip_pos = -1;
    s->vis0_ts = s->st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && is_container(t->sources[source].r, "mov")
                     ? first_vis_index_ts(s->st)
                     : AV_NOPTS_VALUE;
    s->tick = (AVRational){1, 1};
    s->ended = s->over = !decoded;
    int32_t st = decoded ? tc_open_decoder(t, s) : 0;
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
    if (*s == 'v' || *s == 'V' || *s == 'a' || *s == 's') {
        *type = *s == 'a' ? AVMEDIA_TYPE_AUDIO : *s == 's' ? AVMEDIA_TYPE_SUBTITLE : AVMEDIA_TYPE_VIDEO;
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
        int known = is_film(st, AVMEDIA_TYPE_VIDEO) || is_film(st, AVMEDIA_TYPE_AUDIO) || is_film(st, AVMEDIA_TYPE_SUBTITLE);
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
static int32_t best_stream(const transcode_t *t, enum AVMediaType type, int *source, int *index) {
    int64_t best = 0;
    int32_t none = PION_FFMPEG_E_NO_STREAM;
    *source = -1;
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
            if (size == 0 && went_by(t->sources[i].r)) {
                none = PION_FFMPEG_E_INDEX_LAST; // only a packet says how large MPEG-4 Part 2 is
            }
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
            *source = i;
            *index = at;
        }
    }
    return *source < 0 ? none : 0;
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
            int32_t s = use_stream(t, source, index, 1);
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

// The time a clip starts at goes into the timecode as well.
static int move_clock(tc_lane_t *l) {
    const tc_stream_t *from = &l->out->t->streams[l->from];
    const tc_source_t *c = &l->out->t->sources[from->source];
    if (l->type != AVMEDIA_TYPE_VIDEO || c->start_us <= 0) {
        return 0;
    }
    AVRational fps = av_guess_frame_rate(c->r->fmt, from->st, NULL);
    return fps.num > 0 && fps.den > 0 ? clock_move(&l->e.st->metadata, fps, av_rescale(c->start_us, fps.num, INT64_C(1000000) * fps.den)) : 0;
}

// Which encoder made a stream, as the `ffmpeg` command says it, unless the caller does.
static int say_encoder(AVStream *st, const AVCodec *codec, int is_exact) {
    char told[128];
    snprintf(told, sizeof(told), "%s %s", is_exact ? "Lavc" : LIBAVCODEC_IDENT, codec->name);
    return av_dict_set(&st->metadata, "encoder", told, AV_DICT_DONT_OVERWRITE);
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
    int said = st == 0 && (bits > 0 || is_quality_said(l->codec, c, dict));
    const AVDictionaryEntry *list = av_dict_get(dict, "x265-params", NULL, AV_DICT_MATCH_CASE);
    if (st == 0 && (list != NULL || is_svt(l->codec))) { // for `set_pass`, and for `is_list_wrong`, which tries without the list
        int rc = list != NULL ? av_dict_set(&l->late, list->key, list->value, 0) : av_dict_copy(&l->late, dict, 0);
        rc = rc >= 0 && bits > 0 ? av_dict_set(&l->late, "b", NULL, 0) : rc;
        st = rc < 0 ? status_of(rc) : 0;
    }
    if (strcmp(l->codec->name, "libopenh264") == 0) {
        set_openh264(c, dict); // what `dict` says itself comes after it
    }
    e->is_either = takes_either(c, l->codec, dict);
    if (st == 0) {
        int rc = WHY(av_opt_set_dict2(c, &dict, AV_OPT_SEARCH_CHILDREN));
        st = rc < 0 ? status_of(rc) : av_dict_count(dict) != 0 ? unknown_option(l->codec->name, dict) : 0;
    }
    av_dict_free(&dict);
    if (bits > 0) {
        c->bit_rate = bits;
    } else if (l->type == AVMEDIA_TYPE_VIDEO && !said && (c->flags & AV_CODEC_FLAG_QSCALE) == 0) {
        c->bit_rate = 0;
        e->is_usual = 1;
    }
    if (st == 0) {
        const tc_stream_t *from = l->from < 0 ? NULL : &o->t->streams[l->from];
        int rc = from == NULL ? 0 : av_dict_copy(&e->st->metadata, from->st->metadata, 0);
        if (rc >= 0 && from != NULL) {
            rc = av_dict_set(&e->st->metadata, "encoder", NULL, 0);
            rc = rc < 0 ? rc : move_clock(l);
        }
        rc = rc < 0 ? rc : av_dict_copy(&e->st->metadata, tags, 0);
        rc = rc < 0 ? rc : say_encoder(e->st, l->codec, (c->flags & AV_CODEC_FLAG_BITEXACT) != 0);
        e->st->disposition = from == NULL ? 0 : from->st->disposition;
        e->st->codecpar->codec_type = l->type;
        e->st->codecpar->codec_id = l->codec->id;
        st = rc < 0 ? status_of(rc) : 0;
    }
    return st;
}

static int is_copy(const char *encoder) { return strcmp(encoder, "copy") == 0; }

// The output gets the packets of an input's stream as they are.
static int32_t prepare_copy(tc_lane_t *l, const AVDictionary *tags) {
    tc_output_t *o = l->out;
    const AVStream *from = o->t->streams[l->from].st;
    if (!takes_codec(o->w->fmt->oformat, l->type, from->codecpar->codec_id)) {
        return PION_FFMPEG_E_CONTAINER;
    }
    int rc = add_stream(o->w->fmt, from, NULL, &l->e.st);
    rc = rc < 0 ? rc : move_clock(l);
    rc = rc < 0 ? rc : av_dict_copy(&l->e.st->metadata, tags, 0);
    if (rc < 0) {
        return status_of(rc);
    }
    AVCodecParameters *par = l->e.st->codecpar;
    if (strcmp(o->w->fmt->oformat->name, "avi") == 0 && (par->codec_tag == 0 || par->codec_tag == MKTAG('H', '2', '6', '4')) &&
        par->codec_id == AV_CODEC_ID_H264 && bsf_unboxer(from->codecpar) != NULL) {
        return PION_FFMPEG_E_CONTAINER; // its muxer refuses each packet
    }
    int mp3 = par->codec_id == AV_CODEC_ID_MP3 && (par->block_align == 1 || par->block_align == 1152 || par->block_align == 576);
    par->block_align = mp3 || par->codec_id == AV_CODEC_ID_AC3 ? 0 : par->block_align; // AVI and WAV would believe it
    l->e.clock = from->time_base;
    l->opened = 1;
    return 0;
}

// Subtitles go in as they are, or else as the container has them.
static int32_t prepare_cues(tc_lane_t *l) {
    tc_output_t *o = l->out;
    const AVStream *from = o->t->streams[l->from].st;
    if (takes_codec(o->w->fmt->oformat, l->type, from->codecpar->codec_id)) {
        return prepare_copy(l, NULL);
    }
    enum AVCodecID id = cue_codec(o->w->fmt->oformat);
    int32_t st = id == AV_CODEC_ID_NONE ? PION_FFMPEG_E_CONTAINER : open_cue_decoder(o->t->sources[o->t->streams[l->from].source].r, from, &l->cues);
    st = st == 0 ? open_cue_encoder("", id, &l->e.ctx) : st;
    if (st != 0) {
        return st == PION_FFMPEG_E_NO_TEXT ? PION_FFMPEG_E_CONTAINER : st;
    }
    l->e.st = avformat_new_stream(o->w->fmt, NULL);
    int rc = l->e.st == NULL ? AVERROR(ENOMEM) : avcodec_parameters_from_context(l->e.st->codecpar, l->e.ctx);
    rc = rc < 0 ? rc : av_dict_copy(&l->e.st->metadata, from->metadata, 0);
    rc = rc < 0 ? rc : av_dict_set(&l->e.st->metadata, "encoder", NULL, 0);
    rc = rc < 0 ? rc : say_encoder(l->e.st, l->e.ctx->codec, (o->w->fmt->flags & AVFMT_FLAG_BITEXACT) != 0);
    if (rc < 0) {
        return status_of(rc);
    }
    l->e.st->disposition = from->disposition;
    l->e.st->time_base = l->e.clock = US;
    l->opened = 1;
    return 0;
}

static int32_t prepare_picture(tc_lane_t *l) {
    tc_output_t *o = l->out;
    const int64_t *cfg = o->cfg;
    if (l->copied) {
        // What an encoder or a filter would have to do.
        int asked = cfg[PION_FFMPEG_WCFG_WIDTH] != 0 || cfg[PION_FFMPEG_WCFG_HEIGHT] != 0 || cfg[PION_FFMPEG_WCFG_FPS_NUM] != 0 ||
                    cfg[PION_FFMPEG_WCFG_VARIABLE] != 0 || cfg[PION_FFMPEG_WCFG_VBITRATE] != 0 || cfg[PION_FFMPEG_WCFG_PASS] != 0 ||
                    kf_has_spec(o->extras) || o->pixel_format[0] != 0 || o->video_options[0] != 0 || o->maps[0] != 0;
        return asked ? PION_FFMPEG_E_BAD_ARG : prepare_copy(l, o->video_tags);
    }
    if (is_copy(o->video_encoder)) { // of what a graph made there are no packets
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (display_has_spec(o->extras)) {
        return bsf_says(PION_FFMPEG_E_BAD_ARG,
                        "rotation and mirrored are only for stream copy; use a filter or ReadOptions.upright when encoding");
    }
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
    st = kf_init_state(&l->e.kf, o->extras, l->codec, 1);
    if (st != 0) {
        return st;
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

// The settings for the `nth` track of sound.
static const tc_sound_t *sound_of(const tc_output_t *o, int nth) {
    static const int64_t NONE[PION_FFMPEG_ACFG_CELLS] = {0};
    static const tc_sound_t none = {NONE, "", "", NULL};
    return o->n_sounds == 0 ? &none : &o->sounds[FFMIN(nth, o->n_sounds - 1)];
}

static int32_t prepare_sound(tc_lane_t *l) {
    tc_output_t *o = l->out;
    const tc_sound_t *s = sound_of(o, l->nth);
    if (l->copied) {
        int asked = s->cfg[PION_FFMPEG_ACFG_RATE] != 0 || s->cfg[PION_FFMPEG_ACFG_CHANNELS] != 0 ||
                    s->cfg[PION_FFMPEG_ACFG_BITRATE] != 0 || s->options[0] != 0 ||
                    o->maps[strlen(o->maps) + 1] != 0; // the filter is for every track
        return asked ? PION_FFMPEG_E_BAD_ARG : prepare_copy(l, s->tags);
    }
    if (is_copy(s->encoder)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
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
    l->hw_sw_format = -1;
    l->matrix = AVCOL_SPC_UNSPECIFIED;
    l->range = AVCOL_RANGE_UNSPECIFIED;
    l->fps = (AVRational){0, 1};
    l->last_dts = l->clip_dts = l->perm_pts = AV_NOPTS_VALUE;
    l->end = INT64_MIN;
    l->clip_pos = -1;
    o->lanes[o->n_lanes++] = l;
    l->rescale = AV_NOPTS_VALUE;
    for (int i = 0; i + 1 < o->n_lanes; i++) {
        l->nth += o->lanes[i]->type == type;
    }
    return l;
}

// A stream goes into the output through a graph of its own, or as it is.
static int32_t map_stream(transcode_t *t, tc_output_t *o, int source, int index) {
    if (o->n_lanes >= PION_FFMPEG_MAX_TRACKS) {
        return PION_FFMPEG_E_LIMIT;
    }
    enum AVMediaType type = t->sources[source].r->fmt->streams[index]->codecpar->codec_type;
    int video = type == AVMEDIA_TYPE_VIDEO;
    tc_lane_t *l = new_lane(o, type, -1);
    if (l == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    l->copied = type == AVMEDIA_TYPE_SUBTITLE || is_copy(video ? o->video_encoder : sound_of(o, l->nth)->encoder);
    int32_t stream = use_stream(t, source, index, !l->copied);
    if (stream < 0) {
        return stream;
    }
    l->from = stream;
    if (l->copied) {
        return 0;
    }
    const char *text = video ? o->maps : o->maps + strlen(o->maps) + 1;
    tc_graph_t *g = new_graph(t, text[0] != 0 ? text : video ? "null" : "anull", (int)o->cfg[PION_FFMPEG_WCFG_THREADS], 1);
    int32_t st = g == NULL ? PION_FFMPEG_E_NOMEM : graph_room(g, 1, 1);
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

// Whether clips follow one another, so that the times of one are not those of the output.
static int is_joined(const transcode_t *t) { return strstr(t->names, "concat") != NULL; }

// Whether the container has subtitles of this kind, or a form of its own for their text.
static int holds_cues(const AVOutputFormat *of, const AVStream *st) {
    const AVCodecDescriptor *d = avcodec_descriptor_get(st->codecpar->codec_id);
    int text = d != NULL && (d->props & AV_CODEC_PROP_TEXT_SUB) != 0 && d->id != AV_CODEC_ID_EIA_608 && d->id != AV_CODEC_ID_DVB_TELETEXT;
    return takes_codec(of, AVMEDIA_TYPE_SUBTITLE, st->codecpar->codec_id) ||
           (text && cue_codec(of) != AV_CODEC_ID_NONE && avcodec_find_decoder(d->id) != NULL && avcodec_find_encoder(cue_codec(of)) != NULL);
}

// The first subtitles that the container can have go with the pictures, and with sound alone where the command takes them:
// into a container that has a codec for them by itself (Matroska, but neither MP4 nor `.mka`).
static int32_t map_cues(transcode_t *t, tc_output_t *o) {
    int go = o->w->fmt->oformat->subtitle_codec != AV_CODEC_ID_NONE;
    for (int i = 0; i < o->n_lanes; i++) { // a graph may give the sound first
        go |= o->lanes[i]->type == AVMEDIA_TYPE_VIDEO;
    }
    if (!go || o->w->outlet != NULL || o->stats != NULL || o->cfg[PION_FFMPEG_WCFG_SUBTITLES] != 0 || o->n_lanes == 0) {
        return 0;
    }
    for (int i = 0; i < t->n_sources; i++) {
        for (int at = find_stream(t, i, AVMEDIA_TYPE_SUBTITLE, -1, 0); at >= 0; at = find_stream(t, i, AVMEDIA_TYPE_SUBTITLE, -1, at + 1)) {
            if (holds_cues(o->w->fmt->oformat, t->sources[i].r->fmt->streams[at])) {
                return map_stream(t, o, i, at);
            }
        }
    }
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
        int whole = type == AVMEDIA_TYPE_UNKNOWN && nth < 0;
        const AVStream *one = t->sources[source].r->fmt->streams[at];
        if (whole && one->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE && !holds_cues(o->w->fmt->oformat, one)) {
            continue; // asked for with all the rest
        }
        st = map_stream(t, o, source, at);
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
            int source = 0, index = 0;
            st = best_stream(t, type, &source, &index);
            st = st == 0 ? map_stream(t, o, source, index) : st == PION_FFMPEG_E_NO_STREAM && !asked ? 0 : st;
        }
        st = st == 0 && !is_joined(t) ? map_cues(t, o) : st;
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

// The cover goes with the tags, and with subtitles that are a script the fonts they name.
static int32_t take_files(transcode_t *t, tc_output_t *o) {
    const AVOutputFormat *of = o->w->fmt->oformat;
    int32_t st = 0;
    if (o->untagged) {
        return 0;
    }
    int place = o->w->outlet != NULL && is_mov(of) ? COVER_NONE : cover_place(of);
    for (int i = 0; i < t->n_sources && place != COVER_NONE && o->w->cover == NULL; i++) {
        const AVFormatContext *in = t->sources[i].r->fmt;
        for (unsigned k = 0; k < in->nb_streams && o->w->cover == NULL; k++) {
            const AVPacket *one = &in->streams[k]->attached_pic;
            int width, height;
            if (is_cover(in->streams[k]) && one->size > 0 && one->size <= PION_FFMPEG_MAX_COVER &&
                picture_of(one->data, one->size, &width, &height) != AV_CODEC_ID_NONE) {
                o->w->cover = av_packet_clone(one);
                st = o->w->cover == NULL ? PION_FFMPEG_E_NOMEM : 0;
            }
        }
    }
    uint64_t taken = 0; // PION_FFMPEG_MAX_INPUTS fit
    for (int i = 0; i < o->n_lanes && st == 0; i++) {
        const tc_lane_t *l = o->lanes[i];
        const tc_stream_t *s = l->from < 0 ? NULL : &t->streams[l->from];
        if (s == NULL || l->cues != NULL || (s->st->codecpar->codec_id != AV_CODEC_ID_ASS && s->st->codecpar->codec_id != AV_CODEC_ID_SSA) ||
            (taken >> s->source & 1) != 0) {
            continue;
        }
        taken |= UINT64_C(1) << s->source;
        const AVFormatContext *in = t->sources[s->source].r->fmt;
        for (unsigned k = 0; k < in->nb_streams && st >= 0; k++) {
            st = files_take(of, &o->extras, in->streams[k], -1);
        }
        st = FFMIN(st, 0);
    }
    return st;
}

static int32_t prepare_output_lanes(transcode_t *t, tc_output_t *o) {
    int32_t st = 0;
    int counts[2] = {0, 0}, marked[2] = {0, 0}, made[2] = {0, 0};
    for (int i = 0; i < o->n_lanes && st == 0; i++) {
        tc_lane_t *l = o->lanes[i];
        int sound = l->type == AVMEDIA_TYPE_AUDIO;
        st = l->type == AVMEDIA_TYPE_SUBTITLE ? prepare_cues(l) : sound ? prepare_sound(l) : prepare_picture(l);
        if (st == 0 && l->type != AVMEDIA_TYPE_SUBTITLE) {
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
        if (o->lanes[i]->type != AVMEDIA_TYPE_SUBTITLE && counts[sound] > 1 && !marked[sound]) {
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
            rc = open_fresh(&w->stats, w->measured, NULL);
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
    st = st == 0 ? take_files(t, o) : st;
    int rc = st == 0 ? add_cover(w->fmt, &w->cover) : 0;
    st = rc < 0 ? status_of(rc) : st;
    return st == 0 ? extras_put(w->fmt, o->extras) : st;
}

// Finds where a video that is copied begins. 1, 0 = it shows nothing in the clip, or an error.
static int open_part(transcode_t *t, const tc_source_t *c, reader_t *r, tc_stream_t *s, int64_t from_us) {
    part_t part;
    int rc = find_part(r, t->pkt, s->st->index, from_us, FFMAX(c->start_us, 0), c->end_us, tc_is_closed, t, &part);
    s->opening = part.key;
    s->on = part.on;
    s->left = part.left;
    s->rest = part.rest;
    return rc < 0 ? rc : part.shows;
}

// Finds where each of several videos that are copied begins, so that none is lost by what holds for `lead`.
static int open_apart(transcode_t *t, int source, int64_t from_us) {
    tc_source_t *c = &t->sources[source];
    int rc = 0;
    c->apart = 1;
    c->moved = 1; // it reads some
    c->copy_seek_us = c->hide_lead ? c->copy_seek_us : c->start_us;
    if (!c->skip_video) { // `lead` begins as if it were alone, but not with a keyframe behind which `hide_front_edit` saw nothing
        const clip_t as = {.whole_start = c->hide || c->start_us <= 0, .start_us = c->start_us, .seek_us = c->start_us};
        rc = c->key.is ? 0 : know_key(c->r, t->pkt, c->lead, &as, &c->key);
        c->hidden_start = 0;
        c->copy_seek_us = c->key.is ? FFMIN(c->copy_seek_us, read_from(c->r, c->r->fmt->streams[c->lead], &c->key)) : c->copy_seek_us;
    }
    for (int i = 0; i < t->n_outs; i++) {
        const tc_output_t *o = t->outs[i];
        for (int k = 0; k < o->n_lanes && rc >= 0; k++) {
            const tc_lane_t *l = o->lanes[k];
            tc_stream_t *s = l->copied && l->type == AVMEDIA_TYPE_VIDEO ? &t->streams[l->from] : NULL;
            if (s == NULL || s->source != source || s->opening.is || s->st->index == c->lead) {
                continue;
            }
            rc = open_part(t, c, c->r, s, from_us);
            if (rc >= 0 && s->opening.is) {
                c->copy_seek_us = FFMIN(c->copy_seek_us, read_from(c->r, s->st, &s->opening));
            }
        }
    }
    return rc;
}

// Finds out which videos that are copied from the very beginning on begin behind the clip's end, and what is on where the film
// begins of those that begin before that. A reader of its own asks for it, so that the other one stays where it is.
static int find_unmet(transcode_t *t, int source, int hides) {
    const tc_source_t *c = &t->sources[source];
    reader_t *r = NULL;
    if (open_source_as(c->r->mem != NULL ? NULL : c->r->fmt->url, c->r->mem, c->r->mem_len, c->input, 1, &r) != 0) {
        return 0; // then they are waited for
    }
    uint64_t early = 0;
    const uint64_t later = begin_later(r, c->end_us, &early);
    int rc = 0;
    for (int k = 0; k < t->n_streams && rc >= 0; k++) {
        tc_stream_t *s = &t->streams[k];
        const uint64_t bit = s->source == source && is_film(s->st, AVMEDIA_TYPE_VIDEO) ? stream_bit(s->st->index) : 0;
        rc = hides && (early & bit) != 0 ? open_part(t, c, r, s, PION_FFMPEG_UNKNOWN) : 0;
        s->opening.is = (early & bit) != 0 ? 0 : s->opening.is; // it begins with its first one all the same
        s->rest.none |= (later & bit) != 0;
    }
    close_source(&r);
    return rc;
}

// A clip of which pictures are copied can only start at a keyframe, and all of it does, or the sound would begin later. If
// the caller wants the rest hidden everything stays where it is: what is copied then lies before the beginning, where only
// MP4 and MOV can have it.
static int32_t place_starts(transcode_t *t) {
    int32_t st = 0;
    for (int i = 0; i < t->n_sources && st == 0; i++) {
        tc_source_t *c = &t->sources[i];
        int copied = 0, hides = 1, several = 0, unmet = 0;
        c->asked_us = c->start_us;
        c->lead = -1;
        for (int k = 0; k < t->n_outs; k++) {
            const tc_output_t *o = t->outs[k];
            for (int n = 0; n < o->n_lanes; n++) {
                const tc_lane_t *l = o->lanes[n];
                if (!l->copied || t->streams[l->from].source != i || l->type == AVMEDIA_TYPE_SUBTITLE) {
                    continue;
                }
                copied = 1;
                hides &= o->w->outlet == NULL && is_mp4(o->w->fmt->oformat);
                if (l->type == AVMEDIA_TYPE_VIDEO) {
                    AVStream *of = t->streams[l->from].st;
                    several |= c->lead >= 0 && of->index != c->lead;
                    c->lead = c->lead < 0 ? of->index : c->lead;
                    unmet |= is_unmet(c->r, of);
                }
            }
        }
        if (several && c->start_us > 0 && c->r->net == NULL && is_container(c->r, "matroska")) {
            load_index(c->r, c->start_us);
            c->moved = 1;
        } else if (unmet && c->start_us <= 0 && c->r->net == NULL && (hides || c->end_us != PION_FFMPEG_UNKNOWN)) {
            const int rc = find_unmet(t, i, hides);
            st = rc < 0 ? status_of(rc) : 0;
        }
        int has_sound = 0;
        for (unsigned k = 0; k < c->r->fmt->nb_streams; k++) {
            if (c->r->fmt->streams[k]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && stream_at(t, i, (int)k) != NULL) {
                has_sound = 1;
                break;
            }
        }
        if (st != 0) {
            break;
        }
        if (c->hide) {
            st = !copied ? PION_FFMPEG_E_BAD_ARG : !hides ? PION_FFMPEG_E_MP4_ONLY : 0;
            if (st == 0 && c->lead >= 0 && is_container(c->r, "mov")) {
                int64_t req_us = c->start_us;
                clip_t tmp = {0};
                tmp.whole_start = req_us <= 0;
                tmp.start_us = req_us > 0 ? req_us : 0;
                tmp.zero_us = req_us;
                tmp.seek_us = req_us;
                tmp.end_us = c->end_us;
                tmp.hide = 1;
                int fvis = hide_front_edit(c->r, t->pkt, c->lead, req_us, 2, has_sound, &tmp);
                if (fvis < 0) {
                    st = status_of(fvis);
                } else if (tmp.skip_video) {
                    c->moved = 1;
                    if (has_sound) {
                        c->skip_video = 1;
                    } else {
                        st = PION_FFMPEG_E_EMPTY;
                    }
                } else if (tmp.zero_us != req_us || tmp.key.is) {
                    c->moved = 1;
                    c->start_us = FFMAX(tmp.zero_us, 0);
                    c->copy_seek_us = tmp.seek_us;
                    c->hide_lead = 1;
                    c->key = tmp.key;
                } else if (req_us <= 0) {
                    int rw = to_beginning(c->r, c->r->fmt->streams[c->lead]);
                    if (rw < 0) {
                        st = status_of(rw);
                    }
                } else {
                    c->moved = 1;
                }
            }
        } else if (c->lead >= 0 && c->start_us > 0) {
            int clean = 0;
            int64_t key = 0, req_us = c->start_us;
            int rc = find_start(c->r, t->pkt, c->lead, req_us, 0, &key, &clean);
            c->hidden_start = rc == 2;
            c->moved = 1;
            c->start_us = FFMAX(key, 0);
            st = rc < 0 ? status_of(rc) : rc == 0 || (c->end_us != PION_FFMPEG_UNKNOWN && key >= c->end_us) ? PION_FFMPEG_E_EMPTY : 0;
            if (st == 0 && key < 0 && rc == 1 && is_container(c->r, "matroska")) { // it began before the film: shown from there on
                rc = open_part(t, c, c->r, stream_at(t, i, c->lead), PION_FFMPEG_UNKNOWN);
                st = rc < 0 ? status_of(rc) : 0;
            } else if (st == 0 && c->hidden_start && !hides) { // the output would show it, and what comes before the first one that is shown
                part_t part;
                rc = find_part(c->r, t->pkt, c->lead, PION_FFMPEG_UNKNOWN, c->start_us, c->end_us, tc_is_closed, t, &part);
                st = rc < 0 ? status_of(rc) : part.shows == 1 ? PION_FFMPEG_E_COPY_EDITS : 0;
            } else if (st == 0 && several && !hides) {
                const clip_t as = {.start_us = key, .seek_us = key};
                rc = know_key(c->r, t->pkt, c->lead, &as, &c->key);
                st = rc < 0 ? status_of(rc) : 0;
            } else if (st == 0 && hides && is_container(c->r, "mov")) {
                clip_t tmp = {0};
                tmp.start_us = key;
                tmp.hidden_start = c->hidden_start;
                tmp.zero_us = c->start_us;
                tmp.seek_us = key - COPY_MARGIN_US;
                tmp.end_us = c->end_us;
                int fvis = hide_front_edit(c->r, t->pkt, c->lead, req_us, 1, has_sound, &tmp);
                if (fvis < 0) {
                    st = status_of(fvis);
                } else if (tmp.skip_video) {
                    if (has_sound) {
                        c->skip_video = 1;
                        c->start_us = req_us;
                    } else {
                        st = PION_FFMPEG_E_EMPTY;
                    }
                } else if (tmp.zero_us > c->start_us || tmp.key.is) {
                    c->start_us = FFMAX(tmp.zero_us, 0);
                    c->copy_seek_us = tmp.seek_us;
                    c->hide_lead = 1;
                    c->key = tmp.key;
                }
            }
        } else if (c->lead >= 0 && c->start_us <= 0 && hides && is_container(c->r, "mov")) {
            clip_t tmp = {0};
            tmp.whole_start = 1;
            tmp.start_us = 0;
            tmp.zero_us = 0;
            tmp.seek_us = -COPY_MARGIN_US;
            tmp.end_us = c->end_us;
            int fvis = hide_front_edit(c->r, t->pkt, c->lead, 0, 1, has_sound, &tmp);
            if (fvis < 0) {
                st = status_of(fvis);
            } else if (tmp.skip_video) {
                c->moved = 1;
                if (has_sound) {
                    c->skip_video = 1;
                } else {
                    st = PION_FFMPEG_E_EMPTY;
                }
            } else if (tmp.zero_us > 0 || tmp.key.is) {
                c->moved = 1;
                c->start_us = FFMAX(tmp.zero_us, 0);
                c->copy_seek_us = tmp.seek_us;
                c->hide_lead = 1;
                c->key = tmp.key;
            } else {
                int rw = to_beginning(c->r, c->r->fmt->streams[c->lead]);
                if (rw < 0) {
                    st = status_of(rw);
                }
            }
        }
        if (st == 0 && c->hide && c->lead >= 0 && c->start_us > 0 && !c->skip_video && c->r->net == NULL) {
            int rc = open_part(t, c, c->r, stream_at(t, i, c->lead), PION_FFMPEG_UNKNOWN); // its keyframe is known: this is for what is on then
            c->moved = 1;
            st = rc < 0 ? status_of(rc) : 0;
        }
        int asks = c->asked_us > 0 || c->hide_lead || c->skip_video; // as in `remux_add`
        for (int k = 0; k < t->n_streams; k++) {
            const tc_stream_t *s = &t->streams[k];
            asks |= s->source == i && s->st->index != c->lead && is_film(s->st, AVMEDIA_TYPE_VIDEO) && mov_has_multi_edit(c->r, s->st) > 0;
        }
        if (st == 0 && several && hides && (c->hide || is_container(c->r, "matroska") || is_container(c->r, "mov")) && asks) {
            int rc = open_apart(t, i, c->hide ? PION_FFMPEG_UNKNOWN : c->asked_us);
            st = rc < 0 ? status_of(rc) : 0;
        }
    }
    return st;
}

// What the reading thread has to know of the copies.
static void count_copies(transcode_t *t) {
    t->paced_us = INT64_MAX;
    for (int i = 0; i < t->n_outs; i++) {
        for (int k = 0; k < t->outs[i]->n_lanes; k++) {
            tc_lane_t *l = t->outs[i]->lanes[k];
            if (!l->copied) {
                t->paced_us = 0;
                continue;
            }
            tc_stream_t *s = &t->streams[l->from];
            l->mov_copy = l->type == AVMEDIA_TYPE_VIDEO && is_container(t->sources[s->source].r, "mov");
            t->sources[s->source].copying += !s->copying;
            s->copying = 1;
            t->copying++;
        }
    }
}

static int32_t seek_sources(transcode_t *t) {
    for (int i = 0; i < t->n_sources; i++) {
        tc_source_t *c = &t->sources[i];
        int lead = -1;
        int has_sub = 0;
        for (unsigned k = 0; k < c->r->fmt->nb_streams; k++) {
            int used = stream_at(t, i, (int)k) != NULL;
            AVStream *st = c->r->fmt->streams[k];
            st->discard = used ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
            has_sub |= used && st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE;
            if (used && (lead < 0 || (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                                      c->r->fmt->streams[lead]->codecpar->codec_type != AVMEDIA_TYPE_VIDEO))) {
                lead = (int)k;
            }
        }
        c->offset_us = -shift_of(c);
        c->last_us = AV_NOPTS_VALUE;
        lead = c->lead >= 0 ? c->lead : lead;
        if (c->r->net != NULL && lead >= 0) {
            const AVStream *st = c->r->fmt->streams[lead];
            c->waits = st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !is_cover(st);
            c->lead = lead;
        }
        if (lead >= 0 && (c->start_us > 0 || c->moved)) {
            int64_t from_us = c->hide_lead || c->apart ? c->copy_seek_us : c->start_us;
            int others = 0;
            for (int k = 0; k < t->n_streams; k++) {
                const tc_stream_t *s = &t->streams[k];
                if (s->source == i && s->copying && s->st->index != lead && is_film(s->st, AVMEDIA_TYPE_VIDEO)) {
                    from_us = FFMIN(from_us, read_shown(c->r, s->st, c->start_us - COPY_MARGIN_US));
                    others = 1;
                }
            }
            int rc = others ? go_along(c->r, lead, from_us, c->start_us) : go_near(c->r, lead, from_us, c->start_us);
            if (rc < 0) {
                return status_of(rc);
            }
        }
        if (is_avi(c->r) && has_sub) {
            for (unsigned k = 0; k < c->r->fmt->nb_streams; k++) {
                c->r->fmt->streams[k]->discard = AVDISCARD_DEFAULT;
            }
        }
        for (int k = 0; k < t->n_streams; k++) { // once the index is known
            tc_stream_t *s = &t->streams[k];
            s->lag = s->source == i ? lag_of(c->r, s->st, FFMAX(c->start_us, 0), end_at(c->r, s->st, c->end_us), &s->rest) : s->lag;
        }
        int64_t length = c->r->fmt->duration == AV_NOPTS_VALUE ? 0 : av_clip64(c->r->fmt->duration, 0, FAR_US);
        length = c->end_us == PION_FFMPEG_UNKNOWN ? length : length == 0 ? c->end_us : FFMIN(length, c->end_us);
        length = lead < 0 ? 0 : FFMAX(length - FFMAX(c->start_us, 0), 0);
        t->total_us = is_joined(t) ? clamp_us(t->total_us + length) : FFMAX(t->total_us, length);
    }
    return 0;
}

static void free_thread(transcode_t *t) {
    transcode_free(t);
#if defined(PION_FFMPEG_TESTING)
    __atomic_sub_fetch(&g_tc_left, 1, __ATOMIC_RELEASE);
#endif
}

static PION_FFMPEG_THREAD(read_main) {
    read_thread(arg);
    return 0;
}
static PION_FFMPEG_THREAD(filter_main) {
    filter_thread(arg);
    return 0;
}
static PION_FFMPEG_THREAD(free_main) {
    free_thread(arg);
    return 0;
}

static void tc_size_hw_pools(transcode_t *t) {
    for (int i = 0; i < t->n_streams; i++) {
        tc_stream_t *s = &t->streams[i];
        if (!s->hw_active || s->ctx == NULL || s->ctx->hw_device_ctx == NULL) {
            continue;
        }
        // CUDA and VideoToolbox allocate output frames dynamically; inflating extra_hw_frames on CUDA
        // pushes CUVID ulNumDecodeSurfaces past NVDEC's 32-surface hard limit on high-ref streams.
        // Fixed-pool backends (VAAPI, QSV, D3D11VA, Vulkan) need room for queued + encoder-held frames.
        enum AVHWDeviceType dtype = ((AVHWDeviceContext *)s->ctx->hw_device_ctx->data)->type;
        if (dtype == AV_HWDEVICE_TYPE_CUDA || dtype == AV_HWDEVICE_TYPE_VIDEOTOOLBOX) {
            continue;
        }
        int outs = 0;
        for (int g = 0; g < t->n_graphs; g++) {
            int uses = 0;
            for (int k = 0; k < t->graphs[g].n_ins; k++) {
                if (t->graphs[g].ins[k].stream == i) {
                    uses = 1;
                    break;
                }
            }
            if (uses) {
                outs += t->graphs[g].n_outs;
            }
        }
        if (outs < 1) {
            outs = 1;
        }
        // Decoder queue (TC_PICTURES=8) + pre-encode queue + encoder hold per output.
        int want = TC_PICTURES + (TC_PICTURES + 4) * outs;
        if (s->ctx->extra_hw_frames < want) {
            s->ctx->extra_hw_frames = want;
        }
    }
}

// Whether an output names an encoder of NVIDIA's. What that is to encode is decoded there too, or not on a device at all: a
// picture of another one would go through main memory twice.
static int wants_nvidia(const transcode_t *t) {
    for (int i = 0; i < t->n_outs; i++) {
        if (is_nvenc(t->outs[i]->video_encoder)) {
            return 1;
        }
    }
    return 0;
}

static int32_t transcode_start(transcode_t *t, int n_files) {
    AVFilterInOut *outs = NULL;
    const char *graph = t->names;
    t->cuda_alone = wants_nvidia(t);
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
    st = st == 0 ? place_starts(t) : st;
    for (int i = 0; i < t->n_outs && st == 0; i++) {
        st = prepare_output_lanes(t, t->outs[i]);
    }
    count_copies(t);
    st = st == 0 ? seek_sources(t) : st;
    tc_size_hw_pools(t);
    if (st == 0 && pion_ffmpeg_thread_start(&t->threads_at[0], read_main, t)) {
        t->running = 1;
        t->running += pion_ffmpeg_thread_start(&t->threads_at[1], filter_main, t);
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
    t->text.lock = &t->lock;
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
                         int hide, const char *input, int64_t input_len) {
    tc_source_t *more = realloc(t->sources, ((size_t)t->n_sources + 1) * sizeof(*more));
    if (more == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    t->sources = more;
    tc_source_t *c = &more[t->n_sources++];
    memset(c, 0, sizeof(*c));
    c->start_us = start_us;
    c->end_us = end_us;
    c->hide = hide;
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
    st = st == 0 ? open_source_as(url, c->mem, data_len, c->input, 1, &c->r) : st;
    av_free(url);
    if (st == 0) {
        c->r->threads = t->threads;
        c->r->uncut = 1;
        c->r->no_crop = c->no_crop;
        c->r->fmt->interrupt_callback = (AVIOInterruptCB){tc_is_over, t};
    }
    return st;
}

int32_t pion_ffmpeg_transcode_input(int64_t h, const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                                    int64_t start_us, int64_t end_us, int32_t hide, const char *input, int64_t input_len) {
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
    int32_t st = t->started || t->over                           ? PION_FFMPEG_E_STATE
                 : t->n_sources > 0 && t->sources[0].r->net != NULL ? PION_FFMPEG_E_BAD_ARG // an address stands alone
                 : t->n_sources >= PION_FFMPEG_MAX_INPUTS           ? PION_FFMPEG_E_LIMIT
                                                                    : 0;
    if (st == 0) {
        st = add_input(t, path, data, data_len, start_us, end_us, hide != 0, input, input_len);
        t->over = st != 0;
    }
    release(s);
    return st;
}

static int32_t add_address(transcode_t *t, const char *url, const char *text, int64_t text_len, int32_t timeout_ms, int64_t cancel,
                           const char *input, int64_t input_len) {
    tc_source_t *c = calloc(1, sizeof(*c));
    reader_t *r = calloc(1, sizeof(*r));
    int32_t st = c == NULL || r == NULL ? PION_FFMPEG_E_NOMEM : input_len > 0 ? input_learn(input, input_len, &r->input) : 0;
    st = st == 0 ? net_new(url, (int64_t)strlen(url), text, text_len, timeout_ms, cancel, NULL, &r->net) : st;
    if (st == 0) {
        net_t *n = r->net;
        r->by_command = r->uncut = 1;
        r->threads = t->threads;
        n->lost = &r->lost;
        n->stop = &t->quit;
        net_enter(n);
        st = (int32_t)net_leave(n, start_source(r, url));
        st = tc_is_closed(t) ? PION_FFMPEG_E_BAD_HANDLE : st; // FFmpeg may call half a look at the input a success
        if (n->cancel != NULL) {
            cancel_drop(n->cancel);
            n->cancel = NULL;
        }
    }
    if (st == 0) {
        c->r = r;
        c->end_us = PION_FFMPEG_UNKNOWN;
        r->net->gone = &t->stopped;
        t->sources = c;
        t->n_sources = 1;
        return 0;
    }
    if (r != NULL && r->net != NULL) {
        r->net->stop = NULL;
    }
    reader_free(r);
    free(c);
    return st;
}

int32_t pion_ffmpeg_transcode_input_url(int64_t h, const char *url, int64_t url_len, const char *text, int64_t text_len,
                                        int32_t timeout_ms, int64_t cancel, const char *input, int64_t input_len) {
    if (!is_text(url, url_len) || input_len < 0 || (input == NULL && input_len > 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    int32_t st = t->started || t->over ? PION_FFMPEG_E_STATE : t->n_sources != 0 ? PION_FFMPEG_E_BAD_ARG : 0;
    if (st == 0) {
        st = add_address(t, url, text, text_len, timeout_ms, cancel, input, input_len);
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
    int32_t rc = output_new(&w->fmt, format, path);
    if (rc < 0) {
        return rc;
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
    if (st == 0 && cfg[PION_FFMPEG_WCFG_VIDEO] == 0 && kf_has_spec(x)) {
        st = PION_FFMPEG_E_BAD_ARG;
    }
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

int32_t pion_ffmpeg_transcode_want_letters(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    int32_t st = t->started || t->over ? PION_FFMPEG_E_STATE : 0;
    if (st == 0) {
        t->letters = 1;
    }
    release(s);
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
        st = st == AVERROR_EXIT && tc_is_closed(t) ? PION_FFMPEG_E_BAD_HANDLE : st;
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
    memset(info, 0, 4 * sizeof(*info));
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
    } else if (st == TC_CUT) {
        st = cut_reason(t);
    } else if (st < 0 && !t->over) {
        tc_fail(t);
    }
    int begun = 1; // before every output has its header, `stop` would leave nothing
    for (int i = 0; i < t->n_outs; i++) {
        begun &= t->outs[i]->header;
    }
    info[0] = begun ? done_us(t) : 0;
    info[1] = t->complete ? done_us(t) : FFMAX(t->total_us, done_us(t));
    for (int i = 0; i < t->n_outs; i++) {
        info[2] += output_bytes(t->outs[i]);
    }
    info[3] = t->looked && t->cut == PION_FFMPEG_E_INPUT_CUT;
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

static int64_t give_drawn(int64_t h, int64_t (*give)(const lost_text_t *l, uint8_t **out), uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = pin(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    pion_ffmpeg_lock(&t->lock);
    int64_t n = give(&t->text, out);
    pion_ffmpeg_unlock(&t->lock);
    unpin(s);
    return n;
}

int64_t pion_ffmpeg_transcode_missing(int64_t h, uint8_t **out) { return give_drawn(h, give_lost, out); }
int64_t pion_ffmpeg_transcode_fonts(int64_t h, uint8_t **out) { return give_drawn(h, give_used, out); }

int32_t pion_ffmpeg_transcode_set_hardware(int64_t h, int32_t index, int32_t hardware) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    int32_t st = t->started || t->over ? PION_FFMPEG_E_STATE : 0;
    if (st == 0) {
        int i = index < 0 ? t->n_sources - 1 : index;
        if (i < 0 || i >= t->n_sources || (hardware != 0 && hardware != 1)) {
            st = PION_FFMPEG_E_BAD_ARG;
        } else {
            t->sources[i].hardware = hardware;
        }
    }
    release(s);
    return st;
}

int32_t pion_ffmpeg_transcode_set_cropping(int64_t h, int32_t index, int32_t apply) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    int32_t st = t->started || t->over ? PION_FFMPEG_E_STATE : 0;
    if (st == 0) {
        int i = index < 0 ? t->n_sources - 1 : index;
        if (i < 0 || i >= t->n_sources || (apply != 0 && apply != 1)) {
            st = PION_FFMPEG_E_BAD_ARG;
        } else {
            t->sources[i].no_crop = !apply;
            if (t->sources[i].r != NULL) {
                t->sources[i].r->no_crop = !apply;
            }
        }
    }
    release(s);
    return st;
}

int32_t pion_ffmpeg_transcode_hardware(int64_t h, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    memset(info, 0, 4 * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_TRANSCODE);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    transcode_t *t = s->obj;
    pion_ffmpeg_lock(&t->lock);
    info[0] = t->hw_decode;
    info[1] = t->hw_scale;
    info[2] = t->hw_encode;
    info[3] = t->hw_zero_copy;
    pion_ffmpeg_unlock(&t->lock);
    release(s);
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
        if (pion_ffmpeg_thread_start(NULL, free_main, t)) {
            return rc;
        }
        free_thread(t);
        return rc;
    }
    transcode_free(t);
    return rc;
}

#endif
