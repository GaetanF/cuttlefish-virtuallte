#!/bin/bash
# Builds and tests the patched webRTC frontend for one architecture, with
# upstream's Bazel, in the cfvl-webrtc-build:bookworm image
# (build/docker/webrtc.Dockerfile). docs/webrtc-patch.md describes the patch
# and this recipe.
#
#   build-webrtc.sh <arm64|amd64> [--upstream <path-or-url>] [--update-lockfile]
#
#   --upstream         a Git checkout or URL of Cuttlefish holding tag
#                      v1.57.15 (default: the GitHub repository). The tag
#                      must name commit de4c8b9.
#   --update-lockfile  let Bazel write MODULE.bazel.lock, starting from
#                      build/webrtc/MODULE.bazel.lock when it exists, and
#                      keep the result in out/webrtc/<arch>/MODULE.bazel.lock
#                      (to commit as build/webrtc/MODULE.bazel.lock). Without
#                      it, the build must resolve exactly to the committed
#                      lockfile.
#
# Steps: obtain v1.57.15 and check its commit; apply the compatibility
# patches, patches/webrtc-compat/*.patch, then the VirtualLTE series,
# patches/webrtc/*.patch (docs/webrtc-patch.md); check the shared
# call_audio_state.h; build //cuttlefish/host/frontend/
# webrtc:webRTC with the flags of upstream's Debian package; run the tests of
# //cuttlefish/host/frontend/webrtc/...
#
# Output, out/webrtc/<arch>/: webRTC, SHA256SUMS, build-info.txt, the test
# reports (testlogs/), ldd.txt, packages.txt and the build and test logs.
#
# Network: this is the one build of the project that needs it, for three
# things, each pinned:
# - the upstream source, cloned with git from --upstream (by default GitHub)
#   unless it names a local checkout: the commit check pins it;
# - the build image, built at every run (a no-op when Docker's cache holds
#   it): the base image by digest, apt packages from snapshot.debian.org at
#   a fixed time, bazelisk and Bazel by SHA256;
# - Bazel's toolchain and C++ dependencies, which MODULE.bazel and the
#   lockfile pin. Fetched files are kept in the Docker volume
#   cfvl-webrtc-bazel-cache.
#
# Never run it on a Cuttlefish host (the target VM): it refuses to when
# cuttlefish-base is installed, unless CFVL_ALLOW_CUTTLEFISH_HOST=1.
#
# The cache volume is emptied (bazel clean --expunge) whenever the build
# image differs from the one it was last used with: system headers and
# libraries are not inputs Bazel tracks.
#
# Run it natively: a container of another architecture runs under emulation,
# where this build does not complete. CFVL_WEBRTC_ALLOW_EMULATION=1 lifts the
# check.
set -euo pipefail

readonly UPSTREAM_TAG=v1.57.15
readonly UPSTREAM_COMMIT=de4c8b977427d96cb387876232f8492e1a765960
readonly OFFICIAL_UPSTREAM=https://github.com/google/android-cuttlefish
readonly DEFAULT_UPSTREAM=$OFFICIAL_UPSTREAM.git
readonly IMAGE=cfvl-webrtc-build:bookworm
readonly CACHE_VOLUME=cfvl-webrtc-bazel-cache

usage() {
  echo "usage: $0 <arm64|amd64> [--upstream <path-or-url>] [--update-lockfile]" >&2
  exit 2
}

[[ $# -ge 1 ]] || usage
arch=$1
shift
case "$arch" in arm64|amd64) ;; *) usage ;; esac
upstream=$DEFAULT_UPSTREAM
lockfile_mode=pinned
while [[ $# -gt 0 ]]; do
  case "$1" in
    --upstream) [[ $# -ge 2 ]] || usage; upstream=$2; shift 2 ;;
    --update-lockfile) lockfile_mode=update; shift ;;
    *) usage ;;
  esac
done

repo=$(cd "$(dirname "$0")/.." && pwd)
out=$repo/out/webrtc/$arch
work=$repo/out/webrtc/work-$arch
src=$work/src

case "$(docker info --format '{{.Architecture}}')" in
  aarch64|arm64) native=arm64 ;;
  x86_64|amd64) native=amd64 ;;
  *) native= ;;
