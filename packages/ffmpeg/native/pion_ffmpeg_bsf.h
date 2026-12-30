// Bitstream filters (FFmpeg's `-bsf`): they change packets, or leave some out, without decoding them. A part of
// `pion_ffmpeg.c`, included once, at its end: the remuxer calls it.
//
// The caller's rules say which filters go on which stream, in FFmpeg's own words. A filter has to be in `BSFS`, is made
// here one by one (never by `av_bsf_list_parse_str`, which takes whatever the library has, drops the options of a filter
// that has none and cannot tell which option was wrong), and is opened before the output is created.

#ifndef PION_FFMPEG_BSF_H
#define PION_FFMPEG_BSF_H

#include <libavcodec/bsf.h>
#include <libavutil/intreadwrite.h>
#include <stdarg.h>

#define BSF_MOST 16 // filters of one stream that a caller may name

// Every filter that may be used. Each one, and `cbs*.c` which many are made of, was read in FFmpeg 5.1, 6.1, 7.1, 8.0 and
// 9.1: none opens a file or a connection, loads code, looks up a codec by its name, needs a device or sleeps. One that a
// later FFmpeg adds is refused until somebody has read it. Not here: lcevc_merge, which takes two streams; source and
// sink, which are the ends of a graph of such filters; eia608_to_smpte436m and smpte436m_to_eia608, one end of which is a
// data stream, and those are not copied.
static const char *const BSFS[] = {
    // Write numbers into headers. Their options are numbers, but for `sei_user_data` of h264_metadata, whose text goes
    // into the stream itself.
    "apv_metadata", "av1_metadata", "h264_metadata", "hevc_metadata", "lcevc_metadata", "mpeg2_metadata", "opus_metadata",
    "prores_metadata", "vp9_metadata", "vvc_metadata",
    // Put the same data another way: start codes or lengths, headers in the packets or beside them, one packet or several.
    // Options: numbers and flags.
    "aac_adtstoasc", "av1_frame_merge", "av1_frame_split", "dump_extra", "evc_frame_merge", "extract_extradata",
    "h264_mp4toannexb", "hapqa_extract", "hevc_mp4toannexb", "mpeg4_unpack_bframes", "pcm_rechunk", "pgs_frame_merge",
    "remove_extra", "vp9_raw_reorder", "vp9_superframe", "vp9_superframe_split", "vvc_mp4toannexb",
    // Leave parts out. `filter_units` takes lists of numbers, `side_data` and `trim` names of kinds and numbers.
    "chomp", "dca_core", "dovi_rpu", "dovi_split", "eac3_core", "filter_units", "h264_redundant_pps", "side_data", "trim",
    "truehd_core",
    // Another codec for the same data, or a header that its files want. `jpegapp` takes the header itself, in hexadecimal.
    "ahx_to_mp2", "imxdump", "jpegapp", "media100_to_mjpegb", "mjpeg2jpeg", "mjpegadump", "mov2textsub", "mp3decomp",
    "text2movsub",
    // Times. The expressions of `setts` and `noise` are arithmetic (`libavutil/eval.c`).
    "dts2pts", "setts",
    // Do nothing, damage on purpose, or write to FFmpeg's log alone.
    "dv_error_marker", "noise", "null", "showinfo", "trace_headers",
};

// What went wrong last on this thread, for `strerror` to name the filter, or the input option (`pion_ffmpeg_input.h`).
typedef struct bsf_why {
    int32_t code;
    char text[512]; // with what `elsewhere` says
} bsf_why_t;
static _Thread_local bsf_why_t t_bsf;

// A newer error of the same code is told in its own words. The words of any other stay, as `message()` promises.
static void forget_bsf(int32_t code) {
    if (t_bsf.code == code) {
        t_bsf.code = 0;
    }
}

static int32_t bsf_says(int32_t code, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(t_bsf.text, sizeof(t_bsf.text), format, args);
    va_end(args);
    t_bsf.code = code;
    if (t_why.code == code) {
        t_why.code = 0;
    }
    return code;
}

static int bsf_why(int32_t code, char *buf, size_t cap) {
    if (code == 0 || t_bsf.code != code) {
        return 0;
    }
    av_strlcpy(buf, t_bsf.text, cap);
    return 1;
}

// NO_CODEC, always by one of these two, so that `strerror` never names the one of an earlier failure.
static int32_t no_decoder(enum AVCodecID id) {
    return bsf_says(PION_FFMPEG_E_NO_CODEC, "this FFmpeg build has no decoder for %s%s", avcodec_get_name(id), PION_FFMPEG_ELSEWHERE);
}

static int32_t no_encoder(const char *name, enum AVCodecID id) {
    if (strcmp(name, "libsvtav1") == 0 || (name[0] == 0 && id == AV_CODEC_ID_AV1)) {
        return bsf_says(PION_FFMPEG_E_NO_CODEC,
                        "this FFmpeg build cannot encode AV1, it has no libsvtav1: take a `full` build of this package's bundled/, "
                        "or build `slim-av1` there (sh build.sh <target> slim-av1 <directory>)");
    }
    if (name[0] == 0 && id == AV_CODEC_ID_NONE) {
        return bsf_says(PION_FFMPEG_E_NO_CODEC, "the container has no usual encoder for this stream: name one");
    }
    const AVCodec *named = name[0] != 0 ? avcodec_find_encoder_by_name(name) : NULL;
    if (lacks_card(named)) {
        return bsf_says(PION_FFMPEG_E_NO_CODEC, NO_CARD, named->name, or_else(named->id).s);
    }
    const char *usual = id == AV_CODEC_ID_H264 ? "libx264" : id == AV_CODEC_ID_HEVC ? "libx265" : "";
    return bsf_says(PION_FFMPEG_E_NO_CODEC, "this FFmpeg build has no encoder %s%s%s", name[0] != 0 ? "" : "for ",
                    name[0] != 0 ? bsf_name(name).s : avcodec_get_name(id), elsewhere(name[0] != 0 ? name : usual));
}

