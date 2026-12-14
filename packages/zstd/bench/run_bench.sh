#!/bin/sh
# Head-to-head benchmark: Pion `packages/zstd` (pionc --release) vs the Rust `zstd` crate 0.13.3
# (cargo --release, fat LTO), both over the same system libzstd: L1 / L3 one-shot compression,
# L3 window_log=21 streaming compression, one-shot decompression and streaming decompression (a
# new buffer per step, or straight into the caller's buffer) of a 1 MiB mixed corpus. 1 warmup +
# alternating rounds, identical stdout, identical output SHA-256 and a speed floor (>= 0.95x
# Rust) enforced by bench_compare.py.
#
#   PIONC=/path/to/pionc sh packages/zstd/bench/run_bench.sh [rounds] [iters]
#
# Build outputs, the Cargo target dir and reports live under $OUT_DIR (default: a fresh mktemp
# dir) so the worktree stays clean.
set -eu

BENCH_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROUNDS=${1:-9}
ITERS=${2:-40}
PIONC=${PIONC:-pionc}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/pion-zstd-bench.XXXXXX")}
mkdir -p "$OUT_DIR/bin"

echo "==> Building Pion benchmark (--release)"
"$PIONC" build --release -o "$OUT_DIR/bin/zstd_bench" "$BENCH_DIR/pion"

echo "==> Building Rust zstd benchmark (--release, fat LTO, system libzstd)"
rm -rf "$OUT_DIR/rust-src"
cp -R "$BENCH_DIR/rust" "$OUT_DIR/rust-src"
CARGO_TARGET_DIR="$OUT_DIR/rust-target" cargo build --release --locked \
  --manifest-path "$OUT_DIR/rust-src/Cargo.toml"
cp "$OUT_DIR/rust-target/release/zstd_bench_rust" "$OUT_DIR/bin/zstd_bench_rust"

echo "==> Host"
uname -a
"$PIONC" --version
rustc --version 2>/dev/null || true

echo "==> Running 1 warmup + $ROUNDS alternating rounds x $ITERS operations"
python3 "$BENCH_DIR/bench_compare.py" \
  --pion "$OUT_DIR/bin/zstd_bench" \
  --rust "$OUT_DIR/bin/zstd_bench_rust" \
  --rounds "$ROUNDS" --iters "$ITERS" \
  --md-out "$OUT_DIR/zstd_bench.md" --json-out "$OUT_DIR/zstd_bench.json"
echo "==> Reports: $OUT_DIR/zstd_bench.md $OUT_DIR/zstd_bench.json"
