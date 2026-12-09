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
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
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
// The one-sync-at-a-time lock, in the root-only lock directory: mode 0600,
// so no user can open it, let alone hold it. A dispatcher finding a lock
// file held by its holder knows a sync holds it, and waits.
constexpr const char* kExclusiveName = kSyncMutexName;

std::string Errno(int error) { return std::strerror(error); }

std::string Again() {
  return std::string(", then run ") + kSyncToolName + " again";
}

// A lock file as found, opened and try-locked.
struct Opened {
  int fd = -1;
  bool valid = false;    // IsLockFile
  bool regular = true;   // a regular file (else: replaced, never locked)
  bool locked = false;   // this process holds it now
  long holder = 0;      // when held by another: its pid, if known
  std::string content;
};

// nullopt: absent.
using Found = std::optional<Opened>;

class Sync {
 public:
  Sync(const Host& host, gid_t group, std::string locks, SyncResult* result)
      : host_(host), group_(group), locks_(std::move(locks)), r_(result) {}

  ~Sync() {
    for (auto& [name, found] : found_) {
      if (found && found->fd >= 0) {
        close(found->fd);
      }
    }
  }

  std::string Path(const std::string& name) const {
    return locks_ + "/" + name;
  }

  // Records a problem; the first one sets the status.
  bool Fail(SyncStatus status, const std::string& problem) {
    if (r_->problems.empty()) {
      r_->status = status;
    }
    r_->problems.push_back(problem);
    return false;
  }

  // Opens and try-locks `name`, once; the result is kept until the end.
  // Only "absent" (ENOENT) and "not a lock file" (a link: ELOOP; a socket:
  // ENXIO; anything but a regular file) are conclusions. Any other failure
  // (no descriptor left, no memory, a refusal) says nothing about whether a
  // running instance holds the file: it fails the sync.
  bool Open(const std::string& name) {
    if (found_.count(name) != 0) {
      return true;
    }
    const std::string path = Path(name);
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NOCTTY |
                                          O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
      const int error = errno;
      if (error == ENOENT) {
        found_[name] = std::nullopt;
        return true;
      }
      if (error == ELOOP || error == ENXIO) {
        // No dispatcher can open it either (O_NOFOLLOW), so none holds it.
        Opened opened;
        opened.regular = false;
        opened.locked = true;
        found_[name] = opened;
        return true;
      }
      return Fail(SyncStatus::kSystemError,
                  path + " cannot be opened: " + Errno(error) +
                      "; whether an instance holds it is unknown, so nothing "
                      "was changed. Fix: correct the cause" + Again());
    }
    Opened opened;
    opened.fd = fd;
    found_[name] = opened;
    Opened& o = *found_[name];
    struct stat st {};
    if (fstat(fd, &st) != 0) {
      const int errnum = errno;
      return Fail(SyncStatus::kSystemError,
                  "cannot stat " + path + ": " + Errno(errnum) +
                      ". Fix: correct the cause" + Again());
    }
    if (S_ISDIR(st.st_mode)) {
      return Fail(SyncStatus::kSystemError, DirectoryProblem(name));
    }
    o.valid = IsLockFile(host_, group_, st);
    if (!S_ISREG(st.st_mode)) {
      // No dispatcher takes it (it requires a regular file), so none holds
      // it; renaming a lock file over it works.
      o.regular = false;
      o.locked = true;
    } else if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
      o.locked = true;
    } else if (errno == EWOULDBLOCK) {
      const auto pid = LockHolder(host_, st.st_dev, st.st_ino);
      o.holder = pid && *pid > 0 ? *pid : 0;
    } else {
      const int errnum = errno;
      return Fail(SyncStatus::kSystemError,
                  "cannot lock " + path + ": " + Errno(errnum) +
                      ". Fix: correct the cause" + Again());
    }
    if (o.valid) {
      char buffer[128];
      const ssize_t n = pread(fd, buffer, sizeof(buffer), 0);
      if (n < 0) {
        const int errnum = errno;
        return Fail(SyncStatus::kSystemError,
                    "cannot read " + path + ": " + Errno(errnum) +
                        ". Fix: correct the cause" + Again());
      }
      o.content.assign(buffer, static_cast<size_t>(n));
    }
    return true;
  }

  const Found& Get(const std::string& name) const { return found_.at(name); }

  std::string DirectoryProblem(const std::string& name) const {
    return Path(name) + " is a directory, which " + kSyncToolName +
           " cannot replace or remove; nothing was changed. Fix: remove it "
           "(rm -r)" + Again();
  }

  // Why a change failed midway: what was already changed, and a hint when
  // the descriptors ran out.
  std::string Midway(int error) const {
    std::string text;
    if (error == EMFILE || error == ENFILE) {
      text = " (no file descriptor left: raise the open-file limit)";
    }
    if (changed_ == 0) {
      return text + "; nothing was changed";
    }
    return text + "; " + std::to_string(changed_) +
           " file(s) in the lock directory were already changed, and a "
           "dispatcher refuses an instance whose lock files do not match";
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
      const int errnum = errno;
      return Fail(SyncStatus::kSystemError,
                  "cannot create " + temp + ": " + Errno(errnum) +
                      Midway(errnum) + ". Fix: correct the cause" + Again());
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
      return Fail(SyncStatus::kSystemError,
                  "cannot write the lock file " + Path(name) + ": " +
                      Errno(saved) + Midway(saved) +
                      ". Fix: correct the cause" + Again());
    }
    ++changed_;
    return true;
  }

  bool Remove(const std::string& name) {
    if (unlink(Path(name).c_str()) != 0) {
      const int errnum = errno;
      if (errnum == ENOENT) {
        return true;
      }
      return Fail(SyncStatus::kSystemError,
                  "cannot remove " + Path(name) + ": " + Errno(errnum) +
                      Midway(errnum) + ". Fix: correct the cause" + Again());
    }
    ++changed_;
    return true;
  }

 private:
  const Host& host_;
  gid_t group_;
  std::string locks_;
  SyncResult* r_;
  std::map<std::string, Found> found_;
  int changed_ = 0;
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

