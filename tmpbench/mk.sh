#!/bin/bash
# mk.sh OUT NAME LETTERS: a copy of the server in OUT/NAME, on a copy of aio with the patches of these letters ("-": none)
set -eu
here=$(cd "$(dirname "$0")" && pwd); d=$1/$2; mkdir -p "$d"
cp -r "$here/base/packages/aio" "$d/aio"; cp -r "$here/pion-aio" "$d/app"; rm -f "$d/app/pion.lock"
sed -i 's#^aio = .*#aio = { path = "../aio" }#' "$d/app/pion.toml"; printf '\n[link.dep.aio]\ncc_flags = ["-g"]\n' >> "$d/app/pion.toml"
for ((i = 0; i < ${#3}; i++)); do l=${3:$i:1}; [ "$l" = - ] || (cd "$d/aio" && patch -s -p1 < "$here/patches/$l.diff"); done
