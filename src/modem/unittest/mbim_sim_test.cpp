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

// The SIM identity and state served from the MBIM modem.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/log_entry.h"
#include "absl/log/log_sink.h"
#include "absl/log/log_sink_registry.h"
#include "cuttlefish/host/commands/modem_simulator/sim_service.h"
#include "cuttlefish/host/libs/config/cuttlefish_config.h"
#include "cuttlefish/host/commands/modem_simulator/unittest/mbim_test_setup.h"

namespace fs = std::filesystem;

using namespace cuttlefish;
using namespace cuttlefish::testing;

namespace cuttlefish {
namespace {

const std::string kTmpDir = MbimTestTmpDir("mbim_sim_test");

// Identity of the XML profile (iccfile.h): must never leak in MBIM mode.
const char kXmlImsi[] = "460110031689666";
const char kXmlIccid[] = "89860318640220133897";
// The same, as AT+CRSM would carry them: EF_IMSI, EF_ICCID, the number of
// the EF_MSISDN record.
const char kXmlImsiFile[] = "084906110013866966";
const char kXmlIccidFile[] = "98683081462002318379";
const char kXmlMsisdnNumber[] = "0891688118109844F0";

// AT+CRSM requests. 28589 = 0x6FAD, 28480 = 0x6F40.
const char kReadAd[] = "AT+CRSM=176,28589,0,0,4,,\"3F007FFF\"";
const char kReadMsisdn[] = "AT+CRSM=178,28480,1,4,28,,\"3F007FFF\"";
const char kMsisdnInfo[] = "AT+CRSM=192,28480,0,0,15,,\"3F007FFF\"";
// READ BINARY of EF_AD as the Android 17 HAL sends it: no data, no path.
const char kReadAdHal[] = "AT+CRSM=176,28589,0,0,4";
// EF_MSISDN as AdnRecordLoader reads it through the HAL: GET RESPONSE, then
// READ RECORD 1 of the record length the FCP gives.
const char kMsisdnInfoHal[] = "AT+CRSM=192,28480,0,0,15";
const char kReadMsisdnHal[] = "AT+CRSM=178,28480,1,4,28";
const char kReadMsisdn2Hal[] = "AT+CRSM=178,28480,2,4,28";
// FCP of EF_MSISDN: linear fixed, records of 28 bytes; <n> records.
const char kMsisdnFcp1[] =
    "+CRSM: 144,0,621982054221001C0183026F408A01058B036F06058002001C8800\r";
const char kMsisdnFcp2[] =
    "+CRSM: 144,0,621982054221001C0283026F408A01058B036F0605800200388800\r";
const char kImsi[] = "208901234567890";

SubscriberReadyStatus Srs(int state, std::string imsi, std::string iccid) {
  SubscriberReadyStatus status;
  status.ready_state = state;
  status.subscriber_id = std::move(imsi);
  status.sim_iccid = std::move(iccid);
  return status;
}

HomeProvider Hplmn(std::string id) {
  HomeProvider provider;
  provider.provider_id = std::move(id);
  return provider;
}

// Collects the ERROR lines logged while it exists, from any thread.
class ErrorLog : public absl::LogSink {
 public:
  ErrorLog() { absl::AddLogSink(this); }
  ~ErrorLog() override { absl::RemoveLogSink(this); }
  void Send(const absl::LogEntry& entry) override {
    if (entry.log_severity() < absl::LogSeverity::kError) {
      return;
    }
    std::lock_guard lock(mutex_);
    text_ += std::string(entry.text_message()) + "\n";
  }
  std::string Text() {
    std::lock_guard lock(mutex_);
    return text_;
  }

