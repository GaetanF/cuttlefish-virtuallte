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

// The management CLI with root's real owners, run as root in the second
// pass of scripts/test.sh: the release build refuses every user command as
// root and changes nothing; the test build writes an activation as root,
// root:root 0644, and syncs root-owned lock files; dropped to another uid,
// it refuses the administrator's commands.

#include <fcntl.h>
#include <grp.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "dispatch/unittest/test_util.h"

namespace {

namespace fs = std::filesystem;
using cuttlefish::dispatch::testing::MakeDir;
using cuttlefish::dispatch::testing::ReadFile;
using cuttlefish::dispatch::testing::Symlink;
using cuttlefish::dispatch::testing::TempDir;

constexpr gid_t kGroup = 4242;
constexpr uid_t kNobody = 65534;

struct Ran {
  int status = -1;
  std::string out;
  std::string err;
};

// Runs argv with env, as `uid` when given (and its gid).
Ran RunAs(const std::vector<std::string>& argv,
          const std::vector<std::string>& env, const std::string& tmp,
          std::optional<uid_t> uid = std::nullopt) {
  const std::string out = tmp + "/ran.out";
  const std::string err = tmp + "/ran.err";
  const pid_t pid = fork();
  if (pid == 0) {
    const int o = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    const int e = open(err.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    dup2(o, 1);
    dup2(e, 2);
    if (uid) {
      if (setgroups(0, nullptr) != 0 || setgid(*uid) != 0 ||
          setuid(*uid) != 0) {
        _exit(126);
      }
    }
    std::vector<char*> a;
    for (const std::string& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    std::vector<char*> v;
    for (const std::string& s : env) v.push_back(const_cast<char*>(s.c_str()));
    v.push_back(nullptr);
    execve(a[0], a.data(), v.data());
    _exit(127);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  Ran ran;
  ran.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  ran.out = ReadFile(out);
  ran.err = ReadFile(err);
  return ran;
}

class CliRootTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (geteuid() != 0) {
      GTEST_SKIP() << "needs root (second pass of scripts/test.sh)";
    }
    root_ = fs::canonical(dir_.path()).string();
    chmod(root_.c_str(), 0755);
    MakeDir(Etc(), 0755);
    MakeDir(root_ + "/run", 0755);
    MakeDir(Run(), 01770);
    ASSERT_EQ(chown(Run().c_str(), 0, kGroup), 0);
    MakeDir(Run() + "/locks", 0755);
    MakeDir(root_ + "/proc", 0755);
    MakeDir(root_ + "/home", 0755);
    Symlink("/dev/null", root_ + "/dev/cuttlefish-virtuallte/deadbeef0001");
    MakeDir(root_ + "/prefix/compat", 0755);
    std::ofstream(root_ + "/prefix/compat/manifest.json")
        << ReadFile(CFVL_COMPAT_MANIFEST);
  }

  std::string Etc() { return root_ + "/etc/cuttlefish-virtuallte"; }
  std::string Run() { return root_ + "/run/cuttlefish-virtuallte"; }

  std::vector<std::string> TestEnv() {
    return {"PATH=/usr/bin:/bin",
            "HOME=" + root_ + "/home",
            "CFVL_TEST_CVD=/nonexistent/cvd",
            "CFVL_TEST_ETC_DIR=" + Etc(),
            "CFVL_TEST_RUN_DIR=" + Run(),
            "CFVL_TEST_PREFIX=" + root_ + "/prefix",
            "CFVL_TEST_DEV_DIR=" + root_ + "/dev",
            "CFVL_TEST_PROC_DIR=" + root_ + "/proc",
            "CFVL_TEST_GROUP_GID=" + std::to_string(kGroup),
            "CFVL_TEST_USER_NAME=alice",
            "CFVL_TEST_CVD_DIRS=" + root_ + "/cvd",
            "CFVL_TEST_BASE_VERSION=1.57.15"};
  }

  TempDir dir_;
  std::string root_;
};

TEST_F(CliRootTest, ReleaseBuildRefusesUserCommandsAsRoot) {
  for (const std::vector<std::string>& args :
       std::vector<std::vector<std::string>>{
           {"create", "3", "--host-tools=" + root_, "--product-path=/tmp"},
           {"start", "3"},
           {"stop", "3"},
           {"restart", "3"},
           {"powerwash", "3"},
           {"remove", "3"},
           {"status"},
           {"gc"}}) {
    std::vector<std::string> argv = {CFVL_CLI_TOOL};
    argv.insert(argv.end(), args.begin(), args.end());
    const Ran ran = RunAs(argv, {"PATH=/usr/bin:/bin", "HOME=" + root_ +
                                 "/home"},
                          root_);
    EXPECT_EQ(ran.status, 5) << args[0] << ": " << ran.err;
    EXPECT_NE(ran.err.find("refusing to run " + args[0] + " as root"),
              std::string::npos)
        << ran.err;
  }
  // Nothing was made: no farms directory in root's home.
  EXPECT_TRUE(fs::is_empty(root_ + "/home"));
}

TEST_F(CliRootTest, TestBuildActivatesWithRootsOwners) {
  const Ran ran = RunAs({CFVL_TEST_CLI_TOOL, "activate", "3", "--user=alice",
                         "--mbim-device=" + root_ +
                             "/dev/cuttlefish-virtuallte/deadbeef0001",
                         "--audio-device=hw:CARD=VirtualLTE,DEV=0"},
                        TestEnv(), root_);
  ASSERT_EQ(ran.status, 0) << ran.err;
  struct stat st {};
  ASSERT_EQ(lstat((Etc() + "/instance-3.conf").c_str(), &st), 0);
  EXPECT_EQ(st.st_uid, 0u);
  EXPECT_EQ(st.st_gid, 0u);
  EXPECT_EQ(st.st_mode & 07777, 0644u);
  for (const char* lock : {"instance-3.modem", "instance-3.webrtc"}) {
    ASSERT_EQ(lstat((Run() + "/locks/" + lock).c_str(), &st), 0) << lock;
    EXPECT_EQ(st.st_uid, 0u);
    EXPECT_EQ(st.st_gid, kGroup);
    EXPECT_EQ(st.st_mode & 07777, 0640u);
  }
  // Root may not run the user's commands, in the test build either.
  const Ran status = RunAs({CFVL_TEST_CLI_TOOL, "status"}, TestEnv(), root_);
  EXPECT_EQ(status.status, 5) << status.err;
}

TEST_F(CliRootTest, RootNeverOpensCvdsInstanceLock) {
  const std::string dir = root_ + "/cvd/lock";
  MakeDir(root_ + "/cvd", 0777);
  MakeDir(dir, 0777);
  const std::string lock = dir + "/local-instance-3.lock";
  const std::vector<std::string> activate = {
      CFVL_TEST_CLI_TOOL, "activate", "3", "--user=alice",
      "--mbim-device=" + root_ + "/dev/cuttlefish-virtuallte/deadbeef0001",
      "--audio-device=hw:CARD=VirtualLTE,DEV=0"};
  struct Case {
    std::string what;
    std::string says;
  };
  for (const Case& c :
       std::vector<Case>{{"link", "symbolic link"},
                         {"fifo", "not a regular file"},
                         {"root-only", "Permission denied"}}) {
    fs::remove_all(lock);
    if (c.what == "link") {
      Symlink("/dev/zero", lock);
    } else if (c.what == "fifo") {
      ASSERT_EQ(mkfifo(lock.c_str(), 0666), 0);
    } else {
      // Root could read it; the unprivileged reader cannot, which shows
      // root never opened it.
      const int fd = open(lock.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
      ASSERT_GE(fd, 0);
      ASSERT_EQ(write(fd, "I", 1), 1);
      close(fd);
    }
    const Ran ran = RunAs(activate, TestEnv(), root_);
    EXPECT_EQ(ran.status, 0) << c.what << ": " << ran.err;
    EXPECT_NE(ran.out.find("was not read (" ), std::string::npos)
        << c.what << ": " << ran.out;
    EXPECT_NE(ran.out.find(c.says), std::string::npos)
        << c.what << ": " << ran.out;
  }
  // A plain lock file nobody may read is read as nobody: in use, a note.
  fs::remove_all(lock);
  const int fd = open(lock.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(write(fd, "I", 1), 1);
  close(fd);
  const Ran ran = RunAs(activate, TestEnv(), root_);
  EXPECT_EQ(ran.status, 0) << ran.err;
  EXPECT_NE(ran.out.find("belongs to a cvd group"), std::string::npos)
      << ran.out;
}

TEST_F(CliRootTest, AnotherUserMayNotAdminister) {
  for (const std::vector<std::string>& args :
       std::vector<std::vector<std::string>>{
           {"sync"}, {"check"}, {"deactivate", "3"},
           {"activate", "3", "--user=alice",
            "--mbim-device=" + root_ +
                "/dev/cuttlefish-virtuallte/deadbeef0001",
            "--audio-device=hw:CARD=Card0"}}) {
    std::vector<std::string> argv = {CFVL_TEST_CLI_TOOL};
    argv.insert(argv.end(), args.begin(), args.end());
    const Ran ran = RunAs(argv, TestEnv(), root_, kNobody);
    EXPECT_EQ(ran.status, 5) << args[0] << ": " << ran.err;
    EXPECT_NE(ran.err.find("as a user"), std::string::npos) << ran.err;
  }
  EXPECT_TRUE(fs::is_empty(Etc()));
  EXPECT_TRUE(fs::is_empty(Run() + "/locks"));
}

}  // namespace
