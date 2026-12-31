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
#include <iterator>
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
constexpr char kCommonDir[] = "/usr/lib/cuttlefish-common";

std::optional<std::string> ReadLinkAt(const std::string& path) {
  char target[PATH_MAX];
  const ssize_t n = readlink(path.c_str(), target, sizeof(target) - 1);
  if (n < 0) {
    return std::nullopt;  // errno says why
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

std::optional<uid_t> ProcessUid(const std::string& base) {
  if (auto status = ReadSmallFile(base + "/status", 64 * 1024); status) {
    const size_t at = status->find("\nUid:");
    if (at != std::string::npos) {
      const size_t begin = status->find_first_of("0123456789", at + 5);
      const size_t end = status->find_first_not_of("0123456789", begin);
      if (begin != std::string::npos && begin < status->find('\n', at + 1)) {
        try {
          return static_cast<uid_t>(
              std::stoul(status->substr(begin, end - begin)));
        } catch (const std::exception&) {
        }
      }
    }
  }
  struct stat st {};
  if (lstat(base.c_str(), &st) != 0) {
    return std::nullopt;
  }
  return st.st_uid;
}

bool MayBeProgram(const std::string& base,
                  const std::vector<std::string>& names,
                  const std::vector<std::string>& roots, std::string* label) {
  constexpr size_t kCommLength = 15;  // TASK_COMM_LEN - 1
  auto comm = ReadSmallFile(base + "/comm", 4096);
  if (comm && !comm->empty() && comm->back() == '\n') {
    comm->pop_back();
  }
  auto cmdline = ReadSmallFile(base + "/cmdline", 64 * 1024);
  std::string argv0;
  if (cmdline) {
    argv0 = cmdline->substr(0, cmdline->find('\0'));
  }
  *label = comm && !comm->empty() ? *comm : argv0;
  if ((!comm || comm->empty()) && argv0.empty()) {
    return true;  // nothing identifies it
  }
  if (names.empty()) {
    return true;
  }
  const std::string last = argv0.substr(argv0.rfind('/') + 1);
  for (const std::string& name : names) {
    if ((comm && !comm->empty() && *comm == name.substr(0, kCommLength)) ||
        last == name) {
      return true;
    }
  }
  for (const std::string& root : roots) {
    if (!root.empty() && argv0.compare(0, root.size() + 1, root + "/") == 0) {
      return true;
    }
  }
  return false;
}

tl::expected<NativeDetection, std::string> DetectNativeUnderActivation(
    const Host& host, int instance,
    const std::vector<std::string>& official_roots) {
  NativeDetection found;
  const std::string n = std::to_string(instance);
  const std::string activation = ActivationPath(host, instance);
  struct stat st {};
  found.activated = lstat(activation.c_str(), &st) == 0;

  // /proc/<pid>/exe is resolved: compare with resolved roots.
  std::vector<std::string> roots;
  for (const std::string& root : official_roots.empty()
                                     ? std::vector<std::string>{kCommonDir}
                                     : official_roots) {
    char resolved[PATH_MAX];
    roots.push_back(realpath(root.c_str(), resolved) != nullptr ? resolved
                                                                 : root);
  }
  auto resolved_prefix = [&](const std::string& path) {
    char resolved[PATH_MAX];
    return realpath(path.c_str(), resolved) != nullptr ? std::string(resolved)
                                                       : path;
  };
  const std::string prefix = resolved_prefix(host.prefix);
  std::vector<std::string> searched = roots;
  searched.push_back(prefix);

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
    if (geteuid() != 0) {
      // As a user: another user's process cannot be this user's instance,
      // and could not be read anyway.
      const auto uid = ProcessUid(base);
      if (!uid || *uid != geteuid()) {
        continue;
      }
    }
    auto exe = ReadLinkAt(base + "/exe");
    if (!exe) {
      // Gone since the listing, or a kernel thread (no exe): not one of
      // ours. Any other failure (another user's process: EACCES) could be
      // the instance's: it is counted, as an unreadable environ is.
      // As a user, one of the user's own non-dumpable processes (sshd's
      // session, ssh-agent) is skipped when its name is not a watched one.
      const int error = errno;
      std::string label;
      if (error != ENOENT &&
          (geteuid() == 0 ||
           MayBeProgram(base, {std::begin(kWatched), std::end(kWatched)},
                        searched, &label))) {
        ++found.undetermined;
      }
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
    if (!of) {
      ++found.undetermined;
      continue;
    }
    if (*of != instance) {
      continue;
    }
    InstanceProcess p;
    p.pid = std::stol(std::string(name));
    p.program = program;
    p.exe = *exe;
    if (program == "run_cvd") {
      p.kind = InstanceProcess::Kind::kRunCvd;
    } else if (*exe == prefix + "/dispatch/" + program) {
      p.kind = InstanceProcess::Kind::kDispatcher;
    } else if (*exe == prefix + "/bin/" + program) {
      p.kind = InstanceProcess::Kind::kOurs;
    } else {
      for (const std::string& root : roots) {
        if (*exe == root + "/bin/" + program) {
          p.kind = InstanceProcess::Kind::kOfficial;
        }
      }
    }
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

  const std::string undetermined =
      found.undetermined == 0
          ? std::string()
          : "; undetermined (" + std::to_string(found.undetermined) +
                " processes unreadable)";
  if (!found.activated) {
    found.message = "instance " + n + " has no activation (" + activation +
                    "): it runs native by design" + undetermined;
    return found;
  }
  std::string official;
  std::string running;
  std::string in_flight;
  std::string other;
  auto add = [](std::string& list, const InstanceProcess& p) {
    list += (list.empty() ? "" : ", ") + p.program + " (pid " +
            std::to_string(p.pid) + ")";
  };
  for (const InstanceProcess& p : found.processes) {
    switch (p.kind) {
      case InstanceProcess::Kind::kOfficial:
        official += "; pid " + std::to_string(p.pid) + " runs the official " +
                    p.exe + ", not " + prefix + "/bin/" + p.program;
        break;
      case InstanceProcess::Kind::kDispatcher:
        add(in_flight, p);
        break;
      case InstanceProcess::Kind::kOther:
        other += (other.empty() ? "" : ", ") + p.program + " (pid " +
                 std::to_string(p.pid) + ", " + p.exe + ")";
        break;
      default:
        add(running, p);
    }
  }
  if (!official.empty()) {
    found.native = true;
    found.message =
        "instance " + n + " is activated (" + activation +
        ") but running native" + official +
        ". A VirtualLTE program was started without its dispatcher, which "
        "happens when cvd relinked the farm's bin/ (--host_substitutions, "
        "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE). Fix: stop the whole group "
        "(cvd-virtuallte stop " + n + "), run cvd-virtuallte refresh " + n +
        ", which rebuilds its farm in place, then start it with "
        "cvd-virtuallte start " + n + "; the group keeps its data" +
        undetermined;
    return found;
  }
  std::string text = "instance " + n + " is activated; ";
  text += running.empty() ? std::string("none of its programs runs")
                          : "running: " + running;
  if (!in_flight.empty()) {
    text += "; starting or failing (dispatcher still running): " + in_flight;
  }
  if (!other.empty()) {
    text += "; of unknown origin: " + other;
  }
  text += std::string("; instance locks ") +
          (found.modem_lock_held ? "modem held" : "modem free") + ", " +
          (found.webrtc_lock_held ? "webRTC held" : "webRTC free");
  found.message = text + undetermined;
  return found;
}

}  // namespace cuttlefish::dispatch
