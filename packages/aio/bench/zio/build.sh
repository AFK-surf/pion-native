#!/bin/bash
# build.sh OUT PART...: builds what suite.py runs, on Ubuntu.
#   base         zio-benchmarks at a fixed commit, with Go, Tokio and Asio
#   photon       PhotonLibOS and its programs
#   zio          zio's own programs with the release of zio
#   zio-main     the same with zio's main branch, as further rows
#   NAME=AIO[@PIONC]   our programs with that copy of packages/aio (and that toolchain: a directory or a commit of Pion)
#   runner       only bench.py, and the client of the network ones if ONLY names tcp_server
# LAYOUTS="0 7 8": zio, zio-main (their _native programs) and NAME are linked once for each number, with their functions shuffled,
# as zio/zio.7, zio/zio.8 .. and pion/NAME.7, pion/NAME.8 .. The number is the seed: the same one gives the same program again. 0
# leaves them in the order in which they came. See compare.py, which calls this.
# ONLY="sleep worker_pool": of these only so many programs. The others are queue_ping_pong and tcp_server.
# AUTO=1: NAME asks for no backend.
set -euo pipefail
from=$PWD here=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1"; out=$(cd "$1" && pwd); shift
W=${WORK:-$here/work}; mkdir -p "$W"; W=$(cd "$W" && pwd)
SUITE=26cd79f ZIO=v0.20.1 ZIO_MAIN=15801c16afac87810e3cecdcbf89214add5adacb XSYNC=f552fb0
PHOTON=${PHOTON_REF:-8a6a878f6182f9ae0d1cab9a4497bb2ab3e32f9b} GO=${GO_VERSION:-1.27.5} ZIG=${ZIG_VERSION:-0.17.1}
PION=278fa512027bc86f2c00671e14c244ad882c13db
only=${ONLY:-sleep queue_ping_pong worker_pool tcp_server}
CPU=${ZIG_CPU:-x86_64_v3}   # one build for all machines of a run

get() { # URL DIR z|J: unpacked there, whole or not at all
  [ -d "$2" ] || { rm -rf "$2.part"; mkdir -p "$2.part"; curl -fsSL "$1" | tar "x$3" -C "$2.part" --strip-components=1; mv "$2.part" "$2"; }; }