 private:
  std::mutex mutex_;
  std::string text_;
};

// Reads one complete answer, waiting up to |max|.
std::string ReadResponseWithin(const SharedFD& client,
                               std::chrono::milliseconds max) {
  std::string response;
  const auto deadline = std::chrono::steady_clock::now() + max;
  while (std::chrono::steady_clock::now() < deadline) {
    SharedFDSet read_set;
    read_set.Set(client);
    timeval timeout{0, 10 * 1000};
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
  return response;
}

class MbimSimTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() { ConfigureNvram(kTmpDir); }
  static void TearDownTestSuite() { fs::remove_all(kTmpDir); }

 protected:
  void SetUp() override { fake_ = std::make_shared<FakeControl>(); }

  void Start(std::optional<MbimBackend::RegistrationState> registration =
                 SampleRegistration()) {
    rig_ = StartRig(kTmpDir, fake_, RadioState{true, true}, registration,
                    SamplePacketService());
  }

  std::string Command(const std::string& command) {
    return Command(rig_->client, command);
  }
  static std::string Command(const SharedFD& client,
                             const std::string& command) {
    SendCommand(client, command + "\r");
    return ReadResponse(client);
  }

  // Polls |command| until its answer contains |expected|.
  std::string CommandUntil(const std::string& command,
                           const std::string& expected) {
    std::string response;
    for (int i = 0; i < 100; ++i) {
      response = Command(command);
      if (response.find(expected) != std::string::npos) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return response;
  }

  static std::string XmlProfilePath() {
    return CuttlefishConfig::Get()
        ->ForDefaultInstance()
        .PerInstancePath("iccprofile_for_sim0.xml");
  }
  static std::string ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream out;
    out << in.rdbuf();
    return out.str();
  }

  SimService* Sim() { return rig_->simulator->sim_service_for_testing(); }

  size_t HomeProviderCalls() {
    std::lock_guard lock(fake_->mutex);
    return fake_->home_provider_calls.size();
  }

  // Returns once the service has handled every MBIM answer the backend has
  // produced so far: the backend's queue, then a round trip on the looper.
  void SyncSim() {
    auto done = std::make_shared<std::atomic<bool>>(false);
    fake_->Post([done] { *done = true; });
    ASSERT_TRUE(WaitFor([&] { return done->load(); }));
    Command("AT+CPIN?");
  }

  std::shared_ptr<FakeControl> fake_;
  std::unique_ptr<MbimTestRig> rig_;
};

TEST_F(MbimSimTest, IdentityComesFromModem) {
  Start();
  const std::string imsi = Command("AT+CIMI");
  const std::string iccid = Command("AT+CICCID");
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(imsi.find("208901234567890"), std::string::npos) << imsi;
  EXPECT_NE(iccid.find("8933012345678901234"), std::string::npos) << iccid;
  EXPECT_NE(cpin.find("+CPIN: READY"), std::string::npos) << cpin;
  for (const auto& r : {imsi, iccid, cpin}) {
    EXPECT_EQ(r.find(kXmlImsi), std::string::npos) << r;
    EXPECT_EQ(r.find(kXmlIccid), std::string::npos) << r;
  }
  EXPECT_TRUE(Sim()->IsMbimMode());
}

TEST_F(MbimSimTest, Hplmn20890WhileVisiting20892) {
  fake_->home_provider_answer = Hplmn("20890");
  auto registration = SampleRegistration(MbimBackend::RegisterStateRoaming);
  registration.provider_id = "20892";
  Start(registration);
  const std::string ad = CommandUntil(kReadAdHal, "+CRSM: 144,0,");
  EXPECT_NE(ad.find("+CRSM: 144,0,00000002"), std::string::npos) << ad;
  EXPECT_EQ(Sim()->GetSimOperator(), "20890");
  // +COPS describes the serving network, the SIM its home network.
  const std::string cops = Command("AT+COPS?");
  EXPECT_NE(cops.find(",2,20892"), std::string::npos) << cops;
  EXPECT_NE(Command("AT+CIMI").find(kImsi), std::string::npos);
}

// The MNC lengths differ: EF_AD can only have come from HOME_PROVIDER.
TEST_F(MbimSimTest, ThreeDigitHplmnWhileServingTwoDigitPlmn) {
  fake_->subscriber_answer =
      Srs(MbimBackend::ReadyStateInitialized, "310410123456789",
          "8901410000000000001");
  fake_->home_provider_answer = Hplmn("310410");
  auto registration = SampleRegistration(MbimBackend::RegisterStateRoaming);
  registration.provider_id = "20892";
  Start(registration);
  const std::string ad = CommandUntil(kReadAdHal, "+CRSM: 144,0,");
  EXPECT_NE(ad.find("+CRSM: 144,0,00000003"), std::string::npos) << ad;
  EXPECT_EQ(Sim()->GetSimOperator(), "310410");
  const std::string cops = Command("AT+COPS?");
  EXPECT_NE(cops.find(",2,20892"), std::string::npos) << cops;
  EXPECT_NE(Command("AT+CIMI").find("310410123456789"), std::string::npos);
}

TEST_F(MbimSimTest, TwoDigitHplmnWhileServingThreeDigitPlmn) {
  fake_->home_provider_answer = Hplmn("20890");
  auto registration = SampleRegistration(MbimBackend::RegisterStateRoaming);
  registration.provider_id = "310260";
  Start(registration);
  const std::string ad = CommandUntil(kReadAdHal, "+CRSM: 144,0,");
  EXPECT_NE(ad.find("+CRSM: 144,0,00000002"), std::string::npos) << ad;
  EXPECT_EQ(Sim()->GetSimOperator(), "20890");
}

TEST_F(MbimSimTest, ThreeDigitMnc) {
  fake_->subscriber_answer =
      Srs(MbimBackend::ReadyStateInitialized, "311480123456789",
          "8901480000000000001");
  fake_->home_provider_answer = Hplmn("311480");
  Start();
  const std::string ad = CommandUntil(kReadAd, "+CRSM: 144,0,");
  EXPECT_NE(ad.find("+CRSM: 144,0,00000003"), std::string::npos) << ad;
}

// A ProviderId that is not a 5 or 6 digit prefix of the IMSI leaves the HPLMN
// unknown: EF_AD is not found, and the SIM stays as the modem reports it.
TEST_F(MbimSimTest, IncoherentProviderIdIsUnknown) {
  // IMSI 208901234567890.
  for (const char* provider_id :
       {"20801", "20892", "2089", "2089012", "2089A", "", "208901234567890"}) {
    SCOPED_TRACE(provider_id);
    fake_ = std::make_shared<FakeControl>();
    fake_->home_provider_answer = Hplmn(provider_id);
    Start();
    ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
    const std::string ad = Command(kReadAdHal);
    EXPECT_NE(ad.find("+CRSM: 106,130"), std::string::npos) << ad;
    const std::string info = Command("AT+CRSM=192,28589,0,0,15");
    EXPECT_NE(info.find("+CRSM: 106,130"), std::string::npos) << info;
    EXPECT_NE(Command("AT+CPIN?").find("+CPIN: READY"), std::string::npos);
    EXPECT_NE(Command("AT+CIMI").find(kImsi), std::string::npos);
    EXPECT_EQ(Sim()->GetSimOperator(), "");
    EXPECT_EQ(Sim()->GetSimStatus(), SimService::SIM_STATUS_READY);
    EXPECT_EQ(ad.find(kXmlImsi), std::string::npos) << ad;
    rig_.reset();
  }
}

TEST_F(MbimSimTest, HomeProviderRejected) {
  Start();
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  SyncSim();
  const std::string ad = Command(kReadAdHal);
  EXPECT_NE(ad.find("+CRSM: 106,130"), std::string::npos) << ad;
  EXPECT_NE(Command("AT+CPIN?").find("+CPIN: READY"), std::string::npos);
  EXPECT_EQ(Sim()->GetSimOperator(), "");
  EXPECT_EQ(Sim()->GetSimStatus(), SimService::SIM_STATUS_READY);
}

// Only a read that needs the HPLMN asks for it again, once per read, and
// nothing does once it is known.
TEST_F(MbimSimTest, HomeProviderAskedAgainByEfAdReadsOnly) {
  Start();
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  SyncSim();
  for (const char* command :
       {"AT+CPIN?", "AT+CIMI", "AT+CICCID", kReadMsisdn, "AT+CPIN?",
        // An update of EF_AD does not need the HPLMN: refused at once.
        "AT+CRSM=214,28589,0,0,4,\"00000002\""}) {
    Command(command);
  }
  EXPECT_EQ(HomeProviderCalls(), 1u);

  EXPECT_NE(Command(kReadAdHal).find("+CRSM: 106,130"), std::string::npos);
  EXPECT_EQ(HomeProviderCalls(), 2u);
  EXPECT_NE(Command(kReadAdHal).find("+CRSM: 106,130"), std::string::npos);
  EXPECT_EQ(HomeProviderCalls(), 3u);

  {
    std::lock_guard lock(fake_->mutex);
    fake_->home_provider_answer = Hplmn("20890");
  }
  const std::string ad = Command(kReadAdHal);
  EXPECT_NE(ad.find("+CRSM: 144,0,00000002"), std::string::npos) << ad;
  EXPECT_EQ(HomeProviderCalls(), 4u);
  EXPECT_NE(Command(kReadAdHal).find("+CRSM: 144,0,00000002"),
            std::string::npos);
  EXPECT_EQ(HomeProviderCalls(), 4u);
  EXPECT_EQ(Sim()->GetSimOperator(), "20890");
}

// D2: each EF_AD read that finds the HPLMN unknown logs why at ERROR level;
// the log holds the ProviderId and the first six digits of the IMSI only.
TEST_F(MbimSimTest, UnknownHplmnLogsItsReason) {
  {
    ErrorLog log;
    fake_->home_provider_answer = Hplmn("20801");
    Start();
    ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
    SyncSim();
    EXPECT_NE(Command(kReadAdHal).find("+CRSM: 106,130"), std::string::npos);
    const std::string text = log.Text();
    EXPECT_NE(text.find("HOME_PROVIDER ProviderId \"20801\" is not a 5 or 6 "
                        "digit prefix of the IMSI 208901..."),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("EF_AD not found, the HPLMN is unknown: HOME_PROVIDER "
                        "ProviderId \"20801\""),
              std::string::npos)
        << text;
    EXPECT_EQ(text.find(kImsi), std::string::npos) << text;
    rig_.reset();
  }
  {
    ErrorLog log;
    fake_ = std::make_shared<FakeControl>();  // HOME_PROVIDER refused
    Start();
    ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
    SyncSim();
    EXPECT_NE(Command(kReadAdHal).find("+CRSM: 106,130"), std::string::npos);
    const std::string text = log.Text();
    EXPECT_NE(text.find("EF_AD not found, the HPLMN is unknown: HOME_PROVIDER "
                        "failed: "),
              std::string::npos)
        << text;
    // An update needs no HPLMN: nothing is logged for it.
    const std::string update =
        Command("AT+CRSM=214,28589,0,0,4,\"00000002\"");
    EXPECT_NE(update.find("+CRSM: 105,130"), std::string::npos) << update;
    EXPECT_EQ(log.Text(), text);
    rig_.reset();
  }
  {
    ErrorLog log;
    fake_ = std::make_shared<FakeControl>();
    fake_->hold_home_provider = true;
    Start();
    ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
    SendCommand(rig_->client, std::string(kReadAdHal) + "\r");
    const std::string ad =
        ReadResponseWithin(rig_->client, std::chrono::milliseconds(3000));
    EXPECT_NE(ad.find("+CRSM: 106,130"), std::string::npos) << ad;
    const std::string text = log.Text();
    EXPECT_NE(text.find("EF_AD not found, the HPLMN is unknown: no "
                        "HOME_PROVIDER answer within the wait"),
              std::string::npos)
        << text;
  }
  {
    ErrorLog log;
    rig_.reset();
    fake_ = std::make_shared<FakeControl>();
    fake_->home_provider_answer = Hplmn("20890");
    Start();
    EXPECT_NE(CommandUntil(kReadAdHal, "+CRSM: 144,0,").find("00000002"),
              std::string::npos);
    EXPECT_EQ(log.Text().find("EF_AD"), std::string::npos) << log.Text();
  }
}

TEST_F(MbimSimTest, SimAbsent) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateSimNotInserted, "", "");
  Start();
  const std::string cpin = Command("AT+CPIN?");
  const std::string imsi = Command("AT+CIMI");
  EXPECT_NE(cpin.find("+CME ERROR: 10"), std::string::npos) << cpin;
  EXPECT_NE(imsi.find("+CME ERROR: 10"), std::string::npos) << imsi;
  EXPECT_EQ(imsi.find(kXmlImsi), std::string::npos) << imsi;
}