static int bsf_allowed(const char *name) {
    for (size_t i = 0; i < sizeof(BSFS) / sizeof(BSFS[0]); i++) {
        if (strcmp(BSFS[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

// The filters of one stream of the output: one chain from its first packet to its last, also where several inputs follow
// each other in it. Those have the same codec headers, or they could not (`check_join`).
struct bsf_chain {
    AVBSFContext *at[BSF_MOST + 1]; // one more: see `bsf_for`
    AVPacket *got[BSF_MOST + 1];    // what each one gave
    int n;
    AVPacket *given; // times alone: of the last packet given, in the ticks of the filters ...
    int64_t pts, dts, duration; // ... and in those of the output, which may be finer
    int64_t last_dts;           // ticks of the output, UNKNOWN = none yet
    int64_t took, gave;         // packets
    int shape;                  // the filters say how wide a pixel is
};

static void bsf_free(bsf_chain_t **chain) {
    bsf_chain_t *c = *chain;
    for (int i = 0; c != NULL && i < c->n; i++) {
        av_bsf_free(&c->at[i]);
        av_packet_free(&c->got[i]);
    }
    if (c != NULL) {
        av_packet_free(&c->given);
    }
    free(c);
    *chain = NULL;
}

// Sets `options` (`key=value:key=value`, the first ones also as values alone) as `av_opt_set_from_string` does.
static int32_t bsf_options(AVBSFContext *f, const char *options) {
    const char *name = f->filter->name;
    if (f->filter->priv_class == NULL) {
        return bsf_says(PION_FFMPEG_E_BSF_OPTION, "the bitstream filter %s has no options", name);
    }
    const AVOption *first = av_opt_next(f->priv_data, NULL);
    while (*options != 0) {
        char *key = NULL, *value = NULL;
        int rc = av_opt_get_key_value(&options, "=", ":", first != NULL ? AV_OPT_FLAG_IMPLICIT_KEY : 0, &key, &value);
        if (rc < 0) {
            return rc == AVERROR(ENOMEM) ? PION_FFMPEG_E_NOMEM
                                         : bsf_says(PION_FFMPEG_E_BSF_OPTION, "the options of the bitstream filter %s are no list of key=value: '%s'",
                                                    name, bsf_name(options).s);
        }
        const char *option = key != NULL ? key : first->name;
        rc = av_opt_set(f->priv_data, option, value, 0);
        int32_t st = rc >= 0                          ? 0
                     : rc == AVERROR(ENOMEM)          ? PION_FFMPEG_E_NOMEM
                     : rc == AVERROR_OPTION_NOT_FOUND
                         ? bsf_says(PION_FFMPEG_E_BSF_OPTION, "the bitstream filter %s has no option '%s'", name, bsf_name(option).s)
                         : bsf_says(PION_FFMPEG_E_BSF_OPTION, "the option %s of the bitstream filter %s cannot be '%s'",
                                    bsf_name(option).s, name, bsf_name(value).s);
        av_free(key);
        av_free(value);
        if (st != 0) {
            return st;
        }
        first = NULL;
        options += *options != 0;
    }
    return 0;
}

// Makes the filters of `text`, as FFmpeg's command line reads it: `name=key=value:key=value,name`.
static int32_t bsf_parse(const char *text, int most, bsf_chain_t **out) {
    bsf_chain_t *c = *out = calloc(1, sizeof(*c));
    if (c == NULL || (c->given = av_packet_alloc()) == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    c->last_dts = PION_FFMPEG_UNKNOWN;
    int32_t st = 0;
    for (int more = 1; more && st == 0;) {
        char *one = av_get_token(&text, ",");
        if (one == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        char *options = strchr(one, '=');
        if (options != NULL) {
            *options++ = 0;
        }
        // Quotes and backslashes are gone here, and what is looked up in the table is the name of the filter found.
        const AVBitStreamFilter *filter = av_bsf_get_by_name(one);
        if (!bsf_allowed(filter != NULL ? filter->name : one)) {
            st = bsf_says(PION_FFMPEG_E_BSF_REFUSED, "the bitstream filter '%s' is not one of those allowed", bsf_name(one).s);
        } else if (filter == NULL) {
            st = bsf_says(PION_FFMPEG_E_BSF_MISSING, "this FFmpeg build has no bitstream filter %s", one);
        } else if (c->n == most) {
            st = PION_FFMPEG_E_LIMIT;
        } else {
            c->got[c->n] = av_packet_alloc();
            int rc = av_bsf_alloc(filter, &c->at[c->n]);
            c->n++;
            st = rc < 0 || c->got[c->n - 1] == NULL ? PION_FFMPEG_E_NOMEM : 0;
        }
        if (st == 0 && options != NULL) {
            st = bsf_options(c->at[c->n - 1], options);
        }
        av_free(one);
        more = *text == ',';
        text += more;
    }
    return st;
}

// Reads a sequence parameter set, without the 3 of its `00 00 03`.
typedef struct bsf_bits {
    const uint8_t *at, *end; // what has not been read
    int more;                // others may follow before `end`, with start codes
    int zeros;               // so many bytes right before `at` are 0
    uint32_t last;           // the byte before `at`,
    int left;                // of which so many bits have not been read
    int short_;              // it ended too early
} bsf_bits_t;

static uint32_t bsf_u(bsf_bits_t *b, int n) {
    uint32_t v = 0;
    for (; n > 0; n--) {
        if (b->left == 0) {
            if (b->zeros > 1 && b->at < b->end && *b->at == 3) {
                b->at++;
                b->zeros = 0;
            }
            if (b->at == b->end || (b->more && b->zeros > 1 && *b->at < 3)) { // or the next start code
                b->short_ = 1;
                v <<= 1;
                continue;
            }
            b->last = *b->at++;
            b->zeros = b->last == 0 ? b->zeros + 1 : 0;
            b->left = 8;
        }
        v = v << 1 | (b->last >> --b->left & 1);
    }
    return v;
}

static uint32_t bsf_ue(bsf_bits_t *b) { // `se` takes the same bits
    int zeros = 0;
    while (bsf_u(b, 1) == 0) {
        if (++zeros > 31 || b->short_) {
            b->short_ = 1;
            return 0;
        }
    }
    return (1u << zeros) - 1u + bsf_u(b, zeros);
}

// Both: how large the coded picture is and what is cut off, in units of the chroma. `shown`: how wide and how high the
// rest is, how far from the left and from the top it begins, and what `bsf_h264_waits` says.
static int bsf_cut(bsf_bits_t *b, uint32_t w, uint32_t h, uint32_t unit_x, uint32_t unit_y, int64_t shown[5]) {
    int64_t cut[4] = {0, 0, 0, 0};
    if (bsf_u(b, 1)) {
        for (int i = 0; i < 4; i++) {
            cut[i] = bsf_ue(b);
        }
    }
    shown[0] = (int64_t)w - (cut[0] + cut[1]) * unit_x;
    shown[1] = (int64_t)h - (cut[2] + cut[3]) * unit_y;
    shown[2] = cut[0] * unit_x;
    shown[3] = cut[2] * unit_y;
    shown[4] = 0;
    return !b->short_ && w <= 65536 && h <= 65536 && shown[0] > 0 && shown[1] > 0;
}

// ITU-T H.264, E.1.1, which is behind that: so many pictures at most are decoded before one that is shown earlier. 0 = it does
// not say.
static int bsf_h264_waits(bsf_bits_t *b) {
    if (bsf_u(b, 1) == 0) {
        return 0;
    }
    bsf_u(b, bsf_u(b, 1) && bsf_u(b, 8) == 255 ? 32 : 0); // the shape of a pixel
    bsf_u(b, bsf_u(b, 1) ? 1 : 0);
    bsf_u(b, bsf_u(b, 1) && (bsf_u(b, 4), bsf_u(b, 1)) ? 24 : 0); // the colours
    for (int n = bsf_u(b, 1) ? 2 : 0; n > 0; n--) {
        bsf_ue(b);
    }
    bsf_u(b, bsf_u(b, 1) ? 65 : 0); // the rate
    int buffers = 0;
    for (int i = 0; i < 2; i++) {
        if (bsf_u(b, 1)) {
            uint32_t n = bsf_ue(b) + 1;
            bsf_u(b, 8);
            for (; n > 0 && !b->short_; n--) {
                bsf_ue(b);
                bsf_ue(b);
                bsf_u(b, 1);
            }
            bsf_u(b, 20);
            buffers = 1;
        }
    }
    bsf_u(b, 1 + buffers);
    int says = (int)bsf_u(b, 2) >> 1;
    for (int i = 0; i < 4; i++) {
        bsf_ue(b);
    }
    uint32_t waits = bsf_ue(b);
    return !says || b->short_ || waits > 16 ? 0 : (int)waits;
}

// ITU-T H.264, 7.3.2.1.1.
static int bsf_h264_shown(bsf_bits_t *b, int64_t shown[5]) {
    static const uint8_t HIGH[] = {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135};
    bsf_u(b, 8);
    uint32_t profile = bsf_u(b, 8), chroma = 1, separate = 0;
    bsf_u(b, 16);
    bsf_ue(b);
    if (memchr(HIGH, (int)profile, sizeof(HIGH)) != NULL) {
        chroma = bsf_ue(b);
        separate = chroma == 3 ? bsf_u(b, 1) : 0;
        bsf_ue(b);
        bsf_ue(b);
        bsf_u(b, 1);
        int lists = bsf_u(b, 1) == 0 ? 0 : chroma == 3 ? 12 : 8;
        for (int i = 0; i < lists; i++) {
            uint32_t next = 8, last = 8;
            for (int k = bsf_u(b, 1) == 0 ? 0 : i < 6 ? 16 : 64; k > 0 && next != 0; k--) {
                uint32_t v = bsf_ue(b); // 1, 2, 3, 4: 1, -1, 2, -2
                next = (last + (v & 1 ? (v + 1) / 2 : 0u - v / 2)) & 255u;
                last = next != 0 ? next : last;
            }
        }
    }
    bsf_ue(b);
    uint32_t order = bsf_ue(b);
    if (order == 0) {
        bsf_ue(b);
    } else if (order == 1) {
        bsf_u(b, 1);
        bsf_ue(b);
        bsf_ue(b);
        for (uint32_t n = bsf_ue(b); n > 0 && !b->short_; n--) {
            bsf_ue(b);
        }
    }
    bsf_ue(b);
    bsf_u(b, 1);
    uint32_t w = bsf_ue(b), h = bsf_ue(b), frames = bsf_u(b, 1);
    bsf_u(b, frames ? 1 : 2);
    if (w >= 4096 || h >= 4096 || chroma > 3) {
        return 0;
    }
    int grey = chroma == 0 || separate;
    if (!bsf_cut(b, (w + 1) * 16, (h + 1) * 16 * (2 - frames), !grey && chroma < 3 ? 2 : 1,
                 (!grey && chroma < 2 ? 2 : 1) * (2 - frames), shown)) {
        return 0;
    }
    shown[4] = bsf_h264_waits(b);
    return 1;
}

// ITU-T H.265, 7.3.2.2.1, behind the head of the unit and up to its number: how many sub-layers it has besides the first.
static uint32_t bsf_hevc_head(bsf_bits_t *b) {
    bsf_u(b, 4);
    uint32_t layers = bsf_u(b, 3), there[8];
    bsf_u(b, 1);
    bsf_u(b, 32);
    bsf_u(b, 32);
    bsf_u(b, 32);
    for (uint32_t i = 0; i < 8; i++) {
        there[i] = layers > 0 ? bsf_u(b, 2) : 0;
    }
    for (uint32_t i = 0; i < layers; i++) {
        for (int n = (there[i] & 2 ? 88 : 0) + (there[i] & 1 ? 8 : 0); n > 0; n -= 8) {
            bsf_u(b, 8);
        }
    }
    return layers;
}

static int bsf_hevc_shown(bsf_bits_t *b, int64_t shown[5]) {
    bsf_u(b, 16);
    bsf_hevc_head(b);
    bsf_ue(b);
    uint32_t chroma = bsf_ue(b);
    uint32_t separate = chroma == 3 ? bsf_u(b, 1) : 0;
    uint32_t w = bsf_ue(b), h = bsf_ue(b);
    int grey = chroma == 0 || separate;
    return chroma <= 3 && bsf_cut(b, w, h, !grey && chroma < 3 ? 2 : 1, !grey && chroma < 2 ? 2 : 1, shown);
}

// What is shown of the coded picture (`shown` as in `bsf_cut`), by the first sequence parameter set of the `n` bytes at `p`
// that makes sense; with `inside` by the first that has it begin inside, since there may be several, and only the slices
// say which one counts. 0 = there is none before the first slice. `prefix`: how many bytes of length are before each unit,
// 0 = there are start codes.
static int bsf_shown(int hevc, int prefix, const uint8_t *p, int64_t n, int inside, int64_t shown[5]) {
    const uint8_t *end = p + n;
    for (int64_t len = 0; end - p > prefix + 1; p += len) {
        if (prefix > 0) {
            len = 0;
            for (int i = 0; i < prefix; i++) {
                len = len << 8 | *p++;
            }
            if (len > end - p) {
                return 0;
            }
        } else {
            while (end - p > 4 && AV_RB24(p) != 1) {
                p++;
            }
            if (end - p <= 4) {
                return 0;
            }
            p += 3;
        }
        int64_t size = prefix > 0 ? len : end - p; // with start codes what follows too
        if (size < 2) {
            continue;
        }
        int kind = hevc ? AV_RB16(p) >> 3 & 0xfff : p[0] & 31; // HEVC: with the layer, 0 for what everybody shows
        if (kind == (hevc ? 33 << 6 : 7)) {
            bsf_bits_t b = {.at = p, .end = p + size, .more = 1};
            if ((hevc ? bsf_hevc_shown(&b, shown) : bsf_h264_shown(&b, shown)) && (!inside || shown[2] > 0 || shown[3] > 0)) {
                return 1;
            }
        }
        if (hevc ? kind < 32 << 6 : kind >= 1 && kind <= 5) {
            return 0;
        }
    }
    return 0;
}

// The same by a codec header of `n` bytes, in the form of MP4 (`avcC`, `hvcC`) or with start codes.
static int bsf_header_shown(int hevc, const uint8_t *p, int64_t n, int inside, int64_t shown[5]) {
    int64_t head = hevc ? 23 : 6; // up to the first length (HEVC: the first kind)
    if (p == NULL || n <= head || (hevc ? p[0] == 0 && p[1] == 0 && p[2] <= 1 : p[0] != 1)) { // as in `unit_prefix`
        return p != NULL && bsf_shown(hevc, 0, p, n, inside, shown);
    }
    const uint8_t *end = p + n;
    int kinds = hevc ? p[22] : 1, sets = hevc ? 0 : p[5] & 31;
    p += head;
    for (; kinds > 0; kinds--) {
        if (hevc) {
            if (end - p < 3) {
                return 0;
            }
            sets = AV_RB16(p + 1);
            p += 3;
        }
        for (; sets > 0; sets--) {
            if (end - p < 2 || end - p - 2 < AV_RB16(p)) {
                return 0;
            }
            int len = 2 + AV_RB16(p);
            if (bsf_shown(hevc, 2, p, len, inside, shown)) {
                return 1;
            }
            p += len;
        }
    }
    return 0;
}

// Whether what is shown begins inside the coded picture, since the stream cuts something off at the left or at the top:
// by any of the headers that `pkt` brings, or with NULL of those of the stream.
static int begins_inside(const AVCodecParameters *par, const AVPacket *pkt) {
    int hevc = par->codec_id == AV_CODEC_ID_HEVC;
    int64_t shown[5];
    if (!hevc && par->codec_id != AV_CODEC_ID_H264) {
        return 0;
    }
    if (pkt == NULL) {
        return bsf_header_shown(hevc, par->extradata, par->extradata_size, 1, shown);
    }
    size_t n = 0;
    const uint8_t *head = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &n);
    return (pkt->size > 0 && bsf_shown(hevc, unit_prefix(par), pkt->data, pkt->size, 1, shown)) ||
           bsf_header_shown(hevc, head, (int64_t)n, 1, shown);
}

// The same as `bsf_h264_waits` of MPEG-4 (ISO/IEC 14496-2, 6.2.3) and MPEG-2 (ISO/IEC 13818-2, 6.2.2.3), where it is one at
// most.
static int bsf_mpeg_waits(int mpeg4, const uint8_t *p, int n) {
    for (int i = 0; i + 10 <= n; i++) {
        if (AV_RB24(p + i) != 1 || (mpeg4 ? p[i + 3] >> 4 != 2 : p[i + 3] != 0xB5 || p[i + 4] >> 4 != 1)) {
            continue;
        }
        if (!mpeg4) {
            return p[i + 9] >> 7 == 0;
        }
        const uint64_t bits = (uint64_t)AV_RB32(p + i + 4) << 32 | (uint64_t)AV_RB16(p + i + 8) << 16; // MPEG-4 puts no bytes in between
        int at = 9;
        at += bits << at >> 63 ? 8 : 1;
        at += bits << at >> 60 == 15 ? 20 : 4; // the shape of a pixel
        return bits << at >> 63 && !(bits << (at + 3) >> 63);
    }
    return 0;
}

// How many pictures are decoded before one that is shown earlier, as the header of the film says. 0 = it does not, or it is
// another codec.
static int waits_by_header(const AVCodecParameters *par) {
    int64_t shown[5];
    if (par->codec_id == AV_CODEC_ID_MPEG4 || par->codec_id == AV_CODEC_ID_MPEG2VIDEO) {
        return bsf_mpeg_waits(par->codec_id == AV_CODEC_ID_MPEG4, par->extradata, par->extradata_size);
    }
    return par->codec_id == AV_CODEC_ID_H264 && bsf_header_shown(0, par->extradata, par->extradata_size, 0, shown) ? (int)shown[4] : 0;
}

// What a `*_metadata` filter writes into the stream, for the container to say too: FFmpeg leaves that as it was, and
// players believe an MP4's own words rather than those in the stream. Colours, the shape of a pixel, the picture's size.
static int bsf_number(const AVBSFContext *f, const char *option, int64_t *to) {
    return av_opt_get_int(f->priv_data, option, 0, to) >= 0 && *to >= 0;
}

static int bsf_ratio(const AVBSFContext *f, const char *option, AVRational *to) {
    return av_opt_get_q(f->priv_data, option, 0, to) >= 0 && to->num > 0 && to->den > 0;
}

static int32_t bsf_labels(bsf_chain_t *c, const AVBSFContext *f) {
    static const enum AVColorSpace OF_VP9[] = {AVCOL_SPC_UNSPECIFIED, AVCOL_SPC_BT470BG,    AVCOL_SPC_BT709,       AVCOL_SPC_SMPTE170M,
                                               AVCOL_SPC_SMPTE240M,   AVCOL_SPC_BT2020_NCL, AVCOL_SPC_UNSPECIFIED, AVCOL_SPC_RGB};
    AVCodecParameters *par = f->par_out;
    int64_t v = 0;
    int colours = 0;
    // The numbers are those of ITU-T H.273 in the stream and in FFmpeg alike. 0 is no colour there but `Reserved`.
    if (bsf_number(f, "colour_primaries", &v) || bsf_number(f, "color_primaries", &v)) {
        par->color_primaries = v == 0 ? AVCOL_PRI_UNSPECIFIED : (enum AVColorPrimaries)v;
        colours = 1;
    }
    if (bsf_number(f, "transfer_characteristics", &v) || bsf_number(f, "color_trc", &v)) {
        par->color_trc = v == 0 ? AVCOL_TRC_UNSPECIFIED : (enum AVColorTransferCharacteristic)v;
        colours = 1;
    }
    if (bsf_number(f, "matrix_coefficients", &v)) {
        par->color_space = (enum AVColorSpace)v;
        colours = 1;
    } else if (bsf_number(f, "colorspace", &v)) { // ProRes: 0 is unknown
        par->color_space = v == 0 ? AVCOL_SPC_UNSPECIFIED : (enum AVColorSpace)v;
    } else if (bsf_number(f, "color_space", &v) && v < (int64_t)(sizeof(OF_VP9) / sizeof(OF_VP9[0]))) {
        par->color_space = OF_VP9[v];
    }
    int h26x = par->codec_id == AV_CODEC_ID_H264 || par->codec_id == AV_CODEC_ID_HEVC;
    if (bsf_number(f, "video_full_range_flag", &v) || bsf_number(f, "color_range", &v) || bsf_number(f, "full_range_flag", &v)) {
        par->color_range = v != 0 ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    } else if (h26x && par->color_range == AVCOL_RANGE_UNSPECIFIED && (colours || bsf_number(f, "video_format", &v))) {
        par->color_range = AVCOL_RANGE_MPEG; // the headers cannot name any of the others without it
    }
    AVRational q = {0, 1};
    if (bsf_ratio(f, "sample_aspect_ratio", &q)) {
        par->sample_aspect_ratio = q;
        c->shape = 1;
    } else if (bsf_ratio(f, "display_aspect_ratio", &q) && par->width > 0 && par->height > 0) {
        // MPEG-2 has three, and writes square pixels for any other.
        static const AVRational KNOWN[] = {{4, 3}, {16, 9}, {221, 100}};
        AVRational turned = {par->height, par->width};
        par->sample_aspect_ratio = (AVRational){1, 1};
        for (int i = 0; i < 3; i++) {
            if (av_cmp_q(q, KNOWN[i]) == 0) {
                par->sample_aspect_ratio = av_mul_q(q, turned);
            }
        }
        c->shape = 1;
    }
    static const char *const SIZES[] = {"crop_left", "crop_right", "crop_top", "crop_bottom", "width", "height"};
    for (int i = 0; h26x && i < 6; i++) {
        if (bsf_number(f, SIZES[i], &v)) {
            int64_t shown[5]; // it is of H.264 or HEVC
            if (!bsf_header_shown(par->codec_id == AV_CODEC_ID_HEVC, par->extradata, par->extradata_size, 0, shown)) {
                return bsf_says(PION_FFMPEG_E_BSF_STREAM,
                                "the bitstream filter %s cannot crop this stream: its headers do not say how large it is", f->filter->name);
            }
            par->width = (int)shown[0];
            par->height = (int)shown[1];
            break;
        }
    }
    return 0;
}

static int bsf_is_metadata(const AVBSFContext *f) {
    size_t len = strlen(f->filter->name);
    return len > 9 && strcmp(f->filter->name + len - 9, "_metadata") == 0 && f->par_out->codec_type == AVMEDIA_TYPE_VIDEO;
}

// FFmpeg's `mov2textsub` and `text2movsub` take any packet and go on calling the codec what it was, so that nobody could
// read the file. 0: `f` is not for `id`; else the codec that comes out, or `id` for every other filter.
static enum AVCodecID bsf_text(const AVBSFContext *f, enum AVCodecID id) {
    if (strcmp(f->filter->name, "mov2textsub") == 0) {
        return id == AV_CODEC_ID_MOV_TEXT ? AV_CODEC_ID_TEXT : AV_CODEC_ID_NONE;
    }
    if (strcmp(f->filter->name, "text2movsub") == 0) {
        return id == AV_CODEC_ID_TEXT || id == AV_CODEC_ID_SUBRIP ? AV_CODEC_ID_MOV_TEXT : AV_CODEC_ID_NONE;
    }
    return id;
}

static int32_t bsf_relabel(AVCodecParameters *par, enum AVCodecID id) {
    // White, centred, at the bottom, 18 high, `Serif`: what FFmpeg's encoder says when nobody says anything else.
    static const uint8_t PLAIN[48] = {0, 0, 0, 0, 1, 0xFF, 0, 0,    0,    0,    0,    0,    0, 0, 0,    0,   0,   0,   0,   0, 0, 0, 0, 1,
                                      0, 18, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 18, 'f', 't', 'a', 'b', 0, 1, 0, 1, 5, 'S', 'e', 'r', 'i', 'f'};
    int mp4 = id == AV_CODEC_ID_MOV_TEXT;
    av_freep(&par->extradata);
    par->extradata_size = 0;
    par->codec_id = id;
    if (mp4) {
        par->extradata = av_mallocz(sizeof(PLAIN) + AV_INPUT_BUFFER_PADDING_SIZE);
        if (par->extradata == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        memcpy(par->extradata, PLAIN, sizeof(PLAIN));
        par->extradata_size = (int)sizeof(PLAIN);
    }
    return 0;
}

// Opens the filters for packets of `par` with times in `tb`. What comes out of them is in `par_out` and `time_base_out`
// of the last one.
static int32_t bsf_open(bsf_chain_t *c, const AVCodecParameters *par, AVRational tb) {
    for (int i = 0; i < c->n; i++) {
        AVBSFContext *f = c->at[i];
        const enum AVCodecID *ids = f->filter->codec_ids;
        while (ids != NULL && *ids != AV_CODEC_ID_NONE && *ids != par->codec_id) {
            ids++;
        }
        enum AVCodecID text = bsf_text(f, par->codec_id);
        if ((ids != NULL && *ids == AV_CODEC_ID_NONE) || text == AV_CODEC_ID_NONE) {
            return bsf_says(PION_FFMPEG_E_BSF_STREAM, "the bitstream filter %s does not take %s", f->filter->name,
                            avcodec_get_name(par->codec_id));
        }
        int rc = avcodec_parameters_copy(f->par_in, par);
        f->time_base_in = tb;
        rc = rc < 0 ? rc : av_bsf_init(f);
        if (rc == AVERROR(ENOMEM)) {
            return PION_FFMPEG_E_NOMEM;
        }
        if (rc < 0) {
            char why[AV_ERROR_MAX_STRING_SIZE] = "";
            av_strerror(rc, why, sizeof(why));
            return bsf_says(PION_FFMPEG_E_BSF_STREAM, "the bitstream filter %s does not take this %s stream, or not with these options: %s",
                            f->filter->name, avcodec_get_name(par->codec_id), why);
        }
        if (f->par_out->codec_type != par->codec_type) { // the remuxer has sorted it by its kind already
            return bsf_says(PION_FFMPEG_E_BSF_STREAM, "the bitstream filter %s makes a stream of another kind", f->filter->name);
        }
        int32_t st = text != par->codec_id ? bsf_relabel(f->par_out, text) : bsf_is_metadata(f) ? bsf_labels(c, f) : 0;
        if (st != 0) {
            return st;
        }
        par = f->par_out;
        tb = f->time_base_out;
    }
    return 0;
}

static const AVBSFContext *bsf_last(const bsf_chain_t *c) { return c->at[c->n - 1]; }

static int bsf_failed(const AVBSFContext *f, int rc) {
    if (rc == AVERROR(ENOMEM)) {
        return rc;
    }
    char why[AV_ERROR_MAX_STRING_SIZE] = "";
    av_strerror(rc, why, sizeof(why));
    return bsf_says(PION_FFMPEG_E_BSF_FAILED, "the bitstream filter %s failed on a packet: %s", f->filter->name, why);
}

typedef int (*bsf_write_t)(void *to, AVPacket *pkt);

// Gives `pkt` (NULL at the end) to filter `i`, and all that comes out of the last one to `write`.
static int bsf_run(bsf_chain_t *c, int i, AVPacket *pkt, bsf_write_t write, void *to) {
    AVBSFContext *f = c->at[i];
    int rc = av_bsf_send_packet(f, pkt);
    if (rc < 0) {
        return bsf_failed(f, rc);
    }
    while (1) {
        rc = av_bsf_receive_packet(f, c->got[i]);
        if (rc == AVERROR(EAGAIN)) {
            return 0;
        }
        int over = rc == AVERROR_EOF;
        if (rc < 0 && !over) {
            return bsf_failed(f, rc);
        }
        rc = 0;
        if (i + 1 < c->n) {
            // One without a byte would be the end to the next filter.
            rc = over || c->got[i]->size > 0 ? bsf_run(c, i + 1, over ? NULL : c->got[i], write, to) : 0;
        } else if (!over) {
            c->gave++;
            rc = write(to, c->got[i]);
        }
        av_packet_unref(c->got[i]);
        if (rc < 0 || over) {
            return rc;
        }
    }
}

// Takes a packet with times in `tb`, those of the output. The filters see them in the ticks of the input, as with
// FFmpeg's command line: an expression of `setts` counts in those.
static int bsf_give(bsf_chain_t *c, AVPacket *pkt, AVRational tb, bsf_write_t write, void *to) {
    c->pts = pkt->pts;
    c->dts = pkt->dts;
    c->duration = pkt->duration;
    av_packet_rescale_ts(pkt, tb, c->at[0]->time_base_in);
    c->given->pts = pkt->pts;
    c->given->dts = pkt->dts;
    c->given->duration = pkt->duration;
    c->took++;
    return bsf_run(c, 0, pkt, write, to);
}

// Keeps the decode times in order, in `tb`. `strict`: no two packets of a stream may be decoded at once.
static int bsf_order(bsf_chain_t *c, AVPacket *pkt, AVRational tb, int strict) {
    int64_t least = c->last_dts == PION_FFMPEG_UNKNOWN ? pkt->dts : c->last_dts + (strict != 0);
    if (pkt->dts < least) { // rounding, or one packet that became several; more than that is no order to write in
        if (near_us(least - pkt->dts, tb) > 1000000) {
            return bsf_says(PION_FFMPEG_E_BSF_FAILED, "the bitstream filter %s sets the time of a packet back", bsf_last(c)->filter->name);
        }
        pkt->dts = least;
        pkt->pts = pkt->pts < least ? least : pkt->pts;
    }
    c->last_dts = pkt->dts;
    return 0;
}

// The times of a packet that came out, in `tb`. This is behind all of the filters: whatever they did to the times shows.
static int bsf_times(bsf_chain_t *c, AVPacket *pkt, AVRational tb, int strict) {
    const char *name = bsf_last(c)->filter->name;
    AVRational from = bsf_last(c)->time_base_out;
    if (pkt->dts == AV_NOPTS_VALUE) {
        return bsf_says(PION_FFMPEG_E_BSF_FAILED, "the bitstream filter %s left a packet without its times", name);
    }
    if (pkt->pts == AV_NOPTS_VALUE) { // a VP9 picture that is not shown (vp9_superframe_split)
        if (c->given->pts != c->given->dts) { // not among pictures that are shown in another order
            return bsf_says(PION_FFMPEG_E_BSF_FAILED, "the bitstream filter %s left a packet without the time it is shown at", name);
        }
        pkt->pts = pkt->dts;
    }
    int same = av_cmp_q(from, c->at[0]->time_base_in) == 0;
    if (same && pkt->pts == c->given->pts && pkt->dts == c->given->dts) { // exactly, though the filters' ticks are coarser
        pkt->pts = c->pts;
        pkt->dts = c->dts;
        pkt->duration = pkt->duration == c->given->duration ? c->duration : av_rescale_q(pkt->duration, from, tb);
    } else {
        av_packet_rescale_ts(pkt, from, tb);
    }
    if (llabs(near_us(pkt->pts, tb)) > COPY_LONG_US || llabs(near_us(pkt->dts, tb)) > COPY_LONG_US || pkt->duration < 0 ||
        near_us(pkt->duration, tb) > COPY_LONG_US) {
        return bsf_says(PION_FFMPEG_E_BSF_FAILED, "the bitstream filter %s gave a packet impossible times", name);
    }
    if (pkt->dts > pkt->pts) {
        return bsf_says(PION_FFMPEG_E_BSF_FAILED, "the bitstream filter %s has a packet shown before it is decoded", name);
    }
    return bsf_order(c, pkt, tb, strict);
}

// The caller's `-bsf`: which streams, and their filters.
typedef struct bsf_rule {
    char *spec, *filters;
    enum AVMediaType type; // UNKNOWN: any
    int nth;               // of that type, or of all; -1: each
} bsf_rule_t;

struct bsf_rules {
    bsf_rule_t *at;
    int n;
};

static void bsf_forget(bsf_rules_t **rules) {
    bsf_rules_t *r = *rules;
    for (int i = 0; r != NULL && i < r->n; i++) {
        av_free(r->at[i].spec);
        av_free(r->at[i].filters);
    }
    if (r != NULL) {
        free(r->at);
    }
    free(r);
    *rules = NULL;
}

// FFmpeg's stream specifiers, those that count: nothing, `v`, `a`, `s`, `d`, `t`, `a:1`, `2`.
static int bsf_spec(bsf_rule_t *r) {
    static const char LETTERS[] = "vVasdt";
    static const enum AVMediaType TYPES[] = {AVMEDIA_TYPE_VIDEO,    AVMEDIA_TYPE_VIDEO, AVMEDIA_TYPE_AUDIO,
                                             AVMEDIA_TYPE_SUBTITLE, AVMEDIA_TYPE_DATA,  AVMEDIA_TYPE_ATTACHMENT};
    const char *p = r->spec, *letter = *p != 0 ? strchr(LETTERS, *p) : NULL;
    r->type = letter != NULL ? TYPES[letter - LETTERS] : AVMEDIA_TYPE_UNKNOWN;
    r->nth = -1;
    p += letter != NULL;
    if (*p == 0) {
        return 1;
    }
    if (letter != NULL && *p++ != ':') {
        return 0;
    }
    size_t digits = strspn(p, "0123456789");
    if (digits == 0 || digits > 4 || p[digits] != 0) {
        return 0;
    }
    r->nth = atoi(p);
    return 1;
}

// Takes `n` rules: `text` holds which streams and their filters in turn, each with its NUL. Everything but what depends
// on the streams is checked now.
static int32_t bsf_learn(bsf_rules_t **out, const char *text, int64_t n) {
    bsf_rules_t *rules = *out = calloc(1, sizeof(*rules));
    if (rules == NULL || (rules->at = calloc((size_t)n, sizeof(*rules->at))) == NULL) {
        return PION_FFMPEG_E_NOMEM;
    }
    for (int64_t i = 0; i < n; i++) {
        bsf_rule_t *r = &rules->at[rules->n++];
        r->spec = av_strdup(text);
        text += strlen(text) + 1u;
        r->filters = av_strdup(text);
        text += strlen(text) + 1u;
        if (r->spec == NULL || r->filters == NULL) {
            return PION_FFMPEG_E_NOMEM;
        }
        if (!bsf_spec(r)) {
            return bsf_says(PION_FFMPEG_E_BSF_STREAM, "'%s' does not say which streams: v, a, s, a:1, 2 or nothing for all",
                            bsf_name(r->spec).s);
        }
        bsf_chain_t *c = NULL;
        int32_t st = bsf_parse(r->filters, BSF_MOST, &c);
        bsf_free(&c);
        if (st != 0) {
            return st;
        }
    }
    return 0;
}

// The rule for a stream of the output, number `index`, `nth` of its type: the last one that fits, as with FFmpeg's
// command line.
static int bsf_fits(const bsf_rule_t *r, enum AVMediaType type, int nth, int index) {
    int at = r->type == AVMEDIA_TYPE_UNKNOWN ? index : nth;
    return (r->type == AVMEDIA_TYPE_UNKNOWN || r->type == type) && (r->nth < 0 || r->nth == at);
}

static const bsf_rule_t *bsf_rule(const bsf_rules_t *rules, enum AVMediaType type, int nth, int index) {
    int i = rules->n - 1;
    while (i >= 0 && !bsf_fits(&rules->at[i], type, nth, index)) {
        i--;
    }
    return i < 0 ? NULL : &rules->at[i];
}

// ---------------------------------------------------------------------------------------------
// The remuxer's side
// ---------------------------------------------------------------------------------------------

// The how manieth of its type the output's stream `index` is, or would be. Covers do not count.
static int bsf_nth(const remux_t *m, enum AVMediaType type, int index) {
    int nth = 0;
    for (int i = 0; i < index; i++) {
        nth += m->fmt->streams[i]->codecpar->codec_type == type && !(i < m->n_lanes && m->lanes[i].cover);
    }
    return nth;
}

// The filter that turns packets with lengths, as MP4 and Matroska have them, into ones with start codes, the codec headers
// among them; NULL when `par` is of no such stream.
static const char *bsf_unboxer(const AVCodecParameters *par) {
    int first = par->extradata_size > 0 ? par->extradata[0] : 0;
    return par->codec_id == AV_CODEC_ID_H264 && first == 1   ? "h264_mp4toannexb"
           : par->codec_id == AV_CODEC_ID_HEVC && unit_prefix(par) > 0 ? "hevc_mp4toannexb"
           : par->codec_id == AV_CODEC_ID_VVC && first >= 0xF8 ? "vvc_mp4toannexb"
                                                               : NULL;
}

// The filters for a stream that the output would get next, opened for the packets of `from`. NULL: none.
static int32_t bsf_for(const remux_t *m, const AVStream *from, bsf_chain_t **chain) {
    enum AVMediaType type = from->codecpar->codec_type;
    int index = (int)m->fmt->nb_streams;
    const bsf_rule_t *rule = m->bsf == NULL || is_cover(from) ? NULL : bsf_rule(m->bsf, type, bsf_nth(m, type, index), index);
    if (rule == NULL) {
        return 0;
    }
    int32_t st = bsf_parse(rule->filters, BSF_MOST, chain);
    st = st != 0 ? st : bsf_open(*chain, from->codecpar, from->time_base);
    // A bare stream and MPEG-TS have the codec headers in the packets only. FFmpeg's muxers put them there while they
    // write start codes for lengths, and leave packets alone that have start codes, as many filters give them: nobody
    // could play the file then. So here that comes first.
    const char *unboxer = bsf_unboxer(from->codecpar);
    if (st != 0 || unboxer == NULL || (m->fmt->oformat->flags & AVFMT_GLOBALHEADER) != 0 ||
        bsf_unboxer(bsf_last(*chain)->par_out) != NULL) {
        return st;
    }
    for (int i = 0; i < (*chain)->n; i++) {
        if (strcmp((*chain)->at[i]->filter->name, unboxer) == 0) {
            return 0;
        }
    }
    char *all = av_asprintf("%s,%s", unboxer, rule->filters);
    bsf_free(chain);
    st = all == NULL ? PION_FFMPEG_E_NOMEM : bsf_parse(all, BSF_MOST + 1, chain);
    av_free(all);
    return st != 0 ? st : bsf_open(*chain, from->codecpar, from->time_base);
}

// Filters for a stream that is not there would be left out without a word.
static int32_t bsf_check(const remux_t *m) {
    for (int k = 0; m->bsf != NULL && k < m->bsf->n; k++) {
        const bsf_rule_t *r = &m->bsf->at[k];
        int fits = 0;
        for (int i = 0; i < m->n_lanes + m->n_tracks; i++) {
            enum AVMediaType type = m->fmt->streams[i]->codecpar->codec_type;
            fits |= !(i < m->n_lanes && m->lanes[i].cover) && bsf_fits(r, type, bsf_nth(m, type, i), i);
        }
        if (!fits) {
            return bsf_says(PION_FFMPEG_E_BSF_STREAM, "no stream that is copied is '%s', which the bitstream filters '%s' are for",
                            bsf_name(r->spec).s, bsf_name(r->filters).s);
        }
    }
    return 0;
}

static enum AVCodecID bsf_codec(const bsf_chain_t *chain, const AVStream *from) {
    return chain != NULL ? bsf_last(chain)->par_out->codec_id : from->codecpar->codec_id;
}

// The output's stream is what comes out of the filters: codec, headers, labels and ticks.
static int bsf_describe(const bsf_chain_t *chain, AVStream *to) {
    int rc = avcodec_parameters_copy(to->codecpar, bsf_last(chain)->par_out);
    if (chain->shape) {
        to->sample_aspect_ratio = to->codecpar->sample_aspect_ratio;
    }
    to->time_base = bsf_last(chain)->time_base_out;
    return rc;
}

// Whether one of them takes the parameter sets out of the packets, and puts them beside.
static int bsf_takes_sets(const bsf_chain_t *chain) {
    int64_t taken = 0;
    for (int i = 0; chain != NULL && i < chain->n && taken == 0; i++) {
        if (strcmp(chain->at[i]->filter->name, "extract_extradata") == 0) {
            av_opt_get_int(chain->at[i]->priv_data, "remove", 0, &taken);
        }
    }
    return taken != 0;
}

typedef struct bsf_to {
    remux_t *m;
    lane_t *lane;
} bsf_to_t;

#if defined(PION_FFMPEG_TESTING)
#include <libavutil/time.h>
// How many packets came out of filters, and the one that waits until its remuxer is being closed (0: none).
static volatile uint64_t g_bsf_out, g_bsf_held;
void pion_ffmpeg_test_bsf_hold(uint64_t at) {
    a_store64(&g_bsf_out, 0);
    a_store64(&g_bsf_held, at);
}
uint64_t pion_ffmpeg_test_bsf_out(void) { return a_load64(&g_bsf_out); }
static void bsf_hold(const pion_ffmpeg_slot_t *s) {
    uint64_t n = a_load64(&g_bsf_out) + 1u; // tests that count copy on one thread
    a_store64(&g_bsf_out, n);
    while (n == a_load64(&g_bsf_held) && (a_load64((volatile uint64_t *)&s->state) & PION_FFMPEG_ST_CLOSING) == 0) {
        av_usleep(100);
    }
}
#else
#define bsf_hold(s) ((void)0)
#endif

// Takes what comes out of a lane's filters.
static int bsf_write(void *to, AVPacket *pkt) {
    remux_t *m = ((bsf_to_t *)to)->m;
    lane_t *lane = ((bsf_to_t *)to)->lane;
    bsf_hold(m->slot);
    if ((a_load64(&m->slot->state) & PION_FFMPEG_ST_CLOSING) != 0) { // one packet may become thousands
        return AVERROR_EXIT;
    }
    int rc = bsf_times(lane->bsf, pkt, m->fmt->streams[lane->out]->time_base, (m->fmt->oformat->flags & AVFMT_TS_NONSTRICT) == 0);
    return rc < 0 ? rc : write_packet(m, lane, pkt);
}

// Whether a filter holds packets back until more came, or gives them other times.
static int bsf_waits(const char *name) {
    static const char *const names[] = {"av1_frame_merge", "dts2pts", "evc_frame_merge", "pcm_rechunk", "pgs_frame_merge",
                                        "setts",           "vp9_raw_reorder", "vp9_superframe"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(names[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int bsf_put(remux_t *m, lane_t *lane, AVPacket *pkt) {
    AVRational tb = m->fmt->streams[lane->out]->time_base;
    if (pkt->size == 0) { // to a filter that is the end, so it goes past them, where that puts it in no wrong place
        for (int i = 0; i < lane->bsf->n; i++) {
            const char *name = lane->bsf->at[i]->filter->name;
            if (bsf_waits(name)) {
                return bsf_says(PION_FFMPEG_E_BSF_FAILED, "the bitstream filter %s cannot be given a packet without data", name);
            }
        }
        int rc = bsf_order(lane->bsf, pkt, tb, (m->fmt->oformat->flags & AVFMT_TS_NONSTRICT) == 0);
        return rc < 0 ? rc : write_packet(m, lane, pkt);
    }
    return bsf_give(lane->bsf, pkt, tb, bsf_write, &(bsf_to_t){m, lane});
}

// What the filters of a lane still hold.
static int bsf_flush(remux_t *m, lane_t *lane) {
    bsf_chain_t *c = lane->bsf;
    if (c == NULL) {
        return 0;
    }
    int rc = bsf_run(c, 0, NULL, bsf_write, &(bsf_to_t){m, lane});
    if (rc >= 0 && c->took > 0 && c->gave == 0) {
        rc = bsf_says(PION_FFMPEG_E_BSF_FAILED, "nothing of the stream is left behind the bitstream filter %s", bsf_last(c)->filter->name);
    }
    return rc;
}

// Before the trailer.
static int bsf_finish(remux_t *m) {
    int rc = 0;
    for (int i = 0; i < m->n_lanes + m->n_tracks && rc >= 0; i++) {
        rc = bsf_flush(m, i < m->n_lanes ? &m->lanes[i] : &m->tracks[i - m->n_lanes].lane);
    }
    return rc;
}

int32_t pion_ffmpeg_has_bsf(const char *name, int64_t len) {
    const AVBitStreamFilter *filter = is_text(name, len) && begin() == 0 ? av_bsf_get_by_name(name) : NULL;
    return filter != NULL && bsf_allowed(filter->name);
}

int32_t pion_ffmpeg_remux_bsf(int64_t h, const char *text, int64_t text_len, int64_t n) {
    int64_t given = 0;
    for (int64_t i = 0; text != NULL && i < text_len; i++) {
        given += text[i] == 0;
    }
    if (n <= 0 || text == NULL || text_len <= 0 || text[text_len - 1] != 0 || n > INT32_MAX || given != 2 * n) {
        return PION_FFMPEG_E_BAD_ARG;
    }
    if (n > COPY_MAX_STREAMS) {
        return PION_FFMPEG_E_LIMIT;
    }
    pion_ffmpeg_slot_t *s = acquire(h, PION_FFMPEG_SLOT_REMUX);
    if (s == NULL) {
        return PION_FFMPEG_E_BAD_HANDLE;
    }
    remux_t *m = s->obj;
    int32_t st = m->over || m->bsf != NULL || m->lanes != NULL ? PION_FFMPEG_E_STATE : 0;
    if (st == 0) {
        st = bsf_learn(&m->bsf, text, n);
        m->over = st != 0;
    }
    release(s);
    return st;
}

#endif
