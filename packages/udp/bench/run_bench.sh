#!/bin/sh
# Head-to-head loopback benchmark: Pion `packages/udp` (pionc --release) vs Rust `noq-udp`
# (cargo --release), alternating rounds with byte-identical stdout (SHA-256 of every received
# payload byte) enforced by bench_compare.py.
#
#   PIONC=/path/to/pionc sh packages/udp/bench/run_bench.sh [rounds]
#
# Build outputs, Cargo target dir and reports live under $OUT_DIR (default: a fresh mktemp dir)
# so the worktree stays clean.
set -eu

BENCH_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROUNDS=${1:-9}
PIONC=${PIONC:-pionc}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/pion-udp-bench.XXXXXX")}
mkdir -p "$OUT_DIR/bin"

echo "==> Building Pion benchmark (--release)"
"$PIONC" build --release -o "$OUT_DIR/bin/udp_bench_pion" "$BENCH_DIR/pion"

echo "==> Building Rust noq-udp benchmark (--release)"
rm -rf "$OUT_DIR/rust-src"
cp -R "$BENCH_DIR/rust" "$OUT_DIR/rust-src"
CARGO_TARGET_DIR="$OUT_DIR/rust-target" cargo build --release --locked \
  --manifest-path "$OUT_DIR/rust-src/Cargo.toml"
cp "$OUT_DIR/rust-target/release/udp_bench_rust" "$OUT_DIR/bin/udp_bench_rust"

echo "==> Host"
uname -a
"$PIONC" --version
rustc --version 2>/dev/null || true

echo "==> Running $ROUNDS alternating rounds"
python3 "$BENCH_DIR/bench_compare.py" \
  --impl "pion=$OUT_DIR/bin/udp_bench_pion" \
  --impl "rust=$OUT_DIR/bin/udp_bench_rust" \
  --extra "pion=$OUT_DIR/bin/udp_bench_pion:batch" \
  --rounds "$ROUNDS" \
  --md-out "$OUT_DIR/udp_bench.md" --json-out "$OUT_DIR/udp_bench.json"
echo "==> Reports: $OUT_DIR/udp_bench.md $OUT_DIR/udp_bench.json"
