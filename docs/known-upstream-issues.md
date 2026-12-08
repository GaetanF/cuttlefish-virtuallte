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
