// Tests of `pion_ffmpeg_bsf.h`. A part of `pion_ffmpeg_test.c`, included once, behind its helpers.
//
// Three pictures of FFmpeg's `testsrc2`, 60x50 out of 64x64, made with x264 and x265: FFmpeg itself has no encoder for these
// two. The H.264 has one SEI message of its own. No smaller HEVC: of 64x56 VideoToolbox makes other colours than FFmpeg.
#include <libavutil/time.h>

static const char TINY_H264[] =
    "000000016764000aacb3084f711808800000030080000019078913340000000168e970134b22c000000165888419ff5de2158953c0b7ac82"
    "933108934a4f46ba7197377a0a011b7604a75f6891ba77fd3ffdd8e2b820c7b1ecf19f2cc47850063feaa30b0ce78bdb69d9b05d63efe667"
    "f7e1162a2f20191336546a458e6a0bfd044c95c6f5f9310cdcc15737fe1daa94c9f83d9e23109802e4df9f4ed3dea45f530fb351ff129b81"
    "da3150669e89778c5c64d5aa37feb1cb6e2e645e0b7e4d3d11ec732287d19aa200b8351fb75dffc1000001060513086f3693b7b34f2c9653"
    "21492feee5b86869008000000001419a3b119f7b4000000001419a57e10c994c233f7b41";
static const char TINY_HEVC[] =
    "0000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003001ea02081077119"
    "6ea4932bc05a020000030002000003003210000000014401c171a1120000012801af0418da58fb133856e57230aa7145da778cab8d748b50"
    "e0cb060c59aeb6f85bf0680f2c38cd6691d5d750bdd0286c9d5153a361b5d0c351d0ba191bef3ed119791f6801e0f1afe8531e1b6246a1a2"
    "78abfbce4e853a8f197b75723785b16da419c775499e839d75bf2c9100720ea39945367d7feb1452f67fee13914dbd140030d087f8acf381"
    "99ceadd7a3f4589a7dab81181bcf87178e9b5c783d3c0464581ec2ccf8931fd8734da7d1f50ca594190bad9780eacbb89061fc7040101aeb"
    "ee2db43796bb2cf2ae2e07f122e60789fbe8d8005e0ea7141af84d5ea9acb1e4865943b8ff1ae542e54616b11e41f99af6e4c0af0f2244b2"
    "7f6d626eeb2fcd767202b93e4aa41a34ef4805dbc2cba62356e3d0ca1794cd72a206de8be400ac3ec05c6a9bc6c3a07336b6d91bcf5e3b5d"
    "799e3a4e26137961b686069415506b71940c462c1521caa7bd181afdada936d2f6dd1bba4c5717eb238458f2c1f47c100c42be3ef7cde719"
    "50aa867c927b1040d9e2c928c16e8a935d247aff9273c9ee839c725d8c7a13532d336d79995788cef2ff000000010201d0097e111826c0d3"
    "dd7b30f20a8f18000000010201d011ff84318264d68c11672fd068";

#include <libavcodec/bsf.h>

#define MOST_UNITS 32

typedef struct units {
    uint8_t bytes[1024];
    int n, at[MOST_UNITS + 1]; // where each start code begins
} units_t;

static void split_units(units_t *u) {
    int len = u->at[0];
    u->n = 0;
    for (int i = 0; i + 3 < len; i++) {
        if (u->bytes[i] == 0 && u->bytes[i + 1] == 0 && u->bytes[i + 2] == 1) {
            CHECK(u->n < MOST_UNITS);
            u->at[u->n++] = i > 0 && u->bytes[i - 1] == 0 ? i - 1 : i;
        }
    }
    u->at[u->n] = len;
}

static int unit_kind(const units_t *u, int i, int hevc) {
    int at = u->at[i];
    at += u->bytes[at + 2] == 1 ? 3 : 4;
    return hevc ? u->bytes[at] >> 1 & 63 : u->bytes[at] & 31;
}

static void tiny_units(int hevc, units_t *u) {
    const char *hex = hevc ? TINY_HEVC : TINY_H264;
    int n = (int)strlen(hex) / 2;
    CHECK(n <= (int)sizeof(u->bytes));
    for (int i = 0; i < n; i++) {
        unsigned v = 0;
        CHECK(sscanf(hex + 2 * i, "%2x", &v) == 1);
        u->bytes[i] = (uint8_t)v;
    }
    u->at[0] = n;
    split_units(u);
}

