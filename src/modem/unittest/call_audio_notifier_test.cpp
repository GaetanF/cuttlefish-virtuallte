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

// The call state sent to the WebRTC frontend for the modem's call audio.

#include "cuttlefish/host/commands/modem_simulator/call_audio_notifier.h"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <array>
#include <chrono>
#include <optional>
#include <vector>

#include "cuttlefish/common/libs/fs/shared_fd.h"
#include "cuttlefish/common/libs/fs/shared_select.h"
#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"
#include "cuttlefish/host/libs/modem_call_audio/call_audio_state.h"

namespace cuttlefish {
namespace {

using namespace std::chrono_literals;

MbimBackend::VoiceCall Call(uint32_t id, int state, bool early_media = false) {
  MbimBackend::VoiceCall call;
  call.call_id = id;
  call.state = state;
  call.early_media = early_media;
  return call;
}

MbimBackend::Result Calls(std::vector<MbimBackend::VoiceCall> calls) {
  MbimBackend::Result result;
  result.kind = MbimBackend::Kind::kVoice;
  // Not emplace(): with clang and libstdc++ 14, optional<VoiceResult>'s
  // emplace() sees VoiceResult as not default-constructible, because
  // optional<VoiceResult> is instantiated inside MbimBackend before
  // VoiceResult's default member initializers are complete.
  result.voice = MbimBackend::VoiceResult();
  result.voice->op = MbimBackend::VoiceOp::kCallStateIndication;
  result.voice->calls = std::move(calls);
  return result;
}

class CallAudioNotifierTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(
        SharedFD::SocketPair(AF_UNIX, SOCK_SEQPACKET, 0, &modem_, &frontend_));
  }

  // The next state the frontend receives, if any within |timeout|.
  std::optional<bool> Next(std::chrono::milliseconds timeout = 2s) {
    SharedFDSet read_set;
    read_set.Set(frontend_);
    timeval tv{};
    tv.tv_sec = timeout.count() / 1000;
    tv.tv_usec = (timeout.count() % 1000) * 1000;
    if (Select(&read_set, nullptr, nullptr, &tv) <= 0) {
      return std::nullopt;
    }
    std::array<uint8_t, 16> buffer{};
    const ssize_t size = frontend_->Recv(buffer.data(), buffer.size(), 0);
    if (size <= 0) {
      return std::nullopt;
    }
    return modem_call_audio::Decode(buffer.data(), static_cast<size_t>(size));
  }

  SharedFD modem_;
  SharedFD frontend_;
};

TEST(CallAudioStateTest, RoundTripAndRejectsOtherVersions) {
  auto message = modem_call_audio::Encode(true);
  EXPECT_EQ(modem_call_audio::Decode(message.data(), message.size()), true);
  message = modem_call_audio::Encode(false);
  EXPECT_EQ(modem_call_audio::Decode(message.data(), message.size()), false);
  EXPECT_FALSE(modem_call_audio::Decode(message.data(), message.size() - 1));
  message[0] = 2;
  EXPECT_FALSE(modem_call_audio::Decode(message.data(), message.size()));
}

TEST(CallAudioNotifierRulesTest, OnlyActiveCallsOrEarlyMediaNeedAudio) {
  using B = MbimBackend;
  EXPECT_FALSE(CallAudioNotifier::AudioRequired({}));
  EXPECT_FALSE(CallAudioNotifier::AudioRequired(
      {Call(1, B::CallStateDialing), Call(2, B::CallStateAlerting),
       Call(3, B::CallStateIncoming), Call(4, B::CallStateHeld)}));
  EXPECT_TRUE(CallAudioNotifier::AudioRequired(
      {Call(1, B::CallStateHeld), Call(2, B::CallStateActive)}));
  EXPECT_TRUE(CallAudioNotifier::AudioRequired(
      {Call(1, B::CallStateAlerting, /*early_media=*/true)}));
  EXPECT_FALSE(CallAudioNotifier::AudioRequired(
      {Call(1, B::CallStateReleased, /*early_media=*/true)}));
}

TEST_F(CallAudioNotifierTest, FollowsCallsAndRadio) {
  CallAudioNotifier notifier(modem_, /*heartbeat=*/10s);
  EXPECT_EQ(Next(), false);  // initial state, sent at once

  notifier.OnMbimEvent(Calls({Call(7, MbimBackend::CallStateAlerting)}));
  EXPECT_EQ(Next(200ms), std::nullopt);  // no change, nothing sent
  notifier.OnMbimEvent(Calls({Call(7, MbimBackend::CallStateActive)}));
  EXPECT_EQ(Next(), true);
  notifier.OnMbimEvent(Calls({}));
  EXPECT_EQ(Next(), false);

  notifier.OnMbimEvent(Calls({Call(8, MbimBackend::CallStateActive)}));
  EXPECT_EQ(Next(), true);
  MbimBackend::Result radio_off;
  radio_off.kind = MbimBackend::Kind::kRadio;
  radio_off.state = MbimBackend::RadioState{true, false};
  notifier.OnMbimEvent(radio_off);
  EXPECT_EQ(Next(), false);

  notifier.OnMbimEvent(Calls({Call(9, MbimBackend::CallStateActive)}));
  EXPECT_EQ(Next(), true);
  MbimBackend::Result lost;
  lost.kind = MbimBackend::Kind::kRadio;
  lost.error = MbimBackend::Error::kUnavailable;
  notifier.OnMbimEvent(lost);
  EXPECT_EQ(Next(), false);
}

TEST_F(CallAudioNotifierTest, MalformedCallListAsksForTheList) {
  CallAudioNotifier notifier(modem_, /*heartbeat=*/10s);
  EXPECT_EQ(Next(), false);
  EXPECT_FALSE(
      notifier.OnMbimEvent(Calls({Call(7, MbimBackend::CallStateActive)})));
  EXPECT_EQ(Next(), true);
  auto malformed = Calls({});
  malformed.error = MbimBackend::Error::kFailed;
  EXPECT_TRUE(notifier.OnMbimEvent(malformed));
  EXPECT_EQ(Next(200ms), std::nullopt);  // unchanged until re-listed
  notifier.OnCalls({});
  EXPECT_EQ(Next(), false);
}

TEST_F(CallAudioNotifierTest, RepeatsTheStateAsAHeartbeat) {
  CallAudioNotifier notifier(modem_, /*heartbeat=*/50ms);
  notifier.OnMbimEvent(Calls({Call(7, MbimBackend::CallStateActive)}));
  // Whatever came before, the state settles and keeps being repeated.
  int repeats = 0;
  for (int i = 0; i < 20 && repeats < 3; ++i) {
    repeats = Next() == true ? repeats + 1 : 0;
  }
  EXPECT_EQ(repeats, 3);
}

TEST_F(CallAudioNotifierTest, NeverBlocksOnAFrontendThatDoesNotRead) {
  CallAudioNotifier notifier(modem_, /*heartbeat=*/1ms);
  // Thousands of unread messages: the socket fills up, sends are dropped.
  for (int i = 0; i < 2000; ++i) {
    notifier.OnMbimEvent(Calls({Call(7, i % 2 ? MbimBackend::CallStateActive
                                              : MbimBackend::CallStateHeld)}));
  }
  // Destruction does not hang either.
}

}  // namespace
}  // namespace cuttlefish
