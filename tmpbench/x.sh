# x.sh TREE
T=$1; H=$PWD; export USER=${USER:-$(id -un)}; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc
command -v wrk >/dev/null || { sudo apt-get update -qq; sudo apt-get install -y -qq wrk >/dev/null; }; wrk --version 2>&1 | head -1
python3 suite.py $T $H/s.log --bench tcp,http --only '^(many|c512)$' --rounds 60 --minutes 9 --rows '^(old|old2|main|main2|take)-st' | tail -1; sed 's/^/J /' s.log
