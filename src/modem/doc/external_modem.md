# External modem: configuration, startup and sandbox

Cuttlefish can use an external MBIM modem instead of the simulated one. The
modem can be physical (a USB or M.2 modem with a `cdc-wdm` node) or virtual
(VirtualLTE, for example). Call audio goes either over a socket the modem
serves or through a standard ALSA sound device.

VirtualLTE is one such modem. `virtuallte_voice_contract.md` is the contract it
implements. That contract is a vendor extension and is frozen (v1). This note
is not specific to it. Building and installing the Debian package of this
branch is described in `debian_package.md`.

## 1. Configuration

The modem is an independent service. Cuttlefish only needs the following
variables, set in the environment of `launch_cvd` (or `run_cvd`):

| Variable | Used by | Points to |
|---|---|---|
| `MODEM_MBIM_DEVICE` | `modem_simulator` | The modem's MBIM control device (character device, e.g. `/dev/cdc-wdm0`). |
| `MODEM_AUDIO_SOCKET` | WebRTC frontend (`webRTC`) | A `SOCK_SEQPACKET` socket the modem serves for this instance, with the packets of the voice contract, §4. |
| `MODEM_AUDIO_DEVICE` | WebRTC frontend (`webRTC`) | An ALSA PCM name for the modem's voice channel, e.g. `plughw:CARD=Modem,DEV=0` (§4). |

These names are generic. Before, they were `VIRTUALLTE_MBIM_DEVICE` and
`VIRTUALLTE_AUDIO_SOCKET`. The old names are no longer read and have no
compatibility alias.

Rules:
- All are optional. If none is set, nothing changes: the modem stays fully
  simulated and there is no call audio.
- `MODEM_AUDIO_SOCKET` and `MODEM_AUDIO_DEVICE` are **mutually exclusive**: a
  modem's call audio uses one transport. If both are set, `run_cvd` refuses
  to start. If the frontend still gets both, it plays no call audio.
- `run_cvd` passes each variable only to the process that needs it, so that it
  survives the process sandboxer proxy.
- One MBIM device backs exactly one simulated modem (modem 0). If
  `MODEM_MBIM_DEVICE` is set and `modem_simulator` is given more than one modem
  channel, it refuses to start with an error naming the variable and the
  number of modems, instead of sharing the device between SIM slots. Without
  `MODEM_MBIM_DEVICE`, the multi-SIM behaviour is unchanged.

## 2. Call control: what the modem really offers

MBIM defines no call control, so a standard MBIM modem has none.
modem_simulator never assumes that one does. Calls work only through a voice
service the modem announces: today that is the VirtualLTE vendor service
(contract §1).

When the modem becomes available, modem_simulator reads `DEVICE_SERVICES`
and asks the voice service for its capabilities, once; a call command does
not wait for that query unless it is still running. A query that ends
without a definite answer is asked again by the next call command:

| The modem lists | Result |
|---|---|
| No voice service UUID (standard MBIM modem) | No call control. Dial, answer, hang up, DTMF and muting a call fail with `+CME ERROR: 4`. Nothing is simulated. Data and SMS are unaffected. |
| The UUID without all of CAPABILITIES, DIAL, ANSWER, HANGUP and CALL_LIST | Same: no call control. A warning is logged. |
| The UUID with those CIDs, and CAPABILITIES answers version 1 | Call control. |
| …and DTMF (CID 5) | `AT+VTS` is sent to the modem. Otherwise it fails locally with `+CME ERROR: 4`. |
| …and MUTE (CID 7) | Muting a call is sent to the modem. Otherwise `AT+CMUT=1` during a call fails locally with `+CME ERROR: 4`. |

The modem's answer is logged once, for example "MBIM modem voice service:
call control, DTMF, mute". A call indication also proves call control, so
answering or hanging up that call needs no query. It does not prove DTMF or
mute, which still wait for the capability answer. `ATA`, `ATH`, `AT+CHLD` and
`AT+VTS` never make the AT answer wait (§8): they are answered `OK` at once,
or `+CME ERROR: 4` when the modem is already known not to support them, and
the request is sent once the capabilities are known (dropped with a warning
if they do not allow it).

**`AT+CMUT`.** The ranchu HAL sends `AT+CMUT=0` in the init sequence it runs
on every (re)connection, a call in progress included. That sequence accepts
only `OK`: any other answer, or none within 3 s, aborts the HAL. So:
- `AT+CMUT=0` is always answered `OK` at once. During a call the modem is
  unmuted afterwards, without the HAL waiting for it.
- With no call there is no uplink to mute. `AT+CMUT=<n>` is answered `OK` at
  once, no request is sent, and `AT+CMUT?` reports `<n>`. A mute set this way
  is applied to the modem when the next call appears.
- `AT+CMUT=1` during a call waits for the modem and answers `OK` once the
  modem applied it, or the modem's error.
- A mute the modem refuses or cannot apply (no MUTE) is not reported:
  `AT+CMUT?` goes back to what the modem last confirmed, 0 if it never
  confirmed a mute.
- A modem this process never muted is taken as unmuted, so nothing is sent
  when a call starts unless Android asked for a mute.

## 3. Startup order

**Start the modem first, then Cuttlefish.**

| | Without the process sandboxer | Under the process sandboxer |
|---|---|---|
| MBIM device | Must exist when `modem_simulator` starts. Otherwise `modem_simulator` exits with an error. | Must exist when the sandbox manager launches `modem_simulator`. It is checked (absolute, canonical, character device, not under `/proc`), then exposed alone, not `/dev`. |
| MBIM device lost or recreated while running | **Not supported**: the MBIM backend has no reconnection. Once the device is lost, it stays unavailable and AT commands fail. Restart Cuttlefish. | Same. In addition, the sandbox keeps the old node. |
| Audio socket | May appear later: the frontend retries every second. | Must exist when the sandbox manager launches `webRTC`. Otherwise launching `webRTC` is refused. |
| Audio socket recreated in the same directory (modem restart) | Supported: the frontend reconnects. | Supported: the directory is exposed read-only, so the new socket is visible. |
| Audio socket directory deleted and recreated | Supported. | **Not supported**: the sandbox keeps the old directory. Restart Cuttlefish. |
| ALSA device | Opened only during a call; may appear later. | Its nodes must exist when the sandbox manager launches `webRTC`. Otherwise launching `webRTC` is refused. |
| ALSA device unplugged and plugged back (same card number) | Supported: the call's audio stops, then the device is opened again every second while the call lasts. | Not supported: the sandbox keeps the old nodes. Restart Cuttlefish. |

