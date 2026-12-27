// A card of NVIDIA that really breaks in the middle of a film: no picture is wrong, missing or there twice. No CI
// machine has such a card, so run it by hand on Linux after a change to devices, from this directory:
//   cc -std=gnu11 -O2 pion_ffmpeg_cuda_test.c $(pkg-config --cflags --libs libavfilter libavformat libavcodec libswscale
//     libswresample libavutil) -lm -lpthread -ldl -o /tmp/cuda && /tmp/cuda
// With a film as its argument it takes that: one of an odd size, which this package does not write, is worth it.
// For AddressSanitizer: ASAN_OPTIONS=protect_shadow_gap=0:detect_leaks=0 (the driver needs the first, and keeps memory).
#include "pion_ffmpeg.c"
#include <dlfcn.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) ((x) ? (void)0 : (fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), _exit(1)))
#define CU(name) ((int (*)())dlsym(cuda, name))
enum { W = 640, H = 360, N = 40 };

// Writes to an address that is not there, on the card. Every call in this context fails from then on, and so does a new
// context of this process.
static void break_card(void *context) {
    static const char KERNEL[] = ".version 6.0\n.target sm_30\n.address_size 64\n.visible .entry boom() {\n.reg .b64 %a;\n"
                                 ".reg .b32 %v;\nmov.b64 %a, 16;\nmov.b32 %v, 1;\nst.global.b32 [%a], %v;\nret;\n}\n";
    void *cuda = dlopen("libcuda.so.1", RTLD_NOW), *module = NULL, *kernel = NULL, *was = NULL;
    CHECK(cuda != NULL && CU("cuCtxPushCurrent_v2")(context) == 0 && CU("cuModuleLoadData")(&module, KERNEL) == 0);
    CHECK(CU("cuModuleGetFunction")(&kernel, module, "boom") == 0);
    CHECK(CU("cuLaunchKernel")(kernel, 1, 1, 1, 1, 1, 1, 0, NULL, NULL, NULL) == 0);
    CHECK(CU("cuCtxSynchronize")() == 700); // CUDA_ERROR_ILLEGAL_ADDRESS
    CU("cuCtxPopCurrent_v2")(&was);
}

static int make(const char *path, const char *encoder) {
    static uint8_t rgba[W * H * 4];
    char names[128];
    int len = snprintf(names, sizeof(names), "matroska%c%c%s%c%c%c", 0, 0, encoder, 0, 0, 0);
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, 25, 1, 4000000};
    int64_t w = pion_ffmpeg_writer_open(path, (int64_t)strlen(path), names, len, cfg, NULL, 0, (int64_t[2]){0}, NULL, 0);
    if (w <= 0) {
        return 0;
    }
    for (int i = 0; i < N; i++) {
        for (int at = 0; at < W * H; at++) {
            int x = at % W, y = at / W;
            rgba[at * 4] = (uint8_t)(x / 4 + i * 3);
            rgba[at * 4 + 1] = (uint8_t)(y / 2);
            rgba[at * 4 + 2] = (uint8_t)(200 - i * 4);
            rgba[at * 4 + 3] = 255;
        }
        CHECK(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1) == 1);
    }
    CHECK(pion_ffmpeg_writer_finish(w) == 0 && pion_ffmpeg_writer_close(w) == 0);
    return 1;
}

static int64_t film(const char *path, int hardware) {
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 0, 0, 0, 0, 0, 1};
    cfg[PION_FFMPEG_RCFG_HARDWARE] = hardware;
    int64_t r = pion_ffmpeg_reader_open(path, (int64_t)strlen(path), cfg);
    CHECK(r > 0);
    return r;
}

