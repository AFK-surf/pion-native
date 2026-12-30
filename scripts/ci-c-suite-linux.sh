#!/bin/sh
# Linux CI wrapper around scripts/c-suite.sh (leaves scripts/c-suite.sh untouched so macOS caches
# stay warm and Linux-only wave scheduling cannot regress other platforms).
#
#   sh scripts/ci-c-suite-linux.sh <packages.rc>
#
# Starts zero-apt packages (WAVE1) immediately while system packages are being installed, staging
# their C_SUITE_PASSED records and C_SUITE_UDP_DONE marker inside a private work directory. Once
# <packages.rc> appears with exit code 0, it re-snapshots the shared C / sanitizer runtime:
# - If the snapshot is unchanged, WAVE2 starts immediately in parallel, WAVE1's C_SUITE_UDP_DONE
#   marker is published atomically, and WAVE1's new pass records are synced atomically into
#   C_SUITE_PASSED.
# - If either snapshot fails or they differ, WAVE1's staged outputs are discarded and the full
#   scripts/c-suite.sh suite runs cleanly (with caching disabled if env.after failed).
set -eu

if [ $# -ne 1 ] || [ -z "$1" ]; then
  echo "usage: sh scripts/ci-c-suite-linux.sh <packages.rc>" >&2
  exit 2
fi
PACKAGES_RC=$1

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
CC=${CC:-cc}
C_SUITE_SCRIPT="$ROOT/scripts/c-suite.sh"
REAL_DPKG_QUERY=$(command -v dpkg-query 2>/dev/null || true)
ORIG_PASSED=${C_SUITE_PASSED:-}
ORIG_PASSED=${ORIG_PASSED%/}
ORIG_UDP_DONE=${C_SUITE_UDP_DONE:-}
EXCLUDE_PKGS=${CI_C_SUITE_EXCLUDE:-}
case "$EXCLUDE_PKGS" in
  *[!a-zA-Z0-9_\ ]*)
    echo "ci-c-suite-linux: invalid CI_C_SUITE_EXCLUDE: $EXCLUDE_PKGS" >&2
    exit 2
    ;;
esac

if [ ! -f "$C_SUITE_SCRIPT" ]; then
  echo "ci-c-suite-linux: missing $C_SUITE_SCRIPT" >&2
  exit 2
fi

# Parse ALL_PKGS directly from scripts/c-suite.sh so any newly added package runs automatically.
ALL_PKGS=$(awk '
  /^ALL_PKGS="[^"]*"$/ {
    s = $0
    sub(/^ALL_PKGS="/, "", s)
    sub(/"$/, "", s)
    print s
    found++
  }
  END { if (found != 1) exit 1 }
' "$C_SUITE_SCRIPT") || {
  echo "ci-c-suite-linux: failed to parse ALL_PKGS from $C_SUITE_SCRIPT" >&2
  exit 2
}
case "$ALL_PKGS" in
  ''|*[!a-zA-Z0-9_\ ]*)
    echo "ci-c-suite-linux: invalid ALL_PKGS: $ALL_PKGS" >&2
    exit 2
    ;;
esac

if [ -n "$EXCLUDE_PKGS" ]; then
  FILTERED_PKGS=""
  for pkg in $ALL_PKGS; do
    case " $EXCLUDE_PKGS " in
      *" $pkg "*) ;;
      *) FILTERED_PKGS="$FILTERED_PKGS $pkg" ;;
    esac
  done
  ALL_PKGS=${FILTERED_PKGS# }
  [ -n "$ALL_PKGS" ] || exit 0
fi

# Zero-apt, pure-libc candidates with zero pkg_env dpkg_vers/pkg-config dependencies.
# (opus, keyring and sysproxy stay in WAVE2 alongside sqlite, zstd, audio_*, gpu and ffmpeg.)
EARLY_CANDIDATES="aio udp tcp netwatch fs_ops win_ops whisper audio_stems"
WAVE1=""
for cand in $EARLY_CANDIDATES; do
  case " $ALL_PKGS " in
    *" $cand "*)
      case " $WAVE1 " in
        *" $cand "*) ;;
        *) WAVE1="$WAVE1 $cand" ;;
      esac
      ;;
  esac
done
WAVE1=${WAVE1# }

WAVE2=""
for pkg in $ALL_PKGS; do
  case " $WAVE1 " in
    *" $pkg "*) ;;
    *) WAVE2="$WAVE2 $pkg" ;;
  esac
