#!/bin/bash
# x.sh: what single changes in aio would bring, and where the time goes without them.
#
# HttpArena's load generator, requests, connections and pinning (split4: server on CPUs 0-1, generator on 2-3), but without its
# harness around each run, so that many builds of one server go by turns on one machine. Nothing here is a result for a table.
# Prints `XROW {json}` for every run and `XPERF ...` for the profiles. VARIANTS: "name:patches ...".
set -u
here=$(cd "$(dirname "$0")" && pwd); cd "$here"
ROUNDS=${ROUNDS:-6}; MACHINE=${MACHINE:-1}; SECS=${SECS:-3}
echo "MACHINE $(uname -r) | $(lscpu | sed -n 's/^Model name: *//p') | $(nproc) CPUs"
git clone -q https://github.com/http-arena/HttpArena arena && git -C arena checkout -q cc45c09a || exit 1
( sudo apt-get update -q; sudo apt-get install -y -q linux-tools-$(uname -r) ) > apt.log 2>&1 &
( cd arena; docker build -q --build-arg GCANNON_REF=a7ab6f907f87688652931cf04a0e2d9cf79e8a4a -t gcannon -f docker/gcannon.Dockerfile docker ) > gc.log 2>&1 &
docker build -q --target build -t pionbuild pion-aio > pb.log 2>&1 &
for o in $OTHERS; do docker build -q -t httparena-$o arena/frameworks/$o > b-$o.log 2>&1 & done
wait
mkdir -p v
for v in $VARIANTS; do bash mk.sh "$here/v" ${v%:*} ${v#*:} || exit 1; done
printf '%s\n' $VARIANTS | sed 's/:.*//' | xargs -P 4 -I{} sh -c 'docker run --rm -v "$PWD/v/{}:/v" -w /v/app pionbuild /opt/pion/bin/pionc build --release -o /v/server . > v/{}/log 2>&1 || { echo "BUILD FAILED {}"; tail -20 v/{}/log; }'
names=""; for v in $VARIANTS; do [ -x v/${v%:*}/server ] && names="$names ${v%:*}"; done
for o in $OTHERS; do docker image inspect httparena-$o > /dev/null 2>&1 && names="$names $o" || { echo "BUILD FAILED $o"; tail -5 b-$o.log; }; done
echo "built in $SECONDS s:$names"
( cd arena; source scripts/lib/common.sh; source scripts/lib/system.sh; system_tune ) 2>&1 | tail -3
sudo prlimit --pid $$ --memlock=unlimited:unlimited --nofile=1048576:1048576

begin() { # NAME: starts it on CPUs 0-1
  if [ -x v/$1/server ]; then taskset -c 0,1 v/$1/server > /dev/null 2>&1 & S=$!
  else
    docker rm -f -v x-$1 > /dev/null 2>&1
    docker run -d --name x-$1 --network host --cpuset-cpus 0-1 --security-opt seccomp=unconfined --ulimit memlock=-1:-1 --ulimit nofile=1048576:1048576 httparena-$1 > /dev/null
    S=$(docker inspect -f '{{.State.Pid}}' x-$1)
  fi
  for i in $(seq 100); do curl -s -o /dev/null --max-time 1 "http://localhost:8080/baseline11?a=1&b=2" && return 0; sleep 0.05; done
  echo "NOT UP $1"; return 1
}
end() { if [ -x v/$1/server ]; then kill $S; wait $S 2> /dev/null; else docker rm -f -v x-$1 > /dev/null 2>&1; fi; }
R=arena/requests
args() { case $1 in
  baseline) echo "--raw /r/get.raw,/r/post_cl.raw,/r/post_chunked.raw -c 512 -t 2 -d ${2}s -p 1";;
  limited-conn) echo "--raw /r/get.raw,/r/post_cl.raw,/r/post_chunked.raw -c 512 -t 2 -d ${2}s -p 1 -r 10";;
  async) echo "--raw /r/async-delay.raw -c 4096 -t 2 -d ${2}s -p 1";;
