// Reads the real screen, and on Linux the real sound server, of the machine it runs on: draws numbers and plays beeps
// itself, notes when, and looks where the reader puts them. Leaves out what the machine does not have, unless
// PION_FFMPEG_DEVICES_REQUIRE names it (`screen`, `sound`). PION_FFMPEG_DEVICES_SECONDS: how long; 8 unless given.
//
//   cc -std=c11 pion_ffmpeg_devices.c pion_ffmpeg_devices_test.c ../../ffmpeg/native/pion_ffmpeg.c <FFmpeg, avdevice>
//
// macOS: with the two .m files of this directory, without avdevice. GitHub's machines there have a screen and a microphone
// that hears nothing. PION_FFMPEG_DEVICES_LOOP names a sound device that gives what is played to it (such as BlackHole):
// then the beeps are looked for too.
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "../../ffmpeg/native/pion_ffmpeg.h"
#include "pion_ffmpeg_devices.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include "pion_ffmpeg_devices_test_mac.h"
#else
#include <dlfcn.h>
#endif

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fflush(stdout);                                                                                            \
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
            fflush(stdout);                                                                                            \
            fprintf(stderr, "%s:%d: %s = %lld (%s), want %lld\n", __FILE__, __LINE__, #got, g_, why_, w_);             \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

// The clock of pion_ffmpeg.c.
static int64_t now_us(void) {
#if defined(_WIN32)
    LARGE_INTEGER n, f;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&n);
    return n.QuadPart / f.QuadPart * 1000000 + n.QuadPart % f.QuadPart * 1000000 / f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
#endif
}

static void sleep_until(int64_t us) {
    int64_t left;
    while ((left = us - now_us()) > 0) {
#if defined(_WIN32)
        Sleep(left > 20000 ? (DWORD)((left - 16000) / 1000) : 0);
#else
        struct timespec t = {left / 1000000, left % 1000000 * 1000};
        nanosleep(&t, NULL);
#endif
    }
}

// ---------------------------------------------------------------------------------------------
// What is on the screen and on the speaker
// ---------------------------------------------------------------------------------------------

enum { EVERY_US = 200000, MOST = 4096, SIDE = 160 };

static atomic_int g_over;
static atomic_int g_drawn;            // numbers drawn so far
static _Atomic int64_t g_when[MOST];  // when each was
static atomic_int g_played;
static _Atomic int64_t g_heard[MOST]; // when each beep came out

// The number as a colour that no neighbour has, and that no desktop shows by chance: red and blue add up to 255.
static uint32_t colour_of(int n) { return ((uint32_t)(n * 37 % 256) << 16) | ((uint32_t)(n / 7 * 16 % 256) << 8) | (uint32_t)(255 - n * 37 % 256); }

