// Cameras, microphones and screens: a part of pion_ffmpeg.c, included once.
//
// Each device has a thread that opens it, takes from it without a pause and closes it. FFmpeg's devices keep little
// or nothing by themselves and lose the rest without a word, so nobody else may make them wait. Those of macOS are read
// by packages/ffmpeg_devices itself (`pion_ffmpeg_system_t`), into the same queues. What comes is put on the clock that nobody sets (`clock_to_mono`) and into a queue with two limits,
// which counts what it has no room for. The reader takes from the queues what it would else get from a demuxer.
//
// `capture_t` belongs to the reader and to the threads together (`refs`); its lock is a leaf. A thread that hangs in a
// library of the system therefore never holds up a `close` for good, nor does it find its memory gone.
#ifndef PION_FFMPEG_DEVICE_H
#define PION_FFMPEG_DEVICE_H

#include "pion_ffmpeg_clock.h"
#include "pion_ffmpeg_system.h"
#include <libavutil/time.h>

#define GRAB_WAIT_MS 2             // between two questions to a device that answers at once
#define GRAB_SLICE_MS 100          // the longest anybody sleeps without a look around
#define GRAB_OPEN_US 15000000      // a camera may need seconds to start
#define GRAB_SETTLE_US 1000000     // FFmpeg's averaged times are up to 0.2 s off at first ..
#define GRAB_SETTLED_US 700000     // .. and good from here on
#if defined(PION_FFMPEG_TESTING)
#define GRAB_FREE_US 1000000
#else
#define GRAB_FREE_US 5000000 // how long `close` waits for the devices to be let go
#endif
#define GRAB_PICTURES_US 500000    // the queue of pictures ..
#define GRAB_SOUND_US 5000000      // .. and that of sound, which takes no room to speak of and is missed more
#define GRAB_BYTES (INT64_C(256) << 20)
#define GRAB_LAST_US 1500000 // how long the end waits for what a device took before it and has not given yet
#define GRAB_LOST_US 300000   // .. and how long for one that is silent already
#define GRAB_ENDED 1         // a status: all there was until the end is in the queue

#if defined(PION_FFMPEG_TESTING)
#include "pion_ffmpeg_fake.h"
static const pion_ffmpeg_fake_t *_Atomic g_fake; // a thread that was stuck may still look when the next test sets it
void pion_ffmpeg_test_fake(const pion_ffmpeg_fake_t *fake) { g_fake = fake; }
#endif

static const pion_ffmpeg_system_t *_Atomic g_system;
void pion_ffmpeg_use_system(const pion_ffmpeg_system_t *system) { g_system = system; }

typedef struct grabbed {
    AVPacket *pkt;
    int64_t at_us;  // by our clock
    int64_t dur_us;
    int64_t before; // samples left out just before it, because the queue was full
    struct grabbed *next;
} grabbed_t;

typedef struct grab {
    struct capture *c;
    char format[32];
    char *id;
    int64_t cells[PION_FFMPEG_DCFG_CELLS];
    int is_sound;

    // Of its thread alone.
    AVFormatContext *fmt;
    const pion_ffmpeg_system_t *system; // reads `device`, or NULL: FFmpeg reads
    void *device;
    clock_map_t clock;
    // Of sound whose first times are not good (`is_held`), until they are: what came, one after the other.
    int settled;
    grabbed_t *held, *held_last;
    int64_t held_us; // how long it is
    double anchor_us; // where it begins, by the mean of the good times
    int anchors;
    int64_t soonest_us; // .. if none is: where it begins by when packets came, the soonest of them
    int64_t due_us;   // when the next picture should come; UNKNOWN before the first

    // Under the lock.
    AVCodecParameters *par;
    AVRational rate; // pictures a second
    int opened;
    int32_t status;  // why nothing comes any more
    int silent;      // it gave nothing for too long
    int64_t heard_us; // when it last gave something, by `awake_us`
    grabbed_t *first, *last;
    int64_t bytes;
    int came;
    int64_t came_us; // when the first of it began, as far as that was known at once
    int64_t reached_us; // how far what came goes
} grab_t;

typedef struct capture {
    pion_ffmpeg_lock_t lock;
    pion_ffmpeg_cond_t cond;
    int refs;    // the reader and the threads
    int running; // threads whose device is not closed yet
    int over;
    int started; // `zero_us` stands
    int64_t zero_us;
    int64_t end_us;   // nothing from then on is wanted; UNKNOWN while there is no end
    int64_t ended_us; // when that was said, which only a test tells apart
    int64_t awake_us; // a clock that somebody has to push (`capture_tick`)
    int64_t ticked_us;
    int64_t stats[PION_FFMPEG_CAPTURE_CELLS];
    int n;
    grab_t grabs[2];

    // Of the reader alone: how the sound is kept on time.
    pace_t pace;
    int64_t cut; // samples too many that are still to be left out
} capture_t;

typedef struct source {
    const char *format;
    int clock;
    int averaged; // FFmpeg averages the times of its sound
    int is_picture, is_sound;
    int is_looked_at; // nobody says when something changed: it is found at the next look, half a picture later on average
} source_t;

static const source_t SOURCES[] = {
    {"x11grab", CLOCK_REAL, 0, 1, 0, 1},
    {"gdigrab", CLOCK_REAL, 0, 1, 0, 1},
    {"v4l2", CLOCK_MONO, 0, 1, 0, 0},
    {"video4linux2,v4l2", CLOCK_MONO, 0, 1, 0, 0},
    {"dshow", CLOCK_OWN, 0, 1, 1, 0},
    {"mac-camera", CLOCK_MONO, 0, 1, 0, 0},
    {"mac-microphone", CLOCK_MONO, 0, 0, 1, 0},
    {"mac-screen", CLOCK_MONO, 0, 1, 0, 0},
    {"pulse", CLOCK_REAL, 1, 0, 1, 0},
    {"alsa", CLOCK_REAL, 1, 0, 1, 0},
#if defined(PION_FFMPEG_TESTING)
    {"lavfi", CLOCK_OWN, 0, 1, 1, 0},
    {"fake-mono", CLOCK_MONO, 0, 1, 1, 0},
    {"fake-real", CLOCK_REAL, 0, 1, 1, 0},
    {"fake-smooth", CLOCK_REAL, 1, 1, 1, 0},
    {"fake-own", CLOCK_OWN, 0, 1, 1, 0},
#endif
};

