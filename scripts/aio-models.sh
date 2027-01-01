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
# that is asked of this machine's GCC, for a program and for a library. `moved-arm64` asks a GCC for Linux arm64 the same, and for the
# library with the hooks of the C tests, too: `aarch64-linux-gnu-gcc`, or what ARM64_CC names (Ubuntu: `gcc-aarch64-linux-gnu` and
# `libc6-dev-arm64-cross`). AIO_MODELS_SETUP is a command that brings that one where it is missing: it runs beside the others (CI).
# packages/aio/AGENTS.md says when to ask the other compilers, and when to run the models `lock` and `cores`, which take minutes.
set -eu

native=$(CDPATH= cd -- "$(dirname -- "$0")/../packages/aio/native" && pwd)
[ $# -gt 0 ] || set -- held notes moved moved-arm64 pool tasks
tmp=$(mktemp -d "${TMPDIR:-/tmp}/aio-models.XXXXXX")
running=""
trap 'for one in $running; do kill "${one#*:}" 2>/dev/null || :; done; wait; rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

for name in "$@"; do
  program=pion_aio_${name}_model.py with="" setup=:
  case $name in
    moved) program=pion_aio_moved.py with="gcc-linux gcc-linux-lib" ;;
    moved-arm64) program=pion_aio_moved.py with="gcc-linux-arm64 gcc-linux-arm64-lib gcc-linux-arm64-tests" setup=${AIO_MODELS_SETUP:-:} ;;
  esac
  [ -f "$native/$program" ] || { echo "aio-models.sh: there is no $program" >&2; exit 2; }
  # shellcheck disable=SC2086 # names without spaces, each a word of its own
  (sh -c "$setup" && exec python3 -B "$native/$program" $with) >"$tmp/$name" 2>&1 &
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
    case $name in
      moved) "${GCC:-gcc}" --version ;;
      moved-arm64) "${ARM64_CC:-aarch64-linux-gnu-gcc}" --version ;;
    esac 2>&1 | head -n 1
    cat "$tmp/$name"
  fi
done
running=""
exit "$failed"
