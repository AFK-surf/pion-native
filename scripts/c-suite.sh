#!/bin/sh
# Builds and runs every package's standalone C11 test (`packages/<pkg>/native/pion_<pkg>_test.c`)
# three ways, bounding compilation only: `-O2 -Wall -Wextra -Werror`, ASan+UBSan
# (`-fno-sanitize-recover=undefined`) and TSan. Exits non-zero if any build or run fails and
# prints the log of each failure.
#
#   sh scripts/c-suite.sh [pkg ...]        (default: every package)
#
# libzstd is found with pkg-config (Linux) or under `brew --prefix` (macOS). On Linux, TSan runs
# under `setarch -R` when available (high mmap ASLR entropy breaks TSan's shadow mapping).
# Binaries and logs live in a fresh temporary directory, removed on exit.
#
# C_SUITE_PASSED=<dir> (CI) skips a package whose whole suite already passed on the same inputs: a package's native
# directory is self-contained, so its key covers that directory, this script, the compiler, the runner image and the
# libraries it links. A pass is recorded only when the whole run passes, and is taken for at most 14 days. Its record
# says which key passed, when and in which run; a record that does not is dropped.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
CC=${CC:-cc}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/pion-native-c-suite.XXXXXX")
PKGS=${*:-"sqlite udp tcp netwatch fs_ops opus keyring audio_loopback zstd win_ops gpu sysproxy"}

trap 'wait; rm -rf "$WORK"' EXIT
trap 'exit 1' HUP INT TERM
OS=$(uname -s)
JOBS=${C_SUITE_JOBS:-}
if [ -z "$JOBS" ]; then
  case "$OS" in
    Darwin) JOBS=$(sysctl -n hw.ncpu || echo 4) ;;
    *) JOBS=$(nproc || echo 4) ;;
  esac
fi
case "$JOBS" in
  0*|*[!0-9]*|'') echo "expected a positive C_SUITE_JOBS" >&2; exit 2 ;;
esac

# Only the parent consumes tokens. Issue the first JOBS lazily so even a
# very large override cannot fill the pipe before the first reader starts.
mkfifo "$WORK/slots"
exec 3<>"$WORK/slots"

# Tests can spend most of their time waiting on I/O or timers. Return the
# compiler slot before running them and keep their PIDs for the final join.
release_slot() {
  if [ "${slot_released:-1}" = 0 ]; then
    slot_released=1
    echo >&3
    exec 3>&-
  fi
}

# The udp close-race test floods the loopback interface, and macOS then silently drops datagrams of
# other processes (their sends succeed). So only one udp test binary runs at a time; its token is a
# single byte, which any number of waiting readers can share.
mkfifo "$WORK/loopback"
exec 4<>"$WORK/loopback"
echo >&4

run_test() { # pkg command...
  if [ "$1" != udp ]; then
    shift
    "$@"
    return
  fi
  shift
  read -r _ <&4
  test_rc=0
  "$@" || test_rc=$?
  echo >&4
  return "$test_rc"
}

submit() {
  if [ "$JOBS" -gt 0 ]; then
    JOBS=$((JOBS - 1))
  else
    read -r _ <&3
  fi
  (
    slot_released=0
    trap 'release_slot' EXIT
    "$@"
  ) &
  pids="$pids $!"
}

join_jobs() {
  for pid in $1; do
    wait "$pid" || rc=1
  done
}

# Each piece has its own diagnostics. Report the original single gate
# only once all its workers have finished.
piece() {
  part=$1
  shift
  if ! "$@" >"$part.log" 2>&1; then
    touch "$part.error"
  fi
}

summarize() {
  if ls "$1".*.error >/dev/null 2>&1; then
    echo "FAIL $2" >"$1.failed"
    cat "$1.failed"
    for err in "$1".*.error; do
      echo "== ${err##*/}"
      cat "${err%.error}.log"
    done >"$1.log"
  else
    echo "ok   $2: $3"
  fi
}

