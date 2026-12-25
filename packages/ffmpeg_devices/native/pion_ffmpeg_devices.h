// Which cameras, microphones and screens there are, and whether this program may use them. Opening and reading them is
// `pion_ffmpeg_reader_open_devices` of packages/ffmpeg: this library only makes FFmpeg's devices known to it.
#ifndef PION_FFMPEG_DEVICES_H
#define PION_FFMPEG_DEVICES_H

#include <stdint.h>

#define PION_FFMPEG_DEVICES_CAMERA     0
#define PION_FFMPEG_DEVICES_MICROPHONE 1
#define PION_FFMPEG_DEVICES_SCREEN     2

#define PION_FFMPEG_DEVICES_ALLOWED     0
#define PION_FFMPEG_DEVICES_DENIED      1
#define PION_FFMPEG_DEVICES_UNSUPPORTED 2
#define PION_FFMPEG_DEVICES_NOT_ASKED   3 // the system asks its user first, once `ask_access` lets it

#define PION_FFMPEG_DEVICES_E_NOMEM      (-10009) // as in pion_ffmpeg.h
#define PION_FFMPEG_DEVICES_E_NO_PURPOSE (-10127)

// Makes the devices known. Before `reader_open_devices`; again does nothing.
void pion_ffmpeg_devices_register(void);
// How many of `kind` there are, 0 also where the system offers none to look for. `*out` (free it with
// pion_ffmpeg_devices_free; NULL for none) has a line for each: format, id, name, 1 for the system's default,
// separated by tabs. The id of a screen has the place of the screen behind a space: `:0 0,0,1920x1080`.
int32_t pion_ffmpeg_devices_list(int32_t kind, char **out);
void pion_ffmpeg_devices_free(void *p);
// PION_FFMPEG_DEVICES_ALLOWED, _DENIED, _UNSUPPORTED or _NOT_ASKED. Asks nobody.
int32_t pion_ffmpeg_devices_access(int32_t kind);
// Lets the system show its question if it has one, and returns without waiting for the answer: what `access` says then.
// Or PION_FFMPEG_DEVICES_E_NO_PURPOSE.
int32_t pion_ffmpeg_devices_ask(int32_t kind);

#if defined(__APPLE__)
// Of pion_ffmpeg_devices_mac.m.
typedef void (*pion_ffmpeg_put_device_t)(void *to, const char *format, const char *id, const char *name, int is_default);
void pion_ffmpeg_mac_list(int32_t kind, pion_ffmpeg_put_device_t put, void *to);
int32_t pion_ffmpeg_mac_access(int32_t kind);
int32_t pion_ffmpeg_mac_ask(int32_t kind);
struct pion_ffmpeg_system;
extern const struct pion_ffmpeg_system pion_ffmpeg_mac;
#endif

#endif
