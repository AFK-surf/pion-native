#!/bin/sh
# Builds FFmpeg for the browser: pinned emscripten, pinned FFmpeg, LGPL parts only.
#
#   sh build.sh            everything, into build/ and dist/
#   sh build.sh toolchain  only emscripten
#   sh build.sh libs       only the FFmpeg libraries of $VARIANT
#   sh build.sh link       only dist/ (after `libs`)
#
# VARIANT: simd (default) or scalar (no SIMD). Needs sh, curl, tar, xz, patch, make and python3.
set -eu

FFMPEG_VERSION=8.1.4
FFMPEG_SHA256=8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac
RNNOISE_VERSION=0.1.1
RNNOISE_COMMIT=6cbfd53eb348a8d394e0757b4025c6ded34eb2b6
RNNOISE_SHA256=5900832175a507e1ee5d4d596ff2c2b3a4eb66c59d2a12d33095c79e673e953d
EMSDK_VERSION=7.0.5
EMSDK_SHA256=919b7bfd409fcf53f1f438c94b6247b3331c33c0e92e51f8000d1bbe9441795f
# What emsdk downloads without a checksum: the compiler and the Node.js that runs it (24.19.0).
case "$(uname -s) $(uname -m)" in
  "Linux x86_64")
    EMCC_SHA256=7f9040402eddaa48a673ba1d4268a83b3271222fe6534d7d579f8607e715ebd0
    NODE_SHA256=14b342e71204f811bde6153be8e04b62aef63c236fef92b55f9c83154b409647 ;;
  "Linux aarch64")
    EMCC_SHA256=d19f4fec77700404906aa4a09a423e4f703c50832ef11761afb3b55cf78758ad
    NODE_SHA256=01443c1e1a29e531ccad5a46fefa6df490d2189c49f7955904aecdbb0fe86fdc ;;
  "Darwin x86_64")
    EMCC_SHA256=86b334291f557dfea7ad8f41cb58d9d8250e71f51c16159328721cf1a59b5e23
    NODE_SHA256=d1b5e999db158c62fe8f7267a4476b035d8bd93b1a605bac24a3f0dd166e3316 ;;
  "Darwin arm64")
    EMCC_SHA256=a62346f3b926c82133d6ffea9c82b79532e6ba26de3c3a99bc61dbeb74e3dbbc
    NODE_SHA256=8294b7aa9b03997481c06babf1e8b270c859358f27da57a11509afe537ac381d ;;
  *) echo "no checksums for $(uname -s) $(uname -m)" >&2; exit 2 ;;
esac

HERE=$(cd "$(dirname "$0")" && pwd)
# Made absolute: the compiler's settings live in there and are read from other directories.
BUILD=$(mkdir -p "${BUILD_DIR:-$HERE/build}" && cd "${BUILD_DIR:-$HERE/build}" && pwd)
DIST=$(mkdir -p "${DIST_DIR:-$HERE/dist}" && cd "${DIST_DIR:-$HERE/dist}" && pwd)
VARIANT=${VARIANT:-simd}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN)}
PREFIX=$BUILD/$VARIANT

case $VARIANT in
  scalar) ARCH_FLAGS=""; ARCH_CONF="--disable-simd128" ;;
  simd) ARCH_FLAGS="-msimd128"; ARCH_CONF="" ;;
  *) echo "unknown VARIANT $VARIANT" >&2; exit 2 ;;
esac

# check <sha256> <file>
check() {
  python3 -c 'import hashlib,sys; sys.exit(hashlib.sha256(open(sys.argv[2],"rb").read()).hexdigest() != sys.argv[1])' "$1" "$2" ||
    { echo "checksum mismatch: $2" >&2; exit 1; }
}

# fetch <url> <sha256> <file>
fetch() {
  if [ ! -f "$3" ]; then
    curl -fsSL --retry 5 --retry-all-errors "$1" -o "$3.part" # a broken connection too, which --retry alone gives up on
    mv "$3.part" "$3"
  fi
  check "$2" "$3"
}

