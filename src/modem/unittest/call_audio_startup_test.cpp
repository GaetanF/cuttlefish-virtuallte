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

// The modem binary refuses to start on an invalid call audio state input
// (docs/call-audio-state.md, "Errors"): exit status 2 and a message naming
// the variable.

#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "cuttlefish/host/commands/modem_simulator/unittest/instance_config_fixture.h"

extern char** environ;

namespace cuttlefish {
namespace {

using namespace std::chrono_literals;

struct Exit {
  int status = -1;  // the exit status, or -1 when killed
  std::string output;
};

// Runs the modem with |args| and the variable set to |socket_env| (unset
// when nullopt). Kills it if it is still running after a generous deadline,
// which means it did not refuse to start.
Exit RunModem(const std::vector<std::string>& args,
              const std::optional<std::string>& socket_env) {
  if (socket_env) {
    setenv("MODEM_CALL_AUDIO_STATE_SOCKET", socket_env->c_str(), 1);
  } else {
    unsetenv("MODEM_CALL_AUDIO_STATE_SOCKET");
  }
  int out[2];
  EXPECT_EQ(pipe2(out, O_CLOEXEC), 0);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, out[1], STDERR_FILENO);
  posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);

  std::vector<std::string> argv_strings{CFVL_MODEM_BINARY};
  argv_strings.insert(argv_strings.end(), args.begin(), args.end());
  std::vector<char*> argv;
  for (auto& arg : argv_strings) {
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);

  pid_t pid = -1;
  const int spawned = posix_spawn(&pid, CFVL_MODEM_BINARY, &actions, nullptr,
                                  argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  unsetenv("MODEM_CALL_AUDIO_STATE_SOCKET");
  close(out[1]);
  Exit result;
  if (spawned != 0) {
    ADD_FAILURE() << "posix_spawn: " << strerror(spawned);
    close(out[0]);
    return result;
  }

  const auto deadline = std::chrono::steady_clock::now() + 30s;
  char buffer[4096];
  for (;;) {
    pollfd p{out[0], POLLIN, 0};
    if (poll(&p, 1, 100) > 0) {
      const ssize_t size = read(out[0], buffer, sizeof(buffer));
      if (size <= 0) {
        break;  // the modem exited, or at least closed its output
      }
      result.output.append(buffer, static_cast<size_t>(size));
    }
    if (std::chrono::steady_clock::now() > deadline) {
      kill(pid, SIGKILL);
      break;
    }
  }
  close(out[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  if (WIFEXITED(status)) {
    result.status = WEXITSTATUS(status);
  }
  return result;
}

class CallAudioStartupTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    char dir[] = "/tmp/cfvl-cas-start-XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    auto config = testing::WriteTestInstanceConfig(dir);
    ASSERT_NE(config, nullptr);
    // The modem logs to files there before it checks its inputs.
    std::filesystem::create_directories(
        std::filesystem::path(config->launcher_log_path()).parent_path());
  }

  void SetUp() override {
    // A modem channel, inherited by the modem as -server_fds.
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, server_), 0);
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, state_), 0);
  }

  void TearDown() override {
    for (int fd : {server_[0], server_[1], state_[0], state_[1]}) {
      close(fd);
    }
  }

  std::string ServerFds() const {
    return "-server_fds=" + std::to_string(server_[0]);
  }
  std::string StateFd() const {
    return "-call_audio_state_fd=" + std::to_string(state_[0]);
  }

  int server_[2] = {-1, -1};
  int state_[2] = {-1, -1};
};

TEST_F(CallAudioStartupTest, EmptyPathIsRefused) {
  auto exit = RunModem({ServerFds()}, "");
  EXPECT_EQ(exit.status, 2) << exit.output;
  EXPECT_NE(exit.output.find("MODEM_CALL_AUDIO_STATE_SOCKET is set but empty"),
            std::string::npos)
      << exit.output;
}

TEST_F(CallAudioStartupTest, RelativePathIsRefused) {
  auto exit = RunModem({ServerFds()}, "run/state");
  EXPECT_EQ(exit.status, 2) << exit.output;
  EXPECT_NE(exit.output.find("must be an absolute path"), std::string::npos)
      << exit.output;
}

TEST_F(CallAudioStartupTest, TooLongPathIsRefused) {
  auto exit = RunModem({ServerFds()}, "/" + std::string(200, 'a'));
  EXPECT_EQ(exit.status, 2) << exit.output;
  EXPECT_NE(exit.output.find("bytes long"), std::string::npos) << exit.output;
}

TEST_F(CallAudioStartupTest, PathAndFdTogetherAreRefused) {
  auto exit = RunModem({ServerFds(), StateFd()}, "/tmp/state");
  EXPECT_EQ(exit.status, 2) << exit.output;
  EXPECT_NE(exit.output.find("are both given"), std::string::npos)
      << exit.output;
}

}  // namespace
}  // namespace cuttlefish
