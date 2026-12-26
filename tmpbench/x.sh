T=$1; H=$PWD; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc
python3 suite.py $T $H/s.log --bench queue_ping_pong,worker_pool --rounds 11 --rows '^(main|old|new|lock|both)-|^zio-(st|mt)-(stdio|native)$|^tokio|^go' | tail -1; sed 's/^/J /' s.log
L=$T/pionlib; old=; ldd --version | grep -q "2.3[5]" && old=1
thr() { v=$1; shift; if [ $old ]; then $P $L/ld-linux-x86-64.so.2 --library-path $L $T/pion/$v/thr "$@"; else $P $T/pion/$v/thr "$@"; fi; }
for i in 1 2 3 4 5 6 7; do for v in nospin new; do
  P="taskset -c 1"; for p in 1 4; do echo "S $v one-cpu-$p $(thr $v --pairs=$p --rounds=3000 --cores=4)"; done
  P=; for p in 1 2 4 8 16 32; do echo "S $v all-$p $(thr $v --pairs=$p --rounds=$((24000/p)) --cores=4)"; done
  P=; echo "S $v all-1core-1 $(thr $v --pairs=1 --rounds=24000 --cores=1)"; done; done
P=; TIMEFORMAT='%R %U %S'
for ms in 0 10000; do for v in nospin new; do for c in 1 4; do (t=$( { time thr $v --idle=$ms --cores=$c; } 2>&1 ); echo "I $v $c $ms $t") & done; done; wait; done
cd c; gcc -O2 -o reg reg.c && for i in $(seq 300); do ./reg; done | sort -n | awk '{a[NR]=$1} END {print "M register ns median " a[int((NR+1)/2)] " p95 " a[int(NR*.95)]}'
bash breaks.sh
