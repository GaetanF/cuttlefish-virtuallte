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

// The modem binary runs sandboxed through its whole life: startup, the SIM
// profile and operator list reads, an AT exchange, the call audio state
// connection, the MBIM device open, and the STOP request with its nvram save.
// A system call missing from the allow-list kills it with SIGSYS, which these
// tests report.
//
// Skipped, with the reason, when the kernel has no Landlock or this process
// cannot load a seccomp filter, unless CFVL_SANDBOX_TESTS_REQUIRED=1.

#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <seccomp.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "json/json.h"

#include "sandbox/modem_sandbox.h"

namespace cuttlefish::sandbox {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr auto kTimeout = 20s;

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

std::optional<std::string> SandboxUnavailable() {
  const int abi = LandlockAbi();
  if (abi < kMinLandlockAbi) {
    return "Landlock is unavailable on this kernel (" + std::to_string(abi) +
           ")";
  }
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
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return "this process cannot load a seccomp filter";
  }
  return std::nullopt;
}

bool WaitReadable(int fd, std::chrono::milliseconds timeout) {
  pollfd p{fd, POLLIN, 0};
  return poll(&p, 1, static_cast<int>(timeout.count())) == 1;
}

sockaddr_un UnixAddress(const std::string& path, socklen_t* length) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  *length = sizeof(addr);
  return addr;
}

int ListenUnix(const std::string& path, int type) {
  int fd = socket(AF_UNIX, type, 0);
  socklen_t length;
  sockaddr_un addr = UnixAddress(path, &length);
  EXPECT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&addr), length), 0);
  EXPECT_EQ(listen(fd, 4), 0);
  return fd;
}

// A running modem, its output collected by a thread.
class ModemProcess {
 public:
  ModemProcess(std::vector<std::string> args, std::vector<std::string> env) {
    std::vector<std::string> argv_strings{CFVL_MODEM_BINARY};
    argv_strings.insert(argv_strings.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (auto& arg : argv_strings) {
      argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    std::vector<char*> envp;
    for (auto& entry : env) {
      envp.push_back(entry.data());
    }
    envp.push_back(nullptr);

    int out[2];
    EXPECT_EQ(pipe2(out, O_CLOEXEC), 0);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out[1], STDERR_FILENO);
    const int spawned = posix_spawn(&pid_, CFVL_MODEM_BINARY, &actions,
                                    nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    close(out[1]);
    if (spawned != 0) {
      ADD_FAILURE() << "posix_spawn: " << std::strerror(spawned);
      pid_ = -1;
      close(out[0]);
      return;
    }
    reader_ = std::thread([this, fd = out[0]] {
      char buffer[4096];
      ssize_t size;
      while ((size = read(fd, buffer, sizeof(buffer))) > 0) {
        std::lock_guard lock(mutex_);
        output_.append(buffer, static_cast<size_t>(size));
      }
      close(fd);
    });
  }

  ~ModemProcess() {
    if (pid_ > 0 && !status_) {
      kill(pid_, SIGKILL);
      Wait(kTimeout);
    }
    if (reader_.joinable()) {
      reader_.join();
    }
  }

  // The wait status, or nullopt when the modem still runs after |timeout|.
  std::optional<int> Wait(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!status_) {
      int status = 0;
      pid_t done = waitpid(pid_, &status, WNOHANG);
      if (done == pid_) {
        status_ = status;
        break;
      }
      if (std::chrono::steady_clock::now() > deadline) {
        break;
      }
      std::this_thread::sleep_for(20ms);
    }
    return status_;
  }

  std::string Output() {
    if (status_ && reader_.joinable()) {
      reader_.join();
    }
    std::lock_guard lock(mutex_);
    return output_;
  }

 private:
  pid_t pid_ = -1;
  std::optional<int> status_;
  std::thread reader_;
  std::mutex mutex_;
  std::string output_;
};

std::string Describe(std::optional<int> status) {
  if (!status) {
    return "still running";
  }
  if (WIFSIGNALED(*status)) {
    return "killed by signal " + std::to_string(WTERMSIG(*status)) +
           (WTERMSIG(*status) == SIGSYS ? " (SIGSYS: seccomp)" : "");
  }
  return "exit status " + std::to_string(WEXITSTATUS(*status));
}

class SandboxModemTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char dir[] = "/tmp/cfvl-sbx-modem-XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    root_ = fs::canonical(dir);
    // A monitor socket name of its own: test binaries run in parallel.
    host_id_ = 20000 + getpid() % 20000;

