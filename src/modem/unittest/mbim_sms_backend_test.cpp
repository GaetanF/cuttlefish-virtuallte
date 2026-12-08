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

// Backend behaviour added for data sessions, SMS and voice: request-level
// rejections, independent SMS/voice lanes and per-request deadlines.

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_voice_codec.h"
#include "cuttlefish/host/commands/modem_simulator/unittest/fake_mbim_transport.h"

namespace cuttlefish {
namespace {

using namespace std::chrono_literals;
using namespace cuttlefish::testing;

struct Results {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<Result> values;

  MbimBackend::Callback Callback() {
    return [this](Result result) {
      std::lock_guard lock(mutex);
      values.push_back(std::move(result));
      cv.notify_all();
    };
  }
  std::optional<Result> Wait(size_t count,
                             std::chrono::milliseconds timeout = 2s) {
    std::unique_lock lock(mutex);
    if (!cv.wait_for(lock, timeout, [&] { return values.size() >= count; })) {
      return std::nullopt;
    }
    return values[count - 1];
  }
  size_t Count() {
    std::lock_guard lock(mutex);
    return values.size();
  }
};

RegistrationState Registered() {
  RegistrationState state;
  state.register_state = MbimBackend::RegisterStateHome;
  state.provider_id = "00101";
  return state;
}

PacketService Attached() {
  PacketService service;
  service.state = MbimBackend::PacketServiceAttached;
  return service;
}

void CompleteInitialSync(FakeControl* fake) {
  ASSERT_TRUE(fake->WaitRadioCalls(1));
  fake->FinishRadio(0, RadioState{true, true});
  ASSERT_TRUE(fake->WaitRegistrationCalls(1));
  fake->FinishRegistration(0, Registered());
  ASSERT_TRUE(fake->WaitPacketServiceCalls(1));
  fake->FinishPacketService(0, Attached());
}

struct Rig {
  std::shared_ptr<FakeControl> fake = std::make_shared<FakeControl>();
  Results observed;
  std::unique_ptr<MbimBackend> backend;

  explicit Rig(std::chrono::milliseconds timeout = 10s) {
    backend = std::make_unique<MbimBackend>(
        std::make_unique<FakeTransport>(fake), observed.Callback(), timeout);
    CompleteInitialSync(fake.get());
    observed.Wait(3);
  }
};

TEST(MbimSmsBackendTest, RejectedConnectIsNotFatal) {
  Rig rig;
  Results connect;
  ConnectRequest request;
  request.session_id = 0;
  request.access_string = "internet";
  rig.backend->SetConnect(request, connect.Callback());
  ASSERT_TRUE(rig.fake->WaitConnectCalls(1));
  rig.fake->FinishConnect(
      0, std::nullopt, TransportError::Rejected(33, "service not subscribed"));
  auto result = connect.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kRejected);
  EXPECT_EQ(result->status, 33u);
  EXPECT_EQ(result->kind, MbimBackend::Kind::kConnect);

  // The backend stays usable.
  Results radio;
  rig.backend->Query(radio.Callback());
  ASSERT_TRUE(rig.fake->WaitRadioCalls(2));
  rig.fake->FinishRadio(1, RadioState{true, true});
  result = radio.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kNone);
}

TEST(MbimSmsBackendTest, ConnectResultIsKeyedByRequestedSession) {
  Rig rig;
  Results connect;
  ConnectRequest request;
  request.session_id = 3;
  rig.backend->SetConnect(request, connect.Callback());
  ASSERT_TRUE(rig.fake->WaitConnectCalls(1));
  ConnectState echoed;
  echoed.session_id = 0;  // some modems always echo session 0
  echoed.activation_state = MbimBackend::ActivationStateActivated;
  rig.fake->FinishConnect(0, echoed);
  auto result = connect.Wait(1);
  ASSERT_TRUE(result && result->connect);
  EXPECT_EQ(result->connect->session_id, 3u);
}

TEST(MbimSmsBackendTest, NonRejectedTransportErrorStillFails) {
  Rig rig;
  Results sms;
  SmsRequest request;
  request.op = SmsOp::kStoreStatus;
  rig.backend->Sms(request, sms.Callback());
  ASSERT_TRUE(rig.fake->WaitSmsCalls(1));
  rig.fake->FinishSms(0, std::nullopt, "transport broke");
  auto result = sms.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kFailed);
  Results after;
  rig.backend->Query(after.Callback());
  result = after.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kUnavailable);
}

