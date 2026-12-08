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

#include "cuttlefish/host/commands/modem_simulator/external_modem_config.h"

#include <sys/un.h>

#include <cstddef>
#include <cstring>
#include <optional>
#include <string>

#include "fmt/format.h"

namespace cuttlefish {

std::optional<std::string> MbimModemCountError(size_t modem_count) {
  if (modem_count == 1) {
    return std::nullopt;
  }
  return fmt::format(
      "MODEM_MBIM_DEVICE is set but {} simulated modems were requested; an "
      "external MBIM modem backs exactly one simulated modem",
      modem_count);
}

std::optional<std::string> CallAudioStateSocketError(const char* socket_path,
                                                     bool fd_given) {
  if (socket_path == nullptr) {
    return std::nullopt;
  }
  if (fd_given) {
    return "MODEM_CALL_AUDIO_STATE_SOCKET and -call_audio_state_fd are both "
           "given; the call audio state goes to exactly one of them";
  }
  if (*socket_path == '\0') {
    return "MODEM_CALL_AUDIO_STATE_SOCKET is set but empty; it must be the "
           "absolute path of the WebRTC frontend's call audio state socket";
  }
  if (*socket_path != '/') {
    return fmt::format(
        "MODEM_CALL_AUDIO_STATE_SOCKET must be an absolute path: {}",
        socket_path);
  }
  // sun_path holds the path and its terminating NUL.
  constexpr size_t kMaxLength = sizeof(sockaddr_un::sun_path) - 1;
  if (std::strlen(socket_path) > kMaxLength) {
    return fmt::format(
        "MODEM_CALL_AUDIO_STATE_SOCKET is {} bytes long, more than the {} of "
        "a UNIX socket address: {}",
        std::strlen(socket_path), kMaxLength, socket_path);
  }
  return std::nullopt;
}

}  // namespace cuttlefish
