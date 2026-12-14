#!/bin/sh
# Head-to-head benchmark: the Pion `packages/audio_loopback` capture pipeline (pionc --release,
# the C bridge's mix / resample / sequence-locked ring / f32 and i16 reads driven from Pion)
# vs a safe-Rust twin of the same pipeline (cargo --release, fat LTO), alternating rounds.
# bench_compare.py requires identical stdout and byte-identical PCM (SHA-256) from both.
#
#   PIONC=/path/to/pionc sh packages/audio_loopback/bench/run_bench.sh [rounds] [blocks]
#
# Build outputs, the Cargo target dir and reports live under $OUT_DIR (default: a fresh mktemp
# dir) so the worktree stays clean.
set -eu

BENCH_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROUNDS=${1:-11}
BLOCKS=${2:-20000}
PIONC=${PIONC:-pionc}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/pion-audio-loopback-bench.XXXXXX")}
mkdir -p "$OUT_DIR/bin"

echo "==> Building Pion benchmark (--release)"
"$PIONC" build --release -o "$OUT_DIR/bin/audio_loopback_bench" "$BENCH_DIR/pion"

echo "==> Building Rust twin (--release, fat LTO)"
rm -rf "$OUT_DIR/rust-src"
cp -R "$BENCH_DIR/rust" "$OUT_DIR/rust-src"
CARGO_TARGET_DIR="$OUT_DIR/rust-target" cargo build --release --locked \
  --manifest-path "$OUT_DIR/rust-src/Cargo.toml"
cp "$OUT_DIR/rust-target/release/audio_loopback_bench_rust" "$OUT_DIR/bin/audio_loopback_bench_rust"

echo "==> Host"
uname -a
"$PIONC" --version
rustc --version 2>/dev/null || true

echo "==> Running $ROUNDS alternating rounds x $BLOCKS blocks"
python3 "$BENCH_DIR/bench_compare.py" \
  --pion "$OUT_DIR/bin/audio_loopback_bench" \
  --rust "$OUT_DIR/bin/audio_loopback_bench_rust" \
  --rounds "$ROUNDS" --blocks "$BLOCKS" \
  --md-out "$OUT_DIR/audio_loopback_bench.md" --json-out "$OUT_DIR/audio_loopback_bench.json"
echo "==> Reports: $OUT_DIR/audio_loopback_bench.md $OUT_DIR/audio_loopback_bench.json"
