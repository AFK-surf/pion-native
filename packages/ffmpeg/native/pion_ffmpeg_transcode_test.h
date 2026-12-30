// A part of pion_ffmpeg_test.c, included once: films made from films (pion_ffmpeg_transcode.h). What comes out is read with
// FFmpeg alone. That it is what the `ffmpeg` program gives, byte for byte, shows `e2e/transcode/compare.sh`.

enum { TC_W = 64, TC_H = 48, TC_N = 30, TC_RATE = 48000 };

typedef struct {
    const char *format, *video, *audio; // encoders; NULL: no such stream
    enum AVPixelFormat pixels;
    int n;                 // of pictures
    const int *ms;         // when each is shown; NULL: 25 a second
    int w, h, first;       // `first`: the number of the first picture
    const char *layout;    // of the sound
    int samples;
    int laced, hdr;
    AVRational sar;
    int gop; // with B-frames; 0: the encoder's own
    int quiet; // the sound begins behind so many samples
} tc_film_t;

// Which picture it is, 0 to 49, stands in its brightness; the rest is a pattern that any loss would show.
static void tc_paint(AVFrame *f, int i) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
    for (int k = 0; k < d->nb_components; k++) {
        const int whole = k == 0 || k == 3;
        int w = whole ? f->width : AV_CEIL_RSHIFT(f->width, d->log2_chroma_w);
        int h = whole ? f->height : AV_CEIL_RSHIFT(f->height, d->log2_chroma_h), up = d->comp[k].depth - 8;
        for (int y = 0; y < h; y++) {
            uint8_t *row = f->data[k] + y * f->linesize[k];
            for (int x = 0; x < w; x++) {
                int v = k == 0 ? ((20 + 4 * i) << up) + (y >= h / 2 ? (x + y) % (2 << up) : 0) : ((90 + 7 * k) << up) + (x * 3 + y) % 16;
                if (up > 0) {
                    ((uint16_t *)(void *)row)[x] = (uint16_t)v;
                } else {
                    row[x] = (uint8_t)v;
                }
            }
        }
    }
}

static int tc_sample(int i, int ch) { return (i * (91 + 37 * ch)) % 20000 - 10000; }

static void tc_put(AVFormatContext *out, AVCodecContext *c, AVStream *st, AVFrame *f, AVPacket *pkt) {
    EQ(avcodec_send_frame(c, f), 0);
    while (avcodec_receive_packet(c, pkt) >= 0) {
        av_packet_rescale_ts(pkt, c->time_base, st->time_base);
        pkt->stream_index = st->index;
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
}

static void tc_make(const char *path, tc_film_t t) {
    AVFormatContext *out = NULL;
    AVCodecContext *c[2] = {NULL, NULL};
    AVStream *st[2] = {NULL, NULL};
    AVFrame *f = av_frame_alloc(), *s = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(f != NULL && s != NULL && pkt != NULL && avformat_alloc_output_context2(&out, NULL, t.format, path) >= 0);
    for (int k = 0; k < 2; k++) {
        const char *name = k == 0 ? t.video : t.audio;
        const AVCodec *codec = name == NULL ? NULL : avcodec_find_encoder_by_name(name);
        CHECK((codec != NULL) == (name != NULL));
        if (codec == NULL) {
            continue;
        }
        CHECK((c[k] = avcodec_alloc_context3(codec)) != NULL && (st[k] = avformat_new_stream(out, NULL)) != NULL);
        c[k]->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
        c[k]->thread_count = 1;
        c[k]->flags |= (out->oformat->flags & AVFMT_GLOBALHEADER) != 0 ? AV_CODEC_FLAG_GLOBAL_HEADER : 0;
        if (k == 0) {
            c[k]->width = f->width = t.w != 0 ? t.w : TC_W;
            c[k]->height = f->height = t.h != 0 ? t.h : TC_H;
            c[k]->pix_fmt = f->format = t.pixels;
            c[k]->time_base = t.ms != NULL ? (AVRational){1, 1000} : (AVRational){1, 25};
            c[k]->framerate = (AVRational){25, 1};
            c[k]->sample_aspect_ratio = t.sar;
            c[k]->bit_rate = 4000000;
            if (t.gop != 0) {
                c[k]->gop_size = t.gop;
                c[k]->max_b_frames = 2;
            }
            c[k]->color_primaries = t.hdr ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
            c[k]->color_trc = t.hdr ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_BT709;
            c[k]->colorspace = t.hdr ? AVCOL_SPC_BT2020_NCL : AVCOL_SPC_BT709;
            c[k]->color_range = AVCOL_RANGE_MPEG;
            if (t.laced) {
                c[k]->flags |= AV_CODEC_FLAG_INTERLACED_DCT;
                c[k]->field_order = AV_FIELD_TT;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 7, 100)
                f->flags |= AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST;
#else
                f->interlaced_frame = f->top_field_first = 1;
#endif
            }
        } else {
            EQ(av_channel_layout_from_string(&c[k]->ch_layout, t.layout != NULL ? t.layout : "stereo"), 0);
            c[k]->sample_rate = s->sample_rate = TC_RATE;
            c[k]->sample_fmt = s->format = AV_SAMPLE_FMT_S16;
            c[k]->time_base = (AVRational){1, TC_RATE};
            s->nb_samples = 960;
            EQ(av_channel_layout_copy(&s->ch_layout, &c[k]->ch_layout), 0);
        }
        EQ(avcodec_open2(c[k], codec, NULL), 0);
        EQ(avcodec_parameters_from_context(st[k]->codecpar, c[k]), 0);
        st[k]->time_base = c[k]->time_base;
        st[k]->avg_frame_rate = c[k]->framerate;
        st[k]->sample_aspect_ratio = t.sar;
        CHECK(av_dict_set(&st[k]->metadata, "language", k == 0 ? "eng" : "ger", 0) >= 0);
        if (k == 1 && c[k]->frame_size > 0) {
            s->nb_samples = c[k]->frame_size;
        }
        EQ(av_frame_get_buffer(k == 0 ? f : s, 0), 0);
    }
    if (t.hdr) {
        AVContentLightMetadata light = {1000, 400};
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
        memcpy(av_packet_side_data_new(&st[0]->codecpar->coded_side_data, &st[0]->codecpar->nb_coded_side_data,
                                       AV_PKT_DATA_CONTENT_LIGHT_LEVEL, sizeof(light), 0)->data, &light, sizeof(light));
#else
        memcpy(av_stream_new_side_data(st[0], AV_PKT_DATA_CONTENT_LIGHT_LEVEL, sizeof(light)), &light, sizeof(light));
#endif
    }
    CHECK(av_dict_set(&out->metadata, "title", "A film", 0) >= 0 && av_dict_set(&out->metadata, "location", "+52-013/", 0) >= 0);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    int ch = c[1] != NULL ? c[1]->ch_layout.nb_channels : 0, size = s->nb_samples, given = 0;
    int n = c[0] != NULL ? t.n : t.samples / 960;
    for (int i = 0; i < n; i++) {
        int ms = t.ms != NULL ? t.ms[i] : 40 * i;
        if (c[0] != NULL) {
            CHECK(av_frame_make_writable(f) >= 0);
            tc_paint(f, t.first + i);
            f->pts = t.ms != NULL ? ms : i;
            tc_put(out, c[0], st[0], f, pkt);
        }
        while (c[1] != NULL && given + size <= t.samples && (c[0] == NULL ? given <= i * 960 : given + t.quiet <= ms * 48 || i == n - 1)) {
            CHECK(av_frame_make_writable(s) >= 0);
            for (int k = 0; k < size * ch; k++) {
                ((int16_t *)(void *)s->data[0])[k] = (int16_t)tc_sample(given + k / ch, k % ch);
            }
            s->pts = t.quiet + given;
            given += size;
            tc_put(out, c[1], st[1], s, pkt);
        }
    }
    for (int k = 0; k < 2; k++) {
        if (c[k] != NULL) {
            tc_put(out, c[k], st[k], NULL, pkt);
            avcodec_free_context(&c[k]);
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_frame_free(&f);
    av_frame_free(&s);
    av_packet_free(&pkt);
}

// All that a file holds.
typedef struct {
    int streams, videos, audios;
    int n; // of pictures of the first stream of them
    int64_t us[256];
    int level[256]; // the number that is painted into each
    uint32_t crc[256];
    int w, h, format, laced, trc, range, sar_num, sar_den, turned, cll;
    int64_t bytes; // of its packets
    int samples, rate, channels;
    int64_t sound_us;
    int16_t *pcm; // of the first sound, its first channel
    char layout[64], title[64], location[64], language[2][16];
    int chapters;
    int tick_num, tick_den;
} tc_seen_t;

static void tc_frame(tc_seen_t *s, const AVFormatContext *in, const AVFrame *f, int stream) {
    const AVStream *st = in->streams[stream];
    if (f->width > 0) {
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
        int size = av_image_get_buffer_size(f->format, f->width, f->height, 1), sum = 0;
        uint8_t *flat = av_malloc((size_t)size);
        CHECK(flat != NULL && s->n < 256);
        av_image_copy_to_buffer(flat, size, (const uint8_t *const *)f->data, f->linesize, f->format, f->width, f->height, 1);
        s->crc[s->n] = av_crc(av_crc_get_table(AV_CRC_32_IEEE), 0, flat, (size_t)size);
        av_free(flat);
        for (int x = 0; x < 16; x++) { // in the upper half, which has no pattern
            const uint8_t *row = f->data[0] + 2 * f->linesize[0];
            sum += d->comp[0].depth > 8 ? ((const uint16_t *)(const void *)row)[x + 8] >> (d->comp[0].depth - 8) : row[x + 8];
        }
        s->level[s->n] = (sum / 16 - 20 + 2) / 4;
        s->us[s->n++] = av_rescale_q(f->best_effort_timestamp, st->time_base, (AVRational){1, 1000000});
        s->w = f->width;
        s->h = f->height;
        s->format = f->format;
        s->trc = f->color_trc;
        s->range = f->color_range;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 7, 100)
        s->laced = (f->flags & AV_FRAME_FLAG_INTERLACED) != 0;
#else
        s->laced = f->interlaced_frame;
#endif
        return;
    }
    if (s->samples == 0) {
        s->sound_us = av_rescale_q(f->pts, st->time_base, (AVRational){1, 1000000});
    }
    s->pcm = realloc(s->pcm, ((size_t)(s->samples + f->nb_samples)) * sizeof(*s->pcm));
    CHECK(s->pcm != NULL);
    for (int i = 0; i < f->nb_samples; i++) {
        int k = i * f->ch_layout.nb_channels;
        s->pcm[s->samples++] = f->format == AV_SAMPLE_FMT_S16    ? ((const int16_t *)(const void *)f->data[0])[k]
                               : f->format == AV_SAMPLE_FMT_S16P ? ((const int16_t *)(const void *)f->data[0])[i]
                               : f->format == AV_SAMPLE_FMT_FLTP ? (int16_t)lrintf(((const float *)(const void *)f->data[0])[i] * 32767)
                                                                 : 0;
    }
}

#if defined(PION_FFMPEG_TESTING)
int pion_ffmpeg_transcode_left(void);
#endif

static const uint8_t *tc_side(const AVStream *st, enum AVPacketSideDataType type) {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
    const AVPacketSideData *sd = av_packet_side_data_get(st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data, type);
    return sd == NULL ? NULL : sd->data;
#else
    return av_stream_get_side_data(st, type, NULL);
#endif
}

static void tc_see(const char *path, tc_seen_t *s) {
    AVFormatContext *in = NULL;
    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    AVCodecContext *c[2] = {NULL, NULL};
    int at[2] = {-1, -1};
    memset(s, 0, sizeof(*s));
    CHECK(f != NULL && pkt != NULL);
    EQ(avformat_open_input(&in, path, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0);
    s->streams = (int)in->nb_streams;
    s->chapters = (int)in->nb_chapters;
    const AVDictionaryEntry *e = av_dict_get(in->metadata, "title", NULL, 0);
    snprintf(s->title, sizeof(s->title), "%s", e != NULL ? e->value : "");
    e = av_dict_get(in->metadata, "location", NULL, 0);
    snprintf(s->location, sizeof(s->location), "%s", e != NULL ? e->value : "");
    for (int i = 0; i < s->streams; i++) {
        AVStream *st = in->streams[i];
        int k = st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
        *(k ? &s->audios : &s->videos) += 1;
        if (at[k] >= 0) {
            continue;
        }
        at[k] = i;
        e = av_dict_get(st->metadata, "language", NULL, 0);
        snprintf(s->language[k], sizeof(s->language[k]), "%s", e != NULL ? e->value : "");
        const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
        CHECK(codec != NULL && (c[k] = avcodec_alloc_context3(codec)) != NULL);
        EQ(avcodec_parameters_to_context(c[k], st->codecpar), 0);
        c[k]->pkt_timebase = st->time_base;
        c[k]->thread_count = 1;
        EQ(avcodec_open2(c[k], codec, NULL), 0);
        if (k) {
            s->rate = st->codecpar->sample_rate;
            s->channels = st->codecpar->ch_layout.nb_channels;
            av_channel_layout_describe(&st->codecpar->ch_layout, s->layout, sizeof(s->layout));
        } else {
            s->sar_num = st->sample_aspect_ratio.num;
            s->sar_den = st->sample_aspect_ratio.den;
            const uint8_t *light = tc_side(st, AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
            s->turned = tc_side(st, AV_PKT_DATA_DISPLAYMATRIX) != NULL;
            s->cll = light != NULL ? (int)((const AVContentLightMetadata *)(const void *)light)->MaxCLL : 0;
        }
    }
    for (int over = 0; !over;) {
        over = av_read_frame(in, pkt) < 0;
        for (int k = 0; k < 2; k++) {
            if (c[k] == NULL || (!over && pkt->stream_index != at[k])) {
                continue;
            }
            s->bytes += k == 0 && !over ? pkt->size : 0;
            CHECK(avcodec_send_packet(c[k], over ? NULL : pkt) >= 0);
            while (avcodec_receive_frame(c[k], f) >= 0) {
                tc_frame(s, in, f, at[k]);
            }
        }
        av_packet_unref(pkt);
    }
    avcodec_free_context(&c[0]);
    avcodec_free_context(&c[1]);
    avformat_close_input(&in);
    av_frame_free(&f);
    av_packet_free(&pkt);
}

typedef struct {
    const char *path;
    int64_t outlet;
    const char *format, *options, *video, *pixels, *video_options, *stats, *audio, *audio_options;
    int w, h, fps, variable, rate, channels, pass, threads, index_first, untagged;
    int64_t bits;
    const char *vf, *af, *maps[4];
    const char *tag;    // the title
    const char *second; // the encoder of another track of sound
} tc_out_t;

static int32_t tc_output(int64_t h, const tc_out_t *o) {
    char names[1024], maps[512];
    int64_t n = 0, m = 0, cfg[PION_FFMPEG_WCFG_CELLS + 2 * PION_FFMPEG_ACFG_CELLS] = {0};
    const char *list[] = {o->format, o->options, o->video, o->pixels, o->video_options, o->stats, o->audio, o->audio_options};
#define ADD(buf, at, s) (at) += snprintf((buf) + (at), sizeof(buf) - (size_t)(at), "%s", (s) != NULL ? (s) : "") + 1
    for (int i = 0; i < 8; i++) {
        if ((i != 5 || o->stats != NULL) && (i < 6 || o->audio != NULL)) {
            ADD(names, n, list[i]);
        }
    }
    if (o->second != NULL) {
        ADD(names, n, o->second);
        ADD(names, n, "");
    }
    ADD(maps, m, o->vf);
    ADD(maps, m, o->af);
    for (int i = 0; i < 4 && o->maps[i] != NULL; i++) {
        ADD(maps, m, o->maps[i]);
    }
    cfg[PION_FFMPEG_WCFG_VIDEO] = o->video != NULL || o->w != 0 || o->h != 0 || o->fps != 0 || o->bits != 0 || o->variable;
    cfg[PION_FFMPEG_WCFG_WIDTH] = o->w;
    cfg[PION_FFMPEG_WCFG_HEIGHT] = o->h;
    cfg[PION_FFMPEG_WCFG_FPS_NUM] = o->fps;
    cfg[PION_FFMPEG_WCFG_FPS_DEN] = o->fps != 0;
    cfg[PION_FFMPEG_WCFG_VBITRATE] = o->bits;
    cfg[PION_FFMPEG_WCFG_THREADS] = o->threads != 0 ? o->threads : 1;
    cfg[PION_FFMPEG_WCFG_INDEX_FIRST] = o->index_first;
    cfg[PION_FFMPEG_WCFG_VARIABLE] = o->variable;
    cfg[PION_FFMPEG_WCFG_PASS] = o->pass;
    cfg[PION_FFMPEG_WCFG_TRACKS] = (o->audio != NULL) + (o->second != NULL);
    cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_RATE] = o->rate;
    cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CHANNELS] = o->channels;
    char text[64];
    int len = o->tag != NULL ? snprintf(text, sizeof(text), "title%c%s", 0, o->tag) + 1 : 0;
    return pion_ffmpeg_transcode_output(NULL, h, o->path, o->path != NULL ? (int64_t)strlen(o->path) : 0, o->outlet, names, n, cfg,
                                        maps, m, text, len, (int64_t[2]){o->tag != NULL, 0}, NULL, 0, o->untagged);
}

static int32_t tc_input(int64_t h, const char *path, int from_ms, int to_ms) {
    return pion_ffmpeg_transcode_input(h, path, (int64_t)strlen(path), NULL, 0, from_ms * INT64_C(1000),
                                       to_ms > 0 ? to_ms * INT64_C(1000) : PION_FFMPEG_UNKNOWN, 0, NULL, 0);
}

static int32_t tc_start(int64_t h, const char *graph) {
    return pion_ffmpeg_transcode_start(h, graph, (int64_t)strlen(graph) + 1, 0);
}

static int32_t tc_steps(int64_t h, int64_t *info) {
    int32_t st = 1;
    while (st == 1) {
        st = pion_ffmpeg_transcode_step(h, 20, info);
    }
    return st;
}

// One input, one output, from beginning to end: 0 or why not.
static int32_t tc_one(const char *from, int from_ms, int to_ms, tc_out_t o) {
    int64_t h = pion_ffmpeg_transcode_open(1), info[4];
    CHECK(h > 0);
    int32_t st = tc_output(h, &o);
    st = st == 0 ? tc_input(h, from, from_ms, to_ms) : st;
    st = st == 0 ? tc_start(h, "") : st;
    st = st == 0 ? tc_steps(h, info) : st;
    if (st == 0) {
        CHECK(info[0] > 0 && info[0] == info[1] && (o.pass == 1 || info[2] > 0));
        EQ(pion_ffmpeg_transcode_step(h, 0, info), 0); // the end stays the end
    } else if (st != AVERROR_INVALIDDATA) { // behind damage it goes on
        CHECK(pion_ffmpeg_transcode_step(h, 0, info) < 0);
    }
    EQ(pion_ffmpeg_transcode_close(h), 0);
    EQ(pion_ffmpeg_transcode_close(h), PION_FFMPEG_E_BAD_HANDLE);
    return st;
}

// The transcoder leaves what the caller says of the rate, though by itself it would take the encoder's quality.
static void test_said_rate(void) {
    if (!has_mf()) {
        printf("skipped: h264_mf told how to keep its rate, none here\n");
        return;
    }
    static const char *const SAID[] = {"", "rate_control=cbr"};
    char from[512], to[512];
    int64_t size[2];
    noisy_film(at(from, "noisy.mkv"), "matroska", "ffv1", "", 0);
    for (int i = 0; i < 2; i++) {
        EQ(tc_one(from, 0, 0, (tc_out_t){.path = at(to, "said.mp4"), .video = "h264_mf", .video_options = SAID[i]}), 0);
        size[i] = size_and_gone(to);
    }
    CHECK(unlink(from) == 0);
    printf("h264_mf in the transcoder: %lld bytes when nothing is said, %lld with cbr\n", (long long)size[0], (long long)size[1]);
    CHECK(size[1] < size[0]);
}

#if defined(PION_FFMPEG_BUILD)
// Two pictures of that size as H.264, from the writer or from the transcoder. 0, or the error, whose words go to `why`.
static int32_t sized_h264(const char *path, int by_writer, const char *encoder, const char *options, int w, int h, char *why) {
    int64_t st;
    why[0] = 0;
    if (by_writer) {
        const int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, w, h, FPS, 1, 0, 1};
        char names[256];
        int len = snprintf(names, sizeof(names), "mp4%c%c%s%c%c%s", 0, 0, encoder, 0, 0, options);
        st = writer(path, names, len + 1, cfg);
        if (st > 0) {
            int64_t to = st, size = (int64_t)w * h * 4;
            uint8_t *rgba = calloc(1, (size_t)size);
            CHECK(rgba != NULL);
            for (int i = 0; i < 2; i++) {
                EQ(pion_ffmpeg_writer_video(to, rgba, size, -1), 1);
            }
            free(rgba);
            EQ(pion_ffmpeg_writer_finish(to), 0);
            EQ(pion_ffmpeg_writer_close(to), 0);
            st = 0;
        }
    } else {
        char from[512], scale[64];
        int64_t t = pion_ffmpeg_transcode_open(1), info[4];
        CHECK(t > 0);
        snprintf(scale, sizeof(scale), "trim=end_frame=2,scale=%d:%d", w, h);
        noisy_film(at(from, "sized.mkv"), "matroska", "ffv1", "", 0);
        EQ(tc_output(t, &(tc_out_t){.path = path, .video = encoder, .video_options = options, .vf = scale}), 0);
        EQ(tc_input(t, from, 0, 0), 0);
        EQ(tc_start(t, ""), 0);
        st = tc_steps(t, info);
        pion_ffmpeg_strerror((int32_t)st, why, 512);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        CHECK(unlink(from) == 0);
    }
    if (by_writer) {
        pion_ffmpeg_strerror((int32_t)st, why, 512);
    }
    return (int32_t)st;
}

