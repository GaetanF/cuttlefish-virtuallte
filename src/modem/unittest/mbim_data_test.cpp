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

// T5: PDP contexts driven by MBIM CONNECT / IP_CONFIGURATION.

#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/data_service.h"
#include "cuttlefish/host/commands/modem_simulator/device_config.h"
#include "cuttlefish/host/commands/modem_simulator/unittest/mbim_test_setup.h"

namespace fs = std::filesystem;

using namespace cuttlefish;
using namespace cuttlefish::testing;

namespace cuttlefish {
namespace {

const std::string kTmpDir = MbimTestTmpDir("mbim_data_test");

class MbimDataTest : public ::testing::Test {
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

  // Defines cid 1 and activates it, completing the MBIM CONNECT and, unless
  // asked otherwise, the IP_CONFIGURATION query that follows it.
  void Activate(bool finish_ip_configuration = true) {
    ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\"").find("OK"),
              std::string::npos);
    SendCommand(rig_->client, "AT+CGACT=1,1\r");
    ASSERT_TRUE(fake_->WaitConnectCalls(1));
    ConnectState state;
    state.session_id = 0;
    state.activation_state = MbimBackend::ActivationStateActivated;
    fake_->FinishConnect(0, state);
    std::string response = ReadResponse(rig_->client);
    ASSERT_NE(response.find("OK\r"), std::string::npos) << response;
    if (finish_ip_configuration) {
      ASSERT_TRUE(fake_->WaitIpConfigurationCalls(1));
      IpConfiguration ip;
      ip.session_id = 0;
      fake_->FinishIpConfiguration(0, ip);
    }
  }

  // The exact sequence of the reference RIL's RIL_REQUEST_SETUP_DATA_CALL
  // (device/google/cuttlefish reference-ril.c, Android 13 to 16).
  // Sends everything the RIL sends before ATD*99***1# and checks that none
  // of it reaches the modem.
  void DefineLikeRil(int cid, const std::string& apn) {
    size_t before;
    {
      std::lock_guard lock(fake_->mutex);
      before = fake_->connect_calls.size();
    }
    EXPECT_NE(Command("AT+CGDCONT=" + std::to_string(cid) + ",\"IP\",\"" + apn +
                      "\",,0,0")
                  .find("OK"),
              std::string::npos);
    EXPECT_NE(Command("AT+CGQREQ=1").find("OK"), std::string::npos);
    EXPECT_NE(Command("AT+CGQMIN=1").find("OK"), std::string::npos);
    EXPECT_NE(Command("AT+CGEREP=1,0").find("OK"), std::string::npos);
    // cid 0 is never defined: an error the RIL ignores.
    EXPECT_NE(Command("AT+CGACT=1,0").find("+CME ERROR"), std::string::npos);
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->connect_calls.size(), before);
  }

  // Completes CONNECT call <index> (query or set) for session 0.
  void FinishSessionState(size_t index, int activation_state) {
    ConnectState state;
    state.session_id = 0;
    state.activation_state = activation_state;
    fake_->FinishConnect(index, state);
  }

  // AT+CGCONTRDP=<cid> on an inactive context, outside a setup: the modem
  // is asked, reports no session, and nothing is connected.
  std::string ReadDynamicParamOfInactiveSession(int cid) {
    size_t before;
    {
      std::lock_guard lock(fake_->mutex);
      before = fake_->connect_calls.size();
    }
    SendCommand(rig_->client, "AT+CGCONTRDP=" + std::to_string(cid) + "\r");
    EXPECT_TRUE(fake_->WaitConnectCalls(before + 1));
    FinishSessionState(before, MbimBackend::ActivationStateDeactivated);
    std::string response = ReadResponse(rig_->client);
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->connect_calls.size(), before + 1);
    return response;
  }

  // The Android 17 setup of cid 1, against a modem that already has the
  // session.
  void SetUpLikeAndroid17() {
    ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
              std::string::npos);
    SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
    ASSERT_TRUE(fake_->WaitConnectCalls(1));
    FinishSessionState(0, MbimBackend::ActivationStateActivated);
    ASSERT_NE(ReadResponse(rig_->client).find("+CGCONTRDP: 1,"),
              std::string::npos);
    ASSERT_TRUE(fake_->WaitIpConfigurationCalls(1));
    fake_->FinishIpConfiguration(0, IpConfiguration{});
  }

  std::shared_ptr<FakeControl> fake_;
  std::unique_ptr<MbimTestRig> rig_;
};

