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

// Startup orderings of the SIM (SUBSCRIBER_READY_STATUS), HPLMN
// (HOME_PROVIDER) and radio answers, seen through the AT sequence the
// Android 17 ranchu radio HAL sends: AT+CFUN?, AT+CPIN?, AT+CICCID, AT+CIMI,
// AT+CRSM on EF_AD. The HAL gives up on a command after 3 s and resets the
// whole channel, and it reads any answer of an unexpected shape as an
// unsolicited line: every answer must come within 2300 ms, in the shape the
// HAL accepts for its command.

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/sim_service.h"
#include "cuttlefish/host/commands/modem_simulator/unittest/mbim_test_setup.h"

namespace fs = std::filesystem;

using namespace cuttlefish;
using namespace cuttlefish::testing;

namespace cuttlefish {
namespace {

const std::string kTmpDir = MbimTestTmpDir("mbim_sim_startup_test");

constexpr char kImsi[] = "208901234567890";
constexpr char kIccid[] = "8933012345678901234";
// AT+CRSM READ BINARY of EF_AD (28589 = 0x6FAD), with a path.
constexpr char kReadAd[] = "AT+CRSM=176,28589,0,0,4,,\"3F007FFF\"";
// The same, as the Android 17 HAL sends it: no data, no path.
constexpr char kReadAdHal[] = "AT+CRSM=176,28589,0,0,4";
// Under the 3 s AT timeout of the HAL, with a margin.
constexpr auto kHalBudget = std::chrono::milliseconds(2300);

HomeProvider Hplmn(std::string id) {
  HomeProvider provider;
  provider.provider_id = std::move(id);
  return provider;
}

size_t CountOf(const std::string& text, const std::string& needle) {
  size_t count = 0;
  for (size_t pos = text.find(needle); pos != std::string::npos;
       pos = text.find(needle, pos + 1)) {
    ++count;
  }
  return count;
}

bool IsFinalLine(const std::string& line) {
  return line == "OK" || line.rfind("+CME ERROR", 0) == 0;
}

// The answer to one command: its lines up to the final result ("OK" or a
// CME error). Lines before it may be unsolicited; lines after it are.
struct Answer {
  std::vector<std::string> lines;
  std::string text;  // everything read, for messages
  size_t end = 0;    // where the answer ends in |text|
  std::chrono::milliseconds elapsed{0};

  // The unsolicited lines read after the answer.
  std::string Trailing() const {
    const size_t start = text.find_first_not_of("\r\n", end);
    return start == std::string::npos ? "" : text.substr(start);
  }

  std::string Final() const { return lines.empty() ? "" : lines.back(); }
  // The line before "OK", empty for an error.
  std::string Value() const {
    if (lines.size() < 2 || lines.back() != "OK") {
      return "";
    }
    return lines[lines.size() - 2];
  }
  bool Cme10() const { return Final() == "+CME ERROR: 10"; }
};

// One AT+CFUN?, AT+CPIN?, AT+CICCID, AT+CIMI, AT+CRSM pass of the HAL.
struct HalPass {
  Answer cfun;
  Answer cpin;
  Answer iccid;
  Answer imsi;
  Answer ad;
};

// Fills |answer->lines| up to the first complete final result line, if
// there is one yet.
bool AnswerComplete(Answer* answer) {
  std::vector<std::string> lines;
  std::string line;
  for (size_t i = 0; i < answer->text.size(); ++i) {
    const char c = answer->text[i];
    if (c != '\r' && c != '\n') {
      line.push_back(c);
      continue;
    }
    if (line.empty()) {
      continue;
    }
    lines.push_back(line);
    if (IsFinalLine(line)) {
      answer->lines = std::move(lines);
      answer->end = i + 1;
      return true;
    }
    line.clear();
  }
  return false;
}

class MbimSimStartupTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() { ConfigureNvram(kTmpDir); }
  static void TearDownTestSuite() { fs::remove_all(kTmpDir); }

