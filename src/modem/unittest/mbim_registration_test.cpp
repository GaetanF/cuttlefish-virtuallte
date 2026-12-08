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

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#include <unistd.h>

#include "cuttlefish/host/commands/modem_simulator/unittest/mbim_test_setup.h"

namespace fs = std::filesystem;

using namespace cuttlefish;
using namespace cuttlefish::testing;

namespace cuttlefish {
namespace {

const std::string kTmpDir = MbimTestTmpDir("mbim_registration_test");

RegistrationState RegisteredRoaming() {
  RegistrationState state = SampleRegistration(MbimBackend::RegisterStateRoaming);
  state.provider_id = "310410";
  state.provider_name = "Roaming Operator";
  return state;
}

RegistrationState Deregistered() {
  RegistrationState state = SampleRegistration(MbimBackend::RegisterStateDeregistered);
  state.provider_id = "";
  state.provider_name = "";
  return state;
}

std::string CopsOf(const std::unique_ptr<MbimTestRig>& rig) {
  SendCommand(rig->client, "AT+COPS?\r");
  return ReadResponse(rig->client);
}

std::string CregOf(const std::unique_ptr<MbimTestRig>& rig) {
  SendCommand(rig->client, "AT+CREG?\r");
  return ReadResponse(rig->client);
}

std::string CgRegOf(const std::unique_ptr<MbimTestRig>& rig) {
  SendCommand(rig->client, "AT+CGREG?\r");
  return ReadResponse(rig->client);
}

std::string CregCeregOf(const std::unique_ptr<MbimTestRig>& rig) {
  SendCommand(rig->client, "AT+CEREG?\r");
  return ReadResponse(rig->client);
}

class MbimRegistrationTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() { ConfigureNvram(kTmpDir); }
  static void TearDownTestSuite() { fs::remove_all(kTmpDir); }
};

TEST_F(MbimRegistrationTest, CregReflectsMbimState) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  std::string response = CregOf(rig);
  EXPECT_NE(response.find("+CREG: 2,1,"), std::string::npos) << response;
  EXPECT_NE(response.find("\"2142\""), std::string::npos) << response;
  EXPECT_NE(response.find("\"0000B804\",7"), std::string::npos) << response;

  response = CgRegOf(rig);
  EXPECT_NE(response.find("+CGREG: 2,1,"), std::string::npos) << response;
  EXPECT_NE(response.find("\"0000B804\",7"), std::string::npos) << response;

  response = CregCeregOf(rig);
  EXPECT_NE(response.find("+CEREG: 2,1,"), std::string::npos) << response;
}

TEST_F(MbimRegistrationTest, CopsReflectsMbimPlmn) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  std::string response = CopsOf(rig);
  EXPECT_NE(response.find("+COPS: 0,2,310260"), std::string::npos) << response;

  // The serving operator must show up as current in the scan list.
  SendCommand(rig->client, "AT+COPS=?\r");
  response = ReadResponse(rig->client);
  EXPECT_NE(response.find("(2,Test Operator"), std::string::npos) << response;

  // The compound operator status command reports the same PLMN in all formats.
  SendCommand(rig->client, "AT+COPS=3,0;+COPS?;+COPS=3,1;+COPS?;+COPS=3,2;+COPS?\r");
  response = ReadResponse(rig->client);
  EXPECT_NE(response.find("+COPS: 0,0,Test Operator"), std::string::npos)
      << response;
  EXPECT_NE(response.find("+COPS: 0,1,Test Operator"), std::string::npos)
      << response;
  EXPECT_NE(response.find("+COPS: 0,2,310260"), std::string::npos) << response;
}

