// Faults of FFmpeg's own filters: each is gone around here, or refused in words where that cannot be done.
//
// A part of pion_ffmpeg.c, included before `configure_graph`. What a new FFmpeg mends stays here for the older ones.

// ---------------------------------------------------------------------------------------------
// Grey pictures of more than 8 bits
// ---------------------------------------------------------------------------------------------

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
// Pictures that lie upside down
// ---------------------------------------------------------------------------------------------
//
// `vflip` draws nothing: it hands on the picture that it got, to be read from the last row to the first, and has the filter in
// front of it draw one that lies like that. Some twenty filters crash or draw wrong beside such a picture, others with each version
// and each kind of processor: `deshake`, `interlace`, `lut3d`, `phase`, `super2xsai`, `tinterlace`, `xpsnr`. What `vectorscope`
// gives lies like that too.
//
// So a `null` goes before `vflip`, which costs nothing and has the filter in front draw as it always does, and a `copy` sets the
// picture right where one behind gets it that is not known to take it (`mend_turned`).
//
// `crop`, `field`, `pad`, `separatefields` and `untile` draw little or nothing either: what they hand on is a part of a picture,
// or every other row. They get no such aids, since they need none: all filters of `ALLOWED` were tried behind them and in front
// of them, in all formats, and few went wrong. Two need a `null` behind them, which stand here, and two more `mend_lut`.

// Filters that never forward a downstream `get_video_buffer` and are known safe right before `vflip`.
static const char *const SAFE_BEFORE_VFLIP[] = {"buffer", "copy", "hflip", "null", "rotate", "transpose", "vflip", "view"};
// Filters that forward `get_video_buffer` without triggering a format conversion (`auto_scale`).
static const char *const PASS_BEFORE_VFLIP[] = {"crop", "fps", "select", "setdar", "setpts", "setsar", "trim"};
// Filters that break `get_video_buffer` forwarding behind `maskedclamp` or `tonemap`.
static const char *const SAFE_AFTER_CLAMP[] = {"copy", "null"};
static const char *const PASS_AFTER_CLAMP[] = {"format", "fps", "noformat", "select", "setdar", "setpts", "setsar", "trim"};

static int32_t keep_apart(AVFilterGraph *graph, AVFilterContext *const *own, unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        const char *name = own[i]->filter->name;
        if (strcmp(name, "vflip") == 0) {
            const AVFilterContext *prev = own[i]->nb_inputs > 0 && own[i]->inputs[0] != NULL ? own[i]->inputs[0]->src : NULL;
            for (; prev != NULL && prev->nb_inputs == 1 &&
                   is_listed(PASS_BEFORE_VFLIP, COUNT(PASS_BEFORE_VFLIP), prev->filter->name);
                 prev = prev->inputs[0]->src) {
            }
            if (prev == NULL || (prev->enable_str == NULL &&
                                 is_listed(SAFE_BEFORE_VFLIP, COUNT(SAFE_BEFORE_VFLIP), prev->filter->name))) {
                continue;
            }
            int rc = put_beside(graph, own[i], 0, "null");
            if (rc == AVERROR_FILTER_NOT_FOUND) {
                return why_says(PION_FFMPEG_E_BAD_GRAPH,
                                "vflip crashes or draws wrong in FFmpeg behind %s: put `null` or `copy` between them",
                                prev->filter->name);
            }
            if (rc < 0) {
                return rc == AVERROR(E2BIG) ? PION_FFMPEG_E_LIMIT : status_of(rc);
            }
        } else if (strcmp(name, "maskedclamp") == 0 || strcmp(name, "tonemap") == 0) {
            const AVFilterContext *next = own[i]->nb_outputs > 0 && own[i]->outputs[0] != NULL ? own[i]->outputs[0]->dst : NULL;
            for (; next != NULL && next->nb_outputs == 1 &&
                   is_listed(PASS_AFTER_CLAMP, COUNT(PASS_AFTER_CLAMP), next->filter->name);
                 next = next->outputs[0]->dst) {
            }
            if (next == NULL || next->nb_outputs == 0 ||
                is_listed(SAFE_AFTER_CLAMP, COUNT(SAFE_AFTER_CLAMP), next->filter->name)) {
                continue;
            }
            int rc = put_beside(graph, own[i], AID_BEHIND, "null");
            if (rc == AVERROR_FILTER_NOT_FOUND) {
                return why_says(PION_FFMPEG_E_BAD_GRAPH,
                                "%s crashes or draws wrong in FFmpeg before %s: put `null` or `copy` between them", name,
                                next->filter->name);
            }
            if (rc < 0) {
                return rc == AVERROR(E2BIG) ? PION_FFMPEG_E_LIMIT : status_of(rc);
            }
        }
    }
    return 0;
}

