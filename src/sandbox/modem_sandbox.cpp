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

#include "sandbox/modem_sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/landlock.h>
#include <linux/types.h>
#include <linux/usb/cdc-wdm.h>
#include <seccomp.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>

#include "fmt/format.h"

namespace cuttlefish::sandbox {
namespace {

namespace fs = std::filesystem;

// Network rights (ABI 4) and scopes (ABI 6). Defined here because the uapi
// header of older distributions (Debian 12: linux 6.1) lacks them; the values
// are kernel ABI.
constexpr uint64_t kNetBindTcp = 1ULL << 0;
constexpr uint64_t kNetConnectTcp = 1ULL << 1;
constexpr uint64_t kScopeSignal = 1ULL << 1;

// struct landlock_ruleset_attr as of ABI 6. The kernel takes the size of the
// structure the caller knows; trailing fields an older kernel does not know
// must be zero, and are when the ABI does not support them.
struct RulesetAttr {
  uint64_t handled_access_fs;
  uint64_t handled_access_net;
  uint64_t scoped;
};

int CreateRuleset(const RulesetAttr* attr, size_t size, uint32_t flags) {
  return static_cast<int>(
      syscall(SYS_landlock_create_ruleset, attr, size, flags));
}

int AddPathRule(int ruleset_fd, const landlock_path_beneath_attr& rule) {
  return static_cast<int>(syscall(SYS_landlock_add_rule, ruleset_fd,
                                  LANDLOCK_RULE_PATH_BENEATH, &rule, 0));
}

int RestrictSelf(int ruleset_fd) {
  return static_cast<int>(syscall(SYS_landlock_restrict_self, ruleset_fd, 0));
}

class ScopedFd {
 public:
  explicit ScopedFd(int fd) : fd_(fd) {}
  ~ScopedFd() {
    if (fd_ >= 0) {
      close(fd_);
    }
  }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  int get() const { return fd_; }

