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

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dispatch/json.h"
#include "tl/expected.hpp"

// The host-artifact compatibility manifest, <prefix>/compat/manifest.json,
// and the checks made against it before an activated instance runs our
// binaries (docs/compatibility.md).
namespace cuttlefish::dispatch {

inline constexpr int kManifestSchema = 1;

// The official files whose SHA-256 identify a host build, in this order.
inline constexpr const char* kFingerprintFiles[] = {
    "assemble_cvd", "modem_simulator", "run_cvd", "webRTC"};

// The architecture name this binary was built for: "amd64" or "arm64".
std::string_view HostArch();

struct ConfigKey {
  std::string key;   // dotted path; "<id>" is the instance number
  std::string type;  // "string", "integer", "unsigned" or "boolean"
};

struct QualifiedHost {
  std::string arch;
  std::string cuttlefish_base;
  std::map<std::string, std::string> sha256;  // file name -> hex
};

struct Manifest {
  std::string upstream_tag;
  std::string upstream_commit;
  std::string base_min_version;
  std::string base_below_version;
  std::vector<QualifiedHost> qualified_hosts;
  // Program name ("modem_simulator", "webRTC") -> flag names, without
  // dashes.
  std::map<std::string, std::set<std::string>> argv_flags;
  // Reader ("modem_simulator", "webRTC", "dispatcher") -> keys it reads.
  std::map<std::string, std::vector<ConfigKey>> config_keys;
};

tl::expected<Manifest, std::string> ParseManifest(const std::string& path,
                                                  std::string_view text);
tl::expected<Manifest, std::string> LoadManifest(const std::string& path);

// Every argument after argv[0] must be "-<flag>=..." or "--<flag>=..." (or
// without "=") with a flag run_cvd passes to `program`.
tl::expected<void, std::string> CheckArgvFlags(const Manifest& manifest,
                                               const std::string& program,
                                               int argc, char** argv);

// Every key `reader` reads must be in `config` with its type.
tl::expected<void, std::string> CheckConfigKeys(const Manifest& manifest,
                                                const std::string& reader,
                                                const json::Value& config,
                                                const std::string& config_path,
                                                int instance);

// The value at a dotted key path, or nullptr.
const json::Value* FindKey(const json::Value& root, const std::string& key,
                           int instance);

struct HostFingerprint {
  std::vector<std::pair<std::string, std::string>> sha256;  // name -> hex
  // "assemble_cvd=<hex> modem_simulator=<hex> run_cvd=<hex> webRTC=<hex>"
  std::string Describe() const;
};

// SHA-256 of each kFingerprintFiles under <official_root>/bin.
tl::expected<HostFingerprint, std::string> ComputeHostFingerprint(
    const std::string& official_root);

// Whether a qualified host of `arch` has exactly these SHA-256.
bool IsQualified(const Manifest& manifest, std::string_view arch,
                 const HostFingerprint& fingerprint);

}  // namespace cuttlefish::dispatch
