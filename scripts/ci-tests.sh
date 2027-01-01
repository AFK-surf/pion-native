#!/bin/sh
# The checks of the Linux and macOS CI jobs, overlapped with a C suite that is already running (`scripts/c-suite.sh`,
# started by an earlier step so that it also uses the time in which the job downloads its toolchain).
#
#   sh scripts/ci-tests.sh <dir>
#
# <dir>/c-suite.log is the output of the C suite and <dir>/c-suite.rc its exit status, written once it has ended. When
# the caller sets C_SUITE_UDP_DONE=<dir>/c-suite-udp.done for scripts/c-suite.sh, that marker is written once the udp C
# test is skipped or done. On Linux the packages of the system are still being installed (<dir>/packages.log), which the
# C suite waits for too; <dir>/packages.want names them, and <dir>/packages.rc is written once they are there. Only what
# needs none of them begins before that. PIONC is the compiler. Exits non-zero if anything fails, the C suite included,
# and prints every log.
#
# CI_CC (Linux) is a directory with C that was compiled before (scripts/ci-cc.sh): what is in there is not compiled again,
# and what several programs want at the same time is compiled once.
# CI_GCC11 (Linux) is one with the packages of GCC 11 (scripts/ci-apt.sh), for `aio_gcc11`.
#
# Some runs look at the clock:
# - UDP_PKGS (`udp`, `seep_p2p`, `seep_node`): they wait for the udp C test (`c-suite-udp.done`, or `c-suite.rc` as
#   fallback), which floods the loopback interface; macOS then silently drops datagrams of other processes (see `run_test`
#   in c-suite.sh);
# - after them LATE_E2E (`packages/tcp/e2e/threads`, `packages/seep_runtime/e2e/threads`, whose relays have limits of 2 to
#   3 s), `packages/ffmpeg/e2e/net`, `scripts/web-check/share.test.mjs` + `packages/ffmpeg/web/test/own.test.mjs` (whose
#   multi-worker Node harness has a 15 s timeout), and the screen and the sound (`run_devices`, `record_both`), which
#   measure live capture clocks. When C_SUITE_PASSED is set, the screen and the sound are skipped on identical inputs
#   just like scripts/c-suite.sh.
# On Linux they run as soon as they are built (`clocked`), whatever else goes on: side by side, since they do little but
# wait, and each gets a processor before all else that wants one (`first`). A datagram is lost only where its own socket
# is full.
# On macOS UDP_PKGS wait for all other tests and the others for the end of the C suite too, and only their builds overlap
# earlier work. The tests of UDP_PKGS are one program there, and the others run one after the other, since the datagrams
# of one would be lost by another.
set -eu

DIR=$1
UDP_PKGS="udp seep_p2p seep_node"
LATE_E2E="tcp seep_runtime"
T0=$(date +%s)

say() {
  echo "[$(($(date +%s) - T0))s] $*"
}

ok_json() { # command...
  out=$("$@") || { printf '%s\n' "$out"; return 1; }
  printf '%s\n' "$out"
  case "$out" in *'"ok":true'*) ;; *) return 1 ;; esac
}

no_failed() { # command...
  out=$(ok_json "$@") || { printf '%s\n' "$out"; return 1; }
  printf '%s\n' "$out"
  case "$out" in *'"failed":0'*) ;; *) return 1 ;; esac
}

# Linux installs its packages meanwhile (see above). Some of them an image may have from the start, and then they are not
# in packages.want. Never look for a file of theirs instead: it is there before the package is whole.
packages_ready() { # [package..]: all of them without one
  [ "$(uname -s)" = Linux ] || return 0
  if [ $# -gt 0 ] && [ -e "$DIR/packages.want" ]; then
    missing=""
    for package in "$@"; do
      case " $(cat "$DIR/packages.want") " in *" $package "*) missing=1 ;; esac
    done
    [ -n "$missing" ] || return 0
  fi
  while [ ! -e "$DIR/packages.rc" ]; do sleep 0.2; done
  [ "$(cat "$DIR/packages.rc")" = 0 ] || { cat "$DIR/packages.log"; echo "the system's packages are not installed"; return 1; }
}

# Runs a command in the background with a log of its own; `finish` waits for all of them and prints the logs.
start() { # name command...
  name=$1
  shift
  (
    me=$name # what the command starts itself changes that one
    began=$(date +%s)
    status=0
    "$@" || status=$?
    echo "$me: $(($(date +%s) - began))s"
    exit "$status"
  ) >"$DIR/$name.log" 2>&1 &
  jobs="$jobs $name:$!"
}

# What looks at the clock: side by side and before all else on Linux, else one after the other.
late() { # name command...
  if [ "$(uname -s)" = Linux ]; then
    name=$1
    shift
    start "$name" first "$@"
  else
    start "$@"
    finish
  fi
}
first() { # command...
  [ -z "${GITHUB_ACTIONS:-}" ] || sudo -n renice -n -15 -p "$(exec sh -c 'echo $PPID')" >/dev/null
  "$@"
}

