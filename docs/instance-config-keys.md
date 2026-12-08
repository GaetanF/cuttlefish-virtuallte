# Instance configuration read by modem-mbim

`modem-mbim` reads the instance configuration that `assemble_cvd` writes
(`cuttlefish_config.json`). It reads it the way upstream `modem_simulator`
reads it through `CuttlefishConfig::Get()->ForDefaultInstance()` in Cuttlefish
v1.57.15. The reader is `src/config/instance_config.{h,cpp}` (`InstanceConfig`).
It parses the file with jsoncpp and reads only the keys below.

Line references are to Cuttlefish v1.57.15 (de4c8b9), under
`base/cvd/cuttlefish/host/libs/config/`.

## Finding the file and the instance

| Input | Meaning | Upstream |
|---|---|---|
| `CUTTLEFISH_CONFIG_FILE` (environment) | Path of the config JSON. The launcher (`cvd_internal_start`, `start/main.cc:368`) and `cvd` (`cli/utils.cpp:104-107`) set it; run_cvd does not set it but inherits it, and the processes it launches inherit it from run_cvd's environment (`process/command.cc:107`). | `cuttlefish_config.cpp:461-467` (`CuttlefishConfig::Get`), `config_constants.h:25` |
| `HOME` (environment) | Without `CUTTLEFISH_CONFIG_FILE`, the file is `$HOME/.cuttlefish_config.json` (`./.cuttlefish_config.json` without `HOME`). | `config_utils.cpp:90-92` (`GetGlobalConfigFileLink`) |
| `CUTTLEFISH_INSTANCE` (environment) | Instance number. A `vsoc-` or `cvd-` prefix is dropped; a value ≤ 0 means 1. | `config_utils.cpp:38-77` (`InstanceFromString`, `InstanceFromEnvironment`, `GetInstance`) |
| `USER` (environment) | Without `CUTTLEFISH_INSTANCE`: the instance number of a `vsoc-NN` user, else 1. | `config_utils.cpp:54-72` |
| `ANDROID_HOST_OUT`, else `HOME`, else `.` (environment) | Base directory of host artifacts. The modem reads `etc/modem_simulator/files/iccprofile_for_sim<N>[_for_CtsCarrierApiTestCases].xml` and `etc/modem_simulator/files/numeric_operator.xml` under it. | `config_utils.cpp:105-108` (`DefaultHostArtifactsPath`) |

A relative path is made absolute against the current directory, and a
config file that cannot be parsed is an error, as in
`CuttlefishConfig::LoadFromFile` (`cuttlefish_config.cpp:484-498`).
`modem-mbim` then logs `Unable to read the Cuttlefish config file <path>` and
exits with status 1. Upstream dereferences the missing config and crashes.

## JSON keys

`<id>` is the instance number as a decimal string.

| Key | Type | Meaning and use in the modem | Upstream |
|---|---|---|---|
| `root_dir` | string | Runtime root of the device group. The instance directory is `<root_dir>/instances/cvd-<id>`, made absolute. It is **not** read from the `instance_dir` key. The modem uses it for `logs/modem_simulator.log` and `logs/launcher.log` (its log files), `modem_nvram.json` (persisted modem state) and `iccprofile_for_sim<N>[_for_CtsCarrierApiTestCases].xml` (SIM profile, legacy path). | `cuttlefish_config.cpp:83-86` (`root_dir`), `:509-515` (`instances_dir`, `InstancesPath`); `cuttlefish_config_instance.cpp:61` (`IdToName`), `:82-84` (`instance_dir`), `:2069-2072` (`PerInstancePath`), `:2109-2117` (`PerInstanceLogPath`), `:1424-1426` (`launcher_log_path`) |
| `instances` | object | Per-instance values, keyed by `<id>`. | `cuttlefish_config.cpp:51`, `cuttlefish_config_instance.cpp:59`, `:78-80` (`Dictionary`) |
| `instances.<id>.modem_simulator_host_id` | integer | Host id of this modem (assemble_cvd writes `1000 + <id>`). Names the monitor socket `modem_simulator<host_id>` in the abstract namespace, where the modem accepts the `STOP` request and remote calls and SMS from other instances. The upstream clients of that socket (run_cvd's `STOP`, other modems, `cvd_send_sms`) connect with a shorter address than the modem binds and are refused (`docs/known-upstream-issues.md`). Also the number this modem gives to remote peers (`ModemService::GetHostId`). | `cuttlefish_config_instance.cpp:1730-1733` |
| `instances.<id>.ril_ipaddr` | string | Guest IPv4 address, returned in `+CGCONTRDP` as `<ril_ipaddr>/<ril_prefixlen>`. | `cuttlefish_config_instance.cpp:1229-1236` |
| `instances.<id>.ril_prefixlen` | unsigned integer | Prefix length of that address (truncated to 8 bits). | `cuttlefish_config_instance.cpp:1256-1263` |
| `instances.<id>.ril_gateway` | string | Gateway returned in `+CGCONTRDP`. | `cuttlefish_config_instance.cpp:1238-1245` |
| `instances.<id>.ril_dns` | string | DNS servers returned in `+CGCONTRDP`. | `cuttlefish_config_instance.cpp:1220-1227` |

A missing key reads as jsoncpp's null value, as upstream: an empty string for
the string keys and 0 for the numbers. A key of the wrong JSON type makes
jsoncpp throw, as upstream does. For an activated instance the dispatcher
checks these keys and their types before it starts the modem, and refuses
to start it when one is missing or of the wrong type
([compatibility.md](compatibility.md)); the dispatcher and the webRTC
patch also read `instances.<id>.enable_audio` (boolean).

## Command line and other environment

These are not part of the config file. They are listed here because they are
the rest of what run_cvd passes to the modem.

| Input | Meaning |
|---|---|
| `-server_fds=<fd>[,<fd>…]` | Inherited listening sockets, one per simulated modem. Passed by run_cvd (`run_cvd/launch/modem.cpp`). |
| `-sim_type=<1\|2>` | 1: normal SIM. 2: SIM for CtsCarrierApiTestCases. Passed by run_cvd. |
| `-call_audio_state_fd=<fd>` | Socket that tells the WebRTC frontend whether a call needs audio. Passed only by a run_cvd carrying the call-audio change. Exclusive with `MODEM_CALL_AUDIO_STATE_SOCKET`. |
| `MODEM_MBIM_DEVICE` | Absolute path of the MBIM character device. When it is set, the modem uses the MBIM backend. |
| `MODEM_CALL_AUDIO_STATE_SOCKET` | Absolute path of the WebRTC frontend's listening `SOCK_SEQPACKET` socket for the call audio state ([call-audio-state.md](call-audio-state.md)). Set by the dispatcher, not by run_cvd. Exclusive with `-call_audio_state_fd`. |
| `CF_CONSOLE_SEVERITY`, `CF_FILE_SEVERITY` | Log thresholds for stderr and the log files (`cuttlefish/common/libs/utils/tee_logging.cpp`). |
