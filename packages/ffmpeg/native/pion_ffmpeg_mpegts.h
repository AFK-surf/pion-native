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

// Runs `avformat_find_stream_info` on `r->fmt`. On MPEG-TS, FFmpeg's H.264/HEVC prober otherwise
// software-decodes 7+ full frames just to guess `has_b_frames` / decoder delay. When `skip_all_video`
// is set (caller does not need decoder-derived video pixel/colour fields from this open), or when
// `was` (a Pass-1 context of the same file) already decoded that video stream, pass `skip_frame=all`
// to those video streams so headers, extradata, dimensions and timestamps are still parsed without
// decoding pixels, and restore decoder-derived fields from `was` afterwards.
//
// Setting a sentinel `AV_PIX_FMT_PAL8` on skipped streams before `avformat_find_stream_info` (and
// clearing it right after) lets FFmpeg's `has_codec_parameters` stop as soon as headers, dimensions
// and frame rate are known instead of reading the full 5 MB / 7 s probe window into later segments
// of concatenated MPEG-TS files.
static int mpegts_find_stream_info(reader_t *r, const AVFormatContext *was, int skip_all_video) {
    AVFormatContext *fmt = r->fmt;
    const unsigned orig_n = fmt->nb_streams;
    AVDictionary **opts = NULL;
    uint8_t *sentinel = NULL;
    int any = 0;
    if (orig_n > 0 && is_container(r, "mpegts") && (was != NULL || skip_all_video != 0)) {
        opts = calloc(orig_n, sizeof(*opts));
        sentinel = calloc(orig_n, 1);
        if (opts == NULL || sentinel == NULL) {
            free(opts);
            free(sentinel);
            return AVERROR(ENOMEM);
        }
        for (unsigned i = 0; i < orig_n; i++) {
            AVStream *st = fmt->streams[i];
            if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO || (st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
                continue;
            }
            int skip = skip_all_video != 0 &&
                       (st->codecpar->codec_id == AV_CODEC_ID_H264 || st->codecpar->codec_id == AV_CODEC_ID_HEVC);
            for (unsigned k = 0; !skip && was != NULL && k < was->nb_streams; k++) {
                const AVStream *ws = was->streams[k];
                if (ws->id == st->id && ws->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && mpegts_is_known(ws) > 0 &&
                    ws->codecpar->format != AV_PIX_FMT_NONE &&
                    (st->codecpar->codec_id == ws->codecpar->codec_id || st->codecpar->codec_id == AV_CODEC_ID_NONE)) {
                    skip = 1;
                }
            }
            if (skip) {
                if (av_dict_set(&opts[i], "skip_frame", "all", 0) < 0) {
                    for (unsigned j = 0; j < orig_n; j++) {
                        av_dict_free(&opts[j]);
                        if (sentinel[j] && fmt->streams[j]->codecpar->format == AV_PIX_FMT_PAL8) {
                            fmt->streams[j]->codecpar->format = AV_PIX_FMT_NONE;
                        }
                    }
                    free(opts);
                    free(sentinel);
                    return AVERROR(ENOMEM);
                }
                if (st->codecpar->format == AV_PIX_FMT_NONE) {
                    st->codecpar->format = AV_PIX_FMT_PAL8;
                    sentinel[i] = 1;
                }
                any = 1;
            }
        }
    }
#if defined(__EMSCRIPTEN__)
    if (any && skip_all_video != 0) {
        r->fast_video_used = 1;
    }
#endif
    const int rc = avformat_find_stream_info(fmt, any ? opts : NULL);
    if (sentinel != NULL) {
        for (unsigned i = 0; i < orig_n && i < fmt->nb_streams; i++) {
            if (sentinel[i] && fmt->streams[i]->codecpar->format == AV_PIX_FMT_PAL8) {
                fmt->streams[i]->codecpar->format = AV_PIX_FMT_NONE;
            }
        }
        free(sentinel);
    }
    if (opts != NULL) {
        for (unsigned i = 0; i < orig_n; i++) {
            av_dict_free(&opts[i]);
        }
        free(opts);
    }
    if (rc >= 0 && was != NULL && any) {
        for (unsigned i = 0; i < fmt->nb_streams; i++) {
            AVStream *st = fmt->streams[i];
            AVCodecParameters *par = st->codecpar;
            if (par->codec_type != AVMEDIA_TYPE_VIDEO) {
                continue;
            }
            for (unsigned k = 0; k < was->nb_streams; k++) {
                const AVStream *ws = was->streams[k];
                const AVCodecParameters *wpar = ws->codecpar;
                if (ws->id != st->id || wpar->codec_type != AVMEDIA_TYPE_VIDEO || mpegts_is_known(ws) <= 0 ||
                    wpar->codec_id != par->codec_id) {
                    continue;
                }
                if (par->format == AV_PIX_FMT_NONE) {
                    par->format = wpar->format;
                }
                if (par->color_primaries == AVCOL_PRI_UNSPECIFIED) {
                    par->color_primaries = wpar->color_primaries;
                }
                if (par->color_trc == AVCOL_TRC_UNSPECIFIED) {
                    par->color_trc = wpar->color_trc;
                }
                if (par->color_space == AVCOL_SPC_UNSPECIFIED) {
                    par->color_space = wpar->color_space;
                }
                if (par->color_range == AVCOL_RANGE_UNSPECIFIED) {
                    par->color_range = wpar->color_range;
                }
                if (par->field_order == AV_FIELD_UNKNOWN) {
                    par->field_order = wpar->field_order;
                }
                if (par->sample_aspect_ratio.num <= 0) {
                    par->sample_aspect_ratio = wpar->sample_aspect_ratio;
                }
                if (wpar->video_delay > par->video_delay) {
                    par->video_delay = wpar->video_delay;
                }
                if (par->profile < 0) {
                    par->profile = wpar->profile;
                }
                if (par->level < 0) {
                    par->level = wpar->level;
                }
                break;
            }
        }
    }
    return rc;
}

