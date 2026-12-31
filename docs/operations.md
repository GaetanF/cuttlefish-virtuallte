# Operations

Day-to-day use of `cvd-virtuallte`. To set up a host, start with
[installation.md](installation.md).

## Roles

| Who | Commands |
|---|---|
| Administrator (root) | `activate`, `deactivate`, `sync`, `check` |
| The instance's user (never root) | `create`, `start`, `stop`, `restart`, `powerwash`, `refresh`, `remove`, `status`, `gc` |

The administrator decides which instance number uses which modem, and for
which user. The user then owns the instance, its disks and its data, as with
`cvd`. The user must be in the groups `kvm`, `cvdnetwork`, `render` and
`cuttlefish-virtuallte`, plus `virtuallte` or `audio` for
[call audio](#call-audio).

## Activate an instance

```
cvd-virtuallte activate 1 --user=alice \
    --mbim-device=/dev/cuttlefish-virtuallte/deadbeef0001 \
    --audio-socket=/run/virtuallte/ue1/audio.sock \
    --allow-unqualified-host
```

| Option | Meaning |
|---|---|
| `<N>` | Cuttlefish instance number |
| `--user` | the only user allowed to run this instance |
| `--mbim-device` | the modem, as `/dev/cuttlefish-virtuallte/<serial>` |
| `--audio-socket` or `--audio-device` | [call audio](#call-audio): exactly one of them |
| `--sandbox=off` | run the modem without its [sandbox](sandbox.md), for diagnosis |
| `--allow-unqualified-host` | accept official Cuttlefish binaries that are not in the package's list of qualified builds. The list is empty for now, so this is always needed. It does not allow another Cuttlefish version |

Run `activate` again to change the settings, or `deactivate <N>` to go back to
the official modem. Both need the instance to be stopped. The settings are
stored in `/etc/cuttlefish-virtuallte/instance-<N>.conf`; after editing one by
hand, run `cvd-virtuallte sync`.

`cvd-virtuallte check` changes nothing and reports problems: invalid
activations, an unsupported Cuttlefish version, a user missing from the group
`cuttlefish-virtuallte`, absent modems. It does not check the other groups.

## The modem's device

A udev rule creates `/dev/cuttlefish-virtuallte/<serial>` for each VirtualLTE
modem, gives it to the group `cuttlefish-virtuallte`, and tells ModemManager to
leave it alone. `/dev/cdc-wdmN` names are refused because they change with the
plug order.

- Each UE needs its own serial, made of `A-Z a-z 0-9 . _ -`.
- The rule matches VirtualLTE's default USB ids (`2c7c:0800`). For a UE with
  another `[usb] vid=` or `pid=`, copy
  `/usr/lib/udev/rules.d/72-cuttlefish-virtuallte.rules` to
  `/etc/udev/rules.d/` and change the ids there.

## Call audio

**VirtualLTE's audio socket** (`--audio-socket`) is the recommended transport.
Give it the path set by `[voice] audio_socket=` in the UE's configuration. The
user must be in the group `virtuallte`. The socket's directory must belong to
root or to the user, not be writable by anyone else, and have no symbolic link
in its path.

**The modem's USB sound card** (`--audio-device`) is an alternative that has
not been tried with an Android guest. The user must be in the group `audio`.
Name the card by its id, never by its index:

```
cat /proc/asound/cards
cvd-virtuallte activate 1 ... --audio-device=hw:CARD=Modem,DEV=0
```

The card must be on the same USB device as the modem, otherwise the instance
refuses to start. With several UEs, the ids `Modem`, `Modem_1`... depend on the
plug order. Set fixed ones with a udev rule:

```
SUBSYSTEM=="sound", KERNEL=="card*", ATTRS{idVendor}=="2c7c", ATTRS{idProduct}=="0800", ATTRS{serial}=="deadbeef0001", ATTR{id}="VLTEue1"
```

## Mobile data

`cuttlefish-virtuallte-data.service` routes the mobile data of every activated
instance through its own modem. The package enables it, and it has no
settings: it follows activations, UE restarts and address changes by itself. It
handles instances 1 to 999.

For instance N it:

- gives the modem's network interface (`wwan0`...) the IPv4 address of the UE's
  data session;
- routes what comes from `cvd-mtap-<NN>` through that interface, with a rule
  of priority 14600+N and a routing table 14600+N.

Without a data session, the instance has no mobile data: while the service runs,
traffic never falls back to the host's own connection. When the service is
stopped, it does. Only IPv4 is handled.

```
journalctl -u cuttlefish-virtuallte-data       # one line per change, with the reason
ip rule; ip route show table 14601             # instance 1
```

While the service runs, it owns the IPv4 addresses of these interfaces and
removes any other. To use the host's connection instead, as a standard
Cuttlefish instance does:

```
systemctl disable --now cuttlefish-virtuallte-data
```

## Run an instance

```
cvd-virtuallte create 1 --host-tools=<dir> --product-path=<dir>
cvd-virtuallte status
cvd-virtuallte stop 1
cvd-virtuallte start 1
```

| Command | Effect | Android data |
|---|---|---|
| `create <N>` | creates the group `virtuallte_<N>` and starts it, unless `--nostart` | new |
| `start`, `stop` | as `cvd` | kept |
| `restart <N>` | restarts a running instance | kept |
| `refresh <N>` | updates a stopped group after an upgrade; `start` does it too | kept |
| `powerwash <N>` | factory reset of a running instance | **deleted** |
| `remove <N>` | removes the group | **deleted** |
| `status [<N>]` | group state, activation, locks | |
| `gc` | removes unused host tool directories | |

Use these commands rather than `cvd` for an activated instance. They check the
setup before starting, and stop the group if the official modem was started by
mistake.

### Fetching

`--host-tools` must contain the host package only, without the images:

```
cvd fetch --default_build=<branch>/<target> \
    --target_directory=$HOME/fetched --target_subdirectory=images
```

puts the host tools in `$HOME/fetched/host_tools` and the images in
`$HOME/fetched/images`. Write `$HOME`, not `~`, after an `=`.

Keep these directories as long as the group exists: it runs from them. For a new
Android build, fetch into another directory, `remove` the group, which **deletes
its data**, then `create` it again.

### Flags passed to cvd

`create` and `start` accept these launch flags as `--name=value`. With
`create --nostart`, give them to `start` instead.

`blank_data_image_mb`, `blank_sdcard_image_mb`, `bootloader`, `console`,
`cpus`, `data_policy`, `dpi`, `extra_bootconfig_args`, `extra_kernel_cmdline`,
`gpu_mode`, `guest_enforce_security`, `initramfs_path`, `kernel_path`,
`memory_mb`, `refresh_rate_hz`, `report_anonymous_usage_stats`,
`restart_subprocesses`, `resume`, `setupwizard_mode`, `use_overlay`,
`use_sdcard`, `vhost_net`, `vm_manager`, `webrtc_device_id`, `x_res`, `y_res`

`stop` accepts `clear_instance_dirs` and `wait_for_launcher_seconds`;
`restart` and `powerwash` accept `boot_timeout` and `wait_for_launcher`. Other
flags are refused.

## Upgrade or restart VirtualLTE

The modem does not reconnect when its UE restarts. Stop the instance first:

```
cvd-virtuallte stop 1                                # user
systemctl stop virtuallte@ue1                        # root
apt-get install -y ./virtuallte_<version>_<arch>.deb # root, for an upgrade
systemctl start virtuallte@ue1                       # root
cvd-virtuallte check                                 # root
cvd-virtuallte start 1                               # user
```

Android's data and the activation are kept. Read VirtualLTE's own upgrade notes
too: some versions need a USIM migration before the UE registers.

## Troubleshooting

Error messages end with `Fix:` and the action to take. Start with:

```
cvd-virtuallte check                             # root
cvd-virtuallte status                            # user
journalctl -b -u cuttlefish-virtuallte-sync -u cuttlefish-virtuallte-data
```

| Symptom | Cause and fix |
|---|---|
| No `/dev/cuttlefish-virtuallte/<serial>` | The UE is not running, its serial has other characters than `A-Z a-z 0-9 . _ -`, or its USB ids were changed ([The modem's device](#the-modems-device)) |
| Android shows no service | Check the UE first, with VirtualLTE's tools. If it was restarted while Android ran, stop and start the instance |
| No mobile data | `systemctl status cuttlefish-virtuallte-data` gives the reason. A strict reverse path filter (`net.ipv4.conf.all.rp_filter=1`) also blocks it: use 0 or 2 |
| "changed since the last sync" | An activation was edited by hand: `cvd-virtuallte sync` |
| "farm built for another cuttlefish-base" or "cuttlefish-virtuallte" | A package was upgraded: `cvd-virtuallte stop <N>`, then `start <N>` |
| "outside the Cuttlefish line" | The installed Cuttlefish is not 1.57.15 or a later 1.57: reinstall it ([installation.md](installation.md)) |
| "activated but running native" | The group was started with `cvd --host_substitutions`. Stop it, run `cvd-virtuallte refresh <N>`, and start it with `cvd-virtuallte`. Do not remove the group as the message suggests: that deletes its data |
| "instance N is running" on `activate` | Stop the instance as its user. The message names any other process to stop |
| "already belongs to a cvd group" on `create` | Another group uses this instance number: remove it or choose another number |
| "cannot open" the audio socket or `/dev/snd/controlC*` | The user is not in the group named by the message, or has not logged in again |
| "cvd's instance lock ... is unusable" | Something other than a lock file is at `/var/tmp/cvd/lock/local-instance-<N>.lock`: its owner or root removes it |
| The modem dies with `SIGSYS` | The sandbox refused a system call ([sandbox.md](sandbox.md#diagnosing-a-sigsys)). Activate with `--sandbox=off` meanwhile |

### When cvd fleet fails

`cvd fleet` fails as soon as one of the user's groups is in a bad state, and
`create`, `start`, `restart`, `powerwash` and `refresh` then refuse to run. `stop` and `remove` still work; use
`--group=<name>` for a group that is not named `virtuallte_<N>`. As a last
resort, `cvd reset -y` removes **all** of the user's groups and their data.

### Exit statuses

| Status | Meaning |
|---|---|
| 0 | done |
| 1 | failed; the message says why |
| 2 | administrator commands: refused because the instance is running |
| 3 | system error; for `gc`, busy: try again later |
| 4 | user commands: the official modem was running, the group was stopped. Administrator commands: another sync is running |
| 5 | administrator command run as a user, or the reverse |
| 64 | wrong arguments |

`cvd-virtuallte(1)` is the command reference.
