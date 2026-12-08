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

// The sandbox's inputs, Landlock rules and seccomp policy, built without
// being applied.

#include <fcntl.h>
#include <gtest/gtest.h>
#include <seccomp.h>
#include <linux/types.h>
#include <linux/usb/cdc-wdm.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include "sandbox/modem_sandbox.h"

namespace cuttlefish::sandbox {
namespace {

namespace fs = std::filesystem;

const LandlockRule* FindRule(const std::vector<LandlockRule>& rules,
                             const std::string& path) {
  auto it = std::find_if(rules.begin(), rules.end(),
                         [&](const LandlockRule& r) { return r.path == path; });
  return it == rules.end() ? nullptr : &*it;
}

const SyscallRule* FindSyscall(const std::vector<SyscallRule>& rules,
                               const std::string& name) {
  auto it = std::find_if(rules.begin(), rules.end(),
                         [&](const SyscallRule& r) { return r.syscall == name; });
  return it == rules.end() ? nullptr : &*it;
}

class SandboxPolicyTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char dir[] = "/tmp/cfvl-sbx-policy-XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    root_ = fs::canonical(dir);
    fs::create_directories(root_ / "instance" / "logs");
    fs::create_directories(root_ / "run");
    fs::permissions(root_ / "run", fs::perms(0755));
    std::ofstream(root_ / "config.json") << "{}";
    inputs_.config_file = root_ / "config.json";
    inputs_.instance_dir = root_ / "instance";
    inputs_.log_files = {root_ / "instance" / "logs" / "launcher.log"};
  }
  void TearDown() override { fs::remove_all(root_); }

  fs::path root_;
  Inputs inputs_;
};

TEST(SandboxModeTest, UnsetIsEnabled) {
  Mode mode = Mode::kDisabled;
  EXPECT_EQ(ParseMode(nullptr, &mode), std::nullopt);
  EXPECT_EQ(mode, Mode::kEnabled);
}

TEST(SandboxModeTest, OffIsDisabled) {
  Mode mode = Mode::kEnabled;
  EXPECT_EQ(ParseMode("off", &mode), std::nullopt);
  EXPECT_EQ(mode, Mode::kDisabled);
}

TEST(SandboxModeTest, AnyOtherValueIsAnError) {
  for (const char* value : {"", "on", "OFF", "0", "false", "off "}) {
    Mode mode = Mode::kEnabled;
    auto error = ParseMode(value, &mode);
    ASSERT_TRUE(error.has_value()) << value;
    EXPECT_NE(error->find("CFVL_MODEM_SANDBOX"), std::string::npos) << *error;
  }
}

TEST_F(SandboxPolicyTest, ValidInputsPass) {
  inputs_.mbim_device = "/dev/null";
  inputs_.call_audio_state_socket = (root_ / "run" / "state.sock").string();
  EXPECT_EQ(ValidateInputs(inputs_), std::nullopt);
}

TEST_F(SandboxPolicyTest, MbimDeviceMustBeCanonicalCharacterDevice) {
  for (const std::string& device : std::vector<std::string>{
           "dev/null", "/dev//null", "/dev/./null", "/dev/../dev/null",
        "/dev/null/", "/proc/self/fd/0", "/dev/does-not-exist",
        (root_ / "config.json").string()}) {
    inputs_.mbim_device = device;
    auto error = ValidateInputs(inputs_);
    ASSERT_TRUE(error.has_value()) << device;
    EXPECT_NE(error->find("MODEM_MBIM_DEVICE"), std::string::npos) << *error;
  }
}

TEST_F(SandboxPolicyTest, CallAudioStateSocketMustBeInADirectoryOfItsOwn) {
  for (const std::string& socket : std::vector<std::string>{
           "/state.sock", "/tmp/state.sock", "/run/state.sock",
        "/var/run/state.sock", "/var/tmp/state.sock", "/dev/shm/state.sock",
        "/dev/state.sock", "/proc/state.sock", "/sys/state.sock",
        (root_ / "run" / ".." / "state.sock").string(),
        (root_ / "run//state.sock").string()}) {
    inputs_.call_audio_state_socket = socket;
    auto error = ValidateInputs(inputs_);
    ASSERT_TRUE(error.has_value()) << socket;
    EXPECT_NE(error->find("MODEM_CALL_AUDIO_STATE_SOCKET"), std::string::npos)
        << *error;
  }
}

