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

// Each accessor reproduces the Cuttlefish v1.57.15 function named in its
// comment (host/libs/config/), so that paths and values match what the
// upstream modem_simulator computes from the same file and environment.

#include "config/instance_config.h"

#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/log.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "json/json.h"

#include "cuttlefish/common/libs/utils/environment.h"
#include "cuttlefish/common/libs/utils/files.h"
#include "cuttlefish/host/libs/log_names/log_names.h"

namespace cuttlefish {
namespace {

// config_constants.h
constexpr char kCuttlefishConfigEnvVarName[] = "CUTTLEFISH_CONFIG_FILE";
constexpr char kCuttlefishInstanceEnvVarName[] = "CUTTLEFISH_INSTANCE";
constexpr char kVsocUserPrefix[] = "vsoc-";
constexpr char kCvdNamePrefix[] = "cvd-";
constexpr char kLogDirName[] = "logs";
constexpr int kDefaultInstance = 1;

// JSON keys, cuttlefish_config.cpp and cuttlefish_config_instance.cpp
constexpr char kRootDir[] = "root_dir";
constexpr char kInstances[] = "instances";
constexpr char kModemSimulatorId[] = "modem_simulator_host_id";
constexpr char kRilIpaddr[] = "ril_ipaddr";
constexpr char kRilPrefixlen[] = "ril_prefixlen";
constexpr char kRilGateway[] = "ril_gateway";
constexpr char kRilDns[] = "ril_dns";

// config_utils.cpp: InstanceFromString()
int InstanceFromString(std::string instance_str) {
  if (absl::StartsWith(instance_str, kVsocUserPrefix)) {
    instance_str = instance_str.substr(std::string(kVsocUserPrefix).size());
  } else if (absl::StartsWith(instance_str, kCvdNamePrefix)) {
    instance_str = instance_str.substr(std::string(kCvdNamePrefix).size());
  }

  int instance = std::stoi(instance_str);
  if (instance <= 0) {
    LOG(INFO) << "Failed to interpret \"" << instance_str << "\" as an id, "
              << "using instance id " << kDefaultInstance;
    return kDefaultInstance;
  }
  return instance;
}

// config_utils.cpp: GetInstance()
int GetInstance() {
  static int instance_id = InstanceConfig::InstanceFromEnvironment();
  return instance_id;
}

// config_utils.cpp: GetGlobalConfigFileLink()
std::string GetGlobalConfigFileLink() {
  return StringFromEnv("HOME", ".") + "/.cuttlefish_config.json";
}

// cuttlefish_config.cpp: CuttlefishConfig::LoadFromFile()
bool LoadFromFile(const char* file, Json::Value* root) {
  auto real_file_path = AbsolutePath(file);
  if (real_file_path.empty()) {
    LOG(ERROR) << "Could not get real path for file " << file;
    return false;
  }
  Json::CharReaderBuilder builder;
  std::ifstream ifs(real_file_path);
  std::string errorMessage;
  if (!Json::parseFromStream(builder, ifs, root, &errorMessage)) {
    LOG(ERROR) << "Could not read config file " << file << ": " << errorMessage;
    return false;
  }
  return true;
}

}  // namespace

// config_utils.cpp: InstanceFromEnvironment()
int InstanceConfig::InstanceFromEnvironment() {
  std::string instance_str = StringFromEnv(kCuttlefishInstanceEnvVarName, "");
  if (instance_str.empty()) {
    // Try to get it from the user instead
    instance_str = StringFromEnv("USER", "");

    if (instance_str.empty()) {
      VLOG(0) << kCuttlefishInstanceEnvVarName
              << " and USER unset, using instance id " << kDefaultInstance;
      return kDefaultInstance;
    }
    if (!absl::StartsWith(instance_str, kVsocUserPrefix)) {
      // No user or we don't recognize this user
      VLOG(0) << "Non-vsoc user, using instance id " << kDefaultInstance;
      return kDefaultInstance;
    }
  }
  return InstanceFromString(instance_str);
}

// cuttlefish_config.cpp: CuttlefishConfig::Get()
std::string InstanceConfig::ConfigFilePath() {
  return StringFromEnv(kCuttlefishConfigEnvVarName, GetGlobalConfigFileLink());
}

const InstanceConfig* InstanceConfig::Get() {
  // The instance number is resolved after the file is read, as
  // CuttlefishConfig::Get()->ForDefaultInstance() does.
  static std::shared_ptr<const InstanceConfig> config = [] {
    Json::Value root;
    if (!LoadFromFile(ConfigFilePath().c_str(), &root)) {
      return std::shared_ptr<const InstanceConfig>();
    }
    return std::shared_ptr<const InstanceConfig>(
        new InstanceConfig(std::move(root), GetInstance()));
  }();
  return config.get();
}

const InstanceConfig& InstanceConfig::Exit() {
  LOG(ERROR) << "Unable to read the Cuttlefish config file "
             << ConfigFilePath();
  std::exit(1);
}

std::unique_ptr<const InstanceConfig> InstanceConfig::FromFile(
    const std::string& path, int instance_id) {
  Json::Value root;
  if (!LoadFromFile(path.c_str(), &root)) {
    return nullptr;
  }
  return std::unique_ptr<const InstanceConfig>(
      new InstanceConfig(std::move(root), instance_id));
}

InstanceConfig::InstanceConfig(Json::Value root, int instance_id)
    : root_(std::move(root)), id_(std::to_string(instance_id)) {}

// cuttlefish_config_instance.cpp: InstanceSpecific::Dictionary()
const Json::Value& InstanceConfig::Instance() const {
  return root_[kInstances][id_];
}

// cuttlefish_config_instance.cpp: InstanceSpecific::instance_dir(), through
// CuttlefishConfig::InstancesPath() and instances_dir()
std::string InstanceConfig::instance_dir() const {
  const std::string root_dir = root_[kRootDir].asString();
  const std::string instances_dir = AbsolutePath(root_dir + "/instances");
  return AbsolutePath(
      absl::StrCat(instances_dir, "/", kCvdNamePrefix + id_));
}

// cuttlefish_config_instance.cpp: InstanceSpecific::PerInstancePath()
std::string InstanceConfig::PerInstancePath(std::string_view file_name) const {
  return absl::StrCat(instance_dir(), "/", file_name);
}

// cuttlefish_config_instance.cpp: InstanceSpecific::PerInstanceLogPath()
std::string InstanceConfig::PerInstanceLogPath(
    std::string_view file_name) const {
  if (file_name.empty()) {
    // Don't append a / if file_name is empty.
    return PerInstancePath(kLogDirName);
  }
  std::string relative_path = absl::StrCat(kLogDirName, "/", file_name);
  return PerInstancePath(relative_path);
}

// cuttlefish_config_instance.cpp: InstanceSpecific::launcher_log_path()
std::string InstanceConfig::launcher_log_path() const {
  return AbsolutePath(PerInstanceLogPath(kLogNameLauncher));
}

// cuttlefish_config_instance.cpp: InstanceSpecific::modem_simulator_host_id()
int InstanceConfig::modem_simulator_host_id() const {
  return Instance()[kModemSimulatorId].asInt();
}

// cuttlefish_config_instance.cpp: InstanceSpecific::ril_ipaddr()
std::string InstanceConfig::ril_ipaddr() const {
  return Instance()[kRilIpaddr].asString();
}

// cuttlefish_config_instance.cpp: InstanceSpecific::ril_prefixlen()
uint8_t InstanceConfig::ril_prefixlen() const {
  return static_cast<uint8_t>(Instance()[kRilPrefixlen].asUInt());
}

// cuttlefish_config_instance.cpp: InstanceSpecific::ril_gateway()
std::string InstanceConfig::ril_gateway() const {
  return Instance()[kRilGateway].asString();
}

// cuttlefish_config_instance.cpp: InstanceSpecific::ril_dns()
std::string InstanceConfig::ril_dns() const {
  return Instance()[kRilDns].asString();
}

// config_utils.cpp: DefaultHostArtifactsPath()
std::string DefaultHostArtifactsPath(const std::string& file_name) {
  return (StringFromEnv("ANDROID_HOST_OUT", StringFromEnv("HOME", ".")) + "/") +
         file_name;
}

}  // namespace cuttlefish
