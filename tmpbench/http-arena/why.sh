#!/bin/bash
# compare.sh NAME=AIO...: the server in pion-aio/ on several copies of packages/aio, by turns on this machine.
#
#   ./compare.sh old=/some/packages/aio new=/other/packages/aio > compare.log
#   python3 compare.py compare.log
#
# For whoever changes aio: HttpArena's load generator, requests, connections and CPUs (0 and 1 for the server, 2 and 3 for
# the generator) without its scripts around each run, so a round takes seconds. What it prints is no result to publish.
#   ROUNDS=6  SECS=3  PROFILES="baseline limited-conn async"   also latency-10k and latency-1m, where "CPU each" is what counts
#   WHERE="new"   where the time goes in these, by function and by line of source (needs perf)
# Needs Docker, sudo and a machine with nothing else to do: it changes settings of the kernel, as HttpArena does.
set -u
here=$(cd "$(dirname "$0")" && pwd); work=${WORK:-$here/work}; from=$PWD; mkdir -p "$work/v"; cd "$work" || exit 1
ROUNDS=${ROUNDS:-6} SECS=${SECS:-3} PROFILES=${PROFILES:-baseline limited-conn async} WHERE=${WHERE:-}
source "$here/pins.sh"
echo "MACHINE $(uname -r) | $(lscpu | sed -n 's/^Model name: *//p') | $(nproc) CPUs"
[ -d arena ] || git clone -q https://github.com/http-arena/HttpArena arena; git -C arena checkout -q $ARENA_REV || exit 1
docker build -q --build-arg GCANNON_REF=$GCANNON_REV -t gcannon -f arena/docker/gcannon.Dockerfile arena/docker > /dev/null &
docker build -q -t zrk:local -f arena/docker/zrk.Dockerfile arena/docker > /dev/null &
docker build -q --target build -t pion-aio-build "$here/pion-aio" > /dev/null &
wait

names=""
for v; do
  n=${v%%=*} d=$work/v/${v%%=*}; [[ $v = ?*=?* ]] || { echo "$v is not NAME=AIO"; exit 1; }
  sudo rm -rf "$d"; mkdir -p "$d/aio" # the container that builds writes as root
  (cd "$from" && tar c -C "${v#*=}" --exclude=./bench .) | tar x -C "$d/aio" || exit 1 # not `bench`, where all of this may lie
  cp -r "$here/pion-aio" "$d/app" && rm "$d/app/pion.lock" || exit 1
  sed -i 's#^aio = .*#aio = { path = "../aio" }#' "$d/app/pion.toml"
  printf '\n[link.dep.aio]\ncc_flags = ["-g"]\n' >> "$d/app/pion.toml"
  docker run --rm -v "$d:/v" -w /v/app pion-aio-build /opt/pion/bin/pionc build --release -o /v/server . > "$d/log" 2>&1 ||
    { echo "$n does not build"; tail -20 "$d/log"; exit 1; }
  names="$names $n"
done
echo "NAMES$names"
( cd arena; source scripts/lib/common.sh; source scripts/lib/system.sh; system_tune ) > tune.log 2>&1
sudo prlimit --pid $$ --memlock=unlimited:unlimited --nofile=1048576:1048576

