// What a caller says of an input (FFmpeg's `-f` and the options before `-i`): its format, for data that does not say
// itself what it is, and options of FFmpeg's demuxers. A part of `pion_ffmpeg.c`, included once, behind
// `pion_ffmpeg_bsf.h`, whose way of saying what is wrong it uses.
//
// Every option has to be in `INPUT_OPTIONS`, and is tried on an object of its own before anything is opened. FFmpeg alone
// ignores an option that the demuxer turns out not to have, takes 25 pictures a second or 44100 Hz where nobody said, and
// makes a short picture of what is left at the end of cut data. Here each of these is an error.

#ifndef PION_FFMPEG_INPUT_H
#define PION_FFMPEG_INPUT_H

#define INPUT_MOST 64          // options of one input
#define INPUT_MOST_BYTES 65536 // of their names and values

typedef struct input_rule {
    const char *name;
    const char *why; // NULL: allowed. Else why it is refused, and what to do instead
} input_rule_t;

// Options that whole formats have for their connections. The same words in FFmpeg's `-rtsp_transport` and others.
#define BY_NETWORK "it is for connections: give it to the network of open_url"
#define BY_LIST    "it decides which files the input may open, or in the network of open_url which addresses"
#define BY_ADDRESS "it is for connections: open_url takes it from the address"
#define BY_BRIDGE  "the package sets it itself"

