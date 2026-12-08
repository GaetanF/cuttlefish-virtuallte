# Debian package of the external modem branch

This branch is packaged with the upstream tooling, unchanged:
`tools/buildutils/cw/Containerfile` (Debian bookworm) and
`tools/buildutils/build_package.sh` (`mk-build-deps`, then `debuild`). The
package version is **`1.57.15+modem2`** (`base/debian/changelog`). It sorts
after upstream `1.57.15` and before `1.57.16`.

## 1. What the package contains

`debian/rules` builds `//cuttlefish/package:common` and installs it as
`/usr/lib/cuttlefish-common` in `cuttlefish-base`. These are the binaries this
branch changes (T1 to T8):

| Binary in `/usr/lib/cuttlefish-common/bin` | Bazel target | Changed for |
|---|---|---|
| `modem_simulator` | `//cuttlefish/host/commands/modem_simulator` | MBIM backend, call control, call state for ALSA |
| `run_cvd` | `//cuttlefish/host/commands/run_cvd` | `MODEM_*` variables, call state socket pair |
| `webRTC` | `//cuttlefish/host/frontend/webrtc:webRTC` | call audio: socket and ALSA |
| `process_sandboxer` | `//cuttlefish/host/commands/process_sandboxer` | policies for the modem device, audio socket and ALSA nodes |
| `sandboxer_proxy` | `//cuttlefish/host/commands/process_sandboxer:sandboxer_proxy` | none; used by the `process_sandboxer` policies (`avbtool`, `assemble_cvd`) |

Upstream did not package `process_sandboxer` and `sandboxer_proxy`. This
branch adds them to `//cuttlefish/package:common`
(`base/cvd/cuttlefish/package/BUILD.bazel`); no code changes.

The libraries come from the system, through `pkg-config`:

- Build: `libmbim-glib-dev (>= 1.28)` and `libasound2-dev` in
  `Build-Depends`. `mk-build-deps` installs them in the container.
- Runtime: `${shlibs:Depends}` should add the libmbim and alsa-lib runtime
  packages (on bookworm, `libmbim-glib4` and `libasound2`) to the `Depends`
  of `cuttlefish-base`. This is expected, not yet observed: check it (§3).

## 2. Build in a Debian bookworm amd64 container

The commands are run at the root of the repository. On an Intel Mac, Docker
runs `linux/amd64` natively. `--platform` makes this explicit: do not build
this image under emulation (Apple Silicon, Rosetta), as Bazel does not finish.

Give Docker at least 8 CPUs, 16 GB of memory and 100 GB of disk if you can;
the first build compiles crosvm, libwebrtc, mesa and swiftshader.

```sh
docker build --platform linux/amd64 \
  --file tools/buildutils/cw/Containerfile \
  --tag android-cuttlefish-build:latest .

docker volume create cf-bazel-cache    # Bazel cache kept across builds

docker run --rm --platform linux/amd64 \
  -v cf-bazel-cache:/root/.cache/bazel \
  -v "$PWD":/mnt/build -w /mnt/build \
  android-cuttlefish-build:latest base
```

- The container runs as root and reads `.git` (`stamp_helper.sh` stamps the
  commit and the changelog version into `cvd version`). Mount the whole
  repository, not just `base/`.
- `base/cvd/MODULE.bazel.lock` is not versioned. If one left over from another
  build gets in the way, delete it; Bazel creates it again.
- Remove `base/cvd/bazel-*` symlinks made outside the container before
  building: they point to paths that do not exist in it.

`debuild` writes the packages to the parent directory of `base`, which is the
root of the repository:

```
cuttlefish-base_1.57.15+modem2_amd64.deb
cuttlefish-common_1.57.15+modem2_amd64.deb
cuttlefish-integration_1.57.15+modem2_amd64.deb
cuttlefish-defaults_1.57.15+modem2_amd64.deb
cuttlefish-metrics_1.57.15+modem2_amd64.deb
cuttlefish-common_1.57.15+modem2_amd64.{buildinfo,changes}
```

Only `base` is needed. The `frontend` packages (`cuttlefish-user`,
`cuttlefish-orchestration`) are unchanged and stay at `1.57.15`.

## 3. Check the package

