// The headers of HEVC (VPS, SPS, PPS) that come among the pictures of a copied stream: a part of pion_ffmpeg.c.
//
// In MP4 and MOV the tag `hvc1`, without which Apple's players take no HEVC, says that all of them are in the header of the
// file. A recording joined of two, or one that changed its settings on the way, brings others all the same, and the pictures
// behind them need those. FFmpeg up to 7.1 leaves them where they are. From 8.0 on it takes every one out of an `hvc1`, also
// one that says something new, and all pictures behind that place were lost.
//
// It does so while it puts lengths in the place of start codes. So that is done here beforehand, for the header of the
// stream, for one that comes beside a packet, and for each packet: what comes the way it lies in the file is written as it comes.

// The next unit with a start code, `*n` bytes without the zeros behind it; NULL = there is none any more. A start code at the very
// end is none for FFmpeg, which takes it for a part of the unit before, and so it is here.
static const uint8_t *sets_unit(const uint8_t **p, const uint8_t *end, int *n) {
    for (const uint8_t *at = start_code(*p, end); end - at > 3; at = *p) {
        at += 3;
        *p = start_code(at, end);
        if (end - *p < 4) {
            *p = end;
        }
        const uint8_t *last = *p;
        while (last > at && last[-1] == 0) {
            last--;
        }
        if (last > at) {
            *n = (int)(last - at);
            return at;
        }
    }
    return NULL;
}

// Where the contents of `hvcC` are in a film with one track, up to `*end`; -1: there is none. Its name says nothing by itself: the
// boxes before it have bytes of the input, as those that say how the picture is turned.
static int64_t sets_at(const mp4_io_t *film, int64_t *end) {
    static const struct {
        uint32_t tag; // 0: whatever it is, since the entry of the pictures has several names
        int skip;     // so many bytes of its own come before the boxes in it
    } WAY[] = {
        {MKBETAG('m', 'o', 'o', 'v'), 0}, {MKBETAG('t', 'r', 'a', 'k'), 0}, {MKBETAG('m', 'd', 'i', 'a'), 0}, {MKBETAG('m', 'i', 'n', 'f'), 0},
        {MKBETAG('s', 't', 'b', 'l'), 0}, {MKBETAG('s', 't', 's', 'd'), 8}, {0, 78}, {MKBETAG('h', 'v', 'c', 'C'), 0},
    };
    int64_t at = 0;
    *end = film->size;
    for (size_t i = 0; i < sizeof(WAY) / sizeof(WAY[0]);) {
        uint32_t tag;
        int64_t body, next;
        if (!mp4_read_box(film, at, *end, &tag, &body, &next)) {
            return -1;
        }
        if (WAY[i].tag == 0 || WAY[i].tag == tag) {
            at = body + WAY[i++].skip;
            *end = next;
        } else {
            at = next;
        }
    }
    return at;
}

// A film with a header and without pictures.
typedef struct sets_film {
    uint8_t *bytes; // `av_free` when done, also after an error
    int size, at;   // the contents of `hvcC` begin at `at`
} sets_film_t;

// The header of an HEVC stream as MP4 has it (`hvcC`), and Matroska and FLV as well: its size, or an error. What makes it FFmpeg
// keeps to itself, but its muxer for MP4 does, here for a film without pictures. That says nothing of a header that it cannot
// read, and leaves the box empty. 0: there is no such film in this container, and why the copy's own muxer tells.
static int sets_film(const AVOutputFormat *of, const AVStream *from, sets_film_t *film) {
    const int own = is_mov(of);
    of = own ? of : av_guess_format("mp4", NULL, NULL);
    AVFormatContext *fmt = NULL;
    AVDictionary *how = NULL;
    int rc = of == NULL ? AVERROR_MUXER_NOT_FOUND : avformat_alloc_output_context2(&fmt, of, NULL, NULL);
    AVStream *st = rc < 0 ? NULL : avformat_new_stream(fmt, NULL);
    rc = rc < 0 ? rc : st == NULL ? AVERROR(ENOMEM) : avcodec_parameters_copy(st->codecpar, from->codecpar);
    if (rc >= 0 && own) {
        st->disposition = from->disposition; // it may say that there are more layers, which have a box of their own (`lhvC`)
    } else if (rc >= 0) {
        st->codecpar->codec_tag = 0; // it has others
    }
    rc = rc < 0 ? rc : av_dict_set(&how, "movflags", "empty_moov", 0); // the header first, without waiting for the end
    rc = rc < 0 ? rc : avio_open_dyn_buf(&fmt->pb);
    if (rc >= 0) {
        rc = avformat_write_header(fmt, &how);
        film->size = avio_close_dyn_buf(fmt->pb, &film->bytes);
        fmt->pb = NULL;
    }
    int64_t end = 0, at = rc < 0 ? -1 : sets_at(&(mp4_io_t){.mem = film->bytes, .size = film->size}, &end);
    film->at = (int)at;
    av_dict_free(&how);
    avformat_free_context(fmt);
    return rc == AVERROR(ENOMEM) ? rc : at < 0 ? 0 : end == at ? AVERROR_INVALIDDATA : (int)(end - at);
}

