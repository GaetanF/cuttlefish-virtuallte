#!/bin/bash
# Builds the modem-mbim target (file modem_simulator) for one Debian release
# and architecture, in the cfvl-build:<distro> image. The container has no
# network: every input is in the repository or in the image.
# Output: out/<distro>-<arch>/.
set -euo pipefail

usage() {
  echo "usage: $0 <bookworm|trixie> <arm64|amd64>" >&2
  exit 2
}

[[ $# -eq 2 ]] || usage
distro=$1
arch=$2
case "$distro" in bookworm|trixie) ;; *) usage ;; esac
case "$arch" in arm64|amd64) ;; *) usage ;; esac

repo=$(cd "$(dirname "$0")/.." && pwd)
image=cfvl-build:$distro
out=$repo/out/$distro-$arch

docker build --platform "linux/$arch" -t "$image" \
  -f "$repo/build/docker/Dockerfile.$distro" "$repo/build/docker"

mkdir -p "$out"
docker run --rm --name "cfvl-build-$distro-$arch" \
  --platform "linux/$arch" --network none \
  --user "$(id -u):$(id -g)" \
  -v "$repo:/src:ro" -v "$out:/out" \
  -w /src "$image" /src/scripts/container-build.sh
