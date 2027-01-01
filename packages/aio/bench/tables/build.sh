#!/bin/bash
# build.sh OUT [PIONC]: all that run.sh starts, into OUT. Linux on x86-64. It fetches Zig 0.17.1 and a 0.18 that is not released yet, and looks at
# their checksums.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd) pionc=${2:-pionc}
mkdir -p "$1"; out=$(cd "$1" && pwd)
aio=$here/../.. bench=$here/..
zig() { # NAME URL SHA256
  mkdir -p "$out/$1"
  curl -fsSL --retry 3 -o "$out/$1.tar.xz" "$2"
  sha256sum -c --quiet <<< "$3  $out/$1.tar.xz"
  tar xJf "$out/$1.tar.xz" -C "$out/$1" --strip-components=1
  "$out/$1/zig" build-exe -OReleaseFast -mcpu=baseline --cache-dir "$out/$1.cache" --global-cache-dir "$out/$1.cache" -femit-bin="$out/std_io.$1" "$here/std_io.zig"
}
zig zig17 https://ziglang.org/download/0.17.1/zig-x86_64-linux-0.17.1.tar.xz 3581863e3cbcfd0fce0efc682ce7e9e93da96668a977791d356a26d2a7e9b17a &
zig zig18 https://ziglang.org/builds/zig-x86_64-linux-0.18.0-dev.2074+2d4270e79.tar.xz 04f0ec8ba8bae36550a145a56a09b02aee724dc9abbe9943919df12b819ecb9d &
for p in srv file; do gcc -std=gnu11 -O2 -I"$aio/native" -o "$out/$p" "$bench/$p.c" "$bench/rt.c" "$aio/native/pion_aio.c" -lpthread & done
gcc -std=gnu11 -O2 -o "$out/load" "$bench/load.c" -lpthread -lm &
gcc -std=gnu11 -O2 -o "$out/cpu" "$here/cpu.c" &
( export PION_CACHE_DIR=$out/pion.cache
  "$pionc" build --release -o "$out/echo" "$aio/examples/echo" > "$out/echo.txt"
  "$pionc" build --release -o "$out/files" "$here/files" > "$out/files.txt" ) &
for job in $(jobs -p); do wait "$job"; done
