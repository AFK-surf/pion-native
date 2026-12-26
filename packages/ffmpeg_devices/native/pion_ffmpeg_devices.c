#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // O_CLOEXEC and what the header of the cameras needs
#endif

#include "pion_ffmpeg_devices.h"

#if defined(__APPLE__) // reads the devices itself, without libavdevice or anything else of FFmpeg
#include "../../ffmpeg/native/pion_ffmpeg_system.h"
#else
#if defined(__has_include)
#if !__has_include(<libavdevice/avdevice.h>)
#if defined(__linux__)
#error "ffmpeg_devices needs the headers of libavdevice. Debian, Ubuntu: apt install libavdevice-dev. Fedora: dnf install libavdevice-free-devel"
#elif defined(_WIN32)
#error "ffmpeg_devices needs the headers of FFmpeg 5.1 or later. MSYS2: pacman -S mingw-w64-ucrt-x86_64-ffmpeg"
#endif
#endif
#endif

#include <libavdevice/avdevice.h>
#include "../../ffmpeg/native/pion_ffmpeg_build.h"
#if defined(PION_FFMPEG_BUILD)
#error "ffmpeg_devices was given the headers of the FFmpeg that packages/ffmpeg brings along, which has no libavdevice. Write in the pion.toml of the program, on two lines: [link.dep.ffmpeg] and prebuilt = \"none\""
#endif

// The program does not link when packages/ffmpeg came with another FFmpeg than this one. A constructor, since the linker
// leaves out functions that nobody calls, and says nothing of what those lack.
__attribute__((constructor, used)) static void same_build(void) { PION_FFMPEG_SAME_BUILD(); }
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__) && !defined(__ANDROID__)
#include <time.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <unistd.h>
#define ON_LINUX 1
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

void pion_ffmpeg_devices_register(void) {
#if defined(__APPLE__)
    pion_ffmpeg_use_system(&pion_ffmpeg_mac);
#else
    avdevice_register_all();
#endif
}
void pion_ffmpeg_devices_free(void *p) { free(p); }

#if defined(ON_LINUX) || defined(_WIN32) || defined(__APPLE__)
#define CAN_LIST 1
typedef struct list {
    char *text; // of `len` bytes, without a 0 at the end
    size_t len, cap;
    int is_short; // there was no memory for all of it
    int32_t n;
} list_t;

static void put_char(list_t *l, char c) {
    if (l->len == l->cap) {
        size_t cap = l->cap == 0 ? 1024 : l->cap * 2;
        char *more = l->is_short ? NULL : realloc(l->text, cap);
        if (more == NULL) {
            l->is_short = 1;
            return;
        }
        l->text = more;
        l->cap = cap;
    }
    l->text[l->len++] = c;
}

// What the system says goes into one field of a line.
static void put_field(list_t *l, const char *s) {
    for (; s != NULL && *s != 0; s++) {
        put_char(l, (unsigned char)*s < 32 ? ' ' : *s);
    }
}

static void put_device(list_t *l, const char *format, const char *id, const char *name, int is_default) {
    put_field(l, format);
    put_char(l, '\t');
    put_field(l, id);
    put_char(l, '\t');
    put_field(l, name != NULL && *name != 0 ? name : id);
    put_char(l, '\t');
    put_char(l, is_default ? '1' : '0');
    put_char(l, '\n');
    l->n++;
}
#endif

#if defined(ON_LINUX) || defined(_WIN32)
// What FFmpeg lists by itself. -1 = it cannot say.
static int put_sources(list_t *l, const char *format, enum AVMediaType type) {
    const AVInputFormat *f = av_find_input_format(format);
    AVDeviceInfoList *found = NULL;
    if (f == NULL || avdevice_list_input_sources(f, NULL, NULL, &found) < 0 || found == NULL) {
        avdevice_free_list_devices(&found);
        return -1;
    }
    for (int i = 0; i < found->nb_devices; i++) {
        const AVDeviceInfo *d = found->devices[i];
        int fits = d->nb_media_types == 0;
        for (int k = 0; k < d->nb_media_types; k++) {
            fits = fits || d->media_types[k] == type;
        }
        if (fits) {
            put_device(l, format, d->device_name, d->device_description, i == found->default_device);
        }
    }
    avdevice_free_list_devices(&found);
    return 0;
}
#endif

