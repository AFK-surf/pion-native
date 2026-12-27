// Filter graphs whose pictures come out in YUV, a part of `pion_ffmpeg.c`.
//
// `overlay`, `hue`, `chromakey` and many more work in YUV, and the caller wants RGBA. FFmpeg puts a `scale` of its own behind the
// last of them, which has no SIMD for what it is asked to do (colours between the pixels interpolated, sums rounded) and takes
// longer than all the rest of the graph. Our own loops make the same pictures (`pion_ffmpeg_rgba.h`).
//
// So a graph that ends like that is opened a second time, with an end that takes what the last filter gives, and its pictures
// become RGBA on their way to the caller (`late_give`). FFmpeg settles the format that each filter works in by looking at the
// whole graph, the end too. So the second graph takes the place of the first only where all filters came to the same.
//
// They are the same pictures to the eye, not to the bit, since both round, in other places. The opacity is the same. With a colour
// for each pixel no sample is more than 1 apart. Where pixels share one, 99 % of a film's samples are the same and the others 1 or
// 2 apart. Up to 68 it was at the hard edges of made-up pictures, each time where swscale does something of its own:
// - a colour that it spread over the pixels is cut off at the white of 8 bits before it makes RGB of it;
// - a picture of less than 14 pixels, high or wide, gets its colours spread by a shorter filter;
// - of 10 bits in full range it takes a quarter, where 1023 / 255 is right;
// - in the brightest blues its sum goes past 2^31, and comes out as 0 in place of 255.

// As the reader and the writer convert. Without `accurate_rnd` colours are off by up to 5.
#define SCALE_OPTIONS "flags=bicubic+accurate_rnd+full_chroma_int+full_chroma_inp"

static int32_t filter_start(filter_t *f, const char *names, const int64_t *cfg, int outputs, settled_t *settled);

#if defined(PION_FFMPEG_TESTING)
static _Thread_local int t_ends_in_rgba; // FFmpeg makes all RGBA, as if nothing here could
void pion_ffmpeg_test_end_in_rgba(int always) { t_ends_in_rgba = always; }
#define ENDS_IN_RGBA t_ends_in_rgba
#else
#define ENDS_IN_RGBA 0
#endif

// The format as our loops take it: without its opacity, if that has 8 bits. `*full` is set for one that is always of full range.
static enum AVPixelFormat format_for_loops(enum AVPixelFormat f, int *full) {
    switch (f) {
    case AV_PIX_FMT_YUVA420P: return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_YUVA422P: return AV_PIX_FMT_YUV422P;
    case AV_PIX_FMT_YUVA444P: return AV_PIX_FMT_YUV444P;
    default: return plain_format(f, full);
    }
}

// FFmpeg 7.0 has no matrix for a link with pictures of a format that is always of full range, and the `scale` of an end in YUV
// (`put_yuv_end`) takes theirs away.
#define FORGETS_MATRIX (LIBAVFILTER_VERSION_MAJOR == 10 && LIBAVFILTER_VERSION_MINOR < 4)

// The format of the last filter before `o`, where our loops can take the place of the `scale` that FFmpeg put behind it. Not
// with half a colour at the edge: swscale spreads what there is over the odd width, and its RGBA undoes just that.
static enum AVPixelFormat yuv_before(const filter_t *f, const filter_output_t *o) {
    if (o->kind != PION_FFMPEG_KIND_VIDEO || f->deep || ENDS_IN_RGBA) {
        return AV_PIX_FMT_NONE;
    }
    const AVFilterContext *last = o->sink->inputs[0]->src->inputs[0]->src;
    unsigned i = f->linked; // from there on they are FFmpeg's, or aids, of which none ends in a `scale`
    while (i < f->graph->nb_filters && f->graph->filters[i] != last) {
        i++;
    }
    if (i == f->graph->nb_filters || strcmp(last->filter->name, "scale") != 0) {
        return AV_PIX_FMT_NONE;
    }
    const AVFilterLink *link = last->inputs[0];
    int full = 0;
    enum AVPixelFormat plain = format_for_loops(link->format, &full);
    if (!rgba_can(plain) || is_grey(plain) || (FORGETS_MATRIX && full)) {
        return AV_PIX_FMT_NONE;
    }
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(plain);
    int halves = link->w % (1 << d->log2_chroma_w) + link->h % (1 << d->log2_chroma_h);
    return halves == 0 ? link->format : AV_PIX_FMT_NONE;
}

// The rest of an end in YUV, behind `*last`, which moves on. A filter may change the size of its pictures on the way, or their
// format (`scale` with `eval=frame`, `movie`): FFmpeg's `scale` makes them as the first ones were, and hands on all others as
// they are.
static int put_yuv_end(AVFilterGraph *graph, enum AVPixelFormat f, AVFilterContext **last) {
    char want[64];
    AVFilterContext *scale = NULL, *format = NULL;
    int rc = avfilter_graph_create_filter(&scale, avfilter_get_by_name("scale"), "convert", SCALE_OPTIONS, NULL, graph);
    if (rc >= 0) {
        snprintf(want, sizeof(want), "pix_fmts=%s", av_get_pix_fmt_name(f));
        rc = avfilter_graph_create_filter(&format, avfilter_get_by_name("format"), "convert", want, NULL, graph);
    }
    if (rc >= 0) {
        rc = avfilter_link(*last, 0, scale, 0);
    }
    if (rc >= 0) {
        rc = avfilter_link(scale, 0, format, 0);
    }
    *last = format;
    return rc;
}

static int same_ratio(AVRational a, AVRational b) { return a.num == b.num && a.den == b.den; }

