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

#include <sys/types.h>

#include <iosfwd>
#include <string>
#include <vector>

#include "dispatch/host.h"
#include "farm/farm_host.h"

// cvd-virtuallte, the management CLI (docs/operations.md): the
// administrator's activate, deactivate, sync and check, run as root, and the
// user's create, start, stop, restart, powerwash, remove, status and gc of
// VirtualLTE cvd groups, run as the instance's user, never root.
namespace cuttlefish::cli {

inline constexpr char kName[] = "cvd-virtuallte";
// A VirtualLTE group is named after its one instance: virtuallte_<N>.
inline constexpr char kGroupPrefix[] = "virtuallte_";
// cvd's development-only substitution knob, never passed to cvd.
inline constexpr char kMarkerVariable[] =
    "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE";
inline constexpr int kMaxInstance = 99999;

// Exit statuses. The administrator's commands use the sync's (0 to 5); the
// user's use 0, 1, 3 (gc only), 4 and 5.
enum ExitStatus : int {
  kOk = 0,
  kFailed = 1,     // refused or failed; admin: an activation is invalid
  kBlocked = 2,    // admin: the instance runs, or a running one blocks
  kSystem = 3,     // admin: system error; user: gc did nothing (busy)
  kBusy = 4,       // admin: another sync kept running
  kNative = 4,     // user: an activated instance ran native, group stopped
  kWrongUser = 5,  // admin command not as root, user command as root
  kUsage = 64,
};

struct CliHost {
  // Activation files, runtime directory, locks, /proc, the installation.
  dispatch::Host host;
  // cuttlefish-common, the installation, cvd's directories (its group
  // directories and its instance locks under <cvd dir>/lock).
  farm::FarmHost farm;
  // The administrator: root.
  uid_t admin_uid = 0;
  // cvd, as cuttlefish-base installs it.
  std::string cvd = "/usr/bin/cvd";
  // The environment cvd is run with, minus kMarkerVariable.
  std::vector<std::string> environment;
  // How many times, 100 ms apart, the administrator's commands look again
  // when a process's instance could not be read.
  int settle_tries = 3;
  // Who reads cvd's instance locks when this process runs as root: they are
  // in directories any user can write (docs/operations.md, "When an
  // instance counts as running").
  uid_t unprivileged_uid = 65534;
  gid_t unprivileged_gid = 65534;
};

// What a sync status means, and what to do: the message the administrator's
// commands print for cuttlefish-virtuallte-sync's statuses 0 to 5.
std::string SyncStatusMessage(int status);

// Runs one command line (without the program name). Messages go to `err`,
// one per line: "cvd-virtuallte: ERROR: <what>. Fix: <how>"; results to
// `out`. cvd's own output is not captured, except cvd fleet's.
int RunCli(const CliHost& host, const std::vector<std::string>& args,
           std::ostream& out, std::ostream& err);

}  // namespace cuttlefish::cli
