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

// SIM PIN handling (+CPIN=, +CPINR, +CLCK, +CPWD) over MBIM PIN / PIN_LIST.
//
// Unknown counters are answered as -1. The ranchu HAL of Android 17 accepts
// it: AtResponse::CPINR::parse reads the counters with std::from_chars on an
// int (device/generic/goldfish/hals/radio/Parser.cpp:74), which parses a
// leading minus sign.

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/sim_service.h"
#include "cuttlefish/host/commands/modem_simulator/unittest/mbim_test_setup.h"

namespace fs = std::filesystem;

using namespace cuttlefish;
using namespace cuttlefish::testing;

namespace cuttlefish {
namespace {

const std::string kTmpDir = MbimTestTmpDir("mbim_sim_pin_test");
const char kIccid[] = "8933012345678901234";

SubscriberReadyStatus Srs(int state) {
  SubscriberReadyStatus status;
  status.ready_state = state;
  status.sim_iccid = kIccid;
  if (state == MbimBackend::ReadyStateInitialized) {
    status.subscriber_id = "208901234567890";
  }
  return status;
}

PinResult PinInfo(int type, int state, uint32_t remaining) {
  PinResult result;
  result.op = MbimBackend::PinOp::kQuery;
  result.pin_type = type;
  result.pin_state = state;
  result.remaining_attempts = remaining;
  return result;
}

PinResult PinList(int pin1_mode) {
  PinResult result;
  result.op = MbimBackend::PinOp::kList;
  result.pin1_mode = pin1_mode;
  return result;
}

std::pair<std::optional<PinResult>, TransportError> Answer(PinResult result) {
  return {result, TransportError()};
}

std::pair<std::optional<PinResult>, TransportError> Refuse(uint32_t status) {
  return {std::nullopt, TransportError::Rejected(status, "refused")};
}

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

size_t CountSets(const std::vector<PinRequest>& calls) {
  size_t sets = 0;
  for (const auto& call : calls) {
    sets += call.op == MbimBackend::PinOp::kSet;
  }
  return sets;
}

class MbimSimPinTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() { ConfigureNvram(kTmpDir); }
  static void TearDownTestSuite() { fs::remove_all(kTmpDir); }

 protected:
  void SetUp() override { fake_ = std::make_shared<FakeControl>(); }

  void Start() {
    rig_ = StartRig(kTmpDir, fake_, RadioState{true, true},
                    SampleRegistration(), SamplePacketService());
  }

  void Respond(std::function<std::pair<std::optional<PinResult>,
                                       TransportError>(const PinRequest&)>
                   responder) {
    std::lock_guard lock(fake_->mutex);
    fake_->pin_responder = std::move(responder);
  }

