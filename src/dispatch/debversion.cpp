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


#include "dispatch/debversion.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "dispatch/compat.h"

namespace cuttlefish::dispatch {
namespace {

bool IsDigit(char c) { return c >= '0' && c <= '9'; }
bool IsAlpha(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// dpkg's order of a character in a non-digit part (lib/dpkg/version.c
// order()): "~" first, then the end of the part, then letters, then the
// other characters.
int Order(char c) {
  if (IsDigit(c)) return 0;
  if (IsAlpha(c)) return c;
  if (c == '~') return -1;
  if (c != '\0') return c + 256;
  return 0;
}

// dpkg's verrevcmp(): alternating non-digit and digit parts.
int CompareParts(std::string_view a, std::string_view b) {
  size_t i = 0, j = 0;
  auto at = [](std::string_view s, size_t k) {
    return k < s.size() ? s[k] : '\0';
  };
  while (i < a.size() || j < b.size()) {
    int first_diff = 0;
    while ((i < a.size() && !IsDigit(a[i])) ||
           (j < b.size() && !IsDigit(b[j]))) {
      const int ac = Order(at(a, i));
      const int bc = Order(at(b, j));
      if (ac != bc) return ac - bc;
      ++i;
      ++j;
    }
    while (at(a, i) == '0') ++i;
    while (at(b, j) == '0') ++j;
    while (IsDigit(at(a, i)) && IsDigit(at(b, j))) {
      if (first_diff == 0) first_diff = at(a, i) - at(b, j);
      ++i;
      ++j;
    }
    if (IsDigit(at(a, i))) return 1;
    if (IsDigit(at(b, j))) return -1;
    if (first_diff != 0) return first_diff;
  }
  return 0;
}

struct Version {
  unsigned long epoch = 0;
  std::string_view upstream;
  std::string_view revision;
};

// As dpkg's parseversion(), strictly: an error where dpkg would warn too.
tl::expected<Version, std::string> Parse(std::string_view text) {
  const std::string quoted = "\"" + std::string(text) + "\"";
  if (text.empty()) {
    return tl::unexpected(
        std::string("an empty version is not a Debian version"));
  }
  for (char c : text) {
    if (c == ' ' || c == '\t' || c == '\n') {
      return tl::unexpected(quoted + " is not a Debian version (blank)");
    }
  }
  Version v;
  const size_t colon = text.find(':');
  if (colon != std::string_view::npos) {
    const std::string_view epoch = text.substr(0, colon);
    if (epoch.empty() || epoch.size() > 9) {
      return tl::unexpected(quoted + " is not a Debian version (epoch)");
    }
    for (char c : epoch) {
      if (!IsDigit(c)) {
        return tl::unexpected(quoted + " is not a Debian version (epoch)");
      }
      v.epoch = v.epoch * 10 + static_cast<unsigned long>(c - '0');
    }
    text.remove_prefix(colon + 1);
  }
  const size_t dash = text.rfind('-');
  if (dash != std::string_view::npos) {
    v.revision = text.substr(dash + 1);
    text = text.substr(0, dash);
    if (v.revision.empty()) {
      return tl::unexpected(quoted +
                            " is not a Debian version (empty revision)");
    }
  }
  v.upstream = text;
  if (v.upstream.empty() || !IsDigit(v.upstream[0])) {
    return tl::unexpected(quoted +
                          " is not a Debian version (the upstream version "
                          "must start with a digit)");
  }
  // strchr() also finds the terminating NUL: an embedded NUL is refused
  // explicitly, as dpkg refuses it.
  for (char c : v.upstream) {
    if (!IsDigit(c) && !IsAlpha(c) &&
        (c == '\0' || std::strchr(".+~-:", c) == nullptr)) {
      return tl::unexpected(quoted + " is not a Debian version (character '" +
                            std::string(1, c) + "')");
    }
  }
  for (char c : v.revision) {
    if (!IsDigit(c) && !IsAlpha(c) &&
        (c == '\0' || std::strchr(".+~", c) == nullptr)) {
      return tl::unexpected(quoted + " is not a Debian version (character '" +
                            std::string(1, c) + "')");
    }
  }
  return v;
}

}  // namespace

tl::expected<int, std::string> CompareDebianVersions(std::string_view a,
                                                     std::string_view b) {
  auto va = Parse(a);
  if (!va) return tl::unexpected(va.error());
  auto vb = Parse(b);
  if (!vb) return tl::unexpected(vb.error());
  if (va->epoch != vb->epoch) return va->epoch < vb->epoch ? -1 : 1;
  if (int c = CompareParts(va->upstream, vb->upstream); c != 0) {
    return c < 0 ? -1 : 1;
  }
  const int c = CompareParts(va->revision, vb->revision);
  return c < 0 ? -1 : c > 0 ? 1 : 0;
}

tl::expected<std::string, std::string> DpkgBaseVersion() {
  int out[2];
  if (pipe2(out, O_CLOEXEC) != 0) {
    return tl::unexpected(std::string("pipe: ") + std::strerror(errno));
  }
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, out[1], 1);
  posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
  char arg0[] = "dpkg-query";
  char arg1[] = "-W";
  char arg2[] = "-f=${db:Status-Status} ${Version}";
  char arg3[] = "cuttlefish-base";
  char* argv[] = {arg0, arg1, arg2, arg3, nullptr};
  char env0[] = "PATH=/usr/bin:/bin";
  char env1[] = "LC_ALL=C";
  char* envp[] = {env0, env1, nullptr};
  pid_t pid = -1;
  const int spawned = posix_spawn(&pid, "/usr/bin/dpkg-query", &actions,
                                  nullptr, argv, envp);
  posix_spawn_file_actions_destroy(&actions);
  close(out[1]);
  if (spawned != 0) {
    close(out[0]);
    return tl::unexpected(std::string("cannot run /usr/bin/dpkg-query: ") +
                          std::strerror(spawned));
  }
  std::string text;
  char buf[256];
  ssize_t n;
  while ((n = read(out[0], buf, sizeof(buf))) != 0) {
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0) {
      break;
    }
    text.append(buf, static_cast<size_t>(n));
  }
  close(out[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  constexpr char kInstalled[] = "installed ";
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
      text.rfind(kInstalled, 0) != 0 ||
      text.size() == sizeof(kInstalled) - 1) {
    return tl::unexpected(
        "cuttlefish-base is not installed (dpkg-query: \"" + text +
        "\"). Fix: install cuttlefish-base from the Cuttlefish APT "
        "repository");
  }
  return text.substr(sizeof(kInstalled) - 1);
}

std::string BaseLine(const Manifest& manifest) {
  return ">= " + manifest.base_min_version + ", << " +
         manifest.base_below_version;
}

tl::expected<std::string, std::string> CheckBaseLine(
    const Manifest& manifest,
    const tl::expected<std::string, std::string>& installed) {
  const std::string line = "the Cuttlefish line this cuttlefish-virtuallte "
                           "is built for (cuttlefish-base " +
                           BaseLine(manifest) + ", Cuttlefish " +
                           manifest.upstream_tag + ")";
  const std::string no_override =
      "; allow_unqualified_host does not apply: it accepts unqualified "
      "builds within that line only";
  const std::string fix =
      ". Fix: install cuttlefish-base and cuttlefish-user of that line "
      "(docs/redeploy.md), or a cuttlefish-virtuallte built for the "
      "installed one";
  if (!installed) {
    std::string why = installed.error();
    if (const size_t fix_at = why.find(". Fix:"); fix_at != std::string::npos) {
      why.resize(fix_at);
    }
    return tl::unexpected("the installed cuttlefish-base version cannot be "
                          "determined (" + why +
                          "), so it cannot be checked against " + line +
                          no_override + fix);
  }
  auto low = CompareDebianVersions(*installed, manifest.base_min_version);
  auto high = CompareDebianVersions(*installed, manifest.base_below_version);
  if (!low || !high) {
    return tl::unexpected("the installed cuttlefish-base version cannot be "
                          "compared with " + line + " (" +
                          (!low ? low.error() : high.error()) + ")" +
                          no_override + fix);
  }
  if (*low < 0 || *high >= 0) {
    return tl::unexpected("cuttlefish-base " + *installed +
                          " is installed, outside " + line + no_override +
                          fix);
  }
  return *installed;
}

}  // namespace cuttlefish::dispatch
