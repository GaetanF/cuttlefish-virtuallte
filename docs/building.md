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

- `modem-mbim`: the binary, with debug information (not stripped);
- `ldd.txt`: the shared libraries it needs at run time;
- `build/`: the CMake build tree, reused by the next build.

An architecture other than the host's runs under emulation
(`--platform linux/<arch>`). Both architectures use the same image tag, so
building the other architecture re-tags `cfvl-build:<release>`.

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
  `-ftrivial-auto-var-init=zero`, `-DNODISCARD_EXPECTED`. Plus `-Wall`.
- Like the upstream Debian packages (`base/debian/rules`): `-O2 -DNDEBUG` (Bazel
  `-c opt`), the `dpkg-buildflags` defaults (`-D_FORTIFY_SOURCE=2`,
  `-fstack-protector-strong`, `-Wformat -Werror=format-security`, relro, debug
  information…) and `-Wl,--build-id=sha1`.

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
| tl-expected | Debian (`libexpected-dev`), header only | — |

Debian's `libabsl-dev` is not used. On bookworm it has no `absl/log`, and on
both releases its `absl::string_view` is not `std::string_view`.

CMake targets:
- `modem_core`: static library with everything of the modem except `main()`;
  tests link it;
- `modem-mbim`: the binary.

## Built, tested, qualified

| Release | Arch | Built | Tested | Qualified |
|---|---|---|---|---|
| bookworm | arm64 | yes | start-up smoke test only | no |
| bookworm | amd64 | yes (emulated) | start-up smoke test only | no |
| trixie | arm64 | yes | start-up smoke test only | no |
| trixie | amd64 | yes (emulated) | start-up smoke test only | no |

The smoke test starts the binary with a config file and one listening socket.
It sends a few AT commands, then stops the modem with the run_cvd `STOP`
request. The unit tests are not built yet.
