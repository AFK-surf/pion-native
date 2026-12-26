# `zstd` — Zstandard (RFC 8878) for Pion over the system `libzstd`

One-shot and streaming Zstandard compression behind a safe Pion API. The native layer
(`native/pion_zstd.{h,c}`, C11) links the system `libzstd` (`-lzstd`, 1.4.0 or later, stable API
only):

| Target | Link | Install |
| --- | --- | --- |
| Linux | `zstd`, `pthread` | `apt install libzstd-dev` / `dnf install libzstd-devel` / `apk add zstd-dev` |
| macOS | `zstd`, Homebrew `/opt/homebrew` and `/usr/local` include / library paths, searched after the program's own | `brew install zstd` |
| iOS | `zstd` | a `libzstd` built for the SDK on the library path |
| Windows | `zstd` | `vcpkg install zstd` (or any `zstd.lib` on the include / library paths) |

It is the native twin of the pure-Pion `zstd` package of `pion-packages` (which stays the choice
for Wasm32 and zero-C builds): same format, libzstd's speed.

## API

```pion
import "zstd"

// One-shot, bounded: never more than 64 MiB out, whatever the frame claims.
fn round_trip(data : Bytes) -> Result[Bytes, zstd::ZstdError] {
  let frame = match zstd::compress(data, 3) {
    Ok(f) => f
    Err(e) => return Err(e)
  }
  zstd::decompress(frame, 67108864)
}

// Streaming: input cut anywhere, several frames, at most 64 KiB per step.
fn drain(dec : zstd::Decoder, chunk : Bytes, out : Array[Bytes]) -> Result[Unit, zstd::ZstdError] {
  let mut at = 0
  let mut more = true
  while at < chunk.length() || more {
    let step = match dec.decompress_range(chunk, at, chunk.length() - at, 65536) {
      Ok(s) => s
      Err(e) => return Err(e)
    }
    out.push(step.output)
    at = at + step.consumed
    more = step.has_more
    if step.consumed == 0 && !step.has_more {
      break // needs the next chunk
    }
  }
  Ok(())
}
```