// These draw the right thing from a picture that lies upside down. Each of them may hand on the very picture that it got.
static const char *const TAKE_TURNED[] = {
    "behind", "colorbalance", "copy",    "crop",   "drawbox",  "drawgrid", "eq",       "fade",         "format",       "fps",
    "hflip",  "hide",         "hue",     "lutrgb", "lutyuv",   "negate",   "noformat", "null",         "overlay_move", "overlay_rest",
    "pad",    "rotate",       "scale",   "select", "setdar",   "setpts",   "setsar",   "transpose",    "trim",         "view",
};

// Whether it always makes a right-side-up picture of its own out of the one that it got (and has no timeline `enable=`).
static int made_another(const AVFilterContext *ctx) {
    const char *name = ctx->filter->name;
    if (strcmp(name, "copy") == 0 || strcmp(name, "view") == 0) {
        return 1;
    }
    const AVFilterLink *in = ctx->inputs[0], *out = ctx->outputs[0];
    return (strcmp(name, "scale") == 0 || strcmp(name, "transpose") == 0) &&
           (in->w != out->w || in->h != out->h || in->format != out->format);
}

static int32_t mend_turned_link(const AVFilterContext *origin, const AVFilterLink *link, unsigned at, aids_t *aids, int depth) {
    const AVFilterContext *next = link->dst;
    for (; next->nb_outputs == 1 && is_listed(TAKE_TURNED, COUNT(TAKE_TURNED), next->filter->name); next = next->outputs[0]->dst) {
        if (made_another(next)) {
            return 0;
        }
        // As late as it can be, since `crop` and `fps` leave less to copy, but before a `format`: the next one may go by what that
        // gives, and would see all formats behind a `copy`.
        const unsigned place = place_of(origin->graph->filters, aids->own, next);
        at = place < aids->own && strstr(next->filter->name, "format") == NULL ? place : at;
    }
    // The six that go by the one before them take such a picture and give one of their own. With a filter between, FFmpeg would
    // ask them in another round than it does by itself.
    if (next->nb_outputs == 0 || strcmp(next->filter->name, "vflip") == 0 || goes_by_others(next)) {
        return 0;
    }
    if (depth < 32 && strcmp(next->filter->name, "split") == 0) {
        int asks = 0;
        for (unsigned k = 0; k < next->nb_outputs; k++) {
            int32_t st = mend_turned_link(origin, next->outputs[k], at, aids, depth + 1);
            if (st < 0) {
                return st;
            }
            asks |= st == GRAPH_AGAIN;
        }
        return asks ? GRAPH_AGAIN : 0;
    }
    if (has_aid_on(aids, at, AID_TURNED)) {
        return 0;
    }
    int32_t st = ask_aid(aids, at, AID_TURNED, "copy");
    return st != 0 ? st
                   : why_says(PION_FFMPEG_E_BAD_GRAPH,
                              "%s crashes or draws wrong in FFmpeg behind %s: put `copy` or a format conversion between them",
                              next->filter->name, origin->filter->name);
}

// Goes on from a filter that gives such pictures to the first one that is not known to take them. None is where the picture goes
// out before, is made anew or turned back.
static int32_t mend_turned(AVFilterContext *ctx, unsigned at, aids_t *aids) {
    return mend_turned_link(ctx, ctx->outputs[0], at, aids, 0);
}

// ---------------------------------------------------------------------------------------------
// Two ways to help a filter with a picture that it gets wrong
// ---------------------------------------------------------------------------------------------
//
// It is given a larger one, and only the part that is wanted goes on (`enlarge`). Or it is given one with a colour for each pixel,
// where some share one, and that goes back into the old format behind it (`spread`): `scale` with `flags=neighbor` only repeats
// colours and picks them out again, so no value changes. In either way what goes on has the size and the format that it had, so
// nothing changes for the filters around.
//
// What makes a picture larger is `tile`, since `pad` leaves out a last row or column that shares its colour with none.

