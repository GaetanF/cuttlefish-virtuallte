# Dispatchers and per-instance activation

The official `run_cvd` (cuttlefish-base 1.57.15, unmodified) starts
`$ANDROID_HOST_OUT/bin/modem_simulator` and `$ANDROID_HOST_OUT/bin/webRTC`
for every instance. A VirtualLTE group is created with
`cvd create --host_path=<farm>`: a private host-tools directory where every
file is a link to the official one, except those two, which are links to
the **dispatchers** ([farm.md](farm.md) for how farms are made, checked and
removed). A dispatcher decides, per instance, which program runs:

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
| `/usr/lib/cuttlefish-virtuallte/dispatch/cuttlefish-virtuallte-sync` | the root-only tool that makes the lock files match the activation files ("Locks") |
| `/usr/lib/cuttlefish-virtuallte/compat/manifest.json` | the compatibility manifest |
| `/etc/cuttlefish-virtuallte/instance-<N>.conf` | activation files, written by root (the administrator or the management CLI (`cvd-virtuallte`, [operations.md](operations.md))) |
| `/run/cuttlefish-virtuallte/` | runtime root: `root:cuttlefish-virtuallte`, mode 1770 (tmpfiles.d) |
| `/run/cuttlefish-virtuallte/locks/` | lock files: `root:root`, mode 0755 (tmpfiles.d); the files `root:cuttlefish-virtuallte`, mode 0640, made by `cuttlefish-virtuallte-sync` |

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

The schema, the farm's layout and the generator are in
[farm.md](farm.md). What a dispatcher does with it, in native mode too:

| Key | Type | Use |
|---|---|---|
| `schema` | integer | 1. Any other value is refused. |
| `official_root` | string, absolute | The host directory the farm mirrors: `/usr/lib/cuttlefish-common` when the host package has the substitution marker, the host package otherwise. The official binary is `<official_root>/bin/<name>`; links in it are followed and the target must be an executable regular file, not the dispatcher itself. `official_root` must not be the farm, nor another farm (a directory with `.cfvl/farm.json`): its binaries would be dispatchers executing each other. |
| `host_package` | string, absolute | The host package the farm was made from. Read by `cuttlefish-virtuallte-farm verify`, not by the dispatchers. |
| `fingerprint` | string, non-empty | The fingerprint of the farm's contents, and its name unless `name` is given: the farm directory must be named after it (a moved or copied farm is refused). Quoted in the unqualified-host warning and error. |
| `name` | string, optional | The farm's name when a refresh made it differ from its fingerprint ([farm.md](farm.md), "Refresh"): the farm directory must then be named `name`. |
| `virtuallte_version` | string, non-empty | Must equal the dispatcher's own version (`CFVL_VERSION`): a farm made by another cuttlefish-virtuallte is refused. |
| `cuttlefish_base_version` | string, non-empty | Informative. |
| `official_binaries` | object | `modem_simulator` and `webRTC`, each `{path, ino, size, mtime_ns}`: the official file as the farm was made. The dispatcher's `stat` of its official program must match it, or it fails with "farm built for another cuttlefish-base; stop the whole group and refresh its farm (cvd-virtuallte refresh)". |

Every key is required; any other key is refused. A fixture:
`src/dispatch/unittest/farm.json`, which `dispatch_unit_test` parses.

### The in-use file

Before it executes anything, in both modes, a dispatcher opens
`<farm>/.cfvl/inuse` read-only without close-on-exec and takes a shared
`flock` on it without waiting. The program it starts inherits the
descriptor and keeps the farm in use for its lifetime; the farm's gc removes
only farms it can lock exclusively ([farm.md](farm.md), "In use"). A missing
in-use file, one gc holds, or one gc removed between the open and the lock
is an error.

### The dispatcher entries

In both modes, after the official binary, a dispatcher checks that the farm
still runs the dispatchers: it was started as `<farm>/bin/<its program>`,
`<farm>/bin/modem_simulator` and `<farm>/bin/webRTC` both resolve to
`<prefix>/dispatch/<name>`, and the farm has no
`etc/debian_substitution_marker`. cvd's development-only substitutions
relink those entries to the official programs ([farm.md](farm.md),
"Relinked dispatchers"); a relinked entry never reaches a dispatcher, so
the other one refuses for it.

## Activation file

