#!/bin/sh
# Checks FFmpeg in the browser (packages/ffmpeg/web) at one commit, of which CI does but a small part: builds the engine, runs
# its tests in Chrome, on a Mac also makes a few films in WebKit, and ends in one line for the pull request.
#
#   sh scripts/web-check.sh [commit]     HEAD without one; what is not committed is not in it
#
# Needs git, curl, Python 3.10, make, Node.js 22.15, ffmpeg, ffprobe and Chrome (CHROME names it). The first run builds emscripten
# and FFmpeg's libraries into WEB_CHECK_CACHE (~/.cache/pion-native-web), some minutes; later ones only link, until build.sh or
# a patch changes. Any number may run at once. LOGS=<dir> keeps what the tests wrote.
set -eu

BEGAN=$(date +%s)
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(git -C "$HERE" rev-parse --show-toplevel)
COMMIT=$(git -C "$ROOT" rev-parse --verify --quiet "${1:-HEAD}^{commit}") || { echo "no such commit: $1" >&2; exit 2; }
SHORT=$(printf '%.8s' "$COMMIT")
CACHE=${WEB_CHECK_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/pion-native-web}
if [ -z "${CHROME:-}" ]; then
  CHROME=google-chrome
  if [ "$(uname -s)" = Darwin ]; then CHROME='/Applications/Google Chrome.app/Contents/MacOS/Google Chrome'; fi
fi
export CHROME
for tool in curl python3 make node ffmpeg ffprobe "$CHROME"; do
  command -v "$tool" >/dev/null || { echo "web-check needs $tool" >&2; exit 2; }
