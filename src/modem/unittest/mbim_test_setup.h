//
// Copyright (C) 2026 The Android Open Source Project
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

#pragma once

#include <signal.h>
#include <sys/time.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <atomic>

#include "absl/log/check.h"
#include "cuttlefish/common/libs/fs/shared_buf.h"
#include "cuttlefish/common/libs/fs/shared_fd.h"
#include "cuttlefish/common/libs/fs/shared_select.h"
#include "cuttlefish/common/libs/utils/files.h"
#include "cuttlefish/host/commands/assemble_cvd/flags_defaults.h"
#include "cuttlefish/host/commands/modem_simulator/channel_monitor.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_radio.h"
#include "cuttlefish/host/commands/modem_simulator/modem_simulator.h"
#include "cuttlefish/host/commands/modem_simulator/nvram_config.h"
#include "cuttlefish/host/libs/config/cuttlefish_config.h"

#include "iccfile.h"
#include "cuttlefish/host/commands/modem_simulator/unittest/fake_mbim_transport.h"

namespace cuttlefish {
namespace testing {
namespace fs = std::filesystem;

using namespace std::chrono_literals;

// Shared fixture support for the MBIM AT tests. Each test binary gets a
// per-process temporary directory so parallel test runs cannot clobber each
// other's configuration and socket files.
inline std::string MbimTestTmpDir(const char* tag) {
  return std::string(fs::temp_directory_path()) + "/cuttlefish_" + tag + "_" +
         std::to_string(getpid());
}

inline void ConfigureNvram(const std::string& tmp_dir) {
  static std::string configured;
  if (configured == tmp_dir) {
    return;
  }

  CuttlefishConfig tmp_config_obj;
  std::string config_file = tmp_dir + "/.cuttlefish_config.json";
  tmp_config_obj.set_root_dir(tmp_dir + "/cuttlefish");
  std::vector<int> instance_nums;
  for (int i = 0; i < 1; i++) {
    instance_nums.push_back(cuttlefish::GetInstance() + i);
  }
  for (const auto& num : instance_nums) {
    auto instance = tmp_config_obj.ForInstance(num);
    instance.set_ril_dns(CF_DEFAULTS_RIL_DNS);
  }

  for (auto instance : tmp_config_obj.Instances()) {
    fs::create_directories(instance.instance_dir());
    CHECK(tmp_config_obj.SaveToFile(
        instance.PerInstancePath("cuttlefish_config.json")));
    std::string icfilename = instance.PerInstancePath("/iccprofile_for_sim0.xml");
    std::ofstream offile(icfilename, std::ofstream::out);
    offile << std::string(myiccfile);
    offile.close();
    fs::copy_file(instance.PerInstancePath("/cuttlefish_config.json"),
                  config_file,
                  fs::copy_options::overwrite_existing);
  }

  ::setenv("CUTTLEFISH_CONFIG_FILE", config_file.c_str(), 1);
  NvramConfig::InitNvramConfigService(1, 1);
  configured = tmp_dir;
}

inline bool WaitFor(const std::function<bool()>& predicate) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return predicate();
}

inline MbimBackend::RegistrationState SampleRegistration(
    int register_state = MbimBackend::RegisterStateHome) {
  MbimBackend::RegistrationState state;
  state.register_state = register_state;
  state.register_mode = MbimBackend::RegisterModeAutomatic;
  state.available_data_classes = MbimBackend::DataClassLte;
  state.provider_id = "310260";
  state.provider_name = "Test Operator";
  return state;
}

// A packet service in the attached state, LTE.
inline MbimBackend::PacketService SamplePacketService() {
  MbimBackend::PacketService service;
  service.state = MbimBackend::PacketServiceAttached;
  service.highest_data_class = MbimBackend::DataClassLte;
  return service;
}

inline void FinishInitialSync(FakeControl* fake,
                              std::optional<MbimBackend::RadioState> radio,
                              std::optional<MbimBackend::RegistrationState> registration,
                              std::optional<MbimBackend::PacketService> packet) {
  ASSERT_TRUE(fake->WaitRadioCalls(1));
  fake->FinishRadio(0, radio);
  ASSERT_TRUE(fake->WaitRegistrationCalls(1));
  fake->FinishRegistration(0, registration);
  ASSERT_TRUE(fake->WaitPacketServiceCalls(1));
  fake->FinishPacketService(0, packet);
}

struct MbimTestRig {
  std::shared_ptr<MbimRadio> radio;
  std::unique_ptr<ModemSimulator> simulator;
  SharedFD client;
  std::string socket_path;

