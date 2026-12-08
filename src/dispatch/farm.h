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
#include <string_view>

#include "tl/expected.hpp"

// The farm a dispatcher runs from, and its metadata file
// <farm>/.cfvl/farm.json (docs/activation.md, "The farm").
namespace cuttlefish::dispatch {

inline constexpr int kFarmSchema = 1;

struct Farm {
  std::string root;           // the farm directory (canonical)
  std::string official_root;  // host directory whose bin/ has the official
                              // binaries (canonical)
  std::string fingerprint;    // opaque, written by the farm generator
};

// Parses farm.json. `path` is for messages.
tl::expected<Farm, std::string> ParseFarmJson(const std::string& path,
                                              std::string_view text);

// The farm of a dispatcher invoked as `argv0`. run_cvd starts its children
// as $ANDROID_HOST_OUT/bin/<name> (HostBinaryPath()), which is the farm's
// bin/<name>: a symbolic link to the installed dispatcher. So the farm is
// the parent of argv[0]'s directory. /proc/self/exe cannot be used: it is
// the link's target. The directory is resolved (the group's host_artifacts
// link may lead to it); the final component is not.
tl::expected<Farm, std::string> LocateFarm(const char* argv0);

// <official_root>/bin/<name>, which must lead to an executable regular file
// that is not this dispatcher itself (a farm whose official_root is the
// farm would make a native instance run the dispatcher forever).
tl::expected<std::string, std::string> OfficialBinary(const Farm& farm,
                                                      const std::string& name);

}  // namespace cuttlefish::dispatch
