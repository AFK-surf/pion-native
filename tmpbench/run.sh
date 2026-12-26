set -eu
here=$(cd "$(dirname "$0")" && pwd); cd "${RUNNER_TEMP:-/tmp}"; mkdir -p lv; cd lv
u=$(uname -s); case $u in MINGW*|MSYS*) export CC=gcc L="-lws2_32 -lbcrypt -lpsapi";; Darwin) export CC=clang L=;; *) export CC=gcc L=-lpthread;; esac
$CC --version | head -1; uname -srm
(lscpu 2>/dev/null | grep 'Model name') || sysctl -n machdep.cpu.brand_string 2>/dev/null || powershell -c '(Get-CimInstance Win32_Processor).Name'
cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || true
git init -q pion; cd pion; git config core.autocrlf false; git fetch -q --depth 1 https://github.com/AFK-surf/pion.git 5e14dd34089c2236142645bde60500a4fe4a6caf; git checkout -q FETCH_HEAD
sh scripts/build-runtime.sh --out-dir "$PWD/../o" --no-size-gate | tail -1
cd ..
for b in o; do $CC -O2 -Ipion/runtime "$here/big.c" $b/libpionrt.a -lm $L -o big-$b; done
B="o n"; case $u in MINGW*|MSYS*) B=o;; esac
for r in $(seq 15); do
  for k in one dci zero two mix worst four16 threads keep small; do
    n=40; [ $k = small ] && n=2000
    set -- o
    for b; do ./big-$b $k $n $b; done
  done
done
for r in 1 2 3; do for b in o; do ./big-$b rss 1 $b; done; done