done
WAVE2=${WAVE2# }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/ci-c-suite-linux.XXXXXX")
mkdir -p "$WORK/t1" "$WORK/t2" "$WORK/tf"
WORK_BASE=${WORK##*/}
W1_TAG="w1-$$-$WORK_BASE"
W2_TAG="w2-$$-$WORK_BASE"
FULL_TAG="full-$$-$WORK_BASE"
w1_pid=""
w2_pid=""
full_pid=""
udp_in_w1=0
case " $WAVE1 " in *" udp "*) udp_in_w1=1 ;; esac
w1_udp_done=""
if [ -n "$ORIG_UDP_DONE" ] && [ "$udp_in_w1" = 1 ]; then
  w1_udp_done="$WORK/w1-udp.done"
fi
w2_udp_done=""
if [ "$udp_in_w1" != 1 ]; then
  w2_udp_done="$ORIG_UDP_DONE"
fi

# Zero-fork liveness check that treats Linux zombies (Z/X) as exited.
pid_alive() { # pid
  case "${1:-}" in ''|*[!0-9]*|0*) return 1 ;; esac
  kill -0 "$1" 2>/dev/null || return 1
  if [ -r "/proc/$1/stat" ]; then
    IFS= read -r pstat <"/proc/$1/stat" 2>/dev/null || return 1
    rest=${pstat##*) }
    case "$rest" in Z*|X*|'') return 1 ;; esac
  fi
  return 0
}

# Immutable process start time (field 22 of /proc/<pid>/stat, field 20 after ") ") to guard against PID reuse.
pid_start() { # pid
  case "${1:-}" in ''|*[!0-9]*|0*) return 1 ;; esac
  [ -r "/proc/$1/stat" ] || return 1
  IFS= read -r ps_line <"/proc/$1/stat" 2>/dev/null || return 1
  ps_rest=${ps_line##*) }
  # stat fields after "(comm) ": state(1) ppid(2) ... starttime(20)
  set -- $ps_rest
  [ "$#" -ge 20 ] || return 1
  shift 19
  case "$1" in ''|*[!0-9]*) return 1 ;; esac
  printf '%s\n' "$1"
}

# Signal strictly positive PIDs (> 1 and != $$); never pkill/killall or pid <= 0.
signal_pid() { # sig pid
  sp_sig=$1
  sp_pid=$2
  case "$sp_pid" in ''|*[!0-9]*|0*) return 0 ;; esac
  [ "$sp_pid" -gt 1 ] || return 0
  [ "$sp_pid" -ne "$$" ] || return 0
  kill "-$sp_sig" "$sp_pid" 2>/dev/null || true
}

# Find all live PIDs belonging to a wave via its unique environ tag (catches PPID=1 orphans)
# merged with the PPID descendant tree rooted at root_pid and every live tagged PID (catches
# children that cleared environ even after root_pid has been killed or cleared).
wave_pids() { # root_pid tag
  wp_root=${1:-}
  wp_tag=${2:-}
  [ -n "$wp_root$wp_tag" ] || return 0
  wp_env_pids=""
  if [ -n "$wp_tag" ]; then
    wp_env=$(grep -l -z -F -x "CI_C_SUITE_WAVE_TAG=$wp_tag" /proc/[0-9]*/environ 2>/dev/null || true)
    for wp_f in $wp_env; do
      wp_p=${wp_f#/proc/}
      wp_p=${wp_p%/environ}
      case "$wp_p" in ''|*[!0-9]*|0*) continue ;; esac
      [ "$wp_p" -gt 1 ] || continue
      [ "$wp_p" -ne "$$" ] || continue
      if pid_alive "$wp_p"; then
        wp_env_pids="$wp_env_pids $wp_p"
      fi
    done
  fi
  wp_seeds=""
  if [ -n "$wp_root" ]; then
    case "$wp_root" in ''|*[!0-9]*|0*) ;; *)
      if [ "$wp_root" -gt 1 ] && [ "$wp_root" -ne "$$" ] && pid_alive "$wp_root"; then
        wp_seeds="$wp_root"
      fi
      ;;
    esac
  fi
  if [ -n "$wp_env_pids" ]; then
    wp_seeds="${wp_seeds:+$wp_seeds }${wp_env_pids# }"
  fi
  wp_raw="$wp_env_pids"
  if [ -n "$wp_seeds" ]; then
    wp_ps=$(ps -eo pid=,ppid= 2>/dev/null || true)
    if [ -n "$wp_ps" ]; then
      wp_tree=$(printf '%s\n' "$wp_ps" | awk -v roots="$wp_seeds" '
        { pid=$1; ppid=$2; children[ppid] = children[ppid] " " pid }
        END {
          nr = split(roots, rarr, " ")
          head = 1; tail = 0
          for (i = 1; i <= nr; i++) {
            r = rarr[i]
            if (r != "" && !(r in seen)) {
              seen[r] = 1
              q[++tail] = r
            }
          }
          while (head <= tail) {
            cur = q[head++]
            n = split(children[cur], arr, " ")
            for (i = 1; i <= n; i++) {
              c = arr[i]
              if (c != "" && !(c in seen)) {
                seen[c] = 1
                q[++tail] = c
                print c
              }
            }
          }
        }
      ' 2>/dev/null || true)
      wp_raw="$wp_raw $wp_tree"
    fi
  fi
  wp_seen=" "
  for wp_p in $wp_raw; do
    case "$wp_p" in ''|*[!0-9]*|0*) continue ;; esac
    [ "$wp_p" -gt 1 ] || continue
    [ "$wp_p" -ne "$$" ] || continue
    case "$wp_seen" in *" $wp_p "*) continue ;; esac
    if pid_alive "$wp_p"; then
      wp_seen="$wp_seen$wp_p "
      printf '%s\n' "$wp_p"
    fi
  done
}

