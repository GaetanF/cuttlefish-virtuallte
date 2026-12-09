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

#include "dispatch/activation.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "dispatch/alsa.h"
#include "dispatch/sha256.h"

namespace cuttlefish::dispatch {
namespace {

constexpr size_t kMaxFileSize = 64 * 1024;

constexpr std::string_view kKeys[] = {
    "user",    "mbim_device", "audio_socket", "audio_device",
    "sandbox", "allow_unqualified_host"};

std::string AllowedKeys() {
  std::string out;
  for (auto key : kKeys) {
    out += out.empty() ? "" : ", ";
    out += key;
  }
  return out;
}

bool IsUserName(std::string_view name) {
  if (name.empty() || name.size() > 32 || name[0] == '-') {
    return false;
  }
  for (char c : name) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    if (!ok) {
      return false;
    }
  }
  return true;
}

// An absolute path with no empty, "." or ".." component, no trailing slash
// and no space: what realpath() would give back if no component is a link.
// A space would most often be the start of a comment the format does not
// have ("audio_socket=/run/vl/voice.sock # main").
bool IsCleanAbsolute(std::string_view path) {
  if (path.size() < 2 || path[0] != '/' || path.back() == '/' ||
      path.find(' ') != std::string_view::npos) {
    return false;
  }
  size_t start = 1;
  while (start <= path.size()) {
    size_t end = path.find('/', start);
    if (end == std::string_view::npos) {
      end = path.size();
    }
    const std::string_view part = path.substr(start, end - start);
    if (part.empty() || part == "." || part == "..") {
      return false;
    }
    start = end + 1;
  }
  return true;
}

std::string Quoted(std::string_view s) { return "\"" + std::string(s) + "\""; }

struct Line {
  int number;
  std::string value;
};

}  // namespace

std::string ActivationPath(const Host& host, int instance) {
  return host.etc_dir + "/instance-" + std::to_string(instance) + ".conf";
}

tl::expected<void, std::string> CheckEtcDir(const Host& host) {
  const std::string fix =
      ". Fix: the cuttlefish-virtuallte package installs it as root:root, "
      "mode 0755; reinstall the package, or chown root:root and chmod 0755 "
      "it";
  struct stat st {};
  if (lstat(host.etc_dir.c_str(), &st) != 0) {
    const int error = errno;
    return tl::unexpected("the activation directory " + host.etc_dir + ": " +
                          std::strerror(error) + fix);
  }
  if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
    return tl::unexpected("the activation directory " + host.etc_dir +
                          " is not a directory (or is a symbolic link)" + fix);
  }
  if (st.st_uid != host.etc_owner || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
    char mode[8];
    snprintf(mode, sizeof(mode), "%04o", st.st_mode & 07777);
    return tl::unexpected("the activation directory " + host.etc_dir +
                          " has owner uid " + std::to_string(st.st_uid) +
                          ", mode " + mode + "; expected uid " +
                          std::to_string(host.etc_owner) +
                          ", writable by nobody else: another user could "
                          "remove an activation file" + fix);
  }
  return {};
}

