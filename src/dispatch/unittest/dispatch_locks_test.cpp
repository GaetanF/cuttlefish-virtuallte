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

// The lock files, the sync step and the activation records, in process and
// unprivileged: the owners root has on a host are the test's own user and
// group here (Host::run_owner, root_gid, group_id). dispatch_root_test
// checks the same with root's real owners.

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "dispatch/activation.h"
#include "dispatch/host.h"
#include "dispatch/locks.h"
#include "dispatch/runtime.h"
#include "dispatch/sha256.h"
#include "dispatch/sync.h"
#include "dispatch/unittest/test_util.h"

namespace cuttlefish::dispatch {
namespace {

using testing::MakeDir;
using testing::ReadFile;
using testing::Symlink;
using testing::TempDir;
using testing::WriteFile;

class LocksTest : public ::testing::Test {
 protected:
  LocksTest() {
    const std::string root = dir_.path();
    host_ = ReleaseHost();
    host_.etc_dir = root + "/etc";
    host_.run_dir = root + "/run/cuttlefish-virtuallte";
    host_.dev_dir = root + "/dev";
    host_.proc_dir = root + "/proc";
    host_.etc_owner = geteuid();
    host_.run_owner = geteuid();
    host_.root_gid = getegid();
    host_.group_id = []() -> std::optional<gid_t> { return getegid(); };
    host_.user_info = [](const std::string& name) {
      UserInfo info;
      info.exists = info.in_group = name == "tester";
      return info;
    };
    MakeDir(host_.etc_dir, 0755);
    MakeDir(root + "/run", 0755);
    MakeDir(host_.run_dir, 01770);
    MakeDir(Locks(), 0755);
    Symlink("/dev/null", host_.dev_dir + "/cuttlefish-virtuallte/A");
    Symlink("/dev/null", host_.dev_dir + "/cuttlefish-virtuallte/A2");
    Symlink("/dev/zero", host_.dev_dir + "/cuttlefish-virtuallte/B");
    WriteFile(host_.proc_dir + "/asound/card2/id", "Modem\n");
    MakeDir(root + "/sockets", 0755);
  }

  std::string Locks() { return host_.run_dir + "/locks"; }
  std::string Lock(const std::string& name) { return Locks() + "/" + name; }

  std::string Text(const std::string& device, const std::string& audio) {
    return "user=tester\nmbim_device=" + host_.dev_dir +
           "/cuttlefish-virtuallte/" + device + "\n" + audio + "\n";
  }
  void Activate(int n, const std::string& device, const std::string& audio) {
    WriteFile(ActivationPath(host_, n), Text(device, audio));
  }
  std::string Socket(const std::string& name) {
    return "audio_socket=" + dir_.path() + "/sockets/" + name;
  }

  std::set<std::string> LockFiles() {
    std::set<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(Locks())) {
      if (entry.path().filename() != ".sync-exclusive") {  // the sync's own
        names.insert(entry.path().filename());
      }
    }
    return names;
  }

  SyncResult Sync() {
    SyncResult r = SyncLocks(host_);
    for (const auto& p : r.problems) {
      std::cerr << "problem: " << p << "\n";
    }
    return r;
  }

  // Holds the lock file `name` from another open file description.
  int Hold(const std::string& name) {
    const int fd = open(Lock(name).c_str(), O_RDONLY | O_CLOEXEC);
    EXPECT_GE(fd, 0) << name;
    EXPECT_EQ(flock(fd, LOCK_EX | LOCK_NB), 0) << name;
    return fd;
  }

  static bool Contains(const std::vector<std::string>& lines,
                       std::initializer_list<std::string> words) {
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& l) {
      return std::all_of(words.begin(), words.end(), [&](const std::string& w) {
        return l.find(w) != std::string::npos;
      });
    });
  }

  std::string Sha(int n) {
    return Sha256Hex(ReadFile(ActivationPath(host_, n)));
  }

  TempDir dir_;
  Host host_;
};

// ------------------------------------------------------------ Names

TEST(LockKey, KeepsSafeBytesAndEscapesTheRest) {
  EXPECT_EQ(LockKey("cuttlefish-virtuallte/356938035643809"),
            "cuttlefish-virtuallte_2f356938035643809");
  EXPECT_EQ(LockKey("cdc-wdm0"), "cdc-wdm0");
  // "_" itself is escaped: "a/b" and "a_2fb" stay apart.
  EXPECT_EQ(LockKey("a_2fb"), "a_5f2fb");
  EXPECT_NE(LockKey("a/b"), LockKey("a_2fb"));
  EXPECT_EQ(LockKey("x y\xff"), "x_20y_ff");
  const std::string long_value(200, 'a');
  EXPECT_EQ(LockKey(long_value), "_sha256-" + Sha256Hex(long_value));
  // A value spelled like a hashed form does not take its name.
  EXPECT_NE(LockKey("sha256-" + Sha256Hex(long_value)), LockKey(long_value));
  EXPECT_NE(LockKey("_sha256-" + Sha256Hex(long_value)),
            LockKey(long_value));
}

TEST_F(LocksTest, NamesOfAnActivation) {
  Activate(1, "A", "audio_device=plughw:CARD=Modem,DEV=1");
  auto a = LoadActivation(host_, 1);
  ASSERT_TRUE(a && a->has_value());
  EXPECT_EQ(MbimLockName(host_, **a), "mbim-cuttlefish-virtuallte_2fA");
  EXPECT_EQ(AudioLockName(**a), "audio-alsa-Modem");
  EXPECT_EQ(InstanceLockName(1, true), "instance-1.modem");
  EXPECT_EQ(InstanceLockName(1, false), "instance-1.webrtc");
  Activate(2, "B", "audio_socket=/run/vl/voice.sock");
  a = LoadActivation(host_, 2);
  ASSERT_TRUE(a && a->has_value());
  EXPECT_EQ(AudioLockName(**a), "audio-socket-_2frun_2fvl_2fvoice.sock");
  EXPECT_EQ((*a)->sha256, Sha(2));
}

// ------------------------------------------------------------ Lock dir

