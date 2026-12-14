#ifndef PION_NATIVE_AUDIO_LOOPBACK_H
#define PION_NATIVE_AUDIO_LOOPBACK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge capturing what the system plays (audio loopback), without any UI
// framework:
// - macOS 14.2+: a Core Audio process tap (`CATapDescription`, built through the Objective-C
//   runtime from plain C) on a private aggregate device, read by an IOProc.
// - Windows: WASAPI shared-mode loopback (`AUDCLNT_STREAMFLAGS_LOOPBACK`) on the default render
//   endpoint, read by a dedicated capture thread.
// - Linux: the default sink's monitor source (`@DEFAULT_MONITOR@`) through `libpulse.so.0`
//   loaded with `dlopen` (PulseAudio or PipeWire's Pulse server): an asynchronous record stream on
//   a `pa_threaded_mainloop`, whose read callback is the producer. The library is never linked at
//   build time, and stopping the mainloop never waits on audio (idle or suspended sinks).
// - iOS and Android: `PION_AUDIO_LOOPBACK_E_UNSUPPORTED`.
// A synthetic source (a deterministic triangle wave, either produced on a pacing thread or fed
// by the caller) runs the very same pipeline on every platform for tests and benchmarks.
//
// Output: fixed blocks of `frame_ms` (10/20/40/60 ms) of interleaved little-endian `float` or
// `int16_t` PCM at 16/24/48 kHz, mono or stereo. The producer (the OS audio callback or capture
// thread) mixes channels, resamples linearly and writes whole blocks into a bounded ring
// without allocating, locking or calling back into the caller; when the ring is full the oldest
// block is overwritten, and readers count what they lost (`frames_dropped`).
//
// Concurrency & lifetime safety:
// - Streams live in a table of 16-bit slot + 47-bit generation handles (never raw pointers).
//   Each slot packs `generation << 17 | closing << 16 | inflight` into one atomic word, so a
//   call validates and pins its handle with one compare-and-swap. Reads of one stream serialize
//   on its `read_lock` (the ring has a single consumer); `stats` does not take it. Neither lock
//   is ever held while taking `g_table_lock`.
// - `close` sets `closing` under `g_table_lock`, stops the producer (the IOProc is stopped and
//   destroyed, capture threads are joined) and waits until no callback runs, wakes blocked
//   readers, waits on the condition variable until `inflight` drains, and only then frees the
//   ring and the OS objects. A concurrent or repeated `close` of the same handle returns 0 once
//   the stream is gone; every other later use returns `PION_AUDIO_LOOPBACK_E_BAD_HANDLE`.
// - The ring is a sequence-locked block array: the producer marks a block odd while it writes
//   it and even (`2 * block + 2`) once complete, then publishes `head`; a reader validates the
//   block's sequence before and after copying, so a block the producer overwrote meanwhile is
//   counted as dropped, never returned torn.

// Status codes.
#define PION_AUDIO_LOOPBACK_E_INVALID_ARG        (-1)
#define PION_AUDIO_LOOPBACK_E_BUFFER_TOO_SMALL   (-2)
#define PION_AUDIO_LOOPBACK_E_WOULD_BLOCK        (-3)
#define PION_AUDIO_LOOPBACK_E_CLOSED             (-4)
#define PION_AUDIO_LOOPBACK_E_BAD_HANDLE         (-5)
#define PION_AUDIO_LOOPBACK_E_PERMISSION_DENIED  (-6)
#define PION_AUDIO_LOOPBACK_E_UNSUPPORTED        (-7)
#define PION_AUDIO_LOOPBACK_E_DEVICE_UNAVAILABLE (-8)
#define PION_AUDIO_LOOPBACK_E_NOMEM              (-9)
#define PION_AUDIO_LOOPBACK_E_TABLE_FULL         (-10)
#define PION_AUDIO_LOOPBACK_E_INTERNAL           (-11)

// Limits.
#define PION_AUDIO_LOOPBACK_MAX_RING_MS      5000
#define PION_AUDIO_LOOPBACK_MAX_SOURCE_CH    64
#define PION_AUDIO_LOOPBACK_MAX_TIMEOUT_MS   3600000

// `stats` output slots (`int64_t out[PION_AUDIO_LOOPBACK_STATS_LEN]`).
#define PION_AUDIO_LOOPBACK_STAT_CAPTURED      0 // sample frames written into the ring
#define PION_AUDIO_LOOPBACK_STAT_READ          1 // sample frames returned by reads
#define PION_AUDIO_LOOPBACK_STAT_DROPPED       2 // sample frames overwritten before being read
#define PION_AUDIO_LOOPBACK_STAT_SAMPLE_RATE   3
#define PION_AUDIO_LOOPBACK_STAT_CHANNELS      4
#define PION_AUDIO_LOOPBACK_STAT_FRAME_SAMPLES 5 // sample frames per block
#define PION_AUDIO_LOOPBACK_STAT_EXCLUDES_SELF 6 // 1 when this process's own output is excluded
#define PION_AUDIO_LOOPBACK_STAT_SOURCE_RATE   7 // rate the backend delivers (0 until known)
#define PION_AUDIO_LOOPBACK_STATS_LEN          8

