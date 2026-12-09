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

// The farm generator and its gc, unprivileged: in process against a fake
// cuttlefish-common, host package and installation, and as the command (its
// test build) with the test dispatchers in the farms it makes.

#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "dispatch/farm.h"
#include "dispatch/unittest/test_util.h"
#include "farm/farm_host.h"
#include "farm/gc.h"
#include "farm/generator.h"

namespace cuttlefish::farm {
namespace {

namespace fs = std::filesystem;
using dispatch::testing::MakeDir;
using dispatch::testing::ReadFile;
using dispatch::testing::Symlink;
using dispatch::testing::TempDir;
using dispatch::testing::WriteFile;

std::string Canonical(const std::string& path) {
  char resolved[PATH_MAX];
  return realpath(path.c_str(), resolved) ? std::string(resolved)
                                          : std::string();
}

std::string Readlink(const std::string& path) {
  char buf[PATH_MAX];
  const ssize_t n = readlink(path.c_str(), buf, sizeof(buf) - 1);
  return n < 0 ? std::string() : std::string(buf, n);
}

bool Exists(const std::string& path) {
  struct stat st {};
  return lstat(path.c_str(), &st) == 0;
}

mode_t Mode(const std::string& path) {
  struct stat st {};
  lstat(path.c_str(), &st);
  return st.st_mode & 07777;
}

ino_t Inode(const std::string& path) {
  struct stat st {};
  lstat(path.c_str(), &st);
  return st.st_ino;
}

void Copy(const std::string& from, const std::string& to) {
  fs::create_directories(fs::path(to).parent_path());
  fs::copy_file(from, to, fs::copy_options::overwrite_existing);
  chmod(to.c_str(), 0755);
}

// Replaces `path` by a copy of itself under a new inode, as dpkg installs.
void Reinstall(const std::string& path) {
  Copy(path, path + ".dpkg-new");
  ASSERT_EQ(rename((path + ".dpkg-new").c_str(), path.c_str()), 0);
}

// Every entry under `root` (relative path -> what it is), not following
// links: "dir", "file:<contents>" or "link:<target>".
std::map<std::string, std::string> Snapshot(const std::string& root) {
  std::map<std::string, std::string> out;
  for (auto it = fs::recursive_directory_iterator(root);
       it != fs::recursive_directory_iterator(); ++it) {
    const std::string rel = it->path().lexically_relative(root).string();
    if (it->is_symlink()) {
      out[rel] = "link:" + Readlink(it->path());
    } else if (it->is_directory()) {
      out[rel] = "dir";
    } else {
      out[rel] = "file:" + ReadFile(it->path());
    }
  }
  return out;
}

// What cvd's own substitution does to a host directory, transcribed from
// v1.57.15 cvd/fetch/substitute.cc HostPackageSubstitution() without
// --host_substitutions or LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE.
void CvdSubstitution(const std::string& target_dir,
                     const std::string& common) {
  auto substitute = [](const std::string& target, const std::string& link) {
    struct stat st {};
    if (stat(target.c_str(), &st) != 0) {
      return;  // "Target file ... missing; not making substitution"
    }
    fs::create_directories(fs::path(link).parent_path());  // follows links
    const std::string tmp = link + ".tmp_" + std::to_string(getpid());
    ASSERT_EQ(symlink(target.c_str(), tmp.c_str()), 0) << tmp;
    ASSERT_EQ(rename(tmp.c_str(), link.c_str()), 0) << link;
  };
  substitute(common + "/bin/cvdalloc", target_dir + "/bin/cvdalloc");
  struct stat st {};
  if (stat((target_dir + "/etc/debian_substitution_marker").c_str(), &st) !=
      0) {
    return;
  }
  // WalkDirectory: the callback for every entry, recursion into what
  // DirectoryExists (stat, links followed) calls a directory.
  std::function<void(const std::string&)> walk = [&](const std::string& dir) {
    for (const auto& entry : fs::directory_iterator(dir)) {
      const std::string path = entry.path().string();
      struct stat s {};
      const bool is_dir = stat(path.c_str(), &s) == 0 && S_ISDIR(s.st_mode);
      if (!is_dir) {
        substitute(path, target_dir + path.substr(common.size()));
      } else {
        walk(path);
      }
    }
  };
  walk(common);
}

class FarmTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = Canonical(dir_.path());
    // cuttlefish-common, as cuttlefish-base (and -user) install it.
    for (const char* name :
         {"cvd", "cvdalloc", "run_cvd", "assemble_cvd", "modem_simulator",
          "webRTC", "cvd_internal_start", "launch_cvd", "operator"}) {
      Copy(CFVL_FAKE_PROGRAM, Common() + "/bin/" + name);
    }
    WriteFile(Common() + "/etc/modem_simulator/files/iccprofile_for_sim0.xml",
              "<official/>");
    WriteFile(Common() + "/lib64/libc++.so", "official libc++");
    WriteFile(Common() + "/usr/share/webrtc/assets/index.js", "official js");
    // A link to a directory (followed by cvd's walk) and a dangling link
    // (skipped by it).
    Symlink("usr/share", Common() + "/share");
    Symlink("nowhere", Common() + "/bin/broken");

    // The host package, as cvd fetch leaves it: Android's files, the marker,
    // and some links cvd fetch's own substitution already made.
    WriteFile(Package() + "/etc/debian_substitution_marker",
              "symlinks { link_name: \"bin/modem_simulator\" }\n");
    for (const char* name : {"run_cvd", "modem_simulator", "webRTC",
                             "assemble_cvd", "launch_cvd",
                             "process_sandboxer"}) {
      Copy(CFVL_FAKE_PROGRAM, Package() + "/bin/" + name);
      std::ofstream(Package() + "/bin/" + name, std::ios::app) << name;
    }
    Symlink(Common() + "/bin/cvd_internal_start",
            Package() + "/bin/cvd_internal_start");
    WriteFile(Package() + "/lib64/libandroid.so", "android lib");
    Symlink("libandroid.so", Package() + "/lib64/libalias.so");
    WriteFile(Package() + "/etc/only_android.txt", "android");
    WriteFile(Package() + "/etc/modem_simulator/files/iccprofile_for_sim0.xml",
              "<android/>");
    WriteFile(Package() + "/usr/share/webrtc/assets/android.js", "android js");

    // Our installation: the dispatchers and our programs.
    Copy(CFVL_TEST_DISPATCH_MODEM, Prefix() + "/dispatch/modem_simulator");
    Copy(CFVL_TEST_DISPATCH_WEBRTC, Prefix() + "/dispatch/webRTC");
    Copy(CFVL_FAKE_PROGRAM, Prefix() + "/bin/modem_simulator");
    Copy(CFVL_FAKE_PROGRAM, Prefix() + "/bin/webRTC");
    WriteFile(Prefix() + "/compat/manifest.json",
              ReadFile(CFVL_COMPAT_MANIFEST));
    MakeDir(CvdDir() + "/" + std::to_string(getuid()), 0750);
  }

  std::string Common() { return root_ + "/usr/lib/cuttlefish-common"; }
  std::string Package() { return root_ + "/fetched"; }
  std::string Prefix() { return root_ + "/usr/lib/cuttlefish-virtuallte"; }
  std::string CvdDir() { return root_ + "/var/tmp/cvd"; }
  std::string Farms() {
    return root_ + "/home/data/cuttlefish-virtuallte/farms";
  }

  FarmHost Host() {
    FarmHost host;
    host.common_dir = Common();
    host.prefix = Prefix();
    host.cvd_dirs = {CvdDir()};
    host.base_version = [this]() -> tl::expected<std::string, std::string> {
      return base_version_;
    };
    return host;
  }

