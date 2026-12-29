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
# `C_SUITE_PASSED=<dir>` (CI) skips a package whose whole C suite already passed on the same inputs (sources, this
# script without what belongs to other packages, the Windows build, and the compilers it uses), for at most 14 days.
# `pionc check`, `pionc test` and the programs of `aio/e2e` are never skipped.
#
# What belongs to a package `x`: the lines from `# {{{ x` to `# }}}`, and case arms of one line, `x) ... ;;`. They may
# only set and use what is `x`'s own, since a change there reruns `x` alone. Everything else is shared: a change there
# reruns every package.
#
# `pionc` is on PATH. Each piece has a log of its own, printed as soon as it ends, so a job that is cut off shows what
# was missing. A piece that fails fails the job, but never keeps the others from running, except that no round starts
# after a failure in the one before.
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
DIR=$(cygpath -u "$1")
T0=$(date +%s)
STRICT="-std=c11 -O2 -Wall -Wextra -Werror"
ALL_PKGS="gpu keyring sqlite opus aio tcp udp netwatch fs_ops audio_out updater_sys"
PKGS=$ALL_PKGS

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
VSWHERE="/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe"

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
  ' "$ROOT/scripts/ci-windows.sh"
}

suite_env() {
  cmd //d //c ver | tr -d '\r'
  "$CC" --version
  "$CC" -dumpmachine
}

# Whose headers and C runtime a program for MSVC has, whichever compiler makes it.
msvc_version() { "$VSWHERE" -latest -products '*' -property catalog_productDisplayVersion 2>/dev/null | tr -d '\r' || true; }
clang_version() { "$CLANG" --version 2>/dev/null || echo no-clang; "$CLANG" -print-target-triple 2>/dev/null || true; }

pkg_env() {
  case "$1" in
    gpu) cat "$ROOT/scripts/ci-windows-msvc.cmd"; msvc_version ;;
    opus) clang_version; msvc_version ;;
    aio) clang_version; msvc_version ;;
  esac
}

passed_key() { # pkg
  (
    cd "$ROOT/packages/$1"
    cat "$DIR/env.sum" "$DIR/script"
    pkg_env "$1"
    find native -type f | LC_ALL=C sort | tr '\n' '\0' | xargs -0 sha256sum -b
  ) | sha256sum -b | cut -d ' ' -f 1
}

# Whether a file is the whole record of a pass (see `record_passed`) under its own name, made in the last 14 days before
# `now`. It starts no process: there is a record for each pass of two weeks, and nothing is compiled before this.
pass_holds() { # file
  local key at run id age
  read -r key at run id <"$1" || return 1
  [ "$key" = "${1##*/}" ] && [ "$run" = run ] && [ -n "$id" ] || return 1
  case "$at" in ''|*[!0-9]*|0*|???????????*) return 1 ;; esac
  age=$((now - at))
  [ "$age" -ge -300 ] && [ "$age" -lt 1209600 ]
}

