#!/bin/bash
# prof2.sh: every user-space function of a server, the CPU time of each of its threads, and async with 32000 connections.
set -u
here=$(cd "$(dirname "$0")" && pwd)
export ENTRIES="pion-aio velvet tokio" PROFILES_TO_RUN=none ROUNDS=0 MODE=split
( sudo apt-get update -q; sudo apt-get install -y -q linux-tools-$(uname -r) ) > /tmp/apt.log 2>&1 &
cat > hosts/big4.sh <<'H'
source "$SOURCE_DIR/hosts/split4.sh"
IFS='|' read -r _a _b _c _d _e <<< "${PROFILES[async]}"
PROFILES[async]="$_a|$_b|$_c|32000|$_e"
H
bash run.sh || exit 1; wait
sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
P=$(ls /usr/lib/linux-tools/*/perf | tail -1); cd "$here/arena"
export SKIP_TUNE=true RUNS=1 SKIP_H3_LOADGEN=true COOLDOWN_TEST=1 DURATION=8s
for try in 1 2 3; do for x in split4:baseline split4:limited-conn split4:async big4:async; do for e in $ENTRIES; do
  export HOST_PROFILE=${x%:*}; profile=${x#*:}
  echo "PROF #### $HOST_PROFILE $profile $e $try"
  bash scripts/benchmark.sh $e $profile > /tmp/one.log 2>&1 & b=$!
  for i in $(seq 400); do pgrep -x gcannon > /dev/null && break; sleep 0.1; done; sleep 2
  p=$(docker inspect -f '{{.State.Pid}}' httparena-bench-$e)
  times() { for t in /proc/$p/task/*; do echo "$(basename $t) $(sed 's/.*) //' $t/stat | awk '{print $12+$13}')"; done | sort; }
  times > /tmp/t0; grep '^cpu[01] ' /proc/stat > /tmp/s0; sleep 2; times > /tmp/t1; grep '^cpu[01] ' /proc/stat > /tmp/s1
  join /tmp/t0 /tmp/t1 | awk '$3-$2>2{printf "PROF thread %d: %d%%\n", $1, ($3-$2)/2}'
  paste /tmp/s0 /tmp/s1 | awk '{printf "PROF %s idle %d%%\n", $1, ($16-$5)/2}'
  if [ $try = 1 ]; then
    c=$(docker exec httparena-bench-$e true 2>/dev/null; echo); sudo $P record -q -a -C 0,1 -e cpu-clock -F 4999 -o /tmp/p.data -- sleep 2.5 > /dev/null 2>&1
    rm -rf /tmp/fs; mkdir /tmp/fs; docker cp httparena-bench-$e:/ /tmp/fs > /dev/null 2>&1
    sudo $P report -i /tmp/p.data --symfs /tmp/fs --comm $(cat /proc/$p/comm) --sort dso,symbol --stdio 2>/dev/null | grep '\[\.\]' | head -120 | sed 's/  *$//;s/^/PROF user /'
  fi
  wait $b; grep -a "^=== Best\|CPU \|Status\|did not\|Latency " /tmp/one.log | sed 's/^/PROF /'
done; done; done
echo "PROF DONE"
