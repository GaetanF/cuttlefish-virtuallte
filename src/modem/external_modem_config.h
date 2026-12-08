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

#include <cstddef>
#include <optional>
#include <string>

namespace cuttlefish {

// An external MBIM modem (MODEM_MBIM_DEVICE) is a single physical session and
// cannot back several simulated modems. Returns an error message when
// |modem_count| is not exactly 1, std::nullopt otherwise.
std::optional<std::string> MbimModemCountError(size_t modem_count);

// Checks where the call audio state goes (docs/call-audio-state.md).
// |socket_path| is the value of MODEM_CALL_AUDIO_STATE_SOCKET, or nullptr when
// it is unset; |fd_given| tells whether -call_audio_state_fd was given. Returns
// an error message when the path is set but empty, relative or too long for a
// UNIX socket address, or when both inputs are given; std::nullopt otherwise.
std::optional<std::string> CallAudioStateSocketError(const char* socket_path,
                                                     bool fd_given);

}  // namespace cuttlefish
