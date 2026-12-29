# The farm: private host tools for VirtualLTE groups

A VirtualLTE cvd group is created with `cvd create --host_path=<farm>`. The
farm is a private host-tools directory:

- it mirrors the host package that `cvd fetch` downloaded with the images,
  as cvd itself would see it after its own substitution;
- its `bin/modem_simulator` and `bin/webRTC` lead to our dispatchers
  ([activation.md](activation.md)).

The official packages (`cuttlefish-base`, `cuttlefish-user`) and the fetched
host package are not modified. Native groups keep their own host path.

Sources: `src/farm/` (generator and gc), `src/dispatch/farm.{h,cpp}` (what a
dispatcher reads and checks).

## Where farms are, and whose they are

```
${XDG_DATA_HOME:-$HOME/.local/share}/cuttlefish-virtuallte/farms/<fingerprint>/
```

The name is the farm's fingerprint when it is made. It is also the path
its group was created with (`cvd create --host_path`), which cvd keeps in
the group: a farm refreshed in place keeps it ("Refresh").

A relative `XDG_DATA_HOME` is ignored, as the XDG specification says. When
`HOME` is not set either, the user's home directory from the password
database is used.

A farm belongs to the user who runs cvd. On v1.57.15, `cvd start` replaces
`<host path>/bin/cvdalloc` at every start: it makes a temporary link in
`bin/` and renames it over the old one (`substitute.cc:61-93, 197-200`), so
the user running cvd must be able to write the farm's `bin/`. A root-owned
farm would make `cvd start` fail. v1.59.3 skips a link that is already
right, but the farm keeps the same rule.

Modes:

| Path | Mode |
|---|---|
| `cuttlefish-virtuallte/`, `farms/` | `0700`, the user's, not a link (checked) |
| the farm, every directory in it, `.cfvl/` | `0500` |
| `bin/` | `0700`: cvd must replace `bin/cvdalloc` |
| `.cfvl/farm.json`, `.cfvl/inuse`, `.cfvl/inputs` | `0400` |
| everything else | links |

A farm only needs `bin/` to be writable, so every other directory is
`0500`. This removes every write path
but `bin/` (see "Writes through the farm").

## The command: `cuttlefish-virtuallte-farm`

A user tool. It refuses to run as root, whatever it is asked: a farm is
private to the user who runs cvd.

```
cuttlefish-virtuallte-farm create --host-package <dir>   # prints the farm's path
cuttlefish-virtuallte-farm verify <farm>                 # checks a farm as a group would run from it now
cuttlefish-virtuallte-farm refresh <farm>                # refreshes a stopped group's farm in place
cuttlefish-virtuallte-farm gc                            # removes unused farms
cuttlefish-virtuallte-farm farms-dir                     # prints the farms directory
cuttlefish-virtuallte-farm detect-native <instance> [--farm <farm>]   # an activated instance running native?
```

- `create` prints exactly one line, the farm's absolute path, which is the
  `--host_path` to give `cvd create`. Errors go to stderr as
  `cuttlefish-virtuallte-farm: ERROR: <what>. Fix: <how>`.
- `verify` prints `<farm>: verified`, or the first difference as an error
  (see "Relinked dispatchers").
- `refresh` prints `<farm>: refreshed` or `<farm>: already current` (see
  "Refresh"). It checks only that no program holds the farm: users run
  `cvd-virtuallte refresh`, which first checks that the whole group is
  stopped.
- `gc` prints one line per farm it saw: `removed <name>` or
  `kept <name>: <why>`.
