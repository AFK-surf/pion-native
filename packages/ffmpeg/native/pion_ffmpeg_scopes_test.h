// Tests of `pion_ffmpeg_scopes.h`. A part of `pion_ffmpeg_test.c`, included once, behind those of `pion_ffmpeg_yuv.h`.

#if defined(PION_FFMPEG_TESTING)
#if !WITH_TSAN
int pion_ffmpeg_test_given_up(void);
void pion_ffmpeg_test_leave_formats(int yes);
const char *pion_ffmpeg_test_scope(int64_t h, int i, enum AVPixelFormat *gets, enum AVPixelFormat *gives);
int pion_ffmpeg_test_conversions(int64_t h);
uint64_t pion_ffmpeg_test_formats(int64_t h);

typedef char graph_text_t[256]; // empty: none

static const char *const SIX[] = {"alphaextract", "extractplanes", "histogram", "thistogram", "vectorscope", "waveform"};

// What became of a graph.
typedef struct {
    int over;
    int64_t said;    // 1: it opened and gave a picture; 0: it ended the process; else the status
    int scopes;
    enum AVPixelFormat gets, gives; // the formats of the last one
    int is_right;    // `is_one_kind` for all of them
    int conversions;
    uint64_t formats; // of all links, as a number
    uint64_t pixels;  // of the picture, as a number
    char why[400];
} scoped_t;

// Whether what a scope gets and what it gives are of the same kind: as deep, and both of RGB or not. `extractplanes` and
// `alphaextract` give nothing but grey, and only `waveform` gives that of grey pictures: into others it draws them on a ground that
// is not quite black.
static int is_one_kind(const char *scope, enum AVPixelFormat gets, enum AVPixelFormat gives) {
    const AVPixFmtDescriptor *a = av_pix_fmt_desc_get(gets), *b = av_pix_fmt_desc_get(gives);
    const int plane = strstr(scope, "extract") != NULL, waves = strcmp(scope, "waveform") == 0;
    return a->comp[0].depth == b->comp[0].depth && (plane || ((a->flags ^ b->flags) & AV_PIX_FMT_FLAG_RGB) == 0) &&
           (!waves || (a->nb_components == 1) == (b->nb_components == 1));
}

// A number for a picture.
TEST_FAST static uint64_t scope_sum(uint64_t so_far, const uint8_t *rgba, int64_t n) {
    for (int64_t i = 0; i < n; i += 4) {
        uint32_t pixel;
        memcpy(&pixel, rgba + i, 4);
        so_far = (so_far ^ pixel) * 1099511628211u;
    }
    return so_far;
}

// A picture made of small ones, since `pixscope` takes nothing below 640x480.
static uint8_t *scope_picture(int w, int h) {
    static uint8_t base[W * H * 4];
    static int ready = 0;
    if (!ready) {
        uint8_t *tmp = yuv_picture(W, H, 1);
        memcpy(base, tmp, sizeof(base));
        free(tmp);
        ready = 1;
    }
    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4);
    CHECK(rgba != NULL);
    if (w <= W && h <= H) {
        for (int y = 0; y < h; y++) {
            memcpy(rgba + (size_t)y * (size_t)w * 4, base + (size_t)y * W * 4, (size_t)w * 4);
        }
    } else {
        for (int i = 0; i < h * w / W; i++) {
            memcpy(rgba + (size_t)i * W * 4, base + (size_t)(i / (w / W) % H) * W * 4, W * 4);
        }
    }
    return rgba;
}

// Opens a graph and has it draw one picture, of which FFmpeg makes the RGBA. One that begins with a source gets none.
static void see_scope_wh(const char *text, int bw, int bh, scoped_t *to) {
    static const int64_t NOTHING[] = {0, 1, 0, 0};
    const int large = strstr(text, "pixscope") != NULL, w = large ? 640 : bw, h = large ? 480 : bh;
    const int own = strstr(text, "color=") == text || strstr(text, "gradients") == text;
    scoped_t it = {.is_right = 1};
    pion_ffmpeg_test_end_in_rgba(1);
    int64_t f = own ? pion_ffmpeg_filter_open(text, (int64_t)strlen(text) + 1, NOTHING) : yuv_graph(text, w, h, 0, 1), info[9];
    pion_ffmpeg_test_end_in_rgba(0);
    if (f <= 0) {
        it.said = f;
        pion_ffmpeg_strerror((int32_t)f, it.why, sizeof(it.why));
        *to = it;
        return;
    }
    for (const char *scope; (scope = pion_ffmpeg_test_scope(f, it.scopes, &it.gets, &it.gives)) != NULL; it.scopes++) {
        it.is_right &= is_one_kind(scope, it.gets, it.gives);
    }
    it.conversions = pion_ffmpeg_test_conversions(f);
    it.formats = pion_ffmpeg_test_formats(f);
    uint8_t *rgba = own ? NULL : scope_picture(w, h), *out = NULL;
    if (!own) {
        EQ(pion_ffmpeg_filter_video(f, 0, rgba, (int64_t)w * h * 4, w, h, PION_FFMPEG_UNKNOWN), 1);
        EQ(pion_ffmpeg_filter_end(f, 0), 0);
    }
    int64_t n = pion_ffmpeg_filter_next(f, &out, info);
    CHECK(n > 0);
    it.pixels = scope_sum(1, out, n);
    pion_ffmpeg_free(out);
    free(rgba);
    EQ(pion_ffmpeg_filter_close(f), 0);
    it.said = 1;
    *to = it;
}

