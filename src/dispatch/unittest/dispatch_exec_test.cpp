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

// The dispatcher binaries (their test builds), started as run_cvd starts
// them: as <farm>/bin/<name>, with inherited descriptors. A fake farm, fake
// official binaries and fake binaries of ours (fake_program: they dump what
// they were started with), a fake /etc, /run, /dev and /proc, all under a
// temporary directory.

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <algorithm>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "dispatch/activation.h"
#include "dispatch/host.h"
#include "dispatch/locks.h"
#include "dispatch/sha256.h"
#include "dispatch/sync.h"
#include "dispatch/unittest/test_util.h"

namespace cuttlefish::dispatch {
namespace {

using testing::ConfigJson;
using testing::MakeDir;
using testing::ReadFile;
using testing::Symlink;
using testing::TempDir;
using testing::WriteFile;

// What fake_program reported.
struct Dump {
  std::string exe;
  std::vector<std::string> argv;
  std::vector<std::string> env;
  std::map<int, std::pair<std::string, std::string>> fds;  // target, flag
};

std::string Unescape(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      const char c = s[++i];
      out += c == 'n' ? '\n' : c == 't' ? '\t' : c;
    } else {
      out += s[i];
    }
  }
  return out;
}

std::optional<Dump> ReadDump(const std::string& path) {
  if (!std::filesystem::exists(path)) {
    return std::nullopt;
  }
  Dump dump;
  std::istringstream in(ReadFile(path));
  std::string line;
  while (std::getline(in, line)) {
    const size_t tab = line.find('\t');
    const std::string kind = line.substr(0, tab);
    const std::string rest = line.substr(tab + 1);
    if (kind == "exe") {
      dump.exe = rest;
    } else if (kind == "argv") {
      dump.argv.push_back(Unescape(rest));
    } else if (kind == "env") {
      dump.env.push_back(Unescape(rest));
    } else if (kind == "fd") {
      const size_t t1 = rest.find('\t');
      const size_t t2 = rest.rfind('\t');
      dump.fds[std::stoi(rest.substr(0, t1))] = {
          rest.substr(t1 + 1, t2 - t1 - 1), rest.substr(t2 + 1)};
    }
  }
  return dump;
}

// Replaces the value of `name` in `env`.
void Set(std::vector<std::string>& env, const std::string& name,
         const std::string& value) {
  for (std::string& e : env) {
    if (e.rfind(name + "=", 0) == 0) {
      e = name + "=" + value;
      return;
    }
  }
  env.push_back(name + "=" + value);
}

struct Child {
  pid_t pid = -1;
  int stdin_fd = -1;   // write end of the child's stdin, when kept open
  int stderr_fd = -1;  // read end of the child's stderr
};

struct Result {
  int status = -1;  // exit status, or -1
  std::string stderr_text;
};

class DispatchExecTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = dir_.path();
    // The official host tools and ours: copies of fake_program, so that
    // /proc/self/exe tells them apart.
    for (const char* name :
         {"modem_simulator", "webRTC", "run_cvd", "assemble_cvd"}) {
      Copy(CFVL_FAKE_PROGRAM, Official() + "/bin/" + name);
    }
    Copy(CFVL_FAKE_PROGRAM, Prefix() + "/bin/modem_simulator");
    Copy(CFVL_FAKE_PROGRAM, Prefix() + "/bin/webRTC");
    WriteFile(Prefix() + "/compat/manifest.json",
              ReadFile(CFVL_COMPAT_MANIFEST));

    // The installed dispatchers, and the farm's entries leading to them.
    Symlink(CFVL_TEST_DISPATCH_MODEM, Prefix() + "/dispatch/modem_simulator");
    Symlink(CFVL_TEST_DISPATCH_WEBRTC, Prefix() + "/dispatch/webRTC");
    Symlink(CFVL_TEST_DISPATCH_MODEM, Farm() + "/bin/modem_simulator");
    Symlink(CFVL_TEST_DISPATCH_WEBRTC, Farm() + "/bin/webRTC");
    testing::WriteFarmMetadata(Farm(), Official());

    MakeDir(Etc(), 0755);
    MakeDir(root_ + "/run", 0755);
    MakeDir(Run(), 01770);
    MakeDir(Run() + "/locks", 0755);
    Symlink("/dev/null", Dev() + "/cuttlefish-virtuallte/SER1");
    Symlink("/dev/null", Dev() + "/cuttlefish-virtuallte/SER1-alias");
    Symlink("/dev/zero", Dev() + "/cuttlefish-virtuallte/SER2");
    WriteFile(root_ + "/proc/asound/card2/id", "Modem\n");
    Symlink("card2", root_ + "/proc/asound/Modem");
    WriteFile(root_ + "/proc/asound/card3/id", "Other\n");
    WriteFile(root_ + "/proc/asound/card4/id", "Onboard\n");
    Symlink("card4", root_ + "/proc/asound/Onboard");
    // sysfs: SER1 (/dev/null) and card 2 on one USB device, SER2
    // (/dev/zero) and card 3 on another, card 4 on PCI.
    WriteFile(Sys() + "/devices/usb1/1-1/busnum", "1\n");
    MakeDir(Sys() + "/devices/usb1/1-1/1-1:1.0", 0755);
    MakeDir(Sys() + "/devices/usb1/1-1/1-1:1.2", 0755);
    WriteFile(Sys() + "/devices/usb1/1-2/busnum", "1\n");
    MakeDir(Sys() + "/devices/usb1/1-2/1-2:1.0", 0755);
    MakeDir(Sys() + "/devices/usb1/1-2/1-2:1.2", 0755);
    MakeDir(Sys() + "/devices/pci0/0000:00:1f.3", 0755);
    Symlink(Sys() + "/devices/usb1/1-1/1-1:1.0",
            Sys() + "/class/usbmisc/null/device");
    Symlink(Sys() + "/devices/usb1/1-2/1-2:1.0",
            Sys() + "/class/usbmisc/zero/device");
    Symlink(Sys() + "/devices/usb1/1-1/1-1:1.2",
            Sys() + "/class/sound/card2/device");
    Symlink(Sys() + "/devices/usb1/1-2/1-2:1.2",
            Sys() + "/class/sound/card3/device");
    Symlink(Sys() + "/devices/pci0/0000:00:1f.3",
            Sys() + "/class/sound/card4/device");
    MakeDir(root_ + "/virtuallte", 0755);

    for (int n : {1, 2}) {
      WriteFile(Config(n), ConfigJson(n));
    }
  }

  std::string Official() { return root_ + "/official"; }
  std::string Prefix() { return root_ + "/prefix"; }
  std::string Farm() { return root_ + "/farm"; }
  std::string Etc() { return root_ + "/etc"; }
  std::string Run() { return root_ + "/run/cuttlefish-virtuallte"; }
  std::string Dev() { return root_ + "/dev"; }
  std::string Sys() { return root_ + "/sys"; }
  std::string Config(int n) {
    return root_ + "/home/cuttlefish_config_" + std::to_string(n) + ".json";
  }
  std::string DumpPath(const std::string& tag) {
    return root_ + "/dump-" + tag;
  }
  std::string StateSocket(int n) {
    return Run() + "/instance-" + std::to_string(n) + "/call-state.sock";
  }

  static void Copy(const std::string& from, const std::string& to) {
    std::filesystem::create_directories(
        std::filesystem::path(to).parent_path());
    std::filesystem::copy_file(from, to);
    chmod(to.c_str(), 0755);
  }

  // What the dispatchers' test seams give them (Env).
  Host SeamHost() {
    Host host = ReleaseHost();
    host.etc_dir = Etc();
    host.run_dir = Run();
    host.prefix = Prefix();
    host.dev_dir = Dev();
    host.proc_dir = root_ + "/proc";
    host.etc_owner = geteuid();
    host.run_owner = geteuid();
    host.root_gid = getegid();
    host.group_id = []() -> std::optional<gid_t> { return getegid(); };
    host.user_info = [](const std::string& name) {
      UserInfo info;
      info.exists = info.in_group = name == "tester";
      return info;
    };
    return host;
  }

  // cuttlefish-virtuallte-sync, as root runs it after changing activations.
  SyncResult Sync() { return SyncLocks(SeamHost()); }

  // Writes the activation file without syncing.
  void WriteActivation(int n, const std::string& text) {
    WriteFile(Etc() + "/instance-" + std::to_string(n) + ".conf", text);
  }

  // Writes the activation file and syncs, as the management CLI does.
  void Activate(int n, const std::string& text) {
    WriteActivation(n, text);
    Sync();
  }

  std::string MbimLock(const char* name = "SER1") {
    return "mbim-cuttlefish-virtuallte_2f" + std::string(name);
  }

  std::string Mbim(const char* name = "SER1") {
    return "mbim_device=" + Dev() + "/cuttlefish-virtuallte/" + name + "\n";
  }

  std::string SocketActivation() {
    return "user=tester\n" + Mbim() + "audio_socket=" + root_ +
           "/virtuallte/audio.sock\nallow_unqualified_host=true\n";
  }
  std::string DeviceActivation(const std::string& card = "Modem") {
    return "user=tester\n" + Mbim() + "audio_device=hw:" + card +
           ",0\nallow_unqualified_host=true\n";
  }

  // The environment run_cvd would give, plus the test seams.
  std::vector<std::string> Env(int n, const std::string& tag) {
    return {
        "PATH=/usr/bin:/bin",
        "HOME=" + root_ + "/home",
        "CUTTLEFISH_INSTANCE=" + std::to_string(n),
        "CUTTLEFISH_CONFIG_FILE=" + Config(n),
        "ANDROID_HOST_OUT=" + Farm(),
        "CFVL_TEST_ETC_DIR=" + Etc(),
        "CFVL_TEST_RUN_DIR=" + Run(),
        "CFVL_TEST_PREFIX=" + Prefix(),
        "CFVL_TEST_DEV_DIR=" + Dev(),
        "CFVL_TEST_PROC_DIR=" + root_ + "/proc",
        "CFVL_TEST_SYS_DIR=" + Sys(),
        "CFVL_TEST_ETC_OWNER=" + std::to_string(geteuid()),
        "CFVL_TEST_RUN_OWNER=" + std::to_string(geteuid()),
        "CFVL_TEST_ROOT_GID=" + std::to_string(getegid()),
        "CFVL_TEST_GROUP_GID=" + std::to_string(getegid()),
        "CFVL_TEST_USER_NAME=tester",
        "CFVL_TEST_ERROR_DELAY_MS=0",
        "CFVL_TEST_BASE_VERSION=1.57.15",
        "CFVL_DUMP_FILE=" + DumpPath(tag),
    };
  }

  std::vector<std::string> ModemArgv() {
    return {Farm() + "/bin/modem_simulator", "-sim_type=1", "-server_fds=7"};
  }
  std::vector<std::string> WebRtcArgv() {
    return {Farm() + "/bin/webRTC",
            "--multitouch=true",
            "-touch_fds=7",
            "-rotary_fd=7",
            "-keyboard_fd=7",
            "-frame_server_fd=7",
            "--audio_server_fd=7",
            "--confui_in_fd=7",
            "--confui_out_fd=7",
            "-switches_fd=7",
            "--command_fd=9",
            "-kernel_log_events_fd=9",
            "-client_dir=" + Farm() + "/usr/share/webrtc/assets",
            "-sensors_fd=9"};
  }

  // Starts argv[0] with `env`, descriptors 7 and 9 inherited (pipes), and a
  // stdin that stays open (keep_running) or is at EOF.
  Child Start(const std::vector<std::string>& argv,
              const std::vector<std::string>& env, bool keep_running = false) {
    int in[2];
    int err[2];
    int extra7[2];
    int extra9[2];
    EXPECT_EQ(pipe2(in, O_CLOEXEC), 0);
    EXPECT_EQ(pipe2(err, O_CLOEXEC), 0);
    EXPECT_EQ(pipe2(extra7, O_CLOEXEC), 0);
    EXPECT_EQ(pipe2(extra9, O_CLOEXEC), 0);
    std::vector<char*> args;
    std::vector<std::string> argv_copy = argv;
    for (auto& a : argv_copy) {
      args.push_back(a.data());
    }
    args.push_back(nullptr);
    std::vector<std::string> env_copy = env;
    std::vector<char*> envp;
    for (auto& e : env_copy) {
      envp.push_back(e.data());
    }
    envp.push_back(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
      dup2(in[0], 0);
      dup2(err[1], 2);
      dup2(extra7[0], 7);
      dup2(extra9[1], 9);
      // dup2 onto itself keeps close-on-exec: clear it explicitly.
      fcntl(7, F_SETFD, 0);
      fcntl(9, F_SETFD, 0);
      // Exactly 0, 1, 2, 7 and 9: not what the test runner leaves open.
      for (int fd = 3; fd < 1024; ++fd) {
        if (fd != 7 && fd != 9) {
          close(fd);
        }
      }
      execve(args[0], args.data(), envp.data());
      _exit(127);
    }
    close(in[0]);
    close(err[1]);
    close(extra7[0]);
    close(extra7[1]);
    close(extra9[0]);
    close(extra9[1]);
    Child child;
    child.pid = pid;
    child.stderr_fd = err[0];
    if (keep_running) {
      child.stdin_fd = in[1];
    } else {
      close(in[1]);
    }
    return child;
  }

  static Result Wait(Child& child) {
    if (child.stdin_fd >= 0) {
      close(child.stdin_fd);
      child.stdin_fd = -1;
    }
    Result result;
    char buf[4096];
    ssize_t n;
    while ((n = read(child.stderr_fd, buf, sizeof(buf))) > 0) {
      result.stderr_text.append(buf, n);
    }
    close(child.stderr_fd);
    int status = 0;
    waitpid(child.pid, &status, 0);
    result.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return result;
  }

  Result Run(const std::vector<std::string>& argv,
             const std::vector<std::string>& env) {
    Child child = Start(argv, env);
    return Wait(child);
  }

  // Waits until the program the dispatcher executed has written its dump.
  std::optional<Dump> AwaitDump(const std::string& tag) {
    for (int i = 0; i < 500; ++i) {
      if (auto dump = ReadDump(DumpPath(tag))) {
        return dump;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return std::nullopt;
  }

  // Whether another open file description can lock the lock file now.
  bool LockIsFree(const std::string& name) {
    const int fd = open((Run() + "/locks/" + name).c_str(),
                        O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      ADD_FAILURE() << "no lock file " << name;
      return false;
    }
    const bool free = flock(fd, LOCK_EX | LOCK_NB) == 0;
    close(fd);
    return free;
  }

  void ExpectError(const Result& r, std::initializer_list<std::string> words,
                   const std::string& tag) {
    EXPECT_EQ(r.status, 1) << r.stderr_text;
    EXPECT_EQ(r.stderr_text.find("cuttlefish-virtuallte "), 0u)
        << r.stderr_text;
    EXPECT_NE(r.stderr_text.find("dispatcher: ERROR: "), std::string::npos)
        << r.stderr_text;
    for (const std::string& word : words) {
      EXPECT_NE(r.stderr_text.find(word), std::string::npos)
          << "\"" << word << "\" not in: " << r.stderr_text;
    }
    EXPECT_FALSE(ReadDump(DumpPath(tag))) << "a program was executed";
  }

  // The environment, without `removed` variables, plus `added`.
  static std::vector<std::string> Expected(
      std::vector<std::string> env, std::initializer_list<const char*> removed,
      std::initializer_list<std::string> added) {
    std::vector<std::string> out;
    for (const std::string& e : env) {
      bool keep = true;
      for (const char* name : removed) {
        keep = keep && e.rfind(std::string(name) + "=", 0) != 0;
      }
      if (keep) {
        out.push_back(e);
      }
    }
    out.insert(out.end(), added.begin(), added.end());
    return out;
  }

  // The activated environment: the MODEM_* run_cvd's caller may have left
  // are dropped.
  std::vector<std::string> Inherited(int n, const std::string& tag) {
    std::vector<std::string> env = Env(n, tag);
    env.push_back("MODEM_MBIM_DEVICE=/dev/inherited");
    env.push_back("MODEM_AUDIO_DEVICE=hw:9,9");
    env.push_back("MODEM_AUDIO_SOCKET=/inherited.sock");
    env.push_back("MODEM_CALL_AUDIO_STATE_SOCKET=/inherited/state.sock");
    env.push_back("CFVL_MODEM_SANDBOX=inherited");
    return env;
  }

  static constexpr std::initializer_list<const char*> kScrubbed = {
      "MODEM_MBIM_DEVICE", "MODEM_AUDIO_DEVICE", "MODEM_AUDIO_SOCKET",
      "MODEM_CALL_AUDIO_STATE_SOCKET", "CFVL_MODEM_SANDBOX"};

  std::string InUse() { return Farm() + "/.cfvl/inuse"; }

  // Whether another open file description can lock the farm's in-use file
  // exclusively now, as the farm's gc does.
  bool FarmIsFree() {
    const int fd = open(InUse().c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      ADD_FAILURE() << "no in-use file";
      return false;
    }
    const bool free = flock(fd, LOCK_EX | LOCK_NB) == 0;
    close(fd);
    return free;
  }

  // The descriptors but the farm's in-use file, which must be there exactly
  // once, inherited.
  static std::set<int> FdsButInUse(const Dump& dump,
                                   const std::string& in_use) {
    std::set<int> fds;
    int in_use_count = 0;
    for (const auto& [fd, entry] : dump.fds) {
      EXPECT_EQ(entry.second, "inherit") << fd << " " << entry.first;
      if (entry.first == in_use) {
        ++in_use_count;
      } else {
        fds.insert(fd);
      }
    }
    EXPECT_EQ(in_use_count, 1) << "the farm's in-use file";
    return fds;
  }

  // Descriptors 0, 1, 2, 7 and 9 as started, plus the farm's in-use file and
  // the locks.
  void ExpectFds(const Dump& dump, std::set<std::string> locks) {
    std::set<std::string> found_locks;
    for (int fd : FdsButInUse(dump, InUse())) {
      const auto& entry = dump.fds.at(fd);
      if (fd <= 2 || fd == 7 || fd == 9) {
        continue;
      }
      const std::string prefix = Run() + "/locks/";
      EXPECT_EQ(entry.first.rfind(prefix, 0), 0u)
          << "unexpected descriptor " << fd << " -> " << entry.first;
      found_locks.insert(entry.first.substr(prefix.size()));
    }
    for (int fd : {0, 1, 2, 7, 9}) {
      EXPECT_EQ(dump.fds.count(fd), 1u) << fd;
    }
    EXPECT_EQ(found_locks, locks);
  }

  std::string QualifiedManifest() {
    std::string manifest = ReadFile(CFVL_COMPAT_MANIFEST);
    std::string entry = R"({"arch": ")" + std::string(Arch()) +
                        R"(", "cuttlefish_base": "1.57.15", "sha256": {)";
    bool first = true;
    for (const char* name :
         {"assemble_cvd", "modem_simulator", "run_cvd", "webRTC"}) {
      entry += std::string(first ? "" : ", ") + "\"" + name + "\": \"" +
               *Sha256File(Official() + "/bin/" + name) + "\"";
      first = false;
    }
    entry += "}}";
    const std::string empty = "\"qualified_hosts\": []";
    manifest.replace(manifest.find(empty), empty.size(),
                     "\"qualified_hosts\": [" + entry + "]");
    return manifest;
  }

  static const char* Arch() {
#if defined(__x86_64__)
    return "amd64";
#else
    return "arm64";
#endif
  }

  TempDir dir_;
  std::string root_;
};

