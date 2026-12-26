# x.sh TREE
T=$1; H=$PWD; export USER=${USER:-$(id -un)}; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc
sudo sysctl -w kernel.perf_event_paranoid=-1 >/dev/null
if grep -q 7763 /proc/cpuinfo; then STAT=1 PIN="0,1;0,2;1,3;0,0" python3 place.py $T 4 main,quiet; else python3 place.py $T 2 main,quiet; fi
command -v wrk >/dev/null || { sudo apt-get update -qq; sudo apt-get install -y -qq wrk >/dev/null; }; wrk --version 2>&1 | head -1
python3 suite.py $T $H/s.log --bench tcp,http --only '^(many|c512)$' --rounds 60 --minutes 8 --rows '^(pre|pre2|main|main2|quiet|quiet2)-st' | tail -1; sed 's/^/J /' s.log
