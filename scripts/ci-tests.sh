#!/bin/sh
# The checks of the Linux and macOS CI jobs, overlapped with a C suite that is already running (`scripts/c-suite.sh`,
# started by an earlier step so that it also uses the time in which the job downloads its toolchain).
#
#   sh scripts/ci-tests.sh <dir>
#
# <dir>/c-suite.log is the output of the C suite and <dir>/c-suite.rc its exit status, written once it has ended.
# When the caller sets C_SUITE_UDP_DONE=<dir>/c-suite-udp.done for scripts/c-suite.sh, that marker is written once the
# udp C test is skipped or done. PIONC is the compiler. Exits non-zero if anything fails, the C suite included, and
# prints every log.
#
# Some runs wait until what would disturb them has ended, and only their builds overlap earlier work:
# - UDP_PKGS (`udp`, `seep_p2p`, `seep_node`): the udp C test floods the loopback interface, and macOS then silently
#   drops datagrams of other processes (see `run_test` in c-suite.sh). Once the udp C test is done (`c-suite-udp.done`,
#   or `c-suite.rc` as fallback), they run one after the other while slower C suites (aio, ffmpeg) finish in the
#   background;
# - LATE_E2E (`packages/tcp/e2e/threads`, `packages/seep_runtime/e2e/threads`), `packages/ffmpeg/e2e/net`, and
#   `run-devices`: wait for the full C suite to end so relays (2 to 3 s limits) and live screen/sound capture clocks
#   are not starved. When C_SUITE_PASSED is set, `run-devices` skips on identical inputs just like scripts/c-suite.sh.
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