TEST_F(MbimSimTest, BadSimWithIccid) {
  fake_->subscriber_answer =
      Srs(MbimBackend::ReadyStateBadSim, "", "8933012345678901234");
  Start();
  const std::string cpin = Command("AT+CPIN?");
  const std::string iccid = Command("AT+CICCID");
  EXPECT_NE(cpin.find("+CME ERROR: 14"), std::string::npos) << cpin;
  EXPECT_NE(iccid.find("8933012345678901234"), std::string::npos) << iccid;
  EXPECT_EQ(iccid.find("+CPIN"), std::string::npos) << iccid;
}

TEST_F(MbimSimTest, BadSimWithoutIccid) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateBadSim, "", "");
  Start();
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(cpin.find("+CME ERROR: 10"), std::string::npos) << cpin;
}

// No number from the modem: the EF_MSISDN of a USIM that has the file but no
// number in it (TS 31.102 §4.2.26), one record of 'FF'. Android reads no
// number from it, and +CNUM lists none.
TEST_F(MbimSimTest, MsisdnAbsent) {
  Start();
  EXPECT_EQ(CommandUntil(kMsisdnInfoHal, "+CRSM: 144"),
            std::string(kMsisdnFcp1) + "OK\r");
  EXPECT_EQ(Command(kReadMsisdnHal),
            "+CRSM: 144,0," + std::string(56, 'F') + "\rOK\r");
  EXPECT_EQ(Command(kReadMsisdn),
            "+CRSM: 144,0," + std::string(56, 'F') + "\rOK\r");
  EXPECT_EQ(Command(kReadMsisdn2Hal), "+CRSM: 106,131\rOK\r");
  EXPECT_EQ(Command("AT+CNUM"), "OK\r");
  EXPECT_EQ(Sim()->GetPhoneNumber(), "");
}

TEST_F(MbimSimTest, OneMsisdn) {
  fake_->subscriber_answer.telephone_numbers = {"+33612345678"};
  Start();
  EXPECT_EQ(CommandUntil(kMsisdnInfoHal, "+CRSM: 144"),
            std::string(kMsisdnFcp1) + "OK\r");
  EXPECT_EQ(Command(kReadMsisdnHal), "+CRSM: 144,0," + std::string(28, 'F') +
                                         "07913316325476F8" +
                                         std::string(12, 'F') + "\rOK\r");
  EXPECT_EQ(Command(kReadMsisdn2Hal), "+CRSM: 106,131\rOK\r");
  EXPECT_EQ(Command("AT+CNUM"), "+CNUM: ,\"+33612345678\",145\rOK\r");
  EXPECT_EQ(Sim()->GetPhoneNumber(), "+33612345678");
}

TEST_F(MbimSimTest, TwoMsisdnsInModemOrder) {
  fake_->subscriber_answer.telephone_numbers = {"0612345678",
                                                "+33698765432"};
  Start();
  EXPECT_EQ(CommandUntil(kMsisdnInfoHal, "+CRSM: 144"),
            std::string(kMsisdnFcp2) + "OK\r");
  EXPECT_EQ(Command(kReadMsisdnHal),
            "+CRSM: 144,0," + std::string(28, 'F') + "06816021436587" +
                std::string(14, 'F') + "\rOK\r");
  EXPECT_EQ(Command(kReadMsisdn2Hal),
            "+CRSM: 144,0," + std::string(28, 'F') + "07913396785634F2" +
                std::string(12, 'F') + "\rOK\r");
  EXPECT_EQ(Command("AT+CNUM"),
            "+CNUM: ,\"0612345678\",129\r+CNUM: ,\"+33698765432\",145\rOK\r");
  EXPECT_EQ(Sim()->GetPhoneNumber(), "0612345678");
}

