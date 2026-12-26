# low.sh: HttpArena's `async` with its own number of connections and with half of them, then how late sleepers get
set -u
cd v; ROUNDS=7 SECS=3 PROFILES="async-2k async" ../http-arena/compare.sh $(for v in main mainL mainH mainQ mainT mainX mainY; do echo $v=$v; done); echo "compare exit $? after $SECONDS s"
cd ../late; for v in main mainL mainH mainQ mainT mainX mainY; do cc -std=c11 -O2 -w -DPION_AIO_TESTING -I../v/$v/native ../v/$v/native/pion_aio.c late.c -lm -lpthread -o late-$v & done; wait
for i in 1 2 3; do for v in main mainL mainH mainQ mainT mainX mainY; do ./late-$v $v 10000 500 40; ./late-$v $v 10000 500 0; done; done; echo "after $SECONDS s"
