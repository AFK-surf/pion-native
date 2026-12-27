// Filters that go by the format of the one in front of them, a part of `pion_ffmpeg.c`, included before `pion_ffmpeg_yuv.h`.
//
// FFmpeg settles the formats of a graph in rounds. In each it first asks all filters that have not answered yet, in the order of
// the graph's list, what they take and what they give. Then it goes through the links between them, in the same order. Where both
// ends are known, they agree on what they have in common, and where that is nothing, the picture is converted there. The six in
// `GO_BY_OTHERS` look at what the filter in front gives. While that may still be of several kinds, they say what they take, but
// not yet what they give, and want to be asked again. Two things go wrong then:
//
// - Where FFmpeg has to convert for them just then, it needs the half that is missing. From 7.0 on it ends the process, and before
//   that it refuses the graph: `format=rgba,waveform`.
// - `waveform` goes by the first of several formats, and the pictures may come in another one. It then draws red, green and blue
//   into a picture in YUV, whose ground becomes green, or 10 bits into one of 8.
//
// All else has to go as it does without us, since filters settle their formats with each other: where two branches meet in one that
// wants the same of both, like `hstack`, the one whose formats are known first decides for the other, and with it for the whole
// picture. So nothing here works out what FFmpeg is going to do. FFmpeg does it, and is stopped each time it has asked everyone
// (`ask_all`), until each of the six has seen what the one in front of it gives. One that has given half an answer then gets a
// `format` in front of it, with just what it has said that it takes. What FFmpeg has to convert it converts before that. Where it
// has nothing to convert, this changes nothing: each filter sees the same formats in the same round as without it.
//
// Such a filter may still wait for ever, for its `format` offers several kinds. FFmpeg by itself refuses that graph or ends the
// process at it. Here it gets the kind that is nearest to what comes (`narrow`). One that went by a wrong format shows so only when
// the graph is made. That is then made anew, with a `format` that lets through only what is like that which came.
//
// Three of them also draw into the opacity of a picture that has none: see `draws_opacity`.

enum { GRAPH_AGAIN = 1 }; // in the place of a status: make the graph anew

static const char *const GO_BY_OTHERS[] = {"alphaextract", "extractplanes", "histogram", "thistogram", "vectorscope", "waveform"};

// All that one of the six looks at in a format: for two of the same kind it gives the same.
typedef struct {
    int is_rgb, depth, has_colour;
} kind_t;

// What is known of a filter from the times the graph was made before.
typedef struct {
    enum AVPixelFormat *takes; // one of the six: all that it takes, AV_PIX_FMT_NONE at the end
    int n;                     // so many
    int only_like;             // it has to get what is like `gets`
    enum AVPixelFormat gets;
    int needs_opacity;         // a `format` behind it has to ask for `gives`
    enum AVPixelFormat gives;
} settled_one_t;

typedef struct {
    settled_one_t *all; // by the place of the filter in the graph, the same each time that is made. NULL: it has none of the six
    unsigned n;
    int mended; // so many times there were some that went by a wrong format
} settled_t;

// Where one of the six stands in this graph.
typedef struct {
    unsigned place;   // in the graph's list, as long as it is out of that
    uint8_t is_seen;  // it was asked when the filter in front had answered
    uint8_t is_early; // it was asked, and only then that one answered
    uint8_t is_open;  // it has given half an answer, and got a `format` that lets through all that it takes
} stand_t;

#if defined(PION_FFMPEG_TESTING)
static _Thread_local int t_given_up, t_leaves_formats;
int pion_ffmpeg_test_given_up(void) { return t_given_up; }               // so many graphs this thread has made and given up
void pion_ffmpeg_test_leave_formats(int yes) { t_leaves_formats = yes; } // to FFmpeg, as the `ffmpeg` command does
#endif

static void settled_free(settled_t *settled) {
    for (unsigned i = 0; i < settled->n; i++) {
        av_free(settled->all[i].takes);
    }
    av_freep(&settled->all);
    settled->n = 0;
}

