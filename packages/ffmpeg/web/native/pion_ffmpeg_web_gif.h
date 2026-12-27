// A GIF out of the pictures of a job, a part of pion_ffmpeg_web.c, which includes it once at its end.
//
// All pictures share one table of 256 colours, which FFmpeg finds from all of them, so a GIF takes its pictures twice:
//
//   first:  picture --> RGB --> fewer colours --> palettegen            then, once: the table of colours
//   second: picture --> RGB --> paletteuse <-- the table --> GIF encoder --> file
//
// Between two calls it holds a few pictures, never all of them; and of the first round how often each colour was there.
// FFmpeg has a record for each colour it was ever given, of which there are 2^24, so it is given fewer (`gif_fewer`).

// Behind the kinds of the bridge, of which 12 is the transcoder's (pion_ffmpeg_transcode.h, left out here), and the one of jobs.
#define PION_FFMPEG_SLOT_GIF 13u
_Static_assert(PION_FFMPEG_SLOT_GIF > PION_FFMPEG_SLOT_CANCEL && PION_FFMPEG_SLOT_GIF != PION_FFMPEG_SLOT_JOB,
               "a GIF needs a slot kind that nothing else uses");

// The times of a GIF are hundredths of a second. Browsers show a picture that stays for only one of them ten times as long.
static const AVRational GIF_TICK = {1, 100};
#define GIF_LEAST_TICKS 2

// So many colours are counted each by itself, more than a film of few colours has. Of those that come later, one that
// differs from an earlier one in the last bit of red, green or blue alone counts as that one.
#define GIF_EXACT (1u << 16)
#define GIF_CELLS (1u << 21) // colours without these three bits

typedef struct gif {
    char *url;
    int width, height;
    AVFilterGraph *graph; // of this round, made from its first picture
    AVFilterContext *src;
    AVFilterContext *colours; // where the table goes in, in the second round
    AVFilterContext *sink;
    AVFilterContext *plain; // in the first round, where the pictures come out in RGB,
    AVFilterContext *count; // and where they go in again with fewer colours
    AVFrame *begins, *ends; // the first and the last of those
    struct gif_seen {
        uint32_t first[GIF_CELLS]; // the first colour seen in each cell, 0 where there is none
        uint32_t is[1u << 19];     // a bit for each colour that is counted by itself
        uint32_t n;                // how many of them there are
    } *seen;
    AVFrame *table;  // the 256 colours, NULL in the first round
    AVFrame *frame;
    AVPacket *pkt;
    AVCodecContext *enc;
    AVFormatContext *fmt;
    int matrix;      // of the pictures in the graph
    int64_t last;    // when the last picture of this round begins, in ticks; -1: none came yet
    int is_begun;    // the file, which has no end yet
    int failed;
    int finished;
} gif_t;

static void gif_free(gif_t *g) {
    if (g == NULL) {
        return;
    }
    avfilter_graph_free(&g->graph);
    av_frame_free(&g->table);
    av_frame_free(&g->frame);
    av_frame_free(&g->begins);
    av_frame_free(&g->ends);
    av_packet_free(&g->pkt);
    avcodec_free_context(&g->enc);
    if (g->is_begun) {
        // FFmpeg's muxer keeps the last picture that it got until the next one or the end says how long it stays, and lets go of
        // it nowhere else. So a file that is given up gets its end as well, of which nothing is written any more.
        g->fmt->pb->error = AVERROR_EXIT;
        av_write_trailer(g->fmt);
    }
    if (g->fmt != NULL) {
        avio_closep(&g->fmt->pb);
        avformat_free_context(g->fmt);
    }
    av_free(g->url);
    free(g->seen);
    free(g);
}

static int gif_filter(gif_t *g, AVFilterContext **made, const char *name, const char *options) {
    const AVFilter *filter = avfilter_get_by_name(name);
    return filter == NULL ? AVERROR_FILTER_NOT_FOUND : avfilter_graph_create_filter(made, filter, NULL, options, NULL, g->graph);
}