static void is_sized(const char *path, int w, int h) {
    AVFormatContext *in = NULL;
    CHECK(avformat_open_input(&in, path, NULL, NULL) == 0);
    CHECK(in->streams[0]->codecpar->codec_id == AV_CODEC_ID_H264 || in->streams[0]->codecpar->codec_id == AV_CODEC_ID_HEVC);
    CHECK(in->streams[0]->codecpar->width == w && in->streams[0]->codecpar->height == h);
    avformat_close_input(&in);
    CHECK(unlink(path) == 0);
}
#endif

// Pictures larger, or smaller, than what the usual encoder of H.264 takes. On a Mac Apple's software goes on where the chip
// ends, and where there is none, unless the caller says `allow_sw`. Elsewhere the error says how large they may be and what to do.
static void test_large_h264(void) {
#if defined(PION_FFMPEG_BUILD)
    char to[512], why[512];
    int by_mf = 0, by_x264 = avcodec_find_encoder_by_name("libx264") != NULL;
    at(to, "large.mp4");
#if defined(_WIN32)
    by_mf = sized_h264(to, 1, "h264_mf", "", 640, 480, why) == 0; // where there is none OpenH264 does it
    CHECK(!by_mf || unlink(to) == 0);
#endif
    for (int by_writer = 0; by_writer < 2; by_writer++) {
        EQ(sized_h264(to, by_writer, "", "", 4096, 2304, why), 0);
        is_sized(to, 4096, 2304);
#if defined(__APPLE__) && TARGET_OS_OSX
        EQ(sized_h264(to, by_writer, "", "", 5120, 2880, why), 0);
        is_sized(to, 5120, 2880);
        EQ(sized_h264(to, by_writer, "h264_videotoolbox", "b=8000000", 5120, 2880, why), 0);
        is_sized(to, 5120, 2880);
        CHECK(sized_h264(to, by_writer, "h264_videotoolbox", "allow_sw=0", 5120, 2880, why) < 0);
        printf("5120x2880 by the chip alone: %s\n", why);
        CHECK(strstr(why, "5120x2880") != NULL && strstr(why, "at most 4096 pixels") != NULL && strstr(why, "allow_sw=1") != NULL);
        // Whoever asks for the software gets it, and no quality of ours stands in the way.
        static const struct {
            const char *encoder, *options;
            int w, h;
        } ASKED[] = {{"h264_videotoolbox", "require_sw=1", 1920, 1080}, {"h264_videotoolbox", "allow_sw=1", 1920, 1080},
                     {"h264_videotoolbox", "allow_sw=true", 5120, 2880}, {"hevc_videotoolbox", "require_sw=1", 1920, 1080},
                     {"hevc_videotoolbox", "allow_sw=1", 1920, 1080}};
        for (size_t i = 0; i < sizeof(ASKED) / sizeof(ASKED[0]); i++) {
            EQ(sized_h264(to, by_writer, ASKED[i].encoder, ASKED[i].options, ASKED[i].w, ASKED[i].h, why), 0);
            is_sized(to, ASKED[i].w, ASKED[i].h);
        }
#if defined(__aarch64__) // with a quality, which FFmpeg takes for Apple's processors only
        EQ(sized_h264(to, by_writer, "h264_videotoolbox", "flags=+qscale\nglobal_quality=7670", 5120, 2880, why), PION_FFMPEG_E_BAD_ARG);
        CHECK(strstr(why, "at most 4096 pixels") != NULL && strstr(why, "5120x2880") != NULL && strstr(why, "bit_rate") != NULL);
        EQ(sized_h264(to, by_writer, "h264_videotoolbox", "require_sw=1\nflags=+qscale\nglobal_quality=7670", 1920, 1080, why), PION_FFMPEG_E_BAD_ARG);
        CHECK(strstr(why, "did not take") == NULL && strstr(why, "require_sw") != NULL && strstr(why, "bit_rate") != NULL);
#endif
#else
        // x264 takes every size, and where it is there it is the usual one: then the others are asked by their names.
        const char *has_limit = !by_x264 ? "" : by_mf ? "h264_mf" : "libopenh264";
        int w = by_mf ? 8194 : 5120, h = by_mf ? 4320 : 2880;
        if (by_mf || by_x264) {
            EQ(sized_h264(to, by_writer, "", "", 5120, 2880, why), 0);
            is_sized(to, 5120, 2880);
        }
        EQ(sized_h264(to, by_writer, has_limit, "", w, h, why), PION_FFMPEG_E_BAD_ARG);
        printf("%dx%d: %s\n", w, h, why);
        CHECK(strstr(why, by_mf ? "8192x4320" : "4096x2304") != NULL && strstr(why, by_mf ? "8194x4320" : "5120x2880") != NULL);
        CHECK(strstr(why, by_x264 ? "name libx264" : "prebuilt = \"gpl\"") != NULL);
        CHECK((strstr(why, "libsvtav1") != NULL) == (avcodec_find_encoder_by_name("libsvtav1") != NULL));
        CHECK(access(to, F_OK) != 0);
#endif
        static const int SMALL[][2] = {{64, 64}, {48, 32}, {16, 16}, {8, 8}, {64, 14}};
        for (size_t i = 0; i < sizeof(SMALL) / sizeof(SMALL[0]); i++) {
            int32_t st = sized_h264(to, by_writer, "", "", SMALL[i][0], SMALL[i][1], why);
            CHECK(!by_x264 || st == 0);
            if (by_mf && !by_x264 && SMALL[i][1] <= 32) {
                EQ(st, PION_FFMPEG_E_BAD_ARG);
                CHECK(strstr(why, "32 pixels") != NULL && strstr(why, "name libopenh264") != NULL);
                st = sized_h264(to, by_writer, "libopenh264", "", SMALL[i][0], SMALL[i][1], why);
            }
            if (st == 0) {
                is_sized(to, SMALL[i][0], SMALL[i][1]);
            } else {
                printf("%dx%d: %s\n", SMALL[i][0], SMALL[i][1], why);
                CHECK(st == PION_FFMPEG_E_BAD_ARG && SMALL[i][1] < 16 && strstr(why, "16x16") != NULL);
                CHECK(access(to, F_OK) != 0);
            }
        }
    }
#endif
}

#if defined(PION_FFMPEG_BUILD) && defined(PION_FFMPEG_TESTING) && defined(__APPLE__) && TARGET_OS_OSX
enum { MANY_W = 320, MANY_H = 180, MANY_N = 8 };

// Picture `n` of each of these films: every field is another than in the picture before.
static void many_paint(uint8_t *rgba, int n) {
    for (int y = 0; y < MANY_H; y++) {
        for (int x = 0; x < MANY_W; x++, rgba += 4) {
            rgba[0] = ((x / 20 + y / 20 + n) & 1) != 0 ? 200 : 60;
            rgba[1] = (uint8_t)(40 + x / 2);
            rgba[2] = (uint8_t)(220 - y);
            rgba[3] = 255;
        }
    }
}

// Begins such a film with the writer; 0 or less when it does not open.
static int64_t many_begin(const char *path, const char *format, const char *encoder, const char *pixels, const char *options) {
    static const int64_t CFG[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, MANY_W, MANY_H, FPS, 1, 0, 1};
    char names[256];
    int n = snprintf(names, sizeof(names), "%s%c%c%s%c%s%c%s", format, 0, 0, encoder, 0, pixels, 0, options);
    return writer(path, names, n + 1, CFG);
}