// Makes room for `n` filters, 0 where there is none. One more graph from the same text has others behind those (`end_in_yuv`).
static int make_room(settled_t *settled, unsigned n) {
    settled_one_t *all = settled->n < n ? av_realloc_array(settled->all, n, sizeof(*all)) : settled->all;
    if (all != NULL && settled->n < n) {
        memset(all + settled->n, 0, (n - settled->n) * sizeof(*all));
        settled->n = n;
        settled->all = all;
    }
    return all != NULL;
}

static kind_t kind_of(enum AVPixelFormat f) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f);
    return (kind_t){(d->flags & AV_PIX_FMT_FLAG_RGB) != 0, d->comp[0].depth, d->nb_components > 2};
}

static int is_same(kind_t a, kind_t b) { return a.is_rgb == b.is_rgb && a.depth == b.depth && a.has_colour == b.has_colour; }

static int has_opacity(enum AVPixelFormat f) { return (av_pix_fmt_desc_get(f)->flags & AV_PIX_FMT_FLAG_ALPHA) != 0; }

static int is_called(const AVFilterContext *ctx, const char *name) { return strcmp(ctx->filter->name, name) == 0; }

static int goes_by_others(const AVFilterContext *ctx) {
    return is_listed(GO_BY_OTHERS, COUNT(GO_BY_OTHERS), ctx->filter->name);
}

// What one of the six gives for such a kind: planes are grey, and only `waveform` gives grey for grey.
static kind_t given_for(const AVFilterContext *ctx, kind_t kind) {
    if (strstr(ctx->filter->name, "extract") != NULL) {
        return (kind_t){0, kind.depth, 0};
    }
    return (kind_t){kind.is_rgb, kind.depth, kind.has_colour || !is_called(ctx, "waveform")};
}

// Where a filter stands in a list of `n`, or `n`.
static unsigned place_of(AVFilterContext *const *list, unsigned n, const AVFilterContext *ctx) {
    unsigned i = 0;
    while (i < n && list[i] != ctx) {
        i++;
    }
    return i;
}

// Makes a filter at `place` in the graph's list: in that order FFmpeg asks the filters, and goes through the links to them.
static int make_at(AVFilterGraph *graph, unsigned place, const char *name, const char *options, AVFilterContext **to) {
    int rc = avfilter_graph_create_filter(to, avfilter_get_by_name(name), name, options, NULL, graph);
    if (rc >= 0) {
        memmove(graph->filters + place + 1, graph->filters + place, (graph->nb_filters - 1 - place) * sizeof(graph->filters[0]));
        graph->filters[place] = *to;
    }
    return rc;
}

static int put_into(AVFilterGraph *graph, AVFilterLink *link, unsigned place, const char *name, const char *options) {
    AVFilterContext *made = NULL;
    int rc = graph->nb_filters < PION_FFMPEG_MAX_FILTERS ? make_at(graph, place, name, options, &made) : AVERROR(E2BIG);
    return rc < 0 ? rc : avfilter_insert_filter(link, made, 0, 0);
}

// Puts a `format` right before one of the six: with all that it takes, or only what is like `only`. `waveform` goes by the first
// one at once if that is like the first of its own list, which has no opacity. With all of them it has to wait until it is settled
// what comes: so those with opacity are first. With one kind it has not, and may be the one that decides for another branch.
static int put_format(AVFilterGraph *graph, const AVFilterContext *ctx, const settled_one_t *one, const kind_t *only) {
    AVBPrint list;
    char *names = NULL;
    av_bprint_init(&list, 0, AV_BPRINT_SIZE_UNLIMITED);
    for (int last = 0; last < 2; last++) {
        for (int i = 0; i < one->n; i++) {
            const enum AVPixelFormat f = one->takes[i];
            if (has_opacity(f) == (last == (only != NULL)) && (only == NULL || is_same(kind_of(f), *only))) {
                av_bprintf(&list, "%s%s", list.len > 0 ? "|" : "", av_get_pix_fmt_name(f));
            }
        }
    }
    int rc = av_bprint_finalize(&list, &names); // `format` refuses one that is cut off
    if (rc >= 0) {
        rc = put_into(graph, ctx->inputs[0], place_of(graph->filters, graph->nb_filters, ctx), "format", names);
    }
    av_free(names);
    return rc;
}