tl::expected<Activation, std::string> ParseActivation(const Host& host,
                                                      const std::string& path,
                                                      std::string_view text,
                                                      int instance) {
  auto error = [&path](int line, std::string_view what,
                       std::string_view fix) -> tl::unexpected<std::string> {
    std::string message = path;
    if (line > 0) {
      message += ": line " + std::to_string(line);
    }
    message += ": " + std::string(what) + ". Fix: " + std::string(fix);
    return tl::unexpected(message);
  };

  if (text.find('\0') != std::string_view::npos) {
    return error(0, "the file contains a NUL byte",
                 "write the file as plain text, one key=value per line");
  }
  if (text.substr(0, 3) == "\xEF\xBB\xBF") {
    return error(1, "the file starts with a UTF-8 byte order mark",
                 "save the file without a byte order mark (BOM)");
  }

  std::map<std::string, Line, std::less<>> values;
  int number = 0;
  size_t pos = 0;
  while (pos < text.size()) {
    ++number;
    size_t end = text.find('\n', pos);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    const std::string_view line = text.substr(pos, end - pos);
    pos = end + 1;

    if (line.find('\r') != std::string_view::npos) {
      return error(number, "the line contains a carriage return (CRLF)",
                   "write the file with Unix line endings");
    }
    const size_t first = line.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
      continue;  // blank
    }
    if (line[first] == '#') {
      continue;  // comment: any text
    }
    for (char c : line) {
      const auto u = static_cast<unsigned char>(c);
      if (u < 0x20 || u >= 0x7f) {
        return error(number,
                     "the line contains a control character or a byte "
                     "outside printable ASCII (" +
                         [u] {
                           char hex[8];
                           snprintf(hex, sizeof(hex), "0x%02x", u);
                           return std::string(hex);
                         }() +
                         ")",
                     "write keys and values in printable ASCII; only "
                     "comments may hold other text");
      }
    }
    if (first != 0) {
      return error(number, "the line starts with whitespace",
                   "start each line with its key, as in \"user=alice\"");
    }
    const size_t equals = line.find('=');
    if (equals == std::string_view::npos) {
      return error(number, "the line is not key=value",
                   "write \"<key>=<value>\", with one of the keys " +
                       AllowedKeys() + ", or start a comment with #");
    }
    const std::string_view key = line.substr(0, equals);
    const std::string_view value = line.substr(equals + 1);
    if (std::find(std::begin(kKeys), std::end(kKeys), key) ==
        std::end(kKeys)) {
      return error(number, "unknown key " + Quoted(key),
                   "use only the keys " + AllowedKeys() +
                       " (no spaces around \"=\")");
    }
    if (auto it = values.find(key); it != values.end()) {
      return error(number,
                   std::string(key) + " is given twice (lines " +
                       std::to_string(it->second.number) + " and " +
                       std::to_string(number) + ")",
                   "keep one line for " + std::string(key));
    }
    if (value.empty()) {
      return error(number, std::string(key) + " is empty",
                   "give " + std::string(key) + " a value");
    }
    if (value.front() == ' ' || value.front() == '\t' || value.back() == ' ' ||
        value.back() == '\t') {
      return error(number,
                   std::string(key) +
                       " has whitespace around its value: " + Quoted(value),
                   "remove the spaces around the value (no spaces around "
                   "\"=\" either)");
    }
    values.emplace(std::string(key), Line{number, std::string(value)});
  }

  Activation a;
  a.path = path;
  a.instance = instance;

  // user
  auto user = values.find("user");
  if (user == values.end()) {
    return error(0, "user is missing",
                 "add \"user=<name>\": the only user allowed to run this "
                 "instance");
  }
  if (!IsUserName(user->second.value)) {
    return error(user->second.number,
                 "user is not a valid user name: " + Quoted(user->second.value),
                 "give the login name of the user who runs the instance");
  }
  a.user = user->second.value;

  // mbim_device
  auto mbim = values.find("mbim_device");
  if (mbim == values.end()) {
    return error(0, "mbim_device is missing",
                 "add \"mbim_device=" + host.dev_dir +
                     "/cuttlefish-virtuallte/<serial>\"");
  }
  // Only the udev rule's per-serial links: a kernel name (cdc-wdm<N>)
  // changes with the plug order, and two names of one device would get two
  // lock files (docs/activation.md, "One device, one name").
  const std::string serial_prefix = host.dev_dir + "/cuttlefish-virtuallte/";
  const std::string& mbim_value = mbim->second.value;
  if (!IsCleanAbsolute(mbim_value) ||
      mbim_value.compare(0, serial_prefix.size(), serial_prefix) != 0 ||
      mbim_value.size() == serial_prefix.size() ||
      mbim_value.find('/', serial_prefix.size()) != std::string::npos ||
      mbim_value.size() >= PATH_MAX) {
    return error(mbim->second.number,
                 "mbim_device must be a link the udev rule makes under " +
                     serial_prefix +
                     ", one per modem serial, with no space and no \".\", "
                     "\"..\" or empty component (a comment must be on its own "
                     "line); a kernel name such as " + host.dev_dir +
                     "/cdc-wdm0 changes with the plug order and is refused: " +
                     Quoted(mbim_value),
                 "give the MBIM device as " + serial_prefix +
                     "<serial> (ls -l " + serial_prefix +
                     " lists the modems present)");
  }
  a.mbim_device = mbim_value;

  // audio_socket | audio_device
  auto socket = values.find("audio_socket");
  auto device = values.find("audio_device");
  if (socket != values.end() && device != values.end()) {
    return error(device->second.number,
                 "audio_socket (line " + std::to_string(socket->second.number) +
                     ") and audio_device are both given",
                 "keep only the call audio transport the instance uses: "
                 "audio_socket for VirtualLTE's audio socket, audio_device "
                 "for an ALSA device");
  }
  if (socket == values.end() && device == values.end()) {
    return error(0, "no call audio transport is given",
                 "add audio_socket=<absolute socket path> or "
                 "audio_device=hw:<card>[,<device>]");
  }
  if (socket != values.end()) {
    const std::string& v = socket->second.value;
    if (!IsCleanAbsolute(v) || v.size() > kMaxSocketPathLength) {
      return error(socket->second.number,
                   "audio_socket must be an absolute path of at most " +
                       std::to_string(kMaxSocketPathLength) +
                       " bytes with no space and no \".\", \"..\" or empty "
                       "component (a comment must be on its own line): " +
                       Quoted(v),
                   "give the absolute path of VirtualLTE's audio socket");
    }
    a.transport = AudioTransport::kSocket;
    a.audio = v;
  } else {
    const std::string& v = device->second.value;
    if (auto parsed = ParseAlsaName(v); !parsed) {
      return error(device->second.number,
                   "audio_device " + Quoted(v) + ": " + parsed.error(),
                   "name one card and device, as hw:<card>[,<device>] or "
                   "plughw:<card>[,<device>], the card by index, id or "
                   "CARD=<id>");
    }
    a.transport = AudioTransport::kDevice;
    a.audio = v;
  }

  // sandbox
  if (auto it = values.find("sandbox"); it != values.end()) {
    if (it->second.value == "on") {
      a.sandbox = true;
    } else if (it->second.value == "off") {
      a.sandbox = false;
    } else {
      return error(it->second.number,
                   "sandbox must be on or off, not " + Quoted(it->second.value),
                   "write sandbox=on (the default) or sandbox=off");
    }
  }

  // allow_unqualified_host
  if (auto it = values.find("allow_unqualified_host"); it != values.end()) {
    if (it->second.value == "false") {
      a.allow_unqualified_host = false;
    } else if (it->second.value == "true") {
      a.allow_unqualified_host = true;
    } else {
      return error(it->second.number,
                   "allow_unqualified_host must be true or false, not " +
                       Quoted(it->second.value),
                   "write allow_unqualified_host=false (the default) or "
                   "allow_unqualified_host=true");
    }
  }
  return a;
}

