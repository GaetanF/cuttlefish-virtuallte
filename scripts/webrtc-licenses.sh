#!/bin/bash
# The licence inventory of what the prebuilt webRTC links statically
# (docs/licenses.md):
#
#   scripts/webrtc-licenses.sh <arm64|amd64> [--update]
#
# Needs the state a scripts/build-webrtc.sh run for <arch> leaves: the
# patched tree out/webrtc/work-<arch>/src and the Bazel cache volume
# cfvl-webrtc-bazel-cache. Runs with no network, in a throw-away container
# (--rm, named cfvl-webrtc-licenses-<arch>), and writes
# out/webrtc/<arch>/licenses/: graph.txt (the dependency graph), repos.txt
# (each repository with a source file in it, and how many), texts/ (the
# licence files found next to those source files) and components.tsv (each
# repository's version and origin, for the SBOM: scripts/webrtc-components.py).
#
# Then it compares with what the repository records, build/webrtc/licenses.txt
# (one line per repository: its licence, or why it is not in the binary) and
# the texts in build/webrtc/licenses/<name>/:
# - a repository of the graph missing from licenses.txt, or listed there but
#   no longer in the graph, is an error;
# - texts that differ are an error, unless --update, which copies the found
#   texts into build/webrtc/licenses/ (review the diff, then commit);
# - the same for components.tsv and build/webrtc/components.tsv.
set -euo pipefail

usage() {
  echo "usage: $0 <arm64|amd64> [--update]" >&2
  exit 2
}
[[ $# -ge 1 && $# -le 2 ]] || usage
arch=$1
update=0
case "$arch" in arm64|amd64) ;; *) usage ;; esac
if [[ $# -eq 2 ]]; then
  [[ "$2" == --update ]] || usage
  update=1
fi

repo=$(cd "$(dirname "$0")/.." && pwd)
src=$repo/out/webrtc/work-$arch/src
out=$repo/out/webrtc/$arch/licenses
inventory=$repo/build/webrtc/licenses.txt
texts=$repo/build/webrtc/licenses
[[ -d "$src/base/cvd" ]] || {
  echo "error: $src is missing: run scripts/build-webrtc.sh $arch first" >&2
  exit 1
}

# Emptied rather than recreated: a directory removed and made again just
# before the bind mount can leave the container on the removed one (seen
# with Docker Desktop's file sharing on macOS).
mkdir -p "$out"
find "$out" -mindepth 1 -delete
docker run --rm --name "cfvl-webrtc-licenses-$arch" --platform "linux/$arch" \
  --network none \
  -e CFVL_HOST_UID="$(id -u)" -e CFVL_HOST_GID="$(id -g)" \
  -v cfvl-webrtc-bazel-cache:/root/.cache \
  -v "$src:/src:ro" -v "$repo:/cfvl:ro" -v "$out:/out" \
  cfvl-webrtc-build:bookworm /cfvl/scripts/container-webrtc-licenses.sh

status=0
# licenses.txt: "<repo> <name> <kind> <lintian names> <licence>"
listed=$(awk '!/^#/ && NF {print $1}' "$inventory" | sort)
found=$(cut -d' ' -f1 "$out/repos.txt" | sort)
missing=$(comm -13 <(echo "$listed") <(echo "$found"))
stale=$(comm -23 <(echo "$listed") <(echo "$found"))
if [[ -n "$missing" ]]; then
  echo "error: in webRTC's graph but not in build/webrtc/licenses.txt:" $missing >&2
  status=1
fi
if [[ -n "$stale" ]]; then
  echo "error: in build/webrtc/licenses.txt but no longer in webRTC's graph:" $stale >&2
  status=1
fi

# The texts, by the name licenses.txt gives each repository.
while read -r r name kind _; do
  [[ "$r" == \#* || -z "$r" ]] && continue
  case "$kind" in
    excluded) continue ;;
    manual)
      if [[ -z "$(ls -A "$texts/$name" 2>/dev/null)" ]]; then
        echo "error: build/webrtc/licenses/$name has no text (written by hand: $r has none)" >&2
        status=1
      fi
      continue ;;
    auto) ;;
    *) echo "error: build/webrtc/licenses.txt: $r: unknown kind $kind" >&2; status=1; continue ;;
  esac
  if [[ ! -d "$out/texts/$r" ]]; then
    echo "error: no licence file found for $r: make it manual, with its text" >&2
    status=1
  elif [[ $update == 1 ]]; then
    rm -rf "${texts:?}/$name"
    mkdir -p "$texts/$name"
    cp -R "$out/texts/$r/." "$texts/$name/"
  elif ! diff -r "$out/texts/$r" "$texts/$name" >/dev/null 2>&1; then
    echo "error: the licence texts of $r differ from build/webrtc/licenses/$name (--update)" >&2
    status=1
  fi
done < "$inventory"

# The versions and origins the SBOM records (scripts/sbom.py).
if [[ $update == 1 ]]; then
  cp "$out/components.tsv" "$repo/build/webrtc/components.tsv"
elif ! diff -u "$repo/build/webrtc/components.tsv" "$out/components.tsv" >&2; then
  echo "error: the versions or origins of webRTC's repositories differ from build/webrtc/components.tsv (--update)" >&2
  status=1
fi

[[ $status -eq 0 ]] && echo "webRTC licence inventory: $(echo "$found" | wc -l) repositories, all listed"
exit $status
