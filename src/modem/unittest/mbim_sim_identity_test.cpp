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

#include "cuttlefish/host/commands/modem_simulator/mbim_sim_identity.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"

namespace cuttlefish {
namespace {

using Ready = MbimBackend::SubscriberReadyState;

constexpr char kImsi[] = "208901234567890";
constexpr char kIccid[] = "8933012345678901234";

MbimSimIdentity Identity() {
  MbimSimIdentity id;
  id.imsi = kImsi;
  id.iccid = kIccid;
  id.hplmn = "20890";
  id.msisdns = {"+33612345678"};
  id.ready_state = Ready::ReadyStateInitialized;
  return id;
}

std::string Crsm(const MbimSimIdentity& id, int command, int file_id, int p1,
                 int p2, int p3) {
  return AnswerIdentityCrsm(id, {command, file_id, p1, p2, p3, ""});
}

TEST(MncLength, TwoAndThreeDigits) {
  EXPECT_EQ(MncLength("208901234567890", "20890"), 2);
  EXPECT_EQ(MncLength("311480123456789", "311480"), 3);
}

TEST(MncLength, HplmnNotPrefixOfImsiIsUnknown) {
  EXPECT_EQ(MncLength("208901234567890", "20892"), std::nullopt);
}

TEST(MncLength, EmptyOrShortOrMalformedHplmnIsUnknown) {
  EXPECT_EQ(MncLength("208901234567890", ""), std::nullopt);
  EXPECT_EQ(MncLength("208901234567890", "2089"), std::nullopt);
  EXPECT_EQ(MncLength("208901234567890", "2089012"), std::nullopt);
  EXPECT_EQ(MncLength("208901234567890", "2089a"), std::nullopt);
}

// The ProviderId must leave at least one MSIN digit of a valid IMSI.
TEST(MncLength, ImsiWithoutMsinOrMalformedIsUnknown) {
  EXPECT_EQ(MncLength("20890", "20890"), std::nullopt);
  EXPECT_EQ(MncLength("310410", "310410"), std::nullopt);
  EXPECT_EQ(MncLength("2089012345678901", "20890"), std::nullopt);
  EXPECT_EQ(MncLength("20890123456789A", "20890"), std::nullopt);
  EXPECT_EQ(MncLength("", "20890"), std::nullopt);
  EXPECT_EQ(MncLength("208901", "20890"), 2);
}

TEST(EfAd, MncLengthFromCoherentHplmnOnly) {
  MbimSimIdentity id = Identity();
  id.imsi = "310410123456789";
  id.hplmn = "310410";
  EXPECT_EQ(Crsm(id, 176, 0x6FAD, 0, 0, 4), "+CRSM: 144,0,00000003");
  id.imsi = "208901234567890";
  id.hplmn = "20890";
  EXPECT_EQ(Crsm(id, 176, 0x6FAD, 0, 0, 4), "+CRSM: 144,0,00000002");
  id.hplmn = "20892";
  EXPECT_EQ(Crsm(id, 176, 0x6FAD, 0, 0, 4), "+CRSM: 106,130");
  EXPECT_EQ(Crsm(id, 192, 0x6FAD, 0, 0, 15), "+CRSM: 106,130");
}

TEST(Status, OneCasePerReadyState) {
  MbimSimIdentity id = Identity();
  auto status = [&](std::optional<int> state) {
    id.ready_state = state;
    return MbimSimStatusOf(id);
  };
  EXPECT_EQ(status(Ready::ReadyStateInitialized), MbimSimStatus::kReady);
  EXPECT_EQ(status(Ready::ReadyStateNotActivated), MbimSimStatus::kReady);
  EXPECT_EQ(status(Ready::ReadyStateNotInitialized), MbimSimStatus::kError);
  EXPECT_EQ(status(Ready::ReadyStateBadSim), MbimSimStatus::kError);
  EXPECT_EQ(status(Ready::ReadyStateFailure), MbimSimStatus::kError);
  EXPECT_EQ(status(Ready::ReadyStateSimNotInserted), MbimSimStatus::kAbsent);
  EXPECT_EQ(status(Ready::ReadyStateNoEsimProfile), MbimSimStatus::kAbsent);
  EXPECT_EQ(status(std::nullopt), MbimSimStatus::kAbsent);
}

TEST(Status, DeviceLockedFollowsPinType) {
  MbimSimIdentity id = Identity();
  id.ready_state = Ready::ReadyStateDeviceLocked;
  EXPECT_EQ(MbimSimStatusOf(id), MbimSimStatus::kError);  // no PIN result
  MbimBackend::PinResult pin;
  pin.pin_type = MbimBackend::PinTypePin1;
  id.pin = pin;
  EXPECT_EQ(MbimSimStatusOf(id), MbimSimStatus::kPin);
  id.pin->pin_type = MbimBackend::PinTypePuk1;
  EXPECT_EQ(MbimSimStatusOf(id), MbimSimStatus::kPuk);
  id.pin->pin_type = MbimBackend::PinTypePin2;
  EXPECT_EQ(MbimSimStatusOf(id), MbimSimStatus::kError);
}

TEST(Status, WithoutIccidEverythingButAbsentBecomesAbsent) {
  MbimSimIdentity id = Identity();
  id.iccid.clear();
  id.ready_state = Ready::ReadyStateBadSim;
  EXPECT_EQ(MbimSimStatusOf(id), MbimSimStatus::kAbsent);
  id.ready_state = Ready::ReadyStateInitialized;
  EXPECT_EQ(MbimSimStatusOf(id), MbimSimStatus::kAbsent);
}

TEST(Cpin, Strings) {
  EXPECT_EQ(CpinResponse(MbimSimStatus::kReady), "+CPIN: READY");
  EXPECT_EQ(CpinResponse(MbimSimStatus::kPin), "+CPIN: SIM PIN");
  EXPECT_EQ(CpinResponse(MbimSimStatus::kPuk), "+CPIN: SIM PUK");
  EXPECT_EQ(CpinResponse(MbimSimStatus::kError), "+CME ERROR: 14");
  EXPECT_EQ(CpinResponse(MbimSimStatus::kAbsent), "+CME ERROR: 10");
}

TEST(Crsm, IccidReadBinary) {
  EXPECT_EQ(Crsm(Identity(), 176, 0x2FE2, 0, 0, 10),
            "+CRSM: 144,0,983310325476981032F4");
}

TEST(Crsm, IccidGetResponse) {
  EXPECT_EQ(Crsm(Identity(), 192, 0x2FE2, 0, 0, 15),
            "+CRSM: 144,0,62178202412183022FE28A01058B032F06038002000A880110");
}

TEST(Crsm, ImsiReadBinary) {
  EXPECT_EQ(Crsm(Identity(), 176, 0x6F07, 0, 0, 9),
            "+CRSM: 144,0,082980092143658709");
}

TEST(Crsm, ImsiGetResponseDeclaresNineBytes) {
  EXPECT_EQ(Crsm(Identity(), 192, 0x6F07, 0, 0, 15),
            "+CRSM: 144,0,62178202412183026F078A01058B036F06018002000988"
            "0138");
}

TEST(Crsm, AdFollowsMncLength) {
  EXPECT_EQ(Crsm(Identity(), 176, 0x6FAD, 0, 0, 4), "+CRSM: 144,0,00000002");
  MbimSimIdentity id = Identity();
  id.imsi = "311480123456789";
  id.hplmn = "311480";
  EXPECT_EQ(Crsm(id, 176, 0x6FAD, 0, 0, 4), "+CRSM: 144,0,00000003");
  id.hplmn.clear();
  EXPECT_EQ(Crsm(id, 176, 0x6FAD, 0, 0, 4), "+CRSM: 106,130");
  id.hplmn = "20890";
  EXPECT_EQ(Crsm(id, 176, 0x6FAD, 0, 0, 4), "+CRSM: 106,130");
}

TEST(Crsm, MsisdnRecord) {
  const std::string expected =
      "+CRSM: 144,0," + std::string(28, 'F') + "07913316325476F8FFFFFFFFFFFF";
  EXPECT_EQ(Crsm(Identity(), 178, 0x6F40, 1, 4, 28), expected);
}

TEST(Crsm, MsisdnWithoutPlusUsesNationalTon) {
  MbimSimIdentity id = Identity();
  id.msisdns = {"0612345678"};
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 1, 4, 28),
            "+CRSM: 144,0," + std::string(28, 'F') + "0681602143658" + "7" +
                std::string(14, 'F'));
}