// Columns and rows that do for every filter here, in each plane.
static int room_beside(const AVPixFmtDescriptor *desc) { return 16 << FFMAX(desc->log2_chroma_w, desc->log2_chroma_h); }

// The format with a plane for each colour and the same numbers, for `fillborders`, which knows no other.
static const char *name_apart(const AVPixFmtDescriptor *desc) {
    if ((desc->flags & AV_PIX_FMT_FLAG_PLANAR) != 0 || desc->nb_components < 3) {
        return desc->name;
    }
    if ((desc->flags & AV_PIX_FMT_FLAG_RGB) == 0) {
        return "yuv422p";
    }
    return (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0 ? "gbrap" : "gbrp";
}

// `more_w` columns at the right, `more_h` rows at the bottom and, with `lead`, that room at the left and at the top. They are
// filled as `fill` says, a mode of `fillborders`, or black. 0 where this FFmpeg lacks a filter for it.
static int32_t enlarge(const AVFilterContext *ctx, unsigned at, aids_t *aids, int lead, int more_w, int more_h,
                       const char *fill) {
    const AVFilterLink *out = ctx->outputs[0];
    int32_t st = GRAPH_AGAIN;
    int room = 0;
    AVBPrint b;
    for (unsigned i = 0; st == GRAPH_AGAIN && i < ctx->nb_inputs; i++) {
        const AVFilterLink *in = ctx->inputs[i];
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(in->format);
        room = room_beside(desc);
        int from = lead ? 0 : room, beside = lead ? room : 0;
        av_bprint_init(&b, 0, AV_BPRINT_SIZE_AUTOMATIC);
        av_bprintf(&b, "format=%s,", desc->name);
        if (fill != NULL && strcmp(name_apart(desc), desc->name) != 0) {
            av_bprintf(&b, "format=%s,", name_apart(desc));
        }
        av_bprintf(&b, "tile=1x1:margin=%d,", room);
        if (fill != NULL) {
            av_bprintf(&b, "fillborders=%d:%d:%d:%d:%s,", room, room, room, room, fill);
        }
        av_bprintf(&b, "crop=%d:%d:%d:%d:exact=1,format=%s", in->w + beside + more_w, in->h + beside + more_h, from, from,
                   desc->name);
        st = ask_aid(aids, at, (int)i, b.str);
    }
    if (st == GRAPH_AGAIN) {
        int from = lead ? room : 0;
        av_bprint_init(&b, 0, AV_BPRINT_SIZE_AUTOMATIC);
        av_bprintf(&b, "crop=%d:%d:%d:%d:exact=1,format=%s", out->w, out->h, from, from, av_get_pix_fmt_name(out->format));
        st = ask_aid(aids, at, AID_BEHIND, b.str);
    }
    return st;
}

// Writes the name of the format that is like `desc` but has a colour for each pixel: "yuva444p10" for `yuva420p10le`.
static const char *name_full(const AVPixFmtDescriptor *desc, char name[32]) {
    char bits[12] = "";
    if (desc->comp[0].depth > 8) {
        snprintf(bits, sizeof(bits), "%d", desc->comp[0].depth);
    }
    snprintf(name, 32, "yuv%s%s444p%s", (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0 ? "a" : "",
             strncmp(desc->name, "yuvj", 4) == 0 ? "j" : "", bits);
    return name;
}

// All its pictures have the same format. 0 where that cannot be taken apart, or this FFmpeg lacks a filter for it.
// `scale` with `flags=neighbor` keeps every number unchanged, whatever the range: before 7.0 only frames carry the range, and
// `scale` tags limited without converting numbers; from 7.0 the link carries it unchanged through `scale`.
static int32_t spread(const AVFilterContext *ctx, unsigned at, aids_t *aids) {
    enum AVPixelFormat f = ctx->outputs[0]->format;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(f);
    int wide = 1 << desc->log2_chroma_w, high = 1 << desc->log2_chroma_h, room = room_beside(desc);
    char full[32];
    if (av_get_pix_fmt(name_full(desc, full)) == AV_PIX_FMT_NONE || !sws_isSupportedInput(f) || !sws_isSupportedOutput(f)) {
        return 0;
    }
    int32_t st = GRAPH_AGAIN;
    for (unsigned i = 0; st == GRAPH_AGAIN && i <= ctx->nb_inputs; i++) {
        const AVFilterLink *link = i < ctx->nb_inputs ? ctx->inputs[i] : ctx->outputs[0];
        int w = FFALIGN(link->w, wide), h = FFALIGN(link->h, high); // `scale` goes astray with half a colour at an edge
        AVBPrint b;
        av_bprint_init(&b, 0, AV_BPRINT_SIZE_AUTOMATIC);
        av_bprintf(&b, "format=%s,", i < ctx->nb_inputs ? desc->name : full);
        if (w != link->w || h != link->h) {
            if (i < ctx->nb_inputs && f == AV_PIX_FMT_UYVY422) {
                // `tile` takes no packed format and would ask for `yuv422p`, which crashes or draws wrong from `uyvy422` at odd
                // widths in FFmpeg 8.0 on x86-64.
                av_bprintf(&b, "format=yuva422p,");
            }
            av_bprintf(&b, "tile=1x1:margin=%d,crop=%d:%d:%d:%d,", room, w, h, room, room);
        }
        if (i < ctx->nb_inputs) { // the middle of what shares a colour, where `scale` finds the same for all of it
            av_bprintf(&b, "scale=flags=neighbor:in_h_chr_pos=%d:in_v_chr_pos=%d,format=%s", 128 * wide - 128, 128 * high - 128,
                       full);
        } else { // the first pixel of it
            av_bprintf(&b, "scale=flags=neighbor:out_h_chr_pos=0:out_v_chr_pos=0,format=%s", desc->name);
        }
        if (w != link->w || h != link->h) {
            av_bprintf(&b, ",crop=%d:%d:0:0:exact=1", link->w, link->h);
        }
        st = ask_aid(aids, at, i < ctx->nb_inputs ? (int)i : AID_BEHIND, b.str);
    }
    return st;
}

// ---------------------------------------------------------------------------------------------
// Pictures too small for a blur
// ---------------------------------------------------------------------------------------------
//
// `gblur` in x86 assembler works on as many rows and columns at once as fit a register, and takes for granted that a plane has
// more columns than that and more than one row (5.1 to 9.1). A smaller one goes wrong, by up to half of the scale.
//
// It begins each row with the first pixel, as if there were more of the same before it. So with more of the same there, and above
// the picture, it draws the very picture that its C code does.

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

static int32_t mend_blur(AVFilterContext *ctx, unsigned at, aids_t *aids) {
    const AVFilterLink *link = ctx->inputs[0];
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(link->format);
    int64_t blurred = 15, steps = 1; // of the planes, by their bits
    av_opt_get_int(ctx->priv, "planes", 0, &blurred);
    av_opt_get_int(ctx->priv, "steps", 0, &steps);
    int fails = 0, rows = link->h;
    for (int i = 0; i < av_pix_fmt_count_planes(link->format); i++) {
        int half = i == 1 || i == 2;
        int w = half ? AV_CEIL_RSHIFT(link->w, desc->log2_chroma_w) : link->w;
        int h = half ? AV_CEIL_RSHIFT(link->h, desc->log2_chroma_h) : link->h;
        if ((blurred >> i & 1) != 0) {
            fails |= blur_fails(w, h);
            rows = FFMIN(rows, h);
        }
    }
    // A thread more than there are rows gets none to draw, and draws one that is another's all the same.
    if (ctx->nb_threads <= 0 || ctx->nb_threads > rows) {
        ctx->nb_threads = rows;
    }
    if (!fails) {
        return 0;
    }
    // With more steps the margin is blurred too, before it is needed again, and `fillborders` has no floating point.
    int fills = steps == 1 && (desc->flags & AV_PIX_FMT_FLAG_FLOAT) == 0;
    int32_t st = fills ? enlarge(ctx, at, aids, 1, 0, 0, "smear") : 0;
    return st != 0 ? st
                   : why_says(PION_FFMPEG_E_LIMIT,
                              "a picture of %dx%d (%s) is too small for gblur, FFmpeg would draw it wrong: make it larger before, "
                              "68x8 is enough for all",
                              link->w, link->h, desc->name);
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
// Sizes that end with half a colour
// ---------------------------------------------------------------------------------------------
//
// `yuv420p` and others have one row of colour for two of brightness, and a whole one for a last row that is alone; so with columns.
// Filters that put pictures or rows together take that one for more than it is, and go wrong (5.1 to 9.1).

// `colormatrix`, `tinterlace` where it makes pictures twice as high, and `framepack` with `lines` need whole rows of colour, and
// `kerndeint` a whole pair of them, since it works on two fields.
static int32_t mend_height(AVFilterContext *ctx, unsigned at, aids_t *aids) {
    const char *name = ctx->filter->name;
    const AVFilterLink *link = ctx->inputs[0];
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(link->format);
    int fields = strcmp(name, "kerndeint") == 0, h = FFALIGN(link->h, 1 << (desc->log2_chroma_h + fields));
    int64_t way = 0;
    int doubles = 1;
    if (strcmp(name, "tinterlace") == 0) {
        av_opt_get_int(ctx->priv, "mode", 0, &way);
        doubles = way == 0 || way == 3 || way == 7; // `merge`, `pad`, `mergex2`
    } else if (strcmp(name, "framepack") == 0) {
        av_opt_get_int(ctx->priv, "format", 0, &way);
        doubles = way == AV_STEREO3D_LINES;
    }
    if (fields && AV_CEIL_RSHIFT(link->h, desc->log2_chroma_h) < 4) { // FFmpeg's newest releases say so themselves
        return why_says(PION_FFMPEG_E_LIMIT, "kerndeint crashes or draws wrong in FFmpeg at %dx%d in %s: it needs %d rows or more",
                        link->w, link->h, desc->name, (3 << desc->log2_chroma_h) + 1);
    }
    if (h == link->h || !doubles) {
        return 0;
    }
    // A mirror shows each field its own rows.
    int32_t st = enlarge(ctx, at, aids, 0, 0, h - link->h, fields ? "reflect" : NULL);
    return st != 0 ? st
                   : why_says(PION_FFMPEG_E_BAD_GRAPH,
                              "%s crashes or draws wrong in FFmpeg with a height like %d in %s: put `scale=%d:%d` before it", name,
                              link->h, desc->name, link->w, h);
}

// `waveform` with `lowpass` draws each row or column of colour as many times as pixels share it: at an odd size the last one goes
// past the picture (5.1 to 9.1). With `parade` several components lie side by side, so one crop behind it cannot take the extra
// rows or columns off each.
static int32_t mend_waveform(AVFilterContext *ctx, unsigned at, aids_t *aids) {
    const AVFilterLink *in = ctx->inputs[0];
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(in->format);
    int64_t mode = 1, filter = 0, display = 1, shown = 1;
    av_opt_get_int(ctx->priv, "mode", 0, &mode);
    av_opt_get_int(ctx->priv, "filter", 0, &filter);
    av_opt_get_int(ctx->priv, "display", 0, &display);
    av_opt_get_int(ctx->priv, "components", 0, &shown);
    if (filter != 0 || desc == NULL || (shown & 6) == 0) {
        return 0;
    }
    int w = mode != 0 ? FFALIGN(in->w, 1 << desc->log2_chroma_w) : in->w;
    int h = mode == 0 ? FFALIGN(in->h, 1 << desc->log2_chroma_h) : in->h;
    if (w == in->w && h == in->h) {
        return 0;
    }
    int acomp = 0;
    for (int i = 0; i < desc->nb_components; i++) {
        acomp += (shown >> i & 1) != 0;
    }
    int32_t st = display != 2 || acomp <= 1 ? enlarge(ctx, at, aids, 0, w - in->w, h - in->h, NULL) : 0;
    return st != 0 ? st
                   : why_says(PION_FFMPEG_E_BAD_GRAPH,
                              "waveform crashes or draws wrong in FFmpeg at %dx%d in %s: put `scale=%d:%d` before it", in->w,
                              in->h, desc->name, w, h);
}

// Whether a picture that ends where the `all` of them ends brings a row or column of colour more than there is place for.
static int sticks_out(int all, int size, int log2) {
    return AV_CEIL_RSHIFT(all - size, log2) + AV_CEIL_RSHIFT(size, log2) > AV_CEIL_RSHIFT(all, log2);
}

// `hstack`, `vstack` and `xstack` put each picture where the last one ends, and what one has too much into the next: that draws
// over it when they come one after the other. Only the last one has none behind it. In a format with only one plane, `yuyv422`,
// they put a picture that begins with the second pixel of a pair one pixel too far.
static int32_t mend_stack(AVFilterContext *ctx, unsigned at, aids_t *aids) {
    const char *name = ctx->filter->name;
    const AVFilterLink *out = ctx->outputs[0], *fails = NULL;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(out->format);
    int across = strcmp(name, "vstack") != 0, down = strcmp(name, "hstack") != 0;
    // A column too much is seen only where a row of colour is a multiple of 16 long.
    int is_full = AV_CEIL_RSHIFT(out->w, desc->log2_chroma_w) * desc->comp[desc->nb_components > 2].step % 16 == 0;
    uint8_t *layout = NULL;
    int is_chosen = across && down && av_opt_get(ctx->priv, "layout", 0, &layout) >= 0 && layout != NULL && layout[0] != 0;
    int is_free = is_chosen && ctx->nb_inputs > 2; // of places that the caller chose any may be the next one of any other
    av_free(layout);
    int is_packed = across && desc->log2_chroma_w > 0 && (desc->flags & AV_PIX_FMT_FLAG_PLANAR) == 0 &&
                    sws_isSupportedOutput(out->format); // else nothing could be done about it
    for (unsigned i = 0; i < ctx->nb_inputs; i++) {
        const AVFilterLink *in = ctx->inputs[i];
        if ((!down || in->h % (1 << desc->log2_chroma_h) == 0) && (!across || in->w % (1 << desc->log2_chroma_w) == 0) &&
            !(is_packed && is_chosen)) {
            continue;
        }
        ctx->nb_threads = 1;                                       // one after the other
        int is_last = (across && down) || i == ctx->nb_inputs - 1; // of those of `xstack` any may be
        int too_long = down && sticks_out(out->h, in->h, desc->log2_chroma_h);
        int too_wide = across && is_full && sticks_out(out->w, in->w, desc->log2_chroma_w);
        fails = is_free || (is_packed && (down || !is_last)) || (is_last && (too_long || too_wide)) ? in : fails;
    }
    if (fails == NULL) {
        return 0;
    }
    char full[32];
    int32_t st = spread(ctx, at, aids);
    return st != 0 ? st
                   : why_says(PION_FFMPEG_E_BAD_GRAPH,
                              "%s crashes or draws wrong in FFmpeg with a size like %dx%d in %s: before each of its inputs put "
                              "`format=%s`",
                              name, fails->w, fails->h, desc->name, name_full(desc, full));
}

// Whether `crop` with `exact=1` can take colours from a wrong place in this input format.
static int crop_can_fail(const AVFilterContext *ctx) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->inputs[0]->format);
    int64_t exact = 0;
    av_opt_get_int(ctx->priv, "exact", 0, &exact);
    return exact != 0 && desc != NULL && desc->log2_chroma_w > 0 && desc->comp[1].step >= 2;
}

// Whether `crop` with `exact=1` takes the colours from a wrong place: so it does where `x` is odd, in a format with half the
// columns of colour and two bytes or more from one to the next. `x` may change with each picture.
static int crop_fails(const AVFilterContext *ctx, const char *x) {
    static const char *const NAMES[] = {"in_w", "iw",  "in_h", "ih",  "out_w", "ow",   "out_h",
                                        "oh",   "a",   "sar",  "dar", "hsub",  "vsub", NULL};
    if (!crop_can_fail(ctx)) {
        return 0;
    }
    const AVFilterLink *in = ctx->inputs[0], *out = ctx->outputs[0];
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(in->format);
    int wide = 1 << desc->log2_chroma_w, high = 1 << desc->log2_chroma_h;
    double a = (double)in->w / in->h, sar = in->sample_aspect_ratio.num > 0 ? av_q2d(in->sample_aspect_ratio) : 1;
    const double sizes[] = {in->w, in->w, in->h, in->h, out->w, out->w, out->h, out->h, a, sar, a * sar, wide, high};
    AVExpr *e = NULL;
    double now = NAN, later = NAN;
    if (av_expr_parse(&e, x, NAMES, NULL, NULL, NULL, NULL, 100, NULL) >= 0) { // else it asks for more than sizes
        now = av_expr_eval(e, sizes, NULL);
        later = av_expr_eval(e, sizes, NULL); // `random` gives another
    }
    av_expr_free(e);
    if (!(now == later)) { // or no number
        return 1;
    }
    double most = in->w - out->w;
    return lrint(now <= 0 ? 0 : now >= most ? most : now) % wide != 0;
}

static int32_t crop_says(const AVFilterContext *ctx, int32_t code) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->inputs[0]->format);
    char full[32];
    return why_says(code, "crop with `exact=1` draws wrong in FFmpeg where `x` is odd in %s: put `format=%s` before it", desc->name,
                    name_full(desc, full));
}

