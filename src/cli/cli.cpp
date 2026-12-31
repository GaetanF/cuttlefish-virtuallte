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
#include <grp.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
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
#include "dispatch/alsa.h"
#include "dispatch/compat.h"
#include "dispatch/debversion.h"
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
    "  stop (<N> | --group=<name>) [cvd stop flags]\n"
    "  restart <N> [cvd restart flags]\n"
    "  powerwash <N> [cvd powerwash flags]\n"
    "  refresh (<N> | --group=virtuallte_<N>)\n"
    "  remove (<N> | --group=<name>)\n"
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

// ------------------------------------------------------------- Audio

// An ALSA name that keeps naming the same card when cards are plugged in
// another order: hw:CARD=<id> or plughw:CARD=<id>, optionally ",DEV=<n>",
// the id not a number. An error saying why and what to write instead.
tl::expected<void, std::string> CheckStableAlsaName(std::string_view name) {
  const std::string fix =
      ". Fix: name the card by its id, as hw:CARD=<id>,DEV=<n> (or "
      "plughw:CARD=<id>,DEV=<n>); cat /proc/asound/cards shows the ids "
      "(docs/operations.md, \"Call audio\")";
  std::string_view rest = name;
  for (std::string_view prefix : {"plughw:", "hw:"}) {
    if (rest.substr(0, prefix.size()) == prefix) {
      rest.remove_prefix(prefix.size());
      break;
    }
  }
  if (rest.size() == name.size() || rest.substr(0, 5) != "CARD=") {
    return tl::unexpected("audio device \"" + std::string(name) +
                          "\" does not name its card as CARD=<id>: a card "
                          "index changes with the order cards appear in" +
                          fix);
  }
  rest.remove_prefix(5);
  const std::string_view id = rest.substr(0, rest.find(','));
  if (id.empty() ||
      id.find_first_not_of("0123456789") == std::string_view::npos) {
    return tl::unexpected("audio device \"" + std::string(name) +
                          "\" names its card by index (CARD=" +
                          std::string(id) +
                          "), which changes with the order cards appear in" +
                          fix);
  }
  for (char c : id) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') {
      return tl::unexpected("audio device \"" + std::string(name) +
                            "\": \"" + std::string(id) +
                            "\" is not an ALSA card id" + fix);
    }
  }
  if (id.size() < rest.size()) {
    const std::string_view device = rest.substr(id.size());
    if (device.substr(0, 5) != ",DEV=" || device.size() == 5 ||
        device.substr(5).find_first_not_of("0123456789") !=
            std::string_view::npos) {
      return tl::unexpected("audio device \"" + std::string(name) +
                            "\": after the card, only ,DEV=<n> is accepted" +
                            fix);
    }
  }
  if (auto parsed = dispatch::ParseAlsaName(name); !parsed) {
    return tl::unexpected("audio device \"" + std::string(name) +
                          "\": " + parsed.error() + fix);
  }
  return {};
}

std::string GroupNameOf(gid_t gid) {
  if (const struct group* g = getgrgid(gid)) {
    return g->gr_name;
  }
  return std::to_string(gid);
}

