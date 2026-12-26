# One test of aio again and again, with what it finds when it finds too much
set -u
cd "$(dirname "$0")"; d=v/rings; T="setarch $(uname -m) -R"; export PION_AIO_REQUIRE_URING=1; uname -r; lscpu | grep "Model name"
build() { local v=$1; shift; cc -std=c11 "$@" -DPION_AIO_TESTING -DPION_AIO_BUILT_$v $d/pion_aio.c $d/pion_aio_test.c -lm -lpthread -o $v.exe; }
build tsan -O1 -g1 -fsanitize=thread & build asan -O1 -g1 -fsanitize=address,undefined -fno-sanitize-recover=undefined & build o2 -O2 & wait
for v in asan tsan o2; do r=""; [ $v = tsan ] && r=$T; echo "== $v"; RINGS=40 timeout 100 $r ./$v.exe 2>&1 | tail -50; done
