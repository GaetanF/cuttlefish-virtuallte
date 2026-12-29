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

#include "dispatch/locks.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <string>
#include <string_view>

#include "dispatch/alsa.h"
#include "dispatch/files.h"
#include "dispatch/runtime.h"
#include "dispatch/sha256.h"

namespace cuttlefish::dispatch {
namespace {

constexpr size_t kMaxKeyLength = 160;
// Attempts at a lock file the sync tool keeps replacing.
constexpr int kLockAttempts = 8;
// How long a held lock is tried again in all, from the first time it is found
// held (the sync tool holds each briefly), and how often.
constexpr std::chrono::milliseconds kSyncWait{2000};
constexpr std::chrono::milliseconds kSyncPoll{50};
// An instance lock holds a SHA-256 in hex and a newline.
constexpr size_t kMaxLockContent = 128;

std::string Errno(int error) { return std::strerror(error); }

std::string SyncFix() {
  return std::string("run ") + kSyncToolName + " as root";
}

// Whether process `pid` is running a sync: it also holds the sync's mutex,
// which only root can open.
bool IsSync(const Host& host, const std::string& locks_dir, long pid) {
  struct stat st {};
  if (lstat((locks_dir + "/" + kSyncMutexName).c_str(), &st) != 0 ||
      !S_ISREG(st.st_mode) || st.st_uid != host.run_owner) {
    return false;
  }
  const auto holder = LockHolder(host, st.st_dev, st.st_ino);
  return holder && *holder == pid;
}

}  // namespace

std::string LockKey(std::string_view value) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  for (char c : value) {
    const auto u = static_cast<unsigned char>(c);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '.' || c == '-') {
      out += c;
    } else {
      out += '_';
      out += kHex[u >> 4];
      out += kHex[u & 0xf];
    }
  }
  if (out.size() > kMaxKeyLength) {
    // "_s" is no escape ("_" is always followed by two hex digits), so no
    // value written out has this form.
    return "_sha256-" + Sha256Hex(value);
  }
  return out;
}

std::string InstanceLockName(int instance, bool modem) {
  return "instance-" + std::to_string(instance) +
         (modem ? ".modem" : ".webrtc");
}

std::string MbimLockName(const Host& host, const Activation& a) {
  const std::string prefix = host.dev_dir + "/";
  std::string_view value = a.mbim_device;
  if (value.substr(0, prefix.size()) == prefix) {
    value.remove_prefix(prefix.size());
  }
  return "mbim-" + LockKey(value);
}

std::string AudioLockName(const Activation& a) {
  if (a.transport == AudioTransport::kSocket) {
    return "audio-socket-" + LockKey(a.audio);
  }
  // ParseActivation has accepted the name.
  auto name = ParseAlsaName(a.audio);
  return "audio-alsa-" + LockKey(name ? name->card : a.audio);
}

tl::expected<std::string, std::string> CheckLocksDir(const Host& host) {
  const std::string path = host.run_dir + "/locks";
  const std::string fix =
      ". Fix: the cuttlefish-virtuallte package creates it at boot "
      "(tmpfiles.d) as uid " + std::to_string(host.run_owner) + ", gid " +
      std::to_string(host.root_gid) + ", mode 0755; run systemd-tmpfiles "
      "--create, or reinstall the package";
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) {
    const int errnum = errno;
    return tl::unexpected("the lock directory " + path + ": " +
                          Errno(errnum) + fix);
  }
  if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
    return tl::unexpected("the lock directory " + path +
                          " is not a directory (or is a symbolic link)" + fix);
  }
  if (st.st_uid != host.run_owner || st.st_gid != host.root_gid ||
      (st.st_mode & 07777) != kLocksDirMode) {
    return tl::unexpected(
        "the lock directory " + path + " has owner uid " +
        std::to_string(st.st_uid) + ", gid " + std::to_string(st.st_gid) +
        ", mode " + ModeString(st.st_mode) + "; expected uid " +
        std::to_string(host.run_owner) + ", gid " +
        std::to_string(host.root_gid) + ", mode 0755: only root may create "
        "or remove lock files" + fix);
  }
  return path;
}

bool IsLockFile(const Host& host, gid_t group, const struct stat& st) {
  return S_ISREG(st.st_mode) && st.st_nlink == 1 &&
         st.st_uid == host.run_owner && st.st_gid == group &&
         (st.st_mode & 07777) == kLockFileMode;
}

std::optional<long> LockHolder(const Host& host, dev_t dev, ino_t ino) {
  auto text = ReadSmallFile(host.proc_locks, 16 * 1024 * 1024);
  if (!text) {
    return -1;
  }
  // "<n>: FLOCK  ADVISORY  WRITE <pid> <major>:<minor>:<inode> 0 EOF", the
  // device numbers in hex; "<n>: -> FLOCK ..." lines are waiters.
  std::string_view rest = *text;
  while (!rest.empty()) {
    const size_t end = rest.find('\n');
    std::string_view line = rest.substr(0, end);
    rest = end == std::string_view::npos ? std::string_view()
                                         : rest.substr(end + 1);
    std::string_view fields[6];
    size_t count = 0;
    while (count < 6) {
      const size_t start = line.find_first_not_of(' ');
      if (start == std::string_view::npos) {
        break;
      }
      line.remove_prefix(start);
      const size_t stop = line.find(' ');
      fields[count++] = line.substr(0, stop);
      line = stop == std::string_view::npos ? std::string_view()
                                            : line.substr(stop);
    }
    if (count < 6 || fields[1] != "FLOCK") {
      continue;
    }
    const std::string_view id = fields[5];
    const size_t c1 = id.find(':');
    const size_t c2 = id.find(':', c1 == std::string_view::npos ? 0 : c1 + 1);
    if (c1 == std::string_view::npos || c2 == std::string_view::npos) {
      continue;
    }
    unsigned long maj = 0;
    unsigned long min = 0;
    unsigned long long inode = 0;
    long pid = 0;
    const char* p = id.data();
    if (std::from_chars(p, p + c1, maj, 16).ec != std::errc() ||
        std::from_chars(p + c1 + 1, p + c2, min, 16).ec != std::errc() ||
        std::from_chars(p + c2 + 1, p + id.size(), inode).ec != std::errc() ||
        std::from_chars(fields[4].data(), fields[4].data() + fields[4].size(),
                        pid)
                .ec != std::errc()) {
      continue;
    }
    if (maj == major(dev) && min == minor(dev) && inode == ino) {
      return pid > 0 ? pid : 0;
    }
  }
  return std::nullopt;
}