# Byte-offset incremental log flush so partial output is emitted immediately and never duplicated.
flush_log() { # log_file offset_file
  fl_log=$1
  fl_off_file=$2
  [ -f "$fl_log" ] || return 0
  fl_shown=0
  if [ -f "$fl_off_file" ]; then
    IFS= read -r fl_shown <"$fl_off_file" 2>/dev/null || fl_shown=0
    case "$fl_shown" in ''|*[!0-9]*) fl_shown=0 ;; esac
  fi
  fl_size=$(wc -c <"$fl_log" 2>/dev/null || echo 0)
  fl_size=$((fl_size))
  if [ "$fl_size" -gt "$fl_shown" ]; then
    fl_delta=$((fl_size - fl_shown))
    if tail -c "+$((fl_shown + 1))" "$fl_log" | head -c "$fl_delta"; then
      printf '%s\n' "$fl_size" >"$fl_off_file"
    fi
  fi
}

# Terminate a wave's full process tree with bounded wait and immediate incremental log flushing.
# Tracks non-root descendants by pid:starttime before signalling root so even untagged children
# that ignore TERM after reparenting to PID 1 are safely reaped without risking PID reuse.
stop_wave() { # root_pid tag log_file offset_file
  sw_root=$1
  sw_tag=$2
  sw_log=$3
  sw_off=$4
  sw_tracked=" "
  sw_termed_desc=" "

  track_desc() { # pid
    td_p=$1
    [ -n "$td_p" ] || return 0
    [ "$td_p" != "$sw_root" ] || return 0
    td_st=$(pid_start "$td_p" 2>/dev/null || true)
    [ -n "$td_st" ] || return 0
    td_entry="$td_p:$td_st"
    case "$sw_tracked" in
      *" $td_entry "*) ;;
      *) sw_tracked="$sw_tracked$td_entry " ;;
    esac
  }

  flush_log "$sw_log" "$sw_off"

  # Snapshot all live non-root descendants before signalling root (captures untagged children).
  for sw_p in $(wave_pids "$sw_root" "$sw_tag"); do
    track_desc "$sw_p"
  done

  if [ -n "$sw_root" ] && pid_alive "$sw_root"; then
    signal_pid TERM "$sw_root"
  fi
  for sw_e in $sw_tracked; do
    sw_p=${sw_e%%:*}
    sw_st=${sw_e#*:}
    if pid_alive "$sw_p" && [ "$(pid_start "$sw_p" 2>/dev/null || true)" = "$sw_st" ]; then
      signal_pid TERM "$sw_p"
      sw_termed_desc="$sw_termed_desc$sw_e "
    fi
  done

  sw_i=0
  while [ "$sw_i" -lt 15 ]; do
    sw_root_alive=0
    if [ -n "$sw_root" ] && pid_alive "$sw_root"; then
      sw_root_alive=1
    fi
    for sw_p in $(wave_pids "$sw_root" "$sw_tag"); do
      track_desc "$sw_p"
    done
    sw_desc_alive=0
    for sw_e in $sw_tracked; do
      sw_p=${sw_e%%:*}
      sw_st=${sw_e#*:}
      if pid_alive "$sw_p" && [ "$(pid_start "$sw_p" 2>/dev/null || true)" = "$sw_st" ]; then
        sw_desc_alive=1
        case "$sw_termed_desc" in *" $sw_e "*) ;; *)
          signal_pid TERM "$sw_p"
          sw_termed_desc="$sw_termed_desc$sw_e "
          ;;
        esac
      fi
    done
    flush_log "$sw_log" "$sw_off"
    if [ "$sw_root_alive" = 0 ] && [ "$sw_desc_alive" = 0 ]; then
      break
    fi
    sleep 0.1
    sw_i=$((sw_i + 1))
  done

  # Escalate stubborn non-root descendants first so c-suite.sh's EXIT trap can clean its WORK dir.
  for sw_p in $(wave_pids "$sw_root" "$sw_tag"); do
    track_desc "$sw_p"
  done
  for sw_e in $sw_tracked; do
    sw_p=${sw_e%%:*}
    sw_st=${sw_e#*:}
    if pid_alive "$sw_p" && [ "$(pid_start "$sw_p" 2>/dev/null || true)" = "$sw_st" ]; then
      signal_pid KILL "$sw_p"
    fi
  done

  sw_j=0
  while [ "$sw_j" -lt 5 ]; do
    if [ -z "$sw_root" ] || ! pid_alive "$sw_root"; then
      break
    fi
    sleep 0.1
    sw_j=$((sw_j + 1))
  done

  if [ -n "$sw_root" ] && pid_alive "$sw_root"; then
    signal_pid KILL "$sw_root"
  fi
  if [ -n "$sw_root" ]; then
    wait "$sw_root" 2>/dev/null || true
  fi
  for sw_p in $(wave_pids "$sw_root" "$sw_tag"); do
    track_desc "$sw_p"
  done
  for sw_e in $sw_tracked; do
    sw_p=${sw_e%%:*}
    sw_st=${sw_e#*:}
    if pid_alive "$sw_p" && [ "$(pid_start "$sw_p" 2>/dev/null || true)" = "$sw_st" ]; then
      signal_pid KILL "$sw_p"
    fi
  done
  flush_log "$sw_log" "$sw_off"
}

cleanup() {
  trap '' HUP INT TERM
  if [ -n "$w1_pid" ]; then
    stop_wave "$w1_pid" "$W1_TAG" "$WORK/w1.log" "$WORK/w1.off"
    w1_pid=""
  elif [ -n "$(wave_pids "" "$W1_TAG")" ]; then
    stop_wave "" "$W1_TAG" "$WORK/w1.log" "$WORK/w1.off"
  else
    flush_log "$WORK/w1.log" "$WORK/w1.off"
  fi
  if [ -n "$w2_pid" ]; then
    stop_wave "$w2_pid" "$W2_TAG" "$WORK/w2.log" "$WORK/w2.off"
    w2_pid=""
  elif [ -n "$(wave_pids "" "$W2_TAG")" ]; then
    stop_wave "" "$W2_TAG" "$WORK/w2.log" "$WORK/w2.off"
  else
    flush_log "$WORK/w2.log" "$WORK/w2.off"
  fi
  if [ -n "$full_pid" ]; then
    stop_wave "$full_pid" "$FULL_TAG" "$WORK/full.log" "$WORK/full.off"
    full_pid=""
  elif [ -n "$(wave_pids "" "$FULL_TAG")" ]; then
    stop_wave "" "$FULL_TAG" "$WORK/full.log" "$WORK/full.off"
  else
    flush_log "$WORK/full.log" "$WORK/full.off"
  fi
  rm -rf "$WORK"
}
trap 'cleanup' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Fail-closed shared runtime snapshot matching scripts/c-suite.sh suite_env() on Linux.
# When optional dpkg_ii_out is provided, writes sorted "ii\t<pkg>\t<ver>" lines for Wave 1's shim.
shared_env_snap() { # out_file [dpkg_ii_out]
  out_file=$1
  dpkg_ii_out=${2:-}
  command -v dpkg-query >/dev/null 2>&1 || return 1
  s_uname=$(mktemp "$WORK/snap.XXXXXX") || return 1
  s_cc=$(mktemp "$WORK/snap.XXXXXX") || { rm -f "$s_uname"; return 1; }
  s_dq_out=$(mktemp "$WORK/snap.XXXXXX") || { rm -f "$s_uname" "$s_cc"; return 1; }
  s_dq_err=$(mktemp "$WORK/snap.XXXXXX") || { rm -f "$s_uname" "$s_cc" "$s_dq_out"; return 1; }
  s_dq_ii=$(mktemp "$WORK/snap.XXXXXX") || { rm -f "$s_uname" "$s_cc" "$s_dq_out" "$s_dq_err"; return 1; }
  s_dq_sorted=$(mktemp "$WORK/snap.XXXXXX") || { rm -f "$s_uname" "$s_cc" "$s_dq_out" "$s_dq_err" "$s_dq_ii"; return 1; }
  s_rc=0

  uname -srm >"$s_uname" || s_rc=1
  if [ "$s_rc" = 0 ]; then
    # shellcheck disable=SC2086 # match c-suite.sh suite_env
    $CC --version >"$s_cc" 2>/dev/null || s_rc=1
  fi
  if [ "$s_rc" = 0 ]; then
    dq_rc=0
    LC_ALL=C dpkg-query -W -f='${db:Status-Abbrev}\t${Package}\t${Version}\n' \
      libc6 libc6-dev linux-libc-dev 'libgcc-s*' 'libstdc++*' 'libasan*' 'libtsan*' 'libubsan*' 'libclang-rt*' \
      >"$s_dq_out" 2>"$s_dq_err" || dq_rc=$?
    if [ "$dq_rc" -eq 0 ]; then
      :
    elif [ "$dq_rc" -eq 1 ]; then
      # Optional packages may be absent: allow rc=1 only when every non-empty stderr line reports no package found.
      if ! awk '
        {
          sub(/\r$/, "")
          if ($0 == "") next
          seen++
          if ($0 !~ /^dpkg-query: no packages found matching /) exit 1
        }
        END { if (seen == 0) exit 1 }
      ' "$s_dq_err"; then
        s_rc=1
      fi
    else
      s_rc=1
    fi
  fi
  if [ "$s_rc" = 0 ]; then
    # Refuse transitional / half-installed / unconfigured states (allow only ii/rc/un/pn); require libc6 == ii.
    if ! awk -F '\t' '
      {
        if (NF < 3) exit 1
        st = $1
        sub(/ +$/, "", st)
        if (st != "ii" && st != "rc" && st != "un" && st != "pn") exit 1
        if (st == "ii") {
          if ($2 == "libc6" && $3 != "") libc6_ok = 1
          print $2 "\t" $3
        }
      }
      END { if (!libc6_ok) exit 1 }
    ' "$s_dq_out" >"$s_dq_ii"; then
      s_rc=1
    fi
  fi
  if [ "$s_rc" = 0 ]; then
    LC_ALL=C sort "$s_dq_ii" >"$s_dq_sorted" || s_rc=1
  fi
  if [ "$s_rc" = 0 ] && [ -n "$dpkg_ii_out" ]; then
    awk '{ print "ii\t" $0 }' "$s_dq_sorted" >"$dpkg_ii_out" || s_rc=1
  fi
  if [ "$s_rc" = 0 ]; then
    cat "$s_uname" "$s_cc" "$s_dq_sorted" >"$out_file" || s_rc=1
  fi
  rm -f "$s_uname" "$s_cc" "$s_dq_out" "$s_dq_err" "$s_dq_ii" "$s_dq_sorted"
  return "$s_rc"
}

publish_udp_done() {
  [ -n "$ORIG_UDP_DONE" ] || return 0
  [ -n "$w1_udp_done" ] || return 0
  [ -e "$w1_udp_done" ] || return 0
  [ ! -e "$WORK/udp-published" ] || return 0
  udp_dir=$(dirname -- "$ORIG_UDP_DONE")
  mkdir -p "$udp_dir"
  udp_tmp=$(mktemp "$udp_dir/.c-suite-udp.done.XXXXXX") || return 1
  if mv -f "$udp_tmp" "$ORIG_UDP_DONE"; then
    : >"$WORK/udp-published"
  else
    rm -f "$udp_tmp"
    return 1
  fi
}

# Publishes each record that Wave 1 made itself, once. Never one it was given, which Wave 2 may have pruned as expired.
# This looks at hundreds of them five times a second, so it starts no process for those it leaves alone.
sync_passed() {
  [ -n "$ORIG_PASSED" ] || return 0
  for f in "$WORK/w1-passed"/*; do
    # shellcheck disable=SC3013 # dash has it
    [ "$f" -nt "$WORK/w1-given" ] || continue
    base=${f##*/}
    [ ! -e "$WORK/w1-synced/$base" ] || continue
    mkdir -p "$ORIG_PASSED"
    tmp_rec=$(mktemp "${ORIG_PASSED}.XXXXXX") || return 1
    if cp "$f" "$tmp_rec" && mv -f "$tmp_rec" "$ORIG_PASSED/$base"; then
      : >"$WORK/w1-synced/$base"
    else
      rm -f "$tmp_rec"
      return 1
    fi
  done
}

