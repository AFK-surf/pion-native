#ifndef PION_NATIVE_FFMPEG_H
#define PION_NATIVE_FFMPEG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge over the system FFmpeg libraries (libavformat, libavcodec, libavutil,
// libswscale, libswresample), FFmpeg 5.1 or later.
//
// Concurrency & lifetime safety:
// - Readers and writers live in one table of 16-bit slot + 47-bit generation handles (never raw
//   pointers). Each slot packs `generation << 17 | closing << 16 | inflight` into one atomic word,
//   so an operation validates and pins its handle with a single compare-and-swap, then serializes
//   on the slot's own `conn_lock` (FFmpeg contexts are not thread-safe). `conn_lock` is never held
//   while taking `g_table_lock`.
// - `*_close` sets `closing` under `g_table_lock`, waits on the condition variable until `inflight`
//   drains, and only then frees the FFmpeg contexts, outside every lock.
// - Every length, size and rate is checked before FFmpeg sees it. Pixels are RGBA, 4 bytes each,
//   rows top-down without padding; samples are interleaved little-endian `int16_t`.
//
// Failures are negative: FFmpeg's own AVERROR codes unchanged, or one of the bridge codes below.

#define PION_FFMPEG_E_BAD_HANDLE  (-10001)
#define PION_FFMPEG_E_TABLE_FULL  (-10002)
#define PION_FFMPEG_E_BAD_ARG     (-10003)
#define PION_FFMPEG_E_NO_STREAM   (-10004) // the input has none of the requested streams
#define PION_FFMPEG_E_NO_CODEC    (-10005) // this FFmpeg build has no such decoder / encoder
#define PION_FFMPEG_E_LIMIT       (-10006) // a picture or buffer past the limits below
#define PION_FFMPEG_E_STATE       (-10007) // a writer that is finished or that failed before
#define PION_FFMPEG_E_BAD_OPTION  (-10008) // an encoder option the encoder does not have
#define PION_FFMPEG_E_NOMEM       (-10009)

#define PION_FFMPEG_MAX_SIDE      65535
#define PION_FFMPEG_MAX_PIXELS    ((int64_t)1 << 28) // 1 GiB of RGBA
#define PION_FFMPEG_MAX_RATE      768000
#define PION_FFMPEG_MAX_CHANNELS  64
#define PION_FFMPEG_NAME_CAP      64

#define PION_FFMPEG_KIND_OTHER    0
#define PION_FFMPEG_KIND_VIDEO    1
#define PION_FFMPEG_KIND_AUDIO    2
#define PION_FFMPEG_KIND_SUBTITLE 3

// What is not known in an int64 cell.
#define PION_FFMPEG_UNKNOWN INT64_MIN

const char *pion_ffmpeg_version(void);
const char *pion_ffmpeg_license(void);
void pion_ffmpeg_set_log_level(int32_t level);
// Describes `code` in at most `cap` bytes with the NUL.
void pion_ffmpeg_strerror(int32_t code, char *buf, int64_t cap);
// 1 when this FFmpeg build has the encoder / decoder of that name (NUL-terminated at `len`).
int32_t pion_ffmpeg_has_codec(const char *name, int64_t len, int32_t encoder);
void pion_ffmpeg_free(void *p);

// Reader configuration cells.
#define PION_FFMPEG_RCFG_VIDEO    0 // decode the best video stream
#define PION_FFMPEG_RCFG_AUDIO    1 // decode the best audio stream
#define PION_FFMPEG_RCFG_WIDTH    2 // output size; 0 = the source's (one 0: keep the aspect ratio)
#define PION_FFMPEG_RCFG_HEIGHT   3
#define PION_FFMPEG_RCFG_RATE     4 // output sample rate; 0 = the source's
#define PION_FFMPEG_RCFG_CHANNELS 5 // output channels; 0 = the source's
#define PION_FFMPEG_RCFG_THREADS  6 // decoder threads; 0 = automatic
#define PION_FFMPEG_RCFG_CELLS    7