Audio socket directory rules, enforced by the sandbox manager:
- The directory must belong to the modem, for example
  `/run/virtuallte/cvd-1/audio.sock`, with one directory per instance.
- Refused: `/`, `/tmp`, `/run`, `/var/run`, `/var/tmp`, `/dev/shm`, and
  anything under `/proc`, `/sys` or `/dev`. These would expose more than the
  modem's socket to the frontend.
- That directory is the only extra path the frontend sees, read-only. No
  syscall was added to the frontend's policy: it already allowed `connect`.

Permissions: the modem owns the device nodes and the socket. The user that runs
Cuttlefish needs read/write access to the MBIM device and the ALSA device
(usually the `audio` group), and write access to the socket.

## 4. ALSA call audio (`MODEM_AUDIO_DEVICE`)

For modems whose voice channel is a sound card. Examples: a USB modem's UAC
interface, a PCM/I2S codec, or `snd-aloop` for a virtual modem.

**Format.** S16LE, mono, 8 kHz, both directions, 20 ms periods, about 80 ms
of device buffer:
- the capture stream is the remote party (downlink);
- the playback stream is the client's microphone (uplink).

With `plughw:` ALSA converts to the card's native format. With `hw:` the card
must support that format natively.

**Mixing and microphone.** The bridge reuses the socket transport's path
(`ModemAudioRouter`):
- the downlink becomes one more stream of the frontend's mixer, upmixed and
  resampled;
- during the call, the call owns the client's microphone, resampled to 8 kHz,
  and Android records silence;
- `AT+CMUT` mutes the uplink in the modem during a call, when the modem
  offers MUTE (§2).

**When audio runs: the call state from modem_simulator.** ALSA carries no
call state, and the bridge never infers one from the PCM or from audio
activity.
- `run_cvd` creates a `SOCK_SEQPACKET` socket pair and gives one end to
  `modem_simulator` (`-call_audio_state_fd`) and the other to `webRTC`
  (`-modem_call_audio_state_fd`). This happens only when `MODEM_AUDIO_DEVICE`
  is set. The pair is created the same way as the existing sensors pair, so
  no daemon and no new socket path are involved.
- `modem_simulator` sends one 8-byte message: version 1, then a flag "a call
  needs audio". The format is in
  `cuttlefish/host/libs/modem_call_audio/call_audio_state.h`. It is sent at
  startup, on every change, and every second as a heartbeat. Writes never
  block.
- A call needs audio when the modem reports it **active**. A call in another
  state needs audio only if the modem explicitly reports early media for it
  (`VoiceCall::early_media`). **Early media support is deferred.** Voice
  contract v1 cannot report early media, so nothing sets that flag today:
  it is the hook for a modem or a later contract that does. Until then,
  alerting calls have no audio.
- When a call needs audio, the frontend opens both streams and only then
  takes the microphone. If the device cannot be opened, the microphone stays
  with Android, and the device is opened again every second while the call
  lasts.

**Release.** The streams are closed and the microphone goes back to Android:
- when no call needs audio any more;
- when the radio is turned off or the modem is lost;
- when `modem_simulator` stops (it sends "no audio" when it exits cleanly),
  closes the socket, or sends nothing for 3 s (crash or hang);
- when the device fails;
- when the frontend stops.

If the frontend restarts during a call, the next heartbeat (≤ 1 s) brings the
audio back.

**Device errors.**
- Overruns and underruns (`EPIPE`) and suspend (`ESTRPIPE`) are recovered:
  playback is prefilled with silence again.
- The first xrun of a call is logged, then every 50th, and the totals are
  logged when the call's audio stops.
- If the modem stops consuming playback (`EAGAIN`), uplink frames are dropped
  to stay real-time.
- Any other error stops the call's audio, for example `ENODEV` when the device
  is unplugged. The device is then reopened as above.
- The bridge paces the uplink with its own clock and drains capture as it
  comes. Clock drift between the host and the card shows up as occasional
  xruns, which are recovered.

**Sandbox.** The sandbox manager accepts only names that select one PCM of
one card:
- `hw:` or `plughw:`, then the card as an index, an id, or `CARD=`, then
  optionally `,<n>` or `,DEV=<n>`;
- a card id is resolved through `/proc/asound/<id>`;
- `default`, `pulse`, `dmix` and subdevices are refused, because they need
  more than the card's nodes.

The frontend then sees, and only when the variable is set:
- `/dev/snd/controlC<card>`, `pcmC<card>D<dev>c` and `pcmC<card>D<dev>p`,
  each checked to be a character device, not all of `/dev/snd`;
- `/usr/share/alsa` read-only, for alsa-lib's configuration;
- sound ioctls only (types `'A'` PCM and `'U'` control);
- shared read-only `mmap`, for the PCM status page;
- `poll`.

`modem_simulator` needs nothing new: it writes to an inherited socket.

**Dependencies.** `webRTC` links the system's libasound, found through
`pkg-config` (`@system_alsa`, `cuttlefish/host/frontend/webrtc/alsa_system.bzl`).
`libasound2-dev` is declared in `base/debian/control` and in the CI actions.
The runtime dependency comes from `${shlibs:Depends}`.

## 5. Validated

Run on Linux, without a device and without the sandbox, with Bazel 8.5.1, on
2026-12-05. These are the default CI settings (dynamic mode) with the format,
clang-tidy and DWYU checks enabled.

**T7 tree, x86_64 (Ubuntu 24.04 container, libmbim 1.31.2).** These results
predate T8.
`//cuttlefish/host/frontend/webrtc:all`,
`//cuttlefish/host/commands/modem_simulator/...`,
`//cuttlefish/host/commands/process_sandboxer/...` and
`//cuttlefish/host/commands/run_cvd/...` all pass, 262 test targets in all.

| Suite | Result |
|---|---|
| `modem_audio_bridge_test` | 14/14 |
| `modem_audio_router_test` | 5/5 |
| `mbim_registration_test`, `mbim_backend_test`, `mbim_sms_backend_test`, `mbim_radio_test`, `mbim_at_test` | 10, 16, 13, 7, 3: all pass |
| `mbim_data_test` (T5) | 19/19 |
| `mbim_sms_test` (T6) | 13/13 |
| `mbim_call_test` (T7) | 14/14 |
| `service_test`, `command_parser_test`, `pdu_parser_test` (non-regression of the existing AT modem) | 52, 9, 5: all pass |
| Build of `webRTC`, `modem_simulator`, `process_sandboxer`, `run_cvd` | OK |
| `bazel build --nobuild //cuttlefish/package:cvd` | OK |

