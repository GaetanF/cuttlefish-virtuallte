# Building

Everything is built and tested in Docker containers. Results go to `out/`,
which Git ignores.

| Command | Result |
|---|---|
| `scripts/build.sh <release> <arch>` | the modem, dispatchers, sync and farm tool, in `out/<release>-<arch>/` |
| `scripts/test.sh <release> <arch>` | the unit tests, in `out/test-<release>-<arch>/` |
| `scripts/build-webrtc.sh <arch>` | the patched webRTC, in `out/webrtc/<arch>/` |
| `scripts/package.sh <release> <arch>` | the Debian package, in `out/deb/<release>-<arch>/` |
| `scripts/build-all-native.sh ...` | all of it for one architecture, with the package tests |

`<release>` is `bookworm` or `trixie`, `<arch>` is `amd64` or `arm64`.

## Requirements

- Docker with BuildKit, and `git`. On Debian 13: `docker.io` and
  `docker-buildx`. On Debian 12, use Docker's own `docker-ce` packages.
- For webRTC and the packages: 8 cores, 16 GB of RAM (32 GB is better) and
  80 GB of disk, half of it for Docker, on a machine of the **target architecture**.
- Landlock in the host's kernel, for the sandbox tests.

**Emulation.** `build.sh` and `test.sh` run under emulation, for example amd64
on an Apple Silicon Mac, but seccomp and process tests are not reliable there.
The package build runs these tests, so build packages natively. webRTC does not
build under emulation at all.

Do not build on a Cuttlefish host. The webRTC and full builds refuse to.

## Unit tests

`scripts/test.sh` runs the tests twice: as a normal user, then as root for
those labelled `root`. On a native machine the sandbox tests are mandatory;
under emulation they may be skipped.

- `CFVL_TEST_JOBS=1` runs one test binary at a time, useful under emulation.
- `scripts/test.sh mbim131 <arch>` tests against libmbim 1.31.2.
- The MBIM device is always simulated. Changes to the modem also need a trial
  on a host with VirtualLTE and an Android guest.

The mobile data program has no dependency and can be tested directly:

```
python3 -I src/data/unittest/data_test.py src/data/cuttlefish-virtuallte-data
```

## Without Docker

On Debian, install the packages listed in `build/docker/Dockerfile.<release>`,
then:

```
CC=gcc CXX=g++ cmake -S . -B out/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out/build
ctest --test-dir out/build -LE root
```

On trixie use `CC=clang-19 CXX=clang++-19`. `scripts/container-build.sh` has
the exact release flags. `-DBUILD_TESTING=OFF` builds without the tests.

## webRTC

```
scripts/build-webrtc.sh amd64 [--upstream <android-cuttlefish clone>]
```

This is the only compilation that uses the network, through Bazel; the others need
it only to make their Docker image. The first run
downloads and compiles for a long time; the cache is kept in the Docker volume
`cfvl-webrtc-bazel-cache`. Rebuild it only when `patches/` or the Cuttlefish
version changes: `package.sh` reuses `out/webrtc/<arch>/` and checks that it
matches the sources. Details in [webrtc-patch.md](webrtc-patch.md).

## A full release build

On a dedicated Debian machine of the target architecture:

```
apt-get install -y docker.io docker-buildx git ca-certificates python3 dpkg-dev binutils
usermod -aG docker <user>          # then log in again
git config --global user.name "<name>"; git config --global user.email "<email>"

scripts/build-all-native.sh --dry-run <virtuallte .deb> <android-cuttlefish clone>
scripts/build-all-native.sh <virtuallte .deb> <android-cuttlefish clone>
```

The clone needs the tags `v1.57.15` and `v1.59.3`, and this repository must have
no uncommitted change. The script builds webRTC,
checks its licences, runs the unit tests, then builds and tests the packages of
both Debian releases. The results are in `out/native-<arch>/`: `summary.md`,
`SHA256SUMS` and the logs. It exits 0 only if everything passed.

If the licence step reports `NEW-ARCH INVENTORY` or a difference, see
[licenses.md](licenses.md#when-webrtc-is-rebuilt).

Docker's default AppArmor profile, active on Debian hosts, blocks the mounts
that systemd and piuparts need. If the lifecycle or piuparts test fails with
`226/NAMESPACE` or a refused mount, set
`CFVL_DOCKER_SECURITY_OPT=apparmor=unconfined`.

The scripts only create Docker objects named `cfvl-*` and never prune anything.

## Continuous integration

GitHub Actions uses the same scripts, on native amd64 and arm64 machines:

| Workflow | When | What |
|---|---|---|
| `ci.yml` | every push and pull request | checks and unit tests |
| `release.yml` | a tag `v*` | the same, then the packages and a draft release |
| `package.yml` | called by `release.yml` | webRTC, the four packages, their install and lifecycle tests |

Each release compiles webRTC, which is long. If a later step fails, run the failed
jobs again: the compiled webRTC is kept.

The package tests build VirtualLTE from its public repository, at the commit set in
`scripts/virtuallte-deb.sh`. No secret is needed.

## Toolchain

| Release | Compiler |
|---|---|
| bookworm | gcc 12 |
| trixie | clang 19, as upstream Cuttlefish |

- C++20, `-O2`, and Debian's hardening flags.
- Our code and the modem build with `-Wall -Werror`; vendored code without
  `-Werror`. With gcc, `-Wsign-compare` stays a warning because the imported
  modem code triggers it.
- Abseil and the Cuttlefish library subset are linked statically. The other
  libraries come from Debian.
- The dispatchers, sync, farm tool and CLI depend on glibc only. The build
  checks it.

The modem's binary must be a regular file named `modem_simulator`: Cuttlefish
uses the name of the executable in its log lines.