static void many_end(int64_t w) {
    static uint8_t rgba[MANY_W * MANY_H * 4];
    for (int i = 0; i < MANY_N; i++) {
        many_paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

// Reads it again and looks at every picture. With the header of one encoder and the pictures of another, nothing can.
static void many_plays(const char *path) {
    static uint8_t want[MANY_W * MANY_H * 4];
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0}, info[9] = {0};
    uint8_t *got = NULL;
    cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(r > 0);
    for (int i = 0; i < MANY_N; i++) {
        int64_t off = 0;
        EQ(pion_ffmpeg_reader_next(r, &got, info), (int64_t)sizeof(want));
        many_paint(want, i);
        for (size_t k = 0; k < sizeof(want); k++) {
            off += got[k] > want[k] ? got[k] - want[k] : want[k] - got[k];
        }
        pion_ffmpeg_free(got);
        CHECK(off < 10 * (int64_t)sizeof(want)); // of the picture before or behind it is 35
    }
    EQ(pion_ffmpeg_reader_next(r, &got, info), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// What it says of itself. By the chip it does not say that its pixels are square, by the software it does.
static AVCodecParameters *many_says(const char *path) {
    AVFormatContext *in = NULL;
    AVCodecParameters *par = avcodec_parameters_alloc();
    CHECK(par != NULL && avformat_open_input(&in, path, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avcodec_parameters_copy(par, in->streams[0]->codecpar) >= 0);
    CHECK(in->streams[0]->nb_frames == MANY_N && av_cmp_q(in->streams[0]->avg_frame_rate, (AVRational){FPS, 1}) == 0);
    CHECK(par->sample_aspect_ratio.num == 0 || av_cmp_q(par->sample_aspect_ratio, (AVRational){1, 1}) == 0);
    avformat_close_input(&in);
    return par;
}

// So many films at once, for real.
static void many_at_once(int n) {
    char (*path)[512] = calloc((size_t)n, sizeof(*path)), name[64];
    int64_t *w = calloc((size_t)n, sizeof(*w)), told[4];
    int by_software = 0;
    CHECK(path != NULL && w != NULL);
    for (int i = 0; i < n; i++) {
        snprintf(name, sizeof(name), "many%d.mp4", i);
        w[i] = many_begin(at(path[i], name), "mp4", "h264_videotoolbox", i % 2 == 1 ? "videotoolbox_vld" : "", "");
        CHECK(w[i] > 0);
        pion_ffmpeg_test_told(w[i], "require_sw", told);
        by_software += told[3] != 0;
    }
    for (int i = 0; i < n; i++) {
        many_end(w[i]);
    }
    for (int i = 0; i < n; i++) {
        many_plays(path[i]);
        CHECK(unlink(path[i]) == 0);
    }
    printf("%d films at once, %d of them by the software, and all play\n", n, by_software);
    CHECK(by_software > 0);
    free(path);
    free(w);
}
#endif

// A Mac keeps only some 30 encoders of its chip open, for all programs together, and refuses the next. Then Apple's software
// makes that film, which is told all that the chip was told but the quality; so it is where there is no chip. Here the chip
// only seems to be full, since to fill it would take it from the tests beside this one. By hand PION_FFMPEG_TEST_CHIP_FULL
// says how many films to make at once, 40 are enough.
static void test_many_h264(void) {
#if defined(PION_FFMPEG_BUILD) && defined(PION_FFMPEG_TESTING) && defined(__APPLE__) && TARGET_OS_OSX
    enum { OF_CHIP, OF_SOFTWARE, OF_NOBODY };
    static const struct {
        const char *encoder, *pixels, *options;
        int full, asked; // how many encoders the chip refuses, and how many it is asked for: always 2 where there is no chip
        int by;          // the chip where there is one, and else, but for HEVC, the software
        const char *says[2];
    } ROWS[] = {{"h264_videotoolbox", "", "", 0, 1, OF_CHIP, {"", ""}},
                {"h264_videotoolbox", "", "", 9, 2, OF_SOFTWARE, {"", ""}},
                {"h264_videotoolbox", "", "", 1, 2, OF_CHIP, {"", ""}}, // there was room again
                {"h264_videotoolbox", "videotoolbox_vld", "", 9, 2, OF_SOFTWARE, {"", ""}},
                {"h264_videotoolbox", "", "allow_sw=1", 9, 2, OF_SOFTWARE, {"", ""}},
                {"h264_videotoolbox", "", "require_sw=1", 9, 0, OF_SOFTWARE, {"", ""}},
                {"h264_videotoolbox", "", "allow_sw=0", 9, 1, OF_NOBODY, {"H.264 of 320x180", "allow_sw=1"}}, // each number
                {"h264_videotoolbox", "", "allow_sw=0", 8, 1, OF_NOBODY, {"H.264 of 320x180", "allow_sw=1"}},
#if defined(__aarch64__) // FFmpeg takes a quality for Apple's processors only
                {"h264_videotoolbox", "", "flags=+qscale\nglobal_quality=7670", 9, 2, OF_NOBODY, {"H.264 of 320x180", "say a bit_rate"}},
#endif
                {"hevc_videotoolbox", "", "allow_sw=1", 0, 1, OF_CHIP, {"", ""}},
                {"hevc_videotoolbox", "", "allow_sw=1", 9, 2, OF_SOFTWARE, {"", ""}},
                {"hevc_videotoolbox", "", "", 7, 1, OF_NOBODY, {"HEVC of 320x180", "allow_sw=1"}}};
    // What is wrong with the options is said at once, and neither the chip nor the software is asked for the same again.
    static const struct {
        const char *encoder, *options, *says;
    } WRONG[] = {{"h264_videotoolbox", "nonsense=1", "nonsense"},
#if defined(__aarch64__)
                 {"h264_videotoolbox", "flags=+qscale\nglobal_quality=7670\nnonsense=1", "nonsense"},
#endif
                 {"h264_videotoolbox", "ALLOW_SW=1", "ALLOW_SW"},
                 {"hevc_videotoolbox", "allow_sw=1\nnonsense=1", "nonsense"}};
    char from[512], to[512], why[512];
    AVCodecParameters *first = NULL;
    many_end(many_begin(at(from, "many.mkv"), "matroska", "ffv1", "", ""));
    at(to, "many.mp4");
    for (size_t i = 0; i < sizeof(ROWS) / sizeof(ROWS[0]); i++) {
        for (int by_writer = 1; by_writer >= 0; by_writer--) {
            int64_t told[4] = {0}, says[4] = {0}, info[4], st;
            int in_software = 0;
            pion_ffmpeg_test_chip_is_full(ROWS[i].full);
            if (by_writer) {
                int64_t w = many_begin(to, "mp4", ROWS[i].encoder, ROWS[i].pixels, ROWS[i].options);
                st = w > 0 ? 0 : w;
                pion_ffmpeg_strerror((int32_t)st, why, sizeof(why));
                if (w > 0) {
                    pion_ffmpeg_test_told(w, "require_sw", told);
                    in_software = told[3] != 0;
                    CHECK(told[0] > 0 && (!in_software || told[1] == 0)); // the software knows no quality
                    many_end(w);
                }
            } else {
                int64_t t = pion_ffmpeg_transcode_open(1);
                tc_out_t o = {.path = to, .video = ROWS[i].encoder, .pixels = ROWS[i].pixels, .video_options = ROWS[i].options};
                CHECK(t > 0 && tc_output(t, &o) == 0 && tc_input(t, from, 0, 0) == 0 && tc_start(t, "") == 0);
                st = tc_steps(t, info);
                pion_ffmpeg_strerror((int32_t)st, why, sizeof(why));
                EQ(pion_ffmpeg_transcode_hardware(t, says), 0);
                EQ(pion_ffmpeg_transcode_close(t), 0);
                in_software = st == 0 && says[2] == 0;
            }
            int asked = ROWS[i].full - pion_ffmpeg_test_chip_is_full(0), has_chip = is_at_hand(ROWS[i].encoder, "allow_sw=0");
            printf("%s \"%s\", the chip refuses %d and is asked %d times: %s\n", ROWS[i].encoder, ROWS[i].options, ROWS[i].full, asked,
                   st != 0 ? why : in_software ? "software" : "chip");
            CHECK(asked == ROWS[i].asked || (ROWS[i].by == OF_CHIP && asked == 2 && !has_chip));
            if (ROWS[i].by == OF_NOBODY) {
                CHECK(st < 0 && strstr(why, ROWS[i].says[0]) != NULL && strstr(why, ROWS[i].says[1]) != NULL && access(to, F_OK) != 0);
                continue;
            }
            EQ(st, 0);
            CHECK(in_software == (ROWS[i].by == OF_SOFTWARE) || !has_chip);
            many_plays(to);
            AVCodecParameters *one = many_says(to);
            if (first == NULL) {
                first = one;
            } else if (one->codec_id == AV_CODEC_ID_H264) {
                CHECK(one->codec_tag == first->codec_tag && one->width == MANY_W && one->height == MANY_H && one->format == first->format);
                CHECK(one->profile == first->profile && one->color_range == first->color_range && one->color_space == first->color_space);
                CHECK(one->color_primaries == first->color_primaries && one->color_trc == first->color_trc);
            }
            if (one != first) {
                avcodec_parameters_free(&one);
            }
            CHECK(unlink(to) == 0);
        }
    }
    avcodec_parameters_free(&first);
    CHECK(unlink(from) == 0);
    for (size_t i = 0; i < sizeof(WRONG) / sizeof(WRONG[0]); i++) {
        pion_ffmpeg_test_chip_is_full(0);
        int64_t st = many_begin(to, "mp4", WRONG[i].encoder, "", WRONG[i].options);
        pion_ffmpeg_strerror((int32_t)st, why, sizeof(why)); // before the next call, which forgets why
        int asked = -pion_ffmpeg_test_chip_is_full(0), has_chip = is_at_hand(WRONG[i].encoder, "allow_sw=0");
        printf("%s \"%s\", asked %d times: %s\n", WRONG[i].encoder, WRONG[i].options, asked, why);
        CHECK(access(to, F_OK) != 0);
        if (has_chip) {
            CHECK(st == PION_FFMPEG_E_BAD_OPTION && asked == 1 && strstr(why, WRONG[i].says) != NULL);
        } else { // the software is asked in the end, which may know no quality either
            CHECK(asked == 2 && (st == PION_FFMPEG_E_BAD_OPTION || strstr(WRONG[i].options, "qscale") != NULL));
        }
    }
    const char *real = getenv("PION_FFMPEG_TEST_CHIP_FULL");
    if (real != NULL) {
        many_at_once(atoi(real));
    }
#else
    printf("skipped: more films at once than the chip of a Mac takes\n");
#endif
}

static int tc_files(void) {
    int n = 0;
#if defined(_WIN32)
    char all[600];
    struct _finddata_t found;
    snprintf(all, sizeof(all), "%s/*", g_dir);
    intptr_t d = _findfirst(all, &found);
    CHECK(d != -1);
    do {
        n++;
    } while (_findnext(d, &found) == 0);
    _findclose(d);
#else
    DIR *d = opendir(g_dir);
    CHECK(d != NULL);
    while (readdir(d) != NULL) {
        n++;
    }
    closedir(d);
#endif
    return n;
}

static void tc_settle(void) {
#if defined(PION_FFMPEG_TESTING)
    for (int i = 0; pion_ffmpeg_transcode_left() != 0; i++) {
        CHECK(i < 5000);
        sleep_ms(1);
    }
#else
    sleep_ms(200);
#endif
}

static const int TC_MS[TC_N] = {0,   40,  80,  120, 160, 200, 217, 240, 300, 303, 320, 360, 400, 440, 480,
                              520, 900, 940, 980, 1020, 1060, 1100, 1133, 1140, 1180, 1220, 1260, 1300, 1340, 1380};

static void tc_same_sound(const tc_seen_t *s, int at, int from, int n) {
    CHECK(s->samples >= at + n);
    for (int i = 0; i < n; i++) {
        EQ(s->pcm[at + i], tc_sample(from + i, 0));
    }
}

// Nothing said: all stays as it is.
static void test_transcode_as_is(void) {
    static const struct {
        enum AVPixelFormat pixels;
        const char *layout;
        int laced, hdr;
    } LIKE[] = {{AV_PIX_FMT_YUV420P, "stereo", 0, 0},    {AV_PIX_FMT_YUV420P10, "5.1(side)", 0, 1},
                {AV_PIX_FMT_YUV444P, "mono", 0, 0},      {AV_PIX_FMT_YUV422P10, "quad", 0, 0},
                {AV_PIX_FMT_YUV420P, "stereo", 1, 0},    {AV_PIX_FMT_GRAY8, "stereo", 0, 0}};
    char in[512], out[512];
    static tc_seen_t a, b;
    for (int i = 0; i < 6; i++) {
        if (!takes(PLAIN, i + 2, 3)) { // ASan has the one that says how bright it is
            continue;
        }
        tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = LIKE[i].pixels,
                                              .n = TC_N, .ms = i == 0 ? TC_MS : NULL, .layout = LIKE[i].layout, .samples = 57600,
                                              .hdr = LIKE[i].hdr, .laced = LIKE[i].laced, .sar = {4, 3}});
        EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(out, "t2.mkv"), .video = "ffv1", .audio = "pcm_s16le", .variable = i == 0}), 0);
        tc_see(in, &a);
        tc_see(out, &b);
        EQ(a.n, TC_N);
        EQ(b.n, TC_N);
        for (int k = 0; k < TC_N; k++) {
            EQ(b.us[k], a.us[k]);
            EQ(b.level[k], k);
            CHECK(b.crc[k] == a.crc[k]);
        }
        EQ(b.format, LIKE[i].pixels);
        EQ(b.w, TC_W);
        EQ(b.trc, a.trc);
        EQ(b.range, AVCOL_RANGE_MPEG);
        EQ(b.laced, a.laced);
        EQ(b.sar_num * 3, b.sar_den * 4);
        EQ(b.cll, LIKE[i].hdr ? 1000 : 0);
        EQ(b.samples, 57600);
        tc_same_sound(&b, 0, 0, 57600);
        CHECK(strcmp(b.layout, a.layout) == 0 && strcmp(b.title, "A film") == 0 && strcmp(b.location, "+52-013/") == 0);
        CHECK(strcmp(b.language[0], "eng") == 0 && strcmp(b.language[1], "ger") == 0);
        free(a.pcm);
        free(b.pcm);
    }
    // Uneven times beside an encoder that counts pictures; and, with nothing said, on the ticks of the usual rate.
    tc_make(in, (tc_film_t){.format = "matroska", .video = "ffv1", .pixels = AV_PIX_FMT_YUV420P, .n = TC_N, .ms = TC_MS});
    for (int i = 0; i < 2; i++) {
        EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(out, "t2.mp4"), .video = "mpeg4", .bits = 1000000, .variable = i}), 0);
        tc_see(out, &b);
        CHECK(i == 0 ? b.n >= TC_N - 3 : b.n == TC_N); // the rate that FFmpeg guesses has no room for all, and MP4 before 7.0 none for a gap
        for (int k = 0; k < b.n; k++) {
            CHECK(i == 0 ? TC_MS[b.level[k]] * 1000 <= b.us[k] + 40000 : b.us[k] == TC_MS[k] * 1000);
        }
        unlink(out);
    }
    at(out, "t2.mkv");
    // Its tags can stay behind, or give way.
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1", .tag = "Mine"}), 0);
    tc_see(out, &b);
    CHECK(strcmp(b.title, "Mine") == 0 && b.location[0] != 0);
    free(b.pcm);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1", .untagged = 1}), 0);
    tc_see(out, &b);
    CHECK(b.title[0] == 0 && b.location[0] == 0);
    free(b.pcm);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1", .tag = ""}), 0);
    tc_see(out, &b);
    CHECK(b.title[0] == 0 && b.location[0] != 0);
    free(b.pcm);
    unlink(in);
    unlink(out);
    printf("ok transcode as it is\n");
}

// Pictures and samples exactly from here to there, though the only keyframe is the first.
static void test_transcode_cut(void) {
    char in[512], out[512];
    static tc_seen_t s;
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = TC_N, .samples = 57600});
    tc_make(at(out, "t3.ts"), (tc_film_t){.format = "mpegts", .video = "mpeg2video", .audio = "mp2", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = TC_N, .samples = 57600});
    const char *from[2] = {in, out};
    char to[512];
    at(to, "t2.mkv");
    for (int k = 0; k < 2; k++) {
        EQ(tc_one(from[k], 320, 720, (tc_out_t){.path = to, .video = "ffv1", .audio = "pcm_s16le"}), 0);
        tc_see(to, &s);
        EQ(s.n, 10);
        for (int i = 0; i < 10; i++) {
            EQ(s.level[i], 8 + i);
            CHECK(llabs(s.us[i] - 40000 * i) <= 1000);
        }
        EQ(s.samples, 19200);
        if (k == 0) {
            tc_same_sound(&s, 0, 15360, 19200);
        }
        free(s.pcm);
    }
    // To the end; from between two pictures the next one comes, at the tick that is nearest to its time.
    EQ(tc_one(in, 1010, 0, (tc_out_t){.path = to, .video = "ffv1", .audio = "pcm_s16le"}), 0);
    tc_see(to, &s);
    EQ(s.n, 4);
    EQ(s.level[0], 26);
    EQ(s.us[0], 40000);
    free(s.pcm);
    // Behind the end there is nothing.
    int files = tc_files();
    EQ(tc_one(in, 5000, 0, (tc_out_t){.path = at(out, "t4.mkv"), .video = "ffv1", .audio = "pcm_s16le"}), PION_FFMPEG_E_EMPTY);
    EQ(tc_files(), files);
    unlink(in);
    unlink(to);
    unlink(at(out, "t3.ts"));
    printf("ok transcode cut\n");
}

// How like a moving picture is to itself after an encoder: its PSNR in decibels.
static uint8_t *tc_ref(int64_t *len) {
    char path[2][512];
    int64_t info[4];
    int64_t h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.path = at(path[0], "t7.yuv"), .format = "rawvideo", .video = "rawvideo", .pixels = "yuv420p", .maps = {"[v]"}}), 0);
    EQ(tc_input(h, at(path[1], "t4.mp4"), 0, 0), 0);
    EQ(tc_start(h, "testsrc2=s=640x480:r=25:d=0.8[v]"), 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    uint8_t *one = slurp(path[0], len);
    unlink(path[0]);
    CHECK(*len == (int64_t)640 * 480 * 3 / 2 * 20);
    return one;
}

static double tc_likeness(const uint8_t *one, int64_t n0, const char *options) {
    char path[3][512];
    int64_t n1, info[4];
    double sum = 0;
    int64_t h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.path = at(path[0], "t6.mkv"), .video = "mpeg4", .video_options = options,
                                .pixels = "yuv420p", .maps = {"[v]"}}), 0);
    EQ(tc_input(h, at(path[1], "t4.mp4"), 0, 0), 0);
    EQ(tc_start(h, "testsrc2=s=640x480:r=25:d=0.8[v]"), 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    EQ(tc_one(path[0], 0, 0, (tc_out_t){.path = at(path[2], "t8.yuv"), .format = "rawvideo", .video = "rawvideo"}), 0);
    unlink(path[0]);
    uint8_t *two = slurp(path[2], &n1);
    unlink(path[2]);
    CHECK(n0 == n1);
    for (int64_t i = 0; i < n0; i++) {
        int d = (int)one[i] - (int)two[i];
        sum += d * d;
    }
    free(two);
    return 10 * log10(255.0 * 255 * (double)n0 / sum);
}

// Rates, sizes, the way up, sound of another kind.
static void test_transcode_changed(void) {
    char in[512], turned[512], out[512];
    static tc_seen_t s;
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = TC_N, .samples = 57600});
    at(out, "t2.mkv");
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1", .fps = 50, .maps = {"0:v"}}), 0);
    tc_see(out, &s);
    CHECK(s.n >= 59 && s.n <= 60);
    for (int i = 0; i < s.n; i++) {
        EQ(s.us[i], 20000 * i);
        CHECK(s.level[i] == i / 2 || s.level[i] == (i + 1) / 2);
    }
    free(s.pcm);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1", .fps = 5, .maps = {"0:v"}}), 0);
    tc_see(out, &s);
    EQ(s.n, 8); // the last one stands twice more, as with the program
    for (int i = 0; i < 8; i++) {
        EQ(s.us[i], 200000 * i);
        CHECK(i < 2 ? s.level[i] == i : s.level[i] == 5 * i - 6);
    }
    free(s.pcm);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1", .w = 32, .pixels = "yuv444p", .audio = "flac", .channels = 1, .rate = 44100}), 0);
    tc_see(out, &s);
    CHECK(s.w == 32 && s.h == 24 && s.n == TC_N && s.format == AV_PIX_FMT_YUV444P);
    CHECK(s.rate == 44100 && s.channels == 1 && abs(s.samples - 52920) < 64);
    free(s.pcm);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1", .vf = "crop=32:32:0:0,scale=iw:ih*2", .audio = "pcm_s16le", .af = "volume=0", .maps = {"0:a", "0:v:0", "0:a:1?"}}), 0);
    tc_see(out, &s);
    CHECK(s.w == 32 && s.h == 64 && s.n == TC_N && s.streams == 2 && s.samples > 57000);
    EQ(s.pcm[5000], 0);
    free(s.pcm);

    // Upright, and nothing is left that says otherwise.
    static const int32_t LEFT[9] = {0, -65536, 0, 65536, 0, 0, 0, 0, 1 << 30}, OVER[9] = {-65536, 0, 0, 0, -65536, 0, 0, 0, 1 << 30};
    make(at(turned, "t3.mp4"), NAMES("mp4\0\0mpeg4\0\0\0" AAC), 400000);
    lay(turned, at(in, "t4.mp4"), LEFT, (AVRational){4, 3});
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1"}), 0);
    tc_see(out, &s);
    CHECK(s.w == H && s.h == W && s.turned == 0 && s.sar_num * 4 == s.sar_den * 3 && s.n == FRAMES);
    lay(turned, in, OVER, (AVRational){1, 1});
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1"}), 0);
    tc_see(out, &s);
    CHECK(s.w == W && s.h == H && s.turned == 0);

    // A usual encoder with nothing said does not spoil the picture, though FFmpeg by itself would give it 200 kbit/s.
    if (has_all(PLAIN)) {
        int64_t ref_len = 0;
        uint8_t *ref = tc_ref(&ref_len);
        double good = tc_likeness(ref, ref_len, NULL), poor = tc_likeness(ref, ref_len, "b=200000\n");
        free(ref);
        CHECK(good > 42 && good > poor + 10);
    }
    unlink(in);
    unlink(turned);
    unlink(out);
    unlink(at(in, "t1.mkv"));
    printf("ok transcode changed\n");
}

// A film says itself how loud its center is in stereo. FFmpeg before 8 asks for that too late.
static void test_transcode_center(void) {
    if (avcodec_find_encoder_by_name("ac3") == NULL) {
        puts("skipped: transcode center, no encoder");
        return;
    }
    char in[512], quiet[512], loud[512], out[512];
    static tc_seen_t s, l;
    at(in, "t1.mkv");
    at(out, "t2.mkv");
    tc_make(in, (tc_film_t){.format = "matroska", .audio = "pcm_s16le", .layout = "5.1(side)", .samples = 57600});
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(quiet, "t3.mkv"), .audio = "ac3", .audio_options = "center_mixlev=0.5\n"}), 0);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(loud, "t5.mkv"), .audio = "ac3", .audio_options = "center_mixlev=0.707\n"}), 0);
    EQ(tc_one(quiet, 0, 0, (tc_out_t){.path = out, .audio = "pcm_s16le", .channels = 2}), 0);
    tc_see(out, &s);
    EQ(tc_one(loud, 0, 0, (tc_out_t){.path = out, .audio = "pcm_s16le", .channels = 2}), 0);
    tc_see(out, &l);
    CHECK(s.channels == 2 && s.samples > 57000 && s.samples == l.samples);
#if LIBAVFILTER_VERSION_MAJOR >= 11
    double apart = 0;
    for (int i = 0; i < s.samples; i++) {
        apart += abs(s.pcm[i] - l.pcm[i]);
    }
    CHECK(apart / s.samples > 100);
#endif
    free(s.pcm);
    free(l.pcm);
    unlink(quiet);
    unlink(loud);
    unlink(in);
    unlink(out);
    puts("ok transcode center");
}

