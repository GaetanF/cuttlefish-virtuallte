# Call audio state channel

The modem (`modem_simulator`) tells the patched WebRTC frontend (`webRTC`)
whether a call of the external MBIM modem needs audio. The frontend opens the
modem's audio streams and takes the client's microphone only while it does.
This document is the contract between the two ends.

## Transport

| | |
|---|---|
| Input | `MODEM_CALL_AUDIO_STATE_SOCKET=<absolute path>` in the modem's environment, next to `MODEM_MBIM_DEVICE`. The dispatcher sets it per instance, pointing into the instance's runtime directory: `/run/cuttlefish-virtuallte/instance-<N>/call-state.sock` ([activation.md](activation.md)). |
| Socket | UNIX domain, `SOCK_SEQPACKET`, a filesystem path (not abstract). |
| Listener | The frontend: it binds and listens on the path. |
| Client | The modem: it connects to the path. |
| Direction | Modem to frontend, but for one hello from the frontend on each connection ("Versions"). |

The modem also accepts `-call_audio_state_fd=<fd>`, an inherited socket that
is already connected. In that mode none of the connection rules below apply:
the socket is used as given for the life of the process. The two inputs are
exclusive.

## Message

One packet of 8 bytes, two little-endian `UINT32`: the version (1), then the
flags. Flag bit 0, `AUDIO_REQUIRED`, is set when a call is active, or when the
modem reported early media for it. A packet of another size or version is
ignored, and so are unknown flags. Format and constants:
`src/cuttlefish/host/libs/modem_call_audio/call_audio_state.h`
(`Encode`/`Decode`, `kHeartbeat`, `kTimeout`, `EncodeHello`).

## Versions

Version 1 is **frozen** as it is now, *with* the optional hello below: its
packet, flags and timings never change. (The hello was added to version 1
before any release relied on it; a frontend without it is still version 1.)
A change to them is a new version, which both ends must refuse to mix.

Frozen for **every** version, so that two versions can recognise each
other: a hello is one packet of exactly 8 bytes, the version as the first
little-endian `UINT32`, and bit 31 of the second set. A later version may
add to its own hello only after those 8 bytes, in another packet.

A refusal is not instant: the modem sends its current state as soon as it
connects, before it can read the frontend's hello, so the first state of
each connection may reach a frontend of another version before the modem
refuses it (that frontend refuses it too).

- **Hello.** On every connection the frontend sends one packet of 8 bytes:
  its version, then flags with only bit 31 (`kFlagHello`) set. The modem
  reads it without blocking, before each send.
- **The modem** that receives a hello of another version logs, once per
  version, at ERROR: "Refusing the frontend at <path>: it speaks call audio
  state protocol version X, this modem_simulator version 1; no call state is
  sent to it" (nothing after the first state, above), closes the connection and retries later as for a lost
  frontend. A frontend that sends no hello (one built before the hello) gets
  the state as before.
- **The frontend** that receives a state message of another version logs at
  ERROR: "Refusing the call state connection from modem_simulator: it
  speaks call audio state protocol version X, this frontend version 1: no
  call audio", closes that connection, and plays no call audio until a
  modem of its version connects.
- With `-call_audio_state_fd`, the modem reads no hello: the descriptor's
  other end is the launcher's choice.

The AT commands and the call behaviour do not depend on this channel.

## When the modem sends

- **On every connection**, the current state, at once. A new modem process
  has no call yet, so its first message says "not required".
- **On every change** of the state.
- **Every heartbeat** (`kHeartbeat`, 1 s), the current state again.
- **On exit** (the `STOP` request), "not required", before it closes the
  connection.

Sends never block. A packet that does not fit in the socket's buffer, because
the frontend is not reading, is dropped; the next heartbeat repeats the state.

## Connection and reconnection (modem side)

- Connecting never blocks the modem: the socket is non-blocking, and the AT
  and MBIM paths do not wait for it.
- No listener (`ENOENT`: no file; `ECONNREFUSED`: a file nobody listens on;
  `EAGAIN`: a full backlog) is normal: the frontend may start later. The
  modem tries again after 100 ms, then doubles the delay up to the heartbeat
  period, 1 s.
- Any other connection error is a configuration or permission problem: for
  example `EACCES` or `EPERM` (file modes, a sandbox), `ENOTDIR`,
  `EPROTOTYPE` (the frontend listens with another socket type), or a failed
  `socket()`. The modem logs it at ERROR, with the path and the error, when
  it first appears and whenever the error changes, and keeps retrying with
  the same backoff: the frontend may still fix it. The modem does not exit.
