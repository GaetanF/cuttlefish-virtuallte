#!/bin/bash
# Runs inside a cfvl-build image as root (see scripts/package.sh). The
# source tarball is /source.tar, the prebuilt webRTC /webrtc (read-only);
# results go to /out/result, and only when every step passed.
#
# Root prepares /build and gives /out back; dpkg-buildpackage, the checks
# and lintian run as the caller's uid (CFVL_UID, CFVL_GID).
set -euo pipefail

fail() { echo "container-package: ERROR: $*" >&2; exit 1; }
give_back() { chown -R "$CFVL_UID:$CFVL_GID" /out; }
trap give_back EXIT

case "${CFVL_DISTRO:-}" in
  bookworm) number=12 ;;
  trixie) number=13 ;;
  *) fail "CFVL_DISTRO must be bookworm or trixie" ;;
esac
arch=$(dpkg --print-architecture)
version=0.1.0~cf1.57.15+deb${number}u1

mkdir -p /build/src
tar -xf /source.tar -C /build/src
cd /build/src

# One changelog entry per release: debian/changelog carries bookworm's; a
# build for another release adds its own entry on top, dated one minute
# after it, so that a rebuild of one source gives the same SOURCE_DATE_EPOCH.
if [[ "$(dpkg-parsechangelog -SVersion)" != "$version" ]]; then
  date=$(LC_ALL=C date -u -R -d "@$(( $(dpkg-parsechangelog -STimestamp) + 60 ))")
  {
    echo "cuttlefish-virtuallte ($version) $CFVL_DISTRO; urgency=medium"
    echo
    echo "  * Build for Debian $number ($CFVL_DISTRO), from the same source."
    echo
    echo " -- $(dpkg-parsechangelog -SMaintainer)  $date"
    echo
    cat debian/changelog
  } > debian/changelog.new
  mv debian/changelog.new debian/changelog
fi
[[ "$(dpkg-parsechangelog -SVersion)" == "$version" ]] \
  || fail "debian/changelog: version $(dpkg-parsechangelog -SVersion), expected $version"
[[ "$(dpkg-parsechangelog -SDistribution)" == "$CFVL_DISTRO" ]] \
  || fail "debian/changelog: distribution $(dpkg-parsechangelog -SDistribution), expected $CFVL_DISTRO"
echo "$CFVL_SOURCE_REVISION" > debian/source-revision

chown -R "$CFVL_UID:$CFVL_GID" /build
as_user() {
  setpriv --reuid="$CFVL_UID" --regid="$CFVL_GID" --clear-groups \
    env HOME=/build "$@"
}

export CFVL_WEBRTC_DIR=/webrtc
export DEB_BUILD_OPTIONS="parallel=$(nproc)${DEB_BUILD_OPTIONS:+ $DEB_BUILD_OPTIONS}"
echo "=== dpkg-buildpackage $version ($CFVL_DISTRO, $arch; DEB_BUILD_OPTIONS=$DEB_BUILD_OPTIONS)"
as_user dpkg-buildpackage -b -us -uc 2>&1 | tee /build/build.log

cd /build
deb=cuttlefish-virtuallte_${version}_${arch}.deb
dbgsym=cuttlefish-virtuallte-dbgsym_${version}_${arch}.deb
for f in "$deb" "$dbgsym" "cuttlefish-virtuallte_${version}_${arch}.buildinfo" \
         "cuttlefish-virtuallte_${version}_${arch}.changes"; do
  [[ -f "$f" ]] || fail "dpkg-buildpackage made no $f"
done

echo "=== checks of the shipped files"
as_user /build/src/scripts/check-package.sh "$deb" "$dbgsym" /build/src \
  "$version" /webrtc/build-info.txt 2>&1 | tee /build/check.log

echo "=== embedded libraries"
# Every library lintian finds embedded (overridden or not) must be in the
# webRTC licence inventory, build/webrtc/licenses.txt (docs/licenses.md).
known=$(awk '!/^#/ && NF && $4 != "-" {print $4}' src/build/webrtc/licenses.txt | tr ',' '\n' | sort -u)
found=$(as_user lintian --tags embedded-library --show-overrides "$deb" \
  | sed -nE 's/^[EWIO]: [^ ]+: embedded-library ([^ ]+) .*/\1/p' | sort -u)
echo "lintian finds embedded:" $found
unlisted=$(comm -13 <(echo "$known") <(echo "$found"))
[[ -z "$unlisted" ]] \
  || fail "lintian finds embedded libraries the licence inventory does not list: $unlisted (build/webrtc/licenses.txt, docs/licenses.md)"

echo "=== lintian"
# Errors fail the build; warnings and lower are reported (lintian.txt).
as_user lintian --info --display-info --pedantic --fail-on error \
  "cuttlefish-virtuallte_${version}_${arch}.changes" 2>&1 | tee /build/lintian.txt

mkdir -p /out/result
cp "$deb" "$dbgsym" "cuttlefish-virtuallte_${version}_${arch}.buildinfo" \
  "cuttlefish-virtuallte_${version}_${arch}.changes" \
  build.log check.log lintian.txt /out/result/
dpkg-deb -c "$deb" > /out/result/contents.txt
dpkg-deb -I "$deb" > /out/result/control.txt
