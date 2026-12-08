//
// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "cuttlefish/host/commands/modem_simulator/at_redact.h"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace cuttlefish {
namespace {

constexpr std::string_view kMask = "***";
constexpr uint32_t kAllArguments = ~0u;
constexpr int kNoSsString = -1;

struct SecretCommand {
  std::string_view name;      // upper case, after the '+'
  uint32_t secret_arguments;  // bit i set: argument i is a secret
  int ss_string_argument;     // argument holding a supplementary service string
};

constexpr SecretCommand kSecretCommands[] = {
    {"CPIN", kAllArguments, kNoSsString},
    {"CPIN2", kAllArguments, kNoSsString},
    {"CLCK", 1u << 2, kNoSsString},
    {"CPWD", (1u << 1) | (1u << 2), kNoSsString},
    {"CPUC", 1u << 2, kNoSsString},
    {"CACM", 1u << 0, kNoSsString},
    {"CAMM", 1u << 1, kNoSsString},
    {"CUSD", 0, 1},
    // APDUs: VERIFY, CHANGE/ENABLE/DISABLE and UNBLOCK carry the PIN or PUK.
    {"CSIM", 1u << 1, kNoSsString},
    {"CGLA", 1u << 2, kNoSsString},
    {"CRSM", 1u << 5, kNoSsString},
    {"CRLA", 1u << 6, kNoSsString},
};

char Upper(char c) {
  return static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
}

bool IsBlank(char c) { return c == ' ' || c == '\t'; }

size_t SkipBlanks(std::string_view s, size_t pos) {
  while (pos < s.size() && IsBlank(s[pos])) ++pos;
  return pos;
}

bool IsBlankOnly(std::string_view s) { return SkipBlanks(s, 0) == s.size(); }

bool EqualsIgnoreCase(std::string_view s, std::string_view upper) {
  if (s.size() != upper.size()) return false;
  for (size_t i = 0; i < s.size(); ++i) {
    if (Upper(s[i]) != upper[i]) return false;
  }
  return true;
}

// Splits at `separator` characters that are outside double quotes. An
// unterminated quote runs to the end.
std::vector<std::string_view> SplitOutsideQuotes(std::string_view s,
                                                 char separator) {
  std::vector<std::string_view> parts;
  size_t start = 0;
  bool quoted = false;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '"') {
      quoted = !quoted;
    } else if (s[i] == separator && !quoted) {
      parts.push_back(s.substr(start, i - start));
      start = i + 1;
    }
  }
  parts.push_back(s.substr(start));
  return parts;
}

std::string Join(const std::vector<std::string>& parts, char separator) {
  std::string joined;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) joined += separator;
    joined += parts[i];
  }
  return joined;
}

enum class SsPasswords { kNone, kAll, kAllButFirst, kFirstOnly };

SsPasswords PasswordsOfServiceCode(std::string_view sc) {
  if (sc == "04" || sc == "042" || sc == "05" || sc == "052") {
    return SsPasswords::kAll;
  }
  // **03*<facility>*<old>*<new>*<new>#
  if (sc == "03") return SsPasswords::kAllButFirst;
  // *33*<password>*<basic service>#
  if (sc == "33" || sc == "330" || sc == "35" || sc == "353") {
    return SsPasswords::kFirstOnly;
  }
  return SsPasswords::kNone;
}

// `ss` is a supplementary service string: [*|#|**|##]<SC>*<SIA>*<SIB>*<SIC>#.
std::string RedactSsString(std::string_view ss) {
  size_t pos = 0;
  while (pos < ss.size() && pos < 2 && (ss[pos] == '*' || ss[pos] == '#')) {
    ++pos;
  }
  const size_t sc_start = pos;
  while (pos < ss.size() && std::isdigit(static_cast<unsigned char>(ss[pos]))) {
    ++pos;
  }
  const std::string_view sc = ss.substr(sc_start, pos - sc_start);
  const SsPasswords passwords = PasswordsOfServiceCode(sc);
  if (passwords == SsPasswords::kNone || pos >= ss.size() || ss[pos] != '*') {
    return std::string(ss);
  }
  const size_t params_start = pos + 1;
  size_t params_end = ss.find('#', params_start);
  if (params_end == std::string_view::npos) params_end = ss.size();

  std::vector<std::string> params;
  for (std::string_view param : SplitOutsideQuotes(
           ss.substr(params_start, params_end - params_start), '*')) {
    params.emplace_back(param);
  }
  for (size_t i = 0; i < params.size(); ++i) {
    const bool secret = passwords == SsPasswords::kAll ||
                        (passwords == SsPasswords::kAllButFirst && i > 0) ||
                        (passwords == SsPasswords::kFirstOnly && i == 0);
    if (secret && !params[i].empty()) params[i] = kMask;
  }
  std::string result(ss.substr(0, params_start));
  result += Join(params, '*');
  result += ss.substr(params_end);
  return result;
}

// An argument holding a supplementary service string, possibly quoted.
std::string RedactSsArgument(std::string_view arg) {
  const size_t first = SkipBlanks(arg, 0);
  if (first >= arg.size() || arg[first] != '"') {
    return RedactSsString(arg);
  }
  const size_t close = arg.find('"', first + 1);
  const size_t inner_end = close == std::string_view::npos ? arg.size() : close;
  std::string result(arg.substr(0, first + 1));
  result += RedactSsString(arg.substr(first + 1, inner_end - first - 1));
  result += arg.substr(inner_end);
  return result;
}

