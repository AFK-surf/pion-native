# more.sh: 16,384 connections whose requests wait three times, and 8,192 that wait once
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="thrice-16384 async-8192" ../http-arena/compare.sh main=main f1=f1 f1f=f1f; echo "compare exit $? after $SECONDS s"
