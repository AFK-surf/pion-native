#!/bin/sh
# Has the program of this directory linked by something else than pionc: sh linked.sh <pionc> <dir>, from the root of the
# repository, on Linux or macOS. With the flags of aio's pion.toml its tasks are no threads. With none, or only some of them,
# it runs on threads and says why.
set -eu
pionc=$1 f=$2/fibers-linked
rt=${PION_RT_LIB:-$(dirname "$(command -v "$pionc")")/../lib/libpionrt.a}
"$pionc" build --emit-staticlib "$f.a" packages/aio/e2e/fibers
linked_as() { # PION_AIO_TASKS value (empty = default), expected prefix, flags..
  tasks=$1 want=$2
  shift 2
  cc -o "$f" "$@" "$f.a" "$rt" -lpthread -lm
  PION_AIO_TASKS=$tasks PION_AIO_FIBERS_DO=auto "$f" >"$f.log" 2>&1 && [ "$(grep -c "^$want" "$f.log")" = 2 ] &&
    { [ -n "$tasks" ] || ! grep -q "^aio: " "$f.log"; } ||
    { echo "linked ($tasks) with $*:"; cat "$f.log"; exit 1; }
  grep -m 1 "^$want" "$f.log"
}
linked() { want=$1; shift; linked_as fibers "$want" "$@"; }
no="threads: PION_AIO_TASKS=fibers, but this program was linked with"
case $(uname -sm) in
Darwin*)
  linked_as "" "fibers: " -Wl,-interposable
  linked_as "" "threads: this program was linked without \`-interposable\`"
  linked "fibers: " -Wl,-interposable
  linked "${no}out \`-interposable\`"
  exit
  ;;
*x86_64) at=amd64_sysv ;;
*) at=arm64 ;;
esac
flags=$(sed -n "/^\[link.$at\]/,/^]/s/.*\"\(.*\)\".*/\1/p" packages/aio/pion.toml)
# shellcheck disable=SC2046,SC2086 # word-split flag lists on purpose
{
  linked_as "" "fibers: " $flags
  linked_as "" "threads: this program was linked without the"
  linked "fibers: " $flags
  # Send this weak reference to a name that is absent, as with an older runtime.
  linked "threads: PION_AIO_TASKS=fibers, but the Pion runtime has no pion_mutex_try_lock" $flags -Wl,--wrap=pion_mutex_try_lock
  # Check the default even in a container with one CPU, without relying on two tasks happening to run at once.
  cat > "$f-open.c" <<'EOF'
#include <stdint.h>
#include <stdio.h>
int64_t __real_pion_aio_open(int32_t, int32_t, int32_t);
int64_t __wrap_pion_aio_open(int32_t backend, int32_t tasks, int32_t cores) {
  printf("cores=%d\n", cores);
  return __real_pion_aio_open(backend, tasks, cores);
}
EOF
  linked "fibers: " $flags -Wl,--wrap=pion_aio_open "$f-open.c"
  [ "$(grep '^cores=' "$f.log")" = "cores=0
cores=1" ] || { cat "$f.log"; exit 1; }
  linked "${no}out the"
  linked "$no only some" $(echo "$flags" | grep -v chan_)
  linked "$no only some" $(echo "$flags" | grep -v tl_get)
}
