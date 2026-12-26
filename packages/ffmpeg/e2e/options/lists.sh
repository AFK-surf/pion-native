#!/bin/sh
# Prints the options that `ffmpeg`, `ffprobe` and `ffplay` have of their own, one in each line, as their `-h long` names them.
# OPTIONS.md has a row for each one that lists/ knows; CI holds its own FFmpeg against lists/ too.
#
#   sh packages/ffmpeg/e2e/options/lists.sh >packages/ffmpeg/e2e/options/lists/9.1    # for a version that is new
#
# Of a build with everything in it: without Quick Sync or VAAPI there is no `-qsv_device` or `-vaapi_device`.
set -eu
for program in ffmpeg ffprobe ffplay; do
  "$program" -hide_banner -h long 2>/dev/null | awk -v program="$program" '
    /AVOptions:[ \t]*$/ { over = 1 }                                   # those of codecs, containers and filters follow
    /^[A-Z].*:$/ { is_help = /^Getting help/ }                         # how to ask for more help
    /^-/ && !over && !is_help { sub(/\[.*/, "", $1); print program, $1 }'
done | LC_ALL=C sort -u
