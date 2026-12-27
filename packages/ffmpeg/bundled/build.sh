#!/bin/sh
# Builds the FFmpeg libraries this package can bring along: shared, no devices or programs, and all but `full-gpl`
# LGPL 2.1 or later. They reach the network only when a program asks for an address (`open_url`).
#   sh build.sh <target> <full|slim|slim-av1|full-text|slim-text|slim-text-av1|full-gpl> <out-dir>
# `-text`: also draws text and subtitles (`drawtext`, `subtitles`, `ass`), with FreeType and libass.
# `full-gpl`: `full-text` with x264, x265 and the filters of FFmpeg that are GPL. Whoever ships it ships a GPL program.
# `-av1`: also encodes AV1 (`libsvtav1`), with SVT-AV1, as `full` always does. All of them decode it.
# Targets: linux-x86_64, linux-arm64, windows-x86_64 (in the container of Containerfile), macos-arm64,
# macos-x86_64, ios-arm64, ios-simulator-arm64 (on a Mac), android-arm64 (ANDROID_NDK: an NDK r27 or
# later). Sources are pinned by SHA-256 in sources.tsv.
# FFMPEG_SOURCES: a directory that keeps the downloaded archives. JOBS: parallel compiles.
set -eu
umask 022
TARGET=${1:?target} NAME=${2:?flavour} OUT=${3:?output directory}
REST=${NAME%-av1} TEXT="" AV1="" GPL=""
[ "$REST" = "$NAME" ] || AV1=yes
FLAVOR=${REST%-text}
[ "$FLAVOR" = "$REST" ] || TEXT=yes
[ "$NAME" != full-gpl ] || FLAVOR=full TEXT=yes GPL=yes
case "$FLAVOR$AV1" in full) AV1=yes ;; slim|slimyes) ;; *) echo "full, slim or slim-av1, with text full-text, slim-text or slim-text-av1, or full-gpl, not $NAME" >&2; exit 2 ;; esac
case "$GPL$TARGET" in yesios*|yesandroid*) echo "full-gpl is for Linux, Windows and macOS" >&2; exit 2 ;; esac
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
WORK="$OUT/work"
rm -rf "$WORK" "$OUT/pkg"
mkdir -p "$WORK/src" "$WORK/deps/include" "$WORK/deps/lib/pkgconfig" "$OUT/pkg"
DL=${FFMPEG_SOURCES:-$OUT/sources}
mkdir -p "$DL"
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN)}
export LC_ALL=C TZ=UTC SOURCE_DATE_EPOCH=1795824000

CROSS="" FROM="" HOST_CC="" CFLAGS_OS="" LDFLAGS_OS="" FF_OS="" HW_ENCODERS="" SO=so
# NVIDIA's cards, from headers alone: FFmpeg opens what they speak of, the driver's libraries, when it is asked for.
# Of the filters for them there is only the one that `transcode` uses (`CARD_FILTERS`).
NVIDIA="--enable-ffnvcodec --enable-cuda --enable-cuda-llvm --enable-nvenc --enable-nvdec" CARD_FILTERS=""
case "$TARGET" in
  *-x86_64) ARCH=x86_64 ;;
  *-arm64) ARCH=aarch64 ;;
esac
OS=${TARGET%-*}
case "$TARGET" in
  linux-x86_64) HOST=x86_64-linux-gnu VPX=x86_64-linux-gcc ;;
  linux-arm64) CROSS=aarch64-linux-gnu- HOST=aarch64-linux-gnu VPX=arm64-linux-gcc ;;
  windows-x86_64) CROSS=x86_64-w64-mingw32- HOST=x86_64-w64-mingw32 VPX=x86_64-win64-gcc ;;
  macos-arm64) HOST=aarch64-apple-darwin VPX=arm64-darwin20-gcc ;;
  # Said where it is built as well, or `configure` tries what it compiled, which hangs on an Apple chip without Rosetta.
  macos-x86_64) HOST=x86_64-apple-darwin FROM=--build=aarch64-apple-darwin VPX=x86_64-darwin20-gcc ;;
  # libvpx's own Apple targets choose the SDK themselves; its C and intrinsics need no more than the compiler.
  ios-arm64|ios-simulator-arm64) HOST=aarch64-apple-darwin VPX=arm64-linux-gcc ;;
  android-arm64) HOST=aarch64-linux-android VPX=arm64-android-gcc ;;
  *) echo "unknown target $TARGET" >&2; exit 2 ;;
esac
CC="${CROSS}gcc" CXX="${CROSS}g++" AR="${CROSS}ar" RANLIB="${CROSS}ranlib" STRIP="${CROSS}strip" NM="${CROSS}nm"
case "$OS" in
  linux)
    FF_OS="--target-os=linux --enable-pthreads --enable-vaapi $NVIDIA --enable-libopenh264 --disable-decoder=libopenh264"
    HW_ENCODERS="h264_vaapi hevc_vaapi h264_nvenc hevc_nvenc av1_nvenc libopenh264" CARD_FILTERS=scale_cuda ;;
  windows)
    CC="${CROSS}gcc-win32" CXX="${CROSS}g++-win32" SO=dll
    CFLAGS_OS="-D_FORTIFY_SOURCE=0" # MinGW keeps the checked memcpy in a DLL of its own; opus asks for it
    LDFLAGS_OS="-static-libgcc"
    FF_OS="--target-os=mingw32 --cross-prefix=$CROSS --enable-w32threads --enable-mediafoundation --enable-d3d11va --enable-dxva2 $NVIDIA --enable-schannel --enable-libopenh264 --disable-decoder=libopenh264"
    HW_ENCODERS="h264_mf hevc_mf h264_nvenc hevc_nvenc av1_nvenc libopenh264" CARD_FILTERS=scale_cuda ;;
  macos)
    apple=arm64
    [ "$ARCH" = aarch64 ] || apple=x86_64
    CFLAGS_OS="-arch $apple -mmacosx-version-min=11.0"
    CC=clang CXX=clang++ SO=dylib LDFLAGS_OS="$CFLAGS_OS -Wl,-rpath,@loader_path"
    FF_OS="--target-os=darwin --enable-pthreads --enable-videotoolbox --enable-audiotoolbox --enable-securetransport --install-name-dir=@rpath"
    HW_ENCODERS="h264_videotoolbox hevc_videotoolbox" ;;
  ios|ios-simulator)
    sdk=iphoneos triple=arm64-apple-ios16.0
    [ "$OS" = ios ] || sdk=iphonesimulator triple=$triple-simulator
    CC="xcrun --sdk $sdk clang -target $triple" CXX="xcrun --sdk $sdk clang++ -target $triple"
    HOST_CC="xcrun --sdk macosx clang" SO=dylib
    LDFLAGS_OS="-Wl,-rpath,@loader_path/.. -Wl,-headerpad_max_install_names"
    FF_OS="--target-os=darwin --enable-pthreads --enable-videotoolbox --enable-audiotoolbox --enable-securetransport --install-name-dir=@rpath"
    HW_ENCODERS="h264_videotoolbox hevc_videotoolbox" ;;
  android)
    # By name, not by path: FFmpeg records its configure line in the libraries.
    PATH="$(echo "${ANDROID_NDK:?}"/toolchains/llvm/prebuilt/*/bin):$PATH"
    CC=aarch64-linux-android24-clang CXX=aarch64-linux-android24-clang++
    AR=llvm-ar RANLIB=llvm-ranlib STRIP=llvm-strip NM=llvm-nm HOST_CC=cc
    LDFLAGS_OS="-Wl,-z,max-page-size=16384"
    FF_OS="--target-os=android --enable-pthreads --enable-jni --enable-mediacodec"
    HW_ENCODERS="h264_mediacodec hevc_mediacodec" ;;
