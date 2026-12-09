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

// The management CLI, unprivileged: argument checks, the allow-list, the
// atomic write, cvd fleet's parsing, and every command in process against
// fake /etc, /run, /dev, /proc, installation and cvd (a shell script that
// logs its calls), with the real farm generator and sync. The release and
// test binaries are run for the refusals and the wiring.

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "cli/activation_file.h"
#include "cli/args.h"
#include "cli/cli.h"
#include "cli/cvd.h"
#include "dispatch/activation.h"
#include "dispatch/unittest/test_util.h"
#include "farm/generator.h"
#include "farm/farm_host.h"

namespace cuttlefish::cli {
namespace {

namespace fs = std::filesystem;
using dispatch::testing::MakeDir;
using dispatch::testing::ReadFile;
using dispatch::testing::Symlink;
using dispatch::testing::TempDir;
using dispatch::testing::WriteFile;

std::string Canonical(const std::string& path) {
  return fs::canonical(path).string();
}

void Copy(const std::string& from, const std::string& to) {
  fs::create_directories(fs::path(to).parent_path());
  fs::copy_file(from, to, fs::copy_options::overwrite_existing);
  chmod(to.c_str(), 0755);
}

bool Exists(const std::string& path) {
  struct stat st {};
  return lstat(path.c_str(), &st) == 0;
}

// Runs a program with `env` only; its exit status, stdout and stderr.
struct Ran {
  int status = -1;
  std::string out;
  std::string err;
};
Ran RunProgram(const std::vector<std::string>& argv,
               const std::vector<std::string>& env, const std::string& tmp) {
  const std::string out = tmp + "/ran.out";
  const std::string err = tmp + "/ran.err";
  const pid_t pid = fork();
  if (pid == 0) {
    const int o = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    const int e = open(err.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(o, 1);
    dup2(e, 2);
    std::vector<char*> a;
    for (const std::string& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    std::vector<char*> v;
    for (const std::string& s : env) v.push_back(const_cast<char*>(s.c_str()));
    v.push_back(nullptr);
    execve(a[0], a.data(), v.data());
    _exit(127);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  Ran ran;
  ran.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  ran.out = ReadFile(out);
  ran.err = ReadFile(err);
  return ran;
}

// ------------------------------------------------------------ Arguments

TEST(CliArgs, InstanceNumbers) {
  EXPECT_EQ(ParseInstance("1"), 1);
  EXPECT_EQ(ParseInstance("99999"), 99999);
  for (const char* bad : {"", "0", "01", "-1", "1x", "100000", " 1", "1.0"}) {
    EXPECT_FALSE(ParseInstance(bad)) << bad;
  }
}

TEST(CliArgs, TakeOptionBothForms) {
  std::vector<std::string> args = {"--user=alice", "--user", "bob",
                                   "--user=", "--user"};
  size_t i = 0;
  auto a = TakeOption(args, &i, "user");
  ASSERT_TRUE(a && *a);
  EXPECT_EQ(**a, "alice");
  EXPECT_EQ(i, 1u);
  auto b = TakeOption(args, &i, "user");
  ASSERT_TRUE(b && *b);
  EXPECT_EQ(**b, "bob");
  EXPECT_EQ(i, 3u);
  EXPECT_FALSE(TakeOption(args, &i, "user"));  // empty value
  i = 4;
  EXPECT_FALSE(TakeOption(args, &i, "user"));  // missing value
  i = 0;
  auto other = TakeOption(args, &i, "users");
  ASSERT_TRUE(other);
  EXPECT_FALSE(*other);
  EXPECT_EQ(i, 0u);
}

TEST(CliArgs, AllowListAccepts) {
  EXPECT_TRUE(CheckPassthrough(Passthrough::kLaunch,
                               {"--cpus=4", "--memory_mb=8192", "--resume",
                                "--noresume", "--resume=false",
                                "--gpu_mode=guest_swiftshader"}));
  EXPECT_TRUE(CheckPassthrough(Passthrough::kStop,
                               {"--wait_for_launcher_seconds=10",
                                "--clear_instance_dirs"}));
  EXPECT_TRUE(CheckPassthrough(Passthrough::kRestart,
                               {"--boot_timeout=500",
                                "--wait_for_launcher=30"}));
  EXPECT_TRUE(CheckPassthrough(Passthrough::kRemove, {}));
}

TEST(CliArgs, AllowListRefusesWhatDefeatsTheChecks) {
  struct Case {
    Passthrough kind;
    std::string flag;
    std::string says;
  };
  const std::vector<Case> cases = {
      {Passthrough::kLaunch, "--host_substitutions=all", "relinks"},
      {Passthrough::kLaunch, "--host_substitutions=bin/webRTC", "relinks"},
      {Passthrough::kStop, "--host_substitutions=all", "relinks"},
      {Passthrough::kLaunch, "--instance_nums=4", "one instance"},
      {Passthrough::kLaunch, "--num_instances=2", "one instance"},
      {Passthrough::kLaunch, "--base_instance_num=2", "one instance"},
      {Passthrough::kLaunch, "--enable_audio=false", "needs audio"},
      {Passthrough::kLaunch, "--noenable_audio", "needs audio"},
      {Passthrough::kLaunch, "--modem_simulator_count=2", "one VirtualLTE"},
      {Passthrough::kLaunch, "--enable_modem_simulator=false", "must run"},
      {Passthrough::kLaunch, "--start_webrtc=false", "must run"},
      {Passthrough::kLaunch, "--daemon=false", "returns"},
      {Passthrough::kLaunch, "--nodaemon", "returns"},
      {Passthrough::kLaunch, "--host_path=/tmp/x", "farm"},
      {Passthrough::kLaunch, "--config_file=/tmp/x.json", "bypasses"},
      {Passthrough::kLaunch, "--reuse", "other host tools"},
      {Passthrough::kLaunch, "--group_name=x", "virtuallte_<N>"},
      {Passthrough::kLaunch, "--instance_name=x", "selects"},
      {Passthrough::kLaunch, "--nostart", "starts the group itself"},
      {Passthrough::kLaunch, "--some_new_flag=1", "not on the allow-list"},
      {Passthrough::kRemove, "--cpus=2", "not on the allow-list"},
      {Passthrough::kStop, "--cpus=2", "not on the allow-list"},
      {Passthrough::kLaunch, "-cpus=2", "form --name=value"},
      {Passthrough::kLaunch, "cpus=2", "form --name=value"},
      {Passthrough::kLaunch, "--", "form --name=value"},
      {Passthrough::kLaunch, "---cpus=2", "form --name=value"},
      {Passthrough::kLaunch, "--cpus", "value is required"},
      {Passthrough::kLaunch, "--cpus=", "value is required"},
      {Passthrough::kLaunch, "--resume=yes", "true or false"},
      {Passthrough::kLaunch, "--noresume=true", "takes no value"},
  };
  for (const Case& c : cases) {
    auto checked = CheckPassthrough(c.kind, {"--cpus=2", c.flag});
    if (c.kind != Passthrough::kLaunch) {
      checked = CheckPassthrough(c.kind, {c.flag});
    }
    ASSERT_FALSE(checked) << c.flag;
    EXPECT_NE(checked.error().find(c.says), std::string::npos)
        << c.flag << ": " << checked.error();
    EXPECT_NE(checked.error().find("Fix"), std::string::npos) << c.flag;
  }
  // A separate value is a positional argument: refused.
  EXPECT_FALSE(CheckPassthrough(Passthrough::kLaunch, {"--cpus", "4"}));
}

// --------------------------------------------------------- The file write

TEST(CliActivationFile, FormatParsesAsAnActivation) {
  dispatch::Host host;
  host.dev_dir = "/dev";
  ActivationRequest r;
  r.instance = 3;
  r.user = "alice";
  r.mbim_device = "/dev/cuttlefish-virtuallte/deadbeef0001";
  r.audio_device = "hw:CARD=VirtualLTE,DEV=0";
  r.sandbox = false;
  r.allow_unqualified_host = true;
  const std::string text = FormatActivation(r);
  auto parsed = dispatch::ParseActivation(host, "/etc/x", text, 3);
  ASSERT_TRUE(parsed) << parsed.error();
  EXPECT_EQ(parsed->user, "alice");
  EXPECT_EQ(parsed->mbim_device, r.mbim_device);
  EXPECT_EQ(parsed->transport, dispatch::AudioTransport::kDevice);
  EXPECT_EQ(parsed->audio, r.audio_device);
  EXPECT_FALSE(parsed->sandbox);
  EXPECT_TRUE(parsed->allow_unqualified_host);

  r.audio_device.clear();
  r.audio_socket = "/run/virtuallte/ue1/audio.sock";
  r.sandbox = true;
  r.allow_unqualified_host = false;
  parsed = dispatch::ParseActivation(host, "/etc/x", FormatActivation(r), 3);
  ASSERT_TRUE(parsed) << parsed.error();
  EXPECT_EQ(parsed->transport, dispatch::AudioTransport::kSocket);
  EXPECT_TRUE(parsed->sandbox);
}

TEST(CliActivationFile, AtomicWrite) {
  TempDir dir;
  const std::string d = dir.path();
  ASSERT_TRUE(WriteFileAtomically(d, "f.conf", "one\n", 0644, geteuid(),
                                  getegid()));
  EXPECT_EQ(ReadFile(d + "/f.conf"), "one\n");
  struct stat st {};
  ASSERT_EQ(lstat((d + "/f.conf").c_str(), &st), 0);
  EXPECT_TRUE(S_ISREG(st.st_mode));
  EXPECT_EQ(st.st_mode & 07777, 0644u);
  EXPECT_EQ(st.st_uid, geteuid());
  EXPECT_EQ(st.st_nlink, 1u);
  const ino_t first = st.st_ino;

  // Replaced by a new file renamed over it: a reader sees one or the other.
  ASSERT_TRUE(WriteFileAtomically(d, "f.conf", "two\n", 0644, geteuid(),
                                  getegid()));
  EXPECT_EQ(ReadFile(d + "/f.conf"), "two\n");
  ASSERT_EQ(lstat((d + "/f.conf").c_str(), &st), 0);
  EXPECT_NE(st.st_ino, first);

  // The rename fails (a directory is in the way): no change, no leftover.
  MakeDir(d + "/busy.conf", 0755);
  WriteFile(d + "/busy.conf/keep", "keep");
  auto failed = WriteFileAtomically(d, "busy.conf", "x\n", 0644, geteuid(),
                                    getegid());
  ASSERT_FALSE(failed);
  EXPECT_NE(failed.error().find("was not changed"), std::string::npos)
      << failed.error();
  EXPECT_EQ(ReadFile(d + "/busy.conf/keep"), "keep");
  for (const auto& entry : fs::directory_iterator(d)) {
    EXPECT_EQ(entry.path().filename().string().find(".tmp-"),
              std::string::npos)
        << entry.path();
  }

  // A temporary file never looks like an activation file.
  EXPECT_NE(std::string(".instance-1.conf.tmp-XXXXXX").rfind("instance-", 0),
            0u);

  ASSERT_TRUE(RemoveFileDurably(d, "f.conf"));
  EXPECT_FALSE(Exists(d + "/f.conf"));
  EXPECT_TRUE(RemoveFileDurably(d, "f.conf"));  // already gone: fine
}

// -------------------------------------------------------------- cvd fleet

TEST(CliFleet, ParsesCvd1_57_15Output) {
  auto groups = ParseFleet(ReadFile(CFVL_FLEET_FIXTURE));
  ASSERT_TRUE(groups) << groups.error();
  ASSERT_EQ(groups->size(), 2u);
  const FleetGroup& g = (*groups)[0];
  EXPECT_EQ(g.name, "virtuallte_3");
  EXPECT_EQ(g.base_dir, "/var/tmp/cvd/1000/1796786138852839");
  ASSERT_EQ(g.instances.size(), 1u);
  EXPECT_EQ(g.instances[0].id, 3);
  EXPECT_EQ(g.instances[0].name, "3");
  EXPECT_EQ(g.instances[0].status, "Stopped");
  EXPECT_EQ((*groups)[1].name, "zz");
  EXPECT_EQ((*groups)[1].instances[0].id, 5);
  EXPECT_EQ(GroupInstance(g.name), 3);
  EXPECT_FALSE(GroupInstance("zz"));
  EXPECT_FALSE(GroupInstance("virtuallte_03"));
  EXPECT_FALSE(GroupInstance("virtuallte_"));
  EXPECT_EQ(GroupName(12), "virtuallte_12");
}

TEST(CliFleet, StartedInstanceDirAndBadInput) {
  auto groups = ParseFleet(
      R"({"groups": [{"group_name": "virtuallte_7", "metrics_dir":
          "/var/tmp/cvd/1/2/home/metrics", "start_time": "x", "instances":
          [{"instance_name": "7", "status": "Running", "assembly_dir": "a",
            "instance_dir": "/var/tmp/cvd/1/2/home/cuttlefish/instances/cvd-7",
            "adb_port": 6526}]}]})");
  ASSERT_TRUE(groups) << groups.error();
  EXPECT_EQ((*groups)[0].instances[0].id, 7);
  EXPECT_EQ((*groups)[0].base_dir, "/var/tmp/cvd/1/2");
  EXPECT_TRUE(ParseFleet(R"({"groups": []})"));
  for (const char* bad :
       {"", "[]", R"({"groups": {}})",
        R"({"groups": [{"group_name": "g", "instances": []}]})",
        R"({"groups": [{"group_name": "g", "metrics_dir": "/x/metrics",
            "instances": []}]})",
        R"({"groups": [{"group_name": "g", "metrics_dir": "/x/home/metrics",
            "instances": [{"instance_name": "1", "status": "Running",
            "instance_dir": "/x/home/elsewhere"}]}]})"}) {
    EXPECT_FALSE(ParseFleet(bad)) << bad;
  }
}