run_full() { # cache_dir udp_done
  full_passed=$1
  full_udp_done=$2
  # shellcheck disable=SC2086 # word-split validated package names
  TMPDIR="$WORK/tf" CI_C_SUITE_WAVE_TAG="$FULL_TAG" C_SUITE_PASSED="$full_passed" C_SUITE_UDP_DONE="$full_udp_done" \
    sh "$C_SUITE_SCRIPT" $ALL_PKGS >"$WORK/full.log" 2>&1 &
  full_pid=$!
  full_rc=0
  wait "$full_pid" || full_rc=$?
  full_pid=""
  if [ "$full_rc" -ne 0 ] || [ -n "$(wave_pids "" "$FULL_TAG")" ]; then
    stop_wave "" "$FULL_TAG" "$WORK/full.log" "$WORK/full.off"
  fi
  flush_log "$WORK/full.log" "$WORK/full.off"
  return "$full_rc"
}

before_ok=0
if [ -n "$WAVE1" ] && shared_env_snap "$WORK/env.before" "$WORK/env.before.dpkg"; then
  before_ok=1
  # Lock Wave 1's shared runtime dpkg-query call to the validated env.before snapshot so concurrent
  # apt activity cannot cause c-suite.sh's own dpkg_vers pipeline to swallow an rc=2 failure.
  mkdir -p "$WORK/w1-bin"
  cat >"$WORK/w1-bin/dpkg-query" <<'EOF'