**aarch64 (Debian bookworm container, libmbim 1.28.2).**
`//cuttlefish/host/commands/modem_simulator/...` builds, and its 53 test
targets pass. This includes all MBIM suites, format, clang-tidy and DWYU.

**T8 (generic external modem and ALSA), aarch64 (Debian bookworm container,
libmbim 1.28.2, alsa-lib 1.2.8).** The tables above are the T7 results; the
T8 changes were checked on this platform only:

| Suite | Result |
|---|---|
| `//cuttlefish/host/commands/modem_simulator/...` with the T8 changes, including `mbim_call_test` (new capability cases) and `call_audio_notifier_test` | 58 test targets pass |
| `modem_alsa_bridge_test` (null PCM), `call_audio_notifier_test` | pass, 10 runs each without a flake |
| Native subset after the ALSA commit, format, clang-tidy and DWYU included | 61/61 |
| `alsa_device_test` and the `alsa_device` format and clang-tidy checks | pass |

Not built for T8, so their format, clang-tidy and DWYU checks never ran
either: webRTC `main.cpp`, `run_cvd` (`launch/streamer.cpp`, `launch/modem.cpp`,
`modem_call_audio_socket_pair`, `main.cc`), and `process_sandboxer`'s
`sandbox_manager.cpp` and `policies/webrtc.cpp`. They need `libunwind`, which
does not build on aarch64, and Bazel under amd64 emulation did not finish.
They must be built and tested on an x86_64 host before merging (§6, item 13).

### libmbim

- `modem_simulator` always links the system's libmbim-glib, found through
  `pkg-config`, and this is part of the `cvd` package. The build dependency is
  declared:
  - `libmbim-glib-dev (>= 1.28)` in `base/debian/control`;
  - `libmbim-glib-dev` and `pkg-config` in the `run-cvd-unit-tests` and
    `bazel-9-readiness` CI actions.
  
  The runtime dependency comes from `${shlibs:Depends}`.
- Supported: libmbim 1.28 and later. Every libmbim symbol the code uses exists
  in the 1.28.0 headers (Ubuntu 22.04, as in CI) except
  `MBIM_DATA_CLASS_NONE`, which is replaced by the value 0. Builds against
  1.28.2 (bookworm) and 1.31.2 were verified. Older versions were not tried.

### Remaining limitations

- `modem_audio_router_test` is linked statically (`linkstatic = True`, on this
  test only). It reaches libwebrtc, and through it libvpx, through
  `libdevice:audio_frame_buffer`. The shared library built from the `@libvpx`
  rule leaves `vp8_six_tap_x86` undefined, so the dynamic link fails. That
  defect is in the libvpx rule and is not fixed here. Any future `cc_test`
  that depends on libwebrtc will hit it.
- On aarch64 (Debian bookworm), `libunwind` from the build does not compile
  with the toolchain there. This was already the case before this work, and
  the toolchain is left unchanged. As a result, `webRTC` and
  `process_sandboxer` were not built on aarch64. The audio suites ran on
  x86_64 only.
- alsa-lib is found through `pkg-config` (`system_alsa` repository).
  `libasound2-dev` is declared in `base/debian/control` and in both CI
  actions; bookworm ships alsa-lib 1.2.8.
- The CI changes themselves (GitHub-hosted runners) have not been run; only
  the equivalent containers have.

## 6. Remaining validations under the sandbox

These need a Linux host able to run a device with the process sandboxer and a
VirtualLTE instance. None of them were run:

1. **Audio connect through the read-only mount.** `webRTC` connects to the
   socket from inside the sandbox. On Linux, connecting to a UNIX socket
   on a read-only mount should succeed (only write permission on the socket
   inode is checked), but this has not been run.
2. **VirtualLTE restart, audio.** Recreating the socket in the same directory
   while the device runs: the frontend reconnects and START is resent.
3. **Refusals.** The sandbox manager refuses launch with a socket in `/tmp`,
   a missing socket, a relative path, or a non-socket file, and with an MBIM
   path that is not a character device. The error must reach the user
   clearly.
4. **MBIM under the sandbox.** libmbim/GLib inside the `modem_simulator`
   policy: `IOCTL_WDM_MAX_COMMAND`, `poll` and `eventfd` are allowed. GLib may
   need syscalls that are not, which would be fatal under seccomp. Run a full
   MBIM session (registration, data, SMS) under the sandbox.
5. **Ownership and permissions.** Run with the socket and device owned by
   VirtualLTE's user and only group access granted to Cuttlefish.
6. **Several instances.** Run `cvd-1` and `cvd-2`, each with its own device and
   socket directory, with no access to the other's.
7. **aarch64.** `webRTC`, `process_sandboxer` and the audio suites have not been built on aarch64 (see §5).
8. **End to end with VirtualLTE.** VirtualLTE does not implement the voice
   service or the audio server yet (contract §5). A real call, with START,
   STOP, downlink, uplink, mute and DTMF, remains to be tested once it does.

ALSA transport (T8). None of these were run either:

9. **ALSA under the sandbox.** alsa-lib inside the `webRTC` policy: config
   parsing in `/usr/share/alsa` (directory scans of `alsa.conf.d`), the `hw`
   and `plug` plugins, the status/control page mappings and every PCM ioctl.
   A syscall the policy lacks is fatal for the whole streamer, not just the
   call audio. Run a call with `hw:` and `plughw:` under the sandbox, and
   with `strace -f` first without it to compare.
10. **A real sound card.** The tests use ALSA's `null` PCM. It never returns
    `EPIPE`, `ESTRPIPE` or `ENODEV`, so these are untested: overrun and
    underrun recovery, suspend, an unplugged device and its reopening, and
    clock drift between the host and the card. Test them with `snd-aloop` and
    with a USB modem's UAC interface, unplugging it during a call.
11. **Refusals, ALSA.** Under the sandbox, launching `webRTC` must be refused
    with `default`, `pulse`, a subdevice, a missing card, or
    `MODEM_AUDIO_SOCKET` set too. `run_cvd` must refuse both variables
    together.
