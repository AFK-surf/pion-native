# rest.sh: the other profiles
set -u
cd v; ROUNDS=9 SECS=3 PROFILES="baseline limited-conn latency-10k" ../http-arena/compare.sh moves=moves fair=fair; echo "compare exit $? after $SECONDS s"
