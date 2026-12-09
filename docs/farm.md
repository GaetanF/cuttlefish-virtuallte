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
| `.cfvl/farm.json`, `.cfvl/inuse` | `0400` |
| everything else | links |

The ruling asked for `0700` on the farm. A farm only needs `bin/` to be
writable, so every other directory is `0500`. This removes every write path
but `bin/` (see "Writes through the farm").

## The command: `cuttlefish-virtuallte-farm`

A user tool. It refuses to run as root, whatever it is asked: a farm is
private to the user who runs cvd.

```
cuttlefish-virtuallte-farm create --host-package <dir>   # prints the farm's path
cuttlefish-virtuallte-farm gc                            # removes unused farms
cuttlefish-virtuallte-farm farms-dir                     # prints the farms directory
```

- `create` prints exactly one line, the farm's absolute path, which is the
  `--host_path` to give `cvd create`. Errors go to stderr as
  `cuttlefish-virtuallte-farm: ERROR: <what>. Fix: <how>`.
- `gc` prints one line per farm it saw: `removed <name>` or
  `kept <name>: <why>`.
- Exit status:

| Status | Meaning |
|---|---|
| 0 | done |
| 1 | error |
| 2 | usage |
| 3 | `gc` did nothing, because a farm is being created (see "Garbage collection") |

`<dir>` is the directory `cvd fetch` put the host tools in. It may already
contain the links `cvd fetch`'s own substitution made: the farm's result is
the same. The tool refuses these as a host package:

- a farm (a directory with `.cfvl/farm.json`);
- anything in the farms directory;
- a directory that has a `.cfvl`.

The release binary needs only glibc, and `dispatch_release_test` checks this
(`-DFARM=`). The package installs it (T10).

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
     `:103-128`). Only the marker's presence counts; its content is never
     read.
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

   This is what the ruling's "each host-package file whose `bin/<name>`
   cuttlefish-base also ships" means once checked against `substitute.cc`.
   The farm follows `substitute.cc`.
3. **No `etc/debian_substitution_marker`.** Without the marker, `cvd start`
   substitutes nothing but `bin/cvdalloc` in the farm. With it, cvd would
   relink every file at every start, the two dispatchers included.
4. **The dispatchers.** `bin/modem_simulator` links to
   `/usr/lib/cuttlefish-virtuallte/dispatch/modem_simulator`, and
   `bin/webRTC` to `.../dispatch/webRTC`. T7 installs our programs under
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