finish() {
  failed=""
  for job in $jobs; do
    wait "${job#*:}" || failed="$failed ${job%:*}"
  done
  for job in $jobs; do
    echo "== ${job%:*}"
    cat "$DIR/${job%:*}.log"
  done
  jobs=""
  if [ -n "$failed" ]; then
    say "FAIL:$failed"
    rc=1
  fi
}

# ffmpeg, ffmpeg_stream and ffmpeg_devices are no workspace members, since they need FFmpeg's libraries: only the Linux
# job installs them. Nor is whisper, which needs its engine: here it is only checked, whisper.yml runs it. Nor is
# audio_stems, whose engine is for Macs alone: its tests bring one of their own.
with_ffmpeg() { [ "$(uname -s)" = Linux ]; }

check_fmt() {
  ok_json "$PIONC" fmt --check --json . && ok_json "$PIONC" fmt --check --json packages/ffmpeg &&
    ok_json "$PIONC" fmt --check --json packages/ffmpeg_stream &&
    ok_json "$PIONC" fmt --check --json packages/ffmpeg_devices &&
    ok_json "$PIONC" fmt --check --json packages/ffmpeg_player &&
    ok_json "$PIONC" fmt --check --json packages/whisper &&
    ok_json "$PIONC" fmt --check --json packages/ocr &&
    ok_json "$PIONC" fmt --check --json packages/audio_stems &&
    ok_json "$PIONC" fmt --check --json examples/player
}

# That each entry of index/ says what its package says: else no tag is pushed after the merge (tag.yml).
check_release_tags() {
  sh scripts/release-tags.sh check && sh scripts/release-tags-test.sh
}

# That only a release writes into the tables of what a program may notice. GitHub merges a pull request into its base before
# it is tested, so the base is the commit before; only the Linux job fetches that one.
check_changes() {
  python3 -B scripts/test_changes.py || return 1
  if [ "${GITHUB_EVENT_NAME:-}" = pull_request ] && [ "$(uname -s)" = Linux ]; then
    python3 -B scripts/changes.py --check HEAD^1
  fi
}

check() {
  ok_json "$PIONC" check --json . &&
    ok_json "$PIONC" check --json packages/aio/examples/echo &&
    ok_json "$PIONC" check --json packages/aio/examples/fetch || return 1
  if [ "$(uname -s)" = Linux ]; then
    ok_json "$PIONC" check --json packages/whisper &&
      ok_json "$PIONC" check --json packages/whisper/e2e/hear &&
      ok_json "$PIONC" check --json packages/whisper/e2e/download &&
      ok_json "$PIONC" check --json packages/whisper/e2e/start &&
      ok_json "$PIONC" check --json packages/ocr &&
      ok_json "$PIONC" check --json packages/audio_stems &&
      ok_json "$PIONC" check --target wasm32 --json packages/gpu &&
      ok_json "$PIONC" check --target wasm32 --json packages/gpu/wasm_smoke
  fi
}

# No C is compiled for a check, so FFmpeg need not be there yet.
check_ffmpeg() {
  for dir in packages/ffmpeg packages/ffmpeg/examples/transcode packages/ffmpeg/examples/cut \
    packages/ffmpeg/examples/outputs packages/ffmpeg/examples/pieces packages/ffmpeg/examples/burn \
    packages/ffmpeg/examples/live packages/ffmpeg/e2e/docs packages/ffmpeg/e2e/options packages/ffmpeg/e2e/text \
    packages/ffmpeg_stream packages/ffmpeg_stream/e2e/docs \
    packages/ffmpeg_devices packages/ffmpeg_devices/e2e/docs packages/ffmpeg_devices/examples/record \
    packages/whisper/e2e/docs packages/audio_stems/examples/stems examples/player; do
    ok_json "$PIONC" check --json "$dir" || return 1
  done
}

# Fails when the C of a program that was just built is compiled again: pionc keeps none that has a flag it does not know.
c_is_kept() { # program; asked twice, since a directory of headers that changes meanwhile is a reason too
  for _ in 1 2; do
    again=$(PION_CAS_TRACE=1 "$PIONC" build -o "$DIR/again-$(basename "$1")" "$1" 2>&1) || break
    c=$(printf '%s\n' "$again" | grep 'cstub=') || break
    case "$c" in *' MISS '*) ;; *) return 0 ;; esac
  done
  printf '%s\n' "$again"
  return 1
}

run_ffmpeg() {
  no_failed "$PIONC" test --json packages/ffmpeg &&
    ok_json "$PIONC" test --json packages/ffmpeg/examples/remote &&
    "$PIONC" run packages/ffmpeg/e2e/threads &&
    c_is_kept packages/ffmpeg/e2e/threads
}