// ------------------------------------------------------------ Native

TEST_F(DispatchExecTest, NativeModemIsTheOfficialBinaryUnchanged) {
  // Arguments no check would accept, and MODEM_* variables: a native
  // instance gets them as they are.
  std::vector<std::string> argv = ModemArgv();
  argv.push_back("-unknown_flag=x\ny");
  argv.push_back("positional");
  argv.push_back("");
  std::vector<std::string> env = Inherited(1, "native");
  env.push_back("WEIRD=a\tb\nc");
  Result r = Run(argv, env);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  EXPECT_EQ(r.stderr_text, "");
  auto dump = ReadDump(DumpPath("native"));
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Official() + "/bin/modem_simulator");
  EXPECT_EQ(dump->argv, argv);
  EXPECT_EQ(dump->env, env);
  // As started, plus the farm's in-use file (docs/farm.md, "In use").
  EXPECT_EQ(FdsButInUse(*dump, InUse()), (std::set<int>{0, 1, 2, 7, 9}));
  EXPECT_FALSE(std::filesystem::exists(Run() + "/instance-1"));
  EXPECT_TRUE(std::filesystem::is_empty(Run() + "/locks"));
}

TEST_F(DispatchExecTest, NativeWebRtcIsTheOfficialBinaryUnchanged) {
  Activate(2, SocketActivation());  // another instance's activation
  std::vector<std::string> argv = WebRtcArgv();
  std::vector<std::string> env = Env(1, "native-webrtc");
  Result r = Run(argv, env);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  EXPECT_EQ(r.stderr_text, "");
  auto dump = ReadDump(DumpPath("native-webrtc"));
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Official() + "/bin/webRTC");
  EXPECT_EQ(dump->argv, argv);
  EXPECT_EQ(dump->env, env);
  EXPECT_EQ(FdsButInUse(*dump, InUse()), (std::set<int>{0, 1, 2, 7, 9}));
}

TEST_F(DispatchExecTest, NativeNeedsTheFarmJson) {
  std::filesystem::remove(Farm() + "/.cfvl/farm.json");
  ExpectError(Run(ModemArgv(), Env(1, "t")), {"farm.json"}, "t");
}

TEST_F(DispatchExecTest, NativeNeedsTheOfficialBinary) {
  std::filesystem::remove(Official() + "/bin/webRTC");
  ExpectError(Run(WebRtcArgv(), Env(1, "t")), {"the official webRTC"}, "t");
}

TEST_F(DispatchExecTest, UnparsableInstanceNumberIsAnError) {
  std::vector<std::string> env = Env(1, "t");
  Set(env, "CUTTLEFISH_INSTANCE", "abc");
  ExpectError(Run(ModemArgv(), env), {"CUTTLEFISH_INSTANCE=\"abc\""}, "t");
}

TEST_F(DispatchExecTest, InstanceFromCvdPrefixedValue) {
  Activate(2, SocketActivation());
  std::vector<std::string> env = Env(2, "cvd");
  Set(env, "CUTTLEFISH_INSTANCE", "cvd-2");
  Result r = Run(ModemArgv(), env);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  auto dump = ReadDump(DumpPath("cvd"));
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Prefix() + "/bin/modem_simulator");
}

// ------------------------------------------------------------ Activated

