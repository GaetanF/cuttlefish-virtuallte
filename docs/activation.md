# Dispatchers and activation

`run_cvd` starts `<farm>/bin/modem_simulator` and `<farm>/bin/webRTC`, which are
links to the dispatchers. For the instance it is started for, a dispatcher:

- executes the **official** program if there is no activation file;
- executes **our** program if there is one and every check passes;
- otherwise prints an error and exits 1. It never falls back to the official
  program.

It uses `execve`, so the program keeps its pid, parent, descriptors and name.
Sources: `src/dispatch/`.

## Activation file

`/etc/cuttlefish-virtuallte/instance-<N>.conf`, written by
`cvd-virtuallte activate`:

```
user=alice
mbim_device=/dev/cuttlefish-virtuallte/deadbeef0001
audio_socket=/run/virtuallte/ue1/audio.sock
sandbox=on
allow_unqualified_host=false
```

| Key | Required | Value |
|---|---|---|
| `user` | yes | the only user allowed to run the instance |
| `mbim_device` | yes | `/dev/cuttlefish-virtuallte/<serial>` |
| `audio_socket` | one of the two | absolute path of VirtualLTE's audio socket, at most 107 bytes. Its directory belongs to root or `user`, is writable by no one else and has no symbolic link in its path |
| `audio_device` | one of the two | `hw:` or `plughw:` and one sound card. The CLI only accepts a card id: `hw:CARD=<id>[,DEV=<n>]` |
| `sandbox` | no | `on` (default) or `off` |
| `allow_unqualified_host` | no | `true` or `false` (default), see [compatibility.md](compatibility.md) |

One `key=value` per line, without spaces around `=`. Comments start with `#` and
take a whole line. The file must belong to root and be writable by no one else.
Unknown, repeated or empty keys are errors.

Activation depends on the instance number only, whatever the group's name.

## The farm

A dispatcher finds its farm from `argv[0]` and reads `.cfvl/farm.json` in it,
even for an official program: the path of that program is recorded there. It
refuses a farm made by another version of the add-on or for other official
binaries, a farm that was moved, or one whose links no longer lead to the
dispatchers. See [farm.md](farm.md).

## Checks

For an activated instance, in this order:

1. the farm, then the activation file;
2. the user and its membership of `cuttlefish-virtuallte`;
3. the Cuttlefish version, the program's arguments and the instance
   configuration ([compatibility.md](compatibility.md)). Audio must be enabled,
   with exactly one simulated modem;
4. the device: the modem is a character device; the sound card, if used, is on
   the same USB device; the audio socket's directory is safe. The socket itself
   may appear later;
5. the official binaries, against the list of qualified hosts;
6. the runtime directory, then the locks.

Errors go to the launcher's log as `ERROR: <what>. Fix: <how>`. A dispatcher
waits 2 s before exiting on an error, so that `--restart_subprocesses` does not
loop at full speed.

## Environment

The program gets the environment it was started with, except these variables,
which the dispatcher always sets or removes:

| Program | Variable | When |
|---|---|---|
| modem | `MODEM_MBIM_DEVICE` | always; the resolved device path |
| modem | `CFVL_MODEM_SANDBOX=off` | `sandbox=off` |
| webRTC | `MODEM_AUDIO_SOCKET` | `audio_socket` |
| webRTC | `MODEM_AUDIO_DEVICE` | `audio_device` |
| both | `MODEM_CALL_AUDIO_STATE_SOCKET` | `audio_device`; see [call-audio-state.md](call-audio-state.md) |

## Runtime directory

| Path | Owner and mode | Created by |
|---|---|---|
| `/run/cuttlefish-virtuallte/` | `root:cuttlefish-virtuallte` 1770 | tmpfiles.d |
| `/run/cuttlefish-virtuallte/locks/` | `root:root` 0755 | tmpfiles.d |
| `/run/cuttlefish-virtuallte/instance-<N>/` | the instance's user, 0700 | the first dispatcher |

The instance directory holds the call audio state socket and a record of the
activation each program was started with.

## Locks

Exclusive `flock` locks prevent two instances from sharing a number, a modem or
an audio device:

| Program | Lock files |
|---|---|
| modem | `instance-<N>.modem`, `mbim-<device>` |
| webRTC | `instance-<N>.webrtc`, `audio-socket-<path>` or `audio-alsa-<card>` |

- **Only root creates lock files**, with `cuttlefish-virtuallte-sync`. The sync
  runs at boot, at installation and after each change made by the CLI. Users in
  the group can lock the files but not create, replace or delete them.
- The instance lock files contain the SHA-256 of the activation file. A
  dispatcher refuses an activation that changed since the last sync.
- The program inherits the locked descriptor and holds the lock until it exits,
  even if it crashes.

The sync validates all activation files together, then updates the lock files.
It changes nothing if a file is invalid (status 1) or if a running instance
would be affected (status 2). `cuttlefish-virtuallte-sync(8)` lists the
statuses.

### One device, one name

Locks are keyed by the name written in the activation file. The sync therefore
also compares the real devices behind the names. Run it again if a link is
changed by hand. The udev rule runs it when a modem appears.

A member of the group can hold a lock on purpose and keep an instance from
starting; the error names the process. The locks prevent mistakes, not hostile
members of the group.

## Changing an activation

**Only while the instance is stopped.** The two dispatchers read the activation
separately: a change between their starts would run one program of each kind.
The CLI checks this, and the sync refuses to apply a change to a running
instance.

### When an instance counts as running

For `activate` and `deactivate`, instance N runs if any process has
`CUTTLEFISH_INSTANCE=N` in its environment, or if one of its lock files is held.
A process that cannot be inspected counts as running. A stopped group is not
running, even if `cvd` still reserves its number.

`/var/tmp/cvd` is writable by every user, so the CLI, as root, never follows
links there and reads files as `nobody`.

## Build

The dispatchers, the sync, the farm tool and the CLI are C++20 programs that
need only glibc. `cmake/check-release-dispatchers.cmake` checks the release
binaries: no other library, and no test hook.

## Tests

`dispatch_unit_test`, `dispatch_locks_test` and `dispatch_exec_test` run as a
user; `dispatch_root_test` needs root. The test builds of the programs
(`test-dispatch-*`) read `CFVL_TEST_*` variables to replace `/etc`, `/run`,
`/dev` and `/proc` with temporary directories. Release builds do not contain
that code.