  std::string Command(const std::string& command) {
    SendCommand(rig_->client, command + "\r");
    return ReadResponse(rig_->client);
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

  std::shared_ptr<FakeControl> fake_;
  std::unique_ptr<MbimTestRig> rig_;
};

TEST_F(MbimSimPinTest, LockedSimReportsPin) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  Respond([](const PinRequest&) {
    return Answer(
        PinInfo(MbimBackend::PinTypePin1, MbimBackend::PinStateLocked, 3));
  });
  Start();
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(cpin.find("+CPIN: SIM PIN"), std::string::npos) << cpin;
  const std::string cpinr = Command("AT+CPINR=\"SIM PIN\"");
  EXPECT_NE(cpinr.find("+CPINR: SIM PIN,3,-1"), std::string::npos) << cpinr;
}

// +CIMI (TS 27.007 §5.6) reads EF_IMSI, which needs PIN1 (TS 31.102 §4.2.2).
// The ICCID stays readable: the HAL accepts only a string for AT+CICCID after
// +CPIN: SIM PIN.
TEST_F(MbimSimPinTest, ImsiNeedsThePin) {
  SubscriberReadyStatus locked = Srs(MbimBackend::ReadyStateDeviceLocked);
  locked.subscriber_id = "208901234567890";
  fake_->subscriber_answer = locked;
  Respond([](const PinRequest&) {
    return Answer(
        PinInfo(MbimBackend::PinTypePin1, MbimBackend::PinStateLocked, 3));
  });
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: SIM PIN"), std::string::npos);
  const std::string imsi = Command("AT+CIMI");
  EXPECT_NE(imsi.find("+CME ERROR: 11"), std::string::npos) << imsi;
  EXPECT_EQ(imsi.find("208901234567890"), std::string::npos) << imsi;
  const std::string iccid = Command("AT+CICCID");
  EXPECT_NE(iccid.find(kIccid), std::string::npos) << iccid;
}

// Locked, before the PIN state is known: still no IMSI.
TEST_F(MbimSimPinTest, ImsiHiddenWhileThePinStateIsUnknown) {
  SubscriberReadyStatus locked = Srs(MbimBackend::ReadyStateDeviceLocked);
  locked.subscriber_id = "208901234567890";
  fake_->subscriber_answer = locked;
  fake_->hold_pin = true;
  Start();
  const std::string imsi = Command("AT+CIMI");
  EXPECT_NE(imsi.find("+CME ERROR: 14"), std::string::npos) << imsi;
  EXPECT_EQ(imsi.find("208901234567890"), std::string::npos) << imsi;
}

TEST_F(MbimSimPinTest, ImsiNeedsThePuk) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  Respond([](const PinRequest&) {
    return Answer(
        PinInfo(MbimBackend::PinTypePuk1, MbimBackend::PinStateLocked, 10));
  });
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: SIM PUK"), std::string::npos);
  const std::string imsi = Command("AT+CIMI");
  EXPECT_NE(imsi.find("+CME ERROR: 12"), std::string::npos) << imsi;
}

TEST_F(MbimSimPinTest, WrongPinDecrementsCounter) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  auto remaining = std::make_shared<uint32_t>(3);
  Respond([remaining](const PinRequest& request) {
    if (request.op == MbimBackend::PinOp::kSet) {
      --*remaining;
      return Refuse(MbimBackend::StatusFailure);
    }
    return Answer(PinInfo(MbimBackend::PinTypePin1, MbimBackend::PinStateLocked,
                          *remaining));
  });
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: SIM PIN"), std::string::npos);

  const std::string wrong = Command("AT+CPIN=0000");
  EXPECT_NE(wrong.find("+CME ERROR: 16"), std::string::npos) << wrong;
  // The counter is read again before the error is answered, so a +CPINR
  // sent right after sees the new value.
  const std::string cpinr = Command("AT+CPINR=\"SIM PIN\"");
  EXPECT_NE(cpinr.find("+CPINR: SIM PIN,2,-1"), std::string::npos) << cpinr;

  const auto calls = fake_->PinCalls();
  ASSERT_GE(calls.size(), 3u);
  EXPECT_EQ(calls[1].op, MbimBackend::PinOp::kSet);
  EXPECT_EQ(calls[1].pin_type, MbimBackend::PinTypePin1);
  EXPECT_EQ(calls[1].operation, MbimBackend::PinOperationEnter);
  EXPECT_EQ(calls[1].pin, "0000");
  EXPECT_EQ(calls[2].op, MbimBackend::PinOp::kQuery);
}

TEST_F(MbimSimPinTest, PukState) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  Respond([](const PinRequest&) {
    return Answer(
        PinInfo(MbimBackend::PinTypePuk1, MbimBackend::PinStateLocked, 10));
  });
  Start();
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(cpin.find("+CPIN: SIM PUK"), std::string::npos) << cpin;
  const std::string puk = Command("AT+CPINR=\"SIM PUK\"");
  EXPECT_NE(puk.find("+CPINR: SIM PUK,10,-1"), std::string::npos) << puk;
  const std::string pin = Command("AT+CPINR=\"SIM PIN\"");
  EXPECT_NE(pin.find("+CPINR: SIM PIN,0,-1"), std::string::npos) << pin;
}