run_ffmpeg_stream() {
  no_failed "$PIONC" test --json packages/ffmpeg_stream &&
    ok_json "$PIONC" test --json packages/ffmpeg_stream/examples/play &&
    "$PIONC" run packages/ffmpeg_stream/e2e/threads
}

run_ffmpeg_player() {
  ok_json "$PIONC" check --json packages/ffmpeg_player &&
    ok_json "$PIONC" test --json packages/ffmpeg_player/e2e/docs &&
    no_failed "$PIONC" test --json packages/ffmpeg_player
}

# Who asks for the system's FFmpeg and has none is told what to install. The macOS check runs in ffmpeg-macos.yml.
# libavdevice is the system's, so a program that uses it beside the FFmpeg that packages/ffmpeg brings along must not link,
# and the error has to say what to write. ffmpeg_devices has written that itself, and its tests link. They come first, so
# that its C is compiled only once.
run_ffmpeg_devices() {
  no_failed "$PIONC" test --json packages/ffmpeg_devices && ffmpeg_twice
}
ffmpeg_twice() {
  t="$DIR/twice"
  mkdir -p "$t/src"
  cat >"$t/pion.toml" <<EOF
[package]
name = "twice"
version = "0.1.0"
[dependencies]
ffmpeg = { path = "$PWD/packages/ffmpeg" }
ffmpeg_devices = { path = "$PWD/packages/ffmpeg_devices" }
EOF
  # `access` needs nothing of FFmpeg, so no other name that is missing can stop the linker here.
  cat >"$t/src/main.pion" <<'EOF'
import "ffmpeg"
import "ffmpeg_devices"

pub fn main(world : World) -> Unit {
  if ffmpeg_devices::access(ffmpeg_devices::Kind::Screen) is ffmpeg_devices::Access::Allowed {
    io_println(world, ffmpeg::version())
  }
}
EOF
  if "$PIONC" build -o "$t/app" "$t" >"$t/out" 2>&1; then
    echo "a program links two copies of FFmpeg"
    return 1
  fi
  grep "ERROR_two_ffmpegs_write__link_dep_ffmpeg__prebuilt_none" "$t/out" || { cat "$t/out"; return 1; }
}

# pion.toml and the READMEs name the archives of prebuilt.tsv.
ffmpeg_pinned() {
  awk -F '\t' '
    BEGIN { split("linux-x86_64 amd64_sysv linux-arm64 arm64 windows-x86_64 amd64_win macos-arm64 arm64_apple macos-x86_64 amd64_apple", n, " ")
      for (i = 1; i < 10; i += 2) name[n[i]] = n[i + 1]
      flavour["full"] = "default"; flavour["slim"] = "slim"; flavour["full-text"] = "text"; flavour["full-gpl"] = "gpl" }
    $1 in name && $2 in flavour { print "[prebuilt." flavour[$2] "." name[$1] "]\nurl = \"" $4 "\"\nsha256 = \"" $3 "\"" }
  ' packages/ffmpeg/bundled/prebuilt.tsv >"$DIR/pinned"
  sed -n '/^\[prebuilt\./,/^sha256/p' packages/ffmpeg/pion.toml | diff "$DIR/pinned" - || return 1
  grep -ho 'ffmpeg-bundled-[0-9.]*-[0-9]*' packages/ffmpeg/README*.md packages/ffmpeg/bundled/prebuilt.tsv | sort -u >"$DIR/releases"
  [ "$(wc -l <"$DIR/releases")" -eq 1 ] || { echo "more than one release is named:"; cat "$DIR/releases"; return 1; }
}

# `docs` sees to it that packages/ffmpeg/OPTIONS.md has a row for each option that e2e/options/lists knows. The FFmpeg of this
# system is another one, which may have more.
ffmpeg_options() {
  dir=packages/ffmpeg/e2e/options
  sh "$dir/lists.sh" >"$DIR/options"
  [ "$(wc -l <"$DIR/options")" -gt 300 ] || { echo "ffmpeg, ffprobe and ffplay do not tell their options"; return 1; }
  LC_ALL=C sort -u "$dir"/lists/* | LC_ALL=C comm -13 - "$DIR/options" >"$DIR/options.new"
  [ ! -s "$DIR/options.new" ] || { echo "$dir/lists does not know, nor does OPTIONS.md:"; cat "$DIR/options.new"; return 1; }
}

build_udp_pkgs() {
  # shellcheck disable=SC2046,SC2086 # word-split package lists on purpose
  ok_json "$PIONC" test --no-run --json $(flags --package $UDP_PKGS) .
}

build_late() {
  for pkg in $LATE_E2E; do
    "$PIONC" build -o "$DIR/e2e-$pkg" "packages/$pkg/e2e/threads" || return 1
  done
  if with_ffmpeg; then "$PIONC" build -o "$DIR/e2e-ffmpeg-net" packages/ffmpeg/e2e/net; fi
}

build_rest() {
  build_udp_pkgs && build_late
}

# {{{ devices
devices_dpkg_vers() {
  command -v dpkg-query >/dev/null 2>&1 || return 0
  dpkg-query -W -f='${Status}\t${Package}\t${Version}\n' "$@" 2>/dev/null |
    awk -F '\t' '$1 == "install ok installed" { print $2 "\t" $3 }' |
    LC_ALL=C sort || true
}

devices_pass_holds() { # file
  read -r key at run id <"$1" || return 1
  [ "$key" = "${1##*/}" ] && [ "$run" = run ] && [ -n "$id" ] || return 1
  case "$at" in ''|*[!0-9]*|0*|???????????*) return 1 ;; esac
  age=$(($(date +%s) - at))
  [ "$age" -ge -300 ] && [ "$age" -lt 1209600 ]
}

