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

#include "dispatch/sync.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "dispatch/activation.h"
#include "dispatch/locks.h"
#include "dispatch/runtime.h"

namespace cuttlefish::dispatch {
namespace {

constexpr std::string_view kTempPrefix = ".sync.";

std::string Errno(int error) { return std::strerror(error); }

// A lock file this process has opened, and locked when it was free.
struct Opened {
  int fd = -1;
  bool valid = false;  // IsLockFile
  bool locked = false;
  long holder = 0;     // when not locked: the holder's pid, if known
  std::string content;
};

class LockDir {
 public:
  LockDir(const Host& host, gid_t group, std::string path, SyncResult* result)
      : host_(host), group_(group), path_(std::move(path)), result_(result) {}

  std::string Path(const std::string& name) const {
    return path_ + "/" + name;
  }

  // Opens and tries to lock `name`: nullopt when it does not exist.
  std::optional<Opened> Open(const std::string& name) {
    const std::string path = Path(name);
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NOCTTY |
                                          O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
      if (errno == ENOENT) {
        return std::nullopt;
      }
      // A link, a FIFO opened non-blocking, ...: invalid, and free to
      // replace once checked again by Replace.
      Opened opened;
      opened.locked = true;
      return opened;
    }
    Opened opened;
    opened.fd = fd;
    struct stat st {};
    if (fstat(fd, &st) == 0) {
      opened.valid = IsLockFile(host_, group_, st);
    }
    opened.locked = flock(fd, LOCK_EX | LOCK_NB) == 0;
    if (!opened.locked) {
      const auto pid = LockHolder(host_, st.st_dev, st.st_ino);
      opened.holder = pid && *pid > 0 ? *pid : 0;
    }
    if (opened.valid) {
      char buffer[128];
      const ssize_t n = pread(fd, buffer, sizeof(buffer), 0);
      if (n > 0) {
        opened.content.assign(buffer, static_cast<size_t>(n));
      }
    }
    return opened;
  }

  static void Close(std::optional<Opened>& opened) {
    if (opened && opened->fd >= 0) {
      close(opened->fd);
      opened->fd = -1;
    }
  }

  // Writes `name` with `content` as a lock file and renames it into place.
  bool Write(const std::string& name, const std::string& content) {
    const std::string temp = Path(std::string(kTempPrefix) +
                                  std::to_string(static_cast<long>(getpid())) +
                                  "." + name);
    unlink(temp.c_str());
    const int fd =
        open(temp.c_str(),
             O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
      return Fail("cannot create " + temp + ": " + Errno(errno));
    }
    bool ok = fchown(fd, host_.run_owner, group_) == 0 &&
              fchmod(fd, kLockFileMode) == 0;
    if (ok && !content.empty()) {
      ok = write(fd, content.data(), content.size()) ==
           static_cast<ssize_t>(content.size());
    }
    const int error = errno;
    close(fd);
    if (!ok || rename(temp.c_str(), Path(name).c_str()) != 0) {
      const int saved = ok ? errno : error;
      unlink(temp.c_str());
      return Fail("cannot write the lock file " + Path(name) + ": " +
                  Errno(saved));
    }
    return true;
  }

  bool Remove(const std::string& name) {
    if (unlink(Path(name).c_str()) != 0 && errno != ENOENT) {
      return Fail("cannot remove the lock file " + Path(name) + ": " +
                  Errno(errno));
    }
    return true;
  }

  bool Fail(const std::string& problem) {
    result_->problems.push_back(problem);
    return false;
  }

 private:
  const Host& host_;
  gid_t group_;
  std::string path_;
  SyncResult* result_;
};

// instance-<N>.modem or instance-<N>.webrtc: N, else 0.
int InstanceOfLockName(std::string_view name) {
  constexpr std::string_view kPrefix = "instance-";
  if (name.substr(0, kPrefix.size()) != kPrefix) {
    return 0;
  }
  name.remove_prefix(kPrefix.size());
  size_t digits = 0;
  while (digits < name.size() && name[digits] >= '0' && name[digits] <= '9') {
    ++digits;
  }
  const std::string_view suffix = name.substr(digits);
  if (digits == 0 || digits > 9 || name[0] == '0' ||
      (suffix != ".modem" && suffix != ".webrtc")) {
    return 0;
  }
  return std::stoi(std::string(name.substr(0, digits)));
}

bool IsResourceLockName(std::string_view name) {
  return name.substr(0, 5) == "mbim-" || name.substr(0, 6) == "audio-";
}

std::string Who(const Opened& opened) {
  return opened.holder > 0 ? "process " + std::to_string(opened.holder)
                           : std::string("a running process");
}

}  // namespace

