/*
 * Copyright (C) 2017 The Android Open Source Project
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

// The functions of cuttlefish/common/libs/utils/files.h that the modem calls,
// copied unchanged from files.cpp of Cuttlefish v1.57.15. The rest of
// files.cpp is not built: it would pull most of cuttlefish/common/libs/utils.

#include "cuttlefish/common/libs/utils/files.h"

#include <sys/stat.h>

#include <string>
#include <string_view>

#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

#include "cuttlefish/posix/realpath.h"
#include "cuttlefish/result/result.h"

namespace cuttlefish {

bool FileHasContent(const std::string& path) { return FileSize(path) > 0; }

std::string AbsolutePath(std::string_view path) {
  if (path.empty()) {
    return {};
  }
  if (path[0] == '/') {
    return std::string(path);
  }

  Result<std::string> real_cwd = RealPath(".");
  if (!real_cwd.has_value()) {
    LOG(WARNING) << "Could not get real path for current directory \".\": "
                 << real_cwd.error();
    return {};
  }
  return absl::StrCat(*real_cwd, "/", path);
}

off_t FileSize(const std::string& path) {
  struct stat st{};
  if (stat(path.c_str(), &st) == -1) {
    return 0;
  }
  return st.st_size;
}

}  // namespace cuttlefish
