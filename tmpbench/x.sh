# x.sh TREE
T=$1; H=$PWD; export USER=${USER:-$(id -un)}; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc
R='^(main|moves|p4|p8|p11)-mt$|^zio-mt-native$|^tokio-mt$|^go-mt$'
python3 suite.py $T $H/s.log --bench worker_pool,queue_ping_pong --rounds 13 --rows "$R" | tail -1; sed 's/^/J /' s.log
prog() { p=$T/pion/$1/$2; [ -x $T/pion/$1/here/$2 ] && p=$T/pion/$1/here/$2; echo $p; }
for r in 1 2 3 4 5; do for a in "--every=100 --words=1000" "--others=20 --every=15 --words=5000" "--burst=20 --others=20 --every=5000 --words=2000"; do for v in main moves p4 p8 p11; do
  echo "LATE $v | $a | $(timeout 20 $(prog $v late) --mt $a 2>&1)"; done; done; done
# one of ten numbers takes some 0.14 ms or 14 us, the others nothing
for r in 1 2 3 4 5 6 7; do for a in "--num-items=20000 --num-producers=1 --num-consumers=1000 --work=100000 --each=10" "--num-items=100000 --num-producers=1 --num-consumers=1000 --work=10000 --each=10" "--num-items=100000 --num-producers=16 --num-consumers=64 --work=10000 --each=10" "--num-items=100000 --num-producers=1000 --num-consumers=1 --work=1000 --each=10"; do for v in main moves p4 p8 p11; do
  echo "MIX $v | $a | $(timeout 20 $(prog $v worker_pool) --mt $a 2>&1)"; done; done; done
KINDS=p11c ROUNDS=7 python3 fan.py $T count
