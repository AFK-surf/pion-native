// What pion_ffmpeg_devices_test.c shows and plays on macOS (pion_ffmpeg_devices_test_mac.m).
#ifndef PION_FFMPEG_DEVICES_TEST_MAC_H
#define PION_FFMPEG_DEVICES_TEST_MAC_H

#include <stdint.h>

// Windows belong to the first thread: `run` gets another one.
int on_main_thread(int (*run)(int, char **), int argc, char **argv);
int screen_open(void); // a window of 160x160 in the corner, above all others
void screen_fill(uint32_t rgb);
void screen_close(void);
int sound_open(const char *device); // by its unique id
void sound_beep(int64_t at_us);     // 100 ms of 1000 Hz, by CLOCK_MONOTONIC
void sound_close(void);

#endif