namespace {

// LoadActivation; *system set when the file could not be opened, stated or
// read for a reason other than what it is.
tl::expected<std::optional<Activation>, std::string> Load(const Host& host,
                                                          int instance,
                                                          bool* system) {
  *system = false;
  const std::string path = ActivationPath(host, instance);
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
                                        O_CLOEXEC | O_NOCTTY);
  if (fd < 0) {
    const int error = errno;
    if (error == ENOENT) {
      return std::optional<Activation>();
    }
    if (error == ELOOP) {
      return tl::unexpected(
          path +
          ": is a symbolic link. Fix: make the activation file a regular "
          "file owned by root");
    }
    *system = error != ENXIO;  // ENXIO: a socket, what it is
    return tl::unexpected(path + ": cannot be read: " + std::strerror(error) +
                          ". Fix: make it a regular file owned by root and "
                          "readable by the instance's user (mode 0644)");
  }
  struct stat st {};
  if (fstat(fd, &st) != 0) {
    const int error = errno;
    close(fd);
    *system = true;
    return tl::unexpected(path + ": cannot be read: " + std::strerror(error) +
                          ". Fix: correct the cause");
  }
  if (!S_ISREG(st.st_mode)) {
    close(fd);
    return tl::unexpected(path +
                          ": is not a regular file. Fix: make the activation "
                          "file a regular file owned by root");
  }
  if (st.st_uid != host.etc_owner || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
    close(fd);
    return tl::unexpected(
        path + ": must be owned by uid " + std::to_string(host.etc_owner) +
        " and writable by nobody else (owner uid " +
        std::to_string(st.st_uid) + ", mode " +
        [&] {
          char buf[8];
          snprintf(buf, sizeof(buf), "%04o", st.st_mode & 07777);
          return std::string(buf);
        }() +
        "). Fix: chown root:root and chmod 0644 the file");
  }
  if (static_cast<size_t>(st.st_size) > kMaxFileSize) {
    close(fd);
    return tl::unexpected(path + ": is larger than " +
                          std::to_string(kMaxFileSize) +
                          " bytes. Fix: keep only the keys of docs/activation.md");
  }
  std::string text;
  char buffer[4096];
  while (true) {
    const ssize_t n = read(fd, buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0) {
      const int error = errno;
      close(fd);
      *system = true;
      return tl::unexpected(path + ": cannot be read: " +
                            std::strerror(error) + ". Fix: correct the cause");
    }
    if (n == 0) {
      break;
    }
    text.append(buffer, static_cast<size_t>(n));
    if (text.size() > kMaxFileSize) {
      close(fd);
      return tl::unexpected(path + ": is larger than " +
                            std::to_string(kMaxFileSize) + " bytes");
    }
  }
  close(fd);
  auto parsed = ParseActivation(host, path, text, instance);
  if (!parsed) {
    return tl::unexpected(parsed.error());
  }
  parsed->sha256 = Sha256Hex(text);
  return std::optional<Activation>(std::move(*parsed));
}

}  // namespace