TEST(Crsm, MsisdnGetResponseCountsRecords) {
  MbimSimIdentity id = Identity();
  EXPECT_EQ(Crsm(id, 192, 0x6F40, 0, 0, 15),
            "+CRSM: 144,0,621982054221001C0183026F408A01058B036F06058002"
            "001C8800");
  id.msisdns.push_back("+33698765432");
  EXPECT_EQ(Crsm(id, 192, 0x6F40, 0, 0, 15),
            "+CRSM: 144,0,621982054221001C0283026F408A01058B036F06058002"
            "00388800");
}

TEST(Crsm, MsisdnMissingRecord) {
  MbimSimIdentity id = Identity();
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 2, 4, 28), "+CRSM: 106,131");
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 0, 4, 28), "+CRSM: 106,131");
}

// TS 31.102 §4.2.26: a USIM whose EF_MSISDN is not filled has the file, with
// records filled with 'FF'. Android reads record 1 and finds no number.
TEST(Crsm, MsisdnWithoutNumberIsOneUnfilledRecord) {
  MbimSimIdentity id = Identity();
  for (const auto& numbers : std::vector<std::vector<std::string>>{
           {}, {""}, {"06 12"}, {"+"}, {"061234567890123456789"}}) {
    id.msisdns = numbers;
    EXPECT_EQ(Crsm(id, 192, 0x6F40, 0, 0, 15),
              "+CRSM: 144,0,621982054221001C0183026F408A01058B036F06058002"
              "001C8800");
    EXPECT_EQ(Crsm(id, 178, 0x6F40, 1, 4, 28),
              "+CRSM: 144,0," + std::string(56, 'F'));
    EXPECT_EQ(Crsm(id, 178, 0x6F40, 2, 4, 28), "+CRSM: 106,131");
    EXPECT_EQ(Crsm(id, 220, 0x6F40, 1, 4, 28), "+CRSM: 105,130");
  }
}

