// Cards and drivers of NVIDIA that cannot do what FFmpeg asks of them: none at all, a driver that is too old or comes without the
// part that encodes, a card that encodes nothing, takes no more films, or decodes nothing after all. Hardly anybody has one of
// these to try, so `pion_ffmpeg_driver_fake.c` plays them. Whatever is wrong, a program that names no encoder gets its film as it
// does without a card, and nothing is printed; one that names an encoder of theirs hears what is wrong, in words.
// Linux with glibc, which finds a library by the name it gives itself. The argument is the folder with the three files that the
// fake's first lines say how to make. `scripts/c-suite.sh` runs this with the system's FFmpeg, `bundled/test.sh` with ours.
#define _GNU_SOURCE
#include "pion_ffmpeg.h"
#include "pion_ffmpeg_build.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/log.h>

#if defined(PION_FFMPEG_BUILD)
enum { OURS = 1 };
#else
enum { OURS = 0 };
#endif
enum { W = 64, H = 48, N = 12, PIXELS = W * H * 4 };
enum { CUDA = 1, CUVID = 2, NVENC = 4, WHOLE = 7 };
static const char *const FILES[] = {"libcuda.so.1", "libnvcuvid.so.1", "libnvidia-encode.so.1"};

#define NO_CARD "encodes on a card of NVIDIA, and this machine has none, or not its driver"
#define TOO_MANY "the card of NVIDIA takes no more films now"
static const struct {
    const char *what;        // for the driver
    int files;               // those of it that are there
    const char *h264, *hevc; // what is said to who names h264_nvenc, hevc_nvenc
} CASES[] = {
    {"nothing", 0, NO_CARD, NO_CARD},
    {"absent", WHOLE, NO_CARD, NO_CARD},
    {"old", WHOLE, "is too old for h264_nvenc", "is too old for hevc_nvenc"},
    {"half", CUDA | CUVID, "lacks the part that encodes (h264_nvenc: Cannot load libnvidia-encode.so.1)", "lacks the part that encodes"},
    {"blind", WHOLE, "encodes nothing at all (h264_nvenc: OpenEncodeSessionEx failed: unsupported device", "encodes nothing at all"},
    {"full", WHOLE, TOO_MANY, TOO_MANY},
    {"key", WHOLE, TOO_MANY, TOO_MANY},
    {"first", WHOLE, NULL, "does not encode this (hevc_nvenc: Codec not supported)"},
    {"liar", WHOLE, NULL, "does not encode this"},
    {"deaf", CUDA | NVENC, NULL, "does not encode this"},
};
enum { COUNT = sizeof(CASES) / sizeof(CASES[0]) };

static const char *g_what = "";
static int g_screen = -1; // where errors are printed while all that FFmpeg prints is kept
static char g_why[1024];  // what the last transcoder said

#define CHECK(c) ((c) ? (void)0 : fails(__LINE__, #c))
static void fails(int line, const char *what) {
    char why[1024];
    pion_ffmpeg_strerror(-1, why, sizeof(why));
    dprintf(g_screen >= 0 ? g_screen : 2, "%s:%d: %s: %s (%s)\n", __FILE__, line, g_what, what, why);
    _exit(1);
}

static int64_t writer(const char *path, const char *encoder, int w) {
    char names[128];
    int len = snprintf(names, sizeof(names), "%c%c%s%c%c", 0, 0, encoder, 0, 0) + 1;
    const int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, w, H, 25, 1};
    return pion_ffmpeg_writer_open(path, (int64_t)strlen(path), names, len, cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
}

static int64_t reader(const char *path, int hardware) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1};
    cfg[PION_FFMPEG_RCFG_HARDWARE] = hardware;
    return pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
}

// One output of the film, by an encoder of that name, "" for the usual one: 0, or why not.
static int32_t encoded(const char *from, const char *to, const char *encoder, int hardware) {
    char names[128], why[1024];
    int len = snprintf(names, sizeof(names), "%c%c%s%c%c", 0, 0, encoder, 0, 0) + 1;
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0}, cells[2] = {0}, info[4], by[4] = {0};
    cfg[PION_FFMPEG_WCFG_VIDEO] = 1;
    cfg[PION_FFMPEG_WCFG_THREADS] = 1;
    int64_t t = pion_ffmpeg_transcode_open(1);
    CHECK(t > 0);
    int32_t rc = pion_ffmpeg_transcode_output(NULL, t, to, (int64_t)strlen(to), 0, names, len, cfg, "\0", 2, "", 0, cells, NULL, 0, 0);
    if (rc == 0) {
        CHECK(pion_ffmpeg_transcode_input(t, from, (int64_t)strlen(from), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0) == 0);
        CHECK(pion_ffmpeg_transcode_set_hardware(t, -1, hardware) == 0);
        rc = pion_ffmpeg_transcode_start(t, "", 1, 0);
        for (rc = rc == 0 ? 1 : rc; rc == 1;) {
            rc = pion_ffmpeg_transcode_step(t, 50, info);
        }
    }
    pion_ffmpeg_strerror(rc, why, sizeof(why)); // before any other call forgets it
    snprintf(g_why, sizeof(g_why), "%s", why);
    CHECK(rc != 0 || pion_ffmpeg_transcode_hardware(t, by) == 0);
    CHECK(by[0] == 0 && by[1] == 0 && by[2] == 0 && by[3] == 0);
    CHECK(pion_ffmpeg_transcode_close(t) == 0);
    return rc;
}

