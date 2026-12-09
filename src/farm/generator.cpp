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

#include "farm/generator.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "dispatch/compat.h"
#include "dispatch/debversion.h"
#include "dispatch/files.h"
#include "dispatch/sha256.h"
#include "farm/gc.h"

namespace cuttlefish::farm {

bool IsFetchOutput(std::string_view top_level_name) {
  for (std::string_view name : kFetchOutputs) {
    if (name == top_level_name) {
      return true;
    }
  }
  return false;
}

namespace {

using dispatch::FileStamp;
using dispatch::JsonQuote;

// Deeper than any host package; guards against a cycle of directory links
// in cuttlefish-common, which cvd's own walk would follow forever.
constexpr int kMaxDepth = 64;

// The programs whose farm entry must be what official_root/bin/ has: the
// two the dispatchers execute natively, and the two the compatibility
// check hashes for activated instances (docs/compatibility.md).
constexpr const char* kOfficialPrograms[] = {"modem_simulator", "webRTC",
                                             "run_cvd", "assemble_cvd"};

std::string Errno(const std::string& what) {
  return what + ": " + std::strerror(errno);
}

std::string Join(const std::string& dir, const std::string& name) {
  return dir == "/" ? "/" + name : dir + "/" + name;
}

std::string Rel(const std::string& prefix, const std::string& name) {
  return prefix.empty() ? name : prefix + "/" + name;
}

tl::expected<std::string, std::string> Canonical(const std::string& path) {
  char resolved[PATH_MAX];
  if (realpath(path.c_str(), resolved) == nullptr) {
    return tl::unexpected(Errno(path));
  }
  return std::string(resolved);
}

// The names in a directory, sorted (readdir order is the file system's).
tl::expected<std::vector<std::string>, std::string> ListDir(
    const std::string& dir) {
  DIR* d = opendir(dir.c_str());
  if (d == nullptr) {
    return tl::unexpected(Errno(dir));
  }
  std::vector<std::string> names;
  while (true) {
    errno = 0;
    const struct dirent* e = readdir(d);
    if (e == nullptr) {
      if (errno != 0) {
        const std::string error = Errno(dir);
        closedir(d);
        return tl::unexpected(error);
      }
      break;
    }
    const std::string name = e->d_name;
    if (name != "." && name != "..") {
      names.push_back(name);
    }
  }
  closedir(d);
  std::sort(names.begin(), names.end());
  return names;
}

class Planner {
 public:
  Planner(const FarmHost& host, Plan& plan) : host_(host), plan_(plan) {}

  tl::expected<void, std::string> Run(const std::string& host_package);

 private:
  tl::expected<void, std::string> WalkHostPackage(const std::string& dir,
                                                  const std::string& rel,
                                                  int depth);
  tl::expected<void, std::string> WalkCommon(const std::string& dir,
                                             const std::string& rel,
                                             int depth);
  tl::expected<void, std::string> EnsureParents(const std::string& rel,
                                                const std::string& why);
  tl::expected<void, std::string> Substitute(const std::string& rel,
                                             const std::string& target);
  tl::expected<std::string, std::string> Hash(const std::string& path);
  tl::expected<std::string, std::string> Installed(const std::string& path);