// The three pictures as a file, over and over until there are `count`. `label`: the container calls them BT.2020 with 1 HLG, with
// 2 PQ and how bright it gets, 3 BT.709, or 4 P3 with PQ, whatever the stream says.
static void make_tiny_of(const char *to, int hevc, int count, int label, int rate) {
    units_t u;
    tiny_units(hevc, &u);
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    int head = 0;
    while (unit_kind(&u, head, hevc) >= (hevc ? 32 : 7) && unit_kind(&u, head, hevc) <= (hevc ? 34 : 8)) {
        head++;
    }
    AVCodecParameters *par = st->codecpar;
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id = hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    par->width = 60;
    par->height = 50;
    par->format = AV_PIX_FMT_YUV420P;
    par->extradata = av_mallocz((size_t)u.at[head] + AV_INPUT_BUFFER_PADDING_SIZE);
    CHECK(par->extradata != NULL);
    memcpy(par->extradata, u.bytes, (size_t)u.at[head]);
    par->extradata_size = u.at[head];
    if (label) {
        par->color_primaries = label == 3 ? AVCOL_PRI_BT709 : label == 4 ? AVCOL_PRI_SMPTE432 : AVCOL_PRI_BT2020;
        par->color_trc = label == 3 ? AVCOL_TRC_BT709 : label == 1 ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084;
        par->color_space = label == 3 ? AVCOL_SPC_BT709 : AVCOL_SPC_BT2020_NCL;
    }
    if (label == 2) { // made on a display with the colours of P3
        const AVContentLightMetadata light = {.MaxCLL = 1000, .MaxFALL = 400};
        const AVMasteringDisplayMetadata display = {
            .display_primaries = {{{34000, 50000}, {16000, 50000}}, {{13250, 50000}, {34500, 50000}}, {{7500, 50000}, {3000, 50000}}},
            .white_point = {{15635, 50000}, {16450, 50000}},
            .min_luminance = {50, 10000},
            .max_luminance = {1000, 1},
            .has_primaries = 1,
            .has_luminance = 1};
        TELL(AV_PKT_DATA_CONTENT_LIGHT_LEVEL, &light);
        TELL(AV_PKT_DATA_MASTERING_DISPLAY_METADATA, &display);
    }
    st->time_base = (AVRational){1, rate};
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int n = 0; n < count;) {
        for (int k = head, from = head; k < u.n && n < count; k++) {
            int kind = unit_kind(&u, k, hevc);
            if (hevc ? kind >= 32 : kind > 5) {
                continue; // goes with the picture behind it
            }
            CHECK(av_new_packet(pkt, u.at[k + 1] - u.at[from]) >= 0);
            memcpy(pkt->data, u.bytes + u.at[from], (size_t)pkt->size);
            pkt->flags = from == head ? AV_PKT_FLAG_KEY : 0;
            pkt->pts = pkt->dts = av_rescale_q(n++, (AVRational){1, 25}, st->time_base);
            pkt->duration = av_rescale_q(1, (AVRational){1, 25}, st->time_base);
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
            from = k + 1;
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

static void make_tiny(const char *to, int hevc, int times, int label, int rate) {
    make_tiny_of(to, hevc, 3 * times, label, rate);
}

// `rules`: which streams and their filters in turn, as one literal.
static int32_t say_filters(int64_t h, const char *spec, const char *filters) {
    char text[4096];
    int64_t a = (int64_t)strlen(spec) + 1, b = (int64_t)strlen(filters) + 1;
    CHECK(a + b <= (int64_t)sizeof(text));
    memcpy(text, spec, (size_t)a);
    memcpy(text + a, filters, (size_t)b);
    return pion_ffmpeg_remux_bsf(h, text, a + b, 1);
}

#if !WITH_TSAN || (defined(__APPLE__) && defined(PION_FFMPEG_TESTING))
static int32_t copy_with(const char *from, const char *to, int which, const char *spec, const char *filters) {
    unlink(to);
    int64_t h = remuxer(to, which), actual = 0;
    int32_t rc = say_filters(h, spec, filters);
    rc = rc == 0 ? add(h, from, 0, PION_FFMPEG_UNKNOWN, &actual) : rc;
    rc = rc == 0 ? run(h) : rc;
    EQ(pion_ffmpeg_remux_close(h), 0);
    return rc;
}
#endif

#if defined(PION_FFMPEG_TESTING) && (!WITH_TSAN || defined(__APPLE__))
// FFmpeg before 8.1 forgets what the container says of colours where HEVC's stream says nothing.
static int keeps_label(int hevc) { return !hevc || avformat_version() >= AV_VERSION_INT(62, 12, 100); }
#endif

// `code`, and what it says holds each of `a` and `b`.
#define SAYS(got, code, a, b)                                                                                          \
    do {                                                                                                               \
        int32_t code_ = (got);                                                                                         \
        char said_[256];                                                                                               \
        pion_ffmpeg_strerror(code_, said_, sizeof(said_));                                                             \
        if (code_ != (code) || strstr(said_, a) == NULL || strstr(said_, b) == NULL) {                                 \
            fprintf(stderr, "line %d: %d: %s\n", __LINE__, code_, said_);                                              \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

#if !WITH_TSAN
// Every filter of the linked build is either allowed or known not to be, and so is each of their options that takes
// text: a new one has to be read first.
static void test_bsf_listed(void) {
    static const char *const refused[] = {"eia608_to_smpte436m", "lcevc_merge", "sink", "smpte436m_to_eia608", "source"};
    static const char *const text[] = {
        "filter_units pass_types", "filter_units remove_types", // lists of numbers
        "h264_metadata sei_user_data",                          // goes into the stream
        "jpegapp sidecar",                                      // the header itself, in hexadecimal
        "noise amount", "noise drop",                           // arithmetic
        "setts duration", "setts dts", "setts pts", "setts ts",
    };
    void *at = NULL;
    int seen = 0;
    for (const AVBitStreamFilter *f = av_bsf_iterate(&at); f != NULL; f = av_bsf_iterate(&at)) {
        int no = 0, allowed = pion_ffmpeg_has_bsf(f->name, (int64_t)strlen(f->name));
        for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
            no |= strcmp(refused[i], f->name) == 0;
        }
        if (allowed == no) {
            fprintf(stderr, "bitstream filter %s: read its source, then put it on one of the lists\n", f->name);
            exit(1);
        }
        seen += allowed;
        const AVOption *o = NULL;
        while (allowed && f->priv_class != NULL && (o = av_opt_next(&f->priv_class, o)) != NULL) {
            char name[128];
            int known = o->type != AV_OPT_TYPE_STRING && o->type != AV_OPT_TYPE_BINARY && o->type != AV_OPT_TYPE_DICT;
            snprintf(name, sizeof(name), "%s %s", f->name, o->name);
            for (size_t i = 0; i < sizeof(text) / sizeof(text[0]); i++) {
                known |= strcmp(text[i], name) == 0;
            }
            if (!known) {
                fprintf(stderr, "bitstream filter option %s takes text: read what becomes of it\n", name);
                exit(1);
            }
        }
    }
    CHECK(seen > 30);
    EQ(pion_ffmpeg_has_bsf("nope", 4), 0);
    EQ(pion_ffmpeg_has_bsf("null", 3), 0);
    EQ(pion_ffmpeg_has_bsf(NULL, 0), 0);
    printf("ok bitstream filters listed (%d)\n", seen);
}
#endif // !WITH_TSAN

static int32_t only_filters(const char *spec, const char *filters) {
    char path[512];
    int64_t h = remuxer(at(path, "none.mkv"), PION_FFMPEG_COPY_ALL);
    int32_t rc = say_filters(h, spec, filters);
    if (rc != 0) { // it is over
        EQ(pion_ffmpeg_remux_bsf(h, NAMES("\0null"), 1), PION_FFMPEG_E_STATE);
    }
    EQ(pion_ffmpeg_remux_close(h), 0);
    return rc;
}

#if !WITH_TSAN
static void test_bsf_words(void) {
    static const char *const fine[] = {"null", "'null'", "nu\\ll", " null ", "null,null", "nul'l', null", "chomp,null",
                                       "noise=amount=3:drop='gt(pts,5)*0'", "noise=3", "setts=pts=PTS\\,1", // refused later, if at all
                                       "null,null,null,null,null,null,null,null,null,null,null,null,null,null,null,null"};
    for (size_t i = 0; i < sizeof(fine) / sizeof(fine[0]); i++) {
        EQ(only_filters("v", fine[i]), 0);
    }
    // Whatever way it is written, the name FFmpeg finds is the one that is looked up.
    static const char *const hidden[] = {"lcevc_merge", "'lcevc_merge'", "lcevc\\_merge", " lcevc_merge", "null,lcevc_merge",
                                         "null,'lcevc'_merge", "lcevc_merge=x=1"};
    for (size_t i = 0; i < sizeof(hidden) / sizeof(hidden[0]); i++) {
        SAYS(only_filters("v", hidden[i]), PION_FFMPEG_E_BSF_REFUSED, "'lcevc_merge'", "not one of those allowed");
    }
    static const char *const empty[] = {"", ",", "null,", ",null", "null,,null", "=a", "''", " ", "null, "};
    for (size_t i = 0; i < sizeof(empty) / sizeof(empty[0]); i++) {
        SAYS(only_filters("v", empty[i]), PION_FFMPEG_E_BSF_REFUSED, "''", "not one of those allowed");
    }
    SAYS(only_filters("v", "null|null"), PION_FFMPEG_E_BSF_REFUSED, "'null|null'", "");
    SAYS(only_filters("v", "' null'"), PION_FFMPEG_E_BSF_REFUSED, "' null'", "");
    SAYS(only_filters("v", "NULL"), PION_FFMPEG_E_BSF_REFUSED, "'NULL'", "");
    SAYS(only_filters("v", "source"), PION_FFMPEG_E_BSF_REFUSED, "'source'", "");
    EQ(only_filters("v", "null,null,null,null,null,null,null,null,null,null,null,null,null,null,null,null,null"), PION_FFMPEG_E_LIMIT);
    char many[4000];
    memset(many, 'a', sizeof(many) - 1);
    many[sizeof(many) - 1] = 0;
    SAYS(only_filters("v", many), PION_FFMPEG_E_BSF_REFUSED, "'aaaaaaaa", "aaa...'");
    for (int i = 0; i + 1 < (int)sizeof(many); i++) { // cut between characters
        many[i] = "\xE5\xA5\xBD"[i % 3];
    }
    SAYS(only_filters("v", many), PION_FFMPEG_E_BSF_REFUSED, "'\xE5\xA5\xBD", "\xE5\xA5\xBD...'");

    SAYS(only_filters("v", "null=a=1"), PION_FFMPEG_E_BSF_OPTION, "null", "has no options");
    SAYS(only_filters("v", "null="), PION_FFMPEG_E_BSF_OPTION, "null", "has no options");
    SAYS(only_filters("v", "h264_metadata=nope=1"), PION_FFMPEG_E_BSF_OPTION, "h264_metadata", "'nope'");
    SAYS(only_filters("v", "h264_metadata=crop_left=2:nope=1"), PION_FFMPEG_E_BSF_OPTION, "h264_metadata", "'nope'");
    SAYS(only_filters("v", "h264_metadata=crop_left=x"), PION_FFMPEG_E_BSF_OPTION, "crop_left", "'x'");
    SAYS(only_filters("v", "h264_metadata=colour_primaries=256"), PION_FFMPEG_E_BSF_OPTION, "colour_primaries", "'256'");
    SAYS(only_filters("v", "h264_metadata=crop_left=2:3"), PION_FFMPEG_E_BSF_OPTION, "h264_metadata", "no list of key=value");
    SAYS(only_filters("v", "null,h264_metadata=aud=2:=3"), PION_FFMPEG_E_BSF_OPTION, "h264_metadata", "");

    static const char *const specs[] = {"", "v", "V", "a", "s", "d", "t", "a:0", "0", "v:12"};
    for (size_t i = 0; i < sizeof(specs) / sizeof(specs[0]); i++) {
        EQ(only_filters(specs[i], "null"), 0);
    }
    static const char *const wrong[] = {"x", "v:", "v1", "v:a", "v:1:2", "-1", "v:-1", "12345", " v", "p:1", "1:2", "video", "v:1 "};
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        char quoted[32];
        snprintf(quoted, sizeof(quoted), "'%s'", wrong[i]);
        SAYS(only_filters(wrong[i], "null"), PION_FFMPEG_E_BSF_STREAM, quoted, "which streams");
    }

    char path[512];
    int64_t actual = 0, h = remuxer(at(path, "none.mkv"), PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_bsf(h, NULL, 0, 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_bsf(h, NAMES("v\0null"), 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_bsf(h, NAMES("v\0null"), 2), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_bsf(h, NAMES("v"), 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_bsf(h, "v\0null", 6, 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_bsf(h, NAMES("v\0null"), INT64_MIN), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_bsf(h + 1, NAMES("v\0null"), 1), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_remux_bsf(h, NAMES("v\0null"), 1), 0);
    EQ(pion_ffmpeg_remux_bsf(h, NAMES("v\0null"), 1), PION_FFMPEG_E_STATE); // once
    EQ(pion_ffmpeg_remux_close(h), 0);
    char v[512];
    h = remuxer(at(path, "none.mkv"), PION_FFMPEG_COPY_ALL);
    EQ(add(h, at(v, "v.mp4"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(pion_ffmpeg_remux_bsf(h, NAMES("v\0null"), 1), PION_FFMPEG_E_STATE); // before the first input
    EQ(pion_ffmpeg_remux_close(h), 0);
    no_trace("none.mkv");

    // What another call says next does not change what a code means.
    char said[256];
    EQ(only_filters("v", "nope"), PION_FFMPEG_E_BSF_REFUSED);
    pion_ffmpeg_strerror(PION_FFMPEG_E_BSF_OPTION, said, sizeof(said));
    CHECK(strcmp(said, "unknown option of a bitstream filter, or a value it cannot have") == 0);
    printf("ok bitstream filter words\n");
}

typedef struct made {
    int n, size[4096];
    uint64_t sum[4096];
    int64_t pts[4096], dts[4096];
    uint8_t head[1024];
    int head_len;
} made_t;

// A sum over H.264 or HEVC units that does not tell start codes from lengths: FFmpeg's filters write the one, MP4 and
// Matroska the other.
static uint64_t sum_units(const uint8_t *p, int n, int boxed, int *size) {
    uint64_t sum = 0;
    *size = 0;
    for (int at = 0; at + 4 < n;) {
        int len = 0;
        if (boxed) {
            len = (int)AV_RB32(p + at);
            at += 4;
            CHECK(len > 0 && len <= n - at);
        } else if (p[at] != 0 || p[at + 1] != 0 || p[at + 2] != 1) {
            at++;
            continue;
        } else {
            at += 3;
            while (at + len < n && !(at + len + 2 < n && p[at + len] == 0 && p[at + len + 1] == 0 && p[at + len + 2] <= 1)) {
                len++;
            }
        }
        sum = sum * 31 + sum_of(p + at, len);
        *size += len;
        at += len;
    }
    return sum;
}

// What FFmpeg's own list of `filters` makes of one stream of `from`, as it is in the file (`load` leaves some of it out).
static made_t *by_ffmpeg(const char *from, int stream, const char *filters) {
    made_t *r = calloc(1, sizeof(*r));
    AVFormatContext *in = NULL;
    AVBSFContext *f = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(r != NULL && pkt != NULL && avformat_open_input(&in, from, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(av_bsf_list_parse_str(filters, &f) >= 0);
    CHECK(avcodec_parameters_copy(f->par_in, in->streams[stream]->codecpar) >= 0);
    f->time_base_in = in->streams[stream]->time_base;
    CHECK(av_bsf_init(f) >= 0);
    const AVCodecParameters *par = f->par_out;
    int h264 = par->codec_id == AV_CODEC_ID_H264, boxed = h264 && par->extradata_size > 0 && par->extradata[0] == 1;
    CHECK(par->extradata_size <= (int)sizeof(r->head));
    r->head_len = h264 ? 0 : par->extradata_size;
    if (r->head_len > 0) {
        memcpy(r->head, par->extradata, (size_t)r->head_len);
    }
    for (int over = 0; !over;) {
        over = av_read_frame(in, pkt) < 0;
        if (!over && pkt->stream_index != stream) {
            av_packet_unref(pkt);
            continue;
        }
        CHECK(av_bsf_send_packet(f, over ? NULL : pkt) >= 0);
        while (av_bsf_receive_packet(f, pkt) >= 0) {
            CHECK(r->n < 4096);
            r->size[r->n] = pkt->size;
            r->sum[r->n] = h264 ? sum_units(pkt->data, pkt->size, boxed, &r->size[r->n]) : sum_of(pkt->data, pkt->size);
            r->pts[r->n] = av_rescale_q(pkt->pts, f->time_base_out, (AVRational){1, 1000000});
            r->dts[r->n++] = av_rescale_q(pkt->dts, f->time_base_out, (AVRational){1, 1000000});
            av_packet_unref(pkt);
        }
    }
    av_bsf_free(&f);
    av_packet_free(&pkt);
    avformat_close_input(&in);
    return r;
}

// The same bytes, headers and times (from the first one on) as FFmpeg's own list of filters gives.
static void same_as_ffmpeg(const char *from, const char *to, int stream, const char *spec, const char *filters, int line) {
    EQ(copy_with(from, to, PION_FFMPEG_COPY_ALL, spec, filters), 0);
    made_t *want = by_ffmpeg(from, stream, filters), *got = by_ffmpeg(to, stream, "null");
    int ok = want->n > 0 && got->n == want->n && got->head_len == want->head_len &&
             memcmp(got->head, want->head, (size_t)want->head_len) == 0;
    for (int i = 0; ok && i < want->n; i++) {
        ok = got->sum[i] == want->sum[i] && llabs(got->pts[i] - got->pts[0] - (want->pts[i] - want->pts[0])) <= 2000; // milliseconds in Matroska
        if (!ok) {
            fprintf(stderr, "packet %d: %d bytes for %d, %s, %lld us for %lld\n", i, got->size[i], want->size[i],
                    got->sum[i] == want->sum[i] ? "the same" : "others", (long long)(got->pts[i] - got->pts[0]),
                    (long long)(want->pts[i] - want->pts[0]));
        }
    }
    media_t *plain = load(from), *all = load(to);
    int other = 1 - stream; // nothing happens to it
    if (plain->f->nb_streams > 1) {
        ok = ok && count(all, other) == count(plain, other);
        for (int i = 0; ok && i < count(plain, other); i++) {
            int copied = nth(all, other, i), there = nth(plain, other, i);
            ok = copied >= 0 && there >= 0 && all->p[copied].sum == plain->p[there].sum;
        }
    }
    if (!ok) {
        fprintf(stderr, "line %d: '%s' gave something else than FFmpeg does (%d packets for %d, %d bytes of headers for %d)\n", line, filters,
                got->n, want->n, got->head_len, want->head_len);
        exit(1);
    }
    unload(plain);
    unload(all);
    free(got);
    free(want);
}

static void test_bsf_copy(void) {
    char v[512], a[512], w[512], to[512], t[512];
    at(v, "v.mp4");
    make(at(w, "w.mkv"), NAMES("\0\0mpeg2video\0\0g=12\n\0mp2\0"), 1000000);
    make_tiny(at(a, "h264.mp4"), 0, 5, 0, 12800);
    at(to, "bsf.mkv");
    const struct {
        int line;
        const char *film;
        int stream;
        const char *rule, *filters;
    } same[] = {
        {__LINE__, v, 0, "v", "null"},
        {__LINE__, v, 0, "v:0", "dump_extra=freq=keyframe"},
        {__LINE__, v, 0, "0", "dump_extra=freq=all,remove_extra=freq=all"},
        {__LINE__, v, 0, "V", "noise=amount=50:drop=0"},
        {__LINE__, v, 1, "a", "chomp"},
        {__LINE__, v, 1, "a:0", "noise=amount=7"},
        {__LINE__, v, 1, "1", "setts=pts=PTS+N*3:dts=DTS+N*3"},
        {__LINE__, v, 0, "v", "setts=ts='TS*2'"},
        {__LINE__, w, 0, "v", "mpeg2_metadata=colour_primaries=5:transfer_characteristics=6:matrix_coefficients=5"},
        {__LINE__, w, 0, "v", "remove_extra,dump_extra,'mpeg2_metadata=frame_rate=30/1'"},
        {__LINE__, a, 0, "", "h264_metadata=colour_primaries=9:transfer_characteristics=18:matrix_coefficients=9"},
        {__LINE__, a, 0, "v", "filter_units=remove_types=6"},
        {__LINE__, a, 0, "v", "filter_units=pass_types=1-5|7-8,h264_metadata=aud=insert"},
        {__LINE__, a, 0, "v", "h264_metadata=sei_user_data=086f3693b7b34f2c965321492feee5b8+a\\,b"},
    };
    for (size_t i = 0; i < sizeof(same) / sizeof(same[0]); i++) {
        if (takes(PLAIN, (int)i, 5)) {
            same_as_ffmpeg(same[i].film, to, same[i].stream, same[i].rule, same[i].filters, same[i].line);
        }
    }

    // The last rule that fits counts.
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL), actual = 0;
    EQ(pion_ffmpeg_remux_bsf(h, NAMES("\0noise=amount=1\0a\0chomp\0v\0null"), 3), 0);
    EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *plain = load(v), *m = load(to);
    EQ(m->n, plain->n);
    for (int s = 0; s < 2; s++) {
        for (int i = 0; i < count(plain, s); i++) {
            CHECK(m->p[nth(m, s, i)].sum == plain->p[nth(plain, s, i)].sum);
        }
    }
    unload(m);

    // Beside the streams of the clips: counted in the output.
    h = remuxer(to, PION_FFMPEG_COPY_VIDEO);
    EQ(pion_ffmpeg_remux_bsf(h, NAMES("a:1\0noise=amount=7"), 1), 0);
    EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    for (int i = 0; i < 2; i++) {
        EQ(pion_ffmpeg_remux_track(h, v, (int64_t)strlen(v), NULL, 0, 1, 0, NULL, 0, 0), 0);
    }
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    made_t *want = by_ffmpeg(v, 1, "noise=amount=7");
    m = load(to);
    EQ(m->f->nb_streams, 3);
    CHECK(count(m, 1) > 80 && count(m, 2) == count(m, 1));
    int changed = 0;
    for (int i = 0; i < count(m, 1); i++) {
        CHECK(m->p[nth(m, 1, i)].sum == plain->p[nth(plain, 1, i)].sum && m->p[nth(m, 2, i)].sum == want->sum[i]);
        changed += m->p[nth(m, 1, i)].sum != m->p[nth(m, 2, i)].sum;
    }
    CHECK(changed > 0);
    free(want);
    unload(m);
    unload(plain);

    // A cover is no picture of the film: no filter for `v` or for all gets it, and it does not count.
    EQ(described(at(t, "about.mp4"), NAMES("\0\0mpeg4\0\0\0" AAC), 0, RED, sizeof(RED)), 0);
    EQ(copy_with(t, to, PION_FFMPEG_COPY_ALL, "", "noise=amount=5"), 0);
    int64_t r = reader(to, 1, 1), cover_len = 0;
    CHECK(r > 0);
    uint8_t *cover = NULL;
    EQ((cover_len = pion_ffmpeg_reader_cover(r, &cover)), (int64_t)sizeof(RED));
    CHECK(memcmp(cover, RED, sizeof(RED)) == 0);
    pion_ffmpeg_free(cover);
    EQ(pion_ffmpeg_reader_close(r), 0);
    at(to, "bsf.mp4"); // where the cover is a stream like the others
    EQ(copy_with(t, to, PION_FFMPEG_COPY_ALL, "v", "mpeg4_unpack_bframes"), 0); // it does not take PNG
    SAYS(copy_with(t, to, PION_FFMPEG_COPY_ALL, "v:1", "null"), PION_FFMPEG_E_BSF_STREAM, "'v:1'", "");
    SAYS(copy_with(t, to, PION_FFMPEG_COPY_ALL, "2", "null"), PION_FFMPEG_E_BSF_STREAM, "'2'", "");
    unlink(t);

    // What a container needs by itself still happens, behind the caller's filters. AAC from ADTS into MP4 and back, H.264
    // from MP4 to a bare stream.
    EQ(copy_with(v, at(t, "bsf.ts"), PION_FFMPEG_COPY_ALL, "a", "null"), 0);
    EQ(copy_with(t, at(to, "bsf.mp4"), PION_FFMPEG_COPY_ALL, "a", "null"), 0);
    m = load(to);
    plain = load(v);
    CHECK(m->f->streams[1]->codecpar->extradata_size >= 2);
    CHECK(near(count(m, 1), count(plain, 1), 1) && m->p[nth(m, 1, 5)].size == plain->p[nth(plain, 1, 5)].size);
    unload(m);
    unload(plain);
    if (av_guess_format("h264", NULL, NULL) == NULL) { // a small build leaves it out
        printf("ok bitstream filters, but no H.264 without a container: no muxer\n");
        return;
    }
    EQ(copy_with(a, at(to, "bsf.h264"), PION_FFMPEG_COPY_ALL, "v", "filter_units=remove_types=6"), 0);
    units_t u;
    int64_t len = 0;
    uint8_t *bytes = slurp(to, &len);
    CHECK(len > 0 && len <= (int64_t)sizeof(u.bytes) * 5);
    int sei = 0, pictures = 0, sets = 0;
    for (int64_t i = 0; i + 3 < len; i++) {
        if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1) {
            int kind = bytes[i + 3] & 31;
            sei += kind == 6;
            pictures += kind == 1 || kind == 5;
            sets += kind == 7;
        }
    }
    free(bytes);
    EQ(sei, 0);
    EQ(pictures, 15);
    CHECK(sets >= 1);
    printf("ok bitstream filters\n");
}

// What the container says, without a look at the stream.
static void said_by_container(const char *path, AVCodecParameters *par) {
    AVFormatContext *in = NULL;
    CHECK(avformat_open_input(&in, path, NULL, NULL) >= 0);
    CHECK(in->nb_streams >= 1 && avcodec_parameters_copy(par, in->streams[0]->codecpar) >= 0);
    if (in->streams[0]->sample_aspect_ratio.num > 0) {
        par->sample_aspect_ratio = in->streams[0]->sample_aspect_ratio;
    }
    avformat_close_input(&in);
}

// What a decoder says of the first picture that is given nothing but the packets and the headers.
static int said_by_stream(const char *path, AVFrame *frame) {
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, path, NULL, NULL) >= 0);
    const AVCodecParameters *par = in->streams[0]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    AVCodecContext *c = codec != NULL ? avcodec_alloc_context3(codec) : NULL;
    CHECK(c != NULL);
    c->extradata = av_mallocz((size_t)par->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
    CHECK(c->extradata != NULL);
    memcpy(c->extradata, par->extradata, (size_t)par->extradata_size);
    c->extradata_size = par->extradata_size;
    c->thread_count = 1;
    c->flags |= AV_CODEC_FLAG_UNALIGNED; // else it leaves some of what is to be cut off on the left
    CHECK(avcodec_open2(c, codec, NULL) >= 0);
    int frames = 0;
    AVFrame *next = av_frame_alloc();
    CHECK(next != NULL);
    for (int over = 0; !over;) {
        over = av_read_frame(in, pkt) < 0;
        CHECK(avcodec_send_packet(c, over ? NULL : pkt) >= 0);
        av_packet_unref(pkt);
        while (avcodec_receive_frame(c, next) >= 0) {
            CHECK((next->flags & AV_FRAME_FLAG_CORRUPT) == 0);
            if (frames++ == 0) {
                av_frame_move_ref(frame, next);
            }
            av_frame_unref(next);
        }
    }
    av_frame_free(&next);
    avcodec_free_context(&c);
    av_packet_free(&pkt);
    avformat_close_input(&in);
    return frames;
}

typedef struct label { // -1: nothing is said of it, and HEVC's decoder has a guess
    const char *filters;
    int primaries, trc, matrix, range, w, h, sar_num, sar_den;
} label_t;

// The container has to say what the stream says.
static void check_label(const char *from, const char *ext, const label_t *l) {
    char name[64], to[512];
    snprintf(name, sizeof(name), "bsf.%s", ext);
    EQ(copy_with(from, at(to, name), PION_FFMPEG_COPY_ALL, "v", l->filters), 0);
    AVCodecParameters *par = avcodec_parameters_alloc();
    AVFrame *frame = av_frame_alloc();
    CHECK(par != NULL && frame != NULL);
    said_by_container(to, par);
    EQ(said_by_stream(to, frame), 3);
    if (par->sample_aspect_ratio.num == 0) {
        par->sample_aspect_ratio = (AVRational){1, 1};
    }
    if (frame->sample_aspect_ratio.num == 0) {
        frame->sample_aspect_ratio = (AVRational){1, 1};
    }
    const int want[] = {l->primaries, l->trc, l->matrix, l->range, l->w, l->h, l->sar_num, l->sar_den};
    const int box[] = {par->color_primaries, par->color_trc, par->color_space, par->color_range, par->width, par->height,
                       par->sample_aspect_ratio.num, par->sample_aspect_ratio.den};
    const int stream[] = {frame->color_primaries, frame->color_trc, frame->colorspace, frame->color_range, frame->width, frame->height,
                          frame->sample_aspect_ratio.num, frame->sample_aspect_ratio.den};
    for (int i = 0; i < 8; i++) {
        if (want[i] >= 0 && (box[i] != want[i] || stream[i] != want[i])) {
            fprintf(stderr, "%s, %s: label %d is %d in the container, %d in the stream, not %d\n", l->filters, to, i, box[i], stream[i], want[i]);
            exit(1);
        }
    }
    avcodec_parameters_free(&par);
    av_frame_free(&frame);
}

static void test_bsf_labels(void) {
    char from[512], to[512];
    for (int hevc = 0; hevc < 2; hevc++) {
        const char *name = hevc ? "hevc_metadata" : "h264_metadata";
        char colours[160], range[96], cropped[96], one[96], wide[96], both[160], twice[200];
        snprintf(colours, sizeof(colours), "%s=colour_primaries=9:transfer_characteristics=16:matrix_coefficients=9:video_full_range_flag=1", name);
        snprintf(range, sizeof(range), "%s=colour_primaries=1:transfer_characteristics=1:matrix_coefficients=1", name);
        snprintf(cropped, sizeof(cropped), "%s=crop_left=8:crop_right=16:crop_top=4:crop_bottom=20", name);
        snprintf(one, sizeof(one), "%s=crop_top=10", name);
        snprintf(wide, sizeof(wide), "%s=sample_aspect_ratio=4/3", name);
        snprintf(both, sizeof(both), "null,%s=crop_right=0:crop_bottom=0,%s=sample_aspect_ratio=2", name, name);
        snprintf(twice, sizeof(twice), "%s=colour_primaries=9:transfer_characteristics=16:matrix_coefficients=9,%s=colour_primaries=1:transfer_characteristics=1", name, name);
        const label_t labels[] = {
            {colours, 9, 16, 9, AVCOL_RANGE_JPEG, 60, 50, 1, 1}, {range, 1, 1, 1, AVCOL_RANGE_MPEG, 60, 50, 1, 1},
            {cropped, 2, 2, 2, -1, 40, 40, 1, 1},                {one, 2, 2, 2, -1, 60, 40, 1, 1},
            {wide, 2, 2, 2, -1, 60, 50, 4, 3},                   {both, 2, 2, 2, -1, 64, 64, 2, 1},
            {twice, 1, 1, 9, AVCOL_RANGE_MPEG, 60, 50, 1, 1},
        };
        make_tiny(at(from, "tiny.mp4"), hevc, 1, 0, 12800);
        for (int i = 0; i < 2 * (int)(sizeof(labels) / sizeof(labels[0])); i++) {
            if (takes(PLAIN, i + hevc, 5)) {
                check_label(from, i % 2 == 0 ? "mp4" : "mkv", &labels[i / 2]);
            }
        }
        // What the filter refuses comes before the file.
        char odd[96];
        snprintf(odd, sizeof(odd), "%s=crop_left=1", name);
        SAYS(copy_with(from, at(to, "bsf.mp4"), PION_FFMPEG_COPY_ALL, "v", odd), PION_FFMPEG_E_BSF_STREAM, name, "options");
        no_trace("bsf.mp4");
    }
    // MPEG-2 writes only three shapes, and square pixels for any other.
    AVCodecParameters *par = avcodec_parameters_alloc();
    CHECK(par != NULL);
    char w[512];
    make(at(w, "w.mkv"), NAMES("\0\0mpeg2video\0\0g=12\n\0mp2\0"), 1000000);
    static const struct {
        const char *filters;
        int num, den;
    } shapes[] = {{"mpeg2_metadata=display_aspect_ratio=4/3", 4 * H, 3 * W}, {"mpeg2_metadata=display_aspect_ratio=32/18", 16 * H, 9 * W},
                  {"mpeg2_metadata=display_aspect_ratio=7/3", 1, 1}};
    for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        EQ(copy_with(w, at(to, "bsf.mkv"), PION_FFMPEG_COPY_ALL, "v", shapes[i].filters), 0);
        AVFrame *frame = av_frame_alloc();
        CHECK(frame != NULL);
        said_by_container(to, par);
        EQ(said_by_stream(to, frame), FRAMES);
        AVRational want = {shapes[i].num, shapes[i].den}, box = par->sample_aspect_ratio.num > 0 ? par->sample_aspect_ratio : (AVRational){1, 1};
        CHECK(fabs(av_q2d(box) - av_q2d(want)) < 0.01 * av_q2d(want));
        CHECK(fabs(av_q2d(frame->sample_aspect_ratio) - av_q2d(want)) < 0.01 * av_q2d(want));
        av_frame_free(&frame);
    }
    avcodec_parameters_free(&par);
    printf("ok bitstream filter labels\n");
}

#if defined(PION_FFMPEG_TESTING)
// All pictures of a film that has only a few, how large they were to be, and whether its reader had a device at first and
// at the end.
enum { GROUPS = 4, SHOWN = 3 * GROUPS, MOST_SHOWN = 3 * SHOWN }; // fewer packets FFmpeg would not take for an MPEG-TS
typedef struct seen {
    int n, w[MOST_SHOWN], h[MOST_SHOWN], said_w, said_h, first, last;
    uint8_t *rgba[MOST_SHOWN];
} seen_t;

static void look_at(const char *path, int device, int threads, seen_t *s) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, threads}, info[16], got = 0;
    char codec[PION_FFMPEG_NAME_CAP], format[PION_FFMPEG_NAME_CAP];
    cfg[PION_FFMPEG_RCFG_HARDWARE] = device;
    memset(s, 0, sizeof(*s));
    if (device) {
        pion_ffmpeg_test_device_fails(1 << 30, -1, 0); // a pretended one, if there is no other
    }
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    EQ(pion_ffmpeg_reader_stream(h, 0, info, codec, format), 0);
    s->said_w = (int)info[1];
    s->said_h = (int)info[2];
    s->first = pion_ffmpeg_test_has_device(h);
    while (s->n < MOST_SHOWN && (got = pion_ffmpeg_reader_next(h, &s->rgba[s->n], info)) > 0) {
        s->w[s->n] = (int)info[3];
        s->h[s->n] = (int)info[4];
        EQ(got, info[3] * info[4] * 4);
        s->n++;
    }
    s->last = pion_ffmpeg_test_has_device(h);
    EQ(s->n == MOST_SHOWN ? pion_ffmpeg_reader_next(h, &(uint8_t *){NULL}, info) : got, 0); // and no more
    pion_ffmpeg_test_device_fails(-1, -1, 0);
    EQ(pion_ffmpeg_reader_close(h), 0);
}

static void unsee(seen_t *s) {
    for (int i = 0; i < s->n; i++) {
        pion_ffmpeg_free(s->rgba[i]);
    }
}

// Picture `at` of `s` is picture `of` of `whole` without the edges `cut`: left, right, top, bottom. Four pixels at each
// edge are not compared: into their colours goes what lies beyond it, which only `whole` has.
static void is_part(const seen_t *s, int at, const seen_t *whole, int of, const int cut[4]) {
    int w = whole->w[of] - cut[0] - cut[1], h = whole->h[of] - cut[2] - cut[3];
    EQ(s->w[at], w);
    EQ(s->h[at], h);
    for (int y = 4; y < h - 4; y++) {
        const uint8_t *is = s->rgba[at] + (y * w + 4) * 4;
        const uint8_t *want = whole->rgba[of] + ((y + cut[2]) * whole->w[of] + cut[0] + 4) * 4;
        CHECK(memcmp(is, want, (size_t)(w - 8) * 4) == 0);
    }
}

static void cut_edges(const char *from, const char *to, int hevc, const int cut[4]) {
    char filter[128];
    snprintf(filter, sizeof(filter), "%s_metadata=crop_left=%d:crop_right=%d:crop_top=%d:crop_bottom=%d", hevc ? "hevc" : "h264",
             cut[0], cut[1], cut[2], cut[3]);
    EQ(copy_with(from, to, PION_FFMPEG_COPY_ALL, "v", filter), 0);
}

// A film may bring several sequence parameter sets, and its slices say which one counts. These are number 1, which none of
// them asks for, and cut nothing off.
static const uint8_t SPARE_H264[] = {0x67, 0x64, 0x00, 0x0a, 0x4b, 0x2d, 0x08, 0x4c, 0x80};
static const uint8_t SPARE_HEVC[] = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00,
                                     0x00, 0x03, 0x00, 0x1e, 0x48, 0x08, 0x20, 0x41, 0x65, 0xae, 0xaf, 0x08, 0x20};

// The MP4 `from` as another one, with a spare set in front of its own; of HEVC one for `layer`.
static void add_spare(const char *from, const char *to, int hevc, int layer) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, from, NULL, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = 0;
    st->time_base = in->streams[0]->time_base;
    const uint8_t *was = st->codecpar->extradata, *unit = hevc ? SPARE_HEVC : SPARE_H264;
    int n = hevc ? sizeof(SPARE_HEVC) : sizeof(SPARE_H264), at = hevc ? 23 : 6, count = at - 1;
    if (hevc) { // behind the VPS, without which FFmpeg 5.1 reads no other set
        CHECK((was[at] & 63) == 32 && AV_RB16(was + at + 1) == 1);
        at += 5 + AV_RB16(was + at + 3);
    }
    int size = at;
    uint8_t *head = av_mallocz((size_t)(st->codecpar->extradata_size + n + 5 + AV_INPUT_BUFFER_PADDING_SIZE));
    CHECK(head != NULL && was[0] == 1 && st->codecpar->extradata_size > at);
    memcpy(head, was, (size_t)at);
    head[count]++; // `avcC`: how many sets, `hvcC`: how many kinds of them
    if (hevc) {
        head[size] = 33;
        head[size + 2] = 1;
        size += 3;
    }
    head[size + 1] = (uint8_t)n;
    memcpy(head + size + 2, unit, (size_t)n);
    head[size + 3] = (uint8_t)(head[size + 3] | layer << 3);
    size += 2 + n;
    memcpy(head + size, was + at, (size_t)(st->codecpar->extradata_size - at));
    av_freep(&st->codecpar->extradata);
    st->codecpar->extradata = head;
    st->codecpar->extradata_size += size - at;
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    while (av_read_frame(in, pkt) >= 0) {
        av_packet_rescale_ts(pkt, in->streams[0]->time_base, st->time_base);
        pkt->pos = -1;
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
}

// H.264 `a` and behind it `b`, as FLV: there the header of `b` is a packet of its own, and in the stream is only a spare one.
static void join_as_flv(const char *to, const char *a, const char *b) {
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    for (int i = 0, n = 0; i < 2; i++) {
        AVFormatContext *in = NULL;
        CHECK(avformat_open_input(&in, i == 0 ? a : b, NULL, NULL) >= 0);
        const AVCodecParameters *par = in->streams[0]->codecpar;
        if (i == 0) {
            CHECK(avcodec_parameters_copy(st->codecpar, par) >= 0);
            st->codecpar->codec_tag = 0;
            CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
        }
        for (int first = i; av_read_frame(in, pkt) >= 0; first = 0) {
            if (first) {
                uint8_t *head = av_packet_new_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, (size_t)par->extradata_size);
                CHECK(head != NULL);
                memcpy(head, par->extradata, (size_t)par->extradata_size);
                int size = pkt->size, more = 4 + (int)sizeof(SPARE_H264);
                CHECK(av_grow_packet(pkt, more) >= 0);
                memmove(pkt->data + more, pkt->data, (size_t)size);
                AV_WB32(pkt->data, sizeof(SPARE_H264));
                memcpy(pkt->data + 4, SPARE_H264, sizeof(SPARE_H264));
            }
            pkt->pts = pkt->dts = av_rescale_q(n++, (AVRational){1, 25}, st->time_base);
            pkt->duration = av_rescale_q(1, (AVRational){1, 25}, st->time_base);
            pkt->pos = -1;
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
        avformat_close_input(&in);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

static uint64_t sum_first(const char *path) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, [PION_FFMPEG_RCFG_THREADS] = 1}, info[9];
    uint8_t *x = NULL;
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    int64_t n = pion_ffmpeg_reader_next(h, &x, info);
    CHECK(n > 0);
    uint64_t sum = sum_of(x, (int)n);
    pion_ffmpeg_free(x);
    EQ(pion_ffmpeg_reader_close(h), 0);
    return sum;
}

// The colours of a picture are made with the matrix that the stream names, else with the container's, else with the usual one.
static void test_told_matrix(void) {
    static const char *const BT709[2] = {"h264_metadata=colour_primaries=1:transfer_characteristics=1:matrix_coefficients=1",
                                         "hevc_metadata=colour_primaries=1:transfer_characteristics=1:matrix_coefficients=1"};
    char path[512], told[512];
    for (int hevc = 0; hevc < 2; hevc++) {
        make_tiny(at(path, "tiny.mp4"), hevc, 1, 0, 12800);
        uint64_t usual = sum_first(path);
        EQ(copy_with(path, at(told, "told.mp4"), PION_FFMPEG_COPY_ALL, "v", BT709[hevc]), 0);
        uint64_t bt709 = sum_first(told);
        CHECK(bt709 != usual);
        make_tiny(path, hevc, 1, 3, 12800);
        EQ(sum_first(path), keeps_label(hevc) ? bt709 : usual);
        int64_t len = 0, k = 0; // the stream says BT.709 still, and the container BT.601
        uint8_t *bytes = slurp(told, &len);
        while (k + 14 <= len && memcmp(bytes + k, "colrnclx", 8) != 0) {
            k++;
        }
        CHECK(k + 14 <= len && bytes[k + 13] == AVCOL_SPC_BT709);
        bytes[k + 13] = AVCOL_SPC_SMPTE170M;
        FILE *f = fopen(told, "wb");
        CHECK(f != NULL && fwrite(bytes, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
        free(bytes);
        EQ(sum_first(told), bt709);
        CHECK(unlink(path) == 0 && unlink(told) == 0);
    }
    printf("ok who says the matrix\n");
}

static void join_bytes(const char *to, const char *a, const char *b) {
    FILE *f = fopen(to, "wb");
    CHECK(f != NULL);
    for (int i = 0; i < 2; i++) {
        int64_t len = 0;
        uint8_t *bytes = slurp(i == 0 ? a : b, &len);
        CHECK(fwrite(bytes, 1, (size_t)len, f) == (size_t)len);
        free(bytes);
    }
    CHECK(fclose(f) == 0);
}

// H.264 and HEVC may tell to leave out some of the coded picture, not only at the right and at the bottom. All of it is
// left out, by a device too, and one that begins at the corner all the same gets no such film, or not from there on
// where that changes on the way. A reader that leaves the edge to its caller (`uncut`) gives all of it.
static void test_cut_edges(void) {
    static const int none[4] = {0, 0, 0, 0}, inside[4] = {6, 10, 4, 8};
    static const int cuts[][4] = {{0, 4, 0, 14}, {2, 0, 0, 0}, {34, 0, 0, 0}, {0, 0, 2, 0}, {0, 0, 14, 10}, {6, 10, 4, 8}};
    char tiny[512], whole[512], cut[512], joined[512];
    for (int hevc = 0; hevc < 2; hevc++) {
        make_tiny(at(tiny, "tiny.mp4"), hevc, GROUPS, 0, 12800);
        for (int ts = 0; ts < 2; ts++) { // where the headers are before each keyframe
            cut_edges(tiny, at(whole, ts ? "whole.ts" : "whole.mp4"), hevc, none);
            at(cut, ts ? "cut.ts" : "cut.mp4");
            seen_t all, s;
            look_at(whole, 0, 1, &all);
            EQ(all.n, SHOWN);
            EQ(all.w[0], 64);
            EQ(all.h[0], 64);
            look_at(whole, 1, 1, &s);
            int kind = s.first;
            CHECK(kind != 0 && s.last == kind);
            EQ(s.n, SHOWN);
            for (int i = 0; i < SHOWN; i++) {
                is_part(&s, i, &all, i, none);
            }
            unsee(&s);
            for (size_t c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++) {
                if (!takes(PLAIN, hevc * 12 + ts * 6 + (int)c, 5)) {
                    continue;
                }
                cut_edges(tiny, cut, hevc, cuts[c]);
                for (int device = 0; device < 2; device++) {
                    look_at(cut, device, 1, &s);
                    EQ(s.first, !device || (kind == 1 && (cuts[c][0] > 0 || cuts[c][2] > 0)) ? 0 : kind);
                    EQ(s.last, s.first);
                    EQ(s.n, SHOWN);
                    CHECK(s.said_w == s.w[0] && s.said_h == s.h[0]);
                    for (int i = 0; i < SHOWN; i++) {
                        is_part(&s, i, &all, i, cuts[c]);
                    }
                    unsee(&s);
                    if (s.first == 1) {
                        continue; // VideoToolbox cuts it off all the same
                    }
                    pion_ffmpeg_test_uncut(1);
                    look_at(cut, device, 1, &s);
                    pion_ffmpeg_test_uncut(0);
                    EQ(s.n, SHOWN);
                    for (int i = 0; i < SHOWN; i++) {
                        is_part(&s, i, &all, i, none);
                    }
                    unsee(&s);
                }
                // Public PION_FFMPEG_RCFG_UNCUT (`apply_cropping = false`) works for both CPU and hardware=Auto
                // (even on VideoToolbox), and rejects values other than 0/1.
                for (int device = 0; device < 2; device++) {
                    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1}, info[16];
                    cfg[PION_FFMPEG_RCFG_HARDWARE] = device;
                    cfg[PION_FFMPEG_RCFG_UNCUT] = 1;
                    int64_t h = pion_ffmpeg_reader_open(cut, (int64_t)strlen(cut), cfg);
                    CHECK(h > 0);
                    memset(&s, 0, sizeof(s));
                    int64_t got = 0;
                    while (s.n < MOST_SHOWN && (got = pion_ffmpeg_reader_next(h, &s.rgba[s.n], info)) > 0) {
                        s.w[s.n] = (int)info[3];
                        s.h[s.n] = (int)info[4];
                        EQ(got, info[3] * info[4] * 4);
                        s.n++;
                    }
                    EQ(got, 0);
                    EQ(s.n, SHOWN);
                    for (int i = 0; i < SHOWN; i++) {
                        is_part(&s, i, &all, i, none);
                    }
                    unsee(&s);
                    EQ(pion_ffmpeg_reader_close(h), 0);
                }
                {
                    int64_t bad_cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
                    bad_cfg[PION_FFMPEG_RCFG_UNCUT] = 2;
                    EQ(pion_ffmpeg_reader_open(cut, (int64_t)strlen(cut), bad_cfg), PION_FFMPEG_E_BAD_ARG);
                }
            }
            for (int layer = 0; layer <= hevc; layer++) { // whatever the first set says
                if (!takes(PLAIN, hevc * 4 + ts * 2 + layer, 7)) {
                    continue;
                }
                char mp4[512], spare[512];
                cut_edges(tiny, at(mp4, "cut.mp4"), hevc, inside);
                add_spare(mp4, at(spare, "spare.mp4"), hevc, layer);
                if (ts) {
                    EQ(copy_with(at(mp4, "spare.mp4"), at(spare, "spare.ts"), PION_FFMPEG_COPY_ALL, "v", "null"), 0);
                }
                look_at(spare, 1, 1, &s);
                EQ(s.first, kind == 1 ? 0 : kind);
                EQ(s.n, SHOWN);
                for (int i = 0; i < SHOWN; i++) {
                    is_part(&s, i, &all, i, inside);
                }
                unsee(&s);
                cut_edges(spare, cut, hevc, inside); // which the filter does not take for the film's either
                look_at(cut, 0, 1, &s);
                CHECK(s.n == SHOWN && s.said_w == s.w[0] && s.said_h == s.h[0]);
                is_part(&s, 0, &all, 0, inside);
                unsee(&s);
                CHECK(unlink(spare) == 0 && (!ts || unlink(mp4) == 0));
            }
            cut_edges(tiny, cut, hevc, inside);
            if (ts) {
                join_bytes(at(joined, "joined.ts"), whole, cut);
            } else if (!hevc && av_guess_format("flv", NULL, NULL) != NULL) {
                join_as_flv(at(joined, "joined.flv"), whole, cut);
            } else {
                unsee(&all);
                continue;
            }
            for (int device = 0; device < 2; device++) {
                for (int several = 0; several < 2; several++) { // then pictures come packets later
                    if (!has_threads(several)) {
                        continue;
                    }
                    look_at(joined, device, several ? THREADS : 1, &s);
                    EQ(s.first, device ? kind : 0);
                    EQ(s.last, kind == 1 ? 0 : s.first);
                    EQ(s.n, 2 * SHOWN);
                    for (int i = 0; i < 2 * SHOWN; i++) {
                        is_part(&s, i, &all, i % SHOWN, i < SHOWN ? none : inside);
                    }
                    unsee(&s);
                }
            }
            unsee(&all);
            CHECK(unlink(joined) == 0);
        }
    }
    static const char *const made[] = {"tiny.mp4", "whole.mp4", "whole.ts", "cut.mp4", "cut.ts"};
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++) {
        CHECK(unlink(at(tiny, made[i])) == 0);
    }
    printf("ok edges cut off\n");
}

static void test_cut_edges_transcode(void) {
    static const int crop[4] = {6, 10, 4, 8};
    char tiny[512], cut[512], out_cut[512], out_uncut[512], file_url_buf[600];
    make_tiny(at(tiny, "tiny_tc.mp4"), 0, GROUPS, 0, 12800);
    cut_edges(tiny, at(cut, "cut_tc.mp4"), 0, crop);
    at(out_cut, "tc_cropped.mkv");
    at(out_uncut, "tc_uncut.mkv");
    snprintf(file_url_buf, sizeof(file_url_buf), "file:%s", cut);
    for (int via_url = 0; via_url < 2; via_url++) {
        for (int apply = 0; apply < 2; apply++) {
            int64_t th = pion_ffmpeg_transcode_open(1), tinfo[4];
            CHECK(th > 0);
            const char *dst = apply ? out_cut : out_uncut;
            int64_t wcells[PION_FFMPEG_WCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
            const char tnames[] = "matroska\0\0ffv1\0\0";
            const char tmaps[] = "\0";
            int64_t mcells[2] = {0, 0};
            EQ(pion_ffmpeg_transcode_output(NULL, th, dst, (int64_t)strlen(dst), 0, tnames, (int64_t)sizeof(tnames),
                                            wcells, tmaps, (int64_t)sizeof(tmaps), "", 0, mcells, NULL, 0, 0),
               0);
            if (via_url) {
                static const char net_file[] = "file\0";
                EQ(pion_ffmpeg_transcode_input_url(th, file_url_buf, (int64_t)strlen(file_url_buf), net_file,
                                                   (int64_t)sizeof(net_file), 5000, 0, NULL, 0),
                   0);
            } else {
                EQ(pion_ffmpeg_transcode_input(th, cut, (int64_t)strlen(cut), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, "",
                                               0),
                   0);
            }
            EQ(pion_ffmpeg_transcode_set_cropping(th, -1, 2), PION_FFMPEG_E_BAD_ARG);
            EQ(pion_ffmpeg_transcode_set_cropping(th, 9, 0), PION_FFMPEG_E_BAD_ARG);
            EQ(pion_ffmpeg_transcode_set_cropping(th, -1, apply), 0);
            EQ(pion_ffmpeg_transcode_start(th, "", 1, 0), 0);
            int32_t rc = 1;
            while (rc == 1) {
                rc = pion_ffmpeg_transcode_step(th, 50, tinfo);
            }
            EQ(rc, 0);
            EQ(pion_ffmpeg_transcode_close(th), 0);
            int64_t r = reader(dst, 0, 0);
            int64_t sinfo[16];
            char scodec[PION_FFMPEG_NAME_CAP], sfmt[PION_FFMPEG_NAME_CAP];
            EQ(pion_ffmpeg_reader_stream(r, 0, sinfo, scodec, sfmt), 0);
            EQ(sinfo[1], apply ? 64 - crop[0] - crop[1] : 64);
            EQ(sinfo[2], apply ? 64 - crop[2] - crop[3] : 64);
            EQ(pion_ffmpeg_reader_close(r), 0);
            CHECK(unlink(dst) == 0);
        }
    }
    CHECK(unlink(tiny) == 0);
    CHECK(unlink(cut) == 0);
    printf("ok edges cut off transcode\n");
}
#endif

// A file whose only stream says it is `id`, with five packets that hold nothing.
static void make_of(const char *to, enum AVCodecID id, int w, int h) {
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id = id;
    st->codecpar->width = w;
    st->codecpar->height = h;
    st->time_base = (AVRational){1, 12800};
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i < 5; i++) {
        CHECK(av_new_packet(pkt, 4096) >= 0);
        memset(pkt->data, i + 2, 4096);
        AV_WB32(pkt->data + 2048, 1); // the second field
        pkt->flags = AV_PKT_FLAG_KEY;
        pkt->pts = pkt->dts = i * 512;
        pkt->duration = 512;
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

// The cues of a SubRip file, all of them words, in the text format of MP4.
static void make_cues(const char *srt, const char *to) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, srt, NULL, NULL) >= 0 && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    st->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
    st->codecpar->codec_id = AV_CODEC_ID_MOV_TEXT;
    st->time_base = (AVRational){1, 1000};
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    while (av_read_frame(in, pkt) >= 0) {
        int n = pkt->size;
        CHECK(av_grow_packet(pkt, 2) >= 0); // its length comes first
        memmove(pkt->data + 2, pkt->data, (size_t)n);
        AV_WB16(pkt->data, n);
        av_packet_rescale_ts(pkt, in->streams[0]->time_base, st->time_base);
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
}

// The pictures of `v` with the subtitles of `words` beside them.
static int32_t words_with(const char *v, const char *words, const char *to, const char *filters) {
    int64_t h = remuxer(to, PION_FFMPEG_COPY_VIDEO), actual = 0;
    EQ(say_filters(h, "s", filters), 0);
    EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    int32_t rc = pion_ffmpeg_remux_track(h, words, (int64_t)strlen(words), NULL, 0, 0, 0, NULL, 0, 0);
    rc = rc == 0 ? run(h) : rc;
    EQ(pion_ffmpeg_remux_close(h), 0);
    return rc;
}

static void check_words(const char *path, enum AVCodecID id, const char *one, const char *two, int size) {
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, path, NULL, NULL) >= 0 && in->nb_streams == 2);
    const AVCodecParameters *par = in->streams[1]->codecpar;
    EQ(par->codec_id, id);
    CHECK(id != AV_CODEC_ID_MOV_TEXT || (par->extradata_size >= 48 && memcmp(par->extradata + 34, "ftab", 4) == 0));
    int said = 0;
    while (av_read_frame(in, pkt) >= 0) {
        // MP4 has empty ones between them.
        if (pkt->stream_index == 1 && pkt->size == size) {
            CHECK(said < 2 && memcmp(pkt->data, said == 0 ? one : two, (size_t)size) == 0);
            CHECK(near((int)pkt->pts * 10 / (int)(in->streams[1]->time_base.den / 100), said == 0 ? 100 : 500, 2));
            said++;
        }
        av_packet_unref(pkt);
    }
    EQ(said, 2);
    av_packet_free(&pkt);
    avformat_close_input(&in);
}

// Subtitles of MP4, which Matroska does not take, and back.
static void test_bsf_cues(void) {
    char srt[512], words[512], mkv[512], mp4[512], v[512];
    if (av_find_input_format("srt") == NULL) { // a small build may leave it out
        printf("skipped bitstream filters of subtitles: no demuxer\n");
        return;
    }
    FILE *f = fopen(at(srt, "bsf.srt"), "wb");
    CHECK(f != NULL && fputs("1\n00:00:00,100 --> 00:00:00,400\nOne\n\n2\n00:00:00,500 --> 00:00:00,900\nTwo\n", f) >= 0 && fclose(f) == 0);
    make_cues(srt, at(words, "words.mp4"));
    at(mkv, "bsf.mkv");
    at(v, "v.mp4");
    EQ(words_with(v, words, mkv, "null"), PION_FFMPEG_E_CONTAINER);
    EQ(words_with(v, words, mkv, "mov2textsub"), 0);
    check_words(mkv, AV_CODEC_ID_SUBRIP, "One", "Two", 3); // Matroska has one name for both
    EQ(words_with(v, srt, at(mp4, "bsf.mp4"), "null"), PION_FFMPEG_E_CONTAINER);
    EQ(words_with(v, srt, mp4, "text2movsub"), 0);
    check_words(mp4, AV_CODEC_ID_MOV_TEXT, "\0\3One", "\0\3Two", 5);
    EQ(words_with(v, words, mp4, "mov2textsub,text2movsub"), 0);
    check_words(mp4, AV_CODEC_ID_MOV_TEXT, "\0\3One", "\0\3Two", 5);
    SAYS(words_with(v, words, mp4, "text2movsub"), PION_FFMPEG_E_BSF_STREAM, "text2movsub", "does not take mov_text");
    SAYS(words_with(v, srt, mkv, "mov2textsub"), PION_FFMPEG_E_BSF_STREAM, "mov2textsub", "does not take subrip");
    SAYS(copy_with(v, mkv, PION_FFMPEG_COPY_ALL, "a", "mov2textsub"), PION_FFMPEG_E_BSF_STREAM, "mov2textsub", "does not take aac");
    unlink(srt);
    unlink(words);
    printf("ok bitstream filters of subtitles\n");
}

// Another codec behind the filter: that is the one the container is asked for and told.
static void test_bsf_codec(void) {
    if (pion_ffmpeg_has_bsf("media100_to_mjpegb", 18) == 0) {
        printf("skipped bitstream filters to another codec\n");
        return;
    }
    char from[512], to[512];
    int64_t actual = 0;
    enum AVCodecID id = avcodec_descriptor_get_by_name("media100")->id; // headers of 5.1 do not know it
    make_of(at(from, "media100.mov"), id, 64, 48);
    media_t *m = load(from);
    EQ(m->f->streams[0]->codecpar->codec_id, id);
    unload(m);
    same_as_ffmpeg(from, at(to, "bsf.mov"), 0, "v", "null,media100_to_mjpegb,null", __LINE__);
    m = load(to);
    const AVCodecParameters *par = m->f->streams[0]->codecpar;
    EQ(par->codec_id, AV_CODEC_ID_MJPEGB);
    EQ(par->codec_tag, MKTAG('m', 'j', 'p', 'b'));
    CHECK(par->width == 64 && par->height == 48 && m->n == 5);
    unload(m);

    // WebM cannot hold it, and says so before there is a file.
    int64_t h = remuxer(at(to, "bsf.webm"), PION_FFMPEG_COPY_ALL);
    EQ(say_filters(h, "v", "media100_to_mjpegb"), 0);
    EQ(add(h, from, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_CONTAINER);
    EQ(pion_ffmpeg_remux_close(h), 0);
    no_trace("bsf.webm");
    printf("ok bitstream filters to another codec\n");
}

// One chain runs through all clips.
static void test_bsf_join(void) {
    char a[512], b[512], c[512], to[512];
    int64_t actual = 0;
    // The container of the second says nothing of colours, and its ticks are others.
    make_tiny(at(a, "h264.mp4"), 0, 2, 1, 12800);
    make_tiny(at(b, "tiny.mp4"), 0, 2, 0, 90000);
    int64_t h = remuxer(at(to, "bsf.mp4"), PION_FFMPEG_COPY_ALL);
    EQ(say_filters(h, "v", "h264_metadata=colour_primaries=1:transfer_characteristics=1:matrix_coefficients=1"), 0);
    EQ(add(h, a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(add(h, b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    AVCodecParameters *par = avcodec_parameters_alloc();
    AVFrame *frame = av_frame_alloc();
    CHECK(par != NULL && frame != NULL);
    said_by_container(to, par);
    EQ(said_by_stream(to, frame), 12);
    CHECK(par->color_primaries == 1 && par->color_trc == 1 && par->color_space == 1);
    CHECK(frame->color_primaries == 1 && frame->color_trc == 1 && frame->colorspace == 1);
    avcodec_parameters_free(&par);
    av_frame_free(&frame);
    media_t *m = load(to);
    check_times(m, 0, 100);
    unload(m);

    // `setts` counts on: N goes from 0 to 11, in the ticks of the first clip.
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(say_filters(h, "v", "setts=ts=N*1024"), 0);
    EQ(add(h, a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(add(h, b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    m = load(to);
    EQ(count(m, 0), 12);
    for (int i = 0; i < 12; i++) {
        EQ(m->p[nth(m, 0, i)].pts, i * 80000);
    }
    unload(m);

    // Headers that differ cannot follow each other, whatever a filter would make of them.
    EQ(copy_with(b, at(c, "h264.mkv"), PION_FFMPEG_COPY_ALL, "v", "h264_metadata=colour_primaries=9:transfer_characteristics=16:matrix_coefficients=9"), 0);
    h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(say_filters(h, "v", "h264_metadata=colour_primaries=1:transfer_characteristics=1:matrix_coefficients=1"), 0);
    EQ(add(h, b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(add(h, c, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_JOIN_HEADER);
    EQ(pion_ffmpeg_remux_close(h), 0);
    printf("ok bitstream filters of joined files\n");
}

static void make_mkv(const char *from, const char *to) {
    unlink(to);
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL), actual = 0;
    EQ(add(h, from, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
}

static void test_bsf_refused(void) {
    char v[512], a[512], to[512], t[512];
    make_frames(at(v, "bsf_v.mp4"), NAMES("\0\0mpeg4\0\0g=12\nbf=2\nsc_threshold=1000000000\n\0" AAC), 1000000, 25);
    make_tiny(at(a, "h264.mp4"), 0, 2, 0, 12800);
    at(to, "bsf.mkv");
    // Each of these before the output is created.
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "v", "h264_mp4toannexb"), PION_FFMPEG_E_BSF_STREAM, "h264_mp4toannexb", "does not take mpeg4");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "", "aac_adtstoasc"), PION_FFMPEG_E_BSF_STREAM, "aac_adtstoasc", "does not take mpeg4");
    SAYS(copy_with(a, to, PION_FFMPEG_COPY_ALL, "a", "null"), PION_FFMPEG_E_BSF_STREAM, "'a'", "'null'");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "v:1", "null"), PION_FFMPEG_E_BSF_STREAM, "'v:1'", "'null'");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "2", "null"), PION_FFMPEG_E_BSF_STREAM, "'2'", "'null'");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_VIDEO, "a", "null"), PION_FFMPEG_E_BSF_STREAM, "'a'", "'null'");
    SAYS(copy_with(a, to, PION_FFMPEG_COPY_ALL, "v", "filter_units=pass_types=1:remove_types=6"), PION_FFMPEG_E_BSF_STREAM, "filter_units", "options");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "v", "setts=pts=)"), PION_FFMPEG_E_BSF_STREAM, "setts", "options");
    // And these on the way.
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "v", "setts=pts=PTS:dts='if(gt(N,20),DTS-30000,DTS)'"), PION_FFMPEG_E_BSF_FAILED, "setts", "back");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "a", "setts=ts='if(gt(N,20),NOPTS,TS)'"), PION_FFMPEG_E_BSF_FAILED, "setts", "without its times");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "v", "setts=pts=NOPTS"), PION_FFMPEG_E_BSF_FAILED, "setts", "the time it is shown at");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "v", "setts=pts=PTS-90000"), PION_FFMPEG_E_BSF_FAILED, "setts", "shown before");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "a", "setts=ts='if(gt(N,20),9e18,TS)'"), PION_FFMPEG_E_BSF_FAILED, "setts", "impossible");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "a", "setts=pts='if(gt(N,20),9e17,PTS)'"), PION_FFMPEG_E_BSF_FAILED, "setts", "impossible");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "a", "setts=duration=-5"), PION_FFMPEG_E_BSF_FAILED, "setts", "impossible");
    SAYS(copy_with(a, to, PION_FFMPEG_COPY_ALL, "v", "filter_units=remove_types=0-31"), PION_FFMPEG_E_BSF_FAILED, "filter_units", "nothing");
    SAYS(copy_with(v, to, PION_FFMPEG_COPY_ALL, "a", "noise=drop=1"), PION_FFMPEG_E_BSF_FAILED, "noise", "nothing");
    no_trace("bsf.mkv");

    // What is there already stays.
    EQ(copy_with(v, to, PION_FFMPEG_COPY_ALL, "a", "null"), 0);
    int64_t before = 0, after = 0, actual = 0;
    uint8_t *old = slurp(to, &before);
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
    EQ(say_filters(h, "a", "noise=drop=1"), 0);
    EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), PION_FFMPEG_E_BSF_FAILED);
    EQ(pion_ffmpeg_remux_close(h), 0);
    uint8_t *now = slurp(to, &after);
    CHECK(before == after && memcmp(old, now, (size_t)before) == 0);
    free(old);
    free(now);

    // Dropping some is what was asked for: every other packet of the sound.
    EQ(copy_with(v, to, PION_FFMPEG_COPY_ALL, "a", "noise=amount=0:drop='mod(n,2)'"), 0);
    media_t *all = load(v), *m = load(to);
    EQ(count(m, 0), count(all, 0));
    EQ(count(m, 1), (count(all, 1) + 1) / 2);
    unload(all);
    unload(m);

    // Damaged packets: an error that names the filter, or the packets as they were, never fewer.
    int64_t len = 0;
    uint8_t *data = slurp(a, &len);
    int failed = 0, whole = 0;
    for (int64_t i = 48; i < len; i += 7) {
        if (!takes(ASAN, (int)(i / 7), 11)) {
            continue;
        }
        uint8_t keep = data[i];
        data[i] ^= 0x55;
        unlink(at(t, "damaged.mkv"));
        h = remuxer(t, PION_FFMPEG_COPY_ALL);
        EQ(say_filters(h, "v", "h264_metadata=aud=insert,filter_units=remove_types=6"), 0);
        int32_t rc = pion_ffmpeg_remux_add(h, NULL, 0, data, len, 0, PION_FFMPEG_UNKNOWN, 0, &actual);
        rc = rc == 0 ? run(h) : rc;
        EQ(pion_ffmpeg_remux_close(h), 0);
        if (rc == 0) {
            whole++;
        } else {
            no_trace("damaged.mkv");
            failed += rc == PION_FFMPEG_E_BSF_FAILED || rc == PION_FFMPEG_E_BSF_STREAM;
        }
        data[i] = keep;
    }
    CHECK(!has_all(ASAN) || (failed > 0 && whole > 0));
    // One packet whose length says more than there is.
    int64_t hurt = 0;
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, a, NULL, NULL) >= 0);
    for (int i = 0; i < 5; i++) {
        CHECK(av_read_frame(in, pkt) >= 0);
        hurt = pkt->pos;
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&in);
    CHECK(hurt > 0 && hurt + 4 < len);
    uint32_t right = AV_RB32(data + hurt);
    AV_WB32(data + hurt, 0x00FFFFFF);
    unlink(at(t, "damaged.mkv"));
    h = remuxer(t, PION_FFMPEG_COPY_ALL);
    EQ(say_filters(h, "v", "null,h264_metadata=aud=insert,null"), 0);
    EQ(pion_ffmpeg_remux_add(h, NULL, 0, data, len, 0, PION_FFMPEG_UNKNOWN, 0, &actual), 0);
    SAYS(run(h), PION_FFMPEG_E_BSF_FAILED, "h264_metadata", "failed on a packet");
    EQ(pion_ffmpeg_remux_close(h), 0);
    no_trace("damaged.mkv");
    AV_WB32(data + hurt, right);
    // Cut off in the middle: what goes wrong without filters goes wrong with them, and nothing less comes out.
    int fewer = 0, cut = 0;
    for (int k = 0; k < 2; k++) {
        const char *whole_file = k == 0 ? v : a;
        make_mkv(whole_file, at(to, "bsf.mkv"));
        uint8_t *part = slurp(to, &len);
        for (int64_t n = len - 1, i = k; n > len / 3; n -= len / 23, i++) {
            if (!takes(ASAN, (int)i, 5)) {
                continue;
            }
            int32_t rc[2];
            int packets[2] = {0, 0};
            for (int with = 0; with < 2; with++) {
                unlink(at(t, "damaged.mkv"));
                h = remuxer(t, PION_FFMPEG_COPY_ALL);
                if (with) {
                    EQ(say_filters(h, "v", k == 0 ? "dump_extra,setts=ts=TS" : "h264_metadata=aud=insert"), 0);
                }
                rc[with] = pion_ffmpeg_remux_add(h, NULL, 0, part, n, 0, PION_FFMPEG_UNKNOWN, 0, &actual);
                rc[with] = rc[with] == 0 ? run(h) : rc[with];
                EQ(pion_ffmpeg_remux_close(h), 0);
                if (rc[with] == 0) {
                    media_t *left = load(t);
                    packets[with] = left->n;
                    unload(left);
                } else {
                    no_trace("damaged.mkv");
                }
            }
            CHECK(rc[1] == rc[0] || (rc[0] == 0 && rc[1] == PION_FFMPEG_E_BSF_FAILED));
            CHECK(rc[1] != 0 || packets[1] == packets[0]);
            fewer += rc[1] != 0;
            cut++;
        }
        free(part);
    }
