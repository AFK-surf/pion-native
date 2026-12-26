// Tests of `pion_ffmpeg_captions.h`. A part of `pion_ffmpeg_test.c`, included once, behind that of the bitstream filters,
// whose tiny H.264 and HEVC it writes captions into.
#include <libavutil/intreadwrite.h>

#define CC_PICTURES 60

enum { CC_TOO_LONG = 1, CC_UNUSED = 2 }; // a message that says there is more than there is, or that nothing counts

static AVRational cc_frame = {1, 25}; // how long a picture is shown

// What each picture says, in the order they are shown: a pair for each field, and more bytes as they are.
typedef struct cc_film {
    uint8_t pair[2][CC_PICTURES][2]; // without parity; 0, 0 = nothing
    uint8_t raw[CC_PICTURES][12];    // in place of both
    int raw_len[CC_PICTURES];
    int bad[CC_PICTURES];
    int more[CC_PICTURES]; // the unit comes so many times more
    int at[2];
    int straight;           // the pictures are shown in the order they are stored
    int early;              // so many pictures have times before 0
    int only;               // so many pictures and no more, 0 = all
    const char *movflags;
} cc_film_t;

static uint8_t cc_odd(int b) { return (uint8_t)(av_popcount((unsigned)b & 127) % 2 ? b & 127 : (b & 127) | 128); }

static void cc_two(cc_film_t *f, int field, int hi, int lo) {
    CHECK(f->at[field] < CC_PICTURES);
    f->pair[field][f->at[field]][0] = (uint8_t)hi;
    f->pair[field][f->at[field]++][1] = (uint8_t)lo;
}

// A code of channel 1 to 4, twice as broadcasters do.
static void cc_code(cc_film_t *f, int channel, int hi, int lo) {
    for (int i = 0; i < 2; i++) {
        cc_two(f, (channel - 1) / 2, hi | (channel % 2 == 0 ? 8 : 0), lo);
    }
}

static void cc_text(cc_film_t *f, int field, const char *s) {
    for (; *s != 0; s += s[1] == 0 ? 1 : 2) {
        cc_two(f, field, s[0], s[1]);
    }
}

// Loads `text` out of sight (4 codes) and shows it (2): it is on from the first of the two.
static void cc_pop(cc_film_t *f, int channel, const char *text) {
    cc_code(f, channel, 0x14, 0x20);
    cc_code(f, channel, 0x14, 0x70);
    cc_text(f, (channel - 1) / 2, text);
    cc_code(f, channel, 0x14, 0x2F);
}

// The bytes of a picture's pairs.
static int cc_bytes(const cc_film_t *f, int k, uint8_t *to) {
    if (f->raw_len[k] > 0) {
        memcpy(to, f->raw[k], (size_t)f->raw_len[k]);
        return f->raw_len[k];
    }
    for (int i = 0; i < 2; i++) {
        to[3 * i] = (uint8_t)(0xFC | i);
        to[3 * i + 1] = cc_odd(f->pair[i][k][0]);
        to[3 * i + 2] = cc_odd(f->pair[i][k][1]);
    }
    return 6;
}

// The unit of H.264 or HEVC that carries `n` bytes of pairs, behind two messages that have nothing to do with captions.
static int cc_unit(uint8_t *to, int hevc, const uint8_t *pairs, int n, int bad) {
    static const uint8_t mark[] = {0xB5, 0, 0x31, 'G', 'A', '9', '4', 3};
    static const uint8_t others[] = {200, 3, 0, 0, 1, 4, 9, 0xB5, 0, 0x31, 'D', 'T', 'G', '1', 0x41, 0xF8};
    uint8_t raw[64];
    int len = 0;
    raw[len++] = hevc ? 39 << 1 : 6;
    if (hevc) {
        raw[len++] = 1;
    }
    memcpy(raw + len, others, sizeof(others));
    len += (int)sizeof(others);
    raw[len++] = 4;
    raw[len++] = (uint8_t)(sizeof(mark) + 2 + (size_t)n + 1);
    memcpy(raw + len, mark, sizeof(mark));
    len += (int)sizeof(mark);
    raw[len++] = (uint8_t)((bad == CC_UNUSED ? 0x80 : 0xC0) | (bad == CC_TOO_LONG ? 31 : n / 3));
    raw[len++] = 0xFF;
    memcpy(raw + len, pairs, (size_t)n);
    len += n;
    raw[len++] = 0xFF;
    raw[len++] = 0x80;
    int out = 0;
    memcpy(to, "\0\0\0\1", 4);
    out = 4;
    for (int i = 0, zeros = 0; i < len; i++) {
        if (zeros == 2 && raw[i] <= 3) {
            to[out++] = 3;
            zeros = 0;
        }
        to[out++] = raw[i];
        zeros = raw[i] == 0 ? zeros + 1 : 0;
    }
    return out;
}

