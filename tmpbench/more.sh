# more.sh: 16,384 connections whose requests wait three times, and 8,192 that wait once
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="thrice-16384 async-8192" ../http-arena/compare.sh door=door w31c=w31c w31b=w31b w31d=w31d; echo "compare exit $? after $SECONDS s"