#if defined(_WIN32)
static HWND g_window;
static int screen_open(void) {
    WNDCLASSA c = {.lpfnWndProc = DefWindowProcA, .hInstance = GetModuleHandleA(NULL), .lpszClassName = "pion_numbers"};
    RegisterClassA(&c);
    g_window = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, "pion_numbers", "", WS_POPUP | WS_VISIBLE, 0, 0,
                               SIDE, SIDE, NULL, NULL, c.hInstance, NULL);
    return g_window != NULL;
}
static void screen_fill(uint32_t rgb) {
    MSG m;
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
        DispatchMessageA(&m);
    }
    HDC dc = GetDC(g_window);
    HBRUSH b = CreateSolidBrush(RGB(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255));
    RECT r = {0, 0, SIDE, SIDE};
    FillRect(dc, &r, b);
    DeleteObject(b);
    ReleaseDC(g_window, dc);
    GdiFlush();
}
static void screen_close(void) { DestroyWindow(g_window); }
#elif !defined(__APPLE__)
static struct {
    void *(*open)(const char *);
    unsigned long (*root)(void *);
    void *(*gc)(void *, unsigned long, unsigned long, void *);
    int (*mode)(void *, void *, int);
    int (*colour)(void *, void *, unsigned long);
    int (*fill)(void *, unsigned long, void *, int, int, unsigned, unsigned);
    int (*sync)(void *, int);
    int (*close)(void *);
} x;
static void *g_display, *g_gc;
static int screen_open(void) {
    void *lib = dlopen("libX11.so.6", RTLD_NOW);
    static const char *const NAMES[] = {"XOpenDisplay", "XDefaultRootWindow", "XCreateGC", "XSetSubwindowMode",
                                        "XSetForeground", "XFillRectangle", "XSync", "XCloseDisplay"};
    if (lib == NULL) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
        void *p = dlsym(lib, NAMES[i]);
        CHECK(p != NULL);
        memcpy((char *)&x + i * sizeof(p), &p, sizeof(p));
    }
    g_display = x.open(NULL);
    if (g_display == NULL) {
        return 0;
    }
    g_gc = x.gc(g_display, x.root(g_display), 0, NULL);
    x.mode(g_display, g_gc, 1); // over the windows, too
    return 1;
}
static void screen_fill(uint32_t rgb) {
    x.colour(g_display, g_gc, rgb);
    x.fill(g_display, x.root(g_display), g_gc, 0, 0, SIDE, SIDE);
    x.sync(g_display, 0);
}
static void screen_close(void) { x.close(g_display); }
#endif

static void *draw(void *arg) {
    if (!screen_open()) {
        atomic_store(&g_drawn, -1);
        return arg;
    }
    int64_t from = now_us();
    for (int n = 0; n < MOST && !atomic_load(&g_over); n++) {
        // Not in step with the rate of the pictures, or each would be off by the same.
        sleep_until(from + (int64_t)n * EVERY_US + n * 7919 % 16667);
        int64_t before = now_us();
        screen_fill(colour_of(n));
        atomic_store(&g_when[n], (before + now_us()) / 2);
        atomic_store(&g_drawn, n + 1);
    }
    screen_close();
    return arg;
}

#if defined(__APPLE__)
// The same beeps, each told to come out at a time that is known.
static void *play(void *arg) {
    const char *loop = getenv("PION_FFMPEG_DEVICES_LOOP");
    if (loop == NULL || !sound_open(loop)) {
        atomic_store(&g_played, -1);
        return arg;
    }
    int64_t from = now_us() + 500000;
    for (int n = 0; n < MOST && !atomic_load(&g_over); n++) {
        int64_t at = from + n * INT64_C(500000);
        sound_beep(at);
        atomic_store(&g_heard[n], at);
        atomic_store(&g_played, n + 1);
        sleep_until(at - 200000);
    }
    sound_close();
    return arg;
}
#elif !defined(_WIN32)
typedef struct spec {
    int format;
    uint32_t rate;
    uint8_t channels;
} spec_t;
typedef struct attr {
    uint32_t most, target, prebuf, least, fragment;
} attr_t;

// A beep of 100 ms twice a second, with a note of when each comes out of the speaker.
static void *play(void *arg) {
    void *lib = dlopen("libpulse-simple.so.0", RTLD_NOW), *p[3] = {NULL, NULL, NULL};
    void *(*open)(const char *, const char *, int, const char *, const char *, const spec_t *, const void *, const attr_t *, int *);
    int (*give)(void *, const void *, size_t, int *);
    uint64_t (*latency)(void *, int *);
    static const char *const NAMES[] = {"pa_simple_new", "pa_simple_write", "pa_simple_get_latency"};
    for (int i = 0; i < 3; i++) {
        p[i] = lib == NULL ? NULL : dlsym(lib, NAMES[i]);
    }
    memcpy(&open, &p[0], sizeof(open));
    memcpy(&give, &p[1], sizeof(give));
    memcpy(&latency, &p[2], sizeof(latency));
    const spec_t spec = {3 /* S16LE */, 48000, 2};
    const attr_t attr = {UINT32_MAX, 48000 * 4 / 20, 0, 48000 * 4 / 100, UINT32_MAX};
    int e = 0;
    void *s = p[0] == NULL ? NULL : open(NULL, "pion_ffmpeg_devices", 1, NULL, "beep", &spec, NULL, &attr, &e);
    if (s == NULL) {
        atomic_store(&g_played, -1);
        return arg;
    }
    static int16_t pcm[960];
    for (int k = 0; !atomic_load(&g_over); k++) { // 10 ms each
        int n = k / 50, in = k % 50;
        if (in == 25 && n < MOST) {
            atomic_store(&g_heard[n], now_us() + (int64_t)latency(s, &e));
            atomic_store(&g_played, n + 1);
        }
        for (int i = 0; i < 480; i++) {
            pcm[2 * i] = pcm[2 * i + 1] = in >= 25 && in < 35 ? (int16_t)(12000 * sin(i * 2 * 3.14159265358979 / 48)) : 0;
        }
        if (give(s, pcm, sizeof(pcm), &e) < 0) {
            break;
        }
    }
    return arg; // the server drops the rest with the process
}
#endif

