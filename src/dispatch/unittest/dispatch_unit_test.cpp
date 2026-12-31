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

// The dispatchers' libraries, in process: JSON, SHA-256, the activation
// file, ALSA names, the farm, the compatibility manifest, the runtime
// directory and the activation validator.

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "dispatch/activation.h"
#include "dispatch/alsa.h"
#include "dispatch/compat.h"
#include "dispatch/debversion.h"
#include "dispatch/farm.h"
#include "dispatch/host.h"
#include "dispatch/json.h"
#include "dispatch/locks.h"
#include "dispatch/native_detect.h"
#include "dispatch/runtime.h"
#include "dispatch/sha256.h"
#include "dispatch/unittest/test_util.h"

namespace cuttlefish::dispatch {
namespace {

using testing::MakeDir;
using testing::ReadFile;
using testing::Symlink;
using testing::TempDir;
using testing::WriteFile;

Host TestHost(const std::string& root) {
  Host host = ReleaseHost();
  host.etc_dir = root + "/etc";
  host.run_dir = root + "/run/cuttlefish-virtuallte";
  host.prefix = root + "/prefix";
  host.dev_dir = root + "/dev";
  host.proc_dir = root + "/proc";
  host.etc_owner = geteuid();
  host.run_owner = geteuid();
  host.root_gid = getegid();
  host.group_id = []() -> std::optional<gid_t> { return getegid(); };
  host.user_name = [](uid_t) -> std::optional<std::string> {
    return "tester";
  };
  host.user_info = [](const std::string& name) {
    UserInfo info;
    info.exists = name == "tester" || name == "outsider";
    info.in_group = name == "tester";
    return info;
  };
  return host;
}

// ---------------------------------------------------------------- JSON

TEST(Json, ParsesEveryKindOfValue) {
  auto v = json::Parse(
      R"( {"s": "a\"b\\c\/\n\u00e9\ud83d\ude00", "i": -12, "f": 1.5e3,
           "t": true, "n": null, "a": [1, [], {}], "o": {"k": false}} )");
  ASSERT_TRUE(v) << v.error();
  ASSERT_TRUE(v->is_object());
  EXPECT_EQ(v->Find("s")->as_string(), "a\"b\\c/\n\xc3\xa9\xf0\x9f\x98\x80");
  EXPECT_TRUE(v->Find("i")->is_integer());
  EXPECT_EQ(v->Find("i")->as_integer(), -12);
  EXPECT_TRUE(v->Find("f")->is_number());
  EXPECT_FALSE(v->Find("f")->is_integer());
  EXPECT_TRUE(v->Find("t")->as_bool());
  EXPECT_TRUE(v->Find("n")->is_null());
  EXPECT_EQ(v->Find("a")->items().size(), 3u);
  EXPECT_FALSE(v->Find("o")->Find("k")->as_bool());
  EXPECT_EQ(v->Find("missing"), nullptr);
}

TEST(Json, RefusesInvalidDocuments) {
  for (const char* text :
       {"", "{", "{\"a\":1,}", "[1,]", "{\"a\":1,\"a\":2}", "01", "1.",
        "\"a\nb\"", "\"abc", "{} x", "NaN", "{'a':1}", "\"\\x\"",
        "\"\\ud800\"", "tru", "-", "[1 2]"}) {
    EXPECT_FALSE(json::Parse(text)) << text;
  }
  std::string deep(100, '[');
  deep += std::string(100, ']');
  EXPECT_FALSE(json::Parse(deep));
}

TEST(Json, ErrorGivesLineAndColumn) {
  auto v = json::Parse("{\n  \"a\": 1,\n  \"a\": 2\n}");
  ASSERT_FALSE(v);
  EXPECT_NE(v.error().find("line 3"), std::string::npos) << v.error();
  EXPECT_NE(v.error().find("duplicate"), std::string::npos) << v.error();
}

TEST(Json, HugeIntegerIsANumberButNotAnInteger) {
  auto v = json::Parse("123456789012345678901234567890");
  ASSERT_TRUE(v);
  EXPECT_TRUE(v->is_number());
  EXPECT_FALSE(v->is_integer());
}

// ---------------------------------------------------------------- SHA-256

TEST(Sha256, KnownVectors) {
  EXPECT_EQ(Sha256Hex(""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(Sha256Hex("abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(Sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  EXPECT_EQ(Sha256Hex(std::string(1000000, 'a')),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Sha256, FileMatchesItsContents) {
  TempDir dir;
  std::string content;
  for (int i = 0; i < 300000; ++i) {
    content += static_cast<char>(i * 7);
  }
  WriteFile(dir.path() + "/f", content);
  auto sum = Sha256File(dir.path() + "/f");
  ASSERT_TRUE(sum) << sum.error();
  EXPECT_EQ(*sum, Sha256Hex(content));
  EXPECT_FALSE(Sha256File(dir.path() + "/missing"));
}

TEST(Sha256, FifoIsAnErrorWithoutBlocking) {
  TempDir dir;
  ASSERT_EQ(mkfifo((dir.path() + "/fifo").c_str(), 0600), 0);
  auto sum = Sha256File(dir.path() + "/fifo");  // would block if read
  ASSERT_FALSE(sum);
  EXPECT_NE(sum.error().find("not a regular file"), std::string::npos);
  EXPECT_FALSE(Sha256File(dir.path()));
}

// ---------------------------------------------------------------- Activation

class ActivationTest : public ::testing::Test {
 protected:
  ActivationTest() : host_(TestHost("/r")) { host_.dev_dir = "/dev"; }

  tl::expected<Activation, std::string> Parse(const std::string& text) {
    return ParseActivation(host_, "/etc/x/instance-1.conf", text, 1);
  }

  // The error of `text`, which must mention every one of `words`.
  void ExpectError(const std::string& text,
                   std::initializer_list<const char*> words) {
    auto a = Parse(text);
    ASSERT_FALSE(a) << "accepted:\n" << text;
    EXPECT_NE(a.error().find("/etc/x/instance-1.conf"), std::string::npos)
        << a.error();
    EXPECT_NE(a.error().find("Fix: "), std::string::npos) << a.error();
    for (const char* word : words) {
      EXPECT_NE(a.error().find(word), std::string::npos)
          << "\"" << word << "\" not in: " << a.error();
    }
  }

  Host host_;
};

constexpr char kSocketActivation[] =
    "user=tester\n"
    "mbim_device=/dev/cuttlefish-virtuallte/SER1\n"
    "audio_socket=/run/virtuallte/ue1/audio.sock\n";

TEST_F(ActivationTest, MinimalSocketActivation) {
  auto a = Parse(kSocketActivation);
  ASSERT_TRUE(a) << a.error();
  EXPECT_EQ(a->user, "tester");
  EXPECT_EQ(a->mbim_device, "/dev/cuttlefish-virtuallte/SER1");
  EXPECT_EQ(a->transport, AudioTransport::kSocket);
  EXPECT_EQ(a->audio, "/run/virtuallte/ue1/audio.sock");
  EXPECT_TRUE(a->sandbox);
  EXPECT_FALSE(a->allow_unqualified_host);
  EXPECT_EQ(a->instance, 1);
}

TEST_F(ActivationTest, DeviceActivationWithEveryKey) {
  auto a = Parse(
      "# VirtualLTE instance 1\n"
      "\n"
      "user=tester\n"
      "   # indented comment\n"
      "mbim_device=/dev/cuttlefish-virtuallte/SER1\n"
      "audio_device=plughw:CARD=Modem,DEV=0\n"
      "sandbox=off\n"
      "allow_unqualified_host=true");  // no final newline
  ASSERT_TRUE(a) << a.error();
  EXPECT_EQ(a->transport, AudioTransport::kDevice);
  EXPECT_EQ(a->audio, "plughw:CARD=Modem,DEV=0");
  EXPECT_FALSE(a->sandbox);
  EXPECT_TRUE(a->allow_unqualified_host);
}

TEST_F(ActivationTest, ExplicitDefaults) {
  auto a = Parse(std::string(kSocketActivation) +
                 "sandbox=on\nallow_unqualified_host=false\n");
  ASSERT_TRUE(a) << a.error();
  EXPECT_TRUE(a->sandbox);
  EXPECT_FALSE(a->allow_unqualified_host);
}

TEST_F(ActivationTest, UnknownKey) {
  ExpectError(std::string(kSocketActivation) + "sanbox=off\n",
              {"line 4", "unknown key \"sanbox\"", "allow_unqualified_host"});
}

TEST_F(ActivationTest, SpacesAroundEqualsMakeAnUnknownKey) {
  ExpectError("user = tester\n", {"unknown key \"user \""});
}

TEST_F(ActivationTest, DuplicateKey) {
  ExpectError(std::string(kSocketActivation) + "user=other\n",
              {"user is given twice (lines 1 and 4)"});
}

TEST_F(ActivationTest, MissingUser) {
  ExpectError("mbim_device=/dev/cdc-wdm0\naudio_socket=/run/a/s\n",
              {"user is missing"});
}

TEST_F(ActivationTest, MissingMbimDevice) {
  ExpectError("user=tester\naudio_socket=/run/a/s\n",
              {"mbim_device is missing"});
}

TEST_F(ActivationTest, NoTransport) {
  ExpectError("user=tester\nmbim_device=/dev/cuttlefish-virtuallte/SER1\n",
              {"no call audio transport", "audio_socket", "audio_device"});
}

TEST_F(ActivationTest, BothTransports) {
  ExpectError(std::string(kSocketActivation) + "audio_device=hw:2,0\n",
              {"line 4", "audio_socket (line 3) and audio_device are both"});
}

TEST_F(ActivationTest, EmptyValue) {
  ExpectError("user=\n", {"line 1", "user is empty"});
}

TEST_F(ActivationTest, WhitespaceAroundValue) {
  ExpectError("user=tester \n", {"line 1", "whitespace"});
  ExpectError("user=\ttester\n", {"line 1", "0x09"});  // a tab
}

TEST_F(ActivationTest, LeadingWhitespace) {
  ExpectError(" user=tester\n", {"line 1", "starts with whitespace"});
}

TEST_F(ActivationTest, NotKeyValue) {
  ExpectError("user\n", {"line 1", "not key=value"});
}

TEST_F(ActivationTest, CarriageReturn) {
  ExpectError("user=tester\r\n", {"line 1", "CRLF"});
}

TEST_F(ActivationTest, CarriageReturnInAComment) {
  ExpectError("# VirtualLTE\r\nuser=tester\n", {"line 1", "CRLF"});
}

TEST_F(ActivationTest, ControlCharacter) {
  ExpectError("user=tes\x01ter\n", {"line 1", "control character"});
  ExpectError("user=tester\nsandbox=o\tn\n", {"line 2", "0x09"});
}

TEST_F(ActivationTest, BytesOutsidePrintableAscii) {
  ExpectError(std::string(kSocketActivation) + "sandbox=on\x7f\n",
              {"line 4", "0x7f", "printable ASCII"});
  ExpectError("user=t\xc3\xa9ster\n", {"line 1", "0xc3"});
  // Comments may hold any text.
  auto a = Parse("# caf\xc3\xa9\n" + std::string(kSocketActivation));
  EXPECT_TRUE(a) << a.error();
}

TEST_F(ActivationTest, ByteOrderMark) {
  ExpectError("\xEF\xBB\xBF" + std::string(kSocketActivation),
              {"line 1", "byte order mark"});
}

TEST_F(ActivationTest, InlineCommentOrSpaceInAPath) {
  ExpectError("user=tester\nmbim_device=/dev/cuttlefish-virtuallte/SER1\n"
              "audio_socket=/run/vl/voice.sock # main\n",
              {"line 3", "no space", "own line"});
  ExpectError("user=tester\nmbim_device=/dev/cdc wdm0\n"
              "audio_socket=/run/vl/voice.sock\n",
              {"line 2", "no space"});
}

TEST_F(ActivationTest, NulByte) {
  ExpectError(std::string("user=te\0ster\n", 13), {"NUL"});
}

TEST_F(ActivationTest, InvalidUserName) {
  ExpectError("user=a/b\nmbim_device=/dev/cuttlefish-virtuallte/x\naudio_socket=/a/b\n",
              {"line 1", "not a valid user name"});
  ExpectError("user=-x\nmbim_device=/dev/cuttlefish-virtuallte/x\naudio_socket=/a/b\n",
              {"not a valid user name"});
}

TEST_F(ActivationTest, MbimDeviceOutsideDev) {
  ExpectError("user=tester\nmbim_device=/tmp/cdc-wdm0\naudio_socket=/a/b\n",
              {"line 2", "under /dev"});
}

// A kernel name changes with the plug order, and a second name of one
// device would get a second lock file: only the udev rule's per-serial
// links are accepted, whoever wrote the file.
TEST_F(ActivationTest, MbimDeviceMustBeAPerSerialLink) {
  for (const char* device :
       {"/dev/cdc-wdm0", "/dev/cdc-wdm1", "/dev/bus/usb/001/002",
        "/dev/cuttlefish-virtuallte", "/dev/cuttlefish-virtuallte/",
        "/dev/cuttlefish-virtuallte/a/b", "/dev/cuttlefish-virtuallteX/a"}) {
    ExpectError(std::string("user=tester\nmbim_device=") + device +
                    "\naudio_socket=/a/b\n",
                {"line 2", "/dev/cuttlefish-virtuallte/", "plug order"});
  }
  EXPECT_TRUE(Parse("user=tester\nmbim_device=/dev/cuttlefish-virtuallte/"
                    "8675309-x_1\naudio_socket=/a/b\n"));
}

TEST_F(ActivationTest, MbimDeviceRelativeOrUnclean) {
  for (const char* device :
       {"cdc-wdm0", "/dev/../tmp/x", "/dev//cdc-wdm0", "/dev/./cdc-wdm0",
        "/dev/cdc-wdm0/", "/dev", "/dev/cuttlefish-virtuallte/../x",
        "/dev/cuttlefish-virtuallte/./x", "/dev/cuttlefish-virtuallte//x"}) {
    ExpectError(std::string("user=tester\nmbim_device=") + device +
                    "\naudio_socket=/a/b\n",
                {"line 2", "mbim_device"});
  }
}

TEST_F(ActivationTest, AudioSocketRelativeOrUnclean) {
  for (const char* socket : {"audio.sock", "/run/../a.sock", "/run//a.sock",
                             "/run/a.sock/", "/run/./a.sock"}) {
    ExpectError(std::string("user=tester\nmbim_device=/dev/cuttlefish-virtuallte/x\naudio_socket=") +
                    socket + "\n",
                {"line 3", "audio_socket"});
  }
}

TEST_F(ActivationTest, AudioSocketTooLong) {
  const std::string ok = "/" + std::string(106, 'a');
  const std::string too_long = "/" + std::string(107, 'a');
  EXPECT_TRUE(Parse("user=tester\nmbim_device=/dev/cuttlefish-virtuallte/x\naudio_socket=" + ok +
                    "\n"));
  ExpectError("user=tester\nmbim_device=/dev/cuttlefish-virtuallte/x\naudio_socket=" + too_long +
                  "\n",
              {"line 3", "at most 107 bytes"});
}

TEST_F(ActivationTest, AudioDeviceForms) {
  for (const char* device : {"hw:2", "hw:2,1", "plughw:Modem", "hw:CARD=2",
                             "plughw:CARD=Modem,DEV=1"}) {
    EXPECT_TRUE(Parse(std::string("user=tester\nmbim_device=/dev/cuttlefish-virtuallte/x\n"
                                  "audio_device=") +
                      device + "\n"))
        << device;
  }
  for (const char* device : {"default", "pulse", "dmix:2,0", "hw:", "hw:2,0,0",
                             "hw:32,0", "hw:-1,0", "hw:2,x", "hw:2,99",
                             "hw:../card2,0", "hw:CARD=a/b,0"}) {
    ExpectError(std::string("user=tester\nmbim_device=/dev/cuttlefish-virtuallte/x\naudio_device=") +
                    device + "\n",
                {"line 3", "audio_device"});
  }
}

TEST_F(ActivationTest, SandboxValue) {
  ExpectError(std::string(kSocketActivation) + "sandbox=no\n",
              {"line 4", "sandbox must be on or off"});
}

TEST_F(ActivationTest, AllowUnqualifiedHostValue) {
  ExpectError(std::string(kSocketActivation) + "allow_unqualified_host=1\n",
              {"line 4", "allow_unqualified_host must be true or false"});
}

class LoadActivationTest : public ::testing::Test {
 protected:
  LoadActivationTest() : host_(TestHost(dir_.path())) {
    MakeDir(host_.etc_dir, 0755);
    host_.dev_dir = "/dev";
  }
  std::string File(int n) { return ActivationPath(host_, n); }

  TempDir dir_;
  Host host_;
};

TEST_F(LoadActivationTest, NoFileMeansNative) {
  auto a = LoadActivation(host_, 1);
  ASSERT_TRUE(a) << a.error();
  EXPECT_FALSE(a->has_value());
}

TEST_F(LoadActivationTest, NoDirectoryMeansNative) {
  host_.etc_dir = dir_.path() + "/missing";
  auto a = LoadActivation(host_, 1);
  ASSERT_TRUE(a) << a.error();
  EXPECT_FALSE(a->has_value());
}

TEST_F(LoadActivationTest, ReadsTheInstancesFile) {
  WriteFile(File(3), kSocketActivation);
  auto a = LoadActivation(host_, 3);
  ASSERT_TRUE(a) << a.error();
  ASSERT_TRUE(a->has_value());
  EXPECT_EQ((*a)->instance, 3);
  EXPECT_EQ((*a)->path, File(3));
  auto other = LoadActivation(host_, 1);
  ASSERT_TRUE(other);
  EXPECT_FALSE(other->has_value());
}

TEST_F(LoadActivationTest, SymbolicLinkIsAnError) {
  WriteFile(dir_.path() + "/real.conf", kSocketActivation);
  Symlink(dir_.path() + "/real.conf", File(1));
  auto a = LoadActivation(host_, 1);
  ASSERT_FALSE(a);
  EXPECT_NE(a.error().find("symbolic link"), std::string::npos) << a.error();
}

TEST_F(LoadActivationTest, DanglingSymbolicLinkIsAnError) {
  Symlink(dir_.path() + "/missing.conf", File(1));
  EXPECT_FALSE(LoadActivation(host_, 1));
}

TEST_F(LoadActivationTest, DirectoryIsAnError) {
  MakeDir(File(1), 0755);
  auto a = LoadActivation(host_, 1);
  ASSERT_FALSE(a);
  EXPECT_NE(a.error().find("not a regular file"), std::string::npos)
      << a.error();
}

TEST_F(LoadActivationTest, WritableByOthersIsAnError) {
  for (mode_t mode : {0664, 0646}) {
    WriteFile(File(1), kSocketActivation, mode);
    auto a = LoadActivation(host_, 1);
    ASSERT_FALSE(a) << mode;
    EXPECT_NE(a.error().find("writable by nobody else"), std::string::npos)
        << a.error();
  }
}

TEST_F(LoadActivationTest, OtherOwnerIsAnError) {
  WriteFile(File(1), kSocketActivation);
  host_.etc_owner = geteuid() + 1;
  auto a = LoadActivation(host_, 1);
  ASSERT_FALSE(a);
  EXPECT_NE(a.error().find("must be owned by uid"), std::string::npos)
      << a.error();
}

TEST_F(LoadActivationTest, UnreadableIsAnErrorNotNative) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "root reads any file";
  }
  WriteFile(File(1), kSocketActivation, 0200);
  auto a = LoadActivation(host_, 1);
  ASSERT_FALSE(a);
  EXPECT_NE(a.error().find("cannot be read"), std::string::npos) << a.error();
}

TEST_F(LoadActivationTest, EmptyFileIsAnError) {
  WriteFile(File(1), "");
  auto a = LoadActivation(host_, 1);
  ASSERT_FALSE(a);
  EXPECT_NE(a.error().find("user is missing"), std::string::npos) << a.error();
}

TEST_F(LoadActivationTest, ParseErrorsCarryTheFile) {
  WriteFile(File(1), "bogus=1\n");
  auto a = LoadActivation(host_, 1);
  ASSERT_FALSE(a);
  EXPECT_EQ(a.error().find(File(1)), 0u) << a.error();
}

// ---------------------------------------------------------------- MBIM

TEST(MbimDevice, ResolvesSymbolicLinksToTheCharacterDevice) {
  TempDir dir;
  Symlink("/dev/null", dir.path() + "/dev/cuttlefish-virtuallte/SER1");
  Activation a;
  a.path = "/etc/x";
  a.mbim_device = dir.path() + "/dev/cuttlefish-virtuallte/SER1";
  auto device = ResolveMbimDevice(a);
  ASSERT_TRUE(device) << device.error();
  EXPECT_EQ(device->canonical, "/dev/null");
  struct stat st {};
  ASSERT_EQ(stat("/dev/null", &st), 0);
  EXPECT_EQ(device->rdev, st.st_rdev);
}

TEST(MbimDevice, RefusesWhatIsNotACharacterDevice) {
  TempDir dir;
  WriteFile(dir.path() + "/file", "");
  Activation a;
  a.path = "/etc/x";
  for (const std::string& path :
       {dir.path() + "/file", dir.path() + "/missing", dir.path()}) {
    a.mbim_device = path;
    auto device = ResolveMbimDevice(a);
    ASSERT_FALSE(device) << path;
    EXPECT_NE(device.error().find("Fix: "), std::string::npos);
  }
}

// ---------------------------------------------------------------- ALSA

class AlsaTest : public ::testing::Test {
 protected:
  AlsaTest() {
    WriteFile(dir_.path() + "/proc/asound/card2/id", "Modem\n");
    Symlink("card2", dir_.path() + "/proc/asound/Modem");
    MakeDir(dir_.path() + "/proc/asound/card5", 0755);  // no id
    Symlink("../../etc", dir_.path() + "/proc/asound/Bad");
  }
  std::string Proc() { return dir_.path() + "/proc"; }
  TempDir dir_;
};

TEST_F(AlsaTest, EveryNameOfACardGivesItsId) {
  for (const char* name : {"hw:2", "hw:2,1", "plughw:2,0", "hw:Modem",
                           "plughw:CARD=Modem,DEV=1", "hw:CARD=2,DEV=3"}) {
    auto card = ResolveAlsaCard(name, Proc());
    ASSERT_TRUE(card) << name << ": " << card.error();
    EXPECT_EQ(card->index, 2) << name;
    EXPECT_EQ(card->id, "Modem") << name;
  }
}

TEST_F(AlsaTest, MissingCardsAreErrors) {
  for (const char* name : {"hw:3", "hw:Missing", "hw:Bad", "hw:5"}) {
    EXPECT_FALSE(ResolveAlsaCard(name, Proc())) << name;
  }
}

TEST_F(AlsaTest, ParsesTheDevice) {
  auto name = ParseAlsaName("plughw:CARD=Modem,DEV=7");
  ASSERT_TRUE(name);
  EXPECT_EQ(name->card, "Modem");
  EXPECT_EQ(name->device, 7);
}

// ------------------------------------------------- Call audio pairing

// An audio_device activation's card must be its modem's own USB device's.
class AudioPairingTest : public ::testing::Test {
 protected:
  AudioPairingTest() : host_(TestHost(dir_.path())) {
    host_.sys_dir = dir_.path() + "/sys";
    const std::string sys = host_.sys_dir;
    Symlink("/dev/null", host_.dev_dir + "/cuttlefish-virtuallte/UE_A");
    Symlink("/dev/zero", host_.dev_dir + "/cuttlefish-virtuallte/UE_B");
    for (const char* card : {"2", "3", "4"}) {
      WriteFile(host_.proc_dir + "/asound/card" + std::string(card) + "/id",
                std::string("Card") + card + "\n");
    }
    for (const char* usb : {"1-1", "1-2"}) {
      const std::string dev = sys + "/devices/usb1/" + usb;
      WriteFile(dev + "/busnum", "1\n");
      MakeDir(dev + "/" + usb + ":1.0", 0755);
      MakeDir(dev + "/" + usb + ":1.2", 0755);
    }
    MakeDir(sys + "/devices/pci0/0000:00:1f.3", 0755);
    Symlink(sys + "/devices/usb1/1-1/1-1:1.0", sys + "/class/usbmisc/null/device");
    Symlink(sys + "/devices/usb1/1-2/1-2:1.0", sys + "/class/usbmisc/zero/device");
    Symlink(sys + "/devices/usb1/1-1/1-1:1.2", sys + "/class/sound/card2/device");
    Symlink(sys + "/devices/usb1/1-2/1-2:1.2", sys + "/class/sound/card3/device");
    Symlink(sys + "/devices/pci0/0000:00:1f.3", sys + "/class/sound/card4/device");
  }

  Activation Make(const std::string& ue, const std::string& card) {
    Activation a;
    a.path = "/etc/x/instance-3.conf";
    a.instance = 3;
    a.user = "tester";
    a.mbim_device = host_.dev_dir + "/cuttlefish-virtuallte/" + ue;
    a.transport = AudioTransport::kDevice;
    a.audio = "hw:" + card + ",0";
    return a;
  }

  void ExpectRefused(const Activation& a,
                     std::initializer_list<std::string> words) {
    auto r = CheckAudioPairing(host_, a);
    ASSERT_FALSE(r) << a.mbim_device << " " << a.audio;
    EXPECT_NE(r.error().find(a.path), std::string::npos) << r.error();
    EXPECT_NE(r.error().find("Fix: "), std::string::npos) << r.error();
    for (const std::string& word : words) {
      EXPECT_NE(r.error().find(word), std::string::npos)
          << "\"" << word << "\" not in: " << r.error();
    }
  }

  TempDir dir_;
  Host host_;
};

TEST_F(AudioPairingTest, TheModemsOwnCardIsAccepted) {
  EXPECT_TRUE(CheckAudioPairing(host_, Make("UE_A", "2")));
  EXPECT_TRUE(CheckAudioPairing(host_, Make("UE_B", "3")));
}

TEST_F(AudioPairingTest, SwappedCardsAreRefused) {
  ExpectRefused(Make("UE_A", "3"),
                {"belongs to the USB device", "1-2", "1-1",
                 "another UE's call audio"});
  ExpectRefused(Make("UE_B", "2"), {"another UE's call audio"});
}

TEST_F(AudioPairingTest, ACardNotOnUsbIsRefused) {
  ExpectRefused(Make("UE_A", "4"), {"Card4", "is not a USB device"});
}

TEST_F(AudioPairingTest, MissingSysfsIsRefused) {
  std::filesystem::remove(host_.sys_dir + "/class/sound/card2/device");
  ExpectRefused(Make("UE_A", "2"), {"cannot read", "sysfs", "card2"});
  Symlink(host_.sys_dir + "/devices/usb1/1-1/1-1:1.2",
          host_.sys_dir + "/class/sound/card2/device");
  std::filesystem::remove(host_.sys_dir + "/class/usbmisc/null/device");
  ExpectRefused(Make("UE_A", "2"), {"cannot read", "MBIM device null"});
}

TEST_F(AudioPairingTest, AbsentCardOrModemIsRefused) {
  ExpectRefused(Make("UE_A", "7"), {"sound card is absent"});
  ExpectRefused(Make("GONE", "2"), {"modem is absent"});
}

// An audio_socket's directory: root's or the user's, not group- or
// world-writable.
TEST(AudioSocketDir, OnlyRootOrTheUserMayWriteThere) {
  TempDir dir;
  Host host = TestHost(dir.path());  // every uid is "tester"
  Activation a;
  a.path = "/etc/x/instance-3.conf";
  a.user = "tester";
  a.transport = AudioTransport::kSocket;
  MakeDir(dir.path() + "/own", 0755);
  a.audio = dir.path() + "/own/audio.sock";
  auto ok = CheckAudioSocketDir(host, a, true);
  ASSERT_TRUE(ok) << ok.error();
  EXPECT_TRUE(*ok);
  for (mode_t mode : {0775, 0757, 01777}) {
    MakeDir(dir.path() + "/shared", mode);
    a.audio = dir.path() + "/shared/audio.sock";
    auto r = CheckAudioSocketDir(host, a, false);
    ASSERT_FALSE(r) << std::oct << mode;
    EXPECT_NE(r.error().find("writable by its group or by everyone"),
              std::string::npos)
        << r.error();
  }
  // Another user's directory.
  host.user_name = [](uid_t) -> std::optional<std::string> {
    return "outsider";
  };
  a.audio = dir.path() + "/own/audio.sock";
  auto other = CheckAudioSocketDir(host, a, true);
  ASSERT_FALSE(other);
  EXPECT_NE(other.error().find("not to root or tester"), std::string::npos)
      << other.error();
  // Absent: not checked, or an error when it must exist.
  host = TestHost(dir.path());
  a.audio = dir.path() + "/absent/audio.sock";
  auto absent = CheckAudioSocketDir(host, a, false);
  ASSERT_TRUE(absent) << absent.error();
  EXPECT_FALSE(*absent);
  auto required = CheckAudioSocketDir(host, a, true);
  ASSERT_FALSE(required);
  EXPECT_NE(required.error().find("start VirtualLTE"), std::string::npos)
      << required.error();
}

// ---------------------------------------------------------------- Farm

// A valid farm.json, with `replace` applied (key -> raw JSON value, or
// "" to drop the key).
std::string FarmText(const std::map<std::string, std::string>& replace = {}) {
  std::map<std::string, std::string> keys = {
      {"schema", "1"},
      {"official_root", "\"/usr/lib/cuttlefish-common\""},
      {"host_package", "\"/home/user/host\""},
      {"fingerprint", "\"1.57.15-abc\""},
      {"virtuallte_version", "\"1.0\""},
      {"cuttlefish_base_version", "\"1.57.15\""},
      {"official_binaries",
       R"({"modem_simulator": {"path": "/a/m", "ino": "17",
           "size": 10, "mtime_ns": 1700000000123456789},
           "webRTC": {"path": "/a/w", "ino": "18",
           "size": 20, "mtime_ns": 0}})"}};
  for (const auto& [key, value] : replace) {
    keys[key] = value;
  }
  std::string text = "{";
  for (const auto& [key, value] : keys) {
    if (value.empty()) {
      continue;
    }
    text += std::string(text.size() > 1 ? ", " : "") + "\"" + key +
            "\": " + value;
  }
  return text + "}";
}

TEST(Farm, ParsesFarmJson) {
  auto farm = ParseFarmJson("f", FarmText());
  ASSERT_TRUE(farm) << farm.error();
  EXPECT_EQ(farm->official_root, "/usr/lib/cuttlefish-common");
  EXPECT_EQ(farm->host_package, "/home/user/host");
  EXPECT_EQ(farm->fingerprint, "1.57.15-abc");
  EXPECT_EQ(farm->virtuallte_version, "1.0");
  EXPECT_EQ(farm->cuttlefish_base_version, "1.57.15");
  ASSERT_EQ(farm->official_binaries.size(), 2u);
  const FileStamp& modem = farm->official_binaries.at("modem_simulator");
  EXPECT_EQ(modem.path, "/a/m");
  EXPECT_EQ(modem.ino, "17");
  EXPECT_EQ(modem.size, 10);
  EXPECT_EQ(modem.mtime_ns, 1700000000123456789);
}

TEST(Farm, WritesWhatItParses) {
  auto farm = ParseFarmJson("f", FarmText({{"official_root",
                                            "\"/a \\\"b\\\"\\n\""}}));
  ASSERT_TRUE(farm) << farm.error();
  auto again = ParseFarmJson("f", FarmJson(*farm));
  ASSERT_TRUE(again) << again.error();
  EXPECT_EQ(again->official_root, "/a \"b\"\n");
  EXPECT_EQ(again->official_binaries, farm->official_binaries);
  EXPECT_EQ(FarmJson(*again), FarmJson(*farm));
}

TEST(Farm, ParsesTheFixture) {
  auto farm = ParseFarmJson(CFVL_FARM_FIXTURE, ReadFile(CFVL_FARM_FIXTURE));
  ASSERT_TRUE(farm) << farm.error();
  EXPECT_EQ(farm->official_root, "/usr/lib/cuttlefish-common");
  EXPECT_FALSE(farm->fingerprint.empty());
}

TEST(Farm, RefusesInvalidFarmJson) {
  const std::string ok_stamp =
      R"({"path": "/a", "ino": "2", "size": 3, "mtime_ns": 4})";
  auto binaries = [&](const std::string& modem) {
    return R"({"modem_simulator": )" + modem + R"(, "webRTC": )" + ok_stamp +
           "}";
  };
  std::vector<std::string> texts = {
      "", "[]",
      FarmText({{"schema", ""}}),
      FarmText({{"schema", "2"}}),
      FarmText({{"schema", "\"1\""}}),
      FarmText({{"official_root", "\"a\""}}),
      FarmText({{"official_root", ""}}),
      FarmText({{"host_package", ""}}),
      FarmText({{"host_package", "\"host\""}}),
      FarmText({{"fingerprint", "\"\""}}),
      FarmText({{"fingerprint", ""}}),
      FarmText({{"virtuallte_version", ""}}),
      FarmText({{"virtuallte_version", "1"}}),
      FarmText({{"cuttlefish_base_version", ""}}),
      FarmText({{"official_binaries", ""}}),
      FarmText({{"official_binaries", "[]"}}),
      FarmText({{"official_binaries", R"({"webRTC": )" + ok_stamp + "}"}}),
      FarmText({{"official_binaries",
                 binaries(ok_stamp).substr(0, binaries(ok_stamp).size() - 1) +
                     R"(, "run_cvd": )" + ok_stamp + "}"}}),
      FarmText({{"official_binaries",
                 binaries(R"({"path": "a", "ino": "2",
                              "size": 3, "mtime_ns": 4})")}}),
      FarmText({{"official_binaries",
                 binaries(R"({"path": "/a", "ino": 2,
                              "size": 3, "mtime_ns": 4})")}}),
      FarmText({{"official_binaries",
                 binaries(R"({"path": "/a", "ino": "x",
                              "size": 3, "mtime_ns": 4})")}}),
      FarmText({{"official_binaries",
                 binaries(R"({"path": "/a", "ino": "2",
                              "size": -3, "mtime_ns": 4})")}}),
      FarmText({{"official_binaries",
                 binaries(R"({"path": "/a", "ino": "2",
                              "size": 3})")}}),
      FarmText({{"official_binaries",
                 binaries(R"({"path": "/a", "ino": "2",
                              "size": 3, "mtime_ns": 4, "x": 5})")}}),
      // The device is not part of a stamp.
      FarmText({{"official_binaries",
                 binaries(R"({"path": "/a", "dev": "1", "ino": "2",
                              "size": 3, "mtime_ns": 4})")}}),
      FarmText({{"y", "1"}}),
  };
  for (const std::string& text : texts) {
    auto farm = ParseFarmJson("farm.json", text);
    ASSERT_FALSE(farm) << text;
    EXPECT_EQ(farm.error().find("farm.json"), 0u);
    EXPECT_NE(farm.error().find("Fix: "), std::string::npos) << farm.error();
  }
}

class LocateFarmTest : public ::testing::Test {
 protected:
  LocateFarmTest() {
    WriteFile(Official() + "/bin/modem_simulator", "#!/bin/true\n", 0755);
    Symlink("/bin/true", Farm() + "/bin/modem_simulator");
    testing::WriteFarmMetadata(Farm(), Official());
  }
  std::string Farm() { return dir_.path() + "/farm"; }
  std::string Official() { return dir_.path() + "/official"; }
  TempDir dir_;
};

TEST_F(LocateFarmTest, FromTheDirectoryOfArgv0) {
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_TRUE(farm) << farm.error();
  EXPECT_EQ(farm->root, Farm());
  EXPECT_EQ(farm->official_root, Official());
  auto official = OfficialBinary(*farm, "modem_simulator");
  ASSERT_TRUE(official) << official.error();
  EXPECT_EQ(*official, Official() + "/bin/modem_simulator");
  EXPECT_FALSE(OfficialBinary(*farm, "webRTC"));
}

TEST_F(LocateFarmTest, ThroughALinkToTheFarm) {
  Symlink(Farm(), dir_.path() + "/host_artifacts");
  auto farm =
      LocateFarm((dir_.path() + "/host_artifacts/bin/modem_simulator").c_str());
  ASSERT_TRUE(farm) << farm.error();
  EXPECT_EQ(farm->root, Farm());
}

TEST_F(LocateFarmTest, Errors) {
  EXPECT_FALSE(LocateFarm("modem_simulator"));
  EXPECT_FALSE(LocateFarm(nullptr));
  EXPECT_FALSE(LocateFarm((Official() + "/modem_simulator").c_str()));
  std::filesystem::remove(Farm() + "/.cfvl/farm.json");
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_FALSE(farm);
  EXPECT_NE(farm.error().find("farm.json"), std::string::npos);
}

TEST_F(LocateFarmTest, OfficialRootMustNotBeTheFarm) {
  WriteFile(Farm() + "/.cfvl/farm.json", testing::FarmJsonFor(Farm()));
  EXPECT_FALSE(LocateFarm((Farm() + "/bin/modem_simulator").c_str()));
}

TEST_F(LocateFarmTest, OfficialRootMustNotBeAnotherFarm) {
  // Its binaries would be dispatchers too, executing each other forever.
  WriteFile(Official() + "/.cfvl/farm.json", "{}");
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_FALSE(farm);
  EXPECT_NE(farm.error().find("is a farm"), std::string::npos) << farm.error();
}

TEST_F(LocateFarmTest, OfficialBinaryErrorsSayWhy) {
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_TRUE(farm) << farm.error();
  ASSERT_EQ(chmod((Official() + "/bin/modem_simulator").c_str(), 0644), 0);
  auto r = OfficialBinary(*farm, "modem_simulator");
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("is not executable"), std::string::npos)
      << r.error();
  MakeDir(Official() + "/bin/webRTC", 0755);
  r = OfficialBinary(*farm, "webRTC");
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("is not a regular file"), std::string::npos)
      << r.error();
  EXPECT_EQ(r.error().find("Success"), std::string::npos) << r.error();
}

TEST_F(LocateFarmTest, OfficialBinaryMustBeTheRecordedFile) {
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_TRUE(farm) << farm.error();
  ASSERT_TRUE(OfficialBinary(*farm, "modem_simulator"));
  // A new file in its place, with the same contents (a reinstall).
  const std::string path = Official() + "/bin/modem_simulator";
  WriteFile(path + ".new", "#!/bin/true\n", 0755);
  ASSERT_EQ(rename((path + ".new").c_str(), path.c_str()), 0);
  auto r = OfficialBinary(*farm, "modem_simulator");
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error().find(kStaleFarm), 0u) << r.error();
  EXPECT_NE(r.error().find(Farm()), std::string::npos) << r.error();
  // A program the farm records nothing of is not compared.
  WriteFile(Official() + "/bin/run_cvd", "#!/bin/true\n", 0755);
  EXPECT_TRUE(OfficialBinary(*farm, "run_cvd"));
}

TEST_F(LocateFarmTest, OfficialBinaryThroughALinkIsStampedResolved) {
  WriteFile(dir_.path() + "/real/modem", "#!/bin/true\n", 0755);
  std::filesystem::remove(Official() + "/bin/modem_simulator");
  Symlink(dir_.path() + "/real/modem", Official() + "/bin/modem_simulator");
  testing::WriteFarmMetadata(Farm(), Official());
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_TRUE(farm) << farm.error();
  EXPECT_EQ(farm->official_binaries.at("modem_simulator").path,
            dir_.path() + "/real/modem");
  EXPECT_TRUE(OfficialBinary(*farm, "modem_simulator"));
  // The link retargeted to another file.
  WriteFile(dir_.path() + "/real/other", "#!/bin/true\n", 0755);
  std::filesystem::remove(Official() + "/bin/modem_simulator");
  Symlink(dir_.path() + "/real/other", Official() + "/bin/modem_simulator");
  auto r = OfficialBinary(*farm, "modem_simulator");
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error().find(kStaleFarm), 0u) << r.error();
}

TEST_F(LocateFarmTest, FarmOfAnotherVersionIsRefused) {
  cuttlefish::dispatch::Farm record =
      *ParseFarmJson("f", testing::FarmJsonFor(Official()));
  record.virtuallte_version = "0.0.1";
  WriteFile(Farm() + "/.cfvl/farm.json", FarmJson(record));
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_FALSE(farm);
  EXPECT_NE(farm.error().find("farm built for another cuttlefish-virtuallte"),
            std::string::npos)
      << farm.error();
}

TEST_F(LocateFarmTest, HoldFarmTakesASharedLockKeptAcrossExec) {
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_TRUE(farm) << farm.error();
  auto fd = HoldFarm(*farm);
  ASSERT_TRUE(fd) << fd.error();
  EXPECT_EQ(fcntl(*fd, F_GETFD) & FD_CLOEXEC, 0);
  EXPECT_EQ(fcntl(*fd, F_GETFL) & O_ACCMODE, O_RDONLY);
  // Another dispatcher shares it; gc cannot take it.
  auto other = HoldFarm(*farm);
  ASSERT_TRUE(other) << other.error();
  const int gc = open((Farm() + "/.cfvl/inuse").c_str(), O_RDONLY | O_CLOEXEC);
  ASSERT_GE(gc, 0);
  EXPECT_NE(flock(gc, LOCK_EX | LOCK_NB), 0);
  close(*fd);
  close(*other);
  EXPECT_EQ(flock(gc, LOCK_EX | LOCK_NB), 0);
  // While gc holds it, a dispatcher is refused.
  auto refused = HoldFarm(*farm);
  ASSERT_FALSE(refused);
  EXPECT_NE(refused.error().find("being removed"), std::string::npos);
  close(gc);
}

TEST_F(LocateFarmTest, HoldFarmDoesNotFollowALink) {
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_TRUE(farm) << farm.error();
  std::filesystem::remove(Farm() + "/.cfvl/inuse");
  WriteFile(dir_.path() + "/elsewhere", "");
  Symlink(dir_.path() + "/elsewhere", Farm() + "/.cfvl/inuse");
  EXPECT_FALSE(HoldFarm(*farm));
}

TEST_F(LocateFarmTest, FarmNotNamedAfterItsFingerprintIsRefused) {
  // A copy or a move of a farm.
  std::filesystem::rename(Farm(), dir_.path() + "/moved");
  auto farm = LocateFarm((dir_.path() + "/moved/bin/modem_simulator").c_str());
  ASSERT_FALSE(farm);
  EXPECT_NE(farm.error().find("it was moved or copied"), std::string::npos)
      << farm.error();
}

// A farm refreshed in place keeps the name its group was created with,
// which farm.json records next to its new fingerprint.
TEST(FarmJsonName, ARefreshedFarmIsLocatedByItsRecordedName) {
  Farm farm;
  farm.official_root = "/usr/lib/cuttlefish-common";
  farm.host_package = "/h";
  farm.fingerprint = std::string(64, 'b');
  farm.virtuallte_version = kVirtualLteVersion;
  farm.cuttlefish_base_version = "1.57.15";
  farm.official_binaries["modem_simulator"] = {"/x", "1", 1, 1};
  farm.official_binaries["webRTC"] = {"/y", "2", 2, 2};
  auto plain = ParseFarmJson("f", FarmJson(farm));
  ASSERT_TRUE(plain) << plain.error();
  EXPECT_TRUE(plain->name.empty());
  EXPECT_EQ(FarmJson(farm).find("\"name\""), std::string::npos);
  farm.name = std::string(64, 'a');
  auto named = ParseFarmJson("f", FarmJson(farm));
  ASSERT_TRUE(named) << named.error();
  EXPECT_EQ(named->name, farm.name);
  EXPECT_EQ(named->fingerprint, farm.fingerprint);
}

TEST_F(LocateFarmTest, StaleFarmErrorsTellHowToRecreateTheGroup) {
  auto farm = LocateFarm((Farm() + "/bin/modem_simulator").c_str());
  ASSERT_TRUE(farm) << farm.error();
  const std::string path = Official() + "/bin/modem_simulator";
  WriteFile(path + ".new", "#!/bin/true\n", 0755);
  ASSERT_EQ(rename((path + ".new").c_str(), path.c_str()), 0);
  auto r = OfficialBinary(*farm, "modem_simulator");
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find(kRefreshGroupFix), std::string::npos)
      << r.error();
}

// A farm as the generator makes it: bin/modem_simulator and bin/webRTC
// lead to <prefix>/dispatch/.
class FarmLinksTest : public LocateFarmTest {
 protected:
  FarmLinksTest() {
    for (const char* name : kDispatchedPrograms) {
      WriteFile(Prefix() + "/dispatch/" + name, "#!/bin/true\n", 0755);
      std::filesystem::remove(Farm() + "/bin/" + name);
      Symlink(Prefix() + "/dispatch/" + name, Farm() + "/bin/" + name);
    }
  }
  std::string Prefix() { return dir_.path() + "/prefix"; }
  tl::expected<void, std::string> Check(const std::string& program,
                                        const std::string& argv0) {
    auto farm = LocateFarm(argv0.c_str());
    if (!farm) {
      return tl::unexpected(farm.error());
    }
    return CheckFarmLinks(*farm, Prefix(), program, argv0.c_str());
  }
  // cvd's Substitute(): a new link renamed over the entry.
  void Relink(const std::string& rel, const std::string& target) {
    const std::string tmp = Farm() + "/" + rel + ".tmp_1_2";
    Symlink(target, tmp);
    ASSERT_EQ(rename(tmp.c_str(), (Farm() + "/" + rel).c_str()), 0);
  }
};

TEST_F(FarmLinksTest, IntactFarmPasses) {
  auto ok = Check("modem_simulator", Farm() + "/bin/modem_simulator");
  EXPECT_TRUE(ok) << ok.error();
  ok = Check("webRTC", Farm() + "/bin/webRTC");
  EXPECT_TRUE(ok) << ok.error();
  // Through the group's link to the farm.
  Symlink(Farm(), dir_.path() + "/host_tools");
  ok = Check("webRTC", dir_.path() + "/host_tools/bin/webRTC");
  EXPECT_TRUE(ok) << ok.error();
}

TEST_F(FarmLinksTest, SiblingRelinkedToTheOfficialProgramIsAnError) {
  // --host_substitutions=bin/modem_simulator: the modem now starts the
  // official binary directly; webRTC's dispatcher is the one that runs.
  Relink("bin/modem_simulator", Official() + "/bin/modem_simulator");
  auto r = Check("webRTC", Farm() + "/bin/webRTC");
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find(Farm() + "/bin/modem_simulator leads to " +
                           Official() + "/bin/modem_simulator"),
            std::string::npos)
      << r.error();
  EXPECT_NE(r.error().find("--host_substitutions"), std::string::npos);
  EXPECT_NE(r.error().find("LOCAL_DEBIAN_SUBSTITUTION_MARKER_FILE"),
            std::string::npos);
  EXPECT_NE(r.error().find(kRefreshGroupFix), std::string::npos);
}

TEST_F(FarmLinksTest, OwnEntryRelinkedIsAnError) {
  // Started through an entry that no longer leads to this dispatcher (a
  // stale argv[0] after a relink).
  WriteFile(Official() + "/bin/webRTC", "#!/bin/true\n", 0755);
  Relink("bin/webRTC", Official() + "/bin/webRTC");
  EXPECT_FALSE(Check("webRTC", Farm() + "/bin/webRTC"));
  EXPECT_FALSE(Check("modem_simulator", Farm() + "/bin/modem_simulator"));
}

TEST_F(FarmLinksTest, MarkerInTheFarmIsAnError) {
  ASSERT_EQ(chmod(Farm().c_str(), 0700), 0);
  WriteFile(Farm() + "/etc/debian_substitution_marker", "");
  auto r = Check("modem_simulator", Farm() + "/bin/modem_simulator");
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("debian_substitution_marker exists"),
            std::string::npos)
      << r.error();
}

TEST_F(FarmLinksTest, StartedUnderAnotherNameIsAnError) {
  Symlink(Prefix() + "/dispatch/webRTC", Farm() + "/bin/other");
  EXPECT_FALSE(Check("webRTC", Farm() + "/bin/other"));
  EXPECT_FALSE(Check("webRTC", Farm() + "/bin/modem_simulator"));
}

TEST_F(FarmLinksTest, MissingDispatcherSaysReinstall) {
  std::filesystem::remove(Prefix() + "/dispatch/webRTC");
  auto r = Check("modem_simulator", Farm() + "/bin/modem_simulator");
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("reinstall cuttlefish-virtuallte"),
            std::string::npos)
      << r.error();
}

// ------------------------------------------------- Native under activation

class NativeDetectTest : public ::testing::Test {
 protected:
  NativeDetectTest() {
    host_ = ReleaseHost();
    host_.proc_dir = Root() + "/proc";
    host_.proc_locks = Root() + "/proc-locks";
    host_.etc_dir = Root() + "/etc";
    host_.run_dir = Root() + "/run";
    host_.prefix = Root() + "/prefix";
    MakeDir(host_.proc_dir + "/self", 0755);  // not a pid
    MakeDir(host_.run_dir + "/locks", 0755);
    WriteFile(host_.proc_locks, "");
    for (bool modem : {true, false}) {
      WriteFile(host_.run_dir + "/locks/" + InstanceLockName(1, modem), "");
    }
  }
  std::string Root() { return dir_.path(); }
  void Activate() { WriteFile(host_.etc_dir + "/instance-1.conf", "user=u\n"); }
  // A process: /proc/<pid>/exe leading to `exe`, and its environment.
  void Process(int pid, const std::string& exe,
               const std::vector<std::string>& env) {
    const std::string base = host_.proc_dir + "/" + std::to_string(pid);
    Symlink(exe, base + "/exe");
    std::string text;
    for (const std::string& e : env) {
      text += e + std::string(1, '\0');
    }
    WriteFile(base + "/environ", text);
  }
  std::string Ours(const std::string& p) { return host_.prefix + "/bin/" + p; }
  std::string Official(const std::string& p) {
    return "/usr/lib/cuttlefish-common/bin/" + p;
  }
  // A flock line for the lock file, as /proc/locks shows it.
  void Hold(bool modem, int pid) {
    struct stat st {};
    ASSERT_EQ(stat((host_.run_dir + "/locks/" + InstanceLockName(1, modem))
                       .c_str(),
                   &st),
              0);
    char line[160];
    std::snprintf(line, sizeof(line),
                  "%d: FLOCK  ADVISORY  WRITE %d %02x:%02x:%llu 0 EOF\n",
                  modem ? 1 : 2, pid, major(st.st_dev), minor(st.st_dev),
                  static_cast<unsigned long long>(st.st_ino));
    WriteFile(host_.proc_locks, ReadFile(host_.proc_locks) + line);
  }
  NativeDetection Detect(const std::vector<std::string>& roots = {}) {
    auto r = DetectNativeUnderActivation(host_, 1, roots);
    EXPECT_TRUE(r) << r.error();
    return r ? *r : NativeDetection{};
  }
  Host host_;
  TempDir dir_;
};

TEST_F(NativeDetectTest, NotActivatedIsNativeByDesign) {
  Process(10, Official("modem_simulator"), {"CUTTLEFISH_INSTANCE=1"});
  const auto r = Detect();
  EXPECT_FALSE(r.activated);
  EXPECT_FALSE(r.native);
  EXPECT_EQ(r.processes.size(), 1u);
}

TEST_F(NativeDetectTest, OfficialProgramOfAnActivatedInstanceIsNative) {
  // Both entries relinked: run_cvd started the official programs directly.
  Activate();
  Process(10, "/usr/bin/run_cvd", {"CUTTLEFISH_INSTANCE=1"});
  Process(11, Official("modem_simulator"), {"CUTTLEFISH_INSTANCE=1"});
  Process(12, Official("webRTC"), {"HOME=/h", "CUTTLEFISH_INSTANCE=1"});
  const auto r = Detect();
  EXPECT_TRUE(r.activated);
  EXPECT_TRUE(r.native) << r.message;
  EXPECT_EQ(r.processes.size(), 3u);
  EXPECT_NE(r.message.find("running native"), std::string::npos) << r.message;
  // The remedy keeps the group: removing it would delete its data.
  EXPECT_NE(r.message.find("cvd-virtuallte refresh"), std::string::npos)
      << r.message;
  EXPECT_EQ(r.message.find("remove it"), std::string::npos) << r.message;
  EXPECT_NE(r.message.find("pid 11 runs the official " +
                           Official("modem_simulator")),
            std::string::npos)
      << r.message;
  EXPECT_NE(r.message.find("--host_substitutions"), std::string::npos);
}

TEST_F(NativeDetectTest, DispatchedAndLockedIsNotNative) {
  Activate();
  Process(10, "/usr/bin/run_cvd", {"CUTTLEFISH_INSTANCE=1"});
  Process(11, Ours("modem_simulator"), {"CUTTLEFISH_INSTANCE=1"});
  Process(12, Ours("webRTC"), {"CUTTLEFISH_INSTANCE=1"});
  Hold(true, 11);
  Hold(false, 12);
  const auto r = Detect();
  EXPECT_FALSE(r.native) << r.message;
  EXPECT_TRUE(r.modem_lock_held);
  EXPECT_TRUE(r.webrtc_lock_held);
}

TEST_F(NativeDetectTest, OurBinaryRunningIsNeverNative) {
  // Even without its lock (status shows the locks): ours is not native.
  Activate();
  Process(11, Ours("modem_simulator"), {"CUTTLEFISH_INSTANCE=1"});
  Hold(false, 99);  // only webRTC's
  const auto r = Detect();
  EXPECT_FALSE(r.native) << r.message;
  ASSERT_EQ(r.processes.size(), 1u);
  EXPECT_EQ(r.processes[0].kind, InstanceProcess::Kind::kOurs);
  EXPECT_NE(r.message.find("modem free"), std::string::npos) << r.message;
}

TEST_F(NativeDetectTest, DispatcherInFlightIsStartingNotNative) {
  // Between its exec and ours, or in its 2 s error delay.
  Activate();
  Process(10, "/usr/bin/run_cvd", {"CUTTLEFISH_INSTANCE=1"});
  Process(11, host_.prefix + "/dispatch/modem_simulator",
          {"CUTTLEFISH_INSTANCE=1"});
  Process(12, host_.prefix + "/dispatch/webRTC", {"CUTTLEFISH_INSTANCE=1"});
  const auto r = Detect();
  EXPECT_FALSE(r.native) << r.message;
  ASSERT_EQ(r.processes.size(), 3u);
  EXPECT_NE(r.message.find("starting or failing"), std::string::npos)
      << r.message;
  EXPECT_NE(r.message.find("modem_simulator (pid 11)"), std::string::npos)
      << r.message;
}

TEST_F(NativeDetectTest, OfficialRootComesFromTheFarm) {
  // A farm of an unmarked host package: its official programs are the
  // package's.
  Activate();
  const std::string package = Root() + "/fetched";
  Process(11, package + "/bin/modem_simulator", {"CUTTLEFISH_INSTANCE=1"});
  auto r = Detect();
  EXPECT_FALSE(r.native) << r.message;  // unknown origin without the farm
  EXPECT_NE(r.message.find("unknown origin"), std::string::npos) << r.message;
  r = Detect({package});
  EXPECT_TRUE(r.native) << r.message;
}

// A process whose program cannot be read (another user's: EACCES) could be
// one of the instance's: undetermined. One that is gone, or a kernel
// thread (no exe), is not counted.
TEST_F(NativeDetectTest, UnreadableExeIsUndetermined) {
  Activate();
  WriteFile(host_.proc_dir + "/41/exe", "");  // readlink: EINVAL
  MakeDir(host_.proc_dir + "/42", 0755);      // no exe: ENOENT
  const auto r = Detect();
  EXPECT_FALSE(r.native) << r.message;
  EXPECT_EQ(r.undetermined, 1);
  EXPECT_NE(r.message.find("undetermined (1 processes unreadable)"),
            std::string::npos)
      << r.message;
}

TEST_F(NativeDetectTest, UnreadableEnvironIsUndetermined) {
  Activate();
  Symlink(Official("modem_simulator"), host_.proc_dir + "/40/exe");
  const auto r = Detect();
  EXPECT_FALSE(r.native) << r.message;
  EXPECT_EQ(r.undetermined, 1);
  EXPECT_NE(r.message.find("undetermined (1 processes unreadable)"),
            std::string::npos)
      << r.message;
}

TEST_F(NativeDetectTest, OtherInstancesAndProgramsAreIgnored) {
  Activate();
  Process(20, Official("modem_simulator"), {"CUTTLEFISH_INSTANCE=2"});
  Process(21, Official("webRTC"), {"CUTTLEFISH_INSTANCE=cvd-3"});
  Process(22, "/usr/bin/bash", {"CUTTLEFISH_INSTANCE=1"});
  // A process whose exe or environ cannot be read (another user's).
  MakeDir(host_.proc_dir + "/23", 0755);
  const auto r = Detect();
  EXPECT_FALSE(r.native) << r.message;
  EXPECT_TRUE(r.processes.empty());
  EXPECT_NE(r.message.find("none of its programs runs"), std::string::npos);
}

TEST_F(NativeDetectTest, UnsetInstanceIsOneAndDeletedBinariesCount) {
  Activate();
  // Upstream's default instance; the binary replaced since it started.
  Process(30, Official("webRTC") + " (deleted)", {"HOME=/h"});
  const auto r = Detect();
  EXPECT_TRUE(r.native);
  ASSERT_EQ(r.processes.size(), 1u);
  EXPECT_EQ(r.processes[0].exe, Official("webRTC"));
}

TEST_F(NativeDetectTest, StartingGroupIsNotNative) {
  // run_cvd before it starts the modem and webRTC.
  Activate();
  Process(10, "/usr/bin/run_cvd", {"CUTTLEFISH_INSTANCE=1"});
  EXPECT_FALSE(Detect().native);
}

TEST_F(NativeDetectTest, UnreadableLockTableIsAnError) {
  std::filesystem::remove(host_.proc_locks);
  EXPECT_FALSE(DetectNativeUnderActivation(host_, 1));
}

// ---------------------------------------------------------------- Compat

const std::set<std::string> kModemFlags = {"server_fds", "sim_type"};
const std::set<std::string> kWebRtcFlags = {
    "action_servers", "audio_server_fd",   "client_dir",
    "command_fd",     "confui_in_fd",      "confui_out_fd",
    "frame_server_fd", "gamepad_fd",       "kernel_log_events_fd",
    "keyboard_fd",    "mouse_fd",          "multitouch",
    "rotary_fd",      "sensors_fd",        "switches_fd",
    "touch_fds"};

TEST(Compat, GeneratedManifestHasRunCvdsFlags) {
  auto m = LoadManifest(CFVL_COMPAT_MANIFEST);
  ASSERT_TRUE(m) << m.error();
  EXPECT_EQ(m->upstream_tag, "v1.57.15");
  EXPECT_EQ(m->upstream_commit, "de4c8b977427d96cb387876232f8492e1a765960");
  EXPECT_EQ(m->argv_flags.at("modem_simulator"), kModemFlags);
  EXPECT_EQ(m->argv_flags.at("webRTC"), kWebRtcFlags);
  EXPECT_TRUE(m->qualified_hosts.empty());
  EXPECT_EQ(m->base_min_version, "1.57.15~");
  EXPECT_EQ(m->base_below_version, "1.58~");
  std::set<std::string> modem_keys;
  for (const auto& key : m->config_keys.at("modem_simulator")) {
    modem_keys.insert(key.key);
  }
  EXPECT_EQ(modem_keys, (std::set<std::string>{
                            "root_dir",
                            "instances.<id>.modem_simulator_host_id",
                            "instances.<id>.ril_ipaddr",
                            "instances.<id>.ril_prefixlen",
                            "instances.<id>.ril_gateway",
                            "instances.<id>.ril_dns"}));
  ASSERT_EQ(m->config_keys.at("webRTC").size(), 1u);
  EXPECT_EQ(m->config_keys.at("webRTC")[0].key, "instances.<id>.enable_audio");
}

std::string SampleManifest(const std::string& qualified = "") {
  return R"({"schema": 1,
    "upstream": {"tag": "v1.57.15", "commit": "de4c8b9"},
    "cuttlefish_base": {"min_version": "1.57.15~", "below_version": "1.58~"},
    "qualified_hosts": [)" +
         qualified + R"(],
    "argv_flags": {"modem_simulator": {"flags": ["sim_type", "server_fds"]},
                   "webRTC": {"flags": ["command_fd"]}},
    "config_keys": {"modem_simulator": [
        {"key": "root_dir", "type": "string"},
        {"key": "instances.<id>.ril_prefixlen", "type": "unsigned"},
        {"key": "instances.<id>.modem_simulator_host_id", "type": "integer"},
        {"key": "instances.<id>.enable_audio", "type": "boolean"}]}})";
}

TEST(Compat, ArgvFlags) {
  auto m = ParseManifest("m", SampleManifest());
  ASSERT_TRUE(m) << m.error();
  auto check = [&](std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& a : args) {
      argv.push_back(a.data());
    }
    return CheckArgvFlags(*m, "modem_simulator", argv.size(), argv.data());
  };
  EXPECT_TRUE(check({"/farm/bin/modem_simulator", "-sim_type=1",
                     "-server_fds=3"}));
  EXPECT_TRUE(check({"x", "--sim_type=2", "--server_fds=3,4"}));
  EXPECT_TRUE(check({"x"}));
  for (const char* bad :
       {"-call_audio_state_fd=5", "-modem_call_audio_state_fd=5", "3",
        "-", "--", "-sim-type=1", "---sim_type=1", "-=1"}) {
    auto r = check({"x", "-sim_type=1", bad});
    ASSERT_FALSE(r) << bad;
    EXPECT_NE(r.error().find("argument 2"), std::string::npos) << r.error();
    EXPECT_NE(r.error().find("Fix: "), std::string::npos) << r.error();
  }
}

TEST(Compat, ConfigKeys) {
  auto m = ParseManifest("m", SampleManifest());
  ASSERT_TRUE(m) << m.error();
  auto config = [](const std::string& text) { return *json::Parse(text); };
  EXPECT_TRUE(CheckConfigKeys(
      *m, "modem_simulator",
      config(R"({"root_dir": "/r", "instances": {"4": {"ril_prefixlen": 30,
          "modem_simulator_host_id": 1004, "enable_audio": true}}})"),
      "c.json", 4));
  auto missing = CheckConfigKeys(
      *m, "modem_simulator",
      config(R"({"root_dir": "/r", "instances": {"4": {"ril_prefixlen": 30,
          "enable_audio": true}}})"),
      "c.json", 4);
  ASSERT_FALSE(missing);
  EXPECT_NE(missing.error().find("instances.4.modem_simulator_host_id"),
            std::string::npos)
      << missing.error();
  EXPECT_NE(missing.error().find("is missing"), std::string::npos);
  auto other_instance = CheckConfigKeys(
      *m, "modem_simulator",
      config(R"({"root_dir": "/r", "instances": {"4": {"ril_prefixlen": 30,
          "modem_simulator_host_id": 1004, "enable_audio": true}}})"),
      "c.json", 5);
  EXPECT_FALSE(other_instance);
  for (const char* wrong :
       {R"({"root_dir": 1, "instances": {"4": {"ril_prefixlen": 30,
            "modem_simulator_host_id": 1004, "enable_audio": true}}})",
        R"({"root_dir": "/r", "instances": {"4": {"ril_prefixlen": -1,
            "modem_simulator_host_id": 1004, "enable_audio": true}}})",
        R"({"root_dir": "/r", "instances": {"4": {"ril_prefixlen": 30,
            "modem_simulator_host_id": 1.5, "enable_audio": true}}})",
        R"({"root_dir": "/r", "instances": {"4": {"ril_prefixlen": 30,
            "modem_simulator_host_id": 1004, "enable_audio": "true"}}})"}) {
    auto r = CheckConfigKeys(*m, "modem_simulator", config(wrong), "c.json", 4);
    ASSERT_FALSE(r) << wrong;
    EXPECT_NE(r.error().find(", not a"), std::string::npos) << r.error();
  }
}

