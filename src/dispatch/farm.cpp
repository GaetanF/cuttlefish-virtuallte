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

#include "dispatch/farm.h"

#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <string_view>

#include "dispatch/files.h"
#include "dispatch/json.h"

namespace cuttlefish::dispatch {
namespace {

constexpr char kFix[] =
    ". Fix: regenerate the farm with the cuttlefish-virtuallte tools";

}  // namespace

tl::expected<Farm, std::string> ParseFarmJson(const std::string& path,
                                              std::string_view text) {
  auto doc = json::Parse(text);
  if (!doc) {
    return tl::unexpected(path + ": invalid JSON: " + doc.error() + kFix);
  }
  if (!doc->is_object()) {
    return tl::unexpected(path + ": must be a JSON object" + kFix);
  }
  Farm farm;
  bool has_schema = false;
  bool has_root = false;
  bool has_fingerprint = false;
  for (const auto& [key, value] : doc->members()) {
    if (key == "schema") {
      if (!value.is_integer() || value.as_integer() != kFarmSchema) {
        return tl::unexpected(path + ": schema must be " +
                              std::to_string(kFarmSchema) +
                              ", the only version this dispatcher reads" +
                              kFix);
      }
      has_schema = true;
    } else if (key == "official_root") {
      if (!value.is_string() || value.as_string().empty() ||
          value.as_string()[0] != '/') {
        return tl::unexpected(path +
                              ": official_root must be an absolute path" +
                              kFix);
      }
      farm.official_root = value.as_string();
      has_root = true;
    } else if (key == "fingerprint") {
      if (!value.is_string() || value.as_string().empty()) {
        return tl::unexpected(path +
                              ": fingerprint must be a non-empty string" +
                              kFix);
      }
      farm.fingerprint = value.as_string();
      has_fingerprint = true;
    } else {
      return tl::unexpected(path + ": unknown key \"" + key +
                            "\" (known: schema, official_root, fingerprint)" +
                            kFix);
    }
  }
  if (!has_schema || !has_root || !has_fingerprint) {
    return tl::unexpected(
        path + ": schema, official_root and fingerprint are all required" +
        kFix);
  }
  return farm;
}

tl::expected<Farm, std::string> LocateFarm(const char* argv0) {
  if (argv0 == nullptr || std::strchr(argv0, '/') == nullptr) {
    return tl::unexpected(
        std::string("cannot locate the farm: argv[0] (\"") +
        (argv0 ? argv0 : "") +
        "\") has no directory. The dispatcher must be started as "
        "<farm>/bin/<name>, as run_cvd does from the farm given to cvd "
        "create --host_path");
  }
  const std::string invoked(argv0);
  const std::string bin = invoked.substr(0, invoked.rfind('/'));
  char resolved[PATH_MAX];
  if (realpath(bin.empty() ? "/" : bin.c_str(), resolved) == nullptr) {
    return tl::unexpected("cannot locate the farm: " + bin + ": " +
                          std::strerror(errno));
  }
  std::string bin_dir(resolved);
  const size_t slash = bin_dir.rfind('/');
  if (slash == std::string::npos || bin_dir.substr(slash) != "/bin") {
    return tl::unexpected("cannot locate the farm: the dispatcher was "
                          "started as " + invoked + ", whose directory " +
                          bin_dir + " is not a farm's bin/");
  }
  const std::string root = slash == 0 ? "/" : bin_dir.substr(0, slash);
  const std::string path = root + "/.cfvl/farm.json";
  auto text = ReadSmallFile(path, 64 * 1024);
  if (!text) {
    return tl::unexpected(path + ": " + text.error() +
                          ". The dispatcher runs only from a farm, which "
                          "carries this file" + kFix);
  }
  auto farm = ParseFarmJson(path, *text);
  if (!farm) {
    return tl::unexpected(farm.error());
  }
  farm->root = root;
  if (realpath(farm->official_root.c_str(), resolved) == nullptr) {
    return tl::unexpected(path + ": official_root " + farm->official_root +
                          ": " + std::strerror(errno) + kFix);
  }
  farm->official_root = resolved;
  if (farm->official_root == farm->root) {
    return tl::unexpected(path + ": official_root is the farm itself" + kFix);
  }
  // Another farm's binaries would be dispatchers too: each would execute
  // the next, or itself again, forever.
  struct stat st {};
  if (lstat((farm->official_root + "/.cfvl/farm.json").c_str(), &st) == 0) {
    return tl::unexpected(path + ": official_root " + farm->official_root +
                          " is a farm (it has .cfvl/farm.json), not the "
                          "official host tools" + kFix);
  }
  return farm;
}

tl::expected<std::string, std::string> OfficialBinary(const Farm& farm,
                                                      const std::string& name) {
  const std::string path = farm.official_root + "/bin/" + name;
  char resolved[PATH_MAX];
  struct stat st {};
  if (realpath(path.c_str(), resolved) == nullptr ||
      stat(resolved, &st) != 0) {
    return tl::unexpected("the official " + name + " (" + path + "): " +
                          std::strerror(errno) + kFix);
  }
  if (!S_ISREG(st.st_mode)) {
    return tl::unexpected("the official " + name + " (" + path +
                          ") is not a regular file" + kFix);
  }
  if (access(resolved, X_OK) != 0) {
    return tl::unexpected("the official " + name + " (" + path +
                          ") is not executable: " + std::strerror(errno) +
                          kFix);
  }
  char self[PATH_MAX];
  if (realpath("/proc/self/exe", self) != nullptr &&
      std::strcmp(self, resolved) == 0) {
    return tl::unexpected("the official " + name + " (" + path +
                          ") is this dispatcher" + kFix);
  }
  return path;
}

}  // namespace cuttlefish::dispatch