// 311740 is also the first operator of the legacy list: its name there must
// not stand in for the one the modem reports, nor for a missing one.
TEST_F(MbimRegistrationTest, CopsNamesComeOnlyFromTheModem) {
  for (const char* provider_name : {"Modem Operator", ""}) {
    SCOPED_TRACE(provider_name);
    auto registration = SampleRegistration();
    registration.provider_id = "311740";
    registration.provider_name = provider_name;
    const std::string expected =
        *provider_name ? std::string(provider_name) : std::string("311740");
    auto fake = std::make_shared<FakeControl>();
    auto rig = StartRig(kTmpDir, fake, RadioState{true, true}, registration,
                        SamplePacketService());

    SendCommand(rig->client,
                "AT+COPS=3,0;+COPS?;+COPS=3,1;+COPS?;+COPS=3,2;+COPS?\r");
    std::string response = ReadResponse(rig->client);
    EXPECT_NE(response.find("+COPS: 0,0," + expected + "\r"),
              std::string::npos)
        << response;
    EXPECT_NE(response.find("+COPS: 0,1," + expected + "\r"),
              std::string::npos)
        << response;
    EXPECT_NE(response.find("+COPS: 0,2,311740"), std::string::npos)
        << response;

    SendCommand(rig->client, "AT+COPS=?\r");
    const std::string scan = ReadResponse(rig->client);
    EXPECT_NE(scan.find("(2," + expected + "," + expected + ",311740)"),
              std::string::npos)
        << scan;
    for (const auto& r : {response, scan}) {
      for (const char* legacy :
           {"Android Virtual Operator", "Android,", "Alternative",
            "Hermetic", "310300", "310400"}) {
        EXPECT_EQ(r.find(legacy), std::string::npos) << legacy << " in " << r;
      }
    }
  }
}

// The HAL reads the selection mode only from a plain AT+COPS?. Its parser
// of the compound operator answer reads none, and requires the second and
// third lines to start with "+COPS: 0,1," and "+COPS: 0,2,"
// (hals/radio/AtResponse.cpp:677-702); anything else fails getOperator. A
// scan list must not end with a comma.
TEST_F(MbimRegistrationTest, CopsFormsInManualSelectionMatchTheHalParser) {
  auto registration = SampleRegistration();
  registration.register_mode = MbimBackend::RegisterModeManual;
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true}, registration,
                      SamplePacketService());

  EXPECT_NE(CopsOf(rig).find("+COPS: 1,2,310260\r"), std::string::npos);
  SendCommand(rig->client,
              "AT+COPS=3,0;+COPS?;+COPS=3,1;+COPS?;+COPS=3,2;+COPS?\r");
  const std::string response = ReadResponse(rig->client);
  EXPECT_NE(response.find("+COPS: 1,0,Test Operator\r"), std::string::npos)
      << response;
  EXPECT_NE(response.find("+COPS: 0,1,Test Operator\r"), std::string::npos)
      << response;
  EXPECT_NE(response.find("+COPS: 0,2,310260\r"), std::string::npos)
      << response;

  SendCommand(rig->client, "AT+COPS=?\r");
  const std::string scan = ReadResponse(rig->client);
  EXPECT_NE(scan.find("+COPS: (2,Test Operator,Test Operator,310260)\r"),
            std::string::npos)
      << scan;
}

size_t CountOf(const std::string& text, const std::string& needle) {
  size_t count = 0;
  for (size_t pos = text.find(needle); pos != std::string::npos;
       pos = text.find(needle, pos + 1)) {
    ++count;
  }
  return count;
}

TEST_F(MbimRegistrationTest, RadioTransitionsEmitCfunOncePerChange) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, false},
                      SampleRegistration(), SamplePacketService());

  fake->IndicateRadio(RadioState{true, true});
  std::string urc = ReadAvailable(rig->client);
  EXPECT_EQ(CountOf(urc, "+CFUN: 1"), 1u) << urc;
  EXPECT_EQ(urc.find("+CFUN: 0"), std::string::npos) << urc;

  fake->IndicateRadio(RadioState{true, false});
  urc = ReadAvailable(rig->client);
  EXPECT_EQ(CountOf(urc, "+CFUN: 0"), 1u) << urc;
  EXPECT_EQ(urc.find("+CFUN: 1"), std::string::npos) << urc;
}

