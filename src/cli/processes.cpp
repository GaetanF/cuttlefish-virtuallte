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

#include "cli/processes.h"

#include <dirent.h>
#include <sys/stat.h>
#include <limits.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "config/instance_env.h"
#include "dispatch/files.h"
#include "dispatch/native_detect.h"

namespace cuttlefish::cli {
namespace {

// The value of CUTTLEFISH_INSTANCE in an environ file: nullopt when unset,
// "" when unreadable is reported through *unreadable.
std::optional<std::string> InstanceVariable(const std::string& path,
                                            bool* unreadable) {
  auto text = dispatch::ReadSmallFile(path, 4 * 1024 * 1024);
  if (!text) {
    *unreadable = true;
    return std::nullopt;
  }
  const std::string key =
      std::string(cuttlefish::kCuttlefishInstanceEnvVarName) + "=";
  std::string_view rest = *text;
  while (!rest.empty()) {
    const size_t end = rest.find('\0');
    const std::string_view entry = rest.substr(0, end);
    rest = end == std::string_view::npos ? std::string_view()
                                         : rest.substr(end + 1);
    if (entry.substr(0, key.size()) == key) {
      return std::string(entry.substr(key.size()));
    }
  }
  return std::nullopt;
}

std::string Describe(long pid, const std::string& exe) {
  return "pid " + std::to_string(pid) + " (" + exe + ")";
}

// What identifies a program of the group of `farm` (CheckOwnInstance-
// Activity): the names of <farm>/bin's entries and cvd's, and the
// directories its programs start from. No names (all may be) when
// <farm>/bin cannot be listed.
struct GroupPrograms {
  std::vector<std::string> names;
  std::vector<std::string> roots;
};

GroupPrograms ProgramsOf(const CliHost& host, const std::string& farm) {
  GroupPrograms programs;
  programs.roots = {farm, host.farm.common_dir, host.host.prefix};
  DIR* bin = opendir((farm + "/bin").c_str());
  if (bin == nullptr) {
    return programs;
  }
  while (const dirent* entry = readdir(bin)) {
    const std::string name = entry->d_name;
    if (name != "." && name != "..") {
      programs.names.push_back(name);
    }
  }
  closedir(bin);
  for (const char* name : {"cvd", "cvd_internal_start", "run_cvd",
                           "modem_simulator", "webRTC"}) {
    programs.names.push_back(name);
  }
  return programs;
}

tl::expected<InstanceActivity, std::string> LookOnce(
    const CliHost& host, int instance, const GroupPrograms* own_only) {
  InstanceActivity activity;
  auto detected =
      dispatch::DetectNativeUnderActivation(host.host, instance, {});
  if (!detected) {
    return tl::unexpected(detected.error());
  }
  std::set<long> seen;
  for (const dispatch::InstanceProcess& p : detected->processes) {
    seen.insert(p.pid);
    activity.running.push_back(p.program + " runs for instance " +
                               std::to_string(instance) + ": " +
                               Describe(p.pid, p.exe));
  }
  // Another user's process cannot be read by a user: own_only leaves the
  // detector's count out and counts this user's own below.
  activity.undetermined = own_only ? 0 : detected->undetermined;
  const std::string locks = host.host.run_dir + "/locks/";
  if (detected->modem_lock_held) {
    activity.running.push_back(locks + "instance-" +
                               std::to_string(instance) +
                               ".modem is held: the activated modem runs");
  }
  if (detected->webrtc_lock_held) {
    activity.running.push_back(locks + "instance-" +
                               std::to_string(instance) +
                               ".webrtc is held: the activated webRTC runs");
  }

  DIR* dir = opendir(host.host.proc_dir.c_str());
  if (dir == nullptr) {
    const int error = errno;
    return tl::unexpected("cannot list " + host.host.proc_dir + ": " +
                          std::strerror(error));
  }
  const long self = static_cast<long>(getpid());
  while (const dirent* entry = readdir(dir)) {
    const std::string_view name = entry->d_name;
    if (name.empty() ||
        name.find_first_not_of("0123456789") != std::string_view::npos) {
      continue;
    }
    const long pid = std::stol(std::string(name));
    if (pid == self || seen.count(pid) != 0) {
      continue;
    }
    const std::string base = host.host.proc_dir + "/" + std::string(name);
    if (own_only != nullptr) {
      // The real uid (dispatch::ProcessUid): a non-dumpable process of this
      // user, whose /proc directory root owns, is still counted.
      const auto uid = dispatch::ProcessUid(base);
      if (!uid || *uid != geteuid()) {
        continue;
      }
    }
    bool unreadable = false;
    const auto value = InstanceVariable(base + "/environ", &unreadable);
    if (!value) {
      // An environment that cannot be read (too large, or not this user's)
      // could hide the instance: undetermined, unless the process is gone.
      // As this user, one that cannot be a program of the group by its
      // name (sshd's session, ssh-agent: non-dumpable) is only noted.
      struct stat st {};
      if (unreadable && lstat(base.c_str(), &st) == 0) {
        std::string label;
        if (own_only == nullptr ||
            dispatch::MayBeProgram(base, own_only->names, own_only->roots,
                                   &label)) {
          ++activity.undetermined;
        } else {
          activity.unrelated.push_back("pid " + std::string(name) + " (" +
                                       label + ")");
        }
      }
      continue;
    }
    bool defaulted = false;
    int of = 0;
    try {
      of = InstanceFromString(*value, &defaulted);
    } catch (const std::exception&) {
      continue;
    }
    if (of != instance) {
      continue;
    }
    char exe[PATH_MAX];
    const ssize_t n = readlink((base + "/exe").c_str(), exe, sizeof(exe) - 1);
    const std::string exe_text =
        n > 0 ? std::string(exe, static_cast<size_t>(n)) : "exe unreadable";
    activity.running.push_back(
        "a process with CUTTLEFISH_INSTANCE=" + *value + " runs: " +
        Describe(pid, exe_text));
  }
  closedir(dir);
  return activity;
}

tl::expected<InstanceActivity, std::string> Look(
    const CliHost& host, int instance, const GroupPrograms* own_only) {
  for (int attempt = 0;; ++attempt) {
    auto activity = LookOnce(host, instance, own_only);
    if (!activity || activity->undetermined == 0 ||
        attempt + 1 >= host.settle_tries) {
      return activity;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

}  // namespace

tl::expected<InstanceActivity, std::string> CheckInstanceActivity(
    const CliHost& host, int instance) {
  return Look(host, instance, /*own_only=*/nullptr);
}

tl::expected<InstanceActivity, std::string> CheckOwnInstanceActivity(
    const CliHost& host, int instance, const std::string& farm) {
  const GroupPrograms programs = ProgramsOf(host, farm);
  return Look(host, instance, &programs);
}

}  // namespace cuttlefish::cli
