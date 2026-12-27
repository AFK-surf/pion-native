#!/bin/sh
# Has the program of this directory linked by something else than pionc: sh linked.sh <pionc> <dir>, from the root of the
# repository, on Linux or macOS. With the flags of aio's pion.toml its tasks are no threads. With none, or only some of them,
# it runs on threads and says why.
set -eu
pionc=$1 f=$2/fibers-linked
rt=${PION_RT_LIB:-$(dirname "$(command -v "$pionc")")/../lib/libpionrt.a}
"$pionc" build --emit-staticlib "$f.a" packages/aio/e2e/fibers
linked() { # what both of its `Io`s tell, as far as it matters, flags..
  want=$1
  shift
  cc -o "$f" "$@" "$f.a" "$rt" -lpthread -lm
  PION_AIO_TASKS=fibers PION_AIO_FIBERS_DO=auto "$f" >"$f.log" 2>&1 && [ "$(grep -c "^$want" "$f.log")" = 2 ] ||
    { echo "linked with $*:"; cat "$f.log"; exit 1; }
  grep -m 1 "^$want" "$f.log"
}
no="threads: PION_AIO_TASKS=fibers, but this program was linked with"
case $(uname -sm) in
Darwin*)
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
  linked "fibers: " $flags
  # Send this weak reference to a name that is absent, as with an older runtime.
  linked "threads: PION_AIO_TASKS=fibers, but the Pion runtime has no pion_mutex_try_lock" $flags -Wl,--wrap=pion_mutex_try_lock
  linked "${no}out the"
  linked "$no only some" $(echo "$flags" | grep -v chan_)
  linked "$no only some" $(echo "$flags" | grep -v tl_get)
}
