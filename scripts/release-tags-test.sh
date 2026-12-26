#!/bin/sh
# Tests scripts/release-tags.sh on a small repository of its own. No network.
set -eu
script=$(cd "$(dirname "$0")" && pwd)/release-tags.sh
dir=$(mktemp -d "${TMPDIR:-/tmp}/pion-native-release-tags.XXXXXX")
trap 'rm -rf "$dir"' EXIT
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@example.com GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@example.com
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE
git init -q --bare "$dir/origin"
git init -q "$dir/work"
cd "$dir/work"
git remote add origin "$dir/origin"

write() { # package version-in-the-index version-in-the-package [tag]
  mkdir -p index "packages/$1"
  printf 'name = "%s"\nversion = "%s"\ntag = "%s"\n' "$1" "$2" "${4:-$1-v$2}" >"index/$1.toml"
  printf '# a package\n[package]\nname = "%s"\nversion = "%s"\n\n[dependencies]\nversion = "9.9.9"\n' "$1" "$3" >"packages/$1/pion.toml"
}
commit() { git add -A && git commit -q --allow-empty -m x; }
tags() { git ls-remote origin 'refs/tags/*' | sed 's,refs/tags/,,' | awk '{ printf "%s=%s ", $2, substr($1, 1, 12) }'; }
id() { git rev-parse "$1" | cut -c1-12; }
expect() { # what exit-code tags [words of the output]
  got=0
  if [ "$before" = check ]; then
    out=$(sh "$script" check 2>&1) || got=$?
  else
    out=$(sh "$script" "$before" "$(git rev-parse HEAD)" 2>&1) || got=$?
  fi
  if [ "$got" != "$2" ] || [ "$(tags)" != "$3" ] || ! printf '%s' "$out" | grep -qF -- "${4:-}"; then
    echo "FAIL $1: exit $got, tags $(tags)"
    printf '%s\n' "$out"
    exit 1
  fi
  echo "ok $1"
}

write a 1.0.0 1.0.0
write b_c 0.1.0 0.1.0
commit
before=0000000000000000000000000000000000000000
git commit -q --allow-empty -m x
expect "nothing changed" 0 "" "no version changed"

before=$(git rev-parse HEAD)
write a 1.1.0 1.1.0
commit
commit
all="a-v1.1.0=$(id HEAD) "
expect "a push of two commits: the tag is at the last one" 0 "$all" "a-v1.1.0: pushed"
expect "again: nothing to do" 0 "$all" "a-v1.1.0: there already"

commit
expect "a tag that is there is not moved" 0 "$all" "a-v1.1.0: there already"

before=$(git rev-parse HEAD)
echo 'subdir = "packages/a"' >>index/a.toml
commit
expect "an entry whose version is the same" 0 "$all" "no version changed"

before=$(git rev-parse HEAD)
write a 1.2.0 1.2.0
write b_c 0.2.0 0.1.0
commit
expect "one wrong version: no tag at all" 1 "$all" "index/b_c.toml says 0.2.0, packages/b_c/pion.toml says 0.1.0"

released=$before
before=check
expect "the check of a pull request finds it too" 1 "$all" "index/b_c.toml says 0.2.0, packages/b_c/pion.toml says 0.1.0"
write b_c 0.2.0 0.2.0
commit
expect "the check of right entries" 0 "$all" "looked at 2 entries"
before=$released

write b_c 0.2.0 0.2.0 b_c-v0.1.0
commit
expect "an entry with an old tag" 1 "$all" "its tag is not b_c-v0.2.0"

write b_c 0.2.0 0.2.0
write new 0.1.0-rc.1 0.1.0-rc.1
commit
all="${all}a-v1.2.0=$(id HEAD) b_c-v0.2.0=$(id HEAD) new-v0.1.0-rc.1=$(id HEAD) "
expect "several at once, one of them new" 0 "$all"

before=$(git rev-parse HEAD)
write a '1.3 $(x)' '1.3 $(x)'
commit
expect "no version" 1 "$all" "is no version"

write a 1.2.0 1.2.0
mkdir index/sub
echo 'version = "1.0.0"' >index/sub/x.toml
commit
expect "a file in a folder of the index is no entry" 0 "$all" "no version changed"

write A.b 1.0.0 1.0.0
commit
expect "no name of a package" 1 "$all" "is no name of a package"
git rm -q index/A.b.toml

git rm -q --cached index/new.toml
rm index/new.toml
commit
expect "an entry that is gone" 0 "$all" "no version changed"

write a 1.4.0 1.4.0
commit
printf '#!/bin/sh\nexit 1\n' >"$dir/origin/hooks/pre-receive"
chmod +x "$dir/origin/hooks/pre-receive"
expect "a push that is refused" 1 "$all" "a-v1.4.0 could not be pushed"
echo "release-tags: all tests passed"
