// Changing a filter while its graph runs. A part of `pion_ffmpeg.c`, included once.
//
// FFmpeg lets some thousand options be changed so, and checks few of them again: memory made for the old value is used
// with the new one, an expression that cannot be read leaves none, a size changes and nobody behind is told. With 5.1 to
// 9.1 that ends the process for some forty of them. So here is a list of what may be changed, each looked at in the
// source of those versions and tried at random with an FFmpeg that checks its own memory. Before a new one goes in, do both.
//
// Not in the list, and why: whatever names a file; the size of `scale`, `zscale` and `crop` (the filters behind keep
// theirs); `dynaudnorm`, `deband`, `convolution`, `pseudocolor`, `swaprect`, `yaepblur`, `atadenoise`, `colorcorrect`,
// `rubberband` (go past their memory, or end the process); the angles of `v360` (it adds them to those it has);
// `setpts`, `asetnsamples` (times and amounts of what waits already).

#include <libavutil/eval.h>

// Names as FFmpeg 5.1 or a later one has them; another name of the same option goes too.
#define COMPRESSES "level_in threshold ratio attack release makeup knee mix"
#define GATES "level_in range ratio makeup" // it works the others out only once
#define SOUNDS "frequency width gain mix"
#define KEYS "color similarity blend"
static const struct {
    const char *filter, *options;
} COMMANDS[] = {
    // Sound.
    {"acompressor", COMPRESSES},
    {"acrusher", "level_in level_out bits mix"},
    {"aexciter", "level_in level_out amount drive blend"},
    {"afftdn", "noise_reduction noise_floor"},
    {"agate", GATES},
    {"alimiter", "level_in level_out limit"},
    {"allpass", "frequency width mix"},
    {"amix", "weights"},
    {"asubboost", "dry wet boost decay feedback cutoff slope"},
    {"atempo", "tempo"},
    {"bandpass", "frequency width mix"},
    {"bandreject", "frequency width mix"},
    {"bass", SOUNDS},
    {"crossfeed", "strength range slope level_in level_out"},
    {"crystalizer", "i"},
    {"dialoguenhance", "original enhance voice"},
    {"equalizer", SOUNDS},
    {"extrastereo", "m"},
    {"highpass", "frequency width mix"},
    {"highshelf", SOUNDS},
    {"lowpass", "frequency width mix"},
    {"lowshelf", SOUNDS},
    {"sidechaincompress", COMPRESSES},
    {"sidechaingate", GATES},
    {"stereotools", "level_in level_out balance_in balance_out slev sbal mlev mpan base"},
    {"stereowiden", "feedback crossfeed drymix"},
    {"tiltshelf", SOUNDS},
    {"treble", SOUNDS},
    {"virtualbass", "strength"},
    {"volume", "volume"},
    // Pictures.
    {"backgroundkey", "threshold similarity blend"},
    {"blend", "all_opacity c0_opacity c1_opacity c2_opacity c3_opacity"},
    {"cas", "strength"},
    {"chromahold", KEYS},
    {"chromakey", KEYS},
    {"chromashift", "cbh cbv crh crv"},
    {"colorbalance", "rs gs bs rm gm bm rh gh bh"},
    {"colorchannelmixer", "rr rg rb ra gr gg gb ga br bg bb ba ar ag ab aa"},
    {"colorcontrast", "rc gm by rcw gmw byw pl"},
    {"colorhold", KEYS},
    {"colorize", "hue saturation lightness mix"},
    {"colorkey", KEYS},
    {"colorlevels", "rimin gimin bimin aimin rimax gimax bimax aimax romin gomin bomin aomin romax gomax bomax aomax"},
    {"colortemperature", "temperature mix pl"},
    {"crop", "x y"},
    {"curves", "master red green blue"},
    {"despill", "mix expand red green blue brightness"},
    {"drawbox", "x y width height color thickness"},
    {"drawgrid", "x y width height color thickness"},
    {"drawtext", "text x y alpha fontsize fontcolor boxcolor box bordercolor borderw shadowcolor shadowx shadowy line_spacing"},
    {"eq", "contrast brightness saturation gamma gamma_r gamma_g gamma_b gamma_weight"},
    {"exposure", "exposure black"},
    {"gblur", "sigma sigmaV"},
    {"hsvhold", "hue sat val similarity blend"},
    {"hsvkey", "hue sat val similarity blend"},
    {"hue", "h s H b"},
    {"huesaturation", "hue saturation intensity strength"},
    {"lagfun", "decay"},
    {"lenscorrection", "cx cy k1 k2"},
    {"lumakey", "threshold tolerance softness"},
    {"monochrome", "cb cr size high"},
    {"negate", "negate_alpha"},
    {"overlay", "x y"},
    {"pixelize", "width height"},
    {"rgbashift", "rh rv gh gv bh bv ah av"},
    {"rotate", "angle"},
    {"scroll", "horizontal vertical"},
    {"shear", "shx shy"},
    {"streamselect", "map"},
    {"astreamselect", "map"},
    {"vibrance", "intensity rbal gbal bbal rlum glum blum"},
};