They would relink `bin/modem_simulator` and `bin/webRTC` to cuttlefish-common
in the farm (only `bin/` is writable). An activated instance would then
silently run the official modem. The management CLI must unset that
variable and never pass that flag (T9). `create` detects a farm damaged this
way and remakes it when it is unused (see "Creation").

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
  "fingerprint": "<64 hex digits: the farm's name>",
  "virtuallte_version": "<cuttlefish-virtuallte version that made the farm>",
  "cuttlefish_base_version": "<dpkg version of cuttlefish-base>",
  "official_binaries": {
    "modem_simulator": {"path": "<resolved>", "dev": "<n>", "ino": "<n>", "size": <n>, "mtime_ns": <n>},
    "webRTC": {"path": "<resolved>", "dev": "<n>", "ino": "<n>", "size": <n>, "mtime_ns": <n>}
  }
}
```

Every key is required and an unknown key is refused (also inside
`official_binaries` and in each stamp). `dev` and `ino` are decimal strings:
`dev_t` and `ino_t` are unsigned 64-bit. The dispatcher checks are in
[activation.md](activation.md), "The farm".

`.cfvl/inuse` is an empty file. It is what processes lock (see "In use").

## Fingerprint

The farm's name is the SHA-256 of a text that lists:

- the cuttlefish-virtuallte version (`CFVL_VERSION`, which T10 sets to the
  Debian version);
- the cuttlefish-base version (`dpkg-query -W -f='${db:Status-Status} ${Version}' cuttlefish-base`;
  cuttlefish-base not installed is an error);
- the canonical paths of `cuttlefish-common`, of the host package and of
  `official_root`, and whether the marker is present;
- the SHA-256 of the two dispatchers and of our two programs;
- the stamps of the official `modem_simulator` and `webRTC`: resolved path,
  device, inode, size and mtime;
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
one read of `cuttlefish-common` and of the host package per `create`: about
190 MB/s with our SHA-256 on the arm64 build host.

## Creation

`create`:

1. makes the farms directory if needed, and checks it;
2. holds `farms/.lock` shared;
3. plans the farm and computes its fingerprint;
4. then, depending on what is at `farms/<fingerprint>`:

| State | Action |
|---|---|
| **Missing** | Build the whole farm in `farms/.tmp-<fp>-<pid>-<random>`: entries, `farm.json` (fsync'd), `inuse`, then the modes, then `syncfs`. Then `rename()` it to `farms/<fp>`. A concurrent `create` that lost the race removes its copy and verifies the winner's. |
| **Present** | Verify it entry by entry: type, link target, mode, owner, and `farm.json` byte for byte. Same: reuse it, untouched. |
| **Present, but different** | Remake it only if no cvd group uses it and no program holds it (`LOCK_EX\|LOCK_NB` on its `inuse`). Build a new copy, rename the old one to `.trash-…`, rename the new one in, then remove the old one. Otherwise: an error naming the difference and who uses the farm. |

Verification tolerates what `cvd start` does to a farm: `bin/cvdalloc`
replaced by a new link with the same target, and `bin/cvdalloc.tmp_*` links
that an interrupted start left behind.

**The generator never changes a farm in place.** The only change any
program makes to a farm is cvd's `bin/cvdalloc` replacement, always with
the same target.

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
Neither modem_simulator nor webRTC closes inherited descriptors (checked in
T7).

When gc holds the file exclusively, the dispatcher fails at once:
`the farm <path> is being removed by cuttlefish-virtuallte-farm gc`. It never
waits. A farm without `inuse` is an error.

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
management CLI therefore holds `farms/.lock` **shared** from before
`cuttlefish-virtuallte-farm create` until `cvd create` returns. In the
meantime gc exits 3 and removes nothing. See "Contract for the CLI and the
package".

**What gc depends on.** The layout `<cvd dir>/<uid>/<base>/artifacts/host_tools`
is internal to cvd 1.57.15. If a later cvd moves it, gc sees no group, and
only the lock protects running instances. Any work on a newer cvd must
re-check this.

## Stale farms (dispatch-time check)

A farm links official files by path. When the official files change, a
running group goes on with the binaries it started with. But the farm would
make a restarted or newly started program mix versions. Every dispatcher, in
both modes, checks before it runs anything:

1. **`virtuallte_version` equals its own version.**
   - Otherwise: `the farm <path> was made by cuttlefish-virtuallte A, but B is installed: farm built for another cuttlefish-virtuallte; regenerate with cuttlefish-virtuallte-farm or recreate the group`.
   - The farm's links lead to the installed dispatcher, so after an upgrade
     an old farm runs the new dispatcher, and this check catches it.
   - This is a string comparison; it costs nothing.
2. **The official program's stamp equals `farm.json`'s.** The dispatcher
   already calls `realpath` and `stat` on `<official_root>/bin/<program>`
   to check that it is an executable regular file. It now also compares
   the resolved path, device, inode, size and mtime with the recorded
   stamp.
   - Otherwise: `farm built for another cuttlefish-base; regenerate with
     cuttlefish-virtuallte-farm or recreate the group: the official <program>
     (<path>) is now <stamp>, but the farm <farm> was made for <stamp>`.
   - Each dispatcher compares the program it stands for: the modem
     dispatcher `modem_simulator`, the webRTC one `webRTC`.
3. **The farm can be held** (see "In use").

### Cost in native mode

This adds no extra `stat` and no hashing:

- the stamp comes from the `stat` the executable check already made;
- the version is a string comparison;
- the in-use lock adds one `open` and one `flock`;
- `farm.json` is a little larger (about 700 bytes, read once as before).

### Why the stat check suffices and the dpkg version is not read at dispatch

T7 left an open concern (4): compare the cuttlefish-base version. Reading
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

What the stamp does not see: an in-place rewrite that keeps the size and
restores the mtime. That needs deliberate tampering by root, and the
qualified-host SHA-256 check still applies to activated instances.

## Upgrades and running instances

| Event | Running group | Restart of a subprocess | New group |
|---|---|---|---|
| **cuttlefish-virtuallte upgraded** (dpkg replaces `/usr/lib/cuttlefish-virtuallte/{dispatch,bin}/*`) | Keeps running. dpkg renames new files over the old ones; running processes keep the old inodes, which stay alive until they exit. The farm is not touched: it is in the user's home, not a dpkg file. The modem and webRTC keep holding the farm. | run_cvd starts the same `<farm>/bin/<program>` again (`process_monitor.cc:135-138`, only with `--restart_subprocesses`, default false in v1.57.15). The link now leads to the **new** dispatcher, which reads the old `farm.json`: version mismatch, explicit error, exit 1. Nothing mixes the new modem with the old group's checks. | `create` computes a new fingerprint (version and binaries changed) and makes a new farm. |
| **cuttlefish-base upgraded or reinstalled** | Keeps running. Its run_cvd, assemble_cvd and modem are the old inodes. | The dispatcher finds a new inode for the official program: stale-farm error, exit 1. | New stamps give a new fingerprint and a new farm. |
| **cvd fetch into the same host directory** | Unaffected, for the same reasons. | Native: stamp error when `official_root` is that directory (no marker). With the marker, the official programs are cuttlefish-common's and are unaffected; the farm's other links follow the new files. | The manifest changes, so a new farm. |

With `--restart_subprocesses`, run_cvd restarts at once and without backoff.
After an upgrade, a crashing modem or webRTC of an old group is therefore
refused each time, with the explicit error in the launcher log, until the
group is stopped.

The remedy in every case is to stop the group, then recreate it. The CLI
regenerates the farm for it.

Old farms stay until gc finds them unused.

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
| same, `--host_substitutions`, `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE` | the listed files, symlink and rename | `bin/` only (other directories are `0500`) | Development-only. A replaced link is still only the link, and no official file is written. It would undo a dispatcher: forbidden to the CLI; `create` detects and remakes the farm. |
| `EnsureDirectoryExists` in `Substitute` | `mkdir` of missing parents | no | `bin/` exists. With `0500` directories, any `mkdir` elsewhere is refused (`EACCES`). |
| `cvd create` (`instance_manager.cpp:67-90`) | `symlink(--host_path, <group>/artifacts/host_tools)` | no | The link is made in the group directory under `/var/tmp/cvd`, not in the farm. |
| `cvd rm` / `cvd reset` (`RecursivelyRemoveDirectory`, `nftw(FTW_DEPTH\|FTW_PHYS)`) | removes the group directory | no | `FTW_PHYS`: the `host_tools` link is unlinked, not followed. Exercised (`cvd reset -y`): the farm is intact. |
| `cvd create`/`start`: `HostToolTarget` (`host_tool_target.cpp`) | none: existence checks, `--helpxml` runs | no | Read only. |
| `cvd_internal_start` (`start/main.cc`) | logs and links in the instance and `HOME` directories | no | `ANDROID_DATA`/`ANDROID_ROOT` = host path are set only under `__BIONIC__` (`:335-343`), not in the glibc Debian build. |
| `assemble_cvd` (`boot_image_utils.cc`, `vendor_dlkm_utils.cc`, `super_image_mixer.cc`, `data_image.cpp`, …) | images, ramdisks, `combined_target_zip`, … | no | Outputs go to the instance and assembly directories. Host-path files (`etc/*`, `usr/share/*`, `bin/*`) are read or executed only. Exercised up to its image check. |
| `run_cvd` and its launchers | logs, sockets, instance files | no | Instance directories. Host path read only (`etc/automotive`, `usr/share/webrtc/assets`, binaries). Not exercised (needs images and KVM). |
| official `modem_simulator` | nvram, ICC profile copy | no | `nvram_config.cpp`/`sim_service.cpp` write to the instance directory. `etc/modem_simulator/files/*.xml` are read. |
| `cvdalloc` | none | no | Network interfaces only (`cvdalloc.cpp`, `interface.cpp`). Executed through the link, so its file capabilities, which belong to the inode, still apply. |
| any process, through a farm link, `open(O_WRONLY)`, `truncate`, `chmod` | the official file | via the link | **Refused by permissions:** `/usr/lib/cuttlefish-common/**` is `root:root`, files `0644`/`0755`. Exercised: append, truncate and `chmod` as the user all fail. |
| any process, through a farm link into the host package | the user's fetched file | via the link | Allowed by permissions (the user owns the package), exactly as for a native group on that package. No v1.57.15 writer does it; the integration test checks the package's manifest before and after. |

Two things guarantee the result:

- the only directory a cvd user may write in a farm is `bin/`, and changes
  there replace links (unlink and create), never their targets;
- every write that would follow a link lands on a root-owned official file
  and is refused.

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
4. runs the checks below.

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
- gc keeps the farm while the group exists;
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

The official files:

- the listing of `/usr/lib/cuttlefish-common` (name, type, mode, owner,
  size, inode, mtime, link target) is identical before and after;
- the host package's manifest is identical;
- `dpkg -V cuttlefish-base cuttlefish-user` prints nothing.

Reinstall:

- `apt-get install --reinstall cuttlefish-base` gives `modem_simulator` a
  new inode;
- the dispatcher refuses with the stale-farm error;
- `create` makes a new farm;
- gc removes both unused farms and nothing else;
- the final `dpkg -V` prints nothing.

Not exercised: `run_cvd` and the processes it starts, which need real
images and KVM (T11).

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
    for it.
- `farm_root_test` (label `root`, second pass) checks that the release and
  test builds refuse root for every command and create nothing.
- `dispatch_unit_test` and `dispatch_exec_test` cover:
  - the stricter `farm.json` and the stamp comparison, through a link too;
  - the version check;
  - `HoldFarm`: shared, not close-on-exec, refused under gc's exclusive
    lock, not following a link;
  - the farm held across exec, native and activated;
  - the stale-farm error for a new inode and for rewritten contents.

## Contract for the CLI and the package

These are the obligations T9 (CLI) and T10 (package) must meet.

- **T9, creating a VirtualLTE group**, as the instance's user, never root:
  1. open `$(cuttlefish-virtuallte-farm farms-dir)/.lock`, creating it
     `0600` if needed, and take `flock(LOCK_SH)`;
  2. `farm=$(cuttlefish-virtuallte-farm create --host-package <fetched host dir>)`;
     exit status 1 is an error to report;
  3. `cvd create --host_path="$farm" --product_path=… --instance_nums=<N>
     --enable_audio=true --modem_simulator_count=1 …`, with
     `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE` unset and no
     `--host_substitutions`;
  4. release the lock.

  `cvd create` accepts `--host_path` and `--start`/`--nostart`
  (`create.cpp:498-514`).
- **T9, starting an existing group** needs no farm call: the group keeps its
  farm. If its dispatchers report a stale farm, the CLI tells the user to
  stop the group, remove it and create it again, which makes a new farm.
- **T9, gc**: run `cuttlefish-virtuallte-farm gc` as the user:
  - after `cvd rm` of a VirtualLTE group;
  - after recreating groups following an upgrade;
  - optionally from a per-user systemd timer (daily).

  Exit status 3 means "try later". gc is safe at any time: it never removes a
  farm a group links to or a program holds.
- **T10**:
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