toolchain() {
  mkdir -p "$BUILD/dl"
  if [ ! -f "$BUILD/emsdk/.ready-$EMSDK_VERSION" ]; then
    fetch "https://github.com/emscripten-core/emsdk/archive/refs/tags/$EMSDK_VERSION.tar.gz" "$EMSDK_SHA256" "$BUILD/dl/emsdk-$EMSDK_VERSION.tar.gz"
    mkdir -p "$BUILD/emsdk"
    tar xzf "$BUILD/dl/emsdk-$EMSDK_VERSION.tar.gz" -C "$BUILD/emsdk" --strip-components=1
    (cd "$BUILD/emsdk" && EMSDK_KEEP_DOWNLOADS=1 ./emsdk install "$EMSDK_VERSION") >"$BUILD/emsdk.log" 2>&1 ||
      { tail -n 20 "$BUILD/emsdk.log" >&2; exit 1; }
    check "$EMCC_SHA256" "$BUILD"/emsdk/downloads/*wasm-binaries*.tar.xz
    check "$NODE_SHA256" "$BUILD"/emsdk/downloads/node-*
    (cd "$BUILD/emsdk" && ./emsdk activate "$EMSDK_VERSION") >>"$BUILD/emsdk.log" 2>&1 ||
      { tail -n 20 "$BUILD/emsdk.log" >&2; exit 1; }
    rm -rf "$BUILD/emsdk/downloads"
    touch "$BUILD/emsdk/.ready-$EMSDK_VERSION"
  fi
}

# emsdk_env.sh can only be sourced by some shells.
env_on() {
  EM_CONFIG=$BUILD/emsdk/.emscripten
  PATH=$BUILD/emsdk/upstream/emscripten:$PATH
  export EM_CONFIG PATH
}

# What goes in. No GPL part: `--enable-gpl` is never given, so configure refuses one by itself.
DECODERS="h264 hevc vp8 vp9 mpeg4 mpeg1video mpeg2video h263 flv msmpeg4v1 msmpeg4v2 msmpeg4v3 wmv1 wmv2 wmv3 vc1 theora prores dnxhd mjpeg ffv1 rawvideo \
aac aac_latm mp3float mp2float ac3 eac3 flac vorbis opus alac wmav1 wmav2 wmapro amrnb amrwb adpcm_ima_qt adpcm_ima_wav adpcm_ms \
pcm_s16le pcm_s16be pcm_s24le pcm_s24be pcm_s32le pcm_f32le pcm_u8 pcm_alaw pcm_mulaw"
# The second line is for MPEG program streams, which do not name the codec of their picture: FFmpeg asks these.
DEMUXERS="mov matroska avi mpegts mpegps flv asf ogg wav mp3 aac flac amr \
mpegvideo m4v h264 hevc"
FILTERS="scale format setsar lutyuv setpts fps transpose hflip vflip crop pad rotate split aresample asetrate aformat atempo asetpts volume fade afade palettegen paletteuse"
PARSERS="h264 hevc vp8 vp9 av1 mpeg4video mpegvideo h263 vc1 mjpeg dnxhd aac aac_latm mpegaudio ac3 flac vorbis opus"

list() { # list <kind> <names>
  kind=$1
  shift
  for n in "$@"; do printf ' --enable-%s=%s' "$kind" "$n"; done
}

check_patches() {
  PATCH_DIR=${1:-$HERE/patches}
  if [ ! -d "$PATCH_DIR" ]; then
    return 0
  fi
  for p in "$PATCH_DIR"/*.patch; do
    [ -f "$p" ] || continue
    ver=$(sed -n 's/^FFmpeg-Version:[[:space:]]*//p' "$p" | head -n 1)
    files=$(sed -n 's/^Modified-Files:[[:space:]]*//p' "$p" | head -n 1)
    date=$(sed -n 's/^Modified-Date:[[:space:]]*//p' "$p" | head -n 1)
    reason=$(sed -n 's/^Reason:[[:space:]]*//p' "$p" | head -n 1)
    if [ -z "$ver" ] || [ -z "$files" ] || [ -z "$date" ] || [ -z "$reason" ]; then
      echo "patch missing required headers (FFmpeg-Version, Modified-Files, Modified-Date, Reason): $p" >&2
      exit 1
    fi
    if [ "$ver" != "$FFMPEG_VERSION" ]; then
      echo "patch version mismatch: $p targets FFmpeg $ver, build.sh uses $FFMPEG_VERSION" >&2
      exit 1
    fi
  done
}

