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

// The modem's own sandbox: Landlock (filesystem), a seccomp-bpf allow-list
// (system calls) and PR_SET_NO_NEW_PRIVS. docs/sandbox.md describes the
// guarantees, the inputs and how to diagnose a denial.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace cuttlefish::sandbox {

// The environment variable that disables the sandbox.
inline constexpr char kModeVariable[] = "CFVL_MODEM_SANDBOX";

enum class Mode { kEnabled, kDisabled };

// Reads CFVL_MODEM_SANDBOX: unset means enabled, "off" means disabled. Any
// other value, the empty string included, is an error (the message names the
// variable and the value).
std::optional<std::string> ParseMode(const char* value, Mode* mode);

// What the modem may reach once sandboxed. Paths are as the modem uses them;
// symbolic links are followed when the rules are built.
struct Inputs {
  // The Cuttlefish config file (read only).
  std::string config_file;
  // The instance directory: nvram, SIM profiles, logs (read and write).
  std::string instance_dir;
  // Log files the modem writes, opened before the sandbox (write).
  std::vector<std::string> log_files;
  // The modem's shipped files, <host artifacts>/etc/modem_simulator (read
  // only, each regular file beneath it).
  std::string modem_etc_dir;
  // Host files the modem reads, such as /etc/timezone (read only, optional).
  std::vector<std::string> host_files;
  // MODEM_MBIM_DEVICE, empty when unset (read, write and device ioctls).
  std::string mbim_device;
  // MODEM_CALL_AUDIO_STATE_SOCKET, empty when unset. Validated only: the
  // modem connects to it, which needs no filesystem right.
  std::string call_audio_state_socket;
};

// Startup validation of |inputs| for the sandbox: absolute canonical paths,
// the MBIM node an existing character device outside /proc, /sys, the
// instance directory an existing directory that is not a shared one, and the
// call audio state socket in a directory of its own. Returns the first error,
// or std::nullopt.
std::optional<std::string> ValidateInputs(const Inputs& inputs);

// Landlock access rights (uapi values, stable across kernels).
namespace access {
inline constexpr uint64_t kExecute = 1ULL << 0;
inline constexpr uint64_t kWriteFile = 1ULL << 1;
inline constexpr uint64_t kReadFile = 1ULL << 2;
inline constexpr uint64_t kReadDir = 1ULL << 3;
inline constexpr uint64_t kRemoveDir = 1ULL << 4;
inline constexpr uint64_t kRemoveFile = 1ULL << 5;
inline constexpr uint64_t kMakeChar = 1ULL << 6;
inline constexpr uint64_t kMakeDir = 1ULL << 7;
inline constexpr uint64_t kMakeReg = 1ULL << 8;
inline constexpr uint64_t kMakeSock = 1ULL << 9;
inline constexpr uint64_t kMakeFifo = 1ULL << 10;
inline constexpr uint64_t kMakeBlock = 1ULL << 11;
inline constexpr uint64_t kMakeSym = 1ULL << 12;
inline constexpr uint64_t kRefer = 1ULL << 13;      // ABI 2
inline constexpr uint64_t kTruncate = 1ULL << 14;   // ABI 3
inline constexpr uint64_t kIoctlDev = 1ULL << 15;   // ABI 5
// Rights that apply to a file (the others apply to a directory's entries).
inline constexpr uint64_t kFileRights =
    kExecute | kWriteFile | kReadFile | kTruncate | kIoctlDev;
}  // namespace access

// The filesystem rights a Landlock ABI version can restrict.
uint64_t HandledFsAccess(int abi);

struct LandlockRule {
  std::string path;
  uint64_t access = 0;
  // A required path that cannot be opened is an error; an optional one is
  // skipped.
  bool required = true;
};

// The Landlock rules for |inputs|, before masking by the kernel's ABI. Walks
// |inputs.modem_etc_dir| and resolves every symbolic link, so that a file
// reached through a link is allowed at its target.
std::vector<LandlockRule> BuildLandlockRules(const Inputs& inputs);

// One seccomp rule: |syscall| is allowed when every condition of one of the
// alternatives in |any_of| holds, or always when |any_of| is empty. A rule
// with |errno_value| set returns that error instead of running the syscall.
struct ArgCondition {
  unsigned int arg = 0;
  uint64_t mask = ~0ULL;  // the argument is masked before the comparison
  uint64_t value = 0;
};
using Alternative = std::vector<ArgCondition>;
struct SyscallRule {
  std::string syscall;
  std::vector<Alternative> any_of;
  std::optional<int> errno_value;
  // Absent on some architectures (open, poll on arm64); skipped there.
  bool optional = false;
};

// Whether |fd| is connected to the systemd journal, as GLib's default log
// writer decides it (g_log_writer_is_journald): the peer of a UNIX socket
// whose path starts with /run/systemd/journal/ or /run/systemd/journal.
bool FdIsJournal(int fd);

// The seccomp allow-list. |pid| is the process's own pid: signals may only be
// sent to it. |stderr_is_journal|: GLib then logs with sendmsg, which is
// allowed only in that case.
std::vector<SyscallRule> BuildSyscallPolicy(int pid, bool stderr_is_journal);

// The ioctl requests the modem may issue (TCGETS, IOCTL_WDM_MAX_COMMAND).
std::vector<uint64_t> AllowedIoctls();

// Checks that libseccomp can turn |rules| into a filter for this
// architecture, without loading it. Returns the first error.
std::optional<std::string> CheckSyscallPolicy(
    const std::vector<SyscallRule>& rules);

// The kernel's Landlock ABI version, or a negative errno when Landlock is
// unavailable (-ENOSYS: not built, -EOPNOTSUPP: not enabled at boot).
int LandlockAbi();

struct Options {
  // Uses at most this Landlock ABI version (tests use it to check older
  // kernels' behaviour on a newer one).
  int max_landlock_abi = 1 << 30;
  // Replaces FdIsJournal(STDERR_FILENO) (tests: a journal needs root).
  std::optional<bool> stderr_is_journal;
};

// The lowest Landlock ABI version the sandbox runs on.
inline constexpr int kMinLandlockAbi = 1;

// Applies the sandbox to the calling process, which must still have a single
// thread. On success returns std::nullopt and sets |summary| to a one-line
// description; otherwise returns the reason, and the process may be partly
// restricted (the caller must exit).
std::optional<std::string> Apply(const Inputs& inputs, const Options& options,
                                 std::string* summary);

}  // namespace cuttlefish::sandbox