// Takes the exclusive lock, waiting up to options.wait_seconds: its
// descriptor, or -1 with the problem recorded.
int TakeExclusive(const Host& host, const std::string& locks,
                  const SyncOptions& options, Sync* sync) {
  const std::string path = locks + "/" + kExclusiveName;
  const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW |
                                        O_CLOEXEC | O_NOCTTY | O_NONBLOCK,
                      0600);
  if (fd < 0) {
    const int errnum = errno;
    sync->Fail(SyncStatus::kSystemError,
               "cannot open " + path + ": " + Errno(errnum) +
                   ". Fix: correct the cause" + Again());
    return -1;
  }
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_uid != host.run_owner || fchmod(fd, 0600) != 0) {
    close(fd);
    sync->Fail(SyncStatus::kSystemError,
               path + " is not a regular file of uid " +
                   std::to_string(host.run_owner) + ". Fix: remove it" +
                   Again());
    return -1;
  }
  struct timespec start {};
  clock_gettime(CLOCK_MONOTONIC, &start);
  const auto elapsed_ms = [&start] {
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start.tv_sec) * 1000L +
           (now.tv_nsec - start.tv_nsec) / 1000000L;
  };
  while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int error = errno;
    if (error != EWOULDBLOCK) {
      close(fd);
      sync->Fail(SyncStatus::kSystemError,
                 "cannot lock " + path + ": " + Errno(error) +
                     ". Fix: correct the cause" + Again());
      return -1;
    }
    if (elapsed_ms() >= options.wait_seconds * 1000L) {
      const auto pid = LockHolder(host, st.st_dev, st.st_ino);
      close(fd);
      sync->Fail(SyncStatus::kBusy,
                 "another " + std::string(kSyncToolName) +
                     (pid && *pid > 0
                          ? " (process " + std::to_string(*pid) + ")"
                          : std::string()) +
                     " has been running for " +
                     std::to_string(options.wait_seconds) +
                     " s; nothing was changed. Fix: wait for it to finish" +
                     Again());
      return -1;
    }
    const struct timespec pause = {0, 100 * 1000 * 1000};
    nanosleep(&pause, nullptr);
  }
  return fd;
}

// An instance's runtime directory left by its previous user (user=
// changed): theirs, mode 0700 in a sticky directory, so the new user could
// never start the instance. Removed, without following any link, when no
// instance lock is held; reported and kept while the instance runs. A user
// whose uid cannot be looked up is left alone. Runs before any lock file
// changes; a failure is a warning on that instance only (its dispatchers
// keep refusing until it is fixed), never a sync stopped midway. The
// removals share a budget (RemoveBudget, kStaleRemovalTime in all): a tree
// its former owner made too large or keeps growing is left in place, with
// a warning, and the sync goes on.
constexpr std::chrono::milliseconds kStaleRemovalTime{10000};

