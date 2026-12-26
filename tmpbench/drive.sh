#!/bin/bash
# drive.sh MS: the tests of aio while whatever goes over loopback arrives MS ms late. Each red one is left out, and the rest goes on.
set -u
cd "$(dirname "$0")"; MS=$1; OS=$(uname -s); ulimit -n 10240 2>/dev/null
[ $OS = Linux ] && { export PION_AIO_REQUIRE_URING=1; uname -r; nproc; } || { sw_vers -productVersion; sysctl -n machdep.cpu.brand_string hw.ncpu; }
cc -std=gnu11 -O1 ports.c -o ports.exe || exit 1
cc -std=c11 -O2 -DPION_AIO_TESTING -DPION_AIO_BUILT_o2 native/pion_aio.c native/pion_aio_test.c -lm -lpthread -o o2.exe || exit 1
lines=$(LIST=1 ./o2.exe 2>/dev/null | awk '/^SECTION/ { print $2 }'); echo "sections:" $lines
if [ $MS = 3 ]; then
  echo "== who gets which port"; ./ports.exe
  for held in 0 3000; do # the test for datagrams alone, beside so many IPv4 sockets of somebody else
    ./ports.exe hold $held 200 & pid=$!
    sleep 1; bad=0; all=0
    for k in 1 2 3 4 5 6 7 8; do for l in $lines; do
      all=$((all + 1)); ONLY=$l ONLYTEST='test_names_and_datagrams(io)' ./o2.exe > one.log 2>&1 || { bad=$((bad + 1)); grep -a 'NOTHING\|udp\|\]: ' one.log | sed 's/^/    /' | head -8; }
    done; done
    echo "DATAGRAMS beside $held sockets: red $bad of $all"
    kill $pid 2>/dev/null; wait $pid 2>/dev/null
  done
fi
echo "== loopback as it is"; ./ports.exe slow
if [ $OS = Darwin ]; then
  sudo dnctl pipe 1 config delay $MS
  printf 'dummynet out quick on lo0 proto { tcp, udp } from any to any pipe 1\n' | sudo pfctl -f - 2>&1 | grep -v "^$" | tail -3
  sudo pfctl -e 2>&1 | tail -1; sudo pfctl -s dummynet 2>&1 | tail -3
else
  sudo modprobe sch_netem || { sudo apt-get install -y -q linux-modules-extra-$(uname -r) > apt.log 2>&1; tail -2 apt.log; sudo modprobe sch_netem; }
  sudo tc qdisc add dev lo root netem delay ${MS}ms limit 100000; tc qdisc show dev lo
fi
echo "== loopback $MS ms late"; ./ports.exe slow
section() { # LINE
  local n=$1 k rc what why last=""
  : > skip.$n
  for k in $(seq 1 60); do
    ONLY=$n SKIP=skip.$n ./o2.exe > log.$n 2>&1; rc=$?
    [ $rc = 0 ] && { echo "SECTION $n green without $((k - 1)): $(grep -a '^RUNNING' log.$n | cut -f2 | sort | uniq -c | tr '\n' ' ') $(grep -a '^TIME' log.$n | sort -k2 -rn | head -3 | tr '\n' ';')"; return; }
    what=$(grep -a '^RUNNING' log.$n | tail -1 | cut -f2-); why=$(grep -a '\]: \|hangs\|NOTHING' log.$n | tail -2 | tr '\n' ' ')
    echo "RED $n $what : $why"
    [ "$what" = "$last" ] && { echo "SECTION $n stops"; tail -5 log.$n; return; }
    last=$what; printf '%s\n' "$what" >> skip.$n
  done
}
export -f section
printf '%s\n' $lines | xargs -P 3 -I{} bash -c 'section {}'
