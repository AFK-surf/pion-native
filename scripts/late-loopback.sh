#!/bin/sh
# Runs a command while whatever goes over loopback comes MS milliseconds late, each way. A test that takes it for granted that
# what was sent is there at once is red then every time, and not only now and then on a machine with too much to do: macOS
# carries it over in a thread of its own, which waits for its turn. For whoever writes such tests; CI does not run it.
#
#   sh scripts/late-loopback.sh 3 sh scripts/c-suite.sh aio
#
# Linux: only the command is slowed, in a network of its own (`unshare`; with `sudo` where the system gives none without).
# macOS: the loopback of the whole machine, with `sudo`, until the command is over.
set -eu

ms=${1:-}
case "$ms" in
  ''|0*|*[!0-9]*) echo "usage: sh scripts/late-loopback.sh <milliseconds> <command>.." >&2; exit 2 ;;
esac
shift
[ $# -gt 0 ] || { echo "which command?" >&2; exit 2; }
PATH=$PATH:/usr/sbin:/sbin
export PATH

if [ "$(uname -s)" != Darwin ]; then
  # shellcheck disable=SC2016 # for the shell in there
  slow='ip link set lo up && tc qdisc add dev lo root netem delay "$0"ms limit 100000'
  if unshare -Urn sh -c "$slow" "$ms" 2>/dev/null; then
    exec unshare -Urn sh -c "$slow"' && exec "$@"' "$ms" "$@"
  fi
  sudo modprobe sch_netem || true
  exec sudo -E env "PATH=$PATH" "HOME=$HOME" unshare -n sh -c "$slow"' && exec setpriv --reuid "$SUDO_UID" --regid "$SUDO_GID" --init-groups "$@"' "$ms" "$@"
fi

pipe=4711
rules=com.apple/pion-late-loopback # what lies below `com.apple` is asked without a change to the system's own rules
token=
back() {
  sudo pfctl -q -a "$rules" -F all 2>/dev/null || true
  [ -z "$token" ] || sudo pfctl -q -X "$token" 2>/dev/null || true
  sudo dnctl -q pipe "$pipe" delete 2>/dev/null || true
}
trap back EXIT
trap 'exit 1' HUP INT TERM
sudo dnctl -q pipe "$pipe" config delay "$ms"
echo "dummynet out quick on lo0 all pipe $pipe" | sudo pfctl -q -a "$rules" -f - 2>/dev/null
token=$(sudo pfctl -E 2>&1 | sed -n 's/^Token : //p')
took=$(ping -c 1 127.0.0.1 | sed -n 's/.*time=\([0-9]*\).*/\1/p')
[ "${took:-0}" -ge "$ms" ] || { echo "loopback is not late: a ping took ${took:-?} ms" >&2; exit 1; }
"$@"