// ---------------------------------------------------------------------------------------------
// Opening
// ---------------------------------------------------------------------------------------------

typedef struct screen {
    char format[32], id[1024];
    int x, y, w, h;
} screen_t;

// Whether a pixel is number `n`, as far as the way through YUV lets it be.
static int is_number(int n, const uint8_t *p) {
    uint32_t c = colour_of(n);
    return abs((int)(c >> 16) - p[0]) < 7 && abs((int)(c >> 8 & 255) - p[1]) < 7 && abs((int)(c & 255) - p[2]) < 7;
}

// The default of `kind`, or the one that PION_FFMPEG_DEVICES_LOOP names; 0 = there is none.
static int pick(int kind, screen_t *to) {
    char *text = NULL;
    int n = pion_ffmpeg_devices_list(kind, &text), found = 0;
    CHECK(n >= 0 && (n == 0) == (text == NULL));
    for (char *line = text; line != NULL && *line != 0;) {
        char *end = strchr(line, '\n');
        CHECK(end != NULL);
        *end = 0;
        printf("  %s\n", line);
        char *f[4] = {line};
        for (int i = 1; i < 4; i++) {
            f[i] = strchr(f[i - 1], '\t');
            CHECK(f[i] != NULL);
            *f[i]++ = 0;
        }
        const char *loop = kind == PION_FFMPEG_DEVICES_MICROPHONE ? getenv("PION_FFMPEG_DEVICES_LOOP") : NULL;
        if (!found || (loop != NULL ? strcmp(f[1], loop) == 0 : strcmp(f[3], "1") == 0)) {
            snprintf(to->format, sizeof(to->format), "%s", f[0]);
            snprintf(to->id, sizeof(to->id), "%s", f[1]);
            found = 1;
        }
        line = end + 1;
    }
    pion_ffmpeg_devices_free(text);
    if (found && kind == PION_FFMPEG_DEVICES_SCREEN) {
        char *place = strchr(to->id, ' ');
        CHECK(place != NULL && sscanf(place + 1, "%d,%d,%dx%d", &to->x, &to->y, &to->w, &to->h) == 4);
        *place = 0;
    }
    return found;
}

static int64_t open_both(const screen_t *screen, const screen_t *sound, int w, int h, int fps) {
    char text[2200];
    int64_t cells[2 * PION_FFMPEG_DCFG_CELLS] = {0}, cfg[PION_FFMPEG_RCFG_CELLS] = {0};
    size_t len = 0;
    int n = 0;
    const screen_t *of[2] = {screen, sound};
    for (int i = 0; i < 2; i++) {
        if (of[i] == NULL) {
            continue;
        }
        int64_t *d = cells + (ptrdiff_t)n++ * PION_FFMPEG_DCFG_CELLS;
        d[PION_FFMPEG_DCFG_SOUND] = i;
        d[PION_FFMPEG_DCFG_WIDTH] = i == 0 ? w : 0;
        d[PION_FFMPEG_DCFG_HEIGHT] = i == 0 ? h : 0;
        d[PION_FFMPEG_DCFG_FPS] = fps;
        d[PION_FFMPEG_DCFG_FPS_DEN] = 1;
        d[PION_FFMPEG_DCFG_X] = of[i]->x;
        d[PION_FFMPEG_DCFG_Y] = of[i]->y;
        d[PION_FFMPEG_DCFG_SILENT_US] = 5000000;
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s", of[i]->format) + 1;
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s", of[i]->id) + 1;
    }
    cfg[PION_FFMPEG_RCFG_VIDEO] = 1;
    cfg[PION_FFMPEG_RCFG_AUDIO] = 1;
    return pion_ffmpeg_reader_open_devices(text, (int64_t)len, cells, n, cfg);
}

