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

#include <gtest/gtest.h>

namespace cuttlefish {
namespace {

TEST(ExternalModemConfigTest, SingleModemIsAccepted) {
  EXPECT_FALSE(MbimModemCountError(1).has_value());
}

TEST(ExternalModemConfigTest, SeveralModemsAreRefused) {
  auto error = MbimModemCountError(2);
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("MODEM_MBIM_DEVICE"), std::string::npos) << *error;
  EXPECT_NE(error->find("2"), std::string::npos) << *error;
}

TEST(ExternalModemConfigTest, NoModemIsRefused) {
  auto error = MbimModemCountError(0);
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("MODEM_MBIM_DEVICE"), std::string::npos) << *error;
}

}  // namespace
}  // namespace cuttlefish
