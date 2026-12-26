T=$1; H=$PWD; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc
if [ "$2" = net ]; then
  command -v wrk >/dev/null || { sudo apt-get update -qq; sudo apt-get install -y -qq wrk >/dev/null; }; wrk --version 2>&1 | head -1
  python3 suite.py $T $H/s.log --bench tcp,http --rounds 9 --minutes 20 --rows '^(main|quiet)-|^zio-uring' | tail -1; sed 's/^/J /' s.log
else
  python3 suite.py $T $H/s.log --bench queue_ping_pong,worker_pool --rounds 11 --rows '^(main|quiet)-|^zio-(st|mt)-(stdio|native)$|^tokio|^go' | tail -1; sed 's/^/J /' s.log
  sh c/t.sh
fi
