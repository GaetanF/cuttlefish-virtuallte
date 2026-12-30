# Redeploying a Cuttlefish host with VirtualLTE

How to set up a Cuttlefish host that runs VirtualLTE instances, from a fresh
Debian 12 (bookworm) or 13 (trixie) installation, with nothing built on the
host: the official Cuttlefish packages and the Android images Cuttlefish
fetches, VirtualLTE's `virtuallte` package, and this add-on's
`cuttlefish-virtuallte` package.

## What is supported

**Nothing is qualified yet.** The packages are built and tested in
containers (below), never on a real Cuttlefish host with KVM, a booted
Android guest and a VirtualLTE modem. Until a combination is qualified in
the lab:

- every activation needs `--allow-unqualified-host`, and every start of a
  VirtualLTE instance logs a WARNING with the host's binaries' SHA-256
  ([compatibility.md](compatibility.md), "Until qualification");
- use it in the lab only.

| Debian | Arch | cuttlefish-base | Built | Tested | Qualified |
|---|---|---|---|---|---|
| 12 (bookworm) | arm64 | 1.57.15 | yes | in containers: install, reinstall, upgrade, rollback, remove, purge, under systemd; piuparts; a native and a VirtualLTE group side by side; no KVM, no guest, no modem | no |
| 13 (trixie) | arm64 | 1.57.15 | yes | the same | no |
| 12, 13 | amd64 | 1.57.15 | no: needs the native amd64 build host (`docs/building-amd64-native.md` in the source repository) | no | no |
| 12, 13 | arm64 (amd64 once built) | 1.57.15: NVENC at run time (`webRTC` encoding through `libcuda.so.1` and `libnvidia-encode.so.1`, opened with `dlopen`) | yes: the NVENC path is built in | no NVIDIA GPU in the test hosts: only the declarations' ABI (build), the binary's `dlsym` names and the software fallback without the libraries (package) | no |
| any | any | 1.58, 1.59 or later | no | refused by the package's Depends; 1.59.3 differs ([compatibility.md](compatibility.md), "1.59.3") | no |

**amd64.** No amd64 package exists yet. It is built on a dedicated native
amd64 Debian host, never on the Cuttlefish host
(`docs/building-amd64-native.md` in the source repository, which this
package does not ship); then this procedure
applies unchanged with `amd64` in the file names.

**Distribution.** No NVIDIA proprietary component is compiled in or
shipped (see [licenses.md](licenses.md)); no legal review was made. The
patched webRTC no longer compiles against NVIDIA's CUDA headers: it takes
the CUDA driver declarations from nv-codec-headers (MIT/Expat). It still loads NVIDIA's driver
libraries at run time when the host has them, for NVENC. Distribution
beyond the lab still waits for qualification (the table above).

## 1. The host

- Debian 12 or 13, amd64 or arm64, installed and up to date
  (`apt update && apt full-upgrade`, then a reboot).
- **KVM.** `ls -l /dev/kvm` must show a character device. On a VM, enable
  nested virtualisation on its hypervisor. On arm64, the host CPU and
  hypervisor must offer nested virtualisation to the VM.
- **Landlock.** The modem's sandbox needs it: `landlock` must appear in
  `/sys/kernel/security/lsm` (it does with Debian's own kernels). Otherwise
  add `lsm=landlock,` before the listed modules on the kernel command line
  ([sandbox.md](sandbox.md)).
- Disk: the Android images of each instance take tens of gigabytes in the
  user's home.

## 2. The official Cuttlefish packages

As root, the Cuttlefish APT repository and its signing key:

```
apt-get install -y ca-certificates curl gnupg
install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://us-apt.pkg.dev/doc/repo-signing-key.gpg \
  | gpg --dearmor -o /etc/apt/keyrings/cuttlefish.gpg
echo "deb [signed-by=/etc/apt/keyrings/cuttlefish.gpg] https://us-apt.pkg.dev/projects/android-cuttlefish-artifacts android-cuttlefish main" \
  > /etc/apt/sources.list.d/cuttlefish.list
apt-get update
apt-cache madison cuttlefish-base     # 1.57.15 must be listed
```

`android-cuttlefish` is the stable channel. Do not add the `-unstable` or
`-nightly` channels: their builds carry versions such as
`1.57~git202611170015.de4c8b97` and `1.59~git202612032038.b9bcd432`
(unstable) or `1.60.0~git202612090655.952871f4` (nightly), all outside the
add-on's line `>= 1.57.15~, << 1.58~`. Its Depends refuses them, and its
dispatchers and `cuttlefish-virtuallte-farm create` refuse them as well if
one is forced in.

Install 1.57.15 exactly, and hold it there:

```
apt-get install -y cuttlefish-base=1.57.15 cuttlefish-user=1.57.15
apt-mark hold cuttlefish-base cuttlefish-user
```

Without the hold, `apt full-upgrade` may remove `cuttlefish-virtuallte`
to reach a newer Cuttlefish ([packaging.md](packaging.md), "Dependencies").
Reboot once after this installation, as Cuttlefish's own instructions say
(its udev rules and groups).

## 3. VirtualLTE and the add-on

Copy the packages to the host with their `SHA256SUMS` files, and check them
before installing anything, in each directory that has a `SHA256SUMS`: the
add-on's release directory (`out/release/<date>/`, or the lab's copy of it),
and the top of VirtualLTE's lab release:

```
sha256sum -c SHA256SUMS                    # the add-on's release directory
sha256sum -c --ignore-missing SHA256SUMS   # VirtualLTE's, if only part was copied
```

Every line must say `OK`. Then, with the packages for the host's Debian
release and architecture (`deb12` for bookworm, `deb13` for trixie):

```
apt-get install -y \
  ./virtuallte_<version>_<arch>.deb \
  ./cuttlefish-virtuallte_<version>+deb<12|13>u<n>_<arch>.deb
```

Use `./` (or an absolute path): apt then installs the files and fetches
their dependencies. `virtuallte-tools` is recommended; the `-dbgsym`
packages are only for debugging. VirtualLTE's own configuration (its UE,
`ue.conf`, the USB gadget) is VirtualLTE's documentation.

The installation creates the system group `cuttlefish-virtuallte`, the
runtime directory `/run/cuttlefish-virtuallte`, enables and runs
`cuttlefish-virtuallte-sync.service`, and loads the udev rule for
VirtualLTE's modem. It changes no file of the official packages. It
prints a WARNING or a NOTE only when something needs the administrator
([packaging.md](packaging.md), "The sync at installation").

## 4. Users

Each user who runs instances needs Cuttlefish's groups and the add-on's,
then a new login:

```
adduser alice kvm
adduser alice cvdnetwork
adduser alice render
adduser alice cuttlefish-virtuallte
adduser alice audio        # call audio on an ALSA card (--audio-device)
adduser alice virtuallte   # call audio on VirtualLTE's socket (--audio-socket)
```

## 5. Activation (administrator)

Plug in (or start) the VirtualLTE UE. Its modem appears as
`/dev/cuttlefish-virtuallte/<serial>`, `<serial>` being the UE's
`[device] serial=`; its sound card in `/proc/asound/cards`. Then, as root,
for instance 3 of user alice:

```
cvd-virtuallte activate 3 --user=alice \
    --mbim-device=/dev/cuttlefish-virtuallte/<serial> \
    --audio-device=hw:CARD=<card id>,DEV=0 \
    --allow-unqualified-host
cvd-virtuallte check
```

`--allow-unqualified-host` is needed until a host build is qualified
(above). [operations.md](operations.md), "Activating an instance", gives
every option (`--audio-socket` instead of `--audio-device`,
`--sandbox=off`).

**Two or more UEs.** Each UE needs its own serial: two with the same serial
share one `/dev/cuttlefish-virtuallte/<serial>` link. Their sound cards are
named `Modem`, `Modem_1`, … in the order they appear, which changes from
boot to boot: give each card a fixed id with a local udev rule before
activating with `--audio-device`, as in [operations.md](operations.md),
"Call audio". That rule has not been tried on a device yet; check
`/proc/asound/cards` after a re-plug and a reboot.

The instance's mobile data then leave by its modem, with nothing more to do:
`cuttlefish-virtuallte-data.service` sees the activation
([operations.md](operations.md), "Mobile data").

## 6. Android images and the instance (user)

As the user, the images and host package, with `cvd fetch` (the official
`cvd`). The host package must be in a directory of its own:

```
cvd fetch --default_build=<branch>/<target> \
    --target_directory=$HOME/fetched --target_subdirectory=images
```

The host package is then in `$HOME/fetched/host_tools`, the images in
`$HOME/fetched/images` ([operations.md](operations.md), "Fetching"). Write
`$HOME`, not `~`: the shell does not expand `~` after `=`, and
`cvd-virtuallte` refuses it.

