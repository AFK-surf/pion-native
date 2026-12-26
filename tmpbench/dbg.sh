# builds the instrumented test with ASan and runs its epoll part: twice alone side by side, then four at once
set -u
cd "$(dirname "$0")/aio/native"; W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
uname -srm; nproc; uptime
cc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -DPION_AIO_TESTING -DPION_AIO_BUILT_asan pion_aio.c pion_aio_test.c -lm -lpthread -o "$W/asan" || exit 1
ulimit -c 0
for n in ${SETS:-2 4}; do
  i=0; while [ $i -lt $n ]; do i=$((i+1)); { PION_AIO_REQUIRE_URING=1 timeout --foreground 200 "$W/asan" ${PART:-epoll} >"$W/$n.$i" 2>&1; echo "exit $?" >>"$W/$n.$i"; } & done
  wait
  i=0; while [ $i -lt $n ]; do i=$((i+1)); echo "== $n at once, $i"; grep '@d\|hangs\|:[0-9]* \[\|exit' "$W/$n.$i" | cut -c 1-330; done
done
uptime
