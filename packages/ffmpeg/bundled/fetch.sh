#!/bin/sh
# Puts the bundled FFmpeg of a target into a directory (include/, lib/, licenses/):
#   sh fetch.sh <target> <full|slim|full-text|slim-text> <dir>
# The archive is the one prebuilt.tsv names, checked against its SHA-256 before it is unpacked.
# FFMPEG_ARCHIVE: a local archive to use in place of the download (checked too, when it is listed).
set -eu
TARGET=${1:?target} FLAVOR=${2:?flavour} DIR=${3:?directory}
HERE=$(cd "$(dirname "$0")" && pwd)
sha() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1; }
want=$(awk -F '\t' -v t="$TARGET" -v f="$FLAVOR" '$1 == t && $2 == f { print $3 }' "$HERE/prebuilt.tsv")
url=$(awk -F '\t' -v t="$TARGET" -v f="$FLAVOR" '$1 == t && $2 == f { print $4 }' "$HERE/prebuilt.tsv")
[ ! -e "$DIR" ] || { echo "$DIR is there already" >&2; exit 1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
file=${FFMPEG_ARCHIVE:-}
if [ -z "$file" ]; then
  [ -n "$url" ] || { echo "no prebuilt FFmpeg for $TARGET $FLAVOR" >&2; exit 1; }
  file="$tmp/archive"
  curl -fsSL --retry 3 -o "$file" "$url"
fi
got=$(sha "$file")
if [ -n "$want" ] && [ "$got" != "$want" ]; then
  echo "SHA-256 $got, expected $want" >&2
  exit 1
fi
mkdir "$tmp/x"
tar xf "$file" -C "$tmp/x" --strip-components=1
mkdir -p "$(dirname "$DIR")"
mv "$tmp/x" "$DIR"
