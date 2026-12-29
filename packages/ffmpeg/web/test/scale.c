// scale.c <seed> <pictures>, for scale.test.mjs: pictures of random kinds, sizes and contents, each made twice by FFmpeg's scaler, once with its
// own functions alone and once with those of native/pion_ffmpeg_web_scale.h in it. Whatever differs is printed, and at the end how many pictures
// were made, and how often each kind of function was ours.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libavutil/imgutils.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
#include "libswscale/lut3d.h"
#include "libswscale/swscale_internal.h"

#include "pion_ffmpeg_web_scale.h"

#define COUNT(list) (int)(sizeof(list) / sizeof(*(list)))

static int g_is_ours; // whether the next picture is made with our functions

// The kinds of functions that ours are, as FFmpeg calls them.
#define EACH(f) f(lumToYV12) f(chrToYV12) f(hyScale) f(hcScale) f(yuv2plane1) f(yuv2planeX) f(yuv2nv12cX) f(yuv2packed1) f(yuv2packed2) f(yuv2packedX)
#define FIELD(name) int name;
static struct {
    EACH(FIELD)
    int lut3d;
} g_put_in;

void __real_ff_sws_init_scale(SwsInternal *c);
void __wrap_ff_sws_init_scale(SwsInternal *c);
void __wrap_ff_sws_init_scale(SwsInternal *c) {
    __real_ff_sws_init_scale(c);
    if (!g_is_ours) {
        return;
    }
    const SwsInternal was = *c;
    scale_quickly(c);
#define TELL(name) g_put_in.name += c->name != was.name;
    EACH(TELL)
}

void __real_ff_sws_lut3d_apply(const SwsLut3D *lut, const uint8_t *in, int in_stride, uint8_t *out, int out_stride, int w, int h);
void __wrap_ff_sws_lut3d_apply(const SwsLut3D *lut, const uint8_t *in, int in_stride, uint8_t *out, int out_stride, int w, int h);
void __wrap_ff_sws_lut3d_apply(const SwsLut3D *lut, const uint8_t *in, int in_stride, uint8_t *out, int out_stride, int w, int h) {
    if (g_is_ours && scale_colours_quickly(lut, in, in_stride, out, out_stride, w, h)) {
        g_put_in.lut3d++;
        return;
    }
    __real_ff_sws_lut3d_apply(lut, in, in_stride, out, out_stride, w, h);
}

static uint64_t g_state;

static uint32_t any(void) { // splitmix64
    uint64_t z = g_state += 0x9e3779b97f4a7c15u;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
    return (uint32_t)((z ^ (z >> 31)) >> 16);
}

static int below(int n) {
    return (int)(any() % (uint32_t)n);
}

// FFmpeg takes a second for the table of an HDR film. Here it has any numbers, the same both times, or slopes.
static uint64_t g_table;
int __wrap_ff_sws_color_map_generate_static(v3u16_t *lut, int size, const SwsColorMap *map);
int __wrap_ff_sws_color_map_generate_static(v3u16_t *lut, int size, const SwsColorMap *map) {
    (void)map;
    const uint64_t state = g_state;
    g_state = g_table;
    for (int b = 0; b < size; b++) {
        for (int g = 0; g < size; g++) {
            for (int r = 0; r < size; r++) {
                const uint32_t v = any();
                *lut++ = g_table & 1 ? (v3u16_t){(uint16_t)(r * 1023), (uint16_t)(65535 - g * 1000 - b), (uint16_t)(b * 900 + r * 5)} : (v3u16_t){(uint16_t)v, (uint16_t)(v >> 16), (uint16_t)(v * 40503u >> 7)};
            }
        }
    }
    g_state = state;
    return 0;
}

