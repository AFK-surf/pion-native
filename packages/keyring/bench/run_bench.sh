#!/bin/sh
# Head-to-head benchmark: Pion `packages/keyring` (pionc --release) vs a Rust twin (cargo
# --release, fat LTO): the file backend re-implemented with `libc` + `sha2` issuing the same system
# calls, and (macOS, BENCH_KEYCHAIN=1) the login keychain through `security-framework`.
# Alternating rounds with byte-identical stdout (counts and SHA-256 digests) enforced by
# bench_compare.py.
#
#   PIONC=/path/to/pionc sh packages/keyring/bench/run_bench.sh [rounds] [workdir]
#
# BENCH_ONLY=get,exists limits the run to those workload modes. Build outputs, the Cargo target
# dir and reports live under $OUT_DIR (default: a fresh mktemp dir) so the worktree stays clean.
set -eu

BENCH_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROUNDS=${1:-11}
WORKDIR=${2:-${TMPDIR:-/tmp}}
PIONC=${PIONC:-pionc}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/pion-keyring-bench.XXXXXX")}
mkdir -p "$OUT_DIR/bin"

echo "==> Building Pion benchmark (--release)"
"$PIONC" build --release -o "$OUT_DIR/bin/keyring_bench_pion" "$BENCH_DIR/pion"

echo "==> Building Rust libc + sha2 (+ security-framework) benchmark (--release, fat LTO)"
rm -rf "$OUT_DIR/rust-src"
cp -R "$BENCH_DIR/rust" "$OUT_DIR/rust-src"
CARGO_TARGET_DIR="$OUT_DIR/rust-target" cargo build --release --locked \
  --manifest-path "$OUT_DIR/rust-src/Cargo.toml"
cp "$OUT_DIR/rust-target/release/keyring_bench_rust" "$OUT_DIR/bin/keyring_bench_rust"

echo "==> Host"
uname -a
"$PIONC" --version
rustc --version 2>/dev/null || true
df -T "$WORKDIR" 2>/dev/null || df "$WORKDIR"

echo "==> Running $ROUNDS alternating rounds"
python3 "$BENCH_DIR/bench_compare.py" \
  --pion "$OUT_DIR/bin/keyring_bench_pion" \
  --rust "$OUT_DIR/bin/keyring_bench_rust" \
  --rounds "$ROUNDS" --workdir "$WORKDIR" ${BENCH_ONLY:+--only "$BENCH_ONLY"} \
  ${BENCH_KEYCHAIN:+--keychain} \
  --md-out "$OUT_DIR/keyring_bench.md" --json-out "$OUT_DIR/keyring_bench.json"
echo "==> Reports: $OUT_DIR/keyring_bench.md $OUT_DIR/keyring_bench.json"