// Whether FFmpeg's own expression parser reads `hsub` or `vsub` from `s` (which strips whitespace first, so `h sub` == `hsub`).
static int uses_subsampling(const char *s) {
    static const char *const WITHOUT[] = {"in_w", "iw",  "in_h", "ih", "out_w", "ow", "out_h", "oh",
                                          "a",    "sar", "dar",  "x",  "y",     "n",  "pos",   "t", NULL};
    static const char *const WITH[] = {"in_w", "iw",  "in_h", "ih",   "out_w", "ow", "out_h", "oh",  "a",
                                       "sar",  "dar", "hsub", "vsub", "x",     "y",  "n",     "pos", "t", NULL};
    AVExpr *e = NULL;
    if (av_expr_parse(&e, s, WITHOUT, NULL, NULL, NULL, NULL, 100, NULL) >= 0) {
        av_expr_free(e);
        return 0;
    }
    int used = av_expr_parse(&e, s, WITH, NULL, NULL, NULL, NULL, 100, NULL) >= 0;
    av_expr_free(e);
    return used;
}

// Whether `mend_crop` widened this `crop` filter to 4:4:4 with `spread`.
static int crop_was_spread(const AVFilterContext *ctx, unsigned own) {
    if (ctx->nb_inputs < 1 || ctx->nb_outputs < 1 || ctx->inputs[0] == NULL || ctx->outputs[0] == NULL) {
        return 0;
    }
    const AVFilterContext *src = ctx->inputs[0]->src, *dst = ctx->outputs[0]->dst;
    return place_of(ctx->graph->filters, own, src) == own && strcmp(src->name, "format") == 0 &&
           place_of(ctx->graph->filters, own, dst) == own;
}

