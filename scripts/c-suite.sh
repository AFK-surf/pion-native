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
# directory is self-contained, so its key covers that directory, this script without what belongs to other packages, the
# compiler, the OS / C runtime and the libraries it links or loads. A pass is recorded as soon as all of the package's
# own checks have passed, and is taken for at most 14 days. Its record says which key passed, when and in which run; a
# record that does not is dropped.
#
# What belongs to a package `x`: the lines from `# {{{ x` to `# }}}`, and case arms of one line, `x) ... ;;`. They may
# only set and use what is `x`'s own, since a change there reruns `x` alone. Everything else is shared: a change there
# reruns every package.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
CC=${CC:-cc}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/pion-native-c-suite.XXXXXX")
ALL_PKGS="sqlite udp tcp aio netwatch fs_ops opus keyring audio_loopback audio_out zstd win_ops apple_network gpu sysproxy whisper ocr audio_stems ffmpeg updater_sys"
PKGS=${*:-$ALL_PKGS}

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

# {{{ aio
# Its tests mostly wait, so three programs share them (`is_mine` in `pion_aio_test.c`). A crash says nothing by itself: where
# one ended badly, the last test that each of them began is printed too.
aio_parts() { # command...
  mkdir "$bin.shared" || return 1
  part_pids=""
  if [ "$OS" = Linux ]; then
    "$@" --areas >"$log.areas" 2>&1 &
    part_pids=$!
  fi
  for part in 1 2 3; do
    SHOW=1 "$@" "$bin.shared" >"$log.$part" 2>&1 &
    part_pids="$part_pids $!"
  done
  parts_rc=0
  for pid in $part_pids; do
    wait "$pid" || parts_rc=1
  done
  if [ "$OS" = Linux ]; then cat "$log.areas"; fi
  for part in 1 2 3; do
    if [ "$parts_rc" != 0 ]; then grep '^ *[0-9]* ms \[' "$log.$part" | tail -n 1; fi
    grep -v '^ *[0-9]* ms \[' "$log.$part"
  done
  return "$parts_rc"
}

aio_compile() { # unit flags...
  unit=$1
  shift
  # shellcheck disable=SC2046 # word-split flag lists on purpose
  $CC -std=c11 "$@" -Wall -Wextra -Werror $(defs_for aio) \
    -c "$ROOT/packages/aio/native/$unit.c" -o "$bin.$unit.o" >"$bin.$unit.log" 2>&1
}

# So many seconds of the processors this shell's programs took, as `times` wrote it into a file: not into a pipe, which would
# count for itself.
aio_took() { sed -n 2p "$1" | tr ms '  ' | awk '{printf "%.0f", $1 * 60 + $2 + $3 * 60 + $4}'; }

# The library and its test are compiled side by side, and the test is not optimized: with that it takes the compiler twice
# as long as the library, and it runs no faster, since it calls the library and waits. UBSan looks at the library alone.
# The library stays optimized with the sanitizers: what the compiler takes less without that, the tests take longer. But with
# `-Og` GCC takes a third less time than with `-O1`, and the tests run as fast. To Clang both are the same.
aio_one() { # flags... (`variant`, `bin` and `log` are those of `run_one`)
  runner=""
  test_flags=-O0
  library_flags=-Og
  case "$variant" in
    o2) library_flags="" ;;
    asan)
      test_flags="$test_flags -fno-sanitize=undefined"
      # GCC then calls a function for each check, which it compiles in less time.
      case "$($CC --version)" in
        *"Free Software Foundation"*) test_flags="$test_flags --param asan-instrumentation-with-call-threshold=0" ;;
      esac
      ;;
    tsan) runner=$TSAN_RUN ;;
  esac
  aio_compile pion_aio "$@" $library_flags &
  library=$!
  compiled=0
  # shellcheck disable=SC2086 # word-split flag lists on purpose
  aio_compile pion_aio_test "$@" $test_flags || compiled=1
  wait "$library" || compiled=1
  cat "$bin.pion_aio.log" "$bin.pion_aio_test.log" >"$log"
  # shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
  if [ "$compiled" = 0 ] &&
    $CC "$@" "$bin.pion_aio.o" "$bin.pion_aio_test.o" $(libs_for aio) -o "$bin" >>"$log" 2>&1 &&
    release_slot && times >"$bin.built" && aio_parts $runner "$bin" >>"$log" 2>&1; then
    times >"$bin.times"
    cpu=$(sed -n 's/^model name[^:]*: //p' /proc/cpuinfo 2>/dev/null | head -n 1)
    echo "ok   aio $variant: $(tail -n 1 "$log")"
    echo "     aio $variant: $(aio_took "$bin.times") s of the processors, $(aio_took "$bin.built") of them to build it${cpu:+, $cpu}"
  else
    echo "FAIL aio $variant" >"$bin.failed"
    echo "FAIL aio $variant"
    return 1
  fi
}