// Several in, several out.
static void test_transcode_graph(void) {
    char a[512], b[512], out[3][512], more[512];
    static tc_seen_t s;
    int64_t info[4];
    tc_make(at(a, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                         .n = 10, .samples = 19200});
    tc_make(at(b, "t2.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                         .n = 10, .first = 30, .samples = 19200});
    for (int i = 0; i < 3; i++) {
        at(out[i], (const char *[]){"t3.mkv", "t4.mkv", "t5.avi"}[i]);
    }
    int64_t h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.path = out[0], .video = "ffv1", .audio = "pcm_s16le"}), 0);
    EQ(tc_input(h, a, 0, 0), 0);
    EQ(tc_input(h, b, 80, 0), 0);
    EQ(tc_start(h, "[0:v][0:a][1:v][1:a]concat=v=1:a=1"), 0);
    EQ(tc_steps(h, info), 0);
    CHECK(info[0] == 720000 || info[0] == 680000); // before 6.0 `concat` does not say how long its last picture lasts
    EQ(pion_ffmpeg_transcode_close(h), 0);
    tc_see(out[0], &s);
    EQ(s.n, 18);
    for (int i = 0; i < 18; i++) {
        EQ(s.level[i], i < 10 ? i : 22 + i);
        EQ(s.us[i], 40000 * i);
    }
    EQ(s.samples, 34560);
    tc_same_sound(&s, 0, 0, 19200);
    tc_same_sound(&s, 19200, 3840, 15360);
    free(s.pcm);

    h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.path = out[0], .video = "ffv1", .audio = "pcm_s16le", .maps = {"[x]", "0:a", "1:a"}}), 0);
    EQ(tc_output(h, &(tc_out_t){.path = out[1], .video = "ffv1", .maps = {"[y]"}}), 0);
    EQ(tc_output(h, &(tc_out_t){.path = out[2], .maps = {"1:v"}, .vf = "negate"}), 0);
    EQ(tc_input(h, a, 0, 0), 0);
    EQ(tc_input(h, b, 0, 0), 0);
    EQ(tc_start(h, "[0:v]split[x][s];[s]scale=32:-2[y]"), 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    tc_see(out[0], &s);
    CHECK(s.n == 10 && s.w == TC_W && s.videos == 1 && s.audios == 2 && s.samples == 19200);
    free(s.pcm);
    tc_see(out[1], &s);
    CHECK(s.n == 10 && s.w == 32 && s.h == 24 && s.streams == 1);
    tc_see(out[2], &s);
    CHECK(s.n == 10 && s.streams == 1 && s.level[0] > 10);

    // A relative path stays the file that it was at the start: the graph is built later, on another thread.
    char here[1024];
    static const char listed[] = "[0:v]lut3d=t.cube[v]\0t.cube";
    write_opposite(at(more, "t.cube"));
    h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.path = out[0], .video = "ffv1", .maps = {"[v]"}}), 0);
    EQ(tc_input(h, a, 0, 0), 0);
    CHECK(getcwd(here, sizeof(here)) != NULL && chdir(g_dir) == 0);
    EQ(pion_ffmpeg_transcode_start(h, listed, sizeof(listed), 1), 0);
    CHECK(chdir(here) == 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    tc_see(out[0], &s);
    CHECK(s.n == 10 && s.level[0] > 10);
    CHECK(unlink(more) == 0);

    // Pictures out of nothing, as long as the sound.
    h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.path = out[0], .video = "ffv1", .audio = "pcm_s16le", .maps = {"[c]", "0:a"}}), 0);
    EQ(tc_input(h, a, 0, 0), 0);
    EQ(tc_start(h, "color=c=red:s=32x32:r=10:d=1[c]"), 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    tc_see(out[0], &s);
    CHECK(s.n == 10 && s.w == 32 && s.samples == 19200);
    free(s.pcm);

    // Both at once; and one input for two ends of a graph and a stream of its own.
    h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.path = out[0], .video = "ffv1", .maps = {"v", "0:v"}}), 0);
    EQ(tc_input(h, a, 0, 0), 0);
    EQ(tc_start(h, "[0:v][0:v]hstack[v]"), 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    tc_see(out[0], &s);
    CHECK(s.n == 10 && s.w == 2 * TC_W && s.videos == 2);

    // A graph waits for its second input while the first goes elsewhere too, with times before 0: that must not run ahead.
    h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.path = out[0], .audio = "pcm_s16le", .maps = {"[m]"}}), 0);
    EQ(tc_output(h, &(tc_out_t){.path = out[1], .video = "ffv1", .audio = "pcm_s16le", .maps = {"0:a", "0:v"}, .af = "asetpts=PTS-9600",
                                .vf = "setpts=PTS-0.2/TB"}), 0);
    EQ(tc_input(h, a, 0, 0), 0);
    EQ(tc_input(h, b, 0, 0), 0);
    EQ(tc_start(h, "[0:v]nullsink;[0:a][1:a]amerge[m]"), 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    tc_see(out[0], &s);
    CHECK(s.samples == 19200 && s.channels == 4);
    free(s.pcm);

    // Nothing for one of the outputs: no film without a picture, and none of the others.
    int files = tc_files();
    for (int i = 0; i < 2; i++) {
        h = pion_ffmpeg_transcode_open(1);
        EQ(tc_output(h, &(tc_out_t){.path = out[i], .video = "ffv1", .maps = {"0:v"}}), 0);
        EQ(tc_output(h, &(tc_out_t){.path = at(more, "t6.mkv"), .video = "ffv1", .maps = {"0:v"}, .vf = i == 0 ? "trim=start=10" : "select=0"}), 0);
        EQ(tc_input(h, a, 0, 0), 0);
        EQ(tc_start(h, ""), 0);
        EQ(tc_steps(h, info), PION_FFMPEG_E_EMPTY);
        EQ(pion_ffmpeg_transcode_close(h), 0);
        EQ(tc_files(), files);
    }
    // Times that no film has.
    EQ(tc_one(a, 0, 0, (tc_out_t){.path = more, .video = "ffv1", .maps = {"0:v"}, .vf = "setpts=N+4000000000000000000"}), PION_FFMPEG_E_BAD_GRAPH);
    unlink(a);
    unlink(b);
    for (int i = 0; i < 3; i++) {
        unlink(out[i]);
    }
    printf("ok transcode graph\n");
}

// SVT-AV1 has its own ways of going wrong (`is_svt`).
static void test_transcode_av1(void) {
    char in[512], out[512];
    static tc_seen_t s;
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .pixels = AV_PIX_FMT_YUV420P, .n = 6});
    at(out, "t2.mkv");
    int before = tc_files(), has = pion_ffmpeg_has_codec("libsvtav1", 9, 1);
    const AVCodec *codec = avcodec_find_encoder_by_name("libsvtav1");
    const AVClass *svt = codec == NULL ? NULL : codec->priv_class;
    int vision = svt != NULL && av_opt_find(&svt, "dolbyvision", NULL, 0, AV_OPT_SEARCH_FAKE_OBJ) != NULL;
    const struct {
        int w;
        const char *vf, *options;
        int32_t want;
    } to[] = {{128, NULL, "crf=20\npreset=10\nsvtav1-params=lp=1\n", 0},
              {128, NULL, "preset=10\nsvtav1-params=lpp=2\n", PION_FFMPEG_E_BAD_OPTION},
              {128, NULL, "preset=10\nprofile=2\nsvtav1-params=lp=1\n", AVERROR(EINVAL)},
              {128, NULL, "preset=10\ndolbyvision=1\nsvtav1-params=lp=1\n", vision ? AVERROR(EINVAL) : PION_FFMPEG_E_BAD_OPTION}, // not the list's fault
              {0, NULL, "preset=10\n", PION_FFMPEG_E_BAD_ARG},                        // 64 x 48
              {128, "trim=start=100", "preset=10\n", PION_FFMPEG_E_EMPTY}};
    for (size_t k = 0; k < sizeof(to) / sizeof(to[0]); k++) {
        if (!takes(ASAN, (int)k, 5)) {
            continue;
        }
        EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "libsvtav1", .w = to[k].w, .vf = to[k].vf, .video_options = to[k].options}),
           has ? to[k].want : PION_FFMPEG_E_NO_CODEC);
        if (has && to[k].want == 0) {
            tc_see(out, &s);
            EQ(s.n, 6);
            EQ(s.w, 128);
            free(s.pcm);
            unlink(out);
        }
        EQ(tc_files(), before);
    }
    unlink(in);
    printf(has ? "ok transcode AV1\n" : "skipped: transcode AV1, no encoder, which is said\n");
}

// A stream that changes its size on the way goes on in the first one.
static void test_transcode_reshaped(void) {
    char a[512], b[512], out[512];
    int64_t n[2];
    static tc_seen_t s;
    tc_make(at(a, "t1.ts"), (tc_film_t){.format = "mpegts", .video = "mpeg2video", .pixels = AV_PIX_FMT_YUV420P, .n = 10});
    tc_make(at(b, "t2.ts"), (tc_film_t){.format = "mpegts", .video = "mpeg2video", .pixels = AV_PIX_FMT_YUV420P, .n = 10, .first = 30, .w = 96, .h = 80});
    uint8_t *one = slurp(a, &n[0]), *two = slurp(b, &n[1]);
    FILE *f = fopen(a, "wb");
    CHECK(f != NULL && fwrite(one, 1, (size_t)n[0], f) == (size_t)n[0] && fwrite(two, 1, (size_t)n[1], f) == (size_t)n[1] && fclose(f) == 0);
    free(one);
    free(two);
    EQ(tc_one(a, 0, 0, (tc_out_t){.path = at(out, "t3.mkv"), .video = "ffv1"}), 0);
    tc_see(out, &s);
    EQ(s.w, TC_W);
    CHECK(s.n >= 19 && s.level[8] == 8 && s.level[s.n - 1] == 39); // FFmpeg's decoder may lose the last one before the change
    unlink(a);
    unlink(b);
    unlink(out);
    printf("ok transcode reshaped\n");
}

typedef struct {
    int64_t h;
    int after_us;
    atomic_int gone;
} tc_closer_t;

static void *tc_close_later(void *arg) {
    tc_closer_t *c = arg;
    sleep_us(c->after_us);
    EQ(pion_ffmpeg_transcode_close(c->h), 0);
    atomic_store(&c->gone, 1);
    return NULL;
}

// Two passes: the second one knows what the first one saw.
static void test_transcode_passes(void) {
    char in[512], stats[512], out[512];
    static tc_seen_t s;
    enum { PN = 16, PSAMPLES = 19200 };
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = PN, .samples = PSAMPLES});
    at(stats, "t2.txt");
    tc_out_t first = {.format = "matroska", .video = "mpeg4", .bits = 300000, .pass = 1, .stats = stats, .vf = "hflip"};
    EQ(tc_one(in, 0, 0, first), 0);
    int64_t n = 0;
    free(slurp(stats, &n));
    CHECK(n > 0);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(out, "t3.mkv"), .video = "mpeg4", .bits = 300000, .pass = 2, .stats = stats, .audio = "pcm_s16le",
                                              .vf = "hflip"}), 0);
    tc_see(out, &s);
    CHECK(s.n == PN && s.samples >= PSAMPLES);
    free(s.pcm);
    // The file is there only once it is whole, and until then an older one stays.
    char empty[512];
    int files = tc_files();
    first.stats = at(empty, "t4.txt");
    first.vf = "trim=start=10";
    EQ(tc_one(in, 0, 0, first), PION_FFMPEG_E_EMPTY);
    EQ(tc_files(), files);
    first.stats = stats;
    EQ(tc_one(in, 0, 0, first), PION_FFMPEG_E_EMPTY);
    int64_t same = 0;
    free(slurp(stats, &same));
    EQ(same, n);
    first.stats = "/no/such/folder/x.txt";
    EQ(tc_one(in, 0, 0, first), AVERROR(ENOENT));
    first.stats = empty;
    first.vf = "hflip";
    for (int i = 0; i < 40; i++) {
        if (!has_try(i)) {
            continue;
        }
        int64_t h = pion_ffmpeg_transcode_open(1), info[4];
        EQ(tc_output(h, &first), 0);
        EQ(tc_input(h, in, 0, 0), 0);
        EQ(tc_start(h, ""), 0);
        pthread_t t;
        tc_closer_t c = {.h = h, .after_us = i * 100};
        CHECK(pthread_create(&t, NULL, tc_close_later, &c) == 0);
        int32_t st = tc_steps(h, info);
        CHECK(st == 0 || st == PION_FFMPEG_E_BAD_HANDLE);
        pthread_join(t, NULL);
        EQ(tc_files(), files + (st == 0));
        if (st == 0) {
            free(slurp(empty, &same));
            EQ(same, n);
            unlink(empty);
        }
    }
    tc_settle();
    first.stats = stats;
    first.video = "ffv1x";
    EQ(tc_one(in, 0, 0, first), PION_FFMPEG_E_NO_CODEC);
    first.video = "mjpeg";
    EQ(tc_one(in, 0, 0, first), PION_FFMPEG_E_NO_PASSES);
    unlink(in);
    unlink(stats);
    unlink(out);
    printf("ok transcode passes\n");
}

// The library makes the file, so FFmpeg must not cut it to nothing again: Btrfs and ext4 then write all of it to the disk
// as it is closed (`open_fresh`). A copy, a film and the statistics of a first pass each open theirs twice.
static void test_fresh_files(void) {
#if COUNTS_OPENS
    char in[512], out[512], stats[512];
    int64_t actual = 0;
    tc_make(at(in, "f1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .pixels = AV_PIX_FMT_YUV420P, .n = TC_N});
    at(out, "f2.mkv");
    at(stats, "f3.txt");
    for (int i = 0; i < 3; i++) {
        atomic_store(&g_part_opens, 0);
        atomic_store(&g_part_cuts, 0);
        if (i == 0) {
            EQ(copy(in, out, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        } else if (i == 1) {
            EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "mpeg4"}), 0);
        } else {
            EQ(tc_one(in, 0, 0, (tc_out_t){.format = "matroska", .video = "mpeg4", .bits = 300000, .pass = 1, .stats = stats}), 0);
        }
        EQ(atomic_load(&g_part_opens), 2);
        EQ(atomic_load(&g_part_cuts), 0);
    }
    unlink(in);
    unlink(out);
    unlink(stats);
    printf("ok fresh files\n");
#else
    printf("skipped: fresh files, only the plain build with glibc sees who opens a file\n");
#endif
}

// x265 takes the pass in the same list as what the caller says to it.
static void test_transcode_x265(void) {
    char in[512], stats[512], out[512];
    if (pion_ffmpeg_has_codec("libx265", 7, 1) != 1) {
        printf("skipped: transcode x265, no encoder\n");
        return;
    }
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .pixels = AV_PIX_FMT_YUV420P, .n = TC_N});
    at(out, "t2.mkv");
    at(stats, "t3.txt");
    for (int pass = 1; pass <= 2; pass++) {
        EQ(tc_one(in, 0, 0, (tc_out_t){.path = pass == 1 ? NULL : out, .format = "matroska", .video = "libx265", .w = 128, .bits = 300000, .pass = pass,
                                       .stats = stats, .video_options = "preset=ultrafast\nx265-params=keyint=7:scenecut=0:log-level=none:pools=none:frame-threads=1\n"}), 0);
        int64_t n = 0;
        uint8_t *data = slurp(stats, &n);
        CHECK(av_strnstr((const char *)data, "keyint=7 ", (size_t)n) != NULL);
        free(data);
    }
    AVFormatContext *f = NULL;
    AVPacket *pkt = av_packet_alloc();
    int keys = 0;
    CHECK(pkt != NULL && avformat_open_input(&f, out, NULL, NULL) == 0);
    while (av_read_frame(f, pkt) >= 0) {
        keys += (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        av_packet_unref(pkt);
    }
    CHECK(keys >= 4);
    av_packet_free(&pkt);
    avformat_close_input(&f);
    unlink(in);
    unlink(out);
    char more[600];
    snprintf(more, sizeof(more), "%s.cutree", stats);
    unlink(more);
    unlink(stats);
    printf("ok transcode x265\n");
}

// What cannot be is refused before a file is there, and whoever waits at an outlet hears of it.
static void test_transcode_refused(void) {
    char in[512], out[512];
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = 5, .samples = 9600});
    at(out, "t2.mkv");
    int files = tc_files();
    const struct {
        tc_out_t o;
        int32_t why;
    } NO[] = {
        {{.path = out, .video = "nothing"}, PION_FFMPEG_E_NO_CODEC},
        {{.path = out, .video = "aac"}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "mpeg4", .video_options = "nothing=1\n"}, PION_FFMPEG_E_BAD_OPTION},
        {{.path = out, .video = "mpeg4", .pixels = "rgb24"}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .options = "nothing=1\n"}, PION_FFMPEG_E_BAD_OPTION},
        {{.path = out, .maps = {"0:v:1"}}, PION_FFMPEG_E_NO_STREAM},
        {{.path = out, .maps = {"0:s"}}, PION_FFMPEG_E_NO_STREAM},
        {{.path = out, .maps = {"1:v"}}, PION_FFMPEG_E_NO_STREAM},
        {{.path = out, .maps = {"[v]"}}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .maps = {"video"}}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .maps = {"0:a"}, .video = "ffv1", .audio = "pcm_s16le"}, PION_FFMPEG_E_NO_STREAM},
        {{.path = out, .maps = {"0:v"}, .af = "volume=1"}, PION_FFMPEG_E_NO_STREAM},
        {{.path = out, .video = "ffv1", .maps = {"0:v"}, .vf = "split"}, PION_FFMPEG_E_BAD_GRAPH},
        {{.path = out, .video = "ffv1", .maps = {"0:v"}, .vf = "volume=1"}, PION_FFMPEG_E_BAD_GRAPH},
        {{.path = out, .video = "ffv1", .maps = {"0:v"}, .vf = "nothing"}, PION_FFMPEG_E_NO_FILTER},
        {{.path = out, .video = "ffv1", .maps = {"0:v"}, .vf = "movie=/etc/passwd"}, PION_FFMPEG_E_FILTER_REFUSED},
        {{.path = out, .index_first = 1}, PION_FFMPEG_E_MP4_ONLY},
        {{.path = out, .format = "hls"}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .w = -1}, PION_FFMPEG_E_BAD_ARG},
        {{.path = "/no/such/folder/x.mkv", .video = "ffv1", .audio = "pcm_s16le"}, AVERROR(ENOENT)},
    };
    for (size_t i = 0; i < sizeof(NO) / sizeof(NO[0]); i++) {
        if (!takes(ASAN, (int)i, 5)) {
            continue;
        }
        int32_t st = tc_one(in, 0, 0, NO[i].o);
        if (st != NO[i].why) {
            fprintf(stderr, "refusal %d\n", (int)i);
        }
        EQ(st, NO[i].why);
        EQ(tc_files(), files);
    }
    EQ(tc_one(in, 200, 100, (tc_out_t){.path = out}), PION_FFMPEG_E_BAD_ARG);
    EQ(tc_one(out, 0, 0, (tc_out_t){.path = out}), AVERROR(ENOENT));
    int64_t none = pion_ffmpeg_transcode_open(1), nothing[4];
    EQ(pion_ffmpeg_transcode_step(none, 0, nothing), PION_FFMPEG_E_STATE); // before it has any output
    EQ(pion_ffmpeg_transcode_close(none), 0);
    static const struct {
        const char *graph;
        int32_t why;
    } BAD[] = {{"[0:v]null[x]", PION_FFMPEG_E_BAD_GRAPH},           // nobody takes it
               {"[0:v]split[v][v2]", PION_FFMPEG_E_BAD_GRAPH},      // nor all of it
               {"[0:a]null[v]", PION_FFMPEG_E_BAD_GRAPH},           // sound for pictures
               {"[2:v]null[v]", PION_FFMPEG_E_NO_STREAM},
               {"[x]null[v]", PION_FFMPEG_E_BAD_GRAPH},
               {"[0:v]null[v]", PION_FFMPEG_E_BAD_ARG},             // with a filter of the output's behind it
               {"[0:a]anull[v]", PION_FFMPEG_E_BAD_ARG}};
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        int64_t h = pion_ffmpeg_transcode_open(1), info[4];
        EQ(tc_output(h, &(tc_out_t){.path = out, .video = i == 6 ? NULL : "ffv1", .audio = i == 6 ? "pcm_s16le" : NULL,
                                    .maps = {i == 0 ? "0:v" : "[v]"}, .vf = i == 5 ? "scale=32:32" : NULL, .af = i == 6 ? "volume=1" : NULL}), 0);
        EQ(tc_input(h, in, 0, 0), 0);
        EQ(tc_start(h, BAD[i].graph), BAD[i].why);
        EQ(pion_ffmpeg_transcode_step(h, 0, info), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_transcode_close(h), 0);
    }
    EQ(tc_files(), files);

    // An outlet, whichever output or input is the one.
    for (int i = 0; i < 4; i++) {
        int64_t outlet = pion_ffmpeg_outlet_new(1 << 20, 30000), h = pion_ffmpeg_transcode_open(1);
        uint8_t *piece = NULL;
        int32_t kind;
        CHECK(outlet > 0);
        tc_out_t o = {.outlet = outlet, .format = i == 1 ? "nothing" : "mpegts", .video = "mpeg2video"};
        if (i == 0) {
            CHECK(tc_output(h, &(tc_out_t){.path = out, .format = "nothing"}) < 0);
        }
        int32_t st = tc_output(i == 3 ? 0 : h, &o);
        CHECK((st == 0) == (i == 2));
        if (i == 2) {
            CHECK(tc_input(h, out, 0, 0) < 0);
        }
        EQ(pion_ffmpeg_transcode_close(h), 0);
        EQ(pion_ffmpeg_outlet_next(outlet, 5000, &piece, &kind), PION_FFMPEG_E_OUTLET_BROKEN);
        EQ(pion_ffmpeg_outlet_close(outlet), 0);
    }
    unlink(in);
    printf("ok transcode refused\n");
}