// The instance's call audio can be opened by this user: the sound card's
// control device, or VirtualLTE's audio socket. Absent (not plugged in, or
// VirtualLTE not running yet) is a warning: the dispatchers check again
// when the instance starts.
tl::expected<void, std::string> CheckAudioAccess(
    const CliHost& host, const Io& io, const dispatch::Activation& a,
    const std::string& user) {
  std::string path;
  if (a.transport == dispatch::AudioTransport::kDevice) {
    auto card = dispatch::ResolveAlsaCard(a.audio, host.host.proc_dir);
    if (!card) {
      io.Warning("the sound card of " + a.audio + " is not present (" +
                 card.error() +
                 "): call audio works once VirtualLTE's card appears");
      return {};
    }
    path = host.host.dev_dir + "/snd/controlC" + std::to_string(card->index);
  } else {
    path = a.audio;
  }
  struct stat st {};
  if (stat(path.c_str(), &st) != 0) {
    const int error = errno;
    io.Warning(path + ": " + Errno(error) +
               (a.transport == dispatch::AudioTransport::kDevice
                    ? std::string(": call audio works once the card's "
                                  "device exists")
                    : std::string(": call audio works once VirtualLTE "
                                  "creates its audio socket")));
    return {};
  }
  if (faccessat(AT_FDCWD, path.c_str(), R_OK | W_OK, AT_EACCESS) != 0) {
    const int error = errno;
    const std::string group = GroupNameOf(st.st_gid);
    return tl::unexpected(
        "user " + user + " cannot open " + path + " (" + Errno(error) +
        "; it belongs to group " + group + "), so the call would have no "
        "audio. Fix: as root, usermod -aG " + group + " " + user +
        ", then log in again" +
        (a.transport == dispatch::AudioTransport::kSocket
             ? std::string(" (VirtualLTE makes its socket for the group "
                           "virtuallte; its [voice] audio_socket_mode=0666 "
                           "opens it to every local user instead)")
             : std::string()));
  }
  return {};
}

