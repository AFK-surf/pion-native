#!/bin/sh
# Builds the engine on a Mac, from the pinned source of whisper.cpp (for its ggml) and the files here, and packs it:
#   sh build.sh macos-arm64 <out-dir>
# AUDIO_STEMS_SOURCES: where the downloaded source is kept, <out-dir>/sources by default.
set -eu
umask 022
TARGET=${1:?target} OUT=${2:?output directory}
[ "$TARGET" = macos-arm64 ] || { echo "no engine for $TARGET" >&2; exit 1; }
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
WORK="$OUT/work"; rm -rf "$WORK"; mkdir -p "$WORK/src" "$WORK/o"
export LC_ALL=C TZ=UTC
sha() { shasum -a 256 "$1" | cut -d ' ' -f 1; }
DL=${AUDIO_STEMS_SOURCES:-$OUT/sources}
mkdir -p "$DL"
version=$(cut -f 1 "$HERE/source.tsv" | tail -1) want=$(cut -f 2 "$HERE/source.tsv" | tail -1) url=$(cut -f 3 "$HERE/source.tsv" | tail -1)
[ -f "$DL/$version.tar.gz" ] || { curl -fsSL --retry 3 -o "$DL/part" "$url" && mv "$DL/part" "$DL/$version.tar.gz"; }
[ "$(sha "$DL/$version.tar.gz")" = "$want" ] || { echo "$DL/$version.tar.gz: not the pinned source" >&2; exit 1; }
tar xzf "$DL/$version.tar.gz" -C "$WORK/src" --strip-components=1
S="$WORK/src" G="$WORK/src/ggml/src" M="$WORK/src/ggml/src/ggml-metal"
patch -s -F 0 -p 1 -d "$M" <"$HERE/ggml.patch"
find "$G" -maxdepth 2 \( -name '*.c' -o -name '*.cpp' -o -name '*.m' \) | xargs grep -l 'getenv(' | while read -r f; do
  sed 's/std::getenv(/engine_no_env(/g;s/getenv(/engine_no_env(/g' "$f" >"$WORK/e" && mv "$WORK/e" "$f"
done
printf '#pragma once\n#define GGML_VERSION "0"\n#define GGML_COMMIT "0"\n' >"$G/ggml-version.h"
cp "$HERE/left_out.cpp" "$G/ggml-backend-dl.cpp"

SO=libaudio_stems_engine.dylib
CC="clang -arch arm64 -mmacosx-version-min=11.0" CXX="clang++ -arch arm64 -mmacosx-version-min=11.0"
FL="-O3 -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -ffile-prefix-map=$WORK=. -ffile-prefix-map=$HERE=engine -I$S/ggml/include -I$G"
GGML="-D_GNU_SOURCE -DGGML_SCHED_MAX_COPIES=4 -DGGML_USE_METAL -DGGML_METAL_EMBED_LIBRARY -DGGML_METAL_NDEBUG -include $HERE/left_out.h"
: >"$WORK/list"
add() { # object, flags, source
  case "$3" in
    *.s) printf '%s -c %s -o %s\n' "$CC" "$3" "$WORK/o/$1.o" >>"$WORK/list"; return ;;
    *.c|*.m) c="$CC -std=gnu11" ;;
    # A program may end while a model is at work: nothing of the engine may be taken down under it.
    *) c="$CXX -std=c++17 -fvisibility-inlines-hidden -fno-c++-static-destructors" ;;
  esac
  printf '%s %s %s -c %s -o %s\n' "$c" "$FL" "$2" "$3" "$WORK/o/$1.o" >>"$WORK/list"
}
for f in ggml.c ggml.cpp ggml-alloc.c ggml-backend.cpp ggml-backend-meta.cpp ggml-backend-reg.cpp ggml-backend-dl.cpp ggml-opt.cpp ggml-threading.cpp ggml-quants.c gguf.cpp; do add "$(echo $f | tr . _)" "$GGML" "$G/$f"; done
for f in ggml-metal.cpp ggml-metal-device.m ggml-metal-device.cpp ggml-metal-common.cpp ggml-metal-context.m ggml-metal-fusion.cpp ggml-metal-ops.cpp ggml-metal-tuning.cpp; do add "$(echo $f | tr . _)" "$GGML" "$M/$f"; done
for f in engine net leap subroformer; do add "$f" "-DPASE_BUILD -Wall -Wextra -Werror -I$HERE/../native" "$HERE/$f.cpp"; done
# The shaders, compiled when the engine starts: those that ggml.patch leaves in the list, without their comments and without
# the tables of the IQ formats, which no model here uses.
awk '/^GGML_TABLE_BEGIN/ {print; t=1} /^GGML_TABLE_END/ {t=0} !t' "$G/ggml-common.h" >"$WORK/common.h"
for n in $(sed -n '/^#define GGML_METAL_LIBS/,/^$/s/^ *X([A-Z0-9_]*, *\([a-z0-9_]*\)).*/\1/p' "$M/ggml-metal-device.m"); do
  k="$M/kernels/$n.metal" h="$M/kernels/common.h"
  for i in dequantize.h quantize.h fa_common.metal fa_vec_common.metal; do ! grep -q "#include \"$i\"" "$k" || h="$h $M/kernels/$i"; done
  cat $h "$k" | sed -e '/#include "common.h"/d' -e '/#include "dequantize.h"/d' -e '/#include "quantize.h"/d' -e '/#include "fa_common.metal"/d' -e '/#include "fa_vec_common.metal"/d' -e '/#pragma once/d' \
    | sed -e "/__embed_ggml-common.h__/r $WORK/common.h" -e '/__embed_ggml-common.h__/d' | sed -e "/#include \"ggml-metal-impl.h\"/r $M/ggml-metal-impl.h" -e '/#include "ggml-metal-impl.h"/d' \
    | sed -e 's,^[[:space:]]*//.*,,' -e 's,[[:space:]]//[[:space:]].*,,' -e 's/^[[:space:]]*//' -e '/^$/d' >"$WORK/$n.metal"
  printf '.section __DATA,__ggml_metallib\n.globl _ggml_metallib_%s_start\n_ggml_metallib_%s_start:\n.incbin "%s"\n.globl _ggml_metallib_%s_end\n_ggml_metallib_%s_end:\n' $n $n "$WORK/$n.metal" $n $n >"$WORK/$n.s"
  add "k_$n" "" "$WORK/$n.s"
