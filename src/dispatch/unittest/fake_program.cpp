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

// Stands for an official binary or ours in the dispatcher tests. It writes
// what it was started with to $CFVL_DUMP_FILE (atomically, through a
// temporary file): its executable, every argv entry, every environment
// entry, and every open descriptor with its target and close-on-exec flag.
// Then it reads its stdin to EOF and exits 0, so that a test can keep it
// alive (and the locks it inherited held) for as long as it wants.
//
// A compiled program rather than a script: the kernel replaces a script's
// argv[0], and a shell adds descriptors and variables of its own.

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern char** environ;

namespace {

// One line per value: backslash, newline and tab escaped.
std::string Escape(const char* s) {
  std::string out;
  for (; *s != '\0'; ++s) {
    if (*s == '\\') {
      out += "\\\\";
    } else if (*s == '\n') {
      out += "\\n";
    } else if (*s == '\t') {
      out += "\\t";
    } else {
      out += *s;
    }
  }
  return out;
}

std::string Readlink(const std::string& path) {
  char buf[PATH_MAX];
  const ssize_t n = readlink(path.c_str(), buf, sizeof(buf) - 1);
  return n > 0 ? std::string(buf, n) : std::string("?");
}

}  // namespace

int main(int argc, char** argv) {
  std::string dump;
  dump += "exe\t" + Readlink("/proc/self/exe") + "\n";
  for (int i = 0; i < argc; ++i) {
    dump += "argv\t" + Escape(argv[i]) + "\n";
  }
  for (char** e = environ; *e != nullptr; ++e) {
    dump += "env\t" + Escape(*e) + "\n";
  }
  DIR* dir = opendir("/proc/self/fd");
  const int dir_fd = dir ? dirfd(dir) : -1;
  while (dir != nullptr) {
    const struct dirent* entry = readdir(dir);
    if (entry == nullptr) {
      break;
    }
    if (entry->d_name[0] == '.') {
      continue;
    }
    const int fd = std::atoi(entry->d_name);
    if (fd == dir_fd) {
      continue;
    }
    const int flags = fcntl(fd, F_GETFD);
    dump += "fd\t" + std::to_string(fd) + "\t" +
            Readlink(std::string("/proc/self/fd/") + entry->d_name) + "\t" +
            ((flags >= 0 && (flags & FD_CLOEXEC)) ? "cloexec" : "inherit") +
            "\n";
  }
  if (dir != nullptr) {
    closedir(dir);
  }

  const char* path = std::getenv("CFVL_DUMP_FILE");
  if (path == nullptr) {
    std::fputs(dump.c_str(), stdout);
  } else {
    const std::string temp = std::string(path) + ".tmp";
    FILE* out = std::fopen(temp.c_str(), "we");
    if (out == nullptr || std::fputs(dump.c_str(), out) < 0 ||
        std::fclose(out) != 0 || std::rename(temp.c_str(), path) != 0) {
      std::perror("fake_program: cannot write the dump");
      return 2;
    }
  }

  char buf[256];
  while (read(STDIN_FILENO, buf, sizeof(buf)) > 0) {
  }
  return 0;
}