// TS 24.008 §10.5.4.7 BCD: '*' is A, '#' is B; +CNUM shows them as given.
TEST(Crsm, MsisdnWithStarAndHash) {
  MbimSimIdentity id = Identity();
  id.msisdns = {"*31#"};
  EXPECT_EQ(StoredMsisdns(id.msisdns), std::vector<std::string>{"*31#"});
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 1, 4, 28),
            "+CRSM: 144,0," + std::string(28, 'F') + "03813AB1" +
                std::string(20, 'F'));
  EXPECT_EQ(CnumAnswer(id),
            (std::vector<std::string>{"+CNUM: ,\"*31#\",129", "OK"}));
}

// Only a SIM the modem reports ready, as +CPIN? does, has a readable
// EF_MSISDN.
TEST(Crsm, MsisdnOfSimNotReadyIsNotFound) {
  MbimSimIdentity id = Identity();
  id.msisdns.clear();
  for (int state :
       {Ready::ReadyStateNotInitialized, Ready::ReadyStateBadSim,
        Ready::ReadyStateFailure, Ready::ReadyStateSimNotInserted}) {
    id.ready_state = state;
    EXPECT_EQ(Crsm(id, 178, 0x6F40, 1, 4, 28), "+CRSM: 106,130");
    EXPECT_EQ(Crsm(id, 192, 0x6F40, 0, 0, 15), "+CRSM: 106,130");
  }
  // Initialized without an ICCID: +CPIN? and +CNUM say CME 10.
  id.ready_state = Ready::ReadyStateInitialized;
  id.iccid.clear();
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 1, 4, 28), "+CRSM: 106,130");
  EXPECT_EQ(CnumAnswer(id), std::vector<std::string>{"+CME ERROR: 10"});
}

