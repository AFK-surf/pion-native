#!/bin/sh
# C that was compiled before is not compiled again by the Linux CI job: `scripts/ci-cc/cc`, which scripts/ci-tests.sh puts
# in front of the compiler, asks ccache (https://ccache.dev) for each object.
#
#   sh scripts/ci-cc.sh setup <dir>     # ccache and its settings in <dir>; fails where there is none
#   sh scripts/ci-cc.sh key <dir>       # names what <dir>/keep holds
#   sh scripts/ci-cc.sh told <dir>      # how many objects were compiled since `setup`, and how many were found
#
# The name of an object is a hash of the source as the preprocessor leaves it, the options, and all that the compiler and its
# assembler say about themselves (version, target, configuration). So headers, macros and the order of `-I` count by what
# they do, and `__TIME__` is never found again. A damaged object is not found either, nor one that is not whole.
# `main` keeps <dir>/keep in a cache of GitHub whose key is what it holds: when anything new was compiled it is there for the
# next run, and else nothing is saved. Pull requests only read it. What was not used for longest goes first.
set -eu

VERSION=4.14.4
PROGRAM=a664b978de60e339990d20c4b0001ccfcd7b6f88056c2c99f2103b1fbcafb6dd # the SHA-256 of ccache itself
MOST=32M

dir=$2
ccache="$dir/keep/ccache"

is_ours() { [ -f "$1" ] && printf '%s  %s\n' "$PROGRAM" "$1" | sha256sum --check --status; }

setup() {
  mkdir -p "$dir/keep" "$dir/lock" "$dir/tmp"
  if ! is_ours "$ccache"; then
    name=ccache-$VERSION-linux-x86_64-musl-static
    curl -fsSL --retry 2 --max-time 20 "https://github.com/ccache/ccache/releases/download/v$VERSION/$name.tar.gz" |
      tar -xzO "$name/ccache" >"$dir/tmp/ccache" || true
    is_ours "$dir/tmp/ccache" || { echo "no ccache $VERSION"; return 1; }
    chmod +x "$dir/tmp/ccache"
    mv -f "$dir/tmp/ccache" "$ccache"
  fi
  cc=${CI_CC_REAL:-cc}
  said=$("$cc" -v 2>&1 && "$("$cc" -print-prog-name=as)" --version) || { echo "$cc does not say what it is"; return 1; }
  cat >"$dir/ccache.conf" <<EOF
cache_dir = $dir/keep/objects
temporary_dir = $dir/tmp
compiler_type = gcc
compiler_check = string:$(printf '%s' "$said" | sha256sum | cut -d ' ' -f 1)
direct_mode = false
max_size = $MOST
EOF
  CCACHE_CONFIGPATH="$dir/ccache.conf" "$ccache" --zero-stats >/dev/null
}

key() {
  objects=$(cd "$dir/keep/objects" && find . -type f ! -name stats ! -name '*.*' | LC_ALL=C sort)
  [ -n "$objects" ] || return 1
  echo "cc-v1-$(uname -s)-$(printf '%s\n' "$PROGRAM" "$objects" | sha256sum | cut -c 1-16)"
}

told() {
  CCACHE_CONFIGPATH="$dir/ccache.conf" "$ccache" --print-stats | awk -F '\t' '
    { n[$1] = $2 }
    END {
      printf "C: %d objects compiled, %d found, %d that cannot be kept\n", n["cache_miss"], n["preprocessed_cache_hit"],
        n["unsupported_code_directive"] + n["compile_failed"] + n["preprocessor_error"] + n["unsupported_compiler_option"]
    }'
}

case $1 in
setup | key | told) "$1" ;;
*)
  echo "usage: ci-cc.sh setup | key | told <dir>" >&2
  exit 2
  ;;
esac
