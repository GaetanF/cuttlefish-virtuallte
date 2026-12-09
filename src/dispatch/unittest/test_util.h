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

#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "dispatch/farm.h"

// Helpers of the dispatcher tests. They run unprivileged, in a fresh
// directory under /tmp, whose ancestors (/ and /tmp) are root's, as the call
// state socket's directory rules require.
namespace cuttlefish::dispatch::testing {

class TempDir {
 public:
  TempDir() {
    char templ[] = "/tmp/cfvl-dispatch-XXXXXX";
    if (mkdtemp(templ) == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = templ;
  }
  ~TempDir() {
    // Farms have read-only directories: make every directory writable
    // first (links are not followed).
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(path_, ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
      if (it->is_directory(ec) && !it->is_symlink(ec)) {
        chmod(it->path().c_str(), 0700);
      }
    }
    chmod(path_.c_str(), 0700);
    ec.clear();
    std::filesystem::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

inline void WriteFile(const std::string& path, const std::string& content,
                      mode_t mode = 0644) {
  std::filesystem::create_directories(
      std::filesystem::path(path).parent_path());
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
    if (!out) {
      throw std::runtime_error("cannot write " + path);
    }
  }
  if (chmod(path.c_str(), mode) != 0) {
    throw std::runtime_error("cannot chmod " + path);
  }
}

inline std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

inline void MakeDir(const std::string& path, mode_t mode) {
  std::filesystem::create_directories(path);
  if (chmod(path.c_str(), mode) != 0) {
    throw std::runtime_error("cannot chmod " + path);
  }
}

inline void Symlink(const std::string& target, const std::string& link) {
  std::filesystem::create_directories(
      std::filesystem::path(link).parent_path());
  std::filesystem::create_symlink(target, link);
}

// farm.json for a farm mirroring `official_root`, as the generator writes
// it: the official binaries' current stamps (a placeholder for a missing
// one) and this build's version. `fingerprint` must be the farm directory's
// name.
inline std::string FarmJsonFor(const std::string& official_root,
                               const std::string& fingerprint = "farm") {
  Farm farm;
  farm.official_root = official_root;
  farm.host_package = official_root;
  farm.fingerprint = fingerprint;
  farm.virtuallte_version = kVirtualLteVersion;
  farm.cuttlefish_base_version = "1.57.15";
  for (const char* program : kStampedPrograms) {
    auto stamp = StampFile(official_root + "/bin/" + program);
    farm.official_binaries[program] =
        stamp ? *stamp : FileStamp{"/nonexistent", "0", 0, 0};
  }
  return FarmJson(farm);
}

// A hand-made farm's metadata: farm.json and the in-use file.
inline void WriteFarmMetadata(const std::string& farm,
                              const std::string& official_root) {
  // A farm is named after its fingerprint.
  WriteFile(farm + "/.cfvl/farm.json",
            FarmJsonFor(official_root,
                        std::filesystem::path(farm).filename().string()));
  std::filesystem::remove(farm + "/.cfvl/inuse");
  WriteFile(farm + "/.cfvl/inuse", "", 0400);
}

// A complete instance configuration for instance `n`, as assemble_cvd
// writes the keys the manifest lists.
inline std::string ConfigJson(int n, bool enable_audio = true,
                              const std::string& drop_key = "") {
  std::string instance = "\"modem_simulator_host_id\": " +
                         std::to_string(1000 + n) +
                         ", \"ril_ipaddr\": \"192.168.97.2\", "
                         "\"ril_prefixlen\": 30, "
                         "\"ril_gateway\": \"192.168.97.1\", "
                         "\"ril_dns\": \"8.8.8.8\", "
                         "\"enable_modem_simulator\": true, "
                         "\"modem_simulator_instance_number\": 1, "
                         "\"enable_audio\": " +
                         std::string(enable_audio ? "true" : "false");
  if (!drop_key.empty()) {
    const std::string needle = "\"" + drop_key + "\": ";
    const size_t at = instance.find(needle);
    const size_t end = instance.find(", ", at);
    instance.erase(at, end == std::string::npos ? std::string::npos
                                                : end - at + 2);
    if (!instance.empty() && instance.back() == ' ') {
      instance.erase(instance.size() - 2);
    }
  }
  return "{\"root_dir\": \"/tmp/cf\", \"instances\": {\"" +
         std::to_string(n) + "\": {" + instance + "}}}";
}

}  // namespace cuttlefish::dispatch::testing