TEST_F(LocksTest, LockDirMustBeRootsAndNotWritableByOthers) {
  EXPECT_TRUE(CheckLocksDir(host_));
  for (mode_t mode : {01770, 0775, 0750}) {
    ASSERT_EQ(chmod(Locks().c_str(), mode), 0);
    auto r = CheckLocksDir(host_);
    ASSERT_FALSE(r) << mode;
    EXPECT_NE(r.error().find("mode 0755"), std::string::npos) << r.error();
    EXPECT_NE(r.error().find("tmpfiles"), std::string::npos) << r.error();
  }
  ASSERT_EQ(chmod(Locks().c_str(), 0755), 0);
  Host other = host_;
  other.root_gid = getegid() + 1;
  EXPECT_FALSE(CheckLocksDir(other));
  other = host_;
  other.run_owner = geteuid() + 1;
  EXPECT_FALSE(CheckLocksDir(other));
}

TEST_F(LocksTest, LockDirIsNeverCreated) {
  std::filesystem::remove(Locks());
  auto r = CheckLocksDir(host_);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("tmpfiles"), std::string::npos) << r.error();
  EXPECT_FALSE(std::filesystem::exists(Locks()));
  MakeDir(dir_.path() + "/elsewhere", 0755);
  Symlink(dir_.path() + "/elsewhere", Locks());
  EXPECT_FALSE(CheckLocksDir(host_));
}

// ------------------------------------------------------------ Sync

TEST_F(LocksTest, SyncCreatesTheLockFilesOfEveryActivation) {
  Activate(1, "A", "audio_device=hw:2,0");
  Activate(2, "B", Socket("two"));
  SyncResult r = Sync();
  EXPECT_TRUE(r.problems.empty());
  EXPECT_EQ(LockFiles(),
            (std::set<std::string>{
                "instance-1.modem", "instance-1.webrtc", "instance-2.modem",
                "instance-2.webrtc", "mbim-cuttlefish-virtuallte_2fA",
                "mbim-cuttlefish-virtuallte_2fB", "audio-alsa-2",
                "audio-socket-" + LockKey(dir_.path() + "/sockets/two")}));
  for (const std::string& name : LockFiles()) {
    struct stat st {};
    ASSERT_EQ(lstat(Lock(name).c_str(), &st), 0);
    EXPECT_TRUE(IsLockFile(host_, getegid(), st)) << name;
    EXPECT_EQ(st.st_mode & 07777, 0640u) << name;
  }
  EXPECT_EQ(ReadFile(Lock("instance-1.modem")), Sha(1) + "\n");
  EXPECT_EQ(ReadFile(Lock("instance-2.webrtc")), Sha(2) + "\n");
  EXPECT_EQ(ReadFile(Lock("mbim-cuttlefish-virtuallte_2fA")), "");
  EXPECT_TRUE(Contains(r.changes, {"instance 1", "recorded"}));
  // Nothing to do the second time: the files stay the same inodes.
  struct stat before {};
  ASSERT_EQ(stat(Lock("instance-1.modem").c_str(), &before), 0);
  r = Sync();
  EXPECT_TRUE(r.problems.empty());
  EXPECT_TRUE(r.changes.empty()) << ::testing::PrintToString(r.changes);
  struct stat after {};
  ASSERT_EQ(stat(Lock("instance-1.modem").c_str(), &after), 0);
  EXPECT_EQ(before.st_ino, after.st_ino);
}

TEST_F(LocksTest, SyncNeverChangesAnActivationFile) {
  Activate(1, "A", "audio_device=hw:2,0");
  const std::string before = ReadFile(ActivationPath(host_, 1));
  struct stat st_before {};
  ASSERT_EQ(stat(ActivationPath(host_, 1).c_str(), &st_before), 0);
  Sync();
  EXPECT_EQ(ReadFile(ActivationPath(host_, 1)), before);
  struct stat st_after {};
  ASSERT_EQ(stat(ActivationPath(host_, 1).c_str(), &st_after), 0);
  EXPECT_EQ(st_before.st_ino, st_after.st_ino);
  EXPECT_EQ(st_before.st_mtim.tv_nsec, st_after.st_mtim.tv_nsec);
}

TEST_F(LocksTest, SyncRunsOnlyAsTheRunOwner) {
  Activate(1, "A", "audio_device=hw:2,0");
  host_.run_owner = geteuid() + 1;
  SyncResult r = SyncLocks(host_);
  EXPECT_TRUE(Contains(r.problems, {"must run as uid", "root"}));
  EXPECT_TRUE(LockFiles().empty());
}

TEST_F(LocksTest, SyncChangesNothingWhenAnActivationIsInvalid) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  const std::set<std::string> before = LockFiles();
  Activate(2, "A2", Socket("two"));  // the same device as instance 1
  Activate(3, "B", "audio_device=hw:2,1");  // the same card as instance 1
  SyncResult r = Sync();
  EXPECT_TRUE(Contains(r.problems, {ActivationPath(host_, 2), "MBIM device"}));
  EXPECT_TRUE(Contains(r.problems, {ActivationPath(host_, 3), "sound card"}));
  EXPECT_TRUE(Contains(r.problems, {"no lock file was changed"}));
  EXPECT_EQ(LockFiles(), before);
}

TEST_F(LocksTest, SyncNeedsTheLockDirAndTheGroup) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_EQ(chmod(Locks().c_str(), 01770), 0);
  EXPECT_TRUE(Contains(Sync().problems, {"mode 0755"}));
  ASSERT_EQ(chmod(Locks().c_str(), 0755), 0);
  host_.group_id = []() -> std::optional<gid_t> { return std::nullopt; };
  EXPECT_TRUE(Contains(Sync().problems, {"group cuttlefish-virtuallte"}));
  EXPECT_TRUE(LockFiles().empty());
}

TEST_F(LocksTest, ChangedActivationIsRecordedWhenTheInstanceIsStopped) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  Activate(1, "B", "audio_device=hw:2,0");
  SyncResult r = Sync();
  EXPECT_TRUE(r.problems.empty());
  EXPECT_EQ(ReadFile(Lock("instance-1.modem")), Sha(1) + "\n");
  EXPECT_EQ(ReadFile(Lock("instance-1.webrtc")), Sha(1) + "\n");
  // The old device's lock file is no longer named: removed.
  EXPECT_EQ(LockFiles().count("mbim-cuttlefish-virtuallte_2fA"), 0u);
  EXPECT_EQ(LockFiles().count("mbim-cuttlefish-virtuallte_2fB"), 1u);
  EXPECT_TRUE(Contains(r.changes, {"removed", "mbim-cuttlefish-virtuallte_2fA"}));
}

