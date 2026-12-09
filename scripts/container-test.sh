#!/bin/bash
# Runs inside a cfvl-build or cfvl-test image (see scripts/test.sh). Source in
# /src (read-only), build tree and reports in /out.
#
#   container-test.sh        builds, then runs every test but those labelled
#                            "root", as the calling user
#   container-test.sh root   runs the tests labelled "root" in the build tree
#                            the first pass left, as root (ctest-root.log)
set -euo pipefail

if [[ "${1:-}" == root ]]; then
  if [[ "$(id -u)" != 0 ]]; then
    echo "container-test.sh root: must run as root" >&2
    exit 1
  fi
  export GTEST_OUTPUT=xml:/out/gtest/
  cd /out/build
  set +e
  ctest --output-on-failure --no-tests=error -L root 2>&1 \
    | tee /out/ctest-root.log
  status=${PIPESTATUS[0]}
  set -e
  # Root wrote into /out: give it back to the caller of scripts/test.sh. A
  # failure is reported, and fails a passing run; ctest's failure stays the
  # exit status.
  if [[ -n "${CFVL_OUT_OWNER:-}" ]] && ! chown -R "$CFVL_OUT_OWNER" /out; then
    echo "container-test.sh root: cannot give /out back to" \
      "$CFVL_OUT_OWNER (chown -R failed)" >&2
    [[ $status -ne 0 ]] || status=1
  fi
  exit "$status"
fi

# The release build flags (scripts/container-build.sh): the tests check the
# code as it is shipped.
export CFLAGS="$(dpkg-buildflags --get CFLAGS)"
export CXXFLAGS="$(dpkg-buildflags --get CXXFLAGS)"
export CPPFLAGS="$(dpkg-buildflags --get CPPFLAGS)"
export LDFLAGS="$(dpkg-buildflags --get LDFLAGS) -Wl,--build-id=sha1"
CFLAGS="$CPPFLAGS $CFLAGS"
CXXFLAGS="$CPPFLAGS $CXXFLAGS"

cmake -S /src -B /out/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=ON
cmake --build /out/build

# Versions of the libraries the tests run against.
{
  for pkg in libmbim-glib4 libtinyxml2-dev libfmt-dev libgtest-dev \
             libjsoncpp-dev libglib2.0-dev; do
    echo "$pkg $(dpkg-query -W -f='${Version}' "$pkg")"
  done
  echo "pkg-config mbim-glib $(pkg-config --modversion mbim-glib)"
  echo "compiler $("${CXX:-c++}" --version | head -n 1)"
} > /out/versions.txt
dpkg-query -W > /out/packages.txt

# One gtest XML report per test binary, with its test case counts.
rm -rf /out/gtest
export GTEST_OUTPUT=xml:/out/gtest/
cd /out/build
ctest --output-on-failure --no-tests=error -LE root -j "${CFVL_TEST_JOBS:-$(nproc)}" 2>&1 \
  | tee /out/ctest.log
exit "${PIPESTATUS[0]}"