static int is_same(const char *a, const char *b) {
    static uint8_t x[1 << 18], y[1 << 18];
    FILE *f = fopen(a, "rb"), *g = fopen(b, "rb");
    CHECK(f != NULL && g != NULL);
    size_t n = fread(x, 1, sizeof(x), f), m = fread(y, 1, sizeof(y), g);
    fclose(f);
    fclose(g);
    return n > 0 && n < sizeof(x) && n == m && memcmp(x, y, n) == 0;
}

static int lists_cuda(void) {
    uint8_t *names = NULL;
    int64_t n = pion_ffmpeg_list(PION_FFMPEG_LIST_HWACCELS, &names);
    int found = 0;
    for (int64_t i = 0; i + 4 < n; i++) {
        found |= memcmp(names + i, "cuda", 4) == 0;
    }
    pion_ffmpeg_free(names);
    return found;
}

static int has(const char *encoder) { return pion_ffmpeg_has_codec(encoder, (int64_t)strlen(encoder), 1); }

// What everybody does who names no encoder.
static void goes_on(const char *film) {
    int64_t soft = reader(film, 0), hard = reader(film, 1), a[9], b[9], got;
    CHECK(soft > 0);
    CHECK(hard > 0);
    int n = 0;
    for (uint8_t *x, *y; (got = pion_ffmpeg_reader_next(soft, &x, a)) != 0; n++) {
        CHECK(got == PIXELS);
        CHECK(pion_ffmpeg_reader_next(hard, &y, b) == got);
        CHECK(memcmp(x, y, PIXELS) == 0 && a[1] == b[1]);
        pion_ffmpeg_free(x);
        pion_ffmpeg_free(y);
    }
    CHECK(n == N && pion_ffmpeg_reader_next(hard, &(uint8_t *){NULL}, b) == 0);
    CHECK(pion_ffmpeg_reader_hardware(hard) == 0);
    CHECK(pion_ffmpeg_reader_close(soft) == 0 && pion_ffmpeg_reader_close(hard) == 0);
    CHECK(encoded(film, "soft.mp4", "", 0) == 0);
    CHECK(encoded(film, "hard.mp4", "", 1) == 0);
    CHECK(is_same("soft.mp4", "hard.mp4"));
    CHECK(unlink("soft.mp4") == 0 && unlink("hard.mp4") == 0);
    if (OURS) { // whose slim flavour has no other encoder for these, and FFmpeg would take theirs
        static const char *const BY_CONTAINER[] = {"a.hevc", "a.obu"};
        for (int i = 0; i < 2; i++) {
            int32_t rc = encoded(film, BY_CONTAINER[i], "", 1);
            CHECK(rc == 0 || (strstr(g_why, "nvenc") == NULL && strstr(g_why, "NVIDIA") == NULL));
            CHECK((unlink(BY_CONTAINER[i]) == 0) == (rc == 0));
        }
    }
}

// Whoever names one of theirs hears the same from the writer and from the transcoder, and no file is left.
static void says(const char *film, const char *encoder, int w, const char *words) {
    char why[1024];
    if (avcodec_find_encoder_by_name(encoder) == NULL) {
        dprintf(g_screen, "skipped: this FFmpeg build has no %s\n", encoder);
        return;
    }
    int64_t rc = writer("named.mp4", encoder, w);
    pion_ffmpeg_strerror((int32_t)rc, why, sizeof(why));
    CHECK(rc < 0);
    if (strstr(why, words) == NULL) {
        dprintf(g_screen, "said: %s\nwanted: %s\n", why, words);
        CHECK(!"the words of the writer");
    }
    CHECK(!OURS || strcmp(words, NO_CARD) != 0 || rc == PION_FFMPEG_E_NO_CODEC);
    if (w == W) {
        for (int hardware = 0; hardware < 2; hardware++) {
            CHECK(encoded(film, "named.mp4", encoder, hardware) == rc);
            CHECK(strstr(g_why, words) != NULL);
        }
    }
    CHECK(access("named.mp4", F_OK) != 0);
}

