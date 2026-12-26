#!/bin/sh
# Builds the engine from the pinned source of whisper.cpp and packs it:
#   sh build.sh <target> <out-dir>
# Targets: linux-x86_64, linux-arm64, windows-x86_64 (all three in the image of the Containerfile), android-arm64
# (ANDROID_NDK: an NDK r27), macos-arm64, ios-arm64 (both on a Mac).
set -eu
umask 022
TARGET=${1:?target} OUT=${2:?output directory}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
WORK="$OUT/work"; rm -rf "$WORK"; mkdir -p "$WORK/src" "$WORK/o"
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN)}
export LC_ALL=C TZ=UTC SOURCE_DATE_EPOCH=1795824000
sha() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1; }
DL=${WHISPER_SOURCES:-$OUT/sources}
mkdir -p "$DL"
version=$(cut -f 1 "$HERE/source.tsv" | tail -1) want=$(cut -f 2 "$HERE/source.tsv" | tail -1) url=$(cut -f 3 "$HERE/source.tsv" | tail -1)
[ -f "$DL/$version.tar.gz" ] || { curl -fsSL --retry 3 -o "$DL/part" "$url" && mv "$DL/part" "$DL/$version.tar.gz"; }
[ "$(sha "$DL/$version.tar.gz")" = "$want" ] || { echo "$DL/$version.tar.gz: not the pinned source" >&2; exit 1; }
tar xzf "$DL/$version.tar.gz" -C "$WORK/src" --strip-components=1
S="$WORK/src" G="$WORK/src/ggml/src"
patch -s -F 0 -p 1 -d "$S" <"$HERE/wait.patch"
! grep -n 'ggml_thread_cpu_relax();' "$G"/ggml-cpu/*.c "$G"/ggml-cpu/*.cpp || { echo "wait.patch: here threads still turn until others come" >&2; exit 1; }
OS=${TARGET%-*} CROSS="" FAST="" BASE="" LD="" SO=libwhisper_engine.so EXTRA="" DEFS="" GC="-Wl,--gc-sections"
case "$TARGET" in *x86_64) A=x86 ;; *) A=arm ;; esac
[ "$A" = arm ] || { BASE="-msse4.2 -mno-avx" ; FAST="-mavx2 -mfma -mf16c -mbmi2"; }
case "$TARGET" in
  linux-x86_64) BASE="" ;;
  linux-arm64) CROSS=aarch64-linux-gnu- FAST="-march=armv8.2-a+dotprod+fp16" ;;
  windows-x86_64) CROSS=x86_64-w64-mingw32- SO=whisper_engine.dll DEFS="-D_WIN32_WINNT=0x0601 -DNOMINMAX" BASE="" ;;
esac
CC=${CROSS}gcc CXX=${CROSS}g++ OBJCOPY=${CROSS}objcopy NM=${CROSS}nm STRIP=${CROSS}strip
case "$OS" in
  linux) LD="-static-libgcc -static-libstdc++ -Wl,--version-script=$WORK/map -Wl,-z,relro,-z,now -ldl -lm -lpthread" ;;
  windows) CC=$CC-posix CXX=$CXX-posix LD="-static -static-libgcc -static-libstdc++" ;;
  android)
    PATH="$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/bin):$PATH"
    CC=aarch64-linux-android24-clang CXX=aarch64-linux-android24-clang++ OBJCOPY=llvm-objcopy NM=llvm-nm STRIP=llvm-strip
    FAST="-march=armv8.2-a+dotprod+fp16" LD="-static-libstdc++ -Wl,--version-script=$WORK/map -Wl,-z,max-page-size=16384 -lm -ldl" ;;
  macos) CC="clang -arch arm64 -mmacosx-version-min=11.0" CXX="clang++ -arch arm64 -mmacosx-version-min=11.0" ;;
  ios) CC="xcrun --sdk iphoneos clang -target arm64-apple-ios16.0" CXX="xcrun --sdk iphoneos clang++ -target arm64-apple-ios16.0" BASE="-march=armv8.2-a+fp16" ;;
esac
case "$OS" in macos|ios) STRIP="strip -x" SO=libwhisper_engine.dylib GC="-Wl,-dead_strip"
  DEFS="-DGGML_USE_METAL -DGGML_METAL_EMBED_LIBRARY -DGGML_METAL_NDEBUG -DGGML_USE_ACCELERATE -DACCELERATE_NEW_LAPACK -DACCELERATE_LAPACK_ILP64"
  LD="-framework Foundation -framework Metal -framework Accelerate -Wl,-exported_symbol,_pwe_*" ;; esac
printf '{ global: pwe_*; local: *; };\n' >"$WORK/map"
find "$S/src" "$S/ggml/src" -maxdepth 4 \( -name '*.c' -o -name '*.cpp' -o -name '*.m' \) | xargs grep -l 'getenv(' | while read -r f; do
  sed 's/std::getenv(/pw_no_env(/g;s/getenv(/pw_no_env(/g' "$f" >"$WORK/e" && mv "$WORK/e" "$f"
done
printf '#pragma once\n#define GGML_VERSION "0"\n#define GGML_COMMIT "0"\n' >"$G/ggml-version.h"
{ echo '#define WHISPER_VERSION "'"$version"'"'; cat "$S/src/whisper.cpp"; } >"$WORK/w" && mv "$WORK/w" "$S/src/whisper.cpp"
cp "$HERE/left_out.cpp" "$G/ggml-backend-dl.cpp"
sed 's/register_backend(ggml_backend_cpu_reg());/register_backend(pw_cpu_reg());/;s/^struct ggml_backend_reg_entry {/extern "C" ggml_backend_reg_t pw_cpu_reg(void);\n&/' "$G/ggml-backend-reg.cpp" >"$WORK/reg" && mv "$WORK/reg" "$G/ggml-backend-reg.cpp"
FL="-O3 -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -ffile-prefix-map=$WORK=. -D_GNU_SOURCE -DGGML_USE_CPU -DGGML_SCHED_MAX_COPIES=4 -DGGML_USE_LLAMAFILE -include $HERE/left_out.h $DEFS -I$HERE/../native -I$S/include -I$S/ggml/include -I$G -I$G/ggml-cpu"
[ "$OS" != windows ] || FL=$(echo "$FL" | sed 's/-fPIC//')
[ -z "$FAST" ] || TWO=-DPW_TWO
# A program may end while a job is at work. Then nothing of the engine may be taken down under its threads: ggml-metal
# aborts over it. Clang has an option for that, for GCC the calls go to a function that does nothing.
case "$OS" in macos|ios|android) STAY=-fno-c++-static-destructors ;; *) STAY="" ;; esac
: >"$WORK/list"
add() { # object, flags, source
  case "$3" in *.s) printf '%s -c %s -o %s\n' "$CC" "$3" "$WORK/o/$1.o" >>"$WORK/list"; return ;; esac
  case "$3" in *.c|*.m) c="$CC -std=gnu11" ;; *) c="$CXX -std=c++17 -fvisibility-inlines-hidden $STAY" ;; esac
  printf '%s %s %s -c %s -o %s\n' "$c" "$FL" "$2" "$3" "$WORK/o/$1.o" >>"$WORK/list"
}
for f in ggml.c ggml.cpp ggml-alloc.c ggml-backend.cpp ggml-backend-meta.cpp ggml-backend-reg.cpp ggml-backend-dl.cpp ggml-opt.cpp ggml-threading.cpp ggml-quants.c gguf.cpp; do add "$(echo $f | tr . _)" "$BASE" "$G/$f"; done
add whisper "" "$S/src/whisper.cpp"; add engine "" "$HERE/engine.cpp"; add choose "${TWO:-}" "$HERE/cpu.cpp"
CPU="ggml-cpu.c ggml-cpu.cpp repack.cpp hbm.cpp quants.c traits.cpp amx/amx.cpp amx/mmq.cpp tiled/tiled.cpp tiled/tiled-kernel.cpp binary-ops.cpp unary-ops.cpp vec.cpp ops.cpp llamafile/sgemm.cpp arch/$A/quants.c arch/$A/repack.cpp"
for f in $CPU; do n=$(echo $f | tr ./ __); add "cpu_$n" "$BASE" "$G/ggml-cpu/$f"; [ -z "$FAST" ] || add "fast_$n" "$FAST" "$G/ggml-cpu/$f"; done
case "$OS" in macos|ios)
  M="$G/ggml-metal"
  for f in ggml-metal.cpp ggml-metal-device.m ggml-metal-device.cpp ggml-metal-common.cpp ggml-metal-context.m ggml-metal-fusion.cpp ggml-metal-ops.cpp ggml-metal-tuning.cpp; do add "$(echo $f | tr . _)" "" "$M/$f"; done
  # The tables of the IQ formats (which no Whisper model uses) and the comments would be in there 38 times: 5 of 6 MB.
  awk '/^GGML_TABLE_BEGIN/ {print; t=1} /^GGML_TABLE_END/ {t=0} !t' "$G/ggml-common.h" >"$WORK/common.h"
  for k in "$M"/kernels/*.metal; do
    n=$(basename "$k" .metal); case "$n" in fa_common|fa_vec_common) continue ;; esac
    h="$M/kernels/common.h"
    for i in dequantize.h quantize.h fa_common.metal fa_vec_common.metal; do ! grep -q "#include \"$i\"" "$k" || h="$h $M/kernels/$i"; done
    cat $h "$k" | sed -e '/#include "common.h"/d' -e '/#include "dequantize.h"/d' -e '/#include "quantize.h"/d' -e '/#include "fa_common.metal"/d' -e '/#include "fa_vec_common.metal"/d' -e '/#pragma once/d' \
      | sed -e "/__embed_ggml-common.h__/r $WORK/common.h" -e '/__embed_ggml-common.h__/d' | sed -e "/#include \"ggml-metal-impl.h\"/r $M/ggml-metal-impl.h" -e '/#include "ggml-metal-impl.h"/d' \
      | sed -e 's,^[[:space:]]*//.*,,' -e 's,[[:space:]]//[[:space:]].*,,' -e 's/^[[:space:]]*//' -e '/^$/d' >"$WORK/$n.metal"
    printf '.section __DATA,__ggml_metallib\n.globl _ggml_metallib_%s_start\n_ggml_metallib_%s_start:\n.incbin "%s"\n.globl _ggml_metallib_%s_end\n_ggml_metallib_%s_end:\n' $n $n "$WORK/$n.metal" $n $n >"$WORK/$n.s"
    add "k_$n" "" "$WORK/$n.s"
  done ;; esac