// Makes the graph of this round for pictures like `f`.
static int gif_graph(gif_t *g, const AVFrame *f) {
    AVFilterContext *rgb = NULL, *work = NULL, *packed = NULL;
    const char *rgb32 = av_get_pix_fmt_name(AV_PIX_FMT_RGB32); // the only one that palettegen takes
    char source[160];
    snprintf(source, sizeof(source), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:colorspace=%d:range=%d", f->width, f->height,
             f->format, GIF_TICK.num, GIF_TICK.den, f->colorspace, f->color_range);
    g->graph = avfilter_graph_alloc();
    if (g->table == NULL) {
        g->seen = calloc(1, sizeof(*g->seen));
    }
    if (g->graph == NULL || (g->table == NULL && g->seen == NULL)) {
        return AVERROR(ENOMEM);
    }
    g->graph->nb_threads = 1;
    g->matrix = f->colorspace;
    int rc = gif_filter(g, &g->src, "buffer", source);
    if (rc >= 0) {
        // Without these flags the colours come out darker by a step or two, and four pixels at a time.
        rc = gif_filter(g, &rgb, "scale", "flags=bicubic+accurate_rnd+full_chroma_int+full_chroma_inp");
    }
    if (rc >= 0) {
        // What stands still counts once, not in every picture, so that more colours are left for what moves; and with a
        // pattern that stays where it is, what stands still need not be written again.
        rc = g->table == NULL ? gif_filter(g, &work, "palettegen", "stats_mode=diff")
                              : gif_filter(g, &work, "paletteuse", "dither=bayer:bayer_scale=3:diff_mode=rectangle");
    }
    if (rc >= 0) {
        rc = gif_filter(g, &g->sink, "buffersink", NULL);
    }
    if (rc >= 0) {
        rc = avfilter_link(g->src, 0, rgb, 0);
    }
    if (rc >= 0 && g->table == NULL) {
        snprintf(source, sizeof(source), "pix_fmts=%s", rgb32);
        rc = gif_filter(g, &packed, "format", source);
        if (rc >= 0) {
            rc = gif_filter(g, &g->plain, "buffersink", NULL);
        }
        if (rc >= 0) {
            snprintf(source, sizeof(source), "video_size=%dx%d:pix_fmt=%s:time_base=%d/%d:colorspace=%d:range=%d", f->width, f->height,
                     rgb32, GIF_TICK.num, GIF_TICK.den, AVCOL_SPC_RGB, AVCOL_RANGE_JPEG);
            rc = gif_filter(g, &g->count, "buffer", source);
        }
        if (rc >= 0) {
            rc = avfilter_link(rgb, 0, packed, 0);
        }
        if (rc >= 0) {
            rc = avfilter_link(packed, 0, g->plain, 0);
        }
    }
    if (rc >= 0) {
        rc = avfilter_link(g->table == NULL ? g->count : rgb, 0, work, 0);
    }
    if (rc >= 0) {
        rc = avfilter_link(work, 0, g->sink, 0);
    }
    if (rc >= 0 && g->table != NULL) {
        snprintf(source, sizeof(source), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d", g->table->width, g->table->height,
                 g->table->format, GIF_TICK.num, GIF_TICK.den);
        rc = gif_filter(g, &g->colours, "buffer", source);
        if (rc >= 0) {
            rc = avfilter_link(g->colours, 0, work, 1);
        }
    }
    if (rc >= 0) {
        settled_t none = {0}; // none of these filters goes by the one before it
        rc = configure_graph(g->graph, &none);
    }
    if (rc >= 0 && g->table != NULL) {
        rc = av_buffersrc_add_frame_flags(g->colours, g->table, AV_BUFFERSRC_FLAG_KEEP_REF);
        if (rc >= 0) {
            rc = av_buffersrc_close(g->colours, 0, 0);
        }
    }
    return rc;
}

