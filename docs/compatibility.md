# Compatibility

The add-on depends on two other packages: a precise version of Cuttlefish, and
VirtualLTE.

## Cuttlefish

Our modem and webRTC are built for Cuttlefish **1.57.15**. They depend on the
arguments that `run_cvd` passes and on the configuration that `assemble_cvd`
writes, which change between versions.

### The Cuttlefish line

The supported range is `>= 1.57.15~` and `<< 1.58~`. The package's `Depends`
states it, and `create`, `check`, `status` and the dispatchers of activated
instances check it again. No option bypasses it. Other instances are not
checked.

Cuttlefish 1.59 is not supported: its `run_cvd` passes input devices to webRTC in
another way.

### The manifest

`/usr/lib/cuttlefish-virtuallte/compat/manifest.json` tells the dispatchers what
to accept. It is generated at build time from `compat/manifest.json.in` and the
vendored `run_cvd` sources:

| Key | Content |
|---|---|
| `cuttlefish_base` | the supported range |
| `argv_flags` | the arguments `run_cvd` 1.57.15 can pass to each program; any other is refused |
| `config_keys` | the configuration keys our programs need, with their types |
| `qualified_hosts` | SHA-256 of the official `assemble_cvd`, `modem_simulator`, `run_cvd` and `webRTC`, per architecture |

### Qualified hosts

A version number does not prove that the official binaries are the expected ones,
so an activated instance also compares their SHA-256 with `qualified_hosts`. The
list is empty for now: every activation needs `--allow-unqualified-host`, and
each start logs a warning with the four values.

To add a host build:

1. On that host, check that instances work with this version of the add-on.
2. Take the four values from the warning logged when an instance starts. They are
   the SHA-256 of these files in `<official_root>/bin`, where `official_root` is
   given by the farm's `.cfvl/farm.json`.

3. Add an entry to `compat/manifest.json.in`, update `qualified_hosts_status`,
   and release a package:

   ```json
   {"arch": "amd64", "cuttlefish_base": "1.57.15",
    "sha256": {"assemble_cvd": "...", "modem_simulator": "...",
               "run_cvd": "...", "webRTC": "..."}}
   ```

### Moving to another Cuttlefish version

```
scripts/compat-host-check.sh <release> <arch> <channel> \
    <cuttlefish-base version> <tag> <android-cuttlefish clone> <virtuallte .deb>
```

shows what changed: arguments, configuration keys, binaries. Then:

1. update the vendored sources ([UPSTREAM.md](../UPSTREAM.md)) and the range in
   `compat/manifest.json.in` and `debian/control`;
2. port the [webRTC patches](webrtc-patch.md#porting-to-another-cuttlefish-version);
3. check the parts of `cvd` that the [farm](farm.md) relies on: the substitution
   and the layout of group directories;
4. run all the tests, then a trial with an Android guest.

## VirtualLTE

VirtualLTE is the modem: the UE, its mobile stack and its USIM, seen by the host
as a USB MBIM modem. This package contains no part of it and does not start it.
They only share this interface:

| What | Value | VirtualLTE setting |
|---|---|---|
| Modem control | MBIM on a `cdc-wdm` device | |
| Voice calls | a vendor MBIM service, version 1: [voice contract](../src/modem/doc/virtuallte_voice_contract.md) | |
| Call audio | PCM over a `SOCK_SEQPACKET` socket, same contract | `[voice] audio_socket=`, `audio_socket_mode=` |
| Call audio, alternative | a sound card on the same USB device | |
| USB identity | `2c7c:0800`, product `Virtual MBIM Modem`, `bcdDevice` `0100` | `[usb] vid=`, `pid=` |
| USB serial | names `/dev/cuttlefish-virtuallte/<serial>` | `[device] serial=` |
| Mobile data address | the control socket `/run/virtuallte/<ue>/control.sock`, protocol v1 | |
| Access to the audio socket | the group `virtuallte` | |

The package requires `virtuallte (>= 0.3.0~)`. At run time, the modem reports
voice as unsupported if the voice service has another version. The udev rule
matches the whole USB identity: if VirtualLTE changes it, the rule must follow.

Upgrading VirtualLTE does not require refreshing farms, but instances must be
stopped first ([operations.md](operations.md#upgrade-or-restart-virtuallte)).
