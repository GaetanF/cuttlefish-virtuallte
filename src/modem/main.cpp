//
// Copyright (C) 2020 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <memory>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_split.h"
#include "fmt/format.h"
#include "gflags/gflags.h"

#include "cuttlefish/common/libs/fs/fd.h"
#include "cuttlefish/common/libs/fs/shared_buf.h"
#include "cuttlefish/common/libs/fs/shared_fd.h"
#include "cuttlefish/common/libs/fs/shared_select.h"
#include "cuttlefish/common/libs/utils/tee_logging.h"
#include "cuttlefish/host/commands/modem_simulator/call_audio_notifier.h"
#include "cuttlefish/host/commands/modem_simulator/external_modem_config.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_radio.h"
#include "cuttlefish/host/commands/modem_simulator/modem_simulator.h"
#include "cuttlefish/host/libs/log_names/log_names.h"
#include "config/instance_config.h"
#include "sandbox/modem_sandbox.h"

// we can start multiple modems simultaneously; each modem
// will listen to one server fd for incoming sms/phone call
// there should be at least 1 valid fd
DEFINE_string(server_fds, "", "A comma separated list of file descriptors");
DEFINE_int32(call_audio_state_fd, -1,
             "Socket to tell the WebRTC frontend whether a call of the "
             "external modem needs audio");
DEFINE_int32(sim_type, 1,
             "Sim type: 1 for normal, 2 for CtsCarrierApiTestCases");

