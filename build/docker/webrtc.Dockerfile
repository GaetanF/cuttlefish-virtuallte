# Build environment for the patched webRTC frontend: image
# cfvl-webrtc-build:bookworm (scripts/build-webrtc.sh, docs/webrtc-patch.md).
#
# It reproduces the environment upstream builds cuttlefish-base in at
# v1.57.15 (tools/buildutils/cw/Containerfile, installbazel.sh and the
# Build-Depends of base/debian/control):
# - the same base image, debian:bookworm-20250811, pinned here by its
#   multi-arch index digest;
# - bazelisk v1.29.0 from its release .deb, verified by SHA256;
# - Bazel 8.5.1 (base/cvd/.bazelversion), fetched by bazelisk while the image
#   is built and verified by SHA256, so that a build runs the same Bazel
#   without downloading it;
# - the Build-Depends of cuttlefish-common, with libasound2-dev added for the
#   ALSA call audio bridge.
# Bazel's own toolchain (LLVM 19.1.7) and the C++ dependencies are fetched by
# Bazel during the build, at the versions MODULE.bazel.lock pins.
#
# The apt packages come from snapshot.debian.org at one fixed time,
# DEBIAN_SNAPSHOT (the day v1.57.15 was tagged), for bookworm,
# bookworm-updates and bookworm-security: the image's sources are replaced,
# so the live mirrors are never read, and the same base image and snapshot
# give the same package versions on every host and at any later date. A
# snapshot's Release files are past their Valid-Until date, which apt is told
# to accept; their signatures are still checked. Nothing is upgraded: the
# packages of the base image stay as they are unless an install needs a newer
# version from the snapshot. Each build records the versions in
# out/webrtc/<arch>/packages.txt.
FROM mirror.gcr.io/library/debian:bookworm-20250811@sha256:731dd1380d6a8d170a695dbeb17fe0eade0e1c29f654cf0a3a07f372191c3f4b

ARG BAZELISK_VERSION=v1.29.0
ARG BAZELISK_SHA256_amd64=186d78a20e1a64f59ba08987791a989892d142c9d3a9f9cc0c5c35e201f53924
ARG BAZELISK_SHA256_arm64=db8ada89c841afd2cb33db7d13aa98ea4fb14612579a8bae84722250caa84272
ARG BAZEL_VERSION=8.5.1
ARG BAZEL_SHA256_amd64=61d89402f0368e64b6c827be5de79d8e65382e8124c3cbb97325611a1851392e
ARG BAZEL_SHA256_arm64=b7f2a85595e8a87d54843bc656c1e379fd9b8c1b5f783dc41717c1d7eb7cc49f

ARG DEBIAN_SNAPSHOT=20261117T000000Z

ENV DEBIAN_FRONTEND=noninteractive
# Bazel binaries downloaded by bazelisk live in the image, not in the cache
# volume.
ENV BAZELISK_HOME=/opt/bazelisk

# http: the base image has no CA certificates; apt checks the signatures.
RUN rm -f /etc/apt/sources.list.d/debian.sources /etc/apt/sources.list \
 && printf '%s\n' \
      "deb http://snapshot.debian.org/archive/debian/${DEBIAN_SNAPSHOT} bookworm main" \
      "deb http://snapshot.debian.org/archive/debian/${DEBIAN_SNAPSHOT} bookworm-updates main" \
      "deb http://snapshot.debian.org/archive/debian-security/${DEBIAN_SNAPSHOT} bookworm-security main" \
      > /etc/apt/sources.list \
 && printf '%s\n' \
      'Acquire::Check-Valid-Until "false";' \
      'Acquire::Retries "5";' \
      > /etc/apt/apt.conf.d/99cfvl-snapshot \
 && echo "${DEBIAN_SNAPSHOT}" > /opt/debian-snapshot.txt \
 && apt-get update \
 && apt-get install -y --no-install-recommends \
      build-essential ca-certificates devscripts file sudo unzip wget zip \
      cmake config-package-dev debhelper dh-exec git libaom-dev libc6-dev \
      libcap-dev libclang-dev libcurl4-openssl-dev libfmt-dev libgflags-dev \
      libgoogle-glog-dev libgtest-dev libjsoncpp-dev liblzma-dev libopus-dev \
      libprotobuf-c-dev libprotobuf-dev libsrtp2-dev libssl-dev \
      libwayland-dev libxml2 libxml2-dev libz3-dev pkgconf \
      protobuf-compiler uuid-dev xxd \
      libasound2-dev python3 \
 && rm -rf /var/lib/apt/lists/*

RUN set -eu; \
    arch="$(dpkg --print-architecture)"; \
    case "$arch" in \
      amd64) bazelisk_sha="$BAZELISK_SHA256_amd64"; bazel_sha="$BAZEL_SHA256_amd64" ;; \
      arm64) bazelisk_sha="$BAZELISK_SHA256_arm64"; bazel_sha="$BAZEL_SHA256_arm64" ;; \
      *) echo "unsupported architecture $arch" >&2; exit 1 ;; \
    esac; \
    wget -q -O /tmp/bazelisk.deb \
      "https://github.com/bazelbuild/bazelisk/releases/download/${BAZELISK_VERSION}/bazelisk-${arch}.deb"; \
    echo "${bazelisk_sha}  /tmp/bazelisk.deb" | sha256sum -c -; \
    apt-get install -y /tmp/bazelisk.deb; \
    rm /tmp/bazelisk.deb; \
    cd /tmp; \
    USE_BAZEL_VERSION="$BAZEL_VERSION" BAZELISK_VERIFY_SHA256="$bazel_sha" \
      bazel --version | tee /opt/bazel-version.txt; \
    grep -qx "bazel ${BAZEL_VERSION}" /opt/bazel-version.txt; \
    chmod -R a+rX "$BAZELISK_HOME"
