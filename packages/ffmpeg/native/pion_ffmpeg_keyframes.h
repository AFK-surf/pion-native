// Forced keyframes (-force_key_frames) for Writer and Transcoder. A part of `pion_ffmpeg.c`, included once behind
// `pion_ffmpeg_tag.h` and ahead of `pion_ffmpeg_transcode.h`.

#ifndef PION_FFMPEG_KEYFRAMES_H
#define PION_FFMPEG_KEYFRAMES_H

typedef struct kf_spec {
    int32_t mode;        // PION_FFMPEG_KF_*
    int64_t interval_us; // > 0 when mode == PION_FFMPEG_KF_EVERY
    int64_t *times_us;   // sorted, deduplicated, each in [0, FAR_US]
    int64_t n_times;     // > 0 and <= PION_FFMPEG_MAX_KEYFRAMES when mode == PION_FFMPEG_KF_AT
} kf_spec_t;

typedef struct kf_state {
    int32_t mode;
    int64_t interval_us;
    int64_t *times_us;
    int64_t n_times;
    int64_t next_idx;
    int64_t *pending_pts; // forced frame PTS (in encoder clock units) awaiting output packet
    int64_t pending_len;
    int64_t pending_cap;
    int skip_verify;      // 1 for intra-only encoders or when caller explicitly disabled forced-idr
} kf_state_t;

#if defined(PION_FFMPEG_TESTING)
static volatile uint64_t g_kf_ignore_enc = 0;
void pion_ffmpeg_test_kf_ignore(int on) { a_store64(&g_kf_ignore_enc, on ? 1u : 0u); }
#endif

static void kf_spec_free(struct kf_spec **kf) {
    if (*kf != NULL) {
        free((*kf)->times_us);
        free(*kf);
        *kf = NULL;
    }
}

static void kf_free(struct kf_state **kf) {
    if (*kf != NULL) {
        free((*kf)->times_us);
        free((*kf)->pending_pts);
        free(*kf);
        *kf = NULL;
    }
}

static int kf_has_spec(const void *extras) {
    const extras_t *x = extras;
    return x != NULL && x->kf != NULL && x->kf->mode != PION_FFMPEG_KF_AUTO;
}

static int kf_cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static int kf_is_intra_only(const AVCodec *codec) {
    if (codec == NULL) {
        return 0;
    }
    const AVCodecDescriptor *desc = avcodec_descriptor_get(codec->id);
    return desc != NULL && (desc->props & AV_CODEC_PROP_INTRA_ONLY) != 0;
}

