#!/bin/bash
# Runs inside a cfvl-build image (see scripts/build.sh). Source in /src
# (read-only), build tree and binary in /out.
set -euo pipefail

# Debian's default build flags (hardening, debug info), as the upstream
# Cuttlefish packages get them from dpkg-buildflags.
export CFLAGS="$(dpkg-buildflags --get CFLAGS)"
export CXXFLAGS="$(dpkg-buildflags --get CXXFLAGS)"
export CPPFLAGS="$(dpkg-buildflags --get CPPFLAGS)"
export LDFLAGS="$(dpkg-buildflags --get LDFLAGS) -Wl,--build-id=sha1"
CFLAGS="$CPPFLAGS $CFLAGS"
CXXFLAGS="$CPPFLAGS $CXXFLAGS"

cmake -S /src -B /out/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build /out/build --target modem-mbim
cp /out/build/modem_simulator /out/modem_simulator
# Shared libraries the binary needs at run time (Abseil is linked in).
ldd /out/modem_simulator > /out/ldd.txt
# Versions of the toolchain and libraries of the image used for this build.
dpkg-query -W > /out/packages.txt
