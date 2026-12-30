// Standalone C11 test of what `pion_ffmpeg.c` reads and writes over connections of FFmpeg's own, with servers of its own
// on this machine. Everything here goes over TCP; what sends datagrams (SRT) is in `e2e/net`.
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE // mkdtemp under -std=c11
#endif

#include "pion_ffmpeg.h"
#include "pion_ffmpeg_build.h"
#include "pion_ffmpeg_share_test.h"

#include <libavformat/avformat.h>
#include <libavutil/adler32.h>
#include <libavutil/avstring.h>
#include <libavutil/intreadwrite.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// As in `pion_ffmpeg_test.c`: FFmpeg's libraries are not built for ThreadSanitizer, which then takes what their own
// threads hand to each other for a race. Where one of ours is on both sides, that is still told.
const char *__tsan_default_suppressions(void);
const char *__tsan_default_suppressions(void) {
    return "race:libavutil\nrace:libavcodec\nrace:libavfilter\nrace:libavformat\nrace:libswscale\n";
}

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                                                    \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)
#define EQ(got, want)                                                                                                  \
    do {                                                                                                               \
        long long g_ = (long long)(got), w_ = (long long)(want);                                                       \
        if (g_ != w_) {                                                                                                \
            char why_[256];                                                                                            \
            pion_ffmpeg_strerror((int32_t)g_, why_, sizeof(why_));                                                     \
            fprintf(stderr, "%s:%d: %s = %lld (%s), want %lld\n", __FILE__, __LINE__, #got, g_, why_, w_);             \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

#define OPEN(h)                                                                                                        \
    do {                                                                                                               \
        if ((h) <= 0) {                                                                                                \
            EQ(h, 1);                                                                                                  \
        }                                                                                                              \
    } while (0)

enum { W = 64, H = 48, FPS = 25, FRAMES = 50, RATE = 48000, PER = RATE / FPS };

static char g_dir[256];

static const char *at(char *buf, const char *name) {
    snprintf(buf, 512, "%s/%s", g_dir, name);
    return buf;
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void sleep_ms(int ms) {
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
    nanosleep(&t, NULL);
}

// The two strings between which a NUL lies.
typedef struct {
    char text[2048];
    int64_t len;
} pair_t;

static pair_t pair(const char *a, const char *b) {
    pair_t p;
    memset(&p, 0, sizeof(p));
    size_t n = strlen(a), m = strlen(b);
    CHECK(n + m + 2 <= sizeof(p.text));
    memcpy(p.text, a, n);
    memcpy(p.text + n + 1, b, m);
    p.len = (int64_t)(n + m + 2);
    return p;
}

// `kinds`: 1 = pictures, 2 = sound, 3 = both. `input`: its format, then names and values of options, with a `|` between any two.
static int64_t open_kinds(int kinds, const char *input, const char *url, const char *protocols, const char *options, int timeout_ms, int64_t cancel) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS + 32] = {kinds & 1, kinds >> 1, 0, 0, 0, 0, 1};
    if (input != NULL) {
        char *text = (char *)(cfg + PION_FFMPEG_RCFG_CELLS);
        snprintf(text, 32 * sizeof(*cfg), "%s", input);
        cfg[PION_FFMPEG_RCFG_INPUT] = (int64_t)strlen(text) + 1;
        for (char *p = text; (p = strchr(p, '|')) != NULL; p++) {
            *p = 0;
        }
    }
    pair_t p = pair(protocols, options);
    return pion_ffmpeg_reader_open_url(url, (int64_t)strlen(url), p.text, p.len, timeout_ms, cancel, cfg);
}

static int64_t open_as(const char *input, const char *url, const char *protocols, const char *options, int timeout_ms, int64_t cancel) {
    return open_kinds(3, input, url, protocols, options, timeout_ms, cancel);
}

static int64_t open_url(const char *url, const char *protocols, const char *options, int timeout_ms, int64_t cancel) {
    return open_as(NULL, url, protocols, options, timeout_ms, cancel);
}

static const int64_t WCFG[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 200000, 1, 0, 0, 1, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};

// `names`: format, options, encoder, pixel format, options, encoder of the sound, options.
static int64_t write_url(const char *url, const char *protocols, const char *options, int timeout_ms, int64_t cancel,
                         const char *names, int64_t names_len) {
    pair_t p = pair(protocols, options);
    return pion_ffmpeg_writer_open_url(url, (int64_t)strlen(url), p.text, p.len, timeout_ms, cancel, names, names_len, WCFG,
                                       NULL, 0, (int64_t[2]){0}, NULL, 0);
}
// How long a server that fell silent is waited for. The same limit holds while it still answers, so on a machine with much
// else to do it can be too short for that, with ThreadSanitizer sooner than without: `is_too_short`.
enum { SILENT_MS = WITH_TSAN ? 1500 : 600 };

// Whether the limit was over before the server fell silent, when more than `least_us` of the film had come, or before the
// address was open (`rc` alone tells). Then again, with twice the time.
static int is_too_short(int64_t rc, int64_t came_us, int64_t least_us, int *limit) {
    if (rc != PION_FFMPEG_E_NET_TIMEOUT || came_us > least_us || *limit > 5000) {
        return 0;
    }
    printf("   not even opened and read within %d ms\n", *limit);
    *limit *= 2;
    return 1;
}

#define NAMES(s) s, (int64_t)sizeof(s) // the literal's own NUL is the last one
// AAC for a film whose sound only has to be there. FFmpeg looks for the best way to write each piece of it, which takes
// longer than all the pictures of such a film together, unless it is told to take the first good one.
#define AAC "aac\0aac_coder=fast"
#define FLV "\0\0flv\0\0\0" AAC
#define TS "mpegts\0\0mpeg2video\0\0\0mp2\0"

static int64_t write_file(const char *path, const char *names, int64_t names_len) {
    return pion_ffmpeg_writer_open(path, path == NULL ? 0 : (int64_t)strlen(path), names, names_len, WCFG, NULL, 0,
                                   (int64_t[2]){0}, NULL, 0);
}

static int32_t put_picture(int64_t w, int i) {
    static _Thread_local uint8_t rgba[W * H * 4];
    for (int k = 0; k < W * H; k++) {
        rgba[4 * k] = rgba[4 * k + 1] = rgba[4 * k + 2] = (uint8_t)(20 + i % 50 * 4);
        rgba[4 * k + 3] = 255;
    }
    return pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1);
}

static int32_t put_sound(int64_t w, int i) {
    static _Thread_local int16_t pcm[PER * 2];
    for (int k = 0; k < PER * 2; k++) {
        pcm[k] = (int16_t)((i * PER + k) * 91 % 20000 - 10000);
    }
    return pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, sizeof(pcm));
}

static int32_t put_frame(int64_t w, int i) {
    int32_t rc = put_picture(w, i);
    return rc < 0 ? rc : put_sound(w, i);
}