 protected:
  void SetUp() override {
    fake_ = std::make_shared<FakeControl>();
    fake_->home_provider_answer = Hplmn("20890");
  }

  // The modem connected, its initial radio query held.
  void Create() {
    rig_ = CreateTestRig(kTmpDir, fake_);
    ASSERT_TRUE(fake_->WaitRadioCalls(1));
  }

  SimService* Sim() { return rig_->simulator->sim_service_for_testing(); }

  size_t HomeProviderCalls() {
    std::lock_guard lock(fake_->mutex);
    return fake_->home_provider_calls.size();
  }

  // Sends |command| and reads its answer, longer than the HAL would wait so a
  // late answer is measured rather than cut. |meanwhile| runs once the
  // command is sent, as an MBIM answer arriving while it waits.
  Answer Ask(const std::string& command,
             const std::function<void()>& meanwhile = nullptr) {
    Answer answer;
    const auto sent = std::chrono::steady_clock::now();
    SendCommand(rig_->client, command + "\r");
    if (meanwhile) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      meanwhile();
    }
    const auto deadline = sent + std::chrono::milliseconds(3500);
    while (std::chrono::steady_clock::now() < deadline) {
      SharedFDSet read_set;
      read_set.Set(rig_->client);
      timeval timeout{0, 10 * 1000};
      if (Select(&read_set, nullptr, nullptr, &timeout) <= 0) {
        continue;
      }
      char buffer[256];
      auto bytes = rig_->client->Read(buffer, sizeof(buffer));
      if (!bytes.has_value() || *bytes == 0) {
        break;
      }
      answer.text.append(buffer, *bytes);
      if (AnswerComplete(&answer)) {
        break;
      }
    }
    answer.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - sent);
    EXPECT_LT(answer.elapsed, kHalBudget) << command << ": " << answer.text;
    return answer;
  }

  // The HAL's pass. AT+CICCID, AT+CIMI and AT+CRSM follow only an AT+CPIN?
  // other than CME 10, like getIccCardStatus. Every answer is checked against
  // the shape the HAL accepts for its command.
  HalPass RunHalPass() {
    HalPass pass;
    pass.cfun = Ask("AT+CFUN?");
    EXPECT_TRUE(
        std::regex_match(pass.cfun.Value(), std::regex(R"(\+CFUN: [01])")))
        << pass.cfun.text;
    EXPECT_EQ(pass.cfun.Final(), "OK") << pass.cfun.text;

    pass.cpin = Ask("AT+CPIN?");
    const bool cpin_value =
        pass.cpin.Final() == "OK" && pass.cpin.Value().rfind("+CPIN: ", 0) == 0;
    EXPECT_TRUE(cpin_value || pass.cpin.Cme10() ||
                pass.cpin.Final() == "+CME ERROR: 14")
        << pass.cpin.text;
    if (pass.cpin.Cme10()) {
      return pass;
    }

    // getIccCardStatus accepts nothing but a string here.
    pass.iccid = Ask("AT+CICCID");
    EXPECT_EQ(pass.iccid.Final(), "OK") << pass.iccid.text;
    EXPECT_TRUE(
        std::regex_match(pass.iccid.Value(), std::regex("[0-9A-Fa-f]+")))
        << pass.iccid.text;

    pass.imsi = Ask("AT+CIMI");
    EXPECT_TRUE(
        (pass.imsi.Final() == "OK" &&
         std::regex_match(pass.imsi.Value(), std::regex("[0-9]{6,15}"))) ||
        pass.imsi.Cme10())
        << pass.imsi.text;

    // CME 10 only while the SIM state is unknown, which a non-CME 10
    // AT+CPIN? has just ruled out.
    pass.ad = Ask(kReadAd);
    EXPECT_EQ(pass.ad.Final(), "OK") << pass.ad.text;
    EXPECT_TRUE(std::regex_match(
        pass.ad.Value(), std::regex(R"(\+CRSM: \d+,\d+(,[0-9A-Fa-f]*)?)")))
        << pass.ad.text;
    return pass;
  }

  // The state every ordering ends in.
  void ExpectFinalState(const HalPass& pass) {
    EXPECT_EQ(pass.cfun.Value(), "+CFUN: 1") << pass.cfun.text;
    EXPECT_EQ(pass.cpin.Value(), "+CPIN: READY") << pass.cpin.text;
    EXPECT_EQ(pass.iccid.Value(), kIccid) << pass.iccid.text;
    EXPECT_EQ(pass.imsi.Value(), kImsi) << pass.imsi.text;
    EXPECT_EQ(pass.ad.Value(), "+CRSM: 144,0,00000002") << pass.ad.text;
    EXPECT_EQ(Sim()->GetSimStatus(), SimService::SIM_STATUS_READY);
    EXPECT_EQ(Sim()->GetSimOperator(), "20890");
  }

  // What the socket received unsolicited, once quiet.
  std::string Unsolicited() { return ReadAvailable(rig_->client, 300, 2000); }

  std::shared_ptr<FakeControl> fake_;
  std::unique_ptr<MbimTestRig> rig_;
};

