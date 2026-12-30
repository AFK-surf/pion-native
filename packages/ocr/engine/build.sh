#!/bin/sh
# Builds the static OCR engine library (libocr_engine.a = ncnn CPU + engine.cpp) from pinned ncnn source:
#   sh build.sh <target> <out-dir>
# Targets: macos-arm64, ios-arm64, android-arm64, linux-x86_64, linux-arm64, windows-x86_64.
# Always builds with NCNN_OPENMP=OFF, NCNN_SIMPLESTL=ON, NCNN_VULKAN=OFF, static library.
set -eu
umask 022

TARGET=${1:?target}
OUT=${2:?output directory}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
WORK="$OUT/work"
rm -rf "$WORK"
mkdir -p "$WORK/src" "$WORK/build"
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}
CMAKE=${CMAKE:-cmake}
export LC_ALL=C TZ=UTC SOURCE_DATE_EPOCH=1795824000

sha() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1; }

DL=${OCR_SOURCES:-$OUT/sources}
mkdir -p "$DL"
version=$(awk -F '\t' '$0 !~ /^#/ { v=$1 } END { print v }' "$HERE/source.tsv")
want=$(awk -F '\t' '$0 !~ /^#/ { v=$2 } END { print v }' "$HERE/source.tsv")
url=$(awk -F '\t' '$0 !~ /^#/ { v=$3 } END { print v }' "$HERE/source.tsv")

[ -f "$DL/ncnn-$version.tar.gz" ] || { curl -fsSL --retry 3 -o "$DL/part" "$url" && mv "$DL/part" "$DL/ncnn-$version.tar.gz"; }
[ "$(sha "$DL/ncnn-$version.tar.gz")" = "$want" ] || { echo "$DL/ncnn-$version.tar.gz: not the pinned source" >&2; exit 1; }

tar xzf "$DL/ncnn-$version.tar.gz" -C "$WORK/src" --strip-components=1

CMAKE_ARGS="-DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=11 \
  -DNCNN_SHARED_LIB=OFF \
  -DNCNN_OPENMP=OFF \
  -DNCNN_SIMPLESTL=ON \
  -DNCNN_VULKAN=OFF \
  -DNCNN_THREADS=ON \
  -DNCNN_C_API=OFF \
  -DNCNN_BUILD_TOOLS=OFF \
  -DNCNN_BUILD_EXAMPLES=OFF \
  -DNCNN_BUILD_BENCHMARK=OFF \
  -DNCNN_BUILD_TESTS=OFF \
  -DNCNN_DISABLE_RTTI=ON \
  -DNCNN_DISABLE_EXCEPTION=ON \
  -DNCNN_PIXEL=ON \
  -DNCNN_PIXEL_ROTATE=OFF \
  -DNCNN_PIXEL_AFFINE=OFF \
  -DNCNN_PIXEL_DRAWING=OFF \
  -DCMAKE_INSTALL_PREFIX=$WORK/install"

OS=${TARGET%-*}
CXX="c++"
EXTRA_CXXFLAGS="-O3 -DNDEBUG -std=c++11 -fno-exceptions -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections -fdata-sections"
AR_TOOL="ar"