12. **Call state end to end.** With a modem that implements the voice
    service: the microphone moves to the call when it becomes active and
    back when it ends. Also check that killing `modem_simulator` releases it
    within 3 s, and that restarting `webRTC` during a call brings the audio
    back within 1 s.
13. **x86_64 build of T8.** Run the suite of §5 (the four T7 target groups and
    `//cuttlefish/host/libs/modem_call_audio/...`) on x86_64 with
    `libasound2-dev` installed.

## 7. SIM identity of an MBIM modem

When `MODEM_MBIM_DEVICE` is set, the SIM identity comes from the modem, not
from the XML profile. Without it nothing changes: the XML profile still
provides the identity. In MBIM mode the SIM service never opens the profile,
not even at startup, and never writes it; there is no XML fallback and no
number, IMSI or operator of its own. The operator selection of `AT+COPS=` is
not written to the modem simulator's nvram either: the modem owns it, and a
later boot without a modem must not inherit it.

### Commands used

| MBIM service | Used for |
|---|---|
| `SUBSCRIBER_READY_STATUS` (query and indication) | ReadyState, IMSI, ICCID, telephone numbers (MSISDN). |
| `HOME_PROVIDER` (query) | The HPLMN, hence the MNC length. |
| `PIN` (query, set) and `PIN_LIST` | PIN state, remaining attempts, PIN1 enable/disable/change, PIN or PUK entry. |

The SIM requests run on their own MBIM lane, so a slow SIM answer never delays
radio, registration or data. A refusal from the modem (no SIM, PIN not
supported, `HOME_PROVIDER` failure) is a normal answer, not a lost connection.
Nothing is polled: the service reads the SIM when the modem first connects,
reads `HOME_PROVIDER` once per SIM identity, and reads `PIN` when the SIM is
locked. While the HPLMN is unknown, each read of `EF_AD` asks `HOME_PROVIDER`
once more (see below).

### HPLMN and MNC length

The HPLMN comes only from this service's own `HOME_PROVIDER` answer for the
current SIM identity. It is never taken from the registered or visited PLMN,
the network state, the `[network]` configuration, the XML profile, nor from a
table of MCCs.

- **Validation.** The ProviderId is the HPLMN only if it has 5 or 6 digits and
  is a prefix of the IMSI of `SUBSCRIBER_READY_STATUS`, with at least one MSIN
  digit after it. The MNC length is then its length minus 3. Any other
  ProviderId is logged as an ERROR (with the first six digits of the IMSI
  only) and the HPLMN stays unknown.
- **`EF_AD`.** Built per TS 31.102 §4.2.18 from that validated value only:
  `00 00 00 <MNC length>` (normal operation, no additional information, byte 4
  = 2 or 3).
- **Wait.** `AT+CRSM` on `EF_AD` waits for the SIM state, then for the
  `HOME_PROVIDER` answer of the current SIM identity, within the same
  2000 ms deadline as the other SIM commands (see "Bounded wait at startup").
  The HAL reads `EF_AD` right after `+CPIN: READY` and Android does not read
  it again, so answering before `HOME_PROVIDER` would lose the MNC length.
- **Asked again on demand.** When the HPLMN of the current identity is unknown
  (a refusal, an incoherent ProviderId, or no answer yet) and no
  `HOME_PROVIDER` request is in flight, a read of `EF_AD` sends one request and
  waits for it. At most one `HOME_PROVIDER` request is in flight; a read that
  finds one waits for it instead. A late answer is kept for the next read.
  There is no timer and no retry outside such a read.
- **Unknown HPLMN.** `AT+CPIN?`, `AT+CIMI` and `AT+CICCID` keep following the
  modem: a ready SIM stays `READY`. `EF_AD` answers `+CRSM: 106,130` (file not
  found), as for any absent file, with an ERROR log that names the reason
  (`HOME_PROVIDER` failed, incoherent ProviderId, or no answer within the
  wait). No `EF_AD` with a guessed or invalid byte 4 is ever built.
- **What Android then does.** `SIMRecords` (`EVENT_GET_AD_DONE`) sets the MNC
  length to unknown, and `IccRecords.updateOperatorPlmn()` guesses it: first
  from its list of known 3-digit MCC-MNC pairs (`MCCMNC_CODES_HAVING_3DIGITS_MNC`),
  then from the MCC with `MccTable.smallestDigitsMccForMnc()`. The SIM operator
  (`gsm.sim.operator.numeric`) is then the IMSI cut at that guessed length.
  The guess is Android's, not the simulator's, and the ERROR log shows why it
  happened. Note that the same list also turns a valid `EF_AD` of 2 into 3 for
  the MCC-MNC pairs it holds (for example 310260): that cannot be changed from
  the host.
- `GetSimOperator()` is the validated HPLMN, or empty. No AT answer in MBIM
  mode other than `EF_AD` depends on the HPLMN: `AT+COPS` describes the
  serving network.

### AT commands in MBIM mode

