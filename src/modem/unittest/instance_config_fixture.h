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

#include <stdlib.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "json/json.h"

#include "config/instance_config.h"

namespace cuttlefish {
namespace testing {

// DNS server the tests' config carries: Cuttlefish's default for --ril_dns
// (CF_DEFAULTS_RIL_DNS, assemble_cvd/flags_defaults.h).
inline constexpr char kTestRilDns[] = "8.8.8.8";

// Writes the instance configuration of a test modem and points the modem at
// it. The file holds what a default CuttlefishConfig saves once root_dir and
// the current instance's ril_dns are set: root_dir = <tmp_dir>/cuttlefish and
// that ril_dns. No other key is set, so every other value reads as missing (empty string or
// 0). The file is <tmp_dir>/.cuttlefish_config.json, with a copy at
// <instance_dir>/cuttlefish_config.json, and CUTTLEFISH_CONFIG_FILE names it.
//
// Returns the config of the current instance (the one InstanceConfig::Get()
// will read), or nullptr if a file cannot be written.
inline std::unique_ptr<const InstanceConfig> WriteTestInstanceConfig(
    const std::string& tmp_dir) {
  namespace fs = std::filesystem;
  const int instance = InstanceConfig::InstanceFromEnvironment();

  Json::Value root;
  root["root_dir"] = tmp_dir + "/cuttlefish";
  root["instances"][std::to_string(instance)]["ril_dns"] = kTestRilDns;

  fs::create_directories(tmp_dir);
  const std::string config_file = tmp_dir + "/.cuttlefish_config.json";
  {
    std::ofstream out(config_file);
    out << root;
    if (!out) {
      return nullptr;
    }
  }

  auto config = InstanceConfig::FromFile(config_file, instance);
  if (!config) {
    return nullptr;
  }
  fs::create_directories(config->instance_dir());
  fs::copy_file(config_file, config->PerInstancePath("cuttlefish_config.json"),
                fs::copy_options::overwrite_existing);

  ::setenv("CUTTLEFISH_CONFIG_FILE", config_file.c_str(), 1);
  return config;
}

}  // namespace testing
}  // namespace cuttlefish
