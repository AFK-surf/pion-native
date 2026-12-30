#!/bin/sh
# Puts the prebuilt engine of a target into a directory (lib/, licenses/):
#   sh fetch.sh <target> <dir>
# The archive is the one prebuilt.tsv names, checked against its SHA-256 before it is unpacked.
# OCR_ARCHIVE: a local archive to use in place of the download (checked too, when it is listed).
set -eu
TARGET=${1:?target} DIR=${2:?directory}
HERE=$(cd "$(dirname "$0")" && pwd)
sha() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1; }
want=$(awk -F '\t' -v t="$TARGET" '$0 !~ /^#/ && $1 == t { print $2 }' "$HERE/prebuilt.tsv")
url=$(awk -F '\t' -v t="$TARGET" '$0 !~ /^#/ && $1 == t { print $3 }' "$HERE/prebuilt.tsv")
[ ! -e "$DIR" ] || { echo "$DIR is there already" >&2; exit 1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
file=${OCR_ARCHIVE:-}
if [ -z "$file" ]; then
  [ -n "$url" ] || { echo "no prebuilt engine for $TARGET" >&2; exit 1; }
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