TEST(MbimSmsBackendTest, SmsSendDoesNotBlockRadioRequests) {
  // A short backend default deadline: the SMS send has its own, longer one.
  Rig rig(200ms);
  Results sms;
  SmsRequest send;
  send.op = SmsOp::kSend;
  send.pdu = {0x00, 0x01, 0x00, 0x03, 0x81, 0x21, 0xf3, 0x00, 0x00, 0x01, 0x41};
  send.timeout = 5s;
  rig.backend->Sms(send, sms.Callback());
  ASSERT_TRUE(rig.fake->WaitSmsCalls(1));

  // Hold the send open well past the default deadline and keep using the
  // control lane meanwhile.
  for (int i = 0; i < 3; ++i) {
    Results radio;
    rig.backend->Query(radio.Callback());
    ASSERT_TRUE(rig.fake->WaitRadioCalls(2 + i));
    rig.fake->FinishRadio(1 + i, RadioState{true, true});
    auto result = radio.Wait(1);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->error, Error::kNone);
    std::this_thread::sleep_for(100ms);
  }
  EXPECT_EQ(sms.Count(), 0u);

  SmsResult sent;
  sent.op = SmsOp::kSend;
  sent.message_reference = 42;
  rig.fake->FinishSms(0, sent);
  auto result = sms.Wait(1);
  ASSERT_TRUE(result && result->sms);
  EXPECT_EQ(result->error, Error::kNone);
  EXPECT_EQ(result->sms->message_reference, 42u);
}

TEST(MbimSmsBackendTest, VoiceTimeoutIsNotFatal) {
  Rig rig(200ms);
  Results voice;
  VoiceRequest dial;
  dial.op = VoiceOp::kDial;
  dial.number = "1234";
  rig.backend->Voice(dial, voice.Callback());
  ASSERT_TRUE(rig.fake->WaitVoiceCalls(1));
  auto result = voice.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kTimeout);
  EXPECT_EQ(result->kind, MbimBackend::Kind::kVoice);

  // A late reply to the abandoned request is ignored.
  VoiceResult late;
  late.op = VoiceOp::kDial;
  rig.fake->FinishVoice(0, late);

  // The control and voice lanes keep working.
  Results radio;
  rig.backend->Query(radio.Callback());
  ASSERT_TRUE(rig.fake->WaitRadioCalls(2));
  rig.fake->FinishRadio(1, RadioState{true, true});
  result = radio.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kNone);

  Results list;
  VoiceRequest query;
  query.op = VoiceOp::kList;
  rig.backend->Voice(query, list.Callback());
  ASSERT_TRUE(rig.fake->WaitVoiceCalls(2));
  VoiceResult listed;
  listed.op = VoiceOp::kList;
  rig.fake->FinishVoice(1, listed);
  result = list.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kNone);
  EXPECT_EQ(voice.Count(), 1u);
}

TEST(MbimSmsBackendTest, MalformedVoiceReplyIsNotFatal) {
  Rig rig;
  Results voice;
  VoiceRequest dial;
  dial.op = VoiceOp::kDial;
  dial.number = "1234";
  rig.backend->Voice(dial, voice.Callback());
  ASSERT_TRUE(rig.fake->WaitVoiceCalls(1));
  rig.fake->FinishVoice(0, std::nullopt, "Malformed voice CALL_LIST");
  auto result = voice.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kFailed);

  Results radio;
  rig.backend->Query(radio.Callback());
  ASSERT_TRUE(rig.fake->WaitRadioCalls(2));
  rig.fake->FinishRadio(1, RadioState{true, true});
  result = radio.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kNone);
}

