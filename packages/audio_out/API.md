# audio_out: every public type and function

<!-- Written from src/ by `pionc run packages/aio/e2e/docs -- write`. Do not edit it here. -->

How they work together, with examples: [README.md](README.md), [中文说明](README.zh.md).

## What there is

- **[Playing](#playing)**
  - Types: [`AudioOutError`](#audioouterror), [`AudioOutOptions`](#audiooutoptions), [`AudioClock`](#audioclock), [`AudioOut`](#audioout)
  - Functions: [`default_options`](#default_options), [`backend`](#backend), [`mono_us`](#mono_us), [`f32_bytes`](#f32_bytes)
  - `AudioOutError`: [`from_status`](#audioouterrorfrom_status), [`status`](#audioouterrorstatus), [`message`](#audioouterrormessage)
  - `AudioClock`: [`position_at`](#audioclockposition_at)
  - `AudioOut`: [`open`](#audiooutopen), [`open_fake`](#audiooutopen_fake), [`write_f32_bytes`](#audiooutwrite_f32_bytes), [`write_i16_bytes`](#audiooutwrite_i16_bytes), [`drain`](#audiooutdrain), [`pause`](#audiooutpause), [`flush`](#audiooutflush), [`set_volume`](#audiooutset_volume), [`clock`](#audiooutclock), [`close`](#audiooutclose), [`fake_advance`](#audiooutfake_advance), [`fake_set_latency`](#audiooutfake_set_latency), [`fake_sleep`](#audiooutfake_sleep), [`fake_device_change`](#audiooutfake_device_change), [`fake_set_no_device`](#audiooutfake_set_no_device)

## Playing

### `AudioOutError`

```pion
pub enum AudioOutError {
  InvalidArg
  Closed
  BadHandle
  Unsupported
  NoMem
  TableFull
  Internal
  Other(Int)
}
```

An audio output error.

### `AudioOutError::from_status`

```pion
pub fn AudioOutError::from_status(rc : Int) -> Option[AudioOutError]
```

The error of a native status code; `None` for one that is no error (0 or more).

### `AudioOutError::status`

```pion
pub fn AudioOutError::status(self : AudioOutError) -> Int
```

The native status code of this error.

### `AudioOutError::message`

```pion
pub fn AudioOutError::message(self : AudioOutError) -> String
```

A short English description.

### `AudioOutOptions`

```pion
pub val struct AudioOutOptions {
  /// 8000 to 192000.
  pub sample_rate : Int
  /// 1 to 8, in the order of the README's table.
  pub channels : Int
  /// What the device should hold, 10 to 2000 ms. Short: a jump is heard sooner. Long: a busy machine leaves fewer gaps.
  pub buffer_ms : Int
}
```

Configuration for `AudioOut::open` and `AudioOut::open_fake`.

### `default_options`

```pion
pub fn default_options() -> AudioOutOptions
```

Default options: 48 kHz, stereo, 40 ms target hardware buffer.

### `AudioClock`

```pion
pub val struct AudioClock {
  /// The frame that is heard at `at_mono_us`. Never goes back; once everything was heard it equals
  /// `written_frames`.
  pub position_frames : Int64
  /// The moment of the call, on the clock of `mono_us()`.
  pub at_mono_us : Int64
  /// `true` while sound is heard. `false` once a pause has reached the speaker, in a gap and at the end.
  pub advancing : Bool
  /// Where the sound heard now began without a gap: `position_at` gives nothing before it.
  pub start_frames : Int64
  /// How far it goes on for certain: `position_at` gives nothing beyond it.
  pub limit_frames : Int64
  /// All frames taken so far, those dropped by `flush` too.
  pub written_frames : Int64
  /// Frames not yet handed to the device.
  pub buffered_frames : Int64
  /// How long until a frame handed to the device now is heard. To show, not to calculate with:
  /// `position_frames` has it in it.
  pub latency_us : Int64
  pub sample_rate : Int
  pub paused : Bool
  /// `true` while no real device plays, for a hint to the user. A player needs no other code for it.
  pub no_device : Bool
  /// How often playback moved to another device, or came back after the device was lost.
  pub device_changes : Int64
  /// How often the sound ran out, the end included.
  pub underruns : Int64
}
```

What is heard at the moment of the call. Frames are counted from 0 in the order they were written; `flush` does not start again. All of it means the same with and without a device.

### `AudioClock::position_at`

```pion
pub fn AudioClock::position_at(self : AudioClock, mono_us : Int64) -> Int64
```

The frame heard at `mono_us`, for example when the next picture is shown. While `advancing` it moves with time, for moments before `at_mono_us` backwards, always within `start_frames..=limit_frames`; otherwise it is `position_frames` for every moment.

### `backend`

```pion
pub fn backend() -> String
```

Name of the platform backend compiled into this build (`"coreaudio"`, `"wasapi"`, `"pulse+alsa"` or `"none"`).

### `mono_us`

```pion
pub fn mono_us() -> Int64
```

Current monotonic clock in microseconds (same clock domain as `AudioClock.at_mono_us`).

### `AudioOut`

```pion
pub val struct AudioOut
```

Handle to an open PCM audio output stream (`Send`, generation-checked).

### `AudioOut::open`

```pion
pub fn AudioOut::open(opts : AudioOutOptions) -> Result[AudioOut, AudioOutError]
```

Opens the system's default output, and follows it when it changes. Returns after at most about half a second: until the system has answered, and whenever there is no device, a silent one plays in real time, and about every second the system is asked again. `Err(Unsupported)` on iOS and Android.

### `AudioOut::open_fake`

```pion
pub fn AudioOut::open_fake(opts : AudioOutOptions) -> Result[AudioOut, AudioOutError]
```

Opens a deterministic fake audio output device for tests without real speakers.

### `AudioOut::write_f32_bytes`

```pion
pub fn AudioOut::write_f32_bytes(self : AudioOut, pcm : Bytes, timeout_ms : Int = 0) -> Result[Int, AudioOutError]
```

Writes interleaved little-endian float32 samples (`frames * channels * 4` bytes; the channel order is in the README). Takes as many frames as there is room for and returns their number; with no room it waits up to `timeout_ms`, then returns 0. A sample that is no finite number is played as 0.

### `AudioOut::write_i16_bytes`

```pion
pub fn AudioOut::write_i16_bytes(self : AudioOut, pcm : Bytes, timeout_ms : Int = 0) -> Result[Int, AudioOutError]
```

`write_f32_bytes` for signed 16-bit little-endian samples (`frames * channels * 2` bytes). Both may be mixed.

### `AudioOut::drain`

```pion
pub fn AudioOut::drain(self : AudioOut, timeout_ms : Int) -> Result[Bool, AudioOutError]
```

Waits until everything written before this call was heard: `Ok(true)`, or `Ok(false)` once `timeout_ms` is over (always so while paused). It neither stops nor closes anything: to play to the end, `drain`, then `close`.

### `AudioOut::pause`

```pion
pub fn AudioOut::pause(self : AudioOut, paused : Bool) -> Result[Unit, AudioOutError]
```

Pauses (`true`) or resumes (`false`); no sample is lost or played twice. What the device already has, about one buffer, is still heard.

### `AudioOut::flush`

```pion
pub fn AudioOut::flush(self : AudioOut) -> Result[Unit, AudioOutError]
```

Drops what was not yet handed to the device. To seek: `flush()`, then read `written_frames`; that is the number of the next frame written. The last buffer of the old sound is still heard, and `position_frames` stays below that number until then.

### `f32_bytes`

```pion
pub fn f32_bytes(samples : Array[Double]) -> Bytes
```

Packs interleaved floating-point samples into little-endian float32 PCM `Bytes` suitable for `AudioOut::write_f32_bytes`.

### `AudioOut::set_volume`

```pion
pub fn AudioOut::set_volume(self : AudioOut, volume : Double) -> Result[Unit, AudioOutError]
```

Sets linear gain in `0.0..=2.0` (reached within 256 frames, without a click).

### `AudioOut::clock`

```pion
pub fn AudioOut::clock(self : AudioOut) -> Result[AudioClock, AudioOutError]
```

What is heard now. Waits for no device and no writer: ask it before every picture.

### `AudioOut::close`

```pion
pub fn AudioOut::close(self : AudioOut) -> Result[Unit, AudioOutError]
```

Stops at once: what was not yet heard is lost (`drain` first to hear it). Calls that wait in other threads end with `Err(Closed)`.

### `AudioOut::fake_advance`

```pion
pub fn AudioOut::fake_advance(self : AudioOut, frames : Int) -> Result[Bytes, AudioOutError]
```

Fake device only: it takes and plays `frames` frames, returned as interleaved float32 bytes. It says how late it is, then takes them, and holds as much silence as sound, like a real one.

### `AudioOut::fake_set_latency`

```pion
pub fn AudioOut::fake_set_latency(self : AudioOut, latency_us : Int64) -> Result[Unit, AudioOutError]
```

Fake device only: sets the simulated hardware latency in microseconds.

### `AudioOut::fake_sleep`

```pion
pub fn AudioOut::fake_sleep(self : AudioOut, us : Int64) -> Result[Unit, AudioOutError]
```

Fake device only: the clock goes on by `us` while the device stands still, like a machine that sleeps.

### `AudioOut::fake_device_change`

```pion
pub fn AudioOut::fake_device_change(self : AudioOut) -> Result[Unit, AudioOutError]
```

Fake device only: counts a default-device hot-swap.

### `AudioOut::fake_set_no_device`

```pion
pub fn AudioOut::fake_set_no_device(self : AudioOut, no_device : Bool) -> Result[Unit, AudioOutError]
```

Fake device only: toggles the `no_device` flag.
