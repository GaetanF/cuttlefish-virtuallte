//
// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// The call state sent to the WebRTC frontend's listening socket
// (MODEM_CALL_AUDIO_STATE_SOCKET, docs/call-audio-state.md): connection in
// either order, and resynchronisation when either side restarts.
//
// Deadlines are generous and every wait polls a condition, so that the tests
// hold under a loaded machine or an emulated architecture. What proves a send
// on connection is a heartbeat far longer than any deadline: the first
// message can only come from the connection itself.

#include <gtest/gtest.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "absl/log/log_sink.h"
#include "absl/log/log_sink_registry.h"
#include "cuttlefish/host/commands/modem_simulator/call_audio_notifier.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"
#include "cuttlefish/host/libs/modem_call_audio/call_audio_state.h"

namespace cuttlefish {
namespace {

using namespace std::chrono_literals;

// Long enough that no heartbeat falls within a test's deadlines.
constexpr auto kNoHeartbeat = 60s;
constexpr auto kDeadline = 10s;

std::vector<MbimBackend::VoiceCall> ActiveCall() {
  MbimBackend::VoiceCall call;
  call.call_id = 7;
  call.state = MbimBackend::CallStateActive;
  return {call};
}

// The production timings the contract documents (docs/call-audio-state.md).
static_assert(CallAudioNotifier::kBackoffStart == 100ms);
static_assert(CallAudioNotifier::kBackoffCap == 1s);
static_assert(modem_call_audio::kHeartbeat == 1s);

// Collects the lines logged at |min| or above while it exists, from any
// thread.
class LogCapture : public absl::LogSink {
 public:
  explicit LogCapture(absl::LogSeverity min) : min_(min) {
    absl::AddLogSink(this);
  }
  ~LogCapture() override { absl::RemoveLogSink(this); }
  void Send(const absl::LogEntry& entry) override {
    if (entry.log_severity() < min_) {
      return;
    }
    std::lock_guard lock(mutex_);
    lines_.emplace_back(entry.text_message());
  }
  // How many lines contain |text|.
  int Count(const std::string& text) {
    std::lock_guard lock(mutex_);
    int count = 0;
    for (const auto& line : lines_) {
      count += line.find(text) != std::string::npos ? 1 : 0;
    }
    return count;
  }
  // Waits until a line contains |text|.
  bool WaitFor(const std::string& text,
               std::chrono::milliseconds timeout = kDeadline) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (Count(text) == 0) {
      if (std::chrono::steady_clock::now() > deadline) {
        return false;
      }
      std::this_thread::sleep_for(10ms);
    }
    return true;
  }

 private:
  const absl::LogSeverity min_;
  std::mutex mutex_;
  std::vector<std::string> lines_;
};

// A file descriptor closed on destruction.
class Fd {
 public:
  explicit Fd(int fd = -1) : fd_(fd) {}
  ~Fd() { Reset(); }
  Fd(Fd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
  Fd& operator=(Fd&& other) noexcept {
    Reset();
    fd_ = other.fd_;
    other.fd_ = -1;
    return *this;
  }
  int get() const { return fd_; }
  void Reset() {
    if (fd_ >= 0) {
      close(fd_);
    }
    fd_ = -1;
  }

 private:
  int fd_;
};

// Whether |fd| becomes readable within |timeout|.
bool Readable(int fd, std::chrono::milliseconds timeout) {
  pollfd p{fd, POLLIN, 0};
  return poll(&p, 1, static_cast<int>(timeout.count())) > 0;
}

// Plays the frontend: listens on a socket in a fresh directory.
class CallAudioSocketTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Short, so that the path fits in sun_path whatever TMPDIR is.
    char dir[] = "/tmp/cfvl-cas-XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr) << std::strerror(errno);
    dir_ = dir;
    path_ = dir_ + "/state";
  }

  void TearDown() override {
    StopListening();
    unlink(path_.c_str());
    rmdir(dir_.c_str());
  }

  void Listen() { Bind(/*listen=*/true); }

