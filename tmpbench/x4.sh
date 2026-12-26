set -u
( sudo apt-get update -q; sudo apt-get install -y -q linux-tools-$(uname -r) ) > apt.log 2>&1; tail -1 apt.log
cd v; ROUNDS=6 WHERE="mainRX" ../http-arena/compare.sh $(for v in main mainR mainRX mainRXM crewsR crewsRS crewsRU; do echo $v=$v; done); echo "compare exit $? after $SECONDS s"
