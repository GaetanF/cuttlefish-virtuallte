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

// T7: call control through the modem's voice service.

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/unittest/mbim_test_setup.h"

namespace fs = std::filesystem;

using namespace cuttlefish;
using namespace cuttlefish::testing;

namespace cuttlefish {
namespace {

const std::string kTmpDir = MbimTestTmpDir("mbim_call_test");

VoiceCall Call(uint32_t id, int state, bool mt, const std::string& number) {
  VoiceCall call;
  call.call_id = id;
  call.state = state;
  call.mobile_terminated = mt;
  call.number = number;
  return call;
}

class MbimCallTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() { ConfigureNvram(kTmpDir); }
  static void TearDownTestSuite() { fs::remove_all(kTmpDir); }

 protected:
  void SetUp() override {
    fake_ = std::make_shared<FakeControl>();
    rig_ = StartRig(kTmpDir, fake_, RadioState{true, true},
                    SampleRegistration(), SamplePacketService());
  }

  std::string Command(const std::string& command) {
    SendCommand(rig_->client, command + "\r");
    return ReadResponse(rig_->client);
  }

  // Answers the capability query (the first voice request). A modem with
  // call control lists DTMF and MUTE too unless |optional_cids| is false.
  void AnswerCapabilities(bool supported, bool optional_cids = true) {
    ASSERT_TRUE(fake_->WaitVoiceCalls(1));
    ASSERT_EQ(fake_->VoiceCallAt(0).op, VoiceOp::kCapabilities);
    VoiceResult caps;
    caps.op = VoiceOp::kCapabilities;
    caps.supported = supported;
    caps.dtmf = supported && optional_cids;
    caps.mute = supported && optional_cids;
    fake_->FinishVoice(0, caps);
  }

  // Dials and completes the request with call 7 in |state|.
  void Dial(const std::string& number = "1234") {
    SendCommand(rig_->client, "ATD" + number + ";\r");
    AnswerCapabilities(true);
    ASSERT_TRUE(fake_->WaitVoiceCalls(2));
    auto request = fake_->VoiceCallAt(1);
    ASSERT_EQ(request.op, VoiceOp::kDial);
    EXPECT_EQ(request.number, number);
    VoiceResult dialed;
    dialed.op = VoiceOp::kDial;
    dialed.calls = {Call(7, MbimBackend::CallStateDialing, false, number)};
    fake_->FinishVoice(1, dialed);
    std::string response = ReadResponse(rig_->client);
    ASSERT_NE(response.find("OK\r"), std::string::npos) << response;
    ReadAvailable(rig_->client);
  }

