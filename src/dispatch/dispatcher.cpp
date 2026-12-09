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

#include "dispatch/dispatcher.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "config/instance_env.h"
#include "dispatch/activation.h"
#include "dispatch/alsa.h"
#include "dispatch/compat.h"
#include "dispatch/debversion.h"
#include "dispatch/farm.h"
#include "dispatch/files.h"
#include "dispatch/json.h"
#include "dispatch/locks.h"
#include "dispatch/runtime.h"

namespace cuttlefish::dispatch {
namespace {

// The instance configuration of a large group stays far below this.
constexpr size_t kMaxConfigSize = 16 * 1024 * 1024;

tl::expected<int, std::string> InstanceNumber() {
  const InstanceSource source = InstanceSourceFromEnvironment();
  if (source.kind != InstanceSource::Kind::kInstanceVariable &&
      source.kind != InstanceSource::Kind::kVsocUser) {
    return kDefaultInstance;
  }
  const char* variable = source.kind == InstanceSource::Kind::kVsocUser
                             ? "USER"
                             : kCuttlefishInstanceEnvVarName;
  try {
    bool defaulted = false;
    return InstanceFromString(source.value, &defaulted);
  } catch (const std::exception&) {
    return tl::unexpected(std::string(variable) + "=\"" + source.value +
                          "\" is not an instance number, so the instance "
                          "cannot be told. Fix: start the instance with cvd, "
                          "which sets " + kCuttlefishInstanceEnvVarName);
  }
}

bool HasGroup(gid_t group) {
  if (getegid() == group) {
    return true;
  }
  const int count = getgroups(0, nullptr);
  if (count <= 0) {
    return false;
  }
  std::vector<gid_t> groups(count);
  const int got = getgroups(count, groups.data());
  for (int i = 0; i < got; ++i) {
    if (groups[i] == group) {
      return true;
    }
  }
  return false;
}

// Value of the flag `name` in argv, if given.
const char* FlagValue(int argc, char** argv, std::string_view name) {
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg.substr(0, 2) == "--") {
      arg.remove_prefix(2);
    } else if (arg.substr(0, 1) == "-") {
      arg.remove_prefix(1);
    } else {
      continue;
    }
    if (arg.substr(0, name.size()) == name && arg.size() > name.size() &&
        arg[name.size()] == '=') {
      return arg.data() + name.size() + 1;
    }
  }
  return nullptr;
}

bool IsScrubbed(std::string_view entry) {
  const std::string_view name = entry.substr(0, entry.find('='));
  for (const char* scrubbed : kScrubbedVariables) {
    if (name == scrubbed) {
      return true;
    }
  }
  return false;
}

}  // namespace

const char* ProgramName(Role role) {
  return role == Role::kModem ? "modem_simulator" : "webRTC";
}

