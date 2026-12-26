# less.sh: fewer connections: 4,096 that wait once or never, 512 that never do
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="async-4096 never-4096 baseline" ../http-arena/compare.sh main=main f1=f1 f1f=f1f; echo "compare exit $? after $SECONDS s"