- `detect-native` prints what it found; when the instance is activated but
  runs native, it prints that as an error and exits 4 (see "Relinked
  dispatchers").
- Exit status:

| Status | Meaning |
|---|---|
| 0 | done; the farm verified; nothing native detected |
| 1 | error; the farm is not as it was made, or no longer matches its inputs |
| 3 | `gc` did nothing, because a farm is being created (see "Garbage collection") |
| 4 | `detect-native`: the activated instance runs native |
| 64 | usage (`EX_USAGE`, as `cvd-virtuallte` and the sync) |

`<dir>` is the directory `cvd fetch` put the host tools in. It may already
contain the links `cvd fetch`'s own substitution made: the farm's result is
the same. The tool refuses these as a host package:

- a farm (a directory with `.cfvl/farm.json`);
- anything in the farms directory;
- a directory that has a `.cfvl`.

The release binary needs only glibc, and `dispatch_release_test` checks this
(`-DFARM=`). The package installs it.

## What a farm contains

The generator reproduces v1.57.15 `HostPackageSubstitution()`
(`cvd/fetch/substitute.cc:193-225`), which `cvd start` runs on the host path
before every start and `cvd fetch` runs after it extracts the package. The
first two steps below follow that function. The last two are the farm's own
changes.

1. **The host package as it is.** Its directories are real directories of
   the farm. Every other entry (file, link, dangling link) becomes a link to
   `<host package>/<path>`, which therefore resolves as it does in the host
   package. A host package can contain no other file type (FIFO, device);
   any other type is an error.
2. **cvd's substitution.**
   - Always, `bin/cvdalloc` becomes a link to `<cuttlefish-common>/bin/cvdalloc`
     (`:197-200`).
   - When the host package has `etc/debian_substitution_marker`, the "all"
     substitution applies (`:220-221` → `SubstituteWithFlag({"all"})`,
     `:103-128`). Only the marker's presence counts, as cvd's `FileExists`
     sees it (`stat`, links followed); its content is never read. A marker
     that is a dangling link is no marker, for cvd and for the farm. A
     marker reached through a linked `etc` is refused: the farm would have
     to write through that link.
   - The "all" substitution walks `/usr/lib/cuttlefish-common` the way cvd's
     `WalkDirectory` does: links to directories are followed. Every entry
     that is not a directory becomes a link to `<cuttlefish-common>/<path>`.
     This replaces the host package's entry, or adds one the package lacks;
     missing parent directories are made. A dangling entry is skipped,
     because `Substitute()` skips a missing target.
   - The walk covers all of `cuttlefish-common`, not only `bin/`. That
     includes `etc/`, `lib64/` and the files `cuttlefish-user` installs
     there. cvd does not ask dpkg which package owns a file, and neither
     does the farm.
   - Without the marker, only `bin/cvdalloc` is substituted.

3. **No `etc/debian_substitution_marker`.** Without the marker, `cvd start`
   substitutes nothing but `bin/cvdalloc` in the farm. With it, cvd would
   relink every file at every start, the two dispatchers included.
4. **The dispatchers.** `bin/modem_simulator` links to
   `/usr/lib/cuttlefish-virtuallte/dispatch/modem_simulator`, and
   `bin/webRTC` to `.../dispatch/webRTC`. The package installs our programs under
   `.../bin/`; the farm never links to them directly.

A host package that would make cvd write through one of its links is refused
explicitly. An example is a `lib64` that is a link while `cuttlefish-common`
has `lib64/` files: cvd's `EnsureDirectoryExists` follows the link, and the
farm would have to write outside itself.

A host package with a directory where `cuttlefish-common` has a file is
refused too. On that package, cvd's `rename()` fails.

The development-only paths are not reproduced, and a farm must not be used
with them:

- `cvd start --host_substitutions=…`;
- `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE`.

They relink `bin/modem_simulator` and `bin/webRTC` to cuttlefish-common in
the farm (only `bin/` is writable), and the relink stays: a later plain
`cvd start` substitutes nothing but `bin/cvdalloc`. An activated instance
would then run the official modem. "Relinked dispatchers" says how this is
detected.

### official_root

`farm.json`'s `official_root` gives the directory whose `bin/` holds the
official programs:

- with the marker, `/usr/lib/cuttlefish-common`;
- without it, the host package.

Either way, `<official_root>/bin/{modem_simulator,webRTC,run_cvd,assemble_cvd}`
leads to the very files the farm's entries led to before the dispatchers
took two of them. The generator checks this; a mismatch is an error. Native
dispatch executes `<official_root>/bin/<program>`, and the compatibility
check hashes the four ([compatibility.md](compatibility.md)).

### farm.json

```json
{
  "schema": 1,
  "official_root": "/usr/lib/cuttlefish-common",
  "host_package": "<the host package the farm was made from, canonical>",
  "fingerprint": "<64 hex digits: the fingerprint of its contents>",
  "name": "<64 hex digits: the farm's name, only when not the fingerprint>",
  "virtuallte_version": "<cuttlefish-virtuallte version that made the farm>",
  "cuttlefish_base_version": "<dpkg version of cuttlefish-base>",
  "official_binaries": {
    "modem_simulator": {"path": "<resolved>", "ino": "<n>", "size": <n>, "mtime_ns": <n>},
    "webRTC": {"path": "<resolved>", "ino": "<n>", "size": <n>, "mtime_ns": <n>}
  }
}
```

`virtuallte_version` is the version of this package, cuttlefish-virtuallte
(`CFVL_VERSION`), not that of the `virtuallte` package: VirtualLTE's
version is in no farm. The key keeps this name, so that the format does not
change.

Every key is required but `name`, and an unknown key is refused (also
inside `official_binaries` and in each stamp). `name` is written only by a
refresh, when the farm's name (its first fingerprint) is no longer its
fingerprint; a dispatcher requires the farm's directory to be named
`name`, or `fingerprint` without it (a moved or copied farm is refused).
A cuttlefish-virtuallte older than the refresh refuses a farm with `name`
(unknown key): after a downgrade, a refreshed farm needs a refresh by the
downgraded version, which has none; recreate its group then. `ino` is a decimal string: `ino_t`
is unsigned 64-bit. The stamp has no device number (see "Stale farms").
The dispatcher checks are in [activation.md](activation.md), "The farm".

`.cfvl/inuse` is an empty file. It is what processes lock (see "In use").

`.cfvl/inputs` is the text the fingerprint hashes, one input per line, so
that `verify` can name the input that changed.

## Fingerprint

The farm's name is the SHA-256 of a text that lists:

- the cuttlefish-virtuallte version (`CFVL_VERSION`, which the package build
  sets to the Debian version);
- the cuttlefish-base version (`dpkg-query -W -f='${db:Status-Status} ${Version}' cuttlefish-base`;
  cuttlefish-base not installed, or a version outside the Cuttlefish line of
  `compat/manifest.json`, is an error: [compatibility.md](compatibility.md),
  "The Cuttlefish line");
- the canonical paths of `cuttlefish-common`, of the host package and of
  `official_root`, and whether the marker is present;
- the SHA-256 of the two dispatchers and of our two programs;
- the stamps of the official `modem_simulator` and `webRTC`: resolved path,
  inode, size and mtime;
- the SHA-256 of every official file the farm links into `cuttlefish-common`;
- the host package's manifest:
  - every path with its type;
  - for files, the size and SHA-256;
  - for links, the target as written, plus the size and SHA-256 of the file
    the link leads to, or `dir`, `dangling` or `special`;
- every farm entry, with its link target.

Any change to any of these gives another farm. That includes a reinstall of
the same cuttlefish-base version: dpkg gives every file a new inode, so the
stamps change. Without the stamps in the fingerprint, the generator would
reuse a farm whose stamps no longer match, and the dispatchers would refuse
it forever.

Each file is hashed once per run, keyed by its canonical path. The cost is
one read of `cuttlefish-common` and of the whole host package per `create`
and per `verify`: about 190 MB/s with our SHA-256 on the arm64 build host.
A single-build `cvd fetch` puts the host tools and the images in the same
directory (v1.57.15 `host_tools_target.cc:26-29`); given that directory, the
farm hashes and links every image too, several GB. Give the directory the
host package alone went to (see the contract, and
[operations.md](operations.md), "Fetching").

What `cvd fetch` writes there besides the host package is left out of the
farm and of its fingerprint, at the top level only (`kFetchOutputs`,
`src/farm/generator.h`): `fetcher_config.json`, `fetch.log`, `otatools/`,
`test_suites/`, `chromeos/` and `cvd-host_package.tar.gz`. cvd reads none
of them from `--host_path` (assemble_cvd looks for `fetcher_config.json` in
the system image directory), and they may change or go without making the
farm stale.

## Creation

`create`:

1. makes the farms directory if needed, and checks it;
2. holds `farms/.lock` shared;
3. plans the farm and computes its fingerprint;
4. then, depending on what is at `farms/<fingerprint>`:

| State | Action |
|---|---|
| **Missing** | Build the whole farm in `farms/.tmp-<fp>-<pid>-<random>`: entries, `farm.json`, `inuse`, `inputs`, then the modes, then `syncfs`. Then `rename()` it to `farms/<fp>`. A concurrent `create` that lost the race removes its copy and verifies the winner's. |
| **Present** | Verify it entry by entry: type, link target, mode, owner, and `farm.json` and `inputs` byte for byte. Same: reuse it, untouched. |
| **Present, but different** | Remake it only if no cvd group uses it and no program holds it (`LOCK_EX\|LOCK_NB` on its `inuse`). Build a new copy, rename the old one to `.trash-…`, rename the new one in, then remove the old one. Otherwise: an error naming the difference and who uses the farm. |

Verification tolerates what `cvd start` does to a farm: `bin/cvdalloc`
replaced by a new link with the same target, and `bin/cvdalloc.tmp_*` links
that an interrupted start left behind.

**The generator never changes a farm in place.** The only change any
program makes to a farm is cvd's `bin/cvdalloc` replacement, always with
the same target.

## Refresh

After an upgrade of cuttlefish-virtuallte or cuttlefish-base, a group's
farm no longer matches the installed programs (see "Stale farms"). A
**stopped** group's farm is refreshed in place, and the group keeps its
data: `cvd-virtuallte refresh <N>`, or `cvd-virtuallte start`, `restart`
or `powerwash`, which refresh the farm of a stopped group first. A
running group with a stale farm is refused by all of them, never stopped
([operations.md](operations.md)). Before the farm changes, the CLI checks
the activation and the sound card (`start`, `restart`, `powerwash`); then
the steps below check the plan, the exchange and the in-use lock. The
start's own checks (the dispatchers' qualified-host check, the webRTC
dispatcher's pairing and socket directory, cvd's) run only at `cvd start`,
after the refresh: a refusal there leaves the group stopped on its
refreshed, current farm.