std::string RedactArguments(std::string_view args,
                            const SecretCommand& command) {
  // Test command: AT+CLCK=?
  if (args.find_first_not_of(" \t") != std::string_view::npos &&
      args[args.find_first_not_of(" \t")] == '?') {
    return std::string(args);
  }
  std::vector<std::string> out;
  size_t index = 0;
  for (std::string_view arg : SplitOutsideQuotes(args, ',')) {
    const bool secret = index < 32 && (command.secret_arguments >> index) & 1u;
    if (secret && !IsBlankOnly(arg)) {
      out.emplace_back(kMask);
    } else if (static_cast<int>(index) == command.ss_string_argument) {
      out.push_back(RedactSsArgument(arg));
    } else {
      out.emplace_back(arg);
    }
    ++index;
  }
  return Join(out, ',');
}

// If a secret command starts at `plus` (the position of a '+'), returns it and
// sets `equals` to the position of its '='.
const SecretCommand* MatchSecretCommand(std::string_view segment, size_t plus,
                                        size_t& equals) {
  for (const SecretCommand& command : kSecretCommands) {
    const size_t name_end = plus + 1 + command.name.size();
    if (name_end > segment.size() ||
        !EqualsIgnoreCase(segment.substr(plus + 1, command.name.size()),
                          command.name)) {
      continue;
    }
    const size_t eq = SkipBlanks(segment, name_end);
    if (eq < segment.size() && segment[eq] == '=') {
      equals = eq;
      return &command;
    }
  }
  return nullptr;
}

// One ';'-free piece of a command line.
std::string RedactSegment(std::string_view segment) {
  // Dial string: ATD[T|P]<supplementary service string>
  size_t pos = SkipBlanks(segment, 0);
  if (pos + 1 < segment.size() && Upper(segment[pos]) == 'A' &&
      Upper(segment[pos + 1]) == 'T') {
    pos = SkipBlanks(segment, pos + 2);
    if (pos < segment.size() && Upper(segment[pos]) == 'D') {
      ++pos;
      while (pos < segment.size() &&
             (IsBlank(segment[pos]) || Upper(segment[pos]) == 'T' ||
              Upper(segment[pos]) == 'P')) {
        ++pos;
      }
      if (pos < segment.size() &&
          (segment[pos] == '*' || segment[pos] == '#')) {
        std::string result(segment.substr(0, pos));
        result += RedactSsString(segment.substr(pos));
        return result;
      }
    }
  }

  // Extended command, possibly right after a basic one (ATE0+CPIN=...).
  bool quoted = false;
  for (size_t i = 0; i < segment.size(); ++i) {
    if (segment[i] == '"') {
      quoted = !quoted;
    } else if (segment[i] == '+' && !quoted) {
      size_t equals = 0;
      if (const SecretCommand* command =
              MatchSecretCommand(segment, i, equals)) {
        std::string result(segment.substr(0, equals + 1));
        result += RedactArguments(segment.substr(equals + 1), *command);
        return result;
      }
    }
  }
  return std::string(segment);
}

// A response line: "+CSIM: <length>,<data>", "+CGLA: <length>,<data>" and
// "^MBAU: <status>,<keys...>" carry card data (authentication results,
// APDU answers); the first field is kept.
std::string RedactResponseLine(std::string_view line) {
  const size_t colon = line.find(':');
  if (colon == std::string_view::npos) return std::string(line);
  std::string_view name = line.substr(0, colon);
  const size_t name_first = SkipBlanks(name, 0);
  name.remove_prefix(name_first);
  if (!(EqualsIgnoreCase(name, "+CSIM") || EqualsIgnoreCase(name, "+CGLA") ||
        EqualsIgnoreCase(name, "^MBAU"))) {
    return std::string(line);
  }
  const size_t comma = line.find(',', colon);
  if (comma == std::string_view::npos) return std::string(line);
  std::string result(line.substr(0, comma + 1));
  result += kMask;
  return result;
}

}  // namespace

std::string RedactAtCommand(std::string_view line) {
  std::vector<std::string> segments;
  bool after_secret = false;
  for (std::string_view segment : SplitOutsideQuotes(line, ';')) {
    // What follows a secret command and is not a command is the rest of an
    // unquoted secret that held a ';'.
    const size_t first = SkipBlanks(segment, 0);
    const bool command_start =
        first >= segment.size() || segment[first] == '+' ||
        segment[first] == '^' ||
        (first + 1 < segment.size() && Upper(segment[first]) == 'A' &&
         Upper(segment[first + 1]) == 'T');
    if (after_secret && !command_start) {
      segments.emplace_back(kMask);
      continue;
    }
    std::string redacted = RedactSegment(segment);
    after_secret = redacted != segment;
    segments.push_back(std::move(redacted));
  }
  return Join(segments, ';');
}

std::string RedactAtResponse(std::string_view response) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (true) {
    const size_t end = response.find_first_of("\r\n", start);
    const std::string_view line = response.substr(
        start, end == std::string_view::npos ? end : end - start);
    lines.push_back(RedactResponseLine(line));
    if (end == std::string_view::npos) break;
    lines.push_back(std::string(1, response[end]));
    start = end + 1;
  }
  std::string result;
  for (const std::string& line : lines) result += line;
  return result;
}

}  // namespace cuttlefish
