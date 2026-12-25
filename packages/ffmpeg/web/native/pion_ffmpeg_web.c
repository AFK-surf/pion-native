// The browser build of the bridge: `../../native/pion_ffmpeg.c` as it is, and transcoding jobs on
// top of its reader and writer. One translation unit, so that the jobs live in the same handle table.

#include "../../native/pion_ffmpeg.c"

#include "pion_ffmpeg_web.h"

// Of FFmpeg's source.
#include "libswscale/cms.h"
#include "libswscale/swscale_internal.h"

#include <libavutil/csp.h>

// No other kind of the bridge may have this number: its handles would pass for jobs. 4 is that of its remuxers.
#define PION_FFMPEG_SLOT_JOB 8u
_Static_assert(PION_FFMPEG_SLOT_JOB > PION_FFMPEG_SLOT_PARTS, "a job needs a slot kind that the bridge does not use");

// The engine gives this many numbers (READER_CELLS in web/src/ffmpeg.js) and leaves those it does not know at 0.
_Static_assert(PION_FFMPEG_RCFG_CELLS <= 32, "web/src/ffmpeg.js gives a reader too few numbers");

// How long the last picture stays that does not say so.
#define LAST_US 33333

// libavutil's helper to share work among threads, in the place of its own: without threads that one only
// fails, and FFmpeg 8.1's colour mapping (libswscale/cms.c), which HDR needs, takes this for an error.
struct AVSliceThread {
    void *priv;
    void (*work)(void *priv, int job, int thread, int jobs, int threads);
    void (*alongside)(void *priv);
};
typedef struct AVSliceThread AVSliceThread;

int avpriv_slicethread_create(AVSliceThread **out, void *priv, void (*work)(void *, int, int, int, int),
                              void (*alongside)(void *), int threads);
void avpriv_slicethread_execute(AVSliceThread *t, int jobs, int with_alongside);
void avpriv_slicethread_free(AVSliceThread **t);

int avpriv_slicethread_create(AVSliceThread **out, void *priv, void (*work)(void *, int, int, int, int),
                              void (*alongside)(void *), int threads) {
    (void)threads;
    *out = av_malloc(sizeof(**out));
    if (*out == NULL) {
        return AVERROR(ENOMEM);
    }
    **out = (AVSliceThread){priv, work, alongside};
    return 1;
}

void avpriv_slicethread_execute(AVSliceThread *t, int jobs, int with_alongside) {
    for (int i = 0; i < jobs; i++) {
        t->work(t->priv, i, 0, jobs, 1);
    }
    if (with_alongside && t->alongside != NULL) {
        t->alongside(t->priv);
    }
}

void avpriv_slicethread_free(AVSliceThread **t) {
    av_freep(t);
}

// FFmpeg does not always say that memory ran out: some of it answers that the data is bad or the input over, or goes
// on without what it could not keep. So the linker has the two functions that it allocates with come by here (`--wrap`).
void *__real_realloc(void *p, size_t size);
int __real_posix_memalign(void **out, size_t align, size_t size);
void *__wrap_realloc(void *p, size_t size);
int __wrap_posix_memalign(void **out, size_t align, size_t size);

static int g_ran_out;

void *__wrap_realloc(void *p, size_t size) {
    void *out = __real_realloc(p, size);
    g_ran_out |= out == NULL && size > 0;
    return out;
}

int __wrap_posix_memalign(void **out, size_t align, size_t size) {
    int rc = __real_posix_memalign(out, align, size);
    g_ran_out |= rc != 0;
    return rc;
}

int32_t pion_ffmpeg_web_ran_out(void) {
    int before = g_ran_out;
    g_ran_out = 0;
    return before;
}

// The table with which swscale turns HDR into plain colours takes far longer to make than a picture, and it makes
// one for each graph, so for each picture that is shown. The linker has it ask here (`--wrap`), where the last one
// is kept. There is one thread, so no lock.
int __real_ff_sws_color_map_generate_static(v3u16_t *lut, int size, const SwsColorMap *map);
int __wrap_ff_sws_color_map_generate_static(v3u16_t *lut, int size, const SwsColorMap *map);

int __wrap_ff_sws_color_map_generate_static(v3u16_t *lut, int size, const SwsColorMap *map) {
    static v3u16_t *kept;
    static int kept_size;
    static SwsColorMap kept_map;
    size_t bytes = (size_t)size * (size_t)size * (size_t)size * sizeof(*lut);
    if (kept != NULL && kept_size == size && memcmp(&kept_map, map, sizeof(*map)) == 0) {
        memcpy(lut, kept, bytes);
        return 0;
    }
    int rc = __real_ff_sws_color_map_generate_static(lut, size, map);
    if (rc >= 0) {
        av_free(kept);
        int before = g_ran_out;
        kept = av_memdup(lut, bytes); // without memory for it the next one is made again
        g_ran_out = before;
        kept_size = size;
        kept_map = *map;
    }
    return rc;
}

// Between full and studio range FFmpeg 8 maps the ends of the colours, 0 and 255, to 16 and 240. That puts no colour, 128,
// at 128.44, so that faint blues and reds go grey, and more so with each export. The middle has to stay the middle.
void __real_ff_sws_init_scale(SwsInternal *c);
void __wrap_ff_sws_init_scale(SwsInternal *c);
void __real_ff_sws_init_range_convert(SwsInternal *c);
void __wrap_ff_sws_init_range_convert(SwsInternal *c);

static void keep_middle(SwsInternal *c) {
    if (c->chrConvertRange != NULL) {
        int deep = c->dstBpc > 14;
        int shift = deep ? 18 : 14; // of the factor, for samples of 19 or 15 bits
        int64_t middle = deep ? 1 << 18 : 1 << 14;
        c->chrConvertRange_offset = (middle << shift) - middle * c->chrConvertRange_coeff + (1 << (shift - 1));
    }
}

void __wrap_ff_sws_init_scale(SwsInternal *c) {
    __real_ff_sws_init_scale(c);
    keep_middle(c);
}

void __wrap_ff_sws_init_range_convert(SwsInternal *c) {
    __real_ff_sws_init_range_convert(c);
    keep_middle(c);
}

// What a file says of the screen it was made on and of the light in each picture. The browser's decoder does not
// tell it, so it is left out for FFmpeg's too: both show the same, and the table above stays the same.
static void forget_light(AVFrame *f) {
    static const enum AVFrameSideDataType KINDS[] = {
        AV_FRAME_DATA_MASTERING_DISPLAY_METADATA, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL, AV_FRAME_DATA_DYNAMIC_HDR_PLUS,
        AV_FRAME_DATA_DYNAMIC_HDR_VIVID,
    };
    for (size_t i = 0; i < sizeof(KINDS) / sizeof(KINDS[0]); i++) {
        av_frame_remove_side_data(f, KINDS[i]);
    }
}

typedef struct chain {
    AVFilterGraph *graph; // made from the first frame
    AVFilterContext *src;
    AVFilterContext *sink;
    const char *text; // one of the job's
    int closed; // the source was told the end
    int done;   // the sink gave everything
    struct {
        int width, height, format, matrix, range;
        AVRational sar;
    } of; // the pictures that the graph was made for
} chain_t;

// No level of a codec has larger pictures than this (HEVC 7.2). Where one says so, it is as a rule damage.
#define MOST_PIXELS 142606336

// No codec lets more pictures than this be stored ahead of one that is shown before them.
#define MOST_AHEAD 16

typedef struct job {
    reader_t *r;
    writer_t *w;
    chain_t video;
    chain_t audio;
    chain_t part_video; // what only the current part goes through, ahead of `video` and `audio`
    chain_t part_audio; // with its speed
    const char **texts; // the filters
    const char **part_texts; // among them, where those that parts name begin
    int near_ok;     // of a preview: the first picture that comes will do
    int preview;     // nothing is written: the caller takes the pictures and the sound
    int bt709;       // the matrix of the output, else BT.601
    AVRational fps;  // of the output
    int video_index; // input stream, -1 = none
    int decode;      // the caller decodes
    int encode;      // the caller encodes
    AVStream *out_video; // the caller's stream
    int64_t *parts; // PION_FFMPEG_PART_CELLS of each
    int n_parts, part;
    int64_t start_us, end_us, speed; // of the current part
    int64_t sound_end_us; // up to where its sound is read
    int keep_pitch;
    int64_t offset_us;               // where the current part starts in the output
    int video_over, audio_over; // the input is past the end of the part for this stream
    int begun;                  // the part has a picture: one was decoded, or the caller got a key packet of it
    int undated;                // packets of pictures after the part that did not say when they are decoded
    int moved_on;               // the demuxer is no longer where it was opened
    int ended;                  // the part is over, the next one not entered
    int over;                   // everything was read and the decoders are empty
    int too_large;              // there was no memory for a picture beyond MOST_PIXELS, which was left out
    int usual;                  // a picture came that is not that large
    AVFrame *in;                // the caller's decoder writes here
    AVFrame *before;            // what may be on screen where the part begins, see push_video
    AVFrame *late;              // a picture that is left out if the next one is due as well, see offer_video
    int64_t late_pts, late_dur;
    int64_t late_us;            // what begins by then in the output is late; INT64_MIN: nothing
    int64_t left_us;            // where the next one begins after one that was left out, or 0
    int skip;                   // the pictures up to the next key packet are not decoded
    AVFrame *out;               // the caller's encoder reads here
    AVFrame *sound;             // and the caller of a preview the sound here
    AVFrame *first_sound;       // has the format, rate and channels that all sound is brought to
    AVFrame *other_sound;       // and this one those that `to_first` was made for
    SwrContext *to_first;       // while the sound of the input is another than at first
    int64_t next_number;        // smallest frame number the muxer still takes
    int64_t position_us;
    int failed;
    int finished;
} job_t;

