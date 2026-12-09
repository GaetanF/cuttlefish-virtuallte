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

// cvd-virtuallte: the management CLI (src/cli/cli.h, docs/operations.md).

#include <unistd.h>

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "cli/cli.h"
#include "dispatch/host.h"
#include "farm/farm_host.h"

#ifdef CFVL_DISPATCH_TEST_SEAMS
#include "dispatch/test_host.h"
#include "farm/test_farm_host.h"
#endif

extern char** environ;

int main(int argc, char** argv) {
  cuttlefish::cli::CliHost host;
#ifdef CFVL_DISPATCH_TEST_SEAMS
  // Test builds only: fake roots, the administrator's uid and a fake cvd.
  host.host = cuttlefish::dispatch::TestHostFromEnvironment();
  host.farm = cuttlefish::farm::TestFarmHostFromEnvironment();
  if (const char* v = std::getenv("CFVL_TEST_ADMIN_UID")) {
    host.admin_uid = static_cast<uid_t>(std::atoi(v));
  }
  if (const char* v = std::getenv("CFVL_TEST_CVD")) {
    host.cvd = v;
  }
#else
  host.host = cuttlefish::dispatch::ReleaseHost();
  host.farm = cuttlefish::farm::ReleaseFarmHost();
#endif
  for (char** e = environ; *e != nullptr; ++e) {
    host.environment.push_back(*e);
  }
  const std::vector<std::string> args(argv + 1, argv + argc);
  return cuttlefish::cli::RunCli(host, args, std::cout, std::cerr);
}