TEST(MbimSmsBackendTest, RejectedSmsSendCarriesStatus) {
  Rig rig;
  Results sms;
  SmsRequest send;
  send.op = SmsOp::kSend;
  send.pdu = {0x00};
  rig.backend->Sms(send, sms.Callback());
  ASSERT_TRUE(rig.fake->WaitSmsCalls(1));
  rig.fake->FinishSms(0, std::nullopt,
                      TransportError::Rejected(
                          MbimBackend::StatusSmsNetworkTimeout, "timeout"));
  auto result = sms.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kRejected);
  EXPECT_EQ(result->status,
            static_cast<uint32_t>(MbimBackend::StatusSmsNetworkTimeout));

  // The SMS lane keeps working.
  Results next;
  SmsRequest status;
  status.op = SmsOp::kStoreStatus;
  rig.backend->Sms(status, next.Callback());
  ASSERT_TRUE(rig.fake->WaitSmsCalls(2));
  SmsResult store;
  store.op = SmsOp::kStoreStatus;
  rig.fake->FinishSms(1, store);
  result = next.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kNone);
}

TEST(MbimSmsBackendTest, SmsIndicationsReachObserverWithoutStaleness) {
  Rig rig;
  Results read;
  SmsRequest request;
  request.op = SmsOp::kRead;
  request.flag = MbimBackend::SmsFlagAll;
  rig.backend->Sms(request, read.Callback());
  ASSERT_TRUE(rig.fake->WaitSmsCalls(1));

  // An indication lands while the read is in flight.
  SmsResult indication;
  indication.op = SmsOp::kReadIndication;
  indication.records.push_back(SmsRecord{7, MbimBackend::SmsStatusNew, {0x00}});
  rig.fake->IndicateSms(indication);
  auto observed = rig.observed.Wait(4);
  ASSERT_TRUE(observed && observed->sms);
  EXPECT_EQ(observed->kind, MbimBackend::Kind::kSms);
  EXPECT_EQ(observed->sms->records.at(0).index, 7u);

  SmsResult response;
  response.op = SmsOp::kRead;
  response.records.push_back(SmsRecord{7, MbimBackend::SmsStatusNew, {0x00}});
  rig.fake->FinishSms(0, response);
  auto result = read.Wait(1);
  ASSERT_TRUE(result && result->sms);
  EXPECT_EQ(result->error, Error::kNone);  // never kStale for SMS
  EXPECT_EQ(result->sms->records.size(), 1u);
}

TEST(MbimSmsBackendTest, MalformedSmsIndicationIsNotFatal) {
  Rig rig;
  SmsResult indication;
  indication.op = SmsOp::kReadIndication;
  rig.fake->IndicateSms(indication, /*parse_error=*/true);
  auto observed = rig.observed.Wait(4);
  ASSERT_TRUE(observed);
  EXPECT_EQ(observed->kind, MbimBackend::Kind::kSms);
  EXPECT_EQ(observed->error, Error::kFailed);

  Results radio;
  rig.backend->Query(radio.Callback());
  ASSERT_TRUE(rig.fake->WaitRadioCalls(2));
  rig.fake->FinishRadio(1, RadioState{true, true});
  auto result = radio.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kNone);
}

TEST(MbimSmsBackendTest, DefaultTransportRejectsUnsupportedServices) {
  // A transport that implements neither SMS nor voice.
  class Minimal : public FakeTransport {
   public:
    using FakeTransport::FakeTransport;
    void Sms(const SmsRequest& request, GCancellable* cancel,
             SmsCallback cb) override {
      MbimBackend::Transport::Sms(request, cancel, std::move(cb));
    }
    void Voice(const VoiceRequest& request, GCancellable* cancel,
               VoiceCallback cb) override {
      MbimBackend::Transport::Voice(request, cancel, std::move(cb));
    }
  };
  auto fake = std::make_shared<FakeControl>();
  Results observed;
  MbimBackend backend(std::make_unique<Minimal>(fake), observed.Callback());
  CompleteInitialSync(fake.get());

  Results caps;
  VoiceRequest capabilities;
  capabilities.op = VoiceOp::kCapabilities;
  backend.Voice(capabilities, caps.Callback());
  auto result = caps.Wait(1);
  ASSERT_TRUE(result && result->voice);
  EXPECT_EQ(result->error, Error::kNone);
  EXPECT_FALSE(result->voice->supported);

  Results dial;
  VoiceRequest request;
  request.op = VoiceOp::kDial;
  request.number = "1234";
  backend.Voice(request, dial.Callback());
  result = dial.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kRejected);

  Results sms;
  SmsRequest store;
  store.op = SmsOp::kStoreStatus;
  backend.Sms(store, sms.Callback());
  result = sms.Wait(1);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, Error::kRejected);
}

