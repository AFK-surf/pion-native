// A device that a test makes itself, for pion_ffmpeg_device.h with PION_FFMPEG_TESTING: its times and those of the
// clocks are what the test says, so that ten minutes take no longer than their samples. The formats are `fake-mono`,
// `fake-real`, `fake-smooth` and `fake-own`, by the clock the device is said to have.
#ifndef PION_FFMPEG_FAKE_H
#define PION_FFMPEG_FAKE_H

#include <libavcodec/avcodec.h>
#include <stdint.h>

typedef struct pion_ffmpeg_fake {
    int (*open)(int sound, AVCodecParameters *par, AVRational *rate);
    // Fills `pkt`, whose pts is in microseconds of the device's clock, and says what our clock and the time of day show
    // as it comes. Or an AVERROR.
    int (*read)(int sound, AVPacket *pkt, int64_t *now, int64_t *real);
    void (*close)(int sound);
    int64_t (*clock)(void); // what our clock shows
    int patient; // waits for room in the queue, as no real device does
} pion_ffmpeg_fake_t;

void pion_ffmpeg_test_fake(const pion_ffmpeg_fake_t *fake); // for the devices opened from now on

#endif