#if !defined(_WIN32)
    // A full disk, as near as a test gets to one: while packets are written, and as the filters give their last ones.
    struct rlimit old_limit, small;
    CHECK(getrlimit(RLIMIT_FSIZE, &old_limit) == 0);
    small = old_limit;
    small.rlim_cur = 4096;
    signal(SIGXFSZ, SIG_IGN);
    h = remuxer(at(to, "bsf.mkv"), PION_FFMPEG_COPY_ALL);
    EQ(say_filters(h, "v", "dump_extra,setts=ts=TS"), 0);
    EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    CHECK(setrlimit(RLIMIT_FSIZE, &small) == 0);
    int32_t full = run(h);
    CHECK(setrlimit(RLIMIT_FSIZE, &old_limit) == 0);
    EQ(full, AVERROR(EFBIG));
    EQ(pion_ffmpeg_remux_close(h), 0);
    EQ(copy_with(v, to, PION_FFMPEG_COPY_ALL, "v", "dump_extra,setts=ts=TS"), 0); // and again, with room
#endif
    free(data);
    unlink(v);
    unlink(a);
    unlink(to);
    unlink(at(t, "damaged.mkv"));
    printf("ok bitstream filters refused (%d of %d damaged files, %d of %d cut off)\n", failed, failed + whole, fewer, cut);
}

