# The patched webRTC frontend

Call audio of the external modem reaches the browser through Cuttlefish's
`webRTC` frontend: only that process has the client's microphone and
speaker. Upstream's `webRTC` has no hook for it, so this repository carries a
small patch series against Cuttlefish **v1.57.15** (commit `de4c8b9`),
`patches/webrtc/`, and a recipe that builds the patched binary with
upstream's own Bazel build. A second, separate series,
`patches/webrtc-compat/`, applied first, changes nothing VirtualLTE-specific:
it takes the CUDA driver declarations from nv-codec-headers instead of
NVIDIA's CUDA toolkit ([below](#the-compatibility-patches-patcheswebrtc-compat)). Bazel stays on the build host and in CI; the
target VM only receives the binary.

The official `cuttlefish-base` 1.57.15 and its `run_cvd` stay unmodified.
For a VirtualLTE instance, the dispatcher ([activation.md](activation.md))
runs this `webRTC` in place of the official one, with the same arguments and
inherited descriptors, and adds the `MODEM_*` environment below.

## What the patch changes

| Patch | Content |
|---|---|
| `0001-modem_call_audio-...` | `host/libs/modem_call_audio/call_audio_state.h`: the call state message (version 1, flag `AUDIO_REQUIRED`, heartbeat 1 s, timeout 3 s). Byte-identical to `src/cuttlefish/host/libs/modem_call_audio/call_audio_state.h`, which the modem uses. |
| `0002-webrtc-route-...` | `ModemAudioBridge` (client of the modem's audio socket, `MODEM_AUDIO_SOCKET`), `ModemAudioRouter` (the call's downlink becomes mixer stream `0x4d4f444d`, the uplink is read from the client's microphone), and the `AudioHandler` hook: while a call has audio it owns the microphone, the guest's capture stream gets silence, and the guest's and the call's microphone reads are serialised. Tests: `modem_audio_bridge_test`, `modem_audio_router_test`. |
| `0003-webrtc-add-the-system-ALSA-...` | `alsa_system.bzl` and its `use_extension` in `MODULE.bazel`: the host's libasound, found with pkg-config, as `@system_alsa`. |
| `0004-webrtc-listen-...` | `CallAudioStateListener`: the listening end of the call state channel (below), which only `webRTC`'s own user can connect to. Test: `call_audio_state_listener_test`. |
| `0005-webrtc-carry-...` | `ModemAlsaBridge`: call audio on an ALSA PCM device (`MODEM_AUDIO_DEVICE`, S16LE mono 8 kHz), opened only while the call state says a call needs audio. It takes the state from the listener. Test: `modem_alsa_bridge_test`. |
| `0006-webrtc-select-...` | `main.cpp`: reads the `MODEM_*` environment (`ModemCallAudioConfig`), binds the call state socket, and starts the bridge. Test: `modem_call_audio_config_test`. |

The bridges, the router and the `AudioHandler` hook are the validated code of
the fork (`patches/reference/webrtc.diff`), with their tests and assertions
unchanged. What differs from the reference is where the call state comes
from: the reference received a socket pair end from a modified `run_cvd`
(`-modem_call_audio_state_fd`); here `webRTC` listens on a socket path of its
own, since the official `run_cvd` passes nothing. No official `run_cvd`
can pass the flag, so its descriptor path is gone. The flag itself stays
defined only to be refused: this `webRTC` ignores flags it does not define
(upstream's too), so a dropped definition would let a modified `run_cvd`'s
flag pass silently. Any value of it is an error (below).

### Native mode

With none of `MODEM_AUDIO_SOCKET`, `MODEM_AUDIO_DEVICE` and
`MODEM_CALL_AUDIO_STATE_SOCKET` in the environment, `webRTC` runs as
upstream's: no socket, no thread, no log line of its own. The only code that
runs is the router in `AudioHandler`, idle: it never owns the microphone, so
the guest's capture path is upstream's, plus one uncontended mutex around
its microphone reads. Native instances keep running the official binary
anyway; this only matters if the patched binary runs for one.

## Environment and errors

`webRTC` reads three variables at startup:

| Variable | Meaning |
|---|---|
| `MODEM_AUDIO_SOCKET` | Absolute path of the audio socket the modem serves (SOCK_SEQPACKET, voice contract §4). Selects `ModemAudioBridge`. |
| `MODEM_AUDIO_DEVICE` | ALSA PCM name (for example `hw:2,0`, `plughw:CARD=Modem`). Selects `ModemAlsaBridge`. |
| `MODEM_CALL_AUDIO_STATE_SOCKET` | Absolute path `webRTC` listens on for the modem's call state. Required with, and only with, `MODEM_AUDIO_DEVICE`. |

A variable counts as set when it is in the environment, even empty. With
none set, nothing changes (native mode, above); with exactly one complete
transport, call audio runs. Every other setting is fatal (below).

### Configuration errors

Each of these makes `webRTC` log one line and exit with status 1, at startup
and before it starts any thread:

```
Invalid modem call audio setting: <what is wrong>: <how to correct it>
```

Every message names the variable (or flag) at fault and says how to correct
it. The second column is what the validated build (the fork,
`patches/reference/webrtc.diff`, with its modified `run_cvd`) did with the
same input. In the validated build, `run_cvd` checked part of the setting
before `webRTC` ran; `webRTC` itself logged and went on without modem call
audio. Here there is no modified `run_cvd`, and an invalid setting is never
a silent fallback: the instance does not start its frontend, rather than run
without the call audio it was configured for.

| Condition | Validated build | Now | How to correct it |
|---|---|---|---|
| `MODEM_AUDIO_SOCKET`, `MODEM_AUDIO_DEVICE` or `MODEM_CALL_AUDIO_STATE_SOCKET` set but empty | treated as unset | fatal | unset it, or give it a value |
| any of the three set while the instance's audio is disabled (`enable_audio` false) | warning; `webRTC`, display included, ran without call audio | fatal: the instance has no frontend | create the instance with `enable_audio`, or unset the variables |
| `MODEM_AUDIO_SOCKET` and `MODEM_AUDIO_DEVICE` both set | `run_cvd` refused it; `webRTC` alone logged and went on | fatal | set only one transport |
| `MODEM_AUDIO_DEVICE` without `MODEM_CALL_AUDIO_STATE_SOCKET` | `webRTC` logged and went on without call audio | fatal | set `MODEM_CALL_AUDIO_STATE_SOCKET` |
| `MODEM_CALL_AUDIO_STATE_SOCKET` without `MODEM_AUDIO_DEVICE` (alone or with `MODEM_AUDIO_SOCKET`) | the state descriptor was dropped: the socket transport has no state channel | fatal | set `MODEM_AUDIO_DEVICE` too, or unset `MODEM_CALL_AUDIO_STATE_SOCKET` |
| `MODEM_AUDIO_SOCKET` or `MODEM_CALL_AUDIO_STATE_SOCKET` relative, or longer than 107 bytes (a UNIX socket address) | the audio socket was retried and failed at each connect; the state path did not exist | fatal | give an absolute path of at most 107 bytes |
| `MODEM_CALL_AUDIO_STATE_SOCKET` that cannot be bound: its directory missing, not canonical, owned by another user or writable by group or others; something other than a socket at the path; `bind` failing | did not exist (`run_cvd` made a socket pair) | fatal; the message gives the variable, its value and the listener's reason | create the directory before `webRTC` starts, owned by `webRTC`'s user with mode 0700, and leave nothing but a stale socket at the path |
| `-modem_call_audio_state_fd` on the command line, alone or with `MODEM_CALL_AUDIO_STATE_SOCKET` | how the modified `run_cvd` passed the state | fatal | drop the flag; set `MODEM_CALL_AUDIO_STATE_SOCKET` |

The validated path, audio enabled and one complete transport, behaves as in
the validated build. The dispatcher validates the same conditions up
front ([activation.md](activation.md)), before it starts anything (audio enabled, values not empty, exactly
one complete transport, the path rules and the per-instance directory), so
these errors are a second line that a correct launch never reaches.

These were checked on the built binary, with a minimal instance
configuration: each case logs its message and exits with status 1, and with
no `MODEM_*` variable the binary goes on exactly as the unpatched one (to
the same failure on the descriptors the test did not pass).

Errors found later are not fatal, as in the reference: a missing modem
socket or ALSA device is retried every second, and logged once per failure
streak.

## The call state listener

This is the listening side of `docs/call-audio-state.md`.

**Binding** (in `main`, before any thread):

1. The path must be absolute and at most 107 bytes.
2. Its directory must exist and be private: a canonical path with no
   symbolic link in it (`realpath` gives it back unchanged), owned by
   `webRTC`'s user, not writable by group or others. `webRTC` never creates
   the directory, the launcher does. Every directory above it must be owned
   by root or by `webRTC`'s user: only the last one is checked, and the
   owner of an ancestor could rename components between the check and
   `bind`.

   The modem checks the same path with different rules
   (`docs/call-audio-state.md`, `docs/sandbox.md`): only when its sandbox is
   on; owner and "not writable by others" only, where `webRTC` also refuses
   group write; and it also refuses a socket directly in `/`, `/tmp`,
   `/run`, `/var/run`, `/var/tmp` or `/dev/shm`, or under `/proc`, `/sys` or
   `/dev`. A directory that passes both is the union of these rules: a
   directory of its own, for example
   `/run/cuttlefish-virtuallte/instance-<N>/`, owned by the user both run
   as, with mode 0700. A group-writable directory (0770) passes the modem's
   check and fails `webRTC`'s.
3. `lstat` of the path: nothing there is fine; a **socket** is a stale file
   from an earlier `webRTC` and is removed; anything else (regular file,
   directory, symbolic link, even one to a socket) is an error and is left in
   place.
4. `socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC)`, `bind`,
   `chmod` of the socket file to **0600**, then `listen` (backlog 8). The
   mode is set before `listen`, so no connection is possible while the file
   still has the mode the umask gave it, and binding fails if the file does
   not end up with mode 0600. Whatever umask the launcher passes on, only
   `webRTC`'s user can connect: a directory of mode 0755 or 0750 lets other
   users reach the path, and the file's mode keeps them out.

`webRTC` normally ends on a signal or an abort, which runs no destructor, so
the socket file is normally left behind and replaced at the next start (step
3). Only when the listener is destroyed (the bridge stopping) is the file
removed, unless another listener has replaced it (same device and inode
check). Removing a stale socket does not check whether another process
listens on it: two `webRTC` processes given the same path would take it from
each other, so the dispatcher's per-instance webRTC lock covers the call
state socket's path ([activation.md](activation.md), "Locks").

**Serving** (on the ALSA bridge's thread, which waits on the listening
socket, the current connection and its own timers in one `select`):

- A connection can arrive at any time. Every waiting connection is accepted.
  Its peer's user (`SO_PEERCRED`, recorded by the kernel at `connect`) must
  be `webRTC`'s effective user; a connection of another user, or whose user
  cannot be read, is closed at once and an error is logged, once per user.
  It never replaces the current connection. Of the others, the newest
  becomes the current one and the rest, with the previous current one, are
  closed: their unread messages are stale. Under run_cvd, the modem and
  `webRTC` run as the same user, and the modem's sandbox does not change its
  user.
- On a new connection the state is **unknown**: call audio is released at
  once, and stays off until the first valid message of that connection.
- Each accepted connection gets the frontend's hello (its version,
  `call-audio-state.md`, "Versions").
- A valid message sets the state and refreshes it; one of the wrong size is
  logged and ignored, and does not make the state known; one of another
  version is refused: logged at ERROR with both versions, the connection
  closed, call audio off.
- **Staleness:** when the state says "required" and no message has come for
  `kTimeout` (3 s), call audio is released. The next message brings it back.
- **EOF** (the modem exited): call audio is released until the modem
  connects again.
- Nothing blocks: the sockets are non-blocking, reads use `MSG_DONTWAIT`,
  and an `accept` failure that would repeat at once (`EMFILE`, `ENOMEM`)
  pauses watching the listening socket for 100 ms instead of spinning. A
  connection that cannot be kept for want of a descriptor is logged and
  closed, with the same pause, and the current connection stays.

The modem's side (connect, backoff, resend on every connection, heartbeat)
is in `docs/call-audio-state.md` and was done in T4. Together they give
resynchronisation in both directions: a restarted modem connects and sends
its state; a restarted `webRTC` is reconnected to within the modem's 1 s
backoff cap.

## The compatibility patches (`patches/webrtc-compat/`)

| Patch | Content |
|---|---|
| `0001-gpu-declare-the-CUDA-driver-types-with-ffnvcodec-s-d.patch` | `cuda_loader.h`, `cuda_context.h` and `nvenc_video_encoder.h` include `<dynlink_cuda.h>` (nv-codec-headers) instead of `<cuda.h>`; `@cuda//:cudart_headers` becomes `@nv_codec_headers//:nv_headers` in `host/libs/gpu` and is dropped from `nvenc_video_encoder`, which already has it; `rules_cuda` and its `@cuda` toolkit repository leave the module graph (`MODULE.bazel`, `toolchain/cuda.MODULE.bazel`, `build_external/rules_cuda/`). 11 files, +5/−31. |
| `0002-gpu-assert-the-CUDA-driver-ABI-of-the-dynlink_cuda.h.patch` | `libcommon:cuda_driver_abi_test`: compile-time assertions (below) on what crosses the driver boundary. One new test file and its `BUILD.bazel` target; nothing linked into `webRTC`. |

They are kept apart from `patches/webrtc/` because they are not VirtualLTE
code: they would apply, and make sense, to an unpatched v1.57.15. The build
applies them first, then `patches/webrtc/`; `build-info.txt` lists both, in
that order, with each file's SHA-256, and
`scripts/verify-webrtc-artifact.sh` refuses an artefact whose list differs
from the tree's. `scripts/check-call-audio-state-header.sh` reads
`patches/webrtc/` only.

### Why

Upstream v1.57.15 compiles webRTC's NVENC path (AV1 hardware encoding on an
NVIDIA GPU) against `cuda.h` of NVIDIA's CUDA runtime redistributable
(`rules_cuda`, `cuda_cudart` 12.6.77), which is under NVIDIA's CUDA Toolkit
EULA. Nothing of CUDA is linked: the code opens `libcuda.so.1` and
`libnvidia-encode.so.1` with `dlopen` at run time and takes each entry point
with `dlsym`, by name, into its own table of function pointers
(`CudaFunctions`). From `cuda.h` it needs declarations only: the types
`CUresult`, `CUdevice`, `CUcontext`, `CUstream`, `CUdeviceptr`,
`CUDA_MEMCPY2D`, and the values `CUDA_SUCCESS`, `CU_MEMORYTYPE_HOST` and
`CU_MEMORYTYPE_DEVICE`. nv-codec-headers (FFmpeg's `ffnvcodec`, n12.1.14.0),
already in the graph for `nvEncodeAPI.h`, declares all of them in
`dynlink_cuda.h`, under the MIT (Expat) licence. With the patch, no NVIDIA
proprietary component is compiled in or shipped (see `docs/licenses.md`);
no legal review was made.

What does not change:

- NVENC stays: the same objects are linked, the same 14 CUDA entry points
  and `NvEncodeAPICreateInstance` are loaded by the same names from the
  same `libcuda.so.1` and `libnvidia-encode.so.1`, when the host has them.
- Without an NVIDIA driver, webRTC logs `NVENC capabilities: NVENC not
  available`, skips the `nvenc_av1` encoder provider and registers the
  `builtin` (software) providers, as before.
- `NEEDED` is unchanged; no NVIDIA library is linked or shipped.

### ABI evidence

The replacement is safe if every declaration that crosses the `dlsym`
boundary is ABI-identical. On LP64 Linux (aarch64 and x86_64):

| Declaration | `cuda.h` 12.6.77 | `dynlink_cuda.h` n12.1.14.0 |
|---|---|---|
| `CUresult` | `enum cudaError_enum`, 4 bytes, `unsigned int`, max 999 | same tag, size and underlying type; fewer enumerators (0, 600, 702, 999). The code uses `CUDA_SUCCESS` (0) only and prints the rest as numbers |
| `CUdevice` / `CUdeviceptr` | `int` / `unsigned long long` | the same |
| `CUcontext`, `CUstream`, `CUarray` | `struct CUctx_st*`, `struct CUstream_st*`, `struct CUarray_st*` | the same tags |
| `CUmemorytype` | enum 1..4, `unsigned int` | enum 1..3 (no `UNIFIED`, unused), `unsigned int`; `HOST` 1, `DEVICE` 2 |
| `CUDA_MEMCPY2D` | 16 fields at 0, 8, …, 120; 128 bytes, alignment 8 | the same |
| the 14 entry points | prototypes of `cuInit`, …, `cuCtxPushCurrent_v2`, `cuMemcpy2DAsync_v2`, … (`cuda.h` renames to `_v2` by macro) | `tcuInit`, …, `tcuCtxPushCurrent_v2`, `tcuMemcpy2DAsync_v2`, …: the same signatures; `CUDAAPI` is empty off Windows in both |

Evidence (study T12a, and this build):

- `cuda_driver_abi_test` (patch 0002) asserts each line of the table at
  compile time against `dynlink_cuda.h`: every `CudaFunctions` member has
  the type of the header's prototype for the name `cuda_loader.cpp`
  loads, the handle and scalar types, the size, underlying type and used
  values of both enumerations, the tags C++ mangling carries
  (`cudaError_enum`, `CUmemorytype_enum`, `CUDA_MEMCPY2D_st`, the handle
  structs), each `CUDA_MEMCPY2D` offset, its size and alignment. It runs with the other tests of
  `//cuttlefish/host/frontend/webrtc/...`, on every architecture the recipe
  builds; a header that differs fails the build.
- The same assertions compiled against both headers, for
  `aarch64-linux-gnu` and `x86_64-linux-gnu`, pass, and give the same
  Itanium mangling for a function taking these types; a wrong offset fails
  (negative control).
- arm64, `-c opt`: the object files of `cuda_context`,
  `nvenc_capabilities`, `nvenc_video_encoder` (which fills
  `CUDA_MEMCPY2D`) and `av1_nvenc_encoder_provider` are byte-identical with
  either header. `cuda_loader.o` differs only in the text of seven
  `CF_EXPECT` messages, which spell the member (`&f.cuMemFree`, no longer
  the macro-expanded `&f.cuMemFree_v2`). The `dlsym` names are string
  literals and do not change.
- The linked `webRTC` has the same symbols at the same code addresses, the
  same `dlsym` and library name strings, and the same `NEEDED` entries.

Not verified here: NVENC encoding on an NVIDIA GPU (no such host was
available). A run with test-double `libcuda.so.1` and
`libnvidia-encode.so.1` showed the same calls in the same order with either
header, up to the encoder session.

### On an upstream bump

Rebase the compat series first (step 1 of
[Porting](#porting-to-a-new-upstream-line), with `patches/webrtc-compat/`
before `patches/webrtc/`):

- If upstream changed the `rules_cuda` wiring, drop or adapt those hunks;
  `bazel cquery 'somepath(//cuttlefish/host/frontend/webrtc:webRTC, @cuda//:cudart_headers)'`
  must fail with "No repository visible as '@cuda'".
- If upstream code uses a CUDA declaration `dynlink_cuda.h` lacks (another
  `CUDA_ERROR_*`, `CU_MEMORYTYPE_UNIFIED`, a graphics-interop call), the
  build fails to compile: it never falls back to another header silently.
  Declare nothing locally; check what nv-codec-headers' newer tags provide,
  or stop and decide.
- `dynlink_cuda.h` declares nothing if `CUDA_VERSION` is already defined:
  a translation unit that includes a real `cuda.h` first fails to compile
  as well (redefinitions, or `@cuda` missing from the module graph).
  `cuda_driver_abi_test` includes `dynlink_cuda.h` itself, first, so its
  `FFNV_DYNLINK_CUDA_H` guard only catches a `CUDA_VERSION` predefined on
  the command line, not a `cuda.h` brought back into `cuda_loader.h`: that
  case fails the build, but with the compiler's diagnostic, not the
  test's.
- If the test fails, the ABI moved: stop; do not adjust the expected values
  without new evidence that the driver's ABI is what they say.
- Run `scripts/webrtc-licenses.sh <arch>`: no NVIDIA-licensed repository
  must come back into the graph.

## Building

```
scripts/build-webrtc.sh <arm64|amd64> [--upstream <path-or-url>] [--update-lockfile]
```

1. Checks that the series' `call_audio_state.h` is byte-identical to
   `src/` (`scripts/check-call-audio-state-header.sh`; it runs on its own
   too, and the build fails on any difference, before and after the patches
   are applied).
2. Takes tag `v1.57.15` from `--upstream` (a local clone, read with
   `git archive`, or a URL, shallow-cloned into `out/webrtc/work-<arch>/`;
   default `https://github.com/google/android-cuttlefish.git`) and fails
   unless it is commit `de4c8b977427d96cb387876232f8492e1a765960`.
3. Applies `patches/webrtc-compat/*.patch`, then `patches/webrtc/*.patch`,
   each in name order (`git apply`; any failure is fatal). The same series
   apply with `git am` or `patch -p1`.
4. Builds the image `cfvl-webrtc-build:bookworm`
   (`build/docker/webrtc.Dockerfile`) and removes the image it replaces, by
   ID.
5. In a `--rm` container `cfvl-webrtc-build-<arch>`, empties the Bazel cache
   if the image changed since its last use (`bazel clean --expunge`: Bazel
   does not track the image's system headers and libraries), builds
   `//cuttlefish/host/frontend/webrtc:webRTC` and runs
   `bazel test --nocache_test_results //cuttlefish/host/frontend/webrtc/...`
   (upstream's tests of the package and ours, run again every time).
6. Writes `out/webrtc/<arch>/`: `webRTC`, `SHA256SUMS`, `build-info.txt`
   (upstream commit, the patches in the order applied with their SHA-256,
   Bazel version, image ID, base image
   digest and Debian snapshot, whether the cache was emptied, lockfile hash,
   flags, `webRTC`'s ELF build id, the executed and total test counts,
   time), `testlogs/` (each test's `test.xml` and `test.log`), `build.log`,
   `test.log`, `ldd.txt`, `packages.txt` and `MODULE.bazel.lock`.

The script refuses to run on a Cuttlefish host (`cuttlefish-base`
installed), as `build-all-native.sh` does; `CFVL_ALLOW_CUTTLEFISH_HOST=1`
overrides.

Build it natively. Under emulation (an amd64 container on an arm64 host)
this build does not complete; the script refuses it unless
`CFVL_WEBRTC_ALLOW_EMULATION=1`. amd64 is built on a dedicated amd64 host:
`docs/building-amd64-native.md`.

### Environment of the build

The image reproduces upstream's build of `cuttlefish-base` at v1.57.15:

- base image `debian:bookworm-20250811` (`tools/buildutils/cw/Containerfile`),
  pinned by its multi-arch index digest;
- bazelisk v1.29.0 (`tools/buildutils/installbazel.sh`) and Bazel 8.5.1
  (`base/cvd/.bazelversion`), both verified by SHA256 and installed in the
  image. Upstream's `base/cvd/tools/bazel` wrapper would download Bazel again
  without checking it; the build sets `DISABLE_BAZEL_WRAPPER=1` so the
  verified binary runs;
- the `Build-Depends` of `base/debian/control`, plus `libasound2-dev` for
  `@system_alsa`, from **snapshot.debian.org** at a fixed time
  (`DEBIAN_SNAPSHOT`, `20261117T000000Z`, the day v1.57.15 was tagged) for
  `bookworm`, `bookworm-updates` and `bookworm-security`. The image's apt
  sources are replaced, so the live mirrors are never read; apt accepts the
  snapshot's expired `Valid-Until` (`Acquire::Check-Valid-Until=false`) and
  still checks signatures. Nothing is upgraded. The same Dockerfile gives the
  same package versions on any host and at any later date, so an amd64 image
  built months later matches the arm64 one; `packages.txt` records them.
  Bazel's C++ toolchain (LLVM 19.1.7) is fetched by Bazel.

The Bazel options are those `base/debian/rules` passes, computed the same
way: Bazel's default compilation mode (`fastbuild`) makes `debian/rules`
drop `-g` and `-O*` from `dpkg-buildflags`' `CFLAGS` and `CXXFLAGS` and not
ask for unstripped DWARF 4; then `--conlyopt`/`--cxxopt`/`--linkopt` from
`dpkg-buildflags` (run from `base/`, as `debuild` does),
`--linkopt=-Wl,--build-id=sha1`, `-c opt`, `--spawn_strategy=local`,
`--workspace_status_command` and `--build_tag_filters=-clang-tidy`. The
workspace status (`scripts/webrtc-stamp-helper.sh`) gives the keys of
upstream's `stamp_helper.sh`, with the upstream commit, since the tree is an
archive and not upstream's checkout. The exact list is in
`build-info.txt`. Upstream's package then strips the binary (`dh_strip`);
the recipe does not, so `webRTC` here carries its symbol table.

### Network: the one exception

Every other build in this repository runs with `--network none`. This one
needs the network, for three things, each pinned:

- **The upstream source.** Unless `--upstream` names a local clone, the
  script shallow-clones tag `v1.57.15` with git, by default from
  `https://github.com/google/android-cuttlefish.git`, into
  `out/webrtc/work-<arch>/upstream.git` (kept for later builds). The commit
  check (`de4c8b9`) is what pins the source, whatever the origin.
- **The build image**, built at every run (Docker's cache makes it a no-op
  when nothing changed): the base image from `mirror.gcr.io` by digest, the
  apt packages from `snapshot.debian.org` at `DEBIAN_SNAPSHOT`, bazelisk from
  `github.com` and Bazel from its release hosts, both checked by SHA256.
- **Bazel's fetches**: its toolchain and the C++ dependencies (the Bazel
  Central Registry modules and the archives `MODULE.bazel` and
  `build_external/` pin by hash, and the lockfile below). They are kept in
  the Docker volume **`cfvl-webrtc-bazel-cache`** (Bazel's output base and
  repository cache, mounted at `/root/.cache`), so a rebuild fetches nothing
  new; remove the volume to start from scratch.

**Lockfile.** Upstream does not commit `MODULE.bazel.lock` (it is in its
`.gitignore`), so there is no upstream lockfile to use. This repository pins
the one this recipe produced for v1.57.15 with the series applied:
`build/webrtc/MODULE.bazel.lock`. A normal build copies it into the tree and
runs Bazel with `--lockfile_mode=error`: module resolution, registry file
hashes and module extension results must match it exactly, or the build
fails. `--update-lockfile` lets Bazel update it instead
(`--lockfile_mode=update`) and leaves the result in
`out/webrtc/<arch>/MODULE.bazel.lock`, to review and commit. Generate it
from an empty cache (as after an image change): some extensions, such as
rules_go's Go SDK, record "facts" only when they resolve from scratch, and a
lockfile written from a warm cache lacks them and fails a cold
`--lockfile_mode=error` build. Every module
extension entry of the committed lockfile is architecture-independent
(`general`, with no recorded environment, file or directory input), so amd64
is expected to resolve to it unchanged; amd64 has not been built yet. If a
lockfile change is ever committed, for amd64 or anything else, build arm64
again with the new lockfile (in the default `--lockfile_mode=error`), so
that both artefacts come from the same pinned resolution.

### Runtime dependencies

`NEEDED` entries (`readelf -d`) of `webRTC` on arm64, with the official
binary extracted from `cuttlefish-base_1.57.15_arm64.deb` (`dpkg-deb -x`)
and this recipe's build of unpatched v1.57.15 as a control:

| Binary | NEEDED |
|---|---|
| official `cuttlefish-base` 1.57.15 | `libm.so.6`, `libopus.so.0`, `libc.so.6`, `ld-linux-aarch64.so.1` |
| this recipe, unpatched | the same |
| this recipe, patched | the same plus **`libasound.so.2`** (symbol version `ALSA_0.9`) |

The recipe adds no dependency of its own; the patch adds libasound, from the
ALSA bridge. Neither has an RPATH, and both need glibc 2.34 at most. The
add-on package must depend on the package that provides `libasound.so.2`:
`libasound2` on bookworm, `libasound2t64` on trixie (the 64-bit `time_t`
rename); `dpkg-shlibdeps` finds the right one when the package is built on
each release. The official package strips `webRTC` (`dh_strip`); this
recipe's binary keeps its symbol table (37 MB against 25 MB), so the
packaging should strip it, or ship the symbols apart, in the same way.

## Porting to a new upstream line

The series touches few upstream files: `webrtc/BUILD.bazel`,
`webrtc/main.cpp`, `webrtc/audio_handler.{h,cpp}` and `MODULE.bazel`. The
rest is new files. To port:

1. Extract the new tag with `git archive` into a scratch Git repository,
   commit it, and `git am` the compat series, then the VirtualLTE series
   (see [On an upstream bump](#on-an-upstream-bump)). New files apply as they are; conflicts
   come from the four upstream files.
2. Update `UPSTREAM_TAG`/`UPSTREAM_COMMIT` in `scripts/build-webrtc.sh`, the
   base image, bazelisk and Bazel versions in the Dockerfile (from the new
   tag's `tools/buildutils/` and `base/cvd/.bazelversion`), and the flags in
   `scripts/container-build-webrtc.sh` against the new `base/debian/rules`.
3. Regenerate the lockfile with `--update-lockfile`.
4. Re-export each series into its own directory with
   `git format-patch --zero-commit --no-signature`.

**v1.59.3** (audit A §2.4) changes `audio_handler.cpp` (+203/−45), and the
series does not apply there without porting:

- `audio_source_` becomes `capture_sources_`, one source per capture stream,
  and streams are sorted capture-first with re-derived ids. The router takes
  the microphone source in its constructor: pick the client microphone's
  source out of `capture_sources_` (not a virtual tuner source).
- `AudioMixer::OnPlayback` gains `fade` and `balance` arguments:
  `ModemAudioRouter::OnModemDownlink` must pass neutral values (no fade,
  centred balance), so guest ducking, fade and balance never reach the call.
- `StartStream` calls `AudioSource::Reset()` on capture streams, and
  `OnCaptureBuffer`'s holding-buffer handling was rewritten. The hook (guest
  gets silence while the call owns the microphone, and the
  `MicrophoneMutex` around the reads) must be placed again in the new
  function, before any read of the source and after the inactive-stream
  check.
- A new `AudioHandler` constructor takes a `virtual_tuner_source`; the router
  is created in whichever constructor builds the mixer.

The VioS wire protocol did not change in v1.59.3, and `main.cpp`'s audio
setup moved (stream and control layout from the guest audio config), so the
`main.cpp` patch needs its anchors redone, not its logic.
