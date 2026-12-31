// Tests of `pion_ffmpeg_sets.h`: a part of `pion_ffmpeg_test.c`, included there once behind the tests of the bitstream filters,
// whose tiny HEVC they use.

#if defined(PION_FFMPEG_TESTING)
int pion_ffmpeg_test_turn(const char *format, void *st, int *turn, void *pkt);
int pion_ffmpeg_test_endless(uint8_t *header, int *size);
int pion_ffmpeg_test_stay(const char *format, void *st);
int pion_ffmpeg_test_taken(const char *format, void *st);

#if !WITH_TSAN
// Films in MPEG-TS, 25 pictures a second, and what becomes of them in a new file.
typedef struct recording {
    const char *a, *b;   // `b` may come behind `a`: the times go on, and its headers come with its first picture
    const uint8_t *more; // each keyframe gets these `n` bytes behind its delimiter
    int n;
    int twice; // in a second track as well
    int marks; // of an MP4, whose tag is the one that Apple's players take
} recording_t;

static void go_on(const char *to, recording_t r) {
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc(), *same = av_packet_alloc();
    CHECK(pkt != NULL && same != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    for (int i = 0; i < 1 + (r.b != NULL); i++) {
        AVFormatContext *in = NULL;
        CHECK(avformat_open_input(&in, i == 0 ? r.a : r.b, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
        for (int k = 0; i == 0 && k < 1 + r.twice; k++) {
            AVStream *st = avformat_new_stream(out, NULL);
            CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
            st->codecpar->codec_tag = r.marks != 0 ? MKTAG('h', 'v', 'c', '1') : 0;
            st->disposition = r.marks;
        }
        CHECK(i > 0 || (avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0));
        while (av_read_frame(in, pkt) >= 0) {
            pkt->pts += i * SHOWN * 3600;
            pkt->dts += i * SHOWN * 3600;
            if (r.n > 0 && (pkt->flags & AV_PKT_FLAG_KEY) != 0) {
                const int end = pkt->data[2] == 1 ? 6 : 7; // of the delimiter: FFmpeg 5.1 leaves the first 0 to the packet before
                CHECK(pkt->size > end && pkt->data[end - 3] == 35 << 1 && av_grow_packet(pkt, r.n) >= 0);
                memmove(pkt->data + end + r.n, pkt->data + end, (size_t)(pkt->size - end - r.n));
                memcpy(pkt->data + end, r.more, (size_t)r.n);
            }
            for (int k = 0; k < 1 + r.twice; k++) {
                CHECK(av_packet_ref(same, pkt) >= 0);
                same->stream_index = k;
                CHECK(av_interleaved_write_frame(out, same) >= 0);
            }
            av_packet_unref(pkt);
        }
        avformat_close_input(&in);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
    av_packet_free(&same);
}

static int same_header(const AVStream *a, const AVStream *b) {
    const AVCodecParameters *x = a->codecpar, *y = b->codecpar;
    const int n = x->extradata_size;
    return n > 0 && y->extradata_size == n && memcmp(x->extradata, y->extradata, (size_t)n) == 0;
}

// How many headers a film has besides its first one: FFmpeg gives each with the first packet that goes by it.
static int more_headers(const char *path) {
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, path, NULL, NULL) >= 0);
    int n = 0;
    for (; av_read_frame(in, pkt) >= 0; av_packet_unref(pkt)) {
        n += av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, NULL) != NULL;
    }
    avformat_close_input(&in);
    av_packet_free(&pkt);
    return n;
}

// From its middle on something is cut off at the edges of a recording, which only the headers say that come there: whoever does
// not find them in the copy shows pictures of another size.
static const int UNCUT[4] = {0, 0, 0, 0}, INSIDE[4] = {6, 10, 4, 8};

// The two halves of such a recording, and what the first one shows.
static void make_halves(char whole[512], char cut[512], seen_t *all) {
    char tiny[512];
    make_tiny(at(tiny, "tiny.mp4"), 1, GROUPS, 0, 12800);
    cut_edges(tiny, at(whole, "whole.ts"), 1, UNCUT);
    cut_edges(tiny, at(cut, "cut.ts"), 1, INSIDE);
    CHECK(unlink(tiny) == 0);
    look_at(whole, 0, 1, all);
    EQ(all->n, SHOWN);
}

// The film at `path` shows such a recording from its picture `first` on, with these edges from the middle on.
static void shows_halves(const char *path, const seen_t *all, int first, const int behind[4]) {
    seen_t s;
    look_at(path, 0, 1, &s);
    EQ(s.n, 2 * SHOWN - first);
    for (int k = 0; k < s.n; k++) {
        is_part(&s, k, all, (first + k) % SHOWN, first + k < SHOWN ? UNCUT : behind);
    }
    unsee(&s);
}

// The tag is the one that Apple's players take.
static void test_sets_stay(void) {
    enum { COPIED, TRANSCODER, FRAGMENTS, FILTER, FILTER_FRAGMENTS, TAKEN_OUT, SECOND_HALF, WAYS };
    const int since8 = avformat_version() >= AV_VERSION_INT(62, 0, 100);
    char whole[512], cut[512], film[512], beside[512], to[512];
    seen_t all;
    make_halves(whole, cut, &all);
    go_on(at(film, "film.ts"), (recording_t){.a = whole, .b = cut});
    media_t *was = load(film), *is;
    EQ(was->n, 2 * SHOWN);
    for (int i = 0; i < 2 * WAYS; i++) {
        const int way = i / 2, first = way == SECOND_HALF ? SHOWN : 0;
        const int filter = way == FILTER || way == FILTER_FRAGMENTS || way == TAKEN_OUT; // it says them anew beside the packets
        if (way == TAKEN_OUT && !since8) { // which has no place for them: whoever takes them out loses them
            continue;
        }
        at(to, i % 2 == 0 ? "copy.mp4" : "copy.mov");
        if (way == TRANSCODER) {
            EQ(tc_one(film, 0, 0, (tc_out_t){.path = to, .video = "copy"}), 0);
        } else {
            int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL), actual = 0;
            EQ(way == FRAGMENTS || way == FILTER_FRAGMENTS
                   ? pion_ffmpeg_remux_options(h, NAMES("movflags=+frag_keyframe+empty_moov\n") - 1) : 0, 0);
            EQ(filter ? say_filters(h, "v", way == TAKEN_OUT ? "extract_extradata=remove=1" : "extract_extradata") : 0, 0);
            EQ(add(h, film, first * INT64_C(40000), PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
        }
        shows_halves(to, &all, first, INSIDE);
        EQ(more_headers(to), since8 && (way == COPIED || way == TRANSCODER || way == FILTER || way == TAKEN_OUT)); // each has a description of its own
        is = load(to);
        EQ(is->n, 2 * SHOWN - first);
        for (int k = 0; k < is->n; k++) {
            const pkt_t *from = &was->p[first + k], *now = &is->p[k];
            CHECK(from->key == (k % 3 == 0) && now->key == from->key);
            EQ(now->pts - is->p[0].pts, from->pts - was->p[first].pts);
            EQ(now->dts - is->p[0].dts, from->dts - was->p[first].dts);
        }
        CHECK(is->f->streams[0]->codecpar->codec_tag == MKTAG('h', 'v', 'c', '1'));
        unload(is);
        CHECK(unlink(to) == 0);
    }
    unsee(&all);
    unload(was);

    // Each track has them, also one behind H.264, to which FFmpeg gives its lengths.
    go_on(film, (recording_t){.a = whole, .b = cut, .twice = 1});
    make_tiny(at(to, "tiny.mp4"), 0, 2 * GROUPS, 0, 12800);
    int64_t h = pion_ffmpeg_transcode_open(1), info[4], actual = 0;
    EQ(tc_output(h, &(tc_out_t){.path = at(beside, "beside.ts"), .video = "copy", .maps = {"0:v", "1:v:0"}}), 0);
    EQ(tc_input(h, to, 0, 0), 0);
    EQ(tc_input(h, film, 0, 0), 0);
    EQ(tc_start(h, ""), 0);
    EQ(tc_steps(h, info), 0);
    EQ(pion_ffmpeg_transcode_close(h), 0);
    CHECK(unlink(to) == 0);
    was = NULL;
    for (int i = 0; i < 2 * 2; i++) {
        const char *from = i < 2 ? film : beside;
        at(to, "copy.mp4");
        EQ(i % 2 == 0 ? copy(from, to, 0, PION_FFMPEG_UNKNOWN, &actual)
                      : tc_one(from, 0, 0, (tc_out_t){.path = to, .video = "copy", .maps = {"0:v:0", "0:v:1"}}), 0);
        is = load(to);
        was = was == NULL ? is : was;
        EQ(is->n, 2 * 2 * SHOWN);
        for (int track = i / 2; track < 2; track++) {
            for (int k = 0; k < 2 * SHOWN; k++) {
                CHECK(is->p[nth(is, track, k)].sum == was->p[nth(was, 0, k)].sum);
            }
            CHECK(same_header(is->f->streams[track], was->f->streams[0]));
        }
        CHECK(unlink(to) == 0);
        if (is != was) {
            unload(is);
        }
    }
    unload(was);
    CHECK(unlink(whole) == 0 && unlink(cut) == 0 && unlink(film) == 0 && unlink(beside) == 0);
    printf("ok headers of HEVC on the way\n");
}

static void put_packet(AVPacket *pkt, const void *bytes, int n) {
    CHECK(n == 0 || av_new_packet(pkt, n) >= 0); // without data where there is none
    if (n > 0) {
        memcpy(pkt->data, bytes, (size_t)n);
    }
}

// Lengths in the place of start codes. Those are of either length, with zeros or a 1 before them, with nothing between two of them,
// and none at all. One at the very end is none for FFmpeg, but one with a single byte behind it is.
static void test_sets_lengths(void) {
    static const struct {
        const char *from, *to;
        int n, m;
    } ALL[] = {
#define TURNS(from, to) {from, to, sizeof(from) - 1, sizeof(to) - 1}
        TURNS("\0\0\0\1\x26\1\xAA", "\0\0\0\3\x26\1\xAA"),
        TURNS("\0\0\1\x40\1\0\0\0\1\x42\1\0\0\1\x26\1\7\0\0\3\1", "\0\0\0\2\x40\1\0\0\0\2\x42\1\0\0\0\7\x26\1\7\0\0\3\1"),
        TURNS("\0\0\1\x26\1\7\0\0\0\0\0\1\x26\2\0\0\0", "\0\0\0\3\x26\1\7\0\0\0\2\x26\2"),
        TURNS("\7\1\0\0\1\0\0\1\x26\1\0\0\1", "\0\0\0\5\x26\1\0\0\1"),
        TURNS("\0\0\1\x26\1\1\0\0\1\x26\2", "\0\0\0\3\x26\1\1\0\0\0\2\x26\2"),
        TURNS("\x26\1\0\1\0\1\1", ""),
        TURNS("\0\0\1\x26\1\0\0\1\2", "\0\0\0\2\x26\1\0\0\0\1\2"),
        TURNS("\0\0\1", ""),
        TURNS("", ""),
    };
#undef TURNS
    AVFormatContext *out = avformat_alloc_context();
    AVStream *st = out == NULL ? NULL : avformat_new_stream(out, NULL);
    AVPacket *pkt = av_packet_alloc();
    CHECK(st != NULL && pkt != NULL);
    st->codecpar->codec_id = AV_CODEC_ID_HEVC;
    for (size_t i = 0; i < sizeof(ALL) / sizeof(ALL[0]); i++) {
        int turn = 3;
        put_packet(pkt, ALL[i].from, ALL[i].n);
        EQ(pion_ffmpeg_test_turn("mp4", st, &turn, pkt), 0);
        EQ(turn, 3);
        EQ(pkt->size, ALL[i].m);
        CHECK(pkt->size == 0 || memcmp(pkt->data, ALL[i].to, (size_t)pkt->size) == 0);
        av_packet_unref(pkt);
    }
    // The other way round, with 1 to 4 bytes for a length. A unit with nothing in it is none, and the last one, which says that it is
    // longer, ends with the packet.
    static const char *const UNITS[] = {"", "\x40\1", "", "", "\x26\1\xAA", "\x26\2\7"};
    enum { N = sizeof(UNITS) / sizeof(UNITS[0]) };
    for (int bytes = 1; bytes <= 4; bytes++) {
        uint8_t from[64] = {0}, to[64];
        int turn = 3 + bytes, n = 0, m = 0;
        for (int i = 0; i < N; i++) {
            const int there = (int)strlen(UNITS[i]);
            n += bytes;
            from[n - 1] = (uint8_t)(there + (i == N - 1));
            memcpy(from + n, UNITS[i], (size_t)there);
            n += there;
            if (there > 0) {
                AV_WB32(to + m, 1);
                memcpy(to + m + 4, UNITS[i], (size_t)there);
                m += 4 + there;
            }
        }
        put_packet(pkt, from, n);
        EQ(pion_ffmpeg_test_turn("mp4", st, &turn, pkt), 0);
        CHECK(turn == 3 + bytes && pkt->size == m && memcmp(pkt->data, to, (size_t)m) == 0);
        av_packet_unref(pkt);
    }
    avformat_free_context(out);
    av_packet_free(&pkt);
    printf("ok lengths for start codes\n");
}

// A sequence parameter set of HEVC (ITU-T H.265, 7.3.2.2.1) up to its reference picture sets, without the head of the unit. Its
// number is 1, which no picture asks for.
typedef struct sps {
    bits_t b;
    int from, to; // cut off at one of these bits, it has a set of which FFmpeg reads 2^32 - 1 pictures behind the end
} sps_t;

enum { LAYERS = 1, FULL_CHROMA = 2, EDGES = 4, ORDER = 8, LISTS = 16, OWN_LISTS = 32, PCM_BLOCKS = 64, CHANGES = 128, BRIEF = 256 };

static void put_ues(bits_t *b, int n, uint32_t v) {
    for (int i = 0; i < n; i++) {
        put_ue(b, v + (uint32_t)i % 3);
    }
}

// Where the first 1 of the number `v` ends, which was put last: cut off before, it reads as 2^32 - 1.
static int first_one(const bits_t *b, uint32_t v) { return b->bits - av_log2(v + 1); }

// What comes before its blocks.
static void put_sizes(bits_t *b, int with) {
    const int layers = with & LAYERS ? with & EDGES ? 1 : 4 : 0; // besides the first
    put_bits(b, 4 + 3 + 1, (uint32_t)layers << 1 | 1);
    put_bits(b, 32, 0x01600000);
    put_bits(b, 32, 0x00900003); // this 3 has one zero before it, and stays
    put_bits(b, 32, 30);
    if (layers > 0) { // the first with a profile, the second with a level, the third with both, the fourth with neither
        put_bits(b, 16, layers == 1 ? 0xBFFF : 0x9CFF); // what is said of those that are not there is nothing
        for (int i = 0; i < (layers == 1 ? 11 : 11 + 1 + 12); i++) {
            put_bits(b, 8, 0x5A);
        }
    }
    put_ue(b, 1);
    put_ue(b, (with & FULL_CHROMA ? 3 : 1) + (with & EDGES ? 256 : 0)); // FFmpeg keeps 8 bits of it
    put_bits(b, with & FULL_CHROMA ? 1 : 0, 0);
    put_ues(b, 2, 64);
    put_bits(b, 1, (with & EDGES) != 0);
    put_ues(b, with & EDGES ? 4 : 0, 1);
    put_ues(b, 3, 0);
    put_bits(b, 1, (with & ORDER) != 0);
    put_ues(b, with & ORDER ? 3 * (layers + 1) : 3, 2);
}

// The same where another layer than the first leaves it to the video parameter set (F.7.3.2.2.1), or names a place there.
static void put_place(bits_t *b, int with) {
    put_bits(b, 4 + 3, 7);
    put_ue(b, 1);
    put_bits(b, 1, (with & EDGES) != 0);
    put_bits(b, with & EDGES ? 8 : 0, 0x5A);
    put_ue(b, 0);
}

// All that comes before its reference picture sets.
static void put_front(bits_t *b, int with) {
    if (with & BRIEF) {
        put_place(b, with);
    } else {
        put_sizes(b, with);
    }
    put_ues(b, 6, 0);
    put_bits(b, 1, (with & LISTS) != 0);
    const int others = with & BRIEF && with & ORDER; // the lists of layer 0x15
    if (with & LISTS && with & BRIEF) {
        put_bits(b, others ? 1 + 6 : 1, others ? 0x55 : 0);
    }
    if (with & LISTS && !others) {
        put_bits(b, 1, (with & OWN_LISTS) != 0);
        for (int i = 0; with & OWN_LISTS && i < 6 + 6 + 6 + 2; i++) { // 4x4, 8x8, 16x16, 32x32: every other is an earlier one
            put_bits(b, 1, (uint32_t)i % 2);
            put_ues(b, i % 2 == 0 ? 1 : i < 6 ? 16 : i < 12 ? 64 : 1 + 64, 0);
        }
    }
    put_bits(b, 2, 3);
    put_bits(b, 1, (with & PCM_BLOCKS) != 0);
    if (with & PCM_BLOCKS) {
        put_bits(b, 4 + 4, 0x77);
        put_ues(b, 2, 1);
        put_bits(b, 1, 1);
    }
}

// With as many reference picture sets as it says, up to 5.
static void make_sps(sps_t *s, int with, uint32_t sets) {
    bits_t *b = &s->b;
    memset(s, 0, sizeof(*s));
    put_front(b, with);
    put_ue(b, sets);
    s->from = first_one(b, sets);
    for (int i = 0, pictures = 0; i < 5; i++) {
        const int changes = with & CHANGES && i > 0 && i != 3;
        put_bits(b, i > 0, (uint32_t)changes);
        if (changes) { // the pictures of the one before, and one more: used, kept or left out
            s->to = b->bits;
            put_bits(b, 1, (uint32_t)i % 2);
            put_ue(b, (uint32_t)i + 2);
            const int before = pictures;
            pictures = 0;
            for (int k = 0; k <= before; k++) {
                put_bits(b, (i + k) % 3 == 0 ? 1 : 2, (i + k) % 3 != 2);
                pictures += (i + k) % 3 != 2;
            }
        } else {
            put_ue(b, (uint32_t)i % 4);
            put_ue(b, 2);
            s->to = first_one(b, 2);
            pictures = i % 4 + 2;
            for (int k = 0; k < pictures; k++) {
                put_ue(b, (uint32_t)k);
                put_bits(b, 1, 1);
            }
        }
    }
    put_bits(b, 8, 1);
}

// `ones` times a 1 at bit `at`, and then `n` numbers as long as FFmpeg reads any, 63 bits. Where they end.
static int put_long(uint8_t *to, int at, int ones, int n) {
    for (; ones > 0; ones--, at++) {
        to[at / 8] |= (uint8_t)(128 >> at % 8);
    }
    for (; n > 0; n--, at += 63) {
        to[(at + 31) / 8] |= (uint8_t)(128 >> (at + 31) % 8);
    }
    return at;
}

// The first `n` bytes of a parameter set as a unit with a start code: how many bytes that takes. `bare`: without the 3 of
// `00 00 03`, as damage may have it. FFmpeg reads that as well.
static int put_unit(uint8_t *to, int kind, int layer, const uint8_t *from, int n, int bare) {
    const uint8_t head[] = {0, 0, 0, 1, (uint8_t)(kind << 1 | layer >> 5), (uint8_t)(layer << 3 | 1)};
    int size = sizeof(head), zeros = 0;
    memcpy(to, head, sizeof(head));
    for (int i = 0; i < n; i++) {
        if (!bare && zeros == 2 && from[i] <= 3) {
            to[size++] = 3;
            zeros = 0;
        }
        to[size++] = from[i];
        zeros = from[i] == 0 ? zeros + 1 : 0;
    }
    return size;
}

enum { VPS = 32, SPS = 33, PPS = 34 };

// A sequence parameter set in a header with others, cut off behind each byte from `n` on. If that is at bit `from` or behind it and
// before `to`, FFmpeg would not come back from it: of the first layer it is found, of a further one taken out of the header. Every
// other header ends with a start code that has nothing behind it, and is a part of the last unit.
static void cut_sps(const uint8_t *sps, int bytes, int from, int to, int n, int layer, int bare, int with) {
    static const uint8_t OTHERS[] = {0, 0, 0, 1, VPS << 1, 1, 0x0c, 0, 0, 0, 1, PPS << 1, 1, 0xc1}, CODE[] = {0, 0, 1};
    static uint8_t header[16 << 10], want[sizeof(header)];
    enum { ALL = sizeof(OTHERS) };
    for (; n <= bytes; n++) {
        const int at = n % 2 == 0 ? ALL / 2 : ALL, more = (n / 2 + with + 1) % 2 * 3; // between the others, or behind them
        memcpy(header, OTHERS, (size_t)at);
        int size = at + put_unit(header + at, SPS, layer, sps, n, bare);
        memcpy(header + size, OTHERS + at, (size_t)(ALL - at));
        size += ALL - at;
        memcpy(header + size, CODE, (size_t)more);
        size += more;
        const int endless = 8 * n >= from && 8 * n < to, out = endless && layer > 0;
        int left = size, stays = size;
        if (out) {
            stays = at == ALL ? ALL : ALL + more;
            memset(want, 0, (size_t)size); // as behind every header
            memcpy(want, OTHERS, ALL);
            memcpy(want + ALL, CODE, (size_t)(stays - ALL));
        } else {
            memcpy(want, header, (size_t)size);
        }
        const int is = pion_ffmpeg_test_endless(header, &left);
        if (is != (endless && layer == 0) || left != stays || memcmp(header, want, (size_t)size) != 0) {
            fprintf(stderr, "with %d, layer %d, %d of %d bytes, bits %d to %d, %d more: %d, %d of %d bytes left\n", with, layer, n, bytes,
                    from, to, more, is, left, size);
            exit(1);
        }
    }
}

// A header of the units that `what` names, each behind the number of zeros before its start code: `v` and `p` are good ones of
// other kinds, `x` is the bad sequence parameter set `sps` in the first layer and `b` in another one, and `s` a start code alone.
static int put_header(uint8_t *to, const char *what, const uint8_t *sps, int n) {
    static const uint8_t good[] = {0xc1};
    int size = 0;
    for (; *what != 0; what++) {
        uint8_t unit[256] = {0, 0, 0, 1};
        const int other = *what == 'v' ? VPS : *what == 'p' ? PPS : 0;
        if (*what >= '0' && *what <= '9') {
            memset(to + size, 0, (size_t)(*what - '0'));
            size += *what - '0';
        } else { // which begins with a zero of its own
            const int m = other ? put_unit(unit, other, 0, good, 1, 0) : *what == 's' ? 4 : put_unit(unit, SPS, *what == 'b', sps, n, 0);
            memcpy(to + size, unit + 1, (size_t)(m - 1));
            size += m - 1;
        }
    }
    return size;
}

// Of a sequence parameter set that is cut short FFmpeg reads on behind the end. Where a set of pictures would begin there, it
// counts them for minutes or hours.
static void test_sets_endless(void) {
    sps_t s;
    for (int with = 0; with < 2 * BRIEF; with++) { // every kind of them
        if (!takes(ASAN, with, 5)) {
            continue;
        }
        make_sps(&s, with, 5);
        if (with & BRIEF && avformat_version() < AV_VERSION_INT(61, 7, 100)) { // which reads it as one of the first layer
            s.from = 1;
            s.to = INT_MAX;
        }
        for (int further = with & BRIEF ? 1 : 0; further < 2; further++) {
            cut_sps(s.b.at, s.b.bits / 8, s.from, s.to, 0, further << with % 6, 0, with);
        }
    }
    make_sps(&s, 0, 5);
    cut_sps(s.b.at, s.b.bits / 8, s.from, s.to, 0, 0, 1, 0);

    // There may be 64 sets. One that says 65 is wrong, which FFmpeg sees as soon as all of that number is there.
    for (int more = 0; more < 2; more++) {
        make_sps(&s, CHANGES, 64 + (uint32_t)more);
        cut_sps(s.b.at, s.b.bits / 8, s.from, more ? s.from + 5 : INT_MAX, 0, 0, 0, CHANGES);
    }
    // It ends amid the second number of pictures, of which only zeros are missing. FFmpeg counts 2^20 of them at once.
    for (uint32_t more = 0; more < 2; more++) {
        uint8_t header[256];
        memset(&s, 0, sizeof(s));
        put_front(&s.b, 0);
        put_ue(&s.b, 1);
        put_ue(&s.b, (1 << 19) + 1 + more);
        put_ue(&s.b, (1 << 19) - 1);
        int size = put_unit(header, SPS, 0, s.b.at, s.b.bits / 8 - 1, 0);
        EQ(pion_ffmpeg_test_endless(header, &size), (int)more);
    }
    make_sps(&s, 0, 5);

    // Several in one header. FFmpeg up to 8.1 takes all zeros before a start code but one for a part of the set before: they stay
    // with that. Start codes alone go with the set behind them.
    static const char *const MANY[][2] = {
        {"1v1b1b1p", "1v1p"}, {"1v3b0p2b1p", "1v3p2p"}, {"0v0p0b3b", "0v0p"},     {"2b1v1p", "0v1p"},
        {"1v1p4b", "1v1p3"},  {"1b2b", ""},             {"1v2s1b0p", "1v2p"},     {"1v1p0s0s1b", "1v1p"},
        {"1v0s1p", "1v0s1p"}, {"1v1p1b1s", "1v1p"},     {"1v1p1b0s0s", "1v1p1s0s"}, {"1v1p2b1s2", "1v1p2s2"},
        {"1v2p3", "1v2p3"},   {"1v1b1p1x", NULL}, // which FFmpeg would read
    };
    for (size_t i = 0; i < sizeof(MANY) / sizeof(MANY[0]); i++) {
        uint8_t header[1024], want[sizeof(header)] = {0};
        const int size = put_header(header, MANY[i][0], s.b.at, s.from / 8 + 1);
        int left = size;
        EQ(pion_ffmpeg_test_endless(header, &left), MANY[i][1] == NULL);
        if (MANY[i][1] != NULL) {
            EQ(left, put_header(want, MANY[i][1], NULL, 0));
            CHECK(memcmp(header, want, (size_t)size) == 0);
        }
    }

    // One that is as long as it can be, with lists, and with 7 layers besides the first, their profiles and levels. That is one layer
    // too many, but only in another layer than the first does this number say that it is brief.
    static uint8_t sps[10 << 10];
    sps[0] = 7 << 1 | 1;
    AV_WB16(sps + 1 + 12, 0xFFFC);
    int at = (1 + 12 + 2 + 7 * 12) * 8;
    at = put_long(sps, at + 30, 1, 0) + 30;         // its number, of 61 bits
    at = put_long(sps, at + 31 + 29, 1, 0) + 2 + 1; // the chroma, a 4 behind 31 zeros: FFmpeg reads 3, behind which comes one bit
    at = put_long(sps, at, 0, 2);                   // the size
    at = put_long(sps, at, 1, 4 + 3);                        // the edges, bits of a sample, the number of a picture
    at = put_long(sps, at, 1, 8 * 3 + 6);                    // how many pictures wait, blocks
    for (int i = 0; i < 6 + 6 + 6 + 2; i++) {
        at = put_long(sps, at, i == 0 ? 3 : 1, i < 6 ? 16 : i < 12 ? 64 : 1 + 64);
    }
    at = put_long(sps, at + 2, 1, 0);         // blocks of PCM
    at = put_long(sps, at + 4 + 4, 0, 2) + 1; // which have no filter
    const int from = at + 6;
    at = put_long(sps, at + 5, 6 + 2, 0); // 62 sets, none of which has a picture
    for (int i = 1; i < 62; i++) {
        at = put_long(sps, at + 1, 2, 0);
    }
    CHECK(from > 8 * 8192);
    cut_sps(sps, at / 8 + 2, from, at, from / 8 - 1, 0, 0, -1);
    printf("ok HEVC headers that end too early\n");
}

// A copy of an HEVC film, the first picture on it: by `Remuxer`, or by `Transcoder`.
static int32_t copy_by(int transcoder, const char *from, const char *to) {
    int64_t actual = 0;
    return transcoder ? tc_one(from, 0, 0, (tc_out_t){.path = to, .video = "copy"}) : copy(from, to, 0, PION_FFMPEG_UNKNOWN, &actual);
}

// All pictures of the film at `path` are those of `all`.
static void shows_all(const char *path, const seen_t *all) {
    static const int none[4] = {0, 0, 0, 0};
    seen_t s;
    look_at(path, 0, 1, &s);
    EQ(s.n, all->n);
    for (int k = 0; k < s.n; k++) {
        is_part(&s, k, all, k, none);
    }
    unsee(&s);
}

// A tiny film with start codes, and what it shows.
static void make_whole(const char *to, seen_t *all) {
    static const int none[4] = {0, 0, 0, 0};
    char tiny[512];
    make_tiny(at(tiny, "tiny.mp4"), 1, GROUPS, 0, 12800);
    cut_edges(tiny, to, 1, none);
    CHECK(unlink(tiny) == 0);
    look_at(to, 0, 1, all);
    EQ(all->n, SHOWN);
}

// Those that have the parameter sets of HEVC in their headers. FLV has them since FFmpeg 6.1.
static const char *const WITH_HVCC[] = {"copy.mp4", "copy.mov", "copy.mkv", "copy.flv"};

static const AVOutputFormat *takes_hevc(const char *name) {
    const AVOutputFormat *of = av_guess_format(NULL, name, NULL);
    CHECK(of != NULL);
    return avformat_query_codec(of, AV_CODEC_ID_HEVC, FF_COMPLIANCE_NORMAL) == 0 ? NULL : of;
}

// A film whose first sequence parameter set is damaged and whose next one is good. A container that has them in its header
// refuses it at once. In MPEG-TS it stays what it was.
static void test_sets_damaged(void) {
    char whole[512], film[512], to[512];
    seen_t all;
    make_whole(at(whole, "whole.ts"), &all);
    // It says that it has more than the 64 sets that there may be, or it ends amid their number, for which FFmpeg would not come back.
    for (int short_ = 0; short_ < 2; short_++) {
        sps_t bad;
        uint8_t unit[256];
        make_sps(&bad, short_ ? EDGES : 0, short_ ? 5 : 65);
        int n = put_unit(unit, SPS, 0, bad.b.at, short_ ? bad.from / 8 + 1 : bad.b.bits / 8, 0);
        go_on(at(film, "film.ts"), (recording_t){.a = whole, .more = unit, .n = n});
        for (int i = 0; i < 2 * 4; i++) {
            const AVOutputFormat *of = takes_hevc(WITH_HVCC[i / 2]);
            if (of != NULL) {
                SAYS(copy_by(i % 2, film, at(to, WITH_HVCC[i / 2])), AVERROR_INVALIDDATA, of->name, "damaged");
                no_trace(WITH_HVCC[i / 2]);
            }
        }
        for (int i = 0; i < 2; i++) {
            EQ(copy_by(i, film, at(to, "copy.ts")), 0);
            shows_all(to, &all);
            CHECK(unlink(to) == 0);
        }
        CHECK(unlink(film) == 0);
    }
    unsee(&all);

    // Or it ends in nothing but zeros right where that number begins, and the header with a start code. Of its 1 FFmpeg makes a small
    // number, and then there are pictures behind the end again.
    AVFormatContext *in = NULL, *out = avformat_alloc_context();
    CHECK(out != NULL && avformat_open_input(&in, whole, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
    // A container of the same family that takes no HEVC says so itself, and a film without a header is FFmpeg's.
    EQ(pion_ffmpeg_test_stay("3gp", st), 0);
    CHECK(same_header(st, in->streams[0]));
    st->codecpar->extradata_size = 0;
    EQ(pion_ffmpeg_test_stay("mp4", st), 0);
    EQ(pion_ffmpeg_test_taken("mp4", st), 2); // a filter may still bring one, and has it taken out of the packets then
    st->codecpar->extradata_size = 1; // as good as none, but there
    EQ(pion_ffmpeg_test_stay("mp4", st), AVERROR_INVALIDDATA);
    st->codecpar->extradata_size = in->streams[0]->codecpar->extradata_size;
    if (pion_ffmpeg_test_stay("mp4", st) == 3) { // since FFmpeg 8.0. Now it is as MP4 has it: its packets have lengths, also of one byte
        st->codecpar->extradata[21] &= 0xFC;
        EQ(pion_ffmpeg_test_stay("mp4", st), 0);
    }
    sps_t bad;
    int number = 0; // its first bit: from the third of a byte on it is 1 to 63 then
    for (int with = 0; number % 8 < 2; with++) {
        make_sps(&bad, with, 5);
        number = bad.from - 3;
    }
    const int n = number / 8 + 1;
    bad.b.at[n - 1] &= (uint8_t)(0xFF00 >> number % 8);
    memset(bad.b.at + n, 0, 4);
    uint8_t *header = av_mallocz(256 + AV_INPUT_BUFFER_PADDING_SIZE);
    CHECK(header != NULL);
    int size = put_header(header, "1v1p", NULL, 0);
    size += put_unit(header + size, SPS, 0, bad.b.at, n + 4, 0);
    header[size + 2] = 1;
    size += 3;
    EQ(pion_ffmpeg_test_endless(header, &size), 1);
    av_freep(&st->codecpar->extradata);
    st->codecpar->extradata = header;
    st->codecpar->extradata_size = size;
    EQ(pion_ffmpeg_test_stay("mp4", st), AVERROR_INVALIDDATA);
    avformat_free_context(out);
    avformat_close_input(&in);
    CHECK(unlink(whole) == 0);
    printf("ok damaged headers of HEVC\n");
}

// What the second layer of a film is for (F.7.4.3.1.1).
enum { TRANSPARENT = 1 << 12, LARGER = 1 << 13, OTHER_VIEW = 1 << 14 };

// The sets of such a layer: one that says what it is for (F.7.3.2.1), a sequence parameter set, which may end too early, and one for
// its pictures. How many bytes that takes. `*at`: where the second one is behind its start code, `*n` bytes.
static int put_second(uint8_t *to, uint32_t kind, int short_, int *at, int *n) {
    static const uint8_t pps[] = {0x48, 0x07, 0x18, 0x10};
    bits_t vps = {0};
    put_bits(&vps, 4 + 2 + 6, 3 << 6 | 1); // the first layer is in the stream, and one more
    put_bits(&vps, 3 + 1 + 16, 0x1FFFF);
    put_bits(&vps, 32, 0x01600000);
    put_bits(&vps, 32, 0x00900000);
    put_bits(&vps, 32, 30);
    put_bits(&vps, 1, 1);
    put_ues(&vps, 3, 0);
    put_bits(&vps, 6, 1); // the number of the last layer
    put_ue(&vps, 0);
    put_bits(&vps, 2, 1); // no times, but more to come
    put_bits(&vps, 7 - (vps.bits + 7) % 8, 0x7F);
    put_bits(&vps, 8, 30);
    put_bits(&vps, 1 + 16, kind); // the layers differ in this alone,
    put_bits(&vps, 3 + 1, 1);     // which takes one bit,
    put_bits(&vps, 6 + 1, 3);     // and layer 1 has it
    put_bits(&vps, 8, 0x80);
    sps_t sps;
    make_sps(&sps, 0, 5);
    int size = put_unit(to, VPS, 0, vps.at, vps.bits / 8, 0);
    *at = size + 4;
    size += put_unit(to + size, SPS, 1, sps.b.at, short_ ? sps.from / 8 + 1 : sps.b.bits / 8, 0);
    *n = size - *at;
    return size + put_unit(to + size, PPS, 1, pps, sizeof(pps), 0);
}

// In how many headers of a film these bytes are, its first one and those that come with a packet.
static int headers_with(const char *path, const uint8_t *unit, int size) {
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, path, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
    size_t n = (size_t)in->streams[0]->codecpar->extradata_size;
    const uint8_t *header = in->streams[0]->codecpar->extradata;
    int with = 0, end;
    do {
        int here = 0;
        for (size_t k = 0; header != NULL && k + (size_t)size <= n; k++) {
            here |= memcmp(header + k, unit, (size_t)size) == 0;
        }
        with += here;
        av_packet_unref(pkt);
        end = av_read_frame(in, pkt) < 0;
        header = end ? NULL : av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &n);
    } while (!end);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    return with;
}

// A film that has a second layer in its headers. Of a transparent one FFmpeg reads these up to 7.0 and from 8.0 on: then they are
// in the header of the copy too. Where one ends too early, FFmpeg would not come back from it. It is left out, and the copy is none
// the worse.
static void test_sets_second(void) {
    char whole[512], film[512], to[512];
    seen_t all;
    make_whole(at(whole, "whole.ts"), &all);
    for (int i = 0; i < 2 * 2 * 4; i++) {
        const int short_ = i / 8;
        const char *name = WITH_HVCC[i / 2 % 4];
        if (!takes(short_ ? ASAN : PLAIN, i, 5) || takes_hevc(name) == NULL) {
            continue;
        }
        uint8_t units[512];
        int from, size, n = put_second(units, TRANSPARENT, short_, &from, &size);
        go_on(at(film, "film.ts"), (recording_t){.a = whole, .more = units, .n = n});
        EQ(copy_by(i % 2, film, at(to, name)), 0);
        shows_all(to, &all);
        const unsigned v = avformat_version();
        EQ(headers_with(to, units + from, size), !short_ && (v < AV_VERSION_INT(61, 7, 100) || v >= AV_VERSION_INT(62, 0, 100)));
        CHECK(unlink(to) == 0 && unlink(film) == 0);
    }
#if defined(AV_DISPOSITION_MULTILAYER)
    // Those of any other layer have a box of their own (`lhvC`), if the stream says that there is one. FFmpeg finds them only in a
    // header with start codes, which such a stream has when a filter puts them in.
    for (int i = 0; i < 2 * 2; i++) {
        char layers[512];
        uint8_t units[512];
        int from, size, n = put_second(units, i / 2 ? LARGER : OTHER_VIEW, 0, &from, &size);
        go_on(at(film, "film.ts"), (recording_t){.a = whole, .more = units, .n = n});
        go_on(at(layers, "layers.mp4"), (recording_t){.a = film, .marks = AV_DISPOSITION_MULTILAYER});
        EQ(copy_with(layers, at(to, WITH_HVCC[i % 2]), PION_FFMPEG_COPY_ALL, "v", "hevc_mp4toannexb"), 0);
        shows_all(to, &all);
        media_t *was = load(layers), *is = load(to);
        const AVStream *a = was->f->streams[0], *b = is->f->streams[0]; // whose header has what is in the other box too
        CHECK((a->disposition & b->disposition & AV_DISPOSITION_MULTILAYER) != 0 && same_header(a, b));
        unload(was);
        unload(is);
        CHECK(unlink(to) == 0 && unlink(layers) == 0 && unlink(film) == 0);
    }
    // So has a transparent one in films of Apple's programs with 10 bits. Their header stays as it is, copy after copy. (FFmpeg makes
    // the first film out of start codes, with the sets in both boxes, and it is a copy of it that has them only where they belong.)
    // Matroska has no such box, so there these sets get into the header too.
    for (int i = 0; i < 2 * 3; i++) {
        char layers[512], once[512];
        uint8_t units[512];
        int from, size, n = put_second(units, TRANSPARENT, 0, &from, &size);
        go_on(at(film, "film.ts"), (recording_t){.a = whole, .more = units, .n = n});
        go_on(at(layers, "layers.mp4"), (recording_t){.a = film, .marks = AV_DISPOSITION_MULTILAYER});
        EQ(copy_by(i / 3, layers, at(once, "once.mp4")), 0);
        EQ(copy_by(i / 3, once, at(to, WITH_HVCC[i % 3])), 0);
        shows_all(to, &all);
        media_t *was = load(once), *is = load(to);
        const AVStream *a = was->f->streams[0], *b = is->f->streams[0];
        if (i % 3 < 2) {
            CHECK((a->disposition & b->disposition & AV_DISPOSITION_MULTILAYER) != 0 && same_header(a, b));
        } else {
            EQ(headers_with(to, units + from, size), avformat_version() >= AV_VERSION_INT(62, 0, 100));
        }
        unload(was);
        unload(is);
        CHECK(unlink(to) == 0 && unlink(once) == 0 && unlink(layers) == 0 && unlink(film) == 0);
    }
#endif
    unsee(&all);
    CHECK(unlink(whole) == 0);
    printf("ok HEVC headers of a second layer\n");
}

// How the packets of a film would be turned for an MP4, if its header is another one for that. 0: it stays what it is.
static int opened(AVStream *st) {
    AVCodecParameters *par = st->codecpar, *was = avcodec_parameters_alloc();
    CHECK(was != NULL && avcodec_parameters_copy(was, par) >= 0);
    const int turn = pion_ffmpeg_test_stay("mp4", st);
    EQ(par->extradata_size == was->extradata_size && memcmp(par->extradata, was->extradata, (size_t)was->extradata_size) == 0, turn == 0);
    avcodec_parameters_free(&was);
    return turn;
}

// Gives a stream with start codes a finished header of the same units, each in a list of its own that says that no more will come.
static void finish_header(AVCodecParameters *par) {
    const uint8_t *p = par->extradata, *end = p + par->extradata_size;
    uint8_t *header = av_mallocz(23 + 2 * (size_t)par->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
    CHECK(header != NULL);
    header[0] = 1;
    int n = 23;
    while (end - p > 4) {
        CHECK(AV_RB24(p) <= 1);
        while (*p == 0) { // a start code has two of them or more
            p++;
        }
        const uint8_t *unit = ++p;
        while (p < end && (end - p < 3 || AV_RB24(p) > 1)) {
            p++;
        }
        header[22]++;
        header[n] = 0x80 | unit[0] >> 1;
        AV_WB16(header + n + 1, 1);
        AV_WB16(header + n + 3, p - unit);
        memcpy(header + n + 5, unit, (size_t)(p - unit));
        n += 5 + (int)(p - unit);
    }
    av_free(par->extradata);
    par->extradata = header;
    par->extradata_size = n;
    par->codec_tag = MKTAG('h', 'v', 'c', '1');
}

// Where a unit is in a header.
static uint8_t *unit_in(const AVStream *st, const uint8_t *unit, int size) {
    uint8_t *at = st->codecpar->extradata, *end = at + st->codecpar->extradata_size;
    while (end - at >= size && memcmp(at, unit, (size_t)size) != 0) {
        at++;
    }
    CHECK(end - at >= size);
    return at;
}

// The films of Apple's programs have the sets of their transparent layer in a finished header. From 7.1 on FFmpeg leaves them out of
// such a one, and since 8.0 it keeps them with start codes. So the first copy of a film, which has a finished header, is copied once
// more. Where sets may still come among the pictures (as FFmpeg says of each Matroska and FLV) an MP4 or MOV stays without them.
static void test_sets_opened(void) {
    const unsigned v = avformat_version();
    const int always = v < AV_VERSION_INT(61, 7, 100), since8 = v >= AV_VERSION_INT(62, 0, 100);
    const int since91 = v >= AV_VERSION_INT(63, 16, 100);
    char whole[512], cut[512], film[512], from[512], to[512];
    seen_t all;
    make_halves(whole, cut, &all);
    uint8_t units[512];
    int at_, size;
    const int n = put_second(units, TRANSPARENT, 0, &at_, &size);
    go_on(at(film, "film.ts"), (recording_t){.a = whole, .more = units, .n = n});
    for (int source = 0; source < 4; source++) {
        if (takes_hevc(WITH_HVCC[source]) == NULL) {
            continue;
        }
        int any = 0;
        for (int j = 0; j < 8; j++) {
            any |= takes_hevc(WITH_HVCC[j / 2]) != NULL && takes(PLAIN, source * 8 + j, 7);
        }
        if (!any) {
            continue;
        }
        char name[32];
        snprintf(name, sizeof(name), "first.%s", WITH_HVCC[source] + 5);
        EQ(copy_by(0, film, at(from, name)), 0);
        EQ(headers_with(from, units + at_, size), always || since8);
        media_t *was = load(from);
        for (int j = 0; j < 8; j++) {
            const int target = j / 2;
            if (takes_hevc(WITH_HVCC[target]) == NULL || !takes(PLAIN, source * 8 + j, 7)) {
                continue;
            }
            EQ(copy_by(j % 2, from, at(to, WITH_HVCC[target])), 0);
            shows_all(to, &all);
            EQ(headers_with(to, units + at_, size), always || (since8 && (target == 2 || (target < 2 && source < 2))));
            media_t *is = load(to);
            EQ(is->n, was->n);
            for (int k = 0; k < is->n; k++) {
                CHECK(is->p[k].sum == was->p[k].sum && is->p[k].key == was->p[k].key); // the same packets, with lengths again
            }
            unload(is);
            CHECK(unlink(to) == 0);
        }
        unload(was);
        CHECK(unlink(from) == 0);
    }

    // Such a header by itself: with 1 to 4 bytes for a length, and with a message of which more may come. It stays where start codes
    // make it none the better: with a layer that is not a transparent one, with a unit that ends behind it, with a set that ends too
    // early, over which FFmpeg would never come back, and where more of one kind may come among the pictures.
    for (int i = 0; i < 4 + 4 + 3; i++) {
        AVFormatContext *in = NULL;
        CHECK(avformat_open_input(&in, film, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
        AVCodecParameters *par = in->streams[0]->codecpar;
        finish_header(par);
        const int bytes = i < 4 ? i + 1 : 4;
        par->extradata[21] = (uint8_t)(bytes - 1);
        uint8_t other[512];
        int begin, short_;
        if (i == 4) {
            static const uint8_t MESSAGE[] = {39, 0, 1, 0, 5, 39 << 1, 1, 165, 1, 0x80};
            uint8_t *header = av_mallocz((size_t)par->extradata_size + sizeof(MESSAGE) + AV_INPUT_BUFFER_PADDING_SIZE);
            CHECK(header != NULL);
            memcpy(header, par->extradata, (size_t)par->extradata_size);
            memcpy(header + par->extradata_size, MESSAGE, sizeof(MESSAGE));
            header[22]++;
            av_free(par->extradata);
            par->extradata = header;
            par->extradata_size += (int)sizeof(MESSAGE);
        } else if (i == 5) {
            EQ(put_second(other, LARGER, 0, &begin, &short_), n);
            EQ(begin, at_);
            memcpy(unit_in(in->streams[0], units + 4, at_ - 8), other + 4, (size_t)at_ - 8);
        } else if (i == 6) {
            par->extradata_size--;
        } else if (i == 7) {
            put_second(other, TRANSPARENT, 1, &begin, &short_);
            uint8_t *unit = unit_in(in->streams[0], units + at_, size);
            CHECK(short_ < size && memcmp(unit, other + begin, (size_t)short_ - 1) == 0);
            AV_WB16(unit - 2, short_);
            memmove(unit + short_, unit + size, (size_t)(par->extradata + par->extradata_size - unit - size));
            par->extradata_size -= size - short_;
        } else if (i >= 8) {
            const int sets[3][2] = {{4, at_ - 8}, {at_, size}, {at_ + size + 4, n - at_ - size - 4}};
            unit_in(in->streams[0], units + sets[i - 8][0], sets[i - 8][1])[-5] &= 0x7F;
        }
        EQ(opened(in->streams[0]), since8 && i < 5 ? 3 + bytes : 0);
        avformat_close_input(&in);
    }
    CHECK(unlink(film) == 0);

    // Some of three parts have such a layer, and each part another description: what is done to the packets goes by each of them.
    char with[2][512], rest[512];
    go_on(at(with[0], "with0.ts"), (recording_t){.a = whole, .more = units, .n = n});
    go_on(at(with[1], "with1.ts"), (recording_t){.a = cut, .more = units, .n = n});
    for (int have = 1; since8 && have <= 7; have++) {
        int any = 0;
        for (int way = 0; way < 4; way++) {
            if (!(way == 2 && (have & (since91 ? 1 : 2)) != 0)) {
                any |= takes(PLAIN, (have - 1) * 4 + way, 5);
            }
        }
        if (!any) {
            continue;
        }
        const char *const parts[3] = {have & 1 ? with[0] : whole, have & 2 ? with[1] : cut, have & 4 ? with[0] : whole};
        go_on(at(rest, "rest.ts"), (recording_t){.a = parts[1], .b = parts[2]});
        go_on(at(film, "film.ts"), (recording_t){.a = parts[0], .b = rest});
        seen_t three;
        look_at(film, 0, 1, &three);
        EQ(three.n, 3 * SHOWN);
        EQ(copy_with(film, at(from, "first.mp4"), PION_FFMPEG_COPY_ALL, "v", "extract_extradata"), 0);
        const int from_headers = (have & 1) + (have >> 1 & 1) + (have >> 2);
        EQ(headers_with(from, units + at_, size), from_headers);
        EQ(more_headers(from), 2);
        for (int way = 0; way < 4; way++) {
            // The filter of the third way knows the first header alone, and a part with such a layer has its sets in no other place. Since 9.1
            // it knows them all and puts them among the pictures, where FFmpeg takes them out if the first part has such a layer.
            if ((way == 2 && (have & (since91 ? 1 : 2)) != 0) || !takes(PLAIN, (have - 1) * 4 + way, 5)) {
                continue;
            }
            at(to, WITH_HVCC[way == 2 ? 0 : way]);
            EQ(way == 2 ? copy_with(from, to, PION_FFMPEG_COPY_ALL, "v", "hevc_mp4toannexb") : copy_by(way == 1, from, to), 0);
            shows_all(to, &three);
            EQ(more_headers(to), 2);
            if (way != 2) { // the filter leaves finished headers beside start codes, and those lose the layer
                EQ(headers_with(to, units + at_, size), way == 3 ? 0 : from_headers); // all in an FLV do
            }
            CHECK(unlink(to) == 0);
        }
        unsee(&three);
        CHECK(unlink(rest) == 0 && unlink(film) == 0 && unlink(from) == 0);
    }
    CHECK(unlink(with[0]) == 0 && unlink(with[1]) == 0);
    unsee(&all);
    CHECK(unlink(whole) == 0 && unlink(cut) == 0);
    printf("ok finished HEVC headers of a transparent layer\n");
}

// A header that comes beside a packet: `extract_extradata` puts it there, and may take it out of the packet. FLV goes by it, and so do
// MP4 and MOV from FFmpeg 8.0 on, where one that ends too early keeps FFmpeg busy as well.
static void test_sets_beside(void) {
    static const char *const FORMATS[] = {"mp4", "mov", "flv", "matroska"};
    enum { GOOD, FINISHED, TWO_LAYERS, ENDLESS, NO_PPS, HEADERS };
    const int since8 = avformat_version() >= AV_VERSION_INT(62, 0, 100), since91 = avformat_version() >= AV_VERSION_INT(63, 16, 100);
    char whole[512], cut[512], film[512], to[512];
    seen_t all;
    make_halves(whole, cut, &all);
    sps_t bad;
    uint8_t unit[256], second[512];
    make_sps(&bad, EDGES, 5);
    int from, size;
    const int n = put_unit(unit, SPS, 0, bad.b.at, bad.from / 8 + 1, 0), more = put_second(second, TRANSPARENT, 0, &from, &size);

    struct {
        uint8_t at[1024];
        int n;
    } head[HEADERS + 1] = {0}; // the last one is none
#define PUT(which, bytes, m) (memcpy(head[which].at + head[which].n, bytes, (size_t)(m)), head[which].n += (int)(m))
    EQ(copy_by(0, whole, at(to, "copy.mp4")), 0);
    media_t *was = load(whole), *is = load(to);
    AVStream *st = was->f->streams[0];
    AVCodecParameters *par = st->codecpar, *mp4 = is->f->streams[0]->codecpar;
    CHECK(par->extradata_size < 512 && mp4->extradata_size < 512 && par->extradata[0] == 0 && mp4->extradata[0] == 1);
    PUT(TWO_LAYERS, second, more);
    PUT(ENDLESS, unit, n);
    PUT(FINISHED, mp4->extradata, mp4->extradata_size);
    for (int i = 0; i < HEADERS; i++) {
        PUT(i, par->extradata, i == FINISHED ? 0 : par->extradata_size);
    }
    for (int k = 0; k + 5 < head[NO_PPS].n; k++) {
        head[NO_PPS].n = AV_RB32(head[NO_PPS].at + k) == 1 && head[NO_PPS].at[k + 4] == PPS << 1 ? k : head[NO_PPS].n;
    }
    CHECK(head[NO_PPS].n > 0 && head[NO_PPS].n < head[GOOD].n);
#undef PUT
    unload(is);
    CHECK(unlink(to) == 0);
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    for (int i = 0; i < 4 * HEADERS * 2 * 3 * 2; i++) {
        const int format = i % 4, which = i / 4 % HEADERS, empty = i / 4 / HEADERS % 2;
        const int before = 1 + i / 4 / HEADERS / 2 % 3, other = i / 4 / HEADERS / 2 / 3; // another codec
        const int mov = format < 2, goes = !other && (format == 2 || (mov && since8 && !empty)); // whether FFmpeg goes by it
        if (which == NO_PPS && format == 2) { // FFmpeg since 7.1 misses nothing where the tag does not say that all are there
            continue;
        }
        int after = before, left = which;
        if (goes && (which == ENDLESS || which == NO_PPS)) {
            left = HEADERS;
        } else if (goes && which == FINISHED) { // by which FFmpeg gives the packets no lengths
            after = 3;
        } else if (goes && before != 2) {
            after = mov && which == GOOD ? 3 : 1;
            left = after == 3 ? FINISHED : which;
        }
        // Units that are none, one of the three kinds, and a picture.
        uint8_t bytes[] = {0, 0, 0, 1, 35 << 1, 1, 0x50, 0, 0, 0, 1, 31 << 1, 1, 7, 0, 0, 0, 1, VPS << 1, 1, 7, 0, 0, 0, 1, 19 << 1, 1, 7};
        bytes[2 * 7 + 4] = (uint8_t)((VPS + i % 3) << 1);
        const int m = empty ? 0 : (int)sizeof(bytes);
        put_packet(pkt, bytes, m);
        uint8_t *side = av_packet_new_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, (size_t)head[which].n);
        CHECK(side != NULL);
        memcpy(side, head[which].at, (size_t)head[which].n);
        par->codec_id = other ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
        par->codec_tag = mov ? MKTAG('h', 'v', 'c', '1') : 0;
        int turn = before;
        const int rc = pion_ffmpeg_test_turn(FORMATS[format], st, &turn, pkt);
        size_t there = 0;
        side = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &there);
        for (int k = 0; after == 3 && k < 4; k++) {
            AV_WB32(bytes + 7 * k, 3);
        }
        if (rc != 0 || turn != after || (int)there != head[left].n || memcmp(side, head[left].at, there) != 0 || pkt->size != m ||
            (m > 0 && memcmp(pkt->data, bytes, (size_t)m) != 0)) {
            fprintf(stderr, "header %d beside a packet of %d bytes in %s, codec %d, turn %d: %d, turn %d, %d bytes beside %d\n", which, m,
                    FORMATS[format], par->codec_id, before, rc, turn, (int)there, pkt->size);
            exit(1);
        }
        CHECK(par->extradata_size == head[GOOD].n && memcmp(par->extradata, head[GOOD].at, (size_t)head[GOOD].n) == 0);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    unload(was);

    // From its middle on a film has other edges, there behind a damaged set or with a second layer, or with one up to there. Or it has
    // the same ones all along, and up to there sets that are damaged so much that the filter does not take them for a header.
    enum { WHOLE, DAMAGED, LAYERS, FIRST_LAYERS, LEFT, FILMS };
    char damaged[512], layers[512], first[512], bare[512], rest[512];
    go_on(at(damaged, "damaged.ts"), (recording_t){.a = cut, .more = unit, .n = n});
    go_on(at(layers, "layers.ts"), (recording_t){.a = cut, .more = second, .n = more});
    go_on(at(first, "first.ts"), (recording_t){.a = whole, .more = second, .n = more});
    EQ(copy_with(whole, at(bare, "bare.ts"), PION_FFMPEG_COPY_ALL, "v", "filter_units=remove_types=33-34"), 0);
    head[GOOD].at[head[NO_PPS].n + 4 + 2] ^= 0x10; // now each slice should have one bit more
    go_on(at(rest, "rest.ts"), (recording_t){.a = bare, .more = head[GOOD].at + head[NO_PPS].n, .n = head[GOOD].n - head[NO_PPS].n});
    const char *const halves[FILMS][2] = {{whole, cut}, {whole, damaged}, {whole, layers}, {first, cut}, {rest, whole}};
    for (int half = 0; half < FILMS; half++) {
        int any = 0;
        for (int j = 0; j < 8; j++) {
            const int format = j / 2, taken = j % 2, goes = format == 3 || (format < 2 && since8);
            if (takes_hevc(WITH_HVCC[format]) != NULL && !(taken && !goes) && !(half == LEFT && !(taken && format < 2))) {
                any |= takes(half == DAMAGED ? ASAN : PLAIN, half * 8 + j, 7);
            }
        }
        if (!any) {
            continue;
        }
        go_on(at(film, "film.ts"), (recording_t){.a = halves[half][0], .b = halves[half][1]});
        for (int j = 0; j < 8; j++) {
            const int format = j / 2, taken = j % 2, goes = format == 3 || (format < 2 && since8);
            if (takes_hevc(WITH_HVCC[format]) == NULL || (taken && !goes)) { // which has no place for them
                continue;
            }
            if (half == LEFT && !(taken && format < 2)) { // it shows what the film does, whose first half is lost
                continue;
            }
            if (!takes(half == DAMAGED ? ASAN : PLAIN, half * 8 + j, 7)) {
                continue;
            }
            EQ(copy_with(film, at(to, WITH_HVCC[format]), PION_FFMPEG_COPY_ALL, "v",
                         !taken ? "extract_extradata" : format == 0 ? "extract_extradata=remove=1" : "null,extract_extradata=1"), 0);
            // One that is damaged is left out. Whoever takes it out of the packets goes on with the one before.
            shows_halves(to, &all, 0, half == LEFT || (half == DAMAGED && taken) ? UNCUT : INSIDE);
            EQ(more_headers(to), goes && half != DAMAGED && half != LEFT);
            // Up to 9.0 this filter leaves a finished header beside its start codes. Those of the last film had their lengths from FFmpeg.
            // Since 9.1 it puts the sets among the pictures instead, and there FFmpeg takes them out of a film with a further layer.
            if ((half == WHOLE || (half == FIRST_LAYERS && !since91)) && !taken && format < 2 && since8) {
                char again[512];
                EQ(copy_with(to, at(again, "again.mp4"), PION_FFMPEG_COPY_ALL, "v", "hevc_mp4toannexb"), 0);
                shows_halves(again, &all, 0, INSIDE);
                CHECK(unlink(again) == 0);
            }
            CHECK(unlink(to) == 0);
        }
        CHECK(unlink(film) == 0);
    }
    unsee(&all);
    CHECK(unlink(whole) == 0 && unlink(cut) == 0 && unlink(damaged) == 0 && unlink(layers) == 0 && unlink(first) == 0);
    CHECK(unlink(bare) == 0 && unlink(rest) == 0);
    printf("ok HEVC headers beside the packets\n");
}

// How the picture is turned comes from the input too, and stands before the header in an MP4. It may look like one.
static void test_sets_forged(void) {
    char whole[512], film[512];
    seen_t all;
    make_whole(at(whole, "whole.ts"), &all);
    unsee(&all);
    for (int damaged = 0; damaged < 2; damaged++) {
        sps_t sps;
        uint8_t unit[256];
        make_sps(&sps, 0, 65);
        const int n = damaged ? put_unit(unit, SPS, 0, sps.b.at, sps.b.bits / 8, 0) : 0;
        go_on(at(film, "film.ts"), (recording_t){.a = whole, .more = unit, .n = n});
        AVFormatContext *in = NULL, *out = avformat_alloc_context();
        CHECK(out != NULL && avformat_open_input(&in, film, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
        AVCodecParameters *par[2];
        for (int i = 0; i < 2; i++) {
            AVStream *st = avformat_new_stream(out, NULL);
            CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
            par[i] = st->codecpar;
            par[i]->codec_tag = MKTAG('h', 'v', 'c', '1');
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
            const int32_t matrix[9] = {8 + 8, MKBETAG('h', 'v', 'c', 'C'), 1, 1};
            AVPacketSideData *sd = i == 0 ? NULL : av_packet_side_data_new(&par[i]->coded_side_data, &par[i]->nb_coded_side_data,
                                                                           AV_PKT_DATA_DISPLAYMATRIX, sizeof(matrix), 0);
            CHECK(i == 0 || sd != NULL);
            if (i > 0) {
                memcpy(sd->data, matrix, sizeof(matrix));
            }
#endif
            EQ(pion_ffmpeg_test_stay("mp4", st), damaged ? AVERROR_INVALIDDATA : avformat_version() >= AV_VERSION_INT(62, 0, 100) ? 3 : 1);
        }
        CHECK(par[0]->extradata_size > 0);
        EQ(par[1]->extradata_size, par[0]->extradata_size);
        CHECK(memcmp(par[0]->extradata, par[1]->extradata, (size_t)par[0]->extradata_size) == 0);
        avformat_free_context(out);
        avformat_close_input(&in);
        CHECK(unlink(film) == 0);
    }
    CHECK(unlink(whole) == 0);
    printf("ok HEVC header among boxes\n");
}
#endif
#endif
