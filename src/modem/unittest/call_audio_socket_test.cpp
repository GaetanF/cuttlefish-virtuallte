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
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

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
  void Bind(bool listen) {
    listener_ = Fd(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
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
    return std::make_unique<CallAudioNotifier>(
        CallAudioNotifier::SocketPath{path_}, heartbeat,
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

TEST_F(CallAudioSocketTest, ConnectBeforeListen) {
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
  Listen();
  // Connected but never accepted, then never read: sends are dropped.
  auto notifier = Notifier(/*heartbeat=*/1ms);
  for (int i = 0; i < 2000; ++i) {
    notifier->OnCalls(i % 2 ? ActiveCall()
                            : std::vector<MbimBackend::VoiceCall>{});
  }
  ASSERT_TRUE(Accept());
  notifier.reset();  // destruction does not hang either
}

TEST_F(CallAudioSocketTest, DestroyedWithoutAFrontend) {
  auto notifier = Notifier(kNoHeartbeat);
  std::this_thread::sleep_for(50ms);
  notifier.reset();
}

}  // namespace
}  // namespace cuttlefish