TEST_F(MbimSimStartupTest, RadioThenSimThenHplmn) {
  fake_->hold_subscriber = true;
  fake_->hold_home_provider = true;
  Create();

  // AT+CFUN? waits for the radio answer.
  Answer cfun = Ask("AT+CFUN?", [&] {
    FinishInitialSync(fake_.get(), RadioState{true, true}, SampleRegistration(),
                      SamplePacketService());
  });
  EXPECT_EQ(cfun.Value(), "+CFUN: 1") << cfun.text;
  EXPECT_GE(cfun.elapsed, std::chrono::milliseconds(150));  // it waited
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));
  // AT+CPIN? waits for the SIM answer.
  Answer cpin = Ask("AT+CPIN?", [&] {
    fake_->FinishSubscriber(0, DefaultSubscriberAnswer());
  });
  EXPECT_EQ(cpin.Value(), "+CPIN: READY") << cpin.text;
  EXPECT_GE(cpin.elapsed, std::chrono::milliseconds(150));  // it waited
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  fake_->FinishHomeProvider(0, Hplmn("20890"));
  ASSERT_TRUE(WaitFor([&] { return Sim()->GetSimOperator() == "20890"; }));
  // Neither answer is announced: AT+CFUN? already told the radio state.
  const std::string urc = cfun.Trailing() + cpin.Trailing() + Unsolicited();
  EXPECT_EQ(urc.find("+CFUN:"), std::string::npos) << urc;

  ExpectFinalState(RunHalPass());
}

TEST_F(MbimSimStartupTest, SimThenRadioThenHplmn) {
  fake_->hold_subscriber = true;
  fake_->hold_home_provider = true;
  Create();

  // The SIM reports itself before the modem answered the radio query.
  fake_->IndicateSubscriber(DefaultSubscriberAnswer());
  ASSERT_TRUE(WaitFor([&] { return rig_->radio->Subscriber().has_value(); }));

  Answer cfun = Ask("AT+CFUN?", [&] {
    FinishInitialSync(fake_.get(), RadioState{true, true}, SampleRegistration(),
                      SamplePacketService());
  });
  EXPECT_EQ(cfun.Value(), "+CFUN: 1") << cfun.text;
  EXPECT_GE(cfun.elapsed, std::chrono::milliseconds(150));  // it waited
  // The SIM is known already: AT+CPIN? needs no request.
  Answer cpin = Ask("AT+CPIN?");
  EXPECT_EQ(cpin.Value(), "+CPIN: READY") << cpin.text;
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->subscriber_calls.size(), 0u);
  }
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  fake_->FinishHomeProvider(0, Hplmn("20890"));
  ASSERT_TRUE(WaitFor([&] { return Sim()->GetSimOperator() == "20890"; }));
  const std::string urc = cfun.Trailing() + cpin.Trailing() + Unsolicited();
  EXPECT_EQ(urc.find("+CFUN:"), std::string::npos) << urc;

  ExpectFinalState(RunHalPass());
}