  ~MbimTestRig() {
    client->Close();
    simulator.reset();
    if (!socket_path.empty()) {
      unlink(socket_path.c_str());
    }
  }
};

// modem_simulator ignores SIGPIPE (main.cpp): an answer or an unsolicited
// line written to a client that has just closed its socket fails with EPIPE
// instead of killing the process. The rig closes its client before stopping
// the simulator, while lines may still be on their way, so the tests run
// with the same setting.
inline void IgnoreSigpipeLikeModemSimulator() {
  static const bool ignored = [] {
    struct sigaction sa {};
    sa.sa_handler = SIG_IGN;
    return sigaction(SIGPIPE, &sa, nullptr) == 0;
  }();
  CHECK(ignored);
}

inline std::unique_ptr<MbimTestRig> CreateTestRig(
    const std::string& tmp_dir, const std::shared_ptr<FakeControl>& fake,
    std::chrono::milliseconds backend_timeout = std::chrono::seconds(10)) {
  IgnoreSigpipeLikeModemSimulator();
  static std::atomic<int> socket_id{0};
  auto radio = MbimRadio::FromTransportForTesting(
      std::make_unique<FakeTransport>(fake), backend_timeout);
  std::string socket_path = tmp_dir + "/socket_" + std::to_string(getpid()) +
                            "_" + std::to_string(socket_id++);
  auto server =
      SharedFD::SocketLocalServer(socket_path, false, SOCK_STREAM, 0600);
  auto simulator = std::make_unique<ModemSimulator>(0, radio);
  auto monitor = std::make_unique<ChannelMonitor>(*simulator, server);
  simulator->Initialize(std::move(monitor));
  auto client = SharedFD::SocketLocalClient(socket_path, false, SOCK_STREAM, 5);
  EXPECT_TRUE(client->IsOpen());

  auto rig = std::make_unique<MbimTestRig>();
  rig->radio = std::move(radio);
  rig->simulator = std::move(simulator);
  rig->client = std::move(client);
  rig->socket_path = socket_path;
  return rig;
}

// Reads until the socket has been quiet for idle_ms (or max_ms elapses).
// Used to drain URCs that arrive asynchronously.
inline std::string ReadAvailable(const SharedFD& client, int idle_ms = 300,
                                 int max_ms = 3000) {
  std::string out;
  const auto start = std::chrono::steady_clock::now();
  auto last_data = start;
  while (true) {
    const auto now = std::chrono::steady_clock::now();
    if (now - start > std::chrono::milliseconds(max_ms)) {
      break;
    }
    if (now - last_data > std::chrono::milliseconds(idle_ms)) {
      break;
    }
    SharedFDSet read_set;
    read_set.Set(client);
    timeval timeout{0, 20 * 1000};
    if (Select(&read_set, nullptr, nullptr, &timeout) <= 0) {
      continue;
    }
    char buffer[512];
    auto bytes = client->Read(buffer, sizeof(buffer));
    if (!bytes.has_value() || *bytes == 0) {
      break;
    }
    out.append(buffer, *bytes);
    last_data = std::chrono::steady_clock::now();
  }
  return out;
}

// Creates a rig, completes the initial radio/registration/packet-service
// sync and drains any URCs that fire as a result, so tests start from a
// quiet socket.
inline std::unique_ptr<MbimTestRig> StartRig(
    const std::string& tmp_dir, const std::shared_ptr<FakeControl>& fake,
    std::optional<MbimBackend::RadioState> radio,
    std::optional<MbimBackend::RegistrationState> registration,
    std::optional<MbimBackend::PacketService> packet,
    std::chrono::milliseconds backend_timeout = std::chrono::seconds(10)) {
  auto rig = CreateTestRig(tmp_dir, fake, backend_timeout);
  FinishInitialSync(fake.get(), radio, registration, packet);
  EXPECT_TRUE(WaitFor([&] { return rig->radio->State().has_value(); }));
  EXPECT_TRUE(WaitFor([&] { return rig->radio->Registration().has_value(); }));
  ReadAvailable(rig->client);
  return rig;
}

inline std::string ReadResponse(const SharedFD& client) {
  std::string response;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    SharedFDSet read_set;
    read_set.Set(client);
    timeval timeout{0, 20 * 1000};
    int ready = Select(&read_set, nullptr, nullptr, &timeout);
    if (ready <= 0) {
      continue;
    }
    char buffer[256];
    auto bytes = client->Read(buffer, sizeof(buffer));
    if (!bytes.has_value() || *bytes == 0) {
      break;
    }
    response.append(buffer, *bytes);
    if (response.find("OK\r") != std::string::npos ||
        response.find("ERROR") != std::string::npos) {
      break;
    }
  }
  return response;
}

