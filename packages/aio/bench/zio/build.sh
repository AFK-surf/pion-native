#!/bin/bash
# build.sh OUT PART...: builds what suite.py runs, on Ubuntu.
#   base         zio-benchmarks at a fixed commit, with Go, Tokio and Asio
#   photon       PhotonLibOS and its programs
#   zio          zio's own programs with the release of zio
#   zio-main     the same with zio's main branch, as further rows
#   NAME=AIO[@PIONC]   our programs with that copy of packages/aio (and that toolchain: a directory or a commit of Pion)
set -euo pipefail
from=$PWD here=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1"; out=$(cd "$1" && pwd); shift
W=${WORK:-$here/work}; mkdir -p "$W"; W=$(cd "$W" && pwd)
SUITE=26cd79f ZIO=v0.20.1 ZIO_MAIN=15801c16afac87810e3cecdcbf89214add5adacb XSYNC=f552fb0
PHOTON=${PHOTON_REF:-8a6a878f6182f9ae0d1cab9a4497bb2ab3e32f9b} GO=${GO_VERSION:-1.27.5} ZIG=${ZIG_VERSION:-0.17.1}
PION=1a85c58f0e4467963332ba776cddb6c969f8e3f6
CPU=${ZIG_CPU:-x86_64_v3}   # one build for all machines of a run

get() { # URL DIR z|J: unpacked there, whole or not at all
  [ -d "$2" ] || { rm -rf "$2.part"; mkdir -p "$2.part"; curl -fsSL "$1" | tar "x$3" -C "$2.part" --strip-components=1; mv "$2.part" "$2"; }; }
clone() { [ -d "$3" ] || { git clone -q "https://github.com/$1" "$3" && git -C "$3" -c advice.detachedHead=false checkout -q "$2"; }; }
suite() { clone lalinsky/zio-benchmarks $SUITE "$1/zio-benchmarks"; mkdir -p "$out"/{zig-out/bin,rust/target/release,cpp,driver}; cp "$1/zio-benchmarks/bench.py" "$out/"; }
zig_get() { get "https://ziglang.org/download/$ZIG/zig-x86_64-linux-$ZIG.tar.xz" "$W/zig-$ZIG" J; export PATH="$W/zig-$ZIG:$PATH"; }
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
  zio)
    zig_get; suite "$W/z"; clone lalinsky/zio $ZIO "$W/z/zio"; clone lalinsky/xsync.zig $XSYNC "$W/z/xsync"
    zig_build "$W/z" "$out/zig-out/bin" sleep sleep_native queue_ping_pong queue_ping_pong_native worker_pool worker_pool_native tcp_server ;;
  zio-main)
    zig_get; suite "$W/m"; clone lalinsky/zio $ZIO_MAIN "$W/m/zio"; clone lalinsky/xsync.zig $XSYNC "$W/m/xsync"
    zig_build "$W/m" "$out/zio/zio-main" sleep_native queue_ping_pong_native worker_pool_native ;;
  *=*)
    n=${part%%=*} d=${part#*=} p=$PION; case $d in *@*) p=${d##*@} d=${d%@*};; esac
    [ -d "$p" ] || { get "https://github.com/AFK-surf/pion/releases/download/ci-toolchains-${p:0:1}/pion-$p-linux-x86_64.tar.gz" "$W/pion-$p" z; p="$W/pion-$p"; }
    d=$(cd "$d" && pwd); p=$(cd "$p" && pwd); b="$W/b/$n"; rm -rf "$b"; mkdir -p "$b/aio" "$out/pion/$n"; cp -r "$here/pion" "$b/pion"
    tar c -C "$d" --exclude=./bench . | tar x -C "$b/aio"   # not `bench`, where all of this may lie
    sed -i 's#path = "../../../.."#path = "../../aio"#' "$b"/pion/*/pion.toml
    "$p/bin/pionc" --version | cut -c1-140
    for g in sleep queue_ping_pong worker_pool tcp_server; do "$p/bin/pionc" build --release -o "$out/pion/$n/$g" "$b/pion/$g"; done
    # Build the same program with only the call that starts each task changed. Older versions have no start.
    rm -f "$out/pion/$n/sleep_start"
    if grep -q '^pub fn Io::start(' "$b/aio/src/aio.pion"; then
      sed -i 's/io\.concurrent(g,/io.start(g,/' "$b/pion/sleep/src/main.pion"
      grep -Fq 'io.start(g,' "$b/pion/sleep/src/main.pion"
      "$p/bin/pionc" build --release -o "$out/pion/$n/sleep_start" "$b/pion/sleep"
    fi
    cc -O2 -shared -fPIC -o "$out/no_uring.so" "$here/no_uring.c"
    # A Pion toolchain wants a newer C library than Ubuntu 22.04 has: there the programs run with the one of this machine.
    mkdir -p "$out/pionlib"; getconf GNU_LIBC_VERSION | cut -d' ' -f2 > "$out/pionlib/version"
    cp -L /lib64/ld-linux-x86-64.so.2 /lib/x86_64-linux-gnu/{libc,libm,libpthread}.so.? "$out/pionlib/" ;;
  *) echo "what is $part?" >&2; exit 1 ;;
  esac
done