  Created Create(const std::string& package = "") {
    auto created =
        CreateFarm(Host(), Farms(), package.empty() ? Package() : package);
    EXPECT_TRUE(created) << created.error();
    return created ? *created : Created{};
  }

  std::string Fingerprint(const std::string& package = "") {
    auto plan = PlanFarm(Host(), package.empty() ? Package() : package);
    EXPECT_TRUE(plan) << plan.error();
    return plan ? plan->farm.fingerprint : "";
  }

  // The group cvd create would make with --host_path=<farm>.
  std::string MakeGroup(const std::string& farm, const std::string& id) {
    const std::string link = CvdDir() + "/" + std::to_string(getuid()) + "/" +
                             id + "/artifacts/host_tools";
    Symlink(farm, link);
    return link;
  }

  std::set<std::string> FarmNames() {
    std::set<std::string> names;
    for (const auto& entry : fs::directory_iterator(Farms())) {
      names.insert(entry.path().filename().string());
    }
    names.erase(kFarmsLockName);
    return names;
  }

  // A shared lock on the farm's in-use file, as a dispatcher holds it.
  int HoldShared(const std::string& farm) {
    const int fd =
        open((farm + "/.cfvl/inuse").c_str(), O_RDONLY | O_CLOEXEC);
    EXPECT_GE(fd, 0);
    EXPECT_EQ(flock(fd, LOCK_SH | LOCK_NB), 0);
    return fd;
  }

  // Compares the farm with cvd's own substitution applied to a copy of the
  // host package: every path resolves to the same file, but the marker
  // (absent) and bin/modem_simulator, bin/webRTC (the dispatchers).
  void ExpectParity(const std::string& farm) {
    const std::string copy = root_ + "/cvd-view";
    fs::remove_all(copy);
    fs::copy(Package(), copy,
             fs::copy_options::recursive | fs::copy_options::copy_symlinks);
    CvdSubstitution(copy, Common());
    // Where a path of the copy leads, read as the host package.
    auto as_package = [&](const std::string& p) {
      std::string resolved = Canonical(p);
      if (resolved.rfind(copy + "/", 0) == 0) {
        resolved = Package() + resolved.substr(copy.size());
      }
      return resolved;
    };
    std::set<std::string> in_copy;
    for (auto it = fs::recursive_directory_iterator(copy);
         it != fs::recursive_directory_iterator(); ++it) {
      const std::string rel = it->path().lexically_relative(copy).string();
      in_copy.insert(rel);
      if (rel == kMarkerPath) {
        EXPECT_FALSE(Exists(farm + "/" + rel)) << rel;
        continue;
      }
      const std::string in_farm = farm + "/" + rel;
      ASSERT_TRUE(Exists(in_farm)) << rel;
      if (it->is_directory() && !it->is_symlink()) {
        EXPECT_TRUE(fs::is_directory(fs::symlink_status(in_farm))) << rel;
        continue;
      }
      if (rel == "bin/modem_simulator" || rel == "bin/webRTC") {
        EXPECT_EQ(Canonical(in_farm),
                  Canonical(Prefix() + "/dispatch/" +
                            fs::path(rel).filename().string()))
            << rel;
        continue;
      }
      EXPECT_EQ(Canonical(in_farm), as_package(it->path())) << rel;
      EXPECT_TRUE(fs::is_symlink(fs::symlink_status(in_farm))) << rel;
    }
    for (auto it = fs::recursive_directory_iterator(farm);
         it != fs::recursive_directory_iterator(); ++it) {
      const std::string rel = it->path().lexically_relative(farm).string();
      if (rel.rfind(".cfvl", 0) == 0) {
        continue;
      }
      EXPECT_EQ(in_copy.count(rel), 1u) << "only in the farm: " << rel;
    }
  }

  TempDir dir_;
  std::string root_;
  std::string base_version_ = "1.57.15";
};

// ------------------------------------------------------------ Layout

TEST_F(FarmTest, SubstitutionParityWithTheMarker) {
  const Created created = Create();
  ExpectParity(created.path);
  // "all": cuttlefish-common's files, even those the package lacks, and
  // through the directory link; the package's own files stay.
  EXPECT_EQ(Readlink(created.path + "/bin/run_cvd"), Common() + "/bin/run_cvd");
  EXPECT_EQ(Readlink(created.path + "/bin/operator"),
            Common() + "/bin/operator");
  EXPECT_EQ(Readlink(created.path + "/share/webrtc/assets/index.js"),
            Common() + "/share/webrtc/assets/index.js");
  EXPECT_EQ(Readlink(created.path + "/etc/modem_simulator/files/"
                                    "iccprofile_for_sim0.xml"),
            Common() + "/etc/modem_simulator/files/iccprofile_for_sim0.xml");
  EXPECT_EQ(Readlink(created.path + "/bin/process_sandboxer"),
            Package() + "/bin/process_sandboxer");
  EXPECT_EQ(Readlink(created.path + "/lib64/libalias.so"),
            Package() + "/lib64/libalias.so");
  EXPECT_FALSE(Exists(created.path + "/bin/broken"));
}

TEST_F(FarmTest, SubstitutionParityWithoutTheMarker) {
  fs::remove(Package() + "/etc/debian_substitution_marker");
  const Created created = Create();
  ExpectParity(created.path);
  // Only bin/cvdalloc.
  EXPECT_EQ(Readlink(created.path + "/bin/cvdalloc"),
            Common() + "/bin/cvdalloc");
  EXPECT_EQ(Readlink(created.path + "/bin/run_cvd"),
            Package() + "/bin/run_cvd");
  EXPECT_FALSE(Exists(created.path + "/bin/operator"));
  auto farm = dispatch::ParseFarmJson(
      "farm.json", ReadFile(created.path + "/.cfvl/farm.json"));
  ASSERT_TRUE(farm) << farm.error();
  EXPECT_EQ(farm->official_root, Package());
  EXPECT_EQ(farm->official_binaries.at("modem_simulator").path,
            Package() + "/bin/modem_simulator");
}

TEST_F(FarmTest, TheMarkerIsAbsent) {
  const Created created = Create();
  EXPECT_FALSE(Exists(created.path + "/" + kMarkerPath));
  EXPECT_TRUE(fs::is_directory(fs::symlink_status(created.path + "/etc")));
}

TEST_F(FarmTest, TheDispatchersAreLinkedAndFarmJsonRecordsTheOfficialFiles) {
  const Created created = Create();
  EXPECT_EQ(Readlink(created.path + "/bin/modem_simulator"),
            Prefix() + "/dispatch/modem_simulator");
  EXPECT_EQ(Readlink(created.path + "/bin/webRTC"),
            Prefix() + "/dispatch/webRTC");
  auto farm = dispatch::ParseFarmJson(
      "farm.json", ReadFile(created.path + "/.cfvl/farm.json"));
  ASSERT_TRUE(farm) << farm.error();
  EXPECT_EQ(farm->official_root, Common());
  EXPECT_EQ(farm->fingerprint, fs::path(created.path).filename().string());
  EXPECT_EQ(farm->virtuallte_version, dispatch::kVirtualLteVersion);
  EXPECT_EQ(farm->cuttlefish_base_version, "1.57.15");
  for (const char* program : dispatch::kStampedPrograms) {
    EXPECT_EQ(farm->official_binaries.at(program),
              *dispatch::StampFile(Common() + "/bin/" + program));
  }
  // What a dispatcher reads from it: the farm, the official binaries.
  auto located =
      dispatch::LocateFarm((created.path + "/bin/modem_simulator").c_str());
  ASSERT_TRUE(located) << located.error();
  EXPECT_TRUE(dispatch::OfficialBinary(*located, "modem_simulator"));
  EXPECT_TRUE(dispatch::OfficialBinary(*located, "webRTC"));
}