static void see_scope(const char *text, scoped_t *to) { see_scope_wh(text, W, H, to); }

#if !defined(_WIN32) // which has no `fork`
static void leave_quietly(int why) { _exit(10 + why % 10); }

enum { TOO_LONG = 2 };

// Calls `one` for each of `n` in a process of its own, since FFmpeg may end that, and then another one for those behind. What they
// find goes into `n` things of `size` bytes, which begin with an int: 0 where that ended the process, TOO_LONG after a minute.
static void *in_another(void (*one)(int i, const void *of, void *to), const void *of, int n, size_t size) {
    uint8_t *all = mmap(NULL, (size_t)n * size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(all != MAP_FAILED);
#define OVER(i) (*(volatile int *)(void *)(all + (size_t)(i) * size))
    for (int i = 0; i < n;) {
        fflush(NULL);
        pid_t child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            signal(SIGSEGV, leave_quietly); // no report of it on a Mac, and no core
            signal(SIGBUS, leave_quietly);
            signal(SIGABRT, leave_quietly);
            CHECK(dup2(open("/dev/null", O_WRONLY), 2) == 2);
            for (; i < n; i++) {
                alarm(60);
                one(i, of, all + (size_t)i * size);
            }
            _exit(0);
        }
        int how = 0;
        EQ(waitpid(child, &how, 0), child);
        while (i < n && OVER(i)) {
            i++;
        }
        if (i < n) { // that one ended it
            OVER(i++) = WIFSIGNALED(how) && WTERMSIG(how) == SIGALRM ? TOO_LONG : 0;
        }
    }
#undef OVER
    return all;
}

static void drop_another(void *all, int n, size_t size) { EQ(munmap(all, (size_t)n * size), 0); }

typedef struct {
    const graph_text_t *texts;
    int w, h;
} theirs_arg_t;

static void one_of_theirs(int i, const void *of, void *to) {
    const theirs_arg_t *arg = of;
    const char *text = arg->texts[i];
    pion_ffmpeg_test_leave_formats(1);
    if (text[0] != 0) {
        see_scope_wh(text, arg->w, arg->h, to);
    }
    ((scoped_t *)to)->over = 1;
}
#endif

// The same where FFmpeg settles the formats by itself, as in the `ffmpeg` command.
static scoped_t *see_theirs_wh(const graph_text_t *texts, int n, int w, int h) {
#if defined(_WIN32)
    (void)texts, (void)n, (void)w, (void)h;
    return NULL;
#else
    if (!has_all(PLAIN)) {
        return NULL;
    }
    theirs_arg_t arg = {texts, w, h};
    return in_another(one_of_theirs, &arg, n, sizeof(scoped_t));
#endif
}

static void drop_theirs(scoped_t *all, int n) {
#if defined(_WIN32)
    (void)all, (void)n;
#else
    drop_another(all, n, sizeof(*all));
#endif
}

// Where the last scope of a graph begins.
static const char *last_scope(const char *text) {
    const char *at = text;
    for (size_t i = 0; i < FF_ARRAY_ELEMS(SIX); i++) {
        for (const char *p = text; (p = strstr(p, SIX[i])) != NULL; p++) {
            at = p > at && strchr(",;]", p[-1]) != NULL ? p : at;
        }
    }
    return at;
}

