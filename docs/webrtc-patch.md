# The webRTC patches

Only Cuttlefish's `webRTC` process has access to the microphone and speaker of
the user's browser, so call audio must go through it. This repository patches
webRTC 1.57.15 and builds it with upstream's Bazel.

## The patches

`patches/webrtc-compat/` is applied first. It is not specific to VirtualLTE: it
replaces the CUDA headers, whose licence is proprietary, with those of
nv-codec-headers. NVENC encoding still works when the host has NVIDIA's driver;
this has not been tried on an NVIDIA GPU.

`patches/webrtc/` adds call audio:

| Patch | Content |
|---|---|
| 0001 | the [call audio state](call-audio-state.md) message |
| 0002 | the audio socket client and the router, which mixes the call into the guest's audio and gives the microphone to the call |
| 0003 | ALSA as a Bazel dependency |
| 0004 | the listener for the call audio state |
| 0005 | the sound card transport |
| 0006 | selection of the transport at startup |

During a call, the guest's own recording receives silence.

## Configuration

webRTC reads these variables, which the dispatcher sets:

| Variable | Meaning |
|---|---|
| `MODEM_AUDIO_SOCKET` | VirtualLTE's audio socket |
| `MODEM_AUDIO_DEVICE` | an ALSA device, for example `hw:CARD=Modem,DEV=0` |
| `MODEM_CALL_AUDIO_STATE_SOCKET` | where to listen for the call state; required with `MODEM_AUDIO_DEVICE`, refused without it |

Without any of them it behaves like the official webRTC. An invalid combination
stops it at startup with `Invalid modem call audio setting: ...`. A device or
socket that is missing later is retried every second.

## Building

```
scripts/build-webrtc.sh <arch> [--upstream <path or URL>] [--update-lockfile]
```

The build must be native, and is reproducible: the source commit, the base
image, the Debian snapshot, Bazel and its dependencies are all pinned. It runs
upstream's tests of the package and ours, then writes the binary and
`build-info.txt` to `out/webrtc/<arch>/`. The package build refuses a binary that
does not match the current patches.

The binary is built on bookworm and used for both Debian releases.

`build/webrtc/MODULE.bazel.lock` pins Bazel's dependencies. If Bazel asks to
update it, start from an empty cache (`docker volume rm
cfvl-webrtc-bazel-cache`), run with `--update-lockfile`, review the difference,
commit the file and rebuild both architectures.

## Changing a patch

1. Extract the upstream tag into a scratch Git repository and commit it.
2. Apply both series with `git am`, the compatibility one first.
3. Edit the commits, then export each series to its directory with
   `git format-patch --zero-commit --no-signature`.
4. If `call_audio_state.h` changed, copy it to `src/cuttlefish/` too.
5. Rebuild webRTC and [check its licences](licenses.md).

## Porting to another Cuttlefish version

Follow the steps above with the new tag. Most files are new; conflicts come from
`webrtc/BUILD.bazel`, `main.cpp`, `audio_handler.{h,cpp}` and `MODULE.bazel`.
Also update:

- `UPSTREAM_TAG` and `UPSTREAM_COMMIT` in `scripts/build-webrtc.sh`;
- the image, bazelisk and Bazel versions in `build/docker/webrtc.Dockerfile`;
- the flags in `scripts/container-build-webrtc.sh`, from upstream's
  `base/debian/rules`;
- the lockfile.

If `cuda_driver_abi_test` fails, the declarations no longer match NVIDIA's driver
interface: do not adjust the expected values without checking that interface.

Known changes in 1.59: `AudioHandler` has one source per capture stream, the
mixer takes fade and balance arguments (use neutral values for the call), and the
capture code where the microphone is shared was rewritten.
