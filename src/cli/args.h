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

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tl/expected.hpp"

// The command line of cvd-virtuallte: its own options and the cvd flags it
// passes through (docs/operations.md, "Passing flags to cvd").
namespace cuttlefish::cli {

// Which cvd command a passed-through flag goes to.
enum class Passthrough { kLaunch, kStop, kRestart, kRemove };

// Checks every flag the user gave for cvd. Accepted: only the allow-list of
// `kind`, as --name=value, or for a boolean --name, --noname,
// --name=true|false. Refused: anything else, with the reason, in particular
// the flags cvd-virtuallte sets itself and those that would defeat its
// checks. The flags are passed to cvd as given.
tl::expected<void, std::string> CheckPassthrough(
    Passthrough kind, const std::vector<std::string>& flags);

// The names of the allow-list of `kind`, for messages and docs.
std::string AllowedFlags(Passthrough kind);

// The instance number: a decimal number from 1 to kMaxInstance, without
// leading zeros.
std::optional<int> ParseInstance(std::string_view text);

// Takes "--<name>=<value>" or "--<name> <value>" at args[*i]; advances *i
// past what it took. nullopt when args[*i] is not that option; an error
// when the value is missing or empty.
tl::expected<std::optional<std::string>, std::string> TakeOption(
    const std::vector<std::string>& args, size_t* i, std::string_view name);

}  // namespace cuttlefish::cli
