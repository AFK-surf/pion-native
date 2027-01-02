// Tests of the subtitles that are pictures: a part of pion_ffmpeg_test.c, included there once, whose helpers they use.
// PGS and XSUB are written here byte by byte, since FFmpeg has no encoder for the one and none for the other with more than one
// degree of alpha; DVD and DVB subtitles come from FFmpeg's own.

typedef struct place {
    int x, y, w, h, forced;
} place_t;

typedef struct cue {
    int64_t at_us, end_us; // UNKNOWN = until the next one, as PGS and DVB have it
    int n;                 // 0 = only clears
    place_t r[2];
    int again; // PGS: 1 = refers to the objects of the set before, 2 = nothing of it is to be seen
} cue_t;

#define U PION_FFMPEG_UNKNOWN

// Colours as decoders have them, and the same as Y, Cr, Cb and alpha.
static const uint32_t PAINTS[5] = {0, 0xFFFFFFFF, 0x80FF0000, 0xFF0000FF, 0xFF00FF00};
static const uint8_t PAINTS_YUV[5][4] = {{16, 128, 128, 0}, {235, 128, 128, 255}, {81, 240, 90, 128}, {41, 110, 240, 255}, {145, 34, 54, 255}};

// Thirds in white, half transparent red and blue, under a row of `top`: so a picture that is moved, turned over or read
// with another row length shows.
static int paint_at(int x, int y, int w, int top) { return y == 0 ? top : 1 + x * 3 / w; }

typedef struct bytes {
    uint8_t *data;
    int64_t n, room;
} bytes_t;

static void put(bytes_t *b, const void *from, int64_t n) {
    if (b->n + n > b->room) {
        b->room = 2 * (b->n + n) + 256;
        b->data = realloc(b->data, (size_t)b->room);
        CHECK(b->data != NULL);
    }
    memcpy(b->data + b->n, from, (size_t)n);
    b->n += n;
}

static void put_number(bytes_t *b, int64_t v, int size) {
    for (int i = size - 1; i >= 0; i--) {
        put(b, &(uint8_t){(uint8_t)(v >> (8 * i))}, 1);
    }
}

// One segment; in a .sup file its time comes first.
static void put_segment(bytes_t *b, int sup, int64_t at_us, int type, const bytes_t *body) {
    if (sup) {
        put(b, "PG", 2);
        put_number(b, at_us * 9 / 100, 4);
        put_number(b, 0, 4);
    }
    put_number(b, type, 1);
    put_number(b, body->n, 2);
    put(b, body->data, body->n);
}

static void put_pgs(bytes_t *b, int sup, const cue_t *c, int number, int w, int h) {
    bytes_t s = {0};
    put_number(&s, w, 2);
    put_number(&s, h, 2);
    put_number(&s, 0x10, 1);
    put_number(&s, number, 2);
    put_number(&s, c->n == 0 || c->again == 1 ? 0 : 0x80, 1);
    put_number(&s, 0, 2); // palette 0, all of it
    put_number(&s, c->n, 1);
    for (int i = 0; i < c->n; i++) {
        put_number(&s, i, 2);
        put_number(&s, i, 1);
        put_number(&s, c->r[i].forced ? 0x40 : 0, 1);
        put_number(&s, c->r[i].x, 2);
        put_number(&s, c->r[i].y, 2);
    }
    put_segment(b, sup, c->at_us, 0x16, &s);
    s.n = 0;
    put_number(&s, c->n, 1);
    for (int i = 0; i < c->n; i++) {
        put_number(&s, i, 1);
        put_number(&s, c->r[i].x, 2);
        put_number(&s, c->r[i].y, 2);
        put_number(&s, c->r[i].w, 2);
        put_number(&s, c->r[i].h, 2);
    }
    put_segment(b, sup, c->at_us, 0x17, &s);
    if (c->n > 0 && c->again != 1) {
        s.n = 0;
        put_number(&s, 0, 2);
        for (int i = 0; i < 5; i++) {
            put_number(&s, i, 1);
            put(&s, PAINTS_YUV[i], 3);
            put_number(&s, c->again == 2 ? 0 : PAINTS_YUV[i][3], 1);
        }
        put_segment(b, sup, c->at_us, 0x14, &s);
        for (int i = 0; i < c->n; i++) {
            bytes_t rle = {0};
            for (int y = 0; y < c->r[i].h; y++) {
                for (int x = 0, run = 0; x < c->r[i].w; x += run) {
                    int colour = paint_at(x, y, c->r[i].w, 4);
                    for (run = 1; x + run < c->r[i].w && paint_at(x + run, y, c->r[i].w, 4) == colour; run++) {
                    }
                    put_number(&rle, 0, 1);
                    put_number(&rle, run < 64 ? 0x80 | run : 0xC000 | run, run < 64 ? 1 : 2);
                    put_number(&rle, colour, 1);
                }
                put_number(&rle, 0, 2);
            }
            s.n = 0;
            put_number(&s, i, 2);
            put_number(&s, 0, 1);
            put_number(&s, 0xC0, 1); // the first and last piece of it
            put_number(&s, rle.n + 4, 3);
            put_number(&s, c->r[i].w, 2);
            put_number(&s, c->r[i].h, 2);
            put(&s, rle.data, rle.n);
            put_segment(b, sup, c->at_us, 0x15, &s);
            free(rle.data);
        }
    }
    s.n = 0;
    put_segment(b, sup, c->at_us, 0x80, &s);
    free(s.data);
}

static bytes_t sup_of(const cue_t *cues, int n, int w, int h) {
    bytes_t b = {0};
    for (int i = 0; i < n; i++) {
        put_pgs(&b, 1, &cues[i], i, w, h);
    }
    return b;
}

// Each says when it is shown, from the film's beginning on, and has the even lines before the odd ones.
static void put_xsub(bytes_t *b, const cue_t *c) {
    const place_t r = c->r[0];
    char times[32];
    int64_t at = c->at_us / 1000, end = c->end_us / 1000;
    EQ(snprintf(times, sizeof(times), "[%02d:%02d:%02d.%03d-%02d:%02d:%02d.%03d]", (int)(at / 3600000), (int)(at / 60000 % 60),
                (int)(at / 1000 % 60), (int)(at % 1000), (int)(end / 3600000), (int)(end / 60000 % 60), (int)(end / 1000 % 60),
                (int)(end % 1000)),
       27);
    put(b, times, 27);
    const int numbers[7] = {r.w, r.h, r.x, r.y, r.x + r.w - 1, r.y + r.h - 1, (r.h + 1) / 2 * 6};
    for (int i = 0; i < 7; i++) {
        put(b, &(uint8_t[2]){(uint8_t)numbers[i], (uint8_t)(numbers[i] >> 8)}, 2);
    }
    for (int i = 0; i < 4; i++) {
        put_number(b, PAINTS[i] & 0xFFFFFF, 3);
    }
    for (int i = 0; i < 4; i++) {
        put_number(b, PAINTS[i] >> 24, 1);
    }
    for (int k = 0; k < r.h; k++) {
        int y = k < (r.h + 1) / 2 ? k * 2 : (k - (r.h + 1) / 2) * 2 + 1;
        for (int x = 0, n; x < r.w; x += n) { // so many of a colour
            for (n = 1; x + n < r.w && paint_at(x + n, y, r.w, 1) == paint_at(x, y, r.w, 1); n++) {
            }
            put_number(b, n << 2 | paint_at(x, y, r.w, 1), 2);
        }
    }
}

// Opens FFmpeg's encoder of DVD or DVB subtitles for a canvas of w x h.
static AVCodecContext *subtitle_encoder(enum AVCodecID id, int w, int h) {
    const AVCodec *codec = avcodec_find_encoder(id);
    AVCodecContext *c = avcodec_alloc_context3(codec);
    CHECK(codec != NULL && c != NULL);
    c->width = w;
    c->height = h;
    c->time_base = (AVRational){1, 1000};
    EQ(avcodec_open2(c, codec, NULL), 0);
    return c;
}

static void put_encoded(bytes_t *b, AVCodecContext *c, const cue_t *cue) {
    static uint8_t out[1 << 16];
    AVSubtitle sub = {0};
    AVSubtitleRect rects[2] = {0}, *list[2] = {&rects[0], &rects[1]};
    uint32_t colours[256] = {0};
    int dvd = c->codec_id == AV_CODEC_ID_DVD_SUBTITLE;
    memcpy(colours, PAINTS, sizeof(PAINTS));
    for (int i = 0; i < cue->n; i++) {
        AVSubtitleRect *t = &rects[i];
        t->type = SUBTITLE_BITMAP;
        t->x = cue->r[i].x;
        t->y = cue->r[i].y;
        t->w = t->linesize[0] = cue->r[i].w;
        t->h = cue->r[i].h;
        t->nb_colors = dvd ? 4 : 5;
        t->flags = cue->r[i].forced ? AV_SUBTITLE_FLAG_FORCED : 0;
        t->data[0] = malloc((size_t)t->w * (size_t)t->h);
        t->data[1] = (uint8_t *)colours;
        CHECK(t->data[0] != NULL);
        for (int k = 0; k < t->w * t->h; k++) {
            t->data[0][k] = (uint8_t)paint_at(k % t->w, k / t->w, t->w, dvd ? 1 : 4);
        }
    }
    sub.num_rects = (unsigned)cue->n;
    sub.rects = cue->n > 0 ? list : NULL;
    sub.pts = cue->at_us;
    sub.end_display_time = cue->end_us == U ? 0 : (uint32_t)((cue->end_us - cue->at_us) / 1000);
    int n = avcodec_encode_subtitle(c, out, sizeof(out), &sub);
    CHECK(n > 0);
    put(b, out, n);
    for (int i = 0; i < cue->n; i++) {
        free(rects[i].data[0]);
    }
}