#endif // !WITH_TSAN

// Closed on another thread while the filters run.
typedef struct bsf_race {
    int64_t h;
    int32_t rc;
} bsf_race_t;

static void *close_bsf(void *arg) {
    bsf_race_t *r = arg;
    r->rc = pion_ffmpeg_remux_close(r->h);
    return NULL;
}

#if !WITH_TSAN || defined(PION_FFMPEG_TESTING)
// `n` packets of sound (16 bits, one channel, 48 kHz) of `size` bytes each; `empty`, counted from 1, has none.
static void make_pcm(const char *to, int n, int size, int empty) {
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    st->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    st->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    st->codecpar->sample_rate = 48000;
    st->codecpar->bits_per_coded_sample = 16;
    st->codecpar->block_align = 2;
    av_channel_layout_default(&st->codecpar->ch_layout, 1);
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i < n; i++) {
        CHECK(av_new_packet(pkt, i + 1 == empty ? 0 : size) >= 0);
        memset(pkt->data, 0, (size_t)pkt->size);
        pkt->flags = AV_PKT_FLAG_KEY;
        pkt->duration = av_rescale_q(size / 2, (AVRational){1, 48000}, st->time_base);
        pkt->pts = pkt->dts = i * pkt->duration;
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}
#endif

#if !WITH_TSAN
// A packet without a byte goes past the filters, to which it would be the end.
static void test_bsf_empty(void) {
    char from[512], to[512];
    make_pcm(at(from, "pcm.nut"), 6, 960, 3);
    media_t *m = load(from);
    int n = m->n, empty = 0;
    for (int i = 0; i < n; i++) {
        empty += m->p[i].size == 0;
    }
    unload(m);
    CHECK(n == 6 && empty == 1);
    EQ(copy_with(from, at(to, "bsf.nut"), PION_FFMPEG_COPY_ALL, "a", "null,noise=amount=0"), 0);
    m = load(to);
    EQ(m->n, n);
    unload(m);
    unlink(to);
    // It would stay where it was while the others move, or come before one that waits.
    SAYS(copy_with(from, to, PION_FFMPEG_COPY_ALL, "a", "null,setts=ts=TS+100"), PION_FFMPEG_E_BSF_FAILED, "setts", "without data");
    no_trace("bsf.nut");
    unlink(from);
    printf("ok bitstream filters and an empty packet\n");
}
#endif // !WITH_TSAN

