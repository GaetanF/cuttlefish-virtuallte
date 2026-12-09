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

#include <functional>
#include <string>
#include <string_view>

#include "tl/expected.hpp"

// Debian package versions, and the installed cuttlefish-base against the
// Cuttlefish line this build is for (docs/compatibility.md, "The Cuttlefish
// line").
namespace cuttlefish::dispatch {

struct Manifest;

// Compares two Debian versions as dpkg does ([epoch:]upstream[-revision];
// "~" sorts before everything, even the end). Negative, zero or positive as
// a < b, a == b, a > b; an error when either is not a valid version.
tl::expected<int, std::string> CompareDebianVersions(std::string_view a,
                                                     std::string_view b);

// How DpkgBaseVersion runs dpkg-query: the program, how long it may take
// and how much it may write. Past either bound it is killed and the version
// is not known (an error naming the bound): the dispatchers then refuse.
struct DpkgQuery {
  std::string program = "/usr/bin/dpkg-query";
  int timeout_ms = 5000;
  size_t max_output = 4096;
};

// The installed cuttlefish-base version, or why it is not known: what
// dpkg-query -W -f='${db:Status-Status} ${Version}' cuttlefish-base says,
// "installed <version>" only. RunDpkgQuery(DpkgQuery()).
tl::expected<std::string, std::string> DpkgBaseVersion();

// The same with `query`'s program and bounds (the tests run stand-ins).
tl::expected<std::string, std::string> RunDpkgQuery(const DpkgQuery& query);

// The version range of the manifest's Cuttlefish line, as text:
// ">= 1.57.15~, << 1.58~".
std::string BaseLine(const Manifest& manifest);

// Whether `installed` (DpkgBaseVersion's answer) is within the manifest's
// line: base_min_version <= installed < base_below_version. Anything else,
// an unknown version included, is an error naming the installed version and
// the line. allow_unqualified_host does not change this.
tl::expected<std::string, std::string> CheckBaseLine(
    const Manifest& manifest,
    const tl::expected<std::string, std::string>& installed);

}  // namespace cuttlefish::dispatch
