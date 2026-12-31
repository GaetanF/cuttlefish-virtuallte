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

#include <optional>
#include <string>
#include <string_view>

#include "tl/expected.hpp"

// Writing activation files (docs/activation.md, "Activation file").
namespace cuttlefish::cli {

struct ActivationRequest {
  int instance = 0;
  std::string user;
  std::string mbim_device;
  std::string audio_socket;  // one of the two
  std::string audio_device;
  bool sandbox = true;
  bool allow_unqualified_host = false;
};

// The activation file's text (docs/activation.md, "Activation file").
std::string FormatActivation(const ActivationRequest& request);

// Writes <dir>/<name> whole or not at all: a temporary file in `dir`
// (.<name>.tmp-XXXXXX), owned uid:gid with `mode`, written, fsync'ed, then
// renamed over <dir>/<name>, and `dir` fsync'ed. On any failure the
// temporary file is removed and <dir>/<name> is as it was.
tl::expected<void, std::string> WriteFileAtomically(const std::string& dir,
                                                    const std::string& name,
                                                    std::string_view content,
                                                    mode_t mode, uid_t uid,
                                                    gid_t gid);

// Removes <dir>/<name> and fsyncs `dir`. A missing file is not an error.
tl::expected<void, std::string> RemoveFileDurably(const std::string& dir,
                                                  const std::string& name);

// The bytes of a regular file, nullopt when it does not exist.
tl::expected<std::optional<std::string>, std::string> ReadIfExists(
    const std::string& path);

}  // namespace cuttlefish::cli
