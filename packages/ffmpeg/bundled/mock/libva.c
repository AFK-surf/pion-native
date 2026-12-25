// A libva.so.2 / libva-drm.so.2 with a driver for one NV12 surface, for vaapi_test.c: what libavutil calls to copy
// pictures to a device and back. Like libva before 2.21 it has no `vaMapBuffer2`, unless WITH_MAP_BUFFER2 is
// defined: then `vaMapBuffer` fails, so that only the newer one can have been used.
#include <stdint.h>
#include <string.h>

enum { OK = 0, FAILED = 1, UNIMPLEMENTED = 0x14, NV12 = 0x3231564e, SURFACE = 7, IMAGE = 8, BUFFER = 9 };

// As in va.h.
typedef struct {
    uint32_t fourcc, byte_order, bits_per_pixel, depth, masks[4], reserved[4];
} format_t;
typedef struct {
    uint32_t id;
    format_t format;
    uint32_t buf;
    uint16_t width, height;
    uint32_t data_size, num_planes, pitches[3], offsets[3];
    int32_t palette_entries, entry_bytes;
    int8_t order[4];
    uint32_t reserved[4];
} image_t;

static uint8_t g_surface[1 << 16], g_image[1 << 16];
static const format_t FORMAT = {.fourcc = NV12, .byte_order = 1, .bits_per_pixel = 12};

void *vaGetDisplayDRM(int fd) { return fd >= 0 ? g_surface : NULL; }
int vaInitialize(void *d, int *major, int *minor) { return (void)d, *major = 1, *minor = 20, OK; }
int vaTerminate(void *d) { return (void)d, OK; }
const char *vaErrorStr(int status) { return status == UNIMPLEMENTED ? "unimplemented" : "failed"; }
const char *vaQueryVendorString(void *d) { return (void)d, "mock"; }
int vaMaxNumImageFormats(void *d) { return (void)d, 1; }
int vaQueryImageFormats(void *d, format_t *list, int *n) { return (void)d, list[0] = FORMAT, *n = 1, OK; }

int vaCreateSurfaces(void *d, unsigned format, unsigned w, unsigned h, uint32_t *ids, unsigned n, void *attribs,
                     unsigned n_attribs) {
    (void)d, (void)format, (void)attribs, (void)n_attribs;
    if (n != 1 || w * h * 3 / 2 > sizeof(g_surface)) {
        return FAILED;
    }
    ids[0] = SURFACE;
    return OK;
}
int vaDestroySurfaces(void *d, uint32_t *ids, int n) { return (void)d, (void)ids, (void)n, OK; }
int vaSyncSurface(void *d, uint32_t id) { return (void)d, id == SURFACE ? OK : FAILED; }
int vaDeriveImage(void *d, uint32_t id, image_t *image) { return (void)d, (void)id, (void)image, UNIMPLEMENTED; }

int vaCreateImage(void *d, format_t *format, int w, int h, image_t *image) {
    (void)d;
    memset(image, 0, sizeof(*image));
    image->id = IMAGE;
    image->format = *format;
    image->buf = BUFFER;
    image->width = (uint16_t)w;
    image->height = (uint16_t)h;
    image->data_size = (uint32_t)(w * h * 3 / 2);
    image->num_planes = 2;
    image->pitches[0] = image->pitches[1] = (uint32_t)w;
    image->offsets[1] = (uint32_t)(w * h);
    return image->data_size <= sizeof(g_image) ? OK : FAILED;
}
int vaDestroyImage(void *d, uint32_t id) { return (void)d, id == IMAGE ? OK : FAILED; }
int vaGetImage(void *d, uint32_t surface, int x, int y, unsigned w, unsigned h, uint32_t image) {
    (void)d, (void)x, (void)y;
    memcpy(g_image, g_surface, w * h * 3 / 2);
    return surface == SURFACE && image == IMAGE ? OK : FAILED;
}
int vaPutImage(void *d, uint32_t surface, uint32_t image, int sx, int sy, unsigned sw, unsigned sh, int dx, int dy,
               unsigned dw, unsigned dh) {
    (void)d, (void)sx, (void)sy, (void)dx, (void)dy, (void)dw, (void)dh;
    memcpy(g_surface, g_image, sw * sh * 3 / 2);
    memset(g_image, 0, sizeof(g_image));
    return surface == SURFACE && image == IMAGE ? OK : FAILED;
}

int vaUnmapBuffer(void *d, uint32_t id) { return (void)d, id == BUFFER ? OK : FAILED; }
#ifdef WITH_MAP_BUFFER2
int vaMapBuffer(void *d, uint32_t id, void **out) { return (void)d, (void)id, (void)out, FAILED; }
int vaMapBuffer2(void *d, uint32_t id, void **out, uint32_t flags) {
    (void)d;
    *out = g_image;
    return id == BUFFER && (flags == 1 || flags == 2) ? OK : FAILED; // to read, to write
}
#else
int vaMapBuffer(void *d, uint32_t id, void **out) { return (void)d, *out = g_image, id == BUFFER ? OK : FAILED; }
#endif