# Runs a command in the background with a log of its own; `finish` waits for all of them and prints the logs.
start() { # name command...
  name=$1
  shift
  (
    began=$(date +%s)
    status=0
    "$@" || status=$?
    echo "$name: $(($(date +%s) - began))s"
    exit "$status"
  ) >"$DIR/$name.log" 2>&1 &
  jobs="$jobs $name:$!"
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
# job installs them.
with_ffmpeg() { [ "$(uname -s)" = Linux ]; }

check_fmt() {
  ok_json "$PIONC" fmt --check --json . && ok_json "$PIONC" fmt --check --json packages/ffmpeg &&
    ok_json "$PIONC" fmt --check --json packages/ffmpeg_stream &&
    ok_json "$PIONC" fmt --check --json packages/ffmpeg_devices
}

check() {
  ok_json "$PIONC" check --json . &&
    ok_json "$PIONC" check --json packages/aio/examples/echo &&
    ok_json "$PIONC" check --json packages/aio/examples/fetch &&
    ok_json "$PIONC" test --json packages/audio_out/e2e/docs &&
    ok_json "$PIONC" check --target wasm32 --json packages/gpu &&
    ok_json "$PIONC" check --target wasm32 --json packages/gpu/wasm_smoke
}

run_ffmpeg() {
  ok_json "$PIONC" check --json packages/ffmpeg &&
    ok_json "$PIONC" check --json packages/ffmpeg/examples/transcode &&
    ok_json "$PIONC" check --json packages/ffmpeg/examples/cut &&
    ok_json "$PIONC" check --json packages/ffmpeg/examples/outputs &&
    ok_json "$PIONC" check --json packages/ffmpeg/examples/pieces &&
    ok_json "$PIONC" check --json packages/ffmpeg/examples/burn &&
    ok_json "$PIONC" check --json packages/ffmpeg/examples/live &&
    ok_json "$PIONC" test --json packages/ffmpeg/examples/remote &&
    ok_json "$PIONC" check --json packages/ffmpeg/e2e/docs &&
    "$PIONC" run packages/ffmpeg/e2e/threads &&
    no_failed "$PIONC" test --json packages/ffmpeg
}

run_ffmpeg_stream() {
  ok_json "$PIONC" check --json packages/ffmpeg_stream &&
    ok_json "$PIONC" test --json packages/ffmpeg_stream/examples/play &&
    ok_json "$PIONC" check --json packages/ffmpeg_stream/e2e/docs &&
    "$PIONC" run packages/ffmpeg_stream/e2e/threads &&
    no_failed "$PIONC" test --json packages/ffmpeg_stream
}

run_ffmpeg_devices() {
  ok_json "$PIONC" check --json packages/ffmpeg_devices &&
    ok_json "$PIONC" check --json packages/ffmpeg_devices/e2e/docs &&
    ok_json "$PIONC" check --json packages/ffmpeg_devices/examples/record &&
    no_failed "$PIONC" test --json packages/ffmpeg_devices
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

run_web() {
  node --test packages/ffmpeg/web/test/unit.test.mjs || return 1 # the rest needs what build.sh makes, and Chrome
  if [ "${CI_WEBGL2:-0}" = 1 ]; then
    run_webgl2 || return 1
  fi
}

# Who has no FFmpeg is told what to install. The macOS runner has none.
ffmpeg_missing() {
  for dir in /opt/homebrew/include /usr/local/include; do
    [ ! -e "$dir/libavcodec/avcodec.h" ] || { echo "skipped: $dir has FFmpeg"; return 0; }
  done
  if "$PIONC" build -o "$DIR/ffmpeg-missing" packages/ffmpeg/e2e/docs >"$DIR/missing.out" 2>&1; then
    echo "built without FFmpeg's headers"
    return 1
  fi
  cat "$DIR/missing.out"
  grep -q "macOS: brew install ffmpeg" "$DIR/missing.out"
}

build_rest() {
  # shellcheck disable=SC2046 # word-split package lists on purpose
  ok_json "$PIONC" test --no-run --json $(flags --package) . || return 1
  for pkg in $LATE_E2E; do
    "$PIONC" build -o "$DIR/e2e-$pkg" "packages/$pkg/e2e/threads" || return 1
  done
  if with_ffmpeg; then
    "$PIONC" build -o "$DIR/e2e-ffmpeg-net" packages/ffmpeg/e2e/net || return 1
    if [ -z "$DEVICES_SAME" ]; then
      build_devices || return 1
    fi
  fi
  "$PIONC" run packages/win_ops/e2e/threads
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

build_devices() {
  "$PIONC" build -o "$DIR/record" packages/ffmpeg_devices/examples/record || return 1
  # shellcheck disable=SC2046 # word-split flag lists on purpose
  cc -std=c11 -O2 -Wall -Wextra -Werror packages/ffmpeg/native/pion_ffmpeg.c packages/ffmpeg_devices/native/*.c \
    $(pkg-config --cflags --libs libavdevice libavfilter libavformat libavcodec libswscale libswresample libavutil) \
    -lm -lpthread -ldl -o "$DIR/devices"
}

# The screen and the sound of a machine, on one made for the test. Where pictures and sound come out in time is
# measured, so it runs alone.
run_devices() {
  PION_FFMPEG_DEVICES_SECONDS=4 PION_FFMPEG_DEVICES_REQUIRE=screen,sound sh scripts/devices-test.sh "$DIR/devices" &&
    record_both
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

# The Linux runner has io_uring, so a run that leaves it out is a failure.
run_aio() {
  "$PIONC" run packages/aio/examples/hello &&
    PION_AIO_REQUIRE_URING=1 "$PIONC" run packages/aio/e2e/threads &&
    aio_none || return 1
  # Where the system lets no thread start. Linux alone counts threads there.
  if [ "$(uname -s)" = Linux ]; then
    "$PIONC" build -o "$DIR/e2e-aio" packages/aio/e2e/threads &&
      PION_AIO_NO_THREADS=1 prlimit --nproc=1 "$DIR/e2e-aio" &&
      aio_fibers
  fi
}

# The tasks that are no threads, and how a program ends that asks too much of them.
aio_fibers() {
  f="$DIR/e2e-fibers"
  "$PIONC" run packages/aio/e2e/least || return 1
  "$PIONC" build -o "$f" packages/aio/e2e/fibers || return 1
  PION_AIO_FIBERS_DO=stall "$f" >"$f.stall" 2>&1 & # takes 7 s, asleep
  stall=$!
  "$f" && PION_AIO_FIBERS_DO=fits "$f" || return 1
  if (ulimit -c 0; PION_AIO_FIBERS_DO=deep "$f" >"$f.deep" 2>&1); then echo "deep: did not end"; return 1; fi
  grep "needs more stack" "$f.deep" || { cat "$f.deep"; return 1; }
  if (ulimit -c 0; PION_AIO_FIBERS_DO=panic "$f" >"$f.panic" 2>&1); then echo "panic: did not end"; return 1; fi
  grep "on purpose" "$f.panic" || { cat "$f.panic"; return 1; }
  wait "$stall" && grep "held up its thread" "$f.stall" || { cat "$f.stall"; return 1; }
}

# What Android links has every function that the package calls.
aio_none() {
  cc -std=c11 -O2 -Wall -Wextra -Werror -c packages/aio/native/pion_aio_none.c -o "$DIR/aio_none.o" || return 1
  for f in $(sed -n '/}$/!s/^extern "C" fn \(pion_aio_[a-z_]*\)(.*/\1/p' packages/aio/src/aio.pion); do
    nm "$DIR/aio_none.o" | grep -q " T _*$f\$" || { echo "pion_aio_none.c lacks $f"; return 1; }
  done
}

flags() { # option: once for every package of UDP_PKGS
  for pkg in $UDP_PKGS; do
    printf ' %s %s' "$1" "$pkg"
  done
}

DEVICES_KEY=""
DEVICES_SAME=""
if with_ffmpeg && [ -n "${C_SUITE_PASSED:-}" ]; then
  DEVICES_KEY="ffmpeg_devices_live-$(devices_key)"
  if [ -f "$C_SUITE_PASSED/$DEVICES_KEY" ] && devices_pass_holds "$C_SUITE_PASSED/$DEVICES_KEY"; then
    DEVICES_SAME=$(cut -d ' ' -f 3- "$C_SUITE_PASSED/$DEVICES_KEY")
  fi
fi

rc=0
jobs=""
start fmt check_fmt
start check check
finish
if [ "$rc" -ne 0 ]; then
  exit 1
fi
say "formatted and checked"

# shellcheck disable=SC2046 # word-split package lists on purpose
start test no_failed "$PIONC" test --json $(flags --exclude) .
start build build_rest
start aio run_aio
start docs "$PIONC" run packages/aio/e2e/docs # aio, audio_out and the packages of FFmpeg: only text, so no FFmpeg is needed
[ "$(uname -s)" != Darwin ] || start ffmpeg_missing ffmpeg_missing
start web run_web
if with_ffmpeg; then
  start ffmpeg run_ffmpeg
  start ffmpeg_stream run_ffmpeg_stream
  start ffmpeg_devices run_ffmpeg_devices
fi
finish
say "tests and e2e without UDP or tight limits run, the others built"

# Overlap UDP_PKGS with any remaining non-UDP C suites once the udp C test has finished (or been skipped).
if [ "$rc" -eq 0 ]; then
  while [ ! -e "$DIR/c-suite-udp.done" ] && [ ! -e "$DIR/c-suite.rc" ]; do
    sleep 0.2
  done
  if [ ! -f "$DIR/c-suite.rc" ] || [ "$(cat "$DIR/c-suite.rc")" = 0 ]; then
    for pkg in $UDP_PKGS; do
      start "test-$pkg" no_failed "$PIONC" test --json --package "$pkg" .
      finish
    done
  fi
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
if [ "$rc" -ne 0 ]; then
  exit 1
fi
say "C suite ended"

for pkg in $LATE_E2E; do
  start "run-$pkg" "$DIR/e2e-$pkg"
  finish
done
if with_ffmpeg; then
  start run-ffmpeg-net "$DIR/e2e-ffmpeg-net"
  finish
  if [ -n "$DEVICES_SAME" ]; then
    echo "same ffmpeg_devices_live: passed before on the same inputs ($DEVICES_SAME)"
  else
    start run-devices run_devices
    finish
    if [ "$rc" -eq 0 ] && [ -n "$DEVICES_KEY" ]; then
      mkdir -p "$C_SUITE_PASSED"
      record=$(mktemp "${C_SUITE_PASSED%/}.XXXXXX")
      echo "$DEVICES_KEY $(date +%s) run ${GITHUB_RUN_ID:-local}" >"$record"
      mv -f "$record" "$C_SUITE_PASSED/$DEVICES_KEY"
    fi
  fi
fi
say "all done"
exit "$rc"
