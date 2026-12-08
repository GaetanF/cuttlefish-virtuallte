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

#include "cuttlefish/host/commands/modem_simulator/mbim_voice_codec.h"

#include <algorithm>

namespace cuttlefish::virtuallte_voice {
namespace {

constexpr uint32_t kMaxCalls = 16;
constexpr uint32_t kMaxNumberBytes = 2 * 64;  // UTF-16LE

void PutU32(std::vector<uint8_t>& out, size_t at, uint32_t value) {
  out[at] = value & 0xff;
  out[at + 1] = (value >> 8) & 0xff;
  out[at + 2] = (value >> 16) & 0xff;
  out[at + 3] = (value >> 24) & 0xff;
}

void AppendU32(std::vector<uint8_t>& out, uint32_t value) {
  out.resize(out.size() + 4);
  PutU32(out, out.size() - 4, value);
}

std::optional<uint32_t> GetU32(const uint8_t* data, size_t size, size_t at) {
  if (at > size || size - at < 4) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(data[at]) |
         (static_cast<uint32_t>(data[at + 1]) << 8) |
         (static_cast<uint32_t>(data[at + 2]) << 16) |
         (static_cast<uint32_t>(data[at + 3]) << 24);
}

// Appends |text| (ASCII) as UTF-16LE, padded to 4 bytes, and fills the
// offset/size pair at |pair_at|; the offset is relative to |base|.
void AppendString(std::vector<uint8_t>& out, size_t base, size_t pair_at,
                  const std::string& text) {
  const size_t offset = out.size() - base;
  for (char c : text) {
    out.push_back(static_cast<uint8_t>(c));
    out.push_back(0);
  }
  const uint32_t length = static_cast<uint32_t>(2 * text.size());
  while (out.size() % 4) {
    out.push_back(0);
  }
  PutU32(out, pair_at, text.empty() ? 0 : static_cast<uint32_t>(offset));
  PutU32(out, pair_at + 4, length);
}

// Reads an MBIM string whose pair is at |pair_at| and whose offset is
// relative to |base|. Only the ASCII subset is accepted (phone numbers).
std::optional<std::string> ReadString(const uint8_t* data, size_t size,
                                      size_t base, size_t pair_at) {
  auto offset = GetU32(data, size, pair_at);
  auto length = GetU32(data, size, pair_at + 4);
  if (!offset || !length || *length % 2 || *length > kMaxNumberBytes) {
    return std::nullopt;
  }
  if (*length == 0) {
    return std::string();
  }
  const size_t start = base + *offset;
  if (start < base || start > size || size - start < *length) {
    return std::nullopt;
  }
  std::string text;
  for (size_t i = 0; i < *length; i += 2) {
    const uint8_t lo = data[start + i];
    const uint8_t hi = data[start + i + 1];
    if (hi != 0 || lo < 0x20 || lo > 0x7e) {
      return std::nullopt;
    }
    text.push_back(static_cast<char>(lo));
  }
  return text;
}

}  // namespace

bool IsDtmfDigit(char digit) {
  return (digit >= '0' && digit <= '9') || digit == '*' || digit == '#' ||
         (digit >= 'A' && digit <= 'D');
}

std::vector<uint8_t> EncodeCapabilities(uint32_t audio_formats) {
  std::vector<uint8_t> out;
  AppendU32(out, kContractVersion);
  AppendU32(out, audio_formats);
  return out;
}

std::optional<uint32_t> DecodeCapabilities(const uint8_t* data, size_t size) {
  auto version = GetU32(data, size, 0);
  auto formats = GetU32(data, size, 4);
  if (!version || !formats || *version != kContractVersion) {
    return std::nullopt;
  }
  return formats;
}

std::vector<uint8_t> EncodeDial(const std::string& number) {
  std::vector<uint8_t> out(8, 0);
  AppendString(out, 0, 0, number);
  return out;
}

std::optional<std::string> DecodeDial(const uint8_t* data, size_t size) {
  return ReadString(data, size, 0, 0);
}

std::vector<uint8_t> EncodeCallId(uint32_t call_id) {
  std::vector<uint8_t> out;
  AppendU32(out, call_id);
  return out;
}

std::vector<uint8_t> EncodeDtmf(uint32_t call_id, char digit,
                                uint32_t duration_ms) {
  std::vector<uint8_t> out;
  AppendU32(out, call_id);
  AppendU32(out, static_cast<uint8_t>(digit));
  AppendU32(out, duration_ms);
  return out;
}

std::vector<uint8_t> EncodeMute(bool mute) {
  std::vector<uint8_t> out;
  AppendU32(out, mute ? 1 : 0);
  return out;
}

std::vector<uint8_t> EncodeCallList(
    const std::vector<MbimBackend::VoiceCall>& calls) {
  std::vector<uint8_t> out;
  AppendU32(out, static_cast<uint32_t>(calls.size()));
  const size_t pairs_at = out.size();
  out.resize(out.size() + 8 * calls.size());
  for (size_t i = 0; i < calls.size(); ++i) {
    const size_t record = out.size();
    AppendU32(out, calls[i].call_id);
    AppendU32(out, static_cast<uint32_t>(calls[i].state));
    AppendU32(out, calls[i].mobile_terminated ? 1 : 0);
    AppendU32(out, calls[i].end_cause);
    AppendU32(out, 0);  // Number offset
    AppendU32(out, 0);  // Number size
    AppendString(out, record, record + 16, calls[i].number);
    PutU32(out, pairs_at + 8 * i, static_cast<uint32_t>(record));
    PutU32(out, pairs_at + 8 * i + 4,
           static_cast<uint32_t>(out.size() - record));
  }
  return out;
}

std::optional<std::vector<MbimBackend::VoiceCall>> DecodeCallList(
    const uint8_t* data, size_t size) {
  auto count = GetU32(data, size, 0);
  if (!count || *count > kMaxCalls) {
    return std::nullopt;
  }
  std::vector<MbimBackend::VoiceCall> calls;
  for (uint32_t i = 0; i < *count; ++i) {
    auto offset = GetU32(data, size, 4 + 8 * i);
    auto length = GetU32(data, size, 8 + 8 * i);
    if (!offset || !length || *length < 24 || *offset > size ||
        size - *offset < *length) {
      return std::nullopt;
    }
    const uint8_t* record = data + *offset;
    MbimBackend::VoiceCall call;
    auto id = GetU32(record, *length, 0);
    auto state = GetU32(record, *length, 4);
    auto direction = GetU32(record, *length, 8);
    auto cause = GetU32(record, *length, 12);
    auto number = ReadString(record, *length, 0, 16);
    if (!id || *id == 0 || !state ||
        *state > static_cast<uint32_t>(MbimBackend::CallStateReleased) ||
        !direction || *direction > 1 || !cause || !number) {
      return std::nullopt;
    }
    call.call_id = *id;
    call.state = static_cast<int>(*state);
    call.mobile_terminated = *direction == 1;
    call.end_cause = *cause;
    call.number = *number;
    calls.push_back(std::move(call));
  }
  return calls;
}

ListedOperations OperationsFromCids(const uint32_t* cids, size_t count) {
  auto listed = [&](uint32_t cid) {
    return cids != nullptr &&
           std::find(cids, cids + count, cid) != cids + count;
  };
  ListedOperations operations;
  operations.call_control = listed(kCidCapabilities) && listed(kCidDial) &&
                            listed(kCidAnswer) && listed(kCidHangup) &&
                            listed(kCidCallList);
  operations.dtmf = operations.call_control && listed(kCidDtmf);
  operations.mute = operations.call_control && listed(kCidMute);
  return operations;
}

}  // namespace cuttlefish::virtuallte_voice
