// Filter graphs that nobody thought of. A part of `pion_ffmpeg_test.c`, included once, behind `pion_ffmpeg_scopes_test.h`.
//
// Each number makes one graph out of the filters below, the same on every machine. It has to open and draw, or to say why not. One
// with a filter of `pion_ffmpeg_scopes.h` has to draw what FFmpeg makes of it by itself, wherever that is right. The numbers from
// 1000001 on are of those filters above all, several branches of them, with the parts of the text in any order: that is where it
// is hardest to have FFmpeg settle the formats as it does by itself.
//
// With PION_FFMPEG_TEST_GRAPHS=1:2000 a test program does nothing but that for 2000 graphs from number 1 on, and prints a line for
// each, in which a number stands for its pictures. Two of them, built of two states of the bridge with the same FFmpeg, show by a
// `diff` of these lines what a change did to graphs where nobody looked.

#if defined(PION_FFMPEG_TESTING) && !defined(_WIN32) && !WITH_TSAN
static const char *const ANY_FILTER[] = {
    "atadenoise", "avgblur=3", "bilateral", "blurdetect", "bwdif", "cas=0.5", "chromakey=green:0.2:0.1", "chromanr",
    "chromashift=cbh=2", "colorbalance=rs=0.3", "colorchannelmixer=.3:.4:.3:0:.3:.4:.3:0:.3:.4:.3", "colorcontrast=rc=0.4",
    "colorhold", "colorize", "colorlevels=rimin=0.1", "convolution", "copy", "crop=iw/2:ih/2", "curves=vintage",
    "datascope=s=160x120", "dblur", "deband", "drawbox=2:2:10:10:red@0.5", "drawgrid=w=8:h=8:c=white@0.4", "edgedetect",
    "entropy", "erosion", "exposure=0.5", "fade=in:0:5", "field", "format=gray", "format=nv12", "format=p010", "format=rgb24",
    "format=rgba64", "format=yuv420p", "format=yuv420p10", "format=yuv420p|yuv444p", "format=yuv422p10|rgba", "format=yuva444p",
    "format=gbrp", "format=gbrp10", "fps=12", "fps=50", "hflip", "hue=h=90", "huesaturation=30", "idet", "il=d:d:d", "lagfun",
    "limiter=16:200", "lumakey=0.3:0.1", "lut=y=negval", "lut1d", "lutyuv=u=128", "median", "monochrome", "negate",
    "nlmeans=r=3:p=3", "normalize", "null", "oscilloscope", "pad=iw+10:ih+6:4:2", "palettegen", "pixelize=4:4",
    "premultiply=inplace=1", "prewitt", "readeia608", "removegrain=3", "rgbashift=rh=2", "rotate=0.3", "scale=33:27",
    "scale=40:30", "scale=iw*2:ih", "scale=iw:ih*3/2:flags=neighbor", "scale=out_color_matrix=bt709", "scale=out_range=full",
    "select=not(mod(n\\,2))", "selectivecolor=reds=0.2 0.1 0 0", "separatefields", "setparams=range=full",
    "setparams=range=limited", "setpts=PTS*2", "setsar=2", "showpalette", "shuffleplanes=0:2:1:3", "signalstats", "siti",
    "sobel", "swapuv", "thumbnail=2", "tile=2x1", "tpad=stop=1", "transpose=1", "transpose=cclock_flip", "trim=start_frame=1",
    "unsharp", "vibrance=0.6", "vignette", "yadif", "zoompan=z=1.2:d=1:s=40x30",
};
static const char *const SCOPE_FILTER[] = {
    "extractplanes=y", "extractplanes=r", "histogram", "thistogram", "vectorscope", "vectorscope=m=color3", "waveform",
    "waveform=m=0:c=7", "waveform=filter=flat", "waveform=filter=acolor:d=stack:c=7", "waveform=g=green",
    "histogram=d=overlay:c=15", "thistogram=c=15",
};
// What half of the graphs begin with. Of RGBA, which they are given, FFmpeg by itself makes nothing right with most scopes.
static const char *const FIRST_FORMAT[] = {"gbrp", "gray", "yuv420p", "yuv420p10", "yuv444p", "yuva420p"};
static const char *const JOINING_FILTER[] = {
    "alphamerge", "blend=all_mode=average", "blend=all_mode=screen:all_opacity=0.5", "concat", "displace", "hstack", "identity",
    "interleave", "lut2=x=(x+y)/2", "midequalizer", "mix=2", "multiply", "overlay=1:1:format=rgb", "overlay=2:2:format=auto",
    "overlay=3:5", "overlay=x=4:y=2:format=yuv444", "overlay=x=n*2:y=0:format=yuv422", "psnr", "ssim", "streamselect=map=1",
    "vstack", "xfade=duration=0.08:offset=0", "xstack=grid=2x1",
};

