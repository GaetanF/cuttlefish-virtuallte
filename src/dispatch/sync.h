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
// root by cuttlefish-virtuallte-sync, the management CLI, the package's
// postinst and its boot unit. It never changes an activation file.
namespace cuttlefish::dispatch {

// The outcome, and the tool's exit status (docs/activation.md).
enum class SyncStatus {
  kDone = 0,         // the lock files match the activation files
  kInvalid = 1,      // an activation file is invalid: nothing changed
  kBlocked = 2,      // a running instance stands in the way: nothing changed
  kSystemError = 3,  // the installation or the system failed (before any
                     // change, unless a change itself failed)
  kBusy = 4,         // another sync kept running: nothing changed
  kNotRoot = 5,      // not run as root: nothing changed
};

struct SyncOptions {
  // How long to wait for another sync to finish.
  int wait_seconds = 30;
};

struct SyncResult {
  SyncStatus status = SyncStatus::kDone;
  // What was done, one line each.
  std::vector<std::string> changes;
  // What was refused or failed, one line each, with its fix. Not empty
  // exactly when status is not kDone.
  std::vector<std::string> problems;
  // Worth knowing, changes nothing (an unknown file in the lock directory).
  std::vector<std::string> warnings;
};

// Requires the effective uid to be host.run_owner (root), the group, the
// run directory, the lock directory and the activation directory, and
// waits for any other sync (an exclusive lock on <locks>/.sync-exclusive,
// root's, mode 0600: no user can take it). Then:
// - every activation file is read once and validated (ValidateActivations);
//   any problem: kInvalid;
// - every lock file concerned is opened and try-locked first; any open,
//   stat, lock or read failure other than "absent" or "not a lock file"
//   (a link, a socket, a non-regular file) is kSystemError, and a running
//   instance whose activation changed, or a held lock file that must be
//   replaced, is kBlocked; in all these cases nothing is changed;
// - then, for every activation, instance-<N>.modem and instance-<N>.webrtc
//   recording the file's SHA-256, mbim-<key> and audio-<key> are written as
//   root:cuttlefish-virtuallte 0640 where missing, different or not so;
//   instance lock files of a removed activation are removed;
// - a lock file no activation names is removed unless it is held.
// Files are written whole and renamed into place, and a lock file is
// replaced or removed only while this process holds its lock. Every lock
// file examined stays open until the end (about four descriptors per
// instance): a caller raises RLIMIT_NOFILE as needed, as the tool does.
SyncResult SyncLocks(const Host& host, const SyncOptions& options = {});

}  // namespace cuttlefish::dispatch