SyncResult SyncLocks(const Host& host) {
  SyncResult result;
  if (geteuid() != host.run_owner) {
    result.problems.push_back(
        std::string(kSyncToolName) + " must run as uid " +
        std::to_string(host.run_owner) + " (root), not uid " +
        std::to_string(geteuid()) + ": only root manages the lock files. "
        "Fix: run it with sudo");
    return result;
  }
  const auto group = host.group_id ? host.group_id() : std::nullopt;
  if (!group) {
    result.problems.push_back(std::string("the group ") + kGroupName +
                              " does not exist. Fix: reinstall "
                              "cuttlefish-virtuallte, which creates it");
    return result;
  }
  if (auto ok = CheckRunDir(host, *group); !ok) {
    result.problems.push_back(ok.error());
    return result;
  }
  auto locks_path = CheckLocksDir(host);
  if (!locks_path) {
    result.problems.push_back(locks_path.error());
    return result;
  }
  // One sync at a time.
  const int dir_fd =
      open(locks_path->c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dir_fd < 0 || flock(dir_fd, LOCK_EX | LOCK_NB) != 0) {
    result.problems.push_back("another " + std::string(kSyncToolName) +
                              " is running (" + *locks_path +
                              " is locked). Fix: wait for it, then run it "
                              "again");
    if (dir_fd >= 0) {
      close(dir_fd);
    }
    return result;
  }

  if (auto ok = CheckEtcDir(host); !ok) {
    result.problems.push_back(ok.error());
    close(dir_fd);
    return result;
  }
  std::vector<std::string> invalid = ValidateActivations(host);
  if (!invalid.empty()) {
    result.problems = std::move(invalid);
    result.problems.push_back(
        "no lock file was changed. Fix: correct the activation files above, "
        "then run " + std::string(kSyncToolName) + " again");
    close(dir_fd);
    return result;
  }
  std::map<int, Activation> activations;
  {
    std::vector<std::string> ignored;
    for (int instance : ActivationInstances(host, &ignored)) {
      auto loaded = LoadActivation(host, instance);
      if (!loaded || !loaded->has_value()) {
        result.problems.push_back(
            loaded ? ActivationPath(host, instance) + " disappeared during "
                     "the sync. Fix: run " + std::string(kSyncToolName) +
                     " again"
                   : loaded.error());
        continue;
      }
      activations.emplace(instance, std::move(**loaded));
    }
    if (!result.problems.empty()) {
      close(dir_fd);
      return result;
    }
  }

  LockDir dir(host, *group, *locks_path, &result);

  // What is there.
  std::set<std::string> existing;
  if (DIR* d = opendir(locks_path->c_str())) {
    while (const struct dirent* entry = readdir(d)) {
      const std::string name = entry->d_name;
      if (name == "." || name == "..") {
        continue;
      }
      if (name.rfind(kTempPrefix, 0) == 0) {
        dir.Remove(name);  // left by an interrupted sync
        continue;
      }
      if (InstanceOfLockName(name) == 0 && !IsResourceLockName(name)) {
        result.problems.push_back(
            dir.Path(name) + " is not a lock file of cuttlefish-virtuallte; "
            "it was left alone. Fix: remove it");
        continue;
      }
      existing.insert(name);
    }
    closedir(d);
  } else {
    result.problems.push_back(*locks_path + ": cannot be listed: " +
                              Errno(errno));
    close(dir_fd);
    return result;
  }

  // Instance lock files: they record the activation they were made for.
  std::set<int> instances;
  for (const auto& [instance, a] : activations) {
    instances.insert(instance);
  }
  for (const std::string& name : existing) {
    if (const int instance = InstanceOfLockName(name)) {
      instances.insert(instance);
    }
  }
  // First every instance's state: a pending change of a running instance
  // stops the whole sync, as an invalid activation does. Its new activation
  // is not applied, so the files of the other instances and the resources
  // cannot be checked against what it actually runs.
  struct Pending {
    int instance = 0;
    std::optional<std::string> want;
    std::optional<Opened> opened[2];
  };
  std::vector<Pending> pending;
  std::set<std::string> keep;  // existing files not to remove as stale
  bool refused = false;
  for (int instance : instances) {
    const auto it = activations.find(instance);
    Pending p;
    p.instance = instance;
    if (it != activations.end()) {
      p.want = it->second.sha256 + "\n";
    }
    p.opened[0] = dir.Open(InstanceLockName(instance, true));
    p.opened[1] = dir.Open(InstanceLockName(instance, false));
    bool current = true;
    for (const auto& o : p.opened) {
      current = current && (p.want ? o && o->valid && o->content == *p.want
                                   : !o.has_value());
    }
    if (current) {
      for (auto& o : p.opened) {
        LockDir::Close(o);
      }
      keep.insert(InstanceLockName(instance, true));
      keep.insert(InstanceLockName(instance, false));
      continue;
    }
    const Opened* held = nullptr;
    for (const auto& o : p.opened) {
      if (o && !o->locked) {
        held = &*o;
      }
    }
    if (held != nullptr) {
      const char* change = !p.want ? "removed"
                           : p.opened[0] || p.opened[1] ? "changed"
                                                        : "added";
      result.problems.push_back(
          "instance " + std::to_string(instance) + " runs (" + Who(*held) +
          " holds its lock): " + ActivationPath(host, instance) + " was " +
          change + " since the last sync, and cannot be applied while the "
          "instance runs. Fix: stop instance " + std::to_string(instance) +
          ", then run " + kSyncToolName + " again");
      refused = true;
    }
    pending.push_back(std::move(p));
  }
  if (refused) {
    for (auto& p : pending) {
      for (auto& o : p.opened) {
        LockDir::Close(o);
      }
    }
    result.problems.push_back("no lock file was changed. Fix: stop the "
                              "instances above, then run " +
                              std::string(kSyncToolName) + " again");
    close(dir_fd);
    return result;
  }
  // No instance with a pending change runs: apply them, each while its
  // existing instance lock files are held here.
  for (auto& p : pending) {
    const std::string names[2] = {InstanceLockName(p.instance, true),
                                  InstanceLockName(p.instance, false)};
    const std::string path = ActivationPath(host, p.instance);
    bool ok = true;
    for (const auto& name : names) {
      ok = (p.want ? dir.Write(name, *p.want) : dir.Remove(name)) && ok;
      if (p.want) {
        keep.insert(name);
      }
    }
    if (ok) {
      result.changes.push_back(
          "instance " + std::to_string(p.instance) +
          (p.want ? ": recorded " + path + " (SHA-256 " +
                        p.want->substr(0, p.want->size() - 1) + ")"
                  : std::string(": removed its lock files (no activation)")));
    }
    for (auto& o : p.opened) {
      LockDir::Close(o);
    }
  }

  // Resource lock files: present and as the sync tool makes them.
  std::set<std::string> resources;
  for (const auto& [instance, a] : activations) {
    resources.insert(MbimLockName(host, a));
    resources.insert(AudioLockName(a));
  }
  for (const std::string& name : resources) {
    keep.insert(name);
    std::optional<Opened> opened = dir.Open(name);
    if (opened && opened->valid) {
      LockDir::Close(opened);
      continue;
    }
    if (opened && !opened->locked) {
      result.problems.push_back(dir.Path(name) + " is not as " +
                                kSyncToolName + " makes it, and " +
                                Who(*opened) + " holds it. Fix: stop that "
                                "instance, then run " + kSyncToolName +
                                " again");
    } else if (dir.Write(name, "")) {
      result.changes.push_back((opened ? "replaced " : "created ") +
                               dir.Path(name));
    }
    LockDir::Close(opened);
  }

  // Lock files no activation names.
  for (const std::string& name : existing) {
    if (keep.count(name) != 0) {
      continue;
    }
    std::optional<Opened> opened = dir.Open(name);
    if (opened && !opened->locked) {
      result.changes.push_back("kept " + dir.Path(name) + ": no activation "
                               "names it, but " + Who(*opened) +
                               " holds it; run " + kSyncToolName +
                               " again once it stops");
    } else if (opened && dir.Remove(name)) {
      result.changes.push_back("removed " + dir.Path(name) +
                               ": no activation names it");
    }
    LockDir::Close(opened);
  }
  close(dir_fd);
  return result;
}

}  // namespace cuttlefish::dispatch
