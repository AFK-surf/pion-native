// MPEG-TS of a high bit rate: a part of pion_ffmpeg.c, included once before `reader_start`.
//
// FFmpeg looks at the first 5 MB of a file and at the last 250 KB. At 160 Mbit/s the one is a quarter of a second and the other less
// than a picture, and what it says of the film then lacks something, without an error:
//   1. A stream whose first packet comes later is announced, but has no size or rate, and `av_find_best_stream` passes over it: the
//      film has no sound.
//   2. The last pictures begin farther from the end. FFmpeg goes back for them only until any stream has an end, and sound has one in
//      the last few KB: the film ends before its last pictures.
// How far it looks has to be said before it does, so `mpegts_reopen` opens such a file once more.

#define PION_MPEGTS_MAX_PROBE ((int64_t)64 << 20)

// Whether `r` reads MPEG-TS from a file or from memory, and whoever opened it left the option `name` to us.
static int mpegts_may_set(const reader_t *r, const char *name) {
    if (!is_container(r, "mpegts") || r->fmt->pb == NULL || (r->fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) == 0) {
        return 0;
    }
#if defined(__EMSCRIPTEN__)
    (void)name;
    return 1;
#else
    return r->net == NULL && r->feed == NULL && r->parts == NULL && r->capture == NULL && input_given(r->input, name) == NULL;
#endif
}

// 0: neither pictures nor sound; -1: FFmpeg met too little of it to know its size or rate; 1: it did.
static int mpegts_is_known(const AVStream *st) {
    const AVCodecParameters *par = st->codecpar;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO && (st->disposition & AV_DISPOSITION_ATTACHED_PIC) == 0) {
        return par->width > 0 && par->height > 0 ? 1 : -1;
    }
    return par->codec_type != AVMEDIA_TYPE_AUDIO ? 0 : par->sample_rate > 0 && par->ch_layout.nb_channels > 0 ? 1 : -1;
}

// How much of the end FFmpeg is to look at in the second opening, the later half of it first: about a second, or 0 where 250 KB were
// enough. Above 8 Mbit/s these are less than a quarter of a second, and pictures are sent in another order than they are shown.
static int64_t mpegts_look_back(const reader_t *r) {
    int64_t given = 0;
    if (r->fmt->duration <= 0 || !mpegts_may_set(r, "duration_probesize") ||
        av_opt_get_int(r->fmt, "duration_probesize", 0, &given) < 0) {
        return 0; // FFmpeg before 7.1 cannot be told
    }
    int lacks = r->fmt->bit_rate > 8000000;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        lacks |= mpegts_is_known(r->fmt->streams[i]) != 0 && r->fmt->streams[i]->duration <= 0;
    }
    return lacks ? av_clip64(r->fmt->bit_rate / 8, (int64_t)4 << 20, (int64_t)32 << 20) : 0;
}

