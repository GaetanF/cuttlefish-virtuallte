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

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <charconv>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "dispatch/files.h"
#include "dispatch/locks.h"

namespace cuttlefish::dispatch {
namespace {

std::string Errno(int error) { return std::strerror(error); }

constexpr char kRuntimeFix[] =
    ". Fix: correct the cause (space or permissions in the runtime "
    "directory), then start the instance again";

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
    const int errnum = errno;
    *error = "cannot create " + temp + ": " + Errno(errnum) + kRuntimeFix;
    return false;
  }
  if ((group != static_cast<gid_t>(-1) &&
       chown(temp.c_str(), static_cast<uid_t>(-1), group) != 0) ||
      chmod(temp.c_str(), mode) != 0) {
    const int saved = errno;
    rmdir(temp.c_str());
    *error = "cannot set the group or mode of " + temp + ": " + Errno(saved) +
             kRuntimeFix;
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
    *error = "cannot create " + path + ": " + Errno(saved) + kRuntimeFix;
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
    const int errnum = errno;
    return tl::unexpected(host.run_dir + ": " + Errno(errnum) + fix);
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
      ". Fix: stop the instance, have root (or the directory's owner) "
      "remove it, and start the instance again as its activation's user";
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) {
    const int errnum = errno;
    return tl::unexpected(path + ": " + Errno(errnum));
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

// One pass, depth first: every directory is opened and listed once, its
// files and links unlinked as they are read, and the directory removed once
// it is listed. Linear in the tree's entries; at most budget.depth
// directories open at once.
tl::expected<void, std::string> RemoveTreeAt(int dir_fd, const std::string& name,
                                             const std::string& path,
                                             const RemoveBudget& budget) {
  struct stat st {};
  if (fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
    const int errnum = errno;
    if (errnum == ENOENT) {
      return {};
    }
    return tl::unexpected("cannot stat " + path + ": " + Errno(errnum));
  }
  if (!S_ISDIR(st.st_mode)) {
    if (unlinkat(dir_fd, name.c_str(), 0) != 0 && errno != ENOENT) {
      const int errnum = errno;
      return tl::unexpected("cannot remove " + path + ": " + Errno(errnum));
    }
    return {};
  }
  struct Frame {
    DIR* dir;
    std::string name;  // in the parent frame's directory (or dir_fd)
    std::string path;
  };
  std::vector<Frame> stack;
  struct Closer {
    std::vector<Frame>* stack;
    ~Closer() {
      for (Frame& f : *stack) closedir(f.dir);
    }
  } closer{&stack};
  auto open_dir = [&](int parent, const std::string& entry,
                      const std::string& entry_path)
      -> tl::expected<void, std::string> {
    const int fd = openat(parent, entry.c_str(),
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      const int errnum = errno;
      return tl::unexpected("cannot open " + entry_path + ": " +
                            Errno(errnum));
    }
    DIR* dir = fdopendir(fd);
    if (dir == nullptr) {
      const int errnum = errno;
      close(fd);
      return tl::unexpected("cannot list " + entry_path + ": " +
                            Errno(errnum));
    }
    stack.push_back({dir, entry, entry_path});
    return {};
  };
  if (auto opened = open_dir(dir_fd, name, path); !opened) {
    return opened;
  }
  const auto deadline = std::chrono::steady_clock::now() + budget.time;
  const std::string over =
      " was not removed: it holds more than the sync removes at once (" +
      std::to_string(budget.entries) + " entries, " +
      std::to_string(budget.depth) + " levels, " +
      std::to_string(budget.time.count()) + " ms)";
  size_t entries = 0;
  while (!stack.empty()) {
    Frame& top = stack.back();
    errno = 0;
    const struct dirent* entry = readdir(top.dir);
    if (entry != nullptr) {
      const std::string entry_name = entry->d_name;
      if (entry_name == "." || entry_name == "..") {
        continue;
      }
      if (++entries > budget.entries ||
          std::chrono::steady_clock::now() > deadline) {
        return tl::unexpected(path + over);
      }
      const std::string entry_path = top.path + "/" + entry_name;
      const int fd = dirfd(top.dir);
      struct stat est {};
      if (fstatat(fd, entry_name.c_str(), &est, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) continue;
        const int errnum = errno;
        return tl::unexpected("cannot stat " + entry_path + ": " +
                              Errno(errnum));
      }
      if (!S_ISDIR(est.st_mode)) {
        if (unlinkat(fd, entry_name.c_str(), 0) != 0 && errno != ENOENT) {
          const int errnum = errno;
          return tl::unexpected("cannot remove " + entry_path + ": " +
                                Errno(errnum));
        }
        continue;
      }
      if (stack.size() >= budget.depth) {
        return tl::unexpected(path + over);
      }
      if (auto opened = open_dir(fd, entry_name, entry_path); !opened) {
        return opened;
      }
      continue;
    }
    if (const int list_error = errno; list_error != 0) {
      return tl::unexpected("cannot list " + top.path + ": " +
                            Errno(list_error));
    }
    // Listed and emptied: remove it from its parent.
    Frame done = std::move(top);
    stack.pop_back();
    closedir(done.dir);
    const int parent = stack.empty() ? dir_fd : dirfd(stack.back().dir);
    if (unlinkat(parent, done.name.c_str(), AT_REMOVEDIR) != 0 &&
        errno != ENOENT) {
      const int errnum = errno;
      return tl::unexpected("cannot remove " + done.path + ": " +
                            Errno(errnum));
    }
  }
  return {};
}

tl::expected<void, std::string> CheckStateSocketDir(const std::string& dir) {
  const std::string what = "the call state socket's directory " + dir;
  char resolved[PATH_MAX];
  if (realpath(dir.c_str(), resolved) == nullptr) {
    const int errnum = errno;
    return tl::unexpected(what + ": " + Errno(errnum));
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

tl::expected<void, std::string> RecordActivation(const Host& host,
                                                 const std::string& instance_dir,
                                                 const std::string& locks_dir,
                                                 bool modem,
                                                 const Activation& a) {
  const char* self = modem ? "modem" : "webrtc";
  const char* other = modem ? "webrtc" : "modem";
  const std::string other_record = instance_dir + "/activation." + other;
  if (auto text = ReadSmallFile(other_record, 256)) {
    // "<sha256> <pid>\n"
    const size_t space = text->find(' ');
    const std::string sha = text->substr(0, space);
    long pid = 0;
    if (space != std::string::npos) {
      const char* p = text->data() + space + 1;
      std::from_chars(p, text->data() + text->size(), pid);
    }
    struct stat st {};
    const std::string other_lock =
        locks_dir + "/" + InstanceLockName(a.instance, !modem);
    if (pid > 0 && sha != a.sha256 && stat(other_lock.c_str(), &st) == 0) {
      const auto holder = LockHolder(host, st.st_dev, st.st_ino);
      if (holder && *holder == pid) {
        return tl::unexpected(
            "the " + std::string(other) + " of instance " +
            std::to_string(a.instance) + " (process " + std::to_string(pid) +
            ") runs with another version of " + a.path + " (SHA-256 " + sha +
            ") than this one (" + a.sha256 + "): the file changed while the "
            "instance ran. Fix: stop the instance, run " + kSyncToolName +
            " as root, and start it again; change activation files only "
            "while their instance is stopped");
      }
    }
  }
  const std::string record = instance_dir + "/activation." + self;
  const std::string temp =
      record + ".tmp." + std::to_string(static_cast<long>(getpid()));
  unlink(temp.c_str());
  const int fd = open(temp.c_str(),
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                      0600);
  if (fd < 0) {
    const int errnum = errno;
    return tl::unexpected("cannot create " + temp + ": " + Errno(errnum) +
                          kRuntimeFix);
  }
  const std::string content =
      a.sha256 + " " + std::to_string(static_cast<long>(getpid())) + "\n";
  const bool written = write(fd, content.data(), content.size()) ==
                       static_cast<ssize_t>(content.size());
  const int write_error = errno;
  close(fd);
  if (!written || rename(temp.c_str(), record.c_str()) != 0) {
    const int error = written ? errno : write_error;
    unlink(temp.c_str());
    return tl::unexpected("cannot write " + record + ": " + Errno(error) +
                          kRuntimeFix);
  }
  return {};
}

}  // namespace cuttlefish::dispatch