  const FarmHost& host_;
  Plan& plan_;
  std::map<std::string, std::string> hashes_;  // canonical path -> SHA-256
  std::string host_lines_;
  // The walk met etc/debian_substitution_marker (any type).
  bool marker_entry_ = false;
};

tl::expected<std::string, std::string> Planner::Hash(const std::string& path) {
  auto canonical = Canonical(path);
  if (!canonical) {
    return tl::unexpected(canonical.error());
  }
  if (auto it = hashes_.find(*canonical); it != hashes_.end()) {
    return it->second;
  }
  auto sha = dispatch::Sha256File(*canonical);
  if (!sha) {
    return tl::unexpected(*canonical + ": " + sha.error());
  }
  hashes_[*canonical] = *sha;
  return *sha;
}

// cvd's view of the host package: every entry as it is. Directories are
// directories of the farm, anything else a link to the host package's
// entry, which therefore resolves as it would in the host package.
tl::expected<void, std::string> Planner::WalkHostPackage(
    const std::string& dir, const std::string& rel_dir, int depth) {
  if (depth > kMaxDepth) {
    return tl::unexpected(dir + ": nested deeper than " +
                          std::to_string(kMaxDepth) + " directories");
  }
  auto names = ListDir(dir);
  if (!names) {
    return tl::unexpected("cannot read the host package: " + names.error());
  }
  for (const std::string& name : *names) {
    const std::string rel = Rel(rel_dir, name);
    const std::string path = Join(dir, name);
    if (rel == ".cfvl") {
      return tl::unexpected(path + ": a host package has no .cfvl, the "
                            "name of a farm's own metadata. Fix: give the "
                            "directory cvd fetch made, not a farm");
    }
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0) {
      return tl::unexpected("cannot read the host package: " + Errno(path));
    }
    if (rel_dir.empty() && IsFetchOutput(name)) {
      continue;
    }
    if (rel == kMarkerPath) {
      // Never part of a farm. Whether it counts is decided as cvd decides
      // it (Run).
      marker_entry_ = true;
      host_lines_ += "host " + JsonQuote(rel) + " marker\n";
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      plan_.entries[rel] = Entry{Entry::Kind::kDir, ""};
      host_lines_ += "host " + JsonQuote(rel) + " dir\n";
      if (auto ok = WalkHostPackage(path, rel, depth + 1); !ok) {
        return ok;
      }
      continue;
    }
    std::string line = "host " + JsonQuote(rel);
    if (S_ISREG(st.st_mode)) {
      auto sha = Hash(path);
      if (!sha) {
        return tl::unexpected("cannot read the host package: " + sha.error());
      }
      line += " file " + std::to_string(st.st_size) + " " + *sha;
    } else if (S_ISLNK(st.st_mode)) {
      char target[PATH_MAX];
      const ssize_t n = readlink(path.c_str(), target, sizeof(target) - 1);
      if (n < 0) {
        return tl::unexpected("cannot read the host package: " +
                              Errno(path));
      }
      line += " link " + JsonQuote(std::string(target, n));
      struct stat to {};
      if (stat(path.c_str(), &to) != 0) {
        line += " dangling";
      } else if (S_ISREG(to.st_mode)) {
        auto sha = Hash(path);
        if (!sha) {
          return tl::unexpected("cannot read the host package: " +
                                sha.error());
        }
        line += " file " + std::to_string(to.st_size) + " " + *sha;
      } else if (S_ISDIR(to.st_mode)) {
        line += " dir";
      } else {
        line += " special";
      }
    } else {
      return tl::unexpected(path + " is neither a file, a directory nor a "
                            "link: not a host package cvd fetch made");
    }
    plan_.entries[rel] = Entry{Entry::Kind::kLink, path};
    host_lines_ += line + "\n";
  }
  return {};
}

// substitute.cc Substitute() writes <host>/<rel> after
// EnsureDirectoryExists(<host>/<dirname rel>), which follows links. The farm
// cannot follow a link out of itself: such a host package is refused.
tl::expected<void, std::string> Planner::EnsureParents(
    const std::string& rel, const std::string& why) {
  for (size_t slash = rel.find('/'); slash != std::string::npos;
       slash = rel.find('/', slash + 1)) {
    const std::string parent = rel.substr(0, slash);
    auto it = plan_.entries.find(parent);
    if (it == plan_.entries.end()) {
      plan_.entries[parent] = Entry{Entry::Kind::kDir, ""};
    } else if (it->second.kind != Entry::Kind::kDir) {
      return tl::unexpected(
          why + " would go through " + Join(plan_.host_package, parent) +
          ", which is not a directory in the host package (a link to " +
          it->second.target + "): the farm would have to write outside "
          "itself. Fix: give a host package as cvd fetch makes it");
    }
  }
  return {};
}

// substitute.cc Substitute(target, <host>/<rel>): nothing when the target
// does not exist (a warning there); otherwise a link replaces whatever the
// host package has at <rel> (rename(2), which fails on a directory).
tl::expected<void, std::string> Planner::Substitute(const std::string& rel,
                                                    const std::string& target) {
  struct stat st {};
  if (stat(target.c_str(), &st) != 0) {
    return {};
  }
  const std::string why = "cvd's substitution of " + rel;
  if (auto ok = EnsureParents(rel, why); !ok) {
    return ok;
  }
  auto it = plan_.entries.find(rel);
  if (it != plan_.entries.end() && it->second.kind == Entry::Kind::kDir) {
    return tl::unexpected(
        why + " would replace the directory " +
        Join(plan_.host_package, rel) + " with a link to " + target +
        ", which cvd start fails to do. Fix: give a host package that "
        "matches the installed cuttlefish-base");
  }
  plan_.entries[rel] = Entry{Entry::Kind::kLink, target};
  plan_.substituted.insert(rel);
  return {};
}

// substitute.cc SubstituteWithFlag({"all"}): WalkDirectory over
// cuttlefish-common, which follows links to directories (DirectoryExists
// with stat) and substitutes every other entry under the same relative
// path.
tl::expected<void, std::string> Planner::WalkCommon(const std::string& dir,
                                                    const std::string& rel_dir,
                                                    int depth) {
  if (depth > kMaxDepth) {
    return tl::unexpected(dir + ": nested deeper than " +
                          std::to_string(kMaxDepth) +
                          " directories (a cycle of links?)");
  }
  auto names = ListDir(dir);
  if (!names) {
    return tl::unexpected("cannot read cuttlefish-common: " + names.error());
  }
  for (const std::string& name : *names) {
    const std::string rel = Rel(rel_dir, name);
    const std::string path = Join(dir, name);
    struct stat st {};
    if (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      if (auto ok = WalkCommon(path, rel, depth + 1); !ok) {
        return ok;
      }
      continue;
    }
    if (auto ok = Substitute(rel, Join(plan_.common_dir, rel)); !ok) {
      return ok;
    }
  }
  return {};
}

// One of our installed files: an executable regular file, hashed.
tl::expected<std::string, std::string> Planner::Installed(
    const std::string& path) {
  struct stat st {};
  if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
      access(path.c_str(), X_OK) != 0) {
    return tl::unexpected(path +
                          " is not an executable file. Fix: reinstall "
                          "cuttlefish-virtuallte");
  }
  return Hash(path);
}

