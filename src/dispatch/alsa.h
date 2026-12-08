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

#include <string>
#include <string_view>

#include "tl/expected.hpp"

// ALSA PCM names an activation may give as audio_device, and the card they
// select. The accepted forms are those the validated build's sandbox
// accepted (patches/reference/process_sandboxer.diff, alsa_device.h): "hw:"
// or "plughw:", the card (index, id, or CARD=<index or id>), then optionally
// the device (",<n>" or ",DEV=<n>"). Sound servers and other plugins
// ("default", "pulse", "dmix", ...) are refused: they do not name one card,
// so two instances could not be kept off the same one.
namespace cuttlefish::dispatch {

struct AlsaName {
  std::string card;  // index or id, as written, without "CARD="
  int device = 0;
};

// Syntax only; the card need not exist.
tl::expected<AlsaName, std::string> ParseAlsaName(std::string_view name);

struct AlsaCard {
  int index = 0;
  // The card's id (<proc>/asound/card<index>/id): the same for every name
  // of the card, and stable across a re-plug that changes its index.
  std::string id;
};

// The card of `name`, looked up under <proc_dir>/asound: an index through
// card<index>/id, an id through the symbolic link <id> -> card<index>.
tl::expected<AlsaCard, std::string> ResolveAlsaCard(std::string_view name,
                                                    const std::string& proc_dir);

}  // namespace cuttlefish::dispatch