**Why in place.** cvd records the farm's path in the group
(`artifacts/host_tools`, a link to the `--host_path` of `cvd create`) and
offers no way to change it. So the farm keeps its path, and farm.json
records the name next to the new fingerprint. New groups still get farms
named after their fingerprint.

**Stopped.** No program of the group may run, or a restarted program
would mix the new binaries with the old ones still running. The CLI
requires all of:

- `cvd fleet` shows every instance of the group `Stopped`;
- no process of this user has `CUTTLEFISH_INSTANCE=<N>` (run_cvd, the
  modem, webRTC, crosvm, a start in flight), and no instance lock of N is
  held. A process of this user whose environment cannot be read (a
  non-dumpable one) counts as running (fail closed) when it could be a
  program of the group: its name (`comm`, or argv[0]'s last component) is
  that of an entry of the farm's `bin/`, `cvd` or a watched program, or its
  argv[0] is under the farm, the installation or cuttlefish-common, or
  neither can be read. Any other (sshd's session process, ssh-agent,
  gpg-agent, a `sudo`) is only noted: the in-use lock below still guards
  the programs the dispatchers started. Other users' processes cannot be
  read by a user and cannot be in this user's group: they are not counted;
- the farm's in-use file locks exclusively (`LOCK_EX|LOCK_NB`, retried
  every 100 ms for up to 3 s, for programs of a group just stopped that are
  still exiting): no dispatcher-started program holds it.
  `cuttlefish-virtuallte-farm refresh` checks this one itself, and holds
  the lock to the end.

**Steps** (`RefreshFarm`, `src/farm/generator.cpp`), under `farms/.lock`
shared (gc excluded):

1. read the farm's `farm.json` for its host package, and plan the farm
   again from it with the installed versions, as `create` does. A
   cuttlefish-base outside the Cuttlefish line is refused, as by `create`
   ([compatibility.md](compatibility.md));
2. if the farm already is that plan (with its name): nothing to do;
3. exchange two empty directories `farms/.probe-<name>-…` with
   `renameat2(RENAME_EXCHANGE)` and remove them: a file system that cannot
   exchange is refused here, before anything changes;
4. lock the in-use file exclusively (waiting up to 3 s), or refuse;
5. build the new farm in `farms/.tmp-<name>-…`, with the usual modes
   (`0500`, `bin/` `0700`, no substitution marker);
6. exchange it with the farm in one `renameat2(RENAME_EXCHANGE)`;
7. rename the old copy to `.trash-…` and remove it.

Steps 1 to 4 change nothing: every refusal leaves the farm as it was. A
crash before step 6 leaves the old farm as it was; after it, the new
farm. Either is complete; the leftover copy (`.tmp-*`, `.trash-*` or
`.probe-*`) is removed by the next gc. A file system that cannot exchange
two directories (`EINVAL`: NFS, some FUSE file systems) is found at step
3; the refresh is never done in pieces. The tests
interrupt a refresh at both points (`CFVL_TEST_REFRESH_CRASH_AT`, test
builds only).

**Never in a dispatcher.** A dispatcher runs as the user, at every
program start, and must stay simple: on a stale farm it refuses, and its
error tells to stop the group and run `cvd-virtuallte refresh` (or
`start`). A raw `cvd start` of a stopped group with a stale farm therefore
fails explicitly until the farm is refreshed.

**What is not qualified.** A real KVM boot of a group across an upgrade
and refresh has not been run; the tests use stand-ins for the device.

## In use

Every dispatcher, native or activated, does the following before its
`execve`:

- it opens `<farm>/.cfvl/inuse` `O_RDONLY|O_NOFOLLOW`, **without**
  `O_CLOEXEC`;
- it takes `flock(LOCK_SH|LOCK_NB)` on it.

The program it executes, whether official or ours, inherits the descriptor
and holds the shared lock until it exits. The kernel releases the lock with
the last descriptor.

Native instances therefore get one more inherited descriptor than run_cvd
gave. This is the only difference from the official binary's start.
Neither modem_simulator nor webRTC closes inherited descriptors.

When gc or a refresh holds the file exclusively, the dispatcher fails at
once: `the farm <path> is being removed by cuttlefish-virtuallte-farm gc, or
refreshed`. It never waits. A farm without `inuse` is an error. After the
`flock`, the dispatcher checks that the descriptor is still the file at that
path, with a link count above 0: gc may have removed the farm between the
`open` and the `flock`, or a refresh exchanged it, and a lock on a deleted
or exchanged file holds nothing.