tl::expected<void, std::string> Planner::Run(const std::string& host_package) {
  auto hp = Canonical(host_package);
  if (!hp) {
    return tl::unexpected("the host package " + hp.error());
  }
  struct stat st {};
  if (stat(hp->c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
    return tl::unexpected("the host package " + *hp +
                          " is not a directory. Fix: give the directory cvd "
                          "fetch put the host tools in");
  }
  if (lstat(Join(*hp, dispatch::kFarmJsonPath).c_str(), &st) == 0) {
    return tl::unexpected(*hp +
                          " is a farm, not a host package. Fix: give the "
                          "directory cvd fetch put the host tools in");
  }
  auto common = Canonical(host_.common_dir);
  if (!common) {
    return tl::unexpected("cuttlefish-common " + common.error() +
                          ". Fix: install cuttlefish-base");
  }
  plan_.host_package = *hp;
  plan_.common_dir = *common;

  if (auto ok = WalkHostPackage(*hp, "", 0); !ok) {
    return ok;
  }
  // substitute.cc decides with FileExists(<host>/etc/debian_substitution_
  // marker): stat, links followed, contents not read. A dangling marker
  // link is no marker. A marker reached through a linked directory would
  // be one, but the farm, which never follows a link out of the package,
  // would then have to write through that link: refused.
  plan_.marker = stat(Join(*hp, kMarkerPath).c_str(), &st) == 0;
  if (plan_.marker && !marker_entry_) {
    return tl::unexpected(
        Join(*hp, kMarkerPath) + " is reached through a link to a "
        "directory, which a host package cvd fetch made does not have. "
        "Fix: give the directory cvd fetch put the host tools in");
  }
  // HostPackageSubstitution: bin/cvdalloc always, then "all" when the
  // marker is there. The development-only paths (--host_substitutions,
  // LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE) are not reproduced: a farm is
  // not used with them (docs/farm.md).
  if (auto ok = Substitute("bin/cvdalloc", Join(*common, "bin/cvdalloc"));
      !ok) {
    return ok;
  }
  if (plan_.marker) {
    if (auto ok = WalkCommon(*common, "", 0); !ok) {
      return ok;
    }
  }

  // What the official programs are, before our dispatchers take the place
  // of two of them: official_root/bin/ must lead to the same files.
  const std::string official_root = plan_.marker ? *common : *hp;
  for (const char* program : kOfficialPrograms) {
    const std::string rel = std::string("bin/") + program;
    auto it = plan_.entries.find(rel);
    if (it == plan_.entries.end() || it->second.kind != Entry::Kind::kLink) {
      return tl::unexpected(
          "the farm would have no file bin/" + std::string(program) +
          ": neither the host package " + *hp +
          (plan_.marker ? " nor cuttlefish-common " + *common : "") +
          " has one. Fix: give a complete host package");
    }
    auto in_farm = Canonical(it->second.target);
    auto official = Canonical(Join(official_root, rel));
    if (!in_farm || !official || *in_farm != *official) {
      return tl::unexpected(
          "bin/" + std::string(program) + " of the farm would lead to " +
          (in_farm ? *in_farm : it->second.target + " (missing)") +
          ", not to the official " +
          (official ? *official : Join(official_root, rel) + " (missing)") +
          ". Fix: give a complete host package that matches the installed "
          "cuttlefish-base");
    }
  }
  for (const char* program : dispatch::kStampedPrograms) {
    const std::string path = Join(official_root, std::string("bin/") + program);
    auto stamp = dispatch::StampFile(path);
    struct stat target {};
    if (!stamp || stat(stamp->path.c_str(), &target) != 0 ||
        !S_ISREG(target.st_mode) || access(stamp->path.c_str(), X_OK) != 0) {
      return tl::unexpected("the official " + std::string(program) + " (" +
                            path + ") is not an executable file");
    }
    plan_.farm.official_binaries[program] = *stamp;
  }

  // Our dispatchers take the place of modem_simulator and webRTC.
  std::string installed_lines;
  for (const char* program : dispatch::kStampedPrograms) {
    const std::string dispatcher =
        Join(host_.prefix, std::string("dispatch/") + program);
    const std::string ours = Join(host_.prefix, std::string("bin/") + program);
    for (const std::string& path : {dispatcher, ours}) {
      auto sha = Installed(path);
      if (!sha) {
        return tl::unexpected(sha.error());
      }
      installed_lines += "installed " + JsonQuote(path) + " " + *sha + "\n";
    }
    plan_.entries[std::string("bin/") + program] =
        Entry{Entry::Kind::kLink, dispatcher};
  }

  // The installed cuttlefish-base must be of the line this package was built
  // for (compat/manifest.json): no farm is made for another line, whatever
  // the activations say.
  auto manifest =
      dispatch::LoadManifest(Join(host_.prefix, "compat/manifest.json"));
  if (!manifest) {
    return tl::unexpected(manifest.error());
  }
  auto base_version = dispatch::CheckBaseLine(
      *manifest,
      host_.base_version
          ? host_.base_version()
          : tl::expected<std::string, std::string>(tl::unexpected(
                std::string("no way to read it on this host"))));
  if (!base_version) {
    return tl::unexpected(base_version.error());
  }

  plan_.farm.official_root = official_root;
  plan_.farm.host_package = *hp;
  plan_.farm.virtuallte_version = dispatch::kVirtualLteVersion;
  plan_.farm.cuttlefish_base_version = *base_version;

  // Everything the farm is made from, so that any change gives another
  // farm. The official files are hashed through the paths the farm links.
  std::string text = "cuttlefish-virtuallte farm 1\n";
  text += "virtuallte_version " + JsonQuote(dispatch::kVirtualLteVersion) +
          "\n";
  text += "cuttlefish_base_version " + JsonQuote(*base_version) + "\n";
  text += "cuttlefish_common " + JsonQuote(*common) + "\n";
  text += "host_package " + JsonQuote(*hp) + "\n";
  text += std::string("marker ") + (plan_.marker ? "true" : "false") + "\n";
  text += "official_root " + JsonQuote(official_root) + "\n";
  text += installed_lines;
  for (const auto& [program, s] : plan_.farm.official_binaries) {
    text += "stamp " + JsonQuote(program) + " " + JsonQuote(s.path) + " " +
            s.ino + " " + std::to_string(s.size) + " " +
            std::to_string(s.mtime_ns) + "\n";
  }
  for (const std::string& rel : plan_.substituted) {
    auto sha = Hash(plan_.entries[rel].target);
    if (!sha) {
      return tl::unexpected("cannot read cuttlefish-common: " + sha.error());
    }
    text += "official " + JsonQuote(rel) + " " + *sha + "\n";
  }
  text += host_lines_;
  for (const auto& [rel, entry] : plan_.entries) {
    text += "entry " + JsonQuote(rel) +
            (entry.kind == Entry::Kind::kDir
                 ? std::string(" dir")
                 : " link " + JsonQuote(entry.target)) +
            "\n";
  }
  plan_.fingerprint_input = text;
  plan_.farm.fingerprint = dispatch::Sha256Hex(text);
  plan_.farm_json = dispatch::FarmJson(plan_.farm);
  return {};
}

tl::expected<void, std::string> WriteNew(const std::string& path,
                                         const std::string& content) {
  const int fd = open(path.c_str(),
                      O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                      0400);
  if (fd < 0) {
    return tl::unexpected(Errno(path));
  }
  size_t done = 0;
  while (done < content.size()) {
    const ssize_t n = write(fd, content.data() + done, content.size() - done);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0) {
      const std::string error = Errno(path);
      close(fd);
      return tl::unexpected(error);
    }
    done += static_cast<size_t>(n);
  }
  if (fsync(fd) != 0) {
    const std::string error = Errno(path);
    close(fd);
    return tl::unexpected(error);
  }
  close(fd);
  return {};
}