// Opens the same file or film in memory as `r->fmt`, which the caller has taken out, and has FFmpeg look at `probe` bytes of it and at
// `back` of its end (0: as many as ever).
static int32_t mpegts_open_again(reader_t *r, const AVFormatContext *was, const char *url, const AVInputFormat *iformat, int without,
                                 int64_t probe, int64_t back) {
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
#if defined(__EMSCRIPTEN__)
    const int skip_all = r->fast_video_probe;
#else
    const int skip_all = 0;
#endif
    rc = WHY(mpegts_find_stream_info(r, was, skip_all));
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

typedef struct {
    int pid;
    int active;
    int seen;
    int64_t start_time;
    int64_t pkt_dur;
    int64_t raw_dur;
    int64_t last_dur;
} mpegts_tail_track_t;

// Finds the first TS sync lock (four consecutive 0x47 sync bytes spaced by 188, 192 or 204 bytes).
static int mpegts_detect_stride(const uint8_t *buf, int len, int *stride_out, int *offset_out) {
    static const int strides[3] = {188, 192, 204};
    const int limit = FFMIN(len, 204 * 4);
    for (int s = 0; s < 3; s++) {
        const int st = strides[s];
        for (int p = 0; p < limit && p + 3 * st < len; p++) {
            if (buf[p] == 0x47 && buf[p + st] == 0x47 && buf[p + 2 * st] == 0x47 && buf[p + 3 * st] == 0x47) {
                *stride_out = st;
                *offset_out = p;
                return 1;
            }
        }
    }
    return 0;
}

// Scans `[scan_start, file_size)` on `pb` in streaming 64 KiB chunks, updating `tr[0..n-1]` with the
// same forward max-duration rule as FFmpeg's `estimate_timings_from_pts` (`demux.c`). Returns 1 on
// clean sync and read, 0 if sync fails or I/O errors (caller falls back to `mpegts_open_again`).
static int mpegts_scan_tail_window(AVIOContext *pb, int64_t scan_start, int64_t file_size, mpegts_tail_track_t *tr, unsigned n,
                                   uint8_t *buf, int buf_cap) {
    for (unsigned i = 0; i < n; i++) {
        tr[i].seen = 0;
        tr[i].raw_dur = 0;
        tr[i].last_dur = 0;
    }
    if (avio_seek(pb, scan_start, SEEK_SET) < 0) {
        return 0;
    }
    const int64_t wrap_mask = (INT64_C(1) << 33) - 1;
    int stride = 0;
    int carry = 0;
    int64_t rem = file_size - scan_start;
    while (rem > 0) {
        const int want = (int)FFMIN((int64_t)(buf_cap - carry), rem);
        const int got = avio_read(pb, buf + carry, want);
        if (got <= 0) {
            break;
        }
        rem -= got;
        const int total = carry + got;
        int pos = 0;
        if (stride == 0) {
            if (!mpegts_detect_stride(buf, total, &stride, &pos)) {
                return 0;
            }
        }
        while (pos + stride <= total) {
            const uint8_t *pkt = buf + pos;
            if (pkt[0] != 0x47) {
                int found = -1;
                for (int q = pos + 1; q + 2 * stride < total; q++) {
                    if (buf[q] == 0x47 && buf[q + stride] == 0x47 && buf[q + 2 * stride] == 0x47) {
                        found = q;
                        break;
                    }
                }
                if (found < 0) {
                    pos = total - (total - pos < stride ? total - pos : stride - 1);
                    break;
                }
                pos = found;
                continue;
            }
            // Transport error indicator unset, PUSI set, payload present.
            if ((pkt[1] & 0x80) == 0 && (pkt[1] & 0x40) != 0 && (pkt[3] & 0x10) != 0) {
                const int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
                for (unsigned i = 0; i < n; i++) {
                    if (!tr[i].active || tr[i].pid != pid) {
                        continue;
                    }
                    int off = 4;
                    if ((pkt[3] & 0x20) != 0) {
                        off += 1 + pkt[4];
                    }
                    if (off + 14 <= 188) {
                        const uint8_t *pes = pkt + off;
                        const uint8_t sid = pes[3];
                        if (pes[0] == 0x00 && pes[1] == 0x00 && pes[2] == 0x01 &&
                            sid != 0xbc && sid != 0xbe && sid != 0xbf && sid != 0xf0 &&
                            sid != 0xf1 && sid != 0xf2 && sid != 0xf8 && sid != 0xff &&
                            (pes[7] & 0x80) != 0 && pes[8] >= 5) {
                            const uint8_t *t = pes + 9;
                            if ((t[0] & 0x01) != 0 && (t[2] & 0x01) != 0 && (t[4] & 0x01) != 0) {
                                const int64_t pts = ((int64_t)((t[0] >> 1) & 0x07) << 30) |
                                                    ((int64_t)t[1] << 22) |
                                                    ((int64_t)((t[2] >> 1) & 0x7f) << 15) |
                                                    ((int64_t)t[3] << 7) |
                                                    ((int64_t)(t[4] >> 1) & 0x7f);
                                int64_t delta = (pts - tr[i].start_time) & wrap_mask;
                                if (delta >= (INT64_C(1) << 33) - (int64_t)60 * 90000) {
                                    // Within 60 s before start_time (e.g. concatenated non-B-frame segment or
                                    // open-GOP preroll): negative relative to start_time, not a 26.5 h wrap.
                                    delta -= (INT64_C(1) << 33);
                                }
                                if (delta >= 0) {
                                    const int64_t dur = delta + tr[i].pkt_dur;
                                    if (dur > 0) {
                                        if (tr[i].raw_dur <= 0 || tr[i].last_dur <= 0 ||
                                            (tr[i].raw_dur < dur && llabs(dur - tr[i].last_dur) < (int64_t)60 * 90000)) {
                                            tr[i].raw_dur = dur;
                                        }
                                        tr[i].last_dur = dur;
                                        tr[i].seen = 1;
                                    }
                                }
                            }
                        }
                    }
                    break;
                }
            }
            pos += stride;
        }
        carry = total - pos;
        if (carry > 0 && pos > 0) {
            memmove(buf, buf + pos, (size_t)carry);
        }
    }
    return stride != 0;
}

#if defined(PION_FFMPEG_TESTING)
static _Thread_local int t_mpegts_tail_scans = 0;
static _Thread_local int t_mpegts_tail_second_win = 0;
static _Thread_local int t_mpegts_reopens = 0;

void pion_ffmpeg_test_mpegts_counters(int *tail_scans, int *second_win, int *reopens) {
    if (tail_scans != NULL) {
        *tail_scans = t_mpegts_tail_scans;
    }
    if (second_win != NULL) {
        *second_win = t_mpegts_tail_second_win;
    }
    if (reopens != NULL) {
        *reopens = t_mpegts_reopens;
    }
    t_mpegts_tail_scans = 0;
    t_mpegts_tail_second_win = 0;
    t_mpegts_reopens = 0;
}

int pion_ffmpeg_test_mpegts_detect_stride(const uint8_t *buf, int len, int *stride_out, int *offset_out) {
    return mpegts_detect_stride(buf, len, stride_out, offset_out);
}

int pion_ffmpeg_test_mpegts_scan_tail_buf(const uint8_t *buf, int64_t len, int pid, int64_t start_time, int64_t pkt_dur,
                                          int64_t *raw_dur_out) {
    reader_t mem = {0};
    mem.mem = buf;
    mem.mem_len = len;
    uint8_t *iobuf = av_malloc(32768);
    uint8_t *scanbuf = malloc(65536);
    if (iobuf == NULL || scanbuf == NULL) {
        av_free(iobuf);
        free(scanbuf);
        return -1;
    }
    AVIOContext *pb = avio_alloc_context(iobuf, 32768, 0, &mem, mem_read, NULL, mem_seek);
    if (pb == NULL) {
        av_free(iobuf);
        free(scanbuf);
        return -1;
    }
    mpegts_tail_track_t tr = {0};
    tr.pid = pid;
    tr.active = 1;
    tr.start_time = start_time;
    tr.pkt_dur = pkt_dur;
    int ok = mpegts_scan_tail_window(pb, 0, len, &tr, 1, scanbuf, 65536);
    if (raw_dur_out != NULL) {
        *raw_dur_out = tr.seen ? tr.raw_dur : 0;
    }
    av_freep(&pb->buffer);
    avio_context_free(&pb);
    free(scanbuf);
    return ok;
}

int pion_ffmpeg_test_mpegts_restore(const char *path, int *out_fields) {
    AVFormatContext *was = NULL;
    if (avformat_open_input(&was, path, NULL, NULL) < 0) {
        return -1;
    }
    if (avformat_find_stream_info(was, NULL) < 0) {
        avformat_close_input(&was);
        return -2;
    }
    int vidx = -1;
    for (unsigned i = 0; i < was->nb_streams; i++) {
        if (was->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            vidx = (int)i;
            break;
        }
    }
    if (vidx < 0) {
        avformat_close_input(&was);
        return -3;
    }
    AVCodecParameters *wpar = was->streams[vidx]->codecpar;
    wpar->format = AV_PIX_FMT_YUV422P;
    wpar->video_delay = 3;
    wpar->color_primaries = AVCOL_PRI_BT2020;
    wpar->color_trc = AVCOL_TRC_ARIB_STD_B67;
    wpar->color_space = AVCOL_SPC_BT2020_NCL;
    wpar->color_range = AVCOL_RANGE_JPEG;
    wpar->sample_aspect_ratio = (AVRational){16, 9};
    wpar->field_order = AV_FIELD_BB;

    reader_t r = {0};
    if (avformat_open_input(&r.fmt, path, NULL, NULL) < 0) {
        avformat_close_input(&was);
        return -4;
    }
    int rc = mpegts_find_stream_info(&r, was, 0);
    if (rc >= 0 && (unsigned)vidx < r.fmt->nb_streams) {
        const AVCodecParameters *par = r.fmt->streams[vidx]->codecpar;
        out_fields[0] = (int)par->format;
        out_fields[1] = par->video_delay;
        out_fields[2] = (int)par->color_primaries;
        out_fields[3] = (int)par->color_trc;
        out_fields[4] = (int)par->color_space;
        out_fields[5] = (int)par->color_range;
        out_fields[6] = par->sample_aspect_ratio.num;
        out_fields[7] = par->sample_aspect_ratio.den;
        out_fields[8] = (int)par->field_order;
    }
    avformat_close_input(&r.fmt);
    avformat_close_input(&was);
    return rc < 0 ? rc : 0;
}
#endif

// Fast tail-only duration scan when all streams are already known from Pass 1 (`probe <= probesize`
// and `back > 0`). Scans the last `back / 2` bytes (expanding once to `back` if any known A/V stream
// had no PTS there), updates stream/container durations identically to `mpegts_keep_ends`, and
// restores `r->fmt->pb` to its saved byte position so the reader never reopens or re-probes the file.
// Returns 1 if handled cleanly, 0 to fall back to `mpegts_open_again`.
static int mpegts_scan_tail(reader_t *r, int64_t back) {
    AVFormatContext *fmt = r->fmt;
    AVIOContext *pb = fmt->pb;
    const unsigned n = fmt->nb_streams;
    if (pb == NULL || n == 0 || fmt->duration <= 0) {
        return 0;
    }
    const int64_t saved_pos = avio_tell(pb);
    const int64_t file_size = avio_size(pb);
    if (saved_pos < 0 || file_size <= 0) {
        return 0;
    }
    int active_count = 0;
    for (unsigned i = 0; i < n; i++) {
        const AVStream *st = fmt->streams[i];
        if (mpegts_is_known(st) <= 0) {
            continue;
        }
        if (st->time_base.num != 1 || st->time_base.den != 90000 || st->pts_wrap_bits != 33) {
            return 0;
        }
        if (st->start_time != AV_NOPTS_VALUE) {
            active_count++;
        }
    }
    if (active_count == 0) {
        return 0;
    }
    mpegts_tail_track_t *tr = calloc(n, sizeof(*tr));
    const int buf_cap = 65536;
    uint8_t *buf = malloc((size_t)buf_cap);
    if (tr == NULL || buf == NULL) {
        free(tr);
        free(buf);
        return 0;
    }
    for (unsigned i = 0; i < n; i++) {
        const AVStream *st = fmt->streams[i];
        const AVCodecParameters *par = st->codecpar;
        if (mpegts_is_known(st) <= 0 || st->start_time == AV_NOPTS_VALUE) {
            continue;
        }
        tr[i].pid = st->id;
        tr[i].active = 1;
        tr[i].start_time = st->start_time;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
            const AVRational rate = st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0 ? st->avg_frame_rate : st->r_frame_rate;
            if (rate.num > 0 && rate.den > 0) {
                tr[i].pkt_dur = av_rescale_q(1, av_inv_q(rate), st->time_base);
            }
        } else if (par->codec_type == AVMEDIA_TYPE_AUDIO && par->sample_rate > 0) {
            const int fs = par->frame_size > 0 ? par->frame_size : (par->codec_id == AV_CODEC_ID_AAC ? 1024 : 0);
            if (fs > 0) {
                tr[i].pkt_dur = av_rescale_q(fs, (AVRational){1, par->sample_rate}, st->time_base);
            }
        }
    }
    const int64_t half = back / 2 >= ((int64_t)2 << 20) ? back / 2 : back;
    int64_t window = FFMIN(file_size, half);
    int used_second = 0;
    int ok = mpegts_scan_tail_window(pb, file_size - window, file_size, tr, n, buf, buf_cap);
    if (ok && window < FFMIN(file_size, back)) {
        int missing = 0;
        for (unsigned i = 0; i < n; i++) {
            if (tr[i].active && !tr[i].seen) {
                missing = 1;
                break;
            }
        }
        if (missing) {
            window = FFMIN(file_size, back);
            used_second = 1;
            ok = mpegts_scan_tail_window(pb, file_size - window, file_size, tr, n, buf, buf_cap);
        }
    }
    const int64_t restored = avio_seek(pb, saved_pos, SEEK_SET);
    if (!ok || restored < 0) {
        free(tr);
        free(buf);
        return 0;
    }
#if defined(PION_FFMPEG_TESTING)
    t_mpegts_tail_scans++;
    if (used_second) {
        t_mpegts_tail_second_win++;
    }
#else
    (void)used_second;
#endif
    const int64_t was_dur = fmt->duration;
    const int64_t most = was_dur + 10 * AV_TIME_BASE;
    for (unsigned i = 0; i < n; i++) {
        if (!tr[i].seen) {
            continue;
        }
        AVStream *st = fmt->streams[i];
        if (tr[i].raw_dur > 0 && near_us(tr[i].raw_dur, st->time_base) <= most) {
            st->duration = FFMAX(st->duration, tr[i].raw_dur);
        } else if (st->duration > 0 && near_us(st->duration, st->time_base) > most) {
            st->duration = AV_NOPTS_VALUE;
        }
    }
    const int64_t last = mpegts_length(fmt, most), whole = last > 0 ? last : was_dur;
    if (whole > 0 && whole != fmt->duration) {
        fmt->duration = whole;
        fmt->bit_rate = av_rescale(file_size, 8 * AV_TIME_BASE, whole);
    }
    free(tr);
    free(buf);
    return 1;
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
    if (probe <= r->fmt->probesize && back > 0 && mpegts_scan_tail(r, back)) {
        return 0;
    }
    AVFormatContext *was = r->fmt;
    AVIOContext *io = r->io; // of a film in memory
    r->fmt = NULL;
    r->io = NULL;
#if defined(PION_FFMPEG_TESTING)
    t_mpegts_reopens++;
#endif
    const int32_t st = mpegts_open_again(r, was, url, was->iformat, without, probe, back);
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