# And as programs have it, without what is there for the tests. Most of this only waits, so the four go side by side.
aio_plain() {
  set -- -std=c11 -Og -g1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror
  # shellcheck disable=SC2046 # word-split flag lists on purpose
  $CC "$@" "$ROOT/packages/aio/native/pion_aio.c" "$ROOT/packages/aio/native/pion_aio_plain_test.c" "$ROOT/packages/aio/bench/rt.c" \
    $(libs_for aio) -o "$WORK/aio_plain" && release_slot || return 1
  plain_pids=""
  for tasks in fibers auto; do
    for cores in 1 2; do
      ASAN_OPTIONS=detect_leaks=0 "$WORK/aio_plain" $tasks $cores & # that runtime frees nothing
      plain_pids="$plain_pids $!"
    done
  done
  plain_rc=0
  for pid in $plain_pids; do wait "$pid" || plain_rc=1; done
  return "$plain_rc"
}
# }}}
run_test() { # pkg command...
  # {{{ updater_sys
  if [ "$1" = updater_sys ] && [ "$OS" = Darwin ]; then
    updater_links=$(otool -L "$2") || return 1
    if printf '%s\n' "$updater_links" | grep -q '/AppKit.framework/'; then
      echo "updater_sys has an AppKit load command"
      return 1
    fi
  fi
  # }}}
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

# The worker of a package holds a file in $WORK/todo until it has succeeded, so a package is done once it has none.
# $WORK/todo/<pkg>.all stands for workers of that package still to come.
mkdir "$WORK/todo"
workers=0

submit() { # pkg command...
  workers=$((workers + 1))
  : >"$WORK/todo/$1.$workers"
  if [ "$JOBS" -gt 0 ]; then
    JOBS=$((JOBS - 1))
  else
    read -r _ <&3
  fi
  (
    slot_released=0
    trap 'release_slot' EXIT
    owner=$1
    shift
    "$@"
    rm "$WORK/todo/$owner.$workers"
    record_passed "$owner"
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
    return 1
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

on_darwin() { # value on macOS, value elsewhere
  if [ "$OS" = Darwin ]; then echo "$1"; else echo "$2"; fi
}
if [ "$OS" = Darwin ]; then
  BREW=$(brew --prefix 2>/dev/null || echo /opt/homebrew)
fi
# {{{ zstd
if [ "$OS" = Darwin ]; then
  ZSTD_FLAGS="-I$BREW/include -L$BREW/lib -lzstd"
else
  ZSTD_FLAGS=$(pkg-config --cflags --libs libzstd 2>/dev/null || echo "-lzstd")
fi
# }}}
# {{{ ffmpeg
# FFmpeg 5.1 or later as pkg-config finds it. Left out where there is none, but never on Linux CI.
FFMPEG_LIBS="libavfilter libavformat libavcodec libswscale libswresample libavutil"
# shellcheck disable=SC2086 # word-split the list on purpose
FFMPEG_FLAGS=$(pkg-config --cflags --libs $FFMPEG_LIBS 2>/dev/null || true)
# shellcheck disable=SC2086 # word-split the list on purpose
FFMPEG_CFLAGS=$(pkg-config --cflags $FFMPEG_LIBS 2>/dev/null || true)
case " $PKGS " in
  *" ffmpeg "*)
    if [ -z "$FFMPEG_FLAGS" ]; then
      if [ "$OS" = Linux ] && [ -n "${GITHUB_ACTIONS:-}" ]; then
        echo "FAIL ffmpeg: its libraries are not installed" >&2
        exit 1
      fi
      if [ "$OS" = Darwin ] && [ -n "${GITHUB_ACTIONS:-}" ]; then
        echo "skip ffmpeg: tested with bundled FFmpeg in .github/workflows/ffmpeg-macos.yml"
      else
        echo "skip ffmpeg: its libraries are not installed"
      fi
      PKGS=$(echo " $PKGS " | sed 's/ ffmpeg / /')
    fi ;;
esac
# }}}
# {{{ opus
# The vendored libopus is compiled into the package. OPUS_SYS is a system copy, if there happens to be one
# (nothing installs it), for the `external_sys` link mode only.
OPUS_SYS=""
if [ "$OS" != Darwin ]; then
  OPUS_SYS=$(pkg-config --libs opus 2>/dev/null || true)
elif [ -f "$BREW/lib/libopus.dylib" ]; then
  OPUS_SYS="-L$BREW/lib -lopus"
fi
OPUS_INC="-I$ROOT/packages/opus/native/vendor/include -I$ROOT/packages/opus/native/vendor/celt"
OPUS_INC="$OPUS_INC -I$ROOT/packages/opus/native/vendor/silk -I$ROOT/packages/opus/native/vendor/silk/float"
# }}}
# {{{ gpu
# The backend next to the portable core; libEGL / libGLESv2 are loaded at run time off Apple.
GPU_SRCS=$(on_darwin pion_gpu_metal.m pion_gpu_gles3.c)
GPU_FLAGS=$(on_darwin "-fobjc-arc -framework Metal -framework Foundation" "-ldl -lm")
# }}}
TSAN_RUN=""
if [ "$OS" = Linux ] && command -v setarch >/dev/null 2>&1 && setarch "$(uname -m)" -R true 2>/dev/null; then
  TSAN_RUN="setarch $(uname -m) -R"
fi

# keyring, audio_loopback: `dlopen` off Apple (libsecret for legacy migration, libpulse), never linked.
# fs_ops: FSEvents on macOS. netwatch: libresolv (system DNS servers) on macOS.
libs_for() {
  case "$1" in
    sqlite) echo "-lsqlite3 -lpthread" ;;
    opus) echo "-lm -lpthread" ;;
    aio) echo "-lm -lpthread" ;;
    audio_stems) echo "-lm -lpthread" ;;
    zstd) echo "$ZSTD_FLAGS -lpthread" ;;
    ffmpeg) echo "$FFMPEG_FLAGS $(on_darwin "-framework CoreFoundation -framework CoreVideo" -ldl) -lm -lpthread" ;;
    keyring) echo "$(on_darwin "-framework Security -framework CoreFoundation" -ldl) -lpthread" ;;
    fs_ops) echo "$(on_darwin "-framework CoreServices -framework CoreFoundation" "") -lpthread" ;;
    netwatch) echo "$(on_darwin -lresolv "") -lpthread" ;;
    sysproxy) on_darwin "-framework CFNetwork -framework CoreFoundation" -ldl ;;
    apple_network) on_darwin "-framework Network -framework Security -framework CoreFoundation -lobjc" "" ;;
    audio_loopback) echo "$(on_darwin "-framework CoreAudio -framework CoreFoundation -lobjc" -ldl) -lm -lpthread" ;;
    audio_out) echo "$(on_darwin "-framework AudioToolbox -framework CoreAudio -framework CoreFoundation" -ldl) -lm -lpthread" ;;
    gpu) echo "$GPU_FLAGS -lpthread" ;;
    updater_sys) echo "$(on_darwin "-framework Foundation -framework Security -lobjc" -ldl) -lm -lpthread" ;;
    *) echo "-lpthread" ;;
  esac
}