TEST_F(FarmTest, ModesOwnerAndInUseFile) {
  const Created created = Create();
  EXPECT_EQ(Mode(created.path), 0500u);
  EXPECT_EQ(Mode(created.path + "/bin"), 0700u);
  EXPECT_EQ(Mode(created.path + "/etc"), 0500u);
  EXPECT_EQ(Mode(created.path + "/lib64"), 0500u);
  EXPECT_EQ(Mode(created.path + "/.cfvl"), 0500u);
  EXPECT_EQ(Mode(created.path + "/.cfvl/farm.json"), 0400u);
  EXPECT_EQ(Mode(created.path + "/.cfvl/inuse"), 0400u);
  EXPECT_EQ(Mode(created.path + "/.cfvl/inputs"), 0400u);
  EXPECT_EQ(ReadFile(created.path + "/.cfvl/inuse"), "");
  EXPECT_EQ(Mode(Farms()), 0700u);
  EXPECT_EQ(Mode(fs::path(Farms()).parent_path().string()), 0700u);
  // Nothing but bin/ can take a new entry.
  EXPECT_NE(mkdir((created.path + "/etc/new").c_str(), 0700), 0);
  EXPECT_NE(symlink("x", (created.path + "/new").c_str()), 0);
}

TEST_F(FarmTest, DanglingMarkerLinkIsNoMarker) {
  // cvd's FileExists() follows the link: no "all" substitution.
  fs::remove(Package() + "/etc/debian_substitution_marker");
  Symlink("nowhere", Package() + "/etc/debian_substitution_marker");
  auto plan = PlanFarm(Host(), Package());
  ASSERT_TRUE(plan) << plan.error();
  EXPECT_FALSE(plan->marker);
  EXPECT_EQ(plan->farm.official_root, Package());
  EXPECT_EQ(plan->entries.count(kMarkerPath), 0u);
  const Created created = Create();
  ExpectParity(created.path);
}

TEST_F(FarmTest, MarkerThroughALinkedDirectoryIsRefused) {
  // cvd would substitute "all" through the link, writing outside the farm.
  fs::rename(Package() + "/etc", root_ + "/real-etc");
  Symlink(root_ + "/real-etc", Package() + "/etc");
  auto plan = PlanFarm(Host(), Package());
  ASSERT_FALSE(plan);
  EXPECT_NE(plan.error().find("through a link to a directory"),
            std::string::npos)
      << plan.error();
}

// ---------------------------------------------------------------- Verify

TEST_F(FarmTest, VerifyPassesOnAFarmCvdStarted) {
  const Created created = Create();
  auto ok = VerifyExistingFarm(Host(), created.path);
  EXPECT_TRUE(ok) << ok.error();
  const std::string tmp = created.path + "/bin/cvdalloc.tmp_12_34";
  ASSERT_EQ(symlink((Common() + "/bin/cvdalloc").c_str(), tmp.c_str()), 0);
  ASSERT_EQ(rename(tmp.c_str(), (created.path + "/bin/cvdalloc").c_str()), 0);
  ok = VerifyExistingFarm(Host(), created.path);
  EXPECT_TRUE(ok) << ok.error();
}

TEST_F(FarmTest, VerifyNamesARelinkedDispatcher) {
  const Created created = Create();
  // cvd start --host_substitutions=bin/webRTC.
  const std::string tmp = created.path + "/bin/webRTC.tmp_1_2";
  ASSERT_EQ(symlink((Common() + "/bin/webRTC").c_str(), tmp.c_str()), 0);
  ASSERT_EQ(rename(tmp.c_str(), (created.path + "/bin/webRTC").c_str()), 0);
  auto r = VerifyExistingFarm(Host(), created.path);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find(created.path + "/bin/webRTC leads to " + Common() +
                           "/bin/webRTC"),
            std::string::npos)
      << r.error();
  EXPECT_NE(r.error().find("--host_substitutions"), std::string::npos);
}

TEST_F(FarmTest, VerifyNamesAMarker) {
  const Created created = Create();
  ASSERT_EQ(chmod((created.path + "/etc").c_str(), 0700), 0);
  WriteFile(created.path + "/etc/debian_substitution_marker", "");
  auto r = VerifyExistingFarm(Host(), created.path);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("debian_substitution_marker exists"),
            std::string::npos)
      << r.error();
}

TEST_F(FarmTest, VerifyNamesAStaleOfficialBinary) {
  const Created created = Create();
  Reinstall(Common() + "/bin/webRTC");
  auto r = VerifyExistingFarm(Host(), created.path);
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error().find(dispatch::kStaleFarm), 0u) << r.error();
  EXPECT_NE(r.error().find(dispatch::kRefreshGroupFix), std::string::npos);
}

TEST_F(FarmTest, VerifyNamesAChangedInput) {
  const Created created = Create();
  WriteFile(Package() + "/etc/only_android.txt", "android 2");
  auto r = VerifyExistingFarm(Host(), created.path);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("no longer matches what it was made from"),
            std::string::npos)
      << r.error();
  EXPECT_NE(r.error().find("etc/only_android.txt"), std::string::npos)
      << r.error();
}

TEST_F(FarmTest, VerifyNamesAChangedEntry) {
  const Created created = Create();
  // Any other link of bin/ replaced: it leads elsewhere than at creation.
  ASSERT_EQ(unlink((created.path + "/bin/run_cvd").c_str()), 0);
  ASSERT_EQ(symlink("/bin/true", (created.path + "/bin/run_cvd").c_str()), 0);
  auto r = VerifyExistingFarm(Host(), created.path);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("was changed"), std::string::npos) << r.error();
  EXPECT_NE(r.error().find("bin/run_cvd is not a link to"), std::string::npos)
      << r.error();
}

TEST_F(FarmTest, VerifyRefusesWhatIsNotAFarm) {
  EXPECT_FALSE(VerifyExistingFarm(Host(), Package()));
  EXPECT_FALSE(VerifyExistingFarm(Host(), root_ + "/missing"));
}

// ------------------------------------------------------------ Creation

TEST_F(FarmTest, CreationIsAtomicAndReused) {
  const Created first = Create();
  EXPECT_FALSE(first.reused);
  EXPECT_EQ(fs::path(first.path).parent_path().string(), Farms());
  EXPECT_TRUE(IsFingerprintName(fs::path(first.path).filename().string()));
  EXPECT_EQ(FarmNames(), std::set<std::string>{
                             fs::path(first.path).filename().string()});
  const ino_t inode = Inode(first.path);
  const ino_t json = Inode(first.path + "/.cfvl/farm.json");
  const auto before = Snapshot(first.path);
  const Created second = Create();
  EXPECT_TRUE(second.reused);
  EXPECT_FALSE(second.replaced);
  EXPECT_EQ(second.path, first.path);
  EXPECT_EQ(Inode(second.path), inode);
  EXPECT_EQ(Inode(second.path + "/.cfvl/farm.json"), json);
  EXPECT_EQ(Snapshot(second.path), before);
}

TEST_F(FarmTest, ConcurrentCreationsAgree) {
  std::vector<pid_t> children;
  for (int i = 0; i < 6; ++i) {
    const pid_t pid = fork();
    if (pid == 0) {
      auto created = CreateFarm(Host(), Farms(), Package());
      _exit(created ? 0 : 1);
    }
    children.push_back(pid);
  }
  for (pid_t pid : children) {
    int status = 0;
    waitpid(pid, &status, 0);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }
  EXPECT_EQ(FarmNames(), std::set<std::string>{Fingerprint()});
}

