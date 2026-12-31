#!/bin/sh
# Differential pre-push container regression check for `packages/ffmpeg`.
# Compares two states of the C bridge (`<old>` vs `[new]`) across random and targeted
# AVI, MP4/MOV and MPEG-TS films in under a minute on 4 cores, and exits non-zero on
# any regression or unexpected behavioral difference.
#
#   sh packages/ffmpeg/e2e/containers/compare.sh "$(git merge-base origin/main HEAD)" [new-dir]
#   sh packages/ffmpeg/e2e/containers/compare.sh <old-ref-or-dir> [new-dir]
#
# Environment variables:
#   SEEDS               Random seeds per container kind (default: 12)
#   KINDS               Comma-separated subset of avi,mp4,ts (default: avi,mp4,ts)
#   JOBS                Parallel worker count (default: up to 4)
#   TMPDIR              Temporary directory base
#   CC                  C compiler (default: cc)
#   SHOW                Max mismatch examples printed per category (default: 5)
#   MAX_BYTE_GROWTH_PCT Allowed feed open-read byte growth percentage (default: 10)
#   WORKER_TIMEOUT      Per-worker timeout in seconds, 0 disables (default: 120)
#   FFMPEG_CFLAGS       Optional override for FFmpeg compiler flags
#   FFMPEG_LIBS         Optional override for FFmpeg linker flags
set -eu

if [ $# -lt 1 ] || [ $# -gt 2 ]; then
  echo "usage: sh $0 <old-ref-or-dir> [new-dir]  (e.g. \"\$(git merge-base origin/main HEAD)\")" >&2
  exit 2
fi

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../../../.." && pwd)
OLD_SPEC=$1
NEW_SPEC=${2:-$ROOT}

SEEDS=${SEEDS:-12}
KINDS=${KINDS:-avi,mp4,ts}
CC=${CC:-cc}
SHOW=${SHOW:-5}
MAX_BYTE_GROWTH_PCT=${MAX_BYTE_GROWTH_PCT:-10}
WORKER_TIMEOUT=${WORKER_TIMEOUT:-120}
OS=$(uname -s)

if [ -z "${JOBS:-}" ]; then
  case "$OS" in
    Darwin) CPUS=$(sysctl -n hw.ncpu 2>/dev/null || echo 4) ;;
    *) CPUS=$(nproc 2>/dev/null || echo 4) ;;
  esac
  JOBS=$CPUS
  [ "$JOBS" -le 4 ] || JOBS=4
fi

strip_zeros() { # positive-or-zero decimal string -> canonical decimal (avoids dash octal parsing)
  v=$1
  while :; do
    case "$v" in
      0?*) v=${v#0} ;;
      *) break ;;
    esac
  done
  printf '%s' "$v"
}

case "$SEEDS" in ''|*[!0-9]*) echo "invalid SEEDS: $SEEDS" >&2; exit 2 ;; esac
SEEDS=$(strip_zeros "$SEEDS")
case "$JOBS" in ''|*[!0-9]*) echo "invalid JOBS: $JOBS" >&2; exit 2 ;; esac
JOBS=$(strip_zeros "$JOBS")
[ "$JOBS" -ge 1 ] || { echo "invalid JOBS: $JOBS" >&2; exit 2; }
case "$SHOW" in ''|*[!0-9]*) echo "invalid SHOW: $SHOW" >&2; exit 2 ;; esac
SHOW=$(strip_zeros "$SHOW")
case "$WORKER_TIMEOUT" in ''|*[!0-9]*) echo "invalid WORKER_TIMEOUT: $WORKER_TIMEOUT" >&2; exit 2 ;; esac
WORKER_TIMEOUT=$(strip_zeros "$WORKER_TIMEOUT")

# Validate KINDS before creating temporary directories or starting compilation.
case "$KINDS" in
  ''|,*|*,|*,,*) echo "error: invalid KINDS '$KINDS' (expected comma-separated subset of avi,mp4,ts)" >&2; exit 2 ;;
esac
OLD_IFS=$IFS
IFS=,
set -- $KINDS
IFS=$OLD_IFS
seen_kinds=""
for kind in "$@"; do
  case "$kind" in
    avi|mp4|ts) ;;
    *) echo "error: unknown kind '$kind' (expected avi,mp4,ts)" >&2; exit 2 ;;
  esac
  case ",$seen_kinds," in
    *,"$kind",*) echo "error: duplicate kind '$kind'" >&2; exit 2 ;;
  esac
  seen_kinds="${seen_kinds:+$seen_kinds,}$kind"
done

if ! command -v python3 >/dev/null 2>&1; then
  echo "error: python3 is required" >&2
  exit 2
