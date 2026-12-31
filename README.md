# cuttlefish-virtuallte

Run Android [Cuttlefish](https://github.com/google/android-cuttlefish)
instances on a [VirtualLTE](docs/compatibility.md#virtuallte) modem instead of
Cuttlefish's simulated one. Android then registers on a real or lab 4G/5G
core, with mobile data, SMS and IMS calls, call audio included.

The add-on installs next to the official `cuttlefish-base` and
`cuttlefish-user` packages and changes none of their files. It is enabled per
instance: the others keep running the official Cuttlefish.

```
 Android guest ── AT ── modem_simulator ── MBIM ── /dev/cdc-wdmN ─┐
       │                 (this add-on)                            │
       ├── call audio ── webRTC (patched) ── audio socket ────────┤ VirtualLTE UE ── gNB/eNB ── core
       │                                                          │ (separate package)
       └── mobile data ── cvd-mtap-NN ── routing ── wwanN ────────┘
```

## Requirements

| | |
|---|---|
| Host | Debian 12 or 13, amd64 or arm64, with KVM and Landlock |
| Cuttlefish | 1.57.15 (`cuttlefish-base` and `cuttlefish-user`) |
| Modem | the `virtuallte` package, 0.3.0 or later, with one configured UE per instance |

Used in the lab with Android guests: Debian 12, amd64, VirtualLTE 0.3.1, two
instances at once. Debian 13 and arm64 packages are only tested in containers.

## Quick start

With the packages installed ([installation](docs/installation.md)) and a
VirtualLTE UE `ue1` running:

```
# As root: attach instance 1 of user alice to the UE's modem
cvd-virtuallte activate 1 --user=alice \
    --mbim-device=/dev/cuttlefish-virtuallte/<UE serial> \
    --audio-socket=/run/virtuallte/ue1/audio.sock \
    --allow-unqualified-host

# As alice: create and start the instance
cvd-virtuallte create 1 --host-tools=$HOME/fetched/host_tools \
    --product-path=$HOME/fetched/images
cvd-virtuallte status
```

## Documentation

For users and administrators:

- [Installation](docs/installation.md): set up a host, upgrade, remove
- [Operations](docs/operations.md): activate and run instances, call audio,
  mobile data, troubleshooting

For developers:

- [Architecture](docs/architecture.md): how the parts fit together. Start here
- [Building](docs/building.md): build and test the modem, webRTC and packages
- [Packaging](docs/packaging.md): the Debian package, its tests, releasing
- Components: [activation and dispatchers](docs/activation.md),
  [farm](docs/farm.md), [sandbox](docs/sandbox.md),
  [webRTC patches](docs/webrtc-patch.md),
  [call audio state protocol](docs/call-audio-state.md)
- Reference: [compatibility](docs/compatibility.md),
  [instance configuration keys](docs/instance-config-keys.md),
  [known upstream issues](docs/known-upstream-issues.md),
  [webRTC licences](docs/licenses.md), [vendored sources](UPSTREAM.md)

## Licence

Apache-2.0 ([LICENSE](LICENSE), [NOTICE](NOTICE)). The webRTC binary links
other projects statically: see [docs/licenses.md](docs/licenses.md).
