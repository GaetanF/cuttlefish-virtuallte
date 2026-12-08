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
// connection, the MBIM device open, a responding MBIM modem with a voice
// indication, a malformed MBIM message, a call and an SMS between two
// modems, and the STOP request with its nvram save and MBIM close.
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

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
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
  // |cwd|: the working directory, the test's own when empty.
  ModemProcess(std::vector<std::string> args, std::vector<std::string> env,
               const std::string& cwd = "") {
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
    if (!cwd.empty()) {
      posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
    }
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

// An AT connection to a modem channel, kept open to see unsolicited lines.
class AtSession {
 public:
  explicit AtSession(const fs::path& socket) {
    fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    socklen_t length;
    sockaddr_un addr = UnixAddress(socket.string(), &length);
    EXPECT_EQ(connect(fd_, reinterpret_cast<sockaddr*>(&addr), length), 0)
        << std::strerror(errno);
  }
  ~AtSession() { close(fd_); }
  AtSession(const AtSession&) = delete;
  AtSession& operator=(const AtSession&) = delete;

  void Send(const std::string& text) {
    EXPECT_EQ(write(fd_, text.data(), text.size()),
              static_cast<ssize_t>(text.size()));
  }

  // Everything read until |needle| shows (or the timeout); what is read
  // after it stays for the next call.
  std::string ReadUntil(const std::string& needle,
                        std::chrono::milliseconds timeout = kTimeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (pending_.find(needle) == std::string::npos &&
           std::chrono::steady_clock::now() < deadline) {
      if (!WaitReadable(fd_, 200ms)) {
        continue;
      }
      char buffer[512];
      ssize_t size = read(fd_, buffer, sizeof(buffer));
      if (size <= 0) {
        break;
      }
      pending_.append(buffer, static_cast<size_t>(size));
    }
    const size_t at = pending_.find(needle);
    if (at == std::string::npos) {
      return std::exchange(pending_, std::string());
    }
    std::string done = pending_.substr(0, at + needle.size());
    pending_.erase(0, at + needle.size());
    return done;
  }

 private:
  int fd_ = -1;
  std::string pending_;
};

// One modem instance's files and sockets: its config, instance directory,
// host artifacts, call audio state listener and modem channel.
class ModemInstance {
 public:
  // |relative_root|: the config's root_dir is relative to root(), which the
  // modem must then run in.
  explicit ModemInstance(int host_id, bool relative_root = false)
      : host_id_(host_id) {
    char dir[] = "/tmp/cfvl-sbx-modem-XXXXXX";
    if (!mkdtemp(dir)) {
      ADD_FAILURE() << "mkdtemp: " << std::strerror(errno);
      return;
    }
    root_ = fs::canonical(dir);

    Json::Value config;
    config["root_dir"] =
        relative_root ? "cuttlefish" : (root_ / "cuttlefish").string();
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

  ~ModemInstance() {
    for (int fd : {state_listener_, at_listener_}) {
      if (fd >= 0) {
        close(fd);
      }
    }
    if (!root_.empty()) {
      fs::remove_all(root_);
    }
  }
  ModemInstance(const ModemInstance&) = delete;
  ModemInstance& operator=(const ModemInstance&) = delete;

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

  // The modem's call audio state connection, and the state it sent first
  // (1: audio required, 0: not), or -1 on failure.
  int AcceptCallAudioState(int* state) {
    *state = -1;
    if (!WaitReadable(state_listener_, kTimeout)) {
      ADD_FAILURE() << "no call audio state connection";
      return -1;
    }
    int conn = accept4(state_listener_, nullptr, nullptr, SOCK_CLOEXEC);
    if (conn < 0) {
      ADD_FAILURE() << "accept4: " << std::strerror(errno);
      return -1;
    }
    *state = NextCallAudioState(conn, kTimeout);
    return conn;
  }

  // The next state message on |conn|: version 1, 8 bytes.
  static int NextCallAudioState(int conn, std::chrono::milliseconds timeout) {
    if (!WaitReadable(conn, timeout)) {
      return -1;
    }
    unsigned char message[16];
    if (recv(conn, message, sizeof(message), 0) != 8 || message[0] != 1) {
      return -1;
    }
    return message[4];
  }

  // The modem connects to the call audio state socket and sends "no call".
  void ExpectCallAudioState() {
    int state = -1;
    int conn = AcceptCallAudioState(&state);
    EXPECT_EQ(state, 0);  // no audio required
    if (conn >= 0) {
      close(conn);
    }
  }

  // Sends |command| on the modem channel and returns what came back up to
  // the final "OK" (or everything after the timeout).
  std::string AtExchange(const std::string& command) {
    AtSession session(at_socket_);
    session.Send(command);
    return session.ReadUntil("OK");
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
  // run_cvd connects with the name's own length and is refused; this
  // connects as the modem binds.
  // A connection to the modem's monitor socket, or -1 with errno.
  int ConnectMonitor() {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string name = "modem_simulator" + std::to_string(host_id_);
    std::memcpy(addr.sun_path + 1, name.data(), name.size());
    // The modem binds the abstract name padded with NULs to the whole
    // sun_path (Fd::SocketLocalServer binds sizeof(sockaddr_un)).
    const socklen_t length = sizeof(addr);
    // The monitor socket is the last thing the modem sets up.
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (connect(fd, reinterpret_cast<sockaddr*>(&addr), length) != 0) {
      if (std::chrono::steady_clock::now() > deadline) {
        const int error = errno;
        close(fd);
        errno = error;
        return -1;
      }
      std::this_thread::sleep_for(50ms);
    }
    return fd;
  }

  std::string Stop() {
    const int fd = ConnectMonitor();
    if (fd < 0) {
      return "connect: " + std::string(std::strerror(errno));
    }
    std::string answer;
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

  const fs::path& root() const { return root_; }
  const fs::path& instance_dir() const { return instance_dir_; }
  const fs::path& at_socket() const { return at_socket_; }

 private:
  int host_id_ = 0;
  fs::path root_;
  fs::path config_file_;
  fs::path instance_dir_;
  fs::path state_socket_;
  fs::path at_socket_;
  int state_listener_ = -1;
  int at_listener_ = -1;
};

// A pseudo-terminal standing in for the cdc-wdm node: a character device
// that does not know IOCTL_WDM_MAX_COMMAND, so libmbim falls back to its
// default message size, as with a node whose sysfs entry it cannot read.
class MbimPty {
 public:
  MbimPty() {
    master_ = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master_ < 0 || grantpt(master_) != 0 || unlockpt(master_) != 0) {
      ADD_FAILURE() << "pseudo-terminal: " << std::strerror(errno);
      return;
    }
    slave_path_ = ptsname(master_);
    slave_ = open(slave_path_.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
    termios raw{};
    if (slave_ < 0 || tcgetattr(slave_, &raw) != 0) {
      ADD_FAILURE() << slave_path_ << ": " << std::strerror(errno);
      return;
    }
    cfmakeraw(&raw);
    EXPECT_EQ(tcsetattr(slave_, TCSANOW, &raw), 0);
  }
  ~MbimPty() {
    if (slave_ >= 0) {
      close(slave_);
    }
    if (master_ >= 0) {
      close(master_);
    }
  }
  MbimPty(const MbimPty&) = delete;
  MbimPty& operator=(const MbimPty&) = delete;

  int master() const { return master_; }
  const std::string& path() const { return slave_path_; }

 private:
  int master_ = -1;
  int slave_ = -1;
  std::string slave_path_;
};

// MBIM on the wire (MBIM 1.0, little-endian).
constexpr uint32_t kMbimOpen = 1;
constexpr uint32_t kMbimClose = 2;
constexpr uint32_t kMbimCommand = 3;
constexpr uint32_t kMbimOpenDone = 0x80000001;
constexpr uint32_t kMbimCloseDone = 0x80000002;
constexpr uint32_t kMbimCommandDone = 0x80000003;
constexpr uint32_t kMbimIndicateStatus = 0x80000007;
constexpr uint32_t kMbimStatusSuccess = 0;
constexpr uint32_t kMbimStatusNoDeviceSupport = 9;
constexpr uint32_t kCommandQuery = 0;

using Uuid = std::array<uint8_t, 16>;
constexpr Uuid kBasicConnect = {0xa2, 0x89, 0xcc, 0x33, 0xbc, 0xbb,
                                0x8b, 0x4f, 0xb6, 0xb0, 0x13, 0x3e,
                                0xc2, 0xaa, 0xe6, 0xdf};
// The VirtualLTE voice service (src/modem/mbim_voice_codec.h).
constexpr Uuid kVoice = {0x4c, 0x0a, 0x7e, 0x3d, 0x5b, 0x61, 0x4f, 0x0e,
                         0x9d, 0x2a, 0x6b, 0x8f, 0x13, 0xc5, 0xe9, 0xa1};
constexpr uint32_t kCidRadioState = 3;
constexpr uint32_t kCidRegisterState = 9;
constexpr uint32_t kCidPacketService = 10;
constexpr uint32_t kCidDeviceServices = 16;
constexpr uint32_t kVoiceCidCapabilities = 1;
constexpr uint32_t kVoiceCidCallList = 6;

uint32_t GetU32(const std::vector<uint8_t>& data, size_t at) {
  return static_cast<uint32_t>(data[at]) | (data[at + 1] << 8) |
         (data[at + 2] << 16) | (static_cast<uint32_t>(data[at + 3]) << 24);
}

void PutU32(std::vector<uint8_t>& out, uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out.push_back(static_cast<uint8_t>(value >> shift));
  }
}

void PutU64(std::vector<uint8_t>& out, uint64_t value) {
  PutU32(out, static_cast<uint32_t>(value));
  PutU32(out, static_cast<uint32_t>(value >> 32));
}

// A message with its header; the length is filled in.
std::vector<uint8_t> MbimMessage(uint32_t type, uint32_t transaction,
                                 const std::vector<uint8_t>& body) {
  std::vector<uint8_t> out;
  PutU32(out, type);
  PutU32(out, static_cast<uint32_t>(12 + body.size()));
  PutU32(out, transaction);
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

// A one-fragment COMMAND_DONE or INDICATE_STATUS body.
std::vector<uint8_t> ServiceBody(const Uuid& service, uint32_t cid,
                                 std::optional<uint32_t> status,
                                 const std::vector<uint8_t>& information) {
  std::vector<uint8_t> body;
  PutU32(body, 1);  // total fragments
  PutU32(body, 0);  // this fragment
  body.insert(body.end(), service.begin(), service.end());
  PutU32(body, cid);
  if (status) {
    PutU32(body, *status);
  }
  PutU32(body, static_cast<uint32_t>(information.size()));
  body.insert(body.end(), information.begin(), information.end());
  return body;
}

// The VirtualLTE voice CALL_LIST with one call: id 1, mobile originated.
std::vector<uint8_t> CallList(uint32_t state) {
  std::vector<uint8_t> out;
  PutU32(out, 1);   // one call
  PutU32(out, 12);  // its record, after this list
  PutU32(out, 32);  // its size
  PutU32(out, 1);      // call id
  PutU32(out, state);  // 0: active
  PutU32(out, 0);      // mobile originated
  PutU32(out, 0);      // end cause
  PutU32(out, 24);     // number, after the record's fixed part
  PutU32(out, 8);
  for (char c : std::string("1234")) {  // UTF-16LE
    out.push_back(static_cast<uint8_t>(c));
    out.push_back(0);
  }
  return out;
}

// The modem side of the MBIM node, on a thread. It answers the open, the
// queries the backend needs to come up (radio, registration, packet
// service, device services, voice capabilities) and the close; any other
// command gets NO_DEVICE_SUPPORT.
class MbimResponder {
 public:
  enum class Open {
    kDone,       // a valid OPEN_DONE
    kMalformed,  // a 12-byte OPEN_DONE, which libmbim discards with a warning
  };

  MbimResponder(int master, Open open) : master_(master), open_(open) {
    thread_ = std::thread([this] { Run(); });
  }
  ~MbimResponder() {
    stop_ = true;
    thread_.join();
  }
  MbimResponder(const MbimResponder&) = delete;
  MbimResponder& operator=(const MbimResponder&) = delete;

  // Whether the modem has asked for the voice capabilities, after which
  // voice indications reach the call audio notifier.
  bool WaitForVoiceService() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, kTimeout,
                             [this] { return voice_capabilities_; });
  }
  bool WaitForClose() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, kTimeout, [this] { return closed_; });
  }

  void IndicateCallList(uint32_t state) {
    Write(MbimMessage(
        kMbimIndicateStatus, 0,
        ServiceBody(kVoice, kVoiceCidCallList, std::nullopt, CallList(state))));
  }

  // The commands received, "<service>/<cid>", for failure messages.
  std::string Commands() {
    std::lock_guard lock(mutex_);
    return commands_;
  }

 private:
  void Run() {
    std::vector<uint8_t> buffer;
    while (!stop_) {
      if (!WaitReadable(master_, 100ms)) {
        continue;
      }
      uint8_t chunk[4096];
      ssize_t size = read(master_, chunk, sizeof(chunk));
      if (size <= 0) {
        continue;
      }
      buffer.insert(buffer.end(), chunk, chunk + size);
      while (buffer.size() >= 12 && buffer.size() >= GetU32(buffer, 4)) {
        const uint32_t length = GetU32(buffer, 4);
        if (length < 12) {
          ADD_FAILURE() << "bad MBIM message length " << length;
          return;
        }
        std::vector<uint8_t> message(buffer.begin(), buffer.begin() + length);
        buffer.erase(buffer.begin(), buffer.begin() + length);
        Handle(message);
      }
    }
  }

  void Handle(const std::vector<uint8_t>& message) {
    const uint32_t type = GetU32(message, 0);
    const uint32_t transaction = GetU32(message, 8);
    if (type == kMbimOpen) {
      if (open_ == Open::kMalformed) {
        Write(MbimMessage(kMbimOpenDone, transaction, {}));
      } else {
        std::vector<uint8_t> status;
        PutU32(status, kMbimStatusSuccess);
        Write(MbimMessage(kMbimOpenDone, transaction, status));
      }
      return;
    }
    if (type == kMbimClose) {
      std::vector<uint8_t> status;
      PutU32(status, kMbimStatusSuccess);
      Write(MbimMessage(kMbimCloseDone, transaction, status));
      std::lock_guard lock(mutex_);
      closed_ = true;
      changed_.notify_all();
      return;
    }
    if (type != kMbimCommand || message.size() < 48) {
      return;
    }
    Uuid service;
    std::copy(message.begin() + 20, message.begin() + 36, service.begin());
    const uint32_t cid = GetU32(message, 36);
    const uint32_t command_type = GetU32(message, 40);
    {
      std::lock_guard lock(mutex_);
      commands_ += (service == kBasicConnect ? "basic"
                    : service == kVoice      ? "voice"
                                             : "other") +
                   std::string("/") + std::to_string(cid) + " ";
    }

    std::optional<std::vector<uint8_t>> answer;
    if (service == kBasicConnect && command_type == kCommandQuery) {
      answer = BasicConnectAnswer(cid);
    } else if (service == kVoice && cid == kVoiceCidCapabilities &&
               command_type == kCommandQuery) {
      answer.emplace();
      PutU32(*answer, 1);  // contract version
      PutU32(*answer, 1);  // PCM S16LE 8 kHz
    }
    Write(MbimMessage(
        kMbimCommandDone, transaction,
        ServiceBody(service, cid,
                    answer ? kMbimStatusSuccess : kMbimStatusNoDeviceSupport,
                    answer.value_or(std::vector<uint8_t>{}))));
    if (service == kVoice && answer) {
      std::lock_guard lock(mutex_);
      voice_capabilities_ = true;
      changed_.notify_all();
    }
  }

  static std::optional<std::vector<uint8_t>> BasicConnectAnswer(uint32_t cid) {
    std::vector<uint8_t> out;
    switch (cid) {
      case kCidRadioState:
        PutU32(out, 1);  // hardware radio on
        PutU32(out, 1);  // software radio on
        return out;
      case kCidRegisterState:
        PutU32(out, 0);  // network error
        PutU32(out, 1);  // deregistered
        PutU32(out, 1);  // automatic
        PutU32(out, 0);  // available data classes
        PutU32(out, 1);  // GSM-class cellular
        for (int i = 0; i < 6; ++i) {
          PutU32(out, 0);  // provider id, provider name, roaming text: empty
        }
        PutU32(out, 0);  // registration flags
        return out;
      case kCidPacketService:
        PutU32(out, 0);  // network error
        PutU32(out, 4);  // detached
        PutU32(out, 0);  // highest available data class
        PutU64(out, 0);  // uplink speed
        PutU64(out, 0);  // downlink speed
        return out;
      case kCidDeviceServices: {
        // One service, the voice service, with its seven CIDs.
        PutU32(out, 1);   // services
        PutU32(out, 0);   // max DSS sessions
        PutU32(out, 16);  // the element, after this list
        PutU32(out, 16 + 12 + 7 * 4);
        out.insert(out.end(), kVoice.begin(), kVoice.end());
        PutU32(out, 0);  // DSS payload
        PutU32(out, 0);  // max DSS instances
        PutU32(out, 7);
        for (uint32_t c = 1; c <= 7; ++c) {
          PutU32(out, c);
        }
        return out;
      }
      default:
        return std::nullopt;
    }
  }

  void Write(const std::vector<uint8_t>& message) {
    std::lock_guard lock(write_mutex_);
    EXPECT_EQ(write(master_, message.data(), message.size()),
              static_cast<ssize_t>(message.size()));
  }

  const int master_;
  const Open open_;
  std::atomic<bool> stop_ = false;
  std::thread thread_;
  std::mutex write_mutex_;
  std::mutex mutex_;
  std::condition_variable changed_;
  bool voice_capabilities_ = false;
  bool closed_ = false;
  std::string commands_;
};