// Every option that any demuxer of FFmpeg 5.1 to 9.1 has, looked up in their sources. `test_input_listed` fails on one
// that is not here. Allowed are numbers, flags, keys and names of formats that stay with the data given; refused is
// whatever opens another file, connects, takes away a check of the bridge, or would not work.
static const input_rule_t INPUT_OPTIONS[] = {
    // Of every format: how much to read before it is known what is inside, and what to think of broken data.
    {"analyzeduration", NULL}, {"correct_ts_overflow", NULL}, {"cryptokey", NULL}, {"duration_probesize", NULL},
    {"err_detect", NULL}, {"fflags", NULL}, {"formatprobesize", NULL}, {"fpsprobesize", NULL}, {"indexmem", NULL},
    {"max_delay", NULL}, {"max_probe_packets", NULL}, {"max_streams", NULL}, {"max_ts_probe", NULL}, {"probesize", NULL},
    {"skip_estimate_duration_from_pts", NULL}, {"skip_initial_bytes", NULL}, {"strict", NULL},
    {"use_wallclock_as_timestamps", NULL},
    // What data without a header is, and pictures one by one. `ch_layout`, `channels`: see input_channels.
    {"bit_rate", NULL}, {"ch_layout", NULL}, {"channels", NULL}, {"chars_per_frame", NULL}, {"code_size", NULL},
    {"frame_rate", NULL}, {"frame_size", NULL}, {"framerate", NULL}, {"frames_per_packet", NULL}, {"linespeed", NULL},
    {"loop", NULL}, {"max_file_size", NULL}, {"mode", NULL}, {"pixel_format", NULL}, {"raw_packet_size", NULL},
    {"sample_rate", NULL}, {"start_number", NULL}, {"start_number_range", NULL}, {"subfps", NULL}, {"video_size", NULL},
    {"pattern_type", NULL}, // but see input_pattern
    // MP4 and MOV.
    {"activation_bytes", NULL}, {"advanced_editlist", NULL}, {"audible_fixed_key", NULL}, {"audible_iv", NULL},
    {"audible_key", NULL}, {"decryption_key", NULL}, {"decryption_keys", NULL}, {"export_all", NULL}, {"export_xmp", NULL},
    {"ignore_chapters", NULL}, {"ignore_editlist", NULL}, {"interleaved_read", NULL}, {"max_stts_delta", NULL},
    {"seek_streams_individually", NULL}, {"use_mfra_for", NULL}, {"use_tfdt", NULL},
    // MPEG-TS.
    {"compute_pcr", NULL}, {"fix_teletext_pts", NULL}, {"max_packet_size", NULL}, {"merge_pmt_versions", NULL},
    {"resync_size", NULL}, {"scan_all_pmts", NULL}, {"skip_unknown_pmt", NULL},
    // Playlists, whose files are opened under the rules of the bridge whatever these say.
    {"auto_convert", NULL}, {"cenc_decryption_key", NULL}, {"cenc_decryption_keys", NULL}, {"chapter_per_file", NULL},
    {"live_start_index", NULL}, {"m3u8_hold_counters", NULL}, {"max_reload", NULL}, {"prefer_x_start", NULL},
    {"recursion_depth", NULL}, {"seg_max_retry", NULL}, {"segment_time_metadata", NULL},
    // The rest, each of one format or two.
    {"aa_fixed_key", NULL}, {"bandwidth", NULL}, {"default_delay", NULL}, {"default_fps", NULL}, {"eia608_extract", NULL},
    {"flv_full_metadata", NULL}, {"flv_ignore_prevtag", NULL}, {"flv_metadata", NULL}, {"hca_highkey", NULL},
    {"hca_lowkey", NULL}, {"hca_subkey", NULL}, {"ignore_length", NULL}, {"ignore_loop", NULL}, {"kind", NULL},
    {"layout", NULL}, {"live", NULL}, {"max_fps", NULL}, {"max_gif_delay", NULL}, {"max_size", NULL},
    {"max_webp_delay", NULL}, {"merge_alpha", NULL}, {"min_delay", NULL}, {"missing_streams", NULL},
    {"no_resync_search", NULL}, {"start_time", NULL}, {"strict_mime_boundary", NULL}, {"subsong", NULL},
    {"track_index", NULL}, {"use_odml", NULL}, {"usebgcolor", NULL}, {"usetoc", NULL},

    {"allowed_extensions", BY_LIST}, {"allowed_segment_extensions", BY_LIST}, {"extension_picky", BY_LIST},
    {"assetmaps", "it names other files: put ASSETMAP.xml beside the input"},
    {"enable_drefs", "it opens files that the input names"},
    {"use_absolute_path", "it opens files anywhere that the input names"},
    {"safe", "it lets a list open files anywhere: keep them below the folder of the list"},
    {"sub_name", "it names another file: put the .sub file beside the .idx file, with the same name"},
    {"seg_format_options", "it passes options on that nobody checks"},
    {"protocol_whitelist", BY_BRIDGE}, {"protocol_blacklist", BY_BRIDGE}, {"recursion_limit", BY_BRIDGE},
    {"format_whitelist", "the package sets it itself: name the one format you want as the input's format"},
    {"codec_whitelist", "it would leave streams out: choose them by number"},
    {"avioflags", "the package reads the input itself"},
    {"rtbufsize", "only capture devices use it"},
    {"seek2any", "a seek has to land on a keyframe, or the pictures behind it decode wrongly"},
    {"export_path_metadata", "it writes the path into the pictures' tags"},
    {"ts_from_file", "it takes the times the files were changed: give a framerate"},
    {"stride", "only rows without a gap are read: take the padding out before"},
    {"ts_packetsize", "FFmpeg only answers with it"},
    {"fdebug", "it only writes to FFmpeg's log"}, {"dump_separator", "it only changes FFmpeg's log"},
    {"f_err_detect", "FFmpeg calls it err_detect now"}, {"f_strict", "FFmpeg calls it strict now"},

    {"allowed_media_types", BY_NETWORK}, {"buffer_size", BY_NETWORK}, {"ca_file", BY_NETWORK}, {"cafile", BY_NETWORK},
    {"cert", BY_NETWORK}, {"cert_file", BY_NETWORK}, {"http_multiple", BY_NETWORK}, {"http_persistent", BY_NETWORK},
    {"http_seekable", BY_NETWORK}, {"initial_pause", BY_NETWORK}, {"key", BY_NETWORK}, {"key_file", BY_NETWORK},
    {"listen_timeout", BY_NETWORK}, {"localaddr", BY_NETWORK}, {"max_port", BY_NETWORK}, {"min_port", BY_NETWORK},
    {"reorder_queue_size", BY_NETWORK}, {"rtp_flags", BY_NETWORK}, {"rtsp_flags", BY_NETWORK},
    {"rtsp_transport", BY_NETWORK}, {"sdp_flags", BY_NETWORK}, {"timeout", BY_NETWORK}, {"tls_verify", BY_NETWORK},
    {"user_agent", BY_NETWORK}, {"verify", BY_NETWORK}, {"verifyhost", BY_NETWORK},
};

// The same for formats, by name; what else opens its input itself, and every device, is refused by its flags.
static const input_rule_t INPUT_FORMATS[] = {
    {"rtsp", BY_ADDRESS}, {"rtp", BY_ADDRESS}, {"sdp", BY_ADDRESS}, {"sap", BY_ADDRESS},
    {"dvdvideo", "it opens a disc: read its .VOB files as mpeg"},
    {"vapoursynth", "to open such a script is to run it"},
};