#if defined(ON_LINUX)
// ---------------------------------------------------------------------------------------------
// Linux
// ---------------------------------------------------------------------------------------------

// Each camera has several files: only those that give pictures count.
static int is_camera(int fd, struct v4l2_capability *cap) {
    memset(cap, 0, sizeof(*cap));
    if (ioctl(fd, VIDIOC_QUERYCAP, cap) != 0) {
        return 0;
    }
    uint32_t can = (cap->capabilities & V4L2_CAP_DEVICE_CAPS) != 0 ? cap->device_caps : cap->capabilities;
    return (can & V4L2_CAP_VIDEO_CAPTURE) != 0 && (can & V4L2_CAP_STREAMING) != 0;
}

// With `l` the cameras go there. Returns whether one is there that this program may not open.
static int look_at_cameras(list_t *l) {
    int refused = 0, open_ones = 0;
    for (int i = 0; i < 64; i++) { // the kernel numbers them so
        char path[32];
        snprintf(path, sizeof(path), "/dev/video%d", i);
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            refused = refused || errno == EACCES || errno == EPERM;
            continue;
        }
        struct v4l2_capability cap;
        if (is_camera(fd, &cap)) {
            char name[sizeof(cap.card) + 1] = {0};
            memcpy(name, cap.card, sizeof(cap.card));
            if (l != NULL) {
                put_device(l, "v4l2", path, name, open_ones == 0);
            }
            open_ones++;
        }
        close(fd);
    }
    return refused && open_ones == 0;
}

// The part of Xlib and Xrandr that is needed, found when the program runs: a program without a screen has to start
// where there is no X library.
typedef struct monitor {
    unsigned long name;
    int primary, automatic, noutput, x, y, width, height, mwidth, mheight;
    unsigned long *outputs;
} monitor_t;

typedef struct x11 {
    void *lib, *randr;
    void *(*open)(const char *);
    int (*close)(void *);
    unsigned long (*root)(void *);
    int (*screen)(void *);
    int (*width)(void *, int);
    int (*height)(void *, int);
    int (*query)(void *, const char *, int *, int *, int *);
    char *(*atom)(void *, unsigned long);
    int (*release)(void *);
    monitor_t *(*monitors)(void *, unsigned long, int, int *);
    void (*free_monitors)(monitor_t *);
} x11_t;

// ISO C knows no way from the address of data to that of a function.
static int find(void *lib, const char *name, void *to) {
    void *p = lib == NULL ? NULL : dlsym(lib, name);
    memcpy(to, &p, sizeof(p));
    return p != NULL;
}

static x11_t g_x11; // `lib` is NULL where there is no Xlib
static pthread_once_t g_x11_once = PTHREAD_ONCE_INIT;

// Both libraries stay loaded: Xlib does not like to go. Older ones have to be told before anything else that several
// threads will use them.
static void x11_load(void) {
    x11_t *x = &g_x11;
    int (*threads)(void) = NULL;
    void *lib = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!find(lib, "XInitThreads", &threads) || !find(lib, "XOpenDisplay", &x->open) || !find(lib, "XCloseDisplay", &x->close) ||
        !find(lib, "XDefaultRootWindow", &x->root) || !find(lib, "XDefaultScreen", &x->screen) ||
        !find(lib, "XDisplayWidth", &x->width) || !find(lib, "XDisplayHeight", &x->height) ||
        !find(lib, "XQueryExtension", &x->query) || !find(lib, "XGetAtomName", &x->atom) || !find(lib, "XFree", &x->release) ||
        threads() == 0) {
        return;
    }
    x->lib = lib;
    x->randr = dlopen("libXrandr.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!find(x->randr, "XRRGetMonitors", &x->monitors) || !find(x->randr, "XRRFreeMonitors", &x->free_monitors)) {
        x->monitors = NULL;
    }
}

