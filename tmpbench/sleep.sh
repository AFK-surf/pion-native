# sleep.sh: zio's `sleep` on one core and on all, then how late the last of many sleepers gets
set -u
echo "MACHINE $(uname -r) | $(lscpu | sed -n 's/^Model name: *//p') | $(nproc) CPUs"
cd late; for v in main crews fair; do cc -std=c11 -O2 -w -DPION_AIO_TESTING -I../v/$v/native ../v/$v/native/pion_aio.c late.c -lm -lpthread -o late-$v || exit 1; done; cd ..
git clone -q https://github.com/lalinsky/zio-benchmarks work-suite && git -C work-suite -c advice.detachedHead=false checkout -q 26cd79f || exit 1
mkdir -p tree; cp work-suite/bench.py tree/
./zio/build.sh tree main=v/main crews=v/crews fair=v/fair > build.log 2>&1 || { tail -30 build.log; exit 1; }
echo "built after $SECONDS s"; ulimit -n 65536
python3 zio/suite.py tree run.log --bench sleep --rows '^(main|crews|fair)-' --rounds 30 > suite.out 2>&1; echo "suite exit $? after $SECONDS s"; tail -5 suite.out
python3 zio/table.py run.log --compact main,crews,fair --others zio; python3 zio/table.py run.log
sed 's/^/RUN /' run.log
for i in 1 2 3 4 5; do for v in main crews fair; do late/late-$v $v 10000 500 40; late/late-$v $v 10000 500 0; done; done
echo "SLEEP DONE after $SECONDS s"
