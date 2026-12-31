# Architecture

How the add-on makes one Cuttlefish instance use a VirtualLTE modem while the
official packages and the other instances stay unchanged.

## The problem

The official `run_cvd` starts two programs from the group's host tools
directory: `bin/modem_simulator`, the simulated modem, and `bin/webRTC`, the
display and audio frontend. It has no option to replace either. The add-on
needs its own version of both, for some instances only.

## The parts

| Part | Role | Source |
|---|---|---|
| Farm | a private host tools directory for a group: links to the official files, except `bin/modem_simulator` and `bin/webRTC`, which lead to the dispatchers ([farm.md](farm.md)) | `src/farm/` |
| Dispatchers | decide, per instance, whether to execute the official program or ours ([activation.md](activation.md)) | `src/dispatch/` |
| Sync | creates the lock files that match the activation files ([activation.md](activation.md#locks)) | `src/dispatch/sync*` |
| Modem | Cuttlefish's `modem_simulator` with an MBIM backend: translates Android's AT commands into MBIM requests ([external_modem.md](../src/modem/doc/external_modem.md)) | `src/modem/` |
| Sandbox | restricts the modem process with Landlock and seccomp ([sandbox.md](sandbox.md)) | `src/sandbox/` |
| webRTC | Cuttlefish's frontend, patched to carry call audio ([webrtc-patch.md](webrtc-patch.md)) | `patches/` |
| Mobile data service | gives the modem's network interface its address and routes the instance's data through it ([operations.md](operations.md#mobile-data)) | `src/data/` |
| CLI | `cvd-virtuallte`, which drives all of the above and `cvd` ([operations.md](operations.md)) | `src/cli/` |

The modem itself, VirtualLTE, is a separate package. The interface between the
two is described in [compatibility.md](compatibility.md#virtuallte).

## Starting an instance

1. The administrator runs `cvd-virtuallte activate`. It writes
   `/etc/cuttlefish-virtuallte/instance-<N>.conf` and runs the sync.
2. The user runs `cvd-virtuallte create`. It builds a farm from the fetched
   host tools and calls `cvd create --host_path=<farm>`.
3. `run_cvd` starts `<farm>/bin/modem_simulator`, which is the dispatcher. The
   dispatcher finds the activation file, checks the host, takes the instance
   and device locks, then replaces itself with our modem (`execve`). `webRTC`
   goes the same way.
4. The modem sandboxes itself and opens the MBIM device.
5. The mobile data service sees the activation, asks VirtualLTE for the UE's
   address and sets up the route.

Without an activation file, the dispatcher executes the official program with
the same arguments, environment and descriptors.

## Design rules

Keep these when changing the code:

- **No official file is modified**, diverted or replaced.
- **Never fall back silently.** If an activated instance cannot run our
  programs, it fails with an explicit error. It never runs the official modem
  instead, and while the mobile data service runs, its data never leaves by the
  host's own connection.
- **Every error says what failed and how to fix it** (`ERROR: ... Fix: ...`).
- **A running instance is never disturbed** by an upgrade, a sync or a
  garbage collection, except for a short interruption of mobile data when the
  package is upgraded.
- **Root decides, the user runs.** Activation files and lock files belong to
  root. Groups, farms and disks belong to the user.
- **One Cuttlefish line per release.** The programs depend on what `run_cvd`
  passes them ([compatibility.md](compatibility.md)).

## Source layout

| Path | Content |
|---|---|
| `src/modem/` | the modem: imported Cuttlefish code and our MBIM backend |
| `src/cuttlefish/` | our headers that the modem includes under upstream paths |
| `src/seam/` | the few upstream functions the modem needs |
| `src/config/` | reader of the instance configuration |
| `src/dispatch/`, `src/farm/`, `src/cli/`, `src/sandbox/`, `src/data/` | the parts above, with their tests in `unittest/` |
| `third_party/` | Cuttlefish library subset and Abseil |
| `patches/webrtc-compat/`, `patches/webrtc/` | webRTC patches, applied in this order |
| `patches/reference/` | original changes the add-on derives from; not applied |
| `build/` | Dockerfiles, webRTC lockfile and licence inventory |
| `compat/`, `cmake/` | compatibility manifest and its generator |
| `packaging/`, `debian/` | systemd, udev and tmpfiles.d files, Debian package |
| `scripts/` | build and test scripts |

[UPSTREAM.md](../UPSTREAM.md) records where each imported file comes from and
how it was changed.