`/etc/cuttlefish-virtuallte/instance-<N>.conf`, where `<N>` is the instance
number in decimal without leading zeros. It must be a regular file (not a
symbolic link), owned by root and writable by nobody else; mode 0644 lets
the instance's user read it. Anything else is an error, including a file the
dispatcher cannot read: only a file that does not exist (`ENOENT`) means
native, and only in a directory `/etc/cuttlefish-virtuallte` that exists, is
not a link, is root's and is writable by nobody else (checked in native mode
too: otherwise another user could remove an activation file and make the
instance native).

Activation is keyed by the instance number only, not by the group: any group
whose instance gets number `<N>` is activated by `instance-<N>.conf`. The
management CLI pins the number (`cvd create --instance_nums=<N>`) and keeps
one group per activated number; a group created without it may be given a
free activated number.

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
first non-blank character is `#` are ignored; a comment is a line of its
own (`audio_socket=/run/vl/voice.sock # main` is a path with a space, an
error). No includes, no quoting, no continuation. Keys and values are
printable ASCII; comments may hold any text. Unix line endings: a carriage
return anywhere, comments included, is an error, as are a control
character (a tab included) or a byte outside printable ASCII on a key
line, a NUL byte, and a UTF-8 byte order mark. At most 64 KiB.

| Key | Required | Value |
|---|---|---|
| `user` | yes | The only user allowed to run this instance: the dispatcher compares it with the name of its effective uid. |
| `mbim_device` | yes | The udev link of the modem's serial, `/dev/cuttlefish-virtuallte/<serial>`: directly under that directory, with no space and no `.`, `..` or empty component. A kernel name such as `/dev/cdc-wdm0` is refused, by `activate`, `check`, the sync and both dispatchers: it changes with the order modems are plugged in, and could give the instance another UE's modem. It must resolve to a character device outside `/proc`, `/sys`, `/dev/shm` and `/dev/mqueue`. The modem dispatcher resolves it and passes the canonical device path: the modem's sandbox requires one. |
| `audio_socket` | one of the two | Absolute path, at most 107 bytes, no space, no `.`, `..` or empty component: VirtualLTE's call audio socket (voice contract §4). Its directory must be owned by root or by `user`, writable by neither its group nor everyone, and canonical (no symbolic link on its path): another user who could write there, or repoint a link, could bind the socket first and take the call audio. `activate` and `check` check it when the directory exists; the webRTC dispatcher requires it. |
| `audio_device` | one of the two | ALSA PCM name of one card: `hw:` or `plughw:`, then the card (index, id, or `CARD=<index or id>`), then optionally `,<device>` or `,DEV=<device>`. `default`, `pulse`, `dmix` and other plugins are refused: they do not name one card, so no lock could keep two instances off it. These are the forms the validated build's sandbox accepted. `cvd-virtuallte activate` accepts only `hw:CARD=<id>` and `plughw:CARD=<id>` (optionally `,DEV=<n>`), and `check` reports the others: an index changes with the order cards appear in ([operations.md](operations.md), "Call audio"). |
| `sandbox` | no | `on` (default) or `off`. `off` makes the dispatcher set `CFVL_MODEM_SANDBOX=off` for the modem ([sandbox.md](sandbox.md)). |
| `allow_unqualified_host` | no | `false` (default) or `true`: run on official host tools that are not a qualified build, with one warning ([compatibility.md](compatibility.md)). Within the package's Cuttlefish line only: another cuttlefish-base line is refused either way. |

An unknown key, a key given twice, a missing required key, both or neither
of `audio_socket` and `audio_device`, an empty value or a malformed value is
an error naming the file, the line and the key.

## What an activated dispatcher checks

In this order; the first failure is reported and nothing is executed.

1. The instance number, the farm (its version and name), the official
   binary (its stamp) and the dispatcher entries, as in native mode, then
   the activation file.
2. The effective user's name equals `user=`. The group
   `cuttlefish-virtuallte` exists and the process has it.
3. The compatibility manifest loads; the installed cuttlefish-base is
   within its Cuttlefish line, whatever `allow_unqualified_host` says
   ([compatibility.md](compatibility.md), "The Cuttlefish line"); every
   argument is a flag run_cvd v1.57.15 passes to this program.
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
   webRTC: `audio_device`'s card exists (`/proc/asound`) and is on the
   same USB device as the modem `mbim_device` resolves to (sysfs, below);
   `audio_socket`'s directory exists, is canonical, belongs to root or
   `user` and is writable by no one else; the socket itself is not looked up (VirtualLTE
   may create it later; webRTC retries).
