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

// cuttlefish-virtuallte-farm: makes the farm a VirtualLTE cvd group is
// created with, and removes the farms no group uses (docs/farm.md).
//
//   cuttlefish-virtuallte-farm create --host-package <dir>
//       prints the farm's path: the --host_path of cvd create
//   cuttlefish-virtuallte-farm verify <farm>
//       checks the farm as a group would run from it now
//   cuttlefish-virtuallte-farm refresh <farm>
//       refreshes the farm of a stopped group in place (cvd-virtuallte
//       refresh, which also checks that the group is stopped)
//   cuttlefish-virtuallte-farm gc
//   cuttlefish-virtuallte-farm farms-dir
//   cuttlefish-virtuallte-farm detect-native <instance> [--farm <farm>]
//       whether an activated instance runs the official programs
//
// Exit status: 0 done (farm verified, nothing detected), 1 error (farm not
// as made), 3 gc did nothing because a farm is being created, 4 an
// activated instance runs native, 64 usage.

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "dispatch/farm.h"
#include "dispatch/files.h"
#include "dispatch/host.h"
#include "dispatch/native_detect.h"
#include "farm/farm_host.h"
#include "farm/gc.h"
#include "farm/generator.h"

#ifdef CFVL_DISPATCH_TEST_SEAMS
#include "dispatch/test_host.h"
#include "farm/test_farm_host.h"
#endif

namespace {

using cuttlefish::farm::FarmHost;

constexpr char kName[] = "cuttlefish-virtuallte-farm";

int Usage() {
  std::fprintf(stderr,
               "usage: %s create --host-package <dir>\n"
               "       %s verify <farm>\n"
               "       %s refresh <farm>\n"
               "       %s gc\n"
               "       %s farms-dir\n"
               "       %s detect-native <instance> [--farm <farm>]\n",
               kName, kName, kName, kName, kName, kName);
  return 64;  // EX_USAGE, as cvd-virtuallte and cuttlefish-virtuallte-sync
}

int Fail(const std::string& message) {
  std::fprintf(stderr, "%s: ERROR: %s\n", kName, message.c_str());
  return 1;
}

FarmHost HostFromEnvironment() {
#ifdef CFVL_DISPATCH_TEST_SEAMS
  return cuttlefish::farm::TestFarmHostFromEnvironment();
#else
  return cuttlefish::farm::ReleaseFarmHost();
#endif
}

cuttlefish::dispatch::Host DispatchHostFromEnvironment() {
#ifdef CFVL_DISPATCH_TEST_SEAMS
  return cuttlefish::dispatch::TestHostFromEnvironment();
#else
  return cuttlefish::dispatch::ReleaseHost();
#endif
}

}  // namespace

