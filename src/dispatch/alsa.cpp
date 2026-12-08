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

#include "dispatch/alsa.h"

#include <unistd.h>

#include <array>
#include <charconv>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace cuttlefish::dispatch {
namespace {

constexpr int kMaxCards = 32;  // SNDRV_CARDS
constexpr int kMaxDevices = 32;

bool ConsumePrefix(std::string_view& s, std::string_view prefix) {
  if (s.substr(0, prefix.size()) != prefix) {
    return false;
  }
  s.remove_prefix(prefix.size());
  return true;
}

bool ParseInt(std::string_view s, int& out) {
  if (s.empty()) {
    return false;
  }
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc() && ptr == s.data() + s.size();
}

bool IsCardId(std::string_view id) {
  if (id.empty() || id.size() > 16) {
    return false;
  }
  for (char c : id) {
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9');
    if (!(alnum || c == '_' || c == '-')) {
      return false;
    }
  }
  return true;
}

}  // namespace

tl::expected<AlsaName, std::string> ParseAlsaName(std::string_view name) {
  std::string_view rest = name;
  if (!ConsumePrefix(rest, "hw:") && !ConsumePrefix(rest, "plughw:")) {
    return tl::unexpected(std::string(
        "only hw:<card>[,<device>] and plughw:<card>[,<device>] are "
        "supported"));
  }
  std::vector<std::string_view> parts;
  while (true) {
    const size_t comma = rest.find(',');
    parts.push_back(rest.substr(0, comma));
    if (comma == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(comma + 1);
  }
  if (parts.size() > 2) {
    return tl::unexpected(std::string(
        "expected <card>[,<device>]; subdevices are not supported"));
  }
  std::string_view card = parts[0];
  ConsumePrefix(card, "CARD=");
  AlsaName result;
  int index = 0;
  if (ParseInt(card, index)) {
    if (index < 0 || index >= kMaxCards) {
      return tl::unexpected("no such card: " + std::string(card));
    }
  } else if (!IsCardId(card)) {
    return tl::unexpected("invalid card: \"" + std::string(card) + "\"");
  }
  result.card = std::string(card);
  if (parts.size() == 2) {
    std::string_view device = parts[1];
    ConsumePrefix(device, "DEV=");
    if (!ParseInt(device, result.device) || result.device < 0 ||
        result.device >= kMaxDevices) {
      return tl::unexpected("invalid device: \"" + std::string(parts[1]) +
                            "\"");
    }
  }
  return result;
}

tl::expected<AlsaCard, std::string> ResolveAlsaCard(
    std::string_view name, const std::string& proc_dir) {
  auto parsed = ParseAlsaName(name);
  if (!parsed) {
    return tl::unexpected(parsed.error());
  }
  const std::string asound = proc_dir + "/asound/";
  AlsaCard card;
  if (!ParseInt(parsed->card, card.index)) {
    const std::string link = asound + parsed->card;
    std::array<char, 64> target{};
    const ssize_t size =
        readlink(link.c_str(), target.data(), target.size() - 1);
    std::string_view dir(target.data(), size > 0 ? size : 0);
    if (!ConsumePrefix(dir, "card") || !ParseInt(dir, card.index) ||
        card.index < 0 || card.index >= kMaxCards) {
      return tl::unexpected("no sound card with id \"" + parsed->card +
                            "\" (" + link + ")");
    }
  }
  const std::string id_file =
      asound + "card" + std::to_string(card.index) + "/id";
  std::ifstream in(id_file);
  if (!in || !std::getline(in, card.id) || !IsCardId(card.id)) {
    return tl::unexpected("no sound card " + std::to_string(card.index) +
                          " (" + id_file + ")");
  }
  return card;
}

}  // namespace cuttlefish::dispatch