TEST_F(MbimDataTest, DefinedContextIsInactiveUntilConnected) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\"").find("OK"),
            std::string::npos);
  std::string response = Command("AT+CGACT?");
  EXPECT_NE(response.find("+CGACT: 1,0"), std::string::npos) << response;
  std::lock_guard lock(fake_->mutex);
  EXPECT_TRUE(fake_->connect_calls.empty());
}

TEST_F(MbimDataTest, ActivationSendsConnectForSessionAndApn) {
  Activate(/*finish_ip_configuration=*/false);
  {
    std::lock_guard lock(fake_->mutex);
    ASSERT_TRUE(fake_->connect_calls.at(0).has_value());
    const auto& request = *fake_->connect_calls.at(0);
    EXPECT_TRUE(request.activate);
    EXPECT_EQ(request.session_id, 0u);  // cid 1 -> MBIM session 0
    EXPECT_EQ(request.access_string, "internet");
    EXPECT_EQ(request.ip_type, MbimBackend::ContextIpTypeIpv4);
  }
  // 27.007 state: 1 = activated.
  std::string response = Command("AT+CGACT?");
  EXPECT_NE(response.find("+CGACT: 1,1"), std::string::npos) << response;

  // The modem's IP configuration is fetched but never reported to Android:
  // CGCONTRDP keeps the Cuttlefish internal addressing.
  ASSERT_TRUE(fake_->WaitIpConfigurationCalls(1));
  IpConfiguration ip;
  ip.session_id = 0;
  ip.ipv4_address = 0x0a2d0002;  // 10.45.0.2
  fake_->FinishIpConfiguration(0, ip);
  response = Command("AT+CGCONTRDP=1");
  EXPECT_NE(response.find(modem::DeviceConfig::ril_address_and_prefix()),
            std::string::npos)
      << response;
  EXPECT_EQ(response.find("10.45.0.2"), std::string::npos) << response;
}

TEST_F(MbimDataTest, RejectedIpConfigurationKeepsSessionAndRadio) {
  Activate(/*finish_ip_configuration=*/false);
  ASSERT_TRUE(fake_->WaitIpConfigurationCalls(1));
  fake_->FinishIpConfiguration(0, std::nullopt,
                               TransportError::Rejected(2, "failure"));
  std::string response = Command("AT+CGACT?");
  EXPECT_NE(response.find("+CGACT: 1,1"), std::string::npos) << response;
  EXPECT_TRUE(rig_->radio->Available());
}

TEST_F(MbimDataTest, RejectedConnectReturnsErrorAndStaysInactive) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\"").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGACT=1,1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  fake_->FinishConnect(0, std::nullopt,
                       TransportError::Rejected(33, "not subscribed"));
  std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CME ERROR: 30"), std::string::npos) << response;
  response = Command("AT+CGACT?");
  EXPECT_NE(response.find("+CGACT: 1,0"), std::string::npos) << response;
  // The radio is still usable after a rejection.
  EXPECT_TRUE(rig_->radio->Available());
}

TEST_F(MbimDataTest, ActivationRequiresRegistration) {
  fake_->IndicateRegistration(
      SampleRegistration(MbimBackend::RegisterStateSearching));
  ASSERT_TRUE(WaitFor([&] {
    auto registration = rig_->radio->Registration();
    return registration && !registration->IsRegistered();
  }));
  ReadAvailable(rig_->client);
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\"").find("OK"),
            std::string::npos);
  std::string response = Command("AT+CGACT=1,1");
  EXPECT_NE(response.find("+CME ERROR: 30"), std::string::npos) << response;
  std::lock_guard lock(fake_->mutex);
  EXPECT_TRUE(fake_->connect_calls.empty());
}

