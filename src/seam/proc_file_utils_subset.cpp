/*
 * Copyright (C) 2023 The Android Open Source Project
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

// GetExecutablePath() of cuttlefish/process/proc_file_utils.h, copied
// unchanged from proc_file_utils.cc of Cuttlefish v1.57.15. tee_logging.cpp
// needs only this function; the rest of the file is not built.

#include "cuttlefish/process/proc_file_utils.h"

#include <sys/types.h>

#include <string>

#include "absl/strings/match.h"
#include "fmt/format.h"

#include "cuttlefish/posix/readlink.h"
#include "cuttlefish/result/result.h"

namespace cuttlefish {

Result<std::string> GetExecutablePath(const pid_t pid) {
  std::string proc_exe_path = fmt::format("/proc/{}/exe", pid);
  std::string exec_target_path = CF_EXPECTF(
      ReadLink(proc_exe_path), "Unable to read link at \"{}\".", proc_exe_path);
  std::string suffix(" (deleted)");
  if (absl::EndsWith(exec_target_path, suffix)) {
    return exec_target_path.substr(0, exec_target_path.size() - suffix.size());
  }
  return exec_target_path;
}

}  // namespace cuttlefish
