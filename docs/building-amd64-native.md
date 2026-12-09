# Building amd64 natively

The modem builds and tests for amd64 under emulation on an arm64 host, but
two things need a native amd64 host, and so does the amd64 Debian package,
which contains webRTC:

- **webRTC.** Its Bazel build (`scripts/build-webrtc.sh`) does not complete
  under emulation; the script refuses to try.
- **The sandbox tests.** Under qemu-user or Rosetta, seccomp does not apply
  faithfully to the emulated system calls, so `scripts/test.sh` lets the
  sandbox tests skip there and a pass proves nothing (`docs/sandbox.md`). On
  a native host they are required: they fail, never skip, when Landlock or
  seccomp is missing.

So amd64 artefacts are built on a **dedicated amd64 Debian build host**. That
host is never the Android VM that runs Cuttlefish: the build needs Docker,
network access for Bazel, and tens of gigabytes of images and caches that
have no place there. `scripts/build-all-native.sh` refuses to run where
`cuttlefish-base` is installed (`/usr/lib/cuttlefish-common` exists) unless
`CFVL_ALLOW_CUTTLEFISH_HOST=1`.

## Host prerequisites

| | |
|---|---|
| OS | Debian 12 (bookworm) or 13 (trixie), amd64, on a VM or bare metal. Any Linux distribution with the items below works; Debian is what this was written for. |
| Docker | Docker Engine with BuildKit (Debian's `docker.io`, or Docker's `docker-ce`), the daemon of the host's own architecture. The user running the scripts is in the `docker` group. |
| Kernel | Landlock enabled: `landlock` appears in `/sys/kernel/security/lsm` (Debian 12's and 13's kernels have it). If it is missing, add `lsm=landlock,` before the listed modules on the kernel command line. seccomp filter support (`CONFIG_SECCOMP_FILTER`, in every Debian kernel). Containers use the host kernel, so these apply to the tests too. |
| CPU | 8 cores or more. The arm64 build here took about 6 minutes for webRTC and 3 for the modem tests on 16 cores. |
| RAM | 16 GB at least, 32 GB recommended: Bazel runs one compiler per core. |
| Disk | 40 GB free for Docker: the build images (about 1 GB each for `cfvl-build:bookworm` and `cfvl-build:trixie`, 1.4 GB for `cfvl-webrtc-build:bookworm`), the Bazel cache volume `cfvl-webrtc-bazel-cache` (13 GB after one build with its tests), and the `out/` trees. |
| Network | Outgoing HTTPS for the image builds (`mirror.gcr.io`, Docker Hub, `deb.debian.org` for the modem's images, `github.com`), outgoing HTTP to `snapshot.debian.org` for the webRTC image's apt packages, git over HTTPS to `github.com` for the upstream source (unless `--upstream` names a local clone), and HTTPS for Bazel during the webRTC build (the Bazel Central Registry, `github.com`, `storage.googleapis.com` and the other hosts `MODULE.bazel` names). The modem builds and tests run with no network. |
| Tools | `git`, `bash`, coreutils (`sha256sum`). |

## Running it

```
git clone <cuttlefish-virtuallte> && cd cuttlefish-virtuallte
scripts/build-all-native.sh bookworm      # and/or trixie
```

The script checks that it runs on Linux, that the Docker daemon has the
host's architecture, that Landlock is enabled and that this is not a
Cuttlefish host. Then:

1. `scripts/build.sh <distro> amd64`: the modem, `out/<distro>-amd64/`;
2. `scripts/test.sh <distro> amd64`: the modem's unit tests, with the
   sandbox tests required (native), `out/test-<distro>-amd64/`;
3. `scripts/build-webrtc.sh amd64`: the patched webRTC and the tests of its
   Bazel package, `out/webrtc/amd64/` (see `docs/webrtc-patch.md`). It
   applies the compatibility patches (`patches/webrtc-compat/`: the CUDA
   driver declarations from nv-codec-headers, no NVIDIA CUDA toolkit) and
   then the VirtualLTE patches (`patches/webrtc/`), and `build-info.txt`
   lists both in that order. Among the tests, `cuda_driver_abi_test`
   checks at compile time, on amd64 itself, that those declarations have
   the CUDA driver ABI (so far checked for x86_64 by compiling the
   assertions with a cross compiler only). It is built on bookworm whatever
   `<distro>` is, as upstream builds `cuttlefish-base`; the binary runs on
   bookworm and trixie;
4. `scripts/webrtc-licenses.sh amd64`: the licence inventory of that
   webRTC, in check mode. The dependency graph of the amd64 build must be
   exactly `build/webrtc/licenses.txt` (made on arm64), with the same
   texts; any repository added or gone stops the script. Then review the
   graph for NVIDIA components as on arm64 (below);
5. `scripts/package.sh <distro> amd64`: the Debian package with that
   webRTC, `out/deb/<distro>-amd64/` (`docs/packaging.md`). It builds and
   runs the unit tests again inside the package build. The checkout must
   be committed: `package.sh` refuses uncommitted changes.

To get both releases' packages, run the script for `bookworm`, then
`scripts/package.sh trixie amd64` (webRTC is the same for both; running the
whole script for `trixie` also works, and rebuilds webRTC).

Then, with network access for apt, the install test of each package:
`scripts/package-install-test.sh <distro> amd64 <virtuallte_*_amd64.deb>`
(`docs/packaging.md`, "Tests of the package").

Any failure stops the script with a non-zero status. Options after the
distribution go to `build-webrtc.sh`, for example
`--upstream /path/to/android-cuttlefish` to use a local clone instead of
GitHub.

**Lockfile.** The webRTC build must resolve to
`build/webrtc/MODULE.bazel.lock`, which was produced on arm64. Its module
extension entries are all architecture-independent ("general"), so amd64 is
expected to resolve to it unchanged. If Bazel reports that the lockfile
needs updating on amd64, run `scripts/build-webrtc.sh amd64
--update-lockfile` once, check that `out/webrtc/amd64/MODULE.bazel.lock`
only adds entries, and commit it as `build/webrtc/MODULE.bazel.lock`; then
build arm64 again with it, so that both artefacts come from the same
lockfile (`docs/webrtc-patch.md`).

If step 4 fails, the amd64 graph differs from arm64's: run
`scripts/webrtc-licenses.sh amd64 --update` and review the change to
`build/webrtc/licenses/`, add or remove the repositories in
`build/webrtc/licenses.txt` and `debian/copyright`, and commit; the
package's lintian gate (`docs/licenses.md`) checks the result again. No
repository under an NVIDIA proprietary licence may appear: check with

```
grep -ciE 'cuda_cudart|rules_cuda|nvidia' out/webrtc/amd64/licenses/repos.txt   # 0
strings -n 6 out/webrtc/amd64/webRTC | grep -ciE 'End User License|cudart|CUDA Toolkit'   # 0
```

## Results to bring back

- `out/<distro>-amd64/modem_simulator` with `ldd.txt` and `packages.txt`;
- `out/test-<distro>-amd64/ctest.log` and `gtest/`;
- `out/webrtc/amd64/webRTC`, `SHA256SUMS`, `build-info.txt`, `test.log`,
  `testlogs/`, `ldd.txt`, and `licenses/` (the inventory run);
- `out/deb/<distro>-amd64/`: the `.deb`, the `-dbgsym` `.deb`,
  `.buildinfo`, `.changes`, `SHA256SUMS` and the logs (`build.log`,
  `check.log`, `lintian.txt`); `out/pkg-it-<distro>-amd64/` if the install
  test ran.

## Docker resources

The scripts create only `cfvl-*` resources: the images `cfvl-build:<distro>`
and `cfvl-webrtc-build:bookworm`, the volume `cfvl-webrtc-bazel-cache`, and
`--rm` containers named `cfvl-build-*`, `cfvl-test-*`,
`cfvl-webrtc-build-*`, `cfvl-webrtc-licenses-*`, `cfvl-pkg-*` and `cfvl-pkg-it-*` (the install test,
from the official `debian:<distro>` image). A rebuilt image replaces the old one, which
`build-webrtc.sh` removes by ID. Nothing is pruned; to free the space, remove
these by name.