  // Binds the path; without |listen|, leaves a socket file nobody listens on.
  void Bind(bool listen, int type = SOCK_SEQPACKET) {
    listener_ = Fd(socket(AF_UNIX, type | SOCK_CLOEXEC, 0));
    ASSERT_GE(listener_.get(), 0) << std::strerror(errno);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    ASSERT_LT(path_.size(), sizeof(address.sun_path));
    path_.copy(address.sun_path, sizeof(address.sun_path) - 1);
    unlink(path_.c_str());
    ASSERT_EQ(bind(listener_.get(), reinterpret_cast<sockaddr*>(&address),
                   sizeof(address)),
              0)
        << std::strerror(errno);
    if (listen) {
      ASSERT_EQ(::listen(listener_.get(), 4), 0) << std::strerror(errno);
    }
  }

  // As a frontend that exits: the listening socket and the connection close,
  // and the path is gone.
  void StopListening() {
    connection_.Reset();
    listener_.Reset();
    unlink(path_.c_str());
  }

  // Waits for the modem to connect; the new connection replaces the last.
  bool Accept(std::chrono::milliseconds timeout = kDeadline) {
    if (!Readable(listener_.get(), timeout)) {
      return false;
    }
    connection_ = Fd(accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC));
    return connection_.get() >= 0;
  }

  // The next state on the connection, if any within |timeout|.
  std::optional<bool> Next(std::chrono::milliseconds timeout = kDeadline) {
    if (!Readable(connection_.get(), timeout)) {
      return std::nullopt;
    }
    std::array<uint8_t, 16> buffer{};
    const ssize_t size =
        recv(connection_.get(), buffer.data(), buffer.size(), 0);
    if (size <= 0) {
      return std::nullopt;
    }
    return modem_call_audio::Decode(buffer.data(), static_cast<size_t>(size));
  }

  std::unique_ptr<CallAudioNotifier> Notifier(
      std::chrono::milliseconds heartbeat) {
    return Notifier(path_, heartbeat);
  }
  std::unique_ptr<CallAudioNotifier> Notifier(
      const std::string& path, std::chrono::milliseconds heartbeat) {
    return std::make_unique<CallAudioNotifier>(
        CallAudioNotifier::SocketPath{path}, heartbeat,
        /*backoff_start=*/10ms, /*backoff_cap=*/100ms);
  }

  std::string dir_;
  std::string path_;
  Fd listener_;
  Fd connection_;
};

TEST_F(CallAudioSocketTest, ListenBeforeConnect) {
  Listen();
  auto notifier = Notifier(kNoHeartbeat);
  ASSERT_TRUE(Accept());
  EXPECT_EQ(Next(), false);  // the state, at once
  notifier->OnCalls(ActiveCall());
  EXPECT_EQ(Next(), true);
}

// The frontend's hello: one of this version changes nothing; one of
// another version makes the modem refuse the frontend, logging both
// versions once, and keep refusing it on every reconnection.
TEST_F(CallAudioSocketTest, AFrontendOfThisVersionGetsTheState) {
  LogCapture errors(absl::LogSeverity::kError);
  Listen();
  auto notifier = Notifier(20ms);
  ASSERT_TRUE(Accept());
  const auto hello = modem_call_audio::EncodeHello();
  ASSERT_EQ(send(connection_.get(), hello.data(), hello.size(), 0),
            static_cast<ssize_t>(hello.size()));
  EXPECT_EQ(Next(), false);
  notifier->OnCalls(ActiveCall());
  std::optional<bool> state;
  for (int i = 0; i < 10 && state != true; ++i) {
    state = Next();
  }
  EXPECT_EQ(state, true);
  EXPECT_EQ(errors.Count("Refusing the frontend"), 0);
}

TEST_F(CallAudioSocketTest, AFrontendOfAnotherVersionIsRefused) {
  LogCapture errors(absl::LogSeverity::kError);
  Listen();
  auto notifier = Notifier(20ms);
  auto hello = modem_call_audio::EncodeHello();
  hello[0] = 2;  // version 2
  for (int connection = 0; connection < 2; ++connection) {
    ASSERT_TRUE(Accept());
    ASSERT_EQ(send(connection_.get(), hello.data(), hello.size(), 0),
              static_cast<ssize_t>(hello.size()));
    // Read until the modem closes the connection: no state after the
    // hello was read.
    std::optional<bool> state = false;
    for (int i = 0; i < 50 && state; ++i) {
      state = Next(200ms);
    }
    EXPECT_FALSE(state);
  }
  EXPECT_EQ(errors.Count("it speaks call audio state protocol version 2, "
                         "this modem_simulator version 1"),
            1);
}