TEST(Compat, RefusesInvalidManifests) {
  EXPECT_FALSE(ParseManifest("m", "{}"));
  std::string extra = SampleManifest();
  extra.insert(1, "\"surprise\": 1, ");
  EXPECT_FALSE(ParseManifest("m", extra));
  EXPECT_FALSE(ParseManifest(
      "m", SampleManifest(R"({"arch": "arm64", "cuttlefish_base": "1.57.15",
          "sha256": {"run_cvd": "00"}})")));
  std::string schema2 = SampleManifest();
  schema2.replace(schema2.find("\"schema\": 1"), 11, "\"schema\": 2");
  EXPECT_FALSE(ParseManifest("m", schema2));
}

TEST(Compat, QualifiedHostsMatchEveryFile) {
  const std::string a(64, 'a');
  const std::string b(64, 'b');
  auto m = ParseManifest(
      "m", SampleManifest(R"({"arch": "arm64", "cuttlefish_base": "1.57.15",
          "sha256": {"assemble_cvd": ")" + a + R"(", "modem_simulator": ")" +
                          a + R"(", "run_cvd": ")" + a + R"(", "webRTC": ")" +
                          a + R"("}})"));
  ASSERT_TRUE(m) << m.error();
  HostFingerprint fp;
  for (const char* name : kFingerprintFiles) {
    fp.sha256.emplace_back(name, a);
  }
  EXPECT_TRUE(IsQualified(*m, "arm64", fp));
  EXPECT_FALSE(IsQualified(*m, "amd64", fp));
  fp.sha256[2].second = b;
  EXPECT_FALSE(IsQualified(*m, "arm64", fp));
}

// ------------------------------------------------- Debian versions

// Pairs in dpkg's order (a < b), from dpkg's own tests and the versions of
// the Cuttlefish APT channels.
const std::pair<const char*, const char*> kAscending[] = {
    {"1.0~rc1", "1.0"},
    {"1.0", "1.0-1"},
    {"1.0-1", "1.0.1"},
    {"1.0~", "1.0"},
    {"1.0~~", "1.0~"},
    {"1.0~~a", "1.0~"},
    {"1.0", "1.0a"},
    {"1.0a", "1.0+"},
    {"1.0+", "1.0."},
    {"1.9", "1.10"},
    {"1.010", "1.11"},
    {"9.99", "1:0.1"},
    {"1:9", "2:0"},
    {"1.57~git202611170015.de4c8b97", "1.57.15~"},
    {"1.57.15~", "1.57.15"},
    {"1.57.15", "1.57.15+deb12u1"},
    {"1.57.15+deb12u1", "1.57.15+deb12u2"},
    {"1.57.15+deb12u2", "1.57.16"},
    {"1.57.99", "1.58~"},
    {"1.58~", "1.58~git1"},
    {"1.58~git1", "1.58"},
    {"1.58~", "1.59~git202612032038.b9bcd432"},
    {"1.59~git202612032038.b9bcd432", "1.59.0~git1"},
    {"1.59.0~git1", "1.60.0~git202612090655.952871f4"},
    {"1.0-1~bpo1", "1.0-1"},
    {"1.0-1", "1.0-1.1"},
    // Leading zeros are not significant.
    {"1.0007", "1.8"},
    {"1.0-007", "1.0-8"},
    {"007:1.0", "8:0.1"},
    // The longest epoch the parser takes: 9 digits.
    {"8:1.0", "999999999:0"},
    // Digit runs longer than any integer type: compared as digit strings.
    {"1.99999999999999999999", "1.100000000000000000000"},
    {"1.00000000000000000000000000001", "1.2"},
    {"1.123456789012345678901234567890", "1.123456789012345678901234567891"},
};

// Equal for dpkg, though written differently.
const std::pair<const char*, const char*> kEqual[] = {
    {"0:1.0", "1.0"},
    {"1.001", "1.1"},
    {"1.0-0", "1.0"},
    {"0001:1.0", "1:1.0"},
    {"1.000000000000000000000000000000000000001", "1.1"},
};

TEST(DebianVersion, OrdersAsDpkg) {
  for (const auto& [a, b] : kAscending) {
    EXPECT_EQ(CompareDebianVersions(a, b), -1) << a << " < " << b;
    EXPECT_EQ(CompareDebianVersions(b, a), 1) << b << " > " << a;
    EXPECT_EQ(CompareDebianVersions(a, a), 0) << a;
  }
  for (const auto& [a, b] : kEqual) {
    EXPECT_EQ(CompareDebianVersions(a, b), 0) << a << " == " << b;
    EXPECT_EQ(CompareDebianVersions(b, a), 0) << b << " == " << a;
  }
  // The upstream version takes the hyphens but the last one.
  EXPECT_EQ(CompareDebianVersions("1.0-2-1", "1.0-10-1"), -1);
}

TEST(DebianVersion, InvalidVersionsAreErrors) {
  for (const char* bad : {"", "a1.0", ":1.0", "x:1.0", "1.0-", "1.0 1",
                          "1.0\n", "1.0_1", "1:", "1.0-1:2"}) {
    EXPECT_FALSE(CompareDebianVersions(bad, "1.0")) << '"' << bad << '"';
    EXPECT_FALSE(CompareDebianVersions("1.0", bad)) << '"' << bad << '"';
  }
  // A 10-digit epoch: refused (dpkg takes up to INT_MAX; no Cuttlefish
  // package has an epoch, so the stricter parse refuses nothing real).
  EXPECT_FALSE(CompareDebianVersions("1000000000:1.0", "1.0"));
  EXPECT_FALSE(CompareDebianVersions("0000000001:1.0", "1.0"));
}

// An embedded NUL is not a version character, wherever it is (strchr()
// would match it as the terminator).
TEST(DebianVersion, AnEmbeddedNulIsAnError) {
  using namespace std::string_view_literals;
  for (std::string_view bad : {"1.0\0"sv, "1.0\0001"sv, "1\0.0"sv,
                               "1.0-1\0"sv, "1.0-1\0002"sv, "1:1.0\0"sv,
                               "1.57.15\0~"sv}) {
    auto r = CompareDebianVersions(bad, "1.0");
    EXPECT_FALSE(r) << '"' << bad << '"';
    if (!r) {
      EXPECT_NE(r.error().find("character"), std::string::npos) << r.error();
      // The NUL is spelled out, not embedded: the message is one C string.
      EXPECT_EQ(r.error().find('\0'), std::string::npos) << r.error();
      EXPECT_NE(r.error().find("'\\x00'"), std::string::npos) << r.error();
    }
    EXPECT_FALSE(CompareDebianVersions("1.0", bad)) << '"' << bad << '"';
  }
  // The same characters without the NUL are a version.
  EXPECT_TRUE(CompareDebianVersions("1.01", "1.0"));
}

// The same pairs through dpkg itself, where the build host has it.
TEST(DebianVersion, AgreesWithDpkg) {
  if (access("/usr/bin/dpkg", X_OK) != 0) {
    GTEST_SKIP() << "no /usr/bin/dpkg";
  }
  for (const auto& [a, b] : kAscending) {
    const std::string command =
        std::string("/usr/bin/dpkg --compare-versions '") + a + "' lt '" + b +
        "'";
    EXPECT_EQ(std::system(command.c_str()), 0) << command;
  }
  for (const auto& [a, b] : kEqual) {
    const std::string command =
        std::string("/usr/bin/dpkg --compare-versions '") + a + "' eq '" + b +
        "'";
    EXPECT_EQ(std::system(command.c_str()), 0) << command;
  }
}

TEST(DebianVersion, TheShippedLineIs1_57FromThe15th) {
  auto m = LoadManifest(CFVL_COMPAT_MANIFEST);
  ASSERT_TRUE(m) << m.error();
  EXPECT_EQ(BaseLine(*m), ">= 1.57.15~, << 1.58~");
  for (const char* in : {"1.57.15", "1.57.15~rc1", "1.57.15+deb12u1",
                         "1.57.16", "1.57.99-1", "0:1.57.15"}) {
    auto r = CheckBaseLine(*m, std::string(in));
    ASSERT_TRUE(r) << in << ": " << r.error();
    EXPECT_EQ(*r, in);
  }
  for (const char* out : {"1.57.14", "1.57.14+deb12u9", "1.57~git1",
                          "1.58~", "1.58", "1.59~git202612032038.b9bcd432",
                          "1.60.0~git1", "1:1.57.15", "1:1.0"}) {
    auto r = CheckBaseLine(*m, std::string(out));
    ASSERT_FALSE(r) << out;
    EXPECT_NE(r.error().find("cuttlefish-base " + std::string(out) +
                             " is installed, outside"),
              std::string::npos)
        << r.error();
    EXPECT_NE(r.error().find(">= 1.57.15~, << 1.58~"), std::string::npos);
    EXPECT_NE(r.error().find("allow_unqualified_host does not apply"),
              std::string::npos);
  }
}

TEST(DebianVersion, AnUnknownVersionIsOutsideTheLine) {
  auto m = LoadManifest(CFVL_COMPAT_MANIFEST);
  ASSERT_TRUE(m) << m.error();
  auto r = CheckBaseLine(
      *m, tl::unexpected(std::string(
              "cuttlefish-base is not installed (dpkg-query: \"\"). Fix: "
              "install cuttlefish-base")));
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("cannot be determined (cuttlefish-base is not "
                           "installed (dpkg-query: \"\"))"),
            std::string::npos)
      << r.error();
  // One Fix only: the line's.
  EXPECT_EQ(r.error().find("Fix:"), r.error().rfind("Fix:")) << r.error();
  EXPECT_NE(r.error().find("allow_unqualified_host does not apply"),
            std::string::npos);
  r = CheckBaseLine(*m, std::string("not a version"));
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("cannot be compared"), std::string::npos);
}