// The farm, complete, at `path` (which must not exist).
tl::expected<void, std::string> Build(const Plan& plan,
                                      const std::string& path) {
  if (mkdir(path.c_str(), 0700) != 0) {
    return tl::unexpected(Errno(path));
  }
  for (const auto& [rel, entry] : plan.entries) {
    const std::string p = Join(path, rel);
    if (entry.kind == Entry::Kind::kDir) {
      if (mkdir(p.c_str(), 0700) != 0) {
        return tl::unexpected(Errno(p));
      }
    } else if (symlink(entry.target.c_str(), p.c_str()) != 0) {
      return tl::unexpected(Errno(p));
    }
  }
  const std::string cfvl = Join(path, ".cfvl");
  if (mkdir(cfvl.c_str(), 0700) != 0) {
    return tl::unexpected(Errno(cfvl));
  }
  if (auto ok = WriteNew(Join(path, dispatch::kFarmJsonPath), plan.farm_json);
      !ok) {
    return ok;
  }
  if (auto ok = WriteNew(Join(path, dispatch::kFarmInUsePath), ""); !ok) {
    return ok;
  }
  if (auto ok = WriteNew(Join(path, kFarmInputsPath), plan.fingerprint_input);
      !ok) {
    return ok;
  }
  for (const auto& [rel, entry] : plan.entries) {
    if (entry.kind == Entry::Kind::kDir) {
      const std::string p = Join(path, rel);
      if (chmod(p.c_str(), FarmDirMode(rel)) != 0) {
        return tl::unexpected(Errno(p));
      }
    }
  }
  if (chmod(cfvl.c_str(), FarmDirMode(".cfvl")) != 0 ||
      chmod(path.c_str(), FarmDirMode("")) != 0) {
    return tl::unexpected(Errno(path));
  }
  // The rename into place must not publish entries still in flight.
  const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0 || syncfs(fd) != 0) {
    const std::string error = Errno(path + ": syncfs");
    if (fd >= 0) close(fd);
    return tl::unexpected(error);
  }
  close(fd);
  return {};
}

std::string TempName(const std::string& kind, const std::string& fp) {
  std::random_device rd;
  return kind + fp + "-" + std::to_string(getpid()) + "-" +
         std::to_string(rd());
}

struct Expected {
  enum class Kind { kDir, kLink, kFile } kind;
  std::string value;  // link target or file contents
  mode_t mode = 0;    // directories and files
};