```sh
deb=cuttlefish-base_1.57.15+modem2_amd64.deb
dpkg-deb -f "$deb" Version                      # 1.57.15+modem2
dpkg-deb -c "$deb" | grep -E 'cuttlefish-common/bin/(modem_simulator|run_cvd|webRTC|process_sandboxer|sandboxer_proxy)$'
dpkg-deb -f "$deb" Depends | tr ',' '\n' | grep -E 'libmbim|libasound'
```

All five binaries and both libraries must be listed.

On the VM, install `cuttlefish-base` alone. `cuttlefish-common` also depends
on `cuttlefish-user` and `cuttlefish-defaults`; `cuttlefish-user` is a
`frontend` package that this build does not produce. If it is needed, take
it from the upstream repository (it depends on `cuttlefish-base` without a
version).

```sh
sudo apt install ./cuttlefish-base_1.57.15+modem2_amd64.deb
sudo apt-mark hold cuttlefish-base    # keep 1.57.16 from replacing it
cvd version                                           # shows 1.57.15+modem2
grep -c MODEM_AUDIO_DEVICE /usr/lib/cuttlefish-common/bin/webRTC  # > 0: T8 build
```

## 4. Substitution of the Android host tools

An Android build comes with its own host tools (`cvd-host_package`): its own
`run_cvd`, `modem_simulator`, `webRTC` and `process_sandboxer`, without this
branch. `cvd` replaces them with symlinks to `/usr/lib/cuttlefish-common`, at
`cvd fetch` and at `cvd start`/`cvd create`
(`cuttlefish/host/commands/cvd/fetch/substitute.cc`):

| Condition | What is substituted |
|---|---|
| always | `bin/cvdalloc` |
| the host package has `etc/debian_substitution_marker` | **every file** of `/usr/lib/cuttlefish-common`; the content of the marker is not read |
| `--host_substitutions=all` | every file (development) |
| `--host_substitutions=bin/run_cvd,bin/modem_simulator,...` | only the listed paths (development) |
| `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE=<file>` | the paths listed in that marker (development) |
| none of these | **nothing**: the Android binaries run, without this branch |

- `run_cvd`, `modem_simulator` and `webRTC` must come from the same build.
  With `MODEM_AUDIO_DEVICE` set, `run_cvd` passes flags
  (`-call_audio_state_fd`, `-modem_call_audio_state_fd`) that older binaries
  do not know, and they refuse to start. With a list, always substitute all
  three, plus `bin/cvd_internal_start` and `bin/assemble_cvd`.
- `cvd` must be run from `/usr/lib/cuttlefish-common/bin/cvd` (that is what
  `/usr/bin/cvd` points to). Otherwise the substitution fails.

Whether an Android build ships the marker depends on the build; check it.
After `cvd start`, with `HOST_OUT` being the host artifacts directory of the
device (the `cvd fetch` target directory, or `$ANDROID_HOST_OUT`):

```sh
ls "$HOST_OUT/etc/debian_substitution_marker"   # absent: use --host_substitutions

for b in run_cvd modem_simulator webRTC process_sandboxer sandboxer_proxy cvd_internal_start; do
  printf '%-20s %s\n' "$b" "$(readlink -f "$HOST_OUT/bin/$b")"
done
# each must be /usr/lib/cuttlefish-common/bin/<name>

for p in run_cvd modem_simulator webRTC; do
  printf '%-16s %s\n' "$p" "$(readlink -f /proc/$(pgrep -x "$p" | head -1)/exe)"
done
# the running processes must also be the packaged binaries
```

## 5. Limitation: the process sandboxer is packaged but not started

Nothing in this repository starts `process_sandboxer`:

- `cvd_internal_start` and `assemble_cvd` have no host sandbox option;
- `CF_DEFAULTS_HOST_SANDBOX` is defined in `assemble_cvd/flags_defaults.h`
  but nothing reads it;
- `--enable_sandbox` is crosvm's own sandbox, not this one.

Once the launcher is substituted, a device therefore always runs without
`process_sandboxer`, and the sandbox policies of T1 to T8 cannot be
exercised with this package as it stands. Packaging `process_sandboxer` is
meant to make a launcher that does start it pick up the policies of this
branch. That is untested, including whether the policies work when the host
tools are symlinks into `/usr/lib/cuttlefish-common`. The validations under
the sandbox (`external_modem.md` §6, items 1–6 and 9–11) need such a
launcher, or `process_sandboxer` started by hand. This branch adds neither.
