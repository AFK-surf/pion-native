# tail.sh: 8,192 and 16,384 connections by HttpArena's generator, then who the slowest are
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="async-16384 async-8192" ../http-arena/compare.sh main=main moves=moves fair=fair door=door dbig=dbig; echo "compare exit $? after $SECONDS s"
ROUNDS=0 PROFILES="" ../http-arena/compare.sh i-main=i-main i-moves=i-moves i-fair=i-fair i-door=i-door > build-i.log 2>&1; echo "built exit $? after $SECONDS s"
cc -O2 -w -o tail2 ../tail2.c -lpthread || exit 1
V=../http-arena/work/v; ulimit -n 200000; export BRIEF=1; sysctl net.core.somaxconn net.ipv4.tcp_max_syn_backlog
look() { # NAME CONNECTIONS
  for _ in $(seq 100); do ss -ltn | grep -q ":8080 " || break; sleep 0.05; done
  taskset -c 0,1 "$V/$1/server" > /dev/null 2> said & S=$!; sleep 0.4
  echo "LOOK $1 $2 $(taskset -c 2,3 ./tail2 8080 $2 3000 2 /delay/10)"
  kill $S; wait $S 2> /dev/null; sed "s/^/$1 /" said
}
for r in 1 2 3 4 5; do for v in main moves fair door dbig; do look $v 16384; done; done
for r in 1 2 3; do for v in i-main i-moves i-fair i-door; do look $v 16384; done; done
echo "TAIL DONE after $SECONDS s"
