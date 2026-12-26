cd "$(dirname "$0")"; uname -a; nproc; export PION_AIO_REQUIRE_URING=1; ulimit -n 65536 2>/dev/null
command -v gdb || (sudo apt-get update -q; sudo apt-get install -y -q gdb) >/dev/null 2>&1; command -v gdb
b() { n=$1 c=$2; shift 2; $c -std=c11 "$@" -Wall -Wextra -DPION_AIO_TESTING -Inative t_o2.c native/pion_aio.c -lm -lpthread -o t_$n || echo "FAIL $n does not compile"; }
b ctsan clang -O1 -g1 -fsanitize=thread & b o3 gcc -O3 -g & b co3 clang -O3 -g & b asan gcc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined & b tsan gcc -O1 -g -fsanitize=thread & wait
case $KIND in only*) L=("ctsan 14");; *) L=("ctsan 14" "tsan 14" "asan 4" "o3 14" "co3 14" "asan 14" "co3 4" "ctsan 12" "tsan 4" "o3 2")
 for v in o3 co3 asan tsan ctsan; do p=; case $v in *tsan) p="setarch $(uname -m) -R";; esac; $p timeout 200 ./t_$v > full_$v 2>&1; e=$?; [ $e = 0 ] && echo "ok full $v $(tail -1 full_$v)" || { echo "FAIL full $v exit $e"; tail -c 6000 full_$v; }; done;; esac
r() { v=$1 k=$2 i=$3; s=$(date +%s); p=; case $v in *tsan) p="setarch $(uname -m) -R";; esac; o=out_$v.$k.$i
 ONLY=$k $p ./t_$v > $o 2>&1 & pid=$!
 for w in $(seq 45); do sleep 1; kill -0 $pid 2>/dev/null || break; done
 if [ -d /proc/$pid ]; then echo "HANG $v $k $i"; sudo timeout 100 gdb -p $pid -batch -x st.gdb -ex 'thread apply all bt 25' > gdb_$v.$k.$i 2>&1; grep -v '^\[New\|^warning' gdb_$v.$k.$i | cut -c1-330 | head -400; kill -9 $pid; fi
 wait $pid; e=$?; echo "races $(grep -c "WARNING: Thread" $o)"; echo "$( [ $e = 0 ] && echo ok || echo FAIL) $v $k $i exit $e $(( $(date +%s)-s ))s"; [ $e = 0 ] || head -c 9000 $o; }
end=$(( $(date +%s) + 400 )); i=0
while [ $(date +%s) -lt $end ]; do i=$((i+1)); for c in "${L[@]}"; do r $c $i.$RANDOM & [ $(jobs -r | wc -l) -ge 3 ] && wait -n; done; done; wait; echo "rounds $i"