// As FFmpeg reads a number (`get_ue_golomb_long`), one that is none too.
static uint32_t sets_ue(bsf_bits_t *b) {
    int zeros = 0;
    while (zeros < 31 && bsf_u(b, 1) == 0) {
        zeros++;
    }
    return zeros < 31 ? (1u << zeros) - 1u + bsf_u(b, zeros) : bsf_u(b, 32) - 1u;
}

static void sets_skip(bsf_bits_t *b, uint32_t n) {
    for (; n > 0; n--) {
        sets_ue(b);
    }
}

static int sets_layer(const uint8_t *unit) { return AV_RB16(unit) >> 3 & 63; }

// Whether FFmpeg would not come back from this sequence parameter set, out of which it makes `hvcC` (ITU-T H.265, 7.3.2.2.1 and
// 7.3.7). Of one that is cut short it reads on behind the end, where a reference picture set has 2^32 - 1 pictures either way.
// It counts them, for up to 64 sets, which takes minutes or hours. Whatever else is wrong it says. This is 1 as well for a set of
// more than 2^20 pictures that begins before the end and goes beyond it: FFmpeg may say that it is wrong, or count it at once and
// go on, but damaged it is. `unit` is longer than its head.
static int sets_endless(const uint8_t *unit, int n) {
    bsf_bits_t b = {.at = unit + 2, .end = unit + n};
    const int brief = sets_layer(unit) > 0 && (unit[2] >> 1 & 7) == 7; // it leaves half of this to the video parameter set (F.7.3.2.2.1)
    if (brief && LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(61, 7, 100)) {
        return 1; // FFmpeg up to 7.0 takes it for one of the first layer: it finds no end or no sense in it
    }
    if (brief) {
        bsf_u(&b, 7);
        sets_ue(&b);
        bsf_u(&b, bsf_u(&b, 1) ? 8 : 0);
        sets_ue(&b); // the number of a picture
    } else {
        const uint32_t layers = bsf_hevc_head(&b);
        sets_ue(&b);
        if ((uint8_t)sets_ue(&b) == 3) { // the chroma, of which FFmpeg keeps 8 bits
            bsf_u(&b, 1);
        }
        sets_skip(&b, 2);                                   // how large the picture is
        sets_skip(&b, bsf_u(&b, 1) ? 4 : 0);                // what is cut off
        sets_skip(&b, 3);                                   // how many bits a sample has, and the number of a picture
        sets_skip(&b, bsf_u(&b, 1) ? 3 * (layers + 1) : 3); // how many pictures wait
    }
    sets_skip(&b, 6); // blocks
    const uint32_t lists = bsf_u(&b, 1); // for the quantiser
    if (lists && brief && bsf_u(&b, 1)) { // those of another layer
        bsf_u(&b, 6);
    } else if (lists && bsf_u(&b, 1)) {
        for (int i = 0; i < 20; i++) {
            sets_skip(&b, bsf_u(&b, 1) == 0 ? 1 : i < 6 ? 16 : i < 12 ? 64 : 65);
        }
    }
    bsf_u(&b, 2);
    if (bsf_u(&b, 1)) { // blocks of PCM
        bsf_u(&b, 8);
        sets_skip(&b, 2);
        bsf_u(&b, 1);
    }
    const uint32_t sets = sets_ue(&b);
    uint32_t pictures = 0;
    for (uint32_t i = 0; i < sets && sets <= 64; i++) {
        if (i > 0 && bsf_u(&b, 1)) { // the one before with changes
            bsf_u(&b, 1);
            sets_ue(&b);
            uint32_t k = pictures;
            pictures = bsf_u(&b, 1) || bsf_u(&b, 1);
            for (; k > 0 && !b.short_; k--) {
                pictures += bsf_u(&b, 1) || bsf_u(&b, 1);
            }
            continue;
        }
        uint64_t both = sets_ue(&b);
        both += sets_ue(&b);
        if (b.short_ && both > 1 << 20) {
            return 1;
        }
        pictures = (uint32_t)both;
        for (uint32_t k = 0; k < pictures && !b.short_; k++) {
            sets_ue(&b);
            bsf_u(&b, 1);
        }
    }
    return 0;
}