tl::expected<std::optional<Activation>, std::string> LoadActivation(
    const Host& host, int instance) {
  bool system = false;
  return Load(host, instance, &system);
}

namespace {

// The USB device (the directory with a busnum file) at or above the sysfs
// directory `path` resolves to, within <sys_dir>/devices; empty when none.
tl::expected<std::string, std::string> UsbDeviceAbove(const Host& host,
                                                      const std::string& link,
                                                      const std::string& what) {
  char resolved[PATH_MAX];
  if (realpath(link.c_str(), resolved) == nullptr) {
    const int error = errno;
    return tl::unexpected("cannot read " + what + " in sysfs (" + link +
                          ": " + std::strerror(error) + ")");
  }
  char root[PATH_MAX];
  if (realpath((host.sys_dir + "/devices").c_str(), root) == nullptr) {
    const int error = errno;
    return tl::unexpected("cannot read " + host.sys_dir + "/devices: " +
                          std::strerror(error));
  }
  const std::string top = std::string(root) + "/";
  std::string dir = resolved;
  while (dir.size() > top.size() && dir.compare(0, top.size(), top) == 0) {
    struct stat st {};
    if (stat((dir + "/busnum").c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
      return dir;
    }
    dir.erase(dir.rfind('/'));
  }
  return std::string();
}

}  // namespace

tl::expected<void, std::string> CheckAudioPairing(const Host& host,
                                                  const Activation& a) {
  const std::string fix =
      ". Fix: give instance " + std::to_string(a.instance) +
      " the sound card of the modem its mbim_device names (cat "
      "/proc/asound/cards; ls -l /sys/class/sound/card<N>/device "
      "/sys/class/usbmisc/cdc-wdm<N>/device), then run cvd-virtuallte "
      "activate again (docs/operations.md, \"Call audio\")";
  const std::string head = a.path + ": audio_device " + a.audio +
                           " and mbim_device " + a.mbim_device + ": ";
  auto card = ResolveAlsaCard(a.audio, host.proc_dir);
  if (!card) {
    return tl::unexpected(head + "the sound card is absent (" + card.error() +
                          "), so it cannot be checked to be the modem's" +
                          fix);
  }
  auto modem = ResolveMbimDevice(a);
  if (!modem) {
    return tl::unexpected(head + "the modem is absent (" + modem.error() +
                          "), so its sound card cannot be checked" + fix);
  }
  const std::string node = modem->canonical.substr(
      modem->canonical.rfind('/') + 1);
  const std::string card_link = host.sys_dir + "/class/sound/card" +
                                std::to_string(card->index) + "/device";
  const std::string modem_link =
      host.sys_dir + "/class/usbmisc/" + node + "/device";
  auto card_usb = UsbDeviceAbove(host, card_link,
                                 "sound card " + card->id + "'s device");
  if (!card_usb) {
    return tl::unexpected(head + card_usb.error() + fix);
  }
  if (card_usb->empty()) {
    return tl::unexpected(head + "the sound card " + card->id +
                          " is not a USB device (" + card_link +
                          "), so it is not a VirtualLTE modem's" + fix);
  }
  auto modem_usb =
      UsbDeviceAbove(host, modem_link, "the MBIM device " + node + "'s device");
  if (!modem_usb) {
    return tl::unexpected(head + modem_usb.error() + fix);
  }
  if (modem_usb->empty()) {
    return tl::unexpected(head + "the MBIM device " + node +
                          " is not on a USB device (" + modem_link + ")" + fix);
  }
  if (*card_usb != *modem_usb) {
    return tl::unexpected(head + "the sound card " + card->id +
                          " belongs to the USB device " + *card_usb +
                          ", the modem " + node + " to " + *modem_usb +
                          ": the instance would carry another UE's call "
                          "audio" + fix);
  }
  return {};
}

tl::expected<bool, std::string> CheckAudioSocketDir(const Host& host,
                                                    const Activation& a,
                                                    bool must_exist) {
  const std::string dir = a.audio.substr(0, std::max<size_t>(
                                                a.audio.rfind('/'), 1));
  const std::string head = a.path + ": audio_socket " + a.audio + ": ";
  const std::string fix =
      ". Fix: put VirtualLTE's audio socket in a directory owned by root or " +
      a.user + " that no one else can write to (not /tmp), and correct "
      "audio_socket";
  struct stat st {};
  if (stat(dir.c_str(), &st) != 0) {
    const int error = errno;
    if (error == ENOENT && !must_exist) {
      return false;
    }
    return tl::unexpected(head + "its directory " + dir + " cannot be checked (" +
                          std::strerror(error) + ")" +
                          (error == ENOENT
                               ? std::string(". Fix: start VirtualLTE, which "
                                             "makes it, or correct "
                                             "audio_socket")
                               : fix));
  }
  if (!S_ISDIR(st.st_mode)) {
    return tl::unexpected(head + dir + " is not a directory" + fix);
  }
  const auto owner =
      host.user_name ? host.user_name(st.st_uid) : std::nullopt;
  if (st.st_uid != 0 && owner != a.user) {
    return tl::unexpected(head + "its directory " + dir + " belongs to uid " +
                          std::to_string(st.st_uid) +
                          (owner ? " (" + *owner + ")" : std::string()) +
                          ", not to root or " + a.user +
                          ": that user could bind the socket's name first and "
                          "receive the call audio" + fix);
  }
  if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
    char mode[8];
    snprintf(mode, sizeof(mode), "%04o", st.st_mode & 07777);
    return tl::unexpected(head + "its directory " + dir + " (mode " + mode +
                          ") is writable by its group or by everyone: another "
                          "user could bind the socket's name first and "
                          "receive the call audio" + fix);
  }
  // The checks above follow links: a link on the path, which its owner
  // could later point elsewhere, would make them meaningless.
  char resolved[PATH_MAX];
  if (realpath(dir.c_str(), resolved) == nullptr || dir != resolved) {
    return tl::unexpected(head + "its directory " + dir +
                          " is not canonical (a symbolic link is on its "
                          "path): whoever owns the link could point it "
                          "elsewhere after this check" + fix);
  }
  return true;
}