    Json::Value config;
    config["root_dir"] = (root_ / "cuttlefish").string();
    config["instances"]["1"]["ril_dns"] = "8.8.8.8";
    config["instances"]["1"]["modem_simulator_host_id"] = host_id_;
    config_file_ = root_ / "cuttlefish_config.json";
    std::ofstream(config_file_) << config;
    instance_dir_ = root_ / "cuttlefish" / "instances" / "cvd-1";
    fs::create_directories(instance_dir_ / "logs");

    // Host artifacts as the farm lays them out: links to the shipped files.
    const fs::path files = root_ / "host" / "etc" / "modem_simulator" / "files";
    fs::create_directories(files);
    for (const auto& entry : fs::directory_iterator(CFVL_MODEM_ETC_FILES_DIR)) {
      fs::create_symlink(entry.path(), files / entry.path().filename());
    }

    fs::create_directories(root_ / "run");
    state_socket_ = root_ / "run" / "call_audio_state.sock";
    state_listener_ =
        ListenUnix(state_socket_.string(), SOCK_SEQPACKET | SOCK_CLOEXEC);
    // The modem channel, as run_cvd passes it: a listening socket.
    at_socket_ = root_ / "run" / "at.sock";
    at_listener_ = ListenUnix(at_socket_.string(), SOCK_STREAM);
  }

  void TearDown() override {
    for (int fd : {state_listener_, at_listener_}) {
      if (fd >= 0) {
        close(fd);
      }
    }
    if (!root_.empty()) {
      fs::remove_all(root_);
    }
  }

  std::vector<std::string> Env(std::vector<std::string> extra = {}) const {
    std::vector<std::string> env = {
        "CUTTLEFISH_CONFIG_FILE=" + config_file_.string(),
        "CUTTLEFISH_INSTANCE=1",
        "HOME=" + root_.string(),
        "ANDROID_HOST_OUT=" + (root_ / "host").string(),
        "MODEM_CALL_AUDIO_STATE_SOCKET=" + state_socket_.string(),
    };
    // An extra entry replaces the default of the same name.
    for (const auto& entry : extra) {
      const std::string key = entry.substr(0, entry.find('=') + 1);
      std::erase_if(env, [&key](const std::string& e) {
        return e.starts_with(key);
      });
      env.push_back(entry);
    }
    return env;
  }

  std::vector<std::string> Args() const {
    return {"-server_fds=" + std::to_string(at_listener_)};
  }

  // The modem connects to the call audio state socket and sends "no call".
  void ExpectCallAudioState() {
    ASSERT_TRUE(WaitReadable(state_listener_, kTimeout))
        << "no call audio state connection";
    int conn = accept4(state_listener_, nullptr, nullptr, SOCK_CLOEXEC);
    ASSERT_GE(conn, 0);
    ASSERT_TRUE(WaitReadable(conn, kTimeout));
    unsigned char message[16];
    ASSERT_EQ(recv(conn, message, sizeof(message), 0), 8);
    EXPECT_EQ(message[0], 1);  // version 1
    EXPECT_EQ(message[4], 0);  // no audio required
    close(conn);
  }

  // Sends |command| on the modem channel and returns what came back up to
  // the final "OK" (or everything after the timeout).
  std::string AtExchange(const std::string& command) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    socklen_t length;
    sockaddr_un addr = UnixAddress(at_socket_.string(), &length);
    EXPECT_EQ(connect(fd, reinterpret_cast<sockaddr*>(&addr), length), 0);
    EXPECT_EQ(write(fd, command.data(), command.size()),
              static_cast<ssize_t>(command.size()));
    std::string answer;
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (answer.find("OK") == std::string::npos &&
           std::chrono::steady_clock::now() < deadline) {
      if (!WaitReadable(fd, 200ms)) {
        continue;
      }
      char buffer[512];
      ssize_t size = read(fd, buffer, sizeof(buffer));
      if (size <= 0) {
        break;
      }
      answer.append(buffer, static_cast<size_t>(size));
    }
    close(fd);
    return answer;
  }

  // The modem binds its monitor socket once every service is set up; the
  // name shows in /proc/net/unix.
  bool WaitForMonitorSocket() {
    const std::string name = "@modem_simulator" + std::to_string(host_id_);
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (std::chrono::steady_clock::now() < deadline) {
      std::ifstream sockets("/proc/net/unix");
      std::string line;
      while (std::getline(sockets, line)) {
        const size_t at = line.find(name);
        if (at != std::string::npos &&
            (at + name.size() == line.size() ||
             line[at + name.size()] == '@')) {
          return true;
        }
      }
      std::this_thread::sleep_for(50ms);
    }
    return false;
  }

  // The exit request run_cvd sends; the modem saves its state and answers.
  std::string Stop() {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string name = "modem_simulator" + std::to_string(host_id_);
    std::memcpy(addr.sun_path + 1, name.data(), name.size());
    // The modem binds the abstract name padded with NULs to the whole
    // sun_path (Fd::SocketLocalServer binds sizeof(sockaddr_un)).
    const socklen_t length = sizeof(addr);
    std::string answer;
    // The monitor socket is the last thing the modem sets up.
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (connect(fd, reinterpret_cast<sockaddr*>(&addr), length) != 0) {
      if (std::chrono::steady_clock::now() > deadline) {
        close(fd);
        return "connect: " + std::string(std::strerror(errno));
      }
      std::this_thread::sleep_for(50ms);
    }
    EXPECT_EQ(write(fd, "STOP", 4), 4);
    if (WaitReadable(fd, kTimeout)) {
      char buffer[16];
      ssize_t size = read(fd, buffer, sizeof(buffer));
      if (size > 0) {
        answer.assign(buffer, static_cast<size_t>(size));
      }
    }
    close(fd);
    return answer;
  }

  fs::path root_;
  fs::path config_file_;
  fs::path instance_dir_;
  fs::path state_socket_;
  fs::path at_socket_;
  int state_listener_ = -1;
  int at_listener_ = -1;
  int host_id_ = 0;
};

