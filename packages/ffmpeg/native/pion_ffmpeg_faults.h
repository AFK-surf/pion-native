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
// Pictures of measurements in a size or with options FFmpeg does not expect
// ---------------------------------------------------------------------------------------------
//
// These crash or draw wrong in every version from 5.1 to 9.1. They draw by themselves what they measured, so nothing that is put
// around them helps: they are refused, with a size or an option that works.

// `ahistogram` with `hmode=sign` needs an odd width, unless its loudness is linear; with `dmode=separate` a row that no histogram
// takes.
static int32_t check_loudness(const AVFilterContext *ctx) {
    const AVFilterLink *link = ctx->outputs[0];
    int64_t has_sign = 0, by_log = 1, apart = 0;
    double part = 0;
    av_opt_get_int(ctx->priv, "hmode", 0, &has_sign);
    av_opt_get_int(ctx->priv, "ascale", 0, &by_log);
    av_opt_get_int(ctx->priv, "dmode", 0, &apart);
    av_opt_get_double(ctx->priv, "rheight", 0, &part);
    if (has_sign != 0 && by_log != 0 && link->w % 2 == 0) {
        return why_says(PION_FFMPEG_E_BAD_GRAPH,
                        "ahistogram with `hmode=sign` crashes or draws wrong in FFmpeg where the width is even: give it "
                        "`size=%dx%d` and put `scale=%d:%d` behind it, or give it `ascale=lin`",
                        link->w + 1, link->h, link->w, link->h);
    }
    if (apart != 0 && (link->h < 2 || (int)((float)link->h * (float)part) >= link->h)) {
        return why_says(PION_FFMPEG_E_BAD_GRAPH,
                        "ahistogram with `dmode=separate` crashes or draws wrong in FFmpeg where the histogram takes the whole "
                        "height: give it `rheight=0.9` and at least 2 rows");
    }
    return 0;
}

// What `datascope` leaves free at an edge for its numbers, where the largest is `last`: 10 for each digit.
static int room_for(int64_t last) {
    char text[16];
    return 10 * snprintf(text, sizeof(text), "%d", (int32_t)(uint32_t)last); // which FFmpeg counts in an int
}

// `datascope` with `axis=1` needs room for the numbers of its rows and columns.
static int32_t check_axis(const AVFilterContext *ctx) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->inputs[0]->format);
    const AVFilterLink *link = ctx->outputs[0];
    int64_t axis = 0, by_ten = 0, x = 0, y = 0, shown = 15;
    av_opt_get_int(ctx->priv, "axis", 0, &axis);
    av_opt_get_int(ctx->priv, "format", 0, &by_ten);
    av_opt_get_int(ctx->priv, "x", 0, &x);
    av_opt_get_int(ctx->priv, "y", 0, &y);
    av_opt_get_int(ctx->priv, "components", 0, &shown);
    if (axis == 0 || desc == NULL) {
        return 0;
    }
    int wide = 10 * ((desc->comp[0].depth + 7) / 8 * 2 + (int)by_ten), high = 0; // of one pixel's numbers
    for (int i = 0; i < FFMAX(av_pix_fmt_count_planes(ctx->inputs[0]->format), desc->nb_components); i++) {
        high += (shown >> i & 1) != 0 ? 12 : 0;
    }
    high = FFMAX(high, 12);
    int w = link->w, h = link->h;
    for (int was = 0; was != w + h;) { // more rows may need another digit, and so more columns
        was = w + h;
        w = FFMAX(w, room_for(y + h / high));
        h = FFMAX(h, room_for(x + w / wide));
    }
    if (w == link->w && h == link->h) {
        return 0;
    }
    return why_says(PION_FFMPEG_E_LIMIT,
                    "datascope with `axis=1` crashes or draws wrong in FFmpeg at %dx%d, which has no room for its numbers: "
                    "`size=%dx%d` is enough",
                    link->w, link->h, w, h);
}

