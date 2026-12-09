# Known upstream issues

Problems of Cuttlefish v1.57.15 that this repository keeps as they are,
because it changes no upstream behaviour. Each one was checked against the
v1.57.15 sources (paths below are under `base/cvd/cuttlefish/`).

## Abstract monitor socket: name length mismatch

The modem's monitor socket is the abstract name `modem_simulator<host_id>`.

- The modem binds it with `Fd::SocketLocalServer`, which passes
  `sizeof(sockaddr_un)` to `bind` (`common/libs/fs/fd.cc:359-377`). The name
  is therefore padded with NULs to the whole `sun_path`.
- Every upstream client connects with `Fd::SocketLocalClient`, whose address
  length is the name's own (`MakeAddress`, `common/libs/fs/fd.cc:93-116`:
  `offsetof(sockaddr_un, sun_path) + 1 + strlen(name)`).

Abstract names match on their full length, so every such connect is refused
(`ECONNREFUSED`). The vendored copy in `third_party/cuttlefish/` is the
same. Consequences:

| Client | Upstream code | Effect |
|---|---|---|
| run_cvd's `STOP` | `StopModemSimulator`, `host/commands/run_cvd/launch/modem.cpp:38-48` | Refused. run_cvd logs "The connection to modem simulator is closed", and `KillSubprocessFallback` (`process/subprocess.cc:164-167`) kills the modem with `SIGKILL`. The modem never answers `STOP`, so it does **not save its nvram** (`modem_nvram.json`) when run_cvd stops it. |
| Calls and SMS between instances | `ModemService::ConnectToRemoteCvd` (`host/commands/modem_simulator/modem_service.cpp:90-99`) | Refused. The modem logs "Failed to connect to remote cuttlefish: <port>". A dial to another instance's port (6520 to 6527) ends in `+CME ERROR: 30`; an SMS is reported sent (`+CMGS`) and never arrives. |
| `cvd_send_sms` | `host/commands/cvd_send_sms/main.cc:67-70` | Refused: an SMS cannot be injected into a modem with it. |

A client that connects with the padded length reaches the modem; this
repository's tests do (`sandbox_modem_test`: `STOP`, and a remote call sent
to the modem's monitor socket).

Under upstream's sandbox2 policy, the modem ran in a private network
namespace, which cut these clients off a second, independent way
(`docs/sandbox.md`, "From sandbox2 to Landlock and seccomp").

## Known races (imported modem code)

Not an upstream issue: a race in the modem code this repository imports from
the validated MBIM SIM branch, which stays frozen until lab qualification.
It is recorded here, unchanged. (The one exception to that freeze, the call
audio state protocol check in `call_audio_notifier.{h,cpp}`, commit
`099b5f3`, is in `UPSTREAM.md`, "Local modifications".)

### STOP can answer "OK" before the MBIM device is closed

- **Code.**
  - `src/modem/main.cpp:284-295`: on `STOP`, main drops the modems, then
    `mbim.reset()`, then writes "OK". It assumes that `mbim.reset()` joins
    the MBIM backend thread, so that the device is closed before "OK".
  - `src/modem/mbim_radio.cpp:23-33`: the backend's result observer takes
    `weak_radio.lock()` on the backend thread, holding a strong reference
    while it handles a result.
  - `src/modem/mbim_backend.cpp:1347-1362`: `Shutdown()`, when called on the
    backend thread itself, detaches the thread instead of joining it.
- **Mechanism.** When `mbim.reset()` in main lands while the observer holds
  that strong reference (an indication and its follow-up commands are still
  being handled), the last `MbimRadio` reference is dropped on the backend
  thread. `~MbimBackend` then runs there and `Shutdown()` detaches. Main
  writes "OK" and returns; the process can exit before the loop runs
  `Stop()`, then `MaybeClose()` and `mbim_device_close`, so `MBIM_CLOSE` is
  never written to the device.
- **Seen in.** `sandbox_modem_test`, test
  `RespondingMbimModemDrivesTheCallAudioState`
  (`src/sandbox/unittest/sandbox_modem_test.cpp:907-944`): it sends `STOP`
  right after the call state becomes 1, and occasionally `WaitForClose`
  fails after 20 s. The test is kept as it is, not weakened; a run that
  fails on it is recorded and rerun.
- **Impact in production: none today.** run_cvd's `STOP` never reaches the
  modem (the abstract socket issue above): run_cvd kills the modem with
  `SIGKILL`, so no clean close happens on any path, and the modem opens the
  device afresh at its next start.
- **Proposed fix (after lab qualification).** An explicit, synchronous
  backend shutdown that main calls before "OK": it posts `Stop()` and joins
  the backend thread from main, whatever thread later drops the last
  reference, so the device is closed before "OK" is written.