Create the instance's group and start it:

```
cvd-virtuallte create 3 --host-tools=$HOME/fetched/host_tools \
    --product-path=$HOME/fetched/images --nostart
cvd-virtuallte start 3
```

(`create` without `--nostart` starts it too.) The group is named
`virtuallte_3` and runs from a farm in
`~/.local/share/cuttlefish-virtuallte/farms`. Native instances are made with
`cvd` as usual, on instance numbers that are not activated; they never go
through the add-on.

## 7. Checks

```
cvd-virtuallte status                          # as the user
dpkg -V cuttlefish-base cuttlefish-user virtuallte cuttlefish-virtuallte
systemctl status cuttlefish-virtuallte-sync    # "status=0/SUCCESS"
journalctl -u cuttlefish-virtuallte-sync -b
```

- `status`: the group's state, `farm verified`, the activation `synced`,
  and for a running instance "instance locks: modem held, webRTC held".
  "activated but running native" means the official modem runs instead of
  ours: [operations.md](operations.md), "Troubleshooting".
- `dpkg -V` prints nothing: no file of the four packages was changed.
- The launcher's log (`cvd` shows its path) has the dispatcher's
  unqualified-host WARNING at every start, until qualification.

## 8. Upgrade and rollback

Before the upgrade, look for what this release refuses and earlier ones
accepted. The installed `cvd-virtuallte check` is the old one and does not
know these rules, so look by hand, as root:

```
grep -l '^mbim_device=/dev/cdc-wdm' /etc/cuttlefish-virtuallte/instance-*.conf
for s in $(sed -n 's/^audio_socket=//p' /etc/cuttlefish-virtuallte/instance-*.conf); do d=$(dirname "$s"); [ "$(realpath -m "$d")" = "$d" ] || echo "$d has a symbolic link on its path"; done
```

- An activation that names a kernel device (`mbim_device=/dev/cdc-wdm<N>`)
  makes the postinst's sync fail and that instance's dispatchers refuse:
  this release accepts only the per-serial MBIM link
  (`/dev/cuttlefish-virtuallte/<serial>`). Rewrite it with
  `cvd-virtuallte activate <N> --mbim-device=/dev/cuttlefish-virtuallte/<serial>
  ...` (its instance stopped).
- An `audio_socket` whose directory has a symbolic link on its path is
  refused by the webRTC dispatcher: point the activation at the resolved
  directory.

Or run the new `cvd-virtuallte check` right after the upgrade, before any
instance restarts, and correct what it reports.

Upgrade with the new package, checked as in step 3:

```
apt-get install -y ./cuttlefish-virtuallte_<new version>_<arch>.deb
```

Running instances keep running on the old binaries until stopped. If the
administrator changed an activation of a running instance meanwhile, the
installation still succeeds, with a WARNING ("status 2"): stop that
instance, then `cvd-virtuallte sync`. A group that runs is not disturbed,
and nothing in its farm changes; a program of it that restarts by itself
(`cvd restart` outside the CLI, `--restart_subprocesses`) is refused, so
that old and new versions never mix in one group. `cvd-virtuallte start`,
`restart` and `powerwash` refuse a running group whose farm is stale: they
never stop it. When convenient, each user stops each VirtualLTE group **as
a whole**, then starts it; its farm is refreshed in place to the new
version first, and the group keeps its disks and data:

```
cvd-virtuallte stop 3
cvd-virtuallte start 3       # refreshes the stopped group's farm, then starts it
```