TEST(CliFleet, EnvironmentWithoutTheMarker) {
  const auto env = CvdEnvironment(
      {"A=1", "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE=/x",
       "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE", "B=2",
       "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE_NOT=3"});
  EXPECT_EQ(env, (std::vector<std::string>{
                     "A=1", "B=2",
                     "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE_NOT=3"}));
}

TEST(CliSync, EveryStatusHasAMessage) {
  for (int s = 0; s <= 5; ++s) {
    const std::string m = SyncStatusMessage(s);
    EXPECT_FALSE(m.empty()) << s;
    if (s != 0) {
      EXPECT_NE(m.find("Fix:"), std::string::npos) << s << ": " << m;
    }
  }
  EXPECT_NE(SyncStatusMessage(1).find("invalid"), std::string::npos);
  EXPECT_NE(SyncStatusMessage(2).find("running instance"), std::string::npos);
  EXPECT_NE(SyncStatusMessage(3).find("system"), std::string::npos);
  EXPECT_NE(SyncStatusMessage(4).find("another sync"), std::string::npos);
  EXPECT_NE(SyncStatusMessage(5).find("root"), std::string::npos);
}

// ------------------------------------------------------- The fixture

class CliTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = Canonical(dir_.path());
    // cuttlefish-common, our installation, a host package with the marker.
    for (const char* name : {"cvd", "cvdalloc", "run_cvd", "assemble_cvd",
                             "modem_simulator", "webRTC",
                             "cvd_internal_start", "launch_cvd"}) {
      Copy(CFVL_FAKE_PROGRAM, Common() + "/bin/" + name);
    }
    Copy(CFVL_TEST_DISPATCH_MODEM, Prefix() + "/dispatch/modem_simulator");
    Copy(CFVL_TEST_DISPATCH_WEBRTC, Prefix() + "/dispatch/webRTC");
    Copy(CFVL_FAKE_PROGRAM, Prefix() + "/bin/modem_simulator");
    Copy(CFVL_FAKE_PROGRAM, Prefix() + "/bin/webRTC");
    WriteFile(Prefix() + "/compat/manifest.json",
              ReadFile(CFVL_COMPAT_MANIFEST));
    for (const char* name : {"run_cvd", "modem_simulator", "webRTC",
                             "assemble_cvd", "launch_cvd"}) {
      Copy(CFVL_FAKE_PROGRAM, Tools() + "/bin/" + name);
    }
    WriteFile(Tools() + "/etc/debian_substitution_marker", "symlinks {}\n");
    MakeDir(Product(), 0755);
    MakeDir(CvdDir() + "/" + std::to_string(getuid()), 0750);
    MakeDir(CvdDir() + "/lock", 0777);
    MakeDir(root_ + "/data", 0700);
    setenv("XDG_DATA_HOME", (root_ + "/data").c_str(), 1);

    // /etc, /run, /dev, /proc.
    MakeDir(Etc(), 0755);
    MakeDir(root_ + "/run", 0755);
    MakeDir(RunDir(), 01770);
    MakeDir(RunDir() + "/locks", 0755);
    Symlink("/dev/null", Dev() + "/cuttlefish-virtuallte/deadbeef0001");
    Symlink("/dev/zero", Dev() + "/cuttlefish-virtuallte/deadbeef0002");
    MakeDir(Proc(), 0755);
    // sysfs: modem 1 (/dev/null) on USB device 1-1, modem 2 (/dev/zero) on
    // 1-2; PlugCard puts a sound card on one of them.
    for (const char* usb : {"1-1", "1-2"}) {
      WriteFile(Sys() + "/devices/usb1/" + usb + "/busnum", "1\n");
      MakeDir(Sys() + "/devices/usb1/" + usb + "/" + usb + ":1.0", 0755);
      MakeDir(Sys() + "/devices/usb1/" + usb + "/" + usb + ":1.2", 0755);
    }
    Symlink(Sys() + "/devices/usb1/1-1/1-1:1.0",
            Sys() + "/class/usbmisc/null/device");
    Symlink(Sys() + "/devices/usb1/1-2/1-2:1.0",
            Sys() + "/class/usbmisc/zero/device");

    // The fake cvd.
    MakeDir(Fake(), 0755);
    WriteFile(Fake() + "/cvd",
              "#!/bin/sh\n"
              "D=\"$CFVL_FAKE_CVD_DIR\"\n"
              "echo \"$*\" >> \"$D/calls\"\n"
              "if [ -n \"${LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE+x}\" ]; then\n"
              "  echo MARKER-SET >> \"$D/calls\"\n"
              "fi\n"
              "sub=\n"
              "for a in \"$@\"; do case \"$a\" in --*) ;; *) sub=$a; break;; "
              "esac; done\n"
              "if [ -x \"$D/on-$sub\" ]; then \"$D/on-$sub\" \"$@\"; fi\n"
              "if [ \"$sub\" = fleet ]; then cat \"$D/fleet.json\"; fi\n"
              "if [ -f \"$D/$sub.status\" ]; then exit \"$(cat "
              "\"$D/$sub.status\")\"; fi\n"
              "exit 0\n",
              0755);
    WriteFile(Fake() + "/fleet.json", "{\"groups\": []}\n");

    host_.host.etc_dir = Etc();
    host_.host.run_dir = RunDir();
    host_.host.prefix = Prefix();
    host_.host.dev_dir = Dev();
    host_.host.proc_dir = Proc();
    host_.host.sys_dir = Sys();
    host_.host.proc_locks = "/proc/locks";
    host_.host.etc_owner = geteuid();
    host_.host.run_owner = geteuid();
    host_.host.root_gid = getegid();
    host_.host.group_id = []() -> std::optional<gid_t> { return getegid(); };
    host_.host.user_name = [](uid_t) -> std::optional<std::string> {
      return "alice";
    };
    host_.host.user_info = [](const std::string& name) {
      dispatch::UserInfo info;
      info.exists = info.in_group = name == "alice" || name == "bob";
      return info;
    };
    host_.farm.common_dir = Common();
    host_.farm.prefix = Prefix();
    host_.farm.cvd_dirs = {CvdDir()};
    host_.farm.base_version =
        []() -> tl::expected<std::string, std::string> { return "1.57.15"; };
    host_.host.base_version = host_.farm.base_version;
    host_.cvd = Fake() + "/cvd";
    host_.environment = {"PATH=/usr/bin:/bin", "CFVL_FAKE_CVD_DIR=" + Fake(),
                         "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE=/tmp/marker"};
    AsUser();
  }

  std::string Common() { return root_ + "/usr/lib/cuttlefish-common"; }
  std::string Prefix() { return root_ + "/usr/lib/cuttlefish-virtuallte"; }
  std::string Tools() { return root_ + "/fetched/host"; }
  std::string Product() { return root_ + "/fetched/images"; }
  std::string CvdDir() { return root_ + "/var/tmp/cvd"; }
  std::string Etc() { return root_ + "/etc/cuttlefish-virtuallte"; }
  std::string RunDir() { return root_ + "/run/cuttlefish-virtuallte"; }
  std::string Dev() { return root_ + "/dev"; }
  std::string Proc() { return root_ + "/proc"; }
  std::string Sys() { return root_ + "/sys"; }
  std::string Fake() { return root_ + "/fake"; }
  // Sound card <index>, id <id>, on modem <modem>'s USB device.
  void PlugCard(int index, const std::string& id, int modem) {
    const std::string card = "card" + std::to_string(index);
    WriteFile(Proc() + "/asound/" + card + "/id", id + "\n");
    Symlink(card, Proc() + "/asound/" + id);
    const std::string usb = "1-" + std::to_string(modem);
    Symlink(Sys() + "/devices/usb1/" + usb + "/" + usb + ":1.2",
            Sys() + "/class/sound/" + card + "/device");
  }
  std::string Serial(int n = 1) {
    return Dev() + "/cuttlefish-virtuallte/deadbeef000" + std::to_string(n);
  }
  std::string Base() {
    return CvdDir() + "/" + std::to_string(getuid()) + "/1796786138852839";
  }
  std::string Calls() { return ReadFile(Fake() + "/calls"); }
  void ClearCalls() { fs::remove(Fake() + "/calls"); }
  std::string Farms() {
    return root_ + "/data/cuttlefish-virtuallte/farms";
  }

  void AsAdmin() { host_.admin_uid = getuid(); }
  void AsUser() { host_.admin_uid = getuid() + 1; }

  int Run(const std::vector<std::string>& args) {
    out_.str("");
    err_.str("");
    return RunCli(host_, args, out_, err_);
  }
  std::string Out() { return out_.str(); }
  std::string Err() { return err_.str(); }

  // Activates instance n for alice, as the administrator.
  void Activate(int n = 3, int serial = 1) {
    AsAdmin();
    ASSERT_EQ(Run({"activate", std::to_string(n), "--user=alice",
                   "--mbim-device=" + Serial(serial),
                   "--audio-device=hw:CARD=VirtualLTE" + std::to_string(n) +
                       ",DEV=0"}),
              kOk)
        << Err();
    AsUser();
  }

  std::string FleetJson(const std::string& name, int id,
                        const std::string& status) {
    return "{\"groups\": [{\"group_name\": \"" + name +
           "\", \"instances\": [{\"assembly_dir\": \"" + Base() +
           "/home/cuttlefish_assembly\", \"instance_dir\": \"" + Base() +
           "/home/cuttlefish_runtime." + std::to_string(id) +
           "\", \"instance_name\": \"" + std::to_string(id) +
           "\", \"status\": \"" + status + "\"}], \"metrics_dir\": \"" +
           Base() + "/home/metrics\", \"start_time\": \"x\"}]}\n";
  }

  // cvd create links the group to --host_path and lists it.
  void FakeCreateMakesGroup(int n = 3) {
    WriteFile(Fake() + "/fleet-after-create.json",
              FleetJson(GroupName(n), n, "Stopped"));
    WriteFile(Fake() + "/on-create",
              "#!/bin/sh\n"
              "for a; do case \"$a\" in --host_path=*) hp=\"${a#--host_path=}\";; "
              "esac; done\n"
              "mkdir -p '" + Base() + "/artifacts'\n"
              "ln -s \"$hp\" '" + Base() + "/artifacts/host_tools'\n"
              "cp '" + Fake() + "/fleet-after-create.json' '" + Fake() +
              "/fleet.json'\n",
              0755);
  }

  // An activated instance 3 with its group, made through the CLI.
  std::string Group(int n = 3) {
    Activate(n);
    FakeCreateMakesGroup(n);
    EXPECT_EQ(Run({"create", std::to_string(n), "--host-tools=" + Tools(),
                   "--product-path=" + Product(), "--nostart"}),
              kOk)
        << Err();
    ClearCalls();
    return Canonical(Base() + "/artifacts/host_tools");
  }

  // A process of instance n running `exe`, appearing in /proc when cvd
  // runs `sub` (an on-<sub> hook), or now.
  void ProcessOnCvd(const std::string& sub, long pid, const std::string& exe,
                    int n) {
    const std::string staged = Fake() + "/staged/" + std::to_string(pid);
    Symlink(exe, staged + "/exe");
    WriteFile(staged + "/environ",
              std::string("PATH=/bin\0CUTTLEFISH_INSTANCE=", 30) +
                  std::to_string(n) + std::string("\0", 1));
    if (sub.empty()) {
      fs::rename(staged, Proc() + "/" + std::to_string(pid));
      return;
    }
    WriteFile(Fake() + "/on-" + sub,
              "#!/bin/sh\nmv '" + staged + "' '" + Proc() + "/'\n", 0755);
  }

  TempDir dir_;
  std::string root_;
  CliHost host_;
  std::ostringstream out_;
  std::ostringstream err_;
};