TEST_F(FarmTest, AnyInputChangeGivesAnotherFarm) {
  std::set<std::string> fingerprints = {Fingerprint()};
  auto changed = [&](const char* what) {
    const std::string fp = Fingerprint();
    EXPECT_EQ(fingerprints.count(fp), 0u) << what;
    fingerprints.insert(fp);
  };
  WriteFile(Package() + "/etc/only_android.txt", "android 2");
  changed("a host package file");
  WriteFile(Package() + "/etc/new.txt", "new");
  changed("a new host package file");
  WriteFile(Common() + "/lib64/libc++.so", "official libc++ 2");
  changed("an official file");
  Reinstall(Common() + "/bin/webRTC");
  changed("an official binary reinstalled (same contents, new inode)");
  base_version_ = "1.57.16";
  changed("the cuttlefish-base version");
  std::ofstream(Prefix() + "/dispatch/webRTC", std::ios::app) << "x";
  changed("a dispatcher");
  std::ofstream(Prefix() + "/bin/modem_simulator", std::ios::app) << "x";
  changed("our modem");
  // The same files elsewhere: the farm's links would differ.
  fs::copy(Package(), root_ + "/fetched2",
           fs::copy_options::recursive | fs::copy_options::copy_symlinks);
  EXPECT_NE(Fingerprint(root_ + "/fetched2"), Fingerprint());
  fs::remove(Package() + "/etc/debian_substitution_marker");
  changed("the marker");
  // Nothing changed: the same farm.
  EXPECT_EQ(Fingerprint(), Fingerprint());
}

TEST_F(FarmTest, NewInputsMakeANewFarmAndLeaveTheOldOne) {
  const Created old_farm = Create();
  const auto before = Snapshot(old_farm.path);
  Reinstall(Common() + "/bin/modem_simulator");
  const Created new_farm = Create();
  EXPECT_NE(new_farm.path, old_farm.path);
  EXPECT_FALSE(new_farm.reused);
  EXPECT_EQ(Snapshot(old_farm.path), before);
  EXPECT_EQ(FarmNames().size(), 2u);
}

TEST_F(FarmTest, CvdallocReplacementIsTolerated) {
  const Created created = Create();
  // What cvd start does at every start: a temporary link renamed over
  // bin/cvdalloc, with the same target; an interrupted one leaves the
  // temporary link.
  const std::string tmp = created.path + "/bin/cvdalloc.tmp_12_34";
  ASSERT_EQ(symlink((Common() + "/bin/cvdalloc").c_str(), tmp.c_str()), 0);
  ASSERT_EQ(rename(tmp.c_str(), (created.path + "/bin/cvdalloc").c_str()), 0);
  ASSERT_EQ(symlink((Common() + "/bin/cvdalloc").c_str(),
                    (created.path + "/bin/cvdalloc.tmp_56_78").c_str()),
            0);
  const Created again = Create();
  EXPECT_TRUE(again.reused);
  EXPECT_FALSE(again.replaced);
}

TEST_F(FarmTest, DamagedFarmIsReplacedWhenUnused) {
  const Created created = Create();
  // Our dispatcher link reverted, as a development-only substitution would.
  ASSERT_EQ(unlink((created.path + "/bin/modem_simulator").c_str()), 0);
  ASSERT_EQ(symlink((Common() + "/bin/modem_simulator").c_str(),
                    (created.path + "/bin/modem_simulator").c_str()),
            0);
  const Created again = Create();
  EXPECT_TRUE(again.replaced);
  EXPECT_EQ(again.path, created.path);
  EXPECT_EQ(Readlink(again.path + "/bin/modem_simulator"),
            Prefix() + "/dispatch/modem_simulator");
  EXPECT_EQ(FarmNames(), std::set<std::string>{Fingerprint()});
}

TEST_F(FarmTest, DamagedFarmInUseIsAnError) {
  const Created created = Create();
  ASSERT_EQ(unlink((created.path + "/bin/webRTC").c_str()), 0);
  const int held = HoldShared(created.path);
  auto refused = CreateFarm(Host(), Farms(), Package());
  ASSERT_FALSE(refused);
  EXPECT_NE(refused.error().find("a running program holds it"),
            std::string::npos)
      << refused.error();
  EXPECT_NE(refused.error().find("bin/webRTC is missing"), std::string::npos)
      << refused.error();
  close(held);
  MakeGroup(created.path, "1000");
  refused = CreateFarm(Host(), Farms(), Package());
  ASSERT_FALSE(refused);
  EXPECT_NE(refused.error().find("a cvd group uses it"), std::string::npos)
      << refused.error();
  EXPECT_FALSE(Exists(created.path + "/bin/webRTC"));  // left as it was
}

TEST_F(FarmTest, RefusedHostPackages) {
  const Created created = Create();
  auto as_package = [&](const std::string& dir) {
    auto r = CreateFarm(Host(), Farms(), dir);
    EXPECT_FALSE(r) << dir;
    return r ? std::string() : r.error();
  };
  EXPECT_NE(as_package(created.path).find("farms directory"),
            std::string::npos);
  EXPECT_NE(as_package(Farms()).find("farms directory"), std::string::npos);
  // A farm elsewhere (its metadata is what tells it).
  WriteFile(root_ + "/farm-copy/.cfvl/farm.json",
            ReadFile(created.path + "/.cfvl/farm.json"));
  EXPECT_NE(as_package(root_ + "/farm-copy").find("is a farm"),
            std::string::npos);
  EXPECT_NE(as_package(root_ + "/missing").find("missing"),
            std::string::npos);
  WriteFile(root_ + "/plain", "x");
  EXPECT_NE(as_package(root_ + "/plain").find("not a directory"),
            std::string::npos);
  fs::copy(Package(), root_ + "/with-cfvl",
           fs::copy_options::recursive | fs::copy_options::copy_symlinks);
  WriteFile(root_ + "/with-cfvl/.cfvl/x", "");
  EXPECT_NE(as_package(root_ + "/with-cfvl").find(".cfvl"),
            std::string::npos);
  // cvd would write through a link of the package (lib64 -> elsewhere).
  fs::copy(Package(), root_ + "/linked",
           fs::copy_options::recursive | fs::copy_options::copy_symlinks);
  fs::remove_all(root_ + "/linked/lib64");
  MakeDir(root_ + "/elsewhere", 0755);
  Symlink(root_ + "/elsewhere", root_ + "/linked/lib64");
  EXPECT_NE(as_package(root_ + "/linked").find("not a directory in the host "
                                                "package"),
            std::string::npos);
  EXPECT_TRUE(fs::is_empty(root_ + "/elsewhere"));
  // A package without a modem the farm can stand for.
  fs::copy(Package(), root_ + "/no-modem",
           fs::copy_options::recursive | fs::copy_options::copy_symlinks);
  fs::remove(root_ + "/no-modem/etc/debian_substitution_marker");
  fs::remove(root_ + "/no-modem/bin/modem_simulator");
  EXPECT_NE(as_package(root_ + "/no-modem").find("bin/modem_simulator"),
            std::string::npos);
}

TEST_F(FarmTest, MissingInstallationOrBaseIsAnError) {
  base_version_ = "";
  FarmHost host = Host();
  host.base_version = []() -> tl::expected<std::string, std::string> {
    return tl::unexpected(std::string("cuttlefish-base is not installed"));
  };
  auto r = CreateFarm(host, Farms(), Package());
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("cuttlefish-base is not installed"),
            std::string::npos);
  fs::remove(Prefix() + "/dispatch/webRTC");
  r = CreateFarm(Host(), Farms(), Package());
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("reinstall cuttlefish-virtuallte"),
            std::string::npos)
      << r.error();
}

