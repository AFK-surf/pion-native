# rest.sh: the other profiles, for what several clients in a row may cost there
set -u
cd v; ROUNDS=9 SECS=3 PROFILES="limited-conn baseline async-2048 async latency-10k" ../http-arena/compare.sh fair=fair door=door dbig=dbig; echo "compare exit $? after $SECONDS s"
