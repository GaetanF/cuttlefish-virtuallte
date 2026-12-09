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

#include "farm/farm_host.h"

#include <fcntl.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>

namespace cuttlefish::farm {
namespace {

// dpkg-query's answer for cuttlefish-base: "<status> <version>".
tl::expected<std::string, std::string> DpkgBaseVersion() {
  int out[2];
  if (pipe2(out, O_CLOEXEC) != 0) {
    return tl::unexpected(std::string("pipe: ") + std::strerror(errno));
  }
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, out[1], 1);
  posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
  char arg0[] = "dpkg-query";
  char arg1[] = "-W";
  char arg2[] = "-f=${db:Status-Status} ${Version}";
  char arg3[] = "cuttlefish-base";
  char* argv[] = {arg0, arg1, arg2, arg3, nullptr};
  char env0[] = "PATH=/usr/bin:/bin";
  char env1[] = "LC_ALL=C";
  char* envp[] = {env0, env1, nullptr};
  pid_t pid = -1;
  const int spawned = posix_spawn(&pid, "/usr/bin/dpkg-query", &actions,
                                  nullptr, argv, envp);
  posix_spawn_file_actions_destroy(&actions);
  close(out[1]);
  if (spawned != 0) {
    close(out[0]);
    return tl::unexpected(std::string("cannot run /usr/bin/dpkg-query: ") +
                          std::strerror(spawned));
  }
  std::string text;
  char buf[256];
  ssize_t n;
  while ((n = read(out[0], buf, sizeof(buf))) != 0) {
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0) {
      break;
    }
    text.append(buf, static_cast<size_t>(n));
  }
  close(out[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  constexpr char kInstalled[] = "installed ";
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
      text.rfind(kInstalled, 0) != 0 ||
      text.size() == sizeof(kInstalled) - 1) {
    return tl::unexpected(
        "cuttlefish-base is not installed (dpkg-query: \"" + text +
        "\"). Fix: install cuttlefish-base from the Cuttlefish APT "
        "repository");
  }
  return text.substr(sizeof(kInstalled) - 1);
}

}  // namespace

FarmHost ReleaseFarmHost() {
  FarmHost host;
  host.base_version = DpkgBaseVersion;
  return host;
}

tl::expected<std::string, std::string> FarmsDirFromEnvironment() {
  std::string base;
  const char* xdg = std::getenv("XDG_DATA_HOME");
  if (xdg != nullptr && xdg[0] == '/') {
    base = xdg;
  } else {
    const char* home = std::getenv("HOME");
    std::string home_dir;
    if (home != nullptr && home[0] == '/') {
      home_dir = home;
    } else if (const struct passwd* pw = getpwuid(getuid());
               pw != nullptr && pw->pw_dir != nullptr &&
               pw->pw_dir[0] == '/') {
      home_dir = pw->pw_dir;
    } else {
      return tl::unexpected(std::string(
          "no data directory: neither XDG_DATA_HOME nor HOME is an absolute "
          "path, and the user has no home directory. Fix: set HOME"));
    }
    base = home_dir + "/.local/share";
  }
  while (base.size() > 1 && base.back() == '/') {
    base.pop_back();
  }
  return base + "/cuttlefish-virtuallte/farms";
}

}  // namespace cuttlefish::farm