// No farm for another Cuttlefish line, nor when the line is not known.
TEST_F(FarmTest, AnotherLineMakesNoFarm) {
  for (const char* version :
       {"1.59~git202612032038.b9bcd432", "1.58~", "1.57.14", "1:1.57.15"}) {
    base_version_ = version;
    auto r = CreateFarm(Host(), Farms(), Package());
    ASSERT_FALSE(r) << version;
    EXPECT_NE(r.error().find("cuttlefish-base " + std::string(version) +
                             " is installed, outside"),
              std::string::npos)
        << r.error();
    EXPECT_NE(r.error().find(">= 1.57.15~, << 1.58~"), std::string::npos);
    EXPECT_NE(r.error().find("allow_unqualified_host does not apply"),
              std::string::npos);
  }
  FarmHost host = Host();
  host.base_version = []() -> tl::expected<std::string, std::string> {
    return tl::unexpected(std::string("cannot run /usr/bin/dpkg-query"));
  };
  auto r = CreateFarm(host, Farms(), Package());
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("cannot be determined (cannot run "
                           "/usr/bin/dpkg-query)"),
            std::string::npos)
      << r.error();
  host.base_version = nullptr;
  EXPECT_FALSE(CreateFarm(host, Farms(), Package()));
  fs::remove(Prefix() + "/compat/manifest.json");
  base_version_ = "1.57.15";
  r = CreateFarm(Host(), Farms(), Package());
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("compat/manifest.json"), std::string::npos)
      << r.error();
  // No farm was made (the farms directory may hold its lock file).
  if (fs::exists(Farms())) {
    for (const auto& entry : fs::directory_iterator(Farms())) {
      EXPECT_FALSE(entry.is_directory()) << entry.path();
    }
  }
}

TEST_F(FarmTest, FarmsDirMustBeTheUsers) {
  MakeDir(Farms(), 0777);
  auto r = CreateFarm(Host(), Farms(), Package());
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("nobody else may write"), std::string::npos);
  fs::remove(Farms());
  MakeDir(root_ + "/other", 0700);
  Symlink(root_ + "/other", Farms());
  r = CreateFarm(Host(), Farms(), Package());
  ASSERT_FALSE(r);
  EXPECT_TRUE(fs::is_empty(root_ + "/other"));
}

TEST_F(FarmTest, FarmsDirFromTheEnvironment) {
  const char* old_xdg = getenv("XDG_DATA_HOME");
  const std::string saved_xdg = old_xdg ? old_xdg : "";
  const std::string saved_home = getenv("HOME") ? getenv("HOME") : "";
  setenv("XDG_DATA_HOME", "/x/data/", 1);
  EXPECT_EQ(*FarmsDirFromEnvironment(), "/x/data/cuttlefish-virtuallte/farms");
  setenv("XDG_DATA_HOME", "relative", 1);
  setenv("HOME", "/home/u", 1);
  EXPECT_EQ(*FarmsDirFromEnvironment(),
            "/home/u/.local/share/cuttlefish-virtuallte/farms");
  unsetenv("XDG_DATA_HOME");
  EXPECT_EQ(*FarmsDirFromEnvironment(),
            "/home/u/.local/share/cuttlefish-virtuallte/farms");
  setenv("HOME", saved_home.c_str(), 1);
  if (old_xdg) {
    setenv("XDG_DATA_HOME", saved_xdg.c_str(), 1);
  }
}

// ------------------------------------------------------------ gc

TEST_F(FarmTest, GcRemovesAFreeFarmAndKeepsAHeldOne) {
  const Created a = Create();
  fs::copy(Package(), root_ + "/fetched2",
           fs::copy_options::recursive | fs::copy_options::copy_symlinks);
  const Created b = Create(root_ + "/fetched2");
  const int held = HoldShared(b.path);
  auto report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  EXPECT_FALSE(report->busy);
  EXPECT_EQ(report->removed,
            std::vector<std::string>{fs::path(a.path).filename().string()});
  ASSERT_EQ(report->kept.size(), 1u);
  EXPECT_EQ(report->kept[0].first, fs::path(b.path).filename().string());
  EXPECT_EQ(report->kept[0].second, "a running program holds it");
  EXPECT_FALSE(Exists(a.path));
  EXPECT_TRUE(Exists(b.path + "/bin/modem_simulator"));
  close(held);
  report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  EXPECT_EQ(report->removed.size(), 1u);
  EXPECT_TRUE(FarmNames().empty());
  // The farms' targets are untouched.
  EXPECT_EQ(ReadFile(Common() + "/lib64/libc++.so"), "official libc++");
  EXPECT_EQ(ReadFile(Package() + "/lib64/libandroid.so"), "android lib");
  EXPECT_TRUE(Exists(Prefix() + "/dispatch/modem_simulator"));
}

TEST_F(FarmTest, GcKeepsTheFarmOfAGroup) {
  const Created created = Create();
  const std::string link = MakeGroup(created.path, "1765000000");
  // A group whose host tools are gone uses nothing.
  MakeGroup(root_ + "/gone", "1765000001");
  // Other files of cvd's per-user directory.
  WriteFile(CvdDir() + "/" + std::to_string(getuid()) +
                "/instance_database.binpb",
            "");
  auto report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  EXPECT_TRUE(report->removed.empty());
  ASSERT_EQ(report->kept.size(), 1u);
  EXPECT_EQ(report->kept[0].second, "a cvd group uses it");
  // Through another path to the farm: still the same farm.
  fs::remove(link);
  Symlink(Farms(), root_ + "/alias");
  Symlink(root_ + "/alias/" + fs::path(created.path).filename().string(),
          link);
  report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  EXPECT_TRUE(report->removed.empty());
  fs::remove(link);  // cvd rm
  report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  EXPECT_EQ(report->removed.size(), 1u);
}

TEST_F(FarmTest, GcFailsClosedWhenTheGroupsCannotBeRead) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "root reads any directory";
  }
  const Created created = Create();
  const std::string user_dir = CvdDir() + "/" + std::to_string(getuid());
  ASSERT_EQ(chmod(user_dir.c_str(), 0), 0);
  auto report = CollectGarbage(Host(), Farms());
  chmod(user_dir.c_str(), 0750);
  ASSERT_FALSE(report);
  EXPECT_NE(report.error().find("Nothing was removed"), std::string::npos);
  EXPECT_TRUE(Exists(created.path));
}

TEST_F(FarmTest, GcWaitsForCreations) {
  const Created created = Create();
  const int lock = open((Farms() + "/" + kFarmsLockName).c_str(),
                        O_RDWR | O_CLOEXEC);
  ASSERT_GE(lock, 0);
  ASSERT_EQ(flock(lock, LOCK_SH), 0);
  auto report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  EXPECT_TRUE(report->busy);
  EXPECT_TRUE(Exists(created.path));
  close(lock);
}

