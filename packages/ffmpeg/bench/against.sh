#!/bin/sh
# The library against the `ffmpeg` command, job by job: processor time, time on the clock, memory, and whether the same
# comes out. Both use the same shared FFmpeg libraries, or this refuses to run.
#
#   sh packages/ffmpeg/bench/against.sh FILM [--only thumbs,copy] [--rounds 6] [--threads 4] [--cores 4-7] [--list]
#
# FILM: about ten minutes of H.264 and sound, such as Big Buck Bunny in 1080p. Wants pionc, cc, python3, and `ffmpeg` and
# `ffprobe` 7 with libx264, libx265, libsvtav1, libopus and libass. What it makes lies in $OUT_DIR (default:
# ./against-out), about 6 GB; films made once are used again. No CI job runs it.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT_DIR=${OUT_DIR:-$PWD/against-out}
mkdir -p "$OUT_DIR"
"${PIONC:-pionc}" build --release -o "$OUT_DIR/against" "$here/against" >"$OUT_DIR/build.log" 2>&1 ||
  { head -c 4000 "$OUT_DIR/build.log"; exit 1; }
"${CC:-cc}" -O2 -o "$OUT_DIR/diff" "$here/diff.c" -lm
exec python3 "$here/against.py" --out "$OUT_DIR" "$@"
