# R: echo (load.c). F: files. MODE=first|echo|file, ROUNDS, SECS. Within a round every kind once, in a new random order.
cd "$(dirname "$0")"; mkdir -p out; F="-std=gnu11 -O2 -w"; ulimit -n 65536; ulimit -c 0
gcc $F -o out/load load.c -lpthread & gcc $F -o out/cpu cpu.c & for p in srv file; do gcc $F -I n -o out/$p $p.c rt.c n/pion_aio.c -lpthread -lm & done; wait
cp eb eb2; cp fb fb2; chmod +x e* z* lib/ld*; uname -a; lscpu | grep 'Model name\|Thread\|Core'; cat /sys/devices/system/cpu/cpu0/topology/thread_siblings_list; p=26000
L="lib/ld-linux-x86-64.so.2 --library-path lib"
one() { p=$((p+1)); w=$1; n=$2; cs=$3; cc=$4; h=${5:-0}
 case $w in
ep,*) IFS=, read -r _ LOT_G LOT_MS LOT_DIRECT LOT_PRE LOT_ASK LOT_FAR LOT_TURNS LOT_MIN <<< $w; export LOT_G LOT_MS LOT_DIRECT LOT_PRE LOT_ASK LOT_FAR LOT_TURNS LOT_MIN; set -- $L ./ep fibers tasks $p;;
  e*) set -- $L ./$w fibers tasks $p;;
  zig18) set -- ./zecho18 ev $p $n;; thr17) set -- ./zecho-z20-pin threads $p $n;;
  zio) set -- ./zecho-z20-steal zio $p $n;; ziopin) set -- ./zecho-z20-pin zio $p $n;;
  zioq) set -- ./zecho-z20q-steal zio $p $n;; zios) set -- ./zecho-z20s-steal zio $p $n;;
  ziom) set -- ./zecho-zm-steal zio $p $n;; ziompin) set -- ./zecho-zm-pin zio $p $n;;
  *) set -- out/srv $w $p $n;; esac
 [ $h = 0 ] && unset HOT || export HOT=$h; export SEED=$((MACH+r))
 echo "R $r $n@$cs@$h${HOG:+hog}${RATE:+r$RATE}${THINK:+t$THINK} $w $(HOLD=${HOLD:-20000} WARM=${WARM:-700} timeout 60 out/load $p $n ${SECS:-1} $cs $cc $(echo $cc | tr , '\n' | wc -l) -- "$@" 2>out/err | tr '\n' ' ')" $(grep -h '^HOT' out/err; grep -v '^HOT\|^BEGIN\|^T' out/err | head -c 200); }
round() { ks=$1; shift; for k in $(printf '%s\n' $ks | shuf); do one $k "$@"; done; }
K1="${K1:-ours ours2 zig18 zio ziopin ziom ziompin poller}"; K2="${K2:-ours ours2 zig18 zio ziopin ziom ziompin pollers}"
echos() { r=$1
 for n in 100 5000; do for h in 0 3; do round "$K1" $n 0 1,2,3 $h; done; done
 [ $((r%2)) = 0 ] && { s=0,1 c=2,3; } || { s=0,2 c=1,3; }
 for n in 100 5000; do for h in 0 3 1; do round "$K2" $n $s $c $h; done; done; }
fil() { k=$1; cs=$2; m=$3; q=$4; d=$5; ms=300
 case $k in ours) set -- $L ./px file fibers $m $q $d $f $ms;; zig18) set -- ./zx18 file ev $m $q $d $f $ms;;
  x*|f?|f?2) set -- $L ./$k file fibers $m $q $d $f $ms;;
  zio) set -- ./zx-z20-steal file zio $m $q $d $f $ms;; ziopin) set -- ./zx-z20-pin file zio $m $q $d $f $ms;;
  ziom) set -- ./zx-zm-steal file zio $m $q $d $f $ms;; ziompin) set -- ./zx-zm-pin file zio $m $q $d $f $ms;;
  *) [ $m = read ] && x=rand || x=write; set -- out/file $k $x $q $d 4096 $f 0.3;; esac
 echo "F $r $m@$q@$d@$cs $k $(timeout 20 out/cpu $cs "$@" 2>out/err)" $(head -c 200 out/err); }
