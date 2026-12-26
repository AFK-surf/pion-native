# fair.sh: HttpArena's `async` with a half, one, two and four times its connections: `main` against the pull request
set -u
cd v; ROUNDS=8 SECS=3 PROFILES="async-2k async async-8k async-16k" ../http-arena/compare.sh main=main fair=fair; echo "compare exit $? after $SECONDS s"
