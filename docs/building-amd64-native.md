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
scripts/build-all-native.sh --dry-run <virtuallte_*_amd64.deb> <android-cuttlefish clone>
scripts/build-all-native.sh <virtuallte_*_amd64.deb> <android-cuttlefish clone>
```

One run builds and qualifies the whole amd64 set, both releases.
`<virtuallte_*_amd64.deb>` is VirtualLTE's lab package of the same
architecture (the package tests install it); `<android-cuttlefish clone>`
is a Git clone of `google/android-cuttlefish` with the `v1.59.3` tag (the
compatibility check reads its sources). `--dry-run` prints every step and
its command and runs nothing. `--keep-scratch` keeps the scratch directory
of the upgrade packages, which is otherwise removed at exit when the run
made it with `mktemp -d`. Options after the two arguments go to
`build-webrtc.sh`, for example `--upstream /path/to/android-cuttlefish` to
fetch from a local clone instead of GitHub (`build-info.txt` still records
`https://github.com/google/android-cuttlefish` and the pinned commit, which
the clone must have).

The script checks that it runs on Linux, that the Docker daemon has the
host's architecture, that Landlock is enabled, that this is not a
Cuttlefish host, that both arguments exist, that the VirtualLTE package is
of the host's architecture (`dpkg-deb -f <deb> Architecture`, before
anything is built) and that the checkout is committed. Then, in this order:

1. `scripts/build-webrtc.sh amd64`: the patched webRTC and the tests of its
   Bazel package, `out/webrtc/amd64/` (see `docs/webrtc-patch.md`). It
   applies the compatibility patches (`patches/webrtc-compat/`: the CUDA
   driver declarations from nv-codec-headers, no NVIDIA CUDA toolkit) and
   then the VirtualLTE patches (`patches/webrtc/`), and `build-info.txt`
   lists both in that order. Among the tests, `cuda_driver_abi_test`
   checks at compile time, on amd64 itself, that those declarations have
   the CUDA driver ABI (so far checked for x86_64 by compiling the
   assertions with a cross compiler only). It is built on bookworm for both
   releases, as upstream builds `cuttlefish-base`;
