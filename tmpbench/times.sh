# One change to the channels of aio, against tests that try to break it: three builds, 1, 2 and 4 cores, seeds of the machine's own.
set -u
cd "$(dirname "$0")"; OS=$(uname -s); d=v/pr/native
[ $OS = Linux ] && T="setarch $(uname -m) -R" || T=""
uname -srm; [ $OS = Linux ] && { export PION_AIO_REQUIRE_URING=1; lscpu | grep "Model name"; }; [ $OS = Darwin ] && sysctl -n machdep.cpu.brand_string hw.ncpu
build() { local v=$1; shift; cc -std=c11 "$@" -Wall -Wextra -Wno-unused-function -DPION_AIO_TESTING -DPION_AIO_BUILT_$v $d/pion_aio.c $d/pion_aio_test.c -lm -lpthread -o $v.exe 2>&1 | tail -30; }
build tsan -O1 -g1 -fsanitize=thread & build asan -O1 -g1 -fsanitize=address,undefined -fno-sanitize-recover=undefined & build o2 -O2 & wait
seed=$((RANDOM * 7 + 1))
for turn in 1 2 3; do for v in o2 tsan asan; do for cores in 1 2 4; do
  r=""; [ $v = tsan ] && r=$T; seed=$((seed + 10000))
  REV=mpxtg REV_TABLE=1 REV_MS=5000 REV_SEED=$seed REV_CORES=$cores $r ./$v.exe > log 2>&1; rc=$?
  echo "RUN $turn $v cores $cores seed $seed exit $rc"
  sed "s/^/  $v $cores: /" log | grep -v "hit [23].*take 0 put 0 recv 0 send 0 recv_timeout 0" | tail -80
done; done; done
echo "THROUGH"