// How a film is written: `format`, the canvas its subtitles name and the pictures beside them, which are those of `BESIDE`
// again and again, `step_us` apart.
typedef struct film {
    const char *format;
    enum AVCodecID id;
    int w, h, pictures;
    int64_t step_us, shift_us; // `shift_us`: what the file's clock says at its start
    int named;                 // the subtitle's stream says how large its canvas is
    int text;                  // a stream of text comes first, and it is the default; 2: an empty one of PGS, and it is not
    int damaged;               // of this cue the packet lacks its last bytes; -1 = none
} film_t;

// In place of the packet of cue `at`, counted from 1. That of `cut` comes in two, the first cut short. `split`: the
// first bytes of `at` are a packet of their own. `less`: it lacks its last bytes, or below 0 all from it on do.
static struct {
    int at, size, cut, split, less;
    const uint8_t *with;
} SWAP;

static const char *BESIDE = "a.mkv"; // whose pictures those are

static void make_film(const char *path, const film_t *f, const cue_t *cues, int n) {
    char from[512];
    AVFormatContext *in = NULL, *to = NULL;
    AVPacket *pkt = av_packet_alloc();
    const AVRational us = {1, 1000000};
    EQ(avformat_open_input(&in, at(from, BESIDE), NULL, NULL), 0);
    CHECK(pkt != NULL && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&to, NULL, f->format, path) >= 0);
    to->max_interleave_delta = 0;
    to->avoid_negative_ts = 0;
    AVStream *words = f->text ? avformat_new_stream(to, NULL) : NULL;
    AVStream *video = f->pictures > 0 ? avformat_new_stream(to, NULL) : NULL, *st = avformat_new_stream(to, NULL);
    CHECK(st != NULL);
    if (words != NULL) {
        words->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
        words->codecpar->codec_id = f->text == 1 ? AV_CODEC_ID_SUBRIP : AV_CODEC_ID_HDMV_PGS_SUBTITLE;
        (f->text == 1 ? words : st)->disposition = AV_DISPOSITION_DEFAULT;
    }
    if (video != NULL) {
        CHECK(avcodec_parameters_copy(video->codecpar, in->streams[0]->codecpar) >= 0);
        video->codecpar->codec_tag = 0;
    }
    st->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
    st->codecpar->codec_id = f->id;
    AVCodecContext *c = NULL;
    if (f->id == AV_CODEC_ID_XSUB) {
        st->codecpar->codec_tag = MKTAG('D', 'X', 'S', 'A');
        CHECK(video != NULL);
        video->time_base = (AVRational){(int)f->step_us, 1000000}; // so much later is each subtitle than the one before it, says FFmpeg
        st->codecpar->width = f->named ? f->w : 0;
        st->codecpar->height = f->named ? f->h : 0;
    } else if (f->id != AV_CODEC_ID_HDMV_PGS_SUBTITLE) {
        c = subtitle_encoder(f->id, f->w, f->h);
        CHECK(avcodec_parameters_from_context(st->codecpar, c) >= 0);
        st->codecpar->width = st->codecpar->height = 0;
        if (f->id == AV_CODEC_ID_DVD_SUBTITLE && !f->named) { // its line `size:` is the first
            char *line = strchr((char *)st->codecpar->extradata, '\n');
            CHECK(strncmp((char *)st->codecpar->extradata, "size:", 5) == 0 && line != NULL);
            memset(st->codecpar->extradata, '\n', (size_t)(line - (char *)st->codecpar->extradata));
        }
    }
    AVDictionary *opts = NULL;
    CHECK(av_dict_set(&opts, "mpegts_copyts", "1", 0) >= 0); // the others do not know it
    CHECK(avio_open(&to->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(to, &opts) >= 0);
    av_dict_free(&opts);
    for (int i = 0; i < n; i++) {
        bytes_t b = {0};
        if (f->id == AV_CODEC_ID_XSUB) {
            put_xsub(&b, &cues[i]);
        } else if (c == NULL) {
            put_pgs(&b, 0, &cues[i], i, f->w, f->h);
        } else {
            put_encoded(&b, c, &cues[i]);
        }
        b.n -= i == f->damaged ? 9 : 0;
        b.n -= i + 1 == SWAP.at || (i + 1 > SWAP.at && SWAP.less < 0) ? abs(SWAP.less) : 0;
        if (i + 1 == SWAP.at && SWAP.with != NULL) {
            b.n = 0;
            put(&b, SWAP.with, SWAP.size);
        }
        // Cut: the picture lacks its last 5 bytes, and the end of the set (3 bytes) is a packet of its own.
        int64_t whole = b.n, from_byte = 0;
        int split = i + 1 == SWAP.at ? SWAP.split : 0;
        for (int64_t to_byte = i + 1 == SWAP.cut ? whole - 8 : split > 0 ? split : whole; from_byte < whole; to_byte = whole) {
            CHECK(av_new_packet(pkt, (int)(to_byte - from_byte)) >= 0);
            memcpy(pkt->data, b.data + from_byte, (size_t)(to_byte - from_byte));
            pkt->stream_index = st->index;
            pkt->flags = AV_PKT_FLAG_KEY;
            pkt->pts = pkt->dts = av_rescale_q(cues[i].at_us + f->shift_us, us, st->time_base);
            CHECK(av_interleaved_write_frame(to, pkt) >= 0);
            from_byte = to_byte == whole ? whole : split > 0 ? split : whole - 3;
        }
        free(b.data);
    }
    AVPacket *pictures[FRAMES];
    int k = 0;
    for (; k < FRAMES && av_read_frame(in, pkt) >= 0; av_packet_unref(pkt)) {
        if (pkt->stream_index == 0) {
            pictures[k++] = av_packet_clone(pkt);
        }
    }
    CHECK(k > 0);
    for (int i = 0; i < f->pictures; i++) {
        CHECK(av_packet_ref(pkt, pictures[i % k]) >= 0);
        pkt->stream_index = video->index;
        pkt->pos = -1;
        pkt->pts = pkt->dts = av_rescale_q(i * f->step_us + f->shift_us, us, video->time_base);
        pkt->duration = av_rescale_q(f->step_us, us, video->time_base);
        CHECK(av_interleaved_write_frame(to, pkt) >= 0);
    }
    while (k > 0) {
        av_packet_free(&pictures[--k]);
    }
    CHECK(av_write_trailer(to) >= 0);
    avio_closep(&to->pb);
    avformat_free_context(to);
    avformat_close_input(&in);
    avcodec_free_context(&c);
    av_packet_free(&pkt);
}

typedef struct subtitle {
    int64_t info[5]; // start, end, width, height, rectangles
    uint8_t *data;
    int64_t size;
} subtitle_t;

static int64_t next_subtitle(int64_t r, subtitle_t *s) {
    s->size = pion_ffmpeg_reader_bitmap(r, &s->data, s->info);
    CHECK((s->size > 0) == (s->data != NULL));
    return s->size;
}

static place_t place_of(const subtitle_t *s, int i) {
    int64_t c[5];
    memcpy(c, s->data + (size_t)i * sizeof(c), sizeof(c));
    return (place_t){(int)c[0], (int)c[1], (int)c[2], (int)c[3], (int)c[4]};
}

static const uint8_t *pixels_of(const subtitle_t *s, int i) {
    const uint8_t *p = s->data + s->info[4] * 40;
    for (int k = 0; k < i; k++) {
        place_t r = place_of(s, k);
        p += r.w * r.h * 4;
    }
    return p;
}

// Whether `s` is what `c` says, until `end_us`, on a canvas of w x h. DVD counts time in units of 11.4 ms and has 16
// degrees of alpha.
static void check_subtitle(const subtitle_t *s, const cue_t *c, int64_t end_us, int w, int h, int dvd) {
    int slack = dvd ? 12000 : 0;
    EQ(s->info[0], c->at_us);
    if (end_us == U || !dvd) {
        EQ(s->info[1], end_us);
    }
    CHECK(end_us == U || (s->info[1] >= end_us - slack && s->info[1] <= end_us));
    EQ(s->info[2], w);
    EQ(s->info[3], h);
    EQ(s->info[4], c->n);
    int64_t size = c->n * 40;
    for (int i = 0; i < c->n; i++) {
        const place_t got = place_of(s, i), want = c->r[i];
        CHECK(got.x == want.x && got.y == want.y && got.w == want.w && got.h == want.h && got.forced == want.forced);
        size += got.w * got.h * 4;
        CHECK(size <= s->size);
        const uint8_t *p = pixels_of(s, i);
        for (int k = 0; k < got.w * got.h; k++, p += 4) {
            uint32_t v = PAINTS[paint_at(k % got.w, k / got.w, got.w, dvd ? 1 : 4)];
            if (!near(p[0], (v >> 16) & 255, 3) || !near(p[1], (v >> 8) & 255, 3) || !near(p[2], v & 255, 3) ||
                !near(p[3], (int)(v >> 24), dvd ? 8 : 0)) {
                fprintf(stderr, "pixel %d,%d of rectangle %d at %lld: %d %d %d %d, not %08x\n", k % got.w, k / got.w, i,
                        (long long)c->at_us, p[0], p[1], p[2], p[3], v);
                exit(1);
            }
        }
    }
    EQ(size, s->size);
}

