#!/bin/bash
# piuparts on the package (docs/packaging.md, "piuparts"): installs
# VirtualLTE's package and ours with their dependencies (the official
# cuttlefish-base and cuttlefish-user from the Cuttlefish APT repository) in a
# fresh chroot, removes and purges everything, and lists the files left
# behind. The official packages alone leave some (cvd's /var/tmp/cvd, ...):
# piuparts runs on them first, and only files left with ours and not with
# them fail the test.
#
#   scripts/piuparts-test.sh <bookworm|trixie> <arm64|amd64> <virtuallte .deb>
#
# The package comes from out/deb/<release>-<arch>/. piuparts runs in a
# debian:<release> container (--rm, named cfvl-piuparts-<release>-<arch>)
# with CAP_SYS_ADMIN, which it needs to mount /proc and /dev in its chroot;
# not --privileged. The chroot is made with debootstrap, with systemd (as on
# any host this package is for) and ca-certificates (to reach the HTTPS
# repository). Not run: piuparts's upgrade test
# (the package is in no archive); scripts/lifecycle-test.sh covers upgrades.
# Network needed. Evidence goes to out/piuparts-<release>-<arch>/.
# The chroot's Cuttlefish repository is [trusted=yes]: its signature is not
# checked here (the lifecycle, coexistence and compatibility tests use the
# signed-by key of docs/installation.md).
# CFVL_DEB_DIR and CFVL_EVIDENCE_DIR replace out/deb and out/ (a scratch
# build tested without touching the release copies).
# CFVL_DOCKER_SECURITY_OPT is given to docker run as --security-opt.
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
out=${CFVL_EVIDENCE_DIR:-$repo/out}/piuparts-$release-$arch
rm -rf "$out"
mkdir -p "$out"

docker run --rm --name "cfvl-piuparts-$release-$arch" \
  --platform "linux/$arch" --cap-add SYS_ADMIN \
  ${CFVL_DOCKER_SECURITY_OPT:+--security-opt "$CFVL_DOCKER_SECURITY_OPT"} \
  -e CFVL_OUT_OWNER="$(id -u):$(id -g)" \
  -e CFVL_RELEASE="$release" -e CFVL_ARCH="$arch" \
  -v "${ours[0]}:/debs/$(basename "${ours[0]}"):ro" \
  -v "$virtuallte:/debs/$(basename "$virtuallte"):ro" \
  -v "$out:/out" \
  "debian:$release" bash -c '
set -uo pipefail
trap "chown -R \$CFVL_OUT_OWNER /out" EXIT
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq piuparts debootstrap > /out/apt.log 2>&1 \
  || { echo "cannot install piuparts"; exit 1; }
piuparts --version 2>/dev/null | head -1
debootstrap --variant=minbase --include=ca-certificates,systemd --merged-usr \
  "$CFVL_RELEASE" /chroot http://deb.debian.org/debian > /out/debootstrap.log 2>&1 \
  || { echo "debootstrap failed"; tail /out/debootstrap.log; exit 1; }
repo="deb [trusted=yes] https://us-apt.pkg.dev/projects/android-cuttlefish-artifacts android-cuttlefish main"
run() {  # run <name> <piuparts arguments...>: left-over files in /out/<name>.left
  local name=$1
  shift
  cp -a /chroot /chroot-$name
  piuparts --no-upgrade-test -d "$CFVL_RELEASE" -m http://deb.debian.org/debian \
    --arch "$CFVL_ARCH" --existing-chroot=/chroot-$name --extra-repo "$repo" \
    --allow-database --warn-on-leftovers-after-purge -l /out/$name.log \
    "$@" > /out/$name.out 2>&1
  local status=$?
  sed -n "/left files on system:/,/^[0-9]/p" /out/$name.out \
    | grep "^  /" | sort > /out/$name.left
  echo "$name: piuparts exit $status; $(grep -c . /out/$name.left) file(s) left after the purge"
  grep -E "INFO: (PASS|FAIL)|ERROR:" /out/$name.out
  return $status
}
# The official packages alone, from the repository: what they leave.
run official --apt cuttlefish-base cuttlefish-user
official=$?
cd /debs
run ours virtuallte_*.deb cuttlefish-virtuallte_*.deb
ours=$?
comm -13 /out/official.left /out/ours.left > /out/ours-only.left
echo "left after the purge with ours, not with the official packages alone:"
cat /out/ours-only.left
failures=0
[ $official -eq 0 ] || failures=$((failures + 1))
[ $ours -eq 0 ] || failures=$((failures + 1))
[ -s /out/ours-only.left ] && failures=$((failures + 1))
echo "failures: $failures"
exit $failures'
