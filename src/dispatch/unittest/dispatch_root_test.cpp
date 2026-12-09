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

// The lock files with root's real owners: run as root (ctest label "root",
// the second pass of scripts/test.sh). The sync step runs as root; the
// dispatcher's side runs in children that drop to an unprivileged uid, with
// or without the cuttlefish-virtuallte group (a gid of the test's own here).

#include <fcntl.h>
#include <grp.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "dispatch/activation.h"
#include "dispatch/host.h"
#include "dispatch/locks.h"
#include "dispatch/sync.h"
#include "dispatch/unittest/test_util.h"

namespace cuttlefish::dispatch {
namespace {

using testing::MakeDir;
using testing::ReadFile;
using testing::Symlink;
using testing::TempDir;
using testing::WriteFile;

// The group cuttlefish-virtuallte stands for, and the unprivileged user.
constexpr gid_t kGroup = 4242;
constexpr uid_t kUser = 65534;
constexpr gid_t kUserGroup = 65534;

class RootTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (geteuid() != 0) {
      GTEST_FAIL() << "dispatch_root_test must run as root (scripts/test.sh "
                      "runs it in a second, root container pass)";
    }
    const std::string root = dir_.path();
    ASSERT_EQ(chmod(root.c_str(), 0755), 0);  // reachable by kUser
    host_ = ReleaseHost();
    host_.etc_dir = root + "/etc";
    host_.run_dir = root + "/run/cuttlefish-virtuallte";
    host_.dev_dir = root + "/dev";
    host_.proc_dir = root + "/proc";
    host_.group_id = []() -> std::optional<gid_t> { return kGroup; };
    host_.user_info = [](const std::string& name) {
      UserInfo info;
      info.exists = info.in_group = name == "tester";
      return info;
    };
    ASSERT_EQ(host_.run_owner, 0u);
    ASSERT_EQ(host_.root_gid, 0u);
    MakeDir(host_.etc_dir, 0755);
    MakeDir(root + "/run", 0755);
    MakeDir(host_.run_dir, 01770);
    ASSERT_EQ(chown(host_.run_dir.c_str(), 0, kGroup), 0);
    ASSERT_EQ(chmod(host_.run_dir.c_str(), 01770), 0);
    MakeDir(Locks(), 0755);
    ASSERT_EQ(chown(Locks().c_str(), 0, 0), 0);
    Symlink("/dev/null", host_.dev_dir + "/cuttlefish-virtuallte/A");
    WriteFile(ActivationPath(host_, 1),
              "user=tester\nmbim_device=" + host_.dev_dir +
                  "/cuttlefish-virtuallte/A\naudio_socket=/run/vl/a.sock\n");
  }

  std::string Locks() { return host_.run_dir + "/locks"; }
  std::string Lock(const std::string& name) { return Locks() + "/" + name; }

  // Runs `body` in a child as kUser, with the group kGroup or not; returns
  // its exit status (0: every check in it held).
  static int AsUser(bool in_group, const std::function<int()>& body) {
    const pid_t pid = fork();
    if (pid == 0) {
      const gid_t groups[] = {kGroup};
      if (setgroups(in_group ? 1 : 0, groups) != 0 ||
          setresgid(kUserGroup, kUserGroup, kUserGroup) != 0 ||
          setresuid(kUser, kUser, kUser) != 0) {
        _exit(100);
      }
      _exit(body());
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 101;
  }

  TempDir dir_;
  Host host_;
};

TEST_F(RootTest, SyncMakesRootOwnedLockFiles) {
  SyncResult r = SyncLocks(host_);
  ASSERT_TRUE(r.problems.empty()) << ::testing::PrintToString(r.problems);
  int count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(Locks())) {
    struct stat st {};
    ASSERT_EQ(lstat(entry.path().c_str(), &st), 0);
    if (entry.path().filename() == ".sync-exclusive") {
      // The sync's own mutex: root's alone, no user can open it.
      EXPECT_EQ(st.st_uid, 0u);
      EXPECT_EQ(st.st_gid, 0u);
      EXPECT_EQ(st.st_mode & 07777, 0600u);
      continue;
    }
    EXPECT_EQ(st.st_uid, 0u) << entry.path();
    EXPECT_EQ(st.st_gid, kGroup) << entry.path();
    EXPECT_EQ(st.st_mode & 07777, 0640u) << entry.path();
    ++count;
  }
  EXPECT_EQ(count, 4);  // instance-1.{modem,webrtc}, mbim-*, audio-socket-*
}