// Opens the same file or film in memory as `r->fmt`, which the caller has taken out, and has FFmpeg look at `probe` bytes of it and at
// `back` of its end (0: as many as ever).
static int32_t mpegts_open_again(reader_t *r, const char *url, const AVInputFormat *iformat, int without, int64_t probe, int64_t back) {
    r->mem_pos = 0;
    r->fmt = avformat_alloc_context();
    if (r->fmt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (url == NULL) {
        uint8_t *buffer = av_malloc(32768);
        if (buffer == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        r->io = avio_alloc_context(buffer, 32768, 0, r, mem_read, NULL, mem_seek);
        if (r->io == NULL) {
            av_free(buffer);
            return PION_FFMPEG_E_NOMEM;
        }
        r->fmt->pb = r->io;
        r->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    }
    AVDictionary *opts = NULL;
    int rc = only_files(url, &opts);
#if !defined(__EMSCRIPTEN__)
    rc = rc >= 0 ? input_options(r, &opts) : rc;
    int scans = rc >= 0 && r->by_command && av_dict_get(opts, "scan_all_pmts", NULL, 0) == NULL;
    rc = scans ? av_dict_set(&opts, "scan_all_pmts", "1", 0) : rc;
#endif
    if (rc >= 0) {
        rc = WHY(open_format(&r->fmt, url, iformat, without, &opts));
    }
    av_dict_free(&opts);
    if (rc < 0) {
        return status_of(rc);
    }
#if !defined(__EMSCRIPTEN__)
    free(r->orig_codecs);
    r->orig_codecs = NULL;
    r->n_orig_codecs = 0;
    int32_t dec_st = input_apply_decoders(r, 0);
    if (dec_st != 0) {
        return dec_st;
    }
#endif
    r->fmt->probesize = probe;
    if (back > 0) {
        av_opt_set_int(r->fmt, "duration_probesize", back, 0);
    }
    rc = WHY(avformat_find_stream_info(r->fmt, NULL));
    return rc < 0 ? status_of(rc) : 0;
}

// How long the pictures and the sound of the film last, 0 where none has an end. FFmpeg's own word counts texts too, and these are sent
// ahead of their time. A stream that would end behind `most` begins by another clock than the film, and counts for what it lasts.
static int64_t mpegts_length(AVFormatContext *fmt, int64_t most) {
    int64_t length = 0;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        const AVStream *st = fmt->streams[i];
        if (mpegts_is_known(st) <= 0 || st->start_time == AV_NOPTS_VALUE || st->duration <= 0) {
            continue;
        }
        // From the start of the film on, but each of several programs may have a clock of its own.
        const int64_t from = near_us(st->start_time, st->time_base), lasts = near_us(st->duration, st->time_base);
        int64_t start = fmt->nb_programs > 1 ? from : fmt->start_time;
        for (AVProgram *p = NULL; fmt->nb_programs > 1 && (p = av_find_program_from_stream(fmt, p, (int)i)) != NULL;) {
            for (unsigned k = 0; k < p->nb_stream_indexes; k++) {
                const AVStream *with = fmt->streams[p->stream_index[k]];
                if (mpegts_is_known(with) > 0 && with->start_time != AV_NOPTS_VALUE) {
                    start = FFMIN(start, near_us(with->start_time, with->time_base));
                }
            }
        }
        length = FFMAX(length, from - start + lasts <= most ? from - start + lasts : lasts);
    }
    return length;
}

// Puts into `now` what the opening before, `was`, knew better of the ends, and lets the film end with its pictures and sound. Either look
// may miss the last pictures of a stream, so its later end holds. But nothing is believed that lies more than 10 s behind the end which
// FFmpeg found at first: no decoder keeps pictures for so long, so that goes by a damaged time or by two clocks. Where a stream comes
// before the table of its program, say, FFmpeg holds its times against those of another program, and may put them 26.5 h later.
static void mpegts_keep_ends(const AVFormatContext *was, AVFormatContext *now) {
    const int64_t most = (was->duration > 0 ? was->duration : now->duration) + 10 * AV_TIME_BASE;
    for (unsigned i = 0; i < now->nb_streams; i++) {
        AVStream *st = now->streams[i];
        st->duration = near_us(st->duration, st->time_base) <= most ? st->duration : AV_NOPTS_VALUE;
        for (unsigned k = 0; k < was->nb_streams; k++) { // one that was not met yet had the times of the film
            const AVStream *same = was->streams[k];
            if (same->id == st->id && same->start_time == st->start_time) {
                st->duration = FFMAX(st->duration, same->duration);
            }
        }
    }
    const int64_t last = mpegts_length(now, most), whole = last > 0 ? last : was->duration;
    if (whole > 0 && whole != now->duration) {
        now->duration = whole;
        now->bit_rate = av_rescale(avio_size(now->pb), 8 * AV_TIME_BASE, whole);
    }
}

// Opens a file or a film in memory once more where FFmpeg has to look at more of it. Returns 0 when that was not needed or went well,
// or a negative error status.
static int32_t mpegts_reopen(reader_t *r, const char *url, int without) {
    const int64_t back = mpegts_look_back(r);
    int64_t probe = r->fmt->probesize;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        if (mpegts_is_known(r->fmt->streams[i]) < 0 && mpegts_may_set(r, "probesize")) {
            probe = FFMAX(probe, FFMIN(avio_size(r->fmt->pb), PION_MPEGTS_MAX_PROBE));
        }
    }
    if (probe <= r->fmt->probesize && back == 0) {
        return 0;
    }
    AVFormatContext *was = r->fmt;
    AVIOContext *io = r->io; // of a film in memory
    r->fmt = NULL;
    r->io = NULL;
    const int32_t st = mpegts_open_again(r, url, was->iformat, without, probe, back);
    if (st == 0) {
        mpegts_keep_ends(was, r->fmt);
    }
    avformat_close_input(&was);
    if (io != NULL) {
        av_freep(&io->buffer);
        avio_context_free(&io);
    }
    return st;
}
