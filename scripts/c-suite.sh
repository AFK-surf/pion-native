#!/bin/sh
# Builds and runs every package's standalone C11 test (`packages/<pkg>/native/pion_<pkg>_test.c`)
# three ways, all in parallel: `-O2 -Wall -Wextra -Werror`, ASan+UBSan
# (`-fno-sanitize-recover=undefined`) and TSan. Exits non-zero if any build or run fails and
# prints the log of each failure.
#
#   sh scripts/c-suite.sh [pkg ...]        (default: every package)
#
# libopus and libzstd are found with pkg-config (Linux) or under `brew --prefix` (macOS). On Linux, TSan runs
# under `setarch -R` when available (high mmap ASLR entropy breaks TSan's shadow mapping).
# Binaries and logs live in a fresh temporary directory, removed on success.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
CC=${CC:-cc}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/pion-native-c-suite.XXXXXX")
PKGS=${*:-"sqlite udp netwatch fs_ops opus keyring audio_loopback zstd win_ops gpu"}

OS=$(uname -s)
if [ "$OS" = Darwin ]; then
  BREW=$(brew --prefix 2>/dev/null || echo /opt/homebrew)
  OPUS_FLAGS="-I$BREW/include -L$BREW/lib -lopus"
  ZSTD_FLAGS="-I$BREW/include -L$BREW/lib -lzstd"
else
  OPUS_FLAGS=$(pkg-config --cflags --libs opus 2>/dev/null || echo "-lopus")
  ZSTD_FLAGS=$(pkg-config --cflags --libs libzstd 2>/dev/null || echo "-lzstd")
fi
# keyring: `dlopen` (libsecret for legacy migration, loaded at run time) off Apple.
KEYRING_FLAGS="-ldl"
# netwatch: libresolv (system DNS servers) on macOS.
NETWATCH_FLAGS=""
# audio_loopback: Core Audio + the Objective-C runtime on macOS; `dlopen` (libpulse is
# loaded at run time, never linked) elsewhere.
AUDIO_LOOPBACK_FLAGS="-ldl"
# gpu: the backend next to the portable core; libEGL / libGLESv2 are loaded at run time off Apple.
GPU_SRCS="pion_gpu_gles3.c"
GPU_FLAGS="-ldl -lm"
if [ "$OS" = Darwin ]; then
  GPU_SRCS="pion_gpu_metal.m"
  GPU_FLAGS="-fobjc-arc -framework Metal -framework Foundation"
  KEYRING_FLAGS="-framework Security -framework CoreFoundation"
  NETWATCH_FLAGS="-lresolv"
  AUDIO_LOOPBACK_FLAGS="-framework CoreAudio -framework CoreFoundation -lobjc"
fi
TSAN_RUN=""
if [ "$OS" = Linux ] && command -v setarch >/dev/null 2>&1 && setarch "$(uname -m)" -R true 2>/dev/null; then
  TSAN_RUN="setarch $(uname -m) -R"
fi

libs_for() {
  case "$1" in
    sqlite) echo "-lsqlite3 -lpthread" ;;
    opus) echo "$OPUS_FLAGS -lm -lpthread" ;;
    zstd) echo "$ZSTD_FLAGS -lpthread" ;;
    keyring) echo "$KEYRING_FLAGS -lpthread" ;;
    netwatch) echo "$NETWATCH_FLAGS -lpthread" ;;
    audio_loopback) echo "$AUDIO_LOOPBACK_FLAGS -lm -lpthread" ;;
    gpu) echo "$GPU_FLAGS -lpthread" ;;
    *) echo "-lpthread" ;;
  esac
}

# Test-only defines of a package's C test build (never in its pion.toml).
defs_for() {
  case "$1" in
    fs_ops) echo "-DPION_FS_OPS_TESTING" ;;
    gpu) echo "-DPION_GPU_TESTING" ;;
    win_ops) echo "-DPION_WIN_OPS_TESTING" ;;
  esac
}