tl::expected<void, std::string> VerifyTree(
    const std::string& root, const std::string& rel_dir,
    const std::map<std::string, Expected>& expected,
    std::set<std::string>& seen) {
  const std::string dir = rel_dir.empty() ? root : Join(root, rel_dir);
  auto names = ListDir(dir);
  if (!names) {
    return tl::unexpected(names.error());
  }
  for (const std::string& name : *names) {
    const std::string rel = Rel(rel_dir, name);
    const std::string path = Join(root, rel);
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0) {
      return tl::unexpected(Errno(path));
    }
    if (st.st_uid != geteuid()) {
      return tl::unexpected(path + " is not this user's");
    }
    auto it = expected.find(rel);
    if (it == expected.end()) {
      // cvd start's bin/cvdalloc replacement, interrupted between its
      // symlink and its rename.
      if (rel.rfind("bin/cvdalloc.tmp_", 0) == 0 && S_ISLNK(st.st_mode)) {
        continue;
      }
      return tl::unexpected(path + " should not be there");
    }
    seen.insert(rel);
    const Expected& want = it->second;
    switch (want.kind) {
      case Expected::Kind::kDir:
        if (!S_ISDIR(st.st_mode) || (st.st_mode & 07777) != want.mode) {
          return tl::unexpected(path + " is not a directory of mode " +
                                std::to_string(want.mode));
        }
        if (auto ok = VerifyTree(root, rel, expected, seen); !ok) {
          return ok;
        }
        break;
      case Expected::Kind::kLink: {
        char target[PATH_MAX];
        const ssize_t n =
            S_ISLNK(st.st_mode)
                ? readlink(path.c_str(), target, sizeof(target) - 1)
                : -1;
        if (n < 0 || std::string(target, n) != want.value) {
          return tl::unexpected(path + " is not a link to " + want.value);
        }
        break;
      }
      case Expected::Kind::kFile: {
        if (!S_ISREG(st.st_mode) || (st.st_mode & 07777) != want.mode) {
          return tl::unexpected(path + " is not a file of mode " +
                                std::to_string(want.mode));
        }
        auto text = dispatch::ReadSmallFile(path, kMaxMetadataSize);
        if (!text || *text != want.value) {
          return tl::unexpected(path + " does not have the expected contents");
        }
        break;
      }
    }
  }
  return {};
}

// Replaces the farm at `final_path`, which differs from `plan`, when no
// group uses it and no program holds it.
tl::expected<void, std::string> Replace(const FarmHost& host,
                                        const Plan& plan,
                                        const std::string& farms,
                                        const std::string& final_path,
                                        const std::string& difference) {
  const std::string& fp = plan.farm.fingerprint;
  const std::string refused =
      "the farm " + final_path + " is not what this host needs (" +
      difference + ")";
  auto groups = GroupHostPaths(host);
  if (!groups) {
    return tl::unexpected(refused + ", and whether a group uses it cannot be "
                          "told: " + groups.error());
  }
  if (groups->count(final_path) != 0) {
    return tl::unexpected(refused + ", and a cvd group uses it. Fix: remove "
                          "the groups created on it (cvd rm), then retry");
  }
  const int farms_fd =
      open(farms.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (farms_fd < 0) {
    return tl::unexpected(Errno(farms));
  }
  auto lock = LockFarmExclusive(farms_fd, fp);
  if (!lock) {
    close(farms_fd);
    return tl::unexpected(refused + ", and " + lock.error() +
                          ". Fix: stop the groups created on it, then retry");
  }
  auto done = [&]() {
    if (*lock >= 0) {
      close(*lock);
    }
    close(farms_fd);
  };
  const std::string tmp_name = TempName(".tmp-", fp);
  const std::string tmp = Join(farms, tmp_name);
  if (auto ok = Build(plan, tmp); !ok) {
    RemoveTree(farms_fd, tmp_name);
    done();
    return tl::unexpected("cannot make the farm: " + ok.error());
  }
  const std::string trash_name = TempName(".trash-", fp);
  if (renameat(farms_fd, fp.c_str(), farms_fd, trash_name.c_str()) != 0 ||
      renameat(farms_fd, tmp_name.c_str(), farms_fd, fp.c_str()) != 0) {
    const std::string error = Errno(final_path);
    RemoveTree(farms_fd, tmp_name);
    done();
    return tl::unexpected("cannot replace the farm: " + error);
  }
  auto removed = RemoveTree(farms_fd, trash_name);
  done();
  if (!removed) {
    return tl::unexpected("the farm was replaced, but its old copy " +
                          Join(farms, trash_name) + " cannot be removed: " +
                          removed.error());
  }
  return {};
}

}  // namespace

tl::expected<Plan, std::string> PlanFarm(const FarmHost& host,
                                         const std::string& host_package) {
  Plan plan;
  Planner planner(host, plan);
  if (auto ok = planner.Run(host_package); !ok) {
    return tl::unexpected(ok.error());
  }
  return plan;
}

mode_t FarmDirMode(const std::string& rel) {
  return rel == "bin" ? 0700 : 0500;
}

tl::expected<void, std::string> VerifyFarm(const Plan& plan,
                                           const std::string& path) {
  std::map<std::string, Expected> expected;
  for (const auto& [rel, entry] : plan.entries) {
    expected[rel] = entry.kind == Entry::Kind::kDir
                        ? Expected{Expected::Kind::kDir, "", FarmDirMode(rel)}
                        : Expected{Expected::Kind::kLink, entry.target, 0};
  }
  expected[".cfvl"] = {Expected::Kind::kDir, "", FarmDirMode(".cfvl")};
  expected[dispatch::kFarmJsonPath] = {Expected::Kind::kFile, plan.farm_json,
                                       0400};
  expected[dispatch::kFarmInUsePath] = {Expected::Kind::kFile, "", 0400};
  expected[kFarmInputsPath] = {Expected::Kind::kFile, plan.fingerprint_input,
                               0400};
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) {
    return tl::unexpected(Errno(path));
  }
  if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
      (st.st_mode & 07777) != FarmDirMode("")) {
    return tl::unexpected(path + " is not a directory of this user, mode " +
                          std::to_string(FarmDirMode("")));
  }
  std::set<std::string> seen;
  if (auto ok = VerifyTree(path, "", expected, seen); !ok) {
    return ok;
  }
  for (const auto& [rel, want] : expected) {
    if (seen.count(rel) == 0) {
      return tl::unexpected(Join(path, rel) + " is missing");
    }
  }
  return {};
}