TEST_F(MbimSimPinTest, PukWithNewPin) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  Respond([this](const PinRequest& request) {
    if (request.op == MbimBackend::PinOp::kSet) {
      fake_->subscriber_answer = Srs(MbimBackend::ReadyStateInitialized);
      return Answer(PinInfo(MbimBackend::PinTypeUnknown,
                            MbimBackend::PinStateUnlocked, 0));
    }
    return Answer(
        PinInfo(MbimBackend::PinTypePuk1, MbimBackend::PinStateLocked, 10));
  });
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: SIM PUK"), std::string::npos);
  const std::string missing = Command("AT+CPIN=12345678");
  EXPECT_NE(missing.find("+CME ERROR: 3"), std::string::npos) << missing;

  const std::string ok = Command("AT+CPIN=12345678,4321");
  EXPECT_NE(ok.find("OK"), std::string::npos) << ok;
  EXPECT_EQ(ok.find("ERROR"), std::string::npos) << ok;
  const auto calls = fake_->PinCalls();
  ASSERT_EQ(CountSets(calls), 1u);
  const PinRequest& set = calls[1];
  EXPECT_EQ(set.pin_type, MbimBackend::PinTypePuk1);
  EXPECT_EQ(set.operation, MbimBackend::PinOperationEnter);
  EXPECT_EQ(set.pin, "12345678");
  EXPECT_EQ(set.new_pin, "4321");
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(cpin.find("+CPIN: READY"), std::string::npos) << cpin;
}

TEST_F(MbimSimPinTest, CorrectPinUnlocks) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  Respond([this](const PinRequest& request) {
    if (request.op == MbimBackend::PinOp::kSet) {
      fake_->subscriber_answer = Srs(MbimBackend::ReadyStateInitialized);
      return Answer(PinInfo(MbimBackend::PinTypeUnknown,
                            MbimBackend::PinStateUnlocked, 0));
    }
    return Answer(
        PinInfo(MbimBackend::PinTypePin1, MbimBackend::PinStateLocked, 3));
  });
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: SIM PIN"), std::string::npos);
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));

  const std::string ok = Command("AT+CPIN=1234");
  EXPECT_NE(ok.find("OK"), std::string::npos) << ok;
  EXPECT_EQ(ok.find("ERROR"), std::string::npos) << ok;
  // The SIM state is read again before OK is answered.
  {
    std::lock_guard lock(fake_->mutex);
    EXPECT_EQ(fake_->subscriber_calls.size(), 2u);
  }
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(cpin.find("+CPIN: READY"), std::string::npos) << cpin;
  const auto calls = fake_->PinCalls();
  ASSERT_EQ(CountSets(calls), 1u);
  EXPECT_EQ(calls[1].pin_type, MbimBackend::PinTypePin1);
  EXPECT_EQ(calls[1].operation, MbimBackend::PinOperationEnter);
  EXPECT_EQ(calls[1].pin, "1234");
}

TEST_F(MbimSimPinTest, CpinrAlwaysAnswersCpinr) {
  // What VirtualLTE answers for an unlocked SIM: no PIN required.
  Respond([](const PinRequest&) {
    return Answer(
        PinInfo(MbimBackend::PinTypeUnknown, MbimBackend::PinStateUnlocked, 0));
  });
  Start();
  for (int round = 0; round < 2; ++round) {
    for (const char* type : {"SIM PIN", "SIM PIN2", "SIM PUK", "SIM PUK2"}) {
      const std::string cpinr =
          Command(std::string("AT+CPINR=\"") + type + "\"");
      EXPECT_NE(cpinr.find(std::string("+CPINR: ") + type + ",-1,-1"),
                std::string::npos)
          << cpinr;
      EXPECT_EQ(cpinr.find("CME"), std::string::npos) << cpinr;
    }
    ASSERT_TRUE(fake_->WaitPinCalls(1));
  }
}

TEST_F(MbimSimPinTest, CpinrWithoutPinSupport) {
  Start();  // every PIN request refused
  for (int round = 0; round < 2; ++round) {
    const std::string cpinr = Command("AT+CPINR=\"SIM PIN\"");
    EXPECT_NE(cpinr.find("+CPINR: SIM PIN,-1,-1"), std::string::npos) << cpinr;
    EXPECT_EQ(cpinr.find("CME"), std::string::npos) << cpinr;
    ASSERT_TRUE(fake_->WaitPinCalls(1));
  }
}

