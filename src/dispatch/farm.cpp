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

#include "dispatch/farm.h"

#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "dispatch/files.h"
#include "dispatch/json.h"

namespace cuttlefish::dispatch {
namespace {

constexpr const char* kFix = kRefreshGroupFix;

bool IsDecimal(const std::string& s) {
  if (s.empty() || s.size() > 20) {
    return false;
  }
  for (char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  return true;
}

tl::expected<FileStamp, std::string> ParseStamp(const std::string& where,
                                                const json::Value& value) {
  if (!value.is_object()) {
    return tl::unexpected(where + " must be an object");
  }
  FileStamp stamp;
  bool has_path = false, has_ino = false, has_size = false, has_mtime = false;
  for (const auto& [key, v] : value.members()) {
    if (key == "path") {
      if (!v.is_string() || v.as_string().empty() ||
          v.as_string()[0] != '/') {
        return tl::unexpected(where + ".path must be an absolute path");
      }
      stamp.path = v.as_string();
      has_path = true;
    } else if (key == "ino") {
      if (!v.is_string() || !IsDecimal(v.as_string())) {
        return tl::unexpected(where + "." + key +
                              " must be a decimal number in a string");
      }
      stamp.ino = v.as_string();
      has_ino = true;
    } else if (key == "size" || key == "mtime_ns") {
      if (!v.is_integer() || v.as_integer() < 0) {
        return tl::unexpected(where + "." + key +
                              " must be a non-negative integer");
      }
      (key == "size" ? stamp.size : stamp.mtime_ns) = v.as_integer();
      (key == "size" ? has_size : has_mtime) = true;
    } else {
      return tl::unexpected(where + ": unknown key \"" + key +
                            "\" (known: path, ino, size, mtime_ns)");
    }
  }
  if (!has_path || !has_ino || !has_size || !has_mtime) {
    return tl::unexpected(where +
                          ": path, ino, size and mtime_ns are all required");
  }
  return stamp;
}

}  // namespace

std::string FileStamp::Describe() const {
  return path + " (inode " + ino + ", " +
         std::to_string(size) + " bytes, mtime " + std::to_string(mtime_ns) +
         " ns)";
}

FileStamp StampFromStat(const std::string& resolved, const struct stat& st) {
  FileStamp stamp;
  stamp.path = resolved;
  stamp.ino = std::to_string(static_cast<unsigned long long>(st.st_ino));
  stamp.size = static_cast<int64_t>(st.st_size);
  stamp.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 +
                   st.st_mtim.tv_nsec;
  return stamp;
}

tl::expected<FileStamp, std::string> StampFile(const std::string& path) {
  char resolved[PATH_MAX];
  struct stat st {};
  if (realpath(path.c_str(), resolved) == nullptr ||
      stat(resolved, &st) != 0) {
    return tl::unexpected(path + ": " + std::strerror(errno));
  }
  return StampFromStat(resolved, st);
}

std::string JsonQuote(std::string_view text) {
  std::string out = "\"";
  for (unsigned char c : text) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\t':
        out += "\\t";
        break;
      case '\r':
        out += "\\r";
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  return out + "\"";
}

std::string FarmJson(const Farm& farm) {
  std::string out = "{\n";
  out += "  \"schema\": " + std::to_string(kFarmSchema) + ",\n";
  out += "  \"official_root\": " + JsonQuote(farm.official_root) + ",\n";
  out += "  \"host_package\": " + JsonQuote(farm.host_package) + ",\n";
  out += "  \"fingerprint\": " + JsonQuote(farm.fingerprint) + ",\n";
  if (!farm.name.empty()) {
    out += "  \"name\": " + JsonQuote(farm.name) + ",\n";
  }
  out += "  \"virtuallte_version\": " + JsonQuote(farm.virtuallte_version) +
         ",\n";
  out += "  \"cuttlefish_base_version\": " +
         JsonQuote(farm.cuttlefish_base_version) + ",\n";
  out += "  \"official_binaries\": {";
  bool first = true;
  for (const auto& [name, s] : farm.official_binaries) {
    out += first ? "\n" : ",\n";
    first = false;
    out += "    " + JsonQuote(name) + ": {\"path\": " + JsonQuote(s.path) +
           ", \"ino\": " + JsonQuote(s.ino) + ", \"size\": " + std::to_string(s.size) +
           ", \"mtime_ns\": " + std::to_string(s.mtime_ns) + "}";
  }
  out += "\n  }\n}\n";
  return out;
}

tl::expected<Farm, std::string> ParseFarmJson(const std::string& path,
                                              std::string_view text) {
  auto doc = json::Parse(text);
  if (!doc) {
    return tl::unexpected(path + ": invalid JSON: " + doc.error() + kFix);
  }
  if (!doc->is_object()) {
    return tl::unexpected(path + ": must be a JSON object" + kFix);
  }
  Farm farm;
  bool has_schema = false;
  bool has_root = false;
  bool has_host_package = false;
  bool has_fingerprint = false;
  bool has_version = false;
  bool has_base = false;
  bool has_binaries = false;
  auto non_empty = [&](const json::Value& value, const std::string& key,
                       std::string& out) -> tl::expected<void, std::string> {
    if (!value.is_string() || value.as_string().empty()) {
      return tl::unexpected(path + ": " + key +
                            " must be a non-empty string" + kFix);
    }
    out = value.as_string();
    return {};
  };
  for (const auto& [key, value] : doc->members()) {
    if (key == "schema") {
      if (!value.is_integer() || value.as_integer() != kFarmSchema) {
        return tl::unexpected(path + ": schema must be " +
                              std::to_string(kFarmSchema) +
                              ", the only version this dispatcher reads" +
                              kFix);
      }
      has_schema = true;
    } else if (key == "official_root") {
      if (!value.is_string() || value.as_string().empty() ||
          value.as_string()[0] != '/') {
        return tl::unexpected(path +
                              ": official_root must be an absolute path" +
                              kFix);
      }
      farm.official_root = value.as_string();
      has_root = true;
    } else if (key == "host_package") {
      if (!value.is_string() || value.as_string().empty() ||
          value.as_string()[0] != '/') {
        return tl::unexpected(path +
                              ": host_package must be an absolute path" +
                              kFix);
      }
      farm.host_package = value.as_string();
      has_host_package = true;
    } else if (key == "fingerprint") {
      if (auto ok = non_empty(value, key, farm.fingerprint); !ok) {
        return tl::unexpected(ok.error());
      }
      has_fingerprint = true;
    } else if (key == "name") {
      if (auto ok = non_empty(value, key, farm.name); !ok) {
        return tl::unexpected(ok.error());
      }
    } else if (key == "virtuallte_version") {
      if (auto ok = non_empty(value, key, farm.virtuallte_version); !ok) {
        return tl::unexpected(ok.error());
      }
      has_version = true;
    } else if (key == "cuttlefish_base_version") {
      if (auto ok = non_empty(value, key, farm.cuttlefish_base_version);
          !ok) {
        return tl::unexpected(ok.error());
      }
      has_base = true;
    } else if (key == "official_binaries") {
      if (!value.is_object()) {
        return tl::unexpected(path + ": official_binaries must be an object" +
                              kFix);
      }
      for (const auto& [name, stamp_value] : value.members()) {
        bool known = false;
        for (const char* program : kStampedPrograms) {
          known = known || name == program;
        }
        if (!known) {
          return tl::unexpected(path + ": official_binaries: unknown "
                                "program \"" + name +
                                "\" (known: modem_simulator, webRTC)" + kFix);
        }
        auto stamp =
            ParseStamp("official_binaries." + name, stamp_value);
        if (!stamp) {
          return tl::unexpected(path + ": " + stamp.error() + kFix);
        }
        farm.official_binaries[name] = *stamp;
      }
      for (const char* program : kStampedPrograms) {
        if (farm.official_binaries.count(program) == 0) {
          return tl::unexpected(path + ": official_binaries." + program +
                                " is required" + kFix);
        }
      }
      has_binaries = true;
    } else {
      return tl::unexpected(path + ": unknown key \"" + key +
                            "\" (known: schema, official_root, host_package, "
                            "fingerprint, name, "
                            "virtuallte_version, cuttlefish_base_version, "
                            "official_binaries)" + kFix);
    }
  }
  if (!has_schema || !has_root || !has_host_package || !has_fingerprint ||
      !has_version || !has_base || !has_binaries) {
    return tl::unexpected(
        path + ": schema, official_root, host_package, fingerprint, "
        "virtuallte_version, "
        "cuttlefish_base_version and official_binaries are all required" +
        kFix);
  }
  return farm;
}

tl::expected<Farm, std::string> LocateFarm(const char* argv0) {
  if (argv0 == nullptr || std::strchr(argv0, '/') == nullptr) {
    return tl::unexpected(
        std::string("cannot locate the farm: argv[0] (\"") +
        (argv0 ? argv0 : "") +
        "\") has no directory. The dispatcher must be started as "
        "<farm>/bin/<name>, as run_cvd does from the farm given to cvd "
        "create --host_path");
  }
  const std::string invoked(argv0);
  const std::string bin = invoked.substr(0, invoked.rfind('/'));
  char resolved[PATH_MAX];
  if (realpath(bin.empty() ? "/" : bin.c_str(), resolved) == nullptr) {
    return tl::unexpected("cannot locate the farm: " + bin + ": " +
                          std::strerror(errno));
  }
  std::string bin_dir(resolved);
  const size_t slash = bin_dir.rfind('/');
  if (slash == std::string::npos || bin_dir.substr(slash) != "/bin") {
    return tl::unexpected("cannot locate the farm: the dispatcher was "
                          "started as " + invoked + ", whose directory " +
                          bin_dir + " is not a farm's bin/");
  }
  const std::string root = slash == 0 ? "/" : bin_dir.substr(0, slash);
  const std::string path = root + "/" + kFarmJsonPath;
  auto text = ReadSmallFile(path, 64 * 1024);
  if (!text) {
    return tl::unexpected(path + ": " + text.error() +
                          ". The dispatcher runs only from a farm, which "
                          "carries this file" + kFix);
  }
  auto farm = ParseFarmJson(path, *text);
  if (!farm) {
    return tl::unexpected(farm.error());
  }
  farm->root = root;
  // Our binaries and this dispatcher are those of the installed package;
  // the farm's records are those of the package that made it.
  if (farm->virtuallte_version != kVirtualLteVersion) {
    return tl::unexpected(
        "the farm " + root + " was made by cuttlefish-virtuallte " +
        farm->virtuallte_version + ", but " + kVirtualLteVersion +
        " is installed: farm built for another cuttlefish-virtuallte" +
        kFix);
  }
  // A farm is named after its fingerprint, or, refreshed in place, after
  // the name farm.json records; a farm found under another name was moved
  // or copied, and is not the one any check vouched for.
  const std::string& name =
      farm->name.empty() ? farm->fingerprint : farm->name;
  if (root.substr(root.rfind('/') + 1) != name) {
    return tl::unexpected("the farm " + root + " is not named " + name +
                          " as " + path + " records: it was moved or copied" +
                          kFix);
  }
  if (realpath(farm->official_root.c_str(), resolved) == nullptr) {
    return tl::unexpected(path + ": official_root " + farm->official_root +
                          ": " + std::strerror(errno) + kFix);
  }
  farm->official_root = resolved;
  if (farm->official_root == farm->root) {
    return tl::unexpected(path + ": official_root is the farm itself" + kFix);
  }
  // Another farm's binaries would be dispatchers too: each would execute
  // the next, or itself again, forever.
  struct stat st {};
  if (lstat((farm->official_root + "/" + kFarmJsonPath).c_str(), &st) == 0) {
    return tl::unexpected(path + ": official_root " + farm->official_root +
                          " is a farm (it has .cfvl/farm.json), not the "
                          "official host tools" + kFix);
  }
  return farm;
}

tl::expected<std::string, std::string> OfficialBinary(const Farm& farm,
                                                      const std::string& name) {
  const std::string path = farm.official_root + "/bin/" + name;
  char resolved[PATH_MAX];
  struct stat st {};
  if (realpath(path.c_str(), resolved) == nullptr ||
      stat(resolved, &st) != 0) {
    return tl::unexpected("the official " + name + " (" + path + "): " +
                          std::strerror(errno) + kFix);
  }
  if (!S_ISREG(st.st_mode)) {
    return tl::unexpected("the official " + name + " (" + path +
                          ") is not a regular file" + kFix);
  }
  if (access(resolved, X_OK) != 0) {
    return tl::unexpected("the official " + name + " (" + path +
                          ") is not executable: " + std::strerror(errno) +
                          kFix);
  }
  char self[PATH_MAX];
  if (realpath("/proc/self/exe", self) != nullptr &&
      std::strcmp(self, resolved) == 0) {
    return tl::unexpected("the official " + name + " (" + path +
                          ") is this dispatcher" + kFix);
  }
  const auto recorded = farm.official_binaries.find(name);
  if (recorded != farm.official_binaries.end()) {
    const FileStamp found = StampFromStat(resolved, st);
    if (!(found == recorded->second)) {
      return tl::unexpected(
          std::string(kStaleFarm) + ": the official " + name + " (" + path +
          ") is now " + found.Describe() + ", but the farm " + farm.root +
          " was made for " + recorded->second.Describe() + kFix);
    }
  }
  return path;
}

tl::expected<void, std::string> CheckFarmLinks(const Farm& farm,
                                               const std::string& prefix,
                                               const std::string& program,
                                               const char* argv0) {
  const std::string invoked = argv0 != nullptr ? argv0 : "";
  if (invoked.substr(invoked.rfind('/') + 1) != program) {
    return tl::unexpected("the " + program + " dispatcher was started as " +
                          invoked + ", not as the farm's bin/" + program +
                          ". It runs only as run_cvd starts it" + kFix);
  }
  const std::string relinked =
      ": the farm no longer runs the cuttlefish-virtuallte dispatchers, so "
      "an activated instance of it may run the official program instead "
      "of ours. " + std::string(kRelinkCauses) + ", which a VirtualLTE "
      "group must never use";
  for (const char* name : kDispatchedPrograms) {
    const std::string entry = farm.root + "/bin/" + name;
    const std::string dispatcher = prefix + "/dispatch/" + name;
    char got[PATH_MAX];
    char want[PATH_MAX];
    if (realpath(dispatcher.c_str(), want) == nullptr) {
      return tl::unexpected("the dispatcher " + dispatcher + ": " +
                            std::strerror(errno) +
                            ". Fix: reinstall cuttlefish-virtuallte");
    }
    if (realpath(entry.c_str(), got) == nullptr) {
      return tl::unexpected(entry + ": " + std::strerror(errno) + relinked +
                            kFix);
    }
    if (std::strcmp(got, want) != 0) {
      return tl::unexpected(entry + " leads to " + got + ", not to " +
                            dispatcher + relinked + kFix);
    }
  }
  const std::string marker = farm.root + "/" + kFarmMarkerPath;
  struct stat st {};
  if (lstat(marker.c_str(), &st) == 0 || errno != ENOENT) {
    return tl::unexpected(marker + " exists" + relinked +
                          " (with it, cvd start relinks every file of the "
                          "farm)" + kFix);
  }
  return {};
}

tl::expected<int, std::string> HoldFarm(const Farm& farm) {
  const std::string path = farm.root + "/" + kFarmInUsePath;
  // No O_CLOEXEC: the program this dispatcher executes keeps the lock.
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NOCTTY);
  if (fd < 0) {
    const int error = errno;
    return tl::unexpected(path + ": " + std::strerror(error) +
                          ". The farm's in-use file is missing" + kFix);
  }
  while (flock(fd, LOCK_SH | LOCK_NB) != 0) {
    const int error = errno;
    if (error == EINTR) {
      continue;
    }
    close(fd);
    if (error == EWOULDBLOCK) {
      return tl::unexpected(
          "the farm " + farm.root + " is being removed by "
          "cuttlefish-virtuallte-farm gc, or refreshed (one of them holds " +
          path + ")" + kFix);
    }
    return tl::unexpected(path + ": flock: " + std::strerror(error) + kFix);
  }
  // gc may have taken the file exclusively, removed the farm and closed it
  // between the open and the flock (then the lock is on a deleted file), or
  // a refresh exchanged the farm (then the path has a new in-use file).
  struct stat held {};
  struct stat at_path {};
  if (fstat(fd, &held) != 0 || held.st_nlink == 0 ||
      lstat(path.c_str(), &at_path) != 0 || held.st_dev != at_path.st_dev ||
      held.st_ino != at_path.st_ino) {
    close(fd);
    return tl::unexpected("the farm " + farm.root + " was removed by "
                          "cuttlefish-virtuallte-farm gc, or refreshed, while "
                          "this program started" + kFix);
  }
  return fd;
}

}  // namespace cuttlefish::dispatch
