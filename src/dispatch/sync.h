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

// Brings the lock files under <run_dir>/locks in line with the activation
// files (docs/activation.md, "Locks" and "Changing an activation"). Run as
// root by cuttlefish-virtuallte-sync, the management CLI and the package's
// postinst. It never changes an activation file.
namespace cuttlefish::dispatch {

struct SyncResult {
  // What was done, one line each.
  std::vector<std::string> changes;
  // What was refused or failed, one line each, with its fix. Not empty: the
  // tool exits with status 1.
  std::vector<std::string> problems;
};

// Requires the effective uid to be host.run_owner (root), the group, the
// run directory and the lock directory. Then:
// - ValidateActivations must report nothing, or nothing is changed;
// - for every activation, instance-<N>.modem and instance-<N>.webrtc
//   recording the file's SHA-256, mbim-<key> and audio-<key> are created,
//   as root:cuttlefish-virtuallte 0640 (replaced when not so);
// - an instance whose activation was added, changed or removed since the
//   last sync gets its instance lock files rewritten or removed, unless one
//   of them is held (the instance runs): that is a problem, and nothing of
//   that instance changes;
// - a lock file no activation names is removed unless it is held.
// Files are written whole and renamed into place; a lock file is replaced
// or removed only while this process holds its lock. One sync runs at a
// time (a lock on the lock directory).
SyncResult SyncLocks(const Host& host);

}  // namespace cuttlefish::dispatch