TEST_F(MbimSimPinTest, UnknownCounterIsMinusOne) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  Respond([](const PinRequest&) {
    return Answer(PinInfo(MbimBackend::PinTypePin1, MbimBackend::PinStateLocked,
                          0xffffffffu));
  });
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: SIM PIN"), std::string::npos);
  const std::string cpinr = Command("AT+CPINR=\"SIM PIN\"");
  EXPECT_NE(cpinr.find("+CPINR: SIM PIN,-1,-1"), std::string::npos) << cpinr;
}

TEST_F(MbimSimPinTest, ScLockQuery) {
  auto mode = std::make_shared<int>(MbimBackend::PinModeNotSupported);
  Respond([mode](const PinRequest& request) {
    if (request.op == MbimBackend::PinOp::kList) {
      return Answer(PinList(*mode));
    }
    return Refuse(MbimBackend::StatusNoDeviceSupport);
  });
  Start();
  const std::string unsupported = Command("AT+CLCK=\"SC\",2,\"\",7");
  EXPECT_NE(unsupported.find("+CLCK: 0"), std::string::npos) << unsupported;
  EXPECT_NE(unsupported.find("OK"), std::string::npos) << unsupported;
  {
    std::lock_guard lock(fake_->mutex);
    *mode = MbimBackend::PinModeEnabled;
  }
  const std::string enabled = Command("AT+CLCK=\"SC\",2");
  EXPECT_NE(enabled.find("+CLCK: 1"), std::string::npos) << enabled;
  {
    std::lock_guard lock(fake_->mutex);
    *mode = MbimBackend::PinModeDisabled;
  }
  const std::string disabled = Command("AT+CLCK=\"SC\",2");
  EXPECT_NE(disabled.find("+CLCK: 0"), std::string::npos) << disabled;
  for (const auto& call : fake_->PinCalls()) {
    EXPECT_EQ(call.op, MbimBackend::PinOp::kList);
  }
}

TEST_F(MbimSimPinTest, ScLockSetUnsupported) {
  Respond([](const PinRequest& request) {
    if (request.op == MbimBackend::PinOp::kList) {
      return Answer(PinList(MbimBackend::PinModeNotSupported));
    }
    return Refuse(MbimBackend::StatusNoDeviceSupport);
  });
  Start();
  // PIN_LIST said the PIN cannot be enabled or disabled: refused at once.
  ASSERT_NE(Command("AT+CLCK=\"SC\",2").find("+CLCK: 0"), std::string::npos);
  const std::string listed = Command("AT+CLCK=\"SC\",1,\"1234\",7");
  EXPECT_NE(listed.find("+CME ERROR: 4"), std::string::npos) << listed;
  EXPECT_EQ(CountSets(fake_->PinCalls()), 0u);
}

TEST_F(MbimSimPinTest, ScLockSetRefusedByModem) {
  Start();  // every PIN request refused: StatusNoDeviceSupport
  const std::string lock = Command("AT+CLCK=\"SC\",1,\"1234\",7");
  EXPECT_NE(lock.find("+CME ERROR: 4"), std::string::npos) << lock;
  const auto calls = fake_->PinCalls();
  ASSERT_EQ(calls.size(), 1u);
  EXPECT_EQ(calls[0].op, MbimBackend::PinOp::kSet);
  EXPECT_EQ(calls[0].pin_type, MbimBackend::PinTypePin1);
  EXPECT_EQ(calls[0].operation, MbimBackend::PinOperationEnable);
  EXPECT_EQ(calls[0].pin, "1234");
}