static const source_t *source_of(const char *format, int is_sound) {
    for (size_t i = 0; i < FF_ARRAY_ELEMS(SOURCES); i++) {
        if (strcmp(SOURCES[i].format, format) == 0 && (is_sound ? SOURCES[i].is_sound : SOURCES[i].is_picture)) {
            return &SOURCES[i];
        }
    }
    return NULL;
}

// What may stand behind the name of a device: never a path or an address, since `alsa` has devices that write to a
// file and `x11grab` reaches other machines.
static int is_device_id(const char *format, const char *id) {
    size_t n = strlen(id);
    if (n == 0 || n > 1024) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)id[i] < 32 || id[i] == 127) {
            return 0;
        }
    }
    if (strcmp(format, "mac-screen") == 0) {
        return id[strspn(id, "0123456789")] == 0;
    }
    if (strcmp(format, "dshow") == 0) {
        return strchr(id, ':') == NULL; // behind it FFmpeg takes the name of a second device, which nobody asked for
    }
    if (strcmp(format, "x11grab") == 0) {
        size_t digits = strspn(id + 1, "0123456789");
        const char *rest = id + 1 + digits;
        return id[0] == ':' && digits > 0 && (*rest == 0 || (*rest == '.' && rest[1] != 0 && rest[1 + strspn(rest + 1, "0123456789")] == 0));
    }
    if (strstr(format, "v4l2") != NULL) {
#if defined(_WIN32)
        return 0;
#else
        struct stat st;
        return strncmp(id, "/dev/video", 10) == 0 && id[10] != 0 && id[10 + strspn(id + 10, "0123456789")] == 0 &&
               (stat(id, &st) != 0 || S_ISCHR(st.st_mode)); // one that is gone is `NotFound` once it opens
#endif
    }
    if (strcmp(format, "gdigrab") == 0) {
        return strcmp(id, "desktop") == 0;
    }
    if (strcmp(format, "alsa") == 0) {
        static const char *const KINDS[] = {"hw:", "plughw:", "sysdefault:", "dsnoop:"};
        int known = strcmp(id, "default") == 0;
        for (size_t i = 0; i < FF_ARRAY_ELEMS(KINDS); i++) {
            known = known || strncmp(id, KINDS[i], strlen(KINDS[i])) == 0;
        }
        return known && id[strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:,=_-")] == 0;
    }
    return 1;
}

static void grabbed_free(grabbed_t *g) {
    if (g != NULL) {
        av_packet_free(&g->pkt);
        free(g);
    }
}

// Under the lock.
static grabbed_t *grab_pop(grab_t *g) {
    grabbed_t *p = g->first;
    g->first = p->next;
    g->last = g->first == NULL ? NULL : g->last;
    g->bytes -= p->pkt->size;
    return p;
}

static void capture_drop(capture_t *c) {
    pion_ffmpeg_lock(&c->lock);
    int left = --c->refs;
    pion_ffmpeg_unlock(&c->lock);
    if (left > 0) {
        return;
    }
    for (int i = 0; i < c->n; i++) {
        while (c->grabs[i].first != NULL) {
            grabbed_free(grab_pop(&c->grabs[i]));
        }
        avcodec_parameters_free(&c->grabs[i].par);
        free(c->grabs[i].id);
    }
    pion_ffmpeg_cond_free(&c->cond);
    pion_ffmpeg_lock_free(&c->lock);
    free(c);
}

static int capture_is_over(void *opaque) {
    capture_t *c = opaque;
    pion_ffmpeg_lock(&c->lock);
    int over = c->over;
    pion_ffmpeg_unlock(&c->lock);
    return over;
}

static int64_t samples_of(const grab_t *g, const AVPacket *pkt) {
    int frame = av_get_bits_per_sample(g->par->codec_id) / 8 * g->par->ch_layout.nb_channels;
    return frame > 0 ? pkt->size / frame : 0;
}

static int put_option(AVDictionary **o, const char *name, const char *form, int64_t a, int64_t b) {
    char text[64];
    snprintf(text, sizeof(text), form, a, b);
    return av_dict_set(o, name, text, 0);
}

// The options of FFmpeg's device for what the caller may choose. No others: some read files or reach other machines.
static int grab_options(const grab_t *g, AVDictionary **o) {
    const int64_t *d = g->cells;
    const char *f = g->format;
    int rc = 0;
    if (strcmp(f, "lavfi") == 0) {
        return 0;
    }
    if (g->is_sound) {
        int64_t rate = d[PION_FFMPEG_DCFG_RATE], channels = d[PION_FFMPEG_DCFG_CHANNELS];
        rc = rate > 0 ? put_option(o, "sample_rate", "%" PRId64, rate, 0) : 0;
        rc = rc >= 0 && channels > 0 ? put_option(o, "channels", "%" PRId64, channels, 0) : rc;
        if (rc >= 0 && strcmp(f, "pulse") == 0) { // else whole seconds come at once
            int64_t bytes = (rate > 0 ? rate : 48000) / 50 * (channels > 0 ? channels : 2) * 2;
            rc = put_option(o, "fragment_size", "%" PRId64, bytes, 0);
        }
        if (rc >= 0 && strcmp(f, "dshow") == 0) {
            rc = av_dict_set(o, "audio_buffer_size", "50", 0);
        }
        return rc;
    }
    if (d[PION_FFMPEG_DCFG_WIDTH] > 0) {
        rc = put_option(o, "video_size", "%" PRId64 "x%" PRId64, d[PION_FFMPEG_DCFG_WIDTH], d[PION_FFMPEG_DCFG_HEIGHT]);
    }
    if (rc >= 0 && d[PION_FFMPEG_DCFG_FPS] > 0) {
        rc = put_option(o, "framerate", "%" PRId64 "/%" PRId64, d[PION_FFMPEG_DCFG_FPS], d[PION_FFMPEG_DCFG_FPS_DEN]);
    }
    int x11 = strcmp(f, "x11grab") == 0;
    if (rc >= 0 && (x11 || strcmp(f, "gdigrab") == 0)) {
        rc = put_option(o, "draw_mouse", "%" PRId64, d[PION_FFMPEG_DCFG_CURSOR] != 0, 0);
        rc = rc >= 0 ? put_option(o, x11 ? "grab_x" : "offset_x", "%" PRId64, d[PION_FFMPEG_DCFG_X], 0) : rc;
        rc = rc >= 0 ? put_option(o, x11 ? "grab_y" : "offset_y", "%" PRId64, d[PION_FFMPEG_DCFG_Y], 0) : rc;
    }
    return rc;
}