devices_key() {
  (
    uname -s
    uname -m
    cc --version
    "$PIONC" --version
    pkg-config --modversion libavdevice libavfilter libavformat libavcodec libswscale libswresample libavutil 2>/dev/null || true
    devices_dpkg_vers libc6 libc6-dev linux-libc-dev 'libgcc-s*' \
      'libavdevice*' 'libavfilter*' 'libavformat*' 'libavcodec*' 'libswscale*' 'libswresample*' 'libavutil*' \
      xvfb 'pulseaudio*' 'libpulse0*' 'libx11*' 'libxext*' 'libxcb*'
    sed -n '/^# {{{ devices$/,/^# }}}$/p' scripts/ci-tests.sh
    {
      printf '%s\n' scripts/devices-test.sh packages/ffmpeg/pion.toml
      find packages/ffmpeg/src packages/ffmpeg/native packages/ffmpeg_devices -type f
    } | LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256
  ) | shasum -a 256 | cut -d ' ' -f 1
}

build_record() {
  "$PIONC" build -o "$DIR/record" packages/ffmpeg_devices/examples/record &&
    c_is_kept packages/ffmpeg_devices/examples/record
}
build_devices() {
  # The bridge is not optimized: the C suite has that build, and here nearly all is waiting.
  libs="libavdevice libavfilter libavformat libavcodec libswscale libswresample libavutil"
  # shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
  cc -std=c11 -O0 -Wall -Wextra -Werror $(pkg-config --cflags $libs) -c packages/ffmpeg/native/pion_ffmpeg.c \
    -o "$DIR/bridge.o" &&
    cc -std=c11 -O2 -Wall -Wextra -Werror $(pkg-config --cflags $libs) packages/ffmpeg_devices/native/*.c \
      "$DIR/bridge.o" $(pkg-config --libs $libs) -lm -lpthread -ldl -o "$DIR/devices"
}

# The screen and the sound of a machine, on one made for the test: its parts side by side, each on one of its own.
run_devices() {
  devices_part rate >"$DIR/devices.rate" 2>&1 &
  rate=$!
  devices_part rest >"$DIR/devices.rest" 2>&1 &
  rest=$!
  status=0
  devices_part when || status=1
  wait "$rate" || status=1
  wait "$rest" || status=1
  cat "$DIR/devices.rate" "$DIR/devices.rest"
  return "$status"
}
devices_part() {
  PION_FFMPEG_DEVICES_SECONDS=4 PION_FFMPEG_DEVICES_REQUIRE=screen,sound sh scripts/devices-test.sh "$DIR/devices" "$1"
}
record_both() {
  record_screen 1280x720 1280x720 &
  even=$!
  status=0
  record_screen 1367x769 1366x768 || status=1 # H.264 takes no odd size
  wait "$even" && return "$status"
}
record_screen() { # the screen, the file
  SCREEN=$1 sh scripts/devices-test.sh "$DIR/record" "$DIR/record-$1.mp4" 1 && "$DIR/devices" "$DIR/record-$1.mp4" "$2"
}
# }}}

# pionc keeps the C that it compiled, and these programs take the same of aio: begun at the same moment, each would have it
# compiled. So the others wait for the first.
hello() {
  status=0
  "$PIONC" run packages/aio/examples/hello || status=$?
  touch "$DIR/hello.over"
  return "$status"
}
behind_hello() { # command...
  while [ ! -e "$DIR/hello.over" ]; do sleep 0.2; done
  "$@"
}
run_docs() { # aio, audio_out, audio_stems, whisper and the packages of FFmpeg: only text, so no FFmpeg is needed
  "$PIONC" run packages/aio/e2e/docs
}

# The Linux runner has io_uring, so a run that leaves it out is a failure.
run_aio() {
  hello && "$PIONC" build -o "$DIR/e2e-aio" packages/aio/e2e/threads &&
    PION_AIO_REQUIRE_URING=1 "$DIR/e2e-aio" &&
    (ulimit -n 64 && PION_AIO_FEW_DESCRIPTORS=1 "$DIR/e2e-aio") &&
    "$PIONC" check --json packages/aio/e2e/other_package/app &&
    "$PIONC" check --json packages/aio/e2e/mix &&
    python3 -B packages/aio/e2e/refused/run.py "$PIONC" "$DIR" &&
    aio_none || return 1
  [ "$(uname -s)" = Linux ] || return 0
  # Where the system lets no thread start. Linux alone counts threads there.
  PION_AIO_NO_THREADS=1 prlimit --nproc=1 "$DIR/e2e-aio" && aio_musl
}

# The tasks that are no threads. What is done with that program goes side by side, since most of it only waits.
aio_fibers() {
  f="$DIR/e2e-fibers"
  "$PIONC" run packages/aio/e2e/least && "$PIONC" build -o "$f" packages/aio/e2e/fibers || return 1
  jobs=""
  rc=0
  start fibers_linked sh packages/aio/e2e/fibers/linked.sh "$PIONC" "$DIR"
  start fibers_profile sh packages/aio/e2e/fibers/profile.sh "$PIONC" "$f.prof.json"
  start fibers_run env PION_AIO_REQUIRE_URING=1 sh packages/aio/e2e/fibers/run.sh "$f"
  [ "$(uname -s)" != Linux ] || start fibers_boxed aio_fibers_boxed "$f"
  finish
  return "$rc"
}

# The same program where Docker's own rules refuse io_uring, so that its tasks wait with epoll. The image is empty: nothing
# is downloaded, and the libraries are those of this machine.
aio_fibers_boxed() { # program
  set -- -v "$1:/fibers:ro"
  for d in /usr /lib /lib64; do [ ! -d "$d" ] || set -- "$@" -v "$d:$d:ro"; done # arm64 has no /lib64
  tar c -T /dev/null | docker import - pion-empty &&
    docker run --rm --network none -e PION_AIO_REQUIRE_EPOLL=1 "$@" pion-empty /fibers &&
    docker run --rm --network none -e PION_AIO_FIBERS_DO=auto "$@" pion-empty /fibers &&
    docker run --rm --network none -e PION_AIO_REQUIRE_EPOLL=1 -e PION_AIO_FIBERS_DO=held "$@" pion-empty /fibers
}

# And with its C compiled by GCC 11, as on Ubuntu 22.04. It keeps things in other registers than those behind it, and in one
# that a profiler goes by it had a task where the way ends.
aio_gcc11() {
  packages_ready || return 1
  f="$DIR/e2e-fibers-gcc11"
  for deb in "$CI_GCC11"/*.deb; do dpkg-deb -x "$deb" "$DIR/gcc-11" || return 1; done
  CC="$DIR/gcc-11/usr/bin/gcc-11" "$PIONC" build -o "$f" packages/aio/e2e/fibers &&
    PION_AIO_REQUIRE_GCC=11 PION_AIO_REQUIRE_URING=1 "$f"
}

# A program may be built with a C library that knows less of Linux than the one here, as musl does, and nothing else in this job
# would miss what that one lacks. So this compiles with the headers of musl, and of the system's only with those of the kernel.
aio_musl() {
  packages_ready musl-dev || return 1
  triple=$(cc -dumpmachine)
  mkdir -p "$DIR/linux" && ln -sfn /usr/include/linux /usr/include/asm-generic "/usr/include/$triple/asm" "$DIR/linux/" &&
    cc -std=c11 -O2 -Wall -Wextra -Werror -fsyntax-only -nostdinc -isystem "/usr/include/${triple%-gnu}-musl" \
      -isystem "$(cc -print-file-name=include)" -isystem "$DIR/linux" packages/aio/native/pion_aio.c
}

# What Android links has every function that the package calls. A refused start must leave the closure alone.
aio_none() {
  cc -std=c11 -O2 -Wall -Wextra -Werror -c packages/aio/native/pion_aio_none.c -o "$DIR/aio_none.o" &&
    nm "$DIR/aio_none.o" >"$DIR/aio_none.names" || return 1
  for f in $(sed -n '/}$/!s/^extern "C" fn \(pion_aio_[a-z_]*\)(.*/\1/p' packages/aio/src/aio.pion); do
    grep -q " T _*$f\$" "$DIR/aio_none.names" || { echo "pion_aio_none.c lacks $f"; return 1; }
  done
  cc -std=c11 -O2 -Wall -Wextra -Werror packages/aio/native/pion_aio_none_test.c "$DIR/aio_none.o" -o "$DIR/aio_none" &&
    "$DIR/aio_none"
}

