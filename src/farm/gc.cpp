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

#include "farm/gc.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "farm/generator.h"

namespace cuttlefish::farm {
namespace {

std::string Errno(const std::string& what) {
  return what + ": " + std::strerror(errno);
}

// The names in the directory `fd` (which stays open), sorted.
tl::expected<std::vector<std::string>, std::string> ListDirFd(
    int fd, const std::string& what) {
  const int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (dup_fd < 0) {
    return tl::unexpected(Errno(what));
  }
  DIR* d = fdopendir(dup_fd);
  if (d == nullptr) {
    const std::string error = Errno(what);
    close(dup_fd);
    return tl::unexpected(error);
  }
  std::vector<std::string> names;
  while (true) {
    errno = 0;
    const struct dirent* e = readdir(d);
    if (e == nullptr) {
      if (errno != 0) {
        const std::string error = Errno(what);
        closedir(d);
        return tl::unexpected(error);
      }
      break;
    }
    const std::string name = e->d_name;
    if (name != "." && name != "..") {
      names.push_back(name);
    }
  }
  closedir(d);
  std::sort(names.begin(), names.end());
  return names;
}

tl::expected<void, std::string> RemoveTreeOn(int parent_fd,
                                             const std::string& name,
                                             dev_t dev, int depth) {
  if (depth > 256) {
    return tl::unexpected(name + ": nested too deep");
  }
  struct stat st {};
  if (fstatat(parent_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
    return tl::unexpected(Errno(name));
  }
  if (st.st_uid != geteuid()) {
    return tl::unexpected(name + " is not this user's: left alone");
  }
  if (!S_ISDIR(st.st_mode)) {
    // A link is removed as a link: its target is never touched.
    if (unlinkat(parent_fd, name.c_str(), 0) != 0) {
      return tl::unexpected(Errno(name));
    }
    return {};
  }
  if (st.st_dev != dev) {
    return tl::unexpected(name + " is on another file system (a mount "
                          "point): left alone");
  }
  const int fd = openat(parent_fd, name.c_str(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return tl::unexpected(Errno(name));
  }
  struct stat opened {};
  if (fstat(fd, &opened) != 0 || opened.st_ino != st.st_ino ||
      opened.st_dev != st.st_dev) {
    close(fd);
    return tl::unexpected(name + " changed while being removed");
  }
  // A farm's directories are read-only; they are this user's.
  if ((st.st_mode & 0700) != 0700 && fchmod(fd, 0700) != 0) {
    const std::string error = Errno(name);
    close(fd);
    return tl::unexpected(error);
  }
  auto names = ListDirFd(fd, name);
  if (!names) {
    close(fd);
    return tl::unexpected(names.error());
  }
  for (const std::string& child : *names) {
    if (auto ok = RemoveTreeOn(fd, child, dev, depth + 1); !ok) {
      close(fd);
      return tl::unexpected(name + "/" + ok.error());
    }
  }
  close(fd);
  if (unlinkat(parent_fd, name.c_str(), AT_REMOVEDIR) != 0) {
    return tl::unexpected(Errno(name));
  }
  return {};
}

}  // namespace

tl::expected<std::set<std::string>, std::string> GroupHostPaths(
    const FarmHost& host) {
  std::set<std::string> paths;
  for (const std::string& cvd_dir : host.cvd_dirs) {
    const std::string user_dir = cvd_dir + "/" + std::to_string(getuid());
    DIR* d = opendir(user_dir.c_str());
    if (d == nullptr) {
      if (errno == ENOENT) {
        continue;
      }
      return tl::unexpected("cannot list the cvd groups: " +
                            Errno(user_dir));
    }
    std::vector<std::string> names;
    while (true) {
      errno = 0;
      const struct dirent* e = readdir(d);
      if (e == nullptr) {
        if (errno != 0) {
          const std::string error = Errno(user_dir);
          closedir(d);
          return tl::unexpected("cannot list the cvd groups: " + error);
        }
        break;
      }
      const std::string name = e->d_name;
      if (name != "." && name != "..") {
        names.push_back(name);
      }
    }
    closedir(d);
    for (const std::string& name : names) {
      const std::string link =
          user_dir + "/" + name + "/artifacts/host_tools";
      struct stat st {};
      if (lstat(link.c_str(), &st) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
          continue;  // not a group directory
        }
        return tl::unexpected("cannot read a cvd group: " + Errno(link));
      }
      char resolved[PATH_MAX];
      if (realpath(link.c_str(), resolved) == nullptr) {
        if (errno == ENOENT) {
          continue;  // its host tools are gone
        }
        return tl::unexpected("cannot read a cvd group: " + Errno(link));
      }
      paths.insert(resolved);
    }
  }
  return paths;
}

tl::expected<int, std::string> LockFarmExclusive(int farms_fd,
                                                 const std::string& name) {
  const int farm = openat(farms_fd, name.c_str(),
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (farm < 0) {
    return tl::unexpected(Errno(name));
  }
  const int cfvl = openat(farm, ".cfvl",
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  close(farm);
  if (cfvl < 0) {
    if (errno == ENOENT) {
      return -1;
    }
    return tl::unexpected(Errno(name + "/.cfvl"));
  }
  const int fd = openat(cfvl, "inuse", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  close(cfvl);
  if (fd < 0) {
    if (errno == ENOENT) {
      return -1;
    }
    return tl::unexpected(Errno(name + "/" + dispatch::kFarmInUsePath));
  }
  while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    if (errno == EINTR) {
      continue;
    }
    const int error_number = errno;
    const bool busy = error_number == EWOULDBLOCK;
    std::string error = Errno(name + "/" + dispatch::kFarmInUsePath);
    // NFS emulates flock with POSIX locks: an exclusive one needs a file
    // open for writing, which the read-only in-use file never is. Whether
    // a program holds the farm cannot be told there, so it is kept.
    if (error_number == EBADF) {
      error += " (its file system cannot lock it exclusively, as NFS: "
               "farms there are never removed)";
    }
    close(fd);
    return tl::unexpected(busy ? std::string("a running program holds it")
                               : error);
  }
  return fd;
}

tl::expected<void, std::string> RemoveTree(int parent_fd,
                                           const std::string& name) {
  struct stat parent {};
  if (fstat(parent_fd, &parent) != 0) {
    return tl::unexpected(Errno(name));
  }
  return RemoveTreeOn(parent_fd, name, parent.st_dev, 0);
}

tl::expected<GcReport, std::string> CollectGarbage(
    const FarmHost& host, const std::string& farms_dir) {
  GcReport report;
  struct stat st {};
  if (lstat(farms_dir.c_str(), &st) != 0 && errno == ENOENT) {
    return report;
  }
  auto farms = PrepareFarmsDir(farms_dir, /*create=*/false);
  if (!farms) {
    return tl::unexpected(farms.error());
  }
  const int farms_fd =
      open(farms->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (farms_fd < 0) {
    return tl::unexpected(Errno(*farms));
  }
  struct Closer {
    int fd;
    ~Closer() { close(fd); }
  } farms_closer{farms_fd};

  const int lock = openat(farms_fd, kFarmsLockName,
                          O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (lock < 0) {
    return tl::unexpected(Errno(*farms + "/" + kFarmsLockName));
  }
  Closer lock_closer{lock};
  while (flock(lock, LOCK_EX | LOCK_NB) != 0) {
    if (errno == EINTR) {
      continue;
    }
    if (errno == EWOULDBLOCK) {
      report.busy = true;
      return report;
    }
    return tl::unexpected(Errno(*farms + "/" + kFarmsLockName));
  }

  auto groups = GroupHostPaths(host);
  if (!groups) {
    return tl::unexpected(groups.error() + ". Nothing was removed");
  }
  auto names = ListDirFd(farms_fd, *farms);
  if (!names) {
    return tl::unexpected(names.error());
  }
  std::random_device rd;
  for (const std::string& name : *names) {
    if (name == kFarmsLockName) {
      continue;
    }
    if (fstatat(farms_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
      report.kept.emplace_back(name, Errno("lstat"));
      continue;
    }
    const bool leftover = name.rfind(".tmp-", 0) == 0 ||
                          name.rfind(".trash-", 0) == 0 ||
                          name.rfind(".probe-", 0) == 0;
    if (leftover) {
      // An interrupted creation or removal: no creation runs now (the lock).
      if (auto ok = RemoveTree(farms_fd, name); !ok) {
        report.kept.emplace_back(name, ok.error());
      } else {
        report.removed.push_back(name);
      }
      continue;
    }
    if (!IsFingerprintName(name)) {
      report.kept.emplace_back(name, "not a farm");
      continue;
    }
    if (!S_ISDIR(st.st_mode)) {
      report.kept.emplace_back(name, "not a directory");
      continue;
    }
    if (groups->count(*farms + "/" + name) != 0) {
      report.kept.emplace_back(name, "a cvd group uses it");
      continue;
    }
    auto held = LockFarmExclusive(farms_fd, name);
    if (!held) {
      report.kept.emplace_back(name, held.error());
      continue;
    }
    // Out of the farm's name first: a dispatcher that has not opened the
    // in-use file yet no longer finds the farm.
    const std::string trash = ".trash-" + name + "-" +
                              std::to_string(getpid()) + "-" +
                              std::to_string(rd());
    if (renameat(farms_fd, name.c_str(), farms_fd, trash.c_str()) != 0) {
      report.kept.emplace_back(name, Errno("rename"));
      if (*held >= 0) {
        close(*held);
      }
      continue;
    }
    auto removed = RemoveTree(farms_fd, trash);
    if (*held >= 0) {
      close(*held);
    }
    if (!removed) {
      report.kept.emplace_back(trash, removed.error());
    } else {
      report.removed.push_back(name);
    }
  }
  return report;
}

}  // namespace cuttlefish::farm