2. `scripts/webrtc-licenses.sh amd64`: the licence inventory of that
   webRTC, in check mode. The dependency graph of the amd64 build must be
   exactly `build/webrtc/licenses.txt`, with the same texts and the same
   versions and origins (`build/webrtc/components.tsv`, for the SBOM), and
   exactly amd64's own reference, `build/webrtc/reference/amd64/`
   (`repos.txt`, `components.tsv`). The first run has no amd64 reference
   (only arm64's exists): it writes the graph found to
   `out/webrtc/amd64/licenses/reference/`, shows its difference with
   arm64's, and the step reads **NEW-ARCH INVENTORY — review before
   release**. That is a must-review result, not a pass: the run goes on
   with step 3 and exits nonzero. Review it as below, then commit it with
   `scripts/webrtc-licenses.sh amd64 --update` and run again;
3. `scripts/test.sh <release> amd64` for bookworm and trixie: the modem's
   unit tests, both passes (as the user, then the `root`-labelled ones as
   root), with the sandbox tests required (native),
   `out/test-<release>-amd64/`;
4. `scripts/package.sh <release> amd64` for bookworm and trixie: the
   Debian package with that webRTC, `out/deb/<release>-amd64/`
   (`docs/packaging.md`): the unit tests again inside the package build,
   `check-package.sh` (the file list, the licences, the SBOM), the
   embedded-library gate and lintian;
5. for each release: the test upgrade package, made by
   `scripts/make-upgrade-deb.sh` in a scratch clone outside the
   repository, in `<scratch>/upgrade/<release>/`, where `<scratch>` is a
   new directory under `$CFVL_SCRATCH` at every run (so a reused
   `CFVL_SCRATCH` never holds a previous run's clones), or a new `mktemp -d`
   directory the run names and removes at exit unless `--keep-scratch` (a `+deb12u<n+1>` changelog entry
   committed in that clone only; never in this repository, never
   released), then `package-install-test.sh`, `lifecycle-test.sh` (with
   that upgrade package), `coexistence-test.sh`, `piuparts-test.sh` and
   `compat-host-check.sh` against cuttlefish-base 1.59.3
   (`docs/packaging.md`, "Tests of the package"). These need network
   access for apt.

Steps 1 to 4 stop the run at the first failure (step 2's NEW-ARCH
INVENTORY excepted); in step 5 a failed test is recorded and the others
still run. At exit, whatever happened (an early abort included), the run
writes a table of every step and its result (`out/native-amd64/summary.md`;
an abort shows as `(aborted)`) and `out/native-amd64/SHA256SUMS` (webRTC,
and the `.deb`, `-dbgsym` `.deb`, `.buildinfo`, `.changes` and SBOM of
each release, as far as this run built them; paths relative to `out/`);
the logs are in
`out/native-amd64/logs/`, the tests' evidence in
`out/native-amd64/evidence/<release>/`. The exit status is 0 only when
every step passed.

The compatibility check installs cuttlefish-base
`1.59~git202612032038.b9bcd432` from `android-cuttlefish-unstable` and
reads tag `v1.59.3`; `CFVL_COMPAT_VERSION`, `CFVL_COMPAT_CHANNEL` and
`CFVL_COMPAT_TAG` change them if that version is gone from the channel.

**Lockfile.** The webRTC build must resolve to
`build/webrtc/MODULE.bazel.lock`, which was produced on arm64. Its module
extension entries are all architecture-independent ("general"), so amd64 is
expected to resolve to it unchanged. If Bazel reports that the lockfile
needs updating on amd64, run `scripts/build-webrtc.sh amd64
--update-lockfile` once, check that `out/webrtc/amd64/MODULE.bazel.lock`
only adds entries, and commit it as `build/webrtc/MODULE.bazel.lock`; then
build arm64 again with it, so that both artefacts come from the same
lockfile (`docs/webrtc-patch.md`).

If step 2 reports NEW-ARCH INVENTORY or fails, the amd64 graph is new or
differs: review `out/webrtc/amd64/licenses/reference/` and the difference
shown in `out/native-amd64/logs/licences.log`, run
`scripts/webrtc-licenses.sh amd64 --update` and review the change to
`build/webrtc/` (the texts, and the new `reference/amd64/`), add or remove
the repositories in `build/webrtc/licenses.txt` and `debian/copyright`,
and commit; the
package's lintian gate (`docs/licenses.md`) checks the result again. No
repository under an NVIDIA proprietary licence may appear: check with

```
grep -ciE 'cuda_cudart|rules_cuda|nvidia' out/webrtc/amd64/licenses/repos.txt   # 0
strings -n 6 out/webrtc/amd64/webRTC | grep -ciE 'End User License|cudart|CUDA Toolkit'   # 0
```

## Results to bring back

- `out/native-amd64/`: `summary.md`, `SHA256SUMS`, `logs/` and
  `evidence/`;
- `out/test-<release>-amd64/ctest.log`, `ctest-root.log` and `gtest/`;
- `out/webrtc/amd64/webRTC`, `SHA256SUMS`, `build-info.txt`, `test.log`,
  `testlogs/`, `ldd.txt`, and `licenses/` (the inventory run);
- `out/deb/<release>-amd64/`: the `.deb`, the `-dbgsym` `.deb`,
  `.buildinfo`, `.changes`, the SBOM (`.spdx.json`), `SHA256SUMS` and the
  logs (`build.log`, `check.log`, `lintian.txt`); `out/pkg-it-<release>-amd64/`
  from the install test.

## Docker resources

The scripts create only `cfvl-*` resources: the images `cfvl-build:<distro>`
and `cfvl-webrtc-build:bookworm`, the volume `cfvl-webrtc-bazel-cache`, and
`--rm` containers named `cfvl-build-*`, `cfvl-test-*`,
`cfvl-webrtc-build-*`, `cfvl-webrtc-licenses-*`, `cfvl-pkg-*`, and for the
package tests `cfvl-pkg-it-*`, `cfvl-lc-*`, `cfvl-coexist-*`,
`cfvl-piuparts-*` and `cfvl-compat-*` (from the official `debian:<release>`
images). A rebuilt image replaces the old one, which
`build-webrtc.sh` removes by ID. Nothing is pruned; to free the space, remove
these by name.

## Step by step on a dedicated Debian build VM

This is the exact sequence for a fresh VM. Nothing here runs on the
Android VM: that VM only installs the resulting packages
(`docs/redeploy.md`).

### 1. The VM

- Debian 13 (trixie) amd64, minimal install with SSH. Debian 12 works too,
  but needs Docker's own `docker-ce` packages (see step 2).
- 8 vCPU or more, 16 GB RAM or more (32 GB recommended), 80 GB disk. That
  covers about 40 GB for Docker, the clones and `out/`.
- Hardware virtualisation is not needed. The build runs no VM, and KVM is
  not used.
- Outgoing network access to the hosts listed in "Host prerequisites", plus:
  - `us-apt.pkg.dev`, the official Cuttlefish apt repository, used by the
    package tests and the 1.59.3 compatibility check;
  - `archive.ubuntu.com`, used only by the optional libmbim 1.31.2 image.

### 2. Host packages (as root)

```
apt-get update
apt-get install -y docker.io docker-buildx git ca-certificates python3 dpkg-dev binutils
usermod -aG docker <builder>      # then log out and back in
cat /sys/kernel/security/lsm      # must contain "landlock"
```

On Debian 12, `docker.io` is too old for `docker build --platform`
without BuildKit. Install `docker-ce`, `docker-ce-cli`, `containerd.io` and
`docker-buildx-plugin` from Docker's repository instead.

`python3` is used by `make-upgrade-deb.sh`, `dpkg-deb` checks the
VirtualLTE package's architecture, and `binutils` gives the `strings` check
below. Do not install `cuttlefish-base` on this VM.

### 3. Inputs (as the builder user)

1. **This repository.** It has no shared remote, so carry it as a Git
   bundle.
   - On the source machine:

     ```
     git bundle create cfvl.bundle feat/split
     sha256sum cfvl.bundle
     ```

   - On the VM:

     ```
     git clone -b feat/split cfvl.bundle cuttlefish-virtuallte
     git -C cuttlefish-virtuallte log -1 --format=%H    # the expected commit
     git config --global user.name  "<name>"
     git config --global user.email "<email>"
     ```

   The identity is needed for the commit that `make-upgrade-deb.sh` makes
   in its scratch clone, and for step 6.

2. **VirtualLTE's amd64 package.** Use
   `virtuallte_<version>_amd64.deb`, the same version as the arm64 release
   (`MANIFEST.md`). Check its SHA-256 against the lab package's
   `SHA256SUMS`.

3. **The upstream clone**, for the compatibility check, with the tag
   `v1.59.3` and the pinned v1.57.15 commit that `build-webrtc.sh` names:

   ```
   git clone https://github.com/google/android-cuttlefish
   ```

### 4. Dry run, then the run

```
cd cuttlefish-virtuallte
scripts/build-all-native.sh --dry-run ../virtuallte_<version>_amd64.deb ../android-cuttlefish
scripts/build-all-native.sh ../virtuallte_<version>_amd64.deb ../android-cuttlefish 2>&1 | tee ../native-run-1.log
```

Run it inside `tmux` or `screen`: the first run builds the images and fills
the Bazel cache, which takes from tens of minutes to a few hours depending
on the network.

### 5. The first run ends nonzero: expected

No amd64 licence reference exists yet, so step 2 reports **NEW-ARCH
INVENTORY — review before release**. The other steps still run.

Review the result:
- `out/native-amd64/summary.md`;
- `out/native-amd64/logs/licences.log`, the difference with arm64;
- `out/webrtc/amd64/licenses/reference/`.

Then run the two NVIDIA checks from "Running it" above. Both must print 0.

### 6. Record the amd64 reference, then run again

```
scripts/webrtc-licenses.sh amd64 --update
git status                        # review build/webrtc/ (reference/amd64/, texts)
# Also add or remove repositories in build/webrtc/licenses.txt and
# debian/copyright if the graph differs (see above).
git add build/webrtc debian/copyright
git commit -m "webrtc: record the amd64 licence reference"
scripts/build-all-native.sh ../virtuallte_<version>_amd64.deb ../android-cuttlefish 2>&1 | tee ../native-run-2.log
```

The second run reuses the images and the Bazel cache. It must exit 0: every
line of `summary.md` must say pass. If Bazel asks for a lockfile update, see
**Lockfile** above. The arm64 packages must then be rebuilt from the same
commit.

Any other failure is a qualification failure to report, not to work around.
In particular, a sandbox test failing with SIGSYS means the x86_64 seccomp
allow-list lacks a system call.

### 7. Bring the artefacts back

```
cd cuttlefish-virtuallte
tar -czf ../cfvl-amd64-$(git rev-parse --short HEAD).tar.gz \
  out/native-amd64 out/webrtc/amd64 out/deb/bookworm-amd64 out/deb/trixie-amd64 \
  out/test-bookworm-amd64 out/test-trixie-amd64
git bundle create ../cfvl-amd64.bundle <commit of the arm64 release>..feat/split
sha256sum ../cfvl-amd64-*.tar.gz ../cfvl-amd64.bundle
```

Copy both files back with `scp`. Then check the release:

```
tar -xzf cfvl-amd64-<commit>.tar.gz
cd out
sha256sum -c native-amd64/SHA256SUMS
```

On the source machine, fetch the reference commit with
`git fetch cfvl-amd64.bundle feat/split` and fast-forward. Nothing is
pushed anywhere.

The release is `out/deb/<release>-amd64/` (the `.deb`, the `-dbgsym`, the
`.buildinfo`, the `.changes` and the `.spdx.json`) and
`native-amd64/SHA256SUMS`.

### 8. Clean up the VM, optional

Remove only what the scripts made (see "Docker resources"). For example:

```
docker image rm cfvl-build:bookworm cfvl-build:trixie cfvl-webrtc-build:bookworm
docker volume rm cfvl-webrtc-bazel-cache
```

Keep them if the VM will build again: the cache makes later runs much
faster.