# Defines of a package's C test build: test-only ones (never in its pion.toml), and `PION_OPUS_BUNDLED`.
defs_for() {
  case "$1" in
    aio) echo "-DPION_AIO_TESTING -DPION_AIO_BUILT_$variant" ;; # `pion_aio_sanitize.h`
    audio_out) echo "-DPION_AUDIO_OUT_TESTING" ;;
    audio_stems) echo "-DPION_AUDIO_STEMS_TESTING" ;;
    ffmpeg) echo "-DPION_FFMPEG_TESTING -DPION_FFMPEG_THREE_BUILDS" ;; # `pion_ffmpeg_share_test.h`
    fs_ops) echo "-DPION_FS_OPS_TESTING" ;;
    gpu) echo "-DPION_GPU_TESTING" ;;
    netwatch) echo "-DPION_NETWATCH_TESTING" ;;
    opus) echo "-DPION_OPUS_BUNDLED" ;;
    tcp) echo "-DPION_TCP_TESTING" ;;
    udp) echo "-DPION_UDP_TESTING" ;;
    updater_sys) echo "-DPION_UPDATER_SYS_TESTING $(on_darwin -fobjc-arc "")" ;;
    win_ops) echo "-DPION_WIN_OPS_TESTING" ;;
    apple_network) on_darwin "-fblocks -mmacosx-version-min=13.0" "" ;;
    whisper) echo "-DPION_WHISPER_TESTING" ;;
    ocr) echo "-DPION_OCR_TESTING" ;;
  esac
}

# Extra sources of a package's C test build, beside `pion_<pkg>.c` (relative to its `native/`).
srcs_for() {
  case "$1" in
    audio_stems) echo "pion_audio_stems_fake.c" ;;
    gpu) echo "$GPU_SRCS" ;;
    updater_sys) echo "pion_updater_sys_posix.c $(on_darwin pion_updater_sys_mac.m "")" ;;
    whisper) echo "pion_whisper_fake.c" ;;
    ocr) echo "pion_ocr_fake.c" ;;
  esac
}

run_one() { # pkg variant flags...
  pkg=$1
  variant=$2
  shift 2
  bin="$WORK/${pkg}_$variant"
  log="$bin.log"
  # {{{ aio
  if [ "$pkg" = aio ]; then
    aio_one "$@"
    return
  fi
  # }}}
  # {{{ ffmpeg
  if [ "$pkg" = ffmpeg ]; then
    ffmpeg_one "$@"
    return
  fi
  # }}}
  src="$ROOT/packages/$pkg/native"
  if [ "$pkg" = gpu ] && [ "$OS" = Darwin ]; then
    set -- "$@" "$bin.core.o" "$bin.metal.o"
  else
    set -- "$@" "$src/pion_$pkg.c"
    for f in $(srcs_for "$pkg"); do
      set -- "$@" "$src/$f"
    done
  fi
  # {{{ opus
  if [ "$pkg" = opus ]; then
    set -- "$@" "$opus.$variant.celt.o" "$opus.$variant.silk.o" "$opus.$variant.opus.o"
  fi
  # }}}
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
    return 1
  fi
}

# {{{ sqlite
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
# }}}

# {{{ ffmpeg
# A test program in so many processes side by side, each of which takes the next test that no other has: a test alone may
# take 10 s. It passes when all of them do. (`part` is a variable of `piece`, which may be waiting for this.)
ffmpeg_parts() { # program 1 2 3...
  program=$1
  shift
  mkdir "$program.shared" || return 1
  films=""
  if [ "$#" -gt 1 ]; then
    films="$program.films"
    mkdir "$films" || return 1
    if ! $runner "$program" --make-films "$films" >"$program.films.log" 2>&1; then
      cat "$program.films.log"
      return 1
    fi
  fi
  part_pids=""
  for process in "$@"; do
    $runner "$program" "$program.shared" ${films:+"$films"} >"$program.$process.log" 2>&1 &
    part_pids="$part_pids $!"
  done
  parts_rc=0
  for pid in $part_pids; do
    wait "$pid" || parts_rc=1
  done
  for process in "$@"; do
    cat "$program.$process.log"
  done
  return "$parts_rc"
}

