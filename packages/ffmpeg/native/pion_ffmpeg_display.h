// Display rotation and mirroring (AV_PKT_DATA_DISPLAYMATRIX) on stream copy, without re-encoding.
// A part of `pion_ffmpeg.c`, included once, behind `pion_ffmpeg_tag.h`.

#ifndef PION_FFMPEG_DISPLAY_H
#define PION_FFMPEG_DISPLAY_H

static int display_has_spec(const extras_t *x) { return x != NULL && x->display_set != 0; }

// MP4, MOV and their relatives (M4V/ipod, 3GP, ...), plus Matroska and WebM (FFmpeg >= 6.0 / libavformat >= 60)
// write AV_PKT_DATA_DISPLAYMATRIX into container headers.
static int display_format_ok(const AVOutputFormat *of) {
    if (of == NULL || of->name == NULL) {
        return 0;
    }
#if LIBAVFORMAT_VERSION_MAJOR >= 60
    return is_mov(of) || av_match_name("matroska", of->name) || av_match_name("webm", of->name);
#else
    return is_mov(of);
#endif
}

// Builds the 3x3 fixed-point display matrix for "mirror left-to-right first (if `mir`), then rotate clockwise by `rot`".
// Point (x, y) maps to (a*x + c*y, b*x + d*y), stored as [a, b, 0, c, d, 0, 0, 0, 1<<30].
static void display_build_matrix(int rot, int mir, int32_t m[9]) {
    memset(m, 0, 9 * sizeof(*m));
    const int32_t one = 1 << 16;
    m[8] = 1 << 30;
    switch (rot) {
        case 0:
            m[0] = mir ? -one : one;
            m[4] = one;
            break;
        case 90:
            m[1] = mir ? -one : one;
            m[3] = -one;
            break;
        case 180:
            m[0] = mir ? one : -one;
            m[4] = -one;
            break;
        case 270:
            m[1] = mir ? one : -one;
            m[3] = one;
            break;
        default:
            m[0] = one;
            m[4] = one;
            break;
    }
}

static int32_t display_write_stream(AVStream *st, int rot, int mir) {
    av_dict_set(&st->metadata, "rotate", NULL, 0);
    if (rot == 0 && mir == 0) {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
        av_packet_side_data_remove(st->codecpar->coded_side_data, &st->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
        return 0;
#else
        int32_t id[9];
        display_build_matrix(0, 0, id);
        uint8_t *to = av_stream_new_side_data(st, AV_PKT_DATA_DISPLAYMATRIX, sizeof(id));
        if (to == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        memcpy(to, id, sizeof(id));
        return 0;
#endif
    }
    int32_t m[9];
    display_build_matrix(rot, mir, m);
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
    AVPacketSideData *sd = av_packet_side_data_new(&st->codecpar->coded_side_data, &st->codecpar->nb_coded_side_data,
                                                   AV_PKT_DATA_DISPLAYMATRIX, sizeof(m), 0);
    if (sd == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    memcpy(sd->data, m, sizeof(m));
#else
    uint8_t *to = av_stream_new_side_data(st, AV_PKT_DATA_DISPLAYMATRIX, sizeof(m));
    if (to == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    memcpy(to, m, sizeof(m));
#endif
    return 0;
}

// Applies caller-requested display rotation / mirroring to all non-cover video streams before the output file is created.
static int32_t display_put(AVFormatContext *out, const extras_t *x) {
    if (!display_has_spec(x)) {
        return 0;
    }
    if (!display_format_ok(out->oformat)) {
        return bsf_says(PION_FFMPEG_E_CONTAINER,
                        "the format %s cannot store display rotation or mirroring (MP4, MOV, M4V, 3GP, Matroska and WebM can)",
                        out->oformat->name);
    }
    int n_video = 0;
    for (unsigned i = 0; i < out->nb_streams; i++) {
        AVStream *st = out->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO || is_cover(st)) {
            continue;
        }
        n_video++;
        int64_t cur_rot = 0, cur_mir = 0;
        stream_orientation(st, &cur_rot, &cur_mir);
        if (x->display_rot < 0 || x->display_mir < 0) {
            int32_t cm[9];
            turn_t ct;
            if (stream_matrix(st, cm) && !matrix_turn(cm, &ct)) {
                return bsf_says(PION_FFMPEG_E_BAD_ARG,
                                "input video has a non-right-angle display matrix (%d degrees); pass both rotation (0, 90, 180 or 270) and mirrored",
                                (int)cur_rot);
            }
        }
        int new_rot = x->display_rot >= 0 ? x->display_rot : (int)cur_rot;
        int new_mir = x->display_mir >= 0 ? x->display_mir : (int)cur_mir;
        int32_t rc = display_write_stream(st, new_rot, new_mir);
        if (rc != 0) {
            return rc;
        }
    }
    if (n_video == 0) {
        return bsf_says(PION_FFMPEG_E_BAD_ARG, "rotation and mirrored require a video stream");
    }
    return 0;
}

int32_t pion_ffmpeg_extras_display(void *extras, int32_t rotation, int32_t mirrored) {
    extras_t *x = extras;
    if (x == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (rotation != -1 && rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) {
        return bsf_says(PION_FFMPEG_E_BAD_ARG, "rotation must be 0, 90, 180 or 270 (got %d)", rotation);
    }
    if (mirrored != -1 && mirrored != 0 && mirrored != 1) {
        return bsf_says(PION_FFMPEG_E_BAD_ARG, "mirrored must be 0 or 1 (got %d)", mirrored);
    }
    x->display_rot = rotation;
    x->display_mir = mirrored;
    x->display_set = (rotation >= 0 || mirrored >= 0) ? 1 : 0;
    return 0;
}

#endif
