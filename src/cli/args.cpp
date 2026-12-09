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

#include "cli/args.h"

#include <charconv>
#include <string>
#include <string_view>
#include <vector>

#include "cli/cli.h"

namespace cuttlefish::cli {
namespace {

enum class Kind { kValue, kBool };

struct Allowed {
  const char* name;
  Kind kind;
};

// Flags of cvd create/start (v1.57.15: cvd_internal_start, launch_cvd and
// assemble_cvd) that change neither the instance number, the host tools,
// the modem, the audio nor how cvd-virtuallte checks a start.
constexpr Allowed kLaunch[] = {
    {"blank_data_image_mb", Kind::kValue},
    {"blank_sdcard_image_mb", Kind::kValue},
    {"bootloader", Kind::kValue},
    {"console", Kind::kBool},
    {"cpus", Kind::kValue},
    {"data_policy", Kind::kValue},
    {"dpi", Kind::kValue},
    {"extra_bootconfig_args", Kind::kValue},
    {"extra_kernel_cmdline", Kind::kValue},
    {"gpu_mode", Kind::kValue},
    {"guest_enforce_security", Kind::kBool},
    {"initramfs_path", Kind::kValue},
    {"kernel_path", Kind::kValue},
    {"memory_mb", Kind::kValue},
    {"refresh_rate_hz", Kind::kValue},
    {"report_anonymous_usage_stats", Kind::kValue},
    {"restart_subprocesses", Kind::kBool},
    {"resume", Kind::kBool},
    {"setupwizard_mode", Kind::kValue},
    {"use_overlay", Kind::kBool},
    {"use_sdcard", Kind::kBool},
    {"vhost_net", Kind::kBool},
    {"vm_manager", Kind::kValue},
    {"webrtc_device_id", Kind::kValue},
    {"x_res", Kind::kValue},
    {"y_res", Kind::kValue},
};

// cvd stop (stop.cpp).
constexpr Allowed kStop[] = {
    {"clear_instance_dirs", Kind::kBool},
    {"wait_for_launcher_seconds", Kind::kValue},
};

// cvd restart and cvd powerwash (restart.cpp, powerwash.cpp).
constexpr Allowed kRestart[] = {
    {"boot_timeout", Kind::kValue},
    {"wait_for_launcher", Kind::kValue},
};

struct Owned {
  const char* name;
  const char* why;
};

// Flags cvd-virtuallte sets itself, or that would defeat its checks.
constexpr Owned kOwned[] = {
    {"host_substitutions",
     "it relinks files of the group's host tools to cuttlefish-common, the "
     "dispatchers included, and the instance would run native"},
    {"host_path", "cvd-virtuallte sets it to the group's farm"},
    {"product_path", "give it to create as --product-path=<dir>"},
    {"config_file",
     "it makes cvd create load an environment file, which bypasses the "
     "farm and the instance number"},
    {"reuse", "it may reuse a group made on other host tools"},
    {"start", "cvd-virtuallte starts the group itself, with its checks; "
              "create takes --nostart"},
    {"daemon",
     "cvd-virtuallte checks the instance after cvd start returns, which "
     "needs cvd start to return while the device runs"},
    {"instance_nums",
     "a VirtualLTE group has one instance, the activated number"},
    {"num_instances",
     "a VirtualLTE group has one instance, the activated number"},
    {"base_instance_num",
     "a VirtualLTE group has one instance, the activated number"},
    {"group_name", "cvd-virtuallte names the group virtuallte_<N>"},
    {"instance_name", "cvd-virtuallte selects the instance itself"},
    {"instance_names", "cvd-virtuallte selects the instance itself"},
    {"enable_audio",
     "VirtualLTE needs audio; cvd-virtuallte sets --enable_audio=true"},
    {"modem_simulator_count",
     "one VirtualLTE modem backs one simulated modem; cvd-virtuallte sets "
     "--modem_simulator_count=1"},
    {"enable_modem_simulator",
     "VirtualLTE replaces the modem simulator, which must run"},
    {"start_webrtc",
     "webRTC carries VirtualLTE's call audio and must run"},
    {"print_group_format", "cvd-virtuallte reads cvd's output itself"},
};

template <size_t N>
const Allowed* FindAllowed(const Allowed (&list)[N], std::string_view name) {
  for (const Allowed& a : list) {
    if (name == a.name) {
      return &a;
    }
  }
  return nullptr;
}

const Allowed* FindIn(Passthrough kind, std::string_view name) {
  switch (kind) {
    case Passthrough::kLaunch:
      return FindAllowed(kLaunch, name);
    case Passthrough::kStop:
      return FindAllowed(kStop, name);
    case Passthrough::kRestart:
      return FindAllowed(kRestart, name);
    case Passthrough::kRemove:
      return nullptr;
  }
  return nullptr;
}

template <size_t N>
std::string Join(const Allowed (&list)[N]) {
  std::string names;
  for (const Allowed& a : list) {
    names += (names.empty() ? "--" : ", --") + std::string(a.name);
  }
  return names;
}

}  // namespace

std::string AllowedFlags(Passthrough kind) {
  switch (kind) {
    case Passthrough::kLaunch:
      return Join(kLaunch);
    case Passthrough::kStop:
      return Join(kStop);
    case Passthrough::kRestart:
      return Join(kRestart);
    case Passthrough::kRemove:
      return "none";
  }
  return "none";
}

tl::expected<void, std::string> CheckPassthrough(
    Passthrough kind, const std::vector<std::string>& flags) {
  for (const std::string& flag : flags) {
    const std::string allowed = "Fix: drop it; the flags accepted here are " +
                                AllowedFlags(kind) + " (docs/operations.md)";
    if (flag.size() < 3 || flag.compare(0, 2, "--") != 0 || flag[2] == '-') {
      return tl::unexpected(
          "\"" + flag +
          "\": not a cvd flag of the form --name=value (single-dash flags, "
          "separate values, positional arguments and \"--\" are refused). " +
          allowed);
    }
    const std::string_view body = std::string_view(flag).substr(2);
    const size_t eq = body.find('=');
    const std::string_view name = body.substr(0, eq);
    const bool has_value = eq != std::string_view::npos;
    const std::string_view value =
        has_value ? body.substr(eq + 1) : std::string_view();
    // A boolean may be negated: --nofoo.
    std::string_view base = name;
    const Allowed* found = FindIn(kind, name);
    bool negated = false;
    if (found == nullptr && name.substr(0, 2) == "no") {
      base = name.substr(2);
      found = FindIn(kind, base);
      negated = found != nullptr;
    }
    for (const Owned& owned : kOwned) {
      if (base == owned.name || name == owned.name) {
        return tl::unexpected("\"" + flag + "\" is refused: " + owned.why +
                              ". " + allowed);
      }
    }
    if (found == nullptr) {
      return tl::unexpected("\"" + flag + "\" is not on the allow-list. " +
                            allowed +
                            ", or ask for the flag to be added");
    }
    if (found->kind == Kind::kBool) {
      if (negated && has_value) {
        return tl::unexpected("\"" + flag +
                              "\": a negated flag takes no value. Fix: write "
                              "--" + std::string(base) + "=false");
      }
      if (has_value && value != "true" && value != "false") {
        return tl::unexpected("\"" + flag +
                              "\": the value must be true or false. Fix: "
                              "write --" + std::string(base) + "=true or --" +
                              std::string(base) + "=false");
      }
    } else if (!has_value || value.empty()) {
      return tl::unexpected("\"" + flag + "\": a value is required. Fix: " +
                            "write --" + std::string(name) + "=<value>");
    }
  }
  return {};
}

std::optional<int> ParseInstance(std::string_view text) {
  int value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || text[0] == '0' || ec != std::errc() ||
      ptr != text.data() + text.size() || value < 1 || value > kMaxInstance) {
    return std::nullopt;
  }
  return value;
}

tl::expected<std::optional<std::string>, std::string> TakeOption(
    const std::vector<std::string>& args, size_t* i, std::string_view name) {
  const std::string& arg = args[*i];
  const std::string flag = "--" + std::string(name);
  std::optional<std::string> value;
  if (arg == flag) {
    if (*i + 1 >= args.size()) {
      return tl::unexpected(flag + " needs a value");
    }
    value = args[*i + 1];
    *i += 2;
  } else if (arg.compare(0, flag.size() + 1, flag + "=") == 0) {
    value = arg.substr(flag.size() + 1);
    *i += 1;
  } else {
    return std::optional<std::string>();
  }
  if (value->empty()) {
    return tl::unexpected(flag + " needs a non-empty value");
  }
  return value;
}

}  // namespace cuttlefish::cli