// Waits until |text| shows in the modem's output, or it exits.
bool WaitForOutput(ModemProcess& modem, const std::string& text) {
  const auto deadline = std::chrono::steady_clock::now() + kTimeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (modem.Output().find(text) != std::string::npos) {
      return true;
    }
    if (modem.Wait(100ms)) {
      return modem.Output().find(text) != std::string::npos;
    }
  }
  return false;
}

void ExpectCleanExit(ModemProcess& modem) {
  const auto status = modem.Wait(kTimeout);
  ASSERT_TRUE(status && WIFEXITED(*status) && WEXITSTATUS(*status) == 0)
      << Describe(status) << "\n"
      << modem.Output();
}

class SandboxModemTest : public ::testing::Test {
 protected:
  // A monitor socket name of its own: test binaries run in parallel.
  SandboxModemTest() : instance_(20000 + getpid() % 20000) {}

  std::vector<std::string> Env(std::vector<std::string> extra = {}) const {
    return instance_.Env(std::move(extra));
  }
  std::vector<std::string> Args() const { return instance_.Args(); }

  ModemInstance instance_;
};

TEST_F(SandboxModemTest, RunsSandboxedFromStartToStop) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  ModemProcess modem(Args(), Env());
  instance_.ExpectCallAudioState();
  ASSERT_TRUE(instance_.WaitForMonitorSocket()) << modem.Output();
  // The IMSI comes from the SIM profile, read through the sandbox.
  const std::string answer = instance_.AtExchange("AT+CIMI\r");
  EXPECT_NE(answer.find("OK"), std::string::npos) << answer;
  EXPECT_NE(answer.find_first_of("0123456789"), std::string::npos) << answer;
  // The operator list (numeric_operator.xml) is read through the sandbox.
  const std::string operators = instance_.AtExchange("AT+COPS=?\r");
  EXPECT_NE(operators.find("+COPS:"), std::string::npos) << operators;

  EXPECT_EQ(instance_.Stop(), "OK");
  ExpectCleanExit(modem);
  EXPECT_NE(modem.Output().find("Modem sandbox enabled: Landlock ABI"),
            std::string::npos)
      << modem.Output();
  // The nvram save on STOP, into the instance directory.
  EXPECT_GT(fs::file_size(instance_.instance_dir() / "modem_nvram.json"), 0u);
}