// Has FFmpeg settle the formats up to one link and no further: from a picture to a `format` that nothing can give, since pictures
// are not converted into those of a phone's decoder. FFmpeg comes to that link by the `place` of this `format` in the list: at the
// beginning it has only asked all filters once more, at the end a whole round is over. What is settled by then stays, and the next
// call goes on from there. A status of FFmpeg's: where it fails before that, at something in the graph itself, it is the graph's.
static int run_to(AVFilterGraph *graph, unsigned place) {
    AVFilterContext *from = NULL, *stop = NULL, *end = NULL;
    int rc = make_at(graph, place, "buffer", "video_size=64x64:pix_fmt=yuv420p:time_base=1/25", &from);
    rc = rc < 0 ? rc : make_at(graph, place, "format", "mediacodec", &stop);
    rc = rc < 0 ? rc : make_at(graph, place, "buffersink", NULL, &end);
    rc = rc < 0 ? rc : avfilter_link(from, 0, stop, 0);
    rc = rc < 0 ? rc : avfilter_link(stop, 0, end, 0);
    if (rc < 0) {
        return rc;
    }
    t_tries = TRIES;
    rc = WHY(avfilter_graph_config(graph, NULL));
    t_tries = 0;
    const int is_there = stop->inputs[0]->src != from; // FFmpeg has put a `scale` there, which does not help
    if (is_there) {
        forget_why();
    } else if (rc != AVERROR(ENOMEM)) {
        avfilter_graph_config(graph, NULL); // fails once more, so that it is heard
    }
    while (end != NULL) { // and what FFmpeg has put between them
        AVFilterContext *before = end->nb_inputs > 0 ? end->inputs[0]->src : NULL;
        const unsigned at = place_of(graph->filters, graph->nb_filters, end);
        memmove(graph->filters + at, graph->filters + at + 1, (graph->nb_filters - 1 - at) * sizeof(graph->filters[0]));
        graph->filters[graph->nb_filters - 1] = end; // else the last one of the list would come into its place
        avfilter_free(end);
        end = before;
    }
    return rc >= 0 ? AVERROR_BUG : is_there && rc != AVERROR(ENOMEM) ? 0 : rc; // that it fails is what this is for
}

// How far FFmpeg is with the formats of a graph. `incfg` is what the filter before a link gives, and `outcfg` what the one behind
// it takes. Each is NULL until that has said so, and both are the same list once the two have agreed. They stand in the header of
// every FFmpeg from 5.1 to 9.1, though among what is not meant for others.
static unsigned come_so_far(const AVFilterGraph *graph) {
    unsigned n = 0;
    for (unsigned i = 0; i < graph->nb_filters; i++) {
        for (unsigned k = 0; k < graph->filters[i]->nb_inputs; k++) {
            const AVFilterLink *link = graph->filters[i]->inputs[k];
            const void *gives = link->incfg.formats, *takes = link->outcfg.formats;
            n += (gives != NULL) + (takes != NULL) + (gives != NULL && gives == takes);
        }
    }
    return n;
}

// Such a list. It begins like this in all these versions, in FFmpeg's `formats.h`.
typedef struct {
    unsigned n;
    const int *all;
} formats_t;

static formats_t read_formats(const AVFilterFormats *from) {
    formats_t list;
    memcpy(&list, from, sizeof(list));
    return list;
}

static int keep_taken(formats_t list, settled_one_t *one) {
    av_freep(&one->takes);
    one->takes = av_malloc_array(list.n, sizeof(*one->takes));
    one->n = one->takes != NULL ? (int)list.n : 0;
    for (int i = 0; i < one->n; i++) {
        one->takes[i] = (enum AVPixelFormat)list.all[i];
    }
    return one->takes != NULL ? 0 : AVERROR(ENOMEM);
}