run_udp_tests() { # option..
  no_failed "$PIONC" test --json "$@" .
}

run_udp_pkgs() {
  while [ ! -e "$DIR/c-suite-udp.done" ] && [ ! -e "$DIR/c-suite.rc" ]; do
    sleep 0.2
  done
  if [ -f "$DIR/c-suite.rc" ] && [ "$(cat "$DIR/c-suite.rc")" != 0 ]; then return; fi
  # Most of these tests do little but wait, so more of them run at once than there are cores.
  if [ "$(uname -s)" = Linux ]; then
    for pkg in $UDP_PKGS; do
      late "test-$pkg" run_udp_tests --package "$pkg" --isolate # each in a process of its own, and all at once
    done
  else
    # shellcheck disable=SC2046,SC2086 # word-split package lists on purpose
    late test-udp run_udp_tests --run-jobs 6 $(flags --package $UDP_PKGS)
  fi
}

run_late() {
  for pkg in $LATE_E2E; do
    late "run-$pkg" "$DIR/e2e-$pkg"
  done
  late web-check node --test scripts/web-check/share.test.mjs packages/ffmpeg/web/test/own.test.mjs
  if with_ffmpeg; then
    late run-ffmpeg-net "$DIR/e2e-ffmpeg-net"
    if [ -n "$DEVICES_SAME" ]; then
      echo "same ffmpeg_devices_live: passed before on the same inputs ($DEVICES_SAME)"
    else
      late run-devices run_devices
      late run-record record_both
    fi
  fi
}