// A number EF_MSISDN cannot hold is skipped everywhere: record 1, +CNUM and
// the phone number other services see are the first one it can hold.
TEST_F(MbimSimTest, FirstStoredMsisdnIsThePhoneNumber) {
  fake_->subscriber_answer.telephone_numbers = {"06 12", "0612345678"};
  Start();
  EXPECT_EQ(CommandUntil(kMsisdnInfoHal, "+CRSM: 144"),
            std::string(kMsisdnFcp1) + "OK\r");
  EXPECT_EQ(Command(kReadMsisdnHal),
            "+CRSM: 144,0," + std::string(28, 'F') + "06816021436587" +
                std::string(14, 'F') + "\rOK\r");
  EXPECT_EQ(Command("AT+CNUM"), "+CNUM: ,\"0612345678\",129\rOK\r");
  EXPECT_EQ(Sim()->GetPhoneNumber(), "0612345678");
}

TEST_F(MbimSimTest, CnumFollowsTheSimState) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateSimNotInserted, "", "");
  Start();
  EXPECT_EQ(Command("AT+CNUM"), "+CME ERROR: 10\r");
  rig_.reset();

  fake_ = std::make_shared<FakeControl>();
  fake_->subscriber_answer =
      Srs(MbimBackend::ReadyStateDeviceLocked, "", "8933012345678901234");
  fake_->subscriber_answer.telephone_numbers = {"+33612345678"};
  MbimBackend::PinResult pin;
  pin.op = MbimBackend::PinOp::kQuery;
  pin.pin_type = MbimBackend::PinTypePin1;
  pin.pin_state = MbimBackend::PinStateLocked;
  pin.remaining_attempts = 3;
  fake_->pin_answer = pin;
  Start();
  EXPECT_EQ(Command("AT+CNUM"), "+CME ERROR: 11\r");
  // Nor is the number given to the other services before the PIN.
  EXPECT_EQ(Sim()->GetPhoneNumber(), "");
}

// Locked by its PIN, the SIM shows what a USIM shows before PIN1: EF_ICCID,
// and the FCP of every file; not the IMSI nor the numbers.
TEST_F(MbimSimTest, LockedSimShowsOnlyIccid) {
  fake_->subscriber_answer =
      Srs(MbimBackend::ReadyStateDeviceLocked, "", "8933012345678901234");
  fake_->subscriber_answer.telephone_numbers = {"+33612345678"};
  Start();
  EXPECT_EQ(Command("AT+CRSM=176,12258,0,0,10"),
            "+CRSM: 144,0,983310325476981032F4\rOK\r");
  EXPECT_EQ(Command("AT+CRSM=176,28423,0,0,9"), "+CRSM: 105,130\rOK\r");
  EXPECT_EQ(Command(kReadMsisdnHal), "+CRSM: 105,130\rOK\r");
  EXPECT_EQ(Command(kMsisdnInfoHal), std::string(kMsisdnFcp1) + "OK\r");
  EXPECT_EQ(Command("AT+CRSM=192,28423,0,0,15"),
            "+CRSM: 144,0,62178202412183026F078A01058B036F060180020009880138"
            "\rOK\r");
}

TEST_F(MbimSimTest, IccidWithPaddingFromTheModem) {
  fake_->subscriber_answer =
      Srs(MbimBackend::ReadyStateInitialized, kImsi, "8933012345678901234F");
  Start();
  EXPECT_EQ(CommandUntil("AT+CRSM=176,12258,0,0,10", "+CRSM: 144"),
            "+CRSM: 144,0,983310325476981032F4\rOK\r");
  // As the modem reports it; Android strips the padding (UiccController).
  EXPECT_NE(Command("AT+CICCID").find("8933012345678901234F"),
            std::string::npos);
}

// Nothing of the XML profile, in clear or as file content, in any answer.
TEST_F(MbimSimTest, NoXmlProfileDataInAnyAnswer) {
  Start();
  std::string all;
  for (const char* command :
       {"AT+CPIN?", "AT+CIMI", "AT+CICCID", "AT+CNUM", kReadAdHal,
        "AT+CRSM=192,28589,0,0,15", "AT+CRSM=176,12258,0,0,10",
        "AT+CRSM=192,12258,0,0,15", "AT+CRSM=176,28423,0,0,9",
        "AT+CRSM=192,28423,0,0,15", kMsisdnInfoHal, kReadMsisdnHal,
        "AT+CRSM=176,28486,0,0,17", "AT+CRSM=178,28618,1,4,5",
        }) {
    all += Command(command);
  }
  for (const char* xml :
       {kXmlImsi, kXmlIccid, kXmlImsiFile, kXmlIccidFile, kXmlMsisdnNumber,
        "8618810189440", "46011"}) {
    EXPECT_EQ(all.find(xml), std::string::npos) << xml << " in " << all;
  }
  EXPECT_EQ(Sim()->GetPhoneNumber(), "");
}

// In MBIM mode the XML profile is not even read: a broken one goes unnoticed.
TEST_F(MbimSimTest, XmlProfileNotReadInMbimMode) {
  const std::string path = XmlProfilePath();
  // Puts the shared profile back even if an assertion ends the test early.
  struct Restore {
    std::string path, saved;
    ~Restore() {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out << saved;
    }
  } restore{path, ReadFile(path)};
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "<IccProfile><unterminated";
  }
  {
    ErrorLog log;
    Start();
    EXPECT_NE(CommandUntil("AT+CPIN?", "+CPIN: READY").find("+CPIN: READY"),
              std::string::npos);
    rig_.reset();
    EXPECT_EQ(log.Text().find("XML"), std::string::npos) << log.Text();
    EXPECT_EQ(log.Text().find("IccProfile"), std::string::npos) << log.Text();
  }
  EXPECT_EQ(ReadFile(path), "<IccProfile><unterminated");
}

TEST_F(MbimSimTest, IccidThenImsiChange) {
  Start();
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  ASSERT_NE(Command("AT+CICCID").find("8933012345678901234"),
            std::string::npos);

  fake_->IndicateSubscriber(Srs(MbimBackend::ReadyStateInitialized,
                                "208901234567890", "8933012345678909999"));
  const std::string iccid = CommandUntil("AT+CICCID", "8933012345678909999");
  EXPECT_NE(iccid.find("8933012345678909999"), std::string::npos) << iccid;
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(2));

  fake_->IndicateSubscriber(Srs(MbimBackend::ReadyStateInitialized,
                                "208909999999999", "8933012345678909999"));
  const std::string imsi = CommandUntil("AT+CIMI", "208909999999999");
  EXPECT_NE(imsi.find("208909999999999"), std::string::npos) << imsi;
  EXPECT_TRUE(fake_->WaitHomeProviderCalls(3));
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->home_provider_calls.size(), 3u);
}