void RemoveStaleInstanceDirs(const Host& host,
                             const std::map<int, Activation>& activations,
                             Sync& sync, SyncResult* result) {
  if (!host.user_id) {
    return;
  }
  const int run_fd = open(host.run_dir.c_str(),
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (run_fd < 0) {
    const int errnum = errno;
    result->warnings.push_back(
        "cannot open " + host.run_dir + ": " + Errno(errnum) +
        ", so no instance's runtime directory was checked. Fix: correct the "
        "cause" + Again());
    return;
  }
  struct Closer {
    int fd;
    ~Closer() { close(fd); }
  } closer{run_fd};
  const auto deadline = std::chrono::steady_clock::now() + kStaleRemovalTime;
  for (const auto& [instance, a] : activations) {
    const auto uid = host.user_id(a.user);
    if (!uid) {
      continue;
    }
    const std::string name = "instance-" + std::to_string(instance);
    const std::string path = host.run_dir + "/" + name;
    struct stat st {};
    if (fstatat(run_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
      const int errnum = errno;
      if (errnum == ENOENT) {
        continue;
      }
      result->warnings.push_back(
          "cannot stat " + path + ": " + Errno(errnum) + "; instance " +
          std::to_string(instance) + " may not start. Fix: correct the "
          "cause" + Again());
      continue;
    }
    if (S_ISDIR(st.st_mode) && st.st_uid == *uid) {
      continue;
    }
    const std::string owner =
        "uid " + std::to_string(st.st_uid) +
        (host.user_name && host.user_name(st.st_uid)
             ? " (" + *host.user_name(st.st_uid) + ")"
             : std::string());
    const Opened* held = nullptr;
    for (bool modem : {true, false}) {
      const Found& f = sync.Get(InstanceLockName(instance, modem));
      if (f && !f->locked) {
        held = &*f;
      }
    }
    if (held != nullptr) {
      result->warnings.push_back(
          path + " belongs to " + owner + ", not to " + a.user +
          ", but instance " + std::to_string(instance) + " runs (" +
          Who(*held) + " holds its lock): it was left in place. Fix: stop "
          "instance " + std::to_string(instance) + Again());
      continue;
    }
    RemoveBudget budget;
    budget.time = std::max(
        std::chrono::milliseconds(0),
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()));
    if (budget.time.count() == 0) {
      result->warnings.push_back(
          path + " belongs to " + owner + ", not to " + a.user +
          ", and was not removed: this sync's time for former users' "
          "directories went to other instances' (above). Instance " +
          std::to_string(instance) + " cannot start until it is. Fix: run "
          "cvd-virtuallte sync again, or remove it (as root)");
      continue;
    }
    if (auto removed = RemoveTreeAt(run_fd, name, path, budget); !removed) {
      result->warnings.push_back(
          path + " belongs to " + owner + ", not to " + a.user +
          ", and could not be removed (" + removed.error() + "): instance " +
          std::to_string(instance) + " cannot start until it is. Fix: "
          "remove it (as root)" + Again());
      continue;
    }
    result->changes.push_back("removed " + path + ": it belonged to " +
                              owner + ", not to the activation's user " +
                              a.user);
  }
}

}  // namespace