// Opens the encoder and then the file.
static int gif_start(gif_t *g) {
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_GIF);
    if (codec == NULL) {
        return AVERROR_ENCODER_NOT_FOUND;
    }
    int rc = avformat_alloc_output_context2(&g->fmt, NULL, "gif", NULL);
    AVStream *st = rc < 0 ? NULL : avformat_new_stream(g->fmt, NULL);
    g->enc = avcodec_alloc_context3(codec);
    if (st == NULL || g->enc == NULL) {
        return rc < 0 ? rc : AVERROR(ENOMEM);
    }
    g->enc->width = g->width;
    g->enc->height = g->height;
    g->enc->pix_fmt = AV_PIX_FMT_PAL8;
    g->enc->time_base = GIF_TICK;
    g->enc->thread_count = 1;
    st->time_base = GIF_TICK;
    rc = avcodec_open2(g->enc, codec, NULL);
    if (rc >= 0) {
        rc = avcodec_parameters_from_context(st->codecpar, g->enc);
    }
    if (rc >= 0) {
        rc = avio_open2(&g->fmt->pb, g->url, AVIO_FLAG_WRITE, NULL, NULL);
    }
    if (rc >= 0) {
        rc = av_opt_set_int(g->fmt->priv_data, "loop", 0, 0); // for ever
    }
    if (rc >= 0) {
        rc = avformat_write_header(g->fmt, NULL);
        g->is_begun = rc >= 0;
    }
    return rc;
}

// Gives a picture, or NULL for the end, to the encoder, and what comes out to the file.
static int gif_encode(gif_t *g, const AVFrame *f) {
    int rc = avcodec_send_frame(g->enc, f);
    while (rc >= 0) {
        rc = avcodec_receive_packet(g->enc, g->pkt);
        if (rc >= 0) {
            rc = av_write_frame(g->fmt, g->pkt); // which keeps it until the next one says how long it stays
            av_packet_unref(g->pkt);
        }
        if (rc >= 0) {
            rc = g->fmt->pb->error;
        }
    }
    return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF ? 0 : rc;
}

// Takes on what the graph gives in the end: of the first round the table, of the second pictures.
static int gif_drain(gif_t *g) {
    for (;;) {
        int rc = av_buffersink_get_frame(g->sink, g->frame);
        if (rc < 0) {
            return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF ? 0 : rc;
        }
        if (g->table == NULL) {
            g->table = av_frame_clone(g->frame);
            rc = g->table == NULL ? AVERROR(ENOMEM) : 0;
        } else {
            rc = gif_encode(g, g->frame);
        }
        av_frame_unref(g->frame);
        if (rc < 0 || g->enc == NULL) {
            return rc;
        }
    }
}

static void gif_fewer(struct gif_seen *seen, AVFrame *f) {
    for (int y = 0; y < f->height; y++) {
        uint32_t *p = (uint32_t *)(void *)(f->data[0] + (ptrdiff_t)y * f->linesize[0]);
        for (int x = 0; x < f->width; x++) {
            const uint32_t c = p[x] & 0xffffffu, bit = 1u << (c & 31);
            if ((seen->is[c >> 5] & bit) != 0) {
                continue;
            }
            uint32_t *first = &seen->first[(c >> 17 & 127) << 14 | (c >> 9 & 127) << 7 | (c >> 1 & 127)];
            if (*first != 0 && seen->n >= GIF_EXACT) {
                p[x] = *first;
                continue;
            }
            if (*first == 0) {
                *first = p[x] | 0xff000000u; // so never 0
            }
            seen->is[c >> 5] |= bit;
            seen->n++;
        }
    }
}