// Those that are ours, and those beside them that must not be taken for one.
static const enum AVPixelFormat IN[] = {
    AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV444P, AV_PIX_FMT_YUV411P, AV_PIX_FMT_YUV410P, AV_PIX_FMT_YUV440P, AV_PIX_FMT_YUVJ420P, AV_PIX_FMT_YUVJ422P, AV_PIX_FMT_YUVA420P, AV_PIX_FMT_YUVA444P,
    AV_PIX_FMT_NV12, AV_PIX_FMT_NV21, AV_PIX_FMT_NV24, AV_PIX_FMT_YUYV422, AV_PIX_FMT_UYVY422, AV_PIX_FMT_YUV420P9LE, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_YUV422P10LE, AV_PIX_FMT_YUV444P10LE, AV_PIX_FMT_YUV420P12LE,
    AV_PIX_FMT_YUV422P12LE, AV_PIX_FMT_YUV444P12LE, AV_PIX_FMT_YUV420P14LE, AV_PIX_FMT_YUV420P16LE, AV_PIX_FMT_YUV444P16LE, AV_PIX_FMT_YUV420P10BE, AV_PIX_FMT_YUV420P16BE, AV_PIX_FMT_YUVA420P10LE,
    AV_PIX_FMT_YUVA444P16LE, AV_PIX_FMT_P010LE, AV_PIX_FMT_P016LE, AV_PIX_FMT_P210LE, AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY10LE, AV_PIX_FMT_GRAY16LE, AV_PIX_FMT_YA8, AV_PIX_FMT_PAL8, AV_PIX_FMT_MONOBLACK,
    AV_PIX_FMT_RGB24, AV_PIX_FMT_BGR24, AV_PIX_FMT_RGBA, AV_PIX_FMT_BGRA, AV_PIX_FMT_ARGB, AV_PIX_FMT_ABGR, AV_PIX_FMT_RGB0, AV_PIX_FMT_BGR0, AV_PIX_FMT_RGB565LE, AV_PIX_FMT_X2RGB10LE, AV_PIX_FMT_RGB48LE,
    AV_PIX_FMT_RGBA64LE, AV_PIX_FMT_BGRA64LE, AV_PIX_FMT_RGBA64BE, AV_PIX_FMT_GBRP, AV_PIX_FMT_GBRAP, AV_PIX_FMT_GBRP10LE, AV_PIX_FMT_GBRP16LE, AV_PIX_FMT_XYZ12LE,
};
static const enum AVPixelFormat OUT[] = {
    AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV444P, AV_PIX_FMT_YUV411P, AV_PIX_FMT_YUVJ420P, AV_PIX_FMT_YUVA420P, AV_PIX_FMT_YUVA444P, AV_PIX_FMT_NV12, AV_PIX_FMT_NV21, AV_PIX_FMT_NV24, AV_PIX_FMT_YUYV422,
    AV_PIX_FMT_UYVY422, AV_PIX_FMT_YUV420P9LE, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_YUV422P10LE, AV_PIX_FMT_YUV444P10LE, AV_PIX_FMT_YUV420P12LE, AV_PIX_FMT_YUV444P12LE, AV_PIX_FMT_YUV420P14LE, AV_PIX_FMT_YUV420P16LE,
    AV_PIX_FMT_YUV444P16LE, AV_PIX_FMT_YUV420P10BE, AV_PIX_FMT_YUV420P16BE, AV_PIX_FMT_YUVA420P10LE, AV_PIX_FMT_YUVA444P16LE, AV_PIX_FMT_P010LE, AV_PIX_FMT_P012LE, AV_PIX_FMT_P016LE, AV_PIX_FMT_GRAY8,
    AV_PIX_FMT_GRAY10LE, AV_PIX_FMT_GRAY16LE, AV_PIX_FMT_YA8, AV_PIX_FMT_MONOBLACK, AV_PIX_FMT_RGB24, AV_PIX_FMT_BGR24, AV_PIX_FMT_RGBA, AV_PIX_FMT_BGRA, AV_PIX_FMT_ARGB, AV_PIX_FMT_ABGR, AV_PIX_FMT_RGB0,
    AV_PIX_FMT_BGR0, AV_PIX_FMT_RGB565LE, AV_PIX_FMT_RGB8, AV_PIX_FMT_X2RGB10LE, AV_PIX_FMT_RGB48LE, AV_PIX_FMT_RGBA64LE, AV_PIX_FMT_BGRA64LE, AV_PIX_FMT_RGBA64BE, AV_PIX_FMT_GBRP, AV_PIX_FMT_GBRAP, AV_PIX_FMT_GBRP10LE,
    AV_PIX_FMT_GBRP16LE,
};
static const enum AVPixelFormat MOST[] = { // what the engine asks for
    AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV444P, AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_P010LE, AV_PIX_FMT_RGBA, AV_PIX_FMT_RGBA64LE,
};

