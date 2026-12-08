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

// The sandbox applied to a real process (the sandbox_probe helper): what it
// still allows, what it denies with EACCES, and what kills the process. Each
// case runs at the kernel's Landlock ABI and at the ABIs of older kernels the
// modem supports (Debian 12's 6.1 has ABI 2, Debian 13's 6.12 has ABI 6).
//
// The cases are skipped, with the reason, when the kernel has no Landlock or
// does not let this process load a seccomp filter (some container runtimes),
// unless CFVL_SANDBOX_TESTS_REQUIRED=1, where they fail.

#include <fcntl.h>
#include <gtest/gtest.h>
#include <seccomp.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "sandbox/modem_sandbox.h"

extern char** environ;

namespace cuttlefish::sandbox {
namespace {

namespace fs = std::filesystem;

struct Outcome {
  std::optional<int> exit_status;  // set when the process exited
  std::optional<int> signal;       // set when a signal killed it
  std::string output;
};

Outcome RunProbe(const std::vector<std::string>& args) {
  std::vector<std::string> argv_strings{CFVL_SANDBOX_PROBE};
  argv_strings.insert(argv_strings.end(), args.begin(), args.end());
  std::vector<char*> argv;
  for (auto& arg : argv_strings) {
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);

  int out[2];
  EXPECT_EQ(pipe2(out, O_CLOEXEC), 0);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, out[1], STDERR_FILENO);
  pid_t pid = -1;
  const int spawned = posix_spawn(&pid, CFVL_SANDBOX_PROBE, &actions, nullptr,
                                  argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  close(out[1]);
  Outcome outcome;
  if (spawned != 0) {
    ADD_FAILURE() << "posix_spawn: " << std::strerror(spawned);
    close(out[0]);
    return outcome;
  }
  char buffer[1024];
  ssize_t size;
  while ((size = read(out[0], buffer, sizeof(buffer))) > 0) {
    outcome.output.append(buffer, static_cast<size_t>(size));
  }
  close(out[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  if (WIFEXITED(status)) {
    outcome.exit_status = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    outcome.signal = WTERMSIG(status);
  }
  return outcome;
}

// Whether this process may load a seccomp filter: a child loads one that
// allows everything.
std::optional<std::string> SeccompUnavailable() {
  pid_t pid = fork();
  if (pid == 0) {
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
      _exit(1);
    }
    scmp_filter_ctx ctx = seccomp_init(SCMP_ACT_ALLOW);
    _exit(ctx && seccomp_load(ctx) == 0 ? 0 : 2);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    return std::nullopt;
  }
  return "this process cannot load a seccomp filter (no_new_privs or "
         "seccomp() refused)";
}

std::string ExitDescription(const Outcome& outcome) {
  return "exit " +
         (outcome.exit_status ? std::to_string(*outcome.exit_status)
                              : std::string("-")) +
         ", signal " +
         (outcome.signal ? std::to_string(*outcome.signal) : std::string("-")) +
         ", output: " + outcome.output;
}

// The Landlock ABI to run at: the kernel's own, and those of the oldest
// kernels supported, when this kernel is at least as new.
constexpr int kKernelAbi = 1 << 30;

// scripts/test.sh sets CFVL_SANDBOX_TESTS_REQUIRED=1 when the container
// runs natively: there a kernel without the sandbox is a failure, not a
// reason to skip.
bool SandboxRequired() {
  const char* required = std::getenv("CFVL_SANDBOX_TESTS_REQUIRED");
  return required && std::string(required) == "1";
}

#define SKIP_UNLESS_REQUIRED(reason)                                     \
  do {                                                                   \
    if (SandboxRequired()) {                                             \
      FAIL() << (reason) << " (CFVL_SANDBOX_TESTS_REQUIRED=1)";          \
    }                                                                    \
    GTEST_SKIP() << (reason);                                            \
  } while (0)

class SandboxApplyTest : public ::testing::TestWithParam<int> {
 protected:
  void SetUp() override {
    const int abi = LandlockAbi();
    if (abi < kMinLandlockAbi) {
      SKIP_UNLESS_REQUIRED("Landlock is unavailable on this kernel (" +
                           std::to_string(abi) + ": " +
                           std::strerror(-abi) + ")");
    }
    if (auto reason = SeccompUnavailable()) {
      SKIP_UNLESS_REQUIRED(*reason);
    }
    if (GetParam() != kKernelAbi && GetParam() > abi) {
      GTEST_SKIP() << "the kernel's Landlock ABI is " << abi << ", below "
                   << GetParam();
    }
    char dir[] = "/tmp/cfvl-sbx-apply-XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    root_ = fs::canonical(dir);
    fs::create_directories(root_ / "instance" / "logs");
    fs::create_directories(root_ / "outside");
    fs::create_directories(root_ / "run");
    std::ofstream(root_ / "config.json") << "{}";
    std::ofstream(root_ / "outside" / "existing") << "data";
  }

  void TearDown() override {
    if (!root_.empty()) {
      fs::remove_all(root_);
    }
  }

  std::vector<std::string> Args(std::vector<std::string> action) const {
    std::vector<std::string> args = {
        "--abi=" + std::to_string(GetParam()),
        "--config=" + (root_ / "config.json").string(),
        "--instance=" + (root_ / "instance").string(),
    };
    args.insert(args.end(), action.begin(), action.end());
    return args;
  }

  // The probe ran, the sandbox applied, and the action failed with |error|.
  void ExpectErrno(const Outcome& outcome, const char* error) {
    EXPECT_EQ(outcome.exit_status, 1) << ExitDescription(outcome);
    EXPECT_EQ(outcome.output, std::string("errno ") + error + "\n")
        << ExitDescription(outcome);
  }
  void ExpectOk(const Outcome& outcome) {
    EXPECT_EQ(outcome.exit_status, 0) << ExitDescription(outcome);
    EXPECT_EQ(outcome.output, "ok\n") << ExitDescription(outcome);
  }
  void ExpectKilledBySeccomp(const Outcome& outcome) {
    EXPECT_FALSE(outcome.exit_status.has_value()) << ExitDescription(outcome);
    EXPECT_EQ(outcome.signal, SIGSYS) << ExitDescription(outcome);
  }

  // A listening SEQPACKET socket at |path|, as the WebRTC frontend's.
  int Listen(const fs::path& path) {
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    EXPECT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    EXPECT_EQ(listen(fd, 4), 0);
    return fd;
  }

  fs::path root_;
};

TEST_P(SandboxApplyTest, Applies) {
  ExpectOk(RunProbe(Args({"none"})));
}

TEST_P(SandboxApplyTest, WriteOutsideTheInstanceIsDenied) {
  const std::string target = (root_ / "outside" / "new").string();
  // The same write succeeds without the sandbox.
  auto unsandboxed = RunProbe(
      {"--no-sandbox", "--config=x", "--instance=x", "write", target});
  ExpectOk(unsandboxed);
  fs::remove(target);

  ExpectErrno(RunProbe(Args({"write", target})), "EACCES");
  EXPECT_FALSE(fs::exists(target));
  ExpectErrno(
      RunProbe(Args({"write", (root_ / "outside" / "existing").string()})),
      "EACCES");
  ExpectErrno(RunProbe(Args({"read", (root_ / "outside" / "existing").string()})),
              "EACCES");
}

TEST_P(SandboxApplyTest, ConfigIsReadOnly) {
  const std::string config = (root_ / "config.json").string();
  ExpectOk(RunProbe(Args({"read", config})));
  ExpectErrno(RunProbe(Args({"write", config})), "EACCES");
}

TEST_P(SandboxApplyTest, InstanceDirectoryIsWritable) {
  // nvram and SIM profile saves: create, then truncate and rewrite.
  const std::string nvram = (root_ / "instance" / "modem_nvram.json").string();
  ExpectOk(RunProbe(Args({"write", nvram})));
  ExpectOk(RunProbe(Args({"write", nvram})));
  ExpectOk(RunProbe(Args({"read", nvram})));
  // But not every change: making a directory is not allowed at all.
  ExpectKilledBySeccomp(
      RunProbe(Args({"mkdir", (root_ / "instance" / "d").string()})));
  EXPECT_FALSE(fs::exists(root_ / "instance" / "d"));
}

TEST_P(SandboxApplyTest, UnlinkIsKilled) {
  // unlinkat is not in the allow-list, whatever Landlock would say.
  const std::string nvram = (root_ / "instance" / "modem_nvram.json").string();
  std::ofstream(nvram) << "{}";
  ExpectKilledBySeccomp(RunProbe(Args({"unlink", nvram})));
  EXPECT_TRUE(fs::exists(nvram));
}

TEST_P(SandboxApplyTest, MbimDeviceOpensReadWrite) {
  // /dev/null stands in for the cdc-wdm node: a character device.
  ExpectOk(RunProbe(Args({"--mbim=/dev/null", "open-device", "/dev/null"})));
}

TEST_P(SandboxApplyTest, OtherDevicesAreDenied) {
  ExpectErrno(RunProbe(Args({"open-device", "/dev/null"})), "EACCES");
  ExpectErrno(RunProbe(Args({"--mbim=/dev/null", "open-device", "/dev/zero"})),
              "EACCES");
}

TEST_P(SandboxApplyTest, CallAudioStateSocketConnects) {
  const fs::path socket = root_ / "run" / "state.sock";
  int listener = Listen(socket);
  auto outcome = RunProbe(Args({"--socket=" + socket.string(), "connect",
                                socket.string()}));
  ExpectOk(outcome);
  int conn = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
  ASSERT_GE(conn, 0);
  char message[16];
  EXPECT_EQ(recv(conn, message, sizeof(message), MSG_DONTWAIT), 8);
  close(conn);
  close(listener);
}

TEST_P(SandboxApplyTest, ConnectingToOtherUnixSocketsIsNotRestricted) {
  // A documented gap (docs/sandbox.md): Landlock up to ABI 6 does not
  // mediate connect() to a pathname socket, so any socket the user can
  // reach stays reachable.
  const fs::path other = root_ / "outside" / "other.sock";
  int listener = Listen(other);
  ExpectOk(RunProbe(Args({"connect", other.string()})));
  close(listener);
}

TEST_P(SandboxApplyTest, ForbiddenSyscallsKillTheProcess) {
  ExpectKilledBySeccomp(RunProbe(Args({"socket-inet"})));
  ExpectKilledBySeccomp(RunProbe(Args({"ptrace"})));
  ExpectKilledBySeccomp(RunProbe(Args({"fork"})));
  ExpectKilledBySeccomp(RunProbe(Args({"execve"})));
  ExpectKilledBySeccomp(RunProbe(Args({"exec-mapping"})));
  ExpectKilledBySeccomp(RunProbe(Args({"kill-parent"})));
  ExpectKilledBySeccomp(RunProbe(
      Args({"read-only-truncate", (root_ / "config.json").string()})));
  EXPECT_EQ(fs::file_size(root_ / "config.json"), 2u);
}

// The remote-call paths between two modems, over abstract sockets. The real
// modems never reach each other (sandbox_modem_test,
// CallAndSmsBetweenSandboxedModems, which reaches the real peer path with a
// padded name), so the probe runs the client side past the connect, and the
// peer side as well.
TEST_P(SandboxApplyTest, RemoteCallClientPath) {
  const std::string name =
      "cfvl-sbx-remote-client-" + std::to_string(getpid());
  int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path + 1, name.data(), name.size());
  const socklen_t length =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
  ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&addr), length), 0);
  ASSERT_EQ(listen(listener, 4), 0);
  ExpectOk(RunProbe(Args({"remote-client", name})));
  int conn = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
  ASSERT_GE(conn, 0);
  char buffer[64] = {};
  EXPECT_GT(recv(conn, buffer, sizeof(buffer) - 1, MSG_DONTWAIT), 0);
  EXPECT_EQ(std::string(buffer).substr(0, 18), "REM0AT+REMOTECALL=");
  close(conn);
  close(listener);
}