if [ "$OS" = Darwin ]; then
  BREW=$(brew --prefix 2>/dev/null || echo /opt/homebrew)
  OPUS_SYS=""
  if [ -f "$BREW/lib/libopus.dylib" ]; then OPUS_SYS="-L$BREW/lib -lopus"; fi
  ZSTD_FLAGS="-I$BREW/include -L$BREW/lib -lzstd"
else
  OPUS_SYS=$(pkg-config --libs opus 2>/dev/null || true)
  ZSTD_FLAGS=$(pkg-config --cflags --libs libzstd 2>/dev/null || echo "-lzstd")
fi
# opus: the vendored libopus is compiled into the package. OPUS_SYS is a system copy, if there happens to be
# one (nothing installs it), for the `external_sys` link mode only.
OPUS_INC="-I$ROOT/packages/opus/native/vendor/include -I$ROOT/packages/opus/native/vendor/celt"
OPUS_INC="$OPUS_INC -I$ROOT/packages/opus/native/vendor/silk -I$ROOT/packages/opus/native/vendor/silk/float"
# keyring: `dlopen` (libsecret for legacy migration, loaded at run time) off Apple.
KEYRING_FLAGS="-ldl"
# fs_ops: CoreServices (FSEvents) + CoreFoundation on macOS.
FS_OPS_FLAGS=""
# netwatch: libresolv (system DNS servers) on macOS.
NETWATCH_FLAGS=""
SYSPROXY_FLAGS="-ldl"
# audio_loopback: Core Audio + the Objective-C runtime on macOS; `dlopen` (libpulse is
# loaded at run time, never linked) elsewhere.
AUDIO_LOOPBACK_FLAGS="-ldl"
# gpu: the backend next to the portable core; libEGL / libGLESv2 are loaded at run time off Apple.
GPU_SRCS="pion_gpu_gles3.c"
GPU_FLAGS="-ldl -lm"
if [ "$OS" = Darwin ]; then
  GPU_SRCS="pion_gpu_metal.m"
  GPU_FLAGS="-fobjc-arc -framework Metal -framework Foundation"
  FS_OPS_FLAGS="-framework CoreServices -framework CoreFoundation"
  KEYRING_FLAGS="-framework Security -framework CoreFoundation"
  NETWATCH_FLAGS="-lresolv"
  SYSPROXY_FLAGS="-framework CFNetwork -framework CoreFoundation"
  AUDIO_LOOPBACK_FLAGS="-framework CoreAudio -framework CoreFoundation -lobjc"
fi
TSAN_RUN=""
if [ "$OS" = Linux ] && command -v setarch >/dev/null 2>&1 && setarch "$(uname -m)" -R true 2>/dev/null; then
  TSAN_RUN="setarch $(uname -m) -R"
fi

libs_for() {
  case "$1" in
    sqlite) echo "-lsqlite3 -lpthread" ;;
    opus) echo "-lm -lpthread" ;;
    zstd) echo "$ZSTD_FLAGS -lpthread" ;;
    keyring) echo "$KEYRING_FLAGS -lpthread" ;;
    fs_ops) echo "$FS_OPS_FLAGS -lpthread" ;;
    netwatch) echo "$NETWATCH_FLAGS -lpthread" ;;
    sysproxy) echo "$SYSPROXY_FLAGS" ;;
    audio_loopback) echo "$AUDIO_LOOPBACK_FLAGS -lm -lpthread" ;;
    gpu) echo "$GPU_FLAGS -lpthread" ;;
    *) echo "-lpthread" ;;
  esac
}

