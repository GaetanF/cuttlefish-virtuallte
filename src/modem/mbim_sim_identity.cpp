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

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cuttlefish {
namespace {

constexpr int kReadBinary = 176;
constexpr int kReadRecord = 178;
constexpr int kGetResponse = 192;
constexpr int kUpdateBinary = 214;
constexpr int kUpdateRecord = 220;

constexpr int kEfIccid = 0x2FE2;
constexpr int kEfImsi = 0x6F07;
constexpr int kEfAd = 0x6FAD;
constexpr int kEfMsisdn = 0x6F40;

constexpr size_t kIccidSize = 10;
constexpr size_t kImsiSize = 9;
constexpr size_t kMsisdnRecordSize = 28;
constexpr size_t kMsisdnAlphaSize = kMsisdnRecordSize - 14;
constexpr size_t kMsisdnBcdSize = 10;

constexpr char kNotFound[] = "+CRSM: 106,130";
constexpr char kRecordNotFound[] = "+CRSM: 106,131";
constexpr char kWrongParameters[] = "+CRSM: 107,0";
constexpr char kSecurityStatus[] = "+CRSM: 105,130";

using Bytes = std::vector<uint8_t>;

bool AllDigits(std::string_view s) {
  return std::all_of(s.begin(), s.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; });
}

// Swapped-nibble BCD of `digits`, padded with 0xF up to `size` bytes.
std::optional<Bytes> SwappedBcd(std::string_view digits, size_t size) {
  if (!AllDigits(digits) || digits.size() > size * 2) {
    return std::nullopt;
  }
  Bytes out(size, 0xFF);
  for (size_t i = 0; i < digits.size(); ++i) {
    const uint8_t d = static_cast<uint8_t>(digits[i] - '0');
    uint8_t& b = out[i / 2];
    b = (i % 2 == 0) ? static_cast<uint8_t>(0xF0 | d)
                     : static_cast<uint8_t>((b & 0x0F) | (d << 4));
  }
  return out;
}

std::string Hex(const Bytes& bytes) {
  static constexpr char kDigits[] = "0123456789ABCDEF";
  std::string out;
  for (uint8_t b : bytes) {
    out.push_back(kDigits[b >> 4]);
    out.push_back(kDigits[b & 0xF]);
  }
  return out;
}

Bytes FromHex(std::string_view hex) {
  auto nibble = [](char c) {
    return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'A' + 10);
  };
  Bytes out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    out.push_back(
        static_cast<uint8_t>(nibble(hex[i]) << 4 | nibble(hex[i + 1])));
  }
  return out;
}

// TS 102 221 §13.2: up to 20 digits, padded with 'F'. The modem may report
// that padding at the end of the string; it is put back by SwappedBcd.
std::optional<Bytes> IccidFile(const MbimSimIdentity& id) {
  std::string_view digits = id.iccid;
  while (!digits.empty() && (digits.back() == 'F' || digits.back() == 'f')) {
    digits.remove_suffix(1);
  }
  if (digits.empty()) {
    return std::nullopt;
  }
  return SwappedBcd(digits, kIccidSize);
}

// TS 31.102 §4.2.2: length, then parity nibble (9 odd, 1 even) | first digit,
// then swapped digits.
std::optional<Bytes> ImsiFile(const MbimSimIdentity& id) {
  const std::string& imsi = id.imsi;
  if (imsi.empty() || !AllDigits(imsi) || imsi.size() > 15) {
    return std::nullopt;
  }
  const uint8_t parity = imsi.size() % 2 == 1 ? 0x9 : 0x1;
  std::string nibbles;
  nibbles.push_back(static_cast<char>('0' + parity));
  nibbles += imsi;
  // The first nibble pair is (first digit << 4 | parity): swapped BCD of the
  // sequence parity, d1, d2, ...
  std::optional<Bytes> bcd = SwappedBcd(nibbles, kImsiSize - 1);
  if (!bcd) {
    return std::nullopt;
  }
  Bytes out;
  out.push_back(static_cast<uint8_t>((imsi.size() + 2) / 2));
  out.insert(out.end(), bcd->begin(), bcd->end());
  return out;
}

std::optional<Bytes> AdFile(const MbimSimIdentity& id) {
  std::optional<int> mnc = MncLength(id.imsi, id.hplmn);
  if (!mnc) {
    return std::nullopt;
  }
  return Bytes{0x00, 0x00, 0x00, static_cast<uint8_t>(*mnc)};
}

// Swapped-nibble BCD of a dialling number (TS 24.008 §10.5.4.7, as in
// TS 31.102 §4.2.26): digits, '*' as A, '#' as B, padded with 0xF.
std::optional<Bytes> DiallingBcd(std::string_view number, size_t size) {
  if (number.size() > size * 2) {
    return std::nullopt;
  }
  Bytes out(size, 0xFF);
  for (size_t i = 0; i < number.size(); ++i) {
    uint8_t d;
    if (number[i] >= '0' && number[i] <= '9') {
      d = static_cast<uint8_t>(number[i] - '0');
    } else if (number[i] == '*') {
      d = 0xA;
    } else if (number[i] == '#') {
      d = 0xB;
    } else {
      return std::nullopt;
    }
    uint8_t& b = out[i / 2];
    b = (i % 2 == 0) ? static_cast<uint8_t>(0xF0 | d)
                     : static_cast<uint8_t>((b & 0x0F) | (d << 4));
  }
  return out;
}

