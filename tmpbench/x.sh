# x.sh TREE
T=$1; H=$PWD; export USER=${USER:-$(id -un)}; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc
gcc -O2 -o guards guards.c -lpthread && ./guards
gcc -O2 -o loop loop.c -lpthread && ./loop
V="main now g1 g2 s0 s1 s2 s3 s0g"
R='^(main|now|g1|g2|s0|s1|s2|s3|s0g)-mt$|^zio-mt-native$|^tokio-mt$|^go-mt$'
python3 suite.py $T $H/s.log --bench worker_pool,queue_ping_pong --rounds 11 --rows "$R" | tail -1; sed 's/^/J /' s.log
ST=${V// /,} python3 small.py $T 7
prog() { p=$T/pion/$1/$2; [ -x $T/pion/$1/here/$2 ] && p=$T/pion/$1/here/$2; echo $p; }
for r in 1 2 3 4 5; do for a in "--every=100 --words=1000" "--others=20 --every=15 --words=5000" "--burst=20 --others=20 --every=5000 --words=2000"; do for v in main now s0 s1 s2 s3; do
  echo "LATE $v | $a | $(timeout 20 $(prog $v late) --mt $a 2>&1)"; done; done; done
# one of ten numbers takes some 0.14 ms or 14 us, the others nothing
for r in 1 2 3 4 5 6 7; do for a in "--num-items=20000 --num-producers=1 --num-consumers=1000 --work=100000 --each=10" "--num-items=100000 --num-producers=1 --num-consumers=1000 --work=10000 --each=10" "--num-items=100000 --num-producers=16 --num-consumers=64 --work=10000 --each=10" "--num-items=100000 --num-producers=1000 --num-consumers=1 --work=1000 --each=10"; do for v in main now s0 s1 s2 s3 s0g; do
  echo "MIX $v | $a | $(timeout 20 $(prog $v worker_pool) --mt $a 2>&1)"; done; done; done
KINDS=nowc,s0c ROUNDS=7 CELLS=fan_out-cpu,fan_in-cpu,fan_out,fan_in python3 fan.py $T count
