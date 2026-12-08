#!/bin/bash
# Bazel workspace status for the webRTC build (scripts/build-webrtc.sh), with
# the keys of upstream's base/stamp_helper.sh. The tree is an archive with
# patches applied, not upstream's Git checkout: the commit is the upstream
# commit the patches apply to, given by the build script. Runs in base/cvd.
set -euo pipefail
echo "STABLE_HEAD_COMMIT ${CFVL_UPSTREAM_COMMIT:?}"
echo "STABLE_CF_COMMON_VERSION $(dpkg-parsechangelog --file ../debian/changelog --show-field Version)"