namespace cuttlefish {
namespace {

std::vector<SharedFD> ServerFdsFromCmdline() {
  // Validate the parameter
  std::string fd_list = FLAGS_server_fds;
  for (auto c : fd_list) {
    if (c != ',' && (c < '0' || c > '9')) {
      LOG(ERROR) << "Invalid file descriptor list: " << fd_list;
      return {};
    }
  }

  std::vector<std::string> fds = absl::StrSplit(fd_list, ',');
  std::vector<SharedFD> shared_fds;
  for (auto& fd_str : fds) {
    auto fd = std::stoi(fd_str);
    auto shared_fd = SharedFD::Dup(fd);
    close(fd);
    shared_fds.push_back(shared_fd);
  }

  return shared_fds;
}

// Sandboxes the process (docs/sandbox.md), or logs that it runs without the
// sandbox. Must run while the process has a single thread. Returns false
// after logging the reason when the sandbox cannot be applied.
bool SandboxModem(sandbox::Mode mode, const InstanceConfig& instance,
                  const std::string& modem_log_path, const char* mbim_device,
                  const char* call_audio_state_socket) {
  if (mode == sandbox::Mode::kDisabled) {
    LOG(WARNING) << "Modem sandbox disabled (" << sandbox::kModeVariable
                 << "=off): no Landlock, seccomp or no_new_privs restriction";
    return true;
  }
  sandbox::Inputs inputs;
  inputs.config_file = InstanceConfig::ConfigFilePath();
  inputs.instance_dir = instance.instance_dir();
  inputs.log_files = {instance.launcher_log_path(), modem_log_path};
  inputs.modem_etc_dir = DefaultHostArtifactsPath("etc/modem_simulator");
  inputs.host_files = {"/etc/timezone"};  // read by MiscService
  inputs.mbim_device = mbim_device ? mbim_device : "";
  inputs.call_audio_state_socket =
      call_audio_state_socket ? call_audio_state_socket : "";
  if (auto error = sandbox::ValidateInputs(inputs)) {
    LOG(ERROR) << *error;
    return false;
  }
  std::string summary;
  if (auto error = sandbox::Apply(inputs, sandbox::Options{}, &summary)) {
    LOG(ERROR) << *error << ". Set " << sandbox::kModeVariable
               << "=off to run the modem without its sandbox.";
    return false;
  }
  LOG(INFO) << summary;
  return true;
}

int ModemSimulatorMain(int argc, char** argv) {
  google::ParseCommandLineFlags(&argc, &argv, false);

  // Modem simulator log saved in cuttlefish_runtime
  auto config = InstanceConfig::Get();
  const InstanceConfig& instance = config ? *config : InstanceConfig::Exit();

  auto modem_log_path = instance.PerInstanceLogPath(kLogNameModemSimulator);

  {
    auto log_path = instance.launcher_log_path();
    std::vector<std::string> log_files{log_path, modem_log_path};
    LogToStderrAndFiles(log_files);
  }

  LOG(INFO) << "Start modem simulator, server_fds: " << FLAGS_server_fds
            << ", Sim type: "
            << ((FLAGS_sim_type == 2) ? "special for CtsCarrierApiTestCases"
                                      : "normal");

  auto server_fds = ServerFdsFromCmdline();
  if (server_fds.empty()) {
    LOG(ERROR) << "Need to provide server fd";
    return 1;
  }

  // Where the call audio state goes: an inherited socket, or the frontend's
  // listening socket (docs/call-audio-state.md).
  const char* call_audio_state_socket =
      std::getenv("MODEM_CALL_AUDIO_STATE_SOCKET");
  if (auto error = CallAudioStateSocketError(call_audio_state_socket,
                                             FLAGS_call_audio_state_fd >= 0)) {
    LOG(ERROR) << *error;
    return kServerError;
  }

  // A single path identifies a single MBIM session, even when this process
  // hosts multiple simulated modems. AT integration is intentionally separate.
  // Declared first: outlives the MBIM radio that calls it.
  std::unique_ptr<CallAudioNotifier> call_audio_notifier;
  std::shared_ptr<MbimRadio> mbim;
  const char* mbim_device = std::getenv("MODEM_MBIM_DEVICE");
  const bool use_mbim = mbim_device && *mbim_device;
  if (use_mbim) {
    if (auto error = MbimModemCountError(server_fds.size())) {
      LOG(ERROR) << *error;
      return kServerError;
    }
    struct stat device_stat{};
    if (mbim_device[0] != '/' || stat(mbim_device, &device_stat) != 0 ||
        !S_ISCHR(device_stat.st_mode)) {
      LOG(ERROR)
          << "MBIM device must be an existing absolute character device: "
          << mbim_device;
      return kServerError;
    }
  }

  sandbox::Mode sandbox_mode = sandbox::Mode::kEnabled;
  if (auto error = sandbox::ParseMode(std::getenv(sandbox::kModeVariable),
                                      &sandbox_mode)) {
    LOG(ERROR) << *error;
    return kServerError;
  }
  // Before the first thread: the MBIM backend, the channel monitors and the
  // services all start threads.
  if (!SandboxModem(sandbox_mode, instance, modem_log_path,
                    use_mbim ? mbim_device : nullptr,
                    call_audio_state_socket)) {
    return kServerError;
  }

  if (use_mbim) {
    LOG(INFO) << "Starting MBIM backend on " << mbim_device;
    mbim = MbimRadio::Create(mbim_device);
    if (!mbim) {
      LOG(ERROR) << "Failed to create MBIM radio for " << mbim_device;
      return kServerError;
    }
  }

  // Call state for the call audio of the external modem, played by the
  // WebRTC frontend (MODEM_AUDIO_DEVICE). Only an MBIM modem has such calls.
  if (FLAGS_call_audio_state_fd >= 0) {
    auto fd = SharedFD::Dup(FLAGS_call_audio_state_fd);
    close(FLAGS_call_audio_state_fd);
    if (!fd->IsOpen()) {
      LOG(ERROR) << "Invalid call audio state fd: " << fd->StrError();
    } else {
      call_audio_notifier = std::make_unique<CallAudioNotifier>(fd);
    }
  } else if (call_audio_state_socket) {
    call_audio_notifier = std::make_unique<CallAudioNotifier>(
        CallAudioNotifier::SocketPath{call_audio_state_socket});
  }
  // Without an MBIM modem the notifier still runs, so that the frontend knows
  // there is no call.
  if (call_audio_notifier && mbim) {
    mbim->AddListener([notifier = call_audio_notifier.get(),
                       radio = mbim.get()](const MbimBackend::Result& result) {
      if (!notifier->OnMbimEvent(result)) {
        return;
      }
      MbimBackend::VoiceRequest list;
      list.op = MbimBackend::VoiceOp::kList;
      radio->Backend()->Voice(list, [notifier](MbimBackend::Result listed) {
        if (listed.error == MbimBackend::Error::kNone && listed.voice) {
          notifier->OnCalls(listed.voice->calls);
        }
      });
    });
  }

  NvramConfig::InitNvramConfigService(server_fds.size(), FLAGS_sim_type);

  // Don't get a SIGPIPE from the clients
  struct sigaction sa{};
  sa.sa_handler = SIG_IGN;
  if (sigaction(SIGPIPE, &sa, nullptr) != 0) {
    LOG(ERROR) << "Failed to set SIGPIPE to be ignored: " << strerror(errno);
  }

  auto nvram_config = NvramConfig::Get();
  const auto nvram_config_file = nvram_config->ConfigFileLocation();

  // Start channel monitor, wait for RIL to connect
  int32_t modem_id = 0;
  std::vector<std::unique_ptr<ModemSimulator>> modem_simulators;

  for (auto& fd : server_fds) {
    CHECK(fd->IsOpen())
        << "Error creating or inheriting modem simulator server: "
        << fd->StrError();

    auto modem_simulator = std::make_unique<ModemSimulator>(modem_id, mbim);
    auto channel_monitor =
        std::make_unique<ChannelMonitor>(*modem_simulator, fd);

    modem_simulator->Initialize(std::move(channel_monitor));

    modem_simulators.emplace_back(std::move(modem_simulator));

    modem_id++;
  }

  // Monitor exit request and
  // remote call, remote sms from other cuttlefish instance
  std::string monitor_socket_name =
      fmt::format("modem_simulator{}", instance.modem_simulator_host_id());

  auto monitor_socket = SharedFD::SocketLocalServer(monitor_socket_name.c_str(),
                                                    true, SOCK_STREAM, 0666);
  if (!monitor_socket->IsOpen()) {
    LOG(ERROR) << "Unable to create monitor socket for modem simulator";
    return kServerError;
  }

  // Server loop
  while (true) {
    SharedFDSet read_set;
    read_set.Set(monitor_socket);
    int num_fds = Select(&read_set, nullptr, nullptr, nullptr);
    if (num_fds <= 0) {  // Ignore select error
      LOG(ERROR) << "Select call returned error : " << strerror(errno);
    } else if (read_set.IsSet(monitor_socket)) {
      SharedFD conn = Fd::Accept(*monitor_socket).value_or(Fd());
      std::string buf(4, ' ');
      auto read = ReadExact(conn, &buf);
      if (read <= 0) {
        conn->Close();
        LOG(WARNING) << "Detected close from the other side";
        continue;
      }
      if (buf == "STOP") {  // Exit request from parent process
        LOG(INFO) << "Exit request from parent process";
        nvram_config->SaveToFile(nvram_config_file);
        for (auto& modem : modem_simulators) {
          modem->SaveModemState();
        }
        // Acknowledge only after all threads, including MBIM, have stopped.
        modem_simulators.clear();
        mbim.reset();
        call_audio_notifier.reset();  // tells the frontend: no call audio
        WriteAll(conn, "OK");         // Ignore the return value. Exit anyway.
        return kSuccess;
      } else if (buf.compare(0, 3, "REM") == 0) {  // REMO for modem id 0 ...
        // Remote request from other cuttlefish instance
        int id = std::stoi(buf.substr(3, 1));
        if (id >= modem_simulators.size()) {
          LOG(ERROR) << "Not supported modem simulator count: " << id;
        } else {
          modem_simulators[id]->SetRemoteClient(conn, true);
        }
      }
    }
  }
  // Until kill or exit
}

}  // namespace
}  // namespace cuttlefish

int main(int argc, char** argv) {
  return cuttlefish::ModemSimulatorMain(argc, argv);
}