| | |
| --- | --- |
| `compress(src, level)` | one frame recording its size; `level` `min_level()..=max_level()` (0 = 3); byte-identical to libzstd's `ZSTD_compress2` |
| `compress_with_window(src, level, window_log)` | the same with `ZSTD_c_windowLog` (10..=31; 0 = the level's) |
| `decompress(src, max_output)` | every frame (skippable ones skipped); `OutputLimit` past `max_output`, `Corrupt` / `Truncated` for bad input |
| `decompressed_size(src, max_output)` | the size the frames record (`None` if one does not), checked like `decompress` |
| `Decoder::open(max_window_log)` | streaming decoder refusing windows over `1 << max_window_log` (`WindowTooLarge`) |
| `decompress_chunk(input, max_output)` / `decompress_range(input, offset, len, max_output)` | one step: `DecodeStep { output, consumed, frame_finished, has_more }`; stops at every frame end; at most `min(max_output, 8 MiB)` out |
| `decompress_into(input, offset, len, out, out_offset)` | the same step straight into `out[out_offset..]`: `DecodeInfo { produced, consumed, frame_finished, has_more }`, no allocation, no copy |
| `Encoder::open(level, window_log)` | streaming encoder (frames without a recorded size) |
| `compress_chunk(input)` / `compress_range(input, offset, len)` / `flush()` / `finish()` | ready bytes; `flush` ends the block, `finish` the frame (the next input starts a new one) |
| `reset()` / `close()` | drop a partial frame keeping the handle / free after draining calls in flight |
| `version()`, `min_level()`, `max_level()`, `min_window_log()`, `max_window_log()`, `compress_bound(len)` | library facts |

Errors are `ZstdError`: `BadArg`, `NoMemory`, `OutputLimit`, `Corrupt`, `Truncated`,
`WindowTooLarge`, `InternalError`, `BadHandle` (closed or foreign handle), `TableFull`.

## Safety model

- One-shot calls are stateless and thread-safe: each borrows a `ZSTD_CCtx` (with its output
  buffer) or `ZSTD_DCtx` from a pool of 8 per kind and gives it back, reset, before returning.
- `Decoder` / `Encoder` are `priv handle : Int64` values into one table of 16-bit slot + 47-bit
  generation handles; each slot packs `generation << 17 | closing << 16 | inflight` into one
  atomic word (one CAS pins a handle) and records its kind, so an encoder handle never reaches a
  decoder call. Slots retire instead of wrapping. Every libzstd call on one context runs under
  the slot's `conn_lock`, never held while taking the table lock. `close` marks the handle
  closing, waits until calls in flight drain, then frees the context; every later call on any
  copy is `BadHandle`.
- Decompression bombs: no allocation is sized from a header claim. The recorded total is
  checked against `max_output` and against the most the input can decode to (one 128 KiB RLE
  block per 4 input bytes) before anything is allocated; frames without a recorded size decode
  either straight into a buffer capped at the limit (when their window is not below it: no
  window buffer at all) or through a streaming context into a buffer growing up to the limit.
  Streaming decoders cap each step's output and refuse windows over `max_window_log`.
- `NULL` data with a length, negative lengths and limits, levels and window logs out of range
  are refused before libzstd sees them; allocation failure is `NoMemory`, nothing aborts; every
  `Bytes` passed by pointer stays alive across the call; buffers libzstd fills are handed over
  and released with `pion_zstd_free`.

## Verification

```sh
pionc test --json packages/zstd           # Pion suite
sh scripts/c-suite.sh zstd                # C suite: -O2 -Werror, ASan+UBSan, TSan
pionc run packages/zstd/e2e/threads       # one-shot from 8 threads, shared decoder vs close, churn
```

The C suite checks every compressed frame byte for byte against libzstd's own `ZSTD_compress2`
(levels -5 to 22, window logs 10 to 24) and every streamed frame against a direct libzstd stream
fed the same 1 / 7 / 4096 / 65536-byte pieces; decodes them in the same pieces with 1-byte to
1 MiB output steps (exactly two frame ends for two frames); concatenated, skippable and
size-less frames; the limit at exactly the size and one byte under it for both kinds of frame;
a 16 MiB zero bomb (a few KiB compressed) refused one-shot and drained by a streaming decoder in
bounded steps; headers claiming 2^40, 2^30 and a false 1,000 bytes; every truncation of the
last 63 bytes; flipped bytes all over a frame (one-shot and streamed in 7-byte pieces); forged,
stale, wrong-kind and double-closed handles; a full table (4,096); and 8 threads racing one-shot
calls, a shared decoder against `close`, and open / close churn. The Pion suite repeats the
contract through the safe API.

## Benchmark

`bench/run_bench.sh` measures five operations (six rows: streaming decompression two ways) with this
package (`pionc build --release`) and with the Rust `zstd` crate 0.13.3 (`cargo --release`, fat LTO,
`pkg-config` feature: the same system libzstd): L1 and L3 one-shot compression, L3 `window_log = 21`
streaming compression in 64 KiB pieces, one-shot decompression, and streaming decompression in 64
KiB input pieces two ways: `decompress_range` (a new `Bytes` per 128 KiB step, copied into the
result; Rust: a reused 128 KiB buffer appended to a `Vec`) and `decompress_into` straight into the
result (Rust: the same `Decoder` writing into the result `Vec`), of a 1 MiB mixed log / JSON / text
corpus. One warmup and 9 alternating rounds; both sides must print the same sizes and write outputs
with the same SHA-256 (compressed frames byte for byte, decompressed data equal to the corpus), and
the runner fails below 0.95x Rust.

### Linux x86_64 (dedicated 2-vCPU Xeon @ 2.00 GHz VM, load < 1.1), libzstd 1.5.7

Both binaries load the same `libzstd.so.1` (1.5.7). Run 1:

| Workload | Output | Pion median / op | Pion min | Rust `zstd` median / op | Rust min | Pion speed vs Rust | CPU-time speed | Output SHA-256 (both) |
|---|---|---:|---:|---:|---:|---:|---:|---|
| L1 one-shot compress | `c1 in=1048576 out=216197 iters=150` | 3.764 ms | 3.663 ms | 3.743 ms | 3.640 ms | 0.994x | 0.982x | `ed79338717c195ed…` |
| L3 one-shot compress | `c3 in=1048576 out=206844 iters=150` | 4.738 ms | 4.667 ms | 4.796 ms | 4.660 ms | 1.012x | 1.028x | `e0288415f33d4839…` |
| L3 window_log=21 streaming compress (64 KiB pieces) | `s3w21 in=1048576 out=206844 iters=150` | 4.998 ms | 4.927 ms | 4.905 ms | 4.793 ms | 0.981x | 0.987x | `4761dd71697adfea…` |
| one-shot decompress (L3 frame) | `d in=206844 out=1048576 iters=150` | 1.281 ms | 1.264 ms | 1.690 ms | 1.644 ms | 1.320x | 1.300x | `537c49a3432aed7e…` |
| streaming decompress, a new buffer per 128 KiB step (64 KiB in, w21 frame) | `sd in=206844 out=1048576 iters=150` | 1.540 ms | 1.455 ms | 1.499 ms | 1.372 ms | 0.973x | 0.958x | `537c49a3432aed7e…` |
| streaming decompress into the caller's buffer (64 KiB in, w21 frame) | `sdi in=206844 out=1048576 iters=150` | 1.379 ms | 1.351 ms | 1.376 ms | 1.336 ms | 0.998x | 1.000x | `537c49a3432aed7e…` |

Run 2 (same binaries, back to back):

| Workload | Output | Pion median / op | Pion min | Rust `zstd` median / op | Rust min | Pion speed vs Rust | CPU-time speed | Output SHA-256 (both) |
|---|---|---:|---:|---:|---:|---:|---:|---|
| L1 one-shot compress | `c1 in=1048576 out=216197 iters=150` | 3.724 ms | 3.584 ms | 3.680 ms | 3.620 ms | 0.988x | 0.982x | `ed79338717c195ed…` |
| L3 one-shot compress | `c3 in=1048576 out=206844 iters=150` | 4.694 ms | 4.588 ms | 4.644 ms | 4.561 ms | 0.989x | 0.986x | `e0288415f33d4839…` |
| L3 window_log=21 streaming compress (64 KiB pieces) | `s3w21 in=1048576 out=206844 iters=150` | 5.311 ms | 4.809 ms | 5.207 ms | 4.659 ms | 0.981x | 1.000x | `4761dd71697adfea…` |
| one-shot decompress (L3 frame) | `d in=206844 out=1048576 iters=150` | 1.358 ms | 1.329 ms | 1.911 ms | 1.844 ms | 1.407x | 1.429x | `537c49a3432aed7e…` |
| streaming decompress, a new buffer per 128 KiB step (64 KiB in, w21 frame) | `sd in=206844 out=1048576 iters=150` | 1.585 ms | 1.535 ms | 1.561 ms | 1.479 ms | 0.985x | 1.000x | `537c49a3432aed7e…` |
| streaming decompress into the caller's buffer (64 KiB in, w21 frame) | `sdi in=206844 out=1048576 iters=150` | 1.631 ms | 1.483 ms | 2.132 ms | 1.470 ms | 1.307x | 1.280x | `537c49a3432aed7e…` |

Every row is at or above 0.95x in both runs (lowest median 0.973x). The one-shot paths reuse
pooled contexts and buffers where `zstd::bulk` creates a context per call, which is where the
decompression lead comes from; compression is libzstd-bound on both sides (equal instruction
counts under callgrind). A `decompress_range` step returns a new `Bytes` that the caller copies
into its result, one copy more than the Rust loop's single `extend_from_slice` (Pion `Bytes`
cannot adopt C memory); `decompress_into` removes both copies.