TEST_F(SandboxModemTest, RunsSandboxedFromStartToStop) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  ModemProcess modem(Args(), Env());
  ExpectCallAudioState();
  ASSERT_TRUE(WaitForMonitorSocket()) << modem.Output();
  // The IMSI comes from the SIM profile, read through the sandbox.
  const std::string answer = AtExchange("AT+CIMI\r");
  EXPECT_NE(answer.find("OK"), std::string::npos) << answer;
  EXPECT_NE(answer.find_first_of("0123456789"), std::string::npos) << answer;
  // The operator list (numeric_operator.xml) is read through the sandbox.
  const std::string operators = AtExchange("AT+COPS=?\r");
  EXPECT_NE(operators.find("+COPS:"), std::string::npos) << operators;

  EXPECT_EQ(Stop(), "OK");
  const auto status = modem.Wait(kTimeout);
  const std::string output = modem.Output();
  ASSERT_TRUE(status && WIFEXITED(*status) && WEXITSTATUS(*status) == 0)
      << Describe(status) << "\n" << output;
  EXPECT_NE(output.find("Modem sandbox enabled: Landlock ABI"),
            std::string::npos)
      << output;
  // The nvram save on STOP, into the instance directory.
  EXPECT_GT(fs::file_size(instance_dir_ / "modem_nvram.json"), 0u);
}

TEST_F(SandboxModemTest, OpensTheMbimDeviceSandboxed) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  // A pseudo-terminal stands in for the cdc-wdm node: a character device
  // that does not know IOCTL_WDM_MAX_COMMAND, so libmbim falls back to its
  // default message size, as with a node whose sysfs entry it cannot read.
  int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
  ASSERT_GE(master, 0);
  ASSERT_EQ(grantpt(master), 0);
  ASSERT_EQ(unlockpt(master), 0);
  const std::string slave_path = ptsname(master);
  int slave = open(slave_path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  ASSERT_GE(slave, 0);
  termios raw{};
  ASSERT_EQ(tcgetattr(slave, &raw), 0);
  cfmakeraw(&raw);
  ASSERT_EQ(tcsetattr(slave, TCSANOW, &raw), 0);

  ModemProcess modem(Args(), Env({"MODEM_MBIM_DEVICE=" + slave_path}));
  ExpectCallAudioState();
  // libmbim's first message on the node: MBIM_OPEN_MSG (type 1).
  ASSERT_TRUE(WaitReadable(master, kTimeout))
      << Describe(modem.Wait(0ms)) << "\n" << modem.Output();
  unsigned char message[64];
  ssize_t size = read(master, message, sizeof(message));
  ASSERT_GE(size, 12);
  EXPECT_EQ(message[0], 1);
  EXPECT_EQ(message[1] | message[2] | message[3], 0);

  EXPECT_EQ(Stop(), "OK");
  const auto status = modem.Wait(kTimeout);
  const std::string output = modem.Output();
  ASSERT_TRUE(status && WIFEXITED(*status) && WEXITSTATUS(*status) == 0)
      << Describe(status) << "\n" << output;
  EXPECT_NE(output.find("Starting MBIM backend on " + slave_path),
            std::string::npos)
      << output;
  close(slave);
  close(master);
}

