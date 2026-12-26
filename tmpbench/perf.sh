#!/bin/bash
# perf.sh: where the CPU time of a server goes, under HttpArena's own load (split4: server on CPUs 0-1).
# ENTRIES, PROFILES_TO_RUN as in run.sh; "pion-aio-o2" is pion-aio with aio's C compiled with -O2 -g. ROUNDS plain rounds
# (a ROW each, no profiler) come first, then one profiled run each.
set -u
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$here/arena"; git clone -q https://github.com/http-arena/HttpArena "$here/arena"; cd "$here/arena"; git checkout -q cc45c09a || exit 1
sudo apt-get install -y -q linux-tools-$(uname -r) > /tmp/apt.log 2>&1 || { sudo apt-get update -q > /dev/null; sudo apt-get install -y -q linux-tools-$(uname -r) linux-tools-common > /tmp/apt.log 2>&1 || tail -5 /tmp/apt.log; }
sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
cp -r "$here/pion-aio-o2" frameworks/pion-aio-o2; printf '\n[link.dep.aio]\ncc_flags = ["-O2", "-g"]\n' >> frameworks/pion-aio-o2/pion.toml
cd "$here" && MODE=split bash run.sh || exit 1
cd "$here/arena"
P=$(ls /usr/lib/linux-tools/*/perf | tail -1); [ -x "$P" ] || P=perf; $P --version
export HOST_PROFILE=split4 SKIP_TUNE=true RUNS=1 SKIP_H3_LOADGEN=true COOLDOWN_TEST=1 DURATION=8s
for e in $ENTRIES; do # the binaries, for the symbols after the containers are gone
  c=$(docker create httparena-$e); mkdir -p /tmp/fs/$e; docker export $c | tar x -C /tmp/fs/$e 2>/dev/null; docker rm $c > /dev/null
  find /tmp/fs/$e -type f -perm -u+x -size +20k 2>/dev/null | grep -v "/usr/\(bin\|sbin\)" | xargs -r -n1 sudo $P buildid-cache -a 2>/dev/null
done
for profile in ${PROFILES_TO_RUN//,/ }; do for e in $ENTRIES; do
  python3 -c 'import json,sys; sys.exit(sys.argv[2] not in json.load(open("frameworks/%s/meta.json" % sys.argv[1]))["tests"])' $e $profile || continue
  echo "PERF #### $profile $e"
  bash scripts/benchmark.sh $e $profile > /tmp/one.log 2>&1 & b=$!
  for i in $(seq 300); do pgrep -x gcannon > /dev/null && break; sleep 0.1; done; sleep 1.5
  sudo $P stat -a -C 0,1 -e context-switches,cpu-migrations,raw_syscalls:sys_enter,syscalls:sys_enter_io_uring_enter,syscalls:sys_enter_epoll_wait,syscalls:sys_enter_recvfrom,syscalls:sys_enter_sendto,syscalls:sys_enter_read,syscalls:sys_enter_write,syscalls:sys_enter_futex -- sleep 1.5 2>&1 | sed 's/^/PERF stat /;/^PERF stat *$/d'
  sudo $P record -q -a -C 0,1 -e cpu-clock -F 1999 -g -o /tmp/p.data -- sleep 2.5 > /dev/null 2>&1
  wait $b; grep -a "^=== Best\|CPU " /tmp/one.log | sed 's/^/PERF /'
  sudo $P report -i /tmp/p.data --no-children -g none --sort comm,dso --stdio 2>/dev/null | grep -v '^#\|^$' | head -12 | sed 's/^/PERF dso /'
  sudo $P report -i /tmp/p.data --no-children -g none --sort dso,symbol --stdio 2>/dev/null | grep -v '^#\|^$' | head -45 | sed 's/^/PERF own /'
  sudo $P report -i /tmp/p.data --children -g none --sort symbol --stdio 2>/dev/null | grep -v '^#\|^$' | head -90 | sed 's/^/PERF all /'
done; done
echo "PERF DONE"