## Garbage collection

`cuttlefish-virtuallte-farm gc` runs as the farm's user:

1. Take `farms/.lock` with `LOCK_EX|LOCK_NB`. If a `create` holds it, the
   command does nothing and exits 3.
2. List the farms the user's cvd groups use. Each group made by
   `cvd create` has `<cvd dir>/<uid>/<group base>/artifacts/host_tools`
   (v1.57.15 `local_instance_group.cpp:64-66`). This is a link to the
   `--host_path` (`instance_manager.cpp:67-90`) and stays until
   `cvd rm`/`cvd reset` removes the group directory.
   - The cvd dirs are `/var/tmp/cvd` and `/tmp/cvd` (`cvd/utils/common.cpp:43-44`).
   - `cvd fleet` exists in v1.57.15, but its JSON gives no host path
     (`local_instance_group.cpp:226-239`), so gc reads the links instead.
   - A link that dangles uses nothing.
   - Any other error, such as an unreadable directory, aborts gc before it
     removes anything (fail closed).
3. For each entry of the farms directory, without following links:
   - `.lock`: left alone;
   - `.tmp-*`, `.trash-*`: leftovers of an interrupted `create` or gc,
     removed (no `create` runs, because gc holds the lock);
   - a fingerprint name that is a directory:
     - kept when a group's link leads to it;
     - otherwise, gc takes `LOCK_EX|LOCK_NB` on its `.cfvl/inuse`, opened
       with `O_NOFOLLOW` at every step. If it cannot, the farm is kept (`a
       running program holds it`). A farm without `inuse` cannot be held by
       a dispatcher;
     - otherwise, gc renames the farm to `.trash-<fp>-<pid>-<random>` and
       removes it while holding the lock;
   - anything else (a link named like a farm, other names): kept, reported.

Removal works by descriptor (`openat`/`unlinkat` with `O_NOFOLLOW` and
`AT_SYMLINK_NOFOLLOW`):

- a link is unlinked; its target is never opened;
- a directory is opened only if it is still the one that was `lstat`ed;
- a directory on another file system is never entered;
- an entry the user does not own is left alone;
- the read-only directories are made writable (`fchmod`) only once they are
  open.

A farm whose links all dangle (host package deleted, cuttlefish-base
removed) is removed like any other.

**Why both checks.** The lock covers only the lifetime of the modem and
webRTC processes. It does not cover:

- a stopped group;
- a group between `cvd start` and the modem's start (assemble_cvd takes
  seconds);
- an instance with the modem simulator disabled.

The group links cover those cases. Without them, the lock alone would not be
enough.

**Race with group creation.** A farm that has just been created or reused
is linked by no group until `cvd create` has made the group directory. The
management CLI (`cvd-virtuallte`, [operations.md](operations.md)) therefore holds `farms/.lock` **shared** from before
`cuttlefish-virtuallte-farm create` until `cvd create` returns. In the
meantime gc exits 3 and removes nothing. See "Contract for the CLI and the
package".

**Where gc looks.** The farms directory follows `XDG_DATA_HOME`/`HOME` at
each call: a gc run with another environment (a timer without the user's
`XDG_DATA_HOME`) scans another directory. It removes nothing it should not,
but the farms of the first stay until a gc runs with the same environment.
On NFS, `flock(LOCK_EX)` on the read-only in-use file fails with `EBADF`
(NFS emulates `flock` with POSIX locks); gc keeps every farm there and says
why, and `create` never remakes one.

Groups made by root (`/var/tmp/cvd/0`) on a user's farm are not supported:
gc, running as the user, does not see them.

**What gc depends on.** The layout `<cvd dir>/<uid>/<base>/artifacts/host_tools`
is internal to cvd 1.57.15. If a later cvd moves it, gc sees no group, and
only the lock protects running instances. Any work on a newer cvd must
re-check this.

## Stale farms (dispatch-time check)

A farm links official files by path. When the official files change, a
running group goes on with the binaries it started with. But the farm would
make a restarted or newly started program mix versions. Every dispatcher, in
both modes, checks before it runs anything:

1. **`virtuallte_version` equals its own version, and the farm is named
   after its fingerprint** (a moved or copied farm is refused).
   - Otherwise: `the farm <path> was made by cuttlefish-virtuallte A, but B is installed: farm built for another cuttlefish-virtuallte. Fix: …` (the remedy below).
   - The farm's links lead to the installed dispatcher, so after an upgrade
     an old farm runs the new dispatcher, and this check catches it.
   - This is a string comparison; it costs nothing.
2. **The official program's stamp equals `farm.json`'s.** The dispatcher
   already calls `realpath` and `stat` on `<official_root>/bin/<program>`
   to check that it is an executable regular file. It now also compares
   the resolved path, inode, size and mtime with the recorded stamp.
   - Otherwise: `farm built for another cuttlefish-base; stop the whole
     group and refresh its farm (cvd-virtuallte refresh): the official <program>
     (<path>) is now <stamp>, but the farm <farm> was made for <stamp>.
     Fix: …` (the remedy below).
   - Each dispatcher compares the program it stands for: the modem
     dispatcher `modem_simulator`, the webRTC one `webRTC`.
3. **The farm still runs the dispatchers** (see "Relinked dispatchers").
4. **The farm can be held** (see "In use").

The remedy every one of these errors gives: `Fix: stop the whole group
(cvd-virtuallte stop <N>, or cvd --group_name=<group> stop), then run
cvd-virtuallte refresh <N>, which rebuilds its farm in place
(cvd-virtuallte start <N> also refreshes a farm made for other versions);
the group keeps its data` (see "Refresh"). In fact `start` rebuilds a
stopped group's farm that fails verification for any reason (other
versions, or an entry of it changed by hand) but one: a farm whose
dispatcher entries were relinked is reported, and only an explicit
`refresh` repairs it. The dispatcher never refreshes a farm
itself.

**No device number in the stamp.** `st_dev` is not stable on every host:
btrfs subvolumes get anonymous device numbers at mount, device-mapper
minors follow activation order, and an overlay in a new container has a new
one. With it, a reboot could make every farm stale with no package change,
and recreating a group loses its data. The inode, size, mtime and resolved
path are enough to see dpkg's rename: the new file's inode is allocated
while the old file still exists, so it differs, and the path names the
file system.

