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
// v0.2.0
#define PION_AUDIO_LOOPBACK_E_TIMED_OUT          (-12) // the backend did not become ready in time
#define PION_AUDIO_LOOPBACK_E_CANCELLED          (-13) // the open's cancel token was cancelled
// `exclude_self` was asked for but this process's own audio object cannot be found (macOS
// process taps): the capture is refused instead of silently including this process.
#define PION_AUDIO_LOOPBACK_E_SELF_UNAVAILABLE   (-14)

// Limits.
#define PION_AUDIO_LOOPBACK_MAX_RING_MS      5000
#define PION_AUDIO_LOOPBACK_MAX_SOURCE_CH    64
#define PION_AUDIO_LOOPBACK_MAX_TIMEOUT_MS   3600000
// Default limit of `pion_audio_loopback_open` for the backend to become ready (v0.2.0).
#define PION_AUDIO_LOOPBACK_OPEN_TIMEOUT_MS  500
// Cancel tokens that may exist at once.
#define PION_AUDIO_LOOPBACK_MAX_CANCEL       256

// Source sample formats (`classify_lpcm`, `inject_buffers`).
#define PION_AUDIO_LOOPBACK_PCM_F32 1 // little-endian IEEE float32
#define PION_AUDIO_LOOPBACK_PCM_I16 2 // little-endian signed int16 (full scale 32768)
#define PION_AUDIO_LOOPBACK_PCM_I32 3 // little-endian signed int32 (full scale 2^31)
#define PION_AUDIO_LOOPBACK_PCM_NONINTERLEAVED 0x100 // `classify_lpcm` flag: one buffer per channel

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

// Opens a loopback capture of the system output (`pion_audio_loopback_open_ex` with
// `PION_AUDIO_LOOPBACK_OPEN_TIMEOUT_MS` and no cancel token). `sample_rate` 16000/24000/48000, `channels`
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

// v0.2.0: `open` with a limit and a way to give up. `timeout_ms` (1..=MAX_TIMEOUT_MS, or -1 for
// no limit) bounds how long the backend may take to become ready: Linux bounds the whole
// PulseAudio handshake (context connect, then the record stream), so an unresponsive server
// fails with `E_TIMED_OUT` instead of blocking the caller; macOS keeps its own 1 s permission
// check; WASAPI initialization is synchronous. `cancel` is 0 or a token from
// `pion_audio_loopback_cancel_new`: cancelling it from another thread makes a pending open
// return `E_CANCELLED` within one 10 ms wait slice (Linux handshake, macOS permission check;
// every backend checks it before it starts). Whatever the outcome, everything the attempt
// created (mainloop thread, context, stream, tap, aggregate device) is released before return.
int64_t pion_audio_loopback_open_ex(
    int32_t sample_rate,
    int32_t channels,
    int32_t frame_ms,
    int32_t ring_ms,
    int32_t exclude_self,
    int32_t timeout_ms,
    int64_t cancel);

// Cancel tokens: generation-checked handles into a static table (never freed memory, so a
// token used after `cancel_free` is `E_BAD_HANDLE`, never a dangling pointer).
// Returns a token (> 0) or `E_TABLE_FULL`.
int64_t pion_audio_loopback_cancel_new(void);
// Cancels the token (idempotent). 0 or `E_BAD_HANDLE`.
int32_t pion_audio_loopback_cancel(int64_t token);
// 1 cancelled, 0 not, or `E_BAD_HANDLE`.
int32_t pion_audio_loopback_cancel_state(int64_t token);
// Releases the token; an open still using it carries on as if it were never cancelled again.
// 0 or `E_BAD_HANDLE`.
int32_t pion_audio_loopback_cancel_free(int64_t token);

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

// v0.2.0: feeds caller-supplied source PCM into a fed synthetic stream through the very
// conversion the Core Audio IOProc uses: `nbuf` buffers (`data[b]`, `bytes[b]` bytes holding
// `channels[b]` interleaved channels each: one buffer of all channels is interleaved, one buffer
// per channel is non-interleaved) of `fmt` (`PION_AUDIO_LOOPBACK_PCM_*`). The channels of all
// buffers, in order, must add up to the source's channel count; frames are the fewest any buffer
// holds. Returns the frames fed or a negative status.
int32_t pion_audio_loopback_inject_buffers(
    int64_t h,
    int32_t fmt,
    int32_t nbuf,
    const void *const *data,
    const uint32_t *channels,
    const uint32_t *bytes);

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
// v0.2.0, pure (every platform): the source format of a linear-PCM stream description (Core
// Audio `AudioStreamBasicDescription` fields: `mFormatFlags`, `mBitsPerChannel`,
// `mBytesPerFrame`, `mChannelsPerFrame`) as `PION_AUDIO_LOOPBACK_PCM_*`, OR-ed with
// `PION_AUDIO_LOOPBACK_PCM_NONINTERLEAVED`, or `E_UNSUPPORTED` (big-endian, unsigned, 8/24/64-bit,
// inconsistent frame sizes, 0 or more than MAX_SOURCE_CH channels).
int32_t pion_audio_loopback_classify_lpcm(uint32_t flags, uint32_t bits, uint32_t bytes_per_frame, uint32_t channels);
// v0.2.0, pure: the verdict on this process's own audio object for `exclude_self`, from the
// status and object of `kAudioHardwarePropertyTranslatePIDToProcessObject`: 0 when it can be
// excluded, else `E_SELF_UNAVAILABLE` (never a silent capture that includes this process).
int32_t pion_audio_loopback_map_self_process(int32_t status, uint32_t object_id);

#ifdef __cplusplus
}
#endif

#endif
