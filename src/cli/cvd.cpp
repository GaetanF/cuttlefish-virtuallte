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

#include "cli/cvd.h"

#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "dispatch/farm.h"
#include "dispatch/files.h"
#include "dispatch/json.h"

namespace cuttlefish::cli {
namespace {

std::string Errno(int error) { return std::strerror(error); }

std::optional<int> TrailingNumber(std::string_view text,
                                  std::string_view prefix) {
  if (text.substr(0, prefix.size()) != prefix) {
    return std::nullopt;
  }
  const std::string_view digits = text.substr(prefix.size());
  if (digits.empty() || digits.size() > 9 ||
      digits.find_first_not_of("0123456789") != std::string_view::npos) {
    return std::nullopt;
  }
  return std::stoi(std::string(digits));
}

const std::string* StringMember(const dispatch::json::Value& object,
                                std::string_view key) {
  const dispatch::json::Value* v = object.Find(key);
  return v != nullptr && v->is_string() ? &v->as_string() : nullptr;
}

}  // namespace

std::vector<std::string> CvdEnvironment(
    const std::vector<std::string>& environment) {
  std::vector<std::string> env;
  const std::string marker = std::string(kMarkerVariable) + "=";
  for (const std::string& entry : environment) {
    if (entry.compare(0, marker.size(), marker) != 0 &&
        entry != kMarkerVariable) {
      env.push_back(entry);
    }
  }
  return env;
}

tl::expected<CvdRun, std::string> RunCvd(const CliHost& host,
                                         const std::vector<std::string>& args,
                                         bool capture) {
  std::vector<std::string> argv_storage = {host.cvd};
  argv_storage.insert(argv_storage.end(), args.begin(), args.end());
  std::vector<char*> argv;
  for (std::string& a : argv_storage) {
    argv.push_back(a.data());
  }
  argv.push_back(nullptr);
  std::vector<std::string> env_storage = CvdEnvironment(host.environment);
  std::vector<char*> envp;
  for (std::string& e : env_storage) {
    envp.push_back(e.data());
  }
  envp.push_back(nullptr);

  int pipe_fds[2] = {-1, -1};
  if (capture && pipe2(pipe_fds, O_CLOEXEC) != 0) {
    const int error = errno;
    return tl::unexpected("cannot make a pipe for cvd: " + Errno(error));
  }
  std::cout.flush();
  std::cerr.flush();
  std::fflush(nullptr);
  const pid_t pid = fork();
  if (pid < 0) {
    const int error = errno;
    if (capture) {
      close(pipe_fds[0]);
      close(pipe_fds[1]);
    }
    return tl::unexpected("cannot start " + host.cvd + ": " + Errno(error));
  }
  if (pid == 0) {
    if (capture && dup2(pipe_fds[1], STDOUT_FILENO) < 0) {
      _exit(127);
    }
    execve(host.cvd.c_str(), argv.data(), envp.data());
    const int error = errno;
    const std::string message = std::string(kName) + ": ERROR: cannot run " +
                                host.cvd + ": " + Errno(error) +
                                ". Fix: install cuttlefish-base\n";
    (void)!write(STDERR_FILENO, message.data(), message.size());
    _exit(127);
  }
  CvdRun run;
  if (capture) {
    close(pipe_fds[1]);
    char buffer[65536];
    for (;;) {
      const ssize_t n = read(pipe_fds[0], buffer, sizeof(buffer));
      if (n > 0) {
        run.output.append(buffer, static_cast<size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
    close(pipe_fds[0]);
  }
  int wstatus = 0;
  while (waitpid(pid, &wstatus, 0) < 0) {
    const int error = errno;
    if (error != EINTR) {
      return tl::unexpected("cannot wait for cvd: " + Errno(error));
    }
  }
  run.status = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus)
                                  : 128 + WTERMSIG(wstatus);
  return run;
}

tl::expected<std::vector<FleetGroup>, std::string> ParseFleet(
    std::string_view json) {
  auto doc = dispatch::json::Parse(json);
  if (!doc) {
    return tl::unexpected("cvd fleet printed no valid JSON: " + doc.error());
  }
  const dispatch::json::Value* groups =
      doc->is_object() ? doc->Find("groups") : nullptr;
  if (groups == nullptr || !groups->is_array()) {
    return tl::unexpected(
        std::string("cvd fleet's JSON has no \"groups\" array"));
  }
  std::vector<FleetGroup> parsed;
  for (const dispatch::json::Value& g : groups->items()) {
    const std::string* name = g.is_object() ? StringMember(g, "group_name")
                                            : nullptr;
    const std::string* metrics = g.is_object() ? StringMember(g, "metrics_dir")
                                               : nullptr;
    const dispatch::json::Value* instances =
        g.is_object() ? g.Find("instances") : nullptr;
    if (name == nullptr || metrics == nullptr || instances == nullptr ||
        !instances->is_array()) {
      return tl::unexpected(std::string(
          "cvd fleet's JSON has a group without group_name, metrics_dir or "
          "instances"));
    }
    FleetGroup group;
    group.name = *name;
    constexpr std::string_view kMetrics = "/home/metrics";
    if (metrics->size() <= kMetrics.size() ||
        metrics->compare(metrics->size() - kMetrics.size(), kMetrics.size(),
                         kMetrics) != 0) {
      return tl::unexpected("group " + *name + ": metrics_dir \"" + *metrics +
                            "\" is not <group dir>/home/metrics as cvd "
                            "1.57.15 makes it");
    }
    group.base_dir = metrics->substr(0, metrics->size() - kMetrics.size());
    for (const dispatch::json::Value& i : instances->items()) {
      const std::string* iname =
          i.is_object() ? StringMember(i, "instance_name") : nullptr;
      const std::string* status =
          i.is_object() ? StringMember(i, "status") : nullptr;
      const std::string* dir =
          i.is_object() ? StringMember(i, "instance_dir") : nullptr;
      if (iname == nullptr || status == nullptr || dir == nullptr) {
        return tl::unexpected("group " + *name +
                              ": an instance without instance_name, status "
                              "or instance_dir in cvd fleet's JSON");
      }
      FleetInstance instance;
      instance.name = *iname;
      instance.status = *status;
      instance.instance_dir = *dir;
      const std::string_view leaf =
          std::string_view(*dir).substr(dir->rfind('/') + 1);
      auto id = TrailingNumber(leaf, "cvd-");
      if (!id) {
        id = TrailingNumber(leaf, "cuttlefish_runtime.");
      }
      if (!id) {
        return tl::unexpected("group " + *name + ": instance_dir \"" + *dir +
                              "\" names no instance number");
      }
      instance.id = *id;
      group.instances.push_back(instance);
    }
    parsed.push_back(group);
  }
  return parsed;
}

tl::expected<std::vector<FleetGroup>, std::string> Fleet(const CliHost& host) {
  auto run = RunCvd(host, {"fleet"}, /*capture=*/true);
  if (!run) {
    return tl::unexpected(run.error());
  }
  if (run->status != 0) {
    return tl::unexpected(
        "cvd fleet failed (exit " + std::to_string(run->status) +
        "; its messages are above). Fix: correct what cvd reports; a group "
        "whose status cannot be read makes cvd fleet fail for every group");
  }
  return ParseFleet(run->output);
}

std::string GroupName(int instance) {
  return kGroupPrefix + std::to_string(instance);
}

std::optional<int> GroupInstance(std::string_view group_name) {
  auto n = TrailingNumber(group_name, kGroupPrefix);
  if (!n || *n < 1 || *n > kMaxInstance ||
      group_name.substr(sizeof(kGroupPrefix) - 1, 1) == "0") {
    return std::nullopt;
  }
  return n;
}

tl::expected<VirtualLteGroup, std::string> CheckGroup(const FleetGroup& group,
                                                      int instance) {
  const std::string fix =
      ". Fix: remove it (cvd --group_name=" + group.name +
      " rm) and create it with cvd-virtuallte create " +
      std::to_string(instance);
  if (group.instances.size() != 1 || group.instances[0].id != instance ||
      group.instances[0].name != std::to_string(instance)) {
    std::string has;
    for (const FleetInstance& i : group.instances) {
      has += (has.empty() ? "" : ", ") + std::to_string(i.id) + " (named " +
             i.name + ")";
    }
    return tl::unexpected("group " + group.name +
                          " must have exactly instance " +
                          std::to_string(instance) + ", but has " +
                          (has.empty() ? std::string("none") : has) +
                          ": it was not made by cvd-virtuallte" + fix);
  }
  const std::string link = group.base_dir + "/artifacts/host_tools";
  char resolved[PATH_MAX];
  if (realpath(link.c_str(), resolved) == nullptr) {
    const int error = errno;
    return tl::unexpected("group " + group.name + ": its host tools " + link +
                          " do not resolve: " + Errno(error) + fix);
  }
  VirtualLteGroup found{group, resolved};
  struct stat st {};
  if (lstat((found.farm + "/" + dispatch::kFarmJsonPath).c_str(), &st) != 0) {
    return tl::unexpected("group " + group.name + ": its host tools " +
                          found.farm +
                          " are not a cuttlefish-virtuallte farm (no " +
                          dispatch::kFarmJsonPath + ")" + fix);
  }
  return found;
}

bool CvdInstanceAllocated(const CliHost& host, int instance,
                          std::string* lock_file) {
  for (const std::string& dir : host.farm.cvd_dirs) {
    const std::string path =
        dir + "/lock/local-instance-" + std::to_string(instance) + ".lock";
    auto text = dispatch::ReadSmallFile(path, 4096);
    if (text && !text->empty() && (*text)[0] == 'I') {
      if (lock_file != nullptr) {
        *lock_file = path;
      }
      return true;
    }
  }
  return false;
}

}  // namespace cuttlefish::cli
