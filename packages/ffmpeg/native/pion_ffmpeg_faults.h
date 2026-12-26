// Faults of FFmpeg's own filters: each is gone around here, or refused in words where that cannot be done.
//
// A part of pion_ffmpeg.c, included before `configure_graph`. What a new FFmpeg mends stays here for the older ones.

// ---------------------------------------------------------------------------------------------
// Filters that answer by halves
// ---------------------------------------------------------------------------------------------
//
// FFmpeg asks each filter for its formats, in the order of the graph. These four take theirs from the filter in front: while
// that may still give several, they say what goes in, but not yet what comes out, and ask to be asked again. If the one in front
// settles on a format they do not take, FFmpeg wants to convert for them. Since 7.0 it reads the missing half to do so, which
// is a null pointer: `format=nv12,fps=30,extractplanes=y` ended the process.
//
// Asked before all others, when nobody has any formats, they answer nothing at all. By the next round the filter in front has
// settled, and they give a whole answer.

static const char *const ASKED_FIRST[] = {"extractplanes", "histogram", "vectorscope", "waveform"};

// Puts these to the front, all others keep their order.
static void ask_first(AVFilterGraph *graph) {
    unsigned n = 0;
    for (unsigned i = 0; i < graph->nb_filters; i++) {
        AVFilterContext *f = graph->filters[i];
        if (is_listed(ASKED_FIRST, COUNT(ASKED_FIRST), f->filter->name)) {
            memmove(graph->filters + n + 1, graph->filters + n, (i - n) * sizeof(graph->filters[0]));
            graph->filters[n++] = f;
        }
    }
}

// The one format that `ctx` gives, where that is plain to see: AV_PIX_FMT_NONE does not say that there are several.
static enum AVPixelFormat sure_format(const AVFilterContext *ctx) {
    static const char *const KEEP[] = {"copy",   "crop",   "fps",   "hflip", "null", "select",
                                       "setpts", "setsar", "split", "trim",  "vflip"};
    while (ctx != NULL && is_listed(KEEP, COUNT(KEEP), ctx->filter->name)) { // `check_loops` was here before
        ctx = ctx->inputs[0] != NULL ? ctx->inputs[0]->src : NULL;
    }
    int64_t one = AV_PIX_FMT_NONE;
    if (ctx != NULL && strcmp(ctx->filter->name, "buffer") == 0) {
        av_opt_get_int(ctx->priv, "pix_fmt", 0, &one);
    } else if (ctx != NULL && strcmp(ctx->filter->name, "format") == 0) {
        uint8_t *list = NULL;
        av_opt_get(ctx->priv, "pix_fmts", 0, &list);
        one = list != NULL ? av_get_pix_fmt((const char *)list) : AV_PIX_FMT_NONE;
        av_free(list);
    }
    return (enum AVPixelFormat)one;
}

// Whether `waveform` has a whole answer to a format: to three colours of 8 bits, which it may have to convert, and to what it
// takes by itself. Its lists are the same from 5.1 to 9.1.
static int waveform_answers(const AVFilterContext *ctx, const AVPixFmtDescriptor *desc, enum AVPixelFormat f) {
    static const enum AVPixelFormat TAKEN[] = {
        // by `lowpass` alone
        AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY9, AV_PIX_FMT_GRAY10, AV_PIX_FMT_GRAY12,
        // by `color` and `acolor` too
        AV_PIX_FMT_GBRAP, AV_PIX_FMT_GBRP9, AV_PIX_FMT_GBRP10, AV_PIX_FMT_GBRP12,
        // by the flat ones too
        AV_PIX_FMT_YUV420P9, AV_PIX_FMT_YUV422P9, AV_PIX_FMT_YUV444P9, AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV422P10,
        AV_PIX_FMT_YUV444P10, AV_PIX_FMT_YUV420P12, AV_PIX_FMT_YUV422P12, AV_PIX_FMT_YUV440P12, AV_PIX_FMT_YUV444P12,
        AV_PIX_FMT_YUVA420P, AV_PIX_FMT_YUVA422P, AV_PIX_FMT_YUVA444P, AV_PIX_FMT_YUVA420P9, AV_PIX_FMT_YUVA422P9,
        AV_PIX_FMT_YUVA444P9, AV_PIX_FMT_YUVA420P10, AV_PIX_FMT_YUVA422P10, AV_PIX_FMT_YUVA444P10, AV_PIX_FMT_YUVA422P12,
        AV_PIX_FMT_YUVA444P12,
    };
    int64_t kind = 0; // `lowpass`; 4 and 5 are `color` and `acolor`, all others are flat
    av_opt_get_int(ctx->priv, "filter", 0, &kind);
    int answers = desc->nb_components == 3 && desc->comp[0].depth == 8;
    for (size_t i = kind == 0 ? 0 : kind == 4 || kind == 5 ? 4 : 8; i < COUNT(TAKEN) && !answers; i++) {
        answers = TAKEN[i] == f;
    }
    return answers;
}

