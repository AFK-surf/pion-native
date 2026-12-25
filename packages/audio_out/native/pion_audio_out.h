#ifndef PION_NATIVE_AUDIO_OUT_H
#define PION_NATIVE_AUDIO_OUT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// PCM audio playback, with no UI framework and no build-time dependency on a Linux audio library.
// - macOS: Core Audio's default output unit, which follows the default device.
// - Windows: WASAPI, shared mode, driven by events; follows the default device.
// - Linux: `libpulse.so.0` (PulseAudio, PipeWire), else ALSA's `default` (`libasound.so.2`), both
//   loaded with `dlopen`.
// - No device, or one that went away or stopped answering: a silent device takes the frames in real
//   time, and about every second the system is asked again. The clock means the same either way.
// - iOS and Android: `PION_AUDIO_OUT_E_UNSUPPORTED`.
//
// Threads: every function may be called from any thread. Streams live in a table of 16-bit slot +
// 47-bit generation handles, packed into one atomic word (`generation << 17 | closing << 16 |
// inflight`) and pinned with one CAS. Writers share `write_lock`; what feeds a device takes no lock,
// allocates nothing and never calls back into Pion. Calls that wait look every few milliseconds.
//
// Channel order: 1 mono; 2 L R; 3 L R C; 4 L R BL BR; 5 L R C BL BR; 6 L R C LFE BL BR;
// 7 L R C LFE BC SL SR; 8 L R C LFE BL BR SL SR (B = back, S = side).

// Status codes.
#define PION_AUDIO_OUT_E_INVALID_ARG  (-1)
#define PION_AUDIO_OUT_E_CLOSED       (-2)
#define PION_AUDIO_OUT_E_BAD_HANDLE   (-3)
#define PION_AUDIO_OUT_E_UNSUPPORTED  (-4)
#define PION_AUDIO_OUT_E_NOMEM        (-5)
#define PION_AUDIO_OUT_E_TABLE_FULL   (-6)
#define PION_AUDIO_OUT_E_INTERNAL     (-7)

// Limits.
#define PION_AUDIO_OUT_MIN_RATE       8000
#define PION_AUDIO_OUT_MAX_RATE       192000
#define PION_AUDIO_OUT_MAX_CHANNELS   8
#define PION_AUDIO_OUT_MIN_BUFFER_MS  10
#define PION_AUDIO_OUT_MAX_BUFFER_MS  2000
#define PION_AUDIO_OUT_MAX_TIMEOUT_MS 3600000

// What `open` opens.
#define PION_AUDIO_OUT_DEVICE 0 // the system's default output
#define PION_AUDIO_OUT_FAKE   1 // for tests: moves only with `fake_advance`
#define PION_AUDIO_OUT_SILENT 2 // the silent device, whatever the system has

// `clock` output slots (`int64_t out[PION_AUDIO_OUT_CLOCK_LEN]`). Frames are counted in the order they
// were written, from 0, and `flush` does not start again.
#define PION_AUDIO_OUT_CLK_POSITION_FRAMES 0  // the frame heard at `AT_MONO_US`; never goes back
#define PION_AUDIO_OUT_CLK_AT_MONO_US      1  // the moment of this call
#define PION_AUDIO_OUT_CLK_ADVANCING       2  // 1 while sound is heard: `POSITION` moves with time
#define PION_AUDIO_OUT_CLK_START_FRAMES    3  // where the sound heard now began ...
#define PION_AUDIO_OUT_CLK_LIMIT_FRAMES    4  // ... and how far it goes on for certain
#define PION_AUDIO_OUT_CLK_WRITTEN_FRAMES  5  // all frames taken by `write`, flushed ones too
#define PION_AUDIO_OUT_CLK_BUFFERED_FRAMES 6  // not yet handed to the device
#define PION_AUDIO_OUT_CLK_LATENCY_US      7  // until a frame handed over now is heard; not for sums
#define PION_AUDIO_OUT_CLK_SAMPLE_RATE     8
#define PION_AUDIO_OUT_CLK_PAUSED          9
#define PION_AUDIO_OUT_CLK_NO_DEVICE       10 // 1 while the silent device plays
#define PION_AUDIO_OUT_CLK_DEVICE_CHANGES  11 // moves to another device, and returns after a loss
#define PION_AUDIO_OUT_CLK_UNDERRUNS       12 // times the sound ran out, the end included
#define PION_AUDIO_OUT_CLOCK_LEN           13

