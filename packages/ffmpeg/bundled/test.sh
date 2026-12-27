#!/bin/sh
# Tests an archive on its own system, with pionc and a C compiler (Linux: and podman):
#   PIONC=.. sh test.sh <target> <flavour> <archive>
# PION_FFMPEG_TEST_FONT: the full path of a font with Chinese, which the text flavours need, and
# PION_FFMPEG_TEST_FONT_NAME: its name, which `subtitles` is told.
# PION_FFMPEG_TEST_OPENH264: Cisco's OpenH264 library, to test that encoder too; `fetch` (Linux x86_64) takes
# it from FFMPEG_SOURCES, or downloads it there once. Exit code 3: that download failed, nothing was tested.
# The package's C and Pion tests run on the bundled libraries; the example program is built, checked for
# libraries from elsewhere and run, on Linux in CLEAN_IMAGE, which has no FFmpeg.
set -eu
TARGET=$1 FLAVOR=$2 ARCHIVE=$(readlink -f "$3") IMAGE=${CLEAN_IMAGE:-docker.io/library/debian:12-slim}
case $FLAVOR in *-text* | full-gpl) [ -f "${PION_FFMPEG_TEST_FONT:-}" ] || { echo "PION_FFMPEG_TEST_FONT names no font" >&2; exit 1; } ;; esac
case $FLAVOR in full-gpl) export PION_FFMPEG_TEST_LICENSE="GPL version 2 or later" ;; *) export PION_FFMPEG_TEST_LICENSE="LGPL version 2.1 or later" ;; esac
PKG=$(cd "$(dirname "$0")/.." && pwd)
E2E="$PKG/e2e/bundled"
L="$E2E/ffmpeg-libs"
rm -rf "$L" "$E2E/dist"
FFMPEG_ARCHIVE="$ARCHIVE" sh "$PKG/bundled/fetch.sh" "$TARGET" "$FLAVOR" "$L"
if [ "${PION_FFMPEG_TEST_OPENH264:-}" = fetch ]; then
  name=libopenh264-2.7.0-linux64.8.so
  file="${FFMPEG_SOURCES:?where to keep it}/$name.bz2"
  [ -f "$file" ] || { curl -fsSL --retry 5 --retry-all-errors --max-time 120 -o "$file.part" "https://ciscobinary.openh264.org/$name.bz2" && mv "$file.part" "$file"; } ||
    { echo "NOT TESTED: could not download $name.bz2" >&2; exit 3; }
  echo "44ad0dd2c5af2bac84d26f89f2eb4e268708b8739323d15d33837f7221ce4980  $file" | sha256sum -c --quiet
  bunzip2 -kc "$file" >"$FFMPEG_SOURCES/$name"
  export PION_FFMPEG_TEST_OPENH264="$FFMPEG_SOURCES/$name"
fi
W=$(mktemp -d)
trap 'rm -rf "$W" "$L" "$E2E/dist"' EXIT
trap 'exit 1' HUP INT TERM
OS=$(uname -s)
if [ -n "${PION_FFMPEG_TEST_OPENH264:-}" ]; then
  # What `load_openh264` has to refuse: a library without the functions, one that only needs Cisco's, another
  # version, one that makes no encoder (the one inside must not stand in for it), and a second copy.
  O=$(readlink -f "$PION_FFMPEG_TEST_OPENH264")
  mkdir "$W/not"
  cp "$O" "$W/not/copy.so"
  echo 'int unrelated(void) { return 0; }' >"$W/not/none.c"
  echo 'void WelsGetCodecVersionEx(unsigned *v) { v[0] = 2; v[1] = 6; v[2] = v[3] = 0; }