static int64_t bitmap_reader(const char *path, int stream) {
    int64_t r = reader(path, 0, 0);
    if (r <= 0) {
        EQ(r, 1);
    }
    EQ(pion_ffmpeg_reader_bitmaps(r, stream, PION_FFMPEG_TRANSFER_SDR), 0);
    return r;
}

// Reads on from `r` the cues that are not over by `from_us`.
static void check_cues(int64_t r, const cue_t *cues, int n, int64_t from_us, int w, int h, int dvd) {
    subtitle_t s;
    for (int i = 0; i < n; i++) {
        int64_t end = cues[i].end_us != U ? cues[i].end_us : i + 1 < n ? cues[i + 1].at_us : U;
        if (cues[i].n == 0 || (end != U && end <= from_us)) {
            continue;
        }
        int64_t got = next_subtitle(r, &s);
        if (got <= 0 || s.info[0] != cues[i].at_us) {
            fprintf(stderr, "reading from %lld: %lld at %lld in place of cue %d at %lld\n", (long long)from_us, (long long)got,
                    (long long)s.info[0], i, (long long)cues[i].at_us);
            exit(1);
        }
        check_subtitle(&s, &cues[i], end, w, h, dvd);
        pion_ffmpeg_free(s.data);
    }
    EQ(next_subtitle(r, &s), 0);
    EQ(next_subtitle(r, &s), 0); // the end stays the end
}

// Whole, and from before, at, within and after each cue.
static void check_reads(int64_t r, const cue_t *cues, int n, int w, int h, int dvd) {
    check_cues(r, cues, n, 0, w, h, dvd);
    for (int i = n - 1; i >= 0; i--) {
        static const int64_t by[] = {-20000, 0, 20000, 390000};
        for (int k = 0; k < 4; k++) {
            int64_t to = FFMAX(cues[i].at_us + by[k], 0);
            EQ(pion_ffmpeg_reader_seek(r, to), 0);
            check_cues(r, cues, n, to, w, h, dvd);
        }
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// As films have them: from the very start, two at once, one right after the other, a clear one between, the objects of
// before in another place, and a last one that nothing ends.
static const cue_t FILM[] = {
    {0, U, 2, {{4, 2, 30, 6, 0}, {10, 36, 45, 10, 1}}, 0},
    {400000, U, 1, {{8, 30, 48, 10, 0}}, 0},
    {800000, U, 0, {{0}}, 0},
    {1200000, U, 1, {{16, 20, 48, 10, 0}}, 1},
    {1600000, U, 1, {{2, 4, 20, 8, 0}}, 0},
};
enum { N_FILM = sizeof(FILM) / sizeof(FILM[0]) };

static void test_bitmaps_pgs(void) {
    char path[512];
    film_t f = {"matroska", AV_CODEC_ID_HDMV_PGS_SUBTITLE, W, H, FRAMES, 40000, 0, 0, 0, -1};
    make_film(at(path, "pic.mkv"), &f, FILM, N_FILM);
    check_reads(bitmap_reader(path, -1), FILM, N_FILM, W, H, 0);
    check_reads(bitmap_reader(path, 1), FILM, N_FILM, W, H, 0);
    // The film's clock starts at 3 s, for its subtitles as for its pictures.
    f.shift_us = 3000000;
    make_film(path, &f, FILM, N_FILM);
    check_reads(bitmap_reader(path, -1), FILM, N_FILM, W, H, 0);
    // By itself, in one packet for each segment: from its path, from memory and from a feed.
    bytes_t sup = sup_of(FILM, N_FILM, W, H);
    FILE *file = fopen(at(path, "pic.sup"), "wb");
    CHECK(file != NULL && fwrite(sup.data, 1, (size_t)sup.n, file) == (size_t)sup.n && fclose(file) == 0);
    check_reads(bitmap_reader(path, -1), FILM, N_FILM, W, H, 0);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    int64_t r = pion_ffmpeg_reader_open_bytes(sup.data, sup.n, cfg);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_bitmaps(r, -1, PION_FFMPEG_TRANSFER_SDR), 0);
    check_reads(r, FILM, N_FILM, W, H, 0);
    server_t v;
    pthread_t t;
    server(sup.data, sup.n, 100, 10000, &t, &v);
    r = pion_ffmpeg_reader_open_feed(v.feed, cfg);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_bitmaps(r, -1, PION_FFMPEG_TRANSFER_SDR), 0);
    check_reads(r, FILM, N_FILM, W, H, 0);
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_feed_close(v.feed), 0);
    free(sup.data);
    // Nobody shows a picture for that file, so the first subtitle keeps its time.
    static const cue_t late[] = {{5000000, U, 1, {{4, 2, 30, 6, 0}}, 0}, {6000000, U, 0, {{0}}, 0}};
    sup = sup_of(late, 2, 1920, 1080);
    r = pion_ffmpeg_reader_open_bytes(sup.data, sup.n, cfg);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_bitmaps(r, -1, PION_FFMPEG_TRANSFER_SDR), 0);
    subtitle_t s;
    CHECK(next_subtitle(r, &s) > 0);
    CHECK(s.info[0] == 5000000 && s.info[1] == 6000000 && s.info[2] == 1920 && s.info[3] == 1080);
    pion_ffmpeg_free(s.data);
    EQ(pion_ffmpeg_reader_close(r), 0);
    free(sup.data);
}