// The activation's call audio is its own UE's: the sound card on the
// modem's USB device (audio_device), or a socket directory no other user
// can write to (audio_socket). What cannot be checked yet (the modem, the
// card or the socket's directory absent) is a warning: the webRTC
// dispatcher checks it again, and refuses, at every start.
tl::expected<void, std::string> CheckAudioOwnership(
    const CliHost& host, const Io& io, const dispatch::Activation& a) {
  const std::string n = std::to_string(a.instance);
  if (a.transport == dispatch::AudioTransport::kDevice) {
    if (!dispatch::ResolveMbimDevice(a) ||
        !dispatch::ResolveAlsaCard(a.audio, host.host.proc_dir)) {
      io.Warning("instance " + n + ": the modem or the sound card of " +
                 a.audio + " is absent, so the card was not checked to be "
                 "the modem's own; webRTC checks it, and refuses to start "
                 "otherwise, once both are plugged in");
      return {};
    }
    return dispatch::CheckAudioPairing(host.host, a);
  }
  auto checked = dispatch::CheckAudioSocketDir(host.host, a, false);
  if (!checked) {
    return tl::unexpected(checked.error());
  }
  if (!*checked) {
    io.Warning("instance " + n + ": the directory of " + a.audio +
               " does not exist yet, so it was not checked; webRTC checks "
               "it, and refuses to start otherwise");
  }
  return {};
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

// Refuses when instance N runs at all (docs/activation.md, "When an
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
             " processes could not be read (their program, or their "
             "environment), so instance " + n +
             " cannot be shown to be stopped. Fix: run cvd-virtuallte " +
             command + " again; if this persists, find them with "
             "pgrep -a 'run_cvd|modem_simulator|webRTC'");
    return kBlocked;
  }
  // A stopped cvd group of instance N is allowed: an activation changes
  // only while no program of the instance runs, and both programs read it
  // at their next start (docs/activation.md, "When an instance counts as
  // running").
  const CvdLock lock = ReadCvdInstanceLock(host, instance);
  if (lock.state == CvdLock::State::kInUse) {
    io.Say("note: instance " + n + " belongs to a cvd group (" + lock.path +
           " says in use), which is stopped: its next start uses the "
           "change");
  } else if (lock.state == CvdLock::State::kUnusable) {
    io.Say("note: " + lock.path + " was not read (" + lock.detail +
           "); it only tells whether a stopped cvd group holds instance " +
           n + ", which does not block this");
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

  if (!request.audio_device.empty()) {
    if (auto stable = CheckStableAlsaName(request.audio_device); !stable) {
      io.Error(stable.error());
      return kFailed;
    }
  }
  const std::string path = dispatch::ActivationPath(host.host, *instance);
  const std::string text = FormatActivation(request);
  auto parsed = dispatch::ParseActivation(host.host, path, text, *instance);
  if (!parsed) {
    io.Error(parsed.error());
    return kFailed;
  }
  if (auto own = CheckAudioOwnership(host, io, *parsed); !own) {
    io.Error(own.error());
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

// The installed cuttlefish-base against the line of compat/manifest.json,
// as the dispatchers and the farm generator check it: the line's text when
// it is within, else why not.
tl::expected<std::string, std::string> BaseLineState(const CliHost& host) {
  auto manifest =
      dispatch::LoadManifest(host.host.prefix + "/compat/manifest.json");
  if (!manifest) {
    return tl::unexpected(manifest.error());
  }
  auto version = dispatch::CheckBaseLine(
      *manifest,
      host.host.base_version
          ? host.host.base_version()
          : tl::expected<std::string, std::string>(tl::unexpected(
                std::string("no way to read it on this host"))));
  if (!version) {
    return tl::unexpected(version.error());
  }
  return "cuttlefish-base " + *version + ": within the line " +
         dispatch::BaseLine(*manifest) + " (Cuttlefish " +
         manifest->upstream_tag + ")";
}

// Read only: whether the installation, the activation files and the lock
// files are as the dispatchers need them.
int Check(const CliHost& host, const Io& io) {
  int problems = 0;
  auto problem = [&](const std::string& message) {
    io.Error(message);
    ++problems;
  };
  if (auto line = BaseLineState(host); line) {
    io.out << *line << "\n";
  } else {
    problem(line.error());
  }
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
    if (a.transport == dispatch::AudioTransport::kDevice) {
      if (auto stable = CheckStableAlsaName(a.audio); !stable) {
        problem("instance " + n + ": " + stable.error());
      }
    }
    if (auto own = CheckAudioOwnership(host, io, a); !own) {
      problem("instance " + n + ": " + own.error());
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
  // Problems of this activation, and those of no activation in particular
  // (the directories, the group), block; another activation's do not.
  const std::string any_activation = host.host.etc_dir + "/instance-";
  for (const std::string& p : dispatch::ValidateActivations(host.host)) {
    if (p.find(a.path) != std::string::npos ||
        p.find(any_activation) == std::string::npos) {
      return tl::unexpected(p);
    }
  }
  const auto gid = host.host.group_id ? host.host.group_id() : std::nullopt;
  if (!gid) {
    return tl::unexpected(std::string("the group ") + dispatch::kGroupName +
                          " does not exist. Fix: reinstall "
                          "cuttlefish-virtuallte");
  }
  // The directories the dispatchers check before anything else.
  if (auto etc = dispatch::CheckEtcDir(host.host); !etc) {
    return tl::unexpected(etc.error() +
                          " (the dispatchers refuse to start any instance "
                          "until an administrator corrects it)");
  }
  if (auto run = dispatch::CheckRunDir(host.host, *gid); !run) {
    return tl::unexpected(run.error());
  }
  if (auto locks = dispatch::CheckLocksDir(host.host); !locks) {
    return tl::unexpected(locks.error());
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

std::string RefreshFix(int instance) {
  const std::string n = std::to_string(instance);
  return ". Fix: stop the whole group (cvd-virtuallte stop " + n +
         "), then cvd-virtuallte refresh " + n + ", which rebuilds its farm "
         "in place (cvd-virtuallte start " + n + " also refreshes a farm "
         "made for other versions); the group keeps its data";
}

bool AllStopped(const FleetGroup& group) {
  return std::all_of(group.instances.begin(), group.instances.end(),
                     [](const FleetInstance& i) { return i.status == "Stopped"; });
}

// Refreshes the farm of the stopped group of instance N (docs/farm.md,
// "Refresh"). Stopped: cvd fleet says every instance of the group is
// Stopped, no process of this user's runs for the instance (an unreadable
// one that could be a program of the group counts as running: fail closed;
// one that cannot be by its name, such as sshd's session process, is a
// note), and no program holds the farm (its in-use file locks
// exclusively, which RefreshFarm requires).
int RefreshGroup(const CliHost& host, const Io& io, int instance) {
  const std::string n = std::to_string(instance);
  auto group = FindGroup(host, instance);
  if (!group) {
    io.Error(group.error());
    return kFailed;
  }
  const std::string stop_fix = ". Fix: stop the whole group (cvd-virtuallte "
                               "stop " + n + "), then retry";
  if (!AllStopped(group->group)) {
    io.Error("refusing to refresh the farm of group " + group->group.name +
             ": cvd fleet shows it running, and a running group never "
             "changes farm" + stop_fix);
    return kFailed;
  }
  auto activity = CheckOwnInstanceActivity(host, instance, group->farm);
  if (!activity) {
    io.Error("cannot tell whether instance " + n + " runs: " +
             activity.error() + stop_fix);
    return kFailed;
  }
  if (!activity->running.empty() || activity->undetermined > 0) {
    for (const std::string& line : activity->running) {
      io.Error(line);
    }
    io.Error("refusing to refresh the farm of group " + group->group.name +
             ": " +
             (activity->running.empty()
                  ? std::to_string(activity->undetermined) +
                        " of this user's processes could not be read, so "
                        "instance " + n + " cannot be shown to be stopped"
                  : "instance " + n + " still runs (above)") +
             stop_fix);
    return kFailed;
  }
  if (!activity->unrelated.empty()) {
    std::string listed;
    for (const std::string& process : activity->unrelated) {
      listed += (listed.empty() ? "" : ", ") + process;
    }
    io.Say("note: " + std::to_string(activity->unrelated.size()) +
           " of this user's processes could not be read (" + listed +
           "); none is named as a program of the group, and the farm's "
           "in-use lock still guards the refresh");
  }
  auto farms_dir = farm::FarmsDirFromEnvironment();
  if (!farms_dir) {
    io.Error(farms_dir.error());
    return kFailed;
  }
  auto refreshed = farm::RefreshFarm(host.farm, *farms_dir, group->farm);
  if (!refreshed) {
    io.Error(refreshed.error());
    return kFailed;
  }
  if (!refreshed->leftover.empty()) {
    io.Warning("an old copy of the farm was left: " + refreshed->leftover);
  }
  io.Say(refreshed->changed
             ? "refreshed the farm " + group->farm + " of group " +
                   group->group.name + " to cuttlefish-virtuallte " +
                   dispatch::kVirtualLteVersion +
                   "; the group keeps its data"
             : "the farm " + group->farm + " of group " + group->group.name +
                   " is already current");
  return kOk;
}

// Before a launch: the group's farm verifies, or it is refreshed. A farm
// whose dispatcher entries were relinked (cvd's development substitutions)
// is never refreshed silently: LaunchWithChecks reports it. A running group
// is never stopped for a stale farm: start, restart and powerwash refuse
// it. For a stopped group, every check that does not need the refreshed
// farm runs before anything changes (the activation, the sound card; then,
// in RefreshFarm, the plan with the Cuttlefish line, a test exchange on
// the farms' file system and the in-use lock). *refreshed tells that the
// farm was refreshed.
int EnsureCurrentFarm(const CliHost& host, const Io& io, int instance,
                      const VirtualLteGroup* group, const std::string& command,
                      bool* refreshed) {
  *refreshed = false;
  if (farm::VerifyExistingFarm(host.farm, group->farm)) {
    return kOk;
  }
  dispatch::Farm entries;
  entries.root = group->farm;
  for (const char* program : dispatch::kDispatchedPrograms) {
    const std::string entry = group->farm + "/bin/" + program;
    if (!dispatch::CheckFarmLinks(entries, host.farm.prefix, program,
                                  entry.c_str())) {
      return kOk;  // LaunchWithChecks refuses it, with the cause
    }
  }
  const std::string n = std::to_string(instance);
  if (!AllStopped(group->group)) {
    io.Error("the farm of group " + group->group.name + " was made for "
             "other versions of the host tools than the installed ones, "
             "and the group runs: refusing to " + command + " it, a running "
             "group is never stopped or mixed with other versions. Fix: stop "
             "the group (cvd-virtuallte stop " + n + "), then cvd-virtuallte "
             "start " + n + ", which refreshes its farm first (or "
             "cvd-virtuallte refresh " + n + "); the group keeps its data");
    return kFailed;
  }
  auto ready = ReadyActivation(host, instance);
  if (!ready) {
    io.Error(ready.error());
    io.Error("the stale farm of group " + group->group.name + " was not "
             "refreshed: the group could not start after it");
    return kFailed;
  }
  if (auto audio = CheckAudioAccess(host, io, *ready, ready->user); !audio) {
    io.Error(audio.error());
    io.Error("the stale farm of group " + group->group.name + " was not "
             "refreshed: the group could not start after it");
    return kFailed;
  }
  if (int status = RefreshGroup(host, io, instance); status != kOk) {
    return status;
  }
  *refreshed = true;
  return kOk;
}

int Refresh(const CliHost& host, const Io& io,
            const std::vector<std::string>& args) {
  if (args.size() < 2) {
    return Usage(io, "refresh needs an instance number or --group");
  }
  size_t i = 1;
  auto named = TakeOption(args, &i, "group");
  if (!named) {
    return Usage(io, named.error());
  }
  std::optional<int> instance;
  if (*named) {
    const std::string prefix = GroupName(0).substr(0, GroupName(0).size() - 1);
    if ((*named)->rfind(prefix, 0) == 0) {
      instance = ParseInstance((*named)->substr(prefix.size()));
    }
    if (!instance || args.size() != i) {
      return Usage(io, "refresh --group takes a VirtualLTE group name, " +
                           GroupName(1) + " for instance 1");
    }
  } else {
    if (args.size() != 2) {
      return Usage(io, "refresh needs an instance number or --group");
    }
    instance = ParseInstance(args[1]);
    if (!instance) {
      return Usage(io, "\"" + args[1] + "\" is not an instance number");
    }
  }
  if (RunAsRoot(host)) {
    return RefuseRoot(io, "refresh");
  }
  return RefreshGroup(host, io, *instance);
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
// `known`: the group as cvd fleet just gave it, or null to ask cvd fleet.
int LaunchWithChecks(const CliHost& host, const Io& io, int instance,
                     const std::string& command,
                     const std::vector<std::string>& cvd_args,
                     const VirtualLteGroup* known = nullptr) {
  const std::string n = std::to_string(instance);
  auto group = known != nullptr
                   ? tl::expected<VirtualLteGroup, std::string>(*known)
                   : FindGroup(host, instance);
  if (!group) {
    io.Error(group.error());
    return kFailed;
  }
  auto ready = ReadyActivation(host, instance);
  if (!ready) {
    io.Error(ready.error());
    return kFailed;
  }
  if (auto audio = CheckAudioAccess(host, io, *ready, ready->user); !audio) {
    io.Error(audio.error());
    return kFailed;
  }
  if (auto verified = farm::VerifyExistingFarm(host.farm, group->farm);
      !verified) {
    io.Error("the farm of group " + group->group.name + " no longer matches "
             "the installed host tools: " + verified.error());
    io.Error("refusing to start group " + group->group.name +
             ": its programs would mix versions, or run native" +
             RefreshFix(instance));
    return kFailed;
  }
  auto official_root = OfficialRoot(group->farm);
  if (!official_root) {
    io.Error(official_root.error() + RefreshFix(instance));
    return kFailed;
  }

  auto run = RunCvd(host, cvd_args, /*capture=*/false);
  int status = kOk;
  if (!run) {
    io.Error(run.error());
    return kFailed;
  }
  if (run->status != 0) {
    io.Error("cvd " + command + " failed (exit " +
             std::to_string(run->status) +
             "; its messages are above). Fix: correct what cvd reports");
    status = kFailed;
  }

  if (auto verified = farm::VerifyExistingFarm(host.farm, group->farm);
      !verified) {
    io.Error("after cvd " + command + ", the farm of group " +
             group->group.name + " no longer verifies: " + verified.error());
    io.Error("the group was not stopped: its dispatchers refuse a changed "
             "farm at their next start" + RefreshFix(instance));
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
    if (ends(".img") || ends(".zip")) {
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
      ". Fix: give --host-tools the directory cvd fetch put the host package "
      "in, apart from the images (docs/operations.md, \"Fetching\"): the "
      "farm hashes and links every file of it but what cvd fetch adds "
      "(fetcher_config.json, fetch.log, ...)";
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
  for (const auto& [option, value] :
       {std::pair<const char*, const std::string*>{"--host-tools", &host_tools},
        {"--product-path", &product}}) {
    if ((*value)[0] == '~') {
      io.Error(std::string(option) + " " + *value +
               " starts with \"~\", which the shell does not expand after "
               "\"=\" and cvd-virtuallte does not expand either. Fix: write "
               "$HOME/... or the full path");
      return kFailed;
    }
  }
  if (!start && !flags.empty()) {
    return Usage(io, "create --nostart takes no launch flag (" + flags[0] +
                         "): cvd applies them when the group starts. Fix: "
                         "give them to cvd-virtuallte start");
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
  auto ready = ReadyActivation(host, *instance);
  if (!ready) {
    io.Error(ready.error());
    return kFailed;
  }
  if (auto audio = CheckAudioAccess(host, io, *ready, ready->user); !audio) {
    io.Error(audio.error());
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
  const CvdLock cvd_lock = ReadCvdInstanceLock(host, *instance);
  if (cvd_lock.state == CvdLock::State::kUnusable) {
    io.Error("cvd's instance lock " + cvd_lock.path + " is unusable (" +
             cvd_lock.detail + "), so whether another cvd group holds "
             "instance " + n + " cannot be told, and cvd itself would fail "
             "on it. Fix: its owner removes it (ls -l shows the owner), or "
             "an administrator does");
    return kFailed;
  }
  if (cvd_lock.state == CvdLock::State::kInUse) {
    io.Error("instance " + n + " already belongs to a cvd group (" +
             cvd_lock.path +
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
  return LaunchWithChecks(host, io, *instance, "start", cvd_args);
}

bool ValidGroupName(std::string_view name) {
  if (name.empty() || name.size() > 128 ||
      !(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_')) {
    return false;
  }
  for (char c : name) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
      return false;
    }
  }
  return true;
}

void CollectAfterRemove(const CliHost& host, const Io& io) {
  auto farms_dir = farm::FarmsDirFromEnvironment();
  if (!farms_dir) {
    io.Warning("gc skipped: " + farms_dir.error());
    return;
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
}

// stop and remove: <command> (<N> | --group=<name>) [flags]. They need no
// farm and no cvd fleet: cvd finds the group by name itself, so they work
// on a group whose farm is gone, and when cvd fleet fails.
int StopOrRemove(const CliHost& host, const Io& io,
                 const std::vector<std::string>& args) {
  const std::string& command = args[0];
  std::string group;
  if (args.size() < 2) {
    return Usage(io, command + " needs an instance number or --group");
  }
  size_t i = 1;
  auto named = TakeOption(args, &i, "group");
  if (!named) {
    return Usage(io, named.error());
  }
  if (*named) {
    group = **named;
    if (!ValidGroupName(group)) {
      return Usage(io, "\"" + group + "\" is not a cvd group name");
    }
  } else {
    if (args.size() < 2) {
      return Usage(io, command + " needs an instance number or --group");
    }
    const auto instance = ParseInstance(args[1]);
    if (!instance) {
      return Usage(io, "\"" + args[1] + "\" is not an instance number");
    }
    group = GroupName(*instance);
    i = 2;
  }
  const std::vector<std::string> flags(args.begin() + static_cast<long>(i),
                                       args.end());
  if (auto checked = CheckPassthrough(
          command == "stop" ? Passthrough::kStop : Passthrough::kRemove,
          flags);
      !checked) {
    io.Error(checked.error());
    return kUsage;
  }
  if (RunAsRoot(host)) {
    return RefuseRoot(io, command);
  }
  // cvd fleet, when it works, gives a clearer message for a group that does
  // not exist; when it fails, cvd is asked anyway.
  auto groups = Fleet(host);
  if (groups) {
    const bool exists =
        std::any_of(groups->begin(), groups->end(),
                    [&](const FleetGroup& g) { return g.name == group; });
    if (!exists) {
      io.Error("this user has no group " + group +
               ". Fix: cvd-virtuallte status lists this user's VirtualLTE "
               "groups");
      return kFailed;
    }
  } else {
    io.Warning(groups.error());
    io.Warning("going on without cvd fleet: cvd " +
               std::string(command == "stop" ? "stop" : "rm") +
               " finds group " + group + " itself");
  }
  const std::string verb = command == "stop" ? "stop" : "rm";
  std::vector<std::string> cvd_args = {"--group_name=" + group, verb};
  cvd_args.insert(cvd_args.end(), flags.begin(), flags.end());
  auto run = RunCvd(host, cvd_args, /*capture=*/false);
  if (!run) {
    io.Error(run.error());
    return kFailed;
  }
  if (run->status != 0) {
    io.Error("cvd " + verb + " of group " + group + " failed (exit " +
             std::to_string(run->status) +
             "; its messages are above). Fix: correct what cvd reports");
    return kFailed;
  }
  if (command == "stop") {
    io.Say("stopped group " + group);
    return kOk;
  }
  io.Say("removed group " + group);
  CollectAfterRemove(host, io);
  return kOk;
}

// start, restart, powerwash: <command> <N> [flags]
int GroupCommand(const CliHost& host, const Io& io,
                 const std::vector<std::string>& args) {
  const std::string& command = args[0];
  if (command == "stop" || command == "remove") {
    return StopOrRemove(host, io, args);
  }
  if (args.size() < 2) {
    return Usage(io, command + " needs an instance number");
  }
  const auto instance = ParseInstance(args[1]);
  if (!instance) {
    return Usage(io, "\"" + args[1] + "\" is not an instance number");
  }
  const std::vector<std::string> flags(args.begin() + 2, args.end());
  const Passthrough kind =
      command == "start" ? Passthrough::kLaunch : Passthrough::kRestart;
  if (auto checked = CheckPassthrough(kind, flags); !checked) {
    io.Error(checked.error());
    return kUsage;
  }
  if (RunAsRoot(host)) {
    return RefuseRoot(io, command);
  }
  const std::string group = "--group_name=" + GroupName(*instance);
  const std::string n = std::to_string(*instance);
  std::vector<std::string> start_args = {group, "start", "--enable_audio=true",
                                         "--modem_simulator_count=1"};
  auto found = FindGroup(host, *instance);
  if (!found) {
    io.Error(found.error());
    return kFailed;
  }
  bool refreshed = false;
  if (int status =
          EnsureCurrentFarm(host, io, *instance, &*found, command, &refreshed);
      status != kOk) {
    return status;
  }
  const VirtualLteGroup* known = refreshed ? nullptr : &*found;
  if (command == "start") {
    start_args.insert(start_args.end(), flags.begin(), flags.end());
    return LaunchWithChecks(host, io, *instance, "start", start_args, known);
  }
  std::vector<std::string> cvd_args = {group, "--instance_name=" + n, command};
  cvd_args.insert(cvd_args.end(), flags.begin(), flags.end());
  if (!refreshed) {
    return LaunchWithChecks(host, io, *instance, command, cvd_args, known);
  }
  // Stopped and refreshed: restart is a start; powerwash needs the running
  // launcher (cvd powerwash talks to run_cvd), so start, then powerwash.
  io.Say("starting group " + GroupName(*instance) + " on its refreshed farm" +
         (command == "restart" && !flags.empty()
              ? " (the restart flags apply to cvd restart only, not used)"
              : ""));
  if (int status =
          LaunchWithChecks(host, io, *instance, "start", start_args);
      status != kOk || command == "restart") {
    return status;
  }
  return LaunchWithChecks(host, io, *instance, command, cvd_args);
}

// What status can tell from this add-on's own state when cvd fleet fails:
// the activations of this user, their lock files and processes, and the
// farms this user's cvd group directories lead to. Exit 4 when an activated
// instance runs native, else 1 (cvd fleet failed).
int StatusWithoutFleet(const CliHost& host, const Io& io,
                       std::optional<int> only) {
  io.out << "cvd fleet failed: no cvd group state; from cvd-virtuallte's own "
            "state:\n";
  int status = kFailed;
  auto user = CurrentUser(host);
  std::vector<std::string> problems;
  const std::vector<int> instances =
      dispatch::ActivationInstances(host.host, &problems);
  bool any = false;
  for (int instance : instances) {
    if (only && *only != instance) {
      continue;
    }
    auto loaded = dispatch::LoadActivation(host.host, instance);
    if (!loaded || !*loaded || !user || (*loaded)->user != *user) {
      continue;
    }
    any = true;
    const std::string n = std::to_string(instance);
    io.out << "instance " << n << " (activated for " << *user << "):\n";
    if (auto ready = ReadyActivation(host, instance); ready) {
      io.out << "  activation: " << ready->path << ", synced\n";
    } else {
      io.Error("instance " + n + ": " + ready.error());
    }
    auto detected = dispatch::DetectNativeUnderActivation(
        host.host, instance, {host.farm.common_dir});
    if (!detected) {
      io.Error("instance " + n + ": " + detected.error());
      continue;
    }
    if (detected->native) {
      io.Error("instance " + n + ": " + detected->message);
      status = kNative;
    } else {
      io.out << "  " << detected->message << "\n";
    }
    io.out << "  instance locks: modem "
           << (detected->modem_lock_held ? "held" : "free") << ", webRTC "
           << (detected->webrtc_lock_held ? "held" : "free") << "\n";
  }
  if (!any) {
    io.out << "no activation for this user"
           << (only ? " for instance " + std::to_string(*only) : "") << "\n";
  }
  // The farms of this user's cvd group directories (<cvd dir>/<uid>/<id>/
  // artifacts/host_tools), without the names cvd gives the groups.
  for (const std::string& cvd_dir : host.farm.cvd_dirs) {
    const std::string mine = cvd_dir + "/" + std::to_string(getuid());
    DIR* d = opendir(mine.c_str());
    if (d == nullptr) {
      continue;
    }
    std::vector<std::string> bases;
    while (const dirent* e = readdir(d)) {
      const std::string name = e->d_name;
      if (name != "." && name != "..") {
        bases.push_back(mine + "/" + name);
      }
    }
    closedir(d);
    std::sort(bases.begin(), bases.end());
    for (const std::string& base : bases) {
      char resolved[PATH_MAX];
      const std::string link = base + "/artifacts/host_tools";
      if (realpath(link.c_str(), resolved) == nullptr) {
        continue;
      }
      const std::string farm_path = resolved;
      struct stat st {};
      if (lstat((farm_path + "/" + dispatch::kFarmJsonPath).c_str(), &st) !=
          0) {
        continue;
      }
      io.out << "group directory " << base << ": farm " << farm_path;
      if (auto verified = farm::VerifyExistingFarm(host.farm, farm_path);
          verified) {
        io.out << ", verified\n";
      } else {
        io.out << "\n";
        io.Error(base + ": " + verified.error());
      }
    }
  }
  return status;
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
  // No activated instance starts outside the line: said first.
  auto line = BaseLineState(host);
  if (line) {
    io.out << *line << "\n";
  } else {
    io.Error(line.error());
  }
  auto groups = Fleet(host);
  if (!groups) {
    io.Error(groups.error());
    return StatusWithoutFleet(host, io, only);
  }
  int status = line ? kOk : kFailed;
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
      io.Error(g.name + ": " + verified.error() + RefreshFix(*instance));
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
  if (command == "refresh") {
    return Refresh(host, io, args);
  }
  if (command == "gc") {
    return Gc(host, io, args);
  }
  return Usage(io, "unknown command \"" + command + "\"");
}

}  // namespace cuttlefish::cli