// --------------------------------------------------- Who may run what

TEST_F(CliTest, AdministratorCommandsRefuseAUser) {
  AsUser();
  const std::vector<std::vector<std::string>> commands = {
      {"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
       "--audio-device=hw:CARD=X"},
      {"deactivate", "3"},
      {"sync"},
      {"check"}};
  for (const auto& command : commands) {
    EXPECT_EQ(Run(command), kWrongUser) << command[0];
    EXPECT_NE(Err().find("refusing to run " + command[0] + " as a user"),
              std::string::npos)
        << Err();
    EXPECT_NE(Err().find("Fix: run it as root"), std::string::npos);
  }
  EXPECT_FALSE(Exists(dispatch::ActivationPath(host_.host, 3)));
  EXPECT_TRUE(fs::is_empty(RunDir() + "/locks"));
}

TEST_F(CliTest, UserCommandsRefuseRoot) {
  AsAdmin();
  const std::vector<std::vector<std::string>> commands = {
      {"create", "3", "--host-tools=" + Tools(),
       "--product-path=" + Product()},
      {"start", "3"},
      {"stop", "3"},
      {"restart", "3"},
      {"powerwash", "3"},
      {"remove", "3"},
      {"status"},
      {"gc"}};
  for (const auto& command : commands) {
    EXPECT_EQ(Run(command), kWrongUser) << command[0];
    EXPECT_NE(Err().find("refusing to run " + command[0] + " as root"),
              std::string::npos)
        << Err();
  }
  EXPECT_EQ(Calls(), "");
  EXPECT_FALSE(Exists(Farms()));
}

TEST_F(CliTest, UsageErrors) {
  AsAdmin();
  for (const std::vector<std::string>& args :
       std::vector<std::vector<std::string>>{
           {},
           {"frobnicate"},
           {"activate"},
           {"activate", "03", "--user=alice"},
           {"activate", "3", "--user=alice"},
           {"activate", "3", "--user=alice", "--mbim-device=" + Serial()},
           {"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
            "--audio-device=hw:CARD=Card0", "--audio-socket=/run/a.sock"},
           {"activate", "3", "--user=alice", "--user=bob",
            "--mbim-device=" + Serial(), "--audio-device=hw:CARD=Card0"},
           {"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
            "--audio-device=hw:CARD=Card0", "--sandbox=maybe"},
           {"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
            "--audio-device=hw:CARD=Card0", "--bogus"},
           {"deactivate"},
           {"deactivate", "0"},
           {"sync", "now"},
           {"create", "3"},
           {"status", "1", "2"},
           {"gc", "now"}}) {
    EXPECT_EQ(Run(args), kUsage) << (args.empty() ? "" : args[0]);
    EXPECT_NE(Err().find("usage: cvd-virtuallte"), std::string::npos);
  }
  EXPECT_FALSE(Exists(dispatch::ActivationPath(host_.host, 3)));
  EXPECT_EQ(Run({"help"}), kOk);
  EXPECT_NE(Out().find("activate <N>"), std::string::npos);
}

// --------------------------------------------------- activate, deactivate

TEST_F(CliTest, ActivateWritesTheFileAndSyncs) {
  AsAdmin();
  ASSERT_EQ(Run({"activate", "3", "--user", "alice", "--mbim-device",
                 Serial(), "--audio-socket=" + root_ + "/run/ue1.sock",
                 "--sandbox=off", "--allow-unqualified-host"}),
            kOk)
      << Err();
  const std::string path = Etc() + "/instance-3.conf";
  struct stat st {};
  ASSERT_EQ(lstat(path.c_str(), &st), 0);
  EXPECT_TRUE(S_ISREG(st.st_mode));
  EXPECT_EQ(st.st_mode & 07777, 0644u);
  EXPECT_EQ(st.st_uid, host_.host.etc_owner);
  auto loaded = dispatch::LoadActivation(host_.host, 3);
  ASSERT_TRUE(loaded && *loaded);
  EXPECT_EQ((*loaded)->user, "alice");
  EXPECT_FALSE((*loaded)->sandbox);
  EXPECT_TRUE((*loaded)->allow_unqualified_host);
  // The sync made the instance's lock files, recording the file.
  EXPECT_EQ(ReadFile(RunDir() + "/locks/instance-3.modem"),
            (*loaded)->sha256 + "\n");
  EXPECT_EQ(ReadFile(RunDir() + "/locks/instance-3.webrtc"),
            (*loaded)->sha256 + "\n");
  EXPECT_NE(Out().find("instance 3 activated for user alice"),
            std::string::npos);
  // No temporary file left.
  for (const auto& entry : fs::directory_iterator(Etc())) {
    EXPECT_EQ(entry.path().filename(), "instance-3.conf");
  }

  // Changed while stopped: replaced, synced again.
  ASSERT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(2),
                 "--audio-device=hw:CARD=Modem"}),
            kOk)
      << Err();
  loaded = dispatch::LoadActivation(host_.host, 3);
  ASSERT_TRUE(loaded && *loaded);
  EXPECT_EQ((*loaded)->mbim_device, Serial(2));
  EXPECT_EQ(ReadFile(RunDir() + "/locks/instance-3.modem"),
            (*loaded)->sha256 + "\n");
}

TEST_F(CliTest, ActivateRefusesAnInvalidActivation) {
  AsAdmin();
  // Not a user of the group; not a device path; not one ALSA card.
  for (const std::vector<std::string>& args :
       std::vector<std::vector<std::string>>{
           {"activate", "3", "--user=mallory", "--mbim-device=" + Serial(),
            "--audio-device=hw:CARD=Card0"},
           {"activate", "3", "--user=alice", "--mbim-device=/tmp/x",
            "--audio-device=hw:CARD=Card0"},
           {"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
            "--audio-device=default"}}) {
    EXPECT_EQ(Run(args), kFailed) << args[2] << " " << args[3] << " "
                                  << args[4];
    EXPECT_NE(Err().find("ERROR"), std::string::npos);
    EXPECT_FALSE(Exists(Etc() + "/instance-3.conf"));
  }
}