# Defines of a package's C test build: test-only ones (never in its pion.toml), and `PION_OPUS_BUNDLED`.
defs_for() {
  case "$1" in
    fs_ops) echo "-DPION_FS_OPS_TESTING" ;;
    gpu) echo "-DPION_GPU_TESTING" ;;
    netwatch) echo "-DPION_NETWATCH_TESTING" ;;
    opus) echo "-DPION_OPUS_BUNDLED" ;;
    tcp) echo "-DPION_TCP_TESTING" ;;
    udp) echo "-DPION_UDP_TESTING" ;;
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
  if [ "$pkg" = gpu ] && [ "$OS" = Darwin ]; then
    set -- "$@" "$bin.core.o" "$bin.metal.o"
  else
    set -- "$@" "$src/pion_$pkg.c"
    for f in $(srcs_for "$pkg"); do
      set -- "$@" "$src/$f"
    done
  fi
  if [ "$pkg" = opus ]; then
    set -- "$@" "$opus.$variant.celt.o" "$opus.$variant.silk.o" "$opus.$variant.opus.o"
  fi
  runner=""
  if [ "$variant" = tsan ]; then
    runner=$TSAN_RUN
  fi
  # shellcheck disable=SC2046 # word-split flag lists on purpose
  if $CC -std=c11 "$@" -Wall -Wextra -Werror $(defs_for "$pkg") "$src/pion_${pkg}_test.c" \
    $(libs_for "$pkg") -o "$bin" >"$log" 2>&1 &&
    release_slot && run_test "$pkg" $runner "$bin" >>"$log" 2>&1; then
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
sqlite_compile() {
  src="$ROOT/packages/sqlite/native"
  defs="-DSQLITE_THREADSAFE=1 -DSQLITE_DQS=0 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_ENABLE_FTS5 -DSQLITE_TEMP_STORE=3 -DHAVE_USLEEP=1"
  strict="-std=c11 -O2 -Wall -Wextra -Werror"
  case "$1" in
    copy) $CC -std=c11 -O0 -w $defs -c "$src/pion_sqlite_amalgamation.c" -o "$sql.copy.o" ;;
    ext)
      $CC $strict -DPION_SQLITE_BUNDLED -DPION_SQLITE_EXTERNAL -c "$src/pion_sqlite_amalgamation.c" -o "$sql.ext.o" || return 1
      nm "$sql.ext.o" >"$sql.symbols" || return 1
      if grep -q sqlite3_ "$sql.symbols"; then
        echo "external unit defines sqlite3_ symbols"; return 1
      fi ;;
    bridge) $CC $strict -DPION_SQLITE_BUNDLED -c "$src/pion_sqlite.c" -o "$sql.bridge.o" ;;
    bridge_ext) $CC $strict -DPION_SQLITE_BUNDLED -DPION_SQLITE_EXTERNAL -c "$src/pion_sqlite.c" -o "$sql.bridge_ext.o" ;;
    test) $CC $strict -c "$src/pion_sqlite_test.c" -o "$sql.test.o" ;;
  esac
}

sqlite_link() {
  bin="$sql.$1"
  extra="-lm -lpthread"
  if [ "$OS" != Darwin ]; then
    extra="$extra -ldl"
  fi
  case "$1" in
    embedded) set -- "$sql.bridge.o" "$sql.test.o" "$sql.copy.o" ;;
    external) set -- "$sql.bridge_ext.o" "$sql.ext.o" "$sql.test.o" "$sql.copy.o" ;;
    external_sys) set -- "$sql.bridge_ext.o" "$sql.ext.o" "$sql.test.o" -lsqlite3 ;;
    conflict)
      if $CC "$sql.bridge.o" "$sql.test.o" "$sql.copy.o" "$sql.copy.o" $extra -o "$bin" 2>"$sql.dup.log"; then
        echo "two SQLite copies linked without a duplicate-symbol error"; return 1
      fi
      grep -q sqlite3_ "$sql.dup.log" || { cat "$sql.dup.log"; return 1; }
      return 0 ;;
  esac
  $CC "$@" $extra -o "$bin" && release_slot && "$bin"
}

# opus: the three units of the vendored libopus are compiled once per variant, each its own object; the o2 ones
# are also "the" host copy of the link modes.
opus_units() { # variant flags...
  variant=$1
  shift
  if [ "$variant" != o2 ]; then
    set -- "$@" -g1 # line tables are all a sanitizer report needs: a third less compile time than -g
  fi
  for unit in celt silk opus; do
    # shellcheck disable=SC2086 # word-split flag lists on purpose
    submit piece "$opus.$variant.$unit" $CC -std=c11 "$@" $OPUS_INC \
      -c "$ROOT/packages/opus/native/pion_opus_$unit.c" -o "$opus.$variant.$unit.o"
  done
}

