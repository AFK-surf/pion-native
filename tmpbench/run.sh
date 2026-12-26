# run.sh DIR...: what each library does to the memory of the machine
uname -r; nproc; gcc --version | head -1; free -m | sed -n 2p
for v in "$@"; do gcc -std=c11 -O2 -w -I$v $v/pion_aio.c churn.c -lm -lpthread -o churn.$v || exit 1; done
for m in "group 1" "group 4" "group 8" "group 200" "work 64" "thread 4" "thread 16" "io 4" "batch 4" "tbatch 4" "tbatch 16"; do set -- "$@"
  for v in "$@"; do set -f; echo -n "$v "; timeout 60 ./churn.$v $m 2 || echo "$m: exit $?"; done; done
echo "== 8 programs at once"
for v in "$@"; do for m in "group 1" "thread 1"; do for i in 1 2 3 4 5 6 7 8; do timeout 60 ./churn.$v $m 1 > o.$i 2>&1 & done; wait; sort o.[1-8] | sed "s/^/$v /" | head -3; done; done