// Whether the option at `offset` of the filter may be changed.
static int may_change(const AVFilterContext *ctx, int offset) {
    for (size_t i = 0; i < COUNT(COMMANDS); i++) {
        if (strcmp(COMMANDS[i].filter, ctx->filter->name) != 0) {
            continue;
        }
        for (const char *p = COMMANDS[i].options; *p != 0; p += strspn(p, " ")) {
            char name[32];
            size_t n = strcspn(p, " ");
            snprintf(name, sizeof(name), "%.*s", (int)n, p);
            const AVOption *o = av_opt_find(ctx->priv, name, NULL, 0, 0);
            if (o != NULL && o->type != AV_OPT_TYPE_CONST && o->offset == offset) {
                return 1;
            }
            p += n;
        }
    }
    return 0;
}

// The filter that `target` names: one of the graph's description, by its own name ("volume"), by the one it got there
// ("music" of "volume@music"), or by both. NULL when there is none, or more than one.
static AVFilterContext *find_target(const filter_t *f, const char *target) {
    AVFilterContext *found = NULL;
    const char *at = strchr(target, '@');
    for (unsigned i = 0; i < f->described; i++) {
        AVFilterContext *ctx = f->graph->filters[i];
        const char *kind = ctx->filter->name, *name = ctx->name != NULL ? ctx->name : "";
        int is = at != NULL ? strlen(kind) == (size_t)(at - target) && strncmp(kind, target, (size_t)(at - target)) == 0 &&
                                  strcmp(name, at + 1) == 0
                            : strcmp(kind, target) == 0 || strcmp(name, target) == 0;
        if (is && found != NULL) {
            why_says(PION_FFMPEG_E_COMMAND_TARGET, "more than one filter of the graph is '%s'", bsf_name(target).s);
            return NULL;
        }
        found = is ? ctx : found;
    }
    if (found == NULL) {
        why_says(PION_FFMPEG_E_COMMAND_TARGET, "no filter of the graph is '%s'", bsf_name(target).s);
    }
    return found;
}

// The number that `value` stands for with that option, which has to be one and within its limits, where FFmpeg itself lets
// "0/0" through. 0 with `*to` as it is: the option is none of a number.
static int read_number(AVFilterContext *ctx, const AVOption *o, const char *value, double *to) {
    double d = 0;
    float f = 0;
    int i = 0, rc = 0;
    switch (o->type) {
    case AV_OPT_TYPE_DOUBLE:
        rc = av_opt_eval_double(ctx->priv, o, value, &d);
        break;
    case AV_OPT_TYPE_FLOAT:
        rc = av_opt_eval_float(ctx->priv, o, value, &f);
        d = f;
        break;
    case AV_OPT_TYPE_INT:
        rc = av_opt_eval_int(ctx->priv, o, value, &i);
        d = i;
        break;
    default:
        return 0;
    }
    if (rc < 0) {
        return rc;
    }
    if (isnan(d) || (o->type == AV_OPT_TYPE_INT && (d < o->min || d > o->max))) { // "0/0" becomes any whole number
        return AVERROR(ERANGE);
    }
    *to = d;
    return 0;
}