TEST_P(SandboxApplyTest, RemoteCallPeerPath) {
  const std::string name = "cfvl-sbx-remote-peer-" + std::to_string(getpid());
  std::thread client([&name] {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path + 1, name.data(), name.size());
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
               0 &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_EQ(write(fd, "REM0", 4), 4);
    char answer[8] = {};
    EXPECT_EQ(read(fd, answer, sizeof(answer)), 3);
    EXPECT_STREQ(answer, "OK\r");
    close(fd);
  });
  auto outcome = RunProbe(Args({"remote-peer", name}));
  client.join();
  EXPECT_EQ(outcome.exit_status, 0) << ExitDescription(outcome);
  EXPECT_EQ(outcome.output, "listening\nok\n") << ExitDescription(outcome);
}

TEST_P(SandboxApplyTest, GlibLogsWarningsAndCriticals) {
  // GLib's default writer asks whether stderr is the journal (getpeername)
  // on the first message above debug level.
  auto outcome = RunProbe(Args({"glib-log"}));
  EXPECT_EQ(outcome.exit_status, 0) << ExitDescription(outcome);
  for (const char* line :
       {"sandbox probe message", "WARNING **", "sandbox probe warning",
        "CRITICAL **", "value % 2 == 0", "ok\n"}) {
    EXPECT_NE(outcome.output.find(line), std::string::npos)
        << line << "\n" << ExitDescription(outcome);
  }
}