TEST_F(LocksTest, ActivationOfARunningInstanceIsNotChanged) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  const std::string recorded = ReadFile(Lock("instance-1.modem"));
  const int held = Hold("instance-1.webrtc");  // webRTC runs
  Activate(1, "B", "audio_device=hw:2,0");
  SyncResult r = Sync();
  EXPECT_TRUE(Contains(r.problems,
                       {"instance 1 runs", "process " +
                                               std::to_string(getpid()),
                        "was changed", "stop instance 1"}));
  EXPECT_EQ(ReadFile(Lock("instance-1.modem")), recorded);
  EXPECT_EQ(ReadFile(Lock("instance-1.webrtc")), recorded);
  // The device lock of what it runs stays, free as it is.
  EXPECT_EQ(LockFiles().count("mbim-cuttlefish-virtuallte_2fA"), 1u);
  EXPECT_EQ(LockFiles().count("mbim-cuttlefish-virtuallte_2fB"), 0u);

  // Removed while running: refused too.
  std::filesystem::remove(ActivationPath(host_, 1));
  r = Sync();
  EXPECT_TRUE(Contains(r.problems, {"instance 1 runs", "was removed"}));
  EXPECT_EQ(LockFiles().count("instance-1.modem"), 1u);

  close(held);
  r = Sync();
  EXPECT_TRUE(r.problems.empty());
  EXPECT_TRUE(LockFiles().empty()) << ::testing::PrintToString(LockFiles());
  EXPECT_TRUE(Contains(r.changes, {"instance 1", "removed its lock files"}));
}

TEST_F(LocksTest, PendingChangeOfARunningInstanceChangesNothingAtAll) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  const std::set<std::string> before = LockFiles();
  const int held = Hold("instance-1.modem");  // instance 1 runs on A
  // Instance 1 moves to B (not applied while it runs), and instance 2 names
  // an alias of A: the validator, which sees B, finds no duplicate.
  Activate(1, "B", "audio_device=hw:2,0");
  Activate(2, "A2", Socket("two"));
  SyncResult r = Sync();
  EXPECT_TRUE(Contains(r.problems, {"instance 1 runs", "was changed"}));
  EXPECT_TRUE(Contains(r.problems, {"no lock file was changed"}));
  EXPECT_TRUE(r.changes.empty()) << ::testing::PrintToString(r.changes);
  // Instance 2 got no lock files, and instance 1's device lock stays.
  EXPECT_EQ(LockFiles(), before);
  EXPECT_EQ(LockFiles().count("mbim-cuttlefish-virtuallte_2fA"), 1u);
  close(held);
}

// The review's probe: the sync run with few descriptors while a running
// instance holds its lock and its activation was removed. Whatever open
// fails for lack of descriptors, the held lock files must stay, and the sync
// must report a problem.
TEST_F(LocksTest, OpenErrorsNeverMakeAHeldLockLookFree) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  const int held = Hold("instance-1.webrtc");
  std::filesystem::remove(ActivationPath(host_, 1));
  for (rlim_t limit = 4; limit <= 32; ++limit) {
    const pid_t pid = fork();
    if (pid == 0) {
      for (int fd = 3; fd < 1024; ++fd) {
        close(fd);  // the parent's lock stays: it has its own copy
      }
      const struct rlimit rl = {limit, limit};
      if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        _exit(100);
      }
      const SyncResult r = SyncLocks(host_);
      const bool kept =
          std::filesystem::exists(Lock("instance-1.modem")) &&
          std::filesystem::exists(Lock("instance-1.webrtc")) &&
          std::filesystem::exists(Lock("mbim-cuttlefish-virtuallte_2fA"));
      _exit(kept && !r.problems.empty() ? 0 : 1);
    }
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0)
        << "RLIMIT_NOFILE " << limit << ": exit " << WEXITSTATUS(status);
  }
  close(held);
}

// An open refused for another reason (here, permission) is not "free".
TEST_F(LocksTest, UnopenableHeldLockIsNotReplaced) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "root opens a file of mode 0000";
  }
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  const int held = Hold("instance-1.webrtc");
  ASSERT_EQ(chmod(Lock("instance-1.webrtc").c_str(), 0), 0);
  std::filesystem::remove(ActivationPath(host_, 1));
  SyncResult r = Sync();
  EXPECT_EQ(r.status, SyncStatus::kSystemError);
  EXPECT_TRUE(Contains(r.problems, {Lock("instance-1.webrtc"),
                                    "cannot be opened", "nothing was changed"}));
  EXPECT_EQ(LockFiles().count("instance-1.webrtc"), 1u);
  EXPECT_EQ(LockFiles().count("instance-1.modem"), 1u);
  close(held);
}

TEST_F(LocksTest, AddedActivationOverStaleHeldLocksIsRefused) {
  // Instance 1's lock files outlived its activation because they were held.
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  const int held = Hold("instance-1.modem");
  std::filesystem::remove(ActivationPath(host_, 1));
  Sync();
  Activate(1, "B", Socket("s"));
  SyncResult r = Sync();
  EXPECT_TRUE(Contains(r.problems, {"instance 1 runs", "was changed"}));
  close(held);
}

TEST_F(LocksTest, StaleLockFilesAreRemovedOnlyWhenFree) {
  Activate(1, "A", "audio_device=hw:2,0");
  Activate(2, "B", Socket("two"));
  ASSERT_TRUE(Sync().problems.empty());
  const std::string socket_lock =
      "audio-socket-" + LockKey(dir_.path() + "/sockets/two");
  const int held = Hold(socket_lock);
  // Instance 2 moves to another socket; its old socket lock is held.
  Activate(2, "B", Socket("other"));
  SyncResult r = Sync();
  EXPECT_TRUE(r.problems.empty());
  EXPECT_TRUE(Contains(r.changes, {"kept", socket_lock, "holds it"}));
  EXPECT_EQ(LockFiles().count(socket_lock), 1u);
  close(held);
  r = Sync();
  EXPECT_TRUE(Contains(r.changes, {"removed", socket_lock}));
  EXPECT_EQ(LockFiles().count(socket_lock), 0u);
}

