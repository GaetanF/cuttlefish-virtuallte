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

// T6: native SMS over the MBIM SMS service.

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

const std::string kTmpDir = MbimTestTmpDir("mbim_sms_test");

// SMS-DELIVER (TP-MTI 0), no SMSC: 25 octets, TPDU 24.
const std::string kDeliverHex =
    "00240B815123106351F100000240516054410005C8329BFD06";
// SMS-STATUS-REPORT (TP-MTI 2), no SMSC: TPDU 25 octets.
const std::string kStatusReportHex =
    "0006070B815123106351F1024051605441000240516054410000";
// SMS-SUBMIT accepted by PDUParser, no SMSC: TPDU 36 octets.
const std::string kSubmitHex =
    "0001000D91688118109844F0000017AFD7903AB55A9BBA69D639D4ADCBF99E3DCCAE9701";

std::vector<uint8_t> Bytes(const std::string& hex) {
  std::vector<uint8_t> out;
  for (size_t i = 0; i < hex.size(); i += 2) {
    out.push_back(
        static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
  }
  return out;
}

SmsRecord Record(uint32_t index, const std::string& hex,
                 uint32_t status = MbimBackend::SmsStatusNew) {
  return SmsRecord{index, status, Bytes(hex)};
}

class MbimSmsTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() { ConfigureNvram(kTmpDir); }
  static void TearDownTestSuite() { fs::remove_all(kTmpDir); }

 protected:
  // Starts the rig and completes the SMS start-up: SMS_CONFIGURATION query,
  // then a Flag=All read of the store returning |stored|.
  void Start(std::vector<SmsRecord> stored = {}) {
    fake_ = std::make_shared<FakeControl>();
    rig_ = StartRig(kTmpDir, fake_, RadioState{true, true},
                    SampleRegistration(), SamplePacketService());
    ASSERT_TRUE(fake_->WaitSmsCalls(1));
    ASSERT_EQ(fake_->SmsCall(0).op, SmsOp::kConfiguration);
    EXPECT_FALSE(fake_->SmsCall(0).set_configuration);
    SmsResult configuration;
    configuration.op = SmsOp::kConfiguration;
    configuration.format = 0;  // PDU
    fake_->FinishSms(0, configuration);
    ASSERT_TRUE(fake_->WaitSmsCalls(2));
    ASSERT_EQ(fake_->SmsCall(1).op, SmsOp::kRead);
    EXPECT_EQ(fake_->SmsCall(1).flag, MbimBackend::SmsFlagAll);
    SmsResult read;
    read.op = SmsOp::kRead;
    read.records = std::move(stored);
    fake_->FinishSms(1, read);
    next_sms_ = 2;
  }

  std::string Command(const std::string& command) {
    SendCommand(rig_->client, command + "\r");
    return ReadResponse(rig_->client);
  }

  // Sends an SMS-SUBMIT through AT+CMGS and returns the index of the
  // resulting MBIM request.
  size_t SubmitSms() {
    SendCommand(rig_->client, "AT+CMGS=36\r");
    std::string prompt = ReadAvailable(rig_->client);
    EXPECT_NE(prompt.find("> "), std::string::npos) << prompt;
    SendCommand(rig_->client, kSubmitHex + "\032");
    EXPECT_TRUE(fake_->WaitSmsCalls(next_sms_ + 1));
    return next_sms_++;
  }

  void IndicateRecords(std::vector<SmsRecord> records) {
    SmsResult indication;
    indication.op = SmsOp::kReadIndication;
    indication.records = std::move(records);
    fake_->IndicateSms(indication);
  }

  std::shared_ptr<FakeControl> fake_;
  std::unique_ptr<MbimTestRig> rig_;
  size_t next_sms_ = 0;
};

TEST_F(MbimSmsTest, StoredMessagesAreDeliveredAtStartup) {
  Start({Record(3, kDeliverHex)});
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_NE(urc.find("+CMT: ,24"), std::string::npos) << urc;
  EXPECT_NE(urc.find(kDeliverHex), std::string::npos) << urc;

  EXPECT_NE(Command("AT+CNMA=1").find("OK"), std::string::npos);
  ASSERT_TRUE(fake_->WaitSmsCalls(3));
  auto remove = fake_->SmsCall(2);
  EXPECT_EQ(remove.op, SmsOp::kDelete);
  EXPECT_EQ(remove.flag, MbimBackend::SmsFlagIndex);
  EXPECT_EQ(remove.index, 3u);
}

