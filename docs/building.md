# Building modem-mbim

## In a container

```
scripts/build.sh <bookworm|trixie> <arm64|amd64>
```

The script builds the image `cfvl-build:<release>` from
`build/docker/Dockerfile.<release>`, then runs the build in a throw-away
container (`--rm`, named `cfvl-build-<release>-<arch>`) with no network. The
repository is mounted read-only. The build tree and the results go to
`out/<release>-<arch>/` (git-ignored):

- `modem_simulator`: the binary of the `modem-mbim` target, with debug
  information (not stripped);
- `ldd.txt`: the shared libraries it needs at run time;
- `dispatch/modem_simulator`, `dispatch/webRTC`: the dispatchers;
  `dispatch/cuttlefish-virtuallte-sync`: the root-only lock file tool; and
  `dispatch/ldd.txt`;
- `farm/cuttlefish-virtuallte-farm`: the farm generator ([farm.md](farm.md)),
  and `farm/ldd.txt`;
- `compat/manifest.json`: the compatibility manifest;
- `packages.txt`: the Debian packages of the image, with their versions;
- `build/`: the CMake build tree, reused by the next build.

The base images are pinned by digest in the Dockerfiles. The Debian packages
installed on top are the current ones of the release when the image is built;
`packages.txt` records which ones produced a given binary.

An architecture other than the host's runs under emulation
(`--platform linux/<arch>`). Both architectures use the same image tag, so
building the other architecture re-tags `cfvl-build:<release>`.

The Debian package is built by `scripts/package.sh` in the same images
([packaging.md](packaging.md)).

## Unit tests

```
scripts/test.sh <bookworm|trixie|mbim131> <arm64|amd64>
```