#!/bin/sh
is_shared_query() {
  [ "$#" -eq 11 ] && [ "$1" = "-W" ] && [ "$2" = '-f=${db:Status-Abbrev}\t${Package}\t${Version}\n' ] || return 1
  shift 2
  [ "$1" = "libc6" ] && [ "$2" = "libc6-dev" ] && [ "$3" = "linux-libc-dev" ] \
    && [ "$4" = 'libgcc-s*' ] && [ "$5" = 'libstdc++*' ] && [ "$6" = 'libasan*' ] \
    && [ "$7" = 'libtsan*' ] && [ "$8" = 'libubsan*' ] && [ "$9" = 'libclang-rt*' ]
}
if is_shared_query "$@"; then
  exec cat "$CI_W1_DPKG_SNAP"
fi
if [ -n "${CI_REAL_DPKG_QUERY:-}" ]; then
  exec "$CI_REAL_DPKG_QUERY" "$@"
fi
exit 127
EOF
  chmod +x "$WORK/w1-bin/dpkg-query"
  w1_passed=""
  if [ -n "$ORIG_PASSED" ]; then
    w1_passed="$WORK/w1-passed"
    mkdir -p "$w1_passed" "$WORK/w1-synced"
    if [ -d "$ORIG_PASSED" ]; then
      cp -R "$ORIG_PASSED/." "$w1_passed/"
    fi
    : >"$WORK/w1-given" # what Wave 1 records itself is newer
  fi
  # shellcheck disable=SC2086 # word-split validated package names
  TMPDIR="$WORK/t1" CI_C_SUITE_WAVE_TAG="$W1_TAG" PATH="$WORK/w1-bin:$PATH" \
    CI_W1_DPKG_SNAP="$WORK/env.before.dpkg" CI_REAL_DPKG_QUERY="$REAL_DPKG_QUERY" \
    C_SUITE_PASSED="$w1_passed" C_SUITE_UDP_DONE="$w1_udp_done" \
    sh "$C_SUITE_SCRIPT" $WAVE1 >"$WORK/w1.log" 2>&1 &
  w1_pid=$!