int WelsCreateSVCEncoder(void **e) { *e = 0; return 1; }
void WelsDestroySVCEncoder(void *e) { (void)e; }' >"$W/not/old.c"
  cc -shared -fPIC -o "$W/not/none.so" "$W/not/none.c"
  cc -shared -fPIC -o "$W/not/old.so" "$W/not/old.c"
  sed 's/v\[1\] = 6/v[1] = 7/' "$W/not/old.c" >"$W/not/broken.c"
  cc -shared -fPIC -o "$W/not/broken.so" "$W/not/broken.c"
  cc -shared -fPIC -o "$W/not/needs.so" "$W/not/none.c" -Wl,--no-as-needed "$O"
  export PION_FFMPEG_TEST_NOT_OPENH264="$W/not/none.so:$W/not/needs.so:$W/not/old.so:$W/not/broken.so" PION_FFMPEG_TEST_OPENH264_COPY="$W/not/copy.so"
fi

# Fails when a program loads an FFmpeg library from outside `$2`.
only_from() {
  if [ "$OS" = Darwin ]; then
    otool -L "$1" | grep -E 'libav|libsw' | grep -v '@rpath/' && { echo "FAIL: a system FFmpeg" >&2; exit 1; }
    DYLD_PRINT_LIBRARIES=1 "$1" 2>&1 | grep -E '/lib(avutil|avcodec|avformat|avfilter|swscale|swresample)\.' | grep -vF "$2" && { echo "FAIL: loaded from elsewhere" >&2; exit 1; }
  else
    ldd "$1" | grep -E 'libav|libsw|not found' | grep -vF "=> $2" && { echo "FAIL: a library from elsewhere" >&2; exit 1; }
  fi
  return 0
}

SYSTEM=-ldl
[ "$OS" != Darwin ] || SYSTEM="-framework CoreFoundation -framework CoreVideo"
cc -std=c11 -O2 -Wall -Wextra -Werror -I"$L/include" "$PKG/native/pion_ffmpeg.c" "$PKG/native/pion_ffmpeg_test.c" \
  -L"$L/lib" -Wl,-rpath,"$L/lib" -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil -lm -lpthread $SYSTEM -o "$W/ctest"
only_from "$W/ctest" "$L/lib/"
"$W/ctest"
cc -std=c11 -O2 -Wall -Wextra -Werror -I"$L/include" "$PKG/native/pion_ffmpeg.c" "$PKG/native/pion_ffmpeg_version_test.c" \
  -L"$L/lib" -Wl,-rpath,"$L/lib" -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil -lm -lpthread $SYSTEM -o "$W/versions"
"$W/versions"
cc -std=c11 -O2 -Wall -Wextra -Werror -I"$L/include" "$PKG/native/pion_ffmpeg.c" "$PKG/native/pion_ffmpeg_net_test.c" \
  -L"$L/lib" -Wl,-rpath,"$L/lib" -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil -lm -lpthread $SYSTEM -o "$W/net"
"$W/net"
echo "ok C tests"

if [ "$OS" = Linux ]; then
  # Cards and drivers of NVIDIA that will not do, each played by three libraries.
  mkdir "$W/driver"
  for lib in cuda nvcuvid nvidia-encode; do
    cc -std=c11 -O2 -Wall -Wextra -Werror -shared -fPIC "-Wl,-soname,lib$lib.so.1" "$PKG/native/pion_ffmpeg_driver_fake.c" -o "$W/driver/lib$lib.so.1"
  done
  cc -std=c11 -O2 -Wall -Wextra -Werror -I"$L/include" "$PKG/native/pion_ffmpeg.c" "$PKG/native/pion_ffmpeg_driver_test.c" \
    -L"$L/lib" -Wl,-rpath,"$L/lib" -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil -lm -lpthread $SYSTEM -o "$W/nvidia"
  "$W/nvidia" "$W/driver"

  # Pictures reach a VAAPI device through an old libva (before 2.21: no vaMapBuffer2) and a new one.
  cc -std=c11 -O2 -Wall -Wextra -Werror -I"$L/include" "$PKG/bundled/mock/vaapi_test.c" \
    -L"$L/lib" -Wl,-rpath,"$L/lib" -Wl,-rpath-link,"$L/lib" -lavutil -o "$W/vaapi_test"
  for mode in OLD WITH_MAP_BUFFER2; do
    mkdir "$W/$mode"
    cc -std=c11 -O2 -Wall -Wextra -Werror -shared -fPIC -D"$mode" "$PKG/bundled/mock/libva.c" -o "$W/$mode/libva.so.2"
    cp "$W/$mode/libva.so.2" "$W/$mode/libva-drm.so.2"
    LD_LIBRARY_PATH="$W/$mode" "$W/vaapi_test" || { echo "FAIL: VAAPI with the mock libva $mode" >&2; exit 1; }
  done
  echo "ok VAAPI upload and download with a mock libva"