# Drops from PKGS every package with a recorded pass, and lists the keys to record in $DIR/keys.
reuse_passed() {
  mkdir -p "$C_SUITE_PASSED"
  local file pkg key now left=""
  now=$(date +%s)
  for file in "$C_SUITE_PASSED"/*; do
    if [ -f "$file" ] && ! pass_holds "$file"; then rm -f "$file"; fi
  done
  suite_env | sha256sum -b >"$DIR/env.sum"
  : >"$DIR/keys"
  for pkg in $PKGS; do
    script_for "$pkg" >"$DIR/script" || exit 2
    key="$pkg-$(passed_key "$pkg")"
    if [ -f "$C_SUITE_PASSED/$key" ]; then
      echo "same $pkg: passed before on the same inputs ($(cut -d ' ' -f 3- "$C_SUITE_PASSED/$key"))"
    else
      echo "$key" >>"$DIR/keys"
      left="$left $pkg"
    fi
  done
  PKGS=$left
}

# Records the pass of package $1 once all its pieces have succeeded, so a failure or timeout elsewhere keeps it.
record_passed() { # pkg
  [ -n "${C_SUITE_PASSED:-}" ] || return 0
  [ ! -e "$DIR/todo/$1.all" ] || return 0
  local left key record
  for left in "$DIR/todo/$1".*; do
    [ ! -e "$left" ] || return 0
  done
  until mkdir "$DIR/recording" 2>/dev/null; do sleep 0.05; done
  while read -r key; do
    case "$key" in
      "$1"-*)
        if [ ! -f "$C_SUITE_PASSED/$key" ]; then
          record=$(mktemp "${C_SUITE_PASSED%/}.XXXXXX")
          echo "$key $(date +%s) run ${GITHUB_RUN_ID:-local}" >"$record"
          mv -f "$record" "$C_SUITE_PASSED/$key"
        fi ;;
    esac
  done <"$DIR/keys"
  rmdir "$DIR/recording"
}

package_submitted() { # pkg
  rm -f "$DIR/todo/$1.all"
  record_passed "$1"
}

has() {
  case " $PKGS " in
    *" $1 "*) return 0 ;;
    *) return 1 ;;
  esac
}

mkdir -p "$DIR/todo"
workers=0
if [ -n "${C_SUITE_PASSED:-}" ]; then
  C_SUITE_PASSED=$(cygpath -u "$C_SUITE_PASSED")
  reuse_passed
fi
for pkg in $PKGS; do
  : >"$DIR/todo/$pkg.all"
done

pids=""
failed=0
build_cap=${CI_WINDOWS_BUILD_JOBS:-3}
case "$build_cap" in
  0*|*[!0-9]*|'') echo "expected a positive integer CI_WINDOWS_BUILD_JOBS (got '$build_cap')" >&2; exit 2 ;;
esac

wait_for_slot() { # cap
  local cap=$1 alive kept pid
  [ "$cap" -gt 0 ] || return 0
  while true; do
    alive=0
    kept=""
    for pid in $pids; do
      if kill -0 "$pid" 2>/dev/null; then
        alive=$((alive + 1))
        kept="$kept $pid"
      else
        wait "$pid" || failed=1
      fi
    done
    pids=$kept
    [ "$alive" -lt "$cap" ] && return 0
    sleep 0.2
  done
}

start_for() { # pkg name command...
  local pkg=$1
  shift
  wait_for_slot "$build_cap"
  workers=$((workers + 1))
  local w=$workers
  if [ -n "$pkg" ]; then
    : >"$DIR/todo/$pkg.$w"
  fi
  (
    name=$1 began=$(date +%s) status=0
    shift
    # A shell of its own: `set -e` does not hold in a function whose status is asked for.
    (set -e; "$@") >"$DIR/$name.log" 2>&1 &
    wait "$!" || status=$?
    if [ "$status" = 0 ] && [ -n "$pkg" ]; then
      rm -f "$DIR/todo/$pkg.$w"
      record_passed "$pkg"
    fi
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

start() { # name command...
  start_for "" "$@"
}

finish() { # waits for all that was started
  rc=$failed
  failed=0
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
# {{{ gpu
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
# }}}

# {{{ keyring
keyring() {
  "$CC" $STRICT packages/keyring/native/pion_keyring_win_test.c -lcrypt32 -o "$DIR/keyring.exe"
  "$DIR/keyring.exe"
}
# }}}

# {{{ sqlite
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
# }}}

# {{{ opus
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
# }}}

build() { # package test program flags and libraries..: the test itself at `-Og`, in a third of the time that `-O2` takes
  local n=packages/$1/native test=$2 exe=$3 pids=""
  local bridge="$n/pion_$1.c" flags=() libs=()
  shift 3
  for arg in "$@"; do
    case "$arg" in -l*|-fuse-ld=*|-Wl,*) libs+=("$arg") ;; *) flags+=("$arg") ;; esac
  done
  "$CC" $STRICT ${flags[@]+"${flags[@]}"} -c "$bridge" -o "$DIR/$exe.bridge.o" &
  pids="$!"
  "$CC" $STRICT -Og ${flags[@]+"${flags[@]}"} -c "$n/$test.c" -o "$DIR/$exe.test.o" &
  pids="$pids $!"
  all $pids
  "$CC" ${flags[@]+"${flags[@]}"} "$DIR/$exe.bridge.o" "$DIR/$exe.test.o" "${libs[@]}" -o "$DIR/$exe.exe"
}

# {{{ aio
aio_msvc_build() { # its tasks go from thread to thread, which the optimizer may spoil in the test, too: `-O2` for both
  CC=$CLANG
  "$CC" -print-target-triple | grep msvc
  build aio pion_aio_test aio-msvc -O2 -DPION_AIO_TESTING -fuse-ld=lld -Wl,-DEBUG:SYMTAB -lws2_32
}
# }}}

aio_pion_build() {
  PATH="${CC%/*}:$PATH" # for pionc, which calls the C compiler by name
  local one pids=""
  pionc test --no-run --json packages/aio # the C part is compiled once, before the others want it
  for one in threads fibers least; do
    pionc build -o "$DIR/aio-$one.exe" "packages/aio/e2e/$one" &
    pids="$pids $!"
  done
  all $pids
}

aio_msvc_pion_build() {
  export PATH="${CLANG%/*}:$PATH" CC=clang
  local one
  for one in fibers least; do # `lld-link` reads `LINK`, and so leaves in what the functions are called: `fibers` asks for that
    LINK=-DEBUG:SYMTAB pionc build -o "$DIR/aio-msvc-$one.exe" "packages/aio/e2e/$one"
  done
  cp -r packages/aio/e2e/least "$DIR/link-least"
  sed -i "s|\"\.\./\.\.\"|\"$(cygpath -m "$ROOT/packages/aio")\"|" "$DIR/link-least/pion.toml"
  printf '\n[link.amd64_win]\nflags = ["-fuse-ld=link"]\n' >>"$DIR/link-least/pion.toml"
  pionc build -o "$DIR/aio-link-least.exe" "$DIR/link-least"
}

threep_gpu_pion_build() {
  PATH="${CC%/*}:$PATH"
  pionc test --locked --no-run --json --package threep_gpu .
}

# The packages of Seep use what differs on Windows of `udp`, `fs_ops`, `netwatch` and `sqlite`. A check compiles no C.
seep_check() {
  pionc check --json --package seep_p2p --package seep_node --package seep_fs_host --package seep_blind_host \
    --package seep_runtime .
}

# {{{ updater_sys
updater_sys_build() {
  local n=packages/updater_sys/native d="$DIR/updater_sys" unit opt pids=""
  mkdir "$d"
  for unit in pion_updater_sys pion_updater_sys_win pion_updater_sys_test; do
    # (the test itself is not optimised: that would take longer than all the rest of it, see `build`)
    case $unit in *_test) opt=-Og ;; *) opt="" ;; esac
    "$CC" $STRICT $opt -DPION_UPDATER_SYS_TESTING -c "$n/$unit.c" -o "$d/$unit.o" &
    pids="$pids $!"
  done
  all $pids
  "$CC" -static "$d/pion_updater_sys.o" "$d/pion_updater_sys_win.o" "$d/pion_updater_sys_test.o" \
    -lwinhttp -lbcrypt -luserenv -ladvapi32 -lshell32 -lpthread -o "$DIR/updater_sys.exe"
}
# }}}

short_needed=0
last_needed=0
# Start the heaviest aio builds first within the Round 1 concurrency cap to avoid 5-way compiler thrashing.
start aio-pion-build aio_pion_build
# {{{ aio
if has aio; then
  last_needed=1
  start_for aio aio-build build aio pion_aio_test aio -static -DPION_AIO_TESTING -lws2_32 -lpthread
  start_for aio aio-msvc-build aio_msvc_build
fi
# }}}
start aio-msvc-pion-build aio_msvc_pion_build
start threep-gpu-pion-build threep_gpu_pion_build
# {{{ gpu
if has gpu; then
  start_for gpu gpu gpu
  start_for gpu gpu-msvc gpu_msvc
  package_submitted gpu
fi
# }}}
start seep-check seep_check
# {{{ tcp
if has tcp; then
  last_needed=1
  start_for tcp tcp-build build tcp pion_tcp_test tcp -static -DPION_TCP_TESTING -lws2_32 -lpthread
fi
# }}}
# {{{ udp
if has udp; then
  short_needed=1
  last_needed=1
  start_for udp udp-build build udp pion_udp_test udp -static -DPION_UDP_TESTING -lws2_32 -lpthread
fi
# }}}
# {{{ netwatch
if has netwatch; then
  short_needed=1
  start_for netwatch netwatch-build build netwatch pion_netwatch_test netwatch -static -DPION_NETWATCH_TESTING -liphlpapi -lws2_32 -lpthread
fi
# }}}
# {{{ fs_ops
if has fs_ops; then
  short_needed=1
  start_for fs_ops fs-ops-build build fs_ops pion_fs_ops_watch_win_test fs_ops -lbcrypt -lshell32 -lole32
fi
# }}}
# {{{ audio_out
if has audio_out; then
  short_needed=1
  start_for audio_out audio-out-build build audio_out pion_audio_out_test audio_out -DPION_AUDIO_OUT_TESTING -lole32
fi
# }}}
# {{{ updater_sys
if has updater_sys; then
  start_for updater_sys updater_sys-build updater_sys_build
fi
# }}}
# {{{ keyring
if has keyring; then
  start_for keyring keyring keyring
  package_submitted keyring
fi
# }}}
# {{{ sqlite
if has sqlite; then
  start_for sqlite sqlite sqlite
  package_submitted sqlite
fi
# }}}
# {{{ opus
if has opus; then
  start_for opus opus-mingw opus mingw "$CC"
  start_for opus opus-msvc opus_msvc
  start_for opus opus-external opus_external
  package_submitted opus
fi
# }}}
finish "built, and tested but for what must not be disturbed"

# Round 2
build_cap=0
export PION_SKIP_LAST_PORT=1
aio_pion() {
  local out
  PATH="${CC%/*}:$PATH"
  out=$(pionc test --json packages/aio) || { printf '%s\n' "$out"; return 1; }
  printf '%s\n' "$out"
  case "$out" in *'"ok":true'*) ;; *) return 1 ;; esac
  "$DIR/aio-threads.exe" | tee "$DIR/aio-threads.txt"
  tr -d '\r' <"$DIR/aio-threads.txt" | grep '^iocp: ok' >/dev/null
  "$DIR/aio-least.exe" # fails where a program may not have `Fibers`
  sh packages/aio/e2e/fibers/run.sh "$DIR/aio-fibers"
}

aio_msvc_pion() {
  local status=0
  "$DIR/aio-link-least.exe" || status=$?
  [ "$status" = 2 ] # `link.exe` has no `--wrap`: there are no `Fibers`, and the program has to be told
  "$DIR/aio-msvc-least.exe"
  sh packages/aio/e2e/fibers/run.sh "$DIR/aio-msvc-fibers"
}

threep_gpu_pion() {
  local out
  PATH="${CC%/*}:$PATH"
  out=$(pionc test --locked --json --package threep_gpu .) || { printf '%s\n' "$out"; return 1; }
  printf '%s\n' "$out"
  case "$out" in *'"ok":true'*) ;; *) return 1 ;; esac
  case "$out" in *'"failed":0'*) ;; *) return 1 ;; esac
  case "$out" in *'"deps_skipped":0'*) ;; *) return 1 ;; esac
  case "$out" in *'"total":0'*) echo "threep_gpu: ran 0 tests" >&2; return 1 ;; esac
  case "$out" in *'"pkg":"threep_gpu"'*) ;; *) echo "threep_gpu: missing pkg in JSON" >&2; return 1 ;; esac
}

short() {
  # {{{ udp
  if has udp; then
    "$DIR/udp.exe" poller
    "$DIR/udp.exe" multicast
  fi
  # }}}
  # {{{ netwatch
  if has netwatch; then
    "$DIR/netwatch.exe" multicast
    package_submitted netwatch
  fi
  # }}}
  # {{{ audio_out
  if has audio_out; then
    "$DIR/audio_out.exe"
    package_submitted audio_out
  fi
  # }}}
  # {{{ fs_ops
  if has fs_ops; then
    "$DIR/fs_ops.exe"
    package_submitted fs_ops
  fi
  # }}}
}

# {{{ tcp
if has tcp; then
  start_for tcp tcp "$DIR/tcp.exe"
fi
# }}}
# {{{ updater_sys
if has updater_sys; then
  start_for updater_sys updater_sys "$DIR/updater_sys.exe"
  package_submitted updater_sys
fi
# }}}
# {{{ aio
aio_msvc() { # what another compiler may do wrong: tasks that go from thread to thread, and where each one waits
  PION_AIO_ONLY="2 cores" "$DIR/aio-msvc.exe"
  PION_AIO_ONLY=held "$DIR/aio-msvc.exe"
  PION_AIO_ONLY=tasks "$DIR/aio-msvc.exe"
}
if has aio; then
  # Its tests mostly wait, so three programs share them (`is_mine` in `pion_aio_test.c`).
  mkdir "$DIR/aio-shared"
  for one in 1 2 3; do start_for aio "aio-$one" "$DIR/aio.exe" "$(cygpath -m "$DIR/aio-shared")"; done
  start_for aio aio-msvc aio_msvc
fi
# }}}
start aio-pion aio_pion
start aio-msvc-pion aio_msvc_pion
start threep-gpu-pion threep_gpu_pion
if [ "$short_needed" = 1 ]; then
  start udp-netwatch-audio_out-fs_ops short
fi
finish "all but the last ports"

# Round 3
last_ports() {
  unset PION_SKIP_LAST_PORT
  # {{{ udp
  if has udp; then
    "$DIR/udp.exe" poller_last_port
    package_submitted udp
  fi
  # }}}
  # {{{ tcp
  if has tcp; then
    "$DIR/tcp.exe" last_port
    package_submitted tcp
  fi
  # }}}
  # {{{ aio
  if has aio; then
    "$DIR/aio.exe" last_port
    package_submitted aio
  fi
  # }}}
}

if [ "$last_needed" = 1 ]; then
  start last-ports last_ports
fi
finish "all done"
