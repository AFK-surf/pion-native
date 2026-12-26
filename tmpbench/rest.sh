# rest.sh: where connections come and go all the time, and where they do not
set -u
cd v; ROUNDS=5 SECS=3 PROFILES="limited-conn baseline async latency-10k" ../http-arena/compare.sh door=door w31c=w31c w31b=w31b w31d=w31d; echo "compare exit $? after $SECONDS s"