// Backend of this build: "coreaudio-process-tap", "wasapi-loopback", "pulse-monitor" or "none"
// (static storage).
const char *pion_audio_loopback_backend(void);
// 0 when the platform backend can be opened on this OS (macOS 14.2+ process taps present,
// `libpulse.so.0` loadable, Windows), else a negative status. Opens no device and never
// prompts for a permission.
int32_t pion_audio_loopback_probe(void);
// 1 when the backend can leave this process's own output out of the capture (process taps).
int32_t pion_audio_loopback_can_exclude_self(void);

// Opens a loopback capture of the system output. `sample_rate` 16000/24000/48000, `channels`
// 1 or 2, `frame_ms` 10/20/40/60, `ring_ms` in `frame_ms..=5000`. `exclude_self` asks the
// backend to leave this process's output out (honoured where `can_exclude_self` is 1).
// Returns a handle (> 0) or a negative status. macOS: when the tap's aggregate device does not
// start within 1 s (System Audio Recording permission missing or its prompt pending), the
// capture is torn down and `E_PERMISSION_DENIED` returned.
int64_t pion_audio_loopback_open(
    int32_t sample_rate,
    int32_t channels,
    int32_t frame_ms,
    int32_t ring_ms,
    int32_t exclude_self);

// Opens a synthetic stream: a triangle wave of `tone_hz` (1..20000) at amplitude 0.5 produced
// at `source_rate` (8000..384000) with `source_channels` (1..64; channel `c` is shifted by a
// quarter period per channel), run through the same mix / resample / ring pipeline.
// `speed_pct` > 0 starts a thread producing 10 ms chunks at `speed_pct` % of real time
// (100 = real time); 0 starts no thread and the caller feeds it with
// `pion_audio_loopback_synthetic_feed` / `pion_audio_loopback_inject_f32`.
int64_t pion_audio_loopback_open_synthetic(
    int32_t sample_rate,
    int32_t channels,
    int32_t frame_ms,
    int32_t ring_ms,
    int32_t source_rate,
    int32_t source_channels,
    int32_t tone_hz,
    int32_t speed_pct);
// Produces the next `frames` (1..=source_rate * 10) source frames of a fed (speed 0) synthetic
// stream on the calling thread. Returns `frames` or a negative status.
int32_t pion_audio_loopback_synthetic_feed(int64_t h, int32_t frames);
// Feeds caller-supplied interleaved `float` source frames (`frames * source_channels` values at
// `data`, `data_len` bytes) into a fed synthetic stream instead of the tone. Returns `frames`.
int32_t pion_audio_loopback_inject_f32(
    int64_t h,
    const uint8_t *data,
    int64_t data_len,
    int32_t frames);

// Reads the oldest complete block into `out` (`out_len` bytes, at least one block:
// `frame_samples * channels * 4` for f32, `* 2` for i16). `timeout_ms` 0 returns
// `PION_AUDIO_LOOPBACK_E_WOULD_BLOCK` at once when no block is ready, a positive value waits up
// to that long, -1 waits until a block arrives or the stream closes. Returns the sample frames
// per channel written (one block), or a negative status: `E_CLOSED` once `close` has begun,
// the backend's failure (`E_DEVICE_UNAVAILABLE`, ...) when the device went away and the ring is
// empty. i16 samples are `round_half_even(x * 32768)` saturated to `[-32768, 32767]`, NaN 0.
int32_t pion_audio_loopback_read_f32(int64_t h, uint8_t *out, int64_t out_len, int32_t timeout_ms);
int32_t pion_audio_loopback_read_i16(int64_t h, uint8_t *out, int64_t out_len, int32_t timeout_ms);

// Writes the `PION_AUDIO_LOOPBACK_STAT_*` counters into `out`. Returns 0 or a negative status.
int32_t pion_audio_loopback_stats(int64_t h, int64_t *out);

// Stops and frees the stream (see above). Returns 0 or `E_BAD_HANDLE`.
int32_t pion_audio_loopback_close(int64_t h);

// Pure status mappings of each backend's native errors (exposed for tests; every platform).
int32_t pion_audio_loopback_map_osstatus(int32_t status);
int32_t pion_audio_loopback_map_hresult(int32_t hr);
int32_t pion_audio_loopback_map_pa_error(int32_t err);

#ifdef __cplusplus
}
#endif

#endif