TEST_F(MbimRegistrationTest, UnchangedRadioStateEmitsNoCfun) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  fake->IndicateRadio(RadioState{true, true});
  std::string urc = ReadAvailable(rig->client);
  EXPECT_EQ(urc.find("+CFUN:"), std::string::npos) << urc;

  // Reindicating the same state twice is still not a transition.
  fake->IndicateRadio(RadioState{true, true});
  urc = ReadAvailable(rig->client);
  EXPECT_EQ(urc.find("+CFUN:"), std::string::npos) << urc;
}

TEST_F(MbimRegistrationTest, ModemLossEmitsCfunZero) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  fake->Disconnect();
  std::string urc = ReadAvailable(rig->client);
  EXPECT_EQ(CountOf(urc, "+CFUN: 0"), 1u) << urc;
}

TEST_F(MbimRegistrationTest, AirplaneModeEmitsCfunTransitions) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+CFUN=0\r");
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, false});
  std::string out = ReadResponse(rig->client);
  out += ReadAvailable(rig->client);
  EXPECT_EQ(CountOf(out, "+CFUN: 0"), 1u) << out;
}

// Reads one command response, at most |max_ms| after the call.
std::string ReadResponseWithin(const SharedFD& client, int max_ms,
                               int* elapsed_ms) {
  std::string response;
  const auto start = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() - start <
         std::chrono::milliseconds(max_ms)) {
    SharedFDSet read_set;
    read_set.Set(client);
    timeval timeout{0, 20 * 1000};
    if (Select(&read_set, nullptr, nullptr, &timeout) <= 0) {
      continue;
    }
    char buffer[256];
    auto bytes = client->Read(buffer, sizeof(buffer));
    if (!bytes.has_value() || *bytes == 0) {
      break;
    }
    response.append(buffer, *bytes);
    if (response.find("OK\r") != std::string::npos ||
        response.find("ERROR") != std::string::npos) {
      break;
    }
  }
  *elapsed_ms = static_cast<int>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count());
  return response;
}

TEST_F(MbimRegistrationTest, CfunQueryAnswersKnownStatesWithoutRequest) {
  for (bool on : {true, false}) {
    auto fake = std::make_shared<FakeControl>();
    auto rig = StartRig(kTmpDir, fake, RadioState{true, on},
                        SampleRegistration(), SamplePacketService());
    SendCommand(rig->client, "AT+CFUN?\r");
    int elapsed_ms = 0;
    std::string response = ReadResponseWithin(rig->client, 1500, &elapsed_ms);
    EXPECT_NE(response.find(on ? "+CFUN: 1" : "+CFUN: 0"), std::string::npos)
        << response;
    EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
    EXPECT_EQ(response.find("+CME ERROR"), std::string::npos) << response;
    EXPECT_LT(elapsed_ms, 1000);
    std::lock_guard lock(fake->mutex);
    EXPECT_EQ(fake->radio_calls.size(), 1u);  // only the initial query
  }
}

TEST_F(MbimRegistrationTest, CfunQueryWaitsForDelayedFirstRadioAnswer) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = CreateTestRig(kTmpDir, fake);
  ASSERT_TRUE(fake->WaitRadioCalls(1));

  SendCommand(rig->client, "AT+CFUN?\r");
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  {
    // The initial request is the one in flight: no second one is issued.
    std::lock_guard lock(fake->mutex);
    EXPECT_EQ(fake->radio_calls.size(), 1u);
  }
  FinishInitialSync(fake.get(), RadioState{true, true}, SampleRegistration(),
                    SamplePacketService());
  std::string out = ReadResponse(rig->client);
  EXPECT_NE(out.find("+CFUN: 1"), std::string::npos) << out;
  EXPECT_NE(out.find("OK\r"), std::string::npos) << out;
  // The answer is the report of this state: no URC repeats it.
  out = ReadAvailable(rig->client);
  EXPECT_EQ(out.find("+CFUN:"), std::string::npos) << out;
}

