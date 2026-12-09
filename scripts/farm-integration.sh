#!/bin/bash
# The farm against the official packages (docs/farm.md, "Integration test"):
# installs the official cuttlefish-base and cuttlefish-user 1.57.15 from the
# Cuttlefish APT repository in a throw-away Debian container (network needed
# for apt), makes a farm as an ordinary user with the release
# cuttlefish-virtuallte-farm and dispatchers, runs cvd's own write paths
# through it, and checks that no official file changed (dpkg -V and a full
# listing of /usr/lib/cuttlefish-common).
#
#   scripts/farm-integration.sh <bookworm|trixie> <arm64|amd64> [build dir]
#
# The build dir holds the release binaries (farm/cuttlefish-virtuallte-farm,
# dispatch/{modem_simulator,webRTC}) built for that release; default:
# out/test-<release>-<arch>/build, which scripts/test.sh leaves. Evidence goes
# to out/farm-it-<release>-<arch>/.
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
for f in farm/cuttlefish-virtuallte-farm dispatch/modem_simulator \
         dispatch/webRTC; do
  [[ -x "$build/$f" ]] || { echo "$0: $build/$f is missing" >&2; exit 1; }
done
out=$repo/out/farm-it-$release-$arch
rm -rf "$out"
mkdir -p "$out"

docker run --rm --name "cfvl-farm-it-$release-$arch" \
  --platform "linux/$arch" \
  -e CFVL_OUT_OWNER="$(id -u):$(id -g)" \
  -v "$build:/build:ro" \
  -v "$repo/scripts/container-farm-integration.sh:/container-farm-integration.sh:ro" \
  -v "$out:/out" \
  "debian:$release" /container-farm-integration.sh
