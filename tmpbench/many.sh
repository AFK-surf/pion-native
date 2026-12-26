# many.sh: HttpArena's `async` with more connections, the four versions by turns
set -u
cd v; ROUNDS=6 SECS=4 PROFILES="async-8k async-16k" ../http-arena/compare.sh $(for v in main mainR mainL mainM; do echo $v=$v; done); echo "compare exit $? after $SECONDS s"
