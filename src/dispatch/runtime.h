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

#include <string>

#include "dispatch/host.h"
#include "tl/expected.hpp"

// The runtime directories under host.run_dir and the uniqueness locks
// (docs/activation.md, "Runtime directory" and "Locks").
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

// The directory of the call state socket must pass both ends' rules
// (docs/call-audio-state.md, docs/webrtc-patch.md): canonical, owned by the
// effective user, writable by nobody else, not under /proc, /sys or /dev,
// not one of the shared directories, and every directory above it owned by
// root or the effective user.
tl::expected<void, std::string> CheckStateSocketDir(const std::string& dir);

// <run_dir>/locks, created when missing with mode 1770 and `group`; an
// existing one must have them and must not be a symbolic link.
tl::expected<std::string, std::string> EnsureLocksDir(const Host& host,
                                                      gid_t group);

// Takes the exclusive lock <locks_dir>/<name> (flock, LOCK_EX | LOCK_NB) and
// writes our pid into it. The lock file is created with mode 0660 and
// `group`. The descriptor is returned WITHOUT close-on-exec: the program the
// dispatcher executes keeps the lock until it exits. `what` names the
// resource in the error when the lock is held.
tl::expected<int, std::string> AcquireLock(const std::string& locks_dir,
                                           const std::string& name,
                                           const std::string& what,
                                           gid_t group);

}  // namespace cuttlefish::dispatch