TEST_F(RootTest, GroupMemberLocksButCannotRemoveReplaceOrCreate) {
  ASSERT_TRUE(SyncLocks(host_).problems.empty());
  const std::string lock = Lock("instance-1.modem");
  const int status = AsUser(true, [&]() -> int {
    auto held = AcquireLock(host_, kGroup, Locks(), "instance-1.modem",
                            "the modem of instance 1", "f");
    if (!held) {
      std::fprintf(stderr, "%s\n", held.error().c_str());
      return 1;
    }
    // The recorded activation is readable through the group.
    if (held->content.size() != 65) return 9;
    if (unlink(lock.c_str()) == 0 || errno != EACCES) return 2;
    if (rename(lock.c_str(), (Locks() + "/moved").c_str()) == 0) return 3;
    if (open((Locks() + "/new").c_str(), O_WRONLY | O_CREAT, 0640) >= 0) {
      return 4;
    }
    if (open(lock.c_str(), O_WRONLY) >= 0 || errno != EACCES) return 5;
    if (chmod(lock.c_str(), 0666) == 0) return 6;
    // Neither the lock directory nor the run directory's entry for it.
    if (rename(Locks().c_str(), (host_.run_dir + "/old-locks").c_str()) == 0) {
      return 7;
    }
    if (rmdir(Locks().c_str()) == 0) return 8;
    // The sync's mutex is out of reach.
    if (open((Locks() + "/.sync-exclusive").c_str(), O_RDONLY) >= 0 ||
        errno != EACCES) {
      return 10;
    }
    // The run directory is sticky and root's: no user replaces its entries.
    return 0;
  });
  EXPECT_EQ(status, 0);
  struct stat st {};
  ASSERT_EQ(lstat(lock.c_str(), &st), 0);
  EXPECT_EQ(st.st_uid, 0u);
}

TEST_F(RootTest, UserOutsideTheGroupCannotOpenTheLocks) {
  ASSERT_TRUE(SyncLocks(host_).problems.empty());
  const int status = AsUser(false, [&]() -> int {
    auto held = AcquireLock(host_, kGroup, Locks(), "instance-1.modem",
                            "the modem of instance 1", "f");
    if (held) return 1;
    if (held.error().find("cannot open the lock file") == std::string::npos ||
        held.error().find("group cuttlefish-virtuallte") ==
            std::string::npos) {
      std::fprintf(stderr, "%s\n", held.error().c_str());
      return 2;
    }
    return 0;
  });
  EXPECT_EQ(status, 0);
}

TEST_F(RootTest, SyncLeavesARunningMembersInstanceAlone) {
  ASSERT_TRUE(SyncLocks(host_).problems.empty());
  const std::string recorded = ReadFile(Lock("instance-1.modem"));
  int ready[2];
  int release[2];
  ASSERT_EQ(pipe(ready), 0);
  ASSERT_EQ(pipe(release), 0);
  const pid_t pid = fork();
  if (pid == 0) {
    const gid_t groups[] = {kGroup};
    if (setgroups(1, groups) != 0 || setresgid(kUserGroup, kUserGroup,
                                               kUserGroup) != 0 ||
        setresuid(kUser, kUser, kUser) != 0) {
      _exit(100);
    }
    auto held = AcquireLock(host_, kGroup, Locks(), "instance-1.modem", "m",
                            "f");
    const char c = held ? 'y' : 'n';
    (void)!write(ready[1], &c, 1);
    char wait;
    (void)!read(release[0], &wait, 1);
    _exit(held ? 0 : 1);
  }
  char c = 0;
  ASSERT_EQ(read(ready[0], &c, 1), 1);
  ASSERT_EQ(c, 'y');
  WriteFile(ActivationPath(host_, 1),
            "user=tester\nmbim_device=" + host_.dev_dir +
                "/cuttlefish-virtuallte/A\naudio_socket=/run/vl/b.sock\n");
  SyncResult r = SyncLocks(host_);
  ASSERT_EQ(r.problems.size(), 2u) << ::testing::PrintToString(r.problems);
  EXPECT_NE(r.problems[1].find("no lock file was changed"), std::string::npos);
  EXPECT_NE(r.problems[0].find("instance 1 runs (process " +
                               std::to_string(pid)),
            std::string::npos)
      << r.problems[0];
  EXPECT_EQ(ReadFile(Lock("instance-1.modem")), recorded);
  (void)!write(release[1], "x", 1);
  int status = 0;
  waitpid(pid, &status, 0);
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  EXPECT_TRUE(SyncLocks(host_).problems.empty());
  EXPECT_NE(ReadFile(Lock("instance-1.modem")), recorded);
}