// `avsynctest` needs 2 columns and 17 rows, and a picture each second or more.
static int32_t check_marks(const AVFilterContext *ctx) {
    const AVFilterLink *link = ctx->outputs[1]; // the first is the sound
    AVRational rate = {1, 1};
    uint8_t *text = NULL; // `av_opt_get_video_rate` does not know options of that kind
    if (av_opt_get(ctx->priv, "framerate", 0, &text) >= 0) {
        av_parse_ratio(&rate, (const char *)text, INT_MAX, 0, NULL);
    }
    av_free(text);
    if (link->w < 2 || link->h < 17) {
        return why_says(PION_FFMPEG_E_LIMIT, "avsynctest crashes or draws wrong in FFmpeg at %dx%d: it needs `size=2x17` or more",
                        link->w, link->h);
    }
    if (rate.num < rate.den) {
        return why_says(PION_FFMPEG_E_LIMIT,
                        "avsynctest crashes or draws wrong in FFmpeg with `framerate=%d/%d`: it needs `framerate=1` or more",
                        rate.num, rate.den);
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Pictures below each other
// ---------------------------------------------------------------------------------------------
//
// `yuv420p` and others have one row of colour for two of brightness, and a whole one for a last row that is alone. Where a
// picture that ends like that comes below another one, `vstack`, `xstack` and `framepack` with `lines` go wrong (5.1 to 9.1),
// unless FFmpeg makes the picture of both a little higher than it was asked to, as its newer releases do at most heights.

static int colour_rows(int rows, const AVPixFmtDescriptor *desc) { return AV_CEIL_RSHIFT(rows, desc->log2_chroma_h); }

// How many rows of colour a picture of `h` rows for `link` really gets. FFmpeg is asked for one to see, with whole groups of pixels
// at its edges: older versions of `color` leave out the rest of one, and the rows and lines of colour are the same.
static int64_t rows_made(const AVFilterLink *link, int h, const AVPixFmtDescriptor *desc) {
    char size[64];
    snprintf(size, sizeof(size), "size=%dx%d:rate=1:duration=1", FFALIGN(link->w, 1 << desc->log2_chroma_w),
             FFALIGN(h, 1 << desc->log2_chroma_h));
    const char *const CHAIN[][2] = {{"color", size}, {"format", av_get_pix_fmt_name(link->format)}, {"buffersink", NULL}};
    AVFilterGraph *graph = avfilter_graph_alloc();
    AVFilterContext *made[COUNT(CHAIN)] = {NULL};
    AVFrame *one = av_frame_alloc();
    int64_t rows = 0;
    int rc = graph == NULL || one == NULL ? AVERROR(ENOMEM) : 0;
    for (size_t i = 0; rc >= 0 && i < COUNT(CHAIN); i++) {
        graph->nb_threads = 1;
        rc = avfilter_graph_create_filter(&made[i], avfilter_get_by_name(CHAIN[i][0]), NULL, CHAIN[i][1], NULL, graph);
        rc = rc < 0 || i == 0 ? rc : avfilter_link(made[i - 1], 0, made[i], 0);
    }
    rc = rc < 0 ? rc : avfilter_graph_config(graph, NULL);
    rc = rc < 0 ? rc : av_buffersink_get_frame(made[COUNT(CHAIN) - 1], one);
    if (rc >= 0 && one->buf[1] != NULL && one->linesize[1] > 0) {
        rows = (one->buf[1]->data + one->buf[1]->size - one->data[1]) / one->linesize[1];
    }
    av_frame_free(&one);
    avfilter_graph_free(&graph);
    return rows;
}

// How many rows `pad` puts above its picture, or -1 where its own words do not tell that for sure: it gives its height rounded.
static int rows_above(const AVFilterContext *pad) {
    static const char *const NAMES[] = {"in_w", "iw", "in_h", "ih", "out_w", "ow", "out_h", "oh", NULL};
    const AVFilterLink *in = pad->inputs[0], *out = pad->outputs[0];
    const double sizes[] = {in->w, in->w, in->h, in->h, out->w, out->w, out->h, out->h};
    int left = out->h - in->h;
    double y = NAN;
    uint8_t *text = NULL;
    if (av_opt_get(pad->priv, "y", 0, &text) >= 0) {
        av_expr_parse_and_eval(&y, (const char *)text, NAMES, sizes, NULL, NULL, NULL, NULL, NULL, 0, NULL);
    }
    av_free(text);
    return y > -1 && y < left + 1 ? (int)y : y <= -1 || y >= left + 2 ? left / 2 : -1; // in the middle where it does not fit
}

// Whether one more row of colour finds room behind the last one of a picture of `h` rows for `link`, or before the first one
// where the picture lies `turned`. The filter behind makes that picture, or asks the one behind itself for it.
static int has_room(const AVFilterLink *link, int h, int turned, const AVPixFmtDescriptor *desc) {
    static const char *const ASK_ON[] = {"concat", "format", "interleave", "noformat", "xfade"};
    const AVFilterContext *next = link->dst;
    const char *name = next->filter->name;
    unsigned i = 0;
    while (i < next->nb_inputs && next->inputs[i] != link) {
        i++;
    }
    const AVFilterLink *out = next->nb_outputs > 0 ? next->outputs[i % next->nb_outputs] : NULL;
    if (strcmp(name, "vflip") == 0) {
        return has_room(out, h, !turned, desc);
    }
    if (strcmp(name, "pad") == 0) {
        int above = rows_above(next), all = h + out->h - link->h;
        int beside = turned ? above / 2 : colour_rows(all, desc) - above / 2 - colour_rows(h, desc);
        return above >= 0 && (beside > 0 || has_room(out, all, turned, desc));
    }
    int64_t passes = is_listed(ASK_ON, COUNT(ASK_ON), name);
    if (strcmp(name, "transpose") == 0) {
        av_opt_get_int(next->priv, "passthrough", 0, &passes); // by now only where it turns nothing
    }
    if (passes != 0 && strcmp(name, "xfade") != 0) {
        return has_room(out, h, turned, desc);
    }
    int own = !turned && rows_made(link, h, desc) > colour_rows(h, desc);
    return own && (passes == 0 || has_room(out, h, turned, desc)); // `xfade` does either, as its time comes
}

static int32_t check_rows(const AVFilterContext *ctx) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->outputs[0]->format);
    const AVFilterLink *alone = NULL; // an input whose last row of colour has no place of its own
    int columns = 1, rows = 0, y = 0, all = ctx->outputs[0]->h;
    if (strcmp(ctx->filter->name, "xstack") == 0) {
        columns = 0;
        av_opt_get_image_size(ctx->priv, "grid", 0, &columns, &rows);
    }
    for (unsigned i = 0; desc != NULL && i < ctx->nb_inputs; i++) {
        int h = ctx->inputs[i]->h;
        int at = columns > 0 ? y : all - h; // FFmpeg takes `layout` apart as it reads it: each may be the lowest one
        alone = colour_rows(at, desc) + colour_rows(h, desc) > colour_rows(all, desc) ? ctx->inputs[i] : alone;
        y += columns > 0 && (i + 1) % (unsigned)columns == 0 ? h : 0;
    }
    if (alone == NULL || (desc->log2_chroma_h == 1 && has_room(ctx->outputs[0], all, 0, desc))) { // `yuv410p` is not worth it
        return 0;
    }
    char bits[12] = "", even[64] = "";
    if (desc->log2_chroma_h == 1) {
        snprintf(even, sizeof(even), "`scale=%d:-2`, which makes it even, or ", alone->w);
    }
    if (desc->comp[0].depth > 8) {
        snprintf(bits, sizeof(bits), "%d", desc->comp[0].depth);
    }
    return why_says(PION_FFMPEG_E_BAD_GRAPH,
                    "%s crashes or draws wrong in FFmpeg with a height like %d in %s: before each of its inputs put "
                    "%s`format=yuv%s444p%s`",
                    ctx->filter->name, alone->h, desc->name, even, (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0 ? "a" : "", bits);
}

// `framepack` knows nothing of opacity: pictures that have some go wrong (5.1 to 9.1), unless it takes them one after the other
// or column by column.
static int32_t check_pack(const AVFilterContext *ctx) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->outputs[0]->format);
    const char *a = desc != NULL ? strchr(desc->name, 'a') : NULL; // `gbrap`, `yuva420p`
    int64_t way = AV_STEREO3D_SIDEBYSIDE;
    av_opt_get_int(ctx->priv, "format", 0, &way);
    if (a != NULL && (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0 && way != AV_STEREO3D_FRAMESEQUENCE && way != AV_STEREO3D_COLUMNS) {
        return why_says(PION_FFMPEG_E_BAD_GRAPH,
                        "framepack crashes or draws wrong in FFmpeg with pictures that have opacity (%s): before each of its "
                        "inputs put `format=%.*s%s`",
                        desc->name, (int)(a - desc->name), desc->name, a + 1);
    }
    return way == AV_STEREO3D_LINES ? check_rows(ctx) : 0;
}

