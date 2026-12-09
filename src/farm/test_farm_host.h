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

// Test builds only (CFVL_DISPATCH_TEST_SEAMS): a fake cuttlefish-common,
// installation and cvd directories, and the cuttlefish-base version, from
// CFVL_TEST_* variables. Release builds do not include this file.
#ifndef CFVL_DISPATCH_TEST_SEAMS
#error "test_farm_host.h is for the test builds only"
#endif

#include <cstdlib>
#include <string>

#include "farm/farm_host.h"

namespace cuttlefish::farm {

inline FarmHost TestFarmHostFromEnvironment() {
  FarmHost host = ReleaseFarmHost();
  if (const char* v = std::getenv("CFVL_TEST_COMMON_DIR")) {
    host.common_dir = v;
  }
  if (const char* v = std::getenv("CFVL_TEST_PREFIX")) {
    host.prefix = v;
  }
  if (const char* v = std::getenv("CFVL_TEST_CVD_DIRS")) {
    host.cvd_dirs.clear();
    std::string dirs = v;
    for (size_t start = 0; start <= dirs.size();) {
      const size_t colon = dirs.find(':', start);
      const size_t end = colon == std::string::npos ? dirs.size() : colon;
      if (end > start) {
        host.cvd_dirs.push_back(dirs.substr(start, end - start));
      }
      start = end + 1;
    }
  }
  if (const char* v = std::getenv("CFVL_TEST_BASE_VERSION")) {
    const std::string version = v;
    host.base_version =
        [version]() -> tl::expected<std::string, std::string> {
      return version;
    };
  }
  if (const char* v = std::getenv("CFVL_TEST_BASE_VERSION_ERROR")) {
    const std::string why = v;
    host.base_version = [why]() -> tl::expected<std::string, std::string> {
      return tl::unexpected(why);
    };
  }
  return host;
}

}  // namespace cuttlefish::farm
