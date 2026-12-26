# run.sh N: what each library costs the machine. old: a ring for each group and batch. soft, hard: kept for the next one; beyond
# 64 of them hard closes each at once, soft not more than 256 in a second and keeps the rest until nobody used it for a second.
uname -r; nproc; gcc --version | head -1; grep -m1 'model name' /proc/cpuinfo; free -m | sed -n 2p
ulimit -n 65536
F="-std=c11 -O2 -w"; T="-DPION_AIO_TESTING -g1"; L="-lm -lpthread"; H=-DRINGS_CLOSED=1000000000
gcc -O2 -w guard.c -o guard & gcc $F -Iold old/pion_aio.c keep.c $L -o keep.old & gcc $F -Inew new/pion_aio.c keep.c $L -o keep.soft &
gcc $F $H -Inew new/pion_aio.c keep.c $L -o keep.hard & wait
gcc $F $T -Itold told/pion_aio.c told/pion_aio_test.c $L -o lone.old & gcc $F $T -Itnew tnew/pion_aio.c tnew/pion_aio_test.c $L -o lone.soft &
gcc $F $T $H -Itnew tnew/pion_aio.c tnew/pion_aio_test.c $L -o lone.hard & wait
ls -1 keep.* lone.* | tr '\n' ' '; echo
case $1 in 1) V="old soft hard" ;; 2) V="soft hard old" ;; *) V="hard old soft" ;; esac
echo "== how long"
for r in 1 2; do for v in $V; do timeout 60 ./keep.$v times | sed "s/^/$v /"; sleep 2; done; done
echo "== 8 copies of test_cores_lone at once"
export PION_AIO_REQUIRE_URING=1 ONLY=test_cores_lone TIMES=20 CORES=2
for r in 1 2 3; do for v in $V; do
  echo "$v: $(./guard 6000 60 sh -c 'for i in 1 2 3 4 5 6 7 8; do (./lone.$0 > l.$i 2>&1; echo "exit $?" >> l.$i) & done; wait' $v 2>&1 | tail -1); $(cat l.? | sort | uniq -c | sort -rn | head -4 | tr '\n' '|')"
  sleep 3; done; done
echo "== 8 programs, one thread each"
for v in $V; do echo "$v: $(./guard 6000 60 sh -c 'for i in 1 2 3 4 5 6 7 8; do ./keep.$0 group 1 2 > l.$i 2>&1 & done; wait' $v 2>&1 | tail -1)"; sort l.? | head -2; sleep 3; done
echo "== memory"
for m in "group 1" "group 8" "group 64" "group 200" "group 1000" "group 3000" "stay 1000" "stay 3000" "batch 1" "batch 8" "batch 200" "Batch 1" "Batch 8" "Batch 200" "io 1" "io 8" "io 200" "thread 16"; do
  case $m in stay*) s=4 ;; *) s=2 ;; esac
  for v in $V; do echo -n "$v "; timeout 60 ./keep.$v $m $s || echo "$m: exit $?"; done; done