static double number_of(AVFilterContext *ctx, const char *option) {
    double d = 0;
    return av_opt_get_double(ctx->priv, option, 0, &d) < 0 ? 0 : d;
}

// `drawtext` goes past the picture, or uses a letter it has freed, when a number is far off or a letter cannot be made that
// large. So these are numbers here, no expressions, and within limits.
static const struct {
    const char *option;
    double least, most;
} TEXT_LIMITS[] = {
    {"alpha", 0, 1},      {"borderw", 0, 100},           {"fontsize", 1, 1000},    {"line_spacing", -1000, 1000},
    {"shadowx", -1000, 1000}, {"shadowy", -1000, 1000}, {"x", -16384, 16384}, {"y", -16384, 16384},
};

static int check_text_number(const AVOption *o, const char *value) {
    for (size_t i = 0; i < COUNT(TEXT_LIMITS); i++) {
        if (strcmp(TEXT_LIMITS[i].option, o->name) == 0) {
            char *end = NULL;
            double d = av_strtod(value, &end);
            return end != value && *end == 0 && d >= TEXT_LIMITS[i].least && d <= TEXT_LIMITS[i].most ? 0 : AVERROR(ERANGE);
        }
    }
    return 0;
}

// Whether `curves` can use these points, by its own rules: it loses the memory of those it refuses.
static int check_points(const AVFilterContext *ctx, const char *value) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(ctx->inputs[0]->format);
    int most = (1 << (d != NULL ? d->comp[0].depth : 8)) - 1, last = -1;
    for (char *p = (char *)value; *p != 0;) {
        double at[2];
        for (int i = 0; i < 2; i++) {
            char *from = p;
            at[i] = av_strtod(p, &p);
            if (p == from || !(at[i] >= 0 && at[i] <= 1)) {
                return AVERROR(EINVAL);
            }
            p += *p != 0;
        }
        if ((int)(at[0] * most) <= last) {
            return AVERROR(EINVAL);
        }
        last = (int)(at[0] * most);
    }
    return 0;
}

static int is_biquad(const char *name) {
    static const char *const names[] = {"allpass", "bandpass", "bandreject", "bass", "equalizer", "highpass", "highshelf",
                                        "lowpass", "lowshelf", "tiltshelf", "treble"};
    return is_listed(names, COUNT(names), name);
}

// Whether both filters send the same kind of frames.
static int is_same_link(const AVFilterLink *a, const AVFilterLink *b) {
    return a->type == b->type && a->format == b->format &&
           (a->type == AVMEDIA_TYPE_VIDEO
                ? a->w == b->w && a->h == b->h
                : a->sample_rate == b->sample_rate && av_channel_layout_compare(&a->ch_layout, &b->ch_layout) == 0);
}

