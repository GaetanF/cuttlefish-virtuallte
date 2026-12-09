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

// cuttlefish-virtuallte-sync [--wait=<seconds>]: makes the lock files match
// the activation files (src/dispatch/sync.h, docs/activation.md). Root
// only. Prints what it did on stdout, each problem and warning on stderr.
// Exit status: SyncStatus (0 done, 1 invalid activation, 2 blocked by a
// running instance, 3 system error, 4 another sync kept running, 5 not
// root), or 64 on a usage error.

#include <sys/resource.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "dispatch/host.h"
#include "dispatch/locks.h"
#include "dispatch/sync.h"

#ifdef CFVL_DISPATCH_TEST_SEAMS
#include "dispatch/test_host.h"
#endif

namespace {

constexpr int kUsage = 64;

int Usage() {
  std::fprintf(
      stderr,
      "usage: %s [--wait=<seconds>]\n"
      "Creates, updates and removes the lock files under "
      "/run/cuttlefish-virtuallte/locks to match the activation files "
      "/etc/cuttlefish-virtuallte/instance-<N>.conf. Run as root.\n"
      "  --wait=<seconds>  how long to wait for another sync (default 30)\n"
      "Exit status: 0 done; 1 an activation file is invalid; 2 a running "
      "instance blocks the change; 3 system error; 4 another sync kept "
      "running; 5 not root (1-2, 4-5: nothing changed).\n",
      cuttlefish::dispatch::kSyncToolName);
  return kUsage;
}

// Raises the soft RLIMIT_NOFILE to the hard limit, or to fs.nr_open when
// the hard limit is above it (setrlimit refuses more). A failure is
// reported, and the sync goes on with the limit it has.
void RaiseDescriptorLimit() {
  struct rlimit limit {};
  if (getrlimit(RLIMIT_NOFILE, &limit) != 0 ||
      limit.rlim_cur == limit.rlim_max) {
    return;
  }
  rlim_t want = limit.rlim_max;
  if (FILE* f = std::fopen("/proc/sys/fs/nr_open", "re")) {
    unsigned long long nr_open = 0;
    if (std::fscanf(f, "%llu", &nr_open) == 1 && nr_open < want) {
      want = static_cast<rlim_t>(nr_open);
    }
    std::fclose(f);
  }
  if (want <= limit.rlim_cur) {
    return;
  }
  const rlim_t had = limit.rlim_cur;
  limit.rlim_cur = want;
  if (setrlimit(RLIMIT_NOFILE, &limit) != 0) {
    const int error = errno;
    std::fprintf(stderr,
                 "%s: WARNING: cannot raise the open-file limit from %llu to "
                 "%llu: %s; a host with many instances may run out of file "
                 "descriptors (status 3, nothing changed)\n",
                 cuttlefish::dispatch::kSyncToolName,
                 static_cast<unsigned long long>(had),
                 static_cast<unsigned long long>(want), std::strerror(error));
  }
}

}  // namespace

int main(int argc, char** argv) {
  using cuttlefish::dispatch::kSyncToolName;
  cuttlefish::dispatch::SyncOptions options;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    constexpr std::string_view kWait = "--wait=";
    if (arg.substr(0, kWait.size()) != kWait) {
      return Usage();
    }
    const std::string value(arg.substr(kWait.size()));
    char* end = nullptr;
    const long seconds = std::strtol(value.c_str(), &end, 10);
    if (value.empty() || *end != '\0' || seconds < 0 || seconds > 3600) {
      return Usage();
    }
    options.wait_seconds = static_cast<int>(seconds);
  }
  // The sync keeps every lock file it examines open until it ends (about
  // four per instance): it may use all the descriptors it is allowed. Out of
  // descriptors, it stops with nothing changed (status 3).
  RaiseDescriptorLimit();
#ifdef CFVL_DISPATCH_TEST_SEAMS
  const auto host = cuttlefish::dispatch::TestHostFromEnvironment();
#else
  const auto host = cuttlefish::dispatch::ReleaseHost();
#endif
  const auto result = cuttlefish::dispatch::SyncLocks(host, options);
  for (const std::string& change : result.changes) {
    std::printf("%s: %s\n", kSyncToolName, change.c_str());
  }
  for (const std::string& warning : result.warnings) {
    std::fprintf(stderr, "%s: WARNING: %s\n", kSyncToolName, warning.c_str());
  }
  for (const std::string& problem : result.problems) {
    std::fprintf(stderr, "%s: ERROR: %s\n", kSyncToolName, problem.c_str());
  }
  return static_cast<int>(result.status);
}