TEST_F(MbimRegistrationTest, CfunQueryWithoutRadioAnswerIsZeroBeforeHalTimeout) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = CreateTestRig(kTmpDir, fake);
  ASSERT_TRUE(fake->WaitRadioCalls(1));

  SendCommand(rig->client, "AT+CFUN?\r");
  int elapsed_ms = 0;
  std::string response = ReadResponseWithin(rig->client, 2300, &elapsed_ms);
  EXPECT_NE(response.find("+CFUN: 0"), std::string::npos) << response;
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CME ERROR"), std::string::npos) << response;
  EXPECT_GE(elapsed_ms, 1900);
  EXPECT_LT(elapsed_ms, 2300);

  // One answer only, even when the held request finishes later.
  FinishInitialSync(fake.get(), RadioState{true, true}, SampleRegistration(),
                    SamplePacketService());
  std::string urc = ReadAvailable(rig->client);
  EXPECT_EQ(urc.find("+CFUN: 0"), std::string::npos) << urc;
  // The answered "+CFUN: 0" was the reported state: the confirmed radio on is
  // a transition, announced once.
  EXPECT_EQ(CountOf(urc, "+CFUN: 1"), 1u) << urc;
  EXPECT_EQ(CountOf(urc, "OK\r"), 0u) << urc;
}

// A failed initial radio request whose message is empty leaves the state
// unknown with no error text to tell it from a request still in flight.
TEST_F(MbimRegistrationTest, CfunQueryAfterSilentInitialRadioFailureIsPrompt) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = CreateTestRig(kTmpDir, fake);
  ASSERT_TRUE(fake->WaitRadioCalls(1));
  fake->FinishRadio(0, std::nullopt, "");
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  ASSERT_FALSE(rig->radio->State().has_value());
  ASSERT_TRUE(rig->radio->Error().empty());
  ReadAvailable(rig->client);

  SendCommand(rig->client, "AT+CFUN?\r");
  int elapsed_ms = 0;
  std::string response = ReadResponseWithin(rig->client, 1500, &elapsed_ms);
  EXPECT_NE(response.find("+CFUN: 0"), std::string::npos) << response;
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CME ERROR"), std::string::npos) << response;
  EXPECT_LT(elapsed_ms, 1000);
}

TEST_F(MbimRegistrationTest, CfunAnsweredOnIsNotAnnouncedAgain) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+CFUN?\r");
  std::string response = ReadResponse(rig->client);
  EXPECT_NE(response.find("+CFUN: 1"), std::string::npos) << response;

  fake->IndicateRadio(RadioState{true, true});
  std::string urc = ReadAvailable(rig->client);
  EXPECT_EQ(urc.find("+CFUN:"), std::string::npos) << urc;

  fake->IndicateRadio(RadioState{true, false});
  urc = ReadAvailable(rig->client);
  EXPECT_EQ(CountOf(urc, "+CFUN: 0"), 1u) << urc;
}

TEST_F(MbimRegistrationTest, RegistrationTransitionsEmitUnsolicitedResults) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  fake->IndicateRegistration(RegisteredRoaming());
  std::string urc = ReadAvailable(rig->client);
  EXPECT_NE(urc.find("+CREG: 5"), std::string::npos) << urc;
  EXPECT_NE(urc.find("+CGREG: 5"), std::string::npos) << urc;

  EXPECT_NE(CregOf(rig).find("+CREG: 2,5,"), std::string::npos);
  EXPECT_NE(CopsOf(rig).find("+COPS: 0,2,310410"), std::string::npos);
}

TEST_F(MbimRegistrationTest, CoverageLossDropsRegistration) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  fake->IndicateRegistration(Deregistered());
  std::string urc = ReadAvailable(rig->client);
  EXPECT_NE(urc.find("+CREG: 0"), std::string::npos) << urc;
  EXPECT_NE(urc.find("+CGREG: 0"), std::string::npos) << urc;

  EXPECT_NE(CregOf(rig).find("+CREG: 2,0"), std::string::npos);
  EXPECT_NE(CgRegOf(rig).find("+CGREG: 2,0"), std::string::npos);
  EXPECT_NE(CopsOf(rig).find("+COPS: 0,0,0"), std::string::npos);

  // The failure to register must not be announced as a success later on.
  EXPECT_EQ(CregOf(rig).find("+CREG: 2,1"), std::string::npos);
}

