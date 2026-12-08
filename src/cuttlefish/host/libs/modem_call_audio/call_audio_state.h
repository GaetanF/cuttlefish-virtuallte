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

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

// Call state for the call audio of an external modem, from modem_simulator
// to the WebRTC frontend. The frontend listens on a SOCK_SEQPACKET socket at
// the path MODEM_CALL_AUDIO_STATE_SOCKET gives, and modem_simulator connects
// to it (docs/call-audio-state.md in cuttlefish-virtuallte).
//
// modem_simulator sends its state at once on every connection, then one
// message on every change and every kHeartbeat. The frontend treats call
// audio as down until the first message of a connection, and when it hears
// nothing for kTimeout, so a modem_simulator that is gone never keeps the
// microphone.
//
// Message: two little-endian UINT32, Version (1) then Flags.
namespace cuttlefish::modem_call_audio {

inline constexpr uint32_t kVersion = 1;
// A call needs audio: it is active, or the modem reported early media.
inline constexpr uint32_t kFlagAudioRequired = 1 << 0;
inline constexpr size_t kMessageSize = 8;
inline constexpr std::chrono::milliseconds kHeartbeat{1000};
inline constexpr std::chrono::milliseconds kTimeout{3 * kHeartbeat};

inline std::array<uint8_t, kMessageSize> Encode(bool audio_required) {
  const uint32_t words[] = {kVersion, audio_required ? kFlagAudioRequired : 0};
  std::array<uint8_t, kMessageSize> out{};
  for (size_t i = 0; i < out.size(); ++i) {
    out[i] = static_cast<uint8_t>(words[i / 4] >> (8 * (i % 4)));
  }
  return out;
}

// Whether call audio is required, or nullopt for a message of another
// version or size. Unknown flags are ignored.
inline std::optional<bool> Decode(const uint8_t* data, size_t size) {
  if (size != kMessageSize) {
    return std::nullopt;
  }
  auto u32 = [data](size_t at) {
    return static_cast<uint32_t>(data[at]) |
           (static_cast<uint32_t>(data[at + 1]) << 8) |
           (static_cast<uint32_t>(data[at + 2]) << 16) |
           (static_cast<uint32_t>(data[at + 3]) << 24);
  };
  if (u32(0) != kVersion) {
    return std::nullopt;
  }
  return (u32(4) & kFlagAudioRequired) != 0;
}

}  // namespace cuttlefish::modem_call_audio
