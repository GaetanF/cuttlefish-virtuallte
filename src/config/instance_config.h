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

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "json/json.h"

namespace cuttlefish {

// Read-only view of the Cuttlefish instance configuration, limited to the
// values the modem uses. It finds and reads the config JSON written by
// assemble_cvd exactly as CuttlefishConfig::Get() and ForDefaultInstance() do
// in Cuttlefish v1.57.15, and returns the same values for the same file and
// environment. docs/instance-config-keys.md lists the keys.
class InstanceConfig {
 public:
  // Path of the config file: $CUTTLEFISH_CONFIG_FILE, else
  // $HOME/.cuttlefish_config.json.
  static std::string ConfigFilePath();

  // Loaded once per process from ConfigFilePath(). nullptr when the file
  // cannot be read or parsed (the reason is logged).
  static const InstanceConfig* Get();

  // Logs that the config file cannot be read and exits with status 1. For
  // callers that cannot run without it.
  [[noreturn]] static const InstanceConfig& Exit();

  // Reads `path` for the instance `instance_id`. nullptr on error.
  static std::unique_ptr<const InstanceConfig> FromFile(const std::string& path,
                                                        int instance_id);

  // Instance number: $CUTTLEFISH_INSTANCE, else the number of a "vsoc-NN"
  // $USER, else 1.
  static int InstanceFromEnvironment();

  std::string instance_dir() const;
  std::string PerInstancePath(std::string_view file_name) const;
  std::string PerInstanceLogPath(std::string_view file_name) const;
  std::string launcher_log_path() const;

  int modem_simulator_host_id() const;
  std::string ril_ipaddr() const;
  uint8_t ril_prefixlen() const;
  std::string ril_gateway() const;
  std::string ril_dns() const;

 private:
  InstanceConfig(Json::Value root, int instance_id);
  const Json::Value& Instance() const;

  Json::Value root_;
  std::string id_;
};

// $ANDROID_HOST_OUT/<file_name>, else $HOME/<file_name>, else ./<file_name>.
std::string DefaultHostArtifactsPath(const std::string& file_name);

}  // namespace cuttlefish
