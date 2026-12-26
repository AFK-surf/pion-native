# hunt.sh n|o MINUTES : the whole suite under ThreadSanitizer again and again, two beside each other; what it says is shown
w=$1; end=$(( $(date +%s) + $2 * 60 )); grep -m1 -E "CPU part|model name" /proc/cpuinfo; uname -rm; nproc
gcc -std=c11 -w -DPION_AIO_TESTING -DPION_AIO_BUILT_tsan -O1 -g -fsanitize=thread $w/pion_aio.c $w/pion_aio_test.c -o t -lm -lpthread || exit 1
loop() { i=0; while [ $(date +%s) -lt $end ]; do i=$((i+1)); s=$(date +%s); timeout 600 setarch -R ./t > $1.$i.log 2>&1; r=$?; echo "A $w $1.$i: $r $(($(date +%s)-s)) s, warnings $(grep -c 'WARNING: Thread' $1.$i.log)"; [ $r = 0 ] || { sed "s/^/$1.$i| /" $1.$i.log | cut -c1-230 | head -400; }; done; }
[ "$3" = 1 ] || loop b & loop a & wait
