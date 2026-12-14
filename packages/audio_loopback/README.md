# audio_loopback

System audio loopback capture for Pion, with no UI framework: what the machine plays, as fixed
blocks of interleaved little-endian `f32` or `i16` PCM, ready for `opus::OpusEncoder`.

| Platform | Backend | Notes |
| --- | --- | --- |
| macOS 14.2+ | Core Audio process tap (`CATapDescription`, `AudioHardwareCreateProcessTap`) on a private aggregate device, read by an IOProc | Built from plain C11 through the Objective-C runtime; `exclude_self_pid` leaves this process's own output out. Older macOS releases report `Unsupported` |
| Windows | WASAPI shared-mode loopback of the default render endpoint (`AUDCLNT_STREAMFLAGS_LOOPBACK`, event driven), read by a capture thread | Captures every process |
| Linux | The default sink's monitor source (`@DEFAULT_MONITOR@`) through `libpulse.so.0` loaded with `dlopen` (PulseAudio, or PipeWire's Pulse server): an asynchronous record stream on a `pa_threaded_mainloop` | Never linked at build time: no library → `Unsupported`, no server → `DeviceUnavailable`. `close` returns at once even on an idle or suspended sink. Captures every client |
| iOS, Android | — | `Unsupported` |

## Usage

```pion
import "audio_loopback"
import "opus"

fn capture(world : World) -> Result[Unit, audio_loopback::LoopbackError] {
  let caps = audio_loopback::capabilities()
  if !caps.available {
    return Err(caps.unavailable_reason.unwrap_or(audio_loopback::LoopbackError::Unsupported))
  }
  // 48 kHz stereo, 20 ms blocks, 400 ms ring, own output excluded where possible.
  let s = audio_loopback::LoopbackStream::open(audio_loopback::LoopbackConfig::new())?
  let enc = match opus::OpusEncoder::new(48000, 2, opus::Application::Audio) {
    Ok(e) => e
    Err(_) => return Err(audio_loopback::LoopbackError::Internal)
  }
  let pcm = Bytes::new(s.i16_block_bytes()) // reused: reads allocate nothing
  let packet = Bytes::new(opus::MAX_ENCODED_PACKET)
  for _ in 0..<500 {
    match s.read_i16_into(pcm, timeout_ms=1000) {
      Ok(frames) => {
        let n = enc.encode_pcm16_status(pcm, 0, frames, packet)
        if n > 0 {
          // ... send packet[0, n)
        }
      }
      Err(audio_loopback::LoopbackError::WouldBlock) => () // nothing is playing (Windows, idle sinks)
      Err(e) => return Err(e)
    }
  }
  let st = s.stats()?
  io_println(world, "dropped " + st.frames_dropped.to_string() + " frames")
  s.close()
}
```

- `LoopbackConfig::new(sample_rate~ = 48000, channels~ = 2, frame_ms~ = 20, ring_capacity_ms~ = 400, exclude_self_pid~ = true)`:
  16 / 24 / 48 kHz, mono or stereo, 10 / 20 / 40 / 60 ms blocks, a ring of `frame_ms..=5000` ms.
- `read_f32_into` / `read_i16_into(buf, timeout_ms = 0)` read the oldest complete block into a
  reused buffer and return its sample frames per channel: `timeout_ms` 0 never waits
  (`WouldBlock`), a positive value waits up to that long, `-1` waits until a block arrives or the
  stream closes. `read_f32` / `read_i16` allocate a new buffer; `read_*_status` return raw
  status codes.
- i16 samples are `round_half_even(x * 32768)` saturated to `[-32768, 32767]` (NaN → 0).
- `stats()`: `frames_captured`, `frames_read`, `frames_dropped`, `sample_rate`, `channels`,
  `frame_samples`, `excludes_self`, `source_rate` (the rate the OS delivers before resampling).
- `close()` is idempotent. A read racing it returns `Closed`; every later use `BadHandle`.
- `capabilities()`: `backend`, `available` / `unavailable_reason` (found without opening a device
  or prompting), `process_tap`, `can_exclude_self`.

### Permissions

