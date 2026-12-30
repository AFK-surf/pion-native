#!/bin/sh
# Takes the C suite passes that a pull request already made, so that they are not made again: on main those of the pull
# request that brought this commit, in a pull request those of its earlier runs, plus recently merged main pull requests
# whose actions/cache save has not landed yet. ci.yml runs it before scripts/c-suite.sh. (Pull requests write no cache,
# and main could not read it; each run keeps its passes as an artifact.)
#
#   C_SUITE_PASSED=<dir> sh scripts/c-passes.sh
#
# A pass is named by all its inputs (see `passed_key` in scripts/c-suite.sh) and is written only once a whole suite
# passed, so it holds for the very sources, script, compiler and libraries it was made with, whatever became of the rest
# of its run. Another tree does not ask for it. scripts/c-suite.sh checks each record before it counts.
#
# The artifact carries the number of its pull request, so a branch name used again reaches no other one's passes, and it
# must come from a run of a branch of this repository, never of a fork.
#
# All of it gets 20 seconds (C_PASSES_SECONDS). Whatever is missing, fails or is late, the suites run here.
set -eu

export GH_NO_UPDATE_NOTIFIER=1

is_pass_name() {
  case "$1" in
    *-*)
      _pkg=${1%-*}
      _hex=${1##*-}
      [ -n "$_pkg" ] && [ "${#_hex}" -eq 64 ] || return 1
      case "$_pkg" in *[!a-z0-9_]*) return 1 ;; esac
      case "$_hex" in *[!0-9a-f]*) return 1 ;; esac
      return 0
      ;;
    *) return 1 ;;
  esac
}
artifact_prefix=${C_PASSES_ARTIFACT_PREFIX:-c-suite-passed}
case "$artifact_prefix" in
  ''|-*|*[!a-zA-Z0-9_-]*) echo "invalid C_PASSES_ARTIFACT_PREFIX" >&2; exit 2 ;;
esac
if command -v cygpath >/dev/null 2>&1; then
  C_SUITE_PASSED=$(cygpath -u "$C_SUITE_PASSED")
fi
TAR=tar
if command -v cygpath >/dev/null 2>&1 && [ -x /usr/bin/tar ]; then
  TAR=/usr/bin/tar
fi
into=$(mktemp -d "${TMPDIR:-/tmp}/pion-native-c-passes.XXXXXX")
bg_pids=""
cleanup() {
  for pid in $bg_pids; do
    case "$pid" in
      ''|0*|*[!0-9]*) ;;
      *) kill -TERM "$pid" 2>/dev/null || true ;;
    esac
  done
  for pid in $bg_pids; do
    case "$pid" in
      ''|0*|*[!0-9]*) ;;
      *) wait "$pid" 2>/dev/null || true ;;
    esac
  done
  rm -rf "$into"
}
trap cleanup EXIT

is_pos_int() {
  case "$1" in
    ''|0*|*[!0-9]*) return 1 ;;
    *) return 0 ;;
  esac
}

is_nonneg_int() {
  case "$1" in
    ''|*[!0-9]*) return 1 ;;
    0) return 0 ;;
    0*) return 1 ;;
    *) return 0 ;;
  esac
}

budget_seconds=${C_PASSES_SECONDS:-20}
is_nonneg_int "$budget_seconds" || budget_seconds=20
end=$(($(date +%s) + budget_seconds))

recent_seconds=${C_PASSES_RECENT_SECONDS:-600}
is_nonneg_int "$recent_seconds" || recent_seconds=0
recent_limit=${C_PASSES_RECENT_LIMIT:-3}
is_nonneg_int "$recent_limit" || recent_limit=0
now=${C_PASSES_NOW:-}
if [ -n "$now" ]; then
  is_pos_int "$now" || now=$(date +%s)
else
  now=$(date +%s)
fi

budget_left() {
  echo $((end - $(date +%s)))
}

# gh, killed when the time is up. Its parent keeps the time, since Go programs ignore SIGALRM. macOS has no `timeout`.
ask() {
  left=$(budget_left)
  [ "$left" -gt 0 ] || return 1
  if command -v timeout >/dev/null 2>&1; then
    GH_NO_UPDATE_NOTIFIER=1 timeout -k 2 "$left" gh "$@"
  else
    GH_NO_UPDATE_NOTIFIER=1 perl -e '
      my $left = shift;
      my $pid = fork // exit 1;
      if (!$pid) { exec @ARGV or exit 127 }
      $SIG{ALRM} = sub { kill "KILL", $pid };
      $SIG{TERM} = sub { kill "KILL", $pid; exit 143 };
      alarm $left;
      waitpid $pid, 0;
      exit($? ? 1 : 0);
    ' "$left" gh "$@"
  fi
}

