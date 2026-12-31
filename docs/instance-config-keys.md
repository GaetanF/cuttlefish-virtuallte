# Instance configuration read by the modem

The modem reads the `cuttlefish_config.json` written by `assemble_cvd`, as the
official one does, but only the keys below. The reader is
`src/config/instance_config.cpp`. When a key is added here, add it to
`compat/manifest.json.in` too, so that the dispatchers check it.

## Finding the file and the instance

| Variable | Meaning |
|---|---|
| `CUTTLEFISH_CONFIG_FILE` | the configuration file; default `$HOME/.cuttlefish_config.json` |
| `CUTTLEFISH_INSTANCE` | the instance number, with or without `cvd-` or `vsoc-`; default: from a `vsoc-NN` user name, else 1 |
| `ANDROID_HOST_OUT` | the host tools directory, for `etc/modem_simulator/files/`; default `$HOME` |

## Keys

`<id>` is the instance number.

| Key | Type | Use |
|---|---|---|
| `root_dir` | string | the instance directory is `<root_dir>/instances/cvd-<id>`; it holds the logs, the modem's saved state and the SIM profile |
| `instances.<id>.modem_simulator_host_id` | integer | names the modem's monitor socket |
| `instances.<id>.ril_ipaddr`, `ril_prefixlen`, `ril_gateway`, `ril_dns` | string, `ril_prefixlen` unsigned | the guest's network settings, returned by `AT+CGCONTRDP` |

The dispatchers also require `enable_audio` and `enable_modem_simulator` to be
true and `modem_simulator_instance_number` to be 1.

## Command line and environment

| Input | Meaning |
|---|---|
| `-server_fds=<fd>` | the AT channel, a listening socket |
| `-sim_type=<1\|2>` | 1: normal SIM; 2: SIM for the carrier API tests |
| `-call_audio_state_fd=<fd>` | see [call-audio-state.md](call-audio-state.md) |
| `MODEM_MBIM_DEVICE` | the MBIM device; without it, the modem is simulated |
| `MODEM_CALL_AUDIO_STATE_SOCKET` | see [call-audio-state.md](call-audio-state.md) |
| `CFVL_MODEM_SANDBOX` | see [sandbox.md](sandbox.md) |
| `CF_CONSOLE_SEVERITY`, `CF_FILE_SEVERITY` | log levels |