esac
export CC CXX AR RANLIB STRIP NM
READELF="${CROSS}readelf"
[ "$OS" != android ] || READELF=llvm-readelf
PIC=-fPIC
[ "$OS" != windows ] || PIC=""
# No build directory in the libraries, wherever they are built.
export CFLAGS="-O2 $PIC -fvisibility=hidden -ffile-prefix-map=$WORK=. $CFLAGS_OS" LDFLAGS="$LDFLAGS_OS"
CROSSING=yes
[ "$TARGET" != linux-x86_64 ] || CROSSING=""
D="$WORK/deps"
export PKG_CONFIG_LIBDIR="$D/lib/pkgconfig" PKG_CONFIG_PATH=

sha() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1; }
row() { grep "^$1	" "$HERE/sources.tsv"; }
# Prints the directory a source was unpacked to.
source_of() {
  version=$(row "$1" | cut -f 2) want=$(row "$1" | cut -f 3) url=$(row "$1" | cut -f 4)
  file="$DL/$1-$version.archive"
  [ -f "$file" ] || { curl -fsSL --retry 3 -o "$file.part" "$url" && mv "$file.part" "$file"; }
  got=$(sha "$file")
  [ "$got" = "$want" ] || { echo "$file: SHA-256 $got, expected $want" >&2; exit 1; }
  mkdir -p "$WORK/src/$1"
  tar xf "$file" -C "$WORK/src/$1" --strip-components=1
  echo "$WORK/src/$1"
}
step() { # name command...: quiet unless it fails
  name=$1; shift
  # Not `if ! "$@"`: the shell ignores `set -e` inside a condition.
  set +e
  (set -e; "$@") >"$WORK/$name.log" 2>&1
  rc=$?
  set -e
  if [ "$rc" -ne 0 ]; then tail -40 "$WORK/$name.log" >&2; echo "FAIL $name" >&2; exit 1; fi
  echo "done $name"
}
pc() { # name version libs [flags]
  printf 'Name: %s\nDescription: %s\nVersion: %s\nCflags: -I%s/include %s\nLibs: -L%s/lib %s\n' \
    "$1" "$1" "$2" "$D" "${4:-}" "$D" "$3" >"$D/lib/pkgconfig/$1.pc"
}

build_zlib() {
  s=$(source_of zlib); cd "$s"
  # Its configure looks at the machine it runs on; the few files need none of it.
  for f in adler32 crc32 deflate inflate inftrees inffast trees zutil compress uncompr; do
    $CC $CFLAGS -D_LARGEFILE64_SOURCE=1 -DHAVE_HIDDEN -c "$f.c" -o "$f.o"
  done
  "$AR" rcs libz.a adler32.o crc32.o deflate.o inflate.o inftrees.o inffast.o trees.o zutil.o compress.o uncompr.o
  cp zlib.h zconf.h "$D/include/"; cp libz.a "$D/lib/"
  pc zlib 1.3.2 -lz
}
build_dav1d() {
  s=$(source_of dav1d); mkdir -p "$WORK/dav1d"; cd "$WORK/dav1d"
  {
    echo "[binaries]"
    echo "c = ['$(echo "$CC" | sed "s/ /', '/g")']"; echo "ar = '$AR'"; echo "strip = '$STRIP'"
    echo "[host_machine]"
    system=$OS
    case "$OS" in macos|ios*) system=darwin ;; esac
    echo "system = '$system'"; echo "cpu_family = '$ARCH'"; echo "cpu = '$ARCH'"; echo "endian = 'little'"
  } >cross.ini
  meson setup --cross-file cross.ini --buildtype release --default-library static --prefix "$D" --libdir lib \
    -Denable_tools=false -Denable_tests=false build "$s"
  ninja -C build -j "$JOBS" install
}
# in_source <file> <sed expression>: changes a line of a source, which has to be there.
in_source() {
  sed "$2" "$1" >"$1.new"
  ! cmp -s "$1" "$1.new" || { echo "$1: nothing there for $2" >&2; exit 1; }
  mv "$1.new" "$1"
}

