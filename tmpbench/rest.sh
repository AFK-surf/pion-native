# rest.sh: the other profiles, beside two of the fastest others
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="baseline limited-conn latency-10k" OTHERS="velvet tokio" ../http-arena/compare.sh main=main crews=crews fair=fair; echo "compare exit $? after $SECONDS s"
