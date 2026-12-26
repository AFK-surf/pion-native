# fair.sh: HttpArena's `async` with a half, one, two and four times its connections
set -u
cd v; ROUNDS=6 SECS=3 PROFILES="async-2048 async async-8192 async-16384" ../http-arena/compare.sh main=main crews=crews fair=fair l20=l20 whole=whole; echo "compare exit $? after $SECONDS s"
