# `opus` — Opus (RFC 6716) audio for Pion, libopus built in

Stateful Opus decoders and encoders behind a safe Pion API. The native layer
(`native/pion_opus.{h,c}`, C11) sits on libopus 1.6.1, whose unmodified sources
(`native/vendor/`) are compiled into the package on every target. There is nothing to install and
no libopus to link or ship:

| Target | Libraries linked |
| --- | --- |
| Linux | `m`, `pthread` |
| Android | `m` |
| macOS, iOS, Windows | none |

`native/pion_opus_{celt,silk,opus}.c` are the three translation units of libopus, one per layer,
and `native/pion_opus_config.h` is their build configuration: the floating-point RFC 6716 codec
in portable C, without libopus's neural network extras (DRED, OSCE, deep PLC: neither code nor
weights are vendored) and without its SIMD files. Scratch memory is on the calling thread's
stack, so separate handles run in parallel.

### A host that links its own libopus

Two copies of libopus in one link are a duplicate-symbol error. `-DPION_OPUS_EXTERNAL` leaves the
built-in one out (the three units then define no symbol) and the process provides `opus_*`; the
consumer's `pion.toml` selects it and names the library:

```toml
[link.dep.opus]
cc_flags = ["-DPION_OPUS_EXTERNAL"]

[link]
libs = ["opus"]
```

`scripts/c-suite.sh opus` checks the built-in and external modes and that two copies fail to link.

## API

```pion
import "opus"

// Decode a 48 kHz stereo stream into one reused 20 ms buffer, concealing lost packets.
fn play(packets : Array[Option[Bytes]]) -> Result[Int, opus::OpusError] {
  let dec = match opus::OpusDecoder::new(48000, 2) {
    Ok(d) => d
    Err(e) => return Err(e)
  }
  let pcm = Bytes::new(960 * 2 * 2) // 20 ms of interleaved little-endian i16
  let mut frames = 0
  for i in 0..<packets.length() {
    let n = match packets[i] {
      Some(p) => dec.decode_pcm16_status(p, 0, p.length(), pcm, false)
      None => dec.decode_plc_pcm16_status(pcm, 960)
    }
    if n < 0 {
      // A broken packet: start the stream over without a new decoder.
      let _ = dec.reset()
    } else {
      frames = frames + n
    }
  }
  let _ = dec.close()
  Ok(frames)
}
```

| | |
| --- | --- |
| `OpusDecoder::new(sample_rate, channels)` | 8000 / 12000 / 16000 / 24000 / 48000 Hz, 1 or 2 channels (anything else `BadArg`) |
| `decode_pcm16(packet, fec=false)` / `decode_float(...)` | new interleaved little-endian `i16` / `f32` bytes, exactly the packet's duration |
| `decode_pcm16_into(packet, out, fec=false)` / `decode_float_into` | into a reused buffer; returns samples per channel |
| `decode_pcm16_status(packet, offset, len, out, fec)` / `decode_float_status` | allocation-free, raw status; `packet[offset, offset + len)` |
| `decode_plc_pcm16(frame_size)` / `decode_plc_float` / `*_status(out, frame_size)` | loss concealment, a multiple of 2.5 ms |
| `fec=true` | recovers the previous (lost) frame from the packet's in-band FEC data, as long as the packet |
| `reset()` / `close()` | `OPUS_RESET_STATE` keeping the handle / destroy after draining calls in flight |
| `final_range()` / `last_packet_duration()` | range coder state (equal to the encoder's for an intact packet) / last duration |
| `packet_get_bandwidth` / `_nb_channels` / `_nb_frames` / `_nb_samples(packet, rate)` | stateless TOC inspection |
| `OpusEncoder::new(rate, channels, Application::{Voip, Audio, RestrictedLowdelay})` | encoder |
| `encode_pcm16(pcm, frame_size)` / `encode_pcm16_status(pcm, offset, frame_size, out)` | 2.5 / 5 / 10 / 20 / 40 / 60 / 80 / 100 / 120 ms frames |
| `set_bitrate` / `set_complexity` / `set_bandwidth` / `set_max_bandwidth` / `set_inband_fec` / `set_packet_loss_perc` / `set_signal` / `set_vbr` / `set_dtx`, `bitrate` / `lookahead` / `final_range`, `reset` / `close` | encoder controls |

Errors are `OpusError`: libopus's own (`BadArg`, `BufferTooSmall`, `InternalError`,
`InvalidPacket`, `Unimplemented`, `InvalidState`, `NoMemory`) and the bridge's (`BadHandle` for a
closed handle, `TableFull`, `EmptyPacket` for a zero-length packet given to a decode: concealment
is always the explicit `decode_plc_*`). `OpusError::from_status` decodes a `*_status` result.