# opus link modes (v0.2.0), as for sqlite above. embedded: that is the o2 test itself (three units, no system library).
# external: the units built with `-DPION_OPUS_EXTERNAL` must define no symbol, and the bridge runs against a copy
# the "host" provides (and against a system library where there is one). conflict: two copies in one link must fail.
opus_compile() {
  src="$ROOT/packages/opus/native"
  strict="-std=c11 -O2 -Wall -Wextra -Werror -DPION_OPUS_BUNDLED"
  case "$1" in
    ext)
      for unit in celt silk opus; do
        # shellcheck disable=SC2086 # word-split flag lists on purpose
        $CC -std=c11 -O2 $OPUS_INC -DPION_OPUS_EXTERNAL -c "$src/pion_opus_$unit.c" -o "$opus.ext.$unit.o" || return 1
        nm "$opus.ext.$unit.o" >"$opus.symbols" || return 1
        if grep -E '(opus|celt|silk)_' "$opus.symbols"; then
          echo "external unit $unit defines libopus symbols"; return 1
        fi
      done ;;
    bridge) $CC $strict -DPION_OPUS_EXTERNAL -c "$src/pion_opus.c" -o "$opus.bridge.o" ;;
    test) $CC $strict -c "$src/pion_opus_test.c" -o "$opus.test.o" ;;
  esac
}

opus_link() {
  bin="$opus.$1"
  copy="$opus.o2.celt.o $opus.o2.silk.o $opus.o2.opus.o"
  ext="$opus.ext.celt.o $opus.ext.silk.o $opus.ext.opus.o"
  # shellcheck disable=SC2086 # word-split object lists on purpose
  case "$1" in
    external) set -- $ext $copy ;;
    external_sys) set -- $ext $OPUS_SYS ;;
    conflict)
      if $CC "$opus.bridge.o" "$opus.test.o" $copy $copy -lm -lpthread -o "$bin" 2>"$opus.dup.log"; then
        echo "two libopus copies linked without a duplicate-symbol error"; return 1
      fi
      grep -q opus_decode "$opus.dup.log" || { cat "$opus.dup.log"; return 1; }
      return 0 ;;
  esac
  $CC "$opus.bridge.o" "$opus.test.o" "$@" -lm -lpthread -o "$bin" && release_slot || return 1
  case "$bin" in
    *external_sys) "$bin" "" ;; # any version
    *) "$bin" ;;
  esac
}

gpu_objects() {
  bin="$WORK/gpu_$1"
  shift
  src="$ROOT/packages/gpu/native"
  set -- -std=c11 "$@" -Wall -Wextra -Werror -DPION_GPU_TESTING
  submit piece "$bin.core" $CC "$@" -c "$src/pion_gpu.c" -o "$bin.core.o"
  submit piece "$bin.metal" $CC "$@" -fobjc-arc -c "$src/pion_gpu_metal.m" -o "$bin.metal.o"
}

gpu_tests() {
  bin="$WORK/gpu_$1"
  if [ -f "$bin.core.error" ] || [ -f "$bin.metal.error" ]; then
    echo "FAIL gpu $1" >"$bin.failed"
    echo "FAIL gpu host-$1" >"$WORK/gpu_host_$1.failed"
    cat "$bin.core.log" "$bin.metal.log" >"$bin.log"
    cp "$bin.log" "$WORK/gpu_host_$1.log"
  else
    submit run_one gpu "$@"
    submit gpu_host_variant "$@"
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
  if $CC -std=c11 "$@" -Wall -Wextra -Werror -DPION_GPU_TESTING "$WORK/gpu_$variant.core.o" "$WORK/gpu_$variant.metal.o" \
    "$src/pion_gpu_host_test.m" $GPU_FLAGS -framework IOSurface -lpthread -o "$bin" >"$log" 2>&1 &&
    release_slot && "$bin" >>"$log" 2>&1; then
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
      release_slot && "$bin"
  } >"$log" 2>&1; then
    echo "ok   gpu host-only: $(tail -n 1 "$log") (0 forbidden symbols/strings)"
  else
    echo "FAIL gpu host-only" >"$bin.failed"
    echo "FAIL gpu host-only"
  fi
}

