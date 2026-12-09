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
cmake --build /out/build --target modem-mbim dispatch-modem dispatch-webrtc dispatch-sync \
  farm-tool compat-manifest
cp /out/build/modem_simulator /out/modem_simulator
mkdir -p /out/dispatch /out/compat /out/farm
cp /out/build/dispatch/modem_simulator /out/build/dispatch/webRTC \
  /out/build/dispatch/cuttlefish-virtuallte-sync /out/dispatch/
cp /out/build/farm/cuttlefish-virtuallte-farm /out/farm/
cp /out/build/compat/manifest.json /out/compat/manifest.json
# Shared libraries the binaries need at run time (Abseil is linked in; the
# dispatchers link libstdc++ and libgcc statically).
ldd /out/modem_simulator > /out/ldd.txt
ldd /out/dispatch/modem_simulator /out/dispatch/webRTC \
  /out/dispatch/cuttlefish-virtuallte-sync > /out/dispatch/ldd.txt
ldd /out/farm/cuttlefish-virtuallte-farm > /out/farm/ldd.txt
# Versions of the toolchain and libraries of the image used for this build.
dpkg-query -W > /out/packages.txt