fi

# The package's own tests on a copy that names the bundled libraries as a consumer would.
cp -R "$PKG" "$W/ffmpeg"
rm -rf "$W/ffmpeg/e2e"
awk -v lib="$L" '
  /^\[link\.(linux|macos)\]/ { print; print "search_paths = [\"" lib "/lib\"]"; print "rpaths = [\"" lib "/lib\"]"; next }
  /^search_paths/ { next }
  /^\[prebuilt\./ { exit } # the tables are the last thing in there
  /^cc_flags/ { print "cc_flags = [\"-I" lib "/include\"]"; next }
  { print }' "$PKG/pion.toml" >"$W/ffmpeg/pion.toml"
"$PIONC" test "$W/ffmpeg"
echo "ok Pion tests"

if [ "$OS" = Darwin ]; then
  # Another dependency that looks into Homebrew's directory, where there may be an FFmpeg too.
  mkdir -p "$W/both/src"
  cat >"$W/both/pion.toml" <<EOF
[package]
name = "both"
version = "0.1.0"
[dependencies]
zstd = { path = "$PKG/../zstd" }
ffmpeg = { path = "$PKG" }
[link.macos]
search_paths = ["$L/lib"]
rpaths = ["$L/lib"]
[link.dep.ffmpeg]
prebuilt = "none"
cc_flags = ["-I$L/include"]
EOF
  cat >"$W/both/src/main.pion" <<'EOF'
import "ffmpeg"
import "zstd"

pub fn main(world : World) -> Unit {
  io_println(world, "FFmpeg " + ffmpeg::version() + ", zstd " + zstd::version())
}
EOF
  "$PIONC" build --release "$W/both" -o "$W/both/app"
  otool -L "$W/both/app" | grep -E 'libav|libsw'
  [ "$(otool -L "$W/both/app" | grep -cE '@rpath/lib(av|sw)')" = 6 ] || { echo "FAIL: not the six bundled libraries" >&2; exit 1; }
  only_from "$W/both/app" "$L/lib/"
  "$W/both/app"
  brew=no
  for f in /opt/homebrew/lib/libavcodec.dylib /usr/local/lib/libavcodec.dylib; do [ ! -e "$f" ] || brew=yes; done
  echo "ok beside zstd (Homebrew's FFmpeg installed: $brew)" # without it this proves little
fi

mkdir -p "$E2E/dist/lib"
"$PIONC" build --release "$E2E" -o "$E2E/dist/app"
if [ "$OS" = Darwin ]; then
  for f in "$L"/lib/*.dylib; do [ -L "$f" ] || cp "$f" "$E2E/dist/lib/"; done
  # Away from the package: nothing but what is beside the program can be found.
  mv "$E2E/dist" "$W/dist"
  rm -rf "$L"
  cd "$W"
  only_from "$W/dist/app" "$W/dist/lib/"
  "$W/dist/app"
  ls -l in.mp4 out.mkv
  [ -z "${KEEP:-}" ] || cp out.mkv "$KEEP"
else
  cp "$L"/lib/*.so.* "$E2E/dist/lib/"
  podman run --rm --network none -e PION_FFMPEG_TEST_LICENSE -v "$E2E/dist:/app" -w /tmp "$IMAGE" sh -c '
    (. /etc/os-release; echo "$PRETTY_NAME")
    ls /usr/lib/*/libav* 2>/dev/null && { echo "FAIL: FFmpeg is installed" >&2; exit 1; }
    ldd /app/app
    ldd /app/app | grep -E "libav|libsw|not found" | grep -v "=> /app/lib/" && { echo "FAIL: a library from elsewhere" >&2; exit 1; }
    /app/app && ls -l in.mp4 out.mkv'
fi
echo "ok example"