tl::expected<HeldLock, std::string> AcquireLock(const Host& host,
                                                gid_t group,
                                                const std::string& locks_dir,
                                                const std::string& name,
                                                const std::string& what,
                                                const std::string& activation) {
  const std::string path = locks_dir + "/" + name;
  using Clock = std::chrono::steady_clock;
  std::optional<Clock::time_point> deadline;
  // The holder found by the last try, when it was not a sync.
  std::optional<long> last_holder;
  for (int attempt = 0; attempt < kLockAttempts; ++attempt) {
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NOCTTY);
    if (fd < 0) {
      const int error = errno;
      if (error == ENOENT) {
        return tl::unexpected(
            "the lock file " + path + " for " + what + " does not exist: " +
            activation + " has not been synced since it was written. Fix: " +
            SyncFix() + ", which creates the lock files of every "
            "activation");
      }
      return tl::unexpected("cannot open the lock file " + path + " for " +
                            what + ": " + Errno(error) + ". Fix: " +
                            SyncFix() + ", which recreates it; the user "
                            "must be in the group " + kGroupName);
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || !IsLockFile(host, group, st)) {
      close(fd);
      return tl::unexpected(
          "the lock file " + path + " for " + what + " is not a regular "
          "file of uid " + std::to_string(host.run_owner) + ", gid " +
          std::to_string(group) + ", mode 0640 with one link. Fix: " +
          SyncFix() + ", which recreates it");
    }
    const int locked = flock(fd, LOCK_EX | LOCK_NB);
    const int lock_error = errno;
    struct stat now {};
    const bool same = lstat(path.c_str(), &now) == 0 &&
                      now.st_dev == st.st_dev && now.st_ino == st.st_ino;
    if (!same) {
      // The sync tool replaced or removed it meanwhile: the lock taken, if
      // any, protects nothing.
      close(fd);
      continue;
    }
    if (locked != 0) {
      close(fd);
      if (lock_error == EWOULDBLOCK) {
        if (!deadline) {
          deadline = Clock::now() + kSyncWait;
        }
        const auto pid = LockHolder(host, st.st_dev, st.st_ino);
        const bool sync = pid && *pid > 0 && IsSync(host, locks_dir, *pid);
        // Reading host.proc_locks takes a while (tens of milliseconds for
        // /proc/locks), and the lock may be released meanwhile: then no
        // holder is listed, or a sync that ended no longer holds its mutex.
        // So only a holder found twice in a row, not a sync, is another
        // user at once; anything else is tried again until the deadline.
        // Only the flock above ever takes the lock.
        const bool confirmed = !sync && pid && pid == last_holder;
        const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(
            *deadline - Clock::now());
        if (!confirmed && left.count() > 0) {
          last_holder = sync ? std::nullopt : pid;
          const auto pause_ns =
              std::min<std::chrono::nanoseconds>(left, kSyncPoll).count();
          const struct timespec pause = {0, static_cast<long>(pause_ns)};
          nanosleep(&pause, nullptr);
          --attempt;
          continue;
        }
        if (sync) {
          return tl::unexpected(
              "the lock " + path + " for " + what + " has been held by a " +
              kSyncToolName + " run (process " + std::to_string(*pid) +
              ") for " + std::to_string(kSyncWait.count() / 1000) +
              " s. Fix: wait "
              "for it to finish, then start the instance again");
        }
        return tl::unexpected(
            what + " is already in use" +
            (pid && *pid > 0 ? " by process " + std::to_string(*pid)
                             : std::string()) +
            " (lock " + path + ", " + activation + "). Fix: stop the "
            "instance that uses it, or give this instance its own in its "
            "activation file, then " + SyncFix());
      }
      return tl::unexpected("cannot lock " + path + " for " + what + ": " +
                            Errno(lock_error) + ". Fix: " + SyncFix() +
                            ", which recreates it");
    }
    HeldLock held;
    held.fd = fd;
    char buffer[kMaxLockContent];
    const ssize_t n = pread(fd, buffer, sizeof(buffer), 0);
    if (n > 0) {
      held.content.assign(buffer, static_cast<size_t>(n));
    }
    return held;
  }
  return tl::unexpected("the lock file " + path + " for " + what +
                        " was replaced " + std::to_string(kLockAttempts) +
                        " times while it was being taken. Fix: wait for " +
                        kSyncToolName + " to finish, then start the "
                        "instance again");
}

}  // namespace cuttlefish::dispatch
