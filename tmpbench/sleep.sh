# sleep.sh: how a crowd of sleepers spreads over 2 and 4 threads, then zio's `sleep` on one core and on all
set -u
echo "MACHINE $(uname -r) | $(lscpu | sed -n 's/^Model name: *//p') | $(nproc) CPUs"
cd crowd; for v in moves fair; do for p in crowd crowdone; do cc -std=c11 -O2 -w -DPION_AIO_TESTING -I$v $v/pion_aio.c $p.c -lm -lpthread -o $p-$v || exit 1; done; done
for v in moves fair moves fair; do echo "SPREAD $v"; timeout 120 ./crowdone-$v 5 2>&1 | sed "s/^/$v /"; done
for i in 1 2 3 4 5; do for v in moves fair; do ./crowd-$v $v 2 4000 10 5 2; ./crowd-$v $v 4 8000 10 5 2; ./crowd-$v $v 4 1000 10 60 2; done; done; cd ..
git clone -q https://github.com/lalinsky/zio-benchmarks work-suite && git -C work-suite -c advice.detachedHead=false checkout -q 26cd79f || exit 1
mkdir -p tree; cp work-suite/bench.py tree/
./zio/build.sh tree moves=v/moves fair=v/fair > build.log 2>&1 || { tail -30 build.log; exit 1; }
echo "built after $SECONDS s"; ulimit -n 65536
python3 zio/suite.py tree run.log --bench sleep --rows '^(moves|fair)-' --rounds 30 > suite.out 2>&1; echo "suite exit $? after $SECONDS s"; tail -5 suite.out
python3 zio/table.py run.log --compact moves,fair; python3 zio/table.py run.log
sed 's/^/RUN /' run.log
echo "SLEEP DONE after $SECONDS s"
