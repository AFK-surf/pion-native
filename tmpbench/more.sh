# more.sh: 16,384 connections whose requests wait three times, and 8,192 that wait once
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="thrice-16384 async-8192" ../http-arena/compare.sh door=door w30c=w30c w30b=w30b w30d=w30d; echo "compare exit $? after $SECONDS s"