build_svtav1() {
  s=$(source_of svtav1)
  # Two buffers of 4.3.0 are too small. It writes the header of a picture before it looks whether there is room, which a
  # small picture has not; and with AVX2 it reads 8 bytes behind the pixels where the width leaves 24 of 32 (854 x 480 too).
  in_source "$s/Source/Lib/Codec/pcs.c" 's|return picture_width \* picture_height \* 3 / 2 / 4;|return picture_width * picture_height * 3 / 2 / 4 + 1024;|'
  in_source "$s/Source/Lib/Codec/pic_buffer_desc.c" 's|EB_MALLOC_ALIGNED_ARRAY(pic_buf->buffer_alloc, alloc_sz);|EB_MALLOC_ALIGNED_ARRAY(pic_buf->buffer_alloc, alloc_sz + 32);|'
  mkdir -p "$WORK/svtav1"; cd "$WORK/svtav1"
  system=Linux
  case "$OS" in windows) system=Windows ;; macos|ios*) system=Darwin ;; esac
  sdk_of=""
  case "$OS" in ios*) sdk_of="-DCMAKE_OSX_SYSROOT=$(xcrun --sdk "$sdk" --show-sdk-path)" ;; esac
  # LOG_QUIET: it would write to the program's stderr, past FFmpeg's log.
  # The compilers come from the environment, with their words for the target; assembly for ARM goes through the C compiler.
  # CMake tries the C++ compiler too, though nothing here is C++: without the flags of the target that fails for an Intel Mac.
  ASM="$CC" CXXFLAGS="$CFLAGS" cmake "$s" -DCMAKE_SYSTEM_NAME="$system" -DCMAKE_SYSTEM_PROCESSOR="$ARCH" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_AR="$(command -v "$AR")" -DCMAKE_RANLIB="$(command -v "$RANLIB")" -DCMAKE_INSTALL_PREFIX="$D" -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_APPS=OFF -DBUILD_TESTING=OFF -DEXCLUDE_HASH=ON -DLOG_QUIET=ON -DSVT_AV1_LTO=OFF $sdk_of
  make -j"$JOBS" install
}
build_opus() {
  s=$(source_of opus); mkdir -p "$WORK/opus"; cd "$WORK/opus"
  set -- --host="$HOST" $FROM --prefix="$D" --disable-shared --disable-doc --disable-extra-programs
  "$s/configure" "$@"
  make -j"$JOBS" install
}
build_lame() {
  s=$(source_of lame); mkdir -p "$WORK/lame"; cd "$WORK/lame"
  "$s/configure" --host="$HOST" $FROM --prefix="$D" --disable-shared --disable-frontend --disable-decoder
  make -j"$JOBS" install
}
build_libvpx() {
  s=$(source_of libvpx); mkdir -p "$WORK/libvpx"; cd "$WORK/libvpx"
  if [ "$ARCH" = x86_64 ]; then export AS=nasm; else export AS="$CC"; fi
  if [ "$OS" = windows ]; then
    # With MinGW's pthread.h it would need libwinpthread-1.dll; without one it uses the system's threads.
    mkdir no-pthread; echo '#error not used' >no-pthread/pthread.h
    v="-I$PWD/no-pthread -D_WIN32_WINNT=0x0601 -include errno.h" # its wrapper needs EBUSY and does not ask for it
    CFLAGS="$CFLAGS $v" CXXFLAGS="${CXXFLAGS:-} $v"
    export CFLAGS CXXFLAGS
  fi
  LD="$CC" CROSS="$CROSS" "$s/configure" --target="$VPX" --prefix=/deps --enable-pic --disable-examples --disable-tools \
    --disable-docs --disable-unit-tests --enable-vp9-highbitdepth --enable-runtime-cpu-detect
  make -j"$JOBS" DIST_DIR="$D" install # its configure line, which it records, names no directory of this machine
  sed "s,^prefix=.*,prefix=$D," "$D/lib/pkgconfig/vpx.pc" >"$WORK/vpx.pc"
  cp "$WORK/vpx.pc" "$D/lib/pkgconfig/vpx.pc"
}
# FreeType, HarfBuzz, FriBidi and libunibreak are a few files each: compiled here, as zlib is, since their own
# build systems need newer tools than the container has or look at the machine they run on.
build_freetype() {
  s=$(source_of freetype); cd "$s"
  mkdir obj
  # TrueType and OpenType fonts, .woff too; none of the old formats. Without PNG there is no colour emoji.
  for m in "Module_Class, autofit_module" "Driver_ClassRec, tt_driver" "Driver_ClassRec, cff_driver" \
    "Module_Class, psaux_module" "Module_Class, psnames_module" "Module_Class, pshinter_module" "Module_Class, sfnt_module" \
    "Renderer_Class, ft_smooth_renderer" "Renderer_Class, ft_raster1_renderer"; do
    echo "FT_USE_MODULE( FT_$m""_class )"
  done >obj/modules.h
  for f in base/ftbase base/ftinit base/ftsystem base/ftdebug base/ftbbox base/ftbitmap base/ftglyph base/ftmm base/ftstroke \
    base/ftsynth base/fttype1 autofit/autofit truetype/truetype cff/cff psaux/psaux psnames/psnames pshinter/pshinter \
    sfnt/sfnt smooth/smooth raster/raster gzip/ftgzip; do
    $CC $CFLAGS -DFT2_BUILD_LIBRARY -DFT_CONFIG_OPTION_SYSTEM_ZLIB -DFT_CONFIG_MODULES_H='"modules.h"' \
      -Iobj -Iinclude -I"$D/include" -c "src/$f.c" -o "obj/$(basename "$f").o"
  done
  "$AR" rcs "$D/lib/libfreetype.a" obj/*.o
  cp -R include/ft2build.h include/freetype "$D/include/"
  pc freetype2 26.7.20 "-lfreetype -lz"
}
build_harfbuzz() {
  s=$(source_of harfbuzz); cd "$s"
  threads=-DHAVE_PTHREAD
  [ "$OS" != windows ] || threads=""
  # No C++ runtime: the libraries here need none.
  $CXX $CFLAGS -std=c++11 -fno-exceptions -fno-rtti -fno-threadsafe-statics -DHAVE_FREETYPE $threads -I"$D/include" -Isrc \
    -c src/harfbuzz.cc -o harfbuzz.o
  "$AR" rcs "$D/lib/libharfbuzz.a" harfbuzz.o
  cp src/hb.h src/hb-*.h "$D/include/"
  pc harfbuzz 15.2.0 "-lharfbuzz -lfreetype -lz -lm"
}
build_fribidi() {
  s=$(source_of fribidi); cd "$s/lib"
  sed -e 's/@PACKAGE@/fribidi/' -e 's/@PACKAGE_NAME@/GNU FriBidi/' -e 's/@PACKAGE_BUGREPORT@//' -e 's/@FRIBIDI_VERSION@/1.0.18/' \
    -e 's/@FRIBIDI_MAJOR_VERSION@/1/' -e 's/@FRIBIDI_MINOR_VERSION@/0/' -e 's/@FRIBIDI_MICRO_VERSION@/18/' \
    -e 's/@FRIBIDI_INTERFACE_VERSION@/4/' -e 's/@SIZEOF_INT@/4/' -e 's/^@FRIBIDI_MSVC.*//' fribidi-config.h.in >fribidi-config.h
  for f in *.c; do
    $CC $CFLAGS -DHAVE_STDLIB_H -DHAVE_STRING_H -DHAVE_STRINGIZE -DFRIBIDI_LIB_STATIC -I. -c "$f" -o "${f%.c}.o"
  done
  "$AR" rcs "$D/lib/libfribidi.a" *.o
  cp fribidi*.h "$D/include/"
  pc fribidi 1.0.18 -lfribidi -DFRIBIDI_LIB_STATIC
}
build_libunibreak() { # where a line may end in Chinese or Japanese, which have no spaces
  s=$(source_of libunibreak); cd "$s/src"
  for f in unibreakbase unibreakdef linebreak linebreakdata linebreakdef eastasianwidthdef emojidef graphemebreak wordbreak; do
    $CC $CFLAGS -c "$f.c" -o "$f.o"
  done
  "$AR" rcs "$D/lib/libunibreak.a" *.o
  cp unibreakbase.h unibreakdef.h linebreak.h linebreakdef.h graphemebreak.h wordbreak.h "$D/include/"
  pc libunibreak 8.0.1 -lunibreak
}
build_fontconfig() { # its headers: the library is the system's, when it has one (shims/fontconfig.c)
  s=$(source_of fontconfig)
  mkdir -p "$D/include/fontconfig"
  cp "$s/fontconfig/fontconfig.h" "$s/fontconfig/fcfreetype.h" "$D/include/fontconfig/"
  $CC $CFLAGS -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$D/include" -c "$HERE/shims/fontconfig.c" -o "$WORK/fontconfig.o"
  "$AR" rcs "$D/lib/libpionfontconfig.a" "$WORK/fontconfig.o"
  pc fontconfig 2.15.0 "-lpionfontconfig -ldl -lpthread"
}
build_libass() {
  s=$(source_of libass); mkdir -p "$WORK/libass"; cd "$WORK/libass"
  # Which font stands in for one that is not there, cannot be drawn or lacks a character.
  patch -s -F 0 -p 1 -d "$s" <"$HERE/libass.patch"
  # Fonts come from the system on Windows, Apple's and Linux; on Android from the folder the program names.
  # Text is UTF-8 when it gets here, so nothing needs iconv, which on Apple's systems is a library of its own.
  fonts=--disable-fontconfig
  [ "$OS" != linux ] || fonts=--enable-fontconfig
  ac_cv_header_iconv_h=no "$s/configure" --host="$HOST" $FROM --prefix="$D" --disable-shared --enable-static --with-pic $fonts \
    --disable-require-system-font-provider --enable-libunibreak PKG_CONFIG="pkg-config --static"
  make -j"$JOBS" install
  if [ "$OS" = linux ]; then
    $CC $CFLAGS -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -I. -I"$s/libass" -I"$D/include" -c "$HERE/shims/ass_folders.c" -o ass_folders.o
    "$AR" rcs "$D/lib/libass.a" ass_folders.o
  fi
}
build_text() {
  for d in freetype harfbuzz fribidi libunibreak; do "build_$d"; done
  [ "$OS" != linux ] || build_fontconfig
  build_libass
}
build_vaapi() {
  s=$(source_of libva)
  mkdir -p "$D/include/va"
  cp "$s"/va/va*.h "$s"/va/drm/va_drm.h "$D/include/va/"
  sed -e 's/@VA_API_MAJOR_VERSION@/1/' -e 's/@VA_API_MINOR_VERSION@/24/' -e 's/@VA_API_MICRO_VERSION@/0/' \
    -e 's/@VA_API_VERSION@/1.24.0/' "$s/va/va_version.h.in" >"$D/include/va/va_version.h"
  $CC $CFLAGS -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$D/include" -c "$HERE/shims/va.c" -o "$WORK/va.o"
  "$AR" rcs "$D/lib/libpionva.a" "$WORK/va.o"
  pc libva 1.24.0 "-lpionva -ldl -lpthread"
  pc libva-drm 1.24.0 "-lpionva -ldl -lpthread"
}
build_ffnvcodec() {
  s=$(source_of ffnvcodec)
  mkdir -p "$D/include/ffnvcodec"
  cp "$s"/include/ffnvcodec/*.h "$D/include/ffnvcodec/"
  pc ffnvcodec "$(row ffnvcodec | cut -f 2)" ""
}
build_openh264() { # the H.264 encoder where the system may have none
  s=$(source_of openh264); mkdir -p "$WORK/openh264"
  system=$OS more="-fno-exceptions -fno-rtti -fno-threadsafe-statics -fcheck-new" arch=$ARCH
  [ "$OS" != windows ] || system=mingw_nt
  [ "$ARCH" != aarch64 ] || arch=arm64
  # Other names on Linux, where a program may load Cisco's own (shims/openh264.c).
  names=""
  [ "$OS" != linux ] || names="-DWelsCreateSVCEncoder=pion_built_in_create -DWelsDestroySVCEncoder=pion_built_in_destroy -DWelsGetCodecVersionEx=pion_built_in_version -DWelsGetCodecVersion=pion_built_in_get"
  # Its Makefile adds to CFLAGS and CXXFLAGS of the environment, and takes the rest from the command line.
  (cd "$WORK/openh264" && CFLAGS="$CFLAGS $names" CXXFLAGS="$more" make -f "$s/Makefile" -j"$JOBS" OS="$system" ARCH="$arch" \
    CC="$CC" CXX="$CXX" AR="$AR" CFLAGS_OPT=-O3 USE_STACK_PROTECTOR=No libopenh264.a)
  mkdir -p "$D/include/wels"
  cp "$s"/codec/api/wels/*.h "$D/include/wels/"
  cp "$WORK/openh264/libopenh264.a" "$D/lib/"
  $CXX $CFLAGS -std=c++14 $more -Wall -Wextra -Werror -c "$HERE/shims/openh264_cxx.cpp" -o "$WORK/openh264_cxx.o"
  "$AR" rcs "$D/lib/libpioncxx.a" "$WORK/openh264_cxx.o"
  shim="" system_libs=""
  if [ "$OS" = linux ]; then
    $CC $CFLAGS -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$D/include" -c "$HERE/shims/openh264.c" -o "$WORK/openh264.o"
    "$AR" rcs "$D/lib/libpionopenh264.a" "$WORK/openh264.o"
    shim=-lpionopenh264 system_libs="-ldl -lpthread -lm"
  fi
  pc openh264 2.7.0 "$shim -lopenh264 -lpioncxx $system_libs"
}
build_x264() { # pictures of 8 and 10 bits in one library
  s=$(source_of x264); mkdir -p "$WORK/x264"; cd "$WORK/x264"
  windres=""
  [ "$OS" != windows ] || windres="--cross-prefix=$CROSS"
  "$s/configure" --host="$HOST" $windres --prefix="$D" --enable-static --enable-pic --disable-cli --disable-opencl
  make -j"$JOBS" install
}
build_x265() { # 8 bits, and 10 in a library of its own that the first one asks
  # Its cmake looks for the version in the archive only when there is a git, or told that it is one (GIT_ARCHETYPE).
  s=$(source_of x265)
  system=Linux here="-DENABLE_PIC=ON" flags=$CFLAGS
  case "$TARGET" in
    windows-*) system=Windows here="-DENABLE_PIC=OFF" ;;
    macos-*) system=Darwin ;;
    linux-*) flags="$flags -U__FAST_MATH__" ;; # or glibc's math.h hands out functions of libmvec.so.1
  esac
  [ "$TARGET" != linux-arm64 ] || here="$here -DENABLE_SVE2=OFF" # GCC 10 does not know armv9-a
  for bits in 10 8; do
    case $bits in 10) more="-DHIGH_BIT_DEPTH=ON -DEXPORT_C_API=OFF" ;; *) more="-DLINKED_10BIT=ON -DEXTRA_LIB=x265_main10" ;; esac
    mkdir -p "$WORK/x265-$bits"; cd "$WORK/x265-$bits"
    ASM="$CC" CXXFLAGS="$flags" cmake "$s/source" -DCMAKE_SYSTEM_NAME="$system" -DCMAKE_SYSTEM_PROCESSOR="$ARCH" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_AR="$(command -v "$AR")" -DCMAKE_RANLIB="$(command -v "$RANLIB")" -DCMAKE_INSTALL_PREFIX="$D" \
      -DENABLE_SHARED=OFF -DENABLE_CLI=OFF -DENABLE_LIBNUMA=OFF -DENABLE_ASSEMBLY=ON -DGIT_ARCHETYPE=1 $here $more
    make -j"$JOBS"
  done
  cp "$WORK/x265-10/libx265.a" "$D/lib/libx265_main10.a"
  make install
  # It is C++. Macs have the runtime; elsewhere it goes into the library, so that no system has to have one.
  runtime="-l:libstdc++.a -lm"
  case "$OS" in macos) runtime=-lc++ ;; linux) runtime="$runtime -lpthread -ldl" ;; esac
  pc x265 4.2 "-lx265 -lx265_main10 $runtime"
}

# What `slim` keeps, beside what these select. RTMP and RTMPS need the FLV muxer and demuxer even for H.264 and AAC.
SLIM_DECODERS="h264 hevc vp8 vp9 av1 libdav1d mpeg4 mpeg2video ffv1 mjpeg png gif webp bmp aac mp3 mp2 opus vorbis flac alac ac3 pcm_s16le pcm_s16be pcm_s24le pcm_s32le pcm_f32le pcm_u8 pcm_alaw pcm_mulaw subrip ass webvtt movtext pgssub dvdsub dvbsub ccaption rawvideo flv"
SLIM_ENCODERS="mpeg4 mpeg2video ffv1 mjpeg png gif aac mp2 flac pcm_s16le pcm_s24le pcm_f32le subrip ass webvtt movtext rawvideo flv"
# The last two are for the tests, which make their own files.
SLIM_ENCODERS="$SLIM_ENCODERS dvdsub dvbsub"
SLIM_MUXERS="mp4 mov ipod tgp matroska matroska_audio webm mpegts mp3 wav flac ogg opus gif image2 adts avi null srt ass webvtt h264 hevc rawvideo pcm_s16le dash segment flv"
SLIM_DEMUXERS="mov matroska mpegts mp3 wav flac ogg gif image2 image2pipe image_png_pipe image_jpeg_pipe image_webp_pipe image_bmp_pipe aac avi concat hls srt ass webvtt sup vobsub h264 hevc rawvideo pcm_s16le pcm_s24le pcm_f32le pcm_u8 flv"
SLIM_PROTOCOLS="file http https tls tcp udp rtp rtmp rtmps crypto"
SLIM_FILTERS="buffer buffersink abuffer abuffersink scale format fps crop pad overlay rotate transpose hflip vflip setpts asetpts trim atrim fade afade setsar setdar colorbalance colorchannelmixer hue lut3d unsharp gblur drawbox concat split asplit null anull aformat aresample volume amix atempo loudnorm highpass lowpass equalizer acompressor alimiter xfade acrossfade thumbnail tile yadif bwdif palettegen paletteuse chromakey colorkey alphamerge color testsrc testsrc2 sine anullsrc hwupload hwdownload curves lut lut1d hstack vstack xstack negate normalize mix amerge pan channelmap adelay apad tpad zoompan loop aloop select aselect settb asettb copy acopy anullsink nullsink interleave ainterleave metadata ametadata psnr movie amovie arnndn exposure colortemperature colorlevels vibrance selectivecolor vignette dynaudnorm silencedetect tonemap"
# Refused by the package whatever their options, as `hls` is behind `movie`; there so that its refusals are
# tested on a slim build too.
SLIM_FILTERS="$SLIM_FILTERS sendcmd asendcmd cue acue realtime arealtime removelogo"
# And four muxers for the tests: `hls`, which is refused as an output, `framemd5`, which lists the packets of
# a file, and `nut`, which can say times no other container can; `mpeg2vob` for a DVD's subtitles.
SLIM_MUXERS="$SLIM_MUXERS hls framemd5 nut mpeg2vob"
SLIM_DEMUXERS="$SLIM_DEMUXERS nut"

configure_ffmpeg() {
  s=$(source_of ffmpeg); mkdir -p "$WORK/ffmpeg"; cd "$WORK/ffmpeg"
  unwinder=""
  case "$GPL$OS" in yeslinux) unwinder=" -static-libgcc" ;; esac # what x265's C++ runtime asks of GCC's
  # With SecureTransport FFmpeg opens `ca_file` by the rules for what the server names, and those allow no file.
  case "$OS" in macos|ios*) in_source "$s/libavformat/tls_securetransport.c" 's|h->protocol_whitelist, h->protocol_blacklist|"file", NULL|' ;; esac
  # The driver compiles the whole of this program when the first film is scaled, and all of its 624 parts take it 10 s beside a
  # Tesla T4. What the bridge asks for stays: `bicubic`, to the format the pictures have or to NV12.
  [ -z "$CARD_FILTERS" ] || in_source "$s/libavfilter/vf_scale_cuda.cu" '/^NEAREST_KERNELS/d;/^BILINEAR_KERNELS/d;/^LANCZOS_KERNELS/d;/^[A-Z]*_KERNELS_RGB(/d;/_KERNELS(semiplanar8)/!s/^\([A-Z]*\)_KERNELS(\(.*\))$/\1_KERNEL_RAW(\2_\2)/'
  set -- --prefix=/ffmpeg --libdir=/ffmpeg/lib --shlibdir=/ffmpeg/lib --arch="$ARCH" \
    --cc="$CC" --cxx="$CXX" --ar="$AR" --ranlib="$RANLIB" --nm="$NM" --strip="$STRIP" \
    --enable-shared --disable-static --enable-pic --disable-debug --disable-autodetect \
    --disable-programs --disable-doc --enable-network --disable-avdevice \
    --pkg-config=pkg-config --pkg-config-flags=--static \
    --extra-cflags="-I../deps/include $CFLAGS_OS" --extra-ldflags="-L../deps/lib $LDFLAGS_OS$unwinder" \
    --enable-zlib --enable-libdav1d $FF_OS
  [ -z "$CROSSING" ] || set -- "$@" --enable-cross-compile
  [ -z "$HOST_CC" ] || set -- "$@" --host-cc="$HOST_CC"
  if [ "$FLAVOR" = full ]; then
    set -- "$@" --enable-libopus --enable-libmp3lame --enable-libvpx
    if [ -n "$CARD_FILTERS" ]; then
      for x in bilateral bwdif chromakey colorspace hwupload overlay pad thumbnail transpose yadif; do set -- "$@" --disable-filter="${x}_cuda"; done
    fi
  else
    set -- "$@" --disable-everything --enable-bsfs --enable-parsers --enable-hwaccels
    for x in $SLIM_DECODERS; do set -- "$@" --enable-decoder="$x"; done
    for x in $SLIM_ENCODERS $HW_ENCODERS; do set -- "$@" --enable-encoder="$x"; done
    for x in $SLIM_MUXERS; do set -- "$@" --enable-muxer="$x"; done
    for x in $SLIM_DEMUXERS; do set -- "$@" --enable-demuxer="$x"; done
    for x in $SLIM_PROTOCOLS; do set -- "$@" --enable-protocol="$x"; done
    for x in $SLIM_FILTERS $CARD_FILTERS; do set -- "$@" --enable-filter="$x"; done
    [ -z "$CARD_FILTERS" ] || set -- "$@" --disable-hwaccel=mpeg1_nvdec # it would bring a decoder of its own along
  fi
  if [ -n "$AV1" ]; then
    set -- "$@" --enable-libsvtav1
    [ "$FLAVOR" = full ] || set -- "$@" --enable-encoder=libsvtav1
  fi
  if [ -n "$TEXT" ]; then
    set -- "$@" --enable-libfreetype --enable-libharfbuzz --enable-libfribidi --enable-libass
    [ "$FLAVOR" = full ] || set -- "$@" --enable-filter=drawtext --enable-filter=subtitles --enable-filter=ass
  fi
  license="LGPL version 2.1 or later"
  if [ -n "$GPL" ]; then
    license="GPL version 2 or later"
    set -- "$@" --enable-gpl --enable-libx264 --enable-libx265
  fi
  env -u CFLAGS -u LDFLAGS ../src/ffmpeg/configure "$@"
  grep -q "^#define FFMPEG_LICENSE \"$license\"$" config.h || { echo "not $license" >&2; return 1; }
}
build_ffmpeg() {
  cd "$WORK/ffmpeg"
  # GNU ld records LD_RUN_PATH: the libraries find each other in their own directory.
  LD_RUN_PATH='$ORIGIN' make -j"$JOBS"
  make install DESTDIR="$WORK/stage"
}

step zlib build_zlib
pids=""
deps=dav1d
[ "$FLAVOR" = slim ] || deps="$deps opus lame libvpx"
case "$OS" in linux) deps="$deps vaapi ffnvcodec openh264" ;; windows) deps="$deps ffnvcodec openh264" ;; esac
[ -z "$TEXT" ] || deps="$deps text"
[ -z "$AV1" ] || deps="$deps svtav1"
[ -z "$GPL" ] || deps="$deps x264 x265"
for d in $deps; do (step "$d" "build_$d") & pids="$pids $!"; done
for p in $pids; do wait "$p"; done
step configure configure_ffmpeg
step ffmpeg build_ffmpeg

P="$OUT/pkg/ffmpeg-$TARGET-$NAME"
mkdir -p "$P/lib" "$P/licenses"
cp -R "$WORK/stage/ffmpeg/include" "$P/include"
# By this the package knows these builds: for what it says when something is missing, and so that a program never links
# them beside the system's (packages/ffmpeg/native/pion_ffmpeg_build.h).
printf '// Made by build.sh of packages/ffmpeg/bundled.\n#define PION_FFMPEG_BUILD "%s"\n' "$NAME" >"$P/include/pion_ffmpeg_bundled.h"
# One file per library, under the name programs load it by, and the plain name for the linker.
B="$WORK/stage/ffmpeg"
for lib in avutil swresample swscale avcodec avformat avfilter; do
  case "$OS" in
    windows)
      cp "$B/lib/$lib"-*.dll "$B/lib/lib$lib.dll.a" "$P/lib/"
      "$STRIP" --strip-unneeded "$P/lib/$lib"-*.dll
      # For MSVC. FFmpeg makes the same file, but names its members after the process that wrote it.
      def=$(echo "$WORK/ffmpeg/lib$lib/$lib"-*.def)
      "${CROSS}dlltool" -m i386:x86-64 -t "$lib" -d "$def" -l "$P/lib/$lib.lib" -D "$(basename "$def" .def).dll"
      # dlltool puts the time into the archive; pack its members again without it.
      mkdir -p "$WORK/implib/$lib"
      (cd "$WORK/implib/$lib" && "${CROSS}ar" x "$P/lib/$lib.lib" && members=$("${CROSS}ar" t "$P/lib/$lib.lib") &&
        rm "$P/lib/$lib.lib" && "${CROSS}ar" rcsD "$P/lib/$lib.lib" $members) ;;
    macos)
      real=$(readlink -f "$B/lib/lib$lib.dylib")
      name=$(otool -D "$real" | sed -n '$s,.*/,,p')
      cp "$real" "$P/lib/$name"
      strip -x "$P/lib/$name"
      codesign -f -s - "$P/lib/$name"
      ln -s "$name" "$P/lib/lib$lib.dylib" ;;
    ios*)
      # Apps embed frameworks, one library in each; the plain name beside them is for the linker.
      f="$P/lib/lib$lib.framework"
      mkdir -p "$f"
      cp "$(readlink -f "$B/lib/lib$lib.dylib")" "$f/lib$lib"
      strip -x "$f/lib$lib"
      install_name_tool -id "@rpath/lib$lib.framework/lib$lib" "$f/lib$lib"
      for dep in $(otool -L "$f/lib$lib" | sed -n '2,$s,.*@rpath/\(lib[a-z]*\.[0-9]*\.dylib\) .*,\1,p'); do
        install_name_tool -change "@rpath/$dep" "@rpath/${dep%%.*}.framework/${dep%%.*}" "$f/lib$lib"
      done
      platform=iPhoneOS
      [ "$OS" = ios ] || platform=iPhoneSimulator
      sed -e "s/@NAME@/lib$lib/g" -e "s/@VERSION@/$(row ffmpeg | cut -f 2)/g" -e "s/@PLATFORM@/$platform/" \
        "$HERE/framework.plist" >"$f/Info.plist"
      codesign -f -s - "$f"
      ln -s "lib$lib.framework/lib$lib" "$P/lib/lib$lib.dylib" ;;
    android)
      cp "$B/lib/lib$lib.so" "$P/lib/"
      "$STRIP" --strip-unneeded "$P/lib/lib$lib.so" ;;
    linux)
      real=$(readlink -f "$B/lib/lib$lib.so")
      name=$("$READELF" -d "$real" | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p')
      cp "$real" "$P/lib/$name"
      "$STRIP" --strip-unneeded "$P/lib/$name"
      "$READELF" -d "$P/lib/$name" | grep -q '\[$ORIGIN\]' || { echo "$name: no \$ORIGIN" >&2; exit 1; }
      ln -s "$name" "$P/lib/lib$lib.so" ;;
  esac
done
# What the libraries need beside each other has to be part of every such system.
needs() {
  case "$OS" in
    windows) "${CROSS}objdump" -p "$P"/lib/*.dll | sed -n 's/.*DLL Name: //p' | tr '[:upper:]' '[:lower:]' ;;
    macos) for f in "$P"/lib/*.dylib; do otool -L "$f" | sed -n '2,$s/^[[:space:]]*\([^ ]*\) .*/\1/p'; done ;;
    ios*) for f in "$P"/lib/*.framework/lib*; do otool -L "$f" | sed -n '2,$s/^[[:space:]]*\([^ ]*\) .*/\1/p'; done ;;
    *) for f in "$P"/lib/*.so*; do "$READELF" -d "$f" | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p'; done ;;
  esac
}
case "$OS" in
  windows) have='(kernel32|msvcrt|ole32|user32|gdi32|bcrypt|ws2_32|secur32|crypt32|ncrypt|advapi32|shell32|(av|sw)[a-z]*-[0-9]+)\.dll' ;;
  macos|ios*) have='/usr/lib/libSystem\.B\.dylib|/System/Library/Frameworks/[A-Za-z]+\.framework/.*|@rpath/lib(av|sw)[a-z]*\.[a-z0-9/.]*' ;;
  android) have='lib(c|m|dl|android|mediandk|(av|sw)[a-z]*)\.so' ;;
  linux) have='lib(c|m|dl|pthread)\.so\.6|lib(dl|pthread)\.so\.[02]|ld-linux-[a-z0-9-]+\.so\.[12]|lib(av|sw)[a-z]*\.so\.[0-9]+' ;;
esac
case "$GPL$OS" in yesmacos) have="$have|/usr/lib/libc\+\+\.1\.dylib" ;; esac
needs | LC_ALL=C sort -u >"$WORK/needs"
grep -q . "$WORK/needs" || { echo "FAIL: cannot read what the libraries need" >&2; exit 1; }
if grep -vxE "$have" "$WORK/needs" >&2; then echo "FAIL: the libraries need these, which not every such system has" >&2; exit 1; fi
if grep -rqF "$WORK" "$P/lib"; then echo "FAIL: a library names the build directory" >&2; exit 1; fi
S="$WORK/src"
# Some files have a notice of their own, which has to go along: what stands before their first directive.
with_notices() { # library, its licence, files
  l=$1; shift; cat "$S/$l/$1"; shift
  for f in "$@"; do
    printf '\n---- %s ----\n\n' "$f"
    sed '/^[#%]/,$d' "$S/$l/$f" >"$WORK/notice"
    grep -q "Copyright" "$WORK/notice" || { echo "FAIL: no notice in $l/$f" >&2; exit 1; }
    cat "$WORK/notice"
  done
}
cp "$S/ffmpeg/COPYING.LGPLv2.1" "$S/ffmpeg/LICENSE.md" "$P/licenses/"
cp "$S/zlib/LICENSE" "$P/licenses/zlib.txt"
cp "$S/dav1d/COPYING" "$P/licenses/dav1d.txt"
if [ "$FLAVOR" = full ]; then
  cp "$S/opus/COPYING" "$P/licenses/opus.txt"
  cp "$S/lame/COPYING" "$P/licenses/lame-LGPL.txt"
  cat "$S/libvpx/LICENSE" "$S/libvpx/PATENTS" >"$P/licenses/libvpx.txt"
fi
if [ -n "$AV1" ]; then
  L=Source/Lib
  { cat "$S/svtav1/LICENSE.md" "$S/svtav1/LICENSE-BSD2.md"
    with_notices svtav1 PATENTS.md $L/Codec/vector.c $L/ASM_SSE2/x86inc.asm $L/ASM_AVX2/dav1d_x86inc.asm $L/ASM_AVX2/itx_avx2.asm \
      $L/ASM_AVX2/itx16_avx2.asm $L/ASM_AVX2/mc_avx2.asm $L/ASM_AVX2/itx_lbd.h $L/ASM_NEON/dav1d_asm.S $L/ASM_NEON/dav1d_util.S \
      $L/ASM_NEON/itx.S $L/ASM_NEON/itx_lbd_neon.h
    for d in fastfeat safestringlib; do printf '\n---- third_party/%s ----\n\n' "$d"; cat "$S/svtav1/third_party/$d/LICENSE"; done
  } >"$P/licenses/svt-av1.txt"
fi
if [ -n "$TEXT" ]; then
  with_notices libass COPYING libass/ass_strtod.c libass/x86/x86inc.asm libass/aarch64/asm.S >"$P/licenses/libass.txt"
  with_notices freetype LICENSE.TXT src/base/fthash.c src/autofit/ft-hb-ft.c >"$P/licenses/freetype.txt"
  if [ -z "$GPL" ]; then
    # FreeType's licence goes together with version 3 of the LGPL, which adds to the GPL, but not surely with 2.1.
    cp "$S/ffmpeg/COPYING.LGPLv3" "$S/ffmpeg/COPYING.GPLv3" "$P/licenses/"
    cp "$S/freetype/docs/FTL.TXT" "$P/licenses/freetype-FTL.txt"
  fi
  with_notices harfbuzz COPYING src/hb-ucd.cc >"$P/licenses/harfbuzz.txt"
  cp "$S/harfbuzz/src/ms-use/COPYING" "$P/licenses/harfbuzz-ms-use.txt"
  cp "$S/fribidi/COPYING" "$P/licenses/fribidi-LGPL.txt"
  cp "$S/libunibreak/LICENCE" "$P/licenses/libunibreak.txt"
  [ "$OS" != linux ] || cp "$S/fontconfig/COPYING" "$P/licenses/fontconfig.txt"
fi
if [ -n "$GPL" ]; then
  cp "$S/ffmpeg/COPYING.GPLv2" "$P/licenses/"
  with_notices x264 COPYING common/x86/x86inc.asm >"$P/licenses/x264-GPL.txt"
  with_notices x265 COPYING source/common/x86/x86inc.asm >"$P/licenses/x265-GPL.txt"
  [ "$OS" != linux ] || cp /usr/share/doc/gcc-10-base/copyright "$P/licenses/libstdc++-copyright.txt"
fi
if [ "$OS" = linux ]; then
  cp "$S/libva/COPYING" "$P/licenses/libva.txt"
fi
case "$OS" in
  linux|windows)
    cp "$S/openh264/LICENSE" "$P/licenses/openh264.txt"
    h=include/ffnvcodec # and one of FFmpeg's own files is NVIDIA's as well
    with_notices ffnvcodec README $h/dynlink_cuda.h $h/dynlink_cuviddec.h $h/dynlink_loader.h $h/dynlink_nvcuvid.h $h/nvEncodeAPI.h \
      ../ffmpeg/libavfilter/vf_scale_cuda.c >"$P/licenses/nvidia.txt" ;;
esac
if [ "$OS" = windows ]; then
  # Parts of MinGW-w64 and of GCC's runtime are linked into the DLLs.
  mkdir -p "$P/licenses/windows-runtime"
  cp /usr/share/doc/mingw-w64-x86-64-dev/copyright "$P/licenses/windows-runtime/mingw-w64-copyright.txt"
  cp /usr/share/doc/gcc-mingw-w64-x86-64/copyright "$P/licenses/windows-runtime/gcc-mingw-w64-copyright.txt"
fi
# Where the source is: with the licences, since a program ships those. What came later is named only where it is in there,
# so that the other builds stay as they are to the byte.
not='^$'
[ -n "$GPL" ] || not="$not|^x26[45]	"
[ "$OS$TEXT" = linuxyes ] || not="$not|^fontconfig	"
case "$OS" in linux|windows) ;; *) not="$not|^ffnvcodec	" ;; esac
grep -vE "$not" "$HERE/sources.tsv" >"$P/licenses/sources.tsv"
sed "s/@VERSION@/$(row ffmpeg | cut -f 2)/g" "$HERE/SOURCE.txt" >"$P/licenses/SOURCE.txt"
if [ -n "$GPL" ]; then
  sed '1,/^$/d' "$P/licenses/SOURCE.txt" >"$WORK/source"
  cat - "$WORK/source" >"$P/licenses/SOURCE.txt" <<'E'
These libraries of the FFmpeg project (https://ffmpeg.org) contain x264 and x265, and are passed on under the GNU
General Public License, version 2 or later (COPYING.GPLv2). A program that is passed on with them has to be under
that licence too, with its own source. FFmpeg is a trademark of Fabrice Bellard, the originator of the FFmpeg project.
FreeType is in here under the same licence, the second of the two it offers (freetype.txt).

E
elif [ -n "$TEXT" ]; then
  cat >>"$P/licenses/SOURCE.txt" <<'E'

This build contains FreeType and is passed on under version 3 of the GNU Lesser General Public License
(COPYING.LGPLv3), which adds permissions to the GNU General Public License, version 3 (COPYING.GPLv3).
E
fi
if [ -n "$TEXT" ]; then
  cat >>"$P/licenses/SOURCE.txt" <<'E'

libass is changed as well (packages/ffmpeg/bundled/libass.patch in that repository): which font it takes where
the one that a text asks for is missing, cannot be drawn or lacks a character.
E
fi
case "$OS" in linux|windows)
  cat >>"$P/licenses/SOURCE.txt" <<'E'

Four source files of NVIDIA are in these libraries, all under the MIT licence, which nvidia.txt has: three headers
that say how to talk to the driver of a graphics card, and FFmpeg's libavfilter/vf_scale_cuda.c. The driver is not:
where a machine has one, it is loaded when a program asks for it.
E
esac
{
  echo "target: $TARGET $NAME"
  echo "compiler: $($CC --version | head -1)"
  sed -n 's/^#define FFMPEG_CONFIGURATION "\(.*\)"$/configure: \1/p' "$WORK/ffmpeg/config.h"
} >"$P/licenses/BUILD.txt"
cd "$OUT/pkg"
find "ffmpeg-$TARGET-$NAME" \( -type f -o -type l \) | LC_ALL=C sort >"$WORK/files"
# Windows' own tar, with which pionc unpacks there, reads gzip in every version, but xz only in newer ones.
# libdeflate makes it 3 % smaller than gzip does. What `xz -9` made takes 65 MB of memory at most to unpack.
if [ "$OS" = windows ]; then packer="libdeflate-gzip -12" end=gz; else packer="xz -9" end=xz; fi
if tar --version | grep -q GNU; then
  tar --owner=0 --group=0 --numeric-owner --mtime="@$SOURCE_DATE_EPOCH" --mode='u=rwX,go=rX' \
    -I "$packer" -cf "$OUT/ffmpeg-$TARGET-$NAME.tar.$end" -T "$WORK/files"
else # on a Mac, for Apple's systems; it has no program xz, but its tar writes that itself
  [ "$end" = xz ] || { echo "a Mac packs .tar.xz here, not .tar.$end" >&2; exit 1; }
  xargs touch -h -t 202611280000 <"$WORK/files"
  tar --no-mac-metadata --uid 0 --gid 0 --numeric-owner -cJf "$OUT/ffmpeg-$TARGET-$NAME.tar.$end" -T "$WORK/files"
fi
sha "$OUT/ffmpeg-$TARGET-$NAME.tar.$end"
