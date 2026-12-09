#!/bin/bash
# Builds the cuttlefish-virtuallte Debian package for one release and
# architecture (docs/packaging.md):
#
#   scripts/package.sh <bookworm|trixie> <arm64|amd64>
#
# In the cfvl-build:<release> image, with no network, in a throw-away
# container (--rm, named cfvl-pkg-<release>-<arch>): dpkg-buildpackage
# builds the modem, the dispatchers, the farm generator and the CLI with
# CMake, runs the unit tests (DEB_BUILD_OPTIONS=nocheck skips them), and
# installs the prebuilt webRTC of out/webrtc/<arch>/ (scripts/build-webrtc.sh)
# once verified against its SHA256SUMS and build-info.txt. The built
# package is then checked as shipped (scripts/check-package.sh) and linted.
#
# The source is the committed tree (git archive HEAD); a tree with
# uncommitted changes is refused unless CFVL_ALLOW_DIRTY=1, which packages
# the working tree (tracked files, and untracked ones Git does not ignore)
# instead.
#
# Output, only when every step passed: out/deb/<release>-<arch>/ with the
# .deb, the -dbgsym .deb, the .buildinfo and .changes, the SBOM
# (.spdx.json), contents.txt,
# check.log, lintian.txt, build.log and SHA256SUMS.
set -euo pipefail

usage() {
  echo "usage: $0 <bookworm|trixie> <arm64|amd64>" >&2
  exit 2
}

[[ $# -eq 2 ]] || usage
distro=$1
arch=$2
case "$distro" in bookworm|trixie) ;; *) usage ;; esac
case "$arch" in arm64|amd64) ;; *) usage ;; esac

repo=$(cd "$(dirname "$0")/.." && pwd)
sha256() {
  if command -v sha256sum >/dev/null; then sha256sum "$@"; else shasum -a 256 "$@"; fi
}
image=cfvl-build:$distro
webrtc=$repo/out/webrtc/$arch
out=$repo/out/deb/$distro-$arch
stage=$repo/out/deb-stage/$distro-$arch

for f in webRTC SHA256SUMS build-info.txt; do
  if [[ ! -f "$webrtc/$f" ]]; then
    echo "error: $webrtc/$f is missing: build webRTC first" \
         "(scripts/build-webrtc.sh $arch)" >&2
    exit 1
  fi
done

# The source: the commit, or the working tree.
rm -rf "$stage"
mkdir -p "$stage"
commit=$(git -C "$repo" rev-parse HEAD)
if [[ -n "$(git -C "$repo" status --porcelain --untracked-files=no)" ]]; then
  if [[ "${CFVL_ALLOW_DIRTY:-0}" != 1 ]]; then
    echo "error: the tree has uncommitted changes: commit them, or set" \
         "CFVL_ALLOW_DIRTY=1 for a test package" >&2
    exit 1
  fi
  revision="$commit+uncommitted"
  (cd "$repo" && git ls-files -z --cached --others --exclude-standard \
     | COPYFILE_DISABLE=1 tar --no-xattrs --null -T - -cf "$stage/source.tar")
else
  revision=$commit
  git -C "$repo" archive --format=tar -o "$stage/source.tar" HEAD
fi

docker build --platform "linux/$arch" -t "$image" \
  -f "$repo/build/docker/Dockerfile.$distro" "$repo/build/docker"

# As scripts/test.sh: the sandbox tests are required when the container
# runs on the daemon's own architecture (docs/sandbox.md).
case "$(docker info --format '{{.Architecture}}')" in
  aarch64|arm64) native=arm64 ;;
  x86_64|amd64) native=amd64 ;;
  *) native= ;;
esac
sandbox_required=0
[[ "$arch" == "$native" ]] && sandbox_required=1

# The build runs in the container's own file system (/build), as the
# caller's uid (the unit tests must not run as root); root only prepares
# /build and gives the results back.
docker run --rm --name "cfvl-pkg-$distro-$arch" \
  --platform "linux/$arch" --network none \
  -e CFVL_DISTRO="$distro" \
  -e CFVL_UID="$(id -u)" -e CFVL_GID="$(id -g)" \
  -e CFVL_SOURCE_REVISION="$revision" \
  -e CFVL_SANDBOX_TESTS_REQUIRED="$sandbox_required" \
  -e DEB_BUILD_OPTIONS="${DEB_BUILD_OPTIONS:-}" \
  -v "$stage/source.tar:/source.tar:ro" \
  -v "$webrtc:/webrtc:ro" \
  -v "$repo/scripts/container-package.sh:/container-package.sh:ro" \
  -v "$stage:/out" \
  "$image" /container-package.sh

rm -rf "$out"
mkdir -p "$out"
mv "$stage"/result/* "$out"/
rm -rf "$stage"
(cd "$out" && sha256 ./*.deb ./*.buildinfo ./*.changes ./*.spdx.json > SHA256SUMS)
echo "packages in $out:"
cat "$out/SHA256SUMS"
