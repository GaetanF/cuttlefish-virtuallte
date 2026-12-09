/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <string>
#include <vector>

#include "dispatch/host.h"
#include "tl/expected.hpp"

// What a dispatcher executes, and with what (docs/activation.md).
//
// run_cvd starts the farm's bin/modem_simulator and bin/webRTC, which are
// the dispatchers, exactly as it would start the official binaries. For an
// instance without an activation file, the dispatcher executes the official
// binary with the same arguments, environment and descriptors. For an
// activated instance, it checks the activation, the host and the runtime
// directory, takes the instance's locks, and executes our binary with the
// same arguments and descriptors, plus the locks, and the environment of
// the activation.
namespace cuttlefish::dispatch {

enum class Role { kModem, kWebRtc };

// "modem_simulator" or "webRTC": the file name in bin/.
const char* ProgramName(Role role);

// The variables an activated instance's environment is cleared of before
// the activation's are added.
inline constexpr const char* kScrubbedVariables[] = {
    "MODEM_MBIM_DEVICE", "MODEM_AUDIO_SOCKET", "MODEM_AUDIO_DEVICE",
    "MODEM_CALL_AUDIO_STATE_SOCKET", "CFVL_MODEM_SANDBOX"};

inline constexpr char kStateSocketName[] = "call-state.sock";

struct ExecPlan {
  // No activation: execute `path` with the arguments and environment as
  // received.
  bool native = false;
  std::string path;
  // Activated: the environment to execute `path` with.
  std::vector<std::string> env;
  // Activated: the lock descriptors, open across the exec.
  std::vector<int> lock_fds;
  // Both modes: the shared lock on the farm's in-use file, open across the
  // exec (docs/farm.md, "In use").
  int farm_fd = -1;
  // At most one line, for stderr.
  std::string warning;
};

tl::expected<ExecPlan, std::string> PlanDispatch(Role role, const Host& host,
                                                 int argc, char** argv,
                                                 char** envp);

}  // namespace cuttlefish::dispatch