bool IsFingerprintName(std::string_view name) {
  if (name.size() != 64) {
    return false;
  }
  for (char c : name) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

tl::expected<std::string, std::string> PrepareFarmsDir(
    const std::string& farms_dir, bool create) {
  if (farms_dir.empty() || farms_dir[0] != '/') {
    return tl::unexpected("the farms directory " + farms_dir +
                          " is not an absolute path");
  }
  const size_t slash = farms_dir.rfind('/');
  const std::string parent = farms_dir.substr(0, slash);
  for (const std::string& dir : {parent, farms_dir}) {
    struct stat st {};
    if (lstat(dir.c_str(), &st) != 0) {
      if (errno != ENOENT || !create) {
        return tl::unexpected(Errno(dir));
      }
      if (dir == parent && !parent.empty()) {
        // Its own ancestors (~/.local/share) are the user's business: made
        // as mkdir -p would.
        std::string so_far;
        for (size_t i = 1; i <= parent.size(); ++i) {
          if (i == parent.size() || parent[i] == '/') {
            so_far = parent.substr(0, i);
            if (mkdir(so_far.c_str(), 0700) != 0 && errno != EEXIST) {
              return tl::unexpected(Errno(so_far));
            }
          }
        }
      } else if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
        return tl::unexpected(Errno(dir));
      }
      if (lstat(dir.c_str(), &st) != 0) {
        return tl::unexpected(Errno(dir));
      }
    }
    if (!S_ISDIR(st.st_mode)) {
      return tl::unexpected(dir + " is not a directory (a link is refused). "
                            "Fix: remove it");
    }
    if (st.st_uid != geteuid() || (st.st_mode & 022) != 0) {
      return tl::unexpected(dir + " must be a directory of this user that "
                            "nobody else may write. Fix: chmod 0700 " + dir);
    }
  }
  return Canonical(farms_dir);
}

namespace {

std::vector<std::string> Lines(const std::string& text) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    lines.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  return lines;
}

// The first input that differs, for a message.
std::string FirstDifference(const std::string& was, const std::string& now) {
  const auto a = Lines(was);
  const auto b = Lines(now);
  for (size_t i = 0; i < std::max(a.size(), b.size()); ++i) {
    const std::string old_line = i < a.size() ? a[i] : "(nothing)";
    const std::string new_line = i < b.size() ? b[i] : "(nothing)";
    if (old_line != new_line) {
      return "it was made with [" + old_line + "], which is now [" +
             new_line + "]";
    }
  }
  return "its fingerprint differs";
}

}  // namespace

