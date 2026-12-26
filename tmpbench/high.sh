# high.sh: HttpArena's `async` with twice and four times its connections
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="async-8k async-16k" ../http-arena/compare.sh $(for v in main mainL mainH mainQ mainT mainX mainY; do echo $v=$v; done); echo "compare exit $? after $SECONDS s"