inline void SendCommand(const SharedFD& client, const std::string& command) {
  ASSERT_EQ(WriteAll(client, command), static_cast<ssize_t>(command.size()));
}

// The ranchu HAL of Android 17 waits 3 s for each answer; the simulator
// answers within 2000 ms of receiving a command, received within this.
constexpr std::chrono::milliseconds kHalBudget{2300};

// Reads one final answer (OK or an error), waiting up to |max|.
inline std::string ReadFinalAnswer(const SharedFD& client,
                                   std::chrono::milliseconds max) {
  std::string response;
  const auto deadline = std::chrono::steady_clock::now() + max;
  while (std::chrono::steady_clock::now() < deadline) {
    SharedFDSet read_set;
    read_set.Set(client);
    timeval timeout{0, 10 * 1000};
    if (Select(&read_set, nullptr, nullptr, &timeout) <= 0) {
      continue;
    }
    char buffer[256];
    auto bytes = client->Read(buffer, sizeof(buffer));
    if (!bytes.has_value() || *bytes == 0) {
      break;
    }
    response.append(buffer, *bytes);
    if (response.find("OK\r") != std::string::npos ||
        response.find("ERROR") != std::string::npos) {
      break;
    }
  }
  return response;
}

// The init sequence the HAL runs on every (re)connection
// (hals/radio/main.cpp:102-141). Each command must get OK within 3 s:
// any other answer, or none, aborts the HAL.
inline const std::vector<std::string>& HalInitSequence() {
  static const std::vector<std::string> commands = {
      "ATE0Q0V1",    "AT+CMEE=1",       "AT+CREG=2",  "AT+CGREG=2",
      "AT+CEREG=2",  "AT+CCWA=1",       "AT+CMOD=0",  "AT+CMUT=0",
      "AT+CSSN=0,1", "AT+COLP=0",       "AT+CSCS=\"HEX\"", "AT+CUSD=1",
      "AT+CGEREP=1,0", "AT+CMGF=0",     "AT+CFUN?",
  };
  return commands;
}

// Replays the HAL init sequence: each command must be answered OK, with no
// error, within kHalBudget of being sent.
inline void ExpectHalInitSequenceAnswered(const SharedFD& client) {
  for (const auto& command : HalInitSequence()) {
    const auto sent = std::chrono::steady_clock::now();
    SendCommand(client, command + "\r");
    const std::string answer = ReadFinalAnswer(client, std::chrono::seconds(4));
    const auto elapsed = std::chrono::steady_clock::now() - sent;
    EXPECT_NE(answer.find("OK\r"), std::string::npos) << command << ": "
                                                       << answer;
    EXPECT_EQ(answer.find("ERROR"), std::string::npos) << command << ": "
                                                       << answer;
    EXPECT_LT(elapsed, kHalBudget) << command;
  }
}

}  // namespace testing
}  // namespace cuttlefish
