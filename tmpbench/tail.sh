# tail.sh: 16,384 connections whose requests wait never and three times, then who the slowest are
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="never-16384 thrice-16384" ../http-arena/compare.sh main=main f3=f3; echo "compare exit $? after $SECONDS s"
cc -O2 -w -o tail4 ../tail4.c -lpthread || exit 1
V=../http-arena/work/v; ulimit -n 200000; export BRIEF=1; sysctl net.core.somaxconn net.ipv4.tcp_max_syn_backlog net.core.netdev_max_backlog
look() { # NAME CONNECTIONS PATH
  for _ in $(seq 100); do ss -ltn | grep -q ":8080 " || break; sleep 0.05; done
  taskset -c 0,1 "$V/$1/server" > /dev/null 2> said & S=$!; sleep 0.4
  echo "LOOK $1 $2 $3 $(taskset -c 2,3 ./tail4 8080 $2 3000 2 "$3")"
  kill $S; wait $S 2> /dev/null; sed "s/^/$1 /" said
}
for r in 1 2 3; do for v in main f3; do for p in /delay/10 "/baseline11?a=1&b=2" /thrice/10; do look $v 16384 "$p"; done; done; done
echo "TAIL DONE after $SECONDS s"