int main(int argc, char** argv) {
  // A farm belongs to the user who runs cvd: cvd replaces bin/cvdalloc in it
  // at every start, so it must be that user's, and root's would be of no
  // use to anyone else.
  if (getuid() == 0 || geteuid() == 0) {
    return Fail("refusing to run as root: a farm belongs to the user who "
                "runs cvd, who must be able to write its bin/. Fix: run it "
                "as that user");
  }
  if (argc < 2) {
    return Usage();
  }
  const std::string_view command = argv[1];
  auto farms_dir = cuttlefish::farm::FarmsDirFromEnvironment();

  if (command == "farms-dir") {
    if (argc != 2) {
      return Usage();
    }
    if (!farms_dir) {
      return Fail(farms_dir.error());
    }
    std::printf("%s\n", farms_dir->c_str());
    return 0;
  }

  if (command == "create") {
    std::string host_package;
    for (int i = 2; i < argc; ++i) {
      const std::string_view arg = argv[i];
      constexpr std::string_view kFlag = "--host-package";
      if (arg == kFlag && i + 1 < argc) {
        host_package = argv[++i];
      } else if (arg.substr(0, kFlag.size() + 1) == "--host-package=") {
        host_package = std::string(arg.substr(kFlag.size() + 1));
      } else {
        return Usage();
      }
    }
    if (host_package.empty()) {
      return Usage();
    }
    if (!farms_dir) {
      return Fail(farms_dir.error());
    }
    auto created = cuttlefish::farm::CreateFarm(HostFromEnvironment(),
                                                *farms_dir, host_package);
    if (!created) {
      return Fail(created.error());
    }
    std::printf("%s\n", created->path.c_str());
    return 0;
  }

  if (command == "verify") {
    if (argc != 3) {
      return Usage();
    }
    auto ok = cuttlefish::farm::VerifyExistingFarm(HostFromEnvironment(),
                                                   argv[2]);
    if (!ok) {
      return Fail(ok.error());
    }
    std::printf("%s: verified\n", argv[2]);
    return 0;
  }

  if (command == "refresh") {
    if (argc != 3) {
      return Usage();
    }
    if (!farms_dir) {
      return Fail(farms_dir.error());
    }
    cuttlefish::farm::RefreshHook hook;
#ifdef CFVL_DISPATCH_TEST_SEAMS
    // A crash at a stage of the refresh, for the tests.
    if (const char* stage = std::getenv("CFVL_TEST_REFRESH_CRASH_AT")) {
      const std::string at = stage;
      hook = [at](std::string_view reached) {
        if (reached == at) {
          _exit(75);
        }
      };
    }
#endif
    auto refreshed = cuttlefish::farm::RefreshFarm(
        HostFromEnvironment(), *farms_dir, argv[2], hook);
    if (!refreshed) {
      return Fail(refreshed.error());
    }
    std::printf("%s: %s\n", refreshed->path.c_str(),
                refreshed->changed ? "refreshed" : "already current");
    if (!refreshed->leftover.empty()) {
      std::fprintf(stderr, "%s: WARNING: old copy left: %s\n", kName,
                   refreshed->leftover.c_str());
    }
    return 0;
  }

  if (command == "detect-native") {
    // detect-native <instance> [--farm <farm>]: the farm's official_root is
    // where the official programs are (cuttlefish-common otherwise).
    if (argc != 3 && !(argc == 5 && std::string_view(argv[3]) == "--farm")) {
      return Usage();
    }
    std::vector<std::string> official_roots;
    if (argc == 5) {
      const std::string path =
          std::string(argv[4]) + "/" + cuttlefish::dispatch::kFarmJsonPath;
      auto text = cuttlefish::dispatch::ReadSmallFile(path, 64 * 1024);
      if (!text) {
        return Fail(path + ": " + text.error());
      }
      auto farm = cuttlefish::dispatch::ParseFarmJson(path, *text);
      if (!farm) {
        return Fail(farm.error());
      }
      official_roots.push_back(farm->official_root);
    }
    char* end = nullptr;
    const long instance = std::strtol(argv[2], &end, 10);
    if (*argv[2] == '\0' || *end != '\0' || instance <= 0 ||
        instance > 99999) {
      return Usage();
    }
    auto found = cuttlefish::dispatch::DetectNativeUnderActivation(
        DispatchHostFromEnvironment(), static_cast<int>(instance),
        official_roots);
    if (!found) {
      return Fail(found.error());
    }
    if (found->native) {
      std::fprintf(stderr, "%s: ERROR: %s\n", kName, found->message.c_str());
      return 4;
    }
    std::printf("%s\n", found->message.c_str());
    return 0;
  }

  if (command == "gc") {
    if (argc != 2) {
      return Usage();
    }
    if (!farms_dir) {
      return Fail(farms_dir.error());
    }
    auto report =
        cuttlefish::farm::CollectGarbage(HostFromEnvironment(), *farms_dir);
    if (!report) {
      return Fail(report.error());
    }
    if (report->busy) {
      std::fprintf(stderr,
                   "%s: gc skipped: a farm is being created (%s/%s is "
                   "held)\n",
                   kName, farms_dir->c_str(),
                   cuttlefish::farm::kFarmsLockName);
      return 3;
    }
    for (const std::string& name : report->removed) {
      std::printf("removed %s\n", name.c_str());
    }
    for (const auto& [name, why] : report->kept) {
      std::printf("kept %s: %s\n", name.c_str(), why.c_str());
    }
    return 0;
  }
  return Usage();
}