// Both decoders beside each other; the card breaks before picture `at`, or never when that is negative.
static void lost(const char *path, const char *encoder, int at) {
    int64_t soft = film(path, 0), hard = film(path, 1), a[9], b[9], got;
    int n = 0, by_card = 0, most = 0, height = 0;
    for (uint8_t *x, *y;; n++) {
        if (n == at) {
            pion_ffmpeg_slot_t *slot = acquire(hard, PION_FFMPEG_SLOT_READER);
            CHECK(slot != NULL);
            const AVBufferRef *device = ((reader_t *)slot->obj)->video.ctx->hw_device_ctx;
            CHECK(device != NULL && ((const AVHWDeviceContext *)(const void *)device->data)->type == AV_HWDEVICE_TYPE_CUDA);
            break_card(*(void **)((AVHWDeviceContext *)(void *)device->data)->hwctx);
            release(slot);
        }
        got = pion_ffmpeg_reader_next(soft, &x, a);
        CHECK(pion_ffmpeg_reader_next(hard, &y, b) == got && got >= 0);
        if (got == 0) {
            break;
        }
        CHECK(a[1] == b[1] && a[3] == b[3] && a[4] == b[4]);
        height = (int)a[4];
        if (n == 0 && height % 2 != 0) { // was not even offered the card
            pion_ffmpeg_slot_t *slot = acquire(hard, PION_FFMPEG_SLOT_READER);
            CHECK(slot != NULL && ((reader_t *)slot->obj)->video.ctx->hw_device_ctx == NULL && ((reader_t *)slot->obj)->fetched == NULL);
            release(slot);
        }
        by_card += pion_ffmpeg_reader_hardware(hard);
        for (int64_t i = 0; i < got; i++) {
            int d = abs(x[i] - y[i]);
            most = d > most ? d : most;
        }
        pion_ffmpeg_free(x);
        pion_ffmpeg_free(y);
    }
    printf("%s, broken before picture %d: %d of %d by the card, at most %d of 255 off\n", encoder, at, by_card, n, most);
    CHECK(n >= N && most <= 16 && by_card == (height % 2 != 0 ? 0 : at < 0 ? n : at)); // no odd heights
    CHECK(pion_ffmpeg_reader_close(soft) == 0 && pion_ffmpeg_reader_close(hard) == 0);
    if (at < 0) {
        return;
    }
    int64_t next = film(path, 1); // a film opened after that
    uint8_t *y;
    CHECK(pion_ffmpeg_reader_next(next, &y, b) > 0 && pion_ffmpeg_reader_hardware(next) == 0);
    pion_ffmpeg_free(y);
    CHECK(pion_ffmpeg_reader_close(next) == 0);
}

// Sizes that no good film gives: none may be written beside the planes, and no card is asked for them.
static void sizes(void) {
    static const int BAD[][2] = {{64, 66}, {66, 64}, {0, 64}, {64, 0}, {64, -2}, {64, 63}, {64, 1}};
    AVFrame *f = av_frame_alloc(), *to = av_frame_alloc();
    AVCodecContext *c = avcodec_alloc_context3(NULL);
    CHECK(f != NULL && to != NULL && c != NULL);
    c->width = c->height = 64;
    for (int h = 1; h < 5; h++) {
        f->format = AV_PIX_FMT_YUV420P;
        f->width = 64;
        f->height = h;
        CHECK(av_frame_get_buffer(f, 0) == 0);
        marks(f, 1);
        CHECK(marks(f, 0) == 1);
        av_frame_unref(f);
    }
    f->hw_frames_ctx = av_buffer_allocz(sizeof(AVHWFramesContext));
    CHECK(f->hw_frames_ctx != NULL);
    AVHWFramesContext *in = (void *)f->hw_frames_ctx->data;
    in->sw_format = AV_PIX_FMT_NV12;
    in->width = in->height = 64;
    for (int i = 0; i < (int)FF_ARRAY_ELEMS(BAD); i++) {
        f->width = BAD[i][0];
        f->height = BAD[i][1];
        CHECK(copy_from_cuda(to, f, c) < 0 && to->buf[0] == NULL);
    }
    av_frame_free(&f);
    av_frame_free(&to);
    avcodec_free_context(&c);
}

int main(int argc, char **argv) {
    static const char *const ENCODERS[] = {"h264_nvenc", "hevc_nvenc", "mpeg2video", "mpeg4", "mjpeg", "libvpx", "libvpx-vp9"};
    static const int AT[] = {0, 1, 7, 12, 13, 39};
    pion_ffmpeg_set_log_level(-8);
    sizes();
    if (argc > 1) {
        lost(argv[1], argv[1], -1);
        return 0;
    }
    int bad = 0;
    for (int e = 0; e < (int)FF_ARRAY_ELEMS(ENCODERS); e++) {
        char path[64];
        snprintf(path, sizeof(path), "/tmp/pion-ffmpeg-cuda-%d.mkv", (int)getpid());
        for (int i = -1; i < (int)FF_ARRAY_ELEMS(AT); i++) {
            fflush(NULL);
            pid_t child = fork(); // a process that broke the card has none any more
            if (child == 0) {
                int ok = i >= 0 || make(path, ENCODERS[e]);
                if (i >= 0) {
                    lost(path, ENCODERS[e], AT[i]);
                }
                fflush(NULL);
                _exit(ok ? 0 : 2);
            }
            int status = 0;
            CHECK(child > 0 && waitpid(child, &status, 0) == child);
            if (i < 0 && WIFEXITED(status) && WEXITSTATUS(status) == 2) {
                printf("skipped: no %s here\n", ENCODERS[e]);
                break;
            }
            bad += status != 0;
        }
        unlink(path);
    }
    puts(bad == 0 ? "pion_ffmpeg: a card that breaks, all passed" : "FAILED");
    return bad != 0;
}
