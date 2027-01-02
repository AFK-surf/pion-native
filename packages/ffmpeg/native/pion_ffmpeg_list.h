// Capability lists: demuxers, muxers, filters, pixel formats, sample formats, channel layouts and hardware accelerators
// known to the linked FFmpeg build and allowed by this package. A part of `pion_ffmpeg.c`, included once at its end.

#ifndef PION_FFMPEG_LIST_H
#define PION_FFMPEG_LIST_H

typedef struct {
    char **items;
    size_t n;
    size_t cap;
    int oom;
} list_buf_t;

static void list_free(list_buf_t *b) {
    for (size_t i = 0; i < b->n; i++) {
        free(b->items[i]);
    }
    free(b->items);
    b->items = NULL;
    b->n = 0;
    b->cap = 0;
}

static void list_add_n(list_buf_t *b, const char *s, size_t len) {
    if (b->oom || s == NULL || len == 0) {
        return;
    }
    if (b->n == b->cap) {
        size_t next = b->cap == 0 ? 64u : b->cap * 2u;
        char **p = (char **)realloc(b->items, next * sizeof(char *));
        if (p == NULL) {
            b->oom = 1;
            return;
        }
        b->items = p;
        b->cap = next;
    }
    char *copy = (char *)malloc(len + 1u);
    if (copy == NULL) {
        b->oom = 1;
        return;
    }
    memcpy(copy, s, len);
    copy[len] = '\0';
    b->items[b->n++] = copy;
}

static void list_add(list_buf_t *b, const char *s) {
    if (s != NULL && s[0] != '\0') {
        list_add_n(b, s, strlen(s));
    }
}

static int list_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int list_demuxer_blocked_name(const char *name) {
    if (strcmp(name, "avisynth") == 0 || (!DASH_ASKS && strcmp(name, "dash") == 0)) {
        return 1;
    }
#if !defined(__EMSCRIPTEN__)
    if (input_rule(INPUT_FORMATS, FF_ARRAY_ELEMS(INPUT_FORMATS), name) != NULL) {
        return 1;
    }
#else
    static const char *const blocked[] = {"rtsp", "rtp", "sdp", "sap", "dvdvideo", "vapoursynth"};
    for (size_t i = 0; i < FF_ARRAY_ELEMS(blocked); i++) {
        if (strcmp(name, blocked[i]) == 0) {
            return 1;
        }
    }
#endif
    return 0;
}

static int list_demuxer_allowed(const AVInputFormat *f) {
    if (f == NULL || f->name == NULL || f->name[0] == '\0') {
        return 0;
    }
    if (f->priv_class != NULL && AV_IS_INPUT_DEVICE(f->priv_class->category)) {
        return 0;
    }
    if ((f->flags & AVFMT_NOFILE) != 0 && strcmp(f->name, "image2") != 0) {
        return 0;
    }
    return !list_demuxer_blocked_name(f->name);
}

static int list_muxer_allowed(const AVOutputFormat *f) {
    if (f == NULL || f->name == NULL || f->name[0] == '\0') {
        return 0;
    }
    if (f->priv_class != NULL && AV_IS_OUTPUT_DEVICE(f->priv_class->category)) {
        return 0;
    }
#if !defined(__EMSCRIPTEN__)
    return opens_by_asking(f) || stays_local(f) || strcmp(f->name, "tee") == 0 || strcmp(f->name, "rtsp") == 0;
#else
    if ((f->flags & AVFMT_NOFILE) == 0) {
        return 1;
    }
    static const char *const ok[] = {"hls", "segment", "stream_segment,ssegment", "image2", "dash", "null",
                                     "smoothstreaming", "hds", "webm_chunk"};
    for (size_t i = 0; i < FF_ARRAY_ELEMS(ok); i++) {
        if (strcmp(f->name, ok[i]) == 0) {
            return 1;
        }
    }
    return 0;
#endif
}

static void list_add_csv(list_buf_t *b, const char *csv, int check_demuxer) {
    const char *p = csv;
    while (*p != '\0' && !b->oom) {
        const char *comma = strchr(p, ',');
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        if (len > 0) {
            int skip = 0;
            if (check_demuxer && len < 64u) {
                char tmp[64];
                memcpy(tmp, p, len);
                tmp[len] = '\0';
                skip = list_demuxer_blocked_name(tmp);
            }
            if (!skip) {
                list_add_n(b, p, len);
            }
        }
        if (comma == NULL) {
            break;
        }
        p = comma + 1;
    }
}

