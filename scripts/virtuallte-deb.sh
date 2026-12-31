#!/bin/bash
# Builds VirtualLTE's package from its public repository, at a pinned commit,
# for the package tests (docs/packaging.md, "Tests of the package"):
#
#   scripts/virtuallte-deb.sh <bookworm|trixie> <arm64|amd64>
#
# Output: out/virtuallte/<release>-<arch>/virtuallte_<version>_<arch>.deb.
# Nothing is done when it is already there. To test with another version,
# change TAG and COMMIT. This is a dependency of the tests, never released.
set -euo pipefail

readonly URL=https://github.com/GaetanF/virtuallte.git
readonly TAG=v0.3.1
readonly COMMIT=b03e21d2b498ab8e694601d89bfd80b238c831af

usage() {
  echo "usage: $0 <bookworm|trixie> <arm64|amd64>" >&2
  exit 2
}
[[ $# -eq 2 ]] || usage
release=$1
arch=$2
case "$release" in bookworm|trixie) ;; *) usage ;; esac
case "$arch" in arm64|amd64) ;; *) usage ;; esac

repo=$(cd "$(dirname "$0")/.." && pwd)
out=$repo/out/virtuallte/$release-$arch
shopt -s nullglob
built=("$out"/virtuallte_*_"$arch".deb)
if [[ ${#built[@]} -eq 1 ]]; then
  echo "${built[0]} is already built"
  exit 0
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$TAG" "$URL" "$work/virtuallte"
commit=$(git -C "$work/virtuallte" rev-parse HEAD)
[[ "$commit" == "$COMMIT" ]] \
  || { echo "error: $TAG of $URL is $commit, not $COMMIT" >&2; exit 1; }
git -C "$work/virtuallte" archive --format=tar -o "$work/source.tar" HEAD

rm -rf "$out"
mkdir -p "$out"
docker run --rm --name "cfvl-virtuallte-$release-$arch" --platform "linux/$arch" \
  -e CFVL_OUT_OWNER="$(id -u):$(id -g)" -e DEBIAN_FRONTEND=noninteractive \
  -v "$work/source.tar:/source.tar:ro" -v "$out:/out" \
  "debian:$release" bash -euc '
apt-get update -qq
apt-get install -y -qq --no-install-recommends build-essential ca-certificates \
  curl debhelper libssl-dev pkg-config python3 > /dev/null
mkdir -p /build/src
tar -xf /source.tar -C /build/src
cd /build/src
tools/build-pjproject.sh > /build/pjproject.log 2>&1 \
  || { tail -n 40 /build/pjproject.log; exit 1; }
DEB_BUILD_OPTIONS="nocheck parallel=$(nproc)" dpkg-buildpackage -b -us -uc > /build/build.log 2>&1 \
  || { tail -n 40 /build/build.log; exit 1; }
cp /build/virtuallte_*.deb /out/
chown -R "$CFVL_OUT_OWNER" /out'
ls "$out"/virtuallte_*_"$arch".deb