// sendmsg can pass descriptors: allowed only when stderr is the journal,
// for GLib's journal writer. Here stderr is a pipe; --journal=yes stands in
// for a journal, which needs root to set up.
TEST_P(SandboxApplyTest, SendmsgOnlyWhenStderrIsTheJournal) {
  const fs::path path = root_ / "run" / "journal.sock";
  int journal = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  ASSERT_EQ(bind(journal, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
            0);
  ExpectKilledBySeccomp(RunProbe(Args({"sendmsg", path.string()})));
  ExpectKilledBySeccomp(
      RunProbe(Args({"--journal=no", "sendmsg", path.string()})));
  ExpectOk(RunProbe(Args({"--journal=yes", "sendmsg", path.string()})));
  char buffer[64] = {};
  EXPECT_GT(recv(journal, buffer, sizeof(buffer) - 1, MSG_DONTWAIT), 0);
  EXPECT_STREQ(buffer, "MESSAGE=sandbox probe\n");
  close(journal);
}

TEST_P(SandboxApplyTest, ResolvingTheWorkingDirectoryWorks) {
  ExpectOk(RunProbe(Args({"getcwd"})));
}

TEST_P(SandboxApplyTest, YieldingWorks) {
  ExpectOk(RunProbe(Args({"sched-yield"})));
}

TEST_P(SandboxApplyTest, AbortStillRaisesSigabrt) {
  // abort() signals the process itself, which the filter allows.
  auto outcome = RunProbe(Args({"abort"}));
  EXPECT_EQ(outcome.signal, SIGABRT) << ExitDescription(outcome);
}

TEST_P(SandboxApplyTest, RefusesASecondThread) {
  auto outcome = RunProbe(Args({"apply-after-thread"}));
  EXPECT_EQ(outcome.exit_status, 2) << ExitDescription(outcome);
  EXPECT_NE(outcome.output.find("one thread"), std::string::npos)
      << outcome.output;
}

INSTANTIATE_TEST_SUITE_P(LandlockAbi, SandboxApplyTest,
                         ::testing::Values(kKernelAbi, 6, 2),
                         [](const ::testing::TestParamInfo<int>& info) {
                           return info.param == kKernelAbi
                                      ? std::string("Kernel")
                                      : "Abi" + std::to_string(info.param);
                         });

}  // namespace
}  // namespace cuttlefish::sandbox