patch_hash() {
  python3 -c '
import glob, hashlib, os, sys
h = hashlib.sha256()
h.update(sys.argv[1].encode())
for p in sorted(glob.glob(os.path.join(sys.argv[2], "*.patch"))):
    h.update(os.path.basename(p).encode())
    h.update(b"\0")
    h.update(open(p, "rb").read())
print(h.hexdigest())
' "$FFMPEG_VERSION" "$HERE/patches"
}

libs() {
  check_patches
  toolchain
  env_on
  SRC=$BUILD/ffmpeg-$FFMPEG_VERSION
  WANT_PATCH=$(patch_hash)
  if [ ! -d "$SRC" ] || [ "$(cat "$SRC/.patched" 2>/dev/null || true)" != "$WANT_PATCH" ]; then
    fetch "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz" "$FFMPEG_SHA256" "$BUILD/dl/ffmpeg-$FFMPEG_VERSION.tar.xz"
    rm -rf "$SRC" "$SRC.part"
    mkdir -p "$SRC.part"
    tar xJf "$BUILD/dl/ffmpeg-$FFMPEG_VERSION.tar.xz" -C "$SRC.part" --strip-components=1
    for p in "$HERE/patches"/*.patch; do
      [ -f "$p" ] || continue
      patch -p1 -d "$SRC.part" -i "$p"
    done
    printf '%s\n' "$WANT_PATCH" >"$SRC.part/.patched"
    mv "$SRC.part" "$SRC"
  fi
  mkdir -p "$PREFIX/obj"
  cd "$PREFIX/obj"
  # shellcheck disable=SC2046,SC2086
  "$SRC/configure" --prefix="$PREFIX" --target-os=none --arch=wasm --enable-cross-compile \
    --cc=emcc --cxx=em++ --ar=emar --ranlib=emranlib --nm=emnm --pkg-config=false \
    --disable-autodetect --disable-programs --disable-doc --disable-debug --disable-stripping --disable-network \
    --disable-everything --disable-avdevice --disable-runtime-cpudetect --disable-pthreads $ARCH_CONF \
    --extra-cflags="-O3 $ARCH_FLAGS -ffile-prefix-map=$BUILD/=" --optflags=-O3 \
    --enable-protocol=file --enable-muxer=mp4 --enable-muxer=gif --enable-encoder=mpeg4 --enable-encoder=gif --enable-encoder=aac --enable-bsf=extract_extradata \
    $(list decoder $DECODERS) $(list demuxer $DEMUXERS) $(list filter $FILTERS) $(list parser $PARSERS) \
    >"$PREFIX/configure.log" 2>&1 || { tail -n 30 "$PREFIX/configure.log" >&2; tail -n 30 ffbuild/config.log >&2; exit 1; }
  grep '^License:' "$PREFIX/configure.log"
  make -j"$JOBS" >"$PREFIX/make.log" 2>&1 || { tail -n 30 "$PREFIX/make.log" >&2; exit 1; }
  make install >>"$PREFIX/make.log" 2>&1
  cd "$HERE"
}

link() {
  env_on
  EXPORTS=$(sed -n 's/^\/\/ export: //p' "$HERE/native/pion_ffmpeg_web.h" | tr ' ' '\n' | sed '/^$/d; s/.*/"_&"/' | paste -sd, -)
  # Not straight into dist: until the end of the link the two files do not fit each other.
  mkdir -p "$BUILD/link-$VARIANT" "$DIST"
  # What an earlier link left is not to pass for the result of this one.
  rm -f "$DIST/ffmpeg-core.mjs" "$DIST/ffmpeg-core.wasm" "$BUILD/link-$VARIANT/ffmpeg-core.mjs" "$BUILD/link-$VARIANT/ffmpeg-core.wasm"
  # The names of this machine's folders are not to go into what is given away.
  # shellcheck disable=SC2086
  emcc -std=gnu11 -O3 -Wall -Wextra -Werror $ARCH_FLAGS -ffile-prefix-map="$BUILD/=" -ffile-prefix-map="$HERE/=" -I"$PREFIX/include" -I"$HERE/../native" \
    -isystem "$BUILD/ffmpeg-$FFMPEG_VERSION" -isystem "$PREFIX/obj" \
    -Wl,--wrap=ff_sws_color_map_generate_static,--wrap=ff_sws_init_scale,--wrap=ff_sws_init_range_convert,--wrap=ff_sws_lut3d_apply \
    -Wl,--wrap=realloc,--wrap=posix_memalign,--wrap=avfilter_get_by_name \
    "$HERE/native/pion_ffmpeg_web.c" \
    -L"$PREFIX/lib" -lavfilter -lavformat -lavcodec -lswresample -lswscale -lavutil -lm \
    -o "$BUILD/link-$VARIANT/ffmpeg-core.mjs" \
    -sMODULARIZE=1 -sEXPORT_ES6=1 -sENVIRONMENT=worker -sFILESYSTEM=1 -sFORCE_FILESYSTEM=1 \
    -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=64MB -sMAXIMUM_MEMORY=4GB -sSTACK_SIZE=2MB \
    -sEXPORTED_FUNCTIONS="[$EXPORTS,\"_malloc\",\"_free\"]" -sEXPORTED_RUNTIME_METHODS=FS,HEAPU8,HEAP32,HEAP64 \
    ${LINK_FLAGS:-}
  mv "$BUILD/link-$VARIANT/ffmpeg-core.mjs" "$BUILD/link-$VARIANT/ffmpeg-core.wasm" "$DIST/"
  # The licences of what is in there: FFmpeg, and what emscripten adds.
  mkdir -p "$DIST/licenses"
  E=$BUILD/emsdk/upstream/emscripten
  cp "$BUILD/ffmpeg-$FFMPEG_VERSION/COPYING.LGPLv2.1" "$DIST/licenses/ffmpeg-LGPL-2.1.txt"
  cp "$E/LICENSE" "$DIST/licenses/emscripten.txt"
  cp "$E/system/lib/libc/musl/COPYRIGHT" "$DIST/licenses/musl.txt"
  cp "$E/system/lib/compiler-rt/LICENSE.TXT" "$DIST/licenses/compiler-rt.txt"
  rnnoise
  ls -l "$DIST/ffmpeg-core.mjs" "$DIST/ffmpeg-core.wasm" "$DIST/rnnoise.wasm"
}