// The display of this machine that DISPLAY names, as `:0`; NULL when there is none, or it is another machine's.
static const char *local_display(char *buf, size_t cap) {
    const char *d = getenv("DISPLAY");
    if (d != NULL && strncmp(d, "unix:", 5) == 0) {
        d += 4;
    }
    if (d == NULL || d[0] != ':' || d[1] == 0 || strspn(d + 1, "0123456789.") != strlen(d + 1) || strlen(d) >= cap) {
        return NULL;
    }
    snprintf(buf, cap, "%s", d);
    return buf;
}

// With `l` the screens go there. Whether they can be read: under Wayland the X server only knows its own windows, and
// gives a black picture for the rest. Asked of the server, since a real one may run beside Wayland (`Xvfb`).
static int look_at_screens(list_t *l) {
    char name[32];
    const char *display = local_display(name, sizeof(name));
    if (display != NULL) {
        pthread_once(&g_x11_once, x11_load);
    }
    const x11_t *x = &g_x11;
    void *d = display != NULL && x->lib != NULL ? x->open(name) : NULL;
    if (d == NULL) {
        return 0;
    }
    int a = 0, n = 0, wayland = x->query(d, "XWAYLAND", &a, &a, &a); // since 2022; before, by the names of its outputs
    int screen = x->screen(d);
    monitor_t *m = x->monitors != NULL && x->query(d, "RANDR", &a, &a, &a) ? x->monitors(d, x->root(d), 1, &n) : NULL;
    int primary = 0;
    for (int i = 0; i < n; i++) {
        primary = primary || m[i].primary;
    }
    for (int pass = 0; pass < 2; pass++) { // first look at all, then tell of them
        for (int i = 0; i < n; i++) {
            char *label = x->atom(d, m[i].name);
            wayland = wayland || (label != NULL && strncmp(label, "XWAYLAND", 8) == 0);
            if (pass == 1 && l != NULL && !wayland) {
                char id[96];
                snprintf(id, sizeof(id), "%s %d,%d,%dx%d", name, m[i].x, m[i].y, m[i].width, m[i].height);
                put_device(l, "x11grab", id, label, primary ? m[i].primary : i == 0);
            }
            if (label != NULL) {
                x->release(label);
            }
        }
    }
    if (n <= 0 && !wayland && l != NULL) {
        char id[96];
        snprintf(id, sizeof(id), "%s 0,0,%dx%d", name, x->width(d, screen), x->height(d, screen));
        put_device(l, "x11grab", id, name, 1);
    }
    if (m != NULL) {
        x->free_monitors(m);
    }
    x->close(d);
    return !wayland;
}

static void list_all(list_t *l, int32_t kind) {
    if (kind == PION_FFMPEG_DEVICES_CAMERA) {
        look_at_cameras(l);
    } else if (kind == PION_FFMPEG_DEVICES_SCREEN) {
        look_at_screens(l);
    } else if (put_sources(l, "pulse", AVMEDIA_TYPE_AUDIO) != 0) {
        put_sources(l, "alsa", AVMEDIA_TYPE_AUDIO);
    }
}

int32_t pion_ffmpeg_devices_access(int32_t kind) {
    if (kind == PION_FFMPEG_DEVICES_CAMERA) {
        return look_at_cameras(NULL) ? PION_FFMPEG_DEVICES_DENIED : PION_FFMPEG_DEVICES_ALLOWED;
    }
    if (kind == PION_FFMPEG_DEVICES_SCREEN) {
        return look_at_screens(NULL) ? PION_FFMPEG_DEVICES_ALLOWED : PION_FFMPEG_DEVICES_UNSUPPORTED;
    }
    return PION_FFMPEG_DEVICES_ALLOWED;
}

#elif defined(_WIN32)
// ---------------------------------------------------------------------------------------------
// Windows
// ---------------------------------------------------------------------------------------------