TEST_F(FarmTest, GcNeverFollowsLinks) {
  const Created created = Create();
  const std::string fp = fs::path(created.path).filename().string();
  // An outside directory, with files, that links lead to.
  WriteFile(root_ + "/outside/keep.txt", "keep");
  WriteFile(root_ + "/outside/inuse", "");
  WriteFile(root_ + "/outside/sub/deep.txt", "deep");
  const auto outside = Snapshot(root_ + "/outside");
  // In the farms directory: a link named like a farm, and leftovers that
  // are links.
  const std::string fake_fp(64, 'a');
  Symlink(root_ + "/outside", Farms() + "/" + fake_fp);
  Symlink(root_ + "/outside", Farms() + "/.tmp-link");
  Symlink(root_ + "/outside/keep.txt", Farms() + "/.trash-link");
  // In a farm: a link to the outside directory, and a dangling link.
  ASSERT_EQ(chmod(created.path.c_str(), 0700), 0);
  Symlink(root_ + "/outside", created.path + "/outlink");
  Symlink(root_ + "/nowhere", created.path + "/dangling");
  ASSERT_EQ(chmod(created.path.c_str(), 0500), 0);
  // A second farm whose .cfvl is a link to the outside directory.
  fs::copy(Package(), root_ + "/fetched2",
           fs::copy_options::recursive | fs::copy_options::copy_symlinks);
  const Created other = Create(root_ + "/fetched2");
  ASSERT_EQ(chmod(other.path.c_str(), 0700), 0);
  ASSERT_EQ(chmod((other.path + "/.cfvl").c_str(), 0700), 0);
  fs::remove_all(other.path + "/.cfvl");
  Symlink(root_ + "/outside", other.path + "/.cfvl");

  auto report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  std::set<std::string> removed(report->removed.begin(),
                                report->removed.end());
  EXPECT_EQ(removed, (std::set<std::string>{fp, ".tmp-link", ".trash-link"}));
  std::map<std::string, std::string> kept(report->kept.begin(),
                                          report->kept.end());
  EXPECT_EQ(kept.at(fake_fp), "not a directory");
  EXPECT_NE(kept.at(fs::path(other.path).filename().string()).find(".cfvl"),
            std::string::npos);
  EXPECT_EQ(Snapshot(root_ + "/outside"), outside);
  EXPECT_TRUE(fs::is_symlink(Farms() + "/" + fake_fp));
  EXPECT_EQ(ReadFile(Common() + "/lib64/libc++.so"), "official libc++");
}

TEST_F(FarmTest, GcSurvivesDanglingLinksAndRemovesLeftovers) {
  const Created created = Create();
  // The host package removed under the farm: its links dangle.
  ASSERT_EQ(fs::remove_all(Package()) > 0, true);
  // Leftovers of an interrupted creation and removal, read-only inside.
  MakeDir(Farms() + "/.tmp-x/bin", 0500);
  ASSERT_EQ(chmod((Farms() + "/.tmp-x").c_str(), 0500), 0);
  MakeDir(Farms() + "/.trash-y/etc", 0700);
  WriteFile(Farms() + "/.trash-y/etc/f", "", 0400);
  ASSERT_EQ(chmod((Farms() + "/.trash-y/etc").c_str(), 0500), 0);
  WriteFile(Farms() + "/unrelated", "mine");
  auto report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  std::set<std::string> removed(report->removed.begin(),
                                report->removed.end());
  EXPECT_EQ(removed,
            (std::set<std::string>{fs::path(created.path).filename().string(),
                                   ".tmp-x", ".trash-y"}));
  EXPECT_EQ(FarmNames(), std::set<std::string>{"unrelated"});
}

TEST_F(FarmTest, GcWithoutFarmsDirectoryDoesNothing) {
  auto report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  EXPECT_TRUE(report->removed.empty());
  EXPECT_FALSE(Exists(Farms()));
}

// ------------------------------------------------------------ The command

struct Ran {
  int status = -1;
  std::string out;
  std::string err;
};

// Runs argv with `env`; stdin at EOF.
Ran RunCommand(const std::vector<std::string>& argv,
               const std::vector<std::string>& env) {
  int out[2], err[2];
  if (pipe2(out, O_CLOEXEC) != 0 || pipe2(err, O_CLOEXEC) != 0) {
    return {};
  }
  const pid_t pid = fork();
  if (pid == 0) {
    dup2(out[1], 1);
    dup2(err[1], 2);
    const int null = open("/dev/null", O_RDONLY);
    dup2(null, 0);
    std::vector<char*> args, envp;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    for (const auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);
    execve(args[0], args.data(), envp.data());
    _exit(127);
  }
  close(out[1]);
  close(err[1]);
  Ran ran;
  auto drain = [](int fd, std::string& to) {
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) to.append(buf, n);
    close(fd);
  };
  drain(out[0], ran.out);
  drain(err[0], ran.err);
  int status = 0;
  waitpid(pid, &status, 0);
  ran.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return ran;
}

// ---------------------------------------------------------- Refresh

// After cuttlefish-base is reinstalled (or upgraded), the farm of a stopped
// group is refreshed in place: same path, which farm.json now records as
// its name, new contents, and a dispatcher locates it again.
TEST_F(FarmTest, RefreshKeepsThePathAndMakesTheFarmCurrent) {
  const Created created = Create();
  const std::string link = MakeGroup(created.path, "g1");
  Reinstall(Common() + "/bin/modem_simulator");
  ASSERT_FALSE(VerifyExistingFarm(Host(), created.path));
  auto r = RefreshFarm(Host(), Farms(), created.path);
  ASSERT_TRUE(r) << r.error();
  EXPECT_TRUE(r->changed);
  EXPECT_EQ(r->path, created.path);
  EXPECT_TRUE(r->leftover.empty()) << r->leftover;
  auto verified = VerifyExistingFarm(Host(), created.path);
  EXPECT_TRUE(verified) << verified.error();
  const std::string name = fs::path(created.path).filename().string();
  auto located =
      dispatch::LocateFarm((created.path + "/bin/modem_simulator").c_str());
  ASSERT_TRUE(located) << located.error();
  EXPECT_EQ(located->name, name);
  EXPECT_NE(located->fingerprint, name);
  EXPECT_EQ(FarmNames(), std::set<std::string>{name});  // nothing left over
  // Current: nothing to do.
  auto again = RefreshFarm(Host(), Farms(), created.path);
  ASSERT_TRUE(again) << again.error();
  EXPECT_FALSE(again->changed);
  // gc keeps it: its group still links to it.
  auto report = CollectGarbage(Host(), Farms());
  ASSERT_TRUE(report) << report.error();
  EXPECT_TRUE(fs::exists(created.path));
  fs::remove(link);
}

TEST_F(FarmTest, RefreshIsRefusedWhileAProgramHoldsTheFarm) {
  const Created created = Create();
  Reinstall(Common() + "/bin/webRTC");
  const auto before = Snapshot(created.path);
  const int held = HoldShared(created.path);
  auto r = RefreshFarm(Host(), Farms(), created.path);
  close(held);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("refusing to refresh"), std::string::npos)
      << r.error();
  EXPECT_NE(r.error().find("stop the whole group"), std::string::npos);
  EXPECT_EQ(Snapshot(created.path), before);
}

// A file system that cannot exchange two directories (NFS: EINVAL) is
// found by a test exchange before anything changes.
TEST_F(FarmTest, RefreshProbesTheExchangeBeforeAnyChange) {
  const Created created = Create();
  Reinstall(Common() + "/bin/webRTC");
  const auto before = Snapshot(created.path);
  FarmHost host = Host();
  int calls = 0;
  host.exchange = [&calls](int, const char*, const char*) {
    ++calls;
    errno = EINVAL;
    return -1;
  };
  auto r = RefreshFarm(host, Farms(), created.path);
  ASSERT_FALSE(r);
  EXPECT_EQ(calls, 1) << "only the probe";
  EXPECT_NE(r.error().find("cannot exchange two directories atomically"),
            std::string::npos)
      << r.error();
  EXPECT_NE(r.error().find("the farm was not changed"), std::string::npos);
  EXPECT_EQ(Snapshot(created.path), before);
  EXPECT_EQ(FarmNames(),
            std::set<std::string>{fs::path(created.path).filename().string()})
      << "no probe or temporary copy left";
}

// Programs of a group just stopped may still be exiting: the refresh waits
// for the in-use lock a short, bounded time.
TEST_F(FarmTest, RefreshWaitsBrieflyForProgramsStillExiting) {
  const Created created = Create();
  Reinstall(Common() + "/bin/webRTC");
  const int held = HoldShared(created.path);
  std::thread release([held] {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    close(held);
  });
  auto r = RefreshFarm(Host(), Farms(), created.path);
  release.join();
  ASSERT_TRUE(r) << r.error();
  EXPECT_TRUE(r->changed);
}