// Has palettegen count the pictures that the graph of the first round gives.
static int gif_count(gif_t *g) {
    for (;;) {
        int rc = av_buffersink_get_frame(g->plain, g->frame);
        if (rc < 0) {
            return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF ? 0 : rc;
        }
        rc = av_frame_make_writable(g->frame);
        if (rc >= 0) {
            gif_fewer(g->seen, g->frame);
            g->frame->colorspace = AVCOL_SPC_RGB;
            g->frame->color_range = AVCOL_RANGE_JPEG;
            av_frame_unref(g->ends);
            rc = av_frame_ref(g->ends, g->frame);
        }
        if (rc >= 0 && g->begins->buf[0] == NULL) {
            rc = av_frame_ref(g->begins, g->frame);
        }
        if (rc >= 0) {
            rc = av_buffersrc_add_frame_flags(g->count, g->frame, AV_BUFFERSRC_FLAG_PUSH);
        }
        av_frame_unref(g->frame);
        if (rc < 0) {
            return rc;
        }
    }
}

// palettegen counts what the first picture shows, and from then on each colour that goes, when it goes. So what comes later and
// is still there at the end was never counted, even if it stayed for seconds. One more picture, in which it goes, sees to that.
static int gif_count_end(gif_t *g) {
    AVFrame *f = g->ends;
    int rc = av_frame_make_writable(f); // palettegen compares it with the one it has
    for (int y = 0; rc >= 0 && y < f->height; y++) {
        uint32_t *p = (uint32_t *)(void *)(f->data[0] + (ptrdiff_t)y * f->linesize[0]);
        const uint32_t *first = (const uint32_t *)(const void *)(g->begins->data[0] + (ptrdiff_t)y * g->begins->linesize[0]);
        for (int x = 0; x < f->width; x++) {
            p[x] ^= p[x] != first[x]; // any other colour will do: it is never counted itself
        }
    }
    f->pts = g->last + 1;
    return rc < 0 ? rc : av_buffersrc_add_frame_flags(g->count, f, AV_BUFFERSRC_FLAG_PUSH);
}

static int32_t gif_leave(pion_ffmpeg_slot_t *s, int rc) {
    gif_t *g = s->obj;
    g->failed |= rc < 0 && rc != PION_FFMPEG_E_BAD_ARG;
    release(s);
    return rc < 0 ? status_of(rc) : rc;
}

#define ENTER_GIF(g)                                                                                                   \
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_GIF);                                                          \
    if (s == NULL) {                                                                                                   \
        return PION_FFMPEG_E_BAD_HANDLE;                                                                               \
    }                                                                                                                  \
    gif_t *g = s->obj;                                                                                                 \
    if (g->failed || g->finished) {                                                                                    \
        release(s);                                                                                                    \
        return PION_FFMPEG_E_STATE;                                                                                    \
    }

