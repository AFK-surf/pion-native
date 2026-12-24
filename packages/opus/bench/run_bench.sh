#!/bin/sh
# Head-to-head benchmark: Pion `packages/opus` (pionc --release, built-in libopus) vs the pure-Rust
# `opus-rs 0.1.42` (cargo --release, fat LTO) decoding the same corpus of real 48 kHz stereo
# 20 ms Opus packets, alternating rounds, identical stdout, stable PCM checksums and a PCM
# agreement floor (SNR >= 84 dB) enforced by bench_compare.py.
#
#   PIONC=/path/to/pionc sh packages/opus/bench/run_bench.sh [rounds] [packets]
#
# Build outputs, the Cargo target dir and reports live under $OUT_DIR (default: a fresh mktemp
# dir) so the worktree stays clean.
set -eu

BENCH_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROUNDS=${1:-11}
PACKETS=${2:-10000}
PIONC=${PIONC:-pionc}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/pion-opus-bench.XXXXXX")}
mkdir -p "$OUT_DIR/bin"

echo "==> Building Pion benchmark (--release)"
"$PIONC" build --release -o "$OUT_DIR/bin/opus_bench" "$BENCH_DIR/pion"

echo "==> Building Rust opus-rs benchmark (--release, fat LTO)"
rm -rf "$OUT_DIR/rust-src"
cp -R "$BENCH_DIR/rust" "$OUT_DIR/rust-src"
CARGO_TARGET_DIR="$OUT_DIR/rust-target" cargo build --release --locked \
  --manifest-path "$OUT_DIR/rust-src/Cargo.toml"
cp "$OUT_DIR/rust-target/release/opus_bench_rust" "$OUT_DIR/bin/opus_bench_rust"

echo "==> Host"
uname -a
"$PIONC" --version
rustc --version 2>/dev/null || true

echo "==> Running $ROUNDS alternating rounds x $PACKETS packets"
python3 "$BENCH_DIR/bench_compare.py" \
  --pion "$OUT_DIR/bin/opus_bench" \
  --rust "$OUT_DIR/bin/opus_bench_rust" \
  --rounds "$ROUNDS" --packets "$PACKETS" \
  --md-out "$OUT_DIR/opus_bench.md" --json-out "$OUT_DIR/opus_bench.json"
echo "==> Reports: $OUT_DIR/opus_bench.md $OUT_DIR/opus_bench.json"
