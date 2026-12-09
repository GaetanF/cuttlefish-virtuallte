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

#include <sys/stat.h>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "tl/expected.hpp"

// The farm a dispatcher runs from, and its metadata file
// <farm>/.cfvl/farm.json (docs/activation.md, "The farm"; docs/farm.md).
namespace cuttlefish::dispatch {

#ifndef CFVL_VERSION
#define CFVL_VERSION "0~unversioned"
#endif

inline constexpr int kFarmSchema = 1;

// The version of cuttlefish-virtuallte this binary belongs to. A farm
// records the version that made it; the dispatcher refuses another one.
inline constexpr char kVirtualLteVersion[] = CFVL_VERSION;

inline constexpr char kFarmJsonPath[] = ".cfvl/farm.json";
// The in-use file. Every dispatcher holds a shared flock on it across the
// exec, so the program it starts holds it for its lifetime; the farm
// generator's gc removes a farm only when it can lock it exclusively.
inline constexpr char kFarmInUsePath[] = ".cfvl/inuse";

// The official programs whose files farm.json records, and which a
// dispatcher compares before it runs anything.
inline constexpr const char* kStampedPrograms[] = {"modem_simulator",
                                                   "webRTC"};

// The error a dispatcher gives when the official binary is no longer the
// file the farm was made for.
inline constexpr char kStaleFarm[] =
    "farm built for another cuttlefish-base; stop the whole group and "
    "refresh its farm (cvd-virtuallte refresh)";

// The remedy for a farm a group can no longer run from. A group's farm path
// is fixed when the group is created (cvd links the group to it); once the
// whole group is stopped, its farm is refreshed in place to the installed
// versions, and the group keeps its data. The dispatcher never refreshes:
// a running group must not mix versions.
inline constexpr char kRefreshGroupFix[] =
    ". Fix: stop the whole group (cvd-virtuallte stop <N>, or cvd "
    "--group_name=<group> stop), then run cvd-virtuallte refresh <N>, "
    "which rebuilds its farm in place (cvd-virtuallte start <N> also "
    "refreshes a farm made for other versions); the group keeps its data";

// What makes cvd relink a farm's bin/ entries to cuttlefish-common, which a
// VirtualLTE group must never use.
inline constexpr char kRelinkCauses[] =
    "cvd relinks the files of its host path to cuttlefish-common when it is "
    "started with --host_substitutions or with "
    "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE set";

// A farm's bin/ entries that lead to the dispatchers, and the marker a farm
// never has (with it, cvd start would relink every file of the farm).
inline constexpr const char* kDispatchedPrograms[] = {"modem_simulator",
                                                      "webRTC"};
inline constexpr char kFarmMarkerPath[] = "etc/debian_substitution_marker";

// What identifies a file without reading it: its resolved path, inode, size
// and modification time. dpkg installs every file of a package under a new
// inode (it unpacks to <file>.dpkg-new, while the old file still exists, and
// renames), so any install, upgrade, downgrade or reinstall of
// cuttlefish-base changes it. The device number is left out: it is not
// stable across reboots on every file system (btrfs subvolumes,
// device-mapper minors), and the resolved path already names the file
// system.
struct FileStamp {
  std::string path;  // canonical
  std::string ino;   // decimal: ino_t is unsigned 64-bit
  int64_t size = 0;
  int64_t mtime_ns = 0;

  bool operator==(const FileStamp&) const = default;
  std::string Describe() const;
};

FileStamp StampFromStat(const std::string& resolved, const struct stat& st);

// The stamp of the file `path` leads to (links followed).
tl::expected<FileStamp, std::string> StampFile(const std::string& path);

struct Farm {
  std::string root;           // the farm directory (canonical)
  std::string official_root;  // host directory whose bin/ has the official
                              // binaries (canonical once located)
  std::string host_package;   // the host package the farm was made from
  std::string fingerprint;    // the generator's identifier of its inputs
  // The farm's directory name when it is not its fingerprint: a farm
  // refreshed in place keeps the name (the path its group was created
  // with) of its first contents. Empty: named after its fingerprint.
  std::string name;
  std::string virtuallte_version;
  std::string cuttlefish_base_version;  // informative
  // kStampedPrograms -> the official file each one resolved to.
  std::map<std::string, FileStamp> official_binaries;
};

// A JSON string literal.
std::string JsonQuote(std::string_view text);

// farm.json's text, as the generator writes it (root is not written).
std::string FarmJson(const Farm& farm);

// Parses farm.json. `path` is for messages.
tl::expected<Farm, std::string> ParseFarmJson(const std::string& path,
                                              std::string_view text);

// The farm of a dispatcher invoked as `argv0`. run_cvd starts its children
// as $ANDROID_HOST_OUT/bin/<name> (HostBinaryPath()), which is the farm's
// bin/<name>: a symbolic link to the installed dispatcher. So the farm is
// the parent of argv[0]'s directory. /proc/self/exe cannot be used: it is
// the link's target. The directory is resolved (the group's host_artifacts
// link may lead to it); the final component is not. A farm made by another
// version of cuttlefish-virtuallte is refused, and so is a farm whose
// directory is not named after its fingerprint (moved or copied).
tl::expected<Farm, std::string> LocateFarm(const char* argv0);

// That the farm still runs the dispatchers: its bin/<program> (the entry
// this dispatcher was started as, `argv0`) and the other dispatched entry
// both lead to <prefix>/dispatch/<name>, and it has no
// etc/debian_substitution_marker. cvd's development-only substitutions
// break this (kRelinkCauses); an entry relinked to the official program
// never reaches a dispatcher, so the one left checks for both. Two
// realpath and one lstat.
tl::expected<void, std::string> CheckFarmLinks(const Farm& farm,
                                               const std::string& prefix,
                                               const std::string& program,
                                               const char* argv0);

// <official_root>/bin/<name>, which must lead to an executable regular file
// that is not this dispatcher itself (a farm whose official_root is the
// farm would make a native instance run the dispatcher forever), and, for
// the stamped programs, to the very file farm.json recorded (kStaleFarm
// otherwise). The check costs the stat the executable test needs anyway.
tl::expected<std::string, std::string> OfficialBinary(const Farm& farm,
                                                      const std::string& name);

// Opens <farm>/.cfvl/inuse read-only WITHOUT close-on-exec and takes a
// shared flock on it, without waiting: the descriptor, which the program
// the dispatcher executes inherits. Fails when the farm's gc holds it, or
// when the file is no longer the one at that path (gc removed the farm
// between the open and the flock).
tl::expected<int, std::string> HoldFarm(const Farm& farm);

}  // namespace cuttlefish::dispatch
