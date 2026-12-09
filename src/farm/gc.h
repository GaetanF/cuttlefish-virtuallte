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

#include <set>
#include <string>
#include <utility>
#include <vector>

#include "farm/farm_host.h"
#include "tl/expected.hpp"

// Removal of the farms no group uses (docs/farm.md, "Garbage collection").
namespace cuttlefish::farm {

// The canonical directories this user's cvd groups have as host tools:
// what <cvd dir>/<uid>/<group base>/artifacts/host_tools leads to
// (v1.57.15 local_instance_group.cpp HostArtifactsDirFromBase, a link that
// instance_manager.cpp LinkOrMakeDir makes to --host_path). A group whose
// link dangles uses nothing. Any other error is an error: gc must not take
// "cannot see" for "unused".
tl::expected<std::set<std::string>, std::string> GroupHostPaths(
    const FarmHost& host);

// LockFarmExclusive's error, exactly, when a program holds the farm: the
// one a refresh waits on.
inline constexpr char kFarmHeldByAProgram[] = "a running program holds it";

// Takes the farm `name` (under the farms directory `farms_fd`) out of use:
// an exclusive flock on its .cfvl/inuse, without waiting, opened without
// following any link. The descriptor, -1 when the farm has no in-use file
// (no dispatcher can hold such a farm), or the reason it is in use.
tl::expected<int, std::string> LockFarmExclusive(int farms_fd,
                                                 const std::string& name);

// Removes `name` under the directory `parent_fd` and everything in it,
// without following any symbolic link (links are removed as links), without
// crossing into another file system, and only what this user owns.
tl::expected<void, std::string> RemoveTree(int parent_fd,
                                           const std::string& name);

struct GcReport {
  // A farm creation holds the farms directory: nothing was looked at.
  bool busy = false;
  std::vector<std::string> removed;
  std::vector<std::pair<std::string, std::string>> kept;  // name, why
};

// Removes every farm under `farms_dir` that no cvd group has as host tools
// and no running program holds, and the leftovers of interrupted creations
// and removals. Never anything else.
tl::expected<GcReport, std::string> CollectGarbage(
    const FarmHost& host, const std::string& farms_dir);

}  // namespace cuttlefish::farm
