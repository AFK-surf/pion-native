# times.sh NAME...: as scripts/c-suite.sh and scripts/ci-windows.sh do it, for aio alone
set -u
cd "$(dirname "$0")"; OS=$(uname -s)
[ $OS = Linux ] && T="setarch $(uname -m) -R" || T=""
[ $OS = Linux ] && { export PION_AIO_REQUIRE_URING=1; uname -r; lscpu | grep "Model name"; nproc; }; [ $OS = Darwin ] && sysctl -n machdep.cpu.brand_string hw.ncpu
case $OS in MINGW*|MSYS*) nproc; CC=$(command -v gcc); for c in /c/msys64/ucrt64/bin/gcc.exe /c/msys64/mingw64/bin/gcc.exe; do [ -x $c ] && CC=$c && break; done; export PATH="${CC%/*}:$PATH"; WIN=1 ;; *) CC=cc; WIN="" ;; esac
one() { # NAME VARIANT FLAGS...
  local n=$1 d=${1%@*} v=$2 s=$SECONDS r="" p=1 rc=0 k; shift 2; [ $v = tsan ] && r=$T
  [ $d = $n ] || p=${n#*@}
  $CC -std=c11 "$@" -Wall -Wextra -Werror -DPION_AIO_TESTING -DPION_AIO_BUILT_$v v/$d/pion_aio.c v/$d/pion_aio_test.c $LIBS -o $n-$v.exe > $n-$v.log 2>&1 || { echo "== $n $v does not build"; tail -20 $n-$v.log; return; }
  local b=$SECONDS
  if [ $p = 1 ]; then $r ./$n-$v.exe > $n-$v.log 2>&1; rc=$?
  else
    local dir=$(mktemp -d) pids=""
    for k in $(seq $p); do $r ./$n-$v.exe $dir > $n-$v.log.$k 2>&1 & pids="$pids $!"; done
    for k in $pids; do wait $k || rc=1; done
    for k in $(seq $p); do sed "s/^/PART $k /" $n-$v.log.$k; rm $n-$v.log.$k; done > $n-$v.log; rm -r $dir
  fi
  echo "SUITE $n $v exit $rc built in $((b - s)) s, ran $((SECONDS - b)) s"
}
cpus=$(nproc 2>/dev/null || sysctl -n hw.ncpu)
for round in 1 2 3 4 5 6 7 8 9 10; do for n; do
  busy=""; [ $((round % 2)) = 0 ] && for k in $(seq $cpus); do (while :; do :; done) & busy="$busy $!"; done # every second round beside as many busy ones as there are CPUs
  [ -n "$WIN" ] && [ "${n%@*}" != "$n" ] && continue # one program there
  s=$SECONDS
  if [ -n "$WIN" ]; then LIBS="-static -lws2_32 -lpthread" one $n o2 -O2
  else LIBS="-lm -lpthread"; one $n tsan -O1 -g1 -fsanitize=thread & one $n asan -O1 -g1 -fsanitize=address,undefined -fno-sanitize-recover=undefined & one $n o2 -O2 & wait; fi
  echo "SUITE $n all $((SECONDS - s)) s"
  for k in $busy; do kill $k; done; wait 2>/dev/null
  echo "LOAD round $round busy $(echo $busy | wc -w)"
  for v in o2 asan tsan; do [ -f $n-$v.log ] || continue; sed "s/^/ROUND $round $n $v /" $n-$v.log; rm $n-$v.log; done
done; done