// A picture whose planes lie in memory of their own.
typedef struct picture {
    AVFrame *frame;
    uint8_t *memory[4];
    size_t size[4], width[4], height[4]; // of the memory, of a row, and how many rows
} picture_t;

static void lose(void *opaque, uint8_t *data) {
    (void)opaque;
    (void)data;
}

// `room`: what is left free before the first row and behind the last one. `beside`: what is behind each row at least.
static picture_t new_picture(enum AVPixelFormat format, int w, int h, int align, int beside, size_t room) {
    picture_t p = {.frame = av_frame_alloc()};
    p.frame->format = format;
    p.frame->width = w;
    p.frame->height = h;
    int width[4];
    av_image_fill_linesizes(width, format, w);
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(format);
    for (int i = 0; i < 4 && width[i] > 0; i++) {
        const int stride = FFALIGN(width[i] + beside, align);
        p.width[i] = width[i];
        p.height[i] = i == 1 || i == 2 ? AV_CEIL_RSHIFT(h, desc->log2_chroma_h) : h;
        p.size[i] = stride * (p.height[i] - 1) + p.width[i] + 2 * room;
        p.memory[i] = av_malloc(p.size[i]);
        p.frame->data[i] = p.memory[i] + room;
        p.frame->linesize[i] = stride;
        p.frame->buf[i] = av_buffer_create(p.memory[i], p.size[i], lose, NULL, 0);
    }
    if (desc->flags & AV_PIX_FMT_FLAG_PAL) {
        p.size[1] = AVPALETTE_SIZE;
        p.frame->data[1] = p.memory[1] = av_malloc(p.size[1]);
        p.frame->buf[1] = av_buffer_create(p.memory[1], p.size[1], lose, NULL, 0);
    }
    return p;
}

static void free_picture(picture_t *p) {
    av_frame_free(&p->frame);
    for (int i = 0; i < 4; i++) {
        av_free(p->memory[i]);
    }
}

enum { ANY_BITS, ANY_NUMBERS, SLOPES, ENDS, ONE_COLOUR, CONTENTS };

static void fill(picture_t *p, int content) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(p->frame->format);
    const AVComponentDescriptor *first = &desc->comp[0];
    const int is_deep = first->depth > 8;
    if (first->depth + first->shift > 16 || (desc->flags & AV_PIX_FMT_FLAG_BITSTREAM)) {
        content = ANY_BITS;
    }
    const uint32_t top = is_deep ? (1u << FFMIN(16, first->depth)) - 1 : 255;
    for (int i = 0; i < 4 && p->memory[i] != NULL; i++) {
        const uint32_t from = any() & top, slow = 1 + any() % 7, noise = 1 + (top >> (3 + any() % 6));
        for (size_t at = 0; at + is_deep < p->size[i]; at += 1 + is_deep) {
            const uint32_t to = (from + (uint32_t)at / slow) % (2 * top);
            uint32_t v = content == ANY_NUMBERS ? any() & top : content == SLOPES ? FFMIN(top, (to > top ? 2 * top - to : to) + any() % noise) : content == ENDS ? (any() & 1 ? top : 0) : content == ONE_COLOUR ? from : any();
            if (is_deep) {
                v = content == ANY_BITS ? v : v << first->shift;
                v = desc->flags & AV_PIX_FMT_FLAG_BE ? av_bswap16((uint16_t)v) : v;
                p->memory[i][at + 1] = (uint8_t)(v >> 8);
            }
            p->memory[i][at] = (uint8_t)v;
        }
    }
}

