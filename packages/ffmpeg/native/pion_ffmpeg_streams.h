// What a file says of its streams besides their data: how each is marked (FFmpeg's dispositions), files inside
// (Matroska's attachments, fonts as a rule), and the timecode of a film that begins later than its source. A part of
// `pion_ffmpeg.c`, included once, at its end and behind `pion_ffmpeg_bsf.h`, whose words for streams and errors it uses.

#ifndef PION_FFMPEG_STREAMS_H
#define PION_FFMPEG_STREAMS_H

#include <libavutil/timecode.h>

// ---------------------------------------------------------------------------------------------
// Dispositions
// ---------------------------------------------------------------------------------------------

// What a stream is, not what somebody says of it.
#define MARKS_FIXED (AV_DISPOSITION_ATTACHED_PIC | AV_DISPOSITION_TIMED_THUMBNAILS | AV_DISPOSITION_STILL_IMAGE)

#define MARKS_HARD (AV_DISPOSITION_HEARING_IMPAIRED | AV_DISPOSITION_VISUAL_IMPAIRED)
#define MARKS_WEBVTT (AV_DISPOSITION_CAPTIONS | AV_DISPOSITION_DESCRIPTIONS | AV_DISPOSITION_METADATA)
#define MARKS_SPOKEN (AV_DISPOSITION_DUB | AV_DISPOSITION_ORIGINAL)
#define MARKS_MKV (AV_DISPOSITION_DEFAULT | AV_DISPOSITION_FORCED | AV_DISPOSITION_DUB | AV_DISPOSITION_ORIGINAL | \
                   AV_DISPOSITION_COMMENT | MARKS_HARD)
#define MARKS_MP4 (AV_DISPOSITION_DEFAULT | AV_DISPOSITION_FORCED | AV_DISPOSITION_DUB | AV_DISPOSITION_COMMENT | \
                   MARKS_HARD | AV_DISPOSITION_CAPTIONS | AV_DISPOSITION_DESCRIPTIONS)

// Which ones come back out of a file, in every FFmpeg supported: all others a muxer drops without a word. The first row
// that fits counts. `apart`: of these a stream keeps one, and with two some drop both. `test_marks_table` writes and reads
// each, and every two of them.
static const struct {
    const char *muxer;
    enum AVMediaType type;  // UNKNOWN: any
    int holds, apart;
} MARKS[] = {
    {"matroska", AVMEDIA_TYPE_SUBTITLE, MARKS_MKV | AV_DISPOSITION_DESCRIPTIONS, MARKS_SPOKEN},
    {"matroska", AVMEDIA_TYPE_UNKNOWN, MARKS_MKV, MARKS_SPOKEN},
    {"webm", AVMEDIA_TYPE_SUBTITLE, AV_DISPOSITION_DEFAULT | AV_DISPOSITION_FORCED | MARKS_WEBVTT, MARKS_WEBVTT},
    {"webm", AVMEDIA_TYPE_UNKNOWN, AV_DISPOSITION_DEFAULT | AV_DISPOSITION_FORCED, 0},
    {"mp4", AVMEDIA_TYPE_UNKNOWN, MARKS_MP4, 0},
    {"mov", AVMEDIA_TYPE_UNKNOWN, AV_DISPOSITION_DEFAULT, 0},
    {"ipod", AVMEDIA_TYPE_UNKNOWN, AV_DISPOSITION_DEFAULT, 0},
    {"3gp", AVMEDIA_TYPE_UNKNOWN, AV_DISPOSITION_DEFAULT, 0},
    {"3g2", AVMEDIA_TYPE_UNKNOWN, AV_DISPOSITION_DEFAULT, 0},
    {"mpegts", AVMEDIA_TYPE_AUDIO, MARKS_HARD | AV_DISPOSITION_CLEAN_EFFECTS, MARKS_HARD | AV_DISPOSITION_CLEAN_EFFECTS},
    {"nut", AVMEDIA_TYPE_UNKNOWN, AV_DISPOSITION_DEFAULT | AV_DISPOSITION_DUB | AV_DISPOSITION_ORIGINAL | AV_DISPOSITION_COMMENT |
                                      AV_DISPOSITION_LYRICS | AV_DISPOSITION_KARAOKE,
     0},
};