TEST_F(CliTest, ActivateRefusesWhileTheInstanceRuns) {
  AsAdmin();
  const std::string path = Etc() + "/instance-3.conf";
  // A native run_cvd of instance 3, and a start in flight (assemble_cvd,
  // no run_cvd yet): each is "running".
  for (const char* program : {"run_cvd", "assemble_cvd", "crosvm"}) {
    fs::remove_all(Proc());
    MakeDir(Proc(), 0755);
    fs::remove_all(Fake() + "/staged");
    ProcessOnCvd("", 4242, Common() + "/bin/" + program, 3);
    EXPECT_EQ(Run({"activate", "3", "--user=alice",
                   "--mbim-device=" + Serial(), "--audio-device=hw:CARD=Card0"}),
              kBlocked)
        << program;
    EXPECT_NE(Err().find("pid 4242"), std::string::npos) << Err();
    EXPECT_NE(Err().find("is running"), std::string::npos) << Err();
    EXPECT_NE(Err().find("Fix: stop it"), std::string::npos) << Err();
    EXPECT_FALSE(Exists(path)) << program;
    // Another instance's processes do not matter.
    EXPECT_EQ(Run({"activate", "4", "--user=alice",
                   "--mbim-device=" + Serial(2), "--audio-device=hw:CARD=Card1"}),
              kOk)
        << Err();
    ASSERT_EQ(Run({"deactivate", "4"}), kOk) << Err();
  }
  fs::remove_all(Proc());
  MakeDir(Proc(), 0755);

  // An activated instance holding its lock (its webRTC runs): refused,
  // the activation unchanged.
  ASSERT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
                 "--audio-device=hw:CARD=Card0"}),
            kOk)
      << Err();
  const std::string before = ReadFile(path);
  const int fd =
      open((RunDir() + "/locks/instance-3.webrtc").c_str(), O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(flock(fd, LOCK_EX | LOCK_NB), 0);
  EXPECT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(2),
                 "--audio-device=hw:CARD=Card0"}),
            kBlocked);
  EXPECT_NE(Err().find("instance-3.webrtc is held"), std::string::npos)
      << Err();
  EXPECT_EQ(Run({"deactivate", "3"}), kBlocked);
  close(fd);
  EXPECT_EQ(ReadFile(path), before);
  EXPECT_EQ(Run({"deactivate", "3"}), kOk) << Err();
  EXPECT_FALSE(Exists(path));
  EXPECT_FALSE(Exists(RunDir() + "/locks/instance-3.modem"));
  EXPECT_FALSE(Exists(RunDir() + "/locks/instance-3.webrtc"));
}

TEST_F(CliTest, AStoppedCvdGroupIsANoteNotARefusal) {
  AsAdmin();
  WriteFile(CvdDir() + "/lock/local-instance-3.lock", "I");
  EXPECT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
                 "--audio-device=hw:CARD=Card0"}),
            kOk)
      << Err();
  EXPECT_NE(Out().find("belongs to a cvd group"), std::string::npos)
      << Out();
}

TEST_F(CliTest, SyncFailuresUndoTheChange) {
  AsAdmin();
  // Another activation file is invalid: the sync changes nothing (1), and
  // activate puts the directory back as it was.
  WriteFile(Etc() + "/instance-9.conf", "user=alice\n");
  EXPECT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
                 "--audio-device=hw:CARD=Card0"}),
            kFailed);
  EXPECT_NE(Err().find("instance-9.conf"), std::string::npos) << Err();
  EXPECT_NE(Err().find("an activation file is invalid"), std::string::npos)
      << Err();
  EXPECT_NE(Err().find("is back as it was before this command (removed)"),
            std::string::npos)
      << Err();
  EXPECT_FALSE(Exists(Etc() + "/instance-3.conf"));
  EXPECT_EQ(Run({"sync"}), 1);
  EXPECT_NE(Err().find("sync (status 1)"), std::string::npos) << Err();
  fs::remove(Etc() + "/instance-9.conf");
  EXPECT_EQ(Run({"sync"}), kOk) << Err();
  EXPECT_NE(Out().find("the lock files match"), std::string::npos);

  // Instance 5 runs, and its activation was changed by hand since the last
  // sync: every sync refuses (2) until it stops, so activating 3 is undone
  // and its previous activation restored.
  ASSERT_EQ(Run({"activate", "5", "--user=alice", "--mbim-device=" + Serial(2),
                 "--audio-device=hw:CARD=Card5"}),
            kOk)
      << Err();
  ASSERT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
                 "--audio-device=hw:CARD=Card3"}),
            kOk)
      << Err();
  const std::string three = ReadFile(Etc() + "/instance-3.conf");
  const int fd =
      open((RunDir() + "/locks/instance-5.modem").c_str(), O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(flock(fd, LOCK_EX | LOCK_NB), 0);
  WriteFile(Etc() + "/instance-5.conf",
            ReadFile(Etc() + "/instance-5.conf") + "# changed\n");
  EXPECT_EQ(Run({"activate", "3", "--user=bob", "--mbim-device=" + Serial(),
                 "--audio-device=hw:CARD=Card3"}),
            kBlocked);
  EXPECT_NE(Err().find("a running instance blocks the change"),
            std::string::npos)
      << Err();
  EXPECT_NE(Err().find("(restored)"), std::string::npos) << Err();
  EXPECT_EQ(ReadFile(Etc() + "/instance-3.conf"), three);
  EXPECT_EQ(Run({"deactivate", "3"}), kBlocked);
  EXPECT_EQ(ReadFile(Etc() + "/instance-3.conf"), three);
  close(fd);
  EXPECT_EQ(Run({"sync"}), kOk) << Err();
}

TEST_F(CliTest, DeactivateWhatIsNotActivated) {
  AsAdmin();
  EXPECT_EQ(Run({"deactivate", "3"}), kFailed);
  EXPECT_NE(Err().find("instance 3 is not activated"), std::string::npos);
}

TEST_F(CliTest, CheckReportsTheState) {
  AsAdmin();
  EXPECT_EQ(Run({"check"}), kOk) << Err();
  EXPECT_NE(Out().find("every instance runs native"), std::string::npos);
  Activate(3);
  AsAdmin();
  EXPECT_EQ(Run({"check"}), kOk) << Err();
  EXPECT_NE(Out().find("instance 3: user alice"), std::string::npos) << Out();
  EXPECT_NE(Out().find("lock files synced"), std::string::npos) << Out();
  // Changed by hand without a sync.
  WriteFile(Etc() + "/instance-3.conf",
            ReadFile(Etc() + "/instance-3.conf") + "# edited\n");
  EXPECT_EQ(Run({"check"}), kFailed);
  EXPECT_NE(Err().find("Fix: run cvd-virtuallte sync"), std::string::npos)
      << Err();
  // The modem unplugged: a warning, not a problem.
  AsAdmin();
  ASSERT_EQ(Run({"sync"}), kOk) << Err();
  fs::remove(Serial());
  EXPECT_EQ(Run({"check"}), kOk) << Err();
  EXPECT_NE(Err().find("WARNING"), std::string::npos);
}

TEST_F(CliTest, CheckAndStatusReportTheCuttlefishLine) {
  AsAdmin();
  EXPECT_EQ(Run({"check"}), kOk) << Err();
  EXPECT_NE(Out().find("cuttlefish-base 1.57.15: within the line >= "
                       "1.57.15~, << 1.58~"),
            std::string::npos)
      << Out();
  host_.host.base_version = []() -> tl::expected<std::string, std::string> {
    return "1.59~git202612032038.b9bcd432";
  };
  EXPECT_EQ(Run({"check"}), kFailed);
  EXPECT_NE(Err().find("cuttlefish-base 1.59~git202612032038.b9bcd432 is "
                       "installed, outside"),
            std::string::npos)
      << Err();
  EXPECT_NE(Err().find("allow_unqualified_host does not apply"),
            std::string::npos);
  host_.host.base_version = []() -> tl::expected<std::string, std::string> {
    return tl::unexpected(std::string("dpkg-query failed"));
  };
  EXPECT_EQ(Run({"check"}), kFailed);
  EXPECT_NE(Err().find("cannot be determined (dpkg-query failed)"),
            std::string::npos)
      << Err();

  Group(3);
  WriteFile(Fake() + "/fleet.json", FleetJson("virtuallte_3", 3, "Running"));
  EXPECT_EQ(Run({"status"}), kFailed);
  EXPECT_NE(Err().find("cannot be determined"), std::string::npos) << Err();
  host_.host.base_version = host_.farm.base_version;
  EXPECT_EQ(Run({"status"}), kOk) << Err();
  EXPECT_EQ(Out().find("cuttlefish-base 1.57.15: within the line"), 0u)
      << Out();
}

// ------------------------------------------------------------- create

TEST_F(CliTest, CreateMakesTheFarmAndTheGroup) {
  Activate(3);
  FakeCreateMakesGroup(3);
  ASSERT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--nostart"}),
            kOk)
      << Err();
  const std::string farm = Canonical(Base() + "/artifacts/host_tools");
  EXPECT_EQ(fs::path(farm).parent_path().string(), Farms());
  EXPECT_TRUE(Exists(farm + "/.cfvl/farm.json"));
  EXPECT_EQ(Calls(), "fleet\n--group_name=virtuallte_3 create --nostart "
                     "--host_path=" + farm + " --product_path=" + Product() +
                         " --instance_nums=3\n");
  EXPECT_EQ(Calls().find("MARKER-SET"), std::string::npos);
  EXPECT_TRUE(Exists(Farms() + "/.lock"));
  EXPECT_NE(Out().find("created group virtuallte_3"), std::string::npos);
  // The farm verifies, and gc keeps it: the group links it.
  EXPECT_TRUE(farm::VerifyExistingFarm(host_.farm, farm));
  EXPECT_EQ(Run({"gc"}), kOk) << Err();
  EXPECT_TRUE(Exists(farm));
}

TEST_F(CliTest, CreateHoldsTheFarmsLockUntilCvdCreateReturns) {
  Activate(3);
  FakeCreateMakesGroup(3);
  // While cvd create runs, gc finds the farms directory held (exit 3).
  const std::string gc_status = Fake() + "/gc-during-create";
  WriteFile(Fake() + "/on-create",
            ReadFile(Fake() + "/on-create") +
                "flock -n -x '" + Farms() + "/.lock' true; echo $? > '" +
                gc_status + "'\n",
            0755);
  ASSERT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--nostart"}),
            kOk)
      << Err();
  EXPECT_EQ(ReadFile(gc_status), "1\n");
  // Released afterwards.
  const int fd = open((Farms() + "/.lock").c_str(), O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  EXPECT_EQ(flock(fd, LOCK_EX | LOCK_NB), 0);
  close(fd);
}