// ---------------------------------------------------------------------------------------------
// Pictures between others
// ---------------------------------------------------------------------------------------------
//
// `minterpolate` with `mc_mode=aobmc` goes wrong where its blocks leave a rest of the picture, except in FFmpeg's newest releases.

// Whether that is mended in an FFmpeg that calls itself `version` ("9.0.3", "n7.1.6", "7.1.6-0+deb13u1"). One that is no release
// goes by its `libavfilter`.
static int is_motion_mended(const char *version, unsigned libavfilter) {
    static const int FIRST[][3] = {{5, 1, 11}, {6, 1, 7}, {7, 1, 6}, {8, 0, 4}, {8, 1, 4}, {9, 0, 3}}; // of each branch that got it
    int is[3] = {0, 0, 0};
    if (sscanf(version + (version[0] == 'n'), "%d.%d.%d", &is[0], &is[1], &is[2]) < 2) {
        return libavfilter >= AV_VERSION_INT(12, 8, 0); // of 9.1
    }
    for (size_t i = 0; i < COUNT(FIRST); i++) {
        if (is[0] == FIRST[i][0] && is[1] == FIRST[i][1]) {
            return is[2] >= FIRST[i][2];
        }
    }
    return is[0] > 9 || (is[0] == 9 && is[1] > 0);
}