TEST_F(LocksTest, BrokenLockFilesAreReplacedAndStrangersReported) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  ASSERT_EQ(chmod(Lock("audio-alsa-2").c_str(), 0666), 0);
  std::filesystem::remove(Lock("instance-1.webrtc"));
  Symlink("/dev/null", Lock("instance-1.webrtc"));
  WriteFile(Lock(".sync.1.instance-1.modem"), "left by a crash");
  WriteFile(Lock("README"), "?");
  SyncResult r = Sync();
  EXPECT_TRUE(r.problems.empty());
  EXPECT_TRUE(Contains(r.warnings, {Lock("README"), "left alone"}));
  EXPECT_TRUE(Contains(r.changes, {"replaced", "audio-alsa-2"}));
  struct stat st {};
  ASSERT_EQ(lstat(Lock("audio-alsa-2").c_str(), &st), 0);
  EXPECT_TRUE(IsLockFile(host_, getegid(), st));
  ASSERT_EQ(lstat(Lock("instance-1.webrtc").c_str(), &st), 0);
  EXPECT_TRUE(IsLockFile(host_, getegid(), st));
  EXPECT_EQ(ReadFile(Lock("instance-1.webrtc")), Sha(1) + "\n");
  EXPECT_EQ(LockFiles().count(".sync.1.instance-1.modem"), 0u);
}

TEST_F(LocksTest, UnreadableActivationsAreASystemError) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "root reads any file";
  }
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_EQ(Sync().status, SyncStatus::kDone);
  const std::set<std::string> before = LockFiles();

  // A file that cannot be read: not an invalid activation, and its
  // instance's lock files are not taken for those of a removed one.
  ASSERT_EQ(chmod(ActivationPath(host_, 1).c_str(), 0), 0);
  SyncResult r = Sync();
  EXPECT_EQ(r.status, SyncStatus::kSystemError);
  EXPECT_TRUE(Contains(r.problems, {ActivationPath(host_, 1),
                                    "cannot be read"}));
  EXPECT_TRUE(Contains(r.problems, {"no lock file was changed"}));
  EXPECT_EQ(LockFiles(), before);
  ASSERT_EQ(chmod(ActivationPath(host_, 1).c_str(), 0644), 0);

  // A directory that cannot be listed.
  ASSERT_EQ(chmod(host_.etc_dir.c_str(), 0), 0);
  r = Sync();
  ASSERT_EQ(chmod(host_.etc_dir.c_str(), 0755), 0);
  EXPECT_EQ(r.status, SyncStatus::kSystemError);
  EXPECT_TRUE(Contains(r.problems, {host_.etc_dir, "cannot be listed"}));
  EXPECT_EQ(LockFiles(), before);

  // An invalid one beside it: the system error comes first, and sets the
  // status.
  ASSERT_EQ(chmod(ActivationPath(host_, 1).c_str(), 0), 0);
  WriteFile(ActivationPath(host_, 2), "user=tester\nbogus=1\n");
  r = Sync();
  ASSERT_EQ(chmod(ActivationPath(host_, 1).c_str(), 0644), 0);
  EXPECT_EQ(r.status, SyncStatus::kSystemError);
  EXPECT_TRUE(Contains(r.problems, {ActivationPath(host_, 2)}));
}

// readdir failing with EIO once it reaches an entry named `at`, in any
// directory.
std::function<struct dirent*(DIR*)> FailingReadDir(const std::string& at) {
  return [at](DIR* dir) -> struct dirent* {
    struct dirent* entry = readdir(dir);
    if (entry != nullptr && at == entry->d_name) {
      errno = EIO;
      return nullptr;
    }
    return entry;
  };
}

TEST_F(LocksTest, ListingFailingMidwayChangesNothing) {
  Activate(1, "A", "audio_device=hw:2,0");
  Activate(2, "B", Socket("two"));
  ASSERT_EQ(Sync().status, SyncStatus::kDone);
  const std::set<std::string> before = LockFiles();

  // The activation directory: instance 2, unlisted, is not taken for
  // removed.
  host_.read_dir = FailingReadDir("instance-2.conf");
  SyncResult r = Sync();
  EXPECT_EQ(r.status, SyncStatus::kSystemError);
  EXPECT_TRUE(Contains(r.problems, {host_.etc_dir, "cannot be listed",
                                    "Input/output error"}));
  EXPECT_EQ(LockFiles(), before);
  EXPECT_TRUE(Contains(ValidateActivations(host_), {"cannot be listed"}));

  // The lock directory: with instance 2 removed, its lock files would go.
  std::filesystem::remove(ActivationPath(host_, 2));
  host_.read_dir = FailingReadDir("instance-2.modem");
  r = Sync();
  EXPECT_EQ(r.status, SyncStatus::kSystemError);
  EXPECT_TRUE(Contains(r.problems, {Locks(), "cannot be listed",
                                    "nothing was changed"}));
  EXPECT_EQ(LockFiles(), before);

  host_.read_dir = nullptr;
  EXPECT_EQ(Sync().status, SyncStatus::kDone);
  EXPECT_EQ(LockFiles().count("instance-2.modem"), 0u);
}

TEST_F(LocksTest, DirectoryInTheLockDirIsReportedBeforeAnyChange) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_EQ(Sync().status, SyncStatus::kDone);
  Activate(2, "B", Socket("two"));  // pending: would be written
  for (const std::string name :
       {"instance-3.modem", ".sync.1.instance-2.modem", "mbim-x"}) {
    MakeDir(Lock(name), 0755);
    const std::set<std::string> before = LockFiles();
    SyncResult r = Sync();
    EXPECT_EQ(r.status, SyncStatus::kSystemError) << name;
    EXPECT_TRUE(Contains(r.problems, {Lock(name), "is a directory",
                                      "nothing was changed", "rm -r"}))
        << name;
    EXPECT_TRUE(r.changes.empty()) << name;
    EXPECT_EQ(LockFiles(), before) << name;
    std::filesystem::remove(Lock(name));
  }
  // A directory under a name the sync writes (instance 2's) too.
  MakeDir(Lock("instance-2.webrtc"), 0755);
  SyncResult r = Sync();
  EXPECT_EQ(r.status, SyncStatus::kSystemError);
  EXPECT_TRUE(Contains(r.problems, {Lock("instance-2.webrtc"),
                                    "is a directory"}));
  EXPECT_EQ(LockFiles().count("instance-2.modem"), 0u);
  std::filesystem::remove(Lock("instance-2.webrtc"));
  // A directory with a name of nobody's is only a warning.
  MakeDir(Lock("notes"), 0755);
  r = Sync();
  EXPECT_EQ(r.status, SyncStatus::kDone);
  EXPECT_TRUE(Contains(r.warnings, {Lock("notes"), "left alone"}));
}