esac; }
load() { docker run --rm --name gc --network host --cpuset-cpus 2-3 --security-opt seccomp=unconfined --ulimit memlock=-1:-1 --ulimit nofile=1048576:1048576 -v "$here/$R:/r:ro" gcannon http://localhost:8080 $(args $1 $2) 2>&1; }
ran() { sudo cat /proc/$S/task/*/schedstat 2> /dev/null | awk '{s += $1} END {printf "%d", s / 1000}'; } # us on a CPU

for round in $(seq "$ROUNDS"); do for n in $(printf '%s\n' $names | shuf); do for p in $PROFILES; do
  [ "$n $p" = "libxev async" ] && continue # it has no such path
  begin $n || { end $n; continue; }
  a=$(ran); out=$(load $p $SECS); b=$(ran); mem=$(sudo awk '/VmRSS/{print $2}' /proc/$S/status)
  OUT="$out" python3 - "$MACHINE" $round $n $p $((b - a)) "${mem:-0}" <<'P'
import json, os, re, sys
o = os.environ["OUT"]; m, r, n, p, cpu, mem = sys.argv[1:]
t = lambda s: float(re.match(r"[\d.]+", s)[0]) * (1000 if s.endswith("ms") else 1e6 if re.search(r"\ds$", s) else 1)
q = re.search(r"(\d+) requests in ([\d.]+)s, (\d+) responses", o); l = re.search(r"Latency +(\S+) +(\S+) +(\S+) +(\S+)", o)
bad = re.search(r"3xx=(\d+), 4xx=(\d+), 5xx=(\d+)", o)
if not q or not l: print("XBAD", n, p, r, o[-400:].replace("\n", " | "))
else: print("XROW " + json.dumps(dict(machine=m, round=int(r), name=n, profile=p, rps=int(q[3]) / float(q[2]), n=int(q[3]), avg=t(l[1]), p50=t(l[2]), p99=t(l[4]),
  each=int(cpu) / int(q[3]), rss=int(mem), bad=sum(map(int, bad.groups())) if bad else -1)))
P
  end $n
done; done; done

P=$(ls /usr/lib/linux-tools/*/perf /usr/lib/linux-tools-*/perf 2> /dev/null | tail -1); [ -x "$P" ] || P=perf
sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
for p in $PROFILES; do for n in $PROFILED; do
  begin $n || continue
  echo "XPERF #### $p $n"
  base=$(sudo grep -m1 "/server$" /proc/$S/maps | cut -d- -f1)
  load $p 7 > gc.out & g=$!; sleep 2
  a=$(ran); sudo $P record -q -a -C 0,1 -e cpu-clock -F 4999 -o p.data -- sleep 3.5 > /dev/null 2>&1; b=$(ran); wait $g
  grep -o "[0-9]* responses" gc.out | sed 's/^/XPERF 7s: /'; echo "XPERF cpu us in 3.5 s: $((b - a))"
  sudo $P report -i p.data --sort comm,dso --stdio 2> /dev/null | grep -v '^#\|^$' | head -6 | sed 's/^/XPERF dso /'
  sudo $P report -i p.data --comm server --sort dso,symbol --stdio 2> /dev/null | grep '\[\.\]' | head -110 | sed 's/  *$//;s/^/XPERF user /'
  sudo $P report -i p.data --comm server --sort symbol --stdio 2> /dev/null | grep '\[k\]' | head -70 | sed 's/  *$//;s/^/XPERF kernel /'
  if [ -x v/$n/server ]; then
    sudo timeout 100 $P script -i p.data --comm server -F ip,sym,symoff,dso 2> /dev/null > s.txt
    python3 lines.py s.txt v/$n/server "$base" 2>&1 | sed 's/^/XPERF line /'
  fi
  end $n
done; done
echo "XDONE in $SECONDS s"