TEST_F(MbimRegistrationTest, AirplaneModeSuppressesAnnouncements) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+CFUN=0\r");
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, false});
  ASSERT_NE(ReadResponse(rig->client).find("OK"), std::string::npos);

  // No URCs may be emitted while the radio is off.
  std::string quiet = ReadAvailable(rig->client, 400, 800);
  EXPECT_EQ(quiet.find("+CREG"), std::string::npos) << quiet;
  EXPECT_EQ(quiet.find("+CGREG"), std::string::npos) << quiet;
  EXPECT_EQ(quiet.find("+CEREG"), std::string::npos) << quiet;

  EXPECT_NE(CregOf(rig).find("+CREG: 2,0"), std::string::npos);
  EXPECT_NE(CopsOf(rig).find("+COPS: 0,0,0"), std::string::npos);

  SendCommand(rig->client, "AT+CFUN=1\r");
  ASSERT_TRUE(fake->WaitRadioCalls(3));
  fake->FinishRadio(2, RadioState{true, true});
  // The modem still holds the registration; turning the radio back on makes
  // the service re-announce it with unsolicited result codes.
  std::string restored = ReadResponse(rig->client);
  restored += ReadAvailable(rig->client);
  EXPECT_NE(restored.find("+CREG: 1"), std::string::npos) << restored;
  EXPECT_NE(CregOf(rig).find("+CREG: 2,1,"), std::string::npos);
}

TEST_F(MbimRegistrationTest, BackendDisconnectSuppressesEverything) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  fake->Disconnect();
  std::string quiet = ReadAvailable(rig->client, 400, 800);
  EXPECT_EQ(quiet.find("+CREG"), std::string::npos) << quiet;
  EXPECT_EQ(quiet.find("+CGREG"), std::string::npos) << quiet;
  EXPECT_EQ(quiet.find("+CEREG"), std::string::npos) << quiet;

  EXPECT_NE(CregOf(rig).find("+CREG: 2,0"), std::string::npos);
  EXPECT_NE(CgRegOf(rig).find("+CGREG: 2,0"), std::string::npos);
  EXPECT_NE(CopsOf(rig).find("+COPS: 0,0,0"), std::string::npos);

  // The HAL accepts only "+CFUN: <n>": a lost modem reads as radio off.
  SendCommand(rig->client, "AT+CFUN?\r");
  std::string response = ReadResponse(rig->client);
  EXPECT_NE(response.find("+CFUN: 0"), std::string::npos) << response;
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CME ERROR"), std::string::npos) << response;
}

TEST_F(MbimRegistrationTest, PacketServiceControlsDataRegistration) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  PacketService detached;
  detached.state = MbimBackend::PacketServiceDetached;
  fake->IndicatePacketService(detached);
  std::string urc = ReadAvailable(rig->client);
  EXPECT_NE(urc.find("+CGREG: 0"), std::string::npos) << urc;

  EXPECT_NE(CgRegOf(rig).find("+CGREG: 2,0"), std::string::npos);
  // Voice registration is unaffected by a packet-service detach.
  EXPECT_NE(CregOf(rig).find("+CREG: 2,1,"), std::string::npos);

  fake->IndicatePacketService(SamplePacketService());
  urc = ReadAvailable(rig->client);
  EXPECT_NE(urc.find("+CGREG: 1"), std::string::npos) << urc;
  EXPECT_NE(CgRegOf(rig).find("+CGREG: 2,1,"), std::string::npos);
}

TEST_F(MbimRegistrationTest, TechnologyFollowsMbimPacketService) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  // LTE by default.
  EXPECT_NE(CregOf(rig).find(",7"), std::string::npos);
  SendCommand(rig->client, "AT+CTEC?\r");
  EXPECT_NE(ReadResponse(rig->client).find("+CTEC: 32,"), std::string::npos);

  PacketService nr;
  nr.state = MbimBackend::PacketServiceAttached;
  nr.highest_data_class = MbimBackend::DataClass5gSa;
  fake->IndicatePacketService(nr);
  ASSERT_TRUE(WaitFor([&] {
    SendCommand(rig->client, "AT+CTEC?\r");
    return ReadResponse(rig->client).find("+CTEC: 64,") != std::string::npos;
  }));
  EXPECT_NE(CregOf(rig).find(",12"), std::string::npos);
}