// Opens each graph as every program gets it, and holds it against what FFmpeg makes of it by itself: the same picture, with as many
// conversions and the same format on every link, wherever that is right. Else the same as where the format it came to is written
// before the scope. One that does not open says why, and FFmpeg does not draw it right either. How many drew, how many FFmpeg drew
// wrong by itself, at how many it ended the process, and how many of those that it drew wrong do not open.
//
// `given_up`, unless NULL: so many graphs are made of each before the one that counts, and none where FFmpeg by itself is right.
// In 5.1 `waveform` never goes by the first of several formats, so that fewer are given up there.
static void see_scopes_wh(const graph_text_t *texts, const int *given_up, int n, int w, int h, int counts[4]) {
    graph_text_t *told = calloc((size_t)n, sizeof(*told));
    scoped_t *ours = calloc((size_t)n, sizeof(*ours)), *theirs = see_theirs_wh(texts, n, w, h), *spelt = NULL;
    CHECK(told != NULL && ours != NULL);
    int wrong = 0;
    for (int i = 0; i < n; i++) {
        if (texts[i][0] == 0) {
            continue;
        }
        const int before = pion_ffmpeg_test_given_up();
        see_scope_wh(texts[i], w, h, &ours[i]);
        const int made = pion_ffmpeg_test_given_up() - before;
        const scoped_t *a = &ours[i], *b = theirs != NULL ? &theirs[i] : &ours[i];
        const char *scope = last_scope(texts[i]);
        const int alone = strchr(texts[i], ';') == NULL && a->scopes == 1;
        const int theirs_right = b->said == 1 && b->is_right;
        const int is_known = given_up != NULL && LIBAVFILTER_VERSION_MAJOR > 8;
        const int expected = theirs != NULL && theirs_right ? 0 : is_known ? given_up[i] : made;
        const int bad_made = theirs != NULL ? made != expected : (is_known && made != given_up[i] && (made != 0 || ALONE));
        int fails = bad_made || (a->said == 1 ? !a->is_right : theirs_right || strchr(a->why, ':') == NULL);
        if (a->said == 1 && theirs_right) {
            fails |= a->pixels != b->pixels || a->formats != b->formats || a->conversions != b->conversions;
        } else if (a->said == 1 && alone) {
            // Of what a source with formats of many kinds has to offer FFmpeg takes the first, and so it does behind a scope then.
            const int any = strstr(texts[i], "gradients") == texts[i];
            const char *more = a->gets == AV_PIX_FMT_YUV420P ? "|yuv444p" : a->gets == AV_PIX_FMT_GBRP ? "|gbrap" : "";
            snprintf(told[i], sizeof(told[i]), "%.*sformat=%s%s,%s", (int)(scope - texts[i]), texts[i],
                     av_get_pix_fmt_name(a->gets), any ? more : "", scope);
        }
        if (fails) {
            fprintf(stderr,
                    "%s: %lld %s, %s into %s, %d conversions, %d graphs given up, not %d; FFmpeg by itself: %lld %s, %s into %s, "
                    "%d%s\n",
                    texts[i], (long long)a->said, a->why, av_get_pix_fmt_name(a->gets), av_get_pix_fmt_name(a->gives),
                    a->conversions, made, expected, (long long)b->said, b->why, av_get_pix_fmt_name(b->gets),
                    av_get_pix_fmt_name(b->gives), b->conversions,
                    a->pixels != b->pixels     ? ", another picture"
                    : a->formats != b->formats ? ", another format somewhere"
                                               : "");
            wrong++;
        }
        counts[0] += a->said == 1;
        counts[1] += b->said == 1 && !b->is_right;
        counts[2] += b->said == 0;
        counts[3] += a->said != 1 && b->said == 1;
    }
    int has_told = 0;
    for (int i = 0; theirs != NULL && !has_told && i < n; i++) {
        has_told = told[i][0] != 0;
    }
    spelt = has_told ? see_theirs_wh(told, n, w, h) : NULL;
    for (int i = 0; spelt != NULL && i < n; i++) {
        if (told[i][0] != 0 && (spelt[i].said != 1 || spelt[i].pixels != ours[i].pixels)) {
            fprintf(stderr, "%s: not as %s, which FFmpeg answers with %lld %s\n", texts[i], told[i], (long long)spelt[i].said,
                    spelt[i].why);
            wrong++;
        }
    }
    EQ(wrong, 0);
    if (theirs != NULL) {
        drop_theirs(theirs, n);
        drop_theirs(spelt, n);
    }
    free(told);
    free(ours);
}

static void see_scopes(const graph_text_t *texts, const int *given_up, int n, int counts[4]) {
    see_scopes_wh(texts, given_up, n, W, H, counts);
}

// Each scope behind nothing, behind filters that take almost any format, one that takes only YUV, some that take only RGB, and two
// in a row, with pictures of each kind.
static void test_scopes(void) {
    static const char *const SCOPES[] = {
        "alphaextract",    "extractplanes=y",    "extractplanes=r", "histogram",            "thistogram", "vectorscope",
        "vectorscope=x=0", "vectorscope=m=gray", "waveform",        "waveform=filter=flat", "waveform=filter=color",
    };
    static const char *const FRONTS[] = {
        "",          "drawbox,",     "drawgrid,", "negate,",  "curves=vintage,", "fade=in:0:5,",
        "hue=h=90,", "oscilloscope,", "pixscope,", "vflip,",   "datascope=s=160x120,", "colorbalance=rs=0.3,", "drawbox,negate,",
    };
    static const char *const SOURCES[] = {"", "format=yuv420p,", "format=yuv420p10,", "format=gray,"};
    enum { A = FF_ARRAY_ELEMS(SCOPES), B = FF_ARRAY_ELEMS(FRONTS), C = FF_ARRAY_ELEMS(SOURCES), N = A * B * C };
    if (avfilter_get_by_name("waveform") == NULL) {
        printf("skipped: scopes, no such filter\n");
        return;
    }
    graph_text_t *texts = calloc(N, sizeof(*texts));
    CHECK(texts != NULL);
    int counts[4] = {0};
    for (int i = 0; i < N; i++) {
        if (takes(PLAIN, i, 17)) {
            snprintf(texts[i], sizeof(texts[i]), "%s%s%s", SOURCES[i % C], FRONTS[i / C / A], SCOPES[i / C % A]);
        }
    }
    see_scopes_wh(texts, NULL, N, 16, 16, counts);
    free(texts);
    EQ(counts[3], 0);
    printf("ok scopes: %d drawn, of which FFmpeg by itself drew %d wrong and ended the process at %d\n", counts[0], counts[1],
           counts[2]);
}

