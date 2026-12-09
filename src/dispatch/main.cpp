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

// The dispatcher installed as the farm's bin/modem_simulator or bin/webRTC
// (docs/activation.md). CFVL_DISPATCH_ROLE selects which, at build time.

#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "dispatch/dispatcher.h"
#include "dispatch/host.h"

#ifdef CFVL_DISPATCH_TEST_SEAMS
#include "dispatch/test_host.h"
#endif

extern char** environ;

namespace {

using cuttlefish::dispatch::Host;
using cuttlefish::dispatch::Role;

constexpr Role kRole = static_cast<Role>(CFVL_DISPATCH_ROLE);

// Waits before an error exit (Host::error_delay_ms).
void ErrorDelay(const Host& host) {
  std::fflush(stderr);
  if (host.error_delay_ms <= 0) {
    return;
  }
  timespec left{host.error_delay_ms / 1000,
                (host.error_delay_ms % 1000) * 1000000L};
  while (nanosleep(&left, &left) != 0 && errno == EINTR) {
  }
}

}  // namespace

int main(int argc, char** argv) {
  const char* program = cuttlefish::dispatch::ProgramName(kRole);
#ifdef CFVL_DISPATCH_TEST_SEAMS
  const Host host = cuttlefish::dispatch::TestHostFromEnvironment();
#else
  const Host host = cuttlefish::dispatch::ReleaseHost();
#endif
  auto plan = cuttlefish::dispatch::PlanDispatch(kRole, host, argc, argv,
                                                 environ);
  if (!plan) {
    std::fprintf(stderr, "cuttlefish-virtuallte %s dispatcher: ERROR: %s\n",
                 program, plan.error().c_str());
    ErrorDelay(host);
    return 1;
  }
  if (plan->native) {
    execv(plan->path.c_str(), argv);
  } else {
    if (!plan->warning.empty()) {
      std::fprintf(stderr,
                   "cuttlefish-virtuallte %s dispatcher: WARNING: %s\n",
                   program, plan->warning.c_str());
    }
    std::vector<char*> env;
    for (std::string& entry : plan->env) {
      env.push_back(entry.data());
    }
    env.push_back(nullptr);
    execve(plan->path.c_str(), argv, env.data());
  }
  const int error = errno;
  std::fprintf(stderr,
               "cuttlefish-virtuallte %s dispatcher: ERROR: cannot execute "
               "%s: %s. Fix: %s\n",
               program, plan->path.c_str(), std::strerror(error),
               plan->native ? "reinstall the official host tools the farm "
                              "mirrors"
                            : "reinstall cuttlefish-virtuallte");
  ErrorDelay(host);
  return 1;
}
