#!/bin/sh
# Head-to-head benchmark: Pion `packages/sqlite` (pionc --release) vs Rust `rusqlite`
# (cargo --release, no `bundled`: both link the same system libsqlite3), alternating rounds with
# byte-identical stdout (SHA-256 of every row frame) enforced by bench_compare.py.
#
#   PIONC=/path/to/pionc sh packages/sqlite/bench/run_bench.sh [rounds]
#
# On macOS the Rust build links the SDK's libsqlite3 (the library `-lsqlite3` resolves to for the
# Pion build too); set SQLITE3_LIB_DIR to override. Build outputs, the Cargo target dir and
# reports live under $OUT_DIR (default: a fresh mktemp dir) so the worktree stays clean.
set -eu

BENCH_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROUNDS=${1:-9}
PIONC=${PIONC:-pionc}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/pion-sqlite-bench.XXXXXX")}
mkdir -p "$OUT_DIR/bin"

echo "==> Building Pion benchmark (--release)"
"$PIONC" build --release -o "$OUT_DIR/bin/sqlite_bench_pion" "$BENCH_DIR/pion"

echo "==> Building Rust rusqlite benchmark (--release, system libsqlite3)"
if [ -z "${SQLITE3_LIB_DIR:-}" ] && [ "$(uname -s)" = Darwin ]; then
  SQLITE3_LIB_DIR="$(xcrun --show-sdk-path)/usr/lib"
fi
if [ -n "${SQLITE3_LIB_DIR:-}" ]; then
  export SQLITE3_LIB_DIR
fi
export LIBSQLITE3_SYS_USE_PKG_CONFIG=${LIBSQLITE3_SYS_USE_PKG_CONFIG:-0}
rm -rf "$OUT_DIR/rust-src"
cp -R "$BENCH_DIR/rust" "$OUT_DIR/rust-src"
CARGO_TARGET_DIR="$OUT_DIR/rust-target" cargo build --release --locked \
  --manifest-path "$OUT_DIR/rust-src/Cargo.toml"
cp "$OUT_DIR/rust-target/release/sqlite_bench_rust" "$OUT_DIR/bin/sqlite_bench_rust"

echo "==> Host"
uname -a
"$PIONC" --version
rustc --version 2>/dev/null || true
if [ "$(uname -s)" = Darwin ]; then
  otool -L "$OUT_DIR/bin/sqlite_bench_pion" "$OUT_DIR/bin/sqlite_bench_rust" | grep -i sqlite
else
  ldd "$OUT_DIR/bin/sqlite_bench_pion" "$OUT_DIR/bin/sqlite_bench_rust" | grep -i sqlite
fi

echo "==> Running $ROUNDS alternating rounds"
python3 "$BENCH_DIR/bench_compare.py" \
  --pion "$OUT_DIR/bin/sqlite_bench_pion" \
  --rust "$OUT_DIR/bin/sqlite_bench_rust" \
  --rounds "$ROUNDS" \
  --md-out "$OUT_DIR/sqlite_bench.md" --json-out "$OUT_DIR/sqlite_bench.json"
echo "==> Reports: $OUT_DIR/sqlite_bench.md $OUT_DIR/sqlite_bench.json"