// Whether the first layer has one of these in a header with start codes. One of a further layer, as of what is transparent, is
// taken out of the header: FFmpeg reads it or not, by its version and the kind of layer, and the first one needs none of them. All
// others it then reads as it did before.
static int sets_any_endless(uint8_t *header, int *size) {
    const uint8_t *const end = header + *size, *p = header, *before = header, *rest = header, *at;
    uint8_t *to = header;
    for (int n = 0; (at = sets_unit(&p, end, &n)) != NULL; before = p) { // where the one before ends
        if (n > 2 && (at[0] >> 1 & 63) == 33 && sets_endless(at, n)) {
            if (sets_layer(at) == 0) {
                return 1;
            }
            memmove(to, rest, (size_t)(before - rest));
            to += before - rest;
            rest = p;
        }
    }
    memmove(to, rest, (size_t)(end - rest));
    to += end - rest;
    if (rest == end && to > header && to[-1] == 0) {
        to--; // of the start code of the last one, which would now be a part of the one before
    }
    memset(to, 0, (size_t)(end - to));
    *size = (int)(to - header);
    return 0;
}

// Makes the header of a stream that is copied a finished one, where that is better. 1: it is, and its packets need lengths
// (`sets_lengths`). 2: a filter has the sets `taken` out of the packets, so FFmpeg may do that too. INVALIDDATA: it makes no `hvcC`
// of this header.
static int sets_finish(const AVOutputFormat *of, AVStream *st, int taken) {
    AVCodecParameters *par = st->codecpar;
    if (par->codec_id != AV_CODEC_ID_HEVC || par->extradata_size <= 0 || unit_prefix(par) > 0 ||
        !(is_mov(of) || av_match_name(of->name, "matroska,flv"))) { // these have `hvcC`
        return 0;
    }
    sets_film_t film = {0}, again = {0};
    int size = sets_any_endless(par->extradata, &par->extradata_size) ? AVERROR_INVALIDDATA : sets_film(of, st, &film), same = 0;
    if (size > 0 && !taken && LIBAVFORMAT_VERSION_MAJOR > 61 && is_mov(of) && par->codec_tag == MKTAG('h', 'v', 'c', '1')) {
        uint8_t *header = av_mallocz((size_t)size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (header == NULL) {
            size = AVERROR(ENOMEM);
        } else {
            memcpy(header, film.bytes + film.at, (size_t)size);
            FFSWAP(uint8_t *, par->extradata, header);
            FFSWAP(int, par->extradata_size, size);
            // FFmpeg reads this one anew too, and then leaves out what the other had of further layers: of a transparent one, without
            // which Apple's players show nothing of the film, and `lhvC`. So a film of which it does not write the very same keeps
            // the one it had: all of its header is written, and no other on the way.
            same = sets_film(of, st, &again) > 0 && again.size == film.size && memcmp(again.bytes, film.bytes, (size_t)film.size) == 0;
            if (!same) {
                FFSWAP(uint8_t *, par->extradata, header);
                FFSWAP(int, par->extradata_size, size);
            }
            av_free(header);
        }
    }
    av_free(film.bytes);
    av_free(again.bytes);
    return size < 0 ? size : taken ? 2 : same;
}

// The same right before the header of the file, which is worth nothing without one.
static int sets_stay(const AVOutputFormat *of, AVStream *st, int taken) {
    const int rc = sets_finish(of, st, taken);
    return rc != AVERROR_INVALIDDATA ? rc : why_says(rc, "the container '%s' needs whole parameter sets of HEVC in its header, and "
                                                         "those of this film are damaged or missing. Encode it anew", of->name);
}

// The filter `extract_extradata` puts new parameter sets beside the packet they came with, and may take them out of it. FLV goes by
// those from there on, and so does MP4 since FFmpeg 8.0, where they get a description of their own. So each of these headers is
// finished as the first one was. One of which FFmpeg makes no `hvcC` is left out, and the one before goes on: for an empty one, as
// FFmpeg would write it, Apple's players refuse the whole file.
static int sets_beside(const AVOutputFormat *of, AVStream *st, int *lengths, AVPacket *pkt) {
    AVCodecParameters *par = st->codecpar;
    size_t all = 0;
    const uint8_t *given = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &all);
    if (all == 0 || par->codec_id != AV_CODEC_ID_HEVC ||
        !(av_match_name(of->name, "flv") || (LIBAVFORMAT_VERSION_MAJOR > 61 && is_mov(of) && pkt->size > 0))) {
        return 0;
    }
    uint8_t *header = av_mallocz(all + AV_INPUT_BUFFER_PADDING_SIZE);
    if (header == NULL) {
        return AVERROR(ENOMEM);
    }
    memcpy(header, given, all);
    int size = (int)all;
    FFSWAP(uint8_t *, par->extradata, header);
    FFSWAP(int, par->extradata_size, size);
    int rc = unit_prefix(par) > 0 ? *lengths : sets_finish(of, st, *lengths == 2); // a finished one says nothing of the packets
    FFSWAP(uint8_t *, par->extradata, header);
    FFSWAP(int, par->extradata_size, size);
    if (rc == AVERROR_INVALIDDATA) {
        rc = *lengths;
        size = 0;
    }
    if (rc >= 0) {
        *lengths = rc;
        rc = av_packet_add_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, header, (size_t)size); // in the place of the other
    }
    if (rc < 0) {
        av_free(header);
    }
    return rc;
}

