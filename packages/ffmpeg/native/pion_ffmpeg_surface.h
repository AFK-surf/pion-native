// Pictures that stay where the video hardware put them. A part of `pion_ffmpeg.c`, included once.
//
// A surface has a slot of its own and belongs to nobody but its handle: the reader may go on, seek or be closed meanwhile.
// So it takes along all that its reader knows of the picture (`give_surface`), and the calls here only pin their slot, for as
// long as it takes to hold the picture themselves: `surface_close` waits for no conversion and no caller.

#define PION_FFMPEG_SLOT_SURFACE 14u

#if defined(__APPLE__)
#include <CoreVideo/CoreVideo.h>
#endif

typedef struct {
    AVFrame *frame;    // it says itself which colours it has and how it lies, also where only the container knew
    AVBufferRef *held; // for its reader's count
    int64_t pts, dur;
    int to_sdr, upright, uncut; // what the reader makes of its pictures as RGBA
    int64_t light[PION_FFMPEG_LIGHT_CELLS];
} surface_t;

static void surface_free(surface_t *s) {
    if (s != NULL) {
        av_frame_free(&s->frame);
        av_buffer_unref(&s->held); // last: where there is room again, the memory is free, but for a picture that is lent
        free(s);
    }
}

// Whether the picture is given where it lies. Of the systems' own only VideoToolbox's so far; that of a pretended device lies
// in the usual memory.
static int stays(const reader_t *r, const AVFrame *f) {
    return r->may_stay && r->surfaces > 0 && r->fetched != NULL && size_ok(f->width, f->height) &&
           (f->format == AV_PIX_FMT_VIDEOTOOLBOX || (ANY_DEVICE && r->video.ctx->hw_device_ctx == NULL));
}

static int is_full(const reader_t *r) { return av_buffer_get_ref_count(r->held) > r->surfaces; }

#if defined(__APPLE__)
static void tag(CVPixelBufferRef p, CFStringRef key, CFTypeRef value) {
    if (value != NULL) {
        CVBufferSetAttachment(p, key, value, kCVAttachmentMode_ShouldPropagate); // so that its IOSurface gets it too
    } else {
        CVBufferRemoveAttachment(p, key); // the memory was another picture's before
    }
}

static void tag_bytes(CVPixelBufferRef p, CFStringRef key, const uint8_t *bytes, CFIndex n) {
    CFDataRef data = n > 0 ? CFDataCreate(NULL, bytes, n) : NULL;
    tag(p, key, data);
    if (data != NULL) {
        CFRelease(data);
    }
}

// The picture says its colours twice, in words and as a colour space, and whoever shows it may go by the space alone. There the
// system's own guess may stand, which FFmpeg before 7.1 leaves even on HDR. So it is made anew of the words, as FFmpeg does since.
static void tag_space(CVPixelBufferRef p) {
    tag(p, kCVImageBufferCGColorSpaceKey, NULL);
    if (__builtin_available(macOS 12.0, iOS 15.0, *)) { // before that the words alone have to do
        CFDictionaryRef words = CVBufferCopyAttachments(p, kCVAttachmentMode_ShouldPropagate);
        CGColorSpaceRef space = words != NULL ? CVImageBufferCreateColorSpaceFromAttachments(words) : NULL;
        if (space != NULL) {
            tag(p, kCVImageBufferCGColorSpaceKey, space);
            CFRelease(space);
        }
        if (words != NULL) {
            CFRelease(words);
        }
    }
}

