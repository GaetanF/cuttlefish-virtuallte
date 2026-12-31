# The farm

A farm is a private host tools directory for one or more VirtualLTE groups,
given to `cvd create --host_path=<farm>`. It contains links to what the group
would use without the add-on, except `bin/modem_simulator` and `bin/webRTC`,
which lead to the [dispatchers](activation.md).

Sources: `src/farm/` (create, refresh, gc) and `src/dispatch/farm.*` (checks at
start).

## Location

```
${XDG_DATA_HOME:-$HOME/.local/share}/cuttlefish-virtuallte/farms/<fingerprint>/
```

It belongs to the user who runs `cvd`, because `cvd start` replaces
`bin/cvdalloc` in it. Only `bin/` is writable; everything else is read-only.

## The command

`cvd-virtuallte` calls these for you. They refuse to run as root.

| `cuttlefish-virtuallte-farm ...` | Action |
|---|---|
| `create --host-package <dir>` | creates or reuses a farm and prints its path |
| `verify <farm>` | checks that the farm is intact and current |
| `refresh <farm>` | updates a stopped group's farm in place |
| `gc` | removes unused farms |
| `farms-dir` | prints the farms directory |
| `detect-native <N> [--farm <farm>]` | exits 4 if an activated instance runs the official programs |

## Contents

The generator reproduces the substitution that `cvd` 1.57.15 does itself
(`HostPackageSubstitution()` in `cvd/fetch/substitute.cc`):

1. link every file of the fetched host package;
2. if the package has `etc/debian_substitution_marker`, replace the links with
   those of `/usr/lib/cuttlefish-common`; otherwise replace only
   `bin/cvdalloc`;
3. leave the marker out, so that `cvd start` does not relink the farm;
4. point the two programs at the dispatchers.

Files that `cvd fetch` adds next to the host package (`fetch.log`,
`otatools/`...) are ignored.

`.cfvl/` holds the farm's own files:

- `farm.json`: the host package, the versions, the location of the official
  programs (`official_root`), and the path, inode, size and modification time
  of the two that were replaced. Unknown keys are refused, so changing its
  format breaks downgrades. `virtuallte_version` is the version of
  *cuttlefish-virtuallte*;
- `inputs`: what the fingerprint was computed from, for error messages;
- `inuse`: the file that running programs lock.

## Fingerprint

A farm is named after the SHA-256 of everything it depends on: both package
versions, the official programs, ours, the host package's contents and the list
of links. Any change gives another farm. Creating and verifying a farm reads all
these files, which is why the images must not be in the host tools directory.

## Stale farms

After an upgrade or reinstallation of `cuttlefish-base` or
`cuttlefish-virtuallte`, existing farms are stale. The dispatchers compare the
version and the recorded file properties at each start and refuse a stale farm,
so that a running group never mixes old and new programs.

Consequence: `cvd restart` or `cvd powerwash` on a group that was running during
an upgrade stops the device. The CLI refuses these commands and asks to stop the
group first.

## Refresh

`cvd` records the farm's path in the group and cannot change it, so a stopped
group's farm is rebuilt at the same path. The group keeps its disks.
`cvd-virtuallte start` does it when needed.

The new farm is built next to the old one, then swapped with a single
`renameat2(RENAME_EXCHANGE)`. An interruption leaves one complete farm. NFS and
some FUSE file systems cannot do this swap: the refresh is refused before any
change.

A refreshed farm keeps its original name, recorded as `name` in `farm.json`.

## In use

Before starting a program, a dispatcher takes a shared lock on `.cfvl/inuse`.
The program inherits it until it exits. `gc` and `refresh` need an exclusive
lock, so they never touch a farm in use.

## Garbage collection

`gc` removes a farm only if no group links to it **and** no program holds it.
Both checks are needed: a stopped group holds no lock. It also removes what an
interrupted `create` or `refresh` left.

It finds groups through `/var/tmp/cvd/<uid>/*/artifacts/host_tools` and
`/tmp/cvd/...`, which is internal to `cvd` 1.57.15. **Check this layout when
moving to another Cuttlefish version.** If the directories cannot be read, `gc`
removes nothing.

The farms directory depends on `XDG_DATA_HOME`: run `gc` with the same
environment as `create`. To clean up daily:

```
systemctl --user enable --now cuttlefish-virtuallte-gc.timer
```

## Relinked dispatchers

`cvd start --host_substitutions=...` and
`LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE`, two development options of `cvd`,
replace the dispatchers with the official programs. An activated instance would
then run the official modem. Three checks prevent it:

1. each dispatcher checks that both links still lead to the dispatchers;
2. the CLI runs `verify` before and after each start;
3. after a start, `detect-native` looks for official programs running for the
   instance, and the CLI stops the group if it finds one.

`cvd-virtuallte refresh` repairs such a farm.

## How a group is found

The CLI names the group of instance N `virtuallte_<N>`, with exactly one
instance. It reads `cvd fleet` and takes the group's directory from
`metrics_dir`, the instance number from `instance_dir`, and the farm from
`<group>/artifacts/host_tools`. `src/cli/unittest/fleet-1.57.15.json` is a sample
of that output.

## Contract for the CLI and the package

- Create the farm and the group under a shared lock on `<farms-dir>/.lock`, so
  that `gc` does not remove a farm before its group exists.
- Remove `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE` from the environment of every
  `cvd` call, and refuse `--host_substitutions`.
- Verify the farm before and after `start`, `restart` and `powerwash`, then run
  `detect-native`.
- Refresh only a stopped group; never stop one because its farm is stale.
- Build each package with its own version (`-DCFVL_VERSION=`), because farms and
  dispatchers compare it.
- Never touch users' farms from the package's scripts.

## Tests

`farm_test` runs against simulated installations; `farm_root_test` checks that
root is refused.

### Integration test

```
scripts/farm-integration.sh <release> <arch> [build directory]
```

compares farms with what the real `cvd` 1.57.15 produces, and checks that no
official file changes. Run it after any change to the generator, and when moving
to another Cuttlefish version. `scripts/cli-integration.sh` does the same for the
CLI.
