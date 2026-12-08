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

#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "dispatch/dispatcher.h"
#include "dispatch/host.h"

#ifdef CFVL_DISPATCH_TEST_SEAMS
#include <cstdlib>
#endif

extern char** environ;

namespace {

using cuttlefish::dispatch::Host;
using cuttlefish::dispatch::Role;

constexpr Role kRole = static_cast<Role>(CFVL_DISPATCH_ROLE);

#ifdef CFVL_DISPATCH_TEST_SEAMS
// Test builds only: the paths, owners, group and user name come from
// CFVL_TEST_* variables, so that the tests run unprivileged against a fake
// /etc, /run, /dev, /proc and installation prefix. Release builds do not
// compile this.
Host TestHost() {
  Host host = cuttlefish::dispatch::ReleaseHost();
  auto get = [](const char* name) -> const char* { return std::getenv(name); };
  if (const char* v = get("CFVL_TEST_ETC_DIR")) host.etc_dir = v;
  if (const char* v = get("CFVL_TEST_RUN_DIR")) host.run_dir = v;
  if (const char* v = get("CFVL_TEST_PREFIX")) host.prefix = v;
  if (const char* v = get("CFVL_TEST_DEV_DIR")) host.dev_dir = v;
  if (const char* v = get("CFVL_TEST_PROC_DIR")) host.proc_dir = v;
  if (const char* v = get("CFVL_TEST_ETC_OWNER")) host.etc_owner = std::atoi(v);
  if (const char* v = get("CFVL_TEST_RUN_OWNER")) host.run_owner = std::atoi(v);
  if (const char* v = get("CFVL_TEST_GROUP_GID")) {
    const gid_t gid = static_cast<gid_t>(std::atoi(v));
    host.group_id = [gid]() -> std::optional<gid_t> { return gid; };
  }
  if (const char* v = get("CFVL_TEST_USER_NAME")) {
    const std::string name = v;
    host.user_name = [name](uid_t) -> std::optional<std::string> {
      return name;
    };
  }
  return host;
}
#endif

}  // namespace

int main(int argc, char** argv) {
  const char* program = cuttlefish::dispatch::ProgramName(kRole);
#ifdef CFVL_DISPATCH_TEST_SEAMS
  const Host host = TestHost();
#else
  const Host host = cuttlefish::dispatch::ReleaseHost();
#endif
  auto plan = cuttlefish::dispatch::PlanDispatch(kRole, host, argc, argv,
                                                 environ);
  if (!plan) {
    std::fprintf(stderr, "cuttlefish-virtuallte %s dispatcher: ERROR: %s\n",
                 program, plan.error().c_str());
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
               "%s: %s\n",
               program, plan->path.c_str(), std::strerror(error));
  return 1;
}
