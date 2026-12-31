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

#include "cli/cli.h"
#include "tl/expected.hpp"

// Whether an instance runs at all, for the administrator's activate and
// deactivate (docs/activation.md, "When an instance counts as running").
namespace cuttlefish::cli {

struct InstanceActivity {
  // One line per thing that shows the instance runs or is starting: a
  // process of the instance, or a held instance lock file. Empty: stopped.
  std::vector<std::string> running;
  // Processes whose instance could not be read, after host.settle_tries
  // looks: the instance cannot be proven stopped.
  int undetermined = 0;
  // CheckOwnInstanceActivity only: this user's processes that could not be
  // read but cannot be a program of the group by their name (sshd's
  // session process, ssh-agent, gpg-agent, sudo: non-dumpable), as
  // "pid N (comm)". Not counted in undetermined; shown as a note.
  std::vector<std::string> unrelated;
};

// Reads, never locks:
// - DetectNativeUnderActivation: every run_cvd, modem_simulator and webRTC
//   of instance N, of any kind (CUTTLEFISH_INSTANCE, 1 when unset), and
//   whether instance-N.modem or .webrtc has a flock holder;
// - every other process whose environment sets CUTTLEFISH_INSTANCE to N
//   (cvd_internal_start, assemble_cvd, launch_cvd, crosvm, ...: a start in
//   flight before run_cvd exists, or the device itself), but this process.
tl::expected<InstanceActivity, std::string> CheckInstanceActivity(
    const CliHost& host, int instance);

// The same, for a user about to refresh the farm `farm` of their own
// stopped group (cvd-virtuallte refresh): only this user's processes can
// belong to the group, so another user's process that cannot be read is
// not counted (a user can read none of them). One of this user's that
// cannot be read is counted when it could be a program of the group
// (dispatch::MayBeProgram: named as an entry of <farm>/bin, cvd, or
// started from the farm, the installation or cuttlefish-common; any, when
// <farm>/bin cannot be listed), and is listed in `unrelated` otherwise.
tl::expected<InstanceActivity, std::string> CheckOwnInstanceActivity(
    const CliHost& host, int instance, const std::string& farm);

}  // namespace cuttlefish::cli
