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

// Test builds only (CFVL_DISPATCH_TEST_SEAMS): the paths, owners, groups and
// user names come from CFVL_TEST_* variables, so that the tests run against
// a fake /etc, /run, /dev, /proc and installation prefix. Release builds do
// not include this file.
#ifndef CFVL_DISPATCH_TEST_SEAMS
#error "test_host.h is for the test builds only"
#endif

#include <cstdlib>
#include <optional>
#include <string>

#include "dispatch/debversion.h"
#include "dispatch/host.h"

namespace cuttlefish::dispatch {

inline Host TestHostFromEnvironment() {
  Host host = ReleaseHost();
  auto get = [](const char* name) -> const char* { return std::getenv(name); };
  if (const char* v = get("CFVL_TEST_ETC_DIR")) host.etc_dir = v;
  if (const char* v = get("CFVL_TEST_RUN_DIR")) host.run_dir = v;
  if (const char* v = get("CFVL_TEST_PREFIX")) host.prefix = v;
  if (const char* v = get("CFVL_TEST_DEV_DIR")) host.dev_dir = v;
  if (const char* v = get("CFVL_TEST_ERROR_DELAY_MS")) {
    host.error_delay_ms = std::atoi(v);
  }
  if (const char* v = get("CFVL_TEST_PROC_DIR")) host.proc_dir = v;
  if (const char* v = get("CFVL_TEST_SYS_DIR")) host.sys_dir = v;
  if (const char* v = get("CFVL_TEST_PROC_LOCKS")) host.proc_locks = v;
  if (const char* v = get("CFVL_TEST_ETC_OWNER")) host.etc_owner = std::atoi(v);
  if (const char* v = get("CFVL_TEST_RUN_OWNER")) host.run_owner = std::atoi(v);
  if (const char* v = get("CFVL_TEST_ROOT_GID")) host.root_gid = std::atoi(v);
  if (const char* v = get("CFVL_TEST_GROUP_GID")) {
    const gid_t gid = static_cast<gid_t>(std::atoi(v));
    host.group_id = [gid]() -> std::optional<gid_t> { return gid; };
  }
  if (const char* v = get("CFVL_TEST_USER_NAME")) {
    const std::string name = v;
    host.user_name = [name](uid_t) -> std::optional<std::string> {
      return name;
    };
    host.user_info = [name](const std::string& wanted) {
      UserInfo info;
      info.exists = info.in_group = wanted == name;
      return info;
    };
  }
  // The installed cuttlefish-base version; CFVL_TEST_BASE_VERSION_ERROR
  // makes it unknown, with that text as the reason.
  if (const char* v = get("CFVL_TEST_BASE_VERSION")) {
    const std::string version = v;
    host.base_version =
        [version]() -> tl::expected<std::string, std::string> {
      return version;
    };
  }
  if (const char* v = get("CFVL_TEST_BASE_VERSION_ERROR")) {
    const std::string why = v;
    host.base_version = [why]() -> tl::expected<std::string, std::string> {
      return tl::unexpected(why);
    };
  }
  // Or ask a stand-in for dpkg-query, as the release build asks dpkg-query,
  // with CFVL_TEST_DPKG_QUERY_TIMEOUT_MS as its time bound.
  if (const char* v = get("CFVL_TEST_DPKG_QUERY")) {
    DpkgQuery query;
    query.program = v;
    if (const char* t = get("CFVL_TEST_DPKG_QUERY_TIMEOUT_MS")) {
      query.timeout_ms = std::atoi(t);
    }
    host.base_version = [query]() { return RunDpkgQuery(query); };
  }
  return host;
}

}  // namespace cuttlefish::dispatch