done
tr '\n' '\0' <"$WORK/list" | xargs -0 -n 1 -P "${JOBS:-$(getconf _NPROCESSORS_ONLN)}" sh -c >"$WORK/cc.log" 2>&1 || { grep -m 20 -A3 "error" "$WORK/cc.log" >&2; exit 1; }

P="$OUT/pkg/audio_stems-$TARGET"; rm -rf "$P"; mkdir -p "$P/lib" "$P/licenses"
$CXX -dynamiclib -install_name @rpath/$SO -o "$P/lib/$SO" "$WORK"/o/*.o -Wl,-dead_strip -Wl,-exported_symbol,_pase_* -framework Foundation -framework Metal -framework Accelerate
strip -x "$P/lib/$SO"
# The calls of the engine, and nothing else, may be visible. A second copy of ggml in the process (that of whisper, say) has
# names of its own then, but Objective-C classes are looked up by name in the whole process, exported or not.
nm -gU "$P/lib/$SO" | awk '{ sub(/^_/, "", $3); print $3 }' | sort >"$WORK/seen"
grep -o 'pase_[a-z_]*(' "$HERE/../native/pion_audio_stems_engine.h" | tr -d '(' | sort -u >"$WORK/wanted"
cmp "$WORK/seen" "$WORK/wanted" || { echo "$SO: other symbols than those of pion_audio_stems_engine.h" >&2; diff "$WORK/seen" "$WORK/wanted" >&2; exit 1; }
! nm "$P/lib/$SO" | grep '_OBJC_CLASS_\$_GGML' || { echo "$SO: a class of ggml has kept its name" >&2; exit 1; }
codesign -f -s - "$P/lib/$SO"
{
  cat "$S/LICENSE"
  printf '\nThe YaRN scaling in ggml-metal/kernels/rope.metal is under the same MIT licence:\nCopyright (c) 2023 Jeffrey Quesnelle and Bowen Peng.\n'
} >"$P/licenses/ggml.txt"
cat >"$P/licenses/BUILD.txt" <<T
target: $TARGET
ggml as in whisper.cpp $version, $url (SHA-256 $want)
compiler: $($CXX --version | head -1)
built by packages/audio_stems/engine/build.sh of https://github.com/AFK-surf/pion-native, which says what it changes
T
cd "$OUT/pkg"
find "audio_stems-$TARGET" -type f | sort >"$WORK/files"
xargs touch -h -t 202611280000 <"$WORK/files"
tar --no-mac-metadata --uid 0 --gid 0 --numeric-owner -cJf "$OUT/audio_stems-$TARGET.tar.xz" -T "$WORK/files"
ls -l "$P/lib" "$OUT/audio_stems-$TARGET.tar.xz"
sha "$OUT/audio_stems-$TARGET.tar.xz"
