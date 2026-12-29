# Host-artifact compatibility

Our modem and webRTC are built against Cuttlefish **v1.57.15** (`de4c8b9`):
the arguments its `run_cvd` passes them, and the instance configuration its
`assemble_cvd` writes. The `cuttlefish-base` version alone does not prove
that the host runs those: a rebuilt or locally patched package can carry
the same version, and a fetched host package does not come from the deb at
all. So before an **activated** instance runs our binaries, its dispatcher
checks the host against a manifest shipped with the add-on. Native instances
are not checked: they run the official binaries as they are.

## The manifest

`/usr/lib/cuttlefish-virtuallte/compat/manifest.json`, generated at build
time (CMake target `compat-manifest`, script
`cmake/generate-compat-manifest.cmake`) from `compat/manifest.json.in` and
the vendored run_cvd v1.57.15 sources
`third_party/cuttlefish/cuttlefish/host/commands/run_cvd/launch/{modem,streamer}.cpp`.

| Key | Content |
|---|---|
| `schema` | 1 |
| `comment` | free text |
| `upstream` | `repository`, `tag` (`v1.57.15`), `commit` |
| `cuttlefish_base` | `min_version` (`1.57.15~`), `below_version` (`1.58~`): the version range the package's `Depends` should state |
| `qualified_hosts_status` | free text; "to fill at qualification" while the list is empty |
| `qualified_hosts` | the qualified host builds: `[{"arch": "arm64", "cuttlefish_base": "1.57.15", "sha256": {"assemble_cvd": "…", "modem_simulator": "…", "run_cvd": "…", "webRTC": "…"}, "comment": "…"}]`. **Empty**: no combination is qualified yet. |
| `argv_flags` | per program (`modem_simulator`, `webRTC`): `source` (upstream file) and `flags`, every flag name run_cvd v1.57.15 can pass it |
| `config_keys` | per reader (`modem_simulator`, `webRTC`, `dispatcher`): the instance configuration keys it reads, `{"key": "instances.<id>.ril_ipaddr", "type": "string"}`; `<id>` is the instance number; types `string`, `integer`, `unsigned`, `boolean` |

Every key except `comment` and `qualified_hosts_status` is required, and
unknown keys are refused.

### argv flags

Extracted from every `"-<flag>="` or `"--<flag>="` literal in the
`AddParameter` calls that build each command, conditional ones included, so
that the set holds whatever the instance's configuration (mouse, gamepad,
audio, custom actions):

- `modem_simulator` (`launch/modem.cpp`, `cmd`): `server_fds`, `sim_type`.
- `webRTC` (`launch/streamer.cpp`, `webrtc`, `webrtc_cmd`, and `cmd` in
  `StreamerSockets::AppendCommandArguments`, which is given the webRTC
  command): `action_servers`, `audio_server_fd`, `client_dir`, `command_fd`,
  `confui_in_fd`, `confui_out_fd`, `frame_server_fd`, `gamepad_fd`,
  `kernel_log_events_fd`, `keyboard_fd`, `mouse_fd`, `multitouch`,
  `rotary_fd`, `sensors_fd`, `switches_fd`, `touch_fds`.

The commands of the signaling proxy (`sig_proxy`) and of custom action
servers (`command`) are not webRTC's and are not read. `dispatch_unit_test`
checks the generated sets against these lists, so a change of the vendored
sources or of the extraction shows.

### Config keys

The keys our code reads, with the type it needs:

- `modem_simulator`: `root_dir`, `instances.<id>.modem_simulator_host_id`,
  `ril_ipaddr`, `ril_prefixlen`, `ril_gateway`, `ril_dns`
  ([instance-config-keys.md](instance-config-keys.md));