static uint32_t g_dice;
static uint32_t dice(uint32_t sides) {
    g_dice ^= g_dice << 13;
    g_dice ^= g_dice >> 17;
    g_dice ^= g_dice << 5;
    return (g_dice >> 3) % sides;
}
#define ANY_OF(list) (list)[dice((uint32_t)FF_ARRAY_ELEMS(list))]

static void add_random(char *text, size_t cap, int least, int most) {
    int n = least + (int)dice((uint32_t)(most - least + 1));
    for (int i = 0; i < n; i++) {
        av_strlcatf(text, cap, "%s%s", i > 0 ? "," : "", dice(4) == 0 ? ANY_OF(SCOPE_FILTER) : ANY_OF(ANY_FILTER));
    }
    av_strlcat(text, n == 0 ? "null" : "", cap);
}

// Up to `most` filters one behind the other: scopes, and between them such as hand on any format.
static void add_scopes(char *text, size_t cap, int most) {
    static const char *const HANDS_ON[] = {"hflip", "null", "negate", "drawbox=2:2:10:10:red@0.5", "copy", "transpose", "scale"};
    static const char *const SCOPE[] = {
        "histogram", "thistogram", "vectorscope", "waveform", "waveform=m=0", "waveform=filter=color", "waveform=filter=flat",
        "extractplanes=y", "histogram", "thistogram", "vectorscope", "waveform", "waveform=m=0", "waveform=filter=color",
        "waveform=filter=flat", "extractplanes=y", "extractplanes=r", "alphaextract",
    };
    int n = (int)dice((uint32_t)most + 1);
    if (dice(3) == 0) {
        av_strlcatf(text, cap, "format=%s,", ANY_OF(FIRST_FORMAT));
    }
    for (int i = 0; i < n; i++) {
        av_strlcatf(text, cap, "%s,", dice(3) != 0 ? ANY_OF(SCOPE) : ANY_OF(HANDS_ON));
    }
    av_strlcat(text, "crop=48:48:0:0", cap);
}

// Two or three branches that meet again, of scopes one behind the other, and the parts of the text in any order.
static void random_scopes(char *text, size_t cap) {
    static const char *const JOINS[] = {"hstack", "vstack", "xstack=grid=2x1", "hstack"};
    static const char *const LAST[] = {"", ",scale=64:64", ",format=yuv444p|gbrp", ",extractplanes=y", ",histogram", ",waveform"};
    char parts[6][512] = {{0}};
    int n = 0;
    const int branches = 2 + (int)dice(2);
    av_strlcat(parts[n], "[in]", sizeof(parts[0]));
    if (dice(2) == 0) {
        av_strlcatf(parts[n], sizeof(parts[0]), "format=%s,", ANY_OF(FIRST_FORMAT));
    }
    av_strlcatf(parts[n], sizeof(parts[0]), "%ssplit=%d", dice(3) == 0 ? "hflip," : "", branches);
    for (int i = 0; i < branches; i++) {
        av_strlcatf(parts[0], sizeof(parts[0]), "[s%d]", i);
        n++;
        snprintf(parts[n], sizeof(parts[0]), "[s%d]", i);
        add_scopes(parts[n], sizeof(parts[0]), 4);
        av_strlcatf(parts[n], sizeof(parts[0]), "[t%d]", i);
    }
    n++;
    snprintf(parts[n], sizeof(parts[0]), "[t0][t1]%s", ANY_OF(JOINS));
    if (branches == 3) {
        av_strlcatf(parts[n], sizeof(parts[0]), ",crop=48:48:0:0[u]");
        n++;
        av_strlcat(parts[n], dice(2) == 0 ? "[u][t2]" : "[t2][u]", sizeof(parts[0]));
        av_strlcat(parts[n], ANY_OF(JOINS), sizeof(parts[0]));
    }
    av_strlcat(parts[n], ANY_OF(LAST), sizeof(parts[0]));
    n++;
    const int in_order = dice(2) == 0;
    for (int left = n; left > 0; left--) {
        const int k = in_order ? 0 : (int)dice((uint32_t)left);
        av_strlcatf(text, cap, "%s%s", left < n ? ";" : "", parts[k]);
        memmove(parts[k], parts[k + 1], (size_t)(left - 1 - k) * sizeof(parts[0]));
    }
}