// The HAL reads EF_AD right after +CPIN: READY, and Android never reads it
// again: EF_AD waits for the HOME_PROVIDER answer, within the deadline.
TEST_F(MbimSimStartupTest, HplmnLateWithinDeadline) {
  fake_->hold_home_provider = true;
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, true}, SampleRegistration(),
                  SamplePacketService());
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  ASSERT_TRUE(WaitFor(
      [&] { return Sim()->GetSimStatus() == SimService::SIM_STATUS_READY; }));

  Answer cpin = Ask("AT+CPIN?");
  EXPECT_EQ(cpin.Value(), "+CPIN: READY") << cpin.text;
  Answer ad = Ask(kReadAdHal,
                  [&] { fake_->FinishHomeProvider(0, Hplmn("20890")); });
  EXPECT_EQ(ad.Value(), "+CRSM: 144,0,00000002") << ad.text;
  EXPECT_GE(ad.elapsed, std::chrono::milliseconds(150));  // it waited
  EXPECT_EQ(HomeProviderCalls(), 1u);
  EXPECT_EQ(ad.Trailing() + Unsolicited(), "");

  ExpectFinalState(RunHalPass());
}

// SUBSCRIBER_READY_STATUS then HOME_PROVIDER, both late: one deadline from
// the arrival of the command covers both.
TEST_F(MbimSimStartupTest, SimThenHplmnLateWithinOneDeadline) {
  fake_->hold_subscriber = true;
  fake_->hold_home_provider = true;
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, true}, SampleRegistration(),
                  SamplePacketService());
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));

  Answer ad = Ask(kReadAdHal, [&] {
    fake_->FinishSubscriber(0, DefaultSubscriberAnswer());
    ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    fake_->FinishHomeProvider(0, Hplmn("20890"));
  });
  EXPECT_EQ(ad.Value(), "+CRSM: 144,0,00000002") << ad.text;
  EXPECT_GE(ad.elapsed, std::chrono::milliseconds(650));  // it waited
}

// The wait for HOME_PROVIDER does not restart the deadline when the SIM
// state comes: the answer still comes within the HAL's budget.
TEST_F(MbimSimStartupTest, SimLateThenNoHplmnKeepsOneDeadline) {
  fake_->hold_subscriber = true;
  fake_->hold_home_provider = true;
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, true}, SampleRegistration(),
                  SamplePacketService());
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));

  Answer ad = Ask(kReadAdHal, [&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    fake_->FinishSubscriber(0, DefaultSubscriberAnswer());
  });
  EXPECT_EQ(ad.Value(), "+CRSM: 106,130") << ad.text;
  EXPECT_GE(ad.elapsed, std::chrono::milliseconds(1800)) << ad.text;
  Answer cpin = Ask("AT+CPIN?");
  EXPECT_EQ(cpin.Value(), "+CPIN: READY") << cpin.text;
  EXPECT_EQ(HomeProviderCalls(), 1u);
}

// No HOME_PROVIDER answer within the deadline: EF_AD is not found, the SIM
// stays READY, and a read while the request is still out sends no other.
// The late answer serves the next read.
TEST_F(MbimSimStartupTest, HplmnLateBeyondDeadline) {
  fake_->hold_home_provider = true;
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, true}, SampleRegistration(),
                  SamplePacketService());
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  ASSERT_TRUE(WaitFor(
      [&] { return Sim()->GetSimStatus() == SimService::SIM_STATUS_READY; }));

  Answer ad = Ask(kReadAdHal);
  EXPECT_EQ(ad.Value(), "+CRSM: 106,130") << ad.text;
  EXPECT_GE(ad.elapsed, std::chrono::milliseconds(1800)) << ad.text;
  Answer cpin = Ask("AT+CPIN?");
  EXPECT_EQ(cpin.Value(), "+CPIN: READY") << cpin.text;
  ad = Ask(kReadAdHal);
  EXPECT_EQ(ad.Value(), "+CRSM: 106,130") << ad.text;
  EXPECT_EQ(HomeProviderCalls(), 1u);

  fake_->FinishHomeProvider(0, Hplmn("20890"));
  ASSERT_TRUE(WaitFor([&] { return Sim()->GetSimOperator() == "20890"; }));
  // The HPLMN is not announced.
  EXPECT_EQ(Unsolicited(), "");
  ad = Ask(kReadAdHal);
  EXPECT_EQ(ad.Value(), "+CRSM: 144,0,00000002") << ad.text;
  EXPECT_LT(ad.elapsed, std::chrono::milliseconds(1000)) << ad.text;
  EXPECT_EQ(HomeProviderCalls(), 1u);

  ExpectFinalState(RunHalPass());
}