fi

FFMPEG_PKGS="libavfilter libavformat libavcodec libswscale libswresample libavutil"
if [ -z "${FFMPEG_CFLAGS:-}" ]; then
  # shellcheck disable=SC2086
  FFMPEG_CFLAGS=$(pkg-config --cflags $FFMPEG_PKGS 2>/dev/null || true)
fi
if [ -z "${FFMPEG_LIBS:-}" ]; then
  # shellcheck disable=SC2086
  FFMPEG_LIBS=$(pkg-config --libs $FFMPEG_PKGS 2>/dev/null || true)
fi
if [ -z "$FFMPEG_LIBS" ]; then
  echo "error: FFmpeg development libraries not found via pkg-config ($FFMPEG_PKGS)" >&2
  exit 2
fi
case "$OS" in
  Darwin) SYS_LIBS="-framework CoreFoundation -framework CoreVideo -lm -lpthread" ;;
  *) SYS_LIBS="-ldl -lm -lpthread" ;;
esac

pids=""
WORK=$(mktemp -d "${TMPDIR:-/tmp}/pion-ffmpeg-containers.XXXXXX")
cleanup() {
  if [ -n "$pids" ]; then
    for pid in $pids; do kill "$pid" 2>/dev/null || true; done
    for pid in $pids; do wait "$pid" 2>/dev/null || true; done
  fi
  rm -rf "$WORK"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
mkdir -p "$WORK/old_src" "$WORK/new_src" "$WORK/build" "$WORK/out/old" "$WORK/out/new" "$WORK/run"

T0=$(date +%s)

resolve_native() { # spec dest_dir
  spec=$1
  dest=$2
  if [ -d "$spec" ]; then
    if [ -f "$spec/packages/ffmpeg/native/pion_ffmpeg.c" ]; then
      (CDPATH= cd -- "$spec/packages/ffmpeg/native" && pwd)
      return 0
    elif [ -f "$spec/pion_ffmpeg.c" ]; then
      (CDPATH= cd -- "$spec" && pwd)
      return 0
    else
      echo "error: directory '$spec' does not contain pion_ffmpeg.c" >&2
      return 1
    fi
  fi
  if git -C "$ROOT" rev-parse --verify "${spec}^{commit}" >/dev/null 2>&1; then
    git -C "$ROOT" archive "$spec" packages/ffmpeg/native | tar -x -C "$dest"
    if [ ! -f "$dest/packages/ffmpeg/native/pion_ffmpeg.c" ]; then
      echo "error: git ref '$spec' lacks packages/ffmpeg/native/pion_ffmpeg.c" >&2
      return 1
    fi
    printf '%s\n' "$dest/packages/ffmpeg/native"
    return 0
  fi
  echo "error: '$spec' is neither a valid directory nor a git ref in $ROOT" >&2
  return 1
}

OLD_NATIVE=$(resolve_native "$OLD_SPEC" "$WORK/old_src")
NEW_NATIVE=$(resolve_native "$NEW_SPEC" "$WORK/new_src")

# Compile old and new in parallel (separate .o units so 4 cores overlap compilation).
# Build the bridge at -O0 without -Werror so historical refs / WIP trees build fast (~5-8s),
# while keeping -Wall -Wextra -Werror on the harness itself.
CFLAGS_BRIDGE="-std=c11 -O0"
CFLAGS_HARNESS="-std=c11 -O1 -Wall -Wextra -Werror"
# shellcheck disable=SC2086
$CC $CFLAGS_BRIDGE $FFMPEG_CFLAGS -I"$OLD_NATIVE" -c "$OLD_NATIVE/pion_ffmpeg.c" -o "$WORK/build/old_ff.o" >"$WORK/build/old_ff.log" 2>&1 &
p1=$!
# shellcheck disable=SC2086
$CC $CFLAGS_HARNESS $FFMPEG_CFLAGS -I"$OLD_NATIVE" -c "$HERE/harness.c" -o "$WORK/build/old_h.o" >"$WORK/build/old_h.log" 2>&1 &
p2=$!
# shellcheck disable=SC2086
$CC $CFLAGS_BRIDGE $FFMPEG_CFLAGS -I"$NEW_NATIVE" -c "$NEW_NATIVE/pion_ffmpeg.c" -o "$WORK/build/new_ff.o" >"$WORK/build/new_ff.log" 2>&1 &
p3=$!
# shellcheck disable=SC2086
$CC $CFLAGS_HARNESS $FFMPEG_CFLAGS -I"$NEW_NATIVE" -c "$HERE/harness.c" -o "$WORK/build/new_h.o" >"$WORK/build/new_h.log" 2>&1 &
p4=$!

build_rc=0
for pid in $p1 $p2 $p3 $p4; do wait "$pid" || build_rc=1; done
if [ "$build_rc" -ne 0 ]; then
  echo "FAIL: compilation failed" >&2
  for f in old_ff old_h new_ff new_h; do
    if [ -s "$WORK/build/$f.log" ]; then
      echo "--- $f ---" >&2
      cat "$WORK/build/$f.log" >&2
    fi
  done
  exit 1
fi

# shellcheck disable=SC2086
$CC -o "$WORK/build/old.run" "$WORK/build/old_ff.o" "$WORK/build/old_h.o" $FFMPEG_LIBS $SYS_LIBS >"$WORK/build/old_link.log" 2>&1 &
lp1=$!
# shellcheck disable=SC2086
$CC -o "$WORK/build/new.run" "$WORK/build/new_ff.o" "$WORK/build/new_h.o" $FFMPEG_LIBS $SYS_LIBS >"$WORK/build/new_link.log" 2>&1 &
lp2=$!
wait "$lp1" || { cat "$WORK/build/old_link.log" >&2; exit 1; }
wait "$lp2" || { cat "$WORK/build/new_link.log" >&2; exit 1; }

# Bounded POSIX worker pool via FIFO slots.
mkfifo "$WORK/slots"
exec 3<>"$WORK/slots"
i=0
while [ "$i" -lt "$JOBS" ]; do
  echo >&3
  i=$((i + 1))
done

submit() { # side kind from count extras slot
  side=$1; kind=$2; from=$3; count=$4; extras=$5; slot=$6
  read -r _ <&3
  (
    trap 'echo >&3' EXIT
    rdir="$WORK/run/${side}_${kind}_${slot}"
    mkdir -p "$rdir"
    TMPDIR="$rdir" PION_CONTAINERS_TIMEOUT="$WORKER_TIMEOUT" \
      "$WORK/build/${side}.run" "$kind" "$from" "$count" "$extras" \
      >"$WORK/out/$side/${kind}_${slot}.tsv" 2>"$WORK/out/$side/${kind}_${slot}.err"
  ) &
  pids="$pids $!"
}

# Shard each requested container kind into balanced chunks across both sides.
OLD_IFS=$IFS
IFS=,
set -- $KINDS
IFS=$OLD_IFS

SHARDS=2
[ "$JOBS" -lt 4 ] || [ "$SEEDS" -lt 8 ] || SHARDS=2
[ "$SEEDS" -lt 24 ] || SHARDS=4

for kind in "$@"; do
  case "$kind" in
    avi|mp4|ts) ;;
    *) echo "error: unknown kind '$kind' (expected avi,mp4,ts)" >&2; exit 2 ;;
  esac
  # Dedicated extras worker (corrupt index + palettes / special MP4 / named TS) when SEEDS > 0
  # or folded into shard 0 so everything runs cleanly in parallel.
  if [ "$SEEDS" -eq 0 ]; then
    submit old "$kind" 0 0 1 0
    submit new "$kind" 0 0 1 0
    continue
  fi
  base=$((SEEDS / SHARDS))
  rem=$((SEEDS % SHARDS))
  start=0
  s=0
  while [ "$s" -lt "$SHARDS" ]; do
    cnt=$base
    if [ "$s" -lt "$rem" ]; then cnt=$((cnt + 1)); fi
    if [ "$cnt" -gt 0 ] || [ "$s" -eq 0 ]; then
      ext=0
      if [ "$s" -eq 0 ]; then ext=1; fi
      submit old "$kind" "$start" "$cnt" "$ext" "$s"
      submit new "$kind" "$start" "$cnt" "$ext" "$s"
      start=$((start + cnt))
    fi
    s=$((s + 1))
  done
done

run_rc=0
for pid in $pids; do
  wait "$pid" || run_rc=1
done
pids=""

T1=$(date +%s)
ELAPSED=$((T1 - T0))

if [ "$run_rc" -ne 0 ]; then
  echo "FAIL: one or more harness workers exited non-zero" >&2
  for ef in "$WORK"/out/*/*.err; do
    if [ -s "$ef" ]; then
      echo "--- ${ef#"$WORK/out/"} ---" >&2
      cat "$ef" >&2
    fi
  done
fi

SHOW="$SHOW" MAX_BYTE_GROWTH_PCT="$MAX_BYTE_GROWTH_PCT" \
  python3 "$HERE/summarize.py" "$WORK/out" "$OLD_SPEC" "$NEW_SPEC" "$ELAPSED" "$KINDS" "$run_rc"
