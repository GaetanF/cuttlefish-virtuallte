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

#include "dispatch/runtime.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <string_view>

namespace cuttlefish::dispatch {
namespace {

std::string Errno(int error) { return std::strerror(error); }

// Creates `path` as a directory with exactly `mode` and `group` (-1: the
// default), atomically: a temporary directory is set up, then renamed into
// place unless something already is there. Returns false with errno EEXIST
// when `path` exists.
bool CreateDirAtomically(const std::string& path, mode_t mode, gid_t group,
                         std::string* error) {
  const std::string temp =
      path + ".tmp." + std::to_string(static_cast<long>(getpid()));
  rmdir(temp.c_str());  // left over by a dispatcher of the same pid
  if (mkdir(temp.c_str(), 0700) != 0) {
    *error = "cannot create " + temp + ": " + Errno(errno);
    return false;
  }
  if ((group != static_cast<gid_t>(-1) &&
       chown(temp.c_str(), static_cast<uid_t>(-1), group) != 0) ||
      chmod(temp.c_str(), mode) != 0) {
    const int saved = errno;
    rmdir(temp.c_str());
    *error = "cannot set the group or mode of " + temp + ": " + Errno(saved);
    return false;
  }
  if (renameat2(AT_FDCWD, temp.c_str(), AT_FDCWD, path.c_str(),
                RENAME_NOREPLACE) != 0) {
    const int saved = errno;
    rmdir(temp.c_str());
    if (saved == EEXIST) {
      errno = EEXIST;
      return false;
    }
    *error = "cannot create " + path + ": " + Errno(saved);
    return false;
  }
  return true;
}

bool IsSharedDir(const std::string& dir) {
  for (const char* shared :
       {"/", "/tmp", "/run", "/var/run", "/var/tmp", "/dev/shm"}) {
    if (dir == shared) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::string ModeString(mode_t mode) {
  char buf[8];
  snprintf(buf, sizeof(buf), "%04o", static_cast<unsigned>(mode & 07777));
  return buf;
}

tl::expected<void, std::string> CheckRunDir(const Host& host, gid_t group) {
  const std::string fix = ". Fix: the cuttlefish-virtuallte package creates " +
                          host.run_dir + " at boot (tmpfiles.d) as uid " +
                          std::to_string(host.run_owner) + ", group " +
                          kGroupName + ", mode 1770; run systemd-tmpfiles "
                          "--create, or reinstall the package";
  struct stat st {};
  if (lstat(host.run_dir.c_str(), &st) != 0) {
    return tl::unexpected(host.run_dir + ": " + Errno(errno) + fix);
  }
  if (S_ISLNK(st.st_mode)) {
    return tl::unexpected(host.run_dir + ": is a symbolic link" + fix);
  }
  if (!S_ISDIR(st.st_mode)) {
    return tl::unexpected(host.run_dir + ": is not a directory" + fix);
  }
  if (st.st_uid != host.run_owner || st.st_gid != group ||
      (st.st_mode & 07777) != 01770) {
    return tl::unexpected(host.run_dir + ": has owner uid " +
                          std::to_string(st.st_uid) + ", gid " +
                          std::to_string(st.st_gid) + ", mode " +
                          ModeString(st.st_mode) + "; expected uid " +
                          std::to_string(host.run_owner) + ", gid " +
                          std::to_string(group) + ", mode 1770" + fix);
  }
  return {};
}

tl::expected<std::string, std::string> EnsureInstanceDir(const Host& host,
                                                         int instance) {
  const std::string path =
      host.run_dir + "/instance-" + std::to_string(instance);
  std::string error;
  if (!CreateDirAtomically(path, 0700, static_cast<gid_t>(-1), &error) &&
      errno != EEXIST) {
    return tl::unexpected(error);
  }
  const std::string fix =
      ". Fix: stop whatever uses it, remove it, and start the instance "
      "again as its activation's user";
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) {
    return tl::unexpected(path + ": " + Errno(errno));
  }
  if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
    return tl::unexpected(path + ": is not a directory" + fix);
  }
  if (st.st_uid != geteuid() || (st.st_mode & 07777) != 0700) {
    return tl::unexpected(path + ": has owner uid " +
                          std::to_string(st.st_uid) + ", mode " +
                          ModeString(st.st_mode) + "; expected uid " +
                          std::to_string(geteuid()) +
                          " (this user), mode 0700" + fix);
  }
  return path;
}

tl::expected<void, std::string> CheckStateSocketDir(const std::string& dir) {
  const std::string what = "the call state socket's directory " + dir;
  char resolved[PATH_MAX];
  if (realpath(dir.c_str(), resolved) == nullptr) {
    return tl::unexpected(what + ": " + Errno(errno));
  }
  if (dir != resolved) {
    return tl::unexpected(what + " is not canonical (it resolves to " +
                          std::string(resolved) +
                          "): no component may be a symbolic link");
  }
  if (dir.rfind("/proc/", 0) == 0 || dir.rfind("/sys/", 0) == 0 ||
      dir.rfind("/dev/", 0) == 0 || IsSharedDir(dir)) {
    return tl::unexpected(what +
                          " is a shared directory, or under /proc, /sys or "
                          "/dev");
  }
  struct stat st {};
  if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != geteuid() || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
    return tl::unexpected(what + " must be a directory owned by uid " +
                          std::to_string(geteuid()) +
                          " and writable by nobody else");
  }
  // Whoever owns a directory above it could rename its components between
  // the frontend's check and its bind.
  for (size_t slash = dir.find('/', 1); slash != std::string::npos;
       slash = dir.find('/', slash + 1)) {
    const std::string ancestor = dir.substr(0, slash);
    if (stat(ancestor.c_str(), &st) != 0 ||
        (st.st_uid != 0 && st.st_uid != geteuid())) {
      return tl::unexpected(what + ": the directory " + ancestor +
                            " above it must be owned by root or uid " +
                            std::to_string(geteuid()));
    }
  }
  if (stat("/", &st) != 0 || st.st_uid != 0) {
    return tl::unexpected(what + ": / must be owned by root");
  }
  return {};
}

tl::expected<std::string, std::string> EnsureLocksDir(const Host& host,
                                                      gid_t group) {
  const std::string path = host.run_dir + "/locks";
  std::string error;
  if (!CreateDirAtomically(path, 01770, group, &error) && errno != EEXIST) {
    return tl::unexpected(error);
  }
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) {
    return tl::unexpected(path + ": " + Errno(errno));
  }
  if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode) || st.st_gid != group ||
      (st.st_mode & 07777) != 01770) {
    return tl::unexpected(
        path + ": must be a directory of group " + kGroupName + " (gid " +
        std::to_string(group) + ") with mode 1770, not a symbolic link (it " +
        "has gid " + std::to_string(st.st_gid) + ", mode " +
        ModeString(st.st_mode) + "). Fix: chgrp " + kGroupName +
        " and chmod 1770 it, or remove it when no instance runs");
  }
  return path;
}