TEST(SandboxRelativeRootTest, RelativeRootDirRunsSandboxed) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  // A relative root_dir: every instance_dir() call resolves "." (getcwd).
  ModemInstance instance(20000 + (getpid() + 1) % 20000,
                         /*relative_root=*/true);
  ModemProcess modem(instance.Args(), instance.Env(),
                     instance.root().string());
  instance.ExpectCallAudioState();
  ASSERT_TRUE(instance.WaitForMonitorSocket()) << modem.Output();
  EXPECT_NE(instance.AtExchange("AT+CIMI\r").find("OK"), std::string::npos);
  EXPECT_EQ(instance.Stop(), "OK");
  ExpectCleanExit(modem);
  EXPECT_GT(fs::file_size(instance.instance_dir() / "modem_nvram.json"), 0u);
}

TEST_F(SandboxModemTest, OpensTheMbimDeviceSandboxed) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  MbimPty pty;
  ModemProcess modem(Args(), Env({"MODEM_MBIM_DEVICE=" + pty.path()}));
  instance_.ExpectCallAudioState();
  // libmbim's first message on the node: MBIM_OPEN_MSG (type 1).
  ASSERT_TRUE(WaitReadable(pty.master(), kTimeout))
      << Describe(modem.Wait(0ms)) << "\n" << modem.Output();
  unsigned char message[64];
  ssize_t size = read(pty.master(), message, sizeof(message));
  ASSERT_GE(size, 12);
  EXPECT_EQ(message[0], 1);
  EXPECT_EQ(message[1] | message[2] | message[3], 0);

  EXPECT_EQ(instance_.Stop(), "OK");
  ExpectCleanExit(modem);
  EXPECT_NE(modem.Output().find("Starting MBIM backend on " + pty.path()),
            std::string::npos)
      << modem.Output();
}