static int64_t list_pack(list_buf_t *b, uint8_t **out) {
    *out = NULL;
    if (b->oom) {
        list_free(b);
        return PION_FFMPEG_E_NOMEM;
    }
    if (b->n == 0) {
        list_free(b);
        return 0;
    }
    qsort(b->items, b->n, sizeof(char *), list_cmp);
    size_t total = 0;
    size_t unique = 0;
    for (size_t i = 0; i < b->n; i++) {
        if (unique == 0 || strcmp(b->items[i], b->items[unique - 1u]) != 0) {
            b->items[unique++] = b->items[i];
            total += strlen(b->items[i]) + 1u;
        } else {
            free(b->items[i]);
            b->items[i] = NULL;
        }
    }
    b->n = unique;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (buf == NULL) {
        list_free(b);
        return PION_FFMPEG_E_NOMEM;
    }
    size_t at = 0;
    for (size_t i = 0; i < b->n; i++) {
        size_t len = strlen(b->items[i]) + 1u;
        memcpy(buf + at, b->items[i], len);
        at += len;
    }
    list_free(b);
    *out = buf;
    return (int64_t)total;
}

int64_t pion_ffmpeg_list(int32_t kind, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    list_buf_t b = {0};
    switch (kind) {
    case PION_FFMPEG_LIST_DEMUXERS: {
        void *at = NULL;
        for (const AVInputFormat *f; (f = av_demuxer_iterate(&at)) != NULL;) {
            if (list_demuxer_allowed(f)) {
                list_add_csv(&b, f->name, 1);
            }
        }
        break;
    }
    case PION_FFMPEG_LIST_MUXERS: {
        void *at = NULL;
        for (const AVOutputFormat *f; (f = av_muxer_iterate(&at)) != NULL;) {
            if (list_muxer_allowed(f)) {
                list_add_csv(&b, f->name, 0);
            }
        }
        break;
    }
    case PION_FFMPEG_LIST_FILTERS: {
        for (size_t i = 0; i < COUNT(ALLOWED); i++) {
            if (avfilter_get_by_name(ALLOWED[i]) != NULL) {
                list_add(&b, ALLOWED[i]);
            }
        }
        for (size_t i = 0; i < COUNT(READERS); i++) {
            if (avfilter_get_by_name(READERS[i]) != NULL) {
                list_add(&b, READERS[i]);
            }
        }
        break;
    }
    case PION_FFMPEG_LIST_PIXEL_FORMATS: {
        for (const AVPixFmtDescriptor *d = NULL; (d = av_pix_fmt_desc_next(d)) != NULL;) {
            list_add(&b, d->name);
        }
        break;
    }
    case PION_FFMPEG_LIST_SAMPLE_FORMATS: {
        for (int i = 0; i < AV_SAMPLE_FMT_NB; i++) {
            list_add(&b, av_get_sample_fmt_name((enum AVSampleFormat)i));
        }
        break;
    }
    case PION_FFMPEG_LIST_CHANNEL_LAYOUTS: {
        void *at = NULL;
        char name[64];
        for (const AVChannelLayout *l; (l = av_channel_layout_standard(&at)) != NULL;) {
            if (av_channel_layout_describe(l, name, sizeof(name)) > 0) {
                list_add(&b, name);
            }
        }
        break;
    }
    case PION_FFMPEG_LIST_HWACCELS: {
        for (enum AVHWDeviceType t = AV_HWDEVICE_TYPE_NONE;
             (t = av_hwdevice_iterate_types(t)) != AV_HWDEVICE_TYPE_NONE;) {
            if (!IS_OURS || t != AV_HWDEVICE_TYPE_CUDA || has_nvidia()) {
                list_add(&b, av_hwdevice_get_type_name(t));
            }
        }
        break;
    }
    case PION_FFMPEG_LIST_DISPOSITIONS: {
        for (int bit = 0; bit < 31; bit++) {
            list_add(&b, av_disposition_to_string(1 << bit));
        }
        break;
    }
    case PION_FFMPEG_LIST_COLORS: {
        for (int i = 0;; i++) {
            const char *name = av_get_known_color_name(i, NULL);
            if (name == NULL) {
                break;
            }
            list_add(&b, name);
        }
        break;
    }
    default:
        return PION_FFMPEG_E_BAD_ARG;
    }
    return list_pack(&b, out);
}

#endif
