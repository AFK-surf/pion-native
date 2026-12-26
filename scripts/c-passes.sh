#!/bin/sh
# Takes the C suite passes that a pull request already made, so that they are not made again: on main those of the pull
# request that brought this commit, in a pull request those of its earlier runs. ci.yml runs it before
# scripts/c-suite.sh. (Pull requests write no cache, and main could not read it; each run keeps its passes as an artifact.)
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
# All of it gets 20 seconds. Whatever is missing, fails or is late, the suites run here.
set -eu

pass_name='^[a-z0-9_]+-[0-9a-f]{64}$'
if command -v cygpath >/dev/null 2>&1; then
  C_SUITE_PASSED=$(cygpath -u "$C_SUITE_PASSED")
fi
TAR=tar
if command -v cygpath >/dev/null 2>&1 && [ -x /usr/bin/tar ]; then
  TAR=/usr/bin/tar
fi
into=$(mktemp -d "${TMPDIR:-/tmp}/pion-native-c-passes.XXXXXX")
trap 'rm -rf "$into"' EXIT
end=$(($(date +%s) + ${C_PASSES_SECONDS:-20}))

# gh, killed when the time is up. Its parent keeps the time, since Go programs ignore SIGALRM. macOS has no `timeout`.
ask() {
  left=$((end - $(date +%s)))
  [ "$left" -gt 0 ] || return 1
  if command -v timeout >/dev/null 2>&1; then
    timeout -k 2 "$left" gh "$@"
  else
    perl -e '
      my $left = shift;
      my $pid = fork // exit 1;
      if (!$pid) { exec @ARGV or exit 127 }
      $SIG{ALRM} = sub { kill "KILL", $pid };
      alarm $left;
      waitpid $pid, 0;
      exit($? ? 1 : 0);
    ' "$left" gh "$@"
  fi
}

none() {
  echo "C passes: none taken ($1)"
  exit 0
}

case "$GITHUB_EVENT_NAME" in
  push)
    pr=$(ask api "repos/$GITHUB_REPOSITORY/commits/$GITHUB_SHA/pulls" --jq \
      '[.[] | select(.merge_commit_sha == env.GITHUB_SHA and .merged_at != null and .base.ref == "main" and .head.repo.full_name == env.GITHUB_REPOSITORY)][0].number // empty') ||
      none "GitHub did not say which pull request brought this commit" ;;
  pull_request) pr=${GITHUB_REF#refs/pull/}; pr=${pr%/merge} ;;
  *) pr="" ;;
esac
[ -n "$pr" ] || none "no pull request of this repository"

# Pick the newest by timestamp (GitHub sorts the artifacts list by descending ID, which is not monotonic with time).
# A run keeps what it took itself too, so the newest has them all.
name="c-suite-passed-pr$pr-$RUNNER_OS"
run=$(ask api --method GET "repos/$GITHUB_REPOSITORY/actions/artifacts" -f name="$name" -f per_page=30 --jq \
  '[.artifacts[] | select((.expired | not) and .workflow_run.head_repository_id == .workflow_run.repository_id)] | sort_by(.updated_at // .created_at) | last | .workflow_run.id // empty') ||
  none "GitHub did not list the artifacts"
[ -n "$run" ] || none "pull request #$pr kept none"
dl_into=$into
if command -v cygpath >/dev/null 2>&1; then
  dl_into=$(cygpath -w "$into")
fi
ask run download "$run" --repo "$GITHUB_REPOSITORY" --name "$name" --dir "$dl_into" || none "run $run: no download"
mkdir "$into/passed"
"$TAR" -xf "$into/passed.tar" -C "$into/passed" || none "run $run: not a tar"

mkdir -p "$C_SUITE_PASSED"
taken=0
for file in "$into/passed"/*; do
  key=${file##*/}
  if [ -f "$file" ] && [ ! -L "$file" ] && [ ! -e "$C_SUITE_PASSED/$key" ] && echo "$key" | grep -qE "$pass_name"; then
    cp "$file" "$C_SUITE_PASSED/$key"
    taken=$((taken + 1))
  fi
done
echo "C passes: took $taken from run $run of pull request #$pr"