TEST_F(DispatchExecTest, ModemWithAudioSocket) {
  Activate(1, SocketActivation());
  const std::vector<std::string> env = Inherited(1, "m");
  Result r = Run(ModemArgv(), env);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  auto dump = ReadDump(DumpPath("m"));
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Prefix() + "/bin/modem_simulator");
  EXPECT_EQ(dump->argv, ModemArgv());
  EXPECT_EQ(dump->env,
            Expected(env, kScrubbed, {"MODEM_MBIM_DEVICE=/dev/null"}));
  ExpectFds(*dump, {"instance-1.modem", MbimLock()});
  struct stat st {};
  ASSERT_EQ(lstat((Run() + "/instance-1").c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 07777, 0700u);
}

TEST_F(DispatchExecTest, ModemWithAudioDeviceAndNoSandbox) {
  Activate(1, DeviceActivation() + "sandbox=off\n");
  const std::vector<std::string> env = Inherited(1, "m");
  Result r = Run(ModemArgv(), env);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  auto dump = ReadDump(DumpPath("m"));
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Prefix() + "/bin/modem_simulator");
  EXPECT_EQ(dump->env,
            Expected(env, kScrubbed,
                     {"MODEM_MBIM_DEVICE=/dev/null",
                      "MODEM_CALL_AUDIO_STATE_SOCKET=" + StateSocket(1),
                      "CFVL_MODEM_SANDBOX=off"}));
  ExpectFds(*dump, {"instance-1.modem", MbimLock()});
}

TEST_F(DispatchExecTest, WebRtcWithAudioSocket) {
  Activate(1, SocketActivation());
  const std::vector<std::string> env = Inherited(1, "w");
  Result r = Run(WebRtcArgv(), env);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  auto dump = ReadDump(DumpPath("w"));
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Prefix() + "/bin/webRTC");
  EXPECT_EQ(dump->argv, WebRtcArgv());
  const std::string socket = root_ + "/virtuallte/audio.sock";
  EXPECT_EQ(dump->env,
            Expected(env, kScrubbed, {"MODEM_AUDIO_SOCKET=" + socket}));
  ExpectFds(*dump, {"instance-1.webrtc", "audio-socket-" + LockKey(socket)});
}

TEST_F(DispatchExecTest, WebRtcWithAudioDevice) {
  Activate(1, DeviceActivation());
  const std::vector<std::string> env = Inherited(1, "w");
  Result r = Run(WebRtcArgv(), env);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  auto dump = ReadDump(DumpPath("w"));
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Prefix() + "/bin/webRTC");
  EXPECT_EQ(dump->env,
            Expected(env, kScrubbed,
                     {"MODEM_AUDIO_DEVICE=hw:Modem,0",
                      "MODEM_CALL_AUDIO_STATE_SOCKET=" + StateSocket(1)}));
  ExpectFds(*dump, {"instance-1.webrtc", "audio-alsa-Modem"});
}

TEST_F(DispatchExecTest, UnqualifiedHostWarnsOnceWhenAllowed) {
  Activate(1, SocketActivation());
  Result r = Run(ModemArgv(), Env(1, "m"));
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  EXPECT_EQ(r.stderr_text.find("cuttlefish-virtuallte modem_simulator "
                               "dispatcher: WARNING: "),
            0u)
      << r.stderr_text;
  EXPECT_EQ(std::count(r.stderr_text.begin(), r.stderr_text.end(), '\n'), 1)
      << r.stderr_text;
  EXPECT_NE(r.stderr_text.find("run_cvd=" +
                               *Sha256File(Official() + "/bin/run_cvd")),
            std::string::npos)
      << r.stderr_text;
  EXPECT_NE(r.stderr_text.find("allow_unqualified_host=true"),
            std::string::npos);
}

TEST_F(DispatchExecTest, UnqualifiedHostIsAnErrorByDefault) {
  Activate(1, "user=tester\n" + Mbim() + "audio_device=hw:2\n");
  ExpectError(Run(ModemArgv(), Env(1, "m")),
              {"not a qualified host build",
               "webRTC=" + *Sha256File(Official() + "/bin/webRTC"),
               "allow_unqualified_host=true"},
              "m");
}

TEST_F(DispatchExecTest, QualifiedHostRunsWithoutWarning) {
  WriteFile(Prefix() + "/compat/manifest.json", QualifiedManifest());
  Activate(1, "user=tester\n" + Mbim() + "audio_device=hw:2\n");
  Result r = Run(ModemArgv(), Env(1, "m"));
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  EXPECT_EQ(r.stderr_text, "");
  ASSERT_TRUE(ReadDump(DumpPath("m")));
}

TEST_F(DispatchExecTest, ChangedOfficialBinaryIsNoLongerQualified) {
  WriteFile(Prefix() + "/compat/manifest.json", QualifiedManifest());
  std::ofstream(Official() + "/bin/assemble_cvd", std::ios::app) << "x";
  Activate(1, "user=tester\n" + Mbim() + "audio_device=hw:2\n");
  ExpectError(Run(WebRtcArgv(), Env(1, "w")), {"not a qualified host build"},
              "w");
}

// ------------------------------------------------- The Cuttlefish line

// Env() with the installed cuttlefish-base version `version`, or with no
// readable version when `version` is empty.
std::vector<std::string> WithBase(std::vector<std::string> env,
                                  const std::string& version) {
  for (std::string& e : env) {
    if (e.rfind("CFVL_TEST_BASE_VERSION=", 0) == 0) {
      e = version.empty()
              ? "CFVL_TEST_BASE_VERSION_ERROR=dpkg-query: no such package"
              : "CFVL_TEST_BASE_VERSION=" + version;
    }
  }
  return env;
}

TEST_F(DispatchExecTest, AnotherLineIsRefusedEvenWithTheOverride) {
  // SocketActivation() sets allow_unqualified_host=true.
  Activate(1, SocketActivation());
  for (const std::string& version :
       {std::string("1.59~git202612032038.b9bcd432"), std::string("1.58~"),
        std::string("1.57.14"), std::string("1.57~git202611170015.de4c8b97"),
        std::string("1:1.57.15")}) {
    for (bool modem : {true, false}) {
      const std::string tag = modem ? "m" : "w";
      ExpectError(Run(modem ? ModemArgv() : WebRtcArgv(),
                      WithBase(Env(1, tag), version)),
                  {"cuttlefish-base " + version + " is installed",
                   ">= 1.57.15~, << 1.58~",
                   "allow_unqualified_host does not apply"},
                  tag);
    }
  }
  // Refused before the runtime directory and the locks.
  EXPECT_FALSE(std::filesystem::exists(Run() + "/instance-1"));
}

TEST_F(DispatchExecTest, AnotherLineIsRefusedWithoutTheOverride) {
  Activate(1, "user=tester\n" + Mbim() + "audio_device=hw:2\n");
  ExpectError(Run(ModemArgv(), WithBase(Env(1, "m"), "1.59~git1")),
              {"cuttlefish-base 1.59~git1 is installed",
               "allow_unqualified_host does not apply"},
              "m");
}

TEST_F(DispatchExecTest, AnUnknownBaseVersionIsRefused) {
  Activate(1, SocketActivation());
  ExpectError(Run(ModemArgv(), WithBase(Env(1, "m"), "")),
              {"version cannot be determined", "dpkg-query: no such package",
               ">= 1.57.15~, << 1.58~", "allow_unqualified_host does not "
               "apply"},
              "m");
  ExpectError(Run(WebRtcArgv(), WithBase(Env(1, "w"), "not a version")),
              {"cannot be compared", "allow_unqualified_host does not apply"},
              "w");
}