// RunDpkgQuery, with stand-ins for dpkg-query.
std::string StandIn(const TempDir& dir, const std::string& name,
                    const std::string& body) {
  const std::string path = dir.path() + "/" + name;
  WriteFile(path, "#!/bin/sh\n" + body + "\n", 0755);
  return path;
}

TEST(DpkgQuery, TheBoundsAre5SecondsAnd4KiB) {
  const DpkgQuery query;
  EXPECT_EQ(query.program, "/usr/bin/dpkg-query");
  EXPECT_EQ(query.timeout_ms, 5000);
  EXPECT_EQ(query.max_output, 4096u);
}

TEST(DpkgQuery, AnAnswerWithinTheBoundsIsTheVersion) {
  TempDir dir;
  DpkgQuery query;
  query.program = StandIn(dir, "ok", "printf 'installed 1.57.15'");
  auto v = RunDpkgQuery(query);
  ASSERT_TRUE(v) << v.error();
  EXPECT_EQ(*v, "1.57.15");
  // Exactly max_output bytes are taken.
  query.program = StandIn(dir, "full",
                          "printf 'installed '; head -c 4086 /dev/zero | "
                          "tr '\\0' 1");
  v = RunDpkgQuery(query);
  ASSERT_TRUE(v) << v.error();
  EXPECT_EQ(v->size(), 4086u);
}

