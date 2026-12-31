#!/bin/bash
# Builds and qualifies the whole set of one architecture, both Debian
# releases, in one run, on a dedicated native Debian build host with Docker
# (docs/building.md, "A full release build"):
#
#   build-all-native.sh [--dry-run] [--keep-scratch] <virtuallte .deb>
#                       <upstream clone> [build-webrtc.sh options]
#
#   <virtuallte .deb>  VirtualLTE's lab package of this architecture, for
#                      the package tests;
#   <upstream clone>   a Git clone of google/android-cuttlefish with the
#                      v1.59.3 tag, for the compatibility check;
#   --dry-run          print the steps and their commands, run nothing;
#   --keep-scratch     keep the scratch directory of the upgrade packages
#                      (removed at exit by default when it is a new
#                      mktemp -d directory).
#
# In this order, stopping at the first failure up to step 4:
#
#   1. the patched webRTC and its tests (scripts/build-webrtc.sh): the
#      compatibility patches (patches/webrtc-compat/), then the VirtualLTE
#      patches (patches/webrtc/), the compile-time CUDA driver ABI test;
#      built on bookworm for both releases, as upstream builds
#      cuttlefish-base;
#   2. its licence inventory (scripts/webrtc-licenses.sh, check mode): the
#      dependency graph of this architecture must be exactly
#      build/webrtc/licenses.txt, with the same texts and components.tsv,
#      and this architecture's reference build/webrtc/reference/<arch>/.
#      Without a reference (the first run on an architecture), the graph
#      found is written out with its difference to arm64's, the step is
#      "NEW-ARCH INVENTORY — review before release", the run goes on with
#      step 3 and exits nonzero;
#   3. the modem's unit tests, both passes (as the user, then the "root"
#      ones), for bookworm and trixie (scripts/test.sh), the sandbox tests
#      required: on a native host they fail, never skip;
#   4. the packages for bookworm and trixie (scripts/package.sh), each with
#      its unit tests, scripts/check-package.sh (files, licences, SBOM),
#      the embedded-library gate and lintian;
#   5. for each release, the test upgrade package (scripts/make-upgrade-deb.sh,
#      in a scratch clone outside the repository: a new directory under
#      CFVL_SCRATCH, or a new mktemp -d directory, never committed),
#      then the package tests: install, lifecycle, coexistence, piuparts,
#      and the 1.59.3 compatibility check. A failed test is recorded and the
#      others still run.
#
# At exit, whatever happened (also on an early abort): a summary table
# (out/native-<arch>/summary.md) and out/native-<arch>/SHA256SUMS (webRTC,
# and the .deb, dbgsym, .buildinfo, .changes and SBOM of each release, as
# far as this run built them; paths relative to out/). Logs: out/native-<arch>/logs/; the tests'
# evidence: out/native-<arch>/evidence/<release>/. Exit status 0 only when
# every step passed.
#
# The VirtualLTE package must be of the host's architecture: checked
# before anything is built.
#
# The tree must be committed (package.sh refuses uncommitted changes). The
# architecture is the host's. The 1.59.3 check installs cuttlefish-base from
# CFVL_COMPAT_CHANNEL (android-cuttlefish-unstable), version
# CFVL_COMPAT_VERSION (1.59~git202612032038.b9bcd432), and reads tag
# CFVL_COMPAT_TAG (v1.59.3) of the clone.
#
# A build host only: never run this on the Android VM that runs Cuttlefish.
# It refuses a host with cuttlefish-base installed, unless
# CFVL_ALLOW_CUTTLEFISH_HOST=1.
set -euo pipefail

usage() {
  echo "usage: $0 [--dry-run] [--keep-scratch] <virtuallte .deb> <upstream clone> [build-webrtc.sh options]" >&2
  exit 2
}

dry_run=0
keep_scratch=0
while [[ "${1:-}" == --dry-run || "${1:-}" == --keep-scratch ]]; do
  [[ "$1" == --dry-run ]] && dry_run=1
  [[ "$1" == --keep-scratch ]] && keep_scratch=1
  shift
done
[[ $# -ge 2 ]] || usage
vlte_deb=$1
upstream_clone=$2
shift 2
webrtc_options=("$@")

repo=$(cd "$(dirname "$0")/.." && pwd)
distros=(bookworm trixie)
compat=("${CFVL_COMPAT_CHANNEL:-android-cuttlefish-unstable}"
        "${CFVL_COMPAT_VERSION:-1.59~git202612032038.b9bcd432}"
        "${CFVL_COMPAT_TAG:-v1.59.3}")

case "$(uname -m)" in
  x86_64) arch=amd64 ;;
  aarch64|arm64) arch=arm64 ;;
  *) echo "error: unsupported architecture $(uname -m)" >&2; exit 1 ;;