// The tiny film over and over. The third picture of each three is shown before the second. `track`: a track of captions
// beside it, empty, or what `f` says, and then the pictures say nothing.
static void cc_make(const char *to, int hevc, const cc_film_t *f, int track) {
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
    par->video_delay = 1;
    par->extradata = av_mallocz((size_t)u.at[head] + AV_INPUT_BUFFER_PADDING_SIZE);
    CHECK(par->extradata != NULL);
    memcpy(par->extradata, u.bytes, (size_t)u.at[head]);
    par->extradata_size = u.at[head];
    st->time_base = (AVRational){1, 90000};
    if (track) {
        AVStream *more = avformat_new_stream(out, NULL);
        CHECK(more != NULL);
        more->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
        more->codecpar->codec_id = AV_CODEC_ID_EIA_608;
        more->codecpar->codec_tag = MKTAG('c', '6', '0', '8');
        more->time_base = (AVRational){1, 90000};
    }
    AVDictionary *how = NULL;
    av_dict_set(&how, "movflags", f->movflags, 0);
    out->avoid_negative_ts = f->early > 0 ? 0 : out->avoid_negative_ts;
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &how) >= 0);
    av_dict_free(&how);
    int pictures = f->only > 0 ? f->only : CC_PICTURES;
    for (int n = 0; n < pictures;) {
        for (int k = head, from = head; k < u.n && n < pictures; k++) {
            int kind = unit_kind(&u, k, hevc);
            if (hevc ? kind >= 32 : kind > 5) {
                from = k + 1; // its own message is of no use here
                continue;
            }
            int shown = f->straight || n % 3 == 0 ? n : n % 3 == 1 ? n + 1 : n - 1;
            uint8_t unit[96], pairs[16];
            int len = track == 2 ? 0 : cc_unit(unit, hevc, pairs, cc_bytes(f, shown, pairs), f->bad[shown]);
            int all = len * (1 + f->more[shown]);
            int own = n == 0 ? u.at[head] : 0; // raw streams have no other place for the headers
            CHECK(av_new_packet(pkt, own + all + u.at[k + 1] - u.at[from]) >= 0);
            memcpy(pkt->data, u.bytes, (size_t)own);
            for (int i = 0; i < all; i++) {
                pkt->data[own + i] = unit[i % len];
            }
            memcpy(pkt->data + own + all, u.bytes + u.at[from], (size_t)(pkt->size - own - all));
            pkt->flags = n % 3 == 0 ? AV_PKT_FLAG_KEY : 0;
            pkt->pts = av_rescale_q(shown + 1 - f->early, cc_frame, st->time_base);
            pkt->dts = av_rescale_q(n - f->early, cc_frame, st->time_base);
            pkt->duration = av_rescale_q(1, cc_frame, st->time_base);
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
            if (track) {
                uint8_t said[16] = "\xFC\x80\x80\xFD\x80\x80";
                int size = track == 2 ? cc_bytes(f, n, said) : 6;
                CHECK(av_new_packet(pkt, size) >= 0);
                memcpy(pkt->data, said, (size_t)size);
                pkt->stream_index = 1;
                pkt->flags = AV_PKT_FLAG_KEY;
                pkt->pts = pkt->dts = av_rescale_q(n + 1, cc_frame, out->streams[1]->time_base);
                pkt->duration = av_rescale_q(1, cc_frame, out->streams[1]->time_base);
                CHECK(av_interleaved_write_frame(out, pkt) >= 0);
            }
            from = k + 1;
            n++;
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

typedef struct cc_said {
    int start, end; // pictures; 0 = whatever FFmpeg makes of the end of the file
    const char *text;
} cc_said_t;

static int64_t cc_about[2]; // of the last film read: the channel, and whether it is damaged

static int64_t cc_read(const char *path, int stream, int channel, uint8_t **data) {
    return pion_ffmpeg_captions(path, (int64_t)strlen(path), NULL, 0, stream, channel, cc_about, data);
}

// Whether the captions of a channel are these, up to one without a text.
static void cc_want(const char *path, int stream, int channel, const cc_said_t *want) {
    uint8_t *data = NULL;
    int64_t n = cc_read(path, stream, channel, &data), m = 0;
    while (want[m].text != NULL) {
        m++;
    }
    if (n != m) {
        printf("%s, channel %d: %d captions, not %d\n", path, channel, (int)n, (int)m);
    }
    EQ(n, m);
    CHECK(channel > 0 ? cc_about[0] == channel : cc_about[0] >= 1 && cc_about[0] <= 4);
    const char *text = (const char *)data + n * 16;
    const AVRational us = {1, 1000000};
    int64_t near = cc_frame.num == 1 ? 1000 : 2; // Matroska counts in ms
    for (int64_t i = 0; i < n; i++) {
        int64_t start = AV_RN64(data + 16 * i), end = AV_RN64(data + 16 * i + 8);
        if (strcmp(text, want[i].text) != 0 || llabs(start - av_rescale_q(want[i].start, cc_frame, us)) > near ||
            (want[i].end != 0 && llabs(end - av_rescale_q(want[i].end, cc_frame, us)) > near) || end <= start) {
            printf("%s, channel %d: %lld to %lld \"%s\", not %d to %d \"%s\"\n", path, channel, (long long)start, (long long)end, text,
                   want[i].start, want[i].end, want[i].text);
            CHECK(0);
        }
        text += strlen(text) + 1;
        text += strlen(text) + 1;
    }
    pion_ffmpeg_free(data);
}

static void cc_none(const char *path, int stream, int channel, int want) {
    uint8_t *data = NULL;
    EQ(cc_read(path, stream, channel, &data), want);
    CHECK(data == NULL && cc_about[0] == 0 && cc_about[1] == 0);
}

static int64_t cc_load(const char *path, uint8_t *bytes, size_t room) {
    FILE *in = fopen(path, "rb");
    CHECK(in != NULL);
    int64_t len = (int64_t)fread(bytes, 1, room, in);
    fclose(in);
    unlink(path);
    CHECK(len > 0 && (size_t)len < room);
    return len;
}

static void cc_store(const char *path, const uint8_t *bytes, int64_t len, int times) {
    FILE *to = fopen(path, "wb");
    CHECK(to != NULL);
    for (int i = 0; i < times; i++) {
        CHECK(fwrite(bytes, 1, (size_t)len, to) == (size_t)len);
    }
    CHECK(fclose(to) == 0);
}

// The same from every container, though the pictures are not stored in the order they are shown.
static void test_captions_ways(void) {
    static const char *const files[] = {"cc.mp4", "cc.mkv", "cc.ts"};
    cc_film_t f = {.at = {2, 0}};
    cc_pop(&f, 1, "Hello you"); // 2 to 12: loaded; on from 11
    cc_pop(&f, 1, "Bye");       // on from 19
    cc_code(&f, 1, 0x14, 0x2C); // off at 21
    cc_code(&f, 1, 0x14, 0x25); // 23: rolls up, two lines
    cc_code(&f, 1, 0x14, 0x2D);
    cc_code(&f, 1, 0x14, 0x70);
    cc_text(&f, 0, "One ");     // 29
    cc_code(&f, 1, 0x14, 0x2D); // 31
    cc_text(&f, 0, "Two ");     // 33
    cc_code(&f, 1, 0x14, 0x2C); // off at 35
    static const cc_said_t want[] = {{11, 19, "Hello you"}, {19, 21, "Bye"}, {25, 31, "One "}, {31, 35, "One \nTwo "}, {0, 0, NULL}};
    for (int i = 0; i < 6; i++) {
        char path[512];
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        cc_make(at(path, files[i / 2]), i % 2, &f, 0);
        cc_want(path, -1, 0, want);
        CHECK(cc_about[0] == 1 && cc_about[1] == 0);
        cc_want(path, 0, 1, want);
        for (int channel = 2; channel <= 4; channel++) {
            cc_none(path, -1, channel, PION_FFMPEG_E_NO_CAPTIONS);
        }
        unlink(path);
    }
}

// All that a field can carry at once: only what the channel says comes out.
static void test_captions_mixed(void) {
    char path[512];
    cc_film_t f = {.at = {0, 0}};
    cc_pop(&f, 2, "second");    // CC2 on from 7
    cc_pop(&f, 1, "first");     // CC1 on from 16
    cc_code(&f, 2, 0x14, 0x2C); // 18
    cc_code(&f, 1, 0x14, 0x2A); // 20: a text service, no captions
    cc_text(&f, 0, "teletype");
    cc_code(&f, 1, 0x14, 0x2D);
    cc_text(&f, 0, "more");
    cc_code(&f, 1, 0x14, 0x2C); // 30: takes the caption off all the same
    cc_code(&f, 2, 0x14, 0x2C); // 32
    cc_code(&f, 1, 0x14, 0x29); // 34: captions again, right on the screen
    cc_code(&f, 1, 0x14, 0x2C); // 36: the same code as at 30, but not its repetition
    cc_code(&f, 1, 0x14, 0x70);
    cc_text(&f, 0, "last");
    cc_code(&f, 1, 0x14, 0x2C); // 42
    cc_two(&f, 1, 0x01, 0x03); // the name of the programme
    cc_text(&f, 1, "News at te");
    cc_pop(&f, 3, "third"); // breaks it off; on from 13
    cc_two(&f, 1, 0x02, 0x03);
    cc_text(&f, 1, "n ");
    cc_two(&f, 1, 0x0F, 0x55);
    cc_pop(&f, 4, "fourth");    // on from 25
    cc_code(&f, 3, 0x14, 0x2C); // 27, in field 2
    cc_code(&f, 4, 0x15, 0x2C); // 29
    static const cc_said_t want[5][3] = {{{7, 18, "second"}},
                                         {{16, 30, "first"}, {36, 42, "last"}},
                                         {{7, 18, "second"}},
                                         {{13, 27, "third"}},
                                         {{25, 29, "fourth"}}};
    cc_make(at(path, "mixed.mp4"), 0, &f, 0);
    for (int channel = 0; channel <= 4; channel++) {
        cc_want(path, -1, channel, want[channel]);
    }
    // A pair whose parity is wrong is left out.
    f = (cc_film_t){0};
    cc_pop(&f, 1, "abcdef");
    cc_code(&f, 1, 0x14, 0x2C);
    memcpy(f.raw[5], "\xFC\x1C\xAC", 3); // else a code of CC2, which the rest would belong to
    f.raw_len[5] = 3;
    static const cc_said_t gap[] = {{7, 9, "abef"}, {0, 0, NULL}};
    cc_make(path, 0, &f, 0);
    cc_want(path, -1, 1, gap);
    EQ(cc_about[1], 1);
    // Where it is that of the first byte alone, the second still counts.
    f.raw[5][1] = 0x63;
    f.raw[5][2] = 0x64;
    static const cc_said_t half[] = {{7, 9, "ab\xE2\x96\x88" "def"}, {0, 0, NULL}};
    cc_make(path, 0, &f, 0);
    cc_want(path, -1, 1, half);
    EQ(cc_about[1], 1);
    // Data about the programme in the middle of a caption is no part of it.
    f = (cc_film_t){0};
    cc_code(&f, 3, 0x14, 0x20);
    cc_code(&f, 3, 0x14, 0x70);
    cc_text(&f, 1, "ab");
    cc_two(&f, 1, 0x01, 0x03);
    cc_text(&f, 1, "News");
    cc_two(&f, 1, 0x0F, 0x55);
    cc_code(&f, 3, 0x14, 0x20);
    cc_text(&f, 1, "cd");
    cc_code(&f, 3, 0x14, 0x2F); // 12
    cc_code(&f, 3, 0x14, 0x2C); // 14
    static const cc_said_t whole[] = {{12, 14, "abcd"}, {0, 0, NULL}};
    cc_make(path, 0, &f, 0);
    cc_want(path, -1, 3, whole);
    // The same code twice is one, but not where something of another channel was between the two.
    f = (cc_film_t){0};
    cc_pop(&f, 1, "first");
    cc_pop(&f, 1, "second");
    cc_code(&f, 2, 0x14, 0x2C);
    cc_code(&f, 1, 0x14, 0x2F); // 20: turns to the other screen, which is empty by now
    cc_code(&f, 1, 0x14, 0x2C);
    static const cc_said_t back[] = {{7, 16, "first"}, {16, 20, "second"}, {0, 0, NULL}};
    cc_make(path, 0, &f, 0);
    cc_want(path, -1, 1, back);
    unlink(path);
}

// What is on when the film ends stays until then, however it came onto the screen.
static void test_captions_open(void) {
    static const char *const files[] = {"open.mp4", "open.mkv", "open.ts"};
    static const uint8_t hi[] = {0xFC, 0x94, 0x20, 0xFC, 0xC8, 0xE9, 0xFC, 0x94, 0x2F}; // "Hi", loaded and shown at once
    static const cc_said_t popped[] = {{0, CC_PICTURES, "Hi"}, {0, 0, NULL}};
    static const cc_said_t rolled[] = {{2, 8, "One "}, {8, CC_PICTURES, "One \nTwo "}, {0, 0, NULL}};
    char path[512];
    for (int i = 0; i < 6; i++) {
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        cc_film_t f = {.raw_len = {sizeof(hi)}};
        memcpy(f.raw[0], hi, sizeof(hi));
        cc_make(at(path, files[i / 2]), i % 2, &f, 0);
        cc_want(path, -1, 0, popped);
        EQ(cc_about[1], 0);
        f = (cc_film_t){0};
        cc_code(&f, 1, 0x14, 0x25);
        cc_code(&f, 1, 0x14, 0x2D); // 2
        cc_code(&f, 1, 0x14, 0x70);
        cc_text(&f, 0, "One ");
        cc_code(&f, 1, 0x14, 0x2D); // 8
        cc_text(&f, 0, "Two ");
        cc_make(path, i % 2, &f, 0);
        cc_want(path, -1, 0, rolled);
        unlink(path);
    }
    if (av_guess_format("mov", NULL, NULL) == NULL) {
        return;
    }
    // A track of one packet: FFmpeg before 8 does not say how long it is, so the end is that of any subtitle without one.
    static const cc_said_t alone[] = {{0, 0, "Hi"}, {0, 0, NULL}};
    cc_film_t f = {.raw_len = {sizeof(hi)}, .only = 1};
    memcpy(f.raw[0], hi, sizeof(hi));
    cc_make(at(path, "open.mov"), 0, &f, 2);
    cc_want(path, -1, 0, alone);
    unlink(path);
}

// One picture may change the screen more than once: what was on before it is not lost.
static void test_captions_at_once(void) {
    static const uint8_t blink[] = {0xFC, 0x94, 0x20, 0xFC, 0x54, 0x57, 0xFC, 0x94, 0x2F, 0xFC, 0x94, 0x2C}; // "TW", and off
    static const uint8_t swap[] = {0xFC, 0x94, 0x2C, 0xFC, 0x94, 0x2F};
    static const cc_said_t want[] = {{7, 20, "first"}, {28, 36, "third"}, {36, 40, "fourth"}, {0, 0, NULL}};
    char path[512];
    cc_film_t f = {0};
    cc_pop(&f, 1, "first");
    memcpy(f.raw[20], blink, sizeof(blink));
    f.raw_len[20] = sizeof(blink);
    f.at[0] = 21;
    cc_pop(&f, 1, "third"); // on from 28
    cc_code(&f, 1, 0x14, 0x20);
    cc_text(&f, 0, "fourth");
    memcpy(f.raw[36], swap, sizeof(swap)); // wipes "third" and shows "fourth"
    f.raw_len[36] = sizeof(swap);
    f.at[0] = 40;
    cc_code(&f, 1, 0x14, 0x2C);
    cc_make(at(path, "once.mp4"), 0, &f, 0);
    cc_want(path, -1, 0, want);
    EQ(cc_about[1], 0);
    // The same for captions written right on the screen, and for those that roll up.
    static const uint8_t paint[] = {0xFC, 0x94, 0x2C, 0xFC, 0xE3, 0x64, 0xFC, 0x94, 0x2C}; // off, "cd", off
    static const uint8_t roll[] = {0xFC, 0x94, 0xAD, 0xFC, 0x54, 0xF7, 0xFC, 0x94, 0xAD};  // up, "Tw", up
    static const cc_said_t direct[] = {{0, 10, "ab"}, {14, 25, "One "}, {25, 30, "Tw"}, {0, 0, NULL}};
    f = (cc_film_t){0};
    cc_code(&f, 1, 0x14, 0x29);
    cc_code(&f, 1, 0x14, 0x70);
    cc_text(&f, 0, "ab");
    memcpy(f.raw[10], paint, sizeof(paint));
    f.raw_len[10] = sizeof(paint);
    f.at[0] = 12;
    cc_code(&f, 1, 0x14, 0x25);
    cc_code(&f, 1, 0x14, 0x2D); // 14
    cc_code(&f, 1, 0x14, 0x70);
    cc_text(&f, 0, "One ");
    memcpy(f.raw[25], roll, sizeof(roll));
    f.raw_len[25] = sizeof(roll);
    f.at[0] = 30;
    cc_code(&f, 1, 0x14, 0x2C);
    cc_make(path, 0, &f, 0);
    cc_want(path, -1, 0, direct);
    EQ(cc_about[1], 0);
    unlink(path);
}

// Nothing there is never an empty list, and what is not there has a name.
static void test_captions_none(void) {
    char path[512];
    static const uint8_t in_708[] = {0xFF, 0x02, 0x21, 0xFE, 0x41, 0x42};
    cc_film_t f = {0};
    cc_make(at(path, "none.mp4"), 0, &f, 0); // only what fills the room
    cc_none(path, -1, 0, PION_FFMPEG_E_NO_CAPTIONS);
    for (int i = 0; i < CC_PICTURES; i++) {
        memcpy(f.raw[i], "\xFA\x02\x21\xF8\x94\x2C", 6); // says that it does not count
        f.raw_len[i] = 6;
    }
    cc_make(path, 1, &f, 0);
    cc_none(path, -1, 0, PION_FFMPEG_E_NO_CAPTIONS);
    memcpy(f.raw[9], in_708, 6);
    f.bad[9] = CC_UNUSED;
    cc_make(path, 0, &f, 0);
    cc_none(path, -1, 0, PION_FFMPEG_E_NO_CAPTIONS);
    f.bad[9] = 0;
    cc_make(path, 0, &f, 0);
    cc_none(path, -1, 0, PION_FFMPEG_E_CAPTIONS_708);
    cc_none(path, -1, 3, PION_FFMPEG_E_CAPTIONS_708);
    cc_none(path, 1, 0, PION_FFMPEG_E_NO_STREAM);
    f = (cc_film_t){0};
    memcpy(f.raw[9], in_708, 6);
    f.raw_len[9] = 6;
    f.at[0] = 10;
    cc_code(&f, 1, 0x14, 0x2A); // a text service is not that either
    cc_text(&f, 0, "teletype");
    cc_make(path, 0, &f, 0);
    cc_none(path, -1, 0, PION_FFMPEG_E_CAPTIONS_708);
    cc_code(&f, 1, 0x14, 0x2C); // wipes a screen that was empty: still nothing said but in CEA-708
    cc_make(path, 0, &f, 0);
    cc_none(path, -1, 0, PION_FFMPEG_E_CAPTIONS_708);
    f.at[0] = 10;
    cc_pop(&f, 1, "older");
    static const cc_said_t older[] = {{17, CC_PICTURES, "older"}, {0, 0, NULL}};
    cc_make(path, 0, &f, 0);
    cc_want(path, -1, 0, older);
    cc_none(path, -1, 2, PION_FFMPEG_E_NO_CAPTIONS); // it can be read, but says nothing there
    f.at[0] = 10;
    memset(f.pair, 0, sizeof(f.pair));
    cc_make(path, 0, &f, 0);
    char cover[512];
    dress(path, at(cover, "cover.mp4"), "mp4", COVER, 0);
    cc_none(cover, -1, 0, PION_FFMPEG_E_CAPTIONS_708);
    cc_none(cover, 1, 0, PION_FFMPEG_E_NO_STREAM);
    unlink(cover);
    cc_none(path, -2, 0, PION_FFMPEG_E_BAD_ARG);
    cc_none(path, -1, 5, PION_FFMPEG_E_BAD_ARG);
    cc_none(path, -1, -1, PION_FFMPEG_E_BAD_ARG);
    unlink(path);
    cc_none(path, -1, 0, AVERROR(ENOENT));
    uint8_t *data = NULL;
    EQ(pion_ffmpeg_captions(path, 3, NULL, 0, -1, 0, cc_about, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_captions(path, 3, NULL, 0, -1, 0, NULL, &data), PION_FFMPEG_E_BAD_ARG);
    make_pcm(at(path, "none.wav"), 1, 100, 0);
    cc_none(path, -1, 0, PION_FFMPEG_E_NO_STREAM);
    cc_none(path, 0, 0, PION_FFMPEG_E_NO_STREAM);
    unlink(path);
    unlink(at(path, "pcm.nut"));
}

// Damage is left out and the rest read; only where nothing is left is it an error.
static void test_captions_damaged(void) {
    char path[512];
    static const cc_said_t all[] = {{7, 16, "first"}, {16, 18, "second"}, {0, 0, NULL}};
    static const cc_said_t rest[] = {{7, 17, "first"}, {17, 0, "second"}, {0, 0, NULL}};
    cc_film_t f = {0};
    cc_pop(&f, 1, "first");
    cc_pop(&f, 1, "second");    // its last code comes twice, at 16 and 17
    cc_code(&f, 1, 0x14, 0x2C); // 18
    for (int hevc = 0; hevc < 2; hevc++) {
        cc_make(at(path, "damaged.mp4"), hevc, &f, 0);
        cc_want(path, -1, 0, all);
        EQ(cc_about[1], 0);
        f.bad[16] = f.bad[18] = f.bad[19] = CC_TOO_LONG;
        cc_make(path, hevc, &f, 0);
        cc_want(path, -1, 0, rest); // on from the repetition
        EQ(cc_about[1], 1);
        for (int i = 0; i < CC_PICTURES; i++) {
            f.bad[i] = CC_TOO_LONG;
        }
        cc_make(path, hevc, &f, 0);
        cc_none(path, -1, 0, AVERROR_INVALIDDATA);
        memset(f.bad, 0, sizeof(f.bad));
        f.more[30] = 200; // more pairs than any picture has
        cc_make(path, hevc, &f, 0);
        cc_want(path, -1, 0, all);
        EQ(cc_about[1], 1);
        f.more[30] = 0;
    }
    static uint8_t bytes[1 << 17];
    // A unit that claims to be longer than its picture.
    f.movflags = "+faststart";
    cc_make(path, 0, &f, 0);
    f.movflags = NULL;
    int64_t len = cc_load(path, bytes, sizeof(bytes));
    int units = 0;
    for (int64_t i = 0; i + 8 < len; i++) {
        if (memcmp(bytes + i, "\0\0\0", 3) == 0 && memcmp(bytes + i + 4, "\x06\xC8\x03", 3) == 0 && units++ == 19) {
            memcpy(bytes + i, "\x7F\xFF\xFF\xFF", 4); // stored as number 19, shown as number 20
        }
    }
    EQ(units, CC_PICTURES);
    cc_store(path, bytes, len, 1);
    cc_want(path, -1, 0, all);
    EQ(cc_about[1], 1);
    unlink(path);
    // The last unit of a picture ends too early: what is left cannot even be the length of another.
    for (int hevc = 0; hevc < 2; hevc++) {
        for (int empty = 0; empty < 2; empty++) {
            cc_film_t none = {0};
            cc_make(at(path, "damaged.mp4"), hevc, empty ? &none : &f, 0);
            len = cc_load(path, bytes, sizeof(bytes));
            int64_t i = 0;
            while (i + 8 < len && (memcmp(bytes + i, "\0\0\0", 3) != 0 || memcmp(bytes + i + 4 + hevc, hevc ? "\x01\xC8\x03" : "\x06\xC8\x03", 3) != 0)) {
                i++;
            }
            CHECK(i + 8 < len);
            i += 4 + bytes[i + 3];
            CHECK(AV_RB32(bytes + i) > 8 && i + 4 + AV_RB32(bytes + i) < len);
            AV_WB32(bytes + i, AV_RB32(bytes + i) - 2);
            memset(bytes + i + 4 + AV_RB32(bytes + i), 0, 2); // as a length that would be nothing
            cc_store(path, bytes, len, 1);
            if (empty) {
                cc_none(path, -1, 0, AVERROR_INVALIDDATA);
            } else {
                cc_want(path, -1, 0, all);
                EQ(cc_about[1], 1);
            }
            unlink(path);
        }
    }
    // Bytes that end within a large picture: the ones behind it lie where there is nothing to read.
    f.movflags = "+faststart";
    f.more[30] = 1600;
    cc_make(at(path, "damaged.mp4"), 0, &f, 0);
    f.movflags = NULL;
    f.more[30] = 0;
    len = cc_load(path, bytes, sizeof(bytes));
    CHECK(len > 1 << 16);
    uint8_t *data = NULL;
    EQ(pion_ffmpeg_captions(NULL, 0, bytes, len / 2, -1, 0, cc_about, &data), 2);
    EQ(cc_about[1], 1);
    pion_ffmpeg_free(data);
    cc_store(path, bytes, len / 2, 1);
    cc_want(path, -1, 0, all);
    EQ(cc_about[1], 1);
    unlink(path);
    // Cut off anywhere, and broken anywhere: what comes out is captions or an error.
    cc_make(at(path, "damaged.ts"), 0, &f, 0);
    len = cc_load(path, bytes, sizeof(bytes));
    int good = 0, bad = 0;
    for (int64_t i = 1; i < 60; i++) {
        if (!takes(ASAN, (int)i, 7)) {
            continue;
        }
        uint8_t *some = malloc((size_t)(len * i / 60));
        data = NULL;
        CHECK(some != NULL);
        memcpy(some, bytes, (size_t)(len * i / 60));
        some[len * i / 60 / 2] ^= 0x55;
        int64_t n = pion_ffmpeg_captions(NULL, 0, some, len * i / 60, -1, 0, cc_about, &data);
        CHECK(n != 0 && (n > 0) == (data != NULL));
        good += n > 0;
        bad += n < 0;
        pion_ffmpeg_free(data);
        free(some);
    }
    CHECK(!has_all(ASAN) || (good > 0 && bad > 0));
}

// Where a packet of the only video of an MPEG-TS is, in the last fifth of the file.
static int64_t cc_late_packet(const uint8_t *bytes, int64_t len) {
    CHECK(len % 188 == 0);
    int64_t at = len / 188 * 4 / 5 * 188;
    while (at < len && ((bytes[at + 1] & 31) << 8 | bytes[at + 2]) != 256) {
        at += 188;
    }
    CHECK(at + 5 * 188 < len);
    return at;
}

// A file that breaks off, or lacks something in the middle, says so as far as FFmpeg can tell.
static void test_captions_cut(void) {
    char path[512];
    static uint8_t bytes[1 << 17], some[1 << 17];
    static const cc_said_t all[] = {{7, 16, "first"}, {16, 18, "second"}, {0, 0, NULL}};
    cc_film_t f = {.movflags = "+faststart"}; // with the index in front
    cc_pop(&f, 1, "first");
    cc_pop(&f, 1, "second");
    cc_code(&f, 1, 0x14, 0x2C);
    for (int hevc = 0; hevc < 2; hevc++) {
        cc_make(at(path, "cut.mp4"), hevc, &f, 0);
        int64_t len = cc_load(path, bytes, sizeof(bytes));
        int told = 0, tried = 0;
        for (int i = 0; i < 40; i++) {
            if (!takes(ASAN, i, 7)) {
                continue;
            }
            cc_store(path, bytes, len * 3 / 4 + i, 1);
            cc_want(path, -1, 0, all);
            told += (int)cc_about[1];
            tried++;
        }
        CHECK(told >= tried - 1); // but for a cut right between two pictures, which FFmpeg takes for the end
        unlink(path);
        // Cannot be told: FFmpeg ends without a word where one of these breaks off.
        static const char *const quiet[] = {"cut.mkv", "cut.ts"};
        for (int i = 0; i < 2; i++) {
            cc_make(at(path, quiet[i]), hevc, &f, 0);
            len = cc_load(path, bytes, sizeof(bytes));
            cc_store(path, bytes, len * 3 / 4 + 5, 1);
            cc_want(path, -1, 0, all);
            EQ(cc_about[1], 0);
            unlink(path);
        }
        // One packet of an MPEG-TS, behind the captions: lost, marked by the receiver, or written over.
        cc_make(at(path, "hole.ts"), hevc, &f, 0);
        len = cc_load(path, bytes, sizeof(bytes));
        int64_t hole = cc_late_packet(bytes, len);
        for (int how = 0; how < 3; how++) {
            memcpy(some, bytes, (size_t)len);
            if (how == 0) {
                memmove(some + hole, some + hole + 188, (size_t)(len - hole - 188));
            } else if (how == 1) {
                some[hole + 1] |= 0x80;
            } else {
                memset(some + hole, 0x55, 188);
            }
            cc_store(path, some, how == 0 ? len - 188 : len, 1);
            cc_want(path, -1, 0, all);
            EQ(cc_about[1], 1);
        }
        unlink(path);
    }
}

// Old Matroska files have an `hvcC` whose first byte, its version, is still 0.
static void test_captions_old_hvcc(void) {
    char path[512];
    static uint8_t bytes[1 << 17];
    static const cc_said_t want[] = {{7, 9, "first"}, {0, 0, NULL}};
    cc_film_t f = {0};
    cc_pop(&f, 1, "first");
    cc_code(&f, 1, 0x14, 0x2C);
    cc_make(at(path, "old.mkv"), 1, &f, 0);
    int64_t len = cc_load(path, bytes, sizeof(bytes));
    int found = 0;
    for (int64_t i = 0; i + 5 < len; i++) {
        if (memcmp(bytes + i, "\x63\xA2", 2) == 0 && memcmp(bytes + i + 3, "\x01\x01", 2) == 0) { // CodecPrivate, its length
            bytes[i + 3] = 0;
            found++;
        }
    }
    EQ(found, 1);
    cc_store(path, bytes, len, 1);
    cc_want(path, -1, 0, want);
    EQ(cc_about[1], 0);
    unlink(path);
}

// QuickTime's track of captions, before those in the pictures; but one that says nothing does not hide them.
static void test_captions_track(void) {
    char path[512];
    if (av_guess_format("mov", NULL, NULL) == NULL) {
        printf("skipped: a track of captions, no mov\n");
        return;
    }
    cc_film_t f = {0};
    cc_pop(&f, 1, "first");
    cc_code(&f, 1, 0x14, 0x2C);
    static const cc_said_t want[] = {{7, 9, "first"}, {0, 0, NULL}};
    for (int track = 1; track <= 2; track++) {
        cc_make(at(path, "track.mov"), 0, &f, track);
        cc_want(path, -1, 0, want);
        cc_want(path, track == 1 ? 0 : 1, 1, want);
        cc_none(path, track == 1 ? 1 : 0, 0, PION_FFMPEG_E_NO_CAPTIONS);
    }
    uint8_t *data = NULL;
    EQ(pion_ffmpeg_subtitles(path, (int64_t)strlen(path), NULL, 0, 1, &data), PION_FFMPEG_E_NO_TEXT);
    unlink(path);
}

// Other codecs go through FFmpeg's decoder: MPEG-2, as on DVDs and older broadcasts.
static void test_captions_decoded(void) {
    char path[512];
    cc_film_t f = {0};
    cc_pop(&f, 1, "first");
    cc_pop(&f, 3, "third");
    cc_code(&f, 1, 0x14, 0x2C);
    static const cc_said_t want[][2] = {{{7, 9, "first"}}, {{7, CC_PICTURES, "third"}}};
    at(path, "cc.mpg");
    AVFormatContext *out = NULL;
    AVCodecContext *c = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO));
    AVFrame *frame = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(c != NULL && frame != NULL && pkt != NULL && avformat_alloc_output_context2(&out, NULL, "mpegts", path) >= 0);
    c->width = frame->width = 64;
    c->height = frame->height = 48;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    frame->format = c->pix_fmt;
    c->time_base = (AVRational){1, 25};
    c->max_b_frames = 2;
    CHECK(avcodec_open2(c, NULL, NULL) >= 0 && av_frame_get_buffer(frame, 0) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_from_context(st->codecpar, c) >= 0);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i <= CC_PICTURES; i++) {
        if (i < CC_PICTURES) {
            CHECK(av_frame_make_writable(frame) >= 0);
            for (int k = 0; k < 3; k++) {
                memset(frame->data[k], 16 + i, (size_t)frame->linesize[k] * (k == 0 ? 48 : 24));
            }
            frame->pts = i;
            uint8_t pairs[16];
            int n = cc_bytes(&f, i, pairs);
            av_frame_remove_side_data(frame, AV_FRAME_DATA_A53_CC);
            if (i < CC_PICTURES / 2) { // the rest have none at all
                AVFrameSideData *sd = av_frame_new_side_data(frame, AV_FRAME_DATA_A53_CC, (size_t)n);
                CHECK(sd != NULL);
                memcpy(sd->data, pairs, (size_t)n);
            }
        }
        CHECK(avcodec_send_frame(c, i < CC_PICTURES ? frame : NULL) >= 0);
        while (avcodec_receive_packet(c, pkt) >= 0) {
            av_packet_rescale_ts(pkt, c->time_base, st->time_base);
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avcodec_free_context(&c);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    cc_want(path, -1, 0, want[0]);
    cc_want(path, -1, 3, want[1]);
    EQ(cc_about[1], 0);
    cc_none(path, -1, 2, PION_FFMPEG_E_NO_CAPTIONS);
    static uint8_t bytes[1 << 17];
    int64_t len = cc_load(path, bytes, sizeof(bytes));
    bytes[cc_late_packet(bytes, len) + 1] |= 0x80; // damaged, says the receiver
    cc_store(path, bytes, len, 1);
    cc_want(path, -1, 0, want[0]);
    EQ(cc_about[1], 1);
    unlink(path);
}

// Writes `n` bits of `v` behind what `to` has.
static void cc_bits(uint8_t *to, int *at, unsigned v, int n) {
    for (int i = n - 1; i >= 0; i--, ++*at) {
        to[*at / 8] = (uint8_t)(to[*at / 8] | (v >> i & 1) << (7 - *at % 8));
    }
}

static void cc_golomb(uint8_t *to, int *at, unsigned v) {
    int n = av_log2(v + 1);
    cc_bits(to, at, 0, n);
    cc_bits(to, at, v + 1, n + 1);
}

// H.264 whose fields are packets of their own, 20 ms apart: headers alone, no picture could be decoded from them.
// The second field of picture `lost` is missing. Each field says what `f` has for it.
static void cc_fields(const char *to, const cc_film_t *f, int bottom_first, int lost) {
    uint8_t sps[32] = {0, 0, 0, 1, 0x67, 77, 0, 30}, pps[16] = {0, 0, 0, 1, 0x68};
    int s = 64, p = 40;
    static const unsigned size[] = {0, 0, 2, 1}; // ids, 4 bits of frame_num, order as stored, one reference
    for (int i = 0; i < 4; i++) {
        cc_golomb(sps, &s, size[i]);
    }
    cc_bits(sps, &s, 0, 1);
    cc_golomb(sps, &s, 3); // 64 by 64
    cc_golomb(sps, &s, 1);
    cc_bits(sps, &s, 0x9, 6); // may have fields; direct_8x8_inference; no cropping, no VUI, the end
    cc_golomb(pps, &p, 0);
    cc_golomb(pps, &p, 0);
    cc_bits(pps, &p, 0, 2);
    for (int i = 0; i < 3; i++) {
        cc_golomb(pps, &p, 0);
    }
    cc_bits(pps, &p, 0, 3);
    for (int i = 0; i < 3; i++) {
        cc_golomb(pps, &p, 0);
    }
    cc_bits(pps, &p, 1, 4);
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    int head = (s + 7) / 8, tail = (p + 7) / 8;
    CHECK(st != NULL && (st->codecpar->extradata = av_mallocz((size_t)(head + tail) + AV_INPUT_BUFFER_PADDING_SIZE)) != NULL);
    memcpy(st->codecpar->extradata, sps, (size_t)head);
    memcpy(st->codecpar->extradata + head, pps, (size_t)tail);
    st->codecpar->extradata_size = head + tail;
    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id = AV_CODEC_ID_H264;
    st->codecpar->width = st->codecpar->height = 64;
    st->time_base = (AVRational){1, 90000};
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i < 2 * CC_PICTURES; i++) {
        if (i == 2 * lost + 1) {
            continue;
        }
        uint8_t both[16], unit[96], slice[16] = {0, 0, 0, 1, 0x01};
        cc_bytes(f, i / 2, both);
        int n = cc_unit(unit, 0, both + 3 * (i % 2), 3, 0), at = 40;
        cc_golomb(slice, &at, 0);
        cc_golomb(slice, &at, 7);
        cc_golomb(slice, &at, 0);
        cc_bits(slice, &at, (unsigned)(i / 2) & 15, 4);
        cc_bits(slice, &at, 1, 1);
        cc_bits(slice, &at, (unsigned)(i % 2 != bottom_first), 1);
        cc_bits(slice, &at, 0x5555, 16);
        int own = i == 0 ? st->codecpar->extradata_size : 0; // MPEG-TS has no other place for the headers
        CHECK(av_new_packet(pkt, own + n + (int)sizeof(slice)) >= 0);
        memset(slice + 12, 0x55, 4);
        memcpy(pkt->data, st->codecpar->extradata, (size_t)own);
        memcpy(pkt->data + own, unit, (size_t)n);
        memcpy(pkt->data + own + n, slice, sizeof(slice));
        pkt->flags = i % 2 == 0 ? AV_PKT_FLAG_KEY : 0;
        pkt->duration = av_rescale_q(1, (AVRational){1, 50}, st->time_base);
        pkt->pts = pkt->dts = i * pkt->duration;
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

// Two recordings one behind the other: the clock starts again, and nothing of the first is said after that. `fields`:
// without a picture that forgets those before it.
static void cc_joined(const char *path, const cc_film_t *f, int fields, const cc_said_t *want) {
    static uint8_t bytes[1 << 17];
    if (fields) {
        cc_fields(path, f, 0, -1);
    } else {
        cc_make(path, 0, f, 0);
    }
    int64_t len = cc_load(path, bytes, sizeof(bytes));
    cc_store(path, bytes, len, 2);
    cc_want(path, -1, 1, want);
    unlink(path);
}

static void test_captions_clock(void) {
    char path[512];
    cc_film_t f = {.at = {33, 0}};
    cc_pop(&f, 1, "first");
    f.at[0] = 58;
    cc_code(&f, 1, 0x14, 0x2C);
    static const cc_said_t twice[] = {{40, 58, "first"}, {40, 58, "first"}, {0, 0, NULL}};
    cc_joined(at(path, "joined.ts"), &f, 0, twice);
    cc_joined(path, &f, 1, twice);
    // What is on when the clock is set back ends there, and what comes then does not begin before it.
    f = (cc_film_t){0};
    cc_code(&f, 1, 0x14, 0x29);
    cc_code(&f, 1, 0x14, 0x70);
    cc_text(&f, 0, "last");
    cc_code(&f, 1, 0x14, 0x2C); // 6
    f.at[0] = 33;
    cc_pop(&f, 1, "first");
    static const cc_said_t open[] = {{0, 6, "last"}, {40, 60, "first"}, {0, 6, "last"}, {40, 60, "first"}, {0, 0, NULL}};
    static const cc_said_t held[] = {{0, 6, "last"}, {40, 59, "first"}, {0, 6, "last"}, {40, 60, "first"}, {0, 0, NULL}};
    cc_joined(path, &f, 0, open);
    cc_joined(path, &f, 1, held); // nothing tells that the last picture before it was the last
    // What an edit list hides is not said.
    f = (cc_film_t){.early = 12};
    cc_pop(&f, 1, "first");
    f.at[0] = 14;
    cc_pop(&f, 1, "second");
    cc_code(&f, 1, 0x14, 0x2C); // 23
    // FFmpeg hands on what is hidden from the last keyframe on: "Hi", loaded and shown by one picture.
    memcpy(f.raw[9], "\xFC\x94\x20\xFC\xC8\xE9\xFC\x94\x2F", 9);
    f.raw_len[9] = 9;
    static const cc_said_t shown[] = {{10, 12, "second"}, {0, 0, NULL}};
    cc_make(at(path, "edited.mp4"), 0, &f, 0);
    cc_want(path, -1, 1, shown);
    unlink(path);
    // These do not say when a picture is shown.
    f = (cc_film_t){.straight = 1};
    cc_pop(&f, 1, "first");
    cc_code(&f, 1, 0x14, 0x2C);
    static const cc_said_t want[] = {{7, 9, "first"}, {0, 0, NULL}};
    static const char *const files[] = {"untimed.avi", "untimed.h264"};
    for (int i = 0; i < 2; i++) {
        cc_make(at(path, files[i]), 0, &f, 0);
        cc_want(path, -1, 1, want);
        unlink(path);
    }
    // A caption ends with the picture that says so, also where that is no whole ms.
    cc_frame = (AVRational){1001, 30000};
    cc_make(at(path, "ntsc.mp4"), 0, &f, 0);
    cc_want(path, -1, 1, want);
    unlink(path);
    cc_frame = (AVRational){1, 25};
}

// What the second field of a picture says is said with the picture, at the time of its first.
static void test_captions_fields(void) {
    char path[512];
    cc_film_t f = {0};
    cc_pop(&f, 1, "first");
    cc_code(&f, 1, 0x14, 0x2C);
    f.at[1] = 10;
    cc_pop(&f, 3, "third");
    cc_code(&f, 3, 0x14, 0x2C);
    static const cc_said_t want[][2] = {{{7, 9, "first"}}, {{17, 19, "third"}}};
    for (int i = 0; i < 6; i++) {
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        cc_fields(at(path, i / 2 == 0 ? "fields.mp4" : i / 2 == 1 ? "fields.mkv" : "fields.ts"), &f, i % 2, i / 2 == 0 ? 3 : -1);
        cc_want(path, -1, 1, want[0]);
        cc_want(path, -1, 3, want[1]);
        unlink(path);
    }
}

static void test_captions(void) {
    static const struct {
        void (*run)(void);
        const char *what;
    } all[] = {
        {test_captions_ways, "H.264 and HEVC in MP4, Matroska and MPEG-TS"},
        {test_captions_mixed, "channels, text services and programme data"},
        {test_captions_fields, "fields in packets of their own"},
        {test_captions_clock, "clocks that start again, hide or are missing"},
        {test_captions_open, "on until the end"},
        {test_captions_at_once, "several changes in one picture"},
        {test_captions_none, "none"},
        {test_captions_damaged, "damaged"},
        {test_captions_cut, "cut off"},
        {test_captions_old_hvcc, "an old hvcC"},
        {test_captions_track, "a track of their own"},
        {test_captions_decoded, "MPEG-2"},
    };
    if (avcodec_find_decoder(AV_CODEC_ID_EIA_608) == NULL) {
        printf("skipped: closed captions, no decoder\n");
        return;
    }
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        all[i].run();
        printf("ok closed captions: %s\n", all[i].what);
    }
}
