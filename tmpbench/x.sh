# x.sh TREE
T=$1; H=$PWD; export USER=${USER:-$(id -un)}; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc
R='^(main|moves|p4|p10|p10l|l1)-mt$|^zio-mt-native$|^tokio-mt$|^go-mt$'
python3 suite.py $T $H/s.log --bench worker_pool,queue_ping_pong --rounds 13 --rows "$R" | tail -1; sed 's/^/J /' s.log
for r in 1 2 3 4 5; do for a in "--every=100 --words=1000" "--others=20 --every=15 --words=5000" "--burst=20 --others=20 --every=5000 --words=2000"; do for v in main moves p4 p10 p10l; do
  p=$T/pion/$v/late; [ -x $T/pion/$v/here/late ] && p=$T/pion/$v/here/late
  echo "LATE $v | $a | $(timeout 20 $p --mt $a 2>&1)"; done; done; done
KINDS=p10c,p10lc,l1c ROUNDS=7 python3 fan.py $T count