| Command | Answer |
|---|---|
| `AT+CPIN?` | `READY`, `SIM PIN` or `SIM PUK` (from `PIN`). `+CME ERROR: 10` if the SIM is absent, its state is unknown, or the ICCID is unknown. `+CME ERROR: 14` for a SIM that is not initialized, bad, or failed, if the ICCID is known. |
| `AT+CIMI` | The MBIM value once the SIM is there. While the SIM is locked (`DeviceLocked`), `+CME ERROR: 11` or `12` when it waits for its PIN or PUK, and `+CME ERROR: 14` while its PIN state is not known yet: the IMSI is read under PIN1, as `EF_IMSI` (the HAL filter accepts a CME error). Otherwise the error of `AT+CPIN?`. |
| `AT+CICCID` | The MBIM value once the SIM is there, locked or not (the string the modem reports, `F` padding included: Android strips it). Otherwise the error of `AT+CPIN?`, except after an `AT+CPIN?` answer other than `+CME ERROR: 10`: if the SIM has gone since (modem lost, identity cleared), the ICCID that answer stood for. It is dropped when `AT+CPIN?` next answers `+CME ERROR: 10`. |
| `AT+CNUM` | One `+CNUM: ,"<number>",<type>` line per `EF_MSISDN` record, in the same order (`<type>` 145 with a `+`, otherwise 129), then `OK`. Without a number, `OK` alone (TS 27.007 §7.1). `+CME ERROR: 11` or `12` while the SIM waits for its PIN or PUK, otherwise the error of `AT+CPIN?`. Waits for the SIM state like `AT+CPIN?`. Without a modem `AT+CNUM` is unsupported. |
| `AT+CPIN=` | `PIN` set: PIN1 while `SIM PIN`; PUK1 with a new PIN while `SIM PUK` (`+CME ERROR: 3` for a PUK without a new PIN); a PIN1 change (`<old>,<new>`) while ready. `+CME ERROR: 14` while the SIM is in error, `+CME ERROR: 10` while absent. The answer is held until the SIM state or the counter has been re-read, at most 2000 ms. |
| `AT+CPINR="<type>"` | Always `+CPINR: <type>,<remaining>,<max>`. `<remaining>` is read from `PIN`: for `SIM PIN`, the PIN1 counter, or `0` when the modem reports PUK1 pending; for `SIM PUK`, the PUK1 counter. It is `-1` when unknown or for any other type. `<max>` is always `-1`: MBIM does not give it. |
| `AT+CLCK="SC"` | Query reads the PIN1 mode from `PIN_LIST`. Set enables or disables the PIN. A mode other than query, lock or unlock: `+CME ERROR: 50`. |
| `AT+CPWD="SC"` | PIN change. |
| `AT+CRSM` | The rebuilt EFs below. Anything else: `+CRSM: 106,130`. |
| `AT+COPS?`, `AT+COPS=3,<n>;+COPS?` | The serving PLMN of the registration. Long and short names are the provider name the modem reports, or the numeric PLMN when it reports none; never a name of the built-in operator list. The selection mode is on the first line only. The HAL reads the mode only from a plain `AT+COPS?` (`RadioNetwork.cpp:666-676`); for the compound command its parser reads none and requires the second and third lines to start with `+COPS: 0,1,` and `+COPS: 0,2,` (`AtResponse.cpp:677-702`), whatever the mode. `AT+COPS=?` lists only that network, with no trailing comma. |
| `AT+CCSS?`, `AT+WRMP?` | Unchanged (CDMA preferences, no identity). |
| `AT+CMGW`, `AT+CMGD` | Unchanged: an in-memory store of the simulator, not the modem's SIM. `AT+CRSM` on `EF_SMS` answers `+CRSM: 106,130`, so a message written there cannot be read back through the SIM files. The HAL accepts only `+CMGW` for `AT+CMGW` (`RadioMessaging.cpp:431-462`). |
| `AT+REMOTEUPADATEPHONENUMBER` | Ignored and logged: the modem owns the MSISDN. |

Refused with `+CME ERROR: 4`:

- `AT+CSIM`, `AT+CCHO`, `AT+CCHC`, `AT+CGLA`, `AT^MBAU`, `AT+CEID` and
  `AT+CATR`, always: there is no low-level UICC access through MBIM.
- `AT+CLCK` and `AT+CPWD` on a facility other than `SC` (PIN2, fixed dialling,
  call barring). On `SC` they go to the modem as described above.
- `AT+CLCK="SC"` set (lock or unlock) when the last `PIN_LIST` of this SIM said
  PIN1 cannot be enabled or disabled. Without that answer the request goes to
  the modem, and its `NoDeviceSupport` refusal also gives `+CME ERROR: 4`.
- `AT+CPIN=<pin>` with a single argument while the SIM is ready: a PIN2
  verification, which MBIM cannot do.

A PIN request the modem does not answer in time gets `+CME ERROR: 100`; the
request is not cancelled.

### Rebuilt EFs

`AT+CRSM` answers `GET RESPONSE` (a consistent FCP) and `READ BINARY` or
`READ RECORD`, bounded by P1/P2/P3. Updates on these files answer
`+CRSM: 105,130`, and updates elsewhere `+CRSM: 106,130`.

| EF | Content | Needs |
|---|---|---|
| `EF_ICCID` (2FE2) | ICCID in BCD, nibbles swapped, `F` padding up to 10 bytes (TS 102 221 §13.2). An ICCID the modem reports with its trailing `F` padding gives the same bytes. | ICCID of up to 20 digits |
| `EF_IMSI` (6F07) | Length and IMSI in BCD with parity (TS 31.102 §4.2.2), 9 bytes | IMSI |
| `EF_AD` (6FAD) | `00 00 00 <MNC length>` | A validated HPLMN (see above); the read waits for `HOME_PROVIDER` |
| `EF_MSISDN` (6F40) | Linear fixed, records of 28 bytes (14-byte alpha, then the 14 bytes of TS 31.102 §4.2.26). One record per number of `SUBSCRIBER_READY_STATUS`, in its order: empty alpha, TON/NPI `0x91` with a `+`, otherwise `0x81`, BCD (`*` as A, `#` as B), no CCP, no EXT. Without a number, one record filled with `FF`. | A ready SIM |

`EF_MSISDN` holds only what `SUBSCRIBER_READY_STATUS` reports in
TelephoneNumbers. A number that a record cannot hold (more than 20 digits, or
a character other than digits, `*`, `#` and a leading `+`) is left out of
the records and of `AT+CNUM`, with a WARNING log that gives its position and
length but not the number. Record 1, the first line of `AT+CNUM` and
`SimService::GetPhoneNumber()` are therefore always the same number.
They are given only while `AT+CPIN?` answers `READY`; otherwise the phone
number is empty.

Without any number, `EF_MSISDN` is what a USIM whose file is not filled holds
(TS 31.102 §4.2.26): the file is there, with one record of 28 `FF` bytes.
Android 17 reads it as follows. `SIMRecords.fetchSimRecords()` loads record 1
through `AdnRecordLoader.loadFromEF()`; `IccFileHandler` sends `GET RESPONSE`,
which the HAL converts to the 2G layout (linear fixed, record length 28, size
28), then `READ RECORD 1` of 28 bytes. Both answers have the `+CRSM:` form the
HAL accepts. `AdnRecord.parseRecord()` finds a number length of `FF`, above
its maximum of 11, so the number is empty and it returns before reading the
EXT byte: no EXT1 read follows. `EVENT_GET_MSISDN_DONE` then sets the MSISDN to
an empty string, with no error and no retry, and the record counts as loaded.
No number is ever invented.

While the SIM is locked (`DeviceLocked`), these files follow the access
conditions of a USIM before PIN1: `EF_IMSI` and `EF_MSISDN` (read under PIN1,
TS 31.102 §4.2.2 and §4.2.26) answer `+CRSM: 105,130` (security status not
satisfied) to a read, while `GET RESPONSE` still gives their FCP. `EF_ICCID`
(TS 102 221 §13.2) and `EF_AD` (§4.2.18) are always readable. Android 17 reads
only `EF_ICCID`, `EF_LI` and `EF_PL` while locked (`SIMRecords.onLocked()`);
it reads the others once the SIM is ready.