**Waiting before exit.** Every dispatcher error waits 2 s before the exit
status 1. run_cvd with `--restart_subprocesses` restarts a failed program
at once and forever; the wait bounds that loop to one failed start every
two seconds, with the explicit error each time. A successful dispatch never
waits.

### Cost in native mode

This adds no extra `stat` and no hashing:

- the stamp comes from the `stat` the executable check already made;
- the version and the farm's name are string comparisons;
- the dispatcher links take two `realpath` of the farm's entries, two of the
  dispatchers, and one `lstat` (the marker);
- the in-use lock adds one `open`, one `flock`, one `fstat` and one `lstat`;
- `farm.json` is a little larger (about 750 bytes, read once as before).

### Why the stat check suffices for staleness

One could compare the cuttlefish-base version instead. Reading
the installed version means parsing `/var/lib/dpkg/status`, several
megabytes, or running `dpkg-query`, at every start of every program. That
is not cheap.

It is also not needed:

- dpkg installs every file of a package by unpacking `<file>.dpkg-new` and
  renaming it over the old one. Any install, upgrade, downgrade or reinstall
  of cuttlefish-base therefore gives `modem_simulator` and `webRTC` new
  inodes.
- The integration test shows this with the real packages: `apt-get install
  --reinstall cuttlefish-base` changed the inode, and the dispatcher then
  refused the farm.
- When `official_root` is a fetched host package (no marker), the stamps
  follow that package's files in the same way: a new extraction writes new
  files.

The version is still recorded in `farm.json` (informative) and is part of the
fingerprint.

The dispatchers do run `dpkg-query` for an activated instance, once per
program start, for another purpose: the installed cuttlefish-base must be
of the Cuttlefish line the package is built for ([compatibility.md](compatibility.md),
"The Cuttlefish line"). A native instance does not pay for it.

What the stamp does not see: an in-place rewrite that keeps the size and
restores the mtime. That needs deliberate tampering by root, and the
qualified-host SHA-256 check still applies to activated instances.

## Upgrades and running instances

| Event | Running group | Any relaunch of the modem or webRTC | New group |
|---|---|---|---|
| **cuttlefish-virtuallte upgraded** (dpkg replaces `/usr/lib/cuttlefish-virtuallte/{dispatch,bin}/*`) | Keeps running. dpkg renames new files over the old ones; running processes keep the old inodes, which stay alive until they exit. The farm is not touched: it is in the user's home, not a dpkg file. The modem and webRTC keep holding the farm. | run_cvd starts `<farm>/bin/<program>` again. The link now leads to the **new** dispatcher, which reads the old `farm.json`: version mismatch, explicit error, exit 1. Once the whole group is stopped, a refresh makes it start again ("Refresh"). | `create` computes a new fingerprint (version and binaries changed) and makes a new farm. |
| **cuttlefish-base upgraded or reinstalled** | Keeps running. Its run_cvd, assemble_cvd and modem are the old inodes. | The dispatcher finds a new inode for the official program: stale-farm error, exit 1. Once stopped, a refresh. | New stamps give a new fingerprint and a new farm. |
| **cvd fetch into the same host directory** | Unaffected, for the same reasons. | Native: stamp error when `official_root` is that directory (no marker). With the marker, the official programs are cuttlefish-common's and are unaffected; the farm's other links follow the new files. | The manifest changes, so a new farm. |

run_cvd relaunches the modem and webRTC:

- on **`cvd restart`** and **`cvd powerwash`** of a running group: run_cvd
  stops every subprocess and re-executes itself (v1.57.15
  `server_loop_impl.cpp:301,323` → `RestartRunCvd`, `execv("/proc/self/exe")`),
  then launches all of them again through the farm;
- with `--restart_subprocesses` (default false, `flags_defaults.h:55`), when
  one exits (`process_monitor.cc:135-138`).

After either upgrade, that relaunch fails on the dispatcher's refusal. The
modem and webRTC are critical (`command_source.h`, `is_critical` true by
default), so run_cvd then stops the whole device: **a `cvd restart` or
`cvd powerwash` after an upgrade takes the running device down.** This holds
for **native instances of a farm group too**: their dispatchers make the
same version and stamp checks. A native group created on its own host path,
without a farm, is not affected.

The refusal is deliberate: a relaunched program would otherwise mix the new
binaries with the old group, inside a running group. What prevents the
surprise is the management CLI: it verifies the farm before every
`start`, `restart` and `powerwash` it issues. On a stale farm, all three
refuse a running group (they never stop it); for a stopped group they
refresh its farm and start it (powerwash then powerwashes it: cvd's
powerwash needs the running launcher). A `cvd restart` run outside the CLI is not covered: it fails
on the dispatcher's refusal, as above.

The group keeps its data: its disks are cvd's, in the group directory,
and a refresh changes only the farm.

## Relinked dispatchers

cvd's development-only substitutions (`cvd start --host_substitutions=…`,
`LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE`) relink entries of the farm's
`bin/` to cuttlefish-common: one `symlink` and one `rename` each, which
`bin/`'s mode allows. The integration test reproduces both with the real
cvd. A relinked `bin/modem_simulator` or `bin/webRTC` makes run_cvd start
the official program directly: no dispatcher runs, so nothing refuses, and
an activated instance runs native. The relink persists across later
starts, and every group on that farm shares it. Three checks find it.