static int32_t mend_crop(AVFilterContext *ctx, unsigned at, aids_t *aids) {
    if (!crop_can_fail(ctx)) {
        return 0;
    }
    uint8_t *x = NULL;
    int fails = av_opt_get(ctx->priv, "x", 0, &x) < 0 || x == NULL || crop_fails(ctx, (const char *)x);
    av_free(x);
    if (!fails) {
        return 0;
    }
    static const char *const OPTIONS[] = {"w", "h", "x", "y"};
    int by_group = 0;
    for (size_t i = 0; i < COUNT(OPTIONS); i++) {
        uint8_t *text = NULL;
        // Whoever asks how many pixels share a colour keeps to that, and gets another answer behind `spread`.
        if (av_opt_get(ctx->priv, OPTIONS[i], 0, &text) < 0 || text == NULL) {
            by_group = 1;
        } else {
            by_group |= uses_subsampling((const char *)text);
        }
        av_free(text);
    }
    if (by_group) {
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->inputs[0]->format);
        char full[32];
        return why_says(PION_FFMPEG_E_BAD_GRAPH,
                        "crop with `exact=1` draws wrong in FFmpeg where `x` is odd in %s: put `format=%s` before it and write "
                        "numbers instead of `hsub`/`vsub`",
                        desc->name, name_full(desc, full));
    }
    int32_t st = spread(ctx, at, aids);
    return st != 0 ? st : crop_says(ctx, PION_FFMPEG_E_BAD_GRAPH);
}

