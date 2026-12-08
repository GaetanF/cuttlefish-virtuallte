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
#include <sys/un.h>

#include <string>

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

TEST(CallAudioStateSocketTest, UnsetIsAccepted) {
  EXPECT_FALSE(CallAudioStateSocketError(nullptr, /*fd_given=*/false));
  EXPECT_FALSE(CallAudioStateSocketError(nullptr, /*fd_given=*/true));
}

TEST(CallAudioStateSocketTest, AbsolutePathIsAccepted) {
  EXPECT_FALSE(CallAudioStateSocketError("/run/cvd-1/call_audio_state",
                                         /*fd_given=*/false));
}

TEST(CallAudioStateSocketTest, EmptyIsRefused) {
  auto error = CallAudioStateSocketError("", /*fd_given=*/false);
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("MODEM_CALL_AUDIO_STATE_SOCKET"), std::string::npos)
      << *error;
  EXPECT_NE(error->find("empty"), std::string::npos) << *error;
}

TEST(CallAudioStateSocketTest, RelativePathIsRefused) {
  auto error = CallAudioStateSocketError("run/call_audio_state",
                                         /*fd_given=*/false);
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("absolute"), std::string::npos) << *error;
  EXPECT_NE(error->find("run/call_audio_state"), std::string::npos) << *error;
}

TEST(CallAudioStateSocketTest, PathMustFitInASocketAddress) {
  const size_t longest = sizeof(sockaddr_un::sun_path) - 1;
  const std::string fits = "/" + std::string(longest - 1, 'a');
  EXPECT_FALSE(CallAudioStateSocketError(fits.c_str(), /*fd_given=*/false));
  const std::string too_long = fits + "a";
  auto error = CallAudioStateSocketError(too_long.c_str(), /*fd_given=*/false);
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("MODEM_CALL_AUDIO_STATE_SOCKET"), std::string::npos)
      << *error;
  EXPECT_NE(error->find(std::to_string(longest)), std::string::npos) << *error;
}

TEST(CallAudioStateSocketTest, SocketAndFdTogetherAreRefused) {
  auto error = CallAudioStateSocketError("/run/cvd-1/call_audio_state",
                                         /*fd_given=*/true);
  ASSERT_TRUE(error.has_value());
  EXPECT_NE(error->find("MODEM_CALL_AUDIO_STATE_SOCKET"), std::string::npos)
      << *error;
  EXPECT_NE(error->find("-call_audio_state_fd"), std::string::npos) << *error;
}

}  // namespace
}  // namespace cuttlefish
