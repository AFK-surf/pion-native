# the whole suite at -O2, twice at the same time, and the mutants
cd "$(dirname "$0")"; uname -rm; nproc; gcc --version | head -1; grep -m1 'model name' /proc/cpuinfo
( cd fix/packages/aio/native && gcc -std=c11 -O2 -Wall -Wextra -Werror -DPION_AIO_TESTING -DPION_AIO_BUILT_o2 pion_aio.c pion_aio_test.c -o ../../../../suite -lm -lpthread ) || exit 1
python3 c/fmuts.py fix 2>&1 | cut -c1-300
for i in 1 2; do s=$(date +%s); timeout 170 ./suite > s.$i 2>&1; echo "suite $i: exit $? after $(( $(date +%s)-s )) s"; tail -2 s.$i | cut -c1-300; done
