# Operations

How an administrator activates VirtualLTE for a Cuttlefish instance, and how
its user creates, runs and removes the instance with `cvd-virtuallte`. The
mechanisms behind it are in [activation.md](activation.md) (activation files,
lock files, dispatchers), [farm.md](farm.md) (farms, the checks around
`cvd start`) and [sandbox.md](sandbox.md).

## Roles and groups

- **The administrator** (root) decides which instance number runs
  VirtualLTE, for which user, on which modem and audio path:
  `cvd-virtuallte activate`, `deactivate`, `sync`, `check`. These refuse to
  run as any other user (exit 5).
- **The instance's user** creates and runs the instance: `cvd-virtuallte
  create`, `start`, `stop`, `restart`, `powerwash`, `remove`, `status`,
  `gc`. These refuse to run as root (exit 5): the group, its disks and its
  farm belong to the user, as with `cvd`.

The package creates the system group `cuttlefish-virtuallte`
(`addgroup --system`). The user needs it and the groups Cuttlefish itself
needs:

```
adduser alice cuttlefish-virtuallte
adduser alice kvm
adduser alice cvdnetwork
adduser alice render
```

then a new login. `cuttlefish-virtuallte` gives access to
`/run/cuttlefish-virtuallte` (the runtime directory and the lock files) and
to the modem's device node; `activate` refuses a user who is not in it.

## The modem's device

The udev rule `72-cuttlefish-virtuallte.rules` matches VirtualLTE's
emulated modem by what VirtualLTE puts in its USB descriptor (vendor
`2c7c`, product `0800`, product string `Virtual MBIM Modem`, `bcdDevice`
`0100`) and, for its `cdc-wdm` node:

- links `/dev/cuttlefish-virtuallte/<serial>` to it, `<serial>` being the
  UE's `[device] serial=`. This is the path to give `--mbim-device`. A
  serial that is `.` or `..`, or holds `/` or a space, is ignored by the
  rule: give the UE a plain serial;
- gives it to the group `cuttlefish-virtuallte`, mode `0660`;
- tells ModemManager to leave the whole device alone;
- starts `cuttlefish-virtuallte-sync.service` (without waiting).

Every UE on the host needs its own serial: two with the same serial would
share one link. A UE configured with another `[usb] vid=`/`pid=` is not
matched: copy the rule to `/etc/udev/rules.d/72-cuttlefish-virtuallte.rules`
with its ids. The rule does not blacklist `cdc_wdm`: the modem needs the
host's `cdc_mbim` driver (VirtualLTE's own `virtuallte.blacklist.conf` is for
its USB/IP mode, on another host).

**After a re-plug** the link may lead to another `cdc-wdm<K>`. The lock
files record the device behind each link: the udev rule's sync updates
them when the modem appears. If that sync failed (see `journalctl -u
cuttlefish-virtuallte-sync`) or the modem came back while its instance ran,
run `cvd-virtuallte sync` once the instance is stopped; until then the
instance refuses to start.

## Activating an instance (administrator)

```
cvd-virtuallte activate 3 --user=alice \
    --mbim-device=/dev/cuttlefish-virtuallte/deadbeef0001 \
    --audio-device=hw:CARD=VirtualLTE,DEV=0
```

- `<N>`: the Cuttlefish instance number (1 to 99999);
- `--user`: the only user whose instance N runs VirtualLTE;
- `--mbim-device`: the modem's device, a path under `/dev`;
- `--audio-socket=<path>` (VirtualLTE's call audio socket) or
  `--audio-device=<ALSA PCM name>` (its ALSA card): exactly one;
- `--sandbox=off`: the modem runs without its sandbox
  ([sandbox.md](sandbox.md)); default `on`;
- `--allow-unqualified-host`: the instance may start on a host whose
  libmbim or kernel is not on the qualified list
  ([compatibility.md](compatibility.md)).

`activate` checks the activation as the dispatchers will
([activation.md](activation.md), "Activation files"), refuses while any
program of instance N runs (below), writes
`/etc/cuttlefish-virtuallte/instance-<N>.conf` (root, `0644`) atomically: a
temporary file in the same directory, flushed to disk, renamed over the old
one; the directory is flushed too. Then it runs the sync. If the sync
fails, the file is put back as it was (or removed) and the sync's message
and fix are printed. Running `activate` again with other values replaces
the activation, under the same conditions.

`deactivate <N>` removes the file, under the same conditions, and syncs:
instance N runs the official programs again.

`sync` runs `cuttlefish-virtuallte-sync` and explains its status. `check`
changes nothing: it reports invalid activation files, activations changed
since the last sync, missing groups or directories, and modems that are
not plugged in (a warning).

### When an instance counts as running

For `activate` and `deactivate`, instance N runs when any of these is true:

- a `run_cvd`, `modem_simulator` or `webRTC` with `CUTTLEFISH_INSTANCE=N`
  runs (official, ours, or of unknown origin);
- a lock file of instance N is held (one of our dispatchers runs);
- any process has `CUTTLEFISH_INSTANCE=N` in its environment
  (`assemble_cvd`, `crosvm`, a start in flight).

A process whose environment cannot be read (another user's, without root's
rights; one that exits meanwhile) is retried, then counted as a reason to
refuse. A stopped cvd group of instance N is not running: `activate` notes
it and goes on; the new activation applies at its next start.

### Boot

`/run` is empty at every boot. `systemd-tmpfiles` makes
`/run/cuttlefish-virtuallte` (`root:cuttlefish-virtuallte 1770`) and its
`locks/` (`root:root 0755`), then `cuttlefish-virtuallte-sync.service` (a
oneshot, enabled by the package) makes the lock files, before the
Cuttlefish units that can start instances (`cuttlefish-host-resources`,
`cuttlefish-operator`, `cuttlefish-host_orchestrator`). If it fails, the
activated instances refuse to start: `systemctl status
cuttlefish-virtuallte-sync` shows why; fix it and run `cvd-virtuallte sync`.

## Running the instance (user)

```
cvd fetch --default_build=... --target_directory=~/fetched/images
cvd fetch --host_package_build=... --target_directory=~/fetched/host
cvd-virtuallte create 3 --host-tools=~/fetched/host \
    --product-path=~/fetched/images