TEST_F(SandboxPolicyTest, CallAudioStateDirectoryMustBeOwnedAndPrivate) {
  // World-writable, even with the sticky bit.
  fs::create_directories(root_ / "open");
  fs::permissions(root_ / "open", fs::perms(01777));
  // A link to a directory that would pass, as the directory or above it.
  fs::create_directory_symlink(root_ / "run", root_ / "link");
  fs::create_directories(root_ / "run" / "sub");
  std::vector<std::string> refused = {
      (root_ / "open" / "state.sock").string(),
      (root_ / "link" / "state.sock").string(),
      (root_ / "link" / "sub" / "state.sock").string(),
      (root_ / "missing" / "state.sock").string(),
      (root_ / "config.json" / "state.sock").string(),
  };
  if (geteuid() != 0) {
    refused.push_back("/usr/state.sock");  // owned by root
  }
  for (const auto& socket : refused) {
    inputs_.call_audio_state_socket = socket;
    auto error = ValidateInputs(inputs_);
    ASSERT_TRUE(error.has_value()) << socket;
    EXPECT_NE(error->find("owned by the modem's user"), std::string::npos)
        << *error;
  }
  // Group-writable is the owner's choice.
  fs::permissions(root_ / "run", fs::perms(0770));
  inputs_.call_audio_state_socket = (root_ / "run" / "state.sock").string();
  EXPECT_EQ(ValidateInputs(inputs_), std::nullopt);
}

TEST_F(SandboxPolicyTest, InstanceDirectoryMustExistAndNotBeShared) {
  for (const std::string& dir : std::vector<std::string>{"", "relative", "/tmp", "/", "/tmp/../tmp",
                          (root_ / "missing").string()}) {
    inputs_.instance_dir = dir;
    EXPECT_TRUE(ValidateInputs(inputs_).has_value()) << dir;
  }
}

TEST_F(SandboxPolicyTest, ConfigFileMustExist) {
  inputs_.config_file = (root_ / "missing.json").string();
  EXPECT_TRUE(ValidateInputs(inputs_).has_value());
}

TEST_F(SandboxPolicyTest, RulesCoverTheModemsFiles) {
  inputs_.mbim_device = "/dev/null";
  inputs_.host_files = {"/etc/timezone"};
  const auto rules = BuildLandlockRules(inputs_);

  const auto* config = FindRule(rules, inputs_.config_file);
  ASSERT_NE(config, nullptr);
  EXPECT_EQ(config->access, access::kReadFile);
  EXPECT_TRUE(config->required);

  const auto* instance = FindRule(rules, inputs_.instance_dir);
  ASSERT_NE(instance, nullptr);
  EXPECT_TRUE(instance->required);
  // Nothing lists it: no READ_DIR, as getdents64 is not allowed.
  EXPECT_EQ(instance->access, access::kReadFile | access::kWriteFile |
                                  access::kMakeReg | access::kTruncate);

  const auto* log = FindRule(rules, inputs_.log_files[0]);
  ASSERT_NE(log, nullptr);
  EXPECT_EQ(log->access, access::kWriteFile);

  const auto* mbim = FindRule(rules, "/dev/null");
  ASSERT_NE(mbim, nullptr);
  EXPECT_TRUE(mbim->required);
  EXPECT_EQ(mbim->access,
            access::kReadFile | access::kWriteFile | access::kIoctlDev);

  const auto* timezone = FindRule(rules, "/etc/timezone");
  ASSERT_NE(timezone, nullptr);
  EXPECT_EQ(timezone->access, access::kReadFile);
  EXPECT_FALSE(timezone->required);
}

