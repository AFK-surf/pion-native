// Standalone C11 test of `pion_ffmpeg.c` with encoders every FFmpeg build has (ffv1, mpeg4, mpeg2video,
// aac, mp2, pcm_s16le). It makes its own media in a fresh temporary directory and removes it.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE // mkdtemp under -std=c11, and RTLD_NEXT
#endif

#include "pion_ffmpeg.h"
#include "pion_ffmpeg_build.h"
#include "pion_ffmpeg_check_test.h"
#include "pion_ffmpeg_share_test.h"

#include <errno.h>
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/base64.h>
#include <libavutil/crc.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/parseutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/sha.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include <dirent.h>
#if defined(__GLIBC__)
#include <dlfcn.h>
#endif
#include <math.h>
#include <pthread.h>
#if defined(__GLIBC__)
#include <sched.h>
#endif
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <time.h>
#include <unistd.h>

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#define rmdir _rmdir
#define chdir _chdir
#define getcwd _getcwd
static int make_dir(char *path) { return _mkdir(path); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
static int make_dir(char *path) { return mkdtemp(path) != NULL ? 0 : -1; }
#endif

// FFmpeg's threads look like races to a sanitizer that did not see FFmpeg being built. The plain build beside it does
// without them as well, so that it can tell what a test marked ONE_THREAD starts; the third build has them.
enum { THREADS = WITH_TSAN || (!ALONE && !WITH_ASAN) ? 1 : 4 };

// Whether this build tries something with `several` of FFmpeg's threads, or with one. Side by side each has its own way.
static int has_threads(int several) { return several ? THREADS > 1 : ALONE || THREADS == 1; }

// `takes(PLAIN, i, n)` for what is tried with THREADS. The plain build of three has only one, so ASan has all of it too.
static int takes_threads(int i, int n) { return has_threads(1) || takes(PLAIN, i, n); }

// A test always runs, unless it says otherwise.
#define ONE_THREAD 1  // no second thread is there with THREADS = 1, not one of FFmpeg's either: nothing for ThreadSanitizer
#define MAKES_FILES 2 // others read what it leaves behind, so every part has it
#define HEAVY       4 // long-running tests claimed first across parallel parts (LPT)
#define MAY_WAIT    8 // a mistake in what it tests waits for ever: it has a minute, rather than what CI gives them all
typedef struct {
    void (*run)(void);
    const char *name;
    int how;
} test_t;

// Every thread of the process is counted, FFmpeg's too, since the program's own function comes before that of libc. A
// sanitizer brings one itself, so the plain build is the one that checks what ONE_THREAD says.
static atomic_int g_started;
#if defined(__GLIBC__) && !WITH_ASAN && !WITH_TSAN
#define COUNTS_THREADS 1
static atomic_int g_refused = -1; // so many were refused, which a test asks for with 0
int pthread_create(pthread_t *t, const pthread_attr_t *how, void *(*run)(void *), void *arg) {
    int (*real)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
    if (atomic_load(&g_refused) >= 0) {
        atomic_fetch_add(&g_refused, 1);
        return EAGAIN;
    }
    *(void **)&real = dlsym(RTLD_NEXT, "pthread_create");
    atomic_fetch_add(&g_started, 1);
    return real(t, how, run, arg);
}

// So is whoever opens a temporary file of an output, and whether that cuts it to nothing.
#define COUNTS_OPENS 1
static atomic_int g_part_opens, g_part_cuts;
static int count_open(const char *name, const char *path, int flags, va_list more) {
    int (*real)(const char *, int, ...);
    *(void **)&real = dlsym(RTLD_NEXT, name);
    size_t n = strlen(path);
    if (n > 5 && strcmp(path + n - 5, ".part") == 0) {
        atomic_fetch_add(&g_part_opens, 1);
        atomic_fetch_add(&g_part_cuts, (flags & O_TRUNC) != 0);
    }
    int makes = (flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE;
    return makes ? real(path, flags, va_arg(more, mode_t)) : real(path, flags);
}
int open(const char *path, int flags, ...) {
    va_list more;
    va_start(more, flags);
    int fd = count_open("open", path, flags, more);
    va_end(more);
    return fd;
}
int open64(const char *path, int flags, ...) { // what libraries built for large files call
    va_list more;
    va_start(more, flags);
    int fd = count_open("open64", path, flags, more);
    va_end(more);
    return fd;
}
#else
#define COUNTS_THREADS 0
#define COUNTS_OPENS 0
#endif

static void time_limit(int seconds) { // 0: none
#if defined(_WIN32)
    (void)seconds;
#else
    alarm((unsigned)seconds);
#endif
}

static void run_tests(const test_t *all, int n, const char *shared) {
    int passes = shared != NULL ? 3 : 1;
    for (int pass = 0; pass < passes; pass++) {
        for (int i = 0; i < n; i++) {
            int every = (all[i].how & MAKES_FILES) != 0, heavy = (all[i].how & HEAVY) != 0;
            if (passes == 3 && ((pass == 0 && !every) || (pass == 1 && (every || !heavy)) || (pass == 2 && (every || heavy)))) {
                continue;
            }
            int idle = WITH_TSAN && (all[i].how & ONE_THREAD) != 0;
            if (!every && (idle || (shared != NULL && !is_mine(shared, i)))) {
                continue;
            }
            int before = atomic_load(&g_started);
            g_no_tsan = !every && (all[i].how & ONE_THREAD) != 0 ? all[i].name : NULL;
            time_limit((all[i].how & MAY_WAIT) ? 60 : 0);
            all[i].run();
            time_limit(0);
            if (THREADS == 1 && (all[i].how & ONE_THREAD) && atomic_load(&g_started) != before) {
                fprintf(stderr, "%s: marked ONE_THREAD, but started %d threads\n", all[i].name, atomic_load(&g_started) - before);
                exit(1);
            }
        }
    }
}

static void sleep_us(int us) {
    struct timespec t = {0, us * 1000L};
    nanosleep(&t, NULL);
}
static void sleep_ms(int ms) { sleep_us(ms * 1000); }

enum { W = 64, H = 48, FPS = 25, FRAMES = 50, RATE = 48000, PER = RATE / FPS };

static char g_dir[256];

// What the leak checker is not to report: `drawtext` of FFmpeg 8.0 loses the picture of each shape it draws, libass
// 0.17.1 a little for a font it cannot open, fontconfig some of its configuration, and x265 3.5 the name of the file of a
// two pass encoding. The bridge calls none of them, and what it forgets to free is still found: a graph is libavfilter's,
// an encoder libavcodec's.
const char *__lsan_default_suppressions(void);
const char *__lsan_default_suppressions(void) {
    return "leak:FT_Glyph_To_Bitmap\nleak:libass\nleak:libfontconfig\nleak:libx265\n";
}

// FFmpeg's libraries are not built for ThreadSanitizer, so it sees neither how they count who holds a frame nor how
// their own threads wait for each other, and calls it a race when the last one lets go of what another thread read.
// Where one of ours is on both sides of a race, that is still told.
const char *__tsan_default_suppressions(void);
const char *__tsan_default_suppressions(void) {
    return "race:libavutil\nrace:libavcodec\nrace:libavfilter\nrace:libavformat\nrace:libswscale\n";
}

static const char *at(char *buf, const char *name) {
    snprintf(buf, 512, "%s/%s", g_dir, name);
    return buf;
}

// `path` as the text of a filter graph writes it: a colon ends an option there and a backslash escapes, and full
// paths on Windows have both, so these are escaped for the option and that again for the graph.
static const char *quoted(const char *path) {
    static char buf[1024];
    size_t n = 0;
    for (; *path != 0 && n + 5 < sizeof(buf); path++) {
        for (int i = 0; i < (*path == ':' ? 2 : *path == '\\' ? 3 : 0); i++) {
            buf[n++] = '\\';
        }
        buf[n++] = *path;
    }
    buf[n] = 0;
    return buf;
}

static int64_t writer(const char *path, const char *names, int64_t names_len, const int64_t *cfg) {
    return pion_ffmpeg_writer_open(path, path != NULL ? (int64_t)strlen(path) : 0, names, names_len, cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
}
#define NAMES(s) s, (int64_t)sizeof(s) // the literal's own NUL is the last one
// Some tests damage a film at offsets that depend on its size. Keep their packet sizes. Where only the timing
// matters, the fast coder can also leave out frequencies above 4 kHz and the search for noise to put in their place.
#define AAC_QUICK "aac_coder=fast\ncutoff=4000\naac_pns=0"
#define AAC_FULL "aac\0aac_coder=fast"
#define AAC "aac\0" AAC_QUICK

// The test TU compiles at -O0 to save ~20 CPU-s of GCC compile time across o2/asan/tsan; only a few pure-arithmetic
// pixel, sound and CRC loops take targeted O2 optimization (GCC only; Clang and already-optimized builds leave it empty).
#if defined(__GNUC__) && !defined(__clang__) && !defined(__OPTIMIZE__)
#define TEST_FAST __attribute__((optimize("O2")))
#else
#define TEST_FAST
#endif

static int64_t reader(const char *path, int video, int audio) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {video, audio, 0, 0, 0, 0, 1};
    return pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
}

// A picture that says which frame it is (its grey), with a red corner.
TEST_FAST static void paint_wh(uint8_t *p, int w, int h, int frame) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++, p += 4) {
            int corner = x < w / 4 && y < h / 4;
            p[0] = corner ? 200 : (uint8_t)(20 + frame * 4);
            p[1] = p[2] = corner ? 30 : (uint8_t)(20 + frame * 4);
            p[3] = 255;
        }
    }
}

static void paint(uint8_t *p, int frame) { paint_wh(p, W, H, frame); }

TEST_FAST static int16_t sample(int i, int ch) { return (int16_t)((i * (ch ? 37 : 91)) % 20000 - 10000); }

TEST_FAST static void sound(int16_t *p, int first, int n) {
    for (int i = 0; i < n; i++) {
        p[2 * i] = sample(first + i, 0);
        p[2 * i + 1] = sample(first + i, 1);
    }
}

static void make_frames_wh(const char *path, const char *names, int64_t names_len, int64_t bit_rate, int frames, int w, int h) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, w, h, FPS, 1, bit_rate, 1, 0, 0, 1, 0, 0, 0, 0, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    int64_t rgba_len = (int64_t)w * h * 4;
    uint8_t *rgba = malloc((size_t)rgba_len);
    static int16_t pcm[PER * 2];
    CHECK(rgba != NULL);
    int64_t w_h = writer(path, names, names_len, cfg);
    if (w_h <= 0) {
        EQ(w_h, 1);
    }
    for (int i = 0; i < frames; i++) {
        paint_wh(rgba, w, h, i);
        sound(pcm, i * PER, PER);
        EQ(pion_ffmpeg_writer_video(w_h, rgba, rgba_len, -1), 1);
        EQ(pion_ffmpeg_writer_audio(w_h, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
    }
    EQ(pion_ffmpeg_writer_finish(w_h), 0);
    EQ(pion_ffmpeg_writer_finish(w_h), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_writer_video(w_h, rgba, rgba_len, -1), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_writer_audio(w_h, 0, (uint8_t *)pcm, sizeof(pcm)), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_writer_close(w_h), 0);
    EQ(pion_ffmpeg_writer_close(w_h), PION_FFMPEG_E_BAD_HANDLE);
    free(rgba);
}

static void make_frames(const char *path, const char *names, int64_t names_len, int64_t bit_rate, int frames) {
    make_frames_wh(path, names, names_len, bit_rate, frames, W, H);
}

static void make(const char *path, const char *names, int64_t names_len, int64_t bit_rate) {
    make_frames(path, names, names_len, bit_rate, FRAMES);
}

static void test_lossless(void) {
    char path[512];
    int64_t r = reader(at(path, "a.mkv"), 1, 1);
    CHECK(r > 0);
    int64_t info[16];
    char codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    EQ(pion_ffmpeg_reader_info(r, info, codec), 2);
    CHECK(strstr(codec, "matroska") != NULL);
    CHECK(info[0] > 1900000 && info[0] < 2100000);
    EQ(info[2], 0);
    EQ(info[3], 1);
    EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
    CHECK(strcmp(codec, "ffv1") == 0 && strcmp(pix, "bgr0") == 0);
    EQ(info[0], PION_FFMPEG_KIND_VIDEO);
    EQ(info[1], W);
    EQ(info[2], H);
    EQ(info[3], FPS * info[4]);
    EQ(info[7], 0);
    EQ(pion_ffmpeg_reader_stream(r, 1, info, codec, pix), 0);
    EQ(info[0], PION_FFMPEG_KIND_AUDIO);
    EQ(info[8], RATE);
    EQ(info[9], 2);
    EQ(pion_ffmpeg_reader_stream(r, 2, info, codec, pix), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_stream(r, -1, info, codec, pix), PION_FFMPEG_E_BAD_ARG);

    static uint8_t want[W * H * 4];
    int frames = 0, samples = 0;
    for (;;) {
        uint8_t *out = NULL;
        int64_t n = pion_ffmpeg_reader_next(r, &out, info);
        if (n == 0) {
            CHECK(out == NULL);
            break;
        }
        CHECK(n > 0);
        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
            EQ(n, sizeof(want));
            EQ(info[1], frames * 40000);
            EQ(info[2], 40000);
            paint(want, frames++);
            CHECK(memcmp(out, want, sizeof(want)) == 0);
        } else {
            EQ(info[0], PION_FFMPEG_KIND_AUDIO);
            EQ(n, info[7] * 4);
            const int16_t *pcm = (const int16_t *)(const void *)out;
            for (int i = 0; i < info[7]; i++, samples++) {
                EQ(pcm[2 * i], sample(samples, 0));
                EQ(pcm[2 * i + 1], sample(samples, 1));
            }
        }
        pion_ffmpeg_free(out);
    }
    EQ(frames, FRAMES);
    EQ(samples, FRAMES * PER);
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_reader_next(r, &out, info), 0); // the end stays the end
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_reader_next(r, &out, info), PION_FFMPEG_E_BAD_HANDLE);
}

static const uint8_t RED[] = { // one red pixel
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
    0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
    0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00, 0x0c, 0x49, 0x44, 0x41, 0x54, 0x78,
    0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0xc9, 0xfe, 0x92,
    0xef, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

static uint8_t *slurp(const char *path, int64_t *len) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL && fseek(f, 0, SEEK_END) == 0);
    *len = ftell(f);
    rewind(f);
    uint8_t *data = malloc((size_t)*len);
    CHECK(data != NULL && fread(data, 1, (size_t)*len, f) == (size_t)*len);
    fclose(f);
    return data;
}

static const AVRational SQUARE = {1, 1};

// The pictures of `from` with another display matrix (NULL: none) and pixels of the shape `sar`.
static void lay_out(const char *from, const char *to, enum AVPacketSideDataType type, const void *side, size_t size, AVRational sar) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    EQ(avformat_open_input(&in, from, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0 && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = 0;
    st->time_base = in->streams[0]->time_base;
    st->sample_aspect_ratio = st->codecpar->sample_aspect_ratio = sar;
    if (side != NULL) {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
        AVPacketSideData *sd = av_packet_side_data_new(&st->codecpar->coded_side_data, &st->codecpar->nb_coded_side_data,
                                                       type, size, 0);
        CHECK(sd != NULL);
        memcpy(sd->data, side, size);
#else
        uint8_t *sd = av_stream_new_side_data(st, type, size);
        CHECK(sd != NULL);
        memcpy(sd, side, size);
#endif
    }
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == 0) {
            av_packet_rescale_ts(pkt, in->streams[0]->time_base, st->time_base);
            pkt->pos = -1;
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
}

static void lay(const char *from, const char *to, const int32_t *matrix, AVRational sar) {
    lay_out(from, to, AV_PKT_DATA_DISPLAYMATRIX, matrix, 9 * sizeof(*matrix), sar);
}

// The third picture of `path`, scaled to `width` unless that is 0, and what the reader says of its stream.
static uint8_t *third(const char *path, int upright, int width, int64_t *info, int64_t *stream) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, width, 0, 0, 0, 1, upright};
    char codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_stream(r, 0, stream, codec, pix), 0);
    EQ(pion_ffmpeg_reader_seek(r, 80000), 0);
    uint8_t *data = NULL;
    int64_t n = pion_ffmpeg_reader_next(r, &data, info);
    EQ(n, info[3] * info[4] * 4);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return data;
}

// Pictures come as they are stored, and with `upright` as they are shown: by all eight ways to lay one down.
static int near(int a, int b, int by) { return abs(a - b) <= by; }

// The size of upright pictures whose pixels are not square, lying straight and on their side. The web's tests hold
// `uprightSize` against the same rows (`SHAPES` in web/test/engine.test.mjs): change both.
static void test_shapes(const char *path) {
    static const struct {
        int w, h, num, den, shown_w, shown_h;
    } rows[] = {
        {64, 48, 1, 1, 64, 48},        {64, 48, 2, 1, 128, 48},        {64, 48, 11, 10, 70, 48},
        {64, 48, 1, 2, 64, 96},        {64, 48, 10, 11, 64, 53},       {64, 48, 8, 9, 64, 54},
        {4096, 64, 4, 1, 16384, 64},   {4096, 64, 32, 1, 4096, 2}, // too wide, so lower
        {64, 4096, 1, 4, 64, 16384},   {64, 4096, 1, 32, 2, 4096}, // too high, so narrower
        {4096, 64, 1000, 1, 4096, 64}, {64, 4096, 1, 1000, 64, 4096}, // no shape at all
    };
    static uint8_t flat[4096 * 64 * 4];
    char strip[512];
    int32_t matrix[9];
    av_display_rotation_set(matrix, 90);
    at(strip, "strip.mkv");
    for (size_t k = 0; k < sizeof(rows) / sizeof(rows[0]); k++) {
        const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, rows[k].w, rows[k].h, FPS, 1, 0, 1};
        int64_t w = writer(strip, NAMES("matroska\0\0ffv1\0bgr0\0"), cfg);
        CHECK(w > 0);
        for (int i = 0; i < 3; i++) {
            EQ(pion_ffmpeg_writer_video(w, flat, (int64_t)rows[k].w * rows[k].h * 4, -1), 1);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        for (int side = 0; side < 2; side++) {
            int64_t info[9], stream[16];
            lay(strip, path, side ? matrix : NULL, (AVRational){rows[k].num, rows[k].den});
            pion_ffmpeg_free(third(path, 1, 0, info, stream));
            EQ(info[3], side ? rows[k].shown_h : rows[k].shown_w);
            EQ(info[4], side ? rows[k].shown_w : rows[k].shown_h);
            CHECK(stream[1] == info[3] && stream[2] == info[4] && stream[5] == 1 && stream[6] == 1 && stream[7] == 0);
            unlink(path);
        }
    }
    unlink(strip);
}

static void test_upright(void) {
    char from[512], path[512];
    int64_t info[9], stream[16];
    static uint8_t want[W * H * 4];
    paint(want, 2);
    make(at(from, "flat.mkv"), NAMES("matroska\0\0ffv1\0bgr0\0\0pcm_s16le\0"), 0);
    at(path, "laid.mov");
    for (int way = 0; way < 8; way++) {
        if (!takes(PLAIN, way, 5)) {
            continue;
        }
        int one = (way & 1) != 0 ? -1 : 1, two = (way & 2) != 0 ? -1 : 1, swap = way >> 2;
        int a = swap ? 0 : one, d = swap ? 0 : two, c = swap ? one : 0, b = swap ? two : 0; // to (ax + cy, bx + dy)
        const int32_t matrix[9] = {a * 65536, b * 65536, 0, c * 65536, d * 65536, 0, 0, 0, 1 << 30};
        lay(from, path, matrix, SQUARE);
        uint8_t *is = third(path, 0, 0, info, stream);
        CHECK(info[3] == W && info[4] == H && stream[1] == W && stream[2] == H && memcmp(is, want, sizeof(want)) == 0);
        pion_ffmpeg_free(is);
        is = third(path, 1, 0, info, stream);
        CHECK(info[3] == (swap ? H : W) && info[4] == (swap ? W : H) && stream[1] == info[3] && stream[2] == info[4]);
        EQ(stream[7], 0);
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                int across = a * x + c * y, down = b * x + d * y;
                across += a + c < 0 ? (int)info[3] - 1 : 0;
                down += b + d < 0 ? (int)info[4] - 1 : 0;
                CHECK(memcmp(is + (down * info[3] + across) * 4, want + (y * W + x) * 4, 4) == 0);
            }
        }
        pion_ffmpeg_free(is);
        // With 16 bits a colour every pixel goes to the same place.
        uint8_t *both[2] = {NULL};
        int64_t sizes[2];
        for (int deep = 0; deep < 2; deep++) {
            int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, deep};
            int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
            CHECK(r > 0);
            sizes[deep] = pion_ffmpeg_reader_next(r, &both[deep], info);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        EQ(sizes[0], sizeof(want));
        EQ(sizes[1], 2 * sizeof(want));
        for (size_t i = 0; i < sizeof(want); i++) {
            CHECK(near(((uint16_t *)(void *)both[1])[i], both[0][i] * 257, 257)); // swscale is not exact here
        }
        pion_ffmpeg_free(both[0]);
        pion_ffmpeg_free(both[1]);
        unlink(path);
    }

    // On its side with wide pixels, as it is and scaled by width alone. The red corner goes to the right.
    int32_t matrix[9];
    av_display_rotation_set(matrix, 90);
    lay(from, path, matrix, (AVRational){2, 1});
    for (int width = 0; width <= H / 2; width += H / 2) {
        uint8_t *is = third(path, 1, width, info, stream);
        int w = width == 0 ? H : width, h = w * 2 * W / H;
        CHECK(info[3] == w && info[4] == h && stream[1] == H && stream[2] == 2 * W);
        CHECK(stream[5] == 1 && stream[6] == 1 && stream[7] == 0);
        CHECK(is[(w - 2) * 4] > 150 && is[(w - 2) * 4 + 1] < 60);
        CHECK(is[4] < 60 && is[((h - 2) * w + w - 2) * 4] < 60);
        pion_ffmpeg_free(is);
    }
    uint8_t *is = third(path, 0, 0, info, stream);
    CHECK(info[3] == W && info[4] == H && stream[5] == 2 && stream[6] == 1 && stream[7] == 90);
    pion_ffmpeg_free(is);
    unlink(path);

    test_shapes(path);

    // At an angle: left as it is, and said so.
    av_display_rotation_set(matrix, 30);
    lay(from, path, matrix, SQUARE);
    is = third(path, 1, 0, info, stream);
    CHECK(info[3] == W && info[4] == H && stream[7] == 30 && memcmp(is, want, sizeof(want)) == 0);
    pion_ffmpeg_free(is);
    unlink(path);
    unlink(from);

    // A photo says it in its EXIF, which only the decoded picture tells.
    int64_t len = 0, w = pion_ffmpeg_has_codec("mjpeg", 5, 1);
    if (w == 0) {
        printf("skipped: a photo on its side, no encoder\n");
        return;
    }
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 2000000, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    w = writer(at(path, "photo.mjpeg"), NAMES("image2\0\0mjpeg\0\0"), cfg);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_video(w, want, sizeof(want), -1), 1);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    uint8_t *photo = slurp(path, &len);
    static const uint8_t exif[] = {0xFF, 0xE1, 0, 34, 'E', 'x', 'i', 'f', 0, 0, 'M', 'M', 0, 42, 0, 0, 0, 8,
                                   0, 1, 1, 0x12, 0, 3, 0, 0, 0, 1, 0, 6, 0, 0, 0, 0, 0, 0}; // turn it clockwise
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(photo, 1, 2, f) == 2 && fwrite(exif, 1, sizeof(exif), f) == sizeof(exif));
    CHECK(fwrite(photo + 2, 1, (size_t)len - 2, f) == (size_t)len - 2 && fclose(f) == 0);
    free(photo);
    int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, 1};
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), rcfg);
    CHECK(r > 0);
    CHECK(pion_ffmpeg_reader_next(r, &is, info) == (int64_t)sizeof(want) && info[3] == H && info[4] == W);
    CHECK(is[(H - 2) * 4] > 150 && is[(H - 2) * 4 + 1] < 90 && is[4] < 90);
    pion_ffmpeg_free(is);
    EQ(pion_ffmpeg_reader_close(r), 0);
    unlink(path);
}


// Fields of one colour, `n` of them side by side, as HDR: 10 bits of `format`, whose planes hold `px`. `cll` and
// `mastering` are its peak in the container, 0 = not told.
#define FIELD 16
static void make_hdr(const char *path, enum AVPixelFormat format, enum AVColorSpace matrix,
                     enum AVColorPrimaries primaries, enum AVColorTransferCharacteristic transfer, int cll,
                     int mastering, const int (*px)[3], int n) {
    const AVCodec *codec = avcodec_find_encoder_by_name("ffv1");
    AVCodecContext *c = avcodec_alloc_context3(codec);
    AVFormatContext *out = NULL;
    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(c != NULL && f != NULL && pkt != NULL && avformat_alloc_output_context2(&out, NULL, "matroska", path) >= 0);
    c->width = f->width = n * FIELD;
    c->height = f->height = FIELD;
    c->pix_fmt = f->format = format;
    c->colorspace = f->colorspace = matrix;
    c->color_primaries = f->color_primaries = primaries;
    c->color_trc = f->color_trc = transfer;
    c->color_range = f->color_range = format == AV_PIX_FMT_GBRP10 ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    c->time_base = (AVRational){1, FPS};
    c->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    EQ(avcodec_open2(c, codec, NULL), 0);
    EQ(av_frame_get_buffer(f, 0), 0);
    for (int k = 0; k < 3; k++) {
        for (int y = 0; y < FIELD; y++) {
            uint16_t *row = (uint16_t *)(void *)(f->data[k] + y * f->linesize[k]);
            for (int x = 0; x < n * FIELD; x++) {
                row[x] = (uint16_t)px[x / FIELD][k];
            }
        }
    }
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_from_context(st->codecpar, c) >= 0);
    st->time_base = c->time_base;
    size_t size = 0;
    AVContentLightMetadata *light = av_content_light_metadata_alloc(&size);
    AVMasteringDisplayMetadata display = {.has_luminance = 1, .min_luminance = {1, 100}, .max_luminance = {mastering, 1}};
    CHECK(light != NULL && size == sizeof(*light));
    light->MaxCLL = light->MaxFALL = (unsigned)cll; // Matroska's demuxer wants both
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
#define TELL(type, from)                                                                                               \
    memcpy(av_packet_side_data_new(&st->codecpar->coded_side_data, &st->codecpar->nb_coded_side_data, type,            \
                                   sizeof(*(from)), 0)                                                                 \
               ->data,                                                                                                 \
           from, sizeof(*(from)))
#else
#define TELL(type, from) memcpy(av_stream_new_side_data(st, type, sizeof(*(from))), from, sizeof(*(from)))
#endif
    if (cll != 0) {
        TELL(AV_PKT_DATA_CONTENT_LIGHT_LEVEL, light);
    }
    if (mastering != 0) {
        TELL(AV_PKT_DATA_MASTERING_DISPLAY_METADATA, &display);
    }
    av_free(light);
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int i = 0; i < 3; i++) {
        f->pts = i;
        EQ(avcodec_send_frame(c, f), 0);
        EQ(avcodec_receive_packet(c, pkt), 0);
        av_packet_rescale_ts(pkt, c->time_base, st->time_base);
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avcodec_free_context(&c);
    av_frame_free(&f);
    av_packet_free(&pkt);
}

// The first picture of `path`; its fields go to `got`, `deep` ones with 16 bits. Returns what kind of HDR it is.
static int64_t read_fields(const char *path, int sdr, int deep, int (*got)[3], int n) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, 0, 0, sdr, 0, 0, deep}, info[16];
    char codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
    int64_t transfer = info[14];
    uint8_t *data = NULL;
    EQ(pion_ffmpeg_reader_next(r, &data, info), (int64_t)n * FIELD * FIELD * (deep ? 8 : 4));
    for (int i = 0; i < n; i++) {
        int px = ((FIELD / 2 * n + i) * FIELD + FIELD / 2) * 4;
        for (int k = 0; k < 4; k++) {
            int c = deep ? ((uint16_t *)(void *)data)[px + k] : data[px + k];
            if (k == 3) {
                EQ(c, deep ? 65535 : 255);
            } else {
                got[i][k] = c;
            }
        }
    }
    pion_ffmpeg_free(data);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return transfer;
}

static void read_hdr(const char *path, int sdr, int (*got)[3], int n) { CHECK(read_fields(path, sdr, 0, got, n) != 0); }

static void test_hdr(void) {
    char path[512];
    at(path, "hdr.mkv");
    // Fields and what they become, worked out apart from the code: BT.2100, the curve of BT.2390, BT.709 in sRGB.
    enum { MOST = 15 };
    static const struct {
        enum AVColorTransferCharacteristic transfer;
        enum AVColorPrimaries primaries;
        int cll, mastering, n, px[MOST][3], want[MOST][3];
    } CASES[] = {
        // Greys of 0, 1, 10, 50, 100, 203, 400 and 1000 cd/m2, then colours: the last ones are none of BT.709.
        {AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, 0, 0, 15,
         {{0, 0, 0}, {153, 153, 153}, {307, 307, 307}, {450, 450, 450}, {520, 520, 520}, {594, 594, 594}, {668, 668, 668},
          {769, 769, 769}, {592, 429, 429}, {429, 592, 429}, {429, 429, 592}, {592, 0, 0}, {0, 592, 0}, {0, 0, 769},
          {769, 729, 636}},
         {{0, 0, 0}, {15, 15, 15}, {63, 63, 63}, {136, 136, 136}, {186, 186, 186}, {229, 229, 229}, {250, 250, 250},
          {255, 255, 255}, {255, 101, 118}, {0, 229, 130}, {94, 108, 237}, {248, 0, 67}, {0, 220, 124}, {0, 47, 193},
          {255, 219, 186}}},
        // The peak: of the display it was made on, or better of the pictures; below SDR's white there is nothing to do.
        {AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, 0, 4000, 4, {{450, 450, 450}, {594, 594, 594}, {769, 769, 769}, {923, 923, 923}},
         {{135, 135, 135}, {208, 208, 208}, {250, 250, 250}, {255, 255, 255}}},
        {AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT2020, 150, 4000, 4, {{450, 450, 450}, {520, 520, 520}, {562, 562, 562}, {668, 668, 668}},
         {{136, 136, 136}, {186, 186, 186}, {223, 223, 223}, {255, 255, 255}}},
        {AVCOL_TRC_SMPTE2084, AVCOL_PRI_SMPTE432, 0, 0, 3, {{520, 365, 365}, {520, 0, 0}, {497, 497, 497}},
         {{200, 80, 85}, {192, 0, 24}, {168, 168, 168}}},
        {AVCOL_TRC_SMPTE2084, AVCOL_PRI_BT709, 0, 0, 2, {{520, 365, 365}, {520, 0, 0}}, {{186, 88, 88}, {186, 0, 0}}},
        // Phones: 75 % is white, whatever peak is told.
        {AVCOL_TRC_ARIB_STD_B67, AVCOL_PRI_BT2020, 400, 400, 11,
         {{0, 0, 0}, {102, 102, 102}, {256, 256, 256}, {512, 512, 512}, {767, 767, 767}, {921, 921, 921},
          {1023, 1023, 1023}, {710, 396, 396}, {396, 710, 396}, {0, 0, 892}, {1023, 849, 557}},
         {{0, 0, 0}, {16, 16, 16}, {62, 62, 62}, {137, 137, 137}, {229, 229, 229}, {253, 253, 253}, {255, 255, 255},
          {240, 85, 104}, {0, 211, 119}, {0, 43, 180}, {255, 175, 145}}}};
    int got[MOST][3];
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        int n = CASES[i].n, gbr[MOST][3];
        for (int k = 0; k < n * 3; k++) {
            gbr[k / 3][k % 3] = CASES[i].px[k / 3][(k % 3 + 1) % 3];
        }
        make_hdr(path, AV_PIX_FMT_GBRP10, AVCOL_SPC_RGB, CASES[i].primaries, CASES[i].transfer, CASES[i].cll,
                 CASES[i].mastering, gbr, n);
        read_hdr(path, 1, got, n);
        for (int k = 0; k < n * 3; k++) {
            if (!near(got[k / 3][k % 3], CASES[i].want[k / 3][k % 3], 2)) {
                fprintf(stderr, "case %d, field %d, colour %d: ", (int)i, k / 3, k % 3);
                EQ(got[k / 3][k % 3], CASES[i].want[k / 3][k % 3]);
            }
        }
        read_hdr(path, 0, got, n); // as it is
        for (int k = 0; k < n * 3; k++) {
            CHECK(near(got[k / 3][k % 3], CASES[i].px[k / 3][k % 3] / 4, 1));
        }
        // With 16 bits: the same as SDR, but for what 8 bits round away, and exact as it is.
        int fine[MOST][3];
        read_hdr(path, 1, got, n);
        EQ(read_fields(path, 1, 1, fine, n), CASES[i].transfer == AVCOL_TRC_SMPTE2084 ? PION_FFMPEG_TRANSFER_PQ : PION_FFMPEG_TRANSFER_HLG);
        for (int k = 0; k < n * 3; k++) {
            CHECK(near(fine[k / 3][k % 3], got[k / 3][k % 3] * 257, 140));
        }
        read_fields(path, 0, 1, fine, n);
        for (int k = 0; k < n * 3; k++) {
            CHECK(near(fine[k / 3][k % 3], CASES[i].px[k / 3][k % 3] * 65535 / 1023, 64));
        }
    }
    // As video is stored; without a matrix, or with one that video cannot have, it is that of BT.2020, however few lines
    // there are.
    static const enum AVColorSpace TOLD[] = {AVCOL_SPC_BT2020_NCL, AVCOL_SPC_UNSPECIFIED, AVCOL_SPC_RGB, AVCOL_SPC_RESERVED};
    for (int k = 0; k < 4; k++) {
        const int yuv[2][3] = {{573, 512, 512}, {468, 492, 584}};
        make_hdr(path, AV_PIX_FMT_YUV444P10, TOLD[k], AVCOL_PRI_BT2020,
                 AVCOL_TRC_SMPTE2084, 0, 0, yuv, 2);
        read_hdr(path, 1, got, 2);
        CHECK(got[0][0] == 229 && got[0][1] == 229 && got[0][2] == 229); // 228 with the white of swscale
        CHECK(near(got[1][0], 255, 3) && near(got[1][1], 101, 3) && near(got[1][2], 118, 3));
        read_fields(path, 0, 1, got, 2);
        CHECK(near(got[0][0], (573 - 64) * 65535 / 876, 8)); // worth 940 - 64 = white
    }
    unlink(path);
}

// Pictures with 16 bits a colour are written, HDR said so, and read again as they were. 0: there is no such encoder here.
static int deep_in(const char *names, int64_t names_len, const char *codec, int transfer, int off) {
    enum { N = 8 };
    static const int PX[N][3] = {{0, 0, 0},         {1000, 1000, 1000},    {20000, 20000, 20000}, {20100, 20100, 20100},
                                 {65535, 65535, 65535}, {40000, 30000, 20000}, {15000, 40000, 25000}, {20000, 25000, 45000}};
    static uint16_t rgba[N * FIELD * FIELD * 4];
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, N * FIELD, FIELD, FPS, 1, 8000000, 1, 0, 0, 0, 0, 0, 1, transfer};
    char path[512];
    int got[N][3];
    if (pion_ffmpeg_has_codec(codec, (int64_t)strlen(codec), 1) != 1) {
        printf("skipped: %s with 10 bits, no encoder\n", codec);
        return 0;
    }
    for (int i = 0; i < N * FIELD * FIELD; i++) {
        for (int k = 0; k < 4; k++) {
            rgba[i * 4 + k] = (uint16_t)(k == 3 ? 65535 : PX[i / FIELD % N][k]);
        }
    }
    int64_t w = writer(at(path, "deep.out"), names, names_len, cfg);
    if (w < 0 && strstr(codec, "_videotoolbox") != NULL) {
        printf("skipped: %s with 10 bits cannot run here (%d)\n", codec, (int)w);
        return 0;
    }
    if (w <= 0) {
        EQ(w, 1);
    }
    EQ(pion_ffmpeg_writer_video(w, (uint8_t *)rgba, sizeof(rgba) / 2, -1), PION_FFMPEG_E_BAD_ARG); // one of 8 bits
    for (int i = 0; i < 3; i++) {
        EQ(pion_ffmpeg_writer_video(w, (uint8_t *)rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(read_fields(path, 0, 1, got, N), transfer);
    for (int k = 0; k < N * 3; k++) {
        if (!near(got[k / 3][k % 3], PX[k / 3][k % 3], off)) {
            fprintf(stderr, "%s, transfer %d, field %d, colour %d: ", codec, transfer, k / 3, k % 3);
            EQ(got[k / 3][k % 3], PX[k / 3][k % 3]);
        }
    }
    unlink(path);
    return 1;
}

static int64_t graph(const char *text, const char *labels, int64_t labels_len, const int64_t *cfg);

static void test_deep_color(void) {
    static const struct {
        const char *names;
        int64_t len;
        const char *codec;
        int off;
    } INTO[] = {{NAMES("matroska\0\0ffv1\0\0"), "ffv1", 150},        // 10 bits: a step is 75
                {NAMES("matroska\0\0ffv1\0gbrp16le\0"), "ffv1", 0}, // and the colours as they are
                {NAMES("mov\0\0prores_ks\0\0"), "prores_ks", 300},
                {NAMES("mov\0\0hevc_videotoolbox\0\0"), "hevc_videotoolbox", 1500},
                // The caller may ask for a header too, also where the container needs none.
                {NAMES("mov\0\0hevc_videotoolbox\0\0flags=+global_header"), "hevc_videotoolbox", 1500},
                {NAMES("mpegts\0muxrate=8000000\0hevc_videotoolbox\0\0flags=+global_header"), "hevc_videotoolbox", 1500},
                {NAMES("mov\0\0prores_videotoolbox\0\0"), "prores_videotoolbox", 1500}};
    for (size_t i = 0; i < sizeof(INTO) / sizeof(INTO[0]); i++) {
        int is_there = 1; // else said once, not for each of these
        for (int transfer = PION_FFMPEG_TRANSFER_SDR; is_there && transfer <= PION_FFMPEG_TRANSFER_HLG; transfer++) {
            is_there = deep_in(INTO[i].names, INTO[i].len, INTO[i].codec, transfer, INTO[i].off);
        }
    }

    // 8 bits are enough for what is not HDR, never for HDR; then no file is made.
    static uint8_t rgba[W * H * 8];
    char path[512], names[64] = "";
    at(path, "eight.mkv");
    for (int i = 0; i < 2; i++) {
        memcpy(names + 2, i == 0 ? "mpeg4\0\0" : "ffv1\0yuv420p\0", i == 0 ? 8 : 14);
        int64_t len = i == 0 ? 10 : 16;
        for (int transfer = 0; transfer < 4; transfer++) {
            const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0, 0, 0, 1, transfer};
            int64_t w = writer(path, names, len, cfg);
            if (transfer != 0) {
                EQ(w, transfer == 3 ? PION_FFMPEG_E_BAD_ARG : PION_FFMPEG_E_NO_DEPTH);
                CHECK(access(path, F_OK) != 0);
                continue;
            }
            CHECK(w > 0);
            EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
            EQ(pion_ffmpeg_writer_finish(w), 0);
            EQ(pion_ffmpeg_writer_close(w), 0);
            CHECK(unlink(path) == 0);
        }
    }

    // Through a filter without a loss, and from 8 bits to 16 and back.
    uint16_t *deep = (uint16_t *)(void *)rgba;
    for (int i = 0; i < W * H * 4; i++) {
        deep[i] = (uint16_t)(i * 7919);
    }
    for (int in = 0; in < 2; in++) {
        for (int out = 0; out < 2; out++) {
            const int64_t cfg[] = {1, 1, 0, out ? PION_FFMPEG_WIDE_PICTURES : PION_FFMPEG_WIDE_SOUND, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, in};
            int64_t f = graph("hflip", NAMES("in"), cfg), info[9], size = W * H * 4;
            uint8_t *got = NULL;
            CHECK(f > 0);
            EQ(pion_ffmpeg_filter_video(f, 0, rgba, size * (2 - in), W, H, 0), PION_FFMPEG_E_BAD_ARG);
            EQ(pion_ffmpeg_filter_video(f, 0, rgba, size * (1 + in), W, H, 0), 1);
            EQ(pion_ffmpeg_filter_end(f, 0), 0);
            EQ(pion_ffmpeg_filter_next(f, &got, info), size * (1 + out));
            for (int i = 0; i < W * H * 4; i++) {
                int from = i / 4 / W * W + W - 1 - i / 4 % W;
                int want = in ? deep[from * 4 + i % 4] : rgba[from * 4 + i % 4] * 257;
                int is = out ? ((uint16_t *)(void *)got)[i] : got[i] * 257;
                CHECK(near(is, want, in == out ? 0 : 400)); // else FFmpeg converts, not exactly
            }
            pion_ffmpeg_free(got);
            EQ(pion_ffmpeg_filter_close(f), 0);
        }
    }

    // White is white and opaque is opaque in every format, scaled or not (then swscale is not exact to the last bits); and
    // what lies between is where it was.
    static const struct {
        const char *names;
        int64_t len;
        int deep, off;
    } KINDS[] = {{NAMES("matroska\0\0ffv1\0bgra\0"), 0, 64},          {NAMES("matroska\0\0ffv1\0yuva420p\0"), 0, 257},
                 {NAMES("matroska\0\0ffv1\0yuva420p10le\0"), 1, 65}, {NAMES("matroska\0\0ffv1\0gbrap10le\0"), 1, 65},
                 {NAMES("matroska\0\0ffv1\0gbrap16le\0"), 1, 2},     {NAMES("matroska\0\0ffv1\0gbrp10le\0"), 1, -1},
                 {NAMES("matroska\0\0ffv1\0gray10le\0"), 1, -1}};
    static uint8_t clear[W * H * 8];
    at(path, "clear.mkv");
    for (size_t k = 0; k < sizeof(KINDS) / sizeof(KINDS[0]); k++) {
        const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0, 0, 0, KINDS[k].deep};
        for (int i = 0; i < W * H * 4; i++) {
            int v = i % 4 != 3 || i / 4 % W < W / 2 ? 65535 : 128 * 257;
            if (KINDS[k].deep) {
                ((uint16_t *)(void *)clear)[i] = (uint16_t)v;
            } else {
                clear[i] = (uint8_t)(v / 257);
            }
        }
        int64_t w = writer(path, KINDS[k].names, KINDS[k].len, cfg);
        CHECK(w > 0);
        EQ(pion_ffmpeg_writer_video(w, clear, W * H * 4 * (1 + KINDS[k].deep), -1), 1);
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        for (int width = W; width >= W / 2; width -= W / 2) {
            int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, width, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1}, info[9];
            int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), rcfg);
            uint8_t *is = NULL;
            CHECK(r > 0);
            int64_t n = pion_ffmpeg_reader_next(r, &is, info);
            EQ(n, info[3] * info[4] * 8);
            for (int i = 0; i < n / 2; i++) {
                int x = i / 4 % width, half = i % 4 == 3 && x >= width / 2 && KINDS[k].off >= 0;
                int got = ((uint16_t *)(void *)is)[i];
                if ((x < width / 2 - 4 || x >= width / 2 + 4) && !near(got, half ? 128 * 257 : 65535, half ? KINDS[k].off : width == W ? 0 : 4)) {
                    printf("%s, %d wide, part %d: %d\n", KINDS[k].names + 15, width, i % 4, got);
                    CHECK(0);
                }
            }
            pion_ffmpeg_free(is);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        CHECK(unlink(path) == 0);
    }

    // PNG has 16 bits too, and JPEG takes the pictures.
    uint8_t *file = NULL, *back = NULL;
    if (pion_ffmpeg_has_codec("png", 3, 1) == 1) {
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 1}, info[9];
        int64_t n = pion_ffmpeg_encode_image(rgba, sizeof(rgba), W, H, "png", 3, 90, &file);
        CHECK(n > 0);
        int64_t r = pion_ffmpeg_reader_open_bytes(file, n, cfg);
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_next(r, &back, info), sizeof(rgba));
        CHECK(memcmp(back, rgba, sizeof(rgba)) == 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        pion_ffmpeg_free(back);
        pion_ffmpeg_free(file);
    }
    if (pion_ffmpeg_has_codec("mjpeg", 5, 1) == 1) {
        CHECK(pion_ffmpeg_encode_image(rgba, sizeof(rgba), W, H, "jpeg", 4, 90, &file) > 0);
        pion_ffmpeg_free(file);
    }
}

// How bright a film gets and what it was made on: into the file, out of it, and into its copy.
static void light_in(const char *names, int64_t names_len, const char *codec, int transfer, const int64_t *light) {
    enum { N = 2 };
    static uint16_t rgba[N * FIELD * FIELD * 4];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, N * FIELD, FIELD, FPS, 1, 8000000, 1, 0, 0, 0, 0, 0, 1, transfer};
    int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1}, got[PION_FFMPEG_LIGHT_CELLS], info[9], actual = 0;
    char path[512], copy[512];
    uint8_t *out = NULL;
    if (pion_ffmpeg_has_codec(codec, (int64_t)strlen(codec), 1) != 1) {
        printf("skipped: light with %s, no encoder\n", codec);
        return;
    }
    memcpy(cfg + PION_FFMPEG_WCFG_LIGHT, light, sizeof(got));
    memset(rgba, 0x80, sizeof(rgba));
    int64_t w = writer(at(path, "light.out"), names, names_len, cfg);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_video(w, (uint8_t *)rgba, sizeof(rgba), -1), 1);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    at(copy, "light.mkv");
    int64_t c = pion_ffmpeg_remux_open(copy, (int64_t)strlen(copy), "", 0, PION_FFMPEG_COPY_ALL, NULL, 0, 0);
    CHECK(c > 0);
    EQ(pion_ffmpeg_remux_add(c, path, (int64_t)strlen(path), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, &actual), 0);
    EQ(pion_ffmpeg_remux_start(c), 0);
    int32_t st = 1;
    while (st == 1) {
        st = pion_ffmpeg_remux_step(c, 100, info);
    }
    EQ(st, 0);
    EQ(pion_ffmpeg_remux_close(c), 0);
    for (int i = 0; i < 2; i++) {
        const char *from = i == 0 ? path : copy;
        int64_t r = pion_ffmpeg_reader_open(from, (int64_t)strlen(from), rcfg);
        CHECK(r > 0);
        for (int k = 0; k < 2; k++) { // by the container, and once a picture was read
            EQ(pion_ffmpeg_reader_light(r, 0, got), light[0] != 0);
            for (int j = 0; j < PION_FFMPEG_LIGHT_CELLS; j++) {
                EQ(got[j], light[j]);
            }
            if (k == 0) {
                CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
                pion_ffmpeg_free(out);
            }
        }
        EQ(pion_ffmpeg_reader_light(r, 1, got), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_reader_light(r, -1, got), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_reader_light(r, 0, NULL), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(pion_ffmpeg_reader_light(r, 0, got), PION_FFMPEG_E_BAD_HANDLE);
        CHECK(unlink(from) == 0);
    }
}

static void test_light(void) {
    // P3 on a display of 0.005 to 4000 cd/m2, as x265's manual has it.
    static const int64_t ALL[PION_FFMPEG_LIGHT_CELLS] = {1600, 400,  34000, 16000, 13250,    34500,
                                                        7500, 3000, 15635, 16450, 40000000, 50};
    static const int64_t LEVEL[PION_FFMPEG_LIGHT_CELLS] = {1600, 400}, NONE[PION_FFMPEG_LIGHT_CELLS] = {0};
    for (int transfer = PION_FFMPEG_TRANSFER_PQ; transfer <= PION_FFMPEG_TRANSFER_HLG; transfer++) {
        light_in(NAMES("matroska\0\0ffv1\0\0"), "ffv1", transfer, ALL);
        light_in(NAMES("matroska\0\0ffv1\0\0"), "ffv1", transfer, LEVEL);
        light_in(NAMES("matroska\0\0ffv1\0\0"), "ffv1", transfer, NONE);
        light_in(NAMES("mov\0\0prores_ks\0\0"), "prores_ks", transfer, ALL);
    }

    // What cannot be, or not be said of SDR.
    static const struct {
        int transfer, cell;
        int64_t value;
    } BAD[] = {{0, 0, 1000},      {1, 0, -1},     {1, 0, 65536},      {1, 1, 65536}, {1, 2, 50001}, {1, 3, 0},
               {1, 9, 0},         {1, 10, 0},     {1, 10, 100000001}, {1, 11, -1},   {1, 11, 40000000}};
    char path[512];
    at(path, "bad.mkv");
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0, 0, 0, 1, BAD[i].transfer};
        memcpy(cfg + PION_FFMPEG_WCFG_LIGHT, i == 0 ? NONE : ALL, sizeof(ALL));
        cfg[PION_FFMPEG_WCFG_LIGHT + BAD[i].cell] = BAD[i].value;
        EQ(writer(path, NAMES("matroska\0\0ffv1\0\0"), cfg), PION_FFMPEG_E_BAD_ARG);
        CHECK(access(path, F_OK) != 0);
        if (BAD[i].transfer != 0) { // nor of sound alone
            const int64_t track[PION_FFMPEG_ACFG_CELLS] = {RATE, 2};
            int64_t sound[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0};
            memcpy(sound + 1, cfg + 1, (PION_FFMPEG_WCFG_CELLS - 1) * sizeof(*cfg));
            sound[PION_FFMPEG_WCFG_TRACKS] = 1;
            memcpy(sound + PION_FFMPEG_WCFG_CELLS, track, sizeof(track));
            EQ(writer(path, NAMES("matroska\0\0\0\0\0pcm_s16le\0"), sound), PION_FFMPEG_E_BAD_ARG);
            CHECK(access(path, F_OK) != 0);
        }
    }

    // What a file says that cannot be counts as not said, each part for itself. Matroska's reader and writer leave
    // some of it out by themselves, MOV's hand on all.
    char from[512];
    make(at(from, "from.mkv"), NAMES("matroska\0\0ffv1\0bgr0\0\0pcm_s16le\0"), 0);
    for (int k = 0; k < 10; k++) {
        int bad = k % 5;
        at(path, k < 5 ? "bad.mkv" : "bad.mov");
        AVMasteringDisplayMetadata *d = av_mastering_display_metadata_alloc();
        CHECK(d != NULL);
        d->has_luminance = d->has_primaries = 1;
        for (int i = 0; i < 8; i++) {
            AVRational q = {(int)ALL[PION_FFMPEG_LIGHT_COLORS + i], 50000};
            *(i < 6 ? &d->display_primaries[i / 2][i % 2] : &d->white_point[i - 6]) = q;
        }
        d->max_luminance = (AVRational){bad == 1 ? 0 : 4000, 1};
        d->min_luminance = (AVRational){bad == 2 ? 4000 : 1, bad == 2 ? 1 : 200};
        if (bad >= 3) {
            *(bad == 3 ? &d->display_primaries[0][1] : &d->white_point[1]) = (AVRational){0, 1};
        }
        lay_out(from, path, AV_PKT_DATA_MASTERING_DISPLAY_METADATA, d, sizeof(*d), SQUARE);
        av_free(d);
        int64_t r = reader(path, 0, 0), got[PION_FFMPEG_LIGHT_CELLS];
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_light(r, 0, got), 1);
        for (int i = PION_FFMPEG_LIGHT_COLORS; i < PION_FFMPEG_LIGHT_CELLS; i++) {
            int left_out = i >= PION_FFMPEG_LIGHT_MAX ? bad == 1 || bad == 2 : bad >= 3;
            EQ(got[i], left_out ? 0 : ALL[i]);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        CHECK(unlink(path) == 0);
    }
    unlink(from);
}

enum { PW = 320, PH = 240, PASSED = 100 };

// Easy pictures, then ones that take many bits: grey, then noise that changes.
TEST_FAST static void hard_later(uint8_t *p, int frame) {
    uint32_t x = 1u + (uint32_t)frame;
    for (int i = 0; i < PW * PH; i++, p += 4) {
        x = x * 1664525u + 1013904223u;
        p[0] = p[1] = p[2] = frame < PASSED / 2 ? (uint8_t)(i % PW / 2 + frame) : (uint8_t)(100 + (x >> 26));
        p[3] = 255;
    }
}

// Writes `n` of them: pass 0 (of one), 1 or 2, whose statistics are at `stats`. Returns the first failure.
static int32_t pass(const char *path, const char *encoder, int number, const char *stats, int n, int64_t bit_rate) {
    static uint8_t rgba[PW * PH * 4];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, PW, PH, FPS, 1, bit_rate, 1};
    char names[1200];
    cfg[PION_FFMPEG_WCFG_PASS] = number;
    int len = snprintf(names, sizeof(names), "matroska%c%c%s%cyuv420p%c%c%s", 0, 0, encoder, 0, 0, 0, number > 0 ? stats : "");
    int64_t w = writer(number == 1 ? NULL : path, names, len + (number > 0), cfg);
    int32_t st = w < 0 ? (int32_t)w : 0;
    for (int i = 0; i < n && st == 0; i++) {
        hard_later(rgba, i);
        st = pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1);
        st = st < 0 ? st : 0;
    }
    st = st < 0 ? st : pion_ffmpeg_writer_finish(w);
    if (w > 0) {
        uint8_t *none = NULL;
        CHECK(number != 1 || pion_ffmpeg_writer_take(w, &none) == PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_writer_close(w), 0);
    }
    return st;
}

static int64_t bytes_of_file(const char *path) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL && fseek(f, 0, SEEK_END) == 0);
    int64_t n = ftell(f);
    fclose(f);
    return n;
}

// The second pass knows what comes: it is nearer to the bit rate asked for than one pass, which spends too much on the
// easy half or too little.
static void two_passes(const char *encoder) {
    enum { BIT_RATE = 3000000 }; // less, and even the coarsest noise takes more than its share
    char stats[512], one[512], two[512];
    at(stats, "passes.log");
    at(one, "one.mkv");
    at(two, "two.mkv");
    EQ(pass(one, encoder, 0, NULL, PASSED, BIT_RATE), 0);
    EQ(pass(NULL, encoder, 1, stats, PASSED, BIT_RATE), 0);
    CHECK(bytes_of_file(stats) > 0);
    EQ(pass(two, encoder, 2, stats, PASSED, BIT_RATE), 0);
    int64_t want = (int64_t)BIT_RATE / 8 * PASSED / FPS, a = bytes_of_file(one), b = bytes_of_file(two);
    printf("%s: %lld bytes in one pass, %lld in two, %lld asked for\n", encoder, (long long)a, (long long)b, (long long)want);
    CHECK(llabs(b - want) < want / 10 && llabs(b - want) < llabs(a - want));
    CHECK(unlink(one) == 0 && unlink(two) == 0 && unlink(stats) == 0);
}

static void test_passes(void) {
    char stats[512], out[512];
    at(stats, "passes.log");
    at(out, "out.mkv");
    static const char *const encoders[] = {"mpeg4", "mpeg2video"};
    for (int i = 0; i < 2; i++) {
        if (takes(PLAIN, i, 2)) {
            two_passes(encoders[i]);
        }
    }
    EQ(pass(out, "mpeg4", 2, stats, 1, 100000), AVERROR(ENOENT)); // no first pass
    EQ(pass(out, "ffv1", 2, stats, 1, 100000), PION_FFMPEG_E_NO_PASSES);
    EQ(pass(NULL, "ffv1", 1, stats, 1, 100000), PION_FFMPEG_E_NO_PASSES);
    EQ(pass(NULL, "mpeg4", 1, stats, 1, 0), PION_FFMPEG_E_BAD_ARG); // no bit rate
    EQ(pass(out, "mpeg4", 2, stats, 1, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pass(out, "mpeg4", 3, stats, 1, 100000), PION_FFMPEG_E_BAD_ARG);
    EQ(pass(out, "mpeg4", 2, "", 1, 100000), PION_FFMPEG_E_BAD_ARG);
    CHECK(access(stats, F_OK) != 0 && access(out, F_OK) != 0);
    char nowhere[600];
    snprintf(nowhere, sizeof(nowhere), "%s/none/passes.log", g_dir);
    EQ(pass(NULL, "mpeg4", 1, nowhere, 1, 100000), AVERROR(ENOENT)); // before a picture was encoded in vain

    // A first pass writes no file and takes no sound.
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 100000, 1, [PION_FFMPEG_WCFG_CELLS] = RATE, 2};
    cfg[PION_FFMPEG_WCFG_PASS] = 1;
    EQ(writer(out, NAMES("matroska\0\0mpeg4\0\0\0log"), cfg), PION_FFMPEG_E_BAD_ARG);
    cfg[PION_FFMPEG_WCFG_TRACKS] = 1;
    EQ(writer(NULL, NAMES("matroska\0\0mpeg4\0\0\0log\0\0"), cfg), PION_FFMPEG_E_BAD_ARG);

    // A film that goes on longer than it did fails, and one that is shorter does not.
    EQ(pass(NULL, "mpeg4", 1, stats, 10, 100000), 0);
    CHECK(pass(out, "mpeg4", 2, stats, 20, 100000) < 0);
    EQ(pass(out, "mpeg4", 2, stats, 8, 100000), 0);
    CHECK(unlink(out) == 0 && unlink(stats) == 0);

    // A full disk is told while there is work left to save.
    if (access("/dev/full", W_OK) == 0) {
        static uint8_t rgba[W * H * 4];
        const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 200000, 1, [PION_FFMPEG_WCFG_PASS] = 1};
        int64_t w = writer(NULL, NAMES("matroska\0\0mpeg4\0\0\0/dev/full"), cfg);
        CHECK(w > 0);
        int n = 0;
        int32_t st = 1;
        for (; n < 5000 && st == 1; n++) {
            paint(rgba, n % FRAMES);
            st = pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1);
        }
        EQ(st, AVERROR(ENOSPC));
        EQ(pion_ffmpeg_writer_close(w), 0);
    }
}

// With and without hardware the same pictures come at the same times, from the start and after a seek. Returns
// how many of them the hardware decoded.
static int both_ways_in(const char *path, int deep) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, deep}, a[9], b[9], got = 0;
    int64_t soft = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    cfg[PION_FFMPEG_RCFG_HARDWARE] = 1;
    int64_t hard = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(soft > 0 && hard > 0);
    int by_device = 0, most = 0;
    int64_t all = 0, count = 0;
    for (int from = 0; from < 3; from++) {
        if (from > 0) {
            EQ(pion_ffmpeg_reader_seek(soft, from * 210000), 0);
            EQ(pion_ffmpeg_reader_seek(hard, from * 210000), 0);
        }
        int n = 0;
        uint8_t *x = NULL, *y = NULL;
        for (; (got = pion_ffmpeg_reader_next(soft, &x, a)) > 0; n++) {
            EQ(pion_ffmpeg_reader_next(hard, &y, b), got);
            CHECK(memcmp(a, b, sizeof(a)) == 0);
            int64_t off = 0, values = deep ? got / 2 : got;
            for (int64_t i = 0; i < values; i++) {
                int d = deep ? abs(((uint16_t *)(void *)x)[i] - ((uint16_t *)(void *)y)[i]) : abs(x[i] - y[i]);
                off += d;
                most = d > most ? d : most;
            }
            CHECK(off <= (deep ? 514 : 2) * values);
            all += off;
            count += values;
            EQ(pion_ffmpeg_reader_hardware(soft), 0);
            by_device += pion_ffmpeg_reader_hardware(hard);
            pion_ffmpeg_free(x);
            pion_ffmpeg_free(y);
        }
        EQ(got, 0);
        EQ(pion_ffmpeg_reader_next(hard, &y, b), 0);
        CHECK(n > 5);
    }
    EQ(pion_ffmpeg_reader_close(soft), 0);
    EQ(pion_ffmpeg_reader_close(hard), 0);
    EQ(pion_ffmpeg_reader_hardware(hard), PION_FFMPEG_E_BAD_HANDLE);
    printf("both ways: off by %.3f on average and %d at most, of %d\n", (double)all / (double)count, most, deep ? 65535 : 255);
    return by_device;
}
static int both_ways(const char *path) { return both_ways_in(path, 0); }

#if defined(PION_FFMPEG_TESTING)
void pion_ffmpeg_test_device_fails(int picture, int packet, int64_t kept_bytes);
int pion_ffmpeg_test_has_device(int64_t h);
void pion_ffmpeg_test_uncut(int on);
void pion_ffmpeg_test_told(int64_t h, const char *option, int64_t told[4]);
int pion_ffmpeg_test_chip_is_full(int n);
void pion_ffmpeg_test_take_log(int on);

// What a reader gives: the time of everything, and of a picture what is on it and how bright it is (16 = one step).
enum { MOST = 400 };
typedef struct {
    int n[2]; // pictures, sound
    int64_t when[2][MOST];
    uint32_t what[MOST], level[MOST];
    int in_software[MOST];
} shown_t;

// `like`, unless NULL: how bright a picture is need not be asked again where it is the same.
static void show_all(int64_t h, const shown_t *like, shown_t *s) {
    int64_t got = 0, info[9];
    uint8_t *x = NULL;
    memset(s->n, 0, sizeof(s->n));
    while ((got = pion_ffmpeg_reader_next(h, &x, info)) > 0) {
        int sound = info[0] == PION_FFMPEG_KIND_AUDIO, i = s->n[sound]++;
        CHECK(i < MOST);
        s->when[sound][i] = info[1];
        if (!sound) {
            s->what[i] = av_crc(av_crc_get_table(AV_CRC_32_IEEE), 0, x, (size_t)got);
            s->in_software[i] = pion_ffmpeg_reader_hardware(h) == 0;
            if (like != NULL && i < like->n[0] && like->what[i] == s->what[i]) {
                s->level[i] = like->level[i];
            } else {
                int64_t sum = 0;
                for (int64_t at = 0; at < got; at++) {
                    sum += x[at];
                }
                s->level[i] = (uint32_t)(sum * 16 / got);
            }
        }
        pion_ffmpeg_free(x);
    }
    EQ(got, 0);
}

// A device that fails at some picture or packet, after a seek to `from` where that is not 0: the same pictures and
// sound come as without one, none twice, and the rest in software. Returns whether it failed at all. `soft` holds what
// comes without one from one call for the same file to the next; at first there is nothing in it.
static int device_lost(const char *path, int threads, int picture, int packet, int64_t from, shown_t *soft) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, threads}, b[9];
    if (soft->n[0] == 0) {
        int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
        CHECK(h > 0);
        EQ(from > 0 ? pion_ffmpeg_reader_seek(h, from) : 0, 0);
        show_all(h, NULL, soft);
        EQ(pion_ffmpeg_reader_close(h), 0);
        CHECK(soft->n[0] > 5);
    }
    cfg[PION_FFMPEG_RCFG_HARDWARE] = 1;
    pion_ffmpeg_test_device_fails(1 << 30, -1, 0); // a pretended one, if there is no other
    int64_t hard = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(hard > 0);
    uint8_t *y = NULL;
    if (from > 0) {
        for (int i = 0; i < 5; i++) { // so that something is kept that no longer counts
            CHECK(pion_ffmpeg_reader_next(hard, &y, b) > 0);
            pion_ffmpeg_free(y);
        }
        EQ(pion_ffmpeg_reader_seek(hard, from), 0);
    }
    pion_ffmpeg_test_device_fails(picture, packet, 0);
    // Around the failure the sound may come a little earlier or later among the pictures.
    static shown_t is;
    show_all(hard, soft, &is);
    for (int sound = 0; sound < 2; sound++) {
        EQ(is.n[sound], soft->n[sound]);
        CHECK(memcmp(is.when[sound], soft->when[sound], (size_t)is.n[sound] * sizeof(int64_t)) == 0);
    }
    for (int i = 0; i < is.n[0]; i++) {
        CHECK(is.in_software[i] ? is.what[i] == soft->what[i] : abs((int)is.level[i] - (int)soft->level[i]) <= 32);
    }
    // It is out of use for good, after a seek too.
    extern int pion_ffmpeg_test_has_device(int64_t h);
    int failed = !pion_ffmpeg_test_has_device(hard);
    if (failed) {
        EQ(pion_ffmpeg_reader_hardware(hard), 0);
        EQ(pion_ffmpeg_reader_seek(hard, 0), 0);
        CHECK(pion_ffmpeg_reader_next(hard, &y, b) > 0);
        pion_ffmpeg_free(y);
        EQ(pion_ffmpeg_reader_hardware(hard), 0);
    }
    pion_ffmpeg_test_device_fails(-1, -1, 0);
    EQ(pion_ffmpeg_reader_close(hard), 0);
    return failed;
}

// Whether this build has a device fail at place `i`: at a picture with one thread, at a packet with THREADS.
static int takes_place(int i, int by_packet) { return by_packet ? takes_threads(i, 3) : takes(PLAIN, i, 3); }

// Whatever the times of its pictures are, they say nothing about which of them came already.
static void device_lost_everywhere(const char *path, int frames) {
    static shown_t soft;
    soft.n[0] = 0;
    EQ(device_lost(path, 1, MOST, -1, 0, &soft), 0); // at none of them
    CHECK(soft.n[0] >= frames);
    for (int i = 0; i < 2 * soft.n[0]; i++) {
        int at = i / 2, by_packet = i % 2;
        CHECK(!takes_place(i, by_packet) ||
              device_lost(path, by_packet ? THREADS : 1, by_packet ? -1 : at, by_packet ? at : -1, 0, &soft));
    }
}

// The same for a file that is another one twice: each place fails one way in the first half and the other way in the
// second, since every try decodes all of it.
static void device_lost_in_turn(const char *path, int half_frames) {
    static shown_t soft;
    soft.n[0] = 0;
    EQ(device_lost(path, 1, MOST, -1, 0, &soft), 0);
    CHECK(soft.n[0] >= 2 * half_frames - 1);
    for (int i = 0; i < soft.n[0]; i++) {
        int by_packet = (i + i / half_frames) % 2;
        CHECK(!takes_place(i, by_packet) ||
              device_lost(path, by_packet ? THREADS : 1, by_packet ? -1 : i, by_packet ? i : -1, 0, &soft));
    }
}

static void device_lost_anywhere(const char *path) {
    static const int at[] = {0, 1, 2, 7, 12, 13, 14, 36, FRAMES - 2, FRAMES - 1};
    static shown_t soft, late;
    soft.n[0] = late.n[0] = 0;
    for (int several = 0; several < 2; several++) { // then pictures come packets later
        for (int i = 0; has_threads(several) && i < (int)(sizeof(at) / sizeof(at[0])); i++) {
            int threads = several ? THREADS : 1;
            CHECK(device_lost(path, threads, at[i], -1, 0, &soft) && device_lost(path, threads, -1, at[i], 0, &soft));
        }
    }
    CHECK(device_lost(path, 1, 2, -1, 420000, &late) && device_lost(path, THREADS, -1, 4, 420000, &late));
}

// Too much between two keyframes to keep: the device's error comes out, and nothing worse. After the next keyframe that
// fits (`roomy` pictures later there is room again), or after a seek, FFmpeg's own decoder can take over once more.
static void device_lost_for_good(const char *path, int roomy, int seek, int fails, int64_t end, int frames) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1}, info[9], got = 0;
    cfg[PION_FFMPEG_RCFG_HARDWARE] = 1;
    pion_ffmpeg_test_device_fails(1 << 30, -1, 1);
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    uint8_t *out = NULL;
    int n = 0;
    while ((got = pion_ffmpeg_reader_next(h, &out, info)) > 0) {
        pion_ffmpeg_free(out);
        if (info[0] == PION_FFMPEG_KIND_VIDEO && ++n == roomy) {
            pion_ffmpeg_test_device_fails(fails, -1, 0);
            EQ(seek ? pion_ffmpeg_reader_seek(h, 0) : 0, 0);
        }
    }
    EQ(got, end);
    EQ(n, end != 0 ? roomy + fails : seek ? roomy + frames : frames);
    pion_ffmpeg_test_device_fails(-1, -1, 0);
    EQ(pion_ffmpeg_reader_close(h), 0);
}

// A device that fails at some picture when no more than `kept_bytes` may be kept: how the film ends.
static void device_lost_small(const char *path, int picture, int64_t kept_bytes, int64_t end) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1}, info[9], got = 0;
    cfg[PION_FFMPEG_RCFG_HARDWARE] = 1;
    pion_ffmpeg_test_device_fails(picture, -1, kept_bytes);
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    uint8_t *out = NULL;
    while ((got = pion_ffmpeg_reader_next(h, &out, info)) > 0) {
        pion_ffmpeg_free(out);
    }
    EQ(got, end);
    pion_ffmpeg_test_device_fails(-1, -1, 0);
    EQ(pion_ffmpeg_reader_close(h), 0);
}
#else
static void device_lost_everywhere(const char *path, int frames) { (void)path, (void)frames; }
static void device_lost_in_turn(const char *path, int half_frames) { (void)path, (void)half_frames; }
static void device_lost_small(const char *path, int picture, int64_t kept_bytes, int64_t end) {
    (void)path, (void)picture, (void)kept_bytes, (void)end;
}
static void device_lost_anywhere(const char *path) { (void)path; }
static void device_lost_for_good(const char *path, int roomy, int seek, int fails, int64_t end, int frames) {
    (void)path, (void)roomy, (void)seek, (void)fails, (void)end, (void)frames;
}
#endif

// Copies the video of `from`; packet `same` gets the time of the one before it.
static void same_time(const char *from, const char *to, int same) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    EQ(avformat_open_input(&in, from, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0 && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = 0;
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    int64_t last = 0;
    for (int i = 0; av_read_frame(in, pkt) >= 0; av_packet_unref(pkt)) {
        if (pkt->stream_index == 0) {
            av_packet_rescale_ts(pkt, in->streams[0]->time_base, st->time_base);
            pkt->pts = pkt->dts = last = i++ == same ? last : pkt->pts;
            pkt->stream_index = 0;
            pkt->pos = -1;
            CHECK(av_write_frame(out, pkt) >= 0);
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
}

// A device that fails in files whose times tell little: they start over, two pictures have the same, or B-frames in AVI
// have none. Every picture position is still failed in turn; shorter clips with 2-3 GOPs keep O(n^2) small.
static void test_device_lost_times(void) {
    char path[512], other[512];
    make_frames(at(path, "one.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=6\nbf=2\0mp2\0"), 4000000, 16);
    FILE *f = fopen(at(other, "twice.ts"), "wb");
    int64_t len = 0;
    uint8_t *data = slurp(path, &len);
    CHECK(f != NULL && fwrite(data, 1, (size_t)len, f) == (size_t)len && fwrite(data, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
    free(data);
    device_lost_in_turn(other, 16);
    CHECK(unlink(path) == 0 && unlink(other) == 0);
    make_frames(at(path, "plain.mkv"), NAMES("matroska\0\0mpeg4\0\0g=100\0pcm_s16le\0"), 4000000, 16);
    same_time(path, at(other, "same.mkv"), 5);
    device_lost_everywhere(other, 16);
    CHECK(unlink(path) == 0 && unlink(other) == 0);
    make_frames(at(path, "b.avi"), NAMES("avi\0\0mpeg4\0\0g=6\nbf=2\0pcm_s16le\0"), 4000000, 18);
    device_lost_everywhere(path, 18);
    device_lost_for_good(path, 3, 0, 10, 0, 18); // there is room again from the next keyframe on
    CHECK(unlink(path) == 0);
    // Packets of a few bytes count for more than those, so that they are not kept without end either.
    make(at(path, "small.mkv"), NAMES("matroska\0\0mpeg4\0\0g=600\nsc_threshold=1000000000\nqmin=31\nqmax=31\0pcm_s16le\0"), 1000);
    device_lost_small(path, 40, 16000, AVERROR_EXTERNAL);
    CHECK(unlink(path) == 0);
    // Those before the last keyframe are let go: there is always room for the next ones.
    make_frames(at(path, "many.mkv"), NAMES("matroska\0\0mpeg4\0\0g=5\nsc_threshold=1000000000\nqmin=31\nqmax=31\0pcm_s16le\0"), 1000, 16);
    for (int i = 0; i < 16; i++) {
        device_lost_small(path, i, 4500, 0);
    }
    CHECK(unlink(path) == 0);
}

// What no hardware takes is decoded in software: FFV1 nowhere, MPEG-2 where there is no device.
static void test_hardware(void) {
    char path[512];
    make(at(path, "soft.mkv"), NAMES("matroska\0\0ffv1\0bgr0\0\0pcm_s16le\0"), 0);
    EQ(both_ways(path), 0);
    device_lost_anywhere(path);
    CHECK(unlink(path) == 0);
    make(at(path, "soft.ts"), NAMES("mpegts\0\0mpeg2video\0\0\0mp2\0"), 4000000);
    printf("MPEG-2: %d pictures decoded in hardware\n", both_ways(path));
    device_lost_anywhere(path);
    device_lost_for_good(path, 3, 0, 2, AVERROR_EXTERNAL, FRAMES);
    device_lost_for_good(path, 3, 0, 7, AVERROR_EXTERNAL, FRAMES); // the next keyframe (picture 10) is there, but not yet shown
    device_lost_for_good(path, 3, 0, 14, 0, FRAMES);
    device_lost_for_good(path, 3, 1, 0, 0, FRAMES);
    CHECK(unlink(path) == 0);
}

static void encoder_in(const char *encoder, const char *format, int variable_rate, int deep) {
    enum { DW = 320, DH = 240 };
    char path[512], names[128];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, DW, DH, FPS, 1, 2000000, 1, 0, 0, 0, 0, variable_rate, deep, 0, 0, 0, 0};
    if (!pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1)) {
        return;
    }
    int len = snprintf(names, sizeof(names), "%c%c%s%c%s%c", 0, 0, encoder, 0, format, 0);
    int64_t w = writer(at(path, "d.mp4"), names, len + 1, cfg);
    if (w < 0) {
        char why[128];
        pion_ffmpeg_strerror((int32_t)w, why, sizeof(why));
        printf("skipped: %s cannot run here (%s)\n", encoder, why);
        FILE *f = fopen(path, "rb");
        CHECK(f == NULL);
        return;
    }
    // Fields of other colours beside each other, all a little brighter from picture to picture.
    static uint16_t rgba[DW * DH * 4]; // of which 8 bits need half
    int64_t size = (int64_t)sizeof(rgba) / (deep ? 1 : 2);
    for (int i = 0; i < FRAMES; i++) {
        for (int at = 0; at < DW * DH * 4; at++) {
            int x = at / 4 % DW, k = at % 4, v = k == 3 ? 255 : (x < DW / 4 && k != 1) || (x >= DW / 4 * 3 && k != 2) ? 40 + k * 60 : 20 + i * 4;
            if (deep) {
                rgba[at] = (uint16_t)(v * 257);
            } else {
                ((uint8_t *)rgba)[at] = (uint8_t)v;
            }
        }
        EQ(pion_ffmpeg_writer_video(w, (const uint8_t *)rgba, size, variable_rate ? i * 40000 + i % 3 * 7000 : -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    if (strstr(encoder, "hevc") != NULL || strstr(encoder, "265") != NULL) {
        AVFormatContext *in = NULL;
        EQ(avformat_open_input(&in, path, NULL, NULL), 0);
        EQ(in->streams[0]->codecpar->codec_tag, MKTAG('h', 'v', 'c', '1')); // the tag that Apple's players take
        CHECK(in->streams[0]->codecpar->extradata_size > 0);
        avformat_close_input(&in);
    }
    int64_t r = reader(path, 1, 0);
    CHECK(r > 0);
    int n = 0;
    int64_t info[16], got = 0;
    uint8_t *out = NULL;
    for (; (got = pion_ffmpeg_reader_next(r, &out, info)) > 0; n++) {
        EQ(got, DW * DH * 4);
        int64_t due = n * 40000 + (variable_rate ? n % 3 * 7000 : 0);
        if (llabs(info[1] - due) > (variable_rate ? 16 : 0)) {
            EQ(info[1], due);
        }
        CHECK(near(out[(DH / 2 * DW + DW / 2) * 4 + 1], 20 + n * 4, 8));
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(n, FRAMES);
    EQ(pion_ffmpeg_reader_close(r), 0);
    n = both_ways_in(path, deep);
    device_lost_anywhere(path);
    CHECK(unlink(path) == 0);
    printf("ok %s %s%s%s, %d pictures decoded in hardware\n", encoder, format, variable_rate ? ", variable rate" : "", deep ? ", 10 bits" : "", n);
}

#if defined(PION_FFMPEG_TESTING)
int64_t pion_ffmpeg_test_hevc_tag(const char *format, const uint8_t *header, int64_t len);

// `hvc1`, which Apple's players need, only where the container knows it and the header holds all three sets.
static void test_hevc_tag(void) {
    const int64_t hvc1 = MKTAG('h', 'v', 'c', '1');
    static const uint8_t annex[] = {0, 0, 0, 1, 0x40, 1, 12, 0, 0, 1, 0x42, 1, 1, 0, 0, 1, 0x44, 1, 0xC1}; // VPS, SPS, PPS
    static const uint8_t sei[] = {0, 0, 0, 1, 0x4E, 1, 5, 0, 0, 1, 0x26, 1, 1};
    uint8_t hvcc[23 + 3 * 8] = {1};
    hvcc[22] = 3;
    for (int i = 0; i < 3; i++) {
        memcpy(hvcc + 23 + 8 * i, ((uint8_t[]){(uint8_t)(0xA0 + i), 0, 1, 0, 3, (uint8_t)(0x40 + 2 * i), 1, 9}), 8);
    }
    static const char *const takes[] = {"mp4", "mov", "hls", "dash", "segment", "stream_segment"};
    static const char *const others[] = {"ipod", "matroska", "mpegts", "avi", "hevc", "tee"};
    for (size_t i = 0; i < sizeof(takes) / sizeof(takes[0]); i++) {
        int64_t tag = pion_ffmpeg_test_hevc_tag(takes[i], annex, sizeof(annex));
        if (tag == -1) {
            printf("skipped: the tag of HEVC in %s, no such muxer\n", takes[i]);
            continue;
        }
        EQ(tag, hvc1);
        EQ(pion_ffmpeg_test_hevc_tag(takes[i], hvcc, sizeof(hvcc)), hvc1);
        EQ(pion_ffmpeg_test_hevc_tag(takes[i], NULL, 0), 0);
        EQ(pion_ffmpeg_test_hevc_tag(takes[i], sei, sizeof(sei)), 0);
        hvcc[22] = 4; // the last list is missing
        EQ(pion_ffmpeg_test_hevc_tag(takes[i], hvcc, sizeof(hvcc)), 0);
        hvcc[22] = 3;
        for (int64_t n = 0; n < (int64_t)sizeof(hvcc); n++) {
            EQ(pion_ffmpeg_test_hevc_tag(takes[i], hvcc, n), 0); // cut short
        }
        for (int64_t n = 0; n <= 16; n++) {
            EQ(pion_ffmpeg_test_hevc_tag(takes[i], annex, n), 0); // no PPS yet
        }
        for (int k = 0; k < 3; k++) { // one list is empty, as from an encoder that sends its sets with the pictures
            hvcc[23 + 8 * k + 2] = 0;
            EQ(pion_ffmpeg_test_hevc_tag(takes[i], hvcc, sizeof(hvcc)), 0);
            hvcc[23 + 8 * k + 2] = 1;
        }
    }
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        CHECK(pion_ffmpeg_test_hevc_tag(others[i], annex, sizeof(annex)) <= 0);
    }
}
#endif

// An encoder that not every machine has: skipped where it cannot be opened.
static void test_encoder(const char *encoder, const char *format) {
    encoder_in(encoder, format, 0, 0);
    encoder_in(encoder, format, 1, 0);
    if (strncmp(encoder, "hevc", 4) == 0) {
        encoder_in(encoder, format, 0, 1);
    }
}

// Ten pictures of 640x360 that are hard to make small.
static void noisy_film(const char *path, const char *format, const char *encoder, const char *options, int64_t bits) {
    enum { NW = 640, NH = 360 };
    char names[256];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, NW, NH, FPS, 1, bits, 1};
    int len = snprintf(names, sizeof(names), "%s%c%c%s%c%c%s", format, 0, 0, encoder, 0, 0, options);
    int64_t w = writer(path, names, len + 1, cfg);
    CHECK(w > 0);
    static uint8_t rgba[NW * NH * 4];
    uint32_t dice = 1;
    int calm = strcmp(encoder, "libopenh264") == 0 ? 4 : 1; // of the most noise it makes as much with any number of bits
    for (int i = 0; i < 10; i++) {
        for (size_t k = 0; k < sizeof(rgba); k++) {
            dice = dice * 1664525u + 1013904223u;
            rgba[k] = k % 4 == 3 ? 255 : (uint8_t)((dice >> 24) / calm);
        }
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

// FFmpeg lists the encoder of Media Foundation on every Windows, also where that is not there (Windows Server, the N editions,
// Wine). Asked with a bit rate, so that nothing of ours can be what keeps it from opening.
static int has_mf(void) {
    char path[512], why[128];
    if (!pion_ffmpeg_has_codec("h264_mf", 7, 1)) {
        return 0;
    }
    int64_t w = writer(at(path, "mf.mp4"), NAMES("mp4\0\0h264_mf\0\0"),
                       (int64_t[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS]){1, 640, 360, FPS, 1, 2000000, 1});
    if (w > 0) {
        EQ(pion_ffmpeg_writer_close(w), 0);
        CHECK(unlink(path) == 0);
        return 1;
    }
    pion_ffmpeg_strerror((int32_t)w, why, sizeof(why));
    printf("skipped: h264_mf cannot run here (%s)\n", why);
    return 0;
}

// A build of ours tells of cards of NVIDIA only where there is one, the system's FFmpeg what it was built with.
#if defined(PION_FFMPEG_BUILD)
enum { IS_OURS = 1 };
#else
enum { IS_OURS = 0 };
#endif
static int has_cuda(void) {
    AVBufferRef *device = NULL;
    int rc = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_CUDA, NULL, NULL, 0);
    av_buffer_unref(&device);
    return rc >= 0;
}

static int64_t size_and_gone(const char *path) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL && fseek(f, 0, SEEK_END) == 0);
    int64_t size = ftell(f);
    fclose(f);
    CHECK(unlink(path) == 0);
    return size;
}

static int64_t noisy(const char *encoder, const char *options, int64_t bits) {
    char path[512];
    noisy_film(at(path, "noisy.mp4"), "mp4", encoder, options, bits);
    return size_and_gone(path);
}

#if defined(PION_FFMPEG_TESTING)
// A film of 640x360 that has only begun, with this encoder; 0 where it cannot work.
static int64_t begun(const char *encoder, const char *options, int64_t bits, char path[512]) {
    char names[256];
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, 640, 360, FPS, 1, bits, 1};
    int len = snprintf(names, sizeof(names), "mp4%c%c%s%c%c%s", 0, 0, encoder, 0, 0, options);
    int64_t w = writer(at(path, "begun.mp4"), names, len + 1, cfg);
    return w > 0 ? w : 0;
}

static void end_begun(int64_t w, const char *path) {
    EQ(pion_ffmpeg_writer_close(w), 0);
    CHECK(unlink(path) == 0);
}

// Whether an encoder that this build has can work on this machine. `encoder_in` says so where one cannot.
static int is_at_hand(const char *encoder, const char *options) {
    char path[512];
    int64_t w = begun(encoder, options, 0, path);
    if (w > 0) {
        end_begun(w, path);
    }
    return w > 0;
}
#endif

// The encoders that take one number of bits for every size, or a very small one, when nobody says how many: they get some
// that fit the size. Whatever a caller says of it stands.
static void test_usual_bits(void) {
    const double small = pow(640.0 * 360 / (1920 * 1080), 0.75) * pow(FPS / 30.0, 0.75); // beside 1920x1080 at 30 a second
#if !defined(PION_FFMPEG_BUILD)
    const char *lib = getenv("PION_FFMPEG_TEST_OPENH264"); // the system's needs Cisco's library, loaded by `test_openh264`
    int has_openh264 = lib != NULL && *lib != 0;
#else
    int has_openh264 = 1;
#endif
    const int mf = has_mf();
#if defined(PION_FFMPEG_TESTING)
    // What the encoder is told, and not how large the file gets: while other programs use the chip of a Mac too, it makes
    // half as many bytes of the same film, or a quarter more.
    int by_chip = 0, quality = 0;
#if defined(__APPLE__) && TARGET_OS_OSX
    by_chip = is_at_hand("h264_videotoolbox", "allow_sw=0"); // a virtual machine may have none
#if defined(__aarch64__)
    quality = by_chip ? 65 * FF_QP2LAMBDA : 0; // Apple's software knows none
#endif
#endif
    // `own`: an option that only this encoder has, which is `ours` when nobody says how good, else `theirs`.
    const struct {
        const char *encoder, *own;
        double bits;
        int quality, qmin, ours, theirs;
    } TOLD[] = {{"libopenh264", NULL, 20e6, 0, 24, -1, -1},
                {"h264_mf", "quality", 20e6, 0, 0, 65, -1},
                {"h264_videotoolbox", "require_sw", 14e6, quality, 0, !by_chip, !by_chip},
                {"hevc_videotoolbox", "require_sw", 5e6, quality, 0, 0, 0},
                {"h264_nvenc", "cq", 0, 0, 0, 26, 0}, // of a card, by its quality alone
                {"hevc_nvenc", "cq", 0, 0, 0, 28, 0},
                {"av1_nvenc", "cq", 0, 0, 0, 32, 0}};
    for (size_t i = 0; i < sizeof(TOLD) / sizeof(TOLD[0]); i++) {
        const char *encoder = TOLD[i].encoder;
        if ((i == 0 && !has_openh264) || !pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1) || (i == 1 && !mf) ||
            (i >= 3 && !is_at_hand(encoder, ""))) {
            continue; // the chip of a Mac may not do HEVC, and does not for an Intel program on Apple's processor
        }
        const int64_t usual = (int64_t)(TOLD[i].bits * small), few = usual > 0 ? usual / 16 : 300000;
        const int64_t bits[] = {0, few, 0}, want[] = {usual, few, 400000};
        for (int k = 0; k < 3; k++) { // nothing is said; a `bit_rate`; the encoder's own word for it
            char path[512];
            int64_t told[4], w = begun(encoder, k == 2 ? "b=400000" : "", bits[k], path);
            CHECK(w > 0);
            pion_ffmpeg_test_told(w, TOLD[i].own, told);
            end_begun(w, path);
            printf("%s: told %lld bits, quality %lld, qmin %lld, %s %lld\n", encoder, (long long)told[0], (long long)told[1],
                   (long long)told[2], TOLD[i].own != NULL ? TOLD[i].own : "none", (long long)told[3]);
            EQ(told[0], want[k]);
            EQ(told[1], k == 0 ? TOLD[i].quality : 0);
            CHECK(TOLD[i].qmin == 0 || (told[2] == TOLD[i].qmin) == (k == 0));
            EQ(told[3], k == 0 ? TOLD[i].ours : TOLD[i].theirs);
        }
    }
#endif
    // What comes of it, with the two that make the same file every time.
    static const char *const FILES[][2] = {{"libopenh264", "qmin=24"}, {"h264_mf", "rate_control=quality\nquality=65"}};
    for (size_t i = 0; i < sizeof(FILES) / sizeof(FILES[0]); i++) {
        const char *encoder = FILES[i][0];
        if ((i == 0 && !has_openh264) || !pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1) || (i == 1 && !mf)) {
            continue;
        }
        int64_t usual = (int64_t)(20e6 * small), size = noisy(encoder, "", 0), same = noisy(encoder, FILES[i][1], usual);
        int64_t less = noisy(encoder, "", usual / 16), said = noisy(encoder, "b=400000", 0);
        printf("%s: %lld bytes when nothing is said, %lld with %lld bits, %lld with a sixteenth, %lld with 400000\n", encoder,
               (long long)size, (long long)same, (long long)usual, (long long)less, (long long)said);
        EQ(size, same);
        CHECK(less < size && said < size);
    }
}

// Without a name for the encoder an MP4, a MOV and a Matroska file of a build of ours hold H.264, though FFmpeg itself takes
// MPEG-4 when it has no x264. High, and with a keyframe often enough to go to any place.
static void test_usual_h264(void) {
#if defined(PION_FFMPEG_BUILD)
    enum { NW = 320, NH = 180, N = 260 };
    static const char *const FILES[] = {"usual.mp4", "usual.mov", "usual.mkv"};
    if (avcodec_find_encoder(AV_CODEC_ID_H264) == NULL) {
        printf("skipped: the usual encoder of H.264, none here\n");
        return;
    }
    for (size_t k = 0; k < sizeof(FILES) / sizeof(FILES[0]); k++) {
        const int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, NW, NH, FPS, 1, 0, 1};
        static uint8_t rgba[NW * NH * 4];
        char path[512];
        int64_t w = writer(at(path, FILES[k]), NAMES("\0\0\0\0"), cfg);
        CHECK(w > 0);
        for (int i = 0; i < N; i++) {
            memset(rgba, 40 + i / 4, sizeof(rgba));
            EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        AVFormatContext *in = NULL;
        AVPacket *pkt = av_packet_alloc();
        CHECK(pkt != NULL && avformat_open_input(&in, path, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
        EQ(in->streams[0]->codecpar->codec_id, AV_CODEC_ID_H264);
        int keys = 0, all = 0;
        for (; av_read_frame(in, pkt) == 0; av_packet_unref(pkt)) {
            keys += (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            all++;
        }
        EQ(all, N);
        if (strcmp(avcodec_find_encoder(AV_CODEC_ID_H264)->name, "libopenh264") == 0) {
#if !defined(_WIN32) // there it may be the system's
            EQ(in->streams[0]->codecpar->profile, 100);
            CHECK(keys >= 2);
#endif
        }
        printf("%s: H.264, profile %d, %d keyframes in %d pictures\n", FILES[k], in->streams[0]->codecpar->profile, keys, all);
        av_packet_free(&pkt);
        avformat_close_input(&in);
        CHECK(unlink(path) == 0);
    }
#endif
}

// Nor does Matroska's sound need a name in a build of ours: AC-3 where that is encoded, else AAC.
static void test_usual_sound(void) {
#if defined(PION_FFMPEG_BUILD)
    enum { RATE_IN = 48000 };
    static int16_t pcm[RATE_IN * 2];
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {[PION_FFMPEG_WCFG_TRACKS] = 1, [PION_FFMPEG_WCFG_CELLS] = RATE_IN, 2, 0};
    char path[512];
    int64_t w = writer(at(path, "usual.mka"), NAMES("\0\0\0\0\0\0"), cfg);
    CHECK(w > 0);
    for (int i = 0; i < RATE_IN; i++) {
        pcm[i * 2] = pcm[i * 2 + 1] = (int16_t)((i % 100 - 50) * 100);
    }
    EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    AVFormatContext *in = NULL;
    CHECK(avformat_open_input(&in, path, NULL, NULL) == 0);
    enum AVCodecID usual = av_guess_format("matroska", NULL, NULL)->audio_codec;
    EQ(in->streams[0]->codecpar->codec_id, avcodec_find_encoder(usual) != NULL ? usual : AV_CODEC_ID_AAC);
    avformat_close_input(&in);
    CHECK(unlink(path) == 0);
#endif
}

// What a build of ours lacks is said with the line that gets it, and only by such a build.
static int64_t graph1(const char *text);

// Says `lacks`, and how to change to the FFmpeg called `other` where this is ours.
static void lacks_here(int32_t code, const char *lacks, const char *other) {
    char why[512], line[64];
    snprintf(line, sizeof(line), "prebuilt = \"%s\"", other);
    pion_ffmpeg_strerror(code, why, sizeof(why));
    CHECK(strstr(why, lacks) != NULL);
#if defined(PION_FFMPEG_BUILD) && (defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__)) || (defined(__APPLE__) && TARGET_OS_OSX))
    CHECK(strstr(why, "[link.dep.ffmpeg]") != NULL && strcmp(why + strlen(why) - strlen(line), line) == 0); // all of it
    CHECK((strstr(why, "under the GPL") != NULL) == (strcmp(other, "gpl") == 0));
#else
    CHECK(strstr(why, "prebuilt") == NULL);
#endif
}

// The names on one of the lists of `elsewhere`. `all`: this FFmpeg is the one that has them.
static void lacks_these(const char *const *names, size_t n, const char *other, int all) {
    const int64_t of[PION_FFMPEG_WCFG_CELLS] = {1, 64, 64, FPS, 1, 0, 1};
    for (size_t i = 0; i < n; i++) {
        char path[512], said[64], config[64] = "mp4";
        int is_encoder = strncmp(names[i], "lib", 3) == 0;
        if (is_encoder ? avcodec_find_encoder_by_name(names[i]) != NULL : avfilter_get_by_name(names[i]) != NULL) {
            continue;
        }
        CHECK(!all);
        snprintf(said, sizeof(said), "no %s %s", is_encoder ? "encoder" : "filter", names[i]);
        if (is_encoder) {
            int len = 5 + snprintf(config + 5, sizeof(config) - 5, "%s", names[i]) + 3; // as NAMES(..): empty ones behind it
            EQ(writer(at(path, "none.mp4"), config, len, of), PION_FFMPEG_E_NO_CODEC);
        } else {
            EQ(graph1(names[i]), PION_FFMPEG_E_NO_FILTER);
        }
        lacks_here(is_encoder ? PION_FFMPEG_E_NO_CODEC : PION_FFMPEG_E_NO_FILTER, said, other);
    }
}

static void test_elsewhere(void) {
    const int64_t of[PION_FFMPEG_WCFG_CELLS] = {1, 64, 64, FPS, 1, 0, 1};
    char path[512];
    EQ(writer(at(path, "none.mp4"), NAMES("mp4\0\0libx264_of_another_build\0\0"), of), PION_FFMPEG_E_NO_CODEC);
    lacks_here(PION_FFMPEG_E_NO_CODEC, "no encoder libx264_of_another_build", "none");
    static const char *const WITH_TEXT[] = {PION_FFMPEG_TEXT_HAS}, *const WITH_GPL[] = {PION_FFMPEG_GPL_HAS};
    int is_gpl = 0, has_text = 0;
#if defined(PION_FFMPEG_BUILD) // which of them the system's has, GPL or not, is for others to say
    is_gpl = strstr(avutil_license(), "LGPL") == NULL;
    has_text = is_gpl || avfilter_get_by_name(WITH_TEXT[0]) != NULL;
#endif
    lacks_these(WITH_TEXT, FF_ARRAY_ELEMS(WITH_TEXT), "text", has_text);
    lacks_these(WITH_GPL, FF_ARRAY_ELEMS(WITH_GPL), "gpl", is_gpl);
}

static int load_openh264(const char *path) { return pion_ffmpeg_load_openh264(path, (int64_t)strlen(path)); }

// PION_FFMPEG_TEST_OPENH264: Cisco's library, for an FFmpeg that takes it.
// PION_FFMPEG_TEST_NOT_OPENH264: libraries that are not, with `:` between them.
// PION_FFMPEG_TEST_OPENH264_COPY: a second file of Cisco's library.
static void test_openh264(void) {
    const char *lib = getenv("PION_FFMPEG_TEST_OPENH264");
    const char *others = getenv("PION_FFMPEG_TEST_NOT_OPENH264");
    const char *copy = getenv("PION_FFMPEG_TEST_OPENH264_COPY");
    EQ(pion_ffmpeg_load_openh264("libopenh264.so", 3), PION_FFMPEG_E_BAD_ARG);
    CHECK(pion_ffmpeg_load_openh264("/nonexistent/libopenh264.so", 27) < 0);
#if defined(PION_FFMPEG_BUILD) && (defined(__linux__) || defined(_WIN32)) && !defined(__ANDROID__)
    CHECK(pion_ffmpeg_has_codec("libopenh264", 11, 1)); // ours is inside, so it works before any is loaded
    test_encoder("libopenh264", "");
#endif
    if (lib != NULL && *lib != 0) {
        // Before a good one, and after it, when the encoder works whatever is named.
        for (int after = 0; after < 2; after++) {
            EQ(load_openh264("/bin/sh"), AVERROR_INVALIDDATA);
            char path[512];
            for (const char *p = others; p != NULL && *p != 0; p += *p == ':') {
                size_t n = strcspn(p, ":");
                CHECK(n < sizeof(path));
                memcpy(path, p, n);
                path[n] = 0;
                p += n;
                printf("not OpenH264: %s\n", path);
                EQ(load_openh264(path), AVERROR_INVALIDDATA);
            }
            EQ(load_openh264(lib), 0);
        }
        if (copy != NULL) {
            EQ(load_openh264(copy), AVERROR(EEXIST)); // the encoder would go on with the first
        }
        test_encoder("libopenh264", "");
    }
}

// The next picture; 0 at the end. `grey` is taken from its middle, `red` from its corner.
static int picture(int64_t r, int64_t *info, int *grey, uint8_t red[4]) {
    uint8_t *out = NULL;
    int64_t n = pion_ffmpeg_reader_next(r, &out, info);
    if (n == 0) {
        return 0;
    }
    if (n < 0) {
        EQ(n, 1);
    }
    EQ(info[0], PION_FFMPEG_KIND_VIDEO);
    EQ(n, info[3] * info[4] * 4);
    const uint8_t *mid = out + (info[4] * 3 / 4 * info[3] + info[3] * 3 / 4) * 4;
    *grey = mid[1];
    EQ(mid[3], 255);
    memcpy(red, out + (info[4] / 10 * info[3] + info[3] / 10) * 4, 4);
    pion_ffmpeg_free(out);
    return 1;
}

static void test_lossy(void) {
    char path[512];
    int64_t info[16];
    int grey = 0;
    uint8_t red[4];
    int64_t r = reader(at(path, "b.mp4"), 1, 0);
    CHECK(r > 0);
    int n = 0;
    for (; picture(r, info, &grey, red); n++) {
        EQ(info[1], n * 40000);
        CHECK(near(grey, 20 + n * 4, 6));
        CHECK(near(red[0], 200, 16) && near(red[1], 30, 16) && near(red[2], 30, 16));
    }
    EQ(n, FRAMES);
    // Any position, also back from the end: the picture shown then, whatever the keyframes are.
    static const int to[] = {31, 0, 49, 12, 13, 11};
    for (int i = 0; i < 6; i++) {
        EQ(pion_ffmpeg_reader_seek(r, to[i] * 40000 + 15000), 0);
        CHECK(picture(r, info, &grey, red));
        EQ(info[1], to[i] * 40000);
        CHECK(near(grey, 20 + to[i] * 4, 6));
    }
    EQ(pion_ffmpeg_reader_seek(r, 60000000), 0);
    EQ(picture(r, info, &grey, red), 0);
    EQ(pion_ffmpeg_reader_seek(r, -1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // From memory, scaled by width alone, audio resampled to mono.
    int64_t len = 0;
    uint8_t *data = slurp(path, &len);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 32, 0, 0, 0, 1};
    r = pion_ffmpeg_reader_open_bytes(data, len, cfg);
    CHECK(r > 0);
    CHECK(picture(r, info, &grey, red));
    EQ(info[3], 32);
    EQ(info[4], 24);
    CHECK(near(red[0], 200, 16));
    EQ(pion_ffmpeg_reader_close(r), 0);
    int64_t mono[PION_FFMPEG_RCFG_CELLS] = {0, 1, 0, 0, 16000, 1, 1};
    r = pion_ffmpeg_reader_open_bytes(data, len, mono);
    CHECK(r > 0);
    int64_t samples = 0, end = 0;
    uint8_t *out = NULL;
    while ((len = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        EQ(info[0], PION_FFMPEG_KIND_AUDIO);
        EQ(info[5], 16000);
        EQ(info[6], 1);
        EQ(len, info[7] * 2);
        CHECK(near((int)info[1], (int)end, 1000));
        end = info[1] + info[2];
        samples += info[7];
        pion_ffmpeg_free(out);
    }
    EQ(len, 0);
    CHECK(near((int)samples, 32000, 1100)); // 2 s and at most the encoder's padding
    EQ(pion_ffmpeg_reader_close(r), 0);
    free(data);
}

// MPEG-TS has no index, and B-frames come out of order: still the very picture, for every one.
static void test_no_index(void) {
    char path[512];
    int64_t info[16];
    int grey = 0;
    uint8_t red[4];
    int64_t r = reader(at(path, "c.ts"), 1, 1);
    CHECK(r > 0);
    int64_t first = -1;
    for (int i = 0; i < FRAMES + 1; i++) {
        int n = i == 0 ? 0 : (i * 23) % FRAMES;
        uint8_t *out = NULL;
        EQ(pion_ffmpeg_reader_seek(r, n == 0 ? 0 : first + n * 40000 + 15000), 0);
        do { // past the sound
            pion_ffmpeg_free(out);
            CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
        } while (info[0] != PION_FFMPEG_KIND_VIDEO);
        first = first < 0 ? info[1] : first;
        CHECK(near((int)info[1], (int)first + n * 40000, 20));
        CHECK(near(out[(H * 3 / 4 * W + W * 3 / 4) * 4], 20 + n * 4, 6));
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    r = reader(path, 1, 0);
    EQ(pion_ffmpeg_reader_seek(r, 60000000), 0);
    EQ(picture(r, info, &grey, red), 0);
    EQ(pion_ffmpeg_reader_seek(r, 0), 0);
    CHECK(picture(r, info, &grey, red) && near(grey, 20, 6));
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// Truncated and damaged input ends or fails, whatever it is; never a crash or an endless loop.
static void test_damaged(void) {
    char path[512];
    int64_t len = 0;
    uint8_t *data = slurp(at(path, "b.mp4"), &len);
    uint8_t *bad = malloc((size_t)len);
    CHECK(bad != NULL);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    uint32_t seed = 7;
    for (int round = 0; round < 24; round++) {
        memcpy(bad, data, (size_t)len);
        int64_t n = round % 4 == 0 ? len * (round + 1) / 25 : len;
        for (int i = 0; i < round * 4; i++) {
            seed = seed * 1103515245u + 12345u;
            bad[(seed >> 8) % (uint32_t)n] = (uint8_t)(seed >> 3);
        }
        int64_t r = pion_ffmpeg_reader_open_bytes(bad, n, cfg);
        CHECK(r != 0);
        if (r < 0) {
            continue;
        }
        int errors = 0;
        for (int i = 0; i < 2000 && errors < 50; i++) {
            int64_t info[9];
            uint8_t *out = NULL;
            int64_t got = pion_ffmpeg_reader_next(r, &out, info);
            if (got == 0) {
                break;
            }
            CHECK((got > 0) == (out != NULL));
            errors += got < 0;
            pion_ffmpeg_free(out);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    free(bad);
    free(data);
}

static void test_refusals(void) {
    char path[512], other[1200];
    int64_t info[16];
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    CHECK(reader("/nonexistent/x.mp4", 1, 1) == -2); // ENOENT
    // A path, never a URL: no such file, or on Windows no valid name.
#if defined(_WIN32)
    int64_t none = reader("http://127.0.0.1:9/x.mp4", 1, 1);
    CHECK(none == -22 || none == -2); // the second is wine's answer
#else
    EQ(reader("http://127.0.0.1:9/x.mp4", 1, 1), -2);
#endif
    EQ(pion_ffmpeg_reader_open("a\0b", 3, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_open("", 0, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_open(NULL, 0, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_open_bytes(NULL, 5, cfg), PION_FFMPEG_E_BAD_ARG);
    CHECK(pion_ffmpeg_reader_open_bytes((const uint8_t *)"not a video at all", 18, cfg) < 0);
    cfg[PION_FFMPEG_RCFG_WIDTH] = 60000;
    cfg[PION_FFMPEG_RCFG_HEIGHT] = 60000;
    EQ(pion_ffmpeg_reader_open("x", 1, cfg), PION_FFMPEG_E_LIMIT);
    cfg[PION_FFMPEG_RCFG_WIDTH] = -1;
    EQ(pion_ffmpeg_reader_open("x", 1, cfg), PION_FFMPEG_E_BAD_ARG);

    // A playlist in memory cannot make the process read a file.
    cfg[PION_FFMPEG_RCFG_WIDTH] = cfg[PION_FFMPEG_RCFG_HEIGHT] = 0;
    snprintf(other, sizeof(other), "ffconcat version 1.0\nfile '%s'\n", at(path, "b.mp4"));
    int64_t r = pion_ffmpeg_reader_open_bytes((const uint8_t *)other, (int64_t)strlen(other), cfg);
    CHECK(r < 0);
    snprintf(other, sizeof(other), "#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:2,\nfile:%s\n#EXT-X-ENDLIST\n", path);
    r = pion_ffmpeg_reader_open_bytes((const uint8_t *)other, (int64_t)strlen(other), cfg);
    CHECK(r < 0);

    // Only looking: no decoder, no frames.
    r = reader(path, 0, 0);
    CHECK(r > 0);
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_reader_next(r, &out, info), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_writer_finish(r), PION_FFMPEG_E_BAD_HANDLE); // a reader is no writer
    EQ(pion_ffmpeg_writer_close(r), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_close(r), 0);
    static const int64_t forged[] = {0, -1, 1, 65536, INT64_MAX};
    for (int i = 0; i < 5; i++) {
        EQ(pion_ffmpeg_reader_seek(forged[i], 0), PION_FFMPEG_E_BAD_HANDLE);
        EQ(pion_ffmpeg_reader_close(forged[i]), PION_FFMPEG_E_BAD_HANDLE);
    }

    int64_t w[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    at(path, "refused.mp4");
    EQ(writer(path, NAMES("\0\0no_such_encoder\0\0"), w), PION_FFMPEG_E_NO_CODEC);
    EQ(writer(path, NAMES("\0\0aac\0\0"), w), PION_FFMPEG_E_BAD_ARG);
    EQ(writer(path, NAMES("\0\0mpeg4\0rgb24\0"), w), PION_FFMPEG_E_BAD_ARG);
    EQ(writer(path, NAMES("\0\0mpeg4\0\0no_such_option=1"), w), PION_FFMPEG_E_BAD_OPTION);
    EQ(writer(path, NAMES("\0\0mpeg4\0\0g"), w), PION_FFMPEG_E_BAD_ARG);
    EQ(writer(path, NAMES("\0\0mpeg4\0"), w), PION_FFMPEG_E_BAD_ARG); // four names
    CHECK(writer(path, NAMES("no_such_format\0\0mpeg4\0\0"), w) < 0);
    w[PION_FFMPEG_WCFG_WIDTH] = W + 1;
    EQ(writer(path, NAMES("\0\0mpeg4\0\0"), w), PION_FFMPEG_E_BAD_ARG); // odd with 4:2:0
    w[PION_FFMPEG_WCFG_WIDTH] = 0;
    EQ(writer(path, NAMES("\0\0mpeg4\0\0"), w), PION_FFMPEG_E_BAD_ARG);
    w[PION_FFMPEG_WCFG_VIDEO] = 0;
    EQ(writer(path, NAMES("\0\0mpeg4\0\0"), w), PION_FFMPEG_E_BAD_ARG); // nothing to write
    CHECK(access(path, F_OK) != 0);                                     // and no file came of it
    CHECK(pion_ffmpeg_has_codec("mpeg4", 5, 1) == 1 && pion_ffmpeg_has_codec("no_such", 7, 0) == 0);
}

// Explicit times go to frame slots; a taken slot drops the picture. No sound here.
static void test_times(void) {
    char path[512];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    static uint8_t rgba[W * H * 4];
    static const int64_t give[] = {0, 45000, 50000, 200000, 190000, -1};
    static const int taken[] = {1, 1, 0, 1, 0, 1};
    static const int64_t back[] = {0, 40000, 200000, 240000};
    int64_t w = writer(at(path, "t.mkv"), NAMES("\0\0ffv1\0\0"), cfg);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_audio(w, 0, rgba, 4), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_writer_video(w, rgba, 4, -1), PION_FFMPEG_E_BAD_ARG); // refused, and still usable
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), INT64_MAX), PION_FFMPEG_E_BAD_ARG);
    for (int i = 0; i < 6; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), give[i]), taken[i]);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    int64_t r = reader(path, 1, 1);
    int64_t info[16];
    int grey = 0;
    uint8_t red[4];
    for (int i = 0; i < 4; i++) {
        CHECK(picture(r, info, &grey, red));
        EQ(info[1], back[i]);
    }
    EQ(picture(r, info, &grey, red), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // 44.1 kHz mono into an encoder that is given the rate it takes.
    int64_t only[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, [PION_FFMPEG_WCFG_CELLS] = 44100, 1, 0};
    w = writer(at(path, "s.wav"), NAMES("\0\0\0\0\0\0"), only);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_audio(w, 0, rgba, 3), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_writer_audio(w, 0, NULL, 0), 0);
    EQ(pion_ffmpeg_writer_audio(w, 0, rgba, sizeof(rgba)), 0);
    EQ(pion_ffmpeg_writer_close(w), 0); // not finished: freed all the same
}

// Copies `from` packet by packet; from packet `first` on, all are `by` ticks later.
static void shift(const char *from, const char *to, const char *format, int first, int64_t by) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    EQ(avformat_open_input(&in, from, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, format, to) >= 0);
    for (unsigned i = 0; i < in->nb_streams; i++) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[i]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = in->streams[i]->time_base;
    }
    out->avoid_negative_ts = 0;
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    int rc = 0;
    for (int i = 0; rc >= 0 && av_read_frame(in, pkt) >= 0; i++) {
        int s = pkt->stream_index;
        av_packet_rescale_ts(pkt, in->streams[s]->time_base, out->streams[s]->time_base);
        pkt->pts += i >= first ? by : 0;
        pkt->dts += i >= first ? by : 0;
        pkt->pos = -1;
        rc = av_write_frame(out, pkt); // may refuse the time: then the file ends here
        av_packet_unref(pkt);
    }
    av_write_trailer(out);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
}

// A file may name any time: none makes a sum overflow (UBSan looks), and those given are within 2^60.
static void test_far_times(void) {
    static const int64_t far[] = {INT64_MAX - (INT64_C(1) << 40), INT64_MIN + (INT64_C(1) << 40), INT64_C(1) << 61,
                                  -(INT64_C(1) << 61), INT64_C(9300000000000000), INT64_C(1) << 53, INT64_C(1) << 50,
                                  -(INT64_C(1) << 50)};
    static const int64_t to[] = {-1, 0, 1000000, INT64_C(1) << 58, INT64_C(1) << 60};
    const int64_t limit = INT64_C(1) << 60;
    char from[512], path[512];
    int opened = 0, refused = 0;
    at(from, "b.mp4");
    at(path, "far.bin");
    for (int k = 0; k < 8 * 2 * 2; k++) {
        if (!takes(ASAN, k, 5)) {
            continue;
        }
        int nut = k / 2 % 2; // whose muxer aborts on more than a quarter
        shift(from, path, nut ? "nut" : "matroska", k % 2 * 40, far[k / 4] / (nut ? 4 : 1));
        int64_t r = reader(path, 1, 1);
        if (r < 0) {
            refused++;
            continue;
        }
        opened++;
        for (int i = 0; i < 5; i++) {
            if (to[i] >= 0) {
                pion_ffmpeg_reader_seek(r, to[i]); // whether it can is the container's matter
            }
            for (int n = 0; n < 400; n++) {
                int64_t info[9];
                uint8_t *out = NULL;
                if (pion_ffmpeg_reader_next(r, &out, info) <= 0) {
                    break;
                }
                pion_ffmpeg_free(out);
                CHECK(info[1] >= -limit - 1000000 && info[1] <= limit && info[2] >= 0 && info[2] <= limit);
            }
        }
        EQ(pion_ffmpeg_reader_seek(r, limit + 1), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    CHECK(!has_all(ASAN) || (opened > 0 && refused > 0));
}

static const int64_t ONE_VIDEO[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};

static int64_t graph(const char *text, const char *labels, int64_t labels_len, const int64_t *cfg) {
    static char names[4096];
    size_t n = strlen(text) + 1;
    CHECK(n + (size_t)labels_len <= sizeof(names));
    memcpy(names, text, n);
    memcpy(names + n, labels, (size_t)labels_len);
    return pion_ffmpeg_filter_open(names, (int64_t)n + labels_len, cfg);
}

static int64_t graph1(const char *text) { return graph(text, NAMES("in"), ONE_VIDEO); }

// PION_FFMPEG_TEST_ENCODER: an H.264 encoder that has to work here. A file is decoded, filtered and encoded
// with it into an MP4, which is then read back; where that cannot be done the test fails, it never skips.
// PION_FFMPEG_TEST_KEEP: where the MP4 is moved to afterwards, for a look with other programs.
static void test_transcode(void) {
    enum { DW = 320, DH = 240 };
    const char *encoder = getenv("PION_FFMPEG_TEST_ENCODER");
    if (encoder == NULL || *encoder == 0) {
        return;
    }
    char from[512], to[512], names[256], codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, DW, DH, FPS, 1, 2000000, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const char *options = strcmp(encoder, "h264_mf") == 0 ? "hw_encoding=0" : "";
    if (!pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1)) {
        fprintf(stderr, "this FFmpeg has no encoder %s\n", encoder);
        exit(1);
    }
    if (access(at(from, "a.mkv"), F_OK) != 0) {
        make(from, NAMES("matroska\0\0ffv1\0bgr0\0\0pcm_s16le\0"), 0);
    }
    int64_t r = reader(from, 1, 0);
    CHECK(r > 0);
    int64_t f = graph1("hflip,scale=320:240");
    CHECK(f > 0);
    int len = snprintf(names, sizeof(names), "mp4%c%c%s%c%c%s", 0, 0, encoder, 0, 0, options);
    pion_ffmpeg_set_log_level(40); // names the system's encoder in the output
    int64_t w = writer(at(to, "h.mp4"), names, len + 1, cfg);
    pion_ffmpeg_set_log_level(-8);
    if (w <= 0) {
        EQ(w, 1);
    }
    int64_t info[16], got = 0;
    uint8_t *out = NULL;
    int sent = 0, ended = 0;
    for (;;) {
        got = pion_ffmpeg_filter_next(f, &out, info);
        if (got > 0) {
            EQ(got, DW * DH * 4);
            EQ(pion_ffmpeg_writer_video(w, out, got, info[1]), 1);
            pion_ffmpeg_free(out);
            sent++;
            continue;
        }
        EQ(got, 0);
        if (info[0] == 0) {
            break;
        }
        CHECK(!ended);
        got = pion_ffmpeg_reader_next(r, &out, info);
        if (got == 0) {
            EQ(pion_ffmpeg_filter_end(f, 0), 0);
            ended = 1;
            continue;
        }
        EQ(got, W * H * 4);
        EQ(pion_ffmpeg_filter_video(f, 0, out, got, W, H, info[1]), 1);
        pion_ffmpeg_free(out);
    }
    EQ(sent, FRAMES);
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);

    r = reader(to, 1, 0);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_info(r, info, codec), 1);
    int64_t duration = info[0];
    CHECK(near((int)duration, 2000000, 40000));
    EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
    CHECK(strcmp(codec, "h264") == 0);
    EQ(info[1], DW);
    EQ(info[2], DH);
    int n = 0;
    for (; (got = pion_ffmpeg_reader_next(r, &out, info)) > 0; n++) {
        EQ(got, DW * DH * 4);
        EQ(info[1], n * 40000);
        CHECK(near(out[(DH / 2 * DW + DW / 2) * 4 + 1], 20 + n * 4, 8));
        const uint8_t *corner = out + (10 * DW + DW - 10) * 4; // the red one, mirrored
        CHECK(corner[0] > 150 && corner[1] < 80);
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(n, FRAMES);
    EQ(pion_ffmpeg_reader_close(r), 0);
    const char *keep = getenv("PION_FFMPEG_TEST_KEEP");
    CHECK((keep != NULL && *keep != 0 ? rename(to, keep) : unlink(to)) == 0);
    printf("ok decode, filter, %s, MP4 and back: %d frames of %dx%d, %.2f s, %s\n", encoder, n, DW, DH,
           (double)duration / 1e6, codec);
}

// What is written on the frame that came out last, "" if nothing is: `key` and its value, or whether it is there.
static int noted(int64_t f, const char *key, const char **value) {
    static char text[4096];
    uint8_t *notes = NULL;
    int64_t n = pion_ffmpeg_filter_notes(f, &notes);
    CHECK(n >= 0 && n < (int64_t)sizeof(text) && notes != NULL);
    memcpy(text, notes, (size_t)n);
    pion_ffmpeg_free(notes);
    int found = 0;
    for (int64_t at = 0; at < n;) {
        const char *name = text + at;
        at += (int64_t)strlen(name) + 1;
        CHECK(at < n);
        if (strcmp(name, key) == 0) {
            found = 1;
            *value = text + at;
        }
        at += (int64_t)strlen(text + at) + 1;
    }
    return *key == 0 ? n > 0 : found;
}

// A filter's notes belong to the frame that came out last: none before the first, none after the end.
static void test_filter_notes(void) {
    static uint8_t rgba[W * H * 4];
    int64_t info[9];
    uint8_t *out = NULL;
    const char *value = NULL;
    EQ(pion_ffmpeg_filter_notes(0, &out), PION_FFMPEG_E_BAD_HANDLE);
    int64_t f = graph1("metadata=add:key=lavfi.first:value=100:enable='not(mod(n,2))'");
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_notes(f, NULL), PION_FFMPEG_E_BAD_ARG);
    CHECK(!noted(f, "", &value));
    int sent = 0, got = 0;
    for (;;) {
        int64_t n = pion_ffmpeg_filter_next(f, &out, info);
        if (n == 0 && info[0] == 0) {
            break;
        }
        if (n == 0) {
            EQ(info[0], -1);
            if (sent == 4) {
                EQ(pion_ffmpeg_filter_end(f, 0), 0);
                continue;
            }
            paint(rgba, sent++);
            EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, PION_FFMPEG_UNKNOWN), 1);
            continue;
        }
        CHECK(n > 0);
        pion_ffmpeg_free(out);
        EQ(noted(f, "lavfi.first", &value), got % 2 == 0);
        if (got % 2 == 0) {
            CHECK(strcmp(value, "100") == 0);
        }
        got++;
    }
    EQ(got, 4);
    CHECK(!noted(f, "", &value));
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_filter_notes(f, &out), PION_FFMPEG_E_BAD_HANDLE);
}

// The only picture of a file in memory, which has to be of that size. Free it with pion_ffmpeg_free.
static uint8_t *picture_in(const uint8_t *data, int64_t len, int w, int h) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1}, info[9];
    uint8_t *out = NULL, *more = NULL;
    int64_t r = pion_ffmpeg_reader_open_bytes(data, len, cfg);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_next(r, &out, info), (int64_t)w * h * 4);
    CHECK(info[3] == w && info[4] == h);
    EQ(pion_ffmpeg_reader_next(r, &more, info), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return out;
}

// How far two pictures are apart on average, in hundredths of a step, colours only.
static int64_t apart(const uint8_t *a, const uint8_t *b, int64_t len) {
    int64_t sum = 0;
    for (int64_t i = 0; i < len; i++) {
        sum += i % 4 == 3 ? 0 : abs(a[i] - b[i]);
    }
    return sum * 100 / (len / 4 * 3);
}

// Soft ramps of all colours, with `turn` in one of them.
static void ramps(uint8_t *p, int w, int h, int turn) {
    for (int i = 0; i < w * h; i++, p += 4) {
        p[0] = (uint8_t)(i % w * 255 / (w - 1));
        p[1] = (uint8_t)(i / w * 255 / (h - 1));
        p[2] = (uint8_t)turn;
        p[3] = 255;
    }
}

#define ENCODE(p, w, h, f, q, out) pion_ffmpeg_encode_image(p, (int64_t)(w) * (h) * 4, w, h, f, (int64_t)strlen(f), q, out)

static void test_images(void) {
    enum { IW = 65, IH = 723 }; // odd, and high enough for the matrix of HD, which these formats do not know
    static uint8_t rgba[IW * IH * 4];
    uint8_t *file = NULL, *back = NULL;
    ramps(rgba, IW, IH, 40);
    if (pion_ffmpeg_has_codec("mjpeg", 5, 1) == 1) {
        int64_t fine = ENCODE(rgba, IW, IH, "jpeg", 90, &file);
        CHECK(fine > 4 && file[0] == 0xFF && file[1] == 0xD8 && file[fine - 2] == 0xFF && file[fine - 1] == 0xD9);
        back = picture_in(file, fine, IW, IH);
        CHECK(apart(rgba, back, (int64_t)sizeof(rgba)) < 200);
        pion_ffmpeg_free(back);
        pion_ffmpeg_free(file);
        int64_t rough = ENCODE(rgba, IW, IH, "jpeg", 20, &file);
        CHECK(rough > 0 && rough < fine);
        pion_ffmpeg_free(file);
    }
    for (int i = 0; i < IW * IH; i++) {
        rgba[i * 4 + 3] = (uint8_t)(i % 256);
    }
    static const char *const KINDS[][2] = {{"png", "png"}, {"webp", "libwebp"}};
    for (int k = 0; k < 2; k++) {
        const char *format = KINDS[k][0], *encoder = KINDS[k][1];
        int64_t n = ENCODE(rgba, IW, IH, format, 90, &file);
        if (pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1) != 1) {
            EQ(n, PION_FFMPEG_E_NO_CODEC);
            printf("skipped: %s, no encoder\n", format);
            continue;
        }
        CHECK(n > 0);
        back = picture_in(file, n, IW, IH);
        if (k == 0) {
            CHECK(memcmp(rgba, back, sizeof(rgba)) == 0);
        }
        for (int i = 3; i < (int)sizeof(rgba); i += 4) {
            EQ(back[i], rgba[i]);
        }
        pion_ffmpeg_free(back);
        pion_ffmpeg_free(file);
    }
    EQ(ENCODE(rgba, IW, IH, "gif", 90, &file), PION_FFMPEG_E_BAD_ARG);
    EQ(ENCODE(rgba, IW, IH, "png", 0, &file), PION_FFMPEG_E_BAD_ARG);
    EQ(ENCODE(rgba, IW, IH, "png", 101, &file), PION_FFMPEG_E_BAD_ARG);
    EQ(ENCODE(rgba, 0, IH, "png", 90, &file), PION_FFMPEG_E_BAD_ARG);
    EQ(ENCODE(NULL, IW, IH, "png", 90, &file), PION_FFMPEG_E_BAD_ARG);
    EQ(ENCODE(rgba, IW, IH, "png", 90, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_encode_image(rgba, 8, IW, IH, "png", 3, 90, &file), PION_FFMPEG_E_BAD_ARG);
    EQ(ENCODE(rgba, 1 << 20, 1 << 20, "png", 90, &file), PION_FFMPEG_E_LIMIT);
    CHECK(file == NULL);
}

// Pictures whose colours have nothing in common: with the same 256 for all they would be far off.
static void test_gif(void) {
    static uint8_t rgba[W * H * 4];
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1};
    uint8_t *file = NULL, *out = NULL;
    int64_t info[9];
    if (pion_ffmpeg_has_codec("gif", 3, 1) != 1) {
        printf("skipped: GIF, no encoder\n");
        return;
    }
    int64_t w = pion_ffmpeg_writer_open(NULL, 0, NAMES("gif\0\0\0\0"), cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
    CHECK(w > 0);
    for (int i = 0; i < 6; i++) {
        ramps(rgba, W, H, i * 51);
        memset(rgba, 0, 4); // a corner to see through
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    int64_t n = pion_ffmpeg_writer_take(w, &file);
    CHECK(n > 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    int64_t r = pion_ffmpeg_reader_open_bytes(file, n, rcfg);
    CHECK(r > 0);
    for (int i = 0; i < 6; i++) {
        ramps(rgba, W, H, i * 51);
        EQ(pion_ffmpeg_reader_next(r, &out, info), (int64_t)sizeof(rgba));
        EQ(info[1], i * 40000);
        EQ(out[3], 0);
        EQ(out[7], 255);
        int64_t off = apart(rgba + 4, out + 4, (int64_t)sizeof(rgba) - 4);
        if (off >= 800) {
            EQ(off, 0);
        }
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_reader_next(r, &out, info), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // Closing a GIF writer (memory or file) or remuxer before its trailer must not leak the muxer's `prev_pkt`.
    w = pion_ffmpeg_writer_open(NULL, 0, NAMES("gif\0\0\0\0"), cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
    CHECK(w > 0);
    for (int i = 0; i < 2; i++) {
        ramps(rgba, W, H, i * 51);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_close(w), 0);

    char gif_path[512];
    at(gif_path, "gif_abort.gif");
    w = pion_ffmpeg_writer_open(gif_path, (int64_t)strlen(gif_path), NAMES("gif\0\0\0\0"), cfg, NULL, 0,
                                (int64_t[2]){0}, NULL, 0);
    CHECK(w > 0);
    for (int i = 0; i < 2; i++) {
        ramps(rgba, W, H, i * 51);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_close(w), 0);
    struct stat left;
    CHECK(stat(gif_path, &left) == 0 && left.st_size > 1000); // the first picture, which the second one sent on its way
    unlink(gif_path);

    at(gif_path, "gif_remux_abort.gif");
    int64_t rm = pion_ffmpeg_remux_open(gif_path, (int64_t)strlen(gif_path), "gif", 3, PION_FFMPEG_COPY_ALL, NULL, 0, 0);
    CHECK(rm > 0);
    int64_t actual = 0;
    EQ(pion_ffmpeg_remux_add(rm, NULL, 0, file, n, 0, PION_FFMPEG_UNKNOWN, 0, &actual), 0);
    EQ(pion_ffmpeg_remux_start(rm), 0);
    int64_t rinfo[3];
    EQ(pion_ffmpeg_remux_step(rm, 0, rinfo), 1);
    EQ(pion_ffmpeg_remux_step(rm, 0, rinfo), 1);
    EQ(pion_ffmpeg_remux_close(rm), 0);
    unlink(gif_path);

    pion_ffmpeg_free(file);
}

// Writes one picture at each of `times`, with `kept` telling which of them fit, and one a frame after the last. Then
// looks when they are shown.
static void variable(const char *names, int64_t names_len, const int64_t *times, const int *kept, int n, int64_t off) {
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 2000000, 1, 0, 0, 0, 0, 1};
    static uint8_t rgba[W * H * 4];
    uint8_t *file = NULL, *out = NULL;
    int64_t info[9], due[16];
    int count = 0;
    int64_t w = pion_ffmpeg_writer_open(NULL, 0, names, names_len, cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
    if (w <= 0) {
        EQ(w, 1);
    }
    for (int i = 0; i < n; i++) {
        paint(rgba, count);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), times[i]), kept[i]);
        if (kept[i]) {
            due[count++] = times[i];
        }
    }
    paint(rgba, count);
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    due[count] = due[count - 1] + 1000000 / FPS;
    count++;
    EQ(pion_ffmpeg_writer_finish(w), 0);
    int64_t len = pion_ffmpeg_writer_take(w, &file);
    CHECK(len > 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    int64_t r = pion_ffmpeg_reader_open_bytes(file, len, rcfg);
    CHECK(r > 0);
    for (int i = 0; i < count; i++) {
        EQ(pion_ffmpeg_reader_next(r, &out, info), (int64_t)sizeof(rgba));
        if (llabs(info[1] - due[i]) > off) {
            EQ(info[1], due[i]);
        }
        int grey = out[(W * H / 2 + W / 2) * 4];
        CHECK(abs(grey - (20 + i * 4)) <= 3); // the right one
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_reader_next(r, &out, info), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    pion_ffmpeg_free(file);
}

// Writes a picture at each of `times`, until one is not taken: what the first call that fails gave, or the end.
static int32_t hours_apart(const char *names, int64_t names_len, const int64_t *times, int n) {
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0, 0, 1};
    static uint8_t rgba[W * H * 4];
    int64_t w = pion_ffmpeg_writer_open(NULL, 0, names, names_len, cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
    CHECK(w > 0);
    int32_t rc = 1;
    for (int i = 0; i < n && rc == 1; i++) {
        rc = pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), times[i]);
    }
    rc = rc < 0 ? rc : pion_ffmpeg_writer_finish(w);
    EQ(pion_ffmpeg_writer_close(w), 0);
    return rc;
}

// The next picture of a rate that is finer than what the container counts in: none is lost.
static void faster_than_the_container(void) {
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, 250, 1, 0, 1, 0, 0, 0, 0, 1};
    static uint8_t rgba[W * H * 4];
    uint8_t *file = NULL, *out = NULL;
    int64_t info[9], rcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1}, got = 0;
    int64_t w = pion_ffmpeg_writer_open(NULL, 0, NAMES("gif\0\0\0\0"), cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
    CHECK(w > 0);
    for (int i = 0; i < 10; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    int64_t len = pion_ffmpeg_writer_take(w, &file);
    EQ(pion_ffmpeg_writer_close(w), 0);
    int64_t r = pion_ffmpeg_reader_open_bytes(file, len, rcfg);
    CHECK(r > 0);
    int n = 0;
    for (; (got = pion_ffmpeg_reader_next(r, &out, info)) > 0; n++) {
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(n, 10);
    EQ(pion_ffmpeg_reader_close(r), 0);
    pion_ffmpeg_free(file);
}

// How large a film of a wanted bit rate gets, of more pictures than `TIMES` in the bridge. Those of a variable rate
// have to come back with their times.
static int64_t size_at(const char *names, int64_t names_len, int variable_rate) {
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 200000, THREADS, 0, 0, 0, 0, variable_rate};
    static uint8_t rgba[W * H * 4];
    uint8_t *file = NULL;
    uint32_t noise = 1;
    int64_t w = pion_ffmpeg_writer_open(NULL, 0, names, names_len, cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
    CHECK(w > 0);
    for (int i = 0; i < 300; i++) {
        for (size_t k = 0; k < sizeof(rgba); k++) {
            noise = noise * 1664525u + 1013904223u;
            rgba[k] = (uint8_t)(noise >> 24);
        }
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), i * (int64_t)(1000000 / FPS) + i % 3 * 7000), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    int64_t len = pion_ffmpeg_writer_take(w, &file);
    EQ(pion_ffmpeg_writer_close(w), 0);
    int64_t info[9], rcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    int64_t r = pion_ffmpeg_reader_open_bytes(file, len, rcfg);
    CHECK(r > 0);
    for (int i = 0; i < 300; i++) {
        uint8_t *out = NULL;
        EQ(pion_ffmpeg_reader_next(r, &out, info), (int64_t)sizeof(rgba));
        int64_t due = i * (int64_t)(1000000 / FPS) + (variable_rate ? i % 3 * 7000 : 0);
        if (llabs(info[1] - due) > 16) {
            EQ(info[1], due);
        }
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    pion_ffmpeg_free(file);
    return len;
}

// Pictures that keep their times instead of going to the frames of a rate.
static void test_variable_rate(void) {
    static const int64_t TIMES[] = {0, 13000, 100000, 100400, 101000, 512000, 2000000};
    static const int IN_MS[] = {1, 1, 1, 0, 1, 1, 1}, FINER[] = {1, 1, 1, 1, 1, 1, 1};
    variable(NAMES("matroska\0\0ffv1\0bgr0\0"), TIMES, IN_MS, 7, 500); // counts milliseconds
    variable(NAMES("mp4\0\0mpeg4\0\0qmax=4"), TIMES, FINER, 7, 16);
    variable(NAMES("mov\0\0mpeg4\0\0bf=2\nqmax=4"), TIMES, FINER, 7, 16);
    variable(NAMES("ipod\0\0mpeg4\0\0qmax=4"), TIMES, FINER, 7, 16); // .m4v
    variable(NAMES("mpegts\0\0mpeg2video\0\0bf=2\nqmax=4"), TIMES, FINER, 7, 16); // whose encoder knows few rates
    if (pion_ffmpeg_has_codec("gif", 3, 1) == 1) {
        // Hundredths of a second, and some versions read a single one as ten, as browsers do.
        static const int64_t APART[] = {0, 33000, 100000, 100400, 101000, 512000, 2000000};
        static const int IN_CS[] = {1, 1, 1, 0, 0, 1, 1};
        variable(NAMES("gif\0\0\0\0"), APART, IN_CS, 7, 5000);
        faster_than_the_container();
    }
    // MP4 has 32 bits for how long a picture stays, nine hours by the clock of 25 a second.
    static const int64_t S = 1000000, NEAR[] = {0, 32000 * S, 32001 * S}, FAR[] = {0, 33000 * S, 33001 * S};
    static const int ALL[] = {1, 1, 1}, STEPS = 6;
    variable(NAMES("mp4\0\0mpeg4\0\0qmax=4"), NEAR, ALL, 3, 16);
    EQ(hours_apart(NAMES("mp4\0\0mpeg4\0\0"), FAR, 3), PION_FFMPEG_E_BAD_ARG);
    EQ(hours_apart(NAMES("mov\0video_track_timescale=1000000\0mpeg4\0\0"), NEAR, 3), PION_FFMPEG_E_BAD_ARG);
    EQ(hours_apart(NAMES("matroska\0\0mpeg4\0\0"), FAR, 3), 0);
    // Pictures out of order also have to be decoded within that time before they are shown.
    int64_t steps[6];
    for (int i = 0; i < STEPS; i++) {
        steps[i] = i * 20000 * S;
    }
    EQ(hours_apart(NAMES("mp4\0\0mpeg4\0\0"), steps, STEPS), 0);
    EQ(hours_apart(NAMES("mp4\0\0mpeg4\0\0bf=2"), steps, STEPS), PION_FFMPEG_E_CONTAINER);
    static const char *const COUNTING[] = {"mpeg4", "mjpeg"}; // one holds back for the order, one in its threads
    for (int i = 0; i < 2; i++) {
        if (!takes_threads(i, 2)) {
            continue;
        }
        char names[64];
        int n = snprintf(names, sizeof(names), "mov%c%c%s%c%c%s", 0, 0, COUNTING[i], 0, 0, i == 0 ? "bf=2" : "") + 1;
        int64_t fixed = size_at(names, n, 0), own = size_at(names, n, 1);
        // With threads the rate control hears late how large a picture became, on a busy machine later still (10% seen).
        // The mistake makes 44% and 238%.
        if (llabs(fixed - own) > fixed / 4) {
            EQ(own, fixed); // the encoder took a tick of the clock for a picture
        }
    }

    // A container that knows a fixed rate only. No file is made.
    char path[512];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1, 0, 0, 0, 0, 1};
    EQ(writer(at(path, "fixed.avi"), NAMES("\0\0mpeg4\0\0"), cfg), PION_FFMPEG_E_CONTAINER);
    cfg[PION_FFMPEG_WCFG_VIDEO] = 0;
    EQ(writer(path, NAMES("mp4\0\0\0\0"), cfg), PION_FFMPEG_E_BAD_ARG);
    CHECK(access(path, F_OK) != 0);
}

// What is written into memory is what a file would hold.
static void test_memory(void) {
    static uint8_t rgba[W * H * 4];
    static const int64_t none[2] = {0};
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 500000, 1};
    char path[512];
    uint8_t *data = NULL;
    int64_t w[2];
    static const char *const FORMATS[][2] = {{"mp4", "mpeg4"}, {"flv", "flv"}}; // FLV fills in its header at the end
    for (int f = 0; f < 2; f++) {
        char names[64];
        int64_t names_len = snprintf(names, sizeof(names), "%s%c%c%s%c%c", FORMATS[f][0], 0, 0, FORMATS[f][1], 0, 0) + 1;
        if (pion_ffmpeg_has_codec(FORMATS[f][1], (int64_t)strlen(FORMATS[f][1]), 1) != 1) {
            printf("skipped: %s in memory, no encoder\n", FORMATS[f][0]);
            continue;
        }
        w[0] = writer(at(path, "same.bin"), names, names_len, cfg);
        w[1] = pion_ffmpeg_writer_open(NULL, 0, names, names_len, cfg, NULL, 0, none, NULL, 0);
        for (int k = 0; k < 2; k++) {
            CHECK(w[k] > 0);
            for (int i = 0; i < 10; i++) {
                paint(rgba, i);
                EQ(pion_ffmpeg_writer_video(w[k], rgba, sizeof(rgba), -1), 1);
            }
            EQ(pion_ffmpeg_writer_take(w[k], &data), PION_FFMPEG_E_STATE);
            EQ(pion_ffmpeg_writer_finish(w[k]), 0);
        }
        EQ(pion_ffmpeg_writer_take(w[0], &data), PION_FFMPEG_E_STATE); // that one is a file
        EQ(pion_ffmpeg_writer_close(w[0]), 0);
        int64_t len = 0, n = pion_ffmpeg_writer_take(w[1], &data);
        uint8_t *file = slurp(path, &len);
        EQ(n, len);
        CHECK(memcmp(data, file, (size_t)len) == 0);
        free(file);
        pion_ffmpeg_free(data);
        EQ(pion_ffmpeg_writer_take(w[1], &data), PION_FFMPEG_E_STATE); // once
        EQ(pion_ffmpeg_writer_take(w[1], NULL), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_writer_close(w[1]), 0);
        EQ(pion_ffmpeg_writer_take(w[1], &data), PION_FFMPEG_E_BAD_HANDLE);
        CHECK(unlink(path) == 0);
    }

    // Given up before the end, and what cannot be written there.
    w[0] = pion_ffmpeg_writer_open(NULL, 0, NAMES("mp4\0\0mpeg4\0\0"), cfg, NULL, 0, none, NULL, 0);
    CHECK(w[0] > 0);
    EQ(pion_ffmpeg_writer_close(w[0]), 0);
    EQ(pion_ffmpeg_writer_open(NULL, 0, NAMES("\0\0mpeg4\0\0"), cfg, NULL, 0, none, NULL, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_writer_open(NULL, 0, NAMES("null\0\0mpeg4\0\0"), cfg, NULL, 0, none, NULL, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_writer_open(NULL, 0, NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0"), cfg, NULL, 0, none, NULL, 0), PION_FFMPEG_E_BAD_ARG);
    if (av_guess_format("psp", NULL, NULL) != NULL) { // a small build leaves these out
        EQ(pion_ffmpeg_writer_open(NULL, 0, NAMES("psp\0movflags=+faststart\n\0mpeg4\0\0"), cfg, NULL, 0, none, NULL, 0), PION_FFMPEG_E_BAD_ARG);
    }
    if (av_guess_format("f4v", NULL, NULL) != NULL) {
        EQ(pion_ffmpeg_writer_open(NULL, 0, NAMES("f4v\0movflags=+faststart\n\0mpeg4\0\0"), cfg, NULL, 0, none, NULL, 0), PION_FFMPEG_E_BAD_ARG);
    }
    if (av_guess_format("ismv", NULL, NULL) != NULL) {
        w[0] = pion_ffmpeg_writer_open(NULL, 0, NAMES("ismv\0movflags=+faststart\n\0mpeg4\0\0"), cfg, NULL, 0, none, NULL, 0);
        CHECK(w[0] > 0); // written in pieces, without an index to move
        EQ(pion_ffmpeg_writer_close(w[0]), 0);
    }
    w[0] = pion_ffmpeg_writer_open(NULL, 0, NAMES("mp4\0movflags=+frag_keyframe\n\0mpeg4\0\0"), cfg, NULL, 0, none, NULL, 0);
    CHECK(w[0] > 0);
    EQ(pion_ffmpeg_writer_close(w[0]), 0);
    cfg[PION_FFMPEG_WCFG_INDEX_FIRST] = 1;
    EQ(pion_ffmpeg_writer_open(NULL, 0, NAMES("mp4\0\0mpeg4\0\0"), cfg, NULL, 0, none, NULL, 0), PION_FFMPEG_E_BAD_ARG);
    unlink(path);
}

static void test_filter(void) {
    static uint8_t rgba[W * H * 4];
    static const int64_t two[] = {2, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0,
                                  PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    int64_t info[9];
    uint8_t *out = NULL;
    int64_t f = graph("[b][a]hstack,vflip", NAMES("a\0b"), two);
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_output(f, info), 0);
    EQ(info[0], PION_FFMPEG_KIND_VIDEO);
    EQ(info[1], 2 * W);
    EQ(info[2], H);
    EQ(info[3], FPS * info[4]);
    int sent[2] = {0, 0}, got = 0;
    for (;;) {
        int64_t n = pion_ffmpeg_filter_next(f, &out, info);
        if (n == 0 && info[0] == 0) {
            break;
        }
        if (n == 0) {
            EQ(info[0], -1);
            int i = (int)info[1];
            CHECK(i == 0 || i == 1);
            if (sent[i] == 5) {
                EQ(pion_ffmpeg_filter_end(f, i), 0);
                continue;
            }
            paint(rgba, sent[i]++ + i * 20);
            EQ(pion_ffmpeg_filter_video(f, i, rgba, sizeof(rgba), W, H, PION_FFMPEG_UNKNOWN), 1);
            continue;
        }
        EQ(n, 2 * W * H * 4);
        EQ(info[1], got * 40000);
        EQ(info[2], 40000);
        // Upside down, `b` on the left: its corner is now at the bottom.
        EQ(out[0], 20 + (20 + got) * 4);
        EQ(out[(W + 1) * 4], 20 + got * 4);
        EQ(out[(H - 1) * 2 * W * 4], 200);
        got++;
        pion_ffmpeg_free(out);
    }
    EQ(got, 5);
    EQ(sent[0], 5);
    EQ(sent[1], 5);
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, 0), 0); // ended
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), H, W, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba) - 1, W, H, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_video(f, 2, rgba, sizeof(rgba), W, H, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_video(f, -1, rgba, sizeof(rgba), W, H, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_audio(f, 0, rgba, 4, 0, RATE, 2, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_end(f, 2), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_next(f, &out, info), PION_FFMPEG_E_BAD_HANDLE); // a filter is no reader
    EQ(pion_ffmpeg_writer_close(f), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_filter_close(f), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_filter_next(f, &out, info), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_filter_output(f, info), PION_FFMPEG_E_BAD_HANDLE);

    // Sound whose times are microseconds, as a reader gives them, stays without gaps.
    static const int64_t audio[] = {1, 1, 0, 0, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, 44100, 2, 0};
    static int16_t pcm[1024 * 2];
    f = graph("anull", NAMES("in"), audio);
    CHECK(f > 0);
    int64_t samples = 0;
    for (int i = 0; i < 40; i++) {
        sound(pcm, i * 1024, 1024);
        EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, sizeof(pcm), 0, 44100, 2, (int64_t)i * 1024 * 1000000 / 44100), 1);
        EQ(pion_ffmpeg_filter_next(f, &out, info), (int64_t)sizeof(pcm));
        CHECK(memcmp(out, pcm, sizeof(pcm)) == 0);
        EQ(info[1], (samples * 1000000 + 22050) / 44100);
        EQ(info[7], 1024);
        samples += info[7];
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_filter_audio(f, 0, NULL, 0, 0, 44100, 2, 0), 1);
    EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, 6, 0, 44100, 2, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, 4, 0, 48000, 2, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_close(f), 0); // with nothing ended

    int64_t cfg[10];
    memcpy(cfg, ONE_VIDEO, sizeof(cfg));
    EQ(pion_ffmpeg_filter_open(NAMES("null"), cfg), PION_FFMPEG_E_BAD_ARG); // no label
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in\0x"), cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_open(NULL, 5, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in"), NULL), PION_FFMPEG_E_BAD_ARG);
    cfg[2] = 1;
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in"), cfg), PION_FFMPEG_E_BAD_ARG); // no path
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in\0no/such/file"), cfg), AVERROR(ENOENT));
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in\0/no/such/file"), cfg), AVERROR(ENOENT));
#if defined(_WIN32)
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in\0C:/no/such/file"), cfg), AVERROR(ENOENT));
#endif
    cfg[2] = PION_FFMPEG_MAX_FILES + 1;
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in"), cfg), PION_FFMPEG_E_BAD_ARG);
    cfg[2] = 0;
    cfg[0] = PION_FFMPEG_MAX_INPUTS + 1;
    EQ(pion_ffmpeg_filter_open(NAMES("null\0in"), cfg), PION_FFMPEG_E_BAD_ARG);
}

// Every option of every filter this FFmpeg has that seems to name a file is refused, by its filter or
// by itself. A filter that a later FFmpeg adds is on no list; an option it adds to an allowed one shows here.
static int says(const char *text, const char *word) {
    size_t n = strlen(word);
    for (; text != NULL && *text != 0; text++) {
        if (av_strncasecmp(text, word, n) == 0) {
            return 1;
        }
    }
    return 0;
}

// Whether the option may name something outside the graph: a file, a codec, a device, a library, or, being
// a dictionary, options for something else.
static int reaches_out(const char *filter, const AVOption *o) {
    static const char *const words[] = {"file",   "path",    "dir",     "model", "codec",   "coder",    "device",
                                        "driver", "backend", "hwaccel", "url",   "uri",     "protocol", "socket",
                                        "host",   "command", "librar",  "plugin"};
    // The data itself.
    static const char *const data[][2] = {{"ass", "script"}, {"ssim360", "heatmap_str"}};
    int type = o->type;
#if LIBAVUTIL_VERSION_MAJOR >= 59
    type &= ~AV_OPT_TYPE_FLAG_ARRAY;
#endif
    if (type == AV_OPT_TYPE_DICT || type == AV_OPT_TYPE_BINARY) {
        return 1;
    }
    for (size_t i = 0; i < sizeof(data) / sizeof(data[0]); i++) {
        if (strcmp(filter, data[i][0]) == 0 && strcmp(o->name, data[i][1]) == 0) {
            return 0;
        }
    }
    for (size_t i = 0; type == AV_OPT_TYPE_STRING && i < sizeof(words) / sizeof(words[0]); i++) {
        if (says(o->name, words[i]) || says(o->help, words[i])) {
            return 1;
        }
    }
    return 0;
}

// Requires a refusal of every such option of `class`. `path` is not listed. Gives how many there were.
static int walk_options(const char *filter, const AVClass *class, const char *path, const char *listed,
                        int64_t listed_len) {
    // "in", then a file that is there and that no option names.
    static const int64_t one_file[] = {1, 1, 1, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    char text[1024];
    int seen = 0;
    const AVOption *o = NULL;
    while (class != NULL && (o = av_opt_next(&class, o)) != NULL) {
        if (!reaches_out(filter, o)) {
            continue;
        }
        snprintf(text, sizeof(text), "%s=%s=%s", filter, o->name, quoted(path));
        int64_t f = graph1(text);
        if (f == PION_FFMPEG_E_FILTER_REFUSED) {
            f = graph(text, listed, listed_len, one_file); // nor does another listed file change that
        }
        if (f != PION_FFMPEG_E_FILTER_REFUSED) {
            fprintf(stderr, "%s: %lld\n", text, (long long)f);
            exit(1);
        }
        seen++;
    }
    return seen;
}

// Samples as floats: nothing is cut off at full scale, and what is quiet is not rounded to 16 bits.
static void test_float_sound(void) {
    enum { N = 4800 };
    static float in[N * 2], got[N * 2];
    for (int i = 0; i < N * 2; i++) {
        in[i] = (float)(i % 201 - 100) * (i % 2 == 0 ? 0.015f : 0.0000001f); // to 1.5 on the left, very quiet on the right
    }
    static const struct {
        const char *names;
        int64_t len;
        double off;  // the most a sample may differ
        double most; // the loudest the format can hold
    } FORMATS[] = {
        {NAMES("wav\0\0\0\0\0pcm_f32le\0"), 0, 2},
        {NAMES("flac\0\0\0\0\0flac\0"), 1.2e-7, 1}, // of 24 bits
        {NAMES("wav\0\0\0\0\0pcm_s16le\0"), 1.6e-5, 1},
    };
    int64_t w_cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0, 0, 1};
    int64_t info[9];
    for (int f = 0; f < 3; f++) {
        uint8_t *file = NULL, *out = NULL;
        int64_t w = pion_ffmpeg_writer_open(NULL, 0, FORMATS[f].names, FORMATS[f].len, w_cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
        if (w <= 0) {
            EQ(w, 1);
        }
        EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)in, 6), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)in, sizeof(in)), 0);
        EQ(pion_ffmpeg_writer_finish(w), 0);
        int64_t len = pion_ffmpeg_writer_take(w, &file);
        EQ(pion_ffmpeg_writer_close(w), 0);
        for (int is_float = 0; is_float < 2; is_float++) {
            int64_t r_cfg[PION_FFMPEG_RCFG_CELLS] = {0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, is_float};
            int64_t r = pion_ffmpeg_reader_open_bytes(file, len, r_cfg), n = 0, at = 0;
            CHECK(r > 0);
            while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
                int64_t count = n / (is_float ? 4 : 2);
                EQ(info[7] * 2, count);
                CHECK(at + count <= N * 2);
                for (int64_t i = 0; i < count; i++) {
                    got[at + i] = is_float ? ((float *)out)[i] : (float)((int16_t *)out)[i] / 32768.0f;
                }
                at += count;
                pion_ffmpeg_free(out);
            }
            EQ(n, 0);
            EQ(at, N * 2);
            EQ(pion_ffmpeg_reader_close(r), 0);
            double most = is_float ? FORMATS[f].most : 1, off = is_float ? FORMATS[f].off : 3.2e-5;
            for (int i = 0; i < N * 2; i++) {
                double want = in[i] > most ? most : in[i] < -most ? -most : in[i];
                if (fabs(got[i] - want) > off + (in[i] > most ? 1.0 / 32768 : 0)) {
                    printf("format %d, float %d, sample %d: %.9g, want %.9g\n", f, is_float, i, got[i], want);
                    exit(1);
                }
            }
        }
        pion_ffmpeg_free(file);
    }

    // Through a filter that makes it louder, and back.
    for (int is_float = 0; is_float < 2; is_float++) {
        const int64_t cfg[] = {1, 1, 0, is_float, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 2, 1};
        uint8_t *out = NULL;
        int64_t f = graph("volume=2:precision=float", NAMES("in"), cfg), n = 0, at = 0;
        CHECK(f > 0);
        EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)in, sizeof(in), N * 2, RATE, 2, 0), PION_FFMPEG_E_BAD_ARG); // says i16
        EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)in, sizeof(in), N - 1, RATE, 2, 0), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)in, sizeof(in), -N, RATE, 2, 0), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)in, sizeof(in), N, RATE, 2, 0), 1);
        EQ(pion_ffmpeg_filter_end(f, 0), 0);
        while ((n = pion_ffmpeg_filter_next(f, &out, info)) > 0) {
            int64_t count = n / (is_float ? 4 : 2);
            EQ(info[7] * 2, count);
            for (int64_t i = 0; i < count; i++) {
                double want = 2.0 * in[at + i], sample = is_float ? ((float *)out)[i] : ((int16_t *)out)[i] / 32768.0;
                want = is_float ? want : want > 1 ? 1 : want < -1 ? -1 : want;
                CHECK(fabs(sample - want) < (is_float ? 1e-6 : 4e-5));
            }
            at += count;
            pion_ffmpeg_free(out);
        }
        EQ(n, 0);
        EQ(at, N * 2);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
}

// A table that turns every colour into its opposite.
static void write_opposite(const char *path) {
    FILE *f = fopen(path, "w");
    CHECK(f != NULL && fputs("LUT_3D_SIZE 2\n1 1 1\n0 1 1\n1 0 1\n0 0 1\n1 1 0\n0 1 0\n1 0 0\n0 0 0\n", f) >= 0 && fclose(f) == 0);
}

static void test_filter_files(void) {
    char text[1024], path[512];
    void *it = NULL;
    const AVFilter *filter;
    int seen = 0;
    static const int64_t one_file[] = {1, 1, 1, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    char listed[600] = "in";
    at(listed + 3, "listed.cube");
    int64_t listed_len = 3 + (int64_t)strlen(listed + 3) + 1;
    write_opposite(listed + 3);
    at(path, "touched");
    while ((filter = av_filter_iterate(&it)) != NULL) {
        // A filter takes from the same text its own options, those of what it works with (libswscale's for
        // `scale`), and those that all filters have.
        const AVClass *child;
        void *children = NULL;
        seen += walk_options(filter->name, filter->priv_class, path, listed, listed_len);
        while (filter->priv_class != NULL &&
               (child = av_opt_child_class_iterate(filter->priv_class, &children)) != NULL) {
            seen += walk_options(filter->name, child, path, listed, listed_len);
        }
        seen += walk_options(filter->name, avfilter_get_class(), path, listed, listed_len);
    }
    CHECK(seen > 10);
    CHECK(access(path, F_OK) != 0);
    // The listed file itself opens, where it is what the filter takes.
    snprintf(text, sizeof(text), "lut3d=%s", quoted(listed + 3));
    int64_t f = graph(text, listed, listed_len, one_file);
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_close(f), 0);
    snprintf(text, sizeof(text), "movie=%s[m];[in][m]overlay", quoted(listed + 3));
    CHECK(graph(text, listed, listed_len, one_file) < 0);
    CHECK(remove(listed + 3) == 0);
    static const char *const never[] = {"movie", "amovie", "sendcmd", "asendcmd", "zmq", "azmq", "subtitles", "ass",
                                        "frei0r", "ladspa", "lv2", "buffer", "abuffer", "buffersink", "hwupload",
                                        // These sleep.
                                        "cue", "acue", "realtime", "arealtime"};
    for (size_t i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
        int64_t want = avfilter_get_by_name(never[i]) != NULL ? PION_FFMPEG_E_FILTER_REFUSED : PION_FFMPEG_E_NO_FILTER;
        EQ(graph1(never[i]), want);
        snprintf(text, sizeof(text), "null,%s@null", never[i]);
        EQ(graph1(text), want);
    }
}

static const int64_t ONE_AUDIO[] = {1, 1, 0, 0, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 1, 0};

// A model for `arnndn` whose weights are all 0. `sizes`: inputs and outputs of each layer in the file. It
// ends after `lines` lines.
static int64_t with_file(const char *text, const char *path) {
    static const int64_t cfg[] = {1, 1, 1, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    char names[600] = "in";
    snprintf(names + 3, sizeof(names) - 3, "%s", path);
    return graph(text, names, 3 + (int64_t)strlen(path) + 1, cfg);
}

// A relative path starts at the folder that the program is in, in the list as in the graph.
static void test_filter_relative(void) {
    static const char *const files[] = {"r.cube", "./r.cube", ".//r.cube"}, *const others[] = {"r.table", "./r.table", "..", "r.cub", ""};
    char here[1024], full[512], other[512], text[1024];
    CHECK(getcwd(here, sizeof(here)) != NULL && chdir(g_dir) == 0);
    write_opposite(at(full, "r.cube"));
    write_opposite(at(other, "r.table"));
    for (int i = 0; i < 4; i++) {
        const char *listed = i < 3 ? files[i] : full;
        for (int k = 0; k < 4; k++) {
            snprintf(text, sizeof(text), "lut3d=%s", quoted(k < 3 ? files[k] : full));
            int64_t f = with_file(text, listed);
            CHECK(f > 0);
            EQ(pion_ffmpeg_filter_close(f), 0);
        }
        for (size_t k = 0; k < sizeof(others) / sizeof(others[0]); k++) {
            snprintf(text, sizeof(text), "lut3d=file=%s", others[k]);
            EQ(with_file(text, listed), PION_FFMPEG_E_FILTER_REFUSED);
        }
    }
#if !defined(_WIN32)
    // `lut3d` goes by how a name ends, and that is the one of the link, also where its file is listed before it.
    static const int64_t both[] = {1, 1, 2, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    char link[512];
    CHECK(symlink("r.table", at(link, "s.cube")) == 0);
    int64_t linked[] = {with_file("lut3d=./s.cube", "s.cube"), graph("lut3d=s.cube", NAMES("in\0r.table\0s.cube"), both)};
    for (int i = 0; i < 2; i++) {
        CHECK(linked[i] > 0);
        EQ(pion_ffmpeg_filter_close(linked[i]), 0);
    }
    CHECK(graph("lut3d=r.table", NAMES("in\0s.cube\0r.table"), both) < 0); // its own ending is none that `lut3d` knows
    CHECK(unlink(link) == 0);
#endif
    CHECK(chdir(here) == 0);
    EQ(with_file("null", "r.cube"), AVERROR(ENOENT));
    EQ(with_file("null", ""), PION_FFMPEG_E_BAD_ARG);
    CHECK(unlink(full) == 0 && unlink(other) == 0);
}

// Only files and folders can be listed: opening a pipe that nobody writes to would wait for ever.
static void test_filter_listed(void) {
    char path[512], text[1024];
    EQ(with_file("null", at(path, "none")), AVERROR(ENOENT));
#if defined(_WIN32)
    EQ(with_file("null", "\\\\.\\NUL"), PION_FFMPEG_E_BAD_ARG);
    EQ(with_file("null", "//./pipe/none"), PION_FFMPEG_E_BAD_ARG);
    EQ(with_file("null", "\\\\?\\GLOBALROOT\\Device\\Null"), PION_FFMPEG_E_BAD_ARG);
#else
    at(path, "pipe.cube");
#if defined(__ANDROID__) // its shell may not make pipes in /data/local/tmp
    int piped = mkfifo(path, 0600) == 0;
    if (!piped) {
        CHECK(errno == EACCES || errno == EPERM);
        puts("skipped: no pipe can be made here");
    }
#else
    int piped = 1;
    CHECK(mkfifo(path, 0600) == 0);
#endif
    const char *const wrong[] = {"/dev/null", "/dev/zero", path};
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]) - !piped; i++) {
        EQ(with_file("null", wrong[i]), PION_FFMPEG_E_BAD_ARG);
        snprintf(text, sizeof(text), "lut3d=%s", wrong[i]);
        EQ(with_file(text, wrong[i]), PION_FFMPEG_E_BAD_ARG);
    }
    CHECK(!piped || remove(path) == 0);
#endif
    // A folder is for `fontsdir` (which `ffmpeg_test.pion` opens), a file for everything else.
    int64_t f = with_file("null", g_dir);
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_close(f), 0);
    static const char *const files[] = {"lut3d=", "movie=", "curves=psfile="};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        snprintf(text, sizeof(text), "%s%s", files[i], quoted(g_dir));
        EQ(with_file(text, g_dir), PION_FFMPEG_E_FILTER_REFUSED);
    }
    if (avfilter_get_by_name("subtitles") != NULL) {
        FILE *made = fopen(at(path, "a.srt"), "w");
        CHECK(made != NULL && fputs("1\n00:00:00,000 --> 00:00:01,000\nx\n", made) >= 0 && fclose(made) == 0);
        snprintf(text, sizeof(text), "subtitles=fontsdir=%s", quoted(path));
        EQ(with_file(text, path), PION_FFMPEG_E_FILTER_REFUSED);
        CHECK(remove(path) == 0);
    }
}

static void write_model(const char *path, const int sizes[6][2], int lines) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    int line = 0;
    if (line++ < lines) {
        fputs("rnnoise-nu model file version 1\n", f);
    }
    for (int i = 0; i < 6; i++) {
        int in = sizes[i][0], n = sizes[i][1], gru = i >= 1 && i <= 3, gates = gru ? 3 : 1;
        if (line++ < lines) {
            fprintf(f, "%d %d 1\n", in, n);
        }
        if (line >= lines) {
            break; // the sizes may be far too large to count with
        }
        int counts[] = {in * n * gates, gru ? n * n * gates : 0, n * gates};
        for (int k = 0; k < 3; k++) {
            if (counts[k] == 0 || line++ >= lines) {
                continue;
            }
            for (int v = 0; v < counts[k]; v++) {
                fputs(v == 0 ? "0" : " 0", f);
            }
            fputc('\n', f);
        }
    }
    CHECK(fclose(f) == 0);
}

static int64_t with_model(const char *option, const char *path) {
    static const int64_t cfg[] = {1, 1, 1, 0, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 1, 0};
    char text[1024];
    char listed[600] = "in";
    snprintf(listed + 3, sizeof(listed) - 3, "%s", path);
    snprintf(text, sizeof(text), "arnndn=%s%s", option, quoted(path));
    CHECK(graph(text, NAMES("in"), ONE_AUDIO) == PION_FFMPEG_E_FILTER_REFUSED); // it is not listed there
    return graph(text, listed, 3 + (int64_t)strlen(path) + 1, cfg);
}

// Only a model that is whole and whose layers fit gets to FFmpeg, which looks at little of that before 9.1.
static void test_filter_model(void) {
    static const int good[6][2] = {{42, 2}, {2, 3}, {47, 4}, {49, 5}, {5, 22}, {3, 1}};
    static uint8_t pcm[480 * 2];
    char path[512];
    int64_t info[9];
    uint8_t *out = NULL;
    at(path, "a.rnnn");
    write_model(path, good, 100);
    static const char *const options[] = {"", "m=", "model=", "mix=0.5:m="};
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        int64_t f = with_model(options[i], path);
        CHECK(f > 0);
        int64_t got = 0;
        for (int k = 0; k < 20; k++) {
            sound((int16_t *)pcm, k * 240, 240); // stereo there: 480 samples here
            EQ(pion_ffmpeg_filter_audio(f, 0, pcm, sizeof(pcm), 0, RATE, 1, PION_FFMPEG_UNKNOWN), 1);
            int64_t n;
            while ((n = pion_ffmpeg_filter_next(f, &out, info)) > 0) {
                got += n;
                pion_ffmpeg_free(out);
            }
            EQ(n, 0);
        }
        CHECK(got > 0);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    for (int lines = 0; lines < 22; lines++) { // 1 + 3 + 4 + 4 + 4 + 3 + 3 make a whole one
        write_model(path, good, lines);
        EQ(with_model("m=", path), AVERROR_INVALIDDATA);
    }
    static const int wrong[] = {-1, 0, 1, 21, 23, 41, 43, 128, 129, 100000, 2147483647};
    for (int i = 0; i < 12; i++) {
        for (size_t k = 0; k < sizeof(wrong) / sizeof(wrong[0]); k++) {
            int sizes[6][2];
            memcpy(sizes, good, sizeof(sizes));
            if (sizes[i / 2][i % 2] == wrong[k]) {
                continue;
            }
            sizes[i / 2][i % 2] = wrong[k];
            // The numbers of weights go with the size unless that is far off.
            write_model(path, sizes, wrong[k] < 0 || wrong[k] > 129 ? 2 : 100);
            EQ(with_model("m=", path), AVERROR_INVALIDDATA);
        }
    }
    static const char *const texts[] = {
        "", "rnnoise-nu model file version 2\n42 2 1\n", "rnnoise-nu model file version 1", "LUT_3D_SIZE 2\n1 1 1\n",
        "rnnoise-nu model file version 1\n42 2 1\n0 0 x 0\n", "rnnoise-nu model file version 1\n99999999999999999999 2 1\n",
    };
    for (size_t i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
        FILE *f = fopen(path, "w");
        CHECK(f != NULL && fputs(texts[i], f) >= 0 && fclose(f) == 0);
        EQ(with_model("m=", path), AVERROR_INVALIDDATA);
    }
    CHECK(remove(path) == 0);
}

// The picture `i`, `w` wide, each row of which has a colour of its own.
static void check_late(const uint8_t *got, int w, int i, int flips) {
    for (int k = 0; k < w * H * 4; k++) {
        int y = k / (w * 4);
        EQ(got[k], i * 16 + (flips ? H - 1 - y : y));
    }
}

// What comes out stays FFmpeg's until it is copied, once, also after the filter was closed. The memory of a picture that was
// sent is used again, but not while the graph or the caller still has it: `concat` gives all of them once more at the end.
static void test_filter_late(void) {
    enum { N = 12, WIDE = 32 };
    static uint8_t rgba[WIDE * H * 4], got[WIDE * H * 4 + 1];
    static const struct {
        const char *graph;
        int width, gaps, flips; // gaps: the rows of what comes out do not lie one behind the other
    } cases[] = {{"split[a][b];[a][b]concat", WIDE, 0, 0},
                 {"split[a][b];[a][b]concat,copy", 21, 1, 0}, // FFmpeg makes room for up to 64 pixels at a time
                 {"split[a][b];[a][b]concat,vflip", WIDE, 1, 1}}; // the last row lies first
    int64_t info[9];
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const int w = cases[c].width, size = w * H * 4;
        const int64_t one[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, w, H, FPS, 1, 0, 0, 0};
        int64_t f = graph(cases[c].graph, NAMES("in"), one);
        CHECK(f > 0);
        uint8_t *late[2 * N] = {NULL};
        for (int i = 0; i < N; i++) {
            for (int y = 0; y < H; y++) {
                memset(rgba + y * w * 4, i * 16 + y, (size_t)w * 4);
            }
            EQ(pion_ffmpeg_filter_video(f, 0, rgba, size, w, H, PION_FFMPEG_UNKNOWN), 1);
        }
        EQ(pion_ffmpeg_filter_end(f, 0), 0);
        for (int i = 0; i < 2 * N; i++) {
            EQ(pion_ffmpeg_filter_next_late(f, 0, &late[i], info), size);
            EQ(info[1], i * 40000);
            EQ(info[3], w);
        }
        EQ(pion_ffmpeg_filter_close(f), 0);
        for (int i = 2 * N - 1; i >= 0; i--) {
            const uint8_t *bytes = pion_ffmpeg_late_bytes(late[i]);
            EQ(bytes == NULL, cases[c].gaps);
            if (bytes != NULL) {
                check_late(bytes, w, i % N, cases[c].flips);
            }
            memset(got, 255, sizeof(got));
            EQ(pion_ffmpeg_reader_picture(0, late[i], got, size), 0);
            check_late(got, w, i % N, cases[c].flips);
            EQ(got[size], 255);
        }
    }
    uint8_t *late = NULL;
    for (int h = 1024; h <= 1025; h++) { // 16 MiB, and one row more
        static const int64_t one[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, WIDE, H, FPS, 1, 0, 0, 0};
        int64_t f = graph(h == 1024 ? "pad=4096:1024" : "pad=4096:1025", NAMES("in"), one);
        CHECK(f > 0);
        EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), WIDE, H, PION_FFMPEG_UNKNOWN), 1);
        EQ(pion_ffmpeg_filter_next_late(f, 0, &late, info), (int64_t)4096 * h * 4);
        EQ(pion_ffmpeg_late_bytes(late) == NULL, h == 1025);
        EQ(pion_ffmpeg_reader_picture(0, late, NULL, 0), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    // Sound, and calls that are refused: the frame is freed all the same.
    static const int64_t audio[] = {1, 1, 0, 0, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 2, 0};
    static int16_t pcm[480 * 2];
    int64_t f = graph("anull", NAMES("in"), audio);
    CHECK(f > 0);
    for (int i = 0; i < 4; i++) {
        sound(pcm, i * 480, 480);
        EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, sizeof(pcm), 0, RATE, 2, PION_FFMPEG_UNKNOWN), 1);
        EQ(pion_ffmpeg_filter_next_late(f, 0, &late, info), (int64_t)sizeof(pcm));
        const uint8_t *bytes = pion_ffmpeg_late_bytes(late);
        CHECK(bytes != NULL && memcmp(bytes, pcm, sizeof(pcm)) == 0);
        memset(got, 0, sizeof(pcm));
        EQ(pion_ffmpeg_reader_picture(0, late, i == 1 ? NULL : got, (int64_t)sizeof(pcm) - (i == 2)),
           i == 1 || i == 2 ? PION_FFMPEG_E_BAD_ARG : 0);
        CHECK((memcmp(got, pcm, sizeof(pcm)) == 0) == (i == 0 || i == 3));
    }
    EQ(pion_ffmpeg_filter_next_late(f, 0, &late, info), 0);
    CHECK(late == NULL && info[0] == -1);
    EQ(pion_ffmpeg_filter_next_late(f, 1, &late, info), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_next_late(f, 0, NULL, info), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_next_late(f, 0, &late, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_filter_next_late(f, 0, &late, info), PION_FFMPEG_E_BAD_HANDLE);
    CHECK(pion_ffmpeg_late_bytes(NULL) == NULL);
    EQ(pion_ffmpeg_reader_picture(0, NULL, got, 4), PION_FFMPEG_E_BAD_ARG);
}

// The memory of a picture that swscale makes, or that goes through a filter, is not new: the system clears each page of that
// when it is first written to, which takes longer than many a filter. Linux counts those pages, of 4 KiB once it gives none of
// 2 MiB.
static void test_late_pages_body(void) {
#if defined(__linux__)
    if (!has_all(PLAIN)) {
        return; // it is about the memory that glibc keeps, and a sanitizer has its own
    }
    EQ(prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0), 0);
#if defined(__GLIBC__)
    mallopt(M_MMAP_THRESHOLD, 128 << 10); // else what it keeps depends on the largest block that anybody has freed so far
#endif
    enum { PW = 640, PH = 512, AT_ONCE = 4, ROUNDS = 12, SIZE = PW * PH * 4 };
    static const int64_t one[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, PW, PH, FPS, 1, 0, 0, 0},
                         cfg[PION_FFMPEG_WCFG_CELLS] = {1, PW, PH, FPS, 1, 0, 1};
    char path[512];
    static uint8_t rgba[SIZE], got[SIZE];
    int64_t w = writer(at(path, "pages.mkv"), NAMES("matroska\0\0ffv1\0bgr0\0"), cfg), info[9];
    CHECK(w > 0);
    for (int round = 0; round < ROUNDS; round++) {
        memset(rgba, round, SIZE);
        for (int i = 0; i < AT_ONCE; i++) {
            EQ(pion_ffmpeg_writer_video(w, rgba, SIZE, -1), 1);
        }
    }
    CHECK(pion_ffmpeg_writer_finish(w) == 0 && pion_ffmpeg_writer_close(w) == 0);
    for (int filters = 0; filters < 2; filters++) {
        int64_t h = filters ? graph("negate", NAMES("in"), one) : reader(path, 1, 0);
        CHECK(h > 0);
        struct rusage before = {0}, after;
        for (int round = 0; round < ROUNDS; round++) {
            if (round == 2) {
                EQ(getrusage(RUSAGE_SELF, &before), 0);
            }
            uint8_t *late[AT_ONCE];
            memset(rgba, round, SIZE);
            for (int i = 0; i < AT_ONCE && filters; i++) {
                EQ(pion_ffmpeg_filter_video(h, 0, rgba, SIZE, PW, PH, PION_FFMPEG_UNKNOWN), 1);
            }
            for (int i = 0; i < AT_ONCE; i++) {
                EQ(filters ? pion_ffmpeg_filter_next_late(h, 0, &late[i], info) : pion_ffmpeg_reader_next_late(h, &late[i], info),
                   SIZE);
            }
            for (int i = 0; i < AT_ONCE; i++) {
                EQ(pion_ffmpeg_reader_picture(filters ? 0 : h, late[i], got, SIZE), 0);
                CHECK(got[0] == (filters ? 255 - round : round) && got[SIZE - 2] == got[0]);
            }
        }
        EQ(getrusage(RUSAGE_SELF, &after), 0);
        EQ(filters ? pion_ffmpeg_filter_close(h) : pion_ffmpeg_reader_close(h), 0);
        long pages = after.ru_minflt - before.ru_minflt, each = SIZE / sysconf(_SC_PAGESIZE);
        if (pages > 2 * each) {
            fprintf(stderr, "%s: %d pictures took %ld new pages, one has %ld\n", filters ? "filter" : "reader",
                    (ROUNDS - 2) * AT_ONCE, pages, each);
            exit(1);
        }
    }
    EQ(prctl(PR_SET_THP_DISABLE, 0, 0, 0, 0), 0);
    EQ(unlink(path), 0);
#endif
}

static void test_late_pages(void) {
#if defined(__linux__) && defined(__GLIBC__) && !WITH_ASAN && !WITH_TSAN
    if (!has_all(PLAIN)) {
        return;
    }
    fflush(NULL);
    pid_t child = fork();
    if (child == 0) {
        execl("/proc/self/exe", "pion_ffmpeg_test", "--late-pages", g_dir, (char *)NULL);
        _exit(127);
    }
    int how = 0;
    CHECK(child > 0 && waitpid(child, &how, 0) == child && WIFEXITED(how) && WEXITSTATUS(how) == 0);
#else
    test_late_pages_body();
#endif
}

// Times far off, given or made by the graph, are refused or held within 2^60; no sum overflows (UBSan looks).
static void test_filter_times(void) {
    static const uint8_t rgba[W * H * 4];
    static const int64_t given[] = {INT64_MIN + 1, INT64_MAX, -(INT64_C(1) << 60) - 1, (INT64_C(1) << 60) + 1,
                                    -(INT64_C(1) << 60), INT64_C(1) << 60, 0};
    static const char *const graphs[] = {"null", "setpts=PTS+9e18", "setpts=-9e18", "settb=1/1000,setpts=9e18",
                                         "setpts=NAN"};
    const int64_t limit = INT64_C(1) << 60;
    for (size_t g = 0; g < sizeof(graphs) / sizeof(graphs[0]); g++) {
        int64_t f = graph1(graphs[g]);
        CHECK(f > 0);
        for (int i = 0; i < 7; i++) {
            int64_t info[9];
            uint8_t *out = NULL;
            EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, given[i]), i < 4 ? PION_FFMPEG_E_BAD_ARG : 1);
            while (i >= 4 && pion_ffmpeg_filter_next(f, &out, info) > 0) {
                CHECK(info[1] >= -limit && info[1] <= limit && info[2] >= 0 && info[2] <= limit);
                pion_ffmpeg_free(out);
            }
        }
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    // One picture in 68 years: the times that follow on by themselves go far, too.
    static const int64_t slow[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, W, H, 1, INT32_MAX, 0, 0, 0};
    int64_t f = graph("null", NAMES("in"), slow);
    CHECK(f > 0);
    int64_t last = 0;
    for (int i = 0; i < 9000; i++) {
        int64_t info[9];
        uint8_t *out = NULL;
        EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, i == 0 ? limit / 2 : PION_FFMPEG_UNKNOWN), 1);
        CHECK(pion_ffmpeg_filter_next(f, &out, info) > 0);
        CHECK(info[1] >= last && info[1] <= limit && info[2] >= 0 && info[2] <= limit);
        last = info[1];
        pion_ffmpeg_free(out);
    }
    EQ(last, limit);
    EQ(pion_ffmpeg_filter_close(f), 0);
}

// Loops are refused before FFmpeg sees them: with some of these it never comes back, or takes all memory.
static void test_filter_loops(void) {
    static const char *const video[] = {
        "[a]scale[a];[in]null[out]",
        "[in]null[out];[a]null[a]",
        "[a]hflip[b];[b]vflip[a];[in]null",
        "[in][b]overlay,split[b][out]",
        "[in]split[x][y];[x][b]overlay[c];[c][y]overlay,split[out][b]",
        "[in][b]concat,split[b][out]",
        "[in][b]interleave,split[b][out]",
    };
    static const char *const audio[] = {
        "[a]anull[a];[in]anull",
        "[in][b]amix,asplit[b][out]",
        "[in][b]acrossfade=d=0.01,asplit[b][out]",
        "[in][b]amerge,asplit[b][out]",
    };
    for (size_t i = 0; i < sizeof(video) / sizeof(video[0]); i++) {
        EQ(graph1(video[i]), PION_FFMPEG_E_BAD_GRAPH);
    }
    for (size_t i = 0; i < sizeof(audio) / sizeof(audio[0]); i++) {
        EQ(graph(audio[i], NAMES("in"), ONE_AUDIO), PION_FFMPEG_E_BAD_GRAPH);
    }
    int64_t want = avfilter_get_by_name("feedback") != NULL ? PION_FFMPEG_E_FILTER_REFUSED : PION_FFMPEG_E_NO_FILTER;
    EQ(graph1("[in][b]feedback[out][a];[a]hflip[b]"), want);
    // Labels used before they are made, and ways that part and meet again, are no loops.
    static const char *const fine[] = {
        "[b]vflip[out];[in]hflip[b]",
        "[a][b]overlay[out];[c]split[a][b];[in]null[c]",
        "[in]split=3[a][b][c];[a][b]overlay[d];[d][c]overlay",
    };
    for (size_t i = 0; i < sizeof(fine) / sizeof(fine[0]); i++) {
        int64_t f = graph1(fine[i]);
        CHECK(f > 0);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
}

// `filters` times `null`, for one picture. FFmpeg goes down the chain by calling itself.
static void *run_chain(void *arg) {
    static const uint8_t rgba[W * H * 4];
    static char names[(PION_FFMPEG_MAX_FILTERS + 1) * 5 + 4];
    int filters = *(int *)arg;
    size_t n = 0;
    for (int i = 1; i < filters; i++, n += 5) {
        memcpy(names + n, "null,", 5);
    }
    memcpy(names + n, "null\0in", 8);
    int64_t f = pion_ffmpeg_filter_open(names, (int64_t)n + 8, ONE_VIDEO);
    if (filters > PION_FFMPEG_MAX_FILTERS) {
        EQ(f, PION_FFMPEG_E_LIMIT);
        return NULL;
    }
    CHECK(f > 0);
    int64_t info[9];
    uint8_t *out = NULL;
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, 0), 1);
    EQ(pion_ffmpeg_filter_next(f, &out, info), (int64_t)sizeof(rgba));
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_filter_close(f), 0);
    return NULL;
}

static void test_filter_chain(void) {
    pthread_attr_t small; // what a thread has on macOS
    CHECK(pthread_attr_init(&small) == 0 && pthread_attr_setstacksize(&small, 512 * 1024) == 0);
    for (int filters = PION_FFMPEG_MAX_FILTERS; filters <= PION_FFMPEG_MAX_FILTERS + 1; filters++) {
        pthread_t t;
        CHECK(pthread_create(&t, &small, run_chain, &filters) == 0);
        pthread_join(t, NULL);
    }
    pthread_attr_destroy(&small);
}

// Damaged descriptions open or fail, whatever they are; never a crash or a leak.
static void test_filter_damaged(void) {
    static const char *const seeds[] = {
        "[in]split=2[a][b];[a]hflip[c];[c][b]overlay=x=4:y='min(8,t)'[out]",
        "scale@s=32:24:flags=bicubic,hue=h=20:s=1.2,format=pix_fmts=rgba|rgb24,setpts=PTS/2",
        "[in]crop=w=iw/2:h=ih/2,pad=64:48:1:1:red [x]; [x] drawbox=1:1:8:8:blue@0.5, null [out]",
    };
    static const char bytes[] = "[]=:,;'\\@ |ain0";
    uint32_t seed = 11;
    int opened = 0;
    for (int round = 0; round < 600; round++) {
        char text[256];
        snprintf(text, sizeof(text), "%s", seeds[round % 3]);
        size_t n = strlen(text);
        for (int i = 0; i < round % 5; i++) {
            seed = seed * 1103515245u + 12345u;
            size_t to = (seed >> 8) % n;
            if (seed >> 31) {
                text[to] = bytes[(seed >> 4) % (sizeof(bytes) - 1)];
            } else {
                memmove(text + to, text + to + 1, n - to);
                n--;
            }
        }
        if (!takes(ASAN, round, 7)) {
            continue;
        }
        int64_t f = graph1(text);
        CHECK(f != 0);
        if (f > 0) {
            opened++;
            EQ(pion_ffmpeg_filter_close(f), 0);
        }
    }
    CHECK(!has_all(ASAN) || opened >= 120);
}

static void *race_filter(void *arg) {
    int64_t f = *(int64_t *)arg;
    static const uint8_t rgba[W * H * 4];
    for (int i = 0; i < 100000; i++) {
        int64_t info[9];
        uint8_t *out = NULL;
        int64_t n = i % 2 ? pion_ffmpeg_filter_next(f, &out, info)
                          : pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, PION_FFMPEG_UNKNOWN);
        pion_ffmpeg_free(out);
        if (n == PION_FFMPEG_E_BAD_HANDLE) {
            return NULL;
        }
        CHECK(n >= 0);
    }
    return NULL;
}

static void test_filter_race(void) {
    for (int round = 0; round < 8; round++) {
        int64_t f = graph1("hflip,negate");
        CHECK(f > 0);
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            CHECK(pthread_create(&t[i], NULL, race_filter, &f) == 0);
        }
        usleep((useconds_t)(1000 * round));
        EQ(pion_ffmpeg_filter_close(f), 0);
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
    }
}

// Graphs with several outputs.

static int64_t outputs(const char *text, const char *labels, int64_t labels_len, const int64_t *cfg, int n) {
    static char names[4096];
    size_t len = strlen(text) + 1;
    CHECK(len + (size_t)labels_len <= sizeof(names));
    memcpy(names, text, len);
    memcpy(names + len, labels, (size_t)labels_len);
    return pion_ffmpeg_filter_open_outputs(names, (int64_t)len + labels_len, cfg, n);
}

static const int64_t PICTURES_AND_SOUND[] = {2, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0,
                                             PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 2, 0};

// What came out of one output: all of its bytes and numbers.
typedef struct came {
    int n;
    uint32_t crc;
} came_t;

static void add_to(came_t *c, uint8_t *out, int64_t len, const int64_t *info) {
    const AVCRC *table = av_crc_get_table(AV_CRC_32_IEEE_LE);
    c->n++;
    c->crc = av_crc(table, c->crc, (const uint8_t *)info, 8 * sizeof(*info));
    c->crc = av_crc(table, c->crc, out, (size_t)len);
    pion_ffmpeg_free(out);
}

// Sends the next picture (input 0) or block of sound (input 1), or the end after `most`.
static void send_next(int64_t f, int input, int *sent, int most) {
    static uint8_t rgba[W * H * 4];
    static int16_t pcm[PER * 2];
    int i = sent[input]++;
    CHECK(i <= most);
    if (i == most) {
        EQ(pion_ffmpeg_filter_end(f, input), 0);
    } else if (input == 0) {
        paint(rgba, i % 50);
        CHECK(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, i * 40000) >= 0);
    } else {
        sound(pcm, i * PER, PER);
        CHECK(pion_ffmpeg_filter_audio(f, 1, (uint8_t *)pcm, sizeof(pcm), PER, RATE, 2, PION_FFMPEG_UNKNOWN) >= 0);
    }
}

// Several outputs give to the last bit what a graph for each gives, taken together or each by itself.
static void test_outputs(void) {
    enum { N = 60, OUTS = 4 };
    static const char *const each[OUTS] = {"[v]hflip[a];[s]anullsink", "[v]scale=32:24[a];[s]anullsink",
                                           "[v]fps=1[a];[s]anullsink", "[s]volume=0.5[a];[v]nullsink"};
    came_t want[OUTS] = {{0, 0}}, got[OUTS];
    int64_t info[PION_FFMPEG_FILTER_INFO_CELLS];
    uint8_t *out = NULL;
    for (int i = 0; i < OUTS; i++) {
        int sent[2] = {0, 0};
        int64_t n, f = graph(each[i], NAMES("v\0s"), PICTURES_AND_SOUND);
        CHECK(f > 0);
        while ((n = pion_ffmpeg_filter_next(f, &out, info)) != 0 || info[0] != 0) {
            if (n > 0) {
                add_to(&want[i], out, n, info);
            } else {
                EQ(n, 0);
                send_next(f, (int)info[1], sent, N);
            }
        }
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
    CHECK(want[0].n == N && want[1].n == N && want[2].n >= 2 && want[2].n <= 4 && want[3].n == N);
    static const char all[] = "[v]split=3[x][y][z];[x]hflip[big];[y]scale=32:24[small];[z]fps=1[thumb];[s]volume=0.5[loud]";
    for (int way = 0; way < 2; way++) {
        int64_t f = outputs(all, NAMES("v\0s\0big\0small\0thumb\0loud"), PICTURES_AND_SOUND, OUTS);
        CHECK(f > 0);
        EQ(pion_ffmpeg_filter_output_at(f, 1, info), 0);
        CHECK(info[0] == PION_FFMPEG_KIND_VIDEO && info[1] == 32 && info[2] == 24 && info[3] == FPS * info[4]);
        EQ(pion_ffmpeg_filter_output_at(f, 2, info), 0);
        CHECK(info[3] == info[4]);
        EQ(pion_ffmpeg_filter_output_at(f, 3, info), 0);
        CHECK(info[0] == PION_FFMPEG_KIND_AUDIO && info[5] == RATE && info[6] == 2);
        EQ(pion_ffmpeg_filter_output_at(f, OUTS, info), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_filter_output_at(f, -1, info), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_filter_next_of(f, OUTS, &out, info), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_filter_next_of(f, -2, &out, info), PION_FFMPEG_E_BAD_ARG);
        memset(got, 0, sizeof(got));
        int sent[2] = {0, 0}, ended[OUTS] = {0}, most = 0;
        for (int i = 0, open = OUTS; open > 0;) {
            int64_t n = pion_ffmpeg_filter_next_of(f, way == 0 ? -1 : i, &out, info);
            CHECK(n >= 0);
            int from = (int)info[PION_FFMPEG_FILTER_INFO_OUTPUT];
            if (n > 0) {
                CHECK(!ended[from] && (way == 0 || from == i));
                add_to(&got[from], out, n, info);
            } else if (info[0] == -1) {
                if (way == 1 && i < 3) { // the one that waits for sound as well
                    EQ(info[1], 0);
                }
                send_next(f, (int)info[1], sent, N);
                most = FFMAX(most, abs(sent[0] - sent[1]));
                i = (i + 1) % OUTS;
            } else {
                EQ(info[0], way == 0 ? -2 : 0);
                CHECK(way == 1 || !ended[from]);
                open -= !ended[from];
                ended[from] = 1;
                i = (i + 1) % OUTS;
            }
        }
        EQ(pion_ffmpeg_filter_next_of(f, -1, &out, info), 0);
        EQ(info[0], 0);
        EQ(memcmp(got, want, sizeof(got)), 0);
        CHECK(way == 1 || most <= 1); // pictures and sound are asked for in step
        EQ(pion_ffmpeg_filter_close(f), 0);
        EQ(pion_ffmpeg_filter_next_of(f, -1, &out, info), PION_FFMPEG_E_BAD_HANDLE);
        EQ(pion_ffmpeg_filter_close_output(f, 0), PION_FFMPEG_E_BAD_HANDLE);
        EQ(pion_ffmpeg_filter_output_at(f, 0, info), PION_FFMPEG_E_BAD_HANDLE);
    }

    static const char two[] = "[in]split[a][b]";
    EQ(outputs(two, NAMES("in\0a"), ONE_VIDEO, 1), PION_FFMPEG_E_BAD_GRAPH); // one is left
    EQ(outputs(two, NAMES("in\0a\0c"), ONE_VIDEO, 2), PION_FFMPEG_E_BAD_GRAPH);
    EQ(outputs(two, NAMES("in\0a\0a"), ONE_VIDEO, 2), PION_FFMPEG_E_BAD_GRAPH);
    EQ(outputs(two, NAMES("in\0a\0b\0c"), ONE_VIDEO, 3), PION_FFMPEG_E_BAD_GRAPH);
    EQ(outputs("[in]split[a]", NAMES("in\0a\0b"), ONE_VIDEO, 2), PION_FFMPEG_E_BAD_GRAPH); // one has no name
    EQ(outputs(two, NAMES("in\0a\0b"), ONE_VIDEO, 1), PION_FFMPEG_E_BAD_ARG);
    EQ(outputs(two, NAMES("in\0a\0"), ONE_VIDEO, 2), PION_FFMPEG_E_BAD_ARG);
    EQ(outputs(two, NAMES("in\0a\0b"), ONE_VIDEO, -1), PION_FFMPEG_E_BAD_ARG);
    EQ(outputs(two, NAMES("in\0a\0b"), ONE_VIDEO, PION_FFMPEG_MAX_OUTPUTS + 1), PION_FFMPEG_E_BAD_ARG);
    EQ(graph(two, NAMES("in"), ONE_VIDEO), PION_FFMPEG_E_BAD_GRAPH); // several need names
}

// Gives `f` pictures one by one and takes from any output, until all ended or after the call that needs picture
// `most`. How many came of each, and after how many pictures each ended (-1: did not).
static void run_any(int64_t f, int most, int *came, int *ended, int n) {
    int64_t info[PION_FFMPEG_FILTER_INFO_CELLS];
    uint8_t *out = NULL;
    int sent[2] = {0, 0};
    for (int i = 0; i < n; i++) {
        came[i] = 0;
        ended[i] = -1;
    }
    for (int calls = 0; calls < 100000; calls++) {
        int64_t got = pion_ffmpeg_filter_next_of(f, -1, &out, info);
        CHECK(got >= 0);
        int from = (int)info[PION_FFMPEG_FILTER_INFO_OUTPUT];
        if (got > 0) {
            came[from]++;
            pion_ffmpeg_free(out);
        } else if (info[0] == -2) {
            EQ(ended[from], -1);
            ended[from] = sent[0];
        } else if (info[0] == 0 || sent[0] == most) {
            return;
        } else {
            send_next(f, 0, sent, most);
        }
    }
    CHECK(0); // goes on for ever
}

// Outputs that end early, never give anything, are closed, or never end by themselves.
static void test_output_ends(void) {
    int came[3], ended[3];
    int64_t info[PION_FFMPEG_FILTER_INFO_CELLS];
    uint8_t *out = NULL;

    int64_t f = outputs("[in]split=3[a][b][c];[a]trim=end_frame=3[x];[b]select=0[y];[c]null[z]", NAMES("in\0x\0y\0z"), ONE_VIDEO, 3);
    CHECK(f > 0);
    run_any(f, 20, came, ended, 3);
    CHECK(came[0] == 3 && came[1] == 0 && came[2] == 20);
    CHECK(ended[0] >= 3 && ended[0] <= 5 && ended[1] == -1 && ended[2] == -1);
    EQ(pion_ffmpeg_filter_end(f, 0), 0);
    run_any(f, 0, came, ended, 3);
    CHECK(came[0] + came[1] + came[2] == 0 && ended[0] == -1 && ended[1] == 0 && ended[2] == 0);
    EQ(pion_ffmpeg_filter_close(f), 0);

    // All want no more: neither does the input.
    f = outputs("[in]split[a][b];[a]trim=end_frame=2[x];[b]trim=end_frame=4[y]", NAMES("in\0x\0y"), ONE_VIDEO, 2);
    CHECK(f > 0);
    run_any(f, 20, came, ended, 2);
    CHECK(came[0] == 2 && came[1] == 4 && ended[0] >= 2 && ended[1] >= 4 && ended[1] <= 6);
    static const uint8_t rgba[W * H * 4];
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, PION_FFMPEG_UNKNOWN), 0);
    EQ(pion_ffmpeg_filter_close(f), 0);

    // One that no input feeds goes as far as the inputs, and with none left it goes on until it is closed.
    f = outputs("[in]null[a];color=s=32x32:r=50[c]", NAMES("in\0a\0c"), ONE_VIDEO, 2);
    CHECK(f > 0);
    run_any(f, 25, came, ended, 2);
    CHECK(came[0] == 25 && came[1] >= 48 && came[1] <= 53);
    EQ(pion_ffmpeg_filter_end(f, 0), 0);
    int pictures = 0;
    for (int i = 0; i < 200; i++) {
        int64_t n = pion_ffmpeg_filter_next_of(f, -1, &out, info);
        CHECK(n > 0 || (n == 0 && info[0] == -2 && info[PION_FFMPEG_FILTER_INFO_OUTPUT] == 0));
        pictures += n > 0;
        pion_ffmpeg_free(out);
    }
    EQ(pictures, 199);
    EQ(pion_ffmpeg_filter_close_output(f, 1), 0);
    EQ(pion_ffmpeg_filter_next_of(f, -1, &out, info), 0);
    EQ(info[0], 0);
    EQ(pion_ffmpeg_filter_next_of(f, 1, &out, info), 0);
    EQ(info[0], 0);
    EQ(pion_ffmpeg_filter_close(f), 0);

    // The same where its frames have no times.
    f = outputs("[in]null[a];color=s=32x32,setpts=NAN[c]", NAMES("in\0a\0c"), ONE_VIDEO, 2);
    CHECK(f > 0);
    run_any(f, 5, came, ended, 2);
    CHECK(came[0] == 5 && came[1] > 0 && came[1] < 500);
    EQ(pion_ffmpeg_filter_end(f, 0), 0);
    for (int i = 0; i < 200; i++) {
        CHECK(pion_ffmpeg_filter_next_of(f, -1, &out, info) > 0 || info[0] == -2);
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_filter_close(f), 0);

    // One that is behind comes first, however much another has.
    f = outputs("color=s=32x32:r=50[c];[in]reverse[a]", NAMES("in\0c\0a"), ONE_VIDEO, 2);
    if (f == PION_FFMPEG_E_NO_FILTER) {
        puts("skipped: reverse, no filter");
    } else {
        CHECK(f > 0);
        run_any(f, 25, came, ended, 2);
        CHECK(came[1] == 0);
        EQ(pion_ffmpeg_filter_end(f, 0), 0);
        pictures = 0;
        for (int i = 0; i < 200; i++) {
            int64_t n = pion_ffmpeg_filter_next_of(f, -1, &out, info);
            CHECK(n >= 0);
            pictures += n > 0 && info[PION_FFMPEG_FILTER_INFO_OUTPUT] == 1;
            pion_ffmpeg_free(out);
        }
        EQ(pictures, 25);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }

    // One that has frames for ever once it got some does not keep the input from being asked for.
    f = outputs("[in]split[a][b];[a]loop=-1:2[x];[b]null[y]", NAMES("in\0x\0y"), ONE_VIDEO, 2);
    CHECK(f > 0);
    run_any(f, 20, came, ended, 2);
    CHECK(came[0] >= 20 && came[1] == 20);
    EQ(pion_ffmpeg_filter_close(f), 0);

    // An output whose times never move (closed or open) neither hangs nor starves another after `end` or with 0 inputs.
    static const char *const stuck_graphs[] = {
        "color=s=32x32,setpts=NAN[c];[in]tpad=stop_mode=clone:stop_duration=0.2[a]",
        "[in]split[x][y];[x]loop=-1:2,setpts=NAN[c];[y]tpad=stop_mode=clone:stop_duration=0.2[a]",
    };
    for (int g = 0; g < 2; g++) {
        for (int close_c = 0; close_c < 2; close_c++) {
            f = outputs(stuck_graphs[g], NAMES("in\0c\0a"), ONE_VIDEO, 2);
            CHECK(f > 0);
            if (close_c) {
                EQ(pion_ffmpeg_filter_close_output(f, 0), 0);
            }
            run_any(f, 3, came, ended, 2);
            EQ(pion_ffmpeg_filter_end(f, 0), 0);
            int got_a = 0, a_over = 0;
            for (int i = 0; i < 300; i++) {
                int64_t n = pion_ffmpeg_filter_next_of(f, -1, &out, info);
                CHECK(n >= 0);
                pion_ffmpeg_free(out);
                if (n > 0 && info[PION_FFMPEG_FILTER_INFO_OUTPUT] == 1) {
                    got_a++;
                } else if (n == 0 && info[0] == -2 && info[PION_FFMPEG_FILTER_INFO_OUTPUT] == 1) {
                    a_over = 1;
                    if (!close_c) {
                        break;
                    }
                } else if (n == 0 && info[0] == 0) {
                    CHECK(close_c);
                    break;
                }
            }
            CHECK(got_a >= 4 && a_over);
            EQ(pion_ffmpeg_filter_close(f), 0);
        }
    }

    // The same with 0 inputs.
    static const int64_t NO_INPUTS[] = {0, 0, 0, 0};
    for (int close_c = 0; close_c < 2; close_c++) {
        f = outputs("color=s=32x32,setpts=NAN[c];color=s=32x32:d=0.2[a]", NAMES("c\0a"), NO_INPUTS, 2);
        CHECK(f > 0);
        if (close_c) {
            EQ(pion_ffmpeg_filter_close_output(f, 0), 0);
        }
        int got_a = 0, a_over = 0;
        for (int i = 0; i < 300; i++) {
            int64_t n = pion_ffmpeg_filter_next_of(f, -1, &out, info);
            CHECK(n >= 0);
            pion_ffmpeg_free(out);
            if (n > 0 && info[PION_FFMPEG_FILTER_INFO_OUTPUT] == 1) {
                got_a++;
            } else if (n == 0 && info[0] == -2 && info[PION_FFMPEG_FILTER_INFO_OUTPUT] == 1) {
                a_over = 1;
                if (!close_c) {
                    break;
                }
            } else if (n == 0 && info[0] == 0) {
                CHECK(close_c);
                break;
            }
        }
        CHECK(got_a >= 4 && a_over);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }

    // An independent source does not chase a high input PTS (e.g. 10 h) for millions of frames.
    for (int close_c = 0; close_c < 2; close_c++) {
        f = outputs("color=s=32x32:r=50[c];[in]tpad=stop_mode=clone:stop_duration=0.2[a]", NAMES("in\0c\0a"), ONE_VIDEO, 2);
        CHECK(f > 0);
        if (close_c) {
            EQ(pion_ffmpeg_filter_close_output(f, 0), 0);
        }
        static const uint8_t pic[W * H * 4];
        EQ(pion_ffmpeg_filter_video(f, 0, pic, sizeof(pic), W, H, 36000LL * 1000000LL), 1);
        int c_frames = 0, got_a = 0, asked = 0;
        for (int i = 0; i < 200 && !asked; i++) {
            int64_t n = pion_ffmpeg_filter_next_of(f, -1, &out, info);
            CHECK(n >= 0);
            pion_ffmpeg_free(out);
            if (n > 0) {
                c_frames += info[PION_FFMPEG_FILTER_INFO_OUTPUT] == 0;
                got_a += info[PION_FFMPEG_FILTER_INFO_OUTPUT] == 1;
            } else {
                EQ(info[0], -1);
                asked = 1;
            }
        }
        CHECK(asked && got_a == 1 && (close_c ? c_frames == 0 : c_frames <= 64));
        EQ(pion_ffmpeg_filter_close(f), 0);
    }

    // Closed at once, in the middle, all of them; twice does nothing.
    f = outputs("[in]split[a][b]", NAMES("in\0a\0b"), ONE_VIDEO, 2);
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_close_output(f, 2), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_close_output(f, -1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_close_output(f, 0), 0);
    EQ(pion_ffmpeg_filter_close_output(f, 0), 0);
    run_any(f, 5, came, ended, 2);
    CHECK(came[0] == 0 && came[1] == 5 && ended[0] == -1);
    EQ(pion_ffmpeg_filter_close_output(f, 1), 0);
    EQ(pion_ffmpeg_filter_next_of(f, -1, &out, info), 0);
    EQ(info[0], 0);
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, PION_FFMPEG_UNKNOWN), 0);
    EQ(pion_ffmpeg_filter_close(f), 0);

    // A graph without names has one output, and both ways to take from it.
    f = graph1("fps=50");
    CHECK(f > 0);
    run_any(f, 10, came, ended, 1);
    CHECK(came[0] >= 17 && came[0] <= 20);
    EQ(pion_ffmpeg_filter_end(f, 0), 0);
    int more = 0;
    while (pion_ffmpeg_filter_next(f, &out, info) > 0) {
        pion_ffmpeg_free(out);
        more++;
    }
    EQ(info[0], 0);
    EQ(came[0] + more, 20);
    EQ(pion_ffmpeg_filter_close(f), 0);
}

#if defined(__GLIBC__) && !WITH_ASAN && !WITH_TSAN && !defined(__clang__)
static int64_t memory_used(void) {
    long pages = 0;
    malloc_trim(0);
    FILE *f = fopen("/proc/self/statm", "r");
    CHECK(f != NULL && fscanf(f, "%*d %ld", &pages) == 1);
    fclose(f);
    return pages * (int64_t)sysconf(_SC_PAGESIZE);
}
#else
static int64_t memory_used(void) { return 0; }
#endif

// Who takes from one output only is stopped before the other takes all memory, and loses nothing by it.
static void test_output_full(void) {
    enum { SIDE = PION_FFMPEG_FILTER_HELD_BYTES <= 16 << 20 ? 512 : PION_FFMPEG_FILTER_HELD_BYTES < 64 << 20 ? 720 : 2048, N = 40 };
    int64_t info[PION_FFMPEG_FILTER_INFO_CELLS];
    uint8_t *out = NULL;
    const int64_t size = (int64_t)SIDE * SIDE * 4;
    char graph[80];
    snprintf(graph, sizeof(graph), "[in]split[a][b];[b]pad=%d:%d[c]", SIDE, SIDE);
    for (int way = 0; way < 2; way++) {
        int64_t f = outputs(graph, NAMES("in\0a\0c"), ONE_VIDEO, 2);
        CHECK(f > 0);
        int sent[2] = {0, 0}, came = 0, others = 0, full = 0;
        for (;;) {
            int64_t n = pion_ffmpeg_filter_next_of(f, 0, &out, info);
            if (n == PION_FFMPEG_E_OUTPUT_FULL) {
                EQ(pion_ffmpeg_filter_next_of(f, 0, &out, info), PION_FFMPEG_E_OUTPUT_FULL);
                EQ(pion_ffmpeg_filter_next(f, &out, info), PION_FFMPEG_E_OUTPUT_FULL);
                int64_t waits = sent[0] - others;
                CHECK(waits * size > PION_FFMPEG_FILTER_HELD_BYTES - size && (waits - 2) * size <= PION_FFMPEG_FILTER_HELD_BYTES);
                full++;
                if (way == 0) {
                    EQ(pion_ffmpeg_filter_close_output(f, 1), 0);
                    continue;
                }
                for (int i = 0; i < 10; i++) { // what waits is there without more pictures
                    EQ(pion_ffmpeg_filter_next_of(f, 1, &out, info), size);
                    EQ(info[1], others++ * 40000);
                    pion_ffmpeg_free(out);
                }
            } else if (n > 0) {
                EQ(info[1], came++ * 40000);
                pion_ffmpeg_free(out);
            } else {
                EQ(n, 0);
                if (info[0] == 0) {
                    break;
                }
                send_next(f, 0, sent, N);
            }
        }
        EQ(came, N);
        CHECK(way == 0 ? full == 1 : full >= 2);
        while (way == 1 && pion_ffmpeg_filter_next_of(f, 1, &out, info) > 0) {
            EQ(info[1], others++ * 40000);
            pion_ffmpeg_free(out);
        }
        EQ(others, way == 0 ? 0 : N);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }

    // The same for pictures that the graph makes itself, where no input is ever asked for.
    snprintf(graph, sizeof(graph), "[in]null[a];color=s=%dx%d,split[b][c]", SIDE, SIDE);
    int64_t f = outputs(graph, NAMES("in\0a\0b\0c"), ONE_VIDEO, 3);
    CHECK(f > 0);
    int64_t got = 0;
    for (int i = 0; i < N && got != PION_FFMPEG_E_OUTPUT_FULL; i++) {
        got = pion_ffmpeg_filter_next_of(f, 1, &out, info);
        CHECK(got == size || got == PION_FFMPEG_E_OUTPUT_FULL);
        pion_ffmpeg_free(out);
    }
    EQ(got, PION_FFMPEG_E_OUTPUT_FULL);
    EQ(pion_ffmpeg_filter_close(f), 0);

    // The same with sound.
    static const int64_t second[] = {1, 1, 0, 0, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 2, 0};
    static int16_t pcm[RATE * 2];
    const int most = (int)(PION_FFMPEG_FILTER_HELD_BYTES / (int64_t)sizeof(pcm));
    f = outputs("[in]asplit=3[a][b][c];[b][c]amix[d]", NAMES("in\0a\0d"), second, 2);
    CHECK(f > 0);
    int seconds = 0;
    for (int64_t n = 0; n != PION_FFMPEG_E_OUTPUT_FULL;) {
        n = pion_ffmpeg_filter_next_of(f, 0, &out, info);
        CHECK(n >= 0 || n == PION_FFMPEG_E_OUTPUT_FULL);
        pion_ffmpeg_free(out);
        if (n == 0) {
            EQ(info[0], -1);
            CHECK(++seconds <= most + 2);
            EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, sizeof(pcm), 0, RATE, 2, PION_FFMPEG_UNKNOWN), 1);
        }
    }
    CHECK(seconds > most / 2);
    // Closed, it frees what waited, and what comes afterwards.
    EQ(pion_ffmpeg_filter_close_output(f, 1), 0);
    int64_t before = memory_used();
    for (int i = 0; i < 2 * most; i++) {
        int64_t n = pion_ffmpeg_filter_next_of(f, 0, &out, info);
        CHECK(n >= 0);
        pion_ffmpeg_free(out);
        if (n == 0) {
            EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, sizeof(pcm), 0, RATE, 2, PION_FFMPEG_UNKNOWN), 1);
        }
    }
    CHECK(memory_used() - before < PION_FFMPEG_FILTER_HELD_BYTES / 4);
    EQ(pion_ffmpeg_filter_close(f), 0);

    // A closed output is asked for frames all the same: `loudnorm` takes a little each time, and the rest piles up
    // before it.
    f = outputs("[in]asplit[a][b];[b]loudnorm[d]", NAMES("in\0a\0d"), second, 2);
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_close_output(f, 1), 0);
    const int loud_s = !has_all(PLAIN) ? 4 : PION_FFMPEG_FILTER_HELD_BYTES <= 16 << 20 ? 26 : 40; // only there is memory counted
    for (int sent = 0; sent < loud_s;) { // each second costs FFmpeg 40 ms
        int64_t n = pion_ffmpeg_filter_next_of(f, 0, &out, info);
        CHECK(n >= 0);
        pion_ffmpeg_free(out);
        if (n == 0) {
            before = ++sent == 10 ? memory_used() : before; // it has its own buffers by then
            EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, sizeof(pcm), 0, RATE, 2, PION_FFMPEG_UNKNOWN), 1);
        }
    }
    CHECK(memory_used() - before < PION_FFMPEG_FILTER_HELD_BYTES / 4);
    EQ(pion_ffmpeg_filter_close(f), 0);

    // An input that leads only to a closed output is over, and the mixer behind it does not wait for it.
    static const int64_t both[] = {2, 1, 0, 0, PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 2, 0,
                                   PION_FFMPEG_KIND_AUDIO, 0, 0, 0, 0, RATE, 2, 0};
    f = outputs("[x]asplit[a][b];[b][y]amix[d]", NAMES("x\0y\0a\0d"), both, 2);
    CHECK(f > 0);
    EQ(pion_ffmpeg_filter_close_output(f, 1), 0);
    EQ(pion_ffmpeg_filter_audio(f, 1, (uint8_t *)pcm, sizeof(pcm), 0, RATE, 2, PION_FFMPEG_UNKNOWN), 0);
    before = memory_used();
    for (int i = 0; i < 2 * most; i++) {
        int64_t n = pion_ffmpeg_filter_next_of(f, -1, &out, info);
        CHECK(n >= 0);
        pion_ffmpeg_free(out);
        if (n == 0) {
            EQ(info[0], -1);
            EQ(info[1], 0);
            EQ(pion_ffmpeg_filter_audio(f, 0, (uint8_t *)pcm, sizeof(pcm), 0, RATE, 2, PION_FFMPEG_UNKNOWN), 1);
        }
    }
    CHECK(memory_used() - before < PION_FFMPEG_FILTER_HELD_BYTES / 4);
    EQ(pion_ffmpeg_filter_close(f), 0);
}

// The notes are those of the frame given last, whichever output it was of and however long it waited.
static void test_output_notes(void) {
    int64_t info[PION_FFMPEG_FILTER_INFO_CELLS];
    uint8_t *out = NULL;
    const char *value = NULL;
    int64_t f = outputs("[in]split[a][b];[a]metadata=add:key=who:value=one[x];[b]metadata=add:key=who:value=two[y]",
                        NAMES("in\0x\0y"), ONE_VIDEO, 2);
    CHECK(f > 0);
    int sent[2] = {0, 0};
    for (int i = 0; i < 3; i++) {
        send_next(f, 0, sent, 9);
    }
    static const int order[] = {0, 1, 1, 0, 0, 1};
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        CHECK(pion_ffmpeg_filter_next_of(f, order[i], &out, info) > 0);
        pion_ffmpeg_free(out);
        CHECK(noted(f, "who", &value) && strcmp(value, order[i] == 0 ? "one" : "two") == 0);
    }
    EQ(pion_ffmpeg_filter_next_of(f, 0, &out, info), 0);
    CHECK(!noted(f, "", &value));
    EQ(pion_ffmpeg_filter_close(f), 0);
}

// What one way through the graph fails with ends all of it, after what had come out.
static void test_output_fails(void) {
    int64_t info[PION_FFMPEG_FILTER_INFO_CELLS];
    uint8_t *out = NULL;
    for (int way = -1; way < 2; way++) {
        int64_t f = outputs("[in]split[a][b];[b]scale=w='if(gte(n,3),2147483000,32)':h=24:eval=frame[c]", NAMES("in\0a\0c"), ONE_VIDEO, 2);
        CHECK(f > 0);
        int sent[2] = {0, 0}, came[2] = {0, 0};
        int64_t n = 0;
        while (sent[0] < 20) {
            n = pion_ffmpeg_filter_next_of(f, way, &out, info);
            if (n < 0) {
                break;
            }
            if (n > 0) {
                came[info[PION_FFMPEG_FILTER_INFO_OUTPUT]]++;
                pion_ffmpeg_free(out);
            } else {
                send_next(f, 0, sent, 20);
            }
        }
        CHECK(n < 0 && n != PION_FFMPEG_E_LIMIT && n != AVERROR_BUG); // its own error, not one about a frame it gave
        for (int i = 0; i < 2; i++) {
            int64_t m;
            while ((m = pion_ffmpeg_filter_next_of(f, i, &out, info)) > 0) {
                came[i]++;
                pion_ffmpeg_free(out);
            }
            EQ(m, n);
            EQ(pion_ffmpeg_filter_next_of(f, i, &out, info), n);
        }
        EQ(pion_ffmpeg_filter_next_of(f, -1, &out, info), n);
        // The last picture sent is the one that failed, and the other way it may have got through. None is lost.
        CHECK(sent[0] >= 3 && sent[0] <= 5);
        EQ(came[1], sent[0] - 1);
        CHECK(came[0] == sent[0] || came[0] == sent[0] - 1);
        EQ(pion_ffmpeg_filter_close(f), 0);
    }
}

static void *race_outputs(void *arg) {
    int64_t f = *(int64_t *)arg;
    static const uint8_t rgba[W * H * 4];
    for (int i = 0; i < 100000; i++) {
        int64_t info[PION_FFMPEG_FILTER_INFO_CELLS];
        uint8_t *out = NULL;
        int64_t n = i % 2 == 0 ? pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, PION_FFMPEG_UNKNOWN)
                    : i == 41  ? pion_ffmpeg_filter_close_output(f, 2)
                               : pion_ffmpeg_filter_next_of(f, i / 2 % 4 - 1, &out, info);
        pion_ffmpeg_free(out);
        if (n == PION_FFMPEG_E_BAD_HANDLE) {
            return NULL;
        }
        CHECK(n >= 0 || n == PION_FFMPEG_E_OUTPUT_FULL);
    }
    return NULL;
}

static void test_output_race(void) {
    for (int round = 0; round < 8; round++) {
        int64_t f = outputs("[in]split=3[a][b][c];[b]hflip[d];[c]fps=5[e]", NAMES("in\0a\0d\0e"), ONE_VIDEO, 3);
        CHECK(f > 0);
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            CHECK(pthread_create(&t[i], NULL, race_outputs, &f) == 0);
        }
        sleep_ms(round);
        EQ(pion_ffmpeg_filter_close(f), 0);
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
    }
}

typedef struct race {
    int64_t handle;
    int bad;
} race_t;

static void *race_read(void *arg) {
    race_t *x = arg;
    for (int i = 0; i < 100000; i++) {
        int64_t info[9];
        uint8_t *out = NULL;
        int64_t n = pion_ffmpeg_reader_next(x->handle, &out, info);
        if (n == PION_FFMPEG_E_BAD_HANDLE) {
            return NULL;
        }
        if (n < 0 || (n == 0 && pion_ffmpeg_reader_seek(x->handle, 0) != 0 &&
                      pion_ffmpeg_reader_seek(x->handle, 0) != PION_FFMPEG_E_BAD_HANDLE)) {
            __atomic_store_n(&x->bad, 1, __ATOMIC_SEQ_CST);
        }
        pion_ffmpeg_free(out);
    }
    return NULL;
}

static void test_race(void) {
    char path[512];
    at(path, "a.mkv");
    for (int round = 0; round < 8; round++) {
        if (!has_try(round)) {
            continue;
        }
        race_t x = {reader(path, 1, 1), 0};
        CHECK(x.handle > 0);
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            CHECK(pthread_create(&t[i], NULL, race_read, &x) == 0);
        }
        sleep_ms(round);
        EQ(pion_ffmpeg_reader_close(x.handle), 0);
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
        EQ(x.bad, 0);
    }
}

// ---------------------------------------------------------------------------------------------
// Feeds
// ---------------------------------------------------------------------------------------------

// Who serves a feed: `data`, or with none the endless sound of `wave_at`.
typedef struct server {
    int64_t feed;
    const uint8_t *data;
    int64_t len;
    int64_t piece;     // bytes at a time
    int64_t stop;      // after that many bytes it does `then`; -1 = never
    int then;          // 0: it leaves without a word, 1: `feed_fail`, 2: it stays, but gives no more
    int64_t sent, last_offset, longest; // `longest`: of the ranges that it was asked for
    int over;
    int64_t until; // where what it gave last ends
} server_t;

// It has 32 bits for each sample: of a WAV with 16 FFmpeg reads 32 packets, whenever one is opened, to see whether they
// hide DTS.
enum { WAVE_HEAD = 44, WAVE_AGAIN = 1 << 21 }; // after so many bytes the sound begins anew
static uint8_t g_wave[WAVE_AGAIN];
static uint8_t wave_at(int64_t i, int64_t len) {
    static const uint8_t head[WAVE_HEAD] = "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\1\0\1\0\x80\xbb\0\0\0\xee\2\0\4\0\x20\0" "data";
    if (i >= WAVE_HEAD) {
        return g_wave[(i - WAVE_HEAD) % WAVE_AGAIN];
    }
    int64_t size = i >= 40 ? len - WAVE_HEAD : len - 8;
    int part = (i >= 4 && i < 8) ? (int)i - 4 : i >= 40 ? (int)i - 40 : -1;
    return part < 0 ? head[i] : (uint8_t)(size >> (8 * part));
}

static void put_wave(uint8_t *to, int64_t from, int64_t n, int64_t len) {
    while (n > 0) {
        int64_t at = (from - WAVE_HEAD) % WAVE_AGAIN, m = from < WAVE_HEAD ? 1 : FFMIN(n, WAVE_AGAIN - at);
        if (from < WAVE_HEAD) {
            *to = wave_at(from, len);
        } else {
            memcpy(to, g_wave + at, (size_t)m);
        }
        to += m;
        from += m;
        n -= m;
    }
}

static void *serve(void *arg) {
    server_t *v = arg;
    uint8_t *piece = malloc((size_t)v->piece);
    CHECK(piece != NULL);
    int64_t range[2];
    int rc = 0;
    while ((rc = pion_ffmpeg_feed_next(v->feed, range)) == 1) {
        CHECK(range[0] >= 0 && range[1] > 0 && range[1] <= 2 << 20 && range[0] + range[1] <= v->len);
        v->last_offset = range[0];
        v->longest = FFMAX(v->longest, range[1]);
        for (int64_t from = range[0]; from < range[0] + range[1];) {
            // Up to the end of the input, as a server does that was asked without an end.
            int64_t n = v->len - from < v->piece ? v->len - from : v->piece;
            if (v->stop >= 0 && v->sent + n > v->stop) {
                if (v->then == 1) {
                    EQ(pion_ffmpeg_feed_fail(v->feed), 0);
                }
                while (v->then == 2 && (rc = pion_ffmpeg_feed_next(v->feed, range)) == 1) {
                    sleep_ms(1);
                }
                free(piece);
                return NULL;
            }
            if (v->data != NULL) {
                memcpy(piece, v->data + from, (size_t)n);
            } else {
                put_wave(piece, from, n, v->len);
            }
            rc = pion_ffmpeg_feed_give(v->feed, from, piece, n);
            if (rc != 1) {
                CHECK(rc == 0 || rc == PION_FFMPEG_E_BAD_HANDLE);
                break;
            }
            v->sent += n;
            from += n;
            v->until = from;
        }
    }
    CHECK(rc == 0 || rc == PION_FFMPEG_E_BAD_HANDLE);
    v->over = 1;
    free(piece);
    return NULL;
}

static void server(const uint8_t *data, int64_t len, int64_t piece, int32_t timeout_ms, pthread_t *t, server_t *v) {
    *v = (server_t){pion_ffmpeg_feed_new(len, timeout_ms), data, len, piece, -1, 0, 0, 0, 0, 0, 0};
    CHECK(v->feed > 0);
    for (uint32_t i = 1; data == NULL && g_wave[1] == 0 && i <= WAVE_AGAIN; i++) { // from the end, so [1] is among the last
        g_wave[WAVE_AGAIN - i] = (uint8_t)((uint64_t)(WAVE_AGAIN - i) * 2654435761u >> 13);
    }
    if (t != NULL) {
        CHECK(pthread_create(t, NULL, serve, v) == 0);
    }
}

// Both readers give the same, up to `most` frames.
static void expect_same(int64_t a, int64_t b, int most) {
    for (int i = 0; i < most; i++) {
        int64_t ia[9], ib[9];
        uint8_t *oa = NULL, *ob = NULL;
        int64_t n = pion_ffmpeg_reader_next(a, &oa, ia);
        EQ(pion_ffmpeg_reader_next(b, &ob, ib), n);
        CHECK(n >= 0 && memcmp(ia, ib, sizeof(ia)) == 0 && (n == 0 || memcmp(oa, ob, (size_t)n) == 0));
        pion_ffmpeg_free(oa);
        pion_ffmpeg_free(ob);
        if (n == 0) {
            return;
        }
    }
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void *close_feed(void *arg) {
    sleep_ms(20);
    EQ(pion_ffmpeg_feed_close(*(int64_t *)arg), 0);
    return NULL;
}

static void *close_reader(void *arg) {
    sleep_ms(20);
    EQ(pion_ffmpeg_reader_close(*(int64_t *)arg), 0);
    return NULL;
}

static void test_feed(void) {
    char path[512], other[1200];
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    int64_t info[16], range[2];
    uint8_t *out = NULL;
    server_t v;
    pthread_t t, u;

    // The same as from memory, whatever the pieces and wherever the index is, and after any seek.
    static const char *const files[] = {"a.mkv", "b.mp4", "c.ts"};
    static const int64_t pieces[] = {977, 65536, 1 << 20};
    for (int i = 0; i < 9; i++) {
        if (!takes(PLAIN, i, 4)) {
            continue;
        }
        int64_t len = 0;
        uint8_t *data = slurp(at(path, files[i / 3]), &len);
        int64_t r = pion_ffmpeg_reader_open_bytes(data, len, cfg);
        server(data, len, pieces[i % 3], 60000, &t, &v);
        int64_t f = pion_ffmpeg_reader_open_feed(v.feed, cfg);
        CHECK(r > 0);
        if (f <= 0) {
            EQ(f, 1);
        }
        EQ(pion_ffmpeg_reader_open_feed(v.feed, cfg), PION_FFMPEG_E_BAD_ARG); // it has its reader
        expect_same(r, f, i % 3 == 0 ? 1000 : 20);
        static const int64_t to[] = {1300000, 0, 1900000, 640000};
        for (int k = 0; k < 4; k++) {
            EQ(pion_ffmpeg_reader_seek(r, to[k]), 0);
            EQ(pion_ffmpeg_reader_seek(f, to[k]), 0);
            expect_same(r, f, i % 3 == 0 && k == 3 ? 1000 : 5);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(pion_ffmpeg_reader_close(f), 0);
        pthread_join(t, NULL); // told that it is over
        EQ(v.over, 1);
        CHECK(v.sent <= len + 1024 * 1024 * 2); // all of it fits in the cache: nothing twice, but what came unasked
        EQ(pion_ffmpeg_feed_next(v.feed, range), 0);
        EQ(pion_ffmpeg_feed_close(v.feed), 0);
        EQ(pion_ffmpeg_feed_next(v.feed, range), PION_FFMPEG_E_BAD_HANDLE);
        EQ(pion_ffmpeg_feed_close(v.feed), PION_FFMPEG_E_BAD_HANDLE);
        free(data);
    }

    // More than the cache holds, there and back; and only what is needed of it.
#if defined(PION_FFMPEG_TESTING)
    const int64_t LONG = (9 << 20) + WAVE_HEAD, FAR_US = 22000000;
#else
    const int64_t LONG = (20 << 20) + WAVE_HEAD, FAR_US = 100000000;
#endif
    int64_t sound_only[PION_FFMPEG_RCFG_CELLS] = {0, 1, 0, 0, 0, 0, 1};
    server(NULL, LONG, 65536, 60000, &t, &v);
    int64_t r = pion_ffmpeg_reader_open_feed(v.feed, sound_only);
    CHECK(r > 0);
    for (int round = 0; round < 2; round++) {
        int64_t pos = 0, n = 0;
        while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
            for (int64_t i = pos; i < pos + n; i += 97) { // the upper half of each sample
                EQ(out[i - pos], wave_at(WAVE_HEAD + 2 * i + 2 - i % 2, LONG));
            }
            pos += n;
            pion_ffmpeg_free(out);
        }
        EQ(n, 0);
        EQ(WAVE_HEAD + 2 * pos, LONG);
        EQ(pion_ffmpeg_reader_seek(r, 0), 0);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    pthread_join(t, NULL);
    // Long ones, once it goes on and on, and each piece about once a round. How many they are depends on who is faster: from
    // the second round on they end where a piece is still here.
    EQ(v.longest, 2 << 20);
    CHECK(v.sent <= 3 * LONG);
    EQ(pion_ffmpeg_feed_close(v.feed), 0);
    server(NULL, LONG, 4096, 60000, &t, &v);
    r = pion_ffmpeg_reader_open_feed(v.feed, sound_only);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_seek(r, FAR_US), 0);
    CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
    CHECK(info[1] <= FAR_US && info[1] + info[2] > FAR_US);
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_reader_close(r), 0);
    pthread_join(t, NULL);
    CHECK(v.sent < 3 << 20); // 1 MiB, and as much again when what is asked for ahead comes before the close
    EQ(pion_ffmpeg_feed_close(v.feed), 0);

    // Who serves it leaves, stays without giving, or says that it failed: in the middle, or before anything came.
    // The reader never waits longer than the timeout, never takes it for the end, and stays failed.
    static const int32_t why[] = {PION_FFMPEG_E_FEED_TIMEOUT, PION_FFMPEG_E_FEED_FAILED, PION_FFMPEG_E_FEED_TIMEOUT};
    for (int i = 0; i < 6; i++) {
        server(NULL, LONG, 65536, i % 3 == 1 ? 60000 : 150, NULL, &v);
        v.stop = i < 3 ? 1 << 20 : 0;
        v.then = i % 3;
        CHECK(pthread_create(&t, NULL, serve, &v) == 0);
        int64_t since = now_ms();
        r = pion_ffmpeg_reader_open_feed(v.feed, sound_only);
        int64_t n = r;
        if (i < 3) {
            CHECK(r > 0);
            while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
                pion_ffmpeg_free(out);
            }
        }
        EQ(n, why[i % 3]);
        // FFmpeg's clock may go on by 16 ms at a time on Windows: its 150 ms can be fewer by another one.
        CHECK(now_ms() - since < 30000 && (i % 3 == 1 || now_ms() - since >= 150));
        if (i < 3) {
            EQ(pion_ffmpeg_reader_next(r, &out, info), n);
            EQ(pion_ffmpeg_reader_seek(r, 0), n);
            EQ(pion_ffmpeg_reader_next(r, &out, info), n);
            EQ(pion_ffmpeg_reader_info(r, info, other), 1); // what is known stays known
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_feed_next(v.feed, range), 0);
        EQ(pion_ffmpeg_feed_give(v.feed, 0, (const uint8_t *)"x", 1), 0);
        EQ(pion_ffmpeg_feed_close(v.feed), 0);
    }

    // A close ends what waits, at once: of the feed while a reader is opened, of the reader while it reads.
    int64_t since = now_ms();
    server(NULL, LONG, 65536, 60000, NULL, &v);
    CHECK(pthread_create(&t, NULL, close_feed, &v.feed) == 0);
    EQ(pion_ffmpeg_reader_open_feed(v.feed, sound_only), PION_FFMPEG_E_FEED_CLOSED);
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_reader_open_feed(v.feed, sound_only), PION_FFMPEG_E_BAD_HANDLE);
    server(NULL, LONG, 65536, 60000, NULL, &v);
    v.stop = 1 << 20;
    v.then = 2;
    CHECK(pthread_create(&t, NULL, serve, &v) == 0);
    r = pion_ffmpeg_reader_open_feed(v.feed, sound_only);
    CHECK(r > 0);
    CHECK(pthread_create(&u, NULL, close_reader, &r) == 0);
    int64_t n = 0;
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        pion_ffmpeg_free(out);
    }
    EQ(n, PION_FFMPEG_E_BAD_HANDLE);
    pthread_join(u, NULL);
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_feed_close(v.feed), 0);
    CHECK(now_ms() - since < 30000);

    // Both at any moment, in either order.
    for (int round = 0; round < 24; round++) {
        if (!has_try(round)) {
            continue;
        }
        server(NULL, LONG, 4096, 60000, &t, &v);
        r = pion_ffmpeg_reader_open_feed(v.feed, sound_only);
        CHECK(r > 0);
        race_t x = {r, 0};
        CHECK(pthread_create(&u, NULL, race_read, &x) == 0);
        sleep_us(round * 100);
        if (round % 2 == 0) {
            EQ(pion_ffmpeg_reader_close(r), 0);
            EQ(pion_ffmpeg_feed_close(v.feed), 0);
        } else {
            EQ(pion_ffmpeg_feed_close(v.feed), 0);
            EQ(pion_ffmpeg_reader_close(r), 0); // it may have failed first: `bad` says nothing here
        }
        pthread_join(u, NULL);
        pthread_join(t, NULL);
        CHECK(round % 2 == 1 || x.bad == 0);
    }

    // Nothing that is refused, not wanted or behind the end does anything.
    EQ(pion_ffmpeg_feed_new(0, 1000), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_feed_new(-1, 1000), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_feed_new(INT64_MAX, 1000), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_feed_new(10, 0), PION_FFMPEG_E_BAD_ARG);
    int64_t f = pion_ffmpeg_feed_new(10, 50);
    CHECK(f > 0);
    EQ(pion_ffmpeg_feed_give(f, 0, (const uint8_t *)"0123456789", 10), 0); // nobody asked yet
    EQ(pion_ffmpeg_feed_give(f, 0, (const uint8_t *)"0123456789A", 11), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_feed_give(f, 11, NULL, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_feed_give(f, -1, (const uint8_t *)"0", 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_feed_give(f, 0, NULL, 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_feed_next(f, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_next(f, &out, info), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_close(f), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_open_feed(f, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_open_feed(f, sound_only), PION_FFMPEG_E_FEED_TIMEOUT); // nobody serves it
    EQ(pion_ffmpeg_reader_open_feed(f, sound_only), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_feed_close(f), 0);
    r = reader(at(path, "a.mkv"), 1, 0);
    EQ(pion_ffmpeg_reader_open_feed(r, cfg), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_feed_next(r, range), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_feed_close(r), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // What a playlist names stays unread, as from memory.
    snprintf(other, sizeof(other), "#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:2,\nfile:%s\n#EXT-X-ENDLIST\n", at(path, "b.mp4"));
    server((const uint8_t *)other, (int64_t)strlen(other), 4096, 60000, &t, &v);
    CHECK(pion_ffmpeg_reader_open_feed(v.feed, cfg) < 0);
    pthread_join(t, NULL); // a failed open ends the feed too
    EQ(v.over, 1);
    EQ(pion_ffmpeg_feed_close(v.feed), 0);
}

typedef struct ahead {
    int64_t reader, end; // what its last call said
    uint8_t *late[FRAMES];
    int n, over;
} ahead_t;

static void *read_ahead(void *arg) {
    ahead_t *x = arg;
    int64_t info[9];
    while ((x->end = pion_ffmpeg_reader_next_late(x->reader, &x->late[x->n], info)) > 0) {
        CHECK(x->n + 1 < FRAMES);
        __atomic_add_fetch(&x->n, 1, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&x->over, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

static void take_ahead(const ahead_t *x, int i) {
    static uint8_t want[W * H * 4], got[W * H * 4];
    EQ(pion_ffmpeg_reader_picture(x->reader, x->late[i], got, sizeof(got)), 0);
    paint(want, i);
    CHECK(memcmp(got, want, sizeof(got)) == 0);
}

// Pictures that swscale made can be taken while another thread waits in the reader for more of the film.
static void test_late_meanwhile(void) {
    char path[512];
    static const int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    int64_t len = 0;
    uint8_t *data = slurp(at(path, "a.mkv"), &len);
    server_t v;
    pthread_t t, u;
    server(data, len, 4096, 10000, NULL, &v);
    v.stop = len / 2;
    v.then = 2;
    CHECK(pthread_create(&t, NULL, serve, &v) == 0);
    ahead_t x = {.reader = pion_ffmpeg_reader_open_feed(v.feed, cfg)};
    CHECK(x.reader > 0 && pthread_create(&u, NULL, read_ahead, &x) == 0);
    int n = 0, before = 0;
    do { // until it gets no further
        before = n;
        sleep_ms(20);
        n = __atomic_load_n(&x.n, __ATOMIC_SEQ_CST);
    } while (n == 0 || n != before);
    for (int i = 0; i < n; i++) {
        take_ahead(&x, i);
    }
    EQ(__atomic_load_n(&x.over, __ATOMIC_SEQ_CST), 0); // it waits as before
    EQ(pion_ffmpeg_reader_close(x.reader), 0);
    pthread_join(u, NULL);
    pthread_join(t, NULL);
    EQ(x.end, PION_FFMPEG_E_BAD_HANDLE);
    for (; n < x.n; n++) { // it did get further: on a busy machine a pause proves nothing
        take_ahead(&x, n);
    }
    EQ(pion_ffmpeg_feed_close(v.feed), 0);
    free(data);
}

// ---------------------------------------------------------------------------------------------
// Parts
// ---------------------------------------------------------------------------------------------

typedef struct giver {
    int64_t bell, parts;
    const uint8_t *data;
    int64_t len, piece;
    int most; // pieces that may wait at once
    int then; // after the last one: 0 `parts_end`, 1 `parts_fail`, 2 nothing
} giver_t;

static void *give_parts(void *arg) {
    giver_t *g = arg;
    int64_t waiting[2], heard = 0;
    for (int64_t from = 0; from < g->len; from += g->piece) {
        for (;;) {
            int64_t rings = pion_ffmpeg_bell_wait(g->bell, -1, 0);
            CHECK(rings >= heard);
            EQ(pion_ffmpeg_parts_waiting(g->parts, waiting), 0);
            CHECK(waiting[0] <= g->most && waiting[1] <= g->piece * g->most && (waiting[0] == 0) == (waiting[1] == 0));
            if (waiting[0] < g->most) {
                break;
            }
            heard = pion_ffmpeg_bell_wait(g->bell, rings, 60000);
            CHECK(heard > rings);
        }
        int64_t n = g->len - from < g->piece ? g->len - from : g->piece;
        int32_t rc = pion_ffmpeg_parts_give(g->parts, g->data + from, n);
        if (rc == 0) {
            return NULL;
        }
        EQ(rc, 1);
    }
    EQ(g->then == 0 ? pion_ffmpeg_parts_end(g->parts) : g->then == 1 ? pion_ffmpeg_parts_fail(g->parts) : 0, 0);
    return NULL;
}

static int64_t parts_of(giver_t *g, const char *format, int32_t timeout_ms, pthread_t *t) {
    g->bell = pion_ffmpeg_bell_new();
    CHECK(g->bell > 0);
    g->parts = pion_ffmpeg_parts_new(g->bell, format, (int64_t)strlen(format), timeout_ms);
    CHECK(g->parts > 0 && pthread_create(t, NULL, give_parts, g) == 0);
    return g->parts;
}

static void parts_gone(giver_t *g, pthread_t t) {
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_parts_close(g->parts), 0);
    EQ(pion_ffmpeg_parts_close(g->parts), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_bell_close(g->bell), 0);
    EQ(pion_ffmpeg_bell_wait(g->bell, 0, -1), PION_FFMPEG_E_BAD_HANDLE);
}

static void *close_parts(void *arg) {
    sleep_ms(20);
    EQ(pion_ffmpeg_parts_close(*(int64_t *)arg), 0);
    return NULL;
}

static void *ring_bell(void *arg) {
    sleep_ms(20);
    EQ(pion_ffmpeg_bell_ring(*(int64_t *)arg), 0);
    return NULL;
}

static void *close_bell(void *arg) {
    sleep_ms(20);
    EQ(pion_ffmpeg_bell_close(*(int64_t *)arg), 0);
    return NULL;
}

static void *still_coming(void *arg) {
    int64_t p = *(int64_t *)arg;
    for (int i = 0; i < 12; i++) {
        usleep(100000);
        CHECK(pion_ffmpeg_parts_give(p, NULL, 0) == 1);
    }
    CHECK(pion_ffmpeg_parts_fail(p) == 0);
    return NULL;
}

static void test_parts(void) {
    char path[512];
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    int64_t info[16], clock = -1, other = -1;
    uint8_t *out = NULL;
    pthread_t t, u;
    make(at(path, "frag.mp4"), NAMES("\0movflags=+frag_keyframe+empty_moov+default_base_moof\0mpeg4\0\0g=12\nqmax=4\0" AAC), 4000000);

    // The same as from memory, whatever the pieces; a seek leaves out what ends before it.
    static const char *const files[] = {"c.ts", "frag.mp4"}, *const formats[] = {"mpegts", "mov"};
    static const int64_t pieces[] = {491, 65536, 1 << 24}; // 491: the first ends within the description of a stream
    for (int i = 0; i < 12; i++) {
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        giver_t g = {.piece = pieces[i % 3], .most = 1 + i % 2};
        uint8_t *data = slurp(at(path, files[i / 6]), &g.len);
        g.data = data;
        int64_t r = pion_ffmpeg_reader_open_bytes(data, g.len, cfg);
        int64_t p = pion_ffmpeg_reader_open_parts(parts_of(&g, formats[i / 6], 60000, &t), cfg);
        CHECK(r > 0);
        if (p <= 0) {
            EQ(p, 1);
        }
        EQ(pion_ffmpeg_reader_open_parts(g.parts, cfg), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_reader_clock(r, &clock), 0);
        EQ(pion_ffmpeg_reader_clock(p, &other), 0);
        EQ(other, clock);
        if (i % 6 < 3) {
            expect_same(r, p, 1000);
        } else {
            int64_t first[2] = {-1, -1}, n = 0;
            EQ(pion_ffmpeg_reader_seek(p, 1000000), 0);
            while ((n = pion_ffmpeg_reader_next(p, &out, info)) > 0) {
                CHECK(info[1] + info[2] > 1000000);
                int k = info[0] == PION_FFMPEG_KIND_AUDIO;
                first[k] = first[k] < 0 ? info[1] : first[k];
                pion_ffmpeg_free(out);
            }
            EQ(n, 0);
            CHECK(first[0] >= 0 && first[0] <= 1000000 && first[1] >= 0 && first[1] <= 1000000);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(pion_ffmpeg_reader_close(p), 0);
        parts_gone(&g, t);
        free(data);
    }

    // It fails, or nothing more comes, in the middle or before anything did; and it is closed while the reader waits.
    static const int32_t why[] = {PION_FFMPEG_E_FEED_FAILED, PION_FFMPEG_E_FEED_TIMEOUT, PION_FFMPEG_E_BAD_HANDLE};
    for (int i = 0; i < 5; i++) {
        giver_t g = {.piece = 65536, .most = 2, .then = i % 3 == 0 ? 1 : 2};
        uint8_t *data = slurp(at(path, "frag.mp4"), &g.len);
        g.data = data;
        g.len = i < 3 ? g.len / 2 : 0;
        int64_t since = now_ms();
        int64_t n = pion_ffmpeg_reader_open_parts(parts_of(&g, "mov", i % 3 == 1 ? 150 : 60000, &t), cfg);
        if (i >= 3) {
            EQ(n, why[i % 3]);
        } else {
            int64_t r = n;
            CHECK(r > 0);
            if (i == 2) {
                CHECK(pthread_create(&u, NULL, close_reader, &r) == 0);
            }
            while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
                pion_ffmpeg_free(out);
            }
            EQ(n, why[i]);
            EQ(pion_ffmpeg_reader_next(r, &out, info), n);
            EQ(pion_ffmpeg_reader_seek(r, 0), n);
            if (i == 2) {
                pthread_join(u, NULL);
            } else {
                EQ(pion_ffmpeg_reader_close(r), 0);
            }
        }
        CHECK(now_ms() - since < 30000);
        parts_gone(&g, t);
        free(data);
    }

    int64_t bell = pion_ffmpeg_bell_new();
    int64_t waits = pion_ffmpeg_parts_new(bell, "mov", 3, 60000);
    CHECK(bell > 0 && waits > 0 && pthread_create(&t, NULL, close_parts, &waits) == 0);
    EQ(pion_ffmpeg_reader_open_parts(waits, cfg), PION_FFMPEG_E_FEED_CLOSED);
    pthread_join(t, NULL);
    waits = pion_ffmpeg_parts_new(bell, "mov", 3, 800); // less than it takes until the end comes
    CHECK(waits > 0 && pthread_create(&t, NULL, still_coming, &waits) == 0);
    EQ(pion_ffmpeg_reader_open_parts(waits, cfg), PION_FFMPEG_E_FEED_FAILED);
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_parts_close(waits), 0);
    EQ(pion_ffmpeg_bell_close(bell), 0);
    bell = pion_ffmpeg_bell_new();
    CHECK(bell > 0);
    EQ(pion_ffmpeg_bell_wait(bell, 0, 5), 0);
    EQ(pion_ffmpeg_bell_wait(bell, 7, 60000), 0);
    CHECK(pthread_create(&t, NULL, ring_bell, &bell) == 0);
    EQ(pion_ffmpeg_bell_wait(bell, 0, -1), 1);
    pthread_join(t, NULL);
    // Only close once the waiter heard the ring. A closed bell reports BAD_HANDLE even if it rang first.
    CHECK(pthread_create(&t, NULL, close_bell, &bell) == 0);
    EQ(pion_ffmpeg_bell_wait(bell, 1, -1), PION_FFMPEG_E_BAD_HANDLE);
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_parts_new(bell, "mpegts", 6, 1000), PION_FFMPEG_E_BAD_HANDLE);
    bell = pion_ffmpeg_bell_new();
    static const char *const refused[] = {"hls", "matroska", "", "mpegts,mov", "concat"};
    for (int i = 0; i < 5; i++) {
        EQ(pion_ffmpeg_parts_new(bell, refused[i], (int64_t)strlen(refused[i]), 1000), PION_FFMPEG_E_BAD_ARG);
    }
    EQ(pion_ffmpeg_parts_new(bell, "mpegts", 6, 0), PION_FFMPEG_E_BAD_ARG);
    int64_t p = pion_ffmpeg_parts_new(bell, "mpegts", 6, 1000);
    CHECK(p > 0);
    EQ(pion_ffmpeg_bell_close(bell), 0); // the parts keep what they need of it
    EQ(pion_ffmpeg_parts_give(p, NULL, 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_parts_give(p, NULL, 0), 1);
    EQ(pion_ffmpeg_parts_give(p, (const uint8_t *)"x", 1), 1);
    EQ(pion_ffmpeg_parts_end(p), 0);
    EQ(pion_ffmpeg_parts_end(p), 0);
    EQ(pion_ffmpeg_parts_give(p, (const uint8_t *)"x", 1), PION_FFMPEG_E_BAD_ARG);
    CHECK(pion_ffmpeg_reader_open_parts(p, cfg) < 0);
    EQ(pion_ffmpeg_reader_open_parts(p, cfg), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_feed_close(p), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_parts_close(p), 0);
    unlink(at(path, "frag.mp4"));
}

// ---------------------------------------------------------------------------------------------
// Remuxer
// ---------------------------------------------------------------------------------------------

// What FFmpeg itself reads from a file, to compare with.
typedef struct pkt {
    int stream, size, key;
    int skip;              // the edit list hides it
    int64_t pos;           // in the file
    int64_t pts, dts, dur; // us; UNKNOWN = none
    uint64_t sum;
} pkt_t;
enum { MEDIA_INDEX_STREAMS = 16 };
typedef struct media {
    pkt_t p[4096];
    int n;
    int stream_off[MEDIA_INDEX_STREAMS], stream_cnt[MEDIA_INDEX_STREAMS];
    int *stream_idx;
    AVFormatContext *f;
} media_t;

static uint64_t sum_of(const uint8_t *p, int n) {
    return ((uint64_t)(uint32_t)n << 32) | av_crc(av_crc_get_table(AV_CRC_32_IEEE), 0, p, (size_t)n);
}

static media_t *load_with(const char *path, const char *option, const char *value) {
    media_t *m = calloc(1, sizeof(*m));
    AVPacket *pkt = av_packet_alloc();
    AVDictionary *options = NULL;
    CHECK(m != NULL && pkt != NULL && (option == NULL || av_dict_set(&options, option, value, 0) >= 0));
    EQ(avformat_open_input(&m->f, path, NULL, &options), 0);
    av_dict_free(&options);
    CHECK(avformat_find_stream_info(m->f, NULL) >= 0);
    while (av_read_frame(m->f, pkt) >= 0) {
        CHECK(m->n < 4096);
        const AVRational us = {1, 1000000}, tb = m->f->streams[pkt->stream_index]->time_base;
        pkt_t *o = &m->p[m->n++];
        o->stream = pkt->stream_index;
        if (o->stream >= 0 && o->stream < MEDIA_INDEX_STREAMS) {
            m->stream_cnt[o->stream]++;
        }
        const uint8_t *data = pkt->data;
        o->size = pkt->size;
        if (m->f->streams[pkt->stream_index]->codecpar->codec_id == AV_CODEC_ID_AAC && pkt->size > 7 && data[0] == 0xFF &&
            (data[1] & 0xF7) == 0xF1) { // MPEG-TS wraps every AAC packet in an ADTS header
            data += 7;
            o->size -= 7;
        }
        const AVCodecParameters *par = m->f->streams[pkt->stream_index]->codecpar;
        if (par->codec_id == AV_CODEC_ID_MPEG4 && par->extradata_size > 0 && pkt->size > par->extradata_size &&
            memcmp(data, par->extradata, (size_t)par->extradata_size) == 0) { // and has MPEG-4's headers in the packets
            data += par->extradata_size;
            o->size -= par->extradata_size;
        }
        o->key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        o->skip = (pkt->flags & AV_PKT_FLAG_DISCARD) != 0;
        o->pos = pkt->pos;
        o->pts = pkt->pts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : av_rescale_q(pkt->pts, tb, us);
        o->dts = pkt->dts == AV_NOPTS_VALUE ? PION_FFMPEG_UNKNOWN : av_rescale_q(pkt->dts, tb, us);
        o->dur = av_rescale_q(pkt->duration, tb, us);
        o->sum = sum_of(data, o->size);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    int total = 0, pos[MEDIA_INDEX_STREAMS];
    for (int s = 0; s < MEDIA_INDEX_STREAMS; s++) {
        m->stream_off[s] = pos[s] = total;
        total += m->stream_cnt[s];
    }
    if (total > 0) {
        m->stream_idx = malloc((size_t)total * sizeof(*m->stream_idx));
        CHECK(m->stream_idx != NULL);
        for (int k = 0; k < m->n; k++) {
            int s = m->p[k].stream;
            if (s >= 0 && s < MEDIA_INDEX_STREAMS) {
                m->stream_idx[pos[s]++] = k;
            }
        }
    }
    return m;
}

static media_t *load(const char *path) { return load_with(path, NULL, NULL); }

static void unload(media_t *m) {
    avformat_close_input(&m->f);
    free(m->stream_idx);
    free(m);
}

static int nth(const media_t *m, int stream, int i) {
    if (stream >= 0 && stream < MEDIA_INDEX_STREAMS) {
        return i >= 0 && i < m->stream_cnt[stream] ? m->stream_idx[m->stream_off[stream] + i] : -1;
    }
    for (int k = 0; k < m->n; k++) {
        if (m->p[k].stream == stream && i-- == 0) {
            return k;
        }
    }
    return -1;
}

static int count(const media_t *m, int stream) {
    if (stream >= 0 && stream < MEDIA_INDEX_STREAMS) {
        return m->stream_cnt[stream];
    }
    int n = 0;
    while (nth(m, stream, n) >= 0) {
        n++;
    }
    return n;
}

enum { OFFSET = 1, DRESSED = 2, SECOND_AUDIO = 4, COVER = 8, TURNED = 16, TAGGED = 32, LIVE = 64 };

// Copies `from` with plain libavformat calls, and adds what the bridge's writer does not make.
static void dress(const char *from, const char *to, const char *format, int how, int64_t offset_us) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    const AVRational us = {1, 1000000};
    int audio = 0;
    EQ(avformat_open_input(&in, from, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, format, to) >= 0);
    int streams = (int)in->nb_streams;
    for (int i = 0; i < streams + ((how & SECOND_AUDIO) != 0) + ((how & COVER) != 0); i++) {
        int from_i = i < streams ? i : (how & SECOND_AUDIO) != 0 && i == streams ? 1 : 0;
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[from_i]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = in->streams[from_i]->time_base;
        st->avg_frame_rate = in->streams[from_i]->avg_frame_rate;
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio = i;
            av_dict_set(&st->metadata, "language", i < streams ? "fra" : "deu", 0);
        } else if (i >= streams) {
            st->disposition = AV_DISPOSITION_ATTACHED_PIC;
            st->codecpar->codec_id = AV_CODEC_ID_PNG;
            st->codecpar->extradata_size = 0;
        } else {
            if ((how & TAGGED) != 0) {
                st->codecpar->color_primaries = AVCOL_PRI_BT2020;
                st->codecpar->color_trc = AVCOL_TRC_ARIB_STD_B67;
                st->codecpar->color_space = AVCOL_SPC_BT2020_NCL;
                st->codecpar->color_range = AVCOL_RANGE_MPEG;
            }
            if ((how & TURNED) != 0) {
                int32_t matrix[9];
                av_display_rotation_set(matrix, 90);
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 0)
                AVPacketSideData *sd = av_packet_side_data_new(&st->codecpar->coded_side_data,
                                                               &st->codecpar->nb_coded_side_data,
                                                               AV_PKT_DATA_DISPLAYMATRIX, sizeof(matrix), 0);
                CHECK(sd != NULL);
                memcpy(sd->data, matrix, sizeof(matrix));
#else
                uint8_t *sd = av_stream_new_side_data(st, AV_PKT_DATA_DISPLAYMATRIX, sizeof(matrix));
                CHECK(sd != NULL);
                memcpy(sd, matrix, sizeof(matrix));
#endif
            }
        }
    }
    if ((how & DRESSED) != 0) {
        av_dict_set(&out->metadata, "title", "a title", 0);
        out->chapters = av_calloc(2, sizeof(*out->chapters));
        CHECK(out->chapters != NULL);
        for (int i = 0; i < 2; i++) {
            AVChapter *c = av_mallocz(sizeof(*c));
            CHECK(c != NULL);
            c->id = i + 1;
            c->time_base = (AVRational){1, 1000};
            c->start = i * 1000;
            c->end = (i + 1) * 1000;
            av_dict_set(&c->metadata, "title", i == 0 ? "one" : "two", 0);
            out->chapters[out->nb_chapters++] = c;
        }
    }
    AVDictionary *opts = NULL;
    if (strcmp(format, "mpegts") == 0) {
        av_dict_set(&opts, "mpegts_copyts", "1", 0);
    }
    if ((how & LIVE) != 0) { // Matroska that does not say how long it is
        av_dict_set(&opts, "live", "1", 0);
    }
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0);
    CHECK(avformat_write_header(out, &opts) >= 0);
    av_dict_free(&opts);
    if ((how & COVER) != 0) {
        CHECK(av_new_packet(pkt, sizeof(RED)) >= 0);
        memcpy(pkt->data, RED, sizeof(RED));
        pkt->stream_index = (int)out->nb_streams - 1;
        pkt->pts = pkt->dts = 0;
        pkt->flags = AV_PKT_FLAG_KEY;
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    while (av_read_frame(in, pkt) >= 0) {
        AVPacket *twice = (how & SECOND_AUDIO) != 0 && pkt->stream_index == 1 ? av_packet_clone(pkt) : NULL;
        for (AVPacket *p = pkt; p != NULL; p = p == pkt ? twice : NULL) {
            AVRational tb = in->streams[p->stream_index]->time_base;
            if (p == twice) {
                p->stream_index = streams;
            }
            AVRational to_tb = out->streams[p->stream_index]->time_base;
            av_packet_rescale_ts(p, tb, to_tb);
            p->pts += av_rescale_q(offset_us, us, to_tb);
            p->dts += av_rescale_q(offset_us, us, to_tb);
            p->pos = -1;
            CHECK(av_interleaved_write_frame(out, p) >= 0);
        }
        av_packet_free(&twice);
    }
    (void)audio;
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
}

static int64_t remuxer(const char *path, int which) {
    int64_t h = pion_ffmpeg_remux_open(path, (int64_t)strlen(path), "", 0, which, NULL, 0, 0);
    if (h <= 0) {
        EQ(h, 1);
    }
    return h;
}

static int32_t add(int64_t h, const char *path, int64_t start, int64_t end, int64_t *actual) {
    return pion_ffmpeg_remux_add(h, path, (int64_t)strlen(path), NULL, 0, start, end, 0, actual);
}

static int32_t run(int64_t h) {
    int64_t info[3], last = 0;
    int32_t rc = pion_ffmpeg_remux_start(h);
    if (rc == 0) {
        while ((rc = pion_ffmpeg_remux_step(h, 0, info)) == 1) {
            CHECK(info[0] >= last && info[0] <= info[1]);
            last = info[0];
        }
        if (rc == 0) {
            CHECK(info[0] == info[1] && info[2] > 0);
            EQ(pion_ffmpeg_remux_step(h, 0, info), 0);
        } else {
            EQ(pion_ffmpeg_remux_step(h, 0, info), PION_FFMPEG_E_STATE);
        }
    }
    return rc;
}

static int32_t copy(const char *from, const char *to, int64_t start, int64_t end, int64_t *actual) {
    if (strcmp(from, to) != 0 && strstr(to, "kept") == NULL) {
        unlink(to); // replacing a file makes some file systems write it out first
    }
    int64_t h = remuxer(to, PION_FFMPEG_COPY_ALL);
    int32_t rc = add(h, from, start, end, actual);
    rc = rc == 0 ? run(h) : rc;
    EQ(pion_ffmpeg_remux_close(h), 0);
    return rc;
}

// Nothing is left of a copy that did not end well: neither its file nor a temporary one.
static void no_trace(const char *name) {
    DIR *d = opendir(g_dir);
    CHECK(d != NULL);
    for (struct dirent *e = readdir(d); e != NULL; e = readdir(d)) {
        CHECK(strstr(e->d_name, ".part") == NULL && strcmp(e->d_name, name) != 0);
    }
    closedir(d);
}

static int by_pts(const void *a, const void *b) {
    int64_t x = ((const pkt_t *)a)->pts, y = ((const pkt_t *)b)->pts;
    return (x > y) - (x < y);
}

// Packets of one stream decode in order, and each is shown where the one before it ends.
static void check_times_at(const media_t *m, int stream, int64_t slack, int line) {
    int n = count(m, stream);
    pkt_t *all = calloc((size_t)n + 1u, sizeof(*all));
    CHECK(all != NULL);
    for (int i = 0; i < n; i++) {
        all[i] = m->p[nth(m, stream, i)];
        CHECK(all[i].pts >= all[i].dts && (i == 0 || all[i].dts > all[i - 1].dts));
    }
    qsort(all, (size_t)n, sizeof(*all), by_pts);
    // FFmpeg 8 takes a picture's duration from the decode times, which are pushed together at a join.
    int video = m->f->streams[stream]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    for (int i = 0; i < n && video; i++) {
        all[i].dur = 1000000 / FPS;
    }
    for (int i = 1; i < n; i++) {
        int64_t gap = all[i].pts - all[i - 1].pts - all[i].dur; // a first or last packet may be cut short
        if (llabs(gap) > slack && llabs(all[i].pts - all[i - 1].pts - all[i - 1].dur) > slack) {
            fprintf(stderr, "line %d: stream %d: %lld us at %lld\n", line, stream, (long long)gap, (long long)all[i].pts);
            exit(1);
        }
    }
    free(all);
}
#define check_times(m, stream, slack) check_times_at(m, stream, slack, __LINE__)

static void test_copy_whole(void) {
    char a[512], b[512], c[512], d[512];
    int64_t actual = -1;
    EQ(copy(at(a, "v.mp4"), at(b, "w.mkv"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(actual, 0);
    EQ(copy(b, at(c, "x.mp4"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    media_t *m = load(a), *back = load(c);
    for (int s = 0; s < 2; s++) {
        EQ(count(back, s), count(m, s));
        for (int i = 0; i < count(m, s); i++) {
            const pkt_t *x = &m->p[nth(m, s, i)], *y = &back->p[nth(back, s, i)];
            CHECK(x->sum == y->sum && x->size == y->size && x->key == y->key);
            CHECK(llabs((x->pts - m->p[nth(m, 0, 0)].pts) - (y->pts - back->p[nth(back, 0, 0)].pts)) <= 1001); // ms in mkv
        }
        check_times(back, s, 2000);
    }
    unload(back);

    // From memory, only the sound, and in the list's streams.
    int64_t len = 0;
    uint8_t *data = slurp(a, &len);
    int64_t h = remuxer(at(d, "s.m4a"), PION_FFMPEG_COPY_AUDIO);
    EQ(pion_ffmpeg_remux_add(h, NULL, 0, data, len, 0, PION_FFMPEG_UNKNOWN, 0, &actual), 0);
    memset(data, 0, (size_t)len); // it holds its own copy
    free(data);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_stream(h, 0), 1);
    EQ(pion_ffmpeg_remux_stream(h, 1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_close(h), 0);
    back = load(d);
    EQ(back->f->nb_streams, 1);
    EQ(back->n, count(m, 1));
    unload(back);
    // An input may be its own output: it is replaced once the copy is whole.
    EQ(copy(d, d, 500000, PION_FFMPEG_UNKNOWN, &actual), 0);
    CHECK(actual > 470000 && actual <= 500000);
    back = load(d);
    CHECK(near(back->n, count(m, 1) - 23, 2) && back->p[0].sum == m->p[nth(m, 1, count(m, 1) - back->n)].sum);
    unload(back);
    unload(m);
}

// Cuts `from` (FRAMES pictures from `first` on, a keyframe every 12) and compares with what is there.
static void cut(const char *from, const char *to, int start, int end) {
    char path[512];
    int64_t actual = -1, info[16];
    media_t *m = load(from);
    int64_t origin = m->f->start_time, first = INT64_MAX;
    for (int i = 0; i < count(m, 0); i++) {
        const pkt_t *p = &m->p[nth(m, 0, i)];
        first = p->pts < first ? p->pts : first;
    }
    first -= origin;
    int64_t from_us = first + start * 40000 + 15000, to_us = first + end * 40000;
    EQ(copy(from, at(path, to), from_us, to_us, &actual), 0);
    int key = -1; // the last keyframe shown by then
    int64_t key_at = 0;
    for (int i = 0; i < count(m, 0); i++) {
        const pkt_t *p = &m->p[nth(m, 0, i)];
        if (p->key && p->pts - origin <= from_us) {
            key = i;
            key_at = p->pts - origin;
        }
    }
    CHECK(key >= 0 && llabs(actual - key_at) <= 1);
    int64_t *keys = NULL;
    EQ(pion_ffmpeg_keyframes(from, (int64_t)strlen(from), NULL, 0, from_us, PION_FFMPEG_UNKNOWN, 1, &keys), 1);
    EQ(keys[0], actual);
    pion_ffmpeg_free(keys);

    media_t *o = load(path);
    int n = count(o, 0), k = key, shown = 0;
    CHECK(o->p[nth(o, 0, 0)].key);
    int64_t zero = o->p[nth(o, 0, 0)].pts;
    for (int i = 0; i < n; i++, k++) {
        const pkt_t *p = &m->p[nth(m, 0, k)];
        while (p->pts - origin < key_at) { // shown before the keyframe: left out
            p = &m->p[nth(m, 0, ++k)];
        }
        const pkt_t *q = &o->p[nth(o, 0, i)];
        CHECK(p->sum == q->sum && p->size == q->size);
        CHECK(llabs((p->pts - origin - key_at) - (q->pts - zero)) <= 1001);
        shown += p->pts - origin < to_us - 1000;
    }
    EQ(shown, end - (int)((key_at - first + 1000) / 40000)); // every picture before the end
    CHECK(n - shown <= 2); // and at most up to the next P-frame, which B-frames there need
    for (int i = 0; i < n; i++) { // sound: byte for byte a run of the input's, in step with the pictures
        int at_a = nth(o, 1, i);
        if (at_a < 0) {
            break;
        }
        static int base;
        const pkt_t *q = &o->p[at_a];
        for (int j = 0; i == 0; j++) {
            CHECK(nth(m, 1, j) >= 0);
            if (m->p[nth(m, 1, j)].sum == q->sum) {
                base = j;
                break;
            }
        }
        const pkt_t *p = &m->p[nth(m, 1, base + i)];
        CHECK(p->sum == q->sum && llabs((p->pts - origin - key_at) - (q->pts - zero)) <= 2002);
        CHECK(i > 0 || p->pts - origin <= key_at + 1000);
    }
    for (int s = 0; s < 2; s++) {
        check_times(o, s, 3000);
    }
    unload(o);
    unload(m);

    // Every picture decodes to what it was.
    int64_t r = reader(path, 1, 0);
    CHECK(r > 0);
    int grey = 0, i = (int)((key_at - first + 1000) / 40000);
    uint8_t red[4];
    for (; picture(r, info, &grey, red); i++) {
        CHECK(near(grey, 20 + i * 4, 8));
    }
    CHECK(i >= end);
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// The first second twice, each dts half a second after its pts. FFmpeg 9.0.2 and MP4Box 26.07:
// ffmpeg -f lavfi -i 'color=s=64x48:r=4:d=2,geq=lum=32+20*N:cb=128:cr=128' -c:v h264_videotoolbox -allow_sw 1
//   -g 1 -bf 0 -video_track_timescale 1000 grey.mp4
// seq 0 7 | awk 'BEGIN{print "#timescale=1000"}{print 250*$1,250*($1-2)}' > times.txt
// MP4Box -add grey.mp4:times=times.txt:negctts -new timed.mp4
// MP4Box -new -add timed.mp4:noedit:negctts plain.mp4
// MP4Box -edits 1=re0-1000/1000,0e1000/1000-1000/1000,0 -out twice.mp4 plain.mp4
static void test_early_keys(void) {
    static const char film[] =
        "AAAAGGZ0eXBpc29tAAAAAWlzb21pc280AAADN21vb3YAAABsbXZoZAAAAADnWF0/51hdPwAAA+gAAAfQAAEAAAEAAAAAAAAAAAAAAAABAAAAAAAA"
        "AAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAIAAAAVaW9kcwAAAAAQBwBP/////v8AAAKudHJh"
        "awAAAFx0a2hkAAAAAwAAAADnWF5XAAAAAQAAAAAAAAfQAAAAAAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAQAAA"
        "AABAAAAAMAAAAAAAMGVkdHMAAAAoZWxzdAAAAAAAAAACAAAD6AAAAAAAAQAAAAAD6AAAAAAAAQAAAAACGm1kaWEAAAAgbWRoZAAAAAAAAAAA51hd"
        "PwAAA+gAAAfQVcQAAAAAAC1oZGxyAAAAAAAAAAB2aWRlAAAAAAAAAAAAAAAAVmlkZW9IYW5kbGVyAAAAAcVtaW5mAAAAFHZtaGQAAAABAAAAAAAA"
        "AAAAAAAkZGluZgAAABxkcmVmAAAAAAAAAAEAAAAMdXJsIAAAAAEAAAGFc3RibAAAALFzdHNkAAAAAAAAAAEAAAChYXZjMQAAAAAAAAABAAAAAAAA"
        "AAAAAAAAAAAAAABAADAASAAAAEgAAAAAAAAAAR5MYXZjNjMuMS4xMDIgaDI2NF92aWRlb3Rvb2xib3gAABj//wAAACdhdmNDAWQAC//hAAwnZAAL"
        "rFcMN4EGGUABAAQo7jyw/fj4AAAAABBwYXNwAAAAAQAAAAEAAAAUYnRydAAAAH0AABIoAAAL8AAAABhzdHRzAAAAAAAAAAEAAAAIAAAA+gAAABhj"
        "dHRzAQAAAAAAAAEAAAAI///+DAAAACBjc2xnAAAAAAAAAAD///4MAAAAAAAAAAAAAAfQAAAAKHN0c2MAAAAAAAAAAgAAAAEAAAACAAAAAQAAAAQA"
        "AAACAAAAAQAAADRzdHN6AAAAAAAAAAAAAAAIAAAAfQAAAGEAAABgAAAAWgAAAFkAAABUAAAAWwAAAF0AAAAgc3RjbwAAAAAAAAAEAAADVwAABDUA"
        "AATvAAAFnAAAAwVtZGF0AAAANQYFLUdWStxcTEM/lO/FETzRQ6gBAAADAAEDAAADAAECAAHmAAsAAAMAAAMADhmcDAORPwGAAAAAQCW4IB/eCOVM"
        "/4LEsm1DbsxXjonrQARKNRiGSJhYL3S55q4jQCXuXJVNZ6QWP1e/Q6bfOmBcoWMJILMAZHCD3WwAAAAaBgUVR1ZK3FxMQz+U78URPNFDqAMAAAMA"
        "AYAAAAA/JbgQA//sg3opP8Fb/mHST7U6qrEzEgAeAbfJqtLdtVldZ6AXKzKC+mSlAm42h+2N8L0YAARQDtg84AWuAyI8AAAAGgYFFUdWStxcTEM/"
        "lO/FETzRQ6gDAAADAAGAAAAAPiW4IAX/8QJz3J/A3LP2qQFZ+kTLkAAoTSzCwYxFWiekrhBAjIWN/sz151+E5PthmXEAAOySSKX/gUGAYl1AAAAA"
        "GgYFFUdWStxcTEM/lO/FETzRQ6gDAAADAAGAAAAAOCW4EAH/8IQ1dX+BOH7inXKAzFgAr0FXC7omWCk9cocr+1+KaUcZA4vP5ofrx8AABpWnfgIu"
        "CpBQAAAAGgYFFUdWStxcTEM/lO/FETzRQ6gDAAADAAGAAAAANyW4IAJ/fIGwcm///7qoplGcTQATktMyU24O1Xz/7TsPETA+ByeCn7itPnxCeAAB"
        "6OeYBhwf1aAAAAAaBgUVR1ZK3FxMQz+U78URPNFDqAMAAAMAAYAAAAAyJbgQAL/25e/dtdWVro9EoAA3l6vnsyDlS6bhDMiHEu76uuoDIyVBzd9M"
        "AACGAAyRDpIAAAAaBgUVR1ZK3FxMQz+U78URPNFDqAMAAAMAAYAAAAA5JbggA3+UAbF2r5hZfuiK+Uf8SwAe97KuJHS/i3K+sUoCdg3R+Rj57PXL"
        "9ygHFeAABVs/IAETBADsAAAAGgYFFUdWStxcTEM/lO/FETzRQ6gDAAADAAGAAAAAOyW4EAD/n4Es+9/gTrBfu0y+Uf8SwAjz1BXEjpfxblfWDkg2"
        "N37S4QkSueNmAilawAAASrd8gARMEAOwAAAAOmZyZWVJc29NZWRpYSBGaWxlIFByb2R1Y2VkIHdpdGggR1BBQyAyNi4wNy1yZXZyZWxlYXNlAA==";
    uint8_t file[sizeof(film)];
    int len = av_base64_decode(file, film, sizeof(file));
    EQ(len, 1678);
    int64_t *keys = NULL;
    EQ(pion_ffmpeg_keyframes(NULL, 0, file, len, 0, 250001, 0, &keys), 2);
    EQ(keys[0], 0);
    EQ(keys[1], 250000);
    pion_ffmpeg_free(keys);
    EQ(pion_ffmpeg_keyframes(NULL, 0, file, len, 250000, 500000, 0, &keys), 1);
    EQ(keys[0], 250000);
    pion_ffmpeg_free(keys);
    EQ(pion_ffmpeg_keyframes(NULL, 0, file, len, 251000, PION_FFMPEG_UNKNOWN, 1, &keys), 1);
    EQ(keys[0], 250000);
    pion_ffmpeg_free(keys);
    EQ(pion_ffmpeg_keyframes(NULL, 0, file, len, 0, PION_FFMPEG_UNKNOWN, 0, &keys), 6);
    EQ(keys[5], 1250000); // the one at 1500 ms is hidden
    pion_ffmpeg_free(keys);
}

static void test_cut(void) {
    char ts[512], mkv[512], mp4[512], v[512];
    int64_t actual = 0;
    const char *const from[] = {at(ts, "m.ts"), at(mkv, "m.mkv"), at(mp4, "m.mp4"), at(v, "v.mp4")};
    static const char *const to[] = {"n.mp4", "n.mkv", "n.ts"};
    for (int i = 0; i < 4; i++) {
        for (int k = 0; k < 3; k++) {
            cut(from[i], to[k], 5 + 11 * k, 20 + 9 * k + i);
        }
    }
    media_t *m = load(v);
    static const int64_t ranges[][2] = {{0, PION_FFMPEG_UNKNOWN}, {480000, 1440000}, {490000, 500000}, {1000000, 1900000}};
    for (int k = 0; k < 4; k++) {
        int64_t lo = ranges[k][0], hi = ranges[k][1], *keys = NULL;
        int64_t n = pion_ffmpeg_keyframes(v, (int64_t)strlen(v), NULL, 0, lo, hi, 0, &keys), want = 0;
        for (int i = 0; i < count(m, 0); i++) {
            const pkt_t *p = &m->p[nth(m, 0, i)];
            if (p->key && p->pts >= lo && (hi == PION_FFMPEG_UNKNOWN || p->pts < hi)) {
                CHECK(want < n && keys[want] == p->pts);
                want++;
            }
        }
        EQ(n, want);
        CHECK((k == 2) == (n == 0) && (n > 0) == (keys != NULL));
        pion_ffmpeg_free(keys);
    }
    unload(m);
    static const int64_t odd[] = {500000, 499999, 0, -100};
    for (int k = 0; k < 4; k++) {
        int64_t *keys = NULL;
        EQ(pion_ffmpeg_keyframes(v, (int64_t)strlen(v), NULL, 0, 500000, odd[k], 0, &keys), PION_FFMPEG_E_BAD_ARG);
        CHECK(keys == NULL);
    }
    EQ(copy(v, at(ts, "none.mp4"), 9000000, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_EMPTY);
    no_trace("none.mp4");
}

// The 33-bit clock of MPEG-TS starts again in the middle of the file.
static void test_wrap(void) {
    char v[512], ts[512], out[512];
    int64_t actual = 0;
    dress(at(v, "m.mp4"), at(ts, "wrap.ts"), "mpegts", OFFSET, 95443717689 - 1000000);
    media_t *m = load(ts);
    CHECK(m->f->start_time < 0); // how FFmpeg shows a clock about to start again
    unload(m);
    EQ(copy(ts, at(out, "wrap.mp4"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    media_t *o = load(out);
    EQ(count(o, 0), FRAMES);
    check_times(o, 0, 1000);
    check_times(o, 1, 1000);
    CHECK(o->f->duration > 1950000 && o->f->duration < 2150000);
    unload(o);
    cut(ts, "wrap.mp4", 30, 45);
    cut(ts, "wrap.mp4", 5, 40);
}

static void test_join(void) {
    char v[512], out[512], other[512];
    int64_t actual = 0;
    static const char *const kinds[] = {"j.mp4", "j.mkv", "j.ts"};
    at(v, "v.mp4");
    media_t *m = load(v);
    for (int k = 0; k < 3; k++) {
        int64_t h = remuxer(at(out, kinds[k]), PION_FFMPEG_COPY_ALL);
        EQ(add(h, v, 500000, 960000, &actual), 0);
        EQ(actual, 480000);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(actual, 0);
        EQ(add(h, v, 1440000, 1800000, &actual), 0);
        EQ(actual, 1440000);
        EQ(run(h), 0);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        int n = count(o, 0);
        CHECK(n >= 12 + FRAMES + 9 && n <= 12 + FRAMES + 9 + 4);
        check_times(o, 0, 3000);
        check_times(o, 1, 3000); // the sound has neither gap nor overlap where two clips meet
        // The second clip is all there, and its sound in step with its pictures.
        int second = 0;
        while (o->p[nth(o, 0, second)].sum != m->p[nth(m, 0, 0)].sum) {
            CHECK(++second < n);
        }
        int64_t shift = o->p[nth(o, 0, second)].pts - m->p[nth(m, 0, 0)].pts;
        for (int i = 0; i < FRAMES; i++) {
            const pkt_t *p = &m->p[nth(m, 0, i)], *q = &o->p[nth(o, 0, second + i)];
            CHECK(p->sum == q->sum && llabs(q->pts - p->pts - shift) <= 1001);
        }
        int probe = nth(m, 1, 20), found = 0;
        for (int i = 0; i < count(o, 1); i++) {
            const pkt_t *q = &o->p[nth(o, 1, i)];
            found |= q->sum == m->p[probe].sum && llabs(q->pts - m->p[probe].pts - shift) <= 12000;
        }
        CHECK(found);
        unload(o);
        int64_t r = reader(out, 1, 1), info[9]; // and everything decodes
        CHECK(r > 0);
        uint8_t *data = NULL;
        int64_t got = 0;
        while ((got = pion_ffmpeg_reader_next(r, &data, info)) > 0) {
            pion_ffmpeg_free(data);
        }
        EQ(got, 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    unload(m);

    // What does not fit is refused before anything is written.
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W * 2, H, FPS, 1, 0, 1, 0, 0, 1, 0, 0, 0, 0, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    static uint8_t rgba[W * 2 * H * 4], pcm[PER * 4];
    static const struct {
        int width, audio, rate;
        const char *names;
        int64_t len;
        int32_t want;
    } odd[] = {
        {W * 2, 1, RATE, NAMES("\0\0mpeg4\0\0g=12\nbf=2\n\0" AAC), PION_FFMPEG_E_JOIN_VIDEO},
        {W, 0, RATE, NAMES("\0\0mpeg4\0\0g=12\nbf=2\n"), PION_FFMPEG_E_JOIN_STREAM},
        {W, 1, 44100, NAMES("\0\0mpeg4\0\0g=12\nbf=2\n\0" AAC), PION_FFMPEG_E_JOIN_AUDIO},
        {W, 1, RATE, NAMES("\0\0mpeg2video\0\0g=12\nbf=2\n\0" AAC), PION_FFMPEG_E_JOIN_CODEC},
        {W, 1, RATE, NAMES("\0\0mpeg4\0\0g=12\nbf=2\n\0" AAC), PION_FFMPEG_E_JOIN_HEADER}, // 30 a second, see below
    };
    at(other, "odd.mp4");
    for (int i = 0; i < 5; i++) {
        cfg[PION_FFMPEG_WCFG_WIDTH] = odd[i].width;
        cfg[PION_FFMPEG_WCFG_TRACKS] = odd[i].audio;
        cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_RATE] = odd[i].rate;
        cfg[PION_FFMPEG_WCFG_FPS_NUM] = i == 4 ? 30 : FPS;
        int64_t w = writer(other, odd[i].names, odd[i].len, cfg);
        CHECK(w > 0);
        for (int f = 0; f < 5; f++) {
            EQ(pion_ffmpeg_writer_video(w, rgba, (int64_t)odd[i].width * H * 4, -1), 1);
            if (odd[i].audio) {
                EQ(pion_ffmpeg_writer_audio(w, 0, pcm, sizeof(pcm)), 0);
            }
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        int64_t h = remuxer(at(out, "never.mp4"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(add(h, other, 0, PION_FFMPEG_UNKNOWN, &actual), odd[i].want);
        EQ(pion_ffmpeg_remux_start(h), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_remux_close(h), 0);
        no_trace("never.mp4");
    }
    static const int looks[] = {TURNED, TAGGED};
    for (int i = 0; i < 2; i++) {
        dress(v, other, "mp4", looks[i], 0);
        int64_t h = remuxer(out, PION_FFMPEG_COPY_ALL);
        EQ(add(h, i == 0 ? v : other, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        int64_t g = 0;
        if (i == 1) { // tags on one side only are no contradiction
            g = add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual);
            CHECK(g == 0 || g == PION_FFMPEG_E_JOIN_COLOR);
        } else {
            EQ(add(h, other, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_JOIN_TURN);
        }
        EQ(pion_ffmpeg_remux_close(h), 0);
    }
    unlink(other);
}

static const char *tag(const AVDictionary *d, const char *key) {
    const AVDictionaryEntry *e = av_dict_get(d, key, NULL, 0);
    return e == NULL ? "" : e->value;
}

static void test_carried(void) {
    char v[512], full[512], out[512];
    int64_t actual = 0, info[16];
    char codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    dress(at(v, "v.mp4"), at(full, "full.mp4"), "mp4", DRESSED | SECOND_AUDIO | COVER | TURNED | TAGGED, 0);
    for (int k = 0; k < 2; k++) {
        EQ(copy(full, at(out, k == 0 ? "carried.mp4" : "carried.mkv"), 500000, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(actual, 480000);
        int64_t r = reader(out, 0, 0);
        EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
        // FFmpeg 5.1 writes no rotation into Matroska.
        EQ(info[7], k == 1 && LIBAVFORMAT_VERSION_MAJOR < 60 ? 0 : 90);
        EQ(pion_ffmpeg_reader_close(r), 0);
        media_t *o = load(out);
        const AVCodecParameters *p = o->f->streams[0]->codecpar;
        CHECK(p->color_primaries == AVCOL_PRI_BT2020 && p->color_trc == AVCOL_TRC_ARIB_STD_B67);
        CHECK(p->color_space == AVCOL_SPC_BT2020_NCL);
        CHECK(strcmp(tag(o->f->metadata, "title"), "a title") == 0);
        CHECK(strcmp(tag(o->f->streams[1]->metadata, "language"), "fra") == 0);
        CHECK(strcmp(tag(o->f->streams[2]->metadata, "language"), "deu") == 0);
        EQ(o->f->nb_chapters, 2); // the first one cut short, the second moved
        const AVChapter *c = o->f->chapters[1];
        CHECK(strcmp(tag(c->metadata, "title"), "two") == 0);
        CHECK(llabs(av_rescale_q(c->start, c->time_base, (AVRational){1, 1000000}) - 520000) <= 25000);
        int covers = 0;
        for (unsigned i = 0; i < o->f->nb_streams; i++) {
            covers += (o->f->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
        }
        EQ(covers, 1);
        unload(o);
    }
    // One of two sounds; and a container that does not take what must be there.
    static const int64_t only[] = {0, 2};
    int64_t h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "mp4", 3, PION_FFMPEG_COPY_ONLY, only, 2, 0);
    EQ(add(h, full, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_stream(h, 1), 2);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *o = load(out);
    EQ(o->f->nb_streams, 3); // the last one is what MP4 keeps chapters in
    EQ(o->f->streams[2]->codecpar->codec_type, AVMEDIA_TYPE_DATA);
    CHECK(strcmp(tag(o->f->streams[1]->metadata, "language"), "deu") == 0);
    unload(o);
    EQ(copy(at(v, "a.mkv"), at(out, "never.webm"), 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_CONTAINER);
    no_trace("never.webm");
    // PCM from a container that names no speakers: newer versions take it in MP4, older ones do not.
    h = remuxer(at(out, "pcm.mp4"), PION_FFMPEG_COPY_AUDIO);
    int32_t rc = add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual);
    if (rc != PION_FFMPEG_E_CONTAINER) {
        EQ(rc, 0);
        EQ(run(h), 0);
    }
    EQ(pion_ffmpeg_remux_close(h), 0);
    if (rc != 0) {
        no_trace("pcm.mp4");
    }
}

typedef struct cancel {
    int64_t handle;
    int32_t rc;
} cancel_t;

static void *cancel_step(void *arg) {
    cancel_t *x = arg;
    int64_t info[3];
    x->rc = pion_ffmpeg_remux_step(x->handle, 60000, info); // much longer than it takes
    return NULL;
}

static void put_old(const char *path) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fputs("old", f) >= 0 && fclose(f) == 0);
}

static void test_cancel(void) {
    char v[512], out[512];
    int64_t actual = 0, info[3], len = 0;
    at(v, "v.mp4");
    at(out, "kept.mp4");
    put_old(out);
    uint8_t *data = NULL;
    // Closed in the middle, by this thread and by another one; an existing file stays as it was.
    for (int round = 0; round < 12; round++) {
        if (!has_try(round)) {
            continue;
        }
        int64_t h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ALL, NULL, 0,
                                           round % 2 != 0 ? PION_FFMPEG_INDEX_FIRST : 0);
        CHECK(h > 0);
        for (int i = 0; i < 12; i++) {
            EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        }
        EQ(pion_ffmpeg_remux_start(h), 0);
        if (round == 0) {
            for (int i = 0; i < 150; i++) {
                EQ(pion_ffmpeg_remux_step(h, 0, info), 1);
            }
            CHECK(info[0] > 0 && info[0] < info[1]);
            EQ(pion_ffmpeg_remux_close(h), 0);
        } else {
            cancel_t x = {h, 0};
            pthread_t t;
            CHECK(pthread_create(&t, NULL, cancel_step, &x) == 0);
            sleep_us(100 * round);
            EQ(pion_ffmpeg_remux_close(h), 0);
            pthread_join(t, NULL);
            if (x.rc == 0) { // it was complete before the `close`
                data = slurp(out, &len);
                CHECK(len > 1000);
                free(data);
                put_old(out);
                continue;
            }
            EQ(x.rc, PION_FFMPEG_E_BAD_HANDLE);
        }
        no_trace("none");
        data = slurp(out, &len);
        CHECK(len == 3 && memcmp(data, "old", 3) == 0);
        free(data);
    }

#if !defined(_WIN32)
    // A full disk, as near as a test gets to one; also while the index is moved to the front.
    media_t *m = load(v);
    int64_t whole = avio_size(m->f->pb);
    unload(m);
    for (int k = 0; k < 2; k++) {
        struct rlimit old, small;
        CHECK(getrlimit(RLIMIT_FSIZE, &old) == 0);
        small = old;
        small.rlim_cur = k == 0 ? 20000 : (rlim_t)whole - 1000;
        signal(SIGXFSZ, SIG_IGN);
        int64_t h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ALL, NULL, 0, k);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        CHECK(setrlimit(RLIMIT_FSIZE, &small) == 0);
        int32_t rc = run(h);
        CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
        EQ(rc, AVERROR(EFBIG));
        EQ(pion_ffmpeg_remux_close(h), 0);
        no_trace("none");
        data = slurp(out, &len);
        EQ(len, 3);
        free(data);
    }

    // A link at the path gives way to the file; what it points to stays. One to a directory is refused.
    char link[512];
    at(link, "link.mp4");
    CHECK(symlink(out, link) == 0);
    int64_t l = remuxer(link, PION_FFMPEG_COPY_ALL);
    EQ(add(l, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(l), 0);
    EQ(pion_ffmpeg_remux_close(l), 0);
    struct stat st;
    CHECK(lstat(link, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 1000);
    data = slurp(out, &len);
    EQ(len, 3);
    free(data);
    CHECK(unlink(link) == 0 && symlink(g_dir, link) == 0);
    EQ(pion_ffmpeg_remux_open(link, (int64_t)strlen(link), "", 0, 0, NULL, 0, 0), PION_FFMPEG_E_BAD_ARG);
    CHECK(unlink(link) == 0);
#endif

    // Refusals.
    int64_t h = remuxer(out, PION_FFMPEG_COPY_ALL);
    EQ(pion_ffmpeg_remux_start(h), PION_FFMPEG_E_BAD_ARG); // nothing to copy
    EQ(pion_ffmpeg_remux_step(h, 0, info), PION_FFMPEG_E_STATE);
    EQ(add(h, v, 500000, 500000, &actual), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_seek(h, 0), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_writer_finish(h), PION_FFMPEG_E_BAD_HANDLE);
    EQ(add(h, "/nonexistent/x.mp4", 0, PION_FFMPEG_UNKNOWN, &actual), -2);
    EQ(pion_ffmpeg_remux_close(h), 0);
    EQ(pion_ffmpeg_remux_close(h), PION_FFMPEG_E_BAD_HANDLE);
    EQ(copy(v, "/nonexistent/x.mp4", 0, PION_FFMPEG_UNKNOWN, &actual), -2);
    EQ(pion_ffmpeg_remux_open(g_dir, (int64_t)strlen(g_dir), "mp4", 3, 0, NULL, 0, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_open("x.m3u8", 6, "", 0, 0, NULL, 0, 0), PION_FFMPEG_E_BAD_ARG); // many files
    CHECK(pion_ffmpeg_remux_open("x.unknown", 9, "", 0, 0, NULL, 0, 0) < 0);
    // A playlist in memory reaches no file, here neither.
    char list[1200];
    snprintf(list, sizeof(list), "ffconcat version 1.0\nfile '%s'\n", v);
    h = remuxer(out, PION_FFMPEG_COPY_ALL);
    CHECK(pion_ffmpeg_remux_add(h, NULL, 0, (const uint8_t *)list, (int64_t)strlen(list), 0, PION_FFMPEG_UNKNOWN,
                                0, &actual) < 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
}

// Sound alone starts at the packet heard at the start, and lossless formats prove every sample of it.
static void test_copy_sound(void) {
    static const char *const from[] = {"p.wav", "p.mka"};
    char path[512], out[512];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    static int16_t pcm[PER * 2];
    for (int k = 0; k < 2; k++) {
        int64_t w = k == 0 ? writer(at(path, from[k]), NAMES("\0\0\0\0\0pcm_s16le\0"), cfg)
                           : writer(at(path, from[k]), NAMES("\0\0\0\0\0flac\0"), cfg);
        CHECK(w > 0);
        for (int i = 0; i < 100; i++) {
            sound(pcm, i * PER, PER);
            EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        int64_t a = 0, b = 0, info[9];
        int64_t h = remuxer(at(out, k == 0 ? "q.wav" : "q.mka"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, path, 300000, 1500000, &a), 0); // from less than a second in
        EQ(add(h, path, 2500000, 3000000, &b), 0);
        CHECK(a >= 0 && a <= 300000 && b > 2300000 && b <= 2500000);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        int64_t r = reader(out, 0, 1), next = (a * RATE + 500000) / 1000000, second = (b * RATE + 500000) / 1000000;
        CHECK(r > 0);
        uint8_t *data = NULL;
        while (pion_ffmpeg_reader_next(r, &data, info) > 0) {
            const int16_t *p = (const int16_t *)(const void *)data;
            for (int i = 0; i < info[7]; i++, next++) {
                if (next >= 1500000 * (int64_t)RATE / 1000000 && next < second && p[2 * i] == sample((int)second, 0) &&
                    p[2 * i + 1] == sample((int)second, 1)) {
                    next = second;
                }
                EQ(p[2 * i], sample((int)next, 0));
            }
            pion_ffmpeg_free(data);
        }
        CHECK(next >= 3 * RATE && next < 3 * RATE + 5000);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    int64_t actual = 0;
    at(path, "p.mka");
    EQ(copy(path, at(out, "q.flac"), 300000, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_CONTAINER);
    no_trace("q.flac");
    EQ(copy(path, out, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
}

// Damaged input fails or is copied as it is; never a crash, an endless loop or a file left behind.
static void test_copy_damaged(void) {
    static const char *const from[] = {"v.mp4", "m.ts", "m.mkv"};
    char path[512], out[512];
    uint32_t seed = 11;
    at(out, "damaged.mkv");
    for (int k = 0; k < 3; k++) {
        int64_t len = 0, actual = 0;
        uint8_t *data = slurp(at(path, from[k]), &len);
        uint8_t *bad = malloc((size_t)len);
        CHECK(bad != NULL);
        for (int round = 0; round < 16; round++) {
            memcpy(bad, data, (size_t)len);
            int64_t n = round % 4 == 0 ? len * (round + 1) / 17 : len;
            for (int i = 0; i < round * 4; i++) {
                seed = seed * 1103515245u + 12345u;
                bad[(seed >> 8) % (uint32_t)n] = (uint8_t)(seed >> 3);
            }
            int64_t h = remuxer(out, PION_FFMPEG_COPY_ALL);
            int32_t rc = pion_ffmpeg_remux_add(h, NULL, 0, bad, n, round % 3 * 400000, PION_FFMPEG_UNKNOWN, 0, &actual);
            rc = rc == 0 ? run(h) : rc;
            EQ(pion_ffmpeg_remux_close(h), 0);
            CHECK((access(out, F_OK) == 0) == (rc == 0));
            unlink(out);
            no_trace("damaged.mkv");
        }
        free(bad);
        free(data);
    }
}

static int64_t add_hidden(const char *path, int which, int flags, const char *from, int64_t start, int64_t end,
                          int64_t *actual) {
    int64_t h = pion_ffmpeg_remux_open(path, (int64_t)strlen(path), "", 0, which, NULL, 0, flags);
    CHECK(h > 0);
    EQ(pion_ffmpeg_remux_add(h, from, (int64_t)strlen(from), NULL, 0, start, end, PION_FFMPEG_CLIP_HIDE, actual), 0);
    return h;
}

static int64_t offset_of(const uint8_t *data, int64_t len, const char *box) {
    for (int64_t i = 0; i + 4 <= len; i++) {
        if (memcmp(data + i, box, 4) == 0) {
            return i;
        }
    }
    return -1;
}

// A beginning between two keyframes, hidden by an edit list; and the index in front.
static void test_hidden(void) {
    char v[512], out[512];
    int64_t actual = 0, info[16], len = 0;
    at(v, "v.mp4");
    media_t *m = load(v);
    static const int64_t asked[] = {700000, 680000, 480000, 960001, 20000};
    for (int k = 0; k < 5; k++) {
        int first = (int)(asked[k] / 40000), key = first / 12 * 12;
        int64_t h = add_hidden(at(out, "hidden.mp4"), PION_FFMPEG_COPY_ALL, PION_FFMPEG_INDEX_FIRST, v, asked[k], 1500000,
                               &actual);
        EQ(actual, first * 40000); // the picture that is on then
        if (k == 1) { // and another clip behind it
            EQ(add(h, v, 0, 400000, &actual), 0);
        }
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        int64_t r = reader(out, 1, 0);
        CHECK(r > 0);
        int grey = 0, n = 0;
        uint8_t red[4];
        for (; picture(r, info, &grey, red); n++) {
            if (n == 0) {
                CHECK(llabs(info[1]) <= 1000);
            }
            if (first + n < 37) {
                CHECK(near(grey, 20 + (first + n) * 4, 8));
            }
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        int own = 38 - first; // 1500 ms is in the middle of picture 37
        CHECK(n >= own + (k == 1 ? 10 : 0) && n <= own + 2 + (k == 1 ? 12 : 0));
        media_t *o = load(out);
        if (k != 1) {
            CHECK(o->f->duration >= own * 40000 - 21000 && o->f->duration <= (own + 2) * 40000 + 22000);
        }
        int from_key = 0; // the keyframe is in the file, before the beginning
        while (m->p[nth(m, 0, from_key)].pts < key * 40000 || !m->p[nth(m, 0, from_key)].key) {
            from_key++;
        }
        const pkt_t *p = &m->p[nth(m, 0, from_key)], *q = &o->p[nth(o, 0, 0)];
        CHECK(q->key && q->sum == p->sum);
        // The sound moved as far as the picture; at most one whole packet of it lies before the beginning.
        q = &o->p[nth(o, 1, 1)];
        int at_a = 0;
        while (m->p[nth(m, 1, at_a)].sum != q->sum) {
            CHECK(nth(m, 1, ++at_a) >= 0);
        }
        p = &m->p[nth(m, 1, at_a)];
        CHECK(llabs(p->pts - q->pts - first * 40000) <= 1000);
        CHECK(first == 0 || (q->pts > -22000 && q->pts <= 1000));
        unload(o);
        uint8_t *data = slurp(out, &len);
        CHECK(offset_of(data, len, "moov") > 0 && offset_of(data, len, "moov") < offset_of(data, len, "mdat"));
        free(data);
    }
    // Sound alone starts at the very sample.
    int64_t h = add_hidden(at(out, "hidden.m4a"), PION_FFMPEG_COPY_AUDIO, 0, v, 777777, PION_FFMPEG_UNKNOWN, &actual);
    EQ(actual, 777777);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *o = load(out);
    CHECK(o->f->duration > 1222223 - 2000 && o->f->duration < 1222223 + 45000);
    unload(o);
    unload(m);

    h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, 0, NULL, 0, 2);
    EQ(h, PION_FFMPEG_E_BAD_ARG);
    // Where it cannot be done it is refused, never done differently.
    static const char *const others[] = {"never.mkv", "never.ts", "never.mov"};
    for (int k = 0; k < 3; k++) {
        h = remuxer(at(out, others[k]), PION_FFMPEG_COPY_ALL);
        if (k == 2) {
            EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        }
        EQ(pion_ffmpeg_remux_add(h, v, (int64_t)strlen(v), NULL, 0, 700000, PION_FFMPEG_UNKNOWN, PION_FFMPEG_CLIP_HIDE,
                                 &actual),
           k == 2 ? PION_FFMPEG_E_HIDE_LATER : PION_FFMPEG_E_MP4_ONLY);
        EQ(pion_ffmpeg_remux_close(h), 0);
        no_trace(others[k]);
        h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, 0, NULL, 0, PION_FFMPEG_INDEX_FIRST);
        CHECK(k == 2 ? h > 0 : h == PION_FFMPEG_E_MP4_ONLY);
        if (h > 0) {
            EQ(pion_ffmpeg_remux_add(h, v, (int64_t)strlen(v), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 2, &actual),
               PION_FFMPEG_E_BAD_ARG);
            EQ(pion_ffmpeg_remux_close(h), 0);
        }
    }
}

// Muxers change the parameters of the streams they write (AAC's ADTS headers become codec headers in MP4):
// the next clip is compared with what the first one had.
static void test_join_ts(void) {
    char v[512], ts[512], out[512];
    int64_t actual = 0;
    EQ(copy(at(v, "v.mp4"), at(ts, "adts.ts"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    int64_t h = remuxer(at(out, "adts.mp4"), PION_FFMPEG_COPY_ALL);
    for (int i = 0; i < 3; i++) {
        EQ(add(h, ts, i == 1 ? 600000 : 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    }
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *o = load(out);
    EQ(count(o, 0), FRAMES * 3 - 12);
    check_times(o, 0, 1000);
    check_times(o, 1, 1000);
    CHECK(o->f->streams[1]->codecpar->extradata_size >= 2);
    unload(o);
}

// A file of the pictures (and the sound) of `v`, changed as asked, and one stream more.
enum { MADE_SOUND = 1, MADE_CUE = 2, MADE_ENDLESS_CUE = 4, MADE_H264 = 8, MADE_FLOOD = 16, MADE_LONG_CUES = 32, MADE_SHORT_PICTURE = 64,
       MADE_GAP = 128,        // nothing but subtitles from 5.04 s to 12 s
       MADE_OVERHANG = 256,   // but the last B-frames before that need a picture shown after it
       MADE_GAP_CUE = 512,    // from 5.52 s to 9.52 s
       MADE_LATE_CUE = 1024,  // from 9 s to 9.8 s
       MADE_NO_PICTURE = 2048, // a video stream without a packet, and much sound
       MADE_LIVE = 4096,      // does not say how long it is
       MADE_TWIN = 8192,      // the same video once more
       MADE_CUES = MADE_CUE | MADE_ENDLESS_CUE | MADE_LONG_CUES | MADE_GAP_CUE | MADE_LATE_CUE };

static void craft(const char *v, const char *to, int how) {
    static const uint8_t avcc[] = {1, 66, 0, 30, 0xFF, 0xE0, 0}; // four bytes of length before every NAL unit
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc(), *more = av_packet_alloc();
    const AVRational us = {1, 1000000};
    CHECK(pkt != NULL && more != NULL);
    EQ(avformat_open_input(&in, v, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, "matroska", to) >= 0);
    int sound = (how & MADE_SOUND) != 0;
    int extra = (how & (MADE_CUES | MADE_H264 | MADE_FLOOD | MADE_TWIN)) != 0;
    for (int i = 0; i < 1 + sound + extra; i++) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL);
        AVCodecParameters *par = st->codecpar;
        if (i <= sound || (how & MADE_TWIN) != 0) {
            CHECK(avcodec_parameters_copy(par, in->streams[i <= sound ? i : 0]->codecpar) >= 0);
            par->codec_tag = 0;
        } else if ((how & MADE_H264) != 0) {
            par->codec_type = AVMEDIA_TYPE_VIDEO;
            par->codec_id = AV_CODEC_ID_H264;
            par->width = par->height = 64;
            par->extradata = av_mallocz(sizeof(avcc) + AV_INPUT_BUFFER_PADDING_SIZE);
            CHECK(par->extradata != NULL);
            memcpy(par->extradata, avcc, sizeof(avcc));
            par->extradata_size = sizeof(avcc);
        } else if ((how & MADE_FLOOD) != 0) {
            par->codec_type = AVMEDIA_TYPE_AUDIO;
            par->codec_id = AV_CODEC_ID_PCM_S16LE;
            par->sample_rate = 48000;
            par->bits_per_coded_sample = 16;
            par->block_align = 4;
            av_channel_layout_default(&par->ch_layout, 2);
        } else {
            par->codec_type = AVMEDIA_TYPE_SUBTITLE;
            par->codec_id = AV_CODEC_ID_SUBRIP;
        }
    }
    AVDictionary *opts = NULL;
    CHECK((how & MADE_LIVE) == 0 || av_dict_set(&opts, "live", "1", 0) >= 0);
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &opts) >= 0);
    av_dict_free(&opts);
    const AVRational tb = {1, 1000};
    int moved = 0;
    for (int n = 0; av_read_frame(in, pkt) >= 0;) {
        int video = pkt->stream_index == 0;
        if (!video && !sound) {
            av_packet_unref(pkt);
            continue;
        }
        av_packet_rescale_ts(pkt, in->streams[pkt->stream_index]->time_base, tb);
        int index = 1 + sound;
        int times = !video || !extra || (how & MADE_TWIN) != 0 ? 0 : (how & MADE_H264) != 0 ? 1 : n != 12 ? 0 : (how & MADE_FLOOD) != 0 ? 5 : 1;
        if (video && (how & MADE_LONG_CUES) != 0) {
            times = n == 25 || n == 75;
        } else if (video && (how & (MADE_GAP_CUE | MADE_LATE_CUE)) != 0) {
            times = n == ((how & MADE_GAP_CUE) != 0 ? 138 : 225);
        }
        for (int k = 0; k < times; k++) {
            int size = (how & MADE_FLOOD) != 0 ? 16 << 20 : 32;
            CHECK(av_new_packet(more, size) >= 0);
            memset(more->data, 0, (size_t)size);
            memcpy(more->data, "hello", 5);
            if ((how & MADE_CUES) != 0) {
                av_shrink_packet(more, 5);
            }
            more->pts = more->dts = av_rescale_q(n * 40000, us, tb);
            more->duration = 40;
            more->flags = AV_PKT_FLAG_KEY;
            if ((how & MADE_CUE) != 0) {
                more->duration = 5500;
            } else if ((how & MADE_LONG_CUES) != 0) { // from 1 s to 25 s and from 3 s to 4 s
                more->duration = n == 25 ? 24000 : 1000;
            } else if ((how & (MADE_GAP_CUE | MADE_LATE_CUE)) != 0) {
                more->duration = (how & MADE_GAP_CUE) != 0 ? 4000 : 800;
            } else if ((how & MADE_ENDLESS_CUE) != 0) {
                more->duration = INT64_C(1) << 57;
            } else if ((how & MADE_FLOOD) != 0) {
                more->pts = more->dts = 1100 + k; // 80 MiB past 1.1 s, among the pictures at 0.5 s
            } else { // the first is an IDR picture; every 12th can be begun at, but is none
                static const uint8_t first[] = {0, 0, 0, 4, 0x65, 0x88, 0x80, 0x80}, later[] = {0, 0, 0, 4, 0x41, 0x88, 0x80, 0x80};
                static const uint8_t open[] = {0, 0, 0, 5, 6, 6, 1, 0x84, 0x80, 0, 0, 0, 4, 0x41, 0x88, 0x80, 0x80};
                const uint8_t *nal = n == 0 ? first : n % 12 == 0 ? open : later;
                size = n > 0 && n % 12 == 0 ? (int)sizeof(open) : (int)sizeof(later);
                memcpy(more->data, nal, (size_t)size);
                av_shrink_packet(more, size);
                more->flags = n % 12 == 0 ? AV_PKT_FLAG_KEY : 0;
            }
            more->stream_index = index;
            CHECK(av_write_frame(out, more) >= 0);
            av_packet_unref(more);
        }
        n += video;
        pkt->pos = -1;
        if (video && (how & MADE_TWIN) != 0) {
            CHECK(av_packet_ref(more, pkt) >= 0);
            more->stream_index = index;
            CHECK(av_write_frame(out, more) >= 0);
            av_packet_unref(more);
        }
        int keep = !video || (how & (MADE_SHORT_PICTURE | MADE_NO_PICTURE)) == 0 || (n <= 60 && (how & MADE_NO_PICTURE) == 0); // the sound goes on
        if ((how & MADE_GAP) != 0 && pkt->pts >= 5040 && pkt->pts < 12000) {
            keep = 0;
            if (video && (how & MADE_OVERHANG) != 0 && !moved) {
                pkt->pts = 11900;
                moved = keep = 1;
            }
        }
        if (!video && (how & MADE_NO_PICTURE) != 0) {
            CHECK(av_grow_packet(pkt, 16384) >= 0);
        }
        if (keep) {
            CHECK(av_write_frame(out, pkt) >= 0);
        }
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    av_packet_free(&more);
}

// Subtitles last as long as the clip they are in, and never move the next one.
static void test_subtitles(void) {
    char v[512], subs[512], out[512];
    int64_t actual = 0;
    craft(at(v, "v.mp4"), at(subs, "subs.mkv"), MADE_SOUND | MADE_CUE); // from 0.48 s to 5.98 s
    static const int64_t ends[] = {1000000, PION_FFMPEG_UNKNOWN};
    for (int k = 0; k < 2; k++) {
        int64_t h = remuxer(at(out, "sub2.mkv"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, subs, 0, ends[k], &actual), 0);
        EQ(add(h, subs, 0, ends[k], &actual), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        EQ(o->f->nb_streams, 3);
        check_times(o, 0, 3000);
        check_times(o, 1, 3000);
        EQ(count(o, 2), 2);
        int64_t length = k == 0 ? 1000000 : FRAMES * 40000; // of the first clip
        const pkt_t *a = &o->p[nth(o, 2, 0)], *b = &o->p[nth(o, 2, 1)];
        CHECK(llabs(a->pts + a->dur - length) <= 130000); // up to the next P-frame, see the README
        CHECK(near((int)(b->pts - a->pts), (int)length, 130000));
        CHECK(k == 0 ? llabs(b->pts + b->dur - 2 * length) <= 250000 : near((int)b->dur, 5500000, 2000));
        unload(o);
    }
    // MPEG-TS has no place for them: left out, and refused when asked for.
    EQ(copy(subs, at(out, "sub.ts"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    media_t *o = load(out);
    EQ(o->f->nb_streams, 2);
    unload(o);
    static const int64_t only[] = {0, 2};
    at(out, "never.ts");
    int64_t h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ONLY, only, 2, 0);
    EQ(add(h, subs, 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_CONTAINER);
    EQ(pion_ffmpeg_remux_close(h), 0);
    no_trace("never.ts");

    // One whose length is no number a clip can have.
    craft(v, subs, MADE_SOUND | MADE_ENDLESS_CUE);
    int64_t len = 0;
    uint8_t *data = slurp(subs, &len);
    int64_t at_dur = offset_of(data, len, "\x9b\x88\x02");
    CHECK(at_dur > 0);
    for (int k = 0; k < 2; k++) {
        data[at_dur + 2] = k == 0 ? 0x80 : 0x02;
        for (int from = 0; from < 2; from++) {
            h = remuxer(at(out, "damaged.mkv"), PION_FFMPEG_COPY_ALL);
            int32_t rc = pion_ffmpeg_remux_add(h, NULL, 0, data, len, from * 700000, 1500000, 0, &actual);
            rc = rc == 0 ? run(h) : rc;
            CHECK(rc == 0 || rc == AVERROR_INVALIDDATA);
            EQ(pion_ffmpeg_remux_close(h), 0);
            unlink(out);
        }
    }
    free(data);
    unlink(subs);
    unlink(at(out, "sub2.mkv"));
    unlink(at(out, "sub.ts"));
}

static void sha256_of(const uint8_t *data, int size, uint8_t out[32]) {
    struct AVSHA *ctx = av_sha_alloc();
    CHECK(ctx != NULL);
    EQ(av_sha_init(ctx, 256), 0);
    if (size > 0) {
        av_sha_update(ctx, data, (size_t)size);
    }
    av_sha_final(ctx, out);
    av_free(ctx);
}

static void fill_pattern(uint8_t *rgba, int w, int h, int frame) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int i = (y * w + x) * 4;
            rgba[i] = (uint8_t)((frame * 17 + x * 5) & 255);
            rgba[i + 1] = (uint8_t)((frame * 29 + y * 7) & 255);
            rgba[i + 2] = (uint8_t)((frame * 41 + x + y) & 255);
            rgba[i + 3] = 255;
        }
    }
}

#define CFR_W 16
#define CFR_H 16

static void write_mkv_cfr_clip(const char *path, const char *codec, const char *pix_fmt, const char *opts,
                               int fps_num, int fps_den, int start_frame, int n_frames, int with_sub) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_SCFG_CELLS + 2] = {1, CFR_W, CFR_H, fps_num, fps_den, 0, 1};
    char names[512];
    int64_t len = 0;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "matroska") + 1;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", "") + 1;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", codec) + 1;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", pix_fmt) + 1;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", opts) + 1;
    if (with_sub) {
        cfg[PION_FFMPEG_WCFG_SUBTITLES] = 1;
        int64_t *sc = cfg + PION_FFMPEG_WCFG_CELLS;
        sc[PION_FFMPEG_SCFG_TAGS] = 0;
        sc[PION_FFMPEG_SCFG_CUES] = 1;
        sc[PION_FFMPEG_SCFG_CELLS] = 0;
        sc[PION_FFMPEG_SCFG_CELLS + 1] = 100000;
        len += snprintf(names + len, sizeof(names) - (size_t)len, "srt") + 1;
        len += snprintf(names + len, sizeof(names) - (size_t)len, "hello %d", start_frame) + 1;
        len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", "") + 1;
    }
    int64_t w = writer(path, names, len, cfg);
    CHECK(w > 0);
    uint8_t rgba[CFR_W * CFR_H * 4];
    for (int i = 0; i < n_frames; i++) {
        fill_pattern(rgba, CFR_W, CFR_H, start_frame + i);
        EQ(pion_ffmpeg_writer_video(w, rgba, (int64_t)sizeof(rgba), -1), 1);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

static void write_mkv_vfr_side_clip(const char *path, const int64_t *times_us, int start_frame, int n_frames,
                                    int64_t sub_end_us, int64_t audio_us) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS + PION_FFMPEG_SCFG_CELLS + 2] = {
        1, CFR_W, CFR_H, 60, 1, 0, 1
    };
    cfg[PION_FFMPEG_WCFG_VARIABLE] = 1;
    char names[512];
    int64_t len = 0;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "matroska") + 1;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", "") + 1;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "ffv1") + 1;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "bgr0") + 1;
    len += snprintf(names + len, sizeof(names) - (size_t)len, "level=3") + 1;
    int64_t off = PION_FFMPEG_WCFG_CELLS;
    if (audio_us > 0) {
        cfg[PION_FFMPEG_WCFG_TRACKS] = 1;
        cfg[off + PION_FFMPEG_ACFG_RATE] = 8000;
        cfg[off + PION_FFMPEG_ACFG_CHANNELS] = 1;
        off += PION_FFMPEG_ACFG_CELLS;
        len += snprintf(names + len, sizeof(names) - (size_t)len, "pcm_s16le") + 1;
        len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", "") + 1;
    }
    if (sub_end_us > 0) {
        cfg[PION_FFMPEG_WCFG_SUBTITLES] = 1;
        cfg[off + PION_FFMPEG_SCFG_TAGS] = 0;
        cfg[off + PION_FFMPEG_SCFG_CUES] = 1;
        cfg[off + PION_FFMPEG_SCFG_CELLS] = 0;
        cfg[off + PION_FFMPEG_SCFG_CELLS + 1] = sub_end_us;
        len += snprintf(names + len, sizeof(names) - (size_t)len, "srt") + 1;
        len += snprintf(names + len, sizeof(names) - (size_t)len, "hello %d", start_frame) + 1;
        len += snprintf(names + len, sizeof(names) - (size_t)len, "%s", "") + 1;
    }
    int64_t w = writer(path, names, len, cfg);
    CHECK(w > 0);
    uint8_t rgba[CFR_W * CFR_H * 4];
    for (int i = 0; i < n_frames; i++) {
        fill_pattern(rgba, CFR_W, CFR_H, start_frame + i);
        EQ(pion_ffmpeg_writer_video(w, rgba, (int64_t)sizeof(rgba), times_us[i]), 1);
    }
    if (audio_us > 0) {
        int64_t total_samples = (audio_us * 8000) / 1000000;
        int16_t pcm[800] = {0};
        for (int64_t done = 0; done < total_samples;) {
            int64_t chunk = total_samples - done > 800 ? 800 : total_samples - done;
            EQ(pion_ffmpeg_writer_audio(w, 0, (const uint8_t *)pcm, chunk * 2), 0);
            done += chunk;
        }
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

static void write_mkv_vfr_clip(const char *path, const int64_t *times_us, int start_frame, int n_frames) {
    write_mkv_vfr_side_clip(path, times_us, start_frame, n_frames, 0, 0);
}

#define MAX_CFR_PKTS 512
#define MAX_CFR_CLIPS 32

typedef struct raw_pkts {
    int n;
    int64_t pts_ms[MAX_CFR_PKTS];
    uint8_t sha[MAX_CFR_PKTS][32];
} raw_pkts_t;

static void read_video_pkts(const char *path, raw_pkts_t *out, int *nb_streams, int *sub_pkts) {
    AVFormatContext *fc = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL);
    EQ(avformat_open_input(&fc, path, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(fc, NULL) >= 0);
    if (nb_streams != NULL) {
        *nb_streams = (int)fc->nb_streams;
    }
    if (sub_pkts != NULL) {
        *sub_pkts = 0;
    }
    out->n = 0;
    while (av_read_frame(fc, pkt) >= 0) {
        AVStream *st = fc->streams[pkt->stream_index];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            CHECK(out->n < MAX_CFR_PKTS);
            out->pts_ms[out->n] = av_rescale_q(pkt->pts, st->time_base, (AVRational){1, 1000});
            sha256_of(pkt->data, pkt->size, out->sha[out->n]);
            out->n++;
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE && sub_pkts != NULL) {
            (*sub_pkts)++;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&fc);
}

static void check_joined_mkv_cfr(const char *tag, const char *codec, const char *pix_fmt, const char *opts,
                                 int fps_num, int fps_den, int n_clips, int per_clip, int check_sha, int check_pixels) {
    CHECK(n_clips <= MAX_CFR_CLIPS && n_clips * per_clip <= MAX_CFR_PKTS);
    char one_path[512], out_path[512], clip_paths[MAX_CFR_CLIPS][512];
    int total = n_clips * per_clip;
    int64_t actual = 0;
    at(one_path, "cfr_one.mkv");
    at(out_path, "cfr_out.mkv");
    write_mkv_cfr_clip(one_path, codec, pix_fmt, opts, fps_num, fps_den, 0, total, 0);
    raw_pkts_t *ref = calloc(1, sizeof(*ref));
    raw_pkts_t *got = calloc(1, sizeof(*got));
    raw_pkts_t *srcs = check_sha ? calloc((size_t)n_clips, sizeof(*srcs)) : NULL;
    CHECK(ref != NULL && got != NULL && (!check_sha || srcs != NULL));
    read_video_pkts(one_path, ref, NULL, NULL);
    EQ(ref->n, total);

    int64_t h = remuxer(out_path, PION_FFMPEG_COPY_ALL);
    for (int i = 0; i < n_clips; i++) {
        char name[64];
        snprintf(name, sizeof(name), "cfr_%s_%d.mkv", tag, i);
        at(clip_paths[i], name);
        write_mkv_cfr_clip(clip_paths[i], codec, pix_fmt, opts, fps_num, fps_den, i * per_clip, per_clip, 0);
        if (check_sha) {
            read_video_pkts(clip_paths[i], &srcs[i], NULL, NULL);
            EQ(srcs[i].n, per_clip);
        }
        EQ(add(h, clip_paths[i], 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    }
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);

    read_video_pkts(out_path, got, NULL, NULL);
    EQ(got->n, total);
    for (int i = 0; i < total; i++) {
        if (got->pts_ms[i] != ref->pts_ms[i]) {
            fprintf(stderr, "%s %d/%d (%dx%d): frame %d pts %lld ms != ref %lld ms\n",
                    tag, fps_num, fps_den, n_clips, per_clip, i, (long long)got->pts_ms[i], (long long)ref->pts_ms[i]);
            exit(1);
        }
        if (check_sha) {
            CHECK(memcmp(got->sha[i], srcs[i / per_clip].sha[i % per_clip], 32) == 0);
        }
    }
    if (fps_num == 60 && fps_den == 1) {
        if (n_clips == 2 && per_clip == 9) {
            EQ(got->pts_ms[9], 150);
        } else if (n_clips == 12 && per_clip == 1) {
            EQ(got->pts_ms[11], 183);
        } else if (n_clips == 3 && per_clip == 4) {
            EQ(got->pts_ms[5], 83);
            EQ(got->pts_ms[10], 167);
        }
    } else if (fps_num == 90 && fps_den == 1 && n_clips == 8 && per_clip == 6) {
        EQ(got->pts_ms[47], 522);
    } else if (fps_num == 30000 && fps_den == 1001 && n_clips == 8 && per_clip == 16) {
        EQ(got->pts_ms[112], 3737);
    }
    free(ref);
    free(got);
    free(srcs);
    if (check_pixels) {
        int64_t r = reader(out_path, 1, 0), info[9];
        CHECK(r > 0);
        uint8_t want[CFR_W * CFR_H * 4], *rgba = NULL;
        for (int i = 0; i < total; i++) {
            int64_t got_n = pion_ffmpeg_reader_next(r, &rgba, info);
            EQ(got_n, (int64_t)sizeof(want));
            fill_pattern(want, CFR_W, CFR_H, i);
            CHECK(memcmp(rgba, want, sizeof(want)) == 0);
            pion_ffmpeg_free(rgba);
        }
        EQ(pion_ffmpeg_reader_next(r, &rgba, info), 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    unlink(one_path);
    unlink(out_path);
    for (int i = 0; i < n_clips; i++) {
        unlink(clip_paths[i]);
    }
}

static void test_join_mkv_cfr_and_png(void) {
    // 1. 60fps FFV1 level=3 MKV: 9+9, 12x1, 3x4 (f5=83ms, f10=167ms), 6x2
    check_joined_mkv_cfr("ffv1l3", "ffv1", "yuv420p", "level=3", 60, 1, 2, 9, 1, 0);
    check_joined_mkv_cfr("ffv1l3", "ffv1", "yuv420p", "level=3", 60, 1, 12, 1, 1, 0);
    check_joined_mkv_cfr("ffv1l3_3x4", "ffv1", "yuv420p", "level=3", 60, 1, 3, 4, 1, 0);
    check_joined_mkv_cfr("ffv1l3_6x2", "ffv1", "yuv420p", "level=3", 60, 1, 6, 2, 1, 0);

    // 2. NTSC and high-rate FFV1 level=3 MKV: single rounding and bidirectional end_us correction
    check_joined_mkv_cfr("ffv1l3_23976", "ffv1", "yuv420p", "level=3", 24000, 1001, 2, 9, 1, 0);
    check_joined_mkv_cfr("ffv1l3_2997", "ffv1", "yuv420p", "level=3", 30000, 1001, 2, 9, 1, 0);
    check_joined_mkv_cfr("ffv1l3_5994", "ffv1", "yuv420p", "level=3", 60000, 1001, 2, 9, 1, 0);
    check_joined_mkv_cfr("ffv1l3_90", "ffv1", "yuv420p", "level=3", 90, 1, 8, 6, 1, 0);
    check_joined_mkv_cfr("ffv1l3_2997_8x16", "ffv1", "yuv420p", "level=3", 30000, 1001, 8, 16, 1, 0);

    // 3. 60fps FFV1 level=1 MKV: packet SHA-256 matches original (zero re-encoding) and exact PTS
    check_joined_mkv_cfr("ffv1l1", "ffv1", "yuv420p", "level=1", 60, 1, 2, 9, 1, 0);
    check_joined_mkv_cfr("ffv1l1", "ffv1", "yuv420p", "level=1", 60, 1, 12, 1, 1, 0);

    // 4. 60fps PNG/rgb24 MKV: Matroska remux accepted, exact PTS, packet SHA-256 and pixels match
    if (pion_ffmpeg_has_codec("png", 3, 1) == 1) {
        check_joined_mkv_cfr("png", "png", "rgb24", "", 60, 1, 2, 9, 1, 1);
        check_joined_mkv_cfr("png", "png", "rgb24", "", 60, 1, 12, 1, 1, 1);
    } else {
        printf("skipped: png mkv remux, png encoder not in this build\n");
    }

    // 5. VFR FFV1 MKV: 2 clips of 12 frames (0, 165, 200, ..., 1165 ms) preserve VFR pacing
    static const int64_t vfr_us[12] = {
        0, 165000, 200000, 365000, 400000, 565000,
        600000, 765000, 800000, 965000, 1000000, 1165000
    };
    char vfr_a[512], vfr_b[512], vfr_out[512];
    int64_t actual = 0;
    at(vfr_a, "vfr_a.mkv");
    at(vfr_b, "vfr_b.mkv");
    at(vfr_out, "vfr_out.mkv");
    write_mkv_vfr_clip(vfr_a, vfr_us, 0, 12);
    write_mkv_vfr_clip(vfr_b, vfr_us, 12, 12);
    int64_t hv = remuxer(vfr_out, PION_FFMPEG_COPY_ALL);
    EQ(add(hv, vfr_a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(add(hv, vfr_b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(hv), 0);
    EQ(pion_ffmpeg_remux_close(hv), 0);
    raw_pkts_t *vgot = calloc(1, sizeof(*vgot));
    CHECK(vgot != NULL);
    read_video_pkts(vfr_out, vgot, NULL, NULL);
    EQ(vgot->n, 24);
    for (int i = 1; i < 24; i++) {
        CHECK(vgot->pts_ms[i] > vgot->pts_ms[i - 1]);
    }
    for (int i = 0; i < 12; i++) {
        CHECK(llabs(vgot->pts_ms[i] - vfr_us[i] / 1000) <= 2);
    }
    int64_t shift_ms = vgot->pts_ms[12];
    CHECK(shift_ms > vgot->pts_ms[11] && shift_ms <= 1350);
    for (int i = 0; i < 12; i++) {
        CHECK(llabs(vgot->pts_ms[12 + i] - (shift_ms + vfr_us[i] / 1000)) <= 2);
    }
    CHECK(vgot->pts_ms[23] > 2330);
    free(vgot);
    unlink(vfr_a);
    unlink(vfr_b);
    unlink(vfr_out);

    // 5a. VFR + 3s SubRip subtitle MKV (COPY_ALL): long subtitle must not push seam to 3000 ms
    if (pion_ffmpeg_has_codec("srt", 3, 1) == 1) {
        char vs_a[512], vs_b[512], vs_out[512];
        at(vs_a, "vfr_sub_a.mkv");
        at(vs_b, "vfr_sub_b.mkv");
        at(vs_out, "vfr_sub_out.mkv");
        write_mkv_vfr_side_clip(vs_a, vfr_us, 0, 12, 3000000, 0);
        write_mkv_vfr_side_clip(vs_b, vfr_us, 12, 12, 3000000, 0);
        int64_t hvs = remuxer(vs_out, PION_FFMPEG_COPY_ALL);
        EQ(add(hvs, vs_a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(add(hvs, vs_b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(hvs), 0);
        EQ(pion_ffmpeg_remux_close(hvs), 0);
        raw_pkts_t *vsgot = calloc(1, sizeof(*vsgot));
        CHECK(vsgot != NULL);
        int nb_streams = 0, sub_pkts = 0;
        read_video_pkts(vs_out, vsgot, &nb_streams, &sub_pkts);
        EQ(nb_streams, 2);
        EQ(sub_pkts, 2);
        EQ(vsgot->n, 24);
        for (int i = 1; i < 24; i++) {
            CHECK(vsgot->pts_ms[i] > vsgot->pts_ms[i - 1]);
        }
        CHECK(vsgot->pts_ms[12] > vsgot->pts_ms[11] && vsgot->pts_ms[12] <= 1300);
        free(vsgot);
        unlink(vs_a);
        unlink(vs_b);
        unlink(vs_out);
    } else {
        printf("skipped: vfr+srt mkv remux, srt encoder not in this build\n");
    }

    // 5b/5c. VFR + 3s audio MKV: dropped audio must not push seam; kept audio must advance to >= 3000 ms
    {
        char va_a[512], va_b[512], va_only_out[512], va_all_out[512];
        at(va_a, "vfr_aud_a.mkv");
        at(va_b, "vfr_aud_b.mkv");
        at(va_only_out, "vfr_aud_only.mkv");
        at(va_all_out, "vfr_aud_all.mkv");
        write_mkv_vfr_side_clip(va_a, vfr_us, 0, 12, 0, 3000000);
        write_mkv_vfr_side_clip(va_b, vfr_us, 12, 12, 0, 3000000);
        static const int64_t only_video[] = {0};
        int64_t hva_only = pion_ffmpeg_remux_open(va_only_out, (int64_t)strlen(va_only_out), "", 0,
                                                  PION_FFMPEG_COPY_ONLY, only_video, 1, 0);
        CHECK(hva_only > 0);
        EQ(add(hva_only, va_a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(add(hva_only, va_b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(hva_only), 0);
        EQ(pion_ffmpeg_remux_close(hva_only), 0);
        int64_t hva_all = remuxer(va_all_out, PION_FFMPEG_COPY_ALL);
        EQ(add(hva_all, va_a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(add(hva_all, va_b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(hva_all), 0);
        EQ(pion_ffmpeg_remux_close(hva_all), 0);
        raw_pkts_t *vagot = calloc(1, sizeof(*vagot));
        CHECK(vagot != NULL);
        int nb_streams = 0;
        read_video_pkts(va_only_out, vagot, &nb_streams, NULL);
        EQ(nb_streams, 1);
        EQ(vagot->n, 24);
        for (int i = 1; i < 24; i++) {
            CHECK(vagot->pts_ms[i] > vagot->pts_ms[i - 1]);
        }
        CHECK(vagot->pts_ms[12] > vagot->pts_ms[11] && vagot->pts_ms[12] <= 1300);
        read_video_pkts(va_all_out, vagot, &nb_streams, NULL);
        EQ(nb_streams, 2);
        EQ(vagot->n, 24);
        for (int i = 1; i < 24; i++) {
            CHECK(vagot->pts_ms[i] > vagot->pts_ms[i - 1]);
        }
        CHECK(vagot->pts_ms[12] >= 3000);
        free(vagot);
        unlink(va_a);
        unlink(va_b);
        unlink(va_only_out);
        unlink(va_all_out);
    }

    // 6. 60fps FFV1 + SubRip subtitle MKV (2 clips x 9 frames + 1 subtitle packet, COPY_ALL)
    if (pion_ffmpeg_has_codec("srt", 3, 1) == 1) {
        char s_a[512], s_b[512], s_out[512], s_ref[512];
        at(s_a, "cfr_sub_a.mkv");
        at(s_b, "cfr_sub_b.mkv");
        at(s_out, "cfr_sub_out.mkv");
        at(s_ref, "cfr_sub_ref.mkv");
        write_mkv_cfr_clip(s_a, "ffv1", "yuv420p", "level=3", 60, 1, 0, 9, 1);
        write_mkv_cfr_clip(s_b, "ffv1", "yuv420p", "level=3", 60, 1, 9, 9, 1);
        write_mkv_cfr_clip(s_ref, "ffv1", "yuv420p", "level=3", 60, 1, 0, 18, 0);
        int64_t hs = remuxer(s_out, PION_FFMPEG_COPY_ALL);
        EQ(add(hs, s_a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(add(hs, s_b, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(hs), 0);
        EQ(pion_ffmpeg_remux_close(hs), 0);
        raw_pkts_t *sref = calloc(1, sizeof(*sref));
        raw_pkts_t *sgot = calloc(1, sizeof(*sgot));
        CHECK(sref != NULL && sgot != NULL);
        int nb_streams = 0, sub_pkts = 0;
        read_video_pkts(s_ref, sref, NULL, NULL);
        read_video_pkts(s_out, sgot, &nb_streams, &sub_pkts);
        EQ(nb_streams, 2);
        EQ(sub_pkts, 2);
        EQ(sgot->n, 18);
        for (int i = 0; i < 18; i++) {
            EQ(sgot->pts_ms[i], sref->pts_ms[i]);
        }
        EQ(sgot->pts_ms[9], 150);
        free(sref);
        free(sgot);
        unlink(s_a);
        unlink(s_b);
        unlink(s_out);
        unlink(s_ref);
    } else {
        printf("skipped: ffv1+srt mkv remux, srt encoder not in this build\n");
    }
}

// H.264 written by hand, since FFmpeg's own encoders never reorder by more than one picture: 16x16 pixels, a grey
// macroblock and pictures that repeat it.
typedef struct {
    uint8_t at[512];
    int bits;
} bits_t;

static void put_bits(bits_t *b, int n, uint32_t v) {
    for (int i = n - 1; i >= 0; i--, b->bits++) {
        b->at[b->bits / 8] |= (uint8_t)((v >> i & 1) << (7 - b->bits % 8));
    }
}

static void put_ue(bits_t *b, uint32_t v) {
    int n = 0;
    while ((v + 1) >> (n + 1) != 0) {
        n++;
    }
    put_bits(b, n, 0);
    put_bits(b, n + 1, v + 1);
}

static int end_bits(bits_t *b) {
    put_bits(b, 1, 1);
    return (b->bits + 7) / 8;
}

static int put_avcc(uint8_t *to) {
    bits_t sps = {{0x67, 77, 0, 30}, 32}, pps = {{0x68}, 8};
    static const uint8_t sizes[] = {0, 0, 0, 0, 4}; // ids, 4 bits of number and of order, four references
    for (int i = 0; i < 5; i++) {
        put_ue(&sps, sizes[i]);
    }
    put_bits(&sps, 1, 0);
    put_ue(&sps, 0); // one macroblock wide and high
    put_ue(&sps, 0);
    put_bits(&sps, 4, 13);       // whole frames, no cropping, and more:
    put_bits(&sps, 10, 3);       // nothing but the limits, vectors may leave the picture
    static const uint8_t limits[] = {0, 0, 0, 0, 2, 4}; // two pictures out of order
    for (int i = 0; i < 6; i++) {
        put_ue(&sps, limits[i]);
    }
    put_ue(&pps, 0);
    put_ue(&pps, 0);
    put_bits(&pps, 2, 0);
    for (int i = 0; i < 3; i++) {
        put_ue(&pps, 0);
    }
    put_bits(&pps, 3, 0);
    for (int i = 0; i < 3; i++) {
        put_ue(&pps, 0);
    }
    put_bits(&pps, 3, 0);
    int a = end_bits(&sps), b = end_bits(&pps), n = 0;
    const uint8_t head[] = {1, 77, 0, 30, 0xFF, 0xE1, 0, (uint8_t)a};
    memcpy(to, head, sizeof(head));
    n = (int)sizeof(head);
    memcpy(to + n, sps.at, (size_t)a);
    n += a;
    to[n++] = 1;
    to[n++] = 0;
    to[n++] = (uint8_t)b;
    memcpy(to + n, pps.at, (size_t)b);
    return n + b;
}

// Four groups of 13 pictures, stored 0 4 2 1 3 8 6 5 7 12 10 9 11: `every_ms` each, but the very first
// `first_ms`. The first is shown at `from_ms`.
static void make_reordered(const char *to, int64_t from_ms, int64_t first_ms, int64_t every_ms) {
    static const int shown[] = {0, 4, 2, 1, 3, 8, 6, 5, 7, 12, 10, 9, 11};
    AVFormatContext *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    st->time_base = (AVRational){1, 1000};
    AVCodecParameters *par = st->codecpar;
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_id = AV_CODEC_ID_H264;
    par->width = par->height = 16;
    par->extradata = av_mallocz(128 + AV_INPUT_BUFFER_PADDING_SIZE);
    CHECK(par->extradata != NULL);
    par->extradata_size = put_avcc(par->extradata);
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int n = 0, number = 0; n < 52; n++) {
        int at = shown[n % 13], key = at == 0, used = at % 2 == 0;
        number = key ? 0 : number;
        bits_t b = {{0, 0, 0, 0, (uint8_t)(key ? 0x65 : used ? 0x41 : 0x01)}, 40};
        put_ue(&b, 0);
        put_ue(&b, key ? 7 : 5);
        put_ue(&b, 0);
        put_bits(&b, 4, (uint32_t)number % 16);
        if (key) {
            put_ue(&b, (uint32_t)(n / 13) % 2);
        }
        put_bits(&b, 4, (uint32_t)(2 * at) % 16);
        put_bits(&b, key || !used ? 2 : 3, 0); // nothing special about the references
        put_ue(&b, 0);
        put_ue(&b, key ? 25 : 1); // samples as they are, or the picture before
        if (key) {
            b.bits = (b.bits + 7) / 8 * 8;
            memset(b.at + b.bits / 8, 128, 384);
            b.bits += 384 * 8;
        }
        number += used;
        int size = end_bits(&b);
        b.at[2] = (uint8_t)((size - 4) >> 8);
        b.at[3] = (uint8_t)(size - 4);
        CHECK(av_new_packet(pkt, size) >= 0);
        memcpy(pkt->data, b.at, (size_t)size);
        int place = n / 13 * 13 + at;
        pkt->pts = place * every_ms + (place > 0 ? first_ms - every_ms : 0);
        pkt->dts = n < 1 ? -2 * every_ms : (n - 2) * every_ms + (n > 2 ? first_ms - every_ms : 0);
        pkt->pts += from_ms;
        pkt->dts += from_ms;
        pkt->duration = place == 0 ? first_ms : every_ms;
        pkt->flags = key ? AV_PKT_FLAG_KEY : 0;
        av_packet_rescale_ts(pkt, (AVRational){1, 1000}, st->time_base);
        CHECK(av_write_frame(out, pkt) >= 0);
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

// Matroska gives the first pictures after a seek no decode time.
static void test_undated(void) {
    char even[512], slow[512], out[512];
    int64_t actual = 0;
    make_reordered(at(even, "even.mkv"), 0, 40, 40);
    make_reordered(at(slow, "slow.mkv"), 0, 2040, 40);
    media_t *m = load(even);
    EQ(m->f->streams[0]->codecpar->video_delay, 2);
    for (int i = 0; i < 40; i++) { // the picture shown at a hidden start, though later ones are stored before it
        int64_t h = add_hidden(at(out, "undated.mp4"), PION_FFMPEG_COPY_ALL, 0, even, i * 40000 + 20000, PION_FFMPEG_UNKNOWN, &actual);
        EQ(actual, i * 40000);
        EQ(pion_ffmpeg_remux_close(h), 0);
    }
    unload(m);
    // A long first picture must not move the decode times of the ones after it far back.
    int64_t h = remuxer(out, PION_FFMPEG_COPY_VIDEO);
    EQ(add(h, even, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(add(h, slow, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *o = load(out);
    EQ(count(o, 0), 104);
    for (int i = 0; i < 104; i++) { // each shown when it was
        const pkt_t *p = &o->p[nth(o, 0, i)];
        int n = i % 52, place = n / 13 * 13 + (int[]){0, 4, 2, 1, 3, 8, 6, 5, 7, 12, 10, 9, 11}[n % 13];
        int64_t want = i < 52 ? place * 40000 : 52 * 40000 + place * 40000 + (place > 0 ? 2000000 : 0);
        CHECK(llabs(p->pts - o->p[nth(o, 0, 0)].pts - want) <= 1001);
        CHECK(p->dts <= p->pts && (i == 0 || p->dts > o->p[nth(o, 0, i - 1)].dts));
    }
    unload(o);
    unlink(even);
    unlink(slow);
    unlink(out);
}

// Pictures seconds apart: the first of a clip are decoded long before they are shown, so before the end of the last clip.
static void test_slow_pictures(void) {
    static const int shown[] = {0, 4, 2, 1, 3, 8, 6, 5, 7, 12, 10, 9, 11};
    static const char *const outs[] = {"apart_out.mp4", "apart_out.mkv", "apart_out.ts"};
    char even[512], apart[512], out[512];
    int64_t actual = 0;
    make_reordered(at(even, "even.mkv"), 0, 40, 40);
    make_reordered(at(apart, "apart.mp4"), 0, 3000, 3000);
    for (int k = 0; k < 6; k++) { // the slow clip behind the fast one, and behind itself
        if (!takes(PLAIN, k, 5)) {
            continue;
        }
        int64_t first = k < 3 ? 40000 : 3000000;
        int64_t h = remuxer(at(out, outs[k % 3]), PION_FFMPEG_COPY_VIDEO);
        EQ(add(h, k < 3 ? even : apart, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(add(h, apart, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        EQ(count(o, 0), 104);
        for (int i = 0; i < 104; i++) {
            const pkt_t *p = &o->p[nth(o, 0, i)];
            int n = i % 52, place = n / 13 * 13 + shown[n % 13];
            int64_t want = i < 52 ? place * first : 52 * first + place * 3000000LL;
            CHECK(llabs(p->pts - o->p[nth(o, 0, 0)].pts - want) <= 1001);
            int64_t last = i > 0 ? o->p[nth(o, 0, i - 1)].dts : AV_NOPTS_VALUE;
            CHECK(p->dts == AV_NOPTS_VALUE ? k % 3 == 1 && i < 3 : p->dts <= p->pts && p->dts > last); // Matroska stores none
        }
        unload(o);
        unlink(out);
    }
    unlink(even);
    unlink(apart);
    // Alone, also from Matroska, which has no decode times for the first pictures.
    make_reordered(at(apart, "apart.mkv"), 0, 3000, 3000);
    for (int k = 0; k < 3; k++) {
        EQ(copy(apart, at(out, outs[k]), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        media_t *o = load(out);
        EQ(count(o, 0), 52);
        for (int i = 0; i < 52; i++) {
            int64_t want = (i / 13 * 13 + shown[i % 13]) * 3000000LL;
            CHECK(llabs(o->p[nth(o, 0, i)].pts - o->p[nth(o, 0, 0)].pts - want) <= 1001);
        }
        unload(o);
        unlink(out);
    }
    unlink(apart);
    // Slow pictures whose clock goes on, or is set back in the middle: by 2 to 6 seconds of decode time.
    make_reordered(at(even, "ahead.ts"), 20000, 3000, 3000);
    for (int64_t back = 1; back <= 6; back++) {
        if (!takes(PLAIN, (int)back - 1, 5)) {
            continue;
        }
        // The last picture there is decoded at 167 s, and the first one here 6 s before it is shown.
        make_reordered(at(apart, "again.ts"), back == 1 ? 176000 : 173000 - back * 1000, 3000, 3000);
        int64_t sizes[2];
        uint8_t *parts[] = {slurp(even, &sizes[0]), slurp(apart, &sizes[1])};
        FILE *f = fopen(apart, "wb");
        CHECK(f != NULL);
        for (int i = 0; i < 2; i++) {
            CHECK(fwrite(parts[i], 1, (size_t)sizes[i], f) == (size_t)sizes[i]);
            free(parts[i]);
        }
        CHECK(fclose(f) == 0);
        for (int k = 0; k < 3; k++) {
            EQ(copy(apart, at(out, outs[k]), 0, PION_FFMPEG_UNKNOWN, &actual), back == 1 ? 0 : AVERROR_INVALIDDATA);
            if (back == 1) {
                media_t *o = load(out);
                EQ(count(o, 0), 104);
                unload(o);
                unlink(out);
            } else {
                no_trace(outs[k]);
            }
        }
        unlink(apart);
    }
    unlink(even);
    // The same with quick pictures: a recording twice in one file.
    int64_t len = 0;
    make(at(even, "once.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\nqmax=4\n\0mp2\0"), 4000000);
    uint8_t *data = slurp(even, &len);
    FILE *f = fopen(at(apart, "back.ts"), "wb");
    CHECK(f != NULL && fwrite(data, 1, (size_t)len, f) == (size_t)len && fwrite(data, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
    free(data);
    EQ(copy(apart, at(out, "never.mkv"), 0, PION_FFMPEG_UNKNOWN, &actual), AVERROR_INVALIDDATA);
    no_trace("never.mkv");
    unlink(even);
    unlink(apart);
}

// Pictures that the first input hides come out where the output cannot hide them, and all times say so.
static void test_unhidden(void) {
    char v[512], full[512], hid[512], out[512];
    int64_t actual = 0, info[3];
    static const char *const to[] = {"un.mkv", "un.ts", "un.mp4"};
    dress(at(v, "v.mp4"), at(full, "dressed.mp4"), "mp4", DRESSED | SECOND_AUDIO | COVER | TURNED | TAGGED, 0);
    int64_t h = add_hidden(at(hid, "hid.mp4"), PION_FFMPEG_COPY_ALL, 0, full, 700000, PION_FFMPEG_UNKNOWN, &actual);
    EQ(actual, 680000); // the keyframe is at 480 ms
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    for (int k = 0; k < 3; k++) {
        h = remuxer(at(out, to[k]), PION_FFMPEG_COPY_ALL);
        EQ(add(h, hid, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        CHECK(k == 2 ? actual == 0 : near((int)actual, -200000, 1000));
        EQ(pion_ffmpeg_remux_start(h), 0);
        EQ(pion_ffmpeg_remux_step(h, 0, info), 1);
        CHECK(near((int)info[1], k == 2 ? 1320000 : 1520000, 45000)); // the length, before it is known for sure
        int32_t rc = 1;
        while ((rc = pion_ffmpeg_remux_step(h, 1000, info)) == 1) {
        }
        EQ(rc, 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        if (k != 1) { // the second chapter began at 1 s, 520 ms after the keyframe
            EQ(o->f->nb_chapters, 2);
            const AVChapter *c = o->f->chapters[1];
            CHECK(near((int)av_rescale_q(c->start, c->time_base, (AVRational){1, 1000000}), k == 2 ? 320000 : 520000, 25000));
        }
        unload(o);
        unlink(out);
    }
    unlink(hid);
    unlink(full);
}

// A container that does not say how long it is: the chapters of the first clip are certain, no others.
static void test_no_length(void) {
    char v[512], live[512], out[512];
    int64_t actual = 0;
    dress(at(v, "v.mp4"), at(live, "live.mkv"), "matroska", DRESSED | LIVE, 0);
    media_t *m = load(live);
    EQ(m->f->nb_chapters, 2);
    CHECK(m->f->duration == AV_NOPTS_VALUE);
    unload(m);
    for (int k = 1; k <= 2; k++) {
        int64_t h = remuxer(at(out, "len.mkv"), PION_FFMPEG_COPY_ALL);
        for (int i = 0; i < k; i++) {
            EQ(add(h, live, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        }
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        EQ(o->f->nb_chapters, 2);
        CHECK(av_rescale_q(o->f->chapters[1]->start, o->f->chapters[1]->time_base, (AVRational){1, 1000}) == 1000);
        unload(o);
    }
    unlink(live);
    unlink(out);
}

// `a`, then `b`, as one file.
static void concat(const char *a, const char *b, const char *to) {
    FILE *f = fopen(to, "wb");
    CHECK(f != NULL);
    for (int i = 0; i < 2; i++) {
        int64_t len = 0;
        uint8_t *data = slurp(i == 0 ? a : b, &len);
        CHECK(fwrite(data, 1, (size_t)len, f) == (size_t)len);
        free(data);
    }
    CHECK(fclose(f) == 0);
}

static void write_be32(uint8_t *p, int64_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (24 - 8 * i));
    }
}

static int64_t read_be32(const uint8_t *p) {
    return (int64_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static uint8_t *find_box(uint8_t *data, int64_t len, const char *type) {
    for (int64_t i = 0; i + 44 <= len; i++) {
        if (memcmp(data + i, type, 4) == 0) {
            return data + i + 4;
        }
    }
    CHECK(0);
    return NULL;
}

// Turns the wait and the one edit of an MP4 with a single stream into two edits: `first_ms` of it from `at_ms` on, then
// `second_ms` from `from_ms` on.
static void two_edits(const char *path, int at_ms, int first_ms, int from_ms, int second_ms) {
    int64_t len = 0;
    uint8_t *data = slurp(path, &len);
    uint8_t *list = find_box(data, len, "elst");
    const uint8_t *film = find_box(data, len, "mvhd"), *track = find_box(data, len, "mdhd");
    CHECK(list[0] == 0 && list[7] == 2 && film[0] == 0 && track[0] == 0); // 32 bits; two entries of 12 bytes
    int64_t begin = read_be32(list + 24);
    write_be32(list + 8, first_ms * read_be32(film + 12) / 1000); // how long, in ticks of the film
    write_be32(list + 12, begin + at_ms * read_be32(track + 12) / 1000); // from where, in ticks of the track
    write_be32(list + 20, second_ms * read_be32(film + 12) / 1000);
    write_be32(list + 24, begin + from_ms * read_be32(track + 12) / 1000);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(data, 1, (size_t)len, f) == (size_t)len);
    CHECK(fclose(f) == 0);
    free(data);
}

// Two pieces of the pictures of `whole` as an MP4 that still has what lies around them.
// Rewrites a 2-entry `elst` (from `dress(..., 1000000)`) into a single edit `[at_ms..at_ms+len_ms]`.
static void one_edit(const char *path, int at_ms, int len_ms) {
    int64_t len = 0;
    uint8_t *raw = slurp(path, &len);
    uint8_t *moov = find_box(raw, len, "moov");
    uint8_t *mvhd = find_box(moov, raw + len - moov, "mvhd");
    uint8_t *trak = find_box(moov, raw + len - moov, "trak");
    uint8_t *edts = find_box(trak, raw + len - trak, "edts");
    uint8_t *elst = find_box(edts, raw + len - edts, "elst");
    uint8_t *mdhd = find_box(trak, raw + len - trak, "mdhd");
    CHECK(elst[0] == 0 && elst[7] == 2 && mvhd[0] == 0 && mdhd[0] == 0);
    int64_t m_scale = read_be32(mvhd + 12), t_scale = read_be32(mdhd + 12);
    int64_t begin = read_be32(elst + 24);
    write_be32(elst + 8, len_ms * m_scale / 1000);
    write_be32(elst + 12, begin + at_ms * t_scale / 1000);
    write_be32(elst + 16, 0x00010000u);
    elst[7] = 1;
    write_be32(moov - 8, read_be32(moov - 8) - 12);
    write_be32(trak - 8, read_be32(trak - 8) - 12);
    write_be32(edts - 8, read_be32(edts - 8) - 12);
    write_be32(elst - 8, read_be32(elst - 8) - 12);
    size_t cut = (size_t)(elst + 20 - raw);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(raw, 1, cut, f) == cut &&
          fwrite(raw + cut + 12, 1, (size_t)len - cut - 12, f) == (size_t)len - cut - 12 && fclose(f) == 0);
    free(raw);
}

// Rewrites a single-entry `stts` (`N * delta`) in a video-only MP4 with no `edts` into three entries
// `(10 * delta, 1 * 0, (N - 11) * delta)` so two pictures share a decode time without any edit list.
static void dup_dts_stts(const char *path) {
    int64_t len = 0;
    uint8_t *raw = slurp(path, &len);
    uint8_t *moov = find_box(raw, len, "moov");
    uint8_t *trak = find_box(moov, raw + len - moov, "trak");
    uint8_t *mdia = find_box(trak, raw + len - trak, "mdia");
    uint8_t *minf = find_box(mdia, raw + len - mdia, "minf");
    uint8_t *stbl = find_box(minf, raw + len - minf, "stbl");
    uint8_t *stts = find_box(stbl, raw + len - stbl, "stts");
    CHECK(stts[0] == 0 && read_be32(stts + 4) == 1);
    uint32_t count = read_be32(stts + 8), delta = read_be32(stts + 12);
    CHECK(count > 12 && delta > 0);
    // Keep `stco` valid when `moov` sits before `mdat`; `make_frames` puts `moov` at the end.
    uint8_t *mdat = find_box(raw, len, "mdat");
    CHECK(mdat < moov);
    write_be32(moov - 8, read_be32(moov - 8) + 16);
    write_be32(trak - 8, read_be32(trak - 8) + 16);
    write_be32(mdia - 8, read_be32(mdia - 8) + 16);
    write_be32(minf - 8, read_be32(minf - 8) + 16);
    write_be32(stbl - 8, read_be32(stbl - 8) + 16);
    write_be32(stts - 8, read_be32(stts - 8) + 16);
    write_be32(stts + 4, 3);
    write_be32(stts + 8, 10);
    write_be32(stts + 12, delta);
    uint8_t extra[16];
    write_be32(extra + 0, 1);
    write_be32(extra + 4, 0);
    write_be32(extra + 8, count - 11);
    write_be32(extra + 12, delta);
    size_t ins = (size_t)(stts + 16 - raw);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(raw, 1, ins, f) == ins && fwrite(extra, 1, 16, f) == 16 &&
          fwrite(raw + ins, 1, (size_t)len - ins, f) == (size_t)len - ins && fclose(f) == 0);
    free(raw);
}

static void make_edits(const char *whole, const char *path, int at_ms, int first_ms, int from_ms, int second_ms) {
    char alone[512];
    int64_t actual = 0, h = remuxer(at(alone, "alone.ts"), PION_FFMPEG_COPY_VIDEO);
    EQ(add(h, whole, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    dress(alone, path, "mp4", 0, 1000000);
    two_edits(path, at_ms, first_ms, from_ms, second_ms);
    unlink(alone);
}

// Rewrites a 2-entry `elst` (from `dress(..., 1000000)`) into 3 entries: `[at_ms..at_ms+first_ms]`, a mid-stream empty
// edit of `gap_ms` (`media_time == -1`), then `[from_ms..from_ms+second_ms]`.
static void three_edits(const char *path, int at_ms, int first_ms, int gap_ms, int from_ms, int second_ms) {
    int64_t len = 0;
    uint8_t *raw = slurp(path, &len);
    uint8_t *moov = find_box(raw, len, "moov");
    uint8_t *mvhd = find_box(moov, raw + len - moov, "mvhd");
    uint8_t *trak = find_box(moov, raw + len - moov, "trak");
    uint8_t *edts = find_box(trak, raw + len - trak, "edts");
    uint8_t *elst = find_box(edts, raw + len - edts, "elst");
    uint8_t *mdhd = find_box(trak, raw + len - trak, "mdhd");
    CHECK(elst[0] == 0 && elst[7] == 2 && mvhd[0] == 0 && mdhd[0] == 0);
    int64_t m_scale = read_be32(mvhd + 12), t_scale = read_be32(mdhd + 12);
    int64_t begin = read_be32(elst + 24);
    write_be32(elst + 8, first_ms * m_scale / 1000);
    write_be32(elst + 12, begin + at_ms * t_scale / 1000);
    write_be32(elst + 20, gap_ms * m_scale / 1000);
    write_be32(elst + 24, 0xFFFFFFFFu); // mid-stream empty edit (`media_time == -1`)
    write_be32(moov - 8, read_be32(moov - 8) + 12);
    write_be32(trak - 8, read_be32(trak - 8) + 12);
    write_be32(edts - 8, read_be32(edts - 8) + 12);
    write_be32(elst - 8, read_be32(elst - 8) + 12);
    elst[7] = 3;
    size_t ins = (size_t)(elst + 32 - raw);
    uint8_t extra[12];
    write_be32(extra, second_ms * m_scale / 1000);
    write_be32(extra + 4, begin + from_ms * t_scale / 1000);
    write_be32(extra + 8, 0x00010000u);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(raw, 1, ins, f) == ins && fwrite(extra, 1, 12, f) == 12 &&
          fwrite(raw + ins, 1, (size_t)len - ins, f) == (size_t)len - ins && fclose(f) == 0);
    free(raw);
}

static void make_three_edits(const char *whole, const char *path, int at_ms, int first_ms, int gap_ms, int from_ms, int second_ms) {
    char alone[512];
    int64_t actual = 0, h = remuxer(at(alone, "alone.ts"), PION_FFMPEG_COPY_VIDEO);
    EQ(add(h, whole, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    dress(alone, path, "mp4", 0, 1000000);
    three_edits(path, at_ms, first_ms, gap_ms, from_ms, second_ms);
    unlink(alone);
}

// Where one edit of a MOV file follows another, the decode times go back, and no clock was set back: what lies
// before the clip stays out.
static void test_edits(void) {
    char v[512], edits[512], out[512];
    int64_t actual = 0;
    make(at(v, "both.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\nqmax=4\n\0mp2\0"), 4000000);
    make_edits(v, at(edits, "edits.mp4"), 0, 1200, 700, 1300);
    media_t *m = load(edits);
    for (int64_t start = 0; start < 2000000; start += 100000) {
        int32_t rc = copy(edits, at(out, "edits_out.mp4"), start, PION_FFMPEG_UNKNOWN, &actual);
        if (start <= 1200000) {
            // Crossing the 1200 ms edit boundary steps backward behind edit 1 (mid-GOP preroll): refused.
            EQ(rc, PION_FFMPEG_E_COPY_EDITS);
            FILE *no = fopen(out, "rb");
            CHECK(no == NULL);
            continue;
        }
        EQ(rc, 0);
        media_t *o = load(out);
        CHECK(o->n > 10);
        for (int i = 0; i < o->n; i++) {
            int64_t last = PION_FFMPEG_UNKNOWN; // a picture may be in both edits
            for (int k = 0; k < m->n; k++) {
                last = m->p[k].sum == o->p[i].sum && m->p[k].pts > last ? m->p[k].pts : last;
            }
            CHECK(last - m->f->start_time >= actual - 1000);
        }
        int from = -1; // the keyframe it starts with: everything behind it is there
        for (int k = 0; k < m->n; k++) {
            from = m->p[k].key && llabs(m->p[k].pts - m->f->start_time - actual) <= 1000 ? k : from;
        }
        CHECK(from >= 0);
        for (int k = from; k < m->n; k++) {
            int there = m->p[k].pts < m->p[from].pts;
            for (int i = 0; i < o->n && !there; i++) {
                there = o->p[i].sum == m->p[k].sum;
            }
            CHECK(there);
        }
        unload(o);
        unlink(out);
    }
    EQ(copy(edits, at(out, "edits.mkv"), 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_COPY_EDITS);
    CHECK(fopen(out, "rb") == NULL);
    EQ(copy(edits, at(out, "edits.mkv"), 1400000, PION_FFMPEG_UNKNOWN, &actual), 0);
    unlink(out);
    unload(m);

    // The last B-picture of the first edit comes after a hidden reference in decoding order.
    // Its time is already past the cut, but a keyframe of the next edit still belongs in it.
    unlink(edits);
    make_edits(v, edits, 120, 360, 0, 940);
    int64_t *keys = NULL;
    EQ(pion_ffmpeg_keyframes(edits, (int64_t)strlen(edits), NULL, 0, 0, 280001, 0, &keys), 2);
    EQ(keys[0], 240000);
    EQ(keys[1], 280000);
    pion_ffmpeg_free(keys);
    EQ(pion_ffmpeg_keyframes(edits, (int64_t)strlen(edits), NULL, 0, 280000, PION_FFMPEG_UNKNOWN, 1, &keys), 1);
    EQ(keys[0], 280000);
    pion_ffmpeg_free(keys);

    // The edit that starts at 280 ms hides the keyframe it needs at 240 ms. The last visible
    // keyframe (at zero) belongs to the first edit.
    unlink(edits);
    make_edits(v, edits, 0, 280, 40, 940);
    EQ(pion_ffmpeg_keyframes(edits, (int64_t)strlen(edits), NULL, 0, 280000, PION_FFMPEG_UNKNOWN, 1, &keys), 1);
    EQ(keys[0], 240000);
    pion_ffmpeg_free(keys);

    // Permanently-hidden opening pictures behind an MP4 edit list must stay hidden when the first
    // clip is copied into MP4/MOV (both plain and hide_before_start), while non-MP4 outputs keep
    // their negative start offset (`test_unhidden`).
    unlink(edits);
    make_edits(v, edits, 200, 1000, 700, 1300);
    int64_t rinfo[16];
    int want_grey = 0;
    uint8_t want_red[4];
    {
        int64_t r = reader(edits, 1, 0);
        CHECK(r > 0 && picture(r, rinfo, &want_grey, want_red));
        CHECK(want_grey >= 36); // picture 5 (200 ms), not hidden pictures 0..4 (0..160 ms)
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    static const int64_t front_starts[] = {0, 100000};
    for (int mode = 0; mode < 2; mode++) {
        for (int k = 0; k < 2; k++) {
            int64_t h = mode == 0 ? remuxer(at(out, "front_edit.mp4"), PION_FFMPEG_COPY_VIDEO)
                                  : add_hidden(at(out, "front_edit.mp4"), PION_FFMPEG_COPY_VIDEO, 0, edits,
                                               front_starts[k], 900000, &actual);
            if (mode == 0) {
                EQ(add(h, edits, front_starts[k], 900000, &actual), 0);
            }
            CHECK(mode == 0 ? actual == 0 : llabs(actual - (front_starts[k] / 40000) * 40000) <= 1000);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            int64_t r = reader(out, 1, 0);
            CHECK(r > 0);
            int grey = 0, n = 0;
            uint8_t red[4];
            for (; picture(r, rinfo, &grey, red); n++) {
                if (n == 0) {
                    CHECK(llabs(rinfo[1]) <= 1000);
                    int expect_grey = want_grey + (mode == 0 ? 0 : (int)(front_starts[k] / 40000) * 4);
                    CHECK(near(grey, expect_grey, 8));
                }
            }
            CHECK(n >= 10);
            EQ(pion_ffmpeg_reader_close(r), 0);
            if (mode == 0 && k == 0) {
                // Whole-file copy of a single-edit hidden-front MP4 into non-MP4 keeps the pre-0
                // opening unhidden (`whole_start == 1`), while whole-file copy of a two-edit MP4
                // with inter-edit hidden pictures is still refused (`COPY_EDITS`).
                char whole_mkv[512];
                EQ(copy(out, at(whole_mkv, "whole_single.mkv"), PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, &actual), 0);
                unlink(whole_mkv);
            }
            unlink(out);
        }
    }
    // Non-MP4 output keeps the unhidden keyframe before 0 (README contract).
    EQ(copy(edits, at(out, "front_edit.mkv"), 0, 900000, &actual), 0);
    CHECK(actual < 0);
    unlink(out);
    EQ(copy(edits, at(out, "whole_two.mkv"), PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, &actual),
       PION_FFMPEG_E_COPY_EDITS);
    CHECK(fopen(out, "rb") == NULL);

    // Two-edit MP4 with audio: 400 ms leading empty edit on video (sound alone), edit 1 [200..600 ms]
    // hiding its opening keyframe, edit 2 [700..1600 ms] starting mid-GOP behind keyframe 480 ms, and
    // a >1 s backward audio edit jump at 800 ms (exercises `skip_video`, `find_edit_front_key`, `read_again`).
    {
        char va[512];
        dress(v, at(va, "va_edits.mp4"), "mp4", 0, 1000000);
        int64_t raw_len = 0;
        uint8_t *raw = slurp(va, &raw_len);
        uint8_t *moov = find_box(raw, raw_len, "moov");
        uint8_t *mvhd = find_box(moov, raw + raw_len - moov, "mvhd");
        uint8_t *trak1 = find_box(moov, raw + raw_len - moov, "trak");
        uint8_t *trak2 = find_box(trak1 + 4, raw + raw_len - (trak1 + 4), "trak");
        uint8_t *edts1 = find_box(trak1, trak2 - trak1, "edts");
        uint8_t *elst1 = find_box(edts1, trak2 - edts1, "elst");
        uint8_t *mdhd1 = find_box(trak1, trak2 - trak1, "mdhd");
        uint8_t *elst2 = find_box(trak2, raw + raw_len - trak2, "elst");
        uint8_t *mdhd2 = find_box(trak2, raw + raw_len - trak2, "mdhd");
        CHECK(elst1[0] == 0 && elst1[7] == 2 && elst2[0] == 0 && elst2[7] == 2 && mvhd[0] == 0 && mdhd1[0] == 0 && mdhd2[0] == 0);
        int64_t ms = read_be32(mvhd + 12), ts1 = read_be32(mdhd1 + 12), ts2 = read_be32(mdhd2 + 12);
        int64_t b1 = read_be32(elst1 + 24), b2 = read_be32(elst2 + 24);
        // Audio track: 800 ms from 2000 ms, then 900 ms from 700 ms (1.3 s backward jump at 800 ms).
        write_be32(elst2 + 8, 800 * ms / 1000);
        write_be32(elst2 + 12, b2 + 2000 * ts2 / 1000);
        write_be32(elst2 + 20, 900 * ms / 1000);
        write_be32(elst2 + 24, b2 + 700 * ts2 / 1000);
        // Video track: 400 ms empty edit, then 400 ms from 200 ms, then 900 ms from 700 ms.
        write_be32(elst1 + 8, 400 * ms / 1000);
        write_be32(elst1 + 12, 0xFFFFFFFFu);
        write_be32(elst1 + 20, 400 * ms / 1000);
        write_be32(elst1 + 24, b1 + 200 * ts1 / 1000);
        write_be32(moov - 8, read_be32(moov - 8) + 12);
        write_be32(trak1 - 8, read_be32(trak1 - 8) + 12);
        write_be32(edts1 - 8, read_be32(edts1 - 8) + 12);
        write_be32(elst1 - 8, read_be32(elst1 - 8) + 12);
        elst1[7] = 3;
        size_t ins = (size_t)(elst1 + 32 - raw);
        uint8_t extra[12];
        write_be32(extra, 900 * ms / 1000);
        write_be32(extra + 4, b1 + 700 * ts1 / 1000);
        write_be32(extra + 8, 0x00010000u);
        FILE *fp = fopen(va, "wb");
        CHECK(fp != NULL && fwrite(raw, 1, ins, fp) == ins && fwrite(extra, 1, 12, fp) == 12 &&
              fwrite(raw + ins, 1, (size_t)raw_len - ins, fp) == (size_t)raw_len - ins && fclose(fp) == 0);
        free(raw);

        // 1) Cut wholly inside the 0..400 ms sound-only wait: succeeds with sound only, 0 pictures.
        int64_t h = remuxer(at(out, "va_wait.mp4"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, va, 0, 300000, &actual), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        {
            int64_t r = reader(out, 1, 1);
            CHECK(r > 0);
            int npic = 0;
            int64_t sbytes = 0, got = 0;
            uint8_t *buf = NULL;
            while ((got = pion_ffmpeg_reader_next(r, &buf, rinfo)) > 0) {
                if (rinfo[0] == PION_FFMPEG_KIND_VIDEO) {
                    npic++;
                } else if (rinfo[0] == PION_FFMPEG_KIND_AUDIO) {
                    sbytes += got;
                }
                pion_ffmpeg_free(buf);
            }
            EQ(got, 0);
            EQ(npic, 0);
            CHECK(sbytes > 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        unlink(out);

        // 2a) Exact cut starting inside edit 2's opening mid-GOP (820 ms): `find_edit_front_key`
        // selects edit 2's hidden keyframe and hides the leading preroll behind the output edit list.
        h = add_hidden(at(out, "va_seam.mp4"), PION_FFMPEG_COPY_ALL, 0, va, 820000, 1400000, &actual);
        CHECK(actual >= 800000 && actual <= 840000);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        {
            int64_t r = reader(out, 1, 0);
            CHECK(r > 0);
            int grey = 0, npic = 0;
            uint8_t red[4], *sdata = NULL;
            for (; picture(r, rinfo, &grey, red); npic++) {
                if (npic == 0) {
                    CHECK(llabs(rinfo[1]) <= 1000);
                    CHECK(grey >= want_grey);
                }
            }
            CHECK(npic >= 10);
            EQ(pion_ffmpeg_reader_close(r), 0);
            r = reader(out, 0, 1);
            CHECK(r > 0);
            int64_t sbytes = 0, sn = 0;
            while ((sn = pion_ffmpeg_reader_next_sound(r, 1 << 20, 1, &sdata, rinfo)) > 0) {
                sbytes += sn;
                pion_ffmpeg_free(sdata);
            }
            EQ(sn, 0);
            CHECK(sbytes > 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        unlink(out);

        // 2b) Exact cut starting on edit 1's last picture (780 ms) and crossing into edit 2's
        // permanently-hidden preroll (600..680 ms): refused (`COPY_EDITS`).
        h = add_hidden(at(out, "va_seam_cross.mp4"), PION_FFMPEG_COPY_ALL, 0, va, 780000, 1400000, &actual);
        EQ(run(h), PION_FFMPEG_E_COPY_EDITS);
        EQ(pion_ffmpeg_remux_close(h), 0);
        CHECK(fopen(out, "rb") == NULL);

        // 3) Plain cut crossing edit 1 -> edit 2 exposes permanently-hidden 600..680 ms between edits: refused.
        h = remuxer(at(out, "va_cross.mp4"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, va, 500000, 1400000, &actual), 0);
        EQ(run(h), PION_FFMPEG_E_COPY_EDITS);
        EQ(pion_ffmpeg_remux_close(h), 0);
        {
            FILE *no = fopen(out, "rb");
            CHECK(no == NULL);
        }
        unlink(va);

        // 4) Clean two-edit MP4 with audio (bf=0 directly in MP4, edit 1 runs [960..1920 ms] to EOF
        // so mov_fix_index appends no trailing discarded keyframe and edit 2 starts cleanly on keyframe 0,
        // plus a >1 s backward audio edit jump at 800 ms): crosses cleanly (`read_again`).
        char v_nb[512];
        make_frames(at(v_nb, "both_nb.mp4"),
                    NAMES("mp4\0\0mpeg4\0\0g=12\nbf=0\nqmax=4\nsc_threshold=1000000000\n\0mp2\0"), 3500000, 48);
        dress(v_nb, at(va, "va_clean.mp4"), "mp4", 0, 1000000);
        unlink(v_nb);
        raw = slurp(va, &raw_len);
        moov = find_box(raw, raw_len, "moov");
        mvhd = find_box(moov, raw + raw_len - moov, "mvhd");
        trak1 = find_box(moov, raw + raw_len - moov, "trak");
        trak2 = find_box(trak1 + 4, raw + raw_len - (trak1 + 4), "trak");
        edts1 = find_box(trak1, trak2 - trak1, "edts");
        elst1 = find_box(edts1, trak2 - edts1, "elst");
        mdhd1 = find_box(trak1, trak2 - trak1, "mdhd");
        elst2 = find_box(trak2, raw + raw_len - trak2, "elst");
        mdhd2 = find_box(trak2, raw + raw_len - trak2, "mdhd");
        ms = read_be32(mvhd + 12);
        ts1 = read_be32(mdhd1 + 12);
        ts2 = read_be32(mdhd2 + 12);
        b1 = read_be32(elst1 + 24);
        b2 = read_be32(elst2 + 24);
        write_be32(elst2 + 8, 800 * ms / 1000);
        write_be32(elst2 + 12, b2 + 1100 * ts2 / 1000);
        write_be32(elst2 + 20, 900 * ms / 1000);
        write_be32(elst2 + 24, b2 + 50 * ts2 / 1000);
        write_be32(elst1 + 8, 960 * ms / 1000);
        write_be32(elst1 + 12, b1 + 960 * ts1 / 1000);
        write_be32(elst1 + 20, 960 * ms / 1000);
        write_be32(elst1 + 24, b1);
        fp = fopen(va, "wb");
        CHECK(fp != NULL && fwrite(raw, 1, (size_t)raw_len, fp) == (size_t)raw_len && fclose(fp) == 0);
        free(raw);

        h = remuxer(at(out, "va_clean_out.mp4"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, va, 500000, 1400000, &actual), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        {
            int64_t r = reader(out, 1, 0);
            CHECK(r > 0);
            int grey = 0, npic = 0;
            uint8_t red[4], *sdata = NULL;
            for (; picture(r, rinfo, &grey, red); npic++) {
                if (npic == 0) {
                    CHECK(llabs(rinfo[1]) <= 1000);
                    CHECK(grey >= want_grey);
                }
            }
            CHECK(npic >= 15);
            EQ(pion_ffmpeg_reader_close(r), 0);
            r = reader(out, 0, 1);
            CHECK(r > 0);
            int64_t sbytes = 0, sn = 0;
            while ((sn = pion_ffmpeg_reader_next_sound(r, 1 << 20, 1, &sdata, rinfo)) > 0) {
                sbytes += sn;
                pion_ffmpeg_free(sdata);
            }
            EQ(sn, 0);
            CHECK(sbytes > 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        unlink(out);
        unlink(va);

        // 5) Two-clip join where clip 2 has permanently-hidden opening pictures: refused (`COPY_EDITS`).
        char base_mp4[512];
        dress(v, at(base_mp4, "va_clip1.mp4"), "mp4", 0, 0);
        h = remuxer(at(out, "va_join.mp4"), PION_FFMPEG_COPY_VIDEO);
        EQ(add(h, base_mp4, 0, 480000, &actual), 0);
        EQ(add(h, edits, 0, 480000, &actual), 0);
        EQ(run(h), PION_FFMPEG_E_COPY_EDITS);
        EQ(pion_ffmpeg_remux_close(h), 0);
        {
            FILE *no = fopen(out, "rb");
            CHECK(no == NULL);
        }
        unlink(base_mp4);

        // 6) End-trimmed single-edit B-frame MP4 (phone/QuickTime trim): trailing discarded GOPs are
        // dropped cleanly when copied whole into MP4 and MKV (not refused as inter-edit hidden frames).
        {
            char trim_mp4[512];
            dress(v, at(trim_mp4, "one_trim.mp4"), "mp4", 0, 1000000);
            one_edit(trim_mp4, 200, 800); // 20..22 visible frames out of 60; trailing 2+ GOPs discarded
            h = remuxer(at(out, "one_trim_out.mp4"), PION_FFMPEG_COPY_VIDEO);
            EQ(add(h, trim_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(actual, 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            int64_t r = reader(out, 1, 0);
            CHECK(r > 0);
            int npic = 0, grey = 0;
            uint8_t red[4];
            for (; picture(r, rinfo, &grey, red); npic++) {}
            CHECK(npic >= 19 && npic <= 24);
            EQ(pion_ffmpeg_reader_close(r), 0);
            unlink(out);

            h = remuxer(at(out, "one_trim_out.mkv"), PION_FFMPEG_COPY_VIDEO);
            EQ(add(h, trim_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            CHECK(actual < 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            r = reader(out, 1, 0);
            CHECK(r > 0);
            npic = 0;
            for (; picture(r, rinfo, &grey, red); npic++) {}
            CHECK(npic >= 24 && npic <= 30); // opening preroll + 20 visible + at most 3 B-ref, NOT all 60
            EQ(pion_ffmpeg_reader_close(r), 0);
            unlink(out);
            unlink(trim_mp4);
        }

        // 7) Hidden opening with a visible keyframe at 0: whole copy into MP4 hides it (30 frames, starts 0);
        // whole copy into MKV/TS starts at the hidden opening and reports starts < 0 (never 40 frames with starts 0).
        {
            char raw40[512], open_mp4[512];
            make_frames(at(raw40, "open40.mp4"),
                        NAMES("mp4\0\0mpeg4\0\0g=10\nbf=0\nqmax=4\nsc_threshold=1000000000\n\0" AAC), 2000000, 40);
            dress(raw40, at(open_mp4, "open_hid.mp4"), "mp4", 0, 1000000);
            one_edit(open_mp4, 390, 1210); // edit starts just before keyframe 10: 10 hidden frames + visible keyframe at 0

            h = remuxer(at(out, "open_out.mp4"), PION_FFMPEG_COPY_VIDEO);
            EQ(add(h, open_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(actual, 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            int64_t r = reader(out, 1, 0);
            CHECK(r > 0);
            int npic = 0, grey = 0;
            uint8_t red[4];
            for (; picture(r, rinfo, &grey, red); npic++) {}
            EQ(npic, 30);
            EQ(pion_ffmpeg_reader_close(r), 0);
            unlink(out);

            const char *exts[2] = {"open_out.mkv", "open_out.ts"};
            for (int e = 0; e < 2; e++) {
                h = remuxer(at(out, exts[e]), PION_FFMPEG_COPY_VIDEO);
                EQ(add(h, open_mp4, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                CHECK(actual <= -350000 && actual >= -410000);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
                r = reader(out, 1, 0);
                CHECK(r > 0);
                npic = 0;
                for (; picture(r, rinfo, &grey, red); npic++) {}
                EQ(npic, 40);
                EQ(pion_ffmpeg_reader_close(r), 0);
                unlink(out);
            }
            unlink(open_mp4);

            // 8) MP4 with no edit list (`edts`) and two frames sharing a DTS (0-delta `stts` entry):
            // must copy cleanly into MP4, not be refused as `COPY_EDITS`.
            dup_dts_stts(raw40);
            h = remuxer(at(out, "dup_dts_out.mp4"), PION_FFMPEG_COPY_VIDEO);
            EQ(add(h, raw40, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            r = reader(out, 1, 0);
            CHECK(r > 0);
            npic = 0;
            for (; picture(r, rinfo, &grey, red); npic++) {}
            EQ(npic, 40);
            EQ(pion_ffmpeg_reader_close(r), 0);
            unlink(out);
            unlink(raw40);
        }
    }
    unlink(v);
    unlink(edits);
}

// Decodes every keyframe of an MPEG-TS file of one stream `ticks` (of 90 kHz) later, by its own account.
static void late_keys(const char *path, int64_t ticks) {
    int64_t len = 0;
    int n = 0;
    uint8_t *data = slurp(path, &len);
    for (uint8_t *p = data; p + 188 <= data + len; p += 188) {
        const uint8_t *pes = p + 5 + p[4];
        if ((p[1] & 0x40) == 0 || (p[3] & 0x20) == 0 || p[4] == 0 || (p[5] & 0x40) == 0 || memcmp(pes, "\0\0\1\xe0", 4) != 0) {
            continue; // does not begin a picture that can be jumped to
        }
        CHECK(pes[7] >> 6 == 3); // both times are given
        uint8_t *t = p + (pes - p) + 14;
        int64_t dts = (int64_t)(t[0] >> 1 & 7) << 30 | t[1] << 22 | (t[2] >> 1) << 15 | t[3] << 7 | t[4] >> 1;
        dts += ticks;
        t[0] = (uint8_t)((t[0] & 0xf1) | (dts >> 30 & 7) << 1);
        t[1] = (uint8_t)(dts >> 22);
        t[2] = (uint8_t)((dts >> 15 & 127) << 1 | 1);
        t[3] = (uint8_t)(dts >> 7);
        t[4] = (uint8_t)((dts & 127) << 1 | 1);
        n++;
    }
    CHECK(n > 2);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(data, 1, (size_t)len, f) == (size_t)len);
    CHECK(fclose(f) == 0);
    free(data);
}

// Of two MPEG-TS files with the same packets, `a` up to the picture `n` (from 1) and `b` from there on.
static void join_ts_at(const char *a, const char *b, int n, const char *path) {
    FILE *from[2] = {fopen(a, "rb"), fopen(b, "rb")}, *out = fopen(path, "wb");
    CHECK(from[0] != NULL && from[1] != NULL && out != NULL);
    uint8_t p[2][188];
    while (fread(p[0], sizeof(p[0]), 1, from[0]) == 1) {
        CHECK(fread(p[1], sizeof(p[1]), 1, from[1]) == 1 && memcmp(p[0], p[1], 3) == 0);
        n -= (AV_RB16(p[0] + 1) & 0x5FFF) == (0x4000 | 0x100); // a picture begins: FFmpeg's first stream has this PID
        CHECK(fwrite(p[n <= 0], sizeof(p[0]), 1, out) == 1);
    }
    CHECK(n <= 0 && fclose(from[0]) == 0 && fclose(from[1]) == 0 && fclose(out) == 0);
}

// The decode times in an MPEG-TS file, as they are written there, only go forward.
static void goes_on(const char *path) {
    AVFormatContext *f = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&f, path, NULL, NULL) == 0);
    f->flags |= AVFMT_FLAG_NOFILLIN | AVFMT_FLAG_NOPARSE;
    int64_t last[2] = {INT64_MIN, INT64_MIN};
    int n = 0;
    while (av_read_frame(f, pkt) >= 0) {
        CHECK(pkt->stream_index < 2 && pkt->dts != AV_NOPTS_VALUE && pkt->dts > last[pkt->stream_index] && pkt->pts >= pkt->dts);
        last[pkt->stream_index] = pkt->dts;
        av_packet_unref(pkt);
        n++;
    }
    CHECK(n > 60);
    av_packet_free(&pkt);
    avformat_close_input(&f);
}

// A clock that is set back to before the clip began: what comes then is no part of it that was left out.
static void test_set_back(void) {
    static const char *const outs[] = {"never.mp4", "never.mkv", "never.ts"};
    char v[512], one[512], a[512], b[512], whole[512], out[512];
    int64_t actual = 0;
    make(at(v, "both.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\nqmax=4\n\0mp2\0"), 4000000);
    at(a, "a.ts");
    at(b, "b.ts");
    at(whole, "back.ts");
    for (int sound = 0; sound < 2; sound++) {
        int64_t h = remuxer(at(one, "one.ts"), sound ? PION_FFMPEG_COPY_AUDIO : PION_FFMPEG_COPY_VIDEO);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        dress(one, a, "mpegts", 0, 10000000);
        dress(one, b, "mpegts", 0, 4000000);
        concat(a, b, whole);
        for (int i = 0; i < 6; i++) { // from its beginning, and from a second on
            EQ(copy(whole, at(out, outs[i % 3]), i < 3 ? 0 : 1000000, PION_FFMPEG_UNKNOWN, &actual), AVERROR_INVALIDDATA);
            no_trace(outs[i % 3]);
        }
        // Less than a second is let pass, and loses nothing: from the beginning, from where the second part begins
        // before the clip does, and with next to nothing in front of it.
        for (int i = 0; i < 3; i++) {
            int64_t start = i == 1 ? 400000 : 0;
            EQ(copy(one, at(out, "short.mp4"), 0, i == 2 ? 40000 : 480000, &actual), 0);
            dress(out, a, "mpegts", 0, 10000000);
            dress(one, b, "mpegts", 0, i == 2 ? 9880000 : 9800000);
            concat(a, b, whole);
            if (i == 1) {
                EQ(copy(a, at(out, "short.mkv"), start, PION_FFMPEG_UNKNOWN, &actual), 0);
            }
            media_t *m = load(one), *s = load(out);
            int want = count(m, 0) + count(s, 0);
            unload(s);
            EQ(copy(whole, at(out, "short.mkv"), start, PION_FFMPEG_UNKNOWN, &actual), 0);
            s = load(out);
            EQ(count(s, 0), want);
            unload(s);
            unload(m);
            unlink(out);
            unlink(at(out, "short.mp4"));
        }
        if (!sound) { // a keyframe that is decoded late is no clock set back: the pictures of the GOP before stay out
            int n[2];
            for (int late = 0; late < 2; late++) {
                h = remuxer(at(out, "late.mkv"), PION_FFMPEG_COPY_ALL);
                EQ(add(h, one, 0, 480000, &actual), 0);
                EQ(add(h, one, 1000000, PION_FFMPEG_UNKNOWN, &actual), 0);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
                media_t *m = load(out);
                n[late] = count(m, 0);
                unload(m);
                late_keys(one, 41 * 90);
            }
            unlink(out);
            EQ(n[1], n[0]);
        }
    }
    // The same in the middle of a GOP: the same file twice, 400 ms apart, and from its fifth picture on the earlier one, which
    // is before the clip begins; from its 20th on it is not.
    EQ(copy(v, one, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    dress(one, a, "mpegts", 0, 10000000);
    dress(one, b, "mpegts", 0, 9600000);
    media_t *m = load(one);
    for (int i = 0; i < 4; i++) {
        join_ts_at(a, b, i < 2 ? 5 : 20, whole);
        EQ(copy(whole, at(out, i % 2 == 0 ? "gop.mkv" : "gop.ts"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        media_t *s = load(out);
        for (int k = 0; k < 2; k++) {
            int n = count(s, k);
            EQ(n, count(m, k));
            for (int j = 0; j < n; j++) {
                CHECK(s->p[nth(s, k, j)].sum == m->p[nth(m, k, j)].sum);
            }
        }
        unload(s);
        if (i % 2 != 0) {
            goes_on(out);
        }
        unlink(out);
    }
    unload(m);
    unlink(v);
    unlink(one);
    unlink(a);
    unlink(b);
    unlink(whole);
}

// A later clip has to start cleanly in every video, or is refused before anything is written.
static void test_two_videos(void) {
    char v[512], two[512], out[512];
    int64_t actual = 0;
    craft(at(v, "v.mp4"), at(two, "two.mkv"), MADE_H264);
    for (int k = 0; k < 3; k++) {
        int64_t h = remuxer(at(out, "never.mkv"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, two, 0, 960000, &actual), 0);
        EQ(add(h, two, k == 0 ? 0 : 500000, k == 2 ? 900000 : PION_FFMPEG_UNKNOWN, &actual), k == 0 ? 0 : PION_FFMPEG_E_JOIN_OPEN);
        EQ(pion_ffmpeg_remux_close(h), 0);
        no_trace("never.mkv");
    }
    unlink(two);
}

// What is held back until the picture ends has a limit.
// Subtitles lie in the file where they are shown, however long one of them is, and end with their clip.
enum { TIMES = 8, LENGTH = TIMES * FRAMES * 40000 };

static void make_long_of(const char *v, const char *name, char *whole) {
    int64_t actual = 0;
    int64_t h = remuxer(at(whole, name), PION_FFMPEG_COPY_ALL);
    for (int i = 0; i < TIMES; i++) {
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    }
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
}

static void make_long(char *whole) {
    char v[512];
    make_long_of(at(v, "v.mp4"), "long.mp4", whole);
}

static void test_long_subtitles(void) {
    char whole[512], subs[512], out[512];
    int64_t actual = 0, h;
    make_long(whole);

    // To the input's end, to one behind its picture but not its subtitles, to one inside, and to the end of
    // sound that goes on without a picture.
    static const int64_t ends[] = {PION_FFMPEG_UNKNOWN, 20000000, 13000000, PION_FFMPEG_UNKNOWN};
    for (int k = 3; k >= 0; k--) {
        craft(whole, at(subs, "long.mkv"), MADE_SOUND | MADE_LONG_CUES | (k == 3 ? MADE_SHORT_PICTURE : 0));
        h = remuxer(at(out, "long2.mkv"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, subs, 0, ends[k], &actual), 0);
        EQ(add(h, subs, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        int64_t length = k == 2 ? ends[k] : LENGTH; // of the first clip
        EQ(count(o, 2), 4);
        for (int i = 0; i < 4; i++) {
            int at_sub = nth(o, 2, i);
            const pkt_t *p = &o->p[at_sub];
            CHECK(near((int)p->pts, (int)((i < 2 ? 0 : length) + (i % 2 == 0 ? 1000000 : 3000000)), 130000));
            // The most that sound on the wrong side of it lies away. FFmpeg's parser gives the last picture
            // before a gap only when the next one comes, wherever it lies.
            int64_t off = 0;
            for (int j = 0; j < o->n; j++) {
                int64_t by = (j < at_sub ? 1 : -1) * (o->p[j].dts - p->pts);
                off = o->p[j].stream == 1 && by > off ? by : off;
            }
            if (off > 500000) {
                fprintf(stderr, "case %d: subtitle %d at %lld us lies %lld us off\n", k, i, (long long)p->pts, (long long)off);
                exit(1);
            }
        }
        const pkt_t *cut = &o->p[nth(o, 2, 0)];
        CHECK(near((int)(cut->pts + cut->dur), (int)length, 130000));
        CHECK(near((int)o->p[nth(o, 2, 1)].dur, 1000000, 2000));
        CHECK(near((int)o->p[nth(o, 2, 2)].dur, 24000000, 2000)); // nothing follows
        if (k != 3) {
            check_times(o, 0, 3000);
        }
        unload(o);
    }

    // Subtitles alone are trimmed too.
    static const int64_t only[] = {2};
    at(out, "long2.mkv");
    h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ONLY, only, 1, 0);
    EQ(add(h, subs, 0, 2000000, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *o = load(out);
    EQ(count(o, 0), 1);
    CHECK(near((int)(o->p[0].pts + o->p[0].dur), 2000000, 30000));
    unload(o);
    unlink(out);
    unlink(subs);
    unlink(whole);
}

// Joins `a` up to `a_end` and `next`, whose first subtitle lies at 1 s. `kept`: how long a subtitle of `a` has
// to be, 0 = `a` was over before it; `length`: of `a`.
static void join_gap(const char *a, int64_t a_end, const char *next, int sound_only, int64_t length, int64_t kept, const char *what) {
    static const int64_t only[] = {1, 2};
    char out[512];
    int64_t actual = 0;
    at(out, "gap.mkv");
    int64_t h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, sound_only ? PION_FFMPEG_COPY_ONLY : PION_FFMPEG_COPY_ALL,
                                       sound_only ? only : NULL, sound_only ? 2 : 0, 0);
    EQ(add(h, a, 0, a_end, &actual), 0);
    EQ(add(h, next, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    int32_t rc = run(h);
    EQ(pion_ffmpeg_remux_close(h), 0);
    if (rc != 0) {
        fprintf(stderr, "%s: %d\n", what, rc);
        exit(1);
    }
    media_t *o = load(out);
    int subs = (int)o->f->nb_streams - 1;
    int n = count(o, subs);
    const pkt_t *p = &o->p[nth(o, subs, 0)];
    const int second = nth(o, subs, n - 2); // it has two
    int64_t at_next = second < 0 ? PION_FFMPEG_UNKNOWN : o->p[second].pts;
    if (n != 2 + (kept > 0) || !near((int)at_next, (int)length + 1000000, 60000) || (kept > 0 && !near((int)p->dur, (int)kept, 60000))) {
        fprintf(stderr, "%s: %d subtitles, the first from %lld us for %lld us, the next clip's at %lld us\n", what, n, (long long)p->pts,
                (long long)p->dur, (long long)at_next);
        exit(1);
    }
    unload(o);
    unlink(out);
}

// A clip that ends where nothing is shown, or whose file does not say how long it is: its subtitles end with
// its picture and sound all the same.
static void test_gaps(void) {
    char whole[512], a[512], next[512];
    make_long(whole);
    static const int cues[] = {MADE_GAP_CUE, MADE_LATE_CUE};
    for (int k = 0; k < 2; k++) {
        if (!takes(PLAIN, k, 2)) {
            continue;
        }
        craft(whole, at(next, "next.mkv"), MADE_LONG_CUES);
        craft(whole, at(a, "gap_in.mkv"), MADE_GAP | cues[k]);
        join_gap(a, 10000000, next, 0, 5040000, 0, k == 0 ? "gap, early subtitle" : "gap, late subtitle");
        craft(whole, a, MADE_GAP | MADE_OVERHANG | cues[k]);
        join_gap(a, 10000000, next, 0, 11940000, k == 0 ? 4000000 : 800000, "B-frames before a gap");
        craft(whole, a, MADE_SHORT_PICTURE | MADE_LIVE | cues[k]);
        join_gap(a, PION_FFMPEG_UNKNOWN, next, 0, 2400000, 0, "no length, no end");
        join_gap(a, 12000000, next, 0, 2400000, 0, "no length, end behind the picture");
        craft(whole, next, MADE_SOUND | MADE_LONG_CUES);
        craft(whole, a, MADE_SOUND | MADE_GAP | cues[k]);
        join_gap(a, 10000000, next, 0, 5040000, 0, "gap in both");
        join_gap(a, 10000000, next, 1, 5040000, 0, "gap in the sound alone");
    }
    unlink(a);
    unlink(next);
    unlink(whole);
}

// Kinds of sound that `make_sound` puts beside the pictures of `whole`.
enum { SOUND_AAC, SOUND_HE_AAC, SOUND_OPUS, SOUND_AMR, SOUND_IMA, SOUND_PCM, SOUND_SILENCE, SOUND_FLAC, SOUND_ALAC, SOUND_VORBIS, SOUND_DTS, SOUND_KINDS };
static const char *const SOUND_FILES[][2] = {{"gs.mp4", "gs_out.mp4"}, {"gs.mp4", "gs_out.mp4"}, {"gs.mp4", "gs_out.mp4"},
                                             {"gs.3gp", "gs_out.3gp"}, {"gs.mov", "gs_out.mov"}, {"gs.mov", "gs_out.mov"},
                                             {"gs.mp4", "gs_out.mkv"}, {"gs.mp4", "gs_out.mkv"}, {"gs.mov", "gs_out.mov"}, {"gs.mp4", "gs_out.mp4"},
                                             {"gs.mp4", "gs_out.mp4"}};

// The next packet of a kind: its length in samples and its bytes. The packets of Opus and AMR vary.
static int next_sound(int kind, int i, uint8_t *to, int *size) {
    static const struct { uint8_t toc, frames; int samples; } opus[] = {
        {0x80, 0, 120}, {0x98, 0, 960}, {0x10, 0, 1920}, {0x18, 0, 2880}, {0x1B, 2, 5760}, {0x9B, 6, 5760}, {0x90, 0, 480}, {0x99, 0, 1920}};
    memset(to, 0, 8192);
    int n = i % 8;
    if (kind == SOUND_OPUS) {
        *size = (opus[n].toc & 3) == 1 ? 63 : 62; // two frames are of one size
        to[0] = opus[n].toc;
        to[1] = opus[n].frames;
        to[61] = (uint8_t)i;
        return opus[n].samples;
    } else if (kind == SOUND_AMR) { // up to 10 frames of 23.85 kbit/s
        n = n < 4 ? 10 : n;
        *size = n * 61;
        for (int k = 0; k < n; k++) {
            to[k * 61] = 0x44;
        }
        to[60] = (uint8_t)i;
        return n * 320;
    } else if (kind == SOUND_SILENCE) { // FLAC of one channel with 16 bits, down to 11 bytes
        int at = 4;
        to[0] = 0xFF;
        to[1] = 0xF8;
        to[2] = n == 3 ? 0x7A : 0xCA; // 4096 samples, by their number behind the frame's or by a code
        to[3] = 0x08;
        if (i >= 128) {
            to[at++] = (uint8_t)(0xC0 | i >> 6);
        }
        to[at++] = (uint8_t)(i < 128 ? i : 0x80 | (i & 63));
        if (n == 3) {
            to[at++] = 4095 >> 8;
            to[at++] = 4095 & 255;
        }
        to[at] = (uint8_t)av_crc(av_crc_get_table(AV_CRC_8_ATM), 0, to, (size_t)at);
        at += 4; // behind the checksum three bytes for one sample that all are like
        uint32_t crc = av_crc(av_crc_get_table(AV_CRC_16_ANSI), 0, to, (size_t)at);
        to[at++] = (uint8_t)crc; // FFmpeg's has the bytes swapped
        to[at++] = (uint8_t)(crc >> 8);
        *size = at;
        return 4096;
    }
    *size = kind == SOUND_IMA ? 16 * 34 * 2 : 4096;
    to[33] = (uint8_t)i;
    return 1024;
}

// The pictures of `whole`, and sound that has a gap of `gap` ms from 4 s on.
static void make_sound(const char *whole, const char *to, int kind, int gap) {
    static const int codecs[] = {AV_CODEC_ID_AAC, AV_CODEC_ID_AAC, AV_CODEC_ID_OPUS, AV_CODEC_ID_AMR_WB, AV_CODEC_ID_ADPCM_IMA_QT, AV_CODEC_ID_PCM_S16LE, AV_CODEC_ID_FLAC};
    static const uint8_t he_aac[] = {0x29, 0x90, 0x10}; // SBR over 48 kHz: twice the samples at twice the rate
    static const uint8_t head[] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2, 0, 0, 0x80, 0xBB, 0, 0, 0, 0, 0};
    static const uint8_t flac[34] = {0x10, 0, 0x10, 0, 0, 0, 0, 0, 0, 0, 0x0B, 0xB8, 0, 0xF0}; // 48 kHz, one channel
    static uint8_t bytes[8192];
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc(), *more = av_packet_alloc();
    CHECK(pkt != NULL && more != NULL);
    EQ(avformat_open_input(&in, whole, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0 && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    out->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    int copied = kind <= SOUND_HE_AAC || kind >= SOUND_FLAC; // the sound of `whole` itself
    for (int i = 0; i < 2; i++) {
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL);
        AVCodecParameters *par = st->codecpar;
        if (i == 0 || copied) {
            CHECK(avcodec_parameters_copy(par, in->streams[i]->codecpar) >= 0);
            par->codec_tag = 0;
            st->time_base = in->streams[i]->time_base;
        }
        const uint8_t *extra = kind == SOUND_OPUS ? head : kind == SOUND_SILENCE ? flac : he_aac;
        size_t len = kind == SOUND_OPUS ? sizeof(head) : kind == SOUND_SILENCE ? sizeof(flac) : sizeof(he_aac);
        if (i == 1 && (kind == SOUND_HE_AAC || kind == SOUND_OPUS || kind == SOUND_SILENCE)) {
            av_freep(&par->extradata);
            par->extradata = av_mallocz(len + AV_INPUT_BUFFER_PADDING_SIZE);
            CHECK(par->extradata != NULL);
            memcpy(par->extradata, extra, len);
            par->extradata_size = (int)len;
        }
        if (i == 1 && kind == SOUND_HE_AAC) {
            par->sample_rate *= 2;
            par->frame_size = 2048;
        } else if (i == 1 && !copied) {
            par->codec_type = AVMEDIA_TYPE_AUDIO;
            par->codec_id = (enum AVCodecID)codecs[kind];
            par->sample_rate = kind == SOUND_AMR ? 16000 : RATE;
            av_channel_layout_default(&par->ch_layout, kind == SOUND_AMR || kind == SOUND_SILENCE ? 1 : 2);
            par->frame_size = kind == SOUND_AMR ? 320 : kind == SOUND_IMA ? 64 : kind == SOUND_OPUS ? 960 : kind == SOUND_SILENCE ? 4096 : 0;
            par->block_align = kind == SOUND_IMA ? 68 : kind == SOUND_PCM ? 4 : 0;
            par->bits_per_coded_sample = kind == SOUND_IMA ? 4 : 16;
            st->time_base = (AVRational){1, par->sample_rate};
        }
    }
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    const AVRational ms = {1, 1000}, own = {1, kind == SOUND_AMR ? 16000 : RATE};
    int64_t from = av_rescale_q(4000, ms, own), until = av_rescale_q(4000 + gap, ms, own), now = 0;
    for (int n = 0; av_read_frame(in, pkt) >= 0;) {
        int s = pkt->stream_index;
        const AVRational tb = in->streams[s]->time_base;
        while (s == 0 && !copied && av_compare_ts(now, own, pkt->dts, tb) <= 0) { // the sound up to this picture
            int size = 0;
            int samples = next_sound(kind, n++, bytes, &size);
            if (now < from || now >= until) {
                CHECK(av_new_packet(more, size) >= 0);
                memcpy(more->data, bytes, (size_t)size);
                more->stream_index = 1;
                more->flags = AV_PKT_FLAG_KEY;
                more->pts = more->dts = av_rescale_q(now, own, out->streams[1]->time_base);
                more->duration = av_rescale_q(samples, own, out->streams[1]->time_base);
                CHECK(av_interleaved_write_frame(out, more) >= 0);
            }
            now += samples;
        }
        int64_t t = av_rescale_q(pkt->pts, tb, own);
        if (s == 0 || (copied && (t < from || t >= until))) {
            av_packet_rescale_ts(pkt, tb, out->streams[s]->time_base);
            pkt->pos = -1;
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    av_packet_free(&more);
}

// When picture `n` of those of `m` is shown.
static int64_t shown(const media_t *m, int n) {
    int all = count(m, 0);
    pkt_t *p = calloc((size_t)all + 1u, sizeof(*p));
    CHECK(p != NULL && n < all);
    for (int i = 0; i < all; i++) {
        p[i] = m->p[nth(m, 0, i)];
    }
    qsort(p, (size_t)all, sizeof(*p), by_pts);
    int64_t t = p[n].pts;
    free(p);
    return t;
}

// Copies 0 .. `end` (0: nothing) and `start` .. 14 s of `path`. All sound of a clip has to be there and to lie
// beside the pictures it lay beside: all by the same, at most half the first packet off. `longest`:
// what a packet lasts at most, whatever the file says.
static void keeps_sync(const char *path, const media_t *m, int64_t from, const char *to, int64_t end, int64_t start,
                       int64_t longest, const char *what) {
    char out[512];
    int64_t actual = 0, none = 0;
    int64_t h = remuxer(at(out, to), PION_FFMPEG_COPY_ALL);
    if (end > 0) {
        EQ(add(h, path, 0, end, &none), 0);
    }
    EQ(add(h, path, start, 14000000, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *o = load(out);
    int64_t join = shown(o, (int)(end / (1000000 / FPS)));
    int64_t by = shown(o, 0) - from, off = 0, most = 0; // from a time in `m` to the one in `o`
    if (join - shown(o, 0) - end > 200000) { // more than the sound of the first can go on
        fprintf(stderr, "%s: the next clip is %lld us late\n", what, (long long)(join - shown(o, 0) - end));
        exit(1);
    }
    int n = count(o, 1), all = count(m, 1), k = 0, second = 0;
    for (int i = 0; i < n; i++) {
        const pkt_t *p = &o->p[nth(o, 1, i)];
        // The second clip begins where its picture does, or with a packet that is on then if no other is near.
        int alone = i == 0 ? end == 0 : p->pts - o->p[nth(o, 1, i - 1)].pts > 500000;
        int begins = !second && p->pts >= join - (alone ? 130000 : 1000);
        if (begins) { // which packet is this?
            second = 1;
            by = join - from - actual;
            int best = -1;
            for (k = 0; k < all; k++) {
                const pkt_t *q = &m->p[nth(m, 1, k)];
                if (q->sum == p->sum && (best < 0 || llabs(q->pts + by - p->pts) < llabs(m->p[nth(m, 1, best)].pts + by - p->pts))) {
                    best = k;
                }
            }
            CHECK(best >= 0);
            k = best;
        }
        CHECK(k < all);
        const pkt_t *q = &m->p[nth(m, 1, k++)];
        int64_t now = p->pts - q->pts - by;
        if (begins || i == 0) {
            off = now;
            most = (p->dur < longest ? p->dur : longest) / 2 + 1100; // Matroska counts in ms
        }
        if (p->sum != q->sum || llabs(now - off) > 1100 || llabs(now) > most) {
            fprintf(stderr, "%s: the sound at %lld us is %lld us late\n", what, (long long)p->pts, (long long)now);
            exit(1);
        }
    }
    if (!second || m->p[nth(m, 1, k - 1)].pts - from < 13800000) {
        fprintf(stderr, "%s: sound is missing\n", what);
        exit(1);
    }
    unload(o);
    unlink(out);
}

// MP4 counts a gap in the sound as part of the packet before it: that must not move the sound of the next clip,
// nor count as sound at the start of one. And no packet is taken for shorter than it is.
static void test_sound_gaps(void) {
    static const char *const names[] = {"AAC", "HE-AAC", "Opus", "AMR", "IMA ADPCM", "PCM", "silent FLAC", "FLAC", "ALAC", "Vorbis", "DTS"};
    static const int64_t lasts[] = {21334, 21334, 120000, 200000, 21334, 21334, 85334, 96000, 85334, 21334, 10667}; // a packet, at most
#define SOUND_NAMES(codec) NAMES("\0\0mpeg4\0\0g=12\nbf=2\nsc_threshold=1000000000\n\0" codec "\0strict=experimental")
    char whole[512], path[512], what[64], v[512];
    make_long(whole);
    for (int kind = 0; kind < SOUND_KINDS; kind++) {
        int any_kind = 0;
        for (int g = 0; g <= (kind == SOUND_PCM ? 0 : 1); g++) {
            for (int i = 0; i < 5; i++) {
                any_kind |= takes(PLAIN, (kind * 2 + g) * 5 + i, 7);
            }
        }
        if (!any_kind) {
            continue;
        }
        int64_t longest = lasts[kind];
        if (kind >= SOUND_FLAC) {
            static const char *const encoders[] = {"flac", "alac", "vorbis", "dca"}; // a small build may lack some
            const char *encoder = encoders[kind - SOUND_FLAC];
            if (!pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1)) {
                printf("skipped: a gap in %s, no encoder\n", names[kind]);
                continue;
            }
            at(v, kind == SOUND_FLAC ? "gs_v.mkv" : "gs_v.mp4"); // FFmpeg 5.1 writes no FLAC into MP4 unless told to
            if (kind == SOUND_FLAC) {
                make_frames_wh(v, SOUND_NAMES("flac"), 1000000, FRAMES, 16, 16);
            } else if (kind == SOUND_ALAC) {
                make_frames_wh(v, SOUND_NAMES("alac"), 1000000, FRAMES, 16, 16);
            } else if (kind == SOUND_VORBIS) {
                make_frames_wh(v, SOUND_NAMES("vorbis"), 1000000, FRAMES, 16, 16);
            } else {
                make_frames_wh(v, SOUND_NAMES("dca"), 1000000, FRAMES, 16, 16);
            }
            unlink(whole);
            make_long_of(v, kind == SOUND_FLAC ? "gs_long.mkv" : "gs_long.mp4", whole);
            unlink(v);
        }
        for (int gap = 0; gap <= (kind == SOUND_PCM ? 0 : 7500); gap += 7500) { // FFmpeg reads over one in PCM
            int any_gap = 0;
            for (int i = 0; i < 5; i++) {
                any_gap |= takes(PLAIN, (kind * 2 + gap / 7500) * 5 + i, 7);
            }
            if (!any_gap) {
                continue;
            }
            make_sound(whole, at(path, SOUND_FILES[kind][0]), kind, gap);
            media_t *m = load(path);
            int64_t from = shown(m, 0);
            static const int64_t clips[][2] = {{2000000, 5000000}, {2000000, 10000000}, {6000000, 12500000}, {0, 5000000}, {0, 10000000}};
            for (int i = 0; i < 5; i++) {
                if (!takes(PLAIN, (kind * 2 + gap / 7500) * 5 + i, 7)) {
                    continue;
                }
                snprintf(what, sizeof(what), "%s, gap %d ms, 0..%d and %d..14000 ms", names[kind], gap, (int)(clips[i][0] / 1000), (int)(clips[i][1] / 1000));
                keeps_sync(path, m, from, clips[i][0] == 0 && kind != SOUND_AMR && kind != SOUND_IMA ? "gs_out.mkv" : SOUND_FILES[kind][1], clips[i][0], clips[i][1], longest, what);
            }
            unload(m);
            unlink(path);
        }
    }
    unlink(whole);
}

#if defined(__linux__)
// What this process has read from files so far; -1 where the system does not say.
static int64_t bytes_read(void) {
    long long n = -1;
    FILE *f = fopen("/proc/self/io", "r");
    if (f != NULL) {
        if (fscanf(f, "rchar: %lld", &n) != 1) {
            n = -1;
        }
        fclose(f);
    }
    return n;
}
#endif

static void *close_later(void *arg) {
    const cancel_t *x = arg;
    sleep_ms(x->rc);
    EQ(pion_ffmpeg_remux_close(x->handle), 0);
    return NULL;
}

// A video stream that never comes does not make a join read the file over and over.
static void test_no_picture(void) {
    enum { NP_TIMES = 3, NP_LEN = NP_TIMES * FRAMES * 40000 };
    char whole[512], a[512], out[512], v[512];
    int64_t len = 0, actual = 0;
    int64_t mk = remuxer(at(whole, "empty_src.mp4"), PION_FFMPEG_COPY_ALL);
    at(v, "v.mp4");
    for (int i = 0; i < NP_TIMES; i++) {
        EQ(add(mk, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    }
    EQ(run(mk), 0);
    EQ(pion_ffmpeg_remux_close(mk), 0);
    craft(whole, at(a, "empty.mkv"), MADE_SOUND | MADE_LONG_CUES | MADE_NO_PICTURE);
    for (int k = 0; k < 2; k++) {
        if (!takes(PLAIN, k, 2)) {
            continue;
        }
        uint8_t *data = slurp(a, &len);
        if (k == 1) { // it says that it is 11 days long
            static const uint8_t days[] = {0x44, 0x89, 0x88, 0x41, 0xCD, 0xCD, 0x65, 0, 0, 0, 0};
            int i = 0;
            while (i < 4096 && memcmp(data + i, days, 3) != 0) {
                i++;
            }
            CHECK(i < 4096);
            memcpy(data + i, days, sizeof(days));
            FILE *f = fopen(a, "wb");
            CHECK(f != NULL && fwrite(data, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
        }
        free(data);
        int64_t h = remuxer(at(out, "empty_out.mkv"), PION_FFMPEG_COPY_ALL);
#if defined(__linux__)
        int64_t before = bytes_read();
#endif
        EQ(add(h, a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(add(h, a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
#if defined(__linux__)
        int64_t n = bytes_read() - before;
        if (before >= 0 && getenv("PION_FFMPEG_VERBOSE") != NULL) {
            fprintf(stderr, "no picture %d: read %lld of %lld bytes\n", k, (long long)n, (long long)len);
        }
        if (before >= 0 && n > len * 8) {
            fprintf(stderr, "no picture %d: read %lld bytes to join files of %lld\n", k, (long long)n, (long long)len);
            exit(1);
        }
#endif
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        CHECK(near((int)(o->p[nth(o, 2, 0)].pts + o->p[nth(o, 2, 0)].dur), NP_LEN, 130000)); // cut where the sound ends
        unload(o);
        unlink(out);
    }
    // A `close` ends the reading too.
    for (int ms = 0; ms < 40; ms += 5) {
        if (!has_try(ms / 5)) {
            continue;
        }
        int64_t actual = 0;
        cancel_t x = {remuxer(at(out, "empty_out.mkv"), PION_FFMPEG_COPY_ALL), ms};
        EQ(add(x.handle, a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        pthread_t t;
        CHECK(pthread_create(&t, NULL, close_later, &x) == 0);
        int32_t rc = add(x.handle, a, 0, PION_FFMPEG_UNKNOWN, &actual);
        CHECK(rc == 0 || rc == PION_FFMPEG_E_BAD_HANDLE);
        pthread_join(t, NULL);
        no_trace("empty_out.mkv");
    }
    unlink(a);
    unlink(whole);
}

// Pictures decoded decades before they are shown: a MOV counting in seconds.
static void test_early_dts(void) {
    char v[512], early[512], out[512];
    AVFormatContext *in = NULL, *to = NULL;
    AVPacket *pkt = av_packet_alloc();
    AVDictionary *opts = NULL;
    int64_t actual = 0;
    CHECK(pkt != NULL);
    EQ(avformat_open_input(&in, at(v, "v.mp4"), NULL, NULL), 0);
    CHECK(avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&to, NULL, "mov", at(early, "early.mov")) >= 0);
    AVStream *st = avformat_new_stream(to, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = 0;
    CHECK(av_dict_set(&opts, "video_track_timescale", "1", 0) >= 0 && av_dict_set(&opts, "use_editlist", "0", 0) >= 0);
    CHECK(avio_open(&to->pb, early, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(to, &opts) >= 0);
    av_dict_free(&opts);
    for (int n = 0; av_read_frame(in, pkt) >= 0;) {
        if (pkt->stream_index == 0) {
            pkt->dts = n++;
            pkt->pts = pkt->dts + 2000000000;
            pkt->duration = 1;
            pkt->pos = -1;
            CHECK(av_write_frame(to, pkt) >= 0);
        }
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(to) >= 0);
    avio_closep(&to->pb);
    avformat_free_context(to);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    static const char *const outs[] = {"never.mp4", "never.mkv", "never.ts"};
    for (int i = 0; i < 3; i++) {
        EQ(copy(early, at(out, outs[i]), 0, PION_FFMPEG_UNKNOWN, &actual), AVERROR_INVALIDDATA);
        no_trace(outs[i]);
    }
    unlink(early);
}

static void test_flood(void) {
    char v[512], flood[512], out[512];
    int64_t actual = 0;
    craft(at(v, "v.mp4"), at(flood, "flood.mkv"), MADE_FLOOD);
    EQ(copy(flood, at(out, "never.mkv"), 0, 1080000, &actual), PION_FFMPEG_E_LIMIT);
    no_trace("never.mkv");
    unlink(flood);
}

// Four channels are not always the same four.
static void test_speakers(void) {
    char a[512], b[512], out[512];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, [PION_FFMPEG_WCFG_CELLS] = RATE, 4, 0}, actual = 0, len = 0;
    static uint8_t pcm[PER * 8];
    int64_t w = writer(at(a, "four.wav"), NAMES("\0\0\0\0\0pcm_s16le\0"), cfg);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_audio(w, 0, pcm, sizeof(pcm)), 0);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    uint8_t *data = slurp(a, &len);
    CHECK(len > 44 && data[40] == 0x07 && data[41] == 0x01); // front three and back centre
    static const uint8_t masks[][2] = {{0x33, 0}, {0, 0}, {0x07, 0x01}}; // front and back two; not told; the same
    for (int k = 0; k < 3; k++) {
        memcpy(data + 40, masks[k], 2);
        FILE *f = fopen(at(b, "other.wav"), "wb");
        CHECK(f != NULL && fwrite(data, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
        int64_t h = remuxer(at(out, "never.wav"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, a, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(add(h, b, 0, PION_FFMPEG_UNKNOWN, &actual), k == 0 ? PION_FFMPEG_E_JOIN_AUDIO : 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
    }
    free(data);
    unlink(a);
    unlink(b);
}

// Times no calculation may overflow with: from packet `from` on they are `far` ticks later.
static void test_copy_far_times(void) {
    static const int64_t far[] = {INT64_MAX - (INT64_C(1) << 40), INT64_MIN + (INT64_C(1) << 40), INT64_C(1) << 61, -(INT64_C(1) << 61),
                                  INT64_C(9300000000000000), INT64_C(1) << 53};
    static const char *const formats[] = {"nut", "matroska"};
    char v[512], path[512], out[512];
    at(v, "v.mp4");
    at(out, "damaged.mkv");
    int made = 0;
    for (int k = 0; k < 6 * 2 * 2; k++) {
        if (!takes(ASAN, k, 5)) {
            continue;
        }
        int from = k % 2 * 40;
        AVFormatContext *in = NULL, *to = NULL;
        AVPacket *pkt = av_packet_alloc();
        unlink(at(path, "far.bin"));
        EQ(avformat_open_input(&in, v, NULL, NULL), 0);
        CHECK(avformat_find_stream_info(in, NULL) >= 0);
        CHECK(avformat_alloc_output_context2(&to, NULL, formats[k / 2 % 2], path) >= 0);
        for (int i = 0; i < 2; i++) {
            AVStream *st = avformat_new_stream(to, NULL);
            CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[i]->codecpar) >= 0);
            st->codecpar->codec_tag = 0;
            st->time_base = in->streams[i]->time_base;
        }
        to->avoid_negative_ts = 0;
        CHECK(avio_open(&to->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(to, NULL) >= 0);
        for (int i = 0; av_read_frame(in, pkt) >= 0; i++) {
            av_packet_rescale_ts(pkt, in->streams[pkt->stream_index]->time_base, to->streams[pkt->stream_index]->time_base);
            if (i >= from) {
                pkt->pts += far[k / 4] / (k % 4 < 2 ? 4 : 1); // its muxer aborts beyond that
                pkt->dts += far[k / 4] / (k % 4 < 2 ? 4 : 1);
            }
            pkt->pos = -1;
            if (av_write_frame(to, pkt) < 0) { // FFmpeg's own limit
                av_packet_unref(pkt);
                break;
            }
            av_packet_unref(pkt);
        }
        av_write_trailer(to);
        avio_closep(&to->pb);
        avformat_free_context(to);
        avformat_close_input(&in);
        av_packet_free(&pkt);
        static const int64_t starts[] = {0, 500000, 1500000, INT64_C(1) << 58};
        for (int i = 0; i < 4; i++) {
            for (int twice = 0; twice < (i == 0 ? 2 : 1); twice++) {
                int64_t actual = 0;
                int64_t h = remuxer(out, PION_FFMPEG_COPY_ALL);
                int32_t rc = add(h, path, starts[i], i == 1 ? INT64_C(1) << 58 : PION_FFMPEG_UNKNOWN, &actual);
                if (rc == 0 && twice == 1) {
                    rc = add(h, path, 0, PION_FFMPEG_UNKNOWN, &actual);
                }
                if (rc == 0) {
                    int64_t info[3];
                    rc = pion_ffmpeg_remux_start(h);
                    do {
                        rc = rc < 0 ? rc : pion_ffmpeg_remux_step(h, 0, info);
                    } while (rc == 1);
                    made += rc == 0;
                }
                EQ(pion_ffmpeg_remux_close(h), 0);
                unlink(out);
                no_trace("damaged.mkv");
            }
            int64_t *keys = NULL;
            pion_ffmpeg_keyframes(path, (int64_t)strlen(path), NULL, 0, starts[i], PION_FFMPEG_UNKNOWN, i % 2, &keys);
            pion_ffmpeg_free(keys);
        }
    }
    CHECK(!has_all(ASAN) || made > 0); // where only some of the times are far, or all are moved together
}

// Three sound tracks beside the pictures, each with a tone of its own level, rate and channels.
enum { TRACKS = 3 };
static const int TRACK_RATE[TRACKS] = {48000, 32000, 44100};
static const int TRACK_CHANNELS[TRACKS] = {2, 1, 1};

static int16_t level(int track) { return (int16_t)(1000 * (track + 1)); }

static void make_tracks(const char *path, const char *names, int64_t names_len, int index_first) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + TRACKS * PION_FFMPEG_ACFG_CELLS] = {
        1, W, H, FPS, 1, 1000000, 1, index_first, 1, TRACKS,           // a tag of the video
        [PION_FFMPEG_WCFG_CELLS] = 48000, 2, 0, 2, 0, 32000, 1, 0, 1, 0, 44100, 1, 0, 0, 0}; // tags of each track
    static uint8_t rgba[W * H * 4];
    static int16_t pcm[PER * 2];
    int64_t w = writer(path, names, names_len, cfg);
    if (w <= 0) {
        EQ(w, 1);
    }
    for (int i = 0; i < FRAMES; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        for (int t = 0; t < TRACKS; t++) {
            int n = TRACK_RATE[t] / FPS;
            for (int k = 0; k < n * TRACK_CHANNELS[t]; k++) {
                pcm[k] = level(t);
            }
            EQ(pion_ffmpeg_writer_audio(w, t, (uint8_t *)pcm, (int64_t)n * TRACK_CHANNELS[t] * 2), 0);
        }
    }
    EQ(pion_ffmpeg_writer_audio(w, TRACKS, (uint8_t *)pcm, 2), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_writer_audio(w, -1, (uint8_t *)pcm, 2), PION_FFMPEG_E_NO_STREAM);
    EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, 2), PION_FFMPEG_E_BAD_ARG); // half a stereo sample
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

// Reads the listed tracks (stream numbers) from `from_us` on and checks that each has its own sound to the end.
static void read_tracks(const char *path, int video, const int *streams, int n, int64_t from_us) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS + TRACKS] = {video, 1, 0, 0, 0, 0, 1, 0, n}, info[9], heard[1 + TRACKS] = {0};
    for (int i = 0; i < n; i++) {
        cfg[PION_FFMPEG_RCFG_CELLS + i] = streams[i];
    }
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg), got = 0, pictures = 0;
    CHECK(r > 0);
    for (int round = 0; round < 2; round++) { // the second time after a seek from the end
        EQ(pion_ffmpeg_reader_seek(r, from_us), 0);
        memset(heard, 0, sizeof(heard));
        pictures = 0;
        uint8_t *out = NULL;
        while ((got = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
            if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                EQ(info[8], 0);
                pictures++;
            } else {
                int t = (int)info[8] - 1;
                CHECK(t >= 0 && t < TRACKS);
                EQ(info[5], TRACK_RATE[t]);
                EQ(info[6], TRACK_CHANNELS[t]);
                EQ(got, info[7] * info[6] * 2);
                if (info[1] > from_us + 100000 && info[1] < 1850000) { // AAC rings where it begins and ends
                    CHECK(near(((const int16_t *)(const void *)out)[got / 4], level(t), 300));
                }
                heard[info[8]] += info[2];
            }
            pion_ffmpeg_free(out);
        }
        EQ(got, 0);
    }
    EQ(pictures, video ? (2000000 - from_us) / 40000 : 0);
    for (int s = 1; s <= TRACKS; s++) {
        int listed = 0;
        for (int i = 0; i < n; i++) {
            listed |= streams[i] == s;
        }
        CHECK(near((int)heard[s], listed ? (int)(2000000 - from_us) : 0, listed ? 60000 : 0));
    }
    EQ(pion_ffmpeg_reader_info(r, info, (char[PION_FFMPEG_NAME_CAP]){0}), 1 + TRACKS);
    EQ(info[2], video ? 0 : -1);
    EQ(info[3], streams[0]);
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// Counts the samples of each track, brought to `rate` (0 = as they are).
static void count_samples(const char *path, int rate, int64_t *samples) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS + TRACKS] = {0, 1, 0, 0, rate, 0, 1, 0, TRACKS}, info[9];
    for (int i = 0; i < TRACKS; i++) {
        cfg[PION_FFMPEG_RCFG_CELLS + i] = i + 1;
        samples[i] = 0;
    }
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg), n;
    uint8_t *out = NULL;
    CHECK(r > 0);
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        CHECK(info[8] >= 1 && info[8] <= TRACKS);
        CHECK(info[6] == TRACK_CHANNELS[info[8] - 1] && info[5] == (rate == 0 ? TRACK_RATE[info[8] - 1] : rate));
        samples[info[8] - 1] += info[7];
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// Whether the tags of stream `index` have `key` with `value`.
static int has_tag(int64_t r, int index, const char *key, const char *value) {
    uint8_t *out = NULL;
    int64_t len = pion_ffmpeg_reader_tags(r, index, &out);
    CHECK(len >= 0 && out != NULL);
    int found = 0;
    for (const char *p = (const char *)out, *end = p + len; p < end;) {
        const char *v = p + strlen(p) + 1;
        found |= strcmp(p, key) == 0 && strcmp(v, value) == 0;
        p = v + strlen(v) + 1;
    }
    pion_ffmpeg_free(out);
    return found;
}

#define VIDEO_TAG "handler_name\0Pictures\0"
#define TRACK_TAGS(a, b, c) a "\0language\0fra\0title\0L\xC3\xA9 son\nd'abord\0" b "\0language\0ger\0" c

static void test_tracks(void) {
    char path[512];
    static const int all[] = {1, 2, 3}, two[] = {3, 1}, one[] = {2};
    make_tracks(at(path, "tracks.mkv"),
                NAMES("matroska\0\0ffv1\0bgr0\0\0" VIDEO_TAG TRACK_TAGS("pcm_s16le\0", "pcm_s16le\0", "pcm_s16le\0")), 0);
    read_tracks(path, 1, all, 3, 0);
    read_tracks(path, 0, two, 2, 1000000);
    read_tracks(path, 1, one, 1, 400000);

    // What a resampler still holds at the end goes to its own track.
    int64_t is[TRACKS], at_rate[TRACKS];
    count_samples(path, 0, is);
    count_samples(path, 22050, at_rate);
    for (int t = 0; t < TRACKS; t++) {
        CHECK(llabs(at_rate[t] - is[t] * 22050 / TRACK_RATE[t]) <= 1);
    }

    int64_t r = reader(path, 0, 0);
    CHECK(r > 0);
    CHECK(has_tag(r, 1, "language", "fra") && has_tag(r, 1, "title", "L\xC3\xA9 son\nd'abord"));
    CHECK(has_tag(r, 2, "language", "ger") && !has_tag(r, 2, "language", "fra") && !has_tag(r, 3, "language", "fra"));
    uint8_t *out = NULL;
    CHECK(pion_ffmpeg_reader_tags(r, -1, &out) > 0); // of the file: who wrote it
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_reader_tags(r, 4, &out), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_tags(r, -2, &out), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_tags(r, 0, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_reader_tags(r, 0, &out), PION_FFMPEG_E_BAD_HANDLE);

    // A tag that is no UTF-8 is read as text all the same.
    int64_t len = 0;
    uint8_t *data = slurp(path, &len);
    int64_t at_title = offset_of(data, len, "\xC3\xA9 son");
    CHECK(at_title > 0);
    data[at_title + 1] = 'x';
    int64_t none[PION_FFMPEG_RCFG_CELLS] = {0};
    r = pion_ffmpeg_reader_open_bytes(data, len, none);
    CHECK(r > 0 && has_tag(r, 1, "title", "L\xEF\xBF\xBDx son\nd'abord"));
    EQ(pion_ffmpeg_reader_close(r), 0);
    free(data);

    // Streams that are not there, not of the kind, or listed twice.
    int64_t cfg[PION_FFMPEG_RCFG_CELLS + 2] = {0, 1, 0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 4, 0};
#define OPEN() pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg)
    EQ(OPEN(), PION_FFMPEG_E_NO_STREAM);
    cfg[PION_FFMPEG_RCFG_CELLS] = 0; // the pictures
    EQ(OPEN(), PION_FFMPEG_E_NO_STREAM);
    cfg[PION_FFMPEG_RCFG_CELLS] = -1;
    EQ(OPEN(), PION_FFMPEG_E_BAD_ARG);
    cfg[PION_FFMPEG_RCFG_CELLS] = cfg[PION_FFMPEG_RCFG_CELLS + 1] = 1;
    cfg[PION_FFMPEG_RCFG_TRACKS] = 2;
    EQ(OPEN(), PION_FFMPEG_E_BAD_ARG);
    cfg[PION_FFMPEG_RCFG_TRACKS] = PION_FFMPEG_MAX_TRACKS + 1;
    EQ(OPEN(), PION_FFMPEG_E_LIMIT);
    cfg[PION_FFMPEG_RCFG_AUDIO] = cfg[PION_FFMPEG_RCFG_TRACKS] = 0;
    cfg[PION_FFMPEG_RCFG_VIDEO] = 2 + 1; // stream 1 as pictures
    EQ(OPEN(), PION_FFMPEG_E_NO_STREAM);
    cfg[PION_FFMPEG_RCFG_VIDEO] = INT64_MAX;
    EQ(OPEN(), PION_FFMPEG_E_NO_STREAM);
    cfg[PION_FFMPEG_RCFG_VIDEO] = 2 + 0;
    r = OPEN();
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
#undef OPEN

    // MP4: its options, and the index at the end or first.
    for (int first = 0; first < 2; first++) {
        make_tracks(at(path, "tracks.mp4"),
                    NAMES("\0movflags=+use_metadata_tags\nbrand=mp42\0mpeg4\0\0\0" VIDEO_TAG TRACK_TAGS(AAC, AAC, AAC)),
                    first);
        read_tracks(path, 1, all, 3, 0);
        read_tracks(path, 0, two, 2, 1000000);
        data = slurp(path, &len);
        CHECK((offset_of(data, len, "moov") < offset_of(data, len, "mdat")) == first);
        CHECK(memcmp(data + 8, "mp42", 4) == 0);
        free(data);
        r = reader(path, 0, 0);
        CHECK(r > 0 && has_tag(r, 1, "language", "fra") && has_tag(r, 2, "language", "ger"));
        CHECK(has_tag(r, 0, "handler_name", "Pictures"));
        EQ(pion_ffmpeg_reader_close(r), 0);
    }

    // What is refused leaves the file that is there alone.
    int64_t w[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 0, 1};
    int64_t before = 0, after = 0;
    data = slurp(path, &before);
    EQ(writer(path, NAMES("\0no_such=1\0mpeg4\0\0"), w), PION_FFMPEG_E_BAD_OPTION);
    CHECK(writer(path, NAMES("\0brand=mp42\nmovflags=+no_such\0mpeg4\0\0"), w) < 0);
    EQ(writer(path, NAMES("\0=1\0mpeg4\0\0"), w), PION_FFMPEG_E_BAD_ARG);
    w[PION_FFMPEG_WCFG_INDEX_FIRST] = 1;
    EQ(writer(path, NAMES("matroska\0\0mpeg4\0\0"), w), PION_FFMPEG_E_MP4_ONLY);
    w[PION_FFMPEG_WCFG_VTAGS] = 1;
    EQ(writer(path, NAMES("\0\0mpeg4\0\0\0\0value"), w), PION_FFMPEG_E_BAD_ARG); // a tag with no name
    EQ(writer(path, NAMES("\0\0mpeg4\0\0\0name"), w), PION_FFMPEG_E_BAD_ARG);      // and no value
    w[PION_FFMPEG_WCFG_VTAGS] = PION_FFMPEG_MAX_TAGS + 1;
    EQ(writer(path, NAMES("\0\0mpeg4\0\0"), w), PION_FFMPEG_E_LIMIT);
    w[PION_FFMPEG_WCFG_VTAGS] = 0;
    w[PION_FFMPEG_WCFG_TRACKS] = PION_FFMPEG_MAX_TRACKS + 1;
    EQ(writer(path, NAMES("\0\0mpeg4\0\0"), w), PION_FFMPEG_E_LIMIT);
    uint8_t *still = slurp(path, &after);
    CHECK(after == before && memcmp(data, still, (size_t)before) == 0);
    free(data);
    free(still);
}

// A small picture as a JPEG file, whose length goes to `*len`.
static uint8_t *make_jpeg(int64_t *len) {
    AVCodecContext *c = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_MJPEG));
    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(c != NULL && f != NULL && pkt != NULL);
    c->width = f->width = 48;
    c->height = f->height = 32;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    f->format = AV_PIX_FMT_YUV420P;
    c->color_range = f->color_range = AVCOL_RANGE_JPEG;
    c->time_base = (AVRational){1, 25};
    CHECK(avcodec_open2(c, NULL, NULL) >= 0 && av_frame_get_buffer(f, 0) >= 0);
    for (int p = 0; p < 3; p++) {
        memset(f->data[p], 90 + 40 * p, (size_t)f->linesize[p] * (p == 0 ? 32 : 16));
    }
    CHECK(avcodec_send_frame(c, f) >= 0 && avcodec_receive_packet(c, pkt) >= 0);
    uint8_t *data = malloc((size_t)pkt->size);
    CHECK(data != NULL);
    memcpy(data, pkt->data, (size_t)pkt->size);
    *len = pkt->size;
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&c);
    return data;
}

#define ABOUT "title\0A st\xC3\xB8ry\0artist\0Somebody\0encoder\0Mine\0Intro\0\0L\xC3\xA9 fin"
// The first one goes on behind the start of the second, and is cut there.
static const int64_t ABOUT_CELLS[] = {3, 3, 0, 900000, 500000, 1000000, 1000000, 2000000};

// Two seconds of pictures, unless `sound`, and of silence, described as above.
static int64_t described(const char *path, const char *names, int64_t names_len, int sound, const uint8_t *cover, int64_t len) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {!sound, W, H, FPS, 1, 0, 1, 0, 0, 1, [PION_FFMPEG_WCFG_CELLS] = 48000, 2, 0, 0, 0};
    int64_t w = pion_ffmpeg_writer_open(path, (int64_t)strlen(path), names, names_len, cfg, NAMES(ABOUT), ABOUT_CELLS, cover, len);
    if (w <= 0) {
        return w;
    }
    static uint8_t rgba[W * H * 4];
    static int16_t pcm[PER * 2];
    for (int i = 0; i < FRAMES; i++) {
        paint(rgba, i);
        CHECK(sound || pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1) == 1);
        EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    return pion_ffmpeg_writer_close(w);
}

// Checks what the file says of itself, and that its sound and its pictures are whole.
static void check_described(const char *path, int sound, const uint8_t *cover, int64_t len) {
    static const char *const titles[] = {"Intro", "", "L\xC3\xA9 fin"};
    static const int64_t starts[] = {0, 500000, 1000000, 2000000};
    int64_t r = reader(path, !sound, 1), got = 0, info[9], pictures = 0, heard = 0;
    CHECK(r > 0);
    CHECK(has_tag(r, -1, "title", "A st\xC3\xB8ry") || has_tag(r, -1, "TITLE", "A st\xC3\xB8ry"));
    CHECK(!has_tag(r, -1, "encoder", "Mine") && !has_tag(r, -1, "ENCODER", "Mine"));
    uint8_t *out = NULL;
    int chapters = strstr(path, ".flac") == NULL ? 3 : 0; // FFmpeg writes none there
    EQ(pion_ffmpeg_reader_chapters(r, &out), chapters);
    const char *title = (const char *)out + chapters * 16;
    for (int i = 0; i < chapters; i++, title += strlen(title) + 1) {
        int64_t at[2];
        memcpy(at, out + i * 16, sizeof(at));
        CHECK(llabs(at[0] - starts[i]) <= 25000 && llabs(at[1] - starts[i + 1]) <= 25000);
        CHECK(strcmp(title, titles[i]) == 0);
    }
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_reader_cover(r, &out), len);
    CHECK(len == 0 ? out == NULL : memcmp(out, cover, (size_t)len) == 0);
    pion_ffmpeg_free(out);
    while ((got = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        pictures += info[0] == PION_FFMPEG_KIND_VIDEO;
        heard += info[0] == PION_FFMPEG_KIND_AUDIO ? info[7] : 0;
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(pictures, sound ? 0 : FRAMES);
    CHECK(near((int)heard, FRAMES * PER, 3000));
    EQ(pion_ffmpeg_reader_close(r), 0);
}

static void test_described(void) {
    static const struct {
        const char *name, *names;
        int64_t names_len;
        int sound;
    } KINDS[] = {{"about.mp4", NAMES("\0\0mpeg4\0\0\0" AAC), 0},
                 {"about.mkv", NAMES("\0\0mpeg4\0\0\0" AAC), 0},
                 {"about.mov", NAMES("\0\0mpeg4\0\0\0" AAC), 0},
                 {"about.m4a", NAMES("\0\0\0\0\0" AAC), 1},
                 {"about.flac", NAMES("\0\0\0\0\0flac\0"), 1}};
    char path[512], out[512];
    int64_t jpeg_len = 0, actual = 0, before = 0, after = 0;
    uint8_t *jpeg = make_jpeg(&jpeg_len), *got = NULL;
    for (size_t i = 0; i < sizeof(KINDS) / sizeof(KINDS[0]); i++) {
        int sound = KINDS[i].sound;
        EQ(described(at(path, KINDS[i].name), KINDS[i].names, KINDS[i].names_len, sound, NULL, 0), 0);
        check_described(path, sound, NULL, 0);
        if (strcmp(KINDS[i].name, "about.mov") == 0) {
            EQ(described(path, KINDS[i].names, KINDS[i].names_len, sound, RED, sizeof(RED)), PION_FFMPEG_E_CONTAINER);
            continue;
        }
        EQ(described(path, KINDS[i].names, KINDS[i].names_len, sound, RED, sizeof(RED)), 0);
        check_described(path, sound, RED, sizeof(RED));
        EQ(described(path, KINDS[i].names, KINDS[i].names_len, sound, jpeg, jpeg_len), 0);
        check_described(path, sound, jpeg, jpeg_len);
        // Copied, it all goes along; and none of it when the caller says something else.
        for (int own = 0; own < 3; own++) {
            int64_t h = remuxer(at(out, i == 3 ? "copied.m4a" : i == 4 ? "copied.flac" : "copied.mkv"), PION_FFMPEG_COPY_ALL);
            static const int64_t nothing[2] = {0};
            if (own != 0) {
                EQ(own == 1 ? pion_ffmpeg_remux_describe(h, NULL, 0, nothing, NULL, 0)
                            : pion_ffmpeg_remux_describe(h, NAMES(ABOUT), ABOUT_CELLS, RED, sizeof(RED)), 0);
                EQ(pion_ffmpeg_remux_describe(h, NULL, 0, nothing, NULL, 0), PION_FFMPEG_E_STATE);
            }
            EQ(add(h, path, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(pion_ffmpeg_remux_describe(h, NULL, 0, nothing, NULL, 0), PION_FFMPEG_E_STATE);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            if (own != 1) {
                check_described(out, sound, own == 0 ? jpeg : RED, own == 0 ? jpeg_len : (int64_t)sizeof(RED));
                int64_t r = reader(out, 0, 0); // that is said of the MP4 it came from
                CHECK(i == 3 || (!has_tag(r, -1, "major_brand", "isom") && !has_tag(r, -1, "MAJOR_BRAND", "isom")));
                EQ(pion_ffmpeg_reader_close(r), 0);
                continue;
            }
            int64_t r = reader(out, 0, 0);
            CHECK(!has_tag(r, -1, "title", "A st\xC3\xB8ry") && !has_tag(r, -1, "TITLE", "A st\xC3\xB8ry"));
            EQ(pion_ffmpeg_reader_chapters(r, &got), 0);
            pion_ffmpeg_free(got);
            EQ(pion_ffmpeg_reader_cover(r, &got), 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
    }
    // From Matroska into MP4; and a cover that is asked for by its number.
    EQ(copy(at(path, "about.mkv"), at(out, "copied.mp4"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    check_described(out, 0, jpeg, jpeg_len);
    static const int64_t only[] = {0, 1, 2};
    int64_t h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ONLY, only, 3, 0);
    EQ(pion_ffmpeg_remux_describe(h, NAMES(ABOUT), ABOUT_CELLS, NULL, 0), 0);
    EQ(add(h, path, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    check_described(out, 0, jpeg, jpeg_len);

    // What is refused leaves the file that is there alone.
    uint8_t *old = slurp(at(path, "about.mp4"), &before);
#define NAMED(names, cover, len) described(path, NAMES(names "\0mpeg4\0\0\0" AAC), 0, cover, len)
    EQ(NAMED("webm\0", RED, sizeof(RED)) < 0, 1);
    EQ(NAMED("mpegts\0", RED, sizeof(RED)), PION_FFMPEG_E_CONTAINER);
    EQ(NAMED("mp4\0", RED, 0), PION_FFMPEG_E_BAD_COVER);
    EQ(NAMED("mp4\0", RED, 32), PION_FFMPEG_E_BAD_COVER);
    EQ(NAMED("mp4\0", RED + 1, sizeof(RED) - 1), PION_FFMPEG_E_BAD_COVER);
    EQ(NAMED("mp4\0", NULL, 5), PION_FFMPEG_E_BAD_ARG);
    EQ(NAMED("mp4\0", RED, PION_FFMPEG_MAX_COVER + 1), PION_FFMPEG_E_LIMIT);
    // No picture has a side of 0. A mark that stands alone in a JPEG has no length to skip.
    int64_t sof = offset_of(jpeg, jpeg_len, "\xFF\xC0\x00\x11");
    CHECK(sof > 0);
    for (int side = 0; side < 5; side++) {
        uint8_t png[sizeof(RED)], *odd = malloc((size_t)jpeg_len + 2);
        CHECK(odd != NULL);
        memcpy(png, RED, sizeof(RED));
        memcpy(odd, jpeg, (size_t)jpeg_len);
        if (side < 2) {
            memset(png + 16 + 4 * side, 0, 4);
        } else if (side < 4) {
            memset(odd + sof + 5 + 2 * (side - 2), 0, 2);
        } else {
            memcpy(odd + 2, "\xFF\x01", 2);
            memcpy(odd + 4, jpeg + 2, (size_t)jpeg_len - 2);
        }
        EQ(side < 2 ? NAMED("mp4\0", png, sizeof(png)) : described(at(out, "odd.mp4"), NAMES("mp4\0\0mpeg4\0\0\0" AAC), 0, odd, jpeg_len + (side == 4 ? 2 : 0)),
           side < 4 ? PION_FFMPEG_E_BAD_COVER : 0);
        CHECK((access(at(out, "odd.mp4"), F_OK) == 0) == (side == 4));
        free(odd);
    }
    unlink(out);
    for (int64_t n = 1; n < jpeg_len; n++) { // cut anywhere: refused, or its size was there
        if (!takes(ASAN, (int)n, 7)) {
            continue;
        }
        uint8_t *part = malloc((size_t)n);
        CHECK(part != NULL);
        memcpy(part, jpeg, (size_t)n);
        h = remuxer(at(out, "never.mp4"), PION_FFMPEG_COPY_ALL);
        int32_t rc = pion_ffmpeg_remux_describe(h, NULL, 0, (int64_t[2]){0}, part, n);
        CHECK(rc == (n < offset_of(jpeg, jpeg_len, "\xFF\xC0\x00\x11") + 9 ? PION_FFMPEG_E_BAD_COVER : 0));
        if (rc != 0 || n % 16 == 0) { // opens the film
            EQ(add(h, path, 0, PION_FFMPEG_UNKNOWN, &actual), rc == 0 ? 0 : PION_FFMPEG_E_STATE);
        }
        EQ(pion_ffmpeg_remux_close(h), 0);
        free(part);
    }
    no_trace("never.mp4");
    static const struct {
        const char *text;
        int64_t len, cells[6];
    } BAD[] = {{"a", 2, {-1, 0}},                    // fewer than none
               {"a", 2, {0, -1}},
               {"a", 2, {1, 0}},                     // a tag with no value
               {"\0b", 3, {1, 0}},                   // or no name
               {"a\0b", 3, {1, 0}},                  // text without its last NUL
               {"a", 2, {0, 1, 0, 0}},               // chapters that last no time, begin too early, late or together
               {"a", 2, {0, 1, -1, 5}},
               {"a", 2, {0, 1, 1, INT64_MAX}},
               {"a\0b", 4, {0, 2, 5, 9, 5, 9}},
               {"a\0b", 4, {0, 2, 5, 9, 4, 9}}};
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        h = remuxer(at(out, "never.mp4"), PION_FFMPEG_COPY_ALL);
        EQ(pion_ffmpeg_remux_describe(h, BAD[i].text, BAD[i].len, BAD[i].cells, NULL, 0), PION_FFMPEG_E_BAD_ARG);
        EQ(pion_ffmpeg_remux_close(h), 0);
    }
    uint8_t *still = slurp(path, &after);
    CHECK(after == before && memcmp(old, still, (size_t)before) == 0);
    free(old);
    free(still);
    free(jpeg);
    int64_t r = reader(path, 0, 0);
    EQ(pion_ffmpeg_reader_chapters(r, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_cover(r, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(pion_ffmpeg_reader_chapters(r, &got), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_cover(r, &got), PION_FFMPEG_E_BAD_HANDLE);
}

static int32_t beside(int64_t h, const char *path, int stream, int64_t offset_us) {
    return pion_ffmpeg_remux_track(h, path, (int64_t)strlen(path), NULL, 0, stream, offset_us, NULL, 0, 0);
}

typedef struct {
    int64_t bytes, first; // of the sound of all tracks, and when the first of it begins
    uint64_t sum;
    int64_t shown, from; // how many pictures, and when the first of them comes
} heard_t;

// All sound and all pictures to the end.
static heard_t all_sound(int64_t r) {
    heard_t h = {0, INT64_MAX, 0, 0, INT64_MAX};
    int64_t info[15], n = 0;
    uint8_t *out = NULL;
    while ((n = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
        if (info[0] == PION_FFMPEG_KIND_AUDIO) {
            h.bytes += n;
            h.first = info[1] < h.first ? info[1] : h.first;
            h.sum = h.sum * 31 + sum_of(out, (int)n);
        } else {
            h.from = h.shown++ == 0 ? info[1] : h.from;
        }
        pion_ffmpeg_free(out);
    }
    EQ(n, 0);
    return h;
}

// A film with its pictures or without them, and with its best track of sound (`tracks` 0), the streams 1 and 2, or 0 as well.
static int64_t film(const char *path, int pictures, int tracks) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS + 3] = {pictures, 1, 0, 0, 0, 0, 1, 0, tracks, [PION_FFMPEG_RCFG_CELLS] = 1, 2, 0};
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(r > 0);
    return r;
}

// Back at the beginning a film sounds as it did at first, without what the encoder put before it, also where the sound
// begins later than the pictures, and shows the same. Answers what comes at first. `unmet`: so many bytes an encoder put before
// a track which begins later than FFmpeg looks when it opens a file: a new reader that goes past the beginning gives them too.
static heard_t sounds_again(const char *path, int pictures, int tracks, int64_t unmet) {
    int64_t r = film(path, pictures, tracks), fresh = film(path, pictures, tracks);
    heard_t all = all_sound(r);
    for (int k = 0; k < 3; k++) { // the last time with decoders that have read nothing, which give the same samples
        if (k == 1 && !has_all(PLAIN)) {
            continue;
        }
        EQ(pion_ffmpeg_reader_seek(k < 2 ? r : fresh, 0), 0);
        heard_t again = all_sound(k < 2 ? r : fresh);
        EQ(again.bytes, all.bytes);
        EQ(again.first, all.first);
        EQ(again.shown, all.shown);
        EQ(again.from, all.from);
        CHECK(k < 2 || strstr(path, ".mkv") == NULL || again.sum == all.sum); // FFmpeg passes over the first packet of an MP4
    }
    EQ(pion_ffmpeg_reader_close(fresh), 0);
    // Elsewhere it sounds the same whether anything was read before or not: a decoder that is new leaves nothing out there.
    fresh = film(path, pictures, tracks);
    EQ(pion_ffmpeg_reader_seek(r, 1000000), 0);
    EQ(pion_ffmpeg_reader_seek(fresh, 1000000), 0);
    heard_t later = all_sound(r), other = all_sound(fresh);
    int64_t more = other.bytes - later.bytes, sooner = later.first - other.first;
    CHECK((more == 0 && sooner == 0) || (unmet > 0 && more == unmet && sooner >= 0 && sooner < 25000));
    EQ(pion_ffmpeg_reader_close(fresh), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return all;
}

// So does a track that FFmpeg meets for the first time at `to`. That is heard at a keyframe, where nothing is dropped: go to
// the next one, and then to its time.
static void sounds_from(const char *path, int tracks, int64_t to) {
    int64_t r = film(path, 1, tracks);
    all_sound(r);
    for (int k = 0; k < 2; k++) {
        int64_t fresh = film(path, 1, tracks);
        EQ(k == 0 ? pion_ffmpeg_reader_seek_keyframe(r, to) : pion_ffmpeg_reader_seek(r, to), k == 0);
        EQ(k == 0 ? pion_ffmpeg_reader_seek_keyframe(fresh, to) : pion_ffmpeg_reader_seek(fresh, to), k == 0);
        heard_t later = all_sound(r), want = all_sound(fresh);
        EQ(later.bytes, want.bytes);
        EQ(later.first, want.first);
        EQ(later.from, want.from);
        EQ(pion_ffmpeg_reader_close(fresh), 0);
        to = want.from;
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// From its first sound, at `from_us`, up to the first picture, at `until_us`, a film gives the same sound from anywhere,
// read with its pictures or without.
static void sounds_alone(const char *path, int64_t from_us, int64_t until_us, int64_t step_us) {
    int64_t with = film(path, 1, 0), without = film(path, 0, 0);
    for (int64_t at = 0; at <= until_us; at += step_us) {
        EQ(pion_ffmpeg_reader_seek(with, at), 0);
        EQ(pion_ffmpeg_reader_seek(without, at), 0);
        heard_t a = all_sound(with), b = all_sound(without);
        EQ(a.bytes, b.bytes);
        EQ(a.first, b.first);
        CHECK(a.first <= (at > from_us ? at : from_us) + 5000); // Opus leaves out a little more after a seek
    }
    EQ(pion_ffmpeg_reader_close(with), 0);
    EQ(pion_ffmpeg_reader_close(without), 0);
}

// `from` with each stream later by its own `by_us`, or without it (-1). `keys_us`, if any: until then a stream does not say
// which packets are keyframes, 0 for one that always does (before 7.1 FFmpeg says it of all sound). With `ahead_us` pictures
// lie that much earlier in the file than they come, and in Matroska each packet has a cluster of its own. With `delay` that is
// how many samples the encoder of the sound put before the beginning, as far as the file says.
static void moved(const char *from, const char *to, const int64_t *by_us, const int64_t *keys_us, int64_t ahead_us, int delay) {
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    AVDictionary *options = NULL;
    int at[4], n = 0;
    CHECK(pkt != NULL && avformat_open_input(&in, from, NULL, NULL) >= 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(in->nb_streams <= 4 && avformat_alloc_output_context2(&out, NULL, NULL, to) >= 0);
    for (unsigned i = 0; i < in->nb_streams; i++) {
        at[i] = by_us[i] < 0 ? -1 : n++;
        AVStream *st = by_us[i] < 0 ? NULL : avformat_new_stream(out, NULL);
        CHECK(by_us[i] < 0 || (st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[i]->codecpar) >= 0));
        if (st != NULL) {
            st->codecpar->codec_tag = 0;
            st->time_base = in->streams[i]->time_base;
        }
        if (st != NULL && delay > 0 && st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            st->codecpar->initial_padding = delay;
            if (st->codecpar->codec_id == AV_CODEC_ID_OPUS) {
                AV_WL16(st->codecpar->extradata + 10, delay);
            }
        }
    }
    if (ahead_us != 0 && strcmp(out->oformat->name, "matroska") == 0) {
        CHECK(av_dict_set_int(&options, "cluster_size_limit", 1, 0) >= 0);
    }
    CHECK(avio_open(&out->pb, to, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, &options) >= 0);
    EQ(av_dict_count(options), 0);
    while (av_read_frame(in, pkt) >= 0) {
        int i = pkt->stream_index;
        if (at[i] < 0) {
            av_packet_unref(pkt);
            continue;
        }
        const AVStream *st = in->streams[i];
        int64_t by = av_rescale_q(by_us[i], (AVRational){1, 1000000}, st->time_base);
        pkt->pts += by;
        pkt->dts = pkt->pts - (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ? av_rescale_q(ahead_us, (AVRational){1, 1000000}, st->time_base) : 0);
        av_packet_rescale_ts(pkt, st->time_base, out->streams[at[i]]->time_base);
        int64_t now_us = av_rescale_q(pkt->pts, out->streams[at[i]]->time_base, (AVRational){1, 1000000});
        pkt->flags &= keys_us != NULL && keys_us[i] > 0 && now_us < keys_us[i] ? ~AV_PKT_FLAG_KEY : ~0;
        pkt->stream_index = at[i];
        pkt->pos = -1;
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    av_dict_free(&options);
}

// A copy of the pictures of `pictures` and of the sound of `sounds`, each a track that begins at its own `by_us`.
static void joined(const char *to, const char *pictures, const char *const sounds[], const int64_t *by_us, int n) {
    int64_t actual = 0, h = remuxer(to, PION_FFMPEG_COPY_VIDEO);
    EQ(add(h, pictures, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    for (int i = 0; i < n; i++) {
        EQ(beside(h, sounds[i], -1, by_us[i]), 0);
    }
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
}

// `samples` of sound without pictures.
static void sound_alone(const char *path, const char *names, int64_t names_len, int samples) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    static int16_t pcm[RATE * 2];
    CHECK(samples <= RATE);
    sound(pcm, 0, samples);
    int64_t w = writer(path, names, names_len, cfg);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, samples * 4), 0);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

// The first half of an AAC frame needs the preceding one. Compare the first 10 ms after a seek with
// the same samples decoded from the beginning, even when the seek lands right on a packet boundary.
static void check_sound_overlap(const char *path, int track) {
    const int64_t at_us = 512000; // 24 frames of 1024 samples at 48 kHz
    int16_t want[2 * (RATE / 100)];
    for (int jump = 0; jump < 2; jump++) {
        int64_t cfg[PION_FFMPEG_RCFG_CELLS + 2] = {
            0, 1, [PION_FFMPEG_RCFG_TRACKS] = track + 1, [PION_FFMPEG_RCFG_CELLS] = 0, 1};
        int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg), info[16], bytes;
        CHECK(r > 0);
        if (jump) {
            EQ(pion_ffmpeg_reader_seek(r, at_us), 0);
        }
        uint8_t *out = NULL;
        while ((bytes = pion_ffmpeg_reader_next(r, &out, info)) > 0 && (info[8] != track || info[1] < at_us)) {
            CHECK(!jump || info[8] != track);
            pion_ffmpeg_free(out);
        }
        CHECK(bytes >= (int64_t)sizeof(want));
        EQ(info[1], at_us);
        if (!jump) {
            memcpy(want, out, sizeof(want));
        } else {
            const int16_t *got = (const int16_t *)out;
            int error = 0;
            for (size_t i = 0; i < sizeof(want) / sizeof(*want); i++) {
                error += abs(got[i] - want[i]);
            }
            CHECK(error < 300 * (int)(sizeof(want) / sizeof(*want)));
        }
        pion_ffmpeg_free(out);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
}

static void test_sound_overlap(void) {
    char path[512];
    sound_alone(at(path, "overlap.m4a"), NAMES("\0\0\0\0\0" AAC), RATE);
    check_sound_overlap(path, 0);
    EQ(remove(path), 0);

    // Seek by PCM, which needs no earlier samples, and listen to the AAC track beside it.
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + 2 * PION_FFMPEG_ACFG_CELLS] = {
        [PION_FFMPEG_WCFG_THREADS] = 1, [PION_FFMPEG_WCFG_TRACKS] = 2,
        [PION_FFMPEG_WCFG_CELLS] = RATE, 2, [PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = RATE, 2};
    int64_t w = writer(at(path, "beside.mov"), NAMES("\0\0\0\0\0pcm_s16le\0\0" AAC), cfg);
    CHECK(w > 0);
    int16_t pcm[2048];
    for (int i = 0; i < RATE - 1024; i += 1024) {
        sound(pcm, i, 1024);
        for (int k = 0; k < 2; k++) {
            EQ(pion_ffmpeg_writer_audio(w, k, (uint8_t *)pcm, sizeof(pcm)), 0);
        }
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    check_sound_overlap(path, 1);
    EQ(remove(path), 0);
}

// A clip of the sound alone ends with the packet that is on where it ends, also where the output's clock has each one end just
// behind the beginning of the next.
static void test_sound_end(void) {
    static const char *const outs[] = {"ends.mka", "ends.mp4", "ends.ts"};
    char sound[512], out[512];
    if (avcodec_find_encoder_by_name("opus") == NULL) {
        printf("skipped: the end of a clip of the sound alone, no encoder of Opus\n");
        return;
    }
    sound_alone(at(sound, "ends.ogg"), NAMES("\0\0\0\0\0opus\0strict=-2"), RATE); // 20 ms each, the first one from -2.5 ms on
    media_t *in = load(sound);
    for (int i = 0; i < 3; i++) {
        for (int64_t end = 100000; end < 900000; end += 77000) {
            int64_t actual = 0, h = remuxer(at(out, outs[i]), PION_FFMPEG_COPY_AUDIO);
            EQ(add(h, sound, 0, end, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            media_t *copy = load(out);
            int want = 0;
            for (int k = 0; k < count(in, 0); k++) {
                want += in->p[nth(in, 0, k)].pts - in->f->start_time < end;
            }
            if (count(copy, 0) != want) {
                fprintf(stderr, "%s up to %lld us: %d packets instead of %d\n", outs[i], (long long)end, count(copy, 0), want);
                exit(1);
            }
            unload(copy);
            unlink(out);
        }
    }
    unload(in);
    unlink(sound);
}

// 10 ms of Opus are one packet, the first and the last: what is to be left out at its end hides nothing of what lies before
// the beginning.
static void test_delay_of_one(void) {
    char path[512];
    if (avcodec_find_encoder_by_name("opus") == NULL) {
        printf("skipped: delay of one packet of Opus, no encoder\n");
        return;
    }
    for (int i = 0; i < 2; i++) {
        sound_alone(at(path, i == 0 ? "one.mkv" : "one.ogg"), NAMES("\0\0\0\0\0opus\0strict=-2\nb=12000"), RATE / 100);
        int64_t r = film(path, 0, 0);
        heard_t all = all_sound(r);
        for (int k = 0; k < 2; k++) {
            EQ(pion_ffmpeg_reader_seek(r, 0), 0);
            heard_t again = all_sound(r);
            EQ(again.first, all.first);
            // FFmpeg from 8.1 on forgets in Matroska what to leave out at the end, but only when it opens the file.
            CHECK(again.bytes == all.bytes || (i == 0 && again.bytes == RATE / 100 * 4 && all.bytes == (20 * RATE / 1000 - 120) * 4));
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(remove(path), 0);
    }
}

// What an encoder puts before the beginning may be the whole first packet. The second one then begins where the sound does, and
// nothing of it is left out: not at first, nor from the beginning again or from right behind it, also when nothing was read.
static void test_delay_of_a_packet(void) {
    static const char *const files[] = {"whole.ogg", "whole.mp4", "whole.mkv"};
    char path[512], names[1400];
    if (avcodec_find_encoder_by_name("opus") == NULL) {
        printf("skipped: delay of a whole packet of Opus, no encoder\n");
        return;
    }
    for (int i = 0; i < 3; i++) {
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        sound_alone(at(path, files[i]), NAMES("\0\0\0\0\0opus\0strict=-2\nopus_delay=2.5\nb=12000"), RATE);
        int64_t r = film(path, 0, 0);
        heard_t all = all_sound(r);
        EQ(all.bytes, RATE * 4);
        for (int k = 0; k < 4; k++) {
            int64_t fresh = film(path, 0, 0), from = k < 2 ? r : fresh;
            EQ(pion_ffmpeg_reader_seek(from, k % 2 == 0 ? 0 : 1000), 0);
            heard_t again = all_sound(from);
            EQ(again.bytes, all.bytes);
            EQ(again.first, all.first);
            EQ(pion_ffmpeg_reader_close(fresh), 0);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(remove(path), 0);
    }
    if (av_guess_format("hls", NULL, NULL) == NULL || av_find_input_format("hls") == NULL) {
        return;
    }
    // In pieces, whose places FFmpeg counts anew: the first packets of all of them lie at the same one, but only that of the
    // first piece begins the sound. What comes before it is part of the times here, as this container does not say it.
    int n = snprintf(names, sizeof(names), "hls%chls_time=0.25\nhls_segment_type=fmp4\nhls_list_size=0\nhls_segment_filename=%s%c%c%c%copus%cstrict=-2\nopus_delay=2.5", 0,
                     at(path, "whole%d.m4s"), 0, 0, 0, 0, 0);
    sound_alone(at(path, "whole.m3u8"), names, n + 1, RATE);
    int64_t r = film(path, 0, 0);
    heard_t all = all_sound(r);
    EQ(all.bytes, RATE * 4);
    EQ(all.first, 2500);
    EQ(pion_ffmpeg_reader_seek(r, 500000), 0);
    heard_t later = all_sound(r);
    // Before 8.0 FFmpeg goes too far there.
    CHECK(LIBAVFORMAT_VERSION_MAJOR < 62 || (later.first == 500000 && later.bytes == (RATE / 2 + 120) * 4));
    EQ(pion_ffmpeg_reader_close(r), 0);
    EQ(remove(path), 0);
    EQ(remove(at(path, "init.mp4")), 0);
    for (int i = 0; i < 5; i++) {
        char piece[32];
        snprintf(piece, sizeof(piece), "whole%d.m4s", i);
        remove(at(path, piece)); // four or five, by how the last packet falls
    }
}

// A picture may lie behind the first packet of such a sound, when the beginning is longer than that. Whoever has seen it and goes
// elsewhere then hears there what a new reader does: what was still to be left out is not taken off there.
static void test_delay_unspent(void) {
    char path[512], late[512];
    for (int i = 0; i < 2; i++) {
        if (i == 0) {
            make_frames_wh(at(path, "d.mkv"), NAMES("\0\0mpeg4\0\0\0" AAC), 4000000, FRAMES, 16, 16);
        } else if (avcodec_find_encoder_by_name("opus") == NULL) {
            printf("skipped: delay of Opus that is not spent, no encoder\n");
            break;
        } else {
            make_frames_wh(at(path, "d.mkv"), NAMES("\0\0mpeg4\0\0\0opus\0strict=-2\nopus_delay=2.5\nb=12000"), 4000000, FRAMES, 16, 16);
        }
        // As Apple's encoder of AAC has it, and libopus.
        moved(path, at(late, "between.mkv"), (const int64_t[]){0, i == 0 ? 10000 : 1000}, NULL, 0, i == 0 ? 2112 : 312);
        int64_t to = 1000000;
        for (int k = 0; k < 2; k++) { // to a keyframe, where nothing is dropped, and then to its time
            int64_t r = film(late, 1, 0), fresh = film(late, 1, 0), info[15];
            uint8_t *out = NULL;
            do { // before 8.1 FFmpeg leaves out nothing of AAC in Matroska, so there some of it comes first
                CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
                pion_ffmpeg_free(out);
            } while (info[0] != PION_FFMPEG_KIND_VIDEO);
            EQ(k == 0 ? pion_ffmpeg_reader_seek_keyframe(r, to) : pion_ffmpeg_reader_seek(r, to), k == 0);
            EQ(k == 0 ? pion_ffmpeg_reader_seek_keyframe(fresh, to) : pion_ffmpeg_reader_seek(fresh, to), k == 0);
            heard_t later = all_sound(r), want = all_sound(fresh);
            EQ(later.bytes, want.bytes);
            EQ(later.first, want.first);
            EQ(later.from, want.from);
            EQ(pion_ffmpeg_reader_close(fresh), 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
            to = want.from;
        }
        EQ(remove(late), 0);
        EQ(remove(path), 0);
    }
}

// Most containers are gone through by their pictures. Where these begin long after the sound, a film has all of that all the
// same when it is back at its beginning, and from anywhere before its first picture what comes there.
static void test_delay_late_pictures(void) {
    static const struct {
        const char *name, *codecs;
        int64_t codecs_len, by_us, ahead_us; // so much later than the sound, and decoded so much before they are shown
        int frames;
    } FILMS[] = {
        {"late.mkv", NAMES("\0\0mpeg4\0\0\0" AAC), 7000000, 0, 150}, // so far FFmpeg does not look when it opens a file
        {"late.mp4", NAMES("\0\0mpeg4\0\0\0" AAC), 1500000, 0, FRAMES},
        {"late.mov", NAMES("\0\0mpeg2video\0\0\0" AAC), 1500000, 40000, FRAMES},
        {"late.nut", NAMES("\0\0mpeg4\0\0\0" AAC), 1500000, 0, FRAMES},
        {"late.ts", NAMES("\0\0mpeg2video\0\0\0" AAC), 1500000, 40000, FRAMES},
        {"late.mpg", NAMES("\0\0mpeg2video\0\0\0mp2\0"), 1500000, 40000, FRAMES},
        {"late.asf", NAMES("\0\0mpeg4\0\0\0" AAC), 1500000, 0, FRAMES},
    };
    char path[512], late[512];
    for (size_t i = 0; i < sizeof(FILMS) / sizeof(FILMS[0]); i++) {
        if (!takes(PLAIN, (int)i + 1, 5)) {
            continue;
        }
        if (av_guess_format(NULL, FILMS[i].name, NULL) == NULL) {
            printf("skipped: delay with late pictures, %s, not in this build\n", FILMS[i].name);
            continue;
        }
        make_frames_wh(at(path, "d.mkv"), FILMS[i].codecs, FILMS[i].codecs_len, 4000000, FILMS[i].frames, 16, 16);
        moved(path, at(late, FILMS[i].name), (const int64_t[]){FILMS[i].by_us, 0}, NULL, FILMS[i].ahead_us, 0);
        heard_t all = sounds_again(late, 1, 0, 0);
        CHECK(all.first < 30000 && all.shown == FILMS[i].frames && all.from > FILMS[i].by_us - 100000);
        sounds_alone(late, all.first, 1200000, 400000);
        EQ(remove(late), 0);
        EQ(remove(path), 0);
    }
}

static void test_delay(void) {
    static const char *const formats[] = {"d.mkv", "d.mp4", "d.mov"};
    // Pictures (or none) and three tracks (or two): the first of them is never the one that begins first.
    static const int64_t begins[][4] = {{1000000, 500000, 0, -1}, {500000, 15000, 0, -1}, {-1, 500000, 15000, 0}};
    char path[512], late[512], all[512];
    int64_t actual = 0;
    for (int i = 0; i < 3; i++) {
        if (!takes(PLAIN, i, 3)) {
            continue;
        }
        make_frames_wh(at(path, formats[i]), NAMES("\0\0mpeg4\0\0g=12\nbf=2\nqmax=4\0" AAC), 4000000, FRAMES, 16, 16);
        EQ(sounds_again(path, 1, 0, 0).first, 0);
        EQ(sounds_again(path, 0, 0, 0).first, 0);
        EQ(remove(path), 0);
    }
    for (int i = 0; i < 2; i++) { // Opus' decoder leaves the beginning out by itself, but only once
        if (i == 0) {
            make_frames_wh(at(path, "d.mkv"), NAMES("\0\0mpeg4\0\0\0" AAC), 4000000, FRAMES, 16, 16);
        } else if (avcodec_find_encoder_by_name("opus") == NULL) {
            printf("skipped: delay of Opus, no encoder\n");
            break;
        } else {
            make_frames_wh(at(path, "d.mkv"), NAMES("\0\0mpeg4\0\0\0opus\0strict=-2\nb=12000"), 4000000, FRAMES, 16, 16);
        }
        sounds_again(path, 0, 0, 0);
        sounds_again(path, 1, 0, 0);
        if (has_all(PLAIN) || i == 0) {
            moved(path, at(late, "alone.mkv"), (const int64_t[]){500000, 0}, NULL, 0, 0);
            int64_t first = sounds_again(late, 1, 0, 0).first;
            CHECK(first < 100000);
            sounds_alone(late, first, 500000, has_all(PLAIN) ? 50000 : 125000);
            EQ(remove(late), 0);
            joined(at(late, "late.mkv"), path, (const char *const[]){path}, (const int64_t[]){500000}, 1);
            heard_t whole = sounds_again(late, 1, 0, 0);
            int64_t r = film(late, 1, 0); // the same from between the first picture and the first sound, also when nothing was read
            EQ(pion_ffmpeg_reader_seek(r, 100000), 0);
            EQ(all_sound(r).bytes, whole.bytes);
            EQ(pion_ffmpeg_reader_close(r), 0);
            first = sounds_again(late, 0, 0, 0).first;
            CHECK(first > 400000 && first < 600000);
            EQ(remove(late), 0);
        }

        joined(at(all, "all.mkv"), path, (const char *const[]){path, path, path}, (const int64_t[]){0, 0, 0}, 3);
        for (size_t k = 0; k < sizeof(begins) / sizeof(begins[0]); k++) {
            if (!takes(PLAIN, i * 3 + (int)k, 5)) {
                continue;
            }
            moved(all, at(late, "order.mkv"), begins[k], NULL, 0, 0);
            CHECK(begins[k][0] < 0 || sounds_again(late, 1, 2, 0).first < 100000);
            CHECK(sounds_again(late, 0, begins[k][0] < 0 ? 3 : 2, 0).first < 100000);
            EQ(remove(late), 0);
        }
        if (i == 1) { // so it is in Ogg, from a time as well that lies before the sound by which FFmpeg goes
            moved(all, at(late, "order.ogg"), begins[2], NULL, 0, 0);
            CHECK(sounds_again(late, 0, 3, 0).first < 100000);
            int64_t r = film(late, 0, 3);
            EQ(pion_ffmpeg_reader_seek(r, 100000), 0);
            CHECK(all_sound(r).first < 130000);
            EQ(pion_ffmpeg_reader_close(r), 0);
            EQ(remove(late), 0);
        }
        if (has_all(PLAIN) || i == 0) {
            // The first track has its first keyframe later than it begins: until then the other one is heard.
            moved(all, at(late, "order.mkv"), (const int64_t[]){0, 0, 0, -1}, (const int64_t[]){0, 300000, 0, 0}, 0, 0);
            int64_t r = film(late, 0, 2);
            EQ(pion_ffmpeg_reader_seek(r, 100000), 0);
            CHECK(all_sound(r).first < 130000);
            EQ(pion_ffmpeg_reader_close(r), 0);
            EQ(remove(late), 0);
        }
        EQ(remove(all), 0);

        // All pictures lie before the sound in the file, though that begins first: whoever leads the way there by what
        // begins first passes over them.
        if (takes(PLAIN, i, 2)) {
            moved(path, at(late, "apart.mkv"), (const int64_t[]){100000, 0}, NULL, 3000000, 0);
            CHECK(sounds_again(late, 1, 0, 0).first < 100000);
            CHECK(sounds_again(late, 0, 0, 0).first < 100000);
            EQ(remove(late), 0);

            // Pictures that do not say which are keyframes cannot be gone to, but sound can. Sound that does not say it begins
            // with the pictures, and is not lost.
            moved(path, at(late, "plain.mkv"), (const int64_t[]){500000, 0}, (const int64_t[]){INT64_MAX, 0}, 0, 0);
            CHECK(sounds_again(late, 1, 0, 0).first < 100000);
            moved(path, late, (const int64_t[]){500000, 0}, (const int64_t[]){0, INT64_MAX}, 0, 0);
            int64_t r = film(late, 1, 0);
            EQ(pion_ffmpeg_reader_seek(r, 0), 0);
            CHECK(all_sound(r).first < 600000);
            EQ(pion_ffmpeg_reader_close(r), 0);
            EQ(remove(late), 0);
        }

        // The first track begins later than FFmpeg looks when it opens a file (5 s): it does not know when.
        if (takes(PLAIN, i, 2)) {
            int64_t h = remuxer(at(all, "long.mkv"), PION_FFMPEG_COPY_ALL);
            for (int k = 0; k < 4; k++) {
                EQ(add(h, path, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            }
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            joined(late, all, (const char *const[]){path, all}, (const int64_t[]){6500000, 0}, 2);
            int64_t unmet = 4 * (i == 1 ? 120 : LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(62, 8, 102) ? 1024 : 0); // that of AAC only from 8.1 on
            CHECK(sounds_again(late, 1, 2, unmet).first < 100000);
            CHECK(sounds_again(late, 0, 2, unmet).first < 100000);
            CHECK(sounds_again(late, 1, 1, unmet).first > 6400000); // and nothing else of what is read lies before it
            sounds_from(late, 2, 7000000);
            EQ(remove(late), 0);
            EQ(remove(all), 0);
        }
        EQ(remove(path), 0);
    }
}

// The sound `stream` of `o` is that of `sound`, `offset_us` later, and ends where the picture does.
static void check_beside(const media_t *o, int stream, const media_t *sound, int64_t offset_us) {
    int first = 0, n = count(o, stream), pictures = count(o, 0);
    int64_t end = 0, zero = o->p[nth(o, 0, 0)].pts; // Matroska moves everything until nothing lies below 0
    for (int i = 0; i < pictures; i++) {
        const pkt_t *p = &o->p[nth(o, 0, i)];
        end = p->pts + 1000000 / FPS > end ? p->pts + 1000000 / FPS : end;
    }
    // Over before the beginning; without a shift nothing is, since a decoder needs what lies there to start with.
    while (offset_us < 0 && sound->p[nth(sound, 0, first + 1)].pts + offset_us <= 0) {
        first++;
    }
    CHECK(n > 0 && pictures > 0);
    for (int i = 0; i < n; i++) {
        const pkt_t *x = &sound->p[nth(sound, 0, first + i)], *y = &o->p[nth(o, stream, i)];
        CHECK(x->sum == y->sum && x->size == y->size);
        CHECK(llabs(x->pts + offset_us - (y->pts - zero)) <= 2000);
        CHECK(y->pts < end);
    }
    if (first + n < count(sound, 0)) { // cut there, and no earlier
        CHECK(o->p[nth(o, stream, n - 1)].pts + 30000 >= end);
    }
}

// A file of text, `cues[i]` = {from, to} in us, each in a cluster of its own, behind sound that begins at `sound_us`.
static void make_words(const char *path, const char *format, AVRational tb, int64_t sound_us, const int64_t (*cues)[2], int n) {
    static uint8_t pcm[PER * 2];
    AVFormatContext *to = NULL;
    AVPacket *pkt = av_packet_alloc();
    const AVRational us = {1, 1000000};
    CHECK(pkt != NULL && avformat_alloc_output_context2(&to, NULL, format, path) >= 0);
    for (int i = 0; i < 2; i++) {
        AVStream *st = avformat_new_stream(to, NULL);
        CHECK(st != NULL);
        st->codecpar->codec_type = i == 0 ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_SUBTITLE;
        st->codecpar->codec_id = i == 0 ? AV_CODEC_ID_PCM_S16LE : AV_CODEC_ID_TEXT;
        st->time_base = i == 0 ? (AVRational){1, 1000} : tb;
    }
    AVCodecParameters *par = to->streams[0]->codecpar;
    par->sample_rate = RATE;
    par->bits_per_coded_sample = 16;
    par->block_align = 2;
    av_channel_layout_default(&par->ch_layout, 1);
    to->avoid_negative_ts = 0;
    CHECK(avio_open(&to->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(to, NULL) >= 0);
    for (int i = -1; i < n; i++) {
        CHECK(av_new_packet(pkt, i < 0 ? (int)sizeof(pcm) : 5) >= 0);
        memcpy(pkt->data, i < 0 ? (const void *)pcm : "hello", (size_t)pkt->size);
        pkt->stream_index = i >= 0;
        const AVRational ticks = to->streams[i >= 0]->time_base;
        pkt->pts = pkt->dts = av_rescale_q(i < 0 ? sound_us : cues[i][0], us, ticks);
        pkt->duration = i < 0 ? av_rescale_q(PER, (AVRational){1, RATE}, ticks) : av_rescale_q(cues[i][1] - cues[i][0], us, ticks);
        pkt->flags = AV_PKT_FLAG_KEY;
        CHECK(av_write_frame(to, pkt) >= 0 && av_write_frame(to, NULL) >= 0);
        av_packet_unref(pkt);
    }
    CHECK(av_write_trailer(to) >= 0);
    avio_closep(&to->pb);
    avformat_free_context(to);
    av_packet_free(&pkt);
}

// Subtitles of another file: they begin and end with the output, whatever either file says of its length.
static void test_words(void) {
    static const int64_t early[][2] = {{1000000, 3000000}}, across[][2] = {{1000000, 3000000}, {9000000, 11000000}, {10500000, 10900000}};
    static const int64_t long_ago[][2] = {{1000000, 10000000}, {3000000, 3500000}, {12000000, 15000000}};
    static const int64_t late[][2] = {{500000, 10000000}}, far[][2] = {{1000, 2000}};
    char v[512], words[512], clip[512], out[512];
    int64_t actual = 0;
    at(v, "v.mp4");
    at(words, "words.mkv");
    at(clip, "clip.mkv");
    for (int k = 0; k < 4; k++) {
        const AVRational ms = {1, 1000};
        if (k == 0) { // over before that file's own start
            make_words(words, "matroska", ms, 10000000, early, 1);
        } else if (k == 1) { // one of them goes on behind it
            make_words(words, "matroska", ms, 10000000, across, 3);
        } else if (k == 2) { // moved to before the output's start, and one that began long ago is still on
            make_words(words, "matroska", ms, 0, long_ago, 3);
        } else { // so far before it that its own ticks cannot say so
            make_words(at(words, "words.nut"), "nut", (AVRational){1, 1000000000}, INT64_C(10000000000000000), far, 1);
        }
        int empty = k == 0 || k == 3;
        int64_t h = remuxer(at(out, empty ? "never.mkv" : "worded.mkv"), PION_FFMPEG_COPY_VIDEO);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(beside(h, words, 1, k == 2 ? -5000000 : 0), 0);
        EQ(run(h), empty ? PION_FFMPEG_E_EMPTY : 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        unlink(words);
        if (empty) {
            no_trace("never.mkv");
            continue;
        }
        media_t *o = load(out);
        EQ(count(o, 1), k == 1 ? 2 : 1);
        const pkt_t *cue = &o->p[nth(o, 1, 0)];
        CHECK(cue->pts - o->p[nth(o, 0, 0)].pts == 0);
        CHECK(near((int)cue->dur, k == 1 ? 1000000 : FRAMES * 40000, 2000));
        unload(o);
    }
    // Clips that do not say how long they are, or count subtitles of their own that are left out.
    static const struct {
        int how, clips;
        int64_t end_us;
    } CLIPS[] = {{MADE_LIVE, 1, PION_FFMPEG_UNKNOWN}, {MADE_LIVE, 1, 1000000}, {MADE_CUE, 1, PION_FFMPEG_UNKNOWN},
                 {MADE_LIVE, 2, PION_FFMPEG_UNKNOWN}, {MADE_CUE, 2, 1000000}};
    make_words(at(words, "words.mkv"), "matroska", (AVRational){1, 1000}, 0, late, 1);
    at(out, "worded.mkv");
    for (size_t k = 0; k < sizeof(CLIPS) / sizeof(CLIPS[0]); k++) {
        craft(v, clip, CLIPS[k].how);
        int64_t h = remuxer(out, PION_FFMPEG_COPY_VIDEO);
        for (int i = 0; i < CLIPS[k].clips; i++) {
            EQ(add(h, clip, 0, CLIPS[k].end_us, &actual), 0);
        }
        EQ(beside(h, words, 1, 0), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        int64_t end = 0;
        for (int i = 0; i < count(o, 0); i++) {
            int64_t shown = o->p[nth(o, 0, i)].pts + 1000000 / FPS;
            end = shown > end ? shown : end;
        }
        EQ(count(o, 1), 1);
        const pkt_t *cue = &o->p[nth(o, 1, 0)];
        if (!near((int)(cue->pts + cue->dur), (int)end, 130000)) { // up to 3 pictures may follow `end_us`
            fprintf(stderr, "clip %d: the subtitle ends at %lld us, the picture at %lld us\n", (int)k, (long long)(cue->pts + cue->dur), (long long)end);
            exit(1);
        }
        unload(o);
        unlink(clip);
    }
    unlink(words);
    unlink(out);
}

// The film `whole` as an MP4 whose sound begins at once, and lasts `sound_ms` (0: to its end), and whose pictures begin
// after 2.5 s, with the one at 600 ms. The keyframe that it needs, at 480 ms, and those behind it lie in that wait, from
// 2.38 s on, and are hidden. A second video, the last of its `streams`, begins at once as well.
static void make_sound_first(const char *whole, const char *path, int streams, int64_t sound_ms) {
    int64_t len = 0;
    dress(whole, path, "mp4", 0, 2500000);
    uint8_t *raw = slurp(path, &len);
    uint8_t *moov = find_box(raw, len, "moov"), *trak = moov;
    int64_t film = read_be32(find_box(moov, raw + len - moov, "mvhd") + 12);
    for (int i = 0, late = 1; i < streams; i++) {
        trak = find_box(trak, raw + len - trak, "trak");
        int video = late && memcmp(find_box(trak, raw + len - trak, "hdlr") + 8, "vide", 4) == 0;
        late &= !video;
        int64_t ticks = read_be32(find_box(trak, raw + len - trak, "mdhd") + 12);
        uint8_t *list = find_box(trak, raw + len - trak, "elst"); // a wait, then the whole track
        CHECK(list[0] == 0 && list[7] == 2);
        int64_t wait = read_be32(list + 8), all = read_be32(list + 20), begin = read_be32(list + 24);
        if (video) {
            write_be32(list + 20, all - 600 * film / 1000);
            write_be32(list + 24, begin + 600 * ticks / 1000);
        } else {
            write_be32(list + 8, sound_ms > 0 ? sound_ms * film / 1000 : wait);
            write_be32(list + 12, begin);
            write_be32(list + 20, all - wait);
            write_be32(list + 24, begin + wait * ticks / film);
            if (sound_ms > 0) { // one piece, and a free box in the room of the other: to FFmpeg 5.1 and 8.0 a wait at the end is sound
                write_be32(list - 8, 28);
                write_be32(list + 4, 1);
                write_be32(list + 20, 12);
                memcpy(list + 24, "free", 4);
            }
        }
    }
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(raw, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
    free(raw);
}

// Of a later clip in which its film shows no picture yet the sound is copied, and the next clip goes on behind it.
static void test_sound_first(void) {
    enum { PACKET = 24000 };
    static const char *const outs[] = {"later.mp4", "later.mkv"};
    static const int64_t parts[][2] = {{0, 2400000}, {100000, 2400000}, {0, 300000}, {0, 40000}, {100000, 300000}};
    static const int64_t cue[][2] = {{100000, 9000000}};
    static const int64_t only[] = {1, 2};
    char v[512], late[512], words[512], out[512];
    int64_t actual = 0;
    make_words(at(words, "words.mkv"), "matroska", (AVRational){1, 1000}, 0, cue, 1);
    for (int kind = 0; kind < 2; kind++) { // the hidden keyframe is one that may follow another clip, or one that may not
        make_frames(at(v, "all.mp4"), NAMES("mp4\0\0mpeg4\0\0g=12\nbf=2\nqmax=4\nsc_threshold=1000000000\n\0mp2\0"), 4000000, 90);
        if (kind == 1) {
            char both[512];
            craft(v, at(both, "both.mkv"), MADE_SOUND | MADE_H264);
            unlink(v);
            at(v, "h264.mp4");
            int64_t h = pion_ffmpeg_remux_open(v, (int64_t)strlen(v), "", 0, PION_FFMPEG_COPY_ONLY, only, 2, 0);
            EQ(add(h, both, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            // What another video of that film shows there is copied, and has to begin cleanly behind another clip.
            make_sound_first(both, at(late, "late.mp4"), 3, 0);
            for (int k = 0; k < 3; k++) {
                h = remuxer(at(out, outs[k != 0]), PION_FFMPEG_COPY_ALL);
                EQ(k == 0 ? 0 : add(h, late, 2860000, 3340000, &actual), 0);
                EQ(add(h, late, k == 2 ? 100000 : 0, k == 2 ? 600000 : 2400000, &actual), k == 2 ? PION_FFMPEG_E_JOIN_OPEN : 0);
                EQ(k == 2 ? 0 : run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
                if (k == 2) {
                    no_trace(outs[1]);
                    continue;
                }
                media_t *o = load(out);
                int shown = 0;
                for (int i = 0; i < o->n; i++) {
                    shown += o->f->streams[o->p[i].stream]->codecpar->codec_id == AV_CODEC_ID_H264;
                }
                EQ(shown, k == 0 ? 60 : 12 + 60);
                unload(o);
                unlink(out);
            }
            // An MP4 that begins there starts with that hidden keyframe of the first video, and with one of its own of the other.
            media_t *all = load(late);
            for (int hide = 0; hide < 2; hide++) {
                h = remuxer(at(out, outs[0]), PION_FFMPEG_COPY_ALL);
                EQ(pion_ffmpeg_remux_add(h, late, (int64_t)strlen(late), NULL, 0, 2400000, 3500000, hide ? PION_FFMPEG_CLIP_HIDE : 0, &actual), 0);
                EQ(actual, 2500000);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
                media_t *o = load(out);
                int shown[2] = {0, 0};
                for (int i = 0; i < o->n; i++) {
                    const pkt_t *q = &o->p[i];
                    const AVCodecParameters *par = o->f->streams[q->stream]->codecpar;
                    if (par->codec_type == AVMEDIA_TYPE_VIDEO && q->pts >= 0) { // the others are hidden
                        int same = 0;
                        for (int j = 0; j < all->n; j++) {
                            same |= all->p[j].stream == q->stream && all->p[j].sum == q->sum && near((int)(all->p[j].pts - q->pts), (int)actual, 1000);
                        }
                        CHECK(same);
                        shown[par->codec_id == AV_CODEC_ID_H264]++;
                    }
                }
                if (shown[0] != 25 || shown[1] != 25) {
                    fprintf(stderr, "hide %d: %d pictures of the first video, %d of the second\n", hide, shown[0], shown[1]);
                    exit(1);
                }
                unload(o);
                unlink(out);
            }
            unload(all);
            unlink(both);
        } else { // Another video is over before that clip, though what the film hides behind its end is not: nothing of it is there.
            char twin[512];
            craft(v, at(twin, "twin.mkv"), MADE_SOUND | MADE_TWIN);
            make_sound_first(twin, at(late, "late.mp4"), 3, 2480);
            int64_t h = remuxer(at(out, outs[0]), PION_FFMPEG_COPY_ALL);
            EQ(pion_ffmpeg_remux_add(h, late, (int64_t)strlen(late), NULL, 0, 2500000, 2540000, PION_FFMPEG_CLIP_HIDE, &actual), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            media_t *o = load(out);
            int pictures = 0;
            for (int i = 0; i < o->n; i++) {
                pictures += o->f->streams[o->p[i].stream]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
            }
            EQ(pictures, 2); // the one that the first video shows, and the keyframe that it needs
            unload(o);
            unlink(out);
            unlink(twin);
        }
        make_sound_first(v, at(late, "late.mp4"), 2, 0);
        media_t *film = load(v), *m = load(late);
        const int video = film->f->streams[0]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ? 0 : 1;
        for (int k = 0; k < 12; k++) {
            if (!takes(PLAIN, kind * 12 + k, 5)) {
                continue;
            }
            const int first = k >= 10; // it is the output's first clip
            const int64_t *part = parts[first ? k - 7 : k / 2], start = part[0], end = part[1];
            int64_t starts[3] = {0, -1, -1};
            int64_t h = remuxer(at(out, outs[first ? 0 : k % 2]), PION_FFMPEG_COPY_ALL);
            EQ(first ? 0 : add(h, v, 0, 480000, &starts[0]), 0);
            EQ(add(h, late, start, end, &starts[1]), 0);
            EQ(add(h, v, 0, 480000, &starts[2]), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            CHECK(starts[0] == 0 && starts[1] == start && starts[2] == 0);
            media_t *o = load(out);
            const int n = count(o, video) / (first ? 1 : 2);
            CHECK(n >= 12 && count(o, video) == (first ? n : 2 * n));
            for (int i = 0; i < count(o, video); i++) {
                EQ(o->p[nth(o, video, i)].sum, film->p[nth(film, video, i % n)].sum);
            }
            int64_t shown = first ? 0 : o->p[nth(o, video, 0)].pts + n * 40000, next = o->p[nth(o, video, first ? 0 : n)].pts;
            if (!near((int)(next - shown), (int)(end - start), PACKET)) {
                fprintf(stderr, "kind %d, join %d: the next clip begins after %lld us\n", kind, k, (long long)(next - shown));
                exit(1);
            }
            int same = 0;
            for (int i = 0, j = 0; j < count(o, !video); j++) { // its own sound lies there, moved by half a packet at most
                const pkt_t *q = &o->p[nth(o, !video, j)];
                if (q->pts >= shown + PACKET / 2 && q->pts < next - PACKET / 2) {
                    while (m->p[nth(m, !video, i)].pts < start + q->pts - shown - PACKET / 2 - 1000) {
                        i++;
                    }
                    EQ(q->sum, m->p[nth(m, !video, i)].sum);
                    same++;
                }
            }
            CHECK(same > 0);
            check_times(o, !video, 3000);
            unload(o);
            unlink(out);
        }
        for (int k = 0; k < 5; k++) { // without sound there is nothing to copy, nor as the first clip where nothing can be hidden
            const int64_t *part = parts[k < 2 ? 0 : 4];
            int64_t h = remuxer(at(out, outs[k == 4 ? 1 : k % 2]), k == 4 ? PION_FFMPEG_COPY_ALL : PION_FFMPEG_COPY_VIDEO);
            EQ(k == 4 ? 0 : add(h, v, 0, 480000, &actual), 0);
            EQ(add(h, late, part[0], part[1], &actual), PION_FFMPEG_E_EMPTY);
            EQ(pion_ffmpeg_remux_close(h), 0);
            no_trace(outs[k == 4 ? 1 : k % 2]);
        }
        unload(film);
        unload(m);
        unlink(late);
        // Such a clip ends with its sound, and subtitles with it, wherever the hidden pictures lie, but never behind its end.
        make_sound_first(v, late, 2, 1000);
        for (int k = 0; k < 2; k++) {
            const int64_t end = k == 0 ? 2400000 : 40000; // within a packet
            int64_t h = remuxer(at(out, outs[1]), PION_FFMPEG_COPY_ALL);
            EQ(add(h, v, 0, 480000, &actual), 0);
            EQ(add(h, late, 0, end, &actual), 0);
            EQ(beside(h, words, 1, 0), 0);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
            media_t *o = load(out);
            EQ(count(o, 2), 1);
            const int64_t over = o->p[nth(o, 2, 0)].dur - 380000; // of the clip, before which the subtitle began
            if (k == 0 ? !near((int)over, 1000000 + PACKET / 2, PACKET / 2 + 1000) : !near((int)over, (int)end, 1000)) {
                fprintf(stderr, "kind %d, end %d: the subtitle ends %lld us into the clip\n", kind, k, (long long)over);
                exit(1);
            }
            unload(o);
            unlink(out);
        }
        unlink(v);
        unlink(late);
    }
    unlink(words);
}

// Streams of other files beside the clips.
static void test_beside(void) {
    static const char *const outs[] = {"beside.mp4", "beside.mkv", "beside.mov"};
    static const int64_t offsets[] = {0, 500000, -310000};
    char v[512], sound[512], out[512], subs[512];
    int64_t actual = 0, len = 0;
    at(v, "v.mp4");
    int64_t h = remuxer(at(sound, "sound.mka"), PION_FFMPEG_COPY_AUDIO);
    EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *s = load(sound), *whole = load(v);
    int64_t begin = s->f->start_time == AV_NOPTS_VALUE ? 0 : s->f->start_time;
    for (int i = 0; i < s->n; i++) {
        s->p[i].pts -= begin;
    }
    for (int i = 0; i < 9; i++) { // in place of the clip's own sound
        h = remuxer(at(out, outs[i % 3]), PION_FFMPEG_COPY_VIDEO);
        EQ(beside(h, sound, -1, offsets[i / 3]), PION_FFMPEG_E_STATE);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(beside(h, sound, -1, offsets[i / 3]), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        EQ(o->f->nb_streams, 2);
        EQ(count(o, 0), count(whole, 0));
        CHECK((o->f->streams[1]->disposition & AV_DISPOSITION_DEFAULT) != 0);
        check_beside(o, 1, s, offsets[i / 3]);
        unload(o);
    }
    // Beside the clips' own, across a join, from memory, with tags, and a shorter picture than sound.
    uint8_t *data = slurp(sound, &len);
    for (int two = 0; two < 2; two++) {
        h = remuxer(at(out, "beside.mkv"), PION_FFMPEG_COPY_ALL);
        EQ(add(h, v, 0, 480000, &actual), 0);
        if (two) {
            EQ(add(h, v, 960000, 1440000, &actual), 0);
        }
        EQ(pion_ffmpeg_remux_track(h, NULL, 0, data, len, 0, 0, NAMES("language\0ger"), 1), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        media_t *o = load(out);
        EQ(o->f->nb_streams, 3);
        CHECK((o->f->streams[1]->disposition & AV_DISPOSITION_DEFAULT) != 0);
        CHECK((o->f->streams[2]->disposition & AV_DISPOSITION_DEFAULT) == 0);
        check_beside(o, 2, s, 0);
        unload(o);
        int64_t r = reader(out, 0, 0);
        CHECK(has_tag(r, 2, "language", "ger") && !has_tag(r, 1, "language", "ger"));
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    free(data);
    // Subtitles; and the output takes the place of the file a track comes from.
    craft(v, at(subs, "subs.mkv"), MADE_SOUND | MADE_CUE);
    h = remuxer(subs, PION_FFMPEG_COPY_VIDEO);
    EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(beside(h, subs, 2, 0), 0);
    EQ(run(h), 0);
    EQ(pion_ffmpeg_remux_close(h), 0);
    media_t *o = load(subs);
    EQ(o->f->nb_streams, 2);
    EQ(o->f->streams[1]->codecpar->codec_type, AVMEDIA_TYPE_SUBTITLE);
    EQ(count(o, 1), 1);
    const pkt_t *cue = &o->p[nth(o, 1, 0)];
    CHECK(llabs(cue->pts - 480000) <= 25000); // that file starts a packet of sound before its picture
    CHECK(llabs(cue->pts + cue->dur - FRAMES * 40000) <= 2000); // cut with the clip
    unload(o);
    // What does not go.
    static const struct {
        int stream;
        int64_t offset_us;
        int32_t want;
    } BAD[] = {{0, 0, PION_FFMPEG_E_NO_STREAM}, {9, 0, PION_FFMPEG_E_NO_STREAM}, {-2, 0, PION_FFMPEG_E_BAD_ARG},
               {1, INT64_MAX, PION_FFMPEG_E_BAD_ARG}, {1, INT64_MIN, PION_FFMPEG_E_BAD_ARG}};
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) {
        h = remuxer(at(out, "never.mp4"), PION_FFMPEG_COPY_VIDEO);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(beside(h, v, BAD[i].stream, BAD[i].offset_us), BAD[i].want);
        EQ(pion_ffmpeg_remux_close(h), 0);
        no_trace("never.mp4");
    }
    for (int i = 0; i < 2; i++) { // all of it before the output's beginning, or behind its end
        h = remuxer(at(out, "never.mp4"), PION_FFMPEG_COPY_VIDEO);
        EQ(add(h, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(beside(h, sound, -1, i == 0 ? -60000000 : 60000000), 0);
        EQ(run(h), PION_FFMPEG_E_EMPTY);
        EQ(pion_ffmpeg_remux_close(h), 0);
        no_trace("never.mp4");
    }
    unload(s);
    unload(whole);
    unlink(sound);
    unlink(subs);
    for (int i = 0; i < 3; i++) {
        unlink(at(out, outs[i]));
    }
}

typedef struct said {
    int64_t start, end;
    const char *text, *styled;
} said_t;

static int64_t read_cues_of(const char *path, int stream, said_t *cues, int cap, uint8_t **data) {
    int64_t n = pion_ffmpeg_subtitles(path, (int64_t)strlen(path), NULL, 0, stream, data);
    if (n < 0) {
        return n;
    }
    CHECK(n <= cap);
    const char *text = (const char *)*data + n * 16;
    for (int64_t i = 0; i < n; i++) {
        memcpy(&cues[i], *data + i * 16, 16);
        cues[i].text = text;
        cues[i].styled = text += strlen(text) + 1;
        text += strlen(text) + 1;
    }
    return n;
}

static int g_fps = FPS;

static int64_t cues_writer(const char *path, const char *encoder, const said_t *cues, int n, int streams, int video) {
    static char names[1 << 16];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + 4 * (PION_FFMPEG_SCFG_CELLS + 64)] = {video, W, H, g_fps, 1, 0, 1};
    if (!video) {
        cfg[1] = cfg[2] = cfg[3] = cfg[4] = 0;
    }
    cfg[PION_FFMPEG_WCFG_SUBTITLES] = streams;
    int64_t len = 5, *at = cfg + PION_FFMPEG_WCFG_CELLS;
    memset(names, 0, 5);
    for (int s = 0; s < streams; s++) {
        len += snprintf(names + len, sizeof(names) - (size_t)len, "%s%clanguage%c%s", encoder, 0, 0, s == 0 ? "ger" : "fra") + 1;
        *at++ = 1;
        *at++ = n;
        for (int i = 0; i < n; i++) {
            len += snprintf(names + len, sizeof(names) - (size_t)len, "%s%c%s", cues[i].text, 0, cues[i].styled) + 1;
            *at++ = cues[i].start;
            *at++ = cues[i].end;
        }
    }
    return writer(path, names, len, cfg);
}

// A small build of FFmpeg may be without subtitles.
static int no_cues(void) { return !pion_ffmpeg_has_codec("webvtt", 6, 1) || !pion_ffmpeg_has_codec("mov_text", 8, 1); }

// What goes into a file of cues comes out again, whatever characters it has.
static void test_cues(void) {
    static const said_t in[] = {
        {9000000, 9500000, "last, given first", ""},
        {500000, 1200000, "Hello\nworld", ""},
        {1500000, 2000000, "Hi there", "{\\i1}Hi{\\i0} there"},
        {2000000, 2500000, "new text", "{\\b1}old text"},
        {2500000, 3000000, "a & b, 1 < 2 > 0 &amp; --> x", ""},
        {3000000, 3500000, "{x} C:\\new\\Nor \\h {\\i1}no code", ""},
        {3500000, 4000000, "\xC3\xBC \xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x8E\xAC", ""},
        {4000000, 4500000, " \n", ""},
        {5000000, 7000000, "long", "{\\b1}long"},
        {6000000, 8000000, "over it", ""},
        {8000000, 8400000, "one\r\n\r\ntwo", ""},
    };
    enum { N = sizeof(in) / sizeof(in[0]) };
    static const char *const files[] = {"c.srt", "c.vtt", "c.ass", "c.mkv", "c.mp4", "c.webm", "c.mov"};
    char path[512];
    if (no_cues()) {
        puts("skipped: subtitles, no encoders");
        return;
    }
    for (int f = 0; f < 7; f++) {
        int64_t w = cues_writer(at(path, files[f]), f == 3 ? "ass" : "", in, N, 1, 0);
        if (w <= 0) {
            printf("%s: %" PRId64 "\n", files[f], w);
        }
        CHECK(w > 0);
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        said_t out[32];
        uint8_t *data = NULL;
        int mp4 = f == 4 || f == 6, gaps = f == 2 || f == 3 || mp4; // may have empty lines
        int64_t n = read_cues_of(path, f % 2 == 0 ? -1 : 0, out, 32, &data);
        EQ(n, mp4 ? 11 : 10);
        static const said_t apart[3] = {{5000000, 6000000, "long", "+"}, {6000000, 7000000, "long\nover it", "+"}, {7000000, 8000000, "over it", ""}};
        for (int i = 0, k = 1; i < n; i++) {
            said_t want = mp4 && i >= 6 && i < 9 ? apart[i - 6] : in[k];
            if (!(mp4 && (i == 6 || i == 7))) { // three of two
                k = k == 6 ? 8 : k == N - 1 ? 0 : k + (mp4 && i == 8 ? 2 : 1); // the empty one is left out
            }
            if (want.start == 8000000) {
                want.text = gaps ? "one\n\ntwo" : "one\ntwo";
            }
            int styled = want.start == 1500000 || strcmp(want.styled, "+") == 0 || want.start == 5000000;
            if (out[i].start != want.start || out[i].end != want.end || strcmp(out[i].text, want.text) != 0 ||
                (out[i].styled[0] != 0) != styled) {
                printf("%s %d: %" PRId64 " %" PRId64 " [%s] [%s], want %" PRId64 " %" PRId64 " [%s]\n", files[f], i, out[i].start,
                       out[i].end, out[i].text, out[i].styled, want.start, want.end, want.text);
                CHECK(0);
            }
            CHECK(want.start != 1500000 || strstr(out[i].styled, "{\\i1}Hi{\\") != NULL);
        }
        pion_ffmpeg_free(data);
    }
    // What is refused leaves no file.
    remove(at(path, "no.ts"));
    EQ(cues_writer(path, "", in, N, 1, 0), PION_FFMPEG_E_CONTAINER);
    CHECK(access(path, F_OK) != 0);
    remove(at(path, "no.srt"));
    EQ(cues_writer(path, "", in, N, 2, 0), PION_FFMPEG_E_CONTAINER);
    EQ(cues_writer(path, "", in, N, 1, 1), PION_FFMPEG_E_NO_CODEC); // it has no usual one for the pictures
    EQ(cues_writer(path, "aac", in, N, 1, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(cues_writer(path, "dvbsub", in, N, 1, 0), pion_ffmpeg_has_codec("dvbsub", 6, 1) ? PION_FFMPEG_E_BAD_ARG : PION_FFMPEG_E_NO_CODEC);
    EQ(cues_writer(path, "nosuch", in, N, 1, 0), PION_FFMPEG_E_NO_CODEC);
    static const said_t bad[] = {{-1, 5, "x", ""}, {5, 5, "x", ""}, {6, 5, "x", ""}, {0, INT64_MAX, "x", ""}};
    for (int i = 0; i < 4; i++) {
        EQ(cues_writer(path, "", &bad[i], 1, 1, 0), PION_FFMPEG_E_BAD_ARG);
    }
    CHECK(access(path, F_OK) != 0);
}

// Lines of spaces, braces behind backslashes and styles that end stay what they are.
static void test_cues_kept(void) {
    static const struct {
        const char *files, *text, *styled, *want, *style; // `want` NULL: the text
    } KEPT[] = {
        {"srt mkv", "a\n \t\nb", "", "a\nb", ""}, // such a line would end the cue
        {"srt mkv", " \n\t\na\n  \n \nb\n ", "", "a\nb", ""},
        {"srt mkv", "a\n \nb", "{\\i1}a{\\i0}\\N{\\fad(9,9)} \\Nb", "a\nb", NULL},
        {"vtt ass mp4", "a\n \nb", "", NULL, ""},
        {"srt mkv vtt ass mp4", "\\{hello\\} \\} \\\\} {\\} \\", "", NULL, ""},
        {"srt mkv vtt mp4", "a b c", "{\\i1}a\\hb{\\i0} c", "a\xC2\xA0" "b c", NULL}, // only a script has a code for it
        {"ass", "a b c", "{\\i1}a\\hb{\\i0} c", NULL, "{\\i1}a\\hb{\\i0} c"},
        {"mp4", "A\nB C", "{\\b1\\i1\\u1\\fs30\\fnCourier\\c&H0000FF&\\1a&H80&}A\\NB{\\rDefault} C", NULL, "+C"},
        {"mp4", "A\nB C", "{\\i1}A{\\r\\b1}\\NB{\\r} C", NULL, "{\\i1}A{\\r}{\\b1}\\NB{\\r} C"},
    };
    char path[512], name[16];
    if (no_cues()) {
        return;
    }
    for (size_t k = 0; k < sizeof(KEPT) / sizeof(KEPT[0]); k++) {
        const char *want = KEPT[k].want != NULL ? KEPT[k].want : KEPT[k].text, *style = KEPT[k].style;
        for (const char *f = KEPT[k].files; *f != 0; f += strcspn(f, " "), f += *f == ' ') {
            snprintf(name, sizeof(name), "kept.%.*s", (int)strcspn(f, " "), f);
            const said_t in = {1000000, 2000000, KEPT[k].text, KEPT[k].styled};
            int64_t w = cues_writer(at(path, name), "", &in, 1, 1, 0);
            CHECK(w > 0);
            EQ(pion_ffmpeg_writer_finish(w), 0);
            EQ(pion_ffmpeg_writer_close(w), 0);
            said_t out[2];
            uint8_t *data = NULL;
            int64_t n = read_cues_of(path, -1, out, 2, &data);
            const char *end = n == 1 ? strstr(out[0].styled, "{\\r}") : NULL;
            int same = style == NULL || n != 1 || (style[0] == '+' ? end != NULL && strcmp(end, "{\\r} C") == 0 : strcmp(out[0].styled, style) == 0);
            if (n != 1 || strcmp(out[0].text, want) != 0 || !same) {
                printf("%s %d: %d [%s] [%s], want [%s] [%s]\n", name, (int)k, (int)n, n > 0 ? out[0].text : "", n > 0 ? out[0].styled : "",
                       want, style == NULL ? "any" : style);
                CHECK(0);
            }
            pion_ffmpeg_free(data);
            unlink(path);
        }
    }
    // Cues that overlap in an MP4 keep their styles to themselves, also when they are read and written once more.
    static const said_t over[] = {{0, 5000000, "A", "{\\i1}A"}, {1000000, 4000000, "B", ""}, {2000000, 3000000, "C", "{\\b1}C"}};
    static const char *const LOOKS[] = {"{\\i1}A", "{\\i1}A{\\r}\\NB", "{\\i1}A{\\r}\\NB\\N{\\b1}C", "{\\i1}A{\\r}\\NB", "{\\i1}A"};
    said_t out[5];
    uint8_t *data = NULL;
    for (int again = 0; again < 2; again++) {
        int64_t w = cues_writer(at(path, again ? "over2.mp4" : "over.mp4"), "", again ? out : over, again ? 5 : 3, 1, 0);
        CHECK(w > 0);
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        pion_ffmpeg_free(data);
        EQ(read_cues_of(path, -1, out, 5, &data), 5);
        for (int i = 0; i < 5; i++) {
            if (strcmp(out[i].styled, LOOKS[i]) != 0) {
                printf("%d, %d: [%s], want [%s]\n", again, i, out[i].styled, LOOKS[i]);
                CHECK(0);
            }
        }
    }
    pion_ffmpeg_free(data);
    unlink(at(path, "over.mp4"));
    unlink(at(path, "over2.mp4"));
    // A drawing is no text, whatever number says that it is one.
    static const char drawn[] =
        "[Script Info]\nScriptType: v4.00+\n\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,{\\p2147483648}m 0 0{\\p00}x{\\p099999999999999999999}m 1 1{\\p0}y\n";
    said_t cue;
    int64_t n = pion_ffmpeg_subtitles(NULL, 0, (const uint8_t *)drawn, sizeof(drawn) - 1, -1, &data);
    EQ(n, 1);
    cue.text = (const char *)data + 16;
    CHECK(strcmp(cue.text, "xy") == 0);
    pion_ffmpeg_free(data);
    // Subtitles alone, and none of them shows anything: no file. Beside a picture they may be empty.
    static const char *const files[] = {"none.srt", "none.vtt", "none.ass", "none.mkv", "none.mp4"};
    static const said_t blank = {0, 1000000, " \n", ""};
    for (int f = 0; f < 5; f++) {
        EQ(cues_writer(at(path, files[f]), "", &blank, f % 2, 1 + (f == 3), 0), PION_FFMPEG_E_EMPTY);
        CHECK(access(path, F_OK) != 0);
    }
    static uint8_t rgba[W * H * 4];
    int64_t w = cues_writer(at(path, "none.mkv"), "", &blank, 0, 1, 1);
    CHECK(w > 0);
    EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(read_cues_of(path, -1, out, 5, &data), 0);
    pion_ffmpeg_free(data);
    unlink(path);
}

// Cues that began before their file does, and those that do not say how long they are.
static void test_cue_times(void) {
    static const int64_t early[][2] = {{1000000, 3000000}, {2000000, 5000000}, {3000000, 7000000}, {6000000, 8000000}};
    static const int64_t open[][2] = {{1000000, 1000000}, {1000000, 1000000}, {3000000, 3000000}, {4000000, 6000000}, {8000000, 8000000}, {8000000, 8000000}};
    static const int64_t both[][2] = {{1000000, 1000000}, {2000000, 2000000}, {6000000, 7000000}};
    static const struct {
        const int64_t (*cues)[2];
        int n;
        int64_t sound_us;
        int left;
        int64_t want[6][2];
    } CASES[] = {
        {early, 4, 5000000, 2, {{0, 2000000}, {1000000, 3000000}}},
        {open, 6, 0, 6, {{1000000, 3000000}, {1000000, 3000000}, {3000000, 4000000}, {4000000, 6000000}, {8000000, 13000000}, {8000000, 13000000}}},
        {both, 3, 5000000, 2, {{0, 1000000}, {1000000, 2000000}}},
    };
    char path[512];
    if (no_cues()) {
        return;
    }
    for (size_t k = 0; k < sizeof(CASES) / sizeof(CASES[0]); k++) {
        make_words(at(path, "times.mkv"), "matroska", (AVRational){1, 1000}, CASES[k].sound_us, CASES[k].cues, CASES[k].n);
        said_t out[6];
        uint8_t *data = NULL;
        EQ(read_cues_of(path, -1, out, 6, &data), CASES[k].left);
        for (int i = 0; i < CASES[k].left; i++) {
            if (out[i].start != CASES[k].want[i][0] || out[i].end != CASES[k].want[i][1]) {
                printf("%d, %d: %" PRId64 " %" PRId64 "\n", (int)k, i, out[i].start, out[i].end);
                CHECK(0);
            }
            CHECK(strcmp(out[i].text, "hello") == 0);
        }
        int64_t w = cues_writer(at(path, "again.srt"), "", out, CASES[k].left, 1, 0); // what was read can be written
        CHECK(w > 0);
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        pion_ffmpeg_free(data);
        unlink(path);
        unlink(at(path, "times.mkv"));
    }
    // `fix_duration` (`-fix_sub_duration`): clamps overlapping cue end times to the next strictly later cue's start,
    // keeping simultaneous cues together and leaving non-overlapping cues intact.
    static const int64_t overlap[][2] = {
        {1000000, 5000000}, {1000000, 5000000}, {2500000, 6000000}, {4000000, 4500000}, {5000000, 7000000},
    };
    static const int64_t fixed[][2] = {
        {1000000, 2500000}, {1000000, 2500000}, {2500000, 4000000}, {4000000, 4500000}, {5000000, 7000000},
    };
    make_words(at(path, "overlap.mkv"), "matroska", (AVRational){1, 1000}, 0, overlap, 5);
    uint8_t *raw = NULL;
    EQ(pion_ffmpeg_subtitles_ex(path, (int64_t)strlen(path), NULL, 0, -1, 0, &raw), 5);
    for (int i = 0; i < 5; i++) {
        int64_t s = 0, e = 0;
        memcpy(&s, raw + i * 16, 8);
        memcpy(&e, raw + i * 16 + 8, 8);
        EQ(s, overlap[i][0]);
        EQ(e, overlap[i][1]);
    }
    pion_ffmpeg_free(raw);
    EQ(pion_ffmpeg_subtitles_ex(path, (int64_t)strlen(path), NULL, 0, -1, 1, &raw), 5);
    for (int i = 0; i < 5; i++) {
        int64_t s = 0, e = 0;
        memcpy(&s, raw + i * 16, 8);
        memcpy(&e, raw + i * 16 + 8, 8);
        EQ(s, fixed[i][0]);
        EQ(e, fixed[i][1]);
    }
    pion_ffmpeg_free(raw);
    EQ(pion_ffmpeg_subtitles_ex(path, (int64_t)strlen(path), NULL, 0, -1, 2, &raw), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_subtitles_ex(path, (int64_t)strlen(path), NULL, 0, -1, -1, &raw), PION_FFMPEG_E_BAD_ARG);
    unlink(path);
}

// Beside picture and sound the cues lie among the packets of their time, in every one of several tracks.
// `slow` times longer than the interleaver of FFmpeg waits for a stream (10 s) shows whether they are written in time.
static void test_cues_in_step(int slow) {
    if (no_cues()) {
        return;
    }
    said_t in[20];
    char text[20][16], path[512];
    for (int i = 0; i < 20; i++) {
        snprintf(text[i], sizeof(text[i]), "cue %d", i);
        in[i] = (said_t){(i * 100000 + 20000) * slow, (i * 100000 + 90000) * slow, text[i], ""};
    }
    static uint8_t rgba[W * H * 4];
    static const char *const files[] = {"step.mkv", "step.mp4"};
    for (int f = 0; f < 2; f++) {
        g_fps = FPS / slow;
        int64_t w = cues_writer(at(path, files[f]), "", in, 20, 2, 1);
        g_fps = FPS;
        CHECK(w > 0);
        for (int i = 0; i < FRAMES; i++) {
            paint(rgba, i);
            EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        }
        EQ(pion_ffmpeg_writer_finish(w), 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        for (int s = 1; s < 3; s++) {
            said_t out[20];
            uint8_t *data = NULL;
            EQ(read_cues_of(path, s, out, 20, &data), 20);
            for (int i = 0; i < 20; i++) {
                CHECK(strcmp(out[i].text, in[i].text) == 0);
                EQ(out[i].start, in[i].start);
                EQ(out[i].end, in[i].end);
            }
            pion_ffmpeg_free(data);
        }
        EQ(pion_ffmpeg_subtitles(path, (int64_t)strlen(path), NULL, 0, 0, &(uint8_t *){NULL}), PION_FFMPEG_E_NO_STREAM);
        if (f == 1) { // the pictures are not even read: of those in the middle the file says a wrong place
            int64_t len = 0;
            uint8_t *film = slurp(path, &len), *cues = NULL;
            uint8_t *places = find_box(film, len, "stco");
            CHECK(places != NULL && read_be32(places + 4) > 2);
            write_be32(places + 8 + 4 * (read_be32(places + 4) / 2), 0x7FFFFFFF);
            EQ(pion_ffmpeg_subtitles(NULL, 0, film, len, 1, &cues), 20);
            pion_ffmpeg_free(cues);
            free(film);
        }
        AVFormatContext *in_fmt = NULL;
        AVPacket *pkt = av_packet_alloc();
        CHECK(pkt != NULL && avformat_open_input(&in_fmt, path, NULL, NULL) >= 0);
        CHECK(avformat_find_stream_info(in_fmt, NULL) >= 0);
        EQ(in_fmt->nb_streams, 3);
        CHECK(strcmp(av_dict_get(in_fmt->streams[1]->metadata, "language", NULL, 0)->value, "ger") == 0);
        CHECK(strcmp(av_dict_get(in_fmt->streams[2]->metadata, "language", NULL, 0)->value, "fra") == 0);
        int64_t pos[2][3 * FRAMES]; // where the pictures and the cues are, by their time
        double when[2][3 * FRAMES];
        int n[2] = {0, 0};
        while (av_read_frame(in_fmt, pkt) >= 0) {
            int cue = pkt->stream_index > 0;
            if (n[cue] < 3 * FRAMES && pkt->size > 2) { // MP4 says with an empty one that nothing is shown
                pos[cue][n[cue]] = pkt->pos;
                when[cue][n[cue]++] = (double)pkt->pts * av_q2d(in_fmt->streams[pkt->stream_index]->time_base);
            }
            av_packet_unref(pkt);
        }
        EQ(n[0], FRAMES);
        EQ(n[1], 40);
        for (int i = 0; i < n[1]; i++) {
            for (int k = 0; k < n[0]; k++) {
                CHECK(when[0][k] < when[1][i] + 0.2 * slow || pos[0][k] > pos[1][i]);
                CHECK(when[0][k] > when[1][i] - 0.2 * slow || pos[0][k] < pos[1][i]);
            }
        }
        av_packet_free(&pkt);
        avformat_close_input(&in_fmt);
    }
}

static int64_t cues_of_bytes(const char *text, size_t len, int stream, uint8_t **out) {
    return pion_ffmpeg_subtitles(NULL, 0, (const uint8_t *)text, (int64_t)len, stream, out);
}

static void test_cues_read(void) {
    if (no_cues()) {
        return;
    }
    static const char script[] =
        "[Script Info]\nScriptType: v4.00+\n\n[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, "
        "StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, "
        "Encoding\nStyle: Big,Arial,40,&Hffffff,&Hffffff,&H0,&H0,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n\n"
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:01.00,0:00:02.00,Big,Ann,0,0,0,,{a note}Well\\, one\\Ntwo\\hthree {\\b1\\pos(1,2)}four\n"
        "Dialogue: 0,0:00:02.00,0:00:03.00,Big,,0,0,0,,{\\p1}m 0 0 l 9 9{\\p0}\n"
        "Dialogue: 0,0:00:03.00,0:00:04.00,Big,,0,0,0,,{\\p1}m 0 0{\\p0}star \\{x\\}\n"
        "Dialogue: 0,0:00:04.00,0:00:05.00,Big,,0,0,0,,{open\n";
    uint8_t *out = NULL;
    int64_t n = cues_of_bytes(script, sizeof(script) - 1, -1, &out);
    EQ(n, 3);
    const char *text = (const char *)out + n * 16;
    static const char *const want[] = {"Well\\, one\ntwo three four", "Well\\, one\\Ntwo\\hthree {\\b1\\pos(1,2)}four",
                                       "star {x}", "{\\p1}m 0 0{\\p0}star {x}", "{open", ""};
    for (int i = 0; i < 6; i++) {
        if (strcmp(text, want[i]) != 0) {
            printf("%d: [%s], want [%s]\n", i, text, want[i]);
            CHECK(0);
        }
        text += strlen(text) + 1;
    }
    pion_ffmpeg_free(out);
    EQ(cues_of_bytes(script, sizeof(script) - 1, 1, &out), PION_FFMPEG_E_NO_STREAM);
    EQ(cues_of_bytes(script, sizeof(script) - 1, -2, &out), PION_FFMPEG_E_BAD_ARG);
    EQ(cues_of_bytes(NULL, 0, -1, &out), PION_FFMPEG_E_BAD_ARG);
    // Cut anywhere, a file gives cues or a status.
    for (size_t len = 1; len < sizeof(script); len += 7) {
        n = cues_of_bytes(script, len, -1, &out);
        CHECK(n <= 3 && (n >= 0) == (out != NULL));
        pion_ffmpeg_free(out);
    }
    static const char latin[] = "1\n00:00:01,000 --> 00:00:02,000\nf\xFCr\n";
    EQ(cues_of_bytes(latin, sizeof(latin) - 1, -1, &out), AVERROR_INVALIDDATA);
    CHECK(out == NULL);
    // Pictures are no text, and text beside them is found.
    char path[512];
    for (int both = 0; both < 2; both++) {
        AVFormatContext *fmt = NULL;
        CHECK(avformat_alloc_output_context2(&fmt, NULL, "matroska", at(path, "pgs.mkv")) >= 0);
        for (int i = 0; i <= both; i++) {
            AVStream *st = avformat_new_stream(fmt, NULL);
            CHECK(st != NULL);
            st->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
            st->codecpar->codec_id = i == 0 ? AV_CODEC_ID_HDMV_PGS_SUBTITLE : AV_CODEC_ID_SUBRIP;
            st->disposition = i == 0 ? AV_DISPOSITION_DEFAULT : 0;
        }
        CHECK(avio_open(&fmt->pb, path, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(fmt, NULL) >= 0);
        for (int i = 0; i <= 2 * both; i++) {
            AVPacket *pkt = av_packet_alloc();
            CHECK(pkt != NULL && av_new_packet(pkt, 4) >= 0);
            memcpy(pkt->data, "text", 4);
            pkt->stream_index = i > 0;
            pkt->pts = pkt->dts = 1000 * i;
            CHECK(av_write_frame(fmt, pkt) >= 0); // and no duration
            av_packet_free(&pkt);
        }
        CHECK(av_write_trailer(fmt) >= 0);
        avio_closep(&fmt->pb);
        avformat_free_context(fmt);
        said_t cues[4];
        EQ(read_cues_of(path, 0, cues, 4, &out), PION_FFMPEG_E_NO_TEXT);
        n = read_cues_of(path, -1, cues, 4, &out);
        EQ(n, both ? 2 : PION_FFMPEG_E_NO_TEXT);
        if (both) {
            CHECK(cues[0].start == 1000000 && cues[0].end == 2000000 && cues[1].start == 2000000 && cues[1].end == 7000000);
        }
        pion_ffmpeg_free(out);
        out = NULL;
    }
}

// How `graph`, which may read `script`, the folder `fonts` and the file `font`, draws on a black picture: how many of its
// pixels are light, and in `box` the first and last column and row that has one.
enum { TW = 640, TH = 360 };
static int drawn(const char *text, const char *script, const char *fonts, const char *font, uint8_t **out, int *box) {
    static const int64_t cfg[] = {1, 1, 3, 0, PION_FFMPEG_KIND_VIDEO, TW, TH, FPS, 1, 0, 0, 0};
    static uint8_t rgba[TW * TH * 4];
    char names[2048];
    int len = snprintf(names, sizeof(names), "in%c%s%c%s%c%s", 0, script, 0, fonts, 0, font) + 1;
    int64_t f = graph(text, names, len, cfg), info[9];
    if (f <= 0) {
        fprintf(stderr, "%s: ", text);
        EQ(f, 1);
    }
    for (int i = 0; i < TW * TH; i++) {
        rgba[i * 4 + 3] = 255;
    }
    EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), TW, TH, 500000), 1);
    EQ(pion_ffmpeg_filter_end(f, 0), 0);
    EQ(pion_ffmpeg_filter_next(f, out, info), sizeof(rgba));
    EQ(pion_ffmpeg_filter_close(f), 0);
    int light = 0;
    box[0] = TW, box[1] = -1, box[2] = TH, box[3] = -1;
    for (int i = 0; i < TW * TH; i++) {
        if ((*out)[i * 4] > 128) {
            int x = i % TW, y = i / TW;
            light++;
            box[0] = x < box[0] ? x : box[0];
            box[1] = x > box[1] ? x : box[1];
            box[2] = y < box[2] ? y : box[2];
            box[3] = y > box[3] ? y : box[3];
        }
    }
    return light;
}

// PION_FFMPEG_TEST_FONT: the full path of a font with Chinese, in a folder of fonts. Chinese is written into a picture with
// it, by `subtitles` and `drawtext`, which a build without them then fails; without that font nothing is tested.
// PION_FFMPEG_TEST_FONT_NAME: its name, which `subtitles` has to be told: SRT files ask for Arial.
static void test_chinese(void) {
    const char *font = getenv("PION_FFMPEG_TEST_FONT"), *name = getenv("PION_FFMPEG_TEST_FONT_NAME");
    if (font == NULL || *font == 0) {
        puts("skipped: Chinese in pictures, no font named");
        return;
    }
    char script[512], fonts[512], text[4096], quoted_font[1024];
    at(script, "zh.srt");
    snprintf(fonts, sizeof(fonts), "%s", font);
    char *end = strrchr(fonts, '/');
#if defined(_WIN32)
    char *other = strrchr(fonts, '\\');
    end = end == NULL || (other != NULL && other > end) ? other : end;
#endif
    CHECK(end != NULL);
    *end = 0;
    snprintf(quoted_font, sizeof(quoted_font), "%s", quoted(font));
    // The same characters in another order: a font without them would show the same boxes twice. Then a line that is too
    // long and has no space to end it at.
    static const char *const LINES[] = {"\xE5\xAD\x97\xE5\xB9\x95\xE5\x86\x99\xE8\xBF\x9B\xE7\x94\xBB\xE9\x9D\xA2", // 字幕写进画面
                                        "\xE7\x94\xBB\xE9\x9D\xA2\xE5\x86\x99\xE8\xBF\x9B\xE5\xAD\x97\xE5\xB9\x95", // 画面写进字幕
                                        NULL};
    for (int way = 0; way < 2; way++) {
        uint8_t *out[3] = {NULL, NULL, NULL};
        int box[3][4], light[3];
        for (int i = 0; i < (way == 0 ? 3 : 2); i++) {
            FILE *f = fopen(script, "wb");
            CHECK(f != NULL && fputs("1\n00:00:00,000 --> 00:00:01,000\n", f) >= 0);
            for (int k = 0; k < (i == 2 ? 12 : 1); k++) {
                CHECK(fputs(LINES[i % 2], f) >= 0);
            }
            CHECK(fputs(way == 0 ? "\n" : "", f) >= 0 && fclose(f) == 0);
            if (way == 0) {
                snprintf(text, sizeof(text), "subtitles=%s", quoted(script));
                snprintf(text + strlen(text), sizeof(text) - strlen(text), ":fontsdir=%s", quoted(fonts));
                if (name != NULL && *name != 0) {
                    snprintf(text + strlen(text), sizeof(text) - strlen(text), ":force_style='FontName=%s'", name);
                }
            } else {
                snprintf(text, sizeof(text), "drawtext=fontfile=%s:fontsize=32:fontcolor=white:x=20:y=20:text=%s", quoted_font, LINES[i % 2]);
            }
            light[i] = drawn(text, script, fonts, font, &out[i], box[i]);
        }
        for (int i = 0; i < 2; i++) {
            CHECK(light[i] > 150 && box[i][0] > 0 && box[i][1] < TW - 1);
            CHECK(box[i][1] - box[i][0] > 4 * (box[i][3] - box[i][2])); // six characters beside each other
        }
        CHECK(near(light[0], light[1], light[0] / 5)); // the same strokes
        CHECK(memcmp(out[0], out[1], TW * TH * 4) != 0);
        if (way == 0) {
            CHECK(light[2] > light[0] * 8 && box[2][0] > 0 && box[2][1] < TW - 1); // nothing is cut off
            CHECK(box[2][3] - box[2][2] > 2 * (box[0][3] - box[0][2]));              // but on several lines
        }
        for (int i = 0; i < 3; i++) {
            pion_ffmpeg_free(out[i]);
        }
    }
    CHECK(unlink(script) == 0);
    puts("ok Chinese in pictures");
}

// A font, so that what is said to be missing can be held against pictures on every system: "Pion Test" has one shape,
// a square, for a few characters, and nothing at all for the others. An A with an accent, in one, is as empty as a space.
typedef struct font_bytes {
    uint8_t b[2048];
    int n;
} font_bytes_t;

static void put_be(font_bytes_t *f, int bytes, uint32_t v) {
    CHECK(f->n + bytes <= (int)sizeof(f->b));
    while (bytes-- > 0) {
        f->b[f->n++] = (uint8_t)(v >> (8 * bytes));
    }
}

static void put_list(font_bytes_t *f, int bytes, int n, const int32_t *v) {
    for (int i = 0; i < n; i++) {
        put_be(f, bytes, (uint32_t)v[i]);
    }
}
#define PUT16(f, ...) put_list(f, 2, (int)(sizeof((int32_t[]){__VA_ARGS__}) / 4), (int32_t[]){__VA_ARGS__})
#define PUT32(f, ...) put_list(f, 4, (int)(sizeof((int32_t[]){__VA_ARGS__}) / 4), (int32_t[]){__VA_ARGS__})

// The table of characters in each format: shape 1 is the square, 2 a space.
static void put_characters(font_bytes_t *f, int format) {
    PUT16(f, 0, 1, 3, format >= 10 ? 10 : 1);
    PUT32(f, 12);
    switch (format) {
    case 4: // A and C by a list that has nothing for B, U+E010 and U+E011 by a difference, which for the latter is none
        PUT16(f, 4, 56 + 6, 0, 10, 8, 2, 2, 0x20, 0x43, 0xE010, 0xE011, 0xFFFF, 0, 0x20, 0x41, 0xE010, 0xE011, 0xFFFF);
        PUT16(f, 2 - 0x20, 0, 1 - 0xE010, -0xE011, 1, 0, 8, 0, 0, 0, 1, 0, 1);
        break;
    case 6:
        PUT16(f, 6, 16, 0, 0x41, 3, 1, 0, 1);
        break;
    case 10:
        PUT16(f, 10, 0);
        PUT32(f, 26, 0, 0x41, 3);
        PUT16(f, 1, 0, 1);
        break;
    case 12:
        PUT16(f, 12, 0);
        PUT32(f, 16 + 6 * 12, 0, 6, 0x20, 0x20, 2, 0x41, 0x41, 1, 0x43, 0x43, 1, 0xC1, 0xC1, 2, 0xE010, 0xE010, 1, 0x1F600, 0x1F600, 1);
        break;
    default:
        PUT16(f, 13, 0);
        PUT32(f, 16 + 3 * 12, 0, 3, 0x41, 0x41, 1, 0x42, 0x43, 0, 0xE010, 0xE011, 1);
    }
}

static void write_font(const char *path, int format, int in_collection) {
    enum { TABLES = 8, SHAPE = 36 };
    static const char *const TAGS[TABLES] = {"cmap", "glyf", "head", "hhea", "hmtx", "loca", "maxp", "name"};
    font_bytes_t f = {0}, t = {0};
    int starts[TABLES + 1];
    for (int i = 0; i < TABLES; i++) {
        starts[i] = t.n;
        switch (i) {
        case 0:
            put_characters(&t, format);
            break;
        case 1:
            PUT16(&t, 1, 100, 0, 900, 700, 3, 0, 0x0101, 0x0101, 100, 0, 800, 0, 0, 700, 0, -700); // a square
            put_be(&t, 4, 0);
            break;
        case 2:
            PUT32(&t, 0x10000, 0x10000, 0, 0x5F0F3CF5);
            PUT16(&t, 3, 1000, 0, 0, 0, 0, 0, 0, 0, 0, 100, 0, 900, 700, 0, 8, 2, 1, 0);
            break;
        case 3:
            PUT32(&t, 0x10000);
            PUT16(&t, 800, -200, 0, 1000, 0, 0, 1000, 1, 0, 0, 0, 0, 0, 0, 0, 3);
            break;
        case 4:
            PUT16(&t, 1000, 0, 1000, 100, 1000, 0);
            break;
        case 5:
            PUT32(&t, 0, 0, SHAPE, SHAPE);
            break;
        case 6:
            PUT32(&t, 0x10000);
            PUT16(&t, 3, 4, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0);
            break;
        default:
            PUT16(&t, 0, 4, 6 + 4 * 12);
            for (int id = 1; id <= 6; id += id == 2 ? 2 : id == 4 ? 2 : 1) {
                PUT16(&t, 3, 1, 0x409, id, id == 2 ? 14 : id == 6 ? 16 : 18, id == 2 ? 18 : id == 6 ? 32 : 0);
            }
            for (const char *p = "Pion TestRegularPionTest"; *p != 0; p++) {
                put_be(&t, 2, (uint8_t)*p);
            }
        }
        while (t.n % 4 != 0) {
            put_be(&t, 1, 0);
        }
    }
    starts[TABLES] = t.n;
    if (in_collection) {
        PUT32(&f, 0x74746366, 0x10000, 1, 16);
    }
    PUT32(&f, 0x10000);
    PUT16(&f, TABLES, 128, 3, 0);
    int data = f.n + 16 * TABLES;
    for (int i = 0; i < TABLES; i++) {
        for (int k = 0; k < 4; k++) {
            put_be(&f, 1, (uint8_t)TAGS[i][k]);
        }
        PUT32(&f, 0, data + starts[i], starts[i + 1] - starts[i]);
    }
    FILE *to = fopen(path, "wb");
    CHECK(to != NULL && fwrite(f.b, 1, (size_t)f.n, to) == (size_t)f.n && fwrite(t.b, 1, (size_t)t.n, to) == (size_t)t.n && fclose(to) == 0);
}

static const char *g_goes; // a file that is deleted once the filter is open

static int64_t missing_graph(const char *text, const char *script, const char *fonts, const char *font) {
    static const int64_t cfg[] = {1, 1, 3, PION_FFMPEG_CHECK_TEXT, PION_FFMPEG_KIND_VIDEO, TW, TH, FPS, 1, 0, 0, 0};
    char names[4096];
    int len = snprintf(names, sizeof(names), "%s%cin%c%s%c%s%c%s", text, 0, 0, script, 0, fonts, 0, font) + 1;
    return pion_ffmpeg_filter_open(names, len, cfg);
}

// What `text` draws on a black picture, in light pixels, and in `said` what is missing: font, "|", what, ";" for each.
static int missing_of(const char *text, const char *script, const char *fonts, const char *font, char *said, size_t cap) {
    static uint8_t rgba[TW * TH * 4];
    int64_t f = missing_graph(text, script, fonts, font), info[9];
    uint8_t *out = NULL;
    int light = 0;
    if (f <= 0) {
        fprintf(stderr, "%s: ", text);
        EQ(f, 1);
    }
    CHECK(g_goes == NULL || unlink(g_goes) == 0);
    for (int round = 0; round < 2; round++) { // what is missing on every picture is told once
        CHECK(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), TW, TH, 100000 * round) == 1);
        EQ(pion_ffmpeg_filter_next(f, &out, info), sizeof(rgba));
        light = 0;
        for (int i = 0; i < TW * TH; i++) {
            light += out[i * 4] > 128;
        }
        pion_ffmpeg_free(out);
    }
    int64_t n = pion_ffmpeg_filter_missing(f, &out);
    CHECK(n >= 0 && out != NULL);
    said[0] = 0;
    for (int64_t i = 0, field = 0; i < n; i += (int64_t)strlen((char *)out + i) + 1, field++) {
        const char *what = (char *)out + i, *name = strrchr(what, '/');
        av_strlcat(said, field % 2 == 0 && name != NULL ? name + 1 : what, cap);
        av_strlcat(said, field % 2 == 0 ? "|" : ";", cap);
    }
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_filter_close(f), 0);
    EQ(pion_ffmpeg_filter_missing(f, &out), PION_FFMPEG_E_BAD_HANDLE);
    CHECK(out == NULL);
    return light;
}

static void expect_said(const char *what, const char *got, const char *want) {
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "%s: missing \"%s\", not \"%s\"\n", what, got, want);
        exit(1);
    }
}

#define PRIVATE  "\xEE\x80\x90"     // U+E010, in the font
#define PRIVATE2 "\xEE\x80\x91"     // U+E011, only with format 13
#define SMILE    "\xF0\x9F\x98\x80" // U+1F600, only with format 12
#define NOWHERE  "\xF4\x8A\xAF\x8D" // U+10ABCD, in no font at all
#define NOWHERE2 "\xF4\x8A\xAF\x8E"

static void test_missing_drawtext(const char *fonts) {
    static const struct {
        int format, in_collection;
        const char *lacks;
    } FONTS[] = {{4, 0, "B" PRIVATE2 SMILE NOWHERE}, {4, 1, "B" PRIVATE2 SMILE NOWHERE}, {6, 0, "B" PRIVATE PRIVATE2 SMILE NOWHERE},
                 {10, 0, "B" PRIVATE PRIVATE2 SMILE NOWHERE}, {12, 0, "B" PRIVATE2 NOWHERE}, {13, 0, "BC" SMILE NOWHERE}};
    static const char *const EACH[] = {"A", "B", "C", PRIVATE, PRIVATE2, SMILE, NOWHERE};
    char font[1024], graph[4096], said[512], want[512];
    snprintf(font, sizeof(font), "%s/drawn.ttf", fonts);
    for (size_t k = 0; k < sizeof(FONTS) / sizeof(FONTS[0]); k++) {
        const char *lacks = FONTS[k].lacks;
        write_font(font, FONTS[k].format, FONTS[k].in_collection);
        for (size_t i = 0; i < sizeof(EACH) / sizeof(EACH[0]); i++) {
            if (!takes(PLAIN, (int)(k * FF_ARRAY_ELEMS(EACH) + i), 5)) {
                continue;
            }
            int has = strstr(lacks, EACH[i]) == NULL;
            snprintf(graph, sizeof(graph), "drawtext=fontfile=%s:fontsize=100:fontcolor=white:text=%s", quoted(font), EACH[i]);
            int light = missing_of(graph, font, fonts, font, said, sizeof(said));
            snprintf(want, sizeof(want), "%s%s%s", has ? "" : "drawn.ttf|c", has ? "" : EACH[i], has ? "" : ";");
            expect_said(graph, said, want);
            CHECK(has ? light > 2000 : light == 0);
        }
        snprintf(graph, sizeof(graph), "drawtext=fontfile=%s:text=A" NOWHERE "ABC" SMILE PRIVATE2 PRIVATE "BB", quoted(font));
        missing_of(graph, font, fonts, font, said, sizeof(said));
        int n = 0;
        for (const char *p = lacks; *p != 0; p++) {
            n += (*p & 0xC0) != 0x80;
        }
        for (const char *p = said; *p != 0; p++) {
            n -= (*p & 0xC0) != 0x80;
        }
        EQ(n, -(int)strlen("drawn.ttf|c;")); // each once
    }
    // Only what is written counts: not the name of a function, nor what shows nothing.
    write_font(font, 12, 0);
    static const struct {
        const char *text, *want;
    } TEXTS[] = {{"text=A%{frame_num}A\\\\\\\\B", "drawn.ttf|cB;"}, // two backslashes for the graph and two for the filter leave one, which escapes
                 {"text=A%{pts\\\\:hms}C", ""},
                 {"text=A%B:expansion=none", "drawn.ttf|c%B;"},
                 {"text=A%YB:expansion=strftime", "drawn.ttf|cB;"},
                 {"text=A%%A:expansion=strftime", "drawn.ttf|c%;"},
                 {"text=A%-d%Ey%%%YB:expansion=strftime", "drawn.ttf|c%B;"},
                 {"timecode='00\\:00\\:00\\:00':r=25", "drawn.ttf|c0123456789:;"},
                 {"text=A\\\\\\\\B:timecode='00\\:00\\:00;00':r=30000/1001", "drawn.ttf|c\\B0123456789:;;"}, // it is written as it is then
                 {"text=A:text_source=side_data_detection_bboxes", "drawn.ttf|u;"},
                 {"text=A\\\\\\\\%A", "drawn.ttf|c%;"},
                 {"text=A\n" "\xE2\x80\x8B" "\xEF\xB8\x8F" "C", ""}};
    for (size_t i = 0; i < sizeof(TEXTS) / sizeof(TEXTS[0]); i++) {
        snprintf(graph, sizeof(graph), "drawtext=fontfile=%s:%s", quoted(font), TEXTS[i].text);
        missing_of(graph, font, fonts, font, said, sizeof(said));
        expect_said(TEXTS[i].text, said, TEXTS[i].want);
    }
    char words[512];
    FILE *f = fopen(at(words, "words.txt"), "wb");
    CHECK(f != NULL && fputs("AB" NOWHERE, f) >= 0 && fclose(f) == 0);
    char quoted_words[1024];
    snprintf(quoted_words, sizeof(quoted_words), "%s", quoted(words));
    snprintf(graph, sizeof(graph), "drawtext=fontfile=%s:textfile=%s", quoted(font), quoted_words);
    missing_of(graph, words, fonts, font, said, sizeof(said));
    expect_said("textfile", said, "drawn.ttf|cB" NOWHERE ";");
    CHECK(unlink(words) == 0 && unlink(font) == 0);
}

static void test_missing_subtitles(const char *fonts) {
    static const struct {
        const char *text, *font, *lacks;
    } TEXTS[] = {{"A " PRIVATE "A", "Pion Test", ""},
                 {"A" NOWHERE "A" PRIVATE NOWHERE, "Pion Test", "Pion Test|c" NOWHERE ";"},
                 {NOWHERE, "Pion Test", "Pion Test|c" NOWHERE ";"},
                 {"\xCE\xA9", "Pion Test", "Pion Test|c\xCE\xA9;"}, // from here on only where no other font stands in
                 {"MMM", "PingFang SC", "PingFang SC|a;"},        // macOS has it, where FreeType cannot open it
                 {"MMM", "No Such Font", "No Such Font|a;"}};
    char script[512], font[1024], graph[4096], quoted_script[1024], said[512];
    snprintf(font, sizeof(font), "%s/read.ttf", fonts);
    write_font(font, 12, 0);
    at(script, "missing.srt");
    snprintf(quoted_script, sizeof(quoted_script), "%s", quoted(script));
    for (size_t i = 0; i < sizeof(TEXTS) / sizeof(TEXTS[0]); i++) {
        FILE *f = fopen(script, "wb");
        CHECK(f != NULL && fprintf(f, "1\n00:00:00,000 --> 00:00:01,000\n%s\n", TEXTS[i].text) > 0 && fclose(f) == 0);
        snprintf(graph, sizeof(graph), "subtitles=%s:fontsdir=%s:force_style='FontName=%s,FontSize=60'", quoted_script, quoted(fonts), TEXTS[i].font);
        int light = missing_of(graph, script, fonts, font, said, sizeof(said));
        if (i >= 3 && light > 0) {
            expect_said(TEXTS[i].text, said, "");
            printf("another font stands in for %s\n", TEXTS[i].font);
        } else {
            char other[64]; // our libass takes the font of `fontsdir` then, which has no such letter
            snprintf(other, sizeof(other), "%s|c%.1s;", TEXTS[i].font, TEXTS[i].text);
            expect_said(TEXTS[i].text, said, i >= 4 && strcmp(said, other) == 0 ? other : TEXTS[i].lacks);
            CHECK(i == 0 || i == 1 ? light > 1000 : light == 0);
        }
    }
    CHECK(unlink(script) == 0 && unlink(font) == 0);
}

#if !defined(_WIN32)
// A font that the system lists and that cannot be opened when a line needs it: nothing of that line is drawn.
static void test_missing_unreadable(const char *fonts) {
    char font[1024], gone[512], script[512], quoted_script[1024], conf[512], graph[4096], said[512];
    uint8_t bytes[4096];
    const char *was = getenv("FONTCONFIG_FILE");
    char *keep = was != NULL ? strdup(was) : NULL;
    snprintf(font, sizeof(font), "%s/read.ttf", fonts);
    write_font(font, 12, 0);
    FILE *f = fopen(font, "rb");
    CHECK(f != NULL);
    size_t size = fread(bytes, 1, sizeof(bytes), f);
    CHECK(fclose(f) == 0);
    for (size_t i = 0; i + 8 < size; i++) { // the same font by the name of "Gone Test"
        if (memcmp(bytes + i, "P\0i\0o\0n", 7) == 0) {
            memcpy(bytes + i, "G\0o\0n\0e", 7);
        }
    }
    f = fopen(at(gone, "gone.ttf"), "wb");
    CHECK(f != NULL && fwrite(bytes, 1, size, f) == size && fclose(f) == 0);
    f = fopen(at(conf, "fonts.conf"), "wb"); // for fontconfig, where libass has it: these fonts and no others
    CHECK(f != NULL && fprintf(f, "<fontconfig><dir>%s</dir><cachedir>%s/none</cachedir></fontconfig>\n", g_dir, conf) > 0 && fclose(f) == 0);
    CHECK(setenv("FONTCONFIG_FILE", conf, 1) == 0);
    f = fopen(at(script, "gone.srt"), "wb"); // a character that is missing in one font, then a line that needs both
    CHECK(f != NULL && fputs("1\n00:00:00,000 --> 00:00:01,000\n" NOWHERE "\n\n2\n00:00:00,000 --> 00:00:01,000\nA<font face=\"Gone Test\">A</font>\n", f) >= 0);
    CHECK(fclose(f) == 0);
    snprintf(quoted_script, sizeof(quoted_script), "%s", quoted(script));
    snprintf(graph, sizeof(graph), "subtitles=%s:fontsdir=%s:force_style='FontName=Pion Test,FontSize=60'", quoted_script, quoted(fonts));
    g_goes = gone;
    int light = missing_of(graph, script, fonts, font, said, sizeof(said));
    g_goes = NULL;
    CHECK(keep != NULL ? setenv("FONTCONFIG_FILE", keep, 1) == 0 : unsetenv("FONTCONFIG_FILE") == 0);
    free(keep);
    if (light > 0) {
        printf("another font stands in for Gone Test\n");
    } else {
        expect_said("a font that cannot be opened", said, "Pion Test|c" NOWHERE ";Gone Test|a;");
    }
    CHECK(unlink(script) == 0 && unlink(conf) == 0 && unlink(font) == 0);
}
#endif

static void rewrite(const char *path, const uint8_t *bytes, size_t n) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(bytes, 1, n, f) == n && fclose(f) == 0);
}

typedef struct damaged {
    const char *font, *names;
    int len;
    const uint8_t *good;
    size_t size;
} damaged_t;

#if defined(PION_FFMPEG_TESTING)
void pion_ffmpeg_test_end_in_rgba(int always);
#endif

// Once a filter is open its font becomes these `n` bytes (NULL: it is deleted). What it has cannot be told then.
static void expect_unknown(const damaged_t *d, const uint8_t *bytes, size_t n, const char *why, int at) {
    static const int64_t cfg[] = {1, 1, 1, PION_FFMPEG_CHECK_TEXT, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    uint8_t *out = NULL;
    rewrite(d->font, d->good, d->size);
#if defined(PION_FFMPEG_TESTING)
    pion_ffmpeg_test_end_in_rgba(1); // never renders a frame; no need to open the drawtext graph a second time for YUV
#endif
    int64_t f = pion_ffmpeg_filter_open(d->names, d->len, cfg);
#if defined(PION_FFMPEG_TESTING)
    pion_ffmpeg_test_end_in_rgba(0);
#endif
    CHECK(f > 0);
    if (bytes != NULL) {
        rewrite(d->font, bytes, n);
    } else {
        CHECK(unlink(d->font) == 0);
    }
    int64_t size = pion_ffmpeg_filter_missing(f, &out);
    size_t len = strlen(d->font);
    if (size != (int64_t)len + 3 || strcmp((char *)out, d->font) != 0 || strcmp((char *)out + len + 1, "u") != 0) {
        fprintf(stderr, "%s, %d: not unknown but \"%s\"\n", why, at, size > (int64_t)len + 1 ? (char *)out + len + 1 : "");
        exit(1);
    }
    pion_ffmpeg_free(out);
    EQ(pion_ffmpeg_filter_close(f), 0);
}

// The table of a font may say anything: it is read when the program asks, so here it is another one by then.
static void test_missing_damaged(const char *fonts) {
    static const int FORMATS[] = {4, 6, 10, 12, 13};
    static const int64_t cfg[] = {1, 1, 1, PION_FFMPEG_CHECK_TEXT, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    char font[1024], names[4096];
    uint8_t bytes[4096], *out = NULL;
    snprintf(font, sizeof(font), "%s/damaged.ttf", fonts);
    for (size_t k = 0; k < sizeof(FORMATS) / sizeof(FORMATS[0]); k++) {
        write_font(font, FORMATS[k], k == 0);
        FILE *file = fopen(font, "rb");
        CHECK(file != NULL);
        size_t size = fread(bytes, 1, sizeof(bytes), file);
        CHECK(fclose(file) == 0 && size > 400);
        int len = snprintf(names, sizeof(names), "drawtext=fontfile=%s:text=AB" PRIVATE SMILE "%cin%c%s", quoted(font), 0, 0, font) + 1;
        int64_t f = pion_ffmpeg_filter_open(names, len, cfg);
        CHECK(f > 0);
        for (size_t i = 0; i < 300; i++) {
            static const uint8_t PUT[] = {0xFF, 0x7F, 0};
            for (int v = 0; v < 4; v++) {
                if (!takes(ASAN, ((int)k * 300 + (int)i) * 4 + v, 7)) {
                    continue;
                }
                uint8_t was = bytes[i];
                bytes[i] = v < 3 ? PUT[v] : was;
                rewrite(font, bytes, v < 3 ? size : i);
                bytes[i] = was;
                CHECK(pion_ffmpeg_filter_missing(f, &out) >= 0);
                pion_ffmpeg_free(out);
            }
        }
        EQ(pion_ffmpeg_filter_close(f), 0);
        // A table that is not all there: nothing may be concluded from it, least of all that nothing is missing.
        uint8_t good[sizeof(bytes)];
        memcpy(good, bytes, sizeof(bytes));
        const damaged_t d = {font, names, len, good, size};
        uint8_t *entry = bytes + (k == 0 ? 16 : 0) + 12, *table = bytes + AV_RB32(entry + 8);
        int whole = (int)AV_RB32(entry + 12) - (FORMATS[k] == 4 || FORMATS[k] == 10 ? 2 : 0); // the rest fills up four bytes
        CHECK(memcmp(entry, "cmap", 4) == 0 && whole > 20 && whole < 200);
        for (int n = 0; n < whole; n++) {
            if (takes(ASAN, (int)k + n, 7)) {
                AV_WB32(entry + 12, n);
                expect_unknown(&d, bytes, size, "a table cut short", n);
            }
        }
        AV_WB32(entry + 12, whole);
        for (int n = 0; n < (int)(table - bytes) + whole; n++) {
            if (takes(ASAN, (int)k + n, 7)) {
                expect_unknown(&d, bytes, (size_t)n, "a file cut short", n);
            }
        }
        AV_WB32(table + 8, 0);
        expect_unknown(&d, bytes, size, "characters where the table starts", FORMATS[k]);
        AV_WB32(table + 8, 12);
        AV_WB16(table, 4);
        expect_unknown(&d, bytes, size, "a table of another version", FORMATS[k]);
        AV_WB16(table, 0);
        if (k == 0) {
            AV_WB32(bytes + 8, 0);
            expect_unknown(&d, bytes, size, "a collection of no fonts", 0);
        } else if (FORMATS[k] >= 12) {
            AV_WB32(table + 12 + 16, 0x7F);
            AV_WB32(table + 12 + 20, 0x7F);
            expect_unknown(&d, bytes, size, "characters out of order", FORMATS[k]);
        }
#if !defined(_WIN32) // where a file that is open, as this one is by FFmpeg, cannot be deleted
        expect_unknown(&d, NULL, 0, "a file that is gone", 0);
#endif
        remove(font); // there still on Windows; whether it is gone shows when its folder is deleted
    }
}

// The program puts a log callback of its own in the place of the bridge's, once the graph is open and between two pictures:
// what libass says while it draws is heard all the same. In the middle of a picture: `test_fonts_taken`.
static void test_missing_unheard(const char *fonts) {
    static const int64_t cfg[] = {1, 1, 2, PION_FFMPEG_CHECK_TEXT, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    static const char LACKS[] = "Pion Test\0c" NOWHERE NOWHERE2;
    static uint8_t rgba[W * H * 4];
    char script[512], font[1024], names[4096], quoted_script[1024];
    int64_t info[9];
    uint8_t *out = NULL;
    snprintf(font, sizeof(font), "%s/read.ttf", fonts);
    write_font(font, 12, 0);
    FILE *file = fopen(at(script, "unheard.srt"), "wb");
    CHECK(file != NULL && fputs("1\n00:00:00,000 --> 00:00:01,000\nA" NOWHERE "\n\n2\n00:00:01,000 --> 00:00:02,000\nA" NOWHERE2 "\n", file) >= 0);
    CHECK(fclose(file) == 0);
    snprintf(quoted_script, sizeof(quoted_script), "%s", quoted(script));
    int len = snprintf(names, sizeof(names), "subtitles=%s:fontsdir=%s:force_style='FontName=Pion Test'%cin%c%s%c%s", quoted_script, quoted(fonts),
                       0, 0, script, 0, fonts) + 1;
    int64_t f = pion_ffmpeg_filter_open(names, len, cfg);
    CHECK(f > 0);
    for (int i = 0; i < 2; i++) {
        av_log_set_callback(av_log_default_callback);
        EQ(pion_ffmpeg_filter_video(f, 0, rgba, sizeof(rgba), W, H, i * 1000000), 1);
        EQ(pion_ffmpeg_filter_next(f, &out, info), sizeof(rgba));
        pion_ffmpeg_free(out);
        int64_t known = (int64_t)sizeof(LACKS) - (i == 0 ? (int)strlen(NOWHERE2) : 0);
        EQ(pion_ffmpeg_filter_missing(f, &out), known);
        CHECK(memcmp(out, LACKS, (size_t)known - 1) == 0);
        pion_ffmpeg_free(out);
    }
    EQ(pion_ffmpeg_filter_close(f), 0);
    CHECK(unlink(script) == 0 && unlink(font) == 0);
}

// A program that asks which characters are missing hears of them just when the picture lacks them.
static void test_missing(void) {
    char fonts[512];
    static const int64_t plain[] = {1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, W, H, FPS, 1, 0, 0, 0};
    uint8_t *out = NULL;
    int64_t f = graph("null", NAMES("in"), plain);
    EQ(pion_ffmpeg_filter_missing(f, &out), PION_FFMPEG_E_BAD_ARG); // it did not say that it would ask
    EQ(pion_ffmpeg_filter_missing(f, NULL), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_filter_close(f), 0);
    at(fonts, "fontsXXXXXX");
    CHECK(make_dir(fonts) == 0);
    int drawtext = avfilter_get_by_name("drawtext") != NULL, subtitles = avfilter_get_by_name("subtitles") != NULL;
    if (drawtext) {
        test_missing_drawtext(fonts);
        test_missing_damaged(fonts);
    }
    if (subtitles) {
        test_missing_subtitles(fonts);
        test_missing_unheard(fonts);
#if !defined(_WIN32)
        test_missing_unreadable(fonts);
#endif
    }
    CHECK(rmdir(fonts) == 0);
    printf("%s missing characters%s%s\n", drawtext && subtitles ? "ok" : "skipped in part:", drawtext ? "" : ", no drawtext", subtitles ? "" : ", no subtitles");
}

// Plays a server that nobody should ask: counts who connects and hangs up.
typedef struct ear {
    int fd;
    atomic_int calls, over;
} ear_t;

#if !defined(_WIN32)
static void *hang_up(void *arg) {
    ear_t *e = arg;
    while (!e->over) {
        struct pollfd p = {e->fd, POLLIN, 0};
        int c = poll(&p, 1, 20) > 0 ? accept(e->fd, NULL, NULL) : -1;
        if (c >= 0) {
            e->calls++;
            close(c);
        }
    }
    return NULL;
}

typedef struct piped {
    const char *path, *text;
} piped_t;

static void *write_once(void *arg) {
    piped_t *p = arg;
    FILE *f = fopen(p->path, "wb"); // until the reader is there
    CHECK(f != NULL && fputs(p->text, f) >= 0);
    fclose(f);
    return NULL;
}
#endif

static int64_t closed(int64_t h) {
    if (h > 0) {
        EQ(pion_ffmpeg_reader_close(h), 0);
    }
    return h > 0 ? 1 : h;
}

static const char *put_text_file(char *path, const char *name, const char *text) {
    FILE *f = fopen(at(path, name), "wb");
    CHECK(f != NULL && fputs(text, f) >= 0 && fclose(f) == 0);
    return path;
}

// Opening a file connects to nobody and runs nothing, whatever the file says.
static void test_local_only(void) {
    char path[512], other[512], text[1024];
    int port = 9;
    ear_t ear = {-1, 0, 0};
#if !defined(_WIN32)
    struct sockaddr_in to = {.sin_family = AF_INET};
    socklen_t size = sizeof(to);
    pthread_t t;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ear.fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(ear.fd >= 0 && bind(ear.fd, (struct sockaddr *)&to, size) == 0 && listen(ear.fd, 16) == 0);
    CHECK(getsockname(ear.fd, (struct sockaddr *)&to, &size) == 0);
    port = ntohs(to.sin_port);
    CHECK(pthread_create(&t, NULL, hang_up, &ear) == 0);
#endif
    snprintf(text, sizeof(text),
             "<?xml version=\"1.0\"?>\n<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"static\" "
             "mediaPresentationDuration=\"PT2S\" minBufferTime=\"PT1S\" "
             "profiles=\"urn:mpeg:dash:profile:isoff-on-demand:2011\"><Period><AdaptationSet mimeType=\"video/mp4\">"
             "<Representation id=\"1\" bandwidth=\"1000\"><BaseURL>http://127.0.0.1:%d/</BaseURL>"
             "<SegmentList duration=\"2\"><SegmentURL media=\"film.ts\"/></SegmentList></Representation>"
             "</AdaptationSet></Period></MPD>\n",
             port);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    cfg[PION_FFMPEG_RCFG_AUDIO] = 1;
    cfg[PION_FFMPEG_RCFG_THREADS] = 1;
    int64_t got[5];
    got[0] = closed(pion_ffmpeg_reader_open_bytes((const uint8_t *)text, (int64_t)strlen(text), cfg));
    got[1] = closed(reader(put_text_file(path, "film.mpd", text), 1, 0));
    got[2] = closed(reader(put_text_file(other, "list.txt", "ffconcat version 1.0\nfile film.mpd\n"), 1, 0));
    server_t v;
    pthread_t u;
    server((const uint8_t *)text, (int64_t)strlen(text), 100, 60000, &u, &v);
    got[3] = closed(pion_ffmpeg_reader_open_feed(v.feed, cfg));
    pion_ffmpeg_feed_close(v.feed);
    CHECK(pthread_join(u, NULL) == 0);
    got[4] = got[1];
    CHECK(unlink(path) == 0 && unlink(other) == 0);
#if !defined(_WIN32)
    // A pipe gives its bytes once: whoever looks a second time waits for ever.
    piped_t once = {path, text};
    CHECK(mkfifo(path, 0600) == 0 && pthread_create(&u, NULL, write_once, &once) == 0);
    got[4] = closed(reader(path, 1, 0));
    CHECK(pthread_join(u, NULL) == 0 && unlink(path) == 0);
    sleep_ms(50);
    ear.over = 1;
    CHECK(pthread_join(t, NULL) == 0 && close(ear.fd) == 0);
#endif
    EQ(ear.calls, 0);
    int refused = av_find_input_format("dash") != NULL && avformat_version() >> 16 < 62;
    for (int i = 0; i < 5; i++) {
        CHECK(got[i] < 0);
        if (i != 2 && i != 4) {
            CHECK((got[i] == PION_FFMPEG_E_DASH) == refused);
        }
    }

    // An AviSynth script is told by its name alone, where FFmpeg knows them at all.
    int scripts = av_find_input_format("avisynth") != NULL;
    got[0] = closed(reader(put_text_file(path, "film.avs", "Version()\n"), 1, 0));
    CHECK(got[0] < 0 && (got[0] == PION_FFMPEG_E_SCRIPT) == scripts);
    CHECK(unlink(path) == 0);
    // What is something else by its bytes is no script, nor a manifest.
    static const char *const names[] = {"film.avs", "film.mpd"};
    int64_t mkv_len = 0;
    uint8_t *mkv_data = slurp(at(path, "a.mkv"), &mkv_len);
    for (int i = 0; i < 2; i++) {
        rewrite(at(other, names[i]), mkv_data, (size_t)mkv_len);
        EQ(closed(reader(other, 1, 0)), 1);
        CHECK(unlink(other) == 0);
    }
    free(mkv_data);
    printf("ok files that would connect%s\n", scripts ? " or run" : "");
}

#if defined(__APPLE__) && TARGET_OS_OSX
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>

// Whether the chip of this Mac decodes films of a codec at all, by the word of the system. FFmpeg's libraries have VideoToolbox
// loaded.
static int vt_decodes(CMVideoCodecType codec) {
    __typeof__(&VTIsHardwareDecodeSupported) asked;
    void *found = dlsym(RTLD_DEFAULT, "VTIsHardwareDecodeSupported");
    CHECK(found != NULL);
    memcpy(&asked, &found, sizeof(asked));
    return asked(codec) ? 1 : 0;
}

// Whether this is a Mac without a chip for H.264, or with `hevc` for HEVC, as a virtual one is. It has the device all the same:
// that takes no H.264 then, and has Apple's software decode HEVC.
static int lacks_chip(int hevc) { return !vt_decodes(hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264); }
#else
#define lacks_chip(hevc) 0
#endif

#include "pion_ffmpeg_bsf_test.h"
#include "pion_ffmpeg_surface_test.h"
#if !WITH_TSAN
#include "pion_ffmpeg_captions_test.h"
#endif
#include "pion_ffmpeg_command_test.h"
#if !WITH_TSAN
#include "pion_ffmpeg_faults_test.h"
#endif
#include "pion_ffmpeg_input_test.h"
#include "pion_ffmpeg_cut_test.h"
#include "pion_ffmpeg_subs_test.h"
#include "pion_ffmpeg_outlet_test.h"
#include "pion_ffmpeg_streams_test.h"
#if !WITH_TSAN
#include "pion_ffmpeg_tag_test.h"
#include "pion_ffmpeg_display_test.h"
#endif
#include "pion_ffmpeg_packets_test.h"
#include "pion_ffmpeg_av1_test.h"
#if !WITH_TSAN
#include "pion_ffmpeg_opengop_test.h"
#endif
#include "pion_ffmpeg_transcode_test.h"
#include "pion_ffmpeg_sets_test.h"
#include "pion_ffmpeg_stsd_test.h"
#include "pion_ffmpeg_hw_tc_test.h"
#include "pion_ffmpeg_ahead_test.h"
#include "pion_ffmpeg_videos_test.h"
#include "pion_ffmpeg_spread_test.h"
#include "pion_ffmpeg_rest_test.h"
#include "pion_ffmpeg_why_test.h"
#include "pion_ffmpeg_sound_test.h"
#include "pion_ffmpeg_crew_test.h"
#include "pion_ffmpeg_rgba_test.h"
#if !WITH_TSAN
#include "pion_ffmpeg_yuv_test.h"
#endif
#include "pion_ffmpeg_scopes_test.h"
#if !WITH_TSAN
#include "pion_ffmpeg_random_test.h"
#endif
#include "pion_ffmpeg_imm_test.h"
#include "pion_ffmpeg_list_test.h"
#include "pion_ffmpeg_nvidia_test.h"
#include "pion_ffmpeg_keyframes_test.h"
#include "pion_ffmpeg_fonts_test.h"

static void test_encoders(void) {
    test_encoder("h264_vaapi", ""); // through a device's memory, as the next one
    test_encoder("h264_videotoolbox", "videotoolbox_vld");
    test_encoder("h264_mf", "");
    test_encoder("h264_mediacodec", "");
    test_encoder("hevc_videotoolbox", "");
    test_encoder("h264_nvenc", "");
    test_encoder("hevc_nvenc", "");
}

static void test_cues_in_steps(void) {
    for (int slow = 1; slow <= 25; slow += 24) {
        test_cues_in_step(slow);
    }
}

static void probe_fps_file(const char *path, int64_t *num, int64_t *den, AVRational *raw_guess) {
    AVFormatContext *fmt = NULL;
    EQ(avformat_open_input(&fmt, path, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(fmt, NULL) >= 0);
    *raw_guess = av_guess_frame_rate(fmt, fmt->streams[0], NULL);
    avformat_close_input(&fmt);

    int64_t r = reader(path, 0, 0);
    CHECK(r > 0);
    int64_t info[16];
    char codec[PION_FFMPEG_NAME_CAP], pix[PION_FFMPEG_NAME_CAP];
    EQ(pion_ffmpeg_reader_stream(r, 0, info, codec, pix), 0);
    *num = info[3];
    *den = info[4];
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// A film whose picture `i` is shown at `pts[i]`, and of which the `i`th to be decoded has `dts[i]`.
static void timed_video(const char *path, const char *format, const char *options, int tb_den,
                        const int64_t *pts, const int64_t *dts, int n, int gop, int bf) {
    const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    CHECK(enc != NULL);
    AVFormatContext *out = NULL;
    CHECK(avformat_alloc_output_context2(&out, NULL, format, path) >= 0);
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL);
    AVCodecContext *cc = avcodec_alloc_context3(enc);
    CHECK(cc != NULL);
    cc->width = 64;
    cc->height = 64;
    cc->pix_fmt = AV_PIX_FMT_YUV420P;
    cc->time_base = (AVRational){1, 30}; // MPEG-4 ASP caps vop_time_increment_resolution at 65535
    cc->gop_size = gop;
    cc->max_b_frames = bf;
    cc->qmin = cc->qmax = 8;
    if ((out->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        cc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    AVDictionary *config = NULL;
    EQ(av_dict_set(&config, "sc_threshold", "1000000000", 0), 0);
    EQ(avcodec_open2(cc, enc, &config), 0);
    av_dict_free(&config);
    EQ(avcodec_parameters_from_context(st->codecpar, cc), 0);
    AVRational src_tb = {1, tb_den};
    st->time_base = src_tb;
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0);
    AVDictionary *opts = NULL;
    EQ(av_dict_parse_string(&opts, options, "=", " ", 0), 0);
    CHECK(avformat_write_header(out, &opts) >= 0);
    EQ(av_dict_count(opts), 0);
    av_dict_free(&opts);

    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    CHECK(f != NULL && pkt != NULL);
    f->format = cc->pix_fmt;
    f->width = cc->width;
    f->height = cc->height;
    EQ(av_frame_get_buffer(f, 0), 0);
    for (int i = 0, order = 0; i <= n; i++) {
        if (i < n) {
            EQ(av_frame_make_writable(f), 0);
            memset(f->data[0], 64 + (i % 64), (size_t)f->linesize[0] * (size_t)f->height);
            memset(f->data[1], 128, (size_t)f->linesize[1] * (size_t)(f->height / 2));
            memset(f->data[2], 128, (size_t)f->linesize[2] * (size_t)(f->height / 2));
            f->pts = i;
        }
        EQ(avcodec_send_frame(cc, i < n ? f : NULL), 0);
        while (avcodec_receive_packet(cc, pkt) == 0) {
            CHECK(pkt->pts >= 0 && pkt->pts < n && order < n);
            pkt->pts = pts[pkt->pts];
            pkt->dts = dts[order++];
            pkt->stream_index = 0;
            av_packet_rescale_ts(pkt, src_tb, st->time_base);
            EQ(av_interleaved_write_frame(out, pkt), 0);
            av_packet_unref(pkt);
        }
    }
    CHECK(av_write_trailer(out) >= 0);
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&cc);
    avio_closep(&out->pb);
    avformat_free_context(out);
}

static void write_timed_video(const char *path, const char *format, const char *options, int tb_den,
                              const int64_t *pts, int n) {
    timed_video(path, format, options, tb_den, pts, pts, n, 30, 0);
}

static void test_frame_rate(void) {
    char path[512];
    int64_t pts[400];
    int64_t num = 0, den = 0;
    AVRational raw = {0, 1};

    // 1. Constant 30 fps (tb=1/15360, step=512) with 2 uneven seam intervals (128, 384) -> guessed 120, fixed to 30/1.
    pts[0] = 0;
    for (int i = 1; i < 120; i++) {
        int64_t dt = i == 5 ? 128 : i == 6 ? 384 : 512;
        pts[i] = pts[i - 1] + dt;
    }
    write_timed_video(at(path, "fps30.mp4"), "mp4", NULL, 15360, pts, 120);
    probe_fps_file(path, &num, &den, &raw);
    CHECK(av_q2d(raw) > 100.0);
    EQ(num, 30);
    EQ(den, 1);
    CHECK(unlink(path) == 0);

    // 2. 29.97 (30000/1001), 23.976 (24000/1001), 59.94 (60000/1001) each with uneven seam intervals.
    // Put the seam early (i=5,6) so avformat_find_stream_info sees it before its 20-frame / 1s window ends,
    // and use tb = NTSCS[k] * 2 with normal step 2002 and seam 1001 + 3003 so gcd = 1001 and raw = 2x true fps.
    static const int NTSCS[3] = {30000, 24000, 60000};
    for (int k = 0; k < 3; k++) {
        int tb = NTSCS[k] * 2;
        pts[0] = 0;
        for (int i = 1; i < 120; i++) {
            int64_t dt = i == 5 ? 1001 : i == 6 ? 3003 : 2002;
            pts[i] = pts[i - 1] + dt;
        }
        write_timed_video(at(path, "fps_ntsc.mp4"), "mp4", NULL, tb, pts, 120);
        probe_fps_file(path, &num, &den, &raw);
        CHECK(av_q2d(raw) > (double)NTSCS[k] / 1001.0 * 1.5);
        EQ(num, NTSCS[k]);
        EQ(den, 1001);
        CHECK(unlink(path) == 0);
    }

    // 3. Millisecond timebase (1/1000) 29.97 fps (33/33/34 ms) with an early half-frame splice phase shift
    // (dt[5]=18 ms, shifting all later frames by -16 ms -> variance > 0.04 so avformat cannot fit 30000/1001,
    // guessing >= 59.94 fps) -> mean inverse ~29.970 snaps within 0.05% to exact 30000/1001 (not median 30.30).
    pts[0] = 0;
    for (int i = 1; i < 300; i++) {
        pts[i] = (int64_t)((i * 1001 + 15) / 30) - (i >= 5 ? 16 : 0);
    }
    write_timed_video(at(path, "fps_ms.mp4"), "mp4", NULL, 1000, pts, 300);
    probe_fps_file(path, &num, &den, &raw);
    CHECK(av_q2d(raw) > 50.0);
    EQ(num, 30000);
    EQ(den, 1001);
    CHECK(unlink(path) == 0);

    // 4. Genuine VFR screen recording: 1s @ 60 fps + 4s @ 30 fps + 1s @ 60 fps + 4s @ 30 fps
    // (120 @ 60 fps + 240 @ 30 fps, avg 36 fps, r_frame_rate 60 fps, only 67% in band) -> MUST stay 60/1.
    pts[0] = 0;
    for (int i = 1; i < 360; i++) {
        int fast = i <= 60 || (i > 180 && i <= 240);
        pts[i] = pts[i - 1] + (fast ? 1000 : 2000);
    }
    write_timed_video(at(path, "fps_vfr.mp4"), "mp4", NULL, 60000, pts, 360);
    probe_fps_file(path, &num, &den, &raw);
    EQ(num, 60);
    EQ(den, 1);
    CHECK(unlink(path) == 0);

    // 5. Matroska (incomplete keyframe-only Cues): stays unchanged (matches av_guess_frame_rate).
    pts[0] = 0;
    for (int i = 1; i < 120; i++) {
        int64_t dt = i == 25 ? 10 : i == 26 ? 23 : 33;
        pts[i] = pts[i - 1] + dt;
    }
    write_timed_video(at(path, "fps_mkv.mkv"), "matroska", NULL, 1000, pts, 120);
    probe_fps_file(path, &num, &den, &raw);
    EQ(num, raw.num);
    EQ(den, raw.den);
    CHECK(unlink(path) == 0);

    // 6. Fragmented MP4 (empty_moov, incomplete index): stays unchanged (matches av_guess_frame_rate).
    pts[0] = 0;
    for (int i = 1; i < 120; i++) {
        int64_t dt = i == 25 ? 128 : i == 26 ? 384 : 512;
        pts[i] = pts[i - 1] + dt;
    }
    write_timed_video(at(path, "fps_frag.mp4"), "mp4", "movflags=frag_keyframe+empty_moov", 15360, pts, 120);
    probe_fps_file(path, &num, &den, &raw);
    EQ(num, raw.num);
    EQ(den, raw.den);
    CHECK(unlink(path) == 0);

    printf("ok frame rate\n");
}

static void test_video_skip_before(void) {
    char path[512];
    // 1. B-frames (mpeg4, bf=2, g=12) + uncompressed audio (pcm_s16le):
    //    reference pass collects every video frame's pts, first 64 RGBA bytes, and total audio bytes.
    make(at(path, "skip_bf.mkv"), NAMES("matroska\0\0mpeg4\0\0g=12\nbf=2\0pcm_s16le\0"), 4000000);
    int64_t ref_pts[FRAMES + 8];
    uint8_t ref_px[FRAMES + 8][64];
    int ref_v = 0;
    int64_t ref_audio_bytes = 0;
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    cfg[PION_FFMPEG_RCFG_AUDIO] = 1;
    cfg[PION_FFMPEG_RCFG_THREADS] = 1;
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    int64_t info[9], got = 0;
    uint8_t *out = NULL;
    while ((got = pion_ffmpeg_reader_next(h, &out, info)) > 0) {
        if (info[0] == 1) {
            CHECK(ref_v < FRAMES + 8);
            ref_pts[ref_v] = info[1];
            memcpy(ref_px[ref_v], out, got >= 64 ? 64 : (size_t)got);
            ref_v++;
        } else if (info[0] == 2) {
            ref_audio_bytes += got;
        }
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    CHECK(ref_v >= 20 && ref_audio_bytes > 0);
    EQ(pion_ffmpeg_reader_close(h), 0);

    // 2. Skip first ~10 frames (threshold = ref_pts[10]), then clear threshold mid-stream and verify
    //    kept frames match reference RGBA pixels identically and zero audio bytes are lost.
    int64_t cutoff = ref_pts[10];
    h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    EQ(pion_ffmpeg_reader_skip_video(h, cutoff), 0);
    int got_v = 0, cleared = 0;
    int64_t got_audio_bytes = 0;
    int64_t first_kept_pts = -1;
    while ((got = pion_ffmpeg_reader_next(h, &out, info)) > 0) {
        if (info[0] == 1) {
            int64_t pts = info[1], dur = info[2];
            if (first_kept_pts < 0) {
                first_kept_pts = pts;
                CHECK(pts >= cutoff || pts + dur > cutoff);
            }
            // Match against reference frame with same pts and verify pixel-exact output (B-frame refs intact).
            int idx = -1;
            for (int i = 0; i < ref_v; i++) {
                if (ref_pts[i] == pts) {
                    idx = i;
                    break;
                }
            }
            CHECK(idx >= 0);
            CHECK(memcmp(ref_px[idx], out, got >= 64 ? 64 : (size_t)got) == 0);
            got_v++;
            if (!cleared && got_v == 3) {
                EQ(pion_ffmpeg_reader_skip_video(h, PION_FFMPEG_UNKNOWN), 0);
                cleared = 1;
            }
        } else if (info[0] == 2) {
            got_audio_bytes += got;
        }
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    int64_t skipped = pion_ffmpeg_reader_take_skipped_video(h);
    CHECK(skipped > 0);
    EQ(skipped + got_v, ref_v);
    EQ(pion_ffmpeg_reader_take_skipped_video(h), 0); // take resets counter
    EQ(got_audio_bytes, ref_audio_bytes);            // audio completely untouched

    // 3. When threshold is past EOF, the final video frame is still emitted at EOF
    //    (with exact PTS and pixels) so playback always rests on the last picture.
    EQ(pion_ffmpeg_reader_seek(h, 0), 0);
    EQ(pion_ffmpeg_reader_skip_video(h, ref_pts[ref_v - 1] + 1000000), 0);
    int eof_v = 0;
    int64_t eof_pts = -1;
    while ((got = pion_ffmpeg_reader_next(h, &out, info)) > 0) {
        if (info[0] == 1) {
            eof_v++;
            eof_pts = info[1];
            EQ(memcmp(out, ref_px[ref_v - 1], got >= 64 ? 64 : (size_t)got), 0);
        }
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(eof_v, 1);
    EQ(eof_pts, ref_pts[ref_v - 1]);
    EQ(pion_ffmpeg_reader_take_skipped_video(h), ref_v - 1);

    // 4. Seek clears video_skip_before so frame 0 is returned normally.
    EQ(pion_ffmpeg_reader_skip_video(h, ref_pts[ref_v - 1] + 1000000), 0);
    EQ(pion_ffmpeg_reader_seek(h, 0), 0);
    int saw_first = 0;
    while ((got = pion_ffmpeg_reader_next(h, &out, info)) > 0) {
        if (info[0] == 1) {
            EQ(info[1], ref_pts[0]);
            saw_first = 1;
            pion_ffmpeg_free(out);
            break;
        }
        pion_ffmpeg_free(out);
    }
    CHECK(saw_first);
    EQ(pion_ffmpeg_reader_close(h), 0);

    // 4. Invalid handle returns BAD_HANDLE.
    EQ(pion_ffmpeg_reader_skip_video(0, 1000), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_take_skipped_video(0), PION_FFMPEG_E_BAD_HANDLE);

#if defined(PION_FFMPEG_TESTING)
    // 5. Hardware-decode mid-stream failure while video_skip_before is active:
    //    frames already skipped must not be re-emitted or double-counted on software replay.
    int64_t hw_cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    hw_cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    hw_cfg[PION_FFMPEG_RCFG_AUDIO] = 1;
    hw_cfg[PION_FFMPEG_RCFG_THREADS] = 1;
    hw_cfg[PION_FFMPEG_RCFG_HARDWARE] = 1;
    pion_ffmpeg_test_device_fails(12, -1, 0);
    h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), hw_cfg);
    CHECK(h > 0);
    CHECK(pion_ffmpeg_test_has_device(h) != 0);
    EQ(pion_ffmpeg_reader_skip_video(h, cutoff), 0);
    int hw_v = 0;
    int64_t hw_audio = 0;
    while ((got = pion_ffmpeg_reader_next(h, &out, info)) > 0) {
        if (info[0] == 1) {
            int64_t pts = info[1], dur = info[2];
            CHECK(pts >= cutoff || pts + dur > cutoff);
            hw_v++;
        } else if (info[0] == 2) {
            hw_audio += got;
        }
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(pion_ffmpeg_test_has_device(h), 0); // really fell back to software mid-stream
    int64_t hw_skipped = pion_ffmpeg_reader_take_skipped_video(h);
    CHECK(hw_skipped > 0);
    EQ(hw_skipped + hw_v, ref_v);
    EQ(hw_audio, ref_audio_bytes);
    pion_ffmpeg_test_device_fails(-1, -1, 0);
    EQ(pion_ffmpeg_reader_close(h), 0);
#endif

    CHECK(unlink(path) == 0);
    printf("ok video skip before\n");
}

static void test_video_decode_catchup(void) {
    // 1. MP4, MKV, WebM (when built), MPEG-TS, and FLV (when built) — FRAMES (50) frames at 25fps (2.0s), g=20 -> keyframes at 0, 800ms, 1600ms.
    char mp4[512], mkv[512], webm[512], ts[512], flv[512];
    int has_webm = takes(PLAIN, 2, 3) && av_guess_format("webm", NULL, NULL) != NULL &&
                   avcodec_find_encoder_by_name("libvpx") != NULL &&
                   avcodec_find_encoder_by_name("libopus") != NULL;
    int has_flv = takes(PLAIN, 4, 3) && av_guess_format("flv", NULL, NULL) != NULL &&
                  avcodec_find_encoder_by_name("flv") != NULL;
    make(at(mp4, "catchup.mp4"), NAMES("mp4\0\0mpeg4\0\0g=20\nbf=2\0" AAC), 4000000);
    make(at(mkv, "catchup.mkv"), NAMES("matroska\0\0mpeg4\0\0g=20\nbf=2\0pcm_s16le\0"), 4000000);
    if (has_webm) {
        make(at(webm, "catchup.webm"), NAMES("webm\0\0libvpx\0\0g=20\0libopus\0"), 4000000);
    }
    make(at(ts, "catchup.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=20\nbf=2\0mp2\0"), 4000000);
    if (has_flv) {
        make(at(flv, "catchup.flv"), NAMES("flv\0\0flv\0\0g=20\0" AAC), 4000000);
    }

    int64_t rcfg[PION_FFMPEG_RCFG_CELLS] = {0};
    rcfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    rcfg[PION_FFMPEG_RCFG_THREADS] = 1;
    uint8_t *out = NULL;
    int64_t info[9];
    int64_t got;

    // Reference count (DEFAULT).
    int64_t rh = pion_ffmpeg_reader_open(mp4, (int64_t)strlen(mp4), rcfg);
    CHECK(rh > 0);
    int ref_v = 0;
    int64_t last_pts = 0;
    while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
        if (info[0] == 1) {
            ref_v++;
            last_pts = info[1];
        }
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(ref_v, FRAMES);
    EQ(pion_ffmpeg_reader_close(rh), 0);

    // 2. DISCARD_NONREF skips B-frames (< ref_v, > 0).
    rh = pion_ffmpeg_reader_open(mp4, (int64_t)strlen(mp4), rcfg);
    CHECK(rh > 0);
    EQ(pion_ffmpeg_reader_video_discard(rh, PION_FFMPEG_DISCARD_NONREF), 0);
    int nonref_v = 0;
    while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
        if (info[0] == 1) nonref_v++;
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    CHECK(nonref_v > 0 && nonref_v < ref_v);

    // 3. seek resets discard back to DEFAULT -> full ref_v frames again.
    EQ(pion_ffmpeg_reader_seek(rh, 0), 0);
    int after_seek_v = 0;
    while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
        if (info[0] == 1) after_seek_v++;
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(after_seek_v, ref_v);

    // 4. seek_keyframe(200ms) on MP4 jumps forward directly to a keyframe >= 200ms.
    EQ(pion_ffmpeg_reader_seek(rh, 0), 0);
    EQ(pion_ffmpeg_reader_seek_keyframe(rh, 200000), 1);
    got = pion_ffmpeg_reader_next(rh, &out, info);
    CHECK(got > 0);
    EQ(info[0], 1);
    CHECK(info[1] >= 200000);
    pion_ffmpeg_free(out);

    // 5. seek_keyframe past end returns 0 and leaves the reader intact.
    EQ(pion_ffmpeg_reader_seek_keyframe(rh, last_pts + 500000), 0);
    got = pion_ffmpeg_reader_next(rh, &out, info);
    CHECK(got > 0);
    EQ(info[0], 1);
    pion_ffmpeg_free(out);

    // 5b. Extended video discard modes: BIDIR, NONINTRA, NONKEY, ALL.
    EQ(pion_ffmpeg_reader_seek(rh, 0), 0);
    EQ(pion_ffmpeg_reader_video_discard(rh, PION_FFMPEG_DISCARD_BIDIR), 0);
    int bidir_v = 0;
    while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
        if (info[0] == 1) bidir_v++;
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    CHECK(bidir_v > 0 && bidir_v < ref_v);

    EQ(pion_ffmpeg_reader_seek(rh, 0), 0);
    EQ(pion_ffmpeg_reader_video_discard(rh, PION_FFMPEG_DISCARD_NONINTRA), 0);
    int nonintra_v = 0;
    while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
        if (info[0] == 1) nonintra_v++;
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    CHECK(nonintra_v > 0 && nonintra_v <= bidir_v && nonintra_v < ref_v);

    EQ(pion_ffmpeg_reader_seek(rh, 0), 0);
    EQ(pion_ffmpeg_reader_video_discard(rh, PION_FFMPEG_DISCARD_NONKEY), 0);
    int nonkey_v = 0;
    while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
        if (info[0] == 1) nonkey_v++;
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    CHECK(nonkey_v > 0 && nonkey_v <= nonintra_v);

    EQ(pion_ffmpeg_reader_seek(rh, 0), 0);
    EQ(pion_ffmpeg_reader_video_discard(rh, PION_FFMPEG_DISCARD_ALL), 0);
    int all_v = 0;
    while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
        if (info[0] == 1) all_v++;
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(all_v, 0);

    // 6. Error handling.
    EQ(pion_ffmpeg_reader_video_discard(rh, -1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_video_discard(rh, 6), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_video_discard(0, PION_FFMPEG_DISCARD_NONREF), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_seek_keyframe(rh, -1), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_seek_keyframe(0, 200000), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_reader_close(rh), 0);

    // 7. Across MP4, MKV, WebM, MPEG-TS, and FLV (video + audio):
    //    (a) seek_keyframe between the last keyframe (1600ms) and duration (2000ms) returns 0 and
    //        preserves exact video + audio frame counts and timestamps both mid-stream and before reading any frame;
    //    (b) after hitting EOF, seek_keyframe(200ms) clears eof and old video_skip_before, returns 1,
    //        and lands on a keyframe >= 200ms.
    const char *files[5] = {mp4, mkv, webm, ts, flv};
    int64_t avcfg[PION_FFMPEG_RCFG_CELLS] = {0};
    avcfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    avcfg[PION_FFMPEG_RCFG_AUDIO] = 1;
    avcfg[PION_FFMPEG_RCFG_RATE] = 48000;
    avcfg[PION_FFMPEG_RCFG_CHANNELS] = 2;
    avcfg[PION_FFMPEG_RCFG_THREADS] = 1;
    for (int fi = 0; fi < 5; fi++) {
        if (!takes(PLAIN, fi, 3) || (fi == 2 && !has_webm) || (fi == 4 && !has_flv)) {
            continue;
        }
        // Reference counts and timestamps without any seek_keyframe call.
        int64_t ref_v_pts[FRAMES + 16];
        int64_t ref_a_pts[512];
        rh = pion_ffmpeg_reader_open(files[fi], (int64_t)strlen(files[fi]), avcfg);
        CHECK(rh > 0);
        int rv = 0, ra = 0;
        while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
            if (info[0] == 1) {
                CHECK(rv < FRAMES + 16);
                ref_v_pts[rv++] = info[1];
            } else if (info[0] == 2) {
                CHECK(ra < 512);
                ref_a_pts[ra++] = info[1];
            }
            pion_ffmpeg_free(out);
        }
        EQ(got, 0);
        CHECK(rv == FRAMES && ra > 0);
        EQ(pion_ffmpeg_reader_close(rh), 0);

        // (a1) Mid-stream miss (after last keyframe 1600ms, strictly before 2000ms duration).
        rh = pion_ffmpeg_reader_open(files[fi], (int64_t)strlen(files[fi]), avcfg);
        CHECK(rh > 0);
        int mv = 0, ma = 0;
        while (mv < 5 && (got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
            if (info[0] == 1) {
                EQ(info[1], ref_v_pts[mv]);
                mv++;
            } else if (info[0] == 2) {
                EQ(info[1], ref_a_pts[ma]);
                ma++;
            }
            pion_ffmpeg_free(out);
        }
        EQ(mv, 5);
        EQ(pion_ffmpeg_reader_seek_keyframe(rh, 1760000), 0);
        while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
            if (info[0] == 1) {
                CHECK(mv < rv);
                EQ(info[1], ref_v_pts[mv]);
                mv++;
            } else if (info[0] == 2) {
                CHECK(ma < ra);
                EQ(info[1], ref_a_pts[ma]);
                ma++;
            }
            pion_ffmpeg_free(out);
        }
        EQ(got, 0);
        EQ(mv, rv);
        EQ(ma, ra);
        EQ(pion_ffmpeg_reader_close(rh), 0);

        // (a2) Miss before reading any frame at all (also catches pre-0 Opus first-frame drop).
        rh = pion_ffmpeg_reader_open(files[fi], (int64_t)strlen(files[fi]), avcfg);
        CHECK(rh > 0);
        EQ(pion_ffmpeg_reader_seek_keyframe(rh, 1760000), 0);
        int zv = 0, za = 0;
        while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
            if (info[0] == 1) {
                CHECK(zv < rv);
                EQ(info[1], ref_v_pts[zv]);
                zv++;
            } else if (info[0] == 2) {
                if (fi != 2 && fi != 4) {
                    CHECK(za < ra);
                    EQ(info[1], ref_a_pts[za]);
                }
                za++;
            }
            pion_ffmpeg_free(out);
        }
        EQ(got, 0);
        EQ(zv, rv);
        if (fi == 2 || fi == 4) {
            CHECK(za >= ra - 1 && za <= ra);
        } else {
            EQ(za, ra);
        }

        // (b) After hitting EOF, seek_keyframe(200ms) clears eof and old video_skip_before.
        EQ(pion_ffmpeg_reader_skip_video(rh, 1500000), 0);
        EQ(pion_ffmpeg_reader_seek_keyframe(rh, 200000), 1);
        int64_t first_v_pts = -1;
        while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
            int kind = (int)info[0];
            int64_t pts = info[1];
            pion_ffmpeg_free(out);
            if (kind == 1) {
                first_v_pts = pts;
                break;
            }
        }
        CHECK(first_v_pts >= 200000 && first_v_pts < 1500000);
        EQ(pion_ffmpeg_reader_close(rh), 0);

        // (c) Jump-succeed -> read 0 frames -> second jump misses: output must match a single jump.
        int64_t j1_v_pts[FRAMES + 16];
        int64_t j1_a_pts[512];
        rh = pion_ffmpeg_reader_open(files[fi], (int64_t)strlen(files[fi]), avcfg);
        CHECK(rh > 0);
        EQ(pion_ffmpeg_reader_seek_keyframe(rh, 200000), 1);
        int j1v = 0, j1a = 0;
        while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
            if (info[0] == 1) {
                CHECK(j1v < FRAMES + 16);
                j1_v_pts[j1v++] = info[1];
            } else if (info[0] == 2) {
                CHECK(j1a < 512);
                j1_a_pts[j1a++] = info[1];
            }
            pion_ffmpeg_free(out);
        }
        EQ(got, 0);
        CHECK(j1v > 0 && j1v < rv);
        EQ(pion_ffmpeg_reader_close(rh), 0);

        rh = pion_ffmpeg_reader_open(files[fi], (int64_t)strlen(files[fi]), avcfg);
        CHECK(rh > 0);
        EQ(pion_ffmpeg_reader_seek_keyframe(rh, 200000), 1);
        EQ(pion_ffmpeg_reader_seek_keyframe(rh, 1760000), 0);
        int j2v = 0, j2a = 0;
        while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
            if (info[0] == 1) {
                CHECK(j2v < j1v);
                EQ(info[1], j1_v_pts[j2v]);
                j2v++;
            } else if (info[0] == 2) {
                CHECK(j2a < j1a);
                EQ(info[1], j1_a_pts[j2a]);
                j2a++;
            }
            pion_ffmpeg_free(out);
        }
        EQ(got, 0);
        EQ(j2v, j1v);
        EQ(j2a, j1a);
        EQ(pion_ffmpeg_reader_close(rh), 0);
    }

    // 8. Single-keyframe MPEG-TS: seek_keyframe past keyframe 0 must return 0 (never 1 with 0 video frames).
    char ts1[512];
    make(at(ts1, "catchup_onekey.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=100\nbf=0\nsc_threshold=1000000000\0mp2\0"), 4000000);
    rh = pion_ffmpeg_reader_open(ts1, (int64_t)strlen(ts1), rcfg);
    CHECK(rh > 0);
    EQ(pion_ffmpeg_reader_seek_keyframe(rh, 400000), 0);
    int ts1_v = 0;
    while ((got = pion_ffmpeg_reader_next(rh, &out, info)) > 0) {
        if (info[0] == 1) ts1_v++;
        pion_ffmpeg_free(out);
    }
    EQ(got, 0);
    EQ(ts1_v, FRAMES);
    EQ(pion_ffmpeg_reader_close(rh), 0);

    CHECK(unlink(mp4) == 0);
    CHECK(unlink(mkv) == 0);
    if (has_webm) {
        CHECK(unlink(webm) == 0);
    }
    CHECK(unlink(ts) == 0);
    if (has_flv) {
        CHECK(unlink(flv) == 0);
    }
    CHECK(unlink(ts1) == 0);
    printf("ok video decode catchup\n");
}

// Grey pictures of 32x32, each brighter than the one before, made with x264 and x265: FFmpeg itself has no encoder for these two. The
// second keyframe of the H.264, and each but the first of the HEVC, has three pictures behind it that are shown before it.
static const char UNDATED_H264[] =
    "AAAAAWdkAAqs2UloQAAAAwBAAAAMg8SJZYAAAAABaOviyyLAAAABZYiEAP/+5UXmWRccwgrWJPEAAAABQZokbH/+UwlUn//Hn/8/Z7xpwAAAAAFBnkI4"
    "r52BAAAAAQGeYTRJ/6KAAAAAAQGeY2pJ/6KBAAAAAUGaaEmoQWiZTA//qUH///qoxCq46beOl4JxfQAAAAFBnoYFES1/nYEAAAABAZ6lNEn/ooEAAAAB"
    "AZ6nakn/ooAAAAABZ2QACqzZSWhAAAADAEAAAAyDxIllgAAAAAFo6+LLIsAAAAEGBgHEgAAAAUGIqwP//uVF5ljBywgrWJPAAAAAAUGeykUVLX+dgQAA"
    "AAEBnuk0Sf+igAAAAAEBnutqSf+igAAAAAFBmvB6JlEX//7/aO///zy9w42X1NkAAAABQZ8OOK+dgQAAAAEBny00Sf+igQAAAAEBny9qSf+igAAAAAFB"
    "mzRJqEFsmUwP//7+hH///OGnaq42X1NgAAAAAUGfUgUVLX+dgQAAAAEBn3E0Sf+igAAAAAEBn3NqSf+igAAAAAFBm3dJqEFsmUwP//7/aO////cONl9T"
    "YQAAAAFBn5UFFS1/nYAAAAABAZ+2akn/ooEAAAABZ2QACqzZSWhAAAADAEAAAAyDxIllgAAAAAFo6+LLIsAAAAFliIQA//7lReZSgMIK1iTxAAAAAUGa"
    "JGx//H5maVtFWLfAAAAAAUGeQjivnYEAAAABAZ5hNEn/ooAAAAABAZ5jakn/ooEAAAABQZpoSahBaJlMD//+/2jv//8jcONl9TcAAAABQZ6GBREtf52B"
    "AAAAAQGepTRJ/6KBAAAAAQGep2pJ/6KAAAAAAUGaq0moQWyZTA///v6Ef//86KdqrjZfU2AAAAABQZ7JBRUtf52BAAAAAQGe6mpJ/6KAAAAAAWdkAAqs"
    "2UloQAAAAwBAAAAMg8SJZYAAAAABaOviyyLAAAABZYiCAD/+5UXmWCaRCCtYk8AAAAABQZokbH/+/oR///z2KdqrjZfU2QAAAAFBnkI4r52BAAAAAQGe"
    "YTRJ/6KBAAAAAQGeY2pJ/6KAAAAAAUGaaEmoQWiZTA///v9o7///PkNw42X1NgAAAAFBnoYFES1/nYEAAAABAZ6lNEn/ooAAAAABAZ6nakn/ooAAAAAB"
    "QZqrSahBbJlMD//+UwlUn//Hif8/Z7xpwQAAAAFBnskFFS1/nYAAAAABAZ7qakn/ooE=";
static const char UNDATED_HEVC[] =
    "AAAAAUABDAH//wFgAAADAJAAAAMAAAMAHpWUCQAAAAFCAQEBYAAAAwCQAAADAAADAB6gQghZZWWrba5oCAAAAwAIAAADAMhAAAAAAUQBwXGxEgAAASgB"
    "rxeA+TT/+c1ACYrr8AAAAAECAdAhSeEMl+A86jzOy72J4AAAAAECAeBElXgQwtCZd8AAAAABAAHgJP1+iIYHgJMcgAAAAAEAAeBmtf1BDA2THIAAAAAB"
    "AgHQQJJVfcQwJUDgPOo8zsu9ieAAAAABAgHgwiVVX3BDALyZd8AAAAABAAHgpvXX0iIYBoCTHIAAAAABAAHg4i1X9wQwDZMcgAAAAAFAAQwB//8BYAAA"
    "AwCQAAADAAADAB6VlAkAAAABQgEBAWAAAAMAkAAAAwAAAwAeoEIIWWVlq22uaAgAAAMACAAAAwDIQAAAAAFEAcFxsRIAAAEqAawwWQiJxaD5NP/1MAAJ"
    "iuvwAAAAARIB4UIlUlfcEMAtmXfAAAAAARAB4Sb119IiGAeAkxyAAAAAARAB4WItV/cEMA+THIAAAAABAgHQgUnhDJXgPOo8zsu9ieAAAAABAgHhxJV4"
    "EMLwmXfAAAAAAQAB4aT9foiGBoCTHIAAAAABAAHh5rX9QQwNkxyAAAAAAQIB0KCSVX3EMCVA4DzqPM7LvYngAAAAAQIB4kIlVV9wQwC8mXfAAAAAAQAB"
    "4ib119IiGAeAkxyAAAAAAQAB4mItV/cEMA+THIAAAAABQAEMAf//AWAAAAMAkAAAAwAAAwAelZQJAAAAAUIBAQFgAAADAJAAAAMAAAMAHqBCCFllZatt"
    "rmgIAAADAAgAAAMAyEAAAAABRAHBcbESAAABKgGsYFkIicXg+TT/u3ACYrr8AAAAARIB4sIlUlfcEMAvmXfAAAAAARAB4qb119IiGAaAkxyAAAAAARAB"
    "4uItV/cEMA2THIAAAAABAgHQ4UnhDJfv7fKYKCgkTAAAAAECAeNElXgQwvCZd8AAAAABAAHjJP1+iIYHgJMcgAAAAAEAAeNmtf1BDA+THIAAAAABAgHR"
    "AJJVfcQwJcDgPOo8zsu9ieAAAAABAgHjwiVVX3BDALyZd8AAAAABAAHjpvXX0iIYBoCTHIAAAAABAAHj4i1X9wQwD5McgAAAAAECAdEYt1VfcQwJcOA8"
    "6Yg7LvYngAAAAAECAeRCJVJ/cEMAtBoakQn29fAAAAABAAHkJvX/SIhgGpMcgA==";
// Of these the first four have one at most behind them that is shown before them, and the others two.
static const char UNDATED_GROWS[] =
    "AAAAAWdkAAqs7JbARAAAAwAEAAADAMg8SJTgAAAAAWjvjyyLAAABZYiEAK/+9nN8CmtOYJUsVZj/AAAAAUGaKGIV/4ejf/+OKxUrZTBiw+Fe0QEiDsAAAAAB"
    "AZ5EEK9awQAAAAFBmkxiFf+Ho3//LKZrkleYGJIgJEHYAAAAAWdkAAqs2UlsBEAAAAMAQAAADIPEiWWAAAAAAWjq48siwAAAAWWIhAAv//72rvzLKsF+lSzV"
    "hU+BAAAAAUGaJGxC/783+VAf/+P7L8FpkCCZ4AAAAAFBnkI4hf9VwQAAAAEBnmE0Qr9awAAAAAEBnmNEK/9awQAAAAFBmmheoQUmUwhf/783+VAf/+P5l8Fp"
    "kCCZ4QAAAAFBnoYFESwv/1XBAAAAAQGepTRCv1rBAAAAAQGep0Qr/1rAAAAAAUGarF6hBSZTCFf/vIfyKD//j9l79EJtMA4AAAABQZ7KBRUsL/9VwQAAAAEB"
    "nuk0Qr9awAAAAAEBnutEK/9awA==";
// All alike, with one keyframe: the places of all are of one count.
static const char UNDATED_COUNTS[] =
    "AAAAAWdkAAqsylewEQAAAwABAAADADIPEiWWAAAAAWjqg8siwAAAAWWIhAAEP/73gb8yfa8AAAABQZokWQ3//uAAAAABQZ5CDiHft4EAAAABAZ5gTRCvxIAA"
    "AAABAZ5gjRCvxIEAAAABAZ5gzRCvxIEAAAABAZ5hDRCvxIEAAAABAZ5hTRCvxIEAAAABAZ5hjRCvxIAAAAABAZ5hzRCvxIAAAAABAZ5iUQr/xIEAAAABAZ5i"
    "kQr/xIAAAAABAZ5i0Qr/xIAAAAABAZ5jEQr/xIEAAAABAZ5jUQr/xIEAAAABAZ5jkQr/xIEAAAABAZ5j0Qr/xIAAAAABAZ5kEQr/xIAAAAABQZplzSkQr/7B"
    "AAAAAUGehQFESwz/voAAAAABAZ6kjRCvxIAAAAABAZ6kzRCvxIEAAAABAZ6lUQr/xIAAAAABAZ6lkQr/xIE=";
// Three groups of five pictures, the later two open ones. The headers count the pictures with 5 bits, in the HEVC with 4: whoever
// counts on from elsewhere is off by a whole turn of that.
static const char UNDATED_TURNS_H264[] =
    "AAAAAWdkAAqs7JbARAAAAwAEAAADAMg8SJTgAAABaO6G8sAAAAFliIQD/7HAaz754DW3B/3zf9MYl70AAAFBmig/kBGG1Zv/8fG/+u9ZhGlL7NYOAAABAZ5F"
    "En+QgQAAAUGaUD+QEYbVm//x7v/uvKcDwnAAAAEBnm0Sf5CBAAABBgYBxIAAAAFBiJ0P/7HAaz754DUdv/fN/0xiXvEAAAFBmpzkpf+QEYbVm//x4f/uvKcD"
    "wnEAAAEBnrkSf5CBAAABQZqkP5ARhtWb//HD/7rynA8JwAAAAQGewRJ/kIAAAAEGBgHEgAAAAUGIsg//scBrPvngMj3/fN/0xiXvAAABQZrw5KX/kBGG1Zv/"
    "3/3XlOB4TgAAAQGfDRJ/kIAAAAFBmxg/kP+ZA29NTgeE4QAAAQGfNRJ/kIE=";
static const char UNDATED_TURNS_HEVC[] =
    "AAAAAUABDAH//wFgAAADAJAAAAMAAAMAHpEwJAAAAUIBAQFgAAADAJAAAAMAAAMAHqBCCF5E7kyvAWgIAAADAAgAAAMAyEAAAAFEAcFxoRIAAAEoAa9Y5mv/"
    "9nv4AAABAgHRFXhDCCHqGAwfwAAAAQAB4kv4IMy/IAAAAQIB0h1XhDCCMOoYDF3wAAABAAHma1+CDEC/IAAAASoBrUTInSDma//yLfgAAAECAdOVeEMIIeoY"
    "DF3wAAABAAHsS/ggzL8gAAABAgHUnVeEMIIw6hgMXfAAAAEAAfBrX4IMQL8gAAABKgGuhMidIOZr/+IXgAAAAQIB1hV4Qwgh6hgMXfAAAAEAAfZL+CDMvyAA"
    "AAECAdcdV4QwgjD1NXM4AAABAAH6a1+CDEC/IA==";
// H.264 whose pictures are two fields each, two of them behind each that are shown before it. The second group is an open one, and in
// the third the lower field comes first.
static const char UNDATED_FIELDS[] =
    "AAAAAWdNAB7spSgHixbLAAAAAWjePIAAAAABRYiEgCiYoAAh0yeAAAAAAUGaGCKicUAAQ6cT4AAAAAFBmjDConFAAEMvE+AAAAABQZo44qJxQABDLxPgAAAAAUGeUJ"
    "CobxQABDVw34AAAAABQZ5YsKhvFAAENXDfgAAAAAEBnnBRUN4oAAhv4b8AAAABAZ54cVDeKAAIb+G/AAAAAWdNAB7spSgHixbLAAAAAWjePIAAAAABBgYBxIAAAAAB"
    "QYicYomKAAIVsngAAAABQZp5oqJxQABCtxPgAAAAAUGekVCobxQABC3w34AAAAABQZ6ZcKhvFAAELfDfgAAAAAEBnrERUN4oAAhg4b8AAAABAZ65MVDeKAAIYOG/AA"
    "AAAUGaskKicUAAQkcT4AAAAAFBmrpionFAAEJHE+AAAAABQZ7SEKhvFAAEJvDfgAAAAAFBntowqG8UAAQm8N+AAAAAAQGe8dFQ3igACFHhvwAAAAEBnvnxUN4oAAhR"
    "4b8AAAABQZrywqJxQABB9xPgAAAAAUGa+uKicUAAQfcT4AAAAAEBnxKRUN4oAAhD4b8AAAABAZ8asVDeKAAIQ+G/AAAAAWdNAB7spSgHixbLAAAAAWjePIAAAAABRY"
    "iHAKJigACDnJ4AAAABQZoQIqJxQABBzxPgAAAAAUGaOMKicUAAQVcT4AAAAAFBmjDionFAAEFXE+AAAAABQZ5YkKhvFAAEF/DfgAAAAAFBnlCwqG8UAAQX8N+AAAAA"
    "AQGeeFFQ3igACDThvwAAAAEBnnBxUN4oAAg04b8AAAABQZp5AqJxQABBLxPgAAAAAUGacSKicUAAQS8T4A==";
// The same, but the seventh picture begins a new count without being a keyframe. The twelfth is one.
static const char UNDATED_ANEW[] =
    "AAAAAWdNAB7spSgHixbLAAAAAWjePIAAAAABRYiEgCiYoAAh0yeAAAAAAUGaGCKicUAAQ6cT4AAAAAFBmjDConFAAEMvE+AAAAABQZo44qJxQABDLxPgAAAAAUGeUJ"
    "CobxQABDVw34AAAAABQZ5YsKhvFAAENXDfgAAAAAEBnnBRUN4oAAhv4b8AAAABAZ54cVDeKAAIb+G/AAAAAUGacUKicUAAQt8T4AAAAAFBmnlionFAAELfE+AAAAAB"
    "AZ6REVDeKAAIYOG/AAAAAQGemTFQ3igACGDhvwAAAAFBmpGE2onFAAEK3E+AAAAAAUGaGCKicUAAQrcT4AAAAAFBmjDConFAAEJHE+AAAAABQZo44qJxQABCRxPgAA"
    "AAAUGeUJCobxQABCbw34AAAAABQZ5YsKhvFAAEJvDfgAAAAAEBnnBRUN4oAAhR4b8AAAABAZ54cVDeKAAIUeG/AAAAAUGacQKicUAAQh8T4AAAAAFBmnkionFAAEIf"
    "E+AAAAABZ00AHuylKAeLFssAAAABaN48gAAAAAFFiIUAomKAAIPsngAAAAFBmhgionFAAEH3E+AAAAABQZowwqJxQABBfxPgAAAAAUGaOOKicUAAQX8T4AAAAAFBnl"
    "CQqG8UAAQacN+AAAAAAUGeWLCobxQABBpw34AAAAABAZ5wUVDeKAAIOeG/AAAAAQGeeHFQ3igACDnhvwAAAAFBmnEConFAAEFXE+AAAAABQZp5IqJxQABBVxPg";
// Whole frames, H.264 as well. The seventh and the eighteenth begin a new count without being keyframes: the one that comes next is late in
// the one, and in the other has the place of the last one that was shown. The twelfth and the twenty-third are keyframes.
static const char UNDATED_FRAMES_ANEW[] =
    "AAAAAWdNAB7spSgHixbLAAAAAWjePIAAAAABRYiBAIomKAAIdMnJyeAAAAABQZohkKicUAAQy8T4nxPgAAAAAUGeQRQqG8UAAQ1cN+G/DfgAAAABAZ5glFQ3"
    "igACG/hvw34b8AAAAAFBmmKQqJxQABC3xPifE+AAAAABAZ6CFFQ3igACGDhvw34b8AAAAAFBmoMRNqJxQABCtxPifE+AAAAAAUGaIZConFAAEJHE+J8T4AAA"
    "AAFBnkEUKhvFAAEJvDfhvw34AAAAAQGeYJRUN4oAAhR4b8N+G/AAAAABQZpiEKicUAAQh8T4nxPgAAAAAWdNAB7spSgHixbLAAAAAWjePIAAAAABRYiCAiiY"
    "oAAg+ycnJ4AAAAABQZohkKicUAAQX8T4nxPgAAAAAUGeQRQqG8UAAQacN+G/DfgAAAABAZ5glFQ3igACDnhvw34b8AAAAAFBmmKQqJxQABBLxPifE+AAAAAB"
    "AZ6CFFQ3igACCrhvw34b8AAAAAFBmoMRNqJxQABBBxPifE+AAAAAAUGaIhConFAAEBvE+J8T4AAAAAFBnkEUKhvFAAEC3Dfhvw34AAAAAQGeYJRUN4oAAgb4"
    "b8N+G/AAAAABAZ5hlFQ3igACBHhvw34b8AAAAAFnTQAe7KUoB4sWywAAAAFo3jyAAAAAAUWIgQCKJigACAjJycngAAAAAUGaIZConFAAJ4nxPifAAAAAAUGe"
    "QRQqG8UAA7hvw34b8AAAAAEBnmCUVDeKAAIA+G/Dfhvw";
// HEVC made bit by bit, whose B pictures refer to earlier ones alone: it keeps the order in which they are shown, and its header says that none
// waits. Three groups, of six, six and five.
static const char UNDATED_KEEPS[] =
    "AAAAAUABDAH//wFgAAADAJAAAAMAAAMAHqwJAAAAAUIBAQFgAAADAJAAAAMAAAMAHqBCCFlreTBLggAAAAFEAcBxkKSAAAAAASYBrwT7/7KK4AAAAAECAeAz"
    "oiiC4P7gAAAAAQIB4FOiKILg/uAAAAABAgHgc6IoguD+4AAAAAECAeCToiiC4P7gAAAAAQIB4LOiKILg/uAAAAABQAEMAf//AWAAAAMAkAAAAwAAAwAerAkA"
    "AAABQgEBAWAAAAMAkAAAAwAAAwAeoEIIWWt5MEuCAAAAAUQBwHGQpIAAAAABJgGvBPv/kiOAAAAAAQIB4DOiKILg/uAAAAABAgHgU6IoguD+4AAAAAECAeBz"
    "oiiC4P7gAAAAAQIB4JOiKILg/uAAAAABAgHgs6IoguD+4AAAAAFAAQwB//8BYAAAAwCQAAADAAADAB6sCQAAAAFCAQEBYAAAAwCQAAADAAADAB6gQghZa3kw"
    "S4IAAAABRAHAcZCkgAAAAAEmAa8E+/9tG4AAAAABAgHgM6IoguD+4AAAAAECAeBToiiC4P7gAAAAAQIB4HOiKILg/uAAAAABAgHgk6IoguD+4A==";
enum { UNDATED = 48, UNDATED_HEVCS = 36, UNDATED_GROWN = 17, UNDATED_COUNTED = 24, UNDATED_TURNED = 15, UNDATED_FIELDED = 17, UNDATED_ANEWED = 16,
       UNDATED_KEPT = 17 }; // so many pictures
static const int UNDATED_APART[] = {1, 2, 24}; // so many chunks of the AVI from one to the next, all but the first of them empty

// Such a stream as an AVI, which says of no picture when it is shown: the packets from `parts[0]` to `parts[1]`, and behind them those
// from `parts[2]` to `parts[3]`. `which` of those above it is. Where the pictures are fields each of these is a packet, for half the
// time of a picture and with an even `apart`, or (`IN_PAIRS`) both of a picture are one. `beside`: a film whose sound goes along, or NULL.
enum { IN_FIELDS = 6, IN_FIELDS_ANEW = 7, IN_PAIRS = 8, IN_FRAMES_ANEW = 9, IN_CODED_ORDER = 10 };
static void join_undated(const char *path, int which, int apart, const char *beside, const int *parts) {
    static const char *const STREAMS[] = {UNDATED_H264, UNDATED_HEVC, UNDATED_GROWS, UNDATED_COUNTS, UNDATED_TURNS_H264, UNDATED_TURNS_HEVC,
                                          UNDATED_FIELDS, UNDATED_ANEW, UNDATED_FIELDS, UNDATED_FRAMES_ANEW, UNDATED_KEEPS};
    const int hevc = which == 1 || which == 5 || which == IN_CODED_ORDER, rate = which == IN_FIELDS || which == IN_FIELDS_ANEW ? 2 * FPS : FPS;
    char raw[512];
    uint8_t bytes[1024];
    int size = av_base64_decode(bytes, STREAMS[which], sizeof(bytes)), count = 0;
    CHECK(size > 0);
    rewrite(at(raw, hevc ? "undated.hevc" : "undated.h264"), bytes, (size_t)size);
    AVFormatContext *in[2] = {NULL, NULL}, *out = NULL;
    AVPacket *pkt = av_packet_alloc(), *all[UNDATED];
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, "avi", path) >= 0);
    for (int k = 0; k < (beside != NULL ? 2 : 1); k++) {
        CHECK(avformat_open_input(&in[k], k == 0 ? raw : beside, NULL, NULL) >= 0 && avformat_find_stream_info(in[k], NULL) >= 0);
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in[k]->streams[k]->codecpar) >= 0);
        st->codecpar->codec_tag = k == 1 ? 0 : hevc ? MKTAG('H', 'E', 'V', 'C') : MKTAG('H', '2', '6', '4');
        st->time_base = k == 1 ? in[k]->streams[k]->time_base : (AVRational){1, FPS * apart};
    }
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    while (av_read_frame(in[0], pkt) >= 0) {
        CHECK(count < UNDATED && (all[count++] = av_packet_clone(pkt)) != NULL);
        av_packet_unref(pkt);
    }
    for (int i = 0; which == IN_PAIRS && i < count / 2; i++) {
        AVPacket *pair = all[2 * i], *half = all[2 * i + 1];
        const int first = pair->size;
        CHECK(av_grow_packet(pair, half->size) >= 0);
        memcpy(pair->data + first, half->data, (size_t)half->size);
        av_packet_free(&half);
        all[i] = pair;
    }
    count /= which == IN_PAIRS ? 2 : 1;
    for (int k = 0, n = 0; k < 4; k += 2) {
        for (int i = parts[k]; i < parts[k + 1]; i++) {
            CHECK(i < count && av_packet_ref(pkt, all[i]) >= 0);
            pkt->pts = pkt->dts = n++;
            pkt->duration = 1;
            av_packet_rescale_ts(pkt, (AVRational){1, rate}, out->streams[0]->time_base);
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
    }
    while (beside != NULL && av_read_frame(in[1], pkt) >= 0) {
        if (pkt->stream_index != 1) {
            av_packet_unref(pkt);
            continue;
        }
        av_packet_rescale_ts(pkt, in[1]->streams[1]->time_base, out->streams[1]->time_base);
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    while (count > 0) {
        av_packet_free(&all[--count]);
    }
    avformat_close_input(&in[0]);
    avformat_close_input(&in[1]);
    av_packet_free(&pkt);
    CHECK(unlink(raw) == 0);
}

static void make_undated(const char *path, int hevc, int apart, const char *beside) {
    join_undated(path, hevc, apart, beside, (int[]){0, hevc ? UNDATED_HEVCS : UNDATED, 0, 0});
}

// A cut has the pictures that a straight read has for its time, also where a keyframe is shown later than the `ffmpeg` command takes
// it to be.
static void test_transcode_undated(void) {
    static tc_seen_t s;
    char path[512], to[512];
    at(to, "undated.mkv");
    for (int i = 0; i < 6; i++) {
        int count = i % 2 ? UNDATED_HEVCS : UNDATED;
        make_undated(at(path, "undated.avi"), i % 2, UNDATED_APART[i / 2], NULL);
        for (int from = i, n = 1; from + n + 2 <= count; from += 3, n = n % 7 + 2) {
            if (!takes(PLAIN, from, 4)) {
                continue;
            }
            EQ(tc_one(path, (from + 2) * 40, (from + n + 2) * 40, (tc_out_t){.path = to, .video = "ffv1", .variable = 1}), 0);
            tc_see(to, &s);
            EQ(s.n, n);
            for (int k = 0; k < n; k++) {
                EQ(s.level[k], from + k);
                CHECK(llabs(s.us[k] - 40000 * k) <= 1000);
            }
        }
        CHECK(unlink(path) == 0);
    }
    CHECK(unlink(to) == 0);
    printf("ok transcode undated\n");
}

// An AVI has a chunk for each tick of its clock. So on a clock finer than the pictures there are empty ones between them, and the
// sound of their time lies among those. A picture comes every 40 ms.
static void make_sparse(const char *path, const char *names, int64_t len, int clock) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {
        1, W, H, clock, 1, 4000000, 1, 0, 0, 1, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    int64_t w = writer(path, names, len, cfg);
    CHECK(w > 0);
    uint8_t rgba[W * H * 4];
    int16_t pcm[1024 * 2];
    for (int i = 0, j = 0; i < FRAMES; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), i * 40000), 1);
        while (j < (i + 1) * PER) {
            sound(pcm, j, 1024);
            EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
            j += 1024;
        }
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

enum { READ_ON = 1000 };
typedef struct { int64_t info[11]; uint32_t crc; } read_on_t;

// What PacketReader or (`decode`) FrameReader gives of `film` from `from` to `to`.
static int read_on_all(const char *film, int decode, int64_t from, int64_t to, read_on_t *all) {
    int64_t h = pion_ffmpeg_inspect_open(film, (int64_t)strlen(film), NULL, 0, decode, -1, from, to, 1);
    int n = 0;
    CHECK(h > 0);
    for (int32_t rc = 1; rc != 0; n += rc) {
        char names[5 * PION_FFMPEG_NAME_CAP];
        uint8_t *data = NULL;
        CHECK(n < READ_ON);
        rc = decode ? pion_ffmpeg_inspect_next_frame(h, all[n].info, names) : pion_ffmpeg_inspect_next_packet_data(h, all[n].info, &data, NULL, NULL);
        CHECK(rc == 0 || rc == 1);
        all[n].crc = data != NULL ? av_crc(av_crc_get_table(AV_CRC_32_IEEE), 0, data, (size_t)all[n].info[5]) : 0;
        pion_ffmpeg_free(data);
    }
    EQ(pion_ffmpeg_inspect_close(h), 0);
    return n;
}

// In a copy the pictures are as far from each other and from the sound as in the film (Matroska counts milliseconds), from the last
// keyframe by `from` on, and the last one is the one shown at `to`.
static void avi_copied(const char *film, const char *copied, int64_t from, int64_t to) {
    static read_on_t all[READ_ON], some[READ_ON];
    int n = read_on_all(film, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, all);
    int m = read_on_all(copied, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, some), pictures = 0;
    int64_t by = 0, first = from - from % 480000, last = 0;
    for (int k = 0; k < m; k++) {
        int i = 0;
        while (i < n && all[i].crc != some[k].crc) {
            i++;
        }
        CHECK(i < n);
        by = k == 0 ? some[k].info[3] - all[i].info[3] : by;
        CHECK(llabs(some[k].info[3] - all[i].info[3] - by) <= 1000);
        if (some[k].info[1] == PION_FFMPEG_KIND_VIDEO) {
            CHECK(pictures++ > 0 || all[i].info[3] == first);
            last = all[i].info[3];
        }
    }
    EQ(last, (to - 1) / 40000 * 40000);
    EQ(pictures, (last - first) / 40000 + 1);
}

// The same for the transcoder, which makes pictures anew or copies them.
static void test_transcode_read_on(void) {
    static tc_seen_t film, cut;
    char path[512], out[512];
    at(out, "cut.mkv");
    make_sparse(at(path, "sparse.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), 600);
    tc_see(path, &film);
    EQ(film.n, FRAMES);
    for (int i = 0; i < 15; i++) {
        if (!takes(PLAIN, i, 4)) {
            continue;
        }
        int from = 10 + i * 110;
        EQ(tc_one(path, from, from + 330, (tc_out_t){.path = out, .video = "ffv1", .audio = "pcm_s16le", .variable = 1}), 0);
        tc_see(out, &cut);
        int first = (from + 39) / 40, n = (from + 330 + 39) / 40 - first;
        CHECK(cut.n == n || cut.n == n + 1); // it lasts from its first picture on
        for (int k = 0; k < cut.n; k++) {
            CHECK(cut.crc[k] == film.crc[first + k]);
            CHECK(llabs(cut.us[k] - cut.us[0] - 40000 * k) <= 1000);
        }
        free(cut.pcm);
        EQ(tc_one(path, from, from + 330, (tc_out_t){.path = out, .video = "copy", .audio = "copy"}), 0);
        avi_copied(path, out, from * 1000, (from + 330) * 1000);
    }
    free(film.pcm);
    CHECK(unlink(path) == 0 && unlink(out) == 0);
    printf("ok transcode read on\n");
}

#if !WITH_TSAN
#define NEXT_FRAMES 100 // long enough for a stretch of a film in fragments that nobody has read
#define NEXT_KEYS   280 // also for a film of three edits

// Repeat the first of two edits. The sample table sits behind the pictures, so their offsets do not change.
static void repeat_first(const char *path) {
    int64_t len = 0;
    uint8_t *data = slurp(path, &len);
    data = realloc(data, (size_t)len + 12);
    CHECK(data != NULL);
    const char *boxes[] = {"moov", "trak", "edts", "elst"};
    for (int i = 0; i < 4; i++) {
        uint8_t *size = find_box(data, len, boxes[i]) - 8;
        write_be32(size, read_be32(size) + 12);
    }
    uint8_t *list = find_box(data, len, "elst");
    CHECK(list[0] == 0 && read_be32(list + 4) == 2 && list + 32 <= data + len);
    write_be32(list + 4, 3);
    memmove(list + 20, list + 8, (size_t)(data + len - list - 8));
    put_file(path, data, len + 12);
    free(data);
}

// Takes all but every `step`th entry out of the Cues, which are the last thing in the file.
static void few_cues(const char *path, int step) {
    int64_t len = 0;
    uint8_t *data = slurp(path, &len), *p = data + len - 4, *end = data + len;
    while (p > data && read_be32(p) != 0x1c53bb6b) {
        p--;
    }
    CHECK(p > data);
    p += 4;
    int more = 0; // bytes of its size behind the first one
    while (more < 7 && (p[0] & 128 >> more) == 0) {
        more++;
    }
    p += 1 + more;
    for (int i = 0; p < end; i++, p += 2 + (p[1] & 127)) {
        CHECK(p + 1 < end && p[0] == 0xbb && p[1] >= 128);
        p[0] = i % step == 0 ? 0xbb : 0xec; // an element without a meaning
    }
    put_file(path, data, len);
    free(data);
}

// Read the visible keyframes and the presentation order of all pictures straight from the packets, without the bridge.
// Leave out incomplete packets. `cut` is the middle of the last keyframe in the file.
static int keys_of(const char *path, int64_t *keys, pkt_t *all, int *count, int64_t *cut) {
    AVFormatContext *f = NULL;
    EQ(avformat_open_input(&f, path, NULL, NULL), 0);
    CHECK(avformat_find_stream_info(f, NULL) >= 0);
    const AVStream *st = f->streams[av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0)];
    int n = 0, n_keys = 0;
    for (AVPacket *pkt = av_packet_alloc(); pkt != NULL; av_packet_unref(pkt)) {
        if (av_read_frame(f, pkt) < 0) {
            av_packet_free(&pkt);
            break;
        }
        if (pkt->stream_index == st->index && (pkt->flags & (AV_PKT_FLAG_DISCARD | AV_PKT_FLAG_CORRUPT)) == 0) {
            CHECK(n < NEXT_KEYS && n_keys < NEXT_KEYS);
            all[n].pts = av_rescale_q(pkt->pts, st->time_base, AV_TIME_BASE_Q) - f->start_time;
            all[n].dts = av_rescale_q(pkt->dts, st->time_base, AV_TIME_BASE_Q) - f->start_time;
            if ((pkt->flags & AV_PKT_FLAG_KEY) != 0 && all[n].pts >= 0) {
                *cut = pkt->pos + pkt->size / 2;
                keys[n_keys++] = all[n].pts;
            }
            n++;
        }
    }
    // In two edits FFmpeg may put the last picture of one and the first of the next at the same time. Expect both.
    qsort(all, (size_t)n, sizeof(*all), by_pts);
    *count = n;
    avformat_close_input(&f);
    return n_keys;
}

// `seek_keyframe` goes to the very next keyframe, by when it is shown: asked for the time of one, for a little before and a
// little after. FFmpeg goes by when it is decoded, and that is earlier in a film whose pictures come in another order. All
// that is shown from there on comes, and only that; and where an index says where the keyframes are, nothing is read to find
// one but the pictures that may be it.
static void test_next_keyframe(void) {
    enum { NEXT_SEEKS = 10 }; // so many jumps at most, wherever the keyframe lies: a search that goes back one by one needs more
    enum { MADE, CUT, EDITS, TWICE, REVERSE, SEAM, BACK, START, LONGER, OVERLAP, THREE, OPEN_THREE,
           LATE, BROKEN, IN_ORDER, FLV, AFTER, TINY, FEW, HUSHED, TIMED, SHIFT, SHIFT_CUT, PIECES, STEPS, BETWEEN, BRIEF, FRAG, TS, TS_ALONE, TS_SHIFT };
#define NEXT(container, encoder, gop, sound) NAMES("\0" container "\0" encoder "\0\0" gop "\nsc_threshold=1000000000\0" sound)
    static const struct {
        const char *name, *how;
        int64_t len; // bytes of how, or ticks per second from TIMED to FRAG
        int kind, read; // so many packets are read at most on the way to one; 0: more, since no index says where they are
    } films[] = {
        {"next.mp4", NEXT("", "mpeg4", "g=27\nbf=2", AAC), MADE, 6}, // behind its last keyframe come more than 16 pictures
        {"next_cut.mp4", NULL, 0, CUT, 6},   // the first one from between two keyframes on, whose beginning is hidden
        // Two pieces of a film: what lies around them is still in the file, and no keyframe there is an answer.
        {"next_edits.mp4", NEXT("", "mpeg2video", "g=6\nbf=2", "mp2\0"), EDITS, 0},
        {"next_twice.mp4", NEXT("", "mpeg2video", "g=6\nbf=2", "mp2\0"), TWICE, 0}, // and here some comes in both
        {"next_again.mp4", NEXT("", "mpeg2video", "g=3\nbf=2", "mp2\0"), TWICE, 0},
        {"next_back.mp4", NEXT("", "mpeg2video", "g=3\nbf=2", "mp2\0"), REVERSE, 0},
        // The second edit has hidden keyframes with times before the last visible keyframe of the first edit.
        {"next_seam.mp4", NEXT("", "mpeg2video", "g=6\nbf=2", "mp2\0"), SEAM, 0},
        {"next_reverse.mp4", NEXT("", "mpeg2video", "g=6\nbf=2", "mp2\0"), BACK, 0},
        {"next_one.mp4", NEXT("", "mpeg2video", "g=6\nbf=2", "mp2\0"), START, 0}, // the first edit shows one picture
        {"next_longer.mp4", NEXT("", "mpeg2video", "g=6\nbf=2", "mp2\0"), LONGER, 0}, // the edits outlast the original film
        // The overlap can hide a keyframe even in a film whose pictures are decoded in order.
        {"next_overlap.mp4", NEXT("", "mpeg2video", "g=12\nbf=2", "mp2\0"), OVERLAP, 0},
        {"next_overlap_plain.mp4", NEXT("", "mpeg4", "g=12\nbf=0", "mp2\0"), OVERLAP, 0},
        // The third edit starts near the end of a long GOP. It hides a keyframe more than a second before the join.
        {"next_three.mp4", NEXT("", "mpeg4", "g=60\nbf=0", "mp2\0"), THREE, 0},
        {"next_three_b.mp4", NEXT("", "mpeg2video", "g=60\nbf=2", "mp2\0"), THREE, 0},
        {"next_open.mp4", NEXT("", "mpeg2video", "g=60\nbf=2", "mp2\0"), OPEN_THREE, 0},
        {"next_late.mp4", NULL, 0, LATE, 0}, // the first one, each picture decoded a second earlier: FFmpeg begins so much too early
        {"next_broken.mp4", NEXT("movflags=+faststart", "mpeg4", "g=6\nbf=2", AAC), BROKEN, 6}, // within its last keyframe
        {"next_plain.mp4", NEXT("", "mpeg4", "g=6\nbf=0", AAC), IN_ORDER, 3}, // once seen, the last keyframe is known
        // A keyframe that rounds up to a whole microsecond, and clocks of a microsecond and less.
        {"next_30.mp4", NULL, 30000, TIMED, 3},
        {"next_us.mp4", NULL, 1000000, TIMED, 2},
        {"next_fine.mp4", NULL, 9000000, TIMED, 3},
        {"next_shift.mp4", NULL, 90000, SHIFT, 8}, // decode and presentation times start together, then differ
        {"next_shift_cut.mp4", "movflags=faststart", 90000, SHIFT_CUT, 0}, // the last one is shown long after another, that is not there any more, is decoded
        {"next_frag_shift.mp4", "movflags=frag_keyframe+empty_moov+default_base_moof", 90000, SHIFT, 0},
        {"next_sidx_shift.mp4", "movflags=dash+frag_keyframe+global_sidx", 90000, SHIFT, 0},
        {"next_pieces.mp4", "movflags=dash+global_sidx frag_duration=2000000", 90000, PIECES, 0}, // the same with four keyframes in each fragment
        // With an index of its fragments at the beginning FFmpeg reads each only as it is needed. That may move the times of what it
        // has found by then, and here those of each keyframe differ from the last one's. Or it passes over a keyframe that ends a
        // fragment, or over a whole fragment that begins with what is shown before the end of the last one.
        {"next_steps.mp4", "movflags=dash+frag_keyframe+global_sidx", 90000, STEPS, 0},
        {"next_between.mp4", "movflags=dash+global_sidx frag_duration=600000", 90000, BETWEEN, 0},
        {"next_split.mp4", "movflags=dash+global_sidx frag_duration=133000", 90000, BETWEEN, 0},
        {"next_early.mp4", "movflags=dash+frag_keyframe+global_sidx+negative_cts_offsets", 90000, BETWEEN, 0}, // some are shown before they are decoded
        {"next_brief.mp4", "movflags=frag_keyframe+default_base_moof+global_sidx", 90000, BRIEF, 0}, // so short that its sample table seems to have all of it
        {"next_ahead.mp4", "movflags=frag_keyframe+empty_moov+default_base_moof", 90000, FRAG, 0}, // decoded a second early
        {"next_last.mkv", NULL, 1000, TIMED, 0}, // the duration may be the time of the last keyframe itself
        {"next_last.flv", NULL, 0, TINY, 0}, // a tag at the end has the time of the last keyframe, but no picture
        {"next_ahead.ts", NEXT("", "mpeg2video", "g=6\nbf=2", "mp2\0"), TS, 0},
        {"next_alone.ts", NEXT("", "mpeg2video", "g=6\nbf=2", "mp2\0"), TS_ALONE, 0}, // first decode time before the file's start
        {"next_shift.ts", NEXT("", "mpeg2video", "g=10\nbf=0", "mp2\0"), TS_SHIFT, 0},
        {"next_shift_b.ts", NEXT("", "mpeg2video", "g=10\nbf=2", "mp2\0"), TS_SHIFT, 0},
        {"next.flv", NEXT("", "flv", "g=6\nbf=0", AAC), FLV, 0}, // no keyframe at or before zero
        {"next.asf", NEXT("", "mpeg4", "g=6\nbf=0", AAC), MADE, 0}, // several pictures share an offset
        {"next_after.asf", NEXT("", "mpeg4", "g=6\nbf=0", AAC), AFTER, 0}, // the pictures begin after the sound, which FFmpeg does not say
        {"next_dense.mp4", NEXT("", "mpeg4", "g=3\nbf=2", AAC), MADE, 10},
        {"next_frag.mp4", NEXT("movflags=+frag_keyframe+empty_moov+default_base_moof", "mpeg4", "g=6\nbf=2", AAC), MADE, 0},
        {"next_sidx.mp4", NEXT("movflags=+dash+frag_keyframe+global_sidx", "mpeg4", "g=6\nbf=2", AAC), MADE, 0},
#if LIBAVFORMAT_VERSION_MAJOR >= 60 // FFmpeg 5.1 passes over pictures there, whatever one asks: it takes the times in that index,
                                    // which has the pictures alone, for those of the sound
        // Its sample table has the first pictures alone: who takes that for all of them reads on from there.
        {"next_half.mp4", NEXT("movflags=+frag_keyframe+default_base_moof+global_sidx", "mpeg4", "g=6\nbf=2", AAC), MADE, 50},
        // Just one picture in the sample table. No sound comes here, whoever asks for it: FFmpeg 9 has all of it thrown away that
        // comes behind the sound of the sample table.
        {"next_single.mp4", NEXT("movflags=+frag_keyframe+default_base_moof+global_sidx", "mpeg4", "g=3\nbf=2", AAC), HUSHED, 50},
        {"next_pair.mp4", NEXT("movflags=+frag_keyframe+default_base_moof+global_sidx", "mpeg4", "g=2\nbf=0", AAC), MADE, 20},
#endif
        {"next.mkv", NEXT("", "mpeg4", "g=6\nbf=2", AAC), MADE, 0},
        {"next_dense.mkv", NEXT("", "mpeg4", "g=3\nbf=2", AAC), MADE, 0},
        {"next_few.mkv", NEXT("write_crc32=0", "mpeg4", "g=6\nbf=2", AAC), FEW, 0}, // its Cues name every fifth keyframe
        {"next.ts", NEXT("", "mpeg2video", "g=6\nbf=2", "mp2\0"), MADE, 0},
    };
#undef NEXT
    static const int64_t off[] = {0, 1, 2, 2000, -1000, -20000, -60000};
    char path[512], first[512], whole[512];
    at(first, films[0].name);
    for (size_t f = 0; f < sizeof(films) / sizeof(films[0]); f++) {
        if (f > 0 && !takes(PLAIN, (int)f, 11)) { // (two others are made of the first)
            continue;
        }
        if (av_guess_format(NULL, films[f].name, NULL) == NULL ||
            (films[f].kind == FLV && avcodec_find_encoder_by_name("flv") == NULL)) {
            printf("skipped: next keyframe, %s, not in this build\n", films[f].name);
            continue;
        }
        int64_t keys[NEXT_KEYS], info[16], actual = 0, cut = 0;
        pkt_t pictures[NEXT_KEYS] = {0};
        int count, none = 0, most = 0;
        uint8_t *out = NULL;
        at(path, films[f].name);
        if (films[f].kind == CUT) {
            int64_t h = add_hidden(path, PION_FFMPEG_COPY_ALL, 0, first, 300000, PION_FFMPEG_UNKNOWN, &actual);
            EQ(run(h), 0);
            EQ(pion_ffmpeg_remux_close(h), 0);
        } else if (films[f].kind >= TIMED && films[f].kind <= FRAG) {
            int rate = (int)films[f].len, kind = films[f].kind;
            int frames = kind == PIECES || kind == STEPS || kind == BETWEEN ? 180 : kind == BRIEF ? 23 : 91; // the last: through the keyframe at three seconds
            int64_t pts[180], dts[180];
            for (int i = 0; i < 180; i++) {
                dts[i] = (int64_t)i * rate / 30;
                pts[i] = dts[i] + (kind == FRAG ? rate : (kind == SHIFT || kind == SHIFT_CUT) && i >= 10 ? 2 * rate : kind == PIECES && i >= 60 ? 2 * rate :
                                   kind == STEPS ? 2 * rate + i / 10 * rate / 10 : kind == BETWEEN || kind == BRIEF ? rate / 30 : 0);
            }
            timed_video(path, NULL, films[f].how, rate, pts, dts, frames, kind == PIECES ? 15 : kind == BETWEEN ? 9 : kind == BRIEF ? 3 : 10, kind == BETWEEN ? 2 : 0);
        } else if (films[f].kind >= TS || (films[f].kind >= EDITS && films[f].kind <= OPEN_THREE)) {
            int frames = films[f].kind == THREE || films[f].kind == TS_SHIFT ? 180 : films[f].kind == OPEN_THREE ? 210 : NEXT_FRAMES;
            make_frames_wh(at(whole, "next_whole.ts"), films[f].how, films[f].len, 4000000, frames, 16, 16);
            if (films[f].kind >= TS) {
                int streams = films[f].kind == TS_ALONE ? PION_FFMPEG_COPY_VIDEO : PION_FFMPEG_COPY_ALL;
                // After 60 pictures in display order, beyond what FFmpeg reads when it opens the file.
                const char *shift = "setts=pts=PTS+gte(PTS-STARTPTS\\,2.4/TB)*2/TB:dts=DTS";
                EQ(copy_with(whole, path, streams, "v", films[f].kind == TS_SHIFT ? shift : "setts=pts=PTS+2/TB:dts=DTS"), 0);
            } else if (films[f].kind == REVERSE) {
                make_edits(whole, path, 2000, 1040, 400, 1040);
            } else if (films[f].kind == SEAM) {
                make_edits(whole, path, 800, 960, 2560, 960);
            } else if (films[f].kind == BACK) {
                make_edits(whole, path, 2000, 960, 400, 960);
            } else if (films[f].kind == START) {
                make_edits(whole, path, 0, 40, 160, 1560);
            } else if (films[f].kind == LONGER) {
                make_edits(whole, path, 0, 2240, 0, 2240);
            } else if (films[f].kind == OVERLAP) {
                make_edits(whole, path, 0, 520, 320, 520);
            } else if (films[f].kind == THREE) {
                make_edits(whole, path, 0, 2800, 2360, 4800);
                repeat_first(path);
            } else if (films[f].kind == OPEN_THREE) {
                make_edits(whole, path, 0, 3360, 1200, 3600);
                repeat_first(path);
            } else if (films[f].kind == TWICE) {
                make_edits(whole, path, 800, 2000, 1400, 2000);
            } else {
                make_edits(whole, path, 800, 1040, 2480, 1040);
            }
            unlink(whole);
        } else if (films[f].kind == LATE) {
            EQ(copy_with(first, path, PION_FFMPEG_COPY_ALL, "v", "setts=pts=PTS:dts=DTS-1/TB"), 0);
        } else if (films[f].kind == AFTER) {
            make_frames_wh(at(whole, "next_whole.asf"), films[f].how, films[f].len, 4000000, NEXT_FRAMES, 16, 16);
            EQ(copy_with(whole, path, PION_FFMPEG_COPY_ALL, "v", "setts=ts=TS+0.01/TB"), 0);
            unlink(whole);
        } else if (films[f].kind == TINY) {
            make_tiny_of(path, 0, NEXT_FRAMES, 0, 1000);
        } else {
            make_frames_wh(path, films[f].how, films[f].len, 4000000, NEXT_FRAMES, 16, 16);
            if (films[f].kind == FEW) {
                few_cues(path, 5);
            }
        }
        int n = keys_of(path, keys, pictures, &count, &cut), end = 0;
        if (films[f].kind == BROKEN || films[f].kind == SHIFT_CUT) {
            int64_t len = 0;
            uint8_t *data = slurp(path, &len);
            CHECK(cut > 0 && cut < len);
            put_file(path, data, cut);
            free(data);
            CHECK(keys_of(path, keys, pictures, &count, &cut) == n - 1);
            n--;
            end = PION_FFMPEG_E_INPUT_CUT;
        }
        CHECK(n >= 3);
        // Each one with a fresh reader too: what another jump has read of the file may help, or mislead. Its sound comes with it. The
        // last of these readers has seen the beginning and the end of the film, but nothing between them.
        int silent = films[f].kind == TINY || films[f].kind == HUSHED || films[f].kind == TS_ALONE || (films[f].kind >= EDITS && films[f].kind <= OPEN_THREE) ||
                     (films[f].kind >= TIMED && films[f].kind <= FRAG);
        for (int i = 0; i <= n; i++) {
            int k = i < n ? i : n / 2, at = 0;
            while (pictures[at].pts < keys[k]) {
                at++;
            }
            int64_t fresh = reader(path, 1, 1), begins[3] = {0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN}; // by PION_FFMPEG_KIND_*
            CHECK(fresh > 0);
            if (i == n) {
                EQ(pion_ffmpeg_reader_seek_keyframe(fresh, 0), 1);
                EQ(pion_ffmpeg_reader_seek(fresh, keys[n - 1]), 0);
            }
            int seeks = SEEKS();
            EQ(pion_ffmpeg_reader_seek_keyframe(fresh, keys[k]), 1);
            CHECK(SEEKS() - seeks <= NEXT_SEEKS);
            while (begins[1] == PION_FFMPEG_UNKNOWN || (!silent && begins[2] == PION_FFMPEG_UNKNOWN)) {
                CHECK(pion_ffmpeg_reader_next(fresh, &out, info) > 0);
                pion_ffmpeg_free(out);
                if (begins[info[0]] == PION_FFMPEG_UNKNOWN) {
                    begins[info[0]] = info[1];
                }
            }
            CHECK(llabs(begins[1] - keys[k]) <= 1);
            CHECK(silent || (begins[2] > pictures[at].dts - 50000 && begins[2] < keys[k] + 50000));
            EQ(pion_ffmpeg_reader_close(fresh), 0);
        }
        int64_t r = reader(path, 1, 0);
        CHECK(r > 0);
        // Even the first picture can be decoded before the file's start time. In ASF the way back to it is one of its own.
        if (films[f].kind == FRAG || films[f].kind == TS_ALONE || films[f].kind == AFTER) {
            EQ(films[f].kind == AFTER ? 1 - pion_ffmpeg_reader_seek(r, 0) : pion_ffmpeg_reader_seek_keyframe(r, 0), 1);
            CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
            pion_ffmpeg_free(out);
            EQ(info[1], keys[0]);
        }
        for (int i = -2; i < n; i++) {
            int k = i == -2 ? n - 1 : i == -1 ? n / 2 : i; // first two before which FFmpeg may know nothing yet
            for (size_t o = 0; o < sizeof(off) / sizeof(off[0]); o++) {
                int64_t asked = keys[k] + off[o];
                if (asked < 0) {
                    continue;
                }
                int to = 0, read = READ(), seeks = SEEKS();
                while (to < n && keys[to] < asked - 1) {
                    to++;
                }
                EQ(pion_ffmpeg_reader_seek_keyframe(r, asked), to < n);
                CHECK(SEEKS() - seeks <= NEXT_SEEKS);
                CHECK(to < n || none == 0 || films[f].kind != IN_ORDER || SEEKS() == seeks);
                none += to == n;
                if (to < n) {
                    most = FFMAX(most, READ() - read);
                    CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
                    pion_ffmpeg_free(out);
                    CHECK(llabs(info[1] - keys[to]) <= 1);
                }
            }
        }
        EQ(none, 4); // two offsets behind the last one, both times
        CHECK(films[f].read == 0 || most <= films[f].read);
        for (int k = 0; k < n; k++) {
            int at = 0;
            while (at < count && pictures[at].pts < keys[k]) {
                at++;
            }
            EQ(pion_ffmpeg_reader_seek_keyframe(r, keys[k]), 1);
            int got;
            while ((got = pion_ffmpeg_reader_next(r, &out, info)) > 0) {
                pion_ffmpeg_free(out);
                CHECK(at < count);
                CHECK(llabs(info[1] - pictures[at].pts) <= 1);
                at++;
            }
            EQ(got, end);
            EQ(at, count);
        }
        EQ(pion_ffmpeg_reader_seek_keyframe(r, keys[n - 1] + 2), 0); // none comes any more, and that changes nothing
        EQ(pion_ffmpeg_reader_next(r, &out, info), end);
        EQ(pion_ffmpeg_reader_close(r), 0);
        if (f > 0) {
            unlink(path);
        }
    }
    unlink(first);
}

// In ASF the way back to the beginning is one of its own, whether sound is read or not: behind a jump to a byte FFmpeg goes on as if it
// were still within the packet where it was, and the first keyframe does not come. FFmpeg writes there only when each picture is decoded,
// so this looks at the picture.
static void test_next_first(void) {
    char whole[512], path[512];
    if (av_guess_format(NULL, at(path, "next_first.asf"), NULL) == NULL) {
        printf("skipped: next keyframe first, not in this build\n");
        return;
    }
    make_frames(at(whole, "next_first.mkv"), NAMES("\0\0mpeg4\0\0g=6\nbf=2\nsc_threshold=1000000000\0" AAC), 4000000, FRAMES);
    EQ(copy_with(whole, path, PION_FFMPEG_COPY_ALL, "v", "setts=ts=TS+0.04/TB"), 0); // the pictures begin after the sound
    int64_t warm = reader(path, 1, 0), info[16];
    CHECK(warm > 0);
    for (int i = 0; i < 4; i++) {
        int64_t r = i < 2 ? reader(path, 1, 0) : warm;
        int grey = 0;
        uint8_t red[4];
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_seek_keyframe(r, i % 2 * 10000), 1);
        CHECK(picture(r, info, &grey, red) && near(grey, 20, 6));
        if (r != warm) {
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
    }
    EQ(pion_ffmpeg_reader_close(warm), 0);
    unlink(path);
    unlink(whole);
}

// Goes to `at_us` in a film, where picture number `n` is shown. How many packets the decoder of pictures gets for it.
static int64_t taken_to(int64_t r, int64_t at_us, int n) {
    int64_t before = SENT(r), info[16];
    int grey = 0;
    uint8_t red[4];
    EQ(pion_ffmpeg_reader_seek(r, at_us), 0);
    CHECK(picture(r, info, &grey, red));
    CHECK(llabs(info[1] - at_us) <= 1000);
    CHECK(near(grey, 20 + n * 4, 8));
    return SENT(r) - before;
}

// Goes to every picture of a film at its own time, and holds what comes against the film as it is read from its beginning. Where
// one edit of an MP4 follows another FFmpeg may give two pictures one time: either will do. No more than `most` packets are read for
// nothing each time.
static void check_every(const char *film, int most) {
    int64_t when[FRAMES], info[16], r = reader(film, 1, 0);
    int greys[FRAMES], n = 0, grey = 0;
    uint8_t red[4];
    CHECK(r > 0);
    for (; n < FRAMES && picture(r, info, &grey, red); n++) {
        when[n] = info[1];
        greys[n] = grey;
    }
    for (int i = 0; i < n; i++) {
        int before = READ(), found = 0;
        EQ(pion_ffmpeg_reader_seek(r, when[i]), 0);
        CHECK(READ() - before <= most);
        CHECK(picture(r, info, &grey, red));
        EQ(info[1], when[i]);
        for (int k = 0; k < n; k++) {
            found |= when[k] == when[i] && greys[k] == grey;
        }
        CHECK(found);
        if (when[i] > 0) { // so does who reads packets, and asks for no sound
            int64_t p[8], h = pion_ffmpeg_inspect_open(film, (int64_t)strlen(film), NULL, 0, 0, 0, when[i], PION_FFMPEG_UNKNOWN, 1);
            CHECK(h > 0);
            do {
                EQ(pion_ffmpeg_inspect_next_packet(h, p), 1);
            } while (p[2] != when[i] || (p[7] & PION_FFMPEG_PKT_FLAG_DISCARD) != 0);
            EQ(pion_ffmpeg_inspect_close(h), 0);
        }
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
}

// A film made with FFmpeg 7.1.6 and MP4Box 26.07. The four pictures from 200 to 320 ms come before an edit
// whose hidden keyframe dates from -40 ms. Going to the first sound packet can start the video at that edit.
// ffmpeg -f lavfi -i 'nullsrc=s=16x16:r=25:d=1.28,geq=lum=24+6*N:cb=128:cr=128' -f lavfi -i anullsrc=r=48000:cl=mono:d=0.22
//   -c:v mpeg4 -g 16 -bf 0 -q:v 2 -sc_threshold 1000000000 -threads 1 -c:a aac -b:a 16k -video_track_timescale 1000 plain.mp4
// MP4Box -edits 1=re0-200/1000e200/1000-160/1000,0e360/1000-120/1000,1040/1000 -out edits.mp4 plain.mp4
static void test_rewind_edits(void) {
    static const char film[] =
        "AAAAHGZ0eXBpc29tAAACAGlzb21pc28ybXA0MQAAAAhmcmVlAAAGYW1vb3YAAABsbXZoZAAAAAAAAAAAAAAAAAAAA+gAAAHgAAEAAAEAAAAAAAAA"
        "AAAAAAABAAAAAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAMAAAMvdHJhawAAAFx0a2hk"
        "AAAAAwAAAADnV90iAAAAAQAAAAAAAAHgAAAAAAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAAAAAQAAAAAAAAAAAAAAAAAAQAAAAAAQAAAAEAAA"
        "AAAAPGVkdHMAAAA0ZWxzdAAAAAAAAAADAAAAyP////8AAQAAAAAAoAAAAAAAAQAAAAAAeAAABBAAAQAAAAACj21kaWEAAAAgbWRoZAAAAAAAAAAA"
        "AAAAAAAAA+gAAAUAVcQAAAAAAC1oZGxyAAAAAAAAAAB2aWRlAAAAAAAAAAAAAAAAVmlkZW9IYW5kbGVyAAAAAjptaW5mAAAAFHZtaGQAAAABAAAA"
        "AAAAAAAAAAAkZGluZgAAABxkcmVmAAAAAAAAAAEAAAAMdXJsIAAAAAEAAAH6c3RibAAAAN5zdHNkAAAAAAAAAAEAAADObXA0dgAAAAAAAAABAAAA"
        "AAAAAAAAAAAAAAAAAAAQABAASAAAAEgAAAAAAAAAARNMYXZjNjEuMTkuMTAxIG1wZWc0AAAAAAAAAAAAAAAAABj//wAAAFRlc2RzAAAAAANGAAAA"
        "BD4gEQAAAAADDUAAAAmLBS8AAAGwAQAAAbWJEwAAAQAAAAEgAMSNiADNAIQCFGMAAAGyTGF2YzYxLjE5LjEwMQYBAgAAABBwYXNwAAAAAQAAAAEA"
        "AAAUYnRydAAAAAAAAw1AAAAJiwAAABhzdHRzAAAAAAAAAAEAAAAgAAAAKAAAABhzdHNzAAAAAAAAAAIAAAABAAAAEQAAADRzdHNjAAAAAAAAAAMA"
        "AAABAAAADAAAAAEAAAACAAAACAAAAAEAAAADAAAADAAAAAEAAACUc3RzegAAAAAAAAAAAAAAIAAAABIAAAAMAAAADAAAAAwAAAAMAAAADAAAAAwA"
        "AAAMAAAADAAAAAwAAAAMAAAADAAAAAwAAAAMAAAADAAAAAsAAAARAAAACwAAAAsAAAALAAAADAAAAAwAAAAMAAAADAAAAAwAAAAMAAAADAAAAAwA"
        "AAAMAAAADAAAAAwAAAAMAAAAHHN0Y28AAAAAAAAAAwAABo0AAAdkAAAHxQAAAl10cmFrAAAAXHRraGQAAAADAAAAAOdX3SIAAAACAAAAAAAAANwA"
        "AAAAAAAAAAAAAAEBAAAAAAEAAAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAAAAkZWR0cwAAABxlbHN0AAAAAAAAAAEA"
        "AADcAAAEAAABAAAAAAHVbWRpYQAAACBtZGhkAAAAAAAAAAAAAAAAAAC7gAAALUBVxAAAAAAALWhkbHIAAAAAAAAAAHNvdW4AAAAAAAAAAAAAAABT"
        "b3VuZEhhbmRsZXIAAAABgG1pbmYAAAAQc21oZAAAAAAAAAAAAAAAJGRpbmYAAAAcZHJlZgAAAAAAAAABAAAADHVybCAAAAABAAABRHN0YmwAAABy"
        "c3RzZAAAAAAAAAABAAAAYm1wNGEAAAAAAAAAAQAAAAAAAAAAAAEAEAAAAAC7gAAAAAAAKmVzZHMAAAAAAxwAAAAEFEAVAAAAAAA+gAAACGoFBRGI"
        "VuUABgECAAAAFGJ0cnQAAAAAAAA+gAAACGoAAAAgc3R0cwAAAAAAAAACAAAACwAABAAAAAABAAABQAAAABxzdHNjAAAAAAAAAAEAAAABAAAADAAA"
        "AAEAAABEc3RzegAAAAAAAAAAAAAADAAAABUAAAAEAAAABAAAAAQAAAAEAAAABAAAAAQAAAAEAAAABAAAAAQAAAAEAAAABAAAABRzdGNvAAAAAAAA"
        "AAEAAAcjAAAAGnNncGQBAAAAcm9sbAAAAAIAAAAB//8AAAAcc2JncAAAAAByb2xsAAAAAQAAAAwAAAABAAAAYXVkdGEAAABZbWV0YQAAAAAAAAAh"
        "aGRscgAAAAAAAAAAbWRpcmFwcGwAAAAAAAAAAAAAAAAsaWxzdAAAACSpdG9vAAAAHGRhdGEAAAABAAAAAExhdmY2MS43LjEwMwAAAdBtZGF0AAAB"
        "swAQBwAAAbYQYFGCXbfvAAABtlDwIhjBOtv3AAABtlFgIhjBRtv3AAABtlHwIhjBUtv3AAABtlJgIhjBXtv3AAABtlLwIhjBatv3AAABtlNgIhjB"
        "dtv3AAABtlPwIhjCC2/fAAABtlRgIhjCO2/fAAABtlTwIhjCa2/fAAABtlVgIhjCm2/fAAABtlXwIhjCy2/f3gIATGF2YzYxLjE5LjEwMQACMEAO"
        "ARggBwEYIAcBGCAHARggBwEYIAcBGCAHARggBwEYIAcBGCAHARggBwEYIAcAAAG2VmAiGML7b98AAAG2VvAiGMStv38AAAG2V2AiGMVtv38AAAG2"
        "V/AiGMi2/QAAAbMAEAcAAAG2GGBRl237AAABtljwIhjlt+8AAAG2WWAiGNRt+wAAAbZZ8CIYzTb9AAABtlpgIhjGDb9/AAABtlrwIhjGzb9/AAAB"
        "tltgIhjHjb9/AAABtlvwIhjDE2/fAAABtlxgIhjDQ2/fAAABtmg4EQxhubfvAAABtlDgIhjDo2/fAAABtlFwIhjD02/fAAABtlHgIhjBgNv3AAAB"
        "tlJwIhjBjNv3AAABtlLgIhjBmNv3AAABtlNwIhjBpNv3AAAAOmZyZWVJc29NZWRpYSBGaWxlIFByb2R1Y2VkIHdpdGggR1BBQyAyNi4wNy1yZXZy"
        "ZWxlYXNlAA==";
    uint8_t file[sizeof(film)], first[16 * 16 * 4];
    int len = av_base64_decode(file, film, sizeof(file));
    EQ(len, 2191);
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    int64_t h = pion_ffmpeg_reader_open_bytes(file, len, cfg);
    CHECK(h > 0);
    const int64_t times[] = {-1, 100000, 199999, 0};
    for (int i = 0; i < 4; i++) {
        int64_t at_us = times[i];
        if (i == 1) { // also seek on a reader that has not returned a packet
            EQ(pion_ffmpeg_reader_close(h), 0);
            h = pion_ffmpeg_reader_open_bytes(file, len, cfg);
            CHECK(h > 0);
        }
        if (at_us >= 0) {
            EQ(pion_ffmpeg_reader_seek(h, at_us), 0);
        }
        int audio = 0, video = 0;
        while (!audio || !video) {
            uint8_t *data = NULL;
            int64_t info[16];
            int64_t n = pion_ffmpeg_reader_next(h, &data, info);
            CHECK(n > 0);
            if (info[0] == PION_FFMPEG_KIND_AUDIO && !audio) {
                int64_t want = FFMAX(at_us, 0);
                CHECK(info[1] <= want && want < info[1] + info[2]);
                audio = 1;
            } else if (info[0] == PION_FFMPEG_KIND_VIDEO && !video) {
                EQ(info[1], 200000);
                EQ(n, (int64_t)sizeof(first));
                if (i == 0) {
                    memcpy(first, data, sizeof(first));
                } else {
                    EQ(memcmp(first, data, sizeof(first)), 0);
                }
                video = 1;
            }
            pion_ffmpeg_free(data);
        }
    }
    EQ(pion_ffmpeg_reader_close(h), 0);
}

// How long the film says it is.
static int64_t length_us(int64_t r) {
    int64_t info[16];
    char names[PION_FFMPEG_NAME_CAP];
    CHECK(pion_ffmpeg_reader_info(r, info, names) > 0);
    return info[0];
}

// AVI's index records decoding times. Compare what appears just after each jump with
// a straight read, including the B pictures shown just before each keyframe.
static void avi_jumps(const char *path) {
    int64_t r = reader(path, 1, 0), info[16], times[FRAMES];
    int grey[FRAMES], got = 0;
    uint8_t red[4];
    CHECK(r > 0);
    for (int i = 0; i < FRAMES; i++) {
        EQ(picture(r, info, &grey[i], red), 1);
        times[i] = info[1];
    }
    CHECK(length_us(r) >= info[1] + info[2]); // the last one, too, belongs to the film
    // The first picture can start at zero even where the second comes at 80 ms.
    // Jump within the 40 ms that each covers. The last one has no successor.
    for (int i = FRAMES - 1; i >= 0; i--) {
        EQ(pion_ffmpeg_reader_seek(r, times[i] + (i + 1 < FRAMES ? 39999 : 1000)), 0);
        EQ(picture(r, info, &got, red), 1);
        EQ(info[1], times[i]);
        EQ(got, grey[i]);
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(path) == 0);
}

// What the sound of stream `track` has at `at_us`, in a piece that lasts from there on or began before.
static int avi_track_at(int64_t r, int track, int64_t at_us, int16_t *pcm) {
    for (;;) {
        uint8_t *out = NULL;
        int64_t info[16];
        int64_t n = pion_ffmpeg_reader_next(r, &out, info);
        CHECK(n > 0);
        if (info[0] == PION_FFMPEG_KIND_AUDIO && info[8] == track && info[1] + info[2] > at_us) {
            CHECK(info[1] <= at_us);
            CHECK(n <= 1536 * 2 * (int)sizeof(*pcm));
            memcpy(pcm, out, (size_t)n);
            pion_ffmpeg_free(out);
            return (int)(n / sizeof(*pcm));
        }
        pion_ffmpeg_free(out);
    }
}

static int avi_sound_at(int64_t r, int64_t at_us, int16_t *pcm) { return avi_track_at(r, 1, at_us, pcm); }

// At 80 ms the nearest AAC packet starts later. The 1.12 s key lands
// halfway between two packets. Both need the preceding packet too.
static void avi_overlap(const char *path, const char *names, int64_t len) {
    make(path, names, len, 4000000);
    int64_t r = reader(path, 1, 1), straight = reader(path, 1, 1);
    CHECK(r > 0 && straight > 0);
    int16_t first[1536 * 2], got[1536 * 2];
    int size = avi_sound_at(straight, 0, first);
    const int64_t cuts[] = {80000, 1143000};
    for (int k = 0; k < 2; k++) {
        int16_t want[1536 * 2];
        int n = avi_sound_at(straight, cuts[k], want);
        EQ(pion_ffmpeg_reader_seek(r, cuts[k]), 0);
        EQ(avi_sound_at(r, cuts[k], got), n);
        int error = 0;
        for (int i = 0; i < n; i++) {
            error += abs(got[i] - want[i]);
        }
        CHECK(error < n * 10);
    }
    // On a rewind the first packet must not carry sound from the middle.
    EQ(pion_ffmpeg_reader_seek(r, 0), 0);
    EQ(avi_sound_at(r, 0, got), size);
    for (int i = 0; i < size; i++) {
        CHECK(abs(got[i] - first[i]) <= 2);
    }
    EQ(pion_ffmpeg_reader_close(straight), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(path) == 0);
}

// An AVI whose index of the pictures leads to nothing at the beginning: the first one comes `late` pictures behind the sound, or (0)
// is not called a keyframe there. Each jump comes from elsewhere, since behind one to a byte the demuxer counts on from where it was.
static void avi_late(const char *path, const char *names, int64_t len, int late) {
    make(path, names, len, 4000000);
    int64_t size = 0, info[16], times[FRAMES];
    uint8_t *film = slurp(path, &size), *p = film, red[4];
    for (; memcmp(p, late > 0 ? "strh" : "idx1", 4) != 0; p++) {
    }
    for (p += 8; memcmp(p, late > 0 ? "vids" : "00dc", 4) != 0; p += 16) {
        CHECK(late == 0); // the track of the pictures is the first one
    }
    AV_WL32(p + (late > 0 ? 28 : 4), late); // when the track starts, or the flags of the picture
    rewrite(path, film, (size_t)size);
    free(film);

    int64_t alone = reader(path, 1, 0), heard_only = reader(path, 0, 1), r = reader(path, 1, 1), straight = reader(path, 1, 1);
    CHECK(alone > 0 && heard_only > 0 && r > 0 && straight > 0);
    int grey[FRAMES], got = 0;
    for (int i = 0; i < FRAMES; i++) {
        EQ(picture(alone, info, &grey[i], red), 1);
        times[i] = info[1];
    }
    EQ(times[0], late * 40000);
    for (int i = late > 0 ? -2 : 0; i < 14; i++) { // at 0, on the way to the first picture, and at each one behind it
        int64_t cut = i < 0 ? times[0] * (i + 2) / 2 : times[i];
        EQ(pion_ffmpeg_reader_seek(alone, 1500000), 0);
        EQ(picture(alone, info, &got, red), 1);
        EQ(pion_ffmpeg_reader_seek(alone, cut), 0);
        EQ(picture(alone, info, &got, red), 1);
        EQ(info[1], times[FFMAX(i, 0)]);
        EQ(got, grey[FFMAX(i, 0)]);

        int16_t want[1536 * 2], sound[1536 * 2];
        int n = avi_sound_at(straight, cut, want), error = 0;
        EQ(pion_ffmpeg_reader_seek(r, 1500000), 0);
        avi_sound_at(r, 1500000, sound);
        EQ(pion_ffmpeg_reader_seek(r, cut), 0);
        EQ(avi_sound_at(r, cut, sound), n);
        for (int k = 0; k < n; k++) {
            error += abs(sound[k] - want[k]);
        }
        CHECK(error < n * 10);
        error = 0;
        EQ(pion_ffmpeg_reader_seek(heard_only, 1500000), 0);
        avi_sound_at(heard_only, 1500000, sound);
        EQ(pion_ffmpeg_reader_seek(heard_only, cut), 0);
        EQ(avi_sound_at(heard_only, cut, sound), n);
        for (int k = 0; k < n; k++) {
            error += abs(sound[k] - want[k]);
        }
        CHECK(error < n * 10);
        EQ(pion_ffmpeg_reader_seek(r, cut), 0);
        for (int seen = 0; !seen;) {
            uint8_t *out = NULL;
            CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
            seen = info[0] == PION_FFMPEG_KIND_VIDEO;
            got = seen ? out[(H * 3 / 4 * W + W * 3 / 4) * 4 + 1] : got;
            pion_ffmpeg_free(out);
        }
        EQ(info[1], times[FFMAX(i, 0)]);
        EQ(got, grey[FFMAX(i, 0)]);
    }
    EQ(pion_ffmpeg_reader_close(alone), 0);
    EQ(pion_ffmpeg_reader_close(heard_only), 0);
    EQ(pion_ffmpeg_reader_close(straight), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(path) == 0);
}

// Two sounds beside the pictures, each track beginning at a time of its own (`late`, in its ticks). Where the other sound has not
// begun yet, looking for that must not cost the first one what it needs before the cut.
static void avi_two(const char *path, const char *names, int64_t len, const int *late) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + 2 * PION_FFMPEG_ACFG_CELLS] = {
        1, W, H, FPS, 1, 4000000, 1, 0, 0, 2, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0, 0, 0, RATE, 2, 0, 0, 0};
    int64_t both[PION_FFMPEG_RCFG_CELLS + 2] = {1, 1, 0, 0, 0, 0, 1, 0, 2, [PION_FFMPEG_RCFG_CELLS] = 1, 2};
    int64_t sounds[PION_FFMPEG_RCFG_CELLS + 2] = {0, 1, 0, 0, 0, 0, 1, 0, 2, [PION_FFMPEG_RCFG_CELLS] = 1, 2};
    static uint8_t rgba[W * H * 4];
    static int16_t pcm[PER * 2], want[PER * 2], got[PER * 2];
    int64_t w = writer(path, names, len, cfg), info[16];
    CHECK(w > 0);
    for (int i = 0; i < FRAMES; i++) {
        paint(rgba, i);
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        for (int t = 0; t < 2; t++) {
            sound(pcm, i * PER + t * 5000, PER);
            EQ(pion_ffmpeg_writer_audio(w, t, (uint8_t *)pcm, sizeof(pcm)), 0);
        }
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    avi_starts(path, late);

    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), both);
    int64_t only_both = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), sounds);
    CHECK(r > 0 && only_both > 0);
    for (int t = 0; t < 2; t++) {
        int64_t alone[PION_FFMPEG_RCFG_CELLS + 1] = {0, 1, 0, 0, 0, 0, 1, 0, 1, [PION_FFMPEG_RCFG_CELLS] = t + 1};
        int64_t straight = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), alone);
        int64_t one = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), alone);
        uint8_t *out = NULL;
        CHECK(straight > 0 && one > 0 && pion_ffmpeg_reader_next(straight, &out, info) > 0);
        pion_ffmpeg_free(out);
        int64_t first = info[1];
        // A sound-only reader jumping to 0 (before the track's own first packet or before late pictures) must land cleanly.
        EQ(pion_ffmpeg_reader_seek(one, 1700000), 0);
        avi_track_at(one, t + 1, 1700000, got);
        EQ(pion_ffmpeg_reader_seek(one, 0), 0);
        CHECK(pion_ffmpeg_reader_next(one, &out, info) > 0);
        EQ(info[0], PION_FFMPEG_KIND_AUDIO);
        EQ(info[1], first);
        pion_ffmpeg_free(out);

        int64_t cut = 40000;
        for (; cut < first + info[2]; cut += 40000) { // the piece that came is gone
        }
        for (; cut < 1700000; cut += 40000) {
            int n = avi_track_at(straight, t + 1, cut, want);
            const int64_t readers[3] = {r, only_both, one};
            // Sound-only readers only need the early boundary (before late video/audio) and one late cut.
            const int n_readers = cut < 600000 || cut == 1600000 ? 3 : 1;
            for (int k = 0; k < n_readers; k++) {
                int error = 0;
                EQ(pion_ffmpeg_reader_seek(readers[k], 1700000), 0);
                avi_track_at(readers[k], t + 1, 1700000, got);
                EQ(pion_ffmpeg_reader_seek(readers[k], cut), 0);
                EQ(avi_track_at(readers[k], t + 1, cut, got), n);
                for (int i = 0; i < n; i++) {
                    error += abs(got[i] - want[i]);
                }
                CHECK(error < n * 10);
            }
        }
        EQ(pion_ffmpeg_reader_close(one), 0);
        EQ(pion_ffmpeg_reader_close(straight), 0);
    }
    EQ(pion_ffmpeg_reader_close(only_both), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(path) == 0);
}

// An AVI of sound alone whose default track (0) begins later than track 1.
static void avi_sound_only(const char *path) {
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + 2 * PION_FFMPEG_ACFG_CELLS] = {
        0, 0, 0, 0, 0, 0, 1, 0, 0, 2, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0, 0, 0, RATE, 2, 0, 0, 0};
    int64_t w = writer(path, NAMES("avi\0\0\0\0\0" AAC "\naac_pns=0\0pcm_s16le\0"), cfg), info[16];
    CHECK(w > 0);
    static int16_t pcm[PER * 2], want[PER * 2], got[PER * 2];
    for (int i = 0; i < FRAMES; i++) {
        for (int t = 0; t < 2; t++) {
            sound(pcm, i * PER + t * 5000, PER);
            EQ(pion_ffmpeg_writer_audio(w, t, (uint8_t *)pcm, sizeof(pcm)), 0);
        }
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    int64_t size = 0;
    uint8_t *film = slurp(path, &size), *p = film;
    const int late[2] = {20, 4800}; // track 0 (~427 ms) starts later than track 1 (100 ms)
    for (int t = 0; t < 2; t++, p += 48) {
        for (; memcmp(p, "strh", 4) != 0; p++) {
        }
        AV_WL32(p + 36, late[t]);
    }
    rewrite(path, film, (size_t)size);
    free(film);

    for (int t = 0; t < 2; t++) {
        int64_t one_cfg[PION_FFMPEG_RCFG_CELLS + 1] = {0, 1, 0, 0, 0, 0, 1, 0, 1, [PION_FFMPEG_RCFG_CELLS] = t};
        int64_t straight = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), one_cfg);
        int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), one_cfg);
        uint8_t *out = NULL;
        CHECK(straight > 0 && r > 0 && pion_ffmpeg_reader_next(straight, &out, info) > 0);
        int64_t first = info[1];
        pion_ffmpeg_free(out);
        EQ(pion_ffmpeg_reader_seek(r, 1500000), 0);
        avi_track_at(r, t, 1500000, got);
        EQ(pion_ffmpeg_reader_seek(r, 0), 0);
        CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
        EQ(info[0], PION_FFMPEG_KIND_AUDIO);
        EQ(info[1], first);
        pion_ffmpeg_free(out);
        int64_t cut = 200000;
        for (; cut < first + info[2]; cut += 40000) {
        }
        int n = avi_track_at(straight, t, cut, want), error = 0;
        EQ(pion_ffmpeg_reader_seek(r, 1500000), 0);
        avi_track_at(r, t, 1500000, got);
        EQ(pion_ffmpeg_reader_seek(r, cut), 0);
        EQ(avi_track_at(r, t, cut, got), n);
        for (int i = 0; i < n; i++) {
            error += abs(got[i] - want[i]);
        }
        CHECK(error < n * 10);
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(pion_ffmpeg_reader_close(straight), 0);
    }
    CHECK(unlink(path) == 0);
}

static void test_avi_jumps(void) {
    char path[512];
    make(at(path, "back.avi"), NAMES("avi\0\0mpeg4\0\0g=6\nbf=2\0pcm_s16le\0"), 4000000);
    avi_jumps(path);
    if (pion_ffmpeg_has_codec("mpeg1video", 10, 1)) {
        make(at(path, "first.avi"), NAMES("avi\0\0mpeg1video\0\0g=6\nbf=2\0pcm_s16le\0"), 4000000);
        avi_jumps(path);
    } else {
        printf("skipped: AVI jumps, mpeg1video encoder not in this build\n");
    }

    // Even before the first video reference is shown the sound has begun.
    make(at(path, "early.avi"), NAMES("avi\0\0mpeg4\0\0g=6\nbf=2\0" AAC), 4000000);
    int64_t r = reader(path, 1, 1), info[16];
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_seek(r, 9000), 0);
    do {
        uint8_t *out = NULL;
        CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
        pion_ffmpeg_free(out);
    } while (info[0] != PION_FFMPEG_KIND_AUDIO);
    EQ(info[1], 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(path) == 0);

    // With noise substitution off, AAC gives the same packet each time.
    if (takes(PLAIN, 0, 5)) {
        avi_overlap(at(path, "aac.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0" AAC));
    }
    if (takes(PLAIN, 1, 5)) {
        avi_overlap(at(path, "mp2.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0mp2\0"));
    }
    if (pion_ffmpeg_has_codec("ac3", 3, 1)) {
        // Give AC-3 enough bits to keep the decoder from filling in noise.
        avi_overlap(at(path, "ac3.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0ac3\0b=640000"));
    } else {
        printf("skipped: AVI jumps, ac3 encoder not in this build\n");
    }
    if (pion_ffmpeg_has_codec("libmp3lame", 10, 1)) {
        // At a low bit rate a packet holds on to what several before it have left.
        if (takes(PLAIN, 3, 5)) {
            avi_overlap(at(path, "mp3.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0libmp3lame\0b=32000"));
        }
    } else {
        printf("skipped: AVI jumps, libmp3lame encoder not in this build\n");
    }

    for (int li = 0, late = 0; late <= 10; late += 5, li++) {
        if (takes(PLAIN, li * 3, 5)) {
            avi_late(at(path, "late.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0" AAC), late);
        }
        if (takes(PLAIN, li * 3 + 1, 5)) {
            avi_late(at(path, "late.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0mp2\0"), late);
        }
        if (pion_ffmpeg_has_codec("libmp3lame", 10, 1) && takes(PLAIN, li * 3 + 2, 5)) {
            avi_late(at(path, "late.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0libmp3lame\0b=32000"), late);
        }
    }

    // The second sound begins 1.5 s later; then all begin late, the second one, whose index counts bytes, before the others.
    if (takes(PLAIN, 0, 3)) {
        avi_two(at(path, "two.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0" AAC "\0pcm_s16le\0"), (int[]){0, 0, 72000});
    }
    if (takes(PLAIN, 1, 3)) {
        avi_two(at(path, "two.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0" AAC "\0pcm_s16le\0"), (int[]){10, 14, 4800});
    }
    if (pion_ffmpeg_has_codec("libmp3lame", 10, 1)) {
        avi_two(at(path, "two.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0libmp3lame\0b=32000\0pcm_s16le\0"), (int[]){0, 0, 72000});
    }

    // The sound begins before a keyframe, the pictures do not: none of the group before it is decoded.
    make(at(path, "group.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0" AAC), 4000000);
    int64_t times[FRAMES];
    r = reader(path, 1, 0);
    CHECK(r > 0);
    for (int i = 0; i < FRAMES; i++) {
        uint8_t red[4];
        int grey = 0;
        EQ(picture(r, info, &grey, red), 1);
        times[i] = info[1];
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    r = reader(path, 1, 1);
    CHECK(r > 0);
    for (int i = 0; i < FRAMES; i++) {
        int before = READ();
        EQ(pion_ffmpeg_reader_seek(r, times[i]), 0);
        do {
            uint8_t *out = NULL;
            CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
            pion_ffmpeg_free(out);
        } while (info[0] != PION_FFMPEG_KIND_VIDEO);
        EQ(info[1], times[i]);
        CHECK(READ() - before <= (i % 12 + 1) * 4 + 12); // two or three packets of sound come with each picture
    }
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(path) == 0);

    // AVI fills each gap between pictures with empty chunks. Interleave sound
    // so that a jump can start in that gap even when only video is requested.
    make_sparse(at(path, "empty.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0pcm_s16le\0"), 600);
    avi_jumps(path);
    avi_sound_only(at(path, "sound.avi"));
}

// How bright the next picture is, of a reader that gives sound as well.
static int grey_beside(int64_t r, int64_t *info) {
    for (int grey = -1;;) {
        uint8_t *out = NULL;
        CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
        grey = info[0] == PION_FFMPEG_KIND_VIDEO ? out[(info[4] * 3 / 4 * info[3] + info[3] * 3 / 4) * 4 + 1] : grey;
        pion_ffmpeg_free(out);
        if (grey >= 0) {
            return grey;
        }
    }
}

// FFmpeg dates such a picture by the packet that brings it out of the decoder. So a keyframe comes later than the index says, and
// later still where others are shown before it. Each picture is sought from elsewhere, at its beginning and just before its end, and
// has to come as in a straight read, and the sound of its time with it. `rate` of them are shown in a second.
static void avi_undated(const char *path, int count, int rate, int sounds) {
    int64_t alone = reader(path, 1, 0), info[16], times[UNDATED], lasts[UNDATED];
    int grey[UNDATED], got = 0;
    uint8_t red[4];
    CHECK(alone > 0);
    for (int i = 0; i < count; i++) {
        EQ(picture(alone, info, &grey[i], red), 1);
        times[i] = info[1];
        lasts[i] = info[2];
        CHECK(i == 0 || grey[i] > grey[i - 1]);
        EQ(times[i], av_rescale(i + 2, 1000000, rate)); // two are still in the decoder when the first one comes
        EQ(lasts[i], av_rescale(i + 3, 1000000, rate) - times[i]);
    }
    // The film is over when the last picture is, or the sound.
    const int64_t over = times[count - 1] + lasts[count - 1];
    CHECK(sounds ? length_us(alone) >= over : length_us(alone) == over);
    EQ(picture(alone, info, &got, red), 0);
    for (int i = 0; i < 2 * count; i++) {
        int k = i / 2;
        EQ(pion_ffmpeg_reader_seek(alone, i < count ? times[count * 2 / 3] : 0), 0);
        EQ(picture(alone, info, &got, red), 1);
        EQ(pion_ffmpeg_reader_seek(alone, i % 2 != 0 && k + 1 < count ? times[k + 1] - 1000 : times[k]), 0);
        EQ(picture(alone, info, &got, red), 1);
        EQ(info[1], times[k]);
        EQ(info[2], lasts[k]);
        EQ(got, grey[k]);
    }
    EQ(pion_ffmpeg_reader_close(alone), 0);
    int64_t straight = sounds ? reader(path, 1, 1) : 0, r = sounds ? reader(path, 1, 1) : 0;
    CHECK(!sounds || (straight > 0 && r > 0));
    for (int k = 0; sounds && k + 2 < count; k++) {
        int16_t want[1536 * 2], sound[1536 * 2];
        int n = avi_sound_at(straight, times[k], want), error = 0;
        EQ(pion_ffmpeg_reader_seek(r, times[k]), 0);
        EQ(avi_sound_at(r, times[k], sound), n);
        for (int i = 0; i < n; i++) {
            error += abs(sound[i] - want[i]);
        }
        CHECK(error < n * 10);
        EQ(pion_ffmpeg_reader_seek(r, times[k]), 0);
        EQ(grey_beside(r, info), grey[k]);
        EQ(info[1], times[k]);
    }
    CHECK(!sounds || (pion_ffmpeg_reader_close(straight) == 0 && pion_ffmpeg_reader_close(r) == 0));
}

static void test_avi_undated(void) {
    char path[512], beside[512];
    int made_beside = 0;
    for (int i = 0; i < 12; i++) {
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        if (i / 2 % 2 && !made_beside) {
            make(at(beside, "beside.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0mp2\0"), 4000000);
            made_beside = 1;
        }
        make_undated(at(path, "undated.avi"), i % 2, UNDATED_APART[i / 4], i / 2 % 2 ? beside : NULL);
        avi_undated(path, i % 2 ? UNDATED_HEVCS : UNDATED, FPS, i / 2 % 2);
        CHECK(unlink(path) == 0);
    }
    if (made_beside) {
        CHECK(unlink(beside) == 0);
    }
    // With 66 pictures a second none lasts a whole number of microseconds. Each has to end where the next one begins, also the last two.
    for (int hevc = 0; hevc < 2; hevc++) {
        if (!takes(PLAIN, 12 + hevc, 5)) {
            continue;
        }
        int64_t len = 0, at_rate = 0;
        make_undated(at(path, "undated.avi"), hevc, 1, NULL);
        uint8_t *data = slurp(path, &len);
        while (at_rate < 1000 && memcmp(data + at_rate, "strh", 4) != 0) {
            at_rate++;
        }
        at_rate += 8 + 24;
        EQ(AV_RL32(data + at_rate), FPS);
        AV_WL32(data + at_rate, 66);
        rewrite(path, data, (size_t)len);
        free(data);
        avi_undated(path, hevc ? UNDATED_HEVCS : UNDATED, 66, 0);
        CHECK(unlink(path) == 0);
    }
}

// The pictures of `a` beside all that `b` has, in one AVI, with so many zeros `behind` each packet of `b`.
static void make_pair(const char *path, const char *a, const char *b, int behind) {
    AVFormatContext *in[2] = {NULL, NULL}, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, "avi", path) >= 0);
    for (int k = 0; k < 2; k++) {
        CHECK(avformat_open_input(&in[k], k == 0 ? a : b, NULL, NULL) >= 0 && avformat_find_stream_info(in[k], NULL) >= 0);
        for (int i = 0; i <= k && i < (int)in[k]->nb_streams; i++) {
            AVStream *st = avformat_new_stream(out, NULL);
            CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in[k]->streams[i]->codecpar) >= 0);
            st->time_base = in[k]->streams[i]->time_base;
        }
    }
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    for (int k = 0; k < 2; k++) {
        while (av_read_frame(in[k], pkt) >= 0) {
            if (pkt->stream_index > k) {
                av_packet_unref(pkt);
                continue;
            }
            AVRational tick = in[k]->streams[pkt->stream_index]->time_base;
            pkt->stream_index += k;
            av_packet_rescale_ts(pkt, tick, out->streams[pkt->stream_index]->time_base);
            if (k == 1 && behind > 0) {
                const int size = pkt->size;
                CHECK(av_grow_packet(pkt, behind) >= 0);
                memset(pkt->data + size, 0, (size_t)behind);
            }
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
        avformat_close_input(&in[k]);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    av_packet_free(&pkt);
}

// FFmpeg counts the empty chunks between the sound where a jump ends and the picture that it leads to once more. All that is read
// from there on has the time that it has in a straight read, each stream of pictures its own, and nothing is missing.
static void avi_read_on(const char *film) {
    static read_on_t all[READ_ON], some[READ_ON];
    for (int decode = 0; decode < 2; decode++) {
        int n = read_on_all(film, decode, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, all);
        for (int64_t from = 10000; from < 1700000; from += 70000) {
            int m = read_on_all(film, decode, from, from + 200000, some);
            for (int i = 0; i < n; i++) {
                const int64_t at = decode || all[i].info[2] == PION_FFMPEG_UNKNOWN ? all[i].info[3] : all[i].info[2];
                int found = at < from || at >= from + 200000 ||
                            (!decode && all[i].info[1] == PION_FFMPEG_KIND_AUDIO); // PacketReader passes over what lies before the keyframe
                for (int k = 0; k < m; k++) {
                    found |= some[k].info[0] == all[i].info[0] && some[k].info[3] == all[i].info[3];
                }
                CHECK(found);
            }
            for (int k = 0; k < m; k++) {
                int found = 0;
                for (int i = 0; i < n; i++) {
                    found |= some[k].info[0] == all[i].info[0] && memcmp(some[k].info + 2, all[i].info + 2, 2 * sizeof(*all[i].info)) == 0 &&
                             some[k].crc == all[i].crc;
                }
                CHECK(found);
            }
        }
    }
}

static void test_avi_read_on(void) {
    char path[512], other[512], pair[512], out[512];
    make_sparse(at(path, "sparse.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), 600);
    avi_read_on(path);
    at(out, "copied.mkv");
    for (int64_t from = 10000; from < 1600000; from += 110000) {
        int64_t actual = 0, h = remuxer(out, 0);
        EQ(add(h, path, from, from + 330000, &actual), 0);
        EQ(run(h), 0);
        EQ(pion_ffmpeg_remux_close(h), 0);
        avi_copied(path, out, from, from + 330000);
    }
    make_sparse(at(other, "other.avi"), NAMES("avi\0\0mpeg4\0\0g=12\nsc_threshold=1000000000\0pcm_s16le\0"), 500);
    make_pair(at(pair, "pair.avi"), path, other, 0);
    avi_read_on(pair);
    CHECK(unlink(path) == 0 && unlink(other) == 0 && unlink(pair) == 0 && unlink(out) == 0);
}

// The sound behind a jump is from `to` on that of a straight read, for which `straight` goes on to it. With the pictures of an MPEG-TS
// some of it can be missing, as with the `ffmpeg` command: then (`loose`) it only has to begin soon.
static void pieces_at(int64_t r, int64_t straight, int64_t to, int loose) {
    int16_t want[1152 * 2], got[1152 * 2];
    int64_t info[16] = {0};
    EQ(pion_ffmpeg_reader_seek(r, to), 0);
    while (loose && (info[0] != PION_FFMPEG_KIND_AUDIO || info[1] + info[2] <= to)) {
        uint8_t *out = NULL;
        CHECK(pion_ffmpeg_reader_next(r, &out, info) > 0);
        pion_ffmpeg_free(out);
    }
    CHECK(info[1] < to + 100000);
    if (loose) {
        return;
    }
    int n = avi_sound_at(straight, to, want), from = (int)(to % 24000 * RATE / 1000000) * 2, error = 0;
    EQ(avi_sound_at(r, to, got), n);
    for (int i = from; i < n; i++) {
        error += abs(got[i] - want[i]);
    }
    CHECK(error < (n - from) * 10);
}

// Where MP2 lies across the packets, a jump lands within a frame, and a few bytes there can pass for a header: then FFmpeg gives a
// piece that has neither the beginning of a frame nor its end. No such piece may end the read, not even at the place that is sought.
static void test_avi_pieces(void) {
    static const char *const names[] = {"piece.ts", "piece.avi", "late.avi"};
    char src[512], path[512];
    if (!can_lay(names[0], "mpeg2video", "mp2") || !can_lay(names[1], "mpeg2video", "mp2")) {
        return;
    }
    make_frames(at(src, "whole.mkv"), NAMES("\0\0mpeg2video\0\0g=12\0mp2\0"), 1000000, AHEAD_FRAMES);
    for (int i = 0; i < 4; i++) {
        if (i == 2) { // before a keyframe the sound has to begin elsewhere than the pictures: here that is so at each jump
            make_frames(src, NAMES("\0\0mpeg2video\0\0g=1\0mp2\0"), 1000000, AHEAD_FRAMES);
        }
        if (i % 2 == 0) {
            rest_pieces(src, at(path, names[i / 2]), SPLIT_SOUND);
        }
        int64_t r = reader(path, i % 2, 1), straight = reader(path, 0, 1);
        CHECK(r > 0 && straight > 0);
        for (int k = 1; k <= 160; k++) {
            if (takes(PLAIN, k, 7)) {
                pieces_at(r, straight, k * INT64_C(40000), i == 1);
            }
        }
        CHECK(pion_ffmpeg_reader_close(r) == 0 && pion_ffmpeg_reader_close(straight) == 0);
        CHECK(i % 2 == 0 || unlink(path) == 0);
    }
    // Before the second sound begins, a jump looks for it as far back as the beginning, in vain, and then goes back for the first one.
    rest_pieces(src, at(path, names[2]), LATE_SOUND);
    int64_t both[PION_FFMPEG_RCFG_CELLS + 2] = {1, 1, [6] = 1, [8] = 2, [PION_FFMPEG_RCFG_CELLS] = 1, 2};
    int64_t straight = reader(path, 0, 1);
    CHECK(straight > 0);
    for (int k = 1; k < 25; k++) {
        if (takes(PLAIN, k, 7)) {
            int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), both);
            CHECK(r > 0);
            pieces_at(r, straight, k * INT64_C(120000), 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
    }
    EQ(pion_ffmpeg_reader_close(straight), 0);
    CHECK(unlink(path) == 0 && unlink(src) == 0);
}

#if !WITH_TSAN
#include "pion_ffmpeg_avi_once_test.h"
#include "pion_ffmpeg_avi_test.h"
#endif
#include "pion_ffmpeg_mpegts_test.h"

// A seek in an MP4 takes no more pictures than from the last keyframe on, wherever it goes: just before a keyframe that pictures
// shown before it refer to, and just behind one in a film that was trimmed without encoding it anew. For both FFmpeg guesses
// wrong when the keyframe is shown, since an index only says when it is decoded.
static void test_seek_nearest(void) {
    char v[512], out[512];
    for (int closed = 0; closed < 2; closed++) { // no picture refers to a keyframe that is shown behind it
        int64_t keys[NEXT_KEYS], actual = 0, cut = 0, info[16];
        pkt_t pictures[NEXT_FRAMES + 16] = {0};
        int count = 0;
        at(v, closed ? "closed.mp4" : "v.mp4");
        if (closed) {
            make(v, NAMES("\0\0mpeg4\0\0g=12\nbf=2\nflags=+cgop\nsc_threshold=1000000000\0" AAC), 1000000);
        }
        int n_keys = keys_of(v, keys, pictures, &count, &cut);
        EQ(count, FRAMES);
        CHECK(n_keys >= 5);
        for (int first = 0; first < 24; first += first == 11 ? 2 : 1) { // (12 begins with a keyframe that lasts for three pictures)
            if (!takes(PLAIN, first, 5)) {
                continue;
            }
            const char *film = first == 0 ? v : at(out, "trimmed.mp4");
            if (first > 0) {
                int64_t h = add_hidden(out, PION_FFMPEG_COPY_ALL, 0, v, first * 40000, PION_FFMPEG_UNKNOWN, &actual);
                EQ(run(h), 0);
                EQ(pion_ffmpeg_remux_close(h), 0);
            }
            int64_t r = reader(film, 1, 0), both = reader(film, 1, 1);
            CHECK(r > 0 && both > 0);
            CHECK(IN_ORDER(r) != 0); // unedited and start-trimmed B-frame MP4s stay in-order
            for (int n = first, k = 0; n < FRAMES; n++) {
                int seeks = SEEKS();
                while (k + 1 < n_keys && keys[k + 1] <= n * 40000) {
                    k++;
                }
                CHECK(taken_to(r, (n - first) * 40000, n) <= n - keys[k] / 40000 + 4); // it gives a picture once three more have come
                // FFmpeg goes there itself, but for places close to a keyframe. Of an open film the first one is unlike all others.
                int is_close = n < keys[k] / 40000 + 2 || (k + 1 < n_keys && n >= keys[k + 1] / 40000 - 2);
                CHECK(SEEKS() - seeks <= (!is_close ? 1 : k == 0 && !closed ? 3 : 2));
            }
            if (first <= 1) {
                int target = (int)(keys[1] / 40000) - (first == 0);
                KEEP_SEEN(1); // as in a large film, where `go_nearer` cannot keep what it looked at
                CHECK(taken_to(r, (target - first) * 40000, target) <= 16);
                KEEP_SEEN(0);
            }
            for (int n = first; n < FRAMES; n += 5) { // and the sound begins there too
                int64_t from = (n - first) * 40000 + 20000, len = 0;
                uint8_t *data = NULL;
                EQ(pion_ffmpeg_reader_seek(both, from), 0);
                while ((len = pion_ffmpeg_reader_next(both, &data, info)) > 0 && info[0] != PION_FFMPEG_KIND_AUDIO) {
                    pion_ffmpeg_free(data);
                }
                pion_ffmpeg_free(data);
                CHECK(len > 0 && info[1] <= from + 1000 && info[1] + info[2] > from - 1000);
            }
            EQ(pion_ffmpeg_reader_close(both), 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
    }
    unlink(out);
    unlink(v);
    // Of each of two pieces the first picture, and how many it has. Put {15, 1, 1, 10} first so its open-GOP
    // case (i == 0) always runs under ASan too, not only in plain builds.
    static const int edits[][4] = {{15, 1, 1, 10}, {16, 16, 34, 10}, {15, 9, 22, 9}, {0, 9, 19, 9}, {5, 19, 12, 9}, {25, 14, 40, 9}};
    char whole_open[512], whole_closed[512];
    int has_open = 0, has_closed = 0;
    at(whole_open, "whole_open.ts");
    at(whole_closed, "whole_closed.ts");
    for (size_t i = 0; i < 2 * sizeof(edits) / sizeof(edits[0]); i++) {
        if (!takes(PLAIN, (int)i, 3)) {
            continue;
        }
        const int *e = edits[i / 2];
        const char *src = i % 2 != 0 ? whole_closed : whole_open;
        if (i % 2 != 0) { // closed GOP
            if (!has_closed) {
                make(whole_closed, NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\nqmax=4\nflags=+cgop\nsc_threshold=1000000000\0mp2\0"), 4000000);
                has_closed = 1;
            }
        } else { // open GOP (no +cgop)
            if (!has_open) {
                make(whole_open, NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\nqmax=4\nsc_threshold=1000000000\0mp2\0"), 4000000);
                has_open = 1;
            }
        }
        make_edits(src, at(out, "edits.mp4"), e[0] * 40, e[1] * 40, e[2] * 40, e[3] * 40);
        if (i == 0) {
            int64_t r = reader(out, 1, 0);
            CHECK(r > 0 && IN_ORDER(r) != 1);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        check_every(out, 30);
        KEEP_SEEN(1); // as in a large film, of which more is seen than is kept
        check_every(out, 60);
        KEEP_SEEN(0);
    }
    unlink(out);
    if (has_closed) {
        unlink(whole_closed);
    }
    // Two edited MP4s whose index entries keep strictly increasing timestamps and `n <= nb_frames`:
    // (1) an end-trimmed open-GOP (bf=2) edit (`0..480 ms`): file position also increases, and only the mid-stream
    //     hidden keyframe (`AVINDEX_DISCARD_FRAME | AVINDEX_KEYFRAME`) preceding the trailing B-frames reveals the cut;
    // (2) last GOP to EOF followed by the first GOP (`bf=0`, `1440..2000 ms` then `0..480 ms`): no hidden frames precede
    //     any visible frame, so only file position stepping back reveals the second piece.
    // Both must be rejected by `is_in_order` and seek accurately to every frame.
    {
        char alone[512];
        if (!has_open) {
            make(whole_open, NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\nqmax=4\nsc_threshold=1000000000\0mp2\0"), 4000000);
            has_open = 1;
        }
        int64_t actual = 0, rem = remuxer(at(alone, "alone.ts"), PION_FFMPEG_COPY_VIDEO);
        EQ(add(rem, whole_open, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(rem), 0);
        EQ(pion_ffmpeg_remux_close(rem), 0);
        dress(alone, at(out, "forward_hidden_edits.mp4"), "mp4", 0, 1000000);
        unlink(alone);
        int64_t len = 0;
        uint8_t *raw = slurp(out, &len);
        uint8_t *elst = find_box(raw, len, "elst");
        const uint8_t *mvhd = find_box(raw, len, "mvhd");
        CHECK(elst[0] == 0 && elst[7] == 2 && mvhd[0] == 0);
        write_be32(elst + 20, 480 * read_be32(mvhd + 12) / 1000);
        FILE *f = fopen(out, "wb");
        CHECK(f != NULL && fwrite(raw, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
        free(raw);
        int64_t r = reader(out, 1, 0);
        CHECK(r > 0 && IN_ORDER(r) != 1);
        EQ(pion_ffmpeg_reader_close(r), 0);
        check_every(out, 30);

        // Seek beyond the trim. The last visible B picture precedes the hidden
        // keyframe in presentation order and still needs the previous group.
        r = reader(out, 1, 0);
        CHECK(r > 0);
        EQ(pion_ffmpeg_reader_seek(r, 1500000), 0);
        int64_t info[16], last = -1, got;
        uint8_t *data = NULL;
        while ((got = pion_ffmpeg_reader_next_step(r, &data, info)) > 0) {
            EQ(info[0], PION_FFMPEG_KIND_PASSED);
            last = info[1];
        }
        EQ(got, 0);
        EQ(last, 440000);
        EQ(pion_ffmpeg_reader_close(r), 0);
        unlink(out);

        at(v, "whole.ts");
        make(v, NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=0\nqmax=4\nsc_threshold=1000000000\0mp2\0"), 4000000);
        make_edits(v, at(out, "repeat_pos_edits.mp4"), 1440, 560, 0, 480);
        unlink(v);
        r = reader(out, 1, 0);
        CHECK(r > 0 && IN_ORDER(r) != 1);
        EQ(pion_ffmpeg_reader_close(r), 0);
        check_every(out, 30);
        unlink(out);
    }
    // A multi-edit (!has_order) MP4 whose audio starts at 0.00 s while video starts at 0.60 s:
    // early seeks (0 s, 100 ms) must preserve leading audio instead of jumping to video's first keyframe DTS.
    {
        at(out, "early_edits.mp4");
        AVFormatContext *in = NULL, *dst = NULL;
        AVPacket *pkt = av_packet_alloc();
        const AVRational us = {1, 1000000};
        EQ(avformat_open_input(&in, whole_open, NULL, NULL), 0);
        CHECK(avformat_find_stream_info(in, NULL) >= 0);
        CHECK(avformat_alloc_output_context2(&dst, NULL, "mp4", out) >= 0);
        int v_idx = -1;
        for (unsigned s = 0; s < in->nb_streams; s++) {
            AVStream *st = avformat_new_stream(dst, NULL);
            CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[s]->codecpar) >= 0);
            st->codecpar->codec_tag = 0;
            st->time_base = in->streams[s]->time_base;
            st->avg_frame_rate = in->streams[s]->avg_frame_rate;
            if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                v_idx = (int)s;
            }
        }
        CHECK(v_idx >= 0);
        CHECK(avio_open(&dst->pb, out, AVIO_FLAG_WRITE) >= 0);
        CHECK(avformat_write_header(dst, NULL) >= 0);
        while (av_read_frame(in, pkt) >= 0) {
            AVRational from_tb = in->streams[pkt->stream_index]->time_base;
            AVRational to_tb = dst->streams[pkt->stream_index]->time_base;
            av_packet_rescale_ts(pkt, from_tb, to_tb);
            if (pkt->stream_index == v_idx) {
                int64_t shift = av_rescale_q(600000, us, to_tb);
                if (pkt->pts != AV_NOPTS_VALUE) {
                    pkt->pts += shift;
                }
                if (pkt->dts != AV_NOPTS_VALUE) {
                    pkt->dts += shift;
                }
            }
            pkt->pos = -1;
            CHECK(av_interleaved_write_frame(dst, pkt) >= 0);
            av_packet_unref(pkt);
        }
        CHECK(av_write_trailer(dst) >= 0);
        avio_closep(&dst->pb);
        avformat_free_context(dst);
        avformat_close_input(&in);
        av_packet_free(&pkt);

        // Append a third (backward-jumping) edit entry to video's elst inside moov (after mdat, so stco stays valid).
        int64_t len = 0;
        uint8_t *raw = slurp(out, &len);
        uint8_t *moov = find_box(raw, len, "moov");
        uint8_t *mvhd = find_box(moov, raw + len - moov, "mvhd");
        uint8_t *trak = find_box(moov, raw + len - moov, "trak");
        uint8_t *edts = find_box(trak, raw + len - trak, "edts");
        uint8_t *elst = find_box(edts, raw + len - edts, "elst");
        uint8_t *mdhd = find_box(trak, raw + len - trak, "mdhd");
        CHECK(elst[0] == 0 && elst[7] == 2 && mvhd[0] == 0 && mdhd[0] == 0);
        uint32_t m_scale = read_be32(mvhd + 12), t_scale = read_be32(mdhd + 12);
        int64_t begin = read_be32(elst + 24);
        write_be32(elst + 20, (uint32_t)(600 * m_scale / 1000));
        write_be32(elst + 24, (uint32_t)(begin + 1200 * (int64_t)t_scale / 1000));
        write_be32(moov - 8, read_be32(moov - 8) + 12);
        write_be32(trak - 8, read_be32(trak - 8) + 12);
        write_be32(edts - 8, read_be32(edts - 8) + 12);
        write_be32(elst - 8, read_be32(elst - 8) + 12);
        elst[7] = 3;
        size_t ins = (size_t)(elst + 32 - raw);
        uint8_t extra[12];
        write_be32(extra, (uint32_t)(600 * m_scale / 1000));
        write_be32(extra + 4, (uint32_t)(begin + 200 * (int64_t)t_scale / 1000));
        write_be32(extra + 8, 0x00010000u);
        FILE *f = fopen(out, "wb");
        CHECK(f != NULL && fwrite(raw, 1, ins, f) == ins && fwrite(extra, 1, 12, f) == 12 &&
              fwrite(raw + ins, 1, (size_t)len - ins, f) == (size_t)len - ins && fclose(f) == 0);
        free(raw);

        static const int64_t both_cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
        int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), both_cfg);
        CHECK(h > 0);
        static const int64_t seeks[3] = {-1, 0, 100000};
        for (int k = 0; k < 3; k++) {
            if (seeks[k] >= 0) {
                EQ(pion_ffmpeg_reader_seek(h, seeks[k]), 0);
            }
            int64_t first_a = PION_FFMPEG_UNKNOWN, first_v = PION_FFMPEG_UNKNOWN;
            int64_t einfo[16];
            uint8_t *data = NULL;
            while (first_a == PION_FFMPEG_UNKNOWN || first_v == PION_FFMPEG_UNKNOWN) {
                int64_t n = pion_ffmpeg_reader_next(h, &data, einfo);
                CHECK(n > 0);
                pion_ffmpeg_free(data);
                if (einfo[0] == PION_FFMPEG_KIND_AUDIO && first_a == PION_FFMPEG_UNKNOWN) {
                    first_a = einfo[1];
                } else if (einfo[0] == PION_FFMPEG_KIND_VIDEO && first_v == PION_FFMPEG_UNKNOWN) {
                    first_v = einfo[1];
                }
            }
            int64_t want_a = seeks[k] < 0 ? 0 : seeks[k];
            CHECK(first_a >= want_a - 40000 && first_a <= want_a + 30000);
            CHECK(first_v >= 550000 && first_v <= 650000);
        }
        EQ(pion_ffmpeg_reader_close(h), 0);
    }
    unlink(out);
    unlink(whole_open);
}
#endif // !WITH_TSAN

// Upstream `libavformat/mov.c` (`mov_fix_index`) stopped replaying extra frames during a mid-stream empty edit
// (`media_time == -1`) in FFmpeg 7.1.6 (`61.7.103`), 8.1.4, 9.0.3 (`63.1.103`) and 9.1+. Earlier point releases on
// those branches (such as `9.0.2` at `63.1.102`, `8.0.1` at `62.3.100`, `6.1.1`, `5.1.9`) emit extra visible packets
// during the gap, so only releases known to carry the fix require the exact post-fix packet count.
static int empty_edit_fixed(void) {
    unsigned v = avformat_version();
    if (v >= AV_VERSION_INT(63, 1, 103)) {
        return 1; // FFmpeg 9.0.3+, 9.1+, and later major series
    }
    int maj = 0, min = 0, pat = 0;
    const char *s = pion_ffmpeg_version();
    if (s != NULL) {
        if (s[0] == 'n' || s[0] == 'N') {
            s++;
        }
        if (sscanf(s, "%d.%d.%d", &maj, &min, &pat) == 3) {
            if ((maj == 7 && min == 1 && pat >= 6) || (maj == 8 && (min > 1 || (min == 1 && pat >= 4)))) {
                return 1;
            }
        }
    }
    return 0;
}

// Draining and flushing `video.ctx` at MOV/MP4 edit-list discontinuities (`is_video_edit_jump`):
// 1) Built-in open-GOP MPEG-2 and MPEG-4 multi-piece edits (both backward-dts and monotonic-dts/backward-pos) emit every
//    frame in order across pieces with exact pixels on open, seek(0), and mid-piece seeks.
// 2) `video_skip_us` past the edit boundary does not prematurely emit Piece 1's `last_skipped` at the edit-drain EOF.
// 3) Interleaved `reader_next_sound` across the edit boundary (`aside` + draining) keeps video and audio intact.
// 4) Hardware fallback (`leave_device`) mid-drain still finishes Piece 1 and decodes all of Piece 2.
// 5) Forward open-GOP edits with a mid-stream empty edit keep both `dts` and `pos` strictly increasing on fixed FFmpeg
//    releases (`empty_edit_fixed()`); the piece-closing discarded keyframe (`KD`) triggers exactly one drain+flush,
//    while single-piece trimmed files trigger zero flushes. On builds with `libx265`, real open-GOP HEVC backward
//    edits check frame count and monotonic timestamps, and forward+empty edits verify every CRA/RASL frame and seek
//    pixel-exact by whole-frame CRC.
static void test_edit_list_flush(void) {
    char v[512], out[512];
    static const int64_t v_cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    static const int64_t av_cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};

    // 1. Built-in codecs (mpeg2video open-GOP and mpeg4): backward jump + monotonic-ts repeat-pos jump.
    for (int c = 0; c < 2; c++) {
        at(v, "edit_flush_src.ts");
        if (c == 0) {
            make(v, NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\nqmax=4\nsc_threshold=1000000000\0mp2\0"), 3000000);
        } else {
            make(v, NAMES("mpegts\0\0mpeg4\0\0g=12\nbf=2\nqmax=4\nsc_threshold=1000000000\0mp2\0"), 3000000);
        }
        make_edits(v, at(out, "edit_flush.mp4"), 1200, 640, 200, 640);
        int64_t ref_pts[64];
        uint8_t ref_px[64][64];
        int ref_n = 0;
        for (int pass = 0; pass < 3; pass++) {
            int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
            CHECK(h > 0);
            if (pass == 1) {
                EQ(pion_ffmpeg_reader_seek(h, 0), 0);
            } else if (pass == 2) {
                EQ(pion_ffmpeg_reader_seek(h, 200000), 0);
            }
            int64_t info[16], got = 0, last_pts = INT64_MIN;
            uint8_t *rgba = NULL;
            int n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(n < 64 && info[1] >= last_pts);
                    last_pts = info[1];
                    if (pass == 0) {
                        ref_pts[n] = info[1];
                        memcpy(ref_px[n], rgba, got >= 64 ? 64 : (size_t)got);
                    } else if (pass == 1) {
                        EQ(info[1], ref_pts[n]);
                        CHECK(memcmp(ref_px[n], rgba, got >= 64 ? 64 : (size_t)got) == 0);
                    } else {
                        int idx = n + 5; // 200 ms = 5 frames at 25 fps
                        CHECK(idx < ref_n);
                        EQ(info[1], ref_pts[idx]);
                        CHECK(memcmp(ref_px[idx], rgba, got >= 64 ? 64 : (size_t)got) == 0);
                    }
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(pion_ffmpeg_reader_close(h), 0);
            if (pass == 0) {
                EQ(n, 32);
                ref_n = n;
            } else if (pass == 1) {
                EQ(n, ref_n);
            } else {
                EQ(n, ref_n - 5);
            }
        }

        // 2. `video_skip_us` past Piece 1 must not flush `last_skipped` at the Piece 1->2 edit-drain boundary.
        if (c == 0) {
            int64_t cutoff = ref_pts[20]; // inside Piece 2 (800 ms; Piece 1 ends at 600 ms)
            int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
            CHECK(h > 0);
            EQ(pion_ffmpeg_reader_skip_video(h, cutoff), 0);
            int64_t info[16], got = 0;
            uint8_t *rgba = NULL;
            int n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    int idx = 20 + n;
                    CHECK(idx < ref_n);
                    CHECK(info[1] >= cutoff);
                    EQ(info[1], ref_pts[idx]);
                    CHECK(memcmp(ref_px[idx], rgba, got >= 64 ? 64 : (size_t)got) == 0);
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, ref_n - 20);
            EQ(pion_ffmpeg_reader_take_skipped_video(h), 20);
            EQ(pion_ffmpeg_reader_close(h), 0);
        }

#if defined(PION_FFMPEG_TESTING)
        // 3. Hardware fallback (`leave_device`) right on Piece 1's last frame (while `video_draining == 1`).
        if (c == 0) {
            int64_t hw_cfg[PION_FFMPEG_RCFG_CELLS] = {0};
            hw_cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
            hw_cfg[PION_FFMPEG_RCFG_THREADS] = 1;
            hw_cfg[PION_FFMPEG_RCFG_HARDWARE] = 1;
            pion_ffmpeg_test_device_fails(15, -1, 0);
            int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), hw_cfg);
            CHECK(h > 0);
            CHECK(pion_ffmpeg_test_has_device(h) != 0);
            int64_t info[16], got = 0;
            uint8_t *rgba = NULL;
            int n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(n < ref_n);
                    EQ(info[1], ref_pts[n]);
                    CHECK(memcmp(ref_px[n], rgba, got >= 64 ? 64 : (size_t)got) == 0);
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, ref_n);
            EQ(pion_ffmpeg_test_has_device(h), 0);
            EQ(pion_ffmpeg_reader_close(h), 0);
            pion_ffmpeg_test_device_fails(-1, -1, 0);
        }
#endif
        unlink(out);

        // Monotonic-dts, backward-pos 2-piece edit list (bf=0: 1440..2000ms then 0..480ms): pos_back triggers flush.
        if (c == 0) {
            char v_nb[512];
            make(at(v_nb, "edit_flush_nb.ts"),
                 NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=0\nqmax=4\nsc_threshold=1000000000\0mp2\0"), 3000000);
            make_edits(v_nb, at(out, "edit_flush_pos.mp4"), 1440, 560, 0, 480);
            int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
            CHECK(h > 0);
            int64_t info[16], got = 0, last_pts = -1;
            uint8_t *rgba = NULL;
            int n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(info[1] > last_pts);
                    last_pts = info[1];
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, 26); // Piece 1 (14 frames: 1440..2000 ms) + Piece 2 (12 frames: 0..480 ms)
            CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) == 1);
            EQ(pion_ffmpeg_reader_close(h), 0);
            unlink(out);
            unlink(v_nb);

            // Forward open-GOP edit with a 1 s empty edit (`0..160 ms` + `1000 ms` empty + `1440..2000 ms`):
            // On fixed FFmpeg releases (`empty_edit_fixed()`), both `dts` and `pos` stay strictly increasing
            // (`fwd_inc == 1`), so only the piece-closing discarded keyframe (`KD`) marks the edit boundary and
            // triggers the drain+flush. On older releases (`5.1.9`, `8.0.1`, `9.0.2`), `mov_fix_index` emits extra
            // frames during the empty edit and `Reader` must still decode all `raw_vis` frames monotonically.
            make_three_edits(v, at(out, "edit_flush_fwd_blank.mp4"), 0, 160, 1000, 1440, 560);
            AVFormatContext *fc = NULL;
            AVPacket *pk = av_packet_alloc();
            CHECK(pk != NULL);
            EQ(avformat_open_input(&fc, out, NULL, NULL), 0);
            CHECK(avformat_find_stream_info(fc, NULL) >= 0);
            int raw_vis = 0, fwd_inc = 1;
            int64_t prev_dts = INT64_MIN, prev_pos = -1;
            while (av_read_frame(fc, pk) >= 0) {
                if (fc->streams[pk->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                    if (pk->dts <= prev_dts || pk->pos <= prev_pos) {
                        fwd_inc = 0;
                    }
                    prev_dts = pk->dts;
                    prev_pos = pk->pos;
                    if (!(pk->flags & AV_PKT_FLAG_DISCARD)) {
                        raw_vis++;
                    }
                }
                av_packet_unref(pk);
            }
            avformat_close_input(&fc);
            if (empty_edit_fixed()) {
                EQ(raw_vis, 18);
                EQ(fwd_inc, 1);
            } else {
                CHECK(raw_vis == 18 || raw_vis > 18);
            }
            h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
            CHECK(h > 0 && IN_ORDER(h) != 1);
            last_pts = -1;
            n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(info[1] > last_pts);
                    last_pts = info[1];
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, raw_vis);
            if (raw_vis == 18) {
                EQ(fwd_inc, 1);
                CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) == 1);
            } else {
                CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) >= 1);
            }
            EQ(pion_ffmpeg_reader_close(h), 0);
            unlink(out);

            // Single-piece start-trimmed and end-trimmed open-GOP MP4s must not false-trigger an edit flush.
            {
                char alone[512];
                int64_t actual = 0, rh = remuxer(at(alone, "edit_flush_single.ts"), PION_FFMPEG_COPY_VIDEO);
                EQ(add(rh, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
                EQ(run(rh), 0);
                EQ(pion_ffmpeg_remux_close(rh), 0);
                static const int single[2][2] = {{400, 1040}, {0, 480}};
                for (int si = 0; si < 2; si++) {
                    dress(alone, at(out, "edit_flush_single.mp4"), "mp4", 0, 1000000);
                    int64_t rlen = 0;
                    uint8_t *raw = slurp(out, &rlen);
                    uint8_t *moov = find_box(raw, rlen, "moov");
                    uint8_t *mvhd = find_box(moov, raw + rlen - moov, "mvhd");
                    uint8_t *trak = find_box(moov, raw + rlen - moov, "trak");
                    uint8_t *edts = find_box(trak, raw + rlen - trak, "edts");
                    uint8_t *elst = find_box(edts, raw + rlen - edts, "elst");
                    uint8_t *mdhd = find_box(trak, raw + rlen - trak, "mdhd");
                    CHECK(elst[0] == 0 && elst[7] == 2 && mvhd[0] == 0 && mdhd[0] == 0);
                    int64_t ms = read_be32(mvhd + 12), ts = read_be32(mdhd + 12), beg = read_be32(elst + 24);
                    write_be32(elst + 8, single[si][1] * ms / 1000);
                    write_be32(elst + 12, beg + single[si][0] * ts / 1000);
                    write_be32(elst + 16, 0x00010000u);
                    write_be32(moov - 8, read_be32(moov - 8) - 12);
                    write_be32(trak - 8, read_be32(trak - 8) - 12);
                    write_be32(edts - 8, read_be32(edts - 8) - 12);
                    write_be32(elst - 8, read_be32(elst - 8) - 12);
                    elst[7] = 1;
                    size_t cut = (size_t)(elst + 20 - raw);
                    FILE *sf = fopen(out, "wb");
                    CHECK(sf != NULL && fwrite(raw, 1, cut, sf) == cut &&
                          fwrite(raw + cut + 12, 1, (size_t)rlen - cut - 12, sf) == (size_t)rlen - cut - 12 &&
                          fclose(sf) == 0);
                    free(raw);
                    h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
                    CHECK(h > 0);
                    n = 0;
                    while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                            n++;
                        }
                        pion_ffmpeg_free(rgba);
                    }
                    EQ(got, 0);
                    EQ(n, single[si][1] / 40);
                    CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) == 0);
                    EQ(pion_ffmpeg_reader_close(h), 0);
                    unlink(out);
                }
                unlink(alone);
            }

            // Mid-stream empty edit (`480 ms` + `1000 ms` empty `media_time == -1` + `480 ms`):
            // Upstream `libavformat/mov.c` (`mov_fix_index`) in FFmpeg 7.1.6 / 8.1.4 / 9.0.3 / 9.1+ skips the empty gap
            // (`24` non-discarded video packets), whereas earlier releases (`5.1.9`, `6.1.1`, `8.0.1`, `9.0.2`) map the
            // mid-stream empty edit to 24 extra non-discarded packets (`48` total). Verify `empty_edit_fixed()`-gated
            // demuxer output and that `Reader` rejects in-order indexing and decodes every non-discarded frame cleanly.
            make_three_edits(v, at(out, "edit_flush_mid_blank.mp4"), 0, 480, 1000, 0, 480);
            fc = NULL;
            EQ(avformat_open_input(&fc, out, NULL, NULL), 0);
            CHECK(avformat_find_stream_info(fc, NULL) >= 0);
            raw_vis = 0;
            while (av_read_frame(fc, pk) >= 0) {
                if (fc->streams[pk->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                    !(pk->flags & AV_PKT_FLAG_DISCARD)) {
                    raw_vis++;
                }
                av_packet_unref(pk);
            }
            avformat_close_input(&fc);
            av_packet_free(&pk);
            if (empty_edit_fixed()) {
                // FFmpeg 7.1.6 / 8.1.4 / 9.0.3 / 9.1+: mid-stream empty edit emits 24 frames.
                EQ(raw_vis, 24);
            } else {
                // Earlier point releases (`5.1.9`, `6.1.1`, `8.0.1`, `9.0.2`): upstream `mov_fix_index` emits 48 (24 extra
                // frames during the 1000 ms empty edit), unless a distro backported the fix (24).
                CHECK(raw_vis == 24 || raw_vis == 48);
            }
            h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
            CHECK(h > 0 && IN_ORDER(h) != 1);
            last_pts = -1;
            n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(info[1] > last_pts);
                    last_pts = info[1];
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, raw_vis);
            EQ(pion_ffmpeg_reader_close(h), 0);
            unlink(out);
        }

        // 4. Interleaved `reader_next_sound` across a 2-piece video+audio MP4 (exercises `aside` + `video_draining`).
        if (c == 0) {
            at(out, "edit_flush_av.mp4");
            AVFormatContext *in = NULL, *dst = NULL;
            AVPacket *pkt = av_packet_alloc();
            const AVRational us = {1, 1000000};
            EQ(avformat_open_input(&in, v, NULL, NULL), 0);
            CHECK(avformat_find_stream_info(in, NULL) >= 0);
            CHECK(avformat_alloc_output_context2(&dst, NULL, "mp4", out) >= 0);
            int v_idx = -1;
            for (unsigned s = 0; s < in->nb_streams; s++) {
                AVStream *st = avformat_new_stream(dst, NULL);
                CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[s]->codecpar) >= 0);
                st->codecpar->codec_tag = 0;
                st->time_base = in->streams[s]->time_base;
                st->avg_frame_rate = in->streams[s]->avg_frame_rate;
                if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                    v_idx = (int)s;
                }
            }
            CHECK(v_idx >= 0 && avio_open(&dst->pb, out, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(dst, NULL) >= 0);
            while (av_read_frame(in, pkt) >= 0) {
                AVRational from_tb = in->streams[pkt->stream_index]->time_base;
                AVRational to_tb = dst->streams[pkt->stream_index]->time_base;
                av_packet_rescale_ts(pkt, from_tb, to_tb);
                if (pkt->stream_index == v_idx) {
                    int64_t shift = av_rescale_q(1000000, us, to_tb);
                    if (pkt->pts != AV_NOPTS_VALUE) {
                        pkt->pts += shift;
                    }
                    if (pkt->dts != AV_NOPTS_VALUE) {
                        pkt->dts += shift;
                    }
                }
                pkt->pos = -1;
                CHECK(av_interleaved_write_frame(dst, pkt) >= 0);
                av_packet_unref(pkt);
            }
            CHECK(av_write_trailer(dst) >= 0);
            avio_closep(&dst->pb);
            avformat_free_context(dst);
            avformat_close_input(&in);
            av_packet_free(&pkt);
            two_edits(out, 1200, 640, 200, 640);

            int64_t av_pts[64];
            uint8_t av_px[64][64];
            int av_n = 0;
            int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), av_cfg);
            CHECK(h > 0);
            int64_t info[16], got = 0;
            uint8_t *data = NULL;
            while ((got = pion_ffmpeg_reader_next(h, &data, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(av_n < 64);
                    av_pts[av_n] = info[1];
                    memcpy(av_px[av_n], data, got >= 64 ? 64 : (size_t)got);
                    av_n++;
                }
                pion_ffmpeg_free(data);
            }
            EQ(got, 0);
            EQ(av_n, 32);
            EQ(pion_ffmpeg_reader_close(h), 0);

            h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), av_cfg);
            CHECK(h > 0);
            int got_v = 0, sound_done = 0;
            int64_t sound_bytes = 0;
            for (;;) {
                if (!sound_done) {
                    int64_t sinfo[16];
                    uint8_t *sdata = NULL;
                    int64_t sn = pion_ffmpeg_reader_next_sound(h, 1 << 20, 1, &sdata, sinfo);
                    CHECK(sn >= 0);
                    if (sn > 0) {
                        sound_bytes += sn;
                        pion_ffmpeg_free(sdata);
                    } else if (sinfo[0] == 0) {
                        sound_done = 1;
                    }
                }
                got = pion_ffmpeg_reader_next(h, &data, info);
                CHECK(got >= 0);
                if (got == 0) {
                    break;
                }
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(got_v < av_n);
                    EQ(info[1], av_pts[got_v]);
                    CHECK(memcmp(av_px[got_v], data, got >= 64 ? 64 : (size_t)got) == 0);
                    got_v++;
                } else if (info[0] == PION_FFMPEG_KIND_AUDIO) {
                    sound_bytes += got;
                }
                pion_ffmpeg_free(data);
            }
            EQ(got_v, av_n);
            CHECK(sound_bytes > 0);
            EQ(pion_ffmpeg_reader_close(h), 0);
            unlink(out);
        }
        unlink(v);
    }

#if !WITH_TSAN
    // 5. Real open-GOP HEVC (`libx265`, when available in full builds):
    //    (a) backward edit jump from GOP 3 back to GOP 1 CRA;
    //    (b) forward edit jump with a 1 s empty edit (`0..160 ms` + `1000 ms` empty + `1440..2000 ms`) where `dts` and
    //        `pos` stay strictly increasing and only the piece-closing `KD` triggers drain+flush, verified pixel-exact
    //        against the unedited source with 1 and 4 decoder threads.
    if (avcodec_find_encoder_by_name("libx265") != NULL) {
        at(v, "edit_flush_hevc.ts");
        make(v,
             NAMES("mpegts\0\0libx265\0\0preset=ultrafast\nx265-params=keyint=12:min-keyint=12:scenecut=0:bframes=2:b-adapt=0:open-gop=1:pools=none:frame-threads=1:log-level=error\n\0mp2\0"),
             3000000);
        // Decode whole-frame reference checksums of the unedited open-GOP HEVC clip once.
        uint64_t ref_h_sum[64];
        int ref_h_n = 0;
        {
            int64_t rh = pion_ffmpeg_reader_open(v, (int64_t)strlen(v), v_cfg);
            CHECK(rh > 0);
            int64_t info[16], got = 0;
            uint8_t *rgba = NULL;
            while ((got = pion_ffmpeg_reader_next(rh, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(ref_h_n < 64);
                    ref_h_sum[ref_h_n++] = sum_of(rgba, (int)got);
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(ref_h_n, FRAMES);
            EQ(pion_ffmpeg_reader_close(rh), 0);
        }

        // (a) Backward jump
        make_edits(v, at(out, "edit_flush_hevc.mp4"), 1600, 400, 480, 640);
        for (int pass = 0; pass < 2; pass++) {
            int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
            CHECK(h > 0);
            if (pass == 1) {
                EQ(pion_ffmpeg_reader_seek(h, 0), 0);
            }
            int64_t info[16], got = 0, last_pts = INT64_MIN;
            uint8_t *rgba = NULL;
            int n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(info[1] >= last_pts);
                    last_pts = info[1];
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, 26); // Piece 1 (10 frames) + Piece 2 (16 frames); without drain+flush, HEVC corrupts/reorders at the jump
            EQ(pion_ffmpeg_reader_close(h), 0);
        }
        unlink(out);

        // (b) Forward jump + 1 s empty edit (strictly increasing `dts` and `pos` on `empty_edit_fixed()`;
        //     piece-closing `KD` triggers drain+flush).
        make_three_edits(v, at(out, "edit_flush_hevc_fwd.mp4"), 0, 160, 1000, 1440, 560);
        AVFormatContext *fc = NULL;
        AVPacket *pk = av_packet_alloc();
        CHECK(pk != NULL);
        EQ(avformat_open_input(&fc, out, NULL, NULL), 0);
        CHECK(avformat_find_stream_info(fc, NULL) >= 0);
        int raw_vis = 0, fwd_inc = 1;
        int64_t prev_dts = INT64_MIN, prev_pos = -1;
        while (av_read_frame(fc, pk) >= 0) {
            if (fc->streams[pk->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                if (pk->dts <= prev_dts || pk->pos <= prev_pos) {
                    fwd_inc = 0;
                }
                prev_dts = pk->dts;
                prev_pos = pk->pos;
                if (!(pk->flags & AV_PKT_FLAG_DISCARD)) {
                    raw_vis++;
                }
            }
            av_packet_unref(pk);
        }
        avformat_close_input(&fc);
        av_packet_free(&pk);
        if (empty_edit_fixed()) {
            EQ(raw_vis, 18);
            EQ(fwd_inc, 1);
        } else {
            CHECK(raw_vis == 18 || raw_vis > 18);
        }
        static const int threads[2] = {1, 4};
        for (int ti = 0; ti < 2; ti++) {
            int64_t hcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, threads[ti]};
            int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), hcfg);
            CHECK(h > 0 && IN_ORDER(h) != 1);
            int64_t info[16], got = 0, last_pts = INT64_MIN, p2_pts = AV_NOPTS_VALUE;
            uint8_t *rgba = NULL;
            int n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(info[1] > last_pts);
                    last_pts = info[1];
                    if (raw_vis == 18) {
                        int exp = n < 4 ? n : 36 + n - 4;
                        CHECK(exp < ref_h_n);
                        EQ(sum_of(rgba, (int)got), ref_h_sum[exp]);
                        if (n == 4) {
                            p2_pts = info[1];
                        }
                    }
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, raw_vis);
            if (raw_vis == 18) {
                EQ(fwd_inc, 1);
                CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) == 1);
                CHECK(p2_pts != AV_NOPTS_VALUE);
                EQ(pion_ffmpeg_reader_seek(h, p2_pts), 0);
                got = pion_ffmpeg_reader_next(h, &rgba, info);
                CHECK(got > 0 && info[0] == PION_FFMPEG_KIND_VIDEO);
                EQ(info[1], p2_pts);
                EQ(sum_of(rgba, (int)got), ref_h_sum[36]);
                pion_ffmpeg_free(rgba);
            }
            EQ(pion_ffmpeg_reader_close(h), 0);
        }
        unlink(out);
        unlink(v);
    }
#endif
}

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} mp4_buf_t;

static void mp4_buf_append(mp4_buf_t *b, const void *src, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = b->cap == 0 ? 4096 : b->cap;
        while (cap < b->len + n) {
            cap *= 2;
        }
        uint8_t *p = realloc(b->data, cap);
        CHECK(p != NULL);
        b->data = p;
        b->cap = cap;
    }
    if (n > 0) {
        memcpy(b->data + b->len, src, n);
        b->len += n;
    }
}

static int mp4_find_child(const uint8_t *raw, size_t start, size_t end, const char type[4], size_t *box_pos,
                          size_t *body_pos, size_t *box_end) {
    size_t p = start;
    while (p + 8 <= end) {
        int64_t sz = read_be32(raw + p);
        CHECK(sz >= 8 && p + (size_t)sz <= end);
        if (memcmp(raw + p + 4, type, 4) == 0) {
            if (box_pos != NULL) {
                *box_pos = p;
            }
            if (body_pos != NULL) {
                *body_pos = p + 8;
            }
            if (box_end != NULL) {
                *box_end = p + (size_t)sz;
            }
            return 1;
        }
        p += (size_t)sz;
    }
    return 0;
}

static void mp4_rebuild_container(const uint8_t *raw, size_t start, size_t end, const uint8_t *stco_body, size_t stco_len,
                                  const uint8_t *stsc_body, size_t stsc_len, mp4_buf_t *out) {
    size_t p = start;
    while (p + 8 <= end) {
        int64_t sz = read_be32(raw + p);
        CHECK(sz >= 8 && p + (size_t)sz <= end);
        const uint8_t *tag = raw + p + 4;
        if (memcmp(tag, "stco", 4) == 0) {
            uint8_t hdr[8];
            write_be32(hdr, (int64_t)(8 + stco_len));
            memcpy(hdr + 4, "stco", 4);
            mp4_buf_append(out, hdr, 8);
            mp4_buf_append(out, stco_body, stco_len);
        } else if (memcmp(tag, "stsc", 4) == 0) {
            uint8_t hdr[8];
            write_be32(hdr, (int64_t)(8 + stsc_len));
            memcpy(hdr + 4, "stsc", 4);
            mp4_buf_append(out, hdr, 8);
            mp4_buf_append(out, stsc_body, stsc_len);
        } else if (memcmp(tag, "trak", 4) == 0 || memcmp(tag, "mdia", 4) == 0 || memcmp(tag, "minf", 4) == 0 ||
                   memcmp(tag, "stbl", 4) == 0) {
            size_t base = out->len;
            uint8_t hdr[8] = {0};
            memcpy(hdr + 4, tag, 4);
            mp4_buf_append(out, hdr, 8);
            mp4_rebuild_container(raw, p + 8, p + (size_t)sz, stco_body, stco_len, stsc_body, stsc_len, out);
            write_be32(out->data + base, (int64_t)(out->len - base));
        } else {
            mp4_buf_append(out, raw + p, (size_t)sz);
        }
        p += (size_t)sz;
    }
}

// Rewrites a single-video-track MP4 (with `moov` after `mdat`) so GOP `move_gop` lies at the end of `mdat`,
// leaving `elst` untouched while causing chunk offsets (`stco`) to step backward in file position at the next GOP.
static void reorder_mp4_gops(const char *path, int move_gop) {
    int64_t rlen = 0;
    uint8_t *raw = slurp(path, &rlen);
    size_t len = (size_t)rlen;
    size_t ma = 0, mh = 0, me = 0;
    CHECK(mp4_find_child(raw, 0, len, "moov", &ma, &mh, &me));
    size_t th = 0, te = 0, mdh = 0, mde = 0, mih = 0, mie = 0, sth = 0, ste = 0;
    CHECK(mp4_find_child(raw, mh, me, "trak", NULL, &th, &te));
    CHECK(mp4_find_child(raw, th, te, "mdia", NULL, &mdh, &mde));
    CHECK(mp4_find_child(raw, mdh, mde, "minf", NULL, &mih, &mie));
    CHECK(mp4_find_child(raw, mih, mie, "stbl", NULL, &sth, &ste));

    size_t szh = 0, sze = 0, ssh = 0, sse = 0, coh = 0, coe = 0, sch = 0, sce = 0;
    CHECK(mp4_find_child(raw, sth, ste, "stsz", NULL, &szh, &sze));
    CHECK(mp4_find_child(raw, sth, ste, "stss", NULL, &ssh, &sse));
    CHECK(mp4_find_child(raw, sth, ste, "stco", NULL, &coh, &coe));
    CHECK(mp4_find_child(raw, sth, ste, "stsc", NULL, &sch, &sce));

    int64_t same = read_be32(raw + szh + 4);
    int n = (int)read_be32(raw + szh + 8);
    CHECK(n > 0 && n < 4096);
    int64_t *sizes = calloc((size_t)n, sizeof(*sizes));
    int64_t *at_off = calloc((size_t)n, sizeof(*at_off));
    CHECK(sizes != NULL && at_off != NULL);
    for (int i = 0; i < n; i++) {
        sizes[i] = same != 0 ? same : read_be32(raw + szh + 12 + (size_t)i * 4);
    }

    int ng = (int)read_be32(raw + ssh + 4);
    CHECK(ng >= 3 && move_gop > 0 && move_gop < ng - 1);
    int *keys = calloc((size_t)ng + 1, sizeof(*keys));
    CHECK(keys != NULL);
    for (int i = 0; i < ng; i++) {
        keys[i] = (int)read_be32(raw + ssh + 8 + (size_t)i * 4) - 1;
    }
    keys[ng] = n;
    CHECK(keys[0] == 0);

    int nc = (int)read_be32(raw + coh + 4);
    int nr = (int)read_be32(raw + sch + 4);
    CHECK(nc > 0 && nr > 0);
    int s = 0;
    for (int c = 1; c <= nc; c++) {
        int64_t off = read_be32(raw + coh + 8 + (size_t)(c - 1) * 4);
        int per = 0;
        for (int r = 0; r < nr; r++) {
            int fc = (int)read_be32(raw + sch + 8 + (size_t)r * 12);
            if (fc <= c) {
                per = (int)read_be32(raw + sch + 8 + (size_t)r * 12 + 4);
            }
        }
        for (int j = 0; j < per && s < n; j++) {
            at_off[s] = off;
            off += sizes[s];
            s++;
        }
    }
    EQ(s, n);

    mp4_buf_t mdat = {0};
    uint8_t mdat_hdr[8] = {0};
    memcpy(mdat_hdr + 4, "mdat", 4);
    mp4_buf_append(&mdat, mdat_hdr, 8);
    int64_t *where = calloc((size_t)ng, sizeof(*where));
    CHECK(where != NULL);
    for (int step = 0; step < ng; step++) {
        int g = step < ng - 1 ? (step < move_gop ? step : step + 1) : move_gop;
        where[g] = (int64_t)ma + (int64_t)mdat.len;
        for (int k = keys[g]; k < keys[g + 1]; k++) {
            CHECK(at_off[k] >= 0 && at_off[k] + sizes[k] <= rlen);
            mp4_buf_append(&mdat, raw + at_off[k], (size_t)sizes[k]);
        }
    }
    write_be32(mdat.data, (int64_t)mdat.len);

    size_t stco_len = 8 + (size_t)ng * 4;
    size_t stsc_len = 8 + (size_t)ng * 12;
    uint8_t *stco_body = calloc(1, stco_len);
    uint8_t *stsc_body = calloc(1, stsc_len);
    CHECK(stco_body != NULL && stsc_body != NULL);
    write_be32(stco_body + 4, ng);
    write_be32(stsc_body + 4, ng);
    for (int g = 0; g < ng; g++) {
        write_be32(stco_body + 8 + (size_t)g * 4, where[g]);
        write_be32(stsc_body + 8 + (size_t)g * 12, g + 1);
        write_be32(stsc_body + 8 + (size_t)g * 12 + 4, keys[g + 1] - keys[g]);
        write_be32(stsc_body + 8 + (size_t)g * 12 + 8, 1);
    }

    mp4_buf_t moov = {0};
    uint8_t moov_hdr[8] = {0};
    memcpy(moov_hdr + 4, "moov", 4);
    mp4_buf_append(&moov, moov_hdr, 8);
    mp4_rebuild_container(raw, mh, me, stco_body, stco_len, stsc_body, stsc_len, &moov);
    write_be32(moov.data, (int64_t)moov.len);

    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(raw, 1, ma, f) == ma && fwrite(mdat.data, 1, mdat.len, f) == mdat.len &&
          fwrite(moov.data, 1, moov.len, f) == moov.len && fclose(f) == 0);
    free(moov.data);
    free(stsc_body);
    free(stco_body);
    free(where);
    free(mdat.data);
    free(keys);
    free(at_off);
    free(sizes);
    free(raw);
}

// Inserts `n_free` 8-byte `free` boxes inside `moov/trak` right before `edts` (`in_edts == 0`) or inside
// `moov/trak/edts` right before `elst` (`in_edts == 1`), updating enclosing container sizes. Expects `moov` at EOF so
// `mdat` chunk offsets (`stco`) stay valid unchanged.
static void pad_mp4_free_boxes(const char *src, const char *dst, int in_edts, int n_free) {
    int64_t rlen = 0;
    uint8_t *raw = slurp(src, &rlen);
    size_t len = (size_t)rlen;
    size_t ma = 0, mh = 0, me = 0, ta = 0, th = 0, te = 0, ka = 0, kh = 0, ke = 0;
    size_t ea = 0, eh = 0, ee = 0, la = 0, lh = 0, le = 0;
    CHECK(mp4_find_child(raw, 0, len, "moov", &ma, &mh, &me) && me == len);
    CHECK(mp4_find_child(raw, mh, me, "trak", &ta, &th, &te));
    CHECK(mp4_find_child(raw, th, te, "tkhd", &ka, &kh, &ke));
    CHECK(mp4_find_child(raw, th, te, "edts", &ea, &eh, &ee) && ke <= ea);
    CHECK(mp4_find_child(raw, eh, ee, "elst", &la, &lh, &le));

    size_t insert_at = in_edts ? la : ea;
    size_t pad = (size_t)n_free * 8;
    uint8_t *out = malloc(len + pad);
    CHECK(out != NULL);
    memcpy(out, raw, insert_at);
    for (int i = 0; i < n_free; i++) {
        uint8_t *b = out + insert_at + (size_t)i * 8;
        write_be32(b, 8);
        memcpy(b + 4, "free", 4);
    }
    memcpy(out + insert_at + pad, raw + insert_at, len - insert_at);
    write_be32(out + ma, (int64_t)(me - ma + pad));
    write_be32(out + ta, (int64_t)(te - ta + pad));
    if (in_edts) {
        write_be32(out + ea, (int64_t)(ee - ea + pad));
    }
    FILE *f = fopen(dst, "wb");
    CHECK(f != NULL && fwrite(out, 1, len + pad, f) == len + pad && fclose(f) == 0);
    free(out);
    free(raw);
}

// Regression tests for:
// 1) Single-piece MP4s (no `elst`, 1-entry priming `elst`, or `(empty, media)` 2-entry `elst`) whose `mdat` chunks
//    step backward in file position must not trigger edit-list decoder flushes or drop open-GOP frames (both file and
//    in-memory readers, built-in `mpeg2video` and optional `libx265`).
// 2) Single-threaded HEVC (`threads = 1`) must not return a stale pre-seek picture after `Reader::seek` or
//    `Reader::seek_keyframe_after`.
static void test_seek_flush_and_elst(void) {
    char v[512], alone[512], out[512];
    static const int64_t v_cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};

    // 1. Built-in `mpeg2video`: (a) 1-entry priming elst (bf=2), (b) no elst (bf=0), (c) (empty, media) elst (bf=2).
    for (int kind = 0; kind < 3; kind++) {
        at(v, "elst_order_src.ts");
        if (kind == 1) {
            make(v, NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=0\nqmax=4\nsc_threshold=1000000000\0mp2\0"), 3000000);
        } else {
            make(v, NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\nqmax=4\nsc_threshold=1000000000\0mp2\0"), 3000000);
        }
        int64_t actual = 0, rh = remuxer(at(alone, "elst_order_alone.ts"), PION_FFMPEG_COPY_VIDEO);
        EQ(add(rh, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(rh), 0);
        EQ(pion_ffmpeg_remux_close(rh), 0);
        dress(alone, at(out, "elst_order.mp4"), "mp4", 0, kind == 2 ? 1000000 : 0);

        uint64_t ref_sum[64];
        int ref_n = 0;
        {
            int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
            CHECK(h > 0);
            int64_t info[16], got = 0;
            uint8_t *rgba = NULL;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(ref_n < 64);
                    ref_sum[ref_n++] = sum_of(rgba, (int)got);
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(ref_n, FRAMES);
            EQ(pion_ffmpeg_reader_close(h), 0);
        }

        reorder_mp4_gops(out, 1);

        // Confirm the reordered MP4 genuinely steps backward in file position at a video keyframe.
        {
            AVFormatContext *fc = NULL;
            AVPacket *pk = av_packet_alloc();
            CHECK(pk != NULL);
            EQ(avformat_open_input(&fc, out, NULL, NULL), 0);
            CHECK(avformat_find_stream_info(fc, NULL) >= 0);
            int64_t prev_pos = -1;
            int saw_key_pos_back = 0;
            while (av_read_frame(fc, pk) >= 0) {
                if (fc->streams[pk->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                    if ((pk->flags & AV_PKT_FLAG_KEY) != 0 && prev_pos >= 0 && pk->pos >= 0 && pk->pos < prev_pos) {
                        saw_key_pos_back = 1;
                    }
                    if (pk->pos >= 0) {
                        prev_pos = pk->pos;
                    }
                }
                av_packet_unref(pk);
            }
            avformat_close_input(&fc);
            av_packet_free(&pk);
            EQ(saw_key_pos_back, 1);
        }

        int64_t flen = 0;
        uint8_t *fbytes = slurp(out, &flen);
        for (int via_mem = 0; via_mem < 2; via_mem++) {
            int64_t h = via_mem ? pion_ffmpeg_reader_open_bytes(fbytes, flen, v_cfg)
                                : pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
            CHECK(h > 0);
            int64_t info[16], got = 0;
            uint8_t *rgba = NULL;
            int n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(n < ref_n);
                    EQ(sum_of(rgba, (int)got), ref_sum[n]);
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, ref_n);
            CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) == 0);
            // Seeking must keep the file-level single-edit classification (`video_multi_edit`).
            EQ(pion_ffmpeg_reader_seek(h, 0), 0);
            n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(n < ref_n);
                    EQ(sum_of(rgba, (int)got), ref_sum[n]);
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, ref_n);
            CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) == 0);
            EQ(pion_ffmpeg_reader_close(h), 0);
        }
        free(fbytes);
        unlink(out);
        unlink(alone);
        unlink(v);
    }

    // 1b. Incomplete `trak` / `edts` scan fallback (`mov_has_multi_edit` must fail open to `-1`, never `0`):
    //     inserting 255 `free` boxes before `edts` (exceeding `trak`'s 256-box scan limit after `tkhd`) or 64 `free`
    //     boxes before `elst` (exceeding `edts`'s 64-box scan limit) in a 2-piece MP4 must keep edit-list flushing
    //     enabled on both local-file and in-memory readers.
    {
        char padded[512];
        at(v, "elst_pad_src.ts");
        make(v, NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=0\nqmax=4\nsc_threshold=1000000000\0mp2\0"), 3000000);
        make_edits(v, at(out, "elst_pad_base.mp4"), 1440, 560, 0, 480);
        static const struct {
            int in_edts, n_free;
        } cases[2] = {{0, 255}, {1, 64}};
        for (int ci = 0; ci < 2; ci++) {
            pad_mp4_free_boxes(out, at(padded, "elst_pad_case.mp4"), cases[ci].in_edts, cases[ci].n_free);
            int64_t flen = 0;
            uint8_t *fbytes = slurp(padded, &flen);
            for (int via_mem = 0; via_mem < 2; via_mem++) {
                int64_t h = via_mem ? pion_ffmpeg_reader_open_bytes(fbytes, flen, v_cfg)
                                    : pion_ffmpeg_reader_open(padded, (int64_t)strlen(padded), v_cfg);
                CHECK(h > 0);
                int64_t info[16], got = 0;
                uint8_t *rgba = NULL;
                int n = 0;
                while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                    if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                        n++;
                    }
                    pion_ffmpeg_free(rgba);
                }
                EQ(got, 0);
                CHECK(n >= 24);
                CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) >= 1);
                EQ(pion_ffmpeg_reader_close(h), 0);
            }
            free(fbytes);
            unlink(padded);
        }
        unlink(out);
        unlink(v);
    }

#if !WITH_TSAN
    if (avcodec_find_encoder_by_name("libx265") != NULL) {
        // 2. Real open-GOP HEVC with reordered `stco` chunks (single-entry B-frame priming `elst`):
        //    must keep all RASL frames with zero edit flushes on both file and memory readers.
        at(v, "elst_order_hevc.ts");
        make(v,
             NAMES("mpegts\0\0libx265\0\0preset=ultrafast\nx265-params=keyint=12:min-keyint=12:scenecut=0:bframes=2:b-adapt=0:open-gop=1:pools=none:frame-threads=1:log-level=error\n\0mp2\0"),
             3000000);
        int64_t actual = 0, rh = remuxer(at(alone, "elst_order_hevc_alone.ts"), PION_FFMPEG_COPY_VIDEO);
        EQ(add(rh, v, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(run(rh), 0);
        EQ(pion_ffmpeg_remux_close(rh), 0);
        dress(alone, at(out, "elst_order_hevc.mp4"), "mp4", 0, 0);

        uint64_t ref_sum[64];
        int ref_n = 0;
        {
            int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
            CHECK(h > 0);
            int64_t info[16], got = 0;
            uint8_t *rgba = NULL;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(ref_n < 64);
                    ref_sum[ref_n++] = sum_of(rgba, (int)got);
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(ref_n, FRAMES);
            EQ(pion_ffmpeg_reader_close(h), 0);
        }

        reorder_mp4_gops(out, 1);
        int64_t flen = 0;
        uint8_t *fbytes = slurp(out, &flen);
        static const int modes[3][2] = {{0, 1}, {0, 0}, {1, 1}}; // {via_mem, threads}
        for (int mi = 0; mi < 3; mi++) {
            int64_t hcfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, modes[mi][1]};
            int64_t h = modes[mi][0] ? pion_ffmpeg_reader_open_bytes(fbytes, flen, hcfg)
                                     : pion_ffmpeg_reader_open(out, (int64_t)strlen(out), hcfg);
            CHECK(h > 0);
            int64_t info[16], got = 0;
            uint8_t *rgba = NULL;
            int n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(n < ref_n);
                    EQ(sum_of(rgba, (int)got), ref_sum[n]);
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, ref_n);
            CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) == 0);
            // Seeking must keep `video_multi_edit == 0` so open-GOP RASL frames survive after a seek too.
            EQ(pion_ffmpeg_reader_seek(h, 0), 0);
            n = 0;
            while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                    CHECK(n < ref_n);
                    EQ(sum_of(rgba, (int)got), ref_sum[n]);
                    n++;
                }
                pion_ffmpeg_free(rgba);
            }
            EQ(got, 0);
            EQ(n, ref_n);
            CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) == 0);
            EQ(pion_ffmpeg_reader_close(h), 0);
        }
        free(fbytes);
        unlink(out);

        // 2b. Open-GOP HEVC 2-piece edit with >256 `trak` boxes or >64 `edts` boxes before `elst`:
        //     `mov_has_multi_edit` must fail open to `-1` so edit-list flushing keeps every frame intact
        //     on both local-file and in-memory readers.
        {
            char padded[512];
            dress(alone, at(out, "elst_pad_hevc.mp4"), "mp4", 0, 1000000);
            two_edits(out, 1440, 560, 480, 520);
            uint64_t pad_sum[64];
            int pad_n = 0;
            {
                int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
                CHECK(h > 0);
                int64_t info[16], got = 0;
                uint8_t *rgba = NULL;
                while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                    if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                        CHECK(pad_n < 64);
                        pad_sum[pad_n++] = sum_of(rgba, (int)got);
                    }
                    pion_ffmpeg_free(rgba);
                }
                EQ(got, 0);
                CHECK(pad_n >= 24);
                CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) >= 1);
                EQ(pion_ffmpeg_reader_close(h), 0);
            }
            static const struct {
                int in_edts, n_free;
            } cases[2] = {{0, 255}, {1, 64}};
            for (int ci = 0; ci < 2; ci++) {
                pad_mp4_free_boxes(out, at(padded, "elst_pad_hevc_case.mp4"), cases[ci].in_edts, cases[ci].n_free);
                int64_t plen = 0;
                uint8_t *pbytes = slurp(padded, &plen);
                for (int via_mem = 0; via_mem < 2; via_mem++) {
                    int64_t h = via_mem ? pion_ffmpeg_reader_open_bytes(pbytes, plen, v_cfg)
                                        : pion_ffmpeg_reader_open(padded, (int64_t)strlen(padded), v_cfg);
                    CHECK(h > 0);
                    int64_t info[16], got = 0;
                    uint8_t *rgba = NULL;
                    int n = 0;
                    while ((got = pion_ffmpeg_reader_next(h, &rgba, info)) > 0) {
                        if (info[0] == PION_FFMPEG_KIND_VIDEO) {
                            CHECK(n < pad_n);
                            EQ(sum_of(rgba, (int)got), pad_sum[n]);
                            n++;
                        }
                        pion_ffmpeg_free(rgba);
                    }
                    EQ(got, 0);
                    EQ(n, pad_n);
                    CHECK(EDIT_FLUSHES(h) == -1 || EDIT_FLUSHES(h) >= 1);
                    EQ(pion_ffmpeg_reader_close(h), 0);
                }
                free(pbytes);
                unlink(padded);
            }
            unlink(out);
        }

        unlink(alone);
        unlink(v);

        // 3. Single-threaded closed-GOP HEVC (`threads = 1`): neither `Reader::seek` nor
        //    `Reader::seek_keyframe_after` may emit a stale picture from before the seek.
        at(out, "hevc_stale_seek.mp4");
        make_frames(out,
                    NAMES("\0\0libx265\0\0preset=ultrafast\nx265-params=keyint=15:min-keyint=15:scenecut=0:bframes=2:b-adapt=0:open-gop=0:pools=none:frame-threads=1:log-level=error\n\0" AAC),
                    3000000, 40);
        int64_t h = pion_ffmpeg_reader_open(out, (int64_t)strlen(out), v_cfg);
        CHECK(h > 0);
        int64_t info[16], got = 0, want_pts = AV_NOPTS_VALUE;
        uint64_t want_sum = 0;
        uint8_t *rgba = NULL;
        EQ(pion_ffmpeg_reader_seek(h, 0), 0);
        got = pion_ffmpeg_reader_next(h, &rgba, info);
        CHECK(got > 0 && info[0] == PION_FFMPEG_KIND_VIDEO);
        want_pts = info[1];
        want_sum = sum_of(rgba, (int)got);
        pion_ffmpeg_free(rgba);

        for (int use_kf = 0; use_kf < 2; use_kf++) {
            for (int k = 1; k <= 32; k++) {
                EQ(pion_ffmpeg_reader_seek(h, 0), 0);
                for (int i = 0; i < k; i++) {
                    got = pion_ffmpeg_reader_next(h, &rgba, info);
                    CHECK(got > 0 && info[0] == PION_FFMPEG_KIND_VIDEO);
                    pion_ffmpeg_free(rgba);
                }
                if (use_kf) {
                    EQ(pion_ffmpeg_reader_seek_keyframe(h, 0), 1);
                } else {
                    EQ(pion_ffmpeg_reader_seek(h, 0), 0);
                }
                got = pion_ffmpeg_reader_next(h, &rgba, info);
                CHECK(got > 0 && info[0] == PION_FFMPEG_KIND_VIDEO);
                EQ(info[1], want_pts);
                EQ(sum_of(rgba, (int)got), want_sum);
                pion_ffmpeg_free(rgba);
            }
        }
        EQ(pion_ffmpeg_reader_close(h), 0);
        unlink(out);
    }
#endif
}

// A search ends as soon as the input does not come any more, and nobody goes back to where the reader was: each jump would only ask for
// more of it.
static void test_next_lost(void) {
    static const int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    static const struct {
        const char *name, *how;
        int64_t first, then; // asked for in the half that comes (-1: nothing is), and in the one that does not
    } films[] = {
        {"next_lost.mp4", "movflags=faststart", 1000000, 5000000}, // with an index in order
        {"next_lost_twice.mp4", "movflags=faststart", 1000000, 7000000}, // and with one that goes back
        {"next_lost.mkv", NULL, -1, 5000000}, // its index is the last thing in the file, and the first that a search needs
        {"next_lost.flv", NULL, -1, 5000000}, // without one FFmpeg reads on, then jumps back to its only keyframe, too far for its buffer
    };
    char path[512];
    int64_t times[180], info[16];
    uint8_t *out = NULL;
    for (int i = 0; i < 180; i++) {
        times[i] = (30 + i) * 3000; // from a second on, for which an MP4 has an edit of its own
    }
    for (int f = 0; f < 4; f++) {
        at(path, films[f].name);
        if (f < 3) {
            timed_video(path, NULL, films[f].how, 90000, times, times, 180, 10, 0);
        } else if (avcodec_find_encoder_by_name("flv") != NULL) {
            make_frames(path, NAMES("flv\0\0flv\0\0g=200\nsc_threshold=1000000000\0" AAC), 4000000, 180);
        } else {
            printf("skipped: next keyframe lost, flv, not in this build\n");
            break;
        }
        if (f == 1) {
            two_edits(path, 0, 4000, 2000, 4000);
        }
        int64_t len = 0;
        uint8_t *data = slurp(path, &len);
        int64_t from = f < 2 ? find_box(data, len, "mdat") - data : 0; // of the pictures
        server_t v;
        pthread_t t;
        server(data, len, 977, 60000, NULL, &v);
        v.stop = from + (len - from) / 2;
        v.then = 1;
        CHECK(pthread_create(&t, NULL, serve, &v) == 0);
        int64_t r = pion_ffmpeg_reader_open_feed(v.feed, cfg);
        CHECK(r > 0);
        CHECK(films[f].first < 0 || pion_ffmpeg_reader_seek_keyframe(r, films[f].first) == 1);
        int seeks = SEEKS();
        EQ(pion_ffmpeg_reader_seek_keyframe(r, films[f].then), PION_FFMPEG_E_FEED_FAILED);
        CHECK(SEEKS() - seeks <= 1);
        EQ(pion_ffmpeg_reader_next(r, &out, info), PION_FFMPEG_E_FEED_FAILED);
        EQ(pion_ffmpeg_reader_close(r), 0);
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_feed_close(v.feed), 0);
        free(data);
        unlink(path);
    }
}

static const char *g_films_dir;

static const char *const SHARED_FILMS[] = {"a.mkv", "b.mp4", "c.ts", "v.mp4", "m.ts", "m.mkv", "m.mp4"};

static void link_or_copy_film(const char *src, const char *dst) {
#if !defined(_WIN32)
    if (link(src, dst) == 0) {
        return;
    }
#endif
    int64_t len = 0;
    uint8_t *data = slurp(src, &len);
    rewrite(dst, data, (size_t)len);
    free(data);
}

// The films that more than one test reads.
static void make_films(void) {
    char from[512], to[512];
    if (g_films_dir != NULL) {
        for (size_t i = 0; i < sizeof(SHARED_FILMS) / sizeof(SHARED_FILMS[0]); i++) {
            snprintf(from, sizeof(from), "%s/%s", g_films_dir, SHARED_FILMS[i]);
            link_or_copy_film(from, at(to, SHARED_FILMS[i]));
        }
        return;
    }
    int64_t actual = 0;
    make(at(to, "a.mkv"), NAMES("matroska\0\0ffv1\0bgr0\0\0pcm_s16le\0"), 0);
    make(at(to, "b.mp4"), NAMES("\0\0mpeg4\0\0g=12\nqmax=4\0" AAC_FULL), 4000000);
    make(at(to, "c.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=20\nbf=2\nqmax=4\0mp2\0"), 4000000);
    make(at(to, "v.mp4"), NAMES("\0\0mpeg4\0\0g=12\nbf=2\nsc_threshold=1000000000\n\0" AAC_FULL), 1000000);
    // mpeg2video with B-frames makes open GOPs: pictures after a keyframe are shown before it.
    make(at(from, "m.ts"), NAMES("mpegts\0\0mpeg2video\0\0g=12\nbf=2\nqmax=4\n\0mp2\0"), 4000000);
    EQ(copy(from, at(to, "m.mkv"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(copy(from, at(to, "m.mp4"), 0, PION_FFMPEG_UNKNOWN, &actual), 0);
}

// In this order. `made` in `main` is what they leave behind.
static const test_t TESTS[] = {
    {make_films, "films", MAKES_FILES},
    {test_lossless, "lossless", ONE_THREAD},
    {test_video_skip_before, "video skip before", ONE_THREAD},
    {test_video_decode_catchup, "video decode catchup", ONE_THREAD},
#if !WITH_TSAN
    {test_next_keyframe, "next keyframe", ONE_THREAD | HEAVY},
    {test_next_first, "next keyframe first", ONE_THREAD},
    {test_rewind_edits, "rewind edits", ONE_THREAD},
    {test_avi_jumps, "AVI jumps", ONE_THREAD},
    {test_avi_pieces, "AVI pieces", ONE_THREAD},
    {test_avi_read_on, "AVI read on", ONE_THREAD},
    {test_avi_undated, "AVI undated", ONE_THREAD},
    {test_avi_dated, "AVI dated", ONE_THREAD},
    {test_avi_dated_jumps, "AVI dated jumps", ONE_THREAD},
    {test_avi_dated_copies, "AVI dated copies", 0},
    {test_avi_dated_fields, "AVI dated fields", HEAVY},
    {test_avi_dated_sound, "AVI dated sound", ONE_THREAD},
    {test_avi_dated_in_order, "AVI dated in order", 0},
    {test_avi_dated_not, "AVI dated not", 0},
    {test_avi_dated_beside, "AVI dated beside", ONE_THREAD},
#if defined(PION_FFMPEG_TESTING)
    {test_avi_dated_feed, "AVI dated feed", MAY_WAIT},
#endif
    {test_avi_dated_parts, "AVI dated parts", 0},
    {test_avi_dated_long, "AVI dated long", ONE_THREAD},
    {test_avi_subtitles, "AVI subtitles", ONE_THREAD},
    {test_avi_text, "AVI with text", ONE_THREAD},
    {test_avi_text_left, "AVI with text left alone", 0},
    {test_avi_colours, "AVI colours", ONE_THREAD},
    {test_seek_nearest, "seek nearest", ONE_THREAD},
#endif
    {test_edit_list_flush, "edit list flush", 0},
    {test_seek_flush_and_elst, "seek flush and elst", 0},
    {test_next_lost, "next keyframe lost", MAY_WAIT},
    {test_frame_rate, "frame rate", ONE_THREAD},
    {test_upright, "upright", ONE_THREAD},
    {test_rgba_exact, "rgba exact", ONE_THREAD},
    {test_rgba_turned, "rgba turned", ONE_THREAD},
    {test_rgba_as_good, "rgba as good", ONE_THREAD},
#if !WITH_TSAN
    {test_rgba_grey, "rgba grey", ONE_THREAD},
    {test_rgba_left, "rgba left", ONE_THREAD},
    {test_rgba_pages, "rgba pages", ONE_THREAD},
    {test_rgba_pairs, "rgba pairs", ONE_THREAD},
    {test_rgba_xyz, "rgba xyz", ONE_THREAD},
    {test_rgba_grey_film, "rgba grey film", ONE_THREAD},
#endif
    {test_rgba_tone, "rgba tone", ONE_THREAD},
#if !WITH_TSAN
    {test_rgba_late, "rgba late", ONE_THREAD},
    {test_rgba_late_scaled, "rgba late scaled", ONE_THREAD},
    {test_rgba_late_change, "rgba late change", ONE_THREAD},
    {test_rgba_late_hdr, "rgba late hdr", ONE_THREAD},
    {test_rgba_late_turned, "rgba late turned", ONE_THREAD},
#endif
    {test_crew, "crew", MAY_WAIT},
    {test_crew_alone, "crew alone", MAY_WAIT},
    {test_crew_parts, "crew parts", MAY_WAIT},
    {test_crew_ends, "crew ends", MAY_WAIT},
    {test_crew_races, "crew races", MAY_WAIT},
    {test_rgba_threads, "rgba threads", MAY_WAIT},
    {test_rgba_who, "rgba who", ONE_THREAD},
    {test_rgba_large, "rgba large", MAY_WAIT},
    {test_rgba_races, "rgba races", MAY_WAIT},
#if !WITH_TSAN
    {test_yuv_ends, "yuv ends", ONE_THREAD},
    {test_yuv_same, "yuv same", ONE_THREAD},
    {test_yuv_twice, "yuv twice", ONE_THREAD},
    {test_yuv_late, "yuv late", ONE_THREAD},
    {test_yuv_changes, "yuv changes", ONE_THREAD},
    {test_yuv_missing, "yuv missing", ONE_THREAD},
    {test_overlay_clear, "overlay clear", ONE_THREAD},
    {test_overlay_outside, "overlay outside", ONE_THREAD},
    {test_overlay_odd, "overlay odd", ONE_THREAD},
    {test_overlay_deep, "overlay deep", ONE_THREAD},
#endif
    {test_hdr, "hdr", ONE_THREAD},
    {test_deep_color, "deep color", ONE_THREAD},
    {test_light, "light", ONE_THREAD},
    {test_passes, "passes", ONE_THREAD | HEAVY},
    {test_lossy, "lossy", ONE_THREAD},
    {test_delay, "delay", ONE_THREAD},
    {test_sound_overlap, "sound overlap", ONE_THREAD},
    {test_delay_of_one, "delay of one", ONE_THREAD},
    {test_delay_of_a_packet, "delay of a packet", ONE_THREAD},
    {test_delay_unspent, "delay unspent", ONE_THREAD},
    {test_delay_late_pictures, "delay with late pictures", ONE_THREAD},
#if !WITH_TSAN
    {test_rest_of_frame, "rest of a frame", ONE_THREAD},
    {test_rest_of_frame_feed, "rest of a frame on a feed", MAY_WAIT},
    {test_split_sound, "split sound", ONE_THREAD},
    {test_torn_sound, "torn sound", ONE_THREAD},
#endif
    {test_transcode_rest, "transcode rest", 0},
#if !WITH_TSAN
    {test_sound_ahead, "sound ahead", ONE_THREAD},
    {test_sound_pauses, "sound pauses", ONE_THREAD},
    {test_sound_sought_again, "sound sought again", ONE_THREAD},
    {test_sound_sought_no_more, "sound sought no more", ONE_THREAD},
    {test_sounds_apart, "sounds apart", ONE_THREAD},
    {test_pause_in_page, "pause in a page", ONE_THREAD},
    {test_last_page, "last page", ONE_THREAD},
    {test_flac_in_ogg, "FLAC in Ogg", ONE_THREAD},
    {test_wma_alone, "WMA alone", ONE_THREAD},
#endif
    {test_no_index, "no index", ONE_THREAD},
    {test_damaged, "damaged", ONE_THREAD},
    {test_hardware, "hardware", ONE_THREAD | HEAVY},
    {test_device_lost_times, "device lost times", ONE_THREAD},
    {test_wma_reservoir_pts, "WMA reservoir pts", ONE_THREAD},
#if defined(PION_FFMPEG_TESTING)
    {test_undated_audio, "undated audio", 0},
#if !WITH_TSAN
    {test_seeks_once, "seeks once", ONE_THREAD},
#endif
    {test_hevc_tag, "hevc tag", ONE_THREAD},
#if !WITH_TSAN
    {test_cut_edges, "cut edges", ONE_THREAD},
    {test_cut_edges_transcode, "cut edges transcode", 0},
    {test_sets_stay, "HEVC headers on the way", 0},
    {test_sets_lengths, "lengths for start codes", ONE_THREAD},
    {test_sets_endless, "HEVC headers that end too early", MAY_WAIT | ONE_THREAD},
    {test_sets_damaged, "damaged headers of HEVC", MAY_WAIT},
    {test_sets_beside, "HEVC headers beside the packets", MAY_WAIT},
    {test_sets_second, "HEVC headers of a second layer", MAY_WAIT},
    {test_sets_opened, "finished HEVC headers of a transparent layer", MAY_WAIT},
    {test_sets_forged, "HEVC header among boxes", 0},
    {test_stsd_size, "MP4/MOV size change stsd", 0},
    {test_told_matrix, "told matrix", ONE_THREAD},
#endif
#if !WITH_TSAN
    {test_surface_film, "surfaces", ONE_THREAD},
    {test_surface_room, "surface room", ONE_THREAD},
    {test_surface_seek, "surface seek", ONE_THREAD},
    {test_surface_steps, "surface steps", ONE_THREAD},
    {test_surface_alone, "surface alone", ONE_THREAD},
#endif
    {test_surface_threads, "surface threads", 0},
#if !WITH_TSAN
    {test_surface_change, "surface change", ONE_THREAD},
    {test_surface_upright, "surface upright", ONE_THREAD},
    {test_surface_refusals, "surface refusals", ONE_THREAD},
#endif
#if defined(__APPLE__)
    {test_surface_labels, "surface labels", 0},
#endif
#if !WITH_TSAN
    {test_sound_alone, "sound alone", ONE_THREAD},
    {test_sound_places, "sound places", ONE_THREAD},
    {test_sound_silence, "sound with gaps", ONE_THREAD},
#endif
    {test_sound_joined, "sound joined", MAY_WAIT},
    {test_sound_recordings, "sound recordings", MAY_WAIT | HEAVY},
    {test_sound_feed, "sound of a feed", MAY_WAIT | HEAVY},
#if !WITH_TSAN
    {test_sound_device, "sound and devices", ONE_THREAD},
    {test_sound_damage, "sound damaged", ONE_THREAD},
    {test_sound_refusals, "sound refusals", ONE_THREAD},
#endif
    {test_sound_threads, "sound threads", MAY_WAIT},
#endif
    {test_encoders, "encoders", 0},
    {test_openh264, "openh264", 0},
    {test_usual_bits, "usual bits", 0},
    {test_usual_h264, "usual H.264", 0},
    {test_usual_sound, "usual sound", 0},
    {test_said_rate, "said rate", 0},
    {test_large_h264, "large H.264", 0},
    {test_many_h264, "many H.264", 0},
    {test_elsewhere, "elsewhere", 0},
    {test_refusals, "refusals", 0},
    {test_times, "times", 0},
    {test_far_times, "far times", ONE_THREAD | HEAVY},
    {test_race, "race", 0},
    {test_feed, "feed", HEAVY},
    {test_imm, "imm", ONE_THREAD},
    {test_imm_refused, "imm refused", ONE_THREAD},
    {test_imm_untold, "imm untold", ONE_THREAD},
    {test_imm_close, "imm close", 0},
    {test_late_meanwhile, "late meanwhile", 0},
    {test_local_only, "local only", 0},
    {test_parts, "parts", 0},
    {test_images, "images", ONE_THREAD},
    {test_gif, "gif", ONE_THREAD},
    {test_variable_rate, "variable rate", ONE_THREAD},
    {test_memory, "memory", 0},
    {test_outlet, "outlet", HEAVY},
    {test_filter, "filter", 0},
    {test_filter_notes, "filter notes", 0},
    {test_transcode, "transcode", 0},
    {test_float_sound, "float sound", ONE_THREAD},
    {test_filter_files, "filter files", 0},
    {test_filter_listed, "filter listed", 0},
    {test_filter_relative, "filter relative", 0},
    {test_chinese, "chinese", 0},
    {test_missing, "missing", ONE_THREAD | HEAVY},
    {test_filter_model, "filter model", ONE_THREAD},
    {test_filter_late, "filter late", ONE_THREAD},
    {test_late_pages, "late pages", ONE_THREAD},
    {test_filter_times, "filter times", ONE_THREAD},
    {test_filter_loops, "filter loops", 0},
    {test_filter_chain, "filter chain", 0},
    {test_filter_damaged, "filter damaged", ONE_THREAD},
    {test_filter_race, "filter race", 0},
    {test_outputs, "outputs", ONE_THREAD},
    {test_output_ends, "output ends", 0},
    {test_output_full, "output full", ONE_THREAD},
    {test_output_notes, "output notes", 0},
    {test_output_fails, "output fails", 0},
    {test_output_race, "output race", 0},
    {test_copy_whole, "copy whole", ONE_THREAD},
    {test_cut, "cut", ONE_THREAD},
    {test_early_keys, "early keys", ONE_THREAD},
    {test_wrap, "wrap", ONE_THREAD},
    {test_join, "join", ONE_THREAD},
    {test_join_mkv_cfr_and_png, "join mkv cfr and png", ONE_THREAD},
    {test_carried, "carried", ONE_THREAD},
    {test_cancel, "cancel", 0},
    {test_copy_sound, "copy sound", ONE_THREAD},
    {test_sound_end, "sound end", ONE_THREAD},
    {test_copy_damaged, "copy damaged", ONE_THREAD},
    {test_hidden, "hidden", ONE_THREAD},
    {test_join_ts, "join ts", ONE_THREAD},
    {test_subtitles, "subtitles", ONE_THREAD},
    {test_long_subtitles, "long subtitles", ONE_THREAD},
    {test_tracks, "tracks", ONE_THREAD},
    {test_described, "described", ONE_THREAD},
    {test_beside, "beside", ONE_THREAD},
    {test_words, "words", ONE_THREAD},
    {test_sound_first, "sound first", ONE_THREAD},
    {test_cues, "cues", 0},
    {test_cues_kept, "cues kept", ONE_THREAD},
    {test_cue_times, "cue times", 0},
    {test_cues_in_steps, "cues in steps", ONE_THREAD},
    {test_cues_read, "cues read", ONE_THREAD},
    {test_bitmaps, "bitmaps", HEAVY},
    {test_gaps, "gaps", ONE_THREAD},
    {test_sound_gaps, "sound gaps", ONE_THREAD},
    {test_no_picture, "no picture", 0},
    {test_early_dts, "early dts", 0},
    {test_undated, "undated", ONE_THREAD},
    {test_slow_pictures, "slow pictures", ONE_THREAD},
    {test_unhidden, "unhidden", ONE_THREAD},
    {test_no_length, "no length", ONE_THREAD},
    {test_two_videos, "two videos", ONE_THREAD},
    {test_videos_apart, "videos apart", 0},
    {test_videos_matroska, "videos out of Matroska", 0},
    {test_videos_slow, "videos slow", 0},
    {test_videos_later, "videos in a later clip", 0},
    {test_videos_far, "videos far behind", 0},
    {test_videos_unnamed, "videos whose keyframes are not named", 0},
    {test_videos_half_known, "videos known in part", 0},
    {test_spread, "streams apart in the file", 0},
    {test_video_unseen, "a video that shows nothing yet", 0},
    {test_videos_kept, "videos as far as they came", 0},
    {test_video_ended, "a video that ends among B-pictures", 0},
    {test_video_ended_ahead, "a video that ends among B-pictures behind its sound in the file", 0},
    {test_set_back, "set back", ONE_THREAD},
    {test_edits, "edits", ONE_THREAD},
    {test_flood, "flood", ONE_THREAD},
    {test_speakers, "speakers", 0},
    {test_copy_far_times, "copy far times", ONE_THREAD | HEAVY},
    {test_bsf, "bsf", HEAVY},
#if !WITH_TSAN
    {test_captions, "captions", ONE_THREAD | HEAVY},
#endif
    {test_command_changes, "command changes", ONE_THREAD},
    {test_command_refused, "command refused", 0},
    {test_command_text, "command text", ONE_THREAD},
    {test_command_broken, "command broken", 0},
    {test_command_race, "command race", 0},
#if defined(PION_FFMPEG_TESTING)
#if !WITH_TSAN
    {test_scopes, "scopes", ONE_THREAD | HEAVY},
    {test_scopes_in_a_row, "scopes in a row", ONE_THREAD | HEAVY},
    {test_scopes_together, "scopes together", ONE_THREAD | HEAVY},
    {test_scopes_opacity, "scopes opacity", ONE_THREAD},
    {test_scopes_formats, "scopes formats", ONE_THREAD | HEAVY},
#endif
    {test_scopes_films, "scopes films", 0},
#if !defined(_WIN32) && !WITH_TSAN
    {test_random_graphs, "random graphs", ONE_THREAD | HEAVY},
#endif
#endif
#if !WITH_TSAN
    {test_small_blurs, "small blurs", ONE_THREAD},
    {test_measured_pictures, "measured pictures", ONE_THREAD},
    {test_stacked_pictures, "stacked pictures", ONE_THREAD},
    {test_packed_pictures, "packed pictures", ONE_THREAD},
    {test_exact_places, "exact places", ONE_THREAD},
    {test_turned_pictures, "turned pictures", ONE_THREAD},
    {test_lacking_aids, "lacking aids", ONE_THREAD},
    {test_no_aids, "no aids", ONE_THREAD},
    {test_pictures_between, "pictures between", ONE_THREAD},
#endif
    {test_input, "input", HEAVY},
#if !WITH_TSAN
    {test_broken_off, "broken off", ONE_THREAD | HEAVY},
    {test_broken_steps, "broken steps", ONE_THREAD},
#endif
    {test_broken_off_feed, "broken off feed", 0},
#if !WITH_TSAN
    {test_broken_exactly, "broken exactly", ONE_THREAD | HEAVY},
    {test_broken_empty, "broken empty", ONE_THREAD},
    {test_broken_needed, "broken needed", ONE_THREAD},
    {test_broken_chapters, "broken chapters", ONE_THREAD},
#endif
    {test_marks_table, "marks table", ONE_THREAD},
    {test_marks, "marks", ONE_THREAD},
    {test_attachments, "attachments", ONE_THREAD},
    {test_timecode, "timecode", ONE_THREAD},
    {test_streams_outlet, "streams outlet", ONE_THREAD},
#if !WITH_TSAN
    {test_codec_tags, "codec tags", ONE_THREAD},
#endif
    {test_inspect_stream_and_programs, "inspect stream and programs", 0},
#if !WITH_TSAN
    {test_inspect_delay, "inspect delay", ONE_THREAD | HEAVY},
#endif
    {test_inspect_packets_and_frames, "inspect packets and frames", 0},
    {test_inspect_wide_and_sparse, "inspect wide and sparse", 0},
    {test_inspect_corrupt_and_long, "inspect corrupt and long", 0},
    {test_inspect_again, "inspect opened again", 0},
    {test_inspect_race, "inspect race", 0},
    {test_inspect_regressions_and_data, "inspect regressions and data", 0},
    {test_av1_decode, "av1 decode", 0},
#if !WITH_TSAN
    {test_hw_open_gop_seek, "hw open-gop seek", ONE_THREAD},
#endif
    {test_no_decoder, "no decoder", ONE_THREAD},
    {test_av1_encode, "av1 encode", HEAVY},
    {test_no_codec, "no codec", 0},
    {test_transcode_as_is, "transcode as it is", 0},
    {test_transcode_cut, "transcode cut", 0},
    {test_transcode_read_on, "transcode read on", 0},
    {test_transcode_undated, "transcode undated", 0},
    {test_transcode_changed, "transcode changed", HEAVY},
    {test_transcode_center, "transcode center", 0},
    {test_transcode_graph, "transcode graph", 0},
    {test_transcode_reshaped, "transcode reshaped", 0},
    {test_transcode_av1, "transcode AV1", 0},
    {test_transcode_passes, "transcode passes", 0},
    {test_fresh_files, "fresh files", 0},
    {test_transcode_x265, "transcode x265", 0},
    {test_transcode_refused, "transcode refused", 0},
    {test_transcode_ended, "transcode ended", 0},
    {test_transcode_broken, "transcode broken", HEAVY},
    {test_transcode_outlet, "transcode outlet", 0},
    {test_transcode_kinds, "transcode kinds", 0},
    {test_transcode_copied, "transcode copied", HEAVY},
    {test_transcode_cut_off, "transcode cut off", HEAVY},
    {test_transcode_ahead, "transcode ahead", 0},
    {test_transcode_sound_ahead, "transcode sound ahead", 0},
    {test_transcode_along, "transcode along", 0},
    {test_copied_shape, "transcode shape", 0},
    {test_edit_end, "edit end", 0},
    {test_edit_shown_elsewhere, "edit shown elsewhere", 0},
    {test_edit_before_keyframe, "edit before keyframe", 0},
    {test_edit_seam, "edit seam", 0},
    {test_edit_seam_long_gop, "edit seam long GOP", 0},
    {test_edit_audio_preroll, "edit audio preroll", 0},
    {test_one_time_twice, "one time twice", 0},
    {test_asf_preload, "ASF preload", 0},
    {test_why, "why", 0},
    {test_why_broken, "why broken", ONE_THREAD},
    {test_list_caps, "list capabilities", ONE_THREAD},
#if !WITH_TSAN
    {test_display_matrix, "display matrix", ONE_THREAD},
#endif
    {test_keyframes, "forced keyframes", 0},
    {test_fonts, "fonts", HEAVY},
    {test_transcode_hardware, "transcode hardware", HEAVY},
    {test_who_encodes, "who encodes", 0},
    {test_nvidia, "nvidia", 0},
#if defined(__APPLE__) && TARGET_OS_OSX
    {test_who_decodes, "who decodes", 0},
#endif
#if !WITH_TSAN
    {test_mpegts_high_bitrate, "mpegts high bitrate", 0},
#endif
#if defined(PION_FFMPEG_TESTING)
    {test_signs, "signs", ONE_THREAD},
#endif
};

// `pion_ffmpeg_test` runs all tests. Several `pion_ffmpeg_test <empty directory>` side by side run each of them once.
int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--make-films") == 0) {
        snprintf(g_dir, sizeof(g_dir), "%s", argv[2]);
        make_films();
        return 0;
    }
#if defined(__linux__) && defined(__GLIBC__) && !WITH_ASAN && !WITH_TSAN
    if (argc >= 3 && strcmp(argv[1], "--late-pages") == 0) {
        snprintf(g_dir, sizeof(g_dir), "%s", argv[2]);
        atomic_store(&g_started, 0);
        test_late_pages_body();
        EQ(atomic_load(&g_started), 0);
        return 0;
    }
#endif
    if (argc >= 3 && argv[2][0] != 0) {
        g_films_dir = argv[2];
    }
#if defined(_WIN32)
    snprintf(g_dir, sizeof(g_dir), "%s/pion-ffmpeg.%d", getenv("TEMP"), (int)getpid());
#else
    const char *tmp = getenv("TMPDIR");
    snprintf(g_dir, sizeof(g_dir), "%s/pion:\\ffmpeg.XXXXXX", tmp != NULL && *tmp != 0 ? tmp : "/tmp");
#endif
    CHECK(make_dir(g_dir) == 0);
#if COUNTS_THREADS
    int (*mine)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *) = pthread_create;
    void *theirs = dlsym(RTLD_DEFAULT, "pthread_create"); // what the libraries call
    CHECK(memcmp(&mine, &theirs, sizeof(mine)) == 0);
#endif
    if (getenv("PION_FFMPEG_TEST_LOG") != NULL) { // else it is quiet by itself (`test_why`)
        pion_ffmpeg_set_log_level(32);
    }
#if defined(PION_FFMPEG_TESTING) && !defined(_WIN32) && !WITH_TSAN
    if (getenv("PION_FFMPEG_TEST_GRAPHS") != NULL) {
        show_random(getenv("PION_FFMPEG_TEST_GRAPHS"));
        CHECK(rmdir(g_dir) == 0);
        return 0;
    }
#endif
#if defined(__GLIBC__) && !WITH_ASAN && !WITH_TSAN
    // Keep frame buffers in glibc's heap instead of unmapping and zero-faulting them on every test.
    // `test_late_pages` runs in a clean child process of its own with the 128 KiB threshold.
    mallopt(M_MMAP_THRESHOLD, 16 << 20);
    mallopt(M_TRIM_THRESHOLD, 64 << 20);
    mallopt(M_TOP_PAD, 4 << 20);
#endif
    run_tests(TESTS, (int)(sizeof(TESTS) / sizeof(TESTS[0])), argc > 1 ? argv[1] : NULL);
    static const char *const made[] = {"a.mkv", "b.mp4", "c.ts", "t.mkv", "s.wav", "v.mp4", "w.mkv", "x.mp4", "s.m4a",
                                       "m.ts", "m.mkv", "m.mp4", "n.mp4", "n.mkv", "n.ts", "wrap.ts", "wrap.mp4",
                                       "j.mp4", "j.mkv", "j.ts", "full.mp4", "carried.mp4", "carried.mkv", "kept.mp4",
                                       "p.wav", "p.mka", "q.wav", "q.mka", "q.flac", "pcm.mp4",
                                       "hidden.mp4", "hidden.m4a", "adts.ts", "adts.mp4", "far.bin", "tracks.mkv", "tracks.mp4",
                                       "about.mp4", "about.mkv",
                                       "about.mov", "about.m4a", "about.flac", "copied.mkv", "copied.mp4", "copied.m4a",
                                       "copied.flac", "c.srt", "c.vtt", "c.ass", "c.mkv", "c.mp4", "c.webm", "c.mov", "step.mkv",
                                       "step.mp4", "pgs.mkv", "pic.mkv", "pic.sup", "pic.ts", "pic.sub", "pic.idx",
                                       "insp_b.mp4", "insp_b_corrupt.mp4", "insp_b_race.mp4", "insp_b_reg.mp4",
                                       "insp_hdr.mkv", "insp_il.ts", "insp_skew.mkv", "insp_skew_corrupt.mkv",
                                       "insp_bad.mp4", "insp_1h.mkv", "insp_disc.mp4", "insp_again.mkv"};
    char path[512];
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++) {
        unlink(at(path, made[i]));
    }
    CHECK(rmdir(g_dir) == 0);
    printf("pion_ffmpeg: all tests passed (FFmpeg %s)\n", pion_ffmpeg_version());
    return 0;
}