// Ready for another first frame.
static void chain_reset(chain_t *c) {
    avfilter_graph_free(&c->graph);
    c->src = NULL;
    c->sink = NULL;
    c->closed = 0;
    c->done = 0;
}

static void job_free(job_t *j) {
    if (j == NULL) {
        return;
    }
    chain_reset(&j->video);
    chain_reset(&j->audio);
    chain_reset(&j->part_video);
    chain_reset(&j->part_audio);
    av_frame_free(&j->in);
    av_frame_free(&j->before);
    av_frame_free(&j->late);
    av_frame_free(&j->out);
    av_frame_free(&j->sound);
    av_frame_free(&j->first_sound);
    av_frame_free(&j->other_sound);
    swr_free(&j->to_first);
    free(j->parts);
    free(j->texts);
    writer_free(j->w);
    reader_free(j->r);
    free(j);
}

// Builds the graph for frames like `f`, whose times are microseconds: `start`, the filters of `c`, `end`.
static int chain_open(chain_t *c, const AVFrame *f, int video, const char *start, const char *end) {
    c->graph = avfilter_graph_alloc();
    AVBufferSrcParameters *par = av_buffersrc_parameters_alloc();
    AVFilterInOut *in = NULL;
    AVFilterInOut *out = NULL;
    char *text = av_asprintf("%s%s%s%s%s", start, start[0] != 0 && c->text[0] != 0 ? "," : "", c->text,
                             (start[0] != 0 || c->text[0] != 0) && end[0] != 0 ? "," : "", end);
    int rc = c->graph == NULL || par == NULL || text == NULL ? AVERROR(ENOMEM) : 0;
    if (rc >= 0) {
        c->graph->nb_threads = 1;
        par->format = f->format;
        par->time_base = US;
        if (video) {
            par->width = f->width;
            par->height = f->height;
            par->color_space = f->colorspace;
            par->color_range = f->color_range;
            par->sample_aspect_ratio = f->sample_aspect_ratio;
            c->of.width = f->width;
            c->of.height = f->height;
            c->of.format = f->format;
            c->of.matrix = f->colorspace;
            c->of.range = f->color_range;
            c->of.sar = f->sample_aspect_ratio;
        } else {
            par->sample_rate = f->sample_rate;
            rc = av_channel_layout_copy(&par->ch_layout, &f->ch_layout);
        }
    }
    if (rc >= 0) {
        c->src = avfilter_graph_alloc_filter(c->graph, avfilter_get_by_name(video ? "buffer" : "abuffer"), "in");
        c->sink = avfilter_graph_alloc_filter(c->graph, avfilter_get_by_name(video ? "buffersink" : "abuffersink"), "out");
        rc = c->src == NULL || c->sink == NULL ? AVERROR(ENOMEM) : av_buffersrc_parameters_set(c->src, par);
    }
    if (rc >= 0) {
        rc = avfilter_init_str(c->src, NULL);
    }
    if (rc >= 0) {
        rc = avfilter_init_str(c->sink, NULL);
    }
    if (rc >= 0) {
        const allowed_files_t none = {0};
        rc = parse_graph(c->graph, text, &none, &in, &out);
    }
    if (rc >= 0) {
        int one_each = in != NULL && in->next == NULL && out != NULL && out->next == NULL;
        rc = one_each ? avfilter_link(c->src, 0, in->filter_ctx, (unsigned)in->pad_idx) : PION_FFMPEG_E_BAD_GRAPH;
    }
    if (rc >= 0) {
        rc = avfilter_link(out->filter_ctx, (unsigned)out->pad_idx, c->sink, 0);
    }
    if (rc >= 0) {
        rc = configure_graph(c->graph);
    }
    avfilter_inout_free(&in);
    avfilter_inout_free(&out);
    if (par != NULL) {
        av_channel_layout_uninit(&par->ch_layout);
    }
    av_free(par);
    av_free(text);
    return rc;
}

// Whether the graph of `c` was made for such pictures. Few filters take on others on the way.
static int chain_fits(const chain_t *c, const AVFrame *f) {
    return c->of.width == f->width && c->of.height == f->height && c->of.format == f->format && c->of.matrix == (int)f->colorspace &&
           c->of.range == (int)f->color_range && c->of.sar.num == f->sample_aspect_ratio.num &&
           c->of.sar.den == f->sample_aspect_ratio.den;
}

static int chain_close(chain_t *c, int64_t end_us) {
    if (c->closed) {
        return 0;
    }
    c->closed = 1;
    if (c->graph == NULL) {
        c->done = 1; // no frame ever came
        return 0;
    }
    return av_buffersrc_close(c->src, end_us, 0);
}

// The next frame of the chain into `f`: 1, 0 = needs input, or AVERROR_EOF once at the end and after.
static int chain_pull(chain_t *c, AVFrame *f) {
    if (c->done) {
        return AVERROR_EOF;
    }
    if (c->graph == NULL) {
        return 0;
    }
    int rc = av_buffersink_get_frame(c->sink, f);
    if (rc == AVERROR(EAGAIN)) {
        return 0;
    }
    if (rc == AVERROR_EOF) {
        c->done = 1;
    }
    return rc < 0 ? rc : 1;
}

// A time or length of the current part as it is in the output.
static int64_t sped(const job_t *j, int64_t us) {
    return av_rescale(us, 1000000, j->speed);
}

static int64_t part_end(const job_t *j) {
    return j->offset_us + sped(j, j->end_us - j->start_us);
}

static void moved(job_t *j, int64_t frames, AVRational tick) {
    int64_t us = av_rescale_q(frames, tick, US);
    if (us > j->position_us) {
        j->position_us = us;
    }
}