static int links_agree(const AVFilterLink *a, const AVFilterLink *b) {
    int same = a->type == b->type && a->format == b->format && a->w == b->w && a->h == b->h && a->sample_rate == b->sample_rate &&
               same_ratio(a->sample_aspect_ratio, b->sample_aspect_ratio) && same_ratio(a->time_base, b->time_base) &&
               av_channel_layout_compare(&a->ch_layout, &b->ch_layout) == 0;
#if LIBAVFILTER_VERSION_INT >= AV_VERSION_INT(9, 15, 100)
    same = same && a->colorspace == b->colorspace && a->color_range == b->color_range;
#endif
#if LIBAVFILTER_VERSION_INT >= AV_VERSION_INT(11, 6, 100)
    same = same && a->alpha_mode == b->alpha_mode;
#endif
    return same;
}

// Whether all filters of the description work the same way in both graphs, and all but the ends in YUV give the same. They lie in
// the same order: that of the text which made both (`own_first`).
static int graphs_agree(const filter_t *a, const filter_t *b) {
    int same = a->described == b->described;
    for (unsigned i = 0; same && i < a->described; i++) {
        const AVFilterContext *x = a->graph->filters[i], *y = b->graph->filters[i];
        same = x->filter == y->filter && x->nb_inputs == y->nb_inputs && x->nb_outputs == y->nb_outputs;
        for (unsigned k = 0; same && k < x->nb_inputs; k++) {
            same = links_agree(x->inputs[k], y->inputs[k]);
        }
        for (unsigned k = 0; same && k < x->nb_outputs; k++) {
            same = links_agree(x->outputs[k], y->outputs[k]);
        }
    }
    for (int i = 0; same && i < a->n_out; i++) {
        const AVFilterContext *x = a->out[i].sink, *y = b->out[i].sink;
        same = same_ratio(av_buffersink_get_time_base(x), av_buffersink_get_time_base(y)) &&
               same_ratio(av_buffersink_get_frame_rate(x), av_buffersink_get_frame_rate(y)) &&
               (b->out[i].in_yuv || links_agree(x->inputs[0], y->inputs[0]));
    }
    return same;
}

// `f`, which has just been opened and has seen no picture, or the graph that takes its place; the other one is freed.
static filter_t *end_in_yuv(filter_t *f, const char *names, const int64_t *cfg, int outputs, settled_t *settled) {
    filter_t *g = filter_new(cfg);
    int any = 0;
    for (int i = 0; g != NULL && i < f->n_out; i++) {
        enum AVPixelFormat format = yuv_before(f, &f->out[i]);
        if (format != AV_PIX_FMT_NONE) {
            g->out[i].format = format;
            g->out[i].in_yuv = any = 1;
        }
    }
    if (any && filter_start(g, names, cfg, outputs, settled) == 0 && graphs_agree(f, g)) {
        FFSWAP(filter_t *, f, g);
    }
    filter_free(g);
    forget_why(); // that the second one could not be opened is no failure
    return f;
}

// What makes RGBA of a picture that came out in YUV, as FFmpeg's `scale` would. NULL: no memory. Each picture has one of its own,
// so it is for one thread: helpers would be started for each and end with it.
static rgba_t *yuv_loops(const AVFrame *f) {
    int matrix = no_matrix(f->colorspace) ? SWS_CS_DEFAULT : f->colorspace, full = 0;
    enum AVPixelFormat plain = format_for_loops(f->format, &full);
#if LIBSWSCALE_VERSION_MAJOR < 9
    full = full && f->color_range != AVCOL_RANGE_MPEG; // since then a format that is of full range is so whatever the picture says
#endif
    full = full || f->color_range == AVCOL_RANGE_JPEG;
    return rgba_open(plain, f->width, f->height, f->width, f->height, sws_getCoefficients(matrix), full, 0, 1);
}

// Puts the opacity of 32 pixels into them. The compilers make vectors of this.
static void put_opacity(uint8_t *to, const uint8_t *alpha) {
    uint32_t px[32];
    memcpy(px, to, sizeof(px));
    for (int i = 0; i < 32; i++) {
        px[i] = (px[i] & 0xffffff) | (uint32_t)alpha[i] << 24;
    }
    memcpy(to, px, sizeof(px));
}

// A picture with an opacity, which is put into each row while that is in the first cache. Most have none anywhere, or only here
// and there.
static void yuva_convert(const rgba_t *c, const AVFrame *f, uint8_t *to) {
    draft_t d = rgba_draft(c, 0);
    for (int y = 0; y < f->height; y++, to += (ptrdiff_t)f->width * 4) {
        const uint8_t *alpha = f->data[3] + (ptrdiff_t)f->linesize[3] * y;
        rgba_rows(c, &d, (const uint8_t *const *)f->data, f->linesize, y, 1, to, 0);
        int x = 0;
        for (; x + 32 <= f->width; x += 32) {
            const uint8_t *a = alpha + x;
            if ((AV_RN64(a) & AV_RN64(a + 8) & AV_RN64(a + 16) & AV_RN64(a + 24)) != UINT64_MAX) {
                put_opacity(to + x * 4, a);
            }
        }
        for (; x < f->width; x++) {
            to[x * 4 + 3] = alpha[x];
        }
    }
}

#if defined(PION_FFMPEG_TESTING)
// The format in which pictures come out of the graph for output `i`, before the caller gets RGBA of them.
int pion_ffmpeg_test_end_format(int64_t h, int i) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    int format = s == NULL ? AV_PIX_FMT_NONE : ((const filter_t *)s->obj)->out[i].format;
    if (s != NULL) {
        release(s);
    }
    return format;
}
#endif
