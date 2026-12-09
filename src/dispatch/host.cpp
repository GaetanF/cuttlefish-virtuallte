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

#include "dispatch/host.h"

#include "dispatch/debversion.h"

#include <grp.h>
#include <pwd.h>
#include <unistd.h>

#include <optional>
#include <string>
#include <vector>

namespace cuttlefish::dispatch {

Host ReleaseHost() {
  Host host;
  host.base_version = DpkgBaseVersion;
  host.group_id = []() -> std::optional<gid_t> {
    const struct group* group = getgrnam(kGroupName);
    if (group == nullptr) {
      return std::nullopt;
    }
    return group->gr_gid;
  };
  host.user_name = [](uid_t uid) -> std::optional<std::string> {
    const struct passwd* pw = getpwuid(uid);
    if (pw == nullptr) {
      return std::nullopt;
    }
    return std::string(pw->pw_name);
  };
  host.user_id = [](const std::string& name) -> std::optional<uid_t> {
    const struct passwd* pw = getpwnam(name.c_str());
    if (pw == nullptr) {
      return std::nullopt;
    }
    return pw->pw_uid;
  };
  host.user_info = [](const std::string& name) {
    UserInfo info;
    const struct passwd* pw = getpwnam(name.c_str());
    if (pw == nullptr) {
      return info;
    }
    info.exists = true;
    const struct group* group = getgrnam(kGroupName);
    if (group == nullptr) {
      return info;
    }
    const gid_t wanted = group->gr_gid;
    const gid_t primary = pw->pw_gid;
    int count = 64;
    std::vector<gid_t> groups(count);
    if (getgrouplist(name.c_str(), primary, groups.data(), &count) < 0) {
      groups.resize(count);
      getgrouplist(name.c_str(), primary, groups.data(), &count);
    }
    groups.resize(count > 0 ? count : 0);
    for (gid_t g : groups) {
      if (g == wanted) {
        info.in_group = true;
      }
    }
    return info;
  };
  return host;
}

}  // namespace cuttlefish::dispatch
