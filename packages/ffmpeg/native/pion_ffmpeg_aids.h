// Filters that the package puts beside those of a graph, a part of `pion_ffmpeg.c`.
//
// Much that goes wrong inside a filter of FFmpeg's goes right when its pictures lie in another way, are larger or have another
// format, and FFmpeg has filters that make them so (`pion_ffmpeg_faults.h` says when). Whether one is needed mostly depends on
// the size and the format of the pictures. FFmpeg settles those only when it makes the whole graph ready, and then nothing can be
// put into it any more. So whatever turns out to need such aids asks for them, and the graph is made once more from its text.

enum {
    GRAPH_AGAIN = 1, // in the place of a status: make the graph anew
    AID_BEHIND = -1, // aids for what a filter gives, not for one of its inputs
    AID_TURNED = -2, // the one that sets that right, where it lies upside down: it may lie there beside those of the filter itself
};

typedef struct {
    unsigned at;     // the filter that asked: its place in the graph's text, the same each time
    int input;       // they go before this input of it, or behind its first output: AID_BEHIND, AID_TURNED
    char chain[256]; // as in the text of a graph, "name=options,name=options"
} aid_t;

typedef struct {
    aid_t *all;
    int n;
    unsigned own; // so many filters are the graph's own, and lie before all others in it
} aids_t;

#if defined(PION_FFMPEG_TESTING)
static _Thread_local char t_lacking[32]; // the name of a filter that this FFmpeg seems not to have, for tests
void pion_ffmpeg_test_lack_filter(const char *name) { snprintf(t_lacking, sizeof(t_lacking), "%s", name); }
#define LACKS(name) (strcmp(t_lacking, name) == 0)

// How many filters of that name a graph has.
int pion_ffmpeg_test_count_filter(int64_t h, const char *name) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    int n = 0;
    for (unsigned i = 0; s != NULL && i < ((const filter_t *)s->obj)->graph->nb_filters; i++) {
        n += strcmp(((const filter_t *)s->obj)->graph->filters[i]->filter->name, name) == 0;
    }
    if (s != NULL) {
        release(s);
    }
    return n;
}
#else
#define LACKS(name) 0
#endif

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

// Puts the filters of `chain` on the way of `link`, and into the list of the graph from `place` on. Without a graph it only looks
// whether this FFmpeg has them all.
static int put_chain(AVFilterGraph *graph, AVFilterLink *link, const char *chain, unsigned place) {
    int rc = 0;
    while (rc >= 0 && *chain != 0) {
        char one[sizeof(((aid_t *)0)->chain)];
        int n = (int)strcspn(chain, ",");
        snprintf(one, sizeof(one), "%.*s", n, chain);
        char *options = strchr(one, '=');
        if (options != NULL) {
            *options++ = 0;
        }
        if (LACKS(one) || avfilter_get_by_name(one) == NULL) {
            return AVERROR_FILTER_NOT_FOUND;
        }
        if (graph != NULL) {
            rc = put_into(graph, link, place, one, options);
            link = rc < 0 ? link : graph->filters[place++]->outputs[0];
        }
        chain += n + (chain[n] == ',');
    }
    return rc;
}

// Puts `chain` before that input of a filter, or behind its first output. FFmpeg settles the formats of a graph in the order of its
// list, filter by filter, and where two do not agree a `scale` goes between them. So these take the places there that they would
// have if they stood in the text: else that `scale` comes to lie elsewhere, and a filter works on RGBA that did so on YUV before.
static int put_beside(AVFilterGraph *graph, const AVFilterContext *ctx, int input, const char *chain) {
    const unsigned place = place_of(graph->filters, graph->nb_filters, ctx);
    return put_chain(graph, input < 0 ? ctx->outputs[0] : ctx->inputs[input], chain, place + (input < 0));
}

static int has_aid_on(const aids_t *aids, unsigned at, int input) {
    int has = 0;
    for (int i = 0; i < aids->n; i++) {
        has |= aids->all[i].at == at && aids->all[i].input == input;
    }
    return has;
}

// Asks for the filters of `chain`. 0 when that is no way out, since this FFmpeg lacks one of them or since some lie there already.
static int32_t ask_aid(aids_t *aids, unsigned at, int input, const char *chain) {
    for (int i = 0; i < aids->n; i++) {
        if (aids->all[i].at == at && aids->all[i].input == input) {
            return 0;
        }
    }
    if (strlen(chain) >= sizeof(aids->all[0].chain) || put_chain(NULL, NULL, chain, 0) < 0) {
        return 0;
    }
    aid_t *all = av_realloc_array(aids->all, (size_t)aids->n + 1, sizeof(*all));
    if (all == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    aids->all = all;
    aid_t *one = &all[aids->n++];
    one->at = at;
    one->input = input;
    snprintf(one->chain, sizeof(one->chain), "%s", chain);
    return GRAPH_AGAIN;
}