TEST_F(SandboxModemTest, RespondingMbimModemDrivesTheCallAudioState) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  MbimPty pty;
  MbimResponder responder(pty.master(), MbimResponder::Open::kDone);
  ModemProcess modem(Args(), Env({"MODEM_MBIM_DEVICE=" + pty.path()}));
  int state = -1;
  const int conn = instance_.AcceptCallAudioState(&state);
  ASSERT_GE(conn, 0);
  EXPECT_EQ(state, 0);

  // The backend opens the device, makes its initial queries, finds the
  // voice service and asks its capabilities.
  ASSERT_TRUE(responder.WaitForVoiceService())
      << responder.Commands() << "\n"
      << Describe(modem.Wait(0ms)) << "\n"
      << modem.Output();
  // A call becomes active: CallAudioNotifier sends "audio required".
  responder.IndicateCallList(/*active*/ 0);
  const auto deadline = std::chrono::steady_clock::now() + kTimeout;
  while (state != 1 && std::chrono::steady_clock::now() < deadline) {
    state = ModemInstance::NextCallAudioState(conn, 1s);
  }
  EXPECT_EQ(state, 1) << responder.Commands() << "\n"
                      << Describe(modem.Wait(0ms)) << "\n"
                      << modem.Output();
  close(conn);

  // STOP closes the device: MBIM_CLOSE after a successful open.
  EXPECT_EQ(instance_.Stop(), "OK");
  EXPECT_TRUE(responder.WaitForClose()) << responder.Commands();
  ExpectCleanExit(modem);
  EXPECT_NE(modem.Output().find("Modem call audio required"),
            std::string::npos)
      << modem.Output();
}

