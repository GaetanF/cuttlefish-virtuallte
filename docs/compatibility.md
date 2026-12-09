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

The `cuttlefish_base` range is not checked at dispatch: a fetched host
package is not the deb, and the SHA-256 identify the binaries exactly. The
range is for the package's `Depends`. A cuttlefish-base changed under an
existing farm is caught earlier, in both modes, by the farm's stamps of the
official binaries ([farm.md](farm.md), "Stale farms").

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