rnnoise() {
  toolchain
  env_on
  RN_SRC=$BUILD/rnnoise-$RNNOISE_VERSION
  if [ ! -f "$RN_SRC/src/denoise.c" ]; then
    fetch "https://github.com/xiph/rnnoise/archive/$RNNOISE_COMMIT.tar.gz" "$RNNOISE_SHA256" "$BUILD/dl/rnnoise-$RNNOISE_VERSION.tar.gz"
    rm -rf "$RN_SRC" "$RN_SRC.part"
    mkdir -p "$RN_SRC.part"
    tar xzf "$BUILD/dl/rnnoise-$RNNOISE_VERSION.tar.gz" -C "$RN_SRC.part" --strip-components=1
    mv "$RN_SRC.part" "$RN_SRC"
  fi
  mkdir -p "$BUILD/link-$VARIANT" "$DIST/licenses"
  rm -f "$DIST/rnnoise.wasm" "$BUILD/link-$VARIANT/rnnoise.wasm"
  # shellcheck disable=SC2086
  emcc -std=gnu11 -O3 $ARCH_FLAGS -ffast-math -DFLOAT_APPROX \
    -ffile-prefix-map="$BUILD/=" -ffile-prefix-map="$HERE/=" \
    -I"$RN_SRC/include" -I"$RN_SRC/src" \
    "$RN_SRC/src/denoise.c" "$RN_SRC/src/rnn.c" "$RN_SRC/src/rnn_data.c" \
    "$RN_SRC/src/pitch.c" "$RN_SRC/src/kiss_fft.c" "$RN_SRC/src/celt_lpc.c" \
    "$HERE/native/pion_rnnoise_web.c" \
    -sSTANDALONE_WASM=1 --no-entry -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=4MB \
    -sEXPORTED_FUNCTIONS='["_rn_create","_rn_destroy","_rn_process_buf","_malloc","_free"]' \
    -o "$BUILD/link-$VARIANT/rnnoise.wasm"
  mv "$BUILD/link-$VARIANT/rnnoise.wasm" "$DIST/"
  cp "$RN_SRC/COPYING" "$DIST/licenses/rnnoise-BSD-3.txt"
}

case ${1:-all} in
  toolchain) toolchain ;;
  check-patches) check_patches "${2:-$HERE/patches}" ;;
  libs) libs ;;
  link) link ;;
  rnnoise) rnnoise ;;
  all) libs; link ;;
  *) echo "usage: sh build.sh [toolchain|check-patches|libs|link|rnnoise]" >&2; exit 2 ;;
esac
