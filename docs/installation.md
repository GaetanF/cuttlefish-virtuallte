# Installation

Set up a host that runs Cuttlefish instances on VirtualLTE modems. Nothing is
built on the host. To build the packages, see [building.md](building.md).

## 1. Prepare the host

- Debian 12 (bookworm) or 13 (trixie), amd64 or arm64, up to date.
- KVM: `/dev/kvm` exists. In a VM, enable nested virtualisation.
- Landlock: `cat /sys/kernel/security/lsm` contains `landlock`. This is the
  default on Debian. Otherwise add `lsm=landlock,...` to the kernel command
  line, keeping the modules already listed.
- Disk: tens of gigabytes per instance, in the user's home.

## 2. Install Cuttlefish 1.57.15

As root:

```
apt-get install -y ca-certificates curl gnupg
install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://us-apt.pkg.dev/doc/repo-signing-key.gpg \
  | gpg --dearmor -o /etc/apt/keyrings/cuttlefish.gpg
echo "deb [signed-by=/etc/apt/keyrings/cuttlefish.gpg] https://us-apt.pkg.dev/projects/android-cuttlefish-artifacts android-cuttlefish main" \
  > /etc/apt/sources.list.d/cuttlefish.list
apt-get update
apt-get install -y cuttlefish-base=1.57.15 cuttlefish-user=1.57.15
apt-mark hold cuttlefish-base cuttlefish-user
reboot
```

The hold matters: without it, `apt full-upgrade` may remove
`cuttlefish-virtuallte` to install a newer Cuttlefish. Use the stable channel
shown here; the `-unstable` and `-nightly` versions are refused.

## 3. Install VirtualLTE and the add-on

Take the packages for the host's release (`deb12` or `deb13`) and architecture from
the releases of each project, with their `SHA256SUMS`:

```
sha256sum -c --ignore-missing SHA256SUMS
apt-get install -y \
  ./virtuallte_<version>_<arch>.deb \
  ./cuttlefish-virtuallte_<version>_<arch>.deb
```

Then configure and start one VirtualLTE UE per instance, following
VirtualLTE's documentation. For this add-on, each UE needs:

- its own `[device] serial=`, made of letters, digits, `.`, `_` and `-`;
- `[voice] audio_socket=`, for call audio, for example
  `/run/virtuallte/ue1/audio.sock`.

Check that the modems are there:

```
ls -l /dev/cuttlefish-virtuallte/      # one link per UE, named after its serial
```

## 4. Prepare the user

```
for g in kvm cvdnetwork render cuttlefish-virtuallte virtuallte; do adduser alice $g; done
```

The user must log in again. `virtuallte` gives access to the call audio
socket.

## 5. Activate an instance

As root, for instance 1 of user alice:

```
cvd-virtuallte activate 1 --user=alice \
    --mbim-device=/dev/cuttlefish-virtuallte/<serial> \
    --audio-socket=/run/virtuallte/ue1/audio.sock \
    --allow-unqualified-host
cvd-virtuallte check
```

`--allow-unqualified-host` is currently always needed
([operations.md](operations.md#activate-an-instance)).

## 6. Create and start the instance

As alice. The host tools and the images must be in separate directories:

```
cvd fetch --default_build=<branch>/<target> \
    --target_directory=$HOME/fetched --target_subdirectory=images
cvd-virtuallte create 1 --host-tools=$HOME/fetched/host_tools \
    --product-path=$HOME/fetched/images
cvd-virtuallte status
```

Keep `$HOME/fetched`: the instance runs from it.

`status` must show the farm verified, the activation synced and both instance
locks held. Android should then register and have mobile data. If not, see
[Troubleshooting](operations.md#troubleshooting).

## Upgrade

Instances keep running on the old version until they are stopped. For each
one, its user runs:

```
cvd-virtuallte stop 1
```

then root installs the new package:

```
apt-get install -y ./cuttlefish-virtuallte_<new version>_<arch>.deb
cvd-virtuallte check
```

and the user starts the instance again:

```
cvd-virtuallte start 1
```

Android's data is kept. If an instance was left running during the upgrade,
stop it as a whole and start it again: it cannot be restarted in place.

To go back, install the previous package with `--allow-downgrades`. If the
older version refuses the group's farm because of an unknown key `name`, that
group must be recreated, which deletes its data.

To upgrade VirtualLTE, see
[operations.md](operations.md#upgrade-or-restart-virtuallte).

## Remove

Each user first removes their instances, which deletes their data:

```
cvd-virtuallte remove 1
```

then root:

```
apt-get purge cuttlefish-virtuallte
```

`apt-get remove` keeps the activation files; `purge` deletes them,
unless a VirtualLTE instance still runs. The official Cuttlefish packages are not affected.
