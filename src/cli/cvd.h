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

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli/cli.h"
#include "tl/expected.hpp"

// Running cvd, and finding a VirtualLTE group, its instance and its farm
// (docs/operations.md, "How a group is found").
namespace cuttlefish::cli {

// The environment cvd gets: `environment` without kMarkerVariable.
std::vector<std::string> CvdEnvironment(
    const std::vector<std::string>& environment);

struct CvdRun {
  int status = 0;      // exit status, or 128 + the signal
  std::string output;  // stdout, when captured
};

// Runs host.cvd with `args` (after the program name) and CvdEnvironment;
// stdin and stderr are inherited, stdout too unless `capture`.
tl::expected<CvdRun, std::string> RunCvd(const CliHost& host,
                                         const std::vector<std::string>& args,
                                         bool capture);

struct FleetInstance {
  std::string name;
  std::string status;  // cvd's: "Stopped", "Running", "Starting", ...
  std::string instance_dir;
  int id = 0;  // from instance_dir: .../cvd-<id> or .../cuttlefish_runtime.<id>
};

struct FleetGroup {
  std::string name;
  // cvd's group directory, <cvd dir>/<uid>/<id>: metrics_dir minus
  // "/home/metrics".
  std::string base_dir;
  std::vector<FleetInstance> instances;
};

// Parses cvd fleet's JSON (v1.57.15 fleet.cpp, local_instance_group.cpp
// FetchStatus, status_fetcher.cpp OverrideInstanceJson).
tl::expected<std::vector<FleetGroup>, std::string> ParseFleet(
    std::string_view json);

// The groups of this user: cvd fleet.
tl::expected<std::vector<FleetGroup>, std::string> Fleet(const CliHost& host);

std::string GroupName(int instance);

// The instance number of a VirtualLTE group's name, or nullopt.
std::optional<int> GroupInstance(std::string_view group_name);

// A VirtualLTE group: virtuallte_<N> with exactly instance N, and the farm
// its host tools lead to (<base>/artifacts/host_tools, resolved; a farm has
// .cfvl/farm.json).
struct VirtualLteGroup {
  FleetGroup group;
  std::string farm;
};
tl::expected<VirtualLteGroup, std::string> CheckGroup(const FleetGroup& group,
                                                      int instance);

// Whether cvd's instance lock <cvd dir>/lock/local-instance-<N>.lock says
// "in use" ('I'): instance N belongs to a cvd group, of any user, running
// or not. Read without locking it.
bool CvdInstanceAllocated(const CliHost& host, int instance,
                          std::string* lock_file);

}  // namespace cuttlefish::cli