// What a member can lock (the lock directory, any lock file) does not
// stall the sync.
TEST_F(RootTest, MemberHoldingTheLockDirDoesNotBlockTheSync) {
  ASSERT_TRUE(SyncLocks(host_).problems.empty());
  int ready[2];
  int release[2];
  ASSERT_EQ(pipe(ready), 0);
  ASSERT_EQ(pipe(release), 0);
  const pid_t pid = fork();
  if (pid == 0) {
    const gid_t groups[] = {kGroup};
    if (setgroups(1, groups) != 0 ||
        setresgid(kUserGroup, kUserGroup, kUserGroup) != 0 ||
        setresuid(kUser, kUser, kUser) != 0) {
      _exit(100);
    }
    const int fd = open(Locks().c_str(), O_RDONLY | O_DIRECTORY);
    const char c = fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0 ? 'y' : 'n';
    (void)!write(ready[1], &c, 1);
    char wait;
    (void)!read(release[0], &wait, 1);
    _exit(0);
  }
  char c = 0;
  ASSERT_EQ(read(ready[0], &c, 1), 1);
  ASSERT_EQ(c, 'y');
  SyncOptions options;
  options.wait_seconds = 1;
  SyncResult r = SyncLocks(host_, options);
  EXPECT_EQ(r.status, SyncStatus::kDone) << ::testing::PrintToString(r.problems);
  (void)!write(release[1], "x", 1);
  int status = 0;
  waitpid(pid, &status, 0);
}

// The tool itself (its test build, for the paths): root only.
TEST_F(RootTest, SyncToolRunsOnlyAsRoot) {
  const std::string env =
      "CFVL_TEST_ETC_DIR=" + host_.etc_dir +
      " CFVL_TEST_RUN_DIR=" + host_.run_dir +
      " CFVL_TEST_DEV_DIR=" + host_.dev_dir +
      " CFVL_TEST_PROC_DIR=" + host_.proc_dir +
      " CFVL_TEST_GROUP_GID=" + std::to_string(kGroup) +
      " CFVL_TEST_USER_NAME=tester";
  const std::string out = dir_.path() + "/out";
  WriteFile(out, "", 0666);  // writable by the unprivileged run
  const std::string command = "env " + env + " " + CFVL_TEST_DISPATCH_SYNC +
                              " >" + out + " 2>&1";
  const int status = AsUser(true, [&]() -> int {
    const int s = std::system(command.c_str());
    return WIFEXITED(s) ? WEXITSTATUS(s) : 99;
  });
  EXPECT_EQ(status, 5);
  EXPECT_NE(ReadFile(out).find("must run as uid 0 (root), not uid 65534"),
            std::string::npos)
      << ReadFile(out);
  const int root_status = std::system(command.c_str());
  EXPECT_TRUE(WIFEXITED(root_status) && WEXITSTATUS(root_status) == 0)
      << ReadFile(out);
  EXPECT_NE(ReadFile(out).find("instance 1: recorded"), std::string::npos)
      << ReadFile(out);
  EXPECT_TRUE(std::filesystem::exists(Lock("instance-1.webrtc")));
}

}  // namespace
}  // namespace cuttlefish::dispatch