TEST_F(MbimSimPinTest, ScLockSetAndPasswordChange) {
  auto wrong = std::make_shared<bool>(false);
  Respond([wrong](const PinRequest& request) {
    if (request.op == MbimBackend::PinOp::kSet) {
      if (*wrong) {
        return Refuse(MbimBackend::StatusFailure);
      }
      return Answer(PinInfo(MbimBackend::PinTypeUnknown,
                            MbimBackend::PinStateUnlocked, 0));
    }
    if (request.op == MbimBackend::PinOp::kList) {
      return Answer(PinList(MbimBackend::PinModeEnabled));
    }
    return Answer(
        PinInfo(MbimBackend::PinTypeUnknown, MbimBackend::PinStateUnlocked, 0));
  });
  Start();
  const std::string unlock = Command("AT+CLCK=\"SC\",0,\"1234\",7");
  EXPECT_NE(unlock.find("OK"), std::string::npos) << unlock;
  const std::string change = Command("AT+CPWD=\"SC\",\"1234\",\"5678\"");
  EXPECT_NE(change.find("OK"), std::string::npos) << change;
  const std::string cpin_change = Command("AT+CPIN=5678,8765");
  EXPECT_NE(cpin_change.find("OK"), std::string::npos) << cpin_change;
  {
    std::lock_guard lock(fake_->mutex);
    *wrong = true;
  }
  const std::string refused = Command("AT+CPWD=\"SC\",\"0000\",\"5678\"");
  EXPECT_NE(refused.find("+CME ERROR: 16"), std::string::npos) << refused;

  std::vector<PinRequest> sets;
  for (const auto& call : fake_->PinCalls()) {
    if (call.op == MbimBackend::PinOp::kSet) {
      sets.push_back(call);
    }
  }
  ASSERT_EQ(sets.size(), 4u);
  EXPECT_EQ(sets[0].operation, MbimBackend::PinOperationDisable);
  EXPECT_EQ(sets[0].pin, "1234");
  EXPECT_EQ(sets[1].operation, MbimBackend::PinOperationChange);
  EXPECT_EQ(sets[1].pin, "1234");
  EXPECT_EQ(sets[1].new_pin, "5678");
  EXPECT_EQ(sets[2].operation, MbimBackend::PinOperationChange);
  EXPECT_EQ(sets[2].pin, "5678");
  EXPECT_EQ(sets[2].new_pin, "8765");
  for (const auto& set : sets) {
    EXPECT_EQ(set.pin_type, MbimBackend::PinTypePin1);
  }
}

TEST_F(MbimSimPinTest, Pin2Refused) {
  Respond([](const PinRequest&) {
    return Answer(
        PinInfo(MbimBackend::PinTypeUnknown, MbimBackend::PinStateUnlocked, 0));
  });
  Start();
  const std::string pin2 = Command("AT+CPIN=1234");
  EXPECT_NE(pin2.find("+CME ERROR: 4"), std::string::npos) << pin2;
  EXPECT_EQ(CountSets(fake_->PinCalls()), 0u);
}

TEST_F(MbimSimPinTest, FdAndBarringRefused) {
  Respond([](const PinRequest&) {
    return Answer(
        PinInfo(MbimBackend::PinTypeUnknown, MbimBackend::PinStateUnlocked, 0));
  });
  Start();
  for (const char* command :
       {"AT+CLCK=\"FD\",2,\"\",7", "AT+CLCK=\"FD\",1,\"5678\",7",
        "AT+CLCK=\"AO\",2,\"\",7", "AT+CLCK=\"AO\",1,\"1234\",1",
        "AT+CLCK=\"P2\",2", "AT+CPWD=\"P2\",\"5678\",\"8765\"",
        "AT+CPWD=\"FD\",\"5678\",\"8765\"",
        "AT+CPWD=\"AB\",\"0000\",\"1111\""}) {
    const std::string response = Command(command);
    EXPECT_NE(response.find("+CME ERROR: 4"), std::string::npos)
        << command << ": " << response;
  }
  EXPECT_TRUE(fake_->PinCalls().empty());
}

TEST_F(MbimSimPinTest, HeldSetAnswersCme100AtDeadlineOnce) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  Respond([](const PinRequest&) {
    return Answer(
        PinInfo(MbimBackend::PinTypePin1, MbimBackend::PinStateLocked, 3));
  });
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: SIM PIN"), std::string::npos);
  {
    std::lock_guard lock(fake_->mutex);
    fake_->hold_pin = true;
  }
  const auto sent = std::chrono::steady_clock::now();
  SendCommand(rig_->client, "AT+CPIN=1234\r");
  const std::string answer =
      ReadResponseWithin(rig_->client, std::chrono::milliseconds(3000));
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  EXPECT_NE(answer.find("+CME ERROR: 100"), std::string::npos) << answer;
  EXPECT_GE(elapsed, std::chrono::milliseconds(1800));
  EXPECT_LT(elapsed, std::chrono::milliseconds(2300));

  fake_->FinishPin(0, std::nullopt,
                   TransportError::Rejected(MbimBackend::StatusFailure, "bad"));
  EXPECT_EQ(ReadAvailable(rig_->client, 300, 600), "");
  // The connection survives: the next command is served.
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(cpin.find("+CPIN:"), std::string::npos) << cpin;
}