# Extra sources of a package's C test build, beside `pion_<pkg>.c` (relative to its `native/`).
srcs_for() {
  case "$1" in
    gpu) echo "$GPU_SRCS" ;;
  esac
}

run_one() { # pkg variant flags...
  pkg=$1
  variant=$2
  shift 2
  bin="$WORK/${pkg}_$variant"
  log="$bin.log"
  src="$ROOT/packages/$pkg/native"
  extra=""
  for f in $(srcs_for "$pkg"); do
    extra="$extra $src/$f"
  done
  runner=""
  if [ "$variant" = tsan ]; then
    runner=$TSAN_RUN
  fi
  # shellcheck disable=SC2046 # word-split flag lists on purpose
  if $CC -std=c11 "$@" -Wall -Wextra -Werror $(defs_for "$pkg") "$src/pion_$pkg.c" $extra "$src/pion_${pkg}_test.c" \
    $(libs_for "$pkg") -o "$bin" >"$log" 2>&1 && $runner "$bin" >>"$log" 2>&1; then
    echo "ok   $pkg $variant: $(tail -n 1 "$log")"
  else
    echo "FAIL $pkg $variant" >"$bin.failed"
    echo "FAIL $pkg $variant"
  fi
}

# sqlite link modes (v0.4.0). `native/pion_sqlite_amalgamation.c` is compiled once at -O0 (with the
# Android flags of `[link.android]`) as "the" SQLite copy of the process. embedded: the bridge
# (`PION_SQLITE_BUNDLED`) links that copy and no system library. external: the amalgamation unit
# built with `-DPION_SQLITE_EXTERNAL` must define no symbol, and the bridge runs against a copy the
# "host" provides (that object) and against the system library. conflict: two copies in one link
# must fail, which is what the external mode exists to avoid.
sqlite_link_modes() {
  bin="$WORK/sqlite_link"
  log="$bin.log"
  src="$ROOT/packages/sqlite/native"
  defs="-DSQLITE_THREADSAFE=1 -DSQLITE_DQS=0 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_ENABLE_FTS5 -DSQLITE_TEMP_STORE=3 -DHAVE_USLEEP=1"
  extra="-lm -lpthread"
  if [ "$OS" != Darwin ]; then
    extra="$extra -ldl"
  fi
  strict="-std=c11 -O2 -Wall -Wextra -Werror"
  # shellcheck disable=SC2086 # word-split flag lists on purpose
  if {
    $CC -std=c11 -O0 -w $defs -c "$src/pion_sqlite_amalgamation.c" -o "$bin.copy.o" &&
      $CC $strict -DPION_SQLITE_BUNDLED -DPION_SQLITE_EXTERNAL -c "$src/pion_sqlite_amalgamation.c" -o "$bin.ext.o" &&
      if nm "$bin.ext.o" 2>/dev/null | grep -q sqlite3_; then echo "external unit defines sqlite3_ symbols"; false; fi &&
      $CC $strict -DPION_SQLITE_BUNDLED -c "$src/pion_sqlite.c" -o "$bin.bridge.o" &&
      $CC $strict -DPION_SQLITE_BUNDLED -DPION_SQLITE_EXTERNAL -c "$src/pion_sqlite.c" -o "$bin.bridge_ext.o" &&
      $CC $strict -c "$src/pion_sqlite_test.c" -o "$bin.test.o" &&
      echo "== embedded" && $CC "$bin.bridge.o" "$bin.test.o" "$bin.copy.o" $extra -o "$bin.embedded" &&
      "$bin.embedded" &&
      echo "== external, host copy" && $CC "$bin.bridge_ext.o" "$bin.ext.o" "$bin.test.o" "$bin.copy.o" $extra -o "$bin.external" &&
      "$bin.external" &&
      echo "== external, system library" && $CC "$bin.bridge_ext.o" "$bin.ext.o" "$bin.test.o" -lsqlite3 $extra -o "$bin.external_sys" &&
      "$bin.external_sys" &&
      echo "== conflict" && if $CC "$bin.bridge.o" "$bin.test.o" "$bin.copy.o" "$bin.copy.o" $extra -o "$bin.dup" 2>"$bin.dup.log"; then
        echo "two SQLite copies linked without a duplicate-symbol error"; false
      else
        grep -c sqlite3_ "$bin.dup.log" | sed 's/^/duplicate-symbol lines: /'
      fi
  } >"$log" 2>&1; then
    echo "ok   sqlite link-modes: embedded + external (host copy, system) + conflict refused"
  else
    echo "FAIL sqlite link-modes" >"$bin.failed"
    echo "FAIL sqlite link-modes"
  fi
}