TEST_F(MbimDataTest, UndefinedCidIsRejectedWithoutMbimTraffic) {
  std::string response = Command("AT+CGACT=1,5");
  EXPECT_NE(response.find("+CME ERROR: 21"), std::string::npos) << response;
  std::lock_guard lock(fake_->mutex);
  EXPECT_TRUE(fake_->connect_calls.empty());
}

TEST_F(MbimDataTest, Ipv4v6ContextRequestsDualStack) {
  ASSERT_NE(Command("AT+CGDCONT=2,\"IPV4V6\",\"ims\"").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGACT=1,2\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->connect_calls.at(0)->session_id, 1u);
    EXPECT_EQ(fake_->connect_calls.at(0)->access_string, "ims");
    EXPECT_EQ(fake_->connect_calls.at(0)->ip_type,
              MbimBackend::ContextIpTypeIpv4v6);
  }
  ConnectState state;
  state.activation_state = MbimBackend::ActivationStateActivated;
  fake_->FinishConnect(0, state);
  EXPECT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);
}

TEST_F(MbimDataTest, DeactivationSendsDisconnect) {
  Activate();
  SendCommand(rig_->client, "AT+CGACT=0,1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(2));
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_FALSE(fake_->connect_calls.at(1)->activate);
    EXPECT_EQ(fake_->connect_calls.at(1)->session_id, 0u);
  }
  ConnectState state;
  state.activation_state = MbimBackend::ActivationStateDeactivated;
  fake_->FinishConnect(1, state);
  std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
  // Android asked for it: no network-initiated event.
  EXPECT_EQ(response.find("+CGEV"), std::string::npos) << response;
  response = Command("AT+CGACT?");
  EXPECT_NE(response.find("+CGACT: 1,0"), std::string::npos) << response;
}

TEST_F(MbimDataTest, NetworkReleaseIsReportedSpontaneously) {
  Activate();
  ConnectState released;
  released.session_id = 0;
  released.activation_state = MbimBackend::ActivationStateDeactivated;
  fake_->IndicateConnect(released);
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_NE(urc.find("+CGEV: NW PDN DEACT 1"), std::string::npos) << urc;
  std::string response = Command("AT+CGACT?");
  EXPECT_NE(response.find("+CGACT: 1,0"), std::string::npos) << response;
}

TEST_F(MbimDataTest, ReleaseOfAnotherSessionIsIgnored) {
  Activate();
  ConnectState released;
  released.session_id = 4;
  released.activation_state = MbimBackend::ActivationStateDeactivated;
  fake_->IndicateConnect(released);
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_EQ(urc.find("+CGEV"), std::string::npos) << urc;
  std::string response = Command("AT+CGACT?");
  EXPECT_NE(response.find("+CGACT: 1,1"), std::string::npos) << response;
}

TEST_F(MbimDataTest, PacketDetachReleasesSessions) {
  Activate();
  PacketService detached;
  detached.state = MbimBackend::PacketServiceDetached;
  fake_->IndicatePacketService(detached);
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_NE(urc.find("+CGEV: NW PDN DEACT 1"), std::string::npos) << urc;
}

TEST_F(MbimDataTest, RadioOffReleasesSessions) {
  Activate();
  fake_->IndicateRadio(RadioState{true, false});
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_NE(urc.find("+CGEV: NW PDN DEACT 1"), std::string::npos) << urc;
}

TEST_F(MbimDataTest, LostBackendReleasesSessions) {
  Activate();
  fake_->Disconnect("device removed");
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_NE(urc.find("+CGEV: NW PDN DEACT 1"), std::string::npos) << urc;
  // Deactivating afterwards still succeeds: there is no session left.
  std::string response = Command("AT+CGACT=0,1");
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
}

