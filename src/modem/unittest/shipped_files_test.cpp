//
// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// The XML files installed with the modem (src/modem/etc/files), parsed with
// the tinyxml2 of the build system: directly, and through the modem's own
// loaders, which find them under $ANDROID_HOST_OUT/etc/modem_simulator/files.
//
// CFVL_MODEM_ETC_FILES_DIR is set by the build to src/modem/etc/files.

#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <tinyxml2.h>

#include "cuttlefish/common/libs/fs/shared_fd.h"
#include "cuttlefish/host/commands/modem_simulator/channel_monitor.h"
#include "cuttlefish/host/commands/modem_simulator/modem_simulator.h"
#include "cuttlefish/host/commands/modem_simulator/nvram_config.h"

#include "iccfile.h"
#include "instance_config_fixture.h"

namespace cuttlefish {
namespace {

namespace fs = std::filesystem;

const std::string kShippedDir = CFVL_MODEM_ETC_FILES_DIR;

// --- The files themselves, as tinyxml2 reads them.

// Text of the first element named `name` below `parent`, depth first.
const tinyxml2::XMLElement* FindElement(const tinyxml2::XMLElement* parent,
                                        const char* name) {
  for (auto* child = parent->FirstChildElement(); child;
       child = child->NextSiblingElement()) {
    if (std::string(child->Name()) == name) {
      return child;
    }
    if (auto* found = FindElement(child, name)) {
      return found;
    }
  }
  return nullptr;
}

// Answer of the READ BINARY (B0) of the EF with `id`.
std::string ReadBinaryAnswer(const tinyxml2::XMLElement* root, const char* id) {
  std::vector<const tinyxml2::XMLElement*> stack = {root};
  while (!stack.empty()) {
    auto* element = stack.back();
    stack.pop_back();
    const char* element_id = element->Attribute("id");
    if (std::string(element->Name()) == "EF" && element_id &&
        std::string(element_id) == id) {
      for (auto* simio = element->FirstChildElement("SIMIO"); simio;
           simio = simio->NextSiblingElement("SIMIO")) {
        const char* cmd = simio->Attribute("cmd");
        if (cmd && std::string(cmd) == "B0" && simio->GetText()) {
          return simio->GetText();
        }
      }
      return "";
    }
    for (auto* child = element->FirstChildElement(); child;
         child = child->NextSiblingElement()) {
      stack.push_back(child);
    }
  }
  return "";
}

struct ProfileExpectation {
  const char* file;
  const char* cimi;
  const char* iccid_answer;
};

TEST(ShippedIccProfiles, ParseWithKnownValues) {
  const ProfileExpectation expectations[] = {
      {"iccprofile_for_sim0.xml", "311740123456789",
       "144,0,98683081462002318379"},
      {"iccprofile_for_sim0_for_CtsCarrierApiTestCases.xml", nullptr,
       "144,0,98683081462002318379"},
      {"iccprofile_for_sim1.xml", nullptr, "144,0,98683081462002318389"},
      {"iccprofile_for_sim1_for_CtsCarrierApiTestCases.xml", nullptr,
       "144,0,98683081462002318389"},
  };
  for (const auto& expected : expectations) {
    SCOPED_TRACE(expected.file);
    tinyxml2::XMLDocument doc;
    const std::string path = kShippedDir + "/" + expected.file;
    ASSERT_EQ(doc.LoadFile(path.c_str()), tinyxml2::XML_SUCCESS);
    const tinyxml2::XMLElement* root = doc.RootElement();
    ASSERT_NE(root, nullptr);
    EXPECT_STREQ(root->Name(), "IccProfile");
    auto* cimi = FindElement(root, "CIMI");
    ASSERT_NE(cimi, nullptr);
    ASSERT_NE(cimi->GetText(), nullptr);
    EXPECT_EQ(std::string(cimi->GetText()).size(), 15u);
    if (expected.cimi) {
      EXPECT_STREQ(cimi->GetText(), expected.cimi);
    }
    EXPECT_EQ(ReadBinaryAnswer(root, "2FE2"), expected.iccid_answer);
  }
}

TEST(ShippedNumericOperator, ParseWithKnownValues) {
  tinyxml2::XMLDocument doc;
  const std::string path = kShippedDir + "/numeric_operator.xml";
  ASSERT_EQ(doc.LoadFile(path.c_str()), tinyxml2::XML_SUCCESS);
  auto* resources = doc.RootElement();
  ASSERT_NE(resources, nullptr);
  auto* array = resources->FirstChildElement("string-array");
  ASSERT_NE(array, nullptr);
  std::vector<std::pair<std::string, std::string>> items;
  for (auto* item = array->FirstChildElement("item"); item;
       item = item->NextSiblingElement("item")) {
    const char* numeric = item->Attribute("numeric");
    ASSERT_NE(numeric, nullptr);
    ASSERT_NE(item->GetText(), nullptr);
    items.emplace_back(numeric, item->GetText());
  }
  EXPECT_EQ(items.size(), 13u);
  auto names = [&items](const std::string& numeric) {
    for (const auto& [n, text] : items) {
      if (n == numeric) {
        return text;
      }
    }
    return std::string();
  };
  EXPECT_EQ(names("311740"), "TelAlaska=TelAlaska");
  EXPECT_EQ(names("310260"), "T-Mobile=TMOBILE");
  EXPECT_EQ(names("46011"), "China Telecom=CT");
}

// --- The same files through the modem.
//
// Modem 0 has no per-instance profile, so its SIM service loads the shipped
// iccprofile_for_sim0.xml. Modem 1 gets the test profile of iccfile.h, whose
// PLMN 46011 is not in the network service's built-in list, so the network
// service looks its names up in the shipped numeric_operator.xml.

const std::string kTmpDir = std::string(fs::temp_directory_path()) +
                            "/cuttlefish_shipped_files_" +
                            std::to_string(getpid());

struct TestModem {
  SharedFD ril_side;  // The RIL's end of the socket pair.
  std::unique_ptr<Client> modem_side;
  std::unique_ptr<ModemSimulator> simulator;
};

class ShippedFilesModemTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    auto instance = testing::WriteTestInstanceConfig(kTmpDir);
    ASSERT_NE(instance, nullptr);

