# on a runner: old new all each
set -u
V="old new all each"
X="pion_math.c pion_budget_stub.c -lm -lpthread"
for v in $V; do for p in pool fast; do (cd $v && gcc -std=gnu11 -O2 -I. ../$p.c pion_rt.c $X -o ../${p}_$v) & done; done; gcc -O1 burn.c -lpthread -o burn; wait
echo "CPU $(nproc) $(uname -r) $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2)"
for r in 1 2 3; do
  for b in 0 4; do
    [ $b = 0 ] || { ./burn $b & P=$!; }
    for n in 4 12; do for w in 50 200 1000; do for v in $(shuf -e $V); do echo "POOL $r busy=$b $v $(./pool_$v $n $w 100)"; done; done; done
    [ $b = 0 ] || kill $P
  done
  for a in "4 4 64" "4 4 1" "1 4 64" "4 1 64" "1 1 1" "2 2 0"; do for v in $(shuf -e $V); do echo "FAST $r $v $(./fast_$v $a)"; done; done
done