  std::shared_ptr<FakeControl> fake_;
  std::unique_ptr<MbimTestRig> rig_;
};

TEST_F(MbimCallTest, DialWithoutVoiceServiceFails) {
  SendCommand(rig_->client, "ATD1234;\r");
  AnswerCapabilities(false);
  std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CME ERROR: 4"), std::string::npos) << response;
  // Nothing was dialed and no call appears.
  EXPECT_EQ(fake_->VoiceCallCount(), 1u);
  response = Command("AT+CLCC");
  EXPECT_EQ(response.find("+CLCC:"), std::string::npos) << response;
  // The answer is remembered: a second dial fails without a second query.
  response = Command("ATD5678;");
  EXPECT_NE(response.find("+CME ERROR: 4"), std::string::npos) << response;
  EXPECT_EQ(fake_->VoiceCallCount(), 1u);
}

TEST_F(MbimCallTest, SimulatedRemoteCallIsIgnored) {
  SendCommand(rig_->client, "AT+REMOTECALL=4,0,0,\"6521\",129\r");
  std::string response = Command("AT+CLCC");
  EXPECT_EQ(response.find("+CLCC:"), std::string::npos) << response;
  EXPECT_EQ(response.find("RING"), std::string::npos) << response;
  EXPECT_EQ(fake_->VoiceCallCount(), 1u);  // the capability query only
}

TEST_F(MbimCallTest, CapabilitiesAreAskedWhenTheModemIsAvailable) {
  // No AT command: the query follows the modem's first radio answer.
  ASSERT_TRUE(fake_->WaitVoiceCalls(1));
  EXPECT_EQ(fake_->VoiceCallAt(0).op, VoiceOp::kCapabilities);
  AnswerCapabilities(true);
  // The first call command goes straight to the modem.
  SendCommand(rig_->client, "ATD1234;\r");
  ASSERT_TRUE(fake_->WaitVoiceCalls(2));
  EXPECT_EQ(fake_->VoiceCallAt(1).op, VoiceOp::kDial);
  EXPECT_EQ(fake_->VoiceCallCount(), 2u);
}

// Sends |command| and expects +CME ERROR: 100 between 1800 ms (the
// deadline) and kHalBudget after it.
void ExpectCme100AtDeadline(const SharedFD& client,
                            const std::string& command) {
  const auto sent = std::chrono::steady_clock::now();
  SendCommand(client, command + "\r");
  const std::string response =
      ReadFinalAnswer(client, std::chrono::milliseconds(3000));
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  EXPECT_NE(response.find("+CME ERROR: 100"), std::string::npos)
      << command << ": " << response;
  EXPECT_GE(elapsed, std::chrono::milliseconds(1800)) << command;
  EXPECT_LT(elapsed, kHalBudget) << command;
}

TEST_F(MbimCallTest, DialWaitingForCapabilitiesAnswersAtDeadline) {
  ExpectCme100AtDeadline(rig_->client, "ATD1234;");
  // The capabilities come late: the dial is not sent, Android gave up.
  AnswerCapabilities(true);
  EXPECT_EQ(ReadAvailable(rig_->client), "");
  EXPECT_EQ(fake_->VoiceCallCount(), 1u);
}

TEST_F(MbimCallTest, HeldDialAnswersAtDeadlineAndLateCallIsShown) {
  AnswerCapabilities(true);
  ExpectCme100AtDeadline(rig_->client, "ATD1234;");
  ASSERT_TRUE(fake_->WaitVoiceCalls(2));
  VoiceResult dialed;
  dialed.op = VoiceOp::kDial;
  dialed.calls = {Call(7, MbimBackend::CallStateDialing, false, "1234")};
  fake_->FinishVoice(1, dialed);
  // The call the modem created is reported; the late answer is not.
  const std::string late = ReadAvailable(rig_->client);
  EXPECT_EQ(late.find("OK\r"), std::string::npos) << late;
  EXPECT_EQ(late.find("ERROR"), std::string::npos) << late;
  EXPECT_NE(Command("AT+CLCC").find("+CLCC: 1,0,2,"), std::string::npos);
}

// The voice lane serializes: each request waits behind the held ones. Two
// commands per test keep it under the backend's 10 s timeout, past which the
// rig's held SMS start-up query drops the modem.
void ShowCalls(FakeControl* fake, const SharedFD& client) {
  ASSERT_TRUE(fake->WaitVoiceCalls(1));
  VoiceResult caps;
  caps.op = VoiceOp::kCapabilities;
  caps.supported = caps.dtmf = caps.mute = true;
  fake->FinishVoice(0, caps);
  fake->IndicateCalls(
      {Call(3, MbimBackend::CallStateIncoming, true, "0611111111"),
       Call(4, MbimBackend::CallStateActive, false, "1234")});
  ReadAvailable(client);
}

// The HAL writes ATA, ATH, AT+CHLD and AT+VTS without waiting for an answer
// (hals/radio/RadioVoice.cpp:37, 484-526, 559, 586, 782): a late one would be
// taken by its next conversation. They are answered OK at once, and the
// modem's answer, success or failure, sends nothing more.
TEST_F(MbimCallTest, FireAndForgetCommandsAreAnsweredOkAtOnce) {
  ShowCalls(fake_.get(), rig_->client);
  const std::vector<std::string> commands = {"ATA", "ATH", "AT+CHLD=1",
                                             "AT+CHLD=0", "AT+VTS=5"};
  for (const auto& command : commands) {
    SCOPED_TRACE(command);
    const auto start = std::chrono::steady_clock::now();
    SendCommand(rig_->client, command + "\r");
    const std::string answer =
        ReadFinalAnswer(rig_->client, std::chrono::milliseconds(3000));
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::milliseconds(500));
    EXPECT_EQ(answer, "OK\r");
  }
  // The voice lane serves them one by one; the modem refuses the first and
  // accepts the others, late.
  VoiceResult done;
  for (size_t i = 1; i <= commands.size(); ++i) {
    ASSERT_TRUE(fake_->WaitVoiceCalls(i + 1));
    if (i == 1) {
      fake_->FinishVoice(i, std::nullopt,
                         TransportError::Rejected(MbimBackend::StatusFailure,
                                                  "refused"));
    } else {
      fake_->FinishVoice(i, done);
    }
  }
  EXPECT_EQ(ReadAvailable(rig_->client, 300, 600), "");
  EXPECT_TRUE(rig_->radio->Available());
}