# gpu host adoption (macOS Metal): runs `pion_gpu_host_test.m` three ways (o2, asan, tsan) plus
# a PION_GPU_HOST_ONLY build with mechanical nm/strings checks asserting that no self-created
# device, queue or commit symbol/selector is emitted.
gpu_host_variant() { # variant flags...
  variant=$1
  shift
  bin="$WORK/gpu_host_$variant"
  log="$bin.log"
  src="$ROOT/packages/gpu/native"
  # shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
  if $CC -std=c11 "$@" -Wall -Wextra -Werror -DPION_GPU_TESTING "$src/pion_gpu.c" "$src/pion_gpu_metal.m" \
    "$src/pion_gpu_host_test.m" $GPU_FLAGS -framework IOSurface -lpthread -o "$bin" >"$log" 2>&1 && "$bin" >>"$log" 2>&1; then
    echo "ok   gpu host-$variant: $(tail -n 1 "$log")"
  else
    echo "FAIL gpu host-$variant" >"$bin.failed"
    echo "FAIL gpu host-$variant"
  fi
}

gpu_host_only() {
  bin="$WORK/gpu_host_only"
  log="$bin.log"
  src="$ROOT/packages/gpu/native"
  # shellcheck disable=SC2086 # word-split flag lists on purpose
  if {
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DPION_GPU_HOST_ONLY -c "$src/pion_gpu.c" -o "$bin.core.o" &&
      $CC -std=c11 -O2 -Wall -Wextra -Werror -DPION_GPU_HOST_ONLY -fobjc-arc -c "$src/pion_gpu_metal.m" -o "$bin.metal.o" &&
      if nm "$bin.core.o" "$bin.metal.o" 2>/dev/null | grep -E 'MTLCreateSystemDefaultDevice|newCommandQueue|commit'; then
        echo "PION_GPU_HOST_ONLY object contains forbidden symbol"; false
      fi &&
      if strings "$bin.core.o" "$bin.metal.o" 2>/dev/null | grep -E 'MTLCreateSystemDefaultDevice|newCommandQueue|commit'; then
        echo "PION_GPU_HOST_ONLY object contains forbidden string/selector"; false
      fi &&
      $CC -std=c11 -O2 -Wall -Wextra -Werror -DPION_GPU_HOST_ONLY -fobjc-arc \
        "$bin.core.o" "$bin.metal.o" "$src/pion_gpu_host_test.m" -framework Metal -framework Foundation \
        -framework IOSurface -lpthread -o "$bin" &&
      "$bin"
  } >"$log" 2>&1; then
    echo "ok   gpu host-only: $(tail -n 1 "$log") (0 forbidden symbols/strings)"
  else
    echo "FAIL gpu host-only" >"$bin.failed"
    echo "FAIL gpu host-only"
  fi
}

