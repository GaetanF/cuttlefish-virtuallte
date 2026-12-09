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

#include "cli/cli.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "cli/activation_file.h"
#include "cli/args.h"
#include "cli/cvd.h"
#include "cli/processes.h"
#include "dispatch/activation.h"
#include "dispatch/farm.h"
#include "dispatch/files.h"
#include "dispatch/locks.h"
#include "dispatch/native_detect.h"
#include "dispatch/runtime.h"
#include "dispatch/sync.h"
#include "farm/gc.h"
#include "farm/generator.h"

namespace cuttlefish::cli {
namespace {

using dispatch::SyncResult;
using dispatch::SyncStatus;

struct Io {
  std::ostream& out;
  std::ostream& err;

  void Error(const std::string& message) const {
    err << kName << ": ERROR: " << message << "\n";
  }
  void Warning(const std::string& message) const {
    err << kName << ": WARNING: " << message << "\n";
  }
  void Say(const std::string& message) const {
    out << kName << ": " << message << "\n";
  }
};

constexpr char kUsageText[] =
    "usage: cvd-virtuallte <command> [arguments]\n"
    "\n"
    "Administrator commands (root only):\n"
    "  activate <N> --user=<user> --mbim-device=<path>\n"
    "           (--audio-socket=<path> | --audio-device=<ALSA PCM name>)\n"
    "           [--sandbox=on|off] [--allow-unqualified-host]\n"
    "  deactivate <N>\n"
    "  sync\n"
    "  check\n"
    "\n"
    "User commands (the instance's user, never root):\n"
    "  create <N> --host-tools=<dir> --product-path=<dir> [--nostart]\n"
    "         [cvd launch flags]\n"
    "  start <N> [cvd launch flags]\n"
    "  stop <N> [cvd stop flags]\n"
    "  restart <N> [cvd restart flags]\n"
    "  powerwash <N> [cvd powerwash flags]\n"
    "  remove <N>\n"
    "  status [<N>]\n"
    "  gc\n"
    "\n"
    "See docs/operations.md (/usr/share/doc/cuttlefish-virtuallte).\n";

int Usage(const Io& io, const std::string& why) {
  if (!why.empty()) {
    io.Error(why);
  }
  io.err << kUsageText;
  return kUsage;
}

std::string Errno(int error) { return std::strerror(error); }

// ------------------------------------------------------------- Sync

std::string SyncMeaning(SyncStatus status) {
  switch (status) {
    case SyncStatus::kDone:
      return "the lock files match the activation files";
    case SyncStatus::kInvalid:
      return "an activation file is invalid (above), so nothing was changed. "
             "Fix: correct or remove the file it names (cvd-virtuallte "
             "deactivate <N> removes one), then run cvd-virtuallte sync";
    case SyncStatus::kBlocked:
      return "a running instance blocks the change (above), so nothing was "
             "changed. Fix: stop that instance (cvd-virtuallte stop <N> as "
             "its user), then run cvd-virtuallte sync";
    case SyncStatus::kSystemError:
      return "the system failed (above). Fix: correct the cause, then run "
             "cvd-virtuallte sync; if a change itself failed, instances "
             "whose lock files do not match refuse to start until a sync "
             "succeeds";
    case SyncStatus::kBusy:
      return "another sync kept running, so nothing was changed. Fix: run "
             "cvd-virtuallte sync again once it ends";
    case SyncStatus::kNotRoot:
      return "the sync runs as root only. Fix: run it as root";
  }
  return "unknown sync status";
}

void Report(const Io& io, const SyncResult& result) {
  for (const std::string& change : result.changes) {
    io.out << dispatch::kSyncToolName << ": " << change << "\n";
  }
  for (const std::string& warning : result.warnings) {
    io.err << dispatch::kSyncToolName << ": WARNING: " << warning << "\n";
  }
  for (const std::string& problem : result.problems) {
    io.err << dispatch::kSyncToolName << ": ERROR: " << problem << "\n";
  }
}

int RunSync(const CliHost& host, const Io& io) {
  const SyncResult result = dispatch::SyncLocks(host.host);
  Report(io, result);
  if (result.status == SyncStatus::kDone) {
    io.Say("sync: " + SyncMeaning(result.status));
  } else {
    io.Error("sync (status " +
             std::to_string(static_cast<int>(result.status)) +
             "): " + SyncMeaning(result.status));
  }
  return static_cast<int>(result.status);
}

// ---------------------------------------------------------- Users

bool RunAsAdmin(const CliHost& host) {
  return getuid() == host.admin_uid && geteuid() == host.admin_uid;
}

bool RunAsRoot(const CliHost& host) {
  return getuid() == host.admin_uid || geteuid() == host.admin_uid;
}

int RefuseNonAdmin(const Io& io, const std::string& command) {
  io.Error("refusing to run " + command +
           " as a user: it changes /etc/cuttlefish-virtuallte and the lock "
           "files under /run/cuttlefish-virtuallte/locks, which only root "
           "may. Fix: run it as root (sudo cvd-virtuallte " + command +
           " ...)");
  return kWrongUser;
}

int RefuseRoot(const Io& io, const std::string& command) {
  io.Error("refusing to run " + command +
           " as root: cvd keeps groups per user, a farm belongs to the user "
           "who runs cvd, and an activated instance runs only as the user "
           "its activation names. Fix: run it as that user (for example "
           "sudo -u <user> cvd-virtuallte " + command + " ...)");
  return kWrongUser;
}

// ------------------------------------------------- Administrator

// Refuses when instance N runs at all (docs/operations.md, "When an
// instance counts as running"). kOk, kBlocked or kSystem.
int RefuseRunning(const CliHost& host, const Io& io, int instance,
                  const std::string& command) {
  auto activity = CheckInstanceActivity(host, instance);
  if (!activity) {
    io.Error("cannot tell whether instance " + std::to_string(instance) +
             " runs: " + activity.error() +
             ". Fix: correct the cause, then run cvd-virtuallte " + command +
             " again");
    return kSystem;
  }
  const std::string n = std::to_string(instance);
  if (!activity->running.empty()) {
    for (const std::string& line : activity->running) {
      io.Error(line);
    }
    io.Error("instance " + n +
             " is running, and an activation may change only while its "
             "instance is stopped: its two programs would disagree on "
             "whether it is activated. Fix: stop it (as its user: "
             "cvd-virtuallte stop " + n +
             ", or cvd stop for a native group), then run cvd-virtuallte " +
             command + " again");
    return kBlocked;
  }
  if (activity->undetermined > 0) {
    io.Error(std::to_string(activity->undetermined) +
             " run_cvd, modem_simulator or webRTC processes could not be "
             "read, so instance " + n +
             " cannot be shown to be stopped. Fix: run cvd-virtuallte " +
             command + " again; if this persists, find them with "
             "pgrep -a 'run_cvd|modem_simulator|webRTC'");
    return kBlocked;
  }
  std::string lock_file;
  if (CvdInstanceAllocated(host, instance, &lock_file)) {
    io.Say("note: instance " + n + " belongs to a cvd group (" + lock_file +
           " says in use), which is stopped: its next start uses the "
           "change");
  }
  return kOk;
}

// The sync after an activation change; on failure the change is undone:
// <path> gets `previous` back (removed when nullopt).
int SyncOrUndo(const CliHost& host, const Io& io, int instance,
               const std::optional<std::string>& previous) {
  const SyncResult result = dispatch::SyncLocks(host.host);
  Report(io, result);
  if (result.status == SyncStatus::kDone) {
    return kOk;
  }
  const std::string name = "instance-" + std::to_string(instance) + ".conf";
  const std::string path = dispatch::ActivationPath(host.host, instance);
  io.Error("sync (status " + std::to_string(static_cast<int>(result.status)) +
           "): " + SyncMeaning(result.status));
  auto undone = previous ? WriteFileAtomically(host.host.etc_dir, name,
                                               *previous, 0644,
                                               host.host.etc_owner,
                                               host.host.root_gid)
                         : RemoveFileDurably(host.host.etc_dir, name);
  if (!undone) {
    io.Error("the change to " + path + " could not be undone: " +
             undone.error() + ". Fix: restore or remove the file by hand, "
             "then run cvd-virtuallte sync");
    return static_cast<int>(result.status);
  }
  io.Error(path + " is back as it was before this command (" +
           (previous ? "restored" : "removed") + ")");
  if (result.status == SyncStatus::kSystemError) {
    // A change of the sync itself may have failed midway: converge.
    const SyncResult again = dispatch::SyncLocks(host.host);
    Report(io, again);
    if (again.status != SyncStatus::kDone) {
      io.Error("the sync after undoing also failed (status " +
               std::to_string(static_cast<int>(again.status)) + "): " +
               SyncMeaning(again.status));
    }
  }
  return static_cast<int>(result.status);
}

int Activate(const CliHost& host, const Io& io,
             const std::vector<std::string>& args) {
  if (args.size() < 2) {
    return Usage(io, "activate needs an instance number");
  }
  const auto instance = ParseInstance(args[1]);
  if (!instance) {
    return Usage(io, "\"" + args[1] +
                         "\" is not an instance number (1 to " +
                         std::to_string(kMaxInstance) +
                         ", no leading zero)");
  }
  ActivationRequest request;
  request.instance = *instance;
  std::optional<std::string> sandbox;
  for (size_t i = 2; i < args.size();) {
    if (args[i] == "--allow-unqualified-host") {
      request.allow_unqualified_host = true;
      ++i;
      continue;
    }
    bool taken = false;
    for (auto [name, target] :
         std::vector<std::pair<const char*, std::string*>>{
             {"user", &request.user},
             {"mbim-device", &request.mbim_device},
             {"audio-socket", &request.audio_socket},
             {"audio-device", &request.audio_device}}) {
      auto value = TakeOption(args, &i, name);
      if (!value) {
        return Usage(io, value.error());
      }
      if (*value) {
        if (!target->empty()) {
          return Usage(io, std::string("--") + name + " is given twice");
        }
        *target = **value;
        taken = true;
        break;
      }
    }
    if (taken) {
      continue;
    }
    auto value = TakeOption(args, &i, "sandbox");
    if (!value) {
      return Usage(io, value.error());
    }
    if (*value) {
      if (**value != "on" && **value != "off") {
        return Usage(io, "--sandbox takes on or off");
      }
      request.sandbox = **value == "on";
      continue;
    }
    return Usage(io, "activate: unknown argument \"" + args[i] + "\"");
  }
  if (request.user.empty() || request.mbim_device.empty()) {
    return Usage(io, "activate needs --user and --mbim-device");
  }
  if (request.audio_socket.empty() == request.audio_device.empty()) {
    return Usage(io,
                 "activate needs exactly one of --audio-socket and "
                 "--audio-device");
  }
  if (!RunAsAdmin(host)) {
    return RefuseNonAdmin(io, "activate");
  }

  const std::string path = dispatch::ActivationPath(host.host, *instance);
  const std::string text = FormatActivation(request);
  if (auto parsed =
          dispatch::ParseActivation(host.host, path, text, *instance);
      !parsed) {
    io.Error(parsed.error());
    return kFailed;
  }
  if (auto etc = dispatch::CheckEtcDir(host.host); !etc) {
    io.Error(etc.error());
    return kSystem;
  }
  if (int refused = RefuseRunning(host, io, *instance, "activate");
      refused != kOk) {
    return refused;
  }
  auto previous = ReadIfExists(path);
  if (!previous) {
    io.Error(previous.error() + ". Fix: correct the cause");
    return kSystem;
  }
  const std::string name = "instance-" + std::to_string(*instance) + ".conf";
  if (auto written =
          WriteFileAtomically(host.host.etc_dir, name, text, 0644,
                              host.host.etc_owner, host.host.root_gid);
      !written) {
    io.Error(written.error() + ". Fix: correct the cause");
    return kSystem;
  }
  if (int synced = SyncOrUndo(host, io, *instance, *previous);
      synced != kOk) {
    return synced;
  }
  io.Say("instance " + std::to_string(*instance) + " activated for user " +
         request.user + " (" + path + "); the lock files match");
  io.Say("next: as " + request.user + ", cvd-virtuallte create " +
         std::to_string(*instance) +
         " --host-tools=<dir> --product-path=<dir>");
  return kOk;
}

int Deactivate(const CliHost& host, const Io& io,
               const std::vector<std::string>& args) {
  if (args.size() != 2) {
    return Usage(io, "deactivate takes one instance number");
  }
  const auto instance = ParseInstance(args[1]);
  if (!instance) {
    return Usage(io, "\"" + args[1] + "\" is not an instance number");
  }
  if (!RunAsAdmin(host)) {
    return RefuseNonAdmin(io, "deactivate");
  }
  if (auto etc = dispatch::CheckEtcDir(host.host); !etc) {
    io.Error(etc.error());
    return kSystem;
  }
  const std::string path = dispatch::ActivationPath(host.host, *instance);
  auto previous = ReadIfExists(path);
  if (!previous) {
    io.Error(previous.error() + ". Fix: correct the cause");
    return kSystem;
  }
  if (!*previous) {
    io.Error("instance " + std::to_string(*instance) +
             " is not activated (no " + path +
             "). Fix: nothing to do; cvd-virtuallte check lists the "
             "activations");
    return kFailed;
  }
  if (int refused = RefuseRunning(host, io, *instance, "deactivate");
      refused != kOk) {
    return refused;
  }
  const std::string name = "instance-" + std::to_string(*instance) + ".conf";
  if (auto removed = RemoveFileDurably(host.host.etc_dir, name); !removed) {
    io.Error(removed.error() + ". Fix: correct the cause");
    return kSystem;
  }
  if (int synced = SyncOrUndo(host, io, *instance, *previous);
      synced != kOk) {
    return synced;
  }
  io.Say("instance " + std::to_string(*instance) +
         " deactivated: it runs native from its next start");
  return kOk;
}

// Read only: whether the installation, the activation files and the lock
// files are as the dispatchers need them.
int Check(const CliHost& host, const Io& io) {
  int problems = 0;
  auto problem = [&](const std::string& message) {
    io.Error(message);
    ++problems;
  };
  if (auto etc = dispatch::CheckEtcDir(host.host); !etc) {
    problem(etc.error());
  }
  const auto gid = host.host.group_id ? host.host.group_id() : std::nullopt;
  if (!gid) {
    problem(std::string("the group ") + dispatch::kGroupName +
            " does not exist. Fix: reinstall cuttlefish-virtuallte, whose "
            "postinst creates it (addgroup --system " + dispatch::kGroupName +
            ")");
  } else if (auto run = dispatch::CheckRunDir(host.host, *gid); !run) {
    problem(run.error());
  }
  if (auto locks = dispatch::CheckLocksDir(host.host); !locks) {
    problem(locks.error());
  }
  for (const std::string& p : dispatch::ValidateActivations(host.host)) {
    problem(p);
  }
  std::vector<std::string> listing;
  const std::vector<int> instances =
      dispatch::ActivationInstances(host.host, &listing);
  for (int instance : instances) {
    const std::string n = std::to_string(instance);
    auto loaded = dispatch::LoadActivation(host.host, instance);
    if (!loaded || !*loaded) {
      continue;  // reported by ValidateActivations
    }
    const dispatch::Activation& a = **loaded;
    bool synced = true;
    for (bool modem : {true, false}) {
      const std::string lock = host.host.run_dir + "/locks/" +
                               dispatch::InstanceLockName(instance, modem);
      auto content = dispatch::ReadSmallFile(lock, 4096);
      if (!content || *content != a.sha256 + "\n") {
        synced = false;
        problem(lock + (content ? " records another activation than "
                                : " cannot be read (" + content.error() +
                                      ") for ") +
                a.path + ". Fix: run cvd-virtuallte sync");
      }
    }
    std::string device = "MBIM device ";
    if (auto resolved = dispatch::ResolveMbimDevice(a)) {
      device += a.mbim_device + " -> " + resolved->canonical;
    } else {
      device += "absent (" + resolved.error() + ")";
      io.Warning("instance " + n + ": " + resolved.error() +
                 ". Fix: plug the VirtualLTE modem, then run cvd-virtuallte "
                 "sync");
    }
    auto detected = dispatch::DetectNativeUnderActivation(host.host, instance);
    io.out << "instance " << n << ": user " << a.user << ", " << device
           << ", " << (a.transport == dispatch::AudioTransport::kSocket
                           ? "audio_socket "
                           : "audio_device ")
           << a.audio << ", sandbox " << (a.sandbox ? "on" : "off")
           << (synced ? ", lock files synced" : ", lock files NOT synced")
           << "\n";
    if (detected) {
      io.out << "  " << detected->message << "\n";
      if (detected->native) {
        ++problems;
      }
    } else {
      problem("instance " + n + ": " + detected.error());
    }
  }
  if (instances.empty()) {
    io.out << "no activation: every instance runs native\n";
  }
  if (problems > 0) {
    io.Error(std::to_string(problems) + " problem(s) found");
    return kFailed;
  }
  io.Say("check: no problem found");
  return kOk;
}

// ---------------------------------------------------------- User

tl::expected<std::string, std::string> CurrentUser(const CliHost& host) {
  const auto name =
      host.host.user_name ? host.host.user_name(geteuid()) : std::nullopt;
  if (!name) {
    return tl::unexpected("this process's user (uid " +
                          std::to_string(geteuid()) +
                          ") has no name. Fix: run it as a named user");
  }
  return *name;
}

bool HasGroup(gid_t gid) {
  if (getegid() == gid) {
    return true;
  }
  const int n = getgroups(0, nullptr);
  if (n <= 0) {
    return false;
  }
  std::vector<gid_t> groups(static_cast<size_t>(n));
  const int got = getgroups(n, groups.data());
  return got > 0 && std::find(groups.begin(), groups.begin() + got, gid) !=
                        groups.begin() + got;
}

// Instance N is activated for this user, valid, and synced.
tl::expected<dispatch::Activation, std::string> ReadyActivation(
    const CliHost& host, int instance) {
  const std::string n = std::to_string(instance);
  auto user = CurrentUser(host);
  if (!user) {
    return tl::unexpected(user.error());
  }
  auto loaded = dispatch::LoadActivation(host.host, instance);
  if (!loaded) {
    return tl::unexpected(loaded.error());
  }
  if (!*loaded) {
    return tl::unexpected(
        "instance " + n + " is not activated (no " +
        dispatch::ActivationPath(host.host, instance) +
        "), so it would run native. Fix: ask an administrator to run "
        "cvd-virtuallte activate " + n + " --user=" + *user +
        " --mbim-device=... --audio-device=...; for a native device use cvd "
        "directly");
  }
  const dispatch::Activation a = **loaded;
  if (a.user != *user) {
    return tl::unexpected("instance " + n + " is activated for user " +
                          a.user + " (" + a.path + "), not for " + *user +
                          ". Fix: run this as " + a.user +
                          ", or ask an administrator to activate another "
                          "instance number for you");
  }
  for (const std::string& p : dispatch::ValidateActivations(host.host)) {
    if (p.find(a.path) != std::string::npos) {
      return tl::unexpected(p);
    }
  }
  const auto gid = host.host.group_id ? host.host.group_id() : std::nullopt;
  if (!gid) {
    return tl::unexpected(std::string("the group ") + dispatch::kGroupName +
                          " does not exist. Fix: reinstall "
                          "cuttlefish-virtuallte");
  }
  if (!HasGroup(*gid)) {
    return tl::unexpected(
        "this process does not have the group " +
        std::string(dispatch::kGroupName) +
        ", which the dispatchers require. Fix: as root, usermod -aG " +
        dispatch::kGroupName + " " + *user +
        ", then log in again (also needed: kvm, cvdnetwork, render)");
  }
  for (bool modem : {true, false}) {
    const std::string lock = host.host.run_dir + "/locks/" +
                             dispatch::InstanceLockName(instance, modem);
    auto content = dispatch::ReadSmallFile(lock, 4096);
    if (!content) {
      return tl::unexpected(
          lock + " cannot be read (" + content.error() +
          "): the activation is not synced. Fix: ask an administrator to "
          "run cvd-virtuallte sync");
    }
    if (*content != a.sha256 + "\n") {
      return tl::unexpected(
          a.path + " changed since the last sync (" + lock +
          " records another activation). Fix: ask an administrator to run "
          "cvd-virtuallte sync");
    }
  }
  return a;
}

// The group virtuallte_<N> of this user, or nullopt.
tl::expected<std::optional<FleetGroup>, std::string> FindFleetGroup(
    const CliHost& host, int instance) {
  auto groups = Fleet(host);
  if (!groups) {
    return tl::unexpected(groups.error());
  }
  for (const FleetGroup& g : *groups) {
    if (g.name == GroupName(instance)) {
      return std::optional<FleetGroup>(g);
    }
  }
  return std::optional<FleetGroup>();
}

tl::expected<VirtualLteGroup, std::string> FindGroup(const CliHost& host,
                                                     int instance) {
  auto group = FindFleetGroup(host, instance);
  if (!group) {
    return tl::unexpected(group.error());
  }
  if (!*group) {
    return tl::unexpected(
        "this user has no VirtualLTE group for instance " +
        std::to_string(instance) + " (no cvd group named " +
        GroupName(instance) + "). Fix: cvd-virtuallte create " +
        std::to_string(instance) + " --host-tools=<dir> --product-path=<dir>");
  }
  return CheckGroup(**group, instance);
}

std::string RecreateFix(int instance) {
  const std::string n = std::to_string(instance);
  return ". Fix: recreate the group on a new farm: cvd-virtuallte stop " + n +
         ", cvd-virtuallte remove " + n +
         " (this deletes the group's disks and data), then cvd-virtuallte "
         "create " + n + " --host-tools=<dir> --product-path=<dir>";
}

tl::expected<std::string, std::string> OfficialRoot(const std::string& farm) {
  const std::string path = farm + "/" + dispatch::kFarmJsonPath;
  auto text = dispatch::ReadSmallFile(path, farm::kMaxMetadataSize);
  if (!text) {
    return tl::unexpected(path + ": " + text.error());
  }
  auto parsed = dispatch::ParseFarmJson(path, *text);
  if (!parsed) {
    return tl::unexpected(parsed.error());
  }
  return parsed->official_root;
}

// Runs a cvd command that (re)launches the instance's programs, between the
// farm checks (docs/farm.md, "Contract for the CLI and the package").
int LaunchWithChecks(const CliHost& host, const Io& io, int instance,
                     const std::vector<std::string>& cvd_args) {
  const std::string n = std::to_string(instance);
  auto group = FindGroup(host, instance);
  if (!group) {
    io.Error(group.error());
    return kFailed;
  }
  if (auto ready = ReadyActivation(host, instance); !ready) {
    io.Error(ready.error());
    return kFailed;
  }
  if (auto verified = farm::VerifyExistingFarm(host.farm, group->farm);
      !verified) {
    io.Error("the farm of group " + group->group.name + " no longer matches "
             "the installed host tools: " + verified.error());
    io.Error("refusing to start group " + group->group.name +
             ": its programs would mix versions, or run native" +
             RecreateFix(instance));
    return kFailed;
  }
  auto official_root = OfficialRoot(group->farm);
  if (!official_root) {
    io.Error(official_root.error() + RecreateFix(instance));
    return kFailed;
  }

  auto run = RunCvd(host, cvd_args, /*capture=*/false);
  int status = kOk;
  if (!run) {
    io.Error(run.error());
    return kFailed;
  }
  if (run->status != 0) {
    io.Error("cvd " + cvd_args[1] + " failed (exit " +
             std::to_string(run->status) +
             "; its messages are above). Fix: correct what cvd reports");
    status = kFailed;
  }

  if (auto verified = farm::VerifyExistingFarm(host.farm, group->farm);
      !verified) {
    io.Error("after cvd " + cvd_args[1] + ", the farm of group " +
             group->group.name + " no longer verifies: " + verified.error());
    io.Error("the group was not stopped: its dispatchers refuse a changed "
             "farm at their next start" + RecreateFix(instance));
    status = kFailed;
  }
  auto detected = dispatch::DetectNativeUnderActivation(host.host, instance,
                                                        {*official_root});
  if (!detected) {
    io.Error("cannot check whether instance " + n + " runs native: " +
             detected.error() + ". Fix: run cvd-virtuallte status " + n);
    return kFailed;
  }
  if (detected->native) {
    io.Error(detected->message);
    io.Error("stopping group " + group->group.name +
             ": an activated instance must not run native");
    auto stop = RunCvd(host, {"--group_name=" + group->group.name, "stop"},
                       /*capture=*/false);
    if (!stop || stop->status != 0) {
      io.Error("cvd stop of group " + group->group.name + " failed (" +
               (stop ? "exit " + std::to_string(stop->status)
                     : stop.error()) +
               "). Fix: stop it by hand: cvd --group_name=" +
               group->group.name + " stop");
    }
    return kNative;
  }
  io.Say(detected->message);
  return status;
}

bool HasImages(const std::string& dir, std::string* example) {
  DIR* d = opendir(dir.c_str());
  if (d == nullptr) {
    return false;
  }
  bool found = false;
  while (const dirent* e = readdir(d)) {
    const std::string_view name = e->d_name;
    auto ends = [&](std::string_view suffix) {
      return name.size() > suffix.size() &&
             name.substr(name.size() - suffix.size()) == suffix;
    };
    if (ends(".img") || ends(".zip") ||
        name == "fetcher_config.json") {
      *example = std::string(name);
      found = true;
      break;
    }
  }
  closedir(d);
  return found;
}

// The host tools directory: a directory of its own, not the images'.
tl::expected<std::string, std::string> CheckHostTools(
    const std::string& host_tools, const std::string& product) {
  char a[PATH_MAX];
  char b[PATH_MAX];
  if (realpath(host_tools.c_str(), a) == nullptr) {
    const int error = errno;
    return tl::unexpected("--host-tools " + host_tools + ": " + Errno(error));
  }
  if (realpath(product.c_str(), b) == nullptr) {
    const int error = errno;
    return tl::unexpected("--product-path " + product + ": " + Errno(error));
  }
  const std::string tools = a;
  const std::string images = b;
  const std::string fix =
      ". Fix: give --host-tools a directory that holds the host tools only "
      "(bin/, lib64/, etc/, usr/ of the host package), apart from the "
      "images: the farm hashes and links every file of it";
  if (tools == images || images.rfind(tools + "/", 0) == 0 ||
      tools.rfind(images + "/", 0) == 0) {
    return tl::unexpected("--host-tools " + tools + " and --product-path " +
                          images + " overlap" + fix);
  }
  std::string example;
  if (HasImages(tools, &example)) {
    return tl::unexpected("--host-tools " + tools + " holds " + example +
                          ", which is not a host tool" + fix);
  }
  return tools;
}

int Create(const CliHost& host, const Io& io,
           const std::vector<std::string>& args) {
  if (args.size() < 2) {
    return Usage(io, "create needs an instance number");
  }
  const auto instance = ParseInstance(args[1]);
  if (!instance) {
    return Usage(io, "\"" + args[1] + "\" is not an instance number");
  }
  std::string host_tools;
  std::string product;
  bool start = true;
  std::vector<std::string> flags;
  for (size_t i = 2; i < args.size();) {
    if (args[i] == "--nostart") {
      start = false;
      ++i;
      continue;
    }
    bool taken = false;
    for (auto [name, target] :
         std::vector<std::pair<const char*, std::string*>>{
             {"host-tools", &host_tools}, {"product-path", &product}}) {
      auto value = TakeOption(args, &i, name);
      if (!value) {
        return Usage(io, value.error());
      }
      if (*value) {
        *target = **value;
        taken = true;
        break;
      }
    }
    if (!taken) {
      flags.push_back(args[i++]);
    }
  }
  if (host_tools.empty() || product.empty()) {
    return Usage(io, "create needs --host-tools and --product-path");
  }
  if (auto checked = CheckPassthrough(Passthrough::kLaunch, flags);
      !checked) {
    io.Error(checked.error());
    return kUsage;
  }
  if (RunAsRoot(host)) {
    return RefuseRoot(io, "create");
  }
  const std::string n = std::to_string(*instance);
  if (auto ready = ReadyActivation(host, *instance); !ready) {
    io.Error(ready.error());
    return kFailed;
  }
  auto tools = CheckHostTools(host_tools, product);
  if (!tools) {
    io.Error(tools.error());
    return kFailed;
  }
  auto existing = FindFleetGroup(host, *instance);
  if (!existing) {
    io.Error(existing.error());
    return kFailed;
  }
  if (*existing) {
    io.Error("this user already has group " + GroupName(*instance) +
             ". Fix: start it (cvd-virtuallte start " + n +
             "), or remove it first (cvd-virtuallte remove " + n +
             "; its disks and data are lost)");
    return kFailed;
  }
  std::string lock_file;
  if (CvdInstanceAllocated(host, *instance, &lock_file)) {
    io.Error("instance " + n + " already belongs to a cvd group (" +
             lock_file +
             " says in use), maybe another user's: cvd does not refuse a "
             "number another user's group holds. Fix: remove that group "
             "(its user: cvd rm), or ask an administrator for another "
             "instance number");
    return kFailed;
  }

  // The farms directory is held shared from before the farm is made until
  // cvd create has linked it from the group, so that gc cannot remove the
  // farm in between (docs/farm.md, "Garbage collection").
  auto farms_dir = farm::FarmsDirFromEnvironment();
  if (!farms_dir) {
    io.Error(farms_dir.error());
    return kFailed;
  }
  auto prepared = farm::PrepareFarmsDir(*farms_dir, /*create=*/true);
  if (!prepared) {
    io.Error(prepared.error());
    return kFailed;
  }
  const std::string lock_path =
      *prepared + "/" + std::string(farm::kFarmsLockName);
  const int lock = open(lock_path.c_str(),
                        O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (lock < 0) {
    const int error = errno;
    io.Error("cannot open " + lock_path + ": " + Errno(error) +
             ". Fix: correct the cause");
    return kFailed;
  }
  while (flock(lock, LOCK_SH) != 0) {
    if (errno != EINTR) {
      const int error = errno;
      close(lock);
      io.Error("cannot lock " + lock_path + ": " + Errno(error));
      return kFailed;
    }
  }
  auto created = farm::CreateFarm(host.farm, *prepared, *tools);
  if (!created) {
    close(lock);
    io.Error(created.error());
    return kFailed;
  }
  io.Say(std::string(created->reused ? "reusing" : "made") + " farm " +
         created->path);
  auto run = RunCvd(host,
                    {"--group_name=" + GroupName(*instance), "create",
                     "--nostart", "--host_path=" + created->path,
                     "--product_path=" + product, "--instance_nums=" + n},
                    /*capture=*/false);
  close(lock);
  if (!run) {
    io.Error(run.error());
    return kFailed;
  }
  if (run->status != 0) {
    io.Error("cvd create failed (exit " + std::to_string(run->status) +
             "; its messages are above). Fix: correct what cvd reports; "
             "cvd-virtuallte gc removes the farm if no group uses it");
    return kFailed;
  }
  io.Say("created group " + GroupName(*instance) + " (instance " + n +
         ") on farm " + created->path);
  if (!start) {
    return kOk;
  }
  std::vector<std::string> cvd_args = {"--group_name=" + GroupName(*instance),
                                       "start", "--enable_audio=true",
                                       "--modem_simulator_count=1"};
  cvd_args.insert(cvd_args.end(), flags.begin(), flags.end());
  return LaunchWithChecks(host, io, *instance, cvd_args);
}

// start, restart, powerwash, stop, remove: <command> <N> [flags]
int GroupCommand(const CliHost& host, const Io& io,
                 const std::vector<std::string>& args) {
  const std::string& command = args[0];
  if (args.size() < 2) {
    return Usage(io, command + " needs an instance number");
  }
  const auto instance = ParseInstance(args[1]);
  if (!instance) {
    return Usage(io, "\"" + args[1] + "\" is not an instance number");
  }
  const std::vector<std::string> flags(args.begin() + 2, args.end());
  const Passthrough kind =
      command == "start"                               ? Passthrough::kLaunch
      : command == "stop"                              ? Passthrough::kStop
      : command == "restart" || command == "powerwash" ? Passthrough::kRestart
                                                       : Passthrough::kRemove;
  if (auto checked = CheckPassthrough(kind, flags); !checked) {
    io.Error(checked.error());
    return kUsage;
  }
  if (RunAsRoot(host)) {
    return RefuseRoot(io, command);
  }
  const std::string group = "--group_name=" + GroupName(*instance);
  const std::string n = std::to_string(*instance);
  if (command == "start") {
    std::vector<std::string> cvd_args = {group, "start", "--enable_audio=true",
                                         "--modem_simulator_count=1"};
    cvd_args.insert(cvd_args.end(), flags.begin(), flags.end());
    return LaunchWithChecks(host, io, *instance, cvd_args);
  }
  if (command == "restart" || command == "powerwash") {
    std::vector<std::string> cvd_args = {group, "--instance_name=" + n,
                                         command};
    cvd_args.insert(cvd_args.end(), flags.begin(), flags.end());
    return LaunchWithChecks(host, io, *instance, cvd_args);
  }
  // stop and remove work on any group of that name, even one whose farm
  // no longer resolves.
  auto found = FindFleetGroup(host, *instance);
  if (!found) {
    io.Error(found.error());
    return kFailed;
  }
  if (!*found) {
    io.Error("this user has no group " + GroupName(*instance) +
             ". Fix: cvd-virtuallte status lists this user's VirtualLTE "
             "groups");
    return kFailed;
  }
  std::vector<std::string> cvd_args = {group,
                                       command == "stop" ? "stop" : "rm"};
  cvd_args.insert(cvd_args.end(), flags.begin(), flags.end());
  auto run = RunCvd(host, cvd_args, /*capture=*/false);
  if (!run) {
    io.Error(run.error());
    return kFailed;
  }
  if (run->status != 0) {
    io.Error("cvd " + cvd_args[1] + " failed (exit " +
             std::to_string(run->status) +
             "; its messages are above). Fix: correct what cvd reports");
    return kFailed;
  }
  if (command == "stop") {
    io.Say("stopped group " + GroupName(*instance));
    return kOk;
  }
  io.Say("removed group " + GroupName(*instance));
  auto farms_dir = farm::FarmsDirFromEnvironment();
  if (!farms_dir) {
    io.Warning("gc skipped: " + farms_dir.error());
    return kOk;
  }
  auto report = farm::CollectGarbage(host.farm, *farms_dir);
  if (!report) {
    io.Warning("gc failed: " + report.error() +
               ". Fix: run cvd-virtuallte gc later");
  } else if (report->busy) {
    io.Say("gc skipped: a farm is being created; run cvd-virtuallte gc "
           "later");
  } else {
    for (const std::string& name : report->removed) {
      io.Say("gc: removed farm " + name);
    }
  }
  return kOk;
}

int Status(const CliHost& host, const Io& io,
           const std::vector<std::string>& args) {
  std::optional<int> only;
  if (args.size() > 2) {
    return Usage(io, "status takes at most one instance number");
  }
  if (args.size() == 2) {
    only = ParseInstance(args[1]);
    if (!only) {
      return Usage(io, "\"" + args[1] + "\" is not an instance number");
    }
  }
  if (RunAsRoot(host)) {
    return RefuseRoot(io, "status");
  }
  auto groups = Fleet(host);
  if (!groups) {
    io.Error(groups.error());
    return kFailed;
  }
  int status = kOk;
  bool any = false;
  for (const FleetGroup& g : *groups) {
    const auto instance = GroupInstance(g.name);
    if (!instance || (only && *only != *instance)) {
      continue;
    }
    any = true;
    const std::string n = std::to_string(*instance);
    io.out << g.name << ":";
    for (const FleetInstance& i : g.instances) {
      io.out << " instance " << i.id << " " << i.status;
    }
    io.out << "\n";
    auto checked = CheckGroup(g, *instance);
    if (!checked) {
      io.Error(checked.error());
      status = kFailed;
      continue;
    }
    io.out << "  farm: " << checked->farm << "\n";
    if (auto verified = farm::VerifyExistingFarm(host.farm, checked->farm);
        verified) {
      io.out << "  farm verified\n";
    } else {
      io.Error(g.name + ": " + verified.error() + RecreateFix(*instance));
      status = kFailed;
    }
    if (auto ready = ReadyActivation(host, *instance); ready) {
      io.out << "  activation: " << ready->path << ", synced\n";
    } else {
      io.Error(g.name + ": " + ready.error());
      status = kFailed;
    }
    auto official_root = OfficialRoot(checked->farm);
    std::vector<std::string> roots;
    if (official_root) {
      roots.push_back(*official_root);
    }
    auto detected =
        dispatch::DetectNativeUnderActivation(host.host, *instance, roots);
    if (!detected) {
      io.Error(g.name + ": " + detected.error());
      status = kFailed;
      continue;
    }
    if (detected->native) {
      io.Error(g.name + ": " + detected->message);
      status = kNative;
    } else {
      io.out << "  " << detected->message << "\n";
    }
    io.out << "  instance locks: modem "
           << (detected->modem_lock_held ? "held" : "free") << ", webRTC "
           << (detected->webrtc_lock_held ? "held" : "free") << "\n";
  }
  if (!any) {
    io.out << (only ? "no VirtualLTE group for instance " +
                          std::to_string(*only)
                    : std::string("no VirtualLTE group"))
           << " for this user\n";
  }
  return status;
}

int Gc(const CliHost& host, const Io& io,
       const std::vector<std::string>& args) {
  if (args.size() != 1) {
    return Usage(io, "gc takes no argument");
  }
  if (RunAsRoot(host)) {
    return RefuseRoot(io, "gc");
  }
  auto farms_dir = farm::FarmsDirFromEnvironment();
  if (!farms_dir) {
    io.Error(farms_dir.error());
    return kFailed;
  }
  auto report = farm::CollectGarbage(host.farm, *farms_dir);
  if (!report) {
    io.Error(report.error());
    return kFailed;
  }
  if (report->busy) {
    io.Say("gc skipped: a farm is being created (" + *farms_dir + "/" +
           farm::kFarmsLockName + " is held); run it again later");
    return kSystem;
  }
  for (const std::string& name : report->removed) {
    io.out << "removed " << name << "\n";
  }
  for (const auto& [name, why] : report->kept) {
    io.out << "kept " << name << ": " << why << "\n";
  }
  return kOk;
}

}  // namespace

std::string SyncStatusMessage(int status) {
  if (status < 0 || status > static_cast<int>(SyncStatus::kNotRoot)) {
    return "unknown sync status " + std::to_string(status);
  }
  return SyncMeaning(static_cast<SyncStatus>(status));
}

int RunCli(const CliHost& host, const std::vector<std::string>& args,
           std::ostream& out, std::ostream& err) {
  const Io io{out, err};
  if (args.empty()) {
    return Usage(io, "");
  }
  const std::string& command = args[0];
  if (command == "help" || command == "--help" || command == "-h") {
    out << kUsageText;
    return kOk;
  }
  if (command == "activate") {
    return Activate(host, io, args);
  }
  if (command == "deactivate") {
    return Deactivate(host, io, args);
  }
  if (command == "sync" || command == "check") {
    if (args.size() != 1) {
      return Usage(io, command + " takes no argument");
    }
    if (!RunAsAdmin(host)) {
      return RefuseNonAdmin(io, command);
    }
    return command == "sync" ? RunSync(host, io) : Check(host, io);
  }
  if (command == "create") {
    return Create(host, io, args);
  }
  if (command == "start" || command == "stop" || command == "restart" ||
      command == "powerwash" || command == "remove") {
    return GroupCommand(host, io, args);
  }
  if (command == "status") {
    return Status(host, io, args);
  }
  if (command == "gc") {
    return Gc(host, io, args);
  }
  return Usage(io, "unknown command \"" + command + "\"");
}

}  // namespace cuttlefish::cli
