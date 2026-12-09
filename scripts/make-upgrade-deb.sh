#!/bin/bash
# Makes the test upgrade package the lifecycle test needs (docs/packaging.md,
# "A test upgrade package"): the same source as HEAD with one more changelog
# entry, <version>+deb12u<n+1>, built in a scratch clone, never in this
# repository, and never released.
#
#   make-upgrade-deb.sh <bookworm|trixie> <arm64|amd64> <scratch directory>
#
# The scratch directory must not exist or be empty. It gets a clone of HEAD
# (committed changes only), the entry committed there, a copy of
# out/webrtc/<arch>/, and the package built by scripts/package.sh with
# DEB_BUILD_OPTIONS=nocheck (run it after the unit tests passed on the same
# source). The last line of the output is the path of the upgrade .deb.
set -euo pipefail

usage() {
  echo "usage: $0 <bookworm|trixie> <arm64|amd64> <scratch directory>" >&2
  exit 2
}

[[ $# -eq 3 ]] || usage
distro=$1
arch=$2
scratch=$3
case "$distro" in bookworm|trixie) ;; *) usage ;; esac
case "$arch" in arm64|amd64) ;; *) usage ;; esac

repo=$(cd "$(dirname "$0")/.." && pwd)
fail() { echo "make-upgrade-deb: error: $*" >&2; exit 1; }

[[ -f "$repo/out/webrtc/$arch/webRTC" ]] \
  || fail "no out/webrtc/$arch/webRTC: run scripts/build-webrtc.sh $arch first"
if [[ -e "$scratch" && -n "$(ls -A "$scratch")" ]]; then
  fail "$scratch is not empty"
fi
mkdir -p "$scratch"
scratch=$(cd "$scratch" && pwd)
case "$scratch/" in
  "$repo"/*) fail "the scratch directory must be outside the repository" ;;
esac

clone=$scratch/src
git clone --quiet --no-local "$repo" "$clone"

# The top entry is bookworm's, "<version>+deb12u<n>" (container-package.sh
# derives trixie's from it); the new one is n+1, an hour later.
top=$(sed -n '1s/^cuttlefish-virtuallte (\([^)]*\)) bookworm;.*/\1/p' "$clone/debian/changelog")
[[ "$top" =~ ^(.+)\+deb12u([0-9]+)$ ]] \
  || fail "debian/changelog: the top entry is not bookworm's <version>+deb12u<n>"
number=$(( BASH_REMATCH[2] + 1 ))
next="${BASH_REMATCH[1]}+deb12u$number"
trailer=$(grep -m 1 '^ -- ' "$clone/debian/changelog")
maintainer=${trailer#" -- "}
maintainer=${maintainer%%">  "*}">"
date=$(python3 -I -c 'import datetime, email.utils, sys
when = email.utils.parsedate_to_datetime(sys.argv[1]) + datetime.timedelta(hours=1)
print(email.utils.format_datetime(when))' "${trailer##*">  "}")
{
  echo "cuttlefish-virtuallte ($next) bookworm; urgency=medium"
  echo
  echo "  * Test-only upgrade target (scripts/make-upgrade-deb.sh); never released."
  echo
  echo " -- $maintainer  $date"
  echo
  cat "$clone/debian/changelog"
} > "$clone/debian/changelog.new"
mv "$clone/debian/changelog.new" "$clone/debian/changelog"
git -C "$clone" commit --quiet -m "test-only upgrade target $next (never released)" debian/changelog

mkdir -p "$clone/out/webrtc"
cp -R "$repo/out/webrtc/$arch" "$clone/out/webrtc/$arch"

(cd "$clone" && DEB_BUILD_OPTIONS=nocheck scripts/package.sh "$distro" "$arch") >&2

suffix=deb12u
[[ "$distro" == trixie ]] && suffix=deb13u
deb=$(ls "$clone/out/deb/$distro-$arch/"cuttlefish-virtuallte_*"+${suffix}${number}_${arch}.deb")
[[ -f "$deb" ]] || fail "no upgrade package in $clone/out/deb/$distro-$arch/"
echo "$deb"
