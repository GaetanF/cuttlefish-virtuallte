#!/bin/bash
# Builds and tests everything of one architecture on a dedicated, native
# Debian build host with Docker (docs/building-amd64-native.md):
#
#   build-all-native.sh <bookworm|trixie>
#
#   1. the modem, for <distro> (scripts/build.sh);
#   2. the modem's tests for <distro> (scripts/test.sh), with the sandbox
#      tests required: on a native host they fail, never skip, when the
#      kernel lacks Landlock or seccomp;
#   3. the patched webRTC and its tests (scripts/build-webrtc.sh): the
#      compatibility patches (patches/webrtc-compat/) then the VirtualLTE
#      patches (patches/webrtc/), and the compile-time CUDA driver ABI test.
#      webRTC is built on bookworm whatever <distro> is, as upstream builds
#      cuttlefish-base; the binary runs on bookworm and trixie;
#   4. the licence inventory of that webRTC (scripts/webrtc-licenses.sh, check
#      mode): its dependency graph for this architecture must be exactly
#      build/webrtc/licenses.txt, with the same texts, or the run stops;
#   5. the Debian package for <distro> (scripts/package.sh), with that
#      webRTC; it runs the unit tests again, as the package build does.
#      The tree must be committed (package.sh refuses uncommitted changes).
#
# The architecture is the host's. Extra arguments after <distro> go to
# scripts/build-webrtc.sh (for example --upstream <path>).
#
# A build host only: never run this on the Android VM that runs Cuttlefish.
# It refuses a host with cuttlefish-base installed, unless
# CFVL_ALLOW_CUTTLEFISH_HOST=1.
set -euo pipefail

usage() {
  echo "usage: $0 <bookworm|trixie> [build-webrtc.sh options]" >&2
  exit 2
}

[[ $# -ge 1 ]] || usage
distro=$1
shift
case "$distro" in bookworm|trixie) ;; *) usage ;; esac

repo=$(cd "$(dirname "$0")/.." && pwd)

if [[ "$(uname -s)" != Linux ]]; then
  echo "error: run this on a Linux (Debian) build host" >&2
  exit 1
fi
case "$(uname -m)" in
  x86_64) arch=amd64 ;;
  aarch64) arch=arm64 ;;
  *) echo "error: unsupported architecture $(uname -m)" >&2; exit 1 ;;
esac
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

started=$(date +%s)
step() { echo; echo "=== $* ($(( $(date +%s) - started )) s)"; }

step "modem: build ($distro, $arch)"
"$repo/scripts/build.sh" "$distro" "$arch"

step "modem: tests ($distro, $arch, sandbox tests required)"
"$repo/scripts/test.sh" "$distro" "$arch"

step "webRTC: build and tests ($arch)"
"$repo/scripts/build-webrtc.sh" "$arch" "$@"

step "webRTC: licence inventory ($arch)"
"$repo/scripts/webrtc-licenses.sh" "$arch"

step "package ($distro, $arch)"
"$repo/scripts/package.sh" "$distro" "$arch"

step "done"
echo "modem:   $repo/out/$distro-$arch/modem_simulator"
echo "tests:   $repo/out/test-$distro-$arch/ctest.log"
echo "webRTC:  $repo/out/webrtc/$arch/webRTC"
echo "licences: $repo/out/webrtc/$arch/licenses/"
echo "package: $repo/out/deb/$distro-$arch/"
