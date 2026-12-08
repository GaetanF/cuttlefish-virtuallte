#!/bin/bash
# Runs inside the cfvl-webrtc-build image (see scripts/build-webrtc.sh).
#
#   /src     the patched Cuttlefish tree (read-only)
#   /cfvl    this repository (read-only)
#   /out     webRTC, test reports and build records
#   /root/.cache  the cfvl-webrtc-bazel-cache volume (Bazel's output base,
#                 repository cache and fetched dependencies)
#
# Environment: CFVL_UPSTREAM_COMMIT (the stamp), CFVL_WEBRTC_TESTS (1: run
# the tests, the default), CFVL_LOCKFILE_MODE (pinned, the default: resolve
# exactly to /cfvl/build/webrtc/MODULE.bazel.lock; update: let Bazel update
# it), CFVL_BUILD_IMAGE (the image ID: the cache is emptied when it
# changes), CFVL_HOST_UID and CFVL_HOST_GID (owner of /out).
set -euo pipefail

: "${CFVL_UPSTREAM_COMMIT:?}"
tests=${CFVL_WEBRTC_TESTS:-1}
lockfile_mode=${CFVL_LOCKFILE_MODE:-pinned}
pinned_lockfile=/cfvl/build/webrtc/MODULE.bazel.lock

# A fixed path, so that Bazel's output base in the cache volume (keyed by the
# workspace path) is reused from one build to the next.
work=/work/android-cuttlefish
rm -rf "$work"
mkdir -p "$(dirname "$work")"
cp -a /src "$work"

# Upstream does not commit MODULE.bazel.lock (it is in .gitignore): the one
# this repository pins was produced by this recipe. With it, Bazel must
# resolve every module and module extension exactly as recorded
# (--lockfile_mode=error).
case "$lockfile_mode" in
  pinned)
    cp "$pinned_lockfile" "$work/base/cvd/MODULE.bazel.lock"
    lockfile_flag=--lockfile_mode=error ;;
  update)
    if [[ -f "$pinned_lockfile" ]]; then
      cp "$pinned_lockfile" "$work/base/cvd/MODULE.bazel.lock"
    fi
    lockfile_flag=--lockfile_mode=update ;;
  *) echo "unknown CFVL_LOCKFILE_MODE: $lockfile_mode" >&2; exit 1 ;;
esac

# base/cvd/tools/bazel would download Bazel again, unverified: run the Bazel
# that bazelisk installed in the image instead (the same version, from
# .bazelversion).
export DISABLE_BAZEL_WRAPPER=1

# Bazel does not track the image's system headers and libraries: a build in
# another image must not reuse what the cache holds from this one.
image_stamp=/root/.cache/cfvl-build-image
if [[ -n "${CFVL_BUILD_IMAGE:-}" && "$(cat "$image_stamp" 2>/dev/null)" != "$CFVL_BUILD_IMAGE" ]]; then
  (cd "$work/base/cvd" && bazel clean --expunge) > /out/clean.log 2>&1
  echo "emptied: the build image changed" > /out/cache-status.txt
  echo "$CFVL_BUILD_IMAGE" > "$image_stamp"
else
  echo "reused: same build image" > /out/cache-status.txt
fi

# The flags of upstream's cuttlefish-base build (base/debian/rules at
# v1.57.15, run by debuild from base/):
# - dpkg-buildflags turned into Bazel options. Like debian/rules, drop -g and
#   -O* from CFLAGS and CXXFLAGS when Bazel's default compilation mode is
#   fastbuild, -O* when it is dbg, nothing when it is opt; keep unstripped
#   DWARF 4 only when -g is kept;
# - a SHA-1 build id, -c opt, local spawns, the workspace status stamp
#   (scripts/webrtc-stamp-helper.sh) and the clang-tidy tag filter.
cd "$work/base/cvd"
bazel build "$lockfile_flag" //:build_compilation_mode_txt \
  > /out/compilation-mode.log 2>&1
default_mode=$(cat bazel-bin/build/compilation_mode.txt)
case "$default_mode" in
  fastbuild) filters=(-g '-O*') ;;
  dbg) filters=('-O*') ;;
  opt) filters=() ;;
  *) echo "unexpected default compilation mode: $default_mode" >&2; exit 1 ;;
