#!/bin/sh
# The Ubuntu packages of Linux CI jobs. Two steps in a workflow, with a cache of the .deb files between them:
#
#   sh scripts/ci-apt.sh missing [package...] # writes `packages` and `key` (the cache's) to $GITHUB_OUTPUT
#   sh scripts/ci-apt.sh install <dir> <packages>
#
# The key names the runner image and the packages, so the files kept are all that this image lacks: they are installed
# with no mirror asked. Without them (a new image, a new package), or when their checksums or what they depend on do not
# fit, the system is left as it was and they are downloaded.
# A mirror that goes silent costs one short try, not the job: apt's own timeout (30 s, and the image asks for 10
# retries) lasts longer than the job may.
# Of gcc-11 only the files are kept, in <dir>/gcc-11, and `aio_gcc11` in ci-tests.sh unpacks them. Installed, it would bring
# sanitizers of its own along, and ci-c-suite-linux.sh begins anew when the system has others than before.
set -eu

missing() {
  packages=
  need() { packages="$packages $*"; }
  if [ "$#" -gt 0 ]; then
    for package in "$@"; do
      [ "$(dpkg-query -W -f='${db:Status-Status}' "$package" 2>/dev/null)" = installed ] || need "$package"
    done
  else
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
    # aio: the headers of another C library.
    ls -d /usr/include/*-linux-musl >/dev/null 2>&1 || need musl-dev
    need gcc-11
  fi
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
  sudo nice -n -10 env DEBIAN_FRONTEND=noninteractive timeout -k 2 "$limit" "$@" || rc=$?
  echo "$(basename "$1") $2: $(($(date +%s) - began)) s, exit $rc"
  return "$rc"
}

# Only Ubuntu's own lists: the image also names other vendors', which have none of these packages.
download() {
  sources=/etc/apt/sources.list.d/ubuntu.sources
  set -- -c "$debs.conf" -q -o Acquire::http::Timeout=8 -o Acquire::https::Timeout=8 -o Acquire::Retries=1
  timed 15 apt-get update "$@" -o APT::Update::Error-Mode=any \
    -o Dir::Etc::sourcelist="$sources" -o Dir::Etc::sourceparts=- || return 1
  # shellcheck disable=SC2086 # the packages are words
  [ -z "$packages" ] || timed 30 apt-get install "$@" -y --no-install-recommends --download-only \
    -o Dir::Cache::Archives="$debs" $packages || return 1
  # shellcheck disable=SC2086 # these too
  [ -z "$gcc11" ] || (mkdir -p "$debs/gcc-11" && cd "$debs/gcc-11" && timed 20 apt-get download "$@" $gcc11) || return 1
  (cd "$debs" && sha256sum ${packages:+./*.deb} ${gcc11:+./gcc-11/*.deb} >SHA256SUMS)
}

installed() { # all of them, whole
  for package in $packages; do
    [ "$(dpkg-query -W -f='${db:Status-Status}' "$package" 2>/dev/null)" = installed ] || return 1
  done
}

# apt, not dpkg: it refuses files that do not fit together before it changes anything, where dpkg would leave half of
# them installed and every later apt-get failing. With no sources it knows only these files and asks no mirror.
# Once it was cut off it does not finish: a package that it was unpacking it neither configures nor unpacks again, and one
# that lacks only its last step is installed for it. dpkg does both, and by then the files are known to fit. The second
# time is for a dpkg that was still there. (No pty, or the one that apt started would go on alone.)
unpack() {
  [ -f "$debs/SHA256SUMS" ] || return 1
  (cd "$debs" && sha256sum --check --quiet SHA256SUMS) || return 1
  [ -n "$packages" ] || return 0
  timed 60 apt-get install -c "$debs.conf" -q -y --no-install-recommends -o Dpkg::Options::=--force-unsafe-io \
    -o Dpkg::Use-Pty=0 -o Dir::Etc::sourcelist=/dev/null -o Dir::Etc::sourceparts=- "$debs"/*.deb && return
  [ "$rc" -ge 124 ] || return 1
  for _ in 1 2; do
    timed 30 dpkg --unpack --skip-same-version --force-unsafe-io "$debs"/*.deb && timed 30 dpkg --configure -a &&
      installed && return
    sleep 1
  done
  return 1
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
  # Apt is what the image makes of it (which build of a package it takes, for example), but without what the image hangs on
  # it: to look for updates and for services to start anew took longer than the packages did, and at the lowest priority.
  for hook in DPkg::Pre-Invoke DPkg::Post-Invoke DPkg::Pre-Install-Pkgs APT::Update::Pre-Invoke APT::Update::Post-Invoke \
    APT::Update::Post-Invoke-Success; do
    echo "#clear $hook;"
  done >"$debs.conf"
  if unpack; then
    echo "installed from the cache"
    return
  fi
  rm -rf "$debs"/*.deb "$debs/gcc-11" "$debs/SHA256SUMS"
  if ! download; then
    next_mirror
    download
  fi
  unpack
  # What apt leaves beside the files (its lock, partial/) belongs to root and is not kept.
  sudo rm -rf "$debs/partial" "$debs/lock"
}

case $1 in
missing)
  shift
  missing "$@"
  ;;
install)
  debs=$2
  packages=""
  gcc11=""
  for package in $3; do
    case $package in
    gcc-11) gcc11="gcc-11 cpp-11 libgcc-11-dev" ;;
    *) packages="$packages $package" ;;
    esac
  done
  install_packages
  ;;
*)
  echo "usage: ci-apt.sh missing [package...] | install <dir> <packages>" >&2
  exit 2
  ;;
esac
