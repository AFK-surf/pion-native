#!/bin/bash
# perflat.sh: where the CPU time of a server goes at a fixed rate (HttpArena's latency profiles, server on CPUs 0 and 1).
set -u
here=$(cd "$(dirname "$0")" && pwd); export WORK=$here/work; mkdir -p "$WORK"
( sudo apt-get update -q; sudo apt-get install -y -q linux-tools-$(uname -r) ) > /tmp/apt.log 2>&1; P=$(ls /usr/lib/linux-tools/*/perf 2> /dev/null | tail -1); P=${P:-$(command -v perf)}
[ -x "$P" ] || { echo "no perf"; tail -20 /tmp/apt.log; exit 1; }
$P --version
E1="pion-aio velvet tokio zix"
MODE=split ROUNDS=0 PROFILES=latency-10k ENTRIES="$E1" "$here/http-arena/run.sh" > /tmp/build.log 2>&1 || { tail -40 /tmp/build.log; exit 1; }
grep -a "MACHINE\|does not build" /tmp/build.log
sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
cd "$WORK/arena"
export HOST_PROFILE=split4 SKIP_TUNE=true RUNS=1 SKIP_H3_LOADGEN=true COOLDOWN_TEST=1
for profile in latency-10k latency-1m; do for e in $E1; do
  echo "PERF #### $profile $e"
  bash scripts/benchmark.sh $e $profile > /tmp/one.log 2>&1 & b=$!
  for i in $(seq 400); do pgrep -x zrk > /dev/null && break; sleep 0.1; done; sleep 3
  p=$(docker inspect -f '{{.State.Pid}}' httparena-bench-$e); c=$(cat /proc/$p/comm)
  sudo $P stat -a -C 0,1 -e context-switches,cpu-migrations,raw_syscalls:sys_enter,syscalls:sys_enter_io_uring_enter,syscalls:sys_enter_epoll_wait,syscalls:sys_enter_epoll_ctl,syscalls:sys_enter_recvfrom,syscalls:sys_enter_sendto,syscalls:sys_enter_read,syscalls:sys_enter_write,syscalls:sys_enter_writev,syscalls:sys_enter_futex,sched:sched_wakeup,irq_vectors:reschedule_entry,irq_vectors:call_function_single_entry,irq_vectors:local_timer_entry -- sleep 4 2>&1 | sed 's/^/PERF stat /;/^PERF stat *$/d'
  sudo $P record -q -a -C 0,1 -e cpu-clock -F 4999 -g -o /tmp/p.data -- sleep 9 > /dev/null 2>&1
  rm -rf /tmp/fs; mkdir /tmp/fs; docker cp httparena-bench-$e:/ /tmp/fs > /dev/null 2>&1
  wait $b; grep -a "^=== Best\|exact CPU\|^=== Fixed" /tmp/one.log | sed 's/^/PERF /'
  R="sudo $P report -i /tmp/p.data --symfs /tmp/fs -g none --stdio"; echo "PERF comm $c"
  sudo $P report -i /tmp/p.data --no-children -g none --stdio --sort comm 2> /dev/null | grep -v '^#\|^$' | head -8 | sed 's/^/PERF who /'
  $R --comm $c --no-children --sort dso,symbol 2> /dev/null | grep -v '^#\|^$' | head -70 | sed 's/^/PERF own /'
  sudo $P report -i /tmp/p.data --comm $c --children -g none --stdio --sort symbol 2> /dev/null | grep -v '^#\|^$' | head -130 | sed 's/^/PERF all /'
done; done
echo "PERF DONE"