`EF_DIR` is not rebuilt: the radio HAL and framework of Android 17 do not read
it. `EF_SPN`, `EF_PNN`, `EF_OPL`, `EF_SPDI`, `EF_EHPLMN`, `EF_HPLMNwAcT` and
the ISIM are not available: neither the modem nor the configuration provides
them. While the SIM state is still unknown, `AT+CRSM` on an identity EF answers
`+CME ERROR: 10`. A SIM that is absent, not initialized, bad or failed has no
`EF_MSISDN` (`+CRSM: 106,130`).

### Filters of the Android 17 radio HAL

The HAL accepts one exact form per command. Any other answer is taken as an
unsolicited line, the command expires after 3 s, and the whole modem channel is
reset. Hence:

- `AT+CPINR` always answers `+CPINR: ...`, with `-1` for an unknown counter
  (the HAL parses it as an `int`, and `-1` is accepted).
- `getIccCardStatus` sends `AT+CICCID` as soon as `AT+CPIN?` did not answer
  `+CME ERROR: 10`, and accepts only a string. So `AT+CPIN?` answers `READY`,
  `SIM PIN`, `SIM PUK` or `+CME ERROR: 14` only when the ICCID is known;
  otherwise `+CME ERROR: 10`. Without a readable ICCID, Android sees an absent
  card rather than a card in error. If the SIM goes between the two commands,
  `AT+CICCID` still answers the ICCID that `AT+CPIN?` stood for.
- After a CME error to `AT+CPIN=`, the HAL immediately sends `AT+CPINR`; that
  is why the answer to `AT+CPIN=` waits for a fresh counter.
- `AT+CFUN?` always answers `+CFUN: <n>`. A known radio state is answered at
  once. While it is unknown, the answer waits for this service's own radio
  query, at most 2000 ms.

### Bounded wait at startup

When nothing is known of the SIM yet but the modem is available (startup),
`AT+CPIN?`, `AT+CIMI`, `AT+CICCID`, `AT+CNUM` and `AT+CRSM` on an identity EF
are held without blocking the looper until the `SUBSCRIBER_READY_STATUS`
answer comes, at most 2000 ms from the moment the handler received the
command. `AT+CRSM` on `EF_AD` then also waits for `HOME_PROVIDER`, within
the same deadline: one deadline per command, never restarted. The answer is
sent in under 2300 ms in all cases, because the HAL times out at 3 s. At the deadline the held commands
get `+CME ERROR: 10` while the SIM state is unknown; `EF_AD` of a known SIM
whose HPLMN has not come gets `+CRSM: 106,130`.

The SIM service never cancels the request at its 2000 ms deadline: the
command is answered, and the request goes on. An answer that comes later
updates the cache and does not answer a second time. The next command starts
a new query if the cache is still empty and none is in flight.

The backend has its own timeout, 10 s with queue time included. A SIM request
(`SUBSCRIBER_READY_STATUS`, `HOME_PROVIDER`, `PIN`) still unanswered then ends
with a timeout, as a voice request does: the backend cancels it and ignores
its late reply, the SIM lane serves the next request, and the modem stays
available for radio, data and SMS. The SIM service takes the timeout as a
failed read, and the next command asks again. A PIN entry, change, unblock or
lock change that timed out may still have been applied by the modem: what is
known of the lock is dropped and read again, with the SIM state after an
entry. Control and SMS requests still make the backend give the modem up when
they time out in flight.

### Old answers never bring an old SIM back

The SIM service never takes the SIM identity (IMSI, ICCID, MSISDN, ready
state) from the payload of an answer. Every `SUBSCRIBER_READY_STATUS` answer or
indication goes through the MBIM radio cache, and the service rebuilds the
identity from that cache. Its order on the service's thread does not matter:

- Each `SUBSCRIBER_READY_STATUS` result has a revision, and indications are
  applied to the cache on the modem thread as they arrive. A request's answer
  that is handled after a newer indication carries an older revision and is
  dropped.
- A request is compared with the indications that arrive while it is on the
  wire, not with those since it was queued. If an indication arrives while the
  request is in flight, a well-formed one or not, the answer comes back stale.
  The service ignores the stale answer's payload and reads the SIM again.
- The cache counts SIM changes. A change from A to B and back to A that the
  service did not see still starts a new identity. A `HOME_PROVIDER` answer
  asked for the old A is dropped, and `HOME_PROVIDER` is asked again. A `PIN`
  query answer asked for the old A is dropped, and asked again while the SIM
  is still locked. A `PIN_LIST` answer still answers its `AT+CLCK`, but its
  PIN1 mode is not kept.
- Losing the modem clears the SIM cache. A SIM answer that was asked for
  before the loss is dropped while the radio is down.
- An MBIM device lost for real stays lost: the backend never reopens it (see
  the table above), so its revisions never start again from 0.
- The radio comes back only after a lesser failure, such as a radio request
  that expired in its queue. The SIM lane was never down then. When the radio
  is back and the cache is still empty, the service reads the SIM again, even
  if it never saw the outage. If an indication filled the cache during the
  outage, the service uses it. An answer handled once the radio is back is the
  newest one.
- The one deliberate exception is `AT+CICCID` right after `AT+CPIN?` (see
  above): it still answers the ICCID that `AT+CPIN?` stood for, until
  `AT+CPIN?` answers `+CME ERROR: 10`.

### Notifying Android and the hot-swap limit

The only trigger of a SIM re-read in the radio HAL of Android 17 is a change of
the radio state in a `+CFUN: <n>` line. So `NetworkService` sends `+CFUN: 1` or
`+CFUN: 0` as an unsolicited line on each real change of the MBIM radio state,
including the loss of the modem (radio off). Android then re-reads the card
status, the IMSI and the EFs. No line is sent for an unchanged state, nor before
the backend has answered for the first time, and no radio cycle or periodic
read is invented.

Limit: a SIM change without a radio transition (for example a late
`SUBSCRIBER_READY_STATUS` while the radio stays on) updates the cache and the AT
answers and is logged, but is **not** signalled to Android. Android keeps the
SIM as "absent" until the next real radio transition (airplane mode, modem
restart). This hot-swap limit is accepted.

### Security note