# What takes a program of its own: the bridge with libraries of another major version than its headers, and, on Linux, with
# drivers of NVIDIA that are missing, old, half there or lying, which three libraries play.
ffmpeg_small() {
  native="$ROOT/packages/ffmpeg/native"
  small="$WORK/ffmpeg_small"
  set -- $CC -std=c11 -O0 -Wall -Wextra -Werror
  # shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
  "$@" $FFMPEG_CFLAGS -c "$native/pion_ffmpeg.c" -o "$small.o" &&
    "$@" $ffmpeg_link_flags "$small.o" "$native/pion_ffmpeg_version_test.c" $(libs_for ffmpeg) -o "$small.versions" || return 1
  if [ "$OS" = Linux ]; then
    mkdir "$small.driver" || return 1
    for lib in cuda nvcuvid nvidia-encode; do
      "$@" -shared -fPIC -Wl,-soname,lib$lib.so.1 "$native/pion_ffmpeg_driver_fake.c" -o "$small.driver/lib$lib.so.1" || return 1
    done
    # shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
    "$@" $ffmpeg_link_flags "$small.o" "$native/pion_ffmpeg_driver_test.c" $(libs_for ffmpeg) -o "$small.nvidia" || return 1
  fi
  release_slot
  "$small.versions" && { [ "$OS" != Linux ] || "$small.nvidia" "$small.driver"; }
}

# The bridge as the browser's engine includes it (packages/ffmpeg/web), which CI does not build.
ffmpeg_for_web() {
  # shellcheck disable=SC2086 # word-split flag lists on purpose
  $CC -std=c11 -fsyntax-only -D__EMSCRIPTEN__ -Wall -Wextra -Werror $FFMPEG_CFLAGS "$ROOT/packages/ffmpeg/native/pion_ffmpeg.c"
}

ffmpeg_link_flags=""
if [ "$OS" = Linux ]; then ffmpeg_link_flags="-Wl,--allow-shlib-undefined"; fi

ffmpeg_compile() { # unit flags...
  unit=$1
  shift
  # What nobody set then holds a pattern: as an index of a table it leads out of it, which ASan sees.
  unset_is=-ftrivial-auto-var-init=pattern # GCC 12, Clang 8
  if [ "$variant" = asan ] && [ "$unit" = pion_ffmpeg ] && $CC $unset_is -x c -fsyntax-only /dev/null 2>/dev/null; then
    set -- "$@" "$unset_is"
  fi
  # shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
  $CC -std=c11 "$@" -Wall -Wextra -Werror $(defs_for ffmpeg) $FFMPEG_CFLAGS \
    -c "$ROOT/packages/ffmpeg/native/$unit.c" -o "$bin.$unit.o" >"$bin.$unit.log" 2>&1
}

# The files of tests are not optimized: compiling 45k lines at -Og costs ~18-20 CPU-s more than -O0 across the three
# builds while saving <2 s of runtime; the few hot pixel/CRC loops carry targeted O2 attributes instead. Nor does UBSan
# look at them, which takes it as long again: only at the bridge.
ffmpeg_test_flags="-O0 -fno-sanitize=undefined"

# `net`: reading and writing over the network, with servers of its own on the loopback interface (TCP only).
# `device`: cameras, microphones and screens that the test plays itself, with clocks of their own.
ffmpeg_beside() { # net|device "1 2 3" flags...
  beside=$1
  parts=$2
  shift 2
  beside_flags=$ffmpeg_test_flags
  if [ "$variant" = o2 ] && [ "$beside" = device ]; then
    beside_flags="-O2 -fno-sanitize=undefined"
  fi
  # shellcheck disable=SC2086 # word-split flag lists on purpose
  if ! ffmpeg_compile "pion_ffmpeg_${beside}_test" "$@" $beside_flags; then
    cat "$bin.pion_ffmpeg_${beside}_test.log"
    return 1
  fi
  # shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
  $CC "$@" $ffmpeg_link_flags "$bin.pion_ffmpeg.o" "$bin.pion_ffmpeg_${beside}_test.o" $(libs_for ffmpeg) -o "${bin}_$beside" &&
    ffmpeg_parts "${bin}_$beside" $parts
}

# One build of the bridge, linked into its tests and into those of `ffmpeg_beside`. For sanitizers `-Og` (matching
# `aio_one`) cuts bridge compile CPU by ~35% vs `-O1` (-18 CPU-s across ASan+TSan) for a ~13 CPU-s net win.
ffmpeg_one() { # flags... (`variant`, `bin` and `log` are those of `run_one`)
  runner=""
  parts="1 2 3"
  case "$variant" in
    asan)
      parts="1 2 3" # LPT HEAVY markers balance the 3 parts without oversubscribing 4-vCPU runners
      # GCC then calls a function for each check: it is done in less time, and the tests take no longer.
      case "$($CC --version)" in
        *"Free Software Foundation"*)
          set -- "$@" --param asan-instrumentation-with-call-threshold=0
          ffmpeg_test_flags="$ffmpeg_test_flags --param asan-instrumentation-with-call-threshold=0"
          ;;
      esac
      ;;
    tsan)
      parts="1 2"
      runner=$TSAN_RUN
      ;;
  esac
  if [ "$variant" != o2 ]; then set -- "$@" -Og; fi
  ffmpeg_compile pion_ffmpeg "$@" &
  bridge=$!
  compiled=0
  # shellcheck disable=SC2086 # word-split flag lists on purpose
  ffmpeg_compile pion_ffmpeg_test "$@" $ffmpeg_test_flags || compiled=1
  wait "$bridge" || compiled=1
  cat "$bin".pion_ffmpeg*.log >"$log"
  # shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
  if [ "$compiled" = 0 ] &&
    $CC "$@" $ffmpeg_link_flags "$bin.pion_ffmpeg.o" "$bin.pion_ffmpeg_test.o" $(libs_for ffmpeg) -o "$bin" >>"$log" 2>&1; then
    piece "$WORK/ffmpeg_net.$variant" ffmpeg_beside net "1 2 3" "$@" &
    net=$!
    piece "$WORK/ffmpeg_device.$variant" ffmpeg_beside device 1 "$@" &
    device=$!
    release_slot
    # shellcheck disable=SC2086 # word-split the list on purpose
    if run_test ffmpeg ffmpeg_parts "$bin" $parts >>"$log" 2>&1; then
      echo "ok   ffmpeg $variant: $(tail -n 1 "$log")"
      besides=0
      wait "$net" || besides=1
      wait "$device" || besides=1
      times >"$bin.times" # not into a pipe, which would count for itself
      cpu=$(sed -n 's/^model name[^:]*: //p' /proc/cpuinfo 2>/dev/null | head -n 1)
      echo "     ffmpeg $variant: $(sed -n 2p "$bin.times" | tr ms '  ' | awk '{printf "%.0f", $1 * 60 + $2 + $3 * 60 + $4}') s of the processors${cpu:+, $cpu}"
      return "$besides"
    fi
    wait "$net" || :
    wait "$device" || :
  else
    for unit in net device; do
      echo "not built" >"$WORK/ffmpeg_$unit.$variant.log"
      touch "$WORK/ffmpeg_$unit.$variant.error"
    done
  fi
  echo "FAIL ffmpeg $variant" >"$bin.failed"
  echo "FAIL ffmpeg $variant"
  return 1
}
# }}}

