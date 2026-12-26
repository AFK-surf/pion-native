# x.sh TREE
T=$1; H=$PWD; export USER=${USER:-$(id -un)}; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc; lscpu -e | head -5
gcc -O2 -o loop loop.c -lpthread && ./loop
R='^(main|now|lap)-mt$|^zio-mt-native$|^tokio-mt$|^go-mt$'
python3 suite.py $T $H/s.log --bench worker_pool,queue_ping_pong --rounds 13 --rows "$R" | tail -1; sed 's/^/J /' s.log
KINDS=mainc,nowc ROUNDS=9 CELLS=fan_out-cpu,fan_in-cpu python3 fan.py $T count
ST=main,now,lap ROUNDS=9 CELLS=fan_out-cpu python3 fan.py $T stat