// Looks at one of the six after FFmpeg has asked everyone.
static int see(AVFilterGraph *graph, const AVFilterContext *ctx, settled_one_t *one, stand_t *stand) {
    const AVFilterLink *in = ctx->inputs[0];
    stand->is_seen = in->outcfg.formats != NULL; // which it says only when it sees something in front of it
    stand->is_early = !stand->is_seen && in->incfg.formats != NULL;
    if (!stand->is_seen || one->only_like) {
        return 0;
    }
    int rc = keep_taken(read_formats(in->outcfg.formats), one);
    if (rc < 0 || ctx->outputs[0]->incfg.formats != NULL) {
        return rc;
    }
    stand->is_open = 1;
    return put_format(graph, ctx, one, NULL);
}

// Has FFmpeg go on from there to the end of the round. It asks everyone once more first, and those that are early must not see yet
// what the filter in front gives: in the graph's list stands a source in their place, which has answered and gets nothing.
static int end_round(AVFilterGraph *graph, AVFilterContext *const *own, unsigned n, stand_t *stands) {
    unsigned source = 0;
    while (own[source]->nb_inputs > 0) { // `check_loops` was here before
        source++;
    }
    for (unsigned i = 0; i < n; i++) {
        if (stands[i].is_early) {
            stands[i].place = place_of(graph->filters, graph->nb_filters, own[i]);
            graph->filters[stands[i].place] = own[source];
        }
    }
    int rc = run_to(graph, graph->nb_filters);
    for (unsigned i = 0; i < n; i++) {
        if (stands[i].is_early) {
            graph->filters[stands[i].place] = own[i];
        }
    }
    return rc;
}

// Has FFmpeg settle the formats round by round, until it has asked each of the six when the filter in front had answered. Whoever
// gives half an answer then gets a `format` with what it takes. `left`: so many wait for one before them that waits itself.
static int ask_all(AVFilterGraph *graph, AVFilterContext *const *own, unsigned n, settled_t *settled, stand_t *stands,
                   unsigned *left) {
    unsigned before = 0;
    int rc = 0;
    do {
        before = come_so_far(graph);
        *left = 0;
        rc = run_to(graph, 0);
        for (unsigned i = 0; rc >= 0 && i < n; i++) {
            if (goes_by_others(own[i]) && !stands[i].is_seen) {
                rc = see(graph, own[i], &settled->all[i], &stands[i]);
                *left += !stands[i].is_seen;
            }
        }
        rc = rc < 0 || *left == 0 ? rc : end_round(graph, own, n, stands);
    } while (rc >= 0 && *left > 0 && come_so_far(graph) > before);
    return rc;
}

static int is_one_kind(formats_t list) {
    int all = 1;
    for (unsigned i = 1; i < list.n; i++) {
        all &= is_same(kind_of((enum AVPixelFormat)list.all[0]), kind_of((enum AVPixelFormat)list.all[i]));
    }
    return all;
}

// Whether a filter makes its pictures of others, not of nothing or of sound.
static int has_pictures(const AVFilterContext *ctx) { return ctx->nb_inputs > 0 && ctx->inputs[0]->type == AVMEDIA_TYPE_VIDEO; }

// Of the formats that are left on a link the one nearest to what comes. FFmpeg goes the same way when it chooses: up to where only
// one kind is left, or to a source, which gives the first of its formats. AV_PIX_FMT_NONE: that is not known yet.
static enum AVPixelFormat nearest(const AVFilterLink *link) {
    const formats_t left = read_formats(link->incfg.formats);
    enum AVPixelFormat best = AV_PIX_FMT_NONE;
    while (has_pictures(link->src) && link->incfg.formats != NULL && !is_one_kind(read_formats(link->incfg.formats))) {
        link = link->src->inputs[0];
    }
    for (unsigned i = 0; link->incfg.formats != NULL && i < left.n; i++) {
        const enum AVPixelFormat comes = (enum AVPixelFormat)read_formats(link->incfg.formats).all[0];
        best = av_find_best_pix_fmt_of_2(best, (enum AVPixelFormat)left.all[i], comes, has_opacity(comes), NULL);
    }
    return best;
}