TEST_F(MbimCallTest, HeldMuteAnswersAtDeadline) {
  ShowCalls(fake_.get(), rig_->client);
  ExpectCme100AtDeadline(rig_->client, "AT+CMUT=1");
}

TEST_F(MbimCallTest, VoiceFailureKeepsDataAndRadio) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\"").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGACT=1,1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  ConnectState connected;
  connected.activation_state = MbimBackend::ActivationStateActivated;
  fake_->FinishConnect(0, connected);
  ASSERT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);
  ASSERT_TRUE(fake_->WaitIpConfigurationCalls(1));
  IpConfiguration ip;
  fake_->FinishIpConfiguration(0, ip);

  // The voice service answers with garbage (a timeout takes the same path;
  // see MbimSmsBackendTest.VoiceTimeoutIsNotFatal). The dial either waits for
  // the capability query asked at start-up, or comes after its failure and
  // asks again: every capability query gets the same reply.
  SendCommand(rig_->client, "ATD1234;\r");
  ASSERT_TRUE(fake_->WaitVoiceCalls(1));
  fake_->FinishVoice(0, std::nullopt, "Malformed voice reply");
  std::string response;
  size_t replied = 1;
  const auto end = std::chrono::steady_clock::now() + kHalBudget;
  while (response.find("\r") == std::string::npos &&
         std::chrono::steady_clock::now() < end) {
    if (fake_->VoiceCallCount() > replied) {
      fake_->FinishVoice(replied++, std::nullopt, "Malformed voice reply");
    }
    response += ReadAvailable(rig_->client, 20, 50);
  }
  EXPECT_LE(replied, 2u);
  EXPECT_NE(response.find("+CME ERROR: 4"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CGEV"), std::string::npos) << response;
  EXPECT_TRUE(rig_->radio->Available());
  response = Command("AT+CGACT?");
  EXPECT_NE(response.find("+CGACT: 1,1"), std::string::npos) << response;
}

TEST_F(MbimCallTest, DialRequiresRegistration) {
  fake_->IndicateRegistration(
      SampleRegistration(MbimBackend::RegisterStateSearching));
  ASSERT_TRUE(WaitFor([&] {
    auto registration = rig_->radio->Registration();
    return registration && !registration->IsRegistered();
  }));
  ReadAvailable(rig_->client);
  std::string response = Command("ATD1234;");
  EXPECT_NE(response.find("+CME ERROR: 30"), std::string::npos) << response;
  EXPECT_EQ(fake_->VoiceCallCount(), 1u);  // the capability query only
}

TEST_F(MbimCallTest, OutgoingCallFollowsModemStates) {
  Dial("+33612345678");
  std::string response = Command("AT+CLCC");
  EXPECT_NE(response.find("+CLCC: 1,0,2,1,0,33612345678,145"),
            std::string::npos)
      << response;

  fake_->IndicateCalls(
      {Call(7, MbimBackend::CallStateAlerting, false, "+33612345678")});
  EXPECT_NE(ReadAvailable(rig_->client).find("RING"), std::string::npos);
  response = Command("AT+CLCC");
  EXPECT_NE(response.find("+CLCC: 1,0,3,"), std::string::npos) << response;

  fake_->IndicateCalls(
      {Call(7, MbimBackend::CallStateActive, false, "+33612345678")});
  ReadAvailable(rig_->client);
  response = Command("AT+CLCC");
  EXPECT_NE(response.find("+CLCC: 1,0,0,"), std::string::npos) << response;

  fake_->IndicateCalls({});  // remote hung up
  EXPECT_NE(ReadAvailable(rig_->client).find("RING"), std::string::npos);
  response = Command("AT+CLCC");
  EXPECT_EQ(response.find("+CLCC:"), std::string::npos) << response;
}

TEST_F(MbimCallTest, RejectedDialReportsError) {
  SendCommand(rig_->client, "ATD1234;\r");
  AnswerCapabilities(true);
  ASSERT_TRUE(fake_->WaitVoiceCalls(2));
  fake_->FinishVoice(
      1, std::nullopt,
      TransportError::Rejected(MbimBackend::StatusNotRegistered, "no IMS"));
  std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CME ERROR: 30"), std::string::npos) << response;
  response = Command("AT+CLCC");
  EXPECT_EQ(response.find("+CLCC:"), std::string::npos) << response;
  EXPECT_TRUE(rig_->radio->Available());
}

TEST_F(MbimCallTest, IncomingCallIsAnswered) {
  AnswerCapabilities(true);
  fake_->IndicateCalls(
      {Call(3, MbimBackend::CallStateIncoming, true, "+33611111111")});
  EXPECT_NE(ReadAvailable(rig_->client).find("RING"), std::string::npos);
  std::string response = Command("AT+CLCC");
  EXPECT_NE(response.find("+CLCC: 1,1,4,1,0,33611111111,145"),
            std::string::npos)
      << response;

  // The indication proved voice support: ATA goes straight to the modem.
  SendCommand(rig_->client, "ATA\r");
  ASSERT_TRUE(fake_->WaitVoiceCalls(2));
  auto answer = fake_->VoiceCallAt(1);
  EXPECT_EQ(answer.op, VoiceOp::kAnswer);
  EXPECT_EQ(answer.call_id, 3u);
  VoiceResult done;
  done.op = VoiceOp::kAnswer;
  fake_->FinishVoice(1, done);
  EXPECT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);
  // Still incoming until the modem says otherwise.
  response = Command("AT+CLCC");
  EXPECT_NE(response.find("+CLCC: 1,1,4,"), std::string::npos) << response;
}