## Safety model

- Decoders and encoders are `priv handle : Int64` values into one table of 16-bit slot + 47-bit
  generation handles; each slot packs `generation << 17 | closing << 16 | inflight` into one
  atomic word (one CAS pins a handle) and records its kind, so an encoder handle never reaches a
  decoder call. Slots retire instead of wrapping their generation.
- Every libopus call on one object runs under that slot's `conn_lock` (libopus state objects are
  not thread-safe); `conn_lock` is never held while taking the table lock. Copies of one decoder
  can be used from many threads.
- `close` marks the handle closing, waits on the table condition variable until calls in flight
  drain, then destroys the libopus object; every later call on any copy is `BadHandle`.
- Before libopus sees anything: packet lengths `0..=61200` (48 × 1275) with no NULL data, frame
  sizes positive and at most 120 ms (encode: an RFC 6716 duration; concealment: a multiple of
  2.5 ms), output capacity and alignment, and the packet's own duration against the capacity.
  Allocation failure is `NoMemory`; nothing aborts. Every `Bytes` passed by pointer stays alive
  across the call.

## Verification

```sh
pionc test --json packages/opus           # Pion suite (below)
sh scripts/c-suite.sh opus                # C suite: -O2 -Werror, ASan+UBSan, TSan (libopus instrumented too), link modes
pionc run packages/opus/e2e/threads       # shared decoder vs concurrent close, private decoders, churn
```

Both suites carry the four AudioToolbox 48 kHz stereo 20 ms vectors of a two-tone signal: each
decodes to 960 frames (3,840 bytes of PCM16), the fourth's left / right RMS lie in
[0.19, 0.26) / [0.18, 0.25), `[0xff, 0xff, 0xff]` is `InvalidPacket` and after `reset` the decoder
decodes exactly as a fresh one, and the PCM16 output is within 84 dB SNR of the pure-Rust
`opus-rs 0.1.42` decode of the same packets (measured: 109.6 dB as i16, 138.6 dB as float).
Round trips cover CELT (2.5 to 60 ms, 8 to 48 kHz, mono and stereo, audio and restricted
low-delay) at
SNR >= 30 dB, and SILK / Hybrid (10 to 60 ms, narrowband to fullband) with the encoder's and
decoder's range coder states equal after every packet (at least 75 % of the packets in the
mode asked for: libopus versions move the encoder's own mode thresholds). SILK and Hybrid are linear-prediction
coders with noise shaping, not waveform coders: on a tone their waveform SNR stays near
15-20 dB at any bitrate (libopus 1.6.1, 20-80 kbit/s), so they are held to 10 dB plus that
bit-exact check. Also: in-band FEC recovering a lost packet closer than concealment, a 48 kHz mono
voice call losing one frame in five (C suite; the same call on 8 threads gives the output of one
alone), DTX over silence (C suite), every
truncation of every vector, pseudo-random packets, oversized / negative / NULL / empty input,
short and misaligned buffers, closed / forged / wrong-kind handles.

## Benchmark