TEST(MbimVoiceCodecTest, OperationsFollowListedCids) {
  using namespace virtuallte_voice;
  const uint32_t all[] = {1, 2, 3, 4, 5, 6, 7};
  auto ops = OperationsFromCids(all, 7);
  EXPECT_TRUE(ops.call_control);
  EXPECT_TRUE(ops.dtmf);
  EXPECT_TRUE(ops.mute);
  const uint32_t no_optional[] = {6, 4, 3, 2, 1};
  ops = OperationsFromCids(no_optional, 5);
  EXPECT_TRUE(ops.call_control);
  EXPECT_FALSE(ops.dtmf);
  EXPECT_FALSE(ops.mute);
  // Without HANGUP there is no call control, so no DTMF or MUTE either.
  const uint32_t no_hangup[] = {1, 2, 3, 5, 6, 7};
  ops = OperationsFromCids(no_hangup, 6);
  EXPECT_FALSE(ops.call_control);
  EXPECT_FALSE(ops.dtmf);
  EXPECT_FALSE(ops.mute);
  EXPECT_FALSE(OperationsFromCids(nullptr, 0).call_control);
}

TEST(MbimVoiceCodecTest, MuteIsOneUint32) {
  EXPECT_EQ(virtuallte_voice::EncodeMute(true),
            (std::vector<uint8_t>{1, 0, 0, 0}));
  EXPECT_EQ(virtuallte_voice::EncodeMute(false),
            (std::vector<uint8_t>{0, 0, 0, 0}));
}

TEST(MbimVoiceCodecTest, CallListRoundTrip) {
  std::vector<VoiceCall> calls(2);
  calls[0].call_id = 1;
  calls[0].state = MbimBackend::CallStateActive;
  calls[0].number = "+33123456789";
  calls[1].call_id = 2;
  calls[1].state = MbimBackend::CallStateIncoming;
  calls[1].mobile_terminated = true;
  calls[1].number = "";
  auto encoded = virtuallte_voice::EncodeCallList(calls);
  auto decoded =
      virtuallte_voice::DecodeCallList(encoded.data(), encoded.size());
  ASSERT_TRUE(decoded);
  ASSERT_EQ(decoded->size(), 2u);
  EXPECT_EQ((*decoded)[0].number, "+33123456789");
  EXPECT_EQ((*decoded)[0].state, MbimBackend::CallStateActive);
  EXPECT_TRUE((*decoded)[1].mobile_terminated);
  EXPECT_EQ((*decoded)[1].call_id, 2u);
}

TEST(MbimVoiceCodecTest, RejectsTruncatedAndInvalidPayloads) {
  std::vector<VoiceCall> calls(1);
  calls[0].call_id = 5;
  calls[0].number = "123";
  auto encoded = virtuallte_voice::EncodeCallList(calls);
  for (size_t size = 0; size < encoded.size(); ++size) {
    EXPECT_FALSE(virtuallte_voice::DecodeCallList(encoded.data(), size))
        << size;
  }
  auto zero_id = encoded;
  zero_id[12] = 0;  // first record CallId
  EXPECT_FALSE(
      virtuallte_voice::DecodeCallList(zero_id.data(), zero_id.size()));
  auto dial = virtuallte_voice::EncodeDial("*31#0600");
  auto number = virtuallte_voice::DecodeDial(dial.data(), dial.size());
  ASSERT_TRUE(number);
  EXPECT_EQ(*number, "*31#0600");
  auto caps =
      virtuallte_voice::EncodeCapabilities(virtuallte_voice::kAudioPcmS16le8k);
  EXPECT_EQ(virtuallte_voice::DecodeCapabilities(caps.data(), caps.size()),
            virtuallte_voice::kAudioPcmS16le8k);
  caps[0] = 9;  // unknown contract version
  EXPECT_FALSE(virtuallte_voice::DecodeCapabilities(caps.data(), caps.size()));
}

}  // namespace
}  // namespace cuttlefish
