# MBIM backend of the modem simulator

With `MODEM_MBIM_DEVICE` set, `modem_simulator` drives an external MBIM modem
instead of simulating one. This page describes how it answers Android's AT
commands in that mode. Without the variable, it behaves as upstream.

It targets VirtualLTE, but only the voice service is specific to it
([voice contract](virtuallte_voice_contract.md)). References to the HAL are to
the ranchu radio HAL of Android 17.

## 1. Configuration

| Variable | Meaning |
|---|---|
| `MODEM_MBIM_DEVICE` | the MBIM device, for example `/dev/cdc-wdm0` |
| `MODEM_CALL_AUDIO_STATE_SOCKET` | see [call-audio-state.md](../../../docs/call-audio-state.md) |

The dispatcher sets both. One device backs exactly one simulated modem: with
more than one modem channel, the program refuses to start.

## 2. Calls

MBIM has no standard call control. Calls need the voice service of the voice
contract, which the modem must announce in `DEVICE_SERVICES`. Without it, call
commands fail with `+CME ERROR: 4`; data and SMS still work. DTMF and mute are
optional parts of that service.

**Mute.** The HAL sends `AT+CMUT=0` in its init sequence and accepts only `OK`:

- `AT+CMUT=0` is always answered `OK` at once, then applied.
- `AT+CMUT=1` during a call waits for the modem's answer.
- Without a call, the value is kept and applied to the next call.
- `AT+CMUT?` reports what the modem last confirmed.

## 3. Startup order

The MBIM device must exist when the program starts. If it disappears, the modem
stays unavailable until the instance is restarted: there is no reconnection.

## 4. Call audio

Audio does not go through this program. webRTC exchanges it directly with
VirtualLTE's socket or the modem's sound card
([webrtc-patch.md](../../../docs/webrtc-patch.md)). With the sound card, this
program tells webRTC when a call needs audio: when a call is active. Contract v1
cannot report early media, so there is no ringback audio from the network.

## 5. SIM identity

The identity comes only from the modem, never from the XML profile:

| MBIM service | Used for |
|---|---|
| `SUBSCRIBER_READY_STATUS` | SIM state, IMSI, ICCID, phone numbers |
| `HOME_PROVIDER` | the home network, hence the MNC length |
| `PIN`, `PIN_LIST` | PIN state, attempts, PIN changes |

### HPLMN and MNC length

The MNC length written in `EF_AD` comes from `HOME_PROVIDER`, if its value has 5
or 6 digits and starts the IMSI. Otherwise it is unknown: `EF_AD` answers "file
not found", an error is logged, and Android guesses the length. The program never
guesses it.

In VirtualLTE, set `[sim] mnc_length` when `[sim] imsi` is set.

### AT commands

| Command | Answer |
|---|---|
| `AT+CPIN?` | `READY`, `SIM PIN`, `SIM PUK`; `+CME ERROR: 10` if the SIM is absent, unknown or has no readable ICCID; `14` if it is in error |
| `AT+CIMI`, `AT+CICCID` | the modem's values; the IMSI is refused while the SIM is locked |
| `AT+CNUM` | one line per phone number |
| `AT+CPIN=` | enters a PIN, unblocks with a PUK, or changes the PIN |
| `AT+CPINR=` | the remaining attempts, `-1` if unknown |
| `AT+CLCK="SC"`, `AT+CPWD="SC"` | PIN lock and PIN change |
| `AT+CRSM` | the files below; any other: `+CRSM: 106,130` |
| `AT+COPS?` | the serving network, named by the modem |
| `AT+CMGW`, `AT+CMGD` | a store in memory, not in the SIM |

Refused with `+CME ERROR: 4`: low-level SIM access (`AT+CSIM`, `AT+CCHO`,
`AT+CCHC`, `AT+CGLA`, `AT^MBAU`...), PIN2, and lock facilities other than `SC`.

### Rebuilt SIM files

| File | Content |
|---|---|
| `EF_ICCID` (2FE2) | the ICCID |
| `EF_IMSI` (6F07) | the IMSI |
| `EF_AD` (6FAD) | normal operation and the MNC length |
| `EF_MSISDN` (6F40) | one 28-byte record per phone number, or one empty record |

They are read-only. `EF_IMSI` and `EF_MSISDN` cannot be read while the SIM is
locked. Other files, such as `EF_SPN`, and the ISIM are not available.

### SIM changes

- Every answer and indication goes through one cache with a revision number. An
  answer older than the last indication is dropped, so an old identity never
  comes back.
- The HAL re-reads the SIM only when the radio state changes, so each real change
  is sent as an unsolicited `+CFUN: <n>`.
- **Hot-swap limit:** a SIM change without a radio change is not signalled to
  Android. It is seen at the next airplane mode or restart.

### Secrets in the logs

AT lines are logged through `RedactAtCommand` and `RedactAtResponse`
(`at_redact.h`), which replace PINs, PUKs, passwords and SIM authentication data
with `***`. Use them for any new log of an AT line. libmbim's message traces are
disabled.

## 6. Answer time

The HAL sends one command at a time and waits 3 s for an answer it accepts. A late
or unexpected answer resets the whole channel. The rules are:

- a command that waits for the modem is answered **within 2000 ms** of its
  reception, with one deadline per command, in a form that the HAL accepts;
- the MBIM request is not cancelled at the deadline. Its result updates the state
  but sends no second answer;
- the backend ends voice and SIM requests after 10 s, without affecting the
  others: radio, SIM, voice and SMS use separate queues.

| Command | Waits for | At the deadline |
|---|---|---|
| `ATD`, `AT+CMUT=1` | the voice service | `+CME ERROR: 100` |
| `ATA`, `ATH`, `AT+CHLD`, `AT+VTS` | nothing: the HAL does not read their answer | |
| `AT+CFUN=<n>` | the radio state | `OK`, the only answer accepted; the real state follows as `+CFUN:` |
| `AT+COPS=` | the registration request | `+CME ERROR: 100` |
| `AT+CGCONTRDP=<cid>` | the data session | `+CME ERROR: 100`; Android retries and reuses a session connected meanwhile |
| `AT+CSCA=` | the SMS service | `OK`, the only answer accepted |
| `AT+CSCA?` | nothing: the last known value | |
| `AT+CPIN?`, `AT+CIMI`, `AT+CICCID`, `AT+CNUM` | the SIM state, at startup | `+CME ERROR: 10` |
| `AT+CMGS` | the network's acknowledgement, up to 60 s | none, see below |

**SMS limit.** The HAL accepts only `+CMGS`, which must not be sent before the
network has accepted the message. If the network takes more than 3 s, the HAL
reports a failure and reconnects, although the message may still be delivered. A
retry can then send it twice.