// A PIN entry the modem does not answer within the backend's timeout may
// still have unlocked the SIM: the backend ends it without losing the modem,
// and the SIM state is read again instead of kept.
TEST_F(MbimSimPinTest, PinEntrySlowerThanTheBackendReadsTheSimAgain) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  auto unlocked = std::make_shared<bool>(false);  // guarded by fake_->mutex
  Respond([unlocked](const PinRequest&) {
    return *unlocked ? Answer(PinInfo(MbimBackend::PinTypeUnknown,
                                     MbimBackend::PinStateUnlocked, 0))
                    : Answer(PinInfo(MbimBackend::PinTypePin1,
                                     MbimBackend::PinStateLocked, 3));
  });
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, true}, SampleRegistration(),
                  SamplePacketService(), std::chrono::milliseconds(1500));
  // The SMS start-up requests: an SMS timeout would drop the modem.
  ASSERT_TRUE(fake_->WaitSmsCalls(1));
  SmsResult configuration;
  configuration.op = SmsOp::kConfiguration;
  fake_->FinishSms(0, configuration);
  ASSERT_TRUE(fake_->WaitSmsCalls(2));
  SmsResult read;
  read.op = SmsOp::kRead;
  fake_->FinishSms(1, read);
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: SIM PIN"), std::string::npos);
  {
    std::lock_guard lock(fake_->mutex);
    fake_->hold_pin = true;
  }

  // The modem unlocks the SIM at once but answers the entry late.
  SendCommand(rig_->client, "AT+CPIN=1234\r");
  ASSERT_TRUE(WaitFor([&] { return CountSets(fake_->PinCalls()) == 1; }));
  {
    std::lock_guard lock(fake_->mutex);
    fake_->hold_pin = false;
    *unlocked = true;
    fake_->subscriber_answer = Srs(MbimBackend::ReadyStateInitialized);
  }
  // Answered at the command's deadline, 2 s: after the backend's 1.5 s.
  const std::string answer =
      ReadResponseWithin(rig_->client, std::chrono::milliseconds(3000));
  EXPECT_NE(answer.find("+CME ERROR: 100"), std::string::npos) << answer;

  // The late answer is ignored; the SIM state is read again.
  fake_->FinishPin(0, PinInfo(MbimBackend::PinTypeUnknown,
                              MbimBackend::PinStateUnlocked, 0));
  EXPECT_TRUE(rig_->radio->Available());
  const std::string cpin = CommandUntil("AT+CPIN?", "+CPIN: READY");
  EXPECT_NE(cpin.find("+CPIN: READY"), std::string::npos) << cpin;
}

TEST_F(MbimSimPinTest, CpinWaitsForPinQueryWhileLocked) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  fake_->hold_pin = true;
  Start();
  ASSERT_TRUE(fake_->WaitSubscriberCalls(1));
  ASSERT_TRUE(fake_->WaitPinCalls(1));
  const auto sent = std::chrono::steady_clock::now();
  SendCommand(rig_->client, "AT+CPIN?\r");
  EXPECT_EQ(ReadAvailable(rig_->client, 300, 600), "");
  fake_->FinishPin(
      0, PinInfo(MbimBackend::PinTypePin1, MbimBackend::PinStateLocked, 3));
  const std::string cpin = ReadResponse(rig_->client);
  EXPECT_NE(cpin.find("+CPIN: SIM PIN"), std::string::npos) << cpin;
  EXPECT_EQ(cpin.find("ERROR"), std::string::npos) << cpin;
  EXPECT_LT(std::chrono::steady_clock::now() - sent,
            std::chrono::milliseconds(2300));
  EXPECT_EQ(fake_->PinCalls().size(), 1u);
}

TEST_F(MbimSimPinTest, RefusedPinQueryReleasesCpin) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  Start();  // every PIN request refused
  const auto sent = std::chrono::steady_clock::now();
  const std::string cpin = Command("AT+CPIN?");
  EXPECT_NE(cpin.find("+CME ERROR: 14"), std::string::npos) << cpin;
  EXPECT_LT(std::chrono::steady_clock::now() - sent,
            std::chrono::milliseconds(1000));
}