// Graph `number`, and the size of its pictures. Those behind OF_SCOPES are of nothing but scopes.
enum { OF_SCOPES = 1000000 };
static void random_graph(uint32_t number, char *text, size_t cap, int *w, int *h) {
    g_dice = number * 2654435761u + 77;
    dice(1);
    *w = 32 + 2 * (int)dice(20);
    *h = 32 + 2 * (int)dice(12);
    text[0] = 0;
    if (number > OF_SCOPES) {
        *w = 64;
        *h = 48;
        random_scopes(text, cap);
        return;
    }
    if (dice(2) == 0) {
        av_strlcatf(text, cap, "format=%s,", ANY_OF(FIRST_FORMAT));
    }
    if (dice(3) == 0) {
        add_random(text, cap, 1, 4);
        return;
    }
    add_random(text, cap, 0, 2);
    av_strlcat(text, ",split[a][b];[a]", cap);
    add_random(text, cap, 0, 2);
    av_strlcat(text, "[c];[b]", cap);
    add_random(text, cap, 0, 2);
    av_strlcatf(text, cap, "[d];[c][d]%s", ANY_OF(JOINING_FILTER));
    if (dice(2) == 0) {
        av_strlcat(text, ",", cap);
        add_random(text, cap, 1, 2);
    }
}

typedef struct {
    int over;        // 0: it ended the process, TOO_LONG
    int64_t said;    // 1: it drew; else what it failed with
    int same;        // it draws the same pictures again, which some filters do not
    int is_right;    // `is_one_kind` for all scopes in it
    uint64_t formats; // of all links
    uint64_t pixels;
    char why[300];
} random_t;

static void run_random(uint32_t number, random_t *to) {
    enum { PICTURES = 3 };
    char text[2048];
    int w, h;
    random_graph(number, text, sizeof(text), &w, &h);
    random_t it = {.same = 1, .is_right = 1};
    const int turns = has_all(PLAIN) ? 2 : 1;
    for (int turn = 0; turn < turns; turn++) {
#if defined(__GLIBC__)
        mallopt(M_PERTURB, turn == 0 ? 0x5a : 0x3c);
#endif
        int64_t f = yuv_graph(text, w, h, 0, 0), info[9] = {0}, n = 0;
        if (f <= 0) {
            it.said = f;
            pion_ffmpeg_strerror((int32_t)f, it.why, sizeof(it.why));
            break;
        }
        enum AVPixelFormat gets, gives;
        const char *scope;
        for (int i = 0; (scope = pion_ffmpeg_test_scope(f, i, &gets, &gives)) != NULL; i++) {
            it.is_right &= is_one_kind(scope, gets, gives);
        }
        it.formats = pion_ffmpeg_test_formats(f);
        uint64_t pixels = 1;
        for (int i = 0; i <= PICTURES && n >= 0; i++) {
            if (i < PICTURES) {
                uint8_t *rgba = yuv_picture(w, h, 1 + 3 * i);
                n = pion_ffmpeg_filter_video(f, 0, rgba, (int64_t)w * h * 4, w, h, PION_FFMPEG_UNKNOWN);
                free(rgba);
            } else {
                n = pion_ffmpeg_filter_end(f, 0);
            }
            uint8_t *out = NULL;
            for (int k = 0; n >= 0 && k < 24 && (n = pion_ffmpeg_filter_next(f, &out, info)) > 0; k++) {
                pixels = scope_sum(pixels * 31 + (uint64_t)info[1], out, n);
                pion_ffmpeg_free(out);
                out = NULL;
            }
        }
        if (n < 0) {
            pion_ffmpeg_strerror((int32_t)n, it.why, sizeof(it.why));
        }
        EQ(pion_ffmpeg_filter_close(f), 0);
        it.same = turn == 0 || (it.pixels == pixels && it.said == (n < 0 ? n : 1));
        it.pixels = pixels;
        it.said = n < 0 ? n : 1;
    }
#if defined(__GLIBC__)
    mallopt(M_PERTURB, 0);
#endif
    it.over = 1;
    *to = it;
}

static void one_random(int i, const void *of, void *to) { run_random(*(const uint32_t *)of + (uint32_t)i, to); }