`channel_monitor.cpp` logs each AT command line at `VLOG(1)` (`AT> ...`), and
`modem_simulator.cpp` logs the commands no service handles. Both go through
`RedactAtCommand` (`at_redact.h`): PINs, PUKs and SIM or call barring
passwords never appear in clear, whatever the verbosity.

- Redacted arguments: all of `AT+CPIN` and `AT+CPIN2`; the password of
  `AT+CLCK` (third argument); the old and new passwords of `AT+CPWD`; the PIN2
  of `AT+CPUC`, `AT+CACM` and `AT+CAMM`; the passwords of the supplementary
  service strings `**04*`, `**042*`, `**05*`, `**052*`, `**03*`, `*03*`
  (the facility code is kept), `*33*`, `#33*`, `*330*`, `#330*`, `*35*`,
  `#35*`, `*353*` and `#353*`, as a dial string or inside `AT+CUSD`.
- Each secret becomes `***`, so its length is not revealed. The command name
  and the other arguments (facility, mode, class) are kept. Names are
  case-insensitive, spaces and quotes are accepted, and `;`-concatenated
  commands are redacted one by one.
- APDU data is redacted as a whole: the data of `AT+CSIM`, `AT+CGLA`,
  `AT+CRSM` and `AT+CRLA`, because a VERIFY, CHANGE, ENABLE, DISABLE or
  UNBLOCK APDU holds the PIN or PUK as ASCII.
- A piece after a `;` that follows a redacted command and does not start a
  command (`AT`, `+`, `^`) is redacted too, so an unquoted secret holding a
  `;` does not leak its tail.
- A partial line (`incomplete command`) goes through the same filter.
- Responses (`client.cc`, `AT<` at `VLOG(1)`) go through `RedactAtResponse`:
  the card data of `+CSIM`, `+CGLA` and `^MBAU` (APDU answers, and the
  authentication results RES, CK, IK, Kc, AUTS) becomes `***` after the first
  field. Other responses, such as `+CPIN:`, `+CPINR:` (retry counters only)
  and `+CRSM:`, stay readable.
- `SimService`, its `MbimSimSession` and the MBIM backend log results and
  error messages only, never a PIN request. The backend calls
  `DisableLibmbimTraces()` when it opens the device: libmbim message traces
  are off and personal information hidden, so a PIN set request is not
  printed by libmbim either.

The filter works on the text of the line. A dial string with characters
inserted inside its `**04*` prefix is not recognised.

### Prerequisites on the modem (VirtualLTE)

The feature needs the VirtualLTE branch `feature/mbim-sim` (see its
`docs/mbim-sim.md`):

- `[sim] mnc_length` (2 or 3) in its configuration whenever `[sim] imsi` is
  set. VirtualLTE derives the HPLMN from the IMSI and that length and reports
  it through `HOME_PROVIDER`, independently of the radio and the registration.
  It is the only source of the MNC length here; without a valid answer
  `EF_AD` is not found (see "HPLMN and MNC length").
- `[sim] msisdn` (optional): reported as the telephone number of
  `SUBSCRIBER_READY_STATUS`, and rebuilt as `EF_MSISDN`.
- `SUBSCRIBER_READY_STATUS` indications are filtered by
  `DEVICE_SERVICE_SUBSCRIBE_LIST`: once the host has sent a list, Basic Connect
  must be listed with CID 2 (or with no CIDs) for the indication to be sent.
- VirtualLTE has no SIM hot-swap: the identity is read from its configuration
  at start.

## 8. Answer time of the AT commands in MBIM mode

The ranchu radio HAL of Android 17 sends one AT command at a time and waits
3 s for each answer, from the moment it wrote the command
(`hals/radio/AtChannel.cpp:280-286`). Without an answer of the form its filter
accepts for that command, it resets the channel and runs its init sequence
again (`main.cpp:102-141`); a failure during that sequence aborts the HAL.
An error answer that the filter does not accept counts as no answer.

So every AT command that waits for the modem is answered at most 2000 ms
after its handler received it, which leaves time for the looper and the
transit: the client gets the answer in under 2300 ms. One deadline per
command, never restarted, whatever the number of MBIM requests behind it.
The answer at the deadline is always a form the HAL filter of that command
accepts. The MBIM request is not cancelled at the deadline: when it ends
later, the state it brings is kept (and announced by the usual unsolicited
lines), but no second answer is sent. Only the backend ends a request, at its
own timeout (§7). The modem's later answer is never polled for.

| Command | Waits for | Answer once the modem answered | Answer at 2000 ms | HAL filter |
|---|---|---|---|---|
| `ATD` | The capability query if it is still running, then `DIAL` (voice lane) | `OK` or the modem's error | `+CME ERROR: 100` | `OK` or CME (`RadioVoice.cpp:99-101, 169-171`) |
| `ATA`, `ATH`, `AT+CHLD=<n>`, `AT+VTS` | Nothing: `ANSWER`, `HANGUP` or `DTMF` goes on with no AT command waiting | — | — (answered at once: `OK`, or a local error such as `+CME ERROR: 4` when the modem is known not to support it) | none: the HAL does not wait for them (`RadioVoice.cpp:37, 484-526, 559, 586, 782`) |
| `AT+CMUT=<n>` | Nothing, except `AT+CMUT=1` during a call (§2) | `OK`, or the modem's error to `AT+CMUT=1` | `+CME ERROR: 100` (`AT+CMUT=1` during a call only) | init: `OK` only; `setMute`: `OK` or CME (`RadioVoice.cpp:715-722`) |
| `AT+CFUN=<n>` | `RADIO_STATE` set | `OK`, refusal included | `OK` | `OK` only (`RadioModem.cpp:343-347`) |
| `AT+COPS=1,…`, `AT+COPS=4,…` | `REGISTER_STATE` set | `OK` or `+CME ERROR: 3` | `+CME ERROR: 100` | `OK` or CME (`RadioNetwork.cpp:1057-1060`) |
| `AT+COPS=2` | `PACKET_SERVICE` detach | `OK` or `+CME ERROR: 3` | `+CME ERROR: 100` | `OK` or CME |
| `AT+CMGS` PDU | `SMS_SEND` (SMS lane, up to 60 s) | `+CMGS: <mr>` or `+CMS ERROR: <err>` | nothing: accepted limit below | `+CMGS` only (`RadioMessaging.cpp:258-265`) |
| `AT+CSCA?` | Nothing | — | — (answered at once) | `+CSCA` only (`RadioMessaging.cpp:177-180`) |
| `AT+CSCA=<sca>,<tosca>` | `SMS_CONFIGURATION` set (SMS lane) | `OK`, refusal included | `OK` | `OK` only (`RadioMessaging.cpp:398-402`) |
| `AT+CGCONTRDP=<cid>` (data call setup) | `CONNECT` query, then `CONNECT` set | `+CGCONTRDP: …` or a CME error | `+CME ERROR: 100` | `+CGCONTRDP` or CME (`RadioData.cpp:372-378`) |
| SIM commands, `AT+CFUN?` | See §7 | See §7 | See §7 | See §7 |