# gpu host adoption (GLES3): runs `pion_gpu_host_test_gles3.c` three ways (o2, asan, tsan) plus
# a PION_GPU_HOST_ONLY build with mechanical nm/strings checks asserting that no self-created
# EGL context/display, eglMakeCurrent, glFinish or glReadPixels symbol/string is emitted.
gpu_host_gles3_variant() { # variant flags...
  variant=$1
  shift
  bin="$WORK/gpu_host_gles3_$variant"
  log="$bin.log"
  src="$ROOT/packages/gpu/native"
  runner=""
  if [ "$variant" = tsan ]; then
    runner=$TSAN_RUN
  fi
  # shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
  if $CC -std=c11 "$@" -Wall -Wextra -Werror -DPION_GPU_TESTING \
    "$src/pion_gpu.c" "$src/pion_gpu_gles3.c" "$src/pion_gpu_host_test_gles3.c" \
    $GPU_FLAGS -lpthread -o "$bin" >"$log" 2>&1 &&
    release_slot && $runner "$bin" >>"$log" 2>&1; then
    echo "ok   gpu host-gles3-$variant: $(tail -n 1 "$log")"
  else
    echo "FAIL gpu host-gles3-$variant" >"$bin.failed"
    echo "FAIL gpu host-gles3-$variant"
  fi
}

gpu_host_only_gles3() {
  bin="$WORK/gpu_host_only_gles3"
  log="$bin.log"
  src="$ROOT/packages/gpu/native"
  # shellcheck disable=SC2086 # word-split flag lists on purpose
  if {
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DPION_GPU_HOST_ONLY -c "$src/pion_gpu.c" -o "$bin.core.o" &&
      $CC -std=c11 -O2 -Wall -Wextra -Werror -DPION_GPU_HOST_ONLY -c "$src/pion_gpu_gles3.c" -o "$bin.gles3.o" &&
      if nm "$bin.core.o" "$bin.gles3.o" 2>/dev/null | grep -E 'eglMakeCurrent|eglCreateContext|eglCreatePbufferSurface|eglDestroyContext|eglDestroySurface|glFinish|glReadPixels'; then
        echo "PION_GPU_HOST_ONLY object contains forbidden symbol"; false
      fi &&
      if strings "$bin.core.o" "$bin.gles3.o" 2>/dev/null | grep -E 'eglMakeCurrent|eglCreateContext|eglCreatePbufferSurface|eglDestroyContext|eglDestroySurface|glFinish|glReadPixels'; then
        echo "PION_GPU_HOST_ONLY object contains forbidden string"; false
      fi &&
      $CC -std=c11 -O2 -Wall -Wextra -Werror -DPION_GPU_HOST_ONLY \
        "$bin.core.o" "$bin.gles3.o" "$src/pion_gpu_host_test_gles3.c" $GPU_FLAGS -lpthread -o "$bin" &&
      release_slot && "$bin"
  } >"$log" 2>&1; then
    echo "ok   gpu host-only-gles3: $(tail -n 1 "$log") (0 forbidden symbols/strings)"
  else
    echo "FAIL gpu host-only-gles3" >"$bin.failed"
    echo "FAIL gpu host-only-gles3"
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
  ios_count=0
  if has gpu; then
    ios_source gpu_metal "$ROOT/packages/gpu/native/pion_gpu_metal.m" -fobjc-arc
  fi
  for pkg in $PKGS; do
    case "$pkg" in
      opus)
        ios_source opus "$ROOT/packages/opus/native/pion_opus.c" -std=c11 -DPION_OPUS_BUNDLED
        # The vendored units: the headers and declarations they meet in the iOS SDKs (their code is the macOS one).
        for unit in celt silk opus; do
          # shellcheck disable=SC2086 # word-split flag lists on purpose
          ios_source "opus_$unit" "$ROOT/packages/opus/native/pion_opus_$unit.c" -std=c11 -w -fsyntax-only $OPUS_INC
        done ;;
      fs_ops|audio_loopback|keyring|netwatch|sqlite|tcp|udp|win_ops|gpu|sysproxy)
        ios_source "$pkg" "$ROOT/packages/$pkg/native/pion_$pkg.c" -std=c11 ;;
    esac
  done
}

