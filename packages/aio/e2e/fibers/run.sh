#!/bin/sh
# Runs the program of this directory, and has it end in each way it can: sh run.sh <program>. For every system's CI.
set -u
f=$1
PION_AIO_FIBERS_DO=stall "$f" >"$f.stall" 2>&1 & # takes 8 s, asleep
stall=$!
if [ "$(uname -s)" = Linux ]; then
  python3 -B "$(dirname "$0")/../../tools/test_aio_tasks.py" || exit 1
  python3 "$(dirname "$0")/print.py" "$f" || exit 1
fi
"$f" && PION_AIO_FIBERS_DO=fits "$f" || exit 1
for what in deep wide; do
  if (ulimit -c 0; PION_AIO_FIBERS_DO=$what "$f" >"$f.$what" 2>&1); then echo "$what: did not end"; exit 1; fi
  grep "needs more stack" "$f.$what" || { cat "$f.$what"; exit 1; }
done
if (ulimit -c 0; PION_AIO_FIBERS_DO=panic "$f" >"$f.panic" 2>&1); then echo "panic: did not end"; exit 1; fi
grep "on purpose" "$f.panic" || { cat "$f.panic"; exit 1; }
wait "$stall" && grep "held up its thread" "$f.stall" || { cat "$f.stall"; exit 1; }
# What PION_AIO_TASKS does to a program that leaves the choice to the library. Both of its `Io`s tell what came of it, and stderr tells it
# once when that is not what was asked for.
said() { # value, how both lines begin, how many name the variable, how often stderr tells
  PION_AIO_TASKS=$1 PION_AIO_FIBERS_DO=auto "$f" >"$f.said" 2>"$f.told" && [ "$(grep -c "^$2" "$f.said")" = 2 ] &&
    [ "$(grep -c PION_AIO_TASKS "$f.said")" = "$3" ] && [ "$(grep -c "^aio: PION_AIO_TASKS" "$f.told")" = "$4" ] ||
    { echo "PION_AIO_TASKS=$1:"; cat "$f.said" "$f.told"; exit 1; }
  sed 1d "$f.said"
}
said fibers "fibers: PION_AIO_TASKS=fibers" 2 0
if [ "$(uname -s)" = Linux ]; then
  PION_AIO_TASKS=fibers PION_AIO_FIBERS_DO=held "$f" || exit 1
fi
said threads "threads: PION_AIO_TASKS=threads" 2 0
said fibres 'threads: PION_AIO_TASKS is "fibres", ' 2 1
said "" "threads: " 0 0