// Encoders known to honour `AVFrame.pict_type = AV_PICTURE_TYPE_I` (with `forced-idr` / `forced_idr` where needed).
// Intra-only encoders are always accepted. Any other inter-frame encoder is refused before opening so it never silently
// ignores the caller's request.
static int kf_encoder_supported(const AVCodec *codec) {
    if (codec == NULL) {
        return 0;
    }
    if (kf_is_intra_only(codec)) {
        return 1;
    }
    static const char *const KNOWN[] = {
        // Software encoders verified in tests or FFmpeg source (and verified per-packet at runtime):
        "libx264", "libx264rgb", "libx265", "libopenh264",
        "libsvtav1",         // libavcodec/libsvtav1.c (older SVT-AV1 builds that ignore pict_type are caught by kf_check_packet)
        "libaom-av1",        // libavcodec/libaomenc.c
        "libvpx",            // libavcodec/libvpxenc.c
        "libvpx-vp9",        // libavcodec/libvpxenc.c
        "libxvid",           // libavcodec/libxvid.c
        // libavcodec/mpegvideo_enc.c
        "mpeg4", "mpeg2video", "mpeg1video", "h263", "h263p", "flv", "msmpeg4v2", "msmpeg4", "wmv1", "wmv2", "h261",
        "rv10", "rv20",
        // Hardware encoders:
        "h264_videotoolbox", // libavcodec/videotoolboxenc.c
        "hevc_videotoolbox", // libavcodec/videotoolboxenc.c
        "h264_nvenc",        // libavcodec/nvenc.c (+ forced-idr=1)
        "hevc_nvenc",        // libavcodec/nvenc.c (+ forced-idr=1)
        "av1_nvenc",         // libavcodec/nvenc.c (+ forced-idr=1)
        "h264_mf",           // libavcodec/mfenc.c
        "hevc_mf",           // libavcodec/mfenc.c
        "av1_mf",            // libavcodec/mfenc.c
        "h264_qsv",          // libavcodec/qsvenc.c (+ forced_idr=1)
        "hevc_qsv",          // libavcodec/qsvenc.c (+ forced_idr=1)
        "av1_qsv",           // libavcodec/qsvenc.c (+ forced_idr=1)
        "h264_amf",          // libavcodec/amfenc.c (+ forced_idr=1)
        "hevc_amf",          // libavcodec/amfenc.c (+ forced_idr=1)
        "av1_amf",           // libavcodec/amfenc.c (+ forced_idr=1)
        "h264_vaapi",        // libavcodec/hw_base_encode.c / vaapi_encode.c
        "hevc_vaapi",        // libavcodec/hw_base_encode.c / vaapi_encode.c
        "av1_vaapi",         // libavcodec/hw_base_encode.c / vaapi_encode.c
        "vp8_vaapi",         // libavcodec/hw_base_encode.c / vaapi_encode.c
        "vp9_vaapi",         // libavcodec/hw_base_encode.c / vaapi_encode.c
    };
    for (size_t i = 0; i < sizeof(KNOWN) / sizeof(KNOWN[0]); i++) {
        if (strcmp(codec->name, KNOWN[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static int kf_param_has_key(const char *params, const char *key) {
    if (params == NULL || key == NULL) {
        return 0;
    }
    size_t klen = strlen(key);
    for (const char *p = params; *p != 0;) {
        const char *sep = strchr(p, ':');
        size_t len = sep != NULL ? (size_t)(sep - p) : strlen(p);
        if ((len == klen && strncmp(p, key, klen) == 0) ||
            (len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') ||
            (len == klen + 3 && strncmp(p, "no-", 3) == 0 && strncmp(p + 3, key, klen) == 0)) {
            return 1;
        }
        p = sep != NULL ? sep + 1 : p + len;
    }
    return 0;
}

static int kf_param_is_zero(const char *params, const char *key) {
    if (params == NULL || key == NULL) {
        return 0;
    }
    size_t klen = strlen(key);
    for (const char *p = params; *p != 0;) {
        const char *sep = strchr(p, ':');
        size_t len = sep != NULL ? (size_t)(sep - p) : strlen(p);
        if ((len > klen + 1 && strncmp(p, key, klen) == 0 && p[klen] == '=' &&
             ((len == klen + 2 && p[klen + 1] == '0') ||
              (len == klen + 6 && strncmp(p + klen + 1, "false", 5) == 0) ||
              (len == klen + 3 && strncmp(p + klen + 1, "no", 2) == 0))) ||
            (len == klen + 3 && strncmp(p, "no-", 3) == 0 && strncmp(p + 3, key, klen) == 0)) {
            return 1;
        }
        p = sep != NULL ? sep + 1 : p + len;
    }
    return 0;
}

static int kf_dict_disables_idr(const AVDictionary *d) {
    static const char *const IDR_KEYS[] = {"forced-idr", "forced_idr"};
    for (size_t i = 0; i < sizeof(IDR_KEYS) / sizeof(IDR_KEYS[0]); i++) {
        const AVDictionaryEntry *e = av_dict_get(d, IDR_KEYS[i], NULL, 0);
        if (e != NULL && e->value != NULL &&
            (strcmp(e->value, "0") == 0 || strcmp(e->value, "false") == 0 || strcmp(e->value, "no") == 0)) {
            return 1;
        }
    }
    const AVDictionaryEntry *x264 = av_dict_get(d, "x264-params", NULL, 0);
    const AVDictionaryEntry *x265 = av_dict_get(d, "x265-params", NULL, 0);
    return (x264 != NULL && kf_param_is_zero(x264->value, "forced-idr")) ||
           (x265 != NULL && kf_param_is_zero(x265->value, "forced-idr"));
}

static int kf_dict_has_param(const AVDictionary *d, const char *opt_name, const char *param_key) {
    const AVDictionaryEntry *e = av_dict_get(d, opt_name, NULL, 0);
    return e != NULL && kf_param_has_key(e->value, param_key);
}

static int32_t kf_init_state(struct kf_state **out, const void *extras, const AVCodec *codec, int allow_source) {
    const extras_t *x = extras;
    if (x == NULL || x->kf == NULL || x->kf->mode == PION_FFMPEG_KF_AUTO) {
        return 0;
    }
    const kf_spec_t *spec = x->kf;
    if (spec->mode == PION_FFMPEG_KF_SOURCE && !allow_source) {
        return why_says(PION_FFMPEG_E_BAD_ARG, "Keyframes::Source is only supported by Transcoder");
    }
    if (!kf_encoder_supported(codec)) {
        return why_says(PION_FFMPEG_E_BAD_ARG, "encoder \"%s\" does not support forced keyframes",
                        codec != NULL ? codec->name : "");
    }
    kf_state_t *st = calloc(1, sizeof(*st));
    if (st == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    st->mode = spec->mode;
    st->interval_us = spec->interval_us;
    st->skip_verify = kf_is_intra_only(codec);
    if (spec->mode == PION_FFMPEG_KF_AT && spec->n_times > 0) {
        st->times_us = malloc((size_t)spec->n_times * sizeof(*st->times_us));
        if (st->times_us == NULL) {
            free(st);
            return PION_FFMPEG_E_NOMEM;
        }
        memcpy(st->times_us, spec->times_us, (size_t)spec->n_times * sizeof(*st->times_us));
        st->n_times = spec->n_times;
    }
    *out = st;
    return 0;
}

// Enables forced-idr=1 where the encoder supports it so forced frames land on random-access/IDR boundaries
// (matching `ffmpeg -forced-idr 1`), without overriding caller-supplied options.
static int32_t kf_prepare_encoder(struct kf_state *kf, const AVCodec *codec, const char *options, AVDictionary **more) {
    if (codec == NULL || kf_is_intra_only(codec)) {
        return 0;
    }
    AVDictionary *user = NULL;
    if (options != NULL && options[0] != 0) {
        int32_t pst = parse_options(options, &user);
        if (pst != 0) {
            return pst;
        }
    }
    if (kf != NULL && (kf_dict_disables_idr(user) || kf_dict_disables_idr(*more))) {
        kf->skip_verify = 1;
    }
    int32_t st = 0;
    int user_idr = av_dict_get(user, "forced-idr", NULL, 0) != NULL ||
                   av_dict_get(user, "forced_idr", NULL, 0) != NULL ||
                   av_dict_get(*more, "forced-idr", NULL, 0) != NULL ||
                   av_dict_get(*more, "forced_idr", NULL, 0) != NULL ||
                   kf_dict_has_param(user, "x264-params", "forced-idr") ||
                   kf_dict_has_param(*more, "x264-params", "forced-idr") ||
                   kf_dict_has_param(user, "x265-params", "forced-idr") ||
                   kf_dict_has_param(*more, "x265-params", "forced-idr");
    if (!user_idr && codec->priv_class != NULL) {
        const AVClass *cls = codec->priv_class;
        if (av_opt_find(&cls, "forced-idr", NULL, 0, AV_OPT_SEARCH_FAKE_OBJ) != NULL) {
            int rc = av_dict_set(more, "forced-idr", "1", 0);
            st = rc < 0 ? status_of(rc) : 0;
        } else if (av_opt_find(&cls, "forced_idr", NULL, 0, AV_OPT_SEARCH_FAKE_OBJ) != NULL) {
            int rc = av_dict_set(more, "forced_idr", "1", 0);
            st = rc < 0 ? status_of(rc) : 0;
        }
    }
    av_dict_free(&user);
    return st;
}

static int kf_should_force(struct kf_state *kf, int64_t pts_us, int src_is_key) {
    if (kf == NULL || kf->mode == PION_FFMPEG_KF_AUTO) {
        return 0;
    }
    if (kf->mode == PION_FFMPEG_KF_SOURCE) {
        return src_is_key ? 1 : 0;
    }
    if (pts_us == AV_NOPTS_VALUE || pts_us < 0) {
        return 0;
    }
    if (kf->mode == PION_FFMPEG_KF_EVERY) {
        if (kf->interval_us <= 0) {
            return 0;
        }
        if (kf->next_idx > FAR_US / kf->interval_us) {
            return 0;
        }
        int64_t target = kf->next_idx * kf->interval_us;
        if (pts_us >= target) {
            kf->next_idx = (pts_us / kf->interval_us) + 1;
            return 1;
        }
        return 0;
    }
    if (kf->mode == PION_FFMPEG_KF_AT) {
        int forced = 0;
        while (kf->next_idx < kf->n_times && pts_us >= kf->times_us[kf->next_idx]) {
            forced = 1;
            kf->next_idx++;
        }
        return forced;
    }
    return 0;
}

static int32_t kf_note_forced(struct kf_state *kf, int64_t pts) {
    if (kf == NULL || kf->skip_verify || pts == AV_NOPTS_VALUE) {
        return 0;
    }
    if (kf->pending_len == kf->pending_cap) {
        int64_t next_cap = kf->pending_cap == 0 ? 16 : kf->pending_cap * 2;
        int64_t *grown = realloc(kf->pending_pts, (size_t)next_cap * sizeof(*grown));
        if (grown == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        kf->pending_pts = grown;
        kf->pending_cap = next_cap;
    }
    kf->pending_pts[kf->pending_len++] = pts;
    return 0;
}

static int32_t kf_mark_frame(struct kf_state *kf, AVFrame *frame, int64_t pts, int64_t pts_us, int src_key, int verify) {
    if (!kf_should_force(kf, pts_us, src_key)) {
        frame->pict_type = AV_PICTURE_TYPE_NONE;
        return 0;
    }
    if (verify) {
        int32_t rc = kf_note_forced(kf, pts);
        if (rc != 0) {
            return rc;
        }
    }
#if defined(PION_FFMPEG_TESTING)
    if (a_load64(&g_kf_ignore_enc) != 0) {
        frame->pict_type = AV_PICTURE_TYPE_NONE;
        return 0;
    }
#endif
    frame->pict_type = AV_PICTURE_TYPE_I;
    return 0;
}

// Verifies that each frame marked as a forced keyframe actually came out of the encoder with AV_PKT_FLAG_KEY.
// Catches encoders or library versions that silently ignore AV_PICTURE_TYPE_I instead of guessing by version macros.
static int32_t kf_check_packet(struct kf_state *kf, const AVCodec *codec, AVRational clock, const AVPacket *pkt) {
    if (kf == NULL || kf->skip_verify || kf->pending_len == 0 || pkt == NULL) {
        return 0;
    }
    int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    if (pts == AV_NOPTS_VALUE) {
        return 0;
    }
    for (int64_t i = 0; i < kf->pending_len; i++) {
        if (kf->pending_pts[i] != pts) {
            continue;
        }
        if (i + 1 < kf->pending_len) {
            memmove(kf->pending_pts + i, kf->pending_pts + i + 1, (size_t)(kf->pending_len - i - 1) * sizeof(*kf->pending_pts));
        }
        kf->pending_len--;
        if ((pkt->flags & AV_PKT_FLAG_KEY) == 0) {
            int64_t pts_us = av_rescale_q(pts, clock, US);
            int64_t abs_us = pts_us < 0 ? -pts_us : pts_us;
            return why_says(PION_FFMPEG_E_BAD_ARG,
                            "encoder \"%s\" did not honour forced keyframe at %s%lld.%03llds (%lld us)",
                            codec != NULL ? codec->name : "",
                            pts_us < 0 ? "-" : "",
                            (long long)(abs_us / 1000000),
                            (long long)((abs_us % 1000000) / 1000),
                            (long long)pts_us);
        }
        return 0;
    }
    return 0;
}

int32_t pion_ffmpeg_extras_keyframes(void *extras, int32_t mode, int64_t interval_us, const int64_t *times_us,
                                     int64_t n_times) {
    extras_t *x = extras;
    if (x == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (mode == PION_FFMPEG_KF_AUTO) {
        kf_spec_free(&x->kf);
        return 0;
    }
    if (mode == PION_FFMPEG_KF_EVERY) {
        if (interval_us <= 0 || interval_us > FAR_US) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    } else if (mode == PION_FFMPEG_KF_AT) {
        if (n_times <= 0 || n_times > PION_FFMPEG_MAX_KEYFRAMES || times_us == NULL) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        for (int64_t i = 0; i < n_times; i++) {
            if (times_us[i] < 0 || times_us[i] > FAR_US) {
                return PION_FFMPEG_E_BAD_ARG;
            }
        }
    } else if (mode != PION_FFMPEG_KF_SOURCE) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    kf_spec_t *spec = calloc(1, sizeof(*spec));
    if (spec == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    spec->mode = mode;
    spec->interval_us = mode == PION_FFMPEG_KF_EVERY ? interval_us : 0;
    if (mode == PION_FFMPEG_KF_AT) {
        spec->times_us = malloc((size_t)n_times * sizeof(*spec->times_us));
        if (spec->times_us == NULL) {
            free(spec);
            return PION_FFMPEG_E_NOMEM;
        }
        memcpy(spec->times_us, times_us, (size_t)n_times * sizeof(*spec->times_us));
        qsort(spec->times_us, (size_t)n_times, sizeof(*spec->times_us), kf_cmp_i64);
        int64_t unique = 0;
        for (int64_t i = 0; i < n_times; i++) {
            if (unique == 0 || spec->times_us[i] != spec->times_us[unique - 1]) {
                spec->times_us[unique++] = spec->times_us[i];
            }
        }
        spec->n_times = unique;
    }
    kf_spec_free(&x->kf);
    x->kf = spec;
    return 0;
}

#endif