1. **The dispatcher left** (`CheckFarmLinks`, `src/dispatch/farm.h`).
   Every dispatcher, native or activated, after the stale-farm checks:
   - it was started as `<farm>/bin/<its program>` (its `argv[0]`'s name);
   - `<farm>/bin/modem_simulator` and `<farm>/bin/webRTC` both resolve to
     `<prefix>/dispatch/<name>`, itself included;
   - `<farm>/etc/debian_substitution_marker` does not exist.

   Otherwise: `<farm>/bin/<name> leads to <target>, not to <dispatcher>: the
   farm no longer runs the cuttlefish-virtuallte dispatchers, … cvd relinks
   the files of its host path to cuttlefish-common when it is started with
   --host_substitutions or with LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE set,
   which a VirtualLTE group must never use. Fix: …` (the remedy of "Stale
   farms"). The instance fails to start instead of running half native. This
   catches a relink of one entry, which is what `--host_substitutions=bin/x`
   and a local marker naming one file do. `--host_substitutions=all` fails
   on the first `0500` directory it meets (`EACCES`), after relinking what
   `readdir` gave it before, so it may relink one, both or neither.
2. **`cuttlefish-virtuallte-farm verify <farm>`** (`VerifyExistingFarm`,
   `src/farm/generator.h`). It reads only, and checks in order:
   - the version and the name (as the dispatcher);
   - both official stamps (as the dispatcher);
   - both dispatcher entries and the marker (as above);
   - the host package and cuttlefish-common, planned again from
     `farm.json`'s `host_package`: the fingerprint must be the same, or the
     error names the first input that changed (from `.cfvl/inputs`);
   - every entry, type, target, mode and owner as made (the
     `bin/cvdalloc` replacement tolerated).

   It catches every relink, both entries included, before anything starts.
   The management CLI runs it before and after every `cvd start`, `restart`
   and `powerwash` it issues. It costs one `create`'s hashing.
3. **The run-time detector** (`DetectNativeUnderActivation`,
   `src/dispatch/native_detect.h`; `cuttlefish-virtuallte-farm
   detect-native <N> [--farm <farm>]`). For instance N, without side
   effects:
   - whether `/etc/cuttlefish-virtuallte/instance-<N>.conf` exists;
   - every process whose `/proc/<pid>/exe` is named `run_cvd`,
     `modem_simulator` or `webRTC` and whose environment has
     `CUTTLEFISH_INSTANCE=<N>` (1 when unset, as upstream). Each is
     classified by its executable:

     | Executable | Kind | Native? |
     |---|---|---|
     | `<official root>/bin/<program>` | official | yes, when the instance is activated |
     | `<prefix>/dispatch/<program>` | a dispatcher in flight: before its `execve`, or in its 2 s error delay | no: "starting or failing" |
     | `<prefix>/bin/<program>` | ours | no |
     | any other file of that name | unknown origin | no, reported |
     | `run_cvd` | the group | no |

     The official root is the farm's `official_root` (`--farm`), else
     `/usr/lib/cuttlefish-common`;
   - processes that are gone, or kernel threads, are skipped. As a user,
     other users' processes are skipped too, and one of this user's whose
     `exe` cannot be read (a non-dumpable one: sshd's session process,
     ssh-agent) is undetermined only when its `comm` or argv[0] names a
     watched program, or neither can be read; as root, any `exe` that
     cannot be read is undetermined. Watched processes whose environment cannot be read (gone
     meanwhile, or another user's under root) are counted as
     **undetermined**: "undetermined (K processes unreadable)" in the
     message, never a reason to report native. A native instance hidden
     there is missed: a false negative only;
   - whether `/run/cuttlefish-virtuallte/locks/instance-<N>.modem` and
     `.webrtc` have a holder in `/proc/locks`, for `status`. It never probes
     them with `flock`: a dispatcher starting at that moment takes them with
     `LOCK_NB` and would fail.

   Activated, and an official `modem_simulator` or `webRTC` of the instance
   runs: "activated but running native", exit 4. Nothing else is: a
   dispatcher still in flight right after `cvd start` does not stop a
   healthy group. This is the only check that catches a relink of both
   entries whatever caused it (a knob, a manual `cvd`, `cvd load`), once the
   programs run. The management CLI runs it in `status` and after `start`,
   and stops the group when it reports native; it shows "starting or
   failing", "unknown origin" and "undetermined" in `status` without
   stopping anything.

## Writes through the farm

Every path on which `cvd`, `cvd_internal_start`, `assemble_cvd`, `run_cvd`,
`cvdalloc` or the official modem and webRTC write under the host path
(v1.57.15). Two methods were used:

- reading the sources: every caller of `HostPackageSubstitution`,
  `DefaultHostArtifactsPath`, `HostBinaryPath`/`HostBinaryDir`,
  `HostUsrSharePath`, `ANDROID_HOST_OUT`/`kAndroidHostOut`, crossed with every
  file-creating or file-modifying call;
- the integration test (below).

| Writer | Write | Into the farm | Outcome |
|---|---|---|---|
| `cvd start` → `HostPackageSubstitution` (`start.cpp:418`) | `bin/cvdalloc`: `symlink(<common>/bin/cvdalloc, bin/cvdalloc.tmp_<pid>_<rand>)` then `rename()` over `bin/cvdalloc` (`substitute.cc:61-93`) | yes, `bin/` | **Replaces the link itself.** `rename` acts on the directory entry; the target is never opened. Same target, which verification tolerates. Exercised. |
| same, the "all" branch | every cuttlefish-common file | no | Not reached: the farm has no marker. Exercised: cvd left every farm entry but `bin/cvdalloc` unchanged. |
| same, `--host_substitutions`, `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE` | the listed files, symlink and rename | `bin/` only (other directories are `0500`) | Development-only. A replaced link is still only the link, and no official file is written. It undoes a dispatcher: see "Relinked dispatchers". Exercised with the real cvd. |
| `EnsureDirectoryExists` in `Substitute` | `mkdir` of missing parents | no | `bin/` exists. With `0500` directories, any `mkdir` elsewhere is refused (`EACCES`). |
| `cvd create` (`instance_manager.cpp:67-90`) | `symlink(--host_path, <group>/artifacts/host_tools)` | no | The link is made in the group directory under `/var/tmp/cvd`, not in the farm. |
| `cvd rm` / `cvd reset` (`RecursivelyRemoveDirectory`, `nftw(FTW_DEPTH\|FTW_PHYS)`) | removes the group directory | no | `FTW_PHYS`: the `host_tools` link is unlinked, not followed. Exercised (`cvd reset -y`): the farm is intact. |
| `cvd create`/`start`: `HostToolTarget` (`host_tool_target.cpp`) | none: existence checks, `--helpxml` runs | no | Read only. |
| `cvd_internal_start` (`start/main.cc`) | logs and links in the instance and `HOME` directories | no | `ANDROID_DATA`/`ANDROID_ROOT` = host path are set only under `__BIONIC__` (`:335-343`), not in the glibc Debian build. |
| `assemble_cvd` (`boot_image_utils.cc`, `vendor_dlkm_utils.cc`, `super_image_mixer.cc`, `data_image.cpp`, …) | images, ramdisks, `combined_target_zip`, … | no | Outputs go to the instance and assembly directories. Host-path files (`etc/*`, `usr/share/*`, `bin/*`) are read or executed only. Exercised up to its image check. |
| `run_cvd` and its launchers | logs, sockets, instance files | no | Instance directories. Host path read only (`etc/automotive`, `usr/share/webrtc/assets`, binaries). Not exercised (needs images and KVM). |
| official `modem_simulator` | nvram, ICC profile copy | no | `nvram_config.cpp`/`sim_service.cpp` write to the instance directory. `etc/modem_simulator/files/*.xml` are read. |
| `cvdalloc` | none | no | Network interfaces only (`cvdalloc.cpp`, `interface.cpp`). Executed through the link, so its file capabilities, which belong to the inode, still apply. They are `cap_net_admin,cap_net_bind_service,cap_net_raw`: no capability that overrides file permissions. |
| `cvd_refresh_groups` | none under the host path | no | Found next to `cvd` (`cli/utils.cpp:90`), not in the farm; `initgroups` and `execv` only. |
| `stop_cvd`/`cvd_internal_stop`, `restart_cvd`, `powerwash_cvd`, `host_bugreport`, `snapshot_util_cvd` | instance and output directories | no | Executed from the farm's `bin/`; they read the host path and write nowhere in it. |
| `build_super_image --path=<host path>` (`super_image_mixer.cc:266-279`) | the mixed super image | no | Writes under the instance's assembly directory; the host path is read. |
| any process, through a farm link, `open(O_WRONLY)`, `truncate`, `chmod` | the official file | via the link | **Refused by permissions:** `/usr/lib/cuttlefish-common/**` is `root:root`, files `0644`/`0755`. Exercised: append, truncate and `chmod` as the user all fail. |
| any process, through a farm link into the host package | the user's fetched file | via the link | Allowed by permissions (the user owns the package), exactly as for a native group on that package. No v1.57.15 writer does it; the integration test checks the package's manifest before and after. |

What guarantees the result:

- **No v1.57.15 writer opens a host-path entry for writing.** The table
  above comes from reading every writer that reaches the host path; every
  `chmod`, `chown` and `MakeFileExecutable` site was classified too, and
  none targets it.
- **For an ordinary user, permissions are a second layer.** The only
  directory the user may write in a farm is `bin/`, and changes there
  replace links, never their targets. Every write that would follow a link
  lands on a root-owned file of `/usr/lib/cuttlefish-common` (all
  `root:root`, none group- or other-writable) and is refused.
- **Root is not held by permissions.** Only the first point protects the
  official files from cvd run as root on a user's farm. That is not
  supported: the generator refuses root, the farm belongs to its user, and
  gc does not see root's groups.

## Integration test

`scripts/farm-integration.sh <bookworm|trixie> <arm64|amd64> [build dir]`
runs a `--rm` container `cfvl-farm-it-<release>-<arch>` from the `debian`
image. It needs the network for apt. Inside the container, the script:

1. installs `cuttlefish-base` and `cuttlefish-user` 1.57.15 from
   `https://us-apt.pkg.dev/projects/android-cuttlefish-artifacts` (suite
   `android-cuttlefish`);
2. installs the release generator and dispatchers from a `scripts/test.sh`
   build tree, and creates a user `farmer` (`cvdnetwork`, `kvm`);
3. builds a synthetic host package as that user: marker, Android stand-ins
   for the binaries, a relative link;
4. runs the checks below. A check passes on the expected outcome only: a
   refused write must fail with `Permission denied` or `Operation not
   permitted`, the native dispatch must print the official modem's
   `--help`, and the group cvd made must exist and link the farm.

As root: the generator refuses to run.

As `farmer`, the farm checks:

- the farm's place, owner and modes;
- no marker;
- the links of the dispatchers, `run_cvd` and `process_sandboxer`;
- `farm.json`;
- that a second `create` reuses the farm.

Parity with the real cvd:

- `cvd create --host_path=<copy of the package>` runs cvd's own
  substitution, then fails for want of images;
- every file of that copy resolves to the same file as the farm's entry,
  except the marker and the two dispatchers;
- the directories and file sets are the same.

The write paths on the farm:

- `cvd create --host_path=<farm>`: cvd replaced `bin/cvdalloc` (new inode,
  same target), then ran `cvd_internal_start` and `assemble_cvd` from the
  farm, up to `CF_EXPECT(!images.empty())`;
- `verify` passes on it;
- the group's `host_tools` links the farm, and gc keeps the farm while the
  group exists;
- `cvd reset -y` leaves the farm intact;
- the farm is otherwise unchanged.

Writes a user could attempt:

- appending to `bin/run_cvd`, truncating an `etc/` XML and `chmod` through
  the farm are all refused;
- creating a file in `etc/` and replacing an entry of `etc/` are refused;
- replacing `bin/run_cvd` replaces only the link;
- `create` then remakes the damaged, unused farm.

Native dispatch: `CUTTLEFISH_INSTANCE=1 <farm>/bin/modem_simulator --help`
executes cuttlefish-base's modem.

Relinked dispatchers, with the real cvd:

- `cvd create --host_path=<farm> --host_substitutions=bin/modem_simulator`
  relinks the farm's modem; the webRTC dispatcher refuses, naming the
  cause, and `verify` fails;
- after `cvd reset`, `create` repairs the farm;
- `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE` naming `bin/webRTC` relinks the
  farm's webRTC; the modem dispatcher refuses, and `verify` fails;
- after the repair, `verify` passes.

A host package without the marker: its farm's `official_root` is the
package, `bin/run_cvd` is the package's, `bin/cvdalloc` cuttlefish-base's,
the dispatchers are linked, and `verify` passes.

The official files:

- the listing of `/usr/lib/cuttlefish-common` (name, type, mode, owner,
  size, inode, mtime, link target, and `getcap`'s file capabilities) is
  identical before and after. `dpkg -V` compares checksums only, not modes,
  owners or capabilities: those come from this listing;
- the host package's manifest is identical;
- `dpkg -V cuttlefish-base cuttlefish-user` prints nothing.

Reinstall:

- `apt-get install --reinstall cuttlefish-base` gives `modem_simulator` a
  new inode;
- the dispatcher refuses with the stale-farm error and the remedy, and
  `verify` reports it;
- `create` makes a new farm;
- gc removes both unused farms and nothing else;
- the final `dpkg -V` prints nothing.

Not exercised: `run_cvd` and the processes it starts, which need real
images and KVM; a second start of a stopped group; a real fetched host
package; trixie and amd64.

## Unit tests

- `farm_test`, unprivileged, runs in process against a fake
  `cuttlefish-common`, host package and installation. It also runs the test
  build of the command (`test-farm-tool`, `CFVL_DISPATCH_TEST_SEAMS`:
  `CFVL_TEST_COMMON_DIR`, `CFVL_TEST_PREFIX`, `CFVL_TEST_CVD_DIRS`,
  `CFVL_TEST_BASE_VERSION`) with the test dispatchers in the farms it makes.
  It covers:
  - parity with a transcription of `substitute.cc`, with and without the
    marker, including a link to a directory and a dangling link in
    cuttlefish-common;
  - the marker's absence, the dispatcher links, `farm.json`, the modes;
  - atomic creation, reuse, six concurrent creations;
  - every fingerprint input;
  - the tolerated `bin/cvdalloc` replacement;
  - a damaged farm remade, or refused while in use or linked by a group;
  - refused host packages, and the farms directory checks;
  - gc: free farm removed, held farm kept, group farm kept, fail-closed
    group listing, busy lock;
  - gc's link safety: a link named like a farm, leftovers that are links, a
    farm with links to an outside directory and a dangling link, a farm
    whose `.cfvl` is a link;
  - gc with dangling links, and leftover removal;
  - the command's output and exit statuses;
  - dispatchers run from a generated farm: the in-use file inherited, gc
    keeping the farm while they run and removing it after;
  - a reinstalled official binary making the farm stale, and a new farm made
    for it;
  - the marker as cvd sees it: a dangling marker link is none, one reached
    through a linked `etc` is refused;
  - `verify`: a started farm passes; a relinked dispatcher, a marker, a
    stale official binary, a changed input (named) and a changed entry
    fail; the command's output and exit statuses;
  - `detect-native` on a fake `/proc`, with and without `--farm`.
- `farm_root_test` (label `root`, second pass) checks that the release and
  test builds refuse root for every command and create nothing.
- `dispatch_unit_test` and `dispatch_exec_test` cover:
  - the stricter `farm.json` and the stamp comparison, through a link too;
  - the version check;
  - `HoldFarm`: shared, not close-on-exec, refused under gc's exclusive
    lock, not following a link;
  - the farm held across exec, native and activated;
  - the stale-farm error for a new inode and for rewritten contents, with
    the remedy for an existing group;
  - a farm not named after its fingerprint;
  - `CheckFarmLinks`: the sibling or its own entry relinked, a marker, a
    wrong `argv[0]`, a missing dispatcher; and, executed, a relinked
    sibling refused in both modes;
  - the 2 s wait before an error exit (shortened by a test seam);
  - `DetectNativeUnderActivation` on a fake `/proc` and `/proc/locks`:
    official programs (from cuttlefish-common and from a farm's
    `official_root`), dispatchers in flight, our programs with and without
    their locks, unknown origin, unreadable environments, other instances,
    the default instance, deleted binaries, a starting group.

## Contract for the CLI and the package

What the management CLI and the package must do.

- **The CLI, creating a VirtualLTE group**, as the instance's user, never root:
  1. open `$(cuttlefish-virtuallte-farm farms-dir)/.lock`, creating it
     `0600` if needed, and take `flock(LOCK_SH)`;
  2. `farm=$(cuttlefish-virtuallte-farm create --host-package <host tools dir>)`;
     exit status 1 is an error to report. The directory is the one the
     host package went to, apart from the images, which `create` would
     hash and link too;
  3. `cvd --group_name=virtuallte_<N> create --nostart --host_path="$farm"
     --product_path=… --instance_nums=<N>`;
  4. release the lock;
  5. start it as below: `cvd --group_name=virtuallte_<N> start
     --enable_audio=true --modem_simulator_count=1 …`, which passes these
     flags on to the launcher.

  `cvd create` accepts `--host_path` and `--start`/`--nostart`
  (`create.cpp:498-514`).
- **The CLI, every `cvd` call** (create, start, restart, powerwash, …):
  `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE` removed from the environment, and
  `--host_substitutions` refused.
- **The CLI, `start`, `restart`, `powerwash` of a VirtualLTE group**: run
  `cuttlefish-virtuallte-farm verify <the group's farm>` first (the farm is
  where the group's `artifacts/host_tools` leads). On failure: a farm
  whose dispatcher entries were relinked is refused as it is; otherwise
  the farm of a stopped group is refreshed ("Refresh") after the
  activation and sound card checks; a running group is refused. After the cvd command
  returns, run `verify` again and `detect-native <N> --farm <farm>` for
  every activated instance of the group; on exit 4, stop the group (`cvd
  stop`) and report; a `verify` failure is reported, without stopping. Exit 0 with "starting or failing",
  "unknown origin" or "undetermined" is not a reason to stop.
- **The CLI, `status`**: `detect-native <N> --farm <farm>` for every
  activated instance of a running group: exit 4 reported as an error with
  its message; otherwise its message as is, which shows dispatchers still
  in flight, programs of unknown origin, undetermined processes and the
  instance locks.
- **The CLI, gc**: run `cuttlefish-virtuallte-farm gc` as the user:
  - after `cvd rm` of a VirtualLTE group;
  - after a refresh interrupted midway (its leftover copy);
  - optionally from a per-user systemd timer (daily).

  Exit status 3 means "try later". gc is safe at any time: it never removes a
  farm a group links to or a program holds.
- **The package**:
  - install `build/farm/cuttlefish-virtuallte-farm` (for example
    `/usr/bin/cuttlefish-virtuallte-farm`), stripped, then run
    `check-release-dispatchers.cmake` with `-DFARM=`;
  - set `-DCFVL_VERSION=<Debian version>`. Farms and dispatchers compare it,
    so every package build must carry its own version;
  - the farm needs `/usr/lib/cuttlefish-virtuallte/dispatch/{modem_simulator,webRTC}`
    and `.../bin/{modem_simulator,webRTC}`. A missing one makes `create`
    fail;
  - postinst/prerm must not touch users' farms (they are in home
    directories). An upgrade leaves them; gc removes them once unused.