tl::expected<MbimDevice, std::string> ResolveMbimDevice(const Activation& a) {
  char resolved[PATH_MAX];
  if (realpath(a.mbim_device.c_str(), resolved) == nullptr) {
    const int error = errno;
    return tl::unexpected(
        a.path + ": mbim_device " + a.mbim_device +
        " cannot be resolved: " + std::strerror(error) +
        ". Fix: plug in the VirtualLTE MBIM modem, or correct mbim_device");
  }
  struct stat st {};
  const std::string canonical(resolved);
  // /dev/shm and /dev/mqueue are writable by users: nothing there is a
  // modem.
  if (stat(resolved, &st) != 0 || !S_ISCHR(st.st_mode) ||
      canonical.rfind("/proc/", 0) == 0 || canonical.rfind("/sys/", 0) == 0 ||
      canonical.rfind("/dev/shm/", 0) == 0 ||
      canonical.rfind("/dev/mqueue/", 0) == 0) {
    return tl::unexpected(a.path + ": mbim_device " + a.mbim_device +
                          " resolves to " + canonical +
                          ", which is not a character device outside /proc, "
                          "/sys, /dev/shm and /dev/mqueue. Fix: name the MBIM "
                          "modem's cdc-wdm device");
  }
  return MbimDevice{canonical, st.st_rdev};
}

