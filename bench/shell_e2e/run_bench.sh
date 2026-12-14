#!/bin/sh
# Head-to-head benchmark of the whole shell stack: Pion (pionc --release) vs Rust (--release,
# fat LTO), alternating rounds with byte-identical stdout enforced by bench_compare.py.
#   PIONC=/path/to/pionc sh bench/shell_e2e/run_bench.sh [rounds]
# MAX_LOAD=1.0 waits (up to 15 min) after the build until the 1-minute load average is below it,
# and refuses to measure otherwise.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROUNDS=${1:-7}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/shell-e2e.XXXXXX")}
OUT_DIR="$OUT_DIR" sh "$DIR/build.sh" >/dev/null
echo "==> Host"
uname -a
sysctl -n machdep.cpu.brand_string 2>/dev/null || sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo 2>/dev/null | head -n 1
"${PIONC:-pionc}" --version
rustc --version
uptime
python3 "$DIR/bench_compare.py" \
  --impl "pion=$OUT_DIR/bin/shell_e2e_pion" \
  --impl "rust=$OUT_DIR/bin/shell_e2e_rust" \
  --corpus "$OUT_DIR/opus.corpus" \
  --rounds "$ROUNDS" --warmup 1 ${MAX_LOAD:+--max-load "$MAX_LOAD"} \
  --md-out "$OUT_DIR/shell_e2e.md" --json-out "$OUT_DIR/shell_e2e.json"
echo "==> Reports: $OUT_DIR/shell_e2e.md $OUT_DIR/shell_e2e.json"
