#!/usr/bin/env bash
# The checks of the Windows CI job, in three rounds so that its cores are never idle:
#
#   bash scripts/ci-windows.sh <empty directory>
#
# 1. Everything is built, and what no other program disturbs is run as soon as it is built.
# 2. What measures time, or counts on its packets, ports and handles, runs once nothing is compiled any more: `tcp`,
#    `aio` (the C tests and those in Pion) and the short rest, side by side since they do little but wait. The rest is
#    one row: two programs that send datagrams or play sound never run at once.
# 3. The `last_port` tests, one after the other and nothing beside them: each leads the machine's one counter of ports to
#    its end, and another program that takes ports meanwhile takes the moment they wait for.
#
# `pionc` is on PATH. Each piece has a log of its own, printed as soon as it ends, so a job that is cut off shows what
# was missing. A piece that fails fails the job, but never keeps the others from running, except that no round starts
# after a failure in the one before.
set -euo pipefail

DIR=$(cygpath -u "$1")
T0=$(date +%s)
STRICT="-std=c11 -O2 -Wall -Wextra -Werror"

CC=""
for cand in /c/msys64/ucrt64/bin/gcc.exe /c/msys64/mingw64/bin/gcc.exe; do
  if [ -x "$cand" ]; then
    CC="$cand"
    break
  fi
done
[ -n "$CC" ] || CC=$(command -v gcc)
"$CC" --version | sed -n 1p
# LLVM's clang targets the MSVC ABI, headers and libraries (no VLAs, no pthreads there).
CLANG="/c/Program Files/LLVM/bin/clang.exe"

pids=""
start() { # name command...
  (
    name=$1 began=$(date +%s) status=0
    shift
    # A shell of its own: `set -e` does not hold in a function whose status is asked for.
    (set -e; "$@") >"$DIR/$name.log" 2>&1 &
    wait "$!" || status=$?
    result=ok
    [ "$status" = 0 ] || result=FAIL
    {
      echo "::group::$result $name: $(($(date +%s) - began)) s, over at $(($(date +%s) - T0)) s"
      cat "$DIR/$name.log"
      echo "::endgroup::"
      [ "$status" = 0 ] || echo "::error::$name failed"
    } >"$DIR/$name.out"
    until mkdir "$DIR/printing" 2>/dev/null; do sleep 0.1; done
    cat "$DIR/$name.out"
    rmdir "$DIR/printing"
    exit "$status"
  ) &
  pids="$pids $!"
}

finish() { # waits for all that was started
  rc=0
  for pid in $pids; do wait "$pid" || rc=1; done
  pids=""
  echo "[$(($(date +%s) - T0)) s] $1"
  [ "$rc" = 0 ] || exit 1
}

all() { # pid...
  local rc=0 pid
  for pid in "$@"; do wait "$pid" || rc=1; done
  return "$rc"
}

no_symbols() { # pattern object...
  local pattern=$1
  shift
  nm "$@" >"$1.sym"
  if grep -E "$pattern" "$1.sym"; then
    echo "$*: must not name these"
    return 1
  fi
}