TEST_F(MbimSmsTest, IndicationIsPushedWithoutPolling) {
  Start();
  IndicateRecords({Record(1, kDeliverHex)});
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_NE(urc.find("+CMT: ,24"), std::string::npos) << urc;
  EXPECT_NE(urc.find(kDeliverHex), std::string::npos) << urc;
  // Nothing was asked of the modem to get there.
  EXPECT_EQ(fake_->SmsCallCount(), 2u);
}

TEST_F(MbimSmsTest, DuplicateReportsAreDeliveredOnce) {
  Start();
  IndicateRecords({Record(1, kDeliverHex)});
  ReadAvailable(rig_->client);
  // The same message reported again (e.g. by a store read) is ignored.
  IndicateRecords({Record(1, kDeliverHex)});
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_EQ(urc.find("+CMT"), std::string::npos) << urc;
}

TEST_F(MbimSmsTest, OneMessageAtATimeUntilAcknowledged) {
  Start();
  IndicateRecords({Record(1, kDeliverHex), Record(2, kDeliverHex)});
  std::string urc = ReadAvailable(rig_->client);
  size_t first = urc.find("+CMT:");
  ASSERT_NE(first, std::string::npos) << urc;
  EXPECT_EQ(urc.find("+CMT:", first + 1), std::string::npos) << urc;

  SendCommand(rig_->client, "AT+CNMA=1\r");
  std::string after = ReadAvailable(rig_->client);
  EXPECT_NE(after.find("OK"), std::string::npos) << after;
  EXPECT_NE(after.find("+CMT: ,24"), std::string::npos) << after;
  ASSERT_TRUE(fake_->WaitSmsCalls(3));
  EXPECT_EQ(fake_->SmsCall(2).index, 1u);
}

TEST_F(MbimSmsTest, NegativeAcknowledgementKeepsMessageInStore) {
  Start();
  IndicateRecords({Record(4, kDeliverHex)});
  ReadAvailable(rig_->client);
  EXPECT_NE(Command("AT+CNMA=2").find("OK"), std::string::npos);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  for (size_t i = 0; i < fake_->SmsCallCount(); ++i) {
    EXPECT_NE(fake_->SmsCall(i).op, SmsOp::kDelete);
  }
}

TEST_F(MbimSmsTest, StatusReportIsDeliveredAsCds) {
  Start();
  IndicateRecords({Record(9, kStatusReportHex)});
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_NE(urc.find("+CDS: 25"), std::string::npos) << urc;
  EXPECT_NE(urc.find(kStatusReportHex), std::string::npos) << urc;
}

TEST_F(MbimSmsTest, NewMessageStatusTriggersIndexedRead) {
  Start();
  SmsResult status;
  status.op = SmsOp::kStoreStatusIndication;
  status.status_flags = MbimBackend::SmsStatusFlagNewMessage;
  status.message_index = 5;
  fake_->IndicateSms(status);
  ASSERT_TRUE(fake_->WaitSmsCalls(3));
  auto read = fake_->SmsCall(2);
  EXPECT_EQ(read.op, SmsOp::kRead);
  EXPECT_EQ(read.flag, MbimBackend::SmsFlagIndex);
  EXPECT_EQ(read.index, 5u);
  SmsResult result;
  result.op = SmsOp::kRead;
  result.records.push_back(Record(5, kDeliverHex));
  fake_->FinishSms(2, result);
  std::string urc = ReadAvailable(rig_->client);
  EXPECT_NE(urc.find("+CMT: ,24"), std::string::npos) << urc;
}

TEST_F(MbimSmsTest, MalformedIndicationRereadsTheStore) {
  Start();
  SmsResult indication;
  indication.op = SmsOp::kReadIndication;
  fake_->IndicateSms(indication, /*parse_error=*/true);
  ASSERT_TRUE(fake_->WaitSmsCalls(3));
  EXPECT_EQ(fake_->SmsCall(2).op, SmsOp::kRead);
  EXPECT_EQ(fake_->SmsCall(2).flag, MbimBackend::SmsFlagAll);
  EXPECT_TRUE(rig_->radio->Available());
}