TEST_F(MbimSimTest, StaleHomeProviderIgnoredAfterImsiChange) {
  fake_->hold_home_provider = true;
  Start();
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  // Same HPLMN prefix: only the generation check rejects the old answer.
  fake_->IndicateSubscriber(Srs(MbimBackend::ReadyStateInitialized,
                                "208909999999999", "8933012345678901234"));
  ASSERT_NE(CommandUntil("AT+CIMI", "208909999999999").find("208909999999999"),
            std::string::npos);

  // EF_AD waits for the answer about the current SIM: the old answer,
  // although a valid prefix of the new IMSI, neither answers nor releases it.
  SendCommand(rig_->client, std::string(kReadAdHal) + "\r");
  // Commands are handled in order: once +CIMI has answered, the read waits.
  const std::string imsi = Command("AT+CIMI");
  ASSERT_NE(imsi.find("208909999999999"), std::string::npos) << imsi;
  ASSERT_EQ(imsi.find("+CRSM"), std::string::npos) << imsi;
  fake_->FinishHomeProvider(0, Hplmn("20890"));
  // The request for the new identity is sent once the old one has answered.
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(2));
  EXPECT_EQ(Sim()->GetSimOperator(), "");
  fake_->FinishHomeProvider(1, Hplmn("208909"));
  const std::string ad = ReadResponse(rig_->client);
  EXPECT_NE(ad.find("+CRSM: 144,0,00000003"), std::string::npos) << ad;
  EXPECT_EQ(HomeProviderCalls(), 2u);
}

TEST_F(MbimSimTest, DelayedSubscriberAnswersWhenReady) {
  fake_->hold_subscriber = true;
  Start();
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));
  const auto sent = std::chrono::steady_clock::now();
  SendCommand(rig_->client, "AT+CPIN?\r");
  // The looper keeps serving other commands while +CPIN? waits.
  const std::string csq = Command("AT+CSQ");
  EXPECT_EQ(csq.find("+CPIN"), std::string::npos) << csq;
  EXPECT_NE(csq.find("OK"), std::string::npos) << csq;

  std::this_thread::sleep_until(sent + std::chrono::milliseconds(500));
  fake_->FinishSubscriber(0, DefaultSubscriberAnswer());
  const std::string cpin = ReadResponse(rig_->client);
  EXPECT_NE(cpin.find("+CPIN: READY"), std::string::npos) << cpin;
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->subscriber_calls.size(), 1u);
}

TEST_F(MbimSimTest, SubscriberTimeoutThenLateAnswer) {
  fake_->hold_subscriber = true;
  Start();
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));
  const auto sent = std::chrono::steady_clock::now();
  SendCommand(rig_->client, "AT+CPIN?\r");
  const std::string cpin =
      ReadResponseWithin(rig_->client, std::chrono::milliseconds(3000));
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  EXPECT_NE(cpin.find("+CME ERROR: 10"), std::string::npos) << cpin;
  EXPECT_GE(elapsed, std::chrono::milliseconds(1800));
  EXPECT_LT(elapsed, std::chrono::milliseconds(2300));

  fake_->FinishSubscriber(0, DefaultSubscriberAnswer());
  const std::string late = ReadAvailable(rig_->client);
  EXPECT_EQ(late, "");

  const std::string again = Command("AT+CPIN?");
  EXPECT_NE(again.find("+CPIN: READY"), std::string::npos) << again;
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->subscriber_calls.size(), 1u);
}

// A SIM answer slower than the backend's timeout ends that request only: the
// modem stays available for radio, data and the next SIM read, and the late
// answer is dropped.
TEST_F(MbimSimTest, SubscriberSlowerThanTheBackendKeepsTheModem) {
  fake_->hold_subscriber = true;
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, true}, SampleRegistration(),
                  SamplePacketService(), std::chrono::milliseconds(1500));
  // The SMS start-up requests: a control or SMS timeout would drop the modem.
  ASSERT_TRUE(fake_->WaitSmsCalls(1));
  SmsResult configuration;
  configuration.op = SmsOp::kConfiguration;
  fake_->FinishSms(0, configuration);
  ASSERT_TRUE(fake_->WaitSmsCalls(2));
  SmsResult read;
  read.op = SmsOp::kRead;
  fake_->FinishSms(1, read);
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));

  // Past the backend's timeout of the held SUBSCRIBER_READY_STATUS.
  std::this_thread::sleep_for(std::chrono::milliseconds(2000));
  EXPECT_TRUE(rig_->radio->Available());
  EXPECT_NE(Command("AT+CFUN?").find("+CFUN: 1"), std::string::npos);

  // The modem's late answer is ignored; the next read asks again.
  {
    std::lock_guard lock(fake_->mutex);
    fake_->hold_subscriber = false;
  }
  SubscriberReadyStatus stale = DefaultSubscriberAnswer();
  stale.sim_iccid = "8933019999999999999";
  fake_->FinishSubscriber(0, stale);
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(cpin.find("+CPIN: READY"), std::string::npos) << cpin;
  EXPECT_EQ(Command("AT+CICCID").find("8933019999999999999"),
            std::string::npos);
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->subscriber_calls.size(), 2u);
}

TEST_F(MbimSimTest, LateSubscriberAnswersEachClientOnce) {
  fake_->hold_subscriber = true;
  Start();
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));
  auto second =
      SharedFD::SocketLocalClient(rig_->socket_path, false, SOCK_STREAM, 5);
  ASSERT_TRUE(second->IsOpen());
  // A third client asks and goes away before the answer.
  auto gone =
      SharedFD::SocketLocalClient(rig_->socket_path, false, SOCK_STREAM, 5);
  ASSERT_TRUE(gone->IsOpen());
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  SendCommand(rig_->client, "AT+CPIN?\r");
  SendCommand(second, "AT+CPIN?\r");
  SendCommand(gone, "AT+CPIN?\r");
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  gone->Close();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  fake_->FinishSubscriber(0, DefaultSubscriberAnswer());

  const std::string first_answer = ReadAvailable(rig_->client);
  const std::string second_answer = ReadAvailable(second);
  for (const auto& answer : {first_answer, second_answer}) {
    const size_t at = answer.find("+CPIN: READY");
    ASSERT_NE(at, std::string::npos) << answer;
    EXPECT_EQ(answer.find("+CPIN", at + 1), std::string::npos) << answer;
    EXPECT_EQ(answer.find("ERROR"), std::string::npos) << answer;
  }
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->subscriber_calls.size(), 1u);
  }
  // Nothing more arrives after the deadline would have expired.
  std::this_thread::sleep_for(std::chrono::milliseconds(2000));
  EXPECT_EQ(ReadAvailable(rig_->client, 100, 200), "");
  EXPECT_EQ(ReadAvailable(second, 100, 200), "");
  second->Close();
}

TEST_F(MbimSimTest, RejectedSubscriberRetriedOnDemand) {
  fake_->hold_subscriber = true;
  Start();
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));
  SendCommand(rig_->client, "AT+CPIN?\r");
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  fake_->FinishSubscriber(
      0, std::nullopt,
      TransportError::Rejected(MbimBackend::StatusBusy, "busy"));
  const std::string cpin = ReadResponse(rig_->client);
  EXPECT_NE(cpin.find("+CME ERROR: 10"), std::string::npos) << cpin;

  {
    std::lock_guard lock(fake_->mutex);
    fake_->hold_subscriber = false;
  }
  const std::string again = Command("AT+CPIN?");
  EXPECT_NE(again.find("+CPIN: READY"), std::string::npos) << again;
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->subscriber_calls.size(), 2u);
}

