// The bridge against libraries of another major version than its headers. This program has the libraries' version
// functions itself, so that the bridge asks these: it runs once for each library, which then is one version ahead.
#include "pion_ffmpeg.h"

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_ahead, g_asked;

static unsigned version(int library, unsigned compiled) {
    g_asked += library == 0;
    return library == g_ahead ? compiled + (1u << 16) : compiled + 1; // a newer minor one is fine
}
unsigned avutil_version(void) { return version(0, LIBAVUTIL_VERSION_INT); }
unsigned swresample_version(void) { return version(1, LIBSWRESAMPLE_VERSION_INT); }
unsigned swscale_version(void) { return version(2, LIBSWSCALE_VERSION_INT); }
unsigned avcodec_version(void) { return version(3, LIBAVCODEC_VERSION_INT); }
unsigned avformat_version(void) { return version(4, LIBAVFORMAT_VERSION_INT); }
unsigned avfilter_version(void) { return version(5, LIBAVFILTER_VERSION_INT); }

static const struct {
    const char *name;
    int major;
} LIBRARIES[] = {
    {"libavutil", LIBAVUTIL_VERSION_MAJOR},   {"libswresample", LIBSWRESAMPLE_VERSION_MAJOR},
    {"libswscale", LIBSWSCALE_VERSION_MAJOR}, {"libavcodec", LIBAVCODEC_VERSION_MAJOR},
    {"libavformat", LIBAVFORMAT_VERSION_MAJOR}, {"libavfilter", LIBAVFILTER_VERSION_MAJOR},
};
enum { COUNT = sizeof(LIBRARIES) / sizeof(LIBRARIES[0]) };

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "%s:%d: library %d: %s\n", __FILE__, __LINE__, g_ahead, #c);                               \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

#define TEXT(s) s, (int64_t)sizeof(s) - 1

static void opens(void) {
    static const int64_t reader[PION_FFMPEG_RCFG_CELLS] = {1};
    static const int64_t writer[PION_FFMPEG_WCFG_CELLS] = {1, 64, 48, 25, 1};
    static const int64_t plain[PION_FFMPEG_MCFG_CELLS] = {0};
    static const int64_t filter[PION_FFMPEG_FCFG_CELLS + PION_FFMPEG_FIN_CELLS] = {
        1, 1, 0, 0, PION_FFMPEG_KIND_VIDEO, 64, 48, 25, 1};
    char missing[] = "/no/such/directory/a.mkv";
    int64_t *keys = NULL;
    int64_t got[] = {
        pion_ffmpeg_reader_open(TEXT(missing), reader),
        pion_ffmpeg_reader_open_bytes((const uint8_t *)missing, sizeof(missing), reader),
        pion_ffmpeg_writer_open(TEXT(missing), "\0\0\0\0", 5, writer, NULL, 0, plain, NULL, 0),
        pion_ffmpeg_keyframes(TEXT(missing), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, &keys),
        pion_ffmpeg_filter_open("null\0in", 8, filter),
        pion_ffmpeg_remux_open(TEXT(missing), "", 0, PION_FFMPEG_COPY_ALL, NULL, 0, 0),
    };
    for (size_t i = 0; i < sizeof(got) / sizeof(got[0]); i++) {
        CHECK((got[i] == PION_FFMPEG_E_VERSION) == (g_ahead < COUNT));
    }
    CHECK(g_asked == 1); // once for all of them
    if (g_ahead < COUNT) {
        char why[128], want[128];
        pion_ffmpeg_strerror(PION_FFMPEG_E_VERSION, why, sizeof(why));
        snprintf(want, sizeof(want), "built with the headers of %s %d, but running with %s %d", LIBRARIES[g_ahead].name,
                 LIBRARIES[g_ahead].major, LIBRARIES[g_ahead].name, LIBRARIES[g_ahead].major + 1);
        CHECK(strcmp(why, want) == 0);
    } else {
        CHECK(got[4] > 0 && pion_ffmpeg_filter_close(got[4]) == 0); // the rest names no file
    }
}

int main(void) {
    for (g_ahead = 0; g_ahead <= COUNT; g_ahead++) { // the last time none is
        fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) {
            opens();
            exit(0);
        }
        int status = 1;
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0);
    }
    printf("pion_ffmpeg: refuses each of %d libraries of another major version\n", COUNT);
    return 0;
}
