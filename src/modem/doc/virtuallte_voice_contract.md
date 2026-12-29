# VirtualLTE voice contract (v1)

Status: **frozen, v1** (2026-12-05). This version is the reference handed to
the VirtualLTE project. It no longer changes: any change to the MBIM service,
CALL_LIST or the audio packets requires a new contract version, announced
through `CAPABILITIES` (§1). Startup and sandbox constraints on the Cuttlefish
side are described in `virtuallte_startup_and_sandbox.md`.

Cuttlefish implements its side:
- call control in modem_simulator: `mbim_voice_codec.{h,cpp}`,
  `mbim_backend.cpp` and `call_service.cpp`;
- call audio in the WebRTC frontend: `host/frontend/webrtc/modem_audio_bridge.{h,cpp}`
  and `audio_handler.cpp`.

VirtualLTE implements neither the voice service nor the audio transport yet.
Until it does, every call operation made through MBIM fails with
`+CME ERROR: 4`. No call is ever simulated.

> Editorial note (2026-12-29), not a change of contract v1: the paragraph
> above describes the day of the freeze and is obsolete. VirtualLTE 0.3.0
> and its NR6 candidate (0.3.1~nr6.1) implement the voice service and the
> audio transport. Every interface and normative behaviour of this document
> is unchanged.

MBIM defines no call control: the standard services cover data, SMS, USSD and
phonebook only, and libmbim's `ms-voice-extensions` carries only NITZ. Call
control therefore uses a vendor service, carried in ordinary MBIM COMMAND,
COMMAND_DONE and INDICATE_STATUS messages on the same control channel.

## 1. Discovery

| Item | Value |
|---|---|
| Service UUID | `4c0a7e3d-5b61-4f0e-9d2a-6b8f13c5e9a1` |
| Contract version | `1` |

1. VirtualLTE lists the UUID in `DEVICE_SERVICES`, with CIDs 1–7 and
   CID 6 as a notification.
2. modem_simulator registers the UUID as a custom service.
3. modem_simulator queries `CAPABILITIES` on the first call-related AT
   command:
   - a definite answer, supported or not, is cached;
   - a failed query (modem lost or no reply) is not cached and is asked
     again next time;
   - a CALL_LIST indication also proves support without any query.
4. Voice is reported unsupported if the UUID is absent, the query fails, or
   the version is not `1`.

## 2. Commands

All integers are little-endian UINT32. Strings are standard MBIM strings:
an `offset`/`size` pair, UTF-16LE, no terminator, padded to 4 bytes. The
offset is relative to the start of the enclosing structure. A number is at
most 64 characters; it may start with `+` and may contain `0-9 * #`.

| CID | Name | Type | Request | COMMAND_DONE payload |
|---|---|---|---|---|
| 1 | CAPABILITIES | query | — | `Version`, `AudioFormats` (bitmask, §4) |
| 2 | DIAL | set | `Number` (string pair + data) | `CALL_LIST` (§3), containing at least the new call |
| 3 | ANSWER | set | `CallId` | empty |
| 4 | HANGUP | set | `CallId` | empty. Also used to reject an incoming call. |
| 5 | DTMF | set | `CallId`, `Digit` (ASCII `0-9*#A-D`), `DurationMs` (0 = network default) | empty |
| 6 | CALL_LIST | query / indication | — | `CALL_LIST` |
| 7 | MUTE | set | `Mute` (0 or 1) | empty. Mutes the uplink (`AT+CMUT`): VirtualLTE sends silence or comfort noise instead of the microphone. |

### Statuses

Failures use standard MBIM status codes in COMMAND_DONE. modem_simulator
maps them to AT errors:

| MBIM status | AT error |
|---|---|
| `NOT_REGISTERED` (7) | `+CME ERROR: 30` |
| `NO_DEVICE_SUPPORT` (9) | `+CME ERROR: 4` |
| `INVALID_PARAMETERS` (21) | `+CME ERROR: 50` |
| any other status | `+CME ERROR: 3` |
| malformed reply, backend unavailable | `+CME ERROR: 30` |
| capability query failed or voice unsupported | `+CME ERROR: 4` |
| no reply 2000 ms after the AT command arrived (`ATD`, `AT+CMUT=1`) | `+CME ERROR: 100` |

These errors answer `ATD` and `AT+CMUT=1` only. `ATA`, `ATH`, `AT+CHLD` and
`AT+VTS` are answered `OK` at once (or `+CME ERROR: 4` when the voice service
is already known not to support them): the Android 17 HAL does not wait for
their answer, so the failure of ANSWER, HANGUP or DTMF is only logged.

- Voice failures never mark the modem unavailable. This covers MBIM
  statuses, timeouts and malformed payloads. Voice has its own request lane,
  so a faulty voice implementation cannot take down data sessions or SMS.
- A command must therefore complete within 10 s. DIAL completes once the
  INVITE is sent, not when the call is answered: progress (alerting,
  connected) comes through CALL_LIST indications.

### Acknowledgment semantics

- A successful ANSWER, HANGUP or DTMF means only that the request was
  accepted. The resulting state change must arrive as a CALL_LIST
  indication. A refused one is visible to Android only through the call
  list, which stays as it was.
- modem_simulator never changes a call's state on its own, except to drop
  every call when the radio turns off or the modem is lost.

## 3. CALL_LIST

```
UINT32 CallCount                 (≤ 16)
OL_PAIR CallRef[CallCount]       offset (from start of buffer), size
CallRecord:
  UINT32 CallId                  ≠ 0, unique while the call exists
  UINT32 State                   0 active, 1 held, 2 dialing, 3 alerting,
                                 4 incoming, 5 waiting, 6 released
  UINT32 Direction               0 mobile-originated, 1 mobile-terminated
  UINT32 EndCause                3GPP TS 24.008 cause, or SIP status; 0 if unknown
  OL_PAIR Number                 offset from start of CallRecord, size
  WCHAR  Number[]
```

- **Complete-list rule:** the list must always contain every current
  call. A call that is missing from a list is treated as ended.
  - A call in state 6 is removed.
  - An empty list means there are no calls.
- **When indications are sent:** VirtualLTE must send a CALL_LIST
  indication on every state change. This includes a new incoming call,
  alerting, connected, released by either side, and failure.
- **Incoming calls:** an incoming call is announced only by an indication
  with state 4 (incoming) or 5 (waiting). modem_simulator then sends `RING`
  and Android reads `+CLCC`.
- **Recovery:** if an indication is malformed, modem_simulator queries
  CALL_LIST to resynchronize.

## 4. Audio transport

Media does not go through MBIM. It goes through a UNIX socket between
VirtualLTE and the Cuttlefish WebRTC frontend, which plays the call on the
client's speaker and takes the client's microphone.

| Item | Value |
|---|---|
| Socket | `SOCK_SEQPACKET` UNIX socket **served by VirtualLTE**, one per Cuttlefish instance, at a path of VirtualLTE's choosing. Cuttlefish connects to it; VirtualLTE knows nothing about Cuttlefish. |
| Configuration | `MODEM_AUDIO_SOCKET=<absolute path>` in the environment of `launch_cvd`/`run_cvd`, next to `MODEM_MBIM_DEVICE`. Unset: no call audio, nothing changes. |
| Location | The socket must sit in a directory dedicated to VirtualLTE (e.g. `/run/virtuallte/cvd-1/audio.sock`): under the process sandboxer, that directory is exposed read-only to the WebRTC frontend, and nothing else. Shared directories (`/tmp`, `/run`, `/var/run`, `/var/tmp`, `/dev/shm`, `/`) and `/proc`, `/sys`, `/dev` are refused. The socket must exist when Cuttlefish starts under the sandboxer. |
| Access | VirtualLTE sets the socket's permissions; the Cuttlefish user needs write access to it (connect). |
| Reconnection | Cuttlefish connects when its frontend starts and reconnects every second while the socket is missing, refused or closed. VirtualLTE may restart and recreate its socket at the same path at any time; one Cuttlefish connection at a time is expected. |
| Byte order | little-endian |

