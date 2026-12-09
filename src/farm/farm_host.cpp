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

#include "farm/farm_host.h"

#include <fcntl.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>

#include "dispatch/debversion.h"

namespace cuttlefish::farm {

FarmHost ReleaseFarmHost() {
  FarmHost host;
  host.base_version = dispatch::DpkgBaseVersion;
  return host;
}

tl::expected<std::string, std::string> FarmsDirFromEnvironment() {
  std::string base;
  const char* xdg = std::getenv("XDG_DATA_HOME");
  if (xdg != nullptr && xdg[0] == '/') {
    base = xdg;
  } else {
    const char* home = std::getenv("HOME");
    std::string home_dir;
    if (home != nullptr && home[0] == '/') {
      home_dir = home;
    } else if (const struct passwd* pw = getpwuid(getuid());
               pw != nullptr && pw->pw_dir != nullptr &&
               pw->pw_dir[0] == '/') {
      home_dir = pw->pw_dir;
    } else {
      return tl::unexpected(std::string(
          "no data directory: neither XDG_DATA_HOME nor HOME is an absolute "
          "path, and the user has no home directory. Fix: set HOME"));
    }
    base = home_dir + "/.local/share";
  }
  while (base.size() > 1 && base.back() == '/') {
    base.pop_back();
  }
  return base + "/cuttlefish-virtuallte/farms";
}

}  // namespace cuttlefish::farm
