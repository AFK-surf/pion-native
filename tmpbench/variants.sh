set -u
L="main mainD mainRX mainRXM crewsR"
cd v; ROUNDS=6 SECS=6 PROFILES="latency-10k latency-1m" ../http-arena/compare.sh $(for v in $L; do echo $v=$v; done); echo "compare exit $? after $SECONDS s"