tl::expected<int, std::string> AcquireLock(const std::string& locks_dir,
                                           const std::string& name,
                                           const std::string& what,
                                           gid_t group) {
  const std::string path = locks_dir + "/" + name;
  int fd = -1;
  // An existing lock file is opened without O_CREAT: with
  // fs.protected_regular, O_CREAT on another user's file in a sticky
  // directory can be refused even though the file exists.
  for (int attempt = 0; attempt < 8 && fd < 0; ++attempt) {
    fd = open(path.c_str(), O_RDWR | O_NOFOLLOW | O_NOCTTY);
    if (fd >= 0 || errno != ENOENT) {
      break;
    }
    fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_NOCTTY,
              0660);
    if (fd >= 0) {
      if (fchown(fd, static_cast<uid_t>(-1), group) != 0 ||
          fchmod(fd, 0660) != 0) {
        const int saved = errno;
        close(fd);
        unlink(path.c_str());
        return tl::unexpected("cannot set the group and mode of the lock " +
                              path + ": " + Errno(saved));
      }
      break;
    }
    if (errno != EEXIST) {
      break;
    }
  }
  if (fd < 0) {
    return tl::unexpected("cannot open the lock " + path + " for " + what +
                          ": " + Errno(errno) +
                          ". Fix: lock files must be regular files of group " +
                          kGroupName + " with mode 0660");
  }
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(fd);
    return tl::unexpected("the lock " + path + " is not a regular file");
  }
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int saved = errno;
    std::string holder;
    if (saved == EWOULDBLOCK) {
      char buf[32] = {};
      const ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
      std::string_view text(buf, n > 0 ? static_cast<size_t>(n) : 0);
      while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) {
        text.remove_suffix(1);
      }
      if (!text.empty() &&
          text.find_first_not_of("0123456789") == std::string_view::npos) {
        holder = " by process " + std::string(text);
      }
    }
    close(fd);
    if (saved == EWOULDBLOCK) {
      return tl::unexpected(what + " is already in use" + holder +
                            " (lock " + path +
                            "). Fix: stop the instance that uses it, or give "
                            "this instance its own in its activation file");
    }
    return tl::unexpected("cannot lock " + path + ": " + Errno(saved));
  }
  const std::string pid = std::to_string(static_cast<long>(getpid())) + "\n";
  if (ftruncate(fd, 0) != 0 ||
      pwrite(fd, pid.data(), pid.size(), 0) !=
          static_cast<ssize_t>(pid.size())) {
    const int saved = errno;
    close(fd);
    return tl::unexpected("cannot write to the lock " + path + ": " +
                          Errno(saved));
  }
  return fd;
}

}  // namespace cuttlefish::dispatch