// Opens a file (only FFmpeg's `file` protocol, also for whatever the file refers to), or a copy of
// `data` (no protocol at all). Returns a handle or a negative status.
int64_t pion_ffmpeg_reader_open(const char *path, int64_t path_len, const int64_t *cfg);
int64_t pion_ffmpeg_reader_open_bytes(const uint8_t *data, int64_t len, const int64_t *cfg);
int32_t pion_ffmpeg_reader_close(int64_t h);

// info[4]: duration (us) or UNKNOWN, bit rate (0 = unknown), selected video stream or -1, selected
// audio stream or -1. `format` takes NAME_CAP bytes. Returns the number of streams.
int32_t pion_ffmpeg_reader_info(int64_t h, int64_t *info, char *format);

// info[14]: kind, width, height, frame rate num / den, sample aspect ratio num / den (0 = unknown),
// clockwise rotation in degrees to show the picture upright (0..359), sample rate, channels,
// duration (us) or UNKNOWN, bit rate, attached picture (0 / 1), default (0 / 1).
// `codec` and `pixel_format` take NAME_CAP bytes each.
int32_t pion_ffmpeg_reader_stream(int64_t h, int32_t index, int64_t *info, char *codec, char *pixel_format);

// Decodes the next frame of the selected streams. Returns its length in bytes with `*out` (free it
// with pion_ffmpeg_free) and info[8]: kind, pts (us), duration (us, 0 = unknown), width, height,
// sample rate, channels, samples per channel; 0 at the end; or a negative status.
int64_t pion_ffmpeg_reader_next(int64_t h, uint8_t **out, int64_t *info);

// Moves to `pos_us` (>= 0): the next frame of each stream is the first one that ends after it.
int32_t pion_ffmpeg_reader_seek(int64_t h, int64_t pos_us);

// Writer configuration cells.
#define PION_FFMPEG_WCFG_VIDEO     0
#define PION_FFMPEG_WCFG_WIDTH     1
#define PION_FFMPEG_WCFG_HEIGHT    2
#define PION_FFMPEG_WCFG_FPS_NUM   3
#define PION_FFMPEG_WCFG_FPS_DEN   4
#define PION_FFMPEG_WCFG_VBITRATE  5 // 0 = the encoder's default
#define PION_FFMPEG_WCFG_AUDIO     6
#define PION_FFMPEG_WCFG_RATE      7
#define PION_FFMPEG_WCFG_CHANNELS  8
#define PION_FFMPEG_WCFG_ABITRATE  9
#define PION_FFMPEG_WCFG_THREADS   10
#define PION_FFMPEG_WCFG_CELLS     11

// Creates (or truncates) `path`. `names` holds six NUL-terminated strings one after another:
// container format, video encoder, pixel format, audio encoder (each may be empty: chosen from the
// file name / container / encoder), then the video and the audio encoder options, each a list of
// `key=value` lines. `names_len` counts all six NULs.
int64_t pion_ffmpeg_writer_open(const char *path, int64_t path_len, const char *names, int64_t names_len,
                                const int64_t *cfg);
// Encodes one picture of exactly width * height * 4 bytes. `pts_us` < 0 places it one frame after the last;
// otherwise it goes to the nearest frame slot. Returns 1, or 0 when that slot is already taken (dropped).
int32_t pion_ffmpeg_writer_video(int64_t h, const uint8_t *rgba, int64_t len, int64_t pts_us);
// Encodes interleaved PCM16 that follows the samples before it; `len` is whole sample frames.
int32_t pion_ffmpeg_writer_audio(int64_t h, const uint8_t *pcm, int64_t len);
// Flushes the encoders, writes the trailer and closes the file. The handle stays until closed.
int32_t pion_ffmpeg_writer_finish(int64_t h);
// Frees the writer. A file that was not finished is left incomplete.
int32_t pion_ffmpeg_writer_close(int64_t h);

#ifdef __cplusplus
}
#endif

#endif