TEST_F(FarmTest, RefreshKeepsTheCuttlefishLine) {
  const Created created = Create();
  Reinstall(Common() + "/bin/webRTC");
  const auto before = Snapshot(created.path);
  base_version_ = "1.58.0";
  auto r = RefreshFarm(Host(), Farms(), created.path);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("1.58.0"), std::string::npos) << r.error();
  EXPECT_EQ(Snapshot(created.path), before);
}

TEST_F(FarmTest, RefreshRefusesWhatIsNotAFarmOfTheFarmsDirectory) {
  auto r = RefreshFarm(Host(), Farms(), Package());
  EXPECT_FALSE(r);
}

class FarmCommandTest : public FarmTest {
 protected:
  std::vector<std::string> ToolEnv() {
    return {"PATH=/usr/bin:/bin",
            "HOME=" + root_ + "/home",
            "XDG_DATA_HOME=" + root_ + "/home/data",
            "CFVL_TEST_COMMON_DIR=" + Common(),
            "CFVL_TEST_PREFIX=" + Prefix(),
            "CFVL_TEST_CVD_DIRS=" + CvdDir() + ":" + root_ + "/tmp/cvd",
            "CFVL_TEST_BASE_VERSION=1.57.15"};
  }
  Ran Tool(std::vector<std::string> args) {
    args.insert(args.begin(), CFVL_TEST_FARM_TOOL);
    return RunCommand(args, ToolEnv());
  }