done
node -e 'process.exit(require("node:module").registerHooks ? 0 : 1)' || { echo "web-check needs Node.js 22.15 or later" >&2; exit 2; }
python3 -c 'import sys; sys.exit(sys.version_info < (3, 10))' || { echo "web-check needs a python3 of 3.10 or later first in PATH, for emscripten" >&2; exit 2; }
if [ $# -eq 0 ] && [ -n "$(git -C "$ROOT" status --porcelain -- packages/ffmpeg)" ]; then
  echo "packages/ffmpeg has changes that are not committed: they are not checked"
fi

mkdir -p "$CACHE"
CACHE=$(cd "$CACHE" && pwd)
RUN=$(mktemp -d "$CACHE/run-XXXXXX")
JOB=
leave() {
  if [ -n "$JOB" ]; then launchctl bootout "$JOB" 2>/dev/null || true; fi
  if [ -n "${LOGS:-}" ]; then mkdir -p "$LOGS" && find "$RUN" -maxdepth 1 \( -name '*.log' -o -name '*.ndjson' \) -exec cp {} "$LOGS" \;; fi
  rm -rf "$RUN"
}
trap leave EXIT
trap 'exit 130' INT TERM
mkdir "$RUN/tree" "$RUN/build"
git -C "$ROOT" archive "$COMMIT" packages/ffmpeg | tar xf - -C "$RUN/tree"
WEB=$RUN/tree/packages/ffmpeg/web

red() { # red <what> <log>
  tail -n 40 "$2"
  echo "web-check $SHORT: $1: RED in $(($(date +%s) - BEGAN)) s"
  exit 1
}

# keep <directory> <name>: puts it into the cache, unless another run was faster. Only what is complete has its name there. Not
# with `mv`, which would put it into the directory of the faster one.
keep() {
  python3 -c 'import os, sys; os.rename(*sys.argv[1:])' "$1" "$CACHE/$2" 2>/dev/null || [ -e "$CACHE/$2" ]
}

# The compiler goes by its version and the libraries by all that goes into them: build.sh without its `link`, and the patches.
# What build.sh would take from the environment is as in the engine that is published.
export VARIANT=simd
unset DIST_DIR
version() { sed -n "s/^$1=//p" "$WEB/build.sh"; }
EMSDK=emsdk-$(version EMSDK_VERSION)-$(uname -sm | tr " " -)
FFMPEG=ffmpeg-$(version FFMPEG_VERSION)
KEY=$( (sed '/^link() {/,/^}/d' "$WEB/build.sh"; cat "$WEB"/patches/*.patch 2>/dev/null; uname -sm) |
  python3 -c 'import hashlib,sys; print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest()[:16])')
LIBS=libs-$KEY
# Else emscripten empties the libraries it built for itself each time, since each run has another path to it, and under the
# feet of a run beside it.
export EMCC_SKIP_SANITY_CHECK=1
if [ ! -e "$CACHE/$EMSDK" ]; then
  echo "getting $EMSDK, once"
  BUILD_DIR=$RUN/new sh "$WEB/build.sh" toolchain >"$RUN/toolchain.log" 2>&1 || red "no compiler" "$RUN/toolchain.log"
  keep "$RUN/new/emsdk" "$EMSDK"
fi
ln -s "$CACHE/$EMSDK" "$RUN/build/emsdk"
if [ ! -e "$CACHE/$LIBS" ]; then
  echo "building the libraries of $FFMPEG, once"
  mkdir -p "$RUN/libs"
  ln -s "$CACHE/$EMSDK" "$RUN/libs/emsdk"
  BUILD_DIR=$RUN/libs sh "$WEB/build.sh" libs >"$RUN/libs.log" 2>&1 || red "FFmpeg does not build" "$RUN/libs.log"
  rm -rf "$RUN/libs/dl"
  keep "$RUN/libs" "$LIBS"
fi
ln -s "$CACHE/$LIBS/$FFMPEG" "$RUN/build/$FFMPEG"
ln -s "$CACHE/$LIBS/simd" "$RUN/build/simd"

# The link has a directory of its own in each run, so that two at once do not mix.
echo "linking $(git -C "$ROOT" log -1 --format='%h %s' "$COMMIT")"
BUILD_DIR=$RUN/build sh "$WEB/build.sh" link >"$RUN/link.log" 2>&1 || red "the engine does not build" "$RUN/link.log"
echo "built after $(($(date +%s) - BEGAN)) s"
set -- "$HERE/web-check/run.mjs" "$SHORT" "$BEGAN" "$WEB" "$RUN"

# On a Mac what a background service started, as most agents are, has a Chrome whose timers come up to 50 ms late however idle the
# machine is. Then playing leaves out pictures, and the tests of it are red. A job of the person's session that says it is
# interactive has none of that.
if [ "$(uname -s)" = Darwin ]; then
  JOB=gui/$(id -u)/com.github.pion-native.$(basename "$RUN")
  python3 -c 'import os, plistlib, sys
path, run, *command = sys.argv[1:]
plistlib.dump({
    "Label": path, "ProcessType": "Interactive", "RunAtLoad": True, "WorkingDirectory": run,
    "EnvironmentVariables": {name: os.environ[name] for name in ("PATH", "HOME", "TMPDIR", "CHROME") if name in os.environ},
    "StandardOutPath": run + "/run.log", "StandardErrorPath": run + "/run.log",
    "ProgramArguments": ["/bin/sh", "-c", "\"$@\"; echo $? >status.new; mv status.new status", "sh", *command],
}, sys.stdout.buffer)' "${JOB##*/}" "$RUN" "$(command -v node)" "$@" >"$RUN/job.plist"
  if launchctl bootstrap "${JOB%/*}" "$RUN/job.plist" 2>/dev/null; then
    # One that was killed leaves no status, and launchctl still knows it. It does not run yet in its first moment either.
    idle=0
    while [ ! -e "$RUN/status" ] && [ $idle -lt 5 ]; do
      sleep 1
      if launchctl print "$JOB" 2>/dev/null | grep -q '^	state = running'; then idle=0; else idle=$((idle + 1)); fi
    done
    cat "$RUN/run.log" 2>/dev/null || true
    [ -e "$RUN/status" ] || echo "somebody else ended the tests"
    exit "$(cat "$RUN/status" 2>/dev/null || echo 1)"
  fi
  echo "nobody is logged in on this Mac: tests of playing may be red because its timers are late"
fi
node "$@"