// Env() where the version comes from `program`, a stand-in for
// dpkg-query, bounded to `timeout_ms` (0: the default bound, 5 s).
std::vector<std::string> WithDpkgQuery(std::vector<std::string> env,
                                       const std::string& program,
                                       int timeout_ms = 0) {
  for (std::string& e : env) {
    if (e.rfind("CFVL_TEST_BASE_VERSION=", 0) == 0) {
      e = "CFVL_TEST_DPKG_QUERY=" + program;
    }
  }
  if (timeout_ms > 0) {
    env.push_back("CFVL_TEST_DPKG_QUERY_TIMEOUT_MS=" +
                  std::to_string(timeout_ms));
  }
  return env;
}

// dpkg-query is bounded in time and output: past either, the version is
// not known and the activated instance is refused, naming the bound.
TEST_F(DispatchExecTest, ADpkgQueryPastItsBoundsIsRefused) {
  Activate(1, SocketActivation());
  TempDir dir;
  const std::string slow = dir.path() + "/slow";
  WriteFile(slow, "#!/bin/sh\nexec sleep 30\n", 0755);
  const std::string flood = dir.path() + "/flood";
  WriteFile(flood, "#!/bin/sh\nprintf 'installed 1.57.15'\nexec cat /dev/zero\n",
            0755);
  const std::string fine = dir.path() + "/fine";
  WriteFile(fine, "#!/bin/sh\nprintf 'installed 1.57.15'\n", 0755);
  ExpectError(Run(ModemArgv(), WithDpkgQuery(Env(1, "m"), slow, 300)),
              {"version cannot be determined",
               slow + " did not answer within 300 ms (killed)",
               "allow_unqualified_host does not apply"},
              "m");
  ExpectError(Run(WebRtcArgv(), WithDpkgQuery(Env(1, "w"), flood, 300)),
              {"version cannot be determined",
               flood + " wrote more than 4096 bytes (killed)",
               "allow_unqualified_host does not apply"},
              "w");
  // The same seam with an answer, under the default bound (a loaded or
  // emulated build host may start /bin/sh slowly): the instance runs.
  Result r = Run(ModemArgv(), WithDpkgQuery(Env(1, "m"), fine));
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  EXPECT_TRUE(ReadDump(DumpPath("m")));
}

TEST_F(DispatchExecTest, VersionsWithinTheLineRun) {
  Activate(1, SocketActivation());
  for (const std::string& version :
       {std::string("1.57.15"), std::string("1.57.15~rc1"),
        std::string("1.57.15+deb12u1"), std::string("1.57.99-3")}) {
    Result r = Run(ModemArgv(), WithBase(Env(1, "m"), version));
    EXPECT_EQ(r.status, 0) << version << ": " << r.stderr_text;
    EXPECT_EQ(r.stderr_text.find("does not apply"), std::string::npos);
    ASSERT_TRUE(ReadDump(DumpPath("m"))) << version;
    std::filesystem::remove(DumpPath("m"));
  }
}

// A native instance runs the official binaries only: what it gets is what
// it would get without cuttlefish-virtuallte, whatever the version.
TEST_F(DispatchExecTest, NativeIgnoresTheLine) {
  Result r = Run(ModemArgv(), WithBase(Env(1, "n"), "1.59~git1"));
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  auto dump = ReadDump(DumpPath("n"));
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Official() + "/bin/modem_simulator");
}

// ------------------------------------------------------------ Errors

TEST_F(DispatchExecTest, InvalidActivationsAreErrorsNeverNative) {
  const std::string file = Etc() + "/instance-1.conf";
  const struct {
    std::string text;
    std::string word;
  } cases[] = {
      {"", "user is missing"},
      {SocketActivation() + "colour=blue\n", "unknown key \"colour\""},
      {SocketActivation() + "user=other\n", "user is given twice"},
      {"user=tester\naudio_device=hw:2\n", "mbim_device is missing"},
      {"user=tester\n" + Mbim(), "no call audio transport"},
      {SocketActivation() + "audio_device=hw:2\n", "are both given"},
      {"user=tester\n" + Mbim() + "audio_device=default\n", "audio_device"},
      {"user=tester\n" + Mbim() + "audio_socket=rel.sock\n", "audio_socket"},
      {"user=tester\nmbim_device=/tmp/x\naudio_device=hw:2\n", "mbim_device"},
      {"user=tester\nmbim_device=" + Dev() + "/cdc-wdm0\naudio_device=hw:2\n",
       "changes with the plug order"},
      {SocketActivation() + "sandbox=maybe\n", "sandbox must be on or off"},
      {"user=tester\n" + Mbim() +
           "audio_device=hw:2\nallow_unqualified_host=yes\n",
       "allow_unqualified_host must be"},
  };
  for (const auto& c : cases) {
    Activate(1, c.text);
    for (bool modem : {true, false}) {
      SCOPED_TRACE(c.word + (modem ? " (modem)" : " (webRTC)"));
      ExpectError(Run(modem ? ModemArgv() : WebRtcArgv(), Env(1, "t")),
                  {file, c.word, "Fix: "}, "t");
    }
  }
}

TEST_F(DispatchExecTest, ActivationDirectoryMustBeRootsInNativeModeToo) {
  // Writable by others: anyone could remove an activation file and make the
  // instance native.
  chmod(Etc().c_str(), 0777);
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {"the activation directory " + Etc(), "mode 0777",
               "writable by nobody else"},
              "t");
  chmod(Etc().c_str(), 0755);
  std::filesystem::remove_all(Etc());
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {"the activation directory " + Etc(), "reinstall"}, "t");
  Symlink(root_ + "/run", Etc());
  ExpectError(Run(WebRtcArgv(), Env(1, "t")), {"symbolic link"}, "t");
}

TEST_F(DispatchExecTest, ActivationFileWritableByOthersIsAnError) {
  Activate(1, SocketActivation());
  chmod((Etc() + "/instance-1.conf").c_str(), 0666);
  ExpectError(Run(ModemArgv(), Env(1, "t")), {"writable by nobody else"},
              "t");
}

TEST_F(DispatchExecTest, WrongUser) {
  Activate(1, SocketActivation());
  std::vector<std::string> env = Env(1, "t");
  Set(env, "CFVL_TEST_USER_NAME", "mallory");
  ExpectError(Run(ModemArgv(), env),
              {"may be run only by user tester, not by mallory"}, "t");
  ExpectError(Run(WebRtcArgv(), env), {"only by user tester"}, "t");
}

TEST_F(DispatchExecTest, UserNotInTheGroup) {
  Activate(1, SocketActivation());
  std::vector<std::string> env = Env(1, "t");
  gid_t other = 60000;
  while (other == getegid()) {
    ++other;
  }
  Set(env, "CFVL_TEST_GROUP_GID", std::to_string(other));
  ExpectError(Run(ModemArgv(), env),
              {"is not in the group cuttlefish-virtuallte", "usermod -aG"},
              "t");
}

TEST_F(DispatchExecTest, AudioDisabled) {
  Activate(1, SocketActivation());
  WriteFile(Config(1), ConfigJson(1, false));
  for (bool modem : {true, false}) {
    ExpectError(Run(modem ? ModemArgv() : WebRtcArgv(), Env(1, "t")),
                {"enable_audio", "--enable_audio=true"}, "t");
  }
}

// ConfigJson(1) with `from` replaced by `to`.
std::string ConfigWith(const std::string& from, const std::string& to) {
  std::string config = ConfigJson(1);
  const size_t at = config.find(from);
  if (at == std::string::npos) {
    throw std::runtime_error("no " + from + " in the test configuration");
  }
  return config.replace(at, from.size(), to);
}

TEST_F(DispatchExecTest, ModemSimulatorDisabled) {
  Activate(1, SocketActivation());
  WriteFile(Config(1), ConfigWith("\"enable_modem_simulator\": true",
                                  "\"enable_modem_simulator\": false"));
  // run_cvd starts no modem then: webRTC must refuse alone.
  for (bool modem : {true, false}) {
    ExpectError(Run(modem ? ModemArgv() : WebRtcArgv(), Env(1, "t")),
                {"instances.1.enable_modem_simulator", "starts no modem",
                 "--enable_modem_simulator=true"},
                "t");
  }
}