struct input {
    int refs; // under the lock of whoever holds it: a reader on its own, or a remuxer and its readers
    char *text;
    const char *format; // empty: FFmpeg finds out
    const AVInputFormat *demuxer;
    const char *name[INPUT_MOST], *value[INPUT_MOST];
    int n;
    bsf_rule_t dec_rule[INPUT_MOST];
    const AVCodec *dec_codec[INPUT_MOST];
    int n_dec;
    int channels;      // 0: not given
    int copied;        // for a copy, which can keep what is whole: `keep_cut`
    int keep_cut;
};

// It is for a copy, which with `keep_cut` takes data that ends within a picture as well.
static void input_copied(input_t *in, int keep_cut) {
    if (in != NULL) {
        in->copied = 1;
        in->keep_cut = keep_cut;
    }
}

static input_t *input_keep(input_t *in) {
    if (in != NULL) {
        in->refs++;
    }
    return in;
}

static void input_drop(input_t **in) {
    if (*in != NULL && --(*in)->refs == 0) {
        free((*in)->text);
        free(*in);
    }
    *in = NULL;
}

static const char *input_given(const input_t *in, const char *name) {
    for (int i = 0; in != NULL && i < in->n; i++) {
        if (strcmp(in->name[i], name) == 0) {
            return in->value[i];
        }
    }
    return NULL;
}

static const input_rule_t *input_rule(const input_rule_t *rules, size_t n, const char *name) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(rules[i].name, name) == 0) {
            return &rules[i];
        }
    }
    return NULL;
}

static const AVOption *input_option(const AVClass *class, const char *name) {
    const AVOption *o = class == NULL ? NULL : av_opt_find(&class, name, NULL, 0, AV_OPT_SEARCH_FAKE_OBJ);
    return o != NULL && (o->flags & AV_OPT_FLAG_DECODING_PARAM) != 0 ? o : NULL;
}

// Samples without a header, all of the same size.
static int input_is_pcm(const AVInputFormat *f) {
    return input_option(f->priv_class, "sample_rate") != NULL && input_option(f->priv_class, "ch_layout") != NULL;
}

// Pictures without a header, each of the same size.
static int input_is_video(const AVInputFormat *f) {
    static const char *const names[] = {"rawvideo", "bitpacked", "v210", "v210x"};
    for (size_t i = 0; i < FF_ARRAY_ELEMS(names); i++) {
        if (strcmp(names[i], f->name) == 0) {
            return 1;
        }
    }
    return 0;
}

// Sets one option of a new object of `class` as it will be set later: FFmpeg's error, or 0. `*number` is what it became,
// where that is one.
static int input_try(const AVClass *class, const char *name, const char *value, int64_t *number) {
    size_t size = sizeof(void *);
    for (const AVOption *o = NULL; (o = av_opt_next(&class, o)) != NULL;) {
        size = FFMAX(size, (size_t)FFMAX(o->offset, 0));
    }
    const AVClass **object = av_mallocz(size + 128); // room behind the last one, whatever it is
    if (object == NULL) {
        return AVERROR(ENOMEM);
    }
    *object = class;
    av_opt_set_defaults(object);
    int rc = av_opt_set(object, name, value, 0);
    *number = PION_FFMPEG_UNKNOWN;
    if (rc >= 0 && av_opt_get_int(object, name, 0, number) < 0) {
        *number = PION_FFMPEG_UNKNOWN;
    }
    av_opt_free(object);
    av_free(object);
    return rc < 0 ? rc : 0;
}

static int32_t input_bad_value(const char *name, const char *value) {
    return bsf_says(PION_FFMPEG_E_INPUT_OPTION, "the input option %s cannot be '%s'", bsf_name(name).s, bsf_name(value).s);
}

static int32_t input_no_option(const char *format, const char *name) {
    return bsf_says(PION_FFMPEG_E_INPUT_OPTION, "the input format %s has no option '%s'", format, bsf_name(name).s);
}

// Which files a name stands for. What FFmpeg calls "glob" takes whatever lies in the folder; "glob_sequence", its old
// default, does too when the name has a `%*`.
static int input_pattern(const char *value) { return strcmp(value, "sequence") == 0 || strcmp(value, "none") == 0; }

