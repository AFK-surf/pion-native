#!/bin/sh
# Runs the macOS ARM64 bundled-FFmpeg C test suite with strict input-hash pass reuse.
#
#   FFMPEG_C_PASSED=<dir> FF_DIR=<dir> FFMPEG_MIRROR_DIR=<dir> FFMPEG_MIRROR_READY_FILE=<file> MAX_C_SKIPS=9 \
#     sh scripts/ffmpeg-macos-c-test.sh
#
# On a valid recorded pass under $FFMPEG_C_PASSED (at most 14 days old), prints a message
# and exits 0 without fetching, compiling, or running the C tests. On a miss, fetches
# `macos-arm64 full` (saving the verified archive into $FFMPEG_MIRROR_DIR when set and
# $FFMPEG_ARCHIVE is unset, so a later `pionc test` can reuse it via PION_PREBUILT_MIRROR;
# when $FFMPEG_MIRROR_READY_FILE is set, atomically creates it once the verified archive
# is in place and read-only), runs the full compile, @rpath link check, 3-part parallel
# test run, and skip-count check, then atomically records the pass under $FFMPEG_C_PASSED.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
MAX_C_SKIPS=${MAX_C_SKIPS:-9}
case "$MAX_C_SKIPS" in
  ''|*[!0-9]*) echo "expected a non-negative integer MAX_C_SKIPS (got '$MAX_C_SKIPS')" >&2; exit 2 ;;
  0) ;;
  0*) echo "expected a canonical non-negative integer MAX_C_SKIPS (got '$MAX_C_SKIPS')" >&2; exit 2 ;;
esac

sha256_file() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1"
  else
    sha256sum "$1"
  fi | cut -d ' ' -f 1
}

sha256_stdin() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256
  else
    sha256sum
  fi | cut -d ' ' -f 1
}

# Same record format and 14-day TTL check as scripts/c-suite.sh and devices_pass_holds:
# "<key> <epoch> run <run_id>", allowing at most 300s clock skew into the future.
pass_holds() { # file
  read -r key at run id <"$1" || return 1
  [ "$key" = "${1##*/}" ] && [ "$run" = run ] && [ -n "$id" ] || return 1
  case "$at" in ''|*[!0-9]*|0*|???????????*) return 1 ;; esac
  age=$((now - at))
  [ "$age" -ge -300 ] && [ "$age" -lt 1209600 ]
}

passed_key() {
  (
    cd "$ROOT"
    uname -s
    uname -m
    clang --version
    printf 'MAX_C_SKIPS=%s\n' "$MAX_C_SKIPS"
    if command -v shasum >/dev/null 2>&1; then
      shasum -a 256 scripts/ffmpeg-macos-c-test.sh packages/ffmpeg/bundled/prebuilt.tsv packages/ffmpeg/bundled/fetch.sh
      find packages/ffmpeg/native -type f | LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256
    else
      sha256sum scripts/ffmpeg-macos-c-test.sh packages/ffmpeg/bundled/prebuilt.tsv packages/ffmpeg/bundled/fetch.sh
      find packages/ffmpeg/native -type f | LC_ALL=C sort | tr '\n' '\0' | xargs -0 sha256sum
    fi
  ) | sha256_stdin
}