ios_source() { # name source flags...
  ios_count=$((ios_count + 1))
  ios_out=$bin.$1
  ios_src=$2
  shift 2
  submit piece "$ios_out.sim" "$ios_cc" -isysroot "$sim_sdk" -target arm64-apple-ios16.0-simulator "$@" -O2 -Wall -Wextra -Werror -c "$ios_src" -o "$ios_out.sim.o"
  submit piece "$ios_out.ios" "$ios_cc" -isysroot "$ios_sdk" -target arm64-apple-ios16.0 "$@" -O2 -Wall -Wextra -Werror -c "$ios_src" -o "$ios_out.ios.o"
}

# What the result of every package depends on beside its own sources.
suite_env() {
  cat "$ROOT/scripts/c-suite.sh"
  uname -srm
  $CC --version
  echo "opus=$OPUS_SYS zstd=$ZSTD_FLAGS"
  echo "gpu=${PION_GPU_REQUIRE_DEVICE:-}"
  if [ "$OS" = Darwin ]; then
    # Not the runner image's own version: it changes every week, mostly for tools the suites never meet. The build of
    # macOS stands for the system's libraries, those of the SDKs for the headers.
    sw_vers
    for sdk in macosx iphonesimulator iphoneos; do
      xcrun --sdk "$sdk" --show-sdk-build-version 2>/dev/null || echo "no $sdk"
    done
    # The Homebrew files the suites meet, by content: whether libopus is linked there at all decides on a link mode.
    for file in "$BREW/lib/libopus.dylib" "$BREW/lib/libzstd.dylib" "$BREW"/include/zstd*.h; do
      if [ -f "$file" ]; then shasum -a 256 "$file"; else echo "no $file"; fi
    done
  else
    echo "image=${ImageOS:-} ${ImageVersion:-}"
    dpkg-query -W 2>/dev/null || true
  fi
}

passed_key() { # pkg
  (
    cd "$ROOT/packages/$1"
    cat "$WORK/env.sum"
    find native -type f | LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256
  ) | shasum -a 256 | cut -d ' ' -f 1
}

# Whether a file is the whole record of a pass (see `record_passed`) under its own name, made in the last 14 days. Five
# minutes ahead is another machine's clock, more is no date.
pass_holds() { # file
  read -r key at run id <"$1" || return 1
  [ "$key" = "${1##*/}" ] && [ "$run" = run ] && [ -n "$id" ] || return 1
  case "$at" in ''|*[!0-9]*|0*|???????????*) return 1 ;; esac
  age=$(($(date +%s) - at))
  [ "$age" -ge -300 ] && [ "$age" -lt 1209600 ]
}