- **macOS**: a process tap needs the *System Audio Recording* permission. An app bundle must
  carry `NSAudioCaptureUsageDescription`; the first `open` shows the system prompt (command-line
  tools are attributed to their terminal). Without the permission (or while its prompt is still
  pending) the system accepts the tap but never runs it: `open` waits up to 1 s for the device
  to start, then tears everything down and returns `PermissionDenied`, so retry after the user
  grants it.
- **Windows / Linux**: no prompt. Linux sandboxes (Flatpak) need access to the Pulse socket.

### Synthetic source

`LoopbackStream::open_synthetic(config, SyntheticSource::new(source_rate~, source_channels~,
tone_hz~, speed_pct~))` runs the same pipeline from a deterministic triangle wave (amplitude 0.5,
channel `c` a quarter period behind `c - 1`) on every platform. `speed_pct` paces a producer
thread (100 = real time); 0 starts none and the caller produces with `synthetic_feed(frames)` or
`inject_f32(data, frames)`. Tests, CI and the benchmark use it: they never open a device.

## Pipeline and safety

The producer (IOProc / capture thread / synthetic thread) mixes channels (mono output averages
the inputs, stereo output duplicates mono or keeps the first two), resamples linearly when the OS
rate differs (integer phase, no anti-alias filter: Pulse resamples server-side, and taps and
WASAPI usually deliver 48 kHz already), and writes whole blocks into a bounded ring. It allocates
nothing, takes no lock and never calls into Pion: blocks are sequence-locked (`2n + 1` while
written, `2n + 2` when complete), `head` is published atomically and a waiting reader is woken
with one semaphore post. When readers fall behind, the oldest block is overwritten; a reader
validates the block's sequence before and after copying, so an overwritten block is counted in
`frames_dropped`, never returned torn.

`LoopbackStream` is a `Send` value whose handle is `priv` and generation-checked. Reads of one
stream serialize natively (single consumer); `close` stops the OS callback (and waits until no
invocation runs), joins capture threads, wakes blocked readers and drains every call in flight
before the ring and the OS objects are freed. See `AGENTS.md` for the full model.

## Verification

```sh
sh scripts/c-suite.sh audio_loopback           # C11 test: -O2 -Werror, ASan+UBSan, TSan
pionc test --json packages/audio_loopback
pionc run packages/audio_loopback/e2e/threads   # 8-thread races, producer/consumer, loopback -> Opus
PION_AUDIO_LOOPBACK_SYSTEM_PROBE=1 ./c_test     # opt-in: opens the real backend
PIONC=/path/to/pionc sh packages/audio_loopback/bench/run_bench.sh
```

The C test exercises argument and handle validation, exact passthrough, quantization, mixing,
resampling, drop-oldest accounting, wake-ups, a reader blocked forever released by `close`, a
producer lapping a slow reader on a 2-block ring (no torn or replayed block), and 8-thread read /
stats / feed / close races — on synthetic streams only, so headless CI needs no audio hardware.

## Benchmark

`bench/` measures the capture pipeline — produce 20 ms of source audio, then read the block back
— against a safe-Rust twin of the same algorithm (`AtomicU32` sequence-locked ring with release
stores / acquire loads, `Mutex` reader, fat LTO). Both must print identical stdout and write
byte-identical PCM (SHA-256 of the first 250 blocks). macOS ARM64 (Apple M-series, shared host),
11 alternating rounds × 20,000 blocks:

| Workload | Pion / block | Rust / block | Pion speed vs Rust |
| --- | ---: | ---: | ---: |
| 44.1 kHz stereo → 48 kHz mono i16 | 2.65 µs | 3.61 µs | 1.36x |
| 48 kHz stereo → 48 kHz stereo f32 | 2.16 µs | 2.78 µs | 1.29x |
| 48 kHz stereo → 16 kHz mono i16 | 1.91 µs | 2.69 µs | 1.40x |

Linux x86-64 (shared cloud VM, GCC 13 for the C bridge), same rounds: 1.17x (`mono16`, 15.35 vs
17.98 µs), 1.21x (`stereo32`, 9.61 vs 11.67 µs), 1.25x (`speech16`, 9.85 vs 12.35 µs), same PCM
SHA-256 values as on macOS.

A 20 ms block costs about 2–3 µs on Apple silicon (10–15 µs on that VM), i.e. the pipeline runs
1,300–10,000× faster than real time.
