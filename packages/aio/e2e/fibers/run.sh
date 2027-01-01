#!/bin/sh
# Runs the program of this directory, and has it end in each way it can: sh run.sh <program>. For every system's CI.
# All of it side by side, since it does little but wait: `stall` sleeps for 8 s, and each crowd waits until its memory went back.
set -u
f=$1
jobs=""
beside() { # name, command..: with a log of its own
  name=$1
  shift
  "$@" >"$f.$name.log" 2>&1 &
  jobs="$jobs $name:$!"
}
with_cores() { PION_AIO_FIBERS_CORES=$1 "$f"; }
fits() { PION_AIO_FIBERS_DO=fits "$f"; }
by="" # what `Auto` takes by itself
[ "$(uname -s)" = Linux ] || [ "$(uname -s)" = Darwin ] || by=fibers
held() { PION_AIO_TASKS=$by PION_AIO_FIBERS_DO=held "$f"; }
late() { PION_AIO_FIBERS_DO=late "$f"; }
stall() { PION_AIO_FIBERS_DO=stall "$f" >"$f.stall" 2>&1 && grep "held up its thread" "$f.stall" || { cat "$f.stall"; return 1; }; }
ends() { # what, a part of what it says then
  if (ulimit -c 0; PION_AIO_FIBERS_DO=$1 "$f" >"$f.$1" 2>&1); then echo "$1: did not end"; return 1; fi
  grep "$2" "$f.$1" || { cat "$f.$1"; return 1; }
}
# What PION_AIO_TASKS does to a program that leaves the choice to the library. Both of its `Io`s tell what came of it, and stderr tells it
# once when that is not what was asked for.
said() { # value, how both lines begin, how many name the variable, how often stderr tells
  PION_AIO_TASKS=$1 PION_AIO_FIBERS_DO=auto "$f" >"$f.said" 2>"$f.told" && [ "$(grep -c "^$2" "$f.said")" = 2 ] &&
    [ "$(grep -c PION_AIO_TASKS "$f.said")" = "$3" ] && [ "$(grep -c "^aio: PION_AIO_TASKS" "$f.told")" = "$4" ] ||
    { echo "PION_AIO_TASKS=$1:"; cat "$f.said" "$f.told"; return 1; }
  sed 1d "$f.said"
}
choice() {
  default="threads: "
  if [ "$(uname -s)" = Linux ] || [ "$(uname -s)" = Darwin ]; then
    default="fibers: "
  fi
  said fibers "fibers: PION_AIO_TASKS=fibers" 2 0 &&
    said threads "threads: PION_AIO_TASKS=threads" 2 0 &&
    said fibres 'threads: PION_AIO_TASKS is "fibres", ' 2 1 &&
    said "" "$default" 0 0
}

beside stall stall
for cores in 1 2 5; do beside "cores-$cores" with_cores "$cores"; done
beside fits fits
beside deep ends deep "needs more stack"
beside wide ends wide "needs more stack"
beside panic ends panic "on purpose"
beside choice choice
beside held held
[ -n "$by" ] || beside late late # elsewhere `Auto` has a thread for each task, and the system says whose turn it is
if [ "$(uname -s)" = Linux ]; then
  beside test_aio_tasks python3 -B "$(dirname "$0")/../../tools/test_aio_tasks.py"
  beside print python3 "$(dirname "$0")/print.py" "$f"
fi
failed=""
for job in $jobs; do wait "${job#*:}" || failed="$failed ${job%:*}"; done
for job in $jobs; do cat "$f.${job%:*}.log"; done
[ -z "$failed" ] || { echo "run.sh: FAIL:$failed"; exit 1; }