# Drops from PKGS every package with a recorded pass, and lists the keys to record in $WORK/keys.
reuse_passed() {
  mkdir -p "$C_SUITE_PASSED"
  for file in "$C_SUITE_PASSED"/*; do
    if [ -f "$file" ] && ! pass_holds "$file"; then rm -f "$file"; fi
  done
  suite_env | shasum -a 256 >"$WORK/env.sum"
  : >"$WORK/keys"
  left=""
  for pkg in $PKGS; do
    key="$pkg-$(passed_key "$pkg")"
    if [ -f "$C_SUITE_PASSED/$key" ]; then
      echo "same $pkg: passed before on the same inputs ($(cut -d ' ' -f 3- "$C_SUITE_PASSED/$key"))"
    else
      echo "$key" >>"$WORK/keys"
      left="$left $pkg"
    fi
  done
  PKGS=$left
}

record_passed() {
  while read -r key; do
    echo "$key $(date +%s) run ${GITHUB_RUN_ID:-local}" >"$C_SUITE_PASSED/$key"
  done <"$WORK/keys"
}

has() {
  case " $PKGS " in
    *" $1 "*) return 0 ;;
    *) return 1 ;;
  esac
}

variants() {
  "$@" tsan -O1 -g -fsanitize=thread
  "$@" asan -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined
  "$@" o2 -O2
}

T0=$(date +%s)
rc=0
pids=""
sql="$WORK/sqlite_link"
opus="$WORK/opus_link"
if [ -n "${C_SUITE_PASSED:-}" ]; then
  reuse_passed
fi
# The udp test binaries run one at a time (see `run_test`), so their runs form the longest chain of the suite.
# Build them first: that chain then overlaps the other packages' builds and is not left alone at the end.
if has udp; then
  variants submit run_one udp
fi
# Collect prerequisite PIDs separately so linking never waits for tests.
if has opus; then
  tests=$pids
  pids=""
  variants opus_units
  for obj in ext bridge test; do
    submit piece "$opus.$obj" opus_compile "$obj"
  done
  opus_objs=$pids
  pids=$tests
fi
if has sqlite; then
  submit run_one sqlite tsan -O1 -g -fsanitize=thread
fi
# Start the fsync-heavy file backend early so it overlaps later builds.
if [ "$OS" != Darwin ] && has keyring; then
  variants submit run_one keyring
fi
if has sqlite; then
  tests=$pids
  pids=""
  for obj in copy ext bridge bridge_ext test; do
    submit piece "$sql.$obj" sqlite_compile "$obj"
  done
  sql_objs=$pids
  pids=$tests
fi
if has gpu; then
  if [ "$OS" = Darwin ]; then
    tests=$pids
    pids=""
    variants gpu_objects
    gpu_objs=$pids
    pids=$tests
    submit gpu_host_only
  else
    variants submit run_one gpu
    variants submit gpu_host_gles3_variant
    submit gpu_host_only_gles3
  fi
fi
if has sqlite; then
  submit run_one sqlite asan -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined
  submit run_one sqlite o2 -O2
  join_jobs "$sql_objs"
  if ! ls "$sql".*.error >/dev/null 2>&1; then
    for mode in embedded external external_sys conflict; do
      submit piece "$sql.$mode" sqlite_link "$mode"
    done
  fi
fi
if has opus; then
  join_jobs "$opus_objs"
  if ! ls "$opus".*.error >/dev/null 2>&1; then
    variants submit run_one opus
    for mode in external ${OPUS_SYS:+external_sys} conflict; do
      submit piece "$opus.$mode" opus_link "$mode"
    done
  fi
fi
if [ "$OS" = Darwin ] && has gpu; then
  join_jobs "$gpu_objs"
  variants gpu_tests
fi
for pkg in $PKGS; do
  case "$pkg" in
    udp|sqlite|opus|gpu) continue ;;
    keyring) if [ "$OS" != Darwin ]; then continue; fi ;;
  esac
  variants submit run_one "$pkg"
done
# Compile-only checks can overlap the final native test runs.
if [ "$OS" = Darwin ]; then
  ios_sdk_compile
fi
join_jobs "$pids"
if has sqlite; then
  summarize "$sql" "sqlite link-modes" "embedded + external (host copy, system) + conflict refused"
fi
if has opus; then
  summarize "$opus" "opus link-modes" "embedded (o2) + external (host copy${OPUS_SYS:+, system}) + conflict refused"
fi
if [ -n "${ios_count:-}" ]; then
  summarize "$WORK/ios_sdk" "ios-sdk compile" "compiled $ios_count source(s) x 2 iOS SDKs"
fi
echo "C suite: $(( $(date +%s) - T0 ))s"
if ls "$WORK"/*.failed >/dev/null 2>&1; then
  for f in "$WORK"/*.failed; do
    echo "==== $(cat "$f") ===="
    cat "${f%.failed}.log"
  done
  exit 1
fi
if [ "$rc" -eq 0 ] && [ -n "${C_SUITE_PASSED:-}" ]; then
  record_passed
fi
exit "$rc"