static void play(const char *folder, const char *film, int i) {
    g_what = CASES[i].what;
    char path[4200];
    void *file[3] = {NULL};
    setenv("PION_FFMPEG_FAKE_DRIVER", CASES[i].what, 1);
    for (int k = 0; k < 3; k++) { // whoever asks for one of these names from now on gets the fake
        snprintf(path, sizeof(path), "%s/%s", folder, FILES[k]);
        if ((CASES[i].files >> k & 1) != 0) {
            file[k] = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            CHECK(file[k] != NULL);
        }
    }
    int has_card = CASES[i].files != 0 && strcmp(CASES[i].what, "absent") != 0;
    int log = open("log", O_RDWR | O_CREAT | O_TRUNC, 0600);
    g_screen = dup(2);
    CHECK(log >= 0 && g_screen >= 0 && dup2(log, 2) == 2);
    goes_on(film);
    CHECK(lists_cuda() == (OURS ? has_card : 1));
    CHECK(has("h264_nvenc") == !OURS && has("hevc_nvenc") == !OURS);
    says(film, "h264_nvenc", W, CASES[i].h264 != NULL ? CASES[i].h264 : "Cannot get the preset configuration");
    says(film, "hevc_nvenc", W, CASES[i].hevc);
    if (strcmp(CASES[i].what, "first") == 0) {
        says(film, "h264_nvenc", 4098, "does not encode this (h264_nvenc: Width 4098 exceeds 4096)");
    }
    CHECK(lseek(log, 0, SEEK_END) == 0); // nobody asked for a log
    int made = 0;
    if (file[0] != NULL) {
        int (*contexts)(void);
        void *found = dlsym(file[0], "fake_contexts");
        memcpy(&contexts, &found, sizeof(found));
        CHECK(found != NULL);
        made = contexts();
    }
    CHECK((made > 0) == has_card); // else none of this was about a card
    if (!has_card) {               // and who asks for one reads nothing of it
        static char text[1 << 20];
        pion_ffmpeg_set_log_level(AV_LOG_DEBUG);
        goes_on(film);
        CHECK(lists_cuda() == !OURS && has("h264_nvenc") == !OURS);
        pion_ffmpeg_set_log_level(AV_LOG_QUIET);
        ssize_t n = pread(log, text, sizeof(text) - 1, 0);
        CHECK(n > 100 && n < (ssize_t)sizeof(text) - 1);
        static const char *const WORDS[] = {"CUDA", "libcuda", "nvcuvid", "nvidia", "NVIDIA", "nvenc", "NVENC", "nvdec", "NVDEC"};
        for (int k = 0; k < (int)(sizeof(WORDS) / sizeof(WORDS[0])); k++) { // "cuda" is a format, and FFmpeg lists all of these
            CHECK(strstr(text, WORDS[k]) == NULL);
        }
    }
    CHECK(unlink("log") == 0);
}

int main(int argc, char **argv) {
    char dir[] = "/tmp/pion-ffmpeg-driver-XXXXXX", *folder = argc == 2 ? realpath(argv[1], NULL) : NULL;
    if (folder == NULL || mkdtemp(dir) == NULL || chdir(dir) != 0) {
        fprintf(stderr, "usage: %s FOLDER, with %s, %s and %s of pion_ffmpeg_driver_fake.c\n", argv[0], FILES[0], FILES[1], FILES[2]);
        return 2;
    }
    static const char FILM[] = "film.mkv";
    static uint8_t rgba[PIXELS];
    int64_t w = writer(FILM, "mpeg4", W);
    for (int n = 0; n < N; n++) {
        for (int i = 0; i < PIXELS; i++) {
            rgba[i] = (uint8_t)(i % 4 == 3 ? 255 : i / 4 % W * 3 + n * 9 + i % 4 * 40);
        }
        CHECK(pion_ffmpeg_writer_video(w, rgba, PIXELS, -1) == 1);
    }
    CHECK(pion_ffmpeg_writer_finish(w) == 0 && pion_ffmpeg_writer_close(w) == 0);
    pid_t pids[COUNT]; // each a process of its own, since what a driver said counts for the life of one
    int bad = 0;
    for (int i = 0; i < COUNT; i++) {
        fflush(NULL);
        pids[i] = fork();
        if (pids[i] == 0) {
            char own[8];
            snprintf(own, sizeof(own), "%d", i);
            CHECK(mkdir(own, 0700) == 0 && chdir(own) == 0);
            play(folder, "../film.mkv", i);
            CHECK(chdir("..") == 0 && rmdir(own) == 0);
            _exit(0);
        }
        CHECK(pids[i] > 0);
    }
    for (int i = 0; i < COUNT; i++) {
        int status = 1;
        CHECK(waitpid(pids[i], &status, 0) == pids[i]);
        if (status != 0) {
            fprintf(stderr, "FAIL: %s (%d)\n", CASES[i].what, status);
            bad++;
        }
    }
    if (bad == 0) {
        CHECK(unlink(FILM) == 0 && chdir("/") == 0 && rmdir(dir) == 0);
        free(folder);
        printf("pion_ffmpeg: goes on without %d kinds of cards and drivers of NVIDIA that will not do\n", COUNT);
    }
    return bad != 0;
}
