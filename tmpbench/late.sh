# late.sh: how late a sleeper may be before it goes on in any case: 50 ms (fair), 30, 20 or 12
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="async async-8192 async-16384" ../http-arena/compare.sh main=main fair=fair l30=l30 l20=l20 l12=l12; echo "compare exit $? after $SECONDS s"