TEST_F(MbimDataTest, SetupConnectsTheContextTheRilDefined) {
  DefineLikeRil(1, "internet");
  SendCommand(rig_->client, "ATD*99***1#\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_TRUE(fake_->connect_calls.at(0)->activate);
    EXPECT_EQ(fake_->connect_calls.at(0)->session_id, 0u);
    EXPECT_EQ(fake_->connect_calls.at(0)->access_string, "internet");
  }
  // No answer before the modem has answered.
  EXPECT_EQ(ReadAvailable(rig_->client).find("OK"), std::string::npos);
  ConnectState state;
  state.activation_state = MbimBackend::ActivationStateActivated;
  fake_->FinishConnect(0, state);
  EXPECT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,1"), std::string::npos);
  EXPECT_NE(Command("AT+CGCONTRDP=1").find("+CGCONTRDP: 1,"),
            std::string::npos);
}

TEST_F(MbimDataTest, RejectedSessionIsNeverConfirmed) {
  DefineLikeRil(1, "internet");
  SendCommand(rig_->client, "ATD*99***1#\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  fake_->FinishConnect(0, std::nullopt,
                       TransportError::Rejected(33, "not subscribed"));
  // Each of these fails the RIL's setup on its own.
  EXPECT_NE(ReadResponse(rig_->client).find("+CME ERROR: 30"),
            std::string::npos);
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,0"), std::string::npos);
  EXPECT_NE(ReadDynamicParamOfInactiveSession(1).find("+CME ERROR"),
            std::string::npos);
}

