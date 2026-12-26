# old.sh: a handler that sleeps 10 ms, with 2048 to 16384 connections, on Linux 6.8
set -u
cd v; ROUNDS=6 SECS=4 PROFILES="delay-2048 delay-4096 delay-8192 delay-16384" ../http-arena/compare.sh main=main fair=fair l20=l20; echo "compare exit $? after $SECONDS s"
tail -3 ../http-arena/work/server.log