KF="${KF:-ours zig18 zio ziopin ziom pread uring}"
files() { r=$1; for m in read write; do sync; cat $f >/dev/null; for q in 1 32; do for cs in 0 0,1; do for k in $(printf '%s\n' $KF | shuf); do fil $k $cs $m $q 0; done; done; done; done; }
[ "$MODE" = try ] && { for k in $K1; do one $k 100 0 1,2,3 0; done; exit; }
# What the kernel did for each answer: how often a receive found nothing at first and had to wait, how often it was entered.
count() { T=/sys/kernel/tracing/events; A="$T/io_uring/io_uring_submit_req $T/io_uring/io_uring_poll_arm $T/syscalls/sys_enter_io_uring_enter"
 sudo test -d $T/io_uring/io_uring_submit_req || { sudo ls $T/io_uring; return; }
 for t in 0 200 1000 5000; do [ $t = 0 ] && unset THINK || export THINK=$t; for w in eb en zio; do
  for e in $A; do k=opcode; [ ${e##*/} = sys_enter_io_uring_enter ] && k=common_pid; echo "hist:keys=$k" | sudo tee $e/trigger >/dev/null; done
  one $w 5000 0 1,2,3 0 >/dev/null
  echo "COUNT t$t $w" $(for e in $A; do echo ${e##*/}; sudo grep hitcount $e/hist | tr -d ' '; done | cut -c1-60)
  for e in $A; do k=opcode; [ ${e##*/} = sys_enter_io_uring_enter ] && k=common_pid; echo "!hist:keys=$k" | sudo tee $e/trigger >/dev/null; done
 done; done; unset THINK; }
# zio's own load (github.com/lalinsky/zio-benchmarks, driver/tcp_driver.go), its server on one core
off() { p=$((p+1)); w=$1; m=$2; shift 2; case $w in zio) set -- "$@" -- ./zecho-z20-steal zio $p 1000;; *) set -- "$@" -- $L ./$w fibers tasks $p;; esac
 o=; while [ $1 != -- ]; do o="$o $1"; shift; done; shift
 taskset -c 0 "$@" >/dev/null 2>&1 & sp=$!; sleep 0.3
 echo "O $r $m $w $(GOMAXPROCS=3 timeout 60 taskset -c 1-3 ./drv --mode=echo --size=64 --port=$p $o 2>&1) cpu $(awk '{print $14+$15}' /proc/$sp/stat)"; kill $sp; wait $sp 2>/dev/null; }
case $MODE in
 fix) f=$PWD/out/data; head -c 268435456 /dev/urandom > $f; sync; cat $f >/dev/null; for r in $(seq $ROUNDS); do for t in 0 1000; do [ $t = 0 ] && unset THINK || export THINK=$t; round "eb eb2 eo en zio" 5000 0 1,2,3 0; done; unset THINK; round "eb eb2 eo en zio" 500 0 1,2,3 0
  for q in 100 150 300 1000; do for k in $(printf '%s\n' fb fb2 fn | shuf); do fil $k 0 read $q 0; done; done; done; rm -f $f;;
 first) for r in $(seq ${ROUNDS:-10}); do round "$K1" 5000 0 1,2,3 0; done;;
 echo) for r in $(seq ${ROUNDS:-12}); do echos $r; done;;
 think) for r in $(seq ${ROUNDS:-12}); do for t in ${TS:-0 200 1000 5000}; do [ $t = 0 ] && unset THINK || export THINK=$t; round "$K1" 5000 0 1,2,3 0; done; unset THINK; done;;
 why) for r in $(seq ${ROUNDS:-12}); do round "$K1" 5000 0 1,2,3 0; for v in 30000 50000; do export RATE=$v; round "$KR" 5000 0 1,2,3 0; unset RATE; done; done;;
 calm) [ -n "$COUNT" ] && count; for r in $(seq $ROUNDS); do for v in 30000 40000 50000; do export RATE=$v; round "$K1" 5000 0 1,2,3 0; unset RATE; done; done;;
 official) for r in $(seq $ROUNDS); do for k in $(printf '%s\n' $K1 | shuf); do off $k many --conns=1000 --msgs=300; done; for k in $(printf '%s\n' $K1 | shuf); do off $k pipe --conns=64 --msgs=10000 --pipeline=16; done; done;;
 many) for r in $(seq $ROUNDS); do for n in 100 500 100 500 1000 2000 5000; do round "$K1" $n 0 1,2,3 0; done; done;;
 two) for r in $(seq $ROUNDS); do [ $((r%2)) = 0 ] && { s=0,1 c=2,3; } || { s=0,2 c=1,3; }; for h in 0 1; do round "$K1" 5000 $s $c $h; done; round "$K1" 100 $s $c 0; done;;
 cap) for r in $(seq $ROUNDS); do for n in 5000 10000; do WARM=1500 round "$K1" $n 0 1,2,3 0; done; done;;
 late) export DRAIN=1; for r in $(seq $ROUNDS); do WARM=3000 SECS=6 round "$K1" 30000 0 1,2,3 0; HOG=1 SECS=4 WARM=1000 round "eb en" 5000 0 1,2,3 0; done;;
 file) f=$PWD/out/data; head -c ${SIZE:-1073741824} /dev/urandom > $f; sync; df -T $f | tail -1; for r in $(seq ${ROUNDS:-12}); do files $r; done; rm -f $f;;
 all) MODE=echo ROUNDS=${ROUNDS:-12} MACH=$MACH bash prof.sh; MODE=file ROUNDS=12 MACH=$MACH bash prof.sh;;
 gate) MODE=echo ROUNDS=$ROUNDS bash prof.sh; MODE=file ROUNDS=16 bash prof.sh;;
esac