// Records follow the order of the modem's numbers; a number that cannot be
// stored is skipped, so record 1 is the first number that can.
TEST(Crsm, MsisdnRecordsInModemOrder) {
  MbimSimIdentity id = Identity();
  id.msisdns = {"06 12", "0612345678", "+33698765432"};
  EXPECT_EQ(StoredMsisdns(id.msisdns),
            (std::vector<std::string>{"0612345678", "+33698765432"}));
  EXPECT_EQ(Crsm(id, 192, 0x6F40, 0, 0, 15),
            "+CRSM: 144,0,621982054221001C0283026F408A01058B036F06058002"
            "00388800");
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 1, 4, 28),
            "+CRSM: 144,0," + std::string(28, 'F') + "0681602143658" + "7" +
                std::string(14, 'F'));
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 2, 4, 28),
            "+CRSM: 144,0," + std::string(28, 'F') + "07913396785634F2" +
                std::string(12, 'F'));
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 3, 4, 28), "+CRSM: 106,131");
}

// TS 27.007 §7.1: one line per number, in the order of the records; none:
// OK alone.
TEST(Cnum, ListsTheStoredNumbers) {
  MbimSimIdentity id = Identity();
  id.msisdns = {"06 12", "0612345678", "+33698765432"};
  EXPECT_EQ(CnumAnswer(id),
            (std::vector<std::string>{"+CNUM: ,\"0612345678\",129",
                                      "+CNUM: ,\"+33698765432\",145", "OK"}));
  id.msisdns.clear();
  EXPECT_EQ(CnumAnswer(id), std::vector<std::string>{"OK"});
  id.msisdns = {"06-12"};
  EXPECT_EQ(CnumAnswer(id), std::vector<std::string>{"OK"});
}

TEST(Cnum, ErrorOfTheSimState) {
  MbimSimIdentity id = Identity();
  id.ready_state = Ready::ReadyStateSimNotInserted;
  EXPECT_EQ(CnumAnswer(id), std::vector<std::string>{"+CME ERROR: 10"});
  id.ready_state = Ready::ReadyStateBadSim;
  EXPECT_EQ(CnumAnswer(id), std::vector<std::string>{"+CME ERROR: 14"});
  id.ready_state = Ready::ReadyStateDeviceLocked;
  EXPECT_EQ(CnumAnswer(id), std::vector<std::string>{"+CME ERROR: 14"});
  MbimBackend::PinResult pin;
  pin.pin_type = MbimBackend::PinTypePin1;
  id.pin = pin;
  EXPECT_EQ(CnumAnswer(id), std::vector<std::string>{"+CME ERROR: 11"});
  id.pin->pin_type = MbimBackend::PinTypePuk1;
  EXPECT_EQ(CnumAnswer(id), std::vector<std::string>{"+CME ERROR: 12"});
}

// TS 31.102 access conditions: EF_IMSI and EF_MSISDN are read under PIN1,
// EF_ICCID (TS 102 221 §13.2) and EF_AD (§4.2.18) always. Selecting a file
// (GET RESPONSE) needs no PIN.
TEST(Crsm, LockedSimHidesImsiAndMsisdnOnly) {
  MbimSimIdentity id = Identity();
  id.ready_state = Ready::ReadyStateDeviceLocked;
  EXPECT_EQ(Crsm(id, 176, 0x6F07, 0, 0, 9), "+CRSM: 105,130");
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 1, 4, 28), "+CRSM: 105,130");
  EXPECT_EQ(Crsm(id, 176, 0x2FE2, 0, 0, 10),
            "+CRSM: 144,0,983310325476981032F4");
  EXPECT_EQ(Crsm(id, 176, 0x6FAD, 0, 0, 4), "+CRSM: 144,0,00000002");
  EXPECT_EQ(Crsm(id, 192, 0x6F40, 0, 0, 15),
            "+CRSM: 144,0,621982054221001C0183026F408A01058B036F06058002"
            "001C8800");
  // MBIM reports no IMSI while the SIM is locked: the file is still there.
  id.imsi.clear();
  id.msisdns.clear();
  EXPECT_EQ(Crsm(id, 192, 0x6F07, 0, 0, 15),
            "+CRSM: 144,0,62178202412183026F078A01058B036F06018002000988"
            "0138");
  EXPECT_EQ(Crsm(id, 176, 0x6F07, 0, 0, 9), "+CRSM: 105,130");
  EXPECT_EQ(Crsm(id, 192, 0x6F40, 0, 0, 15),
            "+CRSM: 144,0,621982054221001C0183026F408A01058B036F06058002"
            "001C8800");
  EXPECT_EQ(Crsm(id, 178, 0x6F40, 1, 4, 28), "+CRSM: 105,130");
}

