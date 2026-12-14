#!/bin/sh
# Head-to-head benchmark: Pion `packages/netwatch` (pionc --release) vs Rust `netwatch`
# (cargo --release), alternating rounds with byte-identical stdout (interface / address counts,
# default route and the SHA-256 of a canonical state dump) enforced by bench_compare.py.
#
#   PIONC=/path/to/pionc sh packages/netwatch/bench/run_bench.sh [rounds]
#
# Build outputs, Cargo target dir and reports live under $OUT_DIR (default: a fresh mktemp dir)
# so the worktree stays clean.
set -eu

BENCH_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROUNDS=${1:-5}
PIONC=${PIONC:-pionc}
CARGO=${CARGO:-cargo}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/pion-netwatch-bench.XXXXXX")}
mkdir -p "$OUT_DIR/bin"

echo "==> Building Pion benchmark (--release)"
"$PIONC" build --release -o "$OUT_DIR/bin/netwatch_bench_pion" "$BENCH_DIR/pion"

echo "==> Building Rust netwatch benchmark (--release)"
rm -rf "$OUT_DIR/rust-src"
cp -R "$BENCH_DIR/rust" "$OUT_DIR/rust-src"
CARGO_TARGET_DIR=${CARGO_TARGET_DIR:-$OUT_DIR/rust-target} "$CARGO" build --release --locked \
  --manifest-path "$OUT_DIR/rust-src/Cargo.toml"
cp "${CARGO_TARGET_DIR:-$OUT_DIR/rust-target}/release/netwatch_bench_rust" "$OUT_DIR/bin/netwatch_bench_rust"

echo "==> Host"
uname -a
"$PIONC" --version
rustc --version 2>/dev/null || true

echo "==> Running $ROUNDS alternating rounds"
python3 "$BENCH_DIR/bench_compare.py" \
  --impl "pion=$OUT_DIR/bin/netwatch_bench_pion" \
  --impl "rust=$OUT_DIR/bin/netwatch_bench_rust" \
  --extra "pion NetMonitor only=$OUT_DIR/bin/netwatch_bench_pion:monitor_raw:500" \
  --rounds "$ROUNDS" \
  --md-out "$OUT_DIR/netwatch_bench.md" --json-out "$OUT_DIR/netwatch_bench.json"
echo "==> Reports: $OUT_DIR/netwatch_bench.md $OUT_DIR/netwatch_bench.json"