TEST(DpkgQuery, NoAnswerWithinTheTimeIsRefused) {
  TempDir dir;
  DpkgQuery query;
  query.timeout_ms = 300;
  for (const char* body :
       {"exec sleep 30",
        // A complete answer, but it does not exit.
        "printf 'installed 1.57.15'; exec sleep 30",
        // Its output closed, but it does not exit.
        "printf 'installed 1.57.15'; exec >&-; exec sleep 30"}) {
    query.program = StandIn(dir, "slow", body);
    const auto start = std::chrono::steady_clock::now();
    auto v = RunDpkgQuery(query);
    const auto took = std::chrono::steady_clock::now() - start;
    ASSERT_FALSE(v) << body;
    EXPECT_NE(v.error().find(query.program + " did not answer within 300 ms "
                             "(killed)"),
              std::string::npos)
        << v.error();
    EXPECT_LT(took, std::chrono::seconds(5)) << body;
  }
  query.timeout_ms = 1000;
  query.program = StandIn(dir, "slow", "exec sleep 30");
  auto v = RunDpkgQuery(query);
  ASSERT_FALSE(v);
  EXPECT_NE(v.error().find("did not answer within 1 s"), std::string::npos)
      << v.error();
}

TEST(DpkgQuery, MoreThanTheOutputBoundIsRefused) {
  TempDir dir;
  DpkgQuery query;
  for (const char* body :
       {"printf 'installed '; head -c 4087 /dev/zero | tr '\\0' 1",
        "printf 'installed 1.57.15'; exec cat /dev/zero"}) {
    query.program = StandIn(dir, "long", body);
    const auto start = std::chrono::steady_clock::now();
    auto v = RunDpkgQuery(query);
    const auto took = std::chrono::steady_clock::now() - start;
    ASSERT_FALSE(v) << body;
    EXPECT_NE(v.error().find(query.program +
                             " wrote more than 4096 bytes (killed)"),
              std::string::npos)
        << v.error();
    EXPECT_LT(took, std::chrono::seconds(5)) << body;
  }
}