TEST_F(MbimSmsTest, SendUsesModemAndItsMessageReference) {
  Start();
  size_t index = SubmitSms();
  auto send = fake_->SmsCall(index);
  EXPECT_EQ(send.op, SmsOp::kSend);
  EXPECT_EQ(send.pdu, Bytes(kSubmitHex));  // passed through unchanged
  EXPECT_EQ(send.timeout, std::chrono::milliseconds(60000));

  // No answer before the network acknowledged the message.
  std::string early = ReadAvailable(rig_->client, 200, 400);
  EXPECT_EQ(early.find("+CMGS"), std::string::npos) << early;

  SmsResult sent;
  sent.op = SmsOp::kSend;
  sent.message_reference = 77;
  fake_->FinishSms(index, sent);
  std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CMGS: 77"), std::string::npos) << response;
  EXPECT_NE(response.find("OK"), std::string::npos) << response;
  // The simulated loopback/status report must not happen.
  std::string later = ReadAvailable(rig_->client, 1500, 2000);
  EXPECT_EQ(later.find("+CMT"), std::string::npos) << later;
  EXPECT_EQ(later.find("+CDS"), std::string::npos) << later;
}

// An SMS_SEND can outlast the HAL's 3 s: the HAL then closes its channel
// and reconnects. The answer to the old connection is dropped, and the new
// one is served normally.
TEST_F(MbimSmsTest, LateSendAnswerAfterReconnectIsDropped) {
  Start();
  const size_t index = SubmitSms();
  rig_->client->Close();
  rig_->client = SharedFD::SocketLocalClient(rig_->socket_path, false,
                                             SOCK_STREAM, 5);
  ASSERT_TRUE(rig_->client->IsOpen());
  ASSERT_NE(Command("AT+CMGF=0").find("OK\r"), std::string::npos);

  SmsResult sent;
  sent.op = SmsOp::kSend;
  sent.message_reference = 77;
  fake_->FinishSms(index, sent);
  EXPECT_EQ(ReadAvailable(rig_->client, 300, 600), "");

  const size_t next = SubmitSms();
  sent.message_reference = 78;
  fake_->FinishSms(next, sent);
  const std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CMGS: 78"), std::string::npos) << response;
  EXPECT_EQ(response.find("+CMGS: 77"), std::string::npos) << response;
}

TEST_F(MbimSmsTest, SendFailuresMapToCmsErrors) {
  Start();
  const std::pair<TransportError, std::string> cases[] = {
      {TransportError::Rejected(MbimBackend::StatusSmsNetworkTimeout, "t"),
       "+CMS ERROR: 332"},
      {TransportError::Rejected(MbimBackend::StatusFailure, "rp-error"),
       "+CMS ERROR: 500"},
      {TransportError::Rejected(MbimBackend::StatusSmsUnknownSmscAddress, "s"),
       "+CMS ERROR: 330"},
      {TransportError::Rejected(MbimBackend::StatusNotRegistered, "n"),
       "+CMS ERROR: 331"},
  };
  for (const auto& [error, expected] : cases) {
    size_t index = SubmitSms();
    fake_->FinishSms(index, std::nullopt, error);
    std::string response = ReadResponse(rig_->client);
    EXPECT_NE(response.find(expected), std::string::npos)
        << expected << " / " << response;
  }
  EXPECT_TRUE(rig_->radio->Available());
}

TEST_F(MbimSmsTest, InvalidPduIsRejectedLocally) {
  Start();
  SendCommand(rig_->client, "AT+CMGS=2\r");
  ReadAvailable(rig_->client);
  SendCommand(rig_->client, std::string("ZZ") + "\032");
  std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CMS ERROR: 304"), std::string::npos) << response;
  EXPECT_EQ(fake_->SmsCallCount(), 2u);
}

TEST_F(MbimSmsTest, ServiceCenterAddressUsesSmsConfiguration) {
  Start();
  SendCommand(rig_->client, "AT+CSCA=\"+33612345678\",145\r");
  ASSERT_TRUE(fake_->WaitSmsCalls(3));
  auto set = fake_->SmsCall(2);
  EXPECT_EQ(set.op, SmsOp::kConfiguration);
  EXPECT_TRUE(set.set_configuration);
  EXPECT_EQ(set.sc_address, "+33612345678");
  SmsResult done;
  done.op = SmsOp::kConfiguration;
  fake_->FinishSms(2, done);
  EXPECT_NE(ReadResponse(rig_->client).find("OK"), std::string::npos);

  // The address the modem accepted, without a request.
  std::string response = Command("AT+CSCA?");
  EXPECT_NE(response.find("+CSCA: \"+33612345678\",145"), std::string::npos)
      << response;
  EXPECT_EQ(fake_->SmsCallCount(), 3u);
}