// Backend compiled for this target: "coreaudio", "wasapi", "pulse+alsa" or "none".
const char *pion_audio_out_backend(void);

// Monotonic clock in microseconds (same clock domain as `PION_AUDIO_OUT_CLK_AT_MONO_US`).
int64_t pion_audio_out_mono_us(void);

// Opens a stream. `sample_rate` in 8000..=192000, `channels` in 1..=8, `buffer_ms` in 10..=2000,
// `kind` as above. Returns after at most about half a second: until the system has answered, the
// silent device plays. Returns a positive handle or a negative status.
int64_t pion_audio_out_open(int32_t sample_rate, int32_t channels, int32_t buffer_ms, int32_t kind);

// Takes up to `frames` interleaved frames, as many as there is room for; with none, waits up to
// `timeout_ms` (0 = not at all). Returns the frames taken (>= 0) or a negative status. A sample that is
// no finite number is played as 0. `write_i16` is the same for 16-bit samples; both may be mixed.
int32_t pion_audio_out_write_f32(int64_t h, const float *pcm, int64_t frames, int32_t timeout_ms);
int32_t pion_audio_out_write_i16(int64_t h, const int16_t *pcm, int64_t frames, int32_t timeout_ms);

// Waits until everything written before the call was heard. 1 = heard, 0 = `timeout_ms` is over (always
// so while paused), or a negative status. Neither stops nor closes anything.
int32_t pion_audio_out_drain(int64_t h, int32_t timeout_ms);

// Pauses (1) or resumes (0) with no frame lost or played twice. What the device already has is still
// heard: about one buffer.
int32_t pion_audio_out_pause(int64_t h, int32_t paused);

// Drops what was not yet handed to the device.
int32_t pion_audio_out_flush(int64_t h);

// Linear gain in 0.0..=2.0, reached within 256 frames.
int32_t pion_audio_out_set_volume(int64_t h, double volume);

// Fills `PION_AUDIO_OUT_CLOCK_LEN` values. Takes no lock and waits for no device.
int32_t pion_audio_out_clock(int64_t h, int64_t *out);

// Stops at once, whatever was not yet heard, and frees the stream. When it returns, also to a second
// thread that closes the same handle meanwhile, the stream is silent.
int32_t pion_audio_out_close(int64_t h);

// The fake device; `PION_AUDIO_OUT_E_INVALID_ARG` for any other. `advance` lets it take and play
// `frames` frames, copied to `captured_out` if given (`captured_cap` floats); returns `frames`.
// `sleep` moves the clock on while the device stands still, like a machine that sleeps.
int32_t pion_audio_out_fake_advance(int64_t h, int32_t frames, float *captured_out, int64_t captured_cap);
int32_t pion_audio_out_fake_set_latency(int64_t h, int64_t latency_us);
int32_t pion_audio_out_fake_sleep(int64_t h, int64_t us);
int32_t pion_audio_out_fake_device_change(int64_t h);
int32_t pion_audio_out_fake_set_no_device(int64_t h, int32_t no_device);

#if defined(PION_AUDIO_OUT_TESTING)
int64_t pion_audio_out_test_freed_in_use(void);               // streams freed while a call was in them
int32_t pion_audio_out_test_pin(int64_t h, uint32_t ms);     // a call that takes so long
int64_t pion_audio_out_test_pulse(int64_t *miscounts);       // Pulse's answers, and those that miscount our bytes
int32_t pion_audio_out_test_hold(int64_t h, int32_t held);    // the silent device stands still
#endif

#ifdef __cplusplus
}
#endif

#endif
