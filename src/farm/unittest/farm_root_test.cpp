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

// cuttlefish-virtuallte-farm refuses root, whatever it is asked: run as root
// (ctest label "root", the second pass of scripts/test.sh), against the
// release build and the test build.

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "dispatch/unittest/test_util.h"

namespace cuttlefish::farm {
namespace {

using dispatch::testing::MakeDir;
using dispatch::testing::TempDir;

struct Ran {
  int status = -1;
  std::string out;
  std::string err;
};

Ran RunAs(uid_t uid, const std::vector<std::string>& argv,
          const std::vector<std::string>& env) {
  int out[2], err[2];
  if (pipe2(out, O_CLOEXEC) != 0 || pipe2(err, O_CLOEXEC) != 0) {
    return {};
  }
  const pid_t pid = fork();
  if (pid == 0) {
    dup2(out[1], 1);
    dup2(err[1], 2);
    if (uid != 0 && (setresgid(uid, uid, uid) != 0 ||
                     setresuid(uid, uid, uid) != 0)) {
      _exit(100);
    }
    std::vector<char*> args, envp;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    for (const auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);
    execve(args[0], args.data(), envp.data());
    _exit(127);
  }
  close(out[1]);
  close(err[1]);
  Ran ran;
  auto drain = [](int fd, std::string& to) {
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) to.append(buf, n);
    close(fd);
  };
  drain(out[0], ran.out);
  drain(err[0], ran.err);
  int status = 0;
  waitpid(pid, &status, 0);
  ran.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return ran;
}

TEST(FarmRootTest, RefusesRoot) {
  if (geteuid() != 0) {
    GTEST_FAIL() << "farm_root_test must run as root (scripts/test.sh runs "
                    "it in a second, root container pass)";
  }
  TempDir dir;
  MakeDir(dir.path() + "/package/bin", 0755);
  const std::vector<std::string> env = {
      "PATH=/usr/bin:/bin", "HOME=" + dir.path() + "/home",
      "XDG_DATA_HOME=" + dir.path() + "/data",
      "CFVL_TEST_BASE_VERSION=1.57.15"};
  for (const char* tool : {CFVL_FARM_TOOL, CFVL_TEST_FARM_TOOL}) {
    for (const std::vector<std::string>& args :
         std::vector<std::vector<std::string>>{
             {"create", "--host-package", dir.path() + "/package"},
             {"verify", dir.path() + "/package"},
             {"gc"},
             {"farms-dir"},
             {"detect-native", "1"},
             {}}) {
      std::vector<std::string> argv = {tool};
      argv.insert(argv.end(), args.begin(), args.end());
      const Ran ran = RunAs(0, argv, env);
      EXPECT_EQ(ran.status, 1) << tool << " " << ran.err;
      EXPECT_EQ(ran.err.find("cuttlefish-virtuallte-farm: ERROR: refusing to "
                             "run as root"),
                0u)
          << ran.err;
      EXPECT_EQ(ran.out, "");
    }
  }
  EXPECT_FALSE(std::filesystem::exists(dir.path() + "/data"));
  EXPECT_FALSE(std::filesystem::exists(dir.path() + "/home"));
}

TEST(FarmRootTest, RunsForAnotherUser) {
  // The same command as an ordinary user is not refused for its uid.
  if (geteuid() != 0) {
    GTEST_FAIL() << "farm_root_test must run as root";
  }
  const Ran ran = RunAs(65534, {CFVL_FARM_TOOL, "farms-dir"},
                        {"HOME=/nonexistent/home"});
  EXPECT_EQ(ran.status, 0) << ran.err;
  EXPECT_EQ(ran.out,
            "/nonexistent/home/.local/share/cuttlefish-virtuallte/farms\n");
}

}  // namespace
}  // namespace cuttlefish::farm