TEST_F(CliTest, CreateRefusals) {
  const std::vector<std::string> create = {
      "create", "3", "--host-tools=" + Tools(), "--product-path=" + Product(),
      "--nostart"};
  // Not activated.
  EXPECT_EQ(Run(create), kFailed);
  EXPECT_NE(Err().find("instance 3 is not activated"), std::string::npos)
      << Err();
  EXPECT_NE(Err().find("cvd-virtuallte activate 3 --user=alice"),
            std::string::npos);
  // Activated for someone else.
  AsAdmin();
  ASSERT_EQ(Run({"activate", "3", "--user=bob", "--mbim-device=" + Serial(),
                 "--audio-device=hw:CARD=Card0"}),
            kOk)
      << Err();
  AsUser();
  EXPECT_EQ(Run(create), kFailed);
  EXPECT_NE(Err().find("activated for user bob"), std::string::npos)
      << Err();
  // Not synced since it changed.
  Activate(3);
  WriteFile(Etc() + "/instance-3.conf",
            ReadFile(Etc() + "/instance-3.conf") + "# edited\n");
  EXPECT_EQ(Run(create), kFailed);
  EXPECT_NE(Err().find("changed since the last sync"), std::string::npos)
      << Err();
  AsAdmin();
  ASSERT_EQ(Run({"sync"}), kOk) << Err();
  AsUser();
  // Host tools that are the images' directory, or hold images.
  EXPECT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Tools()}),
            kFailed);
  EXPECT_NE(Err().find("overlap"), std::string::npos) << Err();
  WriteFile(Tools() + "/super.img", "image");
  EXPECT_EQ(Run(create), kFailed);
  EXPECT_NE(Err().find("holds super.img"), std::string::npos) << Err();
  fs::remove(Tools() + "/super.img");
  // Refused flags: nothing runs.
  EXPECT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--host_substitutions=all"}),
            kUsage);
  EXPECT_EQ(Calls(), "");
  // A group of that name exists.
  WriteFile(Fake() + "/fleet.json", FleetJson("virtuallte_3", 3, "Stopped"));
  EXPECT_EQ(Run(create), kFailed);
  EXPECT_NE(Err().find("already has group virtuallte_3"), std::string::npos)
      << Err();
  // Another user's group holds the number.
  WriteFile(Fake() + "/fleet.json", "{\"groups\": []}");
  WriteFile(CvdDir() + "/lock/local-instance-3.lock", "I");
  EXPECT_EQ(Run(create), kFailed);
  EXPECT_NE(Err().find("already belongs to a cvd group"), std::string::npos)
      << Err();
  // cvd fleet fails.
  fs::remove(CvdDir() + "/lock/local-instance-3.lock");
  WriteFile(Fake() + "/fleet.status", "255");
  EXPECT_EQ(Run(create), kFailed);
  EXPECT_NE(Err().find("cvd fleet failed"), std::string::npos) << Err();
  EXPECT_EQ(Calls().find("create"), std::string::npos);
  // No farm was made.
  if (Exists(Farms())) {
    for (const auto& entry : fs::directory_iterator(Farms())) {
      EXPECT_EQ(entry.path().filename(), ".lock");
    }
  }
}

// ------------------------------------------- start and its checks

TEST_F(CliTest, StartRunsCvdBetweenTheChecks) {
  const std::string farm = Group(3);
  ProcessOnCvd("start", 4300, Prefix() + "/bin/modem_simulator", 3);
  EXPECT_EQ(Run({"start", "3", "--cpus=4"}), kOk) << Err();
  EXPECT_EQ(Calls(), "fleet\n--group_name=virtuallte_3 start "
                     "--enable_audio=true --modem_simulator_count=1 "
                     "--cpus=4\n");
  EXPECT_EQ(Calls().find("stop"), std::string::npos);
}

TEST_F(CliTest, StartStopsAnInstanceThatRunsNative) {
  Group(3);
  // The official modem runs for activated instance 3 (both entries were
  // relinked): detect-native exits 4, the group is stopped.
  ProcessOnCvd("start", 4301, Common() + "/bin/modem_simulator", 3);
  EXPECT_EQ(Run({"start", "3"}), kNative);
  EXPECT_NE(Err().find("running native"), std::string::npos) << Err();
  EXPECT_NE(Calls().find("--group_name=virtuallte_3 stop\n"),
            std::string::npos)
      << Calls();
}

TEST_F(CliTest, StartDoesNotStopForInFlightUnknownOrFailedStarts) {
  Group(3);
  // A dispatcher still in flight, and a program of unknown origin: shown,
  // never a reason to stop.
  ProcessOnCvd("", 4302, Prefix() + "/dispatch/webRTC", 3);
  ProcessOnCvd("", 4303, root_ + "/elsewhere/modem_simulator", 3);
  EXPECT_EQ(Run({"start", "3"}), kOk) << Err();
  EXPECT_NE(Out().find("starting or failing"), std::string::npos) << Out();
  EXPECT_EQ(Calls().find("stop"), std::string::npos) << Calls();
  // cvd start fails: reported, the checks still run, nothing stopped.
  ClearCalls();
  WriteFile(Fake() + "/start.status", "7");
  EXPECT_EQ(Run({"start", "3"}), kFailed);
  EXPECT_NE(Err().find("cvd start failed (exit 7"), std::string::npos)
      << Err();
  EXPECT_EQ(Calls().find("stop"), std::string::npos) << Calls();
}

// After an upgrade (here: cuttlefish-base reinstalled), a stopped group's
// farm is refreshed in place before cvd starts it: same path, new
// contents, the group kept.
TEST_F(CliTest, StartRefreshesTheStaleFarmOfAStoppedGroup) {
  const std::string farm = Group(3);
  const std::string official = Common() + "/bin/modem_simulator";
  Copy(official, official + ".new");
  fs::rename(official + ".new", official);
  ASSERT_FALSE(farm::VerifyExistingFarm(host_.farm, farm));
  EXPECT_EQ(Run({"start", "3"}), kOk) << Err();
  EXPECT_NE(Out().find("refreshed the farm " + farm), std::string::npos)
      << Out();
  EXPECT_NE(Calls().find("start"), std::string::npos) << Calls();
  EXPECT_TRUE(farm::VerifyExistingFarm(host_.farm, farm));
  EXPECT_EQ(Canonical(Base() + "/artifacts/host_tools"), farm);
}

TEST_F(CliTest, StartRefusesAStaleFarmOfARunningGroup) {
  Group(3);
  WriteFile(Fake() + "/fleet.json", FleetJson("virtuallte_3", 3, "Running"));
  const std::string official = Common() + "/bin/modem_simulator";
  Copy(official, official + ".new");
  fs::rename(official + ".new", official);
  EXPECT_EQ(Run({"start", "3"}), kFailed);
  EXPECT_NE(Err().find("the group runs"), std::string::npos) << Err();
  EXPECT_NE(Err().find("cvd-virtuallte refresh 3"), std::string::npos)
      << Err();
  EXPECT_EQ(Calls(), "fleet\n");
}

// restart and powerwash never stop a running group for a stale farm: they
// refuse, as start does, and the group keeps running.
class CliRefreshTest : public CliTest,
                       public ::testing::WithParamInterface<const char*> {
 protected:
  void MakeStale() {
    const std::string official = Common() + "/bin/webRTC";
    Copy(official, official + ".new");
    fs::rename(official + ".new", official);
  }
};

TEST_P(CliRefreshTest, ARunningGroupWithAStaleFarmIsRefusedNotStopped) {
  const char* command = GetParam();
  const std::string farm = Group(3);
  WriteFile(Fake() + "/fleet.json", FleetJson("virtuallte_3", 3, "Running"));
  MakeStale();
  ClearCalls();
  EXPECT_EQ(Run({command, "3"}), kFailed) << command;
  EXPECT_NE(Err().find("the group runs: refusing to " + std::string(command)),
            std::string::npos)
      << Err();
  EXPECT_NE(Err().find("then cvd-virtuallte start 3"), std::string::npos)
      << Err();
  EXPECT_EQ(Calls(), "fleet\n") << "nothing stopped";
  EXPECT_FALSE(farm::VerifyExistingFarm(host_.farm, farm));
}

// A stopped group: refreshed, then started (and powerwashed: cvd's
// powerwash needs the running launcher). Nothing is stopped.
TEST_P(CliRefreshTest, AStoppedGroupIsRefreshedThenStarted) {
  const char* command = GetParam();
  const std::string farm = Group(3);
  MakeStale();
  ClearCalls();
  EXPECT_EQ(Run({command, "3"}), kOk) << command << Err();
  const std::string calls = Calls();
  EXPECT_EQ(calls.find(" stop"), std::string::npos) << calls;
  EXPECT_NE(calls.find(" start"), std::string::npos) << calls;
  EXPECT_EQ(calls.find(" powerwash") != std::string::npos,
            std::string(command) == "powerwash")
      << calls;
  EXPECT_TRUE(farm::VerifyExistingFarm(host_.farm, farm)) << command;
}

INSTANTIATE_TEST_SUITE_P(Commands, CliRefreshTest,
                         ::testing::Values("restart", "powerwash"));

// Every check that can refuse runs before the farm changes.
TEST_F(CliTest, AnActivationThatCannotStartIsRefusedBeforeTheRefresh) {
  const std::string farm = Group(3);
  const std::string official = Common() + "/bin/modem_simulator";
  Copy(official, official + ".new");
  fs::rename(official + ".new", official);
  const std::string json = ReadFile(farm + "/.cfvl/farm.json");
  fs::remove(Etc() + "/instance-3.conf");
  for (const char* command : {"start", "restart", "powerwash"}) {
    ClearCalls();
    EXPECT_EQ(Run({command, "3"}), kFailed) << command;
    EXPECT_NE(Err().find("was not refreshed"), std::string::npos) << Err();
    EXPECT_EQ(Calls(), "fleet\n") << command;
    EXPECT_EQ(ReadFile(farm + "/.cfvl/farm.json"), json) << command;
  }
}

TEST_F(CliTest, AFileSystemThatCannotExchangeIsRefusedBeforeTheRefresh) {
  const std::string farm = Group(3);
  const std::string official = Common() + "/bin/modem_simulator";
  Copy(official, official + ".new");
  fs::rename(official + ".new", official);
  const std::string json = ReadFile(farm + "/.cfvl/farm.json");
  host_.farm.exchange = [](int, const char*, const char*) {
    errno = EINVAL;  // as NFS
    return -1;
  };
  EXPECT_EQ(Run({"start", "3"}), kFailed);
  EXPECT_NE(Err().find("cannot exchange two directories atomically"),
            std::string::npos)
      << Err();
  EXPECT_NE(Err().find("the farm was not changed"), std::string::npos);
  EXPECT_EQ(Calls().find(" start"), std::string::npos) << Calls();
  EXPECT_EQ(Calls().find(" stop"), std::string::npos) << Calls();
  EXPECT_EQ(ReadFile(farm + "/.cfvl/farm.json"), json);
  for (const auto& entry :
       fs::directory_iterator(fs::path(farm).parent_path())) {
    const std::string name = entry.path().filename().string();
    EXPECT_NE(name.rfind(".probe-", 0), 0u) << name;
    EXPECT_NE(name.rfind(".tmp-", 0), 0u) << name;
  }
}

