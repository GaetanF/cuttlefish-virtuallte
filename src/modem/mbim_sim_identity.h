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

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"

namespace cuttlefish {

// The SIM identity as reported by the MBIM modem. Only what the modem told us
// is stored: an empty or absent field means "unknown", never a placeholder.
struct MbimSimIdentity {
  uint64_t generation = 0;
  std::optional<int> ready_state;  // MbimBackend::SubscriberReadyState
  std::string imsi, iccid;
  // The numbers EF_MSISDN can hold (StoredMsisdns), in the modem's order.
  std::vector<std::string> msisdns;
  // From HOME_PROVIDER, kept only when MncLength() holds; empty: unknown.
  std::string hplmn;
  std::optional<MbimBackend::PinResult> pin;  // last PIN query
};

enum class MbimSimStatus { kReady, kPin, kPuk, kError, kAbsent };

MbimSimStatus MbimSimStatusOf(const MbimSimIdentity& id);

// The complete AT answer line to AT+CPIN?.
std::string CpinResponse(MbimSimStatus status);

// Length of the MNC (2 or 3) when the HPLMN is a 5 or 6 digit prefix of an
// IMSI of at most 15 digits that has at least one MSIN digit after it;
// nullopt otherwise.
std::optional<int> MncLength(std::string_view imsi, std::string_view hplmn);

// The numbers of |numbers| that an EF_MSISDN record can hold (up to 20
// digits, '*' or '#', with an optional leading '+'), in their order. They
// are the records of EF_MSISDN and the lines of +CNUM.
std::vector<std::string> StoredMsisdns(const std::vector<std::string>& numbers);

// The complete answer to AT+CNUM (TS 27.007 §7.1): one "+CNUM: ,<number>,
// <type>" line per stored number, then OK; OK alone without a number. A SIM
// that is not ready gives the error of its state.
std::vector<std::string> CnumAnswer(const MbimSimIdentity& id);

struct CrsmRequest {
  int command, file_id, p1, p2, p3;
  std::string path;
};

// A request on a file the identity rebuilds: EF_ICCID, EF_IMSI, EF_AD or
// EF_MSISDN.
bool ReadsIdentityFile(const CrsmRequest& r);

// READ BINARY (176) or GET RESPONSE (192) of EF_AD: the requests whose answer
// depends on the HPLMN.
bool ReadsAdFile(const CrsmRequest& r);

// The complete "+CRSM: ..." line for a request on a rebuilt identity file
// (EF_ICCID, EF_IMSI, EF_AD, EF_MSISDN); "not found" for everything else.
// A ready SIM without a stored number has an EF_MSISDN of one unfilled
// record. While the SIM is locked, EF_IMSI and EF_MSISDN cannot be read
// (security status not satisfied), as on a USIM before PIN1.
std::string AnswerIdentityCrsm(const MbimSimIdentity& id, const CrsmRequest& r);

}  // namespace cuttlefish