TEST_F(LocksTest, NonRegularLockFileIsReplacedAndSaidSo) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_EQ(Sync().status, SyncStatus::kDone);
  std::filesystem::remove(Lock("audio-alsa-2"));
  ASSERT_EQ(mkfifo(Lock("audio-alsa-2").c_str(), 0640), 0);
  SyncResult r = Sync();
  EXPECT_EQ(r.status, SyncStatus::kDone);
  EXPECT_TRUE(Contains(r.changes, {"replaced " + Lock("audio-alsa-2"),
                                   "not a regular file"}));
  struct stat st {};
  ASSERT_EQ(lstat(Lock("audio-alsa-2").c_str(), &st), 0);
  EXPECT_TRUE(IsLockFile(host_, getegid(), st));
}

TEST_F(LocksTest, OneSyncAtATimeTheSecondWaits) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());  // creates .sync-exclusive
  const std::string exclusive = Lock(".sync-exclusive");
  struct stat st {};
  ASSERT_EQ(lstat(exclusive.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 07777, 0600u);
  EXPECT_EQ(st.st_uid, host_.run_owner);

  // Held for longer than the wait: kBusy, nothing changed.
  const int fd = open(exclusive.c_str(), O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(flock(fd, LOCK_EX | LOCK_NB), 0);
  Activate(2, "B", Socket("two"));
  SyncOptions options;
  options.wait_seconds = 1;
  SyncResult r = SyncLocks(host_, options);
  EXPECT_EQ(r.status, SyncStatus::kBusy);
  EXPECT_TRUE(Contains(r.problems, {"another cuttlefish-virtuallte-sync",
                                    "process " + std::to_string(getpid()),
                                    "nothing was changed"}));
  EXPECT_EQ(LockFiles().count("instance-2.modem"), 0u);

  // Released while it waits: it goes on.
  std::thread release([fd] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    close(fd);
  });
  options.wait_seconds = 10;
  r = SyncLocks(host_, options);
  release.join();
  EXPECT_EQ(r.status, SyncStatus::kDone);
  EXPECT_EQ(LockFiles().count("instance-2.modem"), 1u);
}

TEST_F(LocksTest, NoUserLockBlocksTheSync) {
  // The lock directory itself is no longer the sync's mutex: holding it
  // stops nothing.
  Activate(1, "A", "audio_device=hw:2,0");
  const int fd = open(Locks().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(flock(fd, LOCK_EX | LOCK_NB), 0);
  EXPECT_EQ(Sync().status, SyncStatus::kDone);
  close(fd);
}

TEST_F(LocksTest, StatusOfEachOutcome) {
  Activate(1, "A", "audio_device=hw:2,0");
  EXPECT_EQ(Sync().status, SyncStatus::kDone);
  WriteFile(ActivationPath(host_, 2), "user=tester\nbogus=1\n");
  EXPECT_EQ(Sync().status, SyncStatus::kInvalid);
  std::filesystem::remove(ActivationPath(host_, 2));
  const int held = Hold("instance-1.modem");
  Activate(1, "B", "audio_device=hw:2,0");
  EXPECT_EQ(Sync().status, SyncStatus::kBlocked);
  close(held);
  EXPECT_EQ(Sync().status, SyncStatus::kDone);
  Host other = host_;
  other.run_owner = geteuid() + 1;
  EXPECT_EQ(SyncLocks(other).status, SyncStatus::kNotRoot);
  ASSERT_EQ(chmod(Locks().c_str(), 0700), 0);
  EXPECT_EQ(Sync().status, SyncStatus::kSystemError);
}

// ------------------------------------------------------------ Acquire

TEST_F(LocksTest, AcquireNeedsASyncedLockFile) {
  auto r = AcquireLock(host_, getegid(), Locks(), "instance-1.modem",
                       "the modem of instance 1", "/etc/x/instance-1.conf");
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("does not exist"), std::string::npos) << r.error();
  EXPECT_NE(r.error().find("/etc/x/instance-1.conf"), std::string::npos);
  EXPECT_NE(r.error().find("run cuttlefish-virtuallte-sync as root"),
            std::string::npos)
      << r.error();
}

TEST_F(LocksTest, AcquireRefusesALockFileNotMadeBySync) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  for (mode_t mode : {0660, 0644, 0600}) {
    ASSERT_EQ(chmod(Lock("instance-1.modem").c_str(), mode), 0);
    auto r = AcquireLock(host_, getegid(), Locks(), "instance-1.modem", "m",
                         "f");
    ASSERT_FALSE(r) << mode;
    EXPECT_NE(r.error().find("mode 0640"), std::string::npos) << r.error();
  }
  ASSERT_EQ(chmod(Lock("instance-1.modem").c_str(), 0640), 0);
  EXPECT_FALSE(AcquireLock(host_, getegid() + 1, Locks(), "instance-1.modem",
                           "m", "f"));
  // A second link would let its owner remove one name of a held file.
  ASSERT_EQ(link(Lock("instance-1.modem").c_str(),
                 (dir_.path() + "/second-link").c_str()),
            0);
  EXPECT_FALSE(AcquireLock(host_, getegid(), Locks(), "instance-1.modem",
                           "m", "f"));
  std::filesystem::remove(dir_.path() + "/second-link");
  std::filesystem::remove(Lock("instance-1.modem"));
  Symlink(Lock("instance-1.webrtc"), Lock("instance-1.modem"));
  EXPECT_FALSE(AcquireLock(host_, getegid(), Locks(), "instance-1.modem",
                           "m", "f"));
}

TEST_F(LocksTest, AcquireIsExclusiveInheritableAndNamesTheHolder) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  auto first = AcquireLock(host_, getegid(), Locks(), "instance-1.modem",
                           "the modem of instance 1", "f.conf");
  ASSERT_TRUE(first) << first.error();
  EXPECT_EQ(fcntl(first->fd, F_GETFD) & FD_CLOEXEC, 0);
  EXPECT_EQ(fcntl(first->fd, F_GETFL) & O_ACCMODE, O_RDONLY);
  EXPECT_EQ(first->content, Sha(1) + "\n");
  // The file is not written: no pid in it.
  EXPECT_EQ(ReadFile(Lock("instance-1.modem")), Sha(1) + "\n");

  auto second = AcquireLock(host_, getegid(), Locks(), "instance-1.modem",
                            "the modem of instance 1", "f.conf");
  ASSERT_FALSE(second);
  EXPECT_NE(second.error().find("the modem of instance 1 is already in use "
                                "by process " +
                                std::to_string(getpid())),
            std::string::npos)
      << second.error();
  EXPECT_NE(second.error().find("f.conf"), std::string::npos);

  close(first->fd);
  auto third = AcquireLock(host_, getegid(), Locks(), "instance-1.modem",
                           "the modem of instance 1", "f.conf");
  ASSERT_TRUE(third) << third.error();
  close(third->fd);
}