TEST(DpkgQuery, AnUnknownPackageOrProgramIsAnError) {
  TempDir dir;
  DpkgQuery query;
  query.program = StandIn(dir, "absent",
                          "echo 'no packages found' >&2; exit 1");
  auto v = RunDpkgQuery(query);
  ASSERT_FALSE(v);
  EXPECT_NE(v.error().find("cuttlefish-base is not installed"),
            std::string::npos)
      << v.error();
  query.program = dir.path() + "/missing";
  v = RunDpkgQuery(query);
  ASSERT_FALSE(v);
  EXPECT_NE(v.error().find("cannot run " + query.program), std::string::npos)
      << v.error();
}

TEST(Compat, FingerprintsTheFourOfficialBinaries) {
  TempDir dir;
  for (const char* name : kFingerprintFiles) {
    WriteFile(dir.path() + "/bin/" + name, name);
  }
  auto fp = ComputeHostFingerprint(dir.path());
  ASSERT_TRUE(fp) << fp.error();
  ASSERT_EQ(fp->sha256.size(), 4u);
  EXPECT_EQ(fp->sha256[2].first, "run_cvd");
  EXPECT_EQ(fp->sha256[2].second, Sha256Hex("run_cvd"));
  EXPECT_EQ(fp->Describe().find("assemble_cvd=" + Sha256Hex("assemble_cvd")),
            0u);
  std::filesystem::remove(dir.path() + "/bin/webRTC");
  EXPECT_FALSE(ComputeHostFingerprint(dir.path()));
}