// cvd-virtuallte refresh: only a stopped group, fail closed.
TEST_F(CliTest, RefreshNeedsTheWholeGroupStopped) {
  const std::string farm = Group(3);
  const std::string official = Common() + "/bin/modem_simulator";
  Copy(official, official + ".new");
  fs::rename(official + ".new", official);
  // cvd fleet: running.
  WriteFile(Fake() + "/fleet.json", FleetJson("virtuallte_3", 3, "Running"));
  EXPECT_EQ(Run({"refresh", "3"}), kFailed);
  EXPECT_NE(Err().find("cvd fleet shows it running"), std::string::npos)
      << Err();
  // Stopped for cvd, but a process of the instance still runs.
  WriteFile(Fake() + "/fleet.json", FleetJson("virtuallte_3", 3, "Stopped"));
  ProcessOnCvd("", 4401, root_ + "/elsewhere/crosvm", 3);
  EXPECT_EQ(Run({"refresh", "--group=virtuallte_3"}), kFailed);
  EXPECT_NE(Err().find("still runs"), std::string::npos) << Err();
  EXPECT_FALSE(farm::VerifyExistingFarm(host_.farm, farm));
  // Stopped: refreshed, then current.
  fs::remove_all(Proc() + "/4401");
  EXPECT_EQ(Run({"refresh", "3"}), kOk) << Err();
  EXPECT_NE(Out().find("refreshed the farm " + farm), std::string::npos);
  EXPECT_TRUE(farm::VerifyExistingFarm(host_.farm, farm));
  EXPECT_EQ(Run({"refresh", "3"}), kOk) << Err();
  EXPECT_NE(Out().find("is already current"), std::string::npos) << Out();
  EXPECT_EQ(Run({"refresh"}), kUsage);
  EXPECT_EQ(Run({"stop"}), kUsage);  // no argument: usage, not a crash
  EXPECT_EQ(Run({"remove"}), kUsage);
  EXPECT_EQ(Run({"refresh", "--group=other_3"}), kUsage);
}

// One of the user's own non-dumpable processes (its environ and exe
// cannot be read; its comm and cmdline can): sshd's session process or
// ssh-agent is a note, never a refusal; one that could be a program of the
// group, by its comm, argv[0] or nothing at all, is still refused.
TEST_F(CliTest, RefreshIgnoresUnrelatedUnreadableOwnProcesses) {
  const std::string farm = Group(3);
  const std::string official = Common() + "/bin/modem_simulator";
  Copy(official, official + ".new");
  fs::rename(official + ".new", official);
  WriteFile(Fake() + "/fleet.json", FleetJson("virtuallte_3", 3, "Stopped"));
  auto unreadable = [&](long pid, const std::string& comm,
                        const std::string& cmdline) {
    const std::string base = Proc() + "/" + std::to_string(pid);
    MakeDir(base, 0755);
    // This user's, by its real uid (a non-dumpable process's directory is
    // root's); no environ: it cannot be read.
    const std::string uid = std::to_string(geteuid());
    WriteFile(base + "/status", "Name:\t" + comm + "\nUmask:\t0022\nUid:\t" +
                                    uid + "\t" + uid + "\t" + uid + "\t" +
                                    uid + "\n");
    if (!comm.empty()) {
      WriteFile(base + "/comm", comm + "\n");
    }
    if (!cmdline.empty()) {
      WriteFile(base + "/cmdline", cmdline);
    }
    return base;
  };
  // A non-dumpable modem (named by its comm): refused.
  std::string base = unreadable(4501, "modem_simulator", "");
  EXPECT_EQ(Run({"refresh", "3"}), kFailed);
  EXPECT_NE(Err().find("1 of this user's processes could not be read"),
            std::string::npos)
      << Err();
  fs::remove_all(base);
  // A longer name, cut to 15 characters in comm: refused.
  base = unreadable(4506, "cvd_internal_st", "");
  EXPECT_EQ(Run({"refresh", "3"}), kFailed);
  fs::remove_all(base);
  // A program started from the farm, whatever its name: refused.
  base = unreadable(4502, "renamed",
                    farm + "/bin/other" + std::string("\0--x\0", 5));
  EXPECT_EQ(Run({"refresh", "3"}), kFailed);
  fs::remove_all(base);
  // Nothing identifies it: refused.
  base = unreadable(4503, "", "");
  EXPECT_EQ(Run({"refresh", "3"}), kFailed);
  EXPECT_FALSE(farm::VerifyExistingFarm(host_.farm, farm));
  fs::remove_all(base);
  // sshd's session process and ssh-agent: a note, and refreshed.
  unreadable(4504, "sshd-session",
             std::string("sshd-session: alice@pts/0\0", 26));
  unreadable(4505, "ssh-agent", std::string("/usr/bin/ssh-agent\0", 19));
  EXPECT_EQ(Run({"refresh", "3"}), kOk) << Err();
  EXPECT_NE(Out().find("note: 2 of this user's processes could not be read"),
            std::string::npos)
      << Out();
  EXPECT_NE(Out().find("(sshd-session)"), std::string::npos) << Out();
  EXPECT_NE(Out().find("refreshed the farm " + farm), std::string::npos)
      << Out();
  EXPECT_TRUE(farm::VerifyExistingFarm(host_.farm, farm));
}

TEST_F(CliTest, StartRefusesARelinkedDispatcher) {
  const std::string farm = Group(3);
  // What --host_substitutions=bin/webRTC leaves.
  fs::remove(farm + "/bin/webRTC");
  fs::create_symlink(Common() + "/bin/webRTC", farm + "/bin/webRTC");
  EXPECT_EQ(Run({"start", "3"}), kFailed);
  EXPECT_NE(Err().find("bin/webRTC"), std::string::npos) << Err();
  EXPECT_EQ(Calls(), "fleet\n");
}

TEST_F(CliTest, AFarmChangedDuringStartIsReportedNotStopped) {
  const std::string farm = Group(3);
  // cvd relinks an entry while it starts the group.
  WriteFile(Fake() + "/on-start",
            "#!/bin/sh\nrm '" + farm + "/bin/webRTC'\nln -s '" + Common() +
                "/bin/webRTC' '" + farm + "/bin/webRTC'\n",
            0755);
  EXPECT_EQ(Run({"start", "3"}), kFailed);
  EXPECT_NE(Err().find("after cvd start, the farm"), std::string::npos)
      << Err();
  EXPECT_NE(Err().find("was not stopped"), std::string::npos) << Err();
  EXPECT_EQ(Calls().find(" stop"), std::string::npos) << Calls();
}

TEST_F(CliTest, CreateStartsThroughTheSameChecks) {
  Activate(3);
  FakeCreateMakesGroup(3);
  ProcessOnCvd("start", 4304, Common() + "/bin/webRTC", 3);
  EXPECT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--memory_mb=4096"}),
            kNative);
  const std::string calls = Calls();
  EXPECT_NE(calls.find("create --nostart"), std::string::npos) << calls;
  EXPECT_NE(calls.find("--group_name=virtuallte_3 start --enable_audio=true "
                       "--modem_simulator_count=1 --memory_mb=4096\n"),
            std::string::npos)
      << calls;
  EXPECT_NE(calls.find("--group_name=virtuallte_3 stop\n"), std::string::npos)
      << calls;
}

TEST_F(CliTest, RestartAndPowerwashSelectTheInstance) {
  Group(3);
  for (const char* command : {"restart", "powerwash"}) {
    ClearCalls();
    EXPECT_EQ(Run({command, "3", "--boot_timeout=600"}), kOk) << Err();
    EXPECT_EQ(Calls(), "fleet\n--group_name=virtuallte_3 --instance_name=3 " +
                           std::string(command) + " --boot_timeout=600\n");
  }
  EXPECT_EQ(Run({"restart", "3", "--cpus=2"}), kUsage);
}

TEST_F(CliTest, StartNeedsTheGroupAndTheActivation) {
  Activate(3);
  EXPECT_EQ(Run({"start", "3"}), kFailed);
  EXPECT_NE(Err().find("no VirtualLTE group for instance 3"),
            std::string::npos)
      << Err();
  // A group of that name that cvd-virtuallte did not make.
  WriteFile(Fake() + "/fleet.json", FleetJson("virtuallte_3", 4, "Stopped"));
  EXPECT_EQ(Run({"start", "3"}), kFailed);
  EXPECT_NE(Err().find("must have exactly instance 3"), std::string::npos)
      << Err();
}

// ------------------------------------------------- stop, remove, gc, status

TEST_F(CliTest, StopAndRemoveThenGc) {
  const std::string farm = Group(3);
  EXPECT_EQ(Run({"stop", "3", "--wait_for_launcher_seconds=5"}), kOk)
      << Err();
  EXPECT_EQ(Calls(), "fleet\n--group_name=virtuallte_3 stop "
                     "--wait_for_launcher_seconds=5\n");
  EXPECT_EQ(Run({"stop", "3", "--host_substitutions=all"}), kUsage);
  ClearCalls();
  WriteFile(Fake() + "/on-rm",
            "#!/bin/sh\nrm -rf '" + Base() + "'\necho '{\"groups\": []}' > '" +
                Fake() + "/fleet.json'\n",
            0755);
  EXPECT_EQ(Run({"remove", "3"}), kOk) << Err();
  EXPECT_EQ(Calls(), "fleet\n--group_name=virtuallte_3 rm\n");
  EXPECT_NE(Out().find("gc: removed farm"), std::string::npos) << Out();
  EXPECT_FALSE(Exists(farm));
  EXPECT_EQ(Run({"remove", "3"}), kFailed);
  EXPECT_NE(Err().find("no group virtuallte_3"), std::string::npos);
}