# {{{ fs_ops
# fs_ops on a platform without a watcher (iOS, BSDs): that fallback, built and run here.
fs_ops_no_watch() {
  # shellcheck disable=SC2046 # word-split flag lists on purpose
  $CC -std=c11 -O2 -Wall -Wextra -Werror $(defs_for fs_ops) -DPION_FS_OPS_NO_WATCH "$ROOT/packages/fs_ops/native/pion_fs_ops.c" \
    "$ROOT/packages/fs_ops/native/pion_fs_ops_test.c" $(libs_for fs_ops) -o "$WORK/fs_ops_no_watch" &&
    release_slot && "$WORK/fs_ops_no_watch" watch
}
# }}}

# {{{ opus
# opus: the three units of the vendored libopus are compiled once per variant, each its own object; the o2 ones
# are also "the" host copy of the link modes.
opus_units() { # variant flags...
  variant=$1
  shift
  for unit in celt silk opus; do
    # shellcheck disable=SC2086 # word-split flag lists on purpose
    submit opus piece "$opus.$variant.$unit" $CC -std=c11 "$@" $OPUS_INC \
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
# }}}

# {{{ gpu
gpu_objects() {
  bin="$WORK/gpu_$1"
  shift
  src="$ROOT/packages/gpu/native"
  set -- -std=c11 "$@" -Wall -Wextra -Werror -DPION_GPU_TESTING
  submit gpu piece "$bin.core" $CC "$@" -c "$src/pion_gpu.c" -o "$bin.core.o"
  submit gpu piece "$bin.metal" $CC "$@" -fobjc-arc -c "$src/pion_gpu_metal.m" -o "$bin.metal.o"
}

gpu_tests() {
  bin="$WORK/gpu_$1"
  if [ -f "$bin.core.error" ] || [ -f "$bin.metal.error" ]; then
    echo "FAIL gpu $1" >"$bin.failed"
    echo "FAIL gpu host-$1" >"$WORK/gpu_host_$1.failed"
    cat "$bin.core.log" "$bin.metal.log" >"$bin.log"
    cp "$bin.log" "$WORK/gpu_host_$1.log"
  else
    submit gpu run_one gpu "$@"
    submit gpu gpu_host_variant "$@"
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
    return 1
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
    return 1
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
    return 1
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
    return 1
  fi
}
# }}}

# iOS SDK compile gate (macOS with Xcode): verify every system-SDK [link.ios]
# C / Objective-C source builds cleanly under -Wall -Wextra -Werror against both
# iPhoneSimulator and iPhoneOS SDKs so macOS-only headers like <sys/vnode.h>
# cannot regress iOS targets.
ios_sdk_ready() {
  sim_sdk=$(xcrun --sdk iphonesimulator --show-sdk-path 2>/dev/null || true)
  ios_sdk=$(xcrun --sdk iphoneos --show-sdk-path 2>/dev/null || true)
  if [ -z "$sim_sdk" ] || [ -z "$ios_sdk" ]; then
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
      echo "missing iphonesimulator or iphoneos SDK on macOS CI" >"$WORK/ios_sdk.log"
      echo "FAIL ios-sdk compile" >"$WORK/ios_sdk.failed"
      echo "FAIL ios-sdk compile"
    else
      echo "skip ios-sdk compile: Xcode iOS SDK not installed"
    fi
    return
  fi
  ios_cc=$(xcrun --sdk iphonesimulator -f clang)
  ios_count=0
}

ios_package() { # pkg
  if [ -z "${ios_cc:-}" ]; then return 0; fi
  # {{{ gpu
  if [ "$1" = gpu ]; then
    ios_source gpu gpu_metal "$ROOT/packages/gpu/native/pion_gpu_metal.m" -fobjc-arc
  fi
  # }}}
  case "$1" in
    # {{{ opus
    opus)
      ios_source opus opus "$ROOT/packages/opus/native/pion_opus.c" -std=c11 -DPION_OPUS_BUNDLED
      # The vendored units: the headers and declarations they meet in the iOS SDKs (their code is the macOS one).
      for unit in celt silk opus; do
        # shellcheck disable=SC2086 # word-split flag lists on purpose
        ios_source opus "opus_$unit" "$ROOT/packages/opus/native/pion_opus_$unit.c" -std=c11 -w -fsyntax-only $OPUS_INC
      done ;;
    # }}}
    aio) ios_source aio aio "$ROOT/packages/aio/native/pion_aio.c" -std=c11 -fsyntax-only -Wno-unused-command-line-argument ;; # no assembly there: it has no `Fibers`; Xcode 27 minds the `-c`
    zstd) ;; # its library is not in the iOS SDK
    ffmpeg) ;; # nor is FFmpeg
    updater_sys) ;; # an app of iOS is updated by its store alone
    *)
      ios_source "$1" "$1" "$ROOT/packages/$1/native/pion_$1.c" -std=c11 ;;
  esac
}