TEST_F(SandboxModemTest, MalformedMbimMessageIsLoggedAndSurvived) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  // libmbim logs a GLib warning for a message that fails validation; GLib's
  // default writer then checks whether stderr is the journal.
  MbimPty pty;
  MbimResponder responder(pty.master(), MbimResponder::Open::kMalformed);
  ModemProcess modem(Args(), Env({"MODEM_MBIM_DEVICE=" + pty.path()}));
  instance_.ExpectCallAudioState();
  ASSERT_TRUE(WaitForOutput(
      modem, "discarding 12 bytes in stream as message validation fails"))
      << Describe(modem.Wait(0ms)) << "\n"
      << modem.Output();
  EXPECT_NE(modem.Output().find("Mbim-WARNING **"), std::string::npos)
      << modem.Output();
  ASSERT_FALSE(modem.Wait(1s).has_value())
      << Describe(modem.Wait(0ms)) << "\n"
      << modem.Output();

  EXPECT_EQ(instance_.Stop(), "OK");
  ExpectCleanExit(modem);
}

TEST_F(SandboxModemTest, KeepsRunningThroughTimeoutsAndReconnects) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  // An MBIM node that never answers: libmbim's open times out after the
  // backend's 10 s, on GLib's threads, under the sandbox.
  MbimPty pty;
  ModemProcess modem(Args(), Env({"MODEM_MBIM_DEVICE=" + pty.path()}));
  // The call audio state: the first connection is dropped by the frontend;
  // the modem notices on a heartbeat and connects again.
  instance_.ExpectCallAudioState();
  instance_.ExpectCallAudioState();
  ASSERT_TRUE(instance_.WaitForMonitorSocket()) << modem.Output();

  const auto deadline = std::chrono::steady_clock::now() + 15s;
  while (std::chrono::steady_clock::now() < deadline) {
    // AT commands the MBIM modem answers while it is unavailable.
    EXPECT_FALSE(instance_.AtExchange("AT+CSQ\r").empty());
    ASSERT_FALSE(modem.Wait(1s).has_value())
        << Describe(modem.Wait(0ms)) << "\n" << modem.Output();
  }

  EXPECT_EQ(instance_.Stop(), "OK");
  ExpectCleanExit(modem);
  EXPECT_GT(fs::file_size(instance_.instance_dir() / "modem_nvram.json"), 0u);
}

