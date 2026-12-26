# run.sh: SECS P DO: the TSan test of a (main) and b (#328), by turns, P at once for SECS seconds; who died, and where
ulimit -n 8192; cd "$(dirname "$0")"; mkdir -p bin out; rm -f out/*
sw_vers | tr '\n' ' '; sysctl -n machdep.cpu.brand_string hw.ncpu | tr '\n' ' '; cc --version | head -1
for v in a b; do cc -std=c11 -O1 -g1 -fsanitize=thread -Wall -Wextra -DPION_AIO_TESTING $v/pion_aio.c $v/pion_aio_test.c -lm -lpthread -o bin/ts$v > out/cc$v 2>&1 || tail -5 out/cc$v & done; wait
export DO="${DO:-cores}" TSAN_OPTIONS="${TS-handle_segv=0:handle_sigbus=0:handle_sigill=0:handle_sigfpe=0}"
from=$(date +%s); end=$((from + ${SECS:-100}))
one() { v=$1; k=$2; while [ $(date +%s) -lt $end ]; do n=$((n+1)); [ $n -gt 3 ] && [ ! -e out/fine ] && break; s=$(date +%s); bin/ts$v > out/$v.$k.$n 2>&1; r=$?; echo "$v $r $(($(date +%s)-s))" >> out/sum.$k; if [ $r = 0 ]; then : > out/fine; rm -f out/$v.$k.$n; fi; [ $v = a ] && v=b || v=a; done; }
for k in $(seq 1 ${P:-3}); do n=0; if [ $((k%2)) = 0 ]; then one a $k & else one b $k & fi; done; wait
cat out/sum.* | awk '{n[$1]++; t[$1]+=$3; if ($2) {bad[$1]++; how[$1" exit "$2]++}} END {for (v in n) printf "%s: %d runs, %.1f s each, %d died\n", v, n[v], t[v]/n[v], bad[v]; for (h in how) print "  "h": "how[h]}'
for f in $(ls out/a.* out/b.* 2>/dev/null | head -12); do echo "== $f"; tail -4 $f; done
sleep 12; python3 crash.py $from tsa tsb
