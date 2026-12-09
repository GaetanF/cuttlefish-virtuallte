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

#include <optional>
#include <string>
#include <vector>

#include "dispatch/host.h"
#include "tl/expected.hpp"

// Whether an activated instance runs native (docs/farm.md, "Detecting a
// native instance"). A dispatcher cannot see the case where cvd relinked
// both farm entries to the official programs: run_cvd then starts them
// directly. This looks from outside, for the management CLI's status and
// start, without side effects: it reads /proc and never takes a lock (a
// dispatcher starting at that moment takes the instance lock with
// LOCK_NB, and would fail on a probe).
namespace cuttlefish::dispatch {

struct InstanceProcess {
  enum class Kind {
    kRunCvd,      // run_cvd
    kDispatcher,  // <prefix>/dispatch/<program>: before its exec, or in its
                  // error delay (starting or failing, never native)
    kOurs,        // <prefix>/bin/<program>
    kOfficial,    // <official root>/bin/<program>
    kOther,       // another file of that name
  };
  long pid = 0;
  std::string program;  // run_cvd, modem_simulator or webRTC
  std::string exe;      // what /proc/<pid>/exe leads to
  Kind kind = Kind::kOther;
};

struct NativeDetection {
  bool activated = false;  // <etc_dir>/instance-<N>.conf exists
  // The instance's processes this user can see (by CUTTLEFISH_INSTANCE in
  // their environment, 1 when unset, as upstream).
  std::vector<InstanceProcess> processes;
  // run_cvd, modem_simulator or webRTC processes whose environment could
  // not be read (they exited meanwhile, or are another user's): their
  // instance is unknown. Never a reason to report native.
  int undetermined = 0;
  // modem_simulator / webRTC: the instance lock has a flock holder
  // (informative, for status).
  bool modem_lock_held = false;
  bool webrtc_lock_held = false;
  // Activated, and an official modem_simulator or webRTC of the instance
  // runs. Only this; a dispatcher in flight, our programs or a file of
  // another origin are not native.
  bool native = false;
  std::string message;  // what was found; with native, what to do
};

// The real uid of the process whose /proc directory is `base`: the "Uid:"
// line of its status (readable for every process, and right for a
// non-dumpable one, whose directory root owns), else the directory's
// owner; nullopt when it is gone.
std::optional<uid_t> ProcessUid(const std::string& base);

// Whether the process whose /proc directory is `base`, and whose exe or
// environ cannot be read (a non-dumpable process: sshd's session process,
// ssh-agent, gpg-agent, a sudo), could be one of the programs `names`: its
// comm (the executed file's name, cut to 15 characters) or the last path
// component of its argv[0] is one of them, or its argv[0] starts with one
// of `roots`. comm and cmdline are readable for every process. Fails
// closed: true when neither can be read, or when `names` is empty. *label
// receives what identifies it (its comm), for messages.
bool MayBeProgram(const std::string& base,
                  const std::vector<std::string>& names,
                  const std::vector<std::string>& roots, std::string* label);

// Scans <proc_dir>/<pid>/exe and environ, and host.proc_locks for the
// holders of <run_dir>/locks/instance-<N>.{modem,webrtc}. `official_roots`
// are the directories whose bin/ holds the official programs (a farm's
// official_root; /usr/lib/cuttlefish-common when empty). Processes that
// vanish are skipped. Run as root, a process whose exe cannot be read is
// counted undetermined; run as a user, other users' processes (which it
// cannot read, and which cannot be this user's instance) are skipped. An
// error only when /proc cannot be listed or the lock table cannot be read.
tl::expected<NativeDetection, std::string> DetectNativeUnderActivation(
    const Host& host, int instance,
    const std::vector<std::string>& official_roots = {});

}  // namespace cuttlefish::dispatch