Not bounded: `AT+CGACT=1` and `ATD*99` (data activation) still wait for each
context's `CONNECT`, up to 10 s each; the Android 17 HAL never sends them.

`AT+CFUN=<n>`: the HAL accepts only `OK`, so a refused or late set is
answered `OK` too. The HAL then reads `AT+CFUN?` in its own conversation, but
its radio module takes `<n>` as the radio state whatever that answer says
(`RadioModem.cpp:350-369`); only its SIM and network modules see the
confirmed state in it. So when the modem confirmed another state than `<n>`,
the simulator sends `+CFUN: <confirmed>` as an unsolicited line on the next
command of that client after its `AT+CFUN?` was answered: the HAL's request
has returned by then, so the line is not overwritten
(`RadioModem.cpp:269-281` applies it). Android shows the requested state
until that next command, which comes soon, since Android polls the modem.
A client that sends something else than `AT+CFUN?` after `AT+CFUN=<n>` is not
the HAL's request, and nothing is corrected for it. A transition confirmed
later is announced with `+CFUN: <n>` as usual (§7, "Notifying Android").

The cost of this rule: Android shows the requested state until the HAL's next
command, and a set the modem confirms after the deadline shows a step back.
For `AT+CFUN=1` answered `OK` at the deadline while the radio is still off,
Android takes ON; the next command brings `+CFUN: 0`, since the modem has not
confirmed it, and the confirmation brings `+CFUN: 1`. Android sees ON, OFF,
ON: each step is what the modem confirmed at that time.

`AT+COPS=`: at the deadline the HAL reports the selection as failed. A later
answer of the modem still updates the selection mode read by `AT+COPS?`, and
the registration is reported by `+CREG`/`+CEREG` as it happens.

`AT+CGCONTRDP=<cid>`: a `CONNECT` often takes more than 3 s on a real network.
At the deadline Android takes the setup as failed, releases the cid and
retries later; its next setup may reuse that cid for another APN. A query
answered after the deadline starts no `CONNECT`. A `CONNECT` that succeeds
after the deadline is not reported and does not mark the context active:
- when a setup of the same cid on the same APN is waiting for the modem (the
  retry), the session is kept, and that setup finds it through its `CONNECT`
  query, without connecting it twice;
- otherwise nothing will use it, and it is released with a new `CONNECT`
  deactivate request (never a cancellation of the request in flight). A
  retry then connects again: one more connect cycle.

A session found active by the `CONNECT` query is used for the context only
when it is not one this service activated on another APN; such a session is
released and the setup answered `+CME ERROR: 30`, so that the retry
connects the right APN. A session the modem brought up on its own has no
known APN and is used as before. The context stays the one being set up, so
a read of it after the deadline may still connect.

`AT+CSCA?`: the SMS lane can be busy for up to 60 s with an `SMS_SEND`, so the
answer never waits. It is the SMSC the modem reported to the start-up
`SMS_CONFIGURATION` query, or the one it accepted since. When the modem has
none, or before that query answered, it is the last SMSC Android set, in the
form the simulated modem uses (`+CSCA: ,129` before Android set one); the modem
is then asked again, for the next read. `AT+CSCA=`: a refused or late set is
answered `OK`, because the HAL accepts nothing else, and logged as a warning;
`AT+CSCA?` keeps reporting what the modem holds until it accepts a new one.

`ATD` and `AT+CMUT=1`: a request whose capability answer comes after the
deadline is not sent, since Android took the command as failed. A request
already sent is not cancelled: a call the modem creates or ends afterwards is
reported by its `CALL_LIST` indications, as any other change. So a `DIAL` that
succeeds after the deadline creates a call that Android did not ask for as far
as it knows; its call tracker takes it as an unknown connection. This is rare:
`DIAL` completes once the INVITE is sent (voice contract §2). A `MUTE` that
succeeds after the deadline still mutes the uplink, and `AT+CMUT?` reports 1,
although Android's `setMute` failed.

`ATA`, `ATH`, `AT+CHLD` and `AT+VTS`: the Android 17 HAL writes them without
waiting for an answer, then goes on with its next command. A later answer
would reach it while another command waits for its own, and the HAL gives it
to that command if its filter accepts the form (`AtChannel.cpp`,
`Conversation::send`); `AT+CLCC`, for example, accepts `OK` and CME errors
(`RadioVoice.cpp:389-394`), so a late `OK` to `ATA` would read as "no call".
In MBIM mode they are therefore answered at once, like the simulated modem
does, and the `ANSWER`, `HANGUP` or `DTMF` request runs with no AT command
waiting: a failure is logged, and the outcome is visible only through the
call list (`CALL_LIST` indications, `AT+CLCC`), as the voice contract states.
Limit: an immediate answer can still reach the HAL after it wrote its next
command when that command was already queued, as with the simulated modem.

**Accepted limit: `AT+CMGS`.** A send ends only when the network answered at
the relay layer (RP-ACK or RP-ERROR, or the modem's TR1M timer), which can
take more than 3 s. The HAL accepts only `+CMGS: <mr>` for the PDU step and
gives it no longer timeout; the HAL image cannot be changed. An early
`+CMGS` would report a success that may not happen, and `+CMS ERROR` at a
deadline is no better than a timeout, since the HAL does not accept it
either. So the answer waits for the modem, and an SMS send slower than 3 s
makes the HAL time out, report the send as failed, close its channel and
reconnect with its init sequence. Nothing worse follows:
- the send is not cancelled: the modem may still deliver the message, so a
  retry by Android can send it twice;
- the late `+CMGS` or `+CMS ERROR` goes to the closed connection and is
  dropped; each connection has its own client identity, never reused, so it
  never reaches the new one;
- the SMS lane stays busy until the modem answers, at most 60 s: a send
  meanwhile waits behind it, and `AT+CSCA=` answers at its deadline.