static BOOL CALLBACK put_monitor(HMONITOR m, HDC dc, LPRECT rect, LPARAM arg) {
    (void)dc;
    (void)rect;
    MONITORINFOEXA info;
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    if (GetMonitorInfoA(m, (LPMONITORINFO)&info)) {
        // In the pixels of the desktop that `gdigrab` reads, which begins left of or above 0 where a screen lies there.
        // Those of `info` are others where the system enlarges what programs draw.
        const RECT *r = &info.rcMonitor;
        long x = r->left, y = r->top, w = r->right - r->left, h = r->bottom - r->top;
        DEVMODEA mode;
        memset(&mode, 0, sizeof(mode));
        mode.dmSize = sizeof(mode);
        if (EnumDisplaySettingsExA(info.szDevice, ENUM_CURRENT_SETTINGS, &mode, 0) && mode.dmPelsWidth > 0 && mode.dmPelsHeight > 0) {
            x = mode.dmPosition.x;
            y = mode.dmPosition.y;
            w = (long)mode.dmPelsWidth;
            h = (long)mode.dmPelsHeight;
        }
        char id[96];
        snprintf(id, sizeof(id), "desktop %ld,%ld,%ldx%ld", x, y, w, h);
        put_device((list_t *)arg, "gdigrab", id, info.szDevice, (info.dwFlags & MONITORINFOF_PRIMARY) != 0);
    }
    return TRUE;
}

static void list_all(list_t *l, int32_t kind) {
    if (kind == PION_FFMPEG_DEVICES_SCREEN) {
        EnumDisplayMonitors(NULL, NULL, put_monitor, (LPARAM)l);
    } else {
        put_sources(l, "dshow", kind == PION_FFMPEG_DEVICES_CAMERA ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO);
    }
}

// The switches under Settings > Privacy & security: of the machine, of the user, and of the user's desktop programs.
static int is_denied(HKEY root, const char *what, const char *below) {
    char path[256], value[16] = {0};
    DWORD size = sizeof(value) - 1;
    snprintf(path, sizeof(path), "Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\%s%s", what, below);
    return RegGetValueA(root, path, "Value", RRF_RT_REG_SZ, NULL, value, &size) == ERROR_SUCCESS && strcmp(value, "Deny") == 0;
}

int32_t pion_ffmpeg_devices_access(int32_t kind) {
    if (kind == PION_FFMPEG_DEVICES_SCREEN) {
        return PION_FFMPEG_DEVICES_ALLOWED;
    }
    const char *what = kind == PION_FFMPEG_DEVICES_CAMERA ? "webcam" : "microphone";
    int denied = is_denied(HKEY_LOCAL_MACHINE, what, "") || is_denied(HKEY_CURRENT_USER, what, "") ||
                 is_denied(HKEY_CURRENT_USER, what, "\\NonPackaged");
    return denied ? PION_FFMPEG_DEVICES_DENIED : PION_FFMPEG_DEVICES_ALLOWED;
}

#elif defined(__APPLE__)
static void put_found(void *to, const char *format, const char *id, const char *name, int is_default) {
    put_device(to, format, id, name, is_default);
}
static void list_all(list_t *l, int32_t kind) { pion_ffmpeg_mac_list(kind, put_found, l); }
int32_t pion_ffmpeg_devices_access(int32_t kind) { return pion_ffmpeg_mac_access(kind); }

#else
int32_t pion_ffmpeg_devices_access(int32_t kind) {
    (void)kind;
    return PION_FFMPEG_DEVICES_UNSUPPORTED;
}
#endif

int32_t pion_ffmpeg_devices_ask(int32_t kind) {
#if defined(__APPLE__)
    return pion_ffmpeg_mac_ask(kind);
#else
    return pion_ffmpeg_devices_access(kind);
#endif
}

int32_t pion_ffmpeg_devices_list(int32_t kind, char **out) {
    *out = NULL;
#if defined(CAN_LIST)
    list_t l = {.n = 0};
    pion_ffmpeg_devices_register();
    list_all(&l, kind);
    put_char(&l, 0);
    if (l.n == 0 || l.is_short) {
        free(l.text);
        return l.n == 0 ? 0 : PION_FFMPEG_DEVICES_E_NOMEM;
    }
    *out = l.text;
    return l.n;
#else
    (void)kind;
    return 0;
#endif
}