# All that looks at the clock on Linux, from its builds on.
clocked() {
  jobs=""
  packages_ready || return 1
  DEVICES_KEY=""
  DEVICES_SAME=""
  if [ -n "${C_SUITE_PASSED:-}" ]; then
    DEVICES_KEY="ffmpeg_devices_live-$(devices_key)"
    if [ -f "$C_SUITE_PASSED/$DEVICES_KEY" ] && devices_pass_holds "$C_SUITE_PASSED/$DEVICES_KEY"; then
      DEVICES_SAME=$(cut -d ' ' -f 3- "$C_SUITE_PASSED/$DEVICES_KEY")
    fi
  fi
  start build-late build_late
  if [ -z "$DEVICES_SAME" ]; then
    start build-record build_record
    start build-devices build_devices
  fi
  if build_udp_pkgs; then
    say "UDP_PKGS are built"
    run_udp_pkgs
  else
    rc=1
  fi
  finish
  [ "$rc" -eq 0 ] || return 1
  say "UDP_PKGS have ended, and the others are built"
  run_late
  finish
  [ "$rc" -eq 0 ] || return 1
  if [ -n "$DEVICES_KEY" ] && [ -z "$DEVICES_SAME" ]; then
    mkdir -p "$C_SUITE_PASSED"
    record=$(mktemp "${C_SUITE_PASSED%/}.XXXXXX")
    echo "$DEVICES_KEY $(date +%s) run ${GITHUB_RUN_ID:-local}" >"$record"
    mv -f "$record" "$C_SUITE_PASSED/$DEVICES_KEY"
  fi
}

# The packages of the workspace whose tests open a library that Linux installs, and skip a part without a word
# elsewhere, and all the others.
LIB_PKGS="gpu threep_gpu audio_loopback audio_out"
test_rest() {
  packages_ready libsqlite3-dev libzstd-dev || return 1
  # Keep varying Map iteration order, but let a failed seep_fs_host simulation be run again.
  export PION_HASH_SEED="${PION_HASH_SEED:-${GITHUB_RUN_ID:-$(date +%s)}}"
  echo "PION_HASH_SEED=$PION_HASH_SEED"
  # They wait for most of their time, and on macOS nothing else takes as long: so there are twice as many at once there as
  # CI's Mac has cores.
  workers=""
  [ "$(uname -s)" = Linux ] || workers="--run-jobs 6"
  # shellcheck disable=SC2046,SC2086 # word-split package lists on purpose
  no_failed "$PIONC" test --json $workers $(flags --exclude $UDP_PKGS $LIB_PKGS) .
}
test_libs() {
  # shellcheck disable=SC2046,SC2086 # word-split package lists on purpose
  no_failed "$PIONC" test --json $(flags --package $LIB_PKGS) .
}

# pionc writes the web runtime of its own revision (share/pion/pion_wasm_rt_web.mjs), so nothing is downloaded.
run_webgl2() {
  wasm_out="$DIR/gpu_wasm_smoke.wasm"
  rt_web="$DIR/pion_wasm_rt_web.mjs"
  status=0
  node --check packages/gpu/web/pion_gpu_webgl2.mjs &&
    node --check packages/gpu/wasm_smoke/run_web.mjs &&
    node packages/gpu/web/pion_gpu_webgl2_test.mjs &&
    "$PIONC" build --target wasm32 --emit-web-rt="$rt_web" -o "$wasm_out" packages/gpu/wasm_smoke &&
    node packages/gpu/wasm_smoke/run_web.mjs "$rt_web" packages/gpu/web/pion_gpu_webgl2.mjs "$wasm_out" || status=$?
  rm -f "$wasm_out" "$rt_web"
  return "$status"
}

