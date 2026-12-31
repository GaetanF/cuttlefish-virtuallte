#!/bin/bash
# A native Cuttlefish group and a VirtualLTE group on one host, with the
# installed packages (docs/packaging.md, "Coexistence test"): the official
# cuttlefish-base and cuttlefish-user 1.57.15 from the Cuttlefish APT
# repository, VirtualLTE's package and ours, then the real cvd:
#
#   scripts/coexistence-test.sh <bookworm|trixie> <arm64|amd64> <virtuallte .deb>
#
# One user makes a native group (no activation) with cvd, another a
# VirtualLTE group with cvd-virtuallte, one after the other, then both at
# once. Without images or KVM, cvd start stops at the official assemble_cvd;
# the modems are then started as run_cvd starts them (a listening socket as
# -server_fds), each user's at the same time. Checks: the native group runs
# the official binaries, the VirtualLTE group goes through the farm's
# dispatchers to ours, and no official file changes.
#
# The container (--rm, named cfvl-coexist-<release>-<arch>) needs the
# network for apt. Evidence goes to out/coexist-<release>-<arch>/; the exit
# status is the number of failed checks.
# CFVL_DEB_DIR and CFVL_EVIDENCE_DIR replace out/deb and out/ (a scratch
# build tested without touching the release copies).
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
debs=${CFVL_DEB_DIR:-$repo/out/deb}/$release-$arch
shopt -s nullglob
ours=("$debs"/cuttlefish-virtuallte_*_"$arch".deb)
[[ ${#ours[@]} -eq 1 ]] \
  || { echo "error: no single package in $debs: run scripts/package.sh $release $arch" >&2; exit 1; }
out=${CFVL_EVIDENCE_DIR:-$repo/out}/coexist-$release-$arch
rm -rf "$out"
mkdir -p "$out"

# CAP_SYS_PTRACE: root reads /proc/<pid>/exe and fd/ of the users' modems,
# which are not dumpable.
docker run --rm --name "cfvl-coexist-$release-$arch" \
  --platform "linux/$arch" --cap-add SYS_PTRACE \
  -e CFVL_OUT_OWNER="$(id -u):$(id -g)" \
  -v "${ours[0]}:/debs/$(basename "${ours[0]}"):ro" \
  -v "$virtuallte:/debs/$(basename "$virtuallte"):ro" \
  -v "$repo/scripts/container-coexistence-test.sh:/container-coexistence-test.sh:ro" \
  -v "$out:/out" \
  "debian:$release" /container-coexistence-test.sh