total_taken=0
budget_hit=0

query_pr_run() {
  target_pr=$1
  name="$artifact_prefix-pr$target_pr-$RUNNER_OS"
  # Pick the newest by timestamp (GitHub sorts the artifacts list by descending ID, which is not monotonic with time).
  # A run keeps what it took itself too, so the newest has them all.
  run=$(ask api --method GET "repos/$GITHUB_REPOSITORY/actions/artifacts" -f name="$name" -f per_page=30 --jq \
    '[.artifacts[] | select((.expired | not) and .workflow_run != null and .workflow_run.head_repository_id == .workflow_run.repository_id)] | sort_by(.updated_at // .created_at) | last | .workflow_run.id // empty') || {
    return 1
  }
  run=$(printf '%s' "$run" | tr -d '\r')
  is_pos_int "$run" || return 0
  printf '%s\n' "$run"
}

query_recent_prs() {
  cutoff=$1
  primary_pr=$2
  want_limit=$3
  C_PASSES_CUTOFF=$cutoff
  C_PASSES_PRIMARY_PR=$primary_pr
  C_PASSES_RECENT_LIMIT=$want_limit
  export C_PASSES_CUTOFF C_PASSES_PRIMARY_PR C_PASSES_RECENT_LIMIT
  ask api --method GET "repos/$GITHUB_REPOSITORY/pulls" \
    -f state=closed -f base=main -f sort=updated -f direction=desc -f per_page=15 --jq \
    '[.[] | select(.merged_at != null and .base.ref == "main" and ((.head.repo.full_name // "") == env.GITHUB_REPOSITORY) and ((.merged_at | fromdateiso8601) >= (env.C_PASSES_CUTOFF | tonumber)) and ((.number | tostring) != env.C_PASSES_PRIMARY_PR))] | sort_by(.merged_at) | reverse | .[:(env.C_PASSES_RECENT_LIMIT | tonumber)] | .[].number'
}

query_artifacts_list() {
  C_PASSES_NAME_PREFIX="$artifact_prefix-pr"
  C_PASSES_NAME_SUFFIX="-$RUNNER_OS"
  export C_PASSES_NAME_PREFIX C_PASSES_NAME_SUFFIX
  ask api --method GET "repos/$GITHUB_REPOSITORY/actions/artifacts" \
    -f per_page=100 --jq \
    '((.artifacts // []) | length) as $count | (if $count >= 100 then "FULL" else "PARTIAL" end), ([(.artifacts // [])[] | select((.expired | not) and .workflow_run != null and .workflow_run.head_repository_id == .workflow_run.repository_id and ((.name // "") | startswith(env.C_PASSES_NAME_PREFIX)) and ((.name // "") | endswith(env.C_PASSES_NAME_SUFFIX))) | . as $a | (.name | ltrimstr(env.C_PASSES_NAME_PREFIX) | rtrimstr(env.C_PASSES_NAME_SUFFIX)) as $pr | select($pr | test("^[1-9][0-9]*$")) | {pr: $pr, ts: ($a.updated_at // $a.created_at // ""), run: ($a.workflow_run.id // empty)}] | group_by(.pr) | map(sort_by(.ts) | last | "\(.pr) \(.run)") | .[])'
}

copy_pr_passes() {
  target_pr=$1
  run=$2
  pr_into=$3
  [ -f "$pr_into/passed.tar" ] || return 0
  mkdir "$pr_into/passed" || return 0
  "$TAR" -xf "$pr_into/passed.tar" -C "$pr_into/passed" || return 0

  mkdir -p "$C_SUITE_PASSED"
  taken=0
  for file in "$pr_into/passed"/*; do
    key=${file##*/}
    case "$key" in
      ''|*[!a-z0-9_-]*) continue ;;
    esac
    if [ -f "$file" ] && [ ! -L "$file" ] && [ ! -e "$C_SUITE_PASSED/$key" ] && is_pass_name "$key"; then
      cp "$file" "$C_SUITE_PASSED/$key"
      taken=$((taken + 1))
    fi
  done
  total_taken=$((total_taken + taken))
  if [ "$taken" -gt 0 ]; then
    echo "C passes: took $taken from run $run of pull request #$target_pr"
  fi
  return 0
}