tr '\n' '\0' <"$WORK/list" | xargs -0 -n 1 -P "$JOBS" sh -c >"$WORK/cc.log" 2>&1 || { grep -m 20 -A3 "error" "$WORK/cc.log" >&2; exit 1; }
[ -n "$STAY" ] || for o in "$WORK"/o/*.o; do "$OBJCOPY" --redefine-sym __cxa_atexit=pw_no_cxa_atexit --redefine-sym atexit=pw_no_atexit "$o"; done
if [ -n "$FAST" ]; then
  # Every name of the fast code gets a prefix, those of C++ templates too: the linker keeps one of two that are alike,
  # and could take one with AVX2 for a machine that has none.
  "$NM" -g --defined-only "$WORK"/o/fast_*.o | awk '
    function name(s) { if (!(s in seen)) { seen[s] = 1; print s " fast_" s } }
    NF == 3 {
      name($3)
      # GCC puts both forms of a constructor (C1, C2; D1, D2) into one group, which it calls C5 or D5. nm does not
      # list that one, and with its old name the linker would drop the group as a second copy.
      for (i = 1; i < length($3); i++) if (substr($3, i, 2) ~ /^[CD][12]$/) name(substr($3, 1, i) "5" substr($3, i + 2))
    }' >"$WORK/names"
  for o in "$WORK"/o/fast_*.o; do "$OBJCOPY" --redefine-syms="$WORK/names" "$o"; done
fi
P="$OUT/pkg/whisper-$TARGET"; rm -rf "$P"; mkdir -p "$P/lib" "$P/licenses"
case "$OS" in
  macos) L="-dynamiclib -install_name @rpath/$SO" ;;
  ios) L="-dynamiclib -install_name @rpath/libwhisper_engine.framework/libwhisper_engine" ;;
  windows) L="-shared -Wl,--no-insert-timestamp -Wl,--out-implib,$P/lib/libwhisper_engine.dll.a" ;;
  *) L="-shared -Wl,-soname,$SO" ;;
esac
$CXX $L -o "$P/lib/$SO" "$WORK"/o/*.o $GC $LD
$STRIP "$P/lib/$SO"
# The ten calls of the engine, and nothing else, may be visible.
case "$OS" in
  macos|ios) nm -gU "$P/lib/$SO" | awk '{ sub(/^_/, "", $3); print $3 }' ;;
  windows) "${CROSS}objdump" -p "$P/lib/$SO" | awk '/Ordinal\/Name Pointer/ { on = 1; next } on && NF == 0 { exit } on { print $NF }' ;;
  *) "$NM" -D --defined-only "$P/lib/$SO" | awk '{ print $3 }' ;;
esac | sort >"$WORK/seen"
grep -o 'pwe_[a-z_]*(' "$HERE/../native/pion_whisper_engine.h" | tr -d '(' | sort -u >"$WORK/wanted"
cmp "$WORK/seen" "$WORK/wanted" || { echo "$SO: other symbols than those of pion_whisper_engine.h" >&2; diff "$WORK/seen" "$WORK/wanted" >&2; exit 1; }
case "$OS" in
  windows)
    # For MSVC. dlltool puts the time into the archive; pack its members again without it.
    { echo "LIBRARY $SO"; echo EXPORTS; cat "$WORK/wanted"; } >"$WORK/e.def"
    mkdir "$WORK/implib"
    (cd "$WORK/implib" && "${CROSS}dlltool" -m i386:x86-64 -t whisper_engine -d "$WORK/e.def" -l t.lib && members=$("${CROSS}ar" t t.lib) &&
      "${CROSS}ar" x t.lib && "${CROSS}ar" rcsD "$P/lib/whisper_engine.lib" $members)
    # Parts of MinGW-w64 and of GCC's runtime are linked into the DLL.
    cp /usr/share/doc/mingw-w64-x86-64-dev/copyright "$P/licenses/mingw-w64-copyright.txt"
    cp /usr/share/doc/gcc-mingw-w64-x86-64/copyright "$P/licenses/gcc-mingw-w64-copyright.txt" ;;
  macos) codesign -f -s - "$P/lib/$SO" ;;
  ios)
    # Apps embed a framework; the plain name beside it is for the linker.
    f="$P/lib/libwhisper_engine.framework"; mkdir "$f"
    mv "$P/lib/$SO" "$f/libwhisper_engine"
    sed "s/@VERSION@/$version/g" "$HERE/framework.plist" >"$f/Info.plist"
    codesign -f -s - "$f"
    ln -s libwhisper_engine.framework/libwhisper_engine "$P/lib/$SO" ;;
esac
{
  cat "$S/LICENSE"
  printf '\nggml-cpu/llamafile/sgemm.cpp:\n\n'
  sed -n '/^\/\/ Copyright/,/^\/\/ SOFTWARE/s,^// \{0\,1\},,p' "$G/ggml-cpu/llamafile/sgemm.cpp"
  printf '\nThe YaRN scaling in ggml-cpu/ops.cpp and ggml-metal/kernels/rope.metal is under the same MIT licence:\nCopyright (c) 2023 Jeffrey Quesnelle and Bowen Peng.\n'
} >"$P/licenses/whisper.cpp.txt"
grep -q "Mozilla Foundation" "$P/licenses/whisper.cpp.txt"
cat >"$P/licenses/BUILD.txt" <<T
target: $TARGET
whisper.cpp $version, $url (SHA-256 $want)
compiler: $($CXX --version | head -1)
built by packages/whisper/engine/build.sh of https://github.com/AFK-surf/pion-native, which says what it changes
T
cd "$OUT/pkg"
find "whisper-$TARGET" \( -type f -o -type l \) | sort >"$WORK/files"
# Windows' own tar, with which pionc unpacks there, reads gzip in every version, but xz only in newer ones.
if [ "$OS" = windows ]; then packer="gzip -9n" end=gz; else packer=xz end=xz; fi
if tar --version | grep -q GNU; then
  tar --owner=0 --group=0 --numeric-owner --mtime="@$SOURCE_DATE_EPOCH" --mode='u=rwX,go=rX' -I "$packer" -cf "$OUT/whisper-$TARGET.tar.$end" -T "$WORK/files"
else # on a Mac, for Apple's systems; it has no program xz, but its tar writes that itself
  [ "$end" = xz ] || { echo "a Mac packs .tar.xz here, not .tar.$end" >&2; exit 1; }
  xargs touch -h -t 202611280000 <"$WORK/files"
  tar --no-mac-metadata --uid 0 --gid 0 --numeric-owner -cJf "$OUT/whisper-$TARGET.tar.$end" -T "$WORK/files"
fi
ls -l "$P/lib" "$OUT/whisper-$TARGET.tar.$end"
sha "$OUT/whisper-$TARGET.tar.$end"