TEST_F(DispatchExecTest, ModemSimulatorCountNotOne) {
  Activate(1, SocketActivation());
  for (const char* count : {"0", "2"}) {
    WriteFile(Config(1),
              ConfigWith("\"modem_simulator_instance_number\": 1",
                         std::string("\"modem_simulator_instance_number\": ") +
                             count));
    for (bool modem : {true, false}) {
      ExpectError(Run(modem ? ModemArgv() : WebRtcArgv(), Env(1, "t")),
                  {std::string("has ") + count + " simulated modems",
                   "modem_simulator_instance_number",
                   "--modem_simulator_count=1"},
                  "t");
    }
  }
}

TEST_F(DispatchExecTest, NoServerDescriptor) {
  Activate(1, SocketActivation());
  // What run_cvd passes with --modem_simulator_count=0: an empty list.
  ExpectError(Run({Farm() + "/bin/modem_simulator", "-sim_type=1",
                   "-server_fds="},
                  Env(1, "t")),
              {"asks for 0 simulated modems", "(-server_fds=)",
               "--modem_simulator_count=1"},
              "t");
}

TEST_F(DispatchExecTest, MissingConfigKey) {
  Activate(1, SocketActivation());
  WriteFile(Config(1), ConfigJson(1, true, "ril_dns"));
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {"instances.1.ril_dns", "is missing"}, "t");
  WriteFile(Config(1), ConfigJson(1, true, "enable_audio"));
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {"instances.1.enable_audio", "is missing"}, "t");
  for (const char* key :
       {"enable_modem_simulator", "modem_simulator_instance_number"}) {
    WriteFile(Config(1), ConfigJson(1, true, key));
    for (bool modem : {true, false}) {
      ExpectError(Run(modem ? ModemArgv() : WebRtcArgv(), Env(1, "t")),
                  {std::string("instances.1.") + key, "is missing"}, "t");
    }
  }
}

TEST_F(DispatchExecTest, UnreadableConfig) {
  Activate(1, SocketActivation());
  std::filesystem::remove(Config(1));
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {"instance configuration", "cannot be read"}, "t");
}

TEST_F(DispatchExecTest, UnknownFlag) {
  Activate(1, SocketActivation());
  std::vector<std::string> argv = ModemArgv();
  argv.push_back("-call_audio_state_fd=5");
  ExpectError(Run(argv, Env(1, "t")),
              {"\"-call_audio_state_fd=5\" is not a flag", "v1.57.15"}, "t");
  argv = WebRtcArgv();
  argv.push_back("-modem_call_audio_state_fd=5");
  ExpectError(Run(argv, Env(1, "t")), {"-modem_call_audio_state_fd=5"}, "t");
}

TEST_F(DispatchExecTest, MoreThanOneSimulatedModem) {
  Activate(1, SocketActivation());
  ExpectError(Run({Farm() + "/bin/modem_simulator", "-sim_type=1",
                   "-server_fds=7,9"},
                  Env(1, "t")),
              {"2 simulated modems", "--modem_simulator_count=1"}, "t");
}

TEST_F(DispatchExecTest, MissingMbimDevice) {
  Activate(1, "user=tester\n" + Mbim("GONE") +
                  "audio_device=hw:2\nallow_unqualified_host=true\n");
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {"mbim_device", "GONE", "cannot be resolved"}, "t");
}

TEST_F(DispatchExecTest, MissingSoundCard) {
  Activate(1, DeviceActivation("7"));
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {"audio_device hw:7,0", "no sound card 7"}, "t");
}

// The webRTC dispatcher starts only with the activation's modem's own sound
// card: another UE's, a card not on USB, or sysfs it cannot read is an
// error, with no fallback.
TEST_F(DispatchExecTest, AudioDeviceOfAnotherUeIsRefused) {
  Activate(1, "user=tester\n" + Mbim("SER2") +
                  "audio_device=hw:Modem,0\nallow_unqualified_host=true\n");
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {"audio_device hw:Modem,0", "belongs to the USB device",
               "another UE's call audio"},
              "t");
}

TEST_F(DispatchExecTest, AudioDeviceNotOnUsbIsRefused) {
  Activate(1, DeviceActivation("Onboard"));
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {"sound card Onboard", "is not a USB device"}, "t");
}

TEST_F(DispatchExecTest, AudioDeviceWithoutSysfsIsRefused) {
  Activate(1, DeviceActivation());
  std::filesystem::remove(Sys() + "/class/usbmisc/null/device");
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {"cannot read the MBIM device null", "sysfs"}, "t");
}

// The audio socket's directory: only root or the activation's user may
// write to it, and it must exist when webRTC starts.
TEST_F(DispatchExecTest, AudioSocketInASharedDirectoryIsRefused) {
  MakeDir(root_ + "/shared", 01777);
  Activate(1, "user=tester\n" + Mbim() + "audio_socket=" + root_ +
                  "/shared/audio.sock\nallow_unqualified_host=true\n");
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {"audio_socket", root_ + "/shared", "writable by its group or "
               "by everyone"},
              "t");
  Activate(1, "user=tester\n" + Mbim() + "audio_socket=" + root_ +
                  "/absent/audio.sock\nallow_unqualified_host=true\n");
  ExpectError(Run(WebRtcArgv(), Env(1, "w")),
              {"audio_socket", root_ + "/absent", "start VirtualLTE"}, "w");
}

TEST_F(DispatchExecTest, MissingManifest) {
  Activate(1, SocketActivation());
  std::filesystem::remove(Prefix() + "/compat/manifest.json");
  ExpectError(Run(ModemArgv(), Env(1, "t")), {"compat/manifest.json"}, "t");
}

TEST_F(DispatchExecTest, MissingOurBinary) {
  Activate(1, SocketActivation());
  std::filesystem::remove(Prefix() + "/bin/webRTC");
  Symlink(CFVL_FAKE_PROGRAM, Prefix() + "/bin/webRTC");  // not a regular file
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {Prefix() + "/bin/webRTC", "regular file"}, "t");
}

// ------------------------------------------------------------ Runtime dir

TEST_F(DispatchExecTest, RunDirMissing) {
  Activate(1, SocketActivation());
  std::filesystem::remove_all(Run());
  ExpectError(Run(ModemArgv(), Env(1, "t")), {Run(), "tmpfiles"}, "t");
}

TEST_F(DispatchExecTest, RunDirWithTheWrongMode) {
  Activate(1, SocketActivation());
  chmod(Run().c_str(), 0775);
  ExpectError(Run(ModemArgv(), Env(1, "t")), {"mode 0775", "mode 1770"}, "t");
}

TEST_F(DispatchExecTest, RunDirOfAnotherOwner) {
  Activate(1, SocketActivation());
  std::vector<std::string> env = Env(1, "t");
  Set(env, "CFVL_TEST_RUN_OWNER", "0");
  if (geteuid() == 0) {
    GTEST_SKIP() << "root owns the directory";
  }
  ExpectError(Run(ModemArgv(), env), {"expected uid 0"}, "t");
}

TEST_F(DispatchExecTest, InstanceDirWithTheWrongMode) {
  Activate(1, SocketActivation());
  MakeDir(Run() + "/instance-1", 0750);
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {Run() + "/instance-1", "mode 0750", "mode 0700"}, "t");
}

TEST_F(DispatchExecTest, InstanceDirIsALink) {
  Activate(1, SocketActivation());
  MakeDir(root_ + "/elsewhere", 0700);
  Symlink(root_ + "/elsewhere", Run() + "/instance-1");
  ExpectError(Run(ModemArgv(), Env(1, "t")), {"not a directory"}, "t");
}