case "$TARGET" in
  macos-arm64)
    CXX="clang++ -arch arm64 -mmacosx-version-min=11.0"
    CMAKE_ARGS="$CMAKE_ARGS -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0"
    ;;
  ios-arm64)
    SDK=$(xcrun --sdk iphoneos --show-sdk-path)
    CXX="xcrun --sdk iphoneos clang++ -target arm64-apple-ios16.0 -isysroot $SDK"
    CMAKE_ARGS="$CMAKE_ARGS -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=$SDK -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 -DNCNN_BUILD_BENCHMARK=OFF"
    ;;
  android-arm64)
    NDK=${ANDROID_NDK:?ANDROID_NDK must be set for android-arm64}
    TOOLCHAIN="$NDK/build/cmake/android.toolchain.cmake"
    BIN_DIR=$(echo "$NDK"/toolchains/llvm/prebuilt/*/bin)
    CXX="$BIN_DIR/aarch64-linux-android24-clang++ -nostdinc++"
    AR_TOOL="$BIN_DIR/llvm-ar"
    CMAKE_ARGS="$CMAKE_ARGS -DCMAKE_TOOLCHAIN_FILE=$TOOLCHAIN -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DANDROID_STL=none -DNCNN_PLATFORM_API=OFF"
    ;;
  linux-x86_64)
    HOST_OS=$(uname -s)
    HOST_ARCH=$(uname -m)
    if [ "$HOST_OS" = "Linux" ] && { [ "$HOST_ARCH" = "x86_64" ] || [ "$HOST_ARCH" = "amd64" ]; }; then
      CXX="g++"
    elif command -v x86_64-linux-gnu-g++ >/dev/null 2>&1; then
      CXX="x86_64-linux-gnu-g++"
      AR_TOOL="x86_64-linux-gnu-ar"
      CMAKE_ARGS="$CMAKE_ARGS -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=x86_64 -DCMAKE_C_COMPILER=x86_64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=x86_64-linux-gnu-g++"
    else
      echo "linux-x86_64 build on $HOST_OS/$HOST_ARCH requires x86_64-linux-gnu-g++" >&2
      exit 1
    fi
    EXTRA_CXXFLAGS="$EXTRA_CXXFLAGS -fPIC"
    CMAKE_ARGS="$CMAKE_ARGS -DCMAKE_POSITION_INDEPENDENT_CODE=ON"
    ;;
  linux-arm64)
    CXX="aarch64-linux-gnu-g++"
    AR_TOOL="aarch64-linux-gnu-ar"
    EXTRA_CXXFLAGS="$EXTRA_CXXFLAGS -fPIC"
    CMAKE_ARGS="$CMAKE_ARGS -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ -DCMAKE_POSITION_INDEPENDENT_CODE=ON"
    ;;
  windows-x86_64)
    # Build native MSVC UCRT ABI (x86_64-pc-windows-msvc) for compatibility with PION_WIN_ABI=msvc.
    # Cross-compiling from Linux/macOS requires XWIN_SDK (CRT + WinSDK headers from `xwin splat`);
    # on native Windows under an MSVC Developer Prompt, clang/clang++ uses the active VS SDK.
    #
    # Patch ncnn simplestl.h/simplestl.cpp for MSVC ABI: libcmt.lib / msvcrt.lib already provide
    # global operator new/delete, and <vcruntime_new.h> provides inline COMDAT placement new/delete
    # matching libcpmt.lib (thread0/mutex/cond.obj) so both pure C and C++ /MT hosts link cleanly.
    awk '
      /^#if !NCNN_SIMPLESTL$/ { in_blk = 1 }
      in_blk && /^#else$/ {
        print "#elif defined(_MSC_VER)"
        print ""
        print "#include <vcruntime_new.h>"
        print ""
        print "#else"
        in_blk = 0
        patched = 1
        next
      }
      { print }
      END { if (!patched) exit 1 }
    ' "$WORK/src/src/simplestl.h" > "$WORK/src/src/simplestl.h.tmp" \
      && mv "$WORK/src/src/simplestl.h.tmp" "$WORK/src/src/simplestl.h"
    awk '
      /^#if NCNN_SIMPLESTL$/ && !patched {
        print "#if NCNN_SIMPLESTL && !defined(_MSC_VER)"
        patched = 1
        next
      }
      { print }
      END { if (!patched) exit 1 }
    ' "$WORK/src/src/simplestl.cpp" > "$WORK/src/src/simplestl.cpp.tmp" \
      && mv "$WORK/src/src/simplestl.cpp.tmp" "$WORK/src/src/simplestl.cpp"

    CLANG_BIN=${CLANG:-clang}
    CLANGXX_BIN=${CLANGXX:-clang++}
    AR_TOOL=$(command -v llvm-ar 2>/dev/null || command -v ar)
    RANLIB_TOOL=$(command -v llvm-ranlib 2>/dev/null || command -v ranlib)
    WIN_MSVC_FLAGS="-D_WIN32_WINNT=0x0601 -D_CRT_SECURE_NO_WARNINGS -DNOMINMAX -fms-compatibility -fms-extensions"
    if [ -n "${XWIN_SDK:-}" ]; then
      # Use -idirafter so Clang's builtin SIMD headers (<immintrin.h>) take precedence over MSVC CRT.
      WIN_MSVC_FLAGS="$WIN_MSVC_FLAGS -idirafter $XWIN_SDK/crt/include -idirafter $XWIN_SDK/sdk/include/ucrt -idirafter $XWIN_SDK/sdk/include/um -idirafter $XWIN_SDK/sdk/include/shared"
    fi
    cat >"$WORK/win-msvc-toolchain.cmake" <<EOF
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR AMD64)
set(CMAKE_C_COMPILER $CLANG_BIN)
set(CMAKE_CXX_COMPILER $CLANGXX_BIN)
set(CMAKE_C_COMPILER_TARGET x86_64-pc-windows-msvc)
set(CMAKE_CXX_COMPILER_TARGET x86_64-pc-windows-msvc)
set(CMAKE_AR $AR_TOOL)
set(CMAKE_RANLIB $RANLIB_TOOL)
set(CMAKE_RC_COMPILER /bin/true)
set(CMAKE_MT /bin/true)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_C_FLAGS_INIT "$WIN_MSVC_FLAGS")
set(CMAKE_CXX_FLAGS_INIT "$WIN_MSVC_FLAGS")
EOF
    CXX="$CLANGXX_BIN --target=x86_64-pc-windows-msvc"
    EXTRA_CXXFLAGS="-O3 -DNDEBUG -std=c++11 -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections $WIN_MSVC_FLAGS"
    CMAKE_ARGS="$CMAKE_ARGS -DCMAKE_TOOLCHAIN_FILE=$WORK/win-msvc-toolchain.cmake -DCMAKE_POLICY_DEFAULT_CMP0091=NEW -DCMAKE_MSVC_RUNTIME_LIBRARY="
    ;;
  *)
    echo "unsupported target: $TARGET" >&2
    exit 1
    ;;
esac

# shellcheck disable=SC2086
$CMAKE -S "$WORK/src" -B "$WORK/build" $CMAKE_ARGS
$CMAKE --build "$WORK/build" -j "$JOBS"
$CMAKE --install "$WORK/build"

# Compile engine.cpp against installed ncnn headers (NCNN_SIMPLESTL=ON, no RTTI/exceptions).
# shellcheck disable=SC2086
$CXX $EXTRA_CXXFLAGS -I"$HERE/../native" -I"$WORK/install/include/ncnn" -c "$HERE/engine.cpp" -o "$WORK/engine.o"

P="$OUT/pkg/ocr-$TARGET"
rm -rf "$P"
mkdir -p "$P/lib" "$P/licenses"

NCNN_LIB="$WORK/install/lib/libncnn.a"
[ -f "$NCNN_LIB" ] || NCNN_LIB="$WORK/install/lib/ncnn.lib"
[ -f "$NCNN_LIB" ] || { echo "missing installed ncnn archive under $WORK/install/lib" >&2; exit 1; }

case "$OS" in
  macos|ios)
    libtool -static -o "$P/lib/libocr_engine.a" "$WORK/engine.o" "$NCNN_LIB"
    ;;
  *)
    cat >"$WORK/merge.mri" <<EOF
CREATE $P/lib/libocr_engine.a
ADDMOD $WORK/engine.o
ADDLIB $NCNN_LIB
SAVE
END
EOF
    "$AR_TOOL" -M <"$WORK/merge.mri"
    if [ "$TARGET" = "android-arm64" ]; then
      "$BIN_DIR/llvm-strip" --strip-debug "$P/lib/libocr_engine.a"
    fi
    ;;
esac

cp "$WORK/src/LICENSE.txt" "$P/licenses/ncnn.txt"
cat >"$P/licenses/BUILD.txt" <<EOF
target: $TARGET
ncnn $version, $url (SHA-256 $want)
options: NCNN_OPENMP=OFF NCNN_SIMPLESTL=ON NCNN_VULKAN=OFF NCNN_SHARED_LIB=OFF
built by packages/ocr/engine/build.sh of https://github.com/AFK-surf/pion-native
EOF

ls -lh "$P/lib/libocr_engine.a"
sha "$P/lib/libocr_engine.a"