int64_t pion_ffmpeg_web_gif_open(const char *path, int64_t path_len, int32_t width, int32_t height) {
    if (!is_text(path, path_len) || path_len == 0 || !size_ok(width, height)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    default_log_level();
    gif_t *g = calloc(1, sizeof(*g));
    if (g == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    g->width = width;
    g->height = height;
    g->last = -1;
    g->url = file_url(path);
    g->frame = av_frame_alloc();
    g->begins = av_frame_alloc();
    g->ends = av_frame_alloc();
    g->pkt = av_packet_alloc();
    const int whole = g->url != NULL && g->frame != NULL && g->begins != NULL && g->ends != NULL && g->pkt != NULL;
    int64_t h = whole ? publish(g, PION_FFMPEG_SLOT_GIF) : PION_FFMPEG_E_NOMEM;
    if (h <= 0) {
        gif_free(g);
    }
    return h;
}

// The picture that `job` gave last, with its time in ticks, into `f`.
static int gif_picture(int64_t job, AVFrame *f) {
    pion_ffmpeg_slot_t *s = acquire(job, PION_FFMPEG_SLOT_JOB);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const job_t *j = s->obj;
    int rc = j->failed || !j->preview || j->out->buf[0] == NULL ? PION_FFMPEG_E_BAD_ARG : av_frame_ref(f, j->out);
    if (rc >= 0) {
        // From the start of the output each time, so that nothing adds up of what is rounded.
        f->pts = av_rescale_q(f->pts, av_buffersink_get_time_base(j->video.sink), GIF_TICK);
    }
    release(s);
    return rc;
}

int32_t pion_ffmpeg_web_gif_push(int64_t h, int64_t job) {
    AVFrame *f = av_frame_alloc();
    if (f == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = gif_picture(job, f); // and lets go of the job before it takes the other lock
    if (rc < 0) {
        av_frame_free(&f);
        return status_of(rc);
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_GIF);
    gif_t *g = s == NULL ? NULL : s->obj;
    if (s == NULL) {
        rc = PION_FFMPEG_E_BAD_HANDLE;
    } else if (g->failed || g->finished) {
        rc = PION_FFMPEG_E_STATE;
    } else if (f->width != g->width || f->height != g->height || f->pts <= g->last || (g->graph != NULL && (int)f->colorspace != g->matrix)) {
        rc = PION_FFMPEG_E_BAD_ARG;
    } else {
        // The colours are those of a screen, which is what a GIF is taken for.
        f->color_primaries = AVCOL_PRI_UNSPECIFIED;
        f->color_trc = AVCOL_TRC_UNSPECIFIED;
        f->time_base = GIF_TICK;
        *frame_ticks(f) = 0;
        g->last = f->pts;
        rc = g->graph == NULL ? gif_graph(g, f) : 0;
        if (rc >= 0) {
            rc = av_buffersrc_add_frame_flags(g->src, f, AV_BUFFERSRC_FLAG_PUSH);
        }
        if (rc >= 0) {
            rc = g->table == NULL ? gif_count(g) : gif_drain(g);
        }
    }
    av_frame_free(&f);
    return s == NULL ? rc : gif_leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_gif_colours(int64_t h) {
    ENTER_GIF(g)
    if (g->table != NULL || g->last < 0) {
        return gif_leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    int rc = av_buffersrc_close(g->src, g->last + 1, AV_BUFFERSRC_FLAG_PUSH);
    if (rc >= 0) {
        rc = gif_count(g);
    }
    if (rc >= 0) {
        rc = gif_count_end(g);
    }
    if (rc >= 0) {
        rc = av_buffersrc_close(g->count, g->last + 2, AV_BUFFERSRC_FLAG_PUSH);
    }
    if (rc >= 0) {
        rc = gif_drain(g);
    }
    if (rc >= 0 && g->table == NULL) {
        rc = AVERROR_BUG;
    }
    avfilter_graph_free(&g->graph);
    g->src = g->sink = g->plain = g->count = NULL;
    av_frame_unref(g->begins);
    av_frame_unref(g->ends);
    free(g->seen);
    g->seen = NULL;
    g->last = -1;
    return gif_leave(s, rc < 0 ? rc : gif_start(g));
}

int32_t pion_ffmpeg_web_gif_finish(int64_t h, int64_t length_us) {
    if (length_us < 0 || length_us > FAR_US) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_GIF(g)
    if (g->enc == NULL || g->last < 0) {
        return gif_leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    int rc = av_buffersrc_close(g->src, g->last + 1, AV_BUFFERSRC_FLAG_PUSH);
    if (rc >= 0) {
        rc = gif_drain(g);
    }
    if (rc >= 0) {
        rc = gif_encode(g, NULL);
    }
    if (rc >= 0) {
        // The last picture stays until the output ends, which need not be where a picture would.
        const int64_t rest = av_rescale_q(length_us, US, GIF_TICK) - g->last;
        rc = av_opt_set_int(g->fmt->priv_data, "final_delay", av_clip64(rest, GIF_LEAST_TICKS, UINT16_MAX), 0);
    }
    if (rc >= 0) {
        g->is_begun = 0;
        rc = av_write_trailer(g->fmt);
        int closed = avio_closep(&g->fmt->pb); // where a full disk shows at the latest
        rc = rc < 0 ? rc : closed;
    }
    g->finished = rc >= 0;
    return gif_leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_gif_close(int64_t h) {
    int32_t rc = 0;
    gif_free(unpublish(h, PION_FFMPEG_SLOT_GIF, &rc));
    return rc;
}
