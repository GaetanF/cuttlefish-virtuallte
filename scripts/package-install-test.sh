#!/bin/bash
# Installs the built cuttlefish-virtuallte package in a clean Debian
# container, with the official cuttlefish-base and cuttlefish-user 1.57.15
# from the Cuttlefish APT repository and VirtualLTE's package, then
# reinstalls, removes and purges it (docs/packaging.md, "Install test"):
#
#   scripts/package-install-test.sh <bookworm|trixie> <arm64|amd64> <virtuallte .deb>
#
# The package comes from out/deb/<release>-<arch>/ (scripts/package.sh).
# The container (--rm, named cfvl-pkg-it-<release>-<arch>) needs the
# network for apt. systemd is not PID 1 there and udev does not run, so the
# postinst takes its no-systemd path (the sync run directly) and skips udev.
# Evidence goes to out/pkg-it-<release>-<arch>/; the exit status is the
# number of failed checks.
set -euo pipefail

usage() {
  echo "usage: $0 <bookworm|trixie> <arm64|amd64> <virtuallte .deb>" >&2
  exit 2
}

[[ $# -eq 3 ]] || usage
release=$1
arch=$2
virtuallte=$3
case "$release" in bookworm|trixie) ;; *) usage ;; esac
case "$arch" in arm64|amd64) ;; *) usage ;; esac
[[ -f "$virtuallte" ]] || { echo "error: $virtuallte is missing" >&2; exit 1; }

# Docker needs absolute paths.
virtuallte=$(realpath "$virtuallte")
repo=$(cd "$(dirname "$0")/.." && pwd)
debs=$repo/out/deb/$release-$arch
shopt -s nullglob
ours=("$debs"/cuttlefish-virtuallte_*_"$arch".deb)
[[ ${#ours[@]} -eq 1 ]] \
  || { echo "error: no single package in $debs: run scripts/package.sh $release $arch" >&2; exit 1; }
out=$repo/out/pkg-it-$release-$arch
rm -rf "$out"
mkdir -p "$out"

docker run --rm --name "cfvl-pkg-it-$release-$arch" \
  --platform "linux/$arch" \
  -e CFVL_OUT_OWNER="$(id -u):$(id -g)" \
  -v "${ours[0]}:/debs/$(basename "${ours[0]}"):ro" \
  -v "$virtuallte:/debs/$(basename "$virtuallte"):ro" \
  -v "$repo/scripts/container-package-install-test.sh:/container-package-install-test.sh:ro" \
  -v "$out:/out" \
  "debian:$release" /container-package-install-test.sh