esac
if [[ "$arch" != "$native" && "${CFVL_WEBRTC_ALLOW_EMULATION:-0}" != 1 ]]; then
  echo "error: the Docker daemon runs ${native:-another architecture}, not" \
       "$arch: build $arch on a native $arch host (docs/webrtc-patch.md)" >&2
  exit 1
fi
if [[ -e /usr/lib/cuttlefish-common && "${CFVL_ALLOW_CUTTLEFISH_HOST:-0}" != 1 ]]; then
  echo "error: cuttlefish-base is installed here: this looks like a" \
       "Cuttlefish host, not a build host (CFVL_ALLOW_CUTTLEFISH_HOST=1" \
       "overrides)" >&2
  exit 1
fi
if [[ "$lockfile_mode" == pinned && ! -f "$repo/build/webrtc/MODULE.bazel.lock" ]]; then
  echo "error: no build/webrtc/MODULE.bazel.lock: run with --update-lockfile" \
       "to create it" >&2
  exit 1
fi

# Two series, applied in this order: the compatibility patches (CUDA driver
# declarations from nv-codec-headers), then the VirtualLTE patches.
shopt -s nullglob
compat_patches=("$repo"/patches/webrtc-compat/*.patch)
vlte_patches=("$repo"/patches/webrtc/*.patch)
shopt -u nullglob
[[ ${#compat_patches[@]} -gt 0 ]] || { echo "error: no patch in patches/webrtc-compat" >&2; exit 1; }
[[ ${#vlte_patches[@]} -gt 0 ]] || { echo "error: no patch in patches/webrtc" >&2; exit 1; }
patches=("${compat_patches[@]}" "${vlte_patches[@]}")

# The series must carry the modem's call_audio_state.h unchanged.
"$repo/scripts/check-call-audio-state-header.sh"

# --- Upstream source at the pinned commit.
rm -rf "$src"
mkdir -p "$src"
if [[ -d "$upstream" ]]; then
  checkout=$upstream
else
  checkout=$work/upstream.git
  if [[ ! -d "$checkout" ]]; then
    git clone --quiet --bare --depth 1 --branch "$UPSTREAM_TAG" \
      "$upstream" "$checkout"
  fi
fi
commit=$(git -C "$checkout" rev-parse --verify --quiet \
  "refs/tags/$UPSTREAM_TAG^{commit}" || true)
if [[ "$commit" != "$UPSTREAM_COMMIT" ]]; then
  echo "error: tag $UPSTREAM_TAG of $upstream is ${commit:-missing}," \
       "not $UPSTREAM_COMMIT" >&2
  exit 1
fi
git -C "$checkout" archive --format=tar "$UPSTREAM_COMMIT" | tar -x -C "$src"

# --- The patches, compat then VirtualLTE, each series in name order. Any
# patch that does not apply is fatal.
# The tree is not a Git repository; the ceiling keeps git apply from taking
# this repository, around out/, for it.
for patch in "${patches[@]}"; do
  (cd "$src" && GIT_CEILING_DIRECTORIES="$work" git apply --whitespace=nowarn "$patch")
done
"$repo/scripts/check-call-audio-state-header.sh" "$src"

# --- Build image. A replaced image is removed by its ID.
old_image=$(docker image inspect --format '{{.Id}}' "$IMAGE" 2>/dev/null || true)
docker build --platform "linux/$arch" -t "$IMAGE" \
  -f "$repo/build/docker/webrtc.Dockerfile" "$repo/build/docker"
image=$(docker image inspect --format '{{.Id}}' "$IMAGE")
if [[ -n "$old_image" && "$old_image" != "$image" ]]; then
  docker rmi "$old_image" || echo "warning: could not remove the replaced" \
    "image $old_image" >&2
fi
base_image=$(sed -n 's/^FROM //p' "$repo/build/docker/webrtc.Dockerfile" | head -n 1)
debian_snapshot=$(docker run --rm --name "cfvl-webrtc-snapshot-$arch" \
  --platform "linux/$arch" "$IMAGE" cat /opt/debian-snapshot.txt)

docker volume create "$CACHE_VOLUME" > /dev/null

# --- Build and test.
rm -rf "$out"
mkdir -p "$out"
start=$(date +%s)
status=0
docker run --rm --name "cfvl-webrtc-build-$arch" --platform "linux/$arch" \
  -e CFVL_UPSTREAM_COMMIT="$UPSTREAM_COMMIT" \
  -e CFVL_WEBRTC_TESTS=1 \
  -e CFVL_LOCKFILE_MODE="$lockfile_mode" \
  -e CFVL_BUILD_IMAGE="$image" \
  -e CFVL_HOST_UID="$(id -u)" -e CFVL_HOST_GID="$(id -g)" \
  -v "$CACHE_VOLUME:/root/.cache" \
  -v "$src:/src:ro" -v "$repo:/cfvl:ro" -v "$out:/out" \
  "$IMAGE" /cfvl/scripts/container-build-webrtc.sh || status=$?
end=$(date +%s)

# --- Records.
{
  # The provenance is the official repository: the commit is the one the
  # source pins (compat/manifest.json.in), checked above against the tag,
  # whatever clone it was fetched from.
  echo "upstream: $OFFICIAL_UPSTREAM"
  echo "fetched from: $upstream"
  echo "upstream tag: $UPSTREAM_TAG"
  echo "upstream commit: $UPSTREAM_COMMIT"
  dirty=$(git -C "$repo" status --porcelain -- patches build scripts src)
  echo "cuttlefish-virtuallte commit: $(git -C "$repo" rev-parse HEAD)${dirty:+ (with uncommitted changes)}"
  # In the order applied: patches/webrtc-compat/ first, then patches/webrtc/.
  echo "patches:"
  for patch in "${patches[@]}"; do
    (cd "$repo" && sha256sum "${patch#"$repo"/}" | sed 's/^/  /')
  done
  echo "call_audio_state.h: $(sha256sum "$repo/src/cuttlefish/host/libs/modem_call_audio/call_audio_state.h" | cut -d' ' -f1)"
  echo "bazel: $(cat "$out/bazel-version.txt" 2>/dev/null || echo unknown)"
  echo "build image: $IMAGE $image"
  echo "base image: $base_image"
  echo "debian snapshot: $debian_snapshot"
  echo "bazel cache: $(cat "$out/cache-status.txt" 2>/dev/null || echo unknown)"
  echo "lockfile: $lockfile_mode, $(head -n 1 "$out/lockfile-status.txt" 2>/dev/null || echo unknown)"
  if [[ -f "$out/MODULE.bazel.lock" ]]; then
    echo "MODULE.bazel.lock: $(sha256sum "$out/MODULE.bazel.lock" | cut -d' ' -f1)"
  fi
  echo "architecture: $arch"
  echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "build and test time: $((end - start)) s"
  echo "status: $status"
  echo "webRTC build id: $(cat "$out/build-id.txt" 2>/dev/null || echo unknown)"
  echo "tests: $(grep -E '^Executed [0-9]+ out of [0-9]+ tests?' "$out/test.log" 2>/dev/null | tail -n 1 || echo unknown)"
  echo "bazel flags:"
  sed 's/^/  /' "$out/bazel-flags.txt" 2>/dev/null || true
} > "$out/build-info.txt"

if [[ $status -ne 0 ]]; then
  echo "error: the webRTC build or its tests failed (status $status); see" \
       "$out/build.log, $out/test.log" >&2
  exit "$status"
fi
(cd "$out" && sha256sum webRTC > SHA256SUMS)
echo "webRTC for $arch: $out/webRTC ($((end - start)) s)"
grep -E "^Executed|tests? pass|fail" "$out/test.log" | tail -n 3 || true