// These three never give a whole answer to some formats that they do not take: RGBA straight into `waveform` ended the process,
// and so did 16 bits a colour into any of them. Before 7.0 FFmpeg says no more than that it could not choose.
static int32_t check_halves(const AVFilterGraph *graph) {
    for (unsigned i = 0; i < graph->nb_filters; i++) {
        const AVFilterContext *ctx = graph->filters[i];
        const char *name = ctx->filter->name;
        int waves = strcmp(name, "waveform") == 0;
        if ((!waves && strcmp(name, "histogram") != 0 && strcmp(name, "vectorscope") != 0) || ctx->inputs[0] == NULL) {
            continue;
        }
        enum AVPixelFormat f = sure_format(ctx->inputs[0]->src);
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(f);
        int bits = desc != NULL ? desc->comp[0].depth : 0;
        if (desc != NULL && ((bits != 8 && bits != 9 && bits != 10 && bits != 12) || (waves && !waveform_answers(ctx, desc, f)))) {
            return why_says(PION_FFMPEG_E_BAD_GRAPH, "%s cannot take pictures of the format %s: put `format=%s` before it", name,
                            desc->name, bits > 8 ? "yuv444p10" : "yuv444p");
        }
    }
    return 0;
}

// Before 6.1 `waveform` writes the second and the third colour of a grey picture above 8 bits, which has only one, and ended the
// process at the first picture.
static int32_t check_grey_waves(const AVFilterContext *ctx) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->inputs[0]->format);
    int64_t display = 0; // `overlay`, the only way that leaves the other colours alone
    av_opt_get_int(ctx->priv, "display", 0, &display);
    if (avfilter_version() >= AV_VERSION_INT(9, 12, 0) || display == 0 || desc == NULL || desc->nb_components > 1 ||
        desc->comp[0].depth <= 8) {
        return 0;
    }
    return why_says(PION_FFMPEG_E_BAD_GRAPH,
                    "waveform of FFmpeg before 6.1 cannot take pictures of the format %s: put `format=gray` before it", desc->name);
}

// ---------------------------------------------------------------------------------------------
// Pictures too small for a blur
// ---------------------------------------------------------------------------------------------
//
// `gblur` in x86 assembler works on as many rows and columns at once as fit a register, and takes for granted that a plane has
// more columns than that and more than one row (5.1 to 9.1). A smaller one goes wrong, by up to half of the scale.

// Whether `gblur` draws a plane of that size wrong with the instructions FFmpeg uses here.
static int blur_fails(int w, int h) {
#if defined(__x86_64__) || defined(_M_X64)
    int cpu = av_get_cpu_flags();
    if ((cpu & AV_CPU_FLAG_AVX2) != 0) { // also with AVX-512, which this FFmpeg may have been built without
        return w == 1 || h == 1 || (w <= 8 && h >= 8) || ((cpu & AV_CPU_FLAG_AVX512) != 0 && w <= 16 && h >= 16);
    }
    return (cpu & AV_CPU_FLAG_SSE4) != 0 && w <= 4;
#else
    (void)w, (void)h;
    return 0;
#endif
}

// Refuses a `gblur` whose picture has a plane too small for it.
static int32_t check_blur(const AVFilterContext *ctx) {
    const AVFilterLink *link = ctx->inputs[0];
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(link->format);
    int64_t blurred = 15; // of the planes, by their bits
    av_opt_get_int(ctx->priv, "planes", 0, &blurred);
    for (int i = 0; desc != NULL && i < av_pix_fmt_count_planes(link->format); i++) {
        int half = i == 1 || i == 2;
        int w = half ? AV_CEIL_RSHIFT(link->w, desc->log2_chroma_w) : link->w;
        int h = half ? AV_CEIL_RSHIFT(link->h, desc->log2_chroma_h) : link->h;
        if ((blurred >> i & 1) != 0 && blur_fails(w, h)) {
            return why_says(PION_FFMPEG_E_LIMIT,
                            "a picture of %dx%d (%s) is too small for gblur, FFmpeg would draw it wrong: make it larger before, "
                            "68x8 is enough for all",
                            link->w, link->h, desc->name);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------

// What can be told of a filter only once its graph is made.
static int32_t check_made(const AVFilterContext *ctx) {
    const char *name = ctx->filter->name;
    if (strcmp(name, "gblur") == 0) {
        return check_blur(ctx);
    }
    return strcmp(name, "waveform") == 0 ? check_grey_waves(ctx) : 0;
}
