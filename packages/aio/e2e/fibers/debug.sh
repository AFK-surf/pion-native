#!/bin/sh
# sh debug.sh gdb|lldb PROGRAM
# Stop where places() asks for a list, once while the workers wait and again when the group has ended.
set -eu
script=$(dirname "$0")/../../tools/aio_tasks.py
export PION_AIO_FIBERS_DO=places
case "$1" in
  gdb) report=$(gdb -nx -q -batch "$2" -ex "source $script" -ex 'break pion_aio_tasks' \
                  -ex run -ex aio-tasks -ex continue -ex aio-tasks) ;;
  lldb) report=$(lldb --no-lldbinit -b "$2" -o "command script import '$script'" -o 'breakpoint set -n pion_aio_tasks' \
                  -o run -o aio-tasks -o continue -o aio-tasks) ;;
  *) echo "give gdb or lldb and the program of e2e/fibers" >&2; exit 1 ;;
esac
printf '%s\n' "$report"
for want in '4 tasks wait, 0 run' '    2  aio::Io::take[Int]' 'aio_e2e_fibers::waits_for_work +0x' \
            '    1  aio::Io::sleep' '    1  Channel::recv' 'aio_e2e_fibers::places, closure' '0 tasks wait, 0 run'; do
  printf '%s\n' "$report" | grep -Fq "$want"
done