SyncResult SyncLocks(const Host& host, const SyncOptions& options) {
  SyncResult result;
  auto fail = [&result](SyncStatus status, const std::string& problem) {
    result.status = status;
    result.problems.push_back(problem);
    return result;
  };
  if (geteuid() != host.run_owner) {
    return fail(SyncStatus::kNotRoot,
                std::string(kSyncToolName) + " must run as uid " +
                    std::to_string(host.run_owner) + " (root), not uid " +
                    std::to_string(geteuid()) +
                    ": only root manages the lock files. Fix: run it with "
                    "sudo");
  }
  const auto group = host.group_id ? host.group_id() : std::nullopt;
  if (!group) {
    return fail(SyncStatus::kSystemError,
                std::string("the group ") + kGroupName +
                    " does not exist. Fix: reinstall cuttlefish-virtuallte, "
                    "which creates it");
  }
  if (auto ok = CheckRunDir(host, *group); !ok) {
    return fail(SyncStatus::kSystemError, ok.error());
  }
  auto locks = CheckLocksDir(host);
  if (!locks) {
    return fail(SyncStatus::kSystemError, locks.error());
  }
  if (auto ok = CheckEtcDir(host); !ok) {
    return fail(SyncStatus::kSystemError, ok.error());
  }

  Sync sync(host, *group, *locks, &result);
  const int exclusive = TakeExclusive(host, *locks, options, &sync);
  if (exclusive < 0) {
    return result;
  }
  struct Closer {
    int fd;
    ~Closer() { close(fd); }
  } closer{exclusive};

  // Every activation, read once: what is recorded is what was validated.
  // A file or directory that could not be read is the system's failure
  // (status 3), reported first; the rest are invalid activations.
  std::map<int, Activation> activations;
  std::vector<std::string> unreadable;
  const std::vector<std::string> invalid =
      ValidateActivations(host, &activations, &unreadable);
  for (const std::string& problem : unreadable) {
    sync.Fail(SyncStatus::kSystemError, problem);
  }
  for (const std::string& problem : invalid) {
    sync.Fail(SyncStatus::kInvalid, problem);
  }
  if (!unreadable.empty() || !invalid.empty()) {
    sync.Fail(SyncStatus::kInvalid,
              std::string("no lock file was changed. Fix: ") +
                  (unreadable.empty() ? "correct the activation files above"
                                      : "correct the causes above") +
                  Again());
    return result;
  }

  // What is there.
  std::set<std::string> existing;
  std::vector<std::string> leftovers;
  DIR* d = opendir(locks->c_str());
  if (d == nullptr) {
    const int errnum = errno;
    sync.Fail(SyncStatus::kSystemError,
              *locks + " cannot be listed: " + Errno(errnum) +
                  ". Fix: correct the cause" + Again());
    return result;
  }
  std::vector<std::string> directories;
  int stat_error = 0;
  std::string stat_failed;
  while (const struct dirent* entry = ReadDir(host, d)) {
    const std::string name = entry->d_name;
    if (name == "." || name == ".." || name == kExclusiveName) {
      continue;
    }
    const bool ours = name.rfind(kTempPrefix, 0) == 0 ||
                      InstanceOfLockName(name) != 0 ||
                      IsResourceLockName(name);
    struct stat st {};
    if (ours &&
        fstatat(dirfd(d), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
      if (errno != ENOENT && stat_error == 0) {
        stat_error = errno;
        stat_failed = name;
      }
      continue;
    }
    if (ours && S_ISDIR(st.st_mode)) {
      directories.push_back(name);
      continue;
    }
    if (name.rfind(kTempPrefix, 0) == 0) {
      leftovers.push_back(name);  // left by an interrupted sync
    } else if (InstanceOfLockName(name) == 0 && !IsResourceLockName(name)) {
      result.warnings.push_back(sync.Path(name) +
                                " is not a lock file of cuttlefish-virtuallte; "
                                "it was left alone. Fix: remove it");
    } else {
      existing.insert(name);
    }
  }
  const int list_error = errno;
  closedir(d);
  if (list_error != 0) {
    sync.Fail(SyncStatus::kSystemError,
              *locks + " cannot be listed: " + Errno(list_error) +
                  "; nothing was changed. Fix: correct the cause" + Again());
    return result;
  }
  if (stat_error != 0) {
    sync.Fail(SyncStatus::kSystemError,
              "cannot stat " + sync.Path(stat_failed) + ": " +
                  Errno(stat_error) +
                  "; nothing was changed. Fix: correct the cause" + Again());
    return result;
  }
  for (const std::string& name : directories) {
    sync.Fail(SyncStatus::kSystemError, sync.DirectoryProblem(name));
  }
  if (!directories.empty()) {
    return result;
  }

  // Everything concerned is opened and try-locked before anything changes.
  std::set<int> instances;
  for (const auto& [instance, a] : activations) {
    instances.insert(instance);
  }
  for (const std::string& name : existing) {
    if (const int instance = InstanceOfLockName(name)) {
      instances.insert(instance);
    }
  }
  std::set<std::string> resources;
  for (const auto& [instance, a] : activations) {
    resources.insert(MbimLockName(host, a));
    resources.insert(AudioLockName(a));
  }
  for (int instance : instances) {
    for (bool modem : {true, false}) {
      if (!sync.Open(InstanceLockName(instance, modem))) {
        return result;
      }
    }
  }
  for (const std::string& name : resources) {
    if (!sync.Open(name)) {
      return result;
    }
  }
  for (const std::string& name : existing) {
    if (!sync.Open(name)) {
      return result;
    }
  }

  // Decide. A running instance whose activation changed, or a held lock
  // file that is not as it must be, blocks everything: the running
  // instance's new activation is not applied, so the others could not be
  // checked against what it actually uses.
  struct Pending {
    int instance;
    std::optional<std::string> want;
  };
  std::vector<Pending> pending;
  for (int instance : instances) {
    const auto it = activations.find(instance);
    const std::optional<std::string> want =
        it == activations.end() ? std::nullopt
                                : std::optional(it->second.sha256 + "\n");
    const Found& modem = sync.Get(InstanceLockName(instance, true));
    const Found& webrtc = sync.Get(InstanceLockName(instance, false));
    bool current = true;
    for (const Found* f : {&modem, &webrtc}) {
      current = current && (want ? *f && (*f)->valid && (*f)->content == *want
                                 : !f->has_value());
    }
    if (current) {
      continue;
    }
    const Opened* held = nullptr;
    for (const Found* f : {&modem, &webrtc}) {
      if (*f && !(*f)->locked) {
        held = &**f;
      }
    }
    if (held != nullptr) {
      const char* change = !want ? "removed"
                           : modem || webrtc ? "changed"
                                             : "added";
      sync.Fail(SyncStatus::kBlocked,
                "instance " + std::to_string(instance) + " runs (" +
                    Who(*held) + " holds its lock): " +
                    ActivationPath(host, instance) + " was " + change +
                    " since the last sync, and cannot be applied while the "
                    "instance runs. Fix: stop instance " +
                    std::to_string(instance) + Again());
    }
    pending.push_back({instance, want});
  }
  for (const std::string& name : resources) {
    const Found& f = sync.Get(name);
    if (f && !f->valid && !f->locked) {
      sync.Fail(SyncStatus::kBlocked,
                sync.Path(name) + " is not as " + kSyncToolName +
                    " makes it, and " + Who(*f) +
                    " holds it. Fix: stop that instance" + Again());
    }
  }
  if (!result.problems.empty()) {
    sync.Fail(SyncStatus::kBlocked,
              "no lock file was changed. Fix: stop the instances above" +
                  Again());
    return result;
  }

  // Apply. First the runtime directories of former users: a failure there
  // concerns one instance and changes no lock file.
  RemoveStaleInstanceDirs(host, activations, sync, &result);
  for (const std::string& name : leftovers) {
    if (!sync.Remove(name)) {
      return result;
    }
  }
  for (const Pending& p : pending) {
    const std::string path = ActivationPath(host, p.instance);
    for (bool modem : {true, false}) {
      const std::string name = InstanceLockName(p.instance, modem);
      if (!(p.want ? sync.Write(name, *p.want) : sync.Remove(name))) {
        return result;
      }
    }
    result.changes.push_back(
        "instance " + std::to_string(p.instance) +
        (p.want ? ": recorded " + path + " (SHA-256 " +
                      p.want->substr(0, p.want->size() - 1) + ")"
                : std::string(": removed its lock files (no activation)")));
  }
  for (const std::string& name : resources) {
    const Found& f = sync.Get(name);
    if (f && f->valid) {
      continue;
    }
    if (!sync.Write(name, "")) {
      return result;
    }
    result.changes.push_back(
        !f ? "created " + sync.Path(name)
           : "replaced " + sync.Path(name) +
                 (f->regular ? std::string()
                             : std::string(", which was not a regular file")));
  }
  for (const std::string& name : existing) {
    if (resources.count(name) != 0 || InstanceOfLockName(name) != 0) {
      continue;  // instance lock files are handled above
    }
    const Found& f = sync.Get(name);
    if (f && !f->locked) {
      result.changes.push_back("kept " + sync.Path(name) +
                               ": no activation names it, but " + Who(*f) +
                               " holds it; run " + kSyncToolName +
                               " again once it stops");
    } else if (f) {
      if (!sync.Remove(name)) {
        return result;
      }
      result.changes.push_back("removed " + sync.Path(name) +
                               ": no activation names it");
    }
  }
  return result;
}

}  // namespace cuttlefish::dispatch
