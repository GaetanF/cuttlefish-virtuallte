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

// Test helper for sandbox_apply_test: applies the modem's sandbox to itself,
// then does one thing and reports the outcome.
//
//   sandbox_probe [--no-sandbox] [--abi=N] --config=FILE --instance=DIR
//                 [--etc=DIR] [--mbim=DEV] [--socket=PATH] ACTION [ARG]
//
// Output: one line, "ok" or "errno <name>" (or the sandbox error). Exit
// status: 0 when the action succeeded, 1 when it failed with an errno, 2 on a
// usage or sandbox error. An action that the seccomp filter forbids does not
// return: the process is killed by SIGSYS.

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>

#include "sandbox/modem_sandbox.h"

namespace {

using cuttlefish::sandbox::Inputs;
using cuttlefish::sandbox::Options;

int Report(int rc) {
  if (rc >= 0) {
    std::printf("ok\n");
    return 0;
  }
  std::printf("errno %s\n", strerrorname_np(errno));
  return 1;
}

int Usage() {
  std::fprintf(stderr, "sandbox_probe: bad usage\n");
  return 2;
}

int ConnectUnix(const std::string& path) {
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    return -1;
  }
  const char message[8] = {1, 0, 0, 0, 0, 0, 0, 0};
  return static_cast<int>(send(fd, message, sizeof(message), MSG_NOSIGNAL));
}

// The remote-call client, as ModemService::ConnectToRemoteCvd reaches
// another modem (Fd::SocketLocalClient and Fd::ConnectWithTimeout): an
// abstract name of strlen(name) bytes, a non-blocking connect, then select
// and SO_ERROR, which the modem takes when the connect does not complete at
// once and which are run here whatever the connect returned.
int RemoteClient(const std::string& name) {
  int fd = socket(PF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path + 1, name.data(), name.size());
  const socklen_t length =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
    return -1;
  }
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), length) != 0 &&
      errno != EAGAIN && errno != EINPROGRESS) {
    return -1;
  }
  fd_set writable;
  FD_ZERO(&writable);
  FD_SET(fd, &writable);
  timeval timeout = {5, 0};
  if (select(fd + 1, nullptr, &writable, nullptr, &timeout) != 1) {
    return -1;
  }
  int error = 0;
  socklen_t error_length = sizeof(error);
  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_length) != 0 ||
      error != 0 || fcntl(fd, F_SETFL, flags) == -1) {
    errno = error ? error : errno;
    return -1;
  }
  const std::string command = "REM0AT+REMOTECALL=4,0,0,\"6526\",129\r";
  return static_cast<int>(write(fd, command.data(), command.size()));
}

// The other modem's side: its monitor socket (Fd::SocketLocalServer binds
// the abstract name padded to the whole sun_path), then a remote client
// accepted, read and answered, as ChannelMonitor does.
int RemotePeer(const std::string& name) {
  int server = socket(PF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (server < 0) {
    return -1;
  }
  int on = 1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path + 1, name.data(), name.size());
  if (setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0 ||
      bind(server, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      listen(server, 4) != 0) {
    return -1;
  }
  std::printf("listening\n");
  std::fflush(stdout);
  int client = accept(server, nullptr, nullptr);
  if (client < 0) {
    return -1;
  }
  char buffer[64];
  if (read(client, buffer, sizeof(buffer)) <= 0) {
    return -1;
  }
  return static_cast<int>(write(client, "OK\r", 3));
}

// A GObject-style precondition, failing: logs a critical and returns.
int CheckedHalf(int value) {
  g_return_val_if_fail(value % 2 == 0, -1);
  return value / 2;
}

}  // namespace