// ------------------------------------------------------------ Locks

TEST_F(DispatchExecTest, LocksAreHeldAcrossExecAndReleasedAtExit) {
  Activate(1, SocketActivation());
  const std::string recorded = ReadFile(Run() + "/locks/instance-1.modem");
  Child child = Start(ModemArgv(), Env(1, "held"), /*keep_running=*/true);
  auto dump = AwaitDump("held");
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Prefix() + "/bin/modem_simulator");
  // The lock files are not written; the activation record names the
  // dispatcher's pid, which exec keeps.
  EXPECT_EQ(ReadFile(Run() + "/locks/instance-1.modem"), recorded);
  const std::string sha = *Sha256File(Etc() + "/instance-1.conf");
  EXPECT_EQ(recorded, sha + "\n");
  EXPECT_EQ(ReadFile(Run() + "/instance-1/activation.modem"),
            sha + " " + std::to_string(child.pid) + "\n");
  EXPECT_FALSE(LockIsFree("instance-1.modem"));
  EXPECT_FALSE(LockIsFree(MbimLock()));
  Result r = Wait(child);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  EXPECT_TRUE(LockIsFree("instance-1.modem"));
  EXPECT_TRUE(LockIsFree(MbimLock()));
}

// ------------------------------------------------------------ The farm

TEST_F(DispatchExecTest, NativeHoldsTheFarmAcrossExec) {
  ASSERT_TRUE(FarmIsFree());
  Child child = Start(ModemArgv(), Env(1, "held"), /*keep_running=*/true);
  auto dump = AwaitDump("held");
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Official() + "/bin/modem_simulator");
  EXPECT_FALSE(FarmIsFree());
  Result r = Wait(child);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  EXPECT_TRUE(FarmIsFree());
}

TEST_F(DispatchExecTest, ActivatedHoldsTheFarmAcrossExec) {
  Activate(1, DeviceActivation());
  Child child = Start(WebRtcArgv(), Env(1, "held"), /*keep_running=*/true);
  auto dump = AwaitDump("held");
  ASSERT_TRUE(dump);
  EXPECT_EQ(dump->exe, Prefix() + "/bin/webRTC");
  EXPECT_FALSE(FarmIsFree());
  Result r = Wait(child);
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  EXPECT_TRUE(FarmIsFree());
}

TEST_F(DispatchExecTest, FarmBeingRemovedIsAnError) {
  // The farm's gc holds the in-use file exclusively while it removes it.
  const int fd = open(InUse().c_str(), O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(flock(fd, LOCK_EX | LOCK_NB), 0);
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {"is being removed by cuttlefish-virtuallte-farm gc"}, "t");
  Activate(1, SocketActivation());
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {"is being removed by cuttlefish-virtuallte-farm gc"}, "t");
  // An activated refusal leaves no instance lock behind.
  EXPECT_TRUE(LockIsFree("instance-1.modem"));
  close(fd);
}

TEST_F(DispatchExecTest, FarmWithoutInUseFileIsAnError) {
  std::filesystem::remove(InUse());
  ExpectError(Run(ModemArgv(), Env(1, "t")), {"in-use file"}, "t");
}

TEST_F(DispatchExecTest, RelinkedSiblingIsRefusedInBothModes) {
  // cvd start --host_substitutions=bin/modem_simulator: symlink + rename.
  const std::string entry = Farm() + "/bin/modem_simulator";
  Symlink(Official() + "/bin/modem_simulator", entry + ".tmp_1_2");
  ASSERT_EQ(rename((entry + ".tmp_1_2").c_str(), entry.c_str()), 0);
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {entry + " leads to " + Official() + "/bin/modem_simulator",
               "--host_substitutions", "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE",
               kRecreateGroupFix},
              "t");
  Activate(1, SocketActivation());
  ExpectError(Run(WebRtcArgv(), Env(1, "t")), {"--host_substitutions"}, "t");
}

TEST_F(DispatchExecTest, ErrorExitWaits) {
  // A failed program that run_cvd restarts at once fails at most this often.
  std::filesystem::remove(InUse());
  std::vector<std::string> env = Env(1, "t");
  Set(env, "CFVL_TEST_ERROR_DELAY_MS", "400");
  const auto start = std::chrono::steady_clock::now();
  ExpectError(Run(ModemArgv(), env), {"in-use file"}, "t");
  EXPECT_GE(std::chrono::steady_clock::now() - start,
            std::chrono::milliseconds(400));
}

TEST_F(DispatchExecTest, ReplacedOfficialBinaryIsAStaleFarm) {
  // As dpkg installs a file: a new inode renamed over the old one.
  for (const char* name : {"modem_simulator", "webRTC"}) {
    const std::string path = Official() + "/bin/" + name;
    Copy(CFVL_FAKE_PROGRAM, path + ".dpkg-new");
    ASSERT_EQ(rename((path + ".dpkg-new").c_str(), path.c_str()), 0);
  }
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {kStaleFarm, "the official modem_simulator", Farm()}, "t");
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {kStaleFarm, "the official webRTC"}, "t");
  // Activated instances too: their modem must match the official build.
  Activate(1, SocketActivation());
  ExpectError(Run(ModemArgv(), Env(1, "t")), {kStaleFarm}, "t");
  EXPECT_TRUE(FarmIsFree());
}

TEST_F(DispatchExecTest, RewrittenOfficialBinaryIsAStaleFarm) {
  // Same inode, other contents.
  const std::string path = Official() + "/bin/modem_simulator";
  {
    std::ofstream out(path, std::ios::binary | std::ios::app);
    out << "more";
  }
  ExpectError(Run(ModemArgv(), Env(1, "t")), {kStaleFarm}, "t");
}

TEST_F(DispatchExecTest, FarmOfAnotherVersionIsRefused) {
  std::string json = ReadFile(Farm() + "/.cfvl/farm.json");
  const std::string version =
      "\"virtuallte_version\": \"" + std::string(kVirtualLteVersion) + "\"";
  ASSERT_NE(json.find(version), std::string::npos);
  json.replace(json.find(version), version.size(),
               "\"virtuallte_version\": \"0.0.1-old\"");
  WriteFile(Farm() + "/.cfvl/farm.json", json);
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {"made by cuttlefish-virtuallte 0.0.1-old",
               "farm built for another cuttlefish-virtuallte"},
              "t");
}

TEST_F(DispatchExecTest, SameInstanceTwice) {
  Activate(1, SocketActivation());
  Child first = Start(ModemArgv(), Env(1, "first"), true);
  ASSERT_TRUE(AwaitDump("first"));
  ExpectError(Run(ModemArgv(), Env(1, "second")),
              {"the modem of instance 1 is already in use by process " +
                   std::to_string(first.pid),
               "instance-1.modem", Etc() + "/instance-1.conf"},
              "second");
  // webRTC has its own lock: it can run alongside the modem.
  Result w = Run(WebRtcArgv(), Env(1, "webrtc"));
  EXPECT_EQ(w.status, 0) << w.stderr_text;
  Wait(first);
  Result again = Run(ModemArgv(), Env(1, "again"));
  EXPECT_EQ(again.status, 0) << again.stderr_text;
}

// A child holding the lock file at `path` for `ms` milliseconds, and, when
// `mutex` is not empty, the sync's mutex too (as a running sync does).
// Returns once both are held.
pid_t HoldLocks(const std::string& path, const std::string& mutex, int ms) {
  int ready[2];
  if (pipe(ready) != 0) {
    return -1;
  }
  const pid_t pid = fork();
  if (pid == 0) {
    close(ready[0]);
    if (!mutex.empty()) {
      const int m = open(mutex.c_str(), O_RDWR | O_CREAT, 0600);
      if (m < 0 || flock(m, LOCK_EX) != 0) _exit(1);
    }
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0 || flock(fd, LOCK_EX) != 0) _exit(2);
    (void)!write(ready[1], "x", 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    _exit(0);
  }
  close(ready[1]);
  char c;
  (void)!read(ready[0], &c, 1);
  close(ready[0]);
  return pid;
}