TEST_F(SandboxPolicyTest, NoRuleGrantsMoreThanItsPurpose) {
  inputs_.mbim_device = "/dev/null";
  inputs_.call_audio_state_socket = (root_ / "run" / "state.sock").string();
  const uint64_t never = access::kExecute | access::kRemoveDir |
                         access::kRemoveFile | access::kMakeChar |
                         access::kMakeDir | access::kMakeSock |
                         access::kMakeFifo | access::kMakeBlock |
                         access::kMakeSym | access::kRefer;
  for (const auto& rule : BuildLandlockRules(inputs_)) {
    EXPECT_EQ(rule.access & never, 0u) << rule.path;
    // The call audio state socket is reached with connect(), which no
    // filesystem right covers, so it has no rule.
    EXPECT_NE(rule.path, inputs_.call_audio_state_socket);
  }
  // No rule for the root, /etc, /dev, /tmp, /home or /usr as a whole.
  for (const char* broad : {"/", "/etc", "/dev", "/tmp", "/home", "/usr"}) {
    EXPECT_EQ(FindRule(BuildLandlockRules(inputs_), broad), nullptr) << broad;
  }
}

TEST_F(SandboxPolicyTest, EtcFilesAreAllowedAtTheirLinkTargets) {
  // A host artifacts tree of links, as the farm builds it.
  const fs::path etc = root_ / "host" / "etc" / "modem_simulator";
  fs::create_directories(etc / "files");
  for (const auto& entry : fs::directory_iterator(CFVL_MODEM_ETC_FILES_DIR)) {
    fs::create_symlink(entry.path(), etc / "files" / entry.path().filename());
  }
  inputs_.modem_etc_dir = etc.string();
  const auto rules = BuildLandlockRules(inputs_);

  size_t shipped = 0;
  for (const auto& entry : fs::directory_iterator(CFVL_MODEM_ETC_FILES_DIR)) {
    ++shipped;
    const auto* rule = FindRule(rules, fs::canonical(entry.path()).string());
    ASSERT_NE(rule, nullptr) << entry.path();
    EXPECT_EQ(rule->access, access::kReadFile);
    EXPECT_FALSE(rule->required);
  }
  EXPECT_GE(shipped, 2u);  // numeric_operator.xml and the SIM profiles
  EXPECT_NE(FindRule(rules, fs::canonical(fs::path(CFVL_MODEM_ETC_FILES_DIR) /
                                          "numeric_operator.xml")
                                .string()),
            nullptr);
  // The directory of links is not itself readable as a whole.
  EXPECT_EQ(FindRule(rules, etc.string()), nullptr);
}

TEST_F(SandboxPolicyTest, MissingEtcDirectoryAddsNoRule) {
  inputs_.modem_etc_dir = (root_ / "nothing").string();
  const auto with = BuildLandlockRules(inputs_);
  inputs_.modem_etc_dir.clear();
  EXPECT_EQ(with.size(), BuildLandlockRules(inputs_).size());
}

TEST(SandboxAbiTest, HandledRightsGrowWithTheAbi) {
  EXPECT_EQ(HandledFsAccess(0), 0u);
  EXPECT_EQ(HandledFsAccess(1), (1u << 13) - 1);
  EXPECT_EQ(HandledFsAccess(2), (1u << 14) - 1);
  EXPECT_EQ(HandledFsAccess(3), (1u << 15) - 1);
  EXPECT_EQ(HandledFsAccess(4), (1u << 15) - 1);
  EXPECT_EQ(HandledFsAccess(5), (1u << 16) - 1);
  EXPECT_EQ(HandledFsAccess(10), (1u << 16) - 1);
}