TEST_F(MbimSimTest, StaleSubscriberAfterMalformedIndicationIsAskedAgain) {
  fake_->hold_subscriber = true;
  Start();
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));
  SendCommand(rig_->client, "AT+CPIN?\r");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  // The malformed indication supersedes the request in flight: its answer
  // comes back stale, with no status to report.
  fake_->IndicateSubscriberParseError();
  fake_->FinishSubscriber(0, DefaultSubscriberAnswer());
  ASSERT_TRUE(fake_->WaitSubscriberCalls(2));
  EXPECT_EQ(ReadAvailable(rig_->client, 100, 300), "");

  fake_->FinishSubscriber(1, DefaultSubscriberAnswer());
  const std::string cpin = ReadAvailable(rig_->client);
  const size_t at = cpin.find("+CPIN: READY");
  ASSERT_NE(at, std::string::npos) << cpin;
  EXPECT_EQ(cpin.find("+CPIN", at + 1), std::string::npos) << cpin;
  EXPECT_EQ(cpin.find("ERROR"), std::string::npos) << cpin;
}

TEST_F(MbimSimTest, ModemLost) {
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: READY"), std::string::npos);
  fake_->IndicateError("lost");
  ASSERT_TRUE(WaitFor([&] { return !rig_->radio->Available(); }));
  const std::string cpin = Command("AT+CPIN?");
  const std::string imsi = Command("AT+CIMI");
  EXPECT_NE(cpin.find("+CME ERROR: 10"), std::string::npos) << cpin;
  EXPECT_NE(imsi.find("+CME ERROR: 10"), std::string::npos) << imsi;
  for (const auto& r : {cpin, imsi}) {
    EXPECT_EQ(r.find(kXmlImsi), std::string::npos) << r;
    EXPECT_EQ(r.find(kXmlIccid), std::string::npos) << r;
  }
}

// getIccCardStatus sends AT+CICCID after any +CPIN? answer other than
// CME 10 and accepts only a string: losing the modem in between must not
// turn the ICCID into an error (3 s timeout, then channel reset).
TEST_F(MbimSimTest, IccidHeldAfterCpinWhenModemLost) {
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: READY"), std::string::npos);
  fake_->IndicateError("lost");
  ASSERT_TRUE(WaitFor([&] { return !rig_->radio->Available(); }));
  const std::string iccid = Command("AT+CICCID");
  EXPECT_NE(iccid.find("8933012345678901234"), std::string::npos) << iccid;
  EXPECT_EQ(iccid.find("ERROR"), std::string::npos) << iccid;
  EXPECT_EQ(iccid.find(kXmlIccid), std::string::npos) << iccid;

  // Once +CPIN? has said CME 10, the HAL does not ask for the ICCID: the
  // held one is dropped.
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(cpin.find("+CME ERROR: 10"), std::string::npos) << cpin;
  const std::string after = Command("AT+CICCID");
  EXPECT_NE(after.find("+CME ERROR: 10"), std::string::npos) << after;
  EXPECT_EQ(after.find("8933012345678901234"), std::string::npos) << after;
}

TEST_F(MbimSimTest, RefusedCommands) {
  Start();
  for (const char* command :
       {"AT+CSIM=10,\"00A4040000\"", "AT+CCHO=\"A0000000871002\"",
        "AT+CCHC=1", "AT+CGLA=1,10,\"80F2000000\"",
        "AT^MBAU=\"0123456789ABCDEF\"", "AT+CEID", "AT+CATR"}) {
    const std::string response = Command(command);
    EXPECT_NE(response.find("+CME ERROR: 4"), std::string::npos)
        << command << ": " << response;
  }
}

}  // namespace
}  // namespace cuttlefish

namespace cuttlefish {
namespace {

TEST_F(MbimSimTest, ConsumersIgnoreTheXmlProfile) {
  fake_->subscriber_answer =
      Srs(MbimBackend::ReadyStateInitialized, "208901234567890",
          "8933012345678901234");
  fake_->subscriber_answer.telephone_numbers = {"0612345678", "0687654321"};
  fake_->home_provider_answer = Hplmn("20890");
  Start();
  ASSERT_NE(CommandUntil(kReadAd, "+CRSM: 144,0,").find("00000002"),
            std::string::npos);
  EXPECT_EQ(Sim()->GetSimOperator(), "20890");
  EXPECT_EQ(Sim()->GetPhoneNumber(), "0612345678");
  EXPECT_FALSE(Sim()->IsFDNEnabled());
  EXPECT_EQ(Sim()->GetIccProfile(), nullptr);
  EXPECT_FALSE(rig_->simulator->SetPhoneNumber("123"));
  EXPECT_EQ(Sim()->GetSimStatus(), SimService::SIM_STATUS_READY);
}

TEST_F(MbimSimTest, UnknownIdentityConsumersAreEmpty) {
  Start();
  Command(kReadAd);
  EXPECT_EQ(Sim()->GetSimOperator(), "");
  EXPECT_EQ(Sim()->GetPhoneNumber(), "");
  EXPECT_EQ(Sim()->GetIccProfile(), nullptr);
}

TEST_F(MbimSimTest, SimStatusFollowsTheModem) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateSimNotInserted, "", "");
  Start();
  EXPECT_EQ(Command("AT+CPIN?").find("+CPIN: READY"), std::string::npos);
  EXPECT_EQ(Sim()->GetSimStatus(), SimService::SIM_STATUS_ABSENT);
}

TEST_F(MbimSimTest, LockedSimStatusFollowsThePinQuery) {
  for (const auto& [type, expected] :
       {std::pair{MbimBackend::PinTypePin1, SimService::SIM_STATUS_PIN},
        std::pair{MbimBackend::PinTypePuk1, SimService::SIM_STATUS_PUK}}) {
    fake_ = std::make_shared<FakeControl>();
    fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked, "", "8933012345678901234");
    MbimBackend::PinResult pin;
    pin.op = MbimBackend::PinOp::kQuery;
    pin.pin_type = type;
    pin.pin_state = MbimBackend::PinStateLocked;
    pin.remaining_attempts = 3;
    fake_->pin_answer = pin;
    Start();
    // No AT command here: one would rebuild (and publish) the identity.
    ASSERT_TRUE(WaitFor([&] { return Sim()->GetSimStatus() == expected; }))
        << "status " << Sim()->GetSimStatus();
    rig_.reset();
  }
}

