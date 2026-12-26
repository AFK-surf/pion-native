# The lock test (`test_cores_set`) and the one with two Ios on the library as it was (so) and as it is (sn).
uname -a; cc --version | head -2; nproc 2>/dev/null || sysctl -n hw.ncpu
export PION_AIO_REQUIRE_URING=1
for v in so sn; do for o in O1 O2 O3 Os; do (cd $v && cc -std=c11 -$o -g1 -w -DPION_AIO_TESTING -I. pion_aio.c pion_aio_test.c -lm -lpthread -o ../t_${v}_$o) & done; done; wait
one() { b=$1 k=$2 t=$3 n=$4; s=$(date +%s); ONLY=$t CORES=$k TIMES=$n ./$b > r.$b.$k.$t 2>&1; e=$?; echo "$b cores=$k $t x$n: exit $e, $(( $(date +%s)-s )) s: $(grep -v ' ok$' r.$b.$k.$t | tail -3 | tr '\n' '|' | cut -c1-260)"; }
for t in test_cores_set; do for k in 2 4; do for o in O1 O2 O3 Os; do for v in so sn; do one t_${v}_$o $k $t 3 & done; done; wait; done; done
for v in so sn; do one t_${v}_O2 2 test_cores_two_even 1 & done; wait
for o in O2 O3; do echo "== __wrap_pion_mutex_set, old, $o"
 if [ "$(uname)" = Darwin ]; then otool -tvV t_so_$o | awk '/^___wrap_pion_mutex_set:/{p=1;print;next} /^[^ \t0-9].*:$/{p=0} p' | head -150
 else objdump -d --no-show-raw-insn t_so_$o | awk '/<__wrap_pion_mutex_set>:/{p=1} p&&/^$/{p=0} p' | head -150; fi; done