TEST_F(LocksTest, HolderFromTheFlockTable) {
  Activate(1, "A", "audio_device=hw:2,0");
  ASSERT_TRUE(Sync().problems.empty());
  struct stat st {};
  ASSERT_EQ(stat(Lock("instance-1.modem").c_str(), &st), 0);
  EXPECT_EQ(LockHolder(host_, st.st_dev, st.st_ino), std::nullopt);
  const int fd = Hold("instance-1.modem");
  EXPECT_EQ(LockHolder(host_, st.st_dev, st.st_ino), getpid());
  close(fd);
  EXPECT_EQ(LockHolder(host_, st.st_dev, st.st_ino), std::nullopt);
  // A table in the documented format.
  host_.proc_locks = dir_.path() + "/locks-table";
  WriteFile(host_.proc_locks,
            "1: POSIX  ADVISORY  WRITE 11 00:2a:99 0 EOF\n"
            "2: FLOCK  ADVISORY  WRITE 4242 fe:01:1234 0 EOF\n"
            "2: -> FLOCK  ADVISORY  WRITE 4343 fe:01:1234 0 EOF\n");
  EXPECT_EQ(LockHolder(host_, makedev(0xfe, 1), 1234), 4242);
  EXPECT_EQ(LockHolder(host_, makedev(0, 0x2a), 99), std::nullopt);
  host_.proc_locks = dir_.path() + "/missing";
  EXPECT_EQ(LockHolder(host_, st.st_dev, st.st_ino), -1);
}

// The lock changing hands while the dispatcher reads the flock table. No
// timing: reading the table (host_.proc_locks, a file here) raises an inotify
// event, whose signal the kernel delivers to the reading thread before its
// read() returns to it. The handler then releases the lock, or replaces the
// table, always after the flock has failed and before the holder is known.
int g_release_fd = -1;
const char* g_next_table = nullptr;
const char* g_table = nullptr;
volatile sig_atomic_t g_reads = 0;

void OnTableRead(int) {
  const int error = errno;
  if (g_reads == 0) {
    if (g_release_fd >= 0) flock(g_release_fd, LOCK_UN);
    if (g_next_table != nullptr) rename(g_next_table, g_table);
  }
  g_reads = g_reads + 1;
  errno = error;
}

class LockRaceTest : public LocksTest {
 protected:
  LockRaceTest() {
    Activate(1, "A", "audio_device=hw:2,0");
    EXPECT_TRUE(Sync().problems.empty());
    table_ = dir_.path() + "/locks-table";
    next_ = dir_.path() + "/locks-table.next";
    host_.proc_locks = table_;
    fd_ = Hold("instance-1.modem");
    g_release_fd = -1;
    g_next_table = nullptr;
    g_table = table_.c_str();
    g_reads = 0;
  }
  ~LockRaceTest() override {
    if (inotify_ >= 0) {
      close(inotify_);
      signal(SIGUSR1, SIG_DFL);
    }
    close(fd_);
  }

  // A table that names `pid` as the holder of the modem's lock.
  std::string HeldBy(long pid) {
    struct stat st {};
    EXPECT_EQ(stat(Lock("instance-1.modem").c_str(), &st), 0);
    char line[128];
    snprintf(line, sizeof(line),
             "1: FLOCK  ADVISORY  WRITE %ld %02x:%02x:%llu 0 EOF\n", pid,
             major(st.st_dev), minor(st.st_dev),
             static_cast<unsigned long long>(st.st_ino));
    return line;
  }

  void WatchTable() {
    struct sigaction action {};
    action.sa_handler = OnTableRead;
    action.sa_flags = SA_RESTART;
    ASSERT_EQ(sigaction(SIGUSR1, &action, nullptr), 0);
    inotify_ = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    ASSERT_GE(inotify_, 0);
    const struct f_owner_ex owner = {F_OWNER_TID, gettid()};
    ASSERT_EQ(fcntl(inotify_, F_SETOWN_EX, &owner), 0);
    ASSERT_EQ(fcntl(inotify_, F_SETSIG, SIGUSR1), 0);
    ASSERT_EQ(fcntl(inotify_, F_SETFL, O_ASYNC | O_NONBLOCK), 0);
    ASSERT_GE(inotify_add_watch(inotify_, table_.c_str(), IN_ACCESS), 0);
  }

  tl::expected<HeldLock, std::string> Acquire() {
    return AcquireLock(host_, getegid(), Locks(), "instance-1.modem",
                       "the modem of instance 1", "f.conf");
  }

  // The lock is really held through `lock`: no one else can take it.
  void ExpectTaken(const tl::expected<HeldLock, std::string>& lock) {
    ASSERT_TRUE(lock) << lock.error();
    EXPECT_EQ(lock->content, Sha(1) + "\n");
    EXPECT_NE(flock(fd_, LOCK_EX | LOCK_NB), 0);
    close(lock->fd);
  }

  std::string table_;
  std::string next_;
  int fd_ = -1;
  int inotify_ = -1;
};

TEST_F(LockRaceTest, ReleasedBeforeTheTableIsReadIsTakenOnTheNextTry) {
  WriteFile(table_, "1: POSIX  ADVISORY  WRITE 11 00:2a:99 0 EOF\n");
  g_release_fd = fd_;
  WatchTable();
  auto lock = Acquire();
  EXPECT_GT(g_reads, 0);
  ExpectTaken(lock);
}

TEST_F(LockRaceTest, SyncEndingBetweenTheTwoReadsIsNotAnotherUser) {
  // The table still names the sync as the holder, but no longer its mutex.
  WriteFile(table_, HeldBy(4242));
  g_release_fd = fd_;
  WatchTable();
  auto lock = Acquire();
  EXPECT_GT(g_reads, 0);
  ExpectTaken(lock);
}

