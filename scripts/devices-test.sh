#!/bin/sh
# Runs a command on a screen and a sound server of its own (Linux), for packages/ffmpeg_devices: Xvfb, and PulseAudio
# with a sink that plays to nobody, whose monitor is the microphone. Nothing of the machine's own is touched. Without
# `-noreset` the screen starts anew whenever its last client leaves, and refuses whoever comes at that moment.
#
#   [SCREEN=1280x720] sh scripts/devices-test.sh <command>..
set -eu

DIR=$(mktemp -d)
xvfb=
pulse=
clean() {
  # shellcheck disable=SC2086 # empty before it runs
  kill $xvfb $pulse 2>/dev/null || true
  wait 2>/dev/null || true
  rm -rf "$DIR"
}
trap clean EXIT

Xvfb -displayfd 3 -screen 0 "${SCREEN:-1280x720}x24" -nolisten tcp -noreset 3>"$DIR/display" >"$DIR/xvfb.log" 2>&1 &
xvfb=$!
mkdir -m 700 "$DIR/run"
export HOME="$DIR" XDG_RUNTIME_DIR="$DIR/run" DBUS_SESSION_BUS_ADDRESS="unix:path=$DIR/none"
pulseaudio -n --daemonize=no --exit-idle-time=-1 --use-pid-file=no --disable-shm=yes \
  -L "module-native-protocol-unix socket=$DIR/pulse auth-anonymous=1" \
  -L "module-null-sink sink_name=test rate=48000" >"$DIR/pulse.log" 2>&1 &
pulse=$!

tries=0
while [ ! -s "$DIR/display" ] || [ ! -S "$DIR/pulse" ]; do
  tries=$((tries + 1))
  if [ "$tries" -gt 100 ]; then
    echo "no screen or no sound server after 10 s"
    cat "$DIR/xvfb.log" "$DIR/pulse.log"
    exit 1
  fi
  sleep 0.1
done
DISPLAY=":$(cat "$DIR/display")"
export DISPLAY PULSE_SERVER="unix:$DIR/pulse"
"$@"