# Names in the browser's code that nothing declares: the unit tests do not get to most of it. The versions are those of
# package-lock.json, and all of it stays outside the checkout.
lint_web() {
  at=$(mktemp -d)
  status=0
  cp -R packages/ffmpeg/web/lint/. packages/ffmpeg/web/src "$at" &&
    (cd "$at" && npm ci --ignore-scripts --no-audit --no-fund --loglevel=error --fetch-timeout=20000 &&
      node_modules/.bin/eslint --max-warnings=0 src) || status=$?
  rm -rf "$at"
  return "$status"
}

# macOS only runs the 4 OS/loopback/file checks from unit.test.mjs in one Node process; Linux runs all of it.
# Verify each exact leaf test passed with no skip/todo/fail/cancel/suite spoofing, because Node 22 exits 0 on zero matches.
run_web_host_tests() {
  pattern='^(a blurred picture lies behind one of another shape, in the same place for the card and the filters|an address that is none is refused, and the server goes on|build\.sh check-patches validates version and headers and fails on mismatch|both READMEs show the example as it is, and the version that package\.json names)$'
  out=$(node --test --test-reporter=tap --test-name-pattern="$pattern" packages/ffmpeg/web/test/unit.test.mjs 2>&1) || {
    printf '%s\n' "$out"
    return 1
  }
  printf '%s\n' "$out"
  printf '%s\n' "$out" | awk '
    BEGIN { last_child_plan_indent = -1 }
    function indent_of(line,    s) {
      s = line
      sub(/[^ \t].*$/, "", s)
      return length(s)
    }
    function flush() {
      if (pending_valid && !pending_parent) {
        seen[pending_name] = 1
      }
      pending_valid = 0
      pending_name = ""
      pending_parent = 0
      in_yaml = 0
    }
    /^[[:space:]]*not ok / { flush(); last_child_plan_indent = -1; bad = 1; next }
    in_yaml {
      if (/^[[:space:]]*\.\.\.[[:space:]]*$/) { flush(); next }
      if (/^[[:space:]]*type:[[:space:]]*["'\'']?suite["'\'']?[[:space:]]*$/) { pending_parent = 1 }
      next
    }
    pending_valid && /^[[:space:]]*---[[:space:]]*$/ { in_yaml = 1; next }
    /^[[:space:]]*ok [0-9]+ - / {
      flush()
      cur_indent = indent_of($0)
      is_parent = (last_child_plan_indent > cur_indent)
      last_child_plan_indent = -1
      if (tolower($0) ~ /# (skip|todo)/) { bad = 1; next }
      name = $0
      sub(/^[[:space:]]*ok [0-9]+ - /, "", name)
      pending_valid = 1
      pending_name = name
      pending_parent = is_parent
      next
    }
    /^[[:space:]]+1\.\.[0-9]+[[:space:]]*$/ { flush(); last_child_plan_indent = indent_of($0); next }
    /^1\.\.0[[:space:]]*$/ { flush(); last_child_plan_indent = -1; zero_plan = 1; next }
    /^1\.\.[0-9]+[[:space:]]*$/ { flush(); last_child_plan_indent = -1; next }
    /^[[:space:]]*# Subtest:/ { flush(); last_child_plan_indent = -1; next }
    /^# tests [0-9]+$/ { flush(); last_child_plan_indent = -1; has_tests = 1; tests_n = $3 + 0; next }
    /^# pass [0-9]+$/ { flush(); last_child_plan_indent = -1; has_pass = 1; pass_n = $3 + 0; next }
    /^# fail [0-9]+$/ { flush(); last_child_plan_indent = -1; has_fail = 1; if ($3 + 0 != 0) bad = 1; next }
    /^# cancelled [0-9]+$/ { flush(); last_child_plan_indent = -1; has_cancel = 1; if ($3 + 0 != 0) bad = 1; next }
    /^# skipped [0-9]+$/ { flush(); last_child_plan_indent = -1; has_skip = 1; if ($3 + 0 != 0) bad = 1; next }
    /^# todo [0-9]+$/ { flush(); last_child_plan_indent = -1; has_todo = 1; if ($3 + 0 != 0) bad = 1; next }
    END {
      flush()
      if (bad || zero_plan || !has_tests || !has_pass || !has_fail || !has_cancel || !has_skip || !has_todo) {
        exit 1
      }
      if (tests_n < 1 || pass_n < 4 || tests_n != pass_n) {
        exit 1
      }
      if (!seen["a blurred picture lies behind one of another shape, in the same place for the card and the filters"]) exit 1
      if (!seen["an address that is none is refused, and the server goes on"]) exit 1
      if (!seen["build.sh check-patches validates version and headers and fails on mismatch"]) exit 1
      if (!seen["both READMEs show the example as it is, and the version that package.json names"]) exit 1
    }
  ' || {
    printf '%s\n' "run_web_host_tests: expected all 4 unit.test.mjs host checks to pass as leaf tests with 0 fail, cancel, skip, and todo" >&2
    return 1
  }
}