TEST_F(MbimSmsTest, ServiceCenterAddressReadAtStartup) {
  fake_ = std::make_shared<FakeControl>();
  rig_ = StartRig(kTmpDir, fake_, RadioState{true, true},
                  SampleRegistration(), SamplePacketService());
  // AT+CSCA? before the modem answered: the last value Android set (none).
  std::string response = Command("AT+CSCA?");
  EXPECT_NE(response.find("+CSCA: ,129"), std::string::npos) << response;
  ASSERT_TRUE(fake_->WaitSmsCalls(1));
  SmsResult configuration;
  configuration.op = SmsOp::kConfiguration;
  configuration.sc_address = "+33609001390";
  fake_->FinishSms(0, configuration);
  ASSERT_TRUE(fake_->WaitSmsCalls(2));
  EXPECT_TRUE(WaitFor([&] {
    return Command("AT+CSCA?").find("+CSCA: \"+33609001390\",145") !=
           std::string::npos;
  }));
  // One query, the start-up one: the reads were answered from it.
  std::lock_guard lock(fake_->mutex);
  size_t queries = 0;
  for (const auto& call : fake_->sms_calls) {
    queries += call.op == SmsOp::kConfiguration;
  }
  EXPECT_EQ(queries, 1u);
}

TEST_F(MbimSmsTest, ServiceCenterAddressReadNeverWaitsForTheSmsLane) {
  Start();
  const size_t send = SubmitSms();  // held: the SMS lane is busy
  const auto sent = std::chrono::steady_clock::now();
  std::string response = Command("AT+CSCA?");
  EXPECT_NE(response.find("+CSCA: "), std::string::npos) << response;
  EXPECT_LT(std::chrono::steady_clock::now() - sent,
            std::chrono::milliseconds(500));
  (void)send;
}

TEST_F(MbimSmsTest, HeldServiceCenterAddressSetAnswersOkAtDeadline) {
  Start();
  const size_t send = SubmitSms();  // the set queues behind it
  const auto sent = std::chrono::steady_clock::now();
  SendCommand(rig_->client, "AT+CSCA=\"+33612345678\",145\r");
  std::string response =
      ReadFinalAnswer(rig_->client, std::chrono::milliseconds(3000));
  const auto elapsed = std::chrono::steady_clock::now() - sent;
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
  EXPECT_GE(elapsed, std::chrono::milliseconds(1800));
  EXPECT_LT(elapsed, kHalBudget);

  // Until the modem accepts it, AT+CSCA? reports what it holds.
  response = Command("AT+CSCA?");
  EXPECT_EQ(response.find("33612345678"), std::string::npos) << response;
  SmsResult sent_sms;
  sent_sms.op = SmsOp::kSend;
  sent_sms.message_reference = 7;
  fake_->FinishSms(send, sent_sms);
  EXPECT_NE(ReadResponse(rig_->client).find("+CMGS: 7"), std::string::npos);
  ASSERT_TRUE(fake_->WaitSmsCalls(send + 2));
  SmsResult done;
  done.op = SmsOp::kConfiguration;
  fake_->FinishSms(send + 1, done);
  EXPECT_TRUE(WaitFor([&] {
    return Command("AT+CSCA?").find("+CSCA: \"+33612345678\",145") !=
           std::string::npos;
  }));
}

TEST_F(MbimSmsTest, RefusedServiceCenterAddressSetAnswersOk) {
  Start();
  SendCommand(rig_->client, "AT+CSCA=\"+33612345678\",145\r");
  ASSERT_TRUE(fake_->WaitSmsCalls(3));
  fake_->FinishSms(2, std::nullopt,
                   TransportError::Rejected(MbimBackend::StatusFailure, "no"));
  std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("OK\r"), std::string::npos) << response;
  EXPECT_EQ(response.find("ERROR"), std::string::npos) << response;
  response = Command("AT+CSCA?");
  EXPECT_EQ(response.find("33612345678"), std::string::npos) << response;
}

TEST_F(MbimSmsTest, UnavailableModemFailsSend) {
  Start();
  fake_->Disconnect("device removed");
  ASSERT_TRUE(WaitFor([&] { return !rig_->radio->Available(); }));
  ReadAvailable(rig_->client);
  SendCommand(rig_->client, "AT+CMGS=36\r");
  ReadAvailable(rig_->client);
  SendCommand(rig_->client, kSubmitHex + "\032");
  std::string response = ReadResponse(rig_->client);
  EXPECT_NE(response.find("+CMS ERROR: 331"), std::string::npos) << response;
}

}  // namespace
}  // namespace cuttlefish