esac
filtered() {
  local flag pattern
  for flag in "$@"; do
    for pattern in "${filters[@]}"; do
      # shellcheck disable=SC2053
      [[ "$flag" == $pattern ]] && continue 2
    done
    printf '%s\n' "$flag"
  done
}
cd "$work/base"
read -r -a cflags <<<"$(dpkg-buildflags --get CFLAGS)"
read -r -a cxxflags <<<"$(dpkg-buildflags --get CXXFLAGS)"
read -r -a ldflags <<<"$(dpkg-buildflags --get LDFLAGS)"
cd "$work/base/cvd"
bazel_flags=()
while read -r f; do bazel_flags+=("--conlyopt=$f"); done < <(filtered "${cflags[@]}")
keep_debug=1
for pattern in "${filters[@]}"; do [[ "$pattern" == -g ]] && keep_debug=0; done
if [[ $keep_debug == 1 ]]; then
  bazel_flags+=(--strip=never --copt=-gdwarf-4)
fi
while read -r f; do bazel_flags+=("--cxxopt=$f"); done < <(filtered "${cxxflags[@]}")
for f in "${ldflags[@]}"; do bazel_flags+=("--linkopt=$f"); done
bazel_flags+=(
  "$lockfile_flag"
  --linkopt=-Wl,--build-id=sha1
  -c opt
  --spawn_strategy=local
  --workspace_status_command=/cfvl/scripts/webrtc-stamp-helper.sh
  --build_tag_filters=-clang-tidy
)

echo "default compilation mode: $default_mode" > /out/bazel-flags.txt
printf '%s\n' "${bazel_flags[@]}" >> /out/bazel-flags.txt
bazel --version > /out/bazel-version.txt

set +e
bazel build "${bazel_flags[@]}" //cuttlefish/host/frontend/webrtc:webRTC \
  2>&1 | tee /out/build.log
status=${PIPESTATUS[0]}
set -e
if [[ $status -eq 0 ]]; then
  install -m 0755 bazel-bin/cuttlefish/host/frontend/webrtc/webRTC /out/webRTC
  ldd /out/webRTC > /out/ldd.txt
  # What identifies the binary once stripped.
  readelf -n /out/webRTC | sed -n 's/^ *Build ID: //p' > /out/build-id.txt
fi

if [[ $status -eq 0 && "$tests" == 1 ]]; then
  # Every test of the webRTC package: upstream's and the call audio ones,
  # run again even when Bazel holds a result for them.
  set +e
  bazel test "${bazel_flags[@]}" --nocache_test_results \
    //cuttlefish/host/frontend/webrtc/... \
    2>&1 | tee /out/test.log
  status=${PIPESTATUS[0]}
  set -e
  rm -rf /out/testlogs
  mkdir -p /out/testlogs
  [[ -d bazel-testlogs ]] && (cd bazel-testlogs && find cuttlefish/host/frontend/webrtc \
     \( -name test.xml -o -name test.log \) -print0 \
     | xargs -0 -r cp --parents -t /out/testlogs)
fi

# The lockfile the build resolved to, and whether it is the pinned one.
cp MODULE.bazel.lock /out/MODULE.bazel.lock
if [[ ! -f "$pinned_lockfile" ]]; then
  echo "created (no pinned lockfile)" > /out/lockfile-status.txt
elif cmp -s "$pinned_lockfile" MODULE.bazel.lock; then
  echo "identical to build/webrtc/MODULE.bazel.lock" > /out/lockfile-status.txt
else
  { echo "differs from build/webrtc/MODULE.bazel.lock";
    diff -u "$pinned_lockfile" MODULE.bazel.lock || true; } \
    > /out/lockfile-status.txt
fi
dpkg-query -W > /out/packages.txt

if [[ -n "${CFVL_HOST_UID:-}" ]]; then
  chown -R "$CFVL_HOST_UID:${CFVL_HOST_GID:-$CFVL_HOST_UID}" /out
fi
exit "$status"
