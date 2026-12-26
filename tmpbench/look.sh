# look.sh: what the crews do with 16,384 connections, once a second
set -u
cd v; ROUNDS=1 SECS=1 PROFILES="never-16384" ../http-arena/compare.sh door=door w31b=w31b w31d=w31d; echo "compare exit $? after $SECONDS s"
cc -O2 -w -o tail3 ../tail3.c -lpthread || exit 1
V=../http-arena/work/v; ulimit -n 200000; export BRIEF=1
look() { # NAME CONNECTIONS PATH
  for _ in $(seq 100); do ss -ltn | grep -q ":8080 " || break; sleep 0.05; done
  taskset -c 0,1 "$V/$1/server" > /dev/null 2> said & S=$!; sleep 0.4
  echo "LOOK $1 $2 $3 $(taskset -c 2,3 ./tail3 8080 $2 5000 2 "$3")"
  kill $S; wait $S 2> /dev/null; sed "s/^/$1 $3 /" said
}
for r in 1 2; do for v in w31d w31b door; do for p in "/baseline11?a=1&b=2" /delay/10; do look $v 16384 "$p"; done; done; done
for v in w31d w31b door; do look $v 4096 /delay/10; done
echo "LOOK DONE after $SECONDS s"