static int make(const SwsContext *how, const picture_t *from, picture_t *to, int is_ours, uint8_t before) {
    for (int i = 0; i < 4 && to->memory[i] != NULL; i++) {
        memset(to->memory[i], before, to->size[i]);
    }
    g_is_ours = is_ours;
    SwsContext *scaler = sws_alloc_context();
    scaler->flags = how->flags;
    scaler->dither = how->dither;
    scaler->threads = 1;
    const int rc = sws_scale_frame(scaler, to->frame, from->frame);
    sws_free_context(&scaler);
    return FFMIN(rc, 0);
}

// Where the two first differ, as the number of the plane, the row and the byte in it. FFmpeg's own functions may write behind the end of a row, for
// example whole pairs of pixels. So with `again`, made by them too, over 0x3c, what lies there counts only where they left that alone.
static int is_different(const picture_t *a, const picture_t *b, const picture_t *again, size_t where[3]) {
    for (int i = 0; i < 4 && a->memory[i] != NULL; i++) {
        const size_t stride = a->frame->linesize[i], room = a->frame->data[i] - a->memory[i];
        for (size_t at = 0; at < a->size[i]; at++) {
            const size_t row = (at - room) / stride, byte = (at - room) % stride;
            const int is_inside = at >= room && row < a->height[i] && byte < a->width[i];
            if (a->memory[i][at] != b->memory[i][at] && (is_inside || again == NULL || again->memory[i][at] == 0x3c)) {
                where[0] = i;
                where[1] = row;
                where[2] = byte;
                return 1;
            }
        }
    }
    return 0;
}

static int a_size(void) {
    const int kind = below(4);
    return kind == 0 ? 1 + below(12) : kind == 1 ? 1 + below(80) : kind == 2 ? 2 + 2 * below(100) : 16 + 16 * below(20);
}

// Ours begin with rows of 16.
static int a_width(void) {
    return below(8) == 0 ? a_size() : 15 + a_size();
}

static void set_colours(AVFrame *frame, int is_hdr) {
    static const enum AVColorSpace SPACES[] = {AVCOL_SPC_BT709, AVCOL_SPC_SMPTE170M, AVCOL_SPC_BT2020_NCL, AVCOL_SPC_UNSPECIFIED};
    const int is_rgb = !!(av_pix_fmt_desc_get(frame->format)->flags & AV_PIX_FMT_FLAG_RGB);
    frame->color_range = is_rgb || below(2) ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    frame->colorspace = is_rgb ? AVCOL_SPC_RGB : SPACES[below(COUNT(SPACES))];
    frame->color_primaries = is_hdr ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
    frame->color_trc = is_hdr ? below(2) ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084 : AVCOL_TRC_BT709;
    frame->chroma_location = below(4);
}

static enum AVPixelFormat a_format(int is_usual, const enum AVPixelFormat *all, int count) {
    return is_usual ? MOST[below(COUNT(MOST))] : all[below(count)];
}

static void say(const picture_t *p) {
    const AVFrame *f = p->frame;
    printf("%s %dx%d stride %d range %d space %d primaries %d trc %d chroma %d", av_get_pix_fmt_name(f->format), f->width, f->height, f->linesize[0], f->color_range, f->colorspace, f->color_primaries, f->color_trc, f->chroma_location);
}