 private:
  int fd_;
};

// An absolute path without empty, "." or ".." components or a trailing "/".
bool IsCanonicalAbsolute(std::string_view path) {
  if (path.empty() || path[0] != '/') {
    return false;
  }
  if (path == "/") {
    return true;
  }
  if (path.back() == '/') {
    return false;
  }
  size_t start = 1;
  while (start <= path.size()) {
    size_t end = path.find('/', start);
    if (end == std::string_view::npos) {
      end = path.size();
    }
    std::string_view component = path.substr(start, end - start);
    if (component.empty() || component == "." || component == "..") {
      return false;
    }
    start = end + 1;
  }
  return true;
}

bool StartsWith(std::string_view path, std::string_view prefix) {
  return path.substr(0, prefix.size()) == prefix;
}

// Directories shared with other users or processes: a sandbox input there
// would expose, or let others replace, what is not the modem's own.
constexpr std::string_view kSharedDirs[] = {"",         "/",        "/tmp",
                                            "/run",     "/var/run", "/var/tmp",
                                            "/dev/shm", "/dev"};

bool IsSharedDir(std::string_view dir) {
  return std::find(std::begin(kSharedDirs), std::end(kSharedDirs), dir) !=
         std::end(kSharedDirs);
}

std::string Errno(int error) { return std::strerror(error); }

int ThreadCount() {
  std::ifstream status("/proc/self/status");
  std::string line;
  while (std::getline(status, line)) {
    if (StartsWith(line, "Threads:")) {
      return std::atoi(line.c_str() + std::strlen("Threads:"));
    }
  }
  return -1;
}

std::optional<std::string> BuildFilter(const std::vector<SyscallRule>& rules,
                                       scmp_filter_ctx ctx) {
  for (const auto& rule : rules) {
    const int nr = seccomp_syscall_resolve_name(rule.syscall.c_str());
    if (nr < 0) {
      // Unknown to libseccomp, or absent on this architecture.
      if (rule.optional) {
        continue;
      }
      return fmt::format("seccomp: no system call {} on this architecture",
                         rule.syscall);
    }
    const uint32_t action = rule.errno_value
                                ? SCMP_ACT_ERRNO(*rule.errno_value)
                                : SCMP_ACT_ALLOW;
    if (rule.any_of.empty()) {
      if (int rc = seccomp_rule_add(ctx, action, nr, 0); rc < 0) {
        return fmt::format("seccomp: cannot add {}: {}", rule.syscall,
                           Errno(-rc));
      }
      continue;
    }
    for (const auto& alternative : rule.any_of) {
      std::vector<scmp_arg_cmp> cmps;
      for (const auto& condition : alternative) {
        cmps.push_back(SCMP_CMP(condition.arg, SCMP_CMP_MASKED_EQ,
                                condition.mask, condition.value));
      }
      if (int rc = seccomp_rule_add_array(
              ctx, action, nr, static_cast<unsigned int>(cmps.size()),
              cmps.data());
          rc < 0) {
        return fmt::format("seccomp: cannot add a rule for {}: {}",
                           rule.syscall, Errno(-rc));
      }
    }
  }
  return std::nullopt;
}

struct FilterDeleter {
  void operator()(void* ctx) const { seccomp_release(ctx); }
};
using Filter = std::unique_ptr<void, FilterDeleter>;

// The filter, not loaded. Every syscall it does not allow kills the process
// (SCMP_ACT_KILL_PROCESS), and so does a syscall made with another
// architecture's calling convention.
std::optional<std::string> NewFilter(const std::vector<SyscallRule>& rules,
                                     Filter* filter) {
  Filter ctx(seccomp_init(SCMP_ACT_KILL_PROCESS));
  if (!ctx) {
    return "seccomp: cannot create a filter";
  }
  if (int rc = seccomp_attr_set(ctx.get(), SCMP_FLTATR_ACT_BADARCH,
                                SCMP_ACT_KILL_PROCESS);
      rc < 0) {
    return fmt::format("seccomp: cannot set the bad architecture action: {}",
                       Errno(-rc));
  }
  // The process has one thread when the filter is loaded; synchronising
  // makes that a checked requirement rather than an assumption.
  if (int rc = seccomp_attr_set(ctx.get(), SCMP_FLTATR_CTL_TSYNC, 1); rc < 0) {
    return fmt::format("seccomp: cannot request thread synchronisation: {}",
                       Errno(-rc));
  }
  if (auto error = BuildFilter(rules, ctx.get())) {
    return error;
  }
  *filter = std::move(ctx);
  return std::nullopt;
}

// 32-bit arguments (int, unsigned int) are compared on their low 32 bits, as
// the kernel reads them.
constexpr uint64_t kInt = 0xffffffffULL;

ArgCondition Eq32(unsigned int arg, uint64_t value) {
  return {arg, kInt, value & kInt};
}

// Alternatives that each compare one 32-bit argument with one of |values|.
std::vector<Alternative> OneOf32(unsigned int arg,
                                 std::initializer_list<uint64_t> values) {
  std::vector<Alternative> alternatives;
  for (uint64_t value : values) {
    alternatives.push_back({Eq32(arg, value)});
  }
  return alternatives;
}

}  // namespace

std::optional<std::string> ParseMode(const char* value, Mode* mode) {
  if (value == nullptr) {
    *mode = Mode::kEnabled;
    return std::nullopt;
  }
  if (std::string_view(value) == "off") {
    *mode = Mode::kDisabled;
    return std::nullopt;
  }
  return fmt::format(
      "{} must be unset (sandbox enabled) or \"off\" (sandbox disabled), not "
      "\"{}\"",
      kModeVariable, value);
}

std::optional<std::string> ValidateInputs(const Inputs& inputs) {
  struct stat st {};
  if (inputs.config_file.empty() ||
      stat(inputs.config_file.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    return fmt::format("sandbox: the config file is not an existing file: {}",
                       inputs.config_file);
  }

  if (inputs.instance_dir.empty() || inputs.instance_dir[0] != '/' ||
      stat(inputs.instance_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
    return fmt::format(
        "sandbox: the instance directory is not an existing absolute "
        "directory: {}",
        inputs.instance_dir);
  }
  std::error_code ec;
  const fs::path instance_dir = fs::canonical(inputs.instance_dir, ec);
  if (ec || IsSharedDir(instance_dir.string())) {
    return fmt::format(
        "sandbox: the instance directory must be a directory of its own, not "
        "a shared one: {}",
        inputs.instance_dir);
  }

  if (!inputs.mbim_device.empty()) {
    const std::string& device = inputs.mbim_device;
    if (!IsCanonicalAbsolute(device) || StartsWith(device, "/proc/") ||
        StartsWith(device, "/sys/") || stat(device.c_str(), &st) != 0 ||
        !S_ISCHR(st.st_mode)) {
      return fmt::format(
          "MODEM_MBIM_DEVICE must name an existing canonical absolute "
          "character device outside /proc and /sys: {}",
          device);
    }
  }

  if (!inputs.call_audio_state_socket.empty()) {
    const std::string& socket = inputs.call_audio_state_socket;
    const std::string dir = socket.substr(0, socket.rfind('/'));
    if (!IsCanonicalAbsolute(socket) || StartsWith(socket, "/proc/") ||
        StartsWith(socket, "/sys/") || StartsWith(socket, "/dev/") ||
        IsSharedDir(dir)) {
      return fmt::format(
          "MODEM_CALL_AUDIO_STATE_SOCKET must be a canonical absolute path, "
          "not directly in /, /tmp, /run, /var/run, /var/tmp, /dev/shm, "
          "/dev, /proc or /sys: {}",
          socket);
    }
    // Whoever can create entries in the directory can put a listener of
    // their own at the socket's path, which the modem would trust.
    const fs::path resolved = fs::canonical(dir, ec);
    if (ec || resolved.string() != dir || stat(dir.c_str(), &st) != 0 ||
        !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & S_IWOTH) != 0) {
      return fmt::format(
          "MODEM_CALL_AUDIO_STATE_SOCKET must be in an existing directory "
          "whose path has no symbolic link, owned by the modem's user "
          "(uid {}) and not writable by others: {}",
          geteuid(), socket);
    }
  }
  return std::nullopt;
}

uint64_t HandledFsAccess(int abi) {
  if (abi < 1) {
    return 0;
  }
  uint64_t handled = (access::kMakeSym << 1) - 1;  // ABI 1: bits 0 to 12
  if (abi >= 2) {
    handled |= access::kRefer;
  }
  if (abi >= 3) {
    handled |= access::kTruncate;
  }
  if (abi >= 5) {
    handled |= access::kIoctlDev;
  }
  return handled;
}

std::vector<LandlockRule> BuildLandlockRules(const Inputs& inputs) {
  using namespace access;
  std::vector<LandlockRule> rules;
  rules.push_back({inputs.config_file, kReadFile, true});
  // nvram and SIM profile saves create and truncate files; logs are beneath.
  // Nothing lists the directory, and getdents64 is not allowed.
  rules.push_back({inputs.instance_dir,
                   kReadFile | kWriteFile | kMakeReg | kTruncate, true});
  for (const auto& log : inputs.log_files) {
    rules.push_back({log, kWriteFile, false});
  }

  // Each file reached under etc/modem_simulator, allowed at its target: the
  // host artifacts directory may be a tree of links to the package's files.
  std::error_code ec;
  if (!inputs.modem_etc_dir.empty() && fs::is_directory(inputs.modem_etc_dir, ec)) {
    std::vector<std::string> files;
    auto options = fs::directory_options::follow_directory_symlink |
                   fs::directory_options::skip_permission_denied;
    for (fs::recursive_directory_iterator it(inputs.modem_etc_dir, options, ec),
         end;
         !ec && it != end; it.increment(ec)) {
      std::error_code entry_ec;
      if (!it->is_regular_file(entry_ec)) {
        continue;
      }
      const fs::path target = fs::canonical(it->path(), entry_ec);
      if (!entry_ec) {
        files.push_back(target.string());
      }
    }
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());
    for (auto& file : files) {
      rules.push_back({std::move(file), kReadFile, false});
    }
  }

  for (const auto& file : inputs.host_files) {
    rules.push_back({file, kReadFile, false});
  }

  if (!inputs.mbim_device.empty()) {
    rules.push_back(
        {inputs.mbim_device, kReadFile | kWriteFile | kIoctlDev, true});
  }

  // CPU topology, which the C library and GLib read to size their thread
  // pools and allocator arenas: the files only (possible, online), as
  // nothing lists the directory.
  rules.push_back({"/sys/devices/system/cpu", kReadFile, false});
  rules.push_back({"/proc/cpuinfo", kReadFile, false});
  rules.push_back({"/proc/stat", kReadFile, false});
  return rules;
}

std::vector<uint64_t> AllowedIoctls() {
  return {TCGETS, IOCTL_WDM_MAX_COMMAND};
}

bool FdIsJournal(int fd) {
  sockaddr_storage storage{};
  socklen_t length = sizeof(storage);
  if (getpeername(fd, reinterpret_cast<sockaddr*>(&storage), &length) != 0 ||
      storage.ss_family != AF_UNIX) {
    return false;
  }
  const auto* address = reinterpret_cast<const sockaddr_un*>(&storage);
  const std::string_view path(
      address->sun_path,
      strnlen(address->sun_path, sizeof(address->sun_path)));
  return path.starts_with("/run/systemd/journal/") ||
         path.starts_with("/run/systemd/journal.");
}

std::vector<SyscallRule> BuildSyscallPolicy(int pid, bool stderr_is_journal) {
  std::vector<SyscallRule> rules;
  auto allow = [&rules](std::initializer_list<const char*> names) {
    for (const char* name : names) {
      rules.push_back({name, {}, std::nullopt, false});
    }
  };
  // Present on some architectures only (x86_64 has them, arm64 does not).
  auto allow_legacy = [&rules](std::initializer_list<const char*> names) {
    for (const char* name : names) {
      rules.push_back({name, {}, std::nullopt, true});
    }
  };
  auto allow_if = [&rules](const char* name,
                           std::vector<Alternative> any_of,
                           bool optional = false) {
    rules.push_back({name, std::move(any_of), std::nullopt, optional});
  };

  // Files: read, write, stat. Which files is Landlock's part.
  allow({"read", "readv", "pread64", "preadv", "write", "writev", "pwrite64",
         "pwritev", "close", "lseek", "fstat", "newfstatat", "statx",
         "fstatfs", "statfs", "faccessat", "faccessat2", "readlinkat"});
  allow_legacy({"stat", "lstat", "access", "readlink"});
  // An open that truncates must also open for writing: Landlock restricts
  // truncation only from ABI 3, and a read-only open with O_TRUNC truncates.
  auto open_flags = [](unsigned int arg) -> std::vector<Alternative> {
    return {{{arg, O_TRUNC, 0}},
            {{arg, O_ACCMODE, O_WRONLY}},
            {{arg, O_ACCMODE, O_RDWR}}};
  };
  allow_if("openat", open_flags(2));
  allow_if("open", open_flags(1), /*optional=*/true);
  allow_legacy({"creat"});  // opens for writing
  allow_if("fcntl",
           OneOf32(1, {F_GETFD, F_SETFD, F_GETFL, F_SETFL, F_GETLK, F_SETLK,
                       F_SETLKW, F_DUPFD, F_DUPFD_CLOEXEC}));
  {
    std::vector<Alternative> requests;
    for (uint64_t request : AllowedIoctls()) {
      requests.push_back({Eq32(1, request)});
    }
    allow_if("ioctl", std::move(requests));
  }

  // Memory. No new executable mapping once sandboxed.
  allow({"brk", "munmap", "mremap", "madvise"});
  allow_if("mmap", {{{2, PROT_EXEC, 0}}});
  allow_if("mprotect", {{{2, PROT_EXEC, 0}}});

  // Threads, but no new process: clone must share the thread group. glibc
  // falls back to clone when clone3 is not implemented.
  allow_if("clone", {{{0, CLONE_THREAD, CLONE_THREAD}}});
  rules.push_back({"clone3", {}, ENOSYS, false});
  allow({"set_robust_list", "rseq", "set_tid_address", "gettid", "getpid",
         "getppid", "sched_getaffinity", "getcpu", "membarrier", "exit",
         "exit_group"});
  // absl::Mutex yields under contention, at once on a single CPU.
  allow({"sched_yield"});
  {
    std::vector<Alternative> ops;
    for (int op : {FUTEX_WAIT, FUTEX_WAKE, FUTEX_WAIT_BITSET,
                   FUTEX_WAKE_BITSET}) {
      ops.push_back({{1, static_cast<uint32_t>(FUTEX_CMD_MASK),
                     static_cast<uint64_t>(op)}});
    }
    allow_if("futex", std::move(ops));
  }
  allow_if("prctl", OneOf32(0, {PR_SET_NAME, PR_GET_NAME}));
  // GLib 2.74 (Debian 12) reads the scheduling attributes of the thread
  // that starts a pool thread, then sets them in the new thread by its tid,
  // which a filter cannot tell from another process's. When the read fails,
  // GLib starts pool threads from a spawner thread instead, as later GLib
  // always does, and logs only at debug level. sched_setattr stays forbidden.
  rules.push_back({"sched_getattr", {}, EPERM, false});
  // Reading resource limits, not changing them.
  allow_if("prlimit64", {{{2, ~0ULL, 0}}});

  // Signals: handlers, masks, and signals to this process only (abort()).
  allow({"rt_sigaction", "rt_sigreturn", "rt_sigprocmask", "sigaltstack",
         "restart_syscall"});
  allow_if("tgkill", {{Eq32(0, static_cast<uint64_t>(pid))}});

  // Time and sleeping.
  allow({"clock_gettime", "clock_getres", "gettimeofday", "nanosleep",
         "clock_nanosleep"});
  // The C library's time() falls back to the system call when the kernel
  // provides no vDSO (vdso=0); tee_logging calls it on every log line.
  allow_legacy({"time"});

  // Randomness, without blocking on a non-initialised pool.
  allow_if("getrandom", OneOf32(2, {0, GRND_NONBLOCK}));

  // Event loops (GLib, select on the modem channels).
  allow({"eventfd2", "pipe2", "ppoll", "pselect6"});
  allow_legacy({"eventfd", "pipe", "poll", "select"});

  // UNIX sockets only: the monitor socket, the remote-call client, the call
  // audio state socket. The vsock channels are inherited and only accepted.
  allow_if("socket", OneOf32(0, {AF_UNIX}));
  allow({"bind", "listen", "accept", "accept4", "connect", "sendto"});
  // GLib's default log writer, on the first warning, critical or message:
  // getpeername tells whether stderr is the systemd journal, and if it is
  // the message goes there with sendmsg. The answer cannot change once
  // sandboxed (dup2 and dup3 are not allowed), so sendmsg, which can pass
  // descriptors, is allowed only when stderr is the journal now.
  allow({"getpeername"});
  if (stderr_is_journal) {
    allow({"sendmsg"});
  }
  allow_if("setsockopt", {{Eq32(1, SOL_SOCKET), Eq32(2, SO_REUSEADDR)}});
  allow_if("getsockopt", {{Eq32(1, SOL_SOCKET), Eq32(2, SO_ERROR)}});

  allow({"uname"});
  // A relative root_dir in the config makes every instance_dir() call
  // resolve "." (realpath), as it does without the sandbox.
  allow({"getcwd"});
  return rules;
}

std::optional<std::string> CheckSyscallPolicy(
    const std::vector<SyscallRule>& rules) {
  Filter filter;
  return NewFilter(rules, &filter);
}

int LandlockAbi() {
  const int abi = CreateRuleset(nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
  return abi >= 0 ? abi : -errno;
}

std::optional<std::string> Apply(const Inputs& inputs, const Options& options,
                                 std::string* summary) {
  // Landlock and NO_NEW_PRIVS apply to the calling thread and the threads it
  // creates later, never to threads that already run.
  if (int threads = ThreadCount(); threads != 1) {
    return fmt::format(
        "sandbox: the process must have one thread when it is sandboxed, it "
        "has {}",
        threads);
  }

  int abi = LandlockAbi();
  if (abi == -ENOSYS) {
    return "sandbox: the kernel does not support Landlock "
           "(CONFIG_SECURITY_LANDLOCK); the modem needs Linux 5.13 or later "
           "with Landlock built in";
  }
  if (abi == -EOPNOTSUPP) {
    return "sandbox: Landlock is built into the kernel but not enabled; add "
           "landlock to the lsm= kernel parameter";
  }
  if (abi < 0) {
    return fmt::format("sandbox: cannot query the Landlock ABI: {}",
                       Errno(-abi));
  }
  abi = std::min(abi, options.max_landlock_abi);
  if (abi < kMinLandlockAbi) {
    return fmt::format("sandbox: Landlock ABI {} is older than the minimum {}",
                       abi, kMinLandlockAbi);
  }
  if (int api = seccomp_api_get(); api < 3) {
    return fmt::format(
        "sandbox: seccomp cannot kill the process (libseccomp API level {}, "
        "3 needed: Linux 4.14 or later with CONFIG_SECCOMP_FILTER)",
        api);
  }

  // Everything that can fail is prepared before the process is restricted.
  Filter filter;
  const auto syscall_rules = BuildSyscallPolicy(
      getpid(), options.stderr_is_journal.value_or(FdIsJournal(STDERR_FILENO)));
  if (auto error = NewFilter(syscall_rules, &filter)) {
    return "sandbox: " + *error;
  }

  RulesetAttr attr{};
  attr.handled_access_fs = HandledFsAccess(abi);
  size_t attr_size = sizeof(attr.handled_access_fs);
  if (abi >= 4) {
    // No TCP at all: socket() is limited to AF_UNIX as well.
    attr.handled_access_net = kNetBindTcp | kNetConnectTcp;
    attr_size = offsetof(RulesetAttr, scoped);
  }
  if (abi >= 6) {
    // No signal to processes outside the sandbox. Abstract UNIX sockets are
    // not scoped: the monitor socket and remote calls between instances
    // use them.
    attr.scoped = kScopeSignal;
    attr_size = sizeof(attr);
  }
  ScopedFd ruleset(CreateRuleset(&attr, attr_size, 0));
  if (ruleset.get() < 0) {
    return fmt::format("sandbox: cannot create the Landlock ruleset: {}",
                       Errno(errno));
  }
  int added = 0;
  for (const auto& rule : BuildLandlockRules(inputs)) {
    ScopedFd path(open(rule.path.c_str(), O_PATH | O_CLOEXEC));
    if (path.get() < 0) {
      if (rule.required) {
        return fmt::format("sandbox: cannot open {}: {}", rule.path,
                           Errno(errno));
      }
      continue;
    }
    struct stat st {};
    if (fstat(path.get(), &st) != 0) {
      return fmt::format("sandbox: cannot stat {}: {}", rule.path,
                         Errno(errno));
    }
    uint64_t allowed = rule.access & attr.handled_access_fs;
    if (!S_ISDIR(st.st_mode)) {
      allowed &= access::kFileRights;
    }
    if (allowed == 0) {
      continue;
    }
    landlock_path_beneath_attr beneath{};
    beneath.allowed_access = allowed;
    beneath.parent_fd = path.get();
    if (AddPathRule(ruleset.get(), beneath) != 0) {
      return fmt::format("sandbox: cannot add the Landlock rule for {}: {}",
                         rule.path, Errno(errno));
    }
    ++added;
  }

  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    return fmt::format("sandbox: cannot set no_new_privs: {}", Errno(errno));
  }
  if (RestrictSelf(ruleset.get()) != 0) {
    return fmt::format("sandbox: cannot enforce the Landlock ruleset: {}",
                       Errno(errno));
  }
  if (int rc = seccomp_load(filter.get()); rc < 0) {
    return fmt::format("sandbox: cannot load the seccomp filter: {}",
                       Errno(-rc));
  }
  *summary = fmt::format(
      "Modem sandbox enabled: Landlock ABI {} ({} paths), seccomp allow-list "
      "({} rules; any other system call kills the process), no_new_privs",
      abi, added, syscall_rules.size());
  return std::nullopt;
}

}  // namespace cuttlefish::sandbox
