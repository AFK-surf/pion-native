# rest.sh: what sending and waiting with one question brings, beside two of the fastest others
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="baseline limited-conn async" OTHERS="velvet tokio" ../http-arena/compare.sh main=main fair=fair both=both fairboth=fairboth; echo "compare exit $? after $SECONDS s"