Before it changes anything, `start` checks the activation, the sound card,
the plan of the new farm (with the Cuttlefish line), that the farms'
file system can exchange directories atomically, and the farm's in-use
lock; on a refusal the farm and the group are as they were. The start's
own checks (the qualified-host check, webRTC's pairing and socket
directory, cvd's) run after the refresh: a refusal there leaves the group
stopped on its refreshed farm. `cvd-virtuallte refresh 3` refreshes only,
before a raw `cvd start` (which otherwise fails, naming the refresh). See
[farm.md](farm.md), "Refresh".
A real KVM boot of a group across an upgrade and refresh is not yet
qualified: check the first one on each host.

**Rollback** to the previous package: install it the same way, with
`--allow-downgrades`:

```
apt-get install -y --allow-downgrades ./cuttlefish-virtuallte_<old version>_<arch>.deb
```

Farms made by that version and not refreshed since verify again. A farm
refreshed by the newer version records a `name` the older one does not
know: the older version refuses it, and has no refresh; recreate those
groups (`cvd rm` deletes their data). Keep the previous release directory
for that.

An upgrade of `virtuallte` alone refreshes no farm, but each group must be
stopped before its UE restarts and started after it, since the modem does
not reconnect to a recreated MBIM device: `cvd-virtuallte stop <N>`, the
`virtuallte` upgrade and the UE's restart, `cvd-virtuallte start <N>`. The
groups keep their data ([operations.md](operations.md), "Upgrading
VirtualLTE alone").

An upgrade of `cuttlefish-base` (after `apt-mark unhold`, only to a
version the add-on's Depends accepts) makes every farm stale as well:
restart each group the same way ([operations.md](operations.md),
"Upgrades"); a cuttlefish-base outside the add-on's Cuttlefish line is
refused by the refresh, as by `create`.

## 9. Removal

Each user first removes their VirtualLTE groups and farms:

```
cvd-virtuallte remove 3
cuttlefish-virtuallte-farm gc
```

Then root:

```
apt-get purge cuttlefish-virtuallte
```

`purge` also deletes the activation files and `/run/cuttlefish-virtuallte`,
unless a VirtualLTE instance still runs: then it leaves both, with a
WARNING. The `cuttlefish-virtuallte` group stays. Native instances and the
official packages are not concerned. [packaging.md](packaging.md), "Install,
upgrade, removal and purge with instances running", has every case.

## Troubleshooting

- A WARNING or NOTE during `apt-get install`: its text says what to do;
  the meanings are in [packaging.md](packaging.md), "The sync at
  installation".
- An instance refuses to start: the message ends with `Fix: …`;
  [operations.md](operations.md), "Troubleshooting".
- "cuttlefish-base <version> is installed, outside the Cuttlefish line":
  the installed cuttlefish-base is not 1.57.x (from 1.57.15), or dpkg
  cannot tell its version. `allow_unqualified_host` does not change this;
  install 1.57.15 again (step 2). `cvd-virtuallte check` shows the same
  ([compatibility.md](compatibility.md), "The Cuttlefish line").
- "not a flag that run_cvd v1.57.15 passes": the host's Cuttlefish is not
  1.57.15 ([compatibility.md](compatibility.md)).
- The modem exits with SIGSYS: [sandbox.md](sandbox.md), or
  `--sandbox=off` meanwhile.
- No `/dev/cuttlefish-virtuallte/<serial>`: the UE is not plugged in, its
  serial has characters other than `A-Z a-z 0-9 . _ -`, or it uses another
  USB vendor/product id ([operations.md](operations.md), "The modem's
  device").
- Known upstream problems kept as they are: [known-upstream-issues.md](known-upstream-issues.md).

## What was tested, and what not

In Debian containers on an arm64 host, with the official 1.57.15 packages
and VirtualLTE's lab package ([packaging.md](packaging.md), "Tests of the
package"): install, reinstall, upgrade, rollback, remove and purge under
systemd as PID 1, with a reboot; the same with a VirtualLTE modem process
running; piuparts; a native and a VirtualLTE group side by side with the
real `cvd`. Not tested: a real KVM boot of an Android guest, a real
VirtualLTE modem or sound card, the udev rule on a device, amd64; NVENC at
run time, as no test host has an NVIDIA GPU (the lab step: on a host with
an NVIDIA GPU and driver, start an instance with an AV1 stream and check in
the webRTC log that the NVENC encoder, not the software one, opened the
session, once with the official `cuttlefish-base` webRTC and once with
this package's, then compare); an
upgrade of `cuttlefish-base` within the line (the stable channel has no
1.57 version newer than 1.57.15), so the stale farms it should cause; the
step 8 with a real launcher and Android guest: the lifecycle test upgrades
with a stand-in modem running, sees a restart inside the group refused,
stops it, refreshes its farm with `cvd-virtuallte refresh` and starts the
modem again from it; `cvd-virtuallte start`, `restart` and `powerwash`
across an upgrade (refusal while running, refresh then start when
stopped) are unit-tested only; the
postinst's handling of the sync unit's exit statuses 3, 4 and 5 (its
`sync_meaning` texts): the tests reach statuses 0 to 2 through the unit, and
the CLI's texts for 0 to 5 are unit-tested, but nothing makes the sync fail
with 3, 4 or 5 under systemd. After a purge, the tests compare the names,
types, modes and owners of the files outside the homes, logs, caches and
dpkg's database, not their contents.
