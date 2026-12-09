#!/bin/bash
# Builds the modem and its unit tests for one Debian release and architecture,
# and runs them with ctest, in a container with no network.
#
#   bookworm  cfvl-build:bookworm  (gcc 12, libmbim 1.28.2)
#   trixie    cfvl-build:trixie    (clang 19, libmbim 1.32.0)
#   mbim131   cfvl-test-mbim131    (trixie with libmbim 1.31.2)
#
# It first checks that patches/webrtc carries the modem's call_audio_state.h
# unchanged (scripts/check-call-audio-state-header.sh).
#
# Two passes: every test but those labelled "root" as the calling user, then
# those labelled "root" as root (they check the lock files with root's real
# owners).
#
# Output: out/test-<distro>-<arch>/ (build tree, ctest.log and
# ctest-root.log, one gtest XML report per test binary, library versions).
# CFVL_TEST_JOBS sets the number of tests run at once in the first pass
# (default: the number of CPUs).
set -euo pipefail

usage() {
  echo "usage: $0 <bookworm|trixie|mbim131> <arm64|amd64>" >&2
  exit 2
}

[[ $# -eq 2 ]] || usage
distro=$1
arch=$2
case "$distro" in
  bookworm|trixie)
    image=cfvl-build:$distro
    dockerfile=Dockerfile.$distro ;;
  mbim131)
    image=cfvl-test-mbim131
    dockerfile=Dockerfile.test-mbim131 ;;
  *) usage ;;
esac
case "$arch" in arm64|amd64) ;; *) usage ;; esac

repo=$(cd "$(dirname "$0")/.." && pwd)
out=$repo/out/test-$distro-$arch

# The modem's call_audio_state.h must be the one the webRTC patch series
# carries: a change to one end alone breaks the call state channel. Checked
# here, on the host, which has Git (the build images do not).
"$repo/scripts/check-call-audio-state-header.sh"

docker build --platform "linux/$arch" -t "$image" \
  -f "$repo/build/docker/$dockerfile" "$repo/build/docker"

# A container of the daemon's own architecture runs on its kernel, where the
# sandbox tests must run: they fail, not skip, when Landlock or seccomp is
# missing. Under emulation (qemu-user, Rosetta) seccomp does not apply
# faithfully to the emulated system calls: there the tests may skip, and a
# pass proves nothing about the sandbox (docs/sandbox.md).
case "$(docker info --format '{{.Architecture}}')" in
  aarch64|arm64) native=arm64 ;;
  x86_64|amd64) native=amd64 ;;
  *) native= ;;
esac
sandbox_required=0
[[ "$arch" == "$native" ]] && sandbox_required=1

mkdir -p "$out"
docker run --rm --name "cfvl-test-$distro-$arch" \
  --platform "linux/$arch" --network none \
  --user "$(id -u):$(id -g)" \
  -e CFVL_TEST_JOBS="${CFVL_TEST_JOBS:-}" \
  -e CFVL_SANDBOX_TESTS_REQUIRED="$sandbox_required" \
  -v "$repo:/src:ro" -v "$out:/out" \
  -w /src "$image" /src/scripts/container-test.sh

# The tests that need root's real owners (ctest label "root":
# dispatch_root_test), in the same build tree; out/ is given back to the
# caller afterwards, whatever the result.
docker run --rm --name "cfvl-test-$distro-$arch-root" \
  --platform "linux/$arch" --network none \
  -e CFVL_OUT_OWNER="$(id -u):$(id -g)" \
  -v "$repo:/src:ro" -v "$out:/out" \
  -w /src "$image" /src/scripts/container-test.sh root