// One picture. Returns 0, or 1 where it is not the same.
static int compare(uint64_t seed, int n, int *made) {
    static const int KINDS[] = {SWS_FAST_BILINEAR, SWS_BILINEAR, SWS_BICUBIC, SWS_X, SWS_POINT, SWS_AREA, SWS_BICUBLIN, SWS_GAUSS, SWS_SINC, SWS_LANCZOS, SWS_SPLINE};
    g_state = seed * 1000003u + (uint64_t)n;
    g_table = any();
    const int is_usual = below(3) == 0, is_hdr = below(12) == 0;
    const enum AVPixelFormat in = a_format(is_usual, IN, COUNT(IN)), out = a_format(is_usual, OUT, COUNT(OUT));
    const AVPixFmtDescriptor *from = av_pix_fmt_desc_get(in), *to = av_pix_fmt_desc_get(out);
    const int in_w = a_width(), in_h = a_size(), out_w = below(4) == 0 ? in_w : a_width(), out_h = below(4) == 0 ? in_h : a_size();
    SwsContext how = {
        .flags = KINDS[below(COUNT(KINDS))] | (below(3) == 0 ? SWS_ACCURATE_RND : 0) | (below(4) == 0 ? SWS_FULL_CHR_H_INT : 0) | (below(4) == 0 ? SWS_FULL_CHR_H_INP : 0),
        .dither = below(3) == 0 ? below(SWS_DITHER_NB) : SWS_DITHER_AUTO,
    };
    // Samples of more than a byte lie where the engine has them too. Without room around it a build with -fsanitize=address finds what is read there.
    const int align = FFMAX(1 << below(7), from->comp[0].depth > 8 || to->comp[0].depth > 8 ? 16 : 1), beside = 16 * below(3);
    const size_t room = below(4) == 0 ? 0 : 64;
    picture_t source = new_picture(in, in_w, in_h, align, beside, room), pictures[3];
    fill(&source, below(CONTENTS));
    set_colours(source.frame, is_hdr);
    if (below(6) == 0) { // upside down, as `vflip` leaves it
        for (int i = 0; i < 4 && source.width[i] > 0; i++) {
            source.frame->data[i] += source.frame->linesize[i] * (ptrdiff_t)(source.height[i] - 1);
            source.frame->linesize[i] *= -1;
        }
    }
    for (int i = 0; i < 3; i++) {
        pictures[i] = new_picture(out, out_w, out_h, align, beside, room);
        if (i == 0) {
            set_colours(pictures[i].frame, 0);
        } else {
            av_frame_copy_props(pictures[i].frame, pictures[0].frame);
        }
    }
    // FFmpeg 8.1.4 goes through RGB where the matrix changes, and ends the program if it has no filter for that: from 256 numbers on.
    const int reach = how.flags & (SWS_SINC | SWS_SPLINE) ? 20 : 8;
    const int is_far = FFMAX(reach * in_w / FFMAX(out_w >> to->log2_chroma_w, 1), reach * in_h / FFMAX(out_h >> to->log2_chroma_h, 1)) > 240;
    int is_wrong = 0;
    if (!is_far || source.frame->colorspace == pictures[0].frame->colorspace) {
        const int rc = make(&how, &source, &pictures[0], 0, 0xa5), ours = make(&how, &source, &pictures[1], 1, 0xa5);
        size_t where[3] = {0};
        *made += rc == 0;
        is_wrong = rc != ours || (rc == 0 && is_different(&pictures[0], &pictures[1], NULL, where));
        if (is_wrong && rc == ours) {
            make(&how, &source, &pictures[2], 0, 0x3c);
            is_wrong = is_different(&pictures[0], &pictures[1], &pictures[2], where);
        }
        if (is_wrong) {
            printf("DIFFERENT: seed %llu, picture %d: ", (unsigned long long)seed, n);
            say(&source);
            printf(" -> ");
            say(&pictures[0]);
            printf(", flags %#x, dither %d: %d and %d, plane %zu, row %zu, byte %zu\n", how.flags, how.dither, rc, ours, where[0], where[1], where[2]);
        }
    }
    free_picture(&source);
    for (int i = 0; i < 3; i++) {
        free_picture(&pictures[i]);
    }
    return is_wrong;
}

int main(int count, char **words) {
    if (count != 3) {
        return 2;
    }
    av_log_set_level(AV_LOG_QUIET);
    int made = 0, wrong = 0;
    for (int n = 0; n < atoi(words[2]) && wrong < 10; n++) {
        wrong += compare(strtoull(words[1], NULL, 10), n, &made);
    }
    printf("{\"made\": %d, \"different\": %d, \"ours\": {", made, wrong);
#define SHOW(name) printf("\"" #name "\": %d, ", g_put_in.name);
    EACH(SHOW)
    printf("\"lut3d\": %d}}\n", g_put_in.lut3d);
    return 0;
}
