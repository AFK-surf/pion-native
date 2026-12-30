// Stream codec tags (-tag / -vtag / -atag / -stag) for Writer, Transcoder and Remuxer, plus reading a stream's
// codec tag (FourCC) on Reader and Inspector. A part of `pion_ffmpeg.c`, included once, behind `pion_ffmpeg_packets.h`.

#ifndef PION_FFMPEG_TAG_H
#define PION_FFMPEG_TAG_H

#include <errno.h>

// Parses a codec tag as FFmpeg's `-tag` does: either a non-negative 32-bit integer (decimal or 0x... hex, e.g. "0"
// to let the muxer pick its default) or a 1..4 byte FourCC string ("hvc1", "avc1", "XVID", "mp4a", "3iv2").
static int32_t tag_parse(const char *text, uint32_t *out) {
    if (text == NULL || text[0] == '\0') {
        return bsf_says(PION_FFMPEG_E_BAD_ARG, "empty codec tag");
    }
    if (text[0] >= '0' && text[0] <= '9') {
        errno = 0;
        char *end = NULL;
        unsigned long long v = strtoull(text, &end, 0);
        if (end != text && *end == '\0') {
            if (errno == ERANGE || v > UINT32_MAX) {
                return bsf_says(PION_FFMPEG_E_BAD_ARG, "codec tag '%s' is out of 32-bit range", bsf_name(text).s);
            }
            *out = (uint32_t)v;
            return 0;
        }
    }
    size_t len = strlen(text);
    if (len > 4u) {
        return bsf_says(PION_FFMPEG_E_BAD_ARG, "'%s' is no codec tag (give 1..4 characters such as 'hvc1' or a 32-bit number)",
                        bsf_name(text).s);
    }
    uint32_t v = 0;
    for (size_t i = 0; i < len; i++) {
        v |= (uint32_t)(unsigned char)text[i] << (8u * (unsigned)i);
    }
    *out = v;
    return 0;
}

// Applies caller-specified codec tags to `out`'s streams before the output file is created.
static int32_t tags_put(AVFormatContext *out, const bsf_rules_t *rules) {
    for (int k = 0; k < rules->n; k++) {
        int fits = 0;
        for (unsigned i = 0; i < out->nb_streams; i++) {
            const AVStream *st = out->streams[i];
            fits |= !is_cover(st) && st->codecpar->codec_type != AVMEDIA_TYPE_ATTACHMENT &&
                    bsf_fits(&rules->at[k], st->codecpar->codec_type, marks_nth(out, i), (int)i);
        }
        if (!fits) {
            return bsf_says(PION_FFMPEG_E_NO_STREAM, "no stream of the new file is '%s', which the codec tag '%s' is for",
                            bsf_name(rules->at[k].spec).s, bsf_name(rules->at[k].filters).s);
        }
    }
    for (unsigned i = 0; i < out->nb_streams; i++) {
        AVStream *st = out->streams[i];
        if (is_cover(st) || st->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT) {
            continue;
        }
        const bsf_rule_t *r = bsf_rule(rules, st->codecpar->codec_type, marks_nth(out, i), (int)i);
        if (r == NULL) {
            continue;
        }
        uint32_t tag_val = 0;
        int32_t rc = tag_parse(r->filters, &tag_val);
        if (rc != 0) {
            return rc;
        }
        if (tag_val != 0 && out->oformat->codec_tag != NULL) {
            unsigned int other = 0;
            if (av_codec_get_id(out->oformat->codec_tag, tag_val) != st->codecpar->codec_id &&
                av_codec_get_tag2(out->oformat->codec_tag, st->codecpar->codec_id, &other) &&
                other != tag_val) {
                return bsf_says(PION_FFMPEG_E_CONTAINER, "the format %s does not take codec tag '%s' for %s (stream %u)",
                                out->oformat->name, bsf_name(r->filters).s, avcodec_get_name(st->codecpar->codec_id), i);
            }
        }
        st->codecpar->codec_tag = tag_val;
    }
    return 0;
}

// Sets the encoder's codec_tag before avcodec_open2 (e.g. rawvideo needs 'yuv2' / 'b64a' at init time).
static int32_t tag_for_encoder(const void *extras, enum AVMediaType type, int nth, int index, unsigned int *out) {
    const extras_t *x = extras;
    if (x == NULL || x->tags == NULL) {
        return 0;
    }
    const bsf_rule_t *r = bsf_rule(x->tags, type, nth, index);
    if (r == NULL) {
        return 0;
    }
    uint32_t v = 0;
    int32_t rc = tag_parse(r->filters, &v);
    if (rc == 0) {
        *out = v;
    }
    return rc;
}

int32_t pion_ffmpeg_extras_tag(void *extras, const char *spec, int64_t spec_len, const char *tag, int64_t tag_len) {
    extras_t *x = extras;
    if (x == NULL || !is_text(spec, spec_len) || !is_text(tag, tag_len)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (x->tags == NULL && (x->tags = calloc(1, sizeof(*x->tags))) == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (x->tags->n == COPY_MAX_STREAMS) {
        return PION_FFMPEG_E_LIMIT;
    }
    bsf_rule_t *more = realloc(x->tags->at, ((size_t)x->tags->n + 1u) * sizeof(*more));
    if (more == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    x->tags->at = more;
    bsf_rule_t *r = &more[x->tags->n];
    memset(r, 0, sizeof(*r));
    r->spec = av_strdup(spec);
    r->filters = av_strdup(tag);
    uint32_t parsed = 0;
    int32_t st = r->spec == NULL || r->filters == NULL ? PION_FFMPEG_E_NOMEM
                 : !bsf_spec(r) ? bsf_says(PION_FFMPEG_E_BAD_ARG, "'%s' does not say which streams: v, a, s, a:1, 2 or nothing for all",
                                           bsf_name(spec).s)
                                : tag_parse(tag, &parsed);
    if (st != 0) {
        av_freep(&r->spec);
        av_freep(&r->filters);
        return st;
    }
    x->tags->n++;
    return 0;
}

static int64_t codec_tag_of_fmt(const AVFormatContext *fmt, int32_t index, uint8_t **out) {
    if (index < 0 || (unsigned)index >= fmt->nb_streams) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    uint32_t tag = fmt->streams[index]->codecpar->codec_tag;
    if (tag == 0 || tag == AVI_MET) {
        *out = NULL;
        return 0;
    }
    char buf[AV_FOURCC_MAX_STRING_SIZE];
    av_fourcc_make_string(buf, tag);
    AVBPrint text;
    av_bprint_init(&text, 0, INT32_MAX);
    put_text(&text, buf);
    return give_text(&text, out);
}

int64_t pion_ffmpeg_reader_codec_tag(int64_t h, int32_t index, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = codec_tag_of_fmt(((const reader_t *)s->obj)->fmt, index, out);
    release(s);
    return n;
}

int64_t pion_ffmpeg_inspect_codec_tag(int64_t h, int32_t index, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_INSPECT);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    int64_t n = codec_tag_of_fmt(((const inspect_t *)s->obj)->r->fmt, index, out);
    release(s);
    return n;
}

#endif
