// Copies a picture to a VAAPI device and back, as an encoder like h264_vaapi has its input copied: with the
// libva that the bundled libraries find, here the one of libva.c. test.sh runs it.
#include <libavutil/hwcontext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        int r_ = (c);                                                                                                  \
        if (r_ < 0) {                                                                                                  \
            fprintf(stderr, "%s:%d: %s: %s\n", __FILE__, __LINE__, #c, av_err2str(r_));                                \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

int main(void) {
    enum { W = 64, H = 48 };
    AVBufferRef *device = NULL;
    CHECK(av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, "/dev/null", NULL, 0)); // any file will do
    AVBufferRef *frames = av_hwframe_ctx_alloc(device);
    AVHWFramesContext *f = (AVHWFramesContext *)frames->data;
    f->format = AV_PIX_FMT_VAAPI;
    f->sw_format = AV_PIX_FMT_NV12;
    f->width = W;
    f->height = H;
    CHECK(av_hwframe_ctx_init(frames));
    AVFrame *in = av_frame_alloc(), *there = av_frame_alloc(), *back = av_frame_alloc();
    in->format = back->format = AV_PIX_FMT_NV12;
    in->width = back->width = W;
    in->height = back->height = H;
    CHECK(av_frame_get_buffer(in, 0));
    CHECK(av_frame_get_buffer(back, 0));
    CHECK(av_hwframe_get_buffer(frames, there, 0));
    for (int p = 0; p < 2; p++) {
        for (int y = 0; y < H >> p; y++) {
            for (int x = 0; x < W; x++) {
                in->data[p][y * in->linesize[p] + x] = (uint8_t)(1 + p * 100 + x + y);
            }
        }
    }
    CHECK(av_hwframe_transfer_data(there, in, 0));
    CHECK(av_hwframe_transfer_data(back, there, 0));
    for (int p = 0; p < 2; p++) {
        for (int y = 0; y < H >> p; y++) {
            CHECK(memcmp(in->data[p] + y * in->linesize[p], back->data[p] + y * back->linesize[p], W) ? -1 : 0);
        }
    }
    av_frame_free(&in);
    av_frame_free(&there);
    av_frame_free(&back);
    av_buffer_unref(&frames);
    av_buffer_unref(&device);
    return 0;
}
