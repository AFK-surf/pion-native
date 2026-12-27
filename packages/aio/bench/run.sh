#!/bin/sh
# Builds the measuring programs and makes one short round of the echo on this machine. Linux only.
# run.sh [connections] [seconds] [server cpus] [client cpus]
set -eu
cd "$(dirname "$0")"
OUT="${OUT:-$(mktemp -d)}"
for p in srv file send names; do
  cc -std=gnu11 -O2 -I../native "$p.c" rt.c ../native/pion_aio.c -lpthread -o "$OUT/$p"
done
cc -std=gnu11 -O2 load.c -lpthread -lm -o "$OUT/load"
conns="${1:-100}" secs="${2:-2}" server="${3:-0}" clients="${4:-1}"
ulimit -n "$((conns * 2 + 1000))"
port=18080
for kind in poller uring pkg-uring all-uring pkg-epoll all-epoll dir; do
  port=$((port + 1))
  printf '%-10s ' "$kind"
  "$OUT/load" "$port" "$conns" "$secs" "$server" "$clients" 1 -- "$OUT/srv" "$kind" "$port" "$conns" 2>/dev/null ||
    echo "did not run"
done
echo "built in $OUT"
