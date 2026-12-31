#!/bin/bash
# What a release needs (docs/packaging.md, "Releasing"):
#
#   release-files.sh check <tag>          the tag is debian/changelog's version
#   release-files.sh notes                the release notes: its top entry
#   release-files.sh collect <in> <out>   the files to publish, from the
#                                         package directories below <in>
#
# The tag of 0.1.1~cf1.57.15+deb12u1 is v0.1.1, that of ...+deb12u2 v0.1.1-2.
set -euo pipefail

usage() {
  echo "usage: $0 check <tag> | notes | collect <packages> <output>" >&2
  exit 2
}
fail() { echo "release-files: error: $*" >&2; exit 1; }

repo=$(cd "$(dirname "$0")/.." && pwd)
changelog=$repo/debian/changelog
version=$(sed -n '1s/^cuttlefish-virtuallte (\([^)]*\)) bookworm;.*/\1/p' "$changelog")
[[ "$version" =~ ^([0-9.]+)~cf[0-9.]+\+deb12u([0-9]+)$ ]] \
  || fail "debian/changelog: the top entry is not <version>~cf<cuttlefish>+deb12u<n> for bookworm"
base=${BASH_REMATCH[1]}
number=${BASH_REMATCH[2]}
tag=v$base
[[ "$number" == 1 ]] || tag=$tag-$number

case "${1:-}" in
  check)
    [[ $# -eq 2 ]] || usage
    [[ "$2" == "$tag" ]] \
      || fail "the tag is $2, but debian/changelog's version $version needs $tag"
    echo "$tag: $version" ;;
  notes)
    [[ $# -eq 1 ]] || usage
    sed -n '2,/^ -- /{/^ -- /d;s/^  //;p;}' "$changelog"
    echo "Install: docs/installation.md. \`deb12\` is for Debian 12, \`deb13\` for Debian 13." ;;
  collect)
    [[ $# -eq 3 ]] || usage
    [[ ! -e "$3" ]] || fail "$3 exists"
    mkdir -p "$3"
    count=0
    for arch in amd64 arm64; do
      for suffix in "deb12u$number" "deb13u$number"; do
        name=cuttlefish-virtuallte_${version%+*}+${suffix}_$arch
        for ext in deb spdx.json; do
          found=$(find "$2" -type f -name "$name.$ext")
          [[ -n "$found" && "$found" != *$'\n'* ]] || fail "not exactly one $name.$ext in $2"
          # GitHub replaces "~" in the names of release files: do it here, so
          # that SHA256SUMS matches. dpkg does not use the file's name.
          cp "$found" "$3/${name//\~/.}.$ext"
          count=$((count + 1))
        done
      done
    done
    (cd "$3" && sha256sum -- * > ../SHA256SUMS.tmp && mv ../SHA256SUMS.tmp SHA256SUMS)
    echo "$count files in $3" ;;
  *) usage ;;
esac
