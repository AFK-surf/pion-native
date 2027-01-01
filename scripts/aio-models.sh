#!/bin/sh
# What looks through packages/aio/native without running any of it:
#
#   sh scripts/aio-models.sh              # all of these, side by side (under a minute on four processors)
#   sh scripts/aio-models.sh held moved   # or some of them
#
# `pool`, `held`, `tasks` and `notes` are models (`pion_aio_*_model.py`). Each goes through every order in which threads, tasks and the
# system can come one after the other there, and has to find what goes wrong without each of its rules.
#
# `moved` is `pion_aio_moved.py`: whether the machine code uses, behind a wait, an address that belongs to the thread it has left. Here
# that is asked of this machine's GCC alone, for a program and for a library. packages/aio/AGENTS.md says when to ask the other
# compilers, and when to run the models `lock` and `cores`, which take minutes.
set -eu

native=$(CDPATH= cd -- "$(dirname -- "$0")/../packages/aio/native" && pwd)
[ $# -gt 0 ] || set -- held notes moved pool tasks
tmp=$(mktemp -d "${TMPDIR:-/tmp}/aio-models.XXXXXX")
running=""
trap 'for one in $running; do kill "${one#*:}" 2>/dev/null || :; done; wait; rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

for name in "$@"; do
  program=pion_aio_${name}_model.py with=""
  if [ "$name" = moved ]; then program=pion_aio_moved.py with="gcc-linux gcc-linux-lib"; fi
  [ -f "$native/$program" ] || { echo "aio-models.sh: there is no $program" >&2; exit 2; }
  # shellcheck disable=SC2086 # names without spaces, each a word of its own
  python3 -B "$native/$program" $with >"$tmp/$name" 2>&1 &
  running="$running $name:$!"
done

failed=0
for one in $running; do
  name=${one%%:*}
  if wait "${one#*:}"; then
    echo "ok   $name: $(tail -n 1 "$tmp/$name")"
  else
    failed=1
    echo "FAIL $name"
    [ "$name" != moved ] || "${GCC:-gcc}" --version 2>&1 | head -n 1
    cat "$tmp/$name"
  fi
done
running=""
exit "$failed"
