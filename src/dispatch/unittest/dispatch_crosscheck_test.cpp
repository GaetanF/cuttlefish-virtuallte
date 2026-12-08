/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// The dispatchers against the code they stand in front of:
// - the runtime directory they make must pass the modem sandbox's own check
//   of the call state socket path (sandbox::ValidateInputs), not only the
//   dispatcher's re-statement of it (CheckStateSocketDir);
// - their JSON reader must accept an instance configuration as jsoncpp
//   writes it, with the value types of upstream's setters
//   (cuttlefish_config_instance.cpp at v1.57.15).

#include <unistd.h>

#include <string>

#include <gtest/gtest.h>

#include "dispatch/compat.h"
#include "dispatch/host.h"
#include "dispatch/json.h"
#include "dispatch/runtime.h"
#include "dispatch/unittest/test_util.h"
#include "json/json.h"
#include "sandbox/modem_sandbox.h"

namespace cuttlefish::dispatch {
namespace {

using testing::MakeDir;
using testing::TempDir;
using testing::WriteFile;

class SandboxRulesTest : public ::testing::Test {
 protected:
  SandboxRulesTest() {
    host_ = ReleaseHost();
    host_.run_dir = dir_.path() + "/run/cuttlefish-virtuallte";
    host_.run_owner = geteuid();
    MakeDir(dir_.path() + "/run", 0755);
    MakeDir(host_.run_dir, 01770);
    WriteFile(dir_.path() + "/config.json", "{}");
    MakeDir(dir_.path() + "/instance", 0700);
  }

  std::optional<std::string> ModemCheck(const std::string& socket_dir) {
    sandbox::Inputs inputs;
    inputs.config_file = dir_.path() + "/config.json";
    inputs.instance_dir = dir_.path() + "/instance";
    inputs.mbim_device = "/dev/null";
    inputs.call_audio_state_socket = socket_dir + "/call-state.sock";
    return sandbox::ValidateInputs(inputs);
  }

  TempDir dir_;
  Host host_;
};

TEST_F(SandboxRulesTest, InstanceDirPassesTheModemsCheck) {
  auto dir = EnsureInstanceDir(host_, 1);
  ASSERT_TRUE(dir) << dir.error();
  EXPECT_TRUE(CheckStateSocketDir(*dir));
  EXPECT_EQ(ModemCheck(*dir), std::nullopt);
}

TEST_F(SandboxRulesTest, DispatcherIsAtLeastAsStrictAsTheModem) {
  // Writable by others: both refuse.
  MakeDir(dir_.path() + "/open", 0777);
  EXPECT_FALSE(CheckStateSocketDir(dir_.path() + "/open"));
  EXPECT_NE(ModemCheck(dir_.path() + "/open"), std::nullopt);
  // Writable by the group: the modem accepts it, webRTC (and so the
  // dispatcher) refuses it.
  MakeDir(dir_.path() + "/group", 0770);
  EXPECT_FALSE(CheckStateSocketDir(dir_.path() + "/group"));
  EXPECT_EQ(ModemCheck(dir_.path() + "/group"), std::nullopt);
}

TEST(ConfigCrossCheck, JsoncppOutputPassesTheManifestKeys) {
  // As assemble_cvd's setters store them.
  Json::Value root;
  root["root_dir"] = "/home/u/cuttlefish/instances/../";
  Json::Value& instance = root["instances"]["3"];
  instance["modem_simulator_host_id"] = 1000 + 3;
  instance["ril_ipaddr"] = "192.168.97.10";
  instance["ril_prefixlen"] = static_cast<Json::UInt>(30);
  instance["ril_gateway"] = "192.168.97.9";
  instance["ril_dns"] = "8.8.8.8";
  instance["enable_audio"] = true;
  instance["enable_modem_simulator"] = true;
  instance["modem_simulator_instance_number"] = 1;
  instance["display_configs"] = Json::Value(Json::arrayValue);
  instance["unicode"] = "caf\xc3\xa9 \"q\"";
  for (bool styled : {true, false}) {
    Json::StreamWriterBuilder builder;
    builder["indentation"] = styled ? "  " : "";
    const std::string text = Json::writeString(builder, root);
    auto parsed = json::Parse(text);
    ASSERT_TRUE(parsed) << parsed.error() << "\n" << text;
    auto manifest = LoadManifest(CFVL_COMPAT_MANIFEST);
    ASSERT_TRUE(manifest) << manifest.error();
    for (const char* reader : {"modem_simulator", "webRTC", "dispatcher"}) {
      auto ok = CheckConfigKeys(*manifest, reader, *parsed, "c.json", 3);
      EXPECT_TRUE(ok) << reader << ": " << ok.error();
    }
    EXPECT_EQ(parsed->Find("instances")->Find("3")->Find("unicode")->as_string(),
              "caf\xc3\xa9 \"q\"");
  }
}

}  // namespace
}  // namespace cuttlefish::dispatch
