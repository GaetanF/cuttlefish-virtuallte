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

#include <cstddef>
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

}  // namespace cuttlefish