// Ended at any moment: no file is left and nothing hangs. `stop` leaves whole ones.
static void test_transcode_ended(void) {
    char in[512], out[2][512];
    int64_t info[4];
    static tc_seen_t s;
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = 60, .samples = 115200, .w = TC_W, .h = TC_H});
    at(out[0], "t2.mkv");
    at(out[1], "t3.mp4");
    int files = tc_files();
    for (int i = 0; i < 24; i++) {
        if (!has_try(i)) {
            continue;
        }
        int64_t h = pion_ffmpeg_transcode_open(1);
        EQ(tc_output(h, &(tc_out_t){.path = out[0], .video = "ffv1", .audio = "pcm_s16le"}), 0);
        EQ(tc_output(h, &(tc_out_t){.path = out[1], .video = "mpeg4", .audio = "aac", .audio_options = AAC_QUICK}), 0);
        EQ(tc_input(h, in, 0, 0), 0);
        EQ(tc_start(h, ""), 0);
        if (i % 4 == 0) { // nobody steps: all stands still until it is closed
            sleep_ms(i);
            EQ(pion_ffmpeg_transcode_close(h), 0);
        } else {
            pthread_t t;
            tc_closer_t c = {.h = h, .after_us = i * 300};
            CHECK(pthread_create(&t, NULL, tc_close_later, &c) == 0);
            int32_t st = 1;
            while (st == 1) {
                st = pion_ffmpeg_transcode_step(h, i % 4 == 2 ? 1000 : 1, info);
            }
            CHECK(st == 0 || st == PION_FFMPEG_E_BAD_HANDLE);
            pthread_join(t, NULL);
            if (st == 0) {
                unlink(out[0]);
                unlink(out[1]);
            }
        }
        EQ(tc_files(), files);
    }
    tc_settle();

    for (int i = 0; i < 2; i++) {
        int64_t h = pion_ffmpeg_transcode_open(1);
        EQ(tc_output(h, &(tc_out_t){.path = out[0], .video = "ffv1", .audio = "pcm_s16le"}), 0);
        EQ(tc_output(h, &(tc_out_t){.path = out[1], .video = "mpeg4", .audio = "aac", .audio_options = AAC_QUICK}), 0);
        EQ(tc_input(h, in, 0, 0), 0);
        EQ(tc_start(h, ""), 0);
        while (i == 1 && pion_ffmpeg_transcode_step(h, 1, info) == 1 && info[0] < 400000) {
        }
        EQ(pion_ffmpeg_transcode_stop(h), 0);
        EQ(tc_steps(h, info), i == 0 ? PION_FFMPEG_E_EMPTY : 0);
        EQ(pion_ffmpeg_transcode_close(h), 0);
        EQ(pion_ffmpeg_transcode_stop(h), PION_FFMPEG_E_BAD_HANDLE);
        EQ(tc_files(), files + 2 * i);
    }
    for (int i = 0; i < 2; i++) {
        tc_see(out[i], &s);
        CHECK(s.n >= 8 && s.n < 60 && s.samples > 0);
        for (int k = 0; k < s.n && k < 50; k++) {
            CHECK(s.us[k] - s.us[0] == 40000 * k && s.level[k] == k);
        }
        free(s.pcm);
        unlink(out[i]);
    }
    tc_settle();
    unlink(in);
    printf("ok transcode ended\n");
}

// Broken inputs and full disks: an error and no file. An output may take the place of its input.
static void test_transcode_broken(void) {
    char in[512], out[512];
    static tc_seen_t s;
    int64_t n;
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = TC_N, .samples = 57600});
    at(out, "t2.mkv");
    EQ(tc_one(in, 0, 400, (tc_out_t){.path = in, .video = "ffv1", .audio = "pcm_s16le"}), 0);
    tc_see(in, &s);
    EQ(s.n, 10);
    free(s.pcm);

    make_frames(in, NAMES("mp4\0\0mpeg4\0\0\0aac\0"), 400000, 24); // what the damage hits depends on each byte
    uint8_t *data = slurp(in, &n);
    int files = tc_files(), failed = 0, lost = 0;
    for (int i = 0; i < 12; i++) { // what the decoders do not hide is an error
        if (!takes(ASAN, i, 5)) {
            continue;
        }
        FILE *f = fopen(in, "wb");
        uint8_t *copy = malloc((size_t)n);
        CHECK(f != NULL && copy != NULL);
        memcpy(copy, data, (size_t)n);
        for (int64_t k = n / 4 + i * 131; k < n * 3 / 4; k += 23 + i * i * 9) {
            copy[k] ^= 0x5a;
        }
        CHECK(fwrite(copy, 1, (size_t)n, f) == (size_t)n && fclose(f) == 0);
        free(copy);
        int32_t st = tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "ffv1", .audio = "pcm_s16le"});
        EQ(tc_files(), files + (st == 0));
        failed += st != 0;
        if (st == AVERROR_INVALIDDATA) { // whoever wants the rest goes on
            int64_t h = pion_ffmpeg_transcode_open(1), info[4];
            EQ(tc_output(h, &(tc_out_t){.path = out, .video = "ffv1", .audio = "pcm_s16le"}), 0);
            EQ(tc_input(h, in, 0, 0), 0);
            EQ(tc_start(h, ""), 0);
            while ((st = tc_steps(h, info)) == AVERROR_INVALIDDATA) {
                lost++;
            }
            EQ(st, 0);
            EQ(pion_ffmpeg_transcode_step(h, 0, info), 0);
            EQ(pion_ffmpeg_transcode_close(h), 0);
            tc_see(out, &s);
            CHECK(s.n >= 12 && s.samples > 0);
            free(s.pcm);
        }
        unlink(out);
    }
    CHECK(!has_all(ASAN) || (failed > 0 && lost > 0));
    free(data);
    // Times that are out of all bounds are an error or a film, never a sum that overflows.
    static const int64_t far[] = {INT64_MAX - (INT64_C(1) << 40), INT64_MIN + (INT64_C(1) << 40), INT64_C(1) << 61, INT64_C(1) << 59,
                                  -(INT64_C(1) << 59), INT64_C(1) << 53, INT64_C(1) << 50, -(INT64_C(1) << 50)};
    char odd[512];
    at(odd, "t3.bin");
    make_frames(in, NAMES("mp4\0\0mpeg4\0\0\0" AAC), 400000, 10);
    for (int k = 0; k < 8 * 2 * 2; k++) {
        if (!takes(ASAN, k, 5)) {
            continue;
        }
        int nut = k / 2 % 2;
        shift(in, odd, nut ? "nut" : "matroska", k % 2 * 40, far[k / 4] / (nut ? 4 : 1));
        if (has_all(ASAN)) {
            CHECK(tc_one(odd, 0, 0, (tc_out_t){.path = out, .video = "mpeg4", .audio = "pcm_s16le"}) <= 0);
            unlink(out);
            CHECK(tc_one(odd, 120, 280, (tc_out_t){.path = out, .video = "mpeg4", .audio = "pcm_s16le"}) <= 0);
            unlink(out);
        } else {
            CHECK(tc_one(odd, k % 2 ? 120 : 0, k % 2 ? 280 : 0, (tc_out_t){.path = out, .video = "mpeg4", .audio = "pcm_s16le"}) <= 0);
            unlink(out);
        }
    }
    unlink(odd);
#if !defined(_WIN32)
    tc_make(in, (tc_film_t){.format = "matroska", .video = "ffv1", .pixels = AV_PIX_FMT_YUV420P, .n = 4, .w = 320, .h = 240});
    struct rlimit old, small;
    CHECK(getrlimit(RLIMIT_FSIZE, &old) == 0);
    small = old;
    small.rlim_cur = 65536;
    signal(SIGXFSZ, SIG_IGN);
    CHECK(setrlimit(RLIMIT_FSIZE, &small) == 0);
    int32_t st = tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "rawvideo"});
    CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
    EQ(st, AVERROR(EFBIG));
    EQ(tc_files(), files);
#endif
    tc_settle();
    unlink(in);
    printf("ok transcode broken\n");
}

static void *tc_take(void *arg) {
    taken_t *t = arg;
    out_take(t->end, -1, t);
    return NULL;
}

// Into an outlet, piece by piece, as slowly as somebody takes them.
static void test_transcode_outlet(void) {
    char in[512], out[512];
    static tc_seen_t s;
    int64_t info[4];
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = 40, .samples = 76800});
    int64_t outlet = pion_ffmpeg_outlet_new(65536, 30000), h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.outlet = outlet, .format = "mpegts", .video = "mpeg2video", .bits = 3000000, .audio = "mp2"}), 0);
    EQ(tc_input(h, in, 0, 0), 0);
    EQ(tc_start(h, ""), 0);
    taken_t t = {.end = outlet};
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, tc_take, &t) == 0);
    EQ(tc_steps(h, info), 0);
    pthread_join(thread, NULL);
    EQ(t.end, 0);
    EQ(info[2], t.len);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
    FILE *f = fopen(at(out, "t2.ts"), "wb");
    CHECK(f != NULL && fwrite(t.data, 1, (size_t)t.len, f) == (size_t)t.len && fclose(f) == 0);
    free(t.data);
    tc_see(out, &s);
    EQ(s.n, 40);
    free(s.pcm);

    // Nobody takes: a step waits, and `close` ends it.
    outlet = pion_ffmpeg_outlet_new(16384, 30000);
    h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.outlet = outlet, .format = "mpegts", .video = "mpeg2video", .bits = 3000000}), 0);
    EQ(tc_input(h, in, 0, 0), 0);
    EQ(tc_start(h, ""), 0);
    tc_closer_t c = {.h = h, .after_us = 100000};
    CHECK(pthread_create(&thread, NULL, tc_close_later, &c) == 0);
    EQ(tc_steps(h, info), PION_FFMPEG_E_BAD_HANDLE);
    pthread_join(thread, NULL);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
    tc_settle();
    unlink(in);
    unlink(out);
    printf("ok transcode outlet\n");
}

// A GIF gets the best colours of each picture; sound alone, and pictures alone.
static void test_transcode_kinds(void) {
    char in[512], out[512];
    static tc_seen_t s;
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "ffv1", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = TC_N, .samples = 57600});
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(out, "t2.gif")}), 0);
    tc_see(out, &s);
    CHECK(s.n == TC_N && s.streams == 1);
    unlink(out);

    // Closing a GIF transcode halfway (header written, trailer not) must not leak the muxer's `prev_pkt`.
    int64_t th = pion_ffmpeg_transcode_open(1);
    CHECK(th > 0);
    EQ(tc_output(th, &(tc_out_t){.path = at(out, "t2_abort.gif")}), 0);
    EQ(tc_input(th, in, 0, 0), 0);
    EQ(tc_start(th, ""), 0);
    int64_t tinfo[4] = {0};
    int32_t trc = 1;
    for (int i = 0; i < 500 && trc == 1 && tinfo[2] == 0; i++) {
        trc = pion_ffmpeg_transcode_step(th, 0, tinfo);
        if (trc == 1 && tinfo[2] == 0) {
            sleep_ms(1);
        }
    }
    CHECK(trc == 1 && tinfo[2] > 0);
    EQ(pion_ffmpeg_transcode_close(th), 0);
    tc_settle();
    unlink(out);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(out, "t2.wav")}), 0);
    tc_see(out, &s);
    CHECK(s.streams == 1 && s.samples == 57600);
    tc_same_sound(&s, 0, 0, 57600);
    free(s.pcm);
    unlink(out);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(out, "t2.mp4"), .video = "mpeg4", .index_first = 1, .audio = "aac", .audio_options = AAC_QUICK}), 0);
    tc_see(out, &s);
    CHECK(s.n == TC_N && s.streams == 2 && s.samples >= 57600);
    free(s.pcm);
    int64_t n;
    uint8_t *data = slurp(out, &n);
    CHECK(memcmp(data + 4 + AV_RB32(data), "moov", 4) == 0);
    free(data);
    unlink(out);
    unlink(in);
    printf("ok transcode kinds\n");
}

// The packets of the first stream of a kind, as they lie in the file.
typedef struct {
    int n;
    int64_t pts[256], dts[256]; // ms
    int size[256], key[256];
    uint32_t crc[256];
} tc_list_t;

static void tc_list(const char *path, enum AVMediaType type, tc_list_t *l) {
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    memset(l, 0, sizeof(*l));
    CHECK(pkt != NULL && avformat_open_input(&in, path, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    int at = av_find_best_stream(in, type, -1, -1, NULL, 0);
    CHECK(at >= 0);
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == at) {
            CHECK(l->n < 256);
            l->pts[l->n] = av_rescale_q(pkt->pts, in->streams[at]->time_base, (AVRational){1, 1000});
            l->dts[l->n] = av_rescale_q(pkt->dts, in->streams[at]->time_base, (AVRational){1, 1000});
            l->size[l->n] = pkt->size;
            l->key[l->n] = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            l->crc[l->n++] = av_crc(av_crc_get_table(AV_CRC_32_IEEE), 0, pkt->data, (size_t)pkt->size);
        }
        av_packet_unref(pkt);
    }
    avformat_close_input(&in);
    av_packet_free(&pkt);
}

// `n` packets of `b` are those of `a` from `from` on, `late` ms later.
static void tc_same_packets(const tc_list_t *a, int from, const tc_list_t *b, int n, int64_t late, int line) {
    for (int i = 0; i < n; i++) {
        int k = from + i;
        if (k >= a->n || i >= b->n || a->size[k] != b->size[i] || a->crc[k] != b->crc[i] || llabs(a->pts[k] + late - b->pts[i]) > 1) {
            fprintf(stderr, "line %d: packet %d of %d is not the input's %d of %d\n", line, i, b->n, k, a->n);
            exit(1);
        }
    }
}

// One input, of which the beginning may be hidden.
static int32_t tc_hiding(const char *from, int from_ms, int to_ms, tc_out_t o) {
    int64_t h = pion_ffmpeg_transcode_open(1), info[4];
    int32_t st = tc_output(h, &o);
    st = st != 0 ? st
                 : pion_ffmpeg_transcode_input(h, from, (int64_t)strlen(from), NULL, 0, from_ms * INT64_C(1000),
                                               to_ms > 0 ? to_ms * INT64_C(1000) : PION_FFMPEG_UNKNOWN, 1, NULL, 0);
    st = st == 0 ? tc_start(h, "") : st;
    st = st == 0 ? tc_steps(h, info) : st;
    EQ(pion_ffmpeg_transcode_close(h), 0);
    return st;
}

