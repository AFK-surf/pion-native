#!/bin/sh
# The Ubuntu packages of the Linux CI job. Two steps of ci.yml, with a cache of the .deb files between them:
#
#   sh scripts/ci-apt.sh missing             # writes `packages` and `key` (the cache's) to $GITHUB_OUTPUT
#   sh scripts/ci-apt.sh install <dir> <packages>
#
# The key names the runner image and the packages, so the files kept are all that this image lacks: they are installed
# with no mirror asked. Without them (a new image, a new package), or when their checksums or what they depend on do not
# fit, the system is left as it was and they are downloaded.
# A mirror that goes silent costs one short try, not the job: apt's own timeout (30 s, and the image asks for 10
# retries) lasts longer than the job may.
set -eu

missing() {
  packages=
  need() { packages="$packages $*"; }
  pkg-config --exists sqlite3 || need libsqlite3-dev
  pkg-config --exists libzstd || need libzstd-dev
  pkg-config --exists libavfilter libavformat libswscale libswresample ||
    need libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev
  # The options of the program, for packages/ffmpeg/OPTIONS.md.
  command -v ffmpeg >/dev/null || need ffmpeg
  # ffmpeg_devices: a screen and a sound server for scripts/devices-test.sh.
  pkg-config --exists libavdevice || need libavdevice-dev
  command -v Xvfb >/dev/null || need xvfb
  command -v pulseaudio >/dev/null || need pulseaudio
  /sbin/ldconfig -p | grep -q 'libpulse\.so\.0 ' || need libpulse0
  # gpu: runtime libraries only (loaded with dlopen), rendering on Mesa's llvmpipe.
  /sbin/ldconfig -p | grep -q 'libEGL\.so\.1 ' || need libegl1
  /sbin/ldconfig -p | grep -q 'libGLESv2\.so\.2 ' || need libgles2
  ls /usr/share/glvnd/egl_vendor.d/*mesa*.json >/dev/null 2>&1 || need libegl-mesa0
  ls /usr/lib/x86_64-linux-gnu/dri/swrast_dri.so >/dev/null 2>&1 || need libgl1-mesa-dri
  packages=${packages# }
  echo "missing: ${packages:-nothing}"
  sum=$(printf '%s' "$packages" | sha256sum | cut -c 1-16)
  {
    echo "packages=$packages"
    echo "key=apt-v1-${ImageOS:-linux}-${ImageVersion:-0}-$sum"
  } >>"$GITHUB_OUTPUT"
}

# Runs a command as root for at most $1 seconds and says how long it took. Tests run beside it, and more wait for it, so
# it goes first.
timed() {
  limit=$1
  shift
  began=$(date +%s)
  rc=0
  sudo nice -n -10 timeout -k 2 "$limit" "$@" || rc=$?
  echo "$(basename "$1") $2: $(($(date +%s) - began)) s, exit $rc"
  return "$rc"
}

# Only Ubuntu's own lists: the image also names other vendors', which have none of these packages.
download() {
  sources=/etc/apt/sources.list.d/ubuntu.sources
  set -- -q -o Acquire::http::Timeout=8 -o Acquire::https::Timeout=8 -o Acquire::Retries=1
  timed 15 apt-get update "$@" -o APT::Update::Error-Mode=any \
    -o Dir::Etc::sourcelist="$sources" -o Dir::Etc::sourceparts=- || return 1
  # shellcheck disable=SC2086 # the packages are words
  timed 30 apt-get install "$@" -y --no-install-recommends --download-only -o Dir::Cache::Archives="$debs" $packages ||
    return 1
  (cd "$debs" && sha256sum ./*.deb >SHA256SUMS)
}

# apt, not dpkg: it refuses files that do not fit together before it changes anything, where dpkg would leave half of
# them installed and every later apt-get failing. With no sources it knows only these files and asks no mirror.
unpack() {
  [ -f "$debs/SHA256SUMS" ] || return 1
  (cd "$debs" && sha256sum --check --quiet SHA256SUMS) || return 1
  timed 60 apt-get install -q -y --no-install-recommends -o Dpkg::Options::=--force-unsafe-io \
    -o Dir::Etc::sourcelist=/dev/null -o Dir::Etc::sourceparts=- "$debs"/*.deb
}

# The mirror apt asks first goes to the end of the runner's list.
next_mirror() {
  list=/etc/apt/apt-mirrors.txt
  [ -f "$list" ] && [ "$(wc -l <"$list")" -gt 1 ] || return 0
  echo "apt: trying another mirror than $(head -n 1 "$list")"
  sed -e '1h;1d;$G' "$list" | awk -F '\t' '{ print $1 "\tpriority:" NR }' >"$debs/mirrors"
  sudo cp "$debs/mirrors" "$list"
  rm "$debs/mirrors"
}

install_packages() {
  mkdir -p "$debs/partial"
  if unpack; then
    echo "installed from the cache"
    return
  fi
  rm -f "$debs"/*.deb "$debs/SHA256SUMS"
  if ! download; then
    next_mirror
    download
  fi
  unpack
  # What apt leaves beside the files (its lock, partial/) belongs to root and is not kept.
  sudo rm -rf "$debs/partial" "$debs/lock"
}

case $1 in
missing) missing ;;
install)
  debs=$2
  packages=$3
  install_packages
  ;;
*)
  echo "usage: ci-apt.sh missing | install <dir> <packages>" >&2
  exit 2
  ;;
esac
