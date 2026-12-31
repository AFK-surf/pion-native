#!/bin/sh
# The C tests of packages/aio under older kernels of Linux, each in a virtual machine of its own:
#
#   sh scripts/aio-kernels.sh 5.4 5.15 6.1 6.12   # or some of them
#   PION_AIO_ONLY=held PION_AIO_TEST=test_held_shares sh scripts/aio-kernels.sh 6.1   # that test alone, and all that it says
#
# What io_uring can do and how it answers changes from one kernel to the next, and so does what becomes of a program's memory behind
# a `fork`. The Linux job of ci.yml has one kernel, a new one.
#
# For Linux on x86-64 with a /dev/kvm that the caller may open. It takes qemu-system-x86_64, a busybox that needs no libraries,
# mkfs.ext4, curl, dpkg-deb and a C compiler. AIO_KERNELS_SETUP is a command that brings what is missing: it runs beside the compiler,
# which takes as long (CI). AIO_KERNELS_LIMIT is how many seconds one machine has for its tests: what still runs then is ended, and named.
set -eu

# The builds that Ubuntu makes of what kernel.org has. The newest of a line is not always the one to have here.
kernel() { # sets `version`, `build`, `sum`, and `ring`: that the tests have to find an io_uring
  ring=PION_AIO_REQUIRE_URING=1
  case $1 in
    # None that `aio` takes, which wants 5.11, so all goes by epoll. And the first write behind a `fork` copies a whole large page, so
    # that what a read brings just then may go into the one that the child has (until 5.7).
    5.4)
      version=5.4.293 build=0504293.202505020720 ring=""
      sum=b3ccd6dc43505a15846707bdfef97020c12f5d1548308d545fbce389410a31fd
      ;;
    # An old one, without rings of buffers (until 5.18): a cancel may find a request of the same name that is over, and stop there (until
    # 5.16), it stops a thread wherever that is to tell it what came (until 5.18), and nobody takes over from one that has a ring (until 6.0).
    5.15)
      version=5.15.227 build=0515227.202612011028
      sum=7d2ff8c3e72d45a60cb30a085944a0b61bdedcb3177d66173c4ebd339b75e5b8
      ;;
    # It tells what came in reverse order (6.0 to 6.4), and a direct read may lose what it read to a `fork` (until 6.4).
    6.1)
      version=6.1.197 build=0601197.202612301343
      sum=0be393345dfed9dbe4a15e0e63040622563bb22ffb9c1afa4f421e742ba644fc
      ;;
    # A receive that finds nothing names a buffer that it leaves in the ring (6.12.0 to 6.12.80, 6.13 to 6.17).
    6.12)
      version=6.12.60 build=061260.202512011257
      sum=d6a4889b5be2b18ff667f34c80194e912e68516961befbee2d830dbbdf03735f
      ;;
    *)
      echo "aio-kernels.sh: no kernel $1" >&2
      exit 2
      ;;
  esac
}
[ $# -gt 0 ] || { sed -n '4,5s/^# *//p' "$0" >&2; exit 2; }
for name in "$@"; do kernel "$name"; done
[ "$(uname -sm)" = "Linux x86_64" ] && [ -w /dev/kvm ] || { echo "aio-kernels.sh: no /dev/kvm to open here" >&2; exit 2; }

PATH=$PATH:/usr/sbin:/sbin
CC=${CC:-cc}
native=$(CDPATH= cd -- "$(dirname -- "$0")/../packages/aio/native" && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/aio-kernels.XXXXXX")
lanes=""
trap 'for one in $lanes; do kill "$one" 2>/dev/null || :; done; wait; rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

fetch() { # directory
  package=linux-image-unsigned-$version-${build%.*}-generic_$version-${build}_amd64.deb
  curl -sSfL --retry 5 --retry-all-errors --connect-timeout 10 --max-time 60 -o "$1/deb" \
    "https://kernel.ubuntu.com/mainline/v$version/amd64/$package" &&
    echo "$sum  $1/deb" | sha256sum -c --quiet - && dpkg-deb -x "$1/deb" "$1"
}
# As the o2 variant in c-suite.sh, but with the C library inside: the machines have none.
build() {
  set -- "$CC" -std=c11 -Wall -Wextra -Werror -DPION_AIO_TESTING
  "$@" -O2 -c "$native/pion_aio.c" -o "$tmp/aio.o" &
  library=$!
  "$@" -O0 -c "$native/pion_aio_test.c" -o "$tmp/test.o" && wait "$library" &&
    "$CC" -static "$tmp/aio.o" "$tmp/test.o" -lm -lpthread -o "$tmp/root/bin/aio_test"
}
await() { # what, its log, its process
  wait "$3" || { echo "aio-kernels.sh: $1 failed"; cat "$2"; exit 1; }
}

for dir in bin dev etc proc sys tmp var/tmp; do mkdir -p "$tmp/root/$dir"; done
sh -c "${AIO_KERNELS_SETUP:-:}" >"$tmp/setup.log" 2>&1 &
setup=$!
build >"$tmp/build.log" 2>&1 &
built=$!
fetched=""
for name in "$@"; do
  kernel "$name"
  mkdir "$tmp/$name"
  fetch "$tmp/$name" >"$tmp/$name/log" 2>&1 &
  fetched="$fetched $name:$!"
done
await "the compiler" "$tmp/build.log" "$built"
await "AIO_KERNELS_SETUP" "$tmp/setup.log" "$setup"
for one in $fetched; do await "the download of Linux ${one%:*}" "$tmp/${one%:*}/log" "${one#*:}"; done

cp "$(command -v busybox)" "$tmp/root/bin/busybox"
echo '127.0.0.1 localhost' >"$tmp/root/etc/hosts"
# The first program of each machine. It speaks through the second serial port: the kernel has the first one. The programs share the
# tests as in c-suite.sh, and of one that ended badly there is the last test that it began.
cat >"$tmp/root/init" <<'END'
#!/bin/busybox sh
/bin/busybox --install -s /bin
export PATH=/bin SHOW=1
exec </dev/null >/dev/ttyS1 2>&1
mount -t proc proc /proc
mount -t sysfs sys /sys
ln -s /proc/self/fd /dev/fd
ip link set lo up
ulimit -n 20000
cd /tmp
{ sleep "$LIMIT"; echo "not over after $LIMIT s"; killall aio_test; } &
if [ -n "$PION_AIO_ONLY$PION_AIO_TEST" ]; then
  aio_test 2>&1 | tee all
  grep -q '^aio: all tests passed' all && failed="" || failed=1
else
  mkdir shared
  aio_test --areas >areas 2>&1 &
  parts="areas:$!"
  for part in 1 2 3 4 5 6; do
    aio_test /tmp/shared >"$part" 2>&1 &
    parts="$parts $part:$!"
  done
  failed=""
  for part in $parts; do
    wait "${part#*:}" || { echo "part ${part%:*}: exit $?, $(grep ' ms \[' "${part%:*}" | tail -n 1)"; failed=1; }
    grep -v ' ms \[' "${part%:*}"
  done
  cat areas [1-6] >all
fi
[ -n "$failed" ] || echo "ok $(uname -r): $(grep -c ' ms \[' all) tests, $(cut -d. -f1 /proc/uptime) s$(sed -n '/^uring skipped/{s/^/, /p;q}' all)"
exec >/dev/null 2>&1
poweroff -f
END
chmod +x "$tmp/root/init"

only=""
for name in PION_AIO_ONLY PION_AIO_TEST SEED; do
  eval "value=\${$name:-}"
  [ -z "$value" ] || only="$only \"$name=$value\""
done
# Each has two processors, and so many run at once as there are pairs: with more than there are, one waits for a lock that another
# holds while that has none.
beside=$(($(nproc) / 2))
[ "$beside" -gt 0 ] || beside=1
[ "$beside" -lt $# ] || beside=$#
cores=$(($(nproc) / beside))
[ "$cores" -gt 1 ] || cores=2
limit=${AIO_KERNELS_LIMIT:-120}
machine() { # runs one until it is over. The kernels have drivers for an IDE disk in them; those for the disks that virtual machines have instead are modules.
  kernel "$1"
  at=$tmp/$1
  mkfs.ext4 -q -d "$tmp/root" "$at/disk" 1G >"$at/qemu" 2>&1 || return 0 # it is told below, as a machine that said nothing
  timeout -k 5 $((limit + 10)) qemu-system-x86_64 -accel kvm -cpu host -smp "$cores,sockets=1,cores=$cores,threads=1" -m 3G -nodefaults -display none \
    -no-reboot -kernel "$at"/boot/vmlinuz-* -drive "file=$at/disk,if=ide,format=raw,cache=unsafe" \
    -serial "file:$at/console" -serial "file:$at/said" \
    -append "console=ttyS0 loglevel=5 panic=-1 root=/dev/sda rw init=/init LIMIT=$limit $ring$only" </dev/null >"$at/qemu" 2>&1 &
  runs=$!
  rc=0
  wait "$runs" || rc=$?
  runs=""
  echo "$rc" >"$at/rc"
}
for name in "$@"; do
  : >"$tmp/$name/said"
  : >"$tmp/$name/console"
  echo nothing >"$tmp/$name/rc"
done
lane=0
while [ "$lane" -lt "$beside" ]; do
  (
    runs="" nth=0
    trap '[ -z "$runs" ] || kill "$runs" 2>/dev/null || :; exit 1' HUP INT TERM
    for name in "$@"; do
      [ $((nth % beside)) -ne "$lane" ] || machine "$name"
      nth=$((nth + 1))
    done
  ) &
  lanes="$lanes $!"
  lane=$((lane + 1))
done
for one in $lanes; do wait "$one" || :; done
lanes=""
failed=0
for name in "$@"; do
  at=$tmp/$name
  tr -d '\r' <"$at/said" >"$at/out"
  last=$(tail -n 1 "$at/out")
  [ -z "$only" ] || cat "$at/out"
  case $last in
    "ok "*) echo "ok   Linux ${last#ok }" ;;
    *)
      failed=1
      echo "FAIL Linux $name (QEMU ended with $(cat "$at/rc"))"
      cat "$at/qemu" "$at/out"
      echo "The kernel's last words:"
      tail -n 30 "$at/console"
      ;;
  esac
done
exit "$failed"
