T=$1; sudo apt-get update -qq; sudo apt-get install -y -qq linux-tools-$(uname -r) >/dev/null 2>&1; sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
grep -m1 "model name" /proc/cpuinfo; uname -r
at() { x=$T/pion/$1/here/$2; [ -x $x ] && ! ldd --version | grep -q 2.3[89] || x=$T/pion/$1/$2; echo $x; }
best() { for i in $(seq 9); do "$@" | grep -oE "[0-9.]+ms" | head -1; done | sort -n | sed -n '1p;5p' | paste -sd' '; }
V=$(ls $T/pion)
for v in $V; do W=$(at $v worker_pool) Q=$(at $v queue_ping_pong)
 for c in "1000 1 1000" "1000 1 100000" "1 1000 1000" "1 1000 100000" "1 1 100000" "1 1 1000000"; do set -- $c; echo "$v work $c: $(best taskset -c 1 $W --st --work=0 --num-producers=$1 --num-consumers=$2 --num-items=$3)"; done
 echo "$v 1 pair: $(best taskset -c 1 $Q --st --pairs=1)"; echo "$v 100 pairs: $(best taskset -c 1 $Q --st --pairs=100)"; echo "$v 1 pair mt: $(best $Q --mt --pairs=1)";  echo "$v 100 pairs mt: $(best $Q --mt --pairs=100)"; done
for i in 1 2 3 4 5 6 7; do for v in $V; do echo "thr $v $($(at $v thr) | paste -sd' ')"; done; done
for v in $V; do for c in "worker_pool --st --work=0 --num-producers=1000 --num-consumers=1 --num-items=100000" "worker_pool --st --work=0 --num-producers=1 --num-consumers=1000 --num-items=100000" "worker_pool --st --work=0 --num-producers=1 --num-consumers=1 --num-items=3000000" "queue_ping_pong --st --pairs=1" "queue_ping_pong --st --pairs=100"; do set -- $c; x=$(at $v $1); shift
 echo "== $v $c"; for i in 1 2 3 4 5 6 7 8 9 10; do echo; done >/dev/null
 perf stat -e cycles,instructions,task-clock,page-faults,L1-dcache-load-misses,dTLB-load-misses taskset -c 1 $x "$@" 2>&1 | grep -v "^$" | head -12
 perf record -q -F 20000 -o /tmp/p.data -- bash -c 'for i in 1 2 3 4 5 6 7 8 9 10; do "$@" >/dev/null; done' x taskset -c 1 $x "$@" >/dev/null 2>&1; perf report -i /tmp/p.data --stdio --no-children --comm $(basename $x | cut -c1-15) -s sym -g none 2>/dev/null | grep '%' | head -32; done; done