ios_source() { # pkg name source flags...
  ios_count=$((ios_count + 1))
  ios_pkg=$1
  ios_out=$WORK/ios_sdk.$2
  ios_src=$3
  shift 3
  submit "$ios_pkg" piece "$ios_out.sim" "$ios_cc" -isysroot "$sim_sdk" -target arm64-apple-ios16.0-simulator "$@" -O2 -Wall -Wextra -Werror -c "$ios_src" -o "$ios_out.sim.o"
  submit "$ios_pkg" piece "$ios_out.ios" "$ios_cc" -isysroot "$ios_sdk" -target arm64-apple-ios16.0 "$@" -O2 -Wall -Wextra -Werror -c "$ios_src" -o "$ios_out.ios.o"
}

# This script as package $1 sees it: without what belongs to other packages (see the top). A marker that is not
# closed, not opened or names no package is an error.
script_for() {
  awk -v self="$1" -v all="$ALL_PKGS" '
    BEGIN { n = split(all, names, " "); for (i = 1; i <= n; i++) known[names[i]] = 1 }
    function bad(why) { print FILENAME ":" FNR ": " why >"/dev/stderr"; failed = 1; exit 1 }
    /^ *# [{][{][{]/ { if (owner != "" || NF != 3 || !($3 in known)) bad("bad package marker"); owner = $3; next }
    /^ *# [}][}][}]/ { if (owner == "") bad("no package part to close"); owner = ""; next }
    owner != "" && owner != self { next }
    /^ALL_PKGS=/ { next } # another package in the list changes nothing for this one
    /^ *[a-z_0-9]+[)] .*;;( #.*)?$/ { name = $1; sub(/[)].*/, "", name); if (name in known && name != self) next }
    { print }
    END { if (!failed && owner != "") bad("package part is not closed") }
  ' "$ROOT/scripts/c-suite.sh"
}

# Installed dpkg versions matching any pattern, sorted; missing or uninstalled packages are ignored.
dpkg_vers() {
  command -v dpkg-query >/dev/null 2>&1 || return 0
  dpkg-query -W -f='${db:Status-Abbrev}\t${Package}\t${Version}\n' "$@" 2>/dev/null |
    awk -F '\t' '$1 ~ /^ii/ { print $2 "\t" $3 }' | LC_ALL=C sort || true
}

# What the result of every package depends on beside its own sources and this script.
suite_env() {
  uname -srm
  $CC --version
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
    # Not the runner image's own version nor the full `dpkg-query -W` list: weekly image bumps and unrelated apt
    # packages (e.g. Xvfb / PulseAudio for ffmpeg_devices) otherwise invalidate every package's cache at once.
    # Cover only the shared C / sanitizer runtime here; each package hashes its own libraries in `pkg_env`.
    dpkg_vers libc6 libc6-dev linux-libc-dev 'libgcc-s*' 'libstdc++*' 'libasan*' 'libtsan*' 'libubsan*' 'libclang-rt*'
  fi
}

# What it depends on for package $1 alone: its own env toggles and libraries.
# Keep each arm on one line so `script_for` drops it for every other package.
pkg_env() {
  case "$1" in
    aio) echo "uring=${PION_AIO_REQUIRE_URING:-}"; cat bench/rt.c ;; # `aio_plain`
    audio_loopback) [ "$OS" = Darwin ] || dpkg_vers 'libpulse0*' ;;
    audio_out) [ "$OS" = Darwin ] || dpkg_vers 'libpulse0*' 'libasound2*' ;;
    # shellcheck disable=SC2086 # word-split $FFMPEG_LIBS on purpose
    ffmpeg) echo "ffmpeg=$FFMPEG_FLAGS $(pkg-config --modversion $FFMPEG_LIBS 2>/dev/null | tr '\n' ' ')"; [ "$OS" = Darwin ] || dpkg_vers 'libavfilter*' 'libavformat*' 'libavcodec*' 'libavutil*' 'libswscale*' 'libswresample*' ;;
    gpu) echo "gpu=${PION_GPU_REQUIRE_DEVICE:-}"; [ "$OS" = Darwin ] || dpkg_vers 'libegl*' 'libgles*' 'libgl1-mesa*' 'libglx-mesa*' 'libllvm*' 'mesa-*' ;;
    keyring) [ "$OS" = Darwin ] || dpkg_vers 'libsecret*' 'libglib2.0*' ;;
    opus) echo "opus=$OPUS_SYS"; [ "$OS" = Darwin ] || [ -z "$OPUS_SYS" ] || dpkg_vers 'libopus*' ;;
    sqlite) [ "$OS" = Darwin ] || dpkg_vers 'libsqlite3*' ;;
    sysproxy) [ "$OS" = Darwin ] || dpkg_vers 'libglib2.0*' ;;
    zstd) echo "zstd=$ZSTD_FLAGS"; [ "$OS" = Darwin ] || dpkg_vers 'libzstd*' ;;
  esac
}

