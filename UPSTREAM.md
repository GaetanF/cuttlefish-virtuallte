# Vendored sources

Upstream: https://github.com/google/android-cuttlefish, tag `v1.57.15`
(commit de4c8b977427d96cb387876232f8492e1a765960). Licence of the upstream
repository: Apache-2.0 (see `LICENSE`).

| Path here | Upstream path | Revision | Licence |
|---|---|---|---|
| `src/modem/` | `base/cvd/cuttlefish/host/commands/modem_simulator/` (88 files, with `unittest/`, `doc/`, `etc/`; the source commit's `BUILD.bazel` and `mbim_system.bzl` are not kept, `CMakeLists.txt` builds the modem) | Cuttlefish v1.57.15 + our changes, source commit `041a675` of github.com/google/android-cuttlefish fork branch `feat/mbim-sim` | Apache-2.0 (upstream files); our added files are Apache-2.0. **Ours (added, 43 files):** sources at_redact.cpp, at_redact.h, call_audio_notifier.cpp, call_audio_notifier.h, external_modem_config.cpp, external_modem_config.h, mbim_backend.cpp, mbim_backend.h, mbim_bounded_answers.h, mbim_radio.cpp, mbim_radio.h, mbim_sim_identity.cpp, mbim_sim_identity.h, mbim_sim_session.cpp, mbim_sim_session.h, mbim_task_queue.h, mbim_voice_codec.cpp, mbim_voice_codec.h; 18 files under `unittest/` from the source commit, plus `unittest/instance_config_fixture.h`, `unittest/shipped_files_test.cpp`, `unittest/call_audio_socket_test.cpp` and `unittest/call_audio_startup_test.cpp` (added here); the 3 files under `doc/`. **Upstream files we modified (20):** cf_device_config.cpp (in this repository, see "Local modifications"), call_service.cpp, call_service.h, channel_monitor.cpp, channel_monitor.h, client.cc, client.h, data_service.cpp, data_service.h, main.cpp, modem_service.h, modem_simulator.cpp, modem_simulator.h, network_service.cpp, network_service.h, sim_service.cpp, sim_service.h, sms_service.cpp, sms_service.h, unittest/service_test.cpp. main.cpp and some of our files from the source commit also have local modifications (see "Local modifications"). Every other file under `src/modem/` is unmodified upstream v1.57.15. `unittest/iccfile.h` carries no licence header; it is kept byte-identical to the source commit. |
| `src/cuttlefish/host/libs/modem_call_audio/call_audio_state.h` | `base/cvd/cuttlefish/host/libs/modem_call_audio/call_audio_state.h` (absent from v1.57.15; our file) | commit `041a675` of the same fork branch; its header comment now describes the listening socket in place of run_cvd's socket pair. The webRTC patch series (`patches/webrtc/`) carries a byte-identical copy (`scripts/check-call-audio-state-header.sh`). | Apache-2.0 |
| `src/sandbox/` (`modem_sandbox.{h,cpp}`, `unittest/`) | none (our files) | — | Apache-2.0. The modem's sandbox; its allow-list derives from the sandbox2 policy in `patches/reference/process_sandboxer.diff` (`docs/sandbox.md`). |
| `src/config/instance_config.{h,cpp}` | none (our file) | — | Apache-2.0. Reads the instance configuration in place of `CuttlefishConfig`. Each function reproduces the upstream v1.57.15 function named in its comment (`host/libs/config/config_utils.cpp`, `cuttlefish_config.cpp`, `cuttlefish_config_instance.cpp`); the bodies of the instance-number and path functions are copied from them. Keys: `docs/instance-config-keys.md`. |
| `src/config/instance_env.{h,cpp}` | none (our file) | — | Apache-2.0. The instance-number and config-path rules of `config_utils.cpp` (`InstanceFromEnvironment`, `InstanceFromString`, `GetGlobalConfigFileLink`) and `cuttlefish_config.cpp` (`CuttlefishConfig::Get`) of v1.57.15, without their logging and with the C++ standard library only, shared by `InstanceConfig` (which logs as upstream) and the dispatchers. |
| `src/dispatch/` | none (our files) | — | Apache-2.0. The dispatchers (`docs/activation.md`). `alsa.cpp` reproduces the card and device parsing of the validated build's `process_sandboxer/alsa_device.cpp` (`patches/reference/process_sandboxer.diff`) without Abseil. |
| `compat/manifest.json.in`, `cmake/generate-compat-manifest.cmake` | none (our files) | — | Apache-2.0. The compatibility manifest and its generator (`docs/compatibility.md`). |
| `src/seam/files_subset.cpp` | `FileHasContent`, `AbsolutePath` and `FileSize` of `base/cvd/cuttlefish/common/libs/utils/files.cpp` | v1.57.15 (de4c8b9), function bodies copied unchanged into a new file | Apache-2.0 |
| `src/seam/proc_file_utils_subset.cpp` | `GetExecutablePath` of `base/cvd/cuttlefish/process/proc_file_utils.cc` | v1.57.15 (de4c8b9), function body copied unchanged into a new file | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/ansi_codes/ansi_codes.cc` | `base/cvd/cuttlefish/ansi_codes/ansi_codes.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/ansi_codes/ansi_codes.h` | `base/cvd/cuttlefish/ansi_codes/ansi_codes.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/ansi_codes/should_color.cc` | `base/cvd/cuttlefish/ansi_codes/should_color.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/ansi_codes/should_color.h` | `base/cvd/cuttlefish/ansi_codes/should_color.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/fd.cc` | `base/cvd/cuttlefish/common/libs/fs/fd.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/fd.h` | `base/cvd/cuttlefish/common/libs/fs/fd.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/scoped_mmap.cc` | `base/cvd/cuttlefish/common/libs/fs/scoped_mmap.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/scoped_mmap.h` | `base/cvd/cuttlefish/common/libs/fs/scoped_mmap.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/shared_buf.cc` | `base/cvd/cuttlefish/common/libs/fs/shared_buf.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/shared_buf.h` | `base/cvd/cuttlefish/common/libs/fs/shared_buf.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/shared_fd.cpp` | `base/cvd/cuttlefish/common/libs/fs/shared_fd.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/shared_fd.h` | `base/cvd/cuttlefish/common/libs/fs/shared_fd.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/shared_select.h` | `base/cvd/cuttlefish/common/libs/fs/shared_select.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/utils/environment.cpp` | `base/cvd/cuttlefish/common/libs/utils/environment.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/utils/environment.h` | `base/cvd/cuttlefish/common/libs/utils/environment.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/utils/known_paths.cpp` | `base/cvd/cuttlefish/common/libs/utils/known_paths.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/utils/known_paths.h` | `base/cvd/cuttlefish/common/libs/utils/known_paths.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/files/file_exists.cc` | `base/cvd/cuttlefish/files/file_exists.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/files/file_exists.h` | `base/cvd/cuttlefish/files/file_exists.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/host/libs/log_names/log_names.h` | `base/cvd/cuttlefish/host/libs/log_names/log_names.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/io/io.cc` | `base/cvd/cuttlefish/io/io.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/io/io.h` | `base/cvd/cuttlefish/io/io.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/posix/strerror.cc` | `base/cvd/cuttlefish/posix/strerror.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/posix/strerror.h` | `base/cvd/cuttlefish/posix/strerror.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/result/error_type.cc` | `base/cvd/cuttlefish/result/error_type.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/result/error_type.h` | `base/cvd/cuttlefish/result/error_type.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/result/expect.h` | `base/cvd/cuttlefish/result/expect.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/result/result.h` | `base/cvd/cuttlefish/result/result.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/result/result_type.h` | `base/cvd/cuttlefish/result/result_type.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/cmsg.cpp` | `base/cvd/libbase/cmsg.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/file.cpp` | `base/cvd/libbase/file.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/cmsg.h` | `base/cvd/libbase/include/android-base/cmsg.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/collections.h` | `base/cvd/libbase/include/android-base/collections.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/errno_restorer.h` | `base/cvd/libbase/include/android-base/errno_restorer.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/file.h` | `base/cvd/libbase/include/android-base/file.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/logging.h` | `base/cvd/libbase/include/android-base/logging.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/macros.h` | `base/cvd/libbase/include/android-base/macros.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/off64_t.h` | `base/cvd/libbase/include/android-base/off64_t.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/parseint.h` | `base/cvd/libbase/include/android-base/parseint.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/stringprintf.h` | `base/cvd/libbase/include/android-base/stringprintf.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/strings.h` | `base/cvd/libbase/include/android-base/strings.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/threads.h` | `base/cvd/libbase/include/android-base/threads.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/unique_fd.h` | `base/cvd/libbase/include/android-base/unique_fd.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/android-base/utf8.h` | `base/cvd/libbase/include/android-base/utf8.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/logging.cpp` | `base/cvd/libbase/logging.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/stringprintf.cpp` | `base/cvd/libbase/stringprintf.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/strings.cpp` | `base/cvd/libbase/strings.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/threads.cpp` | `base/cvd/libbase/threads.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/android/android/log.h` | `base/cvd/android/android/log.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/include/logging_splitters.h` | `base/cvd/libbase/include/logging_splitters.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/libbase/posix_strerror_r.cpp` | `base/cvd/libbase/posix_strerror_r.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/utils/files.h` | `base/cvd/cuttlefish/common/libs/utils/files.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/utils/tee_logging.cpp` | `base/cvd/cuttlefish/common/libs/utils/tee_logging.cpp` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/common/libs/utils/tee_logging.h` | `base/cvd/cuttlefish/common/libs/utils/tee_logging.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/posix/readlink.cc` | `base/cvd/cuttlefish/posix/readlink.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/posix/readlink.h` | `base/cvd/cuttlefish/posix/readlink.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/posix/realpath.cc` | `base/cvd/cuttlefish/posix/realpath.cc` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/posix/realpath.h` | `base/cvd/cuttlefish/posix/realpath.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/process/proc_file_utils.h` | `base/cvd/cuttlefish/process/proc_file_utils.h` | v1.57.15 (de4c8b9) | Apache-2.0 |
| `third_party/cuttlefish/cuttlefish/host/commands/run_cvd/launch/modem.cpp` | `base/cvd/cuttlefish/host/commands/run_cvd/launch/modem.cpp` | v1.57.15 (de4c8b9) | Apache-2.0. Not compiled: data from which the build extracts the flags run_cvd passes to modem_simulator (`docs/compatibility.md`). |
| `third_party/cuttlefish/cuttlefish/host/commands/run_cvd/launch/streamer.cpp` | `base/cvd/cuttlefish/host/commands/run_cvd/launch/streamer.cpp` | v1.57.15 (de4c8b9) | Apache-2.0. Not compiled: data from which the build extracts the flags run_cvd passes to webRTC. |
| `patches/webrtc/*.patch` | `base/cvd/cuttlefish/host/frontend/webrtc/` (BUILD.bazel, main.cpp, audio_handler.{h,cpp} modified; the other files new), `base/cvd/cuttlefish/host/libs/modem_call_audio/` (new), `base/cvd/MODULE.bazel` (the `alsa_system` extension) | Applied to v1.57.15 (de4c8b9). The bridges, router, audio_handler hook, alsa_system.bzl and their tests come from `patches/reference/webrtc.diff` (fork commit `041a675`); the call state listener, the environment selection and their tests are ours (`docs/webrtc-patch.md`) | Apache-2.0 |
| `patches/webrtc-compat/*.patch` | `base/cvd/cuttlefish/host/libs/gpu/` (cuda_loader.h, cuda_context.h, BUILD.bazel), `base/cvd/cuttlefish/host/frontend/webrtc/libcommon/` (nvenc_video_encoder.h, BUILD.bazel; cuda_driver_abi_test.cpp new), `base/cvd/MODULE.bazel`, `base/cvd/toolchain/`, `base/cvd/build_external/` (rules_cuda removed) | Applied to v1.57.15 (de4c8b9) before `patches/webrtc/`. Ours: the CUDA driver declarations from nv-codec-headers' `dynlink_cuda.h` instead of the CUDA toolkit's `cuda.h`, and their compile-time ABI test (`docs/webrtc-patch.md`, "The compatibility patches") | Apache-2.0 |
| `build/webrtc/MODULE.bazel.lock` | none: upstream does not commit a lockfile (`.gitignore`) | Produced by `scripts/build-webrtc.sh --update-lockfile` for v1.57.15 with `patches/webrtc-compat/` and `patches/webrtc/` applied | Apache-2.0 (generated) |
| `patches/reference/*.diff` | `base/cvd/cuttlefish/host/{frontend/webrtc,libs/modem_call_audio,commands/run_cvd,commands/process_sandboxer}` | `git diff v1.57.15 041a675` of the fork branch `feat/mbim-sim`, one file per area; derived from upstream | Apache-2.0 |
| `third_party/abseil-cpp/abseil-cpp-20260107.0.tar.gz` | https://github.com/abseil/abseil-cpp/releases/download/20260107.0/abseil-cpp-20260107.0.tar.gz | Abseil LTS 20260107.0, the version Cuttlefish v1.57.15 pins (`base/cvd/MODULE.bazel:9`). SHA256 `4c124408da902be896a2f368042729655709db5e3004ec99f57e3e14439bc1b2`, the same as the Bazel Central Registry entry. Vendored as is (2.2 MB) so that the build runs offline; CMake checks the hash before extracting it, and links Abseil statically. | Apache-2.0 |

The `third_party/cuttlefish/` files are the include closure (headers and their
.cc/.cpp) of the headers modem_simulator includes at `041a675`, computed from the
`#include` lines and followed transitively. Added to that closure, so that it
compiles and links outside Bazel:

- `android/android/log.h`, `libbase/include/logging_splitters.h` and
  `libbase/posix_strerror_r.cpp`: what `libbase/logging.cpp` and
  `libbase/strings.cpp` include or call (`//android:log_header` and
  `:libbase_posix_strerror` in upstream `libbase/BUILD.bazel`);
- `common/libs/utils/tee_logging.*`: the log destinations of modem_simulator
  (stderr, `launcher.log`, `modem_simulator.log`), with the headers it needs,
  `process/proc_file_utils.h`, `posix/readlink.*` and `posix/realpath.*`;
- `common/libs/utils/files.h`: header only. The functions the modem calls are
  built from `src/seam/files_subset.cpp`; the rest of `files.cpp` is not.

`host/libs/config/cuttlefish_config.h` and `assemble_cvd/flags_defaults.h` are not
vendored: their closure brings protobuf and most of the host configuration
library. Files are byte-identical to the tag, except the local modifications
listed at the end of this file.

## Local modifications

Edits made in this repository to imported files (of upstream origin or from
the source commit), on top of the revisions above. Everything else is
unchanged.

| File | Change | Reason |
|---|---|---|
| `src/modem/main.cpp` | Includes `config/instance_config.h` instead of `cuttlefish_config.h`, and gets the instance from `InstanceConfig::Get()` instead of `CuttlefishConfig::Get()->ForDefaultInstance()`. This edit alone keeps the line count; the call audio state edit below does not, so `file:line` values after line 101 differ from the source commit. When the config file cannot be read, it logs `Unable to read the Cuttlefish config file <path>` and exits with status 1; upstream dereferences a null config. | Replaces the `CuttlefishConfig` dependency (protobuf and most of the host configuration library). |
| `src/modem/cf_device_config.cpp` | `DeviceConfig` reads through `InstanceConfig`. Same values, and the same fallbacks without a config (host id 1000, empty instance path). | Same. |
| `third_party/cuttlefish/cuttlefish/common/libs/fs/fd.h` | Adds `#include <optional>`. | The header uses `std::optional` without including it. libstdc++ 12 (Debian bookworm) does not provide it transitively. |
| `third_party/cuttlefish/cuttlefish/result/error_type.cc` | Drops `#include "fmt/base.h"`; `fmt/core.h` and `fmt/format.h` stay. | `fmt/base.h` exists only from fmt 11. Debian has fmt 9.1 (bookworm) and 10.1 (trixie); everything the file uses comes from `fmt/format.h`. |
| `src/modem/unittest/service_test.cpp`, `src/modem/unittest/mbim_test_setup.h` | The suite setup writes the test config through `WriteTestInstanceConfig()` (`unittest/instance_config_fixture.h`) instead of building and saving a `CuttlefishConfig`. Same keys (`root_dir`, the instance's `ril_dns` = `8.8.8.8`), same files (`.cuttlefish_config.json`, its copy in the instance directory, `iccprofile_for_sim0.xml`), same `CUTTLEFISH_CONFIG_FILE`. No assertion changed. | `CuttlefishConfig` and `flags_defaults.h` are not vendored. |
| `src/modem/unittest/mbim_sim_test.cpp` | `XmlProfilePath()` takes the instance path from `InstanceConfig::Get()` instead of `CuttlefishConfig::Get()->ForDefaultInstance()`. No assertion changed. | Same. |
| `src/modem/unittest/call_audio_notifier_test.cpp` | The `Calls()` helper sets `result.voice = MbimBackend::VoiceResult()` instead of calling `result.voice.emplace()`. Same value. No assertion changed. | clang 19 with libstdc++ 14 (trixie) rejects the `emplace()`: `std::optional<VoiceResult>` is instantiated inside `MbimBackend`, before `VoiceResult`'s default member initializers are complete, so `is_constructible_v<VoiceResult>` is fixed to false. |
| `src/modem/main.cpp` | Reads `MODEM_CALL_AUDIO_STATE_SOCKET`, refuses an invalid value or one given together with `-call_audio_state_fd` (exit status 2), and creates the socket path notifier. The MBIM listener hookup is shared by both modes; the FD mode behaves as before. | The official run_cvd passes no `-call_audio_state_fd`; the frontend listens on a per-instance path instead (`docs/call-audio-state.md`). |
| `src/modem/main.cpp` | Reads `CFVL_MODEM_SANDBOX` (exit status 2 on a value other than unset or `off`) and applies the sandbox of `src/sandbox/` after the input checks and before `MbimRadio::Create`, the first code that starts a thread. The MBIM device check is split from the MBIM backend start for that; the checks, messages and log lines are otherwise unchanged. New log lines: one INFO line when the sandbox is applied, one WARNING line when it is off. | The official run_cvd starts no process sandbox; the modem sandboxes itself (`docs/sandbox.md`). |
| `src/modem/call_audio_notifier.h`, `src/modem/call_audio_notifier.cpp` | Adds the socket path mode: non-blocking connect, the state sent on every connection, reconnection with backoff, `MSG_NOSIGNAL`, and connect errors other than a missing listener logged at ERROR. The FD mode is unchanged. | Same. |
| `src/modem/call_audio_notifier.h`, `src/modem/call_audio_notifier.cpp` (commit `099b5f3`) | **The only exception to the freeze of the imported modem code** (user decision, T12 final review). In the socket path mode only, before each send, a non-blocking read of the frontend's hello (`CheckFrontendVersion`); a frontend of another call audio state protocol version is refused: ERROR with both versions (once per version), disconnect, the usual backoff. A frontend without a hello gets the state as before; the FD mode, the AT commands and the MBIM paths are unchanged. Test: `unittest/call_audio_socket_test.cpp` (`AFrontendOfThisVersionGetsTheState`, `AFrontendOfAnotherVersionIsRefused`). | The decision "a protocol mismatch is refused on both sides" cannot be met on the modem side without it (`docs/call-audio-state.md`, "Versions"). The validated MBIM SIM branch does not have it: lab qualification of this modem covers this change too. |
| `src/modem/external_modem_config.h`, `src/modem/external_modem_config.cpp`, `src/modem/unittest/external_modem_config_test.cpp` | Adds `CallAudioStateSocketError()` and its tests. The existing tests are unchanged. | Same. |
| `src/modem/doc/external_modem.md` | A pointer to `docs/call-audio-state.md` for the socket path mode. | Same. |
| `src/modem/doc/virtuallte_voice_contract.md` | An editorial note (2026-12-29) under the paragraph saying VirtualLTE implements no voice yet: that paragraph is obsolete. No interface or normative text changed; the contract stays v1. | User decision: the statement misled readers about what VirtualLTE implements (`docs/compatibility.md`, "VirtualLTE: the interface between the two packages"). |
| `src/modem/BUILD.bazel`, `src/modem/mbim_system.bzl` | Removed. | `CMakeLists.txt` builds the modem; the Bazel rules and the Bazel discovery of the system libmbim are not used. |
