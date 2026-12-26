# rest.sh: where connections come and go all the time, and where they do not
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="limited-conn baseline async latency-10k" ../http-arena/compare.sh main=main w4=w4 w16=w16 fair=fair door=door; echo "compare exit $? after $SECONDS s"