TEST_F(MbimDataTest, DialsTheDefinedCidNotTheHardcodedOne) {
  // The RIL took cid 2 but still dials *99***1#.
  DefineLikeRil(2, "ims");
  SendCommand(rig_->client, "ATD*99***1#\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->connect_calls.at(0)->session_id, 1u);
  EXPECT_EQ(fake_->connect_calls.at(0)->access_string, "ims");
}

TEST_F(MbimDataTest, SetupOfAnActiveContextIsReconfirmed) {
  DefineLikeRil(1, "internet");
  SendCommand(rig_->client, "ATD*99***1#\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  ConnectState state;
  state.activation_state = MbimBackend::ActivationStateActivated;
  fake_->FinishConnect(0, state);
  ASSERT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);
  ASSERT_TRUE(fake_->WaitIpConfigurationCalls(1));
  fake_->FinishIpConfiguration(0, IpConfiguration{});

  // The RIL never tells the modem about a deactivation, so a new setup of
  // the same cid asks the modem again instead of trusting our state.
  DefineLikeRil(1, "internet");
  SendCommand(rig_->client, "ATD*99***1#\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(2));
  state.activation_state = MbimBackend::ActivationStateDeactivated;
  fake_->FinishConnect(1, state);
  EXPECT_NE(ReadResponse(rig_->client).find("+CME ERROR: 30"),
            std::string::npos);
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,0"), std::string::npos);
}

TEST_F(MbimDataTest, SetupAfterAFailedOneStillMatchesTheRilIndexes) {
  // The RIL does not free its slot after a failed setup: the retry uses
  // cid 2. It accepts the setup only if AT+CGACT? has a line per cid up to
  // that one, line k being cid k+1.
  DefineLikeRil(1, "internet");
  SendCommand(rig_->client, "ATD*99***1#\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  fake_->FinishConnect(0, std::nullopt, TransportError::Rejected(26, "busy"));
  ASSERT_NE(ReadResponse(rig_->client).find("+CME ERROR"), std::string::npos);

  DefineLikeRil(2, "internet");
  SendCommand(rig_->client, "ATD*99***1#\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(2));
  ConnectState state;
  state.activation_state = MbimBackend::ActivationStateActivated;
  fake_->FinishConnect(1, state);
  ASSERT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);

  const std::string list = Command("AT+CGACT?");
  const auto first = list.find("+CGACT: 1,0");
  const auto second = list.find("+CGACT: 2,1");
  ASSERT_NE(first, std::string::npos) << list;
  ASSERT_NE(second, std::string::npos) << list;
  EXPECT_LT(first, second) << list;
  EXPECT_NE(Command("AT+CGCONTRDP=2").find("+CGCONTRDP: 2,"),
            std::string::npos);
}

TEST_F(MbimDataTest, ActivatingSessionIsNotConfirmedToTheRil) {
  DefineLikeRil(1, "internet");
  SendCommand(rig_->client, "ATD*99***1#\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  ConnectState state;
  state.activation_state = MbimBackend::ActivationStateActivating;
  fake_->FinishConnect(0, state);
  EXPECT_NE(ReadResponse(rig_->client).find("+CME ERROR: 30"),
            std::string::npos);
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,0"), std::string::npos);
  EXPECT_NE(ReadDynamicParamOfInactiveSession(1).find("+CME ERROR"),
            std::string::npos);
}

// Android 17's RIL sets up a data call with exactly this, and nothing else:
//   AT+CGDCONT=1,"IP","internet",,0,0
//   AT+CGCONTRDP=1
// No AT+CGACT, no ATD*99. Before, that answered +CME ERROR: 21, because the
// context was only activated by those commands.
TEST_F(MbimDataTest, Android17SetupUsesTheSessionTheModemAlreadyHas) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  {
    std::lock_guard lock(fake_->mutex);
    ASSERT_EQ(fake_->connect_queries, std::vector<uint32_t>{0u});
  }
  // No answer before the modem has answered.
  EXPECT_EQ(ReadAvailable(rig_->client).find("OK"), std::string::npos);
  FinishSessionState(0, MbimBackend::ActivationStateActivated);

  const std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CGCONTRDP: 1,5,\"internet\"," +
                          modem::DeviceConfig::ril_address_and_prefix()),
            std::string::npos)
      << response;
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;

  // The modem's addressing is read for session 0, and not reported to
  // Android.
  ASSERT_TRUE(fake_->WaitIpConfigurationCalls(1));
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->ip_configuration_calls.at(0), 0u);
  }
  IpConfiguration ip;
  ip.session_id = 0;
  ip.ipv4_address = 0x0a2d0002;  // 10.45.0.2
  fake_->FinishIpConfiguration(0, ip);
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,1"), std::string::npos);
  EXPECT_EQ(Command("AT+CGCONTRDP=1").find("10.45.0.2"), std::string::npos);

  // The active session was never connected a second time.
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->connect_calls.size(), 1u);
}

TEST_F(MbimDataTest, Android17SetupConnectsASessionTheModemDoesNotHave) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  FinishSessionState(0, MbimBackend::ActivationStateDeactivated);
  ASSERT_TRUE(fake_->WaitConnectCalls(2));
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->connect_queries.size(), 1u);
    ASSERT_TRUE(fake_->connect_calls.at(1).has_value());
    EXPECT_TRUE(fake_->connect_calls.at(1)->activate);
    EXPECT_EQ(fake_->connect_calls.at(1)->session_id, 0u);
    EXPECT_EQ(fake_->connect_calls.at(1)->access_string, "internet");
  }
  EXPECT_EQ(ReadAvailable(rig_->client).find("OK"), std::string::npos);
  FinishSessionState(1, MbimBackend::ActivationStateActivated);
  const std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CGCONTRDP: 1,"), std::string::npos) << response;
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
  ASSERT_TRUE(fake_->WaitIpConfigurationCalls(1));
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,1"), std::string::npos);
}

TEST_F(MbimDataTest, Android17SetupNeverConfirmsAnInactiveSession) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  FinishSessionState(0, MbimBackend::ActivationStateDeactivated);
  ASSERT_TRUE(fake_->WaitConnectCalls(2));
  // The network accepted the request but the session is not up yet.
  FinishSessionState(1, MbimBackend::ActivationStateActivating);
  const std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CME ERROR: 30"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CGCONTRDP"), std::string::npos) << response;
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,0"), std::string::npos);
}

