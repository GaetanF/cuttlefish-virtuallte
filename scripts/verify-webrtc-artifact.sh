#!/bin/bash
# Checks that a prebuilt webRTC (scripts/build-webrtc.sh's out/webrtc/<arch>/)
# is the one this source tree describes, before the package build installs
# it (debian/rules, docs/packaging.md):
#
#   verify-webrtc-artifact.sh <webrtc dir> <arch> <source tree>
#
# - webRTC's SHA-256 is the one SHA256SUMS lists;
# - build-info.txt says the build and its tests passed (status: 0), for
#   <arch>, from the upstream commit compat/manifest.json.in pins;
# - its "webRTC build id" is the binary's GNU build id;
# - the patches it lists are exactly patches/webrtc-compat/*.patch then
#   patches/webrtc/*.patch, in that order and with the same SHA-256, and its
#   call_audio_state.h is the modem's.
#
# On success it prints the fields the package records: sha256, build_id,
# upstream_commit, upstream_tag. Any mismatch is an error (exit 1).
set -euo pipefail

if [[ $# -ne 3 ]]; then
  echo "usage: $0 <webrtc dir> <arch> <source tree>" >&2
  exit 2
fi
dir=$1
arch=$2
src=$3
fail() { echo "verify-webrtc-artifact: ERROR: $*" >&2; exit 1; }

for f in webRTC SHA256SUMS build-info.txt; do
  [[ -f "$dir/$f" ]] || fail "$dir/$f is missing: run scripts/build-webrtc.sh $arch"
done
info=$dir/build-info.txt
field() {  # field <name>: the value of "<name>: <value>" in build-info.txt
  sed -n "s/^$1: //p" "$info" | head -n 1
}

sha=$(sha256sum "$dir/webRTC" | cut -d' ' -f1)
listed=$(awk '$2 == "webRTC" || $2 == "*webRTC" {print $1}' "$dir/SHA256SUMS")
[[ -n "$listed" ]] || fail "SHA256SUMS lists no webRTC"
[[ "$sha" == "$listed" ]] || fail "webRTC's SHA-256 is $sha, SHA256SUMS says $listed"

[[ "$(field status)" == 0 ]] || fail "build-info.txt: status is '$(field status)', not 0"
[[ "$(field architecture)" == "$arch" ]] \
  || fail "build-info.txt: architecture is '$(field architecture)', not $arch"

pinned=$(sed -n 's/^ *"commit": "\([0-9a-f]*\)".*/\1/p' "$src/compat/manifest.json.in" | head -n 1)
commit=$(field "upstream commit")
[[ -n "$pinned" ]] || fail "compat/manifest.json.in pins no upstream commit"
[[ "$commit" == "$pinned" ]] \
  || fail "build-info.txt: upstream commit $commit, the source pins $pinned"
tag=$(field "upstream tag")
# The provenance recorded is the official repository, not the clone used.
[[ "$(field upstream)" == https://github.com/google/android-cuttlefish ]] \
  || fail "build-info.txt: upstream is '$(field upstream)', not https://github.com/google/android-cuttlefish"

build_id=$(field "webRTC build id")
elf_id=$(readelf -n "$dir/webRTC" | sed -n 's/^ *Build ID: //p' | head -n 1)
[[ -n "$elf_id" ]] || fail "webRTC has no GNU build id"
[[ "$build_id" == "$elf_id" ]] \
  || fail "build-info.txt: webRTC build id $build_id, the binary's is $elf_id"

# The patch list of build-info.txt, in the order applied:
# "  <sha256>  patches/webrtc-compat/<name>", then "  <sha256>  patches/webrtc/<name>".
recorded=$(awk '$2 ~ /^patches\/webrtc(-compat)?\// {print $1 "  " $2}' "$info")
current=$(cd "$src" && sha256sum patches/webrtc-compat/*.patch patches/webrtc/*.patch)
grep -q '  patches/webrtc-compat/' <<<"$recorded" \
  || fail "build-info.txt lists no patch of patches/webrtc-compat"
grep -q '  patches/webrtc/' <<<"$recorded" \
  || fail "build-info.txt lists no patch of patches/webrtc"
if [[ "$recorded" != "$current" ]]; then
  diff <(echo "$recorded") <(echo "$current") >&2 || true
  fail "the patches webRTC was built with (<) are not patches/webrtc-compat then patches/webrtc (>)"
fi
header=$(sha256sum "$src/src/cuttlefish/host/libs/modem_call_audio/call_audio_state.h" | cut -d' ' -f1)
[[ "$(field call_audio_state.h)" == "$header" ]] \
  || fail "build-info.txt: call_audio_state.h $(field call_audio_state.h), the modem's is $header"

echo "sha256: $sha"
echo "build_id: $build_id"
echo "upstream_tag: $tag"
echo "upstream_commit: $commit"
