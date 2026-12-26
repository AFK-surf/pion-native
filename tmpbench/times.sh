# The C tests of aio as scripts/c-suite.sh runs them (three builds at once, three programs each), again and again: every second round beside
# as many busy processes as there are CPUs.
set -u
cd "$(dirname "$0")"; OS=$(uname -s); d=v/main
[ $OS = Linux ] && T="setarch $(uname -m) -R" || T=""
[ $OS = Linux ] && { export PION_AIO_REQUIRE_URING=1; uname -r; lscpu | grep "Model name"; }; [ $OS = Darwin ] && sysctl -n machdep.cpu.brand_string hw.ncpu
cpus=$(nproc 2>/dev/null || sysctl -n hw.ncpu); echo "CPUS $cpus"
build() { local v=$1; shift; cc -std=c11 "$@" -Wall -Wextra -Werror -DPION_AIO_TESTING -DPION_AIO_BUILT_$v $d/pion_aio.c $d/pion_aio_test.c -lm -lpthread -o $v.exe || echo "== $v does not build"; }
build tsan -O1 -g1 -fsanitize=thread & build asan -O1 -g1 -fsanitize=address,undefined -fno-sanitize-recover=undefined & build o2 -O2 & wait
suite() { # ROUND KIND VARIANT
  local v=$3 r="" s=$SECONDS dir=$(mktemp -d) pids="" rc=0 k; [ $v = tsan ] && r=$T
  for k in 1 2 3; do $r ./$v.exe $dir > $v.log.$k 2>&1 & pids="$pids $!"; done
  for k in $pids; do wait $k || rc="$rc $?"; done
  echo "ROUND $1 $2 $v exit $rc took $((SECONDS - s)) s"
  if [ "$rc" != 0 ] || grep -qE "WARNING: ThreadSanitizer|runtime error|ERROR: " $v.log.?; then for k in 1 2 3; do sed "s/^/RED $1 $2 $v $k: /" $v.log.$k | grep -v " ok$" | tail -60; done; fi
  rm -r $dir
}
for round in 1 2 3 4 5 6 7 8; do
  kind=calm; : > busy.pids
  if [ $((round % 2)) = 0 ]; then kind=busy; (for k in $(seq $cpus); do (while :; do :; done) & echo $! >> busy.pids; done); fi # nobody's children, so `wait` does not wait for them
  for v in tsan asan o2; do suite $round $kind $v & done; wait
  for k in $(cat busy.pids); do kill $k; done
  echo "LOAD round $round $kind $(wc -l < busy.pids) busy ones"
done
echo "THROUGH"