// Lets only one kind through to each of the six that waits for ever, unless one before it does so too. How many there are, or a
// status of FFmpeg's.
static int narrow(AVFilterGraph *graph, AVFilterContext *const *own, unsigned n, const settled_t *settled, stand_t *stands) {
    int rc = 0, found = 0;
    for (unsigned i = 0; rc >= 0 && i < n; i++) {
        const AVFilterLink *in = stands[i].is_open ? own[i]->inputs[0] : NULL;
        const int waits = in != NULL && in->incfg.formats != NULL && own[i]->outputs[0]->incfg.formats == NULL;
        const enum AVPixelFormat f = waits ? nearest(in) : AV_PIX_FMT_NONE;
        if (f != AV_PIX_FMT_NONE) {
            const kind_t kind = kind_of(f);
            rc = put_format(graph, own[i], &settled->all[i], &kind);
            stands[i].is_open = 0;
            found++;
        }
    }
    return rc < 0 ? rc : found;
}

// Whether one of the six gives what does not fit what it gets: it went by one of several formats, and another one came.
static int is_wrong(const AVFilterContext *ctx) {
    const enum AVPixelFormat gets = (enum AVPixelFormat)ctx->inputs[0]->format, gives = (enum AVPixelFormat)ctx->outputs[0]->format;
    return gets != AV_PIX_FMT_NONE && gives != AV_PIX_FMT_NONE && !is_same(given_for(ctx, kind_of(gets)), kind_of(gives));
}

// Sees to it that such a one gets only what is like what came. Where the one before it is wrong too, something else may come to it
// then: so that one goes first, but no more than twice. GRAPH_AGAIN where there is a new one, also in a graph that failed: that may
// be for this.
static int32_t check_kinds(AVFilterContext *const *own, unsigned n, settled_t *settled) {
    int32_t st = 0;
    for (unsigned i = 0; i < n; i++) {
        const AVFilterContext *from = own[i];
        if (!goes_by_others(from) || settled->all[i].only_like || !is_wrong(from)) {
            continue;
        }
        do {
            from = from->inputs[0]->src;
        } while (from->nb_inputs > 0 && !goes_by_others(from));
        if (goes_by_others(from) && is_wrong(from) && settled->mended < 2) {
            continue;
        }
        settled->all[i].gets = (enum AVPixelFormat)own[i]->inputs[0]->format;
        settled->all[i].only_like = 1;
        st = GRAPH_AGAIN;
    }
    settled->mended += st == GRAPH_AGAIN;
    return st;
}

// Whether `waveform`, `histogram` or `thistogram` draws into the opacity of the picture it gives. Each does where it is told to
// show that of what it gets. `waveform` counts the planes of what it gets: its lines go through all of them, and most of its ways
// to draw take one or two planes behind their own, and go round at the end. When what comes in has opacity and what comes behind
// takes none, there is none to draw into, and that ends the process in every version.
static int draws_opacity(const AVFilterContext *ctx) {
    static const uint8_t MORE[] = {0, 1, 2, 0, 2, 2, 2, 2}; // planes behind its own, for each `filter`; 2 for one that is new
    const char *name = ctx->filter->name;
    const int is_wave = strcmp(name, "waveform") == 0, is_histogram = strcmp(name, "histogram") == 0;
    if (!is_wave && !is_histogram && strcmp(name, "thistogram") != 0) {
        return 0;
    }
    int64_t shown = 0, display = 0, kind = 0, lines = 0;
    av_opt_get_int(ctx->priv, "components", 0, &shown);
    av_opt_get_int(ctx->priv, is_wave ? "display" : "display_mode", 0, &display); // 0 is `overlay`
    av_opt_get_int(ctx->priv, "filter", 0, &kind);                                // 0 is `lowpass`
    av_opt_get_int(ctx->priv, "graticule", 0, &lines);
    const int more = kind >= 0 && kind < (int64_t)COUNT(MORE) ? MORE[kind] : 2;
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get((enum AVPixelFormat)ctx->inputs[0]->format);
    int draws = lines > 0;
    for (int i = 0; i < d->nb_components; i++) {
        int plane = d->comp[i].plane;
        if (is_wave) {
            plane = kind == 0 && display != 0 && (d->flags & AV_PIX_FMT_FLAG_RGB) == 0 ? 0 : plane + more;
        }
        draws |= (shown >> i & 1) != 0 && plane >= 3 && (!is_histogram || display == 0);
    }
    return draws;
}