TEST_F(MbimRegistrationTest, ManualRegistrationUsesMbimSet) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+COPS=1,2,\"310410\"\r");
  ASSERT_TRUE(fake->WaitRegistrationCalls(2));
  ASSERT_TRUE(fake->registration_calls[1].has_value());
  EXPECT_EQ(fake->registration_calls[1]->provider_id, "310410");
  EXPECT_EQ(fake->registration_calls[1]->action,
            MbimBackend::RegisterModeManual);
  RegistrationState roaming = RegisteredRoaming();
  roaming.register_mode = MbimBackend::RegisterModeManual;
  fake->FinishRegistration(1, roaming);
  EXPECT_NE(ReadResponse(rig->client).find("OK"), std::string::npos);
  EXPECT_NE(CopsOf(rig).find("+COPS: 1,2,310410"), std::string::npos);

  // Automatic selection is a purely local mode change and must not poke
  // the modem.
  SendCommand(rig->client, "AT+COPS=0\r");
  EXPECT_NE(ReadResponse(rig->client).find("OK"), std::string::npos);
  ASSERT_TRUE(fake->WaitRegistrationCalls(2));
}

TEST_F(MbimRegistrationTest, CopsDeregistrationDetachesPacketService) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  SendCommand(rig->client, "AT+COPS=2\r");
  ASSERT_TRUE(fake->WaitPacketServiceCalls(2));
  ASSERT_TRUE(fake->packet_service_calls[1].has_value());
  EXPECT_FALSE(*fake->packet_service_calls[1]);
  PacketService detached;
  detached.state = MbimBackend::PacketServiceDetached;
  fake->FinishPacketService(1, detached);
  EXPECT_NE(ReadResponse(rig->client).find("OK"), std::string::npos);
}

// Sends |command| and expects |answer| between 1800 ms (the deadline) and
// kHalBudget after it.
void ExpectAnsweredAtDeadline(const std::unique_ptr<MbimTestRig>& rig,
                              const std::string& command,
                              const std::string& answer) {
  const auto sent = std::chrono::steady_clock::now();
  SendCommand(rig->client, command + "\r");
  const std::string response =
      ReadFinalAnswer(rig->client, std::chrono::milliseconds(3000));
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  EXPECT_NE(response.find(answer), std::string::npos) << command << ": "
                                                      << response;
  EXPECT_GE(elapsed, std::chrono::milliseconds(1800)) << command;
  EXPECT_LT(elapsed, kHalBudget) << command;
}

TEST_F(MbimRegistrationTest, HeldRadioSetAnswersOkAtDeadline) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  ExpectAnsweredAtDeadline(rig, "AT+CFUN=0", "OK\r");
  // AT+CFUN? reports the state the modem last confirmed: still on.
  SendCommand(rig->client, "AT+CFUN?\r");
  std::string response = ReadResponse(rig->client);
  EXPECT_NE(response.find("+CFUN: 1"), std::string::npos) << response;

  // The modem applies it later: announced once, no second final answer.
  ASSERT_TRUE(fake->WaitRadioCalls(2));
  fake->FinishRadio(1, RadioState{true, false});
  const std::string late = ReadAvailable(rig->client);
  EXPECT_EQ(CountOf(late, "+CFUN: 0"), 1u) << late;
  EXPECT_EQ(late.find("OK\r"), std::string::npos) << late;
  EXPECT_EQ(late.find("ERROR"), std::string::npos) << late;
}