// Says on the picture what the system has to know to show its colours. FFmpeg has done that for what the stream says of
// itself (`own`). Without the rest, HDR that only the container calls so is shown as SDR, and how bright it gets nobody knows.
static void label(const surface_t *s, const AVFrame *own) {
    const AVFrame *f = s->frame;
    CVPixelBufferRef p = (CVPixelBufferRef)(void *)f->data[3];
    int hdr = is_hdr(f->color_trc);
    if (own->color_primaries == AVCOL_PRI_UNSPECIFIED) {
        CFStringRef name = CVColorPrimariesGetStringForIntegerCodePoint(f->color_primaries);
        tag(p, kCVImageBufferColorPrimariesKey,
            name != NULL ? name : hdr ? kCVImageBufferColorPrimaries_ITU_R_2020 : kCVImageBufferColorPrimaries_ITU_R_709_2);
    }
    if (own->color_trc == AVCOL_TRC_UNSPECIFIED) {
        CFStringRef name = CVTransferFunctionGetStringForIntegerCodePoint(f->color_trc);
        tag(p, kCVImageBufferTransferFunctionKey, name != NULL ? name : kCVImageBufferTransferFunction_ITU_R_709_2);
    }
    if (no_matrix(own->colorspace)) { // the same as for RGBA (`setup_sws`)
        enum AVColorSpace matrix = hdr && no_matrix(f->colorspace) ? AVCOL_SPC_BT2020_NCL : matrix_or_default(f->colorspace, f->height);
        CFStringRef name = CVYCbCrMatrixGetStringForIntegerCodePoint(matrix == AVCOL_SPC_BT470BG ? AVCOL_SPC_SMPTE170M : matrix);
        tag(p, kCVImageBufferYCbCrMatrixKey, name != NULL ? name : kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    }
    tag_space(p);
    const int64_t *light = s->light, *colors = light + PION_FFMPEG_LIGHT_COLORS;
    static const int ORDER[8] = {2, 3, 4, 5, 0, 1, 6, 7}; // green, blue, red, white
    uint8_t display[24], level[4];
    for (int i = 0; i < 8; i++) {
        AV_WB16(display + 2 * i, (unsigned)colors[ORDER[i]]);
    }
    AV_WB32(display + 16, (uint32_t)light[PION_FFMPEG_LIGHT_MAX]);
    AV_WB32(display + 20, (uint32_t)light[PION_FFMPEG_LIGHT_MIN]);
    AV_WB16(level, (unsigned)light[PION_FFMPEG_LIGHT_MOST]);
    AV_WB16(level + 2, (unsigned)light[PION_FFMPEG_LIGHT_AVERAGE]);
    int is_whole = colors[1] > 0 && light[PION_FFMPEG_LIGHT_MAX] > 0;
    int has_level = light[PION_FFMPEG_LIGHT_MOST] > 0 || light[PION_FFMPEG_LIGHT_AVERAGE] > 0;
    tag_bytes(p, kCVImageBufferMasteringDisplayColorVolumeKey, display, hdr && is_whole ? 24 : 0);
    tag_bytes(p, kCVImageBufferContentLightLevelInfoKey, level, hdr && has_level ? 4 : 0);
}
#endif

// Says on the picture how it lies, where only its stream does: `surface_rgba` has no stream any more.
static int keep_shape(reader_t *r, AVStream *st, AVFrame *f) {
    f->sample_aspect_ratio = av_guess_sample_aspect_ratio(r->fmt, st, f);
    int32_t matrix[9];
    AVFrameSideData *own = av_frame_get_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
    if ((own != NULL && own->size >= sizeof(matrix)) || !stream_matrix(st, matrix)) { // as `shown_as` has it
        return 1;
    }
    av_frame_remove_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
    own = av_frame_new_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX, sizeof(matrix));
    if (own != NULL) {
        memcpy(own->data, matrix, sizeof(matrix));
    }
    return own != NULL;
}

// Takes the picture in `r->frame` as a surface that has no handle yet (`surface_out`).
static int64_t give_surface(reader_t *r, int64_t pts, int64_t dur, uint8_t **out, int64_t *info) {
    AVStream *st = r->fmt->streams[r->video.index];
    surface_t *s = calloc(1, sizeof(*s));
    if (s == NULL || (s->held = av_buffer_ref(r->held)) == NULL || (s->frame = av_frame_clone(r->frame)) == NULL ||
        !keep_shape(r, st, s->frame)) {
        surface_free(s);
        return PION_FFMPEG_E_NOMEM;
    }
    s->frame->color_trc = transfer_of(r);
    s->frame->color_primaries = gamut_of(r);
    s->frame->colorspace = matrix_of(r);
    learn_light(r);
    memcpy(s->light, r->light, sizeof(s->light));
    s->to_sdr = r->to_sdr;
    s->upright = r->upright;
    s->uncut = r->uncut;
    s->pts = pts;
    s->dur = dur;
#if defined(__APPLE__)
    if (s->frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
        label(s, r->frame);
    }
#endif
    r->by_device = 1;
    *out = (uint8_t *)s;
    info[0] = PION_FFMPEG_KIND_VIDEO;
    info[1] = pts;
    info[2] = dur;
    info[3] = info[9] = s->frame->width;
    info[4] = info[10] = s->frame->height;
    info[5] = 1;
    turn_t turn; // rows become columns, then it is mirrored; what is said is mirrored first, then turned
    shown_as(r, st, s->frame, &info[9], &info[10], &turn);
    info[7] = turn.swap ? (turn.flip_x ? 90 : 270) : (turn.flip_y ? 180 : 0);
    info[8] = turn.swap ^ turn.flip_x ^ turn.flip_y;
    return 1;
}