static void put_film(int64_t w) {
    for (int i = 0; i < FRAMES; i++) {
        CHECK(put_frame(w, i) >= 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
}

// Reads to the end or an error: how many pictures, and how it ended.
static int read_all(int64_t r, int64_t *end) {
    int pictures = 0;
    for (;;) {
        uint8_t *p = NULL;
        int64_t info[9] = {0};
        *end = pion_ffmpeg_reader_next(r, &p, info);
        if (*end <= 0) {
            return pictures;
        }
        pictures += *end == W * H * 4;
        pion_ffmpeg_free(p);
    }
}

static void says(int32_t code, const char *part) {
    char why[512];
    pion_ffmpeg_strerror(code, why, sizeof(why));
    if (strstr(why, part) == NULL) {
        fprintf(stderr, "'%s' does not say '%s'\n", why, part);
        exit(1);
    }
}

// ---------------------------------------------------------------------------------------------
// A server
// ---------------------------------------------------------------------------------------------

static uint8_t *g_film; // MPEG-TS
static int64_t g_film_len;
static uint8_t *g_flv; // the same film as FLV; NULL where this build cannot write one
static int64_t g_flv_len;
static atomic_int g_came, g_stop; // how many clients came; the end of the test
static atomic_int g_strays;       // whether `/strays` leads away by now

static int listen_at(int *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof(a);
    CHECK(fd >= 0 && bind(fd, (struct sockaddr *)&a, n) == 0 && listen(fd, 16) == 0);
    CHECK(getsockname(fd, (struct sockaddr *)&a, &n) == 0);
    *port = ntohs(a.sin_port);
    return fd;
}

// One that nobody has, and that no system gives to whoever connects: a client that is given the very port it calls gets
// through to itself when nobody listens.
static int free_port(void) {
    static int at;
    at = at == 0 ? 10000 + (int)((unsigned)getpid() * 37 % 15000) : at;
    for (int i = 0; i < 5000; i++) {
        int port = ++at, fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons((uint16_t)port)};
        CHECK(fd >= 0);
        int rc = bind(fd, (struct sockaddr *)&a, sizeof(a));
        close(fd);
        if (rc == 0) {
            return port;
        }
    }
    CHECK(!"no free port");
    return 0;
}

static int send_all(int fd, const void *data, int64_t len) {
    const char *p = data;
    while (len > 0) {
        ssize_t n = send(fd, p, (size_t)FFMIN(len, 65536), MSG_NOSIGNAL);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}
static int say(int fd, const char *s) { return send_all(fd, s, (int64_t)strlen(s)); }

// Until the other side goes, or the test is over.
static void hang(int fd) {
    char c;
    struct pollfd p = {fd, POLLIN, 0};
    while (!atomic_load(&g_stop) && (poll(&p, 1, 20) <= 0 || recv(fd, &c, 1, 0) > 0)) {
    }
}

static int read_head(int fd, char *buf, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        ssize_t k = recv(fd, buf + n, 1, 0);
        if (k <= 0) {
            return -1;
        }
        buf[++n] = 0;
        if (n >= 4 && memcmp(buf + n - 4, "\r\n\r\n", 4) == 0) {
            return 0;
        }
    }
    return -1;
}

static atomic_int g_goodbyes;

// A camera with one track of G.711 sound over the connection itself. `kind`: 'g' answers garbage, 'b' breaks off after a
// second of sound, 'l' has a header without end, 'e' ends as it should.
static void rtsp(int fd, char kind) {
    char q[4096], a[2048];
    while (read_head(fd, q, sizeof(q)) == 0) {
        const char *cs = av_stristr(q, "CSeq:");
        int seq = cs == NULL ? 0 : atoi(cs + 5);
        if (kind == 'g') {
            for (int i = 0; i < 4000 && say(fd, "\x01$\xff\xffnothing\r\n: 99999999999999999999\r\n") == 0; i++) {
            }
            return;
        }
        if (kind == 'l') {
            char chunk[256]; // FFmpeg asks the system for each byte
            memset(chunk, 'A', sizeof(chunk));
            say(fd, "RTSP/1.0 200 OK\r\nPublic: ");
            while (!atomic_load(&g_stop) && send_all(fd, chunk, (int64_t)sizeof(chunk)) == 0) {
                sleep_ms(5);
            }
            return;
        }
        if (strncmp(q, "DESCRIBE", 8) == 0) {
            const char *sdp = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=x\r\nt=0 0\r\nm=audio 0 RTP/AVP 0\r\na=control:a\r\n";
            snprintf(a, sizeof(a), "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Type: application/sdp\r\nContent-Length: %d\r\n\r\n%s", seq, (int)strlen(sdp), sdp);
        } else if (strncmp(q, "SETUP", 5) == 0) {
            snprintf(a, sizeof(a), "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: 1\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n", seq);
        } else {
            snprintf(a, sizeof(a), "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: 1\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n\r\n", seq);
        }
        int over = strncmp(q, "TEARDOWN", 8) == 0;
        atomic_fetch_add(&g_goodbyes, over);
        if (say(fd, a) != 0 || over) {
            return;
        }
        if (strncmp(q, "PLAY", 4) == 0) {
            for (int i = 0; i < 100; i++) {
                uint8_t p[4 + 12 + 160] = {'$', 0, 0, 172, 0x80, 0, (uint8_t)(i >> 8), (uint8_t)i};
                AV_WB32(p + 8, i * 160);
                p[15] = 7;
                memset(p + 16, 0x80 + i, 160);
                if (send_all(fd, p, kind == 'b' && i == 50 ? 90 : (int64_t)sizeof(p)) != 0 || (kind == 'b' && i == 50)) {
                    return;
                }
            }
            if (kind != 's') { // else the connection stays
                return;
            }
        }
    }
}

typedef struct {
    int fd, other; // the client; the port of a second server
} client_t;

static int g_port;

// The FLV as a camera or a server may send it, in which nothing but the order of the tags, their times or which there are
// is another: 0 as it is; 1 from a picture before a keyframe on that is none, with the sound 300 ms ahead of the pictures;
// 2 the pictures 20 ms late; 3 without the sound from 300 ms on; 4 without its keyframes; 5 the clock 400 ms back after a tenth of a second.
static uint8_t *flv_as(int way, int64_t *len) {
    uint8_t *out = malloc((size_t)g_flv_len);
    CHECK(out != NULL);
    memcpy(out, g_flv, 13);
    *len = 13;
    int64_t next[2] = {13, 13}, from = 0;
    for (int64_t at = 13, before = 0, others = 0; way == 1 && from == 0;) { // where to begin
        const uint8_t *t = g_flv + at;
        CHECK(at < g_flv_len);
        if (t[0] == 9) {
            int is_key = t[11] >> 4 == 1;
            from = is_key && others > 0 ? before : 0;
            others = is_key ? 0 : others + 1;
            before = AV_RB24(t + 4);
        }
        at += 15 + AV_RB24(t + 1);
    }
    for (;;) { // the next tag of the sound (and what is neither), and that of the pictures: the earlier one goes first
        int64_t when[2] = {INT64_MAX, INT64_MAX};
        for (int k = 0; k < 2; k++) {
            for (; next[k] < g_flv_len; next[k] += 15 + AV_RB24(g_flv + next[k] + 1)) {
                const uint8_t *t = g_flv + next[k];
                int64_t ts = AV_RB24(t + 4);
                int is_about = t[0] == 18 || (t[0] == 8 && t[11] >> 4 == 10 && t[12] == 0); // what is in it; the sound's header
                int is_gone = !is_about && (way == 3 ? k == 0 && ts > 300 : way == 4 && k == 1 && t[11] >> 4 == 1);
                if ((t[0] == 9) == k && (ts >= from || is_about) && !is_gone) {
                    when[k] = way == 1 && k == 0 ? ts - 300 : ts;
                    break;
                }
            }
        }
        int k = when[1] < when[0];
        if (when[k] == INT64_MAX) {
            return out;
        }
        int64_t n = 15 + AV_RB24(g_flv + next[k] + 1);
        memcpy(out + *len, g_flv + next[k], (size_t)n);
        if ((way == 2 && k == 1) || (way == 5 && when[k] < 100)) {
            unsigned ts = (unsigned)when[k] + (way == 2 ? 20u : 400u);
            AV_WB24(out + *len + 4, ts);
        }
        *len += n;
        next[k] += n;
    }
}

// Another file that the server has: `some` bytes of it, and then it only stays. A server that is still sending has its own.
static struct {
    pthread_mutex_t lock;
    uint8_t *data;
    int64_t len, some;
} g_file = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void *serve(void *arg) {
    client_t c = *(client_t *)arg;
    free(arg);
    char q[4096], a[1024], path[256] = "";
    // An RTSP address says how it is meant with its first letter.
    struct pollfd p = {c.fd, POLLIN, 0};
    while (poll(&p, 1, 20) == 0 && !atomic_load(&g_stop)) {
    }
    ssize_t n = recv(c.fd, q, sizeof(q) - 1, MSG_PEEK);
    q[FFMAX(n, 0)] = 0;
    const char *camera = strstr(q, "rtsp://");
    if (camera != NULL && (camera = strchr(camera + 7, '/')) != NULL) {
        rtsp(c.fd, camera[1]);
    } else if (read_head(c.fd, q, sizeof(q)) == 0 && sscanf(q, "%*s %255s", path) == 1) {
        const char *range = av_stristr(q, "Range: bytes=");
        int64_t from = range == NULL ? 0 : FFMIN(strtoll(range + 13, NULL, 10), g_film_len);
        // From 6.0 to 9.0 FFmpeg takes any scheme it is led to for HTTP: these two do lead to a film then.
        char disk[64], other[64];
        snprintf(disk, sizeof(disk), "file://127.0.0.1:%d/film.ts", g_port);
        int strays = strcmp(path, "/strays") == 0;
        snprintf(other, sizeof(other), "udp://127.0.0.1:%d/%s", g_port, strays ? "rest" : "film.ts");
        const char *to = strcmp(path, "/file") == 0      ? disk
                         : strcmp(path, "/disk") == 0    ? "file:///etc/passwd"
                         : strcmp(path, "/again") == 0   ? "/film.ts"
                         : strcmp(path, "/secure") == 0  ? "https://127.0.0.1:1/"
                         : strcmp(path, "/other") == 0   ? other
                         : strays && atomic_load(&g_strays) ? other
                                                            : NULL;
        const char *list = strcmp(path, "/list.m3u8") == 0      ? "film.ts"
                           : strcmp(path, "/file.m3u8") == 0    ? "file:///etc/passwd"
                           : strcmp(path, "/secure.m3u8") == 0  ? "https://127.0.0.1:1/film.ts"
                                                                : NULL;
        if (to != NULL) {
            snprintf(a, sizeof(a), "HTTP/1.1 302 Found\r\nLocation: %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", to);
            say(c.fd, a);
        } else if (list != NULL) {
            char l[512];
            snprintf(l, sizeof(l), "#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:2,\n%s\n#EXT-X-ENDLIST\n", list);
            snprintf(a, sizeof(a), "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s", (int)strlen(l), l);
            say(c.fd, a);
        } else if (strcmp(path, "/silent") == 0) {
            hang(c.fd);
        } else if (strcmp(path, "/long") == 0) {
            char chunk[4096];
            memset(chunk, 'A', sizeof(chunk));
            say(c.fd, "HTTP/1.1 200 OK\r\nX: ");
            while (!atomic_load(&g_stop) && send_all(c.fd, chunk, (int64_t)sizeof(chunk)) == 0) {
                sleep_ms(5);
            }
        } else if (strcmp(path, "/later") == 0 || strcmp(path, "/rest") == 0) { // a film that is under way; what `/strays` did not give
            from = path[1] == 'r' ? g_film_len * 3 / 5 : g_film_len / 188 * 2 / 5 * 188;
            snprintf(a, sizeof(a), "HTTP/1.1 200 OK\r\nContent-Length: %lld\r\nConnection: close\r\n\r\n", (long long)(g_film_len - from));
            if (say(c.fd, a) == 0) {
                send_all(c.fd, g_film + from, g_film_len - from);
            }
        } else if (strstr(path, ".flv") != NULL) {
            int64_t len = 0;
            static const char *const ways[] = {"/film.flv", "/middle.flv", "/apart.flv", "/quiet.flv", "/nokey.flv", "/back.flv"};
            int way = 5;
            while (way > 0 && strcmp(path, ways[way]) != 0) {
                way--;
            }
            uint8_t *film = flv_as(way, &len);
            int is_cut = strcmp(path, "/half.flv") == 0 || strcmp(path, "/stall.flv") == 0;
            snprintf(a, sizeof(a), "HTTP/1.1 200 OK\r\nContent-Length: %lld\r\nConnection: close\r\n\r\n", (long long)len + (way == 3));
            if (say(c.fd, a) == 0 && send_all(c.fd, film, is_cut ? len * 3 / 5 : len) == 0 && (way == 3 || strcmp(path, "/stall.flv") == 0)) {
                hang(c.fd);
            }
            free(film);
        } else if (strcmp(path, "/file.any") == 0 || strcmp(path, "/ends.any") == 0 || strcmp(path, "/rests.any") == 0) {
            // No ranges. After `some` bytes the first one stays, the second one hangs up and the third one rests for a moment.
            pthread_mutex_lock(&g_file.lock);
            int64_t len = g_file.len, some = g_file.some;
            uint8_t *file = av_memdup(g_file.data, (size_t)len);
            pthread_mutex_unlock(&g_file.lock);
            snprintf(a, sizeof(a), "HTTP/1.1 200 OK\r\nContent-Length: %lld\r\nConnection: close\r\n\r\n", (long long)len);
            if (file != NULL && say(c.fd, a) == 0 && send_all(c.fd, file, some) == 0 && some < len && path[1] != 'e') {
                if (path[1] == 'f') {
                    hang(c.fd);
                } else {
                    sleep_ms(50);
                    send_all(c.fd, file + some, len - some);
                }
            }
            av_free(file);
        } else if (strcmp(path, "/broken.any") == 0 || strcmp(path, "/half.any") == 0) {
            // What the server has is broken off: it knows of no more. Or it has all of it, and the connection breaks there.
            pthread_mutex_lock(&g_file.lock);
            int64_t some = g_file.some, len = path[1] == 'h' ? g_file.len : some, at = range == NULL ? 0 : strtoll(range + 13, NULL, 10);
            uint8_t *file = av_memdup(g_file.data, (size_t)len);
            pthread_mutex_unlock(&g_file.lock);
            if (at >= len) {
                snprintf(a, sizeof(a), "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%lld\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", (long long)len);
                say(c.fd, a);
            } else {
                snprintf(a, sizeof(a), "HTTP/1.1 %s\r\nAccept-Ranges: bytes\r\nContent-Length: %lld\r\nContent-Range: bytes %lld-%lld/%lld\r\nConnection: close\r\n\r\n",
                         range == NULL ? "200 OK" : "206 Partial Content", (long long)(len - at), (long long)at, (long long)len - 1, (long long)len);
                if (file != NULL && say(c.fd, a) == 0) {
                    send_all(c.fd, file + at, (at < some ? some : len) - at);
                }
            }
            av_free(file);
        } else if (strcmp(path, "/garbage") == 0) {
            say(c.fd, "\xff\xfe\r\n\r\n$$$$\r\nContent-Length: -5\r\n\r\nnothing at all");
        } else {
            int64_t len = g_film_len - from, some = len;
            int half = strcmp(path, "/half") == 0, stall = strcmp(path, "/stall") == 0;
            if (half || stall || strays) {
                some = len * 3 / 5;
            }
            snprintf(a, sizeof(a), "HTTP/1.1 %s\r\nContent-Type: video/mp2t\r\nAccept-Ranges: bytes\r\nContent-Length: %lld\r\nContent-Range: bytes %lld-%lld/%lld\r\nConnection: close\r\n\r\n",
                     range == NULL ? "200 OK" : "206 Partial Content", (long long)len, (long long)from, (long long)g_film_len - 1, (long long)g_film_len);
            if (say(c.fd, a) == 0 && send_all(c.fd, g_film + from, some) == 0 && stall) {
                hang(c.fd);
            }
            while (strays && !atomic_load(&g_strays) && !atomic_load(&g_stop)) {
                sleep_ms(2);
            }
        }
    }
    shutdown(c.fd, SHUT_WR);
    close(c.fd);
    return NULL;
}

static void *accept_all(void *arg) {
    int fd = *(int *)arg;
    struct pollfd p = {fd, POLLIN, 0};
    pthread_t t[1024];
    int n = 0;
    while (!atomic_load(&g_stop)) {
        if (poll(&p, 1, 20) <= 0) {
            continue;
        }
        client_t *c = malloc(sizeof(*c));
        CHECK(c != NULL && n < 1024);
        c->fd = accept(fd, NULL, NULL);
        CHECK(c->fd >= 0);
        atomic_fetch_add(&g_came, 1);
        CHECK(pthread_create(&t[n++], NULL, serve, c) == 0);
    }
    while (n > 0) {
        pthread_join(t[--n], NULL);
    }
    close(fd);
    return NULL;
}

#define HAS(s) pion_ffmpeg_has_protocol(s, (int64_t)strlen(s))
#define HAS_TLS (HAS("https") != 0)
#define HAS_RTSP (av_find_input_format("rtsp") != NULL) // our small build has neither this nor `tee`
#define HAS_TEE (av_guess_format("tee", NULL, NULL) != NULL)

static char g_url[8][256];
static const char *url(const char *scheme, const char *path) {
    static int next;
    char *s = g_url[next++ % 8];
    snprintf(s, 256, "%s://127.0.0.1:%d/%s", scheme, g_port, path);
    return s;
}

// ---------------------------------------------------------------------------------------------

static void test_reads(void) {
    int64_t end = 0;
    const char *const paths[] = {"film.ts", "again", "list.m3u8"};
    for (int i = 0; i < 3; i++) {
        int64_t r = open_url(url("http", paths[i]), "", "", 10000, 0);
        OPEN(r);
        EQ(read_all(r, &end), FRAMES);
        EQ(end, 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
    // Back to the middle.
    int64_t r = open_url(url("http", "film.ts"), "http\0", "", 10000, 0);
    EQ(r, PION_FFMPEG_E_NET_NOT_ALLOWED); // `tcp` is needed too, and named
    says((int32_t)r, "\"tcp\"");
    r = open_url(url("http", "film.ts"), "http,tcp", "user_agent=test\n", 0, 0);
    OPEN(r);
    EQ(pion_ffmpeg_reader_seek(r, 1000000), 0);
    int n = read_all(r, &end);
    CHECK(n == FRAMES / 2 || n == FRAMES / 2 + 1); // the sound starts a little earlier, and with it the clock
    EQ(end, 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    // Not for subtitles that are pictures: what reads those does not watch over a connection.
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    pair_t p = pair("", "");
    const char *film = url("http", "film.ts");
    r = pion_ffmpeg_reader_open_url(film, (int64_t)strlen(film), p.text, p.len, 10000, 0, cfg);
    OPEN(r);
    EQ(pion_ffmpeg_reader_bitmaps(r, -1, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_reader_close(r), 0);
}

static void refuse(int64_t got, int32_t code, const char *part) {
    EQ(got, code);
    says(code, part);
}

static void test_refused(void) {
    char p[512];
    // What is said wrongly touches no network.
    int before = atomic_load(&g_came);
    const char *film = url("http", "film.ts");
    refuse(open_url(film, "tcp", "", 10000, 0), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"http\"");
    EQ(open_url(film, "http,tcp,file", "", 10000, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(open_url(film, "http,tcp,", "", 10000, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(open_url(film, "http tcp", "", 10000, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(open_url(film, "ALL", "", 10000, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(open_url(film, "", "protocol_whitelist=file\n", 10000, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(open_url(film, "", "format_whitelist=mpegts\n", 10000, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(open_url(film, "", "", -1, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(open_url(film, "", "", 10000, 12345), PION_FFMPEG_E_BAD_HANDLE);
    const char *const paths[] = {"data:,x", "concat:a|b", "pipe:0", "subfile,,start,0,end,9,,:x", "nothing://x", "HTTP://x", ""};
    for (size_t i = 0; i < FF_ARRAY_ELEMS(paths); i++) {
        EQ(open_url(paths[i], "", "", 10000, 0), PION_FFMPEG_E_BAD_ARG);
    }
    refuse(open_url("crypto+http://x", "", "", 10000, 0), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"crypto\"");
    refuse(open_url("/etc/passwd", "", "", 10000, 0), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"file\"");
    refuse(open_url("file:/etc/passwd", "http,tcp", "", 10000, 0), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"file\"");
    EQ(atomic_load(&g_came), before);
    EQ(open_url(film, "", "no_such=1\n", 10000, 0), PION_FFMPEG_E_BAD_OPTION);
    // Each option has one place, and is told which.
    before = atomic_load(&g_came);
    refuse(open_url(film, "", "probesize=40000\n", 10000, 0), PION_FFMPEG_E_INPUT_OPTION, "probesize is not one of the network");
    static const char *const refused[][2] = {
        {"enable_drefs=1\nuse_absolute_path=1\n", "opens files"}, {"safe=0\n", "below the folder"}, {"seek2any=1\n", "keyframe"},
        {"seg_format_options=safe=0\n", "nobody checks"}, {"recursion_limit=9\n", "sets it itself"}, {"sub_name=x\n", "another file"},
        {"avioflags=direct\n", "reads the input itself"}, {"export_path_metadata=1\n", "writes the path"}, {"fdebug=ts\n", "log"},
        {"rtbufsize=100000\n", "capture"}, {"stride=9\n", "gap"}, {"ts_from_file=1\n", "framerate"},
    };
    for (size_t i = 0; i < FF_ARRAY_ELEMS(refused); i++) {
        refuse(open_url(film, "", refused[i][0], 10000, 0), PION_FFMPEG_E_INPUT_REFUSED, refused[i][1]);
    }
    refuse(open_as("|user_agent|x", film, "", "", 10000, 0), PION_FFMPEG_E_INPUT_REFUSED, "to the network of open_url");
    refuse(open_as("rtsp", film, "", "", 10000, 0), PION_FFMPEG_E_INPUT_REFUSED, "from the address");
    refuse(open_as("rawvideo", film, "", "", 10000, 0), PION_FFMPEG_E_INPUT_OPTION, "video_size");
    EQ(atomic_load(&g_came), before);
    refuse(open_as("|ignore_editlist|1", film, "", "", 10000, 0), PION_FFMPEG_E_INPUT_OPTION, "mpegts has no option");
    int whole = 0;
    int64_t end = 0, r = open_as("mpegts|scan_all_pmts|1", film, "", "user_agent=test\n", 10000, 0);
    OPEN(r);
    whole = read_all(r, &end);
    EQ(whole, FRAMES);
    EQ(end, 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    // Data without a header, whose length the server says: not whole, and whole.
    refuse(open_as("s16le|sample_rate|48000|channels|7", film, "", "", 10000, 0),
           g_film_len % 14 != 0 ? PION_FFMPEG_E_INPUT_CUT : 0, "bytes are left");

    // Where the server leads to is held to the same list.
    if (avformat_version() < AV_VERSION_INT(60, 0, 100)) { // these ask for HTTP by themselves, and do not say what it was
        EQ(open_url(url("http", "file"), "", "", 10000, 0), AVERROR(EINVAL));
        EQ(open_url(url("http", "other"), "", "", 10000, 0), AVERROR(EINVAL));
    } else {
        refuse(open_url(url("http", "file"), "", "", 10000, 0), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"file\"");
        refuse(open_url(url("http", "other"), "", "", 10000, 0), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"udp\"");
    }
    CHECK(open_url(url("http", "disk"), "", "", 10000, 0) < 0);
    // Some name what is underneath: "tls".
    refuse(open_url(url("http", "secure"), "", "", 10000, 0), PION_FFMPEG_E_NET_NOT_ALLOWED, "s\" is not on the list");
    refuse(open_url(url("http", "secure.m3u8"), "", "", 10000, 0), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"https\"");
    CHECK(open_url(url("http", "file.m3u8"), "", "", 10000, 0) < 0); // FFmpeg's own rule may come first

    // Files on the disk and in memory connect nowhere, whatever they name.
    before = atomic_load(&g_came);
    char list[1024], mpd[2048], other[600];
    snprintf(list, sizeof(list), "#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:2,\n%s\n#EXT-X-ENDLIST\n", url("http", "film.ts"));
    snprintf(mpd, sizeof(mpd),
             "<?xml version=\"1.0\"?>\n<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"static\" mediaPresentationDuration=\"PT2S\" minBufferTime=\"PT1S\" "
             "profiles=\"urn:mpeg:dash:profile:isoff-on-demand:2011\"><Period><AdaptationSet mimeType=\"video/mp4\"><Representation id=\"1\" bandwidth=\"1000\">"
             "<BaseURL>%s</BaseURL><SegmentList duration=\"2\"><SegmentURL media=\"%s\"/></SegmentList></Representation></AdaptationSet></Period></MPD>\n",
             url("http", ""), url("http", "film.ts"));
    const char *const texts[] = {list, mpd};
    const char *const names[] = {"x.m3u8", "x.mpd"};
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    for (int i = 0; i < 2; i++) {
        int unguarded = i == 1 && LIBAVFORMAT_VERSION_MAJOR < 62 && av_find_input_format("dash") != NULL;
        FILE *f = fopen(at(p, names[i]), "wb");
        CHECK(f != NULL && fputs(texts[i], f) >= 0 && fclose(f) == 0);
        int64_t got[2] = {pion_ffmpeg_reader_open_bytes((const uint8_t *)texts[i], (int64_t)strlen(texts[i]), cfg),
                          pion_ffmpeg_reader_open(p, (int64_t)strlen(p), cfg)};
        CHECK(got[0] < 0 && got[1] < 0);
        EQ(atomic_load(&g_came), before);
        if (unguarded) {
            refuse(got[0], PION_FFMPEG_E_DASH, "open_url");
            refuse(got[1], PION_FFMPEG_E_DASH, "open_url");
        }
        // The program may say that it is to connect. What it names has to be on the list all the same.
        if (i == 0 || av_find_input_format("dash") != NULL) {
            CHECK(open_url(p, "file", "", 10000, 0) < 0);
            CHECK(open_url(p, "http,tcp", "", 10000, 0) == PION_FFMPEG_E_NET_NOT_ALLOWED);
            EQ(atomic_load(&g_came), before);
            snprintf(other, sizeof(other), "file:%s", p);
            for (int k = 0; k < 2; k++) {
                int64_t end = 0, r = open_url(k == 0 ? p : other, HAS_TLS ? "file,http,https,tls,tcp" : "file,http,tcp",
                                              HAS_TLS ? "tls_verify=0\n" : "", 10000, 0);
                OPEN(r);
                EQ(read_all(r, &end), FRAMES);
                EQ(end, 0);
                EQ(pion_ffmpeg_reader_close(r), 0);
            }
            before = atomic_load(&g_came);
        }
        unlink(p);
    }
    EQ(open_url(url("http", "film.ts"), "http,tcp,file", "", 10000, 0), PION_FFMPEG_E_BAD_ARG); // no server gets at files
}

// A connection that breaks is made anew, and only then the server leads away: with what comes from there a reader finishes a
// picture or a block of sound, which it has to keep from the caller, and to free.
static void test_strays(void) {
    for (int kind = 1; kind <= 2; kind++) {
        atomic_store(&g_strays, 0);
        // It only goes forward, and is not looked at for long: opening has to be over before the connection breaks.
        int64_t r = open_kinds(kind, "mpegts|probesize|20000", url("http", "strays"), "",
                               "seekable=0\nreconnect=1\nreconnect_streamed=1\nreconnect_delay_max=0\n", 10000, 0);
        OPEN(r);
        atomic_store(&g_strays, 1);
        int came = 0;
        for (int again = 0; again < 4;) {
            uint8_t *out = NULL;
            int64_t n = pion_ffmpeg_reader_next(r, &out, (int64_t[9]){0});
            CHECK(n != 0 && (n > 0) == (out != NULL));
            if (n < 0 && avformat_version() >= AV_VERSION_INT(60, 0, 100)) { // before that FFmpeg does not go there
                refuse(n, PION_FFMPEG_E_NET_NOT_ALLOWED, "\"udp\"");
            }
            CHECK(again == 0 || n < 0);
            came += n > 0;
            again += n < 0;
            pion_ffmpeg_free(out);
        }
        CHECK(came > 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
    }
}

static void test_named(void) {
    EQ(HAS("http"), 1);
    EQ(HAS("tcp"), 1);
    EQ(HAS("rtsp"), HAS_RTSP);
    EQ(HAS("rtsps"), HAS_RTSP && HAS("tls"));
    if (!HAS("tls")) {
        EQ(HAS("rtmps"), 0);
        refuse(open_url("rtsps://127.0.0.1:1/x", "", "", 1000, 0), PION_FFMPEG_E_NET_NO_PROTOCOL, "TLS");
    }
    if (av_find_input_format("flv") == NULL && av_guess_format("flv", NULL, NULL) == NULL) {
        EQ(HAS("rtmp"), 0);
        EQ(HAS("rtmps"), 0);
        refuse(open_url("rtmp://127.0.0.1:1/x", "", "", 1000, 0), PION_FFMPEG_E_NET_NO_PROTOCOL, "FLV");
    }
    EQ(HAS("file"), 1);
    EQ(HAS("pipe"), 0); // none of these can be allowed
    EQ(HAS("nothing"), 0);
    EQ(HAS(""), 0);
    EQ(HAS("HTTP"), 0);
    if (!HAS("rist")) {
        int64_t r = open_url("rist://127.0.0.1:1", "", "", 1000, 0);
        refuse(r, PION_FFMPEG_E_NET_NO_PROTOCOL, "no protocol \"rist\"");
    }
    if (!HAS("https")) { // ours for Linux
        int64_t r = open_url("https://127.0.0.1:1/film.mp4", "", "", 1000, 0);
        refuse(r, PION_FFMPEG_E_NET_NO_PROTOCOL, "no protocol \"https\"");
#if defined(PION_FFMPEG_BUILD) && defined(__linux__) && !defined(__ANDROID__)
        refuse(r, PION_FFMPEG_E_NET_NO_PROTOCOL, "prebuilt = \"none\"");
#endif
    }
}

static void test_bad_servers(void) {
    int64_t end = 0;
    // The rest never comes: that is no end of the film.
    int64_t r = open_url(url("http", "half"), "", "", 10000, 0);
    OPEN(r);
    int n = read_all(r, &end);
    CHECK(n > 0 && n < FRAMES && end < 0);
    EQ(pion_ffmpeg_reader_next(r, &(uint8_t *){NULL}, (int64_t[9]){0}), end);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(open_url(url("http", "garbage"), "", "", 10000, 0) < 0);
    CHECK(open_url(url("http", "long"), "", "", 300, 0) < 0);
    CHECK(open_url(url("http", "nothing/there"), "", "timeout=1\nno=1\n", 300, 0) < 0);
    int dead = free_port();
    char u[64];
    snprintf(u, sizeof(u), "http://127.0.0.1:%d/x", dead);
    EQ(open_url(u, "", "", 10000, 0), AVERROR(ECONNREFUSED));

    if (!HAS_RTSP) {
        return;
    }
    const char *over_tcp = "rtsp_transport=tcp\n";
    r = open_url(url("rtsp", "good"), "", over_tcp, 1500, 0); // 'g': garbage
    CHECK(r < 0);
    CHECK(open_url(url("rtsp", "long"), "", over_tcp, 300, 0) < 0);
    r = open_url(url("rtsp", "breaks"), "", over_tcp, 5000, 0);
    OPEN(r);
    read_all(r, &end);
    EQ(pion_ffmpeg_reader_close(r), 0);
    r = open_url(url("rtsp", "ends"), "", over_tcp, 5000, 0);
    OPEN(r);
    int64_t samples = 0;
    for (;;) {
        uint8_t *p = NULL;
        end = pion_ffmpeg_reader_next(r, &p, (int64_t[9]){0});
        if (end <= 0) {
            break;
        }
        samples += end / 2;
        pion_ffmpeg_free(p);
    }
    EQ(samples, 100 * 160);
    EQ(pion_ffmpeg_reader_close(r), 0);
    refuse(open_url(url("rtsp", "ends"), "rtsp,rtp,udp", over_tcp, 5000, 0), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"tcp\"");
}

typedef struct {
    int64_t h;
    int kind; // 0 = cancel, 1 = close a reader, 2 = close a writer, 3 = close a remuxer, 4 = stop it, 5 = close an outlet,
              // 6 = close a transcoder, 7 = stop it
} later_t;

static atomic_llong g_ended_at; // when `ends` began, in ms

static void ends(const later_t *l) {
    int64_t t = now_ms();
    atomic_store(&g_ended_at, t);
    int32_t rc = l->kind == 0   ? pion_ffmpeg_cancel(l->h)
                 : l->kind == 1 ? pion_ffmpeg_reader_close(l->h)
                 : l->kind == 2 ? pion_ffmpeg_writer_close(l->h)
                 : l->kind == 3 ? pion_ffmpeg_remux_close(l->h)
                 : l->kind == 4 ? pion_ffmpeg_remux_stop(l->h)
                 : l->kind == 5 ? pion_ffmpeg_outlet_close(l->h)
                 : l->kind == 6 ? pion_ffmpeg_transcode_close(l->h)
                                : pion_ffmpeg_transcode_stop(l->h);
    EQ(rc, 0);
    CHECK(now_ms() - t < 5000);
}

static void *later(void *arg) {
    sleep_ms(120);
    ends(arg);
    return NULL;
}

typedef struct {
    later_t what;
    int after_ms;
} moment_t;

static void *at_a_moment(void *arg) {
    moment_t *m = arg;
    sleep_ms(m->after_ms);
    ends(&m->what);
    return NULL;
}

static void test_ends_waiting(void) {
    pthread_t t;
    int64_t end = 0;
    // Too late, at each stage.
    int64_t since = now_ms();
    refuse(open_url(url("http", "silent"), "", "", 200, 0), PION_FFMPEG_E_NET_TIMEOUT, "in time");
    CHECK(now_ms() - since >= 200 && now_ms() - since < 10000);
    char u[64];
    if (HAS_RTSP) {
        snprintf(u, sizeof(u), "rtsp://127.0.0.1:%d/x", free_port());
        since = now_ms();
        refuse(open_url(u, "", "rtsp_transport=tcp\nrtsp_flags=listen\n", 200, 0), PION_FFMPEG_E_NET_TIMEOUT, "in time");
        CHECK(now_ms() - since >= 200 && now_ms() - since < 10000);
    }
    int64_t r = 0;
    int limit = 400;
    do {
        r = open_as("|analyzeduration|100000|probesize|40000", url("http", "stall"), "", "seekable=0\n", limit, 0);
    } while (is_too_short(r, 0, 0, &limit));
    OPEN(r);
    since = now_ms();
    CHECK(read_all(r, &end) > 0);
    EQ(end, PION_FFMPEG_E_NET_TIMEOUT);
    CHECK(now_ms() - since >= limit - 50 && now_ms() - since < 20000);
    EQ(pion_ffmpeg_reader_next(r, &(uint8_t *){NULL}, (int64_t[9]){0}), PION_FFMPEG_E_NET_TIMEOUT); // and stays so
    EQ(pion_ffmpeg_reader_seek(r, 0), PION_FFMPEG_E_NET_TIMEOUT);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // Who closes says goodbye, also when the time of the last call is long over.
    if (HAS_RTSP) {
        limit = 300;
        do {
            r = open_url(url("rtsp", "still"), "", "rtsp_transport=tcp\n", limit, 0);
        } while (is_too_short(r, 0, 0, &limit));
        OPEN(r);
        sleep_ms(limit + 50);
        int before = atomic_load(&g_goodbyes); // one that did not open in time may have said it too
        EQ(pion_ffmpeg_reader_close(r), 0);
        for (int i = 0; i < 200 && atomic_load(&g_goodbyes) == before; i++) {
            sleep_ms(10);
        }
        EQ(atomic_load(&g_goodbyes), before + 1);
    }

    // Cancelled while it opens, without a limit; before it opens; and once it is open that does nothing any more.
    later_t l = {pion_ffmpeg_cancel_new(), 0};
    CHECK(l.h > 0);
    CHECK(pthread_create(&t, NULL, later, &l) == 0);
    refuse(open_url(url("http", "silent"), "", "", 0, l.h), PION_FFMPEG_E_NET_CANCELLED, "cancelled");
    pthread_join(t, NULL);
    EQ(open_url(url("http", "film.ts"), "", "", 0, l.h), PION_FFMPEG_E_NET_CANCELLED);
    EQ(write_url("http://127.0.0.1:1/x", "", "", 0, l.h, NAMES(TS)), PION_FFMPEG_E_NET_CANCELLED);
    EQ(pion_ffmpeg_cancel_close(l.h), 0);
    EQ(pion_ffmpeg_cancel_close(l.h), PION_FFMPEG_E_BAD_HANDLE);
    EQ(pion_ffmpeg_cancel(l.h), PION_FFMPEG_E_BAD_HANDLE);
    l.h = pion_ffmpeg_cancel_new();
    r = open_url(url("http", "film.ts"), "", "", 0, l.h);
    OPEN(r);
    EQ(pion_ffmpeg_cancel(l.h), 0);
    EQ(pion_ffmpeg_reader_close(l.h), PION_FFMPEG_E_BAD_HANDLE); // of another kind
    EQ(pion_ffmpeg_cancel_close(l.h), 0);
    EQ(read_all(r, &end), FRAMES);
    EQ(pion_ffmpeg_reader_close(r), 0);

    // `close` on another thread ends a read, and a write, that would wait for ever.
    r = open_as("|analyzeduration|100000|probesize|40000", url("http", "stall"), "", "seekable=0\n", 0, 0);
    OPEN(r);
    l = (later_t){r, 1};
    CHECK(pthread_create(&t, NULL, later, &l) == 0);
    read_all(r, &end);
    EQ(end, PION_FFMPEG_E_BAD_HANDLE);
    pthread_join(t, NULL);
    int port = 0, fd = listen_at(&port);
    snprintf(u, sizeof(u), "tcp://127.0.0.1:%d", port); // takes nothing beyond what the system keeps
    for (int kind = 0; kind < 2; kind++) {
        int64_t w = write_url(u, "", "send_buffer_size=4096\n", kind == 0 ? 250 : 0, 0, NAMES("nut\0\0rawvideo\0rgb24\0\0pcm_s16le\0"));
        OPEN(w);
        l = (later_t){w, 2};
        CHECK(kind == 0 || pthread_create(&t, NULL, later, &l) == 0);
        int32_t rc = 0;
        for (int i = 0; rc >= 0; i++) {
            CHECK(i < 100000);
            rc = put_frame(w, i);
        }
        EQ(rc, kind == 0 ? PION_FFMPEG_E_NET_TIMEOUT : PION_FFMPEG_E_BAD_HANDLE);
        if (kind == 0) {
            CHECK(put_frame(w, 0) < 0 && pion_ffmpeg_writer_finish(w) < 0);
            EQ(pion_ffmpeg_writer_close(w), 0);
        } else {
            pthread_join(t, NULL);
        }
    }
    close(fd);
}

typedef struct {
    const char *url, *protocols, *options;
    int pictures;
    int64_t end;
} taker_t;

static void *take(void *arg) {
    taker_t *t = arg;
    int64_t r = open_url(t->url, t->protocols, t->options, 20000, 0);
    if (r <= 0) {
        t->end = r;
        return NULL;
    }
    t->pictures = read_all(r, &t->end);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return NULL;
}

// Until the other side listens.
static int64_t write_soon(const char *url, const char *protocols, const char *options, const char *names, int64_t names_len) {
    int64_t w = 0;
    for (int i = 0; i < 400; i++) {
        w = write_url(url, protocols, options, 10000, 0, names, names_len);
        if (w != AVERROR(ECONNREFUSED) && w != PION_FFMPEG_E_OUTPUT) {
            break;
        }
        sleep_ms(25);
    }
    OPEN(w);
    return w;
}

// Gives the film to the first who comes, and is gone.
static void *serve_once(void *arg) {
    int fd = *(int *)arg, c = accept(fd, NULL, NULL);
    CHECK(c >= 0);
    close(fd);
    char q[2048];
    CHECK(recv(c, q, sizeof(q), 0) > 0);
    int n = snprintf(q, sizeof(q), "HTTP/1.1 200 OK\r\nAccept-Ranges: bytes\r\nContent-Length: %lld\r\n\r\n", (long long)g_film_len);
    CHECK(send(c, q, (size_t)n, 0) == n);
    for (int64_t at = 0; at < g_film_len;) {
        ssize_t k = send(c, g_film + at, (size_t)(g_film_len - at), 0);
        if (k <= 0) {
            break;
        }
        at += k;
    }
    while (recv(c, q, sizeof(q), 0) > 0) {
    }
    close(c);
    return NULL;
}

// A server that is gone when the reader goes back to it. FFmpeg calls that the end of the film.
// Some pictures may be missing then, but never without a word.
static void test_gone(void) {
    int port = 0, fd = listen_at(&port);
    char u[128];
    pthread_t t;
    snprintf(u, sizeof(u), "http://127.0.0.1:%d/film.ts", port);
    CHECK(pthread_create(&t, NULL, serve_once, &fd) == 0);
    int64_t r = open_url(u, "", "", 5000, 0), end = 0;
    OPEN(r);
    int seen = read_all(r, &end);
    EQ(end, seen == FRAMES ? 0 : AVERROR(ECONNREFUSED)); // FFmpeg 9.1 goes on with the connection it has
    EQ(pion_ffmpeg_reader_close(r), 0);
    pthread_join(t, NULL);
}

#define TEE NAMES("tee\0\0mpeg2video\0\0\0mp2\0")

static int pictures_in(const char *path) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    int64_t end = 0, r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    OPEN(r);
    int n = read_all(r, &end);
    EQ(end, 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return n;
}

// Writes to `tee` until a call fails or takes `slow_ms`; how many frames were written.
static int put_until(int64_t w, int32_t *rc, int slow_ms) {
    for (int i = 0;; i++) {
        CHECK(i < 100000);
        int64_t t = now_ms();
        *rc = put_frame(w, i);
        if (*rc < 0 || now_ms() - t >= slow_ms) {
            return i + (*rc >= 0);
        }
    }
}

// One output that fails ends them all, and the error names it, unless the caller allows that.
// What starts outputs in threads of its own, or reads the address once more, would connect to whom nobody allowed.
static void test_no_way_round(void) {
    if (!HAS_TEE) {
        return; // nor `fifo`
    }
    char p[512], path[1200], one[2000];
    int port = 0, fd = listen_at(&port);
#define QUEUED "use_fifo=1\nfifo_options=fifo_format=tee"
#define CODECS "\0mpeg2video\0\0\0mp2\0"
    snprintf(path, sizeof(path), "%s|[f=rtsp:rtsp_transport=tcp]rtsp://127.0.0.1:%d/x", at(p, "ok.ts"), port);
    EQ(write_file(path, NAMES("fifo\0fifo_format=tee" CODECS)), PION_FFMPEG_E_BAD_ARG);
    snprintf(path, sizeof(path), "%s\\|[f=rtsp:rtsp_transport=tcp]rtsp://127.0.0.1:%d/x", at(p, "ok.ts"), port);
    EQ(write_file(path, NAMES("tee\0" QUEUED CODECS)), PION_FFMPEG_E_BAD_ARG);
    EQ(write_url(path, "file", "", 5000, 0, NAMES("tee\0" QUEUED CODECS)), PION_FFMPEG_E_BAD_ARG);
    EQ(write_url(path, "file", QUEUED "\n", 5000, 0, TEE), PION_FFMPEG_E_BAD_ARG);
    snprintf(one, sizeof(one), "%s|[f=mpegts:use_fifo=1]%s", p, path);
    EQ(write_file(one, TEE), PION_FFMPEG_E_BAD_ARG);
    snprintf(one, sizeof(one), "%s|[f=mpegts:fifo_options=fifo_format=tee]%s", p, path);
    EQ(write_file(one, TEE), PION_FFMPEG_E_BAD_ARG);
    snprintf(one, sizeof(one), "rtsp://127.0.0.1:%d/x", port);
    EQ(write_file(one, NAMES("rtsp\0" CODECS)), PION_FFMPEG_E_BAD_ARG);
#undef QUEUED
#undef CODECS
    struct pollfd came = {fd, POLLIN, 0};
    EQ(poll(&came, 1, 100), 0);
    close(fd);
}

// `log` holds what this thread wrote to stderr since `hush`.
static int g_stderr = -1, g_log = -1;
static void hush(void) {
    char name[512];
    fflush(stderr);
    g_stderr = dup(2);
    g_log = open(at(name, "log"), O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(g_stderr >= 0 && g_log >= 0 && dup2(g_log, 2) == 2);
    unlink(name);
    pion_ffmpeg_set_log_level(16); // by itself nothing is printed
}

static void speak(char *log, size_t cap) {
    fflush(stderr);
    pion_ffmpeg_set_log_level(-8);
    CHECK(dup2(g_stderr, 2) == 2);
    close(g_stderr);
    ssize_t n = pread(g_log, log, cap - 1, 0);
    CHECK(n >= 0);
    log[n] = 0;
    close(g_log);
}

// No part of a name, a password or a key gets into the log, whatever characters are in it. In front of the `@` is always
// "me:", and each piece between the odd ones is one of `secrets`.
static void test_secrets(void) {
    static const char *const odd[] = {
        "me:hun'ter2", "me:hun\"ter2", "me:hun ter2", "me:hun|ter2", "me:hun<ter2>", "me:hun/ter2", "me:hun: ter2",
        "me:hun': ter2", "me:hun@ter2", "me:hun://ter2", "me:hun, ter2",
    };
    static const char *const secrets[] = {"hun", "ter2", "s3cr", "3tkey", "5pace", "t0ken"};
    char u[256], both[600], text[8192];
    int dead = free_port();
    int ways = HAS_TEE ? 2 : 1; // slim sends RTMP directly but has no tee muxer.
    for (size_t i = 0; i < FF_ARRAY_ELEMS(odd) && g_flv != NULL; i++) {
        for (int k = 0; k < ways; k++) {
            snprintf(u, sizeof(u), "rtmp://%s@127.0.0.1:%d/live/s3cr'3tkey 5pace?k=t0ken", odd[i], dead);
            char *b = both + snprintf(both, sizeof(both), "[f=flv]");
            for (const char *p = u; *p != 0; p++) { // for `tee`
                if (strchr("'\\| ", *p) != NULL) {
                    *b++ = '\\';
                }
                *b++ = *p;
            }
            *b = 0;
            hush();
            int64_t rc = k == 0 ? write_url(u, "", "", 5000, 0, NAMES(FLV)) : write_url(both, "", "", 5000, 0, TEE);
            speak(text, sizeof(text));
            CHECK(rc < 0);
            char why[256];
            pion_ffmpeg_strerror((int32_t)rc, why, sizeof(why));
            CHECK(k == 0 || strstr(text, "Slave") != NULL);
            for (size_t n = 0; n < FF_ARRAY_ELEMS(secrets); n++) {
                if (strstr(text, secrets[n]) != NULL || strstr(why, secrets[n]) != NULL) {
                    fprintf(stderr, "%s: %s\n%s\n", both, text, why);
                }
                CHECK(strstr(text, secrets[n]) == NULL);
                CHECK(strstr(why, secrets[n]) == NULL);
            }
        }
    }
}

static void test_tee(void) {
    if (!HAS_TEE) {
        printf("skipped: tee, not in this build\n");
        return;
    }
    char p[512], both[1200], part[256];
    int dead = free_port(), port = 0, fd = listen_at(&port);
    const char *file = at(p, "a\\|b.ts"); // `|` and quotes stay what they were
    // When it is opened.
    snprintf(both, sizeof(both), "[f=mpegts]%s|'[f=mpegts]tcp://127.0.0.1:%d'", file, dead);
    snprintf(part, sizeof(part), "output 2 of 2 (tcp://127.0.0.1:%d) failed: Connection refused", dead);
    refuse(write_url(both, "tcp,file", "", 5000, 0, TEE), PION_FFMPEG_E_OUTPUT, part);
    snprintf(both, sizeof(both), "%s|[f=mpegts:onfail=ignore]tcp://127.0.0.1:%d", file, dead);
    int64_t w = write_url(both, "tcp,file", "", 5000, 0, TEE);
    OPEN(w);
    put_film(w);
    EQ(pion_ffmpeg_writer_close(w), 0);
    char whole[512];
    EQ(pictures_in(at(whole, "a|b.ts")), FRAMES);
    // The last one that is left cannot be ignored.
    snprintf(both, sizeof(both), "[f=mpegts:onfail=ignore]tcp://127.0.0.1:%d|[f=mpegts:onfail=ignore]tcp://127.0.0.1:%d/x", dead, dead);
    snprintf(part, sizeof(part), "output 2 of 2 (tcp://127.0.0.1:%d/...) failed", dead);
    refuse(write_url(both, "", "", 5000, 0, TEE), PION_FFMPEG_E_OUTPUT, part);
    // Two files. The path is one until the first `|`, so that the first has no options.
    char no[512], other[512];
    snprintf(both, sizeof(both), "%s|[f=mpegts]%s", at(other, "other.ts"), at(no, "none/x.ts"));
    refuse(write_file(both, TEE), PION_FFMPEG_E_OUTPUT, "none/x.ts) failed: No such file");
    unlink(other);

    // Neither the error nor the log gives away what else is in an address.
    char text[4096];
    if (g_flv != NULL) {
        hush();
        snprintf(both, sizeof(both), "[f=mpegts]%s|[f=flv]rtmp://me:hunter2@127.0.0.1:%d/live/s3cret?k=t0ken", file, dead);
        int64_t rc = write_url(both, "tcp,file,rtmp", "", 5000, 0, TEE);
        int64_t alone = write_url("rtmp://me:hun/ter2@127.0.0.1/live/s3cret", "", "", 5000, 0, NAMES(FLV));
        speak(text, sizeof(text));
        snprintf(part, sizeof(part), "output 2 of 2 (rtmp://127.0.0.1:%d/...) failed: ", dead);
        refuse(rc, PION_FFMPEG_E_OUTPUT, part);
        CHECK(alone < 0);
        CHECK(strstr(text, "Slave") != NULL);
        static const char *const secrets[] = {"hun", "ter2", "s3cret", "t0ken"};
        for (size_t i = 0; i < FF_ARRAY_ELEMS(secrets); i++) {
            CHECK(strstr(text, secrets[i]) == NULL);
        }
    }

    EQ(write_url("[f=tee]tcp://127.0.0.1:1", "", "", 5000, 0, TEE), PION_FFMPEG_E_BAD_ARG);
    EQ(write_url("[f=rtsp]tcp://127.0.0.1:1", "", "", 5000, 0, TEE), PION_FFMPEG_E_BAD_ARG);
    EQ(write_url("[f=dash:single_file=1]http://127.0.0.1:1/d.mpd", "", "", 5000, 0, TEE), PION_FFMPEG_E_BAD_ARG);
    if (LIBAVFORMAT_VERSION_MAJOR < 63 && HAS("https")) { // as without `tee`
        int64_t w0 = write_url("https://127.0.0.1:1/d.mpd", "", "tls_verify=0\n", 5000, 0, NAMES("dash\0\0mpeg4\0\0\0" AAC));
        EQ(w0, PION_FFMPEG_E_NET_UNGUARDED);
        EQ(write_url("[f=dash]https://127.0.0.1:1/d.mpd", "", "tls_verify=0\n", 5000, 0, TEE), PION_FFMPEG_E_NET_UNGUARDED);
    }

    // Cancelled is not failed.
    int64_t c0 = pion_ffmpeg_cancel_new();
    EQ(pion_ffmpeg_cancel(c0), 0);
    snprintf(both, sizeof(both), "%s|[f=mpegts:onfail=ignore]tcp://127.0.0.1:%d", file, dead);
    EQ(write_url(both, "tcp,file", "", 5000, c0, TEE), PION_FFMPEG_E_NET_CANCELLED);
    EQ(pion_ffmpeg_cancel_close(c0), 0);
    if (g_flv != NULL) { // while one of them waits for a server that says nothing
        later_t l = {pion_ffmpeg_cancel_new(), 0};
        pthread_t t;
        CHECK(pthread_create(&t, NULL, later, &l) == 0);
        snprintf(both, sizeof(both), "[f=mpegts]%s|[f=flv]rtmp://127.0.0.1:%d/live/x", file, port);
        refuse(write_url(both, "tcp,file,rtmp", "", 0, l.h, TEE), PION_FFMPEG_E_NET_CANCELLED, "cancelled");
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_cancel_close(l.h), 0);
        int silent = accept(fd, NULL, NULL);
        CHECK(silent >= 0);
        close(silent);
    }
#if defined(__linux__)
    // A full disk.
    for (int ignored = 0; ignored < 2; ignored++) {
        snprintf(both, sizeof(both), "[f=mpegts%s]/dev/full|[f=mpegts]%s", ignored ? ":onfail=ignore" : "", file);
        w = write_url(both, "file", "", 5000, 0, TEE);
        int32_t full = w < 0 ? (int32_t)w : 0;
        for (int i = 0; i < FRAMES && full >= 0; i++) {
            full = put_frame(w, i);
        }
        full = full < 0 ? full : pion_ffmpeg_writer_finish(w);
        if (ignored) {
            EQ(full, 0);
        } else {
            refuse(full, PION_FFMPEG_E_OUTPUT, "output 1 of 2 (/dev/full) failed: No space left");
        }
        if (w > 0) {
            EQ(pion_ffmpeg_writer_close(w), 0);
        }
    }
    EQ(pictures_in(whole), FRAMES);
#endif

    // While it is written to: it goes away, or it takes nothing any more.
    for (int slow = 0; slow < 2; slow++) {
        for (int ignored = 0; ignored < 2; ignored++) {
            unlink(whole);
            snprintf(both, sizeof(both), "[f=mpegts%s:send_buffer_size=4096]tcp://127.0.0.1:%d|[f=mpegts]%s",
                     ignored ? ":onfail=ignore" : "", port, file);
            w = write_url(both, "tcp,file", "", 300, 0, TEE);
            OPEN(w);
            int c = accept(fd, NULL, NULL);
            CHECK(c >= 0);
            if (!slow) {
                close(c);
            }
            int32_t said = 0;
            int n = 0;
            if (ignored && !slow) {
                for (; n < 60 && said >= 0; n++) {
                    said = put_frame(w, n);
                }
            } else {
                n = put_until(w, &said, ignored ? 250 : 5000);
            }
            if (ignored) {
                EQ(said < 0 ? said : 0, 0);
                for (int i = 0; i < 10; i++, n++) {
                    CHECK(put_frame(w, n) >= 0);
                }
                EQ(pion_ffmpeg_writer_finish(w), 0);
                EQ(pion_ffmpeg_writer_close(w), 0);
                EQ(pictures_in(whole), n);
            } else {
                snprintf(part, sizeof(part), "output 1 of 2 (tcp://127.0.0.1:%d) failed: %s", port, slow ? "the other side did not" : "");
                refuse(said, PION_FFMPEG_E_OUTPUT, part);
                EQ(put_frame(w, n), PION_FFMPEG_E_STATE);
                EQ(pion_ffmpeg_writer_finish(w), PION_FFMPEG_E_STATE);
                EQ(pion_ffmpeg_writer_close(w), 0);
                CHECK(pictures_in(whole) > 0); // what FFmpeg logs in this thread now is no business of that writer
            }
            if (slow) {
                close(c);
            }
        }
    }
    unlink(whole);
    close(fd);
}

typedef struct {
    int64_t h, end;
    int wait_ms;
} race_t;

static void *race_read(void *arg) {
    race_t *x = arg;
    read_all(x->h, &x->end);
    return NULL;
}
static void *race_cancel(void *arg) {
    race_t *x = arg;
    sleep_ms(x->wait_ms);
    EQ(pion_ffmpeg_cancel(x->h), 0);
    return NULL;
}

// One thread uses what another one closes or cancels, and the place in the table is taken again at once.
static void test_races(void) {
    for (int i = 0; i < 60; i++) {
        if (!has_try(i / 6)) {
            continue;
        }
        pthread_t t, u;
        race_t x = {open_url(url("http", "film.ts"), "", "", 5000, 0), 0, 0};
        OPEN(x.h);
        CHECK(pthread_create(&t, NULL, race_read, &x) == 0);
        sleep_ms(i % 6);
        EQ(pion_ffmpeg_reader_close(x.h), 0);
        race_t y = {pion_ffmpeg_cancel_new(), 0, i % 6};
        CHECK(y.h > 0);
        CHECK(pthread_create(&u, NULL, race_cancel, &y) == 0);
        int64_t r = open_url(url("http", "film.ts"), "", "", 5000, y.h);
        CHECK(r > 0 || r == PION_FFMPEG_E_NET_CANCELLED);
        pthread_join(t, NULL);
        CHECK(x.end == 0 || x.end == PION_FFMPEG_E_BAD_HANDLE);
        pthread_join(u, NULL);
        EQ(pion_ffmpeg_cancel_close(y.h), 0);
        if (r > 0) { // what was opened is not cancelled any more
            int64_t end = 0;
            EQ(read_all(r, &end), FRAMES);
            EQ(end, 0);
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
    }
}

static void test_pushes(void) {
    pthread_t t;
    char u[128], l[160], p[512], both[1200];
    int64_t w;
    taker_t x = {u, "", "listen=1\n", 0, 0};
    if (g_flv != NULL) {
        snprintf(u, sizeof(u), "rtmp://127.0.0.1:%d/live/key", free_port());
        CHECK(pthread_create(&t, NULL, take, &x) == 0);
        w = write_soon(u, "", "", NAMES(FLV));
        put_film(w);
        EQ(pion_ffmpeg_writer_close(w), 0);
        pthread_join(t, NULL);
        EQ(x.end, AVERROR(EIO)); // FFmpeg passes over the goodbye of whoever publishes to it
        EQ(x.pictures, FRAMES);
    }

    // The one who listens goes away.
    snprintf(u, sizeof(u), "tcp://127.0.0.1:%d", free_port());
    snprintf(l, sizeof(l), "%s?listen", u);
    x = (taker_t){l, "", "", 0, 0};
    CHECK(pthread_create(&t, NULL, take, &x) == 0);
    w = write_soon(u, "", "", NAMES(TS));
    put_film(w);
    EQ(pion_ffmpeg_writer_close(w), 0);
    pthread_join(t, NULL);
    EQ(x.end, 0);
    EQ(x.pictures, FRAMES);
    int port = 0, fd = listen_at(&port);
    snprintf(u, sizeof(u), "tcp://127.0.0.1:%d", port);
    w = write_url(u, "", "", 5000, 0, NAMES(TS));
    OPEN(w);
    int c = accept(fd, NULL, NULL);
    CHECK(c >= 0);
    close(c);
    int32_t rc = 0;
    for (int i = 0; i < 100000 && rc >= 0; i++) {
        rc = put_frame(w, i);
    }
    CHECK(rc < 0 && rc != PION_FFMPEG_E_NET_TIMEOUT);
    EQ(pion_ffmpeg_writer_close(w), 0);
    close(fd);

    // Two at once: a server and a file, but only where both may be.
    int before = atomic_load(&g_came);
    if (HAS_TEE) {
        snprintf(u, sizeof(u), "tcp://127.0.0.1:%d", free_port());
        snprintf(l, sizeof(l), "%s?listen", u);
        x = (taker_t){l, "", "", 0, 0};
        snprintf(both, sizeof(both), "[f=mpegts]%s|[f=mpegts]%s", u, at(p, "copy.ts"));
        refuse(write_url(both, "tcp", "", 5000, 0, TEE), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"file\"");
        refuse(write_url(both, "", "", 5000, 0, TEE), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"file\"");
        CHECK(access(p, F_OK) != 0);
        CHECK(pthread_create(&t, NULL, take, &x) == 0);
        w = write_soon(both, "tcp,file", "", TEE);
        put_film(w);
        EQ(pion_ffmpeg_writer_close(w), 0);
        pthread_join(t, NULL);
        EQ(x.pictures, FRAMES);
        snprintf(both, sizeof(both), "[f=mpegts]%s|[f=mpegts:onfail=ignore]tcp://127.0.0.1:%d", at(p, "copy.ts"), g_port);
        refuse(write_file(both, TEE), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"tcp\"");
        unlink(p);
    }
    // A file is a file: what else its format would open has to be one too.
    char names[512];
    int n = snprintf(names, sizeof(names), "hls%chls_segment_filename=http://127.0.0.1:%d/s%%d.ts%cmpeg2video%c%c%cmp2%c", 0, g_port, 0, 0, 0, 0, 0);
    w = write_file(at(p, "x.m3u8"), names, n + 1);
    OPEN(w); // HLS opens a segment once it is whole
    rc = 0;
    for (int i = 0; i < FRAMES && rc >= 0; i++) {
        rc = put_frame(w, i);
    }
    rc = rc < 0 ? rc : pion_ffmpeg_writer_finish(w);
    refuse(rc, PION_FFMPEG_E_NET_NOT_ALLOWED, "\"http\"");
    EQ(pion_ffmpeg_writer_close(w), 0);
    EQ(atomic_load(&g_came), before);
    unlink(p);

    if (!HAS("rtmp") || av_guess_format("flv", NULL, NULL) == NULL) {
        refuse(write_url("rtmp://127.0.0.1:1/x", "", "", 1000, 0, NAMES(FLV)), PION_FFMPEG_E_NET_NO_PROTOCOL, "no protocol \"rtmp\"");
    } else if (g_flv != NULL) {
        EQ(write_url("rtmp://127.0.0.1:1/x", "", "no_such=1\n", 1000, 0, NAMES(FLV)), AVERROR(ECONNREFUSED));
    }
    EQ(write_url("http://127.0.0.1:1/x.ts", "", "protocol_whitelist=file\n", 1000, 0, NAMES(TS)), PION_FFMPEG_E_BAD_ARG);
}

// Both ends of RTSP are FFmpeg's here.
static void test_rtsp_push(void) {
    if (!HAS_RTSP) {
        printf("skipped: RTSP, not in this build\n");
        return;
    }
    pthread_t t;
    char u[128];
    snprintf(u, sizeof(u), "rtsp://127.0.0.1:%d/x", free_port());
    taker_t x = {u, "", "rtsp_flags=listen\n", 0, 0};
    CHECK(pthread_create(&t, NULL, take, &x) == 0);
    int64_t w = write_soon(u, "", "rtsp_transport=tcp\n", NAMES("\0\0mpeg4\0\0\0" AAC));
    put_film(w);
    EQ(pion_ffmpeg_writer_close(w), 0);
    pthread_join(t, NULL);
    CHECK(x.pictures >= FRAMES - 2);
}

// ---------------------------------------------------------------------------------------------
// TLS
// ---------------------------------------------------------------------------------------------

// Made for this test, for "localhost" and "other.example", by an authority of its own; valid for 100 years.
static const char AUTHORITY[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBijCCAS+gAwIBAgIUDWg/h5U96p0iELatHkjXH3yI7CMwCgYIKoZIzj0EAwIw\n"
    "GTEXMBUGA1UEAwwOVGVzdCBhdXRob3JpdHkwIBcNMjYxMjI1MTY0MjQyWhgPMjEy\n"
    "NjEyMDExNjQyNDJaMBkxFzAVBgNVBAMMDlRlc3QgYXV0aG9yaXR5MFkwEwYHKoZI\n"
    "zj0CAQYIKoZIzj0DAQcDQgAEmWUi8SBS5+ONg6FyJj0JSb1aIQBen97lMDXD9l1O\n"
    "bE71+wVhubhVWc2nM7dnxkFTcJ6EEACABbPo2nyUaK/YMKNTMFEwHQYDVR0OBBYE\n"
    "FL0ECEQhnJrP9Velqtm2Jy46dfyFMB8GA1UdIwQYMBaAFL0ECEQhnJrP9Velqtm2\n"
    "Jy46dfyFMA8GA1UdEwEB/wQFMAMBAf8wCgYIKoZIzj0EAwIDSQAwRgIhANIpasaz\n"
    "vFK6KYa3NrUmI4ywNX/gHdUo/O7sJgVZnM8VAiEA67m9hG1uFH1zblwrqMuCbTLT\n"
    "5atdkupJvvZQC4jmoNE=\n"
    "-----END CERTIFICATE-----\n";
static const char FOR_LOCALHOST[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBnjCCAUSgAwIBAgIUdkqm4BlOIDkdCPKjwTpBob1RBj4wCgYIKoZIzj0EAwIw\n"
    "GTEXMBUGA1UEAwwOVGVzdCBhdXRob3JpdHkwIBcNMjYxMjI1MTY0MjQyWhgPMjEy\n"
    "NjEyMDExNjQyNDJaMBQxEjAQBgNVBAMMCWxvY2FsaG9zdDBZMBMGByqGSM49AgEG\n"
    "CCqGSM49AwEHA0IABFdzx+/t375OFggJpkID35BwQoNg9S2gyPEClMJy0rmUQI1O\n"
    "tClo+bSD63BoQ7YOX+gCa8HGQTfRtAY4zDlm6SSjbTBrMBQGA1UdEQQNMAuCCWxv\n"
    "Y2FsaG9zdDATBgNVHSUEDDAKBggrBgEFBQcDATAdBgNVHQ4EFgQUHD9T8XIaE9eW\n"
    "OZSY2D9V6+/Rr6AwHwYDVR0jBBgwFoAUvQQIRCGcms/1V6Wq2bYnLjp1/IUwCgYI\n"
    "KoZIzj0EAwIDSAAwRQIhANP6VQCT2MPVaUDGqLnLXTmtWtlxDNUNUNVqQ1aHl9Lc\n"
    "AiAzrK5OgvgEqYVSt8BcV4Q1FEKkhjuCHgKTHnkFOfHXhw==\n"
    "-----END CERTIFICATE-----\n";
static const char FOR_ANOTHER[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBpTCCAUygAwIBAgIUdkqm4BlOIDkdCPKjwTpBob1RBj8wCgYIKoZIzj0EAwIw\n"
    "GTEXMBUGA1UEAwwOVGVzdCBhdXRob3JpdHkwIBcNMjYxMjI1MTY0MjQyWhgPMjEy\n"
    "NjEyMDExNjQyNDJaMBgxFjAUBgNVBAMMDW90aGVyLmV4YW1wbGUwWTATBgcqhkjO\n"
    "PQIBBggqhkjOPQMBBwNCAARXc8fv7d++ThYICaZCA9+QcEKDYPUtoMjxApTCctK5\n"
    "lECNTrQpaPm0g+twaEO2Dl/oAmvBxkE30bQGOMw5Zukko3EwbzAYBgNVHREEETAP\n"
    "gg1vdGhlci5leGFtcGxlMBMGA1UdJQQMMAoGCCsGAQUFBwMBMB0GA1UdDgQWBBQc\n"
    "P1PxchoT15Y5lJjYP1Xr79GvoDAfBgNVHSMEGDAWgBS9BAhEIZyaz/VXparZticu\n"
    "OnX8hTAKBggqhkjOPQQDAgNHADBEAiBBB9ENMq+D8cn8KEYgUoFjj/uIXUAdxZk9\n"
    "/Y77YrxdRgIgLgLywvCC1ysBIshYCcSqFtJMQihgQ85nVKZ1GAG8ij8=\n"
    "-----END CERTIFICATE-----\n";
static const char KEY[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgxwbazWUuugD4QMeu\n"
    "1Z9S6TyWG6JBGLs5jAA3rK3AkvShRANCAARXc8fv7d++ThYICaZCA9+QcEKDYPUt\n"
    "oMjxApTCctK5lECNTrQpaPm0g+twaEO2Dl/oAmvBxkE30bQGOMw5Zukk\n"
    "-----END PRIVATE KEY-----\n";

static void put_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fputs(text, f) >= 0 && fclose(f) == 0);
}

typedef struct {
    char url[128];
    const char *cert, *key;
    const char *to; // where it sends whoever comes
    int port;
} secure_t;

// One client: gets the film, or is sent on.
static void *serve_tls(void *arg) {
    secure_t *s = arg;
    AVDictionary *o = NULL;
    AVIOContext *pb = NULL;
    av_dict_set(&o, "listen", "1", 0);
    av_dict_set(&o, "tls_verify", "0", 0); // FFmpeg 9.1 would ask the client for a certificate
    av_dict_set(&o, "cert_file", s->cert, 0);
    av_dict_set(&o, "key_file", s->key, 0);
    int rc;
    do { // `wait_for` may have the port just now
        AVDictionary *once = NULL;
        CHECK(av_dict_copy(&once, o, 0) >= 0);
        rc = avio_open2(&pb, s->url, AVIO_FLAG_READ_WRITE, NULL, &once);
        av_dict_free(&once);
    } while (rc == AVERROR(EADDRINUSE));
    av_dict_free(&o);
    if (rc < 0) {
        return NULL; // the client did not like the certificate
    }
    pb->direct = 1;
    char q[2048];
    size_t n = 0;
    while (n + 1 < sizeof(q) && avio_read_partial(pb, (unsigned char *)q + n, 1) == 1) {
        q[++n] = 0;
        if (n >= 4 && memcmp(q + n - 4, "\r\n\r\n", 4) == 0) {
            if (s->to != NULL) {
                avio_printf(pb, "HTTP/1.1 302 Found\r\nLocation: %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", s->to);
            } else {
                avio_printf(pb, "HTTP/1.1 200 OK\r\nContent-Length: %lld\r\nConnection: close\r\n\r\n", (long long)g_film_len);
                avio_write(pb, g_film, (int)g_film_len);
            }
            avio_flush(pb);
            break;
        }
    }
    avio_close(pb);
    return NULL;
}

// Whether the port is taken: then somebody listens. Asking by connecting would be a client.
static void wait_for(int port) {
    for (int i = 0; i < 400; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons((uint16_t)port)};
        int taken = bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0;
        close(fd);
        if (taken) {
            sleep_ms(20); // between `bind` and `listen`
            return;
        }
        sleep_ms(10);
    }
    CHECK(!"nobody listens");
}

static int64_t open_secure(secure_t *s, const char *cert, const char *to, const char *protocols, const char *options) {
    char u[128];
    pthread_t t;
    s->port = free_port();
    s->cert = cert;
    s->to = to;
    snprintf(s->url, sizeof(s->url), "tls://127.0.0.1:%d", s->port);
    CHECK(pthread_create(&t, NULL, serve_tls, s) == 0);
    wait_for(s->port);
    snprintf(u, sizeof(u), "https://localhost:%d/film.ts", s->port);
    int64_t r = open_url(u, protocols, options, 20000, 0), end = 0;
    if (r > 0) {
        int seen = read_all(r, &end);
        if (strstr(options, "seekable=0") != NULL) {
            EQ(seen, FRAMES);
            EQ(end, 0);
        } else { // nobody is there any more once it looked at the end of the film, but that is not where it is over
            CHECK(seen == FRAMES ? end == 0 : end == AVERROR(ECONNREFUSED));
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        r = 1;
    }
    pthread_join(t, NULL);
    return r;
}

#ifdef __APPLE__
// Certificates like those above, but with an RSA key as "RSA PRIVATE KEY", the one kind that SecureTransport took for a
// server, and for less than the 825 days that Apple allows.
static void make_certificates(const char *ca, const char *good, const char *other, const char *key) {
    char dir[512], run[4096];
    CHECK(mkdir(at(dir, "certificates"), 0700) == 0);
    snprintf(run, sizeof(run),
             "set -e; d='%s'; o=/usr/bin/openssl; exec 2>\"$d/log\"; $o ecparam -name prime256v1 -genkey -noout -out \"$d/ca.key\"; $o genrsa -out '%s' 2048; "
             "$o req -x509 -new -key \"$d/ca.key\" -subj '/CN=Test authority' -days 300 -out '%s'; "
             "one() { $o req -new -key '%s' -subj \"/CN=$1\" -out \"$d/csr\"; "
             "printf 'subjectAltName=DNS:%%s\\nextendedKeyUsage=serverAuth\\n' $1 >\"$d/ext\"; "
             "$o x509 -req -in \"$d/csr\" -CA '%s' -CAkey \"$d/ca.key\" -set_serial $3 -days 300 -sha256 -extfile \"$d/ext\" -out \"$2\"; }; "
             "one localhost '%s' 2; one other.example '%s' 3; rm -r \"$d\"",
             dir, key, ca, key, ca, good, other);
    EQ(system(run), 0);
}
#endif

static void test_tls(void) {
    if (!HAS("https") || !HAS("tls")) {
        printf("tls: skipped, this FFmpeg has none\n");
        return;
    }
    char ca[512], good[512], other[512], key[512], with[1024];
    put_text(at(ca, "ca.pem"), AUTHORITY);
    put_text(at(good, "good.pem"), FOR_LOCALHOST);
    put_text(at(other, "other.pem"), FOR_ANOTHER);
    put_text(at(key, "key.pem"), KEY);
#ifdef __APPLE__
    make_certificates(ca, good, other, key);
#endif
    snprintf(with, sizeof(with), "ca_file=%s\nseekable=0\n", ca);
    secure_t s = {.key = key};
    const char *built = avformat_configuration();
    if (HAS_RTSP && avformat_version() < AV_VERSION_INT(62, 0, 100)) {
        refuse(open_url("rtsps://localhost:1/x", "", "", 1000, 0), PION_FFMPEG_E_NET_UNVERIFIED, "rtsps");
    }
    EQ(open_url("https://localhost:1/x", "", "tls_verify=no\n", 1000, 0), PION_FFMPEG_E_BAD_ARG);
    if (strstr(built, "--enable-openssl") != NULL && avformat_version() < AV_VERSION_INT(62, 0, 100)) {
        refuse(open_url("https://localhost:1/x", "", "", 1000, 0), PION_FFMPEG_E_NET_UNVERIFIED, "tls_verify=0");
        refuse(open_url("https://localhost:1/x", "", with, 1000, 0), PION_FFMPEG_E_NET_UNVERIFIED, "tls_verify=0");
        printf("tls: this FFmpeg cannot check certificates, and says so\n");
    } else {
        EQ(open_secure(&s, good, NULL, "", with), 1);
        snprintf(with, sizeof(with), "ca_file=%s\n", ca);
        EQ(open_secure(&s, good, NULL, "", with), 1);
        snprintf(with, sizeof(with), "ca_file=%s\nseekable=0\n", ca);
        CHECK(open_secure(&s, good, NULL, "", "") < 0);     // nobody knows who signed it
        CHECK(open_secure(&s, other, NULL, "", with) < 0);  // it is somebody else's
        // Sent on to a server without encryption.
        char list[256];
        refuse(open_secure(&s, good, url("http", "film.ts"), "", with), PION_FFMPEG_E_NET_NOT_ALLOWED, "\"http\"");
        snprintf(list, sizeof(list), "https,http,tls,tcp");
        EQ(open_secure(&s, good, url("http", "film.ts"), list, with), 1);
    }
    EQ(open_secure(&s, other, NULL, "", "tls_verify=0\nseekable=0\n"), 1);
    unlink(ca);
    unlink(good);
    unlink(other);
    unlink(key);
}

// ---------------------------------------------------------------------------------------------
// Copied from an address, into a file and into an outlet
// ---------------------------------------------------------------------------------------------

static int64_t copy_to(const char *path) {
    int64_t m = pion_ffmpeg_remux_open(path, (int64_t)strlen(path), "", 0, PION_FFMPEG_COPY_ALL, NULL, 0, 0);
    OPEN(m);
    return m;
}

static int32_t copy_from(int64_t m, const char *from, const char *protocols, const char *options, int timeout_ms, int64_t cancel) {
    pair_t p = pair(protocols, options);
    return pion_ffmpeg_remux_add_url(m, from, (int64_t)strlen(from), p.text, p.len, timeout_ms, cancel);
}

static int32_t copy_rest(int64_t m, int64_t *info) {
    int32_t rc = 1;
    while (rc == 1) {
        rc = pion_ffmpeg_remux_step(m, 1000, info);
    }
    return rc;
}

static int32_t copy_all(int64_t m, int64_t *info) {
    int32_t rc = pion_ffmpeg_remux_start(m);
    return rc == 0 ? copy_rest(m, info) : rc;
}

// Copies until the output is longer than `us`, for which the server has given enough: however slow the machine is, whoever
// stops the copy from then on has something to keep.
static void copy_until(int64_t m, int64_t us) {
    int64_t info[3] = {0};
    EQ(pion_ffmpeg_remux_start(m), 0);
    while (info[0] <= us) {
        EQ(pion_ffmpeg_remux_step(m, 0, info), 1);
    }
}

// Pictures from `*first` on, each the next one of the film, and in its place.
static int in_order(int64_t r, int *first) {
    OPEN(r);
    int n = 0;
    int64_t rc, last = 0;
    uint8_t *p = NULL;
    int64_t info[9];
    while ((rc = pion_ffmpeg_reader_next(r, &p, info)) > 0) {
        if (rc == W * H * 4) {
            int i = (p[4 * (W * H / 2 + W / 2)] - 20 + 2) / 4;
            *first = n == 0 ? i : *first;
            EQ(i, *first + n);
            CHECK(n == 0 ? info[1] < 60000 : info[1] - last > 38000 && info[1] - last < 42000); // nothing hides the first one
            last = info[1];
            n++;
        }
        pion_ffmpeg_free(p);
    }
    EQ(rc, 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    return n;
}

// The packets of a film as they lie in it, by stream: 0 the pictures, 1 the sound.
typedef struct {
    struct {
        uint32_t sum; // of what is in it
        int is_key;
        int64_t at, ends;
    } p[2][1000];
    int n[2];
} packets_of_t;

static void packets_of(const char *from, packets_of_t *f) {
    AVFormatContext *in = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, from, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    memset(f, 0, sizeof(*f));
    while (av_read_frame(in, pkt) >= 0) {
        const AVStream *st = in->streams[pkt->stream_index];
        int k = st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO, i = f->n[k]++;
        CHECK(i < 1000 && pkt->pts != AV_NOPTS_VALUE);
        f->p[k][i].sum = av_adler32_update(1, pkt->data, (unsigned)pkt->size);
        f->p[k][i].is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        f->p[k][i].at = av_rescale_q(pkt->pts, st->time_base, AV_TIME_BASE_Q);
        f->p[k][i].ends = f->p[k][i].at + av_rescale_q(pkt->duration, st->time_base, AV_TIME_BASE_Q);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&in);
}

// A copy has every packet of the film `whole` from a keyframe on, with the sound that belongs to it, and all of them where they
// were to each other. Without `late` it has the whole film. `is_stretched`: an MP4 whose header went out before them says
// that both begin at 0, so FFmpeg makes the first packet of the later one longer.
static void is_part(const char *path, const char *whole, int late, int has_end, int is_stretched) {
    static packets_of_t film, copy;
    packets_of(url("http", whole), &film);
    packets_of(path, &copy);
    int from[2] = {0, 0};
    for (int k = 0; k < 2; k++) {
        CHECK(copy.n[k] > 1);
        while (from[k] < film.n[k] && film.p[k][from[k]].sum != copy.p[k][0].sum) {
            from[k]++;
        }
        CHECK(from[k] + copy.n[k] <= film.n[k] && (!has_end || from[k] + copy.n[k] == film.n[k]));
        for (int i = 0; i < copy.n[k]; i++) {
            EQ(copy.p[k][i].sum, film.p[k][from[k] + i].sum);
            int64_t moved = (film.p[k][from[k] + i].at - copy.p[k][i].at) - (film.p[0][from[0] + 1].at - copy.p[0][1].at);
            CHECK((is_stretched && i == 0) || (moved > -1200 && moved < 1200)); // Matroska counts milliseconds
        }
    }
    CHECK(film.p[0][from[0]].is_key);
    if (late) {
        int64_t at = film.p[0][from[0]].at;
        CHECK(from[0] > 0 && from[1] > 0 && film.p[1][from[1]].ends > at && film.p[1][from[1] - 1].ends <= at + 1);
        CHECK(copy.p[0][0].at < 60000 && copy.p[1][0].at < 60000); // and it begins at once
    } else {
        CHECK(from[0] == 0 && from[1] == 0);
    }
}

static int64_t open_file(const char *path) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1};
    return pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
}

static uint8_t *drain(int64_t outlet, int64_t *len, int64_t *end) {
    uint8_t *all = NULL, *piece = NULL;
    int32_t kind;
    *len = 0;
    while ((*end = pion_ffmpeg_outlet_next(outlet, -1, &piece, &kind)) > 0) {
        all = realloc(all, (size_t)(*len + *end));
        CHECK(all != NULL);
        memcpy(all + *len, piece, (size_t)*end);
        *len += *end;
        pion_ffmpeg_free(piece);
    }
    return all;
}

// With as short a look at the input as this film allows, so that it is not all there before the copy begins.
static int32_t copy_once(int64_t m, const char *path, int timeout_ms) {
    static const char look[] = "\0analyzeduration\0" "100000\0probesize\0" "40000";
    int32_t rc = pion_ffmpeg_remux_input(m, look, sizeof(look));
    return rc != 0 ? rc : copy_from(m, url("http", path), "", "seekable=0\n", timeout_ms, 0);
}

// A film from its beginning is all there; whoever comes later gets it from the next keyframe on, with the sound.
static void test_copies(void) {
    char p[512];
    int64_t info[3];
    static const char *const names[] = {"copy.ts", "copy.mp4", "copy.mkv", "copy.mov"};
    static const char *const formats[] = {"mpegts", "mp4", "matroska"};
    for (int late = 0; late < 2; late++) {
        for (int k = 0; k < 7; k++) {
            if (!takes(PLAIN, late * 7 + k, 3)) {
                continue;
            }
            int64_t outlet = k < 4 ? 0 : pion_ffmpeg_outlet_new(INT64_C(1) << 22, 1000);
            int64_t m = k < 4 ? copy_to(at(p, names[k]))
                              : pion_ffmpeg_remux_open_outlet(outlet, formats[k - 4], (int64_t)strlen(formats[k - 4]), PION_FFMPEG_COPY_ALL, NULL, 0);
            OPEN(m);
            EQ(late ? copy_once(m, "later", 10000) : copy_from(m, url("http", "film.ts"), "", "", 10000, 0), 0);
            EQ(copy_all(m, info), 0);
            CHECK(info[0] > 0 && info[0] == info[1] && info[2] > 1000);
            EQ(pion_ffmpeg_remux_step(m, 0, info), 0);
            EQ(pion_ffmpeg_remux_close(m), 0);
            int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, 0, 0, 0, 0, 1}, len = 0, end = 0;
            uint8_t *all = k < 4 ? NULL : drain(outlet, &len, &end);
            int first = -1, n = in_order(k < 4 ? open_file(p) : pion_ffmpeg_reader_open_bytes(all, len, cfg), &first);
            EQ(end, 0);
            if (k >= 4) {
                FILE *out = fopen(at(p, "outlet"), "wb");
                CHECK(out != NULL && fwrite(all, 1, (size_t)len, out) == (size_t)len && fclose(out) == 0);
            }
            is_part(p, "film.ts", late, 1, k == 5);
            EQ(first + n, FRAMES);
            CHECK(late ? first > 0 && n > 10 : first == 0);
            free(all);
            EQ(unlink(p), 0);
            EQ(k < 4 ? 0 : pion_ffmpeg_outlet_close(outlet), 0);
        }
    }
    // Joined between two keyframes, with the sound ahead; and pictures that begin a little after the sound.
    for (int k = 0; k < 2 && g_flv != NULL; k++) {
        const char *whole = k == 0 ? "film.flv" : "apart.flv";
        int64_t m = copy_to(at(p, "copy.flv"));
        EQ(copy_from(m, url("http", k == 0 ? "middle.flv" : whole), "", "", 10000, 0), 0);
        EQ(copy_all(m, info), 0);
        EQ(pion_ffmpeg_remux_close(m), 0);
        is_part(p, whole, k == 0, 1, 0);
        EQ(unlink(p), 0);
    }
    // The pictures alone, and the sound alone, which can start anywhere.
    for (int k = 0; k < 2; k++) {
        at(p, "one.mkv");
        int64_t m = pion_ffmpeg_remux_open(p, (int64_t)strlen(p), "", 0, k == 0 ? PION_FFMPEG_COPY_VIDEO : PION_FFMPEG_COPY_AUDIO, NULL, 0, 0);
        OPEN(m);
        EQ(copy_once(m, "later", 10000), 0);
        EQ(copy_all(m, info), 0);
        CHECK(info[0] > (k == 0 ? 600000 : 900000));
        EQ(pion_ffmpeg_remux_close(m), 0);
        EQ(unlink(p), 0);
    }
    if (!HAS_RTSP) {
        return;
    }
    // A camera whose sound is all it has.
    int64_t m = copy_to(at(p, "camera.wav"));
    EQ(copy_from(m, url("rtsp", "end"), "", "rtsp_transport=tcp\n", 10000, 0), 0);
    int32_t rc = copy_all(m, info);
    CHECK(rc <= 0);
    if (rc < 0) {
        EQ(pion_ffmpeg_remux_stop(m), 0);
        while ((rc = pion_ffmpeg_remux_step(m, 1000, info)) == 1) {
        }
        EQ(rc, 0);
    }
    CHECK(info[0] > 1900000 && info[0] <= 2000000);
    EQ(pion_ffmpeg_remux_close(m), 0);
    EQ(unlink(p), 0);
}

// The server falls silent or goes: `step` says why, again and again, and `stop` makes a whole film of what came. Without
// it nothing is left.
static void test_copy_breaks(void) {
    char p[512];
    int64_t info[3];
    for (int k = 0; k < (g_flv != NULL ? 8 : 6); k++) {
        if (!takes(ASAN, k, 3)) {
            continue;
        }
        int is_silent = k % 2 == 0 && k < 6, is_kept = k < 4 || k == 6;
        const char *name = k < 2 ? "broken.mp4" : k < 6 ? "broken.ts" : "broken.flv";
        int64_t m = 0, since = 0;
        int32_t rc = 0, again = 0;
        int limit = is_silent ? SILENT_MS : 5000;
        do {
            EQ(m == 0 ? 0 : pion_ffmpeg_remux_close(m), 0);
            m = copy_to(at(p, name)), since = now_ms(), info[0] = 0;
            rc = k >= 6 ? copy_from(m, url("http", "half.flv"), "", "", 5000, 0) : copy_once(m, is_silent ? "stall" : "half", limit);
            rc = rc == 0 ? copy_all(m, info) : rc;
        } while (is_silent && is_too_short(rc, info[0], 500000, &limit));
        CHECK(is_silent ? rc == PION_FFMPEG_E_NET_TIMEOUT : rc < 0);
        CHECK(!is_silent || (now_ms() - since >= limit - 50 && now_ms() - since < limit + 10000));
        CHECK(info[0] > 500000);
        CHECK(access(p, F_OK) != 0); // it has its name only once it is whole
        EQ(pion_ffmpeg_remux_step(m, 0, info), rc);
        EQ(pion_ffmpeg_remux_step(m, 1000, info), rc);
        if (is_kept) {
            EQ(pion_ffmpeg_remux_stop(m), 0);
            while ((again = pion_ffmpeg_remux_step(m, 0, info)) == 1) {
            }
            EQ(again, 0);
            CHECK(info[2] > 0);
        }
        EQ(pion_ffmpeg_remux_close(m), 0);
        if (is_kept) {
            int first = -1, n = in_order(open_file(p), &first);
            EQ(first, 0);
            CHECK(n > 20 && n < FRAMES - 5);
            is_part(p, k < 6 ? "film.ts" : "film.flv", 0, 0, 0);
            EQ(unlink(p), 0);
        }
        CHECK(access(p, F_OK) != 0);
    }
    // Into an outlet, too; and who gives up there is told that the film is not whole.
    for (int is_kept = 0; is_kept < 2; is_kept++) {
        int64_t outlet = pion_ffmpeg_outlet_new(INT64_C(1) << 22, 1000), len = 0, end = 0;
        int64_t m = pion_ffmpeg_remux_open_outlet(outlet, "mpegts", 6, PION_FFMPEG_COPY_ALL, NULL, 0);
        OPEN(m);
        EQ(copy_once(m, "half", 5000), 0);
        CHECK(copy_all(m, info) < 0);
        if (is_kept) {
            EQ(pion_ffmpeg_remux_stop(m), 0);
            int32_t rc;
            while ((rc = pion_ffmpeg_remux_step(m, 0, info)) == 1) {
            }
            EQ(rc, 0);
        }
        EQ(pion_ffmpeg_remux_close(m), 0);
        free(drain(outlet, &len, &end));
        CHECK(len > 1000);
        EQ(end, is_kept ? 0 : PION_FFMPEG_E_OUTLET_BROKEN);
        EQ(pion_ffmpeg_outlet_close(outlet), 0);
    }
}

// While it waits for the server without a limit: stopped, closed. While it connects: too late, cancelled, closed.
static void test_copy_ends_waiting(void) {
    char p[512];
    int64_t info[3];
    pthread_t t;
    int64_t m = copy_to(at(p, "stopped.mp4"));
    EQ(copy_once(m, "stall", 0), 0);
    copy_until(m, 900000);
    later_t l = {m, 4};
    CHECK(pthread_create(&t, NULL, later, &l) == 0);
    EQ(copy_rest(m, info), 0);
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_remux_close(m), 0);
    int first = -1, n = in_order(open_file(p), &first);
    CHECK(first == 0 && n > 20 && n < FRAMES - 5);
    EQ(unlink(p), 0);

    m = copy_to(p);
    EQ(copy_once(m, "stall", 0), 0);
    l = (later_t){m, 3};
    CHECK(pthread_create(&t, NULL, later, &l) == 0);
    EQ(copy_all(m, info), PION_FFMPEG_E_BAD_HANDLE);
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_remux_stop(m), PION_FFMPEG_E_BAD_HANDLE);

    m = copy_to(p);
    l = (later_t){m, 3};
    CHECK(pthread_create(&t, NULL, later, &l) == 0);
    EQ(copy_from(m, url("http", "silent"), "", "", 0, 0), PION_FFMPEG_E_BAD_HANDLE);
    pthread_join(t, NULL);

    for (int k = 0; k < 2; k++) {
        m = copy_to(p);
        l = (later_t){pion_ffmpeg_cancel_new(), 0};
        CHECK(k == 0 || pthread_create(&t, NULL, later, &l) == 0);
        EQ(copy_from(m, url("http", "silent"), "", "", k == 0 ? 300 : 0, l.h), k == 0 ? PION_FFMPEG_E_NET_TIMEOUT : PION_FFMPEG_E_NET_CANCELLED);
        CHECK(k == 0 || pthread_join(t, NULL) == 0);
        EQ(copy_from(m, url("http", "film.ts"), "", "", 1000, 0), PION_FFMPEG_E_STATE); // over
        EQ(pion_ffmpeg_remux_start(m), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_remux_close(m), 0);
        EQ(pion_ffmpeg_cancel_close(l.h), 0);
    }
    // Stopped before there was anything.
    m = copy_to(p);
    EQ(copy_from(m, url("http", "film.ts"), "", "", 5000, 0), 0);
    EQ(pion_ffmpeg_remux_stop(m), 0);
    EQ(copy_all(m, info), PION_FFMPEG_E_EMPTY);
    EQ(pion_ffmpeg_remux_close(m), 0);
    CHECK(access(p, F_OK) != 0);
}

static void test_copy_refused(void) {
    char p[512], q[512];
    int64_t w = write_file(at(q, "disk.ts"), NAMES(TS)), actual;
    OPEN(w);
    put_film(w);
    EQ(pion_ffmpeg_writer_close(w), 0);
    at(p, "refused.mkv");
    static const struct {
        const char *path, *protocols, *options, *part;
        int32_t why;
    } bad[] = {
        {"film.ts", "http", "", "\"tcp\"", PION_FFMPEG_E_NET_NOT_ALLOWED},
        {"secure", "http,tcp", "", "s\" is not on the list", PION_FFMPEG_E_NET_NOT_ALLOWED}, // "tls" for some
        {"secure.m3u8", "", "", "\"https\"", PION_FFMPEG_E_NET_NOT_ALLOWED},
        {"film.ts", "", "protocol_whitelist=file\n", "", PION_FFMPEG_E_BAD_ARG},
        {"garbage", "", "", "", 0},
    };
    for (int k = 0; k < (int)(sizeof(bad) / sizeof(bad[0])); k++) {
        int64_t m = copy_to(p);
        int32_t rc = copy_from(m, url("http", bad[k].path), bad[k].protocols, bad[k].options, 5000, 0);
        CHECK(bad[k].why == 0 ? rc < 0 : rc == bad[k].why);
        says(rc, bad[k].part);
        EQ(pion_ffmpeg_remux_start(m), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_remux_close(m), 0);
    }
    // One input, and nothing beside it.
    int64_t m = copy_to(p);
    EQ(copy_from(m, url("http", "film.ts"), "", "", 5000, 0), 0);
    EQ(copy_from(m, url("http", "film.ts"), "", "", 5000, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_add(m, q, (int64_t)strlen(q), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, &actual), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_track(m, q, (int64_t)strlen(q), NULL, 0, -1, 0, NULL, 0, 0), PION_FFMPEG_E_BAD_ARG);
    int64_t info[3];
    EQ(copy_all(m, info), 0); // and it goes on
    EQ(copy_from(m, url("http", "film.ts"), "", "", 5000, 0), PION_FFMPEG_E_STATE);
    EQ(pion_ffmpeg_remux_close(m), 0);
    EQ(copy_from(m, url("http", "film.ts"), "", "", 5000, 0), PION_FFMPEG_E_BAD_HANDLE);
    EQ(unlink(p), 0);
    m = copy_to(p);
    EQ(pion_ffmpeg_remux_add(m, q, (int64_t)strlen(q), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, &actual), 0);
    EQ(copy_from(m, url("http", "film.ts"), "", "", 5000, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_remux_close(m), 0);
    EQ(unlink(q), 0);
}

// The server gives the file at `path` from now on, the first `part` of 8 eighths of it.
static void give_file(const char *path, int part) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL && fseek(f, 0, SEEK_END) == 0);
    int64_t len = ftell(f);
    uint8_t *data = malloc((size_t)len);
    CHECK(data != NULL && fseek(f, 0, SEEK_SET) == 0 && fread(data, 1, (size_t)len, f) == (size_t)len);
    fclose(f);
    pthread_mutex_lock(&g_file.lock);
    free(g_file.data);
    g_file.data = data;
    g_file.len = len;
    g_file.some = len * part / 8;
    pthread_mutex_unlock(&g_file.lock);
}

// A file that was broken off before it came to the server: nothing is wrong with the connection. It is read and copied
// like one on the disk.
static void test_broken(void) {
    static const struct {
        const char *name, *names;
        int64_t len;
    } all[] = {{"i.mp4", NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0g=12\n\0" AAC)}, {"i.mkv", NAMES("matroska\0\0mpeg4\0\0g=12\n\0" AAC)}};
    char p[512], to[512];
    for (size_t i = 0; i < FF_ARRAY_ELEMS(all); i++) {
        int64_t w = write_file(at(p, all[i].name), all[i].names, all[i].len);
        OPEN(w);
        put_film(w);
        EQ(pion_ffmpeg_writer_close(w), 0);
        for (int part = 5; part <= 8; part += 3) {
            give_file(p, part);
            int64_t end = 0, r = open_url(url("http", "broken.any"), "", "", 10000, 0);
            OPEN(r);
            int n = read_all(r, &end);
            CHECK(part == 8 ? n == FRAMES : n > 0 && n < FRAMES);
            EQ(end, part == 8 ? 0 : PION_FFMPEG_E_INPUT_CUT);
            EQ(pion_ffmpeg_reader_seek(r, 0), 0);
            EQ(read_all(r, &end), n);
            EQ(end, part == 8 ? 0 : PION_FFMPEG_E_INPUT_CUT);
            EQ(pion_ffmpeg_reader_close(r), 0);
            for (int keep = 0; keep < 2; keep++) {
                int64_t info[3], m = copy_to(at(to, "to.mkv"));
                EQ(copy_from(m, url("http", "broken.any"), "", "", 10000, 0), 0);
                // It is read forward only, so of Matroska nobody knows. `stop` keeps what came, as when a connection breaks.
                int is_told = part < 8 && i == 0;
                int32_t rc = copy_all(m, info);
                EQ(rc, is_told ? PION_FFMPEG_E_INPUT_CUT : 0);
                if (is_told) {
                    says(rc, "`stop`");
                    EQ(pion_ffmpeg_remux_step(m, 0, info), rc);
                }
                if (is_told && keep) {
                    EQ(pion_ffmpeg_remux_stop(m), 0);
                    EQ(copy_rest(m, info), 0);
                }
                EQ(pion_ffmpeg_remux_was_cut(m), is_told);
                EQ(pion_ffmpeg_remux_close(m), 0);
                CHECK((access(to, F_OK) == 0) == (!is_told || keep));
                unlink(to);
            }
        }
        EQ(unlink(p), 0);
    }
}

// FLAC says in front how long it is. Of a copy nobody knows that beforehand, so it says so, and not the length of the whole.
static void test_copy_flac(void) {
    char p[512], q[512];
    int64_t info[3];
    pthread_t t;
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {0, W, H, FPS, 1, 0, 1, 0, 0, 1, [PION_FFMPEG_WCFG_CELLS] = RATE, 2, 0};
    at(q, "whole.flac");
    int64_t w = pion_ffmpeg_writer_open(q, (int64_t)strlen(q), NAMES("flac\0\0\0\0\0flac\0"), cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
    OPEN(w);
    int16_t *pcm = malloc((size_t)RATE * 2 * 2 * sizeof(*pcm));
    CHECK(pcm != NULL);
    for (int k = 0; k < RATE * 4; k++) {
        pcm[k] = (int16_t)(k * 7919 % 20000 - 10000);
    }
    EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, RATE * 2 * 2 * (int64_t)sizeof(*pcm)), 0);
    free(pcm);
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    for (int is_stopped = 0; is_stopped < 2; is_stopped++) {
        give_file(q, is_stopped ? 4 : 8);
        CHECK(AV_RB32(g_file.data + 22) == RATE * 2); // the low 32 bits of how many samples there are
        int64_t m = copy_to(at(p, "copy.flac"));
        EQ(copy_from(m, url("http", "file.any"), "", "", 0, 0), 0);
        copy_until(m, 0);
        later_t l = {m, 4};
        CHECK(!is_stopped || pthread_create(&t, NULL, later, &l) == 0);
        EQ(copy_rest(m, info), 0);
        CHECK(!is_stopped || pthread_join(t, NULL) == 0);
        EQ(pion_ffmpeg_remux_close(m), 0);
        // FFmpeg looks ten frames ahead, a second here, before it trusts one: of half the file it has given only the first.
        CHECK(is_stopped ? info[0] > 0 && info[0] < 1100000 : info[0] > 1990000 && info[0] < 2010000);
        uint8_t head[26];
        FILE *f = fopen(p, "rb");
        CHECK(f != NULL && fread(head, 1, sizeof(head), f) == sizeof(head) && fclose(f) == 0);
        int64_t said = AV_RB32(head + 22);
        CHECK(said == 0 || (!is_stopped && said == RATE * 2));
        EQ(unlink(p), 0);
    }
    EQ(unlink(q), 0);
}

// An attachment of the program's own, and a mark for the first stream.
static void give_extras(int64_t m, const char *name, const char *mark) {
    void *x = pion_ffmpeg_extras_new();
    CHECK(x != NULL);
    EQ(pion_ffmpeg_extras_attach(x, name, (int64_t)strlen(name), "", 0, (const uint8_t *)name, (int64_t)strlen(name)), 0);
    EQ(pion_ffmpeg_extras_mark(x, "v", 1, mark, (int64_t)strlen(mark)), 0);
    EQ(pion_ffmpeg_remux_extras(m, x), 0);
}

// Attachments come along from an address, the program's own go in behind them, and it may mark the streams.
static void test_copy_extras(void) {
    char p[512], q[512];
    int64_t info[3];
    int64_t m = copy_to(at(q, "fonts.mkv"));
    EQ(copy_from(m, url("http", "film.ts"), "", "", 5000, 0), 0);
    give_extras(m, "a.ttf", "forced");
    EQ(copy_all(m, info), 0);
    EQ(pion_ffmpeg_remux_close(m), 0);
    give_file(q, 8);
    m = copy_to(at(p, "more.mkv"));
    EQ(copy_from(m, url("http", "file.any"), "", "", 5000, 0), 0);
    give_extras(m, "b.ttf", "+original");
    EQ(copy_all(m, info), 0);
    EQ(pion_ffmpeg_remux_close(m), 0);
    AVFormatContext *f = NULL;
    CHECK(avformat_open_input(&f, p, NULL, NULL) == 0);
    EQ(f->nb_streams, 4);
    EQ(f->streams[0]->disposition & (AV_DISPOSITION_FORCED | AV_DISPOSITION_ORIGINAL), AV_DISPOSITION_FORCED | AV_DISPOSITION_ORIGINAL);
    for (int k = 0; k < 2; k++) {
        const AVStream *st = f->streams[2 + k];
        const char *name = k == 0 ? "a.ttf" : "b.ttf";
        EQ(st->codecpar->codec_type, AVMEDIA_TYPE_ATTACHMENT);
        CHECK(st->codecpar->extradata_size == 5 && memcmp(st->codecpar->extradata, name, 5) == 0);
        CHECK(strcmp(av_dict_get(st->metadata, "filename", NULL, 0)->value, name) == 0);
    }
    avformat_close_input(&f);
    EQ(unlink(p), 0);
    EQ(unlink(q), 0);
}

// Chapters and the length are the server's film's, from the first step on.
static void test_copy_about(void) {
    char p[512], q[512];
    int64_t info[3];
    int64_t m = copy_to(at(q, "about.mkv"));
    static const int64_t cells[] = {0, 2, 0, 1000000, 1000000, 2000000};
    EQ(pion_ffmpeg_remux_describe(m, NAMES("one\0two"), cells, NULL, 0), 0);
    EQ(copy_from(m, url("http", "film.ts"), "", "", 5000, 0), 0);
    EQ(copy_all(m, info), 0);
    EQ(pion_ffmpeg_remux_close(m), 0);
    give_file(q, 8);
    m = copy_to(at(p, "about.mp4"));
    EQ(copy_from(m, url("http", "file.any"), "", "", 5000, 0), 0);
    EQ(pion_ffmpeg_remux_start(m), 0);
    EQ(pion_ffmpeg_remux_step(m, 0, info), 1);
    CHECK(info[0] < 500000 && info[1] > 1900000 && info[1] < 2100000);
    int32_t rc;
    while ((rc = pion_ffmpeg_remux_step(m, 1000, info)) == 1) {
    }
    EQ(rc, 0);
    EQ(pion_ffmpeg_remux_close(m), 0);
    AVFormatContext *f = NULL;
    CHECK(avformat_open_input(&f, p, NULL, NULL) == 0);
    EQ(f->nb_chapters, 2);
    for (int k = 0; k < 2; k++) {
        const AVChapter *c = f->chapters[k];
        int64_t from = av_rescale_q(c->start, c->time_base, AV_TIME_BASE_Q), to = av_rescale_q(c->end, c->time_base, AV_TIME_BASE_Q);
        CHECK(from >= k * 1000000 - 50000 && from <= k * 1000000 + 50000 && to > from + 800000 && to < from + 1200000);
    }
    avformat_close_input(&f);
    EQ(unlink(p), 0);
    EQ(unlink(q), 0);
}

// Pictures that do not say when they are shown.
static void test_copy_bare(void) {
    if (av_guess_format("mpeg2video", NULL, NULL) == NULL) {
        printf("skipped: bare pictures, not in this build\n");
        return;
    }
    char p[512], q[512];
    int64_t info[3];
    at(q, "raw.m2v");
    int64_t bare[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 200000, 1};
    int64_t w = pion_ffmpeg_writer_open(q, (int64_t)strlen(q), NAMES("mpeg2video\0\0mpeg2video\0\0"), bare, NULL, 0, (int64_t[2]){0}, NULL, 0);
    OPEN(w);
    for (int i = 0; i < FRAMES; i++) {
        uint8_t rgba[W * H * 4];
        memset(rgba, i * 4, sizeof(rgba));
        CHECK(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1) >= 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    give_file(q, 8);
    int64_t m = copy_to(at(p, "raw.mkv"));
    EQ(copy_from(m, url("http", "file.any"), "", "", 5000, 0), 0);
    EQ(copy_all(m, info), PION_FFMPEG_E_NO_TIMES);
    EQ(pion_ffmpeg_remux_close(m), 0);
    CHECK(access(p, F_OK) != 0);
    EQ(unlink(q), 0);
}

// Whoever took the copy leaves while `step` waits for a server that has no limit, or while it connects: that ends at
// once, says so, and keeps nothing for a `stop`.
static void test_copy_left(void) {
    static const char *const formats[] = {"mpegts", "mp4", "matroska"};
    int64_t info[3], longest = 0;
    for (int k = 0; k < 4; k++) {
        int64_t outlet = pion_ffmpeg_outlet_new(INT64_C(1) << 22, 60000);
        int64_t m = pion_ffmpeg_remux_open_outlet(outlet, formats[k % 3], (int64_t)strlen(formats[k % 3]), PION_FFMPEG_COPY_ALL, NULL, 0);
        OPEN(m);
        if (k < 3) {
            EQ(copy_once(m, "stall", 0), 0);
        }
        later_t l = {outlet, 5};
        pthread_t t;
        CHECK(pthread_create(&t, NULL, later, &l) == 0);
        EQ(k < 3 ? copy_all(m, info) : copy_from(m, url("http", "silent"), "", "", 0, 0), PION_FFMPEG_E_OUTLET_CLOSED);
        longest = FFMAX(longest, now_ms() - atomic_load(&g_ended_at));
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_remux_step(m, 0, info), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_remux_stop(m), 0);
        EQ(pion_ffmpeg_remux_step(m, 0, info), PION_FFMPEG_E_STATE);
        EQ(pion_ffmpeg_remux_close(m), 0);
    }
    printf("an outlet that is closed ends the wait for the server after at most %lld ms\n", (long long)longest);
    CHECK(longest < 2000); // FFmpeg asks every 100 ms
}

// The sound begins 400 ms before the pictures. Stopped behind the first of it, there is no film, but a file that has none
// of its pictures; stopped behind the first picture there is one.
static void test_copy_pictures_late(void) {
    char p[512], q[512];
    int64_t info[3] = {0}, w = write_file(at(q, "late.ts"), NAMES(TS));
    OPEN(w);
    static uint8_t rgba[W * H * 4];
    static int16_t pcm[PER * 2];
    for (int i = 0; i < FRAMES; i++) {
        CHECK(i < 10 || pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), i * INT64_C(40000)) == 1);
        EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    give_file(q, 8);
    static packets_of_t copy;
    for (int k = 0; k < 2; k++) {
        int64_t m = copy_to(at(p, "late.mp4"));
        info[0] = 0;
        EQ(copy_from(m, url("http", "file.any"), "", "", 5000, 0), 0);
        EQ(pion_ffmpeg_remux_start(m), 0);
        int32_t rc = 1;
        while (rc == 1 && info[0] <= (k == 0 ? 0 : 100000)) {
            rc = pion_ffmpeg_remux_step(m, 0, info);
        }
        EQ(rc, 1);
        EQ(pion_ffmpeg_remux_stop(m), 0);
        while ((rc = pion_ffmpeg_remux_step(m, 1000, info)) == 1) {
        }
        EQ(rc, k == 0 ? PION_FFMPEG_E_EMPTY : 0);
        EQ(pion_ffmpeg_remux_close(m), 0);
        if (k == 0) {
            CHECK(access(p, F_OK) != 0);
            continue;
        }
        packets_of(p, &copy);
        CHECK(copy.n[0] > 0 && copy.n[1] > 0 && copy.p[0][0].is_key);
        EQ(unlink(p), 0);
    }
    EQ(unlink(q), 0);
}

// Stopped while half a packet is there.
static void test_copy_half(void) {
    if (g_flv == NULL) {
        return;
    }
    char p[512];
    int64_t info[3];
    pthread_t t;
    int64_t m = copy_to(at(p, "stopped.flv"));
    EQ(copy_once(m, "stall.flv", 0), 0);
    copy_until(m, 0);
    later_t l = {m, 4};
    CHECK(pthread_create(&t, NULL, later, &l) == 0);
    EQ(copy_rest(m, info), 0);
    pthread_join(t, NULL);
    EQ(pion_ffmpeg_remux_close(m), 0);
    is_part(p, "film.flv", 0, 0, 0);
    EQ(unlink(p), 0);
}

// Sound that ends long before the pictures holds those up for a second, not for the ten that FFmpeg would wait.
static void test_copy_quiet(void) {
    if (g_flv == NULL) {
        return;
    }
    int64_t info[3];
    int32_t rc;
    int64_t outlet = 0, m = 0, before[2], len = 0, end = 0;
    int limit = SILENT_MS;
    do {
        EQ(m == 0 ? 0 : pion_ffmpeg_remux_close(m), 0);
        EQ(m == 0 ? 0 : pion_ffmpeg_outlet_close(outlet), 0);
        outlet = pion_ffmpeg_outlet_new(INT64_C(1) << 22, 1000);
        m = pion_ffmpeg_remux_open_outlet(outlet, "mpegts", 6, PION_FFMPEG_COPY_ALL, NULL, 0);
        OPEN(m);
        info[0] = 0;
        rc = copy_from(m, url("http", "quiet.flv"), "", "", limit, 0);
        rc = rc == 0 ? copy_all(m, info) : rc;
    } while (is_too_short(rc, info[0], 1500000, &limit));
    EQ(rc, PION_FFMPEG_E_NET_TIMEOUT);
    EQ(pion_ffmpeg_outlet_waiting(outlet, before), 0);
    EQ(pion_ffmpeg_remux_stop(m), 0);
    while ((rc = pion_ffmpeg_remux_step(m, 0, info)) == 1) {
    }
    EQ(rc, 0);
    EQ(pion_ffmpeg_remux_close(m), 0);
    free(drain(outlet, &len, &end));
    EQ(end, 0);
    CHECK(before[1] > len / 2);
    EQ(pion_ffmpeg_outlet_close(outlet), 0);
    char p[512];
    m = 0;
    int64_t some = 0;
    do {
        EQ(m == 0 ? 0 : pion_ffmpeg_remux_close(m), 0);
        m = copy_to(at(p, "quiet.ts")), info[0] = 0, some = 0;
        rc = copy_from(m, url("http", "quiet.flv"), "", "", limit, 0);
        rc = rc == 0 ? pion_ffmpeg_remux_start(m) : rc;
        while (rc >= 0 && (rc = pion_ffmpeg_remux_step(m, 0, info)) == 1) {
            some = info[2];
        }
    } while (is_too_short(rc, info[0], 1500000, &limit));
    EQ(rc, PION_FFMPEG_E_NET_TIMEOUT);
    CHECK(some > len / 2);
    EQ(pion_ffmpeg_remux_close(m), 0);
}

static void test_copy_odd(void) {
    if (g_flv == NULL) {
        return;
    }
    char p[512];
    int64_t info[3];
    // No keyframe: nothing that anybody could play.
    int64_t m = copy_to(at(p, "nokey.flv"));
    EQ(copy_from(m, url("http", "nokey.flv"), "", "", 5000, 0), 0);
    EQ(copy_all(m, info), PION_FFMPEG_E_EMPTY);
    EQ(pion_ffmpeg_remux_close(m), 0);
    CHECK(access(p, F_OK) != 0);

    // A server that sets its clock right loses nothing by it.
    m = copy_to(at(p, "back.flv"));
    EQ(copy_from(m, url("http", "back.flv"), "", "", 5000, 0), 0);
    EQ(copy_all(m, info), 0);
    EQ(pion_ffmpeg_remux_close(m), 0);
    static packets_of_t film, copy;
    packets_of(url("http", "film.flv"), &film);
    packets_of(p, &copy);
    CHECK(film.n[0] == FRAMES && copy.n[0] == film.n[0] && copy.n[1] == film.n[1]);
    EQ(unlink(p), 0);
}

static int open_files(void) {
    int n = 0;
    for (int fd = 0; fd < 1024; fd++) {
        n += fcntl(fd, F_GETFD) != -1;
    }
    return n;
}

// Stopped, closed or cancelled at any moment, over and over in the same slots; every connection and file is closed then.
static void test_copy_races(void) {
    char p[512];
    at(p, "race.ts");
    int before = open_files();
    for (int i = 0; i < 90; i++) {
        if (!has_try(i / 6 + i / 18)) { // not always the same moments
            continue;
        }
        int64_t info[3], m = copy_to(p);
        int kind = i % 2 == 0 ? 3 : 4;
        moment_t l = {{m, kind}, i / 2 % 9};
        pthread_t t;
        CHECK(pthread_create(&t, NULL, at_a_moment, &l) == 0);
        int32_t rc = copy_once(m, i % 3 == 0 ? "stall" : "film.ts", 200);
        rc = rc == 0 ? copy_all(m, info) : rc;
        CHECK(rc == 0 || rc == PION_FFMPEG_E_NET_TIMEOUT || rc == (kind == 3 ? PION_FFMPEG_E_BAD_HANDLE : PION_FFMPEG_E_EMPTY));
        pthread_join(t, NULL);
        EQ(kind == 3 ? 0 : pion_ffmpeg_remux_close(m), 0);
        CHECK((access(p, F_OK) == 0) == (rc == 0));
        unlink(p);
    }
    for (int i = 0; i < 45; i++) {
        if (!has_try(i / 3 + i / 9)) {
            continue;
        }
        int64_t info[3], outlet = pion_ffmpeg_outlet_new(INT64_C(1) << 22, 1000);
        int64_t m = pion_ffmpeg_remux_open_outlet(outlet, "mpegts", 6, PION_FFMPEG_COPY_ALL, NULL, 0);
        OPEN(m);
        moment_t l = {{outlet, 5}, i % 9};
        pthread_t t;
        CHECK(pthread_create(&t, NULL, at_a_moment, &l) == 0);
        int32_t rc = copy_once(m, i % 3 == 0 ? "stall" : "film.ts", 200);
        rc = rc == 0 ? copy_all(m, info) : rc;
        CHECK(rc == 0 || rc == PION_FFMPEG_E_NET_TIMEOUT || rc == PION_FFMPEG_E_OUTLET_CLOSED);
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_remux_close(m), 0);
    }
    int after = before + 1;
    for (int i = 0; i < 300 && (after = open_files()) > before; i++) {
        sleep_ms(10);
    }
    CHECK(after <= before);
}

// ---------------------------------------------------------------------------------------------
// An address, decoded and encoded again
// ---------------------------------------------------------------------------------------------

// What is copied, of an output that keeps every bit of the rest.
enum { NONE = 0, PICTURES = 1, SOUND = 2 };

static int64_t turn_through(const char *path, int64_t outlet, int copied, const char *maps, int64_t maps_len) {
    char names[128];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {[PION_FFMPEG_WCFG_VIDEO] = 1, [PION_FFMPEG_WCFG_THREADS] = 1, [PION_FFMPEG_WCFG_TRACKS] = 1};
    int n = snprintf(names, sizeof(names), "%s|%s|%s|||%s||", outlet != 0 ? "matroska" : "", "", copied & PICTURES ? "copy" : "ffv1",
                     copied & SOUND ? "copy" : "flac");
    for (int i = 0; i < n; i++) {
        names[i] = names[i] == '|' ? 0 : names[i];
    }
    int64_t t = pion_ffmpeg_transcode_open(1);
    OPEN(t);
    EQ(pion_ffmpeg_transcode_output(NULL, t, path, path != NULL ? (int64_t)strlen(path) : 0, outlet, names, n, cfg, maps, maps_len, NULL, 0,
                                    (int64_t[2]){0}, NULL, 0, 0), 0);
    return t;
}
static int64_t turn_to(const char *path, int64_t outlet, int copied) { return turn_through(path, outlet, copied, "\0", 2); }

static int32_t turn_from(int64_t t, const char *from, int64_t cancel, int timeout_ms, int is_short) {
    static const char look[] = "\0analyzeduration\0" "100000\0probesize\0" "40000";
    pair_t p = pair("", "seekable=0\n");
    return pion_ffmpeg_transcode_input_url(t, from, (int64_t)strlen(from), p.text, p.len, timeout_ms, cancel, is_short ? look : NULL,
                                           is_short ? (int64_t)sizeof(look) : 0);
}

static int32_t turn_all(int64_t t, int64_t *info) {
    int32_t rc = 0;
    while ((rc = pion_ffmpeg_transcode_step(t, 20, info)) == 1) {
    }
    return rc;
}

static int32_t turn_start(int64_t t, int64_t *info) {
    int32_t rc = pion_ffmpeg_transcode_start(t, "", 1, 0);
    return rc != 0 ? rc : turn_all(t, info);
}

// A film with a second video that has no keyframe. A copy would lose all of it, and says so: but what an address gave does
// not come again, so of that the rest is kept.
static void test_copy_keyless(void) {
    char p[512], q[512], one[512];
    int64_t info[4], actual = 0, w = write_file(at(one, "one.mkv"), NAMES("matroska\0\0mpeg2video\0\0g=10\nsc_threshold=1000000000\n\0mp2\0"));
    OPEN(w);
    put_film(w);
    EQ(pion_ffmpeg_writer_close(w), 0);
    AVFormatContext *in = NULL, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_open_input(&in, one, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
    CHECK(avformat_alloc_output_context2(&out, NULL, NULL, at(q, "two.mkv")) >= 0);
    for (int k = 0; k < 3; k++) { // its pictures, its sound, and the pictures again, without the keyframes
        AVStream *st = avformat_new_stream(out, NULL);
        CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in->streams[k % 2]->codecpar) >= 0);
        st->codecpar->codec_tag = 0;
        st->time_base = in->streams[k % 2]->time_base;
    }
    CHECK(avio_open(&out->pb, q, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    while (av_read_frame(in, pkt) >= 0) {
        const int k = pkt->stream_index;
        AVPacket *again = av_packet_clone(pkt);
        CHECK(again != NULL);
        again->stream_index = 2;
        av_packet_rescale_ts(pkt, in->streams[k]->time_base, out->streams[k]->time_base);
        av_packet_rescale_ts(again, in->streams[k]->time_base, out->streams[2]->time_base);
        if (k == 0 && (again->flags & AV_PKT_FLAG_KEY) == 0) {
            CHECK(av_interleaved_write_frame(out, again) >= 0);
        }
        CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        av_packet_free(&again);
    }
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    av_packet_free(&pkt);
    EQ(unlink(one), 0);
    give_file(q, 8);
    at(p, "copy.mkv");
    for (int k = 0; k < 4; k++) {
        const int live = k / 2, turns = k % 2;
        int64_t h = turns ? turn_through(p, 0, PICTURES | SOUND, NAMES("\0\0" "0:0\0" "0:1\0" "0:2")) : copy_to(p);
        if (live) {
            const char *from = url("http", "file.any");
            EQ(turns ? turn_from(h, from, 0, 5000, 0) : copy_from(h, from, "", "", 5000, 0), 0);
        } else {
            const int64_t n = (int64_t)strlen(q);
            EQ(turns ? pion_ffmpeg_transcode_input(h, q, n, NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0)
                     : pion_ffmpeg_remux_add(h, q, n, NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, &actual), 0);
        }
        EQ(turns ? turn_start(h, info) : copy_all(h, info), live ? 0 : PION_FFMPEG_E_COPY_KEY);
        EQ(turns ? pion_ffmpeg_transcode_close(h) : pion_ffmpeg_remux_close(h), 0);
        if (live) {
            static packets_of_t copy;
            packets_of(p, &copy);
            CHECK(copy.n[0] == FRAMES && copy.n[1] > FRAMES);
            EQ(unlink(p), 0);
        }
        CHECK(access(p, F_OK) != 0);
    }
    EQ(unlink(q), 0);
}

static void turned_are_gone(void) {
#if defined(PION_FFMPEG_TESTING)
    int pion_ffmpeg_transcode_left(void);
    for (int i = 0; i < 1000 && pion_ffmpeg_transcode_left() > 0; i++) {
        sleep_ms(10);
    }
    EQ(pion_ffmpeg_transcode_left(), 0);
#else
    sleep_ms(200);
#endif
}

// How far the sound of two films is apart at most, in steps of 16 bits.
static int sound_apart(const char *a, const char *b) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0, 1}, r[2], n[2] = {0}, info[16];
    static int16_t pcm[2][RATE * 2 * 4];
    for (int k = 0; k < 2; k++) {
        const char *path = k == 0 ? a : b;
        r[k] = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
        OPEN(r[k]);
        uint8_t *out = NULL;
        for (int64_t len = 0; (len = pion_ffmpeg_reader_next(r[k], &out, info)) > 0; n[k] += len) {
            CHECK(n[k] + len <= (int64_t)sizeof(pcm[k]));
            memcpy((uint8_t *)pcm[k] + n[k], out, (size_t)len);
            pion_ffmpeg_free(out);
        }
        EQ(pion_ffmpeg_reader_close(r[k]), 0);
    }
    CHECK(n[0] == n[1] && n[0] > RATE);
    int most = 0;
    for (int64_t i = 0; i < n[0] / 2; i++) {
        int d = abs(pcm[0][i] - pcm[1][i]);
        most = d > most ? d : most;
    }
    return most;
}

// A film from its beginning comes out as from a file, and one that is under way as from a file cut at its first keyframe.
static void test_turns(void) {
    char p[512], q[512], file[512];
    int64_t info[4];
    static packets_of_t got, want;
    for (int late = 0; late < 2; late++) {
        int64_t from = late ? g_film_len / 188 * 2 / 5 * 188 : 0, at_us = 0;
        FILE *f = fopen(at(file, "same.ts"), "wb");
        CHECK(f != NULL && fwrite(g_film + from, 1, (size_t)(g_film_len - from), f) == (size_t)(g_film_len - from) && fclose(f) == 0);
        if (late) { // where its first keyframe lies
            AVFormatContext *in = NULL;
            AVPacket *pkt = av_packet_alloc();
            CHECK(pkt != NULL && avformat_open_input(&in, file, NULL, NULL) == 0 && avformat_find_stream_info(in, NULL) >= 0);
            while (at_us == 0) {
                CHECK(av_read_frame(in, pkt) >= 0);
                const AVStream *st = in->streams[pkt->stream_index];
                if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && (pkt->flags & AV_PKT_FLAG_KEY) != 0) {
                    at_us = av_rescale_q(pkt->pts, st->time_base, AV_TIME_BASE_Q) - in->start_time;
                }
                av_packet_unref(pkt);
            }
            CHECK(at_us > 50000);
            av_packet_free(&pkt);
            avformat_close_input(&in);
        }
        for (int copied = 0; copied < 4; copied++) {
            for (int k = 0; k < 2; k++) { // into a file, into an outlet
                if (!takes(PLAIN, late * 8 + copied * 2 + k, 5)) {
                    continue;
                }
                int64_t outlet = k == 0 ? 0 : pion_ffmpeg_outlet_new(INT64_C(1) << 22, 1000), len = 0, end = 0;
                int64_t t = turn_to(k == 0 ? at(p, "turned.mkv") : NULL, outlet, copied);
                EQ(turn_from(t, url("http", late ? "later" : "film.ts"), 0, 10000, late), 0);
                EQ(turn_start(t, info), 0);
                CHECK(info[0] > 0 && info[0] == info[1] && info[2] > 1000);
                EQ(pion_ffmpeg_transcode_step(t, 0, info), 0);
                EQ(pion_ffmpeg_transcode_close(t), 0);
                if (k == 1) {
                    uint8_t *all = drain(outlet, &len, &end);
                    EQ(end, 0);
                    FILE *out = fopen(at(p, "outlet"), "wb");
                    CHECK(out != NULL && fwrite(all, 1, (size_t)len, out) == (size_t)len && fclose(out) == 0);
                    free(all);
                    EQ(pion_ffmpeg_outlet_close(outlet), 0);
                }
                int first = -1, n = in_order(open_file(p), &first);
                EQ(first + n, FRAMES);
                CHECK(late ? first > 0 && n > 10 : first == 0);
                t = turn_to(at(q, "wanted.mkv"), 0, copied);
                EQ(pion_ffmpeg_transcode_input(t, file, (int64_t)strlen(file), NULL, 0, at_us, PION_FFMPEG_UNKNOWN, 0, NULL, 0), 0);
                EQ(turn_start(t, info), 0);
                EQ(pion_ffmpeg_transcode_close(t), 0);
                packets_of(p, &got);
                packets_of(q, &want);
                // From a file the decoder of the sound has heard more before that keyframe, and rounds otherwise.
                int rounded = late && (copied & SOUND) == 0;
                CHECK(!rounded || sound_apart(p, q) <= 1);
                for (int s = 0; s < 2; s++) {
                    EQ(got.n[s], want.n[s]);
                    for (int i = 0; i < got.n[s]; i++) {
                        CHECK(got.p[s][i].sum == want.p[s][i].sum || (s == 1 && rounded));
                        EQ(got.p[s][i].at, want.p[s][i].at);
                    }
                }
                EQ(unlink(p), 0);
                EQ(unlink(q), 0);
            }
        }
        EQ(unlink(file), 0);
    }
    if (!HAS_RTSP) {
        return;
    }
    // A camera whose sound is all it has.
    int64_t t = turn_to(at(p, "camera.mkv"), 0, NONE);
    pair_t o = pair("", "rtsp_transport=tcp\n");
    const char *camera = url("rtsp", "end");
    EQ(pion_ffmpeg_transcode_input_url(t, camera, (int64_t)strlen(camera), o.text, o.len, 10000, 0, NULL, 0), 0);
    EQ(pion_ffmpeg_transcode_start(t, "", 1, 0), PION_FFMPEG_E_NO_STREAM); // it asks for pictures
    EQ(pion_ffmpeg_transcode_close(t), 0);
    t = pion_ffmpeg_transcode_open(0);
    OPEN(t);
    EQ(pion_ffmpeg_transcode_output(NULL, t, p, (int64_t)strlen(p), 0, "\0\0\0\0\0flac\0", 11,
                                    (int64_t[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS]){[PION_FFMPEG_WCFG_TRACKS] = 1}, "\0", 2, NULL, 0,
                                    (int64_t[2]){0}, NULL, 0, 0), 0);
    camera = url("rtsp", "end");
    EQ(pion_ffmpeg_transcode_input_url(t, camera, (int64_t)strlen(camera), o.text, o.len, 10000, 0, NULL, 0), 0);
    int32_t rc = turn_start(t, info);
    CHECK(rc <= 0);
    if (rc < 0) {
        EQ(pion_ffmpeg_transcode_stop(t), 0);
        EQ(turn_all(t, info), 0);
    }
    CHECK(info[0] > 1900000 && info[0] <= 2000000);
    EQ(pion_ffmpeg_transcode_close(t), 0);
    EQ(unlink(p), 0);
}

// The server falls silent or goes: all that came is encoded, `step` says why there is no more, again and again, and `stop`
// makes a whole film of it. Without it nothing is left.
static void test_turn_breaks(void) {
    char p[512];
    int64_t info[4];
    for (int k = 0; k < 16; k++) {
        if (!takes(ASAN, k, 5)) {
            continue;
        }
        int is_silent = k % 2 == 0, is_kept = k < 8, copied = k / 2 % 4;
        int64_t t = 0, since = 0;
        int32_t rc = 0;
        int limit = is_silent ? SILENT_MS : 5000;
        do {
            EQ(t == 0 ? 0 : pion_ffmpeg_transcode_close(t), 0);
            t = turn_to(at(p, "broken.mkv"), 0, copied), since = now_ms(), info[0] = 0;
            rc = turn_from(t, url("http", is_silent ? "stall" : "half"), 0, limit, 1);
            rc = rc == 0 ? turn_start(t, info) : rc;
        } while (is_silent && is_too_short(rc, info[0], 1000000, &limit));
        CHECK(is_silent ? rc == PION_FFMPEG_E_NET_TIMEOUT : rc < 0);
        says(rc, is_silent ? "in time" : "");
        CHECK(!is_silent || (now_ms() - since >= limit - 50 && now_ms() - since < limit + 10000));
        CHECK(info[0] > 1000000);
        CHECK(access(p, F_OK) != 0);
        EQ(pion_ffmpeg_transcode_step(t, 0, info), rc);
        EQ(pion_ffmpeg_transcode_step(t, 1000, info), rc);
        if (is_kept) {
            EQ(pion_ffmpeg_transcode_stop(t), 0);
            EQ(turn_all(t, info), 0);
            CHECK(info[2] > 1000);
        }
        EQ(pion_ffmpeg_transcode_close(t), 0);
        if (is_kept) {
            int first = -1, n = in_order(open_file(p), &first);
            EQ(first, 0);
            CHECK(n > 25 && n < FRAMES - 5);
            static packets_of_t got;
            packets_of(p, &got);
            int64_t apart = got.p[0][got.n[0] - 1].ends - got.p[1][got.n[1] - 1].ends;
            CHECK(apart > -400000 && apart < 400000);
            EQ(unlink(p), 0);
        }
        CHECK(access(p, F_OK) != 0);
    }
    // No keyframe ever comes.
    if (g_flv != NULL) {
        int64_t t = turn_to(at(p, "nokey.flv"), 0, PICTURES | SOUND);
        EQ(turn_from(t, url("http", "nokey.flv"), 0, 5000, 0), 0);
        EQ(turn_start(t, info), PION_FFMPEG_E_EMPTY);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        CHECK(access(p, F_OK) != 0);
    }
}

// The film on the server is itself broken off. Of Matroska nobody knows, since it is read forward only.
static void test_turn_broken_off(void) {
    static const struct {
        const char *name, *names;
        int64_t len;
    } all[] = {{"i.mp4", NAMES("mp4\0movflags=+faststart\n\0mpeg4\0\0g=12\n\0" AAC)}, {"i.mkv", NAMES("matroska\0\0mpeg4\0\0g=12\n\0" AAC)}};
    char p[512], to[512];
    at(to, "to.mkv");
    for (int k = 0; k < 32; k++) {
        int i = k / 16, part = k / 8 % 2 ? 8 : 5, copied = k / 2 % 4, is_kept = k % 2, is_told = part < 8 && i == 0;
        if (k % 16 == 0) {
            int64_t w = write_file(at(p, all[i].name), all[i].names, all[i].len);
            OPEN(w);
            put_film(w);
            EQ(pion_ffmpeg_writer_close(w), 0);
        }
        if (k % 8 == 0) {
            give_file(p, part);
        }
        if (k % 16 == 15) {
            EQ(unlink(p), 0);
        }
        if ((!is_told && is_kept) || !takes(ASAN, k, 5)) {
            continue;
        }
        int64_t info[4], t = turn_to(to, 0, copied);
        EQ(turn_from(t, url("http", "broken.any"), 0, 10000, 0), 0);
        int32_t rc = turn_start(t, info);
        EQ(rc, is_told ? PION_FFMPEG_E_INPUT_CUT : 0);
        if (is_told) {
            says(rc, "`stop`");
            EQ(pion_ffmpeg_transcode_step(t, 0, info), rc);
        }
        if (is_told && is_kept) {
            EQ(pion_ffmpeg_transcode_stop(t), 0);
            EQ(turn_all(t, info), 0);
        }
        EQ(info[3], is_told);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        CHECK((access(to, F_OK) == 0) == (!is_told || is_kept));
        if (!is_told || is_kept) {
            int first = -1, n = in_order(open_file(to), &first);
            CHECK(first == 0 && (part == 8 ? n == FRAMES : n > 10 && n < FRAMES));
            EQ(unlink(to), 0);
        }
    }
}

typedef struct {
    const char *path;
    uint8_t *data;
    int64_t len;
} piped_t;

static void *pipe_it(void *arg) {
    piped_t *f = arg;
    int fd = open(f->path, O_WRONLY);
    int64_t n = 0;
    for (int64_t at = 0; at < f->len && (n = write(fd, f->data + at, (size_t)(f->len - at))) > 0; at += n) {
    }
    close(fd);
    return NULL;
}

// The index of an MP4 lies at its end, and the input cannot go back: a server that gives no ranges, a pipe, parts. By the time
// it is known where the pictures and the sound lie they have gone by. It opens, for whoever wants to look at it, and all who
// read say what is wrong and what to do, as often as they are asked. With ranges it is read, and so is one with its index in
// front, and one so small that FFmpeg's buffer still has all of it: that is 32 KiB, and since 9.1 for a server 512. Whatever
// else goes wrong keeps its own word.
static void test_index_last(void) {
    static const struct {
        const char *names;
        int64_t len;
    } all[] = {{NAMES("mov\0\0mpeg2video\0\0\0pcm_f32le\0")},
               {NAMES("mov\0movflags=+faststart\n\0mpeg2video\0\0\0pcm_f32le\0")},
               {NAMES("mov\0\0mpeg4\0\0qmin=31\n\0aac\0aac_coder=fast\nb=32000\n")}};
    char p[512], to[512];
    at(p, "i.mov");
    at(to, "to.mkv");
    for (int k = 0; k < 6; k++) {
        int is_there = k / 2 > 0, has_ranges = k % 2, want = is_there || has_ranges ? 0 : PION_FFMPEG_E_INDEX_LAST;
        int64_t end = 0, info[15];
        char format[PION_FFMPEG_NAME_CAP];
        if (k % 2 == 0) {
            int64_t w = write_file(p, all[k / 2].names, all[k / 2].len);
            OPEN(w);
            put_film(w);
            EQ(pion_ffmpeg_writer_close(w), 0);
        }
        give_file(p, 8);
        CHECK(k / 2 == 2 ? g_file.len < 1 << 15 : g_file.len > 1 << 19);
        const char *path = has_ranges ? "broken.any" : "file.any";
        int64_t r = open_url(url("http", path), "", "", 10000, 0);
        OPEN(r);
        EQ(pion_ffmpeg_reader_info(r, info, format), 2);
        CHECK(info[0] > 1900000);
        EQ(read_all(r, &end), want == 0 ? FRAMES : 0);
        EQ(end, want);
        if (want != 0) {
            says(want, "index");
            says(want, "faststart");
            EQ(read_all(r, &end), 0);
            EQ(end, want);
            EQ(pion_ffmpeg_reader_seek(r, 0), want);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);

        int64_t m = copy_to(to);
        EQ(copy_from(m, url("http", path), "", "", 10000, 0), 0);
        EQ(copy_all(m, info), want);
        if (want != 0) {
            EQ(pion_ffmpeg_remux_step(m, 0, info), want);
            EQ(pion_ffmpeg_remux_stop(m), 0);
            EQ(copy_rest(m, info), PION_FFMPEG_E_EMPTY);
        }
        EQ(pion_ffmpeg_remux_close(m), 0);
        CHECK((access(to, F_OK) == 0) == (want == 0));
        unlink(to);
        m = copy_to(at(to, "to.mov"));
        EQ(pion_ffmpeg_remux_options(m, NAMES("encryption_scheme=cenc-aes-ctr\n") - 1), 0);
        EQ(copy_from(m, url("http", path), "", "", 10000, 0), 0);
        EQ(copy_all(m, info), AVERROR(EINVAL)); // without a key
        EQ(pion_ffmpeg_remux_close(m), 0);
        at(to, "to.mkv");

        for (int copied = NONE; copied <= (PICTURES | SOUND); copied++) {
            if (!takes(PLAIN, k * 4 + copied, 5)) {
                continue;
            }
            int64_t t = turn_to(to, 0, copied);
            const char *from = url("http", path);
            pair_t o = pair("", "");
            EQ(pion_ffmpeg_transcode_input_url(t, from, (int64_t)strlen(from), o.text, o.len, 10000, 0, NULL, 0), 0);
            EQ(turn_start(t, info), want);
            EQ(pion_ffmpeg_transcode_step(t, 0, info), want == 0 ? 0 : PION_FFMPEG_E_STATE); // nothing came that `stop` could keep
            EQ(pion_ffmpeg_transcode_close(t), 0);
            CHECK((access(to, F_OK) == 0) == (want == 0));
            unlink(to);
        }

        if (k % 2 == 0 && takes(PLAIN, k / 2, 3)) { // neither pipes nor parts depend on HTTP range support
            piped_t f = {at(to, "pipe"), g_file.data, g_file.len};
            CHECK(mkfifo(to, 0600) == 0);
            for (int is_look = 0; is_look < 2; is_look++) {
                pthread_t th;
                int64_t got[9], n = 0;
                CHECK(pthread_create(&th, NULL, pipe_it, &f) == 0);
                r = is_look ? pion_ffmpeg_inspect_open(to, (int64_t)strlen(to), NULL, 0, 0, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 0)
                            : open_file(to);
                OPEN(r);
                while (is_look && (end = pion_ffmpeg_inspect_next_packet(r, got)) == 1) {
                    n++;
                }
                EQ(is_look ? n : read_all(r, &end), is_there ? FRAMES : 0);
                EQ(end, is_there ? 0 : PION_FFMPEG_E_INDEX_LAST);
                EQ(is_look ? pion_ffmpeg_inspect_close(r) : pion_ffmpeg_reader_close(r), 0);
                pthread_join(th, NULL);
            }
            EQ(unlink(to), 0);
            at(to, "to.mkv");

            int64_t bell = pion_ffmpeg_bell_new(), parts = pion_ffmpeg_parts_new(bell, "mov", 3, 10000);
            EQ(pion_ffmpeg_parts_give(parts, g_file.data, g_file.len), 1);
            EQ(pion_ffmpeg_parts_end(parts), 0);
            r = pion_ffmpeg_reader_open_parts(parts, (int64_t[PION_FFMPEG_RCFG_CELLS]){1, 1, 0, 0, 0, 0, 1});
            OPEN(r);
            EQ(read_all(r, &end), is_there ? FRAMES : 0);
            EQ(end, is_there ? 0 : PION_FFMPEG_E_INDEX_LAST);
            EQ(pion_ffmpeg_reader_close(r), 0);
            EQ(pion_ffmpeg_parts_close(parts), 0);
            EQ(pion_ffmpeg_bell_close(bell), 0);
        }
        if (k > 0 && k < 4) { // the connection breaks, but not before the index came
            give_file(p, 4);
            r = open_url(url("http", has_ranges ? "half.any" : "ends.any"), "", "", 10000, 0);
            OPEN(r);
            int n = read_all(r, &end);
            CHECK(n > 0 && n < FRAMES);
            EQ(end, AVERROR(EIO));
            EQ(pion_ffmpeg_reader_close(r), 0);
        }
        if (k % 2 == 1) {
            EQ(unlink(p), 0);
        }
    }
}

// All sound lies before the pictures, so it has gone by, and they have not: FFmpeg's buffer still has them. Whoever wants only
// them gets them all, and an end that is one. Whoever wants the sound cannot have it, nor can a copy have the pictures alone,
// since that reads what it passes over too. The film is shorter than a second: for a longer one FFmpeg takes a larger buffer
// from a server once it knows the index, and nothing that went by is in that. How much the buffer has is certain only where
// all came at once.
static void test_index_last_partly(void) {
    enum { SHORT = 24, HEARD = 2 * SHORT * PER * 2 * 4 }; // pictures; bytes of sound, with twice the usual rate
    char p[512], to[512];
    int64_t end = 0, info[15], wcfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS];
    memcpy(wcfg, WCFG, sizeof(wcfg));
    wcfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_RATE] = 2 * RATE;
    at(p, "i.mov");
    int64_t w = pion_ffmpeg_writer_open(p, (int64_t)strlen(p), NAMES("mov\0max_interleave_delta=1\n\0mpeg4\0\0qmin=31\n\0pcm_f32le\0"),
                                        wcfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
    OPEN(w);
    for (int i = 0; i < 3 * SHORT; i++) {
        CHECK((i < 2 * SHORT ? put_sound(w, i) : put_picture(w, i - 2 * SHORT)) >= 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    give_file(p, 8);
    int64_t last = g_file.len / 32768 * 32768; // the pictures and the index lie in the last 32 KiB it reads
    CHECK(HEARD > 1 << 19 && last < HEARD && g_file.len > HEARD);
    for (int kinds = PICTURES; kinds <= (PICTURES | SOUND); kinds++) {
        int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {kinds & PICTURES, kinds >> 1, 0, 0, 0, 0, 1};
        int64_t bell = pion_ffmpeg_bell_new(), parts = pion_ffmpeg_parts_new(bell, "mov", 3, 10000);
        EQ(pion_ffmpeg_parts_give(parts, g_file.data, g_file.len), 1);
        EQ(pion_ffmpeg_parts_end(parts), 0);
        int64_t r = pion_ffmpeg_reader_open_parts(parts, cfg);
        OPEN(r);
        for (int n = kinds == PICTURES ? SHORT : 0, again = 0; again < 2; again++, n = 0) {
            EQ(read_all(r, &end), n);
            EQ(end, kinds == PICTURES ? 0 : PION_FFMPEG_E_INDEX_LAST);
        }
        EQ(pion_ffmpeg_reader_close(r), 0);
        EQ(pion_ffmpeg_parts_close(parts), 0);
        EQ(pion_ffmpeg_bell_close(bell), 0);
    }
    // Only a packet says how large these pictures are, so most containers cannot even begin. The server rests before it sends
    // them, so that they lie in the buffer by themselves.
    pthread_mutex_lock(&g_file.lock);
    g_file.some = last;
    pthread_mutex_unlock(&g_file.lock);
    for (int k = 0; k < 4; k++) {
        at(to, k % 2 == 0 ? "to.mkv" : "to.ts");
        int64_t m = pion_ffmpeg_remux_open(to, (int64_t)strlen(to), "", 0,
                                           k / 2 == 0 ? PION_FFMPEG_COPY_ALL : PION_FFMPEG_COPY_VIDEO, NULL, 0, 0);
        OPEN(m);
        EQ(copy_from(m, url("http", "rests.any"), "", "", 10000, 0), 0);
        EQ(copy_all(m, info), PION_FFMPEG_E_INDEX_LAST);
        says(PION_FFMPEG_E_INDEX_LAST, "faststart");
        EQ(pion_ffmpeg_remux_close(m), 0);
        CHECK(access(to, F_OK) != 0);
    }
    static const char named[] = "\0\0" "0:v\0" "0:a";
    for (int k = 0; k < 8; k++) { // streams that it finds by itself, then named ones
        int64_t t = turn_through(at(to, "to.mkv"), 0, k % 4, k < 4 ? "\0" : named, k < 4 ? 2 : (int64_t)sizeof(named));
        EQ(turn_from(t, url("http", "rests.any"), 0, 10000, 0), 0);
        EQ(turn_start(t, info), PION_FFMPEG_E_INDEX_LAST);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        CHECK(access(to, F_OK) != 0);
    }
    EQ(unlink(p), 0);

    // Pictures alone, and behind them an index that a comment makes longer than any buffer. That nobody has asked for pictures
    // nor for sound is then no reason to say that there are none.
    static char text[900000] = "comment";
    memset(text + 8, 'x', sizeof(text) - 9);
    int64_t cfg[PION_FFMPEG_WCFG_CELLS] = {1, W, H, FPS, 1, 200000, 1}, none[PION_FFMPEG_WCFG_CELLS] = {0};
    w = pion_ffmpeg_writer_open(p, (int64_t)strlen(p), NAMES("mp4\0\0mpeg4\0\0"), cfg, text, sizeof(text), (int64_t[2]){1}, NULL, 0);
    OPEN(w);
    for (int i = 0; i < 5; i++) {
        CHECK(put_picture(w, i) >= 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
    give_file(p, 8);
    EQ(unlink(p), 0);
    if (g_flv_len == 0) {
        return; // no FLV in this build, which is said at the start
    }
    at(to, "to.flv");
    int64_t t = pion_ffmpeg_transcode_open(1);
    OPEN(t);
    EQ(pion_ffmpeg_transcode_output(NULL, t, to, (int64_t)strlen(to), 0, NAMES("\0\0\0\0"), none, "\0", 2, NULL, 0, (int64_t[2]){0},
                                    NULL, 0, 0), 0);
    EQ(turn_from(t, url("http", "file.any"), 0, 10000, 0), 0);
    EQ(turn_start(t, info), PION_FFMPEG_E_INDEX_LAST);
    EQ(pion_ffmpeg_transcode_close(t), 0);
}

// While it waits for the server without a limit: stopped, closed, left. While it connects: too late, cancelled, closed.
static void test_turn_ends_waiting(void) {
    char p[512];
    int64_t info[4];
    pthread_t th;
    for (int k = 0; k < 3; k++) {
        int64_t outlet = k < 2 ? 0 : pion_ffmpeg_outlet_new(INT64_C(1) << 22, 60000);
        int64_t t = turn_to(k < 2 ? at(p, "stopped.mkv") : NULL, outlet, k == 1 ? SOUND : NONE);
        EQ(turn_from(t, url("http", "stall"), 0, 0, 1), 0);
        EQ(pion_ffmpeg_transcode_start(t, "", 1, 0), 0);
        for (info[0] = 0; info[0] == 0;) { // there is something to keep
            EQ(pion_ffmpeg_transcode_step(t, 20, info), 1);
        }
        later_t l = k == 0 ? (later_t){t, 7} : k == 1 ? (later_t){t, 6} : (later_t){outlet, 5};
        CHECK(pthread_create(&th, NULL, later, &l) == 0);
        EQ(turn_all(t, info), k == 0 ? 0 : k == 1 ? PION_FFMPEG_E_BAD_HANDLE : PION_FFMPEG_E_OUTLET_CLOSED);
        CHECK(now_ms() - atomic_load(&g_ended_at) < 2000);
        pthread_join(th, NULL);
        EQ(pion_ffmpeg_transcode_close(t), k == 1 ? PION_FFMPEG_E_BAD_HANDLE : 0);
        if (k == 0) {
            int first = -1, n = in_order(open_file(p), &first);
            CHECK(first == 0 && n > 3 && n < FRAMES - 5);
            EQ(unlink(p), 0);
        }
        CHECK(access(p, F_OK) != 0);
    }
    for (int k = 0; k < 3; k++) {
        int64_t t = turn_to(p, 0, NONE);
        later_t l = k == 2 ? (later_t){t, 6} : (later_t){pion_ffmpeg_cancel_new(), 0};
        CHECK(k == 0 || pthread_create(&th, NULL, later, &l) == 0);
        EQ(turn_from(t, url("http", "silent"), k == 2 ? 0 : l.h, k == 0 ? 300 : 0, 0),
           k == 0 ? PION_FFMPEG_E_NET_TIMEOUT : k == 1 ? PION_FFMPEG_E_NET_CANCELLED : PION_FFMPEG_E_BAD_HANDLE);
        CHECK(k == 0 || pthread_join(th, NULL) == 0);
        if (k < 2) {
            EQ(turn_from(t, url("http", "film.ts"), 0, 1000, 0), PION_FFMPEG_E_STATE); // over
            EQ(pion_ffmpeg_transcode_start(t, "", 1, 0), PION_FFMPEG_E_STATE);
            EQ(pion_ffmpeg_transcode_close(t), 0);
            EQ(pion_ffmpeg_cancel_close(l.h), 0);
        }
    }
    // Stopped before there was anything.
    int64_t t = turn_to(p, 0, NONE);
    EQ(turn_from(t, url("http", "film.ts"), 0, 5000, 0), 0);
    EQ(pion_ffmpeg_transcode_stop(t), 0);
    EQ(turn_start(t, info), PION_FFMPEG_E_EMPTY);
    EQ(pion_ffmpeg_transcode_close(t), 0);
    CHECK(access(p, F_OK) != 0);
}

// `stop` keeps all that came, also what waited for its turn behind the server's silence; but a filter without an end does
// not keep it from ending.
static void test_turn_stopped(void) {
    char p[512];
    at(p, "all.mkv");
    for (int k = 0; k < 5; k++) {
        int64_t info[4], t = k < 4 ? turn_to(p, 0, k) : turn_through(p, 0, NONE, "\0apad", 6);
        EQ(turn_from(t, url("http", "stall"), 0, 0, 1), 0);
        EQ(pion_ffmpeg_transcode_start(t, "", 1, 0), 0);
        int64_t since = now_ms(), moved = since, last = 0;
        while (now_ms() - moved < (last > 0 ? 400 : 5000)) {
            EQ(pion_ffmpeg_transcode_step(t, 20, info), 1);
            moved = info[0] != last ? now_ms() : moved;
            last = info[0];
            CHECK(now_ms() - since < 30000);
        }
        EQ(pion_ffmpeg_transcode_stop(t), 0);
        since = now_ms();
        EQ(turn_all(t, info), 0);
        CHECK(now_ms() - since < 10000);
        EQ(info[3], 0);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        int first = -1, n = in_order(open_file(p), &first);
        EQ(first, 0);
        CHECK(k == 4 || (n > 25 && n < FRAMES - 5));
        EQ(unlink(p), 0);
    }
}

static void test_turn_refused(void) {
    char p[512];
    at(p, "refused.mkv");
    static const struct {
        const char *path, *protocols, *options, *part;
        int32_t why;
    } T[] = {
        {"secure", "http,tcp", "", "s\" is not on the list", PION_FFMPEG_E_NET_NOT_ALLOWED},
        {"film.ts", "udp,tcp", "", "\"http\"", PION_FFMPEG_E_NET_NOT_ALLOWED},
        {"film.ts", "", "probesize=5000\n", "input", PION_FFMPEG_E_INPUT_OPTION},
        {"film.ts", "", "nothing=1\n", "", PION_FFMPEG_E_BAD_OPTION},
        {"garbage", "", "", "", 0},
    };
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        int64_t t = turn_to(p, 0, NONE);
        pair_t o = pair(T[i].protocols, T[i].options);
        const char *from = url("http", T[i].path);
        int32_t rc = pion_ffmpeg_transcode_input_url(t, from, (int64_t)strlen(from), o.text, o.len, 5000, 0, NULL, 0);
        CHECK(rc < 0 && (T[i].why == 0 || rc == T[i].why));
        says(rc, T[i].part);
        EQ(pion_ffmpeg_transcode_close(t), 0);
        CHECK(access(p, F_OK) != 0);
    }
    int64_t t = turn_to(p, 0, NONE);
    EQ(pion_ffmpeg_transcode_input_url(t, "", 0, "\0", 2, 0, 0, NULL, 0), PION_FFMPEG_E_BAD_ARG);
    EQ(pion_ffmpeg_transcode_close(t), 0);
    t = turn_to(p, 0, NONE);
    EQ(turn_from(t, url("http", "film.ts"), 0, 5000, 0), 0);
    EQ(turn_from(t, url("http", "film.ts"), 0, 5000, 0), PION_FFMPEG_E_BAD_ARG); // there is one
    EQ(pion_ffmpeg_transcode_input(t, NULL, 0, (const uint8_t *)"RIFF", 4, 0, PION_FFMPEG_UNKNOWN, 0, NULL, 0), PION_FFMPEG_E_BAD_ARG); // nor a file
    EQ(pion_ffmpeg_transcode_close(t), 0);
    EQ(turn_from(t, url("http", "film.ts"), 0, 5000, 0), PION_FFMPEG_E_BAD_HANDLE);
}

// Stopped, closed or left at any moment; every connection and file is closed then.
static void test_turn_races(void) {
    char p[512];
    at(p, "race.mkv");
    turned_are_gone();
    int before = open_files();
    for (int i = 0; i < 60; i++) {
        if (!has_try(i / 3)) {
            continue;
        }
        int kind = 5 + i % 3;
        int64_t info[4], outlet = kind == 5 ? pion_ffmpeg_outlet_new(INT64_C(1) << 22, 1000) : 0;
        int64_t t = turn_to(kind == 5 ? NULL : p, outlet, i % 4);
        moment_t l = {{kind == 5 ? outlet : t, kind}, i / 3 % 12};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, at_a_moment, &l) == 0);
        int32_t rc = turn_from(t, url("http", i % 5 == 0 ? "stall" : i % 5 == 1 ? "half" : "later"), 0, 200, 1);
        rc = rc == 0 ? turn_start(t, info) : rc;
        CHECK(rc <= 0);
        CHECK(kind != 6 || rc != PION_FFMPEG_E_STATE);
        pthread_join(th, NULL);
        EQ(kind == 6 ? 0 : pion_ffmpeg_transcode_close(t), 0);
        CHECK(kind == 5 || (access(p, F_OK) == 0) == (rc == 0));
        unlink(p);
    }
    turned_are_gone();
    int after = before + 1;
    for (int i = 0; i < 300 && (after = open_files()) > before; i++) {
        sleep_ms(10);
    }
    CHECK(after <= before);
}

static uint8_t *read_film_file(const char *path, int64_t *len) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    CHECK(fseek(f, 0, SEEK_END) == 0);
    long n = ftell(f);
    CHECK(n > 0 && fseek(f, 0, SEEK_SET) == 0);
    uint8_t *buf = malloc((size_t)n);
    CHECK(buf != NULL && fread(buf, 1, (size_t)n, f) == (size_t)n && fclose(f) == 0);
    *len = (int64_t)n;
    return buf;
}

static void write_film_file(const char *path, const uint8_t *buf, int64_t len) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(buf, 1, (size_t)len, f) == (size_t)len && fclose(f) == 0);
}

// Each test has servers of its own on ports of its own, so several of these programs can share the tests over a directory.
int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    unsetenv("http_proxy");
    if (argc >= 3 && strcmp(argv[1], "--make-films") == 0) {
        char path[512];
        int64_t w = write_file(NULL, NAMES(TS));
        OPEN(w);
        put_film(w);
        uint8_t *film = NULL;
        int64_t len = pion_ffmpeg_writer_take(w, &film);
        CHECK(len > 0);
        EQ(pion_ffmpeg_writer_close(w), 0);
        snprintf(path, sizeof(path), "%s/film.ts", argv[2]);
        write_film_file(path, film, len);
        pion_ffmpeg_free(film);
        w = write_file(NULL, NAMES("flv\0\0flv\0\0g=12\nsc_threshold=1000000000\0" AAC));
        if (w > 0) {
            put_film(w);
            uint8_t *flv = NULL;
            int64_t flv_len = pion_ffmpeg_writer_take(w, &flv);
            CHECK(flv_len > 0);
            EQ(pion_ffmpeg_writer_close(w), 0);
            snprintf(path, sizeof(path), "%s/film.flv", argv[2]);
            write_film_file(path, flv, flv_len);
            pion_ffmpeg_free(flv);
        }
        return 0;
    }
    snprintf(g_dir, sizeof(g_dir), "%s/pion-ffmpeg-net-XXXXXX", getenv("TMPDIR") != NULL ? getenv("TMPDIR") : "/tmp");
    CHECK(mkdtemp(g_dir) != NULL);
    int loaded_films = 0;
    if (argc >= 3 && argv[2][0] != 0) {
        char path[512];
        snprintf(path, sizeof(path), "%s/film.ts", argv[2]);
        g_film = read_film_file(path, &g_film_len);
        CHECK(g_film != NULL);
        snprintf(path, sizeof(path), "%s/film.flv", argv[2]);
        g_flv = read_film_file(path, &g_flv_len);
        if (g_flv == NULL) {
            printf("skipped: FLV and RTMP, not in this build\n");
        }
        loaded_films = 1;
    } else {
        int64_t w = write_file(NULL, NAMES(TS));
        OPEN(w);
        put_film(w);
        uint8_t *film = NULL;
        g_film_len = pion_ffmpeg_writer_take(w, &film);
        CHECK(g_film_len > 0);
        g_film = film;
        EQ(pion_ffmpeg_writer_close(w), 0);
        w = write_file(NULL, NAMES("flv\0\0flv\0\0g=12\nsc_threshold=1000000000\0" AAC));
        if (w > 0) {
            put_film(w);
            g_flv_len = pion_ffmpeg_writer_take(w, &g_flv);
            CHECK(g_flv_len > 0);
            EQ(pion_ffmpeg_writer_close(w), 0);
        } else {
            printf("skipped: FLV and RTMP, not in this build\n");
        }
    }
    int fd = listen_at(&g_port);
    pthread_t t;
    CHECK(pthread_create(&t, NULL, accept_all, &fd) == 0);
#define RUN(f)                                                                                                         \
    do {                                                                                                               \
        if (argc > 1 && !is_mine(argv[1], __LINE__)) {                                                                 \
            break;                                                                                                     \
        }                                                                                                              \
        int64_t t_ = now_ms();                                                                                         \
        f();                                                                                                           \
        printf("ok %s %lld ms\n", #f, (long long)(now_ms() - t_));                                                     \
        fflush(stdout);                                                                                                \
    } while (0)
    // Those that wait longest come first, so that no process is left alone with one of them.
    RUN(test_tee);
    RUN(test_turn_breaks);
    RUN(test_copy_quiet);
    RUN(test_ends_waiting);
    RUN(test_copy_breaks);
    RUN(test_turn_stopped);
    RUN(test_copy_races);
    RUN(test_named);
    RUN(test_reads);
    RUN(test_refused);
    RUN(test_strays);
    RUN(test_bad_servers);
    RUN(test_gone);
    RUN(test_pushes);
    RUN(test_no_way_round);
    RUN(test_secrets);
    RUN(test_races);
    RUN(test_rtsp_push);
    RUN(test_tls);
    RUN(test_copies);
    RUN(test_copy_ends_waiting);
    RUN(test_copy_left);
    RUN(test_copy_pictures_late);
    RUN(test_copy_refused);
    RUN(test_broken);
    RUN(test_copy_flac);
    RUN(test_copy_about);
    RUN(test_copy_extras);
    RUN(test_copy_bare);
    RUN(test_copy_half);
    RUN(test_copy_odd);
    RUN(test_copy_keyless);
    RUN(test_turns);
    RUN(test_turn_broken_off);
    RUN(test_index_last);
    RUN(test_index_last_partly);
    RUN(test_turn_ends_waiting);
    RUN(test_turn_refused);
    RUN(test_turn_races);
    atomic_store(&g_stop, 1);
    pthread_join(t, NULL);
    if (loaded_films) {
        free(g_film);
        free(g_flv);
    } else {
        pion_ffmpeg_free(g_film);
        pion_ffmpeg_free(g_flv);
    }
    free(g_file.data);
    CHECK(rmdir(g_dir) == 0);
    return 0;
}
