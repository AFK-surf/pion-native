grep -m1 -E "CPU part|model name" /proc/cpuinfo; uname -rm; nproc; gcc --version | head -1
cc() { gcc -std=c11 -w -DPION_AIO_TESTING -O1 -g -fsanitize=thread "$@" -lm -lpthread; }
cc n/pion_aio.c n/pion_aio_test.c -o new & cc o/pion_aio.c o/pion_aio_test.c -o old & wait
r() { o=$1; k=$2; s=$(date +%s); timeout 600 setarch -R ./$o > $o$k.log 2>&1; echo "A tsan $o $k: $? $(($(date +%s)-s)) s, warnings $(grep -c 'WARNING: Thread' $o$k.log)"; }
r new 1 & r new 2 & r old 1 & r old 2 & wait
for f in new1 new2 old1 old2; do echo "=== $f"; grep -A70 'WARNING: Thread' $f.log | head -220 | cut -c1-220; tail -n 3 $f.log | cut -c1-200; done