// One stream goes over as it is while the other is encoded.
static void test_transcode_copied(void) {
    enum { N = 20, SAMPLES = 38400, N_CUT = 40, SAMPLES_CUT = 76800 };
    char in[512], out[512], small[512];
    static tc_seen_t s;
    static tc_list_t a, b;
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "mpeg4", .audio = "mp2", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = N, .samples = SAMPLES, .gop = 5, .sar = {4, 3}});
    static const char *const TO[] = {"t2.mkv", "t2.mp4", "t2.mov", "t2.ts", "t2.nut", "t2.avi"};
    for (int i = 0; i < 6; i++) {
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        at(out, TO[i]);
        EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "copy", .audio = i == 5 ? "mp2" : "aac", .audio_options = i == 5 ? NULL : AAC_QUICK}), 0);
        tc_see(out, &s);
        CHECK(s.n == N && s.streams == 2 && s.samples >= SAMPLES - 1152);
        CHECK(s.sar_num * 3 == s.sar_den * 4 || i == 3); // MPEG-TS leaves that to the pictures, and knows no title
        for (int k = 0; k < N && i != 5; k++) { // AVI has no times for pictures that change places
            CHECK(s.level[k] == k && llabs(s.us[k] - s.us[0] - 40000 * k) <= 1000);
        }
        CHECK(strcmp(s.title, "A film") == 0 || i == 3 || i == 5);
        free(s.pcm);
        tc_list(in, AVMEDIA_TYPE_VIDEO, &a);
        tc_list(out, AVMEDIA_TYPE_VIDEO, &b);
        EQ(b.n, a.n);
        if (i < 3) {
            tc_same_packets(&a, 0, &b, N, b.pts[0] - a.pts[0], __LINE__);
        }
        unlink(out);
        EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = i == 3 ? "mpeg2video" : "mpeg4", .w = 32, .bits = 1000000, .audio = "copy"}), 0);
        tc_see(out, &s);
        CHECK(s.n == N && s.w == 32 && s.samples >= SAMPLES - 1152);
        free(s.pcm);
        tc_list(in, AVMEDIA_TYPE_AUDIO, &a);
        tc_list(out, AVMEDIA_TYPE_AUDIO, &b);
        EQ(b.n, a.n);
        if (i != 3 && i != 5) { // there each packet has a header of its own, or no time
            tc_same_packets(&a, 0, &b, a.n, b.pts[0] - a.pts[0], __LINE__);
        }
        unlink(out);
    }

    // Whole beside a small one, and all of it copied.
    int64_t info[4], h = pion_ffmpeg_transcode_open(1);
    at(out, "t2.mkv");
    EQ(tc_output(h, &(tc_out_t){.path = out, .video = "copy", .audio = "copy"}), 0);
    EQ(tc_output(h, &(tc_out_t){.path = at(small, "t3.mp4"), .video = "mpeg4", .w = 32, .audio = "copy"}), 0);
    EQ(tc_input(h, in, 0, 0), 0);
    EQ(tc_start(h, ""), 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    int64_t late = 0;
    for (int k = 0; k < 2; k++) { // both as much later as the sound began before 0, where the input has it so
        tc_list(in, k == 0 ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO, &a);
        tc_list(out, k == 0 ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO, &b);
        EQ(b.n, a.n);
        late = k == 0 ? b.pts[0] - a.pts[0] : late;
        CHECK(late >= 0 && late <= 11);
        tc_same_packets(&a, 0, &b, a.n, late, __LINE__);
    }
    tc_see(small, &s);
    CHECK(s.n == N && s.w == 32 && s.samples >= SAMPLES - 1152);
    free(s.pcm);
    unlink(small);

    // A part: with pictures that are copied all of it starts at their keyframe, unless the rest is only hidden.
    tc_make(in, (tc_film_t){.format = "matroska", .video = "mpeg4", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P, .n = N_CUT,
                            .samples = SAMPLES_CUT, .gop = 10});
    tc_list(in, AVMEDIA_TYPE_VIDEO, &a);
    int key = 0;
    for (int k = 0; k < a.n; k++) {
        key = a.key[k] && a.pts[k] <= 700 ? k : key;
    }
    int first = (int)a.pts[key] / 40;
    CHECK(first > 0 && first < 17);
    EQ(tc_one(in, 700, 1500, (tc_out_t){.path = out, .video = "copy", .audio = "pcm_s16le"}), 0);
    tc_see(out, &s);
    CHECK(s.n >= 37 - first && s.n <= 41 - first && s.us[0] <= 1000 && s.sound_us <= 1000);
    for (int k = 0; k < s.n; k++) { // the last may be one from behind the end that a picture before it needs
        CHECK(s.level[k] == first + k || (k == s.n - 1 && s.level[k] > first + k && s.level[k] <= 40));
        CHECK(llabs(s.us[k] - 40000 * (s.level[k] - first)) <= 1000);
    }
    EQ(s.samples, 48 * (1500 - 40 * first));
    tc_same_sound(&s, 0, 48 * 40 * first, s.samples);
    free(s.pcm);
    EQ(tc_one(in, 700, 1500, (tc_out_t){.path = out, .video = "ffv1", .audio = "copy"}), 0); // sound can start nearly anywhere
    tc_see(out, &s);
    CHECK(s.n == 20 && s.level[0] == 18 && s.samples >= 48 * 790 && s.samples <= 48 * 850);
    free(s.pcm);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(small, "t3.mp4"), .video = "copy", .maps = {"0:v"}}), 0);
    EQ(tc_hiding(small, 700, 0, (tc_out_t){.path = at(out, "t2.mp4"), .video = "copy"}), 0);
    tc_see(out, &s);
    tc_list(out, AVMEDIA_TYPE_VIDEO, &b);
    CHECK(s.n >= 22 && s.n <= 23 && s.level[0] == N_CUT - s.n && s.us[0] < 40000);
    CHECK(b.n == a.n - key && b.pts[0] < 0);
    for (int i = 0; i < b.n; i++) { // the picture that is on then is shown from there on
        if (a.pts[key + i] == 680) {
            EQ(b.pts[i], 0);
            b.pts[i] = b.pts[0] - a.pts[key] + 680;
        }
    }
    tc_same_packets(&a, key, &b, b.n, b.pts[0] - a.pts[key], __LINE__);
    // Stream-copying that edit-list MP4 again into MP4 must keep the leading hidden pictures hidden
    // in both plain and hide_before_start modes; into MKV (no edit list) it is refused (`COPY_EDITS`).
    {
        char hid_in[512], multi[512];
        at(hid_in, "t2_hid.mp4");
        EQ(rename(out, hid_in), 0);
        int expect_first = s.level[0];
        for (int mode = 0; mode < 2; mode++) {
            EQ(mode == 0 ? tc_one(hid_in, 0, 0, (tc_out_t){.path = out, .video = "copy"})
                         : tc_hiding(hid_in, 0, 0, (tc_out_t){.path = out, .video = "copy"}),
               0);
            tc_see(out, &s);
            CHECK(s.n >= 22 && s.n <= 23 && s.level[0] == expect_first && llabs(s.us[0]) <= 1000);
            unlink(out);
        }
        for (int from_ms = 0; from_ms < 20; from_ms += 10) { // the picture that is on needs the keyframe that is hidden
            EQ(tc_one(hid_in, from_ms, 0, (tc_out_t){.path = at(out, "t2_hid.mkv"), .video = "copy"}), PION_FFMPEG_E_COPY_EDITS);
            CHECK(fopen(out, "rb") == NULL);
        }
        unlink(hid_in);

        // Multi-edit MP4 with permanently hidden pictures between edits: crossing the seam is refused
        // with `COPY_EDITS`, while a cut staying within the first edit still copies cleanly.
        make_edits(small, at(multi, "t2_multi.mp4"), 200, 400, 700, 600);
        at(out, "t2.mp4");
        EQ(tc_one(multi, 0, 0, (tc_out_t){.path = out, .video = "copy"}), PION_FFMPEG_E_COPY_EDITS);
        CHECK(fopen(out, "rb") == NULL);
        EQ(tc_hiding(multi, 0, 0, (tc_out_t){.path = out, .video = "copy"}), PION_FFMPEG_E_COPY_EDITS);
        CHECK(fopen(out, "rb") == NULL);
        EQ(tc_one(multi, 0, 280, (tc_out_t){.path = out, .video = "copy"}), 0);
        tc_see(out, &s);
        CHECK(s.n >= 6 && s.level[0] == 5 && llabs(s.us[0]) <= 1000);
        unlink(out);
        unlink(multi);

        // End-trimmed single-edit MP4 (trailing discarded GOPs): Transcoder whole copy into MP4 succeeds
        // and ends at the edit's end (does not expose trailing discarded GOPs).
        char trim_mp4[512], dup_mp4[512];
        dress(small, at(trim_mp4, "t2_trim.mp4"), "mp4", 0, 1000000);
        one_edit(trim_mp4, 200, 600);
        EQ(tc_one(trim_mp4, 0, 0, (tc_out_t){.path = out, .video = "copy"}), 0);
        tc_see(out, &s);
        CHECK(s.n >= 14 && s.n <= 18 && llabs(s.us[0]) <= 1000);
        free(s.pcm);
        unlink(out);
        unlink(trim_mp4);

        // Multi-edit MP4 where edit 2 ends earlier in the media than edit 1 (so edit 2's trailing discarded
        // packets are visible in edit 1): cutting edit 2 to EOF must keep `AV_PKT_FLAG_DISCARD` intact
        // so the output ends at edit 2's end rather than running on into the discarded tail.
        make_edits(small, at(multi, "t2_tail.mp4"), 300, 800, 200, 400);
        EQ(tc_one(multi, 900, 0, (tc_out_t){.path = out, .video = "copy"}), 0);
        tc_see(out, &s);
        CHECK(s.n >= 7 && s.n <= 14); // edit 2 is 400 ms (10 frames), NOT 1400 ms to media EOF
        free(s.pcm);
        unlink(out);
        unlink(multi);

        // MP4 with no edit list and a 0-delta `stts` duplicate DTS: Transcoder copies cleanly into MP4.
        make_frames(at(dup_mp4, "t2_dup.mp4"),
                    NAMES("mp4\0\0mpeg4\0\0g=10\nbf=0\nqmax=4\nsc_threshold=1000000000\n\0" AAC), 2000000, 40);
        dup_dts_stts(dup_mp4);
        EQ(tc_one(dup_mp4, 0, 0, (tc_out_t){.path = out, .video = "copy"}), 0);
        tc_see(out, &s);
        EQ(s.n, 40);
        free(s.pcm);
        unlink(out);
        unlink(dup_mp4);
    }

    // Asked for what a copy cannot do.
    at(out, "t2.mkv");
    int files = tc_files();
    const struct {
        tc_out_t o;
        int32_t why;
    } NO[] = {
        {{.path = out, .video = "copy", .w = 32}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "copy", .fps = 5}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "copy", .variable = 1}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "copy", .bits = 1000000}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "copy", .pixels = "yuv420p"}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "copy", .video_options = "g=5\n"}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "copy", .vf = "hflip"}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "copy", .stats = "x", .pass = 1}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "ffv1", .audio = "copy", .rate = 44100}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "ffv1", .audio = "copy", .channels = 1}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "ffv1", .audio = "copy", .audio_options = "x=1\n"}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "ffv1", .audio = "copy", .af = "volume=1"}, PION_FFMPEG_E_BAD_ARG},
        {{.path = out, .video = "ffv1", .audio = "copy", .second = "pcm_s16le", .af = "volume=1", .maps = {"0:v", "0:a", "0:a"}},
         PION_FFMPEG_E_BAD_ARG}, // one track of two
        {{.path = out, .format = "webm", .video = "copy", .maps = {"0:v"}}, PION_FFMPEG_E_CONTAINER},
        {{.path = out, .format = "webm", .audio = "copy", .maps = {"0:a"}}, PION_FFMPEG_E_CONTAINER},
    };
    for (size_t i = 0; i < sizeof(NO) / sizeof(NO[0]); i++) {
        if (!takes(ASAN, (int)i, 5)) {
            continue;
        }
        int32_t st = tc_one(in, 0, 0, NO[i].o);
        if (st != NO[i].why) {
            fprintf(stderr, "refusal %d\n", (int)i);
        }
        EQ(st, NO[i].why);
    }
    EQ(tc_hiding(in, 700, 0, (tc_out_t){.path = out, .video = "copy", .audio = "copy"}), PION_FFMPEG_E_MP4_ONLY);
    EQ(tc_hiding(small, 700, 0, (tc_out_t){.path = at(out, "t2.mp4"), .video = "mpeg4"}), PION_FFMPEG_E_BAD_ARG);
    unlink(out);
    h = pion_ffmpeg_transcode_open(1);
    EQ(tc_output(h, &(tc_out_t){.path = at(out, "t2.mkv"), .video = "copy", .maps = {"[v]"}}), 0);
    EQ(tc_input(h, in, 0, 0), 0);
    EQ(tc_start(h, "[0:v]null[v]"), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    EQ(tc_files(), files);
    unlink(small);

    // Its H.264 has lengths where AVI wants start codes.
    make_tiny(at(small, "t3.mkv"), 0, 2, 0, 12800);
    EQ(tc_one(small, 0, 0, (tc_out_t){.path = at(out, "t2.avi"), .video = "copy"}), PION_FFMPEG_E_CONTAINER);
    unlink(small);

    // Closed at any moment, and stopped: after four tenths of a second, and as soon as there is anything to keep.
    tc_make(in, (tc_film_t){.format = "matroska", .video = "mpeg4", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P, .n = 60,
                            .samples = 115200, .gop = 10});
    unlink(at(out, "t2.mkv"));
    files = tc_files();
    for (int i = 0; i < 24; i++) {
        if (!has_try(i)) {
            continue;
        }
        h = pion_ffmpeg_transcode_open(1);
        EQ(tc_output(h, &(tc_out_t){.path = out, .video = i % 2 ? "copy" : "ffv1", .audio = i % 2 ? "flac" : "copy"}), 0);
        EQ(tc_input(h, in, 0, 0), 0);
        EQ(tc_start(h, ""), 0);
        int32_t st = 1;
        info[0] = 0;
        for (int k = 0; k < i && i < 16 && st == 1; k++) {
            st = pion_ffmpeg_transcode_step(h, 0, info);
        }
        if (i >= 14) {
            while (st == 1 && (i < 16 ? info[0] < 400000 : info[0] == 0)) {
                st = pion_ffmpeg_transcode_step(h, 0, info);
            }
            EQ(pion_ffmpeg_transcode_stop(h), 0);
            EQ(tc_steps(h, info), 0);
            EQ(pion_ffmpeg_transcode_close(h), 0);
            tc_see(out, &s);
            CHECK(i < 16 ? s.n >= 8 && s.samples > 0 : s.n > 0 || s.samples > 0);
            CHECK(llabs((int64_t)s.n * 40000 - (int64_t)s.samples * 1000000 / 48000) <= 250000); // both end at one time
            for (int k = 0; k < FFMIN(s.n, 50); k++) {
                CHECK(s.level[k] == k || (k == s.n - 1 && s.level[k] <= k + 2)); // others may refer to the last
            }
            free(s.pcm);
            unlink(out);
        }
        EQ(i >= 14 ? 0 : pion_ffmpeg_transcode_close(h), 0);
        EQ(tc_files(), files);
    }
    tc_settle();
    unlink(in);
    printf("ok transcode copied\n");
}

// Inputs that break off: says so once all that came is encoded, and keeps it when it is told to stop. `behind` is a
// second clip.
static int32_t tc_breaks(const char *in, const char *behind, int end_ms, tc_out_t o, int clip, const char *graph, int32_t *was) {
    int64_t h = pion_ffmpeg_transcode_open(1), info[4];
    int before = tc_files();
    EQ(tc_output(h, &o), 0);
    EQ(tc_input(h, in, 0, end_ms), 0);
    EQ(behind == NULL ? 0 : tc_input(h, behind, 0, 0), 0);
    EQ(tc_start(h, graph), 0);
    int32_t st = tc_steps(h, info);
    *was = (int32_t)info[3];
    if (st == PION_FFMPEG_E_INPUT_CUT) {
        char said[256], name[32];
        snprintf(name, sizeof(name), "clip %d breaks off", clip);
        for (int i = 0; i < 2; i++) { // it stays so, and nothing is at the path yet
            pion_ffmpeg_strerror(st, said, sizeof(said));
            CHECK((strstr(said, name) != NULL || strstr(said, "picture") != NULL) && strstr(said, "keep_cut") == NULL);
            EQ(pion_ffmpeg_transcode_step(h, i * 20, info), st);
            EQ(info[3], 1);
        }
        CHECK(info[0] > 0);
        EQ(pion_ffmpeg_transcode_stop(h), 0);
        EQ(tc_steps(h, info), 0);
        EQ(info[3], 1);
    }
    EQ(pion_ffmpeg_transcode_close(h), 0);
    EQ(tc_files(), before + 1);
    return st;
}

static int tc_pictures(const took_t *t) {
    int n = 0;
    for (int i = 0; i < t->n; i++) {
        n += t->f[i].kind == 1;
    }
    return n;
}