TEST_F(CallAudioSocketTest, ConnectBeforeListen) {
  LogCapture errors(absl::LogSeverity::kError);
  auto notifier = Notifier(kNoHeartbeat);
  notifier->OnCalls(ActiveCall());
  // Several failed attempts on a missing path, then a stale socket file with
  // no listener behind it.
  std::this_thread::sleep_for(200ms);
  Bind(/*listen=*/false);
  listener_.Reset();
  std::this_thread::sleep_for(200ms);
  Listen();
  ASSERT_TRUE(Accept());
  EXPECT_EQ(Next(), true);
  // A frontend that is not there yet is not an error.
  EXPECT_EQ(errors.Count(path_), 0);
}

TEST_F(CallAudioSocketTest, OtherConnectErrorsAreReportedOncePerError) {
  LogCapture errors(absl::LogSeverity::kError);
  // A parent of the path is a regular file: ENOTDIR.
  const std::string parent = dir_ + "/run";
  const std::string path = parent + "/state";
  std::ofstream(parent).put('x');
  auto notifier = Notifier(path, kNoHeartbeat);
  notifier->OnCalls(ActiveCall());
  const std::string not_a_directory = std::strerror(ENOTDIR);
  ASSERT_TRUE(errors.WaitFor(not_a_directory));
  std::this_thread::sleep_for(300ms);  // several more attempts
  EXPECT_EQ(errors.Count(path), 1);
  EXPECT_EQ(errors.Count(not_a_directory), 1);

  // Then a listener of another socket type: EPROTOTYPE, a new error.
  ASSERT_EQ(unlink(parent.c_str()), 0);
  ASSERT_EQ(mkdir(parent.c_str(), 0700), 0);
  path_ = path;
  Bind(/*listen=*/true, SOCK_STREAM);
  const std::string wrong_type = std::strerror(EPROTOTYPE);
  ASSERT_TRUE(errors.WaitFor(wrong_type));
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(errors.Count(path), 2);
  EXPECT_EQ(errors.Count(wrong_type), 1);

  // The modem kept trying: a right listener gets the state.
  StopListening();
  Listen();
  ASSERT_TRUE(Accept());
  EXPECT_EQ(Next(), true);
  StopListening();
  rmdir(parent.c_str());
}

// The socket of each attempt comes from |factory| instead of socket(): it
// fails |failures| times with |error| (0: without setting errno), then makes
// real sockets.
CallAudioNotifier::SocketFactory FailingSocketFactory(
    int failures, int error, std::shared_ptr<std::atomic<int>> calls) {
  return [failures, error, calls]() -> int {
    if (calls->fetch_add(1) < failures) {
      errno = error;
      return -1;
    }
    return socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  };
}

TEST_F(CallAudioSocketTest, SocketFailureIsReportedWithItsErrno) {
  LogCapture errors(absl::LogSeverity::kError);
  Listen();
  auto calls = std::make_shared<std::atomic<int>>(0);
  CallAudioNotifier notifier(CallAudioNotifier::SocketPath{path_}, kNoHeartbeat,
                             /*backoff_start=*/10ms, /*backoff_cap=*/50ms,
                             FailingSocketFactory(5, EMFILE, calls));
  notifier.OnCalls(ActiveCall());
  // Reported once for the five failures, then the modem connects.
  ASSERT_TRUE(Accept());
  EXPECT_EQ(Next(), true);
  EXPECT_GE(calls->load(), 6);
  const std::string expected =
      "socket() failed: " + std::string(std::strerror(EMFILE));
  EXPECT_EQ(errors.Count(expected), 1);
  EXPECT_EQ(errors.Count(path_), 1);
}

TEST_F(CallAudioSocketTest, SocketFailureWithoutErrnoIsStillReported) {
  LogCapture errors(absl::LogSeverity::kError);
  Listen();
  auto calls = std::make_shared<std::atomic<int>>(0);
  CallAudioNotifier notifier(CallAudioNotifier::SocketPath{path_}, kNoHeartbeat,
                             /*backoff_start=*/10ms, /*backoff_cap=*/50ms,
                             FailingSocketFactory(3, 0, calls));
  ASSERT_TRUE(Accept());
  EXPECT_EQ(Next(), false);
  EXPECT_EQ(errors.Count("socket() failed: unknown error"), 1);
}

