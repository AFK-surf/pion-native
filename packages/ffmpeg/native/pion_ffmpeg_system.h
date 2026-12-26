// Devices that are read through the system itself, not through FFmpeg's libavdevice: what packages/ffmpeg_devices gives
// the bridge for the formats `mac-camera`, `mac-microphone` and `mac-screen`. All three functions are called by the one
// thread that belongs to the device (pion_ffmpeg_device.h).
//
// Nothing here is FFmpeg's: packages/ffmpeg_devices is compiled without its headers on macOS, where the FFmpeg that
// packages/ffmpeg brings along is seen by that package alone.
#ifndef PION_FFMPEG_SYSTEM_H
#define PION_FFMPEG_SYSTEM_H

#include <stdint.h>

enum { // what a device gives, without gaps between the rows
    PION_FFMPEG_RAW_BGR0 = 1,
    PION_FFMPEG_RAW_NV12 = 2, // of limited range
    PION_FFMPEG_RAW_S16 = 3,  // sound, interleaved, in the byte order of the machine
};

typedef struct pion_ffmpeg_raw {
    int32_t kind; // PION_FFMPEG_RAW_*
    int32_t width, height;
    int32_t matrix;            // of NV12, by the numbers of ITU-T H.273; 2: not said
    int64_t rate_num, rate_den; // pictures a second; 0 and 1: not known
    int32_t sample_rate, channels;
} pion_ffmpeg_raw_t;

#define PION_FFMPEG_RAW_MORE 64            // bytes behind each piece that belong to it and are 0
#define PION_FFMPEG_RAW_NO_TIME INT64_MIN // `pts_us` of a piece that has none

typedef struct pion_ffmpeg_piece {
    uint8_t *data; // of `malloc`, `size` and PION_FFMPEG_RAW_MORE bytes long; the bridge frees it
    int64_t size;
    int64_t pts_us; // of the clock `now_us` of the bridge
    int64_t now_us; // what that showed when the piece came
} pion_ffmpeg_piece_t;

enum { PION_FFMPEG_RAW_LATER = 1, PION_FFMPEG_RAW_GONE = 2 }; // answers of `read` beside 0 and a status

typedef struct pion_ffmpeg_system {
    int64_t size; // of this structure: both packages have to come from the same version of it
    // Opens a device and waits for what it gives first, asking `is_over(opaque)` meanwhile whether anybody still wants it.
    // `cells`: PION_FFMPEG_DCFG_*. Fills `raw`. 0, a status, or an `errno` with a minus.
    int32_t (*open)(const char *format, const char *id, const int64_t *cells, int (*is_over)(void *), void *opaque,
                    pion_ffmpeg_raw_t *raw, void **device);
    // Never waits. PION_FFMPEG_RAW_LATER: nothing yet; PION_FFMPEG_RAW_GONE: the device is gone; else as `open`.
    int32_t (*read)(void *device, pion_ffmpeg_piece_t *piece);
    void (*close)(void *device);
    // Both structures above are part of what has to fit.
    int64_t raw_size, piece_size;
} pion_ffmpeg_system_t;

// For all devices opened from now on. It has to stay where it is.
void pion_ffmpeg_use_system(const pion_ffmpeg_system_t *system);

#endif
