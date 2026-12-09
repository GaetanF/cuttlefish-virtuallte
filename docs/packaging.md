# The Debian package

`cuttlefish-virtuallte` is the one add-on package a Cuttlefish host needs on
top of the official `cuttlefish-base` and `cuttlefish-user` and of
VirtualLTE's `virtuallte`. Nothing is built on the host. The package adds
files only under its own names, changes no file of another package, and
uses no `Replaces:`, `Conflicts:`, `Breaks:` or `dpkg-divert`.

## Versions

| Release | Version |
|---|---|
| Debian 12 (bookworm) | `0.1.0~cf1.57.15+deb12u1` |
| Debian 13 (trixie) | `0.1.0~cf1.57.15+deb13u1` |

`0.1.0` is ours, `cf1.57.15` the Cuttlefish build it is made for, and
`+deb12u1`/`+deb13u1` the release; the bookworm version sorts below the
trixie one, so a release upgrade upgrades the package. The version has
one source, `debian/changelog`, whose top entry is bookworm's
(`<version>+deb12u<n>`); `scripts/container-package.sh` names no version:
for trixie it adds an entry on top with the same `<version>` and `<n>` and
`+deb13u<n>`, dated one minute after bookworm's. A package whose `Version`
is not the built tree's changelog version fails the build. To release,
add a bookworm entry with `dch` (dated before the build: every file of the
package gets that date, so the same source and webRTC give the same
`.deb`). The version is compiled in (`CFVL_VERSION`):
farms record it and the dispatchers compare it ([farm.md](farm.md)).

## Building

```
scripts/package.sh <bookworm|trixie> <arm64|amd64>
```

- **Inputs.** The committed tree (`git archive HEAD`; a tree with
  uncommitted changes is refused unless `CFVL_ALLOW_DIRTY=1`, for test
  packages only) and the prebuilt webRTC of `out/webrtc/<arch>/`
  (`scripts/build-webrtc.sh <arch>`, [webrtc-patch.md](webrtc-patch.md)).
  webRTC is built once per architecture, on bookworm, and goes into both
  releases' packages, as upstream's `cuttlefish-base` does.
- **Where.** In the `cfvl-build:<release>` image (which has debhelper and
  lintian), in a throw-away container named `cfvl-pkg-<release>-<arch>`,
  with no network. The build tree stays inside the container.