#if defined(PION_FFMPEG_TESTING)
int pion_ffmpeg_test_motion_mended(const char *version, uint32_t libavfilter) { return is_motion_mended(version, libavfilter); }
#endif

static int32_t check_motion(const AVFilterContext *ctx) {
    const AVFilterLink *link = ctx->inputs[0];
    int64_t mode = 2, blocks = 0, search = 1, size = 16;
    av_opt_get_int(ctx->priv, "mi_mode", 0, &mode);   // 2 is `mci`
    av_opt_get_int(ctx->priv, "mc_mode", 0, &blocks); // 1 is `aobmc`
    av_opt_get_int(ctx->priv, "me_mode", 0, &search); // 1 is `bilat`
    av_opt_get_int(ctx->priv, "mb_size", 0, &size);   // a power of two by now
    if (mode != 2 || blocks != 1 || search != 1 || size < 1 || (link->w % size < 2 && link->h % size < 2) ||
        is_motion_mended(av_version_info(), avfilter_version())) {
        return 0;
    }
    return why_says(PION_FFMPEG_E_BAD_GRAPH,
                    "minterpolate with `mc_mode=aobmc` crashes or draws wrong in FFmpeg %s at %dx%d, which is no multiple of %d: "
                    "give it `me_mode=bidir` or `mc_mode=obmc`",
                    av_version_info(), link->w, link->h, (int)size);
}

// ---------------------------------------------------------------------------------------------

// What can be told of a filter only once its graph is made.
static int32_t check_made(const AVFilterContext *ctx) {
    static const struct {
        const char *name;
        int32_t (*check)(const AVFilterContext *);
    } CHECKS[] = {{"ahistogram", check_loudness}, {"avsynctest", check_marks},    {"datascope", check_axis},
                  {"framepack", check_pack},      {"gblur", check_blur},          {"minterpolate", check_motion},
                  {"vstack", check_rows},         {"waveform", check_grey_waves}, {"xstack", check_rows}};
    for (size_t i = 0; i < COUNT(CHECKS); i++) {
        if (strcmp(ctx->filter->name, CHECKS[i].name) == 0) {
            return CHECKS[i].check(ctx);
        }
    }
    return 0;
}