TEST_F(MbimDataTest, Android17SetupDoesNotConnectAnActivatingSession) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  FinishSessionState(0, MbimBackend::ActivationStateActivating);
  EXPECT_NE(ReadResponse(rig_->client).find("+CME ERROR: 30"),
            std::string::npos);
  EXPECT_EQ(ReadAvailable(rig_->client), "");
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->connect_calls.size(), 1u);  // the query only
}

TEST_F(MbimDataTest, Android17SetupFailsWhenTheSessionStateIsUnknown) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  fake_->FinishConnect(0, std::nullopt, TransportError("timeout"));
  EXPECT_NE(ReadResponse(rig_->client).find("+CME ERROR: 30"),
            std::string::npos);
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->connect_calls.size(), 1u);
}

// Sends AT+CGCONTRDP=1 and expects +CME ERROR: 100 at the deadline, before
// the HAL's 3 s timeout.
void ExpectSetupAnsweredAtDeadline(const SharedFD& client) {
  const auto sent = std::chrono::steady_clock::now();
  SendCommand(client, "AT+CGCONTRDP=1\r");
  const std::string response =
      ReadFinalAnswer(client, std::chrono::milliseconds(3000));
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  EXPECT_NE(response.find("+CME ERROR: 100"), std::string::npos) << response;
  EXPECT_GE(elapsed, std::chrono::milliseconds(1800));
  EXPECT_LT(elapsed, kHalBudget);
}

// Starts a setup of cid 1 on "internet" whose CONNECT is still running when
// AT+CGCONTRDP=1 is answered at the deadline. The CONNECT set is call 1.
void StartSetupPastTheDeadline(FakeControl* fake, const SharedFD& client) {
  SendCommand(client, "AT+CGDCONT=1,\"IP\",\"internet\",,0,0\r");
  ASSERT_NE(ReadResponse(client).find("OK"), std::string::npos);
  std::thread modem([fake] {
    ASSERT_TRUE(fake->WaitConnectCalls(1));
    ConnectState state;
    state.activation_state = MbimBackend::ActivationStateDeactivated;
    fake->FinishConnect(0, state);
  });
  ExpectSetupAnsweredAtDeadline(client);
  modem.join();
  ASSERT_TRUE(fake->WaitConnectCalls(2));
}

// Expects CONNECT call |index| to deactivate session 0 on |apn|.
void ExpectRelease(FakeControl* fake, size_t index, const std::string& apn) {
  ASSERT_TRUE(fake->WaitConnectCalls(index + 1));
  std::lock_guard lock(fake->mutex);
  ASSERT_TRUE(fake->connect_calls.at(index).has_value());
  EXPECT_FALSE(fake->connect_calls.at(index)->activate);
  EXPECT_EQ(fake->connect_calls.at(index)->session_id, 0u);
  EXPECT_EQ(fake->connect_calls.at(index)->access_string, apn);
}

// Android took the setup as failed: a session the network activates later,
// with no setup of that context waiting for it, is released, never confirmed.
TEST_F(MbimDataTest, Android17SessionActivatedAfterTheDeadlineIsReleased) {
  ASSERT_NO_FATAL_FAILURE(StartSetupPastTheDeadline(fake_.get(), rig_->client));
  FinishSessionState(1, MbimBackend::ActivationStateActivated);
  const std::string late = ReadAvailable(rig_->client);
  EXPECT_EQ(late.find("OK\r"), std::string::npos) << late;
  EXPECT_EQ(late.find("+CGCONTRDP"), std::string::npos) << late;
  ASSERT_NO_FATAL_FAILURE(ExpectRelease(fake_.get(), 2, "internet"));
  FinishSessionState(2, MbimBackend::ActivationStateDeactivated);
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,0"), std::string::npos);
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->connect_calls.size(), 3u);  // no retry of its own
}