static int marks_held(const AVOutputFormat *of, enum AVMediaType type, int *apart) {
    *apart = 0;
    for (size_t i = 0; i < sizeof(MARKS) / sizeof(MARKS[0]); i++) {
        if (av_match_name(MARKS[i].muxer, of->name) &&
            (MARKS[i].type == AVMEDIA_TYPE_UNKNOWN || MARKS[i].type == type)) {
            *apart = MARKS[i].apart;
            return MARKS[i].holds;
        }
    }
    return 0;
}

// Reads `text` as FFmpeg's `-disposition` does: names joined by `+`, or behind a sign what to add to those there are and
// to take away. `*asked` gets those that the caller wants to be there.
static int32_t marks_read(const char *text, int have, int *marks, int *asked) {
    const char *p = text;
    int now = *p == '+' || *p == '-' ? have : have & MARKS_FIXED;
    *asked = 0;
    do {
        int less = *p == '-';
        p += *p == '-' || *p == '+';
        char name[32];
        size_t n = strcspn(p, "+-");
        av_strlcpy(name, p, FFMIN(n + 1u, sizeof(name)));
        int mark = strcmp(name, "0") == 0 ? 0 : n < sizeof(name) ? av_disposition_from_string(name) : -1;
        if (mark < 0) {
            return bsf_says(PION_FFMPEG_E_MARK, "'%s' is no disposition, in '%s'", name, bsf_name(text).s);
        }
        if ((mark & MARKS_FIXED) != 0) {
            return bsf_says(PION_FFMPEG_E_MARK, "'%s' cannot be given: it is what a stream is; for a picture use the metadata's cover",
                            name);
        }
        now = less ? now & ~mark : now | mark;
        *asked = less ? *asked & ~mark : *asked | mark;
        p += n;
    } while (*p != 0);
    *marks = now;
    return 0;
}

// The how manieth of its type a stream of the output is. Covers do not count.
static int marks_nth(const AVFormatContext *out, unsigned index) {
    int nth = 0;
    for (unsigned i = 0; i < index; i++) {
        nth += out->streams[i]->codecpar->codec_type == out->streams[index]->codecpar->codec_type && !is_cover(out->streams[i]);
    }
    return nth;
}

