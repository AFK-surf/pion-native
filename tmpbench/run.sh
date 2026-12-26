#!/bin/bash
# run.sh: HttpArena's own scripts, unchanged, over several entries by turns on one machine.
#
#   MODE=shared|split  PROFILES_TO_RUN=baseline,limited-conn  ROUNDS=5  MACHINE=1  [ENTRIES="a b"]  bash run.sh
#
# Every measurement prints one line `ROW {json}` behind HttpArena's own output; table.py reads those.
set -u
here=$(cd "$(dirname "$0")" && pwd)
ARENA_REV=cc45c09a; GCANNON_REV=a7ab6f907f87688652931cf04a0e2d9cf79e8a4a
MODE=${MODE:-split}; ROUNDS=${ROUNDS:-5}; MACHINE=${MACHINE:-1}; ENTRIES=${ENTRIES:-$(cat "$here/entries")}
PROFILES_TO_RUN=${PROFILES_TO_RUN:-baseline,limited-conn}
export DURATION=${DURATION:-5s} COOLDOWN_TEST=${COOLDOWN_TEST:-3} RUNS=1 SKIP_H3_LOADGEN=true

echo "MACHINE $(uname -r) | $(lscpu | sed -n 's/^Model name: *//p') | $(nproc) CPUs"
lscpu -e=CPU,CORE,SOCKET
[ -d "$here/arena" ] || git clone -q https://github.com/http-arena/HttpArena "$here/arena"
cd "$here/arena" && git checkout -q $ARENA_REV || exit 1
cp -r "$here/pion-aio" frameworks/; cp "$here"/hosts/*.sh scripts/lib/hosts/
git status --porcelain # what was added; nothing of theirs may be changed
git diff --quiet || { echo "HttpArena's files were changed"; exit 1; }

t=$SECONDS
docker build -q --build-arg GCANNON_REF=$GCANNON_REV -t gcannon:latest -f docker/gcannon.Dockerfile docker || exit 1
docker build -q -t zrk:local -f docker/zrk.Dockerfile docker || exit 1
# None of these profiles uses them, and benchmark.sh would build them from source: names for it to find.
docker pull -q ubuntu:24.04; for i in h2load:1.69.0 wrk:local; do docker tag ubuntu:24.04 $i; done
built=""
printf '%s\n' $ENTRIES | xargs -P 4 -I{} sh -c 'docker build -t httparena-{} frameworks/{} > /tmp/build-{}.log 2>&1; echo "$?" > /tmp/build-{}.exit'
for e in $ENTRIES; do
  if [ "$(cat /tmp/build-$e.exit)" = 0 ]; then built="$built $e"; else echo "BUILD FAILED $e"; tail -30 /tmp/build-$e.log; fi
done
echo "built in $((SECONDS - t)) s:$built"

if [ -n "${VALIDATE:-}" ]; then bash scripts/validate.sh pion-aio 2>&1; echo "VALIDATE exit $?"; fi

# The settings of HttpArena's system_tune, once: each benchmark.sh would restart Docker for them.
( source scripts/lib/common.sh; source scripts/lib/system.sh; system_tune )
export SKIP_TUNE=true

for round in $(seq "$ROUNDS"); do
  for profile in ${PROFILES_TO_RUN//,/ }; do
    # Another order in every round and on every machine.
    for e in $(printf '%s\n' $built | shuf --random-source=<(yes "$MACHINE-$round-$profile")); do
      python3 -c 'import json,sys; sys.exit(sys.argv[2] not in json.load(open("frameworks/%s/meta.json" % sys.argv[1]))["tests"])' $e $profile || continue
      host=${MODE}4; run=(scripts/benchmark.sh); export HOST_PROFILE=$host
      if [ $MODE = shared ] && [[ $profile = baseline || $profile = limited-conn ]]; then run=(scripts/benchmark-lite.sh); host=lite; fi
      rm -rf results-hosts/$host/$profile
      echo "#### round $round $MODE $profile $e"
      bash "${run[@]}" $e $profile --save > /tmp/one.log 2>&1; code=$?
      grep -v '^#[0-9]\|^$' /tmp/one.log
      python3 - "$MODE" "$MACHINE" "$round" "$profile" "$e" "$code" results-hosts/$host/$profile/*/$e.json <<'P'
import json, sys
mode, machine, turn, profile, entry, code, path = sys.argv[1:8]
try: got = json.load(open(path))
except (OSError, ValueError): got = None
print("ROW " + json.dumps(dict(mode=mode, machine=machine, round=int(turn), profile=profile, entry=entry, exit=int(code), got=got)))
P
    done
  done
done
echo "DONE in $SECONDS s"
