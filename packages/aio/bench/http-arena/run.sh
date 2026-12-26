#!/bin/bash
# run.sh: HttpArena's own scripts, unchanged, over pion-aio/ and other entries by turns on this machine.
#
#   MODE=split ./run.sh > split.log
#   python3 table.py split.log
#
#   MODE      split: the server on CPUs 0 and 1, the load generator on 2 and 3. shared: nothing pinned
#   ROUNDS=5  PROFILES="baseline limited-conn async latency-10k latency-1m"  ENTRIES="pion-aio dusty ..."
#   MACHINE   a name, when table.py is to get the logs of several machines
#   VALIDATE  if set, HttpArena checks the answers of pion-aio first
#
# Needs Docker, sudo and a machine with four CPUs and nothing else to do: HttpArena changes settings of the kernel.
# Every measurement ends with a line `ROW {json}`, which is what table.py reads.
set -u
here=$(cd "$(dirname "$0")" && pwd); work=${WORK:-$here/work}; mkdir -p "$work"
MODE=${MODE:-split} ROUNDS=${ROUNDS:-5} MACHINE=${MACHINE:-1}
ENTRIES=${ENTRIES:-pion-aio dusty dusty-tuned go-stdlib go-fasthttp tokio hyper libxev httparena-io_uring zix zeemo velvet apex-tuned}
profiles=${PROFILES:-baseline limited-conn async latency-10k latency-1m}; unset PROFILES # HttpArena uses that name
export DURATION=${DURATION:-5s} COOLDOWN_TEST=${COOLDOWN_TEST:-3} RUNS=1 SKIP_H3_LOADGEN=true
source "$here/pins.sh"

echo "MACHINE $(uname -r) | $(lscpu | sed -n 's/^Model name: *//p') | $(nproc) CPUs"
lscpu -e=CPU,CORE,SOCKET
[ -d "$work/arena" ] || git clone -q https://github.com/http-arena/HttpArena "$work/arena"
cd "$work/arena" && git checkout -q $ARENA_REV || exit 1
rm -rf frameworks/pion-aio; cp -r "$here/pion-aio" frameworks/; cp "$here"/hosts/*.sh scripts/lib/hosts/
git diff --quiet || { echo "HttpArena's own files were changed"; git status --short; exit 1; }

docker build -q --build-arg GCANNON_REF=$GCANNON_REV -t gcannon:latest -f docker/gcannon.Dockerfile docker || exit 1
docker build -q -t zrk:local -f docker/zrk.Dockerfile docker || exit 1
# benchmark.sh looks for these two as well and would build them, though none of the profiles uses them.
docker pull -q ubuntu:24.04; for i in h2load:1.69.0 wrk:local; do docker tag ubuntu:24.04 $i; done
built=$(printf '%s\n' $ENTRIES | xargs -P 4 -I{} sh -c "docker build -t httparena-{} frameworks/{} > '$work/build-{}.log' 2>&1 && echo {}")
for e in $ENTRIES; do grep -qx "$e" <<< "$built" || { echo "$e does not build"; tail -30 "$work/build-$e.log"; }; done
[ -z "${VALIDATE:-}" ] || scripts/validate.sh pion-aio || exit 1

# What benchmark.sh does to the kernel before each run, once for all: it restarts Docker every time. And what it puts back.
trap '( source scripts/lib/common.sh; source scripts/lib/system.sh; system_restore )' EXIT
( source scripts/lib/common.sh; source scripts/lib/system.sh; system_tune )
export SKIP_TUNE=true

for round in $(seq "$ROUNDS"); do for profile in $profiles; do for e in $(printf '%s\n' $built | shuf); do
  grep -q "\"$profile\"" "frameworks/$e/meta.json" || continue
  run=scripts/benchmark.sh; export HOST_PROFILE=${MODE}4
  case $MODE-$profile in shared-baseline | shared-limited-conn) run=scripts/benchmark-lite.sh HOST_PROFILE=lite;; esac
  rm -rf "results-hosts/$HOST_PROFILE/$profile"
  echo "#### round $round $MODE $profile $e"
  $run $e $profile --save > "$work/one.log" 2>&1; code=$?
  grep -v '^#[0-9]\|^$' "$work/one.log" # without what Docker says about its layers
  got=$(cat "results-hosts/$HOST_PROFILE/$profile"/*/"$e.json" 2> /dev/null)
  echo "ROW {\"mode\": \"$MODE\", \"machine\": \"$MACHINE\", \"round\": $round, \"profile\": \"$profile\", \"entry\": \"$e\", \"exit\": $code, \"got\": $(tr -d '\n' <<< "${got:-null}")}"
done; done; done
