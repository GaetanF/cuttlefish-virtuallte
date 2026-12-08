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

#include "config/instance_env.h"

#include <cstdlib>
#include <string>

namespace cuttlefish {
namespace {

// config_constants.h
constexpr char kVsocUserPrefix[] = "vsoc-";
constexpr char kCvdNamePrefix[] = "cvd-";

// environment.cpp: StringFromEnv(varname, defval)
std::string StringFromEnv(const char* varname, const std::string& defval) {
  const char* const valstr = std::getenv(varname);
  if (!valstr) {
    return defval;
  }
  return valstr;
}

bool StartsWith(const std::string& s, const std::string& prefix) {
  return s.compare(0, prefix.size(), prefix) == 0;
}

}  // namespace

// config_utils.cpp: InstanceFromEnvironment(), without its logging
InstanceSource InstanceSourceFromEnvironment() {
  std::string instance_str = StringFromEnv(kCuttlefishInstanceEnvVarName, "");
  if (!instance_str.empty()) {
    return {InstanceSource::Kind::kInstanceVariable, instance_str};
  }
  // Try to get it from the user instead
  instance_str = StringFromEnv("USER", "");
  if (instance_str.empty()) {
    return {InstanceSource::Kind::kUnset, ""};
  }
  if (!StartsWith(instance_str, kVsocUserPrefix)) {
    // No user or we don't recognize this user
    return {InstanceSource::Kind::kNonVsocUser, instance_str};
  }
  return {InstanceSource::Kind::kVsocUser, instance_str};
}

// config_utils.cpp: InstanceFromString(), without its logging
int InstanceFromString(std::string instance_str, bool* defaulted,
                       std::string* parsed) {
  *defaulted = false;
  if (StartsWith(instance_str, kVsocUserPrefix)) {
    instance_str = instance_str.substr(std::string(kVsocUserPrefix).size());
  } else if (StartsWith(instance_str, kCvdNamePrefix)) {
    instance_str = instance_str.substr(std::string(kCvdNamePrefix).size());
  }
  if (parsed != nullptr) {
    *parsed = instance_str;
  }

  int instance = std::stoi(instance_str);
  if (instance <= 0) {
    *defaulted = true;
    return kDefaultInstance;
  }
  return instance;
}

std::string ConfigFilePathFromEnvironment() {
  return StringFromEnv(kCuttlefishConfigEnvVarName,
                       StringFromEnv("HOME", ".") + "/.cuttlefish_config.json");
}

}  // namespace cuttlefish