typedef struct off {
    int n;
    double least, most, sum;
} off_t_;
static void add(off_t_ *o, double ms) {
    o->least = o->n == 0 || ms < o->least ? ms : o->least;
    o->most = o->n == 0 || ms > o->most ? ms : o->most;
    o->sum += ms;
    o->n++;
}

static int is_required(const char *what) {
    const char *r = getenv("PION_FFMPEG_DEVICES_REQUIRE");
    return r != NULL && strstr(r, what) != NULL;
}

// Where the numbers and the beeps come out, against when they were drawn and played.
// A single one can be off by a whole picture: a drawing that comes some ms late just misses the look at the screen and is
// in the next picture. That was so for 2 of 601 in a recording of ten minutes (28 ms instead of 5, no picture missing,
// those before and after at 5), so the means are compared.
static void test_when(const screen_t *screen, const screen_t *sound, int fps, double seconds) {
    int beeps = atomic_load(&g_played) > 0;
    int64_t from = now_us();
    int64_t h = open_both(screen, sound, screen->w, screen->h, fps);
    if (h <= 0) {
        EQ(h, 1);
    }
    double opened = (double)(now_us() - from) / 1e3;
    int64_t stats[PION_FFMPEG_CAPTURE_CELLS], end = 0;
    EQ(pion_ffmpeg_reader_capture(h, stats), 0);
    int64_t zero = stats[PION_FFMPEG_CAPTURE_STARTED_US];
    off_t_ seen = {0}, heard = {0};
    int frames = 0, number = -1, width = 0, height = 0;
    double quiet = 0;
    int64_t stopped = 0, sound_end = 0, last_beep = 0, samples = 0;
    for (;;) {
        uint8_t *b = NULL;
        int64_t in[9], n = pion_ffmpeg_reader_next(h, &b, in);
        if (n <= 0) {
            EQ(n, 0);
            break;
        }
        if (stopped == 0 && in[1] >= seconds * 1e6) {
            stopped = now_us();
            EQ(pion_ffmpeg_reader_capture_end(h), 0);
        }
        if (in[0] == PION_FFMPEG_KIND_VIDEO) {
            const uint8_t *p = b + ((int64_t)(SIDE / 2) * in[3] + SIDE / 4) * 4;
            int next = number;
            for (int i = 0, all = atomic_load(&g_drawn); i < all; i++) { // the last with that colour before its time
                if (is_number(i, p) && atomic_load(&g_when[i]) - zero < in[1] + 100000 && i > next) {
                    next = i;
                }
            }
            if (next != number && number >= 0) {
                add(&seen, (double)(in[1] - (atomic_load(&g_when[next]) - zero)) / 1e3);
            }
            number = next;
            width = (int)in[3];
            height = (int)in[4];
            frames++;
            end = in[1] + in[2];
        } else {
            sound_end = in[1] + in[2];
            samples += in[7] * 1000000 / in[5];
            const int16_t *p = (const int16_t *)b;
            for (int64_t i = 0; i < in[7]; i++, quiet += 1.0 / (double)in[5]) {
                if (abs(p[i * in[6]]) < 2000) {
                    continue;
                }
                int64_t at = in[1] + i * 1000000 / in[5];
                for (int k = 0, all = atomic_load(&g_played); quiet > 0.2 && k < all; k++) {
                    double off = (double)(at - (atomic_load(&g_heard[k]) - zero)) / 1e3;
                    if (fabs(off) < 240) {
                        last_beep = atomic_load(&g_heard[k]);
                        add(&heard, off);
                    }
                }
                quiet = 0;
            }
        }
        pion_ffmpeg_free(b);
    }
    double ended = (double)(now_us() - stopped) / 1e3;
    EQ(pion_ffmpeg_reader_capture(h, stats), 0);
    from = now_us();
    EQ(pion_ffmpeg_reader_close(h), 0);
    printf("%s %dx%d at %d: opened in %.0f ms, ended in %.0f ms, closed in %.0f ms, %.1f pictures a second, dropped %" PRId64 "/%" PRId64 ", missing %" PRId64
           "/%" PRId64 "\n",
           screen->format, width, height, fps, opened, ended, (double)(now_us() - from) / 1e3, frames / ((double)end / 1e6),
           stats[PION_FFMPEG_CAPTURE_DROPPED_FRAMES], stats[PION_FFMPEG_CAPTURE_DROPPED_SAMPLES],
           stats[PION_FFMPEG_CAPTURE_MISSING_FRAMES], stats[PION_FFMPEG_CAPTURE_MISSING_SAMPLES]);
    if (seen.n == 0) {
        printf("  none of the numbers was seen\n");
    }
    printf("  pictures %+.1f to %+.1f ms, mean %+.1f (%d)\n", seen.least, seen.most, seen.sum / seen.n, seen.n);
    CHECK(width == screen->w && height == screen->h);
    CHECK(seen.n > seconds * 1e6 / EVERY_US / 2);
    if (sound != NULL) {
        if (beeps) {
            printf("  sound    %+.1f to %+.1f ms, mean %+.1f (%d)\n", heard.least, heard.most, heard.sum / heard.n, heard.n);
        } else {
            printf("  sound    %.1f ms of it, without a beep\n", (double)samples / 1e3);
        }
        // The end: pictures and sound go to the moment it was asked for, and the last beep before it is there.
        double sound_left = (double)(stopped - zero - sound_end) / 1e3, left = (double)(stopped - zero - end) / 1e3;
        printf("  end      pictures %+.1f ms before the moment asked for, sound %+.1f ms\n", left, sound_left);
        CHECK(fabs(sound_left) < 40 && left < 60 && left > -40);
        for (int k = 0, all = atomic_load(&g_played); k < all; k++) {
            int64_t at = atomic_load(&g_heard[k]);
            CHECK(at > stopped - 40000 || at <= last_beep);
        }
        CHECK(ended < 1000);
        CHECK(llabs(samples - sound_end) < 40000); // by its samples it is as long as by its times
        if (beeps) {
            CHECK(heard.n > seconds);
            CHECK(fabs(heard.sum / heard.n - seen.sum / seen.n) < 40);
        }
    }
}