TEST_F(SandboxModemTest, KeepsRunningThroughTimeoutsAndReconnects) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  // An MBIM node that never answers: libmbim's open times out after the
  // backend's 10 s, on GLib's threads, under the sandbox.
  int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
  ASSERT_GE(master, 0);
  ASSERT_EQ(grantpt(master), 0);
  ASSERT_EQ(unlockpt(master), 0);
  const std::string slave_path = ptsname(master);
  int slave = open(slave_path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  ASSERT_GE(slave, 0);
  termios raw{};
  ASSERT_EQ(tcgetattr(slave, &raw), 0);
  cfmakeraw(&raw);
  ASSERT_EQ(tcsetattr(slave, TCSANOW, &raw), 0);

  ModemProcess modem(Args(), Env({"MODEM_MBIM_DEVICE=" + slave_path}));
  // The call audio state: the first connection is dropped by the frontend;
  // the modem notices on a heartbeat and connects again.
  ExpectCallAudioState();
  ExpectCallAudioState();
  ASSERT_TRUE(WaitForMonitorSocket()) << modem.Output();

  const auto deadline = std::chrono::steady_clock::now() + 15s;
  while (std::chrono::steady_clock::now() < deadline) {
    // AT commands the MBIM modem answers while it is unavailable.
    EXPECT_FALSE(AtExchange("AT+CSQ\r").empty());
    ASSERT_FALSE(modem.Wait(1s).has_value())
        << Describe(modem.Wait(0ms)) << "\n" << modem.Output();
  }

  EXPECT_EQ(Stop(), "OK");
  const auto status = modem.Wait(kTimeout);
  const std::string output = modem.Output();
  ASSERT_TRUE(status && WIFEXITED(*status) && WEXITSTATUS(*status) == 0)
      << Describe(status) << "\n" << output;
  EXPECT_GT(fs::file_size(instance_dir_ / "modem_nvram.json"), 0u);
  close(slave);
  close(master);
}

TEST_F(SandboxModemTest, OffRunsUnsandboxedWithOneWarning) {
  ModemProcess modem(Args(), Env({"CFVL_MODEM_SANDBOX=off"}));
  ExpectCallAudioState();
  EXPECT_EQ(Stop(), "OK");
  const auto status = modem.Wait(kTimeout);
  const std::string output = modem.Output();
  ASSERT_TRUE(status && WIFEXITED(*status) && WEXITSTATUS(*status) == 0)
      << Describe(status) << "\n" << output;
  const std::string warning = "Modem sandbox disabled (CFVL_MODEM_SANDBOX=off)";
  const size_t first = output.find(warning);
  EXPECT_NE(first, std::string::npos) << output;
  EXPECT_EQ(output.find(warning, first + 1), std::string::npos) << output;
  EXPECT_EQ(output.find("Modem sandbox enabled"), std::string::npos) << output;
}

TEST_F(SandboxModemTest, InvalidModeIsRefused) {
  for (const char* value : {"on", "", "0"}) {
    ModemProcess modem(Args(),
                       Env({std::string("CFVL_MODEM_SANDBOX=") + value}));
    const auto status = modem.Wait(kTimeout);
    const std::string output = modem.Output();
    ASSERT_TRUE(status && WIFEXITED(*status)) << Describe(status) << output;
    EXPECT_EQ(WEXITSTATUS(*status), 2) << output;
    EXPECT_NE(output.find("CFVL_MODEM_SANDBOX must be unset"),
              std::string::npos)
        << output;
  }
}

TEST_F(SandboxModemTest, NonCanonicalMbimDeviceIsRefused) {
  ModemProcess modem(Args(), Env({"MODEM_MBIM_DEVICE=/dev//null"}));
  const auto status = modem.Wait(kTimeout);
  const std::string output = modem.Output();
  ASSERT_TRUE(status && WIFEXITED(*status)) << Describe(status) << output;
  EXPECT_EQ(WEXITSTATUS(*status), 2) << output;
  EXPECT_NE(output.find("MODEM_MBIM_DEVICE must name an existing canonical"),
            std::string::npos)
      << output;
}

TEST_F(SandboxModemTest, SharedCallAudioStateDirectoryIsRefused) {
  ModemProcess modem(Args(), Env({"MODEM_CALL_AUDIO_STATE_SOCKET=/tmp/s"}));
  const auto status = modem.Wait(kTimeout);
  const std::string output = modem.Output();
  ASSERT_TRUE(status && WIFEXITED(*status)) << Describe(status) << output;
  EXPECT_EQ(WEXITSTATUS(*status), 2) << output;
  EXPECT_NE(output.find("MODEM_CALL_AUDIO_STATE_SOCKET must be"),
            std::string::npos)
      << output;
}

}  // namespace
}  // namespace cuttlefish::sandbox