// ---------------------------------------------------------------- Runtime

class RuntimeTest : public ::testing::Test {
 protected:
  RuntimeTest() : host_(TestHost(dir_.path())) {
    MakeDir(dir_.path() + "/run", 0755);
    MakeDir(host_.run_dir, 01770);
  }
  TempDir dir_;
  Host host_;
};

TEST_F(RuntimeTest, RunDirOwnerAndMode) {
  EXPECT_TRUE(CheckRunDir(host_, getegid()));
  ASSERT_EQ(chmod(host_.run_dir.c_str(), 0770), 0);
  auto r = CheckRunDir(host_, getegid());
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("mode 0770"), std::string::npos) << r.error();
  EXPECT_NE(r.error().find("Fix: "), std::string::npos);
  ASSERT_EQ(chmod(host_.run_dir.c_str(), 01770), 0);
  EXPECT_FALSE(CheckRunDir(host_, getegid() + 1));
  Host other = host_;
  other.run_owner = geteuid() + 1;
  EXPECT_FALSE(CheckRunDir(other, getegid()));
}

TEST_F(RuntimeTest, RunDirMissingOrALink) {
  std::filesystem::remove(host_.run_dir);
  auto r = CheckRunDir(host_, getegid());
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("tmpfiles"), std::string::npos) << r.error();
  MakeDir(dir_.path() + "/elsewhere", 01770);
  Symlink(dir_.path() + "/elsewhere", host_.run_dir);
  r = CheckRunDir(host_, getegid());
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("symbolic link"), std::string::npos) << r.error();
}