// The same as FFmpeg settles the formats by itself. A graph without a scope is left out, since for that we do nothing else.
static void one_by_ffmpeg(int i, const void *of, void *to) {
    char text[2048];
    int w, h;
    random_graph(*(const uint32_t *)of + (uint32_t)i, text, sizeof(text), &w, &h);
    int scopes = 0;
    for (size_t k = 0; k < FF_ARRAY_ELEMS(SIX); k++) {
        scopes += strstr(text, SIX[k]) != NULL;
    }
    if (scopes == 0) {
        ((random_t *)to)->over = 1;
        return;
    }
    pion_ffmpeg_test_leave_formats(1);
    one_random(i, of, to);
}

static random_t *see_random(uint32_t first, int n, int by_ffmpeg) {
    return in_another(by_ffmpeg ? one_by_ffmpeg : one_random, &first, n, sizeof(random_t));
}

// Whether FFmpeg by itself draws it right, and we do not draw the same, or have another format somewhere on the way.
static int is_unlike(const random_t *ours, const random_t *theirs) {
    return theirs->said == 1 && theirs->is_right && theirs->same && ours->same &&
           (ours->said != 1 || ours->pixels != theirs->pixels || ours->formats != theirs->formats);
}

static void show_random(const char *which) {
    unsigned first = 1;
    int n = 0, compared = 0;
    CHECK(sscanf(which, "%u:%d", &first, &n) == 2 && n > 0);
    for (int from = 0; from < n; from += 100) {
        const int some = FFMIN(100, n - from);
        random_t *all = see_random(first + (uint32_t)from, some, 0), *theirs = see_random(first + (uint32_t)from, some, 1);
        for (int i = 0; i < some; i++) {
            char text[2048];
            int w, h;
            random_graph(first + (uint32_t)(from + i), text, sizeof(text), &w, &h);
            printf("%u %dx%d ", first + (unsigned)(from + i), w, h);
            if (!all[i].over) {
                printf("ended the process");
            } else if (all[i].over == TOO_LONG) {
                printf("takes more than a minute");
            } else if (all[i].said != 1) {
                printf("%lld", (long long)all[i].said);
            } else if (!all[i].same) {
                printf("differs from run to run");
            } else {
                printf("%016llx", (unsigned long long)all[i].pixels);
            }
            const int unlike = is_unlike(&all[i], &theirs[i]);
            printf(" %s %s%s\n", text, all[i].why, unlike ? " (FFmpeg by itself draws something else)" : "");
            compared += theirs[i].said == 1 && theirs[i].is_right && theirs[i].same;
        }
        drop_another(all, some, sizeof(*all));
        drop_another(theirs, some, sizeof(*theirs));
    }
    printf("%d of these %d have a scope and were held against what FFmpeg draws by itself\n", compared, n);
}

// How many of `n` graphs draw, how many say why not, and how many were held against what FFmpeg draws.
static void hold_random(uint32_t first, int n, int counts[3]) {
    const int check_theirs = has_all(PLAIN);
    random_t *all = see_random(first, n, 0), *theirs = check_theirs ? see_random(first, n, 1) : NULL;
    for (int i = 0; i < n; i++) {
        const random_t *a = &all[i];
        const int unlike = theirs != NULL && is_unlike(a, &theirs[i]);
        if (!a->over || (a->said != 1 && a->why[0] == 0) || (a->said == 1 && !a->is_right) || unlike) {
            char text[2048];
            int w, h;
            random_graph(first + (uint32_t)i, text, sizeof(text), &w, &h);
            fprintf(stderr, "random graph %u, %dx%d: %s: %s\n", first + (unsigned)i, w, h, text,
                    !a->over                ? "ended the process"
                    : a->over == TOO_LONG ? "takes more than a minute"
                    : unlike                ? "FFmpeg by itself draws something else"
                    : a->said == 1          ? "a scope gives another kind of picture than it gets"
                                            : "says no and not why");
            exit(1);
        }
        counts[0] += a->said == 1;
        counts[1] += a->said != 1;
        counts[2] += theirs != NULL && theirs[i].said == 1 && theirs[i].is_right && theirs[i].same;
    }
    drop_another(all, n, sizeof(*all));
    if (theirs != NULL) {
        drop_another(theirs, n, sizeof(*theirs));
    }
}

static void test_random_graphs(void) {
    const int all = has_all(PLAIN);
    int counts[3] = {0};
    hold_random(1, all ? 150 : 30, counts);
    hold_random(OF_SCOPES + 1, all ? 100 : 20, counts);
    printf("ok random graphs: %d drawn, %d refused, %d with a scope as FFmpeg draws them\n", counts[0], counts[1], counts[2]);
}
#endif
