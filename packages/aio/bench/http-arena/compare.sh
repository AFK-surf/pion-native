#!/bin/bash
# compare.sh NAME=AIO...: the server in pion-aio/ on several copies of packages/aio, by turns on this machine.
#
#   ./compare.sh old=/some/packages/aio new=/other/packages/aio > compare.log
#   python3 compare.py compare.log
#
# For whoever changes aio: HttpArena's load generator, requests, connections and CPUs (0 and 1 for the server, 2 and 3 for
# the generator) without its scripts around each run, so a round takes seconds. What it prints is no result to publish.
#   ROUNDS=6  SECS=3  PROFILES="baseline limited-conn async"   also async-8192 (so many connections, not 4096), and
#                 latency-10k and latency-1m, where "CPU each" is what counts
#   OTHERS="velvet tokio"   entries of HttpArena that take turns with them
#   AUTO="auto"   in the server with these copies `Io::open` is given no backend, as in most programs
#   WHERE="new"   where the time goes in these copies, by function and by line of source (needs perf)
# Needs Docker, sudo and a machine with nothing else to do: it changes settings of the kernel, as HttpArena does.
set -u
here=$(cd "$(dirname "$0")" && pwd); work=${WORK:-$here/work}; from=$PWD; mkdir -p "$work/v"; cd "$work" || exit 1
ROUNDS=${ROUNDS:-6} SECS=${SECS:-3} PROFILES=${PROFILES:-baseline limited-conn async} WHERE=${WHERE:-}
source "$here/pins.sh"
echo "MACHINE $(uname -r) | $(lscpu | sed -n 's/^Model name: *//p') | $(nproc) CPUs"
[ -d arena ] || git clone -q https://github.com/http-arena/HttpArena arena; git -C arena checkout -q $ARENA_REV || exit 1
# Wait for every build. A bare wait can hide a failure and leave us using an old image.
builds=()
docker build -q --build-arg GCANNON_REF=$GCANNON_REV -t gcannon -f arena/docker/gcannon.Dockerfile arena/docker > /dev/null &
builds[$!]=gcannon
docker build -q -t zrk:local -f arena/docker/zrk.Dockerfile arena/docker > /dev/null &
builds[$!]=zrk:local
docker build -q --target build -t pion-aio-build "$here/pion-aio" > /dev/null &
builds[$!]=pion-aio-build
for o in ${OTHERS:-}; do
  docker build -q -t "httparena-$o" "arena/frameworks/$o" > "$o.log" 2>&1 &
  builds[$!]="httparena-$o"
done
failed=0
for pid in "${!builds[@]}"; do
  if ! wait "$pid"; then
    image=${builds[pid]}
    echo "$image failed" >&2
    if [[ $image = httparena-* ]]; then tail -20 "${image#httparena-}.log" >&2; fi
    failed=1
  fi
done
if ((failed)); then exit 1; fi

names=""
for v; do
  n=${v%%=*} d=$work/v/${v%%=*}; [[ $v = ?*=?* ]] || { echo "$v is not NAME=AIO"; exit 1; }
  sudo rm -rf "$d"; mkdir -p "$d/aio" # the container that builds writes as root
  (cd "$from" && tar c -C "${v#*=}" --exclude=./bench .) | tar x -C "$d/aio" || exit 1 # not `bench`, where all of this may lie
  cp -r "$here/pion-aio" "$d/app" && rm "$d/app/pion.lock" || exit 1
  sed -i 's#^aio = .*#aio = { path = "../aio" }#' "$d/app/pion.toml"
  [[ " ${AUTO:-} " != *" $n "* ]] || sed -i 's/backend=aio::Backend::Fibers, //' "$d/app/src/main.pion"
  printf '\n[link.dep.aio]\ncc_flags = ["-g"]\n' >> "$d/app/pion.toml"
  docker run --rm -v "$d:/v" -w /v/app pion-aio-build /opt/pion/bin/pionc build --release -o /v/server . > "$d/log" 2>&1 ||
    { echo "$n does not build"; tail -20 "$d/log"; exit 1; }
  names="$names $n"
done
for o in ${OTHERS:-}; do docker image inspect "httparena-$o" > /dev/null 2>&1 || { echo "$o does not build"; tail -20 "$o.log"; exit 1; }; done
names="$names ${OTHERS:-}"
echo "NAMES$names"
S=""
trap '[ -z "$S" ] || end "$n"; ( cd arena; source scripts/lib/common.sh; source scripts/lib/system.sh; system_restore ) >> tune.log 2>&1' EXIT
( cd arena; source scripts/lib/common.sh; source scripts/lib/system.sh; system_tune ) > tune.log 2>&1
sudo prlimit --pid $$ --memlock=unlimited:unlimited --nofile=1048576:1048576