// Each scope right behind each other one, and behind a filter between them, with pictures of each kind. `tile` takes the formats of
// whoever settles them first, the scope or the end of the graph: so this shows in which of its rounds FFmpeg has the answer.
static void test_scopes_in_a_row(void) {
    static const char *const FIRST[] = {"extractplanes=y", "extractplanes=g", "histogram",           "thistogram",
                                        "vectorscope",     "waveform",        "waveform=filter=flat"};
    static const char *const SECOND[] = {"extractplanes=y", "extractplanes=g", "histogram", "thistogram",
                                         "vectorscope",     "waveform",        "waveform=filter=color"};
    static const char *const SOURCES[] = {
        "",             "null,",        "format=yuv420p,",      "format=yuva420p,",  "format=yuv420p10,",
        "format=gbrp,", "format=gray,", "format=gbrap,negate,", "format=yuv420p10be,", // whose bytes are the other way round
    };
    static const char *const BETWEEN[] = {"", ",hflip"};
    enum { A = FF_ARRAY_ELEMS(SOURCES), B = FF_ARRAY_ELEMS(FIRST), C = FF_ARRAY_ELEMS(SECOND), D = 2, N = A * B * C * D };
    if (avfilter_get_by_name("waveform") == NULL || avfilter_get_by_name("tile") == NULL) {
        printf("skipped: scopes in a row, no such filters\n");
        return;
    }
    graph_text_t *texts = calloc(N, sizeof(*texts));
    CHECK(texts != NULL);
    int counts[4] = {0};
    for (int i = 0; i < N; i++) {
        if (takes(PLAIN, i, 19)) {
            snprintf(texts[i], sizeof(texts[i]), "%s%s%s,%s,tile=2x1", SOURCES[i % A], FIRST[i / A % B], BETWEEN[i / A / B / C],
                     SECOND[i / A / B % C]);
        }
    }
    see_scopes_wh(texts, NULL, N, 16, 16, counts);
    free(texts);
    printf("ok scopes in a row: %d drawn, of which FFmpeg by itself drew %d wrong and ended the process at %d; %d refused, which "
           "it draws wrong\n",
           counts[0], counts[1] - counts[3], counts[2], counts[3]);
}

// `filters` in a chain, the last of them a scope: what is put before that counts towards the most that a graph may have.
static int64_t scope_chain(int filters) {
    static char text[PION_FFMPEG_MAX_FILTERS * 5 + 20];
    size_t n = 0;
    for (int i = 1; i < filters; i++, n += 5) {
        memcpy(text + n, "null,", 5);
    }
    memcpy(text + n, "histogram\0in", 13);
    return pion_ffmpeg_filter_open(text, (int64_t)n + 13, ONE_VIDEO);
}

