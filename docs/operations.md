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
adduser alice audio        # call audio on an ALSA card (--audio-device)
adduser alice virtuallte   # call audio on VirtualLTE's socket (--audio-socket)
```

then a new login. `cuttlefish-virtuallte` gives access to
`/run/cuttlefish-virtuallte` (the runtime directory and the lock files) and
to the modem's device node; `activate` refuses a user who is not in it. The
last two are for call audio ("Call audio", below): `create` and `start`
refuse a user who cannot open the instance's sound card or audio socket.

## The modem's device

The udev rule `72-cuttlefish-virtuallte.rules` matches VirtualLTE's
emulated modem by what VirtualLTE puts in its USB descriptor (vendor
`2c7c`, product `0800`, product string `Virtual MBIM Modem`, `bcdDevice`
`0100`) and, for its `cdc-wdm` node:

- links `/dev/cuttlefish-virtuallte/<serial>` to it, `<serial>` being the
  UE's `[device] serial=`. This is the path to give `--mbim-device`. Only a
  serial made of `A-Z a-z 0-9 . _ -` (not `.` or `..`) is handled, so that
  the link has exactly the serial's name; the rule ignores any other
  serial: give the UE a plain one;
- gives it to the group `cuttlefish-virtuallte`, mode `0660`;
- tells ModemManager to leave the whole device alone;
- starts `cuttlefish-virtuallte-sync.service` (without waiting).

Every UE on the host needs its own serial: two with the same serial would
share one link. A UE configured with another `[usb] vid=`/`pid=` is not
matched: copy the rule to `/etc/udev/rules.d/72-cuttlefish-virtuallte.rules`
with its ids. The rule does not blacklist `cdc_wdm`: the modem needs the
host's `cdc_mbim` driver (VirtualLTE's own `virtuallte.blacklist.conf` is for
its USB/IP mode, on another host).

**After a re-plug** the link may lead to another `cdc-wdm<K>`; the modem's
lock is keyed by the path as written, so the instance starts as before. The
sync that the udev rule starts looks again for two activations that reach
the same device by different paths (an alias), which it refuses (status 1).
If that sync failed (`journalctl -u cuttlefish-virtuallte-sync`), run
`cvd-virtuallte sync` or `cvd-virtuallte check`: an alias found only then
was not caught when the modem appeared.

## Activating an instance (administrator)

```
cvd-virtuallte activate 3 --user=alice \
    --mbim-device=/dev/cuttlefish-virtuallte/deadbeef0001 \
    --audio-device=hw:CARD=Modem,DEV=0 \
    --allow-unqualified-host