#if !WITH_TSAN
// Which stream it is, and what is refused.
static void test_bitmaps_choice(void) {
    char path[512];
    film_t f = {"matroska", AV_CODEC_ID_HDMV_PGS_SUBTITLE, W, H, 5, 40000, 0, 0, 1, -1};
    make_film(at(path, "pic.mkv"), &f, FILM, N_FILM);
    int64_t r = bitmap_reader(path, -1); // though the default is text
    check_cues(r, FILM, N_FILM, 0, W, H, 0);
    EQ(pion_ffmpeg_reader_bitmaps(r, -1, 0), PION_FFMPEG_E_BAD_ARG); // it has them already
    EQ(pion_ffmpeg_reader_close(r), 0);
    r = reader(path, 0, 0);
    subtitle_t s;
    EQ(next_subtitle(r, &s), PION_FFMPEG_E_BAD_ARG); // not opened for them
    EQ(pion_ffmpeg_reader_bitmaps(r, 0, 0), PION_FFMPEG_E_NO_BITMAPS);
    EQ(pion_ffmpeg_reader_bitmaps(r, 1, 0), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_reader_bitmaps(r, 9, 0), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_reader_bitmaps(r, -2, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_bitmaps(r, -1, 3), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_bitmap(r, NULL, s.info), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_bitmaps(r, 2, 0), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_reader_bitmaps(r, 2, 0), PION_FFMPEG_E_BAD_HANDLE);
    EQ(next_subtitle(r, &s), PION_FFMPEG_E_BAD_HANDLE);
    f.text = 2;
    make_film(path, &f, FILM, N_FILM);
    r = bitmap_reader(path, -1); // the default, though another one comes first
    check_cues(r, FILM, N_FILM, 0, W, H, 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    r = reader(at(path, "a.mkv"), 0, 0);
    EQ(pion_ffmpeg_reader_bitmaps(r, -1, 0), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_reader_close(r), 0);
    r = reader(path, 1, 0); // it reads pictures
    EQ(pion_ffmpeg_reader_bitmaps(r, -1, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// One that is on for minutes is found from its middle, as are those that need what came before them.
static void test_bitmaps_long(void) {
    static const cue_t cues[] = {
        {1000000, U, 1, {{4, 2, 30, 6, 0}}, 0},     {2000000, U, 2, {{4, 2, 30, 6, 0}, {10, 36, 45, 10, 1}}, 0},
        {150000000, U, 1, {{8, 30, 30, 6, 0}}, 1},  {151000000, U, 1, {{9, 30, 30, 6, 0}}, 1},
        {152000000, U, 0, {{0}}, 0},                {190000000, U, 1, {{8, 30, 48, 10, 0}}, 0},
        {191000000, U, 0, {{0}}, 0},
    };
    const int n = sizeof(cues) / sizeof(cues[0]);
    static const int64_t to[] = {149999999, 60000000, 150500000, 151500000, 170000000, 190500000, 195000000, 2000000, 1999999, 0};
    char path[512];
    const film_t f = {"matroska", AV_CODEC_ID_HDMV_PGS_SUBTITLE, W, H, 200, 1000000, 0, 0, 0, -1};
    make_film(at(path, "pic.mkv"), &f, cues, n);
    bytes_t sup = sup_of(cues, n, W, H);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    for (int alone = 0; alone < 2; alone++) {
        int64_t r = alone ? pion_ffmpeg_reader_open_bytes(sup.data, sup.n, cfg) : bitmap_reader(path, -1);
        CHECK(r > 0);
        if (alone) {
            EQ(pion_ffmpeg_reader_bitmaps(r, -1, 0), 0);
        }
        for (size_t i = 0; i < sizeof(to) / sizeof(to[0]); i++) {
            EQ(pion_ffmpeg_reader_seek(r, to[i]), 0);
            check_cues(r, cues, n, to[i], W, H, 0);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    free(sup.data);
}

static void test_bitmaps_dvd(void) {
    static const cue_t cues[] = {
        {0, 300000, 1, {{4, 2, 30, 6, 0}}, 0},
        {400000, 700000, 1, {{8, 30, 48, 10, 1}}, 0},
        {1200000, 2400000, 1, {{16, 20, 48, 10, 0}}, 0},
        {1600000, 1900000, 1, {{2, 4, 20, 8, 0}}, 0}, // before the last one is over
    };
    cue_t want[4];
    memcpy(want, cues, sizeof(cues));
    want[2].end_us = cues[3].at_us;
    char path[512];
    film_t f = {"matroska", AV_CODEC_ID_DVD_SUBTITLE, W, H, FRAMES, 40000, 0, 1, 0, -1};
    make_film(at(path, "pic.mkv"), &f, cues, 4);
    check_reads(bitmap_reader(path, -1), want, 4, W, H, 1);
    // A canvas that the subtitles name goes before the size of the pictures, which is asked when they name none.
    f.w = 720;
    f.h = 576;
    make_film(path, &f, cues, 4);
    check_reads(bitmap_reader(path, -1), want, 4, 720, 576, 1);
    f.named = 0;
    make_film(path, &f, cues, 4);
    check_reads(bitmap_reader(path, -1), want, 4, W, H, 1);
    // Without either nobody can say where they belong.
    f.pictures = 0;
    make_film(path, &f, cues, 4);
    int64_t r = bitmap_reader(path, -1);
    subtitle_t s;
    EQ(next_subtitle(r, &s), PION_FFMPEG_E_NO_CANVAS);
    // After a seek that failed nobody knows what would come, so nothing does until one succeeds.
    EQ(pion_ffmpeg_reader_seek(r, 500000), PION_FFMPEG_E_NO_CANVAS);
    for (int i = 0; i < 10; i++) {
        EQ(next_subtitle(r, &s), PION_FFMPEG_E_NO_CANVAS);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    // Explicit canvas_size (`-canvas_size`) supplies the size when neither the stream nor a video track says it,
    // and persists across seeks (bitmaps_reset).
    r = reader(path, 0, 0);
    EQ(pion_ffmpeg_reader_bitmaps_canvas(r, -1, 0, W, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_bitmaps_canvas(r, -1, 0, 0, H), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_bitmaps_canvas(r, -1, 0, -1, H), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_bitmaps_canvas(r, -1, 0, PION_FFMPEG_MAX_SIDE + 1, H), PION_FFMPEG_E_LIMIT);
    EQ(pion_ffmpeg_reader_bitmaps_canvas(r, -1, 0, W, H), 0);
    check_reads(r, want, 4, W, H, 1);
    // Explicit canvas_size also overrides a different size from the stream/video.
    f.pictures = FRAMES;
    f.named = 1;
    f.w = 720;
    f.h = 576;
    make_film(path, &f, cues, 4);
    r = reader(path, 0, 0);
    EQ(pion_ffmpeg_reader_bitmaps_canvas(r, -1, 0, 640, 480), 0);
    check_reads(r, want, 4, 640, 480, 1);
}

static void test_bitmaps_dvb(void) {
    char path[512];
    cue_t cues[N_FILM];
    memcpy(cues, FILM, sizeof(cues));
    cues[0].r[1].forced = 0; // it has none
    cue_t want[N_FILM];
    memcpy(want, cues, sizeof(cues)); // FFmpeg gives the regions of a page the other way round
    want[0].r[0] = cues[0].r[1];
    want[0].r[1] = cues[0].r[0];
    want[N_FILM - 1].end_us = cues[N_FILM - 1].at_us + 30000000; // the encoder says so
    const film_t f = {"mpegts", AV_CODEC_ID_DVB_SUBTITLE, 320, 240, 0, 40000, 0, 0, 0, -1};
    make_film(at(path, "pic.ts"), &f, cues, N_FILM);
    int64_t r = bitmap_reader(path, -1);
    check_cues(r, want, N_FILM, 0, 320, 240, 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    film_t m = f;
    m.format = "matroska";
    m.pictures = FRAMES;
    make_film(at(path, "pic.mkv"), &m, cues, N_FILM);
    check_reads(bitmap_reader(path, -1), want, N_FILM, 320, 240, 0);
}

// The index and the subtitles of a DVD in files of their own, whose times stay as they are.
static void test_bitmaps_idx(void) {
    static const cue_t cues[] = {{5000000, 5300000, 1, {{4, 2, 30, 6, 0}}, 0}, {8000000, 8700000, 1, {{8, 30, 48, 10, 0}}, 0}};
    char path[512], index[512];
    film_t f = {"vob", AV_CODEC_ID_DVD_SUBTITLE, W, H, 0, 0, 0, 1, 0, -1};
    make_film(at(path, "pic.sub"), &f, cues, 2);
    int64_t len = 0;
    uint8_t *data = slurp(path, &len);
    FILE *file = fopen(at(index, "pic.idx"), "wb");
    CHECK(file != NULL);
    fprintf(file, "# VobSub index file, v7 (do not modify this line!)\nsize: %dx%d\n", W, H);
    fprintf(file, "palette: 000000, 0000ff, 00ff00, ff0000, ffff00, ff00ff, 00ffff, ffffff, 808000, 8080ff, 800080, 80ff80, "
                  "008080, ff8080, 555555, aaaaaa\nid: en, index: 0\n");
    int n = 0;
    for (int64_t i = 0, pack = 0; i + 4 <= len; i++) {
        uint32_t code = AV_RB32(data + i);
        pack = code == 0x1BA ? i : pack;
        if (code == 0x1BD && n < 2) {
            fprintf(file, "timestamp: 00:00:%02d:000, filepos: %09llx\n", (int)(cues[n].at_us / 1000000), (long long)pack);
            n++;
        }
    }
    free(data);
    CHECK(fclose(file) == 0);
    EQ(n, 2);
    check_reads(bitmap_reader(index, -1), cues, 2, W, H, 1);
}

// A set that is damaged is an error, whichever way it is, and the ones after it still come.
static void test_bitmaps_damaged(void) {
    static const struct {
        const char *file, *format;
        enum AVCodecID id;
    } kinds[] = {{"pic.mkv", "matroska", AV_CODEC_ID_HDMV_PGS_SUBTITLE},
                 {"pic.mkv", "matroska", AV_CODEC_ID_DVD_SUBTITLE},
                 {"pic.mkv", "matroska", AV_CODEC_ID_DVB_SUBTITLE}};
    static const cue_t cues[] = {{0, 300000, 1, {{4, 2, 30, 6, 0}}, 0},
                                 {400000, 700000, 1, {{8, 30, 48, 10, 0}}, 0},
                                 {1200000, 1500000, 1, {{16, 20, 48, 10, 0}}, 0}};
    char path[512];
    for (int k = 0; k < 3; k++) {
        const film_t f = {"matroska", kinds[k].id, W, H, FRAMES, 40000, 0, 1, 0, 1};
        make_film(at(path, kinds[k].file), &f, cues, 3);
        int64_t r = bitmap_reader(path, -1);
        int good = 0, bad = 0;
        for (int i = 0; i < 10; i++) {
            subtitle_t s;
            int64_t n = next_subtitle(r, &s);
            if (n == 0) {
                break;
            }
            if (n < 0) {
                EQ(n, AVERROR_INVALIDDATA);
                bad++;
            } else {
                EQ(s.info[0], cues[good == 0 ? 0 : 2].at_us);
                good++;
            }
            pion_ffmpeg_free(s.data);
        }
        if (good != 2 || bad != 1) {
            fprintf(stderr, "kind %d: %d good, %d bad\n", k, good, bad);
        }
        CHECK(good == 2 && bad == 1);
        // A seek says so when that one would be on now, and what comes next still does; later it is no matter any more.
        subtitle_t s;
        for (int i = 0; i < 2; i++) {
            EQ(pion_ffmpeg_reader_seek(r, i == 0 ? 500000 : 1250000), i == 0 ? AVERROR_INVALIDDATA : 0);
            CHECK(next_subtitle(r, &s) > 0);
            if (i == 0 && k != 1) { // only a DVD's say when they end, so the first one is still on
                EQ(s.info[0], cues[0].at_us);
                pion_ffmpeg_free(s.data);
                CHECK(next_subtitle(r, &s) > 0);
            }
            EQ(s.info[0], cues[2].at_us);
            pion_ffmpeg_free(s.data);
            EQ(next_subtitle(r, &s), 0);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    // Cut anywhere, a file never gives fewer sets than it began without a word.
    bytes_t sup = sup_of(FILM, N_FILM, W, H), one = {0};
    int64_t ends[N_FILM + 1] = {0};
    for (int i = 0; i < N_FILM; i++) {
        put_pgs(&one, 1, &FILM[i], i, W, H);
        ends[i + 1] = one.n;
    }
    free(one.data);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    for (int64_t len = ends[1]; len <= sup.n; len++) {
        if (!takes(ASAN, (int)len, 7)) {
            continue;
        }
        int64_t r = pion_ffmpeg_reader_open_bytes(sup.data, len, cfg);
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_bitmaps(r, -1, 0), 0);
        int whole = 0, errors = 0;
        while (whole < N_FILM && ends[whole + 1] <= len) {
            whole++;
        }
        int64_t n = 1;
        int shown = 0;
        subtitle_t s;
        for (int i = 0; i < 20 && n != 0; i++) {
            n = next_subtitle(r, &s);
            errors += n < 0;
            shown += n > 0;
            pion_ffmpeg_free(s.data);
        }
        EQ(n, 0);
        EQ(shown, whole - (whole > 2)); // the third only clears
        // The ten bytes before a segment say nothing yet that could be missed.
        CHECK(errors == (len - ends[whole] > 10) || (errors == 0 && len - ends[whole] <= 13));
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    // Any byte may be wrong.
    unsigned seed = 1;
    uint8_t *data = malloc((size_t)sup.n);
    CHECK(data != NULL);
    for (int round = 0; round < 3000; round++) {
        memcpy(data, sup.data, (size_t)sup.n);
        for (int i = 0; i < 1 + round % 4; i++) {
            seed = seed * 1103515245 + 12345;
            data[(seed >> 8) % (unsigned)sup.n] = (uint8_t)(seed >> 3);
        }
        if (!takes(ASAN, round, 7)) {
            continue;
        }
        int64_t r = pion_ffmpeg_reader_open_bytes(data, sup.n, cfg);
        if (r > 0 && pion_ffmpeg_reader_bitmaps(r, -1, round % 3) == 0) {
            subtitle_t s;
            for (int i = 0; i < 10; i++) {
                int64_t n = next_subtitle(r, &s);
                pion_ffmpeg_free(s.data);
                if (n == 0) {
                    break;
                }
            }
            (void)pion_ffmpeg_reader_seek(r, 1300000);
            for (int i = 0; i < 20; i++) {
                int64_t n = next_subtitle(r, &s);
                pion_ffmpeg_free(s.data);
                if (n == 0) {
                    break;
                }
            }
        }
        if (r > 0) {
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
    }
    free(data);
    free(sup.data);
}

// Reads `path` or `sup` to its end, and tells what came: + for a subtitle, - for damage, which comes before the subtitle
// that was on by then, since that one waits for its end. Returns the end of the first subtitle.
static int64_t check_row(const char *what, const char *path, const bytes_t *sup, const char *want) {
    char row[32] = "";
    int64_t end = U;
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    int64_t r = sup == NULL ? bitmap_reader(path, -1) : pion_ffmpeg_reader_open_bytes(sup->data, sup->n, cfg);
    CHECK(r > 0);
    if (sup != NULL) {
        EQ(pion_ffmpeg_reader_bitmaps(r, -1, 0), 0);
    }
    for (int i = 0; i < 30; i++) {
        subtitle_t s;
        int64_t n = next_subtitle(r, &s);
        pion_ffmpeg_free(s.data);
        if (n == 0) {
            break;
        }
        CHECK(n > 0 || n == AVERROR_INVALIDDATA);
        end = n > 0 && strchr(row, '+') == NULL ? s.info[1] : end;
        row[i] = n > 0 ? '+' : '-';
    }
    if (strcmp(row, want) != 0) {
        fprintf(stderr, "%s: %s, not %s\n", what, row, want);
        CHECK(0);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    return end;
}

// Damage that FFmpeg's decoders say nothing of, and what only looks like it.
static void test_bitmaps_silent(void) {
    static const cue_t cues[] = {{0, 300000, 1, {{4, 2, 30, 6, 0}}, 0},
                                 {400000, 700000, 1, {{8, 30, 48, 10, 0}}, 0},
                                 {1200000, 1500000, 1, {{16, 20, 48, 10, 0}}, 0}};
    // Four bytes of picture, then what to do with it: palette, alpha, place, but not where the picture lies.
    static const uint8_t no_picture[] = {0, 28, 0, 8, 0, 0, 0, 0, 0, 0, 0, 8, 0x03, 0x32, 0x10, 0x04, 0xFF, 0xFF,
                                         0x05, 0, 0, 15, 0, 0, 7, 0x01, 0xFF, 0xFF};
    // One of 16 x 8 that is whole, but transparent: then there is nothing to miss.
    static const uint8_t clear[] = {0, 36, 0, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 12, 0x03, 0x32, 0x10, 0x04, 0, 0,
                                    0x05, 0, 0, 15, 0, 0, 7, 0x06, 0, 4, 0, 4, 0x01, 0xFF};
    // The same without a word on how opaque it is, which it is not then.
    static const uint8_t unsaid[] = {0, 33, 0, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 12, 0x03, 0x32, 0x10,
                                     0x05, 0, 0, 15, 0, 0, 7, 0x06, 0, 4, 0, 4, 0x01, 0xFF};
    // That is said behind a command that FFmpeg stops at, so nobody knows.
    static const uint8_t parts[] = {0, 43, 0, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 12, 0x03, 0x32, 0x10, 0x05, 0, 0,
                                    15, 0, 0, 7, 0x06, 0, 4, 0, 4, 0x07, 0, 6, 0, 0, 0, 0, 0x04, 0xFF, 0xFF, 0x01, 0xFF};
    static const uint8_t bad_command[] = {0, 20, 0, 6, 0, 0, 0, 0, 0, 6, 0x09, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t place_only[] = {0, 24, 0, 6, 0, 0, 0, 0, 0, 6, 0x01, 0x05, 0, 0, 15, 0, 0, 7, 0xFF, 0, 0, 0, 0, 0};
    static const uint8_t cut_commands[] = {0, 12, 0, 10, 0, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t no_command[] = {0, 14, 0, 4, 0, 0, 0, 4, 0xFF, 0, 0, 0, 0, 0};
    // Opaque, and byte 30 on looks like one that is 30 bytes long.
    static const uint8_t pieces[] = {0, 60, 0, 36, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                     0, 30, 0, 0, 0, 0, 0, 0, 0, 36, 0x03, 0x32, 0x10, 0x04, 0xFF, 0xFF, 0x05, 0, 0, 15, 0, 0, 7,
                                     0x06, 0, 4, 0, 4, 0x01, 0xFF};
    // A page with one region, and that region; then without what tells a segment, and an empty page with more behind it.
    static const uint8_t half_page[] = {0x0F, 0x10, 0, 1, 0, 8, 2, 0x18, 0, 0, 0, 16, 0, 16,
                                        0x0F, 0x11, 0, 1, 0, 10, 0, 0, 0, 16, 0, 8, 0x4C, 0, 0, 0x30};
    static const uint8_t no_sync[] = {0x0F, 0x10, 0, 1, 0, 8, 2, 0x18, 0, 0, 0, 16, 0, 16,
                                      0x0E, 0x11, 0, 1, 0, 10, 0, 0, 0, 16, 0, 8, 0x4C, 0, 0, 0x30};
    static const uint8_t rubbish[] = {0x0F, 0x10, 0, 1, 0, 2, 2, 0x18, 0x0F, 0x80, 0, 1, 0, 0, 0x42, 0x43, 0x44};
    static const uint8_t stuffed[] = {0x0F, 0x10, 0, 1, 0, 2, 2, 0x18, 0x0F, 0x80, 0, 1, 0, 0, 0xFF, 0xFF, 0xFF};
    static const uint8_t endless[] = {0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 10, 0, 0, 0, 0};
    // It says that 60000 bytes come. Those of the next one are fewer than what is missing.
    static const uint8_t no_rest[] = {0xEA, 0x60, 0, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    // Old streams end a subtitle with this, and no more comes.
    static const uint8_t no_regions[] = {0x0F, 0x10, 0, 1, 0, 2, 2, 0x18};
    // The size of the canvas, then the cut beginning of a page.
    static const uint8_t cut_page[] = {0x0F, 0x14, 0, 1, 0, 5, 0, 0, W - 1, 0, H - 1, 0x0F, 0x10, 0, 1, 0, 9, 5};
    static const struct {
        const char *what, *want;
        enum AVCodecID id;
        int at, size;
        const uint8_t *with;
        int split, less;
    } kinds[] = {{"no picture", "-++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(no_picture), no_picture, 0, 0},
                 {"transparent", "++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(clear), clear, 0, 0},
                 {"transparent in pieces", "++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(clear), clear, 20, 0},
                 {"transparent unsaid", "++", AV_CODEC_ID_DVD_SUBTITLE, 1, sizeof(unsaid), unsaid, 0, 0},
                 {"transparent in parts", "-++", AV_CODEC_ID_DVD_SUBTITLE, 1, sizeof(parts), parts, 0, 0},
                 {"bad command", "-++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(bad_command), bad_command, 0, 0},
                 {"place only", "-++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(place_only), place_only, 0, 0},
                 {"cut commands", "-++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(cut_commands), cut_commands, 0, 0},
                 {"no command", "-++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(no_command), no_command, 0, 0},
                 {"pieces", "+++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(pieces), pieces, 30, 0},
                 {"endless", "-++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(endless), endless, 0, 0},
                 {"no rest", "-++", AV_CODEC_ID_DVD_SUBTITLE, 2, sizeof(no_rest), no_rest, 0, 0},
                 {"no regions", "++", AV_CODEC_ID_DVB_SUBTITLE, 2, sizeof(no_regions), no_regions, 0, 0},
                 {"half a page", "-++", AV_CODEC_ID_DVB_SUBTITLE, 2, sizeof(half_page), half_page, 0, 0},
                 {"half a page last", "+-+", AV_CODEC_ID_DVB_SUBTITLE, 3, sizeof(half_page), half_page, 0, 0},
                 {"a segment with no start", "-++", AV_CODEC_ID_DVB_SUBTITLE, 2, sizeof(no_sync), no_sync, 0, 0},
                 {"rubbish", "-++", AV_CODEC_ID_DVB_SUBTITLE, 2, sizeof(rubbish), rubbish, 0, 0},
                 {"stuffed", "++", AV_CODEC_ID_DVB_SUBTITLE, 2, sizeof(stuffed), stuffed, 0, 0},
                 {"old streams without ends", "+++", AV_CODEC_ID_DVB_SUBTITLE, 1, 0, NULL, 0, -6},
                 // FFmpeg writes it and the next one as one packet, so nobody knows the time of that any more.
                 {"a set without its end", "-+", AV_CODEC_ID_HDMV_PGS_SUBTITLE, 2, 0, NULL, 0, 3},
                 {"cut page", "-++", AV_CODEC_ID_DVB_SUBTITLE, 1, sizeof(cut_page), cut_page, 0, 0},
                 {"cut head", "-++", AV_CODEC_ID_DVB_SUBTITLE, 1, sizeof(cut_page) - 2, cut_page, 0, 0}};
    char path[512];
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        film_t f = {"matroska", kinds[k].id, W, H, FRAMES, 40000, 0, 1, 0, -1};
        SWAP.at = kinds[k].at;
        SWAP.size = kinds[k].size;
        SWAP.with = kinds[k].with;
        SWAP.split = kinds[k].split;
        SWAP.less = kinds[k].less;
        make_film(at(path, "pic.mkv"), &f, cues, 3);
        memset(&SWAP, 0, sizeof(SWAP));
        check_row(kinds[k].what, path, NULL, kinds[k].want);
    }
    // Of a set in several packets the rest is passed over once one of them is damaged.
    film_t pgs = {"matroska", AV_CODEC_ID_HDMV_PGS_SUBTITLE, W, H, FRAMES, 40000, 0, 1, 0, -1};
    static const cue_t sets[] = {{0, U, 1, {{4, 2, 30, 6, 0}}, 0},
                                 {400000, U, 1, {{8, 30, 48, 10, 0}}, 0},
                                 {1200000, U, 1, {{16, 20, 48, 10, 0}}, 0}};
    SWAP.cut = 2;
    make_film(at(path, "pic.mkv"), &pgs, sets, 3);
    SWAP.cut = 0;
    EQ(check_row("cut packet", path, NULL, "-++"), 1200000);
    CHECK(unlink(path) == 0);
    // One of which nothing is to be seen only ends the last one.
    static const cue_t row[] = {{0, U, 1, {{4, 2, 30, 6, 0}}, 0},        {400000, U, 1, {{8, 30, 48, 10, 0}}, 2},
                                {800000, U, 1, {{16, 20, 48, 10, 0}}, 0}, {1200000, U, 0, {{0}}, 0}};
    bytes_t sup = sup_of(row, 4, W, H), first = sup_of(row, 1, W, H);
    check_row("transparent", NULL, &sup, "++");
    // Of a set with a damaged object nothing comes, though the rest of it is whole.
    int64_t at_object = first.n;
    while (sup.data[at_object + 10] != 0x15) {
        at_object += 13 + AV_RB16(sup.data + at_object + 11);
    }
    sup.data[at_object + 13 + 4] = 0xFF; // it says it is far longer
    EQ(check_row("damaged object", NULL, &sup, "-++"), 800000); // so the first one stays on until the third
    free(sup.data);
    free(first.data);
    // One that ends in the middle of the next.
    sup = sup_of(sets, 3, W, H);
    first = sup_of(sets, 1, W, H);
    bytes_t both = {0};
    put(&both, sup.data, first.n - 13);
    put(&both, sup.data + first.n, sup.n - first.n);
    check_row("a set without its end in a file", NULL, &both, "-++");
    free(both.data);
    free(sup.data);
    free(first.data);
    // A file that begins with one that refers to what was before: nobody can show that, and it is no damage.
    static const cue_t late[] = {{0, U, 1, {{4, 2, 30, 6, 0}}, 1}, {400000, U, 1, {{8, 30, 48, 10, 0}}, 0}, {800000, U, 0, {{0}}, 0}};
    sup = sup_of(late, 3, W, H);
    check_row("begins in the middle", NULL, &sup, "+");
    free(sup.data);
    // Times that go back.
    static const cue_t back[] = {{5000000, U, 1, {{4, 2, 30, 6, 0}}, 0}, {3000000, U, 1, {{8, 30, 48, 10, 0}}, 0},
                                 {8000000, U, 0, {{0}}, 0}};
    sup = sup_of(back, 3, W, H);
    check_row("times that go back", NULL, &sup, "-+");
    free(sup.data);
}
#endif // !WITH_TSAN

typedef struct search {
    int64_t handle, got;
    int began;
} search_t;

static void *search(void *arg) {
    search_t *x = arg;
    subtitle_t s;
    __atomic_store_n(&x->began, 1, __ATOMIC_SEQ_CST);
    x->got = next_subtitle(x->handle, &s);
    return NULL;
}

// A `close` does not wait until a search of the whole file is over.
static void test_bitmaps_cancel(void) {
    enum { SETS = 100000 };
    cue_t c = {0, U, 0, {{0}}, 0};
    bytes_t sup = {0};
    for (int i = 0; i < SETS; i++) {
        c.at_us = i * INT64_C(1000);
        put_pgs(&sup, 1, &c, i & 0xFFFF, W, H);
    }
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    int canceled = 0;
    for (int i = 0; i < 6 && (ALONE || i < 2 || canceled == 0); i++) { // a third for each build, and one that counts
        search_t x = {pion_ffmpeg_reader_open_bytes(sup.data, sup.n, cfg), 0, 0};
        CHECK(x.handle > 0);
        EQ(pion_ffmpeg_reader_bitmaps(x.handle, -1, 0), 0);
        pthread_t t;
        CHECK(pthread_create(&t, NULL, search, &x) == 0);
        while (!__atomic_load_n(&x.began, __ATOMIC_SEQ_CST)) {
            sleep_ms(1);
        }
        sleep_ms(3);
        EQ(pion_ffmpeg_reader_close(x.handle), 0);
        pthread_join(t, NULL);
        CHECK(x.got == 0 || x.got == PION_FFMPEG_E_BAD_HANDLE);
        canceled += x.got != 0;
    }
    free(sup.data);
    CHECK(canceled >= (ALONE ? 3 : 1)); // the search may not have begun yet, or be over, on a busy machine
}

#if !WITH_TSAN
// What `s` leaves of the grey `under`.
static int over(const uint8_t *p, int c, int under) { return (p[c] * p[3] + under * (255 - p[3]) + 127) / 255; }

static const int64_t TWO_VIDEOS[] = {2, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0,
                                     PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};

// Burns the subtitles of `path` into its pictures, the way the README says, and checks every pixel of every picture.
static void burn(const char *path, const cue_t *cues, int n, int64_t from_us, int passes) {
    static uint8_t want[W * H * 4];
    int64_t v = reader(path, 1, 0), r = bitmap_reader(path, -1), info[9];
    int64_t f = graph(passes ? "[sub]null[same];[in][same]overlay=format=gbrp:eof_action=pass" : "[in][sub]overlay=format=gbrp",
                      "in\0sub", 7, TWO_VIDEOS);
    CHECK(v > 0 && f > 0);
    if (from_us > 0) {
        EQ(pion_ffmpeg_reader_seek(v, from_us), 0);
        EQ(pion_ffmpeg_reader_seek(r, from_us), 0);
    }
    subtitle_t s[8] = {0};
    int got = 0, pictures = 0, over_yet = 0;
    for (;;) {
        uint8_t *out = NULL;
        int64_t size = pion_ffmpeg_filter_next(f, &out, info);
        if (size > 0) {
            EQ(size, sizeof(want));
            const int frame = (int)(info[1] / 40000);
            EQ(info[1], from_us + pictures * 40000);
            paint(want, frame);
            for (int i = 0; i < n; i++) { // which one is on is asked of the cues, not of what was read
                int64_t end = cues[i].end_us != U ? cues[i].end_us : i + 1 < n ? cues[i + 1].at_us : INT64_MAX;
                if (cues[i].n == 0 || info[1] < cues[i].at_us || info[1] >= end) {
                    continue;
                }
                const subtitle_t *on = NULL;
                for (int k = 0; k < got; k++) {
                    on = s[k].info[0] == cues[i].at_us ? &s[k] : on;
                }
                CHECK(on != NULL);
                for (int k = 0; k < cues[i].n; k++) {
                    const place_t p = cues[i].r[k];
                    const uint8_t *from = pixels_of(on, k);
                    for (int y = 0; y < p.h; y++) {
                        for (int x = 0; x < p.w; x++, from += 4) {
                            uint8_t *to = want + ((p.y + y) * W + p.x + x) * 4;
                            for (int c = 0; c < 3; c++) {
                                to[c] = (uint8_t)over(from, c, to[c]);
                            }
                        }
                    }
                }
            }
            for (int i = 0; i < W * H * 4; i++) {
                if (!near(out[i], want[i], 1)) {
                    fprintf(stderr, "picture %d, pixel %d,%d: %d, not %d\n", frame, i / 4 % W, i / 4 / W, out[i], want[i]);
                    exit(1);
                }
            }
            pion_ffmpeg_free(out);
            pictures++;
            continue;
        }
        EQ(size, 0);
        if (info[0] == 0) {
            break;
        }
        if (info[1] == 0) {
            size = pion_ffmpeg_reader_next(v, &out, info);
            CHECK(size >= 0);
            if (size > 0) {
                EQ(pion_ffmpeg_filter_video(f, 0, out, size, W, H, info[1]), 1);
            } else {
                EQ(pion_ffmpeg_filter_end(f, 0), 0);
            }
            pion_ffmpeg_free(out);
            continue;
        }
        CHECK(!over_yet && got < 8);
        subtitle_t *t = &s[got];
        if (next_subtitle(r, t) > 0) {
            CHECK(pion_ffmpeg_filter_bitmap(f, 1, t->data, t->size, (int32_t)t->info[4], (int32_t)t->info[2], (int32_t)t->info[3],
                                            t->info[0], t->info[1]) >= 0);
            got++;
        } else {
            EQ(t->size, 0);
            EQ(pion_ffmpeg_filter_end(f, 1), 0);
            over_yet = 1;
        }
    }
    EQ(pictures, FRAMES - from_us / 40000);
    for (int i = 0; i < got; i++) {
        pion_ffmpeg_free(s[i].data);
    }
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_reader_close(v), 0);
}

static void test_bitmaps_burnt(void) {
    char path[512];
    film_t f = {"matroska", AV_CODEC_ID_HDMV_PGS_SUBTITLE, W, H, FRAMES, 40000, 0, 0, 0, -1};
    make_film(at(path, "pic.mkv"), &f, FILM, N_FILM);
    for (int from = 0; from < FRAMES; from += 7) {
        if (!takes(PLAIN, from / 7, 3)) {
            continue;
        }
        burn(path, FILM, N_FILM, from * 40000, from % 2);
    }
    // The last one ends by itself, before the film does.
    static const cue_t ends[] = {{200000, U, 1, {{4, 2, 30, 6, 0}}, 0}, {1000000, U, 0, {{0}}, 0}};
    make_film(path, &f, ends, 2);
    burn(path, ends, 2, 0, 0);
    // It ends after the film, and one comes later still: `eof_action=pass` keeps the film as long as it is.
    static const cue_t late[] = {{200000, U, 1, {{4, 2, 30, 6, 0}}, 0}, {9000000, U, 1, {{8, 30, 48, 10, 0}}, 0}};
    make_film(path, &f, late, 2);
    burn(path, late, 2, 0, 1);
    make_film(path, &f, late, 1);
    burn(path, late, 1, 0, 1);

    // What a filter refuses, and what lies outside the canvas.
    struct {
        int64_t cells[5];
        uint8_t rgba[4 * 4 * 4], more[4];
    } one = {{-2, 46, 4, 4, 0}, {0}, {0}};
    memset(one.rgba, 255, sizeof(one.rgba));
    const int64_t size = sizeof(one.cells) + sizeof(one.rgba);
    const uint8_t *p = (const uint8_t *)&one;
    int64_t g = graph("format=gbrap", NAMES("in"), ONE_VIDEO), info[9];
    CHECK(g > 0);
    EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size - 1, 1, W, H, 0, U), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size + 4, 1, W, H, 0, U), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size, 2, W, H, 0, U), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size, 0, W, H, 0, U), PION_FFMPEG_E_BAD_ARG);
    static const int64_t huge[5] = {0, 0, INT64_C(1) << 31, INT64_C(1) << 31, 0}; // 2^64 bytes, which is 0
    EQ(pion_ffmpeg_filter_bitmap(g, 0, (const uint8_t *)huge, sizeof(huge), 1, W, H, 0, U), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_bitmap(g, 0, NULL, 0, 1, W, H, 0, U), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size, 1, W + 1, H, 0, U), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_bitmap(g, 1, p, size, 1, W, H, 0, U), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size, 1, W, H, 5, 5), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size, 1, W, H, INT64_MAX, U), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_bitmap(g + 1, 0, p, size, 1, W, H, 0, U), PION_FFMPEG_E_BAD_HANDLE);
    static const int64_t wrong[][2] = {{0, INT64_MIN}, {1, INT64_MAX}, {2, 0}, {2, -4}, {3, INT64_MAX / 2}, {2, INT64_C(1) << 40}};
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        int64_t kept = one.cells[wrong[i][0]];
        one.cells[wrong[i][0]] = wrong[i][1];
        EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size, 1, W, H, 0, U), PION_FFMPEG_E_BAD_ARG);
        one.cells[wrong[i][0]] = kept;
    }
    EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size, 1, W, H, 0, 500000), 1);
    EQ(pion_ffmpeg_filter_end(g, 0), 0);
    for (int i = 0; i < 2; i++) { // it, and the empty one that ends it
        uint8_t *out = NULL;
        EQ(pion_ffmpeg_filter_next(g, &out, info), W * H * 4);
        EQ(info[1], i * 500000);
        int seen = 0;
        for (int k = 0; k < W * H; k++) {
            seen += out[4 * k + 3] != 0;
            CHECK((out[4 * k + 3] != 0) == (i == 0 && k % W < 2 && k / W >= 46));
        }
        EQ(seen, i == 0 ? 4 : 0);
        pion_ffmpeg_free(out);
    }
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_filter_next(g, &out, info), 0);
    EQ(info[0], 0);
    EQ(pion_ffmpeg_filter_bitmap(g, 0, p, size, 1, W, H, 600000, U), 0); // ended
    EQ(pion_ffmpeg_filter_close(g), 0);
}

// In a film with HDR white is as bright as it is there (203 cd/m2), not as bright as the film gets; the colours are those
// of BT.2020. The numbers are worked out apart from the code: BT.2100 for the curves, BT.2087 for the primaries.
static void test_bitmaps_hdr(void) {
    static const int want[2][3][3] = {{{148, 148, 148}, {136, 83, 56}, {74, 50, 145}}, {{191, 191, 191}, {180, 68, 33}, {59, 30, 207}}};
    char path[512];
    const film_t f = {"matroska", AV_CODEC_ID_HDMV_PGS_SUBTITLE, W, H, 5, 40000, 0, 0, 0, -1};
    make_film(at(path, "pic.mkv"), &f, FILM, N_FILM);
    for (int transfer = PION_FFMPEG_TRANSFER_PQ; transfer <= PION_FFMPEG_TRANSFER_HLG; transfer++) {
        int64_t r = reader(path, 0, 0);
        EQ(pion_ffmpeg_reader_bitmaps(r, -1, transfer), 0);
        subtitle_t s;
        CHECK(next_subtitle(r, &s) > 0);
        const place_t p = place_of(&s, 0);
        for (int k = 0; k < 3; k++) {
            const uint8_t *c = pixels_of(&s, 0) + (p.w + k * p.w / 3 + 2) * 4;
            for (int i = 0; i < 3; i++) {
                CHECK(near(c[i], want[transfer - 1][k][i], 1));
            }
            EQ(c[3], PAINTS[k + 1] >> 24);
        }
        pion_ffmpeg_free(s.data);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
}

// The first picture of `path` as it is stored: 10 bits, 4:2:0.
static AVFrame *stored(const char *path) {
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    EQ(avformat_open_input(&in, path, NULL, NULL), 0);
    AVCodecContext *c = avcodec_alloc_context3(avcodec_find_decoder(in->streams[0]->codecpar->codec_id));
    CHECK(pkt != NULL && f != NULL && c != NULL && avcodec_parameters_to_context(c, in->streams[0]->codecpar) >= 0);
    EQ(avcodec_open2(c, NULL, NULL), 0);
    EQ(av_read_frame(in, pkt), 0);
    EQ(avcodec_send_packet(c, pkt), 0);
    EQ(avcodec_receive_frame(c, f), 0);
    EQ(f->format, AV_PIX_FMT_YUV420P10LE);
    avcodec_free_context(&c);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    return f;
}

// The rest of an HDR film stays as it was when subtitles are burnt in: by at most 1 of the 1024 steps, against the same
// film read and written without them. Of an overlay with fewer than 4:4:4 that is not true at the edges of colours, and
// FFmpeg before 6.1 has none for 10 bits, so there it is only measured.
static void test_bitmaps_deep(void) {
    enum { SIZE = W * H * 8 };
    static uint16_t film[W * H * 4];
    static const int64_t cfg[] = {2, 1, 0, PION_FFMPEG_WIDE_PICTURES, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 1,
                                  PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    const int64_t wcfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0, 0, 0, 1, PION_FFMPEG_TRANSFER_PQ};
    const int has_444 = LIBAVFILTER_VERSION_INT >= AV_VERSION_INT(9, 12, 100);
    char path[512], deep[2][512];
    int64_t info[9];
    // Hard edges of strong colours, soft light and noise, as it comes out of a file with 4:2:0.
    unsigned seed = 7;
    for (int i = 0; i < W * H * 4; i++) {
        seed = seed * 1103515245 + 12345;
        int x = i / 4 % W, y = i / 4 / W, c = i % 4;
        film[i] = (uint16_t)(c == 3 ? 65535 : 9000 + 500 * x + ((x / 8 + y / 8) % 3 == c ? 15000 : 0) + (seed >> 16) % 600);
    }
    for (int i = 0; i < 2; i++) { // the first pass only makes it one with 4:2:0
        const uint8_t *from = (const uint8_t *)film;
        uint8_t *out = NULL;
        int64_t r = 0;
        if (i == 1) {
            const int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1};
            r = pion_ffmpeg_reader_open(deep[0], (int64_t)strlen(deep[0]), rcfg);
            CHECK(r > 0);
            EQ(pion_ffmpeg_reader_next(r, &out, info), SIZE);
            memcpy(film, out, SIZE);
            pion_ffmpeg_free(out);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        int64_t w = writer(at(deep[i], i == 0 ? "plain.mkv" : "again.mkv"), NAMES("matroska\0\0ffv1\0yuv420p10le\0"), wcfg);
        CHECK(w > 0);
        EQ(pion_ffmpeg_writer_video(w, from, SIZE, -1), 1);
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
    }
    const film_t f = {"matroska", AV_CODEC_ID_HDMV_PGS_SUBTITLE, W, H, 5, 40000, 0, 0, 0, -1};
    make_film(at(path, "pic.mkv"), &f, FILM, N_FILM);
    int64_t r = reader(path, 0, 0);
    EQ(pion_ffmpeg_reader_bitmaps(r, -1, PION_FFMPEG_TRANSFER_PQ), 0);
    subtitle_t s;
    CHECK(next_subtitle(r, &s) > 0);
    int64_t g = graph(has_444 ? "[in][sub]overlay=format=yuv444p10" : "[in][sub]overlay=format=yuv422p10", "in\0sub", 7, cfg);
    CHECK(g > 0);
    EQ(pion_ffmpeg_filter_video(g, 0, (const uint8_t *)film, SIZE, W, H, 0), 1);
    EQ(pion_ffmpeg_filter_bitmap(g, 1, s.data, s.size, 2, W, H, s.info[0], s.info[1]), 1);
    EQ(pion_ffmpeg_filter_end(g, 0), 0);
    EQ(pion_ffmpeg_filter_end(g, 1), 0);
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_filter_next(g, &out, info), SIZE);
    char burnt[512];
    int64_t w = writer(at(burnt, "burnt.mkv"), NAMES("matroska\0\0ffv1\0yuv420p10le\0"), wcfg);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_video(w, out, SIZE, -1), 1);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    pion_ffmpeg_free(out);
    pion_ffmpeg_free(s.data);
    EQ(pion_ffmpeg_filter_close(g), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    AVFrame *is = stored(burnt), *was = stored(deep[1]);
    int most = 0, inside = 0;
    for (int k = 0; k < 3; k++) {
        const int half = k > 0, m = 4; // what a scaler mixes in from beyond the edge
        for (int y = 0; y < H >> half; y++) {
            for (int x = 0; x < W >> half; x++) {
                int off = abs(AV_RL16(is->data[k] + y * is->linesize[k] + 2 * x) - AV_RL16(was->data[k] + y * was->linesize[k] + 2 * x));
                int under = 0;
                for (int i = 0; i < FILM[0].n; i++) {
                    const place_t p = FILM[0].r[i];
                    int px = x << half, py = y << half;
                    under |= px >= p.x - m && px < p.x + p.w + m && py >= p.y - m && py < p.y + p.h + m;
                }
                most = under ? most : FFMAX(most, off);
                inside = under ? FFMAX(inside, off) : inside;
            }
        }
    }
    av_frame_free(&is);
    av_frame_free(&was);
    if (has_444) {
        CHECK(most <= 1);
    }
    printf("a 10-bit film beside the subtitles burnt in: %d of 1024 off at most%s\n", most, has_444 ? "" : " (no 4:4:4 here)");
    CHECK(inside > 100);
    CHECK(unlink(burnt) == 0 && unlink(deep[0]) == 0 && unlink(deep[1]) == 0);
}
#endif // !WITH_TSAN

static void *race_subtitles(void *arg) {
    race_t *x = arg;
    for (int i = 0; i < 100000; i++) {
        subtitle_t s;
        int64_t n = next_subtitle(x->handle, &s);
        pion_ffmpeg_free(s.data);
        int32_t st = n == 0 ? pion_ffmpeg_reader_seek(x->handle, (i % 5) * 400000) : 0;
        if (n == PION_FFMPEG_E_BAD_HANDLE || st == PION_FFMPEG_E_BAD_HANDLE) {
            return NULL;
        }
        if (n < 0 || st < 0) {
            __atomic_store_n(&x->bad, 1, __ATOMIC_SEQ_CST);
        }
    }
    return NULL;
}

static void test_bitmaps_race(void) {
    char path[512];
    const film_t f = {"matroska", AV_CODEC_ID_HDMV_PGS_SUBTITLE, W, H, FRAMES, 40000, 0, 0, 0, -1};
    make_film(at(path, "pic.mkv"), &f, FILM, N_FILM);
    for (int round = 0; round < 9; round++) {
        if (!has_try(round)) {
            continue;
        }
        race_t x = {bitmap_reader(path, -1), 0};
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            CHECK(pthread_create(&t[i], NULL, race_subtitles, &x) == 0);
        }
        sleep_ms(round);
        EQ(pion_ffmpeg_reader_close(x.handle), 0);
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
        EQ(x.bad, 0);
    }
}

// A slim build of FFmpeg may lack what these files need.
static int has_bitmaps(void) {
    static const enum AVCodecID ids[] = {AV_CODEC_ID_HDMV_PGS_SUBTITLE, AV_CODEC_ID_DVD_SUBTITLE, AV_CODEC_ID_DVB_SUBTITLE};
    static const char *const files[] = {"sup", "vobsub"};
    for (int i = 0; i < 3; i++) {
        if (avcodec_find_decoder(ids[i]) == NULL || (i > 0 && avcodec_find_encoder(ids[i]) == NULL)) {
            printf("skipped: subtitles that are pictures, no %s\n", avcodec_get_name(ids[i]));
            return 0;
        }
    }
    for (int i = 0; i < 2; i++) {
        if (av_find_input_format(files[i]) == NULL) {
            printf("skipped: subtitles that are pictures, no %s\n", files[i]);
            return 0;
        }
    }
    if (av_guess_format("vob", NULL, NULL) == NULL) {
        printf("skipped: subtitles that are pictures, no vob\n");
        return 0;
    }
    return 1;
}

static void test_bitmaps(void) {
    static const test_t all[] = {
        {test_bitmaps_pgs, "PGS", 0},
#if !WITH_TSAN
        {test_bitmaps_choice, "which stream", ONE_THREAD},
        {test_bitmaps_long, "seeks in a long film", ONE_THREAD},
        {test_bitmaps_dvd, "DVD", ONE_THREAD},
        {test_bitmaps_dvb, "DVB", ONE_THREAD},
        {test_bitmaps_idx, "an .idx with its .sub", ONE_THREAD},
        {test_bitmaps_damaged, "damaged and cut off", ONE_THREAD},
        {test_bitmaps_silent, "damage that FFmpeg says nothing of", ONE_THREAD},
#endif
        {test_bitmaps_cancel, "closed at work", 0},
#if !WITH_TSAN
        {test_bitmaps_burnt, "burnt in", ONE_THREAD},
        {test_bitmaps_hdr, "on HDR", ONE_THREAD},
        {test_bitmaps_deep, "on a film of 10 bits", ONE_THREAD},
#endif
        {test_bitmaps_race, "from several threads", 0},
    };
    if (!has_bitmaps()) {
        return;
    }
    run_tests(all, (int)(sizeof(all) / sizeof(all[0])), NULL);
}
#undef U