// Marks the output's streams, all of which are there but the attachments.
static int32_t marks_put(AVFormatContext *out, const bsf_rules_t *rules) {
    for (int k = 0; k < rules->n; k++) {
        int fits = 0;
        for (unsigned i = 0; i < out->nb_streams; i++) {
            const AVStream *st = out->streams[i];
            fits |= !is_cover(st) && st->codecpar->codec_type != AVMEDIA_TYPE_ATTACHMENT &&
                    bsf_fits(&rules->at[k], st->codecpar->codec_type, marks_nth(out, i), (int)i);
        }
        if (!fits) {
            return bsf_says(PION_FFMPEG_E_MARK_STREAM, "no stream of the new file is '%s', which the dispositions '%s' are for",
                            bsf_name(rules->at[k].spec).s, bsf_name(rules->at[k].filters).s);
        }
    }
    for (unsigned i = 0; i < out->nb_streams; i++) {
        AVStream *st = out->streams[i];
        if (is_cover(st) || st->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT) {
            continue;
        }
        const bsf_rule_t *r = bsf_rule(rules, st->codecpar->codec_type, marks_nth(out, i), (int)i);
        int asked = 0, marks = 0;
        int32_t rc = r == NULL ? 0 : marks_read(r->filters, st->disposition, &marks, &asked);
        if (r == NULL || rc != 0) {
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        int apart, lost = asked & ~marks_held(out->oformat, st->codecpar->codec_type, &apart);
        if (lost != 0) {
            const char *name = av_disposition_to_string(lost & -lost);
            return bsf_says(PION_FFMPEG_E_MARK_FORMAT, "the format %s does not keep the disposition '%s' of stream %u (%s)",
                            out->oformat->name, name == NULL ? "?" : name, i, av_get_media_type_string(st->codecpar->codec_type));
        }
        int one = asked & marks & apart, other = marks & apart & ~(one & -one);
        if (one != 0 && other != 0) {
            const char *a = av_disposition_to_string(one & -one), *b = av_disposition_to_string(other & -other);
            return bsf_says(PION_FFMPEG_E_MARK_FORMAT, "the format %s keeps only one of the dispositions '%s' and '%s' of stream %u (%s)",
                            out->oformat->name, a == NULL ? "?" : a, b == NULL ? "?" : b, i,
                            av_get_media_type_string(st->codecpar->codec_type));
        }
        st->disposition = marks;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Attachments
// ---------------------------------------------------------------------------------------------

typedef struct attached {
    AVDictionary *tags; // `filename` and `mimetype` among them
    uint8_t *data;      // av_malloc, padded
    int size;
    enum AVCodecID codec;
    int source; // stream of the first input, or -1
} attached_t;

struct extras {
    bsf_rules_t *marks;
    bsf_rules_t *tags; // stream codec tags (-tag / -vtag / -atag / -stag)
    struct kf_spec *kf;
    attached_t *files;
    int n;
    int64_t bytes;
    int display_set; // non-zero when display_rot or display_mir was requested
    int display_rot; // -1 = keep, else 0 / 90 / 180 / 270
    int display_mir; // -1 = keep, else 0 / 1
};

static int32_t tags_put(AVFormatContext *out, const bsf_rules_t *rules);
static int32_t display_put(AVFormatContext *out, const extras_t *x);
static int display_has_spec(const extras_t *x);

static void attached_clear(attached_t *f) {
    av_dict_free(&f->tags);
    av_freep(&f->data);
}

static void extras_free(extras_t **extras) {
    extras_t *x = *extras;
    if (x != NULL) {
        for (int i = 0; i < x->n; i++) {
            attached_clear(&x->files[i]);
        }
        free(x->files);
        bsf_forget(&x->marks);
        bsf_forget(&x->tags);
        kf_spec_free(&x->kf);
    }
    free(x);
    *extras = NULL;
}

static const char *tag_of(const AVDictionary *tags, const char *name) {
    const AVDictionaryEntry *e = av_dict_get(tags, name, NULL, 0);
    return e == NULL ? "" : e->value;
}

static int holds_files(const AVOutputFormat *of) { return av_match_name("matroska", of->name); }

// Copies `data` in. A file that is there already, by name and by every byte, stays the only one. `tags` go over.
static int32_t extras_attach(extras_t *x, AVDictionary **tags, const uint8_t *data, int64_t size, enum AVCodecID codec, int source) {
    const char *name = tag_of(*tags, "filename");
    for (int i = 0; i < x->n; i++) {
        const attached_t *f = &x->files[i];
        if (f->size == size && strcmp(tag_of(f->tags, "filename"), name) == 0 && memcmp(f->data, data, (size_t)size) == 0) {
            return 0;
        }
    }
    if (x->n == PION_FFMPEG_MAX_ATTACHMENTS) {
        return bsf_says(PION_FFMPEG_E_ATTACHED_LIMIT, "the attachment '%s' is one too many: at most %d go into a file", bsf_name(name).s,
                        PION_FFMPEG_MAX_ATTACHMENTS);
    }
    if (size > PION_FFMPEG_MAX_ATTACHED - x->bytes) {
        return bsf_says(PION_FFMPEG_E_ATTACHED_LIMIT, "the attachment '%s' has %" PRId64 " bytes: with the %" PRId64
                        " before it that is more than the %" PRId64 " that go into a file",
                        bsf_name(name).s, size, x->bytes, PION_FFMPEG_MAX_ATTACHED);
    }
    attached_t *more = realloc(x->files, ((size_t)x->n + 1u) * sizeof(*more));
    if (more == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    x->files = more;
    attached_t f = {*tags, av_mallocz((size_t)size + AV_INPUT_BUFFER_PADDING_SIZE), (int)size, codec, source};
    if (f.data == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    memcpy(f.data, data, (size_t)size);
    *tags = NULL;
    x->files[x->n++] = f;
    x->bytes += size;
    return 0;
}

// Keeps the attachment `st` of an input for the output. 1: it is none that can be written again.
static int32_t files_take(const AVOutputFormat *of, extras_t **extras, const AVStream *st, int source) {
    const AVCodecParameters *par = st->codecpar;
    if (par->codec_type != AVMEDIA_TYPE_ATTACHMENT || par->extradata_size <= 0 || !holds_files(of) ||
        av_dict_get(st->metadata, "filename", NULL, 0) == NULL || av_dict_get(st->metadata, "mimetype", NULL, 0) == NULL) {
        return 1;
    }
    if (*extras == NULL && (*extras = calloc(1, sizeof(**extras))) == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    AVDictionary *tags = NULL;
    int rc = av_dict_copy(&tags, st->metadata, 0);
    int32_t status = rc < 0 ? PION_FFMPEG_E_NOMEM
                            : extras_attach(*extras, &tags, par->extradata, par->extradata_size, par->codec_id, source);
    av_dict_free(&tags);
    return status;
}

// Keeps all of an input. `first`: its streams have numbers that the caller knows.
static int32_t files_from(remux_t *m, const reader_t *r, int first) {
    int32_t st = 0;
    for (unsigned i = 0; m->which == PION_FFMPEG_COPY_ALL && st >= 0 && i < r->fmt->nb_streams; i++) {
        st = files_take(m->fmt->oformat, &m->extras, r->fmt->streams[i], first ? (int)i : -1);
    }
    return st < 0 ? st : 0;
}

static int32_t files_put(AVFormatContext *out, extras_t *x) {
    if (x->n > 0 && !holds_files(out->oformat)) {
        return bsf_says(PION_FFMPEG_E_ATTACHED, "the format %s holds no attachments, so not '%s' either: Matroska does", out->oformat->name,
                        bsf_name(tag_of(x->files[0].tags, "filename")).s);
    }
    for (int i = 0; i < x->n; i++) {
        attached_t *f = &x->files[i];
        AVStream *to = avformat_new_stream(out, NULL);
        if (to == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        AVCodecParameters *par = to->codecpar;
        par->codec_type = AVMEDIA_TYPE_ATTACHMENT;
        par->codec_id = f->codec;
        par->extradata = f->data; // its own from here on
        par->extradata_size = f->size;
        to->metadata = f->tags;
        f->data = NULL;
        f->tags = NULL;
    }
    return 0;
}

// Everything, once the output has its other streams and before it is created.
static int32_t extras_put(AVFormatContext *out, extras_t *x) {
    int32_t st = x != NULL && x->marks != NULL ? marks_put(out, x->marks) : 0;
    st = st != 0 || x == NULL || x->tags == NULL ? st : tags_put(out, x->tags);
    st = st != 0 || x == NULL ? st : display_put(out, x);
    return st != 0 || x == NULL ? st : files_put(out, x);
}

// The stream of the first input that the `index`th attachment is which came from there, or -1.
static int files_source(const extras_t *x, int index) {
    for (int i = 0; x != NULL && i < x->n; i++) {
        if (x->files[i].source >= 0 && index-- == 0) {
            return x->files[i].source;
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------------------------
// Timecode
// ---------------------------------------------------------------------------------------------

// Moves the time in `tags` by `frames`, round the clock; those of NTSC that drop numbers do so. What is no time stays.
static int clock_move(AVDictionary **tags, AVRational rate, int64_t frames) {
    AVTimecode tc;
    char text[AV_TIMECODE_STR_SIZE];
    const AVDictionaryEntry *e = av_dict_get(*tags, "timecode", NULL, 0);
    int hh, mm, ss, ff, end = 0;
    char dot;
    if (e == NULL || frames == 0 || sscanf(e->value, "%2d:%2d:%2d%c%3d%n", &hh, &mm, &ss, &dot, &ff, &end) != 5 || e->value[end] != 0 ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59 || ff < 0 || av_timecode_init_from_string(&tc, rate, e->value, NULL) < 0) {
        return 0;
    }
    int64_t fps = tc.fps, day = 86400 * fps - ((tc.flags & AV_TIMECODE_FLAG_DROPFRAME) != 0 ? 2592 * (fps / 30) : 0);
    int64_t at = (tc.start + frames % day) % day;
    tc.start = 0;
    return av_dict_set(tags, e->key, av_timecode_make_string(&tc, text, (int)(at < 0 ? at + day : at)), 0);
}

static int64_t begins_us(const reader_t *r, const AVStream *st) {
    return st->start_time == AV_NOPTS_VALUE ? 0 : near_us(st->start_time, st->time_base) - r->start_us;
}

// The output begins with the picture `at_us` (rel) of the first input, whose timecode is that of its own beginning. FFmpeg
// leaves it as it was.
static int clocks_move(remux_t *m, const reader_t *r, int64_t at_us) {
    const AVStream *video = NULL, *clock = NULL; // a track of MOV and MP4 for it alone, with a rate of its own
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        const AVStream *st = r->fmt->streams[i];
        if (video == NULL && st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !is_cover(st)) {
            video = st;
        }
        if (clock == NULL && st->codecpar->codec_tag == MKTAG('t', 'm', 'c', 'd')) {
            clock = st;
        }
    }
    if (video == NULL && clock == NULL) {
        return 0;
    }
    AVRational rate = clock != NULL ? clock->avg_frame_rate : (AVRational){0, 1};
    if ((rate.num <= 0 || rate.den <= 0) && video != NULL) {
        rate = video->avg_frame_rate.num > 0 && video->avg_frame_rate.den > 0 ? video->avg_frame_rate : video->r_frame_rate;
    }
    int64_t zero = begins_us(r, video != NULL ? video : clock), late = clock != NULL ? zero - begins_us(r, clock) : 0;
    // At most 1000 a second, so that neither count below comes near what 64 bits hold.
    if (rate.num <= 0 || rate.den <= 0 || av_cmp_q(rate, (AVRational){1000, 1}) > 0 || is_far(zero) || is_far(late)) {
        return 0;
    }
    // Between the pictures the number is that of the one before: where the first picture comes half a one behind its clock,
    // it still has the clock's first number. 1 ms: times are rounded.
    int64_t frames = av_rescale(at_us - zero, rate.num, (int64_t)rate.den * 1000000) +
                     av_rescale_rnd(late + 1000, rate.num, (int64_t)rate.den * 1000000, AV_ROUND_DOWN);
    int rc = m->own ? 0 : clock_move(&m->fmt->metadata, rate, frames);
    for (int i = 0; rc >= 0 && i < m->n_lanes; i++) {
        rc = clock_move(&m->fmt->streams[i]->metadata, rate, frames);
    }
    return rc;
}

// ---------------------------------------------------------------------------------------------
// What the program calls
// ---------------------------------------------------------------------------------------------

int64_t pion_ffmpeg_reader_marks(int64_t h, int32_t index, uint8_t **out) {
    if (out == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    int64_t n = PION_FFMPEG_E_BAD_ARG;
    if (index >= 0 && (unsigned)index < r->fmt->nb_streams) {
        AVBPrint text;
        av_bprint_init(&text, 0, INT32_MAX);
        for (int bit = 0; bit < 31; bit++) {
            const char *name = (r->fmt->streams[index]->disposition & 1 << bit) == 0 ? NULL : av_disposition_to_string(1 << bit);
            if (name != NULL) {
                put_text(&text, name);
            }
        }
        n = give_text(&text, out);
    }
    release(s);
    return n;
}

int64_t pion_ffmpeg_reader_attached(int64_t h, int32_t index, int64_t most, uint8_t **out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (most < 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    const AVStream *st = index >= 0 && (unsigned)index < r->fmt->nb_streams ? r->fmt->streams[index] : NULL;
    int64_t n = PION_FFMPEG_E_NO_STREAM;
    if (st != NULL && st->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT) {
        n = st->codecpar->extradata_size;
        if (out != NULL && n > most) {
            n = bsf_says(PION_FFMPEG_E_ATTACHED_LIMIT, "the attachment '%s' has %" PRId64 " bytes, more than the %" PRId64 " allowed",
                         bsf_name(tag_of(st->metadata, "filename")).s, n, most);
        } else if (out != NULL) {
            *out = malloc((size_t)n + 1u);
            if (*out != NULL && n > 0) {
                memcpy(*out, st->codecpar->extradata, (size_t)n);
            }
            n = *out == NULL ? PION_FFMPEG_E_NOMEM : n;
        }
    }
    release(s);
    return n;
}

void *pion_ffmpeg_extras_new(void) { return calloc(1, sizeof(extras_t)); }

void pion_ffmpeg_extras_free(void *extras) {
    extras_t *x = extras;
    extras_free(&x);
}

int32_t pion_ffmpeg_extras_mark(void *extras, const char *spec, int64_t spec_len, const char *marks, int64_t marks_len) {
    extras_t *x = extras;
    if (x == NULL || !is_text(spec, spec_len) || !is_text(marks, marks_len)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (x->marks == NULL && (x->marks = calloc(1, sizeof(*x->marks))) == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (x->marks->n == COPY_MAX_STREAMS) {
        return PION_FFMPEG_E_LIMIT;
    }
    bsf_rule_t *more = realloc(x->marks->at, ((size_t)x->marks->n + 1u) * sizeof(*more));
    if (more == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    x->marks->at = more;
    bsf_rule_t *r = &more[x->marks->n]; // counts only once it is known to be good
    memset(r, 0, sizeof(*r));
    r->spec = av_strdup(spec);
    r->filters = av_strdup(marks);
    int now = 0, asked = 0;
    int32_t st = r->spec == NULL || r->filters == NULL ? PION_FFMPEG_E_NOMEM
                 : !bsf_spec(r) ? bsf_says(PION_FFMPEG_E_MARK_STREAM, "'%s' does not say which streams: v, a, s, a:1, 2 or nothing for all",
                                           bsf_name(spec).s)
                                : marks_read(marks, 0, &now, &asked);
    if (st != 0) {
        av_freep(&r->spec);
        av_freep(&r->filters);
        return st;
    }
    x->marks->n++;
    return 0;
}

// The kinds that players look for: older ones know the newer names (`font/ttf`) no more than old FFmpegs do.
static const struct {
    const char *ending, *mime;
} KINDS[] = {
    {".ttf", "application/x-truetype-font"},
    {".ttc", "application/x-truetype-font"},
    {".otf", "application/vnd.ms-opentype"},
    {".otc", "application/vnd.ms-opentype"},
};

int32_t pion_ffmpeg_extras_attach(void *extras, const char *name, int64_t name_len, const char *mime, int64_t mime_len,
                                  const uint8_t *data, int64_t len) {
    if (extras == NULL || !is_text(name, name_len) || !is_text(mime, mime_len) || len < 0 || (data == NULL && len > 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (name_len == 0) {
        return bsf_says(PION_FFMPEG_E_ATTACHED, "an attachment without a name");
    }
    if (len == 0) {
        return bsf_says(PION_FFMPEG_E_ATTACHED, "the attachment '%s' is empty", bsf_name(name).s);
    }
    for (size_t i = 0; mime[0] == 0 && i < sizeof(KINDS) / sizeof(KINDS[0]); i++) {
        size_t n = strlen(KINDS[i].ending);
        if ((size_t)name_len > n && av_strcasecmp(name + name_len - n, KINDS[i].ending) == 0) {
            mime = KINDS[i].mime;
        }
    }
    if (mime[0] == 0) {
        return bsf_says(PION_FFMPEG_E_ATTACHED, "the attachment '%s' needs a MIME type: its name does not end like a font's", bsf_name(name).s);
    }
    AVDictionary *tags = NULL;
    int rc = av_dict_set(&tags, "filename", name, 0);
    rc = rc < 0 ? rc : av_dict_set(&tags, "mimetype", mime, 0);
    int32_t st = rc < 0 ? PION_FFMPEG_E_NOMEM : extras_attach(extras, &tags, data, len, AV_CODEC_ID_NONE, -1);
    av_dict_free(&tags);
    return st;
}

int32_t pion_ffmpeg_remux_extras(int64_t h, void *extras) {
    extras_t *x = extras;
    if (x == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (kf_has_spec(x)) {
        extras_free(&x);
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    int32_t st = s == NULL ? PION_FFMPEG_E_BAD_HANDLE : 0;
    if (s != NULL) {
        remux_t *m = s->obj;
        st = m->over || m->header || m->n_clips == 0 || m->given ? PION_FFMPEG_E_STATE : 0;
        m->given = m->given || st == 0;
        if (st == 0 && m->extras == NULL) {
            m->extras = x;
            x = NULL;
        } else if (st == 0) { // behind what the inputs brought
            m->extras->marks = x->marks;
            x->marks = NULL;
            for (int i = 0; st == 0 && i < x->n; i++) {
                st = extras_attach(m->extras, &x->files[i].tags, x->files[i].data, x->files[i].size, x->files[i].codec, -1);
            }
            m->over = st != 0;
        }
        release(s);
    }
    extras_free(&x);
    return st;
}

int64_t pion_ffmpeg_writer_open_with(void *extras, const char *path, int64_t path_len, const char *net, int64_t net_len,
                                     int32_t timeout_ms, int64_t cancel, const char *names, int64_t names_len, const int64_t *cfg,
                                     const char *text, int64_t text_len, const int64_t *cells, const uint8_t *cover, int64_t cover_len) {
    extras_t *x = extras;
    about_t about = {text, text_len, cells, cover, cover_len, x};
    int64_t h = net != NULL && path == NULL ? PION_FFMPEG_E_BAD_ARG : check_writer(path, path_len, names, names_len, cfg, &about);
    struct net *n = NULL;
#if !defined(__EMSCRIPTEN__)
    if (h == 0 && net != NULL) {
        h = net_new(path, path_len, net, net_len, timeout_ms, cancel, strcmp(names, "tee") == 0, &n);
        if (h != 0) {
            net_free(n);
        }
    }
#else
    (void)net_len, (void)timeout_ms, (void)cancel;
    h = h == 0 && net != NULL ? PION_FFMPEG_E_BAD_ARG : h;
#endif
    h = h == 0 ? open_writer(path, n, names, cfg, &about) : h;
    extras_free(&x);
    return h;
}

#if defined(PION_FFMPEG_TESTING)
int32_t pion_ffmpeg_test_marks_held(const char *format, int32_t type, int32_t *apart) {
    return marks_held(av_guess_format(format, NULL, NULL), (enum AVMediaType)type, apart);
}
#endif

#endif