std::string CanonicalSocketPath(const std::string& path) {
  const size_t slash = path.rfind('/');
  const std::string dir = slash == 0 ? "/" : path.substr(0, slash);
  char resolved[PATH_MAX];
  if (realpath(dir.c_str(), resolved) == nullptr) {
    return path;
  }
  std::string out(resolved);
  if (out != "/") {
    out += "/";
  }
  return out + path.substr(slash + 1);
}

std::vector<int> ActivationInstances(
    const Host& host, std::vector<std::string>* problems,
    std::vector<std::string>* system_errors) {
  std::vector<std::string>* failed =
      system_errors != nullptr ? system_errors : problems;
  std::vector<int> instances;
  DIR* dir = opendir(host.etc_dir.c_str());
  if (dir == nullptr) {
    const int error = errno;
    if (error != ENOENT) {
      failed->push_back(host.etc_dir + ": cannot be listed: " +
                        std::strerror(error) + ". Fix: correct the cause");
    }
    return instances;
  }
  while (const struct dirent* entry = ReadDir(host, dir)) {
    const std::string_view name(entry->d_name);
    constexpr std::string_view kPrefix = "instance-";
    constexpr std::string_view kSuffix = ".conf";
    if (name.size() <= kPrefix.size() + kSuffix.size() ||
        name.substr(0, kPrefix.size()) != kPrefix ||
        name.substr(name.size() - kSuffix.size()) != kSuffix) {
      continue;
    }
    const std::string_view digits = name.substr(
        kPrefix.size(), name.size() - kPrefix.size() - kSuffix.size());
    int instance = 0;
    const auto [ptr, ec] =
        std::from_chars(digits.data(), digits.data() + digits.size(), instance);
    if (ec != std::errc() || ptr != digits.data() + digits.size() ||
        instance <= 0 || digits[0] == '0') {
      problems->push_back(host.etc_dir + "/" + std::string(name) +
                          ": the instance number in the file name must be a "
                          "positive decimal number without leading zeros, as "
                          "in instance-1.conf; this file is never read");
      continue;
    }
    instances.push_back(instance);
  }
  const int list_error = errno;
  closedir(dir);
  if (list_error != 0) {
    failed->push_back(host.etc_dir + ": cannot be listed: " +
                      std::strerror(list_error) +
                      "; the list of activations is incomplete. Fix: correct "
                      "the cause");
    instances.clear();
  }
  std::sort(instances.begin(), instances.end());
  return instances;
}