// Android's retry of the same context is waiting when the session comes up:
// the session is kept for it, and confirmed without connecting twice.
TEST_F(MbimDataTest, Android17SessionActivatedAfterTheDeadlineServesTheRetry) {
  ASSERT_NO_FATAL_FAILURE(StartSetupPastTheDeadline(fake_.get(), rig_->client));
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  // Commands are handled in order: once AT+CGACT? is answered, the setup has
  // asked its CONNECT query, which waits behind the CONNECT set on the
  // control lane.
  ASSERT_NE(Command("AT+CGACT?").find("OK"), std::string::npos);
  FinishSessionState(1, MbimBackend::ActivationStateActivated);
  ASSERT_TRUE(fake_->WaitConnectCalls(3));
  FinishSessionState(2, MbimBackend::ActivationStateActivated);
  const std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CGCONTRDP: 1,5,\"internet\""), std::string::npos)
      << response;
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,1"), std::string::npos);
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->connect_queries.size(), 2u);
  EXPECT_EQ(fake_->connect_calls.size(), 3u);  // one CONNECT set only
}

// The HAL reuses a released cid for its next setup: a session the network
// activated late on "internet" is not confirmed as the "ims" bearer.
TEST_F(MbimDataTest, Android17SessionOfAnotherApnIsNotAdopted) {
  ASSERT_NO_FATAL_FAILURE(StartSetupPastTheDeadline(fake_.get(), rig_->client));
  ASSERT_NE(Command("AT+CGDCONT=1,\"IPV4V6\",\"ims\",,0,0").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  ASSERT_NE(Command("AT+CGACT?").find("OK"), std::string::npos);  // as above
  FinishSessionState(1, MbimBackend::ActivationStateActivated);
  // The ims setup's query finds the session still up.
  ASSERT_TRUE(fake_->WaitConnectCalls(3));
  FinishSessionState(2, MbimBackend::ActivationStateActivated);
  const std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CME ERROR: 30"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CGCONTRDP"), std::string::npos) << response;
  ASSERT_NO_FATAL_FAILURE(ExpectRelease(fake_.get(), 3, "internet"));
  FinishSessionState(3, MbimBackend::ActivationStateDeactivated);
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,0"), std::string::npos);

  // The retry connects ims.
  ASSERT_NE(Command("AT+CGDCONT=1,\"IPV4V6\",\"ims\",,0,0").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(5));
  FinishSessionState(4, MbimBackend::ActivationStateDeactivated);
  ASSERT_TRUE(fake_->WaitConnectCalls(6));
  {
    std::lock_guard lock(fake_->mutex);
    ASSERT_TRUE(fake_->connect_calls.at(5).has_value());
    EXPECT_TRUE(fake_->connect_calls.at(5)->activate);
    EXPECT_EQ(fake_->connect_calls.at(5)->access_string, "ims");
  }
  FinishSessionState(5, MbimBackend::ActivationStateActivated);
  EXPECT_NE(ReadResponse(rig_->client).find("+CGCONTRDP: 1,5,\"ims\""),
            std::string::npos);
  DataService* data = rig_->simulator->data_service_for_testing();
  EXPECT_TRUE(WaitFor([&] { return data->MbimSetupCountForTesting() == 0; }));
}

// Each setup is tracked until it is answered and its CONNECT has finished,
// whichever way it ends: repeated setups leave nothing behind.
TEST_F(MbimDataTest, Android17SetupsAreNotTrackedOnceDone) {
  DataService* data = rig_->simulator->data_service_for_testing();
  for (size_t i = 0; i < 3; ++i) {
    ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
              std::string::npos);
    SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
    ASSERT_TRUE(fake_->WaitConnectCalls(2 * i + 1));
    FinishSessionState(2 * i, MbimBackend::ActivationStateDeactivated);
    ASSERT_TRUE(fake_->WaitConnectCalls(2 * i + 2));
    FinishSessionState(2 * i + 1, MbimBackend::ActivationStateActivating);
    EXPECT_NE(ReadResponse(rig_->client).find("+CME ERROR: 30"),
              std::string::npos);
    EXPECT_TRUE(WaitFor([&] { return data->MbimSetupCountForTesting() == 0; }))
        << i;
  }
}