static int is_every_picture_whole(enum AVCodecID id) {
    const AVCodecDescriptor *d = avcodec_descriptor_get(id);
    return d != NULL && (d->props & AV_CODEC_PROP_INTRA_ONLY) != 0;
}

// In the thread. FFmpeg's `v4l2` takes what the driver makes of the wish and says so in its log only.
static int32_t grab_check(const grab_t *g, const AVStream *st) {
    const AVCodecParameters *p = st->codecpar;
    const int64_t *d = g->cells;
    if (g->is_sound) {
        int64_t rate = d[PION_FFMPEG_DCFG_RATE], channels = d[PION_FFMPEG_DCFG_CHANNELS];
        int fits = (rate == 0 || rate == p->sample_rate) && (channels == 0 || channels == p->ch_layout.nb_channels);
        int plain = av_get_bits_per_sample(p->codec_id) >= 8 && p->ch_layout.nb_channels > 0 && p->sample_rate > 0;
        return fits && plain ? 0 : PION_FFMPEG_E_DEVICE_MODE;
    }
    if (!is_every_picture_whole(p->codec_id) || (d[PION_FFMPEG_DCFG_WIDTH] > 0 && (p->width != d[PION_FFMPEG_DCFG_WIDTH] || p->height != d[PION_FFMPEG_DCFG_HEIGHT]))) {
        return PION_FFMPEG_E_DEVICE_MODE;
    }
    if (d[PION_FFMPEG_DCFG_FPS] > 0 && st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) {
        double want = (double)d[PION_FFMPEG_DCFG_FPS] / (double)d[PION_FFMPEG_DCFG_FPS_DEN];
        return fabs(av_q2d(st->avg_frame_rate) / want - 1) < 0.02 ? 0 : PION_FFMPEG_E_DEVICE_MODE;
    }
    return 0;
}

// A device that FFmpeg does not read has a stream all the same, in microseconds.
static AVStream *plain_stream(grab_t *g) {
    g->fmt = avformat_alloc_context();
    AVStream *st = g->fmt == NULL ? NULL : avformat_new_stream(g->fmt, NULL);
    if (st != NULL) {
        st->time_base = av_make_q(1, 1000000);
    }
    return st;
}

#if AV_INPUT_BUFFER_PADDING_SIZE > PION_FFMPEG_RAW_MORE
#error "PION_FFMPEG_RAW_MORE is too small for this FFmpeg"
#endif

// What packages/ffmpeg_devices says of a device, in FFmpeg's words. 0 = there is no such thing.
static int raw_stream(AVStream *st, const pion_ffmpeg_raw_t *raw) {
    AVCodecParameters *p = st->codecpar;
    if (raw->kind == PION_FFMPEG_RAW_S16) {
        if (raw->sample_rate <= 0 || raw->channels <= 0) {
            return 0;
        }
        p->codec_type = AVMEDIA_TYPE_AUDIO;
        p->codec_id = AV_CODEC_ID_PCM_S16LE;
        p->format = AV_SAMPLE_FMT_S16;
        p->sample_rate = raw->sample_rate;
        av_channel_layout_default(&p->ch_layout, raw->channels);
        return 1;
    }
    if ((raw->kind != PION_FFMPEG_RAW_BGR0 && raw->kind != PION_FFMPEG_RAW_NV12) || raw->rate_num < 0 || raw->rate_den <= 0) {
        return 0;
    }
    p->codec_type = AVMEDIA_TYPE_VIDEO;
    p->codec_id = AV_CODEC_ID_RAWVIDEO;
    p->format = raw->kind == PION_FFMPEG_RAW_BGR0 ? AV_PIX_FMT_BGR0 : AV_PIX_FMT_NV12;
    p->width = raw->width;
    p->height = raw->height;
    if (raw->kind == PION_FFMPEG_RAW_NV12) {
        p->color_range = AVCOL_RANGE_MPEG;
        p->color_space = (enum AVColorSpace)raw->matrix;
    }
    av_reduce(&st->avg_frame_rate.num, &st->avg_frame_rate.den, raw->rate_num, raw->rate_den, 1000000);
    return 1;
}