# Round 1
gpu() {
  local n=packages/gpu/native d="$DIR/gpu" pids=""
  mkdir "$d"
  for unit in pion_gpu pion_gpu_d3d11 pion_gpu_test pion_gpu_host_test_d3d11; do
    "$CC" $STRICT -DPION_GPU_TESTING -c "$n/$unit.c" -o "$d/$unit.o" &
    pids="$pids $!"
  done
  for unit in pion_gpu pion_gpu_d3d11 pion_gpu_host_test_d3d11; do
    "$CC" $STRICT -DPION_GPU_HOST_ONLY -c "$n/$unit.c" -o "$d/$unit.host.o" &
    pids="$pids $!"
  done
  all $pids
  no_symbols D3D11CreateDevice "$d/pion_gpu.host.o" "$d/pion_gpu_d3d11.host.o"
  "$CC" "$d/pion_gpu.o" "$d/pion_gpu_d3d11.o" "$d/pion_gpu_test.o" -ld3d11 -o "$d/test.exe"
  "$CC" "$d/pion_gpu.o" "$d/pion_gpu_d3d11.o" "$d/pion_gpu_host_test_d3d11.o" -ld3d11 -o "$d/host.exe"
  "$CC" "$d/pion_gpu.host.o" "$d/pion_gpu_d3d11.host.o" "$d/pion_gpu_host_test_d3d11.host.o" -ld3d11 -o "$d/host_only.exe"

  export PION_GPU_REQUIRE_DEVICE=1
  "$d/test.exe"
  PION_GPU_D3D11_MAX_FL=10_0 "$d/test.exe"
  PION_GPU_D3D11_NO_COMPILER=1 "$d/test.exe"
  unset PION_GPU_REQUIRE_DEVICE
  "$d/host.exe"
  PION_GPU_D3D11_MAX_FL=10_0 "$d/host.exe"
  "$d/host_only.exe"
}

gpu_msvc() { # with MSVC's default C, as hosts do
  mkdir "$DIR/msvc" "$DIR/msvc/full" "$DIR/msvc/host"
  OUT=$(cygpath -w "$DIR/msvc") cmd //d //c 'scripts\ci-windows-msvc.cmd'
}

keyring() {
  "$CC" $STRICT packages/keyring/native/pion_keyring_win_test.c -lcrypt32 -o "$DIR/keyring.exe"
  "$DIR/keyring.exe"
}

sqlite() {
  local n=packages/sqlite/native d="$DIR/sqlite" pids=""
  local flags="-DPION_SQLITE_BUNDLED -DSQLITE_THREADSAFE=1 -DSQLITE_DQS=0 -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_JSON1 -DSQLITE_TEMP_STORE=3"
  mkdir "$d"
  # The amalgamation at -O0, which takes a fraction of the time; the bridge stays strict.
  "$CC" -O0 -w $flags -c "$n/pion_sqlite_amalgamation.c" -o "$d/amalgamation.o" &
  pids="$!"
  "$CC" $STRICT $flags -c "$n/pion_sqlite.c" -o "$d/bridge.o" &
  pids="$pids $!"
  "$CC" $STRICT $flags -DPION_SQLITE_EXTERNAL -c "$n/pion_sqlite_amalgamation.c" -o "$d/external.o" &
  pids="$pids $!"
  all $pids
  nm -g --defined-only "$d/external.o" >"$d/external.sym"
  if grep 'sqlite3_' "$d/external.sym"; then
    echo "PION_SQLITE_EXTERNAL must leave no sqlite3_* symbol"
    return 1
  fi
  "$CC" $STRICT "$d/bridge.o" "$d/amalgamation.o" "$n/pion_sqlite_win_test.c" -o "$d/test.exe"
  "$d/test.exe"
}

opus() { # name compiler
  local n=packages/opus/native d="$DIR/opus-$1" cc=$2 pids=""
  local inc="-I$n/vendor/include -I$n/vendor/celt -I$n/vendor/silk -I$n/vendor/silk/float"
  mkdir "$d"
  for unit in celt silk opus; do
    "$cc" -std=c11 -O2 $inc -c "$n/pion_opus_$unit.c" -o "$d/$unit.o" &
    pids="$pids $!"
  done
  "$cc" $STRICT -DPION_OPUS_BUNDLED -c "$n/pion_opus.c" -o "$d/bridge.o" &
  pids="$pids $!"
  all $pids
  "$cc" $STRICT -DPION_OPUS_BUNDLED "$n/pion_opus_test.c" "$d/bridge.o" "$d/celt.o" "$d/silk.o" "$d/opus.o" -o "$d/test.exe"
  "$d/test.exe"
}

opus_msvc() {
  "$CLANG" -print-target-triple | grep msvc
  opus msvc "$CLANG"
}

