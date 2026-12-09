#!/bin/bash
# The management CLI against the official cvd (docs/operations.md, "How a
# group is found"): installs cuttlefish-base and cuttlefish-user 1.57.15
# from the Cuttlefish APT repository in a throw-away Debian container
# (network needed for apt), installs the release cvd-virtuallte, sync, farm
# generator and dispatchers with the package's tmpfiles.d entry, and runs
# the administrator's and the user's commands with the real cvd on a
# synthetic host package (no images, no KVM: cvd start goes as far as
# cvd_internal_start).
#
#   scripts/cli-integration.sh <bookworm|trixie> <arm64|amd64> [build dir]
#
# The build dir holds the release binaries (cli/, farm/, dispatch/); default:
# out/test-<release>-<arch>/build. Evidence goes to
# out/cli-it-<release>-<arch>/.
# CFVL_EVIDENCE_DIR replaces out/ for the evidence.
set -euo pipefail

usage() {
  echo "usage: $0 <bookworm|trixie> <arm64|amd64> [build dir]" >&2
  exit 2
}

[[ $# -ge 2 && $# -le 3 ]] || usage
release=$1
arch=$2
case "$release" in bookworm|trixie) ;; *) usage ;; esac
case "$arch" in arm64|amd64) ;; *) usage ;; esac

repo=$(cd "$(dirname "$0")/.." && pwd)
build=${3:-$repo/out/test-$release-$arch/build}
build=$(cd "$build" && pwd)
[[ -f "$build/compat/manifest.json" ]] \
  || { echo "$0: $build/compat/manifest.json is missing" >&2; exit 1; }
for f in cli/cvd-virtuallte farm/cuttlefish-virtuallte-farm \
         dispatch/modem_simulator dispatch/webRTC \
         dispatch/cuttlefish-virtuallte-sync; do
  [[ -x "$build/$f" ]] || { echo "$0: $build/$f is missing" >&2; exit 1; }
done
out=${CFVL_EVIDENCE_DIR:-$repo/out}/cli-it-$release-$arch
rm -rf "$out"
mkdir -p "$out"

docker run --rm --name "cfvl-cli-it-$release-$arch" \
  --platform "linux/$arch" \
  -e CFVL_OUT_OWNER="$(id -u):$(id -g)" \
  -v "$build:/build:ro" \
  -v "$repo/packaging:/packaging:ro" \
  -v "$repo/scripts/container-cli-integration.sh:/container-cli-integration.sh:ro" \
  -v "$out:/out" \
  "debian:$release" /container-cli-integration.sh