// ---------------------------------------------------------------------------------------------
// Formats that a filter takes for others
// ---------------------------------------------------------------------------------------------

// `alphaextract` and `extractplanes` look for the opacity behind three colours, and grey pictures have one (5.1 to 9.1): what they
// give is that of the next pixel.
static int32_t mend_grey(AVFilterContext *ctx, unsigned at, aids_t *aids) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->inputs[0]->format);
    int64_t planes = 8; // that of the opacity
    if (strcmp(ctx->filter->name, "extractplanes") == 0) {
        av_opt_get_int(ctx->priv, "planes", 0, &planes);
    }
    if ((planes & 8) == 0 || desc->nb_components != 2 || (desc->flags & AV_PIX_FMT_FLAG_ALPHA) == 0) {
        return 0;
    }
    char chain[128];
    const char *bits = desc->comp[0].depth <= 8 ? "" : (desc->flags & AV_PIX_FMT_FLAG_BE) != 0 ? "16be" : "16";
    snprintf(chain, sizeof(chain), "format=%s,scale=in_range=full:out_range=full,format=yuva444p%s", desc->name, bits);
    int32_t st = (desc->flags & AV_PIX_FMT_FLAG_FLOAT) == 0 ? ask_aid(aids, at, 0, chain) : 0;
    return st != 0 ? st
                   : why_says(PION_FFMPEG_E_BAD_GRAPH,
                              "%s draws wrong in FFmpeg with pictures of the format %s: put `format=yuva444p%s` before it",
                              ctx->filter->name, desc->name, bits);
}

