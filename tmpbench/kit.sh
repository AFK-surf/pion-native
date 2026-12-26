# checks the scripts of the pull request on an idle machine
set -u
( sudo apt-get update -q; sudo apt-get install -y -q linux-tools-$(uname -r) ) > apt.log 2>&1; tail -1 apt.log
cd http-arena
MODE=split VALIDATE=1 ROUNDS=1 ENTRIES="pion-aio dusty libxev" PROFILES="baseline limited-conn async latency-10k" ./run.sh > split.log 2>&1; echo "split exit $?"; grep -c "ROW {" split.log; grep "passed\|PASS\|FAIL" split.log | tail -4; grep -v "ROW {" split.log | tail -12
MODE=shared ROUNDS=1 ENTRIES="pion-aio dusty libxev" PROFILES="baseline limited-conn async" ./run.sh > shared.log 2>&1; echo "shared exit $?"; grep -c "ROW {" shared.log
echo "=== table"; python3 table.py split.log shared.log
cd ../v; ROUNDS=2 WHERE="new" PROFILES="baseline limited-conn async" ../http-arena/compare.sh old=base/aio new=D/aio > ../http-arena/compare.log 2>&1; echo "compare exit $?"; cd ../http-arena
echo "=== compare"; python3 compare.py compare.log; grep -v "^ROW" compare.log | cut -c1-170 | head -150
cd ..; cd v; ROUNDS=1 PROFILES=baseline ../http-arena/compare.sh again=base/aio 2>&1 | cut -c1-200; cd ..
git -C .. status --porcelain --ignored | head
