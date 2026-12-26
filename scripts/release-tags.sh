#!/bin/sh
# Pushes the tags of what a push to main released (.github/workflows/tag.yml).
#
#   sh scripts/release-tags.sh <commit before the push> <commit pushed>
#   sh scripts/release-tags.sh check   (every entry of HEAD, pushing nothing: scripts/ci-tests.sh does it in a pull request)
#
# For each index/<package>.toml whose version is another one than before, or which is new, that is `<package>-v<version>`
# at the pushed commit. First everything is checked, and if one entry is wrong no tag is pushed at all: the version has to
# be that of packages/<package>/pion.toml, and the entry has to name this package and this tag. A tag that is there
# already stays where it is, so this can run again.
set -eu

value() { # commit file key: a string in the first part of a TOML file ([package], or the part without a name)
  git show "$1:$2" 2>/dev/null | tr -d '\r' | awk -v key="$3" '
    /^[ \t]*\[/ { if (seen || $0 !~ /^\[package\]/) exit }
    /^[ \t]*[^ \t#\[]/ { seen = 1 }
    $0 ~ "^[ \t]*" key "[ \t]*=[ \t]*\"" { sub(/^[^"]*"/, ""); sub(/".*/, ""); print; exit }'
}

rc=0
wrong() {
  echo "::error::$1"
  rc=1
}

check_entry() { # commit file: sets package, version and tag
  package=$(basename "$2" .toml)
  version=$(value "$1" "$2" version)
  tag="$package-v$version"
  if ! printf '%s\n' "$package" | grep -Eq '^[a-z0-9][a-z0-9_-]*$'; then
    wrong "$2: \"$package\" is no name of a package"
    return
  fi
  if ! printf '%s\n' "$version" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+([-+][0-9A-Za-z.+-]+)?$'; then
    wrong "$2: \"$version\" is no version"
    return
  fi
  in_package=$(value "$1" "packages/$package/pion.toml" version)
  [ "$in_package" = "$version" ] || wrong "$2 says $version, packages/$package/pion.toml says ${in_package:-nothing}"
  [ "$(value "$1" "$2" name)" = "$package" ] || wrong "$2: its name is not $package"
  [ "$(value "$1" "$2" tag)" = "$tag" ] || wrong "$2: its tag is not $tag"
}

if [ "$1" = check ]; then
  n=0
  for file in $(git ls-tree --name-only HEAD index/ | grep '\.toml$'); do
    check_entry HEAD "$file"
    n=$((n + 1))
  done
  [ "$n" -gt 0 ] || wrong "no entry in index/"
  echo "looked at $n entries of the index"
  exit "$rc"
fi

old=$1
new=$2
# There is none before the first push, and after a forced one it may be gone.
git cat-file -e "$old^{commit}" 2>/dev/null || old="$new^"

tags=""
for file in $(git diff --name-only --no-renames --diff-filter=AM "$old" "$new" -- ':(glob)index/*.toml'); do
  [ "$(value "$new" "$file" version)" != "$(value "$old" "$file" version)" ] || continue
  check_entry "$new" "$file"
  tags="$tags $tag"
done
[ "$rc" = 0 ] || exit 1
[ -n "$tags" ] || echo "no version changed"

at() { # where a tag is
  git ls-remote origin "refs/tags/$1" "refs/tags/$1^{}" | awk 'END { print $1 }'
}

for tag in $tags; do
  there=$(at "$tag")
  if [ -z "$there" ] && ! git push origin "$new:refs/tags/$tag"; then
    # Somebody else may have been faster. Without --force a tag is never moved.
    there=$(at "$tag")
    [ -n "$there" ] || { wrong "$tag could not be pushed"; continue; }
  fi
  if [ -z "$there" ]; then
    echo "$tag: pushed, at $new"
  else
    echo "$tag: there already, at $there"
  fi
done
exit "$rc"
