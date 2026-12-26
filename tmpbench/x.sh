# x.sh TREE fan|net
T=$1; H=$PWD; export USER=${USER:-$(id -un)}; grep -m1 "model name" /proc/cpuinfo; uname -r; nproc; lscpu -e=CPU,CORE,SOCKET 2>/dev/null
if [ "$2" = net ]; then
  command -v wrk >/dev/null || { sudo apt-get update -qq; sudo apt-get install -y -qq wrk >/dev/null; }; wrk --version 2>&1 | head -1
  python3 suite.py $T $H/s.log --bench tcp,http --only '^(many|send1|recv1|c128|c512)$' --rounds 14 --minutes 14 --rows '^(old|main|quiet)-' | tail -1; sed 's/^/J /' s.log
else
  (sudo apt-get update -qq; sudo apt-get install -y -qq linux-tools-$(uname -r) >/dev/null 2>&1; sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0 kernel.perf_event_max_sample_rate=50000) 2>&1 | tail -2
  gcc -O2 -pthread micro.c -o micro && ./micro
  python3 suite.py $T $H/s.log --bench worker_pool --rounds 9 --rows '^(main|moves|pull|spin)-(st|mt)$|^zio-(st|mt)-native$|^tokio-(st|mt)$|^go-(st|mt)$' | tail -1; sed 's/^/J /' s.log
  python3 fan.py $T count
  python3 fan.py $T stat
  CELLS=fan_in,fan_out python3 fan.py $T lines
fi