`bench/run_bench.sh` decodes the same corpus with this package (`pionc build --release`) and
with `opus-rs 0.1.42` (`cargo --release`, fat LTO), 11 alternating rounds of 10,000 packets with
one decoder and one reused 20 ms buffer each. The corpus is real 48 kHz stereo 20 ms packets: the
four AudioToolbox vectors, then one libopus encoder's stream moving through CELT (64 and
128 kbit/s), Hybrid (32 kbit/s) and SILK (24 kbit/s), 100 packets each. Both sides must print
identical counts, each side's PCM must be byte-identical across rounds, and the two PCM outputs
must agree to >= 84 dB SNR over every packet that keeps the previous packet's mode (at a mode
switch the decoders smooth the transition differently; those packets are listed).

### macOS ARM64 (Apple M5 Pro, macOS 27.2, Homebrew libopus 1.6.1), 11 rounds

The host was shared (load average 12-18 on 15 cores), so the wall clock is pessimistic; the
cycle counts below come from `/usr/bin/time -l` and do not depend on load.

| Workload | Pion median / packet | Pion min | Pion packets/s | opus-rs median / packet | opus-rs min | opus-rs packets/s | Pion vs opus-rs (wall) | (CPU time) | PCM SNR vs opus-rs |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| decode float (f32 PCM) | 34.41 µs | 31.55 µs | 29,057 | 45.89 µs | 42.64 µs | 21,793 | 1.33x | 1.35x | 135.7 dB |
| decode pcm16 (i16 PCM) | 34.88 µs | 32.51 µs | 28,669 | 49.11 µs | 44.87 µs | 20,362 | 1.41x | 1.37x | 107.9 dB |

10,000 packets, whole process: libopus called directly from C 2.99 G instructions / 0.92 G
cycles, this package through Pion 3.04 G / 0.95 G (including 24 M instructions of process start
and corpus load), opus-rs 4.78 G / 1.26 G. Mode switches: #204 CELT->Hybrid 65.6 dB,
#304 Hybrid->SILK 19.0 dB.

### Linux x86_64 (dedicated 12-vCPU VM, Intel Xeon @ 2.20 GHz, Ubuntu 24.04 libopus 1.4), 11 rounds

| Workload | Pion median / packet | Pion min | Pion packets/s | opus-rs median / packet | opus-rs min | opus-rs packets/s | Pion vs opus-rs (wall) | (CPU time) | PCM SNR vs opus-rs |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| decode float (f32 PCM) | 60.54 µs | 60.21 µs | 16,518 | 83.03 µs | 82.43 µs | 12,044 | 1.37x | 1.35x | 136.2 dB |
| decode pcm16 (i16 PCM) | 66.45 µs | 66.35 µs | 15,048 | 92.47 µs | 92.19 µs | 10,814 | 1.39x | 1.39x | 108.0 dB |

The same corpus decoded by libopus called directly from C on that VM: 59.9 µs / packet (Pion:
60.5 µs), so the bridge (handle pin, `conn_lock`, argument checks, FFI) costs about 1 %; per
phase, libopus 1.4 takes 54-60 µs on CELT 64 kbit/s, 75 µs on CELT 128 kbit/s, 73 µs on Hybrid
and 37 µs on SILK packets. Mode switches: #204 CELT->Hybrid 136.8 dB, #304 Hybrid->SILK 18.8 dB.

Both tables were measured in v0.1.0 over the system builds of libopus. The built-in one (v0.2.0) is
portable C: against libopus 1.6.1's own default x86-64 build, which picks SSE4.1 / AVX2 code at run
time, encoding takes about 1.7 times as long (20 ms of 48 kHz mono voice: 0.42 ms instead of 0.24 ms)
and decoding 1.1 to 1.2 times (GCC 14 -O2, best of three runs on a shared 8-core host).

Per-packet decode time is libopus's own: this corpus does not reach 20 µs / packet on either
host with the system builds (the Apple estimate from cycles is about 21 µs at P-core clock).