TEST_F(LockRaceTest, TakenByAnotherInstanceMeanwhileIsRefused) {
  // Nobody at the first look, then another process: the lock stays held.
  WriteFile(table_, "1: POSIX  ADVISORY  WRITE 11 00:2a:99 0 EOF\n");
  WriteFile(next_, HeldBy(4242));
  g_next_table = next_.c_str();
  WatchTable();
  auto lock = Acquire();
  EXPECT_GT(g_reads, 0);
  ASSERT_FALSE(lock);
  EXPECT_NE(lock.error().find("is already in use by process 4242"),
            std::string::npos)
      << lock.error();
}

TEST_F(LockRaceTest, HeldWithNoHolderListedIsRefusedWithinTheWait) {
  // A lock that stays held is never taken, whatever the table says, and the
  // tries stop at the sync's wait (2 s).
  WriteFile(table_, "1: POSIX  ADVISORY  WRITE 11 00:2a:99 0 EOF\n");
  const auto start = std::chrono::steady_clock::now();
  auto lock = Acquire();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_FALSE(lock);
  EXPECT_NE(lock.error().find("is already in use (lock "), std::string::npos)
      << lock.error();
  EXPECT_GE(elapsed, std::chrono::milliseconds(2000));
  EXPECT_LT(elapsed, std::chrono::milliseconds(3000));
}

// ------------------------------------------------------------ Records

class RecordTest : public LocksTest {
 protected:
  RecordTest() {
    Activate(1, "A", "audio_device=hw:2,0");
    EXPECT_TRUE(Sync().problems.empty());
    auto loaded = LoadActivation(host_, 1);
    EXPECT_TRUE(loaded && loaded->has_value());
    a_ = **loaded;
    instance_dir_ = host_.run_dir + "/instance-1";
    MakeDir(instance_dir_, 0700);
  }
  std::string Record(const char* role) {
    return instance_dir_ + "/activation." + role;
  }
  Activation a_;
  std::string instance_dir_;
};

TEST_F(RecordTest, RecordsTheActivationAndThePid) {
  ASSERT_TRUE(RecordActivation(host_, instance_dir_, Locks(), true, a_));
  EXPECT_EQ(ReadFile(Record("modem")),
            a_.sha256 + " " + std::to_string(getpid()) + "\n");
  ASSERT_TRUE(RecordActivation(host_, instance_dir_, Locks(), false, a_));
  EXPECT_EQ(ReadFile(Record("webrtc")),
            a_.sha256 + " " + std::to_string(getpid()) + "\n");
}

TEST_F(RecordTest, RunningCounterpartWithAnotherActivationIsAnError) {
  const int held = Hold("instance-1.modem");  // the modem runs: this pid
  WriteFile(Record("modem"),
            std::string(64, 'e') + " " + std::to_string(getpid()) + "\n",
            0600);
  auto r = RecordActivation(host_, instance_dir_, Locks(), false, a_);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("runs with another version of " + a_.path),
            std::string::npos)
      << r.error();
  EXPECT_NE(r.error().find("only while their instance is stopped"),
            std::string::npos);
  EXPECT_FALSE(std::filesystem::exists(Record("webrtc")));

  // The same activation: fine.
  WriteFile(Record("modem"),
            a_.sha256 + " " + std::to_string(getpid()) + "\n", 0600);
  EXPECT_TRUE(RecordActivation(host_, instance_dir_, Locks(), false, a_));
  close(held);
}

TEST_F(RecordTest, StaleCounterpartRecordIsIgnored) {
  // A record of a modem that no longer runs, or of another process than the
  // one holding the lock now (it has not written its record yet).
  WriteFile(Record("modem"), std::string(64, 'e') + " 1\n", 0600);
  EXPECT_TRUE(RecordActivation(host_, instance_dir_, Locks(), false, a_));
  const int held = Hold("instance-1.modem");
  EXPECT_TRUE(RecordActivation(host_, instance_dir_, Locks(), false, a_));
  close(held);
}

// user= changed: the previous user's instance directory (theirs, mode
// 0700) would keep the new user from starting the instance. The sync
// removes it without following links, unless the instance runs.
class StaleInstanceDirTest : public LocksTest {
 protected:
  StaleInstanceDirTest() {
    // tester's uid is not this process's: the directory this test makes
    // is another user's.
    host_.user_id = [](const std::string& name) -> std::optional<uid_t> {
      if (name != "tester") return std::nullopt;
      return geteuid() + 1;
    };
    WriteFile(dir_.path() + "/outside", "keep\n");
    MakeDir(InstanceDir(), 0700);
    WriteFile(InstanceDir() + "/activation.modem", "x 1\n");
    MakeDir(InstanceDir() + "/sub", 0700);
    Symlink(dir_.path() + "/outside", InstanceDir() + "/sub/link");
    Symlink(dir_.path(), InstanceDir() + "/dirlink");
  }
  std::string InstanceDir() { return host_.run_dir + "/instance-1"; }
};

TEST_F(StaleInstanceDirTest, RemovedWhenTheInstanceIsStopped) {
  Activate(1, "A", Socket("a"));
  SyncResult r = Sync();
  ASSERT_TRUE(r.problems.empty());
  EXPECT_FALSE(std::filesystem::exists(InstanceDir()));
  EXPECT_TRUE(Contains(r.changes, {"removed " + InstanceDir(),
                                   "not to the activation's user tester"}));
  // Nothing behind the links was touched.
  EXPECT_EQ(ReadFile(dir_.path() + "/outside"), "keep\n");
  EXPECT_TRUE(std::filesystem::exists(Locks()));
}

// The former user decides how deep the tree is: removed in one pass,
// within the budget's depth.
TEST_F(StaleInstanceDirTest, ADeepTreeIsRemoved) {
  std::string deep = InstanceDir();
  for (int i = 0; i < 200; ++i) {
    deep += "/d";
    MakeDir(deep, 0700);
    WriteFile(deep + "/f", "x");
  }
  Symlink(dir_.path() + "/outside", deep + "/link");
  Activate(1, "A", Socket("a"));
  SyncResult r = Sync();
  ASSERT_TRUE(r.problems.empty()) << r.problems.front();
  EXPECT_TRUE(r.warnings.empty()) << r.warnings.front();
  EXPECT_FALSE(std::filesystem::exists(InstanceDir()));
  EXPECT_EQ(ReadFile(dir_.path() + "/outside"), "keep\n");
}