// TS 102 221 §13.2: an ICCID shorter than 20 digits is padded with 'F'. A
// modem may report that padding in the string.
TEST(Crsm, IccidPadding) {
  MbimSimIdentity id = Identity();
  for (const char* iccid : {"8933012345678901234", "8933012345678901234F",
                            "8933012345678901234f"}) {
    id.iccid = iccid;
    EXPECT_EQ(Crsm(id, 176, 0x2FE2, 0, 0, 10),
              "+CRSM: 144,0,983310325476981032F4")
        << iccid;
  }
  id.iccid = "89330123456789012345";
  EXPECT_EQ(Crsm(id, 176, 0x2FE2, 0, 0, 10),
            "+CRSM: 144,0,98331032547698103254");
  id.iccid = "893301234567890123FF";
  EXPECT_EQ(Crsm(id, 176, 0x2FE2, 0, 0, 10),
            "+CRSM: 144,0,983310325476981032FF");
  for (const char* bad : {"8933F12345678901234", "F", "893301234567890123456",
                          "8933012345678901234A"}) {
    id.iccid = bad;
    EXPECT_EQ(Crsm(id, 176, 0x2FE2, 0, 0, 10), "+CRSM: 106,130") << bad;
  }
}

TEST(Crsm, UnknownValuesAreNotFound) {
  MbimSimIdentity id = Identity();
  id.iccid.clear();
  id.imsi.clear();
  EXPECT_EQ(Crsm(id, 176, 0x2FE2, 0, 0, 10), "+CRSM: 106,130");
  EXPECT_EQ(Crsm(id, 192, 0x2FE2, 0, 0, 15), "+CRSM: 106,130");
  EXPECT_EQ(Crsm(id, 176, 0x6F07, 0, 0, 9), "+CRSM: 106,130");
}

TEST(Crsm, OtherFilesAreNotFound) {
  for (int file : {0x2F00, 0x6F46, 0x6F3B}) {
    EXPECT_EQ(Crsm(Identity(), 176, file, 0, 0, 10), "+CRSM: 106,130");
    EXPECT_EQ(Crsm(Identity(), 192, file, 0, 0, 15), "+CRSM: 106,130");
  }
}

TEST(Crsm, UpdateIsRefused) {
  EXPECT_EQ(Crsm(Identity(), 214, 0x2FE2, 0, 0, 10), "+CRSM: 105,130");
  EXPECT_EQ(Crsm(Identity(), 220, 0x6F40, 1, 4, 28), "+CRSM: 105,130");
  EXPECT_EQ(Crsm(Identity(), 214, 0x6F46, 0, 0, 10), "+CRSM: 106,130");
  EXPECT_EQ(Crsm(Identity(), 220, 0x6F3B, 1, 4, 10), "+CRSM: 106,130");
}

TEST(Crsm, ReadIsTruncatedToP3AndOffset) {
  EXPECT_EQ(Crsm(Identity(), 176, 0x2FE2, 0, 0, 4), "+CRSM: 144,0,98331032");
  EXPECT_EQ(Crsm(Identity(), 176, 0x2FE2, 0, 2, 2), "+CRSM: 144,0,1032");
  EXPECT_EQ(Crsm(Identity(), 178, 0x6F40, 1, 4, 3), "+CRSM: 144,0,FFFFFF");
}

}  // namespace
}  // namespace cuttlefish