esac
native=$repo/out/native-$arch
logs=$native/logs

host_checks() {
  if [[ "$(uname -s)" != Linux ]]; then
    echo "error: run this on a Linux (Debian) build host" >&2
    exit 1
  fi
  local docker_arch
  case "$(docker info --format '{{.Architecture}}')" in
    x86_64|amd64) docker_arch=amd64 ;;
    aarch64|arm64) docker_arch=arm64 ;;
    *) docker_arch= ;;
  esac
  if [[ "$docker_arch" != "$arch" ]]; then
    echo "error: the Docker daemon runs ${docker_arch:-another architecture}," \
         "the host $arch: use a native Docker daemon" >&2
    exit 1
  fi
  if [[ -e /usr/lib/cuttlefish-common && "${CFVL_ALLOW_CUTTLEFISH_HOST:-0}" != 1 ]]; then
    echo "error: cuttlefish-base is installed here: this looks like a" \
         "Cuttlefish host, not a build host (CFVL_ALLOW_CUTTLEFISH_HOST=1" \
         "overrides)" >&2
    exit 1
  fi
  if ! grep -qw landlock /sys/kernel/security/lsm 2>/dev/null; then
    echo "error: Landlock is not enabled in this kernel" \
         "(/sys/kernel/security/lsm); the sandbox tests need it" >&2
    exit 1
  fi
  if [[ ! -f "$vlte_deb" ]]; then
    echo "error: no VirtualLTE package $vlte_deb" >&2
    exit 1
  fi
  local deb_arch
  deb_arch=$(dpkg-deb -f "$vlte_deb" Architecture 2>/dev/null) || deb_arch=
  if [[ "$deb_arch" != "$arch" ]]; then
    echo "error: $vlte_deb is a package for ${deb_arch:-an unknown architecture}," \
         "not $arch: give VirtualLTE's $arch package" >&2
    exit 1
  fi
  if ! git -C "$upstream_clone" rev-parse -q --verify "refs/tags/${compat[2]}" > /dev/null; then
    echo "error: $upstream_clone has no tag ${compat[2]}" >&2
    exit 1
  fi
  if [[ -n "$(git -C "$repo" status --porcelain)" ]]; then
    echo "error: the tree has uncommitted changes (scripts/package.sh refuses them)" >&2
    exit 1
  fi
}

started=$(date +%s)
results=()
failed=0

summary() {
  echo "| Step | Release | Result | Log |"
  echo "|---|---|---|---|"
  local row
  for row in ${results[@]+"${results[@]}"}; do
    echo "| ${row//|/ | } |"
  done
}

# The summary and the checksums, written at exit whatever happened.
finished=0
scratch=
scratch_is_new=0
# What this run built (newer than its start stamp), paths relative to out/.
checksums() (
  cd "$repo/out" || exit 0
  find "webrtc/$arch" -maxdepth 1 -type f -name webRTC -newer "$native/.started" 2>/dev/null \
    | while read -r f; do sha256sum "$f"; done
  for distro in "${distros[@]}"; do
    [[ -d "deb/$distro-$arch" ]] || continue
    find "deb/$distro-$arch" -maxdepth 1 -type f -newer "$native/.started" \
      \( -name '*.deb' -o -name '*.buildinfo' -o -name '*.changes' -o -name '*.spdx.json' \) \
      | sort | while read -r f; do sha256sum "$f"; done
  done
)
at_exit() {
  local status=$?
  if [[ $finished == 0 ]]; then
    results+=("(aborted)|-|FAIL (exit $status)|-")
  fi
  checksums > "$native/SHA256SUMS" || true
  echo
  summary | tee "$native/summary.md"
  if [[ -n "$scratch" && $scratch_is_new == 1 && $keep_scratch == 0 ]]; then
    rm -rf "$scratch"
  elif [[ -n "$scratch" ]]; then
    echo "scratch kept: $scratch"
  fi
  echo "checksums: $native/SHA256SUMS"
}