TEST_F(MbimSimTest, SaveFunctionsHaveNoSideEffect) {
  Start();
  const std::string before = ReadFile(XmlProfilePath());
  ASSERT_FALSE(before.empty());
  EXPECT_NE(CommandUntil("AT+CPIN?", "+CPIN: READY").find("+CPIN: READY"),
            std::string::npos);
  Sim()->SavePinStateToIccProfile();
  Sim()->SaveFacilityLockToIccProfile();
  rig_->simulator->SaveModemState();
  EXPECT_EQ(Sim()->GetSimStatus(), SimService::SIM_STATUS_READY);
  EXPECT_EQ(ReadFile(XmlProfilePath()), before);
}

TEST_F(MbimSimTest, ShutdownLeavesXmlProfileUntouched) {
  // A copy private to this test, not the file shared by the suite.
  const std::string path = XmlProfilePath();
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << std::string(myiccfile);
  }
  const std::string before = ReadFile(path);
  Start();
  Command("AT+CPIN?");
  rig_.reset();
  EXPECT_EQ(ReadFile(path), before);
}

}  // namespace
}  // namespace cuttlefish

// Ordering of SIM answers against newer SIM events. The backend runs on its
// own thread and the SIM service on the looper: these tests hold the looper so
// that backend events pile up in a known order before the service sees them.
namespace cuttlefish {
namespace {

// Identity A is the fake's default answer; B is another SIM.
const char kImsiA[] = "208901234567890";
const char kIccidA[] = "8933012345678901234";
const char kNumberA[] = "0611111111";
const char kImsiB[] = "208150000000002";
const char kIccidB[] = "8933150000000000002";
const char kNumberB[] = "0622222222";

SubscriberReadyStatus IdentityA() {
  auto status = Srs(MbimBackend::ReadyStateInitialized, kImsiA, kIccidA);
  status.telephone_numbers = {kNumberA};
  return status;
}

SubscriberReadyStatus IdentityB() {
  auto status = Srs(MbimBackend::ReadyStateInitialized, kImsiB, kIccidB);
  status.telephone_numbers = {kNumberB};
  return status;
}

// Holds the looper: nothing posted to it runs until Open().
class LooperGate {
 public:
  explicit LooperGate(ThreadLooper* looper) : state_(std::make_shared<State>()) {
    looper->Post([state = state_] {
      std::unique_lock lock(state->mutex);
      state->held = true;
      state->cv.notify_all();
      state->cv.wait(lock, [&] { return state->open; });
    });
    std::unique_lock lock(state_->mutex);
    held_ = state_->cv.wait_for(lock, std::chrono::seconds(2),
                                [&] { return state_->held; });
  }
  ~LooperGate() { Open(); }
  bool Held() const { return held_; }
  void Open() {
    std::lock_guard lock(state_->mutex);
    state_->open = true;
    state_->cv.notify_all();
  }