6. The official host tools are a qualified build, or the activation allows
   an unqualified one (one WARNING line).
7. The runtime directory (below).
8. Our binary is an executable regular file.
9. The locks (below), and the activation they record.
10. The activation record (below).
11. The farm's in-use file (above), share-locked.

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
  half made. When the activation's `user=` changes, the sync (as root)
  removes the former user's directory while no instance lock of N is held:
  in one pass, never following a link, within a budget (100,000 entries,
  256 levels, 10 s for all instances). A tree past it is left in place
  with a WARNING for that instance only, which cannot start until root
  removes it; the sync goes on. The sync unit also has a 90 s start time
  limit, so the postinst never waits for ever.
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
| modem | `instance-<N>.modem` | the instance's modem; holds the SHA-256 of the activation file it was made for |
| modem | `mbim-<key of mbim_device>` | the MBIM device, by `mbim_device` as written (without `/dev/`) |
| webRTC | `instance-<N>.webrtc` | the instance's webRTC, and its call state socket path in `instance-<N>/`; holds the same SHA-256 |
| webRTC | `audio-alsa-<key of the card>` | the sound card, by `audio_device`'s card as written (`hw:CARD=Modem,DEV=1`: `Modem`) |
| webRTC | `audio-socket-<key of audio_socket>` | the audio socket, by `audio_socket` as written |

The key of a value keeps `A`-`Z`, `a`-`z`, `0`-`9`, `.` and `-`, and writes
every other byte as `_` and two hex digits (`cuttlefish-virtuallte/356938035643809`:
`cuttlefish-virtuallte_2f356938035643809`), so two values never share a
key; a key longer than 160 bytes is `_sha256-<SHA-256 of the value>`,
which no value's key can be (`_` is always followed by two hex digits in
one).

### Who makes them: cuttlefish-virtuallte-sync

Lock files are **root's**. `cuttlefish-virtuallte-sync [--wait=<seconds>]`
(root only; `SyncLocks()` in `src/dispatch/sync.h`) makes them match the
activation files. The management CLI runs it after every change, the
package's postinst after installation, and a boot-time unit after
tmpfiles.d has recreated `/run/cuttlefish-virtuallte/locks` and before any
instance starts (`/run` starts empty: until the sync has run, activated
instances fail with "run cuttlefish-virtuallte-sync"). It:

1. Waits for any other sync, up to `--wait` seconds (30 by default). The
   mutex is `locks/.sync-exclusive`, root's, mode 0600: no user can open it,
   so no user can stall the sync through it.
2. Reads every activation file **once** and checks them together with
   `ValidateActivations()` (below): the SHA-256 it records is that of the
   bytes it validated. Any problem: nothing changes. An activation file or
   directory that cannot be listed (even midway), opened or read is the
   system's failure (status 3), not an invalid activation (1).
3. Opens and try-locks every lock file concerned **before changing
   anything**. Only "absent" and "not a lock file" (a link, a socket,
   anything but a regular file: nobody can hold those) are conclusions; any
   other failure to open, stat, lock or read one (no descriptor left, no
   memory, a refusal) leaves unknown whether an instance holds it, and
   nothing changes. Nor does a failure to list `locks/` midway, or a
   directory under a name the sync may write or remove (it could neither):
   the sync stops before its first change, and says so. A lock file that is
   not a regular file is replaced, and the change says so.
4. Refuses, changing nothing at all, when an instance whose activation was
   added, changed or removed since the last sync holds one of its instance
   lock files (it runs), or when a lock file that must be replaced is
   held. The running instance's new activation is not applied, so the sync
   could not check the others against what it actually runs (a new
   activation naming another name of its device would pass).
5. Then, for every activation, writes `instance-<N>.modem` and
   `instance-<N>.webrtc` holding the file's SHA-256, and the device and
   audio lock files, as `root:cuttlefish-virtuallte`, mode 0640, where they
   are missing, different or not so (owner, group, mode, a link, more than
   one name); removes the instance lock files of a removed activation; and
   removes a lock file no activation names unless it is held (then kept,
   and reported).

Files are written whole and renamed into place, and a lock file is replaced
or removed only while the sync holds its lock. Every lock file it examines
stays open until it ends (about four descriptors per instance): the tool
raises its open-file soft limit to the hard limit (at most `fs.nr_open`),
and warns when it cannot. It never changes an
activation file. What it did is on stdout; each problem is one
`cuttlefish-virtuallte-sync: ERROR: <what>. Fix: <how>` line on stderr, and
an unknown file in `locks/` one `WARNING` line. Exit status:

| Status | Meaning |
|---|---|
| 0 | done: the lock files match the activation files |
| 1 | an activation file is invalid: nothing changed |
| 2 | a running instance blocks the change: nothing changed |
| 3 | system error (installation; listing, opening or reading an activation file or a lock file; a directory in `locks/`): nothing changed. Or a write or removal itself failed: the error says how many files were already changed (a dispatcher refuses an instance whose lock files do not match; the next sync converges) |
| 4 | another sync kept running past `--wait`: nothing changed |
| 5 | not run as root: nothing changed |
| 64 | usage error |

### How a dispatcher takes them

- `locks/` must exist, not be a link, and be `root:root` with mode 0755: a
  dispatcher never creates it (tmpfiles.d does, at boot).
- A lock file is opened read-only, without following a link, and **not**
  close-on-exec: the program inherits the descriptor and holds the lock
  until it exits; a crash releases it. It must be a regular file with one
  name, `root:cuttlefish-virtuallte`, mode 0640. A missing one means the
  activation was not synced: an error asking to run
  `cuttlefish-virtuallte-sync` as root.
- After `flock`, the file at the path must still be the one locked (device
  and inode): if the sync replaced it meanwhile, the dispatcher starts over,
  at most 8 times, then fails.
- The instance lock must hold the SHA-256 of the activation file the
  dispatcher read: otherwise the file changed since the last sync, an
  error.
- A held lock is an error naming the resource, the lock file, the activation
  file and the holder's pid, read from `/proc/locks` (nothing is written
  into lock files). When the holder is running a sync (it also holds
  `locks/.sync-exclusive`, which only root can open: the tool or the
  management CLI), which holds each lock file briefly while it checks it,
  the dispatcher tries again every 50 ms for up to 2 s; past that, the error
  names the sync and asks to wait for it. Reading `/proc/locks` takes tens of
  milliseconds, during which the lock may be released: when no holder is
  listed, the dispatcher also tries again, within the same 2 s, and another
  process is reported as the holder only when two tries in a row find it.
  `/proc/locks` names the process
  that took a lock, even after it exited while a child keeps it: if that pid
  is reused by a running sync, the dispatcher waits up to 2 s for nothing
  and names the wrong process (no other effect).
- The instance lock is taken first, then the resource lock.

### Trust model

- Only root creates, changes and removes activation files
  (`/etc/cuttlefish-virtuallte`, root's, files `root:root` 0644) and lock
  files (`locks/`, `root:root` 0755).
- A member of the group `cuttlefish-virtuallte` can open and lock every lock
  file (group read), but cannot create, remove, rename or write one: a group
  member cannot remove another's locks, or replace one under its holder.
  `dispatch_root_test` checks this with root's real owners and an
  unprivileged member.
- Users outside the group cannot open the lock files, nor reach
  `/run/cuttlefish-virtuallte`.
- A group member **can deny service**: by holding an instance or a resource
  lock file (or by running an instance), it keeps another instance from
  starting, and a sync from applying a change that concerns it. The holder's
  pid is reported. A member **cannot block or subvert the sync**: its mutex
  is root's alone, and no lock file a member holds is ever replaced or
  removed.
- The device nodes (the modems, the sound cards) are open to the whole
  group that owns them, not to one instance's user: what keeps an instance
  off another's devices is the dispatchers, which hold the uniqueness locks
  and refuse a device that is not the activation's; a group member that
  opens a node directly is not stopped.

### What the locks do not see

Device and audio locks are keyed by the activation's values **as written**,
because only root makes lock files and a dispatcher cannot make one for the
device number it finds. Two names of one device are caught by the sync,
which compares device numbers (`mbim_device`), card ids (`audio_device`) and
canonical paths (`audio_socket`) of the devices present when it runs. So:

- MBIM modems are named by their by-serial udev link
  (`/dev/cuttlefish-virtuallte/<serial>`; any other name is refused), and
  sound cards should be named by id (`hw:CARD=<id>`): those follow the
  device across re-plugs;
- the webRTC dispatcher, `activate` and `check` also check that the sound
  card is on the modem's own USB device (`/sys/class/sound/card<N>/device`
  and `/sys/class/usbmisc/<cdc-wdm>/device` lead to the same USB device),
  so a card that came to be another UE's is refused at start, whatever its
  name; a card not on USB, or sysfs that cannot be read, is refused too.
  This check is not yet qualified on a real device;