// How many channels a caller's number means; -1: none.
static int input_channels(const char *value) {
    size_t digits = strspn(value, "0123456789");
    int n = digits == 0 || digits > 4 || value[digits] != 0 ? 0 : atoi(value);
    return n < 1 || n > PION_FFMPEG_MAX_CHANNELS ? -1 : n;
}

static int32_t input_check_option(input_t *in, const char *name, const char *value) {
    const input_rule_t *rule = input_rule(INPUT_OPTIONS, FF_ARRAY_ELEMS(INPUT_OPTIONS), name);
    if (rule != NULL && rule->why != NULL) {
        return bsf_says(PION_FFMPEG_E_INPUT_REFUSED, "the input option %s is not allowed: %s", name, rule->why);
    }
    if (input_given(in, name) != NULL) {
        return bsf_says(PION_FFMPEG_E_INPUT_OPTION, "the input option %s is there twice", bsf_name(name).s);
    }
    if (strcmp(name, "pattern_type") == 0 && !input_pattern(value)) {
        return bsf_says(PION_FFMPEG_E_INPUT_REFUSED,
                        "the input option pattern_type can be sequence or none: number the pictures (shot%%04d.png)");
    }
    if (strcmp(name, "channels") == 0 && in->demuxer != NULL && input_is_pcm(in->demuxer)) {
        in->channels = input_channels(value);
        return in->channels > 0 ? 0 : input_bad_value(name, value);
    }
    int64_t number = PION_FFMPEG_UNKNOWN;
    int rc = AVERROR_OPTION_NOT_FOUND;
    const AVClass *common = avformat_get_class();
    if (input_option(common, name) != NULL) {
        rc = input_try(common, name, value, &number);
    } else if (in->demuxer != NULL) {
        const AVClass *own = in->demuxer->priv_class;
        rc = input_option(own, name) != NULL ? input_try(own, name, value, &number) : rc;
    } else { // whichever it is going to be
        void *at = NULL;
        for (const AVInputFormat *f; rc != 0 && rc != AVERROR(ENOMEM) && (f = av_demuxer_iterate(&at)) != NULL;) {
            if (input_option(f->priv_class, name) != NULL) {
                rc = input_try(f->priv_class, name, value, &number);
            }
        }
    }
    if (rc == AVERROR(ENOMEM)) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (rc == AVERROR_OPTION_NOT_FOUND) {
        return in->demuxer != NULL ? input_no_option(in->demuxer->name, name)
                                   : bsf_says(PION_FFMPEG_E_INPUT_OPTION, "no input format has an option '%s'", bsf_name(name).s);
    }
    if (rule == NULL) {
        return bsf_says(PION_FFMPEG_E_INPUT_REFUSED, "the input option %s is not allowed: nobody has looked at what it does",
                        bsf_name(name).s);
    }
    if (rc < 0 || (number <= 0 && number != PION_FFMPEG_UNKNOWN && strcmp(name, "sample_rate") == 0)) {
        return input_bad_value(name, value);
    }
    if (strcmp(name, "pixel_format") == 0) { // older versions take any word here
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(av_get_pix_fmt(value));
        return d == NULL || (d->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0 ? input_bad_value(name, value) : 0;
    }
    return 0;
}

// Data that does not say what it is: everything it takes has to be there.
static int32_t input_needs(const input_t *in, const AVInputFormat *f) {
    const char *missing = NULL;
    if (input_is_video(f)) {
        missing = input_given(in, "video_size") == NULL                                                             ? "video_size"
                  : input_given(in, "framerate") == NULL                                                            ? "framerate"
                  : input_option(f->priv_class, "pixel_format") != NULL && input_given(in, "pixel_format") == NULL ? "pixel_format"
                                                                                                                    : NULL;
    } else if (input_is_pcm(f)) {
        missing = input_given(in, "sample_rate") == NULL                                               ? "sample_rate"
                  : input_given(in, "ch_layout") == NULL && input_given(in, "channels") == NULL ? "channels"
                                                                                                       : NULL;
    }
    return missing == NULL ? 0
                           : bsf_says(PION_FFMPEG_E_INPUT_OPTION, "the input format %s needs the option %s: the data does not say it",
                                      f->name, missing);
}

static int32_t input_check_channels(const input_t *in) {
    const char *layout = input_given(in, "ch_layout");
    AVChannelLayout l = {0};
    if (in->channels == 0 || layout == NULL || av_channel_layout_from_string(&l, layout) < 0) {
        return 0;
    }
    int n = l.nb_channels;
    av_channel_layout_uninit(&l);
    return n == in->channels ? 0
                             : bsf_says(PION_FFMPEG_E_INPUT_OPTION, "the input option ch_layout '%s' has %d channels, not %d",
                                        bsf_name(layout).s, n, in->channels);
}

// Whether any demuxer has an option of that name.
static int input_known(const char *name) {
    int known = input_option(avformat_get_class(), name) != NULL;
    void *at = NULL;
    for (const AVInputFormat *f; !known && (f = av_demuxer_iterate(&at)) != NULL;) {
        known = input_option(f->priv_class, name) != NULL;
    }
    return known;
}

// Options of the network are those of its protocols, and those of the table that say how to connect or whom to open. What
// is about the data itself has one place, the input, and what is refused there is refused here.
static int32_t input_of_network(const net_t *n) {
    const AVDictionaryEntry *e = NULL;
    while ((e = av_dict_get(n->extra, "", e, AV_DICT_IGNORE_SUFFIX)) != NULL) {
        const input_rule_t *rule = input_rule(INPUT_OPTIONS, FF_ARRAY_ELEMS(INPUT_OPTIONS), e->key);
        const char *why = rule != NULL ? rule->why : NULL;
        int here = rule != NULL ? why == NULL || (strcmp(why, BY_NETWORK) != 0 && strcmp(why, BY_LIST) != 0) : input_known(e->key);
        for (size_t i = 1; i < FF_ARRAY_ELEMS(SCHEMES) && here; i++) { // SRT has a "mode" too
            here = !may_use(n, SCHEMES[i].name) || input_option(avio_protocol_get_class(SCHEMES[i].name), e->key) == NULL;
        }
        if (here && rule != NULL && why == NULL) {
            return bsf_says(PION_FFMPEG_E_INPUT_OPTION, "the option %s is not one of the network: give it to the input", e->key);
        }
        if (here) {
            return bsf_says(PION_FFMPEG_E_INPUT_REFUSED, "the input option %s is not allowed: %s", bsf_name(e->key).s,
                            why != NULL ? why : "nobody has looked at what it does");
        }
    }
    return 0;
}

static int32_t input_check_format(input_t *in) {
    const input_rule_t *rule = input_rule(INPUT_FORMATS, FF_ARRAY_ELEMS(INPUT_FORMATS), in->format);
    const char *why = rule == NULL ? NULL : rule->why;
    if (why == NULL) {
        in->demuxer = av_find_input_format(in->format);
        if (in->demuxer == NULL) {
            return bsf_says(PION_FFMPEG_E_INPUT_FORMAT, "this FFmpeg build has no input format '%s'%s", bsf_name(in->format).s,
                            PION_FFMPEG_ELSEWHERE);
        }
        const AVClass *own = in->demuxer->priv_class;
        if (own != NULL && AV_IS_INPUT_DEVICE(own->category)) {
            why = "it is a device";
        } else if ((in->demuxer->flags & AVFMT_NOFILE) != 0 && strcmp(in->demuxer->name, "image2") != 0) {
            why = "it opens its input itself";
        }
    }
    return why == NULL ? 0
                       : bsf_says(PION_FFMPEG_E_INPUT_REFUSED, "the input format %s is not allowed: %s", bsf_name(in->format).s, why);
}

// Takes `len` bytes: either odd word count `[format, opt_name, opt_value, ...]` or even word count
// `[format, "<n_opts>", opt_name, opt_value, ..., dec_spec, dec_name, ...]`, each with its NUL. Everything but what
// depends on the data is checked now.
static int32_t input_learn(const char *text, int64_t len, input_t **out) {
    if (text == NULL || len <= 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (len > INPUT_MOST_BYTES) {
        return PION_FFMPEG_E_LIMIT;
    }
    int64_t words = 0;
    for (int64_t i = 0; i < len; i++) {
        words += text[i] == 0;
    }
    if (text[len - 1] != 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    input_t *in = calloc(1, sizeof(*in));
    if (in == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    in->refs = 1;
    in->text = malloc((size_t)len);
    int32_t st = in->text == NULL ? PION_FFMPEG_E_NOMEM : 0;
    int64_t n_opts = 0, n_dec = 0;
    const char *p = NULL;
    if (st == 0) {
        memcpy(in->text, text, (size_t)len);
        in->format = in->text;
        p = in->format + strlen(in->format) + 1u;
        if (words % 2 == 1) {
            n_opts = words / 2;
        } else {
            size_t digits = strspn(p, "0123456789");
            if (digits == 0 || digits > 4 || p[digits] != 0) {
                st = PION_FFMPEG_E_BAD_ARG;
            } else {
                n_opts = atoi(p);
                p += digits + 1u;
                if (n_opts < 0 || 2 + 2 * n_opts > words) {
                    st = PION_FFMPEG_E_BAD_ARG;
                } else {
                    n_dec = (words - 2 - 2 * n_opts) / 2;
                }
            }
        }
    }
    if (st == 0 && (n_opts > INPUT_MOST || n_dec > INPUT_MOST)) {
        st = PION_FFMPEG_E_LIMIT;
    }
    if (st == 0 && *in->format != 0) {
        st = input_check_format(in);
    }
    for (int64_t i = 0; i < n_opts && st == 0; i++) {
        const char *name = p, *value = p + strlen(p) + 1u;
        p = value + strlen(value) + 1u;
        st = input_check_option(in, name, value);
        in->name[in->n] = name;
        in->value[in->n++] = value;
    }
    for (int64_t i = 0; i < n_dec && st == 0; i++) {
        char *spec = (char *)p;
        char *dec = spec + strlen(spec) + 1u;
        p = dec + strlen(dec) + 1u;
        bsf_rule_t *rule = &in->dec_rule[in->n_dec];
        memset(rule, 0, sizeof(*rule));
        rule->spec = spec;
        rule->filters = dec;
        if (!bsf_spec(rule)) {
            st = bsf_says(PION_FFMPEG_E_BAD_ARG, "'%s' does not say which streams: v, a, s, a:1, 2 or nothing for all",
                          bsf_name(spec).s);
        } else {
            const AVCodec *codec = *dec == 0 ? NULL : avcodec_find_decoder_by_name(dec);
            if (codec == NULL) {
                st = bsf_says(PION_FFMPEG_E_NO_CODEC, "this FFmpeg build has no decoder '%s'%s", bsf_name(dec).s,
                              PION_FFMPEG_ELSEWHERE);
            } else {
                in->dec_codec[in->n_dec++] = codec;
            }
        }
    }
    st = st == 0 ? input_check_channels(in) : st;
    st = st == 0 && in->demuxer != NULL ? input_needs(in, in->demuxer) : st;
    if (st != 0) {
        input_drop(&in);
    }
    *out = in;
    return st;
}

static int input_nth(const AVFormatContext *fmt, unsigned index) {
    int nth = 0;
    for (unsigned i = 0; i < index; i++) {
        nth += fmt->streams[i]->codecpar->codec_type == fmt->streams[index]->codecpar->codec_type && !is_cover(fmt->streams[i]);
    }
    return nth;
}

// Last decoder rule in `in` matching stream `index` of `fmt`, or -1.
static int input_dec_rule(const input_t *in, const AVFormatContext *fmt, unsigned index) {
    if (in == NULL || in->n_dec == 0 || fmt == NULL || index >= fmt->nb_streams) {
        return -1;
    }
    const AVStream *st = fmt->streams[index];
    if (is_cover(st) || st->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT) {
        return -1;
    }
    int nth = input_nth(fmt, index);
    for (int k = in->n_dec - 1; k >= 0; k--) {
        if (bsf_fits(&in->dec_rule[k], st->codecpar->codec_type, nth, (int)index)) {
            return k;
        }
    }
    return -1;
}

// Applies caller-requested input decoders (`-c` before `-i`). Called before `avformat_find_stream_info` (`final == 0`)
// so probing uses the overridden codec_id, and again after (`final == 1`) to catch streams discovered during probing
// and report unmatched stream specifiers.
static int32_t input_apply_decoders(reader_t *r, int final) {
    const input_t *in = r->input;
    if (in == NULL || in->n_dec == 0 || r->fmt == NULL) {
        return 0;
    }
    if (r->fmt->nb_streams > r->n_orig_codecs) {
        enum AVCodecID *more = realloc(r->orig_codecs, (size_t)r->fmt->nb_streams * sizeof(*more));
        if (more == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        for (unsigned i = r->n_orig_codecs; i < r->fmt->nb_streams; i++) {
            more[i] = r->fmt->streams[i]->codecpar->codec_id;
        }
        r->orig_codecs = more;
        r->n_orig_codecs = r->fmt->nb_streams;
    }
    if (final) {
        for (int k = 0; k < in->n_dec; k++) {
            int fits = 0;
            for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
                const AVStream *st = r->fmt->streams[i];
                fits |= !is_cover(st) && st->codecpar->codec_type != AVMEDIA_TYPE_ATTACHMENT &&
                        bsf_fits(&in->dec_rule[k], st->codecpar->codec_type, input_nth(r->fmt, i), (int)i);
            }
            if (!fits) {
                return bsf_says(PION_FFMPEG_E_NO_STREAM, "no stream of the input is '%s', which the decoder '%s' is for",
                                bsf_name(in->dec_rule[k].spec).s, in->dec_codec[k]->name);
            }
        }
    }
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        AVStream *st = r->fmt->streams[i];
        if (!final && st->codecpar->codec_type == AVMEDIA_TYPE_UNKNOWN) {
            continue;
        }
        int k = input_dec_rule(in, r->fmt, i);
        if (k < 0) {
            continue;
        }
        const AVCodec *codec = in->dec_codec[k];
        if (codec->type != st->codecpar->codec_type) {
            const char *got = av_get_media_type_string(codec->type);
            const char *want = av_get_media_type_string(st->codecpar->codec_type);
            return bsf_says(PION_FFMPEG_E_BAD_ARG, "decoder '%s' is for %s, not %s (stream %u)", codec->name,
                            got != NULL ? got : "unknown", want != NULL ? want : "unknown", i);
        }
        if (st->codecpar->codec_id != codec->id) {
            st->codecpar->codec_id = codec->id;
            st->codecpar->codec_tag = 0;
        }
    }
    return 0;
}

static const AVCodec *input_decoder_for(const reader_t *r, const AVStream *st) {
    if (r != NULL && r->input != NULL && r->input->n_dec > 0 && st != NULL && st->index >= 0) {
        int k = input_dec_rule(r->input, r->fmt, (unsigned)st->index);
        if (k >= 0) {
            return r->input->dec_codec[k];
        }
    }
    return avcodec_find_decoder(st->codecpar->codec_id);
}

static int32_t input_decode_err(const reader_t *r, const AVStream *st, const AVCodec *codec, int32_t status) {
    if (status == PION_FFMPEG_E_NOMEM || status == PION_FFMPEG_E_INPUT_CUT || status == PION_FFMPEG_E_INDEX_LAST ||
        status == PION_FFMPEG_E_LIMIT || status == PION_FFMPEG_E_STATE ||
        status == PION_FFMPEG_E_NET_TIMEOUT || status == PION_FFMPEG_E_NET_CANCELLED ||
        status == PION_FFMPEG_E_NET_NO_PROTOCOL || status == PION_FFMPEG_E_NET_NOT_ALLOWED ||
        status == PION_FFMPEG_E_NET_UNVERIFIED || status == PION_FFMPEG_E_NET_UNGUARDED ||
        status == PION_FFMPEG_E_FEED_TIMEOUT || status == PION_FFMPEG_E_FEED_FAILED ||
        status == PION_FFMPEG_E_FEED_CLOSED || status == AVERROR(EIO) || status == AVERROR_EXIT) {
        return status;
    }
    if (r == NULL || r->orig_codecs == NULL || st == NULL || st->index < 0 || (unsigned)st->index >= r->n_orig_codecs) {
        return status;
    }
    enum AVCodecID orig = r->orig_codecs[st->index];
    if (orig == AV_CODEC_ID_NONE || codec == NULL || orig == codec->id) {
        return status;
    }
    return bsf_says(status, "decoder '%s' failed on stream %d (the file says %s)", codec->name, st->index,
                    avcodec_get_name(orig));
}

// The format to open the data of `r` as. `*format` is what its source has said, or NULL.
static int32_t input_choose(const reader_t *r, const char *url, const AVInputFormat **format) {
    const AVInputFormat *own = r->input != NULL ? r->input->demuxer : NULL;
    if (own == NULL) {
        return *format != NULL ? input_needs(r->input, *format) : 0;
    }
    int32_t st = r->net == NULL ? why_kept_out(own) : 0; // over the network the list of formats decides
    if (st != 0) {
        return st;
    }
    if (*format != NULL && *format != own) {
        return bsf_says(PION_FFMPEG_E_INPUT_FORMAT, "the input format is %s, but the Parts were made for %s", own->name, (*format)->name);
    }
    if (url == NULL && (own->flags & AVFMT_NOFILE) != 0) {
        return bsf_says(PION_FFMPEG_E_INPUT_FORMAT, "the input format %s opens files by their names: give a path", own->name);
    }
    *format = own;
    return 0;
}

// Puts the options into what `avformat_open_input` gets.
static int input_options(const reader_t *r, AVDictionary **opts) {
    const input_t *in = r->input;
    int rc = 0;
    for (int i = 0; in != NULL && i < in->n && rc >= 0; i++) {
        if (in->channels == 0 || strcmp(in->name[i], "channels") != 0) {
            rc = av_dict_set(opts, in->name[i], in->value[i], 0);
        }
    }
    if (rc >= 0 && in != NULL && in->demuxer != NULL && strcmp(in->demuxer->name, "image2") == 0 &&
        input_given(in, "pattern_type") == NULL) {
        rc = av_dict_set(opts, "pattern_type", "sequence", 0); // its default looks for a `%*` too: see input_pattern
    }
    if (rc >= 0 && in != NULL && in->channels > 0 && input_given(in, "ch_layout") == NULL) {
        char usual[16];
        snprintf(usual, sizeof(usual), "%dc", in->channels); // FFmpeg's usual layout of so many
        rc = av_dict_set(opts, "ch_layout", usual, 0);
    }
    return rc;
}

static int32_t input_cut(const reader_t *r, int64_t rest) {
    const char *what = input_is_pcm(r->fmt->iformat) ? "sample of all channels" : "picture";
    return rest == 0 ? bsf_says(PION_FFMPEG_E_INPUT_CUT, "the input is empty: there is not one %s", what)
                     : bsf_says(PION_FFMPEG_E_INPUT_CUT, "the input ends within a %s: %" PRId64 " bytes are left, and each takes %" PRId64 "%s",
                                what, rest, r->unit, r->input != NULL && r->input->copied ? CUT_KEEP : "");
}

// Once the input is open. `left` are the options that FFmpeg had no use for.
static int32_t input_opened(reader_t *r, const AVDictionary *left) {
    const input_t *in = r->input;
    const AVInputFormat *f = r->fmt->iformat;
    for (int i = 0; in != NULL && i < in->n; i++) {
        if (av_dict_get(left, in->name[i], NULL, AV_DICT_MATCH_CASE) != NULL) {
            return input_no_option(f->name, in->name[i]);
        }
    }
    if (in == NULL && r->parts == NULL) {
        return 0; // as ever
    }
    int32_t st = input_needs(in, f);
    if (st != 0) {
        return st;
    }
    r->unit = input_is_video(f)                                   ? (int64_t)r->fmt->packet_size
              : input_is_pcm(f) && r->fmt->nb_streams > 0 ? r->fmt->streams[0]->codecpar->block_align
                                                                  : 0;
    // With data that only goes forward nobody knows yet how much it is: see input_read.
    if (r->unit > 0 && r->fmt->pb != NULL && (r->fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0) {
        int64_t size = avio_size(r->fmt->pb), skip = r->fmt->skip_initial_bytes;
        if (size >= 0 && (size <= skip || ((size - skip) % r->unit != 0 && (in == NULL || !in->keep_cut)))) {
            return input_cut(r, size <= skip ? 0 : (size - skip) % r->unit);
        }
        r->units = 1;
    }
    return 0;
}

// `av_read_frame`, but data without a header that ends within a picture is an error, behind all the whole ones.
static int input_read(reader_t *r, AVPacket *pkt) {
    if (r->unit <= 0) {
        return av_read_frame(r->fmt, pkt);
    }
    if (r->cut != 0) {
        return input_cut(r, r->cut);
    }
    int rc = av_read_frame(r->fmt, pkt);
    if (r->lost != 0) {
        return rc; // that is the reason, and the caller's to tell
    }
    if (rc == AVERROR_EOF && r->units == 0) {
        return input_cut(r, 0);
    }
    if (rc < 0) {
        return rc;
    }
    r->cut = pkt->size % r->unit;
    if (r->cut == 0 || pkt->size > r->unit) {
        r->units = 1;
        av_shrink_packet(pkt, pkt->size - (int)r->cut);
        return rc;
    }
    av_packet_unref(pkt);
    return input_cut(r, r->cut);
}

int32_t pion_ffmpeg_remux_input(int64_t h, const char *text, int64_t len) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    int32_t st = m->over || m->header ? PION_FFMPEG_E_STATE : begin();
    if (st == 0) {
        input_drop(&m->input);
        st = input_learn(text, len, &m->input);
        m->over = st != 0;
    }
    release(s);
    return st;
}

#endif
