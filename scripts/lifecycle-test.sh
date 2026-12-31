#!/bin/bash
# The package's lifecycle on a Debian host with systemd as PID 1
# (docs/packaging.md, "Lifecycle test"): install with the official
# cuttlefish-base and cuttlefish-user 1.57.15 and VirtualLTE's package,
# reinstall, the postinst's systemd path (unit started, its exit status,
# disabled, masked, denied by policy-rc.d), a reboot, upgrade, rollback, an
# upgrade while a VirtualLTE instance runs, remove and purge with and
# without it, reinstall after purge. dpkg -V and ldd at every step.
#
#   scripts/lifecycle-test.sh <bookworm|trixie> <arm64|amd64> <virtuallte .deb> <upgrade .deb>
#
# The package comes from out/deb/<release>-<arch>/ (scripts/package.sh). The
# upgrade package is the same package with a higher version (a test build,
# never released: docs/packaging.md says how to make one).
#
# The container (cfvl-lc-<release>-<arch>, --rm) runs the cfvl-systemd:<release>
# image (build/docker/Dockerfile.systemd) with systemd as PID 1. Each run
# builds that image first (docker build, cached when the Dockerfile and its
# debian:<release> base are unchanged): the image is a side effect of the
# test, kept afterwards; a changed Dockerfile leaves the previous image
# untagged. The base is not pinned by digest. Docker
# mounts the cgroup tree read-only in a private cgroup namespace, where
# systemd cannot start, so the container shares the host's cgroup namespace
# and gets /sys/fs/cgroup read-write. It gets CAP_SYS_ADMIN: without it
# systemd silently skips the unit's mount namespace (ProtectSystem=strict and
# the rest), and the sync would not run under its real sandbox. It gets
# CAP_SYS_PTRACE so that root may read /proc/<pid>/exe and fd/ of the
# user's modem, which is not dumpable. It is not --privileged. The reboot
# is a container restart: /run is a tmpfs again, the rest of the file system
# stays. The network is needed for apt.
#
# Evidence goes to out/lifecycle-<release>-<arch>/; the exit status is the
# number of failed checks.
# CFVL_DEB_DIR and CFVL_EVIDENCE_DIR replace out/deb and out/ (a scratch
# build tested without touching the release copies).
# CFVL_DOCKER_SECURITY_OPT is given to docker run as --security-opt.
set -euo pipefail

usage() {
  echo "usage: $0 <bookworm|trixie> <arm64|amd64> <virtuallte .deb> <upgrade .deb>" >&2
  exit 2
}

[[ $# -eq 4 ]] || usage
release=$1
arch=$2
virtuallte=$3
upgrade=$4
case "$release" in bookworm|trixie) ;; *) usage ;; esac
case "$arch" in arm64|amd64) ;; *) usage ;; esac
for f in "$virtuallte" "$upgrade"; do
  [[ -f "$f" ]] || { echo "error: $f is missing" >&2; exit 1; }
done

# Docker needs absolute paths.
virtuallte=$(realpath "$virtuallte")
upgrade=$(realpath "$upgrade")
repo=$(cd "$(dirname "$0")/.." && pwd)
debs=${CFVL_DEB_DIR:-$repo/out/deb}/$release-$arch
shopt -s nullglob
ours=("$debs"/cuttlefish-virtuallte_*_"$arch".deb)
[[ ${#ours[@]} -eq 1 ]] \
  || { echo "error: no single package in $debs: run scripts/package.sh $release $arch" >&2; exit 1; }
out=${CFVL_EVIDENCE_DIR:-$repo/out}/lifecycle-$release-$arch
rm -rf "$out"
mkdir -p "$out"
name=cfvl-lc-$release-$arch
image=cfvl-systemd:$release

docker build -q --platform "linux/$arch" --build-arg "RELEASE=$release" \
  -t "$image" -f "$repo/build/docker/Dockerfile.systemd" "$repo/build/docker" >/dev/null

docker rm -f "$name" >/dev/null 2>&1 || true
docker run -d --rm -t --name "$name" --platform "linux/$arch" \
  ${CFVL_DOCKER_SECURITY_OPT:+--security-opt "$CFVL_DOCKER_SECURITY_OPT"} \
  --cgroupns=host -v /sys/fs/cgroup:/sys/fs/cgroup:rw \
  --tmpfs /run --tmpfs /run/lock --cap-add SYS_ADMIN --cap-add SYS_PTRACE \
  -e CFVL_OUT_OWNER="$(id -u):$(id -g)" \
  -v "${ours[0]}:/debs/$(basename "${ours[0]}"):ro" \
  -v "$upgrade:/debs/upgrade/$(basename "$upgrade"):ro" \
  -v "$virtuallte:/debs/$(basename "$virtuallte"):ro" \
  -v "$repo/scripts/container-lifecycle-test.sh:/container-lifecycle-test.sh:ro" \
  -v "$out:/out" \
  "$image" >/dev/null
trap 'docker rm -f "$name" >/dev/null 2>&1 || true' EXIT

wait_for_systemd() {
  local state
  for _ in $(seq 1 60); do
    state=$(docker exec "$name" systemctl is-system-running 2>/dev/null || true)
    case "$state" in running|degraded) echo "$state"; return 0 ;; esac
    sleep 1
  done
  echo "systemd did not come up (state: ${state:-none})" >&2
  return 1
}

failures=0
phase() {  # phase <name>: the container script's phase; adds its failures
  local status=0
  docker exec -e CFVL_OUT_OWNER="$(id -u):$(id -g)" "$name" \
    /container-lifecycle-test.sh "$1" || status=$?
  failures=$((failures + status))
}

echo "systemd: $(wait_for_systemd)"
phase install
docker restart -t 20 "$name" >/dev/null
echo "systemd after the restart: $(wait_for_systemd)"
phase boot
phase lifecycle
grep -h '^CELL ' "$out"/phase-*.log | tee "$out/matrix.txt"
echo "failures: $failures"
exit "$failures"