- `webRTC` (the patch's addition): `instances.<id>.enable_audio`;
- `dispatcher`: `instances.<id>.enable_audio`,
  `instances.<id>.enable_modem_simulator` (boolean) and
  `instances.<id>.modem_simulator_instance_number` (integer), which the
  dispatchers require to be true, true and 1 (docs/activation.md). assemble_cvd
  v1.57.15 sets both for every instance (`flags.cc:1030-1035`).

## Checks at dispatch

For an activated instance, in the order of `docs/activation.md`:

0. **the Cuttlefish line**: the installed `cuttlefish-base` must be within
   the manifest's `cuttlefish_base` range (below, "The Cuttlefish line").
   Outside it, or when its version cannot be read, the dispatcher refuses,
   whatever the activation file says.
1. **argv**: every argument after `argv[0]` must be `-<flag>[=…]` or
   `--<flag>[=…]` with a flag of the program's set. Anything else, a
   positional argument included, is an error: the host's run_cvd is not the
   one we were built against. The validated build's own flags,
   `-call_audio_state_fd` and `-modem_call_audio_state_fd`, are in neither
   set, so a modified run_cvd is refused too.
2. **config keys**: every key of the program's list and of `dispatcher` must
   be in the instance configuration with its type, or it is an error.
3. **host build**: the SHA-256 of the official `assemble_cvd`,
   `modem_simulator`, `run_cvd` and `webRTC` (under the farm's
   `official_root/bin`, links followed) must equal those of one
   `qualified_hosts` entry of the dispatcher's architecture. Otherwise:
   - with `allow_unqualified_host=false` (the default): an error giving the
     four SHA-256 and the farm's fingerprint;
   - with `allow_unqualified_host=true` in the instance's activation file:
     one WARNING line with the same, and the instance runs.

A cuttlefish-base changed under an existing farm is caught earlier, in
both modes, by the farm's stamps of the official binaries
([farm.md](farm.md), "Stale farms").

### The Cuttlefish line

The manifest's `cuttlefish_base` range (`>= 1.57.15~, << 1.58~`) is the
Cuttlefish line this package is built for. The package's `Depends` holds
it at installation; since a `dpkg --force-depends`, a broken upgrade or an
`apt-mark unhold` can still put another line under the package, three
programs check it again at run time, with dpkg's version order:

- the dispatchers, for an activated instance, before any other check;
- `cuttlefish-virtuallte-farm create` (and so `cvd-virtuallte create`): no
  farm is made for another line;
- `cvd-virtuallte check` and `status`, which print the installed version
  and whether it is within the line.

The version is the one `dpkg-query -W cuttlefish-base` reports as
installed. Outside the range, or when it cannot be read (not installed,
half-installed, dpkg-query missing or failing, or dpkg-query giving no
complete answer within 5 s or writing more than 4 KiB, in which case it is
killed and the message names that bound), they refuse; the message
names the installed version and the range. `allow_unqualified_host` does
not apply: it accepts a host build that is not in `qualified_hosts` within
this line, never another line. A native instance is not checked: it runs
the official binaries only, as it would without this package.

The fingerprint covers those four binaries only. Our webRTC also serves the
official web client (`-client_dir=<farm>/usr/share/webrtc/assets`, links to
the official tree): a host whose assets differ, with the same four binaries,
passes as qualified. A later schema may add a digest of the assets tree.

Hashing reads the four files at every activated start of each program:
about 190 MB/s on the arm64 build host, some 0.3 s for 60 MB of official
binaries. amd64 is not measured.

## Until qualification

`qualified_hosts` is empty, so every host is unqualified. The lab runs its
VirtualLTE instances with `allow_unqualified_host=true` in their activation
files, and each start logs the WARNING with the host's SHA-256. Those are
the values to record at qualification.

## Filling the list after qualification

For each qualified combination (one `cuttlefish-base` build and
architecture, tested with this add-on build):

1. On the qualified host, take the SHA-256 the dispatcher logged, or compute
   them:

   ```
   cd /usr/lib/cuttlefish-common/bin
   sha256sum assemble_cvd modem_simulator run_cvd webRTC
   ```

   or from the package itself: `dpkg-deb -x cuttlefish-base_<ver>_<arch>.deb x`
   and the same command in `x/usr/lib/cuttlefish-common/bin`.
2. Add an entry to `qualified_hosts` in `compat/manifest.json.in`:

   ```json
   "qualified_hosts": [
     {"arch": "arm64", "cuttlefish_base": "1.57.15",
      "sha256": {"assemble_cvd": "<hex>", "modem_simulator": "<hex>",
                 "run_cvd": "<hex>", "webRTC": "<hex>"},
      "comment": "qualified <date>, <report>"}
   ],
   ```

   and change `qualified_hosts_status` to say what is qualified.
3. Rebuild and release the package. Instances on that host then start
   without the warning, and `allow_unqualified_host=true` can be removed
   from their activation files.
4. Record the combination as qualified in the built / tested / qualified
   matrix of `docs/building.md`.

A new `cuttlefish-base` build (a security update with the same version, for
instance) changes the SHA-256: it is unqualified until added the same way.

## Checking another Cuttlefish line

```
scripts/compat-host-check.sh <bookworm|trixie> <arm64|amd64> <channel> \
    <cuttlefish-base version> <upstream tag> <upstream clone> <virtuallte .deb>
```

In a clean Debian container, it installs that line's official
`cuttlefish-base` and `cuttlefish-user` from the Cuttlefish APT repository
(`<channel>`: `android-cuttlefish`, `android-cuttlefish-unstable` or
`android-cuttlefish-nightly`), tries to install this package, then forces it
in (`dpkg --force-depends`) and compares:

- the argv flags the tag's run_cvd passes: `cmake/generate-compat-manifest.cmake`
  run on the tag's `launch/modem.cpp` and `launch/streamer.cpp`, against
  this package's manifest; then the dispatchers, run as run_cvd runs them,
  with each new flag;
- the configuration keys our programs read, by name in the tag's
  `cuttlefish_config.cpp` and `cuttlefish_config_instance.cpp` (a real
  configuration needs `assemble_cvd` and images; types are not checked);
- the SHA-256 of the four fingerprinted binaries, against 1.57.15's;
- the abstract monitor socket lengths of
  [known-upstream-issues.md](known-upstream-issues.md), by the lines of the
  tag's `common/libs/fs/fd.cc`.

Results go to `out/compat-<tag>-<release>-<arch>/`. It declares nothing
supported: a line is supported once a package is built for it and the
combination is qualified.

## 1.59.3: not supported

Checked on 2026-12-09, arm64, on bookworm and on trixie (the same results
on both), with the official
`cuttlefish-base`/`cuttlefish-user` `1.59~git202612032038.b9bcd432` of the
`android-cuttlefish-unstable` channel (upstream `v1.59.3`, `b9bcd43`; the
stable channel has no 1.58 or 1.59 build). **Not supported.** Differences:

- **The package's Depends refuses it.** `apt-get install` of this package
  on that host stops (exit 100) with:

  ```
   cuttlefish-virtuallte : Depends: cuttlefish-base (< 1.58~) but 1.59~git202612032038.b9bcd432 is to be installed
  E: Unable to correct problems, you have held broken packages.
  ```

  The same channel's build of v1.57.15 itself, `1.57~git202611170015.de4c8b97`,
  is refused too: it sorts below `1.57.15~`. Only the stable channel's
  `1.57.15` is accepted.
- **argv, webRTC: incompatible.** v1.59.3's run_cvd passes input devices
  by socket path instead of descriptor. New flags: `gamepad_server_path`,
  `keyboard_server_path`, `mouse_server_path`, `rotary_server_path`,
  `switches_server_path`, `touch_server_paths`, `tuner_pcm_socket_path`.
  No longer passed: `confui_in_fd`, `confui_out_fd`, `gamepad_fd`,
  `keyboard_fd`, `mouse_fd`, `rotary_fd`, `switches_fd`, `touch_fds`. Our
  webRTC is v1.57.15's and does not know the new ones; forced onto that host,
  each of them would be refused by the argv check ("is not a flag that
  run_cvd v1.57.15 passes to webRTC").
- **argv, modem: the same** two flags (`server_fds`, `sim_type`).
- **Refused at run time, whatever the activation file says.** Forced onto
  that host, `cuttlefish-virtuallte-farm create` makes no farm, and both
  dispatchers refuse an activated instance before the argv check, with
  `allow_unqualified_host=true` as without it ("cuttlefish-base
  1.59~git202612032038.b9bcd432 is installed, outside the Cuttlefish line
  …; allow_unqualified_host does not apply"; "The Cuttlefish line" above).
  `cvd-virtuallte check` reports the same.
- **Configuration keys:** every key our programs read is still named in
  v1.59.3's config sources (`root_dir`, `modem_simulator_host_id`,
  `ril_ipaddr`, `ril_prefixlen`, `ril_gateway`, `ril_dns`, `enable_audio`,
  `enable_modem_simulator`, `modem_simulator_instance_number`). Their types
  and values were not checked: that needs a configuration written by
  v1.59.3's `assemble_cvd`.
- **Binaries:** all four fingerprinted binaries differ from 1.57.15's
  (arm64 SHA-256):

  | Binary | 1.59~git202612032038.b9bcd432 | 1.57.15 |
  |---|---|---|
  | `assemble_cvd` | `bbfda20eff8d56757746b34c25ca402885332a41c0552bfe4d3490b4260f29d6` | `fc10cd2ab430bc791dfaeaf611ed99d73619c65bafcdd3943ddde9e598f5e02f` |
  | `modem_simulator` | `e91eed618caa3a4a699c90cf664cd920c7e3744c5beda25958e6a6f70aef5084` | `65458736ce7291318aaba5bda4306adf9b566d4e7fbf5c2e17ee7ff1b4252a26` |
  | `run_cvd` | `aeb91bcaa0902f1d9bfb0c99ef04381a0c2d2bc374e0cfdeafe85bdf43e745f4` | `664b21d6172141b7d4d56ed647bbe1eb7858624c006f76725536fe416a35d811` |
  | `webRTC` | `d2a35258f9d7a7537517d210a51539cd0207158115d3b66b89cca8d3c5359b53` | `2b9fd0d2e57c8c9496498099375f4717141550e9066ae648f08a311a03f0389e` |

  Neither is qualified (`qualified_hosts` is empty).
- **The abstract monitor socket bug is still there** in v1.59.3: the
  server binds with `sizeof(addr)` (`common/libs/fs/fd.cc:397`,
  `Fd::SocketLocalServer(name, …)`), the clients connect with the name's
  length (`fd.cc:118`, `MakeAddress`; `fd.cc:272`, `Fd::SocketLocalClient`).
  run_cvd's `STOP`, calls and SMS between instances and `cvd_send_sms` stay
  refused as in [known-upstream-issues.md](known-upstream-issues.md).

Supporting 1.59 would take a package built from v1.59.3 (its webRTC patched
again, the vendored run_cvd sources and manifest updated, the Depends range
moved), then qualification.

## VirtualLTE: the interface between the two packages

The modem and its Cuttlefish integration are two packages:

- **`virtuallte`** is the modem: the UE and its whole mobile stack (NAS,
  IMS, voice, SMS, the USIM and its state), seen by the host as a USB
  CDC-MBIM modem. Its daemon, `/usr/sbin/virtuallte`, is started by the
  administrator (`virtuallte@<instance>.service`).
- **`cuttlefish-virtuallte`** is the Cuttlefish side only. Its
  `modem_simulator` is *Cuttlefish's* modem simulator (v1.57.15) with an
  MBIM backend: it translates the AT commands of Android's RIL into MBIM
  requests to that modem. Its `webRTC` is Cuttlefish's frontend, patched to
  carry the modem's call audio.

This package holds no VirtualLTE source and no VirtualLTE binary, starts no
VirtualLTE daemon, and has no SIM or USIM data of its own: in MBIM mode the
SIM identity comes from the modem (`src/modem/doc/external_modem.md`, §5).
The modem that runs is the installed `virtuallte` package's. Where these
documents say "our modem", they mean this package's `modem_simulator`.

The `modem_simulator` and `webRTC` cannot move into `virtuallte`: they are
built for the arguments and the instance configuration of one Cuttlefish
line (above).

### What this package relies on

| What | Value | Where VirtualLTE sets it | Used here by |
|---|---|---|---|
| MBIM control channel | a `cdc-wdm` node of the host's `cdc_mbim` driver | its USB function | `modem_simulator` (libmbim) |
| Voice service | UUID `4c0a7e3d-5b61-4f0e-9d2a-6b8f13c5e9a1`, CIDs 1–7, contract version `1` | `src/mbim_frontend/mbim_protocol.c`, `mbim_voice.c` | `src/modem/mbim_voice_codec.cpp`, `mbim_backend.cpp` |
| Call audio, socket | `SOCK_SEQPACKET`, 16-byte header, PCM S16LE mono 8 or 16 kHz, 20 ms | `[voice] audio_socket=`, `audio_socket_mode=` (default `0660`, group `virtuallte`) | `webRTC` (`modem_audio_bridge.cpp`), `--audio-socket` |
| Call audio, ALSA | the USB sound card of the same USB device | its USB Audio function | `webRTC`, `--audio-device`; the webRTC dispatcher's pairing check |
| USB vendor id | `2c7c` | `[usb] vid=` (default) | the udev rule |
| USB product id | `0800` | `[usb] pid=` (default) | the udev rule |
| USB product string | `Virtual MBIM Modem` | fixed (`src/usb/usb_profile.c`) | the udev rule; the sound card's ALSA id (`Modem`) |
| USB `bcdDevice` | `0100` | fixed (`src/usb/usb_profile.c`) | the udev rule |
| USB serial | the UE's `[device] serial=` (default `deadbeef0001`), made of `A-Z a-z 0-9 . _ -` | `ue.conf` | the udev rule: `/dev/cuttlefish-virtuallte/<serial>` |
| System group | `virtuallte` | its package (sysusers) | the user of an instance with `--audio-socket` |

The voice service and the audio packets are the frozen contract
`src/modem/doc/virtuallte_voice_contract.md` (v1). Its sentence "VirtualLTE
implements neither the voice service nor the audio transport yet" dates
from the freeze, and an editorial note there says so: VirtualLTE 0.3.0 and
its NR6 candidate implement both. The USB
identifiers are part of the interface as well: the udev rule
(`packaging/udev/72-cuttlefish-virtuallte.rules`) matches on all of vendor
id, product id, product string and `bcdDevice`, so a VirtualLTE that changes
any of them is no longer given its link, its group or the ModemManager
exclusion. A UE configured with another `vid`/`pid` needs a local rule
([operations.md](operations.md), "The modem's device").

The call audio state channel ([call-audio-state.md](call-audio-state.md))
is not part of this interface: it runs between this package's
`modem_simulator` and `webRTC`, and VirtualLTE never sees it.

### How the interface is checked

- **At installation:** `Depends: virtuallte (>= 0.3.0~)`. A version alone
  does not state the contract, and there is no upper bound.
- **At run time:** the modem queries `CAPABILITIES` of the voice service
  and reports voice unsupported unless the version is `1` (contract, §1).
  This check stays, whatever the packages declare. Nothing else is checked:
  the dispatchers read the `cuttlefish-base` version, never `virtuallte`'s.
- **Decided, not yet in either package:** `virtuallte` will declare
  `Provides: virtuallte-voice-contract-1`, and this package will add
  `virtuallte-voice-contract-1` to its `Depends`, next to `virtuallte`. A
  VirtualLTE of another contract version is then refused at installation.
  `virtuallte` must provide it first: until a released `virtuallte` does,
  this package must not depend on it (it would not install). Neither
  package is rebuilt for this alone; it goes into each one's next build.

`virtuallte_version` in a farm's `farm.json` is the version of
**cuttlefish-virtuallte** that made the farm, not VirtualLTE's
([farm.md](farm.md), "farm.json"). The key keeps its name: renaming it
would change the format and break the rollback. VirtualLTE's version is in
no farm and no fingerprint, so upgrading `virtuallte` makes no farm stale
([operations.md](operations.md), "Upgrades").

### Checked against VirtualLTE 0.3.1~nr6.1

On 2026-12-29, VirtualLTE's own `tools/check-cuttlefish-contract.sh`, at
commit `7d72e0a` (`integration/nr6-candidate`, the source of
`virtuallte_0.3.1~nr6.1`), was run against this repository's (commit
`da9f64a`) `src/modem/mbim_voice_codec.{h,cpp}`, `src/modem/mbim_backend.h` and the
`modem_audio_bridge.{h,cpp}` of `patches/webrtc/0002`, laid out as an
android-cuttlefish tree. It compiles both sides together and compares bytes
in both directions. Result: **OK** (voice codec, CALL_LIST bytes, DTMF
digits, audio packets), on macOS arm64 without libmbim, and in a
`debian:bookworm` amd64 container with libmbim-glib 1.28.2 (`DEVICE_SERVICES`,
`COMMAND_DONE`, the error status and the CALL_LIST indication parsed as the
modem does).

- The script as committed at `7d72e0a` does not link: its source list lacks
  `mbim_frontend/mbim_subscriptions.c`. It was run from a copy with that
  file added; VirtualLTE's tree was not changed. **Open defect on
  VirtualLTE's side:** to correct in a commit of its own on the branch of
  the USIM automation, not on the frozen NR6 candidate.
- Between VirtualLTE 0.3.0 (`628bf23`) and `7d72e0a`, the voice service
  (`mbim_voice.c`) differs in one place: `DIAL` of a supplementary-service
  string that carries a PIN, PUK or password is refused with
  `NO_DEVICE_SUPPORT`, a status of the contract (`+CME ERROR: 4`), and
  dialled numbers are redacted in its log. `mbim_voice.h`,
  `mbim_protocol.c` (the service UUID), `src/voice/`, `src/usb/`,
  `src/uac/` and `tests/usb_descriptors_golden.h` are unchanged, so the
  USB identifiers of the table above are the same. `0.3.1~nr6.1` satisfies
  `virtuallte (>= 0.3.0~)`.
- **Not covered by the script:** the other MBIM services the modem uses
  (SIM, registration, radio, data, SMS), whose VirtualLTE side changed
  between the two commits (`mbim_handlers.c`, `mbim_wire.c`); and call
  audio on the USB sound card (`--audio-device`), which has no packet
  format of its own to compare. Both are qualified by the NR6 trials on
  Android, not by another review of the sources.
- `0.3.1~nr6.1` has the durable USIM state. It changes nothing on the wire,
  but a UE upgraded from 0.3.0 does not register until its USIM is set up
  (VirtualLTE's `docs/upgrade.md`); Android then shows a modem without
  service ([operations.md](operations.md), "Upgrading VirtualLTE alone").
- This is a source-level check of the wire format. It is not a call on a
  host: an Android call through `virtuallte_0.3.1~nr6.1` and this package's
  binaries is part of the NR6 qualification.