// Has a `format` with opacity put behind each filter that draws into it and gives a picture without. What is behind then gets that
// picture converted. GRAPH_AGAIN where there is such a filter.
static int32_t keep_opacity(AVFilterContext *const *own, unsigned n, settled_t *settled) {
    int32_t st = 0;
    for (unsigned i = 0; i < n; i++) {
        const AVFilterContext *ctx = own[i];
        settled_one_t *one = &settled->all[i];
        if (!goes_by_others(ctx) || one->needs_opacity || !draws_opacity(ctx) ||
            !has_opacity((enum AVPixelFormat)ctx->inputs[0]->format) || has_opacity((enum AVPixelFormat)ctx->outputs[0]->format)) {
            continue;
        }
        const kind_t kind = kind_of((enum AVPixelFormat)ctx->outputs[0]->format);
        for (int k = 0; k < one->n && !one->needs_opacity; k++) { // what they give is in there too, and has a colour for each pixel
            const enum AVPixelFormat f = one->takes[k];
            one->needs_opacity = has_opacity(f) && av_pix_fmt_desc_get(f)->log2_chroma_w == 0 && is_same(kind_of(f), kind);
            one->gives = f;
        }
        st = one->needs_opacity ? GRAPH_AGAIN : st;
    }
    return st;
}

// Puts the filters that the graph had before all others in its list, in their order: by that place they are known.
static void own_first(AVFilterGraph *graph, AVFilterContext *const *own, unsigned n) {
    unsigned to = graph->nb_filters, left = n;
    for (unsigned i = to; i-- > 0;) {
        if (left > 0 && graph->filters[i] == own[left - 1]) {
            left--;
        } else {
            graph->filters[--to] = graph->filters[i];
        }
    }
    memcpy(graph->filters, own, n * sizeof(own[0]));
}

// Puts beside the six what is known that they need.
static int put_formats(AVFilterGraph *graph, AVFilterContext *const *own, unsigned n, const settled_t *settled) {
    int rc = 0;
    for (unsigned i = 0; rc >= 0 && i < n; i++) {
        const settled_one_t *one = &settled->all[i];
        if (one->only_like) {
            const kind_t kind = kind_of(one->gets);
            rc = put_format(graph, own[i], one, &kind);
        }
        if (rc >= 0 && one->needs_opacity) {
            const unsigned place = place_of(graph->filters, graph->nb_filters, own[i]) + 1;
            rc = put_into(graph, own[i]->outputs[0], place, "format", av_get_pix_fmt_name(one->gives));
        }
    }
    return rc;
}

// FFmpeg's `avfilter_graph_config` for a graph with some of the six. A status of FFmpeg's.
static int config_scopes(AVFilterGraph *graph, AVFilterContext *const *own, unsigned n, settled_t *settled, stand_t *stands) {
    unsigned left = 0;
    int rc = put_formats(graph, own, n, settled), more = rc >= 0;
    while (more > 0) {
        rc = ask_all(graph, own, n, settled, stands, &left);
        more = rc >= 0 && left > 0 ? narrow(graph, own, n, settled, stands) : 0;
        if (rc >= 0 && more == 0) {
            t_tries = TRIES_TO_SETTLE; // that it cannot settle the formats is not over yet
            rc = WHY(avfilter_graph_config(graph, NULL));
            t_tries = 0;
            more = rc == AVERROR(EIO) ? narrow(graph, own, n, settled, stands) : 0;
        }
    }
    return more < 0 ? more : rc;
}