- A send that fails other than for a full buffer (`EPIPE`, `ECONNRESET`,
  `ENOTCONN`, ...) means the frontend went away. The modem closes the socket
  and connects again at once, then backs off as above. A listener that drops
  every connection before a message is delivered gets the backoff from the
  first retry.
- A frontend that goes away is noticed on the next send, so at the latest on
  the next heartbeat. Once the frontend listens again, the modem connects and
  resends its state within the backoff cap (1 s, equal to the heartbeat)
  plus one send: either the retry loop is running, or the next heartbeat
  notices the old connection is gone and connects at once.
- Logging, never once per attempt:
  - each connection and each loss of one, once ("Connected to",
    "Disconnected from", at INFO and WARNING);
  - a connection error other than "no listener", once per distinct error, at
    ERROR, and a return to "no listener" after one, at INFO;
  - a send dropped on a full buffer, once per run of failures, at WARNING.
- The modem never takes `SIGPIPE`: it sends with `MSG_NOSIGNAL`, and ignores
  the signal as a process.

## Frontend side (listener)

Implemented by the patched webRTC (`CallAudioStateListener` and
`ModemAlsaBridge`, `docs/webrtc-patch.md`), which listens only when
`MODEM_AUDIO_DEVICE` selects the ALSA transport.

- Only its own user can connect: the socket file has mode 0600, and a
  connection whose peer (`SO_PEERCRED`) is another user is closed at once,
  without replacing the current one. The modem must run as the frontend's
  user.
- It accepts a new connection at any time. The newest connection is the
  modem's current one: a new connection replaces any earlier one, whose
  remaining packets are stale.
- Its startup checks on the path are stricter than the modem's on one point:
  the directory must not be writable by its group either. A directory of
  its own per instance, owned by the user both run as with mode 0700, passes
  both (`docs/webrtc-patch.md`).
- On each connection it sends its hello ("Versions"). Until the first
  message of a connection arrives, the call state is unknown, and the
  frontend plays no call audio. A message of another version closes the
  connection ("Versions").
- Staleness: when no message arrives for `kTimeout` (3 s, three heartbeats),
  the frontend treats call audio as not required and releases the
  microphone. A modem that is gone therefore never keeps it.
- A closed connection (EOF) means "not required" until the modem connects
  again.

## Resynchronisation

Neither side keeps state across a restart of the other:
- **Modem restart:** the new process connects and sends its state at once.
- **Frontend restart:** the modem notices on its next send, reconnects, and
  sends its current state, including any change made while it was
  disconnected.

## Errors

The modem logs an explicit message and exits with a non-zero status at
startup when:
- `MODEM_CALL_AUDIO_STATE_SOCKET` is set but empty;
- it is not an absolute path;
- it is longer than a UNIX socket address holds (107 bytes on Linux, the size
  of `sun_path` minus its terminating NUL);
- both `MODEM_CALL_AUDIO_STATE_SOCKET` and `-call_audio_state_fd` are given;
- with the modem's sandbox enabled (`docs/sandbox.md`), the path is not
  canonical (`//`, `.` or `..`), is under `/proc`, `/sys` or `/dev`, or is
  directly in a shared directory (`/`, `/tmp`, `/run`, `/var/run`,
  `/var/tmp`, `/dev/shm`); or its directory does not exist, has a symbolic
  link anywhere in its path, is owned by another user than the modem's, or is
  writable by others.
  The socket itself need not exist yet, but its directory must: the launcher
  creates one per instance, owned by the modem's user, before it starts the
  modem.

A missing or refused listener is not an error, and other connection errors
are logged but not fatal (see above).

## Sandbox access

The modem connects again whenever the frontend restarts, so this access is
needed for the whole life of the process, not only at startup:
- the `socket(AF_UNIX, SOCK_SEQPACKET)`, `connect`, `send`/`sendto` and
  `close` system calls;
- search (execute) permission on every directory of the path;
- write permission on the socket file, which `connect` requires;
- in a sandbox that restricts connecting to pathname UNIX sockets, the right
  to connect to this path.

The modem's own sandbox (`docs/sandbox.md`) allows the system calls. Its
Landlock rules need no entry for the socket: Landlock, up to ABI 6, does not
mediate `connect()` to a pathname socket.

Nothing is created or removed by the modem: the frontend owns the socket file.