// A failed HOME_PROVIDER: EF_AD is not found at once and the SIM stays READY;
// the next read of EF_AD asks the modem again.
TEST_F(MbimSimStartupTest, HplmnFailureThenAskedAgainByNextRead) {
  fake_->hold_home_provider = true;
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, true}, SampleRegistration(),
                  SamplePacketService());
  ASSERT_TRUE(fake_->WaitHomeProviderCalls(1));
  ASSERT_TRUE(WaitFor(
      [&] { return Sim()->GetSimStatus() == SimService::SIM_STATUS_READY; }));

  Answer ad = Ask(kReadAdHal, [&] {
    fake_->FinishHomeProvider(
        0, std::nullopt,
        TransportError::Rejected(MbimBackend::StatusBusy, "busy"));
  });
  EXPECT_EQ(ad.Value(), "+CRSM: 106,130") << ad.text;
  EXPECT_LT(ad.elapsed, std::chrono::milliseconds(1000)) << ad.text;
  Answer cpin = Ask("AT+CPIN?");
  EXPECT_EQ(cpin.Value(), "+CPIN: READY") << cpin.text;
  EXPECT_EQ(HomeProviderCalls(), 1u);

  ad = Ask(kReadAdHal, [&] {
    ASSERT_TRUE(fake_->WaitHomeProviderCalls(2));
    fake_->FinishHomeProvider(1, Hplmn("20890"));
  });
  EXPECT_EQ(ad.Value(), "+CRSM: 144,0,00000002") << ad.text;
  EXPECT_EQ(HomeProviderCalls(), 2u);

  ExpectFinalState(RunHalPass());
}

TEST_F(MbimSimStartupTest, RadioUnknownWhileSimKnown) {
  Create();
  // A registration indication makes the modem available before it answered
  // the radio query: the SIM is read while the radio state is unknown.
  fake_->IndicateRegistration(SampleRegistration());
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));
  ASSERT_TRUE(WaitFor([&] { return Sim()->GetSimOperator() == "20890"; }));
  ASSERT_FALSE(rig_->radio->State().has_value());
  ReadAvailable(rig_->client);

  // AT+CFUN? waits for the radio answer, the rest is known.
  Answer cfun = Ask("AT+CFUN?", [&] {
    FinishInitialSync(fake_.get(), RadioState{true, true}, SampleRegistration(),
                      SamplePacketService());
  });
  EXPECT_EQ(cfun.Value(), "+CFUN: 1") << cfun.text;
  EXPECT_GE(cfun.elapsed, std::chrono::milliseconds(150));  // it waited
  // The radio query AT+CFUN? queued behind the initial ones.
  ASSERT_TRUE(fake_->WaitRadioCalls(2));
  fake_->FinishRadio(1, RadioState{true, true});
  const std::string urc = cfun.Trailing() + Unsolicited();
  EXPECT_EQ(urc.find("+CFUN:"), std::string::npos) << urc;

  ExpectFinalState(RunHalPass());
}

