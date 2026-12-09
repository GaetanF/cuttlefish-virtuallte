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
#include <grp.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/mman.h>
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
  // stderr goes to a memory file, read once cvd has exited: no pipe that
  // could fill while stdout is being read.
  int errors_fd = -1;
  if (capture) {
    errors_fd = memfd_create("cvd-stderr", MFD_CLOEXEC);
    if (errors_fd < 0) {
      const int error = errno;
      close(pipe_fds[0]);
      close(pipe_fds[1]);
      return tl::unexpected("cannot capture cvd's messages: " + Errno(error));
    }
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
      close(errors_fd);
    }
    return tl::unexpected("cannot start " + host.cvd + ": " + Errno(error));
  }
  if (pid == 0) {
    if (capture && (dup2(pipe_fds[1], STDOUT_FILENO) < 0 ||
                    dup2(errors_fd, STDERR_FILENO) < 0)) {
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
  if (capture) {
    char buffer[65536];
    off_t offset = 0;
    for (;;) {
      const ssize_t n = pread(errors_fd, buffer, sizeof(buffer), offset);
      if (n > 0) {
        run.errors.append(buffer, static_cast<size_t>(n));
        offset += n;
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
    close(errors_fd);
  }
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
    // cvd's last lines say why; its log lines before them do not.
    std::string errors = run->errors;
    while (!errors.empty() && (errors.back() == '\n' || errors.back() == ' ')) {
      errors.pop_back();
    }
    constexpr size_t kTail = 2000;
    if (errors.size() > kTail) {
      errors = "..." + errors.substr(errors.size() - kTail);
    }
    return tl::unexpected(
        "cvd fleet failed (exit " + std::to_string(run->status) + "): " +
        (errors.empty() ? std::string("no message") : errors) +
        "\nFix: correct what cvd reports; a group whose status cannot be "
        "read makes cvd fleet fail for every group. cvd-virtuallte stop and "
        "remove work without it (see docs/operations.md, \"When cvd fleet "
        "fails\")");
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

namespace {

// One lock file, read without following a link and without opening
// anything that is not a regular file.
CvdLock ReadOneLock(const std::string& path) {
  CvdLock lock;
  lock.path = path;
  const int handle = open(path.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
  if (handle < 0) {
    const int error = errno;
    if (error == ENOENT || error == ENOTDIR) {
      return lock;
    }
    lock.state = CvdLock::State::kUnusable;
    lock.detail = Errno(error);
    return lock;
  }
  struct stat st {};
  if (fstat(handle, &st) != 0) {
    const int error = errno;
    close(handle);
    lock.state = CvdLock::State::kUnusable;
    lock.detail = "cannot stat it: " + Errno(error);
    return lock;
  }
  if (S_ISLNK(st.st_mode)) {
    close(handle);
    lock.state = CvdLock::State::kUnusable;
    lock.detail = "it is a symbolic link, which is never followed";
    return lock;
  }
  if (!S_ISREG(st.st_mode)) {
    close(handle);
    lock.state = CvdLock::State::kUnusable;
    lock.detail = "it is not a regular file";
    return lock;
  }
  // The handle only names the file; this opens that very inode.
  const std::string self = "/proc/self/fd/" + std::to_string(handle);
  const int fd = open(self.c_str(), O_RDONLY | O_NONBLOCK | O_NOCTTY |
                                        O_CLOEXEC);
  const int open_error = errno;
  close(handle);
  if (fd < 0) {
    lock.state = CvdLock::State::kUnusable;
    lock.detail = "cannot read it: " + Errno(open_error);
    return lock;
  }
  char first = 0;
  ssize_t n;
  do {
    n = read(fd, &first, 1);
  } while (n < 0 && errno == EINTR);
  const int read_error = errno;
  close(fd);
  if (n < 0) {
    lock.state = CvdLock::State::kUnusable;
    lock.detail = "cannot read it: " + Errno(read_error);
    return lock;
  }
  lock.state = n == 1 && first == 'I' ? CvdLock::State::kInUse
                                      : CvdLock::State::kFree;
  return lock;
}

char StateCode(CvdLock::State state) {
  switch (state) {
    case CvdLock::State::kAbsent:
      return 'A';
    case CvdLock::State::kFree:
      return 'F';
    case CvdLock::State::kInUse:
      return 'I';
    case CvdLock::State::kUnusable:
      return 'U';
  }
  return 'U';
}

// ReadOneLock in a child switched to uid/gid: its result comes back as one
// state code and the detail.
CvdLock ReadOneLockAs(const std::string& path, uid_t uid, gid_t gid) {
  CvdLock lock;
  lock.path = path;
  lock.state = CvdLock::State::kUnusable;
  int pipe_fds[2] = {-1, -1};
  if (pipe2(pipe_fds, O_CLOEXEC) != 0) {
    const int error = errno;
    lock.detail = "cannot make a pipe: " + Errno(error);
    return lock;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    const int error = errno;
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    lock.detail = "cannot fork: " + Errno(error);
    return lock;
  }
  if (pid == 0) {
    close(pipe_fds[0]);
    if (setgroups(0, nullptr) != 0 || setresgid(gid, gid, gid) != 0 ||
        setresuid(uid, uid, uid) != 0) {
      _exit(2);
    }
    const CvdLock read = ReadOneLock(path);
    const std::string message = std::string(1, StateCode(read.state)) +
                                read.detail;
    (void)!write(pipe_fds[1], message.data(), message.size());
    _exit(0);
  }
  close(pipe_fds[1]);
  std::string message;
  char buffer[512];
  for (;;) {
    const ssize_t n = read(pipe_fds[0], buffer, sizeof(buffer));
    if (n > 0) {
      message.append(buffer, static_cast<size_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  close(pipe_fds[0]);
  int wstatus = 0;
  while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {
  }
  if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0 || message.empty()) {
    lock.detail = "the unprivileged reader failed (uid " +
                  std::to_string(uid) + ")";
    return lock;
  }
  switch (message[0]) {
    case 'A':
      lock.state = CvdLock::State::kAbsent;
      break;
    case 'F':
      lock.state = CvdLock::State::kFree;
      break;
    case 'I':
      lock.state = CvdLock::State::kInUse;
      break;
    default:
      lock.state = CvdLock::State::kUnusable;
      break;
  }
  lock.detail = message.substr(1);
  return lock;
}

}  // namespace

CvdLock ReadCvdInstanceLock(const CliHost& host, int instance) {
  CvdLock found;
  for (const std::string& dir : host.farm.cvd_dirs) {
    const std::string path =
        dir + "/lock/local-instance-" + std::to_string(instance) + ".lock";
    const CvdLock lock =
        geteuid() == 0 || getuid() == 0
            ? ReadOneLockAs(path, host.unprivileged_uid, host.unprivileged_gid)
            : ReadOneLock(path);
    // In use wins, then unusable, then free.
    auto rank = [](CvdLock::State s) {
      return s == CvdLock::State::kInUse      ? 3
             : s == CvdLock::State::kUnusable ? 2
             : s == CvdLock::State::kFree     ? 1
                                              : 0;
    };
    if (rank(lock.state) > rank(found.state)) {
      found = lock;
    }
  }
  return found;
}

}  // namespace cuttlefish::cli