The script builds the modem and its unit tests with the release flags, then
runs them with `ctest`, in a throw-away container (`--rm`, named
`cfvl-test-<release>-<arch>`) with no network, as the calling user. A second
container (`cfvl-test-<release>-<arch>-root`) then runs, as root, the tests
labelled `root` in the same build tree (`dispatch_root_test`: the lock files
with root's real owners; `farm_root_test`; `cli_root_test`), then gives `out/` back to the caller's uid and
gid (a failure is reported, and fails the run; a ctest failure stays the
exit status); the first pass excludes them. Both passes fail when they find no test
(`ctest --no-tests=error`). `bookworm` and `trixie` use
the `cfvl-build:<release>` image. `mbim131` uses `cfvl-test-mbim131`
(`build/docker/Dockerfile.test-mbim131`): the trixie environment with
libmbim 1.31.2 in place of 1.32.0. Debian never shipped 1.31.2, so that image
installs Ubuntu 24.04's build of it (`1.31.2-0ubuntu3.1`), pinned by SHA256.
Results go to `out/test-<release>-<arch>/` (git-ignored):

- `ctest.log`, `ctest-root.log`: the ctest output of each pass;
- `gtest/<binary>.xml`: one gtest report per test binary, with its test cases;
- `versions.txt`: the libmbim, tinyxml2, fmt, googletest, jsoncpp and GLib
  versions and the compiler the tests ran with;
- `packages.txt`: every Debian package of the image.

`CFVL_TEST_JOBS` sets how many test binaries run at once (default: the
number of CPUs). Under emulation, `CFVL_TEST_JOBS=1` keeps the timing of the
tests that wait for MBIM answers closer to a native run.

Each `src/modem/unittest/*_test.cpp` is one test binary and one ctest test,
as upstream's Bazel build makes each one `cf_cc_test`, so the cases of a binary share one
process and its per-suite setup. ctest runs them with a clean environment:
`HOME` is an empty directory, and `ANDROID_HOST_OUT`, `CUTTLEFISH_CONFIG_FILE`,
`CUTTLEFISH_INSTANCE` and `USER` are unset. The tests that need an instance
configuration write one (`unittest/instance_config_fixture.h`).
`shipped_files_test` parses the files of `src/modem/etc/files` with the
system tinyxml2, directly and through the modem's SIM and network services.

Configure with `-DBUILD_TESTING=OFF` to build without googletest;
`scripts/container-build.sh` does.

## On a Debian host

Install the packages listed in `build/docker/Dockerfile.<release>`, then:

```
# bookworm: CC=gcc CXX=g++; trixie: CC=clang-19 CXX=clang++-19
CC=gcc CXX=g++ \
CXXFLAGS="$(dpkg-buildflags --get CPPFLAGS) $(dpkg-buildflags --get CXXFLAGS)" \
LDFLAGS="$(dpkg-buildflags --get LDFLAGS) -Wl,--build-id=sha1" \
cmake -S . -B out/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out/build --target modem-mbim
```

`scripts/container-build.sh` is the reference for these steps.

## Toolchain and flags

| Release | Compiler | Why |
|---|---|---|
| Debian 12 bookworm | gcc 12 | clang 14 rejects `-ftrivial-auto-var-init=zero` without an extra flag. |
| Debian 13 trixie | clang 19 | The compiler version of the upstream Cuttlefish toolchain (LLVM 19.1.7). |

- From the Cuttlefish build (`build_variables.bzl`): `-std=c++20`,
  `-ftrivial-auto-var-init=zero`, `-DNODISCARD_EXPECTED`.

### Warnings

| Code | Options | Upstream source |
|---|---|---|
| The modem (`src/modem/`) and our code (`src/config/`) | `-Wall -Werror -Wno-unused-const-variable` | `modem_simulator/BUILD.bazel` |
| Vendored Cuttlefish code (`third_party/cuttlefish/`, `src/seam/`) | `-Wall`, plus the `-Wno-*` of libbase on clang. No `-Werror`. | `libbase/BUILD.bazel`; the library rules have no `-Werror` |

- The vendored include directories are SYSTEM includes for the targets that use
  them. Warnings inside vendored headers therefore do not fail the modem build.
  Under gcc 12 (bookworm), those headers do warn: `fd.h` declares `Fd` a friend
  of itself, and `unique_fd.h` uses `[[clang::reinitializes]]`.
- **gcc exception (bookworm).** gcc's `-Wall` also enables `-Wsign-compare` for
  C++. clang's `-Wall`, which upstream uses, does not. The modem has 7 such
  comparisons (`sim_service.cpp`, `main.cpp`). Under gcc they stay warnings
  (`-Wno-error=sign-compare`). Every other warning is an error on both
  releases.
- On trixie (clang 19), the build has no warnings.
- Like the upstream Debian packages (`base/debian/rules`): `-O2 -DNDEBUG` (Bazel
  `-c opt`), the `dpkg-buildflags` defaults (`-D_FORTIFY_SOURCE=2`,
  `-fstack-protector-strong`, `-Wformat -Werror=format-security`, relro, debug
  information…), `-gdwarf-4` and `-Wl,--build-id=sha1`.
- `-ffile-prefix-map` maps the source and build directories to `.` and
  `build`, so the binary does not depend on where the tree is checked out.

## Dependencies

| Library | Source | Linked |
|---|---|---|
| Abseil 20260107.0 | `third_party/abseil-cpp/` tarball, hash checked by CMake | static |
| Cuttlefish library subset | `third_party/cuttlefish/`, `src/seam/` | static |
| libmbim-glib, GLib/GIO | Debian (`libmbim-glib-dev`, `libglib2.0-dev`) | shared |
| jsoncpp | Debian (`libjsoncpp-dev`) | shared |
| gflags | Debian (`libgflags-dev`) | shared |
| fmt | Debian (`libfmt-dev`: 9.1 on bookworm, 10.1 on trixie) | shared |
| tinyxml2 | Debian (`libtinyxml2-dev`) | shared |
| libseccomp | Debian (`libseccomp-dev`: 2.5.4 on bookworm, 2.6.0 on trixie); runtime package `libseccomp2` | shared |
| tl-expected | Debian (`libexpected-dev`), header only | — |
| googletest | Debian (`libgtest-dev`: 1.12.1 on bookworm, 1.16.0 on trixie), tests only | static |

Debian's `libabsl-dev` is not used. On bookworm it has no `absl/log`, and on
both releases its `absl::string_view` is not `std::string_view`.

CMake targets:
- `cfvl_libbase`, `cfvl_cuttlefish`: the vendored code;
- `cfvl_config`: the instance configuration reader;
- `cfvl_sandbox`: the modem's sandbox (`docs/sandbox.md`). Landlock is
  used through its system calls and the kernel uapi header, with no library;
- `modem_core`: static library with everything of the modem except `main()`;
  tests link it;
- `modem-mbim`: the binary. Its file is named `modem_simulator`;
- `cfvl_instance_env`: the instance number and config path rules, shared by
  `cfvl_config` and the dispatchers (standard library only);
- `cfvl_dispatch`, `dispatch-modem`, `dispatch-webrtc`, `dispatch-sync`: the
  dispatchers' library and binaries, files `dispatch/modem_simulator`,
  `dispatch/webRTC` and `dispatch/cuttlefish-virtuallte-sync`, with libstdc++
  and libgcc linked statically and only glibc dynamic
  ([activation.md](activation.md));
- `cfvl_farm`, `farm-tool`: the farm generator's library and binary, file
  `farm/cuttlefish-virtuallte-farm`, linked as the dispatchers
  ([farm.md](farm.md)). `CFVL_VERSION` (cache variable, default
  `0.1.0~dev`) is the version farms and dispatchers compare: the package
  build sets it to the Debian version;
- `cfvl_cli`, `cli-tool`: the management CLI's library and binary, file
  `cli/cvd-virtuallte`, linked as the dispatchers
  ([operations.md](operations.md)); the test build adds `test-cli-tool`;
- `compat-manifest`: `compat/manifest.json`, generated from the vendored
  run_cvd sources ([compatibility.md](compatibility.md));
- one target per test binary, named after its source file (`service_test`,
  `mbim_sim_test`, `sandbox_apply_test`, ...), when `BUILD_TESTING` is on,
  and `sandbox_probe`, a helper that `sandbox_apply_test` runs; the
  dispatcher tests add `dispatch_fake_program` and the test builds
  `test-dispatch-modem` and `test-dispatch-webrtc`
  ([activation.md](activation.md), "Tests").

## Why the file is named modem_simulator

Each log line starts with a tag made of the executable's file name and the
pid, for example `modem_simulator(1234)`. tee_logging takes the name from
`/proc/self/exe`, so a symbolic link does not change it: only the real file
name counts. To keep the tag of upstream logs, the binary is a regular file
named `modem_simulator`. It is installed under the add-on's own prefix
(`/usr/lib/cuttlefish-virtuallte/bin/modem_simulator`), so it does not
conflict with the official file. The dispatcher runs it by that path.

## Built, tested, qualified

| Release | Arch | libmbim | Built | Tested | Qualified |
|---|---|---|---|---|---|
| bookworm | arm64 | 1.28.2 | yes | unit tests (35 ctest tests: 34 gtest binaries with 784 cases, sandbox tests included and required, none skipped, and the release dispatcher check; 203 of the cases are the dispatchers', 6 of them in the root pass, 41 the farm generator's, 2 of them in the root pass, and 55 the management CLI's, 4 of them in the root pass), start-up smoke test (run before the sandbox, not re-run since; `sandbox_modem_test` starts and stops the sandboxed binary) ; farm integration test with the official cuttlefish-base and cuttlefish-user 1.57.15 (`scripts/farm-integration.sh`, [farm.md](farm.md)); CLI integration test with the official cuttlefish-base and cuttlefish-user 1.57.15 (`scripts/cli-integration.sh`, [operations.md](operations.md)) | no |
| bookworm | amd64 | 1.28.2 | yes (emulated) | unit tests (20 binaries, 376 cases, emulated, one binary at a time; run before the call audio state socket tests were added, not re-run since), start-up smoke test. amd64 sandbox: verified on native amd64 only — pending. | no |
| trixie | arm64 | 1.32.0 | yes | unit tests (35 ctest tests: 34 gtest binaries with 784 cases, sandbox tests included and required, none skipped, and the release dispatcher check; 203 of the cases are the dispatchers', 6 of them in the root pass, 41 the farm generator's, 2 of them in the root pass, and 55 the management CLI's, 4 of them in the root pass), start-up smoke test (run before the sandbox, not re-run since; `sandbox_modem_test` starts and stops the sandboxed binary); CLI integration test with the official cuttlefish-base and cuttlefish-user 1.57.15 (`scripts/cli-integration.sh`, [operations.md](operations.md)) | no |
| trixie | amd64 | 1.32.0 | yes (emulated) | unit tests (20 binaries, 376 cases, emulated, one binary at a time; run before the call audio state socket tests were added, not re-run since), start-up smoke test. amd64 sandbox: verified on native amd64 only — pending. | no |
| trixie + libmbim 1.31.2 (Ubuntu build) | arm64 | 1.31.2 | yes | unit tests (35 ctest tests: 34 gtest binaries with 784 cases, sandbox tests included and required, none skipped, and the release dispatcher check; 203 of the cases are the dispatchers', 6 of them in the root pass, 41 the farm generator's, 2 of them in the root pass, and 55 the management CLI's, 4 of them in the root pass) | no |

The Debian packages (`docs/packaging.md`):

| Release | Arch | Built | Tested | Qualified |
|---|---|---|---|---|
| bookworm | arm64 | yes | in containers, with the official cuttlefish-base and cuttlefish-user 1.57.15 and VirtualLTE's 0.3.0+mbimsim1: install test, lifecycle test under systemd (install, reinstall, the postinst's systemd paths, a reboot, upgrade, rollback, upgrade with a modem running, remove and purge with and without it, reinstall after purge), coexistence of a native and a VirtualLTE group, piuparts (`docs/packaging.md`, "Tests of the package"); no KVM, no Android guest, no VirtualLTE device | no |
| trixie | arm64 | yes | the same | no |
| bookworm, trixie | amd64 | no: native amd64 host pending | no | no |

The patched webRTC (`docs/webrtc-patch.md`), built with Bazel on bookworm
and run on bookworm and trixie:

| Arch | Built | Tested | Qualified |
|---|---|---|---|
| arm64 | yes (native, `scripts/build-webrtc.sh`) | the 109 tests of `//cuttlefish/host/frontend/webrtc/...` (upstream's and the five call audio test binaries, clang-format checks included); the call audio tests also 20 runs each in parallel | no |
| amd64 | no: native amd64 host pending (`docs/building-amd64-native.md`) | no | no |

The arm64 runs used Docker on an OrbStack Linux 7.2 kernel (Landlock ABI
10, nested seccomp allowed), with the default container seccomp profile and
no `--privileged`. `sandbox_apply_test` also runs at Landlock ABIs 6 and 2,
those of Debian 13's and Debian 12's kernels, on that newer kernel. No run
on a real 6.1 or 6.12 kernel yet. The sandbox tests skip, with the reason,
on a kernel without Landlock or where seccomp cannot be loaded, except when
`scripts/test.sh` runs a container of the Docker daemon's own architecture:
there it sets `CFVL_SANDBOX_TESTS_REQUIRED=1`, and they fail instead. The
arm64 rows ran that way.

amd64 sandbox: verified on native amd64 only — pending. seccomp does not
apply faithfully under qemu-user or Rosetta emulation, so an amd64 container
on this arm64 host cannot prove the sandbox, and its tests were not run
emulated. The amd64 rows predate the sandbox. Until `scripts/test.sh
<release> amd64` runs on a native amd64 host, where the sandbox tests are
required, amd64 rests on the x86_64 system call audit in
`docs/sandbox.md`.

The unit tests replace no device test: the MBIM device is a fake transport.
The smoke test starts the binary with a config file and one listening socket.
It sends a few AT commands, then stops the modem with a `STOP` request as
run_cvd's, sent to the monitor socket with the padded name length the modem
binds: run_cvd's own client connects with a shorter one and is refused
(`docs/known-upstream-issues.md`).