clone() { [ -d "$3" ] || { git clone -q "https://github.com/$1" "$3" && git -C "$3" -c advice.detachedHead=false checkout -q "$2"; }; }
suite() { clone lalinsky/zio-benchmarks $SUITE "$1/zio-benchmarks"; mkdir -p "$out"/{zig-out/bin,rust/target/release,cpp,driver}; cp "$1/zio-benchmarks/bench.py" "$out/"; }
zig_get() { get "https://ziglang.org/download/$ZIG/zig-x86_64-linux-$ZIG.tar.xz" "$W/zig-$ZIG" J; export PATH="$W/zig-$ZIG:$PATH"; }
each() { # COMMAND...: once for each layout, with its number as the last argument, as many at a time as there are processors
  local l run=(); for l in $LAYOUTS; do
    [ ${#run[@]} -lt "$(nproc)" ] || { wait "${run[0]}"; run=("${run[@]:1}"); }
    "$@" "$l" & run+=($!); done
  for l in "${run[@]}"; do wait "$l"; done; }
# In both links: --randomize-section-padding alone moves all of the program at once and hardly anything against anything else.
zig_link() { # TARGET PROGRAM LAYOUT: the linker, called as `zig build` called it, but that it leaves out what only a debugger reads
  mkdir -p "$1.$3"; local how=("--shuffle-sections=.text*=$3" "--randomize-section-padding=$3"); [ $3 != 0 ] || how=()
  zig $(sed "s#-o [^ ]*#-o $1.$3/$2#" "$2.link") --strip-debug "${how[@]}"; }
zig_program() { # TARGET PROGRAM: compiled by the command that `zig build` runs, which takes four times as long since it compiles itself first
  local b=${2}_native be=null f="-Ofast -target x86_64-native -mcpu $CPU"; [ $2 != tcp_server ] || b+=_io_uring be='"io_uring"'
  if [ ! -s $b.link ]; then   # `run` alone keeps the object for the links below. The program does not know --help, says so and ends
    rm -rf $b.cache   # what zig finds there it does not link again, and then it does not say how either
    printf 'pub const %s;\n' "backend: ?[]const u8 = $be" 'scheduling: []const u8 = "work_stealing"' 'resolve_beneath_mode: []const u8 = "strict"' \
      'no_hacks: bool = false' 'scheduler_metrics: bool = true' 'debug_cancel: bool = false' > $b.options.zig   # the defaults of zio's build.zig
    zig run --cache-dir $b.cache $f --dep zio -Mroot=src/${2}_native.zig $f --dep zio_build_options -Mzio=../zio/src/zio.zig -Mzio_build_options=$b.options.zig \
      -lc -ffunction-sections --verbose-link --name $b -- --help 2> $b.log || true   # without -ffunction-sections all functions are one block
    sed -n 's/.*\(ld\.lld --.*\)/\1/p' $b.log | tail -1 > $b.link; [ -s $b.link ] || { cat $b.log; exit 1; }
  fi
  each zig_link "$1" $b; }
zig_layouts() { # DIR TARGET
  cd "$1/zio-benchmarks"; [ -e .git/patched ] || { git apply "$here/zig-0.17.patch"; touch .git/patched; }
  for b in $only; do zig_program "$2" $b; done; }
pion_link() { # PROGRAM SOURCE LAYOUT: pionc takes the first ld.lld that it finds, unless there is an ld.mold
  local d="$W/ld/$3" how="'--shuffle-sections=.text*=$3' --randomize-section-padding=$3"; [ $3 != 0 ] || how=
  mkdir -p "$d" "$out/pion/$n.$3"; printf '#!/bin/sh\nexit 1\n' > "$d/ld.mold"
  printf '#!/bin/sh\nexec "%s" ld.lld "$@" %s\n' "$(command -v zig)" "$how" > "$d/ld.lld"
  chmod +x "$d"/ld.*; PATH="$d:$PATH" "$p/bin/pionc" build --release -o "$out/pion/$n.$3/$1" "$b/pion/$2"; }
pion_build() { # PROGRAM SOURCE
  if [ -z "${LAYOUTS-}" ]; then mkdir -p "$out/pion/$n"; "$p/bin/pionc" build --release -o "$out/pion/$n/$1" "$b/pion/$2"; return; fi
  pion_link "$1" "$2" "${LAYOUTS%% *}"; each pion_link "$1" "$2"; }   # the first one alone, so that the others find the C compiled
zig_build() { # DIR TARGET BENCHES...
  local d=$1 to=$2; shift 2; mkdir -p "$to"; cd "$d/zio-benchmarks"
  if [ -s "$here/zig-0.17.patch" ] && [ ! -e .git/patched ]; then git apply "$here/zig-0.17.patch"; touch .git/patched; fi
  local z="zig build -Doptimize=ReleaseFast -Dcpu=$CPU"
  $z -Dbench=$1; shift   # alone, since it builds the build itself
  { printf -- '-Dbench=%s\n' "$@"; printf -- '-Dbench=tcp_server_native -Dbackend=%s\n' io_uring epoll; } | xargs -P "$(nproc)" -L1 $z
  cp zig-out/bin/* "$to/"; }

for part; do
  echo "== $part"; cd "$from"   # the one before went elsewhere, and AIO and PIONC may be relative
  case $part in
  runner)
    suite "$W/z"
    case $only in *tcp_server*) get "https://go.dev/dl/go$GO.linux-amd64.tar.gz" "$W/go-$GO" z
      cd "$W/z/zio-benchmarks"; "$W/go-$GO/bin/go" build -o "$out/driver/tcp_driver" driver/tcp_driver.go ;; esac ;;
  base)
    suite "$W/z"; cd "$W/z/zio-benchmarks"
    get "https://go.dev/dl/go$GO.linux-amd64.tar.gz" "$W/go-$GO" z
    export PATH="$W/go-$GO/bin:$PATH"; go version; cargo --version; g++ --version | head -1
    for d in sleep queue_ping_pong worker_pool tcp_server; do (cd go && go build -o "$out/zig-out/bin/${d}_go" ./$d); done
    go build -o "$out/driver/tcp_driver" driver/tcp_driver.go
    (cd rust && cargo build --release --locked && for b in sleep queue_ping_pong worker_pool tcp_server; do cp target/release/$b "$out/rust/target/release/"; done)
    cd cpp && ./setup-asio.sh
    for b in sleep queue_ping_pong worker_pool tcp_server; do s=${b}_asio.cpp; [ -f $s ] || s=$b.cpp   # the flags of cpp/build.sh
      g++ -std=c++20 -O3 -Ilibs/asio/asio/include -o "$out/cpp/${b}_asio" $s -lpthread; done ;;
  photon)
    suite "$W/z"; cd "$W/z/zio-benchmarks/cpp"; PHOTON_REF=$PHOTON ./setup-photon.sh; ./setup-asio.sh; ./build.sh
    git -C libs/photon log -1 --format='photon %H %cd'; cp *_photon "$out/cpp/" ;;
  zio | zio-main)
    zig_get
    if [ -n "${LAYOUTS-}" ]; then l="$W/l-$part"; suite "$l"; clone lalinsky/zio "$([ $part = zio ] && echo $ZIO || echo $ZIO_MAIN)" "$l/zio"
      zig_layouts "$l" "$out/zio/$part"; continue; fi ;;&
  zio)
    suite "$W/z"; clone lalinsky/zio $ZIO "$W/z/zio"; clone lalinsky/xsync.zig $XSYNC "$W/z/xsync"
    zig_build "$W/z" "$out/zig-out/bin" sleep sleep_native queue_ping_pong queue_ping_pong_native worker_pool worker_pool_native tcp_server ;;
  zio-main)
    suite "$W/m"; clone lalinsky/zio $ZIO_MAIN "$W/m/zio"; clone lalinsky/xsync.zig $XSYNC "$W/m/xsync"
    zig_build "$W/m" "$out/zio/zio-main" sleep_native queue_ping_pong_native worker_pool_native ;;
  *=*)
    n=${part%%=*} d=${part#*=} p=$PION; case $d in *@*) p=${d##*@} d=${d%@*};; esac
    [ -d "$p" ] || { get "https://github.com/AFK-surf/pion/releases/download/ci-toolchains-${p:0:1}/pion-$p-linux-x86_64.tar.gz" "$W/pion-$p" z; p="$W/pion-$p"; }
    d=$(cd "$d" && pwd); p=$(cd "$p" && pwd); b="$W/b/$n"; rm -rf "$b"; mkdir -p "$b/aio" "$out"; cp -r "$here/pion" "$b/pion"
    tar c -C "$d" --exclude=./bench . | tar x -C "$b/aio"   # not `bench`, where all of this may lie
    sed -i 's#path = "../../../.."#path = "../../aio"#' "$b"/pion/*/pion.toml
    if [ -n "${AUTO-}" ]; then sed -i 's/backend=aio::Backend::Fibers, //' "$b"/pion/*/src/main.pion; if grep Backend:: "$b"/pion/*/src/main.pion; then exit 1; fi; fi
    "$p/bin/pionc" --version | cut -c1-140
    [ -z "${LAYOUTS-}" ] || zig_get   # for its linker
    start=yes; grep -q '^pub fn Io::start(' "$b/aio/src/aio.pion" || start=   # versions before 0.13.0 have only `concurrent`
    [ $start ] || sed -i 's/io\.start(g,/io.concurrent(g,/' "$b"/pion/*/src/main.pion
    for g in $only; do pion_build $g $g; done
    # Build the same program with only the call that starts each task changed.
    rm -f "$out/pion/$n/sleep_start"
    if [[ $start && " $only " = *" sleep "* ]]; then
      sed -i 's/io\.concurrent(g,/io.start(g,/' "$b/pion/sleep/src/main.pion"
      grep -Fq 'io.start(g,' "$b/pion/sleep/src/main.pion"
      pion_build sleep_start sleep
    fi
    cc -O2 -shared -fPIC -o "$out/no_uring.so" "$here/no_uring.c"
    # A Pion toolchain wants a newer C library than Ubuntu 22.04 has: there the programs run with the one of this machine.
    mkdir -p "$out/pionlib"; getconf GNU_LIBC_VERSION | cut -d' ' -f2 > "$out/pionlib/version"
    cp -L /lib64/ld-linux-x86-64.so.2 /lib/x86_64-linux-gnu/{libc,libm,libpthread}.so.? "$out/pionlib/" ;;
  *) echo "what is $part?" >&2; exit 1 ;;
  esac
done