- **What `dpkg-buildpackage -b` does** (`debian/rules`, debhelper compat 13):
  1. configures CMake as every tested build (`Release`, Debian's build
     flags, a GNU build id), with `-DCFVL_PREFIX=/usr/lib/cuttlefish-virtuallte`
     and `-DCFVL_VERSION=<Debian version>`;
  2. builds, then runs the unit tests as `scripts/test.sh`'s first pass
     (`ctest -LE root`; the tests labelled `root` need real root and run in
     `scripts/test.sh`'s second pass). The sandbox tests are required on a
     native build. `DEB_BUILD_OPTIONS=nocheck` skips the tests and their
     build;
  3. verifies webRTC with `scripts/verify-webrtc-artifact.sh`: its SHA-256
     is the one `SHA256SUMS` lists; `build-info.txt` says the build and its
     tests passed, for this architecture, from the upstream commit
     `compat/manifest.json.in` pins, with the binary's GNU build id, the
     current `patches/webrtc/*.patch` (same SHA-256) and the modem's
     `call_audio_state.h`. Any difference stops the build;
  4. installs the listed files (below), strips every binary into
     `cuttlefish-virtuallte-dbgsym`, and checks that webRTC kept its build
     id;
  5. computes the library dependencies with `dpkg-shlibdeps` for every
     binary, webRTC included.
- **Checks of the shipped package** (`scripts/check-package.sh`, on the
  `.deb` extracted with `dpkg-deb -x`, not on the build tree):
  - exactly the expected files, none under `/usr/lib/cuttlefish-common`,
    no setuid or writable file;
  - no `Replaces`, `Conflicts`, `Breaks`, `Provides` or `Pre-Depends`; the
    expected `Depends`; one conffile, `/etc/cuttlefish-virtuallte/README`;
  - `cmake/check-release-dispatchers.cmake` on the shipped dispatchers,
    sync, farm generator and CLI: only glibc dynamic, no `CFVL_TEST_`
    string, so no test seam; no `CFVL_TEST_` string in the shipped modem and
    webRTC either;
  - every binary stripped, with its debug file in the dbgsym package under
    its build id; webRTC's build id is `build-info.txt`'s;
  - the version compiled into the dispatchers, farm generator and CLI;
  - the compatibility manifest pinned to v1.57.15, range `>= 1.57.15~`,
    `<< 1.58~`, and an empty qualified host list (see
    [compatibility.md](compatibility.md));
  - the units name the installed programs.
- **lintian** runs on the `.changes` (`--pedantic`); an error fails the
  build. Overrides are in `debian/cuttlefish-virtuallte.lintian-overrides`,
  each with its reason: `embedded-library` on webRTC (upstream's Bazel
  build links those libraries statically, as the official webRTC), and,
  on trixie, `appstream-metadata-missing-modalias-provide` on the udev rule
  (it supports no hardware). Left as they are, and listed in `lintian.txt`:
  `debug-file-with-no-debug-symbols` for webRTC's debug file (upstream's
  `-c opt` build has a symbol table and no DWARF), `hardening-no-bindnow`
  (the tested builds use Debian's default flags, without `-z now`),
  `package-supports-alternative-init-but-no-init.d-script` (the boot sync
  needs systemd, which the package depends on), and spelling notes in
  upstream webRTC strings.
- **Output**, only when every step passed: `out/deb/<release>-<arch>/`
  with the `.deb`, the `-dbgsym` `.deb`, `.buildinfo`, `.changes`,
  `contents.txt` (`dpkg-deb -c`), `control.txt`, `build.log`, `check.log`,
  `lintian.txt` and `SHA256SUMS`.

amd64 is built on the native amd64 build host, after its webRTC
([building-amd64-native.md](building-amd64-native.md)).

## Contents

| Path | What |
|---|---|
| `/usr/lib/cuttlefish-virtuallte/bin/modem_simulator` | our modem (a regular file: its name tags every log line) |
| `/usr/lib/cuttlefish-virtuallte/bin/webRTC` | the patched webRTC |
| `/usr/lib/cuttlefish-virtuallte/dispatch/{modem_simulator,webRTC}` | the dispatchers a farm's `bin/` leads to ([activation.md](activation.md)) |
| `/usr/lib/cuttlefish-virtuallte/dispatch/cuttlefish-virtuallte-sync` | the lock file tool; `/usr/sbin/cuttlefish-virtuallte-sync` leads to it |
| `/usr/lib/cuttlefish-virtuallte/compat/manifest.json` | the compatibility manifest ([compatibility.md](compatibility.md)) |
| `/usr/bin/cvd-virtuallte` | the management CLI ([operations.md](operations.md)) |
| `/usr/bin/cuttlefish-virtuallte-farm` | the farm generator ([farm.md](farm.md)) |
| `/usr/lib/systemd/system/cuttlefish-virtuallte-sync.service` | the boot-time sync, enabled |
| `/usr/lib/systemd/user/cuttlefish-virtuallte-gc.{service,timer}` | a daily `cvd-virtuallte gc`, for users to enable |
| `/usr/lib/tmpfiles.d/cuttlefish-virtuallte.conf` | `/run/cuttlefish-virtuallte` (`root:cuttlefish-virtuallte 1770`) and its `locks/` (`root:root 0755`) |
| `/usr/lib/udev/rules.d/72-cuttlefish-virtuallte.rules` | the VirtualLTE modem's device ([operations.md](operations.md), "The modem's device") |
| `/etc/cuttlefish-virtuallte/` | the activation files' directory (`root:root 0755`), with a README; the activation files are not the package's |
| `/usr/share/doc/cuttlefish-virtuallte/` | these documents, uncompressed (the units name `operations.md`), `build-info.txt` (version, source commit), `webrtc-build-info.txt` (webRTC's upstream commit, build id, SHA-256 before stripping and its full `build-info.txt`), and `webrtc-licenses/` (the licence texts of what webRTC links statically, with the inventory: [licenses.md](licenses.md)) |
| `/usr/share/man/man1`, `man8` | `cvd-virtuallte(1)`, `cuttlefish-virtuallte-farm(1)`, `cuttlefish-virtuallte-sync(8)` |

## Dependencies

- `cuttlefish-base (>= 1.57.15~), cuttlefish-base (<< 1.58~)` and the same
  for `cuttlefish-user`: the build is for the 1.57 line only (the `~` lets
  `1.57.15~git…` builds in and keeps `1.58~git…` out). Installing the
  package therefore holds both on the 1.57 line until a package for the
  next line exists. `apt upgrade` keeps them there; `apt full-upgrade`
  (or `dist-upgrade`) may instead remove `cuttlefish-virtuallte` to reach
  Cuttlefish 1.58. To prevent that, hold the official packages:
  `apt-mark hold cuttlefish-base cuttlefish-user`.
- `virtuallte (>= 0.3.0~)`: the UE and its `virtuallte` group.
- `adduser` (the group), `systemd` (the boot unit and tmpfiles.d: without
  them activated instances never start after a boot), `init-system-helpers`
  (`deb-systemd-helper`, `deb-systemd-invoke`).
- At build time, on trixie, `clang-19`: the trixie package is compiled
  with clang 19, as the tested builds (the build profile
  `pkg.cuttlefish-virtuallte.clang`, which `scripts/container-package.sh`
  sets); bookworm's with gcc 12.
- What `dpkg-shlibdeps` finds in the binaries: glibc, libstdc++ and the
  modem's libraries (libmbim-glib, GLib, libseccomp, gflags, ...), and for
  webRTC libopus and ALSA (`libasound2` on bookworm, `libasound2t64` on
  trixie). The package's `control.txt` lists the exact line.
- Recommended: `udev` (the device rule) and `virtuallte-tools`.

## Maintainer scripts

All are `set -e` and idempotent. On another root (`DPKG_ROOT`) they only
record the unit's enablement: no group, directory, udev, unit start or
sync. None touches a user's farm or a running instance.

**postinst `configure`**, in this order:

1. `addgroup --system cuttlefish-virtuallte`, when the group does not
   exist;
2. `systemd-tmpfiles --create cuttlefish-virtuallte.conf`: the runtime
   directories, which need the group;
3. where udev runs: `udevadm control --reload`, then `udevadm trigger
   --action=change` for `cdc-wdm*` devices and VirtualLTE's USB devices
   only (a change event: the rule applies, other rules' add actions do not
   run again);
4. the sync unit enabled (`deb-systemd-helper`; an administrator's
   `systemctl disable` is kept on upgrades);
5. the sync run once: under systemd through the unit
   (`deb-systemd-invoke start`), else (a container, a chroot) the program
   itself. When the unit is disabled or `policy-rc.d` denies the start,
   the sync does not run and a NOTE says to run `cvd-virtuallte sync`.

**The sync at installation.** Its status never fails the installation;
each one but 0 prints a WARNING with what to do:

| Status | Meaning | What to do |
|---|---|---|
| 0 | the lock files match the activation files | — |
| 1 | an activation file is invalid; nothing changed | `cvd-virtuallte check`, correct the file, `cvd-virtuallte sync` |
| 2 | a running instance blocks a change of its activation; nothing changed | stop that instance, `cvd-virtuallte sync` |
| 3 | system error | correct the cause, `cvd-virtuallte sync` |
| 4 | another sync kept running | `cvd-virtuallte sync` later |
| 5 | not root | — |

Status 1 or 2 is an administrator's pending work, not a broken package;
failing `dpkg --configure` for them would leave the package half-installed
and block every later apt run without fixing anything. A failure at 3 or
above does not damage anything either: until a sync succeeds, the
instances whose lock files are not current refuse to start, explicitly
("run cuttlefish-virtuallte-sync"), and the other instances are not
concerned. Under systemd, `journalctl -u cuttlefish-virtuallte-sync`
shows the sync's messages.

**prerm `remove`**: stops the sync unit, nothing else. When a VirtualLTE
program holds a lock file, a NOTE says that VirtualLTE instances run.

**postrm `remove`**: `systemctl daemon-reload`, `udevadm control
--reload`, and the unit masked (`deb-systemd-helper mask`, as debhelper
does: a removed package's unit must not start). Its enablement is kept: a
reinstallation unmasks it and keeps the administrator's choice.

**postrm `purge`**: deletes `/etc/cuttlefish-virtuallte` (the activation
files) and `/run/cuttlefish-virtuallte`, but only when no program holds a
lock file in `/run/cuttlefish-virtuallte/locks` (checked with `flock
--nonblock` on each lock file opened read-only, so that none is created): when one does, a VirtualLTE instance still runs, both stay,
and a WARNING says to delete them once it has stopped. The system group
`cuttlefish-virtuallte` stays, as Debian packages leave their groups
(files and users may still name it). Users' farms are never deleted.

## Install, upgrade, removal and purge with instances running

| Step | Native instances | Running VirtualLTE instance | Stopped VirtualLTE group | Activation files | Farms |
|---|---|---|---|---|---|
| install | untouched | — | — | read by the sync | — |
| upgrade | untouched | keeps running on the old files: dpkg replaces each file by renaming the new one over it, and a running process keeps the old inode; the sync may exit 2 if an activation changed meanwhile (a WARNING) | its next `start` is refused: the farm was made by the old version ("farm built for another cuttlefish-virtuallte"); recreate the group (below) | kept, re-synced | kept; new groups get new farms (the fingerprint includes the version) |
| remove | untouched | keeps running on the removed files' inodes, until stopped; the prerm prints a NOTE | its next `start` fails explicitly: the farm's `bin/modem_simulator` and `bin/webRTC` lead to dispatchers that no longer exist, so cvd cannot run them | kept (README is a conffile) | kept |
| purge | untouched | keeps running; `/etc/cuttlefish-virtuallte` and `/run/cuttlefish-virtuallte` stay, with a WARNING | as for remove | deleted, unless an instance runs | kept |

After an upgrade, each user recreates their VirtualLTE groups and removes
the old farms:

```
cvd-virtuallte stop <N>
cvd-virtuallte remove <N>        # the group's disks and data are deleted
cvd-virtuallte create <N> --host-tools=<dir> --product-path=<dir> ...
cvd-virtuallte gc                # or: cuttlefish-virtuallte-farm gc
```

Before removing the package for good, each user runs `cvd-virtuallte
remove` on their VirtualLTE groups, then `cuttlefish-virtuallte-farm gc`;
after the removal, the farms are plain directories under
`~/.local/share/cuttlefish-virtuallte/farms` that the user may delete
(`chmod -R u+w` first: farms are read-only).

## Install test

```
scripts/package-install-test.sh <bookworm|trixie> <arm64|amd64> <virtuallte_*.deb>
```

In a clean `debian:<release>` container (`--rm`, named
`cfvl-pkg-it-<release>-<arch>`, with network for apt), it installs the
official `cuttlefish-base` and `cuttlefish-user` 1.57.15 from the Cuttlefish
APT repository, VirtualLTE's package and ours in one apt run, then checks:

- `dpkg -V` on the four packages, after installation, reinstallation,
  removal and purge (the official ones and `virtuallte` stay clean
  throughout);
- every installed file, the `/usr/sbin` link, the libraries (`ldd`), no
  file in `/usr/lib/cuttlefish-common`, no diversion;
- the system group, the modes and owners of `/run/cuttlefish-virtuallte`,
  its `locks/` and `/etc/cuttlefish-virtuallte`; that the sync ran; the
  unit enabled and `systemd-analyze verify` clean; the gc timer not
  enabled;
- a reinstallation with an invalid activation file: it succeeds with the
  status 1 WARNING;
- removal and purge while a lock file is held (as by a running VirtualLTE
  program): the prerm NOTE, the purge WARNING, and both directories kept;
  then a reinstallation and a purge with nothing held: both directories
  deleted, the group kept, the official packages still installed.

systemd is not PID 1 in the container and udev does not run there: the
postinst takes its no-systemd path (the sync run directly) and skips udev.
The systemd path (`deb-systemd-invoke start`, the unit's exit status) and
the udev reload and trigger need a real host.

## Not in the package

- No dpkg trigger on `cuttlefish-base`: an upgrade of it makes every farm
  stale, which the dispatchers and `cvd-virtuallte` report at the next
  start ([operations.md](operations.md), "Upgrades"); the `Depends` range
  keeps it on the 1.57 line.
- No system user and no per-instance unit: users run their groups as with
  `cvd`.
- No module or `cdc_wdm` configuration: the modem needs the host's
  `cdc_mbim` driver.