TEST(SandboxSyscallTest, IoctlsAreTcgetsAndWdmMaxCommand) {
  const auto ioctls = AllowedIoctls();
  EXPECT_EQ(std::set<uint64_t>(ioctls.begin(), ioctls.end()),
            (std::set<uint64_t>{TCGETS, IOCTL_WDM_MAX_COMMAND}));

  const auto rules = BuildSyscallPolicy(getpid(), false);
  const auto* ioctl = FindSyscall(rules, "ioctl");
  ASSERT_NE(ioctl, nullptr);
  std::set<uint64_t> values;
  for (const auto& alternative : ioctl->any_of) {
    ASSERT_EQ(alternative.size(), 1u);
    EXPECT_EQ(alternative[0].arg, 1u);
    // IOCTL_WDM_MAX_COMMAND has bit 31 set: compared on 32 bits.
    EXPECT_EQ(alternative[0].mask, 0xffffffffu);
    values.insert(alternative[0].value);
  }
  EXPECT_EQ(values, (std::set<uint64_t>{TCGETS, IOCTL_WDM_MAX_COMMAND}));
}

TEST(SandboxSyscallTest, PolicyHasTheModemsSyscalls) {
  const auto rules = BuildSyscallPolicy(getpid(), false);
  for (const char* name :
       {"read", "write", "openat", "close", "eventfd2", "ppoll", "pselect6",
        "futex", "clock_gettime", "clock_nanosleep", "socket", "connect",
        "sendto", "accept", "accept4", "bind",
        "listen", "setsockopt", "getsockopt", "clone", "mmap", "mprotect",
        "rt_sigaction", "exit_group", "getrandom", "fcntl", "statx",
        "tgkill", "sched_yield", "getcwd", "getpeername"}) {
    EXPECT_NE(FindSyscall(rules, name), nullptr) << name;
  }
  // Legacy calls x86_64 has and arm64 lacks.
  for (const char* name : {"poll", "select", "eventfd", "open", "pipe",
                           "stat", "lstat", "access", "readlink", "time",
                           "creat"}) {
    const auto* rule = FindSyscall(rules, name);
    ASSERT_NE(rule, nullptr) << name;
    EXPECT_TRUE(rule->optional) << name;
  }
}

TEST(SandboxSyscallTest, SendmsgOnlyWhenStderrIsTheJournal) {
  EXPECT_EQ(FindSyscall(BuildSyscallPolicy(getpid(), false), "sendmsg"),
            nullptr);
  const auto journal = BuildSyscallPolicy(getpid(), true);
  const auto* sendmsg = FindSyscall(journal, "sendmsg");
  ASSERT_NE(sendmsg, nullptr);
  EXPECT_TRUE(sendmsg->any_of.empty());
  EXPECT_EQ(CheckSyscallPolicy(journal), std::nullopt);
}