S=""
begin() { # NAME
  for _ in $(seq 100); do
    # once more if it ended: the kernel holds the last one's port for some ms longer than that one lived, for its ring
    [ -n "$S" ] && kill -0 "$S" 2> /dev/null || { taskset -c 0,1 "v/$1/server" > server.log 2>&1 & S=$!; }
    curl -s -o /dev/null --max-time 1 "http://localhost:8080/baseline11?a=1&b=2" && return; sleep 0.05
  done
  echo "$1 does not answer"; tail -5 server.log; exit 1
}
end() { kill "$S"; wait "$S" 2> /dev/null; S=""; }
load() { # PROFILE SECONDS, as in arena/scripts/lib/tools/{gcannon,zrk}.sh
  local r=/r/get.raw,/r/post_cl.raw,/r/post_chunked.raw c=512 more="" on
  on="docker run --rm --init --network host --cpuset-cpus 2-3 --security-opt seccomp=unconfined --ulimit memlock=-1:-1 --ulimit nofile=1048576:1048576"
  case $1 in
    limited-conn) more="-r 10" ;;
    async) r=/r/async-delay.raw c=4096 ;;
    async-8k) r=/r/async-delay.raw c=8192 ;;
    async-16k) r=/r/async-delay.raw c=16384 ;;
    latency-10k) more=10000 ;;
    latency-1m) more=1000000 ;;
  esac
  case $1 in
    latency*) $on zrk:local -t 2 -c 1024 -d "$2s" -R $more --format json --plain "http://localhost:8080/baseline11?a=1&b=2" 2>&1 ;;
    *) $on -v "$work/arena/requests:/r:ro" gcannon http://localhost:8080 --raw $r -c $c -t 2 -d "$2s" -p 1 $more 2>&1 ;;
  esac
}
ran() { cat /proc/$S/task/*/schedstat | awk '{ns += $1} END {printf "%d", ns / 1000}'; } # µs on a CPU, with the generator's warm-up some per cent too many


P=$(ls /usr/lib/linux-tools/*/perf 2> /dev/null | tail -1); P=${P:-perf}; $P --version
sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
rate() { grep -o "in [0-9.]*s, [0-9]* responses" <<< "$1" | awk '{sub("s,","",$2); printf "%.0f", $3/$2}'; }
for p in async async-8k async-16k; do for n in mainC mainRC mainLC mainMC; do
  begin "$n"; out=$(load "$p" 4); end; echo "COUNT $p $n $(rate "$out") requests/s"; grep ASKS server.log | tail -2 | sed "s/^/COUNT $p $n /"
done; done
for p in async-8k async async-16k; do for n in main mainR mainL; do
  begin "$n"; load "$p" 7 > out.txt & l=$!; sleep 2
  nstat -n; sudo "$P" stat -a -C 0,1 -e context-switches,cpu-migrations,syscalls:sys_enter_io_uring_enter,sched:sched_wakeup,sched:sched_waking,irq_vectors:reschedule_entry,irq_vectors:call_function_single_entry,irq_vectors:local_timer_entry,softirq:softirq_entry,cache-misses,L1-dcache-load-misses,dTLB-load-misses,instructions,cycles -- sleep 1.5 > stat.txt 2>&1
  nstat -z > net.txt; sudo "$P" record -q -a -C 0,1 -e cpu-clock -F 4999 -g -o perf.data -- sleep 2 > /dev/null 2>&1; wait $l; end
  echo "WHY #### $p $n $(rate "$(cat out.txt)") requests/s"; grep -v '^ *$' stat.txt | sed 's/^/WHY stat /'
  grep -E "^(TcpInSegs|TcpOutSegs|TcpExtDelayedACKs|TcpExtTCPPureAcks|TcpExtTCPHPAcks|TcpExtTCPHPHits|TcpExtDelayedACKLocked|TcpExtTCPOrigDataSent|TcpExtTCPDelivered|TcpExtTCPAutoCorking|TcpRetransSegs) " net.txt | sed 's/^/WHY net /'
  sudo "$P" report -i perf.data --no-children -g none --stdio --sort comm 2> /dev/null | grep -v '^#\|^$' | head -6 | sed 's/^/WHY who /'
  sudo "$P" report -i perf.data --comm server --no-children -g none --stdio --sort dso,symbol 2> /dev/null | grep -v '^#\|^$' | head -90 | sed 's/^/WHY own /'
  sudo "$P" report -i perf.data --comm server --children -g none --stdio --sort symbol 2> /dev/null | grep -v '^#\|^$' | head -170 | sed 's/^/WHY all /'
done; done
echo "WHY DONE after $SECONDS s"