TEST_F(MbimCallTest, IncomingCallIsRejected) {
  AnswerCapabilities(true);
  fake_->IndicateCalls(
      {Call(3, MbimBackend::CallStateIncoming, true, "0611111111")});
  ReadAvailable(rig_->client);
  SendCommand(rig_->client, "ATH\r");
  ASSERT_TRUE(fake_->WaitVoiceCalls(2));
  EXPECT_EQ(fake_->VoiceCallAt(1).op, VoiceOp::kHangup);
  EXPECT_EQ(fake_->VoiceCallAt(1).call_id, 3u);
  VoiceResult done;
  done.op = VoiceOp::kHangup;
  fake_->FinishVoice(1, done);
  EXPECT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);
}

TEST_F(MbimCallTest, HangupSpecificCallAndUnsupportedHold) {
  Dial();
  fake_->IndicateCalls({Call(7, MbimBackend::CallStateActive, false, "1234")});
  ReadAvailable(rig_->client);
  SendCommand(rig_->client, "AT+CHLD=11\r");
  ASSERT_TRUE(fake_->WaitVoiceCalls(3));
  EXPECT_EQ(fake_->VoiceCallAt(2).op, VoiceOp::kHangup);
  EXPECT_EQ(fake_->VoiceCallAt(2).call_id, 7u);
  VoiceResult done;
  done.op = VoiceOp::kHangup;
  fake_->FinishVoice(2, done);
  EXPECT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);

  // Hold/swap is not in the voice contract: no fake success.
  std::string response = Command("AT+CHLD=2");
  EXPECT_NE(response.find("+CME ERROR: 4"), std::string::npos) << response;
  EXPECT_EQ(fake_->VoiceCallCount(), 3u);
}

TEST_F(MbimCallTest, DtmfGoesToActiveCall) {
  std::string response = Command("AT+VTS=5");
  EXPECT_NE(response.find("+CME ERROR: 3"), std::string::npos) << response;

  Dial();
  fake_->IndicateCalls({Call(7, MbimBackend::CallStateActive, false, "1234")});
  ReadAvailable(rig_->client);
  SendCommand(rig_->client, "AT+VTS=#\r");
  ASSERT_TRUE(fake_->WaitVoiceCalls(3));
  auto dtmf = fake_->VoiceCallAt(2);
  EXPECT_EQ(dtmf.op, VoiceOp::kDtmf);
  EXPECT_EQ(dtmf.call_id, 7u);
  EXPECT_EQ(dtmf.dtmf, '#');
  VoiceResult done;
  done.op = VoiceOp::kDtmf;
  fake_->FinishVoice(2, done);
  EXPECT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);

  response = Command("AT+VTS=X");
  EXPECT_NE(response.find("+CME ERROR: 50"), std::string::npos) << response;
}