std::optional<Bytes> MsisdnRecord(std::string_view number) {
  const bool international = !number.empty() && number.front() == '+';
  if (international) {
    number.remove_prefix(1);
  }
  if (number.empty()) {
    return std::nullopt;
  }
  std::optional<Bytes> bcd = DiallingBcd(number, kMsisdnBcdSize);
  if (!bcd) {
    return std::nullopt;
  }
  Bytes record(kMsisdnAlphaSize, 0xFF);
  record.push_back(static_cast<uint8_t>(1 + (number.size() + 1) / 2));
  record.push_back(international ? 0x91 : 0x81);
  record.insert(record.end(), bcd->begin(), bcd->end());
  record.push_back(0xFF);  // CCP
  record.push_back(0xFF);  // EXT
  return record;
}

std::vector<Bytes> MsisdnRecords(const MbimSimIdentity& id) {
  std::vector<Bytes> records;
  for (const std::string& number : StoredMsisdns(id.msisdns)) {
    records.push_back(*MsisdnRecord(number));
  }
  return records;
}

// The state +CPIN? answers READY for.
bool Ready(const MbimSimIdentity& id) {
  return MbimSimStatusOf(id) == MbimSimStatus::kReady;
}

bool Locked(const MbimSimIdentity& id) {
  return id.ready_state &&
         *id.ready_state == MbimBackend::ReadyStateDeviceLocked;
}

std::string Answer(const Bytes& data, size_t offset, size_t length) {
  if (offset >= data.size()) {
    return kWrongParameters;
  }
  length = std::min(length, data.size() - offset);
  return "+CRSM: 144,0," +
         Hex(Bytes(data.begin() + offset, data.begin() + offset + length));
}

std::string Fcp(std::string_view hex) {
  return "+CRSM: 144,0," + std::string(hex);
}

std::string AnswerTransparent(const std::optional<Bytes>& file,
                              std::string_view fcp, const CrsmRequest& r) {
  if (!file) {
    return kNotFound;
  }
  switch (r.command) {
    case kGetResponse:
      return Fcp(fcp);
    case kReadBinary:
      if (r.p1 & 0x80) {
        return kWrongParameters;  // SFI addressing is not supported
      }
      return Answer(*file, static_cast<size_t>(r.p1) << 8 | r.p2,
                    r.p3 == 0 ? 256 : static_cast<size_t>(r.p3));
    default:
      return kNotFound;
  }
}

// A transparent EF read under PIN1 while the SIM is locked: its FCP, but not
// its content.
std::string AnswerLocked(std::string_view fcp, const CrsmRequest& r) {
  switch (r.command) {
    case kGetResponse:
      return Fcp(fcp);
    case kReadBinary:
      return kSecurityStatus;
    default:
      return kNotFound;
  }
}

std::string AnswerMsisdn(const MbimSimIdentity& id, const CrsmRequest& r) {
  const bool locked = Locked(id);
  if (!Ready(id) && !locked) {
    return kNotFound;
  }
  std::vector<Bytes> records = MsisdnRecords(id);
  if (records.empty()) {
    // TS 31.102 §4.2.26: the file of a USIM without a number, one record
    // filled with 'FF'. Android reads an empty number from it.
    records.push_back(Bytes(kMsisdnRecordSize, 0xFF));
  }
  switch (r.command) {
    case kGetResponse: {
      // Template of EF_MSISDN in iccprofile_for_sim0.xml; the record count
      // (tag 82) and the file size (tag 80) follow the records.
      Bytes fcp =
          FromHex("621982054221001C0283026F408A01058B036F0605800200388800");
      const size_t size = records.size() * kMsisdnRecordSize;
      fcp[8] = static_cast<uint8_t>(records.size());
      fcp[23] = static_cast<uint8_t>(size >> 8);
      fcp[24] = static_cast<uint8_t>(size);
      return Fcp(Hex(fcp));
    }
    case kReadRecord: {
      if (locked) {
        return kSecurityStatus;
      }
      if (r.p2 != 4) {
        return kWrongParameters;  // only absolute addressing
      }
      if (r.p1 < 1 || static_cast<size_t>(r.p1) > records.size()) {
        return kRecordNotFound;
      }
      return Answer(records[r.p1 - 1], 0,
                    r.p3 == 0 ? 256 : static_cast<size_t>(r.p3));
    }
    default:
      return kNotFound;
  }
}

}  // namespace