TEST_F(MbimSimPinTest, StalePinResultIgnoredAfterIccidChange) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  fake_->hold_pin = true;
  Start();
  ASSERT_TRUE(fake_->WaitPinCalls(1));
  SubscriberReadyStatus other = Srs(MbimBackend::ReadyStateDeviceLocked);
  other.sim_iccid = "8933012345678909999";
  fake_->IndicateSubscriber(other);
  ASSERT_NE(CommandUntil("AT+CICCID", "8933012345678909999")
                .find("8933012345678909999"),
            std::string::npos);

  // The answer about the previous SIM is not used: asked again.
  fake_->FinishPin(
      0, PinInfo(MbimBackend::PinTypePuk1, MbimBackend::PinStateLocked, 10));
  ASSERT_TRUE(fake_->WaitPinCalls(2));
  SendCommand(rig_->client, "AT+CPIN?\r");
  EXPECT_EQ(ReadAvailable(rig_->client, 300, 600), "");
  fake_->FinishPin(
      1, PinInfo(MbimBackend::PinTypePin1, MbimBackend::PinStateLocked, 3));
  const std::string cpin = ReadResponse(rig_->client);
  EXPECT_NE(cpin.find("+CPIN: SIM PIN"), std::string::npos) << cpin;
  EXPECT_EQ(cpin.find("SIM PUK"), std::string::npos) << cpin;
}

TEST_F(MbimSimPinTest, CpinrNeverWaitsForThePinQuery) {
  fake_->hold_pin = true;
  Start();
  for (int i = 0; i < 3; ++i) {
    const auto sent = std::chrono::steady_clock::now();
    const std::string cpinr = Command("AT+CPINR=\"SIM PIN\"");
    EXPECT_NE(cpinr.find("+CPINR: SIM PIN,-1,-1"), std::string::npos) << cpinr;
    EXPECT_LT(std::chrono::steady_clock::now() - sent,
              std::chrono::milliseconds(500));
  }
  ASSERT_TRUE(fake_->WaitPinCalls(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(fake_->PinCalls().size(), 1u);
}

TEST_F(MbimSimPinTest, UnlockAnswersOkAtDeadlineWithoutSubscriberAnswer) {
  fake_->subscriber_answer = Srs(MbimBackend::ReadyStateDeviceLocked);
  Respond([this](const PinRequest& request) {
    if (request.op == MbimBackend::PinOp::kSet) {
      fake_->subscriber_answer = Srs(MbimBackend::ReadyStateInitialized);
      fake_->hold_subscriber = true;
      return Answer(PinInfo(MbimBackend::PinTypeUnknown,
                            MbimBackend::PinStateUnlocked, 0));
    }
    return Answer(
        PinInfo(MbimBackend::PinTypePin1, MbimBackend::PinStateLocked, 3));
  });
  Start();
  ASSERT_NE(Command("AT+CPIN?").find("+CPIN: SIM PIN"), std::string::npos);

  const auto sent = std::chrono::steady_clock::now();
  SendCommand(rig_->client, "AT+CPIN=1234\r");
  const std::string ok =
      ReadResponseWithin(rig_->client, std::chrono::milliseconds(3000));
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  // The PIN was accepted: the deadline answers with that, not CME 100.
  EXPECT_NE(ok.find("OK"), std::string::npos) << ok;
  EXPECT_EQ(ok.find("ERROR"), std::string::npos) << ok;
  EXPECT_GE(elapsed, std::chrono::milliseconds(1800));
  EXPECT_LT(elapsed, std::chrono::milliseconds(2300));

  fake_->FinishSubscriber(0, Srs(MbimBackend::ReadyStateInitialized));
  EXPECT_EQ(ReadAvailable(rig_->client, 300, 600), "");
  const std::string cpin = CommandUntil("AT+CPIN?", "+CPIN: READY");
  EXPECT_NE(cpin.find("+CPIN: READY"), std::string::npos) << cpin;
}

}  // namespace
}  // namespace cuttlefish
