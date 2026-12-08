#!/bin/bash
# Checks that the webRTC patch series (patches/webrtc/) carries
# cuttlefish/host/libs/modem_call_audio/call_audio_state.h byte-identical to
# the modem's copy in src/: the two ends of the call audio state channel must
# share one message format.
#
#   check-call-audio-state-header.sh [<patched tree>]
#
# With a tree (an upstream checkout with the series applied), its copy is
# compared. Without one, the series' copy is extracted by applying only that
# file's changes to an empty directory.
set -euo pipefail

repo=$(cd "$(dirname "$0")/.." && pwd)
ours=$repo/src/cuttlefish/host/libs/modem_call_audio/call_audio_state.h
rel=base/cvd/cuttlefish/host/libs/modem_call_audio/call_audio_state.h

if [[ $# -gt 1 ]]; then
  echo "usage: $0 [<patched tree>]" >&2
  exit 2
fi
if [[ $# -eq 1 ]]; then
  theirs=$1/$rel
else
  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' EXIT
  shopt -s nullglob
  patches=("$repo"/patches/webrtc/*.patch)
  if [[ ${#patches[@]} -eq 0 ]]; then
    echo "error: no patch in $repo/patches/webrtc" >&2
    exit 1
  fi
  for patch in "${patches[@]}"; do
    (cd "$tmp" && git apply --include="$rel" "$patch")
  done
  theirs=$tmp/$rel
fi

if [[ ! -f "$theirs" ]]; then
  echo "error: the webRTC patch series has no $rel" >&2
  exit 1
fi
if ! cmp -s "$ours" "$theirs"; then
  echo "error: $rel in the webRTC patch series differs from" \
       "src/cuttlefish/host/libs/modem_call_audio/call_audio_state.h:" >&2
  diff -u "$ours" "$theirs" >&2 || true
  exit 1
fi
echo "call_audio_state.h: the webRTC patch series and src/ are identical"