passed_key() { # pkg
  (
    cd "$ROOT/packages/$1"
    cat "$WORK/env.sum" "$WORK/$1.script"
    pkg_env "$1"
    find native -type f | LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256
  ) | shasum -a 256 | cut -d ' ' -f 1
}

# Whether a file is the whole record of a pass (see `record_passed`) under its own name, made in the last 14 days before
# `now`. Five minutes ahead is another machine's clock, more is no date. It starts no process: there is a record for each
# pass of two weeks, and nothing is compiled before this.
pass_holds() { # file
  read -r key at run id <"$1" || return 1
  [ "$key" = "${1##*/}" ] && [ "$run" = run ] && [ -n "$id" ] || return 1
  case "$at" in ''|*[!0-9]*|0*|???????????*) return 1 ;; esac
  age=$((now - at))
  [ "$age" -ge -300 ] && [ "$age" -lt 1209600 ]
}

# Drops from PKGS every package with a recorded pass, and lists the keys to record in $WORK/keys.
reuse_passed() {
  mkdir -p "$C_SUITE_PASSED"
  now=$(date +%s)
  for file in "$C_SUITE_PASSED"/*; do
    if [ -f "$file" ] && ! pass_holds "$file"; then rm -f "$file"; fi
  done
  suite_env | shasum -a 256 >"$WORK/env.sum"
  : >"$WORK/keys"
  left=""
  for pkg in $PKGS; do
    { script_for "$pkg" >"$WORK/$pkg.script" && passed_key "$pkg" >"$WORK/$pkg.key"; } &
  done
  wait
  for pkg in $PKGS; do
    read -r key <"$WORK/$pkg.key" || exit 2
    key="$pkg-$key"
    if [ -f "$C_SUITE_PASSED/$key" ]; then
      echo "same $pkg: passed before on the same inputs ($(cut -d ' ' -f 3- "$C_SUITE_PASSED/$key"))"
    else
      echo "$key" >>"$WORK/keys"
      left="$left $pkg"
    fi
  done
  PKGS=$left
}

# Records the pass of package $1 once all its workers have succeeded: whichever ends last does it, so that a run that is
# cut short, or fails in another package, keeps it.
record_passed() {
  if [ -z "${C_SUITE_PASSED:-}" ] || [ -e "$WORK/todo/$1.all" ]; then
    return 0
  fi
  for left in "$WORK/todo/$1".*; do
    if [ -e "$left" ]; then return 0; fi
  done
  while read -r key; do
    case "$key" in
      "$1"-*)
        # Whole or not at all: CI may pack the directory while the suite still runs. The new file is beside it, not in
        # it, and on the same file system.
        record=$(mktemp "${C_SUITE_PASSED%/}.XXXXXX")
        echo "$key $(date +%s) run ${GITHUB_RUN_ID:-local}" >"$record"
        mv -f "$record" "$C_SUITE_PASSED/$key" ;;
    esac
  done <"$WORK/keys"
}

# Marks that every worker of package $1 has been submitted, so it can be recorded as soon as all of them pass. On macOS
# its iOS compiles are the last ones; with no SDK for them nothing is recorded in CI.
package_submitted() {
  if [ "$OS" = Darwin ]; then ios_package "$1"; fi
  if [ -e "$WORK/ios_sdk.failed" ]; then return 0; fi
  rm -f "$WORK/todo/$1.all"
  record_passed "$1"
}

has() {
  case " $PKGS " in
    *" $1 "*) return 0 ;;
    *) return 1 ;;
  esac
}

# -g1: line tables are all a sanitizer report needs, and take less compile and link time than -g.
variants() {
  "$@" tsan -O1 -g1 -fsanitize=thread
  "$@" asan -O1 -g1 -fsanitize=address,undefined -fno-sanitize-recover=undefined
  "$@" o2 -O2
}

T0=$(date +%s)
rc=0
pids=""
# {{{ sqlite
sql="$WORK/sqlite_link"
# }}}
# {{{ opus
opus="$WORK/opus_link"
# }}}
if [ -n "${C_SUITE_PASSED:-}" ]; then
  reuse_passed
fi
for pkg in $PKGS; do
  : >"$WORK/todo/$pkg.all"
done
if [ "$OS" = Darwin ]; then
  ios_sdk_ready
fi
# {{{ udp
udp_done() {
  [ -n "${C_SUITE_UDP_DONE:-}" ] || return 0
  for left in "$WORK"/udp_active.*; do
    if [ -e "$left" ]; then return 0; fi
  done
  : >"$C_SUITE_UDP_DONE"
}

udp_one() { # variant flags...
  tag="$WORK/udp_active.$1"
  rc_u=0
  run_one udp "$@" || rc_u=$?
  rm -f "$tag"
  udp_done
  return "$rc_u"
}

# The udp test binaries run one at a time (see `run_test`), so their runs form the longest chain of the suite.
# Build them first: that chain then overlaps the other packages' builds and is not left alone at the end.
if has udp; then
  for v in tsan asan o2; do : >"$WORK/udp_active.$v"; done
  variants submit udp udp_one
  package_submitted udp
else
  udp_done
fi
# }}}
# {{{ ffmpeg
# ffmpeg is the heaviest suite by far: start it right after udp, with asan first (it runs every ONE_THREAD test too
# and is otherwise the last variant to finish), so its builds and tests overlap everything else.
if has ffmpeg; then
  submit ffmpeg run_one ffmpeg asan -O1 -g1 -fsanitize=address,undefined -fno-sanitize-recover=undefined
  submit ffmpeg run_one ffmpeg o2 -O2
  submit ffmpeg run_one ffmpeg tsan -O1 -g1 -fsanitize=thread
  submit ffmpeg piece "$WORK/ffmpeg_small.o0" ffmpeg_small
  submit ffmpeg piece "$WORK/ffmpeg_for_web.syntax" ffmpeg_for_web
  package_submitted ffmpeg
fi
# }}}
# Collect prerequisite PIDs separately so linking never waits for tests.
# {{{ opus
if has opus; then
  tests=$pids
  pids=""
  variants opus_units
  for obj in ext bridge test; do
    submit opus piece "$opus.$obj" opus_compile "$obj"
  done
  opus_objs=$pids
  pids=$tests
fi
# }}}
# {{{ sqlite
if has sqlite; then
  submit sqlite run_one sqlite tsan -O1 -g1 -fsanitize=thread
fi
# }}}
# {{{ keyring
# Start the fsync-heavy file backend early so it overlaps later builds.
if [ "$OS" != Darwin ] && has keyring; then
  variants submit keyring run_one keyring
  package_submitted keyring
fi
# }}}
# {{{ sqlite
if has sqlite; then
  tests=$pids
  pids=""
  for obj in copy ext bridge bridge_ext test; do
    submit sqlite piece "$sql.$obj" sqlite_compile "$obj"
  done
  sql_objs=$pids
  pids=$tests
fi
# }}}
# {{{ gpu
if has gpu; then
  if [ "$OS" = Darwin ]; then
    tests=$pids
    pids=""
    variants gpu_objects
    gpu_objs=$pids
    pids=$tests
    submit gpu gpu_host_only
  else
    variants submit gpu run_one gpu
    variants submit gpu gpu_host_gles3_variant
    submit gpu gpu_host_only_gles3
    package_submitted gpu
  fi
fi
# }}}
# {{{ sqlite
if has sqlite; then
  submit sqlite run_one sqlite asan -O1 -g1 -fsanitize=address,undefined -fno-sanitize-recover=undefined
  submit sqlite run_one sqlite o2 -O2
  join_jobs "$sql_objs"
  if ! ls "$sql".*.error >/dev/null 2>&1; then
    for mode in embedded external external_sys conflict; do
      submit sqlite piece "$sql.$mode" sqlite_link "$mode"
    done
    package_submitted sqlite
  fi
fi
# }}}
# {{{ opus
if has opus; then
  join_jobs "$opus_objs"
  if ! ls "$opus".*.error >/dev/null 2>&1; then
    variants submit opus run_one opus
    for mode in external ${OPUS_SYS:+external_sys} conflict; do
      submit opus piece "$opus.$mode" opus_link "$mode"
    done
    package_submitted opus
  fi
fi
# }}}
# {{{ gpu
if [ "$OS" = Darwin ] && has gpu; then
  join_jobs "$gpu_objs"
  variants gpu_tests
  package_submitted gpu
fi
# }}}
# {{{ fs_ops
if has fs_ops; then
  submit fs_ops piece "$WORK/fs_ops_no_watch.o2" fs_ops_no_watch
fi
# }}}
# {{{ aio
if [ "$OS" = Linux ] && has aio; then # it is the same C on macOS
  submit aio piece "$WORK/aio_plain.asan" aio_plain
fi
if [ "$OS" = Darwin ] && has aio; then # no Mac here has such a processor
  submit aio piece "$WORK/aio_intel.o2" $CC -arch x86_64 -std=c11 -O2 -Wall -Wextra -Werror \
    -c "$ROOT/packages/aio/native/pion_aio.c" -o "$WORK/aio_intel.o"
fi
# }}}
for pkg in $PKGS; do
  case "$pkg" in
    udp|sqlite|opus|gpu) continue ;;
    ffmpeg) continue ;;
    keyring) if [ "$OS" != Darwin ]; then continue; fi ;;
  esac
  variants submit "$pkg" run_one "$pkg"
  package_submitted "$pkg"
done
join_jobs "$pids"
# {{{ sqlite
if has sqlite; then
  summarize "$sql" "sqlite link-modes" "embedded + external (host copy, system) + conflict refused"
fi
# }}}
# {{{ opus
if has opus; then
  summarize "$opus" "opus link-modes" "embedded (o2) + external (host copy${OPUS_SYS:+, system}) + conflict refused"
fi
# }}}
# {{{ ffmpeg
if has ffmpeg; then
  summarize "$WORK/ffmpeg_small" "ffmpeg versions and drivers" "$(sed 's/^pion_ffmpeg: //' "$WORK/ffmpeg_small.o0.log" | paste -sd , -)"
  summarize "$WORK/ffmpeg_for_web" "ffmpeg for the browser" "the bridge compiles without what the browser has not"
  summarize "$WORK/ffmpeg_net" "ffmpeg network" "servers near and far, honest and not (o2, asan, tsan)"
  summarize "$WORK/ffmpeg_device" "ffmpeg devices" "clocks that drift, silent, slow and unplugged devices (o2, asan, tsan); o2 $(
    grep -ho 'in [0-9.]* s, [0-9.]* s of it the clocks' "$WORK/ffmpeg_device.o2.log")"
fi
# }}}
# {{{ fs_ops
if has fs_ops; then
  summarize "$WORK/fs_ops_no_watch" "fs_ops no-watch" "a platform without a watcher says Unsupported"
fi
# }}}
# {{{ aio
if [ "$OS" = Linux ] && has aio; then
  summarize "$WORK/aio_plain" "aio plain" "nothing undefined without what is there for the tests"
fi
if [ "$OS" = Darwin ] && has aio; then
  summarize "$WORK/aio_intel" "aio for an Intel Mac" "compiles"
fi
# }}}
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
exit "$rc"