- after re-plugging a modem or a sound card, or changing a link an
  activation names, run `cuttlefish-virtuallte-sync` again: a name that
  came to mean another instance's device after the last sync is not seen.

## Changing an activation

**An activation file is created, changed or removed only while its instance
is stopped.** The two programs of an instance decide independently, each
when run_cvd starts it, whether the instance is activated; an activation
changed in between would leave one native and the other activated.

What enforces or reveals it:

- `cuttlefish-virtuallte-sync` refuses to apply an added, changed or removed
  activation while the instance's lock files are held (and then changes
  nothing at all), and reports it on every run until the instance stops.
  The management CLI writes activations through it, and first checks that
  the instance does not run at all (no cvd group with that instance, no
  run_cvd for it): the try-lock alone cannot see a native instance.
- A file changed in `/etc` without a sync is refused by the activated
  dispatchers (the instance lock records another SHA-256), and a file
  created without a sync has no lock files: both are errors at start.
- Each activated dispatcher records the activation's SHA-256 and its pid in
  `/run/cuttlefish-virtuallte/instance-<N>/activation.modem` or
  `activation.webrtc`. If the other program's record names the process that
  holds the other program's instance lock (it runs) and another SHA-256,
  the dispatcher fails.
- Not seen, because a native program takes no lock and leaves no trace:
  - an activation file removed by root, without a sync, between the two
    programs' starts: the program started first is activated, the other
    native;
  - an activation **added and synced** between the two programs' starts
    (the modem started native, webRTC then starts activated): the sync sees
    no held lock, since the native modem holds none. The management CLI's
    "not running at all" check is what keeps this from happening.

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
| official binary missing, not a regular file, not executable, or the dispatcher itself; `official_root` a farm | its path, the reason |
| official `modem_simulator`/`webRTC` not the file `farm.json` recorded (cuttlefish-base reinstalled or upgraded, host package changed) | "farm built for another cuttlefish-base; stop the whole group and refresh its farm (cvd-virtuallte refresh)", both stamps, the farm |
| farm made by another cuttlefish-virtuallte version | both versions, "farm built for another cuttlefish-virtuallte" |
| farm not named after its fingerprint (or its recorded `name`) | the farm, the name, "moved or copied" |
| farm entry `bin/modem_simulator` or `bin/webRTC` not leading to the dispatcher, the farm with a substitution marker, or the dispatcher started under another name | the entry and its target, `--host_substitutions` and `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE` |
| farm's in-use file missing, held by the farm's gc or a refresh, or removed or exchanged while the dispatcher started | the file, "being removed by cuttlefish-virtuallte-farm gc, or refreshed" / "was removed by cuttlefish-virtuallte-farm gc, or refreshed" |

Every farm error (the rows from `farm.json` to here) ends with the remedy
that works for an existing group: stop it, remove it (`cvd rm` deletes its
disks and data) and create it again, which gives it a new farm.

Every error, of any row, waits 2 s before the exit status 1: run_cvd with
`--restart_subprocesses` restarts a failed program at once, and the wait
bounds that loop.
| activation file: link, not a regular file, unreadable, wrong owner, writable by group or others, larger than 64 KiB | the file, the owner and mode |
| activation directory missing, a link, not root's, or writable by group or others (native mode too) | the directory, its owner and mode |
| activation file: syntax (leading whitespace, no `=`, CR, control character or byte outside printable ASCII, NUL, byte order mark), unknown key, duplicate key, empty value, whitespace around a value | the file, the line, the key |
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
| our binary not an executable regular file | its path |
| locks dir missing, a link, not a directory, wrong owner, group or mode | the path, what it has, what it needs, tmpfiles |
| lock file missing (activation not synced) | the lock file, the resource, the activation file, `cuttlefish-virtuallte-sync` |
| lock file unopenable (user outside the group), not as the sync makes it, or replaced 8 times while being taken | the lock file, the resource, `cuttlefish-virtuallte-sync` |
| instance lock records another activation (changed since the last sync) | the activation file, the lock file, `cuttlefish-virtuallte-sync` |
| lock held | the resource, the lock file, the activation file, the holder's pid |
| lock held by `cuttlefish-virtuallte-sync` for more than 2 s | the lock file, the resource, the sync's pid, "wait for it" |
| the other program of the instance runs with another activation | both SHA-256, the other program's pid |
| `execve` failed | the path and the reason |