```

`--allow-unqualified-host` is needed on every host for now: no build of the
official host programs is qualified yet ([compatibility.md](compatibility.md),
"Qualified hosts" is empty), and without it the instance refuses to start.

- `<N>`: the Cuttlefish instance number (1 to 99999);
- `--user`: the only user whose instance N runs VirtualLTE;
- `--mbim-device`: the modem's device, a path under `/dev`;
- `--audio-socket=<path>` (VirtualLTE's call audio socket) or
  `--audio-device=hw:CARD=<id>[,DEV=<n>]` (its ALSA card, by id; also
  `plughw:`): exactly one ("Call audio", below);
- `--sandbox=off`: the modem runs without its sandbox
  ([sandbox.md](sandbox.md)); default `on`;
- `--allow-unqualified-host`: the instance may start although the official
  Cuttlefish host programs (`assemble_cvd`, `modem_simulator`, `run_cvd`,
  `webRTC`, by SHA-256, for the architecture and cuttlefish-base version)
  are not a qualified build ([compatibility.md](compatibility.md)). It
  never admits a cuttlefish-base outside the package's line
  (`>= 1.57.15~, << 1.58~`): that is refused with or without it.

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
changes nothing: it prints the installed cuttlefish-base version and
whether it is within the package's Cuttlefish line (a problem otherwise, or
when the version cannot be read: [compatibility.md](compatibility.md), "The
Cuttlefish line"), and reports invalid activation files, activations changed
since the last sync, sound cards named by index, missing groups or
directories, and modems that are not plugged in (a warning). `status`
prints the same line first; outside the line it exits 1.

### Call audio

**ALSA card** (`--audio-device`). The card must be named by its id,
`hw:CARD=<id>,DEV=<n>` (or `plughw:CARD=<id>,DEV=<n>`): an index (`hw:2,0`,
`hw:CARD=2`) changes with the order cards appear in, and could give the
instance another UE's card. `activate` refuses other names; `check` reports
an activation file written by hand with one. `cat /proc/asound/cards`
shows the ids. VirtualLTE's USB sound card is named after its product
string, so the kernel gives it the id `Modem`, then `Modem_1`, ... for the
next ones, in the order they appear (from ALSA's naming rule; not yet seen
on a device). With more than one UE, give each card its own id with a
local udev rule, for example in
`/etc/udev/rules.d/73-cuttlefish-virtuallte-sound.rules` (untested):

```
SUBSYSTEM=="sound", KERNEL=="card*", ATTRS{idVendor}=="2c7c", ATTRS{idProduct}=="0800", ATTRS{product}=="Virtual MBIM Modem", ATTRS{serial}=="deadbeef0001", ATTR{id}="VLTEue1"
```

(an id: at most 15 letters, digits or `_`). Such a rule gives stable
names; it is no longer what keeps the call audio on the right UE. The
pairing is enforced: the webRTC dispatcher refuses to start when the card
is not on the activation's modem's own USB device (`/sys/class/sound/
card<N>/device` and `/sys/class/usbmisc/<cdc-wdm>/device`, the cdc-wdm
node being where `--mbim-device` leads, have different USB devices), when
the card is not a USB device, or when sysfs cannot be read; there is no
fallback. `activate` refuses the same when the modem and the card are
plugged in (a warning when either is absent), and `check` reports it.
This check is not yet qualified on a real device. The device nodes `/dev/snd/*`
belong to the group `audio`, mode `0660`; a user logged in at the seat also
gets access, an ssh user does not. `create` and `start` refuse a user who
cannot open the card's `/dev/snd/controlC<index>`, naming its group; a card
that is not there yet is a warning.

**VirtualLTE's socket** (`--audio-socket`). VirtualLTE makes it mode `0660`,
group `virtuallte` (`[voice] audio_socket_mode` in its `ue.conf`; `0666`
opens it to every local user). `create` and `start` refuse a user who
cannot open it; a socket that is not there yet (VirtualLTE not running) is
a warning. Its directory must belong to root or to the instance's user, and
be writable by neither its group nor everyone (not `/tmp`): another user
could bind the socket there first. `activate` and `check` refuse such a
directory when it exists; the webRTC dispatcher refuses to start without
it.

**The MBIM modem** (`--mbim-device`) is given as the udev link of its
serial, `/dev/cuttlefish-virtuallte/<serial>` (`ls -l
/dev/cuttlefish-virtuallte/` lists the modems present). A kernel name such
as `/dev/cdc-wdm0` changes with the plug order: `activate` refuses it, and
`check`, the sync and the dispatchers refuse an activation file written
by hand with one.

### When an instance counts as running

For `activate` and `deactivate`, instance N runs when any of these is true:

- a `run_cvd`, `modem_simulator` or `webRTC` with `CUTTLEFISH_INSTANCE=N`
  runs (official, ours, or of unknown origin);
- a lock file of instance N is held (one of our dispatchers runs);
- any process has `CUTTLEFISH_INSTANCE=N` in its environment
  (`assemble_cvd`, `crosvm`, a start in flight).

A process whose program or environment cannot be read (too large, or not
readable) is retried, then counted as a reason to refuse; one that exits
meanwhile is not counted.

**A stopped cvd group is not running.** The rule is that an activation
changes only while no program of the instance runs, so that its two
programs never disagree on it. A cvd group of instance N that is stopped
runs nothing, and both programs read the activation at its next start:
`activate` and `deactivate` go on, with a note when cvd's instance lock
says the number is in use.

cvd keeps that lock in `/var/tmp/cvd/lock` (or `/tmp/cvd/lock`), which
every user can write. `cvd-virtuallte` therefore never follows a link
there and never opens anything but a regular file: as root, it reads the
lock in a child switched to `nobody`, through a handle that does not open
the file (`O_PATH`, `O_NOFOLLOW`), and only then reads it. A link, a FIFO,
a device or an unreadable file there is reported in the note and does not
block the administrator; `create` refuses it (cvd would fail on it too).

### Boot

`/run` is empty at every boot. `systemd-tmpfiles` makes
`/run/cuttlefish-virtuallte` (`root:cuttlefish-virtuallte 1770`) and its
`locks/` (`root:root 0755`), then `cuttlefish-virtuallte-sync.service` (a
oneshot, enabled by the package) makes the lock files, ordered before the
Cuttlefish host units (`cuttlefish-host-resources`, `cuttlefish-operator`,
and `cuttlefish-host_orchestrator` when installed), none of which starts an
instance in 1.57.15. If it fails, the
activated instances refuse to start: `systemctl status
cuttlefish-virtuallte-sync` shows why; fix it and run `cvd-virtuallte sync`.

## Mobile data (administrator)

Cuttlefish sends instance N's mobile data to the host's tap interface
`cvd-mtap-<NN>`, and natively the host forwards it by its own connection.
With a VirtualLTE modem the data must leave by the modem's network
interface (`wwan0`, ..., made by the kernel's `cdc_mbim` driver), with the
address the network gave the UE. MBIM gives that address to the modem's
client, which is Android here: nobody configures the host's interface, and
ModemManager is told to leave the modem alone.
`cuttlefish-virtuallte-data.service` does, for every activated instance. It
is one service for the host, enabled and started by the package, and has no
settings nor anything to do per instance: it sees an instance being activated
or deactivated within seconds. For each activated instance N:

- the modem comes from the activation (`mbim_device=`), and the interface
  from the modem: `wwan0` and `wwan1` may swap after a boot;
- the address (and the MTU, when the network gave one; else 1500) comes
  from the VirtualLTE UE with the modem's serial, by its control socket
  (`/run/virtuallte/<ue>/control.sock`). It is followed as it changes, and
  the kernel's state is checked again every 10 s;
- the rule `iif cvd-mtap-<NN>` has the priority 14600 + N and leads to the
  routing table 14600 + N: the modem's interface, and `unreachable` behind it.

**Without a data session** (radio off, UE stopped, modem unplugged) the
instance's mobile data is unreachable. It does not fall back to the host's
connection, so a data test cannot pass by mistake.

The UEs, the groups and the service may start, stop and restart in any
order. While it runs, the service owns the IPv4 addresses of the activated
modems' interfaces: any other is removed. `deactivate` takes the instance's
rule, table and address away; stopping the service, all of them. Remove rules
made by hand for the same purpose first.

To keep the mobile data on the host's own connection, as a native
instance's: `systemctl disable --now cuttlefish-virtuallte-data` (upgrades
keep that choice).

`journalctl -u cuttlefish-virtuallte-data` has one line per change, naming
`cvd-mtap-<NN>`, with the reason when there is no mobile data. IPv4 only. Forwarding and
masquerading are cuttlefish-base's (`cuttlefish-host-resources`); a strict
reverse path filter (`net.ipv4.conf.all.rp_filter=1`) drops the answers,
and the service warns about it.

## Running the instance (user)

```
cvd fetch --default_build=<branch>/<target> \
    --target_directory=$HOME/fetched --target_subdirectory=images
cvd-virtuallte create 3 --host-tools=$HOME/fetched/host_tools \
    --product-path=$HOME/fetched/images
cvd-virtuallte status
cvd-virtuallte stop 3
cvd-virtuallte start 3
cvd-virtuallte remove 3
```

Write `$HOME`, not `~`: the shell does not expand `~` after `=`, and
`cvd-virtuallte` refuses a path starting with `~`.

### Fetching

`--host-tools` is the directory `cvd fetch` put the host package in, and
must not hold the images. Two layouts do that:

- `cvd fetch --default_build=... --target_directory=$HOME/fetched
  --target_subdirectory=images`: the host package goes to
  `$HOME/fetched/host_tools`, the images to `$HOME/fetched/images`;
- two fetches: `cvd fetch --host_package_build=...
  --target_directory=$HOME/fetched/host`, and the images elsewhere.

A plain `cvd fetch --default_build=... --target_directory=<dir>` puts both
in `<dir>`: `create` refuses it (`*.img` or `*.zip` among the host tools).
Besides the host package, `cvd fetch` writes `fetcher_config.json`,
`fetch.log`, `otatools/`, `test_suites/`, `chromeos/` and, with
`--keep_downloaded_archives`, `cvd-host_package.tar.gz` at the top of that
directory. The farm leaves these out, and does not depend on them: they
may change or go.

- `create <N> --host-tools=<dir> --product-path=<dir> [--nostart] [flags]`:
  `--host-tools` is where `cvd fetch` put the host package ("Fetching",
  above); `create` refuses an overlap with `--product-path`, and a
  directory holding `*.img` or `*.zip`. `create` makes a farm from it
  ([farm.md](farm.md)), holding the farms directory's `.lock` shared until
  `cvd create` returns so that gc cannot remove the new farm, then runs
  `cvd --group_name=virtuallte_<N> create --nostart --host_path=<farm>
  --product_path=<dir> --instance_nums=<N>`, then (unless `--nostart`)
  starts it as `start` does. With `--nostart` it takes no launch flag: cvd
  applies them when the group starts, so give them to `start`;
- `start <N> [flags]`: checks the farm (a stale farm of a stopped group is
  refreshed first; a running group's is refused), runs `cvd
  --group_name=virtuallte_<N> start --enable_audio=true
  --modem_simulator_count=1 [flags]`, checks again;
- `restart <N>`, `powerwash <N>`: the same checks, around `cvd
  --group_name=virtuallte_<N> --instance_name=<N> restart|powerwash`; on a
  stale farm, a running group is refused (never stopped); a stopped group's
  farm is refreshed, then the group started (and then powerwashed, for
  powerwash). On a current farm, a stopped group is passed to cvd as is,
  and cvd's `restart` and `powerwash` need its launcher running: start the
  group first (the refresh path starts it because it has to);
- `refresh <N>`, or `refresh --group=virtuallte_<N>`: refreshes the farm of
  the stopped group in place ("Upgrades");
- `stop <N>`, or `stop --group=<name>` for any group of this user:
  `cvd --group_name=<group> stop`;
- `remove <N>`, or `remove --group=<name>`: `cvd --group_name=<group> rm`
  (the group's disks and data are deleted), then `gc`;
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
activated for this user, its lock files synced, the add-on's directories
as the dispatchers require them, its call audio open to this user, and the
group's farm must verify (`cuttlefish-virtuallte-farm verify`): nothing relinked, built for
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

### When cvd fleet fails

`cvd fleet` fails (exit 255) when the state of any running group of this
user cannot be read, for example a group whose `run_cvd` died. Then:

- `status` prints cvd's message, and what `cvd-virtuallte` can tell from
  its own state: this user's activations, whether they are synced, the
  run-time detector and the lock files of each, and the farms this user's
  cvd group directories lead to, verified. It exits 1, or 4 when an
  activated instance runs native;
- `stop` and `remove` warn and go on: cvd finds the group by name itself.
  `stop --group=<name>` and `remove --group=<name>` reach any group of this
  user, for example the one `cvd fleet` names in its message;
- `create`, `start`, `restart` and `powerwash` refuse: they need the
  group's state.

If even that fails, `cvd --group_name=virtuallte_<N> stop` (or `rm`) is
the plain cvd command, and `cvd reset -y` stops and forgets every group of
this user.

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

- **cuttlefish-base** (or cuttlefish-user) upgraded or reinstalled, within
  the package's line (another line is refused: `create` makes no farm and
  the dispatchers refuse every activated instance): every farm is stale.
  Running groups keep running, untouched; a program of a running group that
  restarts by itself is refused ("farm built for another cuttlefish-base"),
  never mixed with the old ones. `start`, `restart` and `powerwash` refuse
  a running group whose farm is stale; they never stop it. Stop each group
  as a whole (`cvd-virtuallte stop <N>`), then `cvd-virtuallte start <N>`,
  which refreshes the farm of the stopped group first (`restart` and
  `powerwash` of a stopped group do the same, then start it, and
  powerwash it); `cvd-virtuallte refresh <N>` only refreshes (for a raw
  `cvd start` afterwards, which otherwise fails naming the refresh). Before
  the farm changes, `start` checks the activation, the sound card, the
  plan with the Cuttlefish line, a test exchange on the farms' file system,
  and the farm's in-use lock (waited for up to 3 s, for programs still
  exiting); a refusal there changes nothing. The start's own checks run
  only after the refresh, at `cvd start`: the dispatchers' qualified-host
  check (`allow_unqualified_host`), the webRTC dispatcher's pairing and
  socket directory, and cvd's; a refusal there leaves the group stopped on
  its refreshed, current farm. The group keeps its disks and data
  ([farm.md](farm.md), "Refresh"). Not yet qualified with a real KVM boot
  across an upgrade.
- **cuttlefish-virtuallte** upgraded: the same, since farms carry the
  add-on's version. The activation files stay; the package's postinst runs
  the sync.
- **virtuallte** upgraded alone, or its UE restarted: no farm is stale
  (VirtualLTE's version is in no fingerprint) and nothing is refreshed. But
  the UE's restart removes and recreates its USB device, and the modem's
  MBIM backend does not reconnect: a group left running keeps a modem whose
  AT commands fail until the group restarts. So stop the group first, and
  start it after the UE is back ("Upgrading VirtualLTE alone", below).
- **A new host package** (`cvd fetch` again): recreate the group with the
  new `--host-tools` (its data is deleted). A refresh plans from the host
  package the farm records, so fetching again into the same directory
  might be taken by a refresh; that is **not tested, and not covered** by
  the upgrade procedure.
- `cvd-virtuallte gc` removes unused farms, and what an interrupted
  refresh left.

`refresh` refuses unless the whole group is stopped: `cvd fleet` shows
every instance `Stopped`, no process of this user runs for the instance
(one that cannot be read counts as running when its name could be a
program of the group; sshd's session process, ssh-agent or gpg-agent is
only noted), and no program holds the farm.

What the package's maintainer scripts do on install, upgrade, removal and
purge, with instances running, is in [packaging.md](packaging.md).

### Upgrading VirtualLTE alone

For each UE, with `<N>` the Cuttlefish instance activated on it and `<ue>`
its VirtualLTE instance (`/etc/virtuallte/<ue>.conf`):

1. The instance's user stops the group, as a whole:

   ```
   cvd-virtuallte stop <N>
   ```

2. The administrator stops the UE, installs the package and starts the UE
   (VirtualLTE's package starts and restarts no unit by itself):

   ```
   systemctl stop virtuallte@<ue>
   apt-get install -y ./virtuallte_<new version>_<arch>.deb
   systemctl start virtuallte@<ue>
   ```

   Follow VirtualLTE's own upgrade notes before the start: from the version
   with the durable USIM state on (0.3.1~nr6.1 has it), a UE whose USIM is
   not set up
   (`vlte usim setup-host`, then `migrate` or `provision`) starts but does
   not register, which Android shows as a modem without service.
3. The administrator checks that the modem is back under the same serial,
   and the activations:

   ```
   ls -l /dev/cuttlefish-virtuallte/
   cvd-virtuallte check
   ```

4. The user starts the group:

   ```
   cvd-virtuallte start <N>
   ```

The group keeps its disks and its userdata: `stop` and `start` delete
nothing, and no farm is refreshed (the farm is not stale). Do not use
`remove`, `powerwash` or `cvd rm`, which delete data. The activation file
does not change, as long as the UE keeps its `[device] serial=` and, with
`--audio-socket`, its `[voice] audio_socket=`. Nothing of
cuttlefish-virtuallte is reinstalled or rebuilt.

A group that was left running through the UE's restart is not damaged: stop
it and start it the same way. With `--audio-socket` alone the frontend
would reconnect, but the modem does not.

Not yet run on a host with a real KVM boot.

## Troubleshooting

Every error says what failed and the fix (`Fix: ...`). Exit statuses:

| Exit | `cvd-virtuallte` |
|---|---|
| 0 | done |
| 1 | failed (the message says why) |
| 2 | refused: the instance runs (activate, deactivate), or the sync refused |
| 3 | system error from the sync; `gc`: the farms directory was busy, try later |
| 4 | user commands: an activated instance ran the official programs and its group was stopped; administrator commands: another sync kept running |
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
- **"cvd's instance lock ... is unusable"** on `create`: something other
  than cvd's lock file is at `/var/tmp/cvd/lock/local-instance-<N>.lock`
  (a link, a FIFO, a directory, a file this user cannot read). Its owner,
  or root, removes it.
- **"cannot open /dev/snd/controlC<K>"** or the audio socket on `create` or
  `start`: the user lacks the group named in the message ("Call audio").
- **`cvd fleet failed`**: see "When cvd fleet fails".
- **`gc` exits 3**: a `create` was running; try again later.
- **No Internet over mobile data**: `systemctl status
  cuttlefish-virtuallte-data` says whether the service runs and why there is
  no mobile data ("Mobile data", above).

## Tests

The CLI's unit tests (`src/cli/unittest/`) run every command against fake
`/etc`, `/run`, `/dev`, `/proc` and a fake `cvd` that logs its calls, with
the real farm generator and sync; `cli_root_test` runs as root in the
second pass of `scripts/test.sh`. `src/cli/unittest/fleet-1.57.15.json` is
`cvd fleet`'s output from cvd 1.57.15, which the parser is tested on.
`src/data/unittest/data_test.py` runs the mobile data program against a fake
UE (VirtualLTE's control protocol on a real socket) and a fake `ip`.

`scripts/cli-integration.sh <bookworm|trixie> <arm64|amd64> [build dir]`
runs the release binaries with the official cuttlefish-base and
cuttlefish-user 1.57.15 in a throw-away container (network needed for apt):
activate as root, create from a host package laid out as `cvd fetch` lays
it out (with `fetcher_config.json`, `fetch.log`, `otatools/`,
`test_suites/`), status, the refusals, start up to the official
`assemble_cvd` (no images, no KVM), the flags `cvd start` passes to the
launcher (a host package without the substitution marker keeps its own
`cvd_internal_start`, a stand-in that logs them), a stale farm after reinstalling
cuttlefish-base, remove and gc, deactivate. Results go to
`out/cli-it-<release>-<arch>/`.

`scripts/coexistence-test.sh` runs a native group and a VirtualLTE group of
two users side by side with the installed packages, and
`scripts/lifecycle-test.sh` the package's install, upgrade and removal
under systemd ([packaging.md](packaging.md), "Tests of the package").

The units, the tmpfiles.d entry and the udev rule are checked with
`systemd-analyze verify`, `systemd-tmpfiles --create` and, from systemd 253
(trixie), `udevadm verify`; the sync unit was run under systemd on bookworm
and trixie. The rule's serial filter was run with `udevadm test` on both
releases (serials such as `ab,c`, `a/b`, `a b`, `..` are left alone). The
rule has not been tried with a VirtualLTE device plugged in.