// Pictures go on coming while nothing on the screen changes, and are not taken for missing.
static void test_still(const screen_t *screen, double seconds) {
    int64_t h = open_both(screen, NULL, screen->w, screen->h, 30);
    if (h <= 0) {
        EQ(h, 1);
    }
    int frames = 0;
    int64_t end = 0;
    while ((double)end < seconds * 1e6) {
        uint8_t *b = NULL;
        int64_t in[9], n = pion_ffmpeg_reader_next(h, &b, in);
        if (n <= 0) {
            EQ(n, 1);
        }
        pion_ffmpeg_free(b);
        frames++;
        end = in[1] + in[2];
    }
    int64_t stats[PION_FFMPEG_CAPTURE_CELLS];
    EQ(pion_ffmpeg_reader_capture(h, stats), 0);
    EQ(pion_ffmpeg_reader_close(h), 0);
    printf("a screen that stands still: %d pictures in %.1f s, missing %" PRId64 "\n", frames, (double)end / 1e6, stats[PION_FFMPEG_CAPTURE_MISSING_FRAMES]);
    CHECK(frames > seconds * 30 * 0.8);
}

#if defined(__APPLE__)
// A part that does not lie on the screen is refused before anything is read, whatever its numbers add up to.
static void test_parts(const screen_t *screen) {
    const int w = screen->w, h = screen->h;
    const int bad[][4] = {{-1, 0, 64, 64}, {0, -1, 64, 64}, {INT_MAX, 0, 64, 64}, {0, INT_MAX, 64, 64}, {INT_MIN, INT_MIN, 64, 64},
                          {w - 63, 0, 64, 64}, {0, h - 63, 64, 64}, {0, 0, w + 2, 64}, {0, 0, 64, h + 2}, {1, 0, 0, 0}};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        screen_t s = *screen;
        s.x = bad[i][0];
        s.y = bad[i][1];
        EQ(open_both(&s, NULL, bad[i][2], bad[i][3], 30), PION_FFMPEG_E_DEVICE_MODE);
    }
    screen_t none = *screen;
    snprintf(none.id, sizeof(none.id), "%llu", (1ULL << 32) + strtoull(screen->id, NULL, 10)); // not the one of the lower 32 bits
    EQ(open_both(&none, NULL, 64, 64, 30), -ENOENT);
}