TEST_F(MbimRegistrationTest, HeldManualRegistrationAnswersCme100AtDeadline) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  ExpectAnsweredAtDeadline(rig, "AT+COPS=1,2,\"310410\"", "+CME ERROR: 100");
  ASSERT_TRUE(fake->WaitRegistrationCalls(2));
  RegistrationState roaming = RegisteredRoaming();
  roaming.register_mode = MbimBackend::RegisterModeManual;
  fake->FinishRegistration(1, roaming);
  // The registration is reported; the late answer is not.
  const std::string late = ReadAvailable(rig->client);
  EXPECT_NE(late.find("+CREG:"), std::string::npos) << late;
  EXPECT_EQ(late.find("OK\r"), std::string::npos) << late;
  EXPECT_EQ(late.find("ERROR"), std::string::npos) << late;
  EXPECT_NE(CopsOf(rig).find("+COPS: 1,2,310410"), std::string::npos);
}

TEST_F(MbimRegistrationTest, HeldDeregistrationAnswersCme100AtDeadline) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());

  ExpectAnsweredAtDeadline(rig, "AT+COPS=2", "+CME ERROR: 100");
  ASSERT_TRUE(fake->WaitPacketServiceCalls(2));
  PacketService detached;
  detached.state = MbimBackend::PacketServiceDetached;
  fake->FinishPacketService(1, detached);
  const std::string late = ReadAvailable(rig->client);
  EXPECT_EQ(late.find("OK\r"), std::string::npos) << late;
  EXPECT_EQ(late.find("ERROR"), std::string::npos) << late;
}

std::string ReadNvramFile() {
  std::ifstream in(NvramConfig::ConfigFileLocation(), std::ios::binary);
  std::stringstream out;
  out << in.rdbuf();
  return out.str();
}

// The modem owns network selection: in MBIM mode +COPS= changes nothing in the
// nvram shared with a later boot without a modem.
TEST_F(MbimRegistrationTest, OperatorSelectionNotWrittenToNvram) {
  auto fake = std::make_shared<FakeControl>();
  auto rig = StartRig(kTmpDir, fake, RadioState{true, true},
                      SampleRegistration(), SamplePacketService());
  // A known state, whatever the tests before left; theirs is put back at the
  // end for the tests after, which read it at construction.
  auto instance = NvramConfig::Get()->ForInstance(0);
  struct Restore {
    NvramConfig::InstanceSpecific instance;
    std::string numeric;
    int mode;
    ~Restore() {
      instance.set_operator_numeric(numeric);
      instance.set_network_selection_mode(mode);
      NvramConfig::SaveToFile();
    }
  } restore{instance, instance.operator_numeric(),
            instance.network_selection_mode()};
  std::string numeric = "99999";
  instance.set_operator_numeric(numeric);
  instance.set_network_selection_mode(0);
  NvramConfig::SaveToFile();
  const std::string file = ReadNvramFile();
  ASSERT_NE(file.find("99999"), std::string::npos) << file;

  SendCommand(rig->client, "AT+COPS=1,2,\"310410\"\r");
  ASSERT_TRUE(fake->WaitRegistrationCalls(2));
  RegistrationState roaming = RegisteredRoaming();
  roaming.register_mode = MbimBackend::RegisterModeManual;
  fake->FinishRegistration(1, roaming);
  EXPECT_NE(ReadResponse(rig->client).find("OK"), std::string::npos);
  EXPECT_NE(CopsOf(rig).find("+COPS: 1,2,310410"), std::string::npos);

  SendCommand(rig->client, "AT+COPS=0\r");
  EXPECT_NE(ReadResponse(rig->client).find("OK"), std::string::npos);
  SendCommand(rig->client, "AT+COPS=3,2\r");
  EXPECT_NE(ReadResponse(rig->client).find("OK"), std::string::npos);

  SendCommand(rig->client, "AT+COPS=2\r");
  ASSERT_TRUE(fake->WaitPacketServiceCalls(2));
  PacketService detached;
  detached.state = MbimBackend::PacketServiceDetached;
  fake->FinishPacketService(1, detached);
  EXPECT_NE(ReadResponse(rig->client).find("OK"), std::string::npos);

  EXPECT_EQ(instance.operator_numeric(), numeric);
  EXPECT_EQ(instance.network_selection_mode(), 0);
  EXPECT_EQ(ReadNvramFile(), file);
}

}  // namespace
}  // namespace cuttlefish
