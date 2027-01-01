// The browser build of the bridge: `../../native/pion_ffmpeg.c` as it is, and transcoding jobs on
// top of its reader and writer. One translation unit, so that the jobs live in the same handle table.

// What the bridge holds the `name` of a filter against that is not FFmpeg's: `view` and `behind` are ours.
#define PION_FFMPEG_OWN_FILTER (strcmp(name, "view") == 0 ? name : "behind")
#include "../../native/pion_ffmpeg.c"

#include "pion_ffmpeg_web.h"

#include <libavutil/fifo.h>
#include <libavutil/opt.h>

// Of FFmpeg's source.
#include "libavcodec/mpeg4audio.h"
#include "libavformat/isom.h"
#include "libswscale/cms.h"
#include "libswscale/lut3d.h"
#include "libswscale/swscale_internal.h"

#include <libavutil/csp.h>

// Four numbers at once, in a form that GCC and clang turn into whatever the target has.
typedef float four_t __attribute__((vector_size(16)));
typedef int32_t which_t __attribute__((vector_size(16)));

static inline four_t four(float x) {
    return (four_t){x, x, x, x};
}

static inline four_t either(which_t is, four_t a, four_t b) {
    return (four_t)((is & (which_t)a) | (~is & (which_t)b));
}

static inline four_t between(four_t x, float least, float most) {
    x = either(x > four(least), x, four(least));
    return either(x < four(most), x, four(most));
}

#include "pion_ffmpeg_web_view.h"
#include "pion_ffmpeg_web_behind.h"
#include "pion_ffmpeg_web_overlay.h"
#include "pion_ffmpeg_web_scale.h"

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

static char g_last_why[160];

static void web_clear_why(void) {
    g_last_why[0] = '\0';
}

static int web_fail(int rc, const char *why) {
    if (why != NULL && why[0] != '\0') {
        snprintf(g_last_why, sizeof(g_last_why), "%s", why);
    }
    return rc;
}

int32_t pion_ffmpeg_web_last_why(char *out, int32_t cap) {
    if (out == NULL || cap <= 0) {
        return 0;
    }
    size_t n = strlen(g_last_why);
    if (n == 0) {
        out[0] = '\0';
        return 0;
    }
    if (n >= (size_t)cap) {
        n = (size_t)cap - 1;
    }
    memcpy(out, g_last_why, n);
    out[n] = '\0';
    return (int32_t)n;
}

// How bright HDR is shown, 0 to 1 for light in cd/m2, as browsers show it on a plain screen: up to SDR's white at one
// scale, that white at `HALF_WHITE` of full, and what is brighter by its logarithm above, up to HDR's peak. swscale's own
// tone curve leaves nothing above SDR's white, so that skies and lamps come out as one flat white, and a picture that
// FFmpeg made would be far brighter than the next one, which the browser gave.
#define HALF_WHITE 0.4975
static double hdr_shown(double light) {
    if (light <= SDR_WHITE) {
        return light / SDR_WHITE * HALF_WHITE;
    }
    return HALF_WHITE + (1 - HALF_WHITE) * log(FFMIN(light, HDR_PEAK) / SDR_WHITE) / log(HDR_PEAK / SDR_WHITE);
}

// swscale's table for a film in PQ or HLG: from the signal, `size` steps for each of blue, green and red, to sRGB.
static void fill_hdr_table(v3u16_t *lut, int size, const SwsColor *src) {
    tone_t t = {.transfer = src->trc, .primaries = src->prim, .peak = HDR_PEAK};
    fill_tone(&t); // for its matrix
    int hlg = src->trc == AVCOL_TRC_ARIB_STD_B67;
    for (int i = 0; i < size * size * size; i++) {
        int at[3] = {i % size, i / size % size, i / size / size};
        double c[3], shown[3];
        for (int k = 0; k < 3; k++) {
            double signal = (double)at[k] / (size - 1);
            c[k] = hlg ? hlg_light(signal) * HDR_PEAK : pq_light(signal);
        }
        if (hlg) { // from the light of the scene to that of a display (BT.2100)
            double gain = pow((0.2627 * c[0] + 0.6780 * c[1] + 0.0593 * c[2]) / HDR_PEAK, 0.2);
            for (int k = 0; k < 3; k++) {
                c[k] *= gain;
            }
        }
        // One gain for the three, by the brightest of them, so that no colour turns into another.
        double most = FFMAX3(c[0], c[1], c[2]), gain = most > 0 ? hdr_shown(most) / most : 0;
        for (int k = 0; k < 3; k++) {
            const float *m = t.to_709 + 3 * k;
            shown[k] = (m[0] * c[0] + m[1] * c[1] + m[2] * c[2]) * gain;
        }
        // More colourful than BT.709 goes: paler below zero, scaled down above one so bright colours do not wash out.
        double y = 0.2126 * shown[0] + 0.7152 * shown[1] + 0.0722 * shown[2];
        double lo = FFMIN3(shown[0], shown[1], shown[2]);
        double keep = lo < 0 && y > lo ? y / (y - lo) : 1;
        for (int k = 0; k < 3; k++) {
            shown[k] = y + keep * (shown[k] - y);
        }
        double hi = FFMAX3(shown[0], shown[1], shown[2]);
        double scale = hi > 1 ? 1 / hi : 1;
        uint16_t out[3];
        for (int k = 0; k < 3; k++) {
            double x = av_clipd(shown[k] * scale, 0, 1);
            out[k] = (uint16_t)lround(65535 * (x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1 / 2.4) - 0.055));
        }
        lut[i] = (v3u16_t){out[0], out[1], out[2]};
    }
}

// The table with which swscale turns HDR into plain colours takes far longer to make than a picture, and it makes
// one for each graph, so for each picture that is shown. The linker has it ask here (`--wrap`), where the last one
// is kept, and where HDR gets the table above. There is one thread, so no lock.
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
    int rc = 0;
    if (map->src.trc == AVCOL_TRC_SMPTE2084 || map->src.trc == AVCOL_TRC_ARIB_STD_B67) {
        fill_hdr_table(lut, size, &map->src);
    } else {
        rc = __real_ff_sws_color_map_generate_static(lut, size, map);
    }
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
    int before = g_ran_out;
    scale_quickly(c); // without memory for it FFmpeg's own functions stay
    g_ran_out = before;
}

void __wrap_ff_sws_init_range_convert(SwsInternal *c) {
    __real_ff_sws_init_range_convert(c);
    keep_middle(c);
}

void __real_ff_sws_lut3d_apply(const SwsLut3D *lut, const uint8_t *in, int in_stride, uint8_t *out, int out_stride, int w, int h);
void __wrap_ff_sws_lut3d_apply(const SwsLut3D *lut, const uint8_t *in, int in_stride, uint8_t *out, int out_stride, int w, int h);

void __wrap_ff_sws_lut3d_apply(const SwsLut3D *lut, const uint8_t *in, int in_stride, uint8_t *out, int out_stride, int w, int h) {
    if (!scale_colours_quickly(lut, in, in_stride, out, out_stride, w, h)) {
        __real_ff_sws_lut3d_apply(lut, in, in_stride, out, out_stride, w, h);
    }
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

// How far pictures are out of order, counted from their times: `video_delay` is what FFmpeg saw in the first few pictures of an
// MPEG-TS, FLV, Matroska or fragmented MP4, so B-frames that come later are missing from it.
typedef struct order {
    int64_t latest[MOST_AHEAD + 1]; // of the pictures so far, those shown last, the last of all first
    int n;
} order_t;

// How many of the pictures before this one, in the order of the file, are shown after it.
static int order_add(order_t *o, int64_t pts) {
    int after = 0;
    while (after < o->n && o->latest[after] > pts) {
        after++;
    }
    if (after <= MOST_AHEAD) {
        int kept = FFMIN(o->n, MOST_AHEAD);
        memmove(o->latest + after + 1, o->latest + after, (size_t)(kept - after) * sizeof(*o->latest));
        o->latest[after] = pts;
        o->n = kept + 1;
    }
    return after;
}

// Up to ORDER_PICTURES (ten seconds at 60 fps) are read per part to count reorder depth,
// capped at ORDER_BYTES in total across all parts of one input file.
#define ORDER_PICTURES 600
#define ORDER_BYTES    (INT64_C(64) << 20)

// A cut is meant for a picture that is this near: callers count in microseconds or milliseconds, files in ticks.
#define CUT_NEAR_US 1000

// The first picture of a file may come this much after its sound, whose encoder needs a run-in: Matroska and MPEG-TS
// have no way to hide that. It is then shown from the start on, as in every other export.
#define CUT_LATE_US 100000

#define SMART_PRE_FRAMES 4      // rolling copied packets kept for AAC decoder priming (1) + encoder pre-context (3)
#define SMART_POST_FRAMES 4     // copied packets buffered after a splice for AAC encoder post-context
#define SMART_MAX_SLIDE 24      // max packets buffered in tail lookback (~512 ms) to find a long right half
#define SMART_MAX_HEAD_SLIDE 48 // max packets slid outward at head splice (~1.02 s) to match long window & shape
#define SMART_FRAME_SIZE 1024   // AAC-LC fixed frame size
#define SMART_RAMP_US 5000      // 5 ms linear fade on each side of a cut
#define SMART_MAX_CH 2

typedef struct smart_audio {
    int enabled;
    int sample_rate;
    int channels;
    int ramp_samples;
    int64_t bit_rate;
    AVFrame *df;
    AVFrame *ef;
    AVPacket *epkt;
    SwrContext *swr;
    int swr_fmt;
    int swr_rate;
    int swr_ch;

    // Rolling window of the last SMART_PRE_FRAMES directly copied packets of the current run.
    AVPacket *pre_pkts[SMART_PRE_FRAMES];
    int n_pre_pkts;
    int64_t last_copied_end_s; // C_A: input sample end of last directly copied packet

    // Lookback buffer of up to SMART_MAX_SLIDE candidate packets held before flushing to the muxer
    // so run-end (or a mid-run discontinuity) can slide P_A earlier inside kept run A to a packet ending with a long right half.
    AVPacket *tail_cand[SMART_MAX_SLIDE];
    int64_t tail_cand_end_s[SMART_MAX_SLIDE];
    int64_t tail_cand_dur_s[SMART_MAX_SLIDE];
    int n_tail_cand;

    // Per-run state (all sample positions are in {1, sample_rate}, relative to r->start_us for input).
    int64_t out_cursor_s;      // next output audio sample timestamp
    int64_t run_in_start_s;    // S_k
    int64_t run_in_end_s;      // E_k
    int64_t run_out_start_s;   // O_target_k
    int64_t splice_in_start_s; // current head-splice input sample anchor (run_in_start_s or mid-run discontinuity target)
    int64_t splice_out_start_s;// current head-splice output sample anchor (keeps 0 cumulative A/V drift across seams)
    int copy_to_eof;           // 1 when final run reaches source audio EOF (within 2 packets): copy tail verbatim
    int have_in_s;             // 1 once next_in_s is anchored in the current run
    int64_t next_in_s;         // contiguous expected input sample position for the next AAC-LC packet
    int has_pending;           // 1 while holding pre_pcm + tail_pcm from an earlier run across a cut
    int pending_left_shape;    // window_shape (0=SINE, 1=KBD) of P_A, or -1 if no left copied packet
    int bridge_win_shape;      // window_shape to lock for the upcoming bridge, or -1
    int need_head_splice;      // 1 until current run's head splice + post_pkts are emitted
    int head_slide_count;      // packets slid outward past head_min looking for a matching P_B
    int prev_pkt_valid;        // parsed ics_info of the packet immediately before the current packet
    int prev_pkt_seq;
    int prev_pkt_shape;
    int tail_active;           // 1 once current run enters its tail splice zone
    int run_copied_any;        // 1 once current run has directly copied at least one packet
    int emitted_any;           // 1 once at least one output audio packet has been written

    // Planar float PCM buffers for pending splice context and tail.
    float *pre_pcm[SMART_MAX_CH];
    int n_pre_pcm;
    float *tail_pcm[SMART_MAX_CH];
    int n_tail_pcm;
    int tail_gap_zeros;
    int cap_tail_pcm;

    // Temporary packet queues around splices (a few packets each).
    AVPacket **tail_pkts;
    int n_tail_pkts, cap_tail_pkts;
    AVPacket **head_pkts;
    int n_head_pkts, cap_head_pkts;
    AVPacket *post_pkts[SMART_POST_FRAMES];
    int n_post_pkts;
    int64_t post_start_s; // C_B: input sample start of post_pkts[0]
} smart_audio_t;

// What the headers of a stream say of its colours, in the numbers of H.264 and HEVC. 2 is "not known", and headers that leave the
// three numbers out mean the same.
typedef struct colours {
    int primaries, transfer, matrix;
} colours_t;

static const colours_t NOT_SAID = {AVCOL_PRI_UNSPECIFIED, AVCOL_TRC_UNSPECIFIED, AVCOL_SPC_UNSPECIFIED};

// Pictures that go into the file as they are. A run is made of parts that follow each other in the input.
typedef struct copied {
    int mode; // PION_FFMPEG_JOB_COPY_PICTURES / ALL / PARTS
    int smart_video; // 1 when PION_FFMPEG_JOB_COPY_SMART_VIDEO is set (H.264/HEVC non-keyframe bridges + inline parameter sets)
    enum AVCodecID video_codec_id; // AV_CODEC_ID_H264 or AV_CODEC_ID_HEVC when smart_video == 1
    int is_avcc; // 1 when output packets use 4-byte AVCC/HVCC length prefixes, 0 for Annex B
    int input_is_annexb_hevc; // 1 when current HEVC input packets are Annex B and converted to HVCC on copy
    int hevc_turn; // `sets_stay` / `sets_turn` state for non-smart_video HEVC copies into MP4
    uint8_t *base_vps; // packed [u32be len][nalu] baseline HEVC VPS NALUs of the current input
    int base_vps_len;
    uint8_t *base_sps; // packed [u32be len][nalu] baseline H.264/HEVC SPS NALUs of the current input
    int base_sps_len;
    int audio_hdr_seen; // 1 once the first ADTS or MPEG audio frame header of the output track was recorded
    uint8_t audio_hdr_cfg[3];
    uint8_t *src_sps_pps; // pre-formatted source SPS+PPS (AVCC/HVCC or Annex B) prepended before copied keyframes
    int src_sps_pps_len;
    uint8_t *src_hevc_ed; // current input's ISO/IEC 14496-15 hvcC extradata for HEVC smart-cut
    int src_hevc_ed_len;
    uint8_t *active_hevc_ed; // active HEVC stsd extradata (hvcC) last signaled to movenc
    int active_hevc_ed_len;
    int src_sps_parsed;  // 1 when source H.264 SPS reorder/DPB info was parsed
    int src_max_reorder; // max source max_num_reorder_frames across all inputs
    int src_max_dpb;     // max source max_dec_frame_buffering across all inputs
    int src_max_level;   // max source level_idc across all inputs
    int n_files;         // how many files the export reads
    colours_t said;      // what the headers of every picture that an encoder gives are to say, in a job without copies too
    int sps_silent;      // an SPS of the input looked at last does not say how far its pictures are out of order
    int cur_input_reorder; // max explicit SPS reorder depth seen while scanning the current input (-1 if none)
    int *input_reorder;  // per-input measured reorder depth from `smart_measure_order` (-1 if not measured)
    int64_t *input_key_shift; // per-input measured keyframe `pts - dts` in `c->video->time_base` ticks (-1 if unseen)
    order_t order;       // of the pictures copied since the run began
    int64_t bridge_dts_shift; // global DTS advance (in c->video->time_base ticks) matching max input B-frame reorder delay
    int64_t input_dts_extra;  // extra DTS advance for copied packets of the current input (= bridge_dts_shift - input shift)
    AVRational rate;          // cached stream_frame_rate of the current input's video stream
    AVStream *video, *audio; // of the output
    int64_t run_start_us; // in the input
    int64_t run_end_us;   // in the input
    int64_t run_from_us;  // where the run starts in the output
    int64_t copy_start_us; // verbatim video copy window start (input us) when smart_video == 1
    int64_t copy_end_us;   // verbatim video copy window end (input us) when smart_video == 1
    int video_has_copy;    // 1 when copy_end_us > copy_start_us for the current run
    int has_head_bridge;   // 1 when copy_start_us > run_start_us for the current run
    int has_next_run;      // 1 when another run follows the current run
    int pending_window;    // 1 when copy_window(s) was configured for the upcoming run while j->ended == 1
    int64_t pending_copy_start_us;
    int64_t pending_copy_end_us;
    int64_t *win_starts;
    int64_t *win_ends;
    int n_wins;
    int win_idx;
    int64_t *pending_win_starts;
    int64_t *pending_win_ends;
    int pending_n_wins;
    AVPacket *held_pkt;
    int has_held_pkt;
    int patch_mode;           // 1 when job_copy_windows was used (enables trailing STEP_PATCH & audio pacing)
    int tail_patch_signaled;  // 1 once trailing dirty span after last clean window of current run signaled STEP_PATCH
    int64_t patch_audio_limit_us; // >= 0: gate clean video and pause audio past this output us; AV_NOPTS_VALUE: off
    int64_t first_pts;   // of the run, in ticks of the input
    int64_t from_pts;    // where the run starts, which is earlier only if the file's first picture is late
    int earlier;         // there are pictures before the run
    int64_t last_pts;    // of the last packet taken
    int64_t last_end_us; // input us end (pts + duration) of the last copied video packet
    int started;         // the run has its first picture
    int passed;          // a picture was left out that is shown after the run
    int find_last;       // the demuxer went back: what comes up to `last_pts` was taken
    int64_t video_dts, audio_dts; // the last of each, in ticks of the output
    int64_t max_video_pts;    // largest output video pts written so far; AV_NOPTS_VALUE = none
    int64_t audio_last_pts;   // input pts of the last audio packet taken
    int audio_started;        // this run has taken its first audio packet
    int audio_find_last;      // continuing a run: skip audio packets already taken up to audio_last_pts
    int64_t last_pkt_bytes;   // byte size of the last packet copied (for batch accounting)
    int64_t bridge_packets_written;
    int64_t copied_packets_seen;
    int64_t copied_packets_written;
    int64_t run_copied_seen;
    int64_t run_copied_written;
    int run_has_hidden;
    int64_t run_first_pos;
    int64_t run_first_dts;
    int64_t run_end_pos;
    int64_t run_end_dts;
    int64_t run_end_seen_us;
    AVPacket *undated[MOST_AHEAD]; // Matroska gives the first ones after a seek without a dts
    int n_undated;
    smart_audio_t smart;
} copied_t;

// A piece of the frame, which alone is seen in the frames from `first` to `end`, see pion_ffmpeg_web_job_views: only `x`, `y` and
// `width` of `at`; or, with `on`, what they are of a picture in the picture that is on its way (`from` and `on` of `view`).
typedef struct piece {
    int64_t first, end;
    rect_t at, on;
} piece_t;

// A picture that waits, since what is made of it depends on the frames in which it is shown.
typedef struct shown {
    AVFrame *f; // with its time in the output
    int part;
    int64_t next, end; // the frames that are still to be made of it; `end` is INT64_MAX until the next one says it
    struct shown *after;
} shown_t;

#include "pion_ffmpeg_web_hide.h"
#include "pion_ffmpeg_web_holes.h"
#include "pion_ffmpeg_web_ahead.h"

enum {
    SKIP_TO_KEY = 1, // leave out packets up to the next key picture
    SKIPPED_PACKET = 2, // the decoder must restart at that key picture
    SKIP_TO_CUT = 4, // leave out key pictures as well, up to the next cut
};

typedef struct job {
    reader_t *r;
    writer_t *w;
    chain_t video;
    chain_t audio;
    chain_t part_video; // what only the current part goes through, ahead of `video` and `audio`
    chain_t part_view;  // in the place of `part_video` for the frames of which only a piece is seen
    chain_t part_colours; // of joined files, what changes the colours of both, once they are BT.709
    int filtering;      // the part that these three are for, or -1
    chain_t part_audio; // with its speed
    const char **texts; // the filters
    const char **part_texts; // among them, where those that parts name begin
    int near_ok;     // of a preview: the first picture that comes will do
    int preview;     // nothing is written: the caller takes the pictures and the sound
    int mix;         // the caller takes the sound of the filters and gives what is written
    int bt709;       // the matrix of the output, else BT.601
    int force_matrix; // 1: caller chose bt709 explicitly (JCFG_ENCODE == 2 or 3)
    int joined;      // of files that need not be alike: all becomes BT.709 and sound of one kind without a gap
    int sounds;      // the output has sound
    int threads;
    int want_video;
    int64_t *inputs; // of each, PION_FFMPEG_INPUT_* bits
    int n_inputs;
    int input;       // the one that is open: one at a time, since each holds memory
    AVRational fps;  // of the output
    int width, height;
    uint8_t old_sps[128]; // the header to replace where old WebKit repeated its wrong range
    int old_sps_len;
    int video_index; // input stream, -1 = none
    int several_ranges; // the file has an edit list that joins parts of the video track
    int decode;      // the caller decodes
    int encode;      // the caller encodes
    int draw_outside; // the caller draws and encodes video frames without FFmpeg's video filters
    int encode_audio; // the caller encodes the output sound as raw 48 kHz stereo AAC-LC packets
    int audio_padding; // priming samples for out_audio->codecpar->initial_padding
    AVStream *out_video; // the caller's stream
    AVStream *out_audio; // the caller's audio stream (when encode_audio == 1)
    int64_t out_audio_dts; // last audio packet dts written to out_audio (in out_audio->time_base)
    int64_t audio_packets_written;
    int64_t *parts; // PION_FFMPEG_PART_CELLS of each
    int n_parts, part;
    int64_t start_us, end_us, speed; // of the current part
    int64_t from_us, until_us; // its pictures come from there: before and behind, the first and the last of these stay
    int64_t sound_end_us; // up to where its sound is read
    int keep_pitch;
    int64_t offset_us;               // where the current part starts in the output
    int video_over, audio_over; // the input is past the end of the part for this stream
    int past_audio;             // audio packets fed past sound_end_us to anchor initial undated frames
    int sent_key;               // the caller can start decoding
    int64_t first_pts;          // earliest visible packet sent to its decoder, in stream ticks
    int begun;                  // the part has a picture, or the caller got a packet of a visible one
    int pushed;                 // push_video received at least one decoded picture for this part
    int shows;                  // pictures offered to the filters, including `late`, capped at two
    int undated;                // packets of pictures after the part that did not say when they are decoded
    int moved_on;               // the demuxer is no longer where it was opened
    int64_t file_end_us;        // see the function of that name, asked once for each file that is opened; AV_NOPTS_VALUE: not yet
    int ended;                  // the part is over, the next one not entered
    int over;                   // everything was read and the decoders are empty
    int64_t read_us[2];         // when the last packet of the pictures and of the sound ends, by the file; -1: the part had none
    int too_large;              // there was no memory for a picture beyond MOST_PIXELS, which was left out
    int usual;                  // a picture came that is not that large
    AVFrame *in;                // the caller's decoder writes here
    AVFrame *before;            // what may be on screen where the part begins, see push_video
    int64_t before_us;          // its time in its file, to drop cut-away pre-roll if skipping
    AVFrame *late;              // a picture that is left out if the next one is due as well, see offer_video
    int64_t late_pts, late_dur;
    hider_t hider;              // the covers of its files
    AVFrame *newest;            // with covers, the picture that came last: the next one says until when it is on screen
    int64_t newest_us, newest_dur;
    int64_t after_us[2];        // when the first two pictures behind the part begin, as far as the packets said it; INT64_MAX: none did
    overlay_t *overlays;        // those whose time has come, the lowest one first
    overlay_t *coming;          // the others, that which comes first in front: there can be thousands, and no picture goes through them
    overlay_t *coming_put;      // the one of these that was given last; NULL once its time has come
    int n_overlays;             // that were given
    int64_t late_us;            // what begins by then in the output is late; INT64_MIN: nothing
    int64_t left_us;            // where the next one begins after one that was left out, or 0
    int64_t lost_us, near_us;   // what is due before the first is too late, and what is by the second near, see catch_up; INT64_MIN: nothing
    int64_t cost_us;            // what a picture takes
    piece_t *pieces;            // in the order of their frames
    int n_pieces;
    int64_t later_us;           // the filters take each picture for so much later than it is
    shown_t *shown;             // the first of those that wait
    AVFrame *shaped;            // one of them on its way through the filters
    int is_shaping;
    int64_t due;                // a preview has no use for the frames before, counted from its first one
    int64_t n_filtered;         // how many frames the filters gave: the `fps` filter leaves none out
    int64_t left_from;          // of those that `shape_next` left out for `due` the last ones, counted alike
    int64_t left_until;
    int64_t close_us;           // where the pictures end, for the filters once none waits; INT64_MAX: nobody said so yet
    int skip;                   // which pictures to skip and whether any were skipped
    int64_t lead;               // pictures to decode before the next part can start, -1 if unknown
    int64_t missed_us;          // of those that are not decoded the last that begins no later than the part does; INT64_MIN: none
    int64_t anew_us;            // the decoder went on with the key picture of then: those shown before it may need what it did not get; INT64_MIN: it did not
    AVFrame *out;               // the caller's encoder reads here
    AVFrame *held;              // a picture of the output that waits, see job_join
    AVFrame *beside;            // and what the last one was joined with
    int64_t hold;               // the first frame that waits; INT64_MAX: none
    int is_ready;               // `held` waits no longer
    AVFrame *above;             // what lies on it, see job_cover
    int64_t cover[PION_FFMPEG_COVER_CELLS];
    int is_covered;             // by the next job_join
    uint8_t *mask;              // how much there is of `above`: of the brightness, and behind it of the colours
    int64_t mask_of[8];         // the width, height, radius and opacity that `mask` was made for, and the part of it that is shown
    AVFrame *sound;             // and the caller of a preview the sound here
    int64_t sound_at;           // the samples that the filters got, at first_sound's rate
    int64_t part_sound_at;      // and those of the current part that the filters for its speed got
    holes_t holes;              // and what waits to be told from a hole
    int lacks;                  // silence takes the place of sound that the file does not have, and none came since
    ahead_t ahead;              // of what plays
    AVFrame *first_sound;       // has the format, rate and channels that all sound is brought to
    AVFrame *other_sound;       // and this one those that `to_first` was made for
    SwrContext *to_first;       // while the sound of the input is another than at first
    int64_t next_number;        // smallest frame number the muxer still takes
    int64_t video_frames_in;    // filtered frames pulled for outside encoder or sent to FFmpeg video encoder
    int64_t video_packets_written; // packets written via pion_ffmpeg_web_job_packet
    int64_t position_us;
    struct tint *tint;          // for the primaries of the last file that has others than BT.709's
    copied_t copy;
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

static void smart_free_pkts(AVPacket ***vec, int *n, int *cap) {
    for (int i = 0; i < *n; i++) {
        av_packet_free(&(*vec)[i]);
    }
    free(*vec);
    *vec = NULL;
    *n = 0;
    *cap = 0;
}

static void smart_clear_fixed(AVPacket **arr, int *n) {
    for (int i = 0; i < *n; i++) {
        av_packet_free(&arr[i]);
    }
    *n = 0;
}

static void smart_free(smart_audio_t *sa) {
    av_frame_free(&sa->df);
    av_frame_free(&sa->ef);
    av_packet_free(&sa->epkt);
    swr_free(&sa->swr);
    smart_clear_fixed(sa->pre_pkts, &sa->n_pre_pkts);
    smart_clear_fixed(sa->tail_cand, &sa->n_tail_cand);
    smart_clear_fixed(sa->post_pkts, &sa->n_post_pkts);
    smart_free_pkts(&sa->tail_pkts, &sa->n_tail_pkts, &sa->cap_tail_pkts);
    smart_free_pkts(&sa->head_pkts, &sa->n_head_pkts, &sa->cap_head_pkts);
    for (int ch = 0; ch < SMART_MAX_CH; ch++) {
        free(sa->pre_pcm[ch]);
        sa->pre_pcm[ch] = NULL;
        free(sa->tail_pcm[ch]);
        sa->tail_pcm[ch] = NULL;
    }
    sa->n_pre_pcm = 0;
    sa->n_tail_pcm = 0;
    sa->tail_gap_zeros = 0;
    sa->cap_tail_pcm = 0;
}

static void tint_free(struct tint **t);

// Lets go of the first picture that waits.
static void drop_shown(job_t *j) {
    shown_t *first = j->shown;
    j->shown = first->after;
    av_frame_free(&first->f);
    free(first);
}

static void job_free(job_t *j) {
    if (j == NULL) {
        return;
    }
    while (j->shown != NULL) {
        drop_shown(j);
    }
    free(j->pieces);
    av_frame_free(&j->shaped);
    chain_reset(&j->video);
    chain_reset(&j->audio);
    chain_reset(&j->part_video);
    chain_reset(&j->part_view);
    chain_reset(&j->part_colours);
    chain_reset(&j->part_audio);
    av_frame_free(&j->in);
    av_frame_free(&j->before);
    av_frame_free(&j->late);
    av_frame_free(&j->newest);
    hider_free(&j->hider);
    av_frame_free(&j->out);
    av_frame_free(&j->held);
    av_frame_free(&j->beside);
    av_frame_free(&j->above);
    av_free(j->mask);
    av_frame_free(&j->sound);
    av_frame_free(&j->first_sound);
    av_frame_free(&j->other_sound);
    swr_free(&j->to_first);
    holes_free(&j->holes);
    ahead_free(&j->ahead);
    tint_free(&j->tint);
    for (int i = 0; i < j->copy.n_undated; i++) {
        av_packet_free(&j->copy.undated[i]);
    }
    free(j->copy.base_vps);
    free(j->copy.base_sps);
    free(j->copy.src_sps_pps);
    free(j->copy.src_hevc_ed);
    free(j->copy.active_hevc_ed);
    free(j->copy.input_reorder);
    free(j->copy.input_key_shift);
    free(j->copy.win_starts);
    free(j->copy.win_ends);
    free(j->copy.pending_win_starts);
    free(j->copy.pending_win_ends);
    av_packet_free(&j->copy.held_pkt);
    smart_free(&j->copy.smart);
    overlays_free(j->overlays);
    overlays_free(j->coming);
    free(j->parts);
    free(j->texts);
    free(j->inputs);
    writer_free(j->w);
    reader_free(j->r);
    free(j);
}

// Makes the graph of `chain_open`. GRAPH_AGAIN as with `configure_graph`.
static int chain_make(chain_t *c, const AVFrame *f, int video, const char *start, const char *end, settled_t *settled) {
    avfilter_graph_free(&c->graph);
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
        rc = configure_graph(c->graph, settled);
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

// Builds the graph for frames like `f`, whose times are microseconds: `start`, the filters of `c`, `end`.
static int chain_open(chain_t *c, const AVFrame *f, int video, const char *start, const char *end) {
    settled_t settled = {0};
    int rc;
    do {
        rc = chain_make(c, f, video, start, end, &settled);
    } while (rc == GRAPH_AGAIN);
    settled_free(&settled);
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

static int shape_next(job_t *j);

// Which frame of the output a picture of the filters is.
static int64_t number_shown(const job_t *j, const AVFrame *f) {
    return av_rescale_q(f->pts, av_buffersink_get_time_base(j->video.sink), av_inv_q(j->fps));
}

static int pull_filtered(job_t *j) {
    const int rc = chain_pull(&j->video, j->out);
    j->n_filtered += rc == 1;
    return rc;
}

// The next picture of the filters into `j->out`, as `chain_pull` says; 0 too while it waits for another one.
static int pull_joined(job_t *j) {
    if (j->held->buf[0] == NULL) {
        int rc = pull_filtered(j);
        while (rc == 0 && (rc = shape_next(j)) == 1) {
            rc = pull_filtered(j);
        }
        if (rc != 1 || number_shown(j, j->out) < j->hold) {
            return rc;
        }
        av_frame_move_ref(j->held, j->out);
        j->is_ready = 0;
    }
    if (!j->is_ready) {
        return 0;
    }
    av_frame_move_ref(j->out, j->held);
    return 1;
}

// `to`: `share` of 256 of `b`, and of `a` the rest.
static void mix_row(uint8_t *restrict to, const uint8_t *restrict a, const uint8_t *restrict b, int share, int n) {
    const uint16_t of_b = (uint16_t)share, of_a = (uint16_t)(256 - share);
    for (int i = 0; i < n; i++) {
        to[i] = (uint8_t)((uint16_t)(a[i] * of_a + b[i] * of_b + 128) >> 8);
    }
}

static void tint_row(uint8_t *restrict to, const uint8_t *restrict a, int value, int share, int n) {
    const uint16_t of_a = (uint16_t)(256 - share), rest = (uint16_t)(value * share + 128);
    for (int i = 0; i < n; i++) {
        to[i] = (uint8_t)((uint16_t)(a[i] * of_a + rest) >> 8);
    }
}

static int to_matrix(AVFrame *f, enum AVColorSpace to);

// Puts `held` together with `beside` as the cells say, see job_join.
static int join_held(job_t *j, const int64_t *cells) {
    const int64_t kind = cells[PION_FFMPEG_JOIN_KIND], from = cells[PION_FFMPEG_JOIN_FROM];
    const int share = (int)cells[PION_FFMPEG_JOIN_SHARE], is_later = cells[PION_FFMPEG_JOIN_LATER] != 0;
    const AVFrame *f = j->held, *other = j->beside;
    const int upright = from == 2 || from == 3; // the edge between the two lies across
    if (kind != PION_FFMPEG_JOIN_COLOUR && (other->width != f->width || other->height != f->height || other->format != f->format)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (f->format != AV_PIX_FMT_YUV420P || ((f->width | f->height) & 1) != 0 || cells[PION_FFMPEG_JOIN_EDGE] > (upright ? f->height : f->width)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    // A job whose pictures the caller encodes has another matrix than one with FFmpeg's encoder.
    int rc = kind == PION_FFMPEG_JOIN_COLOUR ? 0 : to_matrix(j->beside, f->colorspace);
    if (rc < 0) {
        return rc;
    }
    AVFrame *to = av_frame_alloc();
    if (to == NULL) {
        return AVERROR(ENOMEM);
    }
    to->format = f->format;
    to->width = f->width;
    to->height = f->height;
    rc = av_frame_get_buffer(to, 0);
    if (rc >= 0) {
        rc = av_frame_copy_props(to, f);
    }
    if (rc < 0) {
        av_frame_free(&to);
        return rc;
    }
    const AVFrame *comes = is_later ? f : other, *goes = is_later ? other : f;
    for (int plane = 0; plane < 3; plane++) {
        const int half = plane > 0, w = f->width >> half, h = f->height >> half;
        const int edge = (int)cells[PION_FFMPEG_JOIN_EDGE] >> half;
        const int value = half ? 128 : (int)cells[PION_FFMPEG_JOIN_LIGHT];
        // The one that comes has the columns or rows from `at` on; in a push they are its first or last ones, and those
        // of the other move out of the way.
        const int side = upright ? h : w, is_last = from == 0 || from == 3;
        const int at = is_last ? side - edge : 0;
        const int comes_by = kind != PION_FFMPEG_JOIN_PUSH ? 0 : is_last ? -at : side - edge;
        const int goes_by = kind != PION_FFMPEG_JOIN_PUSH ? 0 : is_last ? edge : -edge;
        for (int y = 0; y < h; y++) {
            uint8_t *row = to->data[plane] + (ptrdiff_t)y * to->linesize[plane];
            if (kind == PION_FFMPEG_JOIN_DISSOLVE) {
                mix_row(row, goes->data[plane] + (ptrdiff_t)y * goes->linesize[plane], comes->data[plane] + (ptrdiff_t)y * comes->linesize[plane], share, w);
            } else if (kind == PION_FFMPEG_JOIN_COLOUR) {
                tint_row(row, f->data[plane] + (ptrdiff_t)y * f->linesize[plane], value, share, w);
            } else if (upright) {
                const int is_in = y >= at && y < at + edge;
                const AVFrame *of = is_in ? comes : goes;
                memcpy(row, of->data[plane] + (ptrdiff_t)(y + (is_in ? comes_by : goes_by)) * of->linesize[plane], (size_t)w);
            } else {
                const uint8_t *in = comes->data[plane] + (ptrdiff_t)y * comes->linesize[plane];
                const uint8_t *out = goes->data[plane] + (ptrdiff_t)y * goes->linesize[plane];
                const int rest = is_last ? 0 : edge;
                memcpy(row + at, in + at + comes_by, (size_t)edge);
                memcpy(row + rest, out + rest + goes_by, (size_t)(w - edge));
            }
        }
    }
    av_frame_unref(j->held);
    av_frame_move_ref(j->held, to);
    av_frame_free(&to);
    return 0;
}

static void cover_row(uint8_t *restrict to, const uint8_t *restrict over, const uint8_t *restrict much, int n) {
    for (int i = 0; i < n; i++) {
        const uint16_t v = (uint16_t)(to[i] * (255 - much[i]) + over[i] * much[i] + 128);
        to[i] = (uint8_t)((uint16_t)(v + (v >> 8)) >> 8);
    }
}

// As the `fade` filter does.
static void dim_row(uint8_t *row, int light, int black, int n) {
    const int rest = (black << 16) - black * light + 32768;
    for (int i = 0; i < n; i++) {
        row[i] = (uint8_t)((row[i] * light + rest) >> 16);
    }
}

// How much of a pixel lies within `at`, given in those of the picture, and its corners, in a plane whose pixels are `1 << sub` of the
// picture's: by how far its middle is from the edge.
static void make_mask(uint8_t *to, int width, int height, int sub, rect_t at, double radius, int opacity) {
    const double unit = 1 << sub, r = radius / unit;
    const double left = at.x / unit, top = at.y / unit, right = (at.x + at.width) / unit, bottom = (at.y + at.height) / unit;
    // All beyond these is nothing or as far within as the row is.
    const double inner = FFMAX(0, r - 0.5), outer = r + 0.5;
    const uint8_t *plain = NULL; // a row without a corner of which all is there from the top to the bottom
    for (int y = 0; y < height; y++, to += width) {
        const double in_y = FFMIN(y + 0.5 - top, bottom - y - 0.5), down = FFMAX(0, r - in_y);
        const int is_plain = down == 0 && in_y >= 0.5;
        if (is_plain && plain != NULL) {
            memcpy(to, plain, (size_t)width);
            continue;
        }
        const double of_row = av_clipd(in_y + 0.5, 0, 1);
        for (int x = 0; x < width; x++) {
            const double in_x = FFMIN(x + 0.5 - left, right - x - 0.5), across = FFMAX(0, r - in_x);
            double is_in = of_row * av_clipd(in_x + 0.5, 0, 1);
            if (down > 0 && across > 0) {
                const double far = down * down + across * across;
                // (never more than without a corner, as it would be with hardly any)
                is_in = FFMIN(is_in, far <= inner * inner ? 1 : far >= outer * outer ? 0 : av_clipd(r - sqrt(far) + 0.5, 0, 1));
            }
            to[x] = (uint8_t)lrint(opacity * is_in);
        }
        plain = is_plain ? to : plain;
    }
}

// Lays `above` on `held`, see job_cover.
static int cover_held(job_t *j) {
    const int64_t *cells = j->cover;
    const int x = (int)cells[PION_FFMPEG_COVER_X], y = (int)cells[PION_FFMPEG_COVER_Y];
    const int width = (int)cells[PION_FFMPEG_COVER_WIDTH], height = (int)cells[PION_FFMPEG_COVER_HEIGHT];
    const int radius = (int)cells[PION_FFMPEG_COVER_RADIUS], opacity = (int)cells[PION_FFMPEG_COVER_OPACITY];
    const int light = (int)cells[PION_FFMPEG_COVER_LIGHT];
    const int64_t *place = cells + PION_FFMPEG_COVER_PLACE_X;
    const int is_whole = place[2] == 0;
    const rect_t at = is_whole ? (rect_t){0, 0, width, height}
                               : (rect_t){(double)place[0] / 65536, (double)place[1] / 65536, (double)place[2] / 65536, (double)place[3] / 65536};
    AVFrame *f = j->held, *over = j->above;
    if (over->width != width || over->height != height || over->format != AV_PIX_FMT_YUV420P || f->format != AV_PIX_FMT_YUV420P ||
        x + width > f->width || y + height > f->height) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    const size_t luma = (size_t)width * (size_t)height;
    const int64_t of[8] = {width, height, radius, opacity, place[0], place[1], place[2], place[3]};
    if (j->mask == NULL || memcmp(j->mask_of, of, sizeof(of)) != 0) {
        if (j->mask == NULL || j->mask_of[0] != width || j->mask_of[1] != height) {
            av_freep(&j->mask);
            j->mask = av_malloc(luma + luma / 4);
        }
        if (j->mask == NULL) {
            return AVERROR(ENOMEM);
        }
        make_mask(j->mask, width, height, 0, at, radius / 256.0, opacity);
        make_mask(j->mask + luma, width / 2, height / 2, 1, at, radius / 256.0, opacity);
        memcpy(j->mask_of, of, sizeof(of));
    }
    int rc = to_matrix(over, f->colorspace);
    if (rc >= 0) {
        rc = av_frame_make_writable(f); // one that is shown again shares its memory with the one before
    }
    // It may be laid on again, with another light.
    uint8_t *dimmed = rc >= 0 && light < 65536 ? av_malloc((size_t)width) : NULL;
    if (rc < 0 || (light < 65536 && dimmed == NULL)) {
        return rc < 0 ? rc : AVERROR(ENOMEM);
    }
    for (int plane = 0; plane < 3; plane++) {
        const int half = plane > 0, w = width >> half, h = height >> half;
        const uint8_t *mask = half ? j->mask + luma : j->mask;
        const int round = (radius + (256 << half) - 1) / (256 << half); // the rows that have a corner
        // The rows and columns that have anything of it.
        const double unit = 1 << half;
        const int top = av_clip((int)floor(at.y / unit), 0, h), bottom = av_clip((int)ceil((at.y + at.height) / unit), top, h);
        const int left = av_clip((int)floor(at.x / unit), 0, w), n = av_clip((int)ceil((at.x + at.width) / unit), left, w) - left;
        for (int i = top; i < bottom; i++) {
            uint8_t *to = f->data[plane] + (ptrdiff_t)((y >> half) + i) * f->linesize[plane] + (x >> half) + left;
            const uint8_t *from = over->data[plane] + (ptrdiff_t)i * over->linesize[plane] + left;
            if (dimmed != NULL) {
                memcpy(dimmed, from, (size_t)n);
                dim_row(dimmed, light, half ? 128 : 16, n);
                from = dimmed;
            }
            if (is_whole && opacity == 255 && i >= round && i < h - round) {
                memcpy(to, from, (size_t)n);
            } else {
                cover_row(to, from, mask + (size_t)i * w + left, n);
            }
        }
    }
    av_free(dimmed);
    return 0;
}

// Keeps an overlay until its time comes. Thousands are given in the order in which they begin, but maybe behind others that begin
// later than all of them: so its place is looked for from the one before it on.
static void overlay_wait(job_t *j, overlay_t *o) {
    overlay_t **at = j->coming_put != NULL && j->coming_put->from_us <= o->from_us ? &j->coming_put->next : &j->coming;
    while (*at != NULL && (*at)->from_us <= o->from_us) {
        at = &(*at)->next;
    }
    o->next = *at;
    *at = o;
    j->coming_put = o;
}

// Those that begin by `us` are looked at for each picture from now on, each above all that were given before it. Thousands may begin with
// one picture: the place of each is looked for from the one before it on, as in `overlay_wait`.
static void overlays_begin(job_t *j, int64_t us) {
    overlay_t *put = NULL;
    while (j->coming != NULL && j->coming->from_us <= us) {
        overlay_t *o = j->coming;
        j->coming = o->next;
        if (j->coming_put == o) {
            j->coming_put = NULL;
        }
        overlay_t **at = put != NULL && put->nth < o->nth ? &put->next : &j->overlays;
        while (*at != NULL && (*at)->nth < o->nth) {
            at = &(*at)->next;
        }
        o->next = *at;
        *at = o;
        put = o;
    }
}

// The next picture of the output into `j->out`, as `pull_joined` says, with the overlays that are seen at its time.
static int pull_video(job_t *j) {
    AVFrame *f = j->out;
    int rc = pull_joined(j);
    if (rc != 1 || (j->overlays == NULL && j->coming == NULL)) {
        return rc;
    }
    const int64_t us = av_rescale_q(f->pts, av_buffersink_get_time_base(j->video.sink), US);
    overlays_begin(j, us);
    int is_mine = 0; // a picture that is shown again shares its memory with the one before
    for (overlay_t **at = &j->overlays; *at != NULL;) {
        overlay_t *o = *at;
        if (us >= o->until_us) { // the pictures only go on
            *at = o->next;
            overlay_free(o);
            continue;
        }
        at = &o->next;
        if (f->format != AV_PIX_FMT_YUV420P || f->width < j->width || f->height < j->height) {
            return PION_FFMPEG_E_BAD_ARG; // the filters do not end in the pictures of the output
        }
        const int64_t number = number_shown(j, f);
        const int share = overlay_share(o, number);
        if (share == 0) {
            continue;
        }
        rc = overlay_ready(o, number, j->width, j->height, j->bt709);
        if (rc >= 0 && !is_mine) {
            rc = av_frame_make_writable(f);
            is_mine = 1;
        }
        if (rc < 0) {
            return rc;
        }
        overlay_lay(o, f, share);
    }
    return 1;
}

// Encodes what the video filters give, when FFmpeg is the encoder.
static int drain_video(job_t *j) {
    encoder_t *e = &j->w->video;
    while (!j->encode && j->video_index >= 0) {
        int rc = pull_video(j);
        if (rc <= 0) {
            return rc == AVERROR_EOF ? 0 : rc;
        }
        int64_t pts = av_rescale_q(j->out->pts, av_buffersink_get_time_base(j->video.sink), e->ctx->time_base);
        if (pts >= e->next_pts) {
            j->out->pts = pts;
            j->out->pict_type = AV_PICTURE_TYPE_NONE; // else the encoder repeats the source's choice
            e->next_pts = pts + 1;
            j->video_frames_in++;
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
    while (!j->preview && !j->mix && !j->encode_audio && j->sounds) {
        AVFrame *f = j->sound; // the reader's may hold sound that waits for silence to go first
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

static inline four_t within(four_t x) {
    return between(x, 0, 1);
}

static inline four_t root_of(four_t x) {
    return (four_t){sqrtf(x[0]), sqrtf(x[1]), sqrtf(x[2]), sqrtf(x[3])};
}

// The curve of sRGB both ways, by which browsers go for BT.709 too when they change its primaries. Neither is a tenth of a
// step of 8 bits off.
static inline four_t to_light(four_t x) {
    x = within(x);
    const four_t power = 0.0010104583f + x * (0.030155769f + x * (0.53885066f + x * (0.61140634f + x * (-0.24118758f + x * 0.059785305f))));
    return either(x <= four(0.04045f), x * (1 / 12.92f), power);
}

static inline four_t to_signal(four_t x) {
    x = within(x);
    const four_t root = root_of(root_of(x));
    const four_t power = -0.06461096f + root * (0.1961322f + root * (1.122689f + root * (-0.3355079f + root * 0.08133164f)));
    return either(x <= four(0.0031308f), 12.92f * x, power);
}

// How a picture gets from the primaries of P3, BT.2020 or BT.601's Europe to BT.709, its matrix too. Worked out for each
// pixel (`tinted`) that takes longer than all the rest of an export. But what is added to a colour hardly differs from that
// of the next. So it is kept for the corners of cubes, of eight steps of U, V and Y each, and what lies between is mixed. Where
// that would be off by more than `TINT_OFF`, as where BT.709 has no colour and it is cut off, it is worked out after all.
#define TINT_OFF 0.6f
#define TINT_CUBES (32 * 32 * 32)
typedef int16_t eight_t __attribute__((vector_size(16)));
enum { CUBE_NEW, CUBE_MIXED, CUBE_EXACT }; // new: not looked at yet, as most never are
typedef struct tint {
    enum AVColorPrimaries primaries;
    enum AVColorSpace matrix;
    float light[9];                        // from red, green and blue in their light to those of BT.709
    float red_v, green_u, green_v, blue_u; // the matrix
    uint8_t kind[TINT_CUBES];              // of each cube: 1024 * U + 32 * V + Y, each in eighths
    // In eighths of a step for each corner of U and V: added to Y, U and V (and nothing) at the lower end of Y, and at the upper.
    eight_t added[TINT_CUBES][4];
    eight_t weights[64][4]; // of the corners, by the last three bits of U and V; 64 together
    int16_t *rows;          // see `tint_rows`
    unsigned room;
} tint_t;

static void tint_free(tint_t **t) {
    if (*t != NULL) {
        av_free((*t)->rows);
        av_freep(t);
    }
}

// Four pixels, as Y, U and V in steps of 8 bits: what they are in BT.709.
static inline void tinted(const tint_t *t, four_t y, four_t u, four_t v, four_t out[3]) {
    const float *m = t->light;
    y = (y - 16) * (1 / 219.f);
    u = (u - 128) * (1 / 224.f);
    v = (v - 128) * (1 / 224.f);
    const four_t r = to_light(y + t->red_v * v), g = to_light(y + t->green_u * u + t->green_v * v), b = to_light(y + t->blue_u * u);
    const four_t red = to_signal(m[0] * r + m[1] * g + m[2] * b);
    const four_t green = to_signal(m[3] * r + m[4] * g + m[5] * b);
    const four_t blue = to_signal(m[6] * r + m[7] * g + m[8] * b);
    y = 0.2126f * red + 0.7152f * green + 0.0722f * blue;
    out[0] = 16 + 219 * y;
    out[1] = 128 + (224 / 1.8556f) * (blue - y);
    out[2] = 128 + (224 / 1.5748f) * (red - y);
}

// What is added for that U and V, in 512ths, at both ends of Y as in `added`.
static inline eight_t mixed(const tint_t *t, int cube, int within_uv) {
    const eight_t *at = t->added[cube], *by = t->weights[within_uv];
    return at[0] * by[0] + at[1] * by[1] + at[2] * by[2] + at[3] * by[3];
}

// Works out the corners of a cube, and whether what lies between them is good enough at twelve points in it. The limits are
// those of 16 bits, here and in `tint_rows`.
static int fill_cube(tint_t *t, int cube) {
    const float u = (float)(8 * (cube >> 10)), v = (float)(8 * (cube >> 5 & 31)), y = (float)(8 * (cube & 31));
    const four_t us = {u, u, u + 8, u + 8}, vs = {v, v + 8, v, v + 8};
    four_t one[3];
    t->kind[cube] = CUBE_EXACT;
    for (int end = 0; end < 2; end++) {
        tinted(t, four(y + (float)(8 * end)), us, vs, one);
        for (int i = 0; i < 4; i++) {
            const float more[4] = {one[0][i] - y - (float)(8 * end), one[1][i] - us[i], one[2][i] - vs[i], 0};
            if (fabsf(more[0]) > 40 || fabsf(more[1]) > 63 || fabsf(more[2]) > 63) {
                return CUBE_EXACT;
            }
            for (int n = 0; n < 4; n++) {
                t->added[cube][i][4 * end + n] = (int16_t)lrintf(8 * more[n]);
            }
        }
    }
    for (int i = 0; i < 4; i++) {
        if (abs(t->added[cube][i][4] - t->added[cube][i][0]) > 120) {
            return CUBE_EXACT;
        }
    }
    static const int US[4] = {2, 6, 2, 6}, VS[4] = {2, 2, 6, 6}, YS[3] = {1, 4, 7};
    for (int k = 0; k < 3; k++) {
        tinted(t, four(y + (float)YS[k]), (four_t){2, 6, 2, 6} + u, (four_t){2, 2, 6, 6} + v, one);
        for (int i = 0; i < 4; i++) {
            const eight_t more = mixed(t, cube, 8 * US[i] + VS[i]);
            const float from[3] = {y + (float)YS[k], u + (float)US[i], v + (float)VS[i]};
            for (int n = 0; n < 3; n++) {
                const float got = from[n] + (float)(more[n] * (8 - YS[k]) + more[n + 4] * YS[k]) / 4096;
                if (fabsf(got - one[n][i]) > TINT_OFF) {
                    return CUBE_EXACT;
                }
            }
        }
    }
    return t->kind[cube] = CUBE_MIXED;
}

// `out` is `kept` as well, for the pictures that follow. `out` NULL and no error: nothing is to be changed.
static int tint_for(tint_t **kept, enum AVColorPrimaries primaries, enum AVColorSpace matrix, int width, tint_t **out) {
    const float *light = light_to_709(primaries);
    const AVLumaCoefficients *from = is_matrix(matrix) ? av_csp_luma_coeffs_from_avcsp(matrix) : NULL;
    *out = NULL;
    if (light == NULL || from == NULL) {
        return 0;
    }
    if (*kept == NULL) {
        if ((*kept = av_mallocz(sizeof(**kept))) == NULL) {
            return AVERROR(ENOMEM);
        }
        for (int i = 0; i < 64; i++) {
            const int u = i >> 3, v = i & 7, of[4] = {(8 - u) * (8 - v), (8 - u) * v, u * (8 - v), u * v};
            for (int n = 0; n < 4 * 8; n++) {
                (*kept)->weights[i][n / 8][n % 8] = (int16_t)of[n / 8];
            }
        }
    }
    tint_t *t = *kept;
    av_fast_malloc(&t->rows, &t->room, 10 * (size_t)width * sizeof(*t->rows));
    if (t->rows == NULL) {
        return AVERROR(ENOMEM);
    }
    *out = t;
    if (t->primaries == primaries && t->matrix == matrix) {
        return 0; // never so for one that is new: no picture has primaries of number 0
    }
    const float kr = (float)av_q2d(from->cr), kg = (float)av_q2d(from->cg), kb = (float)av_q2d(from->cb);
    t->primaries = primaries;
    t->matrix = matrix;
    memcpy(t->light, light, sizeof(t->light));
    t->red_v = 2 * (1 - kr);
    t->blue_u = 2 * (1 - kb);
    t->green_u = -kb * t->blue_u / kg;
    t->green_v = -kr * t->red_v / kg;
    memset(t->kind, CUBE_NEW, sizeof(t->kind));
    return 0;
}

// One of two rows that share their colours: what is added at the lower end of the cube, and the rest by how far up Y is.
static void tint_light(uint8_t *restrict row, const int16_t *restrict sum, const int16_t *restrict low, const int16_t *restrict high, int cw) {
    for (int x = 0; x < cw; x++) {
        const int16_t base = (int16_t)(((low[x] + 4) >> 3) * 8 + 256), slope = (int16_t)((high[x] - low[x] + 4) >> 3), from = (int16_t)((sum[x] >> 5) * 8);
        const int16_t left = (int16_t)(row[2 * x] - from), right = (int16_t)(row[2 * x + 1] - from);
        row[2 * x] = (uint8_t)(row[2 * x] + ((int16_t)(base + slope * left) >> 9));
        row[2 * x + 1] = (uint8_t)(row[2 * x + 1] + ((int16_t)(base + slope * right) >> 9));
    }
}

static void tint_colour(uint8_t *restrict row, const int16_t *restrict sum, const int16_t *restrict low, const int16_t *restrict high, int cw) {
    for (int x = 0; x < cw; x++) {
        row[x] = (uint8_t)(row[x] + ((low[x] * 32 + (high[x] - low[x]) * (sum[x] & 31) + 8192) >> 14));
    }
}

// Two rows, `y` and `below`, and the `cw` colours that they share. All that can be is done for many at once, by the compiler.
static void tint_rows(tint_t *t, uint8_t *restrict y, uint8_t *restrict below, uint8_t *restrict pu, uint8_t *restrict pv, int cw) {
    int16_t *restrict sum = t->rows, *restrict is_far = sum + cw, *restrict cube = is_far + cw, *restrict within_uv = cube + cw;
    int16_t *restrict low = within_uv + cw, *restrict high = low + cw;                                      // of Y
    int16_t *restrict low_u = high + cw, *restrict high_u = low_u + cw, *restrict low_v = high_u + cw, *restrict high_v = low_v + cw;
    for (int x = 0; x < cw; x++) {
        const int16_t a = y[2 * x], b = y[2 * x + 1], c = below[2 * x], d = below[2 * x + 1];
        const int16_t least = FFMIN(FFMIN(a, b), FFMIN(c, d)), most = FFMAX(FFMAX(a, b), FFMAX(c, d));
        sum[x] = (int16_t)(a + b + c + d);
        // Some beyond the cube by more than half a one, where the straight line no longer goes for them.
        const int16_t from = (int16_t)((sum[x] >> 5) * 8);
        is_far[x] = least < from - 4 || most >= from + 12;
    }
    for (int x = 0; x < cw; x++) {
        cube[x] = (int16_t)((pu[x] >> 3) << 10 | (pv[x] >> 3) << 5 | sum[x] >> 5);
        within_uv[x] = (int16_t)((pu[x] & 7) << 3 | (pv[x] & 7));
    }
    for (int x = 0; x < cw; x++) {
        int kind = t->kind[cube[x]];
        if (kind == CUBE_NEW) {
            kind = fill_cube(t, cube[x]);
        }
        is_far[x] |= kind == CUBE_EXACT;
        const eight_t more = is_far[x] ? (eight_t){0} : mixed(t, cube[x], within_uv[x]);
        low[x] = more[0];
        low_u[x] = more[1];
        low_v[x] = more[2];
        high[x] = more[4];
        high_u[x] = more[5];
        high_v[x] = more[6];
    }
    tint_light(y, sum, low, high, cw);
    tint_light(below, sum, low, high, cw);
    tint_colour(pu, sum, low_u, high_u, cw);
    tint_colour(pv, sum, low_v, high_v, cw);
    uint64_t last = UINT64_MAX; // the same again needs no work: black bars, or all that is of one colour
    uint8_t made[6] = {0};
    for (int x = 0; x < cw; x++) {
        if (!is_far[x]) {
            continue;
        }
        uint8_t *upper = y + 2 * x, *lower = below + 2 * x; // as they were: nothing was added to them
        const uint64_t now = upper[0] | upper[1] << 8 | lower[0] << 16 | (uint64_t)lower[1] << 24 | (uint64_t)pu[x] << 32 | (uint64_t)pv[x] << 40;
        if (now != last) {
            four_t one[3];
            tinted(t, (four_t){upper[0], upper[1], lower[0], lower[1]}, four(pu[x]), four(pv[x]), one);
            for (int i = 0; i < 4; i++) {
                made[i] = (uint8_t)(int)(one[0][i] + 0.5f);
            }
            for (int i = 1; i < 3; i++) {
                made[3 + i] = (uint8_t)(int)((one[i][0] + one[i][1] + one[i][2] + one[i][3]) / 4 + 0.5f);
            }
            last = now;
        }
        memcpy(upper, made, 2);
        memcpy(lower, made + 2, 2);
        pu[x] = made[4];
        pv[x] = made[5];
    }
}

// Turns yuv420p in studio range into BT.709, primaries and matrix, as browsers do it: what that has no colour for is cut off.
static int to_primaries(job_t *j, AVFrame *f) {
    if (f->format != AV_PIX_FMT_YUV420P || f->color_range != AVCOL_RANGE_MPEG || (f->width | f->height) % 2 != 0) {
        return 0;
    }
    tint_t *t;
    int rc = tint_for(&j->tint, f->color_primaries, f->colorspace, f->width / 2, &t);
    if (rc < 0 || t == NULL || (rc = av_frame_make_writable(f)) < 0) {
        return rc;
    }
    for (int y = 0; y < f->height / 2; y++) {
        uint8_t *upper = f->data[0] + 2 * y * f->linesize[0];
        tint_rows(t, upper, upper + f->linesize[0], f->data[1] + y * f->linesize[1], f->data[2] + y * f->linesize[2], f->width / 2);
    }
    f->colorspace = AVCOL_SPC_BT709;
    f->color_primaries = AVCOL_PRI_BT709;
    return 0;
}

// Gives a picture of the part, with its time in the output, to the filters that see all of it.
static int feed_video(job_t *j, AVFrame *f) {
    f->time_base = US;
    int rc = j->preview && !j->joined && !j->force_matrix ? 0 : to_matrix(f, j->bt709 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M);
    if (rc >= 0 && j->video.graph == NULL) {
        // Whatever the filters do, what comes out is what the output says it is. A preview says it of each picture:
        // there the matrix of the file stays, so that colours change in the one in which an export changes them.
        int bt709 = j->bt709;
        if (j->preview && !j->joined && !j->force_matrix && is_yuv(f->format) &&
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
    return rc < 0 || j->is_shaping ? rc : drain_video(j); // which is what asked for this one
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

// Has the graph of `c` ready for a picture.
static int chain_ready(chain_t *c, const AVFrame *f) {
    if (c->graph != NULL && !chain_fits(c, f)) {
        chain_reset(c); // it keeps no picture back: each one came out before the next went in
    }
    return c->graph == NULL ? chain_open(c, f, 1, "", "") : 0;
}

// Takes a picture through the filters of `c`, and gives all that comes out to `next`.
static int through(job_t *j, chain_t *c, AVFrame *f, int (*next)(job_t *, AVFrame *)) {
    if (c->text[0] == 0) {
        return next(j, f);
    }
    int rc = chain_ready(c, f);
    if (rc >= 0) {
        rc = av_buffersrc_add_frame_flags(c->src, f, AV_BUFFERSRC_FLAG_PUSH);
    }
    while (rc >= 0) {
        rc = chain_pull(c, f);
        if (rc <= 0) {
            break;
        }
        f->pts = av_rescale_q(f->pts, av_buffersink_get_time_base(c->sink), US);
        f->time_base = US;
        rc = next(j, f);
        av_frame_unref(f);
    }
    return rc;
}

// Changes the colours of a picture that has the size and the shape of the result. Those of joined files are BT.709 by
// then, as in a preview: in another matrix the same change gives other colours.
static int colour_video(job_t *j, AVFrame *f) {
    if (j->joined && is_yuv(f->format) && !is_matrix(f->colorspace)) {
        f->colorspace = AVCOL_SPC_SMPTE170M; // swscale made it of RGB, always by this one, and does not say so
    }
    int rc = j->joined ? to_primaries(j, f) : 0;
    if (rc >= 0 && j->joined) {
        rc = to_matrix(f, AVCOL_SPC_BT709);
    }
    return rc < 0 ? rc : through(j, &j->part_colours, f, feed_video);
}

// Has the filters that only `part` goes through ready for its pictures. Where a text stays the same its graph goes on,
// unless the file is another: it may go by more than what `chain_fits` looks at.
static void use_part(job_t *j, int part) {
    if (j->filtering == part) {
        return;
    }
    const int64_t *p = j->parts + (size_t)part * PION_FFMPEG_PART_CELLS;
    const int same_file = j->filtering >= 0 && j->parts[(size_t)j->filtering * PION_FFMPEG_PART_CELLS + 6] == p[6];
    chain_t *all[3] = {&j->part_video, &j->part_view, &j->part_colours};
    const int64_t texts[3] = {p[4], p[10], p[7]};
    for (int i = 0; i < 3; i++) {
        if (all[i]->text != j->part_texts[texts[i]] || (!same_file && all[i] != &j->part_colours)) {
            chain_reset(all[i]);
            all[i]->text = j->part_texts[texts[i]];
        }
    }
    j->filtering = part;
}

// The first frame of a picture that begins at `us` of the output, as the `fps` filter counts them.
static int64_t frame_at(const job_t *j, int64_t us) {
    return av_rescale_q_rnd(us + j->later_us, US, av_inv_q(j->fps), AV_ROUND_NEAR_INF);
}

// Like eof_action=pass in videoFilters, keep frame zero at the end of a very short edit.
static int64_t frames_through_part(const job_t *j, int64_t us) {
    const int64_t end = frame_at(j, us);
    return j->part + 1 == j->n_parts ? FFMAX(end, 1) : end;
}

// The first piece that is seen in frame `number` or behind it, or NULL.
static const piece_t *piece_from(const job_t *j, int64_t number) {
    int from = 0, until = j->n_pieces;
    while (from < until) {
        const int middle = from + (until - from) / 2;
        if (j->pieces[middle].end > number) {
            until = middle;
        } else {
            from = middle + 1;
        }
    }
    return from < j->n_pieces ? &j->pieces[from] : NULL;
}

// Tells the filters of our own in `c` which piece of the frame they make.
static int tell_piece(const chain_t *c, const piece_t *p) {
    for (unsigned i = 0; i < c->graph->nb_filters; i++) {
        AVFilterContext *f = c->graph->filters[i];
        view_t *view = strcmp(f->filter->name, "view") == 0 ? f->priv : NULL;
        behind_t *behind = strcmp(f->filter->name, "behind") == 0 ? f->priv : NULL;
        if (view != NULL && (view->on.width > 0) == (p->on.width > 0)) {
            view->from = p->at;
            view->on = p->on;
        } else if (view != NULL || (behind != NULL && p->on.width > 0)) {
            return PION_FFMPEG_E_BAD_ARG; // it was made for the other kind
        }
        seen_t *seen = p->on.width > 0 ? NULL : view != NULL ? &view->seen : behind != NULL ? &behind->seen : NULL;
        if (seen != NULL) {
            seen->x = p->at.x;
            seen->y = p->at.y;
            seen->width = p->at.width;
        }
    }
    return 0;
}

// The picture that came last is seen up to frame `end`, if that was not known.
static void end_shown(job_t *j, int64_t end) {
    for (shown_t *s = j->shown; s != NULL; s = s->after) {
        s->end = s->end == INT64_MAX ? FFMAX(s->next, end) : s->end;
    }
}

// Makes the next frames of the first picture that waits, all that show the same of it: 1, or 0 where that cannot be yet. It is
// only done as frames are asked for: each has memory of its own, and a picture can stay for minutes.
static int shape_next(job_t *j) {
    while (j->shown != NULL && j->shown->next >= j->shown->end) {
        drop_shown(j);
    }
    shown_t *s = j->shown;
    if (s == NULL && j->close_us != INT64_MAX) {
        const int64_t us = j->close_us;
        j->close_us = INT64_MAX;
        const int rc = chain_close(&j->video, us);
        return rc < 0 ? rc : 1;
    }
    if (s == NULL || s->end == INT64_MAX) {
        return 0;
    }
    // In the place of those that are left out the `fps` filter gives the picture before them, or at the very start the one behind
    // them, once it has one more: so it may not have given all of the last ones yet.
    const int64_t next = FFMAX(s->next, FFMIN(j->due, s->end - 1));
    if (next > s->next) {
        j->left_from = j->n_filtered < j->left_until ? j->left_from : s->next;
        j->left_until = next;
    }
    s->next = next;
    const piece_t *p = piece_from(j, s->next);
    const int is_near = p != NULL && p->first <= s->next;
    const int64_t end = p == NULL ? s->end : FFMIN(s->end, is_near ? p->end : p->first);
    AVFrame *f = j->shaped;
    int rc = 0;
    if (end < s->end) {
        rc = av_frame_ref(f, s->f);
    } else {
        av_frame_move_ref(f, s->f); // so that it can be changed in its place
    }
    f->pts = av_rescale_q(s->next, av_inv_q(j->fps), US);
    s->next = end;
    use_part(j, s->part);
    chain_t *c = is_near ? &j->part_view : &j->part_video;
    if (rc >= 0 && is_near && (rc = chain_ready(c, f)) >= 0) {
        rc = tell_piece(c, p);
    }
    if (rc >= 0) {
        j->is_shaping = 1;
        rc = through(j, c, f, colour_video);
        j->is_shaping = 0;
    }
    av_frame_unref(f);
    return rc < 0 ? rc : 1;
}

// Takes a picture of the current part, with its time in the output, through the filters of that; or lets it wait until the
// next one says up to which frame it is shown, where only a piece is seen from there on.
static int shape_video(job_t *j, AVFrame *f) {
    int64_t first = 0;
    int is_near = 0;
    if (j->n_pieces > 0) {
        first = frame_at(j, f->pts);
        const piece_t *p = piece_from(j, first);
        is_near = p != NULL && p->first < frames_through_part(j, part_end(j));
        end_shown(j, first);
    }
    if (!is_near && j->shown == NULL) {
        use_part(j, j->part);
        return through(j, &j->part_video, f, colour_video);
    }
    shown_t *s = calloc(1, sizeof(*s));
    if (s == NULL || (s->f = av_frame_alloc()) == NULL) {
        free(s);
        return AVERROR(ENOMEM);
    }
    av_frame_move_ref(s->f, f);
    s->part = j->part;
    s->next = first;
    s->end = is_near ? INT64_MAX : first + 1; // the filters show it for longer by themselves
    shown_t **last = &j->shown;
    while (*last != NULL) {
        last = &(*last)->after;
    }
    *last = s;
    return drain_video(j);
}

// Nothing is shown from `us` of the output on.
static int end_video(job_t *j, int64_t us) {
    if (j->shown == NULL) {
        return chain_close(&j->video, us);
    }
    end_shown(j, frames_through_part(j, us));
    j->close_us = us;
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
    if (j->old_sps_len && !j->decode) {
        full = 0; // the software decoder opened with the original headers
    }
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
    if (rc >= 0) {
        rc = hide(&j->hider, f, j->input, f->best_effort_timestamp, f->pkt_dts);
    }
    if (rc < 0) {
        return rc;
    }
    f->pts = j->offset_us + sped(j, pts - j->start_us);
    f->duration = sped(j, dur);
    f->time_base = US;
    return shape_video(j, f);
}

// When the picture of a packet begins, in its file.
static int64_t shown_from(const job_t *j, const AVPacket *p) {
    int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
    return ts == AV_NOPTS_VALUE ? j->from_us : clamp_us(rel_us(j->r, j->r->fmt->streams[p->stream_index], ts));
}

// The picture that begins at `us` may never come. Of those that lead up to the part only the last is on screen where it begins: what
// is kept is not that one if it began before this one, and is not shown in its place.
static void miss_video(job_t *j, int64_t us) {
    if (us <= j->from_us) {
        j->missed_us = FFMAX(j->missed_us, us);
    }
    if (j->before->buf[0] != NULL && j->before_us < j->missed_us) {
        av_frame_unref(j->before);
    }
    if (j->newest != NULL && j->newest->buf[0] != NULL && j->newest_us < j->missed_us) {
        av_frame_unref(j->newest);
    }
    j->begun = 1;
    j->pushed = 1;
}

// Does not decode the picture of `p`: the decoder goes on with a key picture.
static void skip_video(job_t *j, const AVPacket *p) {
    j->skip |= SKIPPED_PACKET;
    miss_video(j, shown_from(j, p));
}

// The picture that `push_video` keeps becomes the first of the part, if there is one.
static int show_before(job_t *j) {
    if (j->before->buf[0] == NULL) {
        return 0;
    }
    if (j->before->best_effort_timestamp > j->from_us) {
        j->before->best_effort_timestamp = 0; // the first of all, which is on screen from the start of its file on
    }
    j->shows = 1;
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

// Leaves a picture out when the next one is late too: the filters take most of the time. But for the second one of a part, without which
// they do not give the first.
static int offer_video(job_t *j, AVFrame *f, int64_t pts, int64_t dur) {
    int64_t at = j->offset_us + sped(j, pts - j->start_us);
    const int is_second = j->shows == 1;
    j->shows = 2;
    if (at <= j->late_us && !is_second) {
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
// picture stays, and what it says can be wrong. Where it was missed, the first one of the part stands in for it.
static int push_video(job_t *j, AVFrame *f, int64_t pts, int64_t dur) {
    forget_light(f);
    if (j->video.closed || j->close_us != INT64_MAX) {
        return 0;
    }
    if (j->near_ok) {
        j->near_ok = 0;
        j->begun = 1;
        j->pushed = 1;
        j->shows = 1;
        j->video_over = 1;
        return show_video(j, f, j->start_us, 1);
    }
    if (pts < j->missed_us) {
        return 0;
    }
    if (j->pushed && pts >= j->until_us) {
        return show_before(j);
    }
    if (pts < j->from_us || !j->pushed || (pts == j->from_us && j->from_us > j->start_us)) {
        j->begun = 1;
        j->pushed = 1;
        j->before_us = pts;
        av_frame_unref(j->before);
        av_frame_move_ref(j->before, f);
        // At the cut, or a little behind it: the filters let one that begins by `from_us` as well take its place.
        return pts >= j->start_us - CUT_NEAR_US && pts <= j->from_us + CUT_NEAR_US ? show_before(j) : 0;
    }
    if (pts == j->from_us) {
        av_frame_unref(j->before);
    }
    int rc = show_before(j);
    if (rc < 0) {
        return rc;
    }
    if (j->shows) {
        return offer_video(j, f, pts, dur);
    }
    j->shows = 1;
    return pts > j->from_us ? show_video(j, f, j->start_us, 1) : show_video(j, f, pts, dur);
}

// The picture that came last goes on: the next one of its file begins at `next_us`. From when until when it is on screen there it
// carries along in two numbers of its own that nothing else needs any more, for whoever paints its covers.
static int pass_video(job_t *j, int64_t next_us) {
    if (j->newest == NULL || j->newest->buf[0] == NULL) {
        return 0;
    }
    j->newest->best_effort_timestamp = j->newest_us;
    j->newest->pkt_dts = FFMAX(next_us, j->newest_us + 1);
    int rc = push_video(j, j->newest, j->newest_us, j->newest_dur);
    av_frame_unref(j->newest);
    return rc;
}

// When the picture after the one of `us` begins, which is the last of a part. That may begin behind the part itself, as the first of all
// does where a part is over before it: then it is the first of those the packets told of.
static int64_t next_after(const job_t *j, int64_t us) {
    return j->after_us[0] > us ? j->after_us[0] : j->after_us[1] > us ? j->after_us[1] : INT64_MAX;
}

// The last one of a part goes on.
static int pass_last(job_t *j) { return pass_video(j, next_after(j, j->newest_us)); }

// Takes on a decoded picture as it comes. With covers each waits for the next one.
static int come_video(job_t *j, AVFrame *f, int64_t pts, int64_t dur) {
    if (j->hider.n == 0) {
        return push_video(j, f, pts, dur);
    }
    if (j->near_ok) { // it stands in for the one that is on screen where the part begins, up to the end that the part names
        f->best_effort_timestamp = pts > j->start_us ? 0 : pts; // see `show_before`
        f->pkt_dts = FFMAX(FFMAX(pts, j->start_us) + HIDE_LONG_US, j->until_us);
        return push_video(j, f, pts, dur);
    }
    if (pts < j->missed_us) {
        return 0;
    }
    int rc = pass_video(j, pts);
    if (rc >= 0) {
        j->begun = 1;
        j->newest_us = pts;
        j->newest_dur = dur;
        av_frame_move_ref(j->newest, f);
    }
    return rc;
}

// Looks when the picture of a packet begins, if that is behind the part.
static void note_after(job_t *j, const AVPacket *p) {
    const AVStream *st = j->r->fmt->streams[p->stream_index];
    if ((p->flags & AV_PKT_FLAG_DISCARD) != 0 || (p->pts == AV_NOPTS_VALUE && p->dts == AV_NOPTS_VALUE)) {
        return;
    }
    int64_t us = clamp_us(rel_us(j->r, st, p->pts != AV_NOPTS_VALUE ? p->pts : p->dts));
    if (us < j->until_us) {
        return;
    }
    us += p->pts != AV_NOPTS_VALUE ? 0 : HIDE_LONG_US; // without its time it is only known that it comes no earlier than it is decoded
    if (us < j->after_us[0]) {
        j->after_us[1] = j->after_us[0];
        j->after_us[0] = us;
    } else if (us > j->after_us[0]) {
        j->after_us[1] = FFMIN(j->after_us[1], us);
    }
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
        if (j->preview || j->mix || j->encode_audio) {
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

static int goes_on(const job_t *j, int i);

// Whether the sound of part `i` is that of the part before it going on in the file, sample after sample: as where a clip is
// only split. There is nothing to put right between them, not even the one sample that times in microseconds may be off by.
static int sound_goes_on(const job_t *j, int i) {
    return goes_on(j, i) && j->speed == 1000000;
}

// Whether the current part plays, with pictures and sound.
static int plays(const job_t *j) { return j->preview && j->sounds && j->video_index >= 0; }

// Whether what follows the sound of the current part is the sound of the next one.
static int has_sound_after(const job_t *j) { return sound_goes_on(j, j->part + 1) && !j->lacks; }

// Gives silence to the filters up to sample `until` of the output, but never beyond the part.
static int feed_silence(job_t *j, int64_t until) {
    if (j->first_sound == NULL) {
        return 0;
    }
    const int rate = j->first_sound->sample_rate;
    int64_t end = av_rescale(part_end(j), rate, 1000000);
    until = until < end ? until : end;
    int rc = 0;
    while (rc >= 0 && j->sound_at < until) {
        AVFrame *f = NULL;
        rc = note_sound(&f, j->first_sound);
        if (rc >= 0) {
            f->nb_samples = (int)FFMIN(until - j->sound_at, FFMAX(rate / 10, 1));
            rc = av_frame_get_buffer(f, 0);
        }
        if (rc >= 0) {
            av_samples_set_silence(f->extended_data, 0, f->nb_samples, f->ch_layout.nb_channels, f->format);
            f->pts = av_rescale(j->sound_at, 1000000, rate);
            j->sound_at += f->nb_samples;
            rc = feed_audio(j, f);
        }
        av_frame_free(&f);
    }
    return rc;
}

// Gives sound of a part to the filters, sample after sample, for at most as long as the pictures: what is missing is
// silent. It begins where the part does, to a hundredth of a second, and behind a hole that `lack_sound` saw right where it says. From
// there on a tenth of a second is no gap yet: the times in a file may lie that far beside its samples, now before and now behind them
// (those of WMA by up to 0.05 s, packet by packet), and silence at each of them would tear the sound to pieces. In slow motion they lie
// further apart.
static int place_audio(job_t *j, AVFrame *f) {
    const int rate = j->first_sound->sample_rate;
    const int begins = j->sound_at <= av_rescale(j->offset_us, rate, 1000000) && !sound_goes_on(j, j->part);
    const int64_t near = j->lacks ? 0 : begins ? rate / 100 : FFMAX(rate / 10, sped(j, rate / 10));
    int64_t at = av_rescale(f->pts, rate, 1000000);
    int rc = at - j->sound_at > near ? feed_silence(j, at) : 0;
    int64_t skip = j->sound_at - at > near ? j->sound_at - at : 0;
    int64_t room = sound_goes_on(j, j->part + 1) ? INT_MAX : av_rescale(part_end(j), rate, 1000000) - j->sound_at;
    int64_t n = FFMIN(f->nb_samples - skip, room);
    if (rc < 0 || n <= 0) {
        return rc;
    }
    cut_samples(f, (int)skip, (int)n);
    f->pts = av_rescale(j->sound_at, 1000000, rate);
    j->sound_at += n;
    j->lacks = 0;
    return feed_audio(j, f);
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
            rc = place_audio(j, f);
        }
        av_frame_unref(f);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

// What the part's own filters still have goes on, and they are ready for another beginning. `end_us` is a time of the file, from where
// the part begins; before_speed says what those of the filters are.
static int end_part_audio(job_t *j, int64_t end_us) {
    int rc = 0;
    if (j->part_audio.graph != NULL) {
        rc = chain_close(&j->part_audio, j->keep_pitch ? sped(j, end_us) : end_us);
        rc = rc < 0 ? rc : drain_part_audio(j);
        chain_reset(&j->part_audio);
    }
    return rc;
}

// Gets sound ready for the filters that change its speed. atempo asks for the time of the first alone, gives that on as it
// came, and counts samples from there: it would close a hole in the sound, and all behind that would be heard too early. So the
// filters end at a hole and begin anew behind it, and what the file has twice is left out. What counts as a hole, place_audio
// says; here it goes by the time of the file. Nothing may be left of `f`.
static int before_speed(job_t *j, AVFrame *f) {
    const int rate = f->sample_rate;
    const int64_t at = av_rescale(f->pts, rate, 1000000);
    int rc = 0;
    if (j->part_audio.graph != NULL && at - j->part_sound_at > rate / 10) {
        AVFrame *waits = av_frame_alloc(); // since drain_part_audio takes the reader's frame, which `f` may be
        if (waits == NULL) {
            return AVERROR(ENOMEM);
        }
        av_frame_move_ref(waits, f);
        rc = end_part_audio(j, waits->pts);
        av_frame_move_ref(f, waits);
        av_frame_free(&waits);
        rc = rc < 0 ? rc : feed_silence(j, av_rescale(j->offset_us + sped(j, f->pts), rate, 1000000));
    }
    if (j->part_audio.graph == NULL) {
        j->part_sound_at = at;
    }
    const int64_t twice = j->part_sound_at - at;
    if (twice > rate / 10) {
        const int skip = (int)FFMIN(twice, f->nb_samples);
        cut_samples(f, skip, f->nb_samples - skip);
        f->pts = av_rescale(j->part_sound_at, 1000000, rate);
    }
    j->part_sound_at += f->nb_samples;
    if (j->keep_pitch) {
        f->pts = sped(j, f->pts); // asetrate does that by itself
    }
    return rc;
}

static int same_sound(const AVFrame *a, const AVFrame *b) {
    return a->format == b->format && a->sample_rate == b->sample_rate && av_channel_layout_compare(&a->ch_layout, &b->ch_layout) == 0;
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
        if (rc >= 0 && j->joined && f->ch_layout.nb_channels == 1 && to->ch_layout.nb_channels == 2) {
            // As loud on both sides as players make it; by itself it would be 3 dB less.
            static const double both[2] = {1, 1};
            swr_close(j->to_first);
            rc = swr_set_matrix(j->to_first, both, 1);
            rc = rc < 0 ? rc : swr_init(j->to_first);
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

static int take_audio(job_t *j, AVFrame *f, int64_t pts, int64_t dur);

// The first `n` of the sound that waits go on, behind silence in the place of the hole that is before them if there is one.
static int let_go(job_t *j, int n, int is_hole) {
    holes_t *h = &j->holes;
    int rc = 0;
    if (n > 0 && is_hole) {
        AVFrame *f = NULL;
        rc = note_sound(&f, j->first_sound);
        if (rc >= 0) {
            f->nb_samples = (int)FFMAX(av_rescale(h->hole_us, f->sample_rate, 1000000), 1);
            rc = av_frame_get_buffer(f, 0);
        }
        if (rc >= 0) {
            av_samples_set_silence(f->extended_data, 0, f->nb_samples, f->ch_layout.nb_channels, f->format);
            // By what is rounded it might begin a little before the part, and that much of it be cut off.
            rc = take_audio(j, f, FFMAX(h->pts[0] - h->hole_us, j->start_us), h->hole_us);
            h->late_us -= h->hole_us;
        }
        av_frame_free(&f);
    }
    for (int i = 0; i < n; i++) {
        rc = rc < 0 ? rc : take_audio(j, h->waits[i], h->pts[i], h->dur[i]);
        av_frame_unref(h->waits[i]);
    }
    holes_drop(h, n);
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
    holes_t *h = &j->holes;
    const int may_be = holes_note(h, j->input, j->start_us, pts, dur);
    if (h->n == 0 && !may_be) {
        return take_audio(j, f, pts, dur);
    }
    rc = holes_keep(h, f, pts, dur); // also what goes on at once: the filters need the frame that `f` is
    if (rc >= 0 && h->n > 1 && !holes_alike(h)) {
        rc = let_go(j, h->n - 1, 0);
    }
    if (rc >= 0 && h->n == 1) {
        h->hole_us = h->late_us;
        return may_be ? 0 : let_go(j, 1, 0);
    }
    return rc >= 0 && holes_sure(h) ? let_go(j, h->n, 1) : rc;
}

// What the change to another rate still holds when a part ends.
static int push_last_audio(job_t *j) {
    if (j->to_first == NULL) {
        return 0;
    }
    AVFrame *f = NULL;
    int rc = note_sound(&f, j->first_sound);
    if (rc >= 0) {
        rc = swr_convert_frame(j->to_first, f, NULL);
    }
    if (rc >= 0 && f->nb_samples > 0) {
        rc = take_audio(j, f, j->holes.until_us, av_rescale(f->nb_samples, 1000000, f->sample_rate));
    }
    av_frame_free(&f);
    swr_free(&j->to_first);
    return rc;
}

// Gives sound to the filters that is like all other.
static int take_audio(job_t *j, AVFrame *f, int64_t pts, int64_t dur) {
    int rc = 0;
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
        return place_audio(j, f);
    }
    if (j->speed != 1000000) {
        rc = before_speed(j, f);
        if (rc < 0 || f->nb_samples == 0) {
            return rc;
        }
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
        int rc = receive_frame(r, d, r->frame);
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
        // The next edit may start at an earlier timestamp. FFmpeg can then
        // prefer the decode time even for pictures after the next seek.
        if (j->several_ranges && d == &r->video && r->frame->pts != AV_NOPTS_VALUE) {
            r->frame->best_effort_timestamp = r->frame->pts;
        }
        frame_times(r, d, &pts, &dur);
        const enum AVColorPrimaries named = r->fmt->streams[d->index]->codecpar->color_primaries;
        if (d == &r->video && named != AVCOL_PRI_UNSPECIFIED) {
            r->frame->color_primaries = named; // as the browser's decoder and the graphics card take them, whatever the stream says
        }
        j->usual |= d == &r->video && (int64_t)r->frame->width * r->frame->height <= MOST_PIXELS;
        rc = d == &r->audio[0] ? push_audio(j, r->frame, pts, dur) : come_video(j, r->frame, pts, dur);
        av_frame_unref(r->frame);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

static int send(job_t *j, decoder_t *d, AVPacket *pkt) {
    if (pkt != NULL && pkt->size <= 0) {
        return 0; // a decoder would take it for the end of the input
    }
    int before = g_ran_out;
    int rc = pkt != NULL && d == &j->r->audio[0] ? send_sound(j->r, d, pkt) : avcodec_send_packet(d->ctx, pkt);
    int lost = too_large(j, d, before);
    return rc < 0 && rc != AVERROR_EOF && !damaged(rc) && !lost ? rc : take_frames(j, d);
}

// Whether part `i` begins in the same input file where the one before it ends, at the same speed.
static int goes_on(const job_t *j, int i) {
    return i > 0 && i < j->n_parts &&
           j->parts[(size_t)i * PION_FFMPEG_PART_CELLS] == j->parts[(size_t)(i - 1) * PION_FFMPEG_PART_CELLS + 1] &&
           j->parts[(size_t)i * PION_FFMPEG_PART_CELLS + 2] == j->parts[(size_t)(i - 1) * PION_FFMPEG_PART_CELLS + 2] &&
           j->parts[(size_t)i * PION_FFMPEG_PART_CELLS + 6] == j->parts[(size_t)(i - 1) * PION_FFMPEG_PART_CELLS + 6];
}

// HEVC may start a file at a CRA too. The pictures that follow it and are shown before it need others: they are left out.
static int can_start(const AVCodecParameters *par, const AVPacket *p, int first) {
    return (p->flags & AV_PKT_FLAG_KEY) != 0 &&
           (is_clean_break(par, p) || (first && par->codec_id == AV_CODEC_ID_HEVC && slice_type(par, p) == 21));
}

// The first edit can begin between pictures. Its first visible
// picture can fill that gap even after hidden references. Use the
// minimum PTS of the whole edit: a key picture seen first in decode
// order could have leading pictures that would be lost in a copy.
static int first_edit_picture(const reader_t *r, const AVPacket *p, int64_t at_us) {
    if (!is_container(r, "mov")) {
        return 0;
    }
    const AVStream *st = r->fmt->streams[p->stream_index];
    const MOVStreamContext *sc = st->priv_data;
    if (!sc || sc->nb_video_edits < 2) {
        return 0;
    }
    const MOVVideoEdit *edit = sc->video_edits;
    return p->pts == edit->first && rel_us(r, st, edit->start) <= at_us + CUT_NEAR_US;
}

// Whether a keyframe has no leading pictures (neither RASL nor RADL) that follow it in decode order with pts < key.pts,
// so a bridge decoder may stop early before feeding this packet without dropping leading frames.
static int is_no_leading_break(const AVCodecParameters *par, const AVPacket *p) {
    if (!is_clean_break(par, p)) {
        return 0;
    }
    if (par->codec_id == AV_CODEC_ID_HEVC) {
        int t = slice_type(par, p);
        return t == 18 || t == 20; // BLA_N_LP or IDR_N_LP only; 16/17/19 may carry RADL/RASL with pts < key.pts
    }
    return 1;
}

// Writes a packet of the output's ticks; `*last` is the dts of the one before.
static int put_copied(job_t *j, AVStream *out, AVPacket *p, int64_t *last) {
    if (p->dts > p->pts) {
        p->dts = p->pts;
    }
    if (*last != AV_NOPTS_VALUE && p->dts <= *last) {
        p->dts = *last + 1;
    }
    if (p->dts > p->pts) {
        return PION_FFMPEG_E_NO_TIMES;
    }
    *last = p->dts;
    p->stream_index = out->index;
    p->pos = -1;
    j->copy.last_pkt_bytes += p->size;
    if (out == j->copy.video) {
        moved(j, p->pts + p->duration, out->time_base);
    }
    return av_interleaved_write_frame(j->w->fmt, p);
}

// Writes the pictures that came without a dts: each is decoded a step before the next, and `next` (AV_NOPTS_VALUE:
// nothing follows) after them all.
static int put_undated_copies(job_t *j, int64_t next) {
    copied_t *c = &j->copy;
    int64_t step = 0;
    for (int i = 0; i < c->n_undated; i++) {
        int64_t dur = c->undated[i]->duration;
        step = dur > 0 && (step == 0 || dur < step) ? dur : step;
    }
    // Half of a picture, since those shown between others may be shorter than what the file says.
    step = step > 1 ? step / 2 : 1;
    for (int i = c->n_undated - 1; i >= 0; i--) {
        AVPacket *p = c->undated[i];
        p->dts = next != AV_NOPTS_VALUE && next - step < p->pts ? next - step : p->pts;
        next = p->dts;
    }
    int rc = 0;
    for (int i = 0; i < c->n_undated; i++) {
        if (rc >= 0) {
            rc = put_copied(j, c->video, c->undated[i], &c->video_dts);
            if (rc >= 0) {
                c->copied_packets_written++;
                c->run_copied_written++;
            }
        }
        av_packet_free(&c->undated[i]);
    }
    c->n_undated = 0;
    return rc;
}

// Whether a packet can be copied by what it says of itself; gives it a pts where only its dts is known.
static int check_copied(const AVStream *in, AVPacket *p) {
    if (p->pts == AV_NOPTS_VALUE) {
        if (p->dts == AV_NOPTS_VALUE || in->codecpar->video_delay > 0) {
            return PION_FFMPEG_E_NO_TIMES;
        }
        p->pts = p->dts;
    }
    fix_duration(in, p);
    if (is_far_ts(p->pts, in) || is_far_ts(p->dts, in) || is_far_ts(p->duration, in)) {
        return AVERROR_INVALIDDATA;
    }
    size_t n = 0;
    const uint8_t *headers = av_packet_get_side_data(p, AV_PKT_DATA_NEW_EXTRADATA, &n);
    const AVCodecParameters *par = in->codecpar;
    if (headers != NULL && n == (size_t)par->extradata_size && (n == 0 || memcmp(headers, par->extradata, n) == 0)) {
        av_packet_side_data_remove(p->side_data, &p->side_data_elems, AV_PKT_DATA_NEW_EXTRADATA); // 0006-mov-edit-descriptions.patch
        headers = NULL;
    }
    if (headers != NULL || av_packet_get_side_data(p, AV_PKT_DATA_PARAM_CHANGE, NULL) != NULL) {
        return AVERROR_PATCHWELCOME; // the file has room for the codec's headers once
    }
    return 0;
}

// --- H.264 Smart-Video helpers (SPS parser/patcher + inline SPS/PPS + Annex B <-> 4-byte AVCC) ---

typedef struct h264_br {
    const uint8_t *buf;
    int bit_len;
    int pos;
    int err;
} h264_br_t;

static uint32_t h264_br_u(h264_br_t *br, int n) {
    if (br->err || n < 0 || n > 32 || br->pos + n > br->bit_len) {
        br->err = 1;
        return 0;
    }
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        int b = (br->buf[br->pos >> 3] >> (7 - (br->pos & 7))) & 1;
        v = (v << 1) | (uint32_t)b;
        br->pos++;
    }
    return v;
}

static uint32_t h264_br_ue(h264_br_t *br) {
    int lz = 0;
    while (!br->err && h264_br_u(br, 1) == 0) {
        if (++lz > 31) {
            br->err = 1;
            return 0;
        }
    }
    if (br->err || lz == 0) {
        return 0;
    }
    uint32_t suf = h264_br_u(br, lz);
    return ((1u << lz) - 1u) + suf;
}

static int32_t h264_br_se(h264_br_t *br) {
    uint32_t k = h264_br_ue(br);
    return (k & 1u) != 0 ? (int32_t)((k + 1u) >> 1) : -(int32_t)(k >> 1);
}

static void h264_skip_hrd(h264_br_t *br) {
    uint32_t cnt = h264_br_ue(br);
    if (br->err || cnt > 31) {
        br->err = 1;
        return;
    }
    (void)h264_br_u(br, 8);
    for (uint32_t i = 0; i <= cnt && !br->err; i++) {
        (void)h264_br_ue(br);
        (void)h264_br_ue(br);
        (void)h264_br_u(br, 1);
    }
    (void)h264_br_u(br, 20);
}

static int h264_ebsp_to_rbsp(const uint8_t *nalu, int nalu_len, uint8_t *rbsp, int cap) {
    if (nalu_len < 1) {
        return -1;
    }
    int out = 0, zeros = 0;
    for (int i = 1; i < nalu_len; i++) {
        uint8_t b = nalu[i];
        if (zeros == 2 && b == 3) {
            zeros = 0;
            continue;
        }
        if (out >= cap) {
            return -1;
        }
        rbsp[out++] = b;
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return out;
}

static int h264_rbsp_to_ebsp(uint8_t nal_hdr, const uint8_t *rbsp, int rbsp_len, uint8_t *ebsp, int cap) {
    if (cap < 1) {
        return -1;
    }
    int out = 0, zeros = 0;
    ebsp[out++] = nal_hdr;
    for (int i = 0; i < rbsp_len; i++) {
        uint8_t b = rbsp[i];
        if (zeros == 2 && b <= 3) {
            if (out >= cap) {
                return -1;
            }
            ebsp[out++] = 3;
            zeros = 0;
        }
        if (out >= cap) {
            return -1;
        }
        ebsp[out++] = b;
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return out;
}

typedef struct h264_bw {
    uint8_t *buf;
    int cap_bytes;
    int pos;
    int err;
} h264_bw_t;

static void h264_bw_put_bit(h264_bw_t *bw, int b) {
    if (bw->err || (bw->pos >> 3) >= bw->cap_bytes) {
        bw->err = 1;
        return;
    }
    if ((bw->pos & 7) == 0) {
        bw->buf[bw->pos >> 3] = 0;
    }
    if (b != 0) {
        bw->buf[bw->pos >> 3] |= (uint8_t)(1u << (7 - (bw->pos & 7)));
    }
    bw->pos++;
}

static void h264_bw_put_ue(h264_bw_t *bw, uint32_t v) {
    uint32_t code = v + 1u;
    int bits = 0;
    for (uint32_t t = code; t > 1u; t >>= 1) {
        bits++;
    }
    for (int i = 0; i < bits; i++) {
        h264_bw_put_bit(bw, 0);
    }
    for (int i = bits; i >= 0; i--) {
        h264_bw_put_bit(bw, (int)((code >> i) & 1u));
    }
}

static void h264_bw_copy_bits(h264_bw_t *bw, const uint8_t *src, int n_bits) {
    for (int i = 0; i < n_bits && !bw->err; i++) {
        h264_bw_put_bit(bw, (src[i >> 3] >> (7 - (i & 7))) & 1);
    }
}

static void h264_bw_put_bits(h264_bw_t *bw, uint32_t val, int n) {
    for (int i = n - 1; i >= 0 && !bw->err; i--) {
        h264_bw_put_bit(bw, (int)((val >> i) & 1u));
    }
}

static void h264_bw_copy_bit_range(h264_bw_t *bw, const uint8_t *src, int from_bit, int to_bit) {
    for (int i = from_bit; i < to_bit && !bw->err; i++) {
        h264_bw_put_bit(bw, (src[i >> 3] >> (7 - (i & 7))) & 1);
    }
}

static int hevc_ebsp_to_rbsp(const uint8_t *nalu, int nalu_len, uint8_t *rbsp, int cap) {
    if (nalu_len < 2) {
        return -1;
    }
    int out = 0, zeros = 0;
    for (int i = 2; i < nalu_len; i++) {
        uint8_t b = nalu[i];
        if (zeros == 2 && b == 3) {
            zeros = 0;
            continue;
        }
        if (out >= cap) {
            return -1;
        }
        rbsp[out++] = b;
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return out;
}

static int hevc_rbsp_to_ebsp(uint8_t hdr0, uint8_t hdr1, const uint8_t *rbsp, int rbsp_len, uint8_t *ebsp, int cap) {
    if (cap < 2) {
        return -1;
    }
    int out = 0, zeros = 0;
    ebsp[out++] = hdr0;
    ebsp[out++] = hdr1;
    for (int i = 0; i < rbsp_len; i++) {
        uint8_t b = rbsp[i];
        if (zeros == 2 && b <= 3) {
            if (out >= cap) {
                return -1;
            }
            ebsp[out++] = 3;
            zeros = 0;
        }
        if (out >= cap) {
            return -1;
        }
        ebsp[out++] = b;
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return out;
}

static int hevc_rbsp_payload_bits(const uint8_t *rbsp, int rlen) {
    int last = rlen - 1;
    while (last >= 0 && rbsp[last] == 0) {
        last--;
    }
    if (last < 0) {
        return -1;
    }
    uint8_t b = rbsp[last];
    int lsb = 0;
    while ((b & (1u << lsb)) == 0) {
        lsb++;
    }
    return last * 8 + (7 - lsb);
}

static int h264_bw_finish_rbsp(h264_bw_t *bw) {
    h264_bw_put_bit(bw, 1);
    while (!bw->err && (bw->pos & 7) != 0) {
        h264_bw_put_bit(bw, 0);
    }
    return bw->err ? -1 : bw->pos >> 3;
}

typedef struct h264_sps_info {
    int profile_idc;
    int constraint_flags;
    int level_idc;
    int chroma_format;
    int separate_colour_plane;
    int bit_depth_luma;
    int bit_depth_chroma;
    int pic_order_cnt_type;
    int max_num_ref_frames;
    int frame_mbs_only;
    int width;
    int height;
    int vui_flag_bit;
    int has_vui;
    int vst_start_bit;
    int vst_end_bit;
    int has_vst;
    int video_format;
    int full_range;
    colours_t colours;
    int sar_num;
    int sar_den;
    int has_br;
    int br_flag_bit;
    int reorder_bit;
    int max_num_reorder_frames;
    int max_dec_frame_buffering;
} h264_sps_info_t;

static colours_t read_colours(h264_br_t *br) {
    if (h264_br_u(br, 1) == 0) { // colour_description_present_flag
        return NOT_SAID;
    }
    colours_t c;
    c.primaries = (int)h264_br_u(br, 8);
    c.transfer = (int)h264_br_u(br, 8);
    c.matrix = (int)h264_br_u(br, 8);
    return c;
}

static int h264_is_high_profile(int p) {
    return p == 100 || p == 110 || p == 122 || p == 244 || p == 44 || p == 83 || p == 86 ||
           p == 118 || p == 128 || p == 138 || p == 139 || p == 134 || p == 135;
}

static void read_itu_sar(h264_br_t *br, int *sar_num, int *sar_den) {
    static const int nums[17] = {0, 1, 12, 10, 16, 40, 24, 20, 32, 80, 18, 15, 64, 160, 4, 3, 2};
    static const int dens[17] = {1, 1, 11, 11, 11, 33, 11, 11, 11, 33, 11, 11, 33, 99, 3, 2, 1};
    uint32_t idc = h264_br_u(br, 8);
    if (idc == 255) {
        int w = (int)h264_br_u(br, 16);
        int h = (int)h264_br_u(br, 16);
        if (w > 0 && h > 0) {
            *sar_num = w;
            *sar_den = h;
        }
    } else if (idc >= 1 && idc <= 16) {
        *sar_num = nums[idc];
        *sar_den = dens[idc];
    }
}

static int h264_parse_sps(const uint8_t *nalu, int nalu_len, h264_sps_info_t *out, uint8_t *rbsp_out, int rbsp_cap, int *rbsp_len_out) {
    memset(out, 0, sizeof(*out));
    out->colours = NOT_SAID;
    if (nalu_len < 4 || (nalu[0] & 0x1f) != 7 || nalu_len > rbsp_cap) {
        return 0;
    }
    int rlen = h264_ebsp_to_rbsp(nalu, nalu_len, rbsp_out, rbsp_cap);
    if (rlen < 3) {
        return 0;
    }
    if (rbsp_len_out != NULL) {
        *rbsp_len_out = rlen;
    }
    h264_br_t br = {rbsp_out, rlen * 8, 0, 0};
    out->profile_idc = (int)h264_br_u(&br, 8);
    out->constraint_flags = (int)h264_br_u(&br, 8);
    out->level_idc = (int)h264_br_u(&br, 8);
    (void)h264_br_ue(&br); // seq_parameter_set_id
    uint32_t cf = 1;
    int sep = 0;
    int bd_luma = 8;
    int bd_chroma = 8;
    if (h264_is_high_profile(out->profile_idc)) {
        cf = h264_br_ue(&br);
        if (cf > 3) {
            return 0;
        }
        if (cf == 3) {
            sep = (int)h264_br_u(&br, 1);
        }
        uint32_t bd_luma_m8 = h264_br_ue(&br);
        uint32_t bd_chroma_m8 = h264_br_ue(&br);
        if (bd_luma_m8 > 8 || bd_chroma_m8 > 8) {
            return 0;
        }
        bd_luma = (int)bd_luma_m8 + 8;
        bd_chroma = (int)bd_chroma_m8 + 8;
        (void)h264_br_u(&br, 1);
        if (h264_br_u(&br, 1) != 0) {
            int count = cf != 3 ? 8 : 12;
            for (int i = 0; i < count && !br.err; i++) {
                if (h264_br_u(&br, 1) != 0) {
                    int sz = i < 6 ? 16 : 64;
                    int last = 8, next = 8;
                    for (int j = 0; j < sz && !br.err; j++) {
                        if (next != 0) {
                            int32_t delta = h264_br_se(&br);
                            next = (last + delta + 256) & 255;
                        }
                        last = next == 0 ? last : next;
                    }
                }
            }
        }
    }
    out->chroma_format = (int)cf;
    out->separate_colour_plane = sep;
    out->bit_depth_luma = bd_luma;
    out->bit_depth_chroma = bd_chroma;
    (void)h264_br_ue(&br); // log2_max_frame_num_minus4
    out->pic_order_cnt_type = (int)h264_br_ue(&br);
    if (out->pic_order_cnt_type == 0) {
        (void)h264_br_ue(&br);
    } else if (out->pic_order_cnt_type == 1) {
        (void)h264_br_u(&br, 1);
        (void)h264_br_se(&br);
        (void)h264_br_se(&br);
        uint32_t n = h264_br_ue(&br);
        if (n > 256) {
            br.err = 1;
        }
        for (uint32_t i = 0; i < n && !br.err; i++) {
            (void)h264_br_se(&br);
        }
    }
    out->max_num_ref_frames = (int)h264_br_ue(&br); // max_num_ref_frames
    (void)h264_br_u(&br, 1); // gaps_in_frame_num_value_allowed_flag
    uint32_t pic_w_mbs = h264_br_ue(&br) + 1; // pic_width_in_mbs_minus1
    uint32_t pic_h_map = h264_br_ue(&br) + 1; // pic_height_in_map_units_minus1
    out->frame_mbs_only = (int)h264_br_u(&br, 1);
    if (!out->frame_mbs_only) {
        (void)h264_br_u(&br, 1); // mb_adaptive_frame_field_flag
    }
    (void)h264_br_u(&br, 1); // direct_8x8_inference_flag
    uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (h264_br_u(&br, 1) != 0) {
        cl = h264_br_ue(&br);
        cr = h264_br_ue(&br);
        ct = h264_br_ue(&br);
        cb = h264_br_ue(&br);
    }
    if (!br.err && pic_w_mbs <= 4096 && pic_h_map <= 4096) {
        int sub_w = (cf == 1 || cf == 2) ? 2 : 1;
        int sub_h = cf == 1 ? 2 : 1;
        int ux = (cf == 0 || sep) ? 1 : sub_w;
        int uy = ((cf == 0 || sep) ? 1 : sub_h) * (2 - out->frame_mbs_only);
        int64_t w = (int64_t)pic_w_mbs * 16 - ((int64_t)cl + (int64_t)cr) * ux;
        int64_t h = (int64_t)(2 - out->frame_mbs_only) * (int64_t)pic_h_map * 16 - ((int64_t)ct + (int64_t)cb) * uy;
        if (w > 0 && w <= 65535 && h > 0 && h <= 65535) {
            out->width = (int)w;
            out->height = (int)h;
        }
    }
    out->vui_flag_bit = br.pos;
    out->has_vui = (int)h264_br_u(&br, 1);
    if (out->has_vui && !br.err) {
        if (h264_br_u(&br, 1) != 0) { // aspect_ratio_info_present_flag
            read_itu_sar(&br, &out->sar_num, &out->sar_den);
        }
        if (h264_br_u(&br, 1) != 0) { // overscan_info_present_flag
            (void)h264_br_u(&br, 1);
        }
        out->vst_start_bit = br.pos;
        out->has_vst = (int)h264_br_u(&br, 1); // video_signal_type_present_flag
        if (out->has_vst) {
            out->video_format = (int)h264_br_u(&br, 3);
            out->full_range = (int)h264_br_u(&br, 1);
            out->colours = read_colours(&br);
        }
        out->vst_end_bit = br.pos;
        if (h264_br_u(&br, 1) != 0) { // chroma_loc_info_present_flag
            (void)h264_br_ue(&br);
            (void)h264_br_ue(&br);
        }
        if (h264_br_u(&br, 1) != 0) { // timing_info_present_flag
            (void)h264_br_u(&br, 32);
            (void)h264_br_u(&br, 32);
            (void)h264_br_u(&br, 1);
        }
        int nal_hrd = (int)h264_br_u(&br, 1);
        if (nal_hrd != 0) {
            h264_skip_hrd(&br);
        }
        int vcl_hrd = (int)h264_br_u(&br, 1);
        if (vcl_hrd != 0) {
            h264_skip_hrd(&br);
        }
        if (nal_hrd != 0 || vcl_hrd != 0) {
            (void)h264_br_u(&br, 1);
        }
        (void)h264_br_u(&br, 1); // pic_struct_present_flag
        out->br_flag_bit = br.pos;
        out->has_br = (int)h264_br_u(&br, 1);
        if (out->has_br && !br.err) {
            (void)h264_br_u(&br, 1); // motion_vectors_over_pic_boundaries_flag
            (void)h264_br_ue(&br);
            (void)h264_br_ue(&br);
            (void)h264_br_ue(&br);
            (void)h264_br_ue(&br);
            out->reorder_bit = br.pos;
            out->max_num_reorder_frames = (int)h264_br_ue(&br);
            out->max_dec_frame_buffering = (int)h264_br_ue(&br);
        }
    }
    return !br.err;
}

// A film exported by our old MP4 writer on WebKit can say full range in H.264 even though the
// pictures, like the MP4 track, are studio range. Limit this exception to that writer and the pair
// of NAL headers of the Apple encoder. A full-range phone recording copied by the same writer can
// have the same mismatch, but keeps its own headers. Change only the range, leaving the matrix alone.
static int old_studio_range(const AVFormatContext *fmt, const AVCodecParameters *par, uint8_t *avcc, uint8_t *old) {
    const int size = par->extradata_size;
    if (par->codec_id != AV_CODEC_ID_H264 || par->color_range != AVCOL_RANGE_MPEG || size < 13 ||
        avcc == NULL || avcc[0] != 1 || avcc[4] != 0xff || avcc[5] != 0xe1 || avcc[8] != 0x27) {
        return 0;
    }
    const int n = AV_RB16(avcc + 6);
    const int pps = 8 + n;
    if (pps > size - 4 || avcc[pps] != 1 || avcc[pps + 3] != 0x28 ||
        AV_RB16(avcc + pps + 1) == 0 || AV_RB16(avcc + pps + 1) > size - pps - 3) {
        return 0;
    }
    const AVDictionaryEntry *writer = av_dict_get(fmt->metadata, "encoder", NULL, 0);
    if (writer == NULL || strcmp(writer->value, "Lavf62.12.104") != 0) {
        return 0;
    }
    uint8_t rbsp[sizeof(((job_t *)0)->old_sps)], fixed[sizeof(rbsp)];
    int len = 0;
    h264_sps_info_t sps;
    if (!h264_parse_sps(avcc + 8, n, &sps, rbsp, sizeof(rbsp), &len) || !sps.full_range) {
        return 0;
    }
    const int bit = sps.vst_start_bit + 4; // after video_signal_type_present_flag and video_format
    rbsp[bit >> 3] &= ~(128 >> (bit & 7));
    if (h264_rbsp_to_ebsp(avcc[8], rbsp, len, fixed, sizeof(fixed)) != n) {
        return 0;
    }
    if (old != NULL) {
        memcpy(old, avcc + 8, (size_t)n);
    }
    memcpy(avcc + 8, fixed, (size_t)n);
    return n;
}

// The same parameter set can also be at the head of each key picture. Keep the picture itself intact.
static int fix_old_packet(const job_t *j, AVPacket *p) {
    for (int at = 0; at <= p->size - 5;) {
        const uint32_t n = AV_RB32(p->data + at);
        at += 4;
        if (n == 0 || n > (uint32_t)(p->size - at)) {
            break;
        }
        if (n == (uint32_t)j->old_sps_len && memcmp(p->data + at, j->old_sps, n) == 0) {
            const int rc = av_packet_make_writable(p);
            if (rc < 0) {
                return rc;
            }
            memcpy(p->data + at, j->r->fmt->streams[j->video_index]->codecpar->extradata + 8, n);
        }
        at += (int)n;
    }
    return 0;
}

static int smart_sps_bounds(const h264_sps_info_t *sps, const AVCodecParameters *par, int *out_reorder, int *out_dpb) {
    int reorder = 0;
    int dpb = 1;
    if (sps->has_br) {
        reorder = sps->max_num_reorder_frames;
        dpb = sps->max_dec_frame_buffering;
    } else {
        int intra_only = (sps->profile_idc == 44 || sps->profile_idc == 86 || sps->profile_idc == 100 ||
                          sps->profile_idc == 110 || sps->profile_idc == 122 || sps->profile_idc == 244) &&
                         (sps->constraint_flags & 0x10) != 0;
        if (sps->profile_idc == 66 || sps->pic_order_cnt_type == 2 || intra_only) {
            reorder = 0;
            dpb = sps->max_num_ref_frames > 1 ? sps->max_num_ref_frames : 1;
        } else {
            // Non-Baseline streams omitting VUI bitstream_restriction (e.g. VideoToolbox) still reorder B-frames.
            // What FFmpeg knows, 0 too: a bridge that claims more than its source has makes a decoder without hardware wait at
            // the seam, and FFmpeg then drops the pictures of the bridge without an error. Where FFmpeg only guessed,
            // `smart_measure_order` looks further.
            int vd = par != NULL && par->video_delay > 0 ? par->video_delay : 0;
            reorder = vd;
            dpb = sps->max_num_ref_frames > reorder + 1 ? sps->max_num_ref_frames : reorder + 1;
        }
    }
    if (par != NULL && par->video_delay > reorder) {
        reorder = par->video_delay;
        if (dpb < reorder + 1) {
            dpb = reorder + 1;
        }
    }
    if (reorder > 16) {
        reorder = 16;
    }
    if (dpb < reorder) {
        dpb = reorder;
    }
    if (dpb > 16) {
        dpb = 16;
    }
    *out_reorder = reorder;
    *out_dpb = dpb;
    return 0;
}

// What headers are to say that are written here: the same as the container, in words that every browser takes right. Firefox, and
// Chrome on macOS, show a film by its headers alone, as Safari does by the container alone. And Firefox takes all three numbers for
// those of the highest standard that one of them names: with a single BT.709 it shows BT.601 as BT.709. So with the matrix of
// BT.601 the curve, which is the same one, goes by its name in that standard, and primaries of BT.709 or BT.2020 are left to the
// container.
static colours_t headers_of(const AVCodecParameters *par) {
    int p = (int)par->color_primaries, t = (int)par->color_trc, m = (int)par->color_space;
    colours_t c = {p > 0 && p < 256 ? p : NOT_SAID.primaries, t > 0 && t < 256 ? t : NOT_SAID.transfer,
                   m >= 0 && m < 256 ? m : NOT_SAID.matrix};
    if (c.matrix == AVCOL_SPC_SMPTE170M || c.matrix == AVCOL_SPC_BT470BG) {
        if (c.transfer == AVCOL_TRC_BT709) {
            c.transfer = AVCOL_TRC_SMPTE170M;
        }
        if (c.primaries == AVCOL_PRI_BT709 || c.primaries == AVCOL_PRI_BT2020) {
            c.primaries = NOT_SAID.primaries;
        }
    }
    return c;
}

// Pictures made anew say what the headers of those copied beside them say, and nothing where these say nothing: colours would jump
// if they went by the container. Only of joined files the container of the first says it, since in H.264 the SPS before copied
// pictures are written anew there too (`smart_level_sps`).
static void note_colours(copied_t *c, const colours_t *said) {
    if (c->n_files < 2) {
        c->said = *said;
    }
}

static int smart_record_src_sps(copied_t *c, const AVCodecParameters *par, const uint8_t *nalu, int nalu_len) {
    uint8_t rbsp[4096];
    h264_sps_info_t sps;
    if (!h264_parse_sps(nalu, nalu_len, &sps, rbsp, (int)sizeof(rbsp), NULL)) {
        return 0;
    }
    if (!sps.frame_mbs_only) {
        return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: interlaced H.264 stream cannot mix with progressive bridges");
    }
    note_colours(c, &sps.colours);
    c->src_sps_parsed = 1;
    c->sps_silent |= !sps.has_br && sps.pic_order_cnt_type != 2;
    if (sps.has_br && sps.max_num_reorder_frames > c->cur_input_reorder) {
        c->cur_input_reorder = sps.max_num_reorder_frames;
    }
    if (sps.level_idc > c->src_max_level) {
        c->src_max_level = sps.level_idc;
    }
    int reorder = 0, dpb = 1;
    smart_sps_bounds(&sps, par, &reorder, &dpb);
    if (reorder > c->src_max_reorder) {
        c->src_max_reorder = reorder;
    }
    if (dpb > c->src_max_dpb) {
        c->src_max_dpb = dpb;
    }
    return 0;
}

// Some phones write studio range in the MP4 box even for full-range H.264. Count the range in the
// pixel format as well, just as when the filters are given these pictures (plain_format).
static int full_pixels(const AVCodecParameters *par) {
    int full = par->color_range == AVCOL_RANGE_JPEG;
    if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
        plain_format(par->format, &full);
    }
    return full;
}

static int is_full_range(const copied_t *c) {
    return c->video != NULL && c->video->codecpar->color_range == AVCOL_RANGE_JPEG;
}

// WebKit may mark studio-range I420 as full range. For an export the filters give studio range, and at a cut we have
// checked that the encoder kept the levels of the original. The MP4 track already says which.
static int needs_colours(const copied_t *c, int full, int want_full, const colours_t *is) {
    return full != want_full || is->primaries != c->said.primaries || is->transfer != c->said.transfer || is->matrix != c->said.matrix;
}

static void smart_put_vui_vst(h264_bw_t *bw, int vf, int fr, const colours_t *says) {
    int named = says->primaries != NOT_SAID.primaries || says->transfer != NOT_SAID.transfer || says->matrix != NOT_SAID.matrix;
    h264_bw_put_bit(bw, 1); // video_signal_type_present_flag = 1
    h264_bw_put_bits(bw, (uint32_t)(vf & 7), 3);
    h264_bw_put_bit(bw, fr ? 1 : 0);
    h264_bw_put_bit(bw, named); // colour_description_present_flag
    if (named) {
        h264_bw_put_bits(bw, (uint32_t)(says->primaries & 0xff), 8);
        h264_bw_put_bits(bw, (uint32_t)(says->transfer & 0xff), 8);
        h264_bw_put_bits(bw, (uint32_t)(says->matrix & 0xff), 8);
    }
}

// Rewrites a bridge H.264 SPS NALU so its VUI bitstream_restriction_flag is always explicit and at least as large
// as the maximum reorder/DPB across all source inputs, and its VUI says of the colours what `said` has: no two browsers
// write the same there, and some nothing. Of a whole export, which has no source of its own, that alone is changed.
// Returns patched EBSP length (>0) in `out`, or 0 if no rewrite is needed.
static int smart_patch_bridge_sps(const copied_t *c, const uint8_t *nalu, int nalu_len, uint8_t *out, int out_cap, int encoded) {
    int want_br_cfg = c->src_sps_parsed && (c->src_max_reorder > 0 || c->src_max_dpb > 1);
    int want_lvl_cfg = c->src_sps_parsed && c->src_max_level > 0;
    if (nalu_len < 4 || (nalu[0] & 0x1f) != 7 || nalu_len > 4096) {
        return 0;
    }
    uint8_t rbsp[4096];
    int rlen = 0;
    h264_sps_info_t bs;
    if (!h264_parse_sps(nalu, nalu_len, &bs, rbsp, (int)sizeof(rbsp), &rlen)) {
        return 0;
    }
    int want_reorder = want_br_cfg
                           ? ((bs.has_br && bs.max_num_reorder_frames > c->src_max_reorder) ? bs.max_num_reorder_frames
                                                                                            : c->src_max_reorder)
                           : 0;
    int want_dpb = want_br_cfg
                       ? ((bs.has_br && bs.max_dec_frame_buffering > c->src_max_dpb) ? bs.max_dec_frame_buffering
                                                                                     : c->src_max_dpb)
                       : 1;
    // A bridge can use more reference pictures than the source (e.g. five for VideoToolbox, four in the file).
    // H.264 E.2.1 requires room for them all even where the encoder left the buffer size unsaid.
    want_dpb = FFMAX(want_dpb, FFMAX(want_reorder, bs.max_num_ref_frames));
    if (want_dpb > 16) {
        want_dpb = 16;
    }
    int needs_level = want_lvl_cfg && bs.level_idc < c->src_max_level;
    int needs_br = want_br_cfg && (!bs.has_vui || !bs.has_br || want_reorder > bs.max_num_reorder_frames ||
                                   want_dpb > bs.max_dec_frame_buffering);
    // In a join we also visit the original headers to align decoder limits. Preserve their explicit range.
    int full = !encoded && bs.has_vst ? bs.full_range : is_full_range(c);
    int needs_colour = needs_colours(c, bs.full_range, full, &bs.colours);
    if (!needs_level && !needs_br && !needs_colour) {
        return 0;
    }
    int payload_bits = hevc_rbsp_payload_bits(rbsp, rlen);
    if (payload_bits <= bs.vui_flag_bit || (bs.has_vui && payload_bits < bs.vst_end_bit)) {
        return 0;
    }
    if (needs_level) {
        rbsp[2] = (uint8_t)c->src_max_level;
    }
    uint8_t new_rbsp[4096];
    h264_bw_t bw = {new_rbsp, (int)sizeof(new_rbsp), 0, 0};
    if (!bs.has_vui) {
        h264_bw_copy_bits(&bw, rbsp, bs.vui_flag_bit);
        h264_bw_put_bit(&bw, 1); // vui_parameters_present_flag = 1
        h264_bw_put_bit(&bw, 0); // aspect_ratio_info_present_flag = 0
        h264_bw_put_bit(&bw, 0); // overscan_info_present_flag = 0
        if (needs_colour) {
            smart_put_vui_vst(&bw, 5, is_full_range(c), &c->said);
        } else {
            h264_bw_put_bit(&bw, 0); // video_signal_type_present_flag = 0
        }
        for (int i = 0; i < 5; i++) {
            h264_bw_put_bit(&bw, 0); // chroma_loc, timing_info, nal_hrd, vcl_hrd, pic_struct = 0
        }
        if (needs_br) {
            h264_bw_put_bit(&bw, 1); // bitstream_restriction_flag = 1
            h264_bw_put_bit(&bw, 1); // motion_vectors_over_pic_boundaries_flag = 1
            h264_bw_put_ue(&bw, 0);  // max_bytes_per_pic_denom = 0
            h264_bw_put_ue(&bw, 0);  // max_bits_per_mb_denom = 0
            h264_bw_put_ue(&bw, 11); // log2_max_mv_length_horizontal = 11
            h264_bw_put_ue(&bw, 11); // log2_max_mv_length_vertical = 11
            h264_bw_put_ue(&bw, (uint32_t)want_reorder);
            h264_bw_put_ue(&bw, (uint32_t)want_dpb);
        } else {
            h264_bw_put_bit(&bw, 0); // bitstream_restriction_flag = 0
        }
    } else {
        int cur = 0;
        if (needs_colour) {
            int vf = bs.has_vst ? bs.video_format : 5;
            h264_bw_copy_bit_range(&bw, rbsp, cur, bs.vst_start_bit);
            smart_put_vui_vst(&bw, vf, full, &c->said);
            cur = bs.vst_end_bit;
        }
        if (needs_br && bs.has_br) {
            h264_bw_copy_bit_range(&bw, rbsp, cur, bs.reorder_bit);
            h264_bw_put_ue(&bw, (uint32_t)want_reorder);
            h264_bw_put_ue(&bw, (uint32_t)want_dpb);
        } else if (needs_br) {
            h264_bw_copy_bit_range(&bw, rbsp, cur, bs.br_flag_bit);
            h264_bw_put_bit(&bw, 1); // bitstream_restriction_flag = 1
            h264_bw_put_bit(&bw, 1); // motion_vectors_over_pic_boundaries_flag = 1
            h264_bw_put_ue(&bw, 0);  // max_bytes_per_pic_denom = 0
            h264_bw_put_ue(&bw, 0);  // max_bits_per_mb_denom = 0
            h264_bw_put_ue(&bw, 11); // log2_max_mv_length_horizontal = 11
            h264_bw_put_ue(&bw, 11); // log2_max_mv_length_vertical = 11
            h264_bw_put_ue(&bw, (uint32_t)want_reorder);
            h264_bw_put_ue(&bw, (uint32_t)want_dpb);
        } else {
            h264_bw_copy_bit_range(&bw, rbsp, cur, payload_bits);
        }
    }
    int new_rlen = h264_bw_finish_rbsp(&bw);
    if (new_rlen <= 0) {
        return 0;
    }
    int ebsp_len = h264_rbsp_to_ebsp(nalu[0], new_rbsp, new_rlen, out, out_cap);
    return ebsp_len > 0 ? ebsp_len : 0;
}

typedef struct hevc_ps_info {
    int level_bit;
    int level_idc;
    int max_sub_m1;
    int start_i;
    int ord_start_bit;
    int ord_end_bit;
    int dpb[8];
    int reorder[8];
    int lat[8];
    int max_dpb;
    int max_reorder;
    int chroma_format;
    int bit_depth;
    int bit_depth_luma;
    int bit_depth_chroma;
    int interlaced;
    int width;
    int height;
    int separate_colour_plane;
    int log2_ctu_size;
    int vui_flag_bit;
    int has_vui;
    int vst_start_bit;
    int vst_end_bit;
    int has_vst;
    int video_format;
    int full_range;
    colours_t colours;
    int sar_num;
    int sar_den;
} hevc_ps_info_t;

static void hevc_parse_ptl(h264_br_t *br, int max_sub_m1, int *level_bit, int *level_idc, int *prog, int *intl) {
    (void)h264_br_u(br, 2); // general_profile_space
    (void)h264_br_u(br, 1); // general_tier_flag
    (void)h264_br_u(br, 5); // general_profile_idc
    (void)h264_br_u(br, 32); // general_profile_compatibility_flag
    int p = (int)h264_br_u(br, 1);
    int il = (int)h264_br_u(br, 1);
    (void)h264_br_u(br, 2); // non_packed, frame_only
    (void)h264_br_u(br, 22);
    (void)h264_br_u(br, 22);
    if (level_bit != NULL) {
        *level_bit = br->pos;
    }
    int lv = (int)h264_br_u(br, 8);
    if (level_idc != NULL) {
        *level_idc = lv;
    }
    if (prog != NULL) {
        *prog = p;
    }
    if (intl != NULL) {
        *intl = il;
    }
    int sl_prof[7] = {0};
    int sl_lvl[7] = {0};
    for (int i = 0; i < max_sub_m1 && !br->err; i++) {
        sl_prof[i] = (int)h264_br_u(br, 1);
        sl_lvl[i] = (int)h264_br_u(br, 1);
    }
    if (max_sub_m1 > 0) {
        for (int i = max_sub_m1; i < 8 && !br->err; i++) {
            (void)h264_br_u(br, 2);
        }
    }
    for (int i = 0; i < max_sub_m1 && !br->err; i++) {
        if (sl_prof[i]) {
            (void)h264_br_u(br, 24);
            (void)h264_br_u(br, 32);
            (void)h264_br_u(br, 32);
        }
        if (sl_lvl[i]) {
            (void)h264_br_u(br, 8);
        }
    }
}

static int hevc_parse_vps(const uint8_t *nalu, int nalu_len, hevc_ps_info_t *out, uint8_t *rbsp_out, int rbsp_cap, int *rbsp_len_out) {
    memset(out, 0, sizeof(*out));
    if (nalu_len < 16 || ((nalu[0] >> 1) & 0x3f) != 32 || nalu_len > rbsp_cap) {
        return 0;
    }
    int rlen = hevc_ebsp_to_rbsp(nalu, nalu_len, rbsp_out, rbsp_cap);
    if (rlen < 16) {
        return 0;
    }
    if (rbsp_len_out != NULL) {
        *rbsp_len_out = rlen;
    }
    h264_br_t br = {rbsp_out, rlen * 8, 0, 0};
    (void)h264_br_u(&br, 4); // vps_video_parameter_set_id
    (void)h264_br_u(&br, 2); // base_layer_internal/available
    (void)h264_br_u(&br, 6); // vps_max_layers_minus1
    out->max_sub_m1 = (int)h264_br_u(&br, 3);
    if (out->max_sub_m1 > 6) {
        return 0;
    }
    (void)h264_br_u(&br, 1);  // vps_temporal_id_nesting_flag
    (void)h264_br_u(&br, 16); // vps_reserved_0xffff_16bits
    hevc_parse_ptl(&br, out->max_sub_m1, &out->level_bit, &out->level_idc, NULL, NULL);
    int sub_ord = (int)h264_br_u(&br, 1);
    out->start_i = sub_ord ? 0 : out->max_sub_m1;
    out->ord_start_bit = br.pos;
    out->max_dpb = 1;
    out->max_reorder = 0;
    for (int i = out->start_i; i <= out->max_sub_m1 && !br.err; i++) {
        out->dpb[i] = (int)h264_br_ue(&br) + 1;
        out->reorder[i] = (int)h264_br_ue(&br);
        out->lat[i] = (int)h264_br_ue(&br);
        if (out->dpb[i] > out->max_dpb) {
            out->max_dpb = out->dpb[i];
        }
        if (out->reorder[i] > out->max_reorder) {
            out->max_reorder = out->reorder[i];
        }
    }
    out->ord_end_bit = br.pos;
    return !br.err;
}

static int hevc_parse_sps(const uint8_t *nalu, int nalu_len, hevc_ps_info_t *out, uint8_t *rbsp_out, int rbsp_cap, int *rbsp_len_out) {
    memset(out, 0, sizeof(*out));
    out->colours = NOT_SAID;
    if (nalu_len < 15 || ((nalu[0] >> 1) & 0x3f) != 33 || sets_layer(nalu) > 0 || nalu_len > rbsp_cap) {
        return 0;
    }
    int rlen = hevc_ebsp_to_rbsp(nalu, nalu_len, rbsp_out, rbsp_cap);
    if (rlen < 15) {
        return 0;
    }
    if (rbsp_len_out != NULL) {
        *rbsp_len_out = rlen;
    }
    h264_br_t br = {rbsp_out, rlen * 8, 0, 0};
    (void)h264_br_u(&br, 4); // sps_video_parameter_set_id
    out->max_sub_m1 = (int)h264_br_u(&br, 3);
    if (out->max_sub_m1 > 6) {
        return 0;
    }
    (void)h264_br_u(&br, 1); // sps_temporal_id_nesting_flag
    int prog = 1, intl = 0;
    hevc_parse_ptl(&br, out->max_sub_m1, &out->level_bit, &out->level_idc, &prog, &intl);
    (void)h264_br_ue(&br); // sps_seq_parameter_set_id
    out->chroma_format = (int)h264_br_ue(&br);
    if (out->chroma_format < 0 || out->chroma_format > 3) {
        return 0;
    }
    if (out->chroma_format == 3) {
        out->separate_colour_plane = (int)h264_br_u(&br, 1);
    }
    uint32_t pic_w = h264_br_ue(&br); // pic_width_in_luma_samples
    uint32_t pic_h = h264_br_ue(&br); // pic_height_in_luma_samples
    uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (h264_br_u(&br, 1) != 0) {
        cl = h264_br_ue(&br);
        cr = h264_br_ue(&br);
        ct = h264_br_ue(&br);
        cb = h264_br_ue(&br);
    }
    if (!br.err && pic_w <= 65535 && pic_h <= 65535) {
        int sub_w = (out->chroma_format == 1 || out->chroma_format == 2) ? 2 : 1;
        int sub_h = out->chroma_format == 1 ? 2 : 1;
        int64_t w = (int64_t)pic_w - ((int64_t)cl + (int64_t)cr) * sub_w;
        int64_t h = (int64_t)pic_h - ((int64_t)ct + (int64_t)cb) * sub_h;
        if (w > 0 && w <= 65535 && h > 0 && h <= 65535) {
            out->width = (int)w;
            out->height = (int)h;
        }
    }
    uint32_t bd_luma_m8 = h264_br_ue(&br);
    uint32_t bd_chroma_m8 = h264_br_ue(&br);
    if (bd_luma_m8 > 8 || bd_chroma_m8 > 8) {
        return 0;
    }
    int bd_luma = (int)bd_luma_m8 + 8;
    int bd_chroma = (int)bd_chroma_m8 + 8;
    out->bit_depth_luma = bd_luma;
    out->bit_depth_chroma = bd_chroma;
    out->bit_depth = bd_luma > bd_chroma ? bd_luma : bd_chroma;
    int log2_poc = (int)h264_br_ue(&br) + 4;
    if (log2_poc < 4 || log2_poc > 16) {
        return 0;
    }
    int sub_ord = (int)h264_br_u(&br, 1);
    out->start_i = sub_ord ? 0 : out->max_sub_m1;
    out->ord_start_bit = br.pos;
    out->max_dpb = 1;
    out->max_reorder = 0;
    for (int i = out->start_i; i <= out->max_sub_m1 && !br.err; i++) {
        out->dpb[i] = (int)h264_br_ue(&br) + 1;
        out->reorder[i] = (int)h264_br_ue(&br);
        out->lat[i] = (int)h264_br_ue(&br);
        if (out->dpb[i] > out->max_dpb) {
            out->max_dpb = out->dpb[i];
        }
        if (out->reorder[i] > out->max_reorder) {
            out->max_reorder = out->reorder[i];
        }
    }
    out->ord_end_bit = br.pos;
    uint32_t log2_min_cb_m3 = h264_br_ue(&br);
    uint32_t log2_diff_cb = h264_br_ue(&br);
    if (log2_min_cb_m3 > 3 || log2_diff_cb > 6) {
        return 0;
    }
    out->log2_ctu_size = (int)(log2_min_cb_m3 + 3 + log2_diff_cb);
    for (int i = 0; i < 4 && !br.err; i++) {
        (void)h264_br_ue(&br);
    }
    if (h264_br_u(&br, 1) != 0 && !br.err) { // scaling_list_enabled_flag
        if (h264_br_u(&br, 1) != 0 && !br.err) { // sps_scaling_list_data_present_flag
            for (int sz = 0; sz < 4 && !br.err; sz++) {
                int n_mat = sz == 3 ? 2 : 6;
                for (int m = 0; m < n_mat && !br.err; m++) {
                    if (h264_br_u(&br, 1) == 0) {
                        (void)h264_br_ue(&br);
                    } else {
                        int coef = 1 << (4 + (sz << 1));
                        if (coef > 64) {
                            coef = 64;
                        }
                        if (sz > 1) {
                            (void)h264_br_se(&br);
                        }
                        for (int k = 0; k < coef && !br.err; k++) {
                            (void)h264_br_se(&br);
                        }
                    }
                }
            }
        }
    }
    (void)h264_br_u(&br, 2); // amp, sao
    if (h264_br_u(&br, 1) != 0 && !br.err) { // pcm_enabled_flag
        (void)h264_br_u(&br, 8);
        (void)h264_br_ue(&br);
        (void)h264_br_ue(&br);
        (void)h264_br_u(&br, 1);
    }
    uint32_t num_st_rps = h264_br_ue(&br);
    if (num_st_rps > 64) {
        return 0;
    }
    int num_delta[65] = {0};
    for (uint32_t idx = 0; idx < num_st_rps && !br.err; idx++) {
        int inter = idx == 0 ? 0 : (int)h264_br_u(&br, 1);
        if (inter) {
            (void)h264_br_u(&br, 1);
            (void)h264_br_ue(&br);
            int prev_n = num_delta[idx - 1];
            int cnt = 0;
            for (int j = 0; j <= prev_n && !br.err; j++) {
                int used = (int)h264_br_u(&br, 1);
                int use_d = used ? 1 : (int)h264_br_u(&br, 1);
                if (use_d) {
                    cnt++;
                }
            }
            num_delta[idx] = cnt;
        } else {
            uint32_t n_neg = h264_br_ue(&br);
            uint32_t n_pos = h264_br_ue(&br);
            if (n_neg + n_pos > 32) {
                return 0;
            }
            for (uint32_t j = 0; j < n_neg && !br.err; j++) {
                (void)h264_br_ue(&br);
                (void)h264_br_u(&br, 1);
            }
            for (uint32_t j = 0; j < n_pos && !br.err; j++) {
                (void)h264_br_ue(&br);
                (void)h264_br_u(&br, 1);
            }
            num_delta[idx] = (int)(n_neg + n_pos);
        }
    }
    if (h264_br_u(&br, 1) != 0 && !br.err) { // long_term_ref_pics_present_flag
        uint32_t n_lt = h264_br_ue(&br);
        if (n_lt > 32) {
            return 0;
        }
        for (uint32_t i = 0; i < n_lt && !br.err; i++) {
            (void)h264_br_u(&br, log2_poc);
            (void)h264_br_u(&br, 1);
        }
    }
    (void)h264_br_u(&br, 2); // temporal_mvp, strong_intra_smoothing
    int field_seq = 0;
    out->vui_flag_bit = br.pos;
    out->has_vui = (int)h264_br_u(&br, 1); // vui_parameters_present_flag
    if (out->has_vui && !br.err) {
        if (h264_br_u(&br, 1) != 0) {
            read_itu_sar(&br, &out->sar_num, &out->sar_den);
        }
        if (h264_br_u(&br, 1) != 0) {
            (void)h264_br_u(&br, 1);
        }
        out->vst_start_bit = br.pos;
        out->has_vst = (int)h264_br_u(&br, 1); // video_signal_type_present_flag
        if (out->has_vst) {
            out->video_format = (int)h264_br_u(&br, 3);
            out->full_range = (int)h264_br_u(&br, 1);
            out->colours = read_colours(&br);
        }
        out->vst_end_bit = br.pos;
        if (h264_br_u(&br, 1) != 0) {
            (void)h264_br_ue(&br);
            (void)h264_br_ue(&br);
        }
        (void)h264_br_u(&br, 1); // neutral_chroma_indication_flag
        field_seq = (int)h264_br_u(&br, 1);
    }
    out->interlaced = field_seq || (intl && !prog);
    return !br.err;
}

static int smart_record_src_hevc_sps(copied_t *c, const AVCodecParameters *par, const uint8_t *nalu, int nalu_len) {
    uint8_t rbsp[4096];
    hevc_ps_info_t sps;
    if (!hevc_parse_sps(nalu, nalu_len, &sps, rbsp, (int)sizeof(rbsp), NULL)) {
        return 0;
    }
    if (sps.interlaced) {
        return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: interlaced HEVC stream cannot mix with progressive bridges");
    }
    if (sps.chroma_format != 1 || sps.bit_depth != 8) {
        return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: non-8-bit 4:2:0 HEVC stream cannot mix with 8-bit bridges");
    }
    note_colours(c, &sps.colours);
    c->src_sps_parsed = 1;
    if (sps.level_idc > c->src_max_level) {
        c->src_max_level = sps.level_idc;
    }
    int reorder = sps.max_reorder;
    if (sps.max_reorder > c->cur_input_reorder) {
        c->cur_input_reorder = sps.max_reorder;
    }
    int dpb = sps.max_dpb;
    if (par != NULL && par->video_delay > reorder) {
        reorder = par->video_delay;
    }
    if (reorder > 16) {
        reorder = 16;
    }
    if (dpb < reorder + 1) {
        dpb = reorder + 1;
    }
    if (dpb > 16) {
        dpb = 16;
    }
    if (reorder > c->src_max_reorder) {
        c->src_max_reorder = reorder;
    }
    if (dpb > c->src_max_dpb) {
        c->src_max_dpb = dpb;
    }
    return 0;
}

// Rewrites a bridge HEVC VPS (32) or SPS (33) so general_level_idc, max_dec_pic_buffering, and max_num_reorder_pics
// are at least as large as the global maxima across all source inputs, keeping VPS and SPS consistent for FFmpeg/AVFoundation,
// and the VUI of an SPS (33) says of the colours what `said` has.
static int smart_patch_hevc_bridge_nalu(const copied_t *c, const uint8_t *nalu, int nalu_len, int is_vps, uint8_t *out, int out_cap) {
    int want_hdr_cfg = c->src_sps_parsed && (c->src_max_reorder > 0 || c->src_max_dpb > 1 || c->src_max_level > 0);
    if (nalu_len < 15 || nalu_len > 4096) {
        return 0;
    }
    uint8_t rbsp[4096];
    int rlen = 0;
    hevc_ps_info_t ps;
    int ok = is_vps ? hevc_parse_vps(nalu, nalu_len, &ps, rbsp, (int)sizeof(rbsp), &rlen)
                    : hevc_parse_sps(nalu, nalu_len, &ps, rbsp, (int)sizeof(rbsp), &rlen);
    if (!ok || (ps.level_bit & 7) != 0) {
        return 0;
    }
    int want_reorder = want_hdr_cfg && c->src_max_reorder > ps.max_reorder ? c->src_max_reorder : ps.max_reorder;
    int want_dpb = want_hdr_cfg && c->src_max_dpb > ps.max_dpb ? c->src_max_dpb : ps.max_dpb;
    if (want_dpb < want_reorder + 1) {
        want_dpb = want_reorder + 1;
    }
    if (want_dpb > 16) {
        want_dpb = 16;
    }
    int want_level = want_hdr_cfg && c->src_max_level > ps.level_idc ? c->src_max_level : ps.level_idc;
    int needs_ord = 0;
    if (want_hdr_cfg) {
        for (int i = ps.start_i; i <= ps.max_sub_m1; i++) {
            if (ps.dpb[i] < want_dpb || ps.reorder[i] < want_reorder) {
                needs_ord = 1;
                break;
            }
        }
    }
    int needs_level = want_hdr_cfg && ps.level_idc < want_level;
    int needs_colour = !is_vps && needs_colours(c, ps.full_range, is_full_range(c), &ps.colours);
    if (!needs_ord && !needs_level && !needs_colour) {
        return 0;
    }
    int payload_bits = hevc_rbsp_payload_bits(rbsp, rlen);
    if (payload_bits < ps.ord_end_bit || (needs_colour && (payload_bits <= ps.vui_flag_bit || (ps.has_vui && payload_bits < ps.vst_end_bit)))) {
        return 0;
    }
    if (needs_level) {
        rbsp[ps.level_bit >> 3] = (uint8_t)want_level;
    }
    uint8_t new_rbsp[4096];
    h264_bw_t bw = {new_rbsp, (int)sizeof(new_rbsp), 0, 0};
    int cur = 0;
    if (needs_ord) {
        h264_bw_copy_bit_range(&bw, rbsp, cur, ps.ord_start_bit);
        for (int i = ps.start_i; i <= ps.max_sub_m1; i++) {
            int d = ps.dpb[i] < want_dpb ? want_dpb : ps.dpb[i];
            int r = ps.reorder[i] < want_reorder ? want_reorder : ps.reorder[i];
            if (d < r + 1) {
                d = r + 1;
            }
            if (d > 16) {
                d = 16;
            }
            h264_bw_put_ue(&bw, (uint32_t)(d - 1));
            h264_bw_put_ue(&bw, (uint32_t)r);
            h264_bw_put_ue(&bw, (uint32_t)ps.lat[i]);
        }
        cur = ps.ord_end_bit;
    }
    if (needs_colour) {
        if (ps.has_vui) {
            int vf = ps.has_vst ? ps.video_format : 5;
            int fr = is_full_range(c);
            h264_bw_copy_bit_range(&bw, rbsp, cur, ps.vst_start_bit);
            smart_put_vui_vst(&bw, vf, fr, &c->said);
            cur = ps.vst_end_bit;
        } else {
            h264_bw_copy_bit_range(&bw, rbsp, cur, ps.vui_flag_bit);
            h264_bw_put_bit(&bw, 1); // vui_parameters_present_flag = 1
            h264_bw_put_bit(&bw, 0); // aspect_ratio_info_present_flag = 0
            h264_bw_put_bit(&bw, 0); // overscan_info_present_flag = 0
            smart_put_vui_vst(&bw, 5, is_full_range(c), &c->said);
            for (int i = 0; i < 7; i++) {
                h264_bw_put_bit(&bw, 0); // chroma_loc..bitstream_restriction = 0
            }
            cur = ps.vui_flag_bit + 1;
        }
    }
    h264_bw_copy_bit_range(&bw, rbsp, cur, payload_bits);
    int new_rlen = h264_bw_finish_rbsp(&bw);
    if (new_rlen <= 0) {
        return 0;
    }
    int ebsp_len = hevc_rbsp_to_ebsp(nalu[0], nalu[1], new_rbsp, new_rlen, out, out_cap);
    return ebsp_len > 0 ? ebsp_len : 0;
}

static int smart_valid_length_prefixed_nalus(const AVCodecParameters *par, const uint8_t *data, int len) {
    if (par->codec_id != AV_CODEC_ID_H264 && par->codec_id != AV_CODEC_ID_HEVC) {
        return 1;
    }
    const uint8_t *ed = par->extradata;
    int ed_len = par->extradata_size;
    int nal_len_size = 0;
    if (par->codec_id == AV_CODEC_ID_H264 && ed != NULL && ed_len >= 7 && ed[0] == 1) {
        nal_len_size = (ed[4] & 3) + 1;
    } else if (par->codec_id == AV_CODEC_ID_HEVC && ed != NULL && ed_len >= 23 && ed[0] == 1) {
        nal_len_size = (ed[21] & 3) + 1;
    } else {
        return 1;
    }
    if (len <= 0) {
        return 0;
    }
    int pos = 0;
    while (pos < len) {
        if (pos + nal_len_size > len) {
            return 0;
        }
        uint32_t n = 0;
        for (int i = 0; i < nal_len_size; i++) {
            n = (n << 8) | data[pos + i];
        }
        pos += nal_len_size;
        if (n == 0 || n > (uint32_t)(len - pos)) {
            return 0;
        }
        pos += (int)n;
    }
    return pos == len;
}

static int smart_h264_find_start_code(const uint8_t *data, int len, int pos, int *sc_len) {
    for (int i = pos; i + 2 < len; i++) {
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                *sc_len = 3;
                return i;
            }
            if (i + 3 < len && data[i + 2] == 0 && data[i + 3] == 1) {
                *sc_len = 4;
                return i;
            }
        }
    }
    return -1;
}

static int smart_avcc_has_sps_pps(const uint8_t *data, int len) {
    int has_sps = 0, has_pps = 0;
    int pos = 0;
    while (pos + 4 <= len) {
        uint32_t n = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                     ((uint32_t)data[pos + 2] << 8) | (uint32_t)data[pos + 3];
        pos += 4;
        if (n == 0 || n > (uint32_t)(len - pos)) {
            return 0;
        }
        int nt = data[pos] & 0x1f;
        has_sps |= nt == 7;
        has_pps |= nt == 8;
        pos += (int)n;
    }
    return has_sps && has_pps;
}

static int smart_annexb_scan(const uint8_t *data, int len, int *has_sps, int *has_pps, int *has_idr) {
    *has_sps = 0;
    *has_pps = 0;
    *has_idr = 0;
    int sc_len = 0;
    int p = smart_h264_find_start_code(data, len, 0, &sc_len);
    int n_nalus = 0;
    while (p >= 0) {
        int nalu_start = p + sc_len;
        int next_sc = 0;
        int next = smart_h264_find_start_code(data, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && data[nalu_end - 1] == 0) {
            nalu_end--;
        }
        if (nalu_end > nalu_start) {
            int nt = data[nalu_start] & 0x1f;
            *has_sps |= nt == 7;
            *has_pps |= nt == 8;
            *has_idr |= nt == 5;
            n_nalus++;
        }
        p = next;
        sc_len = next_sc;
    }
    return n_nalus > 0;
}

static int smart_hvcc_has_vps_sps_pps(const uint8_t *data, int len) {
    int has_vps = 0, has_sps = 0, has_pps = 0;
    int pos = 0;
    while (pos + 4 <= len) {
        uint32_t n = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                     ((uint32_t)data[pos + 2] << 8) | (uint32_t)data[pos + 3];
        pos += 4;
        if (n == 0 || n > (uint32_t)(len - pos)) {
            return 0;
        }
        int nt = (data[pos] >> 1) & 0x3f;
        has_vps |= nt == 32;
        has_sps |= nt == 33;
        has_pps |= nt == 34;
        pos += (int)n;
    }
    return has_vps && has_sps && has_pps;
}

static int smart_hevc_annexb_scan(const uint8_t *data, int len, int *has_vps, int *has_sps, int *has_pps, int *has_irap) {
    *has_vps = 0;
    *has_sps = 0;
    *has_pps = 0;
    *has_irap = 0;
    int sc_len = 0;
    int p = smart_h264_find_start_code(data, len, 0, &sc_len);
    int n_nalus = 0;
    while (p >= 0) {
        int nalu_start = p + sc_len;
        int next_sc = 0;
        int next = smart_h264_find_start_code(data, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && data[nalu_end - 1] == 0) {
            nalu_end--;
        }
        if (nalu_end > nalu_start + 1) {
            int nt = (data[nalu_start] >> 1) & 0x3f;
            *has_vps |= nt == 32;
            *has_sps |= nt == 33;
            *has_pps |= nt == 34;
            *has_irap |= nt >= 16 && nt <= 21;
            n_nalus++;
        }
        p = next;
        sc_len = next_sc;
    }
    return n_nalus > 0;
}

static int smart_set_active_hevc_ed(copied_t *c, const uint8_t *ed, int len) {
    if (ed == NULL || len <= 0) {
        free(c->active_hevc_ed);
        c->active_hevc_ed = NULL;
        c->active_hevc_ed_len = 0;
        return 0;
    }
    uint8_t *copy = malloc((size_t)len);
    if (copy == NULL) {
        return AVERROR(ENOMEM);
    }
    memcpy(copy, ed, (size_t)len);
    free(c->active_hevc_ed);
    c->active_hevc_ed = copy;
    c->active_hevc_ed_len = len;
    return 0;
}

static int smart_attach_hevc_ed_if_changed(copied_t *c, AVPacket *p, const uint8_t *ed, int len) {
    if (!c->smart_video || c->video_codec_id != AV_CODEC_ID_HEVC || ed == NULL || len <= 0) {
        return 0;
    }
    if (c->active_hevc_ed != NULL && c->active_hevc_ed_len == len &&
        memcmp(c->active_hevc_ed, ed, (size_t)len) == 0) {
        return 0;
    }
    uint8_t *sd = av_packet_new_side_data(p, AV_PKT_DATA_NEW_EXTRADATA, (size_t)len);
    if (sd == NULL) {
        return AVERROR(ENOMEM);
    }
    memcpy(sd, ed, (size_t)len);
    return smart_set_active_hevc_ed(c, ed, len);
}

// Builds an ISO/IEC 14496-15 hvcC record for `hvc1` from Annex B parameter sets via FFmpeg's own muxer (`sets_film`),
// so chroma format, bit depth, spatial segmentation and further layers (such as Apple's transparent layer) all come from FFmpeg.
static int smart_hevc_hvcc_from_annexb(const uint8_t *annexb, int annexb_len, uint8_t **out, int *out_len) {
    *out = NULL;
    *out_len = 0;
    if (annexb == NULL || annexb_len <= 0 || annexb_len > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        return AVERROR_INVALIDDATA;
    }
    uint8_t *copy = av_mallocz((size_t)annexb_len + AV_INPUT_BUFFER_PADDING_SIZE);
    if (copy == NULL) {
        return AVERROR(ENOMEM);
    }
    memcpy(copy, annexb, (size_t)annexb_len);
    int copy_len = annexb_len;
    if (sets_any_endless(copy, &copy_len)) {
        av_free(copy);
        return AVERROR_INVALIDDATA;
    }
    AVCodecParameters *par = avcodec_parameters_alloc();
    if (par == NULL) {
        av_free(copy);
        return AVERROR(ENOMEM);
    }
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id = AV_CODEC_ID_HEVC;
    par->codec_tag = MKTAG('h', 'v', 'c', '1');
    par->width = 64;
    par->height = 64;
    par->extradata = copy;
    par->extradata_size = copy_len;
    AVStream dummy = {0};
    dummy.codecpar = par;
    sets_film_t film = {0};
    int rc = sets_film(av_guess_format("mp4", NULL, NULL), &dummy, &film);
    avcodec_parameters_free(&par);
    if (rc <= 0) {
        av_free(film.bytes);
        return rc < 0 ? rc : AVERROR_INVALIDDATA;
    }
    uint8_t *buf = malloc((size_t)rc);
    if (buf == NULL) {
        av_free(film.bytes);
        return AVERROR(ENOMEM);
    }
    memcpy(buf, film.bytes + film.at, (size_t)rc);
    av_free(film.bytes);
    *out = buf;
    *out_len = rc;
    return 0;
}

// Builds either a valid ISO/IEC 14496-15 hvcC record (when `is_avcc == 1`) or an Annex B VPS+SPS+PPS buffer
// (when `is_avcc == 0`, which movenc converts to hvcC via ff_isom_write_hvcc) for a multi-stsd hvc1 entry.
static int smart_build_hevc_extradata(int is_avcc, const uint8_t *vps, int vps_len, const uint8_t *sps, int sps_len,
                                      const uint8_t *pps, int pps_len, uint8_t **out, int *out_len) {
    *out = NULL;
    *out_len = 0;
    if (vps == NULL || vps_len <= 2 || sps == NULL || sps_len <= 2 || pps == NULL || pps_len <= 2 ||
        vps_len > 65535 || sps_len > 65535 || pps_len > 65535) {
        return AVERROR_INVALIDDATA;
    }
    int total = 12 + vps_len + sps_len + pps_len;
    uint8_t *buf = malloc((size_t)total);
    if (buf == NULL) {
        return AVERROR(ENOMEM);
    }
    int o = 0;
    const uint8_t *nals[3] = {vps, sps, pps};
    const int lens[3] = {vps_len, sps_len, pps_len};
    for (int i = 0; i < 3; i++) {
        buf[o++] = 0;
        buf[o++] = 0;
        buf[o++] = 0;
        buf[o++] = 1;
        memcpy(buf + o, nals[i], (size_t)lens[i]);
        o += lens[i];
    }
    if (!is_avcc) {
        *out = buf;
        *out_len = o;
        return 0;
    }
    int rc = smart_hevc_hvcc_from_annexb(buf, o, out, out_len);
    free(buf);
    return rc;
}

static int smart_convert_bridge_packet(const copied_t *c, const uint8_t *data, int len, uint8_t **out, int *out_len,
                                       uint8_t **out_ed, int *out_ed_len,
                                       int *has_vps, int *has_sps, int *has_pps, int *has_idr) {
    *out = NULL;
    *out_len = 0;
    if (out_ed != NULL) {
        *out_ed = NULL;
    }
    if (out_ed_len != NULL) {
        *out_ed_len = 0;
    }
    int is_hevc = c->video_codec_id == AV_CODEC_ID_HEVC;
    *has_vps = !is_hevc;
    *has_sps = 0;
    *has_pps = 0;
    *has_idr = 0;
    int sc_len = 0;
    int p = smart_h264_find_start_code(data, len, 0, &sc_len);
    if (p < 0) {
        return AVERROR_INVALIDDATA;
    }
    int64_t total = 0;
    int q = p, qsc = sc_len;
    while (q >= 0) {
        int nalu_start = q + qsc;
        int next_sc = 0;
        int next = smart_h264_find_start_code(data, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && data[nalu_end - 1] == 0) {
            nalu_end--;
        }
        int n = nalu_end - nalu_start;
        if (n > 0) {
            int plen = 0;
            uint8_t patched[6144];
            if (is_hevc) {
                int nt = (data[nalu_start] >> 1) & 0x3f;
                // Keep patched VPS/SPS/PPS in-band (HVCC) AND also emit hvcC via out_ed so both
                // Apple AVFoundation (multi-stsd hvc1) and Chrome <video> (in-band PS) switch cleanly.
                if (nt == 32 || nt == 33) {
                    plen = smart_patch_hevc_bridge_nalu(c, data + nalu_start, n, nt == 32, patched, (int)sizeof(patched));
                }
            } else if ((data[nalu_start] & 0x1f) == 7) {
                plen = smart_patch_bridge_sps(c, data + nalu_start, n, patched, (int)sizeof(patched), 1);
            }
            total += 4 + (int64_t)(plen > 0 ? plen : n);
        }
        q = next;
        qsc = next_sc;
    }
    if (total <= 0 || total > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        return AVERROR_INVALIDDATA;
    }
    uint8_t *buf = malloc((size_t)total);
    if (buf == NULL) {
        return AVERROR(ENOMEM);
    }
    uint8_t vps_buf[2048], sps_buf[6144], pps_buf[2048];
    int vps_len = 0, sps_len = 0, pps_len = 0;
    int dst = 0;
    q = p;
    qsc = sc_len;
    while (q >= 0) {
        int nalu_start = q + qsc;
        int next_sc = 0;
        int next = smart_h264_find_start_code(data, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && data[nalu_end - 1] == 0) {
            nalu_end--;
        }
        int n = nalu_end - nalu_start;
        if (n > 0) {
            uint8_t patched[6144];
            const uint8_t *src = data + nalu_start;
            int slen = n;
            if (is_hevc) {
                int nt = (data[nalu_start] >> 1) & 0x3f;
                *has_vps |= nt == 32;
                *has_sps |= nt == 33;
                *has_pps |= nt == 34;
                *has_idr |= nt >= 16 && nt <= 21;
                if (nt == 32 || nt == 33) {
                    int plen = smart_patch_hevc_bridge_nalu(c, src, n, nt == 32, patched, (int)sizeof(patched));
                    if (plen > 0) {
                        src = patched;
                        slen = plen;
                    }
                }
                if (nt == 32 && vps_len == 0 && slen <= (int)sizeof(vps_buf)) {
                    memcpy(vps_buf, src, (size_t)slen);
                    vps_len = slen;
                } else if (nt == 33 && sps_len == 0 && slen <= (int)sizeof(sps_buf)) {
                    memcpy(sps_buf, src, (size_t)slen);
                    sps_len = slen;
                } else if (nt == 34 && pps_len == 0 && slen <= (int)sizeof(pps_buf)) {
                    memcpy(pps_buf, src, (size_t)slen);
                    pps_len = slen;
                }
            } else {
                int nt = data[nalu_start] & 0x1f;
                *has_sps |= nt == 7;
                *has_pps |= nt == 8;
                *has_idr |= nt == 5;
                if (nt == 7) {
                    int plen = smart_patch_bridge_sps(c, src, n, patched, (int)sizeof(patched), 1);
                    if (plen > 0) {
                        src = patched;
                        slen = plen;
                    }
                }
            }
            if (c->is_avcc) {
                buf[dst++] = (uint8_t)((uint32_t)slen >> 24);
                buf[dst++] = (uint8_t)((uint32_t)slen >> 16);
                buf[dst++] = (uint8_t)((uint32_t)slen >> 8);
                buf[dst++] = (uint8_t)((uint32_t)slen);
            } else {
                buf[dst++] = 0;
                buf[dst++] = 0;
                buf[dst++] = 0;
                buf[dst++] = 1;
            }
            memcpy(buf + dst, src, (size_t)slen);
            dst += slen;
        }
        q = next;
        qsc = next_sc;
    }
    if (is_hevc && out_ed != NULL && out_ed_len != NULL && vps_len > 0 && sps_len > 0 && pps_len > 0) {
        int ed_rc = smart_build_hevc_extradata(c->is_avcc, vps_buf, vps_len, sps_buf, sps_len, pps_buf, pps_len, out_ed, out_ed_len);
        if (ed_rc < 0) {
            free(buf);
            return ed_rc;
        }
    }
    *out = buf;
    *out_len = dst;
    return 0;
}

static int smart_scan_hevc_sps_info(copied_t *c, const AVCodecParameters *par) {
    const uint8_t *ed = par->extradata;
    int len = par->extradata_size;
    if (ed == NULL || len < 15) {
        return AVERROR_INVALIDDATA;
    }
    if (len >= 23 && ed[0] == 1) {
        if ((ed[21] & 3) != 3) {
            return AVERROR_INVALIDDATA;
        }
        int num_arrays = ed[22];
        int pos = 23;
        int has_sps = 0;
        for (int a = 0; a < num_arrays; a++) {
            if (pos + 3 > len) {
                return AVERROR_INVALIDDATA;
            }
            int arr_nt = ed[pos] & 0x3f;
            int cnt = ((int)ed[pos + 1] << 8) | ed[pos + 2];
            pos += 3;
            for (int i = 0; i < cnt; i++) {
                if (pos + 2 > len) {
                    return AVERROR_INVALIDDATA;
                }
                int n = ((int)ed[pos] << 8) | ed[pos + 1];
                pos += 2;
                if (n <= 0 || pos + n > len) {
                    return AVERROR_INVALIDDATA;
                }
                if (arr_nt == 33 || ((ed[pos] >> 1) & 0x3f) == 33) {
                    has_sps = 1;
                    int sps_rc = smart_record_src_hevc_sps(c, par, ed + pos, n);
                    if (sps_rc < 0) {
                        return sps_rc;
                    }
                }
                pos += n;
            }
        }
        return has_sps ? 0 : AVERROR_INVALIDDATA;
    }
    int sc_len = 0;
    int p = smart_h264_find_start_code(ed, len, 0, &sc_len);
    if (p < 0) {
        return AVERROR_INVALIDDATA;
    }
    int has_sps = 0;
    while (p >= 0) {
        int nalu_start = p + sc_len;
        int next_sc = 0;
        int next = smart_h264_find_start_code(ed, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && ed[nalu_end - 1] == 0) {
            nalu_end--;
        }
        int n = nalu_end - nalu_start;
        if (n > 1 && ((ed[nalu_start] >> 1) & 0x3f) == 33) {
            has_sps = 1;
            int sps_rc = smart_record_src_hevc_sps(c, par, ed + nalu_start, n);
            if (sps_rc < 0) {
                return sps_rc;
            }
        }
        p = next;
        sc_len = next_sc;
    }
    return has_sps ? 0 : AVERROR_INVALIDDATA;
}

static int smart_extract_hevc_vps_sps_pps(copied_t *c, const AVCodecParameters *par) {
    const uint8_t *ed = par->extradata;
    int len = par->extradata_size;
    if (ed == NULL || len < 15) {
        return AVERROR_INVALIDDATA;
    }
    if (len >= 23 && ed[0] == 1) {
        if ((ed[21] & 3) != 3) {
            return AVERROR_INVALIDDATA;
        }
        int num_arrays = ed[22];
        int pos = 23;
        int64_t total = 0;
        int has_vps = 0, has_sps = 0, has_pps = 0;
        for (int a = 0; a < num_arrays; a++) {
            if (pos + 3 > len) {
                return AVERROR_INVALIDDATA;
            }
            int cnt = ((int)ed[pos + 1] << 8) | ed[pos + 2];
            pos += 3;
            for (int i = 0; i < cnt; i++) {
                if (pos + 2 > len) {
                    return AVERROR_INVALIDDATA;
                }
                int n = ((int)ed[pos] << 8) | ed[pos + 1];
                pos += 2;
                if (n <= 0 || pos + n > len) {
                    return AVERROR_INVALIDDATA;
                }
                int nt = (ed[pos] >> 1) & 0x3f;
                if (nt == 32 || nt == 33 || nt == 34) {
                    has_vps |= nt == 32;
                    has_sps |= nt == 33;
                    has_pps |= nt == 34;
                    total += 4 + n;
                }
                pos += n;
            }
        }
        if (!has_vps || !has_sps || !has_pps || total <= 0 || total > 65536) {
            return AVERROR_INVALIDDATA;
        }
        uint8_t *buf = malloc((size_t)total);
        if (buf == NULL) {
            return AVERROR(ENOMEM);
        }
        int dst = 0;
        const int order[3] = {32, 33, 34};
        for (int oi = 0; oi < 3; oi++) {
            pos = 23;
            for (int a = 0; a < num_arrays; a++) {
                int cnt = ((int)ed[pos + 1] << 8) | ed[pos + 2];
                pos += 3;
                for (int i = 0; i < cnt; i++) {
                    int n = ((int)ed[pos] << 8) | ed[pos + 1];
                    pos += 2;
                    int nt = (ed[pos] >> 1) & 0x3f;
                    if (nt == order[oi]) {
                        if (nt == 33) {
                            int sps_rc = smart_record_src_hevc_sps(c, par, ed + pos, n);
                            if (sps_rc < 0) {
                                free(buf);
                                return sps_rc;
                            }
                        }
                        buf[dst++] = (uint8_t)((uint32_t)n >> 24);
                        buf[dst++] = (uint8_t)((uint32_t)n >> 16);
                        buf[dst++] = (uint8_t)((uint32_t)n >> 8);
                        buf[dst++] = (uint8_t)((uint32_t)n);
                        memcpy(buf + dst, ed + pos, (size_t)n);
                        dst += n;
                    }
                    pos += n;
                }
            }
        }
        uint8_t *hvcc = malloc((size_t)len);
        if (hvcc == NULL) {
            free(buf);
            return AVERROR(ENOMEM);
        }
        memcpy(hvcc, ed, (size_t)len);
        free(c->src_sps_pps);
        free(c->src_hevc_ed);
        c->is_avcc = 1;
        c->input_is_annexb_hevc = 0;
        c->src_sps_pps = buf;
        c->src_sps_pps_len = dst;
        c->src_hevc_ed = hvcc;
        c->src_hevc_ed_len = len;
        return 0;
    }
    int sc_len = 0;
    int p = smart_h264_find_start_code(ed, len, 0, &sc_len);
    if (p < 0) {
        return AVERROR_INVALIDDATA;
    }
    int64_t total = 0;
    int has_vps = 0, has_sps = 0, has_pps = 0;
    int q = p, qsc = sc_len;
    while (q >= 0) {
        int nalu_start = q + qsc;
        int next_sc = 0;
        int next = smart_h264_find_start_code(ed, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && ed[nalu_end - 1] == 0) {
            nalu_end--;
        }
        int n = nalu_end - nalu_start;
        if (n > 1) {
            int nt = (ed[nalu_start] >> 1) & 0x3f;
            if (nt == 32 || nt == 33 || nt == 34) {
                has_vps |= nt == 32;
                has_sps |= nt == 33;
                has_pps |= nt == 34;
                total += 4 + n;
            }
        }
        q = next;
        qsc = next_sc;
    }
    if (!has_vps || !has_sps || !has_pps || total <= 0 || total > 65536) {
        return AVERROR_INVALIDDATA;
    }
    uint8_t *buf = malloc((size_t)total);
    if (buf == NULL) {
        return AVERROR(ENOMEM);
    }
    int dst = 0;
    const int order[3] = {32, 33, 34};
    for (int oi = 0; oi < 3; oi++) {
        q = p;
        qsc = sc_len;
        while (q >= 0) {
            int nalu_start = q + qsc;
            int next_sc = 0;
            int next = smart_h264_find_start_code(ed, len, nalu_start, &next_sc);
            int nalu_end = next >= 0 ? next : len;
            while (nalu_end > nalu_start && ed[nalu_end - 1] == 0) {
                nalu_end--;
            }
            int n = nalu_end - nalu_start;
            if (n > 1) {
                int nt = (ed[nalu_start] >> 1) & 0x3f;
                if (nt == order[oi]) {
                    if (nt == 33) {
                        int sps_rc = smart_record_src_hevc_sps(c, par, ed + nalu_start, n);
                        if (sps_rc < 0) {
                            free(buf);
                            return sps_rc;
                        }
                    }
                    // Always format HEVC parameter sets as 4-byte length-prefixed HVCC so movenc never
                    // runs ff_hevc_annexb2mp4 (which strips in-band PS for hvc1).
                    buf[dst++] = (uint8_t)((uint32_t)n >> 24);
                    buf[dst++] = (uint8_t)((uint32_t)n >> 16);
                    buf[dst++] = (uint8_t)((uint32_t)n >> 8);
                    buf[dst++] = (uint8_t)((uint32_t)n);
                    memcpy(buf + dst, ed + nalu_start, (size_t)n);
                    dst += n;
                }
            }
            q = next;
            qsc = next_sc;
        }
    }
    uint8_t *hvcc = NULL;
    int hvcc_len = 0;
    int ed_rc = smart_hevc_hvcc_from_annexb(ed, len, &hvcc, &hvcc_len);
    if (ed_rc < 0) {
        free(buf);
        return ed_rc;
    }
    free(c->src_sps_pps);
    free(c->src_hevc_ed);
    c->is_avcc = 1;
    c->input_is_annexb_hevc = 1;
    c->src_sps_pps = buf;
    c->src_sps_pps_len = dst;
    c->src_hevc_ed = hvcc;
    c->src_hevc_ed_len = hvcc_len;
    return 0;
}

// Scans H.264 SPS NALUs in `par->extradata` (AVCC or Annex B) to update `c->src_max_{reorder,dpb,level}`
// and reject interlaced streams, without replacing `c->src_sps_pps` of the currently active input.
static int smart_scan_h264_sps_info(copied_t *c, const AVCodecParameters *par) {
    const uint8_t *ed = par->extradata;
    int len = par->extradata_size;
    if (ed == NULL || len < 7) {
        return AVERROR_INVALIDDATA;
    }
    if (ed[0] == 1) {
        if ((ed[4] & 3) != 3) {
            return AVERROR_INVALIDDATA;
        }
        int pos = 5;
        int n_sps = ed[pos++] & 0x1f;
        if (n_sps <= 0) {
            return AVERROR_INVALIDDATA;
        }
        for (int i = 0; i < n_sps; i++) {
            if (pos + 2 > len) {
                return AVERROR_INVALIDDATA;
            }
            int n = ((int)ed[pos] << 8) | ed[pos + 1];
            pos += 2;
            if (n <= 0 || pos + n > len) {
                return AVERROR_INVALIDDATA;
            }
            int sps_rc = smart_record_src_sps(c, par, ed + pos, n);
            if (sps_rc < 0) {
                return sps_rc;
            }
            pos += n;
        }
        return 0;
    }
    int sc_len = 0;
    int p = smart_h264_find_start_code(ed, len, 0, &sc_len);
    if (p < 0) {
        return AVERROR_INVALIDDATA;
    }
    int has_sps = 0;
    while (p >= 0) {
        int nalu_start = p + sc_len;
        int next_sc = 0;
        int next = smart_h264_find_start_code(ed, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && ed[nalu_end - 1] == 0) {
            nalu_end--;
        }
        int n = nalu_end - nalu_start;
        if (n > 0 && (ed[nalu_start] & 0x1f) == 7) {
            has_sps = 1;
            int sps_rc = smart_record_src_sps(c, par, ed + nalu_start, n);
            if (sps_rc < 0) {
                return sps_rc;
            }
        }
        p = next;
        sc_len = next_sc;
    }
    return has_sps ? 0 : AVERROR_INVALIDDATA;
}

// Extracts source SPS+PPS from `par->extradata` (4-byte AVCC or Annex B) into `c->src_sps_pps`.
static int smart_extract_h264_sps_pps(copied_t *c, const AVCodecParameters *par) {
    const uint8_t *ed = par->extradata;
    int len = par->extradata_size;
    if (ed == NULL || len < 7) {
        return AVERROR_INVALIDDATA;
    }
    if (ed[0] == 1) {
        if ((ed[4] & 3) != 3) {
            return AVERROR_INVALIDDATA; // require 4-byte AVCC NAL length size
        }
        int pos = 5;
        int n_sps = ed[pos++] & 0x1f;
        if (n_sps <= 0) {
            return AVERROR_INVALIDDATA;
        }
        int scan = pos;
        int64_t total = 0;
        for (int i = 0; i < n_sps; i++) {
            if (scan + 2 > len) {
                return AVERROR_INVALIDDATA;
            }
            int n = ((int)ed[scan] << 8) | ed[scan + 1];
            scan += 2;
            if (n <= 0 || scan + n > len) {
                return AVERROR_INVALIDDATA;
            }
            total += 4 + n;
            scan += n;
        }
        if (scan >= len) {
            return AVERROR_INVALIDDATA;
        }
        int n_pps = ed[scan++];
        if (n_pps <= 0) {
            return AVERROR_INVALIDDATA;
        }
        for (int i = 0; i < n_pps; i++) {
            if (scan + 2 > len) {
                return AVERROR_INVALIDDATA;
            }
            int n = ((int)ed[scan] << 8) | ed[scan + 1];
            scan += 2;
            if (n <= 0 || scan + n > len) {
                return AVERROR_INVALIDDATA;
            }
            total += 4 + n;
            scan += n;
        }
        if (total <= 0 || total > 65536) {
            return AVERROR_INVALIDDATA;
        }
        uint8_t *buf = malloc((size_t)total);
        if (buf == NULL) {
            return AVERROR(ENOMEM);
        }
        int dst = 0;
        scan = pos;
        for (int i = 0; i < n_sps; i++) {
            int n = ((int)ed[scan] << 8) | ed[scan + 1];
            scan += 2;
            int sps_rc = smart_record_src_sps(c, par, ed + scan, n);
            if (sps_rc < 0) {
                free(buf);
                return sps_rc;
            }
            buf[dst++] = (uint8_t)((uint32_t)n >> 24);
            buf[dst++] = (uint8_t)((uint32_t)n >> 16);
            buf[dst++] = (uint8_t)((uint32_t)n >> 8);
            buf[dst++] = (uint8_t)((uint32_t)n);
            memcpy(buf + dst, ed + scan, (size_t)n);
            dst += n;
            scan += n;
        }
        scan++; // n_pps
        for (int i = 0; i < n_pps; i++) {
            int n = ((int)ed[scan] << 8) | ed[scan + 1];
            scan += 2;
            buf[dst++] = (uint8_t)((uint32_t)n >> 24);
            buf[dst++] = (uint8_t)((uint32_t)n >> 16);
            buf[dst++] = (uint8_t)((uint32_t)n >> 8);
            buf[dst++] = (uint8_t)((uint32_t)n);
            memcpy(buf + dst, ed + scan, (size_t)n);
            dst += n;
            scan += n;
        }
        if (c->src_sps_pps != NULL && !c->is_avcc) {
            free(buf);
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: cannot mix AVCC and Annex B framing");
        }
        free(c->src_sps_pps);
        c->is_avcc = 1;
        c->src_sps_pps = buf;
        c->src_sps_pps_len = dst;
        return 0;
    }
    int sc_len = 0;
    int p = smart_h264_find_start_code(ed, len, 0, &sc_len);
    if (p < 0) {
        return AVERROR_INVALIDDATA;
    }
    int64_t total = 0;
    int has_sps = 0, has_pps = 0;
    int q = p, qsc = sc_len;
    while (q >= 0) {
        int nalu_start = q + qsc;
        int next_sc = 0;
        int next = smart_h264_find_start_code(ed, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && ed[nalu_end - 1] == 0) {
            nalu_end--;
        }
        int n = nalu_end - nalu_start;
        if (n > 0) {
            int nt = ed[nalu_start] & 0x1f;
            if (nt == 7 || nt == 8) {
                has_sps |= nt == 7;
                has_pps |= nt == 8;
                total += 4 + n;
            }
        }
        q = next;
        qsc = next_sc;
    }
    if (!has_sps || !has_pps || total <= 0 || total > 65536) {
        return AVERROR_INVALIDDATA;
    }
    uint8_t *buf = malloc((size_t)total);
    if (buf == NULL) {
        return AVERROR(ENOMEM);
    }
    int dst = 0;
    q = p;
    qsc = sc_len;
    while (q >= 0) {
        int nalu_start = q + qsc;
        int next_sc = 0;
        int next = smart_h264_find_start_code(ed, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && ed[nalu_end - 1] == 0) {
            nalu_end--;
        }
        int n = nalu_end - nalu_start;
        if (n > 0) {
            int nt = ed[nalu_start] & 0x1f;
            if (nt == 7 || nt == 8) {
                if (nt == 7) {
                    int sps_rc = smart_record_src_sps(c, par, ed + nalu_start, n);
                    if (sps_rc < 0) {
                        free(buf);
                        return sps_rc;
                    }
                }
                buf[dst++] = 0;
                buf[dst++] = 0;
                buf[dst++] = 0;
                buf[dst++] = 1;
                memcpy(buf + dst, ed + nalu_start, (size_t)n);
                dst += n;
            }
        }
        q = next;
        qsc = next_sc;
    }
    if (c->src_sps_pps != NULL && c->is_avcc) {
        free(buf);
        return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: cannot mix Annex B and AVCC framing");
    }
    free(c->src_sps_pps);
    c->is_avcc = 0;
    c->src_sps_pps = buf;
    c->src_sps_pps_len = dst;
    return 0;
}

// Inspects inline H.264/HEVC SPS NALUs (before the first VCL slice) in a keyframe buffer.
// When `runtime_check` is 0 (pre-scan), records max reorder/DPB/level into `c`.
// When `runtime_check` is 1 (copy_video), rejects interlaced inline SPS and, if a bridge was already written,
// rejects any inline SPS whose reorder/DPB/level exceeds what earlier bridges were patched for.
static int smart_check_packet_inline_sps(copied_t *c, const AVCodecParameters *par, const uint8_t *data, int len,
                                         int is_avcc, int runtime_check, int *found_sps) {
    if (data == NULL || len < 5) {
        return 0;
    }
    int is_hevc = par->codec_id == AV_CODEC_ID_HEVC;
    if (is_avcc) {
        int pos = 0;
        while (pos + 4 <= len) {
            uint32_t n = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                         ((uint32_t)data[pos + 2] << 8) | (uint32_t)data[pos + 3];
            pos += 4;
            if (n == 0 || n > (uint32_t)(len - pos)) {
                break;
            }
            int nt = is_hevc ? ((data[pos] >> 1) & 0x3f) : (data[pos] & 0x1f);
            int is_sps = is_hevc ? (nt == 33) : (nt == 7);
            int is_vcl = is_hevc ? (nt < 32) : (nt >= 1 && nt <= 5);
            if (is_sps) {
                if (found_sps != NULL) {
                    *found_sps = 1;
                }
                if (!runtime_check || c->bridge_packets_written == 0) {
                    int rc = is_hevc ? smart_record_src_hevc_sps(c, par, data + pos, (int)n)
                                     : smart_record_src_sps(c, par, data + pos, (int)n);
                    if (rc < 0) {
                        return rc;
                    }
                } else if (is_hevc) {
                    uint8_t rbsp[4096];
                    hevc_ps_info_t sps;
                    if (hevc_parse_sps(data + pos, (int)n, &sps, rbsp, (int)sizeof(rbsp), NULL)) {
                        if (sps.interlaced || sps.chroma_format != 1 || sps.bit_depth != 8) {
                            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: incompatible inline HEVC SPS in copied keyframe");
                        }
                        int reorder = sps.max_reorder;
                        int dpb = sps.max_dpb;
                        if (par != NULL && par->video_delay > reorder) {
                            reorder = par->video_delay;
                        }
                        if (dpb < reorder + 1) {
                            dpb = reorder + 1;
                        }
                        if (reorder > c->src_max_reorder || dpb > c->src_max_dpb || sps.level_idc > c->src_max_level) {
                            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: inline HEVC SPS reorder depth exceeded pre-scanned bound");
                        }
                    }
                } else {
                    uint8_t rbsp[4096];
                    h264_sps_info_t sps;
                    if (h264_parse_sps(data + pos, (int)n, &sps, rbsp, (int)sizeof(rbsp), NULL)) {
                        if (!sps.frame_mbs_only) {
                            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: interlaced inline SPS in copied keyframe");
                        }
                        int reorder = 0, dpb = 1;
                        smart_sps_bounds(&sps, par, &reorder, &dpb);
                        if (reorder > c->src_max_reorder || dpb > c->src_max_dpb || sps.level_idc > c->src_max_level) {
                            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: inline SPS reorder depth exceeded pre-scanned bound");
                        }
                    }
                }
            } else if (is_vcl) {
                break;
            }
            pos += (int)n;
        }
        return 0;
    }
    int sc_len = 0;
    int p = smart_h264_find_start_code(data, len, 0, &sc_len);
    while (p >= 0) {
        int nalu_start = p + sc_len;
        int next_sc = 0;
        int next = smart_h264_find_start_code(data, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && data[nalu_end - 1] == 0) {
            nalu_end--;
        }
        int n = nalu_end - nalu_start;
        if (n > 0) {
            int nt = is_hevc ? ((data[nalu_start] >> 1) & 0x3f) : (data[nalu_start] & 0x1f);
            int is_sps = is_hevc ? (nt == 33) : (nt == 7);
            int is_vcl = is_hevc ? (nt < 32) : (nt >= 1 && nt <= 5);
            if (is_sps) {
                if (found_sps != NULL) {
                    *found_sps = 1;
                }
                if (!runtime_check || c->bridge_packets_written == 0) {
                    int rc = is_hevc ? smart_record_src_hevc_sps(c, par, data + nalu_start, n)
                                     : smart_record_src_sps(c, par, data + nalu_start, n);
                    if (rc < 0) {
                        return rc;
                    }
                } else if (is_hevc) {
                    uint8_t rbsp[4096];
                    hevc_ps_info_t sps;
                    if (hevc_parse_sps(data + nalu_start, n, &sps, rbsp, (int)sizeof(rbsp), NULL)) {
                        if (sps.interlaced || sps.chroma_format != 1 || sps.bit_depth != 8) {
                            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: incompatible inline HEVC SPS in copied keyframe");
                        }
                        int reorder = sps.max_reorder;
                        int dpb = sps.max_dpb;
                        if (par != NULL && par->video_delay > reorder) {
                            reorder = par->video_delay;
                        }
                        if (dpb < reorder + 1) {
                            dpb = reorder + 1;
                        }
                        if (reorder > c->src_max_reorder || dpb > c->src_max_dpb || sps.level_idc > c->src_max_level) {
                            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: inline HEVC SPS reorder depth exceeded pre-scanned bound");
                        }
                    }
                } else {
                    uint8_t rbsp[4096];
                    h264_sps_info_t sps;
                    if (h264_parse_sps(data + nalu_start, n, &sps, rbsp, (int)sizeof(rbsp), NULL)) {
                        if (!sps.frame_mbs_only) {
                            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: interlaced inline SPS in copied keyframe");
                        }
                        int reorder = 0, dpb = 1;
                        smart_sps_bounds(&sps, par, &reorder, &dpb);
                        if (reorder > c->src_max_reorder || dpb > c->src_max_dpb || sps.level_idc > c->src_max_level) {
                            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: inline SPS reorder depth exceeded pre-scanned bound");
                        }
                    }
                }
            } else if (is_vcl) {
                break;
            }
        }
        p = next;
        sc_len = next_sc;
    }
    return 0;
}

static int smart_probe_mp4_keyframe_sps(copied_t *c, AVIOContext *pb, const AVCodecParameters *par, int is_avcc,
                                        const AVIndexEntry *e, int *found_sps) {
    if (e == NULL || e->pos < 0 || e->size < 5) {
        return 0;
    }
    int is_hevc = par->codec_id == AV_CODEC_ID_HEVC;
    uint8_t buf[4096];
    int64_t off = e->pos;
    int64_t rem = e->size;
    int to_read = rem < (int64_t)sizeof(buf) ? (int)rem : (int)sizeof(buf);
    if (avio_seek(pb, off, SEEK_SET) < 0) {
        return 0;
    }
    int got = avio_read(pb, buf, to_read);
    if (got < 5) {
        return 0;
    }
    int rc = smart_check_packet_inline_sps(c, par, buf, got, is_avcc, 0, found_sps);
    if (rc < 0 || !is_avcc || got == rem) {
        return rc;
    }
    // If an AVCC/HVCC keyframe begins with a large non-VCL NALU (e.g. >4 KiB SEI), skip up to 8 non-VCL NALUs to reach any SPS.
    int pos = 0;
    int skipped = 0;
    while (skipped < 8) {
        if (pos + 4 > got) {
            break;
        }
        uint32_t n = ((uint32_t)buf[pos] << 24) | ((uint32_t)buf[pos + 1] << 16) |
                     ((uint32_t)buf[pos + 2] << 8) | (uint32_t)buf[pos + 3];
        if (n == 0) {
            break;
        }
        if (pos + 4 + (int64_t)n <= got) {
            int nt = is_hevc ? ((buf[pos + 4] >> 1) & 0x3f) : (buf[pos + 4] & 0x1f);
            if (is_hevc ? (nt < 32) : (nt >= 1 && nt <= 5)) {
                break;
            }
            pos += 4 + (int)n;
            continue;
        }
        int nt = pos + 4 < got ? (is_hevc ? ((buf[pos + 4] >> 1) & 0x3f) : (buf[pos + 4] & 0x1f)) : 0;
        if (is_hevc ? (nt < 32) : (nt >= 1 && nt <= 5)) {
            break;
        }
        int64_t next_off = off + pos + 4 + (int64_t)n;
        int64_t pkt_end = e->pos + e->size;
        if (next_off >= pkt_end) {
            break;
        }
        off = next_off;
        rem = pkt_end - off;
        to_read = rem < (int64_t)sizeof(buf) ? (int)rem : (int)sizeof(buf);
        if (avio_seek(pb, off, SEEK_SET) < 0) {
            break;
        }
        got = avio_read(pb, buf, to_read);
        if (got < 5) {
            break;
        }
        rc = smart_check_packet_inline_sps(c, par, buf, got, 1, 0, found_sps);
        if (rc < 0) {
            return rc;
        }
        pos = 0;
        skipped++;
    }
    return 0;
}

// Fast pre-scan of inline H.264/HEVC SPS NALUs in seekable MP4/MOV keyframes (such as re-cuts of previously joined exports,
// whose avcC/hvcC carries the first segment's SPS while later segments carry higher-reorder SPS NALUs inline).
// Probes keyframe 0, mid, last, and each kept part's starting keyframe first (<= ~3 extra reads on normal MP4s with
// zero inline SPS); only if an inline SPS is present does it scan up to 64 evenly spaced keyframes across the file.
static int smart_scan_inline_sps(copied_t *c, AVFormatContext *fmt, AVStream *st, int64_t r_start_us,
                                 const int64_t *parts, int n_parts, int input_idx) {
    if (fmt == NULL || fmt->pb == NULL || fmt->iformat == NULL || st == NULL ||
        strstr(fmt->iformat->name, "mp4") == NULL || (fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) == 0) {
        return 0;
    }
    const AVCodecParameters *par = st->codecpar;
    if (par == NULL || (par->codec_id != AV_CODEC_ID_H264 && par->codec_id != AV_CODEC_ID_HEVC)) {
        return 0;
    }
    int is_avcc = par->extradata != NULL && par->extradata[0] == 1 &&
                  par->extradata_size >= (par->codec_id == AV_CODEC_ID_HEVC ? 23 : 7);
    int n_idx = avformat_index_get_entries_count(st);
    if (n_idx <= 0) {
        return 0;
    }
    int n_kf = 0;
    for (int i = 0; i < n_idx; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (e != NULL && (e->flags & AVINDEX_KEYFRAME) != 0 && e->pos >= 0 && e->size >= 5) {
            n_kf++;
        }
    }
    if (n_kf <= 0) {
        return 0;
    }
    int *kfs = malloc((size_t)n_kf * sizeof(*kfs));
    if (kfs == NULL) {
        return AVERROR(ENOMEM);
    }
    int k = 0;
    for (int i = 0; i < n_idx; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (e != NULL && (e->flags & AVINDEX_KEYFRAME) != 0 && e->pos >= 0 && e->size >= 5) {
            kfs[k++] = i;
        }
    }

    int64_t saved_pos = avio_tell(fmt->pb);
    int probe_list[24];
    int n_probe = 0;
    int initial[3] = {0, n_kf / 2, n_kf - 1};
    for (int i = 0; i < 3; i++) {
        int idx = initial[i];
        int dup = 0;
        for (int m = 0; m < n_probe; m++) {
            if (probe_list[m] == idx) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            probe_list[n_probe++] = idx;
        }
    }
    if (parts != NULL && n_parts > 0) {
        for (int p = 0; p < n_parts && n_probe < 20; p++) {
            const int64_t *pc = parts + (size_t)p * PION_FFMPEG_PART_CELLS;
            if ((int)pc[6] != input_idx) {
                continue;
            }
            int64_t target_ts = av_rescale_q(pc[0] + r_start_us, US, st->time_base);
            int lo = 0, hi = n_kf - 1, best = 0;
            while (lo <= hi) {
                int mid = lo + (hi - lo) / 2;
                const AVIndexEntry *em = avformat_index_get_entry(st, kfs[mid]);
                if (em != NULL && em->timestamp <= target_ts) {
                    best = mid;
                    lo = mid + 1;
                } else {
                    hi = mid - 1;
                }
            }
            int dup = 0;
            for (int m = 0; m < n_probe; m++) {
                if (probe_list[m] == best) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) {
                probe_list[n_probe++] = best;
            }
        }
    }

    int rc = 0;
    int any_inline = 0;
    for (int i = 0; i < n_probe && rc >= 0; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, kfs[probe_list[i]]);
        rc = smart_probe_mp4_keyframe_sps(c, fmt->pb, par, is_avcc, e, &any_inline);
    }
    if (rc >= 0 && any_inline && n_kf > n_probe) {
        int samples = n_kf <= 64 ? n_kf : 64;
        for (int s = 0; s < samples && rc >= 0; s++) {
            int kf_pos = samples == n_kf ? s : (int)((int64_t)s * (n_kf - 1) / (samples - 1));
            int dup = 0;
            for (int m = 0; m < n_probe; m++) {
                if (probe_list[m] == kf_pos) {
                    dup = 1;
                    break;
                }
            }
            if (dup) {
                continue;
            }
            const AVIndexEntry *e = avformat_index_get_entry(st, kfs[kf_pos]);
            rc = smart_probe_mp4_keyframe_sps(c, fmt->pb, par, is_avcc, e, &any_inline);
        }
    }

    if (saved_pos >= 0) {
        avio_seek(fmt->pb, saved_pos, SEEK_SET);
    }
    free(kfs);
    return rc;
}

// Converts an Annex B packet (3/4-byte start codes) into 4-byte length-prefixed HVCC NALUs in place,
// preserving all NAL units (including AUD and in-band parameter sets) so movenc writes them verbatim.
static int smart_annexb_to_hvcc_packet(AVPacket *p) {
    const uint8_t *data = p->data;
    int len = p->size;
    int sc_len = 0;
    int q = smart_h264_find_start_code(data, len, 0, &sc_len);
    if (q < 0) {
        return AVERROR_INVALIDDATA;
    }
    int64_t total = 0;
    int cur = q, csc = sc_len;
    while (cur >= 0) {
        int nalu_start = cur + csc;
        int next_sc = 0;
        int next = smart_h264_find_start_code(data, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && data[nalu_end - 1] == 0) {
            nalu_end--;
        }
        int n = nalu_end - nalu_start;
        if (n > 0) {
            total += 4 + (int64_t)n;
        }
        cur = next;
        csc = next_sc;
    }
    if (total <= 0 || total > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        return AVERROR_INVALIDDATA;
    }
    AVPacket *np = av_packet_alloc();
    if (np == NULL) {
        return AVERROR(ENOMEM);
    }
    int rc = av_new_packet(np, (int)total);
    if (rc >= 0) {
        rc = av_packet_copy_props(np, p);
    }
    if (rc >= 0) {
        int dst = 0;
        cur = q;
        csc = sc_len;
        while (cur >= 0) {
            int nalu_start = cur + csc;
            int next_sc = 0;
            int next = smart_h264_find_start_code(data, len, nalu_start, &next_sc);
            int nalu_end = next >= 0 ? next : len;
            while (nalu_end > nalu_start && data[nalu_end - 1] == 0) {
                nalu_end--;
            }
            int n = nalu_end - nalu_start;
            if (n > 0) {
                np->data[dst++] = (uint8_t)((uint32_t)n >> 24);
                np->data[dst++] = (uint8_t)((uint32_t)n >> 16);
                np->data[dst++] = (uint8_t)((uint32_t)n >> 8);
                np->data[dst++] = (uint8_t)((uint32_t)n);
                memcpy(np->data + dst, data + nalu_start, (size_t)n);
                dst += n;
            }
            cur = next;
            csc = next_sc;
        }
        av_packet_unref(p);
        av_packet_move_ref(p, np);
    }
    av_packet_free(&np);
    return rc;
}

static int smart_prepend_sps_pps(const copied_t *c, AVPacket *p) {
    int is_first = c->video_codec_id == AV_CODEC_ID_HEVC && c->copied_packets_written == 0 && c->bridge_packets_written == 0;
    if (!c->smart_video || c->src_sps_pps_len <= 0 || ((p->flags & AV_PKT_FLAG_KEY) == 0 && !is_first)) {
        return 0;
    }
    int already = 0;
    if (c->video_codec_id == AV_CODEC_ID_HEVC) {
        if (c->is_avcc) {
            already = smart_hvcc_has_vps_sps_pps(p->data, p->size);
        } else {
            int hv = 0, hs = 0, hp = 0, hi = 0;
            already = smart_hevc_annexb_scan(p->data, p->size, &hv, &hs, &hp, &hi) && hv && hs && hp;
        }
    } else if (c->is_avcc) {
        already = smart_avcc_has_sps_pps(p->data, p->size);
    } else {
        int hs = 0, hp = 0, hi = 0;
        already = smart_annexb_scan(p->data, p->size, &hs, &hp, &hi) && hs && hp;
    }
    if (already) {
        return 0;
    }
    if (p->size > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE - c->src_sps_pps_len) {
        return AVERROR(ENOMEM);
    }
    // Keep any leading HEVC AUD (NAL type 35) before the inserted VPS/SPS/PPS so the access unit stays valid.
    int insert_at = 0;
    if (c->video_codec_id == AV_CODEC_ID_HEVC && c->is_avcc) {
        while (insert_at + 5 <= p->size) {
            uint32_t nl = ((uint32_t)p->data[insert_at] << 24) | ((uint32_t)p->data[insert_at + 1] << 16) |
                          ((uint32_t)p->data[insert_at + 2] << 8) | (uint32_t)p->data[insert_at + 3];
            if (nl == 0 || nl > (uint32_t)(p->size - insert_at - 4)) {
                break;
            }
            if (((p->data[insert_at + 4] >> 1) & 0x3f) != 35) {
                break;
            }
            insert_at += 4 + (int)nl;
        }
    }
    AVPacket *np = av_packet_alloc();
    if (np == NULL) {
        return AVERROR(ENOMEM);
    }
    int rc = av_new_packet(np, c->src_sps_pps_len + p->size);
    if (rc >= 0) {
        rc = av_packet_copy_props(np, p);
    }
    if (rc >= 0) {
        if (insert_at > 0) {
            memcpy(np->data, p->data, (size_t)insert_at);
        }
        memcpy(np->data + insert_at, c->src_sps_pps, (size_t)c->src_sps_pps_len);
        memcpy(np->data + insert_at + c->src_sps_pps_len, p->data + insert_at, (size_t)(p->size - insert_at));
        av_packet_unref(p);
        av_packet_move_ref(p, np);
    }
    av_packet_free(&np);
    return rc;
}

// Puts what `smart_patch_bridge_sps` makes of them in the place of all SPS of an H.264 packet.
static int smart_patch_packet_sps(const copied_t *c, AVPacket *p) {
    int sc = c->is_avcc ? 4 : 0;
    int pos = c->is_avcc ? 0 : smart_h264_find_start_code(p->data, p->size, 0, &sc);
    while (pos >= 0 && pos + sc < p->size) {
        int at = pos + sc;
        int type = p->data[at] & 0x1f;
        if (type >= 1 && type <= 5) {
            return 0; // the picture itself: no parameter sets behind it
        }
        int next = -1;
        int next_sc = 4;
        int n;
        if (c->is_avcc) {
            uint32_t nl = ((uint32_t)p->data[pos] << 24) | ((uint32_t)p->data[pos + 1] << 16) | ((uint32_t)p->data[pos + 2] << 8) |
                          (uint32_t)p->data[pos + 3];
            if (nl == 0 || nl > (uint32_t)(p->size - at)) {
                return 0;
            }
            n = (int)nl;
            next = at + n;
        } else {
            next = smart_h264_find_start_code(p->data, p->size, at, &next_sc);
            n = (next >= 0 ? next : p->size) - at;
        }
        uint8_t patched[6144];
        int plen = type == 7 ? smart_patch_bridge_sps(c, p->data + at, n, patched, (int)sizeof(patched), !c->smart_video) : 0;
        if (plen > 0 && (plen != n || memcmp(patched, p->data + at, (size_t)n) != 0)) {
            AVPacket *np = av_packet_alloc();
            int rc = np == NULL || p->size > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE - plen ? AVERROR(ENOMEM) : av_new_packet(np, p->size - n + plen);
            rc = rc < 0 ? rc : av_packet_copy_props(np, p);
            if (rc < 0) {
                av_packet_free(&np);
                return rc;
            }
            memcpy(np->data, p->data, (size_t)at);
            memcpy(np->data + at, patched, (size_t)plen);
            memcpy(np->data + at + plen, p->data + at + n, (size_t)(p->size - at - n));
            if (c->is_avcc) {
                np->data[pos] = (uint8_t)((uint32_t)plen >> 24);
                np->data[pos + 1] = (uint8_t)((uint32_t)plen >> 16);
                np->data[pos + 2] = (uint8_t)((uint32_t)plen >> 8);
                np->data[pos + 3] = (uint8_t)plen;
            }
            av_packet_unref(p);
            av_packet_move_ref(p, np);
            av_packet_free(&np);
            next = next >= 0 ? next - n + plen : next;
        }
        pos = next;
        sc = next_sc;
    }
    return 0;
}

// Where several files are joined, every SPS of the export says the same depth, those before copied key pictures too, whether
// `smart_prepend_sps_pps` put them there or the packet brought them along (MPEG-TS, avc3): a decoder without hardware that learns
// of a greater depth only at a bridge drops the pictures of that bridge without an error.
static int smart_level_sps(const copied_t *c, AVPacket *p) {
    int joined = c->smart_video && c->video_codec_id == AV_CODEC_ID_H264 && c->n_files > 1;
    return joined && (p->flags & AV_PKT_FLAG_KEY) != 0 ? smart_patch_packet_sps(c, p) : 0;
}

// A decoder has to wait for as many pictures as come ahead of one that is shown before them.
static void smart_wait_for(copied_t *c, int after) {
    if (after > c->src_max_reorder) {
        c->src_max_reorder = after;
        c->src_max_dpb = FFMAX(c->src_max_dpb, FFMIN(after + 1, MOST_AHEAD));
    }
}

// Reads on from the start of each part of `input` to see how far its H.264 pictures are out of order, where neither the SPS nor
// a table of the whole film says it. `r` is a reader that nobody else needs at its place.
static int smart_measure_order(copied_t *c, reader_t *r, int stream, const int64_t *parts, int n_parts, int input) {
    int64_t bytes = 0;
    int rc = 0;
    int max_after = 0;
    int64_t max_key_shift = -1;
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        r->fmt->streams[i]->discard = (int)i == stream ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    }
    AVStream *st = r->fmt->streams[stream];
    const AVRational fr = stream_frame_rate(r->fmt, st);
    const int64_t max_plausible = c->video != NULL
        ? (fr.num > 0 && fr.den > 0
               ? av_rescale_q(MOST_AHEAD, (AVRational){fr.den, fr.num}, c->video->time_base)
               : av_rescale_q(2, (AVRational){1, 1}, c->video->time_base))
        : 0;
    for (int i = 0; i < n_parts && rc >= 0; i++) {
        const int64_t *p = parts + (size_t)i * PION_FFMPEG_PART_CELLS;
        if (p[6] != input) {
            continue;
        }
        order_t order = {{0}, 0};
        rc = go_near(r, stream, p[0], PION_FFMPEG_UNKNOWN);
        for (int n = 0; rc >= 0 && n < ORDER_PICTURES && bytes < ORDER_BYTES;) {
            av_packet_unref(r->pkt);
            rc = next_packet(r, r->pkt);
            if (rc < 0) {
                break;
            }
            bytes += r->pkt->size;
            if (r->pkt->stream_index != stream || r->pkt->pts == AV_NOPTS_VALUE) {
                continue;
            }
            if (c->video != NULL && can_start(st->codecpar, r->pkt, 0) &&
                r->pkt->dts != AV_NOPTS_VALUE && r->pkt->pts >= r->pkt->dts) {
                int64_t gap = av_rescale_q(r->pkt->pts - r->pkt->dts, st->time_base, c->video->time_base);
                if (gap >= 0 && gap <= max_plausible && gap > max_key_shift) {
                    max_key_shift = gap;
                }
            }
            n++;
            int after = order_add(&order, r->pkt->pts);
            if (after > MOST_AHEAD) {
                rc = PION_FFMPEG_E_NO_TIMES; // no film is that much out of order: its times are wrong
            } else {
                smart_wait_for(c, after);
                if (after > max_after) {
                    max_after = after;
                }
            }
            if (r->pkt->dts != AV_NOPTS_VALUE && rel_us(r, st, r->pkt->dts) > p[1]) {
                break;
            }
        }
        rc = rc == AVERROR_EOF ? 0 : rc;
    }
    if (rc >= 0 && input >= 0 && input < c->n_files) {
        if (c->input_reorder != NULL) {
            c->input_reorder[input] = max_after;
        }
        if (c->input_key_shift != NULL) {
            c->input_key_shift[input] = (max_key_shift == 0 && max_after > 0) ? -1 : max_key_shift;
        }
    }
    av_packet_unref(r->pkt);
    return rc;
}

// Whether `video_delay` is from a table of all times, as in an MP4 that is not in fragments.
static int knows_order(const AVFormatContext *fmt, AVStream *st) {
    return strstr(fmt->iformat->name, "mp4") != NULL && st->nb_frames > 0 && avformat_index_get_entries_count(st) == st->nb_frames;
}

// Whether `p` is a truncated half-packet right at EOF of an MP4/MOV file (as opposed to mid-file corruption or another container).
static int is_mp4_eof_half_packet(const reader_t *r, const AVPacket *p) {
    if ((p->flags & AV_PKT_FLAG_CORRUPT) == 0 || strstr(r->fmt->iformat->name, "mp4") == NULL || r->fmt->pb == NULL) {
        return 0;
    }
    int64_t fsize = avio_size(r->fmt->pb);
    return fsize >= 0 && p->pos >= 0 && p->pos + p->size >= fsize;
}

// Returns 1 if a 188-byte TS packet carries payload plus adaptation-field stuffing (0-byte af_len for 183-byte
// payload, 1-byte zero flags for 182-byte payload, or explicit 0xFF stuffing bytes past all optional fields).
// Complete PES units end with a stuffed final TS packet (except the ~1/184 exact 184-byte fit); a recording cut
// off mid-picture ends on an unstuffed full-payload (or PCR-only) packet and is refused.
static int ts_pkt_has_stuffing(const uint8_t *pkt) {
    int afc = (pkt[3] >> 4) & 3;
    if (afc != 3) {
        return 0;
    }
    int af_len = pkt[4];
    if (af_len > 182) {
        return 0;
    }
    if (af_len == 0) {
        return 1;
    }
    uint8_t flags = pkt[5];
    if (af_len == 1) {
        return flags == 0;
    }
    int pos = 1;
    if ((flags & 0x10) != 0) {
        pos += 6; // PCR
    }
    if ((flags & 0x08) != 0) {
        pos += 6; // OPCR
    }
    if ((flags & 0x04) != 0) {
        pos += 1; // splice_countdown
    }
    if ((flags & 0x02) != 0) { // transport_private_data
        if (pos >= af_len) {
            return 0;
        }
        pos += 1 + pkt[5 + pos];
    }
    if ((flags & 0x01) != 0) { // adaptation_field_extension
        if (pos >= af_len) {
            return 0;
        }
        pos += 1 + pkt[5 + pos];
    }
    if (pos >= af_len) {
        return 0;
    }
    for (int i = pos; i < af_len; i++) {
        if (pkt[5 + i] != 0xff) {
            return 0;
        }
    }
    return 1;
}

// Appends one NALU (with trailing Annex B zero-padding stripped) as [u32be len][bytes] unless already present.
static int copy_ps_push(uint8_t *buf, int *len, int cap, const uint8_t *nalu, int n) {
    while (n > 0 && nalu[n - 1] == 0) {
        n--;
    }
    if (n <= 0) {
        return 1;
    }
    int pos = 0;
    while (pos + 4 <= *len) {
        int cur_n = ((int)buf[pos] << 24) | ((int)buf[pos + 1] << 16) | ((int)buf[pos + 2] << 8) | (int)buf[pos + 3];
        if (cur_n < 0 || pos + 4 + cur_n > *len) {
            return 0;
        }
        if (cur_n == n && memcmp(buf + pos + 4, nalu, (size_t)n) == 0) {
            return 1;
        }
        pos += 4 + cur_n;
    }
    if (*len + 4 + n > cap) {
        return 0;
    }
    buf[*len] = (uint8_t)((n >> 24) & 0xff);
    buf[*len + 1] = (uint8_t)((n >> 16) & 0xff);
    buf[*len + 2] = (uint8_t)((n >> 8) & 0xff);
    buf[*len + 3] = (uint8_t)(n & 0xff);
    memcpy(buf + *len + 4, nalu, (size_t)n);
    *len += 4 + n;
    return 1;
}

static int copy_extract_ps_annexb(const uint8_t *data, int len, int is_hevc,
                                  uint8_t *vps, int *vps_len, int vps_cap,
                                  uint8_t *sps, int *sps_len, int sps_cap, int stop_at_vcl) {
    int sc_len = 0;
    int p = smart_h264_find_start_code(data, len, 0, &sc_len);
    while (p >= 0) {
        int nalu_start = p + sc_len;
        int next_sc = 0;
        int next = smart_h264_find_start_code(data, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        int n = nalu_end - nalu_start;
        if (n >= (is_hevc ? 2 : 1)) {
            int nt = is_hevc ? ((data[nalu_start] >> 1) & 0x3f) : (data[nalu_start] & 0x1f);
            if (stop_at_vcl && (is_hevc ? (nt < 32) : (nt >= 1 && nt <= 5))) {
                break;
            }
            if (is_hevc && nt == 32) {
                if (!copy_ps_push(vps, vps_len, vps_cap, data + nalu_start, n)) {
                    return 0;
                }
            } else if ((is_hevc && nt == 33) || (!is_hevc && nt == 7)) {
                if (!copy_ps_push(sps, sps_len, sps_cap, data + nalu_start, n)) {
                    return 0;
                }
            }
        }
        p = next;
        sc_len = next_sc;
    }
    return 1;
}

// Records the baseline H.264 SPS (and HEVC VPS+SPS) raw NALU bytes from `par->extradata` (avcC/hvcC or Annex B).
static void copy_init_base_ps(copied_t *c, const AVCodecParameters *par) {
    free(c->base_vps);
    free(c->base_sps);
    c->base_vps = NULL;
    c->base_vps_len = 0;
    c->base_sps = NULL;
    c->base_sps_len = 0;
    if (par == NULL || par->extradata == NULL || par->extradata_size <= 0) {
        return;
    }
    int is_hevc = par->codec_id == AV_CODEC_ID_HEVC;
    if (!is_hevc && par->codec_id != AV_CODEC_ID_H264) {
        return;
    }
    const uint8_t *ed = par->extradata;
    int len = par->extradata_size;
    uint8_t vps[8192], sps[8192];
    int vps_len = 0, sps_len = 0;
    if (is_hevc && len >= 23 && ed[0] == 1) {
        int num_arrays = ed[22];
        int pos = 23;
        for (int a = 0; a < num_arrays; a++) {
            if (pos + 3 > len) {
                break;
            }
            int cnt = ((int)ed[pos + 1] << 8) | ed[pos + 2];
            pos += 3;
            for (int i = 0; i < cnt; i++) {
                if (pos + 2 > len) {
                    pos = len;
                    break;
                }
                int n = ((int)ed[pos] << 8) | ed[pos + 1];
                pos += 2;
                if (n <= 0 || pos + n > len) {
                    pos = len;
                    break;
                }
                if (n >= 2) {
                    int nt = (ed[pos] >> 1) & 0x3f;
                    if (nt == 32) {
                        copy_ps_push(vps, &vps_len, (int)sizeof(vps), ed + pos, n);
                    } else if (nt == 33) {
                        copy_ps_push(sps, &sps_len, (int)sizeof(sps), ed + pos, n);
                    }
                }
                pos += n;
            }
        }
    } else if (!is_hevc && len >= 7 && ed[0] == 1) {
        int pos = 5;
        int n_sps = ed[pos++] & 0x1f;
        for (int i = 0; i < n_sps; i++) {
            if (pos + 2 > len) {
                break;
            }
            int n = ((int)ed[pos] << 8) | ed[pos + 1];
            pos += 2;
            if (n <= 0 || pos + n > len) {
                break;
            }
            copy_ps_push(sps, &sps_len, (int)sizeof(sps), ed + pos, n);
            pos += n;
        }
    } else {
        copy_extract_ps_annexb(ed, len, is_hevc, vps, &vps_len, (int)sizeof(vps), sps, &sps_len, (int)sizeof(sps), 0);
    }
    if (vps_len > 0) {
        c->base_vps = malloc((size_t)vps_len);
        if (c->base_vps != NULL) {
            memcpy(c->base_vps, vps, (size_t)vps_len);
            c->base_vps_len = vps_len;
        }
    }
    if (sps_len > 0) {
        c->base_sps = malloc((size_t)sps_len);
        if (c->base_sps != NULL) {
            memcpy(c->base_sps, sps, (size_t)sps_len);
            c->base_sps_len = sps_len;
        }
    }
}

static int copy_ps_matches(const copied_t *c, int is_hevc,
                           const uint8_t *vps, int vps_len, const uint8_t *sps, int sps_len, int require_present) {
    if (require_present) {
        if (sps_len <= 0 || c->base_sps_len <= 0) {
            return 0;
        }
        if (is_hevc && (vps_len <= 0 || c->base_vps_len <= 0)) {
            return 0;
        }
    }
    if (sps_len > 0 && c->base_sps_len > 0) {
        if (sps_len != c->base_sps_len || memcmp(sps, c->base_sps, (size_t)sps_len) != 0) {
            return 0;
        }
    }
    if (is_hevc && vps_len > 0 && c->base_vps_len > 0) {
        if (vps_len != c->base_vps_len || memcmp(vps, c->base_vps, (size_t)vps_len) != 0) {
            return 0;
        }
    }
    return 1;
}

static int ts_pkt_payload(const uint8_t *pkt, const uint8_t **out_ptr, int *out_len) {
    int afc = (pkt[3] >> 4) & 3;
    if ((afc & 1) == 0) {
        *out_ptr = NULL;
        *out_len = 0;
        return 1;
    }
    int off = 4;
    if ((afc & 2) != 0) {
        int af_len = pkt[4];
        if (af_len > 183) {
            return 0;
        }
        off = 5 + af_len;
    }
    if (off > 188) {
        return 0;
    }
    *out_ptr = pkt + off;
    *out_len = 188 - off;
    return 1;
}

static int ts_head_has_vcl(const uint8_t *buf, int len, int is_hevc) {
    int sc_len = 0;
    int p = smart_h264_find_start_code(buf, len, 0, &sc_len);
    while (p >= 0) {
        int nalu_start = p + sc_len;
        if (nalu_start + (is_hevc ? 2 : 1) <= len) {
            int nt = is_hevc ? ((buf[nalu_start] >> 1) & 0x3f) : (buf[nalu_start] & 0x1f);
            if (is_hevc ? (nt < 32) : (nt >= 1 && nt <= 5)) {
                return 1;
            }
        }
        p = smart_h264_find_start_code(buf, len, nalu_start, &sc_len);
    }
    return 0;
}

// Verifies the first picture behind a clean MPEG-TS segment join:
// 1. It must be a clean random-access break (`can_start(..., 0)` — rejects open-GOP recovery points/CRA and mid-GOP).
// 2. Its SPS (and VPS for HEVC) must match the input's opening parameter sets byte-for-byte (PPS may differ).
static int mpegts_check_join_head(const copied_t *c, const AVCodecParameters *par, const uint8_t *head, int head_len) {
    if (par == NULL || par->codec_type != AVMEDIA_TYPE_VIDEO) {
        return 1;
    }
    int is_hevc = par->codec_id == AV_CODEC_ID_HEVC;
    if (!is_hevc && par->codec_id != AV_CODEC_ID_H264) {
        return 1;
    }
    if (head == NULL || head_len < 5) {
        return 0;
    }
    AVCodecParameters annexb_par = *par;
    annexb_par.extradata = NULL;
    annexb_par.extradata_size = 0;
    AVPacket tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.data = (uint8_t *)head;
    tmp.size = head_len;
    tmp.flags = AV_PKT_FLAG_KEY;
    if (!can_start(&annexb_par, &tmp, 0)) {
        return 0;
    }
    uint8_t vps[8192], sps[8192];
    int vps_len = 0, sps_len = 0;
    if (!copy_extract_ps_annexb(head, head_len, is_hevc, vps, &vps_len, (int)sizeof(vps), sps, &sps_len, (int)sizeof(sps), 1)) {
        return 0;
    }
    return copy_ps_matches(c, is_hevc, vps, vps_len, sps, sps_len, 1);
}

// When two MPEG-TS files are joined with `cat`, the second segment restarts its PID continuity counters at 0
// on a new PES start (PUSI=1) right after a PAT/PMT reset (or RAI=1). FFmpeg's mpegts demuxer flags the
// preceding completed PES packet with AV_PKT_FLAG_CORRUPT (which the parser then copies onto the packet it
// just finished). Stream raw TS packets across `[p->pos - 64*204, tell + 64*204]` without disturbing `pb`:
// allow through only when there are zero TEI errors, zero mid-PES (PUSI=0) CC jumps, every CC jump is a
// clean segment-join reset to 0 after a stuffed PES-end packet, and (for H.264/HEVC video) the first picture
// behind each clean join is a clean break (`can_start(..., 0)`) with byte-identical opening SPS (and HEVC VPS).
static int is_mpegts_join_corrupt(const job_t *j, const AVStream *in, const AVPacket *p) {
    if ((p->flags & AV_PKT_FLAG_CORRUPT) == 0 || p->pos < 0 || !is_container(j->r, "mpegts") || j->r->fmt->pb == NULL) {
        return 0;
    }
    const char *path = j->texts[j->input == 0 ? 0 : 3 + j->input];
    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    int64_t fsize = avio_size(j->r->fmt->pb);
    int64_t tell = avio_tell(j->r->fmt->pb);
    if (fsize <= 0 || tell < p->pos) {
        return 0;
    }
    int64_t scan_start = p->pos > 64 * 204 ? p->pos - 64 * 204 : 0;
    int64_t scan_end = tell + 64 * 204;
    if (scan_end > fsize) {
        scan_end = fsize;
    }
    int64_t span = scan_end - scan_start;
    if (span < 188 * 3 || span > 32 * 1024 * 1024) {
        return 0;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return 0;
    }
    uint8_t probe[4096];
    size_t probe_want = span < (int64_t)sizeof(probe) ? (size_t)span : sizeof(probe);
    size_t probe_got = 0;
    if (fseeko(fp, (off_t)scan_start, SEEK_SET) == 0) {
        probe_got = fread(probe, 1, probe_want, fp);
    }
    if (probe_got < 188 * 3) {
        fclose(fp);
        return 0;
    }
    static const int STRIDES[3] = {188, 192, 204};
    int stride = 0;
    size_t off = 0;
    for (int s = 0; s < 3 && stride == 0; s++) {
        int st = STRIDES[s];
        for (size_t k = 0; k < (size_t)st && k + (size_t)(2 * st) < probe_got; k++) {
            if (probe[k] == 0x47 && probe[k + st] == 0x47 && probe[k + 2 * st] == 0x47) {
                stride = st;
                off = k;
                break;
            }
        }
    }
    if (stride == 0 || fseeko(fp, (off_t)(scan_start + (int64_t)off), SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    size_t chunk_bytes = (65536 / (size_t)stride) * (size_t)stride;
    uint8_t *buf = malloc(chunk_bytes);
    const int is_video_check = in->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                               (in->codecpar->codec_id == AV_CODEC_ID_H264 || in->codecpar->codec_id == AV_CODEC_ID_HEVC);
    const int is_hevc = in->codecpar->codec_id == AV_CODEC_ID_HEVC;
    const int HEAD_CAP = 65536;
    uint8_t *head_buf = is_video_check ? malloc((size_t)HEAD_CAP) : NULL;
    if (buf == NULL || (is_video_check && head_buf == NULL)) {
        free(head_buf);
        free(buf);
        fclose(fp);
        return 0;
    }
    int target_pid = in->id & 0x1fff;
    int last_cc = -1;
    int last_had_stuffing = 0;
    int saw_pat_reset = 0;
    int saw_clean_join = 0;
    int collecting = 0; // 0 = idle, 1 = skipping PES header, 2 = collecting ES bytes up to first VCL NALU
    int head_len = 0;
    uint8_t pes_hdr[272];
    int pes_hdr_len = 0;
    int pes_need = 0;
    int ok = 1;
    int64_t collect_limit = scan_end + 2 * 1024 * 1024;
    if (collect_limit > fsize) {
        collect_limit = fsize;
    }
    int64_t cur_pos = scan_start + (int64_t)off;
    while (ok && cur_pos + 188 <= (collecting ? collect_limit : scan_end)) {
        int64_t limit = collecting ? collect_limit : scan_end;
        int64_t rem = limit - cur_pos;
        size_t want = rem < (int64_t)chunk_bytes ? (size_t)rem : chunk_bytes;
        size_t got = fread(buf, 1, want, fp);
        if (got < want) {
            ok = 0;
            break;
        }
        size_t k = 0;
        for (; k + 188 <= got; k += (size_t)stride) {
            const uint8_t *pkt = buf + k;
            int64_t pkt_pos = cur_pos + (int64_t)k;
            if (pkt_pos >= scan_end && !collecting) {
                break;
            }
            if (pkt[0] != 0x47) {
                ok = 0;
                break;
            }
            int tei = (pkt[1] >> 7) & 1;
            int pusi = (pkt[1] >> 6) & 1;
            int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
            int afc = (pkt[3] >> 4) & 3;
            int cc = pkt[3] & 0xf;
            int has_payload = (afc & 1) != 0;
            int has_adapt = (afc & 2) != 0;
            int disc = has_adapt && pkt[4] > 0 && (pkt[5] & 0x80) != 0;
            int rai = has_adapt && pkt[4] > 0 && (pkt[5] & 0x40) != 0;
            if (pkt_pos < scan_end && pid == 0 && pusi && cc == 0 && pkt_pos >= p->pos) {
                saw_pat_reset = 1;
            }
            if (pid != target_pid) {
                continue;
            }
            if (tei && pkt_pos >= p->pos) {
                ok = 0;
                break;
            }
            if (collecting != 0 && pusi) {
                if (!mpegts_check_join_head(&j->copy, in->codecpar, head_buf, head_len)) {
                    ok = 0;
                    break;
                }
                collecting = 0;
                head_len = 0;
                if (pkt_pos >= scan_end) {
                    break;
                }
            }
            if (last_cc >= 0 && !disc) {
                int expected = has_payload ? ((last_cc + 1) & 0x0f) : last_cc;
                if (cc != expected) {
                    if (pkt_pos >= p->pos) {
                        if (pkt_pos < scan_end && pusi && has_payload && cc == 0 && (saw_pat_reset || rai) && last_had_stuffing) {
                            saw_clean_join = 1;
                            saw_pat_reset = 0;
                            if (is_video_check) {
                                collecting = 1;
                                head_len = 0;
                                pes_hdr_len = 0;
                                pes_need = 9;
                            }
                        } else {
                            ok = 0;
                            break;
                        }
                    }
                }
            }
            last_cc = cc;
            if (has_payload) {
                last_had_stuffing = ts_pkt_has_stuffing(pkt);
            }
            if (collecting != 0 && has_payload) {
                const uint8_t *pay = NULL;
                int pay_len = 0;
                if (!ts_pkt_payload(pkt, &pay, &pay_len)) {
                    ok = 0;
                    break;
                }
                int pay_off = 0;
                if (collecting == 1) {
                    while (pay_off < pay_len && pes_hdr_len < pes_need) {
                        if (pes_hdr_len < (int)sizeof(pes_hdr)) {
                            pes_hdr[pes_hdr_len] = pay[pay_off];
                        }
                        pes_hdr_len++;
                        pay_off++;
                        if (pes_hdr_len == 9) {
                            if (pes_hdr[0] != 0 || pes_hdr[1] != 0 || pes_hdr[2] != 1 || (pes_hdr[6] & 0xc0) != 0x80) {
                                ok = 0;
                                break;
                            }
                            pes_need = 9 + pes_hdr[8];
                        }
                    }
                    if (!ok) {
                        break;
                    }
                    if (pes_hdr_len >= pes_need) {
                        collecting = 2;
                    }
                }
                if (collecting == 2 && pay_off < pay_len) {
                    int take = pay_len - pay_off;
                    if (take > HEAD_CAP - head_len) {
                        take = HEAD_CAP - head_len;
                    }
                    if (take > 0) {
                        memcpy(head_buf + head_len, pay + pay_off, (size_t)take);
                        head_len += take;
                    }
                    if (ts_head_has_vcl(head_buf, head_len, is_hevc) || head_len >= HEAD_CAP) {
                        if (!mpegts_check_join_head(&j->copy, in->codecpar, head_buf, head_len)) {
                            ok = 0;
                            break;
                        }
                        collecting = 0;
                        head_len = 0;
                        if (pkt_pos >= scan_end) {
                            break;
                        }
                    }
                }
            }
        }
        if (k == 0 || (cur_pos + (int64_t)k >= scan_end && !collecting)) {
            break;
        }
        cur_pos += (int64_t)k;
    }
    if (ok && collecting != 0) {
        if (!mpegts_check_join_head(&j->copy, in->codecpar, head_buf, head_len)) {
            ok = 0;
        }
    }
    free(head_buf);
    free(buf);
    fclose(fp);
    return ok && saw_clean_join;
}

// Rejects mid-stream H.264/HEVC VPS/SPS byte changes on copied keyframes against the current input's baseline
// parameter sets (PPS may differ) so single-stsd MP4 output never breaks Safari/AVFoundation; caller re-encodes.
static int copy_check_keyframe_ps(copied_t *c, const AVCodecParameters *par, const AVPacket *p, int is_lp) {
    if (c->video == NULL || p->data == NULL || p->size < 5) {
        return 0;
    }
    int is_hevc = par->codec_id == AV_CODEC_ID_HEVC;
    if (!is_hevc && par->codec_id != AV_CODEC_ID_H264) {
        return 0;
    }
    int nal_len_size = 4;
    if (is_lp && !c->smart_video && par->extradata != NULL) {
        if (is_hevc && par->extradata_size >= 23 && par->extradata[0] == 1) {
            nal_len_size = (par->extradata[21] & 3) + 1;
        } else if (!is_hevc && par->extradata_size >= 7 && par->extradata[0] == 1) {
            nal_len_size = (par->extradata[4] & 3) + 1;
        }
    }
    uint8_t vps[8192], sps[8192];
    int vps_len = 0, sps_len = 0;
    if (is_lp) {
        const uint8_t *data = p->data;
        int len = p->size, pos = 0;
        while (pos + nal_len_size <= len) {
            uint32_t n = 0;
            for (int b = 0; b < nal_len_size; b++) {
                n = (n << 8) | data[pos + b];
            }
            pos += nal_len_size;
            if (n == 0 || n > (uint32_t)(len - pos)) {
                break;
            }
            int nalu_start = pos, nalu_len = (int)n;
            pos += nalu_len;
            if (nalu_len < (is_hevc ? 2 : 1)) {
                continue;
            }
            int nt = is_hevc ? ((data[nalu_start] >> 1) & 0x3f) : (data[nalu_start] & 0x1f);
            if (is_hevc ? (nt < 32) : (nt >= 1 && nt <= 5)) {
                break;
            }
            if (is_hevc && nt == 32) {
                if (!copy_ps_push(vps, &vps_len, (int)sizeof(vps), data + nalu_start, nalu_len)) {
                    return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: parameter sets change on the way");
                }
            } else if ((is_hevc && nt == 33) || (!is_hevc && nt == 7)) {
                if (!copy_ps_push(sps, &sps_len, (int)sizeof(sps), data + nalu_start, nalu_len)) {
                    return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: parameter sets change on the way");
                }
            }
        }
    } else {
        if (!copy_extract_ps_annexb(p->data, p->size, is_hevc, vps, &vps_len, (int)sizeof(vps), sps, &sps_len, (int)sizeof(sps), 1)) {
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: parameter sets change on the way");
        }
    }
    if (c->base_sps_len == 0 && sps_len > 0) {
        c->base_sps = malloc((size_t)sps_len);
        if (c->base_sps != NULL) {
            memcpy(c->base_sps, sps, (size_t)sps_len);
            c->base_sps_len = sps_len;
        }
        if (is_hevc && vps_len > 0 && c->base_vps_len == 0) {
            c->base_vps = malloc((size_t)vps_len);
            if (c->base_vps != NULL) {
                memcpy(c->base_vps, vps, (size_t)vps_len);
                c->base_vps_len = vps_len;
            }
        }
        return 0;
    }
    if (!copy_ps_matches(c, is_hevc, vps, vps_len, sps, sps_len, 0)) {
        return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: parameter sets change on the way");
    }
    return 0;
}

// Rejects mid-stream audio header changes on copied raw-ADTS AAC (profile/rate/channels) and MP3/MP2
// (version/layer/rate/mono-vs-stereo). Caller retries COPY_PICTURES (re-encoding audio while copying video).
static int copy_check_audio_frame(copied_t *c, const AVCodecParameters *par, const AVPacket *p) {
    if (par == NULL) {
        return 0;
    }
    if (par->codec_id == AV_CODEC_ID_AAC && par->extradata_size == 0) {
        const uint8_t *d = p->data;
        int len = p->size;
        if (d == NULL || len < 7) {
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: invalid ADTS packet");
        }
        int pos = 0;
        while (pos < len) {
            if (pos + 7 > len) {
                return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: truncated ADTS header");
            }
            const uint8_t *h = d + pos;
            if (h[0] != 0xff || (h[1] & 0xf6) != 0xf0) {
                return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: non-ADTS packet in AAC stream");
            }
            int hdr_len = (h[1] & 1) ? 7 : 9;
            int frame_len = ((int)(h[3] & 3) << 11) | ((int)h[4] << 3) | ((h[5] >> 5) & 7);
            if (frame_len < hdr_len || pos + frame_len > len) {
                return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: invalid ADTS frame length");
            }
            uint8_t prof = (uint8_t)((h[2] >> 6) & 3);
            uint8_t sr = (uint8_t)((h[2] >> 2) & 0x0f);
            uint8_t ch = (uint8_t)(((h[2] & 1) << 2) | ((h[3] >> 6) & 3));
            if (sr >= 13) {
                return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: invalid ADTS sample rate");
            }
            if (!c->audio_hdr_seen) {
                c->audio_hdr_seen = 1;
                c->audio_hdr_cfg[0] = prof;
                c->audio_hdr_cfg[1] = sr;
                c->audio_hdr_cfg[2] = ch;
            } else if (prof != c->audio_hdr_cfg[0] || sr != c->audio_hdr_cfg[1] || ch != c->audio_hdr_cfg[2]) {
                return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: ADTS parameters change on the way");
            }
            pos += frame_len;
        }
        return 0;
    }
    if (par->codec_id == AV_CODEC_ID_MP3 || par->codec_id == AV_CODEC_ID_MP2) {
        static const int SR_TAB[4][3] = {
            {11025, 12000, 8000},  // MPEG 2.5 (ver=0)
            {0, 0, 0},             // reserved (ver=1)
            {22050, 24000, 16000}, // MPEG 2   (ver=2)
            {44100, 48000, 32000}, // MPEG 1   (ver=3)
        };
        static const int BR_V1[3][15] = {
            {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},  // Layer III (layer=1)
            {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384}, // Layer II  (layer=2)
            {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448}, // Layer I (layer=3)
        };
        static const int BR_V2[2][15] = {
            {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},      // Layer II/III
            {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256}, // Layer I
        };
        const uint8_t *d = p->data;
        int len = p->size;
        if (d == NULL || len < 4) {
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: invalid MPEG audio packet");
        }
        int pos = 0;
        while (pos + 4 <= len) {
            const uint8_t *h = d + pos;
            if (h[0] != 0xff || (h[1] & 0xe0) != 0xe0) {
                return pos == 0 ? web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: invalid MPEG audio frame header") : 0;
            }
            uint8_t ver = (uint8_t)((h[1] >> 3) & 3);
            uint8_t layer = (uint8_t)((h[1] >> 1) & 3);
            uint8_t br_idx = (uint8_t)((h[2] >> 4) & 0x0f);
            uint8_t sr_idx = (uint8_t)((h[2] >> 2) & 3);
            uint8_t pad = (uint8_t)((h[2] >> 1) & 1);
            uint8_t mono = (uint8_t)((((h[3] >> 6) & 3) == 3) ? 1 : 0);
            if (ver == 1 || layer == 0 || br_idx == 0x0f || sr_idx == 3) {
                return pos == 0 ? web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: invalid MPEG audio frame header") : 0;
            }
            uint8_t cfg2 = (uint8_t)((sr_idx << 1) | mono);
            if (!c->audio_hdr_seen) {
                c->audio_hdr_seen = 1;
                c->audio_hdr_cfg[0] = ver;
                c->audio_hdr_cfg[1] = layer;
                c->audio_hdr_cfg[2] = cfg2;
            } else if (ver != c->audio_hdr_cfg[0] || layer != c->audio_hdr_cfg[1] || cfg2 != c->audio_hdr_cfg[2]) {
                return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: MPEG audio parameters change on the way");
            }
            if (br_idx == 0) {
                break;
            }
            int sr = SR_TAB[ver][sr_idx];
            int br_kbps = ver == 3 ? BR_V1[layer - 1][br_idx] : BR_V2[layer == 3 ? 1 : 0][br_idx];
            int frame_len = layer == 3 ? ((12 * br_kbps * 1000 / sr + pad) * 4)
                                       : (((layer == 1 && ver != 3) ? 72 : 144) * br_kbps * 1000 / sr + pad);
            if (frame_len < 4 || pos + frame_len > len) {
                if (pos == 0) {
                    return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: truncated MPEG audio frame");
                }
                break;
            }
            pos += frame_len;
        }
        return 0;
    }
    return 0;
}

// Computes a video stream's B-frame reorder DTS advance (keyframe pts - dts) in `out_tb` ticks, or 0 if no reorder.
// When `key_shift >= 0` (measured directly from keyframe `pts - dts` in `out_tb`), trust it directly; otherwise fall
// back to `video_delay` / `measured_reorder` and the container index's initial delay.
static int64_t smart_video_dts_shift(AVStream *in, AVRational fr, AVRational out_tb, int64_t key_shift, int measured_reorder) {
    if (in == NULL) {
        return 0;
    }
    if (key_shift >= 0) {
        return key_shift;
    }
    const int delay = measured_reorder >= 0 ? FFMAX(measured_reorder, in->codecpar->video_delay) : in->codecpar->video_delay;
    int64_t est = delay > 0 && fr.num > 0 && fr.den > 0
        ? av_rescale_q(delay, (AVRational){fr.den, fr.num}, out_tb)
        : 0;
    if (in->start_time != AV_NOPTS_VALUE && avformat_index_get_entries_count(in) > 0) {
        const AVIndexEntry *e0 = avformat_index_get_entry(in, 0);
        if (e0 != NULL && e0->timestamp != AV_NOPTS_VALUE && in->start_time > e0->timestamp) {
            int64_t measured = av_rescale_q(in->start_time - e0->timestamp, in->time_base, out_tb);
            // Prefer exact container delay when it agrees with video_delay, or (when SPS omits VUI /
            // bitstream_restriction so video_delay == 0) up to 4 frames (ignoring edit-list pre-roll skew).
            int64_t most = est > 0 ? est * 2 : fr.num > 0 && fr.den > 0 ? av_rescale_q(4, (AVRational){fr.den, fr.num}, out_tb) : 0;
            if (measured >= est / 2 && measured <= most) {
                return measured > 0 ? measured : 0;
            }
        }
    }
    return est > 0 ? est : 0;
}

// When the last packet of pictures or sound in the file ends, of whatever stream, or -1 where nothing tells. Not when a subtitle does: one that begins before
// a file breaks off may name an end behind that. The reader has come to the end, and is somewhere else then.
static int64_t file_end_us(reader_t *r, int stream) {
    unsigned n = r->fmt->nb_streams;
    enum AVDiscard *were = av_malloc_array(n, sizeof(*were));
    if (were == NULL) {
        return -1;
    }
    for (unsigned i = 0; i < n; i++) {
        were[i] = r->fmt->streams[i]->discard;
        r->fmt->streams[i]->discard = AVDISCARD_DEFAULT;
    }
    int64_t us = -1;
    before_seek(r);
    forget_end(r);
    int rc = avformat_seek_file(r->fmt, stream, INT64_MIN, INT64_MAX, INT64_MAX, 0); // to the last key picture
    for (av_packet_unref(r->pkt); rc >= 0 && next_whole(r, r->pkt) >= 0; av_packet_unref(r->pkt)) {
        const AVStream *st = r->fmt->streams[r->pkt->stream_index];
        enum AVMediaType type = st->codecpar->codec_type;
        int64_t ts = shown_at(r->pkt);
        if (ts != AV_NOPTS_VALUE && (type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO)) {
            us = FFMAX(us, rel_us(r, st, ts) + (r->pkt->duration > 0 ? near_us(r->pkt->duration, st->time_base) : 0));
        }
    }
    for (unsigned i = 0; i < n; i++) {
        r->fmt->streams[i]->discard = were[i];
    }
    av_free(were);
    return us;
}

// How far the file goes, which was read to its end, where pictures are expected until `until_us`. Of Matroska FFmpeg knows no length but that of the whole,
// which is that of the longest stream: of a sound that goes on after the pictures, and that may be one that nobody wants or can decode.
static int64_t file_reaches(job_t *j, const AVStream *video, int64_t until_us) {
    int64_t us = j->copy.last_end_us;
    if (video->duration > 0 && video->duration != AV_NOPTS_VALUE) {
        return us;
    }
    us = FFMAX(us, j->read_us[1]);
    if (us < until_us && j->file_end_us == AV_NOPTS_VALUE) {
        j->file_end_us = file_end_us(j->r, video->index);
    }
    return us < until_us ? FFMAX(us, j->file_end_us) : us;
}

// Whether pictures are missing at the end of a copy that goes on until `until_us`, or until the pictures end, once the file was read as far as it goes.
static int lacks_pictures(job_t *j, int64_t until_us) {
    AVStream *in = j->r->fmt->streams[j->video_index];
    int64_t length_us = in->duration > 0 ? near_us(in->duration, in->time_base) : FFMAX(j->r->fmt->duration, 0); // AV_NOPTS_VALUE is below 0
    if (in->duration > 0 && is_container(j->r, "mov")) { // where that counts from the end of the gap in front
        length_us = clamp_us(length_us + FFMAX(rel_us(j->r, in, ((const MOVStreamContext *)in->priv_data)->empty_start), 0));
    }
    int64_t due_us = (length_us > 0 ? FFMIN(until_us, length_us) : until_us) - 120000;
    return due_us > 0 && file_reaches(j, in, due_us) < due_us;
}

static int check_copy_window_count(job_t *j) {
    copied_t *c = &j->copy;
    if ((c->smart_video && !c->video_has_copy) || c->run_has_hidden || j->video_index < 0 ||
        c->run_first_pos < 0 || c->run_first_dts == AV_NOPTS_VALUE) {
        return 0;
    }
    AVStream *in = j->r->fmt->streams[j->video_index];
    if (c->smart_video && c->run_end_seen_us == AV_NOPTS_VALUE && (c->passed || lacks_pictures(j, c->copy_end_us))) {
        return PION_FFMPEG_E_FRAME_COUNT;
    }
    int n_idx = avformat_index_get_entries_count(in);
    if (n_idx <= 0 || in->nb_frames <= 0 || n_idx != in->nb_frames) {
        return 0;
    }
    int idx_start = av_index_search_timestamp(in, c->run_first_dts, AVSEEK_FLAG_ANY);
    int matched_start = -1;
    if (idx_start >= 0 && idx_start < n_idx) {
        for (int d = -4; d <= 4; d++) {
            int k = idx_start + d;
            if (k >= 0 && k < n_idx) {
                const AVIndexEntry *ek = avformat_index_get_entry(in, k);
                if (ek != NULL && ek->timestamp == c->run_first_dts && ek->pos == c->run_first_pos) {
                    matched_start = k;
                    break;
                }
            }
        }
    }
    int matched_end = -1;
    if (matched_start >= 0) {
        if (c->run_end_pos >= 0 && c->run_end_dts != AV_NOPTS_VALUE) {
            int idx_end = av_index_search_timestamp(in, c->run_end_dts, AVSEEK_FLAG_ANY);
            if (idx_end >= 0 && idx_end < n_idx) {
                for (int d = -4; d <= 4; d++) {
                    int k = idx_end + d;
                    if (k >= 0 && k < n_idx) {
                        const AVIndexEntry *ek = avformat_index_get_entry(in, k);
                        if (ek != NULL && ek->timestamp == c->run_end_dts && ek->pos == c->run_end_pos) {
                            matched_end = k;
                            break;
                        }
                    }
                }
            }
        } else if (!c->passed) {
            matched_end = n_idx;
            int64_t fsize = j->r->fmt->pb != NULL ? avio_size(j->r->fmt->pb) : -1;
            if (fsize >= 0 && strstr(j->r->fmt->iformat->name, "mp4") != NULL) {
                for (int k = matched_start; k < n_idx; k++) {
                    const AVIndexEntry *ek = avformat_index_get_entry(in, k);
                    if (ek != NULL && ek->pos > fsize - ek->size) {
                        matched_end = k;
                        break;
                    }
                }
            }
        }
    }
    if (matched_start >= 0 && matched_end >= matched_start &&
        c->run_copied_written != (int64_t)(matched_end - matched_start)) {
        return PION_FFMPEG_E_FRAME_COUNT;
    }
    return 0;
}

static int hold_copy_packet(copied_t *c, AVPacket *p) {
    if (c->held_pkt == NULL) {
        c->held_pkt = av_packet_alloc();
        if (c->held_pkt == NULL) {
            return AVERROR(ENOMEM);
        }
    }
    av_packet_move_ref(c->held_pkt, p);
    c->has_held_pkt = 1;
    return 0;
}

static int copy_video(job_t *j, AVPacket *p) {
    copied_t *c = &j->copy;
    const AVStream *in = j->r->fmt->streams[j->video_index];
    if (p->size <= 0) {
        if (c->started && !c->passed) {
            c->run_has_hidden = 1;
        }
        return 0;
    }
    if (c->smart_video && !c->video_has_copy) {
        return 0;
    }
    if (c->smart_video && j->speed != 1000000) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if ((p->flags & AV_PKT_FLAG_CORRUPT) != 0 && !is_mpegts_join_corrupt(j, in, p)) {
        return AVERROR_INVALIDDATA; // truncated or damaged packet: fall back to re-encoding
    }
    int rc = check_copied(in, p);
    if (rc < 0) {
        return rc;
    }
    if (!smart_valid_length_prefixed_nalus(in->codecpar, p->data, p->size)) {
        return AVERROR_INVALIDDATA;
    }
    int64_t t = rel_us(j->r, in, p->pts);
    int64_t want_start = c->smart_video ? c->copy_start_us : j->start_us;
    int64_t want_end = c->smart_video ? c->copy_end_us : c->run_end_us;
    if (c->find_last) {
        int untaken = p->dts != AV_NOPTS_VALUE && rel_us(j->r, in, p->dts) >= j->start_us;
        c->find_last = !untaken && p->pts != c->last_pts;
        if (!untaken) {
            return 0;
        }
    }
    int hidden = (p->flags & AV_PKT_FLAG_DISCARD) != 0;
    int64_t shown = t;
    if (!c->started) {
        if (hidden || t < want_start - CUT_NEAR_US) {
            c->earlier = 1;
            return 0;
        }
        int allow_first = j->part == 0 && !c->has_head_bridge;
        // The cut may even end before that first picture's own timestamp.
        if (!c->has_head_bridge && t > want_start && first_edit_picture(j->r, p, want_start)) {
            shown = want_start;
        }
        if (shown > want_start + (c->earlier || c->has_head_bridge ? CUT_NEAR_US : CUT_LATE_US) ||
            !can_start(in->codecpar, p, allow_first)) {
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: cut start does not land on a clean keyframe");
        }
        c->started = 1;
        c->order.n = 0;
        c->first_pts = p->pts;
        c->run_first_pos = p->pos;
        c->run_first_dts = p->dts;
        int has_bridge_before = c->has_head_bridge && c->video_dts != AV_NOPTS_VALUE;
        if (has_bridge_before) {
            c->from_pts = p->pts - av_rescale_q(t - c->run_start_us, US, in->time_base);
        } else {
            c->from_pts = t > j->start_us + CUT_NEAR_US ? p->pts - av_rescale_q(t - j->start_us, US, in->time_base) : p->pts;
        }
    }
    c->last_pts = p->pts;
    if (p->pts < c->first_pts) {
        c->run_has_hidden = 1;
        return 0;
    }
    int64_t end_cut = want_end - CUT_NEAR_US;
    // On no-B-frame streams (video_delay == 0, src_max_reorder == 0, and dts == pts), drop a <0.5-frame tail sliver
    // immediately before the next run so adjacent runs never round onto the same CFR frame tick.
    if (c->has_next_run && (!c->smart_video || c->copy_end_us == c->run_end_us) &&
        in->codecpar->video_delay == 0 && c->src_max_reorder == 0 && p->pts != AV_NOPTS_VALUE && p->dts == p->pts) {
        AVRational fr = c->rate;
        if (fr.num > 0 && fr.den > 0) {
            int64_t half_frame = av_rescale_q(1, (AVRational){fr.den, fr.num}, US) / 2;
            if (half_frame > CUT_NEAR_US && half_frame < 50000) {
                end_cut = want_end - half_frame;
            }
        }
    }
    if (hidden || (c->mode != PION_FFMPEG_JOB_COPY_ALL && shown >= end_cut)) {
        if (hidden) {
            c->run_has_hidden = 1;
        }
        if (!hidden && c->smart_video && c->win_idx + 1 < c->n_wins && t >= end_cut) {
            if (!c->started || c->find_last) {
                return PION_FFMPEG_E_NO_TIMES;
            }
            c->run_end_pos = p->pos;
            c->run_end_dts = p->dts;
            c->run_end_seen_us = t;
            int wrc = put_undated_copies(j, AV_NOPTS_VALUE);
            if (wrc >= 0 && (c->n_undated != 0 || c->run_copied_written != c->run_copied_seen)) {
                wrc = AVERROR_INVALIDDATA;
            }
            if (wrc >= 0) {
                wrc = check_copy_window_count(j);
            }
            if (wrc < 0) {
                return wrc;
            }
            wrc = hold_copy_packet(c, p);
            if (wrc < 0) {
                return wrc;
            }
            c->win_idx++;
            c->copy_start_us = c->win_starts[c->win_idx];
            c->copy_end_us = c->win_ends[c->win_idx];
            c->video_has_copy = c->copy_end_us > c->copy_start_us;
            c->has_head_bridge = 1;
            c->started = 0;
            c->earlier = 0;
            c->passed = 0;
            c->find_last = 0;
            c->run_copied_seen = 0;
            c->run_copied_written = 0;
            c->run_has_hidden = 0;
            c->run_first_pos = -1;
            c->run_first_dts = AV_NOPTS_VALUE;
            c->run_end_pos = -1;
            c->run_end_dts = AV_NOPTS_VALUE;
            c->run_end_seen_us = AV_NOPTS_VALUE;
            return PION_FFMPEG_JOB_PATCH;
        }
        if (!hidden && c->smart_video && c->patch_mode && c->win_idx + 1 >= c->n_wins &&
            c->copy_end_us < c->run_end_us && !c->tail_patch_signaled && t >= end_cut) {
            if (!c->started || c->find_last) {
                return PION_FFMPEG_E_NO_TIMES;
            }
            c->passed = 1;
            c->run_end_pos = p->pos;
            c->run_end_dts = p->dts;
            c->run_end_seen_us = t;
            int wrc = put_undated_copies(j, AV_NOPTS_VALUE);
            if (wrc >= 0 && (c->n_undated != 0 || c->run_copied_written != c->run_copied_seen)) {
                wrc = AVERROR_INVALIDDATA;
            }
            if (wrc >= 0) {
                wrc = check_copy_window_count(j);
            }
            if (wrc < 0) {
                return wrc;
            }
            c->run_first_pos = -1;
            c->tail_patch_signaled = 1;
            j->video_over = 1;
            return PION_FFMPEG_JOB_PATCH;
        }
        if (!c->passed) {
            c->passed = 1;
            c->run_end_pos = p->pos;
            c->run_end_dts = p->dts;
            c->run_end_seen_us = t;
        }
        return 0;
    }
    if (c->passed) {
        return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: frame after cut end reordered before cut");
    }
    if (c->smart_video && c->video_codec_id == AV_CODEC_ID_H264) {
        int after = order_add(&c->order, p->pts);
        // The SPS of joined files all say one depth, and a decoder drops what comes later than that.
        if (after > c->src_max_reorder && (c->n_files > 1 || after > MOST_AHEAD)) {
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: pictures further out of order than the SPS already written say");
        }
        smart_wait_for(c, after); // of one file only the bridges say it, and those to come may still say more
    }
    c->copied_packets_seen++;
    c->run_copied_seen++;
    c->last_end_us = t + (p->duration > 0 ? near_us(p->duration, in->time_base) : 0);
    // One distance for the whole run, so that nothing adds up from picture to picture or from part to part.
    AVRational tb = c->video->time_base;
    int64_t from = av_rescale_q(c->run_from_us, US, tb);
    if (p->pts == c->first_pts && (!c->has_head_bridge || c->video_dts == AV_NOPTS_VALUE)) {
        const int64_t early = p->pts - c->from_pts;
        p->duration += early;
        p->pts = c->from_pts;
        // The first of all is decoded earlier too. FFmpeg takes the time from the first to the last that is decoded for the length of
        // the pictures, and would leave out the last ones of this film.
        p->dts = c->video_dts != AV_NOPTS_VALUE || p->dts == AV_NOPTS_VALUE ? p->dts : av_sat_sub64(p->dts, early);
    }
    int64_t pts = av_rescale_q(p->pts - c->from_pts, in->time_base, tb);
    int64_t dts = p->dts == AV_NOPTS_VALUE ? p->dts : av_rescale_q(p->dts - c->from_pts, in->time_base, tb);
    if (is_far(pts) || (dts != AV_NOPTS_VALUE && is_far(dts))) {
        return AVERROR_INVALIDDATA;
    }
    p->pts = from + pts;
    if (c->max_video_pts != AV_NOPTS_VALUE && is_clean_break(in->codecpar, p) && p->pts <= c->max_video_pts) {
        return PION_FFMPEG_E_NO_TIMES;
    }
    p->duration = av_rescale_q(p->duration, in->time_base, tb);
    if (c->mode != PION_FFMPEG_JOB_COPY_ALL) {
        // Up to where the next run or tail bridge begins.
        int64_t room = av_rescale_q(c->run_from_us + want_end - rel_us(j->r, in, c->from_pts), US, tb) - p->pts;
        p->duration = room > 0 && p->duration > room ? room : p->duration;
    }
    if ((p->flags & AV_PKT_FLAG_KEY) != 0 && is_container(j->r, "mpegts")) {
        rc = copy_check_keyframe_ps(c, in->codecpar, p, 0);
        if (rc < 0) {
            return rc;
        }
    }
    if (c->smart_video && (p->flags & AV_PKT_FLAG_KEY) != 0) {
        rc = smart_check_packet_inline_sps(c, in->codecpar, p->data, p->size, c->is_avcc && !c->input_is_annexb_hevc, 1, NULL);
        if (rc < 0) {
            return rc;
        }
    }
    if (c->smart_video && c->input_is_annexb_hevc) {
        rc = smart_annexb_to_hvcc_packet(p);
        if (rc < 0) {
            return rc;
        }
    }
    if (!c->smart_video && c->hevc_turn != 0) {
        rc = sets_turn(j->w->fmt->oformat, c->video, &c->hevc_turn, p);
        if (rc < 0) {
            return rc;
        }
    }
    if (c->smart_video && (p->flags & AV_PKT_FLAG_KEY) != 0 && c->video_codec_id == AV_CODEC_ID_HEVC) {
        rc = smart_attach_hevc_ed_if_changed(c, p, c->src_hevc_ed, c->src_hevc_ed_len);
        if (rc < 0) {
            return rc;
        }
    }
    rc = smart_prepend_sps_pps(c, p);
    if (rc < 0) {
        return rc;
    }
    rc = smart_level_sps(c, p);
    if (rc < 0) {
        return rc;
    }
    if (dts == AV_NOPTS_VALUE) {
        if (c->n_undated == MOST_AHEAD) {
            return PION_FFMPEG_E_NO_TIMES;
        }
        AVPacket *kept = av_packet_alloc();
        if (kept == NULL) {
            return AVERROR(ENOMEM);
        }
        av_packet_move_ref(kept, p);
        c->undated[c->n_undated++] = kept;
        return 0;
    }
    p->dts = from + dts - c->input_dts_extra;
    rc = put_undated_copies(j, p->dts);
    if (rc < 0) {
        return rc;
    }
    int64_t written_pts = p->pts;
    rc = put_copied(j, c->video, p, &c->video_dts);
    if (rc >= 0) {
        if (c->max_video_pts == AV_NOPTS_VALUE || written_pts > c->max_video_pts) {
            c->max_video_pts = written_pts;
        }
        c->copied_packets_written++;
        c->run_copied_written++;
    }
    return rc;
}

// --- AAC-LC Audio Smart-Cut helpers (COPY_PARTS) ---
// Re-encodes only a small bridge (~100 ms) at each cut boundary with MDCT pre/post context,
// matched window_sequence + window_shape (via -aac_window_shape), and 5 ms linear fades,
// copying the remaining audio packets verbatim with bounded drift (<= 512 samples) and zero leaked audio.

typedef struct smart_br {
    const uint8_t *data;
    int bits;
    int pos;
} smart_br_t;

static int smart_br_read(smart_br_t *b, int n, uint32_t *out) {
    if (n < 0 || n > 32 || b->pos + n > b->bits) {
        return 0;
    }
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        int byte = b->pos >> 3;
        int shift = 7 - (b->pos & 7);
        v = (v << 1) | (uint32_t)((b->data[byte] >> shift) & 1u);
        b->pos++;
    }
    *out = v;
    return 1;
}

// Parses window_sequence (0=ONLY_LONG, 1=LONG_START, 2=EIGHT_SHORT, 3=LONG_STOP) and
// window_shape (0=SINE, 1=KBD) from a raw AAC-LC frame (ISO/IEC 14496-3 raw_data_block).
// Returns 1 on a clean single SCE or common-window CPE frame, 0 otherwise (including CPE with
// common_window == 0, which has independent L/R windows and cannot be window-matched cleanly).
static int smart_parse_aac_window(const uint8_t *data, int size, int *seq, int *shape) {
    if (data == NULL || size < 3) {
        return 0;
    }
    smart_br_t b = {data, size * 8, 0};
    for (int iter = 0; iter < 16; iter++) {
        uint32_t id = 0;
        if (!smart_br_read(&b, 3, &id)) {
            return 0;
        }
        if (id == 4u) { // ID_DSE
            uint32_t tag = 0, align = 0, cnt = 0, esc = 0;
            if (!smart_br_read(&b, 4, &tag) || !smart_br_read(&b, 1, &align) || !smart_br_read(&b, 8, &cnt)) {
                return 0;
            }
            if (cnt == 255u) {
                if (!smart_br_read(&b, 8, &esc)) {
                    return 0;
                }
                cnt += esc;
            }
            if (align != 0u) {
                b.pos = (b.pos + 7) & ~7;
            }
            if ((int64_t)b.pos + (int64_t)cnt * 8 > b.bits) {
                return 0;
            }
            b.pos += (int)cnt * 8;
            continue;
        }
        if (id == 6u) { // ID_FIL
            uint32_t cnt = 0, esc = 0;
            if (!smart_br_read(&b, 4, &cnt)) {
                return 0;
            }
            if (cnt == 15u) {
                if (!smart_br_read(&b, 8, &esc)) {
                    return 0;
                }
                cnt += esc - 1u;
            }
            if ((int64_t)b.pos + (int64_t)cnt * 8 > b.bits) {
                return 0;
            }
            b.pos += (int)cnt * 8;
            continue;
        }
        if (id == 0u) { // ID_SCE
            uint32_t tag = 0, gain = 0, rsv = 0, ws = 0, shp = 0;
            if (!smart_br_read(&b, 4, &tag) || !smart_br_read(&b, 8, &gain) || !smart_br_read(&b, 1, &rsv) ||
                !smart_br_read(&b, 2, &ws) || !smart_br_read(&b, 1, &shp) || rsv != 0u) {
                return 0;
            }
            *seq = (int)ws;
            *shape = (int)shp;
            return 1;
        }
        if (id == 1u) { // ID_CPE
            uint32_t tag = 0, cw = 0, rsv = 0, ws = 0, shp = 0;
            if (!smart_br_read(&b, 4, &tag) || !smart_br_read(&b, 1, &cw) || cw == 0u) {
                return 0;
            }
            if (!smart_br_read(&b, 1, &rsv) || !smart_br_read(&b, 2, &ws) || !smart_br_read(&b, 1, &shp) || rsv != 0u) {
                return 0;
            }
            *seq = (int)ws;
            *shape = (int)shp;
            return 1;
        }
        return 0;
    }
    return 0;
}

static int smart_right_long(int seq) {
    return seq == 0 || seq == 3; // ONLY_LONG or LONG_STOP
}

static int smart_left_long(int seq) {
    return seq == 0 || seq == 1; // ONLY_LONG or LONG_START
}

static int smart_pkt_push(AVPacket ***vec, int *n, int *cap, const AVPacket *src, int64_t p_s) {
    if (*n >= *cap) {
        int ncap = *cap > 0 ? *cap * 2 : 8;
        AVPacket **nv = realloc(*vec, (size_t)ncap * sizeof(*nv));
        if (nv == NULL) {
            return AVERROR(ENOMEM);
        }
        *vec = nv;
        *cap = ncap;
    }
    AVPacket *cp = av_packet_alloc();
    if (cp == NULL) {
        return AVERROR(ENOMEM);
    }
    int rc = av_packet_ref(cp, src);
    if (rc < 0) {
        av_packet_free(&cp);
        return rc;
    }
    cp->pts = p_s;
    cp->dts = p_s;
    cp->duration = SMART_FRAME_SIZE;
    (*vec)[(*n)++] = cp;
    return 0;
}

static int smart_pre_push(smart_audio_t *sa, const AVPacket *src, int64_t p_s) {
    AVPacket *cp = av_packet_alloc();
    if (cp == NULL) {
        return AVERROR(ENOMEM);
    }
    int rc = av_packet_ref(cp, src);
    if (rc < 0) {
        av_packet_free(&cp);
        return rc;
    }
    cp->pts = p_s;
    cp->dts = p_s;
    cp->duration = SMART_FRAME_SIZE;
    if (sa->n_pre_pkts == SMART_PRE_FRAMES) {
        av_packet_free(&sa->pre_pkts[0]);
        memmove(&sa->pre_pkts[0], &sa->pre_pkts[1], (SMART_PRE_FRAMES - 1) * sizeof(*sa->pre_pkts));
        sa->pre_pkts[SMART_PRE_FRAMES - 1] = cp;
    } else {
        sa->pre_pkts[sa->n_pre_pkts++] = cp;
    }
    return 0;
}

static int smart_pcm_ensure(float *buf[SMART_MAX_CH], int *cap, int channels, int need) {
    if (need <= *cap) {
        return 0;
    }
    int ncap = *cap > 0 ? *cap : 4096;
    while (ncap < need) {
        ncap *= 2;
    }
    for (int ch = 0; ch < channels; ch++) {
        float *nb = realloc(buf[ch], (size_t)ncap * sizeof(float));
        if (nb == NULL) {
            return AVERROR(ENOMEM);
        }
        buf[ch] = nb;
    }
    *cap = ncap;
    return 0;
}

static int smart_par_compatible(const AVCodecParameters *a, const AVCodecParameters *b) {
    if (a->codec_id != AV_CODEC_ID_AAC || b->codec_id != AV_CODEC_ID_AAC ||
        a->sample_rate != b->sample_rate || a->ch_layout.nb_channels != b->ch_layout.nb_channels ||
        a->extradata_size < 2 || b->extradata_size < 2) {
        return 0;
    }
    if (a->extradata[0] != b->extradata[0] || (a->extradata[1] & 0xF8) != (b->extradata[1] & 0xF8)) {
        return 0;
    }
    if ((a->extradata[0] >> 3) != 2 || (a->extradata[1] & 0x04) != 0) {
        return 0;
    }
    if (a->extradata_size > 2) {
        if (a->extradata_size == 5 && a->extradata[2] == 0x56 && a->extradata[3] == 0xE5 && a->extradata[4] == 0x00) {
            return 1;
        }
        return a->extradata_size == b->extradata_size &&
               memcmp(a->extradata, b->extradata, (size_t)a->extradata_size) == 0;
    }
    return 1;
}

static int smart_asc_compatible(const AVCodecParameters *in_par, const AVCodecContext *enc) {
    if (in_par->extradata_size < 2 || enc->extradata_size < 2) {
        return 0;
    }
    if (in_par->extradata[0] != enc->extradata[0] || (in_par->extradata[1] & 0xF8) != (enc->extradata[1] & 0xF8)) {
        return 0;
    }
    // Must be AAC-LC (audioObjectType == 2), frameLengthFlag == 0 (1024 samples), no explicit SBR/PS.
    if ((in_par->extradata[0] >> 3) != 2 || (in_par->extradata[1] & 0x04) != 0) {
        return 0;
    }
    if (in_par->extradata_size > 2) {
        // Allow FFmpeg's standard 5-byte plain AAC-LC ASC with syncExtensionType 0x2B7 & sbrPresentFlag == 0.
        if (in_par->extradata_size == 5 && in_par->extradata[2] == 0x56 && in_par->extradata[3] == 0xE5 && in_par->extradata[4] == 0x00) {
            return 1;
        }
        return in_par->extradata_size == enc->extradata_size &&
               memcmp(in_par->extradata, enc->extradata, (size_t)in_par->extradata_size) == 0;
    }
    return 1;
}

static AVCodecContext *smart_open_enc(const AVCodecParameters *par, int64_t bit_rate, int win_shape, int long_only) {
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (codec == NULL) {
        return NULL;
    }
    AVCodecContext *enc = avcodec_alloc_context3(codec);
    if (enc == NULL) {
        return NULL;
    }
    enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
    enc->sample_rate = par->sample_rate;
    enc->time_base = (AVRational){1, par->sample_rate};
    enc->bit_rate = bit_rate;
    enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (win_shape >= 0 && av_opt_set_int(enc->priv_data, "aac_window_shape", win_shape, 0) < 0) {
        avcodec_free_context(&enc);
        return NULL;
    }
    if (long_only != 0 && av_opt_set_int(enc->priv_data, "aac_window_long_only", 1, 0) < 0) {
        avcodec_free_context(&enc);
        return NULL;
    }
    if (av_channel_layout_copy(&enc->ch_layout, &par->ch_layout) < 0 || avcodec_open2(enc, codec, NULL) < 0) {
        avcodec_free_context(&enc);
        return NULL;
    }
    if (enc->frame_size != SMART_FRAME_SIZE || !smart_asc_compatible(par, enc)) {
        avcodec_free_context(&enc);
        return NULL;
    }
    return enc;
}

// Decodes up to 3 audio packets from an already-open AVFormatContext to detect implicit HE-AAC (SBR/PS)
// or non-1024 frame sizes that are not flagged in the 2-byte AudioSpecificConfig.
// Returns 1 if genuine plain AAC-LC (1024 samples, same sample_rate & channels), 0 otherwise.
static int smart_probe_plain_aac_lc_fmt(AVFormatContext *pfmt, int audio_index, const AVCodecParameters *par) {
    AVCodecContext *pdec = NULL;
    AVPacket *pkt = NULL;
    AVFrame *f = NULL;
    int ok = 0;

    if (audio_index < 0 || (unsigned)audio_index >= pfmt->nb_streams) {
        goto done;
    }
    const AVStream *st = pfmt->streams[audio_index];
    if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO || st->codecpar->codec_id != AV_CODEC_ID_AAC) {
        goto done;
    }
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    if (codec == NULL) {
        goto done;
    }
    pdec = avcodec_alloc_context3(codec);
    pkt = av_packet_alloc();
    f = av_frame_alloc();
    if (pdec == NULL || pkt == NULL || f == NULL) {
        goto done;
    }
    if (avcodec_parameters_to_context(pdec, st->codecpar) < 0 || avcodec_open2(pdec, codec, NULL) < 0) {
        goto done;
    }

    int decoded = 0;
    int mismatch = 0;
    int audio_scanned = 0;
    int total_scanned = 0;
    while (decoded < 3 && !mismatch && audio_scanned < 256 && total_scanned < 16384) {
        int rc = av_read_frame(pfmt, pkt);
        if (rc < 0) {
            break;
        }
        total_scanned++;
        if (pkt->stream_index != audio_index || pkt->size <= 0) {
            av_packet_unref(pkt);
            continue;
        }
        audio_scanned++;
        // Strip container priming/discard metadata (e.g. Apple CoreAudio 2112-sample Skip Samples)
        // so the AAC decoder yields raw 1024-sample AAC-LC frames instead of trimmed priming frames.
        av_packet_free_side_data(pkt);
        pkt->flags &= ~AV_PKT_FLAG_DISCARD;
        int sr = avcodec_send_packet(pdec, pkt);
        av_packet_unref(pkt);
        if (sr < 0 && sr != AVERROR(EAGAIN)) {
            continue;
        }
        while (decoded < 3 && !mismatch) {
            int rr = avcodec_receive_frame(pdec, f);
            if (rr == AVERROR(EAGAIN) || rr == AVERROR_EOF) {
                break;
            }
            if (rr < 0) {
                mismatch = 1;
                break;
            }
            if (f->sample_rate != par->sample_rate || f->nb_samples != SMART_FRAME_SIZE ||
                f->ch_layout.nb_channels != par->ch_layout.nb_channels ||
                pdec->profile == AV_PROFILE_AAC_HE || pdec->profile == AV_PROFILE_AAC_HE_V2) {
                mismatch = 1;
            } else {
                decoded++;
            }
            av_frame_unref(f);
        }
    }
    ok = decoded > 0 && !mismatch;

done:
    av_frame_free(&f);
    av_packet_free(&pkt);
    avcodec_free_context(&pdec);
    return ok;
}

static int smart_probe_plain_aac_lc(const char *in_url, int audio_index, const AVCodecParameters *par, int64_t probesize) {
    AVFormatContext *pfmt = NULL;
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "protocol_whitelist", "file", 0);
    int orc = avformat_open_input(&pfmt, in_url, NULL, &opts);
    av_dict_free(&opts);
    int ok = 0;
    if (orc >= 0 && probesize > pfmt->probesize) {
        pfmt->probesize = probesize;
    }
    int frc = -1;
    if (orc >= 0) {
        const unsigned orig_n = pfmt->nb_streams;
        AVDictionary **sopts = orig_n > 0 ? calloc(orig_n, sizeof(*sopts)) : NULL;
        int any = 0;
        for (unsigned s = 0; sopts != NULL && s < orig_n; s++) {
            if (pfmt->streams[s]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                av_dict_set(&sopts[s], "skip_frame", "all", 0);
                any = 1;
            }
        }
        frc = avformat_find_stream_info(pfmt, any ? sopts : NULL);
        if (sopts != NULL) {
            for (unsigned s = 0; s < orig_n; s++) {
                av_dict_free(&sopts[s]);
            }
            free(sopts);
        }
    }
    if (orc >= 0 && frc >= 0) {
        if (pfmt->iformat == NULL || strstr(pfmt->iformat->name, "avi") == NULL) {
            for (unsigned s = 0; s < pfmt->nb_streams; s++) {
                pfmt->streams[s]->discard = (int)s == audio_index ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
            }
        }
        ok = smart_probe_plain_aac_lc_fmt(pfmt, audio_index, par);
    }
    avformat_close_input(&pfmt);
    return ok;
}

// Shared constants & helpers used by both `smart_init` / `enter_copy` / `copy_audio` / `smart_finish_run`
// and `pion_ffmpeg_web_sound_plan` so planning and exporting obey the exact same rules.
static int smart_ramp_samples(int sample_rate) {
    int r = (int)av_rescale(SMART_RAMP_US, sample_rate, 1000000);
    return r < 1 ? 1 : r;
}

static int64_t smart_tick_tol(int sample_rate, AVRational tb) {
    int64_t tick_s = av_rescale_rnd(1, (int64_t)sample_rate * tb.num, tb.den, AV_ROUND_UP);
    int64_t tol = tick_s > 0 ? tick_s * 2 : 2;
    if (tol < 64) {
        tol = 64;
    } else if (tol > SMART_FRAME_SIZE / 2) {
        tol = SMART_FRAME_SIZE / 2;
    }
    return tol;
}

static int64_t smart_stop_margin(int sample_rate, int copy_to_eof) {
    return copy_to_eof ? 0 : (2 * SMART_FRAME_SIZE + smart_ramp_samples(sample_rate) + SMART_FRAME_SIZE / 2);
}

static int smart_first_pkt_ok(int64_t p_s, int64_t run_in_start_s, int need_head_splice, int64_t tick_tol) {
    return p_s <= run_in_start_s + (need_head_splice ? 2 * SMART_FRAME_SIZE : tick_tol);
}

static int smart_gap_ok(int64_t gap_s, int sample_rate) {
    return !(gap_s > 2 * (int64_t)sample_rate || gap_s < -4 * SMART_FRAME_SIZE);
}

static int smart_tail_gap_ok(int64_t run_in_end_s, int64_t next_in_s, int sample_rate, int is_final) {
    return !(run_in_end_s - next_in_s > sample_rate ||
             (!is_final && run_in_end_s - next_in_s > 2 * SMART_FRAME_SIZE + 128));
}

static int smart_is_copy_to_eof(const reader_t *r, int audio_index, int sample_rate, int64_t run_in_end_s,
                                int is_final, int cut_short) {
    if (!is_final || cut_short || audio_index < 0) {
        return 0;
    }
    AVStream *ast = r->fmt->streams[audio_index];
    AVRational sr_tb = {1, sample_rate};
    int64_t start_s = av_rescale_q(r->start_us, US, sr_tb);
    int64_t fmt_dur_s = r->fmt->duration > 0 && r->fmt->duration != AV_NOPTS_VALUE
                            ? av_rescale_q(r->fmt->duration, US, sr_tb)
                            : -1;
    if (fmt_dur_s <= 0) {
        return 0;
    }
    int64_t a_end_s = fmt_dur_s;
    int n_aidx = avformat_index_get_entries_count(ast);
    if (n_aidx > 0 && strstr(r->fmt->iformat->name, "mp4") != NULL) {
        const AVIndexEntry *last = avformat_index_get_entry(ast, n_aidx - 1);
        if (last != NULL && last->timestamp != AV_NOPTS_VALUE) {
            int64_t idx_end_s = av_rescale_q(last->timestamp, ast->time_base, sr_tb) - start_s + SMART_FRAME_SIZE;
            if (idx_end_s > a_end_s) {
                a_end_s = idx_end_s;
            }
        }
    }
    if (ast->duration > 0 && ast->duration != AV_NOPTS_VALUE) {
        int64_t ast_start = ast->start_time != AV_NOPTS_VALUE ? ast->start_time : 0;
        int64_t st_end_s = av_rescale_q(ast_start + ast->duration, ast->time_base, sr_tb) - start_s;
        if (st_end_s > a_end_s) {
            a_end_s = st_end_s;
        }
    }
    return run_in_end_s >= a_end_s - 2 * SMART_FRAME_SIZE && run_in_end_s <= a_end_s + sample_rate;
}

static int smart_aac_eligible(const AVCodecParameters *par, int64_t fallback_bitrate, int64_t *out_br) {
    if (par->codec_id != AV_CODEC_ID_AAC || par->sample_rate <= 0 ||
        (par->ch_layout.nb_channels != 1 && par->ch_layout.nb_channels != 2) ||
        (par->profile != AV_PROFILE_AAC_LOW && par->profile != AV_PROFILE_UNKNOWN)) {
        return 0;
    }
    int64_t br = par->bit_rate > 0 ? par->bit_rate : fallback_bitrate;
    // Short bridges need >= 256 kbps so the AAC bit reservoir does not starve on splice frames.
    if (br < 256000) {
        br = 256000;
    } else if (br > 320000) {
        br = 320000;
    }
    AVCodecContext *probe = smart_open_enc(par, br, 0, 0);
    if (probe == NULL) {
        return 0;
    }
    avcodec_free_context(&probe);
    if (out_br != NULL) {
        *out_br = br;
    }
    return 1;
}

// Returns 1 if smart-cut is eligible and initialized, 0 if incompatible (caller falls back to COPY_PICTURES), < 0 on OOM.
static int smart_init(job_t *j, const char *in_url, const AVCodecParameters *par, int64_t fallback_bitrate) {
    int64_t br = 0;
    if (!smart_aac_eligible(par, fallback_bitrate, &br)) {
        return 0;
    }
    if (!smart_probe_plain_aac_lc(in_url, j->r->audio[0].index, par, j->r->fmt->probesize)) {
        return 0;
    }

    smart_audio_t *sa = &j->copy.smart;
    sa->df = av_frame_alloc();
    sa->ef = av_frame_alloc();
    sa->epkt = av_packet_alloc();
    if (sa->df == NULL || sa->ef == NULL || sa->epkt == NULL) {
        smart_free(sa);
        return AVERROR(ENOMEM);
    }
    sa->enabled = 1;
    sa->sample_rate = par->sample_rate;
    sa->channels = par->ch_layout.nb_channels;
    sa->ramp_samples = smart_ramp_samples(par->sample_rate);
    sa->bit_rate = br;
    sa->pending_left_shape = -1;
    sa->bridge_win_shape = -1;
    return 1;
}

// Decodes `pkts[0..n_pkts-1]` using `j->r->audio[0].ctx` and fills `out` with exact samples `[want_from_s, want_to_s)`.
// Any missing samples are zero-filled so `out` always has exactly `want_to_s - want_from_s` samples per channel.
static int smart_decode_range(job_t *j, AVPacket **pkts, int n_pkts, int64_t want_from_s, int64_t want_to_s,
                              float *out[SMART_MAX_CH]) {
    smart_audio_t *sa = &j->copy.smart;
    int want_n = (int)(want_to_s - want_from_s);
    for (int ch = 0; ch < sa->channels; ch++) {
        out[ch] = NULL;
    }
    if (want_n <= 0) {
        return 0;
    }
    for (int ch = 0; ch < sa->channels; ch++) {
        out[ch] = calloc((size_t)want_n, sizeof(float));
        if (out[ch] == NULL) {
            for (int k = 0; k < ch; k++) {
                free(out[k]);
                out[k] = NULL;
            }
            return AVERROR(ENOMEM);
        }
    }
    if (n_pkts <= 0) {
        return 0;
    }
    AVCodecContext *dec = j->r->audio[0].ctx;
    const AVStream *in = j->r->fmt->streams[j->r->audio[0].index];
    avcodec_flush_buffers(dec);
    undated_reset(&j->r->audio[0].undated);

    // Every packet stored in smart_audio_t carries exact contiguous sample units in pts (relative to r->start_us),
    // eliminating coarse container tick jitter (e.g. Matroska's 1 ms time_base).
    int64_t next_s = pkts[0]->pts != AV_NOPTS_VALUE ? pkts[0]->pts : want_from_s;
    float *tmp_ch[SMART_MAX_CH] = {NULL, NULL};
    int tmp_cap = 0;
    AVPacket *clean = av_packet_alloc();
    if (clean == NULL) {
        for (int ch = 0; ch < sa->channels; ch++) {
            free(out[ch]);
            out[ch] = NULL;
        }
        return AVERROR(ENOMEM);
    }
    int rc = 0;

    for (int i = 0; i <= n_pkts && rc >= 0; i++) {
        const AVPacket *pkt = NULL;
        if (i < n_pkts) {
            av_packet_unref(clean);
            rc = av_packet_ref(clean, pkts[i]);
            if (rc < 0) {
                break;
            }
            // Strip container Skip Samples / discard flags so raw decoded PCM matches exact packet sample PTS.
            av_packet_free_side_data(clean);
            clean->flags &= ~AV_PKT_FLAG_DISCARD;
            pkt = clean;
        }
        rc = avcodec_send_packet(dec, pkt);
        if (rc < 0 && rc != AVERROR_EOF && !damaged(rc)) {
            break;
        }
        rc = 0;
        for (;;) {
            av_frame_unref(sa->df);
            int gr = avcodec_receive_frame(dec, sa->df);
            if (gr == AVERROR(EAGAIN) || gr == AVERROR_EOF) {
                break;
            }
            if (gr < 0) {
                if (!damaged(gr)) {
                    rc = gr;
                }
                break;
            }
            int64_t f_s = sa->df->pts != AV_NOPTS_VALUE ? sa->df->pts : next_s;
            int ns = sa->df->nb_samples;
            next_s = f_s + ns;
            int64_t lo = f_s > want_from_s ? f_s : want_from_s;
            int64_t hi = f_s + ns < want_to_s ? f_s + ns : want_to_s;
            if (lo >= hi) {
                continue;
            }
            int off_in = (int)(lo - f_s);
            int off_out = (int)(lo - want_from_s);
            int copy_n = (int)(hi - lo);
            if (sa->df->format == AV_SAMPLE_FMT_FLTP && sa->df->ch_layout.nb_channels == sa->channels &&
                sa->df->sample_rate == sa->sample_rate) {
                for (int ch = 0; ch < sa->channels; ch++) {
                    const float *src = (const float *)sa->df->extended_data[ch];
                    memcpy(out[ch] + off_out, src + off_in, (size_t)copy_n * sizeof(float));
                }
            } else {
                if (sa->swr == NULL || sa->swr_fmt != sa->df->format || sa->swr_rate != sa->df->sample_rate ||
                    sa->swr_ch != sa->df->ch_layout.nb_channels) {
                    swr_free(&sa->swr);
                    AVChannelLayout out_layout = {0};
                    rc = av_channel_layout_copy(&out_layout, &in->codecpar->ch_layout);
                    if (rc >= 0) {
                        rc = swr_alloc_set_opts2(&sa->swr, &out_layout, AV_SAMPLE_FMT_FLTP, sa->sample_rate,
                                                 &sa->df->ch_layout, (enum AVSampleFormat)sa->df->format, sa->df->sample_rate, 0, NULL);
                    }
                    av_channel_layout_uninit(&out_layout);
                    if (rc >= 0) {
                        rc = swr_init(sa->swr);
                    }
                    if (rc < 0) {
                        break;
                    }
                    sa->swr_fmt = sa->df->format;
                    sa->swr_rate = sa->df->sample_rate;
                    sa->swr_ch = sa->df->ch_layout.nb_channels;
                }
                int out_max = (int)av_rescale_rnd(ns, sa->sample_rate, sa->df->sample_rate, AV_ROUND_UP) + 64;
                rc = smart_pcm_ensure(tmp_ch, &tmp_cap, sa->channels, out_max);
                if (rc < 0) {
                    break;
                }
                uint8_t *dst_ptrs[SMART_MAX_CH] = {(uint8_t *)tmp_ch[0], (uint8_t *)tmp_ch[1]};
                int conv = swr_convert(sa->swr, dst_ptrs, out_max, (const uint8_t **)sa->df->extended_data, ns);
                if (conv < 0) {
                    rc = conv;
                    break;
                }
                if (off_in < conv) {
                    int n2 = conv - off_in < copy_n ? conv - off_in : copy_n;
                    for (int ch = 0; ch < sa->channels; ch++) {
                        memcpy(out[ch] + off_out, tmp_ch[ch] + off_in, (size_t)n2 * sizeof(float));
                    }
                }
            }
        }
    }
    av_packet_free(&clean);
    for (int ch = 0; ch < SMART_MAX_CH; ch++) {
        free(tmp_ch[ch]);
    }
    avcodec_flush_buffers(dec);
    undated_reset(&j->r->audio[0].undated);
    if (rc < 0) {
        for (int ch = 0; ch < sa->channels; ch++) {
            free(out[ch]);
            out[ch] = NULL;
        }
    }
    return rc;
}

// Ping-pong mirror index into [0, n - 1] so every adjacent reflected sample pair
// is an actual adjacent pair from the kept source audio (zero new discontinuity).
static int smart_mirror_idx(int n, int k) {
    if (n <= 1) {
        return 0;
    }
    int period = 2 * (n - 1);
    int m = k % period;
    return m < n ? m : period - m;
}

static void smart_apply_ramp(float *pcm[SMART_MAX_CH], int channels, int start, int len, int fade_in) {
    if (len <= 0) {
        return;
    }
    for (int i = 0; i < len; i++) {
        double t = len > 1 ? (double)i / (double)(len - 1) : 1.0;
        float g = (float)(fade_in ? t : 1.0 - t);
        for (int ch = 0; ch < channels; ch++) {
            pcm[ch][start + i] *= g;
        }
    }
}

// Encodes `total_frames` 1024-sample frames through a fresh AAC-LC encoder locked to `win_shape`
// (-1 = default psychoacoustic, 0 = SINE, 1 = KBD), verifies emitted boundary packets' window
// sequence & shape before writing, and writes only the `emit_count` frames starting at
// `emit_first_frame` (plus optional priming packet at -1024 when `include_priming` is set).
// If psychoacoustic windowing chooses a short/mismatched window at either boundary, retries once
// with `aac_window_long_only = 1` (ONLY_LONG_SEQUENCE + common_window=1) so a transient near a seam
// never triggers a full audio track re-encode.
static int smart_encode_emit(job_t *j, float *buf[SMART_MAX_CH], int total_frames, int emit_first_frame,
                             int emit_count, int include_priming, int64_t out_start_s,
                             int win_shape, int check_left, int check_right) {
    copied_t *c = &j->copy;
    smart_audio_t *sa = &c->smart;
    AVRational sr_tb = {1, sa->sample_rate};
    AVRational out_tb = c->audio->time_base;
    AVPacket *priming_pkt = NULL;
    AVPacket **bridge = NULL;
    int emitted = 0;
    int rc = 0;
    const char *fail_why = NULL;

    for (int attempt = 0; attempt < 2; attempt++) {
        av_packet_free(&priming_pkt);
        if (bridge != NULL) {
            for (int i = 0; i < emit_count; i++) {
                av_packet_free(&bridge[i]);
            }
            free(bridge);
            bridge = NULL;
        }
        emitted = 0;
        rc = 0;
        fail_why = NULL;

        AVCodecContext *enc = smart_open_enc(c->audio->codecpar, sa->bit_rate, win_shape, attempt);
        if (enc == NULL) {
            rc = PION_FFMPEG_E_JOIN_OPEN;
            fail_why = "audio: AAC bridge encoder init failed";
            break;
        }
        bridge = emit_count > 0 ? calloc((size_t)emit_count, sizeof(*bridge)) : NULL;
        rc = emit_count > 0 && bridge == NULL ? AVERROR(ENOMEM) : 0;

        for (int f = 0; f <= total_frames && rc >= 0; f++) {
            AVFrame *send_f = NULL;
            if (f < total_frames) {
                av_frame_unref(sa->ef);
                sa->ef->format = AV_SAMPLE_FMT_FLTP;
                sa->ef->sample_rate = sa->sample_rate;
                sa->ef->nb_samples = SMART_FRAME_SIZE;
                rc = av_channel_layout_copy(&sa->ef->ch_layout, &enc->ch_layout);
                if (rc >= 0) {
                    rc = av_frame_get_buffer(sa->ef, 0);
                }
                if (rc < 0) {
                    break;
                }
                for (int ch = 0; ch < sa->channels; ch++) {
                    memcpy(sa->ef->extended_data[ch], buf[ch] + (size_t)f * SMART_FRAME_SIZE,
                           SMART_FRAME_SIZE * sizeof(float));
                }
                sa->ef->pts = (int64_t)f * SMART_FRAME_SIZE;
                send_f = sa->ef;
            }
            rc = avcodec_send_frame(enc, send_f);
            if (rc < 0 && rc != AVERROR_EOF) {
                break;
            }
            rc = 0;
            for (;;) {
                av_packet_unref(sa->epkt);
                int gr = avcodec_receive_packet(enc, sa->epkt);
                if (gr == AVERROR(EAGAIN) || gr == AVERROR_EOF) {
                    break;
                }
                if (gr < 0) {
                    rc = gr;
                    break;
                }
                int64_t p_s = sa->epkt->pts;
                if (include_priming && p_s == -SMART_FRAME_SIZE && priming_pkt == NULL) {
                    priming_pkt = av_packet_alloc();
                    if (priming_pkt == NULL) {
                        rc = AVERROR(ENOMEM);
                        break;
                    }
                    av_packet_move_ref(priming_pkt, sa->epkt);
                    priming_pkt->pts = av_rescale_q(out_start_s - SMART_FRAME_SIZE, sr_tb, out_tb);
                    priming_pkt->dts = priming_pkt->pts;
                    priming_pkt->duration = av_rescale_q(SMART_FRAME_SIZE, sr_tb, out_tb);
                    priming_pkt->flags |= AV_PKT_FLAG_DISCARD;
                } else if (p_s >= (int64_t)emit_first_frame * SMART_FRAME_SIZE &&
                           p_s < (int64_t)(emit_first_frame + emit_count) * SMART_FRAME_SIZE) {
                    int idx = (int)((p_s / SMART_FRAME_SIZE) - emit_first_frame);
                    if (idx >= 0 && idx < emit_count && bridge[idx] == NULL) {
                        bridge[idx] = av_packet_alloc();
                        if (bridge[idx] == NULL) {
                            rc = AVERROR(ENOMEM);
                            break;
                        }
                        av_packet_move_ref(bridge[idx], sa->epkt);
                        int64_t s_pos = out_start_s + (int64_t)idx * SMART_FRAME_SIZE;
                        bridge[idx]->pts = av_rescale_q(s_pos, sr_tb, out_tb);
                        bridge[idx]->dts = bridge[idx]->pts;
                        bridge[idx]->duration = av_rescale_q(SMART_FRAME_SIZE, sr_tb, out_tb);
                        emitted++;
                    }
                }
            }
        }
        avcodec_free_context(&enc);

        if (rc < 0) {
            break; // hard encoder / OOM error: do not retry
        }
        int need_retry = 0;
        if (emitted != emit_count) {
            rc = PION_FFMPEG_E_JOIN_OPEN;
            fail_why = "audio: bridge encoder packet count mismatch";
            need_retry = 1;
        }
        if (rc >= 0 && emit_count > 0 && check_left) {
            int seq0 = 0, shp0 = 0;
            if (bridge[0] == NULL || !smart_parse_aac_window(bridge[0]->data, bridge[0]->size, &seq0, &shp0) ||
                !smart_left_long(seq0) || (win_shape >= 0 && shp0 != win_shape)) {
                rc = PION_FFMPEG_E_JOIN_OPEN;
                fail_why = "audio: bridge left boundary window check failed";
                need_retry = 1;
            }
        }
        if (rc >= 0 && emit_count > 0 && check_right) {
            int seqL = 0, shpL = 0;
            AVPacket *last = bridge[emit_count - 1];
            if (last == NULL || !smart_parse_aac_window(last->data, last->size, &seqL, &shpL) ||
                !smart_right_long(seqL) || (win_shape >= 0 && shpL != win_shape)) {
                rc = PION_FFMPEG_E_JOIN_OPEN;
                fail_why = "audio: bridge right boundary window check failed";
                need_retry = 1;
            }
        }
        if (!need_retry) {
            break;
        }
    }

    if (rc < 0 && fail_why != NULL) {
        web_fail(rc, fail_why);
    }
    if (rc >= 0 && priming_pkt != NULL) {
        rc = put_copied(j, c->audio, priming_pkt, &c->audio_dts);
        sa->emitted_any = 1;
    }
    for (int i = 0; i < emit_count && rc >= 0; i++) {
        rc = put_copied(j, c->audio, bridge[i], &c->audio_dts);
        sa->emitted_any = 1;
    }
    av_packet_free(&priming_pkt);
    if (bridge != NULL) {
        for (int i = 0; i < emit_count; i++) {
            av_packet_free(&bridge[i]);
        }
        free(bridge);
    }
    if (rc >= 0) {
        sa->out_cursor_s = out_start_s + (int64_t)emitted * SMART_FRAME_SIZE;
    }
    return rc;
}

static int smart_emit_raw_copied_dur(job_t *j, AVPacket *p, int64_t p_e, int64_t dur_s) {
    copied_t *c = &j->copy;
    smart_audio_t *sa = &c->smart;
    AVRational sr_tb = {1, sa->sample_rate};
    AVRational out_tb = c->audio->time_base;
    int rc = smart_pre_push(sa, p, p_e - SMART_FRAME_SIZE);
    if (rc < 0) {
        return rc;
    }
    int64_t s_pos = sa->out_cursor_s;
    int64_t use_dur = dur_s > 0 && dur_s <= SMART_FRAME_SIZE ? dur_s : SMART_FRAME_SIZE;
    p->pts = av_rescale_q(s_pos, sr_tb, out_tb);
    p->dts = p->pts;
    p->duration = av_rescale_q(use_dur, sr_tb, out_tb);
    rc = put_copied(j, c->audio, p, &c->audio_dts);
    if (rc >= 0) {
        sa->out_cursor_s = s_pos + use_dur;
        sa->last_copied_end_s = p_e;
        sa->run_copied_any = 1;
        sa->emitted_any = 1;
    }
    return rc;
}

static int smart_emit_raw_copied(job_t *j, AVPacket *p, int64_t p_e) {
    return smart_emit_raw_copied_dur(j, p, p_e, SMART_FRAME_SIZE);
}

// Emits the pending bridge (pre_pcm + tail_pcm + head_pcm + post_pcm) and then directly copies post_pkts[0..3].
static int smart_emit_bridge(job_t *j) {
    copied_t *c = &j->copy;
    smart_audio_t *sa = &c->smart;

    // Combine head_pkts + post_pkts to decode exact [S_B, C_B + 4*1024).
    int n_all = sa->n_head_pkts + sa->n_post_pkts;
    AVPacket **all = malloc((size_t)n_all * sizeof(*all));
    if (all == NULL) {
        return AVERROR(ENOMEM);
    }
    for (int i = 0; i < sa->n_head_pkts; i++) {
        all[i] = sa->head_pkts[i];
    }
    for (int i = 0; i < sa->n_post_pkts; i++) {
        all[sa->n_head_pkts + i] = sa->post_pkts[i];
    }
    int64_t dec_from = sa->splice_in_start_s;
    int64_t dec_to = sa->post_start_s + (int64_t)sa->n_post_pkts * SMART_FRAME_SIZE;
    float *hp[SMART_MAX_CH] = {NULL, NULL};
    int rc = smart_decode_range(j, all, n_all, dec_from, dec_to, hp);
    free(all);
    if (rc < 0) {
        return rc;
    }

    int head_n = (int)(sa->post_start_s - dec_from);
    if (head_n < 0) {
        head_n = 0;
    }
    int post_n = (int)(dec_to - sa->post_start_s);
    int tail_n = sa->has_pending ? sa->n_tail_pcm : 0;
    int pre_n = sa->has_pending ? sa->n_pre_pcm : 0;

    // Target output sample where post_pkts[0] (C_B) should land.
    int64_t target_cb = sa->splice_out_start_s + (sa->post_start_s - sa->splice_in_start_s);
    int64_t ideal_bridge = target_cb - sa->out_cursor_s;
    int64_t k_frames = ideal_bridge > 0 ? (ideal_bridge + SMART_FRAME_SIZE / 2) / SMART_FRAME_SIZE : 0;
    if (k_frames < 1 && (tail_n + head_n) > 0) {
        k_frames = 1;
    }
    // Preserve intact 2-frame (2048-sample) MDCT + psychoacoustic lookahead + ramp room on both sides of the bridge
    // so the 5 ms fade cannot trigger a short-block transition on B_0 or B_{k-1}. Trailing silence appended for a
    // mid-run gap (`tail_gap_zeros`) is trimmed first before touching real audio.
    int tail_gap = sa->has_pending && sa->tail_gap_zeros > 0 ? sa->tail_gap_zeros : 0;
    if (tail_gap > tail_n) {
        tail_gap = tail_n;
    }
    int tail_audio_n = tail_n - tail_gap;
    int tail_min = pre_n > 0 ? 2 * SMART_FRAME_SIZE + sa->ramp_samples : 0;
    if (tail_min > tail_audio_n) {
        tail_min = tail_audio_n;
    }
    int head_min_keep = 2 * SMART_FRAME_SIZE + (sa->has_pending ? sa->ramp_samples : 0);
    if (head_min_keep > head_n) {
        head_min_keep = head_n;
    }
    while ((int)(k_frames * SMART_FRAME_SIZE) < tail_min + head_min_keep) {
        k_frames++;
    }
    int body_n = (int)(k_frames * SMART_FRAME_SIZE);
    int delta = body_n - (tail_n + head_n);

    // Trim strictly inside tail_gap, then tail_audio_n / head_n if delta < 0, keeping MDCT boundary frames untouched.
    int tail_keep = tail_n;
    int head_skip = 0;
    int head_keep = head_n;
    if (delta < 0) {
        int trim = -delta;
        int gap_cut = trim < tail_gap ? trim : tail_gap;
        tail_keep -= gap_cut;
        tail_gap -= gap_cut;
        trim -= gap_cut;
        if (trim > 0) {
            int tail_room = (tail_keep - tail_gap) - tail_min;
            if (tail_room < 0) {
                tail_room = 0;
            }
            int head_room = head_keep - head_min_keep;
            int t_cut = trim / 2;
            if (t_cut > tail_room) {
                t_cut = tail_room;
            }
            int h_cut = trim - t_cut;
            if (h_cut > head_room) {
                h_cut = head_room;
                t_cut = trim - h_cut;
                if (t_cut > tail_room) {
                    t_cut = tail_room;
                }
            }
            tail_keep -= t_cut;
            head_skip = h_cut;
            head_keep -= h_cut;
        }
    }
    int pad = body_n - (tail_keep + head_keep);
    if (pad < 0) {
        pad = 0;
    }
    // Fill alignment padding (<= 512 samples) by mirroring strictly kept samples across a regular cut under the
    // 5 ms fades; for a mid-run silence gap (`tail_gap > 0`), extend the silence gap directly.
    int pad_l = 0, pad_r = 0;
    if (pad > 0 && tail_gap == 0) {
        if (sa->has_pending && tail_keep > 0 && head_keep > 0) {
            pad_l = pad / 2;
            pad_r = pad - pad_l;
        } else if (tail_keep > 0) {
            pad_l = pad;
        } else if (head_keep > 0) {
            pad_r = pad;
        }
    }
    int zero_gap = pad - (pad_l + pad_r);

    // Apply 5 ms linear fades on both sides of an actual cut seam (has_pending == 1).
    int pre_frames = pre_n / SMART_FRAME_SIZE;
    int post_frames = post_n / SMART_FRAME_SIZE;
    int total_frames = pre_frames + (int)k_frames + post_frames;
    float *enc_buf[SMART_MAX_CH] = {NULL, NULL};
    for (int ch = 0; ch < sa->channels; ch++) {
        enc_buf[ch] = calloc((size_t)total_frames * SMART_FRAME_SIZE, sizeof(float));
        if (enc_buf[ch] == NULL) {
            rc = AVERROR(ENOMEM);
            break;
        }
        int pos = 0;
        if (pre_n > 0) {
            memcpy(enc_buf[ch] + pos, sa->pre_pcm[ch], (size_t)pre_n * sizeof(float));
            pos += pre_n;
        }
        if (tail_keep > 0) {
            memcpy(enc_buf[ch] + pos, sa->tail_pcm[ch], (size_t)tail_keep * sizeof(float));
            pos += tail_keep;
        }
        for (int i = 0; i < pad_l; i++) {
            int src = tail_keep - 1 - smart_mirror_idx(tail_keep, i + 1);
            enc_buf[ch][pos++] = sa->tail_pcm[ch][src];
        }
        pos += zero_gap; // only non-zero when both tail_keep and head_keep are 0
        for (int i = 0; i < pad_r; i++) {
            int src = head_skip + smart_mirror_idx(head_keep, pad_r - i);
            enc_buf[ch][pos++] = hp[ch][src];
        }
        if (head_keep > 0) {
            memcpy(enc_buf[ch] + pos, hp[ch] + head_skip, (size_t)head_keep * sizeof(float));
            pos += head_keep;
        }
        if (post_n > 0) {
            memcpy(enc_buf[ch] + pos, hp[ch] + head_n, (size_t)post_n * sizeof(float));
        }
    }
    for (int ch = 0; ch < SMART_MAX_CH; ch++) {
        free(hp[ch]);
    }
    if (rc >= 0 && sa->has_pending) {
        int tail_ext = tail_keep + pad_l;
        int head_ext = pad_r + head_keep;
        int want_out = sa->ramp_samples + pad_l;
        int want_in = sa->ramp_samples + pad_r;
        int r_out = want_out < tail_ext ? want_out : tail_ext;
        int r_in = want_in < head_ext ? want_in : head_ext;
        if (r_out > 0) {
            smart_apply_ramp(enc_buf, sa->channels, pre_n + tail_ext - r_out, r_out, 0);
        }
        if (r_in > 0) {
            smart_apply_ramp(enc_buf, sa->channels, pre_n + tail_ext + zero_gap, r_in, 1);
        }
    }
    if (rc >= 0 && k_frames > 0) {
        int include_priming = !sa->emitted_any;
        rc = smart_encode_emit(j, enc_buf, total_frames, pre_frames, (int)k_frames, include_priming, sa->out_cursor_s,
                               sa->bridge_win_shape, pre_frames > 0, 1);
    }
    for (int ch = 0; ch < SMART_MAX_CH; ch++) {
        free(enc_buf[ch]);
    }

    // Clear pending tail & head_pkts now that the bridge is emitted.
    sa->has_pending = 0;
    sa->pending_left_shape = -1;
    sa->bridge_win_shape = -1;
    sa->n_pre_pcm = 0;
    sa->n_tail_pcm = 0;
    sa->tail_gap_zeros = 0;
    smart_free_pkts(&sa->head_pkts, &sa->n_head_pkts, &sa->cap_head_pkts);
    smart_clear_fixed(sa->pre_pkts, &sa->n_pre_pkts);

    // Directly emit the buffered post_pkts[0..3] (they become the new rolling pre_pkts!).
    for (int i = 0; i < sa->n_post_pkts && rc >= 0; i++) {
        AVPacket *pp = sa->post_pkts[i];
        int64_t p_s = pp->pts;
        rc = smart_emit_raw_copied(j, pp, p_s + SMART_FRAME_SIZE);
    }
    smart_clear_fixed(sa->post_pkts, &sa->n_post_pkts);
    sa->need_head_splice = 0;
    return rc;
}

// Closes the left side of a cut or mid-run audio discontinuity: picks the latest long-right-half packet P_A
// in `tail_cand[]` ending at or before `seam_end_s`, emits `tail_cand[0..cut_idx]` verbatim, decodes
// `pre_pcm + tail_pcm` up to `seam_end_s`, and (when `gap_zeros > 0`) fades out the left tail and appends
// `gap_zeros` silence samples so a mid-run gap preserves exact A/V timing with zero mirrored audio.
static int smart_close_left_tail(job_t *j, int64_t seam_end_s, int64_t gap_zeros) {
    smart_audio_t *sa = &j->copy.smart;
    int rc = 0;
    int cut_idx = -1;
    int left_shape = -1;
    int fallback_idx = -1;
    int fallback_shape = -1;
    for (int i = sa->n_tail_cand - 1; i >= 0; i--) {
        if (sa->tail_cand_end_s[i] > seam_end_s) {
            continue;
        }
        int seq = 0, shp = 0;
        if (smart_parse_aac_window(sa->tail_cand[i]->data, sa->tail_cand[i]->size, &seq, &shp) &&
            smart_right_long(seq)) {
            if (seq == 0) {
                cut_idx = i;
                left_shape = shp;
                break;
            }
            if (fallback_idx < 0) {
                fallback_idx = i;
                fallback_shape = shp;
            }
        }
    }
    if (cut_idx < 0 && fallback_idx >= 0) {
        cut_idx = fallback_idx;
        left_shape = fallback_shape;
    }
    if (sa->n_pre_pkts == 0 && cut_idx == 0) {
        cut_idx = -1;
        left_shape = -1;
    }
    if (cut_idx >= 0) {
        for (int i = 0; i <= cut_idx && rc >= 0; i++) {
            rc = smart_emit_raw_copied(j, sa->tail_cand[i], sa->tail_cand_end_s[i]);
        }
        if (rc < 0) {
            smart_clear_fixed(sa->tail_cand, &sa->n_tail_cand);
            return rc;
        }
    } else if (sa->run_copied_any) {
        // None of tail_cand[] had a long right half; check the last already-emitted packet in pre_pkts.
        int seq = 0, shp = 0;
        if (sa->n_pre_pkts <= 0 ||
            !smart_parse_aac_window(sa->pre_pkts[sa->n_pre_pkts - 1]->data, sa->pre_pkts[sa->n_pre_pkts - 1]->size, &seq, &shp) ||
            !smart_right_long(seq)) {
            smart_clear_fixed(sa->tail_cand, &sa->n_tail_cand);
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: no long-window packet before cut boundary");
        }
        left_shape = shp;
    }

    // Remaining un-emitted tail_cand[cut_idx + 1 .. n_tail_cand - 1] become the front of tail_pkts.
    int extra_tail = sa->n_tail_cand - (cut_idx + 1);
    int n_all = sa->n_pre_pkts + extra_tail + sa->n_tail_pkts;
    AVPacket **all = n_all > 0 ? malloc((size_t)n_all * sizeof(*all)) : NULL;
    if (n_all > 0 && all == NULL) {
        smart_clear_fixed(sa->tail_cand, &sa->n_tail_cand);
        return AVERROR(ENOMEM);
    }
    int k = 0;
    for (int i = 0; i < sa->n_pre_pkts; i++) {
        all[k++] = sa->pre_pkts[i];
    }
    for (int i = cut_idx + 1; i < sa->n_tail_cand; i++) {
        all[k++] = sa->tail_cand[i];
    }
    for (int i = 0; i < sa->n_tail_pkts; i++) {
        all[k++] = sa->tail_pkts[i];
    }

    int pre_frames = sa->run_copied_any && sa->n_pre_pkts > 1 ? sa->n_pre_pkts - 1 : 0;
    int64_t pre_from_s = pre_frames > 0
                             ? sa->pre_pkts[1]->pts
                             : (sa->run_copied_any ? sa->last_copied_end_s : sa->splice_in_start_s);
    int64_t pre_end_s = pre_from_s + (int64_t)pre_frames * SMART_FRAME_SIZE;
    int64_t want_to_s = seam_end_s > pre_end_s ? seam_end_s : pre_end_s;
    float *decoded[SMART_MAX_CH] = {NULL, NULL};
    if (want_to_s > pre_from_s) {
        rc = smart_decode_range(j, all, n_all, pre_from_s, want_to_s, decoded);
    }
    free(all);
    smart_clear_fixed(sa->pre_pkts, &sa->n_pre_pkts);
    smart_clear_fixed(sa->tail_cand, &sa->n_tail_cand);
    smart_free_pkts(&sa->tail_pkts, &sa->n_tail_pkts, &sa->cap_tail_pkts);
    if (rc < 0) {
        return rc;
    }
    int pre_n = pre_frames * SMART_FRAME_SIZE;
    int tail_n = (int)(want_to_s - pre_end_s);
    int total_tail = tail_n + (gap_zeros > 0 ? (int)gap_zeros : 0);
    for (int ch = 0; ch < sa->channels; ch++) {
        free(sa->pre_pcm[ch]);
        sa->pre_pcm[ch] = NULL;
        if (pre_n > 0) {
            sa->pre_pcm[ch] = malloc((size_t)pre_n * sizeof(float));
            if (sa->pre_pcm[ch] == NULL) {
                rc = AVERROR(ENOMEM);
                break;
            }
            memcpy(sa->pre_pcm[ch], decoded[ch], (size_t)pre_n * sizeof(float));
        }
    }
    sa->n_pre_pcm = rc >= 0 ? pre_n : 0;
    if (rc >= 0 && total_tail > 0) {
        rc = smart_pcm_ensure(sa->tail_pcm, &sa->cap_tail_pcm, sa->channels, total_tail);
        if (rc >= 0) {
            for (int ch = 0; ch < sa->channels; ch++) {
                if (tail_n > 0) {
                    memcpy(sa->tail_pcm[ch], decoded[ch] + pre_n, (size_t)tail_n * sizeof(float));
                }
                if (gap_zeros > 0) {
                    memset(sa->tail_pcm[ch] + tail_n, 0, (size_t)gap_zeros * sizeof(float));
                }
            }
            if (gap_zeros > 0 && tail_n > 0) {
                int r_out = sa->ramp_samples < tail_n ? sa->ramp_samples : tail_n;
                smart_apply_ramp(sa->tail_pcm, sa->channels, tail_n - r_out, r_out, 0);
            }
            sa->n_tail_pcm = total_tail;
            sa->tail_gap_zeros = gap_zeros > 0 ? (int)gap_zeros : 0;
        }
    } else {
        sa->n_tail_pcm = 0;
        sa->tail_gap_zeros = 0;
    }
    for (int ch = 0; ch < SMART_MAX_CH; ch++) {
        free(decoded[ch]);
    }
    if (rc < 0) {
        return rc;
    }
    sa->pending_left_shape = pre_n > 0 ? left_shape : -1;
    sa->has_pending = 1;
    return 0;
}

// Finishes the current run's audio tail; if `is_final`, flushes the final audio packets immediately.
static int smart_finish_run(job_t *j, int is_final) {
    smart_audio_t *sa = &j->copy.smart;
    if (!sa->enabled) {
        return 0;
    }
    if (!sa->have_in_s || !smart_tail_gap_ok(sa->run_in_end_s, sa->next_in_s, sa->sample_rate, is_final)) {
        return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: stream ended before cut end");
    }
    int rc = 0;

    if (sa->need_head_splice) {
        // Ultra-short run (or discontinuity right before EOF) that ended before accumulating SMART_POST_FRAMES packets:
        // decode exact [splice_in_start_s, E_k) and append into pending tail_pcm (with ramps on seam).
        int n_all = sa->n_head_pkts + sa->n_post_pkts;
        AVPacket **all = n_all > 0 ? malloc((size_t)n_all * sizeof(*all)) : NULL;
        if (n_all > 0 && all == NULL) {
            return AVERROR(ENOMEM);
        }
        for (int i = 0; i < sa->n_head_pkts; i++) {
            all[i] = sa->head_pkts[i];
        }
        for (int i = 0; i < sa->n_post_pkts; i++) {
            all[sa->n_head_pkts + i] = sa->post_pkts[i];
        }
        int64_t end_s = sa->copy_to_eof && sa->next_in_s > sa->run_in_end_s ? sa->next_in_s : sa->run_in_end_s;
        int64_t run_len = end_s - sa->splice_in_start_s;
        float *seg[SMART_MAX_CH] = {NULL, NULL};
        if (run_len > 0) {
            rc = smart_decode_range(j, all, n_all, sa->splice_in_start_s, end_s, seg);
        }
        free(all);
        smart_free_pkts(&sa->head_pkts, &sa->n_head_pkts, &sa->cap_head_pkts);
        smart_clear_fixed(sa->post_pkts, &sa->n_post_pkts);
        sa->need_head_splice = 0;
        if (rc < 0) {
            return rc;
        }
        if (run_len > 0) {
            if (sa->has_pending && sa->n_tail_pcm > 0) {
                int r_out = sa->ramp_samples < sa->n_tail_pcm ? sa->ramp_samples : sa->n_tail_pcm;
                smart_apply_ramp(sa->tail_pcm, sa->channels, sa->n_tail_pcm - r_out, r_out, 0);
                int r_in = sa->ramp_samples < (int)run_len ? sa->ramp_samples : (int)run_len;
                smart_apply_ramp(seg, sa->channels, 0, r_in, 1);
            }
            rc = smart_pcm_ensure(sa->tail_pcm, &sa->cap_tail_pcm, sa->channels, sa->n_tail_pcm + (int)run_len);
            if (rc >= 0) {
                for (int ch = 0; ch < sa->channels; ch++) {
                    memcpy(sa->tail_pcm[ch] + sa->n_tail_pcm, seg[ch], (size_t)run_len * sizeof(float));
                }
                sa->n_tail_pcm += (int)run_len;
                sa->tail_gap_zeros = 0;
                sa->has_pending = 1;
            }
        }
        for (int ch = 0; ch < SMART_MAX_CH; ch++) {
            free(seg[ch]);
        }
        if (rc < 0) {
            return rc;
        }
    } else if (is_final && sa->copy_to_eof && !sa->tail_active) {
        // Final run reaches source audio EOF: flush all remaining buffered packets verbatim with zero tail re-encode.
        for (int i = 0; i < sa->n_tail_cand && rc >= 0; i++) {
            int64_t dur = i == sa->n_tail_cand - 1 ? sa->tail_cand_dur_s[i] : SMART_FRAME_SIZE;
            rc = smart_emit_raw_copied_dur(j, sa->tail_cand[i], sa->tail_cand_end_s[i], dur);
        }
        smart_clear_fixed(sa->pre_pkts, &sa->n_pre_pkts);
        smart_clear_fixed(sa->tail_cand, &sa->n_tail_cand);
        smart_free_pkts(&sa->tail_pkts, &sa->n_tail_pkts, &sa->cap_tail_pkts);
        return rc;
    } else if (sa->run_copied_any || sa->n_tail_cand > 0 || sa->n_tail_pkts > 0) {
        // A short cut can fit wholly in the tail, without even one packet to copy.
        rc = smart_close_left_tail(j, sa->run_in_end_s, 0);
        if (rc < 0) {
            return rc;
        }
    }

    if (is_final && sa->has_pending && sa->n_tail_pcm > 0) {
        int pre_frames = sa->n_pre_pcm / SMART_FRAME_SIZE;
        int k_frames = (sa->n_tail_pcm + SMART_FRAME_SIZE - 1) / SMART_FRAME_SIZE;
        // FFmpeg uses the length of the whole edit as the duration of its last packet. If the only packet with
        // audible samples straddles zero it can then end before zero and be discarded. Put a silent one after it.
        if (sa->out_cursor_s + (int64_t)(k_frames - 1) * SMART_FRAME_SIZE < 0) {
            k_frames++;
        }
        int total_frames = pre_frames + k_frames + 1; // +1 zero post-frame so final frame's MDCT flushes cleanly
        float *enc_buf[SMART_MAX_CH] = {NULL, NULL};
        for (int ch = 0; ch < sa->channels; ch++) {
            enc_buf[ch] = calloc((size_t)total_frames * SMART_FRAME_SIZE, sizeof(float));
            if (enc_buf[ch] == NULL) {
                rc = AVERROR(ENOMEM);
                break;
            }
            if (sa->n_pre_pcm > 0) {
                memcpy(enc_buf[ch], sa->pre_pcm[ch], (size_t)sa->n_pre_pcm * sizeof(float));
            }
            memcpy(enc_buf[ch] + sa->n_pre_pcm, sa->tail_pcm[ch], (size_t)sa->n_tail_pcm * sizeof(float));
        }
        if (rc >= 0) {
            rc = smart_encode_emit(j, enc_buf, total_frames, pre_frames, k_frames, !sa->emitted_any, sa->out_cursor_s,
                                   sa->pending_left_shape, pre_frames > 0, 0);
        }
        for (int ch = 0; ch < SMART_MAX_CH; ch++) {
            free(enc_buf[ch]);
        }
        sa->has_pending = 0;
        sa->pending_left_shape = -1;
        sa->n_pre_pcm = 0;
        sa->n_tail_pcm = 0;
        sa->tail_gap_zeros = 0;
    }
    return rc;
}

static int copy_audio(job_t *j, AVPacket *p) {
    copied_t *c = &j->copy;
    const AVStream *in = j->r->fmt->streams[j->r->audio[0].index];
    if (p->size <= 0) {
        return 0;
    }
    if ((p->flags & AV_PKT_FLAG_CORRUPT) != 0 && !is_mpegts_join_corrupt(j, in, p)) {
        return AVERROR_INVALIDDATA;
    }
    int rc = check_copied(in, p);
    if (rc < 0) {
        return rc;
    }
    rc = copy_check_audio_frame(c, in->codecpar, p);
    if (rc < 0) {
        return rc;
    }
    if (!smart_valid_length_prefixed_nalus(in->codecpar, p->data, p->size)) {
        return AVERROR_INVALIDDATA;
    }
    int64_t t = rel_us(j->r, in, p->pts);
    AVRational tb = c->audio->time_base;
    if (c->mode == PION_FFMPEG_JOB_COPY_ALL) {
        if ((p->flags & AV_PKT_FLAG_DISCARD) != 0 && t >= 0) {
            return 0;
        }
        if (t < -200000) {
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: hidden priming exceeds 200 ms");
        }
        p->pts = av_rescale_q(p->pts - av_rescale_q(j->r->start_us, US, in->time_base), in->time_base, tb);
        if (is_far(p->pts)) {
            return AVERROR_INVALIDDATA;
        }
        p->dts = p->pts;
        p->duration = av_rescale_q(p->duration, in->time_base, tb);
        return put_copied(j, c->audio, p, &c->audio_dts);
    }

    // COPY_PARTS with AAC-LC Audio Smart-Cut.
    smart_audio_t *sa = &c->smart;
    if (c->audio_find_last) {
        if (p->pts <= c->audio_last_pts) {
            c->audio_find_last = p->pts != c->audio_last_pts;
            return 0;
        }
        c->audio_find_last = 0;
    }
    c->audio_last_pts = p->pts;
    c->audio_started = 1;

    AVRational sr_tb = {1, sa->sample_rate};
    int64_t start_s = av_rescale_q(j->r->start_us, US, sr_tb);
    int64_t raw_s = av_rescale_q(p->pts, in->time_base, sr_tb) - start_s;
    int64_t raw_dur_s = p->duration > 0 ? av_rescale_q(p->duration, in->time_base, sr_tb) : SMART_FRAME_SIZE;
    if (raw_dur_s <= 0 || raw_dur_s > SMART_FRAME_SIZE) {
        raw_dur_s = SMART_FRAME_SIZE;
    }
    // Absorb coarse container tick quantization (e.g. Matroska 1 ms = 48 samples @ 48 kHz) across contiguous
    // 1024-sample AAC-LC packets. Genuine mid-run gaps/overlaps are bridged as a local seam so both sides
    // still copy verbatim with zero cumulative A/V drift.
    int64_t tick_tol = smart_tick_tol(sa->sample_rate, in->time_base);
    int first_in_run = !sa->have_in_s;
    int64_t p_s = first_in_run ? raw_s : sa->next_in_s;
    if (!first_in_run && llabs(raw_s - sa->next_in_s) > tick_tol) {
        int64_t gap_s = raw_s - sa->next_in_s;
        // However long, a hole that ends before the cut says nothing of what is kept.
        int before_cut = sa->need_head_splice && sa->n_post_pkts == 0 && raw_s <= sa->splice_in_start_s &&
                         !sa->run_copied_any && sa->splice_in_start_s == sa->run_in_start_s;
        if (!before_cut && !smart_gap_ok(gap_s, sa->sample_rate)) {
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: mid-run timestamp jump too large for splice");
        }
        if (sa->tail_active) {
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: timestamp discontinuity in tail splice");
        }
        if (!sa->need_head_splice) {
            if (sa->run_copied_any || sa->n_tail_cand > 0) {
                int64_t seam_end_s = gap_s < 0 ? raw_s : sa->next_in_s;
                if (sa->run_copied_any && seam_end_s < sa->last_copied_end_s) {
                    return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: backward timestamp jump past emitted packet");
                }
                rc = smart_close_left_tail(j, seam_end_s, gap_s > 0 ? gap_s : 0);
                if (rc < 0) {
                    return rc;
                }
                sa->need_head_splice = 1;
                sa->splice_in_start_s = raw_s;
                sa->splice_out_start_s = sa->run_out_start_s + (raw_s - sa->run_in_start_s);
                sa->head_slide_count = 0;
                sa->prev_pkt_valid = 0;
                sa->bridge_win_shape = -1;
            }
            p_s = raw_s;
        } else if (sa->n_post_pkts == 0 && raw_s <= sa->splice_in_start_s) {
            smart_free_pkts(&sa->head_pkts, &sa->n_head_pkts, &sa->cap_head_pkts);
            sa->prev_pkt_valid = 0;
            p_s = raw_s;
        } else if (sa->n_post_pkts == 0 && raw_s > sa->splice_in_start_s && raw_s < sa->run_in_end_s) {
            int64_t seg_end_s = gap_s < 0 ? raw_s : sa->next_in_s;
            int64_t seg_len = seg_end_s > sa->splice_in_start_s ? seg_end_s - sa->splice_in_start_s : 0;
            float *seg[SMART_MAX_CH] = {NULL, NULL};
            if (seg_len > 0) {
                rc = smart_decode_range(j, sa->head_pkts, sa->n_head_pkts, sa->splice_in_start_s, seg_end_s, seg);
                if (rc < 0) {
                    return rc;
                }
            }
            smart_free_pkts(&sa->head_pkts, &sa->n_head_pkts, &sa->cap_head_pkts);
            int add_zeros = gap_s > 0 ? (int)gap_s : 0;
            int add_n = (int)seg_len + add_zeros;
            if (add_n > 0) {
                if (sa->has_pending && sa->n_tail_pcm > 0 && seg_len > 0) {
                    int r_out = sa->ramp_samples < sa->n_tail_pcm ? sa->ramp_samples : sa->n_tail_pcm;
                    smart_apply_ramp(sa->tail_pcm, sa->channels, sa->n_tail_pcm - r_out, r_out, 0);
                    int r_in = sa->ramp_samples < (int)seg_len ? sa->ramp_samples : (int)seg_len;
                    smart_apply_ramp(seg, sa->channels, 0, r_in, 1);
                }
                if (add_zeros > 0 && seg_len > 0) {
                    int r_out = sa->ramp_samples < (int)seg_len ? sa->ramp_samples : (int)seg_len;
                    smart_apply_ramp(seg, sa->channels, (int)seg_len - r_out, r_out, 0);
                }
                rc = smart_pcm_ensure(sa->tail_pcm, &sa->cap_tail_pcm, sa->channels, sa->n_tail_pcm + add_n);
                if (rc >= 0) {
                    for (int ch = 0; ch < sa->channels; ch++) {
                        if (seg_len > 0) {
                            memcpy(sa->tail_pcm[ch] + sa->n_tail_pcm, seg[ch], (size_t)seg_len * sizeof(float));
                        }
                        if (add_zeros > 0) {
                            memset(sa->tail_pcm[ch] + sa->n_tail_pcm + seg_len, 0, (size_t)add_zeros * sizeof(float));
                        }
                    }
                    sa->n_tail_pcm += add_n;
                    sa->tail_gap_zeros = add_zeros;
                    sa->has_pending = 1;
                }
            }
            for (int ch = 0; ch < SMART_MAX_CH; ch++) {
                free(seg[ch]);
            }
            if (rc < 0) {
                return rc;
            }
            sa->splice_in_start_s = raw_s;
            sa->splice_out_start_s = sa->run_out_start_s + (raw_s - sa->run_in_start_s);
            sa->head_slide_count = 0;
            sa->prev_pkt_valid = 0;
            p_s = raw_s;
        } else {
            return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: timestamp discontinuity inside post-splice packets");
        }
    }
    if (first_in_run && !smart_first_pkt_ok(p_s, sa->run_in_start_s, sa->need_head_splice, tick_tol)) {
        return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: first packet starts too late for splice");
    }
    sa->have_in_s = 1;
    sa->next_in_s = p_s + SMART_FRAME_SIZE;
    int64_t p_e = p_s + SMART_FRAME_SIZE;
    // Stop copying at least 2048 + ramp + 512 samples before E_k so P_A's right MDCT half and B_0's
    // psychoacoustic lookahead stay untouched by the 5 ms fade-out or alignment trim (0 when copying to EOF).
    int64_t stop_margin = smart_stop_margin(sa->sample_rate, sa->copy_to_eof);

    if (sa->need_head_splice) {
        if (!sa->copy_to_eof && p_s >= sa->run_in_end_s) {
            j->audio_over = 1;
            return 0;
        }
        int cur_seq = 0, cur_shp = 0;
        int cur_valid = smart_parse_aac_window(p->data, p->size, &cur_seq, &cur_shp);
        if (p_e <= sa->splice_in_start_s) {
            // Keep at most 2 packets immediately before splice_in_start_s for AAC decoder MDCT priming.
            if (sa->n_head_pkts >= 2) {
                av_packet_free(&sa->head_pkts[0]);
                memmove(&sa->head_pkts[0], &sa->head_pkts[1], (size_t)(sa->n_head_pkts - 1) * sizeof(*sa->head_pkts));
                sa->n_head_pkts--;
            }
            sa->prev_pkt_valid = cur_valid;
            sa->prev_pkt_seq = cur_seq;
            sa->prev_pkt_shape = cur_shp;
            return smart_pkt_push(&sa->head_pkts, &sa->n_head_pkts, &sa->cap_head_pkts, p, p_s);
        }
        // Require at least (ramp + 2048 + 512) samples after splice_in_start_s before P_B so fade-in & alignment trim
        // stay well before B_{k-1}'s psychoacoustic lookahead and right MDCT half.
        int64_t head_min = sa->splice_in_start_s + 2 * SMART_FRAME_SIZE + SMART_FRAME_SIZE / 2 +
                           (sa->has_pending ? sa->ramp_samples : 0);
        if (sa->n_post_pkts == 0) {
            int64_t post_end = p_s + (int64_t)SMART_POST_FRAMES * SMART_FRAME_SIZE;
            if (p_s < head_min || post_end > sa->run_in_end_s - stop_margin) {
                sa->prev_pkt_valid = cur_valid;
                sa->prev_pkt_seq = cur_seq;
                sa->prev_pkt_shape = cur_shp;
                return smart_pkt_push(&sa->head_pkts, &sa->n_head_pkts, &sa->cap_head_pkts, p, p_s);
            }
            // Right seam match: P_{B-1} must end with a long right half of the same window_shape as P_A,
            // and P_B must start with a long left half (preferring ONLY_LONG for the first 6 packets).
            int cur_ok = cur_valid && (sa->head_slide_count < 6 ? cur_seq == 0 : smart_left_long(cur_seq));
            int seam_ok = sa->prev_pkt_valid && smart_right_long(sa->prev_pkt_seq) && cur_ok &&
                          (sa->pending_left_shape < 0 || sa->prev_pkt_shape == sa->pending_left_shape);
            if (!seam_ok) {
                sa->head_slide_count++;
                if (sa->head_slide_count > SMART_MAX_HEAD_SLIDE) {
                    return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: head splice window search exceeded limit");
                }
                sa->prev_pkt_valid = cur_valid;
                sa->prev_pkt_seq = cur_seq;
                sa->prev_pkt_shape = cur_shp;
                return smart_pkt_push(&sa->head_pkts, &sa->n_head_pkts, &sa->cap_head_pkts, p, p_s);
            }
            sa->bridge_win_shape = sa->prev_pkt_shape;
            sa->post_start_s = p_s;
        }
        sa->prev_pkt_valid = cur_valid;
        sa->prev_pkt_seq = cur_seq;
        sa->prev_pkt_shape = cur_shp;
        AVPacket *cp = av_packet_alloc();
        if (cp == NULL) {
            return AVERROR(ENOMEM);
        }
        rc = av_packet_ref(cp, p);
        if (rc < 0) {
            av_packet_free(&cp);
            return rc;
        }
        cp->pts = p_s;
        cp->dts = p_s;
        cp->duration = SMART_FRAME_SIZE;
        sa->post_pkts[sa->n_post_pkts++] = cp;
        if (sa->n_post_pkts == SMART_POST_FRAMES) {
            return smart_emit_bridge(j);
        }
        return 0;
    }

    if (!sa->tail_active) {
        if (sa->n_tail_cand == 0 && j->part == 0 && sa->run_in_start_s == 0 && p_s < 0 &&
            (p_e <= 0 || sa->copy_to_eof || p_e <= sa->run_in_end_s - stop_margin)) {
            if (t < -200000) {
                return web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: priming packet precedes start by more than 200 ms");
            }
            // Copy initial priming packet(s) verbatim (e.g. FFmpeg 1024-sample or CoreAudio 2112-sample priming).
            rc = smart_pre_push(sa, p, p_s);
            if (rc < 0) {
                return rc;
            }
            p->pts = av_rescale_q(p_s, sr_tb, tb);
            p->dts = p->pts;
            p->duration = av_rescale_q(SMART_FRAME_SIZE, sr_tb, tb);
            rc = put_copied(j, c->audio, p, &c->audio_dts);
            if (rc >= 0) {
                sa->out_cursor_s = p_e;
                sa->last_copied_end_s = p_e;
                sa->run_copied_any = 1;
                sa->emitted_any = 1;
            }
            return rc;
        }
        if (sa->copy_to_eof || p_e <= sa->run_in_end_s - stop_margin) {
            // Buffer the last SMART_MAX_SLIDE packets in tail_cand[] so run-end (or a mid-run discontinuity)
            // can pick a long-right-half P_A; when copy_to_eof is set, remaining packets flush verbatim at EOF.
            if (sa->n_tail_cand == SMART_MAX_SLIDE) {
                rc = smart_emit_raw_copied(j, sa->tail_cand[0], sa->tail_cand_end_s[0]);
                av_packet_free(&sa->tail_cand[0]);
                memmove(&sa->tail_cand[0], &sa->tail_cand[1], (SMART_MAX_SLIDE - 1) * sizeof(*sa->tail_cand));
                memmove(&sa->tail_cand_end_s[0], &sa->tail_cand_end_s[1], (SMART_MAX_SLIDE - 1) * sizeof(*sa->tail_cand_end_s));
                memmove(&sa->tail_cand_dur_s[0], &sa->tail_cand_dur_s[1], (SMART_MAX_SLIDE - 1) * sizeof(*sa->tail_cand_dur_s));
                sa->n_tail_cand--;
                if (rc < 0) {
                    return rc;
                }
            }
            AVPacket *cp = av_packet_alloc();
            if (cp == NULL) {
                return AVERROR(ENOMEM);
            }
            rc = av_packet_ref(cp, p);
            if (rc < 0) {
                av_packet_free(&cp);
                return rc;
            }
            cp->pts = p_s;
            cp->dts = p_s;
            cp->duration = SMART_FRAME_SIZE;
            sa->tail_cand[sa->n_tail_cand] = cp;
            sa->tail_cand_end_s[sa->n_tail_cand] = p_e;
            sa->tail_cand_dur_s[sa->n_tail_cand] = raw_dur_s;
            sa->n_tail_cand++;
            return 0;
        }
        sa->tail_active = 1;
    }

    if (p_s >= sa->run_in_end_s) {
        j->audio_over = 1;
        return 0;
    }
    return smart_pkt_push(&sa->tail_pkts, &sa->n_tail_pkts, &sa->cap_tail_pkts, p, p_s);
}

static void apply_copy_window(job_t *j, int64_t copy_start_us, int64_t copy_end_us) {
    copied_t *c = &j->copy;
    free(c->win_starts);
    free(c->win_ends);
    c->win_starts = NULL;
    c->win_ends = NULL;
    c->n_wins = 0;
    c->win_idx = 0;
    c->copy_start_us = copy_start_us;
    c->copy_end_us = copy_end_us;
    c->video_has_copy = copy_end_us > copy_start_us;
    c->has_head_bridge = c->video_has_copy && copy_start_us > c->run_start_us;
}

static void apply_copy_windows_owned(job_t *j, int64_t *starts, int64_t *ends, int count) {
    copied_t *c = &j->copy;
    if (count <= 0) {
        free(starts);
        free(ends);
        apply_copy_window(j, c->run_end_us, c->run_end_us);
        return;
    }
    if (count == 1) {
        int64_t s = starts[0], e = ends[0];
        free(starts);
        free(ends);
        apply_copy_window(j, s, e);
        return;
    }
    free(c->win_starts);
    free(c->win_ends);
    c->win_starts = starts;
    c->win_ends = ends;
    c->n_wins = count;
    c->win_idx = 0;
    c->copy_start_us = starts[0];
    c->copy_end_us = ends[0];
    c->video_has_copy = ends[0] > starts[0];
    c->has_head_bridge = c->video_has_copy && starts[0] > c->run_start_us;
}

// Whether nothing (more) of the pictures is copied in this part.
static int copied_all(const job_t *j) {
    const copied_t *c = &j->copy;
    return !c->video_has_copy || c->tail_patch_signaled || j->end_us <= c->copy_start_us ||
           (c->win_idx + 1 >= c->n_wins && j->start_us >= c->copy_end_us);
}

// The next part of a copy: goes on with a run or begins one.
static void enter_copy(job_t *j) {
    copied_t *c = &j->copy;
    c->find_last = goes_on(j, j->part) && c->started && !(c->smart_video && copied_all(j));
    c->audio_find_last = goes_on(j, j->part) && c->audio_started;
    if (goes_on(j, j->part)) {
        j->begun = 1;
        return;
    }
    c->started = 0;
    c->earlier = 0;
    c->passed = 0;
    c->last_end_us = 0;
    c->run_copied_seen = 0;
    c->run_copied_written = 0;
    c->run_has_hidden = 0;
    c->run_first_pos = -1;
    c->run_first_dts = AV_NOPTS_VALUE;
    c->run_end_pos = -1;
    c->run_end_dts = AV_NOPTS_VALUE;
    c->run_end_seen_us = AV_NOPTS_VALUE;
    c->audio_started = 0;
    c->run_start_us = j->start_us;
    c->run_from_us = j->offset_us;
    c->run_end_us = j->end_us;
    int end_part = j->part;
    for (int i = j->part + 1; goes_on(j, i); i++) {
        c->run_end_us = j->parts[(size_t)i * PION_FFMPEG_PART_CELLS + 1];
        end_part = i;
    }
    c->has_next_run = end_part + 1 < j->n_parts;
    c->has_held_pkt = 0;
    c->tail_patch_signaled = 0;
    if (c->held_pkt != NULL) {
        av_packet_unref(c->held_pkt);
    }
    if (c->smart_video) {
        if (c->pending_window) {
            c->pending_window = 0;
            if (c->pending_n_wins > 0) {
                int64_t *ws = c->pending_win_starts;
                int64_t *we = c->pending_win_ends;
                int nw = c->pending_n_wins;
                c->pending_win_starts = NULL;
                c->pending_win_ends = NULL;
                c->pending_n_wins = 0;
                apply_copy_windows_owned(j, ws, we, nw);
            } else {
                apply_copy_window(j, c->pending_copy_start_us, c->pending_copy_end_us);
            }
        } else {
            apply_copy_window(j, c->run_start_us, c->run_end_us);
        }
    }
    if (c->smart.enabled) {
        smart_audio_t *sa = &c->smart;
        AVRational sr_tb = {1, sa->sample_rate};
        sa->run_in_start_s = av_rescale_q(j->start_us, US, sr_tb);
        sa->run_in_end_s = av_rescale_q(c->run_end_us, US, sr_tb);
        sa->run_out_start_s = av_rescale_q(c->run_from_us, US, sr_tb);
        sa->splice_in_start_s = sa->run_in_start_s;
        sa->splice_out_start_s = sa->run_out_start_s;
        sa->copy_to_eof = smart_is_copy_to_eof(j->r, j->r->audio[0].index, sa->sample_rate, sa->run_in_end_s,
                                               !c->has_next_run,
                                               (j->inputs[j->input] & PION_FFMPEG_INPUT_CUT_SHORT) != 0);
        sa->have_in_s = 0;
        sa->next_in_s = 0;
        sa->need_head_splice = sa->has_pending || sa->run_in_start_s > 0;
        sa->head_slide_count = 0;
        sa->prev_pkt_valid = 0;
        sa->bridge_win_shape = -1;
        sa->tail_active = 0;
        sa->run_copied_any = 0;
        smart_clear_fixed(sa->pre_pkts, &sa->n_pre_pkts);
        smart_clear_fixed(sa->tail_cand, &sa->n_tail_cand);
        smart_clear_fixed(sa->post_pkts, &sa->n_post_pkts);
        smart_free_pkts(&sa->head_pkts, &sa->n_head_pkts, &sa->cap_head_pkts);
        smart_free_pkts(&sa->tail_pkts, &sa->n_tail_pkts, &sa->cap_tail_pkts);
    }
}

static int end_copy(job_t *j) {
    if (goes_on(j, j->part + 1)) {
        return 0;
    }
    copied_t *c = &j->copy;
    if (c->smart_video && c->win_idx + 1 < c->n_wins) {
        return AVERROR_INVALIDDATA; // truncated input ended before remaining planned copy windows
    }
    if ((!c->smart_video || c->video_has_copy) && (c->find_last || !c->started)) {
        return PION_FFMPEG_E_NO_TIMES;
    }
    if ((!c->smart_video || c->video_has_copy) && !c->passed && j->video_index >= 0 && lacks_pictures(j, c->smart_video ? c->copy_end_us : c->run_end_us)) {
        return AVERROR_INVALIDDATA; // truncated input ended before the requested cut end
    }
    int rc = put_undated_copies(j, AV_NOPTS_VALUE);
    if (rc >= 0 && (c->n_undated != 0 || c->run_copied_written != c->run_copied_seen)) {
        rc = AVERROR_INVALIDDATA;
    }
    if (rc >= 0) {
        rc = check_copy_window_count(j);
    }
    if (rc >= 0 && c->smart.enabled) {
        rc = smart_finish_run(j, j->part + 1 >= j->n_parts);
    }
    return rc;
}

// An MP4 can play several ranges of one track. The packets between them must be decoded
// without showing them, even if their timestamps fall inside a later range.
static int several_ranges(const reader_t *r, AVStream *st) {
    if (!is_container(r, "mov")) {
        return 0;
    }
    const MOVStreamContext *sc = st->priv_data;
    if (!sc || sc->elst_count < 2 || !sc->index_ranges || !sc->index_ranges[0].end) {
        return 0;
    }
    if (sc->index_ranges[1].end) {
        return 1;
    }
    // mov_fix_index sets start_time to the length of the leading empty
    // edits. With just one range left, a hidden reference before visible
    // B pictures in decoding order need not be a gap in presentation.
    if (sc->elst_count == 2 && st->start_time > 0) {
        return 0;
    }
    // The demuxer joins adjacent index ranges, even if a picture between
    // them is needed for decoding only.
    int visible = 0, gap = 0;
    int n = avformat_index_get_entries_count(st);
    for (int i = 0; i < n; i++) {
        if (avformat_index_get_entry(st, i)->flags & AVINDEX_DISCARD_FRAME) {
            gap = visible;
        } else if (gap) {
            return 1;
        } else {
            visible = 1;
        }
    }
    return 0;
}

// A new key picture can lie earlier in the file than the preceding
// picture, even within one edit. Keep the references of an open group
// only if the two packets are neighbours in the same range of samples.
static int same_video_range(const reader_t *r, const AVPacket *p, const ahead_t *ahead) {
    if (r->video_pkt_kd || p->dts == AV_NOPTS_VALUE || p->dts <= r->video_pkt_dts) {
        return 0;
    }
    AVStream *st = r->fmt->streams[p->stream_index];
    const MOVStreamContext *sc = st->priv_data;
    if (!sc->current_index_range) {
        return 0;
    }
    // The demuxer counts pictures when read. Some still wait for the
    // decoder after a seek or when playback reads ahead for the sound.
    int sample = sc->current_sample;
    if (ahead && ahead->of[AHEAD_PICTURES]) {
        sample -= (int)av_fifo_can_read(ahead->of[AHEAD_PICTURES]);
    }
    for (int i = r->seen_next; i < r->seen.n; i++) {
        sample -= r->seen.at[i]->stream_index == p->stream_index;
    }
    if (sample < 2) {
        return 0;
    }
    const AVIndexEntry *prev = avformat_index_get_entry(st, sample - 2);
    const AVIndexEntry *cur = avformat_index_get_entry(st, sample - 1);
    if (!cur || !prev || cur->pos != p->pos || cur->timestamp != p->dts ||
        prev->pos != r->video_pkt_pos || prev->timestamp != r->video_pkt_dts) {
        return 0;
    }
    // current_index points to the next sample, possibly in the next range.
    const MOVIndexRange *span = sc->current_index_range;
    int64_t offset = (int64_t)sc->current_index - span->start - (sc->current_sample - sample);
    while (offset <= 0 && span > sc->index_ranges) {
        span--;
        offset += span->end - span->start;
    }
    return offset >= 2;
}

// Scans Annex-B SEI NAL units (H.264 NAL 6, HEVC prefix SEI NAL 39) preceding the first VCL slice for
// payload 147 (alternative_transfer_characteristics, e.g. broadcast HLG `atc-sei=18`).
// Returns a valid AVColorTransferCharacteristic (> 0), 0 when absent, or -1 if an SEI NALU is too large.
static int web_scan_atc_sei(enum AVCodecID codec, const uint8_t *data, int len, int *saw_vcl) {
    if (saw_vcl != NULL) {
        *saw_vcl = 0;
    }
    if (data == NULL || len < 4) {
        return 0;
    }
    uint8_t stack_rbsp[4096];
    int sc_len = 0;
    int p = smart_h264_find_start_code(data, len, 0, &sc_len);
    while (p >= 0) {
        const int nalu_start = p + sc_len;
        int next_sc = 0;
        const int next = smart_h264_find_start_code(data, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && data[nalu_end - 1] == 0) {
            nalu_end--;
        }
        const int n = nalu_end - nalu_start;
        if (n >= 1) {
            const int h264_t = data[nalu_start] & 0x1f;
            const int hevc_t = (data[nalu_start] >> 1) & 0x3f;
            if ((codec == AV_CODEC_ID_H264 && h264_t >= 1 && h264_t <= 5) ||
                (codec == AV_CODEC_ID_HEVC && hevc_t <= 31)) {
                if (saw_vcl != NULL) {
                    *saw_vcl = 1;
                }
                break;
            }
        }
        const int is_sei = (codec == AV_CODEC_ID_H264 && n >= 4 && (data[nalu_start] & 0x1f) == 6) ||
                           (codec == AV_CODEC_ID_HEVC && n >= 5 && ((data[nalu_start] >> 1) & 0x3f) == 39);
        if (is_sei) {
            if (n > 65536) {
                return -1;
            }
            uint8_t *rbsp = n <= (int)sizeof(stack_rbsp) ? stack_rbsp : malloc((size_t)n);
            if (rbsp == NULL) {
                return -1;
            }
            const int rlen = codec == AV_CODEC_ID_H264
                                 ? h264_ebsp_to_rbsp(data + nalu_start, n, rbsp, n)
                                 : hevc_ebsp_to_rbsp(data + nalu_start, n, rbsp, n);
            int trc = 0;
            for (int off = 0; off < rlen;) {
                if (rbsp[off] == 0x80) {
                    int trail = off + 1;
                    while (trail < rlen && rbsp[trail] == 0) {
                        trail++;
                    }
                    if (trail == rlen) {
                        break; // RBSP trailing bits, not SEI payload type 128
                    }
                }
                int ptype = 0, psize = 0;
                while (off < rlen && rbsp[off] == 0xff) {
                    ptype += 255;
                    off++;
                }
                if (off >= rlen) {
                    break;
                }
                ptype += rbsp[off++];
                while (off < rlen && rbsp[off] == 0xff) {
                    psize += 255;
                    off++;
                }
                if (off >= rlen) {
                    break;
                }
                psize += rbsp[off++];
                if (psize < 0 || off + psize > rlen) {
                    break;
                }
                if (ptype == 147 && psize >= 1) {
                    const int v = rbsp[off];
                    if (v > 0 && v < AVCOL_TRC_NB && v != AVCOL_TRC_UNSPECIFIED) {
                        trc = v;
                        break;
                    }
                }
                off += psize;
            }
            if (rbsp != stack_rbsp) {
                free(rbsp);
            }
            if (trc > 0) {
                return trc;
            }
        }
        p = next;
        sc_len = next_sc;
    }
    return 0;
}

// Peeks the first video PES access unit directly from `fmt->pb` (saving & restoring the byte offset
// without touching FFmpeg's buffered probe packets) to detect SEI payload 147 (`atc-sei=18` HLG).
static int web_apply_mpegts_atc_sei(AVFormatContext *fmt, AVStream *st) {
    AVCodecParameters *par = st->codecpar;
    if (par->color_trc == AVCOL_TRC_ARIB_STD_B67 || par->color_trc == AVCOL_TRC_SMPTE2084) {
        return 1;
    }
    int trc = web_scan_atc_sei(par->codec_id, par->extradata, par->extradata_size, NULL);
    if (trc < 0) {
        return 0;
    }
    if (trc == 0) {
        AVIOContext *pb = fmt != NULL ? fmt->pb : NULL;
        if (pb == NULL || (pb->seekable & AVIO_SEEKABLE_NORMAL) == 0) {
            return 0;
        }
        const int64_t saved = avio_tell(pb);
        if (saved < 0 || avio_seek(pb, 0, SEEK_SET) < 0) {
            return 0;
        }
        enum { SCAN_CHUNK = 65536, MAX_SCAN_BYTES = 1048576, ES_CAP = 16384 };
        uint8_t *buf = malloc(SCAN_CHUNK);
        uint8_t *es = malloc(ES_CAP);
        if (buf == NULL || es == NULL) {
            free(buf);
            free(es);
            avio_seek(pb, saved, SEEK_SET);
            return 0;
        }
        int stride = 0, carry = 0, es_len = 0, in_pes = 0, done = 0;
        int64_t scanned = 0;
        while (!done && scanned < MAX_SCAN_BYTES) {
            const int want = (int)FFMIN((int64_t)(SCAN_CHUNK - carry), MAX_SCAN_BYTES - scanned);
            const int got = avio_read(pb, buf + carry, want);
            if (got <= 0) {
                break;
            }
            scanned += got;
            const int total = carry + got;
            int pos = 0;
            if (stride == 0 && !mpegts_detect_stride(buf, total, &stride, &pos)) {
                break;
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
                if ((pkt[1] & 0x80) == 0 && (pkt[3] & 0x10) != 0) {
                    const int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
                    if (pid == st->id) {
                        int off = 4;
                        if ((pkt[3] & 0x20) != 0) {
                            off += 1 + pkt[4];
                        }
                        if (off < 188) {
                            if ((pkt[1] & 0x40) != 0) {
                                if (in_pes) {
                                    done = 1;
                                    break;
                                }
                                if (off + 9 <= 188 && pkt[off] == 0x00 && pkt[off + 1] == 0x00 && pkt[off + 2] == 0x01) {
                                    const int hdr = 9 + pkt[off + 8];
                                    if (off + hdr <= 188) {
                                        in_pes = 1;
                                        off += hdr;
                                    }
                                }
                            }
                            if (in_pes && off < 188) {
                                const int take = FFMIN(188 - off, ES_CAP - es_len);
                                if (take > 0) {
                                    memcpy(es + es_len, pkt + off, (size_t)take);
                                    es_len += take;
                                }
                                if (es_len >= ES_CAP) {
                                    done = 1;
                                    break;
                                }
                            }
                        }
                    }
                }
                pos += stride;
            }
            carry = total - pos;
            if (carry > 0 && pos > 0) {
                memmove(buf, buf + pos, (size_t)carry);
            }
        }
        const int64_t restored = avio_seek(pb, saved, SEEK_SET);
        int saw_vcl = 0;
        if (restored >= 0 && es_len > 0) {
            trc = web_scan_atc_sei(par->codec_id, es, es_len, &saw_vcl);
        } else {
            trc = -1;
        }
        const int truncated_before_vcl = (trc == 0 && es_len >= ES_CAP && !saw_vcl);
        free(buf);
        free(es);
        if (trc < 0 || truncated_before_vcl) {
            return 0;
        }
    }
    if (trc > 0) {
        par->color_trc = (enum AVColorTransferCharacteristic)trc;
    } else if (par->color_primaries == AVCOL_PRI_BT2020 || par->color_trc == AVCOL_TRC_BT2020_10 ||
               par->color_trc == AVCOL_TRC_BT2020_12) {
        // BT.2020 without explicit PQ/HLG or first-AU SEI 147: fall back to full probe rather than assuming SDR.
        return 0;
    }
    return 1;
}

// Populates the decoder-derived video `codecpar` fields that `skip_frame=all` skips on MPEG-TS
// directly from the H.264/HEVC SPS already extracted into `par->extradata`, plus first-AU SEI payload 147.
// Returns 1 when filled completely, or 0 so callers fall back to a full probe.
static int web_fill_mpegts_video_par(AVFormatContext *fmt, AVStream *st) {
    AVCodecParameters *par = st->codecpar;
    if (par->format != AV_PIX_FMT_NONE) {
        return 1;
    }
    const uint8_t *ed = par->extradata;
    const int len = par->extradata_size;
    if (ed == NULL || len < 4 || (par->codec_id != AV_CODEC_ID_H264 && par->codec_id != AV_CODEC_ID_HEVC)) {
        return 0;
    }
    int sc_len = 0;
    int p = smart_h264_find_start_code(ed, len, 0, &sc_len);
    uint8_t rbsp[4096];
    while (p >= 0) {
        const int nalu_start = p + sc_len;
        int next_sc = 0;
        const int next = smart_h264_find_start_code(ed, len, nalu_start, &next_sc);
        int nalu_end = next >= 0 ? next : len;
        while (nalu_end > nalu_start && ed[nalu_end - 1] == 0) {
            nalu_end--;
        }
        const int n = nalu_end - nalu_start;
        if (par->codec_id == AV_CODEC_ID_H264 && n >= 4 && (ed[nalu_start] & 0x1f) == 7) {
            h264_sps_info_t sps;
            if (!h264_parse_sps(ed + nalu_start, n, &sps, rbsp, (int)sizeof(rbsp), NULL)) {
                return 0;
            }
            if (!sps.frame_mbs_only || sps.separate_colour_plane || sps.bit_depth_luma != sps.bit_depth_chroma ||
                par->width <= 0 || par->height <= 0 || par->profile < 0 || par->level < 0) {
                return 0;
            }
            enum AVPixelFormat pix_fmt = AV_PIX_FMT_NONE;
            const int full = sps.has_vst && sps.full_range;
            const int is_rgb = sps.has_vst && sps.colours.matrix == AVCOL_SPC_RGB;
            if (sps.chroma_format == 1 && sps.bit_depth_luma == 8) {
                pix_fmt = full ? AV_PIX_FMT_YUVJ420P : AV_PIX_FMT_YUV420P;
            } else if (sps.chroma_format == 1 && sps.bit_depth_luma == 10) {
                pix_fmt = AV_PIX_FMT_YUV420P10LE;
            } else if (sps.chroma_format == 2 && sps.bit_depth_luma == 8) {
                pix_fmt = full ? AV_PIX_FMT_YUVJ422P : AV_PIX_FMT_YUV422P;
            } else if (sps.chroma_format == 2 && sps.bit_depth_luma == 10) {
                pix_fmt = AV_PIX_FMT_YUV422P10LE;
            } else if (sps.chroma_format == 3 && sps.bit_depth_luma == 8) {
                pix_fmt = is_rgb ? AV_PIX_FMT_GBRP : (full ? AV_PIX_FMT_YUVJ444P : AV_PIX_FMT_YUV444P);
            } else {
                return 0;
            }
            par->format = pix_fmt;
            if (sps.has_vst) {
                par->color_range = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
                if (sps.colours.primaries > 0 && sps.colours.primaries < AVCOL_PRI_NB &&
                    sps.colours.primaries != AVCOL_PRI_UNSPECIFIED) {
                    par->color_primaries = (enum AVColorPrimaries)sps.colours.primaries;
                }
                if (sps.colours.transfer > 0 && sps.colours.transfer < AVCOL_TRC_NB &&
                    sps.colours.transfer != AVCOL_TRC_UNSPECIFIED) {
                    par->color_trc = (enum AVColorTransferCharacteristic)sps.colours.transfer;
                }
                if (sps.colours.matrix >= 0 && sps.colours.matrix < AVCOL_SPC_NB &&
                    sps.colours.matrix != AVCOL_SPC_UNSPECIFIED) {
                    par->color_space = (enum AVColorSpace)sps.colours.matrix;
                }
            }
            if (par->sample_aspect_ratio.num <= 0 && sps.sar_num > 0 && sps.sar_den > 0) {
                par->sample_aspect_ratio = (AVRational){sps.sar_num, sps.sar_den};
            }
            if (par->field_order == AV_FIELD_UNKNOWN && sps.frame_mbs_only) {
                par->field_order = AV_FIELD_PROGRESSIVE;
            }
            if (sps.has_br && sps.max_num_reorder_frames > par->video_delay) {
                par->video_delay = sps.max_num_reorder_frames;
            }
            return web_apply_mpegts_atc_sei(fmt, st);
        }
        if (par->codec_id == AV_CODEC_ID_HEVC && n >= 15 && ((ed[nalu_start] >> 1) & 0x3f) == 33) {
            hevc_ps_info_t sps;
            if (!hevc_parse_sps(ed + nalu_start, n, &sps, rbsp, (int)sizeof(rbsp), NULL)) {
                return 0;
            }
            if (sps.interlaced || sps.separate_colour_plane || sps.bit_depth_luma != sps.bit_depth_chroma ||
                par->width <= 0 || par->height <= 0 || par->profile < 0 || par->level < 0) {
                return 0;
            }
            enum AVPixelFormat pix_fmt = AV_PIX_FMT_NONE;
            const int full = sps.has_vst && sps.full_range;
            const int is_rgb = sps.has_vst && sps.colours.matrix == AVCOL_SPC_RGB;
            if (sps.chroma_format == 1 && sps.bit_depth_luma == 8) {
                pix_fmt = full ? AV_PIX_FMT_YUVJ420P : AV_PIX_FMT_YUV420P;
            } else if (sps.chroma_format == 1 && sps.bit_depth_luma == 10) {
                pix_fmt = AV_PIX_FMT_YUV420P10LE;
            } else if (sps.chroma_format == 2 && sps.bit_depth_luma == 8) {
                pix_fmt = full ? AV_PIX_FMT_YUVJ422P : AV_PIX_FMT_YUV422P;
            } else if (sps.chroma_format == 2 && sps.bit_depth_luma == 10) {
                pix_fmt = AV_PIX_FMT_YUV422P10LE;
            } else if (sps.chroma_format == 3 && sps.bit_depth_luma == 8) {
                pix_fmt = is_rgb ? AV_PIX_FMT_GBRP : (full ? AV_PIX_FMT_YUVJ444P : AV_PIX_FMT_YUV444P);
            } else {
                return 0;
            }
            par->format = pix_fmt;
            if (sps.has_vst) {
                par->color_range = sps.full_range ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
                if (sps.colours.primaries > 0 && sps.colours.primaries < AVCOL_PRI_NB &&
                    sps.colours.primaries != AVCOL_PRI_UNSPECIFIED) {
                    par->color_primaries = (enum AVColorPrimaries)sps.colours.primaries;
                }
                if (sps.colours.transfer > 0 && sps.colours.transfer < AVCOL_TRC_NB &&
                    sps.colours.transfer != AVCOL_TRC_UNSPECIFIED) {
                    par->color_trc = (enum AVColorTransferCharacteristic)sps.colours.transfer;
                }
                if (sps.colours.matrix >= 0 && sps.colours.matrix < AVCOL_SPC_NB &&
                    sps.colours.matrix != AVCOL_SPC_UNSPECIFIED) {
                    par->color_space = (enum AVColorSpace)sps.colours.matrix;
                }
            }
            if (par->sample_aspect_ratio.num <= 0 && sps.sar_num > 0 && sps.sar_den > 0) {
                par->sample_aspect_ratio = (AVRational){sps.sar_num, sps.sar_den};
            }
            if (par->field_order == AV_FIELD_UNKNOWN && !sps.interlaced) {
                par->field_order = AV_FIELD_PROGRESSIVE;
            }
            if (sps.max_reorder > par->video_delay) {
                par->video_delay = sps.max_reorder;
            }
            return web_apply_mpegts_atc_sei(fmt, st);
        }
        p = next;
        sc_len = next_sc;
    }
    return 0;
}

int64_t pion_ffmpeg_web_reader_open_fast(const char *path, int64_t path_len, const int64_t *cfg, int32_t need_video_meta) {
    int32_t st = check_reader_cfg(cfg);
    if (st != 0) {
        return st;
    }
    if (!is_text(path, path_len) || path_len == 0) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    st = begin();
    if (st != 0) {
        return st;
    }
    char *url = file_url(path);
    reader_t *r = calloc(1, sizeof(*r));
    if (url == NULL || r == NULL) {
        av_free(url);
        free(r);
        return PION_FFMPEG_E_NOMEM;
    }
    r->fast_video_probe = 1;
    st = reader_start(r, url, cfg);
    int fallback = st != 0 && st != PION_FFMPEG_E_NOMEM && r->fast_video_used;
    if (!fallback && st == 0 && need_video_meta != 0 && is_container(r, "mpegts")) {
        for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
            AVStream *vst = r->fmt->streams[i];
            if (vst->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                (vst->disposition & AV_DISPOSITION_ATTACHED_PIC) == 0 &&
                mpegts_is_known(vst) > 0 && !web_fill_mpegts_video_par(r->fmt, vst)) {
                fallback = 1;
                break;
            }
        }
    }
    if (fallback) {
        reader_free(r);
        r = calloc(1, sizeof(*r));
        if (r == NULL) {
            av_free(url);
            return PION_FFMPEG_E_NOMEM;
        }
        st = reader_start(r, url, cfg);
    }
    av_free(url);
    return publish_reader(r, st);
}

// Opens input `i`, in the place of the one before.
static int32_t open_file(job_t *j, int i) {
    reader_free(j->r);
    j->r = calloc(1, sizeof(*j->r));
    char *url = file_url(j->texts[i == 0 ? 0 : 3 + i]);
    if (j->r == NULL || url == NULL) {
        av_free(url);
        return PION_FFMPEG_E_NOMEM;
    }
    j->input = i;
    j->moved_on = 0;
    j->file_end_us = AV_NOPTS_VALUE;
    j->skip = 0;
    j->video_index = -1;
    j->copy.rate = (AVRational){0, 1};
    j->decode = j->copy.mode != 0 || (j->inputs[i] & PION_FFMPEG_INPUT_DECODE) != 0;
    int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {0};
    rcfg[PION_FFMPEG_RCFG_VIDEO] = j->want_video && !j->decode;
    rcfg[PION_FFMPEG_RCFG_AUDIO] = (j->inputs[i] & PION_FFMPEG_INPUT_SOUND) != 0;
    rcfg[PION_FFMPEG_RCFG_THREADS] = j->threads;
    j->r->fast_video_probe = j->decode;
    j->r->io_buf_size = j->copy.mode != 0 ? 524288 : 0;
    int32_t st = reader_start(j->r, url, rcfg);
    if (st == PION_FFMPEG_E_NO_STREAM && j->want_video && j->decode && j->r->fmt != NULL) {
        st = 0; // there is no sound; the video is looked for below
    }
    int need_full = st != 0 && st != PION_FFMPEG_E_NOMEM && j->r->fast_video_used;
    if (!need_full && st == 0 && j->want_video) {
        j->video_index = j->r->video.index;
        if (j->decode) {
            int index = av_find_best_stream(j->r->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
            if (index < 0 || (j->r->fmt->streams[index]->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) {
                if (j->r->fast_video_used) {
                    need_full = 1;
                } else {
                    st = PION_FFMPEG_E_NO_STREAM;
                }
            } else {
                j->video_index = index;
                j->r->fmt->streams[index]->discard = AVDISCARD_DEFAULT;
                if (is_container(j->r, "mpegts") && !web_fill_mpegts_video_par(j->r->fmt, j->r->fmt->streams[index])) {
                    need_full = 1;
                }
            }
        }
    }
    if (need_full) {
        reader_free(j->r);
        j->r = calloc(1, sizeof(*j->r));
        if (j->r == NULL) {
            av_free(url);
            return PION_FFMPEG_E_NOMEM;
        }
        j->video_index = -1;
        j->r->io_buf_size = j->copy.mode != 0 ? 524288 : 0;
        st = reader_start(j->r, url, rcfg);
        if (st == PION_FFMPEG_E_NO_STREAM && j->want_video && j->decode && j->r->fmt != NULL) {
            st = 0;
        }
        if (st == 0 && j->want_video) {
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
    }
    j->several_ranges = st == 0 && j->video_index >= 0 && several_ranges(j->r, j->r->fmt->streams[j->video_index]);
    j->old_sps_len = 0;
    if (st == 0 && j->video_index >= 0) {
        AVCodecParameters *par = j->r->fmt->streams[j->video_index]->codecpar;
        j->old_sps_len = old_studio_range(j->r->fmt, par, par->extradata, j->old_sps);
        if (j->old_sps_len) {
            int full = 0;
            par->format = plain_format(par->format, &full);
        }
    }
    if (st == 0 && j->joined && j->want_video && j->video_index < 0) {
        st = PION_FFMPEG_E_NO_STREAM;
    }
    if (st == 0 && j->copy.mode != 0 && j->copy.video != NULL) {
        if (j->video_index < 0) {
            st = web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: joined input has no video stream");
        } else {
            AVStream *vst = j->r->fmt->streams[j->video_index];
            const AVCodecParameters *vpar = vst->codecpar;
            if (vpar->codec_id != j->copy.video->codecpar->codec_id) {
                st = web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: joined input codec differs from first input");
            } else {
                j->copy.rate = stream_frame_rate(j->r->fmt, vst);
                if (j->copy.smart_video) {
                    int rc = vpar->codec_id == AV_CODEC_ID_HEVC ? smart_extract_hevc_vps_sps_pps(&j->copy, vpar)
                                                                : smart_extract_h264_sps_pps(&j->copy, vpar);
                    if (rc < 0) {
                        st = rc == PION_FFMPEG_E_JOIN_OPEN ? rc : status_of(rc);
                    } else {
                        const int mr = j->copy.input_reorder != NULL && i >= 0 && i < j->copy.n_files ? j->copy.input_reorder[i] : -1;
                        const int64_t ks = j->copy.input_key_shift != NULL && i >= 0 && i < j->copy.n_files ? j->copy.input_key_shift[i] : -1;
                        int64_t sh = smart_video_dts_shift(vst, j->copy.rate, j->copy.video->time_base, ks, mr);
                        j->copy.input_dts_extra = j->copy.bridge_dts_shift > sh ? j->copy.bridge_dts_shift - sh : 0;
                    }
                }
                if (st == 0) {
                    // Each joined input has its own compatibility check in open_file; reset the per-input baseline for H.264 and HEVC.
                    copy_init_base_ps(&j->copy, vpar);
                }
            }
        }
        if (st == 0 && j->copy.audio != NULL) {
            if (j->r->audio[0].index < 0) {
                st = web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: joined input has no audio stream");
            } else {
                const AVCodecParameters *apar = j->r->fmt->streams[j->r->audio[0].index]->codecpar;
                if (!smart_par_compatible(apar, j->copy.audio->codecpar) ||
                    !smart_probe_plain_aac_lc(url, j->r->audio[0].index, apar, j->r->fmt->probesize)) {
                    st = web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: joined input AAC parameters differ from first input");
                }
            }
        } else if (st == 0 && ((j->w != NULL && j->w->n_audio > 0) || j->out_audio != NULL) && j->r->audio[0].index < 0 && !j->joined && !j->mix) {
            st = web_fail(PION_FFMPEG_E_JOIN_OPEN, "audio: input missing audio stream");
        }
    }
    av_free(url);
    return st;
}

#define MOST_COST_US 1000000000

// Estimate the picture count from the average rate. Ignore implausible counts so even the largest cost fits in a time.
static int64_t pictures_in(const job_t *j, int64_t us) {
    const AVRational rate = j->r->fmt->streams[j->video_index]->avg_frame_rate;
    const int64_t n = us > 0 && rate.num > 0 && rate.den > 0 ? av_rescale(us, rate.num, (int64_t)rate.den * 1000000) : 0;
    return n > 0 && n <= FAR_US / MOST_COST_US ? n : 0;
}

// Count from the key picture before the next cut. An index built as the demuxer reads may stop short of the cut.
// In that case, if the next part is in another file, or if the rate is not known, there is no estimate.
static int64_t lead_of_next(const job_t *j) {
    const int64_t *p = j->parts + (size_t)(j->part + 1) * PION_FFMPEG_PART_CELLS;
    if (j->part + 1 >= j->n_parts || p[6] != j->input) {
        return -1;
    }
    AVStream *st = j->r->fmt->streams[j->video_index];
    const int64_t from_us = FFMIN(p[8], p[9]) + j->r->start_us, from = av_rescale_q(from_us, US, st->time_base);
    const AVIndexEntry *key = avformat_index_get_entry_from_timestamp(st, from, AVSEEK_FLAG_BACKWARD);
    const int is_known = key != NULL && st->avg_frame_rate.num > 0 && av_index_search_timestamp(st, from, AVSEEK_FLAG_ANY) >= 0;
    return is_known ? pictures_in(j, from_us - near_us(key->timestamp, st->time_base)) : -1;
}

// A seek by the picture at zero can skip the packet that primes the first AAC frame.
// Start at zero for a cut within that frame, including a return to this file.
static int starts_with_aac(const reader_t *r, int ai, int64_t us) {
    if (ai < 0 || !is_container(r, "mov")) {
        return 0;
    }
    const AVCodecParameters *p = r->fmt->streams[ai]->codecpar;
    return p->codec_id == AV_CODEC_ID_AAC && p->sample_rate > 0 &&
           av_rescale_q(us, US, (AVRational){1, p->sample_rate}) < SMART_FRAME_SIZE;
}

// AAC-LC needs overlap at a key picture. In HE-AAC an SBR header can take
// a second to recur. Parametric stereo then needs its own header, which can
// be another second away. A trimmed v2 track can report plain HE-AAC, so
// use the shorter lead only if the coded channels rule out parametric stereo.
static int aac_preroll(const AVCodecParameters *p, int with_picture) {
    if ((p->profile == AV_PROFILE_AAC_HE || p->profile == AV_PROFILE_AAC_HE_V2) && p->sample_rate > 0) {
        MPEG4AudioConfig config = {0};
        int known = avpriv_mpeg4audio_get_config2(&config, p->extradata, p->extradata_size, 0, NULL) >= 0;
        int seconds = known && config.channels > 1 ? 1 : 2;
        return (int)av_rescale_rnd(p->sample_rate, seconds, FFMAX(p->frame_size, SMART_FRAME_SIZE), AV_ROUND_UP);
    }
    return with_picture;
}

// Puts the demuxer at the current part.
static int enter_part(job_t *j) {
    const int64_t *p = j->parts + (size_t)j->part * PION_FFMPEG_PART_CELLS;
    if (j->shown == NULL) {
        use_part(j, j->part); // else once its pictures are due
    }
    if (p[6] != j->input) {
        int32_t st = open_file(j, (int)p[6]);
        if (st != 0) {
            return st;
        }
    }
    reader_t *r = j->r;
    j->start_us = p[0];
    j->end_us = p[1];
    j->speed = p[2];
    j->keep_pitch = p[3] != 0;
    j->from_us = p[8];
    j->until_us = p[9];
    // atempo gives less than the part is long, by half a window of 43 ms. Without more to go on, the sound of
    // what follows would come too early; drain_part_audio cuts it to the length of the part.
    j->sound_end_us = j->end_us + (j->speed == 1000000 ? 0 : j->speed > 1000000 ? j->speed / 10 : 100000);
    j->part_audio.text = j->part_texts[p[5]];
    j->sent_key = 0;
    j->first_pts = AV_NOPTS_VALUE;
    j->begun = 0;
    j->pushed = 0;
    j->shows = 0;
    j->skip = 0;
    j->missed_us = INT64_MIN;
    j->anew_us = INT64_MIN;
    av_frame_unref(j->before);
    if (j->newest != NULL) {
        av_frame_unref(j->newest);
    }
    j->undated = 0;
    j->after_us[0] = j->after_us[1] = INT64_MAX;
    j->read_us[0] = j->read_us[1] = -1;
    j->video_over = j->video_index < 0;
    reset_video_edit_jump(r);
    j->audio_over = r->audio[0].index < 0;
    j->past_audio = 0;
    ahead_drop(&j->ahead);
    r->video.next_us = j->start_us;
    r->audio[0].next_us = j->start_us;
    swr_free(&j->to_first); // it may hold a rest of what was before
    if (!sound_goes_on(j, j->part)) {
        j->holes.until_us = AV_NOPTS_VALUE;
        j->holes.late_us = 0;
        j->lacks = 0;
    }
    if (j->copy.mode != 0) {
        enter_copy(j);
        if (j->copy.smart_video && copied_all(j)) {
            j->video_over = 1;
        }
    }
    // The picture that is on screen there comes first, which may begin a little behind the start; but the sound begins right there.
    const int64_t shows_us = j->sounds && r->audio[0].index >= 0 ? j->start_us : FFMAX(j->from_us - CUT_NEAR_US, j->start_us);
    int64_t to_us = FFMAX(FFMIN(shows_us, j->until_us - 1), 0);
    j->lead = plays(j) && !j->decode ? lead_of_next(j) : -1;
    if (j->sounds && starts_with_aac(r, r->audio[0].index, to_us)) {
        to_us = 0;
    }
    if (!j->moved_on && to_us == 0) {
        return 0;
    }
    MOVStreamContext *sound = NULL;
    if (j->sounds && j->copy.audio == NULL && r->audio[0].index >= 0 && is_container(r, "mov")) {
        decoder_t *d = &r->audio[0];
        const AVStream *st = r->fmt->streams[d->index];
        const MOVContext *mov = r->fmt->priv_data;
        if (st->codecpar->codec_id == AV_CODEC_ID_AAC && st->priv_data && !mov->trex_count && !mov->frag_index.nb_items) {
            int lead = aac_preroll(st->codecpar, j->video_index >= 0);
            if (lead > 1 && j->moved_on) {
                // The AAC flush keeps SBR and stereo state. At the start of a
                // trimmed track there may be no header to replace it with.
                AVCodecContext *c = NULL;
                int rc = new_decoder(r, st, 0, &c, &d->first.delay);
                if (rc != 0) {
                    avcodec_free_context(&c);
                    return rc;
                }
                avcodec_free_context(&d->ctx);
                d->ctx = c;
                d->owes = OWES_NOTHING;
            }
            sound = st->priv_data;
            sound->seek_with_overlap = lead;
        }
    }
    j->moved_on = 1;
    // go_to looks for a keyframe of the stream that reader_start selected.
    int own = r->video.index;
    r->video.index = j->video_index;
    int rc = go_to(r, to_us + r->start_us, j->start_us + r->start_us);
    if (sound != NULL) {
        sound->seek_with_overlap = 0;
    }
    r->video.index = own;
    return rc;
}

// No more of the sound of a part comes, or none for a while after `end_us` of the file: what was kept of it goes on.
static int end_sound(job_t *j, int64_t end_us) {
    int rc = let_go(j, j->holes.n, 1); // none came that was not as late
    rc = rc < 0 ? rc : push_last_audio(j);
    return rc < 0 ? rc : end_part_audio(j, end_us - j->start_us);
}

// The last frames of the decoders, when a part has ended.
static int end_part(job_t *j) {
    decoder_t *all[2] = {&j->r->video, &j->r->audio[0]};
    int rc = 0;
    for (int i = 0; i < 2 && rc >= 0; i++) {
        if (all[i]->index >= 0 && !(i == 1 && j->copy.audio != NULL)) {
            rc = send(j, all[i], NULL);
            avcodec_flush_buffers(all[i]->ctx);
            undated_reset(&all[i]->undated);
            all[i]->done = 0;
        }
    }
    if (rc >= 0 && !j->decode) {
        rc = pass_last(j);
        rc = rc < 0 ? rc : show_before(j);
    }
    if (rc >= 0 && j->copy.mode != 0) {
        rc = end_copy(j);
    }
    if (rc >= 0) {
        rc = show_late(j);
    }
    if (rc >= 0) {
        rc = end_sound(j, j->sound_end_us);
    }
    if (rc >= 0 && j->sounds && j->copy.audio == NULL && (j->joined || j->part + 1 < j->n_parts) && !has_sound_after(j)) {
        rc = feed_silence(j, INT64_MAX);
    }
    return rc;
}

// The sound of what plays is over in the current part, though pictures may still come: what the decoder kept of it comes now. That of WMA
// keeps the last there is.
static int sound_over(job_t *j) {
    decoder_t *d = &j->r->audio[0];
    j->audio_over = 1;
    int rc = send(j, d, NULL);
    avcodec_flush_buffers(d->ctx);
    undated_reset(&d->undated);
    d->done = 0;
    return rc;
}

// When a packet is decoded, by the file: no picture is shown before that. AV_NOPTS_VALUE: it does not say.
static int64_t read_at(const job_t *j, const AVPacket *p) {
    const int64_t ts = p->dts != AV_NOPTS_VALUE ? p->dts : p->pts;
    return ts == AV_NOPTS_VALUE ? ts : clamp_us(rel_us(j->r, j->r->fmt->streams[p->stream_index], ts));
}

// Files have their sound behind the pictures of the same time: phones by up to a second, broadcasts by nearly two. What has not come so
// long after them is not there.
#define SOUND_BEHIND_US 3000000

// Up to when there is sound of the current part, by the file.
static int64_t heard_until(const job_t *j) { return FFMAX(j->start_us, FFMAX(j->read_us[1], j->holes.until_us)); }

// Up to when there is none behind that, or AV_NOPTS_VALUE where it goes on: as `next` says, the packet that follows, or, while there is
// none, the pictures that were read.
static int64_t hole_until(const job_t *j, const AVPacket *next) {
    const int64_t us = next != NULL ? read_at(j, next) : j->ahead.seen_us - SOUND_BEHIND_US;
    return us > heard_until(j) + (next != NULL ? HOLE_MOST_US : 0) ? us : AV_NOPTS_VALUE; // place_audio sees to the short ones
}

// Silence in the place of what the file lacks of the sound up to `us`, a tenth of a second at a time: that of a long hole takes
// gigabytes. Gives 1, or 0 when all of it is there.
static int lack_sound(job_t *j, int64_t us) {
    int rc = end_sound(j, heard_until(j));
    if (rc >= 0 && j->first_sound == NULL) { // the silence is as the sound is going to be, which else would be brought to this
        const AVCodecContext *c = j->r->audio[0].ctx;
        AVFrame *f = j->first_sound = av_frame_alloc();
        if (f == NULL) {
            return AVERROR(ENOMEM);
        }
        f->format = c->sample_fmt != AV_SAMPLE_FMT_NONE ? c->sample_fmt : AV_SAMPLE_FMT_FLTP;
        f->sample_rate = c->sample_rate > 0 ? c->sample_rate : PION_FFMPEG_JOB_SOUND_RATE;
        rc = av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
        if (rc >= 0 && f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) { // as `place_audio` has it
            av_channel_layout_default(&f->ch_layout, f->ch_layout.nb_channels > 0 ? f->ch_layout.nb_channels : 2);
        }
    }
    if (rc < 0) {
        return rc;
    }
    j->lacks = 1;
    const int rate = j->first_sound->sample_rate;
    const int64_t until = av_rescale(FFMIN(j->offset_us + sped(j, us - j->start_us), part_end(j)), rate, 1000000);
    if (j->sound_at >= until) {
        return 0;
    }
    rc = feed_silence(j, FFMIN(until, j->sound_at + rate / 10));
    return rc < 0 ? rc : 1;
}

// Where in the output a time of the file is, for the current part. What is before the part belongs to its first picture.
static int64_t in_output(const job_t *j, int64_t us) { return j->offset_us + sped(j, FFMAX(us - j->start_us, 0)); }

// When a picture is due in the output, by its packet; INT64_MAX: it does not say.
static int64_t due_at(const job_t *j, const AVPacket *p) {
    return p->pts == AV_NOPTS_VALUE && p->dts == AV_NOPTS_VALUE ? INT64_MAX : in_output(j, shown_from(j, p));
}

// A seek can leave just the tail of a part, where the last picture stays until the cut.
// Decode up to that picture, never count a packet on the far side of the cut as leading up to it.
static int64_t first_until(const job_t *j) { return FFMIN(j->from_us, j->until_us); }

// Count a picture as it joins the queue and take it off when it leaves. Looking over the whole queue on each step can
// keep the sound waiting for seconds where the key picture is a long way before the cut.
static void count_picture(job_t *j, const AVPacket *p, int change) {
    ahead_t *a = &j->ahead;
    const int64_t us = shown_from(j, p);
    a->before += us < first_until(j) ? change : 0;
    a->until += us < j->until_us ? change : 0;
    if (change < 0) {
        a->through_key = FFMAX(a->through_key - 1, 0);
    } else if ((p->flags & (AV_PKT_FLAG_KEY | AV_PKT_FLAG_DISCARD)) == AV_PKT_FLAG_KEY && us < j->until_us) {
        if (!j->decode || (p->size > 0 && is_no_leading_break(j->r->fmt->streams[p->stream_index]->codecpar, p))) {
            a->through_key = 1 + (a->of[AHEAD_PICTURES] != NULL ? (int)av_fifo_can_read(a->of[AHEAD_PICTURES]) : 0);
        }
    }
}

static void take_picture(job_t *j) {
    ahead_take(&j->ahead, AHEAD_PICTURES, j->r->pkt);
    count_picture(j, j->r->pkt, -1);
}

static void skip_picture(job_t *j) {
    take_picture(j);
    skip_video(j, j->r->pkt);
    av_packet_unref(j->r->pkt);
}

// On a phone the browser may have room for just four pictures. A key picture with which to start over can
// already be waiting among the packets read for sound. Leave it at the front, for the usual restart in Pump.
static int64_t queued_key(job_t *j, int64_t near_us) {
    ahead_t *a = &j->ahead;
    AVPacket *key = NULL;
    if (j->ended || j->over || j->video_over || a->through_key == 0 ||
        av_fifo_peek(a->of[AHEAD_PICTURES], &key, 1, a->through_key - 1) < 0) {
        return 0;
    }
    const int64_t us = due_at(j, key);
    if (us <= j->offset_us || us > near_us) {
        return 0;
    }
    while (a->through_key > 1) {
        AVPacket ignored = {0};
        ahead_take(a, AHEAD_PICTURES, &ignored);
        count_picture(j, &ignored, -1);
        av_packet_unref(&ignored);
    }
    return us;
}

// Pictures to decode ahead of the first picture of the part, or of its last once the first is shown.
static int64_t pictures_before(const job_t *j) {
    const ahead_t *a = &j->ahead;
    const int64_t us = j->shows ? j->until_us : first_until(j);
    int64_t n = j->shows ? a->until : a->before;
    if (a->end == 0 && a->seen_us < us) {
        const int waiting = a->of[AHEAD_PICTURES] != NULL ? (int)av_fifo_can_read(a->of[AHEAD_PICTURES]) : 0;
        n = waiting + pictures_in(j, us - a->seen_us);
    }
    return FFMAX(n - 1, 0);
}

#define FIRST_LATE_US 300000 // the first picture of a part may come so long after the cut
#define MOST_LEAD_US 1000000 // and the part before it is left no earlier than that for it

// Where FFmpeg takes longer for the pictures than they last, each is later than the one before. So once the next one is too late, it goes on
// with a key picture that is near, without those in between: with the last of those that are late as well, or with the first that is in time,
// unless it is so too when all from there on are decoded. The packets wait until it is known where they are. While none is near it goes on with
// those that are late, for else a film with few of them stood still for as long.
//
// At a cut that would leave the last picture of one part on screen well into the next. So a part is over for FFmpeg before it is on screen: by as
// long as it takes for what is decoded ahead of the first picture of the next one, or, where that is long or not known, for three pictures. If the
// first one comes much too late all the same, a key picture behind it is there from the cut on, one up to three times as far away as it is late.
// And a part that is over before any of its pictures can be there is given up as soon as it begins. So is what is left where the edit ends.
//
// Gives 1 while more has to be read to know.
static int catch_up(job_t *j) {
    ahead_t *a = &j->ahead;
    AVPacket *p = ahead_next(a, AHEAD_PICTURES);
    const int64_t due_us = p != NULL ? due_at(j, p) : in_output(j, j->read_us[0]);
    // How late the first one will be is known as soon as the part begins, and it shows once the second is in.
    if (j->video_over || j->read_us[0] < 0 || j->lost_us == INT64_MIN || j->shows == 1 || (j->shows && due_us >= j->lost_us) || (j->skip & SKIP_TO_CUT) != 0) {
        return 0;
    }
    const int has_next = j->part + 1 < j->n_parts;
    const int64_t end_us = part_end(j), next_us = j->lead * j->cost_us;
    const int64_t lead_us = next_us >= 0 && next_us <= MOST_LEAD_US ? next_us : FFMIN(3 * j->cost_us, MOST_LEAD_US);
    const int64_t leave_us = has_next ? end_us - lead_us : end_us;
    int64_t reach_us = has_next ? FFMIN(j->near_us, leave_us - 3 * j->cost_us) : j->near_us;
    if (!j->shows) {
        const int64_t late_us = j->lost_us + pictures_before(j) * j->cost_us - j->offset_us;
        if (late_us <= FIRST_LATE_US) {
            return 0;
        }
        // The average is far off where pictures come unevenly, as in a recorded screen. Read all that lead up to the first one, and count them.
        if (a->end == 0 && a->seen_us < first_until(j)) {
            return 1;
        }
        reach_us = FFMAX(j->near_us, j->offset_us + 3 * late_us);
    }
    int n = 0, is_known = 0;
    for (int i = 1; !is_known && i < a->through_key && av_fifo_peek(a->of[AHEAD_PICTURES], &p, 1, i) >= 0; i++) {
        const int flags = p->flags & (AV_PKT_FLAG_KEY | AV_PKT_FLAG_DISCARD);
        // The key picture may be decoded before the cut but shown after it.
        if (flags != AV_PKT_FLAG_KEY || shown_from(j, p) >= j->until_us) {
            continue;
        }
        const int64_t key_us = due_at(j, p);
        if (key_us <= reach_us) {
            is_known = key_us >= j->lost_us;
            if (!is_known || key_us - j->lost_us < (i - n) * j->cost_us) {
                n = i;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        skip_picture(j);
    }
    const int waits = !is_known && a->end == 0 && a->seen_us < j->until_us && in_output(j, a->seen_us) < reach_us;
    const int64_t ready_us = j->lost_us + pictures_before(j) * j->cost_us;
    const int is_left = !is_known && !waits && (!has_next ? j->lost_us >= end_us : ready_us > leave_us && (!j->shows || leave_us <= j->near_us));
    if (is_left) {
        while (ahead_next(a, AHEAD_PICTURES) != NULL) {
            skip_picture(j);
        }
        j->skip |= SKIP_TO_CUT;
        j->left_us = FFMAX(j->shows ? leave_us : j->offset_us, 1);
    } else if (n > 0) {
        j->left_us = j->shows ? due_at(j, ahead_next(a, AHEAD_PICTURES)) : FFMAX(j->offset_us, 1);
    }
    return waits;
}

// Reads on. Of what plays the caller may want only sound: it gets what comes next of that, and the packets of the pictures on the way
// to it wait until it wants them. Gives 1 where there is no packet to go on with this time.
static int read_for_job(job_t *j, int for_sound) {
    ahead_t *a = &j->ahead;
    AVPacket *p = j->r->pkt;
    if (!plays(j)) {
        return read_on(j->r, p);
    }
    int rc = 0;
    if (!j->audio_over && (for_sound || j->video_over || (a->end != 0 && ahead_next(a, AHEAD_PICTURES) == NULL))) {
        const AVPacket *next = ahead_next(a, AHEAD_SOUND);
        const int64_t until_us = hole_until(j, next);
        if (until_us != AV_NOPTS_VALUE && until_us < j->sound_end_us) {
            rc = lack_sound(j, until_us);
            if (rc != 0) {
                return rc;
            }
        }
        if (next != NULL) {
            ahead_take(a, AHEAD_SOUND, p);
            return 0;
        }
        if (a->end != 0 || until_us >= j->sound_end_us) {
            rc = sound_over(j);
            return rc < 0 ? rc : 1;
        }
    }
    const int needs_sound = for_sound && !j->audio_over && !j->video_over;
    const int room = a->bytes < AHEAD_BYTES;
    // Even when the clock has stopped, never make the sound wait for FFmpeg to decode a full queue. Go on at
    // the next key picture. At startup keep the first picture, and whenever a part has begun keep two for fps.
    if (!room && needs_sound && !j->decode && (j->shows >= 2 || (!j->shows && j->part > 0))) {
        j->skip |= SKIP_TO_KEY;
    }
    const int waits = room && (needs_sound || catch_up(j));
    // Once all remaining pictures of a part have been skipped, none is left to pace its silence. Send a little at a time
    // even where the next part goes on with the same silent file.
    const int left = (j->skip & SKIP_TO_CUT) != 0;
    if ((for_sound || left) && j->audio_over && !j->audio.closed && (j->r->audio[0].index < 0 || !has_sound_after(j))) {
        rc = lack_sound(j, j->end_us);
        if (rc == 0 && j->part + 1 >= j->n_parts) { // the sound ends even while the last pictures are being decoded
            rc = chain_close(&j->audio, part_end(j));
            rc = rc < 0 ? rc : 1;
        }
        if (rc != 0) {
            return rc;
        }
    }
    if (ahead_next(a, AHEAD_PICTURES) != NULL && !waits) {
        take_picture(j);
        return 0;
    }
    if (a->end != 0) {
        return a->end;
    }
    rc = read_on(j->r, p);
    if (rc < 0) {
        a->end = rc;
        return 1;
    }
    int which = -1;
    if (p->stream_index == j->video_index) {
        a->seen_us = FFMAX(a->seen_us, read_at(j, p));
        which = waits ? AHEAD_PICTURES : -1;
        if (waits) {
            count_picture(j, p, 1);
        }
    } else if (p->stream_index == j->r->audio[0].index && !j->audio_over) {
        which = ahead_next(a, AHEAD_SOUND) != NULL || hole_until(j, p) != AV_NOPTS_VALUE ? AHEAD_SOUND : -1;
    }
    if (which < 0) {
        return 0;
    }
    rc = ahead_put(a, which, p);
    return rc < 0 ? rc : 1;
}

// Whether the input, which is known to lack its end, ended before the part did. The streams of a whole one end at times that
// differ a little, and so does the length that it names: so the longer of the two counts.
static int is_cut_short(const job_t *j) {
    return (j->inputs[j->input] & PION_FFMPEG_INPUT_CUT_SHORT) != 0 && FFMAX(j->read_us[0], j->read_us[1]) + 100000 < j->end_us;
}

static int job_step(job_t *j, int for_sound, int64_t *info) {
    reader_t *r = j->r;
    int rc = AVERROR_EOF;
    av_packet_unref(r->pkt); // the one the caller's decoder had
    if (j->over) {
        return PION_FFMPEG_JOB_DONE;
    }
    if (j->ended) { // the caller's decoder gave the rest of the last part
        j->ended = 0;
        rc = pass_last(j);
        rc = rc < 0 ? rc : show_before(j);
        j->offset_us = part_end(j);
        j->part++;
        rc = rc < 0 ? rc : enter_part(j);
        return rc < 0 ? rc : PION_FFMPEG_JOB_MORE;
    }
    j->moved_on = 1;
    if (j->copy.smart_video && j->copy.patch_audio_limit_us != AV_NOPTS_VALUE &&
        j->joined && j->sounds && j->copy.audio == NULL && r->audio[0].index < 0 &&
        j->video_over && j->audio_over) {
        int64_t end_out = part_end(j);
        int64_t target = FFMIN(end_out, j->copy.patch_audio_limit_us);
        rc = feed_silence(j, av_rescale(target, PION_FFMPEG_JOB_SOUND_RATE, 1000000));
        if (rc < 0) {
            return rc;
        }
        if (j->copy.patch_audio_limit_us < end_out) {
            return PION_FFMPEG_JOB_PAUSED;
        }
        rc = AVERROR_EOF;
    } else if (j->copy.has_held_pkt && j->copy.held_pkt != NULL) {
        av_packet_move_ref(r->pkt, j->copy.held_pkt);
        j->copy.has_held_pkt = 0;
        rc = 0;
    } else if (!j->video_over || !j->audio_over) {
        rc = read_for_job(j, for_sound);
        if (rc == 1) {
            return PION_FFMPEG_JOB_MORE;
        }
    }
    if (rc == AVERROR_EOF && (!j->video_over || !j->audio_over) && is_cut_short(j)) {
        return PION_FFMPEG_E_CUT_SHORT;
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
        if (rc >= 0 && (!j->decode || j->copy.mode != 0)) {
            rc = end_video(j, len);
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
    if (j->old_sps_len && p->stream_index == j->video_index && (p->flags & AV_PKT_FLAG_KEY) != 0) {
        rc = fix_old_packet(j, p);
        if (rc < 0) {
            return rc;
        }
    }
    if (j->copy.mode != 0 && is_mp4_eof_half_packet(r, p)) {
        return PION_FFMPEG_JOB_MORE; // half a packet, where an MP4 breaks off at EOF; other corruption falls back to re-encoding
    }
    AVRational tb = r->fmt->streams[p->stream_index]->time_base;
    int64_t ts = p->dts != AV_NOPTS_VALUE ? p->dts : p->pts;
    // A single negative composition offset in an MP4 can put every picture before its decoding time.
    if (p->stream_index == j->video_index && p->pts != AV_NOPTS_VALUE) {
        ts = FFMIN(ts, p->pts);
    }
    int which = p->stream_index == j->video_index ? 0 : p->stream_index == r->audio[0].index ? 1 : -1;
    if (which >= 0 && ts != AV_NOPTS_VALUE) {
        j->read_us[which] = FFMAX(j->read_us[which], clamp_us(near_us(ts, tb) - r->start_us) + clamp_us(near_us(p->duration, tb)));
    }
    int64_t end_us = p->stream_index == r->audio[0].index
                         ? (j->copy.audio != NULL && j->copy.mode == PION_FFMPEG_JOB_COPY_PARTS
                                ? (goes_on(j, j->part + 1)
                                       ? j->end_us
                                       : (j->copy.smart.copy_to_eof
                                              ? j->copy.run_end_us +
                                                    av_rescale_q(3 * SMART_FRAME_SIZE, (AVRational){1, j->copy.smart.sample_rate}, US)
                                              : j->copy.run_end_us + 50000))
                                : j->sound_end_us)
                         : (j->copy.smart_video && j->copy.video_has_copy &&
                                    j->copy.win_idx + 1 >= j->copy.n_wins && j->copy.copy_end_us < j->end_us
                                ? j->copy.copy_end_us
                                : j->until_us);
    int past = ts != AV_NOPTS_VALUE && near_us(ts, tb) - r->start_us >= end_us && j->copy.mode != PION_FFMPEG_JOB_COPY_ALL;
    // The hidden tail of an edit can run past the cut before the next edit begins.
    if (j->several_ranges && which == 0 && (p->flags & AV_PKT_FLAG_DISCARD)) {
        past = 0;
    }
    if (j->joined && j->sounds && j->copy.audio == NULL && r->audio[0].index < 0 && ts != AV_NOPTS_VALUE) {
        // Silence keeps up with the pictures, else that of a long part came all at once.
        int64_t us = clamp_us(near_us(ts, tb) - r->start_us);
        us = us < j->start_us ? j->start_us : us > j->end_us ? j->end_us : us;
        int64_t out_us = j->offset_us + sped(j, us - j->start_us);
        if (j->copy.smart_video && j->copy.patch_audio_limit_us != AV_NOPTS_VALUE &&
            out_us > j->copy.patch_audio_limit_us) {
            rc = hold_copy_packet(&j->copy, p);
            return rc < 0 ? rc : PION_FFMPEG_JOB_PAUSED;
        }
        rc = feed_silence(j, av_rescale(out_us, PION_FFMPEG_JOB_SOUND_RATE, 1000000));
        if (rc < 0) {
            return rc;
        }
    }
    if (p->stream_index == j->video_index && !j->video_over) {
        if (j->copy.smart_video && j->copy.patch_audio_limit_us != AV_NOPTS_VALUE) {
            copied_t *c = &j->copy;
            if (!c->video_has_copy || c->tail_patch_signaled) {
                if (past) {
                    j->video_over = 1;
                }
                return PION_FFMPEG_JOB_MORE;
            }
            const AVStream *vin = r->fmt->streams[j->video_index];
            int64_t vt = p->pts != AV_NOPTS_VALUE ? rel_us(r, vin, p->pts)
                                                  : (p->dts != AV_NOPTS_VALUE ? rel_us(r, vin, p->dts) : -1);
            int hidden = (p->flags & AV_PKT_FLAG_DISCARD) != 0;
            if (past && j->end_us <= c->copy_start_us && goes_on(j, j->part + 1)) {
                j->video_over = 1;
                return PION_FFMPEG_JOB_MORE;
            }
            if (!hidden && vt >= c->copy_start_us - CUT_NEAR_US) {
                rc = hold_copy_packet(c, p);
                return rc < 0 ? rc : PION_FFMPEG_JOB_PAUSED;
            }
            c->earlier = 1;
            return PION_FFMPEG_JOB_MORE;
        }
        note_after(j, p);
        if (past && p->dts == AV_NOPTS_VALUE && j->undated < MOST_AHEAD) {
            j->undated++; // as the first in Matroska after a seek: pictures of the part may follow
            past = 0;
        }
        // Even beyond the cut we need the first picture. A packet sent
        // to the caller can be followed by B pictures shown before it,
        // until decoding time catches up with the earliest visible one.
        j->video_over = past && j->begun && ts >= j->first_pts;
        if (j->video_over) {
            AVStream *vin = r->fmt->streams[j->video_index];
            const int mr = j->copy.input_reorder != NULL && j->input >= 0 && j->input < j->copy.n_files ? j->copy.input_reorder[j->input] : -1;
            const int64_t ks_tb = j->copy.input_key_shift != NULL && j->input >= 0 && j->input < j->copy.n_files ? j->copy.input_key_shift[j->input] : -1;
            const int64_t ks_us = ks_tb >= 0 && j->copy.video != NULL ? av_rescale_q(ks_tb, j->copy.video->time_base, US) : -1;
            int64_t stop_us = p->pts != AV_NOPTS_VALUE
                ? rel_us(r, vin, p->pts)
                : (p->dts != AV_NOPTS_VALUE ? rel_us(r, vin, p->dts) + smart_video_dts_shift(vin, j->copy.rate, US, ks_us, mr) : AV_NOPTS_VALUE);
            if (j->copy.mode != 0 && !j->copy.passed && !goes_on(j, j->part + 1)) {
                j->copy.run_end_pos = p->pos;
                j->copy.run_end_dts = p->dts;
                j->copy.run_end_seen_us = stop_us;
            }
            if (j->copy.smart_video && j->copy.patch_mode && j->copy.video_has_copy &&
                j->copy.win_idx + 1 >= j->copy.n_wins &&
                j->copy.copy_end_us <= j->end_us &&
                j->copy.copy_end_us < j->copy.run_end_us && !j->copy.tail_patch_signaled) {
                copied_t *c = &j->copy;
                if (!c->passed) {
                    c->passed = 1;
                    c->run_end_pos = p->pos;
                    c->run_end_dts = p->dts;
                    c->run_end_seen_us = stop_us;
                }
                int wrc = put_undated_copies(j, AV_NOPTS_VALUE);
                if (wrc >= 0 && (c->n_undated != 0 || c->run_copied_written != c->run_copied_seen)) {
                    wrc = AVERROR_INVALIDDATA;
                }
                if (wrc >= 0) {
                    wrc = check_copy_window_count(j);
                }
                if (wrc < 0) {
                    return wrc;
                }
                c->run_first_pos = -1;
                c->tail_patch_signaled = 1;
                info[0] = -1;
                return PION_FFMPEG_JOB_PATCH;
            }
            return PION_FFMPEG_JOB_MORE;
        }
        if (j->copy.mode != 0) {
            rc = copy_video(j, p);
            j->begun |= j->copy.started;
            if (rc == PION_FFMPEG_JOB_PATCH) {
                info[0] = j->copy.tail_patch_signaled ? -1 : j->copy.win_idx;
                return PION_FFMPEG_JOB_PATCH;
            }
            return rc < 0 ? rc : PION_FFMPEG_JOB_MORE;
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
            info[5] = info[4] != 0 && is_no_leading_break(r->fmt->streams[p->stream_index]->codecpar, p);
            info[7] = (p->flags & AV_PKT_FLAG_DISCARD) != 0;
            info[8] = j->several_ranges && is_video_edit_jump(r, p) && !same_video_range(r, p, &j->ahead);
            if (j->several_ranges && p->size > 0) {
                note_video_edit_pkt(r, p);
            }
            // An edit can start between pictures. Its hidden key packet
            // supplies references, but the first visible picture is still
            // needed even when the cut ends before that picture's time.
            if (p->size > 0) {
                j->sent_key |= info[4] != 0;
                if (j->sent_key && !info[7]) {
                    j->begun = 1;
                    if (p->pts != AV_NOPTS_VALUE && (j->first_pts == AV_NOPTS_VALUE || p->pts < j->first_pts)) {
                        j->first_pts = p->pts;
                    }
                }
            }
            return p->size > 0 ? PION_FFMPEG_JOB_PACKET : PION_FFMPEG_JOB_MORE;
        }
        if (j->skip && ((p->flags & AV_PKT_FLAG_KEY) == 0 || (j->skip & SKIP_TO_CUT) != 0)) {
            skip_video(j, p);
            return PION_FFMPEG_JOB_MORE;
        }
        // A forward edit after a gap can leave stale references too, even
        // when both file positions and decoding times keep increasing.
        int again = j->several_ranges && is_video_edit_jump(r, p) && !same_video_range(r, p, &j->ahead);
        if (again || (j->skip & SKIPPED_PACKET)) {
            rc = send(j, &r->video, NULL); // those that it still has are not lost
            avcodec_flush_buffers(r->video.ctx);
            r->video.done = 0;
            if (rc < 0) {
                return rc;
            }
            j->anew_us = again ? INT64_MIN : shown_from(j, p);
        } else if ((p->flags & AV_PKT_FLAG_KEY) != 0) {
            j->anew_us = INT64_MIN;
        } else if (shown_from(j, p) < j->anew_us) {
            miss_video(j, shown_from(j, p));
        }
        j->skip = 0;
        info[0] = 1;
        if (j->several_ranges) {
            note_video_edit_pkt(r, p);
        }
        rc = send(j, &r->video, p);
    } else if (p->stream_index == r->audio[0].index && !j->audio_over) {
        if (j->copy.smart_video && j->copy.patch_audio_limit_us != AV_NOPTS_VALUE && !past && ts != AV_NOPTS_VALUE) {
            int64_t in_us = near_us(ts, tb) - r->start_us;
            int64_t out_us = j->offset_us + sped(j, in_us > j->start_us ? in_us - j->start_us : 0);
            if (out_us > j->copy.patch_audio_limit_us) {
                rc = hold_copy_packet(&j->copy, p);
                return rc < 0 ? rc : PION_FFMPEG_JOB_PAUSED;
            }
        }
        if (past) {
            is_first(r, &r->audio[0], p); // or a later part takes the next one for it
            int hold = j->copy.audio == NULL && !r->audio[0].undated.dated && r->audio[0].undated.n > r->audio[0].undated.head &&
                       j->past_audio < 32;
            if (hold) {
                j->past_audio++;
                rc = send(j, &r->audio[0], p); // anchor initial undated frames before draining
            }
            if (rc >= 0 && (!hold || r->audio[0].undated.dated || j->past_audio >= 32)) {
                j->audio_over = 1;
                rc = plays(j) ? sound_over(j) : rc;
            }
        } else {
            rc = j->copy.audio != NULL ? copy_audio(j, p) : send(j, &r->audio[0], p);
        }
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

// Adds a 48 kHz stereo AAC-LC stream whose raw packets are provided by the caller via job_audio_packet.
static AVStream *add_outside_audio(AVFormatContext *fmt, int padding, int64_t bit_rate) {
    AVStream *st = avformat_new_stream(fmt, NULL);
    if (st == NULL) {
        return NULL;
    }
    AVCodecParameters *par = st->codecpar;
    par->codec_type = AVMEDIA_TYPE_AUDIO;
    par->codec_id = AV_CODEC_ID_AAC;
    par->codec_tag = 0;
    par->sample_rate = PION_FFMPEG_JOB_SOUND_RATE;
    av_channel_layout_default(&par->ch_layout, 2);
    par->frame_size = 1024;
    par->initial_padding = padding;
    par->bit_rate = bit_rate > 0 ? bit_rate : 160000;
    // Standard 2-byte AudioSpecificConfig for AAC-LC, 48 kHz (srIdx=3), 2 channels: 0x11 0x90.
    par->extradata = av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE);
    if (par->extradata == NULL) {
        return NULL;
    }
    par->extradata[0] = 0x11;
    par->extradata[1] = 0x90;
    par->extradata_size = 2;
    st->time_base = (AVRational){1, PION_FFMPEG_JOB_SOUND_RATE};
    return st;
}

// The output with a video stream that the caller encodes (and optional caller-encoded audio).
static int32_t start_outside(job_t *j, const char *url, const int64_t *cfg, const AVCodecParameters *in, int joined) {
    writer_t *w = j->w;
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
    par->color_space = j->bt709 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    par->color_range = AVCOL_RANGE_MPEG;
    par->color_primaries = joined ? AVCOL_PRI_BT709 : primaries_of(in);
    par->color_trc = AVCOL_TRC_BT709; // the same curve as that of SMPTE 170M
    j->copy.said = headers_of(par);
    st->avg_frame_rate = (AVRational){(int)cfg[PION_FFMPEG_WCFG_FPS_NUM], (int)cfg[PION_FFMPEG_WCFG_FPS_DEN]};
    st->time_base = av_inv_q(st->avg_frame_rate);
    int32_t status = 0;
    if (cfg[PION_FFMPEG_WCFG_TRACKS] != 0) {
        if (j->encode_audio) {
            j->out_audio = add_outside_audio(w->fmt, j->audio_padding, cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_BITRATE]);
            status = j->out_audio == NULL ? PION_FFMPEG_E_NOMEM : 0;
        } else {
            w->n_audio = 1;
            status = open_audio(w, &w->audio[0], cfg + PION_FFMPEG_WCFG_CELLS, (int)cfg[PION_FFMPEG_WCFG_THREADS], "aac", "");
        }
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

// Output for FFmpeg-encoded video (or audio-only) paired with caller-encoded AAC-LC audio.
static int32_t start_with_outside_audio(job_t *j, const char *url, const int64_t *cfg) {
    writer_t *w = j->w;
    w->pkt = av_packet_alloc();
    if (w->pkt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = avformat_alloc_output_context2(&w->fmt, NULL, "mp4", url);
    if (rc < 0) {
        return status_of(rc);
    }
    int32_t status = 0;
    if (cfg[PION_FFMPEG_WCFG_VIDEO] != 0) {
        status = open_video(w, cfg, "mpeg4", "yuv420p", "", NULL);
    }
    if (status == 0) {
        j->out_audio = add_outside_audio(w->fmt, j->audio_padding, cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_BITRATE]);
        status = j->out_audio == NULL ? PION_FFMPEG_E_NOMEM : 0;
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

static AVStream *add_copied(AVFormatContext *fmt, const AVStream *in) {
    AVStream *st = avformat_new_stream(fmt, NULL);
    if (st == NULL || copy_params(st, in) < 0) {
        return NULL;
    }
    st->codecpar->codec_tag = st->codecpar->codec_id == AV_CODEC_ID_HEVC ? MKTAG('h', 'v', 'c', '1') : 0; // Apple refuses `hev1`
    st->time_base = in->time_base;
    st->avg_frame_rate = in->avg_frame_rate;
    return st;
}

// Opens input `i` beside the one that is read, which has to stay where it is.
static int32_t open_beside(const job_t *j, int i, reader_t **out) {
    reader_t *r = calloc(1, sizeof(*r));
    char *url = file_url(j->texts[i == 0 ? 0 : 3 + i]);
    int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {0};
    rcfg[PION_FFMPEG_RCFG_THREADS] = j->threads;
    if (r != NULL) {
        r->fast_video_probe = 1;
    }
    int32_t st = r == NULL || url == NULL ? PION_FFMPEG_E_NOMEM : reader_start(r, url, rcfg);
    st = st == PION_FFMPEG_E_NO_STREAM && r != NULL && r->fmt != NULL ? 0 : st; // no sound was asked for
    if (st != 0 && st != PION_FFMPEG_E_NOMEM && r != NULL && r->fast_video_used) {
        reader_free(r);
        r = calloc(1, sizeof(*r));
        st = r == NULL ? PION_FFMPEG_E_NOMEM : reader_start(r, url, rcfg);
        st = st == PION_FFMPEG_E_NO_STREAM && r != NULL && r->fmt != NULL ? 0 : st;
    }
    av_free(url);
    if (st != 0) {
        reader_free(r);
        r = NULL;
    }
    *out = r;
    return st;
}

// The output of a copy; of `cfg` only what is about the sound counts.
static int32_t start_copy(job_t *j, const char *in_url, const char *url, const int64_t *cfg) {
    writer_t *w = j->w;
    copied_t *c = &j->copy;
    c->video_dts = c->audio_dts = c->max_video_pts = AV_NOPTS_VALUE;
    c->patch_audio_limit_us = AV_NOPTS_VALUE;
    const AVStream *in = j->r->fmt->streams[j->video_index];
    enum AVCodecID id = in->codecpar->codec_id;
    if (id != AV_CODEC_ID_H264 && id != AV_CODEC_ID_HEVC && id != AV_CODEC_ID_VP9 && id != AV_CODEC_ID_AV1) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if ((id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC) && in->codecpar->extradata_size <= 0) {
        return AVERROR_INVALIDDATA; // the muxer would write a file that nothing can play
    }
    w->pkt = av_packet_alloc();
    if (w->pkt == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int rc = avformat_alloc_output_context2(&w->fmt, NULL, "mp4", url);
    if (rc < 0) {
        return status_of(rc);
    }
    c->video = add_copied(w->fmt, in);
    if (c->video == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    if (full_pixels(in->codecpar)) {
        c->video->codecpar->color_range = AVCOL_RANGE_JPEG;
    }
    c->video_codec_id = id;
    c->rate = stream_frame_rate(j->r->fmt, j->r->fmt->streams[j->video_index]);
    copy_init_base_ps(c, in->codecpar);
    if (c->smart_video) {
        if (id != AV_CODEC_ID_H264 && id != AV_CODEC_ID_HEVC) {
            return PION_FFMPEG_E_BAD_ARG;
        }
        // Ensure fine tick resolution so B-frame reorder DTS monotonicity never collides with PTS at bridge->copy seams.
        if (c->video->time_base.num <= 0 || c->video->time_base.den < 10000 * c->video->time_base.num) {
            c->video->time_base = (AVRational){1, 90000};
        }
        c->n_files = j->n_inputs;
        free(c->input_reorder);
        free(c->input_key_shift);
        c->input_reorder = malloc((size_t)j->n_inputs * sizeof(*c->input_reorder));
        c->input_key_shift = malloc((size_t)j->n_inputs * sizeof(*c->input_key_shift));
        if (c->input_reorder == NULL || c->input_key_shift == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        for (int idx = 0; idx < j->n_inputs; idx++) {
            c->input_reorder[idx] = -1;
            c->input_key_shift[idx] = -1;
        }
        c->cur_input_reorder = -1;
        c->said = headers_of(in->codecpar);
        rc = id == AV_CODEC_ID_HEVC ? smart_extract_hevc_vps_sps_pps(c, in->codecpar)
                                    : smart_extract_h264_sps_pps(c, in->codecpar);
        if (rc < 0) {
            return rc == PION_FFMPEG_E_JOIN_OPEN ? rc : status_of(rc);
        }
        if (id == AV_CODEC_ID_HEVC) {
            if (c->input_is_annexb_hevc && c->src_hevc_ed_len > 0) {
                uint8_t *clean_ed = av_mallocz((size_t)c->src_hevc_ed_len + AV_INPUT_BUFFER_PADDING_SIZE);
                if (clean_ed == NULL) {
                    return PION_FFMPEG_E_NOMEM;
                }
                memcpy(clean_ed, c->src_hevc_ed, (size_t)c->src_hevc_ed_len);
                av_freep(&c->video->codecpar->extradata);
                c->video->codecpar->extradata = clean_ed;
                c->video->codecpar->extradata_size = c->src_hevc_ed_len;
            }
            if (smart_set_active_hevc_ed(c, c->src_hevc_ed, c->src_hevc_ed_len) < 0) {
                return PION_FFMPEG_E_NOMEM;
            }
        }
        AVStream *vst0 = j->r->fmt->streams[j->video_index];
        rc = smart_scan_inline_sps(c, j->r->fmt, vst0, j->r->start_us, j->parts, j->n_parts, j->input);
        if (rc < 0) {
            return rc == PION_FFMPEG_E_JOIN_OPEN ? rc : status_of(rc);
        }
        if (c->cur_input_reorder > vst0->codecpar->video_delay) {
            vst0->codecpar->video_delay = c->cur_input_reorder;
        }
        if (c->sps_silent && !knows_order(j->r->fmt, vst0)) {
            reader_t *beside = NULL;
            int32_t st = open_beside(j, j->input, &beside);
            if (st == 0) {
                int bvi = av_find_best_stream(beside->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
                st = bvi < 0 ? PION_FFMPEG_E_NO_STREAM
                             : status_of(smart_measure_order(c, beside, bvi, j->parts, j->n_parts, j->input));
                reader_free(beside);
            }
            if (st != 0) {
                return st;
            }
        }
        int64_t shift0 = smart_video_dts_shift(vst0, c->rate, c->video->time_base, c->input_key_shift[j->input], c->input_reorder[j->input]);
        c->bridge_dts_shift = shift0;
        // Pre-scan all other joined inputs so every bridge VPS/SPS (including the very first run) uses the
        // global maximum reorder/DPB/level and DTS reorder shift across all inputs in the export.
        for (int idx = 0; idx < j->n_inputs; idx++) {
            if (idx == j->input) {
                continue;
            }
            reader_t *tmp = NULL;
            int32_t ost = open_beside(j, idx, &tmp);
            int vi = ost == 0 ? av_find_best_stream(tmp->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0) : -1;
            if (ost == 0 && (vi < 0 || tmp->fmt->streams[vi]->codecpar->codec_id != id)) {
                ost = web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: joined input codec differs from first input");
            }
            if (ost == 0) {
                AVStream *vst = tmp->fmt->streams[vi];
                c->sps_silent = 0;
                c->cur_input_reorder = -1;
                int sps_rc = id == AV_CODEC_ID_HEVC ? smart_scan_hevc_sps_info(c, vst->codecpar)
                                                    : smart_scan_h264_sps_info(c, vst->codecpar);
                if (sps_rc >= 0) {
                    sps_rc = smart_scan_inline_sps(c, tmp->fmt, vst, tmp->start_us, j->parts, j->n_parts, idx);
                }
                if (sps_rc >= 0 && c->cur_input_reorder > vst->codecpar->video_delay) {
                    vst->codecpar->video_delay = c->cur_input_reorder;
                }
                if (sps_rc >= 0 && c->sps_silent && !knows_order(tmp->fmt, vst)) {
                    sps_rc = smart_measure_order(c, tmp, vi, j->parts, j->n_parts, idx);
                }
                if (sps_rc < 0) {
                    ost = sps_rc == PION_FFMPEG_E_JOIN_OPEN ? sps_rc : status_of(sps_rc);
                } else {
                    if (vst->codecpar->video_delay > c->video->codecpar->video_delay) {
                        c->video->codecpar->video_delay = vst->codecpar->video_delay;
                    }
                    AVRational other_fr = stream_frame_rate(tmp->fmt, vst);
                    int64_t sh = smart_video_dts_shift(vst, other_fr, c->video->time_base, c->input_key_shift[idx], c->input_reorder[idx]);
                    if (sh > c->bridge_dts_shift) {
                        c->bridge_dts_shift = sh;
                    }
                }
            }
            reader_free(tmp);
            if (ost != 0) {
                return ost;
            }
        }
        if (c->src_max_reorder > c->video->codecpar->video_delay) {
            c->video->codecpar->video_delay = c->src_max_reorder;
        }
        if (c->src_max_reorder > 0 && c->rate.num > 0 && c->rate.den > 0) {
            int64_t min_shift = av_rescale_q(c->src_max_reorder, (AVRational){c->rate.den, c->rate.num}, c->video->time_base);
            if (min_shift > c->bridge_dts_shift) {
                c->bridge_dts_shift = min_shift;
            }
        }
        c->input_dts_extra = c->bridge_dts_shift > shift0 ? c->bridge_dts_shift - shift0 : 0;
    } else if (id == AV_CODEC_ID_HEVC) {
        rc = sets_stay(w->fmt->oformat, c->video, 0);
        if (rc < 0) {
            return status_of(rc);
        }
        c->hevc_turn = rc;
    }
    if (j->r->audio[0].index >= 0) {
        const AVStream *in_a = j->r->fmt->streams[j->r->audio[0].index];
        if (c->mode == PION_FFMPEG_JOB_COPY_PARTS) {
            int ok = smart_init(j, in_url, in_a->codecpar, cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_BITRATE]);
            if (ok < 0) {
                return status_of(ok);
            }
            if (ok == 0) {
                // Non-AAC-LC, implicit HE-AAC/SBR, or incompatible AudioSpecificConfig: fall back to full audio re-encode.
                c->mode = PION_FFMPEG_JOB_COPY_PICTURES;
            }
        }
        if (c->mode == PION_FFMPEG_JOB_COPY_ALL || c->mode == PION_FFMPEG_JOB_COPY_PARTS) {
            c->audio = add_copied(w->fmt, in_a);
            if (c->audio == NULL) {
                return PION_FFMPEG_E_NOMEM;
            }
        } else if (j->encode_audio) {
            j->out_audio = add_outside_audio(w->fmt, j->audio_padding, cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_BITRATE]);
            if (j->out_audio == NULL) {
                return PION_FFMPEG_E_NOMEM;
            }
        } else {
            w->n_audio = 1;
            int32_t st = open_audio(w, &w->audio[0], cfg + PION_FFMPEG_WCFG_CELLS, (int)cfg[PION_FFMPEG_WCFG_THREADS], "aac", "");
            if (st != 0) {
                return st;
            }
        }
    } else if ((j->joined && j->sounds) || j->mix) {
        c->mode = PION_FFMPEG_JOB_COPY_PICTURES;
        if (j->encode_audio) {
            j->out_audio = add_outside_audio(w->fmt, j->audio_padding, cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_BITRATE]);
            if (j->out_audio == NULL) {
                return PION_FFMPEG_E_NOMEM;
            }
        } else {
            w->n_audio = 1;
            int32_t st = open_audio(w, &w->audio[0], cfg + PION_FFMPEG_WCFG_CELLS, (int)cfg[PION_FFMPEG_WCFG_THREADS], "aac", "");
            if (st != 0) {
                return st;
            }
        }
    }
    AVDictionary *io_opts = NULL;
    av_dict_set(&io_opts, "pkt_size", "1048576", 0);
    AVRational pre_tb = c->video->time_base;
    rc = avio_open2(&w->fmt->pb, url, AVIO_FLAG_WRITE, NULL, &io_opts);
    av_dict_free(&io_opts);
    if (rc >= 0) {
        rc = avformat_write_header(w->fmt, NULL);
    }
    if (rc >= 0 && c->smart_video &&
        (c->video->time_base.num != pre_tb.num || c->video->time_base.den != pre_tb.den)) {
        c->bridge_dts_shift = av_rescale_q(c->bridge_dts_shift, pre_tb, c->video->time_base);
        c->input_dts_extra = av_rescale_q(c->input_dts_extra, pre_tb, c->video->time_base);
        for (int idx = 0; c->input_key_shift != NULL && idx < c->n_files; idx++) {
            if (c->input_key_shift[idx] > 0) {
                c->input_key_shift[idx] = av_rescale_q(c->input_key_shift[idx], pre_tb, c->video->time_base);
            }
        }
    }
    return rc < 0 ? status_of(rc) : 0;
}

static int32_t job_start(job_t *j, const int64_t *cfg) {
    const char *const *text = j->texts;
    int64_t enc_mode = cfg[PION_FFMPEG_JCFG_ENCODE] & 3;
    j->encode = enc_mode != 0;
    j->draw_outside = text[1][0] != 0 && j->encode && (cfg[PION_FFMPEG_JCFG_ENCODE] & PION_FFMPEG_ENCODE_DRAWN) != 0;
    j->want_video = cfg[PION_FFMPEG_JCFG_VIDEO] != 0;
    j->threads = (int)cfg[PION_FFMPEG_JCFG_THREADS];
    j->joined = cfg[PION_FFMPEG_JCFG_INPUTS] != 0;
    if (j->joined) {
        memcpy(j->inputs, cfg + PION_FFMPEG_JCFG_CELLS, (size_t)j->n_inputs * sizeof(*j->inputs));
        if (cfg[PION_FFMPEG_JCFG_AUDIO] == 0) {
            for (int i = 0; i < j->n_inputs; i++) {
                j->inputs[i] &= ~(int64_t)PION_FFMPEG_INPUT_SOUND;
            }
        }
    } else {
        j->inputs[0] = (cfg[PION_FFMPEG_JCFG_DECODE] != 0 ? PION_FFMPEG_INPUT_DECODE : 0) |
                       (cfg[PION_FFMPEG_JCFG_AUDIO] != 0 ? PION_FFMPEG_INPUT_SOUND : 0) |
                       (cfg[PION_FFMPEG_JCFG_CUT_SHORT] != 0 ? PION_FFMPEG_INPUT_CUT_SHORT : 0);
    }
    j->preview = text[1][0] == 0;
    j->copy.mode = (int)(cfg[PION_FFMPEG_JCFG_COPY] & 3);
    j->copy.smart_video = (cfg[PION_FFMPEG_JCFG_COPY] & PION_FFMPEG_JOB_COPY_SMART_VIDEO) != 0;
    if (j->copy.mode != 0) { // no decoder and no encoder of FFmpeg's either
        j->decode = j->encode = 1;
        if (j->n_inputs > 1) {
            j->copy.smart_video = 1; // joined H.264 files carry per-input inline SPS/PPS on every copied keyframe
        }
    }
    j->mix = !j->preview && cfg[PION_FFMPEG_JCFG_MIX] != 0;
    j->input = -1;
    j->video_index = -1;
    j->video.text = text[2];
    j->audio.text = text[3];
    j->in = av_frame_alloc();
    j->before = av_frame_alloc();
    j->late = av_frame_alloc();
    j->late_us = j->lost_us = j->near_us = INT64_MIN;
    j->out = av_frame_alloc();
    j->shaped = av_frame_alloc();
    j->close_us = INT64_MAX;
    j->held = av_frame_alloc();
    j->beside = av_frame_alloc();
    j->above = av_frame_alloc();
    j->hold = INT64_MAX;
    j->sound = av_frame_alloc();
    j->w = calloc(1, sizeof(*j->w));
    int first_input = (int)j->parts[6];
    char *in_url = file_url(text[first_input == 0 ? 0 : 3 + first_input]);
    char *out_url = file_url(text[1]);
    int32_t st = j->in == NULL || j->before == NULL || j->late == NULL || j->out == NULL || j->shaped == NULL || j->held == NULL || j->beside == NULL || j->above == NULL || j->sound == NULL ||
                         j->w == NULL || in_url == NULL || out_url == NULL
                     ? PION_FFMPEG_E_NOMEM
                     : 0;
    if (st == 0) {
        st = open_file(j, first_input);
    }
    int has_audio = st == 0 && j->r->audio[0].index >= 0;
    if (st == 0 && j->joined) {
        has_audio = cfg[PION_FFMPEG_JCFG_AUDIO] != 0;
        j->first_sound = av_frame_alloc();
        if (j->first_sound == NULL) {
            st = PION_FFMPEG_E_NOMEM;
        } else {
            j->first_sound->format = AV_SAMPLE_FMT_FLTP;
            j->first_sound->sample_rate = PION_FFMPEG_JOB_SOUND_RATE;
            av_channel_layout_default(&j->first_sound->ch_layout, 2);
        }
    }
    j->sounds = has_audio;
    j->encode_audio = !j->preview && cfg[PION_FFMPEG_JCFG_ENCODE_AUDIO] != 0 && (has_audio || j->mix);
    j->audio_padding = j->encode_audio ? (int)cfg[PION_FFMPEG_JCFG_AUDIO_PADDING] : 0;
    j->out_audio_dts = AV_NOPTS_VALUE;
    if (st == 0) {
        int64_t wcfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0};
        if (j->video_index >= 0 && j->copy.mode == 0) {
            wcfg[PION_FFMPEG_WCFG_VIDEO] = 1;
            wcfg[PION_FFMPEG_WCFG_WIDTH] = cfg[PION_FFMPEG_JCFG_WIDTH];
            wcfg[PION_FFMPEG_WCFG_HEIGHT] = cfg[PION_FFMPEG_JCFG_HEIGHT];
            wcfg[PION_FFMPEG_WCFG_FPS_NUM] = cfg[PION_FFMPEG_JCFG_FPS_NUM];
            wcfg[PION_FFMPEG_WCFG_FPS_DEN] = cfg[PION_FFMPEG_JCFG_FPS_DEN];
            wcfg[PION_FFMPEG_WCFG_VBITRATE] = cfg[PION_FFMPEG_JCFG_VBITRATE];
        }
        if (has_audio || j->mix) {
            const AVCodecContext *a = j->r->audio[0].ctx;
            int64_t *track = wcfg + PION_FFMPEG_WCFG_CELLS;
            wcfg[PION_FFMPEG_WCFG_TRACKS] = 1;
            track[PION_FFMPEG_ACFG_RATE] = a == NULL || j->joined || j->mix || j->encode_audio ? PION_FFMPEG_JOB_SOUND_RATE : a->sample_rate;
            track[PION_FFMPEG_ACFG_CHANNELS] = a == NULL || j->joined || j->mix || j->encode_audio || a->ch_layout.nb_channels > 2 ? 2 : a->ch_layout.nb_channels;
            track[PION_FFMPEG_ACFG_BITRATE] = cfg[PION_FFMPEG_JCFG_ABITRATE];
        }
        wcfg[PION_FFMPEG_WCFG_THREADS] = cfg[PION_FFMPEG_JCFG_THREADS];
        st = j->copy.mode != 0 && !has_audio && !j->mix ? 0 : check_writer_cfg(wcfg);
        if (st == 0 && j->copy.mode == 0 && j->video_index >= 0 && ((wcfg[PION_FFMPEG_WCFG_WIDTH] | wcfg[PION_FFMPEG_WCFG_HEIGHT]) & 1) != 0) {
            st = PION_FFMPEG_E_BAD_ARG; // the pictures are yuv420p
        }
        if (st == 0 && j->copy.mode == 0 && j->video_index >= 0) {
            j->fps = (AVRational){(int)wcfg[PION_FFMPEG_WCFG_FPS_NUM], (int)wcfg[PION_FFMPEG_WCFG_FPS_DEN]};
            j->width = (int)wcfg[PION_FFMPEG_WCFG_WIDTH];
            j->height = (int)wcfg[PION_FFMPEG_WCFG_HEIGHT];
            // An encoder of FFmpeg's says by itself which matrix it is, by the height, unless the caller chose it.
            int64_t enc_mode = cfg[PION_FFMPEG_JCFG_ENCODE] & 3;
            j->force_matrix = enc_mode == 2 || enc_mode == 3;
            j->bt709 = enc_mode == 2 ? 0
                     : enc_mode == 3 ? 1
                     : (j->joined && j->encode) || matrix_or_default(AVCOL_SPC_UNSPECIFIED, (int)wcfg[PION_FFMPEG_WCFG_HEIGHT]) == AVCOL_SPC_BT709;
        }
        if (st == 0 && j->copy.mode != 0) {
            st = j->preview || j->video_index < 0 ? PION_FFMPEG_E_BAD_ARG : start_copy(j, in_url, out_url, wcfg);
        } else if (st == 0 && j->preview) {
            st = j->encode ? 0 : PION_FFMPEG_E_BAD_ARG;
        } else if (st == 0 && j->encode && j->video_index >= 0) {
            st = start_outside(j, out_url, wcfg, j->r->fmt->streams[j->video_index]->codecpar, j->joined);
            j->out_video = st == 0 ? j->w->fmt->streams[0] : NULL;
        } else if (st == 0 && j->encode_audio) {
            st = start_with_outside_audio(j, out_url, wcfg);
        } else if (st == 0) {
            static const int64_t none[PION_FFMPEG_MCFG_CELLS] = {0};
            const about_t plain = {.cells = none};
            st = writer_start(j->w, out_url, "mp4\0\0mpeg4\0yuv420p\0\0aac\0", wcfg, &plain);
        }
    }
    if (st == 0) {
        j->video.done = j->video_index < 0 || j->draw_outside;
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
        if (p[0] < -PION_FFMPEG_JOB_MOST_BEFORE_US || p[1] <= p[0] || p[1] > INT64_MAX / 64 / n || p[2] < PION_FFMPEG_JOB_MIN_SPEED ||
            p[2] > PION_FFMPEG_JOB_MAX_SPEED || p[6] < 0 || p[6] >= j->n_inputs || p[4] < 0 || p[4] >= n_texts - own || p[5] < 0 || p[5] >= n_texts - own ||
            p[7] < 0 || p[7] >= n_texts - own || p[10] < 0 || p[10] >= n_texts - own || p[8] < p[0] || p[8] > INT64_MAX / 64 / n || p[9] < -PION_FFMPEG_JOB_MOST_BEFORE_US || p[9] > INT64_MAX / 64 / n) {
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
    chain_reset(&j->part_view);
    chain_reset(&j->part_colours);
    j->part_video.text = NULL;
    j->part_view.text = NULL;
    j->part_colours.text = NULL;
    j->filtering = -1;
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
    web_clear_why();
    if (cfg == NULL || cfg[PION_FFMPEG_JCFG_THREADS] < 0 || cfg[PION_FFMPEG_JCFG_THREADS] > 1024 ||
        cfg[PION_FFMPEG_JCFG_INPUTS] < 0 || cfg[PION_FFMPEG_JCFG_INPUTS] > PION_FFMPEG_JOB_MAX_PARTS) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    default_log_level();
    job_t *j = calloc(1, sizeof(*j));
    if (j == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    j->n_inputs = cfg[PION_FFMPEG_JCFG_INPUTS] > 0 ? (int)cfg[PION_FFMPEG_JCFG_INPUTS] : 1;
    j->inputs = calloc((size_t)j->n_inputs, sizeof(*j->inputs));
    j->holes.calm_us = malloc((size_t)j->n_inputs * sizeof(*j->holes.calm_us));
    for (int i = 0; j->holes.calm_us != NULL && i < j->n_inputs; i++) {
        j->holes.calm_us[i] = HOLE_CALM_US; // nothing speaks against it yet
    }
    int32_t st = j->inputs == NULL || j->holes.calm_us == NULL ? PION_FFMPEG_E_NOMEM : set_work(j, texts, texts_len, 3 + j->n_inputs, parts, n_parts);
    if (st == 0 && j->texts[0][0] == 0) {
        st = PION_FFMPEG_E_BAD_ARG; // no input
    }
    for (int i = 1; st == 0 && i < j->n_inputs; i++) {
        if (j->texts[3 + i][0] == 0) {
            st = PION_FFMPEG_E_BAD_ARG;
        }
    }
    int64_t copy = cfg[PION_FFMPEG_JCFG_COPY];
    int64_t copy_mode = copy & 3;
    int copy_smart = (copy & PION_FFMPEG_JOB_COPY_SMART_VIDEO) != 0;
    int encode_audio = cfg[PION_FFMPEG_JCFG_ENCODE_AUDIO] != 0;
    int64_t audio_padding = cfg[PION_FFMPEG_JCFG_AUDIO_PADDING];
    int is_preview = st == 0 && j->texts[1][0] == 0;
    if ((cfg[PION_FFMPEG_JCFG_INPUTS] > 0 && cfg[PION_FFMPEG_JCFG_VIDEO] == 0 && !is_preview) ||
        copy < 0 || (copy & ~(int64_t)(3 | PION_FFMPEG_JOB_COPY_SMART_VIDEO)) != 0 ||
        (copy_smart && copy_mode != PION_FFMPEG_JOB_COPY_PICTURES && copy_mode != PION_FFMPEG_JOB_COPY_PARTS) ||
        (copy_mode == PION_FFMPEG_JOB_COPY_ALL && (n_parts != 1 || j->n_inputs != 1)) ||
        audio_padding < 0 || audio_padding > PION_FFMPEG_JOB_SOUND_RATE ||
        (encode_audio && (is_preview || copy_mode == PION_FFMPEG_JOB_COPY_ALL || copy_mode == PION_FFMPEG_JOB_COPY_PARTS)) ||
        (cfg[PION_FFMPEG_JCFG_MIX] != 0 && (copy_mode == PION_FFMPEG_JOB_COPY_ALL || copy_mode == PION_FFMPEG_JOB_COPY_PARTS))) {
        st = st != 0 ? st : PION_FFMPEG_E_BAD_ARG;
    }
    for (int i = 0; st == 0 && copy_mode != 0 && i < n_parts; i++) {
        if (parts[(size_t)i * PION_FFMPEG_PART_CELLS + 2] != 1000000 &&
            !(copy_mode == PION_FFMPEG_JOB_COPY_PICTURES && copy_smart)) {
            st = PION_FFMPEG_E_BAD_ARG;
        }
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
    web_clear_why();
    ENTER_JOB(j)
    if (!j->preview || j->sounds || j->n_inputs != 1 || j->overlays != NULL || j->coming != NULL) { // whose times are those of the parts before
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    int32_t st = set_work(j, texts, texts_len, 1, parts, n_parts);
    if (st != 0) {
        return leave(s, st);
    }
    j->video.text = j->texts[0];
    chain_reset(&j->video);
    while (j->shown != NULL) {
        drop_shown(j);
    }
    j->close_us = INT64_MAX;
    free(j->pieces); // which were those of the frames before
    j->pieces = NULL;
    j->n_pieces = 0;
    j->n_filtered = j->left_from = j->left_until = 0;
    av_packet_unref(j->r->pkt);
    av_frame_unref(j->in);
    av_frame_unref(j->before);
    av_frame_unref(j->late);
    if (j->newest != NULL) {
        av_frame_unref(j->newest);
    }
    av_frame_unref(j->out);
    av_frame_unref(j->held);
    av_frame_unref(j->beside);
    av_frame_unref(j->above);
    j->is_covered = 0;
    j->hold = INT64_MAX;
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

int32_t pion_ffmpeg_web_job_views(int64_t h, const double *views, int32_t n, int64_t later_us) {
    if (views == NULL || n <= 0 || later_us < 0 || later_us > 1000000) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    if (j->video_index < 0 || j->copy.mode != 0 || j->pieces != NULL || j->video.graph != NULL) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    piece_t *pieces = calloc((size_t)n, sizeof(*pieces));
    if (pieces == NULL) {
        return leave(s, PION_FFMPEG_E_NOMEM);
    }
    double at = 0;
    for (int i = 0; i < n; i++) {
        const double *v = views + (size_t)i * PION_FFMPEG_VIEW_CELLS;
        const double most = 1 + 1e-9; // as sums of shares are
        const int counts = v[0] >= at && v[1] > v[0] && v[1] <= 1e12 && v[0] == floor(v[0]) && v[1] == floor(v[1]);
        const piece_t p = {.at = {v[2], v[3], v[4], v[5]}, .on = {v[6], v[7], v[8], v[9]}};
        int is_good = counts;
        if (p.on.width == 0) {
            is_good = is_good && p.at.x >= 0 && p.at.y >= 0 && p.at.width >= VIEW_LEAST && p.at.x + p.at.width <= most && p.at.y + p.at.width <= most;
        } else {
            is_good = is_good && p.at.width > 0 && p.at.height > 0 && p.on.width > 0 && p.on.height > 0;
            for (int k = 2; k < PION_FFMPEG_VIEW_CELLS; k++) {
                is_good = is_good && fabs(v[k]) <= 1e9;
            }
        }
        if (!is_good) { // nor what is no number
            free(pieces);
            return leave(s, PION_FFMPEG_E_BAD_ARG);
        }
        pieces[i] = p;
        pieces[i].first = (int64_t)v[0];
        pieces[i].end = (int64_t)v[1];
        at = v[1];
    }
    j->pieces = pieces;
    j->n_pieces = n;
    j->later_us = later_us;
    return leave(s, 0);
}

int32_t pion_ffmpeg_web_job_hide(int64_t h, const double *covers, int32_t n) {
    if (n < 0 || (covers == NULL && n > 0)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    if (j->video_index < 0 || j->copy.mode != 0 || j->video.graph != NULL) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    if (j->newest == NULL && (j->newest = av_frame_alloc()) == NULL) {
        return leave(s, PION_FFMPEG_E_NOMEM);
    }
    return leave(s, hider_read(&j->hider, covers, n, j->n_inputs));
}

int32_t pion_ffmpeg_web_job_pass(int64_t h, int64_t next_us) {
    ENTER_JOB(j)
    if (j->video_index < 0 || !j->decode) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    const int rc = pass_video(j, clamp_us(next_us));
    return leave(s, rc < 0 ? rc : 0);
}

int64_t pion_ffmpeg_web_job_after(int64_t h, int64_t us) {
    ENTER_JOB(j)
    const int64_t next_us = next_after(j, us);
    release(s);
    return next_us;
}

int32_t pion_ffmpeg_web_job_waiting(int64_t h) {
    ENTER_JOB(j)
    int n = 0;
    for (const shown_t *one = j->shown; one != NULL; one = one->after) {
        n += one->next < one->end;
    }
    return leave(s, n);
}

int32_t pion_ffmpeg_web_job_step(int64_t h, int32_t for_sound, int64_t *info) {
    web_clear_why();
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    info[0] = 0;
    int rc = PION_FFMPEG_JOB_MORE;
    if (j->copy.mode != 0) {
        int packets = 0;
        int64_t bytes = 0;
        // Keep batches bounded when the caller pulls PCM for mixing or external AAC encoding so
        // decoded audio stays small and interleaves tightly with copied video packets.
        const int max_packets = j->mix || j->encode_audio ? 64 : 512;
        const int64_t max_bytes = j->mix || j->encode_audio ? (INT64_C(1) << 20) : (INT64_C(4) << 20);
        while (rc == PION_FFMPEG_JOB_MORE && packets < max_packets && bytes < max_bytes) {
            j->copy.last_pkt_bytes = 0;
            rc = job_step(j, 0, info);
            if (rc == PION_FFMPEG_JOB_PART) {
                if (j->copy.smart_video && !goes_on(j, j->part + 1)) {
                    break;
                }
                rc = job_step(j, 0, info);
            }
            packets++;
            bytes += j->copy.last_pkt_bytes;
        }
    } else {
        rc = job_step(j, for_sound, info);
    }
    // Where one of the two stopped earlier, that is how far there is all.
    int64_t a = j->read_us[0], b = j->read_us[1];
    info[6] = a < 0 && b < 0 ? PION_FFMPEG_UNKNOWN : a < 0 ? b : b < 0 ? a : FFMIN(a, b);
    return leave(s, rc);
}

int32_t pion_ffmpeg_web_job_cut(int64_t h, int32_t index, int64_t from_us, int64_t until_us) {
    ENTER_JOB(j)
    // After JOB_PART the caller is already on the next part. It may prepare
    // another before job_step advances ours. Only unopened parts can change.
    if (index <= j->part || index >= j->n_parts || j->copy.mode != 0) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    int64_t *p = j->parts + (size_t)index * PION_FFMPEG_PART_CELLS;
    if (from_us < p[8] || until_us > p[9] || from_us > until_us) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    p[8] = from_us;
    p[9] = until_us;
    return leave(s, 0);
}

int64_t pion_ffmpeg_web_job_hurry(int64_t h, int64_t late_us, int64_t lost_us, int64_t near_us, int64_t cost_us, int32_t skip) {
    ENTER_JOB(j)
    if (!j->preview || cost_us < 0 || cost_us > MOST_COST_US) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    if (j->decode && !skip && near_us != INT64_MIN) {
        const int64_t us = queued_key(j, near_us);
        leave(s, 0);
        return us;
    }
    int64_t left_us = j->left_us;
    j->left_us = 0;
    j->late_us = late_us;
    j->lost_us = FFMIN(lost_us, FAR_US);
    j->near_us = near_us;
    j->cost_us = cost_us;
    if (skip && j->decode) {
        j->pushed = 1; // the first that comes from the caller's decoder is not the first of all
    } else if (skip && j->audio_over && j->part + 1 < j->n_parts) {
        j->skip |= SKIP_TO_KEY;
    }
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
    if (j->video_index < 0 || !j->decode || j->copy.mode != 0) {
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
// each four pixels. `is_studio`: black is 16 in there and white 235, since it was made of studio range as if that were full.
// `is_short_of_blue`: it is as libyuv makes it, which takes 2 for the 2.112 of BT.709's blue (and for the 2.018 of BT.601's).
static int yuv_of(const AVFrame *rgb, int red_first, enum AVColorSpace matrix, int is_studio, int is_short_of_blue, AVFrame **out) {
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
    // How many times as far from the light as it is here the blue was. Red and green are right, so the light is known all
    // the same: `lr` and `lb` are what red and blue as they are here add to it.
    const double far = is_short_of_blue ? (1 - kb) * 255 / 224 : 1;
    const double lr = kr / (1 + kb * (far - 1));
    const double lb = kb * far / (1 + kb * (far - 1));
    const double light = (is_studio ? 1 : 219.0 / 255) * 65536;
    const double colour = is_studio ? 32767 : 224.0 / 255 * 65536 / 2; // with half of 65536 the bluest blue would come to 256
    const int32_t black = is_studio ? 0 : 16 << 16;
    const int32_t yr = (int32_t)lrint(lr * light);
    const int32_t yb = (int32_t)lrint(lb * light);
    const int32_t yg = (int32_t)lrint(light) - yr - yb;
    const int32_t ub = (int32_t)lrint(far * (1 - lb) / (1 - kb) * colour);
    const int32_t ur = (int32_t)lrint(-far * lr / (1 - kb) * colour);
    const int32_t vr = (int32_t)lrint((1 - lr) / (1 - kr) * colour);
    const int32_t vb = (int32_t)lrint(-lb / (1 - kr) * colour);
    const int32_t y0 = red_first ? yr : yb;
    const int32_t y2 = red_first ? yb : yr;
    const int32_t u0 = red_first ? ur : ub;
    const int32_t u2 = red_first ? ub : ur;
    const int32_t v0 = red_first ? vr : vb;
    const int32_t v2 = red_first ? vb : vr;
    const int32_t c1 = -ub - ur;
    const int32_t d1 = -vr - vb;
    const int w = f->width;
    for (int y = 0; y < f->height; y++) {
        const uint8_t *restrict in = rgb->data[0] + (ptrdiff_t)y * rgb->linesize[0];
        uint8_t *restrict to = f->data[0] + (ptrdiff_t)y * f->linesize[0];
        for (int x = 0; x < w; x++) {
            to[x] = (uint8_t)((in[x * 4] * y0 + in[x * 4 + 1] * yg + in[x * 4 + 2] * y2 + black + 32768) >> 16);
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
                                 int32_t primaries, int32_t transfer, int32_t short_of_blue) {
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
        int made = yuv_of(j->in, red_first, matrix, !full, full && short_of_blue, &yuv);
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
    int rc = come_video(j, j->in, clamp_us(pts_us), clamp_us(dur_us));
    av_frame_unref(j->in);
    return leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_job_push_end(int64_t h) {
    ENTER_JOB(j)
    if (j->copy.mode != 0) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    if (j->draw_outside) {
        return leave(s, 0);
    }
    int rc = pass_last(j);
    if (rc >= 0) {
        rc = show_before(j);
    }
    if (rc >= 0) {
        rc = end_video(j, part_end(j));
    }
    if (rc >= 0) {
        rc = drain_video(j);
    }
    return leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_job_overlay(int64_t h, const uint8_t *rgba, int32_t width, int32_t height, const double *poses, int32_t n,
                                    int64_t from_us, int64_t until_us) {
    ENTER_JOB(j)
    // The pictures of a preview keep the matrix of their file, which is known too late for this, but for joined ones.
    const int can = j->video_index >= 0 && j->copy.mode == 0 && (!j->preview || j->joined || j->force_matrix);
    overlay_t *o = NULL;
    const int rc = can ? overlay_new(&o, rgba, width, height, poses, n, from_us, until_us) : PION_FFMPEG_E_BAD_ARG;
    if (rc < 0) {
        return leave(s, rc);
    }
    o->nth = j->n_overlays++;
    overlay_wait(j, o);
    return leave(s, 0);
}

int32_t pion_ffmpeg_web_job_pull(int64_t h, int64_t due, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    av_frame_unref(j->out);
    j->due = j->preview ? due : 0;
    int rc = j->encode ? pull_video(j) : PION_FFMPEG_E_BAD_ARG;
    if (rc == 1) {
        j->video_frames_in++;
        for (int i = 0; i < 3; i++) {
            info[i * 2] = (int64_t)(uintptr_t)j->out->data[i];
            info[i * 2 + 1] = j->out->linesize[i];
        }
        info[6] = number_shown(j, j->out);
        info[7] = j->out->colorspace;
        info[8] = j->n_filtered > j->left_from && j->n_filtered <= j->left_until;
    }
    return leave(s, rc);
}

int32_t pion_ffmpeg_web_job_pull_sound(int64_t h, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    av_frame_unref(j->sound);
    int rc = j->preview || j->mix || j->encode_audio ? chain_pull(&j->audio, j->sound) : PION_FFMPEG_E_BAD_ARG;
    if (rc == 1) {
        info[0] = (int64_t)(uintptr_t)j->sound->data[0];
        info[1] = (int64_t)(uintptr_t)j->sound->data[1];
        info[2] = j->sound->nb_samples;
        info[3] = j->sound->ch_layout.nb_channels;
    }
    return leave(s, rc);
}

int32_t pion_ffmpeg_web_job_push_sound(int64_t h, const float *samples, int32_t n) {
    if (samples == NULL || n <= 0 || n > PION_FFMPEG_JOB_SOUND_RATE) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    encoder_t *e = &j->w->audio[0];
    if (!j->mix || j->encode_audio || e->ctx == NULL || e->ctx->sample_fmt != AV_SAMPLE_FMT_FLTP ||
        e->ctx->sample_rate != PION_FFMPEG_JOB_SOUND_RATE) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    void *sides[2] = {(void *)(uintptr_t)samples, (void *)(uintptr_t)(samples + n)};
    int put = av_audio_fifo_write(e->fifo, sides, n);
    int rc = put < 0 ? put : put < n ? AVERROR(ENOMEM) : drain_fifo(j->w, e, 0);
    return leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_job_audio_packet(int64_t h, const uint8_t *data, int64_t len, int64_t pts_samples,
                                         int32_t dur_samples) {
    if (data == NULL || len <= 0 || len > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
        pts_samples < -(int64_t)PION_FFMPEG_JOB_SOUND_RATE || pts_samples > INT64_MAX / 2 ||
        dur_samples <= 0 || dur_samples > 4096) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    if (j->out_audio == NULL) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    AVPacket *p = j->w->pkt;
    AVRational sound_tb = (AVRational){1, PION_FFMPEG_JOB_SOUND_RATE};
    int rc = av_new_packet(p, (int)len);
    if (rc >= 0) {
        memcpy(p->data, data, (size_t)len);
        p->pts = pts_samples;
        p->dts = pts_samples;
        p->duration = dur_samples;
        p->flags = AV_PKT_FLAG_KEY;
        p->stream_index = j->out_audio->index;
        av_packet_rescale_ts(p, sound_tb, j->out_audio->time_base);
        if (j->out_audio_dts != AV_NOPTS_VALUE && p->dts <= j->out_audio_dts) {
            av_packet_unref(p);
            return leave(s, PION_FFMPEG_E_BAD_ARG);
        }
        j->out_audio_dts = p->dts;
        if (j->video_index < 0) {
            moved(j, pts_samples + dur_samples, sound_tb);
        }
        rc = av_interleaved_write_frame(j->w->fmt, p);
        if (rc >= 0) {
            j->audio_packets_written++;
        }
    }
    return leave(s, rc < 0 ? rc : 0);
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
        rc = smart_patch_packet_sps(&j->copy, p);
        rc = rc < 0 ? rc : av_interleaved_write_frame(j->w->fmt, p);
        av_packet_unref(p); // the muxer empties only what it gets
        if (rc >= 0) {
            j->video_packets_written++;
        }
    }
    return leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_job_copy_window(int64_t h, int64_t copy_start_us, int64_t copy_end_us) {
    if (copy_start_us < 0 || copy_end_us < 0 || copy_start_us > FAR_US / 2 || copy_end_us > FAR_US / 2) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    if (!j->copy.smart_video || j->over) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    if (j->ended) {
        free(j->copy.pending_win_starts);
        free(j->copy.pending_win_ends);
        j->copy.pending_win_starts = NULL;
        j->copy.pending_win_ends = NULL;
        j->copy.pending_n_wins = 0;
        j->copy.pending_window = 1;
        j->copy.pending_copy_start_us = copy_start_us;
        j->copy.pending_copy_end_us = copy_end_us;
    } else {
        apply_copy_window(j, copy_start_us, copy_end_us);
        if (copied_all(j)) {
            j->video_over = 1;
        }
    }
    return leave(s, 0);
}

int32_t pion_ffmpeg_web_job_copy_windows(int64_t h, const int64_t *pairs, int32_t count) {
    if (count < 0 || count > PION_FFMPEG_JOB_MAX_PARTS || (count > 0 && pairs == NULL)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    for (int i = 0; i < count; i++) {
        int64_t a = pairs[(size_t)i * 2];
        int64_t b = pairs[(size_t)i * 2 + 1];
        if (a < 0 || b <= a || b > FAR_US / 2 || (i > 0 && a < pairs[(size_t)(i - 1) * 2 + 1])) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    ENTER_JOB(j)
    if (!j->copy.smart_video || j->over) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    int64_t *starts = NULL;
    int64_t *ends = NULL;
    if (count > 0) {
        starts = malloc((size_t)count * sizeof(*starts));
        ends = malloc((size_t)count * sizeof(*ends));
        if (starts == NULL || ends == NULL) {
            free(starts);
            free(ends);
            return leave(s, PION_FFMPEG_E_NOMEM);
        }
        for (int i = 0; i < count; i++) {
            starts[i] = pairs[(size_t)i * 2];
            ends[i] = pairs[(size_t)i * 2 + 1];
        }
    }
    if (j->ended) {
        free(j->copy.pending_win_starts);
        free(j->copy.pending_win_ends);
        j->copy.pending_win_starts = starts;
        j->copy.pending_win_ends = ends;
        j->copy.pending_n_wins = count;
        j->copy.pending_window = 1;
        j->copy.patch_mode = 1;
    } else {
        j->copy.patch_mode = 1;
        apply_copy_windows_owned(j, starts, ends, count);
        if (copied_all(j)) {
            j->video_over = 1;
        }
    }
    return leave(s, 0);
}

int32_t pion_ffmpeg_web_job_patch_audio_limit(int64_t h, int64_t limit_us) {
    if (limit_us > FAR_US / 2) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    if (!j->copy.smart_video || j->over) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    j->copy.patch_audio_limit_us = limit_us < 0 ? AV_NOPTS_VALUE : limit_us;
    return leave(s, 0);
}

int32_t pion_ffmpeg_web_job_bridge_packet(int64_t h, const uint8_t *data, int64_t len, int64_t pts_us,
                                          int64_t dur_us, int32_t key) {
    web_clear_why();
    if (data == NULL || len <= 0 || len > INT32_MAX - AV_INPUT_BUFFER_PADDING_SIZE || pts_us < 0 ||
        pts_us > FAR_US / 2 || dur_us < 0 || dur_us > FAR_US / 2) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    ENTER_JOB(j)
    copied_t *c = &j->copy;
    if (!c->smart_video || c->video == NULL) {
        return leave(s, PION_FFMPEG_E_BAD_ARG);
    }
    uint8_t *converted = NULL;
    uint8_t *bridge_ed = NULL;
    int payload_len = 0;
    int bridge_ed_len = 0;
    int has_vps = 0, has_sps = 0, has_pps = 0, has_idr = 0;
    int rc = smart_convert_bridge_packet(c, data, (int)len, &converted, &payload_len,
                                         key != 0 ? &bridge_ed : NULL, key != 0 ? &bridge_ed_len : NULL,
                                         &has_vps, &has_sps, &has_pps, &has_idr);
    const uint8_t *payload = converted;
    if (rc >= 0 && key != 0 && (!has_vps || !has_sps || !has_pps || !has_idr)) {
        rc = AVERROR_INVALIDDATA;
    }
    if (rc >= 0) {
        AVPacket *p = j->w->pkt;
        rc = av_new_packet(p, payload_len);
        if (rc >= 0) {
            memcpy(p->data, payload, (size_t)payload_len);
            AVRational tb = c->video->time_base;
            p->pts = av_rescale_q(pts_us, US, tb);
            p->dts = p->pts - c->bridge_dts_shift;
            p->duration = av_rescale_q(dur_us, US, tb);
            if (p->duration <= 0) {
                p->duration = 1;
            }
            p->flags = key != 0 ? AV_PKT_FLAG_KEY : 0;
            if (key != 0 && bridge_ed != NULL && bridge_ed_len > 0) {
                rc = smart_attach_hevc_ed_if_changed(c, p, bridge_ed, bridge_ed_len);
            }
            if (rc >= 0) {
                rc = put_copied(j, c->video, p, &c->video_dts);
            } else {
                av_packet_unref(p);
            }
            if (rc >= 0) {
                c->bridge_packets_written++;
            }
        }
    }
    free(bridge_ed);
    free(converted);
    return leave(s, rc < 0 ? rc : 0);
}

int32_t pion_ffmpeg_web_job_video_frames(int64_t h, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_JOB);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const job_t *j = s->obj;
    if (j->failed) {
        release(s);
        return PION_FFMPEG_E_STATE;
    }
    if (j->copy.mode != 0 && j->copy.video != NULL) {
        info[0] = j->copy.bridge_packets_written;
        info[1] = j->copy.copied_packets_written;
        info[2] = j->copy.video->nb_frames;
    } else if (j->out_video != NULL) {
        info[0] = 0;
        info[1] = j->video_frames_in;
        info[2] = j->out_video->nb_frames;
    } else if (j->w != NULL && j->w->video.st != NULL) {
        info[0] = 0;
        info[1] = j->video_frames_in;
        info[2] = j->w->video.st->nb_frames;
    } else {
        info[0] = 0;
        info[1] = 0;
        info[2] = 0;
    }
    release(s);
    return 0;
}

int32_t pion_ffmpeg_web_job_sound_copied(int64_t h) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_JOB);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const job_t *j = s->obj;
    int32_t copied = j->copy.audio != NULL ? 1 : 0;
    release(s);
    return copied;
}

// What `side` pulled last, or NULL without one. The jobs are never held at once.
static int32_t pulled_of(int64_t side, AVFrame **out) {
    *out = NULL;
    if (side == 0) {
        return 0;
    }
    pion_ffmpeg_slot_t *of = acquire(side, PION_FFMPEG_SLOT_JOB);
    if (of == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const AVFrame *f = ((job_t *)of->obj)->out;
    const int is_there = f != NULL && f->buf[0] != NULL;
    *out = is_there ? av_frame_clone(f) : NULL;
    release(of);
    return *out != NULL ? 0 : is_there ? PION_FFMPEG_E_NOMEM : PION_FFMPEG_E_BAD_ARG;
}

// The job that is to have `other`, which is let go of where there is none.
static int32_t acquire_for(int64_t h, AVFrame **other, pion_ffmpeg_slot_t **s) {
    *s = acquire(h, PION_FFMPEG_SLOT_JOB);
    const job_t *j = *s != NULL ? (*s)->obj : NULL;
    if (j != NULL && !j->failed && !j->finished) {
        return 0;
    }
    av_frame_free(other);
    if (*s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    release(*s);
    return PION_FFMPEG_E_STATE;
}

static void take_over(AVFrame *to, AVFrame **other) {
    if (*other != NULL) {
        av_frame_unref(to);
        av_frame_move_ref(to, *other);
        av_frame_free(other);
    }
}

int32_t pion_ffmpeg_web_job_cover(int64_t h, int64_t side, const int64_t *cells) {
    AVFrame *other;
    pion_ffmpeg_slot_t *s;
    int32_t st = pulled_of(side, &other);
    if (st == 0) {
        st = acquire_for(h, &other, &s);
    }
    if (st != 0) {
        return st;
    }
    job_t *j = s->obj;
    take_over(j->above, &other);
    int rc = 0;
    if (cells != NULL) {
        const int64_t *place = cells + PION_FFMPEG_COVER_PLACE_X;
        const int is_whole = (place[0] | place[1] | place[2] | place[3]) == 0;
        const int64_t shorter = FFMIN(cells[PION_FFMPEG_COVER_WIDTH], cells[PION_FFMPEG_COVER_HEIGHT]);
        const int64_t round = is_whole ? shorter * 128 : FFMIN(place[2], place[3]) / 512 + 1; // both numbers are rounded there
        const int64_t max[PION_FFMPEG_COVER_PLACE_X] = {65535, 65535, 65535, 65535, round, 255, 65536};
        for (int i = 0; i < PION_FFMPEG_COVER_PLACE_X; i++) {
            rc = cells[i] < 0 || cells[i] > max[i] || (i <= PION_FFMPEG_COVER_HEIGHT && (cells[i] & 1) != 0) ? PION_FFMPEG_E_BAD_ARG : rc;
        }
        for (int i = 0; i < 4 && !is_whole; i++) {
            const int64_t most = (int64_t)1 << 40;
            rc = place[i] > most || place[i] < (i < 2 ? -most : 1) ? PION_FFMPEG_E_BAD_ARG : rc;
        }
        if (shorter == 0 || j->above->buf[0] == NULL || j->held->buf[0] == NULL || j->is_ready) {
            rc = PION_FFMPEG_E_BAD_ARG;
        }
        if (rc >= 0) {
            memcpy(j->cover, cells, sizeof(j->cover));
            j->is_covered = 1;
        }
    }
    return leave(s, rc);
}

int32_t pion_ffmpeg_web_job_join(int64_t h, int64_t side, const int64_t *cells) {
    AVFrame *other;
    pion_ffmpeg_slot_t *s;
    int32_t st = pulled_of(side, &other);
    if (st == 0) {
        st = acquire_for(h, &other, &s);
    }
    if (st != 0) {
        return st;
    }
    job_t *j = s->obj;
    take_over(j->beside, &other);
    int rc = 0;
    if (cells != NULL) {
        const int64_t kind = cells[PION_FFMPEG_JOIN_KIND];
        const int waits = j->held->buf[0] != NULL && !j->is_ready;
        const int64_t max[PION_FFMPEG_JOIN_CELLS] = {INT64_MAX, PION_FFMPEG_JOIN_WIPE, 1, 256, 65535, 3, 235};
        for (int i = 0; i < PION_FFMPEG_JOIN_CELLS; i++) {
            rc = cells[i] < 0 || cells[i] > max[i] || (i == PION_FFMPEG_JOIN_EDGE && (cells[i] & 1) != 0) ? PION_FFMPEG_E_BAD_ARG : rc;
        }
        if (j->copy.mode != 0 || j->video_index < 0 || (kind != PION_FFMPEG_JOIN_NONE && !waits)) {
            rc = PION_FFMPEG_E_BAD_ARG;
        }
        if (rc >= 0 && kind != PION_FFMPEG_JOIN_NONE) {
            rc = join_held(j, cells);
        }
        if (rc >= 0 && j->is_covered) {
            rc = cover_held(j);
        } else {
            av_frame_unref(j->above);
        }
        j->is_covered = 0;
        if (rc >= 0) {
            // While frame after frame is joined, the next one may have to do with the same picture.
            const int64_t next = cells[PION_FFMPEG_JOIN_NEXT];
            if (kind == PION_FFMPEG_JOIN_NONE || next != j->hold + 1) {
                av_frame_unref(j->beside);
            }
            j->hold = next;
            j->is_ready = 1;
            rc = drain_video(j);
        }
    }
    return leave(s, rc < 0 ? rc : j->held->buf[0] != NULL && !j->is_ready);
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
    web_clear_why();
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
    // Permanent frame-count integrity gate: verify the muxer wrote every expected video packet before accepting output.
    if (rc >= 0) {
        if (j->copy.mode != 0 && j->copy.video != NULL) {
            int64_t expected_total = j->copy.bridge_packets_written + j->copy.copied_packets_written;
            if (j->copy.n_undated != 0 || j->copy.copied_packets_written != j->copy.copied_packets_seen ||
                expected_total <= 0 || j->copy.video->nb_frames != expected_total) {
                rc = PION_FFMPEG_E_FRAME_COUNT;
            }
        } else if (j->encode && j->out_video != NULL) {
            if ((j->draw_outside ? j->video_packets_written <= 0 : j->video_packets_written != j->video_frames_in) ||
                j->out_video->nb_frames != j->video_packets_written) {
                rc = PION_FFMPEG_E_FRAME_COUNT;
            }
        } else if (!j->encode && w->video.ctx != NULL && j->video_frames_in > 0) {
            if (w->video.st == NULL || w->video.st->nb_frames != j->video_frames_in) {
                rc = PION_FFMPEG_E_FRAME_COUNT;
            }
        }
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
        rc = read_on(r, r->pkt);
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

// How far is read for a cut. Beyond that a near one is of no use to anybody.
#define CUT_PACKETS 20000
#define CUT_BYTES   (INT64_C(64) << 20)
#define NEXT_TO     3 // no edge, but the pictures on both sides

typedef struct cut {
    reader_t *r;
    int stream;
    int64_t at_us;
    int64_t before, after; // the nearest that are possible
    int packets;
    int64_t bytes;
    int64_t decoded; // when the first picture is decoded of what begins at the cut: a start at `at_us` or else `after`, an end there or else `before`
    int64_t place;   // and where in the file that lies: no later for a start, no earlier for an end
    int64_t reached; // where the last packet lies of which the container tells it, since the reader went elsewhere
} cut_t;

// The next packet of the stream that has a picture: 1, 0 = the end or far enough, PION_FFMPEG_E_NO_TIMES.
static int next_of_cut(cut_t *c, int64_t *t, int64_t *dts) {
    reader_t *r = c->r;
    const AVStream *st = r->fmt->streams[c->stream];
    for (;;) {
        av_packet_unref(r->pkt);
        int rc = c->packets >= CUT_PACKETS || c->bytes >= CUT_BYTES ? AVERROR_EOF : next_packet(r, r->pkt);
        if (rc < 0) {
            return rc == AVERROR_EOF ? 0 : rc;
        }
        c->packets++;
        c->bytes += r->pkt->size;
        if (r->pkt->stream_index != c->stream || r->pkt->size <= 0 || is_mp4_eof_half_packet(r, r->pkt)) {
            continue;
        }
        rc = check_copied(st, r->pkt);
        if (rc == PION_FFMPEG_E_NO_TIMES || rc == AVERROR_INVALIDDATA) {
            return PION_FFMPEG_E_NO_TIMES;
        }
        *t = rel_us(r, st, r->pkt->pts);
        *dts = r->pkt->dts == AV_NOPTS_VALUE ? INT64_MIN : rel_us(r, st, r->pkt->dts);
        c->reached = r->pkt->pos >= 0 ? r->pkt->pos : c->reached;
        return 1;
    }
}

static int cut_start(cut_t *c, int first) {
    const AVCodecParameters *par = c->r->fmt->streams[c->stream]->codecpar;
    int shown = 0;  // there is a picture by then
    int hidden = 0;
    int any = 0;    // a picture was read
    int64_t from = c->at_us;
    // From one key picture before to the one before that, while they cannot be the start of anything.
    for (int64_t last = INT64_MAX; from >= 0;) {
        int64_t t = 0, dts = 0, landed = INT64_MAX;
        c->reached = -1;
        int rc = go_near(c->r, c->stream, from, PION_FFMPEG_UNKNOWN);
        while (rc >= 0 && (rc = next_of_cut(c, &t, &dts)) > 0) {
            const AVPacket *p = c->r->pkt;
            if ((p->flags & AV_PKT_FLAG_DISCARD) != 0) {
                hidden = 1;
                continue;
            }
            landed = landed == INT64_MAX && (p->flags & AV_PKT_FLAG_KEY) != 0 ? t : landed;
            shown |= t <= c->at_us + CUT_NEAR_US;
            int is_first = !any;
            any = 1;
            if (t >= last) {
                break; // from here on it was read before
            }
            if (!can_start(par, p, first)) {
                continue;
            }
            if (llabs(t - c->at_us) <= CUT_NEAR_US ||
                (is_first && t > c->at_us && ((!hidden && t <= c->at_us + CUT_LATE_US) ||
                                              first_edit_picture(c->r, p, c->at_us)))) {
                c->decoded = dts;
                c->place = c->reached;
                return PION_FFMPEG_CUT_OK;
            }
            if (t < c->at_us) {
                c->before = c->before == PION_FFMPEG_UNKNOWN || t > c->before ? t : c->before;
            } else {
                if (c->after == PION_FFMPEG_UNKNOWN || t < c->after) {
                    c->after = t;
                    c->decoded = dts;
                    c->place = c->reached;
                }
                break;
            }
        }
        if (rc < 0) {
            return rc;
        }
        if (c->before != PION_FFMPEG_UNKNOWN || landed >= last || c->packets >= CUT_PACKETS || c->bytes >= CUT_BYTES) {
            break;
        }
        last = landed;
        from = landed - 1;
    }
    if (hidden && c->before == PION_FFMPEG_UNKNOWN) {
        return PION_FFMPEG_CUT_HIDDEN;
    }
    return shown ? PION_FFMPEG_CUT_NO : PION_FFMPEG_CUT_LATE;
}

static int cut_end(cut_t *c) {
    int64_t *t = malloc(3 * CUT_PACKETS * sizeof(*t));
    if (t == NULL) {
        return AVERROR(ENOMEM);
    }
    int64_t *dts = t + CUT_PACKETS, *pos = dts + CUT_PACKETS;
    int n = 0;
    int beyond = 0;
    int64_t until = c->at_us - CUT_NEAR_US; // a picture from then on belongs to what follows
    int rc = go_near(c->r, c->stream, until, PION_FFMPEG_UNKNOWN);
    // Enough of what follows to know of each picture whether a later one is shown before it.
    while (rc >= 0 && beyond < 4 * MOST_AHEAD && (rc = next_of_cut(c, &t[n], &dts[n])) > 0) {
        beyond += dts[n] >= until;
        pos[n] = c->r->pkt->pos;
        n++;
    }
    int is_end = rc == 0 && c->packets < CUT_PACKETS && c->bytes < CUT_BYTES;
    int ok = is_end || beyond >= MOST_AHEAD;
    // Of several pictures in one packet of a transport stream only the first has a place: the others lie before the next one that has.
    for (int i = n - 2; i >= 0; i--) {
        pos[i] = pos[i] >= 0 ? pos[i] : pos[i + 1];
    }
    // The pictures so far are complete by themselves where none of the rest is shown before one of them.
    int64_t most = INT64_MIN;
    int first_out = -1;
    for (int i = 0; rc >= 0 && i < n; i++) {
        int64_t rest = INT64_MAX;
        for (int k = i; k < n && k < i + 2 * MOST_AHEAD; k++) {
            rest = t[k] < rest ? t[k] : rest;
        }
        int known = is_end || i + MOST_AHEAD < n;
        if (known && rest > most) {
            if (rest < until) {
                c->before = rest;
                c->decoded = dts[i];
                c->place = pos[i];
            } else if (c->after == PION_FFMPEG_UNKNOWN && rest > c->at_us) {
                c->after = rest;
            }
        }
        most = t[i] > most ? t[i] : most;
        if (first_out < 0 && t[i] >= until) {
            first_out = i;
        }
        ok &= !(first_out >= 0 && t[i] < until);
    }
    if (rc >= 0 && ok) {
        c->decoded = first_out < 0 ? PION_FFMPEG_UNKNOWN : dts[first_out];
        c->place = first_out < 0 ? -1 : pos[first_out];
    }
    free(t);
    if (rc < 0) {
        return rc;
    }
    return ok ? PION_FFMPEG_CUT_OK : PION_FFMPEG_CUT_NO;
}

// Goes to where all pictures shown from `at_us` on can be read. Before the first key picture FFmpeg goes nowhere in some containers, MP4 for
// one: then to that one.
static int go_next_to(const cut_t *c) {
    reader_t *r = c->r;
    int rc = go_near(r, c->stream, c->at_us - 1, PION_FFMPEG_UNKNOWN);
    const AVIndexEntry *e = NULL;
    for (int i = 0; rc < 0 && (e = avformat_index_get_entry(r->fmt->streams[c->stream], i)) != NULL; i++) {
        if ((e->flags & AVINDEX_KEYFRAME) != 0) {
            forget_end(r);
            return avformat_seek_file(r->fmt, c->stream, INT64_MIN, e->timestamp, e->timestamp, 0);
        }
    }
    return rc;
}

static void near_cut(cut_t *c, int64_t t) {
    if (t < c->at_us) {
        c->before = FFMAX(c->before, t);
    } else if (c->after == PION_FFMPEG_UNKNOWN || t < c->after) {
        c->after = t;
    }
}

// The times of the pictures next to `at_us`: 1, or 0 where they cannot be told. Reading begins with a key picture. What lies before that in
// the file or on the screen is farther from `at_us` than it, or, where the film itself begins in the middle of a group, no decoder can make
// it: then the first picture of all is that key picture.
static int cut_next_to(cut_t *c, int n, int64_t *times) {
    // Keep the latest pictures in presentation order, including the one read to know that no more
    // can be before the cut. With B pictures, several of them may be past even the next cut.
    order_t seen = {0};
    int64_t t = 0, dts = 0, first = 0;
    // Walk from the beginning on a fresh reader, or from the previous cut where its
    // saved times bracket the start of this search. Seek for a longer move.
    int resume = n > 0 && times[n] < c->at_us && times[1] >= c->at_us - AV_TIME_BASE;
    if (resume) {
        first = times[n];
        seen.n = n;
        memcpy(seen.latest, times + 1, (size_t)n * sizeof(*times));
        for (int i = 0; i < n; i++) {
            near_cut(c, seen.latest[i]);
        }
    }
    int begun = resume;
    int rc = resume || (n == 0 && c->at_us <= AV_TIME_BASE) ? 0 : go_next_to(c);
    while (rc >= 0 && (rc = next_of_cut(c, &t, &dts)) > 0) {
        // A short edit may leave only a hidden key picture, later than
        // the next edit. Until a picture is shown, keep the earliest key.
        if (!seen.n && (c->r->pkt->flags & AV_PKT_FLAG_KEY)) {
            first = begun ? FFMIN(first, t) : t;
            begun = 1;
        }
        if (begun && t >= first && !(c->r->pkt->flags & AV_PKT_FLAG_DISCARD)) {
            order_add(&seen, t);
            near_cut(c, t);
        }
        if (c->after != PION_FFMPEG_UNKNOWN && dts >= c->after) {
            break; // no picture is shown before it is decoded
        }
    }
    times[0] = seen.n;
    memcpy(times + 1, seen.latest, (size_t)seen.n * sizeof(*times));
    return rc < 0 ? rc : rc > 0 || (c->packets < CUT_PACKETS && c->bytes < CUT_BYTES);
}

static int32_t find_cut(int64_t h, int32_t index, int64_t at_us, int32_t edge, int n, int64_t *info) {
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    cut_t c = {s->obj, index, at_us, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0, 0, PION_FFMPEG_UNKNOWN, -1, -1};
    int rc = PION_FFMPEG_E_BAD_ARG;
    if (index >= 0 && (unsigned)index < c.r->fmt->nb_streams && c.r->fmt->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
        for (unsigned i = 0; i < c.r->fmt->nb_streams; i++) {
            c.r->fmt->streams[i]->discard = i == (unsigned)index ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
        }
        rc = edge == NEXT_TO ? cut_next_to(&c, n, info + 2) : edge == 0 ? cut_end(&c) : cut_start(&c, edge == 1);
        av_packet_unref(c.r->pkt);
        rc = rc != PION_FFMPEG_E_NO_TIMES ? rc : edge == NEXT_TO ? 0 : PION_FFMPEG_CUT_TIMES;
        info[0] = c.before;
        info[1] = c.after;
        if (edge != NEXT_TO) {
            info[2] = c.decoded;
            info[3] = c.place >= 0 ? c.place : PION_FFMPEG_UNKNOWN;
        }
    }
    release(s);
    return rc < 0 ? status_of(rc) : rc;
}

int32_t pion_ffmpeg_web_reader_cut(int64_t h, int32_t index, int64_t at_us, int32_t edge, int64_t *info) {
    if (info == NULL || at_us < 0 || at_us > FAR_US / 2 || edge < 0 || edge > 2) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    return find_cut(h, index, at_us, edge, -1, info);
}

int32_t pion_ffmpeg_web_reader_next_to(int64_t h, int32_t index, int64_t at_us, int32_t n, int64_t *info) {
    if (info == NULL || at_us < 0 || at_us > FAR_US / 2 || n < -1 || n > MOST_AHEAD + 1) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    return find_cut(h, index, at_us, NEXT_TO, n, info);
}

// What the tables of an MP4 may take for a packet: 4 bytes for its size, for a picture 8 for how long it stands and 8 for how much later than it was
// decoded it is shown, and 10 for its half of the 20 that it costs to go to the other stream and back (where a chunk lies, how many it has).
#define PICTURE_ROW 30
#define SOUND_ROW   14
#define AAC_MOST    768 // how many bytes a packet of AAC may have for each channel

// Whether the index of a stream has all its packets. It does so with fewer than the file has, since FFmpeg leaves out of it what an edit list hides,
// and with more, since that may show a part twice. The fragments of a film are in there as well, since FFmpeg reads what each has as it opens the
// file. Only where a table names them all (`sidx`, `mfra`) it leaves that for when somebody comes to them, and until then the index lacks them, in the
// middle too, once somebody went on to a later one. The number of packets that the head of the file names says nothing of all that.
static int has_sizes(const reader_t *r, AVStream *st) {
    return strstr(r->fmt->iformat->name, "mp4") != NULL && avformat_index_get_entries_count(st) > 0 &&
           !((const MOVContext *)r->fmt->priv_data)->frag_index.complete;
}

// As in mov_finalize_packet, composition offsets run over all samples,
// even those hidden by the edit list.
static int64_t indexed_pts(const MOVStreamContext *sc, const AVIndexEntry *e, unsigned *run, unsigned *sample) {
    if (!e || e->timestamp == AV_NOPTS_VALUE || !sc->ctts_count) {
        return e ? e->timestamp : AV_NOPTS_VALUE;
    }
    if (!sc->tts_data || *run >= sc->tts_count || !sc->tts_data[*run].count) {
        return AV_NOPTS_VALUE;
    }
    int64_t pts = av_sat_add64(e->timestamp, av_sat_add64(sc->dts_shift, sc->tts_data[*run].offset));
    if (++*sample == sc->tts_data[*run].count) {
        ++*run;
        *sample = 0;
    }
    return pts;
}

// The index is already in memory when the file is opened. Seeking to every cut instead may read an entire
// group for each, even when the only key picture in the film is its first. Keep just the presentation times.
static int indexed_pictures(const reader_t *r, AVStream *st, double **out) {
    int n = avformat_index_get_entries_count(st);
    if (!has_sizes(r, st) || ((const MOVContext *)r->fmt->priv_data)->frag_index.nb_items || n > 512 * 1024) {
        return 0;
    }
    const MOVStreamContext *sc = st->priv_data;
    if (!sc || sc->stsd_count != 1 || (sc->ctts_count && !sc->tts_data)) {
        return 0;
    }
    int64_t size = r->fmt->pb != NULL ? avio_size(r->fmt->pb) : -1;
    if (size < 0) {
        return 0;
    }
    double *times = malloc((size_t)n * sizeof(*times));
    if (times == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    unsigned run = 0, sample = 0;
    int count = 0;
    int64_t first = AV_NOPTS_VALUE;
    // Earlier edits that showed nothing can still have left key pictures in the index.
    int begin = sc->nb_video_edits ? sc->video_edits[0].begin : 0;
    for (int i = 0; i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (!e || e->timestamp == AV_NOPTS_VALUE || e->pos < 0 || e->size <= 0) {
            free(times);
            return 0;
        }
        // A fast-start MP4 can still have a complete index when the file breaks off.
        // Stop in decoding order, before sorting by presentation time.
        if (e->pos > size - e->size) {
            break;
        }
        int64_t pts = indexed_pts(sc, e, &run, &sample);
        if (pts == AV_NOPTS_VALUE) {
            free(times);
            return 0;
        }
        if (i >= begin && first == AV_NOPTS_VALUE && (e->flags & AVINDEX_KEYFRAME)) {
            first = pts;
        }
        if (first != AV_NOPTS_VALUE && pts >= first && !(e->flags & AVINDEX_DISCARD_FRAME)) {
            times[count++] = (double)rel_us(r, st, pts);
        }
    }
    if (count == 0) {
        free(times);
        return 0;
    }
    *out = times;
    return count;
}

typedef struct {
    int range;
    int64_t until;
} edit_end_t;

// FFmpeg estimates a variable frame rate from the packet intervals. A
// newly placed edit can change the guess and cost half the pictures in
// an export. Use the original estimate when choosing the export rate.
// With a leading gap, a long run of hidden pictures can also move the
// first packet of a track without an edit list in or out of the probe.
// Then the old origin matters even on a fixed-rate film.
static int previous_clock(const reader_t *r, const AVStream *video, int64_t *origin, int64_t *rate) {
    const AVFormatContext *fmt = r->fmt;
    const MOVStreamContext *sc = video->priv_data;
    *origin = r->start_us;
    rate[0] = rate[1] = 0;
    int need_origin = 0;
    for (unsigned i = 0; i < fmt->nb_streams && video->start_time > 0; ++i) {
        const AVStream *st = fmt->streams[i];
        const MOVStreamContext *track = st->priv_data;
        if (track && !track->elst_count && avformat_index_get_entries_count(st)) {
            need_origin = 1;
            break;
        }
    }
    // One decoding interval throughout gives the rate directly.
    if (!need_origin && sc->stts_count == 1) {
        return 0;
    }
    AVFormatContext *old = NULL;
    AVDictionary *opts = NULL;
    int rc = only_files(fmt->url, &opts);
    if (rc >= 0) {
        rc = av_dict_set(&opts, "old_video_clock", "1", 0);
    }
    if (rc >= 0) {
        rc = avformat_open_input(&old, fmt->url, fmt->iformat, &opts);
    }
    av_dict_free(&opts);
    if (rc >= 0) {
        rc = avformat_find_stream_info(old, NULL);
    }
    if (rc >= 0) {
        if (need_origin) {
            *origin = old->start_time == AV_NOPTS_VALUE ? 0 : old->start_time;
        }
        if ((unsigned)video->index < old->nb_streams) {
            AVRational fps = stream_frame_rate(old, old->streams[video->index]);
            if (fps.num > 0 && fps.den > 0) {
                rate[0] = fps.num;
                rate[1] = fps.den;
            }
        }
    }
    avformat_close_input(&old);
    // A rate is a hint. Do not guess where to move a saved cover.
    return rc < 0 && need_origin ? status_of(rc) : 0;
}

// A cover can end only when a subsequent range replaces the picture.
// Walk the ranges in movie order. The last times still waiting for a
// replacement are non-increasing, since a greater time settles all the
// smaller ones before it. Equal times do not replace one another.
static int previous_ends(int64_t origin, AVStream *st, double *times) {
    const MOVStreamContext *sc = st->priv_data;
    const MOVVideoEdit *edits = sc->video_edits;
    int n = (int)sc->nb_video_edits, overlap = 0;
    for (int i = 0; i < n; i++) {
        overlap |= i && edits[i - 1].previous_last >= edits[i].previous_first;
        times[4 * i + 3] = i + 1 < n ? (double)(near_us(edits[i + 1].previous_first, st->time_base) - origin) : NAN;
    }
    if (!overlap) {
        return 0;
    }
    edit_end_t *pending = av_malloc_array(n, sizeof(*pending));
    if (!pending) {
        return PION_FFMPEG_E_NOMEM;
    }
    int used = 0, i = 0;
    unsigned run = 0, sample = 0;
    for (int j = 0; j < n; j++) {
        times[4 * j + 3] = NAN;
        int first = used;
        while (first && edits[pending[first - 1].range].previous_last < edits[j].previous_last) {
            first--;
        }
        // In this range a B picture can precede the picture decoded
        // before it. Find the earliest replacement in presentation order.
        for (; i < edits[j].end; i++) {
            const AVIndexEntry *e = avformat_index_get_entry(st, i);
            int64_t pts = indexed_pts(sc, e, &run, &sample);
            if (pts == AV_NOPTS_VALUE) {
                // A partial index is not enough to shorten a cover.
                for (int k = 0; k < n; k++) {
                    times[4 * k + 3] = NAN;
                }
                av_free(pending);
                return 0;
            }
            if (first == used || i < edits[j].begin || (e->flags & AVINDEX_DISCARD_FRAME)) {
                continue;
            }
            int64_t old = av_sat_add64(edits[j].previous_first, av_sat_sub64(pts, edits[j].first));
            int lo = first, hi = used;
            while (lo < hi) {
                int mid = lo + (hi - lo) / 2;
                if (edits[pending[mid].range].previous_last >= old) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            if (lo < used) {
                pending[lo].until = FFMIN(pending[lo].until, old);
            }
        }
        // A replacement for a later time also counts for every earlier one.
        int64_t until = INT64_MAX;
        for (int k = first; k < used; k++) {
            until = FFMIN(until, pending[k].until);
            if (until != INT64_MAX) {
                times[4 * pending[k].range + 3] = (double)(near_us(until, st->time_base) - origin);
            }
        }
        used = first;
        pending[used++] = (edit_end_t){j, INT64_MAX};
    }
    av_free(pending);
    return 0;
}

int32_t pion_ffmpeg_web_reader_edits(int64_t h, int32_t index, double **out, int64_t *rate) {
    if (!out || !rate) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (!s) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    int n = 0;
    if (index >= 0 && (unsigned)index < r->fmt->nb_streams && is_container(r, "mov")) {
        AVStream *st = r->fmt->streams[index];
        const MOVStreamContext *sc = st->priv_data;
        if (sc && sc->nb_video_edits > 1) {
            n = (int)sc->nb_video_edits;
            double *times = calloc((size_t)n, 4 * sizeof(*times));
            int64_t origin;
            int err = times ? previous_clock(r, st, &origin, rate) : PION_FFMPEG_E_NOMEM;
            if (!err) {
                err = previous_ends(origin, st, times);
            }
            if (err < 0) {
                free(times);
                n = err;
            } else {
                for (int i = 0; i < n; i++) {
                    const MOVVideoEdit *range = &sc->video_edits[i];
                    times[i * 4] = (double)rel_us(r, st, range->start);
                    times[i * 4 + 1] = (double)(near_us(range->previous_first, st->time_base) - origin);
                    times[i * 4 + 2] = (double)rel_us(r, st, range->first);
                }
                *out = times;
            }
        }
    }
    release(s);
    return n;
}

int32_t pion_ffmpeg_web_reader_times(int64_t h, int32_t index, double **out) {
    if (!out) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    *out = NULL;
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    int n = PION_FFMPEG_E_BAD_ARG;
    if (index >= 0 && (unsigned)index < r->fmt->nb_streams && r->fmt->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
        n = indexed_pictures(r, r->fmt->streams[index], out);
    }
    release(s);
    return n;
}

// What those packets of a stream add to an MP4 that are decoded in `[start_us, end_us)`, by its index.
static int64_t index_bytes(const reader_t *r, AVStream *st, int64_t start_us, int64_t end_us) {
    int is_video = st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    int n = avformat_index_get_entries_count(st);
    int lo = 0, hi = n;
    int64_t search_us = start_us - 1000000;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        const AVIndexEntry *e = avformat_index_get_entry(st, mid);
        if (e != NULL && rel_us(r, st, e->timestamp) < search_us) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    int64_t sum = 0;
    for (int i = lo; i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (e == NULL) {
            break;
        }
        int64_t t = rel_us(r, st, e->timestamp);
        if (t >= end_us) {
            break;
        }
        if (t >= start_us - CUT_NEAR_US) {
            sum += e->size + (is_video ? PICTURE_ROW : SOUND_ROW);
            // A key picture may get its parameter sets before it (`smart_prepend_sps_pps`), for a join with a few bytes more, and has 4 bytes in a list.
            sum += is_video && (e->flags & AVINDEX_KEYFRAME) != 0 ? st->codecpar->extradata_size + 20 : 0;
        }
    }
    return sum;
}

int64_t pion_ffmpeg_web_reader_bytes(int64_t h, int32_t index, int64_t start_us, int64_t end_us) {
    if (start_us < -FAR_US / 2 || end_us <= start_us || end_us > FAR_US / 2) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    AVStream *st = index >= 0 && (unsigned)index < r->fmt->nb_streams ? r->fmt->streams[index] : NULL;
    int64_t total = st != NULL && has_sizes(r, st) ? index_bytes(r, st, start_us, end_us) : -1;
    release(s);
    return total;
}

int64_t pion_ffmpeg_web_reader_keyframe_bytes(int64_t h, int32_t index, int64_t at_us) {
    if (at_us < 0 || at_us > FAR_US / 2) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    const reader_t *r = s->obj;
    int64_t best = -1;
    if (index >= 0 && (unsigned)index < r->fmt->nb_streams) {
        AVStream *st = r->fmt->streams[index];
        int n = knows_order(r->fmt, st) ? avformat_index_get_entries_count(st) : 0;
        if (n > 0) {
            const AVIndexEntry *first = avformat_index_get_entry(st, 0);
            if (first != NULL && first->size > 0) {
                int lo = 0, hi = n;
                while (lo < hi) {
                    int mid = lo + (hi - lo) / 2;
                    const AVIndexEntry *e = avformat_index_get_entry(st, mid);
                    if (e != NULL && rel_us(r, st, e->timestamp) < at_us) {
                        lo = mid + 1;
                    } else {
                        hi = mid;
                    }
                }
                int64_t prev_sz = -1;
                for (int i = lo < n ? lo : n - 1; i >= 0; i--) {
                    const AVIndexEntry *e = avformat_index_get_entry(st, i);
                    if (e != NULL && (e->flags & AVINDEX_KEYFRAME) != 0 && e->size > 0) {
                        prev_sz = e->size;
                        break;
                    }
                }
                int64_t next_sz = -1;
                for (int i = lo; i < n; i++) {
                    const AVIndexEntry *e = avformat_index_get_entry(st, i);
                    if (e != NULL && (e->flags & AVINDEX_KEYFRAME) != 0 && e->size > 0) {
                        next_sz = e->size;
                        break;
                    }
                }
                best = prev_sz > next_sz ? prev_sz : next_sz;
            }
        }
    }
    release(s);
    return best;
}

#define PLAN_EARLY_US 200000 // how long before the start of a file sound may begin that is copied

typedef struct plan_pkt_meta {
    int64_t end_s;
    int valid;
    int seq;
    int shape;
} plan_pkt_meta_t;

typedef struct plan_gap {
    int64_t prev_s;
    int64_t cur_s;
    int64_t gap_s;
} plan_gap_t;

typedef struct plan_reader {
    pion_ffmpeg_slot_t *slot;
    reader_t *r;
    int audio_idx;
    int video_idx;
    int saved_video_idx;
    int saved_audio_idx;
    int saved_n_audio;
    enum AVDiscard *saved_discard;
    unsigned n_streams;
    int is_mp4;
    int n_aidx;
    int64_t last_idx_s;
    plan_gap_t *gaps;
    int n_gaps;
} plan_reader_t;

typedef struct plan_sim {
    int sr;
    int64_t start_s;
    int64_t tick_tol;
    int ramp_samples;
    int is_first_run;
    int64_t run_in_start_s;
    int64_t run_in_end_s;
    int64_t splice_in_start_s;
    int64_t stop_margin;
    int copy_to_eof;
    int have_in_s;
    int64_t next_in_s;
    int have_anchor;
    int64_t anchor_s;
    int sought_tail;
    int snap_after_jump;
    int need_head_splice;
    int head_slide_count;
    int prev_pkt_valid;
    int prev_pkt_seq;
    int prev_pkt_shape;
    int tail_active;
    int run_copied_any;
    int64_t last_copied_end_s;
    int has_pending;
    int pending_left_shape;
    int audio_over;
    plan_pkt_meta_t pre_meta[SMART_PRE_FRAMES];
    int n_pre_pkts;
    plan_pkt_meta_t tail_meta[SMART_MAX_SLIDE];
    int n_tail_cand;
    plan_pkt_meta_t post_meta[SMART_POST_FRAMES];
    int n_post_pkts;
    int64_t waits_s; // samples that wait for the next join (`n_tail_pcm`)
    int emitted_any;
    int64_t anew;    // packets that are encoded, at most
} plan_sim_t;

static void plan_pre_push(plan_sim_t *sim, plan_pkt_meta_t m) {
    if (sim->n_pre_pkts == SMART_PRE_FRAMES) {
        memmove(&sim->pre_meta[0], &sim->pre_meta[1], (SMART_PRE_FRAMES - 1) * sizeof(*sim->pre_meta));
        sim->pre_meta[SMART_PRE_FRAMES - 1] = m;
    } else {
        sim->pre_meta[sim->n_pre_pkts++] = m;
    }
    sim->last_copied_end_s = m.end_s;
    sim->run_copied_any = 1;
    sim->emitted_any = 1;
}

// What waits is encoded, with `more_s` samples behind it. A join puts the next copied packet where it belongs to within half a packet, so it may take
// one more than these fill, and an encoder that gives the first packets of all has one before them. One that has just begun spends more on these than
// its rate allows, by up to half a packet for noise, so one more is counted for each.
static void plan_encode(plan_sim_t *sim, int64_t more_s, int joins) {
    int64_t all_s = sim->waits_s + more_s;
    sim->anew += (all_s + (joins ? SMART_FRAME_SIZE : SMART_FRAME_SIZE - 1)) / SMART_FRAME_SIZE + !sim->emitted_any + 1;
    sim->emitted_any = 1;
    sim->waits_s = 0;
}

static int plan_close_left_tail(plan_sim_t *sim, int64_t seam_end_s, int64_t gap_zeros) {
    int cut_idx = -1, left_shape = -1;
    int fallback_idx = -1, fallback_shape = -1;
    for (int i = sim->n_tail_cand - 1; i >= 0; i--) {
        if (sim->tail_meta[i].end_s > seam_end_s) {
            continue;
        }
        if (sim->tail_meta[i].valid && smart_right_long(sim->tail_meta[i].seq)) {
            if (sim->tail_meta[i].seq == 0) {
                cut_idx = i;
                left_shape = sim->tail_meta[i].shape;
                break;
            }
            if (fallback_idx < 0) {
                fallback_idx = i;
                fallback_shape = sim->tail_meta[i].shape;
            }
        }
    }
    if (cut_idx < 0 && fallback_idx >= 0) {
        cut_idx = fallback_idx;
        left_shape = fallback_shape;
    }
    if (sim->n_pre_pkts == 0 && cut_idx == 0) {
        cut_idx = -1;
        left_shape = -1;
    }
    if (cut_idx >= 0) {
        for (int i = 0; i <= cut_idx; i++) {
            plan_pre_push(sim, sim->tail_meta[i]);
        }
    } else if (sim->run_copied_any) {
        if (sim->n_pre_pkts <= 0 || !sim->pre_meta[sim->n_pre_pkts - 1].valid ||
            !smart_right_long(sim->pre_meta[sim->n_pre_pkts - 1].seq)) {
            sim->n_tail_cand = 0;
            return 0;
        }
        left_shape = sim->pre_meta[sim->n_pre_pkts - 1].shape;
    }
    int pre_frames = sim->run_copied_any && sim->n_pre_pkts > 1 ? sim->n_pre_pkts - 1 : 0;
    int64_t from_s = sim->run_copied_any ? sim->last_copied_end_s : sim->splice_in_start_s;
    sim->waits_s = FFMAX(seam_end_s - from_s, 0) + FFMAX(gap_zeros, 0);
    sim->n_pre_pkts = 0;
    sim->n_tail_cand = 0;
    sim->pending_left_shape = pre_frames > 0 ? left_shape : -1;
    sim->has_pending = 1;
    return 1;
}

static int plan_sim_step(plan_sim_t *sim, const reader_t *r, const AVStream *in, AVPacket *p) {
    if (p->size <= 0) {
        return 1;
    }
    if ((p->flags & AV_PKT_FLAG_CORRUPT) != 0) {
        return 0;
    }
    if (check_copied(in, p) < 0) {
        return 0;
    }
    if (!smart_valid_length_prefixed_nalus(in->codecpar, p->data, p->size)) {
        return 0;
    }
    AVRational sr_tb = {1, sim->sr};
    int64_t t = rel_us(r, in, p->pts);
    int64_t raw_s = av_rescale_q(p->pts, in->time_base, sr_tb) - sim->start_s;
    int first_in_run = !sim->have_in_s;
    int64_t p_s = first_in_run ? raw_s : sim->next_in_s;
    if (first_in_run && sim->snap_after_jump) {
        if (sim->have_anchor) {
            int64_t delta = raw_s - sim->anchor_s;
            int64_t q = delta >= 0 ? (delta + SMART_FRAME_SIZE / 2) / SMART_FRAME_SIZE
                                   : -((-delta + SMART_FRAME_SIZE / 2) / SMART_FRAME_SIZE);
            int64_t snapped = sim->anchor_s + q * SMART_FRAME_SIZE;
            if (llabs(snapped - raw_s) <= sim->tick_tol) {
                p_s = snapped;
            }
        }
        sim->snap_after_jump = 0;
    }
    if (!first_in_run && llabs(raw_s - sim->next_in_s) > sim->tick_tol) {
        int64_t gap_s = raw_s - sim->next_in_s;
        // However long, a hole that ends before the cut says nothing of what is kept.
        int before_cut = sim->need_head_splice && sim->n_post_pkts == 0 && raw_s <= sim->splice_in_start_s &&
                         !sim->run_copied_any && sim->splice_in_start_s == sim->run_in_start_s;
        if (!before_cut && !smart_gap_ok(gap_s, sim->sr)) {
            return 0;
        }
        if (sim->tail_active) {
            return 0;
        }
        if (!sim->need_head_splice) {
            if (sim->run_copied_any || sim->n_tail_cand > 0) {
                int64_t seam_end_s = gap_s < 0 ? raw_s : sim->next_in_s;
                if (sim->run_copied_any && seam_end_s < sim->last_copied_end_s) {
                    return 0;
                }
                if (!plan_close_left_tail(sim, seam_end_s, gap_s)) {
                    return 0;
                }
                sim->need_head_splice = 1;
                sim->splice_in_start_s = raw_s;
                sim->head_slide_count = 0;
                sim->prev_pkt_valid = 0;
            }
            p_s = raw_s;
        } else if (sim->n_post_pkts == 0 && raw_s <= sim->splice_in_start_s) {
            sim->prev_pkt_valid = 0;
            p_s = raw_s;
        } else if (sim->n_post_pkts == 0 && raw_s > sim->splice_in_start_s && raw_s < sim->run_in_end_s) {
            int64_t seg_end_s = gap_s < 0 ? raw_s : sim->next_in_s;
            int64_t seg_len = seg_end_s > sim->splice_in_start_s ? seg_end_s - sim->splice_in_start_s : 0;
            int add_zeros = gap_s > 0 ? (int)gap_s : 0;
            if ((int)seg_len + add_zeros > 0) {
                sim->has_pending = 1;
                sim->waits_s += seg_len + add_zeros;
            }
            sim->splice_in_start_s = raw_s;
            sim->head_slide_count = 0;
            sim->prev_pkt_valid = 0;
            p_s = raw_s;
        } else {
            return 0;
        }
    }
    if (first_in_run && !sim->sought_tail &&
        !smart_first_pkt_ok(p_s, sim->run_in_start_s, sim->need_head_splice, sim->tick_tol)) {
        return 0;
    }
    sim->have_in_s = 1;
    sim->next_in_s = p_s + SMART_FRAME_SIZE;
    sim->have_anchor = 1;
    sim->anchor_s = p_s;
    int64_t p_e = p_s + SMART_FRAME_SIZE;
    int cur_seq = 0, cur_shp = 0;
    int cur_valid = smart_parse_aac_window(p->data, p->size, &cur_seq, &cur_shp);
    plan_pkt_meta_t m = {p_e, cur_valid, cur_seq, cur_shp};

    if (sim->need_head_splice) {
        if (!sim->copy_to_eof && p_s >= sim->run_in_end_s) {
            sim->audio_over = 1;
            return 1;
        }
        if (p_e <= sim->splice_in_start_s) {
            sim->prev_pkt_valid = cur_valid;
            sim->prev_pkt_seq = cur_seq;
            sim->prev_pkt_shape = cur_shp;
            return 1;
        }
        int64_t head_min = sim->splice_in_start_s + 2 * SMART_FRAME_SIZE + SMART_FRAME_SIZE / 2 +
                           (sim->has_pending ? sim->ramp_samples : 0);
        if (sim->n_post_pkts == 0) {
            int64_t post_end = p_s + (int64_t)SMART_POST_FRAMES * SMART_FRAME_SIZE;
            if (p_s < head_min || post_end > sim->run_in_end_s - sim->stop_margin) {
                sim->prev_pkt_valid = cur_valid;
                sim->prev_pkt_seq = cur_seq;
                sim->prev_pkt_shape = cur_shp;
                return 1;
            }
            int cur_ok = cur_valid && (sim->head_slide_count < 6 ? cur_seq == 0 : smart_left_long(cur_seq));
            int seam_ok = sim->prev_pkt_valid && smart_right_long(sim->prev_pkt_seq) && cur_ok &&
                          (sim->pending_left_shape < 0 || sim->prev_pkt_shape == sim->pending_left_shape);
            if (!seam_ok) {
                sim->head_slide_count++;
                if (sim->head_slide_count > SMART_MAX_HEAD_SLIDE) {
                    return 0;
                }
                sim->prev_pkt_valid = cur_valid;
                sim->prev_pkt_seq = cur_seq;
                sim->prev_pkt_shape = cur_shp;
                return 1;
            }
        }
        sim->prev_pkt_valid = cur_valid;
        sim->prev_pkt_seq = cur_seq;
        sim->prev_pkt_shape = cur_shp;
        sim->post_meta[sim->n_post_pkts++] = m;
        if (sim->n_post_pkts == SMART_POST_FRAMES) {
            plan_encode(sim, sim->post_meta[0].end_s - SMART_FRAME_SIZE - sim->splice_in_start_s, 1);
            sim->has_pending = 0;
            sim->pending_left_shape = -1;
            sim->n_pre_pkts = 0;
            for (int i = 0; i < SMART_POST_FRAMES; i++) {
                plan_pre_push(sim, sim->post_meta[i]);
            }
            sim->n_post_pkts = 0;
            sim->need_head_splice = 0;
        }
        return 1;
    }

    if (!sim->tail_active) {
        if (sim->n_tail_cand == 0 && sim->is_first_run && sim->run_in_start_s == 0 && p_s < 0 &&
            (p_e <= 0 || sim->copy_to_eof || p_e <= sim->run_in_end_s - sim->stop_margin)) {
            if (t < -PLAN_EARLY_US) {
                return 0;
            }
            plan_pre_push(sim, m);
            return 1;
        }
        if (sim->copy_to_eof || p_e <= sim->run_in_end_s - sim->stop_margin) {
            if (sim->n_tail_cand == SMART_MAX_SLIDE) {
                plan_pre_push(sim, sim->tail_meta[0]);
                memmove(&sim->tail_meta[0], &sim->tail_meta[1], (SMART_MAX_SLIDE - 1) * sizeof(*sim->tail_meta));
                sim->n_tail_cand--;
            }
            sim->tail_meta[sim->n_tail_cand++] = m;
            return 1;
        }
        sim->tail_active = 1;
    }

    if (p_s >= sim->run_in_end_s) {
        sim->audio_over = 1;
        return 1;
    }
    return 1;
}

static int plan_finish_run(plan_sim_t *sim, int is_final) {
    if (!sim->have_in_s || !smart_tail_gap_ok(sim->run_in_end_s, sim->next_in_s, sim->sr, is_final)) {
        return 0;
    }
    if (sim->need_head_splice) {
        int64_t end_s = sim->copy_to_eof && sim->next_in_s > sim->run_in_end_s ? sim->next_in_s : sim->run_in_end_s;
        if (end_s > sim->splice_in_start_s) {
            sim->has_pending = 1;
            sim->waits_s += end_s - sim->splice_in_start_s;
        }
        if (is_final && sim->waits_s > 0) {
            plan_encode(sim, 0, 0);
        }
        return 1;
    }
    if (is_final && sim->copy_to_eof && !sim->tail_active) {
        sim->has_pending = 0;
        sim->pending_left_shape = -1;
        return 1;
    }
    if (sim->run_copied_any || sim->n_tail_cand > 0 || sim->tail_active) {
        if (!plan_close_left_tail(sim, sim->run_in_end_s, 0)) {
            return 0;
        }
        if (is_final && sim->waits_s > 0) {
            plan_encode(sim, 0, 0);
        }
    }
    return 1;
}

// What the sound of one run adds to an MP4, where no index tells: packet by packet, as they are read. `places` are the stretches of the file that the
// caller counts whole, as `{ run, from, until }`, the `n` of this run. What lies in one of them is in there already, but for its row.
typedef struct plan_sum {
    const int64_t *places;
    int n;
    int64_t place; // of the last packet that says one, -1 before the first
    int64_t held;  // of what lies there: only the place of the next one says how far that goes
    int64_t bytes;
} plan_sum_t;

// How much of the file between two places lies in none of the stretches, at most: INT64_MAX where one of the places is not known.
static int64_t plan_beside(const plan_sum_t *sum, int64_t from, int64_t until) {
    if (from < 0 || until < from || until == INT64_MAX) {
        return INT64_MAX;
    }
    int64_t beside = 0;
    for (int i = 0; i < sum->n && from < until; i++) {
        beside += FFMAX(FFMIN(sum->places[i * 3 + 1], until) - from, 0);
        from = FFMAX(from, sum->places[i * 3 + 2]);
    }
    return beside + FFMAX(until - from, 0);
}

// What was held ends before `until`, INT64_MAX where nobody knows.
static void plan_settle(plan_sum_t *sum, int64_t until) {
    sum->bytes += FFMIN(sum->held, plan_beside(sum, sum->place, until));
    sum->held = 0;
}

static void plan_add(plan_sum_t *sum, const AVPacket *p) {
    sum->held += p->size;
    sum->bytes += SOUND_ROW;
}

// `n` packets of at most `most` bytes were passed over between the place `from` and that of the last one. What was read before says nothing of them:
// a film may begin in silence.
static void plan_add_unread(plan_sum_t *sum, int64_t from, int64_t n, int64_t most) {
    sum->bytes += n * SOUND_ROW + FFMIN(n * most, plan_beside(sum, from, sum->place));
}

static int plan_seek_start(reader_t *r, int ai, int vi) {
    r->audio[0].index = ai;
    r->n_audio = 1;
    r->video.index = vi;
    before_seek(r);
    int base_idx = av_find_default_stream_index(r->fmt);
    AVStream *base = base_idx >= 0 ? r->fmt->streams[base_idx] : NULL;
    int rc = to_beginning(r, base);
    if (rc < 0) {
        forget_end(r);
        rc = avformat_seek_file(r->fmt, ai, INT64_MIN, INT64_MIN / 2, INT64_MIN / 2, 0);
    }
    if (rc < 0 && r->fmt->pb != NULL && (r->fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0) {
        forget_end(r);
        rc = avformat_seek_file(r->fmt, -1, 0, 0, 0, AVSEEK_FLAG_BYTE);
    }
    return rc;
}

static int plan_seek_run(reader_t *r, int ai, int vi, int64_t start_us, int fresh_at_zero) {
    if (fresh_at_zero) {
        return plan_seek_start(r, ai, vi);
    }
    r->audio[0].index = ai;
    r->n_audio = 1;
    r->video.index = vi;
    const int64_t to_us = starts_with_aac(r, ai, start_us) ? 0 : start_us;
    return go_to(r, to_us + r->start_us, start_us + r->start_us); // as in `enter_part`
}

int32_t pion_ffmpeg_web_sound_plan(const int64_t *readers, int32_t n_readers, const int64_t *runs, int32_t n_runs,
                                   int32_t whole, int64_t byte_budget, const int64_t *places, int32_t n_places, int64_t *bytes) {
    if (bytes != NULL) {
        *bytes = 0;
    }
    if (readers == NULL || runs == NULL || n_readers <= 0 || (unsigned)n_readers > PION_FFMPEG_MAX_HANDLES ||
        n_runs <= 0 || n_runs > PION_FFMPEG_JOB_MAX_PARTS || n_places < 0 || (n_places > 0 && places == NULL)) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    for (int i = 0; i < n_readers; i++) {
        for (int j = i + 1; j < n_readers; j++) {
            if (readers[i] == readers[j]) {
                return PION_FFMPEG_E_BAD_ARG;
            }
        }
    }
    for (int k = 0; k < n_runs; k++) {
        int64_t ri = runs[(size_t)k * 3];
        int64_t a = runs[(size_t)k * 3 + 1];
        int64_t b = runs[(size_t)k * 3 + 2];
        if (ri < 0 || ri >= n_readers || a < 0 || b <= a || b > FAR_US / 2) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    for (int i = 0; i < n_places; i++) {
        const int64_t *at = &places[(size_t)i * 3];
        if (at[0] < (i > 0 ? at[-3] : 0) || at[0] >= n_runs || at[1] < 0 || at[2] < at[1]) {
            return PION_FFMPEG_E_BAD_ARG;
        }
    }
    if (whole && (n_readers != 1 || n_runs != 1)) {
        return 0;
    }

    plan_reader_t *rds = calloc((size_t)n_readers, sizeof(*rds));
    if (rds == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    int32_t res = 1;
    for (int i = 0; i < n_readers; i++) {
        rds[i].slot = acquire(readers[i], PION_FFMPEG_SLOT_READER);
        if (rds[i].slot == NULL) {
            res = PION_FFMPEG_E_BAD_HANDLE;
            goto cleanup;
        }
        reader_t *r = rds[i].slot->obj;
        rds[i].r = r;
        rds[i].saved_video_idx = r->video.index;
        rds[i].saved_audio_idx = r->audio[0].index;
        rds[i].saved_n_audio = r->n_audio;
        rds[i].n_streams = r->fmt->nb_streams;
        rds[i].saved_discard = malloc(rds[i].n_streams * sizeof(*rds[i].saved_discard));
        if (rds[i].saved_discard == NULL) {
            res = PION_FFMPEG_E_NOMEM;
            goto cleanup;
        }
        for (unsigned s = 0; s < rds[i].n_streams; s++) {
            rds[i].saved_discard[s] = r->fmt->streams[s]->discard;
        }
        rds[i].audio_idx = av_find_best_stream(r->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
        rds[i].video_idx = av_find_best_stream(r->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
        if (rds[i].audio_idx < 0) {
            res = 0;
            goto cleanup;
        }
        for (unsigned s = 0; s < rds[i].n_streams; s++) {
            r->fmt->streams[s]->discard = (int)s == rds[i].audio_idx ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
        }
    }

    if (whole) {
        reader_t *r = rds[0].r;
        int ai = rds[0].audio_idx;
        AVStream *in = r->fmt->streams[ai];
        enum AVCodecID cid = in->codecpar->codec_id;
        if (cid != AV_CODEC_ID_AAC && cid != AV_CODEC_ID_MP3 && cid != AV_CODEC_ID_OPUS) {
            res = 0;
            goto cleanup;
        }
        if (plan_seek_start(r, ai, rds[0].video_idx) < 0) {
            res = 0;
            goto cleanup;
        }
        int saw = 0;
        for (int tries = 0; tries < 256; tries++) {
            av_packet_unref(r->pkt);
            int rc = av_read_frame(r->fmt, r->pkt);
            if (rc < 0) {
                break;
            }
            if (r->pkt->stream_index != ai || r->pkt->size <= 0) {
                continue;
            }
            if ((r->pkt->flags & AV_PKT_FLAG_CORRUPT) != 0 || check_copied(in, r->pkt) < 0 ||
                !smart_valid_length_prefixed_nalus(in->codecpar, r->pkt->data, r->pkt->size) ||
                rel_us(r, in, r->pkt->pts) < -PLAN_EARLY_US) {
                res = 0;
                goto cleanup;
            }
            saw = 1;
            break;
        }
        res = saw ? 1 : 0;
        if (saw && bytes != NULL) {
            // Where no index tells, all there is may be sound, but for what the caller has counted. The first packet says how many there are, by its samples
            // since its duration may have a gap in it, but for Opus: there each may have a length of its own, and the shortest there is lasts 2.5 ms.
            const plan_sum_t sum = {.places = places, .n = n_places};
            int64_t size = r->fmt->pb != NULL ? avio_size(r->fmt->pb) : 0;
            int rate = 0;
            int samples = packet_samples(in->codecpar, r->pkt, &rate);
            int64_t each_us = cid == AV_CODEC_ID_OPUS || rate <= 0 ? 0 : av_rescale(samples > 0 ? samples : SMART_FRAME_SIZE, 1000000, rate);
            if (r->pkt->duration > 0) {
                each_us = FFMIN(each_us, near_us(r->pkt->duration - 1, in->time_base));
            }
            int64_t all_us = FFMAX(runs[2], FFMAX(r->fmt->duration, near_us(in->duration, in->time_base))) + PLAN_EARLY_US;
            int64_t rows = all_us / FFMAX(each_us, 2500) + 2;
            *bytes = has_sizes(r, in) ? index_bytes(r, in, -FAR_US / 2, FAR_US / 2) : rows * SOUND_ROW + plan_beside(&sum, 0, FFMAX(size, 0));
        }
        goto cleanup;
    }

    // COPY_PARTS: validate every unique reader's AAC-LC compatibility and scan indexed audio gaps once.
    const AVCodecParameters *par0 = rds[0].r->fmt->streams[rds[0].audio_idx]->codecpar;
    int64_t packet_bytes = 0; // of a packet that is encoded, at most
    for (int i = 0; i < n_readers; i++) {
        reader_t *r = rds[i].r;
        int ai = rds[i].audio_idx;
        AVStream *in = r->fmt->streams[ai];
        const AVCodecParameters *par = in->codecpar;
        int64_t br = 0;
        if (!smart_aac_eligible(par, 160000, &br)) {
            res = 0;
            goto cleanup;
        }
        packet_bytes = FFMAX(packet_bytes, FFMIN(av_rescale_rnd(br, SMART_FRAME_SIZE, 8LL * par->sample_rate, AV_ROUND_UP), AAC_MOST * par->ch_layout.nb_channels));
        if (i > 0 && !smart_par_compatible(par, par0)) {
            res = 0;
            goto cleanup;
        }
        if (plan_seek_start(r, ai, rds[i].video_idx) < 0 ||
            !smart_probe_plain_aac_lc_fmt(r->fmt, ai, par)) {
            res = 0;
            goto cleanup;
        }
        rds[i].is_mp4 = knows_order(r->fmt, in);
        rds[i].n_aidx = rds[i].is_mp4 ? avformat_index_get_entries_count(in) : 0;
        if (rds[i].is_mp4 && rds[i].n_aidx > 1) {
            int sr = par->sample_rate;
            AVRational sr_tb = {1, sr};
            int64_t start_s = av_rescale_q(r->start_us, US, sr_tb);
            int64_t tick_tol = smart_tick_tol(sr, in->time_base);
            int unit_tb = in->time_base.num == 1 && in->time_base.den == sr;
            int cap_gaps = 0;
            int64_t next_s = 0;
            int have = 0;
            for (int e_i = 0; e_i < rds[i].n_aidx; e_i++) {
                const AVIndexEntry *e = avformat_index_get_entry(in, e_i);
                if (e == NULL || e->timestamp == AV_NOPTS_VALUE) {
                    continue;
                }
                int64_t raw_s = (unit_tb ? e->timestamp : av_rescale_q(e->timestamp, in->time_base, sr_tb)) - start_s;
                if (have && llabs(raw_s - next_s) > tick_tol) {
                    if (rds[i].n_gaps == cap_gaps) {
                        int ncap = cap_gaps > 0 ? cap_gaps * 2 : 8;
                        plan_gap_t *ng = realloc(rds[i].gaps, (size_t)ncap * sizeof(*ng));
                        if (ng == NULL) {
                            res = PION_FFMPEG_E_NOMEM;
                            goto cleanup;
                        }
                        rds[i].gaps = ng;
                        cap_gaps = ncap;
                    }
                    rds[i].gaps[rds[i].n_gaps++] = (plan_gap_t){next_s, raw_s, raw_s - next_s};
                    next_s = raw_s + SMART_FRAME_SIZE;
                } else if (!have) {
                    have = 1;
                    next_s = raw_s + SMART_FRAME_SIZE;
                } else {
                    next_s += SMART_FRAME_SIZE;
                }
            }
            rds[i].last_idx_s = have ? next_s : 0;
        }
    }

    int has_pending = 0;
    int pending_left_shape = -1;
    int64_t waits_s = 0, anew = 0;
    int emitted_any = 0;
    int last_r_idx = -1;
    int64_t unindexed_bytes = 0;
    const int64_t budget = byte_budget < 0 ? (16LL << 20) : byte_budget;
    int64_t total = 0;
    int next_place = 0;

    for (int k = 0; k < n_runs; k++) {
        int r_idx = (int)runs[(size_t)k * 3];
        int64_t start_us = runs[(size_t)k * 3 + 1];
        int64_t end_us = runs[(size_t)k * 3 + 2];
        int is_final = k == n_runs - 1;
        plan_reader_t *rd = &rds[r_idx];
        reader_t *r = rd->r;
        int ai = rd->audio_idx;
        AVStream *in = r->fmt->streams[ai];
        int sr = in->codecpar->sample_rate;
        AVRational sr_tb = {1, sr};
        int64_t start_s = av_rescale_q(r->start_us, US, sr_tb);
        int64_t run_in_start_s = av_rescale_q(start_us, US, sr_tb);
        int64_t run_in_end_s = av_rescale_q(end_us, US, sr_tb);
        int copy_to_eof = smart_is_copy_to_eof(r, ai, sr, run_in_end_s, is_final, 0);
        int64_t tick_tol = smart_tick_tol(sr, in->time_base);
        int64_t stop_margin = smart_stop_margin(sr, copy_to_eof);
        int64_t pkt_end_us = copy_to_eof
                                 ? end_us + av_rescale_q(3 * SMART_FRAME_SIZE, sr_tb, US)
                                 : end_us + 50000;
        int64_t tail_seek_s = (is_final && copy_to_eof)
                                  ? (run_in_end_s - sr - 4 * SMART_FRAME_SIZE)
                                  : (run_in_end_s - stop_margin - (SMART_MAX_SLIDE + 4) * SMART_FRAME_SIZE);

        // Packets from before the start come along only at the beginning of a file, as `plan_sim_step` lets them.
        int64_t from_us = (run_in_start_s > 0 ? start_us : -PLAN_EARLY_US) - CUT_NEAR_US;
        int64_t until_us = copy_to_eof ? pkt_end_us : end_us;
        plan_sum_t sum = {.place = -1, .places = n_places > 0 ? &places[(size_t)next_place * 3] : NULL};
        while (next_place < n_places && places[(size_t)next_place * 3] == k) {
            next_place++;
            sum.n++;
        }
        int is_told = has_sizes(r, in);
        if (is_told) {
            total += index_bytes(r, in, from_us, until_us);
        }

        int indexed_ok = rd->is_mp4 && rd->n_aidx > 1 && rd->last_idx_s >= run_in_end_s - sr;
        int has_tail_gap = 0;
        if (indexed_ok && rd->n_gaps > 0) {
            for (int g = 0; g < rd->n_gaps; g++) {
                int64_t gp = rd->gaps[g].prev_s;
                int64_t gc = rd->gaps[g].cur_s;
                if (gc > run_in_start_s && gp < run_in_end_s) {
                    if (!smart_gap_ok(rd->gaps[g].gap_s, sr)) {
                        res = 0;
                        goto cleanup;
                    }
                    if (gp >= tail_seek_s) {
                        has_tail_gap = 1;
                    }
                }
            }
        }

        int fresh_at_zero = r_idx != last_r_idx && (start_us == 0 || starts_with_aac(r, ai, start_us));
        last_r_idx = r_idx;

        plan_sim_t sim;
        memset(&sim, 0, sizeof(sim));
        sim.sr = sr;
        sim.start_s = start_s;
        sim.tick_tol = tick_tol;
        sim.ramp_samples = smart_ramp_samples(sr);
        sim.is_first_run = k == 0;
        sim.run_in_start_s = run_in_start_s;
        sim.run_in_end_s = run_in_end_s;
        sim.splice_in_start_s = run_in_start_s;
        sim.stop_margin = stop_margin;
        sim.copy_to_eof = copy_to_eof;
        sim.need_head_splice = has_pending || run_in_start_s > 0;
        sim.has_pending = has_pending;
        sim.pending_left_shape = pending_left_shape;
        sim.waits_s = waits_s;
        sim.emitted_any = emitted_any;

        if (indexed_ok) {
            // Seek the audio stream directly (video remains AVDISCARD_ALL) to avoid reading unused video payloads
            // or crossing the preceding MP4 audio chunk boundary on aligned cuts.
            const AVIndexEntry *e0 = avformat_index_get_entry(in, 0);
            int64_t seek_ts = !sim.need_head_splice
                                  ? (e0 != NULL && e0->timestamp != AV_NOPTS_VALUE ? e0->timestamp : INT64_MIN / 2)
                                  : av_rescale_q(run_in_start_s + start_s, sr_tb, in->time_base);
            forget_end(r);
            if (avformat_seek_file(r->fmt, ai, INT64_MIN, seek_ts, seek_ts, AVSEEK_FLAG_BACKWARD) < 0) {
                res = 0;
                goto cleanup;
            }
        } else {
            if (rd->video_idx >= 0) {
                r->fmt->streams[rd->video_idx]->discard = AVDISCARD_DEFAULT;
            }
            int seek_rc = plan_seek_run(r, ai, rd->video_idx, start_us, fresh_at_zero);
            if (rd->video_idx >= 0) {
                r->fmt->streams[rd->video_idx]->discard = AVDISCARD_ALL;
            }
            if (seek_rc < 0) {
                res = 0;
                goto cleanup;
            }
        }

        int64_t pos_before = r->fmt->pb != NULL ? avio_tell(r->fmt->pb) : -1;
        int eof_or_past = 0;
        if (indexed_ok) {
            // Phase 1: walk head packets until head splice completes (or first non-priming packet accepted).
            for (;;) {
                av_packet_unref(r->pkt);
                int rc = av_read_frame(r->fmt, r->pkt);
                if (rc == AVERROR_EOF) {
                    eof_or_past = 1;
                    break;
                }
                if (rc < 0) {
                    res = 0;
                    goto cleanup;
                }
                if (is_mp4_eof_half_packet(r, r->pkt)) {
                    continue;
                }
                if (r->pkt->stream_index != ai) {
                    continue;
                }
                int64_t ts = r->pkt->dts != AV_NOPTS_VALUE ? r->pkt->dts : r->pkt->pts;
                if (ts != AV_NOPTS_VALUE && near_us(ts, in->time_base) - r->start_us >= pkt_end_us) {
                    eof_or_past = 1;
                    break;
                }
                if (!plan_sim_step(&sim, r, in, r->pkt)) {
                    res = 0;
                    goto cleanup;
                }
                if (sim.audio_over) {
                    eof_or_past = 1;
                    break;
                }
                if (!sim.need_head_splice && sim.have_in_s && sim.next_in_s > sim.run_in_start_s) {
                    break;
                }
            }
            // Phase 1.5: jump directly to each indexed mid-run small gap, validate closing the left tail and
            // reopening the head splice across the gap without walking the clean interior between gaps.
            for (int g = 0; !eof_or_past && g < rd->n_gaps; g++) {
                int64_t gp = rd->gaps[g].prev_s;
                int64_t gc = rd->gaps[g].cur_s;
                if (gc <= run_in_start_s || gp >= run_in_end_s) {
                    continue;
                }
                if (!sim.need_head_splice && sim.have_in_s && sim.next_in_s > gc) {
                    continue;
                }
                int64_t gap_seek_s = gp - (SMART_MAX_SLIDE + SMART_PRE_FRAMES + 4) * SMART_FRAME_SIZE;
                if (!sim.need_head_splice && sim.have_in_s && gap_seek_s > sim.next_in_s) {
                    int64_t target_ts = av_rescale_q(gap_seek_s + start_s, sr_tb, in->time_base);
                    forget_end(r);
                    if (avformat_seek_file(r->fmt, ai, INT64_MIN, target_ts, target_ts, AVSEEK_FLAG_BACKWARD) < 0) {
                        res = 0;
                        goto cleanup;
                    }
                    sim.have_in_s = 0;
                    sim.sought_tail = 1;
                    sim.n_tail_cand = 0;
                    sim.n_pre_pkts = 0;
                    sim.run_copied_any = 1;
                }
                for (;;) {
                    av_packet_unref(r->pkt);
                    int rc = av_read_frame(r->fmt, r->pkt);
                    if (rc == AVERROR_EOF) {
                        eof_or_past = 1;
                        break;
                    }
                    if (rc < 0) {
                        res = 0;
                        goto cleanup;
                    }
                    if (is_mp4_eof_half_packet(r, r->pkt)) {
                        continue;
                    }
                    if (r->pkt->stream_index != ai) {
                        continue;
                    }
                    int64_t ts = r->pkt->dts != AV_NOPTS_VALUE ? r->pkt->dts : r->pkt->pts;
                    if (ts != AV_NOPTS_VALUE && near_us(ts, in->time_base) - r->start_us >= pkt_end_us) {
                        eof_or_past = 1;
                        break;
                    }
                    if (!plan_sim_step(&sim, r, in, r->pkt)) {
                        res = 0;
                        goto cleanup;
                    }
                    if (sim.audio_over) {
                        eof_or_past = 1;
                        break;
                    }
                    if (!sim.need_head_splice && sim.have_in_s && sim.next_in_s > gc) {
                        break;
                    }
                }
            }
            // Phase 2: jump directly to tail window (skipping interior I/O) and validate tail splice & coverage.
            if (!eof_or_past) {
                if (!sim.need_head_splice && sim.have_in_s && tail_seek_s > sim.next_in_s) {
                    int64_t target_ts = av_rescale_q(tail_seek_s + start_s, sr_tb, in->time_base);
                    forget_end(r);
                    if (avformat_seek_file(r->fmt, ai, INT64_MIN, target_ts, target_ts, AVSEEK_FLAG_BACKWARD) < 0) {
                        res = 0;
                        goto cleanup;
                    }
                    sim.have_in_s = 0;
                    sim.sought_tail = 1;
                    sim.n_tail_cand = 0;
                    sim.n_pre_pkts = 0;
                    sim.run_copied_any = 1;
                }
                for (;;) {
                    av_packet_unref(r->pkt);
                    int rc = av_read_frame(r->fmt, r->pkt);
                    if (rc == AVERROR_EOF) {
                        break;
                    }
                    if (rc < 0) {
                        res = 0;
                        goto cleanup;
                    }
                    if (is_mp4_eof_half_packet(r, r->pkt)) {
                        continue;
                    }
                    if (r->pkt->stream_index != ai) {
                        continue;
                    }
                    int64_t ts = r->pkt->dts != AV_NOPTS_VALUE ? r->pkt->dts : r->pkt->pts;
                    if (ts != AV_NOPTS_VALUE && near_us(ts, in->time_base) - r->start_us >= pkt_end_us) {
                        break;
                    }
                    if (!plan_sim_step(&sim, r, in, r->pkt)) {
                        res = 0;
                        goto cleanup;
                    }
                    if (sim.audio_over) {
                        break;
                    }
                    // Indexed MP4 has no gaps in the tail window: once tail_active is entered, all tail_meta
                    // candidates are collected and reading past run_in_end_s only crosses into the next chunk.
                    if (!has_tail_gap && sim.tail_active && rd->last_idx_s >= run_in_end_s) {
                        if (sim.next_in_s < run_in_end_s) {
                            sim.next_in_s = run_in_end_s;
                        }
                        break;
                    }
                }
            }
        } else {
            // Unindexed container (MKV, fragmented MP4, TS): walk head linearly, and once `budget` bytes are spent
            // after the head splice completes, jump directly to the tail window and snap back onto the 1024-sample grid.
            int jumped_tail = 0;
            int64_t skip_before_s = INT64_MIN;
            int64_t phase_bytes = 0;
            const int64_t PHASE_CAP = 32LL << 20;
            int64_t left_at = -1; // the place from which it jumped
            int at_eof = 0;
            for (;;) {
                if (!jumped_tail && unindexed_bytes >= budget && !sim.need_head_splice && sim.have_in_s &&
                    sim.next_in_s > sim.run_in_start_s) {
                    jumped_tail = 1;
                    phase_bytes = 0;
                    if (tail_seek_s > sim.next_in_s) {
                        int64_t prev_next_s = sim.next_in_s;
                        int64_t tail_seek_us = av_rescale_q(tail_seek_s, sr_tb, US);
                        if (rd->video_idx >= 0) {
                            r->fmt->streams[rd->video_idx]->discard = AVDISCARD_DEFAULT;
                        }
                        int seek_rc = plan_seek_run(r, ai, rd->video_idx, tail_seek_us, 0);
                        if (rd->video_idx >= 0) {
                            r->fmt->streams[rd->video_idx]->discard = AVDISCARD_ALL;
                        }
                        if (seek_rc < 0) {
                            res = 0;
                            goto cleanup;
                        }
                        pos_before = r->fmt->pb != NULL ? avio_tell(r->fmt->pb) : -1;
                        skip_before_s = prev_next_s - tick_tol;
                        plan_settle(&sum, INT64_MAX);
                        left_at = sum.place;
                        sum.place = -1;
                        sim.have_in_s = 0;
                        sim.sought_tail = 1;
                        sim.snap_after_jump = 1;
                        sim.n_tail_cand = 0;
                        sim.n_pre_pkts = 0;
                        sim.run_copied_any = 1;
                    }
                }
                av_packet_unref(r->pkt);
                int rc = read_on(r, r->pkt);
                if (rc == AVERROR_EOF) {
                    at_eof = 1;
                    break;
                }
                if (rc < 0) {
                    res = 0;
                    goto cleanup;
                }
                if (is_mp4_eof_half_packet(r, r->pkt)) {
                    continue;
                }
                if (r->fmt->pb != NULL && pos_before >= 0) {
                    int64_t cur_pos = avio_tell(r->fmt->pb);
                    if (cur_pos > pos_before) {
                        int64_t delta = cur_pos - pos_before;
                        unindexed_bytes += delta;
                        phase_bytes += delta;
                        pos_before = cur_pos;
                        if (phase_bytes > PHASE_CAP && (jumped_tail || sim.need_head_splice || !sim.have_in_s)) {
                            res = 0;
                            goto cleanup;
                        }
                    }
                }
                if (r->pkt->stream_index != ai) {
                    continue;
                }
                if (r->pkt->pos >= 0 && r->pkt->pos != sum.place) { // where a parser takes several out of one piece, only the first one says it
                    plan_settle(&sum, r->pkt->pos);
                    sum.place = r->pkt->pos;
                }
                int64_t ts = r->pkt->dts != AV_NOPTS_VALUE ? r->pkt->dts : r->pkt->pts;
                if (ts != AV_NOPTS_VALUE && near_us(ts, in->time_base) - r->start_us >= pkt_end_us) {
                    break;
                }
                if (skip_before_s != INT64_MIN && r->pkt->pts != AV_NOPTS_VALUE) {
                    int64_t raw_s = av_rescale_q(r->pkt->pts, in->time_base, sr_tb) - start_s;
                    if (raw_s < skip_before_s) {
                        continue;
                    }
                    plan_add_unread(&sum, left_at, FFMAX(raw_s - skip_before_s - tick_tol + SMART_FRAME_SIZE - 1, 0) / SMART_FRAME_SIZE,
                                    AAC_MOST * in->codecpar->ch_layout.nb_channels);
                    skip_before_s = INT64_MIN;
                }
                if (!plan_sim_step(&sim, r, in, r->pkt)) {
                    res = 0;
                    goto cleanup;
                }
                if (sim.audio_over) {
                    break;
                }
                int64_t shown_us = rel_us(r, in, r->pkt->pts);
                if (r->pkt->size > 0 && shown_us >= from_us && shown_us < until_us) {
                    plan_add(&sum, r->pkt);
                }
            }
            int64_t ends_at = at_eof && r->fmt->pb != NULL ? avio_size(r->fmt->pb) : -1;
            plan_settle(&sum, ends_at > 0 ? ends_at : INT64_MAX);
            total += is_told ? 0 : sum.bytes;
        }

        if (!plan_finish_run(&sim, is_final)) {
            res = 0;
            goto cleanup;
        }
        has_pending = sim.has_pending;
        pending_left_shape = sim.pending_left_shape;
        waits_s = sim.waits_s;
        emitted_any = sim.emitted_any;
        anew += sim.anew;
    }
    if (bytes != NULL) {
        *bytes = total + anew * (packet_bytes + SOUND_ROW);
    }

cleanup:
    for (int i = n_readers - 1; i >= 0; i--) {
        free(rds[i].gaps);
        if (rds[i].r != NULL) {
            av_packet_unref(rds[i].r->pkt);
            rds[i].r->video.index = rds[i].saved_video_idx;
            rds[i].r->audio[0].index = rds[i].saved_audio_idx;
            rds[i].r->n_audio = rds[i].saved_n_audio;
            if (rds[i].saved_discard != NULL) {
                for (unsigned s = 0; s < rds[i].n_streams; s++) {
                    rds[i].r->fmt->streams[s]->discard = rds[i].saved_discard[s];
                }
            }
        }
        free(rds[i].saved_discard);
        if (rds[i].slot != NULL) {
            release(rds[i].slot);
        }
    }
    free(rds);
    return res;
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
        int rc = r->eof ? AVERROR_EOF : read_on(r, r->pkt);
        if (rc == AVERROR_EOF) {
            r->eof = 1;
            rc = avcodec_send_packet(d->ctx, NULL);
        } else if (rc >= 0) {
            rc = r->pkt->stream_index == d->index && r->pkt->size > 0 ? send_sound(r, d, r->pkt) : 0;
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

int32_t pion_ffmpeg_web_reader_seek_video(int64_t h, int64_t at_us) {
    if (at_us < 0 || at_us > FAR_US / 2) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    int rc = PION_FFMPEG_E_NO_STREAM;
    if (r->video.index >= 0 && r->video.ctx != NULL) {
        av_packet_unref(r->pkt);
        flush_decoder(r->video.ctx, r->frame);
        forget_place(r);
        r->video.done = 0;
        r->video.next_us = at_us;
        r->eof = 0;
        r->skip_us = PION_FFMPEG_UNKNOWN;
        rc = go_to(r, at_us + r->start_us, PION_FFMPEG_UNKNOWN);
    }
    release(s);
    return rc < 0 ? status_of(rc) : 0;
}

// A raw read returns just one picture. Keep the key packet of the next
// edit until all delayed pictures from the previous one have been returned.
static int raw_video_packet(reader_t *r, AVPacket *p) {
    note_video_edit_pkt(r, p);
    int rc = avcodec_send_packet(r->video.ctx, p);
    av_packet_unref(p);
    return rc < 0 && rc != AVERROR_EOF && !damaged(rc) ? status_of(rc) : 0;
}

int32_t pion_ffmpeg_web_reader_video(int64_t h, int64_t cut_end_us, int64_t stop_us, int64_t *info) {
    if (info == NULL) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    memset(info, 0, 10 * sizeof(*info));
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_READER);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    reader_t *r = s->obj;
    decoder_t *d = &r->video;
    av_frame_unref(r->frame);
    if (d->index < 0 || d->ctx == NULL) {
        release(s);
        return PION_FFMPEG_E_NO_STREAM;
    }
    const AVStream *st = r->fmt->streams[d->index];
    int32_t out = 0;
    for (;;) {
        int rc = avcodec_receive_frame(d->ctx, r->frame);
        if (rc == 0) {
            avi_best_effort(r, d->index, r->frame);
            if (r->frame->format != AV_PIX_FMT_YUV420P && r->frame->format != AV_PIX_FMT_YUVJ420P) {
                av_frame_unref(r->frame);
                out = web_fail(PION_FFMPEG_E_JOIN_OPEN, "video: raw bridge decoder returned non-yuv420p frame");
                break;
            }
            int64_t ts = r->frame->best_effort_timestamp;
            int64_t dur = r->frame->duration > 0 ? near_us(r->frame->duration, st->time_base) : 0;
            int64_t pts_us = ts == AV_NOPTS_VALUE ? d->next_us : clamp_us(near_us(ts, st->time_base) - r->start_us);
            d->next_us = clamp_us(pts_us + dur);
            for (int i = 0; i < 3; i++) {
                info[i * 2] = (int64_t)(uintptr_t)r->frame->data[i];
                info[i * 2 + 1] = r->frame->linesize[i];
            }
            info[6] = r->frame->width;
            info[7] = r->frame->height;
            info[8] = pts_us;
            info[9] = dur;
            out = 1;
            break;
        }
        if (rc == AVERROR_EOF) {
            if (r->video_draining) {
                avcodec_flush_buffers(d->ctx);
                reset_video_edit_jump(r);
                r->video_draining = 0;
                out = raw_video_packet(r, r->edit_pkt);
                if (out < 0) {
                    break;
                }
                continue;
            }
            d->done = 1;
            out = 0;
            break;
        }
        if (rc != AVERROR(EAGAIN)) {
            if (damaged(rc)) {
                continue;
            }
            out = status_of(rc);
            break;
        }
        if (d->done) {
            out = 0;
            break;
        }
        if (r->eof) {
            rc = avcodec_send_packet(d->ctx, NULL);
            if (rc < 0 && rc != AVERROR_EOF && !damaged(rc)) {
                out = status_of(rc);
                break;
            }
            continue;
        }
        rc = read_on(r, r->pkt);
        if (rc == AVERROR_EOF) {
            r->eof = 1;
            avcodec_send_packet(d->ctx, NULL);
            continue;
        }
        if (rc < 0) {
            out = status_of(rc);
            break;
        }
        if (r->pkt->stream_index != d->index || r->pkt->size <= 0) {
            av_packet_unref(r->pkt);
            continue;
        }
        int64_t pkt_ts = r->pkt->dts != AV_NOPTS_VALUE ? r->pkt->dts : r->pkt->pts;
        int64_t pkt_pts = r->pkt->pts != AV_NOPTS_VALUE ? r->pkt->pts : r->pkt->dts;
        int64_t dts_us = pkt_ts != AV_NOPTS_VALUE ? clamp_us(near_us(pkt_ts, st->time_base) - r->start_us) : INT64_MIN;
        int64_t p_us = pkt_pts != AV_NOPTS_VALUE ? clamp_us(near_us(pkt_pts, st->time_base) - r->start_us) : INT64_MIN;
        int is_clean_stop = cut_end_us >= 0 && (r->pkt->flags & AV_PKT_FLAG_KEY) != 0 &&
                            is_no_leading_break(st->codecpar, r->pkt) && p_us >= cut_end_us - CUT_NEAR_US;
        int is_past_stop = stop_us >= 0 && dts_us >= stop_us;
        if (is_clean_stop || is_past_stop) {
            av_packet_unref(r->pkt);
            r->eof = 1;
            avcodec_send_packet(d->ctx, NULL);
            continue;
        }
        if (is_video_edit_jump(r, r->pkt) && several_ranges(r, r->fmt->streams[d->index]) &&
            !same_video_range(r, r->pkt, NULL)) {
            rc = avcodec_send_packet(d->ctx, NULL);
            if (rc < 0) {
                av_packet_unref(r->pkt);
                out = status_of(rc);
                break;
            }
            av_packet_move_ref(r->edit_pkt, r->pkt);
            r->video_draining = 1;
        } else {
            out = raw_video_packet(r, r->pkt);
            if (out < 0) {
                break;
            }
        }
    }
    release(s);
    return out;
}

// From when on the file no longer has all that its index names. Only the index of MP4 and MOV tells where each packet lies.
// It goes by the times of decoding: no picture that is missing is shown before it would be decoded.
static int64_t missing_from(const reader_t *r, AVStream *st, int64_t *hidden) {
    const MOVContext *mov = strstr(r->fmt->iformat->name, "mp4") != NULL ? r->fmt->priv_data : NULL;
    // With a full table of fragments FFmpeg reads their indexes on demand. A later one may overlap
    // the one before it, so even where the index so far has no hidden pictures, allow for them.
    *hidden = mov != NULL && mov->frag_index.complete;
    int64_t from = PION_FFMPEG_UNKNOWN;
    int64_t size = mov != NULL && r->fmt->pb != NULL ? avio_size(r->fmt->pb) : -1;
    int n = size >= 0 ? avformat_index_get_entries_count(st) : 0;
    for (int i = 0; i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        if (e != NULL && (e->flags & AVINDEX_DISCARD_FRAME)) {
            *hidden = 1;
        }
        if (e != NULL && e->pos > size - e->size) {
            int64_t us = FFMAX(clamp_us(rel_us(r, st, e->timestamp)), 0);
            from = from == PION_FFMPEG_UNKNOWN ? us : FFMIN(from, us);
        }
    }
    return from;
}

// The start of a packet, long enough for the headers and messages that go before its first slice.
#define START_BYTES 4096
// Each is read while the file is opened. No film that somebody cut has as many.
#define MOST_STARTS 256

// Whether the codec's headers, of which a browser gets the first ones alone, are the same for all of a track. Clips of
// several encoders, joined as they are, have a sample description each.
static int is_described_once(const reader_t *r, const AVStream *st) {
    const MOVStreamContext *sc = is_container(r, "mov") ? st->priv_data : NULL;
    if (sc != NULL && sc->stsd_count > 1 && (sc->extradata == NULL || sc->extradata_size == NULL)) {
        return 0; // nothing tells
    }
    for (int i = 1; sc != NULL && i < sc->stsd_count; i++) {
        const int n = sc->extradata_size[0];
        if (sc->extradata_size[i] != n || (n > 0 && memcmp(sc->extradata[i], sc->extradata[0], (size_t)n) != 0)) {
            return 0;
        }
    }
    return 1;
}

// Whether a browser can decode each range of an edit list by itself. It refuses H.264 that does not begin with an IDR
// picture, which the index does not tell from other key pictures. HEVC and the others start at each of theirs.
static int starts_anew(const reader_t *r, AVStream *st) {
    AVIOContext *io = r->fmt->pb;
    if (st->codecpar->codec_id != AV_CODEC_ID_H264) {
        return 1;
    }
    uint8_t *start = av_mallocz(START_BYTES + AV_INPUT_BUFFER_PADDING_SIZE);
    const int64_t at = avio_tell(io);
    const int n = avformat_index_get_entries_count(st), hidden_key = AVINDEX_KEYFRAME | AVINDEX_DISCARD_FRAME;
    int all = start != NULL, starts = 0;
    const AVIndexEntry *last = NULL;
    for (int i = 0; all && i < n; i++) {
        const AVIndexEntry *e = avformat_index_get_entry(st, i);
        // See is_video_edit_jump. A chunk out of file order looks like a jump too: FFmpeg may get a film without need then.
        int jumps = starts == 0 || (last->flags & hidden_key) == hidden_key || e->timestamp <= last->timestamp || e->pos <= last->pos;
        if ((e->flags & AVINDEX_KEYFRAME) != 0 && jumps) {
            AVPacket p = {.data = start, .size = FFMIN(e->size, START_BYTES)};
            all = starts++ < MOST_STARTS && avio_seek(io, e->pos, SEEK_SET) == e->pos && avio_read(io, start, p.size) == p.size &&
                  is_clean_break(st->codecpar, &p);
        }
        last = e;
    }
    avio_seek(io, at, SEEK_SET);
    av_free(start);
    return all;
}

// When the last packet ends that the index names, as if it were as long as the one before. The index of MP4 in fragments is
// made of those that are there, whatever a list at the beginning of the file says of others.
static int64_t indexed_until(const reader_t *r, AVStream *st) {
    int n = avformat_index_get_entries_count(st);
    const AVIndexEntry *last = n > 0 ? avformat_index_get_entry(st, n - 1) : NULL;
    const AVIndexEntry *before = n > 1 ? avformat_index_get_entry(st, n - 2) : last;
    if (last == NULL || before == NULL) {
        return PION_FFMPEG_UNKNOWN;
    }
    int64_t us = clamp_us(rel_us(r, st, last->timestamp));
    return FFMAX(clamp_us(us + (us - clamp_us(rel_us(r, st, before->timestamp)))), 0);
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
        // Without a decoder FFmpeg may not have seen what the pictures say; AV1 still has its parser enabled, which
        // reads color_config from the sequence header OBU. The enum may have no sign: -1 by itself.
        info[6] = par->color_space;
        if (!is_matrix(par->color_space) &&
            (par->color_space != AVCOL_SPC_UNSPECIFIED ||
             (avcodec_find_decoder(par->codec_id) == NULL && par->codec_id != AV_CODEC_ID_AV1))) {
            info[6] = -1;
        }
        info[7] = full_pixels(par);
        info[8] = missing_from(r, r->fmt->streams[index], &info[11]);
        info[9] = indexed_until(r, r->fmt->streams[index]);
        info[10] = par->codec_type == AVMEDIA_TYPE_VIDEO && several_ranges(r, r->fmt->streams[index]);
        info[12] = is_described_once(r, r->fmt->streams[index]) && (!info[10] || starts_anew(r, r->fmt->streams[index]));
        n = par->extradata_size;
        if (n > 0) {
            *out = malloc((size_t)n);
            if (*out == NULL) {
                n = PION_FFMPEG_E_NOMEM;
            } else {
                memcpy(*out, par->extradata, (size_t)n);
                if (old_studio_range(r->fmt, par, *out, NULL)) {
                    info[7] = 0;
                }
            }
        }
    }
    release(s);
    return n;
}

#include "pion_ffmpeg_web_gif.h"