// Whether anything is printed for whoever wants to see errors while a graph opens. Those of one that is given up are none of his.
static int is_loud(const char *text) {
#if defined(_WIN32)
    (void)text;
    return 0;
#else
    char path[512];
    struct stat st;
    fflush(stderr);
    int before = dup(2), fd = open(at(path, "scopes.log"), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    CHECK(before >= 0 && fd >= 0 && dup2(fd, 2) == 2);
    pion_ffmpeg_set_log_level(AV_LOG_ERROR);
    int64_t f = yuv_graph(text, W, H, 0, 1);
    pion_ffmpeg_set_log_level(-8);
    CHECK(dup2(before, 2) == 2 && close(before) == 0 && fstat(fd, &st) == 0 && close(fd) == 0 && unlink(path) == 0);
    CHECK(f < 0 || pion_ffmpeg_filter_close(f) == 0);
    return st.st_size > 0;
#endif
}

// Several scopes in a graph, beside each other and one behind the other, lists of formats before them, and sources of the graph's
// own. `given_up` is as from 7.0 on: one graph for each time that a `waveform` has gone by a format which then did not come.
// Without a scope there is none.
static void test_scopes_together(void) {
#define FOUR                                                                                                               \
    "split=4[a][b][c][d];[a]waveform[aa];[b][aa]vstack[V];[c]waveform=m=0[cc];"                                            \
    "[d]vectorscope=m=color4[dd];[cc][dd]vstack[W];[V][W]hstack"
#define GRADIENTS "gradients=s=64x48:r=25:seed=1:c0=red:c1=blue" // else its colours are others each time
    static const struct {
        const char *text;
        int given_up;
    } ROWS[] = {
        {"null", 0},
        {"split[a][b];[a]drawbox,negate[c];[b]curves=vintage,format=gray[d];[c][d]overlay,hue=h=30,scale=20:20", 0},
        {"color=red:s=64x48:r=25,format=yuv420p,hflip", 0},
        {"extractplanes=g", 0}, // takes the RGBA that it is given
        {"histogram", 0},
        {"drawbox,histogram", 0},
        {"format=yuv444p,scale=256:256," FOUR, 1},
        {"scale=256:256," FOUR, 1},
        {"split[a][b];[a]waveform[c];[b]scale=64:256[d];[c][d]hstack", 1},
        {"split[a][b];[a]drawbox,waveform[c];[b]negate,vectorscope[d];[c][d]hstack", 2},
        {"waveform,histogram", 1},
        {"drawbox,waveform,negate,histogram", 1},
        {"drawbox,histogram,negate,waveform=filter=flat", 0}, // who takes no RGB goes by YUV, and that was right
        {"format=yuv420p,waveform,drawbox,vectorscope,negate,thistogram", 1},
        {"format=yuv420p,extractplanes=y,waveform", 1},
        {"format=yuv420p10,extractplanes=y,histogram", 1},
        {"split[a][b];[a]waveform,drawbox[c];[b]scale=64:256[d];[c][d]overlay,histogram", 1},
        {"format=yuv444p10|yuv420p,waveform", 1},
        {"format=rgba64|yuv420p,histogram", 0},
        {"format=gray16|rgba,thistogram", 0},
        {"format=rgba64,negate,histogram", 0},
        {"format=nv12,fps=30,extractplanes=y", 0},
        {"format=ayuv64,fps=30,alphaextract", 0},
        {"color=red:s=64x48:r=25,waveform", 1},
        {"color=red:s=64x48:r=25,format=yuv420p,vectorscope", 1},
        {GRADIENTS ",waveform", 0},
        {GRADIENTS ",histogram", 0},
        {GRADIENTS ",drawbox,vectorscope", 0},
        // When a scope answers decides where FFmpeg converts: at once behind filters that give one kind of format, but not behind
        // `premultiply`, whose first one has opacity, nor behind the picture from outside, which stands last in the graph.
        {"edgedetect,histogram,tile=2x1", 1},
        {"format=gray,edgedetect,waveform,tile=2x1", 1},
        {"format=yuv420p,normalize,waveform,transpose", 1},
        {"format=yuv444p,premultiply=inplace=1,waveform=m=0:c=7,transpose=cclock_flip", 1},
        {"format=yuv420p,negate,waveform,tile=2x1", 1},
        {"format=yuv420p,negate,histogram,tile=2x1", 1},
        {"format=yuv420p10,thistogram,extractplanes=y,datascope=s=160x120", 1},
        {"format=yuv444p,waveform,vectorscope,split[a][b];[a]null[c];[c][b]streamselect=map=1", 2},
        {"format=yuv444p,histogram,waveform,tile=2x1", 1},
        {"extractplanes=r,vectorscope=m=color3,split[a][b];[a]null[c];[b]extractplanes=r[d];[c][d]concat", 1},
        {"extractplanes=g,histogram,tile=2x1", 0},
        {"[a]histogram,tile=2x1;format=gray,hflip[a]", 1},
        {"[a]waveform,tile=2x1;format=yuv420p[a]", 1},
        {"format=gray,hflip,waveform=filter=flat,transpose", 1}, // 6.1 converts before it, and has the answer a round later
        // Two branches that settle their format with each other: a scope must not come to know its own earlier than without us.
        {"split[a][b];[a]extractplanes=g[c];[b]format=yuv444p10[d];[c][d]hstack", 1},
        {"split[a][b];[b]format=yuv444p10[d];[a]extractplanes=g[c];[c][d]hstack", 1},
        {"split[a][b];[a]format=rgba,extractplanes=g[c];[b]format=yuv444p10[d];[c][d]hstack", 1},
        {"split[a][b];[a]extractplanes=g[c];[b]drawbox[d];[d][c]hstack", 1},
        {"split[a][b];[a]extractplanes=b[c];[c][b]streamselect=map=1", 1},
        {"split[a][b];[a]extractplanes=r[c];[b]format=gbrp[d];[c][d]blend=all_mode=average", 1},
        {"split[a][b];[a]format=yuv444p,histogram,scale=64:48[c];[b]format=yuva420p[d];[c][d]midequalizer", 1},
        {"split[a][b];[a]format=yuv444p,drawbox,histogram,scale=64:48[c];[b]format=yuva420p[d];[c][d]midequalizer", 1},
        {"format=yuv420p,split[a][b];[a]waveform[c];[b]scale=64:256,format=yuva444p[d];[c][d]hstack", 1},
        {"format=yuv420p,split[a][b];[a]format=yuv420p,waveform[c];[b]scale=64:256,format=yuva444p[d];[c][d]hstack", 1},
        {"format=yuv420p10,split[a][b];[a]waveform[c];[b]scale=64:1024,format=yuva444p[d];[c][d]hstack", 1},
        {"format=yuv420p10,split[a][b];[a]format=yuv422p10,waveform[c];[b]scale=64:1024,format=yuva444p[d];[c][d]hstack", 1},
        {"format=gray,split[a][b];[a]format=gray,waveform[c];[b]scale=64:256,format=yuv420p[d];[c][d]hstack", 1},
        {"null[a];testsrc=s=64x48:r=25,histogram,scale=64:48[b];[a][b]midequalizer", 1},
        {"null[a];[b]histogram,scale=64:48[c];testsrc=s=64x48:r=25[b];[c][a]midequalizer", 1},
        // What one of them gives comes back through the other branch.
        {"histogram,split[a][b];[a]rotate=0.3,waveform=m=0[c];[b]null[d];[c][d]hstack,extractplanes=r", 1},
        {"split[a][b];[a]format=yuva444p,waveform=g=green[c];[b]scale=64:256,format=yuv444p[d];[d][c]hstack", 1},
        // Each has to answer in the same round as without us, also deep in a graph and where the text begins with its end.
        {"split[a][b];[a]format=yuv420p,hflip,histogram,waveform,histogram[c];[b]format=gbrp,hflip,histogram[d];"
         "[c][d]hstack,scale=64:64", 1},
        {"[s0]crop=48:48:0:0[t0];[t0][t1]hstack;[s1]histogram,crop=48:48:0:0[t1];[in]split=2[s0][s1]", 1},
        {"[b]waveform=filter=color,waveform=filter=flat,tile=2x1;format=yuv420p,extractplanes=y[b]", 0},
        {"[a]waveform=filter=flat,crop=48:48:0:0[c];[b]extractplanes=y,crop=48:48:0:0[d];"
         "[in]format=yuv444p10|gray,split[a][b];[c][d]hstack,scale=64:64", 1},
        {"[a]waveform,crop=48:48:0:0[c];[b]histogram,crop=48:48:0:0[d];format=gray,split[a][b];[c][d]hstack,histogram", 2},
        // One that gives what the next one cannot do with has to get something else.
        {"histogram,waveform=filter=flat", 0},
        {"format=gbrap10,histogram,waveform", 1},
        {"format=yuv420p,extractplanes=y,waveform,waveform=filter=flat", 0},
        {"format=yuv420p16,extractplanes=y,extractplanes=y", 1}, // which can do with 16 bits, but `histogram` cannot
        {"format=yuv420p16,extractplanes=y,histogram", 0},
        // Each has to wait for the one before it.
        {"format=rgba64,negate,histogram,negate,vectorscope,negate,histogram", 0},
        // One that goes by a wrong format may be why another one does, or why the graph fails.
        {"format=gbrp,waveform=filter=flat,hflip,waveform,tile=2x1", 1},
        {"waveform,extractplanes=g", 1},
        // `waveform=filter=flat` takes no RGB, but gives it behind a filter that does: FFmpeg must not convert that for the next.
        {"format=gbrp,waveform=filter=flat,waveform,histogram,waveform=filter=flat", 1},
        // The second goes by a wrong format once more, when the first does so no longer.
        {"waveform,format=rgba64,waveform=m=0", 2},
        {"[x]waveform=filter=flat,tile=2x1;null,histogram,extractplanes=g[x]", 0},
        // One that stands before its source in the text, which waits itself.
        {"[x]waveform=filter=flat,hflip,vectorscope=x=0,tile=2x1;null,histogram,hflip[x]", 0},
        {"[x]waveform=filter=flat,tile=2x1;format=gbrp,waveform=filter=flat,hflip,waveform,hflip[x]", 1},
        // `extractplanes` and `alphaextract` give the bytes in the order in which they get them, and nobody else takes both.
        {"format=yuva420p10be,alphaextract,waveform", 1},
        {"format=yuv420p10be,extractplanes=y,extractplanes=y,waveform", 1},
        {"format=yuv420p10be,format=yuv420p10be|yuv420p12be,extractplanes=y", 0},
        {"format=yuv420p10be,format=yuv420p10be|yuv420p10,extractplanes=y", 0},
        {"format=yuva420p10be,format=yuva420p10be|yuva420p16be,alphaextract", 0},
        {"format=gbrap16be|yuva420p9,extractplanes=g", 0},
        {"format=grayf32be|gray10,extractplanes=y", 0},
    };
#undef FOUR
#undef GRADIENTS
    enum { N = FF_ARRAY_ELEMS(ROWS) };
    if (avfilter_get_by_name("waveform") == NULL || avfilter_get_by_name("gradients") == NULL) {
        printf("skipped: scopes together, no such filters\n");
        return;
    }
    graph_text_t *texts = calloc(N, sizeof(*texts));
    CHECK(texts != NULL);
    int given_up[N], counts[4] = {0};
    for (int i = 0; i < N; i++) {
        const char *t = ROWS[i].text;
        int keep = ROWS[i].given_up >= 2 || strstr(t, "waveform=g=green") != NULL || strstr(t, "[x]waveform") != NULL ||
                   strstr(t, "format=gbrp,waveform=filter=flat,hflip,waveform") != NULL ||
                   strstr(t, "extractplanes=g[c];[b]format=yuv444p10") != NULL;
        if (keep || takes(PLAIN, i, 9)) {
            av_strlcpy(texts[i], t, sizeof(texts[i]));
        }
        given_up[i] = ROWS[i].given_up;
    }
    see_scopes(texts, given_up, N, counts);
    if (has_all(PLAIN)) {
        EQ(counts[0], LIBAVFILTER_VERSION_MAJOR < 9 ? N - 2 : N); // `waveform` before 6.1 takes no grey of 10 bits (`check_grey_waves`)
    } else {
        CHECK(counts[0] > 0);
    }
    free(texts);
    static const char *const SPELT[][2] = {
        // One that went by a wrong format, and at once, still answers before the other branch decides for both.
        {"split[a][b];[a]drawbox,waveform[c];[b]scale=64:256,format=gray[d];[c][d]hstack",
         "split[a][b];[a]drawbox,format=gbrp,waveform[c];[b]scale=64:256,format=gray[d];[c][d]hstack"},
        {"format=rgba64,negate,histogram,negate,vectorscope,negate,histogram",
         "format=rgba64,negate,format=gbrap12,histogram,negate,format=gbrap12,vectorscope,negate,format=gbrap12,histogram"},
        // Pictures of sound come in the first format of the filter that draws them, whatever that of the sound is.
        {"[in]nullsink;sine=d=0.1,showcqt=s=64x48,scale,extractplanes=y",
         "[in]nullsink;sine=d=0.1,showcqt=s=64x48,format=yuv420p,scale,extractplanes=y"},
        {"[in]nullsink;sine=d=0.1,showwaves=s=64x48,scale,histogram",
         "[in]nullsink;sine=d=0.1,showwaves=s=64x48,format=rgba,scale,histogram"},
    };
    for (size_t i = LIBAVFILTER_VERSION_MAJOR >= 10 ? 0 : 2; i < FF_ARRAY_ELEMS(SPELT); i++) {
        if (!takes(PLAIN, (int)i, 3)) {
            continue;
        }
        scoped_t a, b;
        see_scope(SPELT[i][0], &a);
        see_scope(SPELT[i][1], &b);
        if (a.said != 1 || b.said != 1 || a.pixels != b.pixels) {
            fprintf(stderr, "%s: not as %s\n", SPELT[i][0], SPELT[i][1]);
            exit(1);
        }
    }
    // What FFmpeg says when it is stopped, or of a graph that is given up, is not heard: in the first round and in later ones,
    // where it cannot settle one, and where `waveform` went by a wrong format. Of a graph that fails for good it is.
    EQ(is_loud("format=yuv420p,negate,waveform"), 0);
    EQ(is_loud("[a]waveform;format=yuv420p,negate[a]"), 0);
    EQ(is_loud("drawbox,histogram"), 0);
    EQ(is_loud("format=yuv420p10,split[a][b];[a]waveform[c];[b]scale=64:1024[d];[c][d]hstack"), 0);
    EQ(is_loud("format=yuv420p16,split[a][b];[a]negate,histogram[c];[b]scale=4096:64[d];[c][d]vstack"), 0);
    EQ(is_loud("format=yuv444p,waveform,extractplanes=a"), 1);
    EQ(is_loud("format=bayer_rggb8,waveform,histogram"), 1); // nothing is converted into that one
    EQ(scope_chain(PION_FFMPEG_MAX_FILTERS), PION_FFMPEG_E_LIMIT);
    EQ(pion_ffmpeg_filter_close(scope_chain(PION_FFMPEG_MAX_FILTERS - 20)), 0);
    printf("ok scopes together: %d drawn, of which FFmpeg by itself drew %d wrong and ended the process at %d\n", counts[0],
           counts[1], counts[2]);
}

// A picture with opacity into a scope, and behind that one without. Where the scope draws into the opacity of what it gives, that
// comes out as if a `format` with opacity stood behind it, and everywhere else as FFmpeg makes it.
static void test_scopes_opacity(void) {
    static const char *const SCOPES[] = {
        "waveform",               "waveform=c=8",           "waveform=c=15:d=overlay",
        "waveform=g=green",       "waveform=f=color",       "waveform=g=orange:m=row:d=parade:c=7",
        "waveform=f=color:c=2",   "waveform=f=acolor:c=7",  "waveform=f=acolor:c=1:d=overlay",
        "waveform=f=flat:c=2",    "waveform=f=flat:c=4",    "waveform=f=aflat:c=1",
        "waveform=f=aflat:c=2",   "waveform=f=chroma:c=4",  "waveform=f=chroma:c=8",
        "waveform=f=xflat:c=2",   "waveform=f=yflat:c=4",   "vectorscope=g=green",
        "histogram=c=15",         "histogram=d=overlay",    "histogram=c=15:d=overlay",
        "thistogram",             "thistogram=c=15",        "thistogram=c=8:d=overlay",
    };
    static const char *const FORMATS[][3] = { // what comes in, what goes out, and what does with opacity
        {"yuva420p", "yuv444p", "yuva444p"},
        {"yuva444p10", "yuv444p10", "yuva444p10"},
        {"gbrap", "gbrp", "gbrap"},
    };
    enum { A = FF_ARRAY_ELEMS(SCOPES), N = A * FF_ARRAY_ELEMS(FORMATS) };
    if (avfilter_get_by_name("waveform") == NULL) {
        printf("skipped: scopes opacity, no such filter\n");
        return;
    }
    graph_text_t *texts = calloc(N, sizeof(*texts)), *told = calloc(N, sizeof(*told));
    CHECK(texts != NULL && told != NULL);
    for (int i = 0; i < N; i++) {
        const char *scope = SCOPES[i % A], *const *f = FORMATS[i / A];
        const int in_rgb = strcmp(f[0], "gbrap") == 0 && (strstr(scope, "flat") != NULL || strstr(scope, "chroma") != NULL);
        if (takes(PLAIN, i, 7) && !in_rgb) { // which these do not take
            snprintf(texts[i], sizeof(texts[i]), "format=%s,%s,format=%s", f[0], scope, f[1]);
            snprintf(told[i], sizeof(told[i]), "format=%s,%s,format=%s,format=%s", f[0], scope, f[2], f[1]);
        }
    }
    scoped_t *theirs = see_theirs_wh(texts, N, W, H), *spelt = see_theirs_wh(told, N, W, H);
    int drawn = 0, ended = 0;
    for (int i = 0; i < N; i++) {
        scoped_t a;
        if (texts[i][0] == 0) {
            continue;
        }
        see_scope(texts[i], &a);
        const scoped_t *b = theirs == NULL ? &a : theirs[i].said == 0 ? &spelt[i] : &theirs[i];
        if (a.said != 1 || !a.is_right || b->said != 1 || a.pixels != b->pixels || a.conversions != b->conversions) {
            fprintf(stderr, "%s: %lld %s, %d conversions; %s: %lld %s, %d%s\n", texts[i], (long long)a.said, a.why, a.conversions,
                    b == &spelt[i] ? told[i] : "FFmpeg by itself", (long long)b->said, b->why, b->conversions,
                    a.pixels != b->pixels ? ", another picture" : "");
            exit(1);
        }
        drawn++;
        ended += b == &spelt[i];
    }
    if (theirs != NULL) {
        drop_theirs(theirs, N);
        drop_theirs(spelt, N);
    }
    free(texts);
    free(told);
    printf("ok scopes opacity: %d drawn, FFmpeg by itself ended the process at %d\n", drawn, ended);
}

// Every format of this FFmpeg into each scope, since a new one may look like those they take and not be one (`yuv444p10msble`):
// the graph opens and draws into a picture of that kind, or says why not.
static void test_scopes_formats(void) {
    static const char *const SCOPES[] = {
        "alphaextract",    "extractplanes=y", "histogram",            "thistogram",            "vectorscope",
        "vectorscope=x=0", "waveform",        "waveform=filter=flat", "waveform=filter=color",
        "extractplanes=y,waveform", "alphaextract,histogram",
    };
    if (avfilter_get_by_name("waveform") == NULL) {
        printf("skipped: scopes formats, no such filter\n");
        return;
    }
    int opened = 0, k = 0;
    pion_ffmpeg_test_end_in_rgba(!has_all(PLAIN));
    for (const AVPixFmtDescriptor *d = av_pix_fmt_desc_next(NULL); d != NULL; d = av_pix_fmt_desc_next(d)) {
        for (size_t i = 0; i < FF_ARRAY_ELEMS(SCOPES); i++) {
            if (!takes(PLAIN, k++, 19)) {
                continue;
            }
            char text[100], why[400] = "";
            enum AVPixelFormat gets = AV_PIX_FMT_NONE, gives = AV_PIX_FMT_NONE;
            snprintf(text, sizeof(text), "format=%s,%s", d->name, SCOPES[i]);
            int64_t f = graph(text, NAMES("in"), ONE_VIDEO);
            if (f <= 0) {
                pion_ffmpeg_strerror((int32_t)f, why, sizeof(why));
            }
            int right = f > 0 ? pion_ffmpeg_test_scope(f, 0, &gets, &gives) != NULL : strchr(why, ':') != NULL;
            for (int n = 0; f > 0 && right && pion_ffmpeg_test_scope(f, n, &gets, &gives) != NULL; n++) {
                right = is_one_kind(pion_ffmpeg_test_scope(f, n, &gets, &gives), gets, gives);
            }
            if (!right) {
                pion_ffmpeg_test_end_in_rgba(0);
                fprintf(stderr, "%s: %lld %s, %s into %s\n", text, (long long)f, why, av_get_pix_fmt_name(gets),
                        av_get_pix_fmt_name(gives));
                exit(1);
            }
            opened += f > 0;
            CHECK(f <= 0 || pion_ffmpeg_filter_close(f) == 0);
        }
    }
    pion_ffmpeg_test_end_in_rgba(0);
    printf("ok scopes formats: %d opened\n", opened);
}
#endif // !WITH_TSAN

// The transcoder makes its graphs in the same way, for pictures as the film has them.
static void test_scopes_films(void) {
    static const struct {
        enum AVPixelFormat film;
        const char *text, *told; // which gives the same
    } ROWS[] = {
        {AV_PIX_FMT_YUV420P, "waveform", "format=yuv420p,waveform"},
        {AV_PIX_FMT_YUV420P, "drawbox,waveform", "drawbox,format=yuv420p,waveform"},
        {AV_PIX_FMT_YUV420P10, "negate,waveform,vflip", "negate,format=yuv420p10,waveform,vflip"},
        {AV_PIX_FMT_YUV420P, "format=rgba,drawbox,waveform", "format=rgba,drawbox,format=gbrap,waveform"},
        {AV_PIX_FMT_GRAY8, "negate,histogram,waveform", "negate,format=gray,histogram,format=yuv444p,waveform"},
        {AV_PIX_FMT_YUVA420P, "waveform=g=green,format=yuv444p", "waveform=g=green,format=yuva444p,format=yuv444p"},
    };
    if (avfilter_get_by_name("waveform") == NULL) {
        printf("skipped: scopes films, no such filter\n");
        return;
    }
    char in[512], out[512];
    for (size_t i = 0; i < FF_ARRAY_ELEMS(ROWS); i++) {
        if (!takes(PLAIN, (int)i, 5)) {
            continue;
        }
        static tc_seen_t made[2];
        tc_make(at(in, "scope.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .pixels = ROWS[i].film, .n = 3});
        for (int k = 0; k < 2; k++) {
            tc_out_t o = {.path = at(out, "scoped.mkv"), .video = "ffv1", .vf = k == 0 ? ROWS[i].text : ROWS[i].told};
            EQ(tc_one(in, 0, 0, o), 0);
            tc_see(out, &made[k]);
            CHECK(unlink(out) == 0);
        }
        if (made[0].n != 3 || made[1].n != 3 || memcmp(made[0].crc, made[1].crc, 3 * sizeof(made[0].crc[0])) != 0) {
            fprintf(stderr, "%s: not as %s\n", ROWS[i].text, ROWS[i].told);
            exit(1);
        }
        CHECK(unlink(in) == 0);
    }
    printf("ok scopes films\n");
}
#endif