// `lut3d` and `haldclut` in x86 assembler crash behind `crop` and `untile` with pictures of floating point.
static int32_t mend_lut(AVFilterContext *ctx, unsigned at, aids_t *aids) {
    int moved = 0;
#if defined(__x86_64__) || defined(_M_X64)
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(ctx->inputs[0]->format);
    for (unsigned i = 0; (desc->flags & AV_PIX_FMT_FLAG_FLOAT) != 0 && i < ctx->graph->nb_filters; i++) {
        const char *name = ctx->graph->filters[i]->filter->name;
        moved |= strcmp(name, "crop") == 0 || strcmp(name, "untile") == 0;
    }
#endif
    if (!moved || has_aid_on(aids, at, 0)) {
        return 0;
    }
    int32_t st = ask_aid(aids, at, 0, "copy");
    return st != 0 ? st
                   : why_says(PION_FFMPEG_E_BAD_GRAPH,
                              "%s crashes in FFmpeg behind `crop` with pictures of floating point: put `format=gbrp16` before it",
                              ctx->filter->name);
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
    return 0;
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

// Puts all aids into a graph, whose own filters are `own`: those that some always need, and what was asked for.
static int32_t put_aids(AVFilterGraph *graph, AVFilterContext *const *own, const aids_t *aids) {
#if defined(PION_FFMPEG_TESTING)
    if (t_leaves_formats) { // what the tests measure by gets nothing, or it would change along with what they look at
        return 0;
    }
#endif
    int32_t st = keep_apart(graph, own, aids->own);
    int rc = 0;
    for (int i = 0; st == 0 && rc >= 0 && i < aids->n; i++) {
        rc = put_beside(graph, own[aids->all[i].at], aids->all[i].input, aids->all[i].chain);
    }
    return st != 0 ? st : rc == AVERROR(E2BIG) ? PION_FFMPEG_E_LIMIT : rc < 0 ? status_of(rc) : 0;
}

// What can be told of a filter only once its graph is made. It is refused, or asks for aids: GRAPH_AGAIN.
static int32_t check_made(AVFilterContext *ctx, unsigned at, aids_t *aids) {
#if defined(PION_FFMPEG_TESTING)
    if (t_leaves_formats) {
        return 0;
    }
#endif
    static const struct {
        const char *name;
        int32_t (*check)(const AVFilterContext *);
        int32_t (*mend)(AVFilterContext *, unsigned at, aids_t *);
    } MADE[] = {
        {"ahistogram", check_loudness, NULL}, {"alphaextract", NULL, mend_grey},    {"avsynctest", check_marks, NULL},
        {"colormatrix", NULL, mend_height},   {"crop", NULL, mend_crop},            {"datascope", check_axis, NULL},
        {"extractplanes", NULL, mend_grey},   {"framepack", check_pack, mend_height}, {"gblur", NULL, mend_blur},
        {"haldclut", NULL, mend_lut},         {"hstack", NULL, mend_stack},         {"kerndeint", NULL, mend_height},
        {"lut3d", NULL, mend_lut},            {"minterpolate", check_motion, NULL}, {"tinterlace", NULL, mend_height},
        {"vectorscope", NULL, mend_turned},   {"vflip", NULL, mend_turned},         {"vstack", NULL, mend_stack},
        {"waveform", check_grey_waves, mend_waveform}, {"xstack", NULL, mend_stack},
    };
    int32_t st = 0;
    for (size_t i = 0; i < COUNT(MADE); i++) {
        if (strcmp(ctx->filter->name, MADE[i].name) == 0) {
            st = MADE[i].check != NULL ? MADE[i].check(ctx) : 0;
            st = st == 0 && MADE[i].mend != NULL ? MADE[i].mend(ctx, at, aids) : st;
        }
    }
    return st;
}