Each packet is one datagram: a 16-byte header, then the payload.

```
UINT32 Type        1 START, 2 STOP, 3 AUDIO
UINT32 CallId      the CALL_LIST CallId (≠ 0)
UINT32 Sequence    per direction, +1 per packet (informative)
UINT32 Format      one AudioFormats bit: 1 = PCM S16LE mono 8 kHz,
                   2 = PCM S16LE mono 16 kHz
INT16  Samples[]   AUDIO only: exactly 20 ms (160 or 320 samples)
```

| Packet | Direction | Meaning |
|---|---|---|
| START | VirtualLTE → Cuttlefish | The call's media is up (call active). Cuttlefish takes the microphone and starts sending uplink AUDIO every 20 ms in the same format. A START for another call replaces the current one; a repeated START is ignored. |
| STOP | VirtualLTE → Cuttlefish | The call's media is down (held, released or failed). Cuttlefish releases the microphone and stops the uplink. A STOP for another call is ignored. |
| AUDIO | VirtualLTE → Cuttlefish | Decoded downlink of the remote party, mixed into the client's audio. Dropped if it is not for the started call, in its format, of exactly 20 ms. |
| AUDIO | Cuttlefish → VirtualLTE | Client microphone, paced in real time. Sent without blocking: a frame VirtualLTE does not read in time is dropped. |

Call audio also stops when the connection is lost, VirtualLTE sends an
unknown or malformed packet (Cuttlefish then closes the connection and
connects again), or the frontend stops, so the microphone is never held by
a call that is gone. After a reconnection, VirtualLTE sends START again for
a call that still has media.

### Who decides what

- **Lifecycle:** VirtualLTE is the source of truth for calls, so it drives
  call audio with START and STOP. modem_simulator only mirrors call state for
  Android; it is a separate process and is not involved in media.
- **Microphone arbitration:** while a call has audio, the call owns the
  microphone, as with a real modem. If Android records during the call, it
  gets silence: the client's microphone goes only to the call. When the call audio stops,
  Android's recording gets the microphone back.
- **Downlink mixing:** the call is one more stream in the frontend's
  `AudioMixer`, next to Android's playback, upmixed to stereo and resampled
  to the mixer rate.
- **Uplink mute:** during a call, `AT+CMUT=1` is sent to VirtualLTE (CID 7)
  and answered OK only once VirtualLTE applied it. `AT+CMUT=0` is answered OK
  at once (it is part of the HAL's init sequence) and then sent. Without a
  call, the value is kept and sent when the next call appears
  (external_modem.md §2).
- **DTMF:** out of band, through CID 5 (RFC 4733 on the IMS side); never
  in-band in the PCM.
- Codec work (AMR/EVS), RTP, jitter buffering and packet loss concealment are
  VirtualLTE's: the socket carries plain PCM.

### Why the bridge is on the host and not in Android

With a real modem, in-call audio stays inside the modem: Android only
switches audio mode, and the modem drives the speaker and microphone. The
WebRTC frontend plays that role here, so no change to Android, its kernel,
or its audio or Radio HAL is needed.

## 5. What VirtualLTE needs to provide

1. The vendor service of §1–3: DEVICE_SERVICES entry, CIDs 1–7, and
   CALL_LIST indications.
2. Mapping onto its IMS stack: SIP INVITE, 180/200, BYE/CANCEL, 486/603 for
   reject, and RFC 4733 DTMF.
3. The audio server of §4: one socket per instance, START/STOP with the
   call's media state (again after each new connection), decoded downlink
   and real-time uplink, codecs and RTP.
4. Hold, swap and conference are outside v1. modem_simulator answers
   `AT+CHLD=2/3/4` with `+CME ERROR: 4`.
