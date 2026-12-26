#!/bin/sh
# Runs the program of this directory, and has it end in each way it can: sh run.sh <program>. For every system's CI.
set -u
f=$1
PION_AIO_FIBERS_DO=stall "$f" >"$f.stall" 2>&1 & # takes 8 s, asleep
stall=$!
"$f" && PION_AIO_FIBERS_DO=fits "$f" || exit 1
if (ulimit -c 0; PION_AIO_FIBERS_DO=deep "$f" >"$f.deep" 2>&1); then echo "deep: did not end"; exit 1; fi
grep "needs more stack" "$f.deep" || { cat "$f.deep"; exit 1; }
if (ulimit -c 0; PION_AIO_FIBERS_DO=panic "$f" >"$f.panic" 2>&1); then echo "panic: did not end"; exit 1; fi
grep "on purpose" "$f.panic" || { cat "$f.panic"; exit 1; }
wait "$stall" && grep "held up its thread" "$f.stall" || { cat "$f.stall"; exit 1; }