opus_external() {
  local n=packages/opus/native
  local inc="-I$n/vendor/include -I$n/vendor/celt -I$n/vendor/silk -I$n/vendor/silk/float"
  for unit in celt silk opus; do
    "$CC" -std=c11 -O2 $inc -DPION_OPUS_EXTERNAL -c "$n/pion_opus_$unit.c" -o "$DIR/opus-external-$unit.o"
    no_symbols '(opus|celt|silk)_' "$DIR/opus-external-$unit.o"
  done
}

build() { # package test program flags and libraries..
  local n=packages/$1/native test=$2 exe=$3 pids=""
  local bridge="$n/pion_$1.c" flags=() libs=()
  shift 3
  for arg in "$@"; do
    case "$arg" in -l*) libs+=("$arg") ;; *) flags+=("$arg") ;; esac
  done
  "$CC" $STRICT ${flags[@]+"${flags[@]}"} -c "$bridge" -o "$DIR/$exe.bridge.o" &
  pids="$!"
  "$CC" $STRICT ${flags[@]+"${flags[@]}"} -c "$n/$test.c" -o "$DIR/$exe.test.o" &
  pids="$pids $!"
  all $pids
  "$CC" ${flags[@]+"${flags[@]}"} "$DIR/$exe.bridge.o" "$DIR/$exe.test.o" "${libs[@]}" -o "$DIR/$exe.exe"
}

aio_pion_build() {
  PATH="${CC%/*}:$PATH" # for pionc, which calls the C compiler by name
  pionc test --no-run --json packages/aio
  pionc build -o "$DIR/aio-e2e.exe" packages/aio/e2e/threads
}

start gpu gpu
start gpu-msvc gpu_msvc
start aio-pion-build aio_pion_build
start aio-build build aio pion_aio_test aio -static -DPION_AIO_TESTING -lws2_32 -lpthread
start tcp-build build tcp pion_tcp_test tcp -static -DPION_TCP_TESTING -lws2_32 -lpthread
start udp-build build udp pion_udp_test udp -static -DPION_UDP_TESTING -lws2_32 -lpthread
start netwatch-build build netwatch pion_netwatch_test netwatch -static -DPION_NETWATCH_TESTING -liphlpapi -lws2_32 -lpthread
start fs-ops-build build fs_ops pion_fs_ops_watch_win_test fs_ops -lbcrypt -lshell32 -lole32
start audio-out-build build audio_out pion_audio_out_test audio_out -DPION_AUDIO_OUT_TESTING -lole32
start keyring keyring
start sqlite sqlite
start opus-mingw opus mingw "$CC"
start opus-msvc opus_msvc
start opus-external opus_external
finish "built, and tested but for what must not be disturbed"

# Round 2
export PION_SKIP_LAST_PORT=1
aio_pion() {
  local out
  PATH="${CC%/*}:$PATH"
  out=$(pionc test --json packages/aio) || { printf '%s\n' "$out"; return 1; }
  printf '%s\n' "$out"
  case "$out" in *'"ok":true'*) ;; *) return 1 ;; esac
  "$DIR/aio-e2e.exe" | tee "$DIR/aio-e2e.txt"
  tr -d '\r' <"$DIR/aio-e2e.txt" | grep '^iocp: ok' >/dev/null
}

short() {
  "$DIR/udp.exe" poller
  "$DIR/udp.exe" multicast
  "$DIR/netwatch.exe" multicast
  "$DIR/audio_out.exe"
  "$DIR/fs_ops.exe"
}

start tcp "$DIR/tcp.exe"
start aio "$DIR/aio.exe"
start aio-pion aio_pion
start udp-netwatch-audio_out-fs_ops short
finish "all but the last ports"

# Round 3
last_ports() {
  unset PION_SKIP_LAST_PORT
  "$DIR/udp.exe" poller_last_port
  "$DIR/tcp.exe" last_port
  "$DIR/aio.exe" last_port
}

start last-ports last_ports
finish "all done"
