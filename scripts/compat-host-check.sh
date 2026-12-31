#!/bin/bash
# Checks this package against another Cuttlefish line (docs/compatibility.md,
# "Moving to another Cuttlefish version"): installs the official cuttlefish-base
# and cuttlefish-user of that line from the Cuttlefish APT repository, tries
# to install ours (its Depends must refuse), then forces it in and compares
# what our binaries were built against with that line:
#
#   - the argv flags its run_cvd passes the modem and webRTC (the manifest
#     extraction of cmake/generate-compat-manifest.cmake, run on that tag's
#     sources) and what our dispatchers then do with them;
#   - the instance configuration keys our programs read, by name in that
#     tag's config sources (assemble_cvd needs images to write a real
#     configuration, so this is read from the sources, types not checked);
#   - the SHA-256 of the four official binaries the dispatchers fingerprint,
#     against the 1.57.15 build's;
#   - the abstract monitor socket bind/connect lengths of
#     docs/known-upstream-issues.md, by the lines of that tag's fd.cc.
#
# It declares nothing supported: a line is supported only once a package is
# built for it and qualified.
#
#   scripts/compat-host-check.sh <bookworm|trixie> <arm64|amd64> <channel> \
#       <cuttlefish-base version> <upstream tag> <upstream clone> <virtuallte .deb>
#
# For example: trixie arm64 android-cuttlefish-unstable
# 1.59~git202612032038.b9bcd432 v1.59.3 ~/src/android-cuttlefish <deb>.
# <channel> is the repository's suite (android-cuttlefish,
# android-cuttlefish-unstable, android-cuttlefish-nightly). The upstream
# clone is only read (git show). The container (--rm, named
# cfvl-compat-<release>-<arch>) needs the network. Evidence goes to
# out/compat-<tag>-<release>-<arch>/; the exit status is the number of failed
# checks (a refusal by the Depends is a pass).
# CFVL_DEB_DIR and CFVL_EVIDENCE_DIR replace out/deb and out/ (a scratch
# build tested without touching the release copies).
set -euo pipefail

usage() {
  echo "usage: $0 <bookworm|trixie> <arm64|amd64> <channel> <cuttlefish-base version> <upstream tag> <upstream clone> <virtuallte .deb>" >&2
  exit 2
}

[[ $# -eq 7 ]] || usage
release=$1
arch=$2
channel=$3
version=$4
tag=$5
upstream=$6
virtuallte=$7
case "$release" in bookworm|trixie) ;; *) usage ;; esac
case "$arch" in arm64|amd64) ;; *) usage ;; esac
[[ -f "$virtuallte" ]] || { echo "error: $virtuallte is missing" >&2; exit 1; }
git -C "$upstream" rev-parse --verify --quiet "$tag^{commit}" >/dev/null \
  || { echo "error: $tag is not a commit of $upstream" >&2; exit 1; }

# Docker needs absolute paths.
virtuallte=$(realpath "$virtuallte")
repo=$(cd "$(dirname "$0")/.." && pwd)
debs=${CFVL_DEB_DIR:-$repo/out/deb}/$release-$arch
shopt -s nullglob
ours=("$debs"/cuttlefish-virtuallte_*_"$arch".deb)
[[ ${#ours[@]} -eq 1 ]] \
  || { echo "error: no single package in $debs: run scripts/package.sh $release $arch" >&2; exit 1; }
out=${CFVL_EVIDENCE_DIR:-$repo/out}/compat-$tag-$release-$arch
rm -rf "$out"
mkdir -p "$out/src/$tag" "$out/src/v1.57.15"

# The sources, from the upstream clone: the tag's and the pinned one's.
base=base/cvd/cuttlefish
files=(host/commands/run_cvd/launch/modem.cpp
       host/commands/run_cvd/launch/streamer.cpp
       host/libs/config/cuttlefish_config.cpp
       host/libs/config/cuttlefish_config_instance.cpp
       common/libs/fs/fd.cc)
for t in "$tag" v1.57.15; do
  for f in "${files[@]}"; do
    git -C "$upstream" show "$t:$base/$f" > "$out/src/$t/$(basename "$f")" \
      || { echo "error: $t has no $base/$f" >&2; exit 1; }
  done
done
git -C "$upstream" rev-parse "$tag^{commit}" > "$out/upstream-commit.txt"

# The flags the tag's run_cvd passes, by our build's own extraction.
docker run --rm --name "cfvl-compat-manifest-$release-$arch" --network none \
  --platform "linux/$arch" --user "$(id -u):$(id -g)" \
  -v "$repo/compat:/compat:ro" -v "$repo/cmake:/cmake:ro" -v "$out:/out" \
  "cfvl-build:$release" \
  cmake -DTEMPLATE=/compat/manifest.json.in \
    -DMODEM_SRC="/out/src/$tag/modem.cpp" \
    -DSTREAMER_SRC="/out/src/$tag/streamer.cpp" \
    -DOUTPUT="/out/manifest-$tag.json" \
    -P /cmake/generate-compat-manifest.cmake

docker run --rm --name "cfvl-compat-$release-$arch" \
  --platform "linux/$arch" \
  -e CFVL_OUT_OWNER="$(id -u):$(id -g)" \
  -e CFVL_CHANNEL="$channel" -e CFVL_VERSION="$version" -e CFVL_TAG="$tag" \
  -v "${ours[0]}:/debs/$(basename "${ours[0]}"):ro" \
  -v "$virtuallte:/debs/$(basename "$virtuallte"):ro" \
  -v "$repo/scripts/container-compat-host-check.sh:/container-compat-host-check.sh:ro" \
  -v "$out:/out" \
  "debian:$release" /container-compat-host-check.sh
