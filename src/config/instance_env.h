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

#include <string>

// The instance number and the config file path, from the environment, as
// Cuttlefish v1.57.15 computes them (host/libs/config/config_utils.cpp and
// cuttlefish_config.cpp). Shared by InstanceConfig (the modem) and the
// dispatchers. These functions only use the C++ standard library and do not
// log: the dispatchers link nothing else, and say nothing in native mode.
namespace cuttlefish {

inline constexpr char kCuttlefishInstanceEnvVarName[] = "CUTTLEFISH_INSTANCE";
inline constexpr char kCuttlefishConfigEnvVarName[] = "CUTTLEFISH_CONFIG_FILE";
inline constexpr int kDefaultInstance = 1;

// The decision of config_utils.cpp's InstanceFromEnvironment(), before the
// string is parsed.
struct InstanceSource {
  enum class Kind {
    kInstanceVariable,  // $CUTTLEFISH_INSTANCE, non-empty: parse `value`
    kVsocUser,          // $USER starting with "vsoc-": parse `value`
    kUnset,             // CUTTLEFISH_INSTANCE and USER unset or empty
    kNonVsocUser,       // $USER of another form
  };
  Kind kind;
  std::string value;
};

InstanceSource InstanceSourceFromEnvironment();

// config_utils.cpp: InstanceFromString(). A "vsoc-" or "cvd-" prefix is
// dropped and the rest is parsed with std::stoi, which throws
// std::invalid_argument or std::out_of_range as upstream's does. A value
// <= 0 gives kDefaultInstance and sets *defaulted. *parsed, when given,
// receives the string that was parsed (without the prefix).
int InstanceFromString(std::string instance_str, bool* defaulted,
                       std::string* parsed = nullptr);

// cuttlefish_config.cpp: CuttlefishConfig::Get(). $CUTTLEFISH_CONFIG_FILE,
// else $HOME/.cuttlefish_config.json (config_utils.cpp:
// GetGlobalConfigFileLink(), "." without HOME).
std::string ConfigFilePathFromEnvironment();

}  // namespace cuttlefish