TEST_F(MbimCallTest, MuteIsAppliedByTheModem) {
  fake_->IndicateCalls({Call(7, MbimBackend::CallStateActive, false, "1234")});
  ReadAvailable(rig_->client);
  SendCommand(rig_->client, "AT+CMUT=1\r");
  AnswerCapabilities(true);
  ASSERT_TRUE(fake_->WaitVoiceCalls(2));
  EXPECT_EQ(fake_->VoiceCallAt(1).op, VoiceOp::kMute);
  EXPECT_TRUE(fake_->VoiceCallAt(1).mute);
  // Not muted until the modem says so.
  EXPECT_EQ(ReadAvailable(rig_->client, 200, 400), "");
  VoiceResult done;
  done.op = VoiceOp::kMute;
  fake_->FinishVoice(1, done);
  EXPECT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);
  EXPECT_NE(Command("AT+CMUT?").find("+CMUT: 1"), std::string::npos);
}

TEST_F(MbimCallTest, MuteWithoutCallIsKeptForTheNextCall) {
  // No call, no uplink: nothing is asked of the modem.
  EXPECT_NE(Command("AT+CMUT=1").find("OK\r"), std::string::npos);
  EXPECT_NE(Command("AT+CMUT?").find("+CMUT: 1"), std::string::npos);
  EXPECT_EQ(fake_->VoiceCallCount(), 1u);  // the capability query only

  fake_->IndicateCalls({Call(7, MbimBackend::CallStateActive, true, "0611")});
  AnswerCapabilities(true);
  ASSERT_TRUE(fake_->WaitVoiceCalls(2));
  EXPECT_EQ(fake_->VoiceCallAt(1).op, VoiceOp::kMute);
  EXPECT_TRUE(fake_->VoiceCallAt(1).mute);
  VoiceResult done;
  done.op = VoiceOp::kMute;
  fake_->FinishVoice(1, done);
  ReadAvailable(rig_->client);
  EXPECT_NE(Command("AT+CMUT?").find("+CMUT: 1"), std::string::npos);
}

TEST_F(MbimCallTest, MuteKeptWithoutModemMuteIsDropped) {
  EXPECT_NE(Command("AT+CMUT=1").find("OK\r"), std::string::npos);
  fake_->IndicateCalls({Call(7, MbimBackend::CallStateActive, true, "0611")});
  AnswerCapabilities(true, /*optional_cids=*/false);
  ReadAvailable(rig_->client);
  // The call is not muted: AT+CMUT? says so.
  EXPECT_NE(Command("AT+CMUT?").find("+CMUT: 0"), std::string::npos);
  EXPECT_EQ(fake_->VoiceCallCount(), 1u);
}

TEST_F(MbimCallTest, MuteOfACallWithoutModemMuteFails) {
  // Call control is listed, DTMF and MUTE are not: nothing is sent for them.
  fake_->IndicateCalls({Call(7, MbimBackend::CallStateActive, false, "1234")});
  ReadAvailable(rig_->client);
  SendCommand(rig_->client, "AT+CMUT=1\r");
  AnswerCapabilities(true, /*optional_cids=*/false);
  EXPECT_NE(ReadResponse(rig_->client).find("+CME ERROR: 4"),
            std::string::npos);
  EXPECT_NE(Command("AT+CMUT?").find("+CMUT: 0"), std::string::npos);
  std::string response = Command("AT+VTS=5");
  EXPECT_NE(response.find("+CME ERROR: 4"), std::string::npos) << response;
  EXPECT_EQ(fake_->VoiceCallCount(), 1u);
}

// Mutes call 7, active, through the modem: voice requests 0 and 1.
void MuteActiveCall(FakeControl* fake, const SharedFD& client) {
  fake->IndicateCalls({Call(7, MbimBackend::CallStateActive, false, "1234")});
  ReadAvailable(client);
  SendCommand(client, "AT+CMUT=1\r");
  ASSERT_TRUE(fake->WaitVoiceCalls(1));
  VoiceResult caps;
  caps.op = VoiceOp::kCapabilities;
  caps.supported = caps.dtmf = caps.mute = true;
  fake->FinishVoice(0, caps);
  ASSERT_TRUE(fake->WaitVoiceCalls(2));
  VoiceResult done;
  done.op = VoiceOp::kMute;
  fake->FinishVoice(1, done);
  ASSERT_NE(ReadResponse(client).find("OK\r"), std::string::npos);
}