TEST_F(MbimSimStartupTest, SimRejectedThenRadio) {
  fake_->hold_subscriber = true;
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, false}, SampleRegistration(),
                  SamplePacketService());
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));

  Answer cfun = Ask("AT+CFUN?");
  EXPECT_EQ(cfun.Value(), "+CFUN: 0") << cfun.text;
  // The modem refuses the SIM query: Android sees no SIM.
  Answer cpin = Ask("AT+CPIN?", [&] {
    fake_->FinishSubscriber(
        0, std::nullopt,
        TransportError::Rejected(MbimBackend::StatusBusy, "busy"));
  });
  EXPECT_TRUE(cpin.Cme10()) << cpin.text;

  // The radio comes on: Android is told, and reads the SIM again.
  fake_->IndicateRadio(RadioState{true, true});
  const std::string urc = Unsolicited();
  EXPECT_EQ(CountOf(urc, "+CFUN: 1"), 1u) << urc;
  EXPECT_EQ(urc.find("+CFUN: 0"), std::string::npos) << urc;

  cfun = Ask("AT+CFUN?");
  EXPECT_EQ(cfun.Value(), "+CFUN: 1") << cfun.text;
  // The command asks the modem again, which answers this time.
  cpin = Ask("AT+CPIN?", [&] {
    ASSERT_TRUE(fake_->WaitSubscriberCalls(2));
    fake_->FinishSubscriber(1, DefaultSubscriberAnswer());
  });
  EXPECT_EQ(cpin.Value(), "+CPIN: READY") << cpin.text;
  ASSERT_TRUE(WaitFor([&] { return Sim()->GetSimOperator() == "20890"; }));

  ExpectFinalState(RunHalPass());
}

// Documents the accepted hot-swap limit (doc/external_modem.md §7): a SIM
// answer that comes after Android settled on "absent" is not announced while
// the radio stays on. Only a real radio transition makes Android read the SIM
// again.
TEST_F(MbimSimStartupTest, LateSimAfterAndroidSawAbsent) {
  fake_->hold_subscriber = true;
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, true}, SampleRegistration(),
                  SamplePacketService());
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));

  Answer cfun = Ask("AT+CFUN?");
  EXPECT_EQ(cfun.Value(), "+CFUN: 1") << cfun.text;
  // No SIM answer within the bounded wait: CME 10, before the HAL gives up.
  Answer cpin = Ask("AT+CPIN?");
  EXPECT_TRUE(cpin.Cme10()) << cpin.text;
  EXPECT_GE(cpin.elapsed, std::chrono::milliseconds(1800)) << cpin.text;

  // The SIM answers late, the radio stays on: nothing is sent to Android,
  // neither "+CFUN:" nor any other line.
  fake_->FinishSubscriber(0, DefaultSubscriberAnswer());
  ASSERT_TRUE(WaitFor(
      [&] { return Sim()->GetSimStatus() == SimService::SIM_STATUS_READY; }));
  ASSERT_TRUE(WaitFor([&] { return Sim()->GetSimOperator() == "20890"; }));
  EXPECT_EQ(cpin.Trailing() + Unsolicited(), "");

  // A command that asks gets the late answer, without a new request.
  cpin = Ask("AT+CPIN?");
  EXPECT_EQ(cpin.Value(), "+CPIN: READY") << cpin.text;
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->subscriber_calls.size(), 1u);
  }

  // A real radio transition: Android is told, and reads the SIM again.
  fake_->IndicateRadio(RadioState{true, false});
  std::string urc = Unsolicited();
  EXPECT_EQ(CountOf(urc, "+CFUN: 0"), 1u) << urc;
  EXPECT_EQ(urc.find("+CFUN: 1"), std::string::npos) << urc;
  fake_->IndicateRadio(RadioState{true, true});
  urc = Unsolicited();
  EXPECT_EQ(CountOf(urc, "+CFUN: 1"), 1u) << urc;
  EXPECT_EQ(urc.find("+CFUN: 0"), std::string::npos) << urc;

  ExpectFinalState(RunHalPass());
}

}  // namespace
}  // namespace cuttlefish
