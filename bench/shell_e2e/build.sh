#!/bin/sh
# Builds the Pion shell stack (pionc --release), its Rust twin (cargo --release, fat LTO) and the
# shared Opus corpus into $OUT_DIR (bin/ and opus.corpus; default: a fresh mktemp dir, printed on
# the last line).
#   PIONC=/path/to/pionc OUT_DIR=/tmp/shell-e2e sh bench/shell_e2e/build.sh
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$DIR/../.." && pwd)
PIONC=${PIONC:-pionc}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/shell-e2e.XXXXXX")}
mkdir -p "$OUT_DIR/bin"
echo "==> pionc build --release (Pion shell stack)" >&2
"$PIONC" build --release -o "$OUT_DIR/bin/shell_e2e_pion" "$DIR/pion" >&2
echo "==> cargo build --release (Rust twin, opt-level=3, fat LTO, codegen-units=1)" >&2
rm -rf "$OUT_DIR/rust-src"
cp -R "$DIR/rust" "$OUT_DIR/rust-src"
CARGO_TARGET_DIR="$OUT_DIR/rust-target" cargo build --release --locked --manifest-path "$OUT_DIR/rust-src/Cargo.toml" >&2
cp "$OUT_DIR/rust-target/release/shell_e2e_rust" "$OUT_DIR/bin/shell_e2e_rust"
echo "==> Opus corpus (404 packets, packages/opus/bench)" >&2
"$PIONC" build --release -o "$OUT_DIR/bin/opus_bench" "$ROOT/packages/opus/bench/pion" >&2
"$OUT_DIR/bin/opus_bench" corpus "$OUT_DIR/opus.corpus" >&2
echo "$OUT_DIR"