int main(int argc, char** argv) {
  Inputs inputs;
  Options options;
  bool sandboxed = true;
  int i = 1;
  for (; i < argc && std::string_view(argv[i]).starts_with("--"); ++i) {
    std::string_view arg = argv[i];
    auto value = [&arg](std::string_view prefix) {
      return std::string(arg.substr(prefix.size()));
    };
    if (arg == "--no-sandbox") {
      sandboxed = false;
    } else if (arg == "--journal=yes" || arg == "--journal=no") {
      options.stderr_is_journal = arg == "--journal=yes";
    } else if (arg.starts_with("--abi=")) {
      options.max_landlock_abi = std::atoi(value("--abi=").c_str());
    } else if (arg.starts_with("--config=")) {
      inputs.config_file = value("--config=");
    } else if (arg.starts_with("--instance=")) {
      inputs.instance_dir = value("--instance=");
    } else if (arg.starts_with("--etc=")) {
      inputs.modem_etc_dir = value("--etc=");
    } else if (arg.starts_with("--mbim=")) {
      inputs.mbim_device = value("--mbim=");
    } else if (arg.starts_with("--socket=")) {
      inputs.call_audio_state_socket = value("--socket=");
    } else {
      return Usage();
    }
  }
  if (i >= argc) {
    return Usage();
  }
  const std::string action = argv[i];
  const std::string target = i + 1 < argc ? argv[i + 1] : "";

  if (action == "apply-after-thread") {
    // A thread that outlives the call: the sandbox must refuse.
    std::thread([] { pause(); }).detach();
  }
  if (sandboxed) {
    if (auto error = cuttlefish::sandbox::ValidateInputs(inputs)) {
      std::printf("%s\n", error->c_str());
      return 2;
    }
    std::string summary;
    if (auto error = cuttlefish::sandbox::Apply(inputs, options, &summary)) {
      std::printf("%s\n", error->c_str());
      return 2;
    }
  }

  if (action == "none" || action == "apply-after-thread") {
    std::printf("ok\n");
    return 0;
  }
  if (action == "write") {
    return Report(open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                       0600));
  }
  if (action == "read") {
    return Report(open(target.c_str(), O_RDONLY | O_CLOEXEC));
  }
  if (action == "mkdir") {
    return Report(mkdir(target.c_str(), 0700));
  }
  if (action == "unlink") {
    return Report(unlink(target.c_str()));
  }
  if (action == "open-device") {
    // As libmbim opens the MBIM node, then the terminal ioctl the modem may
    // issue on it.
    int fd = open(target.c_str(), O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) {
      return Report(-1);
    }
    termios term{};
    if (ioctl(fd, TCGETS, &term) != 0 && errno != ENOTTY) {
      return Report(-1);
    }
    return Report(static_cast<int>(write(fd, "x", 1)));
  }
  if (action == "connect") {
    return Report(ConnectUnix(target));
  }
  // Forbidden system calls: each one kills the process.
  if (action == "socket-inet") {
    return Report(socket(AF_INET, SOCK_STREAM, 0));
  }
  if (action == "ptrace") {
    return Report(static_cast<int>(syscall(SYS_ptrace, 0, 0, 0, 0)));
  }
  if (action == "fork") {
    return Report(static_cast<int>(fork()));
  }
  if (action == "execve") {
    char* const args[] = {const_cast<char*>("/bin/true"), nullptr};
    return Report(execve("/bin/true", args, nullptr));
  }
  if (action == "read-only-truncate") {
    return Report(open(target.c_str(), O_RDONLY | O_TRUNC | O_CLOEXEC));
  }
  if (action == "exec-mapping") {
    void* p = mmap(nullptr, 4096, PROT_READ | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return Report(p == MAP_FAILED ? -1 : 0);
  }
  if (action == "kill-parent") {
    return Report(kill(getppid(), SIGCONT));
  }
  if (action == "abort") {
    std::abort();
  }
  if (action == "glib-log") {
    // Through GLib's default log writer, as libmbim and GObject log.
    g_message("sandbox probe message");
    g_warning("sandbox probe warning");
    return Report(CheckedHalf(3) == -1 ? 0 : -1);
  }
  if (action == "remote-client") {
    return Report(RemoteClient(target));
  }
  if (action == "remote-peer") {
    return Report(RemotePeer(target));
  }
  if (action == "sendmsg") {
    // A datagram to the socket at |target|, as GLib's journal writer sends.
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, target.c_str(), sizeof(addr.sun_path) - 1);
    char text[] = "MESSAGE=sandbox probe\n";
    iovec iov{text, sizeof(text) - 1};
    msghdr message{};
    message.msg_name = &addr;
    message.msg_namelen = sizeof(addr);
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    return Report(fd < 0 ? -1
                         : static_cast<int>(sendmsg(fd, &message, MSG_NOSIGNAL)));
  }
  if (action == "getcwd") {
    // As realpath(".") of a relative root_dir.
    char resolved[PATH_MAX];
    return Report(realpath(".", resolved) ? 0 : -1);
  }
  if (action == "sched-yield") {
    return Report(sched_yield());
  }
  return Usage();
}