// Encodes what the video filters give, when FFmpeg is the encoder.
static int drain_video(job_t *j) {
    encoder_t *e = &j->w->video;
    while (!j->encode && j->video_index >= 0) {
        int rc = chain_pull(&j->video, j->out);
        if (rc <= 0) {
            return rc == AVERROR_EOF ? 0 : rc;
        }
        int64_t pts = av_rescale_q(j->out->pts, av_buffersink_get_time_base(j->video.sink), e->ctx->time_base);
        if (pts >= e->next_pts) {
            j->out->pts = pts;
            j->out->pict_type = AV_PICTURE_TYPE_NONE; // else the encoder repeats the source's choice
            e->next_pts = pts + 1;
            rc = encode(j->w, e, j->out);
            moved(j, e->next_pts, e->ctx->time_base);
        }
        av_frame_unref(j->out);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

static int drain_audio(job_t *j) {
    while (!j->preview && j->r->audio[0].index >= 0) {
        AVFrame *f = j->r->frame;
        int rc = chain_pull(&j->audio, f);
        if (rc <= 0) {
            return rc == AVERROR_EOF ? 0 : rc;
        }
        int put = av_audio_fifo_write(j->w->audio[0].fifo, (void **)f->extended_data, f->nb_samples);
        rc = put < 0 ? put : put < f->nb_samples ? AVERROR(ENOMEM) : 0;
        av_frame_unref(f);
        if (rc >= 0) {
            rc = drain_fifo(j->w, &j->w->audio[0], 0);
        }
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

// Whether swscale can turn YUV of this matrix into another: files may name any, and still be shown by a guess.
static int is_matrix(enum AVColorSpace c) {
    return c == AVCOL_SPC_BT709 || c == AVCOL_SPC_FCC || c == AVCOL_SPC_BT470BG || c == AVCOL_SPC_SMPTE170M ||
           c == AVCOL_SPC_SMPTE240M || c == AVCOL_SPC_BT2020_NCL;
}

static uint8_t to_byte(int v) {
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

// Turns 8-bit YUV from full into studio range, whatever its shape: for that swscale takes five times as long as for all the
// rest of an export. Other pictures stay as they are, for the filters.
static int to_studio(AVFrame *f) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f->format);
    if (f->color_range != AVCOL_RANGE_JPEG || d == NULL || !is_yuv(f->format) || d->comp[0].depth != 8 || (d->flags & AV_PIX_FMT_FLAG_ALPHA) ||
        d->nb_components != 3 || d->comp[0].step != 1) {
        return 0;
    }
    int rc = av_frame_make_writable(f);
    for (int plane = 0; rc >= 0 && plane < av_pix_fmt_count_planes(f->format); plane++) {
        const int bytes = av_image_get_linesize(f->format, f->width, plane);
        const int rows = plane == 0 ? f->height : AV_CEIL_RSHIFT(f->height, d->log2_chroma_h);
        // The middle of the colours stays the middle, see `keep_middle`.
        const int32_t by = (int32_t)lrint((plane == 0 ? 219 : 224) * 65536. / 255);
        const int32_t more = plane == 0 ? (16 << 16) + (1 << 15) : (128 << 16) - 128 * by + (1 << 15);
        for (int y = 0; y < rows; y++) {
            uint8_t *row = f->data[plane] + y * f->linesize[plane];
            for (int x = 0; x < bytes; x++) {
                row[x] = (uint8_t)((row[x] * by + more) >> 16);
            }
        }
    }
    if (rc >= 0) {
        f->color_range = AVCOL_RANGE_MPEG;
    }
    return rc < 0 ? rc : 0;
}

// Turns yuv420p in studio range into another matrix. swscale makes RGB of it and YUV of that, each by its slowest way:
// five times the work of all the rest of an export. But grey is grey in every matrix, so the new colours follow from the
// old ones alone, and the light changes by a sum of them. Nothing is rounded or cut off on the way.
static int to_matrix(AVFrame *f, enum AVColorSpace to) {
    if (f->format != AV_PIX_FMT_YUV420P || f->color_range != AVCOL_RANGE_MPEG || f->colorspace == to || !is_matrix(f->colorspace) ||
        (f->width | f->height) % 2 != 0) {
        return 0;
    }
    const AVLumaCoefficients *from = av_csp_luma_coeffs_from_avcsp(f->colorspace);
    const AVLumaCoefficients *into = av_csp_luma_coeffs_from_avcsp(to);
    if (from == NULL || into == NULL) {
        return 0;
    }
    const double kr = av_q2d(from->cr), kg = av_q2d(from->cg), kb = av_q2d(from->cb);
    const double nr = av_q2d(into->cr), ng = av_q2d(into->cg), nb = av_q2d(into->cb);
    // Red, green and blue without the light, for one of each colour; then the light in the new matrix.
    const double red_v = 2 * (1 - kr), blue_u = 2 * (1 - kb), green_u = -kb * blue_u / kg, green_v = -kr * red_v / kg;
    const double light_u = ng * green_u + nb * blue_u, light_v = nr * red_v + ng * green_v;
    const double one = 1 << 14;
    const int yu = (int)lrint(light_u * one * 219 / 224), yv = (int)lrint(light_v * one * 219 / 224);
    const int uu = (int)lrint((blue_u - light_u) / (2 * (1 - nb)) * one), uv = (int)lrint(-light_v / (2 * (1 - nb)) * one);
    const int vu = (int)lrint(-light_u / (2 * (1 - nr)) * one), vv = (int)lrint((red_v - light_v) / (2 * (1 - nr)) * one);
    if (yu == 0 && yv == 0) { // BT.601 has two names
        f->colorspace = to;
        return 0;
    }
    const int w = f->width, h = f->height, cw = w / 2, ch = h / 2; // an output has no odd sizes
    int32_t *more = av_malloc_array((size_t)cw + 1, sizeof(*more)); // light, in 1 << 16
    int rc = more == NULL ? AVERROR(ENOMEM) : av_frame_make_writable(f);
    for (int y = 0; rc >= 0 && y < h; y++) {
        // The colours of four pixels lie between their two rows, at the left one of each two.
        const int near = y / 2, far = y % 2 == 0 ? FFMAX(near - 1, 0) : FFMIN(near + 1, ch - 1);
        const uint8_t *u0 = f->data[1] + near * f->linesize[1], *u1 = f->data[1] + far * f->linesize[1];
        const uint8_t *v0 = f->data[2] + near * f->linesize[2], *v1 = f->data[2] + far * f->linesize[2];
        for (int x = 0; x < cw; x++) {
            more[x] = yu * (3 * u0[x] + u1[x] - 512) + yv * (3 * v0[x] + v1[x] - 512);
        }
        more[cw] = more[cw - 1];
        uint8_t *out = f->data[0] + y * f->linesize[0];
        for (int x = 0; x < cw; x++) {
            out[2 * x] = to_byte(out[2 * x] + ((more[x] + (1 << 15)) >> 16));
            out[2 * x + 1] = to_byte(out[2 * x + 1] + ((more[x] + more[x + 1] + (1 << 16)) >> 17));
        }
    }
    for (int y = 0; rc >= 0 && y < ch; y++) {
        uint8_t *pu = f->data[1] + y * f->linesize[1], *pv = f->data[2] + y * f->linesize[2];
        for (int x = 0; x < cw; x++) {
            const int u = pu[x] - 128, v = pv[x] - 128;
            pu[x] = to_byte(128 + ((uu * u + uv * v + (1 << 13)) >> 14));
            pv[x] = to_byte(128 + ((vu * u + vv * v + (1 << 13)) >> 14));
        }
    }
    av_free(more);
    if (rc >= 0) {
        f->colorspace = to;
    }
    return rc < 0 ? rc : 0;
}

// Gives a picture of the part, with its time in the output, to the filters that see all of it.
static int feed_video(job_t *j, AVFrame *f) {
    f->time_base = US;
    int rc = j->preview ? 0 : to_matrix(f, j->bt709 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M);
    if (rc >= 0 && j->video.graph == NULL) {
        // Whatever the filters do, what comes out is what the output says it is. A preview says it of each picture:
        // there the matrix of the file stays, so that colours change in the one in which an export changes them.
        int bt709 = j->bt709;
        if (j->preview && is_yuv(f->format) &&
            (f->colorspace == AVCOL_SPC_BT709 || f->colorspace == AVCOL_SPC_SMPTE170M || f->colorspace == AVCOL_SPC_BT470BG)) {
            bt709 = f->colorspace == AVCOL_SPC_BT709;
        }
        // Without these flags a change of the matrix makes everything darker by a step or two.
#define EXACTLY ":out_range=tv:flags=bicubic+accurate_rnd+full_chroma_int+full_chroma_inp,format=yuv420p"
        rc = chain_open(&j->video, f, 1, "", bt709 ? "scale=out_color_matrix=bt709" EXACTLY : "scale=out_color_matrix=smpte170m" EXACTLY);
#undef EXACTLY
    }
    if (rc >= 0) {
        rc = av_buffersrc_add_frame_flags(j->video.src, f, AV_BUFFERSRC_FLAG_PUSH);
    }
    return rc < 0 ? rc : drain_video(j);
}

// Gives a picture without colours the middle of both, so that it goes the way of all others: swscale takes grey for full
// range, whatever it is told. Those it knows no like of stay as they are.
static int add_colours(AVFrame *f) {
    const enum AVPixelFormat like = f->format == AV_PIX_FMT_GRAY8    ? AV_PIX_FMT_YUV420P
                                    : f->format == AV_PIX_FMT_GRAY10 ? AV_PIX_FMT_YUV420P10
                                    : f->format == AV_PIX_FMT_GRAY12 ? AV_PIX_FMT_YUV420P12
                                                                     : AV_PIX_FMT_NONE;
    if (like == AV_PIX_FMT_NONE || f->buf[1] != NULL) {
        return 0;
    }
    const int deep = av_pix_fmt_desc_get(like)->comp[0].depth;
    const size_t line = FFALIGN((size_t)AV_CEIL_RSHIFT(f->width, 1) * (deep > 8 ? 2 : 1), 64);
    const size_t plane = line * (size_t)AV_CEIL_RSHIFT(f->height, 1);
    f->buf[1] = av_buffer_alloc(2 * plane + 64); // swscale may read a little further
    if (f->buf[1] == NULL) {
        return AVERROR(ENOMEM);
    }
    uint8_t *to = f->buf[1]->data;
    if (deep == 8) {
        memset(to, 128, 2 * plane + 64);
    } else {
        for (size_t i = 0; i < plane + 32; i++) {
            ((uint16_t *)to)[i] = (uint16_t)(1 << (deep - 1));
        }
    }
    f->data[1] = to;
    f->data[2] = to + plane;
    f->linesize[1] = f->linesize[2] = (int)line;
    f->format = like;
    return 0;
}

// Gives a picture of the part to the filters, with its time in the caller's microseconds.
static int show_video(job_t *j, AVFrame *f, int64_t pts, int64_t dur) {
    if (!size_ok(f->width, f->height)) {
        return PION_FFMPEG_E_LIMIT;
    }
    const enum AVCodecID codec = j->r->fmt->streams[j->video_index]->codecpar->codec_id;
    int full = f->color_range == AVCOL_RANGE_JPEG;
    f->format = plain_format(f->format, &full);
    if (!is_yuv(f->format) && f->color_range == AVCOL_RANGE_UNSPECIFIED) {
        full = codec != AV_CODEC_ID_H264 && codec != AV_CODEC_ID_HEVC; // grey that says nothing, by the custom of its format
    }
    int rc = add_colours(f);
    if (rc < 0) {
        return rc;
    }
    if (is_yuv(f->format)) {
        // Decoders give what the packets say. Where that is nothing, the container may name one.
        enum AVColorSpace of_file = j->r->fmt->streams[j->video_index]->codecpar->color_space;
        enum AVColorSpace named = is_matrix(f->colorspace) ? f->colorspace : is_matrix(of_file) ? of_file : AVCOL_SPC_UNSPECIFIED;
        f->colorspace = matrix_or_default(named, f->height);
        f->color_range = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    } else {
        f->colorspace = AVCOL_SPC_RGB;
        f->color_range = AVCOL_RANGE_JPEG;
    }
    rc = to_studio(f);
    if (rc < 0) {
        return rc;
    }
    f->pts = j->offset_us + sped(j, pts - j->start_us);
    f->duration = sped(j, dur);
    f->time_base = US;
    chain_t *c = &j->part_video;
    if (c->text[0] == 0) {
        return feed_video(j, f);
    }
    if (c->graph != NULL && !chain_fits(c, f)) {
        chain_reset(c); // it keeps no picture back: each one came out before the next went in
    }
    rc = c->graph == NULL ? chain_open(c, f, 1, "", "") : 0;
    if (rc >= 0) {
        rc = av_buffersrc_add_frame_flags(c->src, f, AV_BUFFERSRC_FLAG_PUSH);
    }
    while (rc >= 0) {
        rc = chain_pull(c, f);
        if (rc <= 0) {
            break;
        }
        f->pts = av_rescale_q(f->pts, av_buffersink_get_time_base(c->sink), US);
        rc = feed_video(j, f);
        av_frame_unref(f);
    }
    return rc;
}

// The picture that `push_video` keeps becomes the first of the part, if there is one.
static int show_before(job_t *j) {
    if (j->before->buf[0] == NULL) {
        return 0;
    }
    int rc = show_video(j, j->before, j->start_us, 1);
    av_frame_unref(j->before);
    return rc;
}

static int show_late(job_t *j) {
    if (j->late->buf[0] == NULL) {
        return 0;
    }
    int rc = show_video(j, j->late, j->late_pts, j->late_dur);
    av_frame_unref(j->late);
    return rc;
}

// Leaves a picture out when the next one is late too: the filters take most of the time.
static int offer_video(job_t *j, AVFrame *f, int64_t pts, int64_t dur) {
    int64_t at = j->offset_us + sped(j, pts - j->start_us);
    if (at <= j->late_us) {
        if (j->late->buf[0] != NULL) {
            j->left_us = at;
            av_frame_unref(j->late);
        }
        av_frame_move_ref(j->late, f);
        j->late_pts = pts;
        j->late_dur = dur;
        return 0;
    }
    int rc = show_late(j);
    return rc < 0 ? rc : show_video(j, f, pts, dur);
}

// Takes on a decoded picture, in the order they are shown. Those outside the part are dropped, but for the one
// on screen at its start: the last that begins by then, or where the pictures of a file begin later than its sound,
// the first of all. Which one that is shows only once the next one comes, or none: a file need not say how long a
// picture stays, and what it says can be wrong.
static int push_video(job_t *j, AVFrame *f, int64_t pts, int64_t dur) {
    forget_light(f);
    if (j->video.closed) {
        return 0;
    }
    if (j->near_ok) {
        j->near_ok = 0;
        j->begun = 1;
        j->video_over = 1;
        return show_video(j, f, j->start_us, 1);
    }
    if (pts < j->start_us || !j->begun) {
        j->begun = 1;
        av_frame_unref(j->before);
        av_frame_move_ref(j->before, f);
        return 0;
    }
    if (pts == j->start_us) {
        av_frame_unref(j->before);
    }
    int rc = show_before(j);
    return rc < 0 || pts >= j->end_us ? rc : offer_video(j, f, pts, dur);
}

// Leaves `n` samples of `f` from `skip` on.
static void cut_samples(AVFrame *f, int skip, int n) {
    int planar = av_sample_fmt_is_planar(f->format);
    int step = av_get_bytes_per_sample(f->format) * (planar ? 1 : f->ch_layout.nb_channels);
    int planes = planar ? f->ch_layout.nb_channels : 1;
    for (int i = 0; i < planes; i++) {
        f->extended_data[i] += skip * step;
        if (i < AV_NUM_DATA_POINTERS && f->extended_data != f->data) {
            f->data[i] = f->extended_data[i];
        }
    }
    f->nb_samples = n;
}

// Gives sound to the filters; its time is one of the output, in microseconds.
static int feed_audio(job_t *j, AVFrame *f) {
    f->time_base = US;
    int rc = 0;
    if (j->audio.graph == NULL) {
        const AVCodecContext *c = j->w->audio[0].ctx;
        char layout[128];
        char end[256];
        if (j->preview) {
            snprintf(end, sizeof(end), "aformat=sample_fmts=fltp:sample_rates=%d:channel_layouts=%s", PION_FFMPEG_JOB_SOUND_RATE,
                     f->ch_layout.nb_channels == 1 ? "mono" : "stereo");
        } else {
            av_channel_layout_describe(&c->ch_layout, layout, sizeof(layout));
            snprintf(end, sizeof(end), "aformat=sample_fmts=%s:sample_rates=%d:channel_layouts=%s",
                     av_get_sample_fmt_name(c->sample_fmt), c->sample_rate, layout);
        }
        rc = chain_open(&j->audio, f, 0, "", end);
    }
    if (rc >= 0) {
        rc = av_buffersrc_add_frame_flags(j->audio.src, f, AV_BUFFERSRC_FLAG_PUSH);
    }
    return rc < 0 ? rc : drain_audio(j);
}

// Moves on what the part's own filters give, no more of it than the part is long.
static int drain_part_audio(job_t *j) {
    while (j->part_audio.graph != NULL) {
        AVFrame *f = j->r->frame;
        int rc = chain_pull(&j->part_audio, f);
        if (rc <= 0) {
            return rc == AVERROR_EOF ? 0 : rc;
        }
        f->pts = j->offset_us + av_rescale_q(f->pts, av_buffersink_get_time_base(j->part_audio.sink), US);
        int64_t room = av_rescale(part_end(j) - f->pts, f->sample_rate, 1000000);
        if (room > 0) {
            cut_samples(f, 0, room < f->nb_samples ? (int)room : f->nb_samples);
            rc = feed_audio(j, f);
        }
        av_frame_unref(f);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

static int same_sound(const AVFrame *a, const AVFrame *b) {
    return a->format == b->format && a->sample_rate == b->sample_rate && av_channel_layout_compare(&a->ch_layout, &b->ch_layout) == 0;
}

// Makes `*to` an empty frame of the kind that `f` is.
static int note_sound(AVFrame **to, const AVFrame *f) {
    if (*to == NULL && (*to = av_frame_alloc()) == NULL) {
        return AVERROR(ENOMEM);
    }
    av_frame_unref(*to);
    (*to)->format = f->format;
    (*to)->sample_rate = f->sample_rate;
    return av_channel_layout_copy(&(*to)->ch_layout, &f->ch_layout);
}

// Broadcasts and joined recordings change the rate or the channels of their sound on the way, which the filters do
// not take: it goes on as the first of it was. `*pts` and `*dur` become those of what `f` then holds.
static int like_first(job_t *j, AVFrame *f, int64_t *pts, int64_t *dur) {
    if (j->first_sound == NULL) {
        return note_sound(&j->first_sound, f);
    }
    if (same_sound(f, j->first_sound)) {
        swr_free(&j->to_first);
        return 0;
    }
    int rc = 0;
    if (j->to_first == NULL || !same_sound(f, j->other_sound)) {
        AVFrame *to = j->first_sound;
        rc = note_sound(&j->other_sound, f);
        if (rc >= 0) {
            rc = new_swr(&j->to_first, &to->ch_layout, to->format, to->sample_rate, &f->ch_layout, f->format, f->sample_rate);
        }
        if (rc < 0) {
            swr_free(&j->to_first);
            return rc;
        }
    }
    AVFrame *out = NULL;
    rc = note_sound(&out, j->first_sound);
    if (rc >= 0) {
        *pts -= swr_get_delay(j->to_first, 1000000); // what it kept of the frames before comes first
        rc = swr_convert_frame(j->to_first, out, f);
    }
    if (rc >= 0) {
        *dur = av_rescale(out->nb_samples, 1000000, out->sample_rate);
        av_frame_unref(f);
        av_frame_move_ref(f, out);
    }
    av_frame_free(&out);
    return rc;
}

static int push_audio(job_t *j, AVFrame *f, int64_t pts, int64_t dur) {
    if (pts >= j->sound_end_us || pts + dur <= j->start_us || j->audio.closed) {
        return 0;
    }
    if (f->ch_layout.nb_channels <= 0 || f->ch_layout.nb_channels > PION_FFMPEG_MAX_CHANNELS || f->sample_rate <= 0) {
        return PION_FFMPEG_E_LIMIT;
    }
    if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        av_channel_layout_default(&f->ch_layout, f->ch_layout.nb_channels);
    }
    int rc = like_first(j, f, &pts, &dur);
    if (rc < 0) {
        return rc;
    }
    // Cut to the sample, so that parts join without an overlap.
    int64_t skip = pts < j->start_us ? av_rescale(j->start_us - pts, f->sample_rate, 1000000) : 0;
    int64_t stop = pts + dur > j->sound_end_us ? av_rescale(j->sound_end_us - pts, f->sample_rate, 1000000) : f->nb_samples;
    if (stop <= skip) {
        return 0;
    }
    if (skip > 0 || stop < f->nb_samples) {
        cut_samples(f, (int)skip, (int)(stop - skip));
    }
    f->pts = pts < j->start_us ? 0 : pts - j->start_us;
    if (j->speed == 1000000 && j->part_audio.text[0] == 0) {
        f->pts += j->offset_us;
        return feed_audio(j, f);
    }
    f->time_base = US;
    if (j->part_audio.graph == NULL) {
        char tempo[96] = "";
        char end[64];
        int n = 0;
        double speed = (double)j->speed / 1000000;
        if (j->speed != 1000000 && j->keep_pitch) {
            for (; speed < 0.5; speed *= 2) { // the least that one filter does
                n += snprintf(tempo + n, sizeof(tempo) - (size_t)n, "atempo=0.5,");
            }
            snprintf(tempo + n, sizeof(tempo) - (size_t)n, "atempo=%.6f", speed);
        } else if (j->speed != 1000000) {
            int64_t rate = av_rescale(f->sample_rate, j->speed, 1000000);
            snprintf(tempo, sizeof(tempo), "asetrate=%" PRId64 ",aresample=%d", rate > 0 ? rate : 1, f->sample_rate);
        }
        // As it came, so that the parts of the sound are all alike for the filters that follow.
        snprintf(end, sizeof(end), "aformat=sample_fmts=%s", av_get_sample_fmt_name(f->format));
        rc = chain_open(&j->part_audio, f, 0, tempo, end);
    }
    if (rc >= 0) {
        rc = av_buffersrc_add_frame_flags(j->part_audio.src, f, AV_BUFFERSRC_FLAG_PUSH);
    }
    return rc < 0 ? rc : drain_part_audio(j);
}

// Whether a decoder says by `rc` that a packet is damaged. Decoders have many words for it; what else they fail for
// is no memory.
static int damaged(int rc) {
    return rc < 0 && rc != AVERROR(EAGAIN) && rc != AVERROR_EOF && rc != AVERROR(ENOMEM);
}

// Whether the decoder of the pictures was refused memory just now for one so large that it is taken for damaged: one
// packet may say so among good ones. Then it costs that picture alone, unless all are like that (see job_step).
static int too_large(job_t *j, const decoder_t *d, int ran_out_before) {
    if (d != &j->r->video || ran_out_before || !g_ran_out || (int64_t)d->ctx->coded_width * d->ctx->coded_height <= MOST_PIXELS) {
        return 0;
    }
    g_ran_out = 0;
    j->too_large = 1;
    return 1;
}

// Every frame `d` has ready goes to the filters. A damaged packet costs its own picture or sound, not the whole job.
static int take_frames(job_t *j, decoder_t *d) {
    reader_t *r = j->r;
    while (d->index >= 0 && !d->done) {
        int before = g_ran_out;
        int rc = avcodec_receive_frame(d->ctx, r->frame);
        int lost = too_large(j, d, before);
        if (rc == AVERROR(EAGAIN)) {
            return 0;
        }
        if (rc == AVERROR_EOF) {
            d->done = 1;
            return 0;
        }
        if (damaged(rc) || (rc < 0 && lost)) {
            continue; // the packet is used up; at the end of the input FFmpeg bounds how often this comes
        }
        if (rc < 0) {
            return rc;
        }
        int64_t pts = 0;
        int64_t dur = 0;
        frame_times(r, d, &pts, &dur);
        j->usual |= d == &r->video && (int64_t)r->frame->width * r->frame->height <= MOST_PIXELS;
        rc = d == &r->audio[0] ? push_audio(j, r->frame, pts, dur) : push_video(j, r->frame, pts, dur);
        av_frame_unref(r->frame);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

static int send(job_t *j, decoder_t *d, const AVPacket *pkt) {
    if (pkt != NULL && pkt->size <= 0) {
        return 0; // a decoder would take it for the end of the input
    }
    int before = g_ran_out;
    int rc = avcodec_send_packet(d->ctx, pkt);
    int lost = too_large(j, d, before);
    return rc < 0 && rc != AVERROR_EOF && !damaged(rc) && !lost ? rc : take_frames(j, d);
}

// Puts the demuxer at the current part.
static int enter_part(job_t *j) {
    reader_t *r = j->r;
    const int64_t *p = j->parts + (size_t)j->part * PION_FFMPEG_PART_CELLS;
    j->start_us = p[0];
    j->end_us = p[1];
    j->speed = p[2];
    j->keep_pitch = p[3] != 0;
    // atempo gives less than the part is long, by half a window of 43 ms. Without more to go on, the sound of
    // what follows would come too early; drain_part_audio cuts it to the length of the part.
    j->sound_end_us = j->end_us + (j->speed == 1000000 ? 0 : j->speed > 1000000 ? j->speed / 10 : 100000);
    if (j->part_video.text != j->part_texts[p[4]]) { // else its graph goes on
        chain_reset(&j->part_video);
        j->part_video.text = j->part_texts[p[4]];
    }
    j->part_audio.text = j->part_texts[p[5]];
    j->begun = 0;
    j->undated = 0;
    j->video_over = j->video_index < 0;
    j->audio_over = r->audio[0].index < 0;
    r->video.next_us = j->start_us;
    r->audio[0].next_us = j->start_us;
    swr_free(&j->to_first); // it may hold a rest of what was before
    if (!j->moved_on && j->start_us == 0) {
        return 0;
    }
    j->moved_on = 1;
    // go_to looks for a keyframe of the stream that reader_start selected.
    int own = r->video.index;
    r->video.index = j->video_index;
    int rc = go_to(r, j->start_us + r->start_us);
    r->video.index = own;
    return rc;
}

// The last frames of the decoders, when a part has ended.
static int end_part(job_t *j) {
    decoder_t *all[2] = {&j->r->video, &j->r->audio[0]};
    int rc = 0;
    for (int i = 0; i < 2 && rc >= 0; i++) {
        if (all[i]->index >= 0) {
            rc = send(j, all[i], NULL);
            avcodec_flush_buffers(all[i]->ctx);
            all[i]->done = 0;
        }
    }
    if (rc >= 0 && !j->decode) {
        rc = show_before(j);
    }
    if (rc >= 0) {
        rc = show_late(j);
    }
    if (rc >= 0 && j->part_audio.graph != NULL) {
        rc = chain_close(&j->part_audio, j->sound_end_us - j->start_us);
        if (rc >= 0) {
            rc = drain_part_audio(j);
        }
        chain_reset(&j->part_audio);
    }
    return rc;
}

static int job_step(job_t *j, int64_t *info) {
    reader_t *r = j->r;
    int rc = AVERROR_EOF;
    av_packet_unref(r->pkt); // the one the caller's decoder had
    if (j->over) {
        return PION_FFMPEG_JOB_DONE;
    }
    if (j->ended) { // the caller's decoder gave the rest of the last part
        j->ended = 0;
        rc = show_before(j);
        j->offset_us = part_end(j);
        j->part++;
        rc = rc < 0 ? rc : enter_part(j);
        return rc < 0 ? rc : PION_FFMPEG_JOB_MORE;
    }
    j->moved_on = 1;
    if (!j->video_over || !j->audio_over) {
        rc = av_read_frame(r->fmt, r->pkt);
    }
    if (rc == AVERROR_EOF) {
        rc = end_part(j);
        if (rc >= 0 && j->too_large && !j->usual && j->part + 1 >= j->n_parts) {
            return PION_FFMPEG_E_NOMEM; // the file is what is large
        }
        if (rc >= 0 && j->part + 1 < j->n_parts) {
            j->ended = 1;
            return PION_FFMPEG_JOB_PART;
        }
        int64_t len = part_end(j);
        if (rc >= 0 && !j->decode) {
            rc = chain_close(&j->video, len);
        }
        if (rc >= 0 && !j->decode) {
            rc = drain_video(j);
        }
        if (rc >= 0) {
            rc = chain_close(&j->audio, len);
        }
        if (rc >= 0) {
            rc = drain_audio(j);
        }
        j->over = 1;
        return rc < 0 ? rc : PION_FFMPEG_JOB_DONE;
    }
    if (rc < 0) {
        return rc;
    }
    AVPacket *p = r->pkt;
    AVRational tb = r->fmt->streams[p->stream_index]->time_base;
    int64_t ts = p->dts != AV_NOPTS_VALUE ? p->dts : p->pts; // no picture is shown before it is decoded
    int64_t end_us = p->stream_index == r->audio[0].index ? j->sound_end_us : j->end_us;
    int past = ts != AV_NOPTS_VALUE && near_us(ts, tb) - r->start_us >= end_us;
    if (p->stream_index == j->video_index && !j->video_over) {
        if (past && p->dts == AV_NOPTS_VALUE && j->undated < MOST_AHEAD) {
            j->undated++; // as the first in Matroska after a seek: pictures of the part may follow
            past = 0;
        }
        j->video_over = past && j->begun; // else its first picture is still to come, however late
        if (j->video_over) {
            return PION_FFMPEG_JOB_MORE;
        }
        if (j->decode) {
            int64_t pts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
            int64_t dur = near_us(p->duration, tb);
            pts = pts == AV_NOPTS_VALUE ? r->video.next_us : clamp_us(near_us(pts, tb) - r->start_us);
            r->video.next_us = clamp_us(pts + dur);
            info[0] = (int64_t)(uintptr_t)p->data;
            info[1] = p->size;
            info[2] = pts;
            info[3] = dur;
            info[4] = (p->flags & AV_PKT_FLAG_KEY) != 0;
            info[5] = info[4] != 0 && is_clean_break(r->fmt->streams[p->stream_index]->codecpar, p);
            j->begun |= info[4] != 0 && p->size > 0;
            return p->size > 0 ? PION_FFMPEG_JOB_PACKET : PION_FFMPEG_JOB_MORE;
        }
        if (j->skip && (p->flags & AV_PKT_FLAG_KEY) == 0) {
            return PION_FFMPEG_JOB_MORE;
        }
        if (j->skip) {
            j->skip = 0;
            avcodec_flush_buffers(r->video.ctx);
        }
        rc = send(j, &r->video, p);
    } else if (p->stream_index == r->audio[0].index && !j->audio_over) {
        j->audio_over = past;
        rc = past ? 0 : send(j, &r->audio[0], p);
    }
    return rc < 0 ? rc : PION_FFMPEG_JOB_MORE;
}

// What the output says its primaries are: those of the input, which no filter here changes, except that HDR
// comes out as BT.709. That is also what a file that says nothing gets: it is what players show such a one as.
static enum AVColorPrimaries primaries_of(const AVCodecParameters *in) {
    int hdr = in->color_trc == AVCOL_TRC_SMPTE2084 || in->color_trc == AVCOL_TRC_ARIB_STD_B67;
    int known = in->color_primaries != AVCOL_PRI_UNSPECIFIED && in->color_primaries != AVCOL_PRI_RESERVED0 &&
                in->color_primaries != AVCOL_PRI_RESERVED;
    return known && !hdr ? in->color_primaries : AVCOL_PRI_BT709;
}

// The output with a video stream that the caller encodes.
static int32_t start_outside(writer_t *w, const char *url, const int64_t *cfg, const AVCodecParameters *in) {
    w->pkt = av_packet_alloc();
    if (w->pkt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = avformat_alloc_output_context2(&w->fmt, NULL, "mp4", url);
    if (rc < 0) {
        return status_of(rc);
    }
    AVStream *st = avformat_new_stream(w->fmt, NULL);
    if (st == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    AVCodecParameters *par = st->codecpar;
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id = AV_CODEC_ID_H264;
    par->width = (int)cfg[PION_FFMPEG_WCFG_WIDTH];
    par->height = (int)cfg[PION_FFMPEG_WCFG_HEIGHT];
    par->format = AV_PIX_FMT_YUV420P;
    par->sample_aspect_ratio = (AVRational){1, 1};
    par->color_space = matrix_or_default(AVCOL_SPC_UNSPECIFIED, par->height);
    par->color_range = AVCOL_RANGE_MPEG;
    par->color_primaries = primaries_of(in);
    par->color_trc = AVCOL_TRC_BT709; // the same curve as that of SMPTE 170M
    st->avg_frame_rate = (AVRational){(int)cfg[PION_FFMPEG_WCFG_FPS_NUM], (int)cfg[PION_FFMPEG_WCFG_FPS_DEN]};
    st->time_base = av_inv_q(st->avg_frame_rate);
    int32_t status = 0;
    if (cfg[PION_FFMPEG_WCFG_TRACKS] != 0) {
        w->n_audio = 1;
        status = open_audio(w, &w->audio[0], cfg + PION_FFMPEG_WCFG_CELLS, (int)cfg[PION_FFMPEG_WCFG_THREADS], "aac", "");
    }
    if (status != 0) {
        return status;
    }
    rc = avio_open(&w->fmt->pb, url, AVIO_FLAG_WRITE);
    if (rc >= 0) {
        rc = avformat_write_header(w->fmt, NULL);
    }
    return rc < 0 ? status_of(rc) : 0;
}

static int32_t job_start(job_t *j, const int64_t *cfg) {
    const char *const *text = j->texts;
    j->decode = cfg[PION_FFMPEG_JCFG_DECODE] != 0;
    j->encode = cfg[PION_FFMPEG_JCFG_ENCODE] != 0;
    j->preview = text[1][0] == 0;
    j->video_index = -1;
    j->video.text = text[2];
    j->audio.text = text[3];
    j->in = av_frame_alloc();
    j->before = av_frame_alloc();
    j->late = av_frame_alloc();
    j->late_us = INT64_MIN;
    j->out = av_frame_alloc();
    j->sound = av_frame_alloc();
    j->r = calloc(1, sizeof(*j->r));
    j->w = calloc(1, sizeof(*j->w));
    char *in_url = file_url(text[0]);
    char *out_url = file_url(text[1]);
    int32_t st = j->in == NULL || j->before == NULL || j->late == NULL || j->out == NULL || j->sound == NULL ||
                         j->r == NULL || j->w == NULL || in_url == NULL || out_url == NULL
                     ? PION_FFMPEG_E_NOMEM
                     : 0;
    int want_video = cfg[PION_FFMPEG_JCFG_VIDEO] != 0;
    int want_audio = cfg[PION_FFMPEG_JCFG_AUDIO] != 0;
    if (st == 0) {
        int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {0};
        rcfg[PION_FFMPEG_RCFG_VIDEO] = want_video && !j->decode;
        rcfg[PION_FFMPEG_RCFG_AUDIO] = want_audio;
        rcfg[PION_FFMPEG_RCFG_THREADS] = cfg[PION_FFMPEG_JCFG_THREADS];
        st = reader_start(j->r, in_url, rcfg);
        if (st == PION_FFMPEG_E_NO_STREAM && want_video && j->decode) {
            st = 0; // there is no sound; the video is looked for below
        }
    }
    if (st == 0 && want_video) {
        j->video_index = j->r->video.index;
        if (j->decode) {
            int index = av_find_best_stream(j->r->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
            if (index < 0 || (j->r->fmt->streams[index]->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
                st = PION_FFMPEG_E_NO_STREAM;
            } else {
                j->video_index = index;
                j->r->fmt->streams[index]->discard = AVDISCARD_DEFAULT;
            }
        }
    }
    int has_audio = st == 0 && j->r->audio[0].index >= 0;
    if (st == 0) {
        int64_t wcfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0};
        if (j->video_index >= 0) {
            wcfg[PION_FFMPEG_WCFG_VIDEO] = 1;
            wcfg[PION_FFMPEG_WCFG_WIDTH] = cfg[PION_FFMPEG_JCFG_WIDTH];
            wcfg[PION_FFMPEG_WCFG_HEIGHT] = cfg[PION_FFMPEG_JCFG_HEIGHT];
            wcfg[PION_FFMPEG_WCFG_FPS_NUM] = cfg[PION_FFMPEG_JCFG_FPS_NUM];
            wcfg[PION_FFMPEG_WCFG_FPS_DEN] = cfg[PION_FFMPEG_JCFG_FPS_DEN];
            wcfg[PION_FFMPEG_WCFG_VBITRATE] = cfg[PION_FFMPEG_JCFG_VBITRATE];
        }
        if (has_audio) {
            const AVCodecContext *a = j->r->audio[0].ctx;
            int64_t *track = wcfg + PION_FFMPEG_WCFG_CELLS;
            wcfg[PION_FFMPEG_WCFG_TRACKS] = 1;
            track[PION_FFMPEG_ACFG_RATE] = a->sample_rate;
            track[PION_FFMPEG_ACFG_CHANNELS] = a->ch_layout.nb_channels > 2 ? 2 : a->ch_layout.nb_channels;
            track[PION_FFMPEG_ACFG_BITRATE] = cfg[PION_FFMPEG_JCFG_ABITRATE];
        }
        wcfg[PION_FFMPEG_WCFG_THREADS] = cfg[PION_FFMPEG_JCFG_THREADS];
        st = check_writer_cfg(wcfg);
        if (st == 0 && j->video_index >= 0 && ((wcfg[PION_FFMPEG_WCFG_WIDTH] | wcfg[PION_FFMPEG_WCFG_HEIGHT]) & 1) != 0) {
            st = PION_FFMPEG_E_BAD_ARG; // the pictures are yuv420p
        }
        if (st == 0 && j->video_index >= 0) {
            j->fps = (AVRational){(int)wcfg[PION_FFMPEG_WCFG_FPS_NUM], (int)wcfg[PION_FFMPEG_WCFG_FPS_DEN]};
            j->bt709 = matrix_or_default(AVCOL_SPC_UNSPECIFIED, (int)wcfg[PION_FFMPEG_WCFG_HEIGHT]) == AVCOL_SPC_BT709;
        }
        if (st == 0 && j->preview) {
            st = j->encode ? 0 : PION_FFMPEG_E_BAD_ARG;
        } else if (st == 0 && j->encode && j->video_index >= 0) {
            st = start_outside(j->w, out_url, wcfg, j->r->fmt->streams[j->video_index]->codecpar);
            j->out_video = st == 0 ? j->w->fmt->streams[0] : NULL;
        } else if (st == 0) {
            static const int64_t none[PION_FFMPEG_MCFG_CELLS] = {0};
            const about_t plain = {.cells = none};
            st = writer_start(j->w, out_url, "mp4\0\0mpeg4\0yuv420p\0\0aac\0", wcfg, &plain);
        }
    }
    if (st == 0) {
        j->video.done = j->video_index < 0;
        int rc = enter_part(j);
        st = rc < 0 ? status_of(rc) : 0;
    }
    av_free(in_url);
    av_free(out_url);
    return st;
}

// Takes on copies of the strings in `texts`, each ended by a NUL, and of the parts, which name those after the
// first `own`. Nothing changes when that fails.
static int32_t set_work(job_t *j, const char *texts, int64_t len, int own, const int64_t *parts, int32_t n) {
    if (texts == NULL || len <= 0 || len > INT32_MAX / 32 || texts[len - 1] != 0 || parts == NULL || n <= 0 ||
        n > PION_FFMPEG_JOB_MAX_PARTS) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    int64_t n_texts = 0;
    for (int64_t i = 0; i < len; i++) {
        n_texts += texts[i] == 0;
    }
    for (int i = 0; i < n; i++) {
        const int64_t *p = parts + (size_t)i * PION_FFMPEG_PART_CELLS;
        if (p[0] < 0 || p[1] <= p[0] || p[1] > INT64_MAX / 64 / n || p[2] < PION_FFMPEG_JOB_MIN_SPEED ||
            p[2] > PION_FFMPEG_JOB_MAX_SPEED || p[4] < 0 || p[4] >= n_texts - own || p[5] < 0 || p[5] >= n_texts - own) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    size_t size = (size_t)n * PION_FFMPEG_PART_CELLS * sizeof(*parts);
    int64_t *cells = malloc(size);
    const char **table = malloc((size_t)n_texts * sizeof(*table) + (size_t)len); // and the strings after it
    if (cells == NULL || table == NULL) {
        free(cells);
        free(table);
        return PION_FFMPEG_E_NOMEM;
    }
    memcpy(cells, parts, size);
    char *copy = (char *)(table + n_texts);
    memcpy(copy, texts, (size_t)len);
    for (int64_t i = 0; i < n_texts; i++) {
        table[i] = copy;
        copy += strlen(copy) + 1;
    }
    chain_reset(&j->part_video);
    j->part_video.text = NULL;
    free(j->parts);
    free(j->texts);
    j->parts = cells;
    j->n_parts = n;
    j->texts = table;
    j->part_texts = table + own;
    return 0;
}

int64_t pion_ffmpeg_web_job_open(const char *texts, int64_t texts_len, const int64_t *parts, int32_t n_parts,
                                 const int64_t *cfg) {
    if (cfg == NULL || cfg[PION_FFMPEG_JCFG_THREADS] < 0 ||
        cfg[PION_FFMPEG_JCFG_THREADS] > 1024) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    default_log_level();
    job_t *j = calloc(1, sizeof(*j));
    if (j == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int32_t st = set_work(j, texts, texts_len, 4, parts, n_parts);
    if (st == 0 && j->texts[0][0] == 0) {
        st = PION_FFMPEG_E_BAD_ARG; // no input
    }
    if (st == 0) {
        st = job_start(j, cfg);
    }
    int64_t h = st == 0 ? publish(j, PION_FFMPEG_SLOT_JOB) : st;
    if (h <= 0) {
        job_free(j);
    }
    return h;
}

// Ends a call: after a failure nothing more can be done with the job than to close it.
static int32_t leave(pion_ffmpeg_slot_t *s, int rc) {
    job_t *j = s->obj;
    if (rc < 0 && rc != AVERROR_EOF && rc != PION_FFMPEG_E_BAD_ARG) {
        j->failed = 1;
    }
    release(s);
    return rc < 0 ? status_of(rc) : rc;
}

#define ENTER_JOB(j)                                                                                                   \
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_JOB);                                                          \
    if (s == NULL) {                                                                                                   \
        return PION_FFMPEG_E_BAD_HANDLE;                                                                               \
    }                                                                                                                  \
    job_t *j = s->obj;                                                                                                 \
    if (j->failed || j->finished) {                                                                                    \
        release(s);                                                                                                    \
        return PION_FFMPEG_E_STATE;                                                                                    \
    }

int32_t pion_ffmpeg_web_job_restart(int64_t h, const char *texts, int64_t texts_len, const int64_t *parts,
                                    int32_t n_parts, int32_t near_ok) {
    ENTER_JOB(j)
    if (!j->preview || j->r->audio[0].index >= 0) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    int32_t st = set_work(j, texts, texts_len, 1, parts, n_parts);
    if (st != 0) {
        return leave(s, st);
    }
    j->video.text = j->texts[0];
    chain_reset(&j->video);
    av_packet_unref(j->r->pkt);
    av_frame_unref(j->in);
    av_frame_unref(j->before);
    av_frame_unref(j->late);
    av_frame_unref(j->out);
    if (j->r->video.index >= 0) {
        avcodec_flush_buffers(j->r->video.ctx);
        j->r->video.done = 0;
    }
    j->part = 0;
    j->near_ok = near_ok != 0;
    j->offset_us = 0;
    j->ended = 0;
    j->over = 0;
    j->too_large = 0;
    j->usual = 0;
    j->moved_on = 1;
    return leave(s, enter_part(j));
}

int32_t pion_ffmpeg_web_job_step(int64_t h, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    return leave(s, job_step(j, info));
}

int64_t pion_ffmpeg_web_job_hurry(int64_t h, int64_t late_us, int32_t skip) {
    ENTER_JOB(j)
    if (!j->preview) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    int64_t left_us = j->left_us;
    j->left_us = 0;
    j->late_us = late_us;
    j->skip |= skip != 0;
    leave(s, 0);
    return left_us;
}

int32_t pion_ffmpeg_web_job_frame(int64_t h, const char *format, int64_t format_len, int32_t width, int32_t height,
                                  int64_t *info) {
    if (!is_text(format, format_len) || info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (!size_ok(width, height)) {
        return PION_FFMPEG_E_LIMIT;
    }
    enum AVPixelFormat pix = av_get_pix_fmt(format);
    if (pix == AV_PIX_FMT_NONE || !sws_isSupportedInput(pix)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    if (j->video_index < 0 || !j->decode) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    av_frame_unref(j->in);
    j->in->format = pix;
    j->in->width = width;
    j->in->height = height;
    int rc = av_frame_get_buffer(j->in, 0);
    for (int i = 0; i < 4 && rc >= 0; i++) {
        info[i * 2] = (int64_t)(uintptr_t)j->in->data[i];
        info[i * 2 + 1] = j->in->linesize[i];
    }
    return leave(s, rc);
}

// Some browsers hand out plain video as 8-bit RGB. swscale takes five times as long to make YUV of that than for all
// the rest of a picture, so it is done here: `rgb`, whose red is the first or the third byte of four, into `*out` as
// yuv420p in `matrix`, the file's, or where that is not known in the one that a file of this height has; a colour for
// each four pixels.
static int yuv_of(const AVFrame *rgb, int red_first, enum AVColorSpace matrix, AVFrame **out) {
    AVFrame *f = av_frame_alloc();
    if (f == NULL) {
        return AVERROR(ENOMEM);
    }
    f->format = AV_PIX_FMT_YUV420P;
    f->width = rgb->width;
    f->height = rgb->height;
    int rc = av_frame_get_buffer(f, 0);
    if (rc < 0) {
        av_frame_free(&f);
        return rc;
    }
    int is_usual = matrix == AVCOL_SPC_BT709 || matrix == AVCOL_SPC_SMPTE170M || matrix == AVCOL_SPC_BT470BG;
    f->colorspace = matrix_or_default(is_usual ? matrix : AVCOL_SPC_UNSPECIFIED, f->height);
    f->color_range = AVCOL_RANGE_MPEG;
    // What red and blue add to the light; green the rest.
    const double kr = f->colorspace == AVCOL_SPC_BT709 ? 0.2126 : 0.299;
    const double kb = f->colorspace == AVCOL_SPC_BT709 ? 0.0722 : 0.114;
    const double light = 219.0 / 255 * 65536;
    const double colour = 224.0 / 255 * 65536 / 2;
    const int32_t yr = (int32_t)lrint(kr * light);
    const int32_t yb = (int32_t)lrint(kb * light);
    const int32_t yg = (int32_t)lrint(light) - yr - yb;
    const int32_t most = (int32_t)lrint(colour);
    const int32_t ur = (int32_t)lrint(-kr / (1 - kb) * colour);
    const int32_t vb = (int32_t)lrint(-kb / (1 - kr) * colour);
    const int32_t y0 = red_first ? yr : yb;
    const int32_t y2 = red_first ? yb : yr;
    const int32_t u0 = red_first ? ur : most;
    const int32_t u2 = red_first ? most : ur;
    const int32_t v0 = red_first ? most : vb;
    const int32_t v2 = red_first ? vb : most;
    const int32_t c1 = -most - ur;
    const int32_t d1 = -most - vb;
    const int w = f->width;
    for (int y = 0; y < f->height; y++) {
        const uint8_t *restrict in = rgb->data[0] + (ptrdiff_t)y * rgb->linesize[0];
        uint8_t *restrict to = f->data[0] + (ptrdiff_t)y * f->linesize[0];
        for (int x = 0; x < w; x++) {
            to[x] = (uint8_t)((in[x * 4] * y0 + in[x * 4 + 1] * yg + in[x * 4 + 2] * y2 + (16 << 16) + 32768) >> 16);
        }
        if ((y & 1) != 0) {
            continue;
        }
        const uint8_t *restrict next = y + 1 < f->height ? in + rgb->linesize[0] : in;
        uint8_t *restrict u = f->data[1] + (ptrdiff_t)(y / 2) * f->linesize[1];
        uint8_t *restrict v = f->data[2] + (ptrdiff_t)(y / 2) * f->linesize[2];
        for (int x = 0; x < (w + 1) / 2; x++) {
            int a = x * 8;
            int b = x * 2 + 1 < w ? a + 4 : a;
            int32_t s0 = in[a] + in[b] + next[a] + next[b];
            int32_t s1 = in[a + 1] + in[b + 1] + next[a + 1] + next[b + 1];
            int32_t s2 = in[a + 2] + in[b + 2] + next[a + 2] + next[b + 2];
            u[x] = (uint8_t)((s0 * u0 + s1 * c1 + s2 * u2 + (128 << 18) + (1 << 17)) >> 18);
            v[x] = (uint8_t)((s0 * v0 + s1 * d1 + s2 * v2 + (128 << 18) + (1 << 17)) >> 18);
        }
    }
    *out = f;
    return 0;
}

int32_t pion_ffmpeg_web_job_push(int64_t h, int64_t pts_us, int64_t dur_us, int32_t matrix, int32_t full,
                                 int32_t primaries, int32_t transfer) {
    if (matrix < 0 || matrix >= AVCOL_SPC_NB || primaries < 0 || primaries >= AVCOL_PRI_NB || transfer < 0 ||
        transfer >= AVCOL_TRC_NB || dur_us < 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    if (j->video_index < 0 || !j->decode || j->in->buf[0] == NULL) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    int red_first = j->in->format == AV_PIX_FMT_RGB0 || j->in->format == AV_PIX_FMT_RGBA;
    int hdr = transfer == AVCOL_TRC_SMPTE2084 || transfer == AVCOL_TRC_ARIB_STD_B67; // stays as exact as it can be
    if (!hdr && (red_first || j->in->format == AV_PIX_FMT_BGR0 || j->in->format == AV_PIX_FMT_BGRA)) {
        AVFrame *yuv = NULL;
        int made = yuv_of(j->in, red_first, matrix, &yuv);
        if (made < 0) {
            return leave(s, made);
        }
        av_frame_free(&j->in);
        j->in = yuv;
        matrix = yuv->colorspace;
        full = 0;
    }
    j->in->colorspace = matrix;
    j->in->color_range = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    j->in->color_primaries = primaries;
    j->in->color_trc = transfer;
    j->in->sample_aspect_ratio = j->r->fmt->streams[j->video_index]->codecpar->sample_aspect_ratio;
    int rc = push_video(j, j->in, clamp_us(pts_us), clamp_us(dur_us));
    av_frame_unref(j->in);
    return leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_job_push_end(int64_t h) {
    ENTER_JOB(j)
    int rc = show_before(j);
    if (rc >= 0) {
        rc = chain_close(&j->video, part_end(j));
    }
    if (rc >= 0) {
        rc = drain_video(j);
    }
    return leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_job_pull(int64_t h, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    av_frame_unref(j->out);
    int rc = j->encode ? chain_pull(&j->video, j->out) : PION_FFMPEG_E_BAD_ARG;
    if (rc == 1) {
        for (int i = 0; i < 3; i++) {
            info[i * 2] = (int64_t)(uintptr_t)j->out->data[i];
            info[i * 2 + 1] = j->out->linesize[i];
        }
        info[6] = av_rescale_q(j->out->pts, av_buffersink_get_time_base(j->video.sink),
                               av_inv_q(j->fps));
        info[7] = j->out->colorspace;
    }
    return leave(s, rc);
}

int32_t pion_ffmpeg_web_job_pull_sound(int64_t h, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    av_frame_unref(j->sound);
    int rc = j->preview ? chain_pull(&j->audio, j->sound) : PION_FFMPEG_E_BAD_ARG;
    if (rc == 1) {
        info[0] = (int64_t)(uintptr_t)j->sound->data[0];
        info[1] = (int64_t)(uintptr_t)j->sound->data[1];
        info[2] = j->sound->nb_samples;
        info[3] = j->sound->ch_layout.nb_channels;
    }
    return leave(s, rc);
}

int32_t pion_ffmpeg_web_job_packet(int64_t h, const uint8_t *data, int64_t len, int64_t number, int32_t key) {
    if (data == NULL || len <= 0 || len > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE || number < 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    if (j->out_video == NULL || number < j->next_number) {
        // Pictures out of order would need decoding times that nobody knows here.
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    AVPacket *p = j->w->pkt;
    AVRational tick = av_inv_q(j->fps);
    int rc = av_new_packet(p, (int)len);
    if (rc >= 0) {
        memcpy(p->data, data, (size_t)len);
        p->pts = number;
        p->dts = number;
        p->duration = 1;
        p->flags = key ? AV_PKT_FLAG_KEY : 0;
        p->stream_index = j->out_video->index;
        av_packet_rescale_ts(p, tick, j->out_video->time_base);
        j->next_number = number + 1;
        moved(j, j->next_number, tick);
        rc = av_interleaved_write_frame(j->w->fmt, p);
    }
    return leave(s, rc < 0 ? rc : 0);
}

int64_t pion_ffmpeg_web_job_position(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_JOB);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const job_t *j = s->obj;
    int64_t us = j->position_us;
    if (j->video_index < 0 && j->w->audio[0].ctx != NULL) {
        us = av_rescale_q(j->w->audio[0].next_pts, j->w->audio[0].ctx->time_base, US);
    }
    release(s);
    return us;
}

int32_t pion_ffmpeg_web_job_finish(int64_t h) {
    ENTER_JOB(j)
    writer_t *w = j->w;
    if (!j->over || !j->video.done || j->preview) {
        return leave(s, PION_FFMPEG_E_BAD_ARG); // something is still to be read, pushed or pulled
    }
    int rc = w->video.ctx != NULL ? encode(w, &w->video, NULL) : 0;
    if (rc >= 0 && w->audio[0].ctx != NULL) {
        rc = drain_fifo(w, &w->audio[0], 1);
        if (rc >= 0) {
            rc = encode(w, &w->audio[0], NULL);
        }
    }
    if (rc >= 0) {
        rc = av_write_trailer(w->fmt);
    }
    int closed = avio_closep(&w->fmt->pb); // where a full disk shows at the latest
    rc = rc < 0 ? rc : closed;
    j->finished = rc >= 0;
    return leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_job_close(int64_t h) {
    int32_t rc = 0;
    job_free(unpublish(h, PION_FFMPEG_SLOT_JOB, &rc));
    return rc;
}

int32_t pion_ffmpeg_web_reader_scan(int64_t h, int64_t *until_us) {
    if (until_us == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *until_us = PION_FFMPEG_UNKNOWN;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        r->fmt->streams[i]->discard = AVDISCARD_DEFAULT; // also those that nothing here decodes
    }
    int rc = 0;
    for (int n = 0; rc >= 0 && n < 256; n++) {
        rc = av_read_frame(r->fmt, r->pkt);
        if (rc < 0) {
            break;
        }
        const AVPacket *p = r->pkt;
        AVRational tb = r->fmt->streams[p->stream_index]->time_base;
        int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
        if (ts != AV_NOPTS_VALUE) {
            int64_t dur = p->duration > 0 ? near_us(p->duration, tb) : LAST_US;
            int64_t until = clamp_us(clamp_us(near_us(ts, tb) - r->start_us) + dur);
            *until_us = until > *until_us ? until : *until_us;
        }
        av_packet_unref(r->pkt);
    }
    release(s);
    return rc >= 0 ? 1 : rc == AVERROR_EOF ? 0 : status_of(rc);
}

int64_t pion_ffmpeg_web_reader_sound(int64_t h, uint8_t **out, int64_t *info) {
    if (out == NULL || info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    memset(info, 0, 9 * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    decoder_t *d = &r->audio[0];
    int64_t n = d->index < 0 ? PION_FFMPEG_E_NO_STREAM : 0;
    while (n == 0) {
        n = poll_decoder(r, d, out, info);
        if (n < 0 && !(n <= PION_FFMPEG_E_BAD_HANDLE && n >= PION_FFMPEG_E_BAD_GRAPH)) { // no memory is one of the bridge's
            n = 0;
            continue;
        }
        if (n != 0 || d->done) {
            break;
        }
        int rc = r->eof ? AVERROR_EOF : av_read_frame(r->fmt, r->pkt);
        if (rc == AVERROR_EOF) {
            r->eof = 1;
            rc = avcodec_send_packet(d->ctx, NULL);
        } else if (rc >= 0) {
            rc = r->pkt->stream_index == d->index && r->pkt->size > 0 ? avcodec_send_packet(d->ctx, r->pkt) : 0;
            av_packet_unref(r->pkt);
        } else {
            n = status_of(rc); // the file, not a packet
            break;
        }
        n = rc < 0 && rc != AVERROR_EOF && !damaged(rc) ? status_of(rc) : 0;
    }
    release(s);
    return n;
}

int64_t pion_ffmpeg_web_reader_config(int64_t h, int32_t index, uint8_t **out, int64_t *info) {
    if (out == NULL || info == NULL) {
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
        const AVCodecParameters *par = r->fmt->streams[index]->codecpar;
        const AVPixFmtDescriptor *desc =
            par->codec_type == AVMEDIA_TYPE_VIDEO ? av_pix_fmt_desc_get(par->format) : NULL;
        info[0] = par->profile < 0 ? -1 : par->profile;
        info[1] = par->level < 0 ? -1 : par->level;
        info[2] = desc != NULL ? desc->comp[0].depth : -1;
        info[3] = par->color_primaries;
        info[4] = par->color_trc;
        info[5] = r->fmt->duration_estimation_method == AVFMT_DURATION_FROM_BITRATE;
        // Without a decoder FFmpeg may not have seen what the pictures say. The enum may have no sign: -1 by itself.
        info[6] = par->color_space;
        if (!is_matrix(par->color_space) && (par->color_space != AVCOL_SPC_UNSPECIFIED || avcodec_find_decoder(par->codec_id) == NULL)) {
            info[6] = -1;
        }
        info[7] = par->color_range == AVCOL_RANGE_JPEG;
        n = par->extradata_size;
        if (n > 0) {
            *out = malloc((size_t)n);
            if (*out == NULL) {
                n = PION_FFMPEG_E_NOMEM;
            } else {
                memcpy(*out, par->extradata, (size_t)n);
            }
        }
    }
    release(s);
    return n;
}
