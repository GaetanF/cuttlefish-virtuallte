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

#include <functional>
#include <string>
#include <vector>

#include "dispatch/host.h"
#include "tl/expected.hpp"

// What the farm generator takes from the host (docs/farm.md).
namespace cuttlefish::farm {

struct FarmHost {
  // What cvd calls cuttlefish-common: the directory its own binary is in
  // (substitute.cc GetCuttlefishCommonDir), installed by cuttlefish-base.
  std::string common_dir = "/usr/lib/cuttlefish-common";
  // Our installation: dispatch/ (the dispatchers) and bin/ (our programs).
  std::string prefix = CFVL_PREFIX;
  // cvd's per-user directories, current then previous location
  // (v1.57.15 cvd/utils/common.cpp kDefaultCvdDir, kPreviousDefaultCvdDir).
  std::vector<std::string> cvd_dirs = {"/var/tmp/cvd", "/tmp/cvd"};
  // The installed cuttlefish-base version (dpkg-query), or why not.
  std::function<tl::expected<std::string, std::string>()> base_version;
  // renameat2(dir, a, dir, b, RENAME_EXCHANGE); empty: the real one. Tests
  // replace it to stand for a file system that cannot exchange (NFS).
  std::function<int(int dir_fd, const char* a, const char* b)> exchange;
};

// The installed paths, and dpkg-query.
FarmHost ReleaseFarmHost();

// ${XDG_DATA_HOME:-$HOME/.local/share}/cuttlefish-virtuallte/farms. A
// relative XDG_DATA_HOME is ignored, as the XDG specification says.
tl::expected<std::string, std::string> FarmsDirFromEnvironment();

}  // namespace cuttlefish::farm
