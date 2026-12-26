T=$1; sudo apt-get update -qq; sudo apt-get install -y -qq linux-tools-$(uname -r) >/dev/null 2>&1; sudo sysctl -q kernel.perf_event_paranoid=-1 kernel.kptr_restrict=0
grep -m1 "model name" /proc/cpuinfo; uname -r
old=; ldd --version | grep -q "2.3[5]" && old=1
at() { [ $old ] && echo $T/pion/$1/here/$2 || echo $T/pion/$1/$2; }
if [ $old ]; then L=$T/pionlib; for d in $T/pion/*; do mkdir -p $d/here; for g in $d/*; do [ -f $g ] && { cp $g $d/here/; sudo apt-get install -y -qq patchelf >/dev/null; patchelf --set-interpreter $L/ld-linux-x86-64.so.2 --set-rpath $L $d/here/$(basename $g); }; done; done; fi
best() { for i in $(seq 9); do "$@" | grep -oE "[0-9.]+ms" | head -1; done | sort -n | sed -n '1p;5p' | paste -sd' '; }
V=$(ls $T/pion)
for v in $V; do W=$(at $v worker_pool) Q=$(at $v queue_ping_pong)
 for c in "1000 1 1000" "1000 1 100000" "1 1000 1000" "1 1000 100000" "1 1 1000000"; do set -- $c; echo "$v work $c: $(best taskset -c 1 $W --st --work=0 --num-producers=$1 --num-consumers=$2 --num-items=$3)"; done
ls $T $T/*/ | head -60
for v in $V; do Q=$(at $v queue_ping_pong); for r in 1 2 3; do echo "$v 1 pair: $(best taskset -c 1 $Q --st --pairs=1)  100: $(best taskset -c 1 $Q --st --pairs=100)"; done; done
z=$(find $T -name 'zio*' -type f -perm -u+x | grep -i st | grep -i ping | head -1); echo "zio $z"; [ "$z" ] && for r in 1 2 3; do echo "zio 1 pair: $(best taskset -c 1 $z --st --pairs=1) 100: $(best taskset -c 1 $z --st --pairs=100)"; done
v=mine; x=$(at $v queue_ping_pong)
for p in 1 100; do
perf record -q -F 20000 -o /tmp/p.data -- bash -c 'for i in $(seq 100); do "$@" >/dev/null; done' x taskset -c 1 $x --st --pairs=$p >/dev/null 2>&1; echo "== pairs $p"; perf report -i /tmp/p.data --stdio --no-children -s sym -g none 2>/dev/null | grep '%' | head -30
for s in $(perf report -i /tmp/p.data --stdio --no-children -s sym -g none 2>/dev/null | grep '\[\.\]' | head -14 | awk '{print $NF}'); do echo "-- $s"; perf annotate -i /tmp/p.data --stdio -s $s 2>/dev/null | grep -E "^ +[0-9]+\.[0-9]+" | awk '$1>2.5' | head -30; done; done