TEST_F(CliTest, GcBusy) {
  MakeDir(Farms(), 0700);
  const int fd = open((Farms() + "/.lock").c_str(),
                      O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(flock(fd, LOCK_SH), 0);
  EXPECT_EQ(Run({"gc"}), 3);
  EXPECT_NE(Out().find("gc skipped"), std::string::npos);
  close(fd);
  EXPECT_EQ(Run({"gc"}), kOk) << Err();
}

TEST_F(CliTest, StatusShowsVerifyDetectorAndLocks) {
  Group(3);
  WriteFile(Fake() + "/fleet.json", FleetJson("virtuallte_3", 3, "Running"));
  ProcessOnCvd("", 4305, Prefix() + "/dispatch/modem_simulator", 3);
  EXPECT_EQ(Run({"status"}), kOk) << Err();
  EXPECT_NE(Out().find("virtuallte_3: instance 3 Running"), std::string::npos)
      << Out();
  EXPECT_NE(Out().find("farm verified"), std::string::npos) << Out();
  EXPECT_NE(Out().find("synced"), std::string::npos) << Out();
  EXPECT_NE(Out().find("starting or failing"), std::string::npos) << Out();
  EXPECT_NE(Out().find("instance locks: modem free, webRTC free"),
            std::string::npos)
      << Out();
  // An unreadable process: undetermined, shown, not native.
  MakeDir(Proc() + "/4306", 0755);
  Symlink(Common() + "/bin/webRTC", Proc() + "/4306/exe");
  EXPECT_EQ(Run({"status", "3"}), kOk) << Err();
  EXPECT_NE(Out().find("undetermined (1 processes unreadable)"),
            std::string::npos)
      << Out();
  // The official program runs for it: native, exit 4, nothing stopped.
  ProcessOnCvd("", 4307, Common() + "/bin/modem_simulator", 3);
  ClearCalls();
  EXPECT_EQ(Run({"status"}), kNative);
  EXPECT_NE(Err().find("running native"), std::string::npos) << Err();
  EXPECT_EQ(Calls(), "fleet\n");
  // Held instance lock.
  fs::remove_all(Proc() + "/4307");
  const int fd =
      open((RunDir() + "/locks/instance-3.modem").c_str(), O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(flock(fd, LOCK_EX | LOCK_NB), 0);
  EXPECT_EQ(Run({"status", "3"}), kOk) << Err();
  EXPECT_NE(Out().find("modem held"), std::string::npos) << Out();
  close(fd);
  // Other instance numbers, other groups: not listed.
  EXPECT_EQ(Run({"status", "4"}), kOk);
  EXPECT_NE(Out().find("no VirtualLTE group for instance 4"),
            std::string::npos);
}

TEST_F(CliTest, StatusReportsAStaleFarm) {
  Group(3);
  const std::string official = Common() + "/bin/webRTC";
  Copy(official, official + ".new");
  fs::rename(official + ".new", official);
  EXPECT_EQ(Run({"status"}), kFailed);
  EXPECT_NE(Err().find("farm built for another cuttlefish-base"),
            std::string::npos)
      << Err();
}

// ------------------------------------ cvd's instance locks, read safely

TEST_F(CliTest, CvdLockIsReadWithoutFollowingAnything) {
  const std::string lock = CvdDir() + "/lock/local-instance-3.lock";
  EXPECT_EQ(ReadCvdInstanceLock(host_, 3).state, CvdLock::State::kAbsent);
  WriteFile(lock, "N");
  EXPECT_EQ(ReadCvdInstanceLock(host_, 3).state, CvdLock::State::kFree);
  WriteFile(lock, "I");
  const CvdLock in_use = ReadCvdInstanceLock(host_, 3);
  EXPECT_EQ(in_use.state, CvdLock::State::kInUse);
  EXPECT_EQ(in_use.path, lock);
  fs::remove(lock);

  // A link to a character device: never followed, so the device is never
  // opened.
  Symlink("/dev/zero", lock);
  CvdLock planted = ReadCvdInstanceLock(host_, 3);
  EXPECT_EQ(planted.state, CvdLock::State::kUnusable);
  EXPECT_NE(planted.detail.find("symbolic link"), std::string::npos)
      << planted.detail;
  fs::remove(lock);
  // A FIFO: not opened (an open for reading would wait for a writer).
  ASSERT_EQ(mkfifo(lock.c_str(), 0666), 0);
  planted = ReadCvdInstanceLock(host_, 3);
  EXPECT_EQ(planted.state, CvdLock::State::kUnusable);
  EXPECT_NE(planted.detail.find("not a regular file"), std::string::npos)
      << planted.detail;
  // A directory, likewise.
  fs::remove(lock);
  MakeDir(lock, 0755);
  EXPECT_EQ(ReadCvdInstanceLock(host_, 3).state, CvdLock::State::kUnusable);
}

TEST_F(CliTest, APlantedCvdLockNeitherBlocksNorFoolsTheAdministrator) {
  const std::string lock = CvdDir() + "/lock/local-instance-3.lock";
  for (int kind = 0; kind < 2; ++kind) {
    fs::remove_all(lock);
    if (kind == 0) {
      Symlink("/dev/zero", lock);
    } else {
      ASSERT_EQ(mkfifo(lock.c_str(), 0666), 0);
    }
    AsAdmin();
    EXPECT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
                   "--audio-device=hw:CARD=Card0"}),
              kOk)
        << Err();
    EXPECT_NE(Out().find("was not read"), std::string::npos) << Out();
    // The user's create refuses: cvd would fail on it too.
    AsUser();
    EXPECT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                   "--product-path=" + Product(), "--nostart"}),
              kFailed);
    EXPECT_NE(Err().find("is unusable"), std::string::npos) << Err();
    EXPECT_EQ(Calls().find("create"), std::string::npos) << Calls();
    AsAdmin();
    ASSERT_EQ(Run({"deactivate", "3"}), kOk) << Err();
  }
}

// --------------------------------------------- When cvd fleet fails

void FleetFails(const std::string& fake) {
  WriteFile(fake + "/fleet.status", "255");
  WriteFile(fake + "/on-fleet",
            "#!/bin/sh\necho 'cvd log line' >&2\n"
            "echo 'Failed to get status of group virtuallte_9' >&2\n",
            0755);
}

TEST_F(CliTest, StopAndRemoveWorkWithoutCvdFleet) {
  const std::string farm = Group(3);
  FleetFails(Fake());
  EXPECT_EQ(Run({"stop", "3"}), kOk) << Err();
  EXPECT_NE(Err().find("cvd fleet failed (exit 255)"), std::string::npos)
      << Err();
  EXPECT_NE(Err().find("Failed to get status of group virtuallte_9"),
            std::string::npos)
      << Err();
  EXPECT_NE(Calls().find("--group_name=virtuallte_3 stop\n"),
            std::string::npos)
      << Calls();
  // An explicit group name, any group of this user.
  ClearCalls();
  EXPECT_EQ(Run({"stop", "--group=old_group", "--wait_for_launcher_seconds=3"}),
            kOk)
      << Err();
  EXPECT_NE(Calls().find("--group_name=old_group stop "
                         "--wait_for_launcher_seconds=3\n"),
            std::string::npos)
      << Calls();
  EXPECT_EQ(Run({"stop", "--group", "bad-name"}), kUsage);
  EXPECT_EQ(Run({"remove", "--group=x", "--cpus=1"}), kUsage);
  // remove, then gc, without fleet.
  ClearCalls();
  WriteFile(Fake() + "/on-rm", "#!/bin/sh\nrm -rf '" + Base() + "'\n", 0755);
  EXPECT_EQ(Run({"remove", "--group", "virtuallte_3"}), kOk) << Err();
  EXPECT_NE(Calls().find("--group_name=virtuallte_3 rm\n"), std::string::npos)
      << Calls();
  EXPECT_FALSE(Exists(farm));
}

TEST_F(CliTest, StatusWithoutCvdFleetShowsOurOwnState) {
  const std::string farm = Group(3);
  FleetFails(Fake());
  EXPECT_EQ(Run({"status"}), kFailed);
  EXPECT_NE(Err().find("cvd fleet failed (exit 255): cvd log line"),
            std::string::npos)
      << Err();
  EXPECT_NE(Out().find("instance 3 (activated for alice)"), std::string::npos)
      << Out();
  EXPECT_NE(Out().find("activation: " + Etc() + "/instance-3.conf, synced"),
            std::string::npos)
      << Out();
  EXPECT_NE(Out().find("instance locks: modem free, webRTC free"),
            std::string::npos)
      << Out();
  EXPECT_NE(Out().find("farm " + farm + ", verified"), std::string::npos)
      << Out();
  // Native under activation is still found.
  ProcessOnCvd("", 4401, Common() + "/bin/modem_simulator", 3);
  EXPECT_EQ(Run({"status", "3"}), kNative);
  EXPECT_NE(Err().find("running native"), std::string::npos) << Err();
  // start fails closed.
  ClearCalls();
  EXPECT_EQ(Run({"start", "3"}), kFailed);
  EXPECT_EQ(Calls(), "fleet\n");
}

// ------------------------------------------------- Host tools from cvd fetch

TEST_F(CliTest, CreateTakesTheDirectoryCvdFetchMade) {
  // What cvd fetch --host_package_build writes besides the host package.
  WriteFile(Tools() + "/fetcher_config.json", "{\"cvd_files\": {}}\n");
  WriteFile(Tools() + "/fetch.log", "fetching\n");
  MakeDir(Tools() + "/otatools", 0777);
  MakeDir(Tools() + "/test_suites", 0777);
  Activate(3);
  FakeCreateMakesGroup(3);
  ASSERT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--nostart"}),
            kOk)
      << Err();
  const std::string farm = Canonical(Base() + "/artifacts/host_tools");
  for (const char* name :
       {"fetcher_config.json", "fetch.log", "otatools", "test_suites"}) {
    EXPECT_FALSE(Exists(farm + "/" + name)) << name;
  }
  EXPECT_TRUE(Exists(farm + "/bin/run_cvd"));
  // fetch's own files may change or go: the farm still verifies.
  WriteFile(Tools() + "/fetch.log", "fetching again\n");
  fs::remove(Tools() + "/fetcher_config.json");
  EXPECT_TRUE(farm::VerifyExistingFarm(host_.farm, farm));
}

TEST_F(CliTest, CreateRefusesAnUnexpandedTilde) {
  Activate(3);
  EXPECT_EQ(Run({"create", "3", "--host-tools=~/fetched/host",
                 "--product-path=" + Product(), "--nostart"}),
            kFailed);
  EXPECT_NE(Err().find("does not expand"), std::string::npos) << Err();
  EXPECT_NE(Err().find("$HOME"), std::string::npos) << Err();
  EXPECT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=~/images", "--nostart"}),
            kFailed);
  EXPECT_EQ(Calls(), "");
}

TEST_F(CliTest, CreateNostartTakesNoLaunchFlag) {
  Activate(3);
  EXPECT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--nostart",
                 "--memory_mb=8192"}),
            kUsage);
  EXPECT_NE(Err().find("give them to cvd-virtuallte start"),
            std::string::npos)
      << Err();
  EXPECT_EQ(Calls(), "");
}

// ------------------------------------------------------------ Call audio

TEST_F(CliTest, ActivateRequiresAStableAlsaName) {
  AsAdmin();
  for (const char* name : {"hw:2", "hw:2,0", "plughw:1,0", "hw:Modem",
                           "hw:CARD=2", "hw:CARD=2,DEV=0", "hw:CARD=Modem,0",
                           "hw:CARD=Modem,DEV=", "hw:CARD=a/b", "default"}) {
    EXPECT_EQ(Run({"activate", "3", "--user=alice",
                   "--mbim-device=" + Serial(),
                   std::string("--audio-device=") + name}),
              kFailed)
        << name;
    EXPECT_NE(Err().find("hw:CARD=<id>,DEV=<n>"), std::string::npos)
        << name << ": " << Err();
    EXPECT_FALSE(Exists(Etc() + "/instance-3.conf")) << name;
  }
  for (const char* name : {"hw:CARD=Modem", "hw:CARD=Modem_1,DEV=0",
                           "plughw:CARD=VirtualLTE,DEV=1"}) {
    EXPECT_EQ(Run({"activate", "3", "--user=alice",
                   "--mbim-device=" + Serial(),
                   std::string("--audio-device=") + name}),
              kOk)
        << name << ": " << Err();
  }
  // A numeric name written by hand: check reports it.
  WriteFile(Etc() + "/instance-3.conf",
            "user=alice\nmbim_device=" + Serial() + "\naudio_device=hw:2,0\n");
  ASSERT_EQ(Run({"sync"}), kOk) << Err();
  EXPECT_EQ(Run({"check"}), kFailed);
  EXPECT_NE(Err().find("does not name its card as CARD=<id>"),
            std::string::npos)
      << Err();
}