TEST_F(CallAudioSocketTest, ListenerRestartResends) {
  // The modem notices a frontend that went away when a send fails, so this
  // needs a short heartbeat.
  Listen();
  auto notifier = Notifier(/*heartbeat=*/100ms);
  ASSERT_TRUE(Accept());
  notifier->OnCalls(ActiveCall());
  bool required = false;
  for (int i = 0; i < 100 && !required; ++i) {
    required = Next() == true;
  }
  ASSERT_TRUE(required);

  StopListening();
  std::this_thread::sleep_for(300ms);  // a few heartbeats with no frontend
  Listen();
  ASSERT_TRUE(Accept());
  EXPECT_EQ(Next(), true);
}

TEST_F(CallAudioSocketTest, ListenerBackSoonResendsWithinBackoffCap) {
  Listen();
  auto notifier = Notifier(/*heartbeat=*/100ms);
  ASSERT_TRUE(Accept());
  ASSERT_EQ(Next(), false);
  StopListening();
  Listen();  // before the modem has noticed
  const auto start = std::chrono::steady_clock::now();
  ASSERT_TRUE(Accept());
  EXPECT_EQ(Next(), false);
  // Heartbeat (100 ms) plus backoff cap (100 ms), with a wide margin for
  // loaded or emulated machines.
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
}

TEST_F(CallAudioSocketTest, LatestStateIsSentOnReconnect) {
  Listen();
  auto notifier = Notifier(/*heartbeat=*/100ms);
  ASSERT_TRUE(Accept());
  ASSERT_EQ(Next(), false);
  StopListening();

  // Changes while there is no frontend; only the last one counts.
  notifier->OnCalls(ActiveCall());
  notifier->OnCalls({});
  notifier->OnCalls(ActiveCall());
  std::this_thread::sleep_for(300ms);

  Listen();
  ASSERT_TRUE(Accept());
  EXPECT_EQ(Next(), true);
}

TEST_F(CallAudioSocketTest, ModemRestartSendsItsStateAtOnce) {
  Listen();
  auto notifier = Notifier(kNoHeartbeat);
  ASSERT_TRUE(Accept());
  ASSERT_EQ(Next(), false);
  notifier->OnCalls(ActiveCall());
  ASSERT_EQ(Next(), true);

  // The modem exits: it releases the call audio, then the connection closes.
  notifier.reset();
  EXPECT_EQ(Next(), false);
  EXPECT_EQ(Next(), std::nullopt);

  // The new process has no call yet, and says so at once.
  notifier = Notifier(kNoHeartbeat);
  ASSERT_TRUE(Accept());
  EXPECT_EQ(Next(), false);
  notifier->OnCalls(ActiveCall());
  EXPECT_EQ(Next(), true);
}

TEST_F(CallAudioSocketTest, NeverBlocksOnAFrontendThatDoesNotRead) {
  LogCapture warnings(absl::LogSeverity::kWarning);
  Listen();
  // Connected but not accepted, and not read: the socket fills up.
  auto notifier = Notifier(/*heartbeat=*/1ms);
  for (int i = 0; i < 2000; ++i) {
    notifier->OnCalls(i % 2 ? ActiveCall()
                            : std::vector<MbimBackend::VoiceCall>{});
  }
  ASSERT_TRUE(warnings.WaitFor("Failed to send the call audio state"));

  // A full socket drops messages but keeps the connection: the frontend
  // finds the same connection, and the latest state keeps coming on it.
  ASSERT_TRUE(Accept());
  std::array<uint8_t, 16> buffer{};
  while (recv(connection_.get(), buffer.data(), buffer.size(),
              MSG_DONTWAIT) > 0) {
  }
  EXPECT_EQ(Next(), true);
  EXPECT_FALSE(Readable(listener_.get(), 200ms));  // no new connection
  EXPECT_EQ(warnings.Count("Disconnected"), 0);

  const auto start = std::chrono::steady_clock::now();
  notifier.reset();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
}

TEST_F(CallAudioSocketTest, DestroyedWithoutAFrontend) {
  auto notifier = Notifier(kNoHeartbeat);
  std::this_thread::sleep_for(50ms);
  notifier.reset();
}

}  // namespace
}  // namespace cuttlefish