TEST(SandboxSyscallTest, OnlyAJournalPeerIsTheJournal) {
  int pipe_fds[2];
  ASSERT_EQ(pipe(pipe_fds), 0);
  EXPECT_FALSE(FdIsJournal(pipe_fds[1]));
  close(pipe_fds[0]);
  close(pipe_fds[1]);
  EXPECT_FALSE(FdIsJournal(-1));
  // A UNIX socket whose peer is elsewhere than /run/systemd/journal*.
  char dir[] = "/tmp/cfvl-sbx-journal-XXXXXX";
  ASSERT_NE(mkdtemp(dir), nullptr);
  const std::string path = std::string(dir) + "/stdout";
  int server = socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  ASSERT_EQ(bind(server, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  ASSERT_EQ(listen(server, 1), 0);
  int client = socket(AF_UNIX, SOCK_STREAM, 0);
  ASSERT_EQ(connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
            0);
  EXPECT_FALSE(FdIsJournal(client));
  close(client);
  close(server);
  fs::remove_all(dir);
}

TEST(SandboxSyscallTest, PolicyLeavesOutWhatTheModemNeverDoes) {
  const auto rules = BuildSyscallPolicy(getpid(), false);
  for (const char* name :
       {"execve", "execveat", "fork", "vfork", "ptrace", "kill", "bpf",
        "getdents64", "mount", "umount2", "unshare", "setns", "chroot", "pivot_root",
        "mknodat", "symlinkat", "linkat", "renameat", "renameat2",
        "unlinkat", "mkdirat", "fchmodat", "fchownat", "truncate",
        "ftruncate", "process_vm_readv", "process_vm_writev", "perf_event_open",
        "keyctl", "add_key", "userfaultfd", "io_uring_setup", "seccomp",
        "landlock_create_ruleset", "setuid", "setgid", "capset",
        "init_module", "reboot", "personality", "socketpair", "recvmsg",
        "sendmsg", "shutdown", "getuid", "sched_setattr",
        "sched_setscheduler", "setpriority"}) {
    EXPECT_EQ(FindSyscall(rules, name), nullptr) << name;
  }
}

TEST(SandboxSyscallTest, ArgumentsAreRestricted) {
  const int pid = getpid();
  const auto rules = BuildSyscallPolicy(pid, false);

  const auto* socket = FindSyscall(rules, "socket");
  ASSERT_NE(socket, nullptr);
  ASSERT_EQ(socket->any_of.size(), 1u);
  EXPECT_EQ(socket->any_of[0][0].value, static_cast<uint64_t>(AF_UNIX));

  const auto* tgkill = FindSyscall(rules, "tgkill");
  ASSERT_NE(tgkill, nullptr);
  ASSERT_EQ(tgkill->any_of.size(), 1u);
  EXPECT_EQ(tgkill->any_of[0][0].value, static_cast<uint64_t>(pid));

  const auto* clone = FindSyscall(rules, "clone");
  ASSERT_NE(clone, nullptr);
  ASSERT_EQ(clone->any_of.size(), 1u);
  EXPECT_EQ(clone->any_of[0][0].mask, static_cast<uint64_t>(CLONE_THREAD));

  const auto* clone3 = FindSyscall(rules, "clone3");
  ASSERT_NE(clone3, nullptr);
  EXPECT_EQ(clone3->errno_value, ENOSYS);

  const auto* sched_getattr = FindSyscall(rules, "sched_getattr");
  ASSERT_NE(sched_getattr, nullptr);
  EXPECT_EQ(sched_getattr->errno_value, EPERM);

  const auto* setsockopt = FindSyscall(rules, "setsockopt");
  ASSERT_NE(setsockopt, nullptr);
  ASSERT_EQ(setsockopt->any_of.size(), 1u);
  EXPECT_EQ(setsockopt->any_of[0].size(), 2u);  // SOL_SOCKET, SO_REUSEADDR
}

TEST(SandboxSyscallTest, LibseccompAcceptsThePolicy) {
  EXPECT_EQ(CheckSyscallPolicy(BuildSyscallPolicy(getpid(), false)), std::nullopt);
}

TEST(SandboxSyscallTest, EveryRuleResolvesOnBothArchitectures) {
  // The two architectures the package is built for. Mandatory rules exist on
  // both; the optional (legacy) ones exist on x86_64 only.
  for (const auto& rule : BuildSyscallPolicy(getpid(), false)) {
    const int x86_64 = seccomp_syscall_resolve_name_arch(
        SCMP_ARCH_X86_64, rule.syscall.c_str());
    const int aarch64 = seccomp_syscall_resolve_name_arch(
        SCMP_ARCH_AARCH64, rule.syscall.c_str());
    EXPECT_GE(x86_64, 0) << rule.syscall;
    if (rule.optional) {
      EXPECT_LT(aarch64, 0) << rule.syscall;
    } else {
      EXPECT_GE(aarch64, 0) << rule.syscall;
    }
  }
}

TEST(SandboxSyscallTest, UnknownMandatorySyscallIsAnError) {
  auto rules = BuildSyscallPolicy(getpid(), false);
  rules.push_back({"no_such_syscall", {}, std::nullopt, false});
  EXPECT_TRUE(CheckSyscallPolicy(rules).has_value());
  rules.back().optional = true;
  EXPECT_EQ(CheckSyscallPolicy(rules), std::nullopt);
}

}  // namespace
}  // namespace cuttlefish::sandbox