// The final result line of an AT answer ("OK", "ERROR", "+CME ERROR: n",
// "+CMS ERROR: n"), with "+CMGS" kept in front when present.
std::string FinalResult(const std::string& answer) {
  std::string result;
  std::string line;
  std::string cmgs;
  for (char c : answer + "\r") {
    if (c != '\r' && c != '\n') {
      line.push_back(c);
      continue;
    }
    if (line == "OK" || line == "ERROR" || line.starts_with("+CME ERROR") ||
        line.starts_with("+CMS ERROR")) {
      result = line;
    } else if (line.starts_with("+CMGS:")) {
      cmgs = "+CMGS ";
    }
    line.clear();
  }
  return cmgs + result;
}

struct RemoteResults {
  std::string dial;
  std::string sms;
  bool ring = false;
  bool sms_received = false;
  bool connect_failure_logged = false;
  // A remote call sent to B's monitor socket as another modem would if it
  // could connect: B rings and lists the incoming call.
  bool injected_ring = false;
  std::string injected_calls;  // B's AT+CLCC answer
};

// Modem A calls, then texts, the number 6527: modem B's port. Both modems
// run sandboxed or not, and are stopped at the end.
RemoteResults CallAndTextAnotherModem(bool sandboxed) {
  RemoteResults results;
  ModemInstance a(6526);
  ModemInstance b(6527);
  std::vector<std::string> mode;
  if (!sandboxed) {
    mode.push_back("CFVL_MODEM_SANDBOX=off");
  }
  ModemProcess modem_a(a.Args(), a.Env(mode));
  ModemProcess modem_b(b.Args(), b.Env(mode));
  a.ExpectCallAudioState();
  b.ExpectCallAudioState();
  EXPECT_TRUE(a.WaitForMonitorSocket()) << modem_a.Output();
  EXPECT_TRUE(b.WaitForMonitorSocket()) << modem_b.Output();
  // Radio on: the simulated network registers, which dialling needs.
  for (ModemInstance* instance : {&a, &b}) {
    EXPECT_EQ(FinalResult(instance->AtExchange("AT+CFUN=1\r")), "OK");
  }

  AtSession at_b(b.at_socket());
  AtSession at_a(a.at_socket());
  at_a.Send("ATD6527;\r");
  std::string dialled = at_a.ReadUntil("ERROR", 5s);
  dialled += at_a.ReadUntil("\r", 1s);  // the rest of the error line
  results.dial = FinalResult(dialled);
  results.ring = at_b.ReadUntil("RING", 2s).find("RING") != std::string::npos;

  // An SMS to 6527: SMS-SUBMIT, no SMSC, the text "a".
  EXPECT_EQ(FinalResult(a.AtExchange("AT+CMGF=0\r")), "OK");
  at_a.Send("AT+CMGS=10\r");
  at_a.Send("0001000481567200000161\x1a");
  results.sms = FinalResult(at_a.ReadUntil("OK", 5s));
  results.sms_received =
      at_b.ReadUntil("+CMT:", 3s).find("+CMT:") != std::string::npos;

  // B's incoming remote-call path, reached with the padded name.
  const int remote = b.ConnectMonitor();
  EXPECT_GE(remote, 0) << std::strerror(errno);
  if (remote >= 0) {
    const std::string request = "REM0AT+REMOTECALL=4,0,0,\"6526\",129\r";
    EXPECT_EQ(write(remote, request.data(), request.size()),
              static_cast<ssize_t>(request.size()));
    results.injected_ring =
        at_b.ReadUntil("RING", 5s).find("RING") != std::string::npos;
    at_b.Send("AT+CLCC\r");
    results.injected_calls = at_b.ReadUntil("OK");
    close(remote);
  }

  EXPECT_EQ(a.Stop(), "OK");
  EXPECT_EQ(b.Stop(), "OK");
  ExpectCleanExit(modem_a);
  ExpectCleanExit(modem_b);
  // A really tried: its connect to B was refused.
  results.connect_failure_logged =
      modem_a.Output().find("Failed to connect to remote cuttlefish: 6527") !=
      std::string::npos;
  return results;
}

