# first.sh: 16,384 and 8,192 connections whose requests wait once
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="async-16384 async-8192" ../http-arena/compare.sh main=main f3=f3; echo "compare exit $? after $SECONDS s"
