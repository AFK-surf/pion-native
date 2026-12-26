# x.sh TREE
T=$1; H=$PWD; export USER=${USER:-$(id -un)}; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc; if [ -n "${ONLY_CPU:-}" ] && ! grep -q "$ONLY_CPU" /proc/cpuinfo; then echo "not measured here"; exit 0; fi
V="main r6 r6c r5l"
R='^(main|r6|r6c|r5l)-mt$|^zio-mt-native$|^tokio-mt$|^go-mt$'
python3 suite.py $T $H/s.log --bench worker_pool,queue_ping_pong --rounds 13 --rows "$R" | tail -1; sed 's/^/J /' s.log
ST=${V// /,} python3 small.py $T 7
prog() { p=$T/pion/$1/$2; [ -x $T/pion/$1/here/$2 ] && p=$T/pion/$1/here/$2; echo $p; }
# one of ten numbers takes some 0.14 ms, 14 us or 1.4 us, the others nothing; each round in another order
for r in 1 2 3 4 5 6 7 8 9; do for a in "--num-items=20000 --num-producers=1 --num-consumers=1000 --work=100000 --each=10" "--num-items=100000 --num-producers=1 --num-consumers=1000 --work=10000 --each=10" "--num-items=100000 --num-producers=16 --num-consumers=64 --work=10000 --each=10" "--num-items=100000 --num-producers=1000 --num-consumers=1 --work=1000 --each=10"; do for v in $(shuf -e $V); do
  echo "MIX $v | $a | $(timeout 20 $(prog $v worker_pool) --mt $a 2>&1)"; done; done; done
for r in 1 2 3 4 5 6 7; do for a in "--every=100 --words=1000" "--others=20 --every=15 --words=5000" "--burst=20 --others=20 --every=5000 --words=2000"; do for v in $(shuf -e $V); do
  echo "LATE $v | $a | $(timeout 20 $(prog $v late) --mt $a 2>&1)"; done; done; done
for r in 1 2 3 4 5 6 7 8 9; do for a in "--burst=20 --others=20 --every=5000 --words=2000"; do for v in main r6 r5l; do
  echo "LATE $v | $a | $(timeout 20 $(prog $v late) --mt $a 2>&1)"; done; done; done
# what a start costs, and what each message does
for r in 1 2 3 4 5 6 7 8 9; do for a in "--total=10000" "--total=1000000" "--pairs=2 --total=1000000" "--pairs=4 --total=1000000" "--pairs=16 --total=1000000" "--pairs=100 --total=1000000"; do for v in $(shuf -e $V); do
  echo "MIX $v | $a --num-items=0 | $(timeout 20 $(prog $v queue_ping_pong) --mt $a 2>&1)"; done; done; done
# apart: both of a pair compute after they sent; or nobody does but one of them now and then, for 100 ms, right after it sent
for r in 1 2 3 4 5 6 7; do for a in "--rounds=2000 --work=100" "--rounds=5000 --work=30" "--rounds=20000 --work=10" "--rounds=40000 --work=3" "--rounds=40000 --work=1" "--pairs=4 --rounds=1000 --work=100" "--pairs=100 --rounds=100 --work=20" "--rounds=40000 --rare=10000 --long=100000" "--pairs=4 --rounds=40000 --rare=10000 --long=100000" "--rounds=3000 --rare=1000 --long=200000" "--pairs=4 --rounds=3000 --rare=1000 --long=200000"; do for v in $(shuf -e $V); do
  echo "APART $v | $a | $(timeout 20 $(prog $v apart) --mt $a 2>&1)"; done; done; done
