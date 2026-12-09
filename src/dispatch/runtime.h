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

#include <chrono>
#include <cstddef>
#include <string>

#include "dispatch/activation.h"
#include "dispatch/host.h"
#include "tl/expected.hpp"

// The runtime directories under host.run_dir (docs/activation.md, "Runtime
// directory").
namespace cuttlefish::dispatch {

// "%04o" of the permission bits.
std::string ModeString(mode_t mode);

// host.run_dir must be a directory, not a symbolic link, owned by
// host.run_owner and `group`, with mode 1770.
tl::expected<void, std::string> CheckRunDir(const Host& host, gid_t group);

// <run_dir>/instance-<N>, created when missing: a directory, not a symbolic
// link, owned by the effective user, mode 0700. Returns its path.
tl::expected<std::string, std::string> EnsureInstanceDir(const Host& host,
                                                         int instance);

// The most RemoveTreeAt does before it gives up, leaving what is left in
// place: a tree another user can keep growing never holds the sync (and
// dpkg's postinst, which waits for it) for long.
struct RemoveBudget {
  size_t entries = 100000;  // files, links and directories met
  size_t depth = 256;       // directories open at once
  std::chrono::milliseconds time{10000};
};

// Removes `name` under the directory `dir_fd` (`path` names it in errors):
// a file or link is unlinked, a directory emptied first, depth first, in
// one pass (linear in its entries, `budget.depth` descriptors open at
// most). No symbolic link is followed (fstatat with AT_SYMLINK_NOFOLLOW,
// openat with O_NOFOLLOW, unlinkat under the already opened parent), and
// ".." is never opened. Absent: done. Past the budget, or on any error:
// unexpected, with the rest left in place.
tl::expected<void, std::string> RemoveTreeAt(int dir_fd, const std::string& name,
                                             const std::string& path,
                                             const RemoveBudget& budget = {});

// The directory of the call state socket must pass both ends' rules
// (docs/call-audio-state.md, docs/webrtc-patch.md): canonical, owned by the
// effective user, writable by nobody else, not under /proc, /sys or /dev,
// not one of the shared directories, and every directory above it owned by
// root or the effective user.
tl::expected<void, std::string> CheckStateSocketDir(const std::string& dir);

// Records, in <instance_dir>/activation.<modem|webrtc>, the SHA-256 of the
// activation this program runs with and its pid. When the other program's
// record names the process that holds the other program's instance lock
// (it runs now) and another SHA-256, the two would run different
// activations: an error. `locks_dir` holds the instance locks.
tl::expected<void, std::string> RecordActivation(const Host& host,
                                                 const std::string& instance_dir,
                                                 const std::string& locks_dir,
                                                 bool modem,
                                                 const Activation& a);

}  // namespace cuttlefish::dispatch