static void test_transcode_cut_off(void) {
    static const struct {
        const char *name, *names;
        int64_t len;
    } all[] = {
        {"i.mp4", NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0g=6\nbf=2\n\0" AAC_FULL)},
        {"f.mp4", NAMES("mp4\0movflags=+frag_keyframe+empty_moov+default_base_moof\n\0mpeg4\0\0g=6\n\0" AAC_FULL)},
        {"i.mkv", NAMES("matroska\0\0mpeg4\0\0g=6\nbf=2\n\0" AAC_FULL)},
        {"i.avi", NAMES("avi\0\0mpeg4\0\0g=6\n\0pcm_s16le\0")},
        {"i.flv", NAMES("flv\0\0flv\0\0g=6\n\0" AAC_FULL)},
        {"i.ts", NAMES("mpegts\0\0mpeg2video\0\0g=6\n\0mp2\0")},
    };
    char film[512], broken[512], out[512], apart[512];
    static took_t some;
    static tc_seen_t s;
    int32_t was = 0;
    int64_t len = 0;
    at(out, "b2.mkv");
    for (size_t k = 0; k < sizeof(all) / sizeof(all[0]); k++) {
        if (!cut_can_make(all[k].name)) {
            continue;
        }
        int any_k = has_all(ASAN);
        for (int i = 0; !any_k && i < 6; i++) {
            for (int how = 0; how < 4; how++) {
                any_k |= takes(ASAN, ((int)k * 6 + i) * 4 + how, 23);
            }
        }
        if (!any_k) {
            continue;
        }
        make_frames_wh(at(film, all[k].name), all[k].names, all[k].len, 0, 24, 32, 16);
        snprintf(broken, sizeof(broken), "%s/cut-%s", g_dir, all[k].name);
        uint8_t *data = slurp(film, &len);
        int told = 0;
        for (int i = 0; i < 6; i++) {
            int any = 0;
            for (int how = 0; how < 4; how++) {
                any |= takes(ASAN, ((int)k * 6 + i) * 4 + how, 23);
            }
            if (!any) {
                continue;
            }
            put_file(broken, data, len * (55 + 5 * i) / 100 + i);
            int64_t r = reader(broken, 1, 1);
            if (r == AVERROR_INVALIDDATA && strcmp(all[k].name, "f.mp4") == 0) {
                continue; // as in `test_broken_off`
            }
            int32_t rc = (int32_t)cut_read(r, &some);
            EQ(pion_ffmpeg_reader_close(r), 0);
            told += rc != 0;
            // The transcoder says what a reader says, and has as many pictures.
            for (int how = 0; how < 3; how++) {
                tc_out_t o = {.path = out, .video = how == 1 ? "copy" : "ffv1", .audio = how == 2 ? "copy" : "pcm_s16le", .variable = how != 1};
                if (how > 0 && (strcmp(all[k].name, "i.flv") == 0 || strcmp(all[k].name, "i.avi") == 0)) {
                    continue; // whose codec or times Matroska cannot hold
                }
                if (!takes(ASAN, ((int)k * 6 + i) * 4 + how, 23)) {
                    continue;
                }
                EQ(tc_breaks(broken, NULL, 0, o, 1, "", &was), rc);
                EQ(was, rc != 0);
                tc_see(out, &s);
                EQ(s.n, tc_pictures(&some));
                CHECK(s.samples > 0);
                free(s.pcm);
                unlink(out);
                EQ(tc_breaks(broken, NULL, 240, o, 1, "", &was), 0); // what lies before the place is all that this one needs
                EQ(was, 0);
                unlink(out);
            }
            if (takes(ASAN, ((int)k * 6 + i) * 4 + 3, 23)) {
                int files = tc_files();
                EQ(tc_one(broken, 0, 0, (tc_out_t){.path = out, .video = "mpeg4", .audio = "pcm_s16le"}), rc);
                EQ(tc_files(), files + (rc == 0));
                unlink(out);
            }
        }
        printf("    %s: told at %d of 6\n", all[k].name, told);
        CHECK(!has_all(ASAN) || (strcmp(all[k].name, "i.ts") == 0 ? told == 0 : told >= (strncmp(all[k].name, "i.m", 3) == 0 ? 6 : 1)));
        free(data);
        unlink(film);
        unlink(broken);
    }

    // Only what is needed has to be there. First all the sound, then the pictures, of which some are lost.
    static lies_t l;
    make_frames_wh(at(film, "e.mov"), NAMES("mov\0movflags=+faststart\n\0mpeg4\0\0g=12\n\0pcm_s16le\0"), 0, FRAMES, 32, 16);
    cut_apart(film, at(apart, "a.mov"), 1, 1, 0);
    uint8_t *data = slurp(apart, &len);
    cut_lies(apart, &l);
    int64_t from = INT64_MAX, to = 0, first = INT64_MAX;
    for (int i = 0; i < l.n; i++) {
        if (l.p[i].size < W * H && l.p[i].pos > 0) {
            to = FFMAX(to, l.p[i].pos + l.p[i].size);
        }
    }
    int pictures = -1;
    for (int i = 0; i < l.n; i++) { // what lies last is a picture
        pictures = l.p[i].pos + l.p[i].size == to ? l.p[i].stream : pictures;
    }
    for (int i = 0; i < l.n; i++) {
        from = l.p[i].stream == pictures ? FFMIN(from, l.p[i].pos) : from;
    }
    int64_t n = from + (to - from) * 6 / 10;
    for (int i = 0; i < l.n; i++) {
        CHECK(l.p[i].stream == pictures || l.p[i].pos + l.p[i].size <= n);
        first = l.p[i].stream == pictures && l.p[i].pos + l.p[i].size > n ? FFMIN(first, l.p[i].us) : first;
    }
    CHECK(first > 400000 && first < 1900000);
    put_file(at(broken, "a-cut.mov"), data, n);
    static const struct {
        const char *video, *audio, *graph, *maps[4];
        int cut;
    } need[] = {
        {NULL, "pcm_s16le", "", {"0:a"}, 0},
        {NULL, "copy", "", {"0:a"}, 0},
        {"ffv1", "pcm_s16le", "", {"0:v", "0:a"}, 1},
        {"copy", "pcm_s16le", "", {"0:v", "0:a"}, 1},
        {"ffv1", "copy", "", {"0:v", "0:a"}, 1},
        {"copy", "copy", "", {"0:v", "0:a"}, 1},
        {"copy", NULL, "", {"0:v"}, 1},
        {"ffv1", "copy", "[0:v]trim=end=0.4[v]", {"[v]", "0:a"}, 0}, // the filter takes no more
        {"ffv1", "pcm_s16le", "[0:v]trim=end=0.4[v];[0:a]anull[a]", {"[v]", "[a]"}, 0},
        {"ffv1", "pcm_s16le", "[0:v]null[v];[0:a]atrim=end=0.4[a]", {"[v]", "[a]"}, 1},
    };
    for (size_t k = 0; k < sizeof(need) / sizeof(need[0]); k++) {
        tc_out_t o = {.path = out, .video = need[k].video, .audio = need[k].audio,
                      .variable = need[k].video != NULL && strcmp(need[k].video, "copy") != 0};
        memcpy(o.maps, need[k].maps, sizeof(o.maps));
        for (int i = 0; i < 3; i++) { // whatever the threads do first
            if (!has_try(i)) {
                continue;
            }
            EQ(tc_breaks(broken, NULL, 0, o, 1, need[k].graph, &was), need[k].cut ? PION_FFMPEG_E_INPUT_CUT : 0);
            EQ(was, need[k].cut);
            tc_see(out, &s);
            CHECK(need[k].audio == NULL || strstr(need[k].graph, "atrim") != NULL || s.samples >= RATE * 2 - 2048);
            free(s.pcm);
            unlink(out);
        }
    }
    // Any end of a clip near the place, in steps of half a picture.
    for (int how = 0; how < 3; how++) {
        for (int i = 0; i <= 10; i++) {
            tc_out_t o = {.path = out, .video = how == 1 ? "copy" : "ffv1", .audio = how == 2 ? "copy" : "pcm_s16le"};
            int64_t end = first / 1000 - 100 + 20 * i;
            if (takes(ASAN, how * 11 + i, 7)) {
                EQ(tc_breaks(broken, NULL, (int)end, o, 1, "", &was), end * 1000 > first ? PION_FFMPEG_E_INPUT_CUT : 0);
                unlink(out);
            }
        }
    }

    // Joined clips: each goes as far as it can and the next one follows; the first that breaks off is named.
    static const char *const JOIN = "[0:v][0:a][1:v][1:a]concat=n=2:v=1:a=1[v][a]";
    tc_out_t both = {.path = out, .video = "ffv1", .audio = "pcm_s16le", .maps = {"[v]", "[a]"}, .variable = 1};
    int seen[3] = {-1, -1, -1};
    for (int i = 0; i < 3; i++) {
        if (i > 0 && !takes(ASAN, i, 3)) {
            continue;
        }
        EQ(tc_breaks(i == 1 ? film : broken, i == 0 ? film : broken, 0, both, i == 1 ? 2 : 1, JOIN, &was), PION_FFMPEG_E_INPUT_CUT);
        EQ(was, 1);
        tc_see(out, &s);
        seen[i] = s.n;
        free(s.pcm);
        unlink(out);
    }
    CHECK(seen[0] > FRAMES + 10 && seen[0] < 2 * FRAMES);
    CHECK(seen[1] < 0 || seen[0] == seen[1]);
    CHECK(seen[2] < 0 || seen[2] == 2 * (seen[0] - FRAMES));

    // `close` in place of `stop` leaves nothing; from memory it is the same.
    int before = tc_files();
    int64_t h = pion_ffmpeg_transcode_open(1), info[4];
    EQ(tc_output(h, &(tc_out_t){.path = out, .video = "ffv1", .audio = "pcm_s16le"}), 0);
    EQ(pion_ffmpeg_transcode_input(h, NULL, 0, data, n, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0), 0);
    EQ(tc_start(h, ""), 0);
    EQ(tc_steps(h, info), PION_FFMPEG_E_INPUT_CUT);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    EQ(tc_files(), before);
    tc_settle();
    free(data);
    unlink(film);
    unlink(apart);
    unlink(broken);

    // The sound goes on for more than ten seconds past the end of the clip, which the pictures do not reach: what is copied
    // ends there by its time, before the end of the file is seen.
    make_frames_wh(at(film, "e.mp4"), NAMES("mp4\0\0mpeg4\0\0g=12\n\0" AAC), 0, FRAMES, 32, 16);
    cut_apart(film, at(apart, "a.mp4"), 1, 8, 0);
    data = slurp(apart, &len);
    cut_lies(apart, &l);
    first = n = INT64_MAX;
    for (int i = 0; i < l.n; i++) { // the first picture from two seconds on is gone
        if (l.p[i].stream == 0 && l.p[i].us >= 2000000 && l.p[i].us < first) {
            first = l.p[i].us;
            n = l.p[i].pos;
        }
    }
    put_file(at(broken, "a-cut.mp4"), data, n);
    for (int k = 0; k < 6; k++) {
        tc_out_t o = {.path = out, .video = k / 2 == 1 ? "ffv1" : "copy", .audio = k / 2 == 2 ? "pcm_s16le" : "copy", .variable = k / 2 == 1};
        int64_t end = k % 2 == 0 ? first + 1000000 : first / 2;
        if (takes(ASAN, k, 5)) {
            EQ(tc_breaks(broken, NULL, (int)(end / 1000), o, 1, "", &was), k % 2 == 0 ? PION_FFMPEG_E_INPUT_CUT : 0);
            EQ(was, k % 2 == 0);
            unlink(out);
        }
    }
    free(data);
    unlink(film);
    unlink(apart);
    unlink(broken);
}

// The stream that is copied runs far ahead of the one that is encoded: more of it than is held in memory (TC_AHEAD) comes
// before the other's first packet. Reading waits for room then, and only the caller's thread can make it.
static void test_transcode_ahead(void) {
#if defined(PION_FFMPEG_TESTING)
    enum { N = 30, LATE = 1 * TC_RATE, SAMPLES = 12 * 960, TW = 320, TH = 240, NEED = 2 << 20 };
#else
    enum { N = 125, LATE = 4 * TC_RATE, SAMPLES = TC_RATE, TW = 640, TH = 480, NEED = 40 << 20 };
#endif
    char in[512], out[512];
    static tc_seen_t s;
    static tc_list_t a, b;
    tc_make(at(in, "t1.mkv"), (tc_film_t){.format = "matroska", .video = "rawvideo", .audio = "pcm_s16le", .pixels = AV_PIX_FMT_YUV420P,
                                          .n = N, .w = TW, .h = TH, .samples = SAMPLES, .quiet = LATE});
    tc_list(in, AVMEDIA_TYPE_VIDEO, &a);
    CHECK(LATE / TC_RATE * 25 * (TW * TH * 3 / 2) > NEED); // exceeds `TC_AHEAD` (2 MiB in suite, 32 MiB in prod)
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(out, "t2.mkv"), .video = "copy", .audio = "flac"}), 0);
    tc_list(out, AVMEDIA_TYPE_VIDEO, &b);
    EQ(a.n, N);
    EQ(b.n, N);
    tc_same_packets(&a, 0, &b, N, b.pts[0] - a.pts[0], __LINE__);
    tc_see(out, &s);
    EQ(s.n, N);
    EQ(s.samples, SAMPLES);
    CHECK(llabs(s.sound_us - (int64_t)LATE * 1000000 / TC_RATE) <= 1000);
    tc_same_sound(&s, 0, 0, s.samples);
    free(s.pcm);
    unlink(in);
    unlink(out);
    printf("ok transcode ahead\n");
}

// Without being asked for: subtitles, in a form that the container knows, the cover, and the fonts of a script.
// A cue that says it lasts for three hundred million years, alone, in a part of the film (all of it, MP4
// refuses) and beside sound.
static void tc_cue_for_ever(void) {
    char in[512], out[512];
    said_t got[4];
    uint8_t *data = NULL;
    AVFormatContext *to = NULL;
    AVPacket *pkt = av_packet_alloc();
    static uint8_t second[4 * 48000];
    CHECK(avformat_alloc_output_context2(&to, NULL, "matroska", at(in, "t1.mkv")) >= 0);
    for (int i = 0; i < 2; i++) {
        AVStream *st = avformat_new_stream(to, NULL);
        CHECK(st != NULL);
        st->codecpar->codec_type = i == 0 ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_SUBTITLE;
        st->codecpar->codec_id = i == 0 ? AV_CODEC_ID_PCM_S16LE : AV_CODEC_ID_SUBRIP;
        st->time_base = (AVRational){1, 1000};
        if (i == 0) {
            st->codecpar->sample_rate = 48000;
            st->codecpar->bits_per_coded_sample = 16;
            av_channel_layout_default(&st->codecpar->ch_layout, 2);
        }
    }
    CHECK(avio_open(&to->pb, in, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(to, NULL) >= 0);
    for (int i = 0; i < 2; i++) {
        pkt->data = i == 0 ? second : (uint8_t *)(uintptr_t)"for ever";
        pkt->size = i == 0 ? (int)sizeof(second) : 8;
        pkt->stream_index = i;
        pkt->pts = pkt->dts = i == 0 ? 0 : 223;
        pkt->duration = i == 0 ? 1000 : INT64_MAX - 127;
        pkt->flags = AV_PKT_FLAG_KEY;
        CHECK(av_write_frame(to, pkt) >= 0);
    }
    CHECK(av_write_trailer(to) >= 0);
    avio_closep(&to->pb);
    avformat_free_context(to);
    av_packet_free(&pkt);
    static const struct {
        const char *to;
        int from, end, cues;
        tc_out_t o;
    } GO[] = {{"t2.mkv", 0, 0, 1, {.maps = {"0:s:0"}}},       {"t2.mkv", 0, 800, 1, {.maps = {"0:s:0"}}},
              {"t2.mp4", 300, 800, 1, {.maps = {"0:s:0"}}},   {"t2.mkv", 0, 0, 1, {.audio = "flac"}},
              {"t2.mp4", 0, 0, PION_FFMPEG_E_NO_STREAM, {.audio = "aac"}}, {"t2.mka", 0, 0, PION_FFMPEG_E_NO_STREAM, {.audio = "flac"}}};
    for (int i = 0; i < 6; i++) {
        tc_out_t o = GO[i].o;
        o.path = at(out, GO[i].to);
        EQ(tc_one(in, GO[i].from, GO[i].end, o), 0);
        EQ(read_cues_of(out, -1, got, 4, &data), GO[i].cues);
        if (GO[i].cues > 0) {
            CHECK(strcmp(got[0].text, "for ever") == 0);
            pion_ffmpeg_free(data);
        }
        unlink(out);
    }
    unlink(in);
}

static void test_transcode_along(void) {
    static const said_t SAID[] = {{200000, 900000, "Hello\nworld", "{\\i1}Hello{\\i0}\\Nworld"}, {1200000, 1800000, "again", "again"}};
    static const note_t FONT[] = {{"a.ttf", TTF, "not really one"}, {"b.otf", OTF, "nor this"}};
    static uint8_t rgba[W * H * 4];
    char in[512], out[512], plain[512];
    said_t got[4];
    uint8_t *data = NULL;
    if (no_cues()) {
        puts("skipped: subtitles, no encoders");
        return;
    }
    int64_t w = cues_writer(at(plain, "t0.mkv"), "ass", SAID, 2, 1, 1);
    CHECK(w > 0);
    for (int i = 0; i < 2 * FPS; i++) {
        paint(rgba, i % FRAMES);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(copy_extras(plain, at(in, "t1.mkv"), extras_of(FONT, 2)), 0);
    unlink(plain);
    // The text, its style, its times; where the clip starts and ends too.
    static const struct {
        const char *to;
        int from, end, files;
        tc_out_t o;
    } GO[] = {{"t2.mkv", 0, 0, 2, {.video = "mpeg4"}},
              {"t2.mp4", 0, 0, 0, {.video = "mpeg4"}},
              {"t2.webm", 0, 0, 0, {.video = "copy", .format = "matroska", .untagged = 1}},
              {"t2.mp4", 500, 1500, 0, {.video = "mpeg4"}},
              {"t2.mkv", 500, 1500, 2, {.video = "mpeg4", .maps = {"0:v", "0:s:0"}}},
              {"t2.mkv", 0, 0, 2, {.video = "copy", .maps = {"0"}}}};
    for (int i = 0; i < 6; i++) {
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        tc_out_t o = GO[i].o;
        o.path = at(out, GO[i].to);
        EQ(tc_one(in, GO[i].from, GO[i].end, o), 0);
        EQ(read_cues_of(out, -1, got, 4, &data), 2);
        int64_t from = GO[i].from * 1000, end = GO[i].end > 0 ? GO[i].end * 1000 : INT64_C(1000000000);
        for (int k = 0; k < 2; k++) {
            CHECK(strcmp(got[k].text, SAID[k].text) == 0 && (strstr(got[k].styled, "\\i1") != NULL) == (k == 0));
            CHECK(llabs(got[k].start - (FFMAX(SAID[k].start, from) - from)) <= 10000);
            CHECK(llabs(got[k].end - (FFMIN(SAID[k].end, end) - from)) <= 10000);
        }
        pion_ffmpeg_free(data);
        has_files(out, FONT, GO[i].files, __LINE__);
        unlink(out);
    }
    // Not where the caller names the streams, nor into what has no place for them.
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(out, "t2.mkv"), .video = "mpeg4", .maps = {"0:v"}}), 0);
    EQ(read_cues_of(out, -1, got, 4, &data), PION_FFMPEG_E_NO_STREAM);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = at(plain, "t2.avi"), .video = "mpeg4"}), 0);
    EQ(read_cues_of(plain, -1, got, 4, &data), PION_FFMPEG_E_NO_STREAM);
    unlink(plain);
    EQ(tc_one(in, 0, 0, (tc_out_t){.path = plain, .video = "mpeg4", .maps = {"0:v", "0:s"}}), PION_FFMPEG_E_CONTAINER);
    unlink(out);

    // With the pictures of a graph, whichever comes out of it first, and with sound where the container has them by itself.
    tc_make(plain, (tc_film_t){.format = "matroska", .audio = "pcm_s16le", .samples = 96000});
    static const struct {
        const char *to, *graph;
        tc_out_t o;
        int32_t cues;
    } MIX[] = {{"t2.mkv", "[1:a]anull[a];[0:v]null[v]", {.video = "mpeg4", .audio = "pcm_s16le"}, 2},
               {"t2.mp4", "[1:a]anull[a];[0:v]null[v]", {.video = "mpeg4", .audio = "aac", .audio_options = AAC_QUICK}, 2},
               {"t2.mkv", "[1:a]anull[a];[0:v]nullsink", {.audio = "pcm_s16le", .maps = {"[a]", "0:s"}}, 2},
               {"t2.mka", "[1:a]anull[a]", {.audio = "pcm_s16le", .maps = {"[a]"}}, PION_FFMPEG_E_NO_STREAM}};
    for (int i = 0; i < 4; i++) {
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        tc_out_t o = MIX[i].o;
        int64_t info[4], h = pion_ffmpeg_transcode_open(2);
        o.path = at(out, MIX[i].to);
        EQ(tc_output(h, &o), 0);
        EQ(tc_input(h, in, 0, 0), 0);
        EQ(tc_input(h, plain, 0, 0), 0);
        EQ(tc_start(h, MIX[i].graph), 0);
        EQ(tc_steps(h, info), 0);
        EQ(pion_ffmpeg_transcode_close(h), 0);
        EQ(read_cues_of(out, -1, got, 4, &data), MIX[i].cues);
        if (MIX[i].cues > 0) {
            pion_ffmpeg_free(data);
        }
        unlink(out);
    }
    unlink(plain);
    unlink(in);
    tc_cue_for_ever();

    int64_t len = 0;
    uint8_t *jpeg = make_jpeg(&len), *cover = NULL;
    EQ(described(at(in, "t1.mkv"), NAMES("\0\0mpeg4\0\0\0" AAC), 0, jpeg, len), 0);
    for (int i = 0; i < 4; i++) {
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        at(out, i % 2 ? "t2.mkv" : "t2.mp4");
        EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "mpeg4", .audio = "copy", .untagged = i >= 2}), 0);
        int64_t r = reader(out, 1, 1);
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_cover(r, &cover), i < 2 ? len : 0);
        CHECK(i >= 2 || memcmp(cover, jpeg, (size_t)len) == 0);
        pion_ffmpeg_free(cover);
        cover = NULL;
        EQ(pion_ffmpeg_reader_close(r), 0);
        unlink(out);
    }
    free(jpeg);
    unlink(in);
    printf("ok transcode along\n");
}