TEST_F(RuntimeTest, InstanceDirIsCreatedPrivate) {
  const mode_t old = umask(0277);  // would give 0500 to a plain mkdir
  auto dir = EnsureInstanceDir(host_, 4);
  umask(old);
  ASSERT_TRUE(dir) << dir.error();
  EXPECT_EQ(*dir, host_.run_dir + "/instance-4");
  struct stat st {};
  ASSERT_EQ(lstat(dir->c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 07777, 0700u);
  EXPECT_EQ(st.st_uid, geteuid());
  EXPECT_TRUE(EnsureInstanceDir(host_, 4));  // existing, correct
  EXPECT_TRUE(CheckStateSocketDir(*dir));
}

TEST_F(RuntimeTest, InstanceDirOfTheWrongModeOrALink) {
  MakeDir(host_.run_dir + "/instance-1", 0755);
  auto r = EnsureInstanceDir(host_, 1);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("mode 0755"), std::string::npos) << r.error();
  MakeDir(dir_.path() + "/private", 0700);
  Symlink(dir_.path() + "/private", host_.run_dir + "/instance-2");
  r = EnsureInstanceDir(host_, 2);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("not a directory"), std::string::npos) << r.error();
}

TEST_F(RuntimeTest, StateSocketDirRules) {
  MakeDir(dir_.path() + "/group-writable", 0770);
  EXPECT_FALSE(CheckStateSocketDir(dir_.path() + "/group-writable"));
  MakeDir(dir_.path() + "/private", 0700);
  EXPECT_TRUE(CheckStateSocketDir(dir_.path() + "/private"));
  Symlink(dir_.path() + "/private", dir_.path() + "/link");
  auto r = CheckStateSocketDir(dir_.path() + "/link");
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().find("not canonical"), std::string::npos) << r.error();
  EXPECT_FALSE(CheckStateSocketDir("/tmp"));
  EXPECT_FALSE(CheckStateSocketDir(dir_.path() + "/missing"));
}