static void surface_drop(uint8_t *out) { surface_free((surface_t *)(void *)out); }

static int64_t surface_out(uint8_t **out, int64_t *info) {
    surface_t *s = (surface_t *)(void *)*out;
    *out = NULL;
    int64_t h = publish(s, PION_FFMPEG_SLOT_SURFACE);
    if (h <= 0) {
        surface_free(s);
        return h;
    }
    info[6] = h;
    return 1;
}

int64_t pion_ffmpeg_reader_next_decoded(int64_t h, uint8_t **out, int64_t *info) {
    return reader_next_as(h, out, info, AS_IT_LIES);
}

int64_t pion_ffmpeg_reader_next_step(int64_t h, uint8_t **out, int64_t *info) {
    return reader_next_as(h, out, info, IN_STEPS);
}

int64_t pion_ffmpeg_reader_passed(int64_t h, uint8_t **out, int64_t *info) {
    return reader_next_as(h, out, info, THE_PASSED);
}

int32_t pion_ffmpeg_reader_surfaces(int64_t h) {
    pion_ffmpeg_slot_t *slot = pin(h, PION_FFMPEG_SLOT_READER); // it may be reading
    if (slot == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = slot->obj;
    int n = r->held == NULL ? 0 : av_buffer_get_ref_count(r->held) - 1;
    unpin(slot);
    return n;
}

int32_t pion_ffmpeg_surface_borrow(int64_t h, void **picture, void **hold) {
    if (picture == NULL || hold == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *picture = *hold = NULL;
    pion_ffmpeg_slot_t *slot = pin(h, PION_FFMPEG_SLOT_SURFACE);
    if (slot == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    AVFrame *f = av_frame_clone(((const surface_t *)slot->obj)->frame);
    unpin(slot);
    if (f == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    *picture = f->format == AV_PIX_FMT_VIDEOTOOLBOX ? f->data[3] : f->data[0];
    *hold = f;
    return 0;
}

void pion_ffmpeg_surface_return(void *hold) {
    AVFrame *f = hold;
    av_frame_free(&f);
}

// Through a reader that has nothing but this picture, so that it goes the same way as all others.
int64_t pion_ffmpeg_surface_rgba(int64_t h, uint8_t **out, int64_t *info) {
    if (out == NULL || info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    memset(info, 0, 9 * sizeof(*info));
    pion_ffmpeg_slot_t *slot = pin(h, PION_FFMPEG_SLOT_SURFACE);
    if (slot == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    forget_why();
    const surface_t *s = slot->obj;
    int64_t pts = s->pts, dur = s->dur;
    reader_t *r = calloc(1, sizeof(*r));
    int rc = AVERROR(ENOMEM);
    if (r != NULL && (r->fmt = avformat_alloc_context()) != NULL && avformat_new_stream(r->fmt, NULL) != NULL &&
        (r->frame = av_frame_clone(s->frame)) != NULL && (r->fetched = av_frame_alloc()) != NULL) {
        r->to_sdr = s->to_sdr;
        r->upright = s->upright;
        r->uncut = s->uncut;
        r->lit = 1;
        r->threads = 1;
        memcpy(r->light, s->light, sizeof(r->light));
        rc = 0;
    }
    unpin(slot);
    rc = rc < 0 ? rc : fetch(r);
    int64_t n = rc < 0 ? status_of(rc) : give_video(r, pts, dur, out, info);
    reader_free(r);
    return n;
}

int32_t pion_ffmpeg_surface_close(int64_t h) {
    int32_t rc = 0;
    surface_free(unpublish(h, PION_FFMPEG_SLOT_SURFACE, &rc));
    return rc;
}
