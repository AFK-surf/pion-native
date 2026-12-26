# check.sh: everything that compare.sh can do, once
set -u
cd v; ROUNDS=2 SECS=2 PROFILES="baseline limited-conn async async-8192 latency-10k latency-1m" OTHERS="velvet tokio" WHERE="main" ../http-arena/compare.sh main=main; echo "compare exit $? after $SECONDS s"
