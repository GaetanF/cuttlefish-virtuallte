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

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>

#include <unistd.h>

#include "cuttlefish/host/commands/modem_simulator/unittest/mbim_test_setup.h"

namespace fs = std::filesystem;

using namespace cuttlefish;
using namespace cuttlefish::testing;

namespace cuttlefish {
namespace {

const std::string kTmpDir = MbimTestTmpDir("mbim_at_test");

class MbimAtTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() { ConfigureNvram(kTmpDir); }
  static void TearDownTestSuite() { fs::remove_all(kTmpDir); }
};

TEST_F(MbimAtTest, CfunReflectsMbimState) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+CFUN?\r");
  std::string response = ReadResponse(rig->client);
  EXPECT_NE(response.find("+CFUN: 1"), std::string::npos) << response;
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;

  SendCommand(rig->client, "AT+CFUN=0\r");
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, false});
  response = ReadResponse(rig->client);
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;

  SendCommand(rig->client, "AT+CFUN?\r");
  response = ReadResponse(rig->client);
  EXPECT_NE(response.find("+CFUN: 0"), std::string::npos) << response;
}

size_t Occurrences(const std::string& text, const std::string& needle) {
  size_t count = 0;
  for (size_t pos = text.find(needle); pos != std::string::npos;
       pos = text.find(needle, pos + 1)) {
    ++count;
  }
  return count;
}

// What the HAL's setRadioPower does after an OK to AT+CFUN=<n>: it reads
// AT+CFUN? in its own conversation, then takes <n> as the radio state
// whatever the answer (hals/radio/RadioModem.cpp:350-369). The next command
// on the channel comes from a later request. Returns what that command got,
// unsolicited lines included.
std::string HalFollowUp(const std::unique_ptr<MbimTestRig>& rig,
                        const std::string& expected_cfun) {
  SendCommand(rig->client, "AT+CFUN?\r");
  const std::string query = ReadResponse(rig->client);
  EXPECT_NE(query.find(expected_cfun), std::string::npos) << query;
  EXPECT_EQ(Occurrences(query, "+CFUN:"), 1u) << query;
  SendCommand(rig->client, "AT+CSQ\r");
  std::string next = ReadResponse(rig->client);
  next += ReadAvailable(rig->client, 300, 600);
  return next;
}

// A refused radio-on is answered OK (the HAL accepts nothing else), so the
// HAL believes the radio is on: the confirmed state is announced as soon as
// the HAL's request has returned.
TEST_F(MbimAtTest, RefusedRadioOnIsAnnouncedAfterTheHalRequest) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, false},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+CFUN=1\r");
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, std::nullopt, "set failed");
  std::string response = ReadResponse(rig->client);
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
  EXPECT_EQ(response.find("ERROR"), std::string::npos) << response;

  response = HalFollowUp(rig, "+CFUN: 0");
  EXPECT_EQ(Occurrences(response, "+CFUN: 0"), 1u) << response;
  // Once only.
  SendCommand(rig->client, "AT+CSQ\r");
  response = ReadResponse(rig->client) + ReadAvailable(rig->client, 300, 600);
  EXPECT_EQ(response.find("+CFUN:"), std::string::npos) << response;
}

TEST_F(MbimAtTest, RadioOnRefusedAfterTheDeadlineIsAnnounced) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, false},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+CFUN=1\r");
  const std::string ok =
      ReadFinalAnswer(rig->client, std::chrono::milliseconds(3000));
  EXPECT_NE(ok.find("OK\r"), std::string::npos) << ok;
  std::string response = HalFollowUp(rig, "+CFUN: 0");
  EXPECT_EQ(Occurrences(response, "+CFUN: 0"), 1u) << response;

  // The late refusal changes nothing that Android does not know already.
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, std::nullopt, "set failed");
  EXPECT_EQ(ReadAvailable(rig->client, 300, 600), "");
}

TEST_F(MbimAtTest, AcceptedRadioSetIsNotAnnouncedAgain) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, false},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+CFUN=1\r");
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, true});
  std::string response = ReadResponse(rig->client);
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
  response += ReadAvailable(rig->client, 300, 600);
  response = HalFollowUp(rig, "+CFUN: 1");
  EXPECT_EQ(response.find("+CFUN:"), std::string::npos) << response;
}

TEST_F(MbimAtTest, DisconnectedRadioSuppressesRegistrationAnnouncement) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, false},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+CFUN?\r");
  std::string response = ReadResponse(rig->client);
  EXPECT_NE(response.find("+CFUN: 0"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CREG:"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CGREG:"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CEREG:"), std::string::npos) << response;
}

}  // namespace
}  // namespace cuttlefish