MbimSimStatus MbimSimStatusOf(const MbimSimIdentity& id) {
  MbimSimStatus status = MbimSimStatus::kAbsent;
  if (id.ready_state) {
    switch (*id.ready_state) {
      case MbimBackend::ReadyStateInitialized:
      case MbimBackend::ReadyStateNotActivated:
        status = MbimSimStatus::kReady;
        break;
      case MbimBackend::ReadyStateDeviceLocked:
        status = MbimSimStatus::kError;
        if (id.pin) {
          if (id.pin->pin_type == MbimBackend::PinTypePin1) {
            status = MbimSimStatus::kPin;
          } else if (id.pin->pin_type == MbimBackend::PinTypePuk1) {
            status = MbimSimStatus::kPuk;
          }
        }
        break;
      case MbimBackend::ReadyStateNotInitialized:
      case MbimBackend::ReadyStateBadSim:
      case MbimBackend::ReadyStateFailure:
        status = MbimSimStatus::kError;
        break;
      default:  // SimNotInserted, NoEsimProfile, anything unknown
        status = MbimSimStatus::kAbsent;
        break;
    }
  }
  if (status != MbimSimStatus::kAbsent && id.iccid.empty()) {
    return MbimSimStatus::kAbsent;
  }
  return status;
}

std::vector<std::string> StoredMsisdns(
    const std::vector<std::string>& numbers) {
  std::vector<std::string> stored;
  for (const std::string& number : numbers) {
    if (MsisdnRecord(number)) {
      stored.push_back(number);
    }
  }
  return stored;
}

std::vector<std::string> CnumAnswer(const MbimSimIdentity& id) {
  switch (MbimSimStatusOf(id)) {
    case MbimSimStatus::kReady:
      break;
    case MbimSimStatus::kPin:
      return {"+CME ERROR: 11"};
    case MbimSimStatus::kPuk:
      return {"+CME ERROR: 12"};
    case MbimSimStatus::kError:
      return {"+CME ERROR: 14"};
    case MbimSimStatus::kAbsent:
      return {"+CME ERROR: 10"};
  }
  std::vector<std::string> lines;
  for (const std::string& number : StoredMsisdns(id.msisdns)) {
    // <type> is the TON/NPI byte of the record: 145 international, 129.
    const bool international = number.front() == '+';
    lines.push_back("+CNUM: ,\"" + number + "\"," +
                    (international ? "145" : "129"));
  }
  lines.push_back("OK");
  return lines;
}

std::string CpinResponse(MbimSimStatus status) {
  switch (status) {
    case MbimSimStatus::kReady:
      return "+CPIN: READY";
    case MbimSimStatus::kPin:
      return "+CPIN: SIM PIN";
    case MbimSimStatus::kPuk:
      return "+CPIN: SIM PUK";
    case MbimSimStatus::kError:
      return "+CME ERROR: 14";
    case MbimSimStatus::kAbsent:
      break;
  }
  return "+CME ERROR: 10";
}

std::optional<int> MncLength(std::string_view imsi, std::string_view hplmn) {
  if ((hplmn.size() != 5 && hplmn.size() != 6) || !AllDigits(hplmn) ||
      !AllDigits(imsi) || imsi.size() > 15 || imsi.size() <= hplmn.size() ||
      imsi.substr(0, hplmn.size()) != hplmn) {
    return std::nullopt;
  }
  return static_cast<int>(hplmn.size()) - 3;
}

bool ReadsIdentityFile(const CrsmRequest& r) {
  return r.file_id == kEfIccid || r.file_id == kEfImsi || r.file_id == kEfAd ||
         r.file_id == kEfMsisdn;
}

bool ReadsAdFile(const CrsmRequest& r) {
  return r.file_id == kEfAd &&
         (r.command == kReadBinary || r.command == kGetResponse);
}

std::string AnswerIdentityCrsm(const MbimSimIdentity& id,
                               const CrsmRequest& r) {
  const bool known_file = r.file_id == kEfIccid || r.file_id == kEfImsi ||
                          r.file_id == kEfAd || r.file_id == kEfMsisdn;
  if (r.command == kUpdateBinary || r.command == kUpdateRecord) {
    return known_file ? kSecurityStatus : kNotFound;
  }
  switch (r.file_id) {
    case kEfIccid:
      // Template of EF_ICCID in iccprofile_for_sim0.xml, file size 10.
      return AnswerTransparent(
          IccidFile(id), "62178202412183022FE28A01058B032F06038002000A880110",
          r);
    case kEfImsi: {
      // Same template as EF_AD, file size 9, SFI 7.
      constexpr std::string_view kImsiFcp =
          "62178202412183026F078A01058B036F060180020009880138";
      if (Locked(id)) {
        return AnswerLocked(kImsiFcp, r);
      }
      return AnswerTransparent(ImsiFile(id), kImsiFcp, r);
    }
    case kEfAd:
      // Template of EF_AD in iccprofile_for_sim0.xml, file size 4.
      return AnswerTransparent(
          AdFile(id), "62178202412183026FAD8A01058B036F060180020004880118", r);
    case kEfMsisdn:
      return AnswerMsisdn(id, r);
    default:
      return kNotFound;
  }
}

}  // namespace cuttlefish