# run <must pass: 1|0> <step> <release|-> <command...>: runs the command, its
# output in logs/<step>[-<release>].log, and records the result. A failed
# step that must pass ends the run. The licence step's status 3 (a new
# architecture's inventory) is recorded for review, and the run goes on.
run() {
  local must=$1 name=$2 release=$3
  shift 3
  local log=$logs/$name-$release.log
  [[ "$release" == - ]] && log=$logs/$name.log
  if [[ $dry_run == 1 ]]; then
    printf '%-14s %-9s %s\n' "$name" "$release" "$*"
    return 0
  fi
  echo "=== $name $release ($(( $(date +%s) - started )) s): $log"
  local status=0
  "$@" > "$log" 2>&1 || status=$?
  local verdict=PASS
  if [[ $name == licences && $status -eq 3 ]]; then
    verdict="NEW-ARCH INVENTORY — review before release"
    failed=1
    status=0
  elif [[ $status -ne 0 ]]; then
    verdict="FAIL (exit $status)"
    failed=1
  fi
  results+=("$name|$release|$verdict|${log#"$repo"/}")
  echo "    $verdict"
  if [[ $status -ne 0 && $must == 1 ]]; then
    finished=1
    echo "error: $name $release failed: see $log" >&2
    exit 1
  fi
}

# The upgrade packages' clones: outside the repository (make-upgrade-deb.sh
# refuses a directory inside it).
if [[ $dry_run == 1 ]]; then
  scratch="<a new directory under ${CFVL_SCRATCH:-a new mktemp -d directory}>"
  echo "build-all-native.sh --dry-run: $arch, ${distros[*]}; the host checks, then:"
else
  rm -rf "$native"
  mkdir -p "$logs" "$native/evidence"
  touch "$native/.started"
  trap at_exit EXIT
  host_checks
  # A new directory every run: a reused one would hold the last run's
  # clones, which make-upgrade-deb.sh refuses.
  if [[ -n "${CFVL_SCRATCH:-}" ]]; then
    mkdir -p "$CFVL_SCRATCH"
    scratch=$(mktemp -d "$CFVL_SCRATCH/run-$arch.XXXXXX")
  else
    scratch=$(mktemp -d "${TMPDIR:-/tmp}/cfvl-native-$arch.XXXXXX")
    scratch_is_new=1
  fi
  echo "upgrade packages' scratch clones: $scratch"
fi

run 1 webrtc - "$repo/scripts/build-webrtc.sh" "$arch" ${webrtc_options[@]+"${webrtc_options[@]}"}
run 1 licences - "$repo/scripts/webrtc-licenses.sh" "$arch"
for distro in "${distros[@]}"; do
  run 1 unit-tests "$distro" "$repo/scripts/test.sh" "$distro" "$arch"
done
for distro in "${distros[@]}"; do
  run 1 package "$distro" "$repo/scripts/package.sh" "$distro" "$arch"
done

for distro in "${distros[@]}"; do
  export CFVL_EVIDENCE_DIR=$native/evidence/$distro
  [[ $dry_run == 1 ]] || mkdir -p "$CFVL_EVIDENCE_DIR"
  run 0 upgrade-deb "$distro" "$repo/scripts/make-upgrade-deb.sh" "$distro" "$arch" \
    "$scratch/upgrade/$distro"
  if [[ $dry_run == 1 ]]; then
    upgrade="<the upgrade .deb, last line of upgrade-deb>"
  else
    upgrade=$(tail -n 1 "$logs/upgrade-deb-$distro.log")
  fi
  run 0 install "$distro" "$repo/scripts/package-install-test.sh" "$distro" "$arch" "$vlte_deb"
  if [[ $dry_run == 1 || -f "$upgrade" ]]; then
    run 0 lifecycle "$distro" "$repo/scripts/lifecycle-test.sh" "$distro" "$arch" \
      "$vlte_deb" "$upgrade"
  else
    results+=("lifecycle|$distro|FAIL (no upgrade package)|-")
    failed=1
  fi
  run 0 coexistence "$distro" "$repo/scripts/coexistence-test.sh" "$distro" "$arch" "$vlte_deb"
  run 0 piuparts "$distro" "$repo/scripts/piuparts-test.sh" "$distro" "$arch" "$vlte_deb"
  run 0 compat-1.59.3 "$distro" "$repo/scripts/compat-host-check.sh" "$distro" "$arch" \
    "${compat[@]}" "$upstream_clone" "$vlte_deb"
done
unset CFVL_EVIDENCE_DIR

if [[ $dry_run == 1 ]]; then
  echo "then the summary table ($native/summary.md) and $native/SHA256SUMS"
  exit 0
fi

finished=1
echo "webRTC:    $repo/out/webrtc/$arch/"
echo "packages:  $repo/out/deb/<release>-$arch/"
if [[ $failed != 0 ]]; then
  echo "error: a step failed (table above)" >&2
  exit 1
fi