 private:
  struct State {
    std::mutex mutex;
    std::condition_variable cv;
    bool held = false;
    bool open = false;
  };
  std::shared_ptr<State> state_;
  bool held_ = false;
};

// Returns once the backend has handled everything posted to it so far
// (its context runs posted tasks in order).
bool DrainBackend(FakeControl& fake) {
  auto done = std::make_shared<std::atomic<bool>>(false);
  fake.Post([done] { *done = true; });
  return WaitFor([&] { return done->load(); });
}

// Asks for SUBSCRIBER_READY_STATUS again (a malformed indication makes the
// service re-read), and holds the answer: request |index|, the first held
// one (FinishSubscriber(0, ...)).
void HoldSubscriberRequest(FakeControl& fake, size_t index) {
  {
    std::lock_guard lock(fake.mutex);
    fake.hold_subscriber = true;
  }
  fake.IndicateSubscriberParseError();
  ASSERT_TRUE(fake.WaitSubscriberCalls(index + 1));
}

// Every identity answer shows B and nothing of A.
void ExpectOnlyIdentityB(MbimTestRig& rig) {
  std::string all;
  for (const char* command :
       {"AT+CIMI", "AT+CPIN?", "AT+CICCID", kReadMsisdn}) {
    SendCommand(rig.client, std::string(command) + "\r");
    const std::string response = ReadResponse(rig.client);
    EXPECT_EQ(response.find("ERROR"), std::string::npos)
        << command << ": " << response;
    all += response;
  }
  EXPECT_NE(all.find(kImsiB), std::string::npos) << all;
  EXPECT_NE(all.find(kIccidB), std::string::npos) << all;
  EXPECT_NE(all.find("+CPIN: READY"), std::string::npos) << all;
  for (const char* old : {kImsiA, kIccidA, kNumberA}) {
    EXPECT_EQ(all.find(old), std::string::npos) << old << " in " << all;
  }
  EXPECT_EQ(rig.simulator->sim_service_for_testing()->GetPhoneNumber(),
            kNumberB);
  ASSERT_TRUE(rig.radio->Subscriber().has_value());
  EXPECT_EQ(rig.radio->Subscriber()->subscriber_id, kImsiB);
}

// An answer the modem gave for A, still queued for the service when the
// indication for B arrives, must not bring A back.
TEST_F(MbimSimTest, OldAnswerQueuedBehindIndicationIsNeverShown) {
  fake_->subscriber_answer = IdentityA();
  Start();
  ASSERT_NE(CommandUntil("AT+CIMI", kImsiA).find(kImsiA), std::string::npos);
  HoldSubscriberRequest(*fake_, 1);

  LooperGate gate(rig_->simulator->thread_looper_for_testing());
  ASSERT_TRUE(gate.Held());
  fake_->FinishSubscriber(0, IdentityA());  // completes: not superseded
  fake_->IndicateSubscriber(IdentityB());
  ASSERT_TRUE(DrainBackend(*fake_));
  gate.Open();

  ExpectOnlyIdentityB(*rig_);
  std::lock_guard lock(fake_->mutex);
  EXPECT_EQ(fake_->subscriber_calls.size(), 2u);
}

// An answer for A that was in flight when B (then a malformed indication)
// arrived is superseded; the service re-reads and never shows A.
TEST_F(MbimSimTest, SupersededAnswerIsNeverShown) {
  fake_->subscriber_answer = IdentityA();
  Start();
  ASSERT_NE(CommandUntil("AT+CIMI", kImsiA).find(kImsiA), std::string::npos);
  HoldSubscriberRequest(*fake_, 1);

  fake_->IndicateSubscriber(IdentityB());
  fake_->IndicateSubscriberParseError();
  fake_->FinishSubscriber(0, IdentityA());  // the modem's late, old answer
  ASSERT_TRUE(DrainBackend(*fake_));
  ExpectOnlyIdentityB(*rig_);
  ASSERT_TRUE(fake_->WaitSubscriberCalls(3));  // read again

  fake_->FinishSubscriber(1, IdentityB());
  ASSERT_TRUE(DrainBackend(*fake_));
  ExpectOnlyIdentityB(*rig_);
}

// A -> B -> A between two looper turns: the HOME_PROVIDER answered while B was
// in the modem must not be taken for A's, although the IMSI is A's again.
TEST_F(MbimSimTest, HomeProviderAcrossSimSwapAndBackIsAskedAgain) {
  fake_->subscriber_answer = IdentityA();
  fake_->hold_home_provider = true;
  Start();
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  ASSERT_NE(CommandUntil("AT+CIMI", kImsiA).find(kImsiA), std::string::npos);

  LooperGate gate(rig_->simulator->thread_looper_for_testing());
  ASSERT_TRUE(gate.Held());
  fake_->IndicateSubscriber(IdentityB());
  // B's HPLMN, a prefix of A's IMSI with another MNC length.
  fake_->FinishHomeProvider(0, Hplmn("208901"));
  fake_->IndicateSubscriber(IdentityA());
  ASSERT_TRUE(DrainBackend(*fake_));
  gate.Open();

  ASSERT_TRUE(fake_->WaitHomeProviderCalls(2));
  fake_->FinishHomeProvider(1, Hplmn("20890"));
  const std::string ad = CommandUntil(kReadAd, "+CRSM: 144,0,");
  EXPECT_NE(ad.find("+CRSM: 144,0,00000002"), std::string::npos) << ad;
  EXPECT_EQ(Sim()->GetSimOperator(), "20890");
}

// SIM answers completed before the modem was lost but handled after it
// restore nothing: neither the AT answers nor the radio's SIM cache.
TEST_F(MbimSimTest, AnswersFromBeforeModemLossRestoreNothing) {
  fake_->subscriber_answer = IdentityA();
  fake_->hold_home_provider = true;
  Start();
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  ASSERT_NE(CommandUntil("AT+CIMI", kImsiA).find(kImsiA), std::string::npos);
  // A re-read of the SIM, queued behind the held HOME_PROVIDER (same lane).
  {
    std::lock_guard lock(fake_->mutex);
    fake_->hold_subscriber = true;
  }
  fake_->IndicateSubscriberParseError();
  ASSERT_TRUE(DrainBackend(*fake_));
  Command("AT+CIMI");  // a looper turn: the service has asked again
  ASSERT_TRUE(DrainBackend(*fake_));

  LooperGate gate(rig_->simulator->thread_looper_for_testing());
  ASSERT_TRUE(gate.Held());
  fake_->FinishHomeProvider(0, Hplmn("20890"));
  ASSERT_TRUE(fake_->WaitSubscriberCalls(2));
  fake_->FinishSubscriber(0, IdentityA());
  fake_->IndicateError("lost");
  ASSERT_TRUE(DrainBackend(*fake_));
  ASSERT_FALSE(rig_->radio->Available());
  gate.Open();

  std::string all;
  for (const char* command :
       {"AT+CPIN?", "AT+CIMI", "AT+CICCID", kReadMsisdn, kReadAd}) {
    const std::string response = Command(command);
    EXPECT_EQ(response.find("OK"), std::string::npos)
        << command << ": " << response;
    all += response;
  }
  for (const char* old : {kImsiA, kIccidA, kNumberA}) {
    EXPECT_EQ(all.find(old), std::string::npos) << old << " in " << all;
  }
  EXPECT_EQ(Sim()->GetSimOperator(), "");
  EXPECT_EQ(Sim()->GetPhoneNumber(), "");
  EXPECT_EQ(Sim()->GetSimStatus(), SimService::SIM_STATUS_ABSENT);
  EXPECT_FALSE(rig_->radio->Subscriber().has_value());
}

// The PIN side of A -> B -> A: a PIN state read while B was in the modem is
// not taken for A's.
TEST_F(MbimSimTest, PinStateAcrossSimSwapAndBackIsAskedAgain) {
  fake_->subscriber_answer =
      Srs(MbimBackend::ReadyStateDeviceLocked, "", kIccidA);
  fake_->hold_pin = true;
  Start();
  ASSERT_TRUE(fake_->WaitPinCalls(1));
  Command("AT+CIMI");  // a looper turn: the locked A is the identity

  LooperGate gate(rig_->simulator->thread_looper_for_testing());
  ASSERT_TRUE(gate.Held());
  fake_->IndicateSubscriber(
      Srs(MbimBackend::ReadyStateDeviceLocked, "", kIccidB));
  MbimBackend::PinResult puk;  // B's lock
  puk.pin_type = MbimBackend::PinTypePuk1;
  puk.pin_state = MbimBackend::PinStateLocked;
  puk.remaining_attempts = 10;
  fake_->FinishPin(0, puk);
  fake_->IndicateSubscriber(
      Srs(MbimBackend::ReadyStateDeviceLocked, "", kIccidA));
  ASSERT_TRUE(DrainBackend(*fake_));
  gate.Open();

  ASSERT_TRUE(fake_->WaitPinCalls(2));
  MbimBackend::PinResult pin = puk;  // A's lock
  pin.pin_type = MbimBackend::PinTypePin1;
  pin.remaining_attempts = 3;
  fake_->FinishPin(1, pin);
  const std::string cpin = CommandUntil("AT+CPIN?", "+CPIN: SIM PIN");
  EXPECT_NE(cpin.find("+CPIN: SIM PIN"), std::string::npos) << cpin;
  EXPECT_EQ(cpin.find("PUK"), std::string::npos) << cpin;
}

// A loss and a recovery that both happen before the service looks (a radio
// request that expired in its queue, then a good result) leave the SIM cache
// empty: the service reads the SIM again by itself.
TEST_F(MbimSimTest, UnseenLossAndRecoveryReadsTheSimAgain) {
  fake_->subscriber_answer = IdentityA();
  Start();
  ASSERT_NE(CommandUntil("AT+CIMI", kImsiA).find(kImsiA), std::string::npos);
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));

  LooperGate gate(rig_->simulator->thread_looper_for_testing());
  ASSERT_TRUE(gate.Held());
  auto radio = rig_->radio;
  fake_->Post([radio] {
    // What NetworkService observes, on the backend thread.
    MbimBackend::Result expired;
    expired.kind = MbimBackend::Kind::kRegistration;
    expired.error = MbimBackend::Error::kTimeout;
    expired.message = "MBIM request timed out in queue";
    expired.revision = radio->Revision();
    radio->Observe(expired);
  });
  fake_->IndicateRegistration(SampleRegistration());
  ASSERT_TRUE(DrainBackend(*fake_));
  ASSERT_TRUE(rig_->radio->Available());
  ASSERT_FALSE(rig_->radio->Subscriber().has_value());
  gate.Open();

  // No AT command needed: the SIM is read again.
  ASSERT_TRUE(fake_->WaitSubscriberCalls(2));
  ASSERT_TRUE(WaitFor([&] { return Sim()->GetPhoneNumber() == kNumberA; }));
  EXPECT_NE(Command("AT+CIMI").find(kImsiA), std::string::npos);
}

}  // namespace
}  // namespace cuttlefish
