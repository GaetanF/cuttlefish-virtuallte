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

#include <dirent.h>
#include <sys/types.h>

#include <cerrno>
#include <functional>
#include <optional>
#include <string>

#include "tl/expected.hpp"

// What the dispatchers and the activation validator take from the host: the
// fixed paths, the owners they require, and the user and group database.
//
// ReleaseHost() gives the installed values. Only the test builds of the
// dispatchers (CFVL_DISPATCH_TEST_SEAMS) replace them, from CFVL_TEST_*
// variables; the release binaries contain no code that reads those
// (docs/activation.md, "Tests").
namespace cuttlefish::dispatch {

#ifndef CFVL_PREFIX
#define CFVL_PREFIX "/usr/lib/cuttlefish-virtuallte"
#endif

inline constexpr char kGroupName[] = "cuttlefish-virtuallte";

struct UserInfo {
  bool exists = false;
  // The user has the group (primary or supplementary).
  bool in_group = false;
};

struct Host {
  // Activation files: <etc_dir>/instance-<N>.conf.
  std::string etc_dir = "/etc/cuttlefish-virtuallte";
  // Runtime root: instance directories and locks.
  std::string run_dir = "/run/cuttlefish-virtuallte";
  // Our installation: bin/ (the modem and webRTC), compat/manifest.json.
  std::string prefix = CFVL_PREFIX;
  // Where an mbim_device path must be.
  std::string dev_dir = "/dev";
  // Where ALSA cards are listed (<proc_dir>/asound).
  std::string proc_dir = "/proc";
  // sysfs: where a sound card's and an MBIM device's USB devices are found
  // (<sys_dir>/class/sound, <sys_dir>/class/usbmisc).
  std::string sys_dir = "/sys";
  // The flock table (LockHolder, src/dispatch/locks.h).
  std::string proc_locks = "/proc/locks";
  // Owner required of the activation files and of run_dir. run_owner also
  // owns <run_dir>/locks and the lock files, and is the only user the sync
  // tool runs as.
  uid_t etc_owner = 0;
  uid_t run_owner = 0;
  // Group of <run_dir>/locks.
  gid_t root_gid = 0;
  // The group's id, or nullopt when it does not exist.
  std::function<std::optional<gid_t>()> group_id;
  // Name of a user id, or nullopt.
  std::function<std::optional<std::string>(uid_t)> user_name;
  // A user by name, for the validator.
  std::function<UserInfo(const std::string&)> user_info;
  // The uid of a user name, or nullopt (unknown user, or not looked up).
  std::function<std::optional<uid_t>(const std::string&)> user_id;
  // How long a dispatcher waits before it exits on an error. run_cvd with
  // --restart_subprocesses restarts a failed program at once and forever;
  // the wait bounds that loop to one failed start every couple of seconds.
  int error_delay_ms = 2000;
  // readdir(3), replaceable by the tests to make a listing fail midway;
  // empty: readdir.
  std::function<struct dirent*(DIR*)> read_dir;
  // The installed cuttlefish-base version (DpkgBaseVersion,
  // src/dispatch/debversion.h), or why it is not known. Empty: not known.
  std::function<tl::expected<std::string, std::string>()> base_version;
};

// The next entry of `dir` (host.read_dir, else readdir), with errno cleared
// first: nullptr with errno 0 is the end, nullptr with errno set an error.
inline struct dirent* ReadDir(const Host& host, DIR* dir) {
  errno = 0;
  return host.read_dir ? host.read_dir(dir) : readdir(dir);
}

// The installed paths and owners, and the system's user and group database.
Host ReleaseHost();

}  // namespace cuttlefish::dispatch