KEY="ffmpeg_macos_c-$(passed_key)"
if [ -n "${FFMPEG_C_PASSED:-}" ]; then
  mkdir -p "$FFMPEG_C_PASSED"
  now=$(date +%s)
  for file in "$FFMPEG_C_PASSED"/*; do
    if [ -f "$file" ] && ! pass_holds "$file"; then
      rm -f "$file"
    fi
  done
  if [ -f "$FFMPEG_C_PASSED/$KEY" ]; then
    echo "same ffmpeg_macos_c: passed before on the same inputs ($(cut -d ' ' -f 3- "$FFMPEG_C_PASSED/$KEY"))"
    exit 0
  fi
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/pion-native-ffmpeg-macos-c.XXXXXX")
trap 'wait 2>/dev/null || true; rm -rf "$WORK"' EXIT
trap 'exit 1' HUP INT TERM

mark_mirror_ready() {
  [ -n "${FFMPEG_MIRROR_READY_FILE:-}" ] || return 0
  ready_dir=$(dirname "$FFMPEG_MIRROR_READY_FILE")
  mkdir -p "$ready_dir"
  ready_part=$(mktemp "${FFMPEG_MIRROR_READY_FILE}.XXXXXX")
  printf 'ready\n' >"$ready_part"
  mv -f "$ready_part" "$FFMPEG_MIRROR_READY_FILE"
}

FF_DIR=${FF_DIR:-$WORK/ff}
ARCHIVE=${FFMPEG_ARCHIVE:-}
if [ -z "$ARCHIVE" ] && [ -n "${FFMPEG_MIRROR_DIR:-}" ]; then
  TSV="$ROOT/packages/ffmpeg/bundled/prebuilt.tsv"
  want=$(awk -F '\t' '$1 == "macos-arm64" && $2 == "full" { print $3 }' "$TSV")
  url=$(awk -F '\t' '$1 == "macos-arm64" && $2 == "full" { print $4 }' "$TSV")
  [ -n "$url" ] && [ -n "$want" ] || { echo "no prebuilt FFmpeg entry for macos-arm64 full" >&2; exit 1; }
  case "$url" in
    https://*) rel=${url#https://} ;;
    *) echo "unexpected prebuilt FFmpeg URL: $url" >&2; exit 1 ;;
  esac
  ARCHIVE="${FFMPEG_MIRROR_DIR%/}/$rel"
  if [ ! -f "$ARCHIVE" ]; then
    part="$WORK/ffmpeg-macos-arm64-full.archive"
    curl -fsSL --retry 3 -o "$part" "$url"
    got=$(sha256_file "$part")
    if [ "$got" != "$want" ]; then
      echo "SHA-256 $got, expected $want" >&2
      exit 1
    fi
    mkdir -p "$(dirname "$ARCHIVE")"
    mv -f "$part" "$ARCHIVE"
  fi
  mark_mirror_ready
fi

if [ -n "$ARCHIVE" ]; then
  FFMPEG_ARCHIVE="$ARCHIVE" sh "$ROOT/packages/ffmpeg/bundled/fetch.sh" macos-arm64 full "$FF_DIR"
else
  sh "$ROOT/packages/ffmpeg/bundled/fetch.sh" macos-arm64 full "$FF_DIR"
fi

W="$WORK/ctest"
mkdir -p "$W/shared"

T0=$(date +%s)
clang -std=c11 -O2 -Wall -Wextra -Werror -DPION_FFMPEG_TESTING -I"$FF_DIR/include" \
  -c "$ROOT/packages/ffmpeg/native/pion_ffmpeg.c" -o "$W/pion_ffmpeg.o" &
P1=$!
clang -std=c11 -O0 -Wall -Wextra -Werror -DPION_FFMPEG_TESTING -I"$FF_DIR/include" \
  -c "$ROOT/packages/ffmpeg/native/pion_ffmpeg_test.c" -o "$W/pion_ffmpeg_test.o" &
P2=$!
COMPILE_RC=0
wait "$P1" || COMPILE_RC=1
wait "$P2" || COMPILE_RC=1
if [ "$COMPILE_RC" -ne 0 ]; then
  exit "$COMPILE_RC"
fi
clang "$W/pion_ffmpeg.o" "$W/pion_ffmpeg_test.o" -L"$FF_DIR/lib" -Wl,-rpath,"$FF_DIR/lib" \
  -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil -lm -lpthread \
  -framework CoreFoundation -framework CoreVideo -o "$W/ctest"
T1=$(date +%s)
echo "Compile took $((T1 - T0))s"

# Verify the test binary links only the bundled @rpath dylibs, never a system/Homebrew FFmpeg.
if otool -L "$W/ctest" | grep -E 'libav|libsw' | grep -v '@rpath/'; then
  echo "FAIL: test binary links an FFmpeg library outside @rpath" >&2
  exit 1
fi

for part in 1 2 3; do
  "$W/ctest" "$W/shared" >"$W/part.$part.log" 2>&1 &
  eval "PID_$part=$!"
done
RC=0
for part in 1 2 3; do
  eval "wait \$PID_$part" || RC=1
done
T2=$(date +%s)
cat "$W/part.1.log" "$W/part.2.log" "$W/part.3.log" >"$W/all.log"
cat "$W/all.log"
echo "C tests (3 parts) took $((T2 - T1))s (rc=$RC)"
if [ "$RC" -ne 0 ]; then
  exit "$RC"
fi

RAN=$(grep -c '^ok ' "$W/all.log" || true)
SKIPPED_LINES=$(grep '^skipped' "$W/all.log" || true)
if [ -n "$SKIPPED_LINES" ]; then
  SKIPPED=$(printf '%s\n' "$SKIPPED_LINES" | wc -l | tr -d ' ')
  echo "=== Skipped C tests ($SKIPPED) ==="
  printf '%s\n' "$SKIPPED_LINES"
else
  SKIPPED=0
  echo "=== Skipped C tests (0) ==="
fi
echo "C tests summary: ran ${RAN}, skipped ${SKIPPED} (max allowed: ${MAX_C_SKIPS})"
if [ "$SKIPPED" -gt "$MAX_C_SKIPS" ]; then
  echo "::error::Skipped C test count (${SKIPPED}) exceeded baseline (${MAX_C_SKIPS})"
  exit 1
fi

if [ -n "${FFMPEG_C_PASSED:-}" ]; then
  # Whole or not at all: CI may pack the directory later; write beside it on the same filesystem.
  record=$(mktemp "${FFMPEG_C_PASSED%/}.XXXXXX")
  echo "$KEY $(date +%s) run ${GITHUB_RUN_ID:-local}" >"$record"
  mv -f "$record" "$FFMPEG_C_PASSED/$KEY"
fi