namespace {

// A plan for the farm named `name`: farm.json records the name when it is
// not the plan's fingerprint (a farm refreshed in place).
void NamePlan(Plan& plan, const std::string& name) {
  plan.farm.name = name == plan.farm.fingerprint ? "" : name;
  plan.farm_json = dispatch::FarmJson(plan.farm);
}

// farms/.lock, shared: with other creations and refreshes, exclusive of gc.
tl::expected<int, std::string> LockFarmsShared(const std::string& farms) {
  const std::string lock_path = Join(farms, kFarmsLockName);
  const int lock = open(lock_path.c_str(),
                        O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (lock < 0) {
    return tl::unexpected(Errno(lock_path));
  }
  while (flock(lock, LOCK_SH) != 0) {
    if (errno != EINTR) {
      const std::string error = Errno(lock_path);
      close(lock);
      return tl::unexpected(error);
    }
  }
  return lock;
}

}  // namespace

tl::expected<void, std::string> VerifyExistingFarm(const FarmHost& host,
                                                   const std::string& farm) {
  auto root = Canonical(farm);
  if (!root) {
    return tl::unexpected("the farm " + root.error());
  }
  const std::string fix = dispatch::kRefreshGroupFix;
  // As a dispatcher sees it: version, name, official binaries, links.
  auto located = dispatch::LocateFarm(Join(*root, "bin/modem_simulator").c_str());
  if (!located) {
    return tl::unexpected(located.error());
  }
  for (const char* program : dispatch::kStampedPrograms) {
    auto official = dispatch::OfficialBinary(*located, program);
    if (!official) {
      return tl::unexpected(official.error());
    }
  }
  for (const char* program : dispatch::kDispatchedPrograms) {
    const std::string entry = Join(*root, std::string("bin/") + program);
    if (auto ok = dispatch::CheckFarmLinks(*located, host.prefix, program,
                                           entry.c_str());
        !ok) {
      return tl::unexpected(ok.error());
    }
  }
  // What it is made of, read again.
  auto plan = PlanFarm(host, located->host_package);
  if (!plan) {
    return tl::unexpected("the farm " + *root + " was made from the host "
                          "package " + located->host_package +
                          ", which cannot be planned again: " + plan.error() +
                          fix);
  }
  NamePlan(*plan, located->name.empty() ? plan->farm.fingerprint
                                        : located->name);
  if (plan->farm.fingerprint != located->fingerprint) {
    auto was = dispatch::ReadSmallFile(Join(*root, kFarmInputsPath),
                                       kMaxMetadataSize);
    return tl::unexpected(
        "the farm " + *root + " no longer matches what it was made from: " +
        (was ? FirstDifference(*was, plan->fingerprint_input)
             : Join(*root, kFarmInputsPath) + ": " + was.error()) +
        fix);
  }
  if (auto ok = VerifyFarm(*plan, *root); !ok) {
    return tl::unexpected("the farm " + *root + " was changed: " +
                          ok.error() + fix);
  }
  return {};
}

tl::expected<Created, std::string> CreateFarm(
    const FarmHost& host, const std::string& farms_dir,
    const std::string& host_package) {
  auto farms = PrepareFarmsDir(farms_dir, /*create=*/true);
  if (!farms) {
    return tl::unexpected(farms.error());
  }
  // Shared with other creations, exclusive of gc.
  auto lock = LockFarmsShared(*farms);
  if (!lock) {
    return tl::unexpected(lock.error());
  }
  struct Closer {
    int fd;
    ~Closer() { close(fd); }
  } closer{*lock};

  auto hp = Canonical(host_package);
  if (hp && (*hp == *farms || hp->rfind(*farms + "/", 0) == 0)) {
    return tl::unexpected(*hp + " is in the farms directory, not a host "
                          "package. Fix: give the directory cvd fetch put the "
                          "host tools in");
  }
  auto plan = PlanFarm(host, host_package);
  if (!plan) {
    return tl::unexpected(plan.error());
  }
  const std::string& fp = plan->farm.fingerprint;
  const std::string final_path = Join(*farms, fp);
  Created created{final_path};

  struct stat st {};
  if (lstat(final_path.c_str(), &st) == 0) {
    if (!S_ISDIR(st.st_mode)) {
      return tl::unexpected(final_path + " is not a directory. Fix: remove "
                            "it");
    }
    auto same = VerifyFarm(*plan, final_path);
    if (same) {
      created.reused = true;
      return created;
    }
    if (auto ok = Replace(host, *plan, *farms, final_path, same.error());
        !ok) {
      return tl::unexpected(ok.error());
    }
    created.replaced = true;
  } else if (errno != ENOENT) {
    return tl::unexpected(Errno(final_path));
  } else {
    const std::string tmp_name = TempName(".tmp-", fp);
    const std::string tmp = Join(*farms, tmp_name);
    auto built = Build(*plan, tmp);
    if (!built ||
        rename(tmp.c_str(), final_path.c_str()) != 0) {
      const int error = errno;
      const int farms_fd = open(farms->c_str(),
                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (farms_fd >= 0) {
        RemoveTree(farms_fd, tmp_name);
        close(farms_fd);
      }
      if (!built) {
        return tl::unexpected("cannot make the farm: " + built.error());
      }
      if (error != EEXIST && error != ENOTEMPTY) {
        return tl::unexpected("cannot rename the farm into place: " +
                              final_path + ": " + std::strerror(error));
      }
      // Another creation got there first: it must be the same farm.
      created.reused = true;
    }
  }
  if (auto ok = VerifyFarm(*plan, final_path); !ok) {
    return tl::unexpected("the farm " + final_path +
                          " is not what was made: " + ok.error());
  }
  return created;
}

namespace {

constexpr int kInUseRetries = 30;
constexpr auto kInUseRetryDelay = std::chrono::milliseconds(100);

int Exchange(const FarmHost& host, int dir_fd, const char* a, const char* b) {
  if (host.exchange) {
    return host.exchange(dir_fd, a, b);
  }
  return renameat2(dir_fd, a, dir_fd, b, RENAME_EXCHANGE);
}

std::string NoExchangeFix(const std::string& farms) {
  return ". The file system of " + farms + " cannot exchange two "
         "directories atomically (renameat2 RENAME_EXCHANGE), and a refresh "
         "is never done in pieces. Fix: keep the farms on a local file "
         "system (ext4, xfs, btrfs, tmpfs)";
}

// Exchanges two empty directories of its own in the farms directory, then
// removes them (gc removes them if this is interrupted).
tl::expected<void, std::string> ProbeExchange(const FarmHost& host,
                                              int farms_fd,
                                              const std::string& name,
                                              const std::string& farms) {
  const std::string a = TempName(".probe-", name);
  const std::string b = TempName(".probe-", name);
  if (mkdirat(farms_fd, a.c_str(), 0700) != 0) {
    return tl::unexpected(Errno(Join(farms, a)));
  }
  if (mkdirat(farms_fd, b.c_str(), 0700) != 0) {
    const std::string error = Errno(Join(farms, b));
    unlinkat(farms_fd, a.c_str(), AT_REMOVEDIR);
    return tl::unexpected(error);
  }
  const int status = Exchange(host, farms_fd, a.c_str(), b.c_str());
  const int error = errno;
  unlinkat(farms_fd, a.c_str(), AT_REMOVEDIR);
  unlinkat(farms_fd, b.c_str(), AT_REMOVEDIR);
  if (status != 0) {
    return tl::unexpected(
        std::string("a test exchange of two directories failed: ") +
        std::strerror(error) +
        (error == EINVAL || error == ENOSYS ? NoExchangeFix(farms)
                                            : std::string()));
  }
  return {};
}

}  // namespace

tl::expected<Refreshed, std::string> RefreshFarm(const FarmHost& host,
                                                 const std::string& farms_dir,
                                                 const std::string& farm,
                                                 const RefreshHook& hook) {
  auto farms = PrepareFarmsDir(farms_dir, /*create=*/false);
  if (!farms) {
    return tl::unexpected(farms.error());
  }
  auto root = Canonical(farm);
  if (!root) {
    return tl::unexpected("the farm " + root.error());
  }
  const size_t slash = root->rfind('/');
  const std::string name = root->substr(slash + 1);
  if (root->substr(0, slash) != *farms || !IsFingerprintName(name)) {
    return tl::unexpected(*root + " is not a farm of " + *farms +
                          ". Fix: give the host path of a VirtualLTE group");
  }
  auto lock = LockFarmsShared(*farms);
  if (!lock) {
    return tl::unexpected(lock.error());
  }
  struct Closer {
    int fd;
    ~Closer() {
      if (fd >= 0) close(fd);
    }
  } farms_lock{*lock};

  // What it was made from: only the host package is read from it.
  const std::string json_path = Join(*root, dispatch::kFarmJsonPath);
  auto text = dispatch::ReadSmallFile(json_path, kMaxMetadataSize);
  if (!text) {
    return tl::unexpected(json_path + ": " + text.error() +
                          ". Fix: recreate the group (cvd rm deletes its "
                          "data): this farm cannot be refreshed");
  }
  auto old_farm = dispatch::ParseFarmJson(json_path, *text);
  if (!old_farm) {
    return tl::unexpected(old_farm.error());
  }
  if (!(old_farm->name.empty() ? old_farm->fingerprint == name
                               : old_farm->name == name)) {
    return tl::unexpected("the farm " + *root + " is not named as " +
                          json_path + " records: it was moved or copied. "
                          "Fix: recreate the group (cvd rm deletes its data)");
  }
  auto plan = PlanFarm(host, old_farm->host_package);
  if (!plan) {
    return tl::unexpected("cannot refresh the farm " + *root + " (host "
                          "package " + old_farm->host_package + "): " +
                          plan.error());
  }
  NamePlan(*plan, name);
  Refreshed refreshed{*root};
  if (VerifyFarm(*plan, *root)) {
    return refreshed;  // already what this host needs
  }

  const int farms_fd =
      open(farms->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (farms_fd < 0) {
    return tl::unexpected(Errno(*farms));
  }
  Closer dir{farms_fd};
  // Before anything changes: the file system must exchange directories
  // atomically (NFS and some FUSE file systems cannot), tried on two empty
  // directories of its own.
  if (auto probed = ProbeExchange(host, farms_fd, name, *farms); !probed) {
    return tl::unexpected("cannot refresh the farm " + *root + ": " +
                          probed.error() + "; the farm was not changed");
  }
  // The group's programs may still be exiting (it was stopped just now).
  // Wait for them a short, bounded time; refuse, unchanged, after it.
  auto in_use = LockFarmExclusive(farms_fd, name);
  for (int i = 0; i < kInUseRetries && !in_use &&
                  in_use.error() == kFarmHeldByAProgram;
       ++i) {
    std::this_thread::sleep_for(kInUseRetryDelay);
    in_use = LockFarmExclusive(farms_fd, name);
  }
  if (!in_use) {
    return tl::unexpected("refusing to refresh the farm " + *root + ": " +
                          in_use.error() + ". Its group runs, or a program "
                          "of it is still exiting. Fix: stop the whole "
                          "group, then retry; the farm was not changed");
  }
  Closer held{*in_use};
  const std::string tmp_name = TempName(".tmp-", name);
  if (auto built = Build(*plan, Join(*farms, tmp_name)); !built) {
    RemoveTree(farms_fd, tmp_name);
    return tl::unexpected("cannot make the refreshed farm: " + built.error());
  }
  if (hook) hook("built");
  if (Exchange(host, farms_fd, tmp_name.c_str(), name.c_str()) != 0) {
    const int error = errno;
    RemoveTree(farms_fd, tmp_name);
    return tl::unexpected(
        "cannot exchange the farm " + *root + " with its refreshed copy: " +
        std::strerror(error) +
        (error == EINVAL || error == ENOSYS ? NoExchangeFix(*farms)
                                            : std::string()) +
        "; the farm was not changed");
  }
  if (hook) hook("exchanged");
  refreshed.changed = true;
  // The exchange itself, durable before "refreshed" is said.
  const int synced = fsync(farms_fd) == 0 ? 0 : errno;
  // The old copy now has the temporary name: out of the way, then removed.
  const std::string trash_name = TempName(".trash-", name);
  std::string old_name = tmp_name;
  if (renameat(farms_fd, tmp_name.c_str(), farms_fd, trash_name.c_str()) ==
      0) {
    old_name = trash_name;
  }
  if (auto removed = RemoveTree(farms_fd, old_name); !removed) {
    refreshed.leftover = Join(*farms, old_name) + " (" + removed.error() +
                         "; cuttlefish-virtuallte-farm gc removes it)";
  }
  if (auto ok = VerifyFarm(*plan, *root); !ok) {
    return tl::unexpected(
        "the farm " + *root + " was refreshed, but is not what was planned "
        "(were the host tools upgraded meanwhile?): " + ok.error() +
        ". It is complete, and its programs refuse it until it matches. "
        "Fix: refresh it again");
  }
  if (synced != 0) {
    return tl::unexpected(
        "the farm " + *root + " was refreshed, but " + *farms +
        " could not be synced (" + std::strerror(synced) + "): after a "
        "crash it may be the old farm again" +
        (refreshed.leftover.empty()
             ? std::string()
             : "; an old copy was left: " + refreshed.leftover) +
        ". Fix: correct the cause, then refresh it again");
  }
  return refreshed;
}

}  // namespace cuttlefish::farm
