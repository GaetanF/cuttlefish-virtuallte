# cuttlefish-virtuallte

An add-on for Cuttlefish (pinned to v1.57.15) that runs a Cuttlefish guest on a
real LTE modem exposed through MBIM, instead of the simulated modem.

The modem itself is not here. It is VirtualLTE, the separate `virtuallte`
Debian package this one depends on: the UE, its mobile stack and its USIM.
This repository holds the Cuttlefish side only, and no VirtualLTE source or
binary (`docs/compatibility.md`, "VirtualLTE: the interface between the two
packages").

## Purpose

- `modem-mbim`: the Cuttlefish modem simulator, with an MBIM backend that drives
  a real modem through libmbim.
- A patched WebRTC frontend for call audio routing.
- Dispatchers, farm generator, CLI and Debian packaging so the add-on installs
  next to the official `cuttlefish-base` and `cuttlefish-user` packages without
  modifying them.

## Layout

| Path | Content |
|---|---|
| `src/modem/` | Cuttlefish's modem_simulator (v1.57.15) with its MBIM backend, imported from the validated branch of the android-cuttlefish fork (`UPSTREAM.md`); a client of the VirtualLTE modem, not the modem |
| `src/cuttlefish/` | our own headers that the modem includes under upstream paths |
| `src/config/` | reader of the Cuttlefish instance configuration used by the modem, and the instance number rules shared with the dispatchers |
| `src/dispatch/` | the dispatchers, activation files, locks and compatibility checks (`docs/activation.md`) |
| `src/farm/` | `cuttlefish-virtuallte-farm`: the per-user host-tools farm a VirtualLTE group runs from, and its gc (`docs/farm.md`) |
| `src/cli/` | `cvd-virtuallte`: the administrator's and the user's commands (`docs/operations.md`) |
| `packaging/` | the systemd units, tmpfiles.d entry and udev rule the package installs (`docs/operations.md`) |
| `debian/` | the Debian source package `cuttlefish-virtuallte` (`docs/packaging.md`) |
| `compat/`, `cmake/` | the compatibility manifest template and its generator (`docs/compatibility.md`) |
| `src/seam/` | the few upstream library functions the modem calls, copied from v1.57.15 |
| `src/sandbox/` | the modem's own sandbox: Landlock, seccomp, no_new_privs (`docs/sandbox.md`) |
| `third_party/cuttlefish/` | Cuttlefish library subset, vendored at v1.57.15 (local fixes listed in `UPSTREAM.md`) |
| `third_party/abseil-cpp/` | pinned Abseil release tarball |
| `build/docker/` | build images, one per Debian release, and the webRTC build image |
| `build/webrtc/` | the pinned `MODULE.bazel.lock` of the webRTC build |
| `scripts/` | build scripts |
| `docs/` | technical documentation (`docs/known-upstream-issues.md`: upstream problems kept as they are) |
| `patches/webrtc-compat/` | compatibility patches applied to v1.57.15 first: CUDA driver declarations from nv-codec-headers, no NVIDIA CUDA toolkit (`docs/webrtc-patch.md`) |
| `patches/webrtc/` | the VirtualLTE webRTC patch series, applied after them (`docs/webrtc-patch.md`) |
| `patches/reference/` | cumulative diffs of the validated webRTC, run_cvd and sandbox changes |
| `UPSTREAM.md` | provenance of every vendored source |

## Building

`scripts/build.sh <bookworm|trixie> <arm64|amd64>` builds `modem-mbim` in a
container and writes it to `out/<release>-<arch>/modem_simulator` (the file
keeps upstream's name, which tags every log line).
`scripts/test.sh <bookworm|trixie|mbim131> <arm64|amd64>` builds and runs the
unit tests in the same kind of container. See `docs/building.md`.
`scripts/build-webrtc.sh <arm64|amd64>` builds and tests the patched webRTC
with upstream's Bazel (`docs/webrtc-patch.md`); it is the one build that needs
the network. amd64 is built on a dedicated native host with
`scripts/build-all-native.sh` (`docs/building-amd64-native.md`).
`scripts/package.sh <bookworm|trixie> <arm64|amd64>` builds the Debian
package, with the prebuilt webRTC, into `out/deb/<release>-<arch>/`
(`docs/packaging.md`).

Using it: `docs/operations.md`. Setting up a host from scratch with the
packages: `docs/redeploy.md`.

## Status

Nothing is qualified yet. `docs/building.md` lists what is built and tested.