  // What run_cvd gives the farm's bin/<program>, plus the dispatcher's
  // test seams (no activation: a native instance).
  Ran Dispatch(const std::string& farm, const std::string& program,
               const std::string& dump, bool* held_while_running = nullptr) {
    MakeDir(root_ + "/etc", 0755);
    const std::vector<std::string> env = {
        "PATH=/usr/bin:/bin",
        "CUTTLEFISH_INSTANCE=1",
        "ANDROID_HOST_OUT=" + farm,
        "CFVL_TEST_ETC_DIR=" + root_ + "/etc",
        "CFVL_TEST_ETC_OWNER=" + std::to_string(geteuid()),
        "CFVL_TEST_PREFIX=" + Prefix(),
        "CFVL_TEST_ERROR_DELAY_MS=0",
        "CFVL_DUMP_FILE=" + dump};
    if (held_while_running == nullptr) {
      return RunCommand({farm + "/bin/" + program}, env);
    }
    // The program keeps running while its stdin is open.
    int in[2];
    EXPECT_EQ(pipe2(in, O_CLOEXEC), 0);
    const pid_t pid = fork();
    if (pid == 0) {
      dup2(in[0], 0);
      for (int fd = 3; fd < 1024; ++fd) close(fd);
      const std::string path = farm + "/bin/" + program;
      std::vector<char*> envp;
      for (const auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
      envp.push_back(nullptr);
      char* args[] = {const_cast<char*>(path.c_str()), nullptr};
      execve(args[0], args, envp.data());
      _exit(127);
    }
    close(in[0]);
    for (int i = 0; i < 500 && !Exists(dump); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(Exists(dump));
    const Ran gc = Tool({"gc"});
    *held_while_running = gc.status == 0 &&
                          gc.out.find("a running program holds it") !=
                              std::string::npos &&
                          Exists(farm + "/.cfvl/inuse");
    close(in[1]);
    int status = 0;
    waitpid(pid, &status, 0);
    Ran ran;
    ran.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return ran;
  }
};

TEST_F(FarmCommandTest, CreatePrintsTheFarmAndGcRemovesIt) {
  const Ran created = Tool({"create", "--host-package", Package()});
  ASSERT_EQ(created.status, 0) << created.err;
  const std::string farm = created.out.substr(0, created.out.size() - 1);
  EXPECT_EQ(created.out, farm + "\n");
  EXPECT_EQ(fs::path(farm).parent_path().string(), Farms());
  ExpectParity(farm);
  const Ran again = Tool({"create", "--host-package=" + Package()});
  EXPECT_EQ(again.status, 0) << again.err;
  EXPECT_EQ(again.out, created.out);
  const Ran dir = Tool({"farms-dir"});
  EXPECT_EQ(dir.status, 0);
  EXPECT_EQ(dir.out, Farms() + "\n");
  const Ran gc = Tool({"gc"});
  EXPECT_EQ(gc.status, 0) << gc.err;
  EXPECT_EQ(gc.out, "removed " + fs::path(farm).filename().string() + "\n");
}

TEST_F(FarmCommandTest, CreateRefusesAnotherLine) {
  std::vector<std::string> env = ToolEnv();
  env.back() = "CFVL_TEST_BASE_VERSION=1.59~git202612032038.b9bcd432";
  const Ran ran = RunCommand(
      {CFVL_TEST_FARM_TOOL, "create", "--host-package", Package()}, env);
  EXPECT_EQ(ran.status, 1);
  EXPECT_NE(ran.err.find("cuttlefish-base 1.59~git202612032038.b9bcd432 is "
                         "installed, outside"),
            std::string::npos)
      << ran.err;
  EXPECT_EQ(ran.out, "");
  env.back() = "CFVL_TEST_BASE_VERSION_ERROR=dpkg-query failed";
  const Ran unknown = RunCommand(
      {CFVL_TEST_FARM_TOOL, "create", "--host-package", Package()}, env);
  EXPECT_EQ(unknown.status, 1);
  EXPECT_NE(unknown.err.find("cannot be determined (dpkg-query failed)"),
            std::string::npos)
      << unknown.err;
}

TEST_F(FarmCommandTest, UsageAndErrors) {
  EXPECT_EQ(Tool({}).status, 64);
  EXPECT_EQ(Tool({"create"}).status, 64);
  EXPECT_EQ(Tool({"create", "--host-package"}).status, 64);
  EXPECT_EQ(Tool({"create", "--nope", "x"}).status, 64);
  EXPECT_EQ(Tool({"gc", "x"}).status, 64);
  EXPECT_EQ(Tool({"frobnicate"}).status, 64);
  const Ran missing = Tool({"create", "--host-package", root_ + "/missing"});
  EXPECT_EQ(missing.status, 1);
  EXPECT_EQ(missing.err.find("cuttlefish-virtuallte-farm: ERROR: "), 0u)
      << missing.err;
  EXPECT_EQ(missing.out, "");
}

TEST_F(FarmCommandTest, VerifyCommand) {
  const Ran created = Tool({"create", "--host-package", Package()});
  ASSERT_EQ(created.status, 0) << created.err;
  const std::string farm = created.out.substr(0, created.out.size() - 1);
  const Ran ok = Tool({"verify", farm});
  EXPECT_EQ(ok.status, 0) << ok.err;
  EXPECT_EQ(ok.out, farm + ": verified\n");
  ASSERT_EQ(unlink((farm + "/bin/modem_simulator").c_str()), 0);
  ASSERT_EQ(symlink((Common() + "/bin/modem_simulator").c_str(),
                    (farm + "/bin/modem_simulator").c_str()),
            0);
  const Ran bad = Tool({"verify", farm});
  EXPECT_EQ(bad.status, 1);
  EXPECT_NE(bad.err.find("LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE"),
            std::string::npos)
      << bad.err;
  EXPECT_EQ(Tool({"verify"}).status, 64);
  EXPECT_EQ(Tool({"verify", farm, "x"}).status, 64);
}

TEST_F(FarmCommandTest, DetectNativeCommand) {
  // A fake /proc: the official modem of instance 1 runs.
  const std::string proc = root_ + "/proc";
  Symlink(Common() + "/bin/modem_simulator", proc + "/4321/exe");
  WriteFile(proc + "/4321/environ", std::string("CUTTLEFISH_INSTANCE=1") +
                                        std::string(1, '\0'));
  WriteFile(root_ + "/proc-locks", "");
  MakeDir(root_ + "/etc", 0755);
  std::vector<std::string> env = ToolEnv();
  for (std::string e : {"CFVL_TEST_ETC_DIR=" + root_ + "/etc",
                        "CFVL_TEST_RUN_DIR=" + root_ + "/run",
                        "CFVL_TEST_PROC_DIR=" + proc,
                        "CFVL_TEST_PROC_LOCKS=" + root_ + "/proc-locks"}) {
    env.push_back(e);
  }
  std::vector<std::string> argv = {CFVL_TEST_FARM_TOOL, "detect-native", "1"};
  const Ran native_by_design = RunCommand(argv, env);
  EXPECT_EQ(native_by_design.status, 0) << native_by_design.err;
  EXPECT_NE(native_by_design.out.find("no activation"), std::string::npos);
  WriteFile(root_ + "/etc/instance-1.conf", "user=u\n");
  // This test's cuttlefish-common is not /usr/lib/cuttlefish-common: without
  // the farm, the program is of unknown origin, not native.
  const Ran unknown = RunCommand(argv, env);
  EXPECT_EQ(unknown.status, 0) << unknown.err;
  EXPECT_NE(unknown.out.find("unknown origin"), std::string::npos)
      << unknown.out;
  EXPECT_EQ(RunCommand({CFVL_TEST_FARM_TOOL, "detect-native", "x"}, env).status,
            64);
  // With the farm: its official_root is where the official programs are.
  const Ran created = Tool({"create", "--host-package", Package()});
  ASSERT_EQ(created.status, 0) << created.err;
  const std::string farm = created.out.substr(0, created.out.size() - 1);
  argv.push_back("--farm");
  argv.push_back(farm);
  const Ran found = RunCommand(argv, env);
  EXPECT_EQ(found.status, 4) << found.err;
  EXPECT_NE(found.err.find("activated"), std::string::npos) << found.err;
  EXPECT_NE(found.err.find("running native"), std::string::npos) << found.err;
  EXPECT_EQ(RunCommand({CFVL_TEST_FARM_TOOL, "detect-native", "1", "--farm",
                        root_ + "/missing"},
                       env)
                .status,
            1);
}

TEST_F(FarmCommandTest, GcBusyExitsThree) {
  ASSERT_EQ(Tool({"create", "--host-package", Package()}).status, 0);
  const int lock = open((Farms() + "/" + kFarmsLockName).c_str(),
                        O_RDWR | O_CLOEXEC);
  ASSERT_GE(lock, 0);
  ASSERT_EQ(flock(lock, LOCK_SH), 0);
  const Ran gc = Tool({"gc"});
  EXPECT_EQ(gc.status, 3) << gc.err;
  close(lock);
}

TEST_F(FarmCommandTest, DispatchersRunFromAGeneratedFarmAndHoldIt) {
  const Ran created = Tool({"create", "--host-package", Package()});
  ASSERT_EQ(created.status, 0) << created.err;
  const std::string farm = created.out.substr(0, created.out.size() - 1);
  for (const char* program : {"modem_simulator", "webRTC"}) {
    const std::string dump = root_ + "/dump-" + program;
    bool held = false;
    const Ran ran = Dispatch(farm, program, dump, &held);
    EXPECT_EQ(ran.status, 0) << program;
    EXPECT_TRUE(held) << program << ": gc did not see the farm in use";
    // The official program ran, from cuttlefish-common, with the in-use file
    // inherited.
    const std::string text = ReadFile(dump);
    EXPECT_NE(text.find("exe\t" + Common() + "/bin/" + program + "\n"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("\t" + farm + "/.cfvl/inuse\tinherit"),
              std::string::npos)
        << text;
  }
  // Nothing runs from it any more: gc removes it.
  const Ran gc = Tool({"gc"});
  EXPECT_EQ(gc.out, "removed " + fs::path(farm).filename().string() + "\n");
}

TEST_F(FarmCommandTest, AReinstalledCuttlefishBaseMakesTheFarmStale) {
  const Ran created = Tool({"create", "--host-package", Package()});
  ASSERT_EQ(created.status, 0) << created.err;
  const std::string farm = created.out.substr(0, created.out.size() - 1);
  Reinstall(Common() + "/bin/modem_simulator");
  const std::string dump = root_ + "/dump-stale";
  const Ran ran = Dispatch(farm, "modem_simulator", dump);
  EXPECT_EQ(ran.status, 1);
  EXPECT_NE(ran.err.find(std::string("dispatcher: ERROR: ") +
                         dispatch::kStaleFarm),
            std::string::npos)
      << ran.err;
  EXPECT_FALSE(Exists(dump));
  // The generator makes a new farm for new groups, and leaves the old one.
  const Ran again = Tool({"create", "--host-package", Package()});
  ASSERT_EQ(again.status, 0) << again.err;
  EXPECT_NE(again.out, created.out);
  EXPECT_TRUE(Exists(farm + "/bin/modem_simulator"));
  const std::string new_farm = again.out.substr(0, again.out.size() - 1);
  EXPECT_EQ(Dispatch(new_farm, "modem_simulator", dump).status, 0);
}

// A refresh that stops midway (the process dies) leaves the old farm or
// the new one, each complete: never a mix. gc removes the leftover copy,
// and a new refresh completes it.
TEST_F(FarmCommandTest, RefreshInterruptedLeavesAValidFarm) {
  for (const std::string stage : {"built", "exchanged"}) {
    const Created created = Create();
    const std::string name = fs::path(created.path).filename().string();
    Reinstall(Common() + "/bin/modem_simulator");
    const auto before = Snapshot(created.path);
    std::vector<std::string> env = ToolEnv();
    env.push_back("CFVL_TEST_REFRESH_CRASH_AT=" + stage);
    const Ran crashed =
        RunCommand({CFVL_TEST_FARM_TOOL, "refresh", created.path}, env);
    EXPECT_EQ(crashed.status, 75) << stage << crashed.err;
    if (stage == "built") {
      EXPECT_EQ(Snapshot(created.path), before) << "the old farm, intact";
    } else {
      auto verified = VerifyExistingFarm(Host(), created.path);
      EXPECT_TRUE(verified) << stage << ": " << verified.error();
    }
    EXPECT_GT(FarmNames().size(), 1u) << "a leftover copy";
    // The leftover goes with gc (no group: the farm itself goes too
    // unless a group links it).
    const std::string link = MakeGroup(created.path, "g-" + stage);
    ASSERT_EQ(Tool({"gc"}).status, 0);
    EXPECT_EQ(FarmNames(), std::set<std::string>{name}) << stage;
    const Ran done = Tool({"refresh", created.path});
    EXPECT_EQ(done.status, 0) << done.err;
    EXPECT_NE(done.out.find(stage == "built" ? "refreshed"
                                             : "already current"),
              std::string::npos)
        << done.out;
    auto verified = VerifyExistingFarm(Host(), created.path);
    EXPECT_TRUE(verified) << stage << ": " << verified.error();
    fs::remove(link);
    ASSERT_EQ(Tool({"gc"}).status, 0);
  }
}

TEST_F(FarmCommandTest, ARawStartOnAStaleFarmNamesRefresh) {
  const Created created = Create();
  Reinstall(Common() + "/bin/modem_simulator");
  const Ran r = Dispatch(created.path, "modem_simulator", root_ + "/dump");
  EXPECT_EQ(r.status, 1);
  EXPECT_NE(r.err.find("cvd-virtuallte refresh"), std::string::npos)
      << r.err;
}

}  // namespace
}  // namespace cuttlefish::farm