static int32_t system_open(grab_t *g) {
    const pion_ffmpeg_system_t *s = g_system;
    if (s == NULL || s->size != (int64_t)sizeof(*s) || s->raw_size != (int64_t)sizeof(pion_ffmpeg_raw_t) ||
        s->piece_size != (int64_t)sizeof(pion_ffmpeg_piece_t)) {
        return PION_FFMPEG_E_NO_DEVICES;
    }
    AVStream *st = plain_stream(g);
    if (st == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    pion_ffmpeg_raw_t raw = {.matrix = AVCOL_SPC_UNSPECIFIED, .rate_den = 1};
    int32_t rc = s->open(g->format, g->id, g->cells, capture_is_over, g->c, &raw, &g->device);
    if (rc != 0) {
        return status_of(rc);
    }
    g->system = s;
    return raw_stream(st, &raw) ? grab_check(g, st) : PION_FFMPEG_E_DEVICE_MODE;
}

static void raw_free(void *opaque, uint8_t *data) {
    (void)opaque;
    free(data);
}

static int system_next(grab_t *g, AVPacket *pkt, int64_t *now) {
    pion_ffmpeg_piece_t p = {0};
    int32_t rc = g->system->read(g->device, &p);
    if (rc != 0) {
        return rc == PION_FFMPEG_RAW_LATER ? AVERROR(EAGAIN) : rc == PION_FFMPEG_RAW_GONE ? AVERROR_EOF : rc;
    }
    pkt->buf = p.size > 0 && p.size <= INT_MAX - PION_FFMPEG_RAW_MORE
                   ? av_buffer_create(p.data, (size_t)p.size + PION_FFMPEG_RAW_MORE, raw_free, NULL, 0)
                   : NULL;
    if (pkt->buf == NULL) {
        free(p.data);
        return AVERROR(ENOMEM);
    }
    pkt->data = p.data;
    pkt->size = (int)p.size;
    pkt->flags |= AV_PKT_FLAG_KEY;
    pkt->pts = pkt->dts = p.pts_us == PION_FFMPEG_RAW_NO_TIME ? AV_NOPTS_VALUE : p.pts_us;
    *now = p.now_us;
    return 0;
}

#if defined(PION_FFMPEG_TESTING)
static int is_fake(const grab_t *g) { return strncmp(g->format, "fake-", 5) == 0; }

static int32_t fake_open(grab_t *g) {
    AVStream *st = plain_stream(g);
    if (st == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = g_fake->open(g->is_sound, st->codecpar, &st->avg_frame_rate);
    if (rc < 0) {
        avformat_free_context(g->fmt);
        g->fmt = NULL;
    }
    return rc < 0 ? status_of(rc) : grab_check(g, st);
}
#endif

// A packet, and what our clock and the time of day showed as it came.
static int grab_read(grab_t *g, AVPacket *pkt, int64_t *now, int64_t *real) {
#if defined(PION_FFMPEG_TESTING)
    if (is_fake(g)) {
        return g_fake->read(g->is_sound, pkt, now, real);
    }
#endif
    if (g->system != NULL) {
        *real = 0;
        return system_next(g, pkt, now);
    }
    int rc = av_read_frame(g->fmt, pkt);
    *now = now_us();
    *real = av_gettime();
    return rc;
}

static void grab_close(grab_t *g) {
#if defined(PION_FFMPEG_TESTING)
    if (is_fake(g) && g->fmt != NULL) {
        g_fake->close(g->is_sound);
    }
#endif
    if (g->system != NULL) {
        g->system->close(g->device);
        g->system = NULL;
    }
    avformat_close_input(&g->fmt);
}

static int32_t grab_open(grab_t *g) {
#if defined(PION_FFMPEG_TESTING)
    if (is_fake(g)) {
        return fake_open(g);
    }
#endif
    if (strncmp(g->format, "mac-", 4) == 0) {
        return system_open(g);
    }
    // The list of SOURCES, then once more whether FFmpeg takes it for a device: a format of files never opens here.
    const AVInputFormat *f = av_find_input_format(g->format);
    if (f == NULL) {
        return PION_FFMPEG_E_NO_DEVICES;
    }
    if (f->priv_class == NULL || !AV_IS_INPUT_DEVICE(f->priv_class->category)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    g->fmt = avformat_alloc_context();
    if (g->fmt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    g->fmt->interrupt_callback = (AVIOInterruptCB){capture_is_over, g->c};
    if (strcmp(g->format, "gdigrab") != 0 && strcmp(g->format, "x11grab") != 0) {
        g->fmt->flags |= AVFMT_FLAG_NONBLOCK; // these two wait no longer than for the next picture, and well
    }
    g->fmt->max_picture_buffer = GRAB_BYTES; // of `dshow`, whose own 3 MB hold no picture of 1080p
    AVDictionary *o = NULL;
    int rc = grab_options(g, &o);
    const char *kind = strcmp(g->format, "dshow") != 0 ? "" : g->is_sound ? "audio=" : "video=";
    char *url = av_asprintf("%s%s", kind, g->id);
    rc = rc < 0 ? rc : url == NULL ? AVERROR(ENOMEM) : avformat_open_input(&g->fmt, url, f, &o);
    av_free(url);
    int left = av_dict_count(o);
    av_dict_free(&o);
    if (rc < 0) {
        return status_of(rc);
    }
    enum AVMediaType type = g->is_sound ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_VIDEO;
    if (left != 0) {
        return PION_FFMPEG_E_DEVICE_MODE;
    }
    if (g->fmt->nb_streams != 1 || g->fmt->streams[0]->codecpar->codec_type != type) {
        return PION_FFMPEG_E_NO_STREAM;
    }
    AVCodecParameters *p = g->fmt->streams[0]->codecpar;
    if (strcmp(g->format, "gdigrab") == 0 && p->width == 0) { // leaves the size to the pictures, or refuses to open
        p->width = (int)g->cells[PION_FFMPEG_DCFG_WIDTH];
        p->height = (int)g->cells[PION_FFMPEG_DCFG_HEIGHT];
    }
    return grab_check(g, g->fmt->streams[0]);
}

// A picture of `v4l2` lies in memory of the driver, which is gone once the device is closed.
static int own_packet(AVPacket **pkt) {
    AVPacket *copy = av_packet_alloc();
    int rc = copy == NULL ? AVERROR(ENOMEM) : av_new_packet(copy, (*pkt)->size);
    rc = rc >= 0 ? av_packet_copy_props(copy, *pkt) : rc;
    if (rc < 0) {
        av_packet_free(&copy);
        return rc;
    }
    memcpy(copy->data, (*pkt)->data, (size_t)copy->size);
    av_packet_free(pkt);
    *pkt = copy;
    return 0;
}

// Under the lock: whether a packet belongs to what the caller gets, or lies before second 0. Of sound a part is enough.
static int is_wanted(const grab_t *g, const grabbed_t *p) {
    return (g->is_sound ? p->at_us + p->dur_us - 1 : p->at_us) >= g->c->zero_us;
}

// Makes room for what is in the queue, the oldest first.
static void grab_trim(grab_t *g) {
    capture_t *c = g->c;
    int64_t most_us = g->is_sound ? GRAB_SOUND_US : GRAB_PICTURES_US;
    while (g->first != g->last && (g->bytes > GRAB_BYTES || g->last->at_us - g->first->at_us > most_us)) {
        grabbed_t *p = grab_pop(g);
        if (c->started && is_wanted(g, p)) {
            int64_t n = p->before + samples_of(g, p->pkt);
            if (g->is_sound) {
                g->first->before += n;
                c->stats[PION_FFMPEG_CAPTURE_DROPPED_SAMPLES] += samples_of(g, p->pkt);
            } else {
                c->stats[PION_FFMPEG_CAPTURE_DROPPED_FRAMES]++;
            }
        }
        grabbed_free(p);
    }
}

// Under the lock: the first sign of life, from which second 0 is reckoned.
static void grab_came(grab_t *g, int64_t us) {
    if (!g->came) {
        g->came = 1;
        g->came_us = us;
    }
}

// Under the lock: how many pictures should have come between the last one and this. One that is late while the next is
// on time stands for no loss, so they are held against a beat that follows them slowly, not against each other.
static void count_missing(grab_t *g, int64_t at, int64_t dur) {
    if (dur <= 0) {
        return;
    }
    if (g->due_us == PION_FFMPEG_UNKNOWN) {
        g->due_us = at;
    }
    int64_t off = at - g->due_us;
    if (off > dur * 3 / 4) {
        int64_t n = (off + dur / 2) / dur;
        g->c->stats[PION_FFMPEG_CAPTURE_MISSING_FRAMES] += g->c->started ? n : 0;
        off -= n * dur;
    }
    g->due_us = at - off + off / 8 + dur;
}

// Under the lock: the recording ends now, for all devices at the same moment.
static void capture_end(capture_t *c) {
    if (c->end_us == PION_FFMPEG_UNKNOWN) {
        c->end_us = c->ended_us = now_us();
#if defined(PION_FFMPEG_TESTING)
        if (is_fake(&c->grabs[0])) {
            c->end_us = g_fake->clock();
        }
#endif
        pion_ffmpeg_cond_broadcast(&c->cond);
    }
}

// Under the lock. Time goes on only while somebody looks, in slices, so that the sleep of a machine is no silence of its
// devices: however long nobody looked, it counts as one slice, which is no more than the shortest limit. Any thread that
// still works does this for all: one that hangs in a driver cannot say so itself. `heard` just gave something, or is NULL.
static void capture_tick(capture_t *c, grab_t *heard) {
    int64_t now = now_us();
    c->awake_us += FFMIN(now - c->ticked_us, GRAB_SLICE_MS * 1000);
    c->ticked_us = now;
    if (heard != NULL) {
        heard->heard_us = c->awake_us;
    }
    for (int i = 0; i < c->n; i++) {
        grab_t *g = &c->grabs[i];
        // A screen of one picture in ten seconds is not silent in between.
        int64_t each = !g->is_sound && g->rate.num > 0 && g->rate.den > 0 ? av_rescale(1000000, g->rate.den, g->rate.num) : 0;
        if (g->opened && g->status == 0 && !g->silent && c->awake_us - g->heard_us > g->cells[PION_FFMPEG_DCFG_SILENT_US] + each) {
            g->silent = 1;
            capture_end(c);
        }
    }
}

// Under the lock: leaves of a packet what lies before the end. 0 = nothing.
static int grab_cut(const grab_t *g, grabbed_t *p) {
    int64_t end = g->c->end_us, n = samples_of(g, p->pkt);
    if (end == PION_FFMPEG_UNKNOWN || p->at_us + p->dur_us <= end) {
        return 1;
    }
    if (p->at_us >= end) {
        return 0;
    }
    if (g->is_sound && n > 0) {
        int64_t left = FFMIN(n, av_rescale(end - p->at_us, g->par->sample_rate, 1000000));
        p->pkt->size = (int)(p->pkt->size / n * left);
        p->dur_us = end - p->at_us;
        return left > 0;
    }
    return 1;
}

// Puts a packet that lies on our clock into the queue. `came_us`: when it began, if it is the first.
static void grab_queue(grab_t *g, grabbed_t *p, int64_t came_us) {
    capture_t *c = g->c;
    pion_ffmpeg_lock(&c->lock);
    if (!g->is_sound) {
        count_missing(g, p->at_us, p->dur_us);
    }
#if defined(PION_FFMPEG_TESTING)
    while (is_fake(g) && g_fake->patient && !c->over && g->first != NULL &&
           p->at_us - g->first->at_us > (g->is_sound ? GRAB_SOUND_US : GRAB_PICTURES_US) - 100000) {
        pion_ffmpeg_cond_wait_for(&c->cond, &c->lock, GRAB_SLICE_MS);
        g->heard_us = c->awake_us;
    }
#endif
    g->reached_us = p->at_us + p->dur_us;
    if (!grab_cut(g, p)) {
        pion_ffmpeg_unlock(&c->lock);
        grabbed_free(p);
        return;
    }
    if (g->last != NULL) {
        g->last->next = p;
    } else {
        g->first = p;
    }
    g->last = p;
    g->bytes += p->pkt->size;
    grab_came(g, came_us);
    grab_trim(g);
    pion_ffmpeg_cond_broadcast(&c->cond);
    pion_ffmpeg_unlock(&c->lock);
}

// Sound goes on without a gap: once the times are good, they say when the first of it was, however wrong its own were.
static void grab_settle(grab_t *g) {
    if (g->settled) {
        return;
    }
    g->settled = 1;
    double at = g->anchors > 0 ? g->anchor_us : (double)g->soonest_us;
    while (g->held != NULL) {
        grabbed_t *p = g->held;
        g->held = p->next;
        p->next = NULL;
        p->at_us = (int64_t)at;
        at += (double)p->dur_us;
        grab_queue(g, p, p->at_us);
    }
}

// Keeps a packet until the times are good. That it came is told at once, so that nobody waits for that to open.
static void grab_hold(grab_t *g, grabbed_t *p, int64_t came_us) {
    if (g->held_us >= GRAB_SETTLED_US) {
        g->anchor_us += ((double)(p->at_us - g->held_us) - g->anchor_us) / ++g->anchors;
    }
    g->soonest_us = g->held == NULL ? came_us : FFMIN(g->soonest_us, came_us - g->held_us);
    g->held_us += p->dur_us;
    if (g->held == NULL) {
        g->held = p;
    } else {
        g->held_last->next = p;
    }
    g->held_last = p;
    pion_ffmpeg_lock(&g->c->lock);
    grab_came(g, came_us);
    pion_ffmpeg_cond_broadcast(&g->c->cond);
    pion_ffmpeg_unlock(&g->c->lock);
    if (g->held_us >= GRAB_SETTLE_US) {
        grab_settle(g);
    }
}

// Whether the first times are good for nothing: averaged ones are up to 0.2 s off, and of a clock that is only known by
// when its packets come (`dshow`, which gives several at once) nobody knows yet which of them came without delay.
static int is_held(const grab_t *g, const source_t *src) { return g->is_sound && (src->averaged || g->clock.kind == CLOCK_OWN); }

// Puts a packet on our clock and into the queue. Takes it over.
static int32_t grab_put(grab_t *g, AVPacket *pkt, const source_t *src, int64_t now, int64_t real) {
    capture_t *c = g->c;
    const AVStream *st = g->fmt->streams[0];
    if (pkt->size == 0) { // `v4l2` says so of a picture that came damaged
        av_packet_free(&pkt);
        pion_ffmpeg_lock(&c->lock);
        c->stats[PION_FFMPEG_CAPTURE_DAMAGED_FRAMES] += c->started;
        if (g->due_us != PION_FFMPEG_UNKNOWN && g->rate.num > 0) {
            g->due_us += av_rescale(1000000, g->rate.den, g->rate.num); // not missing as well
        }
        pion_ffmpeg_unlock(&c->lock);
        return 0;
    }
    int rc = strstr(g->format, "v4l2") != NULL ? own_packet(&pkt) : 0;
    grabbed_t *p = rc < 0 ? NULL : calloc(1, sizeof(*p));
    if (p == NULL) {
        av_packet_free(&pkt);
        return PION_FFMPEG_E_NOMEM;
    }
    p->pkt = pkt;
    if (g->is_sound) {
        p->dur_us = av_rescale(samples_of(g, pkt), 1000000, g->par->sample_rate);
    } else {
        p->dur_us = g->rate.num > 0 && g->rate.den > 0 ? av_rescale(1000000, g->rate.den, g->rate.num) : 0;
    }
    int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    int64_t came = now - (g->is_sound ? p->dur_us : 0); // the first sample of a packet is as old as it is long
    if (pts == AV_NOPTS_VALUE) {
        p->at_us = came;
    } else {
        int64_t said = near_us(pts, st->time_base);
        if (!g->clock.started) {
            g->clock.kind = src->clock;
            if (src->clock == CLOCK_MONO && llabs(said - now) > 10000000) { // a driver with other habits
                g->clock.kind = llabs(said - real) < 10000000 ? CLOCK_REAL : CLOCK_OWN;
            }
        }
        p->at_us = clock_to_mono(&g->clock, said, came, real - (now - came), g->is_sound && src->averaged);
        p->at_us = FFMIN(p->at_us, came); // nothing comes before it happened
    }
    if (g->is_sound) {
        p->at_us += g->cells[PION_FFMPEG_DCFG_DELAY_US];
    } else if (src->is_looked_at) { // its time is when FFmpeg began to copy the screen, which can take 30 ms
        p->at_us += (came - p->at_us - p->dur_us) / 2;
    }
    if (is_held(g, src) && !g->settled) {
        grab_hold(g, p, came + g->cells[PION_FFMPEG_DCFG_DELAY_US]);
        return 0;
    }
    grab_queue(g, p, p->at_us);
    return 0;
}

// Not 0 = a status: all is there that the device took before the end, or it is silent. One whose times are not good yet goes on until they are.
static int32_t grab_is_done(grab_t *g) {
    pion_ffmpeg_lock(&g->c->lock);
    int64_t end = g->c->end_us;
    int done = end != PION_FFMPEG_UNKNOWN && (g->silent || (g->held == NULL && g->reached_us >= end) || now_us() > g->c->ended_us + GRAB_LAST_US);
    int32_t st = !done ? 0 : g->silent ? PION_FFMPEG_E_DEVICE_SILENT : GRAB_ENDED;
    pion_ffmpeg_unlock(&g->c->lock);
    return st;
}

// Until the device ends or nobody wants it any more.
static int32_t grab_run(grab_t *g, const source_t *src) {
    capture_t *c = g->c;
    while (!capture_is_over(c)) {
        int32_t done = grab_is_done(g);
        if (done != 0) {
            return done;
        }
        AVPacket *pkt = av_packet_alloc();
        int64_t came = 0, real = 0;
        int rc = pkt == NULL ? AVERROR(ENOMEM) : grab_read(g, pkt, &came, &real);
        pion_ffmpeg_lock(&c->lock);
        capture_tick(c, rc >= 0 ? g : NULL);
        pion_ffmpeg_unlock(&c->lock);
        if (rc >= 0) {
            int32_t st = grab_put(g, pkt, src, came, real);
            if (st != 0) {
                return st;
            }
            continue;
        }
        av_packet_free(&pkt);
        if (rc != AVERROR(EAGAIN)) {
            return rc == AVERROR(ENOMEM) ? PION_FFMPEG_E_NOMEM : PION_FFMPEG_E_DEVICE_GONE;
        }
        pion_ffmpeg_lock(&c->lock);
        if (!c->over) {
            pion_ffmpeg_cond_wait_for(&c->cond, &c->lock, GRAB_WAIT_MS);
        }
        pion_ffmpeg_unlock(&c->lock);
    }
    return PION_FFMPEG_E_BAD_HANDLE;
}

static void grab_thread(grab_t *g) {
    capture_t *c = g->c;
    int32_t st = grab_open(g);
    AVCodecParameters *par = st == 0 ? avcodec_parameters_alloc() : NULL;
    if (st == 0 && (par == NULL || avcodec_parameters_copy(par, g->fmt->streams[0]->codecpar) < 0)) {
        st = PION_FFMPEG_E_NOMEM;
    }
    pion_ffmpeg_lock(&c->lock);
    g->par = par;
    if (st == 0) {
        g->rate = g->fmt->streams[0]->avg_frame_rate;
        if (g->rate.num <= 0 || g->rate.den <= 0) {
            g->rate = av_make_q((int)g->cells[PION_FFMPEG_DCFG_FPS], (int)g->cells[PION_FFMPEG_DCFG_FPS_DEN]);
        }
        g->opened = 1;
        g->heard_us = c->awake_us;
    }
    pion_ffmpeg_cond_broadcast(&c->cond);
    pion_ffmpeg_unlock(&c->lock);
    st = st == 0 ? grab_run(g, source_of(g->format, g->is_sound)) : st;
    grab_settle(g); // what an early end left there
    grab_close(g);
    pion_ffmpeg_lock(&c->lock);
    g->status = g->status == 0 ? st : g->status; // it may have been given up long ago
    c->running--;
    if (st < 0) {
        capture_end(c); // the others go no further, so that all of it ends together
    }
    pion_ffmpeg_cond_broadcast(&c->cond);
    pion_ffmpeg_unlock(&c->lock);
    capture_drop(c);
}

#if defined(_WIN32)
static DWORD WINAPI grab_main(LPVOID arg) {
    grab_thread(arg);
    return 0;
}
static int grab_start(grab_t *g) {
    HANDLE t = CreateThread(NULL, 0, grab_main, g, 0, NULL);
    if (t != NULL) {
        CloseHandle(t);
    }
    return t != NULL;
}
#else
static void *grab_main(void *arg) {
    grab_thread(arg);
    return NULL;
}
static int grab_start(grab_t *g) {
    pthread_t t;
    pthread_attr_t a;
    if (pthread_attr_init(&a) != 0) {
        return 0;
    }
    int ok = pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED) == 0 && pthread_create(&t, &a, grab_main, g) == 0;
    pthread_attr_destroy(&a);
    return ok;
}
#endif

// Ends every wait, now and later.
static void capture_stop(capture_t *c) {
    pion_ffmpeg_lock(&c->lock);
    c->over = 1;
    pion_ffmpeg_cond_broadcast(&c->cond);
    pion_ffmpeg_unlock(&c->lock);
}

// For the reader: lets go of the devices, and returns once they are free for others.
static void capture_free(capture_t *c) {
    if (c == NULL) {
        return;
    }
    capture_stop(c);
    int64_t until = now_us() + GRAB_FREE_US;
    pion_ffmpeg_lock(&c->lock);
    while (c->running > 0 && now_us() < until) {
        pion_ffmpeg_cond_wait_for(&c->cond, &c->lock, GRAB_SLICE_MS);
    }
    pion_ffmpeg_unlock(&c->lock);
    capture_drop(c);
}

// `text`: format and id of each source. `cells`: DCFG_CELLS for each.
static int32_t capture_new(const char *text, int64_t text_len, const int64_t *cells, int32_t n, capture_t **out) {
    if (text == NULL || cells == NULL || n < 1 || n > 2 || text_len < 2 || text[text_len - 1] != 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    capture_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (!pion_ffmpeg_lock_init(&c->lock)) {
        free(c);
        return PION_FFMPEG_E_NOMEM;
    }
    if (!pion_ffmpeg_cond_init(&c->cond)) {
        pion_ffmpeg_lock_free(&c->lock);
        free(c);
        return PION_FFMPEG_E_NOMEM;
    }
    c->refs = 1;
    c->end_us = PION_FFMPEG_UNKNOWN;
    c->ticked_us = now_us();
    *out = c;
    const char *at = text, *end = text + text_len;
    int32_t st = 0;
    for (int i = 0; i < n && st == 0; i++) {
        grab_t *g = &c->grabs[i];
        const int64_t *d = cells + (ptrdiff_t)i * PION_FFMPEG_DCFG_CELLS;
        const char *format = at, *id = format + strlen(format) + 1;
        if (id >= end) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        at = id + strlen(id) + 1;
        g->c = c;
        g->is_sound = d[PION_FFMPEG_DCFG_SOUND] != 0;
        g->due_us = PION_FFMPEG_UNKNOWN;
        g->reached_us = INT64_MIN;
        memcpy(g->cells, d, sizeof(g->cells));
        if (strlen(format) >= sizeof(g->format) || source_of(format, g->is_sound) == NULL || !is_text(id, (int64_t)strlen(id)) ||
            !is_device_id(format, id) || (i == 1 && g->is_sound == c->grabs[0].is_sound) ||
            d[PION_FFMPEG_DCFG_WIDTH] < 0 || d[PION_FFMPEG_DCFG_HEIGHT] < 0 ||
            (d[PION_FFMPEG_DCFG_WIDTH] == 0) != (d[PION_FFMPEG_DCFG_HEIGHT] == 0) ||
            (strcmp(format, "mac-screen") == 0 && d[PION_FFMPEG_DCFG_FPS] == 0) ||
            (d[PION_FFMPEG_DCFG_WIDTH] == 0 && source_of(format, g->is_sound)->is_looked_at) ||
            d[PION_FFMPEG_DCFG_FPS] < 0 || d[PION_FFMPEG_DCFG_FPS] > INT32_MAX || d[PION_FFMPEG_DCFG_FPS_DEN] < 1 ||
            d[PION_FFMPEG_DCFG_FPS_DEN] > INT32_MAX || d[PION_FFMPEG_DCFG_X] != (int32_t)d[PION_FFMPEG_DCFG_X] ||
            d[PION_FFMPEG_DCFG_Y] != (int32_t)d[PION_FFMPEG_DCFG_Y] || d[PION_FFMPEG_DCFG_RATE] < 0 ||
            d[PION_FFMPEG_DCFG_RATE] > PION_FFMPEG_MAX_RATE || d[PION_FFMPEG_DCFG_CHANNELS] < 0 ||
            d[PION_FFMPEG_DCFG_CHANNELS] > PION_FFMPEG_MAX_CHANNELS || d[PION_FFMPEG_DCFG_SILENT_US] < 100000 ||
            d[PION_FFMPEG_DCFG_SILENT_US] > FAR_US || d[PION_FFMPEG_DCFG_DELAY_US] < -10000000 ||
            d[PION_FFMPEG_DCFG_DELAY_US] > 10000000) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        if (!size_ok(FFMAX(d[PION_FFMPEG_DCFG_WIDTH], 1), FFMAX(d[PION_FFMPEG_DCFG_HEIGHT], 1))) {
            return PION_FFMPEG_E_LIMIT;
        }
        av_strlcpy(g->format, format, sizeof(g->format));
        g->id = strdup(id);
        st = g->id == NULL ? PION_FFMPEG_E_NOMEM : 0;
        c->n = i + 1;
    }
    return st != 0 ? st : at == end ? 0 : PION_FFMPEG_E_BAD_ARG;
}

// Under the lock: why the capture cannot go on; 0 = it can.
static int32_t capture_status(const capture_t *c) {
    for (int i = 0; i < c->n; i++) {
        if (c->grabs[i].status < 0) {
            return c->grabs[i].status;
        }
    }
    return 0;
}

// Under the lock: once every device is through, how it ended.
static int32_t capture_result(const capture_t *c) {
    for (int i = 0; i < c->n; i++) {
        if (c->grabs[i].status == 0) {
            return 0;
        }
    }
    int32_t st = capture_status(c);
    return st != 0 ? st : AVERROR_EOF;
}

// Starts the devices and settles second 0: from then on all of them have something to give.
static int32_t capture_start(capture_t *c) {
    pion_ffmpeg_lock(&c->lock);
    for (int i = 0; i < c->n; i++) {
        c->refs++;
        c->running++;
        if (!grab_start(&c->grabs[i])) {
            c->refs--;
            c->running--;
            pion_ffmpeg_unlock(&c->lock);
            return PION_FFMPEG_E_NOMEM;
        }
    }
    int64_t waited = 0, last = now_us();
    int32_t st = 0;
    for (;;) {
        int ready = 1;
        for (int i = 0; i < c->n; i++) {
            ready = ready && c->grabs[i].came;
        }
        st = capture_status(c);
        if (st != 0 || ready) {
            break;
        }
        if (waited > GRAB_OPEN_US) {
            st = PION_FFMPEG_E_DEVICE_SILENT;
            break;
        }
        pion_ffmpeg_cond_wait_for(&c->cond, &c->lock, GRAB_SLICE_MS);
        int64_t now = now_us();
        waited += FFMIN(now - last, 2 * GRAB_SLICE_MS * 1000);
        last = now;
        capture_tick(c, NULL);
    }
    if (st == 0) {
        // Older ones were in the queue too, but what counts is from when on there was something of each.
        c->zero_us = INT64_MIN;
        for (int i = 0; i < c->n; i++) {
            c->zero_us = FFMAX(c->zero_us, c->grabs[i].came_us);
        }
        c->started = 1;
        c->stats[PION_FFMPEG_CAPTURE_STARTED_US] = c->zero_us;
    }
    pion_ffmpeg_unlock(&c->lock);
    return st;
}

// The streams of the devices as those of one input. Its times are microseconds from second 0.
static int32_t capture_streams(const capture_t *c, AVFormatContext *fmt) {
    for (int i = 0; i < c->n; i++) {
        AVStream *st = avformat_new_stream(fmt, NULL);
        if (st == NULL || avcodec_parameters_copy(st->codecpar, c->grabs[i].par) < 0) {
            return PION_FFMPEG_E_NOMEM;
        }
        st->time_base = av_make_q(1, 1000000);
        if (!c->grabs[i].is_sound) {
            st->avg_frame_rate = st->r_frame_rate = c->grabs[i].rate;
        }
    }
    fmt->iformat = av_find_input_format(c->grabs[0].format);
    return 0;
}

// Under the lock: gives up those that do not come back from their driver. At the end nobody waits for one of them any
// longer than for the others, and no longer than a moment once only silent ones are left. 0 = some may still come.
static int32_t capture_give_up(capture_t *c) {
    if (c->end_us == PION_FFMPEG_UNKNOWN) {
        return 0;
    }
    int only_silent = 1;
    for (int i = 0; i < c->n; i++) {
        only_silent = only_silent && (c->grabs[i].status != 0 || c->grabs[i].silent);
    }
    if (now_us() <= c->ended_us + (only_silent ? GRAB_LOST_US : GRAB_LAST_US + 1000000)) {
        return 0;
    }
    for (int i = 0; i < c->n; i++) {
        c->grabs[i].status = c->grabs[i].status == 0 ? PION_FFMPEG_E_DEVICE_SILENT : c->grabs[i].status;
    }
    return capture_status(c);
}

// The oldest packet that waits; NULL with a status in `*st`. What came is given before the word that no more comes.
static grabbed_t *capture_take(capture_t *c, int *index, int32_t *st) {
    grabbed_t *p = NULL;
    pion_ffmpeg_lock(&c->lock);
    while (p == NULL) {
        *index = -1;
        for (int i = 0; i < c->n; i++) {
            const grabbed_t *f = c->grabs[i].first;
            if (f != NULL && (*index < 0 || f->at_us < c->grabs[*index].first->at_us)) {
                *index = i;
            }
        }
        if (c->over) {
            *st = PION_FFMPEG_E_BAD_HANDLE;
            break;
        }
        if (*index >= 0) {
            p = grab_pop(&c->grabs[*index]);
#if defined(PION_FFMPEG_TESTING)
            if (c->grabs[*index].first == NULL) {
                pion_ffmpeg_cond_broadcast(&c->cond); // for a patient one
            }
#endif
            if (!is_wanted(&c->grabs[*index], p)) {
                grabbed_free(p);
                p = NULL;
            }
            continue;
        }
        capture_tick(c, NULL);
        if ((*st = capture_result(c)) != 0 || (*st = capture_give_up(c)) != 0) {
            break;
        }
        pion_ffmpeg_cond_wait_for(&c->cond, &c->lock, GRAB_SLICE_MS);
    }
    pion_ffmpeg_unlock(&c->lock);
    return p;
}

static void capture_count(capture_t *c, int cell, int64_t n) {
    pion_ffmpeg_lock(&c->lock);
    c->stats[cell] += n;
    pion_ffmpeg_unlock(&c->lock);
}

// Settles where a packet of sound goes among what was given so far: silence before it, a piece cut off its front, a
// little faster or slower. 0 = nothing of it is left.
static int sound_on_time(capture_t *c, decoder_t *d, const grab_t *g, grabbed_t *p, int out_rate, int out_channels) {
    int64_t rate = g->par->sample_rate;
    int64_t n = samples_of(g, p->pkt);
    if (n <= 0) {
        return 0;
    }
    double at = (double)(p->at_us - c->zero_us);
    int64_t before = av_rescale(p->before, out_rate, rate);
    if (!d->paced) {
        d->paced = 1;
        d->out_rate = out_rate;
        d->out_channels = out_channels;
        // It begins at second 0, for those too who go by the number of samples alone.
        d->hush = FFMAX(before, (int64_t)(at * out_rate / 1e6));
        c->cut = at < 0 ? (int64_t)(-at * (double)rate / 1e6) : 0;
        pace_hear(&c->pace, at, at, (double)n * 1e6 / (double)rate, 0);
    } else {
        double held = d->swr == NULL ? 0 : (double)swr_get_delay(d->swr, 1000000);
        d->hush += before;
        double given = (double)(d->given + d->hush) * 1e6 / out_rate + held - (double)c->cut * 1e6 / (double)rate;
        double off = pace_hear(&c->pace, at, given, (double)n * 1e6 / (double)rate, (double)p->before * 1e6 / (double)rate);
        if (off > 0) {
            int64_t more = (int64_t)(off * out_rate / 1e6);
            d->hush += more;
            capture_count(c, PION_FFMPEG_CAPTURE_MISSING_SAMPLES, more);
        } else if (off < 0) {
            c->cut += (int64_t)(-off * (double)rate / 1e6);
            capture_count(c, PION_FFMPEG_CAPTURE_SURPLUS_SAMPLES, (int64_t)(-off * out_rate / 1e6));
        }
    }
    d->ratio = pace_ratio(&c->pace);
    int64_t cut = FFMIN(c->cut, n);
    c->cut -= cut;
    int bytes = (int)(cut * (p->pkt->size / n));
    p->pkt->data += bytes;
    p->pkt->size -= bytes;
    return cut < n;
}

#endif
