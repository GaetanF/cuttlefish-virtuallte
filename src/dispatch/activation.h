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

#include <sys/types.h>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "dispatch/host.h"
#include "tl/expected.hpp"

// The activation file of a Cuttlefish instance,
// <etc_dir>/instance-<N>.conf: its format and its checks
// (docs/activation.md).
namespace cuttlefish::dispatch {

enum class AudioTransport { kSocket, kDevice };

struct Activation {
  std::string path;
  int instance = 0;
  std::string user;
  std::string mbim_device;  // as written
  AudioTransport transport = AudioTransport::kSocket;
  std::string audio;  // audio_socket or audio_device, as written
  bool sandbox = true;
  bool allow_unqualified_host = false;
  // SHA-256 of the file's bytes (LoadActivation): what the sync tool
  // records in the instance's lock files.
  std::string sha256;
};

inline constexpr size_t kMaxSocketPathLength = 107;  // sun_path minus NUL

std::string ActivationPath(const Host& host, int instance);

// host.etc_dir must exist (the package installs it), not be a symbolic
// link, be owned by host.etc_owner and be writable by nobody else: only then
// does a missing activation file mean "native".
tl::expected<void, std::string> CheckEtcDir(const Host& host);

// Parses the contents of an activation file. Syntax and values only: the
// files, devices and users it names are not looked up.
tl::expected<Activation, std::string> ParseActivation(const Host& host,
                                                      const std::string& path,
                                                      std::string_view text,
                                                      int instance);

// The activation of `instance`: nullopt when its file does not exist (the
// instance is native). Any other condition, including a file that cannot be
// read, is an error: a regular file, not a symbolic link, owned by
// host.etc_owner and writable by nobody else.
tl::expected<std::optional<Activation>, std::string> LoadActivation(
    const Host& host, int instance);

// The MBIM device of an activation: the character device its path resolves
// to.
struct MbimDevice {
  std::string canonical;
  dev_t rdev = 0;
};
tl::expected<MbimDevice, std::string> ResolveMbimDevice(const Activation& a);

// An audio_device activation's sound card and MBIM modem are the same USB
// device: the USB device above <sys_dir>/class/sound/card<index>/device is
// the one above <sys_dir>/class/usbmisc/<node>/device, <node> being the
// name mbim_device resolves to (cdc-wdm<N>). Card ids and indexes follow the
// plug order; this is what keeps a UE's call audio on its own instance.
// Any other outcome is an error, with no fallback: a card or a modem that
// is absent, a card that is not on USB, a sysfs entry that cannot be read,
// or two different USB devices. Precondition: a.transport is kDevice.
tl::expected<void, std::string> CheckAudioPairing(const Host& host,
                                                  const Activation& a);

// An audio_socket activation's socket is in a directory only root or the
// activation's user can write to (no one else can bind the name first):
// owned by root or that user, neither group- nor world-writable.
// Precondition: a.transport is kSocket. A directory that does not exist is
// an error when must_exist, else nullopt is returned (not checked);
// true: checked.
tl::expected<bool, std::string> CheckAudioSocketDir(const Host& host,
                                                    const Activation& a,
                                                    bool must_exist);

// The canonical path of an audio socket: its directory resolved when it
// exists (the socket itself may not exist yet), else the path as written,
// which ParseActivation has checked has no ".", ".." or empty component.
std::string CanonicalSocketPath(const std::string& path);

// The instance numbers of the activation files under host.etc_dir, sorted.
// A file named instance-<something else>.conf (instance-01.conf) is a
// problem; a directory that does not exist has none.
// A directory that cannot be listed, or a listing that fails midway, is a
// system error, in *system_errors when given, else in *problems.
std::vector<int> ActivationInstances(
    const Host& host, std::vector<std::string>* problems,
    std::vector<std::string>* system_errors = nullptr);

// Checks every activation file under host.etc_dir together, for the
// management CLI: each file must load; its user must exist and have the
// cuttlefish-virtuallte group; no two may name the same MBIM device (by
// path, and by device number when it exists), the same sound card, or the
// same audio socket. Returns one message per problem, empty when all is
// well.
std::vector<std::string> ValidateActivations(const Host& host);
// The same, for the sync tool, which tells the two kinds of problem apart:
// a file or directory that cannot be listed, opened or read (the system
// failed: *system_errors) from an invalid activation (returned). It also
// gives every activation it loaded and checked, by instance: each file is
// read once, so what the caller uses is what was validated.
std::vector<std::string> ValidateActivations(
    const Host& host, std::map<int, Activation>* activations,
    std::vector<std::string>* system_errors);

}  // namespace cuttlefish::dispatch