// Closed in the middle of a picture, again and again: nobody waits for somebody who waits for them.
static void test_closing(const screen_t *screen, const screen_t *sound) {
    double most = 0;
    for (int i = 0; i < 12; i++) {
        int64_t h = open_both(screen, i % 2 ? sound : NULL, screen->w, screen->h, 60);
        if (h <= 0) {
            EQ(h, 1);
        }
        sleep_until(now_us() + 20000 + i * 1700);
        int64_t from = now_us();
        EQ(pion_ffmpeg_reader_close(h), 0);
        double took = (double)(now_us() - from) / 1e3;
        most = took > most ? took : most;
    }
    printf("closed 12 times in the middle, in %.0f ms at most\n", most);
    CHECK(most < 2000); // after 5 s it lets go of a device that hangs
}
#endif

// How many pictures a second there are at best: asks for more than anybody can give.
static void measure(const screen_t *screen, int w, int h, double seconds) {
    if (w > screen->w || h > screen->h) {
        return;
    }
    int64_t r = open_both(screen, NULL, w, h, 240);
    if (r <= 0) {
        EQ(r, 1);
    }
    int frames = 0;
    int64_t from = now_us();
    while ((double)(now_us() - from) < seconds * 1e6) {
        uint8_t *b = NULL;
        int64_t in[9];
        CHECK(pion_ffmpeg_reader_next(r, &b, in) > 0);
        pion_ffmpeg_free(b);
        frames++;
    }
    int64_t stats[PION_FFMPEG_CAPTURE_CELLS];
    EQ(pion_ffmpeg_reader_capture(r, stats), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    printf("%s %dx%d, as fast as it goes: %.0f pictures a second, %.0f of them read\n", screen->format, w, h,
           (double)(frames + stats[PION_FFMPEG_CAPTURE_DROPPED_FRAMES]) / seconds, frames / seconds);
}

// Whether a recording can be read to its end, has pictures of the size `WxH`, and sound.
static int look_at_file(const char *path, const char *size) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {0}, in[9], n;
    cfg[PION_FFMPEG_RCFG_VIDEO] = cfg[PION_FFMPEG_RCFG_AUDIO] = 1;
    int64_t h = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(h > 0);
    int pictures = 0;
    int64_t samples = 0;
    uint8_t *b = NULL;
    while ((n = pion_ffmpeg_reader_next(h, &b, in)) > 0) {
        if (in[0] == PION_FFMPEG_KIND_VIDEO) {
            char got[64];
            snprintf(got, sizeof(got), "%dx%d", (int)in[3], (int)in[4]);
            CHECK(strcmp(got, size) == 0);
            pictures++;
        } else {
            samples += in[7];
        }
        pion_ffmpeg_free(b);
    }
    CHECK(n == 0 && pictures >= 10 && samples >= 10000);
    CHECK(pion_ffmpeg_reader_close(h) == 0);
    printf("%s: %d pictures of %s, %lld samples\n", path, pictures, size, (long long)samples);
    return 0;
}