std::vector<std::string> ValidateActivations(const Host& host) {
  std::vector<std::string> system_errors;
  std::vector<std::string> problems =
      ValidateActivations(host, nullptr, &system_errors);
  problems.insert(problems.begin(), system_errors.begin(),
                  system_errors.end());
  return problems;
}

std::vector<std::string> ValidateActivations(
    const Host& host, std::map<int, Activation>* activations,
    std::vector<std::string>* system_errors) {
  std::vector<std::string> problems;
  const std::vector<int> instances =
      ActivationInstances(host, &problems, system_errors);

  std::map<std::string, std::string> mbim_owner;   // key -> file
  std::map<std::string, std::string> audio_owner;  // key -> file
  for (int instance : instances) {
    bool system = false;
    auto loaded = Load(host, instance, &system);
    if (!loaded) {
      (system ? *system_errors : problems).push_back(loaded.error());
      continue;
    }
    if (!loaded->has_value()) {
      continue;  // removed while listing
    }
    const Activation& a = **loaded;
    if (activations != nullptr) {
      activations->emplace(instance, a);
    }

    if (host.user_info) {
      const UserInfo info = host.user_info(a.user);
      if (!info.exists) {
        problems.push_back(a.path + ": user " + a.user +
                           " does not exist. Fix: create the user, or name "
                           "an existing one");
      } else if (!info.in_group) {
        problems.push_back(a.path + ": user " + a.user +
                           " is not in the group " + kGroupName +
                           ". Fix: usermod -aG " + kGroupName + " " + a.user);
      }
    }

    // By path as written, and by device number when the device exists:
    // two links to one device collide.
    std::vector<std::pair<std::string, std::string>> mbim_keys = {
        {"path:" + a.mbim_device, "MBIM device path " + a.mbim_device}};
    if (auto device = ResolveMbimDevice(a)) {
      const std::string number = std::to_string(major(device->rdev)) + ":" +
                                 std::to_string(minor(device->rdev));
      mbim_keys.emplace_back("rdev:" + number, "MBIM device " + number +
                                                   " (" + device->canonical +
                                                   ")");
    }
    for (const auto& [key, label] : mbim_keys) {
      if (auto [it, added] = mbim_owner.emplace(key, a.path); !added) {
        problems.push_back(a.path + ": names the same " + label + " as " +
                           it->second +
                           ". Fix: give each instance its own MBIM modem");
        break;
      }
    }

    std::string audio_key;
    std::string audio_label;
    if (a.transport == AudioTransport::kSocket) {
      const std::string canonical = CanonicalSocketPath(a.audio);
      audio_key = "socket:" + canonical;
      audio_label = "audio socket " + canonical;
    } else if (auto card = ResolveAlsaCard(a.audio, host.proc_dir)) {
      audio_key = "alsa:" + card->id;
      audio_label = "sound card " + card->id;
    } else if (auto name = ParseAlsaName(a.audio)) {
      audio_key = "alsa-name:" + name->card;
      audio_label = "sound card " + name->card;
    }
    if (auto [it, added] = audio_owner.emplace(audio_key, a.path); !added) {
      problems.push_back(a.path + ": names the same " + audio_label + " as " +
                         it->second +
                         ". Fix: give each instance its own call audio "
                         "device or socket");
    }
  }
  return problems;
}

}  // namespace cuttlefish::dispatch
