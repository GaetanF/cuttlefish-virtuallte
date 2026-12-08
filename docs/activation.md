# Dispatchers and per-instance activation

The official `run_cvd` (cuttlefish-base 1.57.15, unmodified) starts
`$ANDROID_HOST_OUT/bin/modem_simulator` and `$ANDROID_HOST_OUT/bin/webRTC`
for every instance. A VirtualLTE group is created with
`cvd create --host_path=<farm>`: a private host-tools directory where every
file is a link to the official one, except those two, which are links to
the **dispatchers**. A dispatcher decides, per instance, which program runs:

- no activation file for the instance: the official binary, with the same
  arguments, environment and descriptors (**native**);
- an activation file: our binary (`/usr/lib/cuttlefish-virtuallte/bin/modem_simulator`
  or `.../bin/webRTC`), with the same arguments and descriptors, the
  instance's locks, and the environment the activation gives (**activated**);
- an activation file that is invalid, or any check that fails: an error on
  stderr (run_cvd's launcher log) and exit status 1. Never native.

A dispatcher replaces itself with `execve`: the program keeps its pid, its
parent (run_cvd), its descriptors and its file name, so log tags
(`modem_simulator(<pid>)`, `webRTC(<pid>)`) are those of the official
binaries.

Sources: `src/dispatch/`. Format of the compatibility manifest:
[compatibility.md](compatibility.md).

## Installed files

| Path | What |
|---|---|
| `/usr/lib/cuttlefish-virtuallte/dispatch/modem_simulator` | dispatcher for the modem; the farm's `bin/modem_simulator` links to it |
| `/usr/lib/cuttlefish-virtuallte/dispatch/webRTC` | dispatcher for webRTC; the farm's `bin/webRTC` links to it |
| `/usr/lib/cuttlefish-virtuallte/bin/modem_simulator`, `.../bin/webRTC` | our binaries; must be regular files (not links) |
| `/usr/lib/cuttlefish-virtuallte/compat/manifest.json` | the compatibility manifest |
| `/etc/cuttlefish-virtuallte/instance-<N>.conf` | activation files, written by the administrator or the management CLI |
| `/run/cuttlefish-virtuallte/` | runtime root: `root:cuttlefish-virtuallte`, mode 1770 (tmpfiles.d) |

`/usr/lib/cuttlefish-virtuallte` is the build-time constant `CFVL_PREFIX`
(CMake cache variable of the same name).

## The instance

The instance number is resolved exactly as upstream's
`InstanceFromEnvironment()` (v1.57.15 `config_utils.cpp`), with code shared
with the modem (`src/config/instance_env.cpp`): `$CUTTLEFISH_INSTANCE`, else
the number of a `vsoc-NN` `$USER`, else 1; a `vsoc-` or `cvd-` prefix is
dropped; a value ≤ 0 means 1. A value that is not a number (where upstream's
`std::stoi` would throw and the official binary would abort) is an error.
`cvd` sets `CUTTLEFISH_INSTANCE` for every instance it starts.

## The farm

The dispatcher finds the farm from **`argv[0]`**: run_cvd starts its
children as `HostBinaryPath(name)` = `$ANDROID_HOST_OUT/bin/<name>`
(v1.57.15 `config_utils.cpp:127`, `process/command.cc:110` puts the
executable path in `argv[0]`), and `ANDROID_HOST_OUT` is the group's host
path, the farm. `/proc/self/exe` cannot be used: it is the target of the
farm's link, the installed dispatcher. So:

1. `argv[0]` must contain a `/` (an error otherwise);
2. its directory is resolved (`realpath`: the group's `host_artifacts` link
   may lead to it) and must be named `bin`; its final component (the link to
   the dispatcher) is not resolved;
3. the farm is the parent of that `bin`, and `<farm>/.cfvl/farm.json` must
   exist, in native mode too: the official binary's path comes from it. A
   missing or invalid `farm.json` is an error.

### farm.json (written by the farm generator)

```json
{
  "schema": 1,
  "official_root": "/usr/lib/cuttlefish-common",
  "fingerprint": "<opaque, non-empty>"
}
```

| Key | Type | Meaning |
|---|---|---|
| `schema` | integer | 1. Any other value is refused. |
| `official_root` | string, absolute | The host directory the farm mirrors (normally `/usr/lib/cuttlefish-common`, or a fetched host package). The official binary is `<official_root>/bin/<name>`; links in it are followed and the target must be an executable regular file, not the dispatcher itself. `official_root` must not be the farm. |
| `fingerprint` | string, non-empty | The farm generator's identifier of the host build it mirrored. The dispatcher does not interpret it; it is quoted in the unqualified-host warning and error. |

Every key is required; any other key is refused. A fixture:
`src/dispatch/unittest/farm.json`, which `dispatch_unit_test` parses.

## Activation file

`/etc/cuttlefish-virtuallte/instance-<N>.conf`, where `<N>` is the instance
number in decimal without leading zeros. It must be a regular file (not a
symbolic link), owned by root and writable by nobody else; mode 0644 lets
the instance's user read it. Anything else is an error, including a file the
dispatcher cannot read: only a file that does not exist (`ENOENT`) means
native.

```
# VirtualLTE on instance 1
user=alice
mbim_device=/dev/cuttlefish-virtuallte/356938035643809
audio_device=hw:CARD=VirtualLTE,DEV=0
sandbox=on
allow_unqualified_host=false
```

Format: one `key=value` per line, the key at the start of the line, no space
around `=`, no space at either end of the value. Empty lines and lines whose
first non-blank character is `#` are ignored. No includes, no quoting, no
continuation. Unix line endings; a carriage return, a control character or
a NUL byte is an error. At most 64 KiB.

| Key | Required | Value |
|---|---|---|
| `user` | yes | The only user allowed to run this instance: the dispatcher compares it with the name of its effective uid. |
| `mbim_device` | yes | Absolute path under `/dev`, with no `.`, `..` or empty component: the MBIM modem's character device, or a link to it (the udev link `/dev/cuttlefish-virtuallte/<serial>`). The modem dispatcher resolves it and passes the canonical device path: the modem's sandbox requires one. |
| `audio_socket` | one of the two | Absolute path, at most 107 bytes, no `.`, `..` or empty component: VirtualLTE's call audio socket (voice contract §4). |
| `audio_device` | one of the two | ALSA PCM name of one card: `hw:` or `plughw:`, then the card (index, id, or `CARD=<index or id>`), then optionally `,<device>` or `,DEV=<device>`. `default`, `pulse`, `dmix` and other plugins are refused: they do not name one card, so no lock could keep two instances off it. These are the forms the validated build's sandbox accepted. |
| `sandbox` | no | `on` (default) or `off`. `off` makes the dispatcher set `CFVL_MODEM_SANDBOX=off` for the modem ([sandbox.md](sandbox.md)). |
| `allow_unqualified_host` | no | `false` (default) or `true`: run on official host tools that are not a qualified build, with one warning ([compatibility.md](compatibility.md)). |

An unknown key, a key given twice, a missing required key, both or neither
of `audio_socket` and `audio_device`, an empty value or a malformed value is
an error naming the file, the line and the key.

## What an activated dispatcher checks

In this order; the first failure is reported and nothing is executed.

1. The instance number, the farm and the official binary (as in native
   mode), then the activation file.
2. The effective user's name equals `user=`. The group
   `cuttlefish-virtuallte` exists and the process has it.
3. The compatibility manifest loads; every argument is a flag run_cvd
   v1.57.15 passes to this program ([compatibility.md](compatibility.md)).
4. The instance configuration (`$CUTTLEFISH_CONFIG_FILE`, else
   `$HOME/.cuttlefish_config.json`, as upstream) parses, has every key the
   manifest lists for this program and for the dispatcher with its type,
   and:
   - `instances.<N>.enable_audio` is true. The webRTC patch refuses
     `MODEM_*` without audio (`docs/webrtc-patch.md`); the modem dispatcher
     checks it too, so the instance fails on its first process;
   - `instances.<N>.enable_modem_simulator` is true. Without it run_cvd
     starts no modem at all (v1.57.15 `launch/modem.cpp`), so only webRTC
     would take VirtualLTE's side; the webRTC dispatcher refuses it;
   - `instances.<N>.modem_simulator_instance_number` is 1: one external
     MBIM modem backs exactly one simulated modem.
5. Modem: `-server_fds` names exactly one descriptor (an empty
   `-server_fds=`, run_cvd's argument for `--modem_simulator_count=0`, names
   none); `mbim_device` resolves to a character device outside `/proc` and
   `/sys`.
   webRTC: `audio_device`'s card exists (`/proc/asound`); an
   `audio_socket` is not looked up (VirtualLTE may create it later; webRTC
   retries).
6. The official host tools are a qualified build, or the activation allows
   an unqualified one (one WARNING line).
7. The runtime directory (below).
8. Our binary is an executable regular file.
9. The locks (below).

These cover every configuration error webRTC and the modem would raise at
startup (`docs/webrtc-patch.md`, "Configuration errors";
`docs/call-audio-state.md`, "Errors"): audio enabled, values not empty,
exactly one complete transport, absolute paths within 107 bytes, the call
state socket's directory rules. A correct launch never reaches theirs.

## Environment

An activated program gets the environment the dispatcher received, without
`MODEM_MBIM_DEVICE`, `MODEM_AUDIO_SOCKET`, `MODEM_AUDIO_DEVICE`,
`MODEM_CALL_AUDIO_STATE_SOCKET` and `CFVL_MODEM_SANDBOX` (so that a value
left in `cvd`'s environment cannot override the activation), plus the
variables below, appended in this order. Everything else, `CUTTLEFISH_*`,
`HOME`, `ANDROID_HOST_OUT` included, is as received.

The reference is the validated build's `run_cvd` (`patches/reference/run_cvd.diff`),
which took the `MODEM_*` variables from its own environment:

| Program | Variable | When | Reference (`run_cvd.diff`) |
|---|---|---|---|
| modem | `MODEM_MBIM_DEVICE=<canonical device>` | always | `launch/modem.cpp`: `cmd.UnsetFromEnvironment("MODEM_MBIM_DEVICE"); cmd.AddEnvironmentVariable("MODEM_MBIM_DEVICE", mbim_device)` |
| modem | `MODEM_CALL_AUDIO_STATE_SOCKET=/run/cuttlefish-virtuallte/instance-<N>/call-state.sock` | `audio_device` | `launch/modem.cpp`: `-call_audio_state_fd=<socket pair end>` when `MODEM_AUDIO_DEVICE` is set and not empty. The official run_cvd cannot pass the descriptor; the named socket replaces it (`docs/call-audio-state.md`). |
| modem | `CFVL_MODEM_SANDBOX=off` | `sandbox=off` | none: the reference sandboxed the modem with run_cvd's sandbox2 policy; our modem sandboxes itself, on unless this is set (`docs/sandbox.md`) |
| webRTC | `MODEM_AUDIO_SOCKET=<audio_socket>` | `audio_socket` | `launch/streamer.cpp`: `webrtc.UnsetFromEnvironment("MODEM_AUDIO_SOCKET"); webrtc.AddEnvironmentVariable("MODEM_AUDIO_SOCKET", audio_socket)` |
| webRTC | `MODEM_AUDIO_DEVICE=<audio_device>` | `audio_device` | `launch/streamer.cpp`: same for `MODEM_AUDIO_DEVICE` |
| webRTC | `MODEM_CALL_AUDIO_STATE_SOCKET=<same path as the modem's>` | `audio_device` | `launch/streamer.cpp`: `-modem_call_audio_state_fd=<socket pair end>` with `MODEM_AUDIO_DEVICE` |
| both | — | `audio_socket` and `audio_device` | `launch/streamer.cpp`: `CF_EXPECT(!(has_socket && has_device))`; here the activation file cannot hold both |

The modem gets no `MODEM_AUDIO_SOCKET` or `MODEM_AUDIO_DEVICE`, and webRTC
no `MODEM_MBIM_DEVICE`. In the reference they reached the other process
only because run_cvd's whole environment was inherited (`Command` copies
`environ`), not because run_cvd passed them; the modem reads no
`MODEM_AUDIO_*` (`src/modem/main.cpp`), and webRTC no `MODEM_MBIM_DEVICE`.
Values are passed as written in the activation file, except
`MODEM_MBIM_DEVICE`, which is resolved.

## Runtime directory

- `/run/cuttlefish-virtuallte`: must exist, not be a link, and be owned by
  root and the group `cuttlefish-virtuallte` with mode 1770 (the package's
  tmpfiles.d entry creates it at boot). Sticky: no user can rename or
  remove another's entries. Group-only: other users cannot reach it.
- `/run/cuttlefish-virtuallte/instance-<N>/`: created by whichever of the
  two dispatchers runs first, as the instance's user, mode 0700. An existing
  one must be a directory (not a link) owned by that user with mode 0700.
  It is created atomically (a temporary directory, set up, then renamed into
  place unless one already exists), so the other dispatcher never sees it
  half made.
- `call-state.sock` in it is the call state socket. The directory passes
  both ends' rules (`docs/call-audio-state.md`, `docs/webrtc-patch.md`):
  canonical, owned by the user both run as, writable by nobody else, not a
  shared directory, every directory above it owned by root or that user.
  The dispatchers check them. Modem and webRTC run as the same user under
  run_cvd, which the webRTC peer check requires.

## Locks

Exclusive `flock` locks (`LOCK_EX | LOCK_NB`), so that no two instances, in
any group and of any user, share an instance number, an MBIM modem or a call
audio device or socket:

| Program | Lock file under `/run/cuttlefish-virtuallte/locks/` | Covers |
|---|---|---|
| modem | `instance-<N>.modem` | the instance's modem |
| modem | `mbim-<major>:<minor>` | the MBIM device, by device number: two links to one device collide |
| webRTC | `instance-<N>.webrtc` | the instance's webRTC, and its call state socket path in `instance-<N>/` |
| webRTC | `alsa-<card id>` | the sound card, by its id (`/proc/asound/card<i>/id`): every name of one card collides |
| webRTC | `audio-socket-<16 hex>` | the audio socket: the first 16 hex digits of the SHA-256 of its canonical path (directory resolved when it exists) |

- `locks/` is created when missing with group `cuttlefish-virtuallte` and
  mode 1770 (an existing one must have them); lock files with that group and
  mode 0660, so users of the group can lock each other's files. An existing
  lock file is opened without `O_CREAT` (`fs.protected_regular` refuses
  `O_CREAT` on another user's file in a sticky directory).
- The lock descriptors are **not** close-on-exec: the program inherits them
  and holds the locks until it exits; a crash releases them. The holder's
  pid (the dispatcher's, which the program keeps) is written into the file.
- A held lock is an error naming the resource, the lock file and, when the
  file holds one, the holder's pid.
- The instance lock is taken first, then the resource lock.

## Errors

Every error is one line on stderr, then exit status 1:

```
cuttlefish-virtuallte <modem_simulator|webRTC> dispatcher: ERROR: <what>. Fix: <how>
```

The warning for an allowed unqualified host:

```
cuttlefish-virtuallte <program> dispatcher: WARNING: the official host tools under <dir> are not a qualified host build for <arch> (assemble_cvd=<sha256> modem_simulator=<sha256> run_cvd=<sha256> webRTC=<sha256>; farm fingerprint <fp>); running <program> because <file> sets allow_unqualified_host=true
```

| Condition | Message names |
|---|---|
| instance number not a number | the variable and its value |
| `argv[0]` without directory, directory not `bin`, `farm.json` missing, unreadable, invalid JSON, wrong `schema`, missing or unknown key, `official_root` not absolute or missing or the farm itself | `farm.json` and the key |
| official binary missing, not executable, or the dispatcher itself | its path |
| activation file: link, not a regular file, unreadable, wrong owner, writable by group or others, larger than 64 KiB | the file, the owner and mode |
| activation file: syntax (leading whitespace, no `=`, CR, control character, NUL), unknown key, duplicate key, empty value, whitespace around a value | the file, the line, the key |
| activation file: `user`, `mbim_device` missing; no transport or both; invalid user name, path, ALSA name, `sandbox` or `allow_unqualified_host` value | the file, the line, the key, the value |
| effective user is not `user=`; has no name | both names |
| group `cuttlefish-virtuallte` missing, or the process lacks it | the group, the `usermod` to run |
| manifest missing or invalid | the manifest path, the key |
| argument not a known flag (`-call_audio_state_fd`, `-modem_call_audio_state_fd` included) | the argument, its position, the known flags, the cuttlefish-base range the package was built against |
| config file unreadable or invalid JSON; key missing or of the wrong type | the file, the key, the reader |
| `enable_audio` false | the key, `--enable_audio=true` |
| `enable_modem_simulator` false | the key, `--enable_modem_simulator=true` |
| `modem_simulator_instance_number` not 1 | the key, the count, `--modem_simulator_count=1` |
| modem: `-server_fds` with no descriptor or more than one | the count, `--modem_simulator_count=1` |
| modem: `mbim_device` does not resolve, or not to a character device | the path and its target |
| webRTC: `audio_device`'s card not in `/proc/asound` | the device, the card |
| unqualified host without `allow_unqualified_host=true` | the four SHA-256, the farm fingerprint, the key to set |
| run dir missing, a link, not a directory, wrong owner, group or mode | the path, what it has, what it needs |
| instance dir not a directory, a link, wrong owner or mode; state socket dir rules | the path, what it has, what it needs |
| locks dir wrong group or mode, a link; lock file not a regular file or unopenable | the path |
| our binary not an executable regular file | its path |
| lock held | the resource, the lock file, the holder's pid |
| `execve` failed | the path and the reason |

## Validating all activation files (management CLI)

`ValidateActivations(const Host&)` (`src/dispatch/activation.h`) checks
every `instance-<N>.conf` together and returns one message per problem:

- a file that does not load (as above), or whose name has a malformed
  number (`instance-01.conf`: such a file is never read by a dispatcher);
- a `user` that does not exist or lacks the group `cuttlefish-virtuallte`;
- two files naming the same MBIM device (by device number when it resolves,
  by path otherwise), the same sound card (by card id when it exists, by the
  card as written otherwise) or the same audio socket (by canonical path).

The locks enforce the same at run time; the validator reports it before
anything starts.

## Build

- C++20, our code only, linked with `-static-libstdc++ -static-libgcc`;
  glibc stays dynamic. `dispatch_release_test` checks that the release
  dispatchers need nothing but `libc.so.6`, `libm.so.6` and the dynamic
  loader. No GLib, libmbim, jsoncpp, fmt or Abseil: the JSON reader
  (`src/dispatch/json.cpp`) and SHA-256 (`src/dispatch/sha256.cpp`) are
  ours.
- Native mode reads the environment, `farm.json` and the activation file's
  directory entry, and executes; it writes nothing and prints nothing.
  Activated mode also hashes the four official binaries (about 190 MB/s on
  the arm64 build host: some 0.3 s for 60 MB of official binaries) and
  reads the instance configuration. No network, no waiting.
- CMake targets: `cfvl_dispatch` (library), `dispatch-modem` and
  `dispatch-webrtc` (files `dispatch/modem_simulator` and `dispatch/webRTC`
  in the build tree), `compat-manifest` (`compat/manifest.json`).

## Tests

`dispatch_unit_test` (in process) and `dispatch_exec_test` (the dispatcher
binaries, started as run_cvd starts them) run unprivileged in the build
containers. The exec tests use a fake farm, copies of `dispatch_fake_program`
as the official binaries and ours (a compiled program that dumps its
executable, argv, environment and descriptors: a script would have its
`argv[0]` replaced by the kernel and descriptors of the shell), and a fake
`/etc`, `/run`, `/dev` (links to `/dev/null` and `/dev/zero`), `/proc/asound`
and prefix under a temporary directory.

Those paths, the required owners, the group id and the user name come from
`CFVL_TEST_*` variables, read only by the **test builds** of the dispatchers
(`test-dispatch-modem`, `test-dispatch-webrtc`, compiled with
`CFVL_DISPATCH_TEST_SEAMS`). The release dispatchers contain no code that
reads them: `dispatch_release_test` checks that their files contain no
`CFVL_TEST_` string (and that the test build does).