cvd-virtuallte status
cvd-virtuallte stop 3
cvd-virtuallte start 3
cvd-virtuallte remove 3
```

- `create <N> --host-tools=<dir> --product-path=<dir> [--nostart] [flags]`:
  `--host-tools` is a directory with the host tools only, not the images
  (`create` refuses an overlap, and a directory holding `*.img`, `*.zip` or
  `fetcher_config.json`). `create` makes a farm from it
  ([farm.md](farm.md)), holding the farms directory's `.lock` shared until
  `cvd create` returns so that gc cannot remove the new farm, then runs
  `cvd --group_name=virtuallte_<N> create --nostart --host_path=<farm>
  --product_path=<dir> --instance_nums=<N>`, then (unless `--nostart`)
  starts it as `start` does;
- `start <N> [flags]`: checks the farm, runs `cvd --group_name=virtuallte_<N>
  start --enable_audio=true --modem_simulator_count=1 [flags]`, checks again;
- `restart <N>`, `powerwash <N>`: the same checks, around `cvd
  --group_name=virtuallte_<N> --instance_name=<N> restart|powerwash`;
- `stop <N>`: `cvd --group_name=virtuallte_<N> stop`;
- `remove <N>`: `cvd --group_name=virtuallte_<N> rm` (the group's disks and
  data are deleted), then `gc`;
- `status [<N>]`: every VirtualLTE group (or group N): cvd's state, the
  farm and its check, the activation, the run-time detector and the lock
  files;
- `gc`: removes the farms no group uses ([farm.md](farm.md), "Garbage
  collection"). `systemctl --user enable --now
  cuttlefish-virtuallte-gc.timer` runs it daily.

Each group has one instance: instance N, named `N`. Every `cvd` call runs
without `LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE` in its environment.

### The checks around start

Before `cvd start`, `restart` and `powerwash`, the instance must be
activated for this user, its lock files synced, and the group's farm must
verify (`cuttlefish-virtuallte-farm verify`): nothing relinked, built for
the installed cuttlefish-base and this add-on. Otherwise the command is
refused and `cvd` does not run.

After `cvd` returns, whatever its status:

- the farm is verified again: a failure is reported (exit 1), the group is
  not stopped;
- the run-time detector checks instance N: if an official `modem_simulator`
  or `webRTC` runs for it ("activated but running native"), the group is
  stopped (`cvd stop`) and the command exits 4. "Starting or failing",
  "unknown origin" and "undetermined" are shown, never a reason to stop.

### How a group is found

The group of instance N is the cvd group named `virtuallte_<N>`.
`cvd-virtuallte` reads `cvd fleet` (its JSON on standard output), takes the
group's directory from `metrics_dir` (`<group dir>/home/metrics`), the
instance number from `instance_dir` (`.../instances/cvd-<N>`, or
`.../cuttlefish_runtime.<N>` before the first start), and the farm from
`<group dir>/artifacts/host_tools`, a link to the farm. A group of that
name with another instance, more than one instance, or host tools that are
not a farm is refused: remove it with `cvd`.

`cvd fleet` fails when a running group's state cannot be read; every
command that needs it then fails with cvd's message.

### Flags passed to cvd

Only these, as `--name=value` (booleans also `--name` and `--noname`):

- `create`, `start`: `blank_data_image_mb`, `blank_sdcard_image_mb`,
  `bootloader`, `console`, `cpus`, `data_policy`, `dpi`,
  `extra_bootconfig_args`, `extra_kernel_cmdline`, `gpu_mode`,
  `guest_enforce_security`, `initramfs_path`, `kernel_path`, `memory_mb`,
  `refresh_rate_hz`, `report_anonymous_usage_stats`, `restart_subprocesses`,
  `resume`, `setupwizard_mode`, `use_overlay`, `use_sdcard`, `vhost_net`,
  `vm_manager`, `webrtc_device_id`, `x_res`, `y_res`;
- `stop`: `clear_instance_dirs`, `wait_for_launcher_seconds`;
- `restart`, `powerwash`: `boot_timeout`, `wait_for_launcher`;
- `remove`: none.

Flags that would defeat the checks are refused with the reason:
`--host_substitutions` (relinks the farm), `--host_path`, `--product_path`,
`--config_file`, `--reuse`, the instance and group selection flags, and
those `cvd-virtuallte` sets itself (`--enable_audio`,
`--modem_simulator_count`, `--daemon`, `--start`). For anything else, use
`cvd` on a group that is not activated.

## Upgrades

- **cuttlefish-base** (or cuttlefish-user) upgraded or reinstalled: every
  farm is stale, and `start`, `restart`, `powerwash` refuse ("farm built for
  another cuttlefish-base"). Recreate each group: `cvd-virtuallte stop <N>`,
  `cvd-virtuallte remove <N>` (its disks and data are deleted), then
  `cvd-virtuallte create <N> ...`. Running groups keep running until
  stopped.
- **cuttlefish-virtuallte** upgraded: the same, since farms carry the
  add-on's version. The activation files stay; the package's postinst runs
  the sync.
- **A new host package** (`cvd fetch` again): recreate the group with the
  new `--host-tools`.
- Then `cvd-virtuallte gc` removes the old farms.

## Troubleshooting

Every error says what failed and the fix (`Fix: ...`). Exit statuses:

| Exit | `cvd-virtuallte` |
|---|---|
| 0 | done |
| 1 | failed (the message says why) |
| 2 | refused: the instance runs (activate, deactivate), or the sync refused |
| 3 | system error from the sync; `gc`: the farms directory was busy, try later |
| 4 | the instance runs native under activation; another sync was running |
| 5 | wrong user: an administrator command as a user, a user command as root |
| 64 | usage |

The administrator commands pass on the sync's status:

| Sync status | Meaning | Fix |
|---|---|---|
| 1 | an activation file is invalid; nothing changed | correct or remove it, then `cvd-virtuallte sync` |
| 2 | a running instance blocks a change; nothing changed | stop it, then `cvd-virtuallte sync` |
| 3 | system error | correct the cause, then `cvd-virtuallte sync` |
| 4 | another sync kept running | run it again |
| 5 | not root | run it as root |

- **The modem exits with SIGSYS** (`Bad system call`, in the launcher's
  log): its seccomp filter refused a system call this host makes.
  [sandbox.md](sandbox.md) says how to find which; meanwhile
  `cvd-virtuallte activate <N> ... --sandbox=off` runs it unsandboxed.
- **"farm built for another cuttlefish-base"**, **"no longer matches the
  installed host tools"**, a relinked `bin/webRTC` or `bin/modem_simulator`:
  the farm is stale or was changed. Recreate the group (Upgrades, above).
- **"activated but running native"**: the official modem or webRTC runs
  for an activated instance, usually because the farm was relinked while the
  group started (a manual `cvd` with `--host_substitutions`). `start` stops
  the group; `status` only reports. Recreate the group.
- **"instance-<N>.webrtc is held" / "instance <N> is running"** on
  `activate`/`deactivate`: stop the instance first (as its user). A process
  named by pid that does not belong to Cuttlefish but has
  `CUTTLEFISH_INSTANCE=<N>` must be stopped too.
- **The instance refuses to start: "changed since the last sync"**: the
  activation file was edited by hand: `cvd-virtuallte sync`.
- **"already belongs to a cvd group"** on `create`: another user's (or a
  plain `cvd`) group uses instance N; remove it, or activate another number.
- **`gc` exits 3**: a `create` was running; try again later.
- **`cvd fleet failed`**: a running group's state cannot be read; cvd's
  message says which.

## Tests

The CLI's unit tests (`src/cli/unittest/`) run every command against fake
`/etc`, `/run`, `/dev`, `/proc` and a fake `cvd` that logs its calls, with
the real farm generator and sync; `cli_root_test` runs as root in the
second pass of `scripts/test.sh`. `src/cli/unittest/fleet-1.57.15.json` is
`cvd fleet`'s output from cvd 1.57.15, which the parser is tested on.

`scripts/cli-integration.sh <bookworm|trixie> <arm64|amd64> [build dir]`
runs the release binaries with the official cuttlefish-base and
cuttlefish-user 1.57.15 in a throw-away container (network needed for apt):
activate as root, create, status, the refusals, start up to the official
`assemble_cvd` (no images, no KVM), the flags `cvd start` passes to the
launcher (a host package without the substitution marker keeps its own
`cvd_internal_start`, a stand-in that logs them), a stale farm after reinstalling
cuttlefish-base, remove and gc, deactivate. Results go to
`out/cli-it-<release>-<arch>/`.

The units, the tmpfiles.d entry and the udev rule are checked with
`systemd-analyze verify`, `systemd-tmpfiles --create` and, from systemd 253
(trixie), `udevadm verify`; the udev rule has not been tried with a
VirtualLTE device plugged in.