    const std::string host_out = kTmpDir + "/host";
    const std::string files = host_out + "/etc/modem_simulator/files";
    fs::create_directories(files);
    for (const auto& entry : fs::directory_iterator(kShippedDir)) {
      fs::copy_file(entry.path(), files + "/" + entry.path().filename().string(),
                    fs::copy_options::overwrite_existing);
    }
    ::setenv("ANDROID_HOST_OUT", host_out.c_str(), 1);

    std::ofstream profile(instance->PerInstancePath("iccprofile_for_sim1.xml"));
    profile << std::string(myiccfile);
    profile.close();

    NvramConfig::InitNvramConfigService(2, 1);
    for (int id = 0; id < 2; ++id) {
      SharedFD ril_fd, modem_fd;
      ASSERT_TRUE(SharedFD::SocketPair(AF_LOCAL, SOCK_STREAM, 0, &ril_fd,
                                       &modem_fd));
      auto& modem = modems_[id];
      modem.ril_side = ril_fd;
      modem.modem_side = std::make_unique<Client>(modem_fd);
      modem.simulator = std::make_unique<ModemSimulator>(id);
      SharedFD server;
      modem.simulator->Initialize(
          std::make_unique<ChannelMonitor>(*modem.simulator, server));
    }
  }

  static void TearDownTestSuite() {
    for (auto& modem : modems_) {
      modem.simulator.reset();
      modem.modem_side.reset();
      modem.ril_side->Close();
    }
    fs::remove_all(kTmpDir);
  }

  // Sends `command` to modem `id` and returns the lines it answers, up to and
  // including the final OK or error.
  static std::vector<std::string> Command(int id, std::string command) {
    auto& modem = modems_[id];
    modem.simulator->DispatchCommand(*modem.modem_side, command);
    std::vector<std::string> lines;
    std::string pending;
    while (true) {
      char buffer[4096];
      auto read = modem.ril_side->Read(buffer, sizeof(buffer));
      if (read.value_or(0) == 0) {
        return lines;
      }
      pending.append(buffer, *read);
      size_t end;
      while ((end = pending.find_first_of("\r\n")) != std::string::npos) {
        std::string line = pending.substr(0, end);
        pending.erase(0, end + 1);
        if (line.empty()) {
          continue;
        }
        lines.push_back(line);
        if (line == "OK" || line.rfind("ERROR", 0) == 0 ||
            line.rfind("+CME ERROR", 0) == 0) {
          return lines;
        }
      }
    }
  }

  static bool Contains(const std::vector<std::string>& lines,
                       const std::string& text) {
    return std::any_of(lines.begin(), lines.end(), [&text](const auto& line) {
      return line.find(text) != std::string::npos;
    });
  }

  static TestModem modems_[2];
};

TestModem ShippedFilesModemTest::modems_[2];

TEST_F(ShippedFilesModemTest, SimServiceLoadsShippedProfile) {
  auto imsi = Command(0, "AT+CIMI");
  EXPECT_TRUE(Contains(imsi, "311740123456789")) << ::testing::PrintToString(imsi);
  EXPECT_EQ(imsi.back(), "OK");

  auto iccid = Command(0, "AT+CRSM=176,12258,0,0,10");
  EXPECT_TRUE(Contains(iccid, "+CRSM: 144,0,98683081462002318379"))
      << ::testing::PrintToString(iccid);
}

TEST_F(ShippedFilesModemTest, NetworkServiceNamesOperatorFromShippedList) {
  auto imsi = Command(1, "AT+CIMI");
  EXPECT_TRUE(Contains(imsi, "460110031689666")) << ::testing::PrintToString(imsi);

  auto operators = Command(1, "AT+COPS=?");
  EXPECT_TRUE(Contains(operators, "China Telecom,CT,46011"))
      << ::testing::PrintToString(operators);
  EXPECT_EQ(operators.back(), "OK");
}

}  // namespace
}  // namespace cuttlefish
