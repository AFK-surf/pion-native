# lat.sh: the same at a fixed rate, where the CPU time of a request is what counts
set -u
cd v; ROUNDS=6 SECS=6 PROFILES="latency-10k latency-1m" OTHERS="velvet tokio" ../http-arena/compare.sh main=main fair=fair both=both fairboth=fairboth; echo "compare exit $? after $SECONDS s"
