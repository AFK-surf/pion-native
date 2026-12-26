# Who takes the memory: the test, the library or the kernel. Each run is stopped as soon as the machine lost 5 GB.
uname -r; nproc; gcc --version | head -1; free -m | sed -n 2p
export PION_AIO_REQUIRE_URING=1 CORES=2
gcc -std=c11 -O2 -g -w -DPION_AIO_TESTING -I$V $V/pion_aio.c $V/pion_aio_test.c -lm -lpthread -o t || exit 1
which gdb || (sudo apt-get install -y -qq gdb || (sudo apt-get update -qq && sudo apt-get install -y -qq gdb)) >/dev/null 2>&1
mem() { awk '/^MemAvailable|^SUnreclaim|^PageTables|^KernelStack|^AnonPages|^Mlocked|^Percpu|^Shmem:/{printf "%s%d ", $1, $2/1024}' /proc/meminfo; }
av() { awk '/^MemAvailable/{print int($2/1024)}' /proc/meminfo; }
# run NAME COPIES HOGS SECONDS TESTS CPUS TIMES
run() { n=$1; c=$2; h=$3; sec=$4; export ONLY=$5 TIMES=$7; cpus=$6; echo "=== $n: $c copies, $h hogs, cpus $cpus, $ONLY x$TIMES"; hogs=; pids=
 for i in $(seq $h); do taskset -c $cpus sh -c 'while :; do :; done' & hogs="$hogs $!"; done
 before=$(av); echo "before: $(mem)"; t0=$(date +%s%3N)
 for i in $(seq $c); do (ulimit -v 4000000; exec taskset -c $cpus ./t > o.$n.$i 2>&1) & pids="$pids $!"; done
 most=0; mostv=0; mostt=0; least=$before; k=0; stopped=
 while :; do
  sleep 0.2; k=$((k+1)); alive=0; line=
  for p in $pids; do s=$(awk '/^VmSize/{v=int($2/1024)} /^VmRSS/{r=int($2/1024)} /^Threads/{t=$2} END{print r+0, v+0, t+0}' /proc/$p/status 2>/dev/null) || continue
   set -- $s; [ "${3:-0}" -gt 0 ] || continue; alive=$((alive+1)); line="$line $1/$2/$3"
   [ $1 -gt $most ] && most=$1; [ $2 -gt $mostv ] && mostv=$2; [ $3 -gt $mostt ] && mostt=$3; done
  a=$(av); [ $a -lt $least ] && least=$a
  now=$(( $(date +%s%3N) - t0 ))
  [ $((k % 10)) = 1 ] && echo "$now ms: rss/size/threads$line | $(mem)"
  if [ $a -lt $((before - 5000)) ]; then stopped=1; echo "!!! $now ms, the machine lost $((before - a)) MB: rss/size/threads$line"; mem; echo
   for p in $pids; do sudo kill -STOP $p 2>/dev/null; done
   sudo slabtop -o -s c 2>/dev/null | head -14; big=$(for p in $pids; do echo "$(awk '/^VmRSS/{print $2}' /proc/$p/status 2>/dev/null) $p"; done | sort -rn | head -1 | cut -d' ' -f2)
   echo "biggest: $big"; cat /proc/$big/status | grep -E "^Vm|^Rss|^Threads"; wc -l < /proc/$big/maps; ls /proc/$big/fd | wc -l; tail -c 300 o.$n.1
   sudo timeout 40 gdb -p $big -batch -ex 'thread apply all bt 14' 2>/dev/null | grep -E '^(#|Thread)' | cut -c1-200 | head -90
   cat /proc/meminfo | head -60; break; fi
  [ $alive = 0 ] && break; [ $now -gt $((sec*1000)) ] && break
 done
 for p in $pids; do kill -CONT $p 2>/dev/null; kill -9 $p 2>/dev/null; done; for p in $hogs; do kill -9 $p; done
 for p in $pids; do wait $p 2>/dev/null; echo -n "exit $? "; done; echo
 echo "--- $n: most rss $most MB, size $mostv MB, threads $mostt; machine lost $((before - least)) MB; $(( $(date +%s%3N) - t0 )) ms; $(cat o.$n.* | sort | uniq -c | sort -rn | head -4 | tr '\n' '|' | cut -c1-300)"
 sleep 1; }
all=test_cores_spread,test_cores_ahead,test_cores_lone
run alone 1 0 15 $all 0-3 10
run hogs 1 8 20 $all 0-3 10
run eight 8 0 30 $all 0-3 10
for t in test_cores_spread test_cores_ahead test_cores_lone; do run eight_$t 8 0 20 $t 0-3 20; done
run eight_two 8 0 20 $all 0-1 10
run eight_none 8 0 10 nothing 0-3 50