# Step 1: discover primary PR, recently merged main PRs, and the latest 100 artifacts in one concurrent round.
pr=""
want_recent=0
do_recent=0
if [ "$recent_seconds" -gt 0 ] && [ "$recent_limit" -gt 0 ]; then
  do_recent=1
fi
if [ "$recent_seconds" -ge "$now" ]; then
  cutoff=0
else
  cutoff=$((now - recent_seconds))
fi
recent_prs=""
list_fetched=0
list_ok=0
page_full=0

case "${GITHUB_EVENT_NAME:-}" in
  push)
    if [ "${GITHUB_REF:-}" = "refs/heads/main" ]; then
      want_recent=1
      if [ "$(budget_left)" -le 0 ]; then
        budget_hit=1
      else
        primary_pid=""
        recent_pid=""
        list_pid=""
        (
          ask api "repos/$GITHUB_REPOSITORY/commits/$GITHUB_SHA/pulls" --jq \
            '[.[] | select(.merge_commit_sha == env.GITHUB_SHA and .merged_at != null and .base.ref == "main" and ((.head.repo.full_name // "") == env.GITHUB_REPOSITORY))][0].number // empty' \
            >"$into/primary.out"
        ) &
        primary_pid=$!
        bg_pids="$primary_pid"
        if [ "$do_recent" = 1 ]; then
          (
            query_recent_prs "$cutoff" "" "$((recent_limit + 1))" >"$into/recent.out"
          ) &
          recent_pid=$!
          bg_pids="$bg_pids $recent_pid"
          (
            rc=0
            query_artifacts_list >"$into/list.out" || rc=$?
            printf '%s\n' "$rc" >"$into/list.rc"
          ) &
          list_pid=$!
          list_fetched=1
          bg_pids="$bg_pids $list_pid"
        fi
        wait "$primary_pid" || true
        if [ -n "$recent_pid" ]; then
          wait "$recent_pid" || true
        fi
        if [ -n "$list_pid" ]; then
          wait "$list_pid" || true
        fi
        bg_pids=""
        if [ "$(budget_left)" -le 0 ]; then budget_hit=1; fi
        if [ -s "$into/primary.out" ]; then
          pr=$(tr -d '\r' <"$into/primary.out")
        fi
        if [ -s "$into/recent.out" ]; then
          recent_prs=$(tr -d '\r' <"$into/recent.out")
        fi
      fi
    fi
    ;;
  pull_request)
    want_recent=1
    pr=${GITHUB_REF#refs/pull/}
    pr=${pr%/merge}
    if [ "$do_recent" = 1 ]; then
      if [ "$(budget_left)" -le 0 ]; then
        budget_hit=1
      else
        if [ -n "$pr" ] && ! is_pos_int "$pr"; then
          primary_for_filter=""
        else
          primary_for_filter=$pr
        fi
        recent_pid=""
        list_pid=""
        (
          query_recent_prs "$cutoff" "$primary_for_filter" "$recent_limit" >"$into/recent.out"
        ) &
        recent_pid=$!
        bg_pids="$recent_pid"
        (
          rc=0
          query_artifacts_list >"$into/list.out" || rc=$?
          printf '%s\n' "$rc" >"$into/list.rc"
        ) &
        list_pid=$!
        list_fetched=1
        bg_pids="$bg_pids $list_pid"
        wait "$recent_pid" || true
        wait "$list_pid" || true
        bg_pids=""
        if [ "$(budget_left)" -le 0 ]; then budget_hit=1; fi
        if [ -s "$into/recent.out" ]; then
          recent_prs=$(tr -d '\r' <"$into/recent.out")
        fi
      fi
    fi
    ;;
  *)
    pr=""
    ;;
esac

if [ -n "$pr" ] && ! is_pos_int "$pr"; then
  pr=""
fi
if [ "$list_fetched" = 1 ] && [ -s "$into/list.rc" ] && [ "$(cat "$into/list.rc")" = 0 ]; then
  list_ok=1
fi

# Build deduplicated target PR list in priority order (primary first, then up to recent_limit recent PRs).
target_prs=""
target_count=0
seen_prs=" "
if [ -n "$pr" ]; then
  target_prs=$pr
  target_count=1
  seen_prs=" $pr "
