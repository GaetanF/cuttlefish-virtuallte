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

#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>

#include "dispatch/farm.h"
#include "farm/farm_host.h"
#include "tl/expected.hpp"

// The farm generator (docs/farm.md): the private host-tools directory a
// VirtualLTE cvd group is created with (cvd create --host_path=<farm>).
//
// A farm mirrors a fetched host package as cvd itself would see it after its
// own substitution (v1.57.15 cvd/fetch/substitute.cc), with two changes: no
// etc/debian_substitution_marker, so that cvd substitutes nothing but
// bin/cvdalloc in it, and bin/modem_simulator and bin/webRTC leading to our
// dispatchers. It is named after a fingerprint of everything it was made
// from, made in a temporary directory, renamed into place, and never
// changed by the generator afterwards.
namespace cuttlefish::farm {

inline constexpr char kMarkerPath[] = "etc/debian_substitution_marker";
// What cvd fetch (v1.57.15) writes at the top of the directory that gets
// the host package, besides the host package: fetcher_config.json
// (fetch_cvd.cc SaveConfig), fetch.log (GetFetchLogsFileName), the target's
// otatools/, test_suites/ and chromeos/ (target_directories.cc), and the
// archive kept by --keep_downloaded_archives (host_package.cc). None is a
// host tool, and cvd reads none from --host_path: a farm leaves them out,
// and its fingerprint does not depend on them.
inline constexpr std::string_view kFetchOutputs[] = {
    "fetcher_config.json", "fetch.log",  "otatools",
    "test_suites",         "chromeos",   "cvd-host_package.tar.gz"};
bool IsFetchOutput(std::string_view top_level_name);
// In a farm: the text its fingerprint hashes, one input per line, so that
// verify can name what changed.
inline constexpr char kFarmInputsPath[] = ".cfvl/inputs";
// The largest farm.json or inputs file read back.
inline constexpr size_t kMaxMetadataSize = 64 * 1024 * 1024;
// In the farms directory: create holds it shared, gc exclusively.
inline constexpr char kFarmsLockName[] = ".lock";

struct Entry {
  enum class Kind { kDir, kLink };
  Kind kind = Kind::kDir;
  std::string target;  // links: the target, written as is
};

struct Plan {
  std::string host_package;  // canonical
  std::string common_dir;    // canonical
  // The host package has etc/debian_substitution_marker: cvd substitutes
  // "all" of cuttlefish-common in it, and so does the farm.
  bool marker = false;
  // Relative path -> entry, parents before children. Without .cfvl/.
  std::map<std::string, Entry> entries;
  // The entries cvd's substitution made links into cuttlefish-common.
  std::set<std::string> substituted;
  dispatch::Farm farm;    // what farm.json records (root unset)
  std::string farm_json;  // its text
  std::string fingerprint_input;  // the text the fingerprint hashes
};

// What the farm for `host_package` must be, and its fingerprint.
tl::expected<Plan, std::string> PlanFarm(const FarmHost& host,
                                         const std::string& host_package);

// The mode of a farm directory, by relative path ("" is the farm): bin/ is
// writable by its owner, because cvd replaces bin/cvdalloc in it at every
// start; every other directory is read-only.
mode_t FarmDirMode(const std::string& rel);

// Whether the farm at `path` is exactly what `plan` describes. Tolerated:
// leftovers of cvd's bin/cvdalloc replacement (bin/cvdalloc.tmp_* links).
// The error names the first difference.
tl::expected<void, std::string> VerifyFarm(const Plan& plan,
                                           const std::string& path);

struct Created {
  std::string path;
  bool reused = false;    // the farm existed and was verified
  bool replaced = false;  // it existed, differed, was unused, and was remade
};

// Makes (or reuses) the farm for `host_package` under `farms_dir`.
tl::expected<Created, std::string> CreateFarm(const FarmHost& host,
                                              const std::string& farms_dir,
                                              const std::string& host_package);

// Checks an existing farm, as a group would run from it now
// (cuttlefish-virtuallte-farm verify): made by this version, named after
// its fingerprint, the official modem_simulator and webRTC still the files
// it was made for, both dispatcher entries intact and no substitution
// marker, every input of its fingerprint unchanged (the host package and
// cuttlefish-common re-read), and every entry as it was made. Reads only.
// The error names the first difference and the fix.
tl::expected<void, std::string> VerifyExistingFarm(const FarmHost& host,
                                                   const std::string& farm);

struct Refreshed {
  std::string path;
  bool changed = false;  // false: it already was what this host needs
  // An old copy left in the farms directory (gc removes it), or empty.
  std::string leftover;
};

// Called at each stage of a refresh: "built" (the new copy is made, the
// group's farm is still the old one) and "exchanged" (the new copy is in
// place, the old one not yet removed). For fault injection in tests.
using RefreshHook = std::function<void(std::string_view stage)>;

// Refreshes the farm `farm` of a stopped group in place (cvd-virtuallte
// refresh, docs/farm.md "Refresh"): planned again from the host package
// its farm.json records, with the installed cuttlefish-virtuallte and
// cuttlefish-base (a cuttlefish-base outside the Cuttlefish line is
// refused, as by create). The farm keeps its path, the one its group was
// created with; farm.json records that name when it is no longer the
// fingerprint. Refused while any program holds the farm (its in-use file
// cannot be locked exclusively). The new copy is built beside it and
// exchanged with it in one renameat2(RENAME_EXCHANGE): a crash leaves the
// old farm or the new one, each complete, never a mix.
tl::expected<Refreshed, std::string> RefreshFarm(const FarmHost& host,
                                                 const std::string& farms_dir,
                                                 const std::string& farm,
                                                 const RefreshHook& hook = {});

// Makes `farms_dir` (and its parent, the cuttlefish-virtuallte directory)
// when missing, mode 0700, and checks both are real directories of this
// user that nobody else may write. Its canonical path.
tl::expected<std::string, std::string> PrepareFarmsDir(
    const std::string& farms_dir, bool create);

// A farm directory's name: 64 lowercase hexadecimal digits.
bool IsFingerprintName(std::string_view name);

}  // namespace cuttlefish::farm