#if defined(PION_FFMPEG_TESTING)
void pion_ffmpeg_test_bsf_hold(uint64_t at);
uint64_t pion_ffmpeg_test_bsf_out(void);
enum { SPLIT_AT = 1000 };

static void *close_within(void *arg) {
    while (pion_ffmpeg_test_bsf_out() < SPLIT_AT) {
        av_usleep(100);
    }
    return close_bsf(arg);
}

// One packet that becomes 3000. The close comes at the 1000th, which waits for it: not one more comes after that.
static void test_bsf_split(void) {
    char from[512], to[512];
    int64_t actual = 0, info[3];
    make_pcm(at(from, "pcm.mkv"), 1, 6000, 0);
    at(to, "race.mkv");
    for (int k = 0; k < 2; k++) {
        unlink(to);
        int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
        EQ(say_filters(h, "a", "pcm_rechunk=nb_out_samples=1"), 0);
        EQ(add(h, from, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(pion_ffmpeg_remux_start(h), 0);
        pion_ffmpeg_test_bsf_hold(k == 0 ? 0 : SPLIT_AT);
        bsf_race_t r = {h, 1};
        pthread_t t;
        if (k == 1) {
            EQ(pthread_create(&t, NULL, close_within, &r), 0);
        }
        int32_t rc = 1;
        while (rc == 1) {
            rc = pion_ffmpeg_remux_step(h, 1, info);
        }
        if (k == 1) {
            EQ(rc, PION_FFMPEG_E_BAD_HANDLE);
            EQ(pthread_join(t, NULL), 0);
            EQ(r.rc, 0);
            no_trace("race.mkv");
        } else {
            EQ(rc, 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
        }
        EQ((int64_t)pion_ffmpeg_test_bsf_out(), k == 0 ? 3000 : SPLIT_AT);
    }
    pion_ffmpeg_test_bsf_hold(0);
    unlink(from);
    printf("ok bitstream filters closed within a packet\n");
}
#else
static void test_bsf_split(void) { printf("skipped: bitstream filters closed within a packet, needs PION_FFMPEG_TESTING\n"); }
#endif

static void test_bsf_race(void) {
    char v[512], to[512];
    at(v, "v.mp4");
    for (int i = 0; i < 24; i++) {
        if (!has_try(i)) {
            continue;
        }
        int64_t actual = 0, info[3];
        unlink(at(to, "race.mkv"));
        int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
        EQ(say_filters(h, "", "dump_extra,noise=amount=9,setts=ts=TS"), 0);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(pion_ffmpeg_remux_start(h), 0);
        for (int k = 0; k < i * 3; k++) {
            EQ(pion_ffmpeg_remux_step(h, 0, info), 1);
        }
        bsf_race_t r = {h, 1};
        pthread_t t;
        EQ(pthread_create(&t, NULL, close_bsf, &r), 0);
        int32_t rc = 1;
        while (rc == 1) {
            rc = pion_ffmpeg_remux_step(h, 1, info);
        }
        EQ(pthread_join(t, NULL), 0);
        EQ(r.rc, 0);
        CHECK(rc == 0 || rc == PION_FFMPEG_E_BAD_HANDLE);
        if (rc != 0) {
            no_trace("race.mkv");
        }
    }
    printf("ok bitstream filters closed at work\n");
}

static void test_bsf(void) {
    static const test_t all[] = {
#if !WITH_TSAN
        {test_bsf_listed, "bsf listed", ONE_THREAD},
        {test_bsf_words, "bsf words", ONE_THREAD},
        {test_bsf_copy, "bsf copy", ONE_THREAD},
        {test_bsf_labels, "bsf labels", ONE_THREAD},
        {test_bsf_cues, "bsf cues", ONE_THREAD},
        {test_bsf_codec, "bsf codec", ONE_THREAD},
        {test_bsf_join, "bsf join", ONE_THREAD},
        {test_bsf_refused, "bsf refused", ONE_THREAD},
        {test_bsf_empty, "bsf empty", ONE_THREAD},
#endif
        {test_bsf_split, "bsf split", 0},
        {test_bsf_race, "bsf race", 0},
    };
    run_tests(all, (int)(sizeof(all) / sizeof(all[0])), NULL);
    static const char *const made[] = {"bsf.mkv", "bsf.mp4", "bsf.ts", "bsf.h264", "bsf.mov", "h264.mp4", "h264.mkv", "tiny.mp4",
                                       "media100.mov", "damaged.mkv", "race.mkv"};
    char path[512];
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++) {
        unlink(at(path, made[i]));
    }
}
