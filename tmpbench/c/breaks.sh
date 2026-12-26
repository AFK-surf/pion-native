# another thread breaks in while the first is at it: as it is, and without the call that stops it for a moment
uname -m; for w in n m; do gcc -std=c11 -O2 -w -DBREAKS=${BREAKS:-300000} -DPION_AIO_TESTING -I$w main.c $w/pion_aio.c -o br$w -lm -lpthread & done; wait
for w in n m; do s=$(date +%s%N); ONLY=breaks timeout 100 ./br$w > br$w.log 2>&1; echo "B $w $? $(( ($(date +%s%N)-s)/1000000 )) ms: $(tail -n 2 br$w.log | tr '\n' '|' | cut -c1-200)"; done
