grep -m2 -E "CPU part|model name" /proc/cpuinfo; uname -rm; nproc; gcc --version | head -1
one() { o=$1; shift; gcc -std=c11 -Wall -Wextra "$@" -DPION_AIO_TESTING n/pion_aio.c n/pion_aio_test.c -o $o -lm -lpthread || return; s=$(date +%s); r=; [ $o = tsan ] && r="setarch -R"; timeout 400 $r ./$o > $o.log 2>&1; echo "A $o $? $(($(date +%s)-s)) s: $(tail -n 1 $o.log | cut -c1-200)"; }
one o2 -O2 -Werror & one o3 -O3 & wait; one tsan -O1 -g -fsanitize=thread
bash breaks.sh
gcc -std=c11 -O2 -w -DBATCHES=8000 -DPION_AIO_TESTING -In main.c n/pion_aio.c -o batch -lm -lpthread; ONLY=batch timeout 300 ./batch > batch.log 2>&1; echo "A batch $?: $(tail -n 2 batch.log | tr '\n' '|')"