fi
if [ "$do_recent" = 1 ] && [ -n "$recent_prs" ]; then
  recent_added=0
  while IFS= read -r recent_pr; do
    [ -n "$recent_pr" ] || continue
    [ "$recent_added" -lt "$recent_limit" ] || break
    is_pos_int "$recent_pr" || continue
    case "$seen_prs" in
      *" $recent_pr "*) continue ;;
    esac
    seen_prs="$seen_prs$recent_pr "
    if [ -n "$target_prs" ]; then
      target_prs="$target_prs $recent_pr"
    else
      target_prs=$recent_pr
    fi
    target_count=$((target_count + 1))
    recent_added=$((recent_added + 1))
  done <<EOF
$recent_prs
EOF
fi

# Step 2: match target PRs against the prefetched listing (or issue one exact query for primary_pr).
if [ "$target_count" -gt 0 ]; then
  if [ "$list_fetched" = 1 ]; then
    if [ "$list_ok" = 1 ] && [ -s "$into/list.out" ]; then
      list_out=$(tr -d '\r' <"$into/list.out")
      first=1
      while IFS= read -r line; do
        [ -n "$line" ] || continue
        if [ "$first" = 1 ]; then
          first=0
          if [ "$line" = "FULL" ]; then
            page_full=1
          fi
          continue
        fi
        set -- $line
        if [ "$#" -eq 2 ] && is_pos_int "$1" && is_pos_int "$2"; then
          case "$seen_prs" in
            *" $1 "*) printf '%s\n' "$2" >"$into/run-$1" ;;
          esac
        fi
      done <<EOF
$list_out
EOF
    fi
    # Fall back to one exact name query for primary_pr if the global page may have missed it.
    if [ -n "$pr" ] && [ ! -s "$into/run-$pr" ] && { [ "$page_full" = 1 ] || [ "$list_ok" = 0 ]; }; then
      if [ "$(budget_left)" -le 0 ]; then
        budget_hit=1
      else
        run=$(query_pr_run "$pr") || {
          run=""
          if [ "$(budget_left)" -le 0 ]; then budget_hit=1; fi
        }
        if is_pos_int "$run"; then
          printf '%s\n' "$run" >"$into/run-$pr"
        fi
      fi
    fi
  elif [ -n "$pr" ]; then
    if [ "$(budget_left)" -le 0 ]; then
      budget_hit=1
    else
      run=$(query_pr_run "$pr") || {
        run=""
        if [ "$(budget_left)" -le 0 ]; then budget_hit=1; fi
      }
      if is_pos_int "$run"; then
        printf '%s\n' "$run" >"$into/run-$pr"
      fi
    fi
  fi
fi

# Step 3: download all matched artifacts in parallel within the remaining budget.
dl_pids=""
dl_prs=""
for p in $target_prs; do
  [ -s "$into/run-$p" ] || continue
  if [ "$(budget_left)" -le 0 ]; then
    budget_hit=1
    break
  fi
  run=$(cat "$into/run-$p")
  name="$artifact_prefix-pr$p-$RUNNER_OS"
  pr_into="$into/pr-$p"
  mkdir -p "$pr_into" || continue
  dl_into=$pr_into
  if command -v cygpath >/dev/null 2>&1; then
    dl_into=$(cygpath -w "$pr_into")
  fi
  (
    ask run download "$run" --repo "$GITHUB_REPOSITORY" --name "$name" --dir "$dl_into"
  ) >"$into/dl-$p.err" 2>&1 &
  pid=$!
  dl_pids="$dl_pids $pid"
  dl_prs="$dl_prs $p"
  bg_pids="$dl_pids"
done
for pid in $dl_pids; do
  wait "$pid" || true
done
bg_pids=""
if [ -n "$dl_pids" ] && [ "$(budget_left)" -le 0 ]; then
  budget_hit=1
fi

# Step 4: copy records sequentially in priority order without overwriting existing passes.
for p in $dl_prs; do
  run=$(cat "$into/run-$p")
  copy_pr_passes "$p" "$run" "$into/pr-$p"
done

if [ "$total_taken" -eq 0 ]; then
  if [ "$budget_hit" = 1 ]; then
    echo "C passes: none taken (time budget exhausted)"
  elif [ "$want_recent" = 0 ]; then
    echo "C passes: none taken (no pull request of this repository)"
  else
    echo "C passes: none taken (no matching artifacts or new records)"
  fi
fi