// `avfilter_graph_config` for a graph that `check_loops` has seen. GRAPH_AGAIN: make it anew, `settled` says more now.
static int32_t config_graph(AVFilterGraph *graph, settled_t *settled) {
    const unsigned n = graph->nb_filters;
    int any = 0, rc;
    for (unsigned i = 0; i < n; i++) {
        any |= goes_by_others(graph->filters[i]);
    }
#if defined(PION_FFMPEG_TESTING)
    any &= !t_leaves_formats;
#endif
    AVFilterContext **own = NULL;
    stand_t *stands = NULL;
    int32_t st = 0;
    if (any) {
        own = av_memdup(graph->filters, n * sizeof(own[0]));
        stands = av_calloc(n, sizeof(stands[0]));
        rc = own == NULL || stands == NULL || !make_room(settled, n) ? AVERROR(ENOMEM)
                                                                    : config_scopes(graph, own, n, settled, stands);
    } else {
        rc = WHY(avfilter_graph_config(graph, NULL));
    }
    // `scale` of old versions finds an option it does not know only here.
    st = rc == AVERROR_OPTION_NOT_FOUND ? why_is(PION_FFMPEG_E_FILTER_OPTION)
         : rc == AVERROR(E2BIG)         ? PION_FFMPEG_E_LIMIT
         : rc < 0                       ? status_of(rc)
                                        : 0;
    if (any && own != NULL && stands != NULL && settled->n >= n) {
        const int32_t wrong = check_kinds(own, n, settled);
        st = wrong != 0 ? wrong : st == 0 ? keep_opacity(own, n, settled) : st;
        own_first(graph, own, n);
    }
    av_free(stands);
    av_free(own);
#if defined(PION_FFMPEG_TESTING)
    t_given_up += st == GRAPH_AGAIN;
#endif
    return st;
}

#if defined(PION_FFMPEG_TESTING)
// The name of filter `i` of those of the six that a graph has, what it gets and what it gives. NULL: it has no such.
const char *pion_ffmpeg_test_scope(int64_t h, int i, enum AVPixelFormat *gets, enum AVPixelFormat *gives) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    const filter_t *f = s != NULL ? s->obj : NULL;
    const char *found = NULL;
    for (unsigned k = 0; f != NULL && k < f->described && found == NULL; k++) {
        const AVFilterContext *ctx = f->graph->filters[k];
        if (is_listed(GO_BY_OTHERS, COUNT(GO_BY_OTHERS), ctx->filter->name) && i-- == 0) {
            *gets = (enum AVPixelFormat)ctx->inputs[0]->format;
            *gives = (enum AVPixelFormat)ctx->outputs[0]->format;
            found = ctx->filter->name;
        }
    }
    if (s != NULL) {
        release(s);
    }
    return found;
}

// The formats of all links of the filters that a graph's text has, as a number.
uint64_t pion_ffmpeg_test_formats(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    const filter_t *f = s != NULL ? s->obj : NULL;
    uint64_t sum = 14695981039346656037u;
    for (unsigned k = 0; f != NULL && k < f->described; k++) {
        const AVFilterContext *ctx = f->graph->filters[k];
        for (unsigned i = 0; i < ctx->nb_inputs + ctx->nb_outputs; i++) {
            const AVFilterLink *link = i < ctx->nb_inputs ? ctx->inputs[i] : ctx->outputs[i - ctx->nb_inputs];
            sum = (sum ^ (uint64_t)(link->format + 1)) * 1099511628211u;
        }
    }
    if (s != NULL) {
        release(s);
    }
    return sum;
}

// How many times a picture is converted on its way through a graph, beyond what its text says.
int pion_ffmpeg_test_conversions(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    const filter_t *f = s != NULL ? s->obj : NULL;
    int n = 0;
    for (unsigned k = f != NULL ? f->linked : 0; f != NULL && k < f->graph->nb_filters; k++) {
        n += strcmp(f->graph->filters[k]->filter->name, "scale") == 0;
    }
    if (s != NULL) {
        release(s);
    }
    return n;
}
#endif