TEST_F(MbimCallTest, UnmuteIsAnsweredOkAtOnce) {
  MuteActiveCall(fake_.get(), rig_->client);
  // AT+CMUT=0 does not wait for the modem, which refuses it.
  EXPECT_NE(Command("AT+CMUT=0").find("OK\r"), std::string::npos);
  ASSERT_TRUE(fake_->WaitVoiceCalls(3));
  EXPECT_EQ(fake_->VoiceCallAt(2).op, VoiceOp::kMute);
  EXPECT_FALSE(fake_->VoiceCallAt(2).mute);
  fake_->FinishVoice(2, std::nullopt,
                     TransportError::Rejected(MbimBackend::StatusFailure, "no"));
  // The uplink is still muted, and AT+CMUT? says so.
  EXPECT_TRUE(WaitFor([&] {
    return Command("AT+CMUT?").find("+CMUT: 1") != std::string::npos;
  }));
}

TEST_F(MbimCallTest, HalInitSequenceWithoutVoiceService) {
  ExpectHalInitSequenceAnswered(rig_->client);
  // A modem without voice service: the capability answer is negative.
  SendCommand(rig_->client, "ATD1234;\r");
  AnswerCapabilities(false);
  EXPECT_NE(ReadResponse(rig_->client).find("+CME ERROR: 4"),
            std::string::npos);
  ExpectHalInitSequenceAnswered(rig_->client);
}

TEST_F(MbimCallTest, HalInitSequenceMidCallWithTheVoiceLaneHeld) {
  MuteActiveCall(fake_.get(), rig_->client);
  // The HAL reconnects mid-call while muted; the modem never answers the
  // unmute.
  ExpectHalInitSequenceAnswered(rig_->client);
  ASSERT_TRUE(fake_->WaitVoiceCalls(3));
  EXPECT_FALSE(fake_->VoiceCallAt(2).mute);
  EXPECT_NE(Command("AT+CMUT?").find("+CMUT: 0"), std::string::npos);
}

TEST_F(MbimCallTest, IndicationDoesNotProveDtmf) {
  // A call indication proves call control, not the optional operations:
  // DTMF still asks for the capabilities first.
  fake_->IndicateCalls({Call(3, MbimBackend::CallStateActive, true, "0611")});
  ReadAvailable(rig_->client);
  SendCommand(rig_->client, "AT+VTS=1\r");
  AnswerCapabilities(true);
  ASSERT_TRUE(fake_->WaitVoiceCalls(2));
  EXPECT_EQ(fake_->VoiceCallAt(1).op, VoiceOp::kDtmf);
  EXPECT_EQ(fake_->VoiceCallAt(1).call_id, 3u);
  VoiceResult done;
  done.op = VoiceOp::kDtmf;
  fake_->FinishVoice(1, done);
  EXPECT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);
}

TEST_F(MbimCallTest, RadioOffEndsCalls) {
  fake_->IndicateCalls(
      {Call(3, MbimBackend::CallStateIncoming, true, "0611111111")});
  ReadAvailable(rig_->client);
  fake_->IndicateRadio(RadioState{true, false});
  EXPECT_NE(ReadAvailable(rig_->client).find("RING"), std::string::npos);
  std::string response = Command("AT+CLCC");
  EXPECT_EQ(response.find("+CLCC:"), std::string::npos) << response;
}

TEST_F(MbimCallTest, MalformedCallListIsRequeried) {
  AnswerCapabilities(true);
  MbimBackend::Transport::Indication indication;
  VoiceResult voice;
  voice.op = VoiceOp::kCallStateIndication;
  indication.voice = voice;
  indication.voice_parse_error = true;
  fake_->Indicate(indication);
  ASSERT_TRUE(fake_->WaitVoiceCalls(2));
  EXPECT_EQ(fake_->VoiceCallAt(1).op, VoiceOp::kList);
  VoiceResult listed;
  listed.op = VoiceOp::kList;
  listed.calls = {Call(2, MbimBackend::CallStateWaiting, true, "123")};
  fake_->FinishVoice(1, listed);
  EXPECT_NE(ReadAvailable(rig_->client).find("RING"), std::string::npos);
  std::string response = Command("AT+CLCC");
  EXPECT_NE(response.find("+CLCC: 1,1,5,"), std::string::npos) << response;
}

}  // namespace
}  // namespace cuttlefish
