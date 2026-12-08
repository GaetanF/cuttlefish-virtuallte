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

// Wire encoding of the VirtualLTE voice service, a vendor MBIM service.
// MBIM defines no call control, so this layer is a proposal shared with the
// VirtualLTE project (doc/virtuallte_voice_contract.md). It is deliberately
// isolated: nothing outside this file and the libmbim transport depends on
// the byte layout. All integers are little-endian UINT32; strings are MBIM
// strings (offset/size pair, UTF-16LE, 4-byte aligned), offsets relative to
// the start of the structure that holds the pair.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/mbim_backend.h"

namespace cuttlefish::virtuallte_voice {

// 4c0a7e3d-5b61-4f0e-9d2a-6b8f13c5e9a1
inline constexpr uint8_t kServiceUuid[16] = {
    0x4c, 0x0a, 0x7e, 0x3d, 0x5b, 0x61, 0x4f, 0x0e,
    0x9d, 0x2a, 0x6b, 0x8f, 0x13, 0xc5, 0xe9, 0xa1,
};

inline constexpr uint32_t kContractVersion = 1;

enum Cid : uint32_t {
  kCidCapabilities = 1,  // query
  kCidDial = 2,          // set
  kCidAnswer = 3,        // set
  kCidHangup = 4,        // set
  kCidDtmf = 5,          // set
  kCidCallList = 6,      // query, and indication on every call state change
  kCidMute = 7,          // set: uplink mute of the call audio
};

// Bitmask carried in CAPABILITIES.AudioFormats.
enum AudioFormat : uint32_t {
  kAudioPcmS16le8k = 1 << 0,
  kAudioPcmS16le16k = 1 << 1,
};

// The operations a modem offers, from the CIDs it lists for the voice
// service in DEVICE_SERVICES. Call control needs CAPABILITIES, DIAL, ANSWER,
// HANGUP and CALL_LIST; DTMF and MUTE are optional. A modem may list the
// service and still leave some CIDs out: those operations are rejected
// locally instead of being sent.
struct ListedOperations {
  bool call_control = false;
  bool dtmf = false;
  bool mute = false;
};
ListedOperations OperationsFromCids(const uint32_t* cids, size_t count);

std::vector<uint8_t> EncodeCapabilities(uint32_t audio_formats);
std::optional<uint32_t> DecodeCapabilities(const uint8_t* data, size_t size);

std::vector<uint8_t> EncodeDial(const std::string& number);
std::optional<std::string> DecodeDial(const uint8_t* data, size_t size);

// ANSWER / HANGUP: CallId.
std::vector<uint8_t> EncodeCallId(uint32_t call_id);

// DTMF: CallId, Digit (ASCII), DurationMs.
std::vector<uint8_t> EncodeDtmf(uint32_t call_id, char digit,
                                uint32_t duration_ms);

// CALL_LIST: CallCount, then CallCount OL_PAIRs to CALL_INFO records.
// CALL_INFO: CallId, CallState, Direction (0 MO, 1 MT), EndCause, Number.
std::vector<uint8_t> EncodeCallList(
    const std::vector<MbimBackend::VoiceCall>& calls);
std::optional<std::vector<MbimBackend::VoiceCall>> DecodeCallList(
    const uint8_t* data, size_t size);

// Valid +VTS / DTMF digit.
std::vector<uint8_t> EncodeMute(bool mute);

bool IsDtmfDigit(char digit);

}  // namespace cuttlefish::virtuallte_voice