free="--network host --security-opt seccomp=unconfined --ulimit memlock=-1:-1 --ulimit nofile=1048576:1048576"
start() { # NAME
  if [ -d "v/$1" ]; then taskset -c 0,1 "v/$1/server" > server.log 2>&1 & S=$!; return; fi
  docker rm -f -v aio-compare > /dev/null 2>&1
  # some do not start without the files that HttpArena gives to all of them
  docker run -d --name aio-compare --cpuset-cpus 0-1 $free -v "$work/arena/data/dataset.json:/data/dataset.json:ro" -v "$work/arena/data/static:/data/static:ro" \
    -v "$work/arena/certs:/certs:ro" "httparena-$1" > server.log 2>&1 && S=$(docker inspect -f '{{.State.Pid}}' aio-compare)
}
begin() { # NAME
  for _ in $(seq 100); do
    # once more if it ended: the kernel holds the last one's port for some ms longer than that one lived, for its ring
    [ -n "$S" ] && [ -d "/proc/$S" ] || start "$1"
    if curl -s -o /dev/null --max-time 1 "http://localhost:8080/baseline11?a=1&b=2"; then
      [ -d "v/$1" ] || S=$(docker top aio-compare -eo pid | tail -n +2) # these may be several processes
      return
    fi
    sleep 0.05
  done
  echo "$1 does not answer"; if [ -d "v/$1" ]; then tail -5 server.log; else docker logs --tail 5 aio-compare 2>&1; fi; exit 1
}
end() { # NAME
  if [ -d "v/$1" ]; then kill "$S"; wait "$S" 2> /dev/null; else docker rm -f -v aio-compare > /dev/null; fi
  S=""
}
load() { # PROFILE SECONDS, as in arena/scripts/lib/tools/{gcannon,zrk}.sh
  local r=/r/get.raw,/r/post_cl.raw,/r/post_chunked.raw c=512 more="" on
  on="docker run --rm --init --cpuset-cpus 2-3 $free"
  case $1 in
    limited-conn) more="-r 10" ;;
    async) r=/r/async-delay.raw c=4096 ;;
    async-*) r=/r/async-delay.raw c=${1#async-} ;;
    latency-10k) more=10000 ;;
    latency-1m) more=1000000 ;;
  esac
  case $1 in
    latency*) $on zrk:local -t 2 -c 1024 -d "$2s" -R $more --format json --plain "http://localhost:8080/baseline11?a=1&b=2" 2>&1 ;;
    *) $on -v "$work/arena/requests:/r:ro" gcannon http://localhost:8080 --raw $r -c $c -t 2 -d "$2s" -p 1 $more 2>&1 ;;
  esac
}
# µs on a CPU, with the generator's warm-up some per cent too many; then the KiB that they hold
ran() { awk '{ns += $1} END {printf "%d", ns / 1000}' $(printf '/proc/%s/task/*/schedstat ' $S); }
held() { awk '/^VmRSS/ {kib += $2} END {print kib}' $(printf '/proc/%s/status ' $S); }

for round in $(seq "$ROUNDS"); do for n in $(printf '%s\n' $names | shuf); do for p in $PROFILES; do
  begin "$n"; a=$(ran); out=$(load "$p" "$SECS"); b=$(ran)
  python3 "$here/compare.py" --row "$n" "$p" "$round" $((b - a)) "$(held)" <<< "$out"
  end "$n"
done; done; done

P=$(ls /usr/lib/linux-tools/*/perf 2> /dev/null | tail -1); P=${P:-perf}
for n in $WHERE; do for p in $PROFILES; do
  begin "$n"; from=$(grep -m1 "/server$" /proc/$S/maps | cut -d- -f1)
  load "$p" 7 > /dev/null & l=$!; sleep 2
  sudo "$P" record -q -a -C 0,1 -e cpu-clock -F 4999 -o perf.data -- sleep 3.5 > /dev/null 2>&1; wait $l
  echo "WHERE $n $p"
  sudo "$P" script -i perf.data --comm server -F ip,sym,symoff,dso 2> /dev/null > samples
  python3 "$here/lines.py" samples "v/$n/server" "$from"
  end "$n"
done; done
