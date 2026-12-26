# rest.sh: where connections come and go all the time, and where they do not
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="limited-conn baseline async latency-10k" ../http-arena/compare.sh main=main door=door w28c=w28c w28s=w28s r145=r145; echo "compare exit $? after $SECONDS s"