elif [ -n "$WAVE1" ]; then
  rm -f "$WORK/env.before.dpkg"
  echo "ci-c-suite-linux: env.before probe failed; waiting for packages.rc before running C suites"
fi

while [ ! -e "$PACKAGES_RC" ]; do
  sleep 0.2
done
pkg_rc=$(cat "$PACKAGES_RC" 2>/dev/null || echo 1)
case "$pkg_rc" in
  0) ;;
  *)
    if [ -n "$w1_pid" ]; then
      stop_wave "$w1_pid" "$W1_TAG" "$WORK/w1.log" "$WORK/w1.off"
      w1_pid=""
    else
      flush_log "$WORK/w1.log" "$WORK/w1.off"
    fi
    echo "ci-c-suite-linux: system packages install exited with $pkg_rc" >&2
    case "$pkg_rc" in
      ''|*[!0-9]*|0*|????*) exit 1 ;;
      *)
        if [ "$pkg_rc" -gt 255 ]; then exit 1; fi
        exit "$pkg_rc"
        ;;
    esac
    ;;
esac

after_ok=0
if shared_env_snap "$WORK/env.after"; then
  after_ok=1
fi

if [ "$before_ok" = 1 ] && [ "$after_ok" = 1 ] && cmp -s "$WORK/env.before" "$WORK/env.after"; then
  if [ -n "$WAVE2" ]; then
    # shellcheck disable=SC2086 # word-split validated package names
    TMPDIR="$WORK/t2" CI_C_SUITE_WAVE_TAG="$W2_TAG" C_SUITE_PASSED="$ORIG_PASSED" C_SUITE_UDP_DONE="$w2_udp_done" \
      sh "$C_SUITE_SCRIPT" $WAVE2 >"$WORK/w2.log" 2>&1 &
    w2_pid=$!
  fi
  while pid_alive "$w1_pid"; do
    publish_udp_done || true
    sync_passed || true
    flush_log "$WORK/w1.log" "$WORK/w1.off"
    sleep 0.2
  done
  w1_rc=0
  wait "$w1_pid" || w1_rc=$?
  w1_pid=""
  if [ "$w1_rc" -ne 0 ] || [ -n "$(wave_pids "" "$W1_TAG")" ]; then
    stop_wave "" "$W1_TAG" "$WORK/w1.log" "$WORK/w1.off"
  fi
  publish_udp_done || true
  sync_passed || echo "ci-c-suite-linux: warning: failed to sync w1-passed" >&2
  flush_log "$WORK/w1.log" "$WORK/w1.off"

  w2_rc=0
  if [ -n "$w2_pid" ]; then
    wait "$w2_pid" || w2_rc=$?
    w2_pid=""
    if [ "$w2_rc" -ne 0 ] || [ -n "$(wave_pids "" "$W2_TAG")" ]; then
      stop_wave "" "$W2_TAG" "$WORK/w2.log" "$WORK/w2.off"
    fi
    flush_log "$WORK/w2.log" "$WORK/w2.off"
  fi
  if [ "$w1_rc" -ne 0 ] || [ "$w2_rc" -ne 0 ]; then
    exit 1
  fi
  exit 0
fi

# Fail-closed fallback: discard Wave 1 staged records and UDP marker, then run the full suite once.
if [ -n "$w1_pid" ]; then
  stop_wave "$w1_pid" "$W1_TAG" "$WORK/w1.log" "$WORK/w1.off"
  w1_pid=""
fi
if [ -f "$WORK/w1.log" ]; then
  echo "ci-c-suite-linux: discarding Wave 1 staged results (before_ok=$before_ok after_ok=$after_ok)"
  flush_log "$WORK/w1.log" "$WORK/w1.off"
fi
rm -rf "$WORK/w1-passed" "$WORK/w1-udp.done"

if [ "$after_ok" != 1 ]; then
  echo "ci-c-suite-linux: env.after probe failed; running full C suite with caching disabled"
  run_full "" "$ORIG_UDP_DONE"
else
  if [ "$before_ok" = 1 ]; then
    echo "ci-c-suite-linux: shared runtime changed during packages install; rerunning full C suite"
  fi
  run_full "$ORIG_PASSED" "$ORIG_UDP_DONE"
fi