// What a filter needs beyond what FFmpeg checks.
static int check_change(const filter_t *filter, AVFilterContext *ctx, const AVOption *o, const char *value) {
    const char *name = ctx->filter->name;
    double to = 0;
    int rc = read_number(ctx, o, value, &to);
    if (rc < 0) {
        return rc;
    }
    if (is_biquad(name)) {
        // One that starts without a frequency or width lets the sound through and has no memory for anything else. None
        // gets there by a change, so what it has now tells how it started.
        double nyquist = ctx->inputs[0]->sample_rate / 2.0;
        const AVOption *f = av_opt_find(ctx->priv, "frequency", NULL, 0, 0), *w = av_opt_find(ctx->priv, "width", NULL, 0, 0);
        double hz = number_of(ctx, "frequency"), width = number_of(ctx, "width");
        if (!(hz > 0 && hz <= nyquist && width > 0) || (o->offset == f->offset && !(to > 0 && to <= nyquist)) ||
            (o->offset == w->offset && !(to > 0))) {
            return AVERROR(ERANGE);
        }
    } else if (strcmp(name, "atempo") == 0) {
        // Above 2 it leaves out sound between its pieces, and aborts when it is slower the next moment.
        return number_of(ctx, "tempo") <= 2 && to <= 2 ? 0 : AVERROR(ERANGE);
    } else if (strcmp(name, "streamselect") == 0 || strcmp(name, "astreamselect") == 0) {
        // As FFmpeg reads it; it takes one for each input, and goes past the end of the outputs.
        unsigned n = 0;
        for (char *end = NULL;; n++, value = end) {
            (void)strtol(value, &end, 0);
            if (end == value) {
                break;
            }
        }
        for (unsigned i = 1; i < ctx->nb_inputs; i++) {
            if (!is_same_link(ctx->inputs[0], ctx->inputs[i])) {
                return AVERROR(EINVAL); // the filters behind would not be told
            }
        }
        return n == ctx->nb_outputs ? 0 : AVERROR(EINVAL);
    } else if (strcmp(name, "drawtext") == 0) {
        return check_text_number(o, value);
    } else if (strcmp(name, "curves") == 0) {
        return check_points(ctx, value);
    } else if (strcmp(name, "gblur") == 0) {
        return to >= 0 ? 0 : AVERROR(ERANGE); // -1 stands for the other one, but only at the start
    } else if (strcmp(name, "crop") == 0) {
        if (crop_was_spread(ctx, filter->described) && uses_subsampling(value)) {
            why_says(PION_FFMPEG_E_COMMAND_VALUE,
                     "crop cannot take `hsub` or `vsub` in a command once its format was widened for an odd `x`");
            return AVERROR(ERANGE);
        }
        if (strcmp(o->name, "x") == 0 && crop_fails(ctx, value)) {
            crop_says(ctx, PION_FFMPEG_E_COMMAND_VALUE);
            return AVERROR(ERANGE);
        }
    }
    return 0;
}

#if defined(PION_FFMPEG_TESTING)
static _Thread_local int t_spoil; // so many commands reach the filter and fail all the same, for tests

void pion_ffmpeg_test_spoil_commands(int n) { t_spoil = n; }
#endif

// `avfilter_process_command`, whose answer nobody needs.
static int send_command(AVFilterContext *ctx, const char *name, const char *value) {
    char none[1];
    int rc = avfilter_process_command(ctx, name, value, none, 0, 0);
#if defined(PION_FFMPEG_TESTING)
    if (t_spoil > 0) {
        t_spoil--;
        return AVERROR(EINVAL);
    }
#endif
    return rc;
}

// Hands it to the filter. `drawtext` of an FFmpeg before 6.1 takes only `reinit`, which begins anew with some of its options
// changed; so does the size of a text in every version here, since it is otherwise read only when the next picture comes.
static int hand_over(AVFilterContext *ctx, const AVOption *o, const char *value) {
    if (strcmp(ctx->filter->name, "drawtext") != 0 ||
        ((o->flags & AV_OPT_FLAG_RUNTIME_PARAM) != 0 && strcmp(o->name, "fontsize") != 0)) {
        return send_command(ctx, o->name, value);
    }
    char *escaped = NULL, *text = NULL;
    int rc = av_escape(&escaped, value, ":", AV_ESCAPE_MODE_BACKSLASH, 0);
    if (rc >= 0) {
        text = av_asprintf("%s=%s", o->name, escaped);
        rc = text == NULL ? AVERROR(ENOMEM) : send_command(ctx, "reinit", text);
    }
    av_free(text);
    av_free(escaped);
    return rc;
}

