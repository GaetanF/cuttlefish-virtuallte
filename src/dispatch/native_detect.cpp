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

#include "dispatch/native_detect.h"

#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <exception>
#include <optional>
#include <string>
#include <string_view>

#include "config/instance_env.h"
#include "dispatch/activation.h"
#include "dispatch/files.h"
#include "dispatch/locks.h"

namespace cuttlefish::dispatch {
namespace {

constexpr const char* kWatched[] = {"run_cvd", "modem_simulator", "webRTC"};

std::optional<std::string> ReadLinkAt(const std::string& path) {
  char target[PATH_MAX];
  const ssize_t n = readlink(path.c_str(), target, sizeof(target) - 1);
  if (n < 0) {
    return std::nullopt;
  }
  std::string text(target, n);
  // The binary was replaced or removed since the process started.
  constexpr std::string_view kDeleted = " (deleted)";
  if (text.size() > kDeleted.size() &&
      text.compare(text.size() - kDeleted.size(), kDeleted.size(),
                   kDeleted) == 0) {
    text.resize(text.size() - kDeleted.size());
  }
  return text;
}

// The instance a process belongs to, from its environment as upstream's
// InstanceFromEnvironment() reads CUTTLEFISH_INSTANCE (1 when unset).
std::optional<int> ProcessInstance(const std::string& environ_path) {
  auto text = ReadSmallFile(environ_path, 4 * 1024 * 1024);
  if (!text) {
    return std::nullopt;
  }
  const std::string key = std::string(kCuttlefishInstanceEnvVarName) + "=";
  std::string_view rest = *text;
  while (!rest.empty()) {
    const size_t end = rest.find('\0');
    const std::string_view entry = rest.substr(0, end);
    rest = end == std::string_view::npos ? std::string_view()
                                         : rest.substr(end + 1);
    if (entry.substr(0, key.size()) == key) {
      try {
        bool defaulted = false;
        return InstanceFromString(std::string(entry.substr(key.size())),
                                  &defaulted);
      } catch (const std::exception&) {
        return std::nullopt;
      }
    }
  }
  return kDefaultInstance;
}

// Whether <run_dir>/locks/<name> has a flock holder. A missing lock file
// has none.
tl::expected<bool, std::string> LockHeld(const Host& host,
                                         const std::string& name) {
  const std::string path = host.run_dir + "/locks/" + name;
  struct stat st {};
  if (stat(path.c_str(), &st) != 0) {
    return false;
  }
  const auto holder = LockHolder(host, st.st_dev, st.st_ino);
  if (holder && *holder < 0) {
    return tl::unexpected("cannot read " + host.proc_locks);
  }
  return holder.has_value();
}

}  // namespace

tl::expected<NativeDetection, std::string> DetectNativeUnderActivation(
    const Host& host, int instance) {
  NativeDetection found;
  const std::string n = std::to_string(instance);
  const std::string activation = ActivationPath(host, instance);
  struct stat st {};
  found.activated = lstat(activation.c_str(), &st) == 0;

  DIR* dir = opendir(host.proc_dir.c_str());
  if (dir == nullptr) {
    return tl::unexpected("cannot list " + host.proc_dir + ": " +
                          std::strerror(errno));
  }
  while (const dirent* entry = readdir(dir)) {
    const std::string_view name = entry->d_name;
    if (name.empty() ||
        name.find_first_not_of("0123456789") != std::string_view::npos) {
      continue;
    }
    const std::string base = host.proc_dir + "/" + std::string(name);
    auto exe = ReadLinkAt(base + "/exe");
    if (!exe) {
      continue;
    }
    const std::string program = exe->substr(exe->rfind('/') + 1);
    bool watched = false;
    for (const char* w : kWatched) {
      watched = watched || program == w;
    }
    if (!watched) {
      continue;
    }
    const auto of = ProcessInstance(base + "/environ");
    if (!of || *of != instance) {
      continue;
    }
    InstanceProcess p;
    p.pid = std::stol(std::string(name));
    p.program = program;
    p.exe = *exe;
    p.ours = program != "run_cvd" && *exe == host.prefix + "/bin/" + program;
    found.processes.push_back(p);
  }
  closedir(dir);

  auto modem_lock = LockHeld(host, InstanceLockName(instance, true));
  auto webrtc_lock = LockHeld(host, InstanceLockName(instance, false));
  if (!modem_lock || !webrtc_lock) {
    return tl::unexpected(!modem_lock ? modem_lock.error()
                                      : webrtc_lock.error());
  }
  found.modem_lock_held = *modem_lock;
  found.webrtc_lock_held = *webrtc_lock;

  if (!found.activated) {
    found.message = "instance " + n + " has no activation (" + activation +
                    "): it runs native by design";
    return found;
  }
  std::string problems;
  std::string running;
  for (const InstanceProcess& p : found.processes) {
    running += (running.empty() ? "" : ", ") + p.program + " (pid " +
               std::to_string(p.pid) + ")";
    if (p.program == "run_cvd") {
      continue;
    }
    const bool modem = p.program == "modem_simulator";
    const bool held = modem ? found.modem_lock_held : found.webrtc_lock_held;
    const std::string lock =
        host.run_dir + "/locks/" + InstanceLockName(instance, modem);
    if (!p.ours) {
      problems += "; pid " + std::to_string(p.pid) + " runs " + p.exe +
                  ", not " + host.prefix + "/bin/" + p.program;
    } else if (!held) {
      problems += "; pid " + std::to_string(p.pid) + " runs our " +
                  p.program + " but nothing holds " + lock;
    }
    if (!p.ours && !held) {
      problems += ", and nothing holds " + lock;
    }
  }
  if (!problems.empty()) {
    found.native = true;
    found.message =
        "instance " + n + " is activated (" + activation +
        ") but running native" + problems +
        ". A VirtualLTE program was started without its dispatcher, which "
        "happens when cvd relinked the farm's bin/ (--host_substitutions, "
        "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE). Fix: stop the group, "
        "remove it and create it again on a new farm, then check it with "
        "cuttlefish-virtuallte-farm verify";
    return found;
  }
  found.message = "instance " + n + " is activated; " +
                  (running.empty() ? std::string("none of its programs runs")
                                   : "running: " + running +
                                         ", dispatched and locked");
  return found;
}

}  // namespace cuttlefish::dispatch