TEST_F(CliTest, StartNeedsAccessToTheSoundCard) {
  // Card 2, id Modem, as /proc/asound shows it, on modem 1's USB device.
  PlugCard(2, "Modem", 1);
  AsAdmin();
  ASSERT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
                 "--audio-device=hw:CARD=Modem,DEV=0"}),
            kOk)
      << Err();
  AsUser();
  FakeCreateMakesGroup(3);
  // Absent device node: a warning only.
  ASSERT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--nostart"}),
            kOk)
      << Err();
  EXPECT_NE(Err().find("snd/controlC2"), std::string::npos) << Err();
  // Not accessible to this user: refused before cvd runs.
  WriteFile(Dev() + "/snd/controlC2", "", 0000);
  ClearCalls();
  EXPECT_EQ(Run({"start", "3"}), kFailed);
  EXPECT_NE(Err().find("cannot open " + Dev() + "/snd/controlC2"),
            std::string::npos)
      << Err();
  EXPECT_NE(Err().find("usermod -aG"), std::string::npos) << Err();
  EXPECT_EQ(Calls(), "fleet\n");
  // Accessible: started.
  chmod((Dev() + "/snd/controlC2").c_str(), 0660);
  EXPECT_EQ(Run({"start", "3"}), kOk) << Err();
}

TEST_F(CliTest, StartNeedsAccessToTheAudioSocket) {
  const std::string socket = root_ + "/run/ue1.sock";
  AsAdmin();
  ASSERT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
                 "--audio-socket=" + socket}),
            kOk)
      << Err();
  AsUser();
  FakeCreateMakesGroup(3);
  WriteFile(socket, "", 0000);
  EXPECT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--nostart"}),
            kFailed);
  EXPECT_NE(Err().find("cannot open " + socket), std::string::npos) << Err();
  EXPECT_NE(Err().find("audio_socket_mode"), std::string::npos) << Err();
  EXPECT_EQ(Calls().find("create"), std::string::npos) << Calls();
}

// An instance's call audio must be its own UE's: activate and check refuse
// another modem's sound card, and a socket in a directory others can write.
TEST_F(CliTest, ActivateRefusesAnotherModemsSoundCard) {
  PlugCard(2, "UE_A", 1);
  PlugCard(3, "UE_B", 2);
  AsAdmin();
  EXPECT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(1),
                 "--audio-device=hw:CARD=UE_B,DEV=0"}),
            kFailed);
  EXPECT_NE(Err().find("another UE's call audio"), std::string::npos)
      << Err();
  EXPECT_FALSE(fs::exists(Etc() + "/instance-3.conf"));
  ASSERT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(1),
                 "--audio-device=hw:CARD=UE_A,DEV=0"}),
            kOk)
      << Err();
  // The cards trade places (re-plugged): check reports it.
  fs::remove(Sys() + "/class/sound/card2/device");
  Symlink(Sys() + "/devices/usb1/1-2/1-2:1.2",
          Sys() + "/class/sound/card2/device");
  EXPECT_EQ(Run({"check"}), kFailed);
  EXPECT_NE(Err().find("another UE's call audio"), std::string::npos)
      << Err();
}

TEST_F(CliTest, ActivateWithAbsentCardWarnsThatPairingIsUnchecked) {
  AsAdmin();
  ASSERT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(1),
                 "--audio-device=hw:CARD=Later,DEV=0"}),
            kOk)
      << Err();
  EXPECT_NE(Err().find("was not checked to be the modem's own"),
            std::string::npos)
      << Err();
}

TEST_F(CliTest, ActivateRefusesASocketOthersCouldBind) {
  MakeDir(root_ + "/shared", 01777);
  AsAdmin();
  EXPECT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
                 "--audio-socket=" + root_ + "/shared/ue.sock"}),
            kFailed);
  EXPECT_NE(Err().find("writable by its group or by everyone"),
            std::string::npos)
      << Err();
  EXPECT_FALSE(fs::exists(Etc() + "/instance-3.conf"));
}

// A hand-written file naming a kernel cdc-wdm node: check reports it.
TEST_F(CliTest, CheckRefusesAKernelMbimName) {
  WriteFile(Etc() + "/instance-3.conf",
            "user=alice\nmbim_device=" + Dev() +
                "/cdc-wdm0\naudio_socket=" + root_ + "/run/ue1.sock\n");
  AsAdmin();
  EXPECT_EQ(Run({"check"}), kFailed);
  EXPECT_NE(Err().find("changes with the plug order"), std::string::npos)
      << Err();
  EXPECT_EQ(Run({"activate", "4", "--user=alice",
                 "--mbim-device=" + Dev() + "/cdc-wdm1",
                 "--audio-socket=" + root_ + "/run/ue2.sock"}),
            kFailed);
  EXPECT_NE(Err().find(Dev() + "/cuttlefish-virtuallte/"), std::string::npos)
      << Err();
}

// ------------------------------------------------------------ Smaller

TEST_F(CliTest, AFailingRestartNamesTheCommand) {
  Group(3);
  WriteFile(Fake() + "/restart.status", "1");
  EXPECT_EQ(Run({"restart", "3"}), kFailed);
  EXPECT_NE(Err().find("cvd restart failed (exit 1"), std::string::npos)
      << Err();
}

TEST_F(CliTest, AProblemOfNoActivationBlocksCreate) {
  Activate(3);
  chmod(Etc().c_str(), 0775);
  EXPECT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--nostart"}),
            kFailed);
  EXPECT_NE(Err().find(Etc()), std::string::npos) << Err();
  EXPECT_EQ(Calls(), "");
  chmod(Etc().c_str(), 0755);
  // Another activation's problem does not.
  WriteFile(Etc() + "/instance-9.conf", "user=alice\n");
  FakeCreateMakesGroup(3);
  EXPECT_EQ(Run({"create", "3", "--host-tools=" + Tools(),
                 "--product-path=" + Product(), "--nostart"}),
            kOk)
      << Err();
}

TEST_F(CliTest, AnUnreadableEnvironmentIsUndetermined) {
  AsAdmin();
  MakeDir(Proc() + "/4500", 0755);  // no environ to read
  EXPECT_EQ(Run({"activate", "3", "--user=alice", "--mbim-device=" + Serial(),
                 "--audio-device=hw:CARD=Card0"}),
            kBlocked);
  EXPECT_NE(Err().find("could not be read"), std::string::npos) << Err();
  EXPECT_FALSE(Exists(Etc() + "/instance-3.conf"));
}

// ------------------------------------------------------- The binaries

class CliBinaryTest : public CliTest {
 protected:
  std::vector<std::string> Env(uid_t admin) {
    return {"PATH=/usr/bin:/bin",
            "HOME=" + root_,
            "XDG_DATA_HOME=" + root_ + "/data",
            "CFVL_FAKE_CVD_DIR=" + Fake(),
            "LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE=/tmp/marker",
            "CFVL_TEST_CVD=" + Fake() + "/cvd",
            "CFVL_TEST_ADMIN_UID=" + std::to_string(admin),
            "CFVL_TEST_ETC_DIR=" + Etc(),
            "CFVL_TEST_RUN_DIR=" + RunDir(),
            "CFVL_TEST_PREFIX=" + Prefix(),
            "CFVL_TEST_DEV_DIR=" + Dev(),
            "CFVL_TEST_PROC_DIR=" + Proc(),
            "CFVL_TEST_ETC_OWNER=" + std::to_string(geteuid()),
            "CFVL_TEST_RUN_OWNER=" + std::to_string(geteuid()),
            "CFVL_TEST_ROOT_GID=" + std::to_string(getegid()),
            "CFVL_TEST_GROUP_GID=" + std::to_string(getegid()),
            "CFVL_TEST_USER_NAME=alice",
            "CFVL_TEST_COMMON_DIR=" + Common(),
            "CFVL_TEST_CVD_DIRS=" + CvdDir(),
            "CFVL_TEST_BASE_VERSION=1.57.15"};
  }
};

TEST_F(CliBinaryTest, TestBuildRunsTheCommands) {
  auto ran = RunProgram({CFVL_TEST_CLI_TOOL, "activate", "3", "--user=alice",
                         "--mbim-device=" + Serial(),
                         "--audio-device=hw:CARD=Card0"},
                        Env(getuid()), root_);
  EXPECT_EQ(ran.status, kOk) << ran.err;
  EXPECT_TRUE(Exists(Etc() + "/instance-3.conf"));
  FakeCreateMakesGroup(3);
  ran = RunProgram({CFVL_TEST_CLI_TOOL, "create", "3",
                    "--host-tools=" + Tools(), "--product-path=" + Product(),
                    "--nostart"},
                   Env(getuid() + 1), root_);
  EXPECT_EQ(ran.status, kOk) << ran.err;
  EXPECT_NE(Calls().find("create --nostart"), std::string::npos) << Calls();
  EXPECT_EQ(Calls().find("MARKER-SET"), std::string::npos) << Calls();
  ran = RunProgram({CFVL_TEST_CLI_TOOL, "status"}, Env(getuid() + 1), root_);
  EXPECT_EQ(ran.status, kOk) << ran.err;
  EXPECT_NE(ran.out.find("farm verified"), std::string::npos) << ran.out;
  ran = RunProgram({CFVL_TEST_CLI_TOOL, "sync"}, Env(getuid() + 1), root_);
  EXPECT_EQ(ran.status, kWrongUser);
  ran = RunProgram({CFVL_TEST_CLI_TOOL}, Env(getuid()), root_);
  EXPECT_EQ(ran.status, kUsage);
}

TEST_F(CliBinaryTest, ReleaseBuildRefusesAdministratorCommandsToAUser) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "the root pass runs cli_root_test";
  }
  for (const std::vector<std::string>& args :
       std::vector<std::vector<std::string>>{
           {"activate", "3", "--user=alice",
            "--mbim-device=/dev/cuttlefish-virtuallte/x",
            "--audio-device=hw:CARD=Card0"},
           {"deactivate", "3"},
           {"sync"},
           {"check"}}) {
    std::vector<std::string> argv = {CFVL_CLI_TOOL};
    argv.insert(argv.end(), args.begin(), args.end());
    auto ran = RunProgram(argv, {"PATH=/usr/bin:/bin", "HOME=" + root_},
                          root_);
    EXPECT_EQ(ran.status, kWrongUser) << args[0] << ": " << ran.err;
    EXPECT_NE(ran.err.find("as a user"), std::string::npos) << ran.err;
  }
}

}  // namespace
}  // namespace cuttlefish::cli