// A copy says how wide pictures of pixels that are not square are shown, for players that go by the track's size alone.
static void test_copied_shape(void) {
    char in[512], out[512];
    int64_t n, actual = 0;
    tc_make(at(in, "t1.ts"), (tc_film_t){.format = "mpegts", .video = "mpeg2video", .pixels = AV_PIX_FMT_YUV420P, .n = 10, .sar = {4, 3}});
    for (int i = 0; i < 2; i++) {
        at(out, "t2.mp4");
        if (i == 0) {
            int64_t h = remuxer(out, PION_FFMPEG_COPY_ALL);
            EQ(add(h, in, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
        } else {
            EQ(tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "copy"}), 0);
        }
        uint8_t *data = slurp(out, &n);
        int64_t k = 0;
        while (k + 88 < n && memcmp(data + k, "tkhd", 4) != 0) {
            k++;
        }
        CHECK(k + 88 < n);
        EQ(AV_RB32(data + k + 80) >> 16, 85);
        EQ(AV_RB32(data + k + 84) >> 16, TC_H);
        free(data);
        unlink(out);
    }
    unlink(in);
    printf("ok the shape of what is copied\n");
}

// The one edit of an MP4 that has nothing but pictures begins `at_ms` later than it did, and lasts `ms`.
static void edit_alone(const char *path, int at_ms, int ms) {
    int64_t len = 0;
    uint8_t *data = slurp(path, &len), *list = find_box(data, len, "elst");
    const uint8_t *film = find_box(data, len, "mvhd"), *track = find_box(data, len, "mdhd");
    CHECK(list[0] == 0 && list[7] == 1 && film[0] == 0 && track[0] == 0); // 32 bits, and one entry
    write_be32(list + 8, ms * read_be32(film + 12) / 1000);
    write_be32(list + 12, read_be32(list + 12) + at_ms * read_be32(track + 12) / 1000);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(data, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
    free(data);
}

// 40 pictures at 25 a second and no sound, with a keyframe every 12, and B-frames or none.
static const char *edit_film(char *path, int b_frames) {
    static const char B[] = "mp4\0\0mpeg4\0\0g=12\nbf=2\nqmax=4\nsc_threshold=1000000000\0" AAC;
    static const char P[] = "mp4\0\0mpeg4\0\0g=12\nbf=0\nqmax=4\nsc_threshold=1000000000\0" AAC;
    char sounding[512];
    int64_t actual = 0;
    make_frames(at(sounding, "t0.mp4"), b_frames ? B : P, sizeof(B), 3500000, 40);
    int64_t h = remuxer(at(path, "t1.mp4"), PION_FFMPEG_COPY_VIDEO);
    EQ(add(h, sounding, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    unlink(sounding);
    return path;
}

// The pictures that a film shows: their numbers, which are painted into them, and when each is on.
typedef struct {
    int n, number[128];
    int64_t us[128];
} edit_seen_t;

static edit_seen_t edit_see(const char *path) {
    edit_seen_t s = {0};
    int64_t r = reader(path, 1, 0), info[16];
    int grey = 0;
    uint8_t red[4];
    CHECK(r > 0);
    for (; picture(r, info, &grey, red); s.n++) {
        CHECK(s.n < 128);
        s.number[s.n] = (grey - 20 + 2) / 4;
        s.us[s.n] = info[1];
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    return s;
}

// The whole of `in`, copied by a `Remuxer` or a `Transcoder`.
static int32_t copy_whole(int api, const char *in, const char *out, int64_t *actual) {
    return api == 0 ? copy(in, out, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, actual)
                    : tc_one(in, 0, 0, (tc_out_t){.path = out, .video = "copy"});
}

static const char *const EDIT_OUT[] = {"t2.mp4", "t2.mkv"};

// A film that ends before its media does, as a phone leaves one that was trimmed. FFmpeg reads on behind the end, and marks
// what comes from there as hidden. It is no part of a copy, but for what the last B-frames are decoded from.
static void test_edit_end(void) {
    char base[512], in[512], out[512];
    int64_t actual = 0;
    int cached_b = -1;
    for (int k = 0; k < 8; k++) {
        if (!takes(PLAIN, k % 4, 3)) {
            continue;
        }
        int b_frames = k / 4;
        if (cached_b != b_frames) {
            edit_film(base, b_frames);
            cached_b = b_frames;
        }
        int64_t blen = 0;
        uint8_t *bdata = slurp(base, &blen);
        rewrite(at(in, "t1_edit.mp4"), bdata, (size_t)blen);
        free(bdata);
        edit_alone(in, 0, 800);
        EQ(copy_whole(k % 2, in, at(out, EDIT_OUT[k / 2 % 2]), &actual), 0);
        edit_seen_t s = edit_see(out);
        CHECK(s.n >= 20 && s.n <= (b_frames ? 23 : 20));
        for (int i = 0; i < 20; i++) {
            CHECK(s.number[i] == i && llabs(s.us[i] - i * 40000) <= 1000);
        }
        unlink(out);
        unlink(in);
    }
    if (cached_b >= 0) {
        unlink(base);
    }
}

// What lies behind the end of the last edit is hidden there even if another edit shows it.
static void test_edit_shown_elsewhere(void) {
    char in[512], edits[512], out[512];
    make_edits(edit_film(in, 0), at(edits, "t3.mp4"), 960, 640, 0, 960); // the pictures 24 to 39, then 0 to 23
    for (int whole = 0; whole < 2; whole++) {
        EQ(tc_one(edits, whole ? 0 : 640, 0, (tc_out_t){.path = at(out, "t2.mp4"), .video = "copy"}), 0);
        edit_seen_t s = edit_see(out);
        EQ(s.n, whole ? 40 : 24);
        for (int i = 0; i < s.n; i++) {
            CHECK(s.number[i] == (whole ? (i + 24) % 40 : i) && llabs(s.us[i] - i * 40000) <= 1000);
        }
        unlink(out);
    }
    unlink(edits);
    unlink(in);
}

// An edit that begins just before a keyframe hides all that lies in front, though nothing shown is decoded from it. Where the
// output cannot hide it either, `starts` says that it is there, and a `Transcoder`, which has no such thing, refuses.
static void test_edit_before_keyframe(void) {
    char in[512], out[512];
    int64_t actual = 0;
    edit_alone(edit_film(in, 0), 470, 1130); // the picture 12, a keyframe, is on at 480 ms
    EQ(copy_whole(0, in, at(out, "t2.mkv"), &actual), 0);
    edit_seen_t s = edit_see(out);
    CHECK(s.number[0] <= 12 && s.n == 40 - s.number[0]);
    CHECK(llabs(actual - (s.number[0] - 12) * INT64_C(40000)) <= 11000);
    unlink(out);
    EQ(copy_whole(1, in, out, &actual), PION_FFMPEG_E_COPY_EDITS);
    CHECK(fopen(out, "rb") == NULL);
    for (int api = 0; api < 2; api++) {
        EQ(copy_whole(api, in, at(out, "t2.mp4"), &actual), 0);
        s = edit_see(out);
        CHECK(s.n == 28 && s.number[0] == 12);
        unlink(out);
    }
    unlink(in);
}

// A cut that ends where an edit does needs nothing of what lies between this one and the next, nor does one that begins there
// and may hide its opening. What goes over the joint shows pictures that are in no edit, and is refused.
static void test_edit_seam(void) {
    char in[512], edits[512], out[512];
    int64_t actual = 0;
    int cached_b = -1;
    for (int k = 0; k < 8; k++) {
        if (!takes(PLAIN, k % 4, 3)) {
            continue;
        }
        int b_frames = k / 4, hide = k / 2 % 2, api = k % 2;
        if (cached_b != b_frames) {
            make_edits(edit_film(in, b_frames), at(edits, "t3.mp4"), 0, 400, 720, 880); // the pictures 0 to 9, then 18 to 39
            cached_b = b_frames;
        }
        at(out, "t2.mp4");
        if (api == 0) {
            int64_t h = hide ? add_hidden(out, PION_FFMPEG_COPY_ALL, 0, edits, 0, 400000, &actual) : remuxer(out, PION_FFMPEG_COPY_ALL);
            EQ(hide ? 0 : add(h, edits, 0, 400000, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
        } else {
            tc_out_t o = {.path = out, .video = "copy"};
            EQ(hide ? tc_hiding(edits, 0, 400, o) : tc_one(edits, 0, 400, o), 0);
        }
        edit_seen_t s = edit_see(out);
        CHECK(s.n >= 10 && s.n <= (b_frames ? 13 : 10));
        for (int i = 0; i < 10; i++) {
            CHECK(s.number[i] == i && llabs(s.us[i] - i * 40000) <= 1000);
        }
        unlink(out);
        EQ(copy_whole(api, edits, out, &actual), PION_FFMPEG_E_COPY_EDITS);
        CHECK(fopen(out, "rb") == NULL);
        if (hide && !b_frames) {
            if (api == 0) {
                int64_t h = add_hidden(out, PION_FFMPEG_COPY_ALL, 0, edits, 400000, PION_FFMPEG_UNKNOWN, &actual);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
            } else {
                EQ(tc_hiding(edits, 400, 0, (tc_out_t){.path = out, .video = "copy"}), 0);
            }
            s = edit_see(out);
            CHECK(s.n == 22 && s.number[0] == 18 && s.number[21] == 39);
            unlink(out);
        }
    }
    if (cached_b >= 0) {
        unlink(edits);
        unlink(in);
    }
}

// A cut that ends at an edit seam where the next edit's GOP begins over a second earlier still
// copies cleanly, and crossing that seam returns `COPY_EDITS` (not `AVERROR_INVALIDDATA`).
static void test_edit_seam_long_gop(void) {
    static const char LONG_B[] = "mp4\0\0mpeg4\0\0g=60\nbf=2\nqmax=4\nsc_threshold=1000000000\0" AAC;
    char raw[512], in[512], edits[512], out[512];
    int64_t actual = 0;
    make_frames(at(raw, "lg0.mp4"), LONG_B, sizeof(LONG_B), 5000000, 90); // 3.6 s at 25 fps, GOP 2.4 s
    int64_t h = remuxer(at(in, "lg1.mp4"), PION_FFMPEG_COPY_VIDEO);
    EQ(add(h, raw, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    unlink(raw);
    // Edit 0: 0..1200 ms (30 frames); Edit 1: 1600..3200 ms (keyframe at 0, 1.6 s earlier -> >1 s DTS jump).
    make_edits(in, at(edits, "lg2.mp4"), 0, 1200, 1600, 1600);
    at(out, "lg_out.mp4");
    for (int k = 0; k < 4; k++) {
        if (!takes(PLAIN, k, 3)) {
            continue;
        }
        int hide = k / 2, api = k % 2;
        if (api == 0) {
            h = hide ? add_hidden(out, PION_FFMPEG_COPY_ALL, 0, edits, 0, 1200000, &actual)
                     : remuxer(out, PION_FFMPEG_COPY_ALL);
            EQ(hide ? 0 : add(h, edits, 0, 1200000, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
        } else {
            tc_out_t o = {.path = out, .video = "copy"};
            EQ(hide ? tc_hiding(edits, 0, 1200, o) : tc_one(edits, 0, 1200, o), 0);
        }
        edit_seen_t s = edit_see(out);
        CHECK(s.n >= 30 && s.n <= 33);
        for (int i = 0; i < 30; i++) {
            CHECK(s.number[i] == i && llabs(s.us[i] - i * 40000) <= 1000);
        }
        unlink(out);
    }
    for (int api = 0; api < 2; api++) {
        EQ(copy_whole(api, edits, out, &actual), PION_FFMPEG_E_COPY_EDITS);
        CHECK(fopen(out, "rb") == NULL);
    }
    unlink(edits);
    unlink(in);
}

// Before a later edit FFmpeg reads up to a second of discarded audio packets to prime the decoder.
// Copying across a clean video+audio edit seam drops those backward discarded audio packets instead
// of returning `AVERROR_INVALIDDATA` or cramming an extra second of sound into the seam.
static void test_edit_audio_preroll(void) {
    char raw[512], edits[512], out[512];
    int64_t actual = 0, len = 0;
    make_frames(at(raw, "ap0.ts"), NAMES("mpegts\0\0mpeg4\0\0g=10\nbf=0\nqmax=4\nsc_threshold=1000000000\n\0" AAC), 3200000, 80);
    dress(raw, at(edits, "ap1.mp4"), "mp4", 0, 1000000);
    // Rewrite both tracks' 2-entry `elst` to [0, 1200 ms] + [1600 ms, 1200 ms] (clean keyframe at 1600 ms).
    uint8_t *data = slurp(edits, &len);
    uint8_t *moov = find_box(data, len, "moov");
    const uint8_t *film = find_box(moov, data + len - moov, "mvhd");
    uint8_t *p = moov;
    for (int ti = 0; ti < 2; ti++) {
        uint8_t *trak = find_box(p, data + len - p, "trak");
        uint32_t tsz = read_be32(trak - 8);
        uint8_t *list = find_box(trak, tsz - 8, "elst");
        const uint8_t *mdhd = find_box(trak, tsz - 8, "mdhd");
        CHECK(list[0] == 0 && list[7] == 2 && film[0] == 0 && mdhd[0] == 0);
        int64_t begin = read_be32(list + 24);
        write_be32(list + 8, 1200 * read_be32(film + 12) / 1000);
        write_be32(list + 12, (uint32_t)begin);
        write_be32(list + 20, 1200 * read_be32(film + 12) / 1000);
        write_be32(list + 24, (uint32_t)(begin + 1600 * read_be32(mdhd + 12) / 1000));
        p = trak - 8 + tsz;
    }
    FILE *f = fopen(edits, "wb");
    CHECK(f != NULL && fwrite(data, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
    free(data);
    for (int api = 0; api < 2; api++) {
        at(out, "ap_out.mp4");
        if (api == 0) {
            EQ(copy(edits, out, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, &actual), 0);
        } else {
            EQ(tc_one(edits, 0, 0, (tc_out_t){.path = out, .video = "copy", .audio = "copy"}), 0);
        }
        edit_seen_t s = edit_see(out);
        CHECK(s.n >= 58 && s.n <= 62);
        int64_t r = reader(out, 0, 1), info[16], samples = 0;
        CHECK(r > 0);
        uint8_t *pcm = NULL;
        int64_t n = 0;
        while ((n = pion_ffmpeg_reader_next_sound(r, 1 << 20, 1, &pcm, info)) > 0) {
            samples += n / (int64_t)(2 * sizeof(int16_t));
            pion_ffmpeg_free(pcm);
        }
        EQ(n, 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        // Expected ~2.4 s of 48 kHz audio (~115,200 samples); without the fix it bloats to ~3.4 s (~163,200).
        int64_t audio_ms = samples * 1000 / RATE;
        CHECK(audio_ms >= 2100 && audio_ms <= 2700);
        unlink(out);
    }
    unlink(edits);
    unlink(raw);
}

// Two pictures at one decode time are no edit: a film without any edit list is copied.
static void test_one_time_twice(void) {
    static const char *const AROUND[] = {"moov", "trak", "mdia", "minf", "stbl", "stts"};
    char base[512], in[512], out[512];
    int64_t actual = 0, len = 0;
    uint8_t *orig = slurp(edit_film(base, 0), &len);
    uint8_t *data = malloc((size_t)len);
    CHECK(data != NULL);
    at(in, "t1_twice.mp4");
    for (int k = 0; k < 8; k++) {
        if (!takes(PLAIN, k % 4, 3)) {
            continue;
        }
        int twice = k / 4 ? 11 : 5; // the next one is on at its time: a keyframe, or none
        uint8_t three[24];
        memcpy(data, orig, (size_t)len);
        for (int i = 0; i < 6; i++) { // two more entries in the last of them
            uint8_t *box = find_box(data, len, AROUND[i]);
            write_be32(box - 8, read_be32(box - 8) + 16);
        }
        uint8_t *stts = find_box(data, len, "stts");
        EQ(read_be32(stts + 4), 1);
        EQ(read_be32(stts + 8), 40);
        write_be32(stts + 4, 3);
        for (int i = 0; i < 3; i++) {
            write_be32(three + 8 * i, i == 0 ? twice : i == 1 ? 1 : 39 - twice);
            write_be32(three + 8 * i + 4, i == 1 ? 0 : read_be32(stts + 12));
        }
        memcpy(find_box(data, len, "edts") - 4, "free", 4);
        size_t to = (size_t)(stts + 8 - data);
        FILE *f = fopen(in, "wb");
        CHECK(f != NULL && fwrite(data, 1, to, f) == to && fwrite(three, 1, 24, f) == 24 &&
              fwrite(data + to + 8, 1, (size_t)len - to - 8, f) == (size_t)len - to - 8 && fclose(f) == 0);
        EQ(copy_whole(k % 2, in, at(out, EDIT_OUT[k / 2 % 2]), &actual), 0);
        edit_seen_t s = edit_see(out);
        EQ(s.n, 40);
        for (int i = 0; i < 40; i++) {
            CHECK(s.number[i] == i && llabs(s.us[i] - 40000 * (i > twice ? i - 1 : i)) <= 2000);
        }
        unlink(out);
    }
    free(data);
    free(orig);
    unlink(in);
    unlink(base);
}
