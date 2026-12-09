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

// cuttlefish-virtuallte-sync: makes the lock files match the activation
// files (src/dispatch/sync.h, docs/activation.md). Root only; no arguments.
// Prints what it did on stdout, each problem on stderr; exit status 1 when
// there is any problem, 2 on a usage error.

#include <cstdio>
#include <string>

#include "dispatch/host.h"
#include "dispatch/locks.h"
#include "dispatch/sync.h"

#ifdef CFVL_DISPATCH_TEST_SEAMS
#include "dispatch/test_host.h"
#endif

int main(int argc, char** argv) {
  using cuttlefish::dispatch::kSyncToolName;
  if (argc != 1) {
    std::fprintf(stderr,
                 "usage: %s\n"
                 "Creates, updates and removes the lock files under "
                 "/run/cuttlefish-virtuallte/locks to match the activation "
                 "files /etc/cuttlefish-virtuallte/instance-<N>.conf. Run as "
                 "root.\n",
                 kSyncToolName);
    (void)argv;
    return 2;
  }
#ifdef CFVL_DISPATCH_TEST_SEAMS
  const auto host = cuttlefish::dispatch::TestHostFromEnvironment();
#else
  const auto host = cuttlefish::dispatch::ReleaseHost();
#endif
  const auto result = cuttlefish::dispatch::SyncLocks(host);
  for (const std::string& change : result.changes) {
    std::printf("%s: %s\n", kSyncToolName, change.c_str());
  }
  for (const std::string& problem : result.problems) {
    std::fprintf(stderr, "%s: ERROR: %s\n", kSyncToolName, problem.c_str());
  }
  return result.problems.empty() ? 0 : 1;
}
