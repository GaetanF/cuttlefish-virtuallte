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

#include <sys/stat.h>
#include <sys/types.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "dispatch/activation.h"
#include "dispatch/host.h"
#include "tl/expected.hpp"

// The uniqueness locks (docs/activation.md, "Locks"): files under
// <run_dir>/locks that only root creates, replaces and removes
// (cuttlefish-virtuallte-sync, src/dispatch/sync.h), and that the
// dispatchers open read-only and flock.
namespace cuttlefish::dispatch {

inline constexpr char kSyncToolName[] = "cuttlefish-virtuallte-sync";
// The sync's one-at-a-time mutex in the lock directory: root's, mode 0600,
// held by whatever process runs SyncLocks (the tool or the management CLI)
// for the whole sync.
inline constexpr char kSyncMutexName[] = ".sync-exclusive";

// Mode of the lock directory and of the lock files.
inline constexpr mode_t kLocksDirMode = 0755;
inline constexpr mode_t kLockFileMode = 0640;

// A file-name form of `value`: [A-Za-z0-9.-] as they are, every other byte
// as "_" and two lowercase hex digits, so that two values never share one.
// A form longer than 160 bytes is replaced by "_sha256-" and the SHA-256
// of the value, which no form of a value can be ("_" is always followed by
// two hex digits there).
std::string LockKey(std::string_view value);

// The lock file names of an activation.
std::string InstanceLockName(int instance, bool modem);
// "mbim-" and the key of mbim_device as written, without "<dev_dir>/".
std::string MbimLockName(const Host& host, const Activation& a);
// "audio-socket-" and the key of audio_socket as written, or "audio-alsa-"
// and the key of audio_device's card as written.
std::string AudioLockName(const Activation& a);

// <run_dir>/locks: a directory, not a symbolic link, owned by
// host.run_owner and host.root_gid, mode 0755. Never created here.
tl::expected<std::string, std::string> CheckLocksDir(const Host& host);

// Whether `st` is a lock file as cuttlefish-virtuallte-sync makes them: a
// regular file with one link, owned by host.run_owner and `group`, mode
// 0640.
bool IsLockFile(const Host& host, gid_t group, const struct stat& st);

// The pid holding a flock on the file (st_dev, st_ino), from
// host.proc_locks: nullopt when it is not held, 0 when it is held by a
// process this one cannot see, -1 when host.proc_locks cannot be read.
std::optional<long> LockHolder(const Host& host, dev_t dev, ino_t ino);

struct HeldLock {
  int fd = -1;
  // What the file holds (the instance locks: the activation's SHA-256).
  std::string content;
};

// Takes the exclusive lock <locks_dir>/<name>: opened read-only, without
// following a link and WITHOUT close-on-exec (the executed program keeps the
// lock until it exits), then flock(LOCK_EX | LOCK_NB), then checked to be
// still the file at that path (a replacement by the sync tool is retried a
// few times). A held lock is tried again, for 2 s at most, while a sync holds
// it or no holder is found (it was released during the lookup). A missing
// lock file, one that is not as the sync tool makes it, or one another
// process holds is an error naming `what` and `activation`.
tl::expected<HeldLock, std::string> AcquireLock(const Host& host,
                                                gid_t group,
                                                const std::string& locks_dir,
                                                const std::string& name,
                                                const std::string& what,
                                                const std::string& activation);

}  // namespace cuttlefish::dispatch
