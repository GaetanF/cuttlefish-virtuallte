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

#include "cli/activation_file.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>

#include "dispatch/files.h"

namespace cuttlefish::cli {
namespace {

std::string Errno(int error) { return std::strerror(error); }

tl::expected<void, std::string> SyncDir(const std::string& dir) {
  const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    const int error = errno;
    return tl::unexpected("cannot open " + dir + ": " + Errno(error));
  }
  const int synced = fsync(fd);
  const int error = errno;
  close(fd);
  if (synced != 0) {
    return tl::unexpected("cannot fsync " + dir + ": " + Errno(error));
  }
  return {};
}

}  // namespace

std::string FormatActivation(const ActivationRequest& r) {
  std::string text = "# VirtualLTE on instance " +
                     std::to_string(r.instance) +
                     ", written by cvd-virtuallte activate\n";
  text += "user=" + r.user + "\n";
  text += "mbim_device=" + r.mbim_device + "\n";
  if (!r.audio_socket.empty()) {
    text += "audio_socket=" + r.audio_socket + "\n";
  } else {
    text += "audio_device=" + r.audio_device + "\n";
  }
  text += std::string("sandbox=") + (r.sandbox ? "on" : "off") + "\n";
  text += std::string("allow_unqualified_host=") +
          (r.allow_unqualified_host ? "true" : "false") + "\n";
  return text;
}

tl::expected<void, std::string> WriteFileAtomically(const std::string& dir,
                                                    const std::string& name,
                                                    std::string_view content,
                                                    mode_t mode, uid_t uid,
                                                    gid_t gid) {
  std::string temp = dir + "/." + name + ".tmp-XXXXXX";
  const int fd = mkostemp(temp.data(), O_CLOEXEC);
  if (fd < 0) {
    const int error = errno;
    return tl::unexpected("cannot create a temporary file in " + dir + ": " +
                          Errno(error));
  }
  // `error` is errno, saved by the caller before it builds `what`.
  auto fail = [&](int error,
                  const std::string& what) -> tl::expected<void, std::string> {
    const std::string message = what + ": " + Errno(error);
    close(fd);
    unlink(temp.c_str());
    return tl::unexpected(message + "; " + dir + "/" + name +
                          " was not changed");
  };
  if (fchown(fd, uid, gid) != 0) {
    const int error = errno;
    return fail(error, "cannot give " + temp + " to " + std::to_string(uid) + ":" +
                std::to_string(gid));
  }
  if (fchmod(fd, mode) != 0) {
    const int error = errno;
    return fail(error, "cannot set the mode of " + temp);
  }
  size_t done = 0;
  while (done < content.size()) {
    const ssize_t n = write(fd, content.data() + done, content.size() - done);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int error = errno;
      return fail(error, "cannot write " + temp);
    }
    done += static_cast<size_t>(n);
  }
  if (fsync(fd) != 0) {
    const int error = errno;
    return fail(error, "cannot fsync " + temp);
  }
  if (close(fd) != 0) {
    const int error = errno;
    const std::string message = "cannot close " + temp + ": " + Errno(error);
    unlink(temp.c_str());
    return tl::unexpected(message + "; " + dir + "/" + name +
                          " was not changed");
  }
  const std::string target = dir + "/" + name;
  if (rename(temp.c_str(), target.c_str()) != 0) {
    const int error = errno;
    const std::string message =
        "cannot rename " + temp + " to " + target + ": " + Errno(error);
    unlink(temp.c_str());
    return tl::unexpected(message + "; " + target + " was not changed");
  }
  return SyncDir(dir);
}

tl::expected<void, std::string> RemoveFileDurably(const std::string& dir,
                                                  const std::string& name) {
  const std::string path = dir + "/" + name;
  if (unlink(path.c_str()) != 0 && errno != ENOENT) {
    const int error = errno;
    return tl::unexpected("cannot remove " + path + ": " + Errno(error));
  }
  return SyncDir(dir);
}

tl::expected<std::optional<std::string>, std::string> ReadIfExists(
    const std::string& path) {
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) {
    const int error = errno;
    if (error == ENOENT) {
      return std::optional<std::string>();
    }
    return tl::unexpected("cannot stat " + path + ": " + Errno(error));
  }
  auto text = dispatch::ReadSmallFile(path, 64 * 1024);
  if (!text) {
    return tl::unexpected(path + ": " + text.error());
  }
  return std::optional<std::string>(*text);
}

}  // namespace cuttlefish::cli