run_web() {
  if [ "$(uname -s)" = Linux ]; then
    node --test packages/ffmpeg/web/test/unit.test.mjs || return 1 # the rest needs what build.sh makes, and Chrome
    lint_web || return 1
  else
    run_web_host_tests || return 1
  fi
  if [ "${CI_WEBGL2:-0}" = 1 ]; then
    run_webgl2 || return 1
  fi
}

flags() { # option package..: the option once for each
  option=$1
  shift
  for pkg in "$@"; do
    printf ' %s %s' "$option" "$pkg"
  done
}

rc=0
jobs=""
if [ -n "${CI_CC:-}" ]; then
  CI_CC_REAL=$(command -v cc)
  export CI_CC CI_CC_REAL
  if sh scripts/ci-cc.sh setup "$CI_CC"; then
    PATH="$PWD/scripts/ci-cc:$PATH"
    export PATH
    start ci_cc sh scripts/ci-cc-test.sh "$CI_CC/keep/ccache"
  else
    say "all C is compiled"
    CI_CC=""
  fi
fi
start check check
if [ "$(uname -s)" = Linux ]; then
  start fmt check_fmt
  start docs behind_hello run_docs
  start release_tags check_release_tags
  start changes check_changes
  start main_reuse python3 -B scripts/test_main_reuse.py
  start c_passes python3 -B scripts/test_c_passes.py
fi
start web run_web
run_release_publish() {
  "$PIONC" build -o "$DIR/pion-release" packages/pion_release &&
    python3 -B packages/pion_release/e2e/publish.py "$DIR/pion-release"
}

start test test_rest
start test-release-publish run_release_publish
start aio run_aio
start aio_fibers behind_hello aio_fibers
if [ -n "${CI_GCC11:-}" ]; then start aio_gcc11 aio_gcc11; fi
start win_ops "$PIONC" run packages/win_ops/e2e/threads
if [ "$(uname -s)" = Linux ]; then
  start clocked clocked
  start audio_stems no_failed "$PIONC" test --json packages/audio_stems
  start ocr no_failed "$PIONC" test --json packages/ocr
  start prune_tmp python3 -B scripts/test_prune_tmp_branches.py
  start prune_cache python3 -B scripts/test_prune_actions_cache.py
fi
if with_ffmpeg; then
  start check_ffmpeg check_ffmpeg
  start ffmpeg_pinned ffmpeg_pinned
fi
if ! packages_ready; then
  rc=1
  finish
  exit 1
fi
say "the system's packages are there"

start test_libs test_libs
if [ "$(uname -s)" != Linux ]; then start build build_rest; fi
start audio_out_docs ok_json "$PIONC" test --json packages/audio_out/e2e/docs
if with_ffmpeg; then
  start ffmpeg run_ffmpeg
  start ffmpeg_stream run_ffmpeg_stream
  start ffmpeg_devices run_ffmpeg_devices
  start ffmpeg_player run_ffmpeg_player
  start ffmpeg_options ffmpeg_options
fi
finish
if [ "$(uname -s)" = Linux ]; then
  say "formatted, checked and tested"
else
  say "formatted, checked and tested, but for what comes last"
  if [ "$rc" -eq 0 ]; then run_udp_pkgs; fi
fi

echo "== C suite"
shown=0
while :; do
  ended=$(ls "$DIR/c-suite.rc" 2>/dev/null || true)
  size=$(($(wc -c <"$DIR/c-suite.log")))
  if [ "$size" -gt "$shown" ]; then
    tail -c "+$((shown + 1))" "$DIR/c-suite.log" | head -c "$((size - shown))"
    shown=$size
  fi
  if [ -n "$ended" ]; then break; fi
  sleep 0.2
done
if [ "$(cat "$DIR/c-suite.rc")" != 0 ]; then
  say "FAIL: C suite"
  rc=1
fi
say "C suite ended"
[ "$rc" -eq 0 ] || exit 1
if [ "$(uname -s)" != Linux ]; then
  run_late
  finish
fi
[ -z "${CI_CC:-}" ] || sh scripts/ci-cc.sh told "$CI_CC"
say "all done"
exit "$rc"