static int32_t change_option(filter_t *f, AVFilterContext *ctx, const char *option, const char *value) {
    const AVOption *o = av_opt_find(ctx->priv, option, NULL, 0, 0);
    if (o == NULL || o->type == AV_OPT_TYPE_CONST) {
        return PION_FFMPEG_E_FILTER_OPTION;
    }
    if (!may_change(ctx, o->offset)) {
        return why_says(PION_FFMPEG_E_FILTER_REFUSED, "the option %s of the filter %s cannot be changed while it runs", o->name,
                        ctx->filter->name);
    }
    int rc = check_change(f, ctx, o, value);
    if (rc < 0) {
        return rc == AVERROR(ENOMEM) ? PION_FFMPEG_E_NOMEM : PION_FFMPEG_E_COMMAND_VALUE;
    }
    if (f->lost != NULL && strcmp(ctx->filter->name, "drawtext") == 0 && strcmp(o->name, "text") == 0) {
        int32_t st = look_up(f->lost, ctx); // what it wrote until now
        if (st < 0) {
            return st;
        }
    }
    // Without a `sigmaV` it took this one for both, and only at the start. Whether one was given is not to be seen any
    // more when both are the same; the READMEs say so.
    int both = strcmp(ctx->filter->name, "gblur") == 0 && strcmp(o->name, "sigma") == 0 &&
               number_of(ctx, "sigma") == number_of(ctx, "sigmaV");
    char *before = NULL, *after = NULL;
    if (av_opt_get(ctx->priv, o->name, 0, (uint8_t **)&before) < 0 || before == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    rc = hand_over(ctx, o, value);
    if (rc >= 0 && both) {
        rc = hand_over(ctx, av_opt_find(ctx->priv, "sigmaV", NULL, 0, 0), value);
    }
    if (rc < 0 && (av_opt_get(ctx->priv, o->name, 0, (uint8_t **)&after) < 0 || strcmp(before, after) != 0)) {
        // Some keep a value they could not use, and would go on without any.
        if (hand_over(ctx, o, before) < 0) {
            f->failed = AVERROR(EINVAL);
            f->broken = f->queued = 1; // `find_next` looks at it: what waits still comes, but nothing runs any more
        }
    }
    av_free(before);
    av_free(after);
    return rc >= 0                    ? 0
           : rc == AVERROR(ENOMEM)    ? PION_FFMPEG_E_NOMEM
           : rc == AVERROR(ENOSYS)    ? PION_FFMPEG_E_FILTER_OPTION
                                      : PION_FFMPEG_E_COMMAND_VALUE;
}

static int32_t change_enable(AVFilterContext *ctx, const char *value) {
    if ((ctx->filter->flags & AVFILTER_FLAG_SUPPORT_TIMELINE) == 0) {
        return PION_FFMPEG_E_FILTER_OPTION;
    }
    int rc = send_command(ctx, "enable", value);
    return rc >= 0 ? 0 : rc == AVERROR(ENOMEM) ? PION_FFMPEG_E_NOMEM : PION_FFMPEG_E_COMMAND_VALUE;
}

int32_t pion_ffmpeg_filter_command(int64_t h, const char *target, int64_t target_len, const char *option, int64_t option_len,
                                   const char *value, int64_t value_len) {
    if (!is_text(target, target_len) || !is_text(option, option_len) || !is_text(value, value_len) || target_len == 0 ||
        option_len == 0 || value_len > PION_FFMPEG_MAX_GRAPH) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_FILTER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    filter_t *f = s->obj;
    if (f->broken) {
        int32_t failed = f->failed;
        release(s);
        return failed;
    }
    AVFilterContext *ctx = find_target(f, target);
    int32_t st = ctx == NULL                      ? PION_FFMPEG_E_COMMAND_TARGET
                 : strcmp(option, "enable") == 0 ? change_enable(ctx, value)
                                                 : change_option(f, ctx, option, value);
    release(s);
    return st;
}
