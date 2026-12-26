#!/bin/sh
# scripts/ci-cc/cc must never give another object than the compiler does. Each case compiles both ways and compares the two byte
# by byte, and says how often the compiler had to run.
#
#   sh scripts/ci-cc-test.sh [<ccache>]     # the program, else it is fetched
set -eu
cd "$(dirname "$0")/.."

t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
rc=0
bad() {
  echo "FAIL $*"
  rc=1
}

own=${CI_CC_REAL:-$(command -v cc)}
mkdir -p "$t/one" "$t/two" "$t/cc/keep"
[ $# -eq 0 ] || cp "$1" "$t/cc/keep/ccache"

# The compiler, but it writes down each object that it makes, and says of itself what `about` holds.
cat >"$t/real" <<EOF
#!/bin/sh
case " \$* " in
  *" -v "*) cat "$t/about" ;;
  *" -E "*) ;;
  *" -c "*)
    echo >>"$t/runs"
    [ ! -e "$t/slow" ] || sleep 0.5
    ;;
esac
exec "$own" "\$@"
EOF
chmod +x "$t/real"
echo "as it is" >"$t/about"
export CI_CC="$t/cc" CI_CC_REAL="$t/real"
sh scripts/ci-cc.sh setup "$CI_CC"

runs() { # how many
  n=$(($(wc -l <"$t/runs")))
  [ "$n" -eq "$1" ] || bad "$what: the compiler ran $n times, not $1"
}

# The object of these options, for which the compiler has to run so many times.
want() { # what times options...
  what=$1
  times=$2
  shift 2
  : >"$t/runs"
  rm -f "$t/got.o" "$t/got.d"
  scripts/ci-cc/cc "$@" -c "$t/a.c" -MD -MF "$t/got.d" -o "$t/got.o" 2>"$t/got.err" || bad "$what: does not compile"
  runs "$times"
  "$own" "$@" -c "$t/a.c" -MD -MF "$t/own.d" -MT "$t/got.o" -o "$t/own.o" 2>"$t/own.err"
  for part in o d err; do
    cmp "$t/got.$part" "$t/own.$part" || bad "$what: not what the compiler gives"
  done
}

cat >"$t/a.c" <<'EOF'
#include "k.h"
#ifndef M
#define M 0
#endif
int constant(void) { return K + M; }
const char *file(void) { return __FILE__; }
const char *when(void) { return __DATE__ __TIME__; }
int warned(void) { int unused; return 0; }
#ifdef BROKEN
int broken(void) { return "no"
#endif
EOF
echo '#define K 1' >"$t/one/k.h"
echo '#define K 2' >"$t/two/k.h"
export SOURCE_DATE_EPOCH=1000000000

set -- -O2 "-I$t/one" "-I$t/two"
want "at first" 1 "$@"
want "the same again" 0 "$@"
echo '#define K 3' >"$t/one/k.h"
want "another number in a header" 1 "$@"
echo '#define K 1' >"$t/one/k.h"
want "the number that it was" 0 "$@"
want "-I in another order" 1 -O2 "-I$t/two" "-I$t/one"
want "a macro" 1 "$@" -DM=1
want "another option" 1 -O1 "-I$t/one" "-I$t/two"
want "another name for __FILE__" 1 "$@" "-ffile-prefix-map=$t=."
want "warnings" 1 "$@" -Wall
want "warnings again" 0 "$@" -Wall
[ -s "$t/got.err" ] || bad "no warning"
SOURCE_DATE_EPOCH=1000000001
want "a second later" 1 "$@"
want "the processor of this machine" 1 "$@" -march=native
want "the processor of this machine again" 1 "$@" -march=native

echo "a newer one" >"$t/about"
sh scripts/ci-cc.sh setup "$CI_CC"
want "another compiler" 1 "$@"

for harm in half zeros empty; do
  find "$t/cc/keep/objects" -type f ! -name stats ! -name CACHEDIR.TAG >"$t/objects"
  while read -r f; do
    size=$(($(wc -c <"$f")))
    chmod u+w "$f"
    case $harm in
      half) truncate -s "$((size / 2))" "$f" ;;
      zeros) dd if=/dev/zero of="$f" bs=1 seek="$((size / 2))" count=16 conv=notrunc 2>/dev/null ;;
      empty) : >"$f" ;;
    esac
  done <"$t/objects"
  want "a damaged object ($harm)" 1 "$@"
  want "whole again ($harm)" 0 "$@"
done

# What assembly takes in is not in what the preprocessor leaves; ccache itself looks for `.incbin` alone.
found=0
git grep -nE '\.include[[:space:]]+\\?"' -- '*.c' '*.h' '*.m' || found=$?
[ "$found" -eq 1 ] || bad "C whose assembly includes a file, or git does not tell"

what="several at once"
: >"$t/runs"
: >"$t/slow"
echo '#define K 4' >"$t/one/k.h"
pids=""
for i in 1 2 3 4 5 6; do
  scripts/ci-cc/cc "$@" -c "$t/a.c" -o "$t/$i.o" &
  pids="$pids $!"
done
for pid in $pids; do wait "$pid" || bad "$what: does not compile"; done
runs 1
"$own" "$@" -c "$t/a.c" -o "$t/own.o"
for i in 1 2 3 4 5 6; do cmp "$t/$i.o" "$t/own.o" || bad "$what: not what the compiler gives"; done
rm "$t/slow"

what="C that is wrong"
: >"$t/runs"
for _ in 1 2; do
  if scripts/ci-cc/cc "$@" -DBROKEN -c "$t/a.c" -o "$t/got.o" 2>/dev/null; then bad "$what: compiles"; fi
done
runs 2

[ "$rc" = 0 ] && echo "ci-cc: ok"
exit "$rc"