TEST_F(DispatchExecTest, LockBrieflyHeldByASyncIsWaitedFor) {
  Activate(1, SocketActivation());
  const std::string locks = Run() + "/locks/";
  const pid_t sync = HoldLocks(locks + "instance-1.modem",
                               locks + kSyncMutexName, 500);
  ASSERT_GT(sync, 0);
  ASSERT_FALSE(LockIsFree("instance-1.modem"));
  Result r = Run(ModemArgv(), Env(1, "m"));
  EXPECT_EQ(r.status, 0) << r.stderr_text;
  waitpid(sync, nullptr, 0);
}

TEST_F(DispatchExecTest, LockHeldByASyncTooLongNamesTheSync) {
  Activate(1, SocketActivation());
  const std::string locks = Run() + "/locks/";
  const pid_t sync = HoldLocks(locks + "instance-1.modem",
                               locks + kSyncMutexName, 10000);
  ASSERT_GT(sync, 0);
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {"has been held by a cuttlefish-virtuallte-sync run (process " +
                   std::to_string(sync) + ")",
               "wait for it to finish"},
              "t");
  kill(sync, SIGKILL);
  waitpid(sync, nullptr, 0);
}

TEST_F(DispatchExecTest, LockHeldBesideARunningSyncIsInUse) {
  // A sync runs (another process holds the mutex), but the lock file's
  // holder is not that sync: the ordinary error, at once.
  Activate(1, SocketActivation());
  const std::string locks = Run() + "/locks/";
  const pid_t sync = HoldLocks(locks + kSyncMutexName, "", 10000);
  const pid_t user = HoldLocks(locks + "instance-1.modem", "", 10000);
  ASSERT_GT(sync, 0);
  ASSERT_GT(user, 0);
  const auto start = std::chrono::steady_clock::now();
  ExpectError(Run(ModemArgv(), Env(1, "u")),
              {"is already in use by process " + std::to_string(user)}, "u");
  EXPECT_LT(std::chrono::steady_clock::now() - start,
            std::chrono::milliseconds(1500));
  for (pid_t pid : {sync, user}) {
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
  }
}

TEST_F(DispatchExecTest, SameWebRtcInstanceTwiceCoversTheStateSocket) {
  Activate(1, DeviceActivation());
  Child first = Start(WebRtcArgv(), Env(1, "first"), true);
  ASSERT_TRUE(AwaitDump("first"));
  ExpectError(Run(WebRtcArgv(), Env(1, "second")),
              {"the webRTC of instance 1 (and its call state socket " +
                   StateSocket(1) + ") is already in use by process " +
                   std::to_string(first.pid)},
              "second");
  Wait(first);
}

TEST_F(DispatchExecTest, SameMbimDeviceOfTwoInstances) {
  Activate(1, SocketActivation());
  Child first = Start(ModemArgv(), Env(1, "first"), true);
  ASSERT_TRUE(AwaitDump("first"));
  // The same device as written: the lock collides at run time.
  const std::string second_socket =
      "audio_socket=" + root_ + "/virtuallte/other.sock\n"
      "allow_unqualified_host=true\n";
  Activate(2, "user=tester\n" + Mbim("SER1") + second_socket);
  // Sync refused the second activation (the same device), so it has no
  // lock files.
  ExpectError(Run(ModemArgv(), Env(2, "second")),
              {"instance-2.modem", "has not been synced",
               "run cuttlefish-virtuallte-sync as root"},
              "second");
  Wait(first);
}

TEST_F(DispatchExecTest, DuplicateResourcesAreRefusedBySync) {
  Activate(1, DeviceActivation("2"));
  for (const std::string& text :
       {"user=tester\n" + Mbim("SER1-alias") + "audio_device=hw:3\n",
        "user=tester\n" + Mbim("SER2") +
            "audio_device=plughw:CARD=Modem,DEV=1\n"}) {
    WriteActivation(2, text + "allow_unqualified_host=true\n");
    SyncResult r = Sync();
    ASSERT_FALSE(r.problems.empty()) << text;
    EXPECT_NE(r.problems[0].find(Etc() + "/instance-2.conf"),
              std::string::npos)
        << r.problems[0];
    EXPECT_FALSE(std::filesystem::exists(Run() + "/locks/instance-2.modem"));
    ExpectError(Run(ModemArgv(), Env(2, "second")), {"has not been synced"},
                "second");
  }
}

TEST_F(DispatchExecTest, ActivationChangedWithoutSync) {
  Activate(1, SocketActivation());
  WriteActivation(1, DeviceActivation());
  for (bool modem : {true, false}) {
    ExpectError(Run(modem ? ModemArgv() : WebRtcArgv(), Env(1, "t")),
                {Etc() + "/instance-1.conf",
                 "is not the activation cuttlefish-virtuallte-sync last "
                 "recorded for instance 1",
                 "run cuttlefish-virtuallte-sync as root"},
                "t");
    EXPECT_TRUE(LockIsFree("instance-1.modem"));
    EXPECT_TRUE(LockIsFree("instance-1.webrtc"));
  }
  ASSERT_TRUE(Sync().problems.empty());
  EXPECT_EQ(Run(ModemArgv(), Env(1, "m")).status, 0);
}

TEST_F(DispatchExecTest, ActivationNeverSynced) {
  WriteActivation(1, SocketActivation());
  ExpectError(Run(WebRtcArgv(), Env(1, "t")),
              {"the lock file " + Run() + "/locks/instance-1.webrtc",
               "does not exist", "run cuttlefish-virtuallte-sync as root"},
              "t");
}

TEST_F(DispatchExecTest, LockDirOfTheWrongModeOrMissing) {
  Activate(1, SocketActivation());
  chmod((Run() + "/locks").c_str(), 01770);
  ExpectError(Run(ModemArgv(), Env(1, "t")),
              {Run() + "/locks", "mode 1770", "mode 0755", "tmpfiles"}, "t");
  chmod((Run() + "/locks").c_str(), 0755);
  std::filesystem::remove_all(Run() + "/locks");
  ExpectError(Run(ModemArgv(), Env(1, "t")), {Run() + "/locks", "tmpfiles"},
              "t");
  // The dispatcher never creates it.
  EXPECT_FALSE(std::filesystem::exists(Run() + "/locks"));
}

TEST_F(DispatchExecTest, DistinctInstancesRunTogether) {
  Activate(1, DeviceActivation("2"));
  Activate(2, "user=tester\n" + Mbim("SER2") +
                  "audio_device=hw:3\nallow_unqualified_host=true\n");
  Child m1 = Start(ModemArgv(), Env(1, "m1"), true);
  Child w1 = Start(WebRtcArgv(), Env(1, "w1"), true);
  Child m2 = Start(ModemArgv(), Env(2, "m2"), true);
  Child w2 = Start(WebRtcArgv(), Env(2, "w2"), true);
  for (const char* tag : {"m1", "w1", "m2", "w2"}) {
    auto dump = AwaitDump(tag);
    ASSERT_TRUE(dump) << tag;
    EXPECT_EQ(dump->exe.rfind(Prefix() + "/bin/", 0), 0u) << tag;
  }
  for (Child* c : {&m1, &w1, &m2, &w2}) {
    EXPECT_EQ(Wait(*c).status, 0);
  }
}

}  // namespace
}  // namespace cuttlefish::dispatch
