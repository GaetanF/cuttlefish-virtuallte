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

#include <cstddef>
#include <string>

#include "tl/expected.hpp"

namespace cuttlefish::dispatch {

// The contents of a regular file of at most `max_size` bytes, read through a
// close-on-exec descriptor. The error is the reason alone, without the path.
tl::expected<std::string, std::string> ReadSmallFile(const std::string& path,
                                                     size_t max_size);

}  // namespace cuttlefish::dispatch
