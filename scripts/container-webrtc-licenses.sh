#!/bin/bash
# Runs inside the cfvl-webrtc-build image (see scripts/webrtc-licenses.sh),
# with no network, on the Bazel cache a scripts/build-webrtc.sh run left.
#
#   /src          the patched Cuttlefish tree of that build (read-only)
#   /cfvl         this repository (read-only)
#   /root/.cache  the cfvl-webrtc-bazel-cache volume
#   /out          graph.txt, repos.txt and texts/<repo>/<path>
#
# 1. The dependency graph of //cuttlefish/host/frontend/webrtc:webRTC as
#    built (cquery, -c opt, the pinned lockfile), without the tools that only
#    run during the build (--notool_deps), with canonical repository names.
# 2. For every external repository with a source file in that graph: the
#    licence files (LICENSE*, LICENCE*, COPYING*, COPYRIGHT*, NOTICE*,
#    PATENTS*, README.ijg, but no source file, and those under a top-level
#    doc/, docs/ or LICENSES/) found in the directories that hold those
#    source files and in every directory above them up to the repository's
#    root.
# 3. The version and origin of each of those repositories, for the SBOM
#    (scripts/webrtc-components.py): components.tsv.
set -euo pipefail

work=/work/android-cuttlefish
rm -rf "$work"
mkdir -p "$(dirname "$work")"
cp -a /src "$work"
cp /cfvl/build/webrtc/MODULE.bazel.lock "$work/base/cvd/MODULE.bazel.lock"
export DISABLE_BAZEL_WRAPPER=1
cd "$work/base/cvd"

bazel cquery --lockfile_mode=error -c opt --notool_deps --consistent_labels \
  'deps(//cuttlefish/host/frontend/webrtc:webRTC)' --output=label_kind \
  > /out/graph.txt 2> /out/cquery.log
external=$(bazel info output_base 2>/dev/null)/external

# "source file @@<repo>//<package>:<name> (null)" -> "<repo> <package>/<name>"
awk '$1 == "source" && $2 == "file" {print $3}' /out/graph.txt \
  | sed -nE 's|^@@([^/]+)//([^:]*):(.*)$|\1 \2/\3|p' \
  | sed -E 's| /| |' > /out/sources.txt
cut -d' ' -f1 /out/sources.txt | sort | uniq -c \
  | awk '{print $2, $1}' > /out/repos.txt

is_licence() {
  case "${1,,}" in
    *.c|*.cc|*.cpp|*.h|*.hpp|*.inc|*.py|*.go|*.rs|*.bzl|*.bazel) return 1 ;;
    licen[cs]e*|copying*|copyright*|notice*|patents*|readme.ijg) return 0 ;;
  esac
  return 1
}

mkdir -p /out/texts
while read -r repo _; do
  root=$external/$repo
  [[ -d "$root" ]] || continue
  # Every directory holding a source file of the graph, and its ancestors.
  awk -v r="$repo" '$1 == r {print $2}' /out/sources.txt \
    | while read -r path; do
        dir=$(dirname "$path")
        while :; do
          echo "$dir"
          [[ "$dir" == . ]] && break
          dir=$(dirname "$dir")
        done
      done | sort -u > /tmp/dirs
  for d in doc docs LICENSES licenses; do
    [[ -d "$root/$d" ]] && echo "$d" >> /tmp/dirs
  done
  sort -u /tmp/dirs | while read -r dir; do
    for f in "$root/$dir"/*; do
      [[ -f "$f" ]] || continue
      name=$(basename "$f")
      if is_licence "$name" || [[ "$dir" =~ ^(doc|docs|LICENSES|licenses)$ && "${name,,}" =~ (licen|copying|ftl|gpl) ]]; then
        rel=${f#"$root"/}
        mkdir -p "/out/texts/$repo/$(dirname "$rel")"
        cp "$f" "/out/texts/$repo/$rel"
      fi
    done
  done
done < /out/repos.txt

python3 -I /cfvl/scripts/webrtc-components.py /out/repos.txt \
  "$work/base/cvd/MODULE.bazel.lock" "$work/base/cvd" \
  "$(bazel info repository_cache 2>/dev/null)" \
  "$(dpkg-query -W -f='${Version}' libasound2-dev)" > /out/components.tsv

chown -R "${CFVL_HOST_UID:-0}:${CFVL_HOST_GID:-0}" /out