tl::expected<ExecPlan, std::string> PlanDispatch(Role role, const Host& host,
                                                 int argc, char** argv,
                                                 char** envp) {
  const std::string program = ProgramName(role);

  // Native or activated. Nothing is written and no variable is read but the
  // instance's, so that a native instance gets exactly what the official
  // binary would have.
  auto instance = InstanceNumber();
  if (!instance) {
    return tl::unexpected(instance.error());
  }
  auto farm = LocateFarm(argc > 0 ? argv[0] : nullptr);
  if (!farm) {
    return tl::unexpected(farm.error());
  }
  // Also the stale-farm check, in both modes: the stat the executable test
  // makes is compared with the one farm.json recorded.
  auto official = OfficialBinary(*farm, program);
  if (!official) {
    return tl::unexpected(official.error());
  }
  // The farm still leads both programs to the dispatchers: a development
  // substitution may have relinked the other one to the official binary,
  // which then runs without any dispatcher to refuse it.
  if (auto ok = CheckFarmLinks(*farm, host.prefix, program,
                               argc > 0 ? argv[0] : nullptr);
      !ok) {
    return tl::unexpected(ok.error());
  }
  if (auto ok = CheckEtcDir(host); !ok) {
    return tl::unexpected(ok.error());
  }
  auto loaded = LoadActivation(host, *instance);
  if (!loaded) {
    return tl::unexpected(loaded.error());
  }
  ExecPlan plan;
  if (!loaded->has_value()) {
    // The farm is in use for as long as the program executed lives.
    auto farm_fd = HoldFarm(*farm);
    if (!farm_fd) {
      return tl::unexpected(farm_fd.error());
    }
    plan.farm_fd = *farm_fd;
    plan.native = true;
    plan.path = *official;
    return plan;
  }
  const Activation& a = **loaded;
  const std::string n = std::to_string(*instance);

  // The user.
  const auto user = host.user_name ? host.user_name(geteuid()) : std::nullopt;
  if (!user) {
    return tl::unexpected("the effective uid " + std::to_string(geteuid()) +
                          " has no user name; " + a.path +
                          " allows only user " + a.user);
  }
  if (*user != a.user) {
    return tl::unexpected(a.path + ": instance " + n +
                          " may be run only by user " + a.user +
                          ", not by " + *user +
                          ". Fix: start the instance as " + a.user +
                          ", or change user= in " + a.path);
  }
  const auto group = host.group_id ? host.group_id() : std::nullopt;
  if (!group) {
    return tl::unexpected(std::string("the group ") + kGroupName +
                          " does not exist. Fix: reinstall "
                          "cuttlefish-virtuallte, which creates it");
  }
  if (!HasGroup(*group)) {
    return tl::unexpected("user " + *user + " is not in the group " +
                          kGroupName + ". Fix: usermod -aG " + kGroupName +
                          " " + *user + ", then log in again");
  }

  // run_cvd and the instance configuration must be the ones our binaries
  // were built against.
  auto manifest = LoadManifest(host.prefix + "/compat/manifest.json");
  if (!manifest) {
    return tl::unexpected(manifest.error());
  }
  // The installed cuttlefish-base must be of the line our binaries were built
  // for, before anything else is compared: allow_unqualified_host accepts an
  // unqualified build within that line, never another line.
  if (auto ok = CheckBaseLine(
          *manifest,
          host.base_version
              ? host.base_version()
              : tl::expected<std::string, std::string>(tl::unexpected(
                    std::string("no way to read it on this host"))));
      !ok) {
    return tl::unexpected(ok.error());
  }
  if (auto ok = CheckArgvFlags(*manifest, program, argc, argv); !ok) {
    return tl::unexpected(ok.error());
  }
  const std::string config_path = ConfigFilePathFromEnvironment();
  auto config_text = ReadSmallFile(config_path, kMaxConfigSize);
  if (!config_text) {
    return tl::unexpected("the instance configuration " + config_path +
                          " cannot be read: " + config_text.error() +
                          ". Fix: start the instance with cvd, which sets "
                          "CUTTLEFISH_CONFIG_FILE");
  }
  auto config = json::Parse(*config_text);
  if (!config) {
    return tl::unexpected("the instance configuration " + config_path +
                          " is not valid JSON: " + config.error());
  }
  for (const std::string& reader : {program, std::string("dispatcher")}) {
    if (auto ok = CheckConfigKeys(*manifest, reader, *config, config_path,
                                  *instance);
        !ok) {
      return tl::unexpected(ok.error());
    }
  }
  const json::Value* audio =
      FindKey(*config, "instances.<id>.enable_audio", *instance);
  if (audio == nullptr || !audio->is_bool() || !audio->as_bool()) {
    return tl::unexpected(
        a.path + " activates instance " + n + ", but the instance's audio is "
        "disabled (instances." + n + ".enable_audio in " + config_path +
        "): VirtualLTE call audio needs it. Fix: create the instance with "
        "--enable_audio=true, or remove " + a.path);
  }
  // Both programs check what run_cvd does with the modem: with the modem
  // simulator disabled it starts no modem at all, so only webRTC would run
  // VirtualLTE's side and the instance would have no MBIM modem.
  const json::Value* modem_enabled =
      FindKey(*config, "instances.<id>.enable_modem_simulator", *instance);
  if (modem_enabled == nullptr || !modem_enabled->is_bool() ||
      !modem_enabled->as_bool()) {
    return tl::unexpected(
        a.path + " activates instance " + n + ", but the instance's modem "
        "simulator is disabled (instances." + n + ".enable_modem_simulator "
        "in " + config_path + "), so run_cvd starts no modem for the MBIM "
        "device. Fix: create the instance with --enable_modem_simulator=true "
        "(and without --enable_minimal_mode or a netsim modem), or remove " +
        a.path);
  }
  const json::Value* modem_count = FindKey(
      *config, "instances.<id>.modem_simulator_instance_number", *instance);
  if (modem_count == nullptr || !modem_count->is_integer() ||
      modem_count->as_integer() != 1) {
    return tl::unexpected(
        a.path + " activates instance " + n + ", but the instance has " +
        (modem_count != nullptr && modem_count->is_integer()
             ? std::to_string(modem_count->as_integer())
             : std::string("an unknown number of")) +
        " simulated modems (instances." + n +
        ".modem_simulator_instance_number in " + config_path +
        "); an external MBIM modem backs exactly one. Fix: create the "
        "instance with --modem_simulator_count=1");
  }

  // What this program uses.
  const bool modem = role == Role::kModem;
  const std::string lock_instance = InstanceLockName(*instance, modem);
  std::string what_instance = "the modem of instance " + n;
  std::string lock_resource;
  std::string what_resource;
  if (modem) {
    if (const char* fds = FlagValue(argc, argv, "server_fds")) {
      // "-server_fds=" with nothing after it: no descriptor.
      const size_t count =
          *fds == '\0' ? 0 : 1 + std::count(fds, fds + std::strlen(fds), ',');
      if (count != 1) {
        return tl::unexpected(
            a.path + " activates instance " + n + ", but run_cvd asks for " +
            std::to_string(count) + " simulated modems (-server_fds=" + fds +
            "); an external MBIM modem backs exactly one. Fix: create the "
            "instance with --modem_simulator_count=1");
      }
    }
    auto device = ResolveMbimDevice(a);
    if (!device) {
      return tl::unexpected(device.error());
    }
    plan.env.push_back("MODEM_MBIM_DEVICE=" + device->canonical);
    lock_resource = MbimLockName(host, a);
    what_resource = "the MBIM device " + a.mbim_device + " (" +
                    device->canonical + ")";
  } else {
    if (a.transport == AudioTransport::kDevice) {
      auto card = ResolveAlsaCard(a.audio, host.proc_dir);
      if (!card) {
        return tl::unexpected(a.path + ": audio_device " + a.audio + ": " +
                              card.error() +
                              ". Fix: plug in the call audio device, or "
                              "correct audio_device");
      }
      // The card must be the activation's modem's own (no fallback).
      if (auto paired = CheckAudioPairing(host, a); !paired) {
        return tl::unexpected(paired.error());
      }
      what_resource = "the sound card " + card->id + " (audio_device=" +
                      a.audio + ")";
    } else {
      if (auto safe = CheckAudioSocketDir(host, a, /*must_exist=*/true);
          !safe) {
        return tl::unexpected(safe.error());
      }
      what_resource = "the audio socket " + a.audio;
    }
    lock_resource = AudioLockName(a);
  }

  // The official host build must be a qualified one.
  auto fingerprint = ComputeHostFingerprint(farm->official_root);
  if (!fingerprint) {
    return tl::unexpected(fingerprint.error());
  }
  if (!IsQualified(*manifest, HostArch(), *fingerprint)) {
    const std::string description =
        "the official host tools under " + farm->official_root +
        " are not a qualified host build for " + std::string(HostArch()) +
        " (" + fingerprint->Describe() + "; farm fingerprint " +
        farm->fingerprint + ")";
    if (!a.allow_unqualified_host) {
      return tl::unexpected(
          description +
          ". Fix: install a qualified cuttlefish-base (docs/compatibility.md), "
          "or accept this host for instance " + n +
          " with allow_unqualified_host=true in " + a.path);
    }
    plan.warning = description + "; running " + program + " because " +
                   a.path + " sets allow_unqualified_host=true";
  }

  // The runtime directory and the call state socket's path.
  if (auto ok = CheckRunDir(host, *group); !ok) {
    return tl::unexpected(ok.error());
  }
  auto instance_dir = EnsureInstanceDir(host, *instance);
  if (!instance_dir) {
    return tl::unexpected(instance_dir.error());
  }
  if (auto ok = CheckStateSocketDir(*instance_dir); !ok) {
    return tl::unexpected(ok.error());
  }
  const std::string state_socket =
      *instance_dir + "/" + kStateSocketName;
  if (state_socket.size() > kMaxSocketPathLength) {
    return tl::unexpected("the call state socket path " + state_socket +
                          " is longer than " +
                          std::to_string(kMaxSocketPathLength) +
                          " bytes. Fix: reinstall cuttlefish-virtuallte, whose "
                          "runtime directory is /run/cuttlefish-virtuallte");
  }
  if (!modem) {
    what_instance =
        "the webRTC of instance " + n + " (and its call state socket " +
        state_socket + ")";
  }

  // Our binary.
  const std::string ours = host.prefix + "/bin/" + program;
  struct stat st {};
  if (lstat(ours.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
      access(ours.c_str(), X_OK) != 0) {
    return tl::unexpected(ours +
                          " is not an executable regular file. Fix: "
                          "reinstall cuttlefish-virtuallte");
  }

  // The locks, last but the activation record.
  auto locks_dir = CheckLocksDir(host);
  if (!locks_dir) {
    return tl::unexpected(locks_dir.error());
  }
  auto release = [&plan] {
    for (int held : plan.lock_fds) {
      close(held);
    }
    plan.lock_fds.clear();
  };
  for (const auto& [name, what] :
       {std::pair{lock_instance, what_instance},
        std::pair{lock_resource, what_resource}}) {
    auto held = AcquireLock(host, *group, *locks_dir, name, what, a.path);
    if (!held) {
      release();
      return tl::unexpected(held.error());
    }
    plan.lock_fds.push_back(held->fd);
    // The sync tool records the activation it made the locks for in the
    // instance locks: another one has not been synced, and its resource
    // locks may not be its own.
    if (name == lock_instance && held->content != a.sha256 + "\n") {
      release();
      return tl::unexpected(
          a.path + " is not the activation " + kSyncToolName + " last "
          "recorded for instance " + n + " (in " + *locks_dir + "/" + name +
          "): it changed since. Fix: stop instance " + n + " if it runs, run " +
          kSyncToolName + " as root, then start it");
    }
  }
  if (auto ok = RecordActivation(host, *instance_dir, *locks_dir, modem, a);
      !ok) {
    release();
    return tl::unexpected(ok.error());
  }

  // The environment: the activation's MODEM_* (docs/activation.md,
  // "Environment") in place of any inherited.
  std::vector<std::string> injected = std::move(plan.env);
  if (role == Role::kModem) {
    if (a.transport == AudioTransport::kDevice) {
      injected.push_back("MODEM_CALL_AUDIO_STATE_SOCKET=" + state_socket);
    }
    if (!a.sandbox) {
      injected.push_back("CFVL_MODEM_SANDBOX=off");
    }
  } else if (a.transport == AudioTransport::kDevice) {
    injected.push_back("MODEM_AUDIO_DEVICE=" + a.audio);
    injected.push_back("MODEM_CALL_AUDIO_STATE_SOCKET=" + state_socket);
  } else {
    injected.push_back("MODEM_AUDIO_SOCKET=" + a.audio);
  }
  plan.env.clear();
  for (char** e = envp; e != nullptr && *e != nullptr; ++e) {
    if (!IsScrubbed(*e)) {
      plan.env.emplace_back(*e);
    }
  }
  plan.env.insert(plan.env.end(), injected.begin(), injected.end());
  auto farm_fd = HoldFarm(*farm);
  if (!farm_fd) {
    release();
    return tl::unexpected(farm_fd.error());
  }
  plan.farm_fd = *farm_fd;
  plan.path = ours;
  return plan;
}

}  // namespace cuttlefish::dispatch