TEST_F(MbimDataTest, Android17SetupIsNotPursuedAfterTheDeadline) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
            std::string::npos);
  ExpectSetupAnsweredAtDeadline(rig_->client);
  // The query comes back after the answer: nothing is connected.
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  FinishSessionState(0, MbimBackend::ActivationStateDeactivated);
  EXPECT_EQ(ReadAvailable(rig_->client), "");
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->connect_calls.size(), 1u);
  }
  // The context is still the one being set up: reading it again connects.
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(2));
  FinishSessionState(1, MbimBackend::ActivationStateDeactivated);
  ASSERT_TRUE(fake_->WaitConnectCalls(3));
  {
    std::lock_guard lock(fake_->mutex);
    ASSERT_TRUE(fake_->connect_calls.at(2).has_value());
    EXPECT_TRUE(fake_->connect_calls.at(2)->activate);
  }
  FinishSessionState(2, MbimBackend::ActivationStateActivated);
  EXPECT_NE(ReadResponse(rig_->client).find("+CGCONTRDP: 1,"),
            std::string::npos);
}

TEST_F(MbimDataTest, ReadAfterADeactivationDoesNotReconnect) {
  Activate();  // AT+CGDCONT=1,... then AT+CGACT=1,1
  SendCommand(rig_->client, "AT+CGACT=0,1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(2));
  ConnectState state;
  state.activation_state = MbimBackend::ActivationStateDeactivated;
  fake_->FinishConnect(1, state);
  ASSERT_NE(ReadResponse(rig_->client).find("OK\r"), std::string::npos);
  EXPECT_NE(ReadDynamicParamOfInactiveSession(1).find("+CME ERROR: 21"),
            std::string::npos);
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,0"), std::string::npos);
}

TEST_F(MbimDataTest, ReadAfterANetworkReleaseDoesNotReconnect) {
  SetUpLikeAndroid17();
  ConnectState released;
  released.session_id = 0;
  released.activation_state = MbimBackend::ActivationStateDeactivated;
  fake_->IndicateConnect(released);
  EXPECT_NE(ReadAvailable(rig_->client).find("+CGEV: NW PDN DEACT 1"),
            std::string::npos);
  EXPECT_NE(ReadDynamicParamOfInactiveSession(1).find("+CME ERROR: 21"),
            std::string::npos);
  EXPECT_NE(Command("AT+CGACT?").find("+CGACT: 1,0"), std::string::npos);
}

TEST_F(MbimDataTest, Android17SetupTreatsContextNotActivatedAsNoSession) {
  ASSERT_NE(Command("AT+CGDCONT=1,\"IP\",\"internet\",,0,0").find("OK"),
            std::string::npos);
  SendCommand(rig_->client, "AT+CGCONTRDP=1\r");
  ASSERT_TRUE(fake_->WaitConnectCalls(1));
  fake_->FinishConnect(
      0, std::nullopt,
      TransportError::Rejected(MbimBackend::StatusContextNotActivated,
                               "context not activated"));
  ASSERT_TRUE(fake_->WaitConnectCalls(2));
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_TRUE(fake_->connect_calls.at(1)->activate);
  }
  FinishSessionState(1, MbimBackend::ActivationStateActivated);
  EXPECT_NE(ReadResponse(rig_->client).find("+CGCONTRDP: 1,"),
            std::string::npos);
}

TEST_F(MbimDataTest, ReadingAnUndefinedContextStaysInvalidIndex) {
  EXPECT_NE(Command("AT+CGCONTRDP=3").find("+CME ERROR: 21"),
            std::string::npos);
  std::lock_guard lock(fake_->mutex);
  EXPECT_TRUE(fake_->connect_calls.empty());
}

}  // namespace
}  // namespace cuttlefish
