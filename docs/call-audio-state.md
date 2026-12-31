# Call audio state protocol

With the sound card transport (`--audio-device`), the modem tells webRTC when a
call needs audio, so that webRTC opens the card and takes the user's microphone
only then. The audio socket transport does not use this channel.

Message format and constants:
`src/cuttlefish/host/libs/modem_call_audio/call_audio_state.h`. The webRTC patch
contains an identical copy, which `scripts/check-call-audio-state-header.sh`
checks.

## Transport

- A UNIX `SOCK_SEQPACKET` socket, at the path given to both programs in
  `MODEM_CALL_AUDIO_STATE_SOCKET`. The dispatchers set it to
  `/run/cuttlefish-virtuallte/instance-<N>/call-state.sock`.
- webRTC listens; the modem connects.
- Both run as the same user. webRTC refuses connections from any other.

The modem also accepts an already connected socket with
`-call_audio_state_fd=<fd>`. The two options are exclusive.

## Messages

Every packet is 8 bytes: two little-endian 32-bit integers, the version (1) and
the flags.

| Direction | Flags | Sent |
|---|---|---|
| modem to webRTC | bit 0: audio required | on connection, on each change, every second, and as "not required" on exit |
| webRTC to modem | bit 31: hello | once per connection |

## Versions

Version 1 is frozen: any change to the packet, the flags or the timings needs a
new version. In every version, a hello must remain an 8-byte packet with the
version first and bit 31 set, so that two versions can recognise each other.

Each side refuses another version: it logs an error with both numbers and closes
the connection. AT commands and calls still work, without audio. A webRTC that
sends no hello is accepted.

## Connection

- The modem never blocks on this socket. If webRTC is not there, it retries after
  100 ms, then doubles the delay up to 1 s.
- webRTC keeps only the newest connection.
- webRTC stops call audio when the connection closes, or when it has received
  nothing for 3 s.

Either program can therefore restart at any time: the state is sent again within
about a second.

## Errors

The modem exits at startup if the path is empty, relative or longer than 107
bytes, or if both options are given. With the sandbox on, the path must also be
canonical, and its directory must exist, belong to the modem's user and not be
writable by others.

webRTC has the same rules, and its directory must not be group-writable either.
A directory per instance with mode 0700 satisfies both.

A missing listener is not an error. Other connection errors are logged and
retried.
