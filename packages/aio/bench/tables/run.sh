#!/bin/bash
# run.sh OUT ROUNDS DATA: what table.py reads, one line for each server with each setting and for each way to a file, in another order each round.
# OUT is from build.sh. DATA and DATA.direct are files of 1 GiB, which are made where there are none. It wants four processors: the server has the first one or two,
# the clients have the rest. A round takes some 4 minutes, or a part of it with ONLY=one, ONLY=two (the server on so many cores) or ONLY=file (only the files).
set -u
out=$1 rounds=$2 data=$3 port=20000
ulimit -n 65536
echo "system $(uname -sr)"; echo "processor $(sed -n 's/^model name.*: //p' /proc/cpuinfo | head -1)"
for file in "$data" "$data.direct"; do [ -s "$file" ] || head -c 1073741824 /dev/urandom > "$file"; done
# What goes past the page cache has a file of its own, no page of which is in memory: over one a `direct` write may have to wait, so tasks hand it to a thread
dd of="$data.direct" oflag=nocache conv=notrunc,fdatasync count=0 2> /dev/null
sync "$data"; echo "disk $(df --output=fstype "$data" | tail -1)"

serves() { # ROUND CONNECTIONS RATE CORES WHO KIND. RATE: messages a second, 0: as many as they can. WHO talks: all, half, half of them at `one` core,
  # or 1000 and then all: the others `come` at once
  local round=$1 conns=$2 rate=$3 cores=$4 who=$5 kind=$6 server=0 clients=1,2,3 threads=3
  [ "$cores" = 1 ] || { server=0,1 clients=2,3 threads=2; }
  port=$((port + 1))
  case $kind in
    hand) set -- /usr/bin/env THREADS="$cores" "$out/srv" poller $port "$conns" ;; # `load` wants a path
    batch) set -- "$out/echo" uring batch $port ;;
    batch-epoll) set -- "$out/echo" epoll batch $port ;;
    standing) set -- "$out/echo" uring standing $port ;;
    standing-epoll) set -- "$out/echo" epoll standing $port ;;
    zig17) set -- "$out/std_io.zig17" echo threaded $port "$cores" ;;
    zig18) set -- "$out/std_io.zig18" echo evented $port "$cores" ;;
    *) set -- "$out/echo" "$kind" tasks $port ;;
  esac
  local with=(WARM=1200 SEED="$round")
  [ "$rate" = 0 ] || with+=(RATE="$rate")
  case $who in half) with+=(HOT=3) ;; one) with+=(HOT=1) ;; come) with+=(BASE=1000) ;; esac
  echo "echo $round $conns $rate $cores $who $kind $(env "${with[@]}" timeout 60 "$out/load" $port "$conns" 1 $server $clients $threads -- "$@" 2> /dev/null | tr '\n' ' ')"
}
reads() { # ROUND read|write MANY DIRECT KIND. KIND-1: with `cores=1`
  local round=$1 how=$2 many=$3 direct=$4 kind=$5 x=rand file=$data cores=0
  [ "$direct" = 0 ] || file=$data.direct
  case $kind in
    hand)
      [ "$how" = read ] || x=write
      echo "file $round $how $many $direct $kind $("$out/file" pread $x "$many" "$direct" 4096 "$file" 0.4 | awk '{ printf "ops %d us 400000 cpu %d", $2 * 0.4, $2 * 0.4 * $3 / 1000 }')"
      return ;;
    batch) set -- "$out/files" uring ;;
    zig17) set -- "$out/std_io.zig17" file threaded ;;
    zig18) set -- "$out/std_io.zig18" file evented ;;
    *-1) set -- "$out/files" "${kind%-1}"; cores=1 ;;
    *) set -- "$out/files" "$kind" ;;
  esac
  echo "file $round $how $many $direct $kind $(timeout 30 "$out/cpu" "$@" "$how" "$many" "$direct" "$file" 400 $([ $cores = 0 ] || echo $cores) 2> /dev/null)"
}
cells() { # all that one round does
  local kind c
  if [ "${ONLY:-one}" = one ]; then
    for kind in hand auto fibers threads batch batch-epoll standing standing-epoll zig17 zig18; do
      for c in "100 0" "1000 0" "5000 0" "5000 40000"; do echo "serves $c 1 all $kind"; done
    done
    for kind in hand auto fibers threads batch zig17 zig18; do echo "serves 5000 0 1 come $kind"; done
  fi
  if [ "${ONLY:-two}" = two ]; then
    for kind in hand auto fibers threads zig17 zig18; do echo "serves 5000 0 2 all $kind"; done
    for kind in auto fibers zig18; do for c in "100 0 2 all" "5000 0 2 half" "5000 0 2 one"; do echo "serves $c $kind"; done; done
  fi
  if [ "${ONLY:-file}" = file ]; then
    for kind in hand auto fibers threads batch zig17 zig18; do
      for c in "read 1 0" "read 32 0" "write 1 0" "write 32 0" "read 1 1" "read 32 1" "write 1 1" "write 32 1"; do echo "reads $c $kind"; done
    done
    for kind in auto-1 fibers-1; do for c in "read 32 0" "write 32 0" "read 32 1" "write 32 1"; do echo "reads $c $kind"; done; done
  fi
}
for round in $(seq "$rounds"); do
  cat "$data" > /dev/null
  while read -r what cell; do
    # shellcheck disable=SC2086
    $what "$round" $cell < /dev/null
    case $cell in write*) sync "$data" ;; esac
  done < <(cells | shuf)
done