# iOS SDK compile gate (macOS with Xcode): verify every system-SDK [link.ios]
# C / Objective-C source builds cleanly under -Wall -Wextra -Werror against both
# iPhoneSimulator and iPhoneOS SDKs so macOS-only headers like <sys/vnode.h>
# cannot regress iOS targets.
ios_sdk_compile() {
  bin="$WORK/ios_sdk"
  log="$bin.log"
  sim_sdk=$(xcrun --sdk iphonesimulator --show-sdk-path 2>/dev/null || true)
  ios_sdk=$(xcrun --sdk iphoneos --show-sdk-path 2>/dev/null || true)
  if [ -z "$sim_sdk" ] || [ -z "$ios_sdk" ]; then
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
      echo "missing iphonesimulator or iphoneos SDK on macOS CI" >"$log"
      echo "FAIL ios-sdk compile" >"$bin.failed"
      echo "FAIL ios-sdk compile"
    else
      echo "skip ios-sdk compile: Xcode iOS SDK not installed"
    fi
    return
  fi
  ios_cc=$(xcrun --sdk iphonesimulator -f clang)
  if (
    count=0
    for pkg in $PKGS; do
      case "$pkg" in
        fs_ops|audio_loopback|keyring|netwatch|sqlite|udp|win_ops|gpu)
          src="$ROOT/packages/$pkg/native/pion_$pkg.c"
          "$ios_cc" -isysroot "$sim_sdk" -target arm64-apple-ios16.0-simulator -std=c11 -O2 -Wall -Wextra -Werror -c "$src" -o "$bin.${pkg}.sim.o" || exit 1
          "$ios_cc" -isysroot "$ios_sdk" -target arm64-apple-ios16.0 -std=c11 -O2 -Wall -Wextra -Werror -c "$src" -o "$bin.${pkg}.ios.o" || exit 1
          count=$((count + 1))
          if [ "$pkg" = gpu ]; then
            msrc="$ROOT/packages/gpu/native/pion_gpu_metal.m"
            "$ios_cc" -isysroot "$sim_sdk" -target arm64-apple-ios16.0-simulator -fobjc-arc -O2 -Wall -Wextra -Werror -c "$msrc" -o "$bin.gpu_metal.sim.o" || exit 1
            "$ios_cc" -isysroot "$ios_sdk" -target arm64-apple-ios16.0 -fobjc-arc -O2 -Wall -Wextra -Werror -c "$msrc" -o "$bin.gpu_metal.ios.o" || exit 1
            count=$((count + 1))
          fi
          ;;
      esac
    done
    echo "compiled $count source(s) x 2 iOS SDKs"
  ) >"$log" 2>&1; then
    echo "ok   ios-sdk compile: $(tail -n 1 "$log")"
  else
    echo "FAIL ios-sdk compile" >"$bin.failed"
    echo "FAIL ios-sdk compile"
  fi
}

T0=$(date +%s)
pids=""
for pkg in $PKGS; do
  run_one "$pkg" o2 -O2 &
  pids="$pids $!"
  run_one "$pkg" asan -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined &
  pids="$pids $!"
  run_one "$pkg" tsan -O1 -g -fsanitize=thread &
  pids="$pids $!"
done
case " $PKGS " in
  *" sqlite "*)
    sqlite_link_modes &
    pids="$pids $!"
    ;;
esac
if [ "$OS" = Darwin ]; then
  ios_sdk_compile &
  pids="$pids $!"
  case " $PKGS " in
    *" gpu "*)
      gpu_host_variant o2 -O2 &
      pids="$pids $!"
      gpu_host_variant asan -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined &
      pids="$pids $!"
      gpu_host_variant tsan -O1 -g -fsanitize=thread &
      pids="$pids $!"
      gpu_host_only &
      pids="$pids $!"
      ;;
  esac
fi
for p in $pids; do
  wait "$p"
done
echo "C suite: $(( $(date +%s) - T0 ))s"
if ls "$WORK"/*.failed >/dev/null 2>&1; then
  for f in "$WORK"/*.failed; do
    echo "==== $(cat "$f") ===="
    cat "${f%.failed}.log"
  done
  rm -rf "$WORK"
  exit 1
fi
rm -rf "$WORK"