// ---------------------------------------------------------------- Validator

class ValidatorTest : public ::testing::Test {
 protected:
  ValidatorTest() : host_(TestHost(dir_.path())) {
    MakeDir(host_.etc_dir, 0755);
    Symlink("/dev/null", host_.dev_dir + "/cuttlefish-virtuallte/A");
    Symlink("/dev/null", host_.dev_dir + "/cuttlefish-virtuallte/A2");
    Symlink("/dev/zero", host_.dev_dir + "/cuttlefish-virtuallte/B");
    WriteFile(host_.proc_dir + "/asound/card2/id", "Modem\n");
    Symlink("card2", host_.proc_dir + "/asound/Modem");
    WriteFile(host_.proc_dir + "/asound/card3/id", "Other\n");
    MakeDir(dir_.path() + "/sockets", 0755);
    Symlink(dir_.path() + "/sockets", dir_.path() + "/sockets-link");
  }

  void Write(int n, const std::string& user, const std::string& device,
             const std::string& audio) {
    WriteFile(ActivationPath(host_, n),
              "user=" + user + "\nmbim_device=" + host_.dev_dir +
                  "/cuttlefish-virtuallte/" + device + "\n" + audio + "\n");
  }

  // Exactly one problem, mentioning every one of `words`.
  void ExpectOneProblem(std::initializer_list<std::string> words) {
    auto problems = ValidateActivations(host_);
    ASSERT_EQ(problems.size(), 1u) << ::testing::PrintToString(problems);
    for (const std::string& word : words) {
      EXPECT_NE(problems[0].find(word), std::string::npos)
          << word << " not in: " << problems[0];
    }
  }

  TempDir dir_;
  Host host_;
};

TEST_F(ValidatorTest, DistinctInstancesPass) {
  Write(1, "tester", "A", "audio_device=hw:2,0");
  Write(2, "tester", "B", "audio_device=hw:3,0");
  Write(3, "tester", "C", "audio_socket=" + dir_.path() + "/sockets/3");
  WriteFile(host_.etc_dir + "/README", "not an activation file");
  EXPECT_EQ(ValidateActivations(host_), std::vector<std::string>());
}

TEST_F(ValidatorTest, NoDirectoryPasses) {
  host_.etc_dir = dir_.path() + "/missing";
  EXPECT_EQ(ValidateActivations(host_), std::vector<std::string>());
}

TEST_F(ValidatorTest, SameMbimDeviceThroughTwoLinks) {
  Write(1, "tester", "A", "audio_device=hw:2,0");
  Write(2, "tester", "A2", "audio_device=hw:3,0");
  ExpectOneProblem({ActivationPath(host_, 2), ActivationPath(host_, 1),
                    "MBIM device 1:3"});
}

TEST_F(ValidatorTest, SameMbimDevicePathWhenItExists) {
  Write(1, "tester", "A", "audio_device=hw:2,0");
  Write(2, "tester", "A", "audio_device=hw:3,0");
  ExpectOneProblem({ActivationPath(host_, 2), "MBIM device path"});
}

TEST_F(ValidatorTest, SameMissingMbimDevicePath) {
  Write(1, "tester", "Gone", "audio_device=hw:2,0");
  Write(2, "tester", "Gone", "audio_device=hw:3,0");
  ExpectOneProblem({"MBIM device path", "Gone"});
}

TEST_F(ValidatorTest, SameSoundCardUnderTwoNames) {
  Write(1, "tester", "A", "audio_device=hw:2,0");
  Write(2, "tester", "B", "audio_device=plughw:CARD=Modem,DEV=1");
  ExpectOneProblem({ActivationPath(host_, 2), "sound card Modem"});
}

TEST_F(ValidatorTest, SameAudioSocketThroughALink) {
  Write(1, "tester", "A", "audio_socket=" + dir_.path() + "/sockets/s");
  Write(2, "tester", "B", "audio_socket=" + dir_.path() + "/sockets-link/s");
  ExpectOneProblem({"audio socket " + dir_.path() + "/sockets/s"});
}

TEST_F(ValidatorTest, BadUsers) {
  Write(1, "nobody-here", "A", "audio_device=hw:2,0");
  ExpectOneProblem({"user nobody-here does not exist"});
  Write(1, "outsider", "A", "audio_device=hw:2,0");
  ExpectOneProblem({"user outsider is not in the group cuttlefish-virtuallte",
                    "usermod -aG"});
}

TEST_F(ValidatorTest, InvalidFilesAndNames) {
  Write(1, "tester", "A", "audio_device=hw:2,0");
  WriteFile(host_.etc_dir + "/instance-01.conf", "user=tester\n");
  ExpectOneProblem({"instance-01.conf", "leading zeros"});
  std::filesystem::remove(host_.etc_dir + "/instance-01.conf");
  WriteFile(ActivationPath(host_, 2), "user=tester\nbogus=1\n");
  ExpectOneProblem({ActivationPath(host_, 2), "unknown key"});
}

}  // namespace
}  // namespace cuttlefish::dispatch