## Validating all activation files (management CLI)

`ValidateActivations(const Host&)` (`src/dispatch/activation.h`) checks
every `instance-<N>.conf` together and returns one message per problem:

- a file that does not load (as above), or whose name has a malformed
  number (`instance-01.conf`: such a file is never read by a dispatcher);
- a `user` that does not exist or lacks the group `cuttlefish-virtuallte`;
- two files naming the same MBIM device (by path as written, and by device
  number when it resolves), the same sound card (by card id when it exists,
  by the card as written otherwise) or the same audio socket (by canonical
  path).

`cuttlefish-virtuallte-sync` runs it first and changes nothing when it
reports anything. At run time the locks catch two instances of the same
value as written; the validator, at sync time, the other names of one
device ("What the locks do not see").

## Build

- C++20, our code only, linked with `-static-libstdc++ -static-libgcc`;
  glibc stays dynamic. `dispatch_release_test` checks that the release
  dispatchers and sync tool need nothing but `libc.so.6`, `libm.so.6` and
  the dynamic loader. No GLib, libmbim, jsoncpp, fmt or Abseil: the JSON reader
  (`src/dispatch/json.cpp`) and SHA-256 (`src/dispatch/sha256.cpp`) are
  ours.
- The package build strips the three binaries and the farm generator; it
  must then run the same check on the files it ships, without a test build:
  `cmake -DMODEM=<file> -DWEBRTC=<file> -DSYNC=<file> -DFARM=<file> -P
  cmake/check-release-dispatchers.cmake` (`TEST_BINARY`, the self-check,
  is optional).
- Native mode reads the environment and `farm.json`, compares the farm's
  version and name with its own and with its directory, resolves
  `argv[0]`'s directory, `official_root`, the official binary and
  `/proc/self/exe`, compares the official binary's `stat` (the one the
  executable check makes) with the farm's record, resolves the two farm
  entries and the two dispatchers and `lstat`s the marker, checks that
  `<official_root>/.cfvl/farm.json` does not exist and
  `/etc/cuttlefish-virtuallte` (both `lstat`), tries to open the activation
  file, opens and share-locks the farm's in-use file (one `open`, one
  `flock`, one `fstat`, one `lstat`), and executes; it writes nothing and
  prints nothing.
  Activated mode also hashes the four official binaries (about 190 MB/s on
  the arm64 build host: some 0.3 s for 60 MB of official binaries) and
  reads the instance configuration. No network, and no waiting but the 2 s
  before an error exit.
- CMake targets: `cfvl_dispatch` (library), `dispatch-modem`,
  `dispatch-webrtc` and `dispatch-sync` (files `dispatch/modem_simulator`,
  `dispatch/webRTC` and `dispatch/cuttlefish-virtuallte-sync` in the build
  tree; the same link rules), `compat-manifest` (`compat/manifest.json`).

## Tests

`dispatch_unit_test` and `dispatch_locks_test` (in process) and
`dispatch_exec_test` (the dispatcher binaries, started as run_cvd starts
them) run unprivileged in the build containers; there the owners root has
on a host (lock directory, lock files, run directory) are the test's own
user and group. `dispatch_root_test` (ctest label `root`) runs as root, in
the second pass of `scripts/test.sh`: the sync makes `root`-owned lock files
with real `chown`, a child that drops to an unprivileged uid in the group
locks them but cannot remove, rename, create or write one, a child outside
the group cannot open them, and the sync tool refuses any uid but 0. The exec tests use a fake farm (its
`farm.json` made by `testing::FarmJsonFor`, with the fake official binaries'
stamps), copies of `dispatch_fake_program`
as the official binaries and ours (a compiled program that dumps its
executable, argv, environment and descriptors: a script would have its
`argv[0]` replaced by the kernel and descriptors of the shell), and a fake
`/etc`, `/run`, `/dev` (links to `/dev/null` and `/dev/zero`), `/proc/asound`
and prefix under a temporary directory.

Those paths, the required owners, the group id and the user name come from
`CFVL_TEST_*` variables, read only by the **test builds** of the dispatchers
(`test-dispatch-modem`, `test-dispatch-webrtc`, `test-dispatch-sync`,
compiled with `CFVL_DISPATCH_TEST_SEAMS`, `src/dispatch/test_host.h`). The
release dispatchers and sync tool contain no code that reads them:
`dispatch_release_test` checks that their files contain no `CFVL_TEST_`
string (and that the test build does).