TEST(SandboxTwoModemsTest, CallAndSmsBetweenSandboxedModems) {
  if (auto reason = SandboxUnavailable()) {
    SKIP_UNLESS_REQUIRED(*reason);
  }
  // Calls and SMS between instances go to the abstract socket
  // "modem_simulator<port>" of the other modem, for a number that is a port
  // in 6520-6527; no other test uses 6526 and 6527. They never arrive: the
  // modem connects with the name's own length (Fd::SocketLocalClient), and
  // the other modem bound it padded to the whole sun_path
  // (Fd::SocketLocalServer), so the connect is refused, sandbox or not. The
  // dial fails with "no network service" and the SMS is reported sent.
  //
  // A logs the refused connect. A client using the padded name then sends
  // B the remote call A would have sent, which runs B's incoming path
  // (accept, read, AT+REMOTECALL, RING).
  //
  // The modems run once without the sandbox and once with it: the same
  // results, and both survive. The probe in sandbox_apply_test runs the
  // client path past the connect (RemoteCallClientPath).
  const RemoteResults off = CallAndTextAnotherModem(/*sandboxed=*/false);
  const RemoteResults on = CallAndTextAnotherModem(/*sandboxed=*/true);
  EXPECT_EQ(off.dial, "+CME ERROR: 30");
  EXPECT_EQ(off.sms, "+CMGS OK");
  EXPECT_FALSE(off.ring);
  EXPECT_FALSE(off.sms_received);
  EXPECT_TRUE(off.connect_failure_logged);
  EXPECT_TRUE(off.injected_ring);
  EXPECT_NE(off.injected_calls.find(",1,4,0,0,6526,129"), std::string::npos)
      << off.injected_calls;
  EXPECT_EQ(on.dial, off.dial);
  EXPECT_EQ(on.sms, off.sms);
  EXPECT_EQ(on.ring, off.ring);
  EXPECT_EQ(on.sms_received, off.sms_received);
  EXPECT_TRUE(on.connect_failure_logged);
  EXPECT_TRUE(on.injected_ring);
  EXPECT_NE(on.injected_calls.find(",1,4,0,0,6526,129"), std::string::npos)
      << on.injected_calls;
}

TEST_F(SandboxModemTest, OffRunsUnsandboxedWithOneWarning) {
  ModemProcess modem(Args(), Env({"CFVL_MODEM_SANDBOX=off"}));
  instance_.ExpectCallAudioState();
  EXPECT_EQ(instance_.Stop(), "OK");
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