// ... and how wide: every directory is listed once.
TEST_F(StaleInstanceDirTest, AWideTreeIsRemoved) {
  for (int d = 0; d < 50; ++d) {
    const std::string sub = InstanceDir() + "/w" + std::to_string(d);
    MakeDir(sub, 0700);
    for (int f = 0; f < 200; ++f) {
      WriteFile(sub + "/f" + std::to_string(f), "x");
    }
    MakeDir(sub + "/e", 0700);
  }
  Activate(1, "A", Socket("a"));
  const auto begin = std::chrono::steady_clock::now();
  SyncResult r = Sync();
  ASSERT_TRUE(r.problems.empty()) << r.problems.front();
  EXPECT_TRUE(r.warnings.empty()) << r.warnings.front();
  EXPECT_FALSE(std::filesystem::exists(InstanceDir()));
  EXPECT_LT(std::chrono::steady_clock::now() - begin, std::chrono::seconds(5));
}

// Past the budget (here, deeper than its 256 levels): a warning on that
// instance, its directory left in place, and the sync goes on.
TEST_F(StaleInstanceDirTest, ATreePastTheBudgetIsLeftWithAWarning) {
  std::string deep = InstanceDir();
  for (int i = 0; i < 300; ++i) {
    deep += "/d";
    MakeDir(deep, 0700);
  }
  Activate(1, "A", Socket("a"));
  Activate(2, "B", Socket("b"));
  SyncResult r = Sync();
  EXPECT_TRUE(r.problems.empty()) << r.problems.front();
  EXPECT_EQ(r.status, SyncStatus::kDone);
  EXPECT_TRUE(Contains(r.warnings, {InstanceDir(), "could not be removed",
                                    "more than the sync removes at once",
                                    "instance 1 cannot start"}));
  EXPECT_TRUE(std::filesystem::is_directory(InstanceDir()));
  EXPECT_TRUE(std::filesystem::exists(Locks() + "/instance-1.modem"));
  EXPECT_TRUE(std::filesystem::exists(Locks() + "/instance-2.modem"));
}

// The entry and time budgets, directly.
TEST_F(StaleInstanceDirTest, RemoveTreeAtStopsAtItsBudget) {
  for (int f = 0; f < 50; ++f) {
    WriteFile(InstanceDir() + "/f" + std::to_string(f), "x");
  }
  const int run_fd = open(host_.run_dir.c_str(), O_RDONLY | O_DIRECTORY);
  ASSERT_GE(run_fd, 0);
  RemoveBudget few;
  few.entries = 10;
  auto removed = RemoveTreeAt(run_fd, "instance-1", InstanceDir(), few);
  ASSERT_FALSE(removed);
  EXPECT_NE(removed.error().find("10 entries"), std::string::npos)
      << removed.error();
  EXPECT_TRUE(std::filesystem::is_directory(InstanceDir()));
  RemoveBudget no_time;
  no_time.time = std::chrono::milliseconds(-1);
  EXPECT_FALSE(RemoveTreeAt(run_fd, "instance-1", InstanceDir(), no_time));
  EXPECT_TRUE(std::filesystem::is_directory(InstanceDir()));
  EXPECT_TRUE(RemoveTreeAt(run_fd, "instance-1", InstanceDir()));
  EXPECT_FALSE(std::filesystem::exists(InstanceDir()));
  EXPECT_EQ(ReadFile(dir_.path() + "/outside"), "keep\n");
  close(run_fd);
}

// A directory that cannot be removed concerns its instance only: a
// warning; the sync still writes every lock file.
TEST_F(StaleInstanceDirTest, ARemovalFailureIsAWarningOnly) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "root removes it whatever its mode";
  }
  MakeDir(InstanceDir() + "/locked", 0700);
  WriteFile(InstanceDir() + "/locked/f", "x");
  chmod((InstanceDir() + "/locked").c_str(), 0500);
  Activate(1, "A", Socket("a"));
  Activate(2, "B", Socket("b"));
  SyncResult r = Sync();
  chmod((InstanceDir() + "/locked").c_str(), 0700);
  EXPECT_TRUE(r.problems.empty()) << r.problems.front();
  EXPECT_EQ(r.status, SyncStatus::kDone);
  EXPECT_TRUE(Contains(r.warnings, {InstanceDir(), "could not be removed",
                                    "instance 1 cannot start"}));
  EXPECT_TRUE(std::filesystem::exists(Locks() + "/instance-1.modem"));
  EXPECT_TRUE(std::filesystem::exists(Locks() + "/instance-2.modem"));
}

TEST_F(StaleInstanceDirTest, ALinkInItsPlaceIsRemovedNotFollowed) {
  std::filesystem::remove_all(InstanceDir());
  Symlink(dir_.path() + "/sockets", InstanceDir());
  WriteFile(dir_.path() + "/sockets/kept", "x");
  Activate(1, "A", Socket("a"));
  SyncResult r = Sync();
  ASSERT_TRUE(r.problems.empty());
  EXPECT_FALSE(std::filesystem::is_symlink(InstanceDir()));
  EXPECT_TRUE(std::filesystem::exists(dir_.path() + "/sockets/kept"));
}

TEST_F(StaleInstanceDirTest, TheUsersOwnIsKept) {
  host_.user_id = [](const std::string&) -> std::optional<uid_t> {
    return geteuid();
  };
  Activate(1, "A", Socket("a"));
  SyncResult r = Sync();
  ASSERT_TRUE(r.problems.empty());
  EXPECT_TRUE(std::filesystem::exists(InstanceDir() + "/activation.modem"));
}

TEST_F(StaleInstanceDirTest, KeptWhileTheInstanceRuns) {
  host_.user_id = [](const std::string&) -> std::optional<uid_t> {
    return geteuid();
  };
  Activate(1, "A", Socket("a"));
  ASSERT_TRUE(Sync().problems.empty());
  const int fd = Hold("instance-1.modem");
  host_.user_id = [](const std::string&) -> std::optional<uid_t> {
    return geteuid() + 1;
  };
  SyncResult r = Sync();
  EXPECT_TRUE(r.problems.empty());
  EXPECT_TRUE(std::filesystem::exists(InstanceDir() + "/activation.modem"));
  EXPECT_TRUE(Contains(r.warnings, {InstanceDir(), "left in place",
                                    "stop instance 1"}));
  close(fd);
}

}  // namespace
}  // namespace cuttlefish::dispatch
