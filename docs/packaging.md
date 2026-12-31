# Packaging

The Debian package `cuttlefish-virtuallte` adds files under its own names only.
It diverts and replaces nothing.

## Building the package

```
scripts/package.sh <bookworm|trixie> <amd64|arm64>
```

It needs a committed tree (`CFVL_ALLOW_DIRTY=1` allows a test build) and the
webRTC of `out/webrtc/<arch>/`. The build runs the unit tests, checks that
webRTC matches the sources, then runs `scripts/check-package.sh` and lintian on
the result. `DEB_BUILD_OPTIONS=nocheck` skips the unit tests.

When you add an installed file, declare it in `debian/rules` **and** in the
expected list of `scripts/check-package.sh`, or the build fails.

## Versions

`0.1.1~cf1.57.15+deb12u1` reads: add-on version `0.1.1`, for Cuttlefish
`1.57.15`, on Debian 12, first build.

The top entry of `debian/changelog` sets the version, for bookworm. The trixie
version (`+deb13u1`) is derived from it. The version is compiled into the programs, and
farms made by another version must be refreshed, so every published package
needs a new one.

## Releasing

1. Add the entry to `debian/changelog` and push it to `develop`. Wait for the CI to
   pass.
2. Merge `develop` into `main`, tag it and push both:

   ```
   git switch main
   git merge --ff-only develop
   git tag -a v0.1.1 -m v0.1.1
   git push origin main v0.1.1
   ```

   The tag is `v` and the version before `~`: `v0.1.1` for `+deb12u1`, `v0.1.1-2`
   for `+deb12u2`. Any other tag is refused.
3. GitHub Actions builds and tests the packages for both Debian releases and both
   architectures, then creates a **draft** release with the packages, their SBOMs and
   `SHA256SUMS`. The notes come from the changelog.
4. Try the packages on a host with an Android guest, then publish the draft.

In the files of a release, `~` is written `.`, because GitHub does not accept it in
file names. The package's version is unchanged.

## Contents

| Path | Content |
|---|---|
| `/usr/bin/cvd-virtuallte` | the CLI |
| `/usr/bin/cuttlefish-virtuallte-farm` | the farm tool |
| `/usr/lib/cuttlefish-virtuallte/bin/` | our `modem_simulator` and `webRTC` |
| `/usr/lib/cuttlefish-virtuallte/dispatch/` | the dispatchers and `cuttlefish-virtuallte-sync` (linked from `/usr/sbin`) |
| `/usr/lib/cuttlefish-virtuallte/libexec/` | the mobile data program |
| `/usr/lib/cuttlefish-virtuallte/compat/manifest.json` | the [compatibility manifest](compatibility.md) |
| `cuttlefish-virtuallte-sync.service` | creates the lock files at boot; enabled |
| `cuttlefish-virtuallte-data.service` | routes mobile data; enabled |
| `cuttlefish-virtuallte-gc.timer` | daily farm cleanup, a user unit; not enabled |
| `/usr/lib/udev/rules.d/`, `/usr/lib/tmpfiles.d/` | the modem's device, `/run/cuttlefish-virtuallte` |
| `/etc/cuttlefish-virtuallte/` | the activation files, which do not belong to the package |
| `/usr/share/doc/cuttlefish-virtuallte/` | documentation, build information, webRTC licences, SBOM |

## Dependencies

- `cuttlefish-base` and `cuttlefish-user`, `>= 1.57.15~` and `<< 1.58~`.
- `virtuallte (>= 0.3.0~)`.
- `python3` and `iproute2`, for the mobile data service.
- `systemd`, `adduser`, `init-system-helpers`, and the libraries found by
  `dpkg-shlibdeps`. `udev` and `virtuallte-tools` are recommended.

## Maintainer scripts

| Script | Action |
|---|---|
| `postinst` | creates the group and runtime directories, reloads udev, enables the units, runs the sync, starts or restarts the mobile data service |
| `prerm remove` | stops both units; prints a note if VirtualLTE instances run |
| `postrm remove` | masks the units, as debhelper does |
| `postrm purge` | deletes `/etc/cuttlefish-virtuallte` and `/run/cuttlefish-virtuallte`, unless an instance still runs |

They never touch users' farms or stop instances, and respect a unit disabled or
masked by the administrator. They do restart the mobile data service on upgrade,
and stop it on removal.

### The sync at installation

A failed sync does not fail the installation: it prints a warning, and the
instances concerned refuse to start until it is fixed.

| Status | Meaning | Action |
|---|---|---|
| 1 | an activation file is invalid | `cvd-virtuallte check`, fix it, `cvd-virtuallte sync` |
| 2 | a running instance blocks a change | stop it, `cvd-virtuallte sync` |
| 3 | system error | fix the cause, `cvd-virtuallte sync` |
| 4 | another sync is running | `cvd-virtuallte sync` later |

## Effect on existing instances

| | Running instance | Stopped instance |
|---|---|---|
| upgrade | keeps running on the old files; its programs cannot be restarted individually. Mobile data is interrupted briefly | `cvd-virtuallte start` refreshes its farm; data kept |
| remove | keeps running, but its mobile data then uses the host's own connection: stop it first | cannot start |
| purge | same as remove; activation files kept | cannot start |

An upgrade of `cuttlefish-base` has the same effect as an upgrade of this
package. An upgrade of `virtuallte` has none on farms.

## Tests of the package

They install the official Cuttlefish packages from the network in throw-away
containers. The exit status of the first three is the number of failed checks.
`scripts/virtuallte-deb.sh <release> <arch>` builds the VirtualLTE package they need.

### Install test

```
scripts/package-install-test.sh <release> <arch> <virtuallte .deb>
```

Install, reinstall, remove and purge in a clean container, without systemd.

### Lifecycle test

```
scripts/make-upgrade-deb.sh <release> <arch> <empty directory outside the repository>
scripts/lifecycle-test.sh <release> <arch> <virtuallte .deb> <upgrade .deb>
```

The same under systemd, with a reboot, an upgrade, a rollback, units disabled or
masked, and an instance running during the upgrade and removal.

**A test upgrade package** is the same source with a higher version. The first
command makes it in a scratch clone and prints its path. Never release it.

### Coexistence test

```
scripts/coexistence-test.sh <release> <arch> <virtuallte .deb>
```

An official group and a VirtualLTE group of two users, side by side.

### piuparts

```
scripts/piuparts-test.sh <release> <arch> <virtuallte .deb>
```

Looks for files left after a purge.

None of these boots Android: that needs KVM, a UE and a core network. Before a
release, also check on a host that an instance registers, has mobile data and
keeps its data across the upgrade.
