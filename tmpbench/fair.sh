# fair.sh: HttpArena's `async` with a half, one, two and four times its connections
set -u
cd v; ROUNDS=9 SECS=3 PROFILES="async-2048 async async-8192 async-16384" ../http-arena/compare.sh moves=moves fair=fair; echo "compare exit $? after $SECONDS s"
