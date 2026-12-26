# x.sh TREE
T=$1; H=$PWD; export USER=${USER:-$(id -un)}; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc
sudo sysctl -w kernel.perf_event_paranoid=-1 >/dev/null
command -v wrk >/dev/null || { sudo apt-get update -qq; sudo apt-get install -y -qq wrk >/dev/null; }; wrk --version 2>&1 | head -1
R='^(pre|main|quiet)2?-st'
python3 suite.py $T $H/s.log --bench tcp,http --only '^(many|c512)$' --rounds 40 --minutes 5 --rows "$R" | tail -1; sed 's/^/J /' s.log
python3 suite.py $T $H/q.log --bench queue_ping_pong,worker_pool --rounds 15 --minutes 2 --rows "$R|^zio-st-native$" | tail -1; sed 's/^/Q /' q.log
python3 enters.py $T 4 pre,main,quiet
