// Devices that are read through the system itself, not through FFmpeg's libavdevice: what packages/ffmpeg_devices gives
// the bridge for the formats `mac-camera`, `mac-microphone` and `mac-screen`. All three functions are called by the one
// thread that belongs to the device (pion_ffmpeg_device.h).
#ifndef PION_FFMPEG_SYSTEM_H
#define PION_FFMPEG_SYSTEM_H

#include <libavcodec/avcodec.h>
#include <stdint.h>

typedef struct pion_ffmpeg_system {
    int64_t size; // of this structure: both packages have to come from the same version of it
    // Opens a device and waits for what it gives first, asking `is_over(opaque)` meanwhile whether anybody still wants it.
    // `cells`: PION_FFMPEG_DCFG_*. Fills the parameters of raw pictures or sound and the rate of pictures. 0 or a status.
    int32_t (*open)(const char *format, const char *id, const int64_t *cells, int (*is_over)(void *), void *opaque,
                    AVCodecParameters *par, AVRational *rate, void **device);
    // Never waits. The pts of `pkt` is in microseconds of the clock `now_us` of the bridge; `now` is what that showed when
    // the packet came. AVERROR(EAGAIN): nothing yet; AVERROR_EOF: the device is gone.
    int (*read)(void *device, AVPacket *pkt, int64_t *now);
    void (*close)(void *device);
} pion_ffmpeg_system_t;

// For all devices opened from now on. It has to stay where it is.
void pion_ffmpeg_use_system(const pion_ffmpeg_system_t *system);

#endif
