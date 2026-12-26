# sleep.sh: zio's `sleep` and `spawn` on one core and on all, 30 rounds; then how late the last of many sleepers gets
set -u
echo "MACHINE $(uname -r) | $(lscpu | sed -n 's/^Model name: *//p') | $(nproc) CPUs"
cd late; for v in main door4; do cc -std=c11 -O2 -w -DPION_AIO_TESTING -I../v/$v/native ../v/$v/native/pion_aio.c late.c -lm -lpthread -o late-$v || exit 1; done; cd ..
mkdir -p tree; ./zio/build.sh tree zio main=v/main door4=v/door4 > build.log 2>&1 || { tail -40 build.log; exit 1; }
echo "built after $SECONDS s"; ulimit -n 65536
python3 zio/suite.py tree run.log --bench sleep --rows '^(main|door4)-(st|mt)$|^zio' --rounds 30 > suite.out 2>&1; echo "suite exit $? after $SECONDS s"; tail -5 suite.out
python3 zio/table.py run.log --compact main,door4 --others zio; python3 zio/table.py run.log
sed 's/^/RUN /' run.log
for i in 1 2 3 4 5; do for v in main door4; do late/late-$v $v 10000 500 40; late/late-$v $v 10000 500 0; done; done
echo "SLEEP DONE after $SECONDS s"
