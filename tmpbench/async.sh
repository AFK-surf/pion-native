# async.sh: HttpArena's `async`, the four versions by turns
set -u
cd v; ROUNDS=8 PROFILES="async" ../http-arena/compare.sh $(for v in main mainR mainL mainM; do echo $v=$v; done); echo "compare exit $? after $SECONDS s"