// Right before a packet is written: puts the length of each unit in the place of its start code, if `*lengths` is 1.
static int sets_lengths(const AVOutputFormat *of, AVStream *st, int *lengths, AVPacket *pkt) {
    const int beside = sets_beside(of, st, lengths, pkt);
    if (beside < 0 || *lengths != 1 || pkt->size <= 0) { // it may have no data at all
        return beside;
    }
    const uint8_t *end = pkt->data + pkt->size, *p = pkt->data, *at;
    int64_t size = 0;
    int n = 0;
    while ((at = sets_unit(&p, end, &n)) != NULL) {
        size += 4 + n;
    }
    if (size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        return AVERROR_INVALIDDATA;
    }
    AVPacket *whole = av_packet_alloc();
    int rc = whole == NULL ? AVERROR(ENOMEM) : av_new_packet(whole, (int)size);
    if (rc >= 0) {
        rc = av_packet_copy_props(whole, pkt);
    }
    if (rc >= 0) {
        uint8_t *to = whole->data;
        for (p = pkt->data; (at = sets_unit(&p, end, &n)) != NULL; to += 4 + n) {
            AV_WB32(to, (uint32_t)n);
            memcpy(to + 4, at, (size_t)n);
        }
        av_packet_unref(pkt);
        av_packet_move_ref(pkt, whole);
    }
    av_packet_free(&whole);
    return rc;
}

#if defined(PION_FFMPEG_TESTING)
int pion_ffmpeg_test_endless(uint8_t *header, int *size) { return sets_any_endless(header, size); }

int pion_ffmpeg_test_stay(const char *format, void *st) { return sets_stay(av_guess_format(format, NULL, NULL), st, 0); }

int pion_ffmpeg_test_lengths(const char *format, void *st, int *lengths, void *pkt) {
    return sets_lengths(av_guess_format(format, NULL, NULL), st, lengths, pkt);
}
#endif