static int run(int argc, char **argv) {
    pion_ffmpeg_set_log_level(16);
    if (argc == 3) {
        return look_at_file(argv[1], argv[2]);
    }
    // `when`, `rate` or `rest` runs that part alone, so that they can wait side by side, each on a screen of its own.
    int when = argc < 2 || strcmp(argv[1], "when") == 0, rate = argc < 2 || strcmp(argv[1], "rate") == 0;
    int rest = argc < 2 || strcmp(argv[1], "rest") == 0;
    CHECK(when || rate || rest);
    pion_ffmpeg_devices_register();
    screen_t of[3];
    memset(of, 0, sizeof(of));
    int there[3];
    static const char *const NAMES[3] = {"cameras", "microphones", "screens"};
    for (int kind = 0; kind < 3; kind++) {
        printf("%s, access %d:\n", NAMES[kind], pion_ffmpeg_devices_access(kind));
        there[kind] = pick(kind, &of[kind]);
    }
    const char *given = getenv("PION_FFMPEG_DEVICES_SECONDS");
    double seconds = given != NULL ? atof(given) : 8;
    pthread_t t[2];
    int threads = 0;
    CHECK(pthread_create(&t[threads++], NULL, draw, NULL) == 0);
#if !defined(_WIN32)
    CHECK(pthread_create(&t[threads++], NULL, play, NULL) == 0);
    while (atomic_load(&g_played) == 0) {
        sleep_until(now_us() + 1000);
    }
#endif
    while (atomic_load(&g_drawn) == 0) {
        sleep_until(now_us() + 1000);
    }
    int can_see = there[PION_FFMPEG_DEVICES_SCREEN] && atomic_load(&g_drawn) > 0;
#if defined(__APPLE__)
    int can_hear = there[PION_FFMPEG_DEVICES_MICROPHONE]; // if only that nothing is played
#else
    int can_hear = there[PION_FFMPEG_DEVICES_MICROPHONE] && atomic_load(&g_played) > 0;
#endif
    CHECK(can_see || !is_required("screen"));
    CHECK(can_hear || !is_required("sound"));
    if (can_see) {
        const screen_t *s = &of[PION_FFMPEG_DEVICES_SCREEN];
        if (when) {
            test_when(s, can_hear ? &of[PION_FFMPEG_DEVICES_MICROPHONE] : NULL, 30, seconds);
            test_when(s, NULL, 60, 2); // opened again at once
        }
        if (rate) {
            measure(s, s->w, s->h, seconds / 4);
            measure(s, 1280, 720, seconds / 4);
            measure(s, 640, 360, seconds / 4);
        }
    } else {
        printf("skipped: no screen\n");
    }
    atomic_store(&g_over, 1);
    for (int i = 0; i < threads; i++) {
        CHECK(pthread_join(t[i], NULL) == 0);
    }
#if defined(__APPLE__)
    if (can_see && rest) {
        test_parts(&of[PION_FFMPEG_DEVICES_SCREEN]);
        test_closing(&of[PION_FFMPEG_DEVICES_SCREEN], can_hear ? &of[PION_FFMPEG_DEVICES_MICROPHONE] : NULL);
    }
#endif
    if (can_see && rest) {
        test_still(&of[PION_FFMPEG_DEVICES_SCREEN], seconds);
    }
    printf("pion_ffmpeg_devices: %s%s passed (FFmpeg %s)\n", argc < 2 ? "all" : argv[1], argc < 2 ? " tests" : "", pion_ffmpeg_version());
    return 0;
}

#if defined(__APPLE__)
int main(int argc, char **argv) { return on_main_thread(run, argc, argv); }
#else
int main(int argc, char **argv) { return run(argc, argv); }
#endif
